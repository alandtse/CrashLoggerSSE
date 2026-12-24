#include "Crash/CrashHandler.h"

#include "Crash/Analysis.h"
#include "Crash/Breadcrumb.h"
#include "Crash/CommonHeader.h"
#include "Crash/CppException.h"
#include "Crash/FileHash.h"
#include "Crash/FreezeWatchdog.h"
#include "Crash/GameState.h"
#include "Crash/HandlerGuard.h"
#include "Crash/Introspection/Introspection.h"
#include "Crash/Introspection/RelevantObjectsSimplifier.h"
#include "Crash/MissingMasters.h"
#include "Crash/ModelDemandTracker.h"
#include "Crash/ModelPathLookup.h"
#include "Crash/Modules/ModuleHandler.h"
#include "Crash/PDB/PdbHandler.h"
#include "Crash/ProblematicModules.h"
#include "Crash/ThreadDump.h"
#include "dxgi1_4.h"
#include <Settings.h>
#include <TlHelp32.h>
#include <Zydis/Zydis.h>
#include <atomic>
#include <iomanip>
#include <magic_enum/magic_enum.hpp>
#include <openvr.h>
#include <ranges>
#include <shellapi.h>
#include <sstream>
#include <thread>
#include <vmaware.hpp>
#include <wincrypt.h>
#undef debug  // avoid conflict with vmaware.hpp debug

#if defined(__clang__) && defined(_MSC_VER) && defined(_M_X64)
// clang-cl declares __sidt but leaves it unresolved instead of emitting the SIDT instruction.
extern "C" void __sidt(void* a_idtr)
{
	__asm__ __volatile__("sidt %0" : "=m"(*reinterpret_cast<unsigned char (*)[10]>(a_idtr)));
}
#endif

using namespace vr;

namespace Crash
{
	std::filesystem::path crashPath;
	DWORD mainThreadId{ 0 };

	class SEHException : public std::exception
	{
	public:
		SEHException(const std::string& message, DWORD code) :
			_message(message), _code(code) {}

		const char* what() const noexcept override
		{
			return _message.c_str();
		}

		DWORD code() const noexcept
		{
			return _code;
		}

	private:
		std::string _message;
		DWORD _code;
	};

	// SEH to C++ exception translator function
	void seh_translator(unsigned int code, EXCEPTION_POINTERS* info)
	{
		throw SEHException("SEH Exception occurred", code);
	}

	// Safe wrapper to capture stack trace with exception protection
	// Returns a pair: (frames, success_flag)
	bool safe_collect_native_frames(void** a_outFrames, std::uint16_t a_maxFrames, std::uint16_t a_skipFrames, std::uint16_t& a_captured) noexcept
	{
		a_captured = 0;

		// Guard against faults while walking a corrupted stack.
		__try {
			a_captured = static_cast<std::uint16_t>(::RtlCaptureStackBackTrace(
				a_skipFrames,
				a_maxFrames,
				a_outFrames,
				nullptr));
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	std::pair<std::vector<boost::stacktrace::frame>, bool> safe_capture_stacktrace() noexcept
	{
		try {
			constexpr std::uint16_t MAX_DEPTH = 500;
			void* nativeFrames[MAX_DEPTH]{};
			std::uint16_t captured = 0;

			if (!safe_collect_native_frames(nativeFrames, MAX_DEPTH, 1, captured)) {
				return { {}, false };
			}

			std::vector<boost::stacktrace::frame> frames;
			frames.reserve(captured);
			for (std::uint16_t i = 0; i < captured; ++i) {
				frames.emplace_back(nativeFrames[i]);
			}

			return { std::move(frames), true };
		} catch (const std::bad_alloc&) {
			// Out of memory during stack capture - stack may be corrupted
			return { {}, false };
		} catch (...) {
			// Exception during stacktrace capture - stack is likely corrupted
			return { {}, false };
		}
	}

	Callstack::Callstack(const ::EXCEPTION_RECORD& a_except, const ::CONTEXT* a_context)
	{
		// Self-heal for an EXECUTE access violation (a call through a null or garbage function
		// pointer). RtlCaptureStackBackTrace, called from inside this handler,
		// would return only the handler + OS exception-dispatch frames, because the faulting
		// frame's RIP has no unwind metadata for the walk to cross. The faulting CALL did
		// push its return address at [RSP], whose code has valid unwind data, so reseed a reliable
		// unwind from there: the resulting frames ARE the real culprit chain. We replace the
		// captured frames entirely so every consumer (hybrid stack, throw location, thread role)
		// sees the corrected stack instead of the handler.
		const bool isInvalidCall =
			a_except.ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
			a_except.NumberParameters >= 1 &&
			a_except.ExceptionInformation[0] == 8;  // execute

		if (isInvalidCall && a_context) {
			// Left empty when nothing is recovered: a capture here would hold only handler frames.
			for (const auto addr : recover_invalid_call_stack(*a_context)) {
				_capturedFrames.emplace_back(addr);
			}
			_frames = std::span(_capturedFrames);
			return;
		}

		auto [capturedFrames, success] = safe_capture_stacktrace();
		_capturedFrames = std::move(capturedFrames);
		if (_capturedFrames.empty() && a_context) {
			for (const auto addr : unwind_from_context(*a_context)) {
				_capturedFrames.emplace_back(addr);
			}
		}

		try {
			// Handle empty stacktrace (indicates capture failure due to stack corruption)
			if (_capturedFrames.empty()) {
				_frames = std::span<const boost::stacktrace::frame>();
				return;
			}

			// Validate stacktrace has reasonable size to prevent memory issues
			if (_capturedFrames.size() > 10000) {
				// Truncate extremely large stack traces
				_frames = std::span(_capturedFrames.begin(), _capturedFrames.begin() + 1000);
				return;
			}

			const auto exceptionAddress = reinterpret_cast<std::uintptr_t>(a_except.ExceptionAddress);
			auto it = std::find_if(_capturedFrames.cbegin(), _capturedFrames.cend(), [&](auto&& a_elem) noexcept {
				try {
					return reinterpret_cast<std::uintptr_t>(a_elem.address()) == exceptionAddress;
				} catch (...) {
					// Invalid frame, skip
					return false;
				}
			});

			if (it == _capturedFrames.cend()) {
				it = _capturedFrames.cbegin();
			}

			_frames = std::span(it, _capturedFrames.cend());
		} catch (...) {
			// Fallback: create minimal safe frame span
			if (!_capturedFrames.empty()) {
				_frames = std::span(_capturedFrames.begin(), _capturedFrames.begin() + 1);
			} else {
				_frames = std::span<const boost::stacktrace::frame>();
			}
		}
	}

	void Callstack::print(spdlog::logger& a_log, std::span<const module_pointer> a_modules) const
	{
		print_probable_callstack(a_log, a_modules);
	}

	std::string Callstack::get_throw_location(std::span<const module_pointer> a_modules) const
	{
		// For C++ exceptions, the throw site is typically:
		// frame[0] = KERNELBASE.dll (RaiseException)
		// frame[1] = VCRUNTIME140.dll (_CxxThrowException)
		// frame[2] = actual throw site (or ThrowIfFailed wrapper)
		// We scan for the first non-system frame

		if (_frames.size() < 3) {
			return "";
		}

		try {
			for (std::size_t i = 0; i < std::min(_frames.size(), std::size_t(10)); ++i) {
				const auto& frame = _frames[i];
				const auto addr = frame.address();
				const auto mod = Introspection::get_module_for_pointer(addr, a_modules);

				if (mod) {
					const auto modName = mod->name();
					// Skip system frames
					if (modName.find("KERNELBASE") != std::string::npos ||
						modName.find("VCRUNTIME") != std::string::npos ||
						modName.find("ntdll") != std::string::npos ||
						modName.find("KERNEL32") != std::string::npos ||
						modName.find("ucrtbase") != std::string::npos) {
						continue;
					}

					// Found the throw site - get detailed info
					const auto frameAddr = reinterpret_cast<std::uintptr_t>(addr);
					const auto pdbDetails = Crash::PDB::pdb_details(mod->path(), frameAddr - mod->address());

					if (!pdbDetails.empty()) {
						return pdbDetails;
					} else {
						// No PDB, return module+offset
						return fmt::format("{}+{:07X}", mod->name(), frameAddr - mod->address());
					}
				}
			}
		} catch (...) {
			// Ignore errors
		}

		return "";
	}

	std::vector<std::string> Callstack::get_frame_info_strings(
		std::span<const module_pointer> a_modules,
		std::size_t a_max_frames) const
	{
		std::vector<std::string> results;
		const auto frame_count = std::min(_frames.size(), a_max_frames);
		results.reserve(frame_count);

		for (std::size_t i = 0; i < frame_count; ++i) {
			try {
				const auto& frame = _frames[i];
				const auto addr = frame.address();
				const auto mod = Introspection::get_module_for_pointer(addr, a_modules);
				if (mod) {
					results.push_back(fmt::format("{}{}", mod->name(), mod->frame_info(frame)));
				} else {
					results.push_back("<unknown>");
				}
			} catch (...) {
				results.push_back("<frame error>");
			}
		}

		return results;
	}

	std::vector<const void*> Callstack::get_frame_addresses(std::size_t a_max_frames) const
	{
		std::vector<const void*> results;
		const auto frame_count = std::min(_frames.size(), a_max_frames);
		results.reserve(frame_count);

		for (std::size_t i = 0; i < frame_count; ++i) {
			try {
				results.push_back(_frames[i].address());
			} catch (...) {
				results.push_back(nullptr);
			}
		}

		return results;
	}

	std::string Callstack::get_size_string(std::size_t a_size)
	{
		return fmt::to_string(fmt::to_string(a_size - 1).length());
	}

	std::string Callstack::get_format(std::size_t a_nameWidth) const
	{
		return "\t[{:>"s + get_size_string(_frames.size()) + "}] 0x{:012X} {:>"s + fmt::to_string(a_nameWidth) + "}{}"s;
	}

	void Callstack::print_probable_callstack(spdlog::logger& a_log, std::span<const module_pointer> a_modules) const
	{
		a_log.critical("PROBABLE CALL STACK:"sv);

		// Handle empty stacktrace case (indicates capture failure due to stack corruption)
		if (_frames.empty()) {
			a_log.critical("WARNING: Stack trace capture failed - the call stack was likely corrupted.");
			a_log.critical("         The crash information below may be incomplete or unavailable.");
			a_log.critical("         Unable to retrieve any stack frames due to stack corruption.");
			return;
		}

		// Limit stack frames to prevent excessive memory usage and processing time
		constexpr std::size_t MAX_FRAMES = 500;
		const auto frame_count = std::min(_frames.size(), MAX_FRAMES);
		if (_frames.size() > MAX_FRAMES) {
			a_log.critical("Stack trace truncated to {} frames (original: {})", MAX_FRAMES, _frames.size());
		}

		// Build frame data using shared DRY code
		std::vector<FrameData> frame_data;
		frame_data.reserve(frame_count);

		for (std::size_t i = 0; i < frame_count; ++i) {
			try {
				const auto& frame = _frames[i];
				const auto addr = frame.address();
				const auto mod = Introspection::get_module_for_pointer(addr, a_modules);

				const auto frame_info = mod ? [&]() {
					try {
						return mod->frame_info(frame);
					} catch (...) {
						return std::string("[frame info error]");
					}
				}() :
				                              ""s;

				frame_data.push_back({ addr, mod, frame_info });
			} catch (...) {
				// Invalid frame, add placeholder
				frame_data.push_back({ nullptr, nullptr, "[frame processing failed]"s });
			}
		}

		// Use shared printing logic (DRY)
		print_callstack_impl(a_log, frame_data, "\t"sv);
	}

	void Callstack::print_raw_callstack(spdlog::logger& a_log) const
	{
		a_log.critical("RAW CALL STACK:");

		const auto format = "\t[{:>"s + get_size_string(_frames.size()) + "}] 0x{:X}"s;

		for (std::size_t i = 0; i < _frames.size(); ++i) {
			a_log.critical(fmt::runtime(format), i, reinterpret_cast<std::uintptr_t>(_frames[i].address()));
		}
	}

	namespace
	{
		// Structure to hold information about a relevant game object found during crash analysis
		struct RelevantObject
		{
			std::size_t address;
			std::string full_analysis;  // Full introspection output
			std::string location;       // Register name or stack offset
			std::size_t distance;       // Lower = closer to exception (0 = in registers, 1+ = stack offset)
		};

		// Collection to store interesting objects found during analysis
		struct RelevantObjectsCollection
		{
			std::map<std::size_t, RelevantObject> objects;

			void add(std::size_t address, std::string full_analysis, std::string location, std::size_t distance)
			{
				if (address == 0) {
					return;
				}

				// Check if this address has game introspection data
				// FormIDs are always considered relevant as they imply successful introspection
				const bool is_form_id = full_analysis.starts_with("(FormID");
				if (!is_form_id && !Introspection::was_introspected(reinterpret_cast<const void*>(address))) {
					return;
				}

				// Skip cross-references ("See RSP+XX") - we only want the first full occurrence
				if (std::string_view(full_analysis).substr(0, full_analysis.find('\n')).find(" See ") != std::string_view::npos) {
					return;
				}

				// Keep the closest occurrence (smallest distance) for each unique address
				auto it = objects.find(address);
				if (it == objects.end()) {
					// First time seeing this address
					objects[address] = { address, std::move(full_analysis), std::move(location), distance };
				} else if (distance < it->second.distance) {
					// Found a closer occurrence, replace it
					it->second = { address, std::move(full_analysis), std::move(location), distance };
				}
				// Otherwise, keep the existing closer occurrence
			}

			std::vector<RelevantObject> get_sorted() const
			{
				std::vector<RelevantObject> sorted;
				sorted.reserve(objects.size());
				for (const auto& [addr, obj] : objects) {
					sorted.push_back(obj);
				}
				std::sort(sorted.begin(), sorted.end(),
					[](const RelevantObject& a, const RelevantObject& b) {
						return a.distance < b.distance;
					});
				return sorted;
			}
		};

		// Structure to buffer section output for reordering
		struct SectionBuffer
		{
			std::string name;
			std::stringstream content;

			SectionBuffer(std::string section_name) :
				name(std::move(section_name)) {}
		};

		std::optional<std::size_t> get_register_value(const ::CONTEXT& a_context, ZydisRegister reg)
		{
			const auto fullReg = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg);
			switch (fullReg) {
			case ZYDIS_REGISTER_RAX:
				return a_context.Rax;
			case ZYDIS_REGISTER_RBX:
				return a_context.Rbx;
			case ZYDIS_REGISTER_RCX:
				return a_context.Rcx;
			case ZYDIS_REGISTER_RDX:
				return a_context.Rdx;
			case ZYDIS_REGISTER_RSI:
				return a_context.Rsi;
			case ZYDIS_REGISTER_RDI:
				return a_context.Rdi;
			case ZYDIS_REGISTER_RBP:
				return a_context.Rbp;
			case ZYDIS_REGISTER_RSP:
				return a_context.Rsp;
			case ZYDIS_REGISTER_R8:
				return a_context.R8;
			case ZYDIS_REGISTER_R9:
				return a_context.R9;
			case ZYDIS_REGISTER_R10:
				return a_context.R10;
			case ZYDIS_REGISTER_R11:
				return a_context.R11;
			case ZYDIS_REGISTER_R12:
				return a_context.R12;
			case ZYDIS_REGISTER_R13:
				return a_context.R13;
			case ZYDIS_REGISTER_R14:
				return a_context.R14;
			case ZYDIS_REGISTER_R15:
				return a_context.R15;
			default:
				return std::nullopt;
			}
		}

		// Handle an EXECUTE access violation: a call/jmp through a null (or garbage)
		// function pointer. There is nothing to disassemble at the fault IP, and the reliable stack
		// unwinder cannot cross a frame whose RIP has no unwind metadata, so the probable callstack
		// dead-ends in the OS exception dispatcher and the CrashLogger/ntdll frames at the top are the
		// handler, not the cause. The faulting CALL did push its return address at [RSP], though, so
		// we reseed a reliable unwind from there to name the true caller chain.
		//
		// Returns true if the violation was such a call. The corrected call stack itself is produced
		// by Callstack (reseeded from [RSP]); here we only annotate WHY the stack was healed, so the
		// reader knows the OS-dispatch / CrashLogger handler frames were deliberately omitted.
		bool print_invalid_call_analysis(
			spdlog::logger& a_log,
			const ::EXCEPTION_RECORD& a_exception,
			const ::CONTEXT& a_context)
		{
			const auto ipValue = reinterpret_cast<std::uintptr_t>(a_exception.ExceptionAddress);
			const bool isExecute = a_exception.ExceptionInformation[0] == 8;
			if (!isExecute) {
				return false;
			}

			a_log.critical("ACCESS VIOLATION ANALYSIS:"sv);
			if (ipValue < 0x10000) {
				a_log.critical("\tRIP = 0x{:X} -- null function-pointer call (executed an unmapped address)."sv, ipValue);
			} else {
				a_log.critical("\tRIP = 0x{:X} -- call through a bad function pointer (executed an address that is not code)."sv, ipValue);
				a_log.critical("\tThe object the pointer came from was probably freed or overwritten."sv);
			}
			if (recover_invalid_call_stack(a_context).empty()) {
				a_log.critical("\tNo return address was found at [RSP], so the call stack below comes only from a"sv);
				a_log.critical("\tstack scan and may include leftovers of earlier calls."sv);
				return true;
			}
			a_log.critical("\tThe faulting frame has no unwind data, so the primary call stack below has"sv);
			a_log.critical("\tbeen reseeded from the return address at [RSP]; the OS exception-dispatch"sv);
			a_log.critical("\tand CrashLogger handler frames are omitted as they are not the cause."sv);
			return true;
		}

		// Windows reports both a non-canonical address and a rejected operand as an access to all ones.
		std::string_view explain_unreported_address(std::uint64_t a_address, ZydisInstructionCategory a_category)
		{
			constexpr int NON_ADDRESS_BITS = 16;
			const bool canonical = static_cast<std::uint64_t>(static_cast<std::int64_t>(a_address << NON_ADDRESS_BITS) >> NON_ADDRESS_BITS) == a_address;
			if (!canonical) {
				return "impossible address: the pointer was overwritten or never set"sv;
			}
			if (a_category == ZYDIS_CATEGORY_CALL || a_category == ZYDIS_CATEGORY_UNCOND_BR) {
				return "readable, but the function pointer stored there is an impossible address"sv;
			}
			return "possible address: the data there may be misaligned for this instruction"sv;
		}

		void print_access_violation_analysis(
			spdlog::logger& a_log,
			const ::EXCEPTION_RECORD& a_exception,
			const ::CONTEXT& a_context)
		{
			const auto ip = a_exception.ExceptionAddress;

			// EXECUTE access violations (a call/jmp through a bad function pointer)
			// have nothing to disassemble at the fault IP, so they are annotated separately (the
			// corrected call stack itself is reseeded inside Callstack).
			if (print_invalid_call_analysis(a_log, a_exception, a_context)) {
				return;
			}

			ZydisDisassembledInstruction instruction{};

			// Guard against reading invalid memory at ExceptionAddress
			// If IP itself is corrupt, ZydisDisassembleIntel could trigger secondary AV
			__try {
				if (!ZYAN_SUCCESS(ZydisDisassembleIntel(
						/* machine_mode:    */ ZYDIS_MACHINE_MODE_LONG_64,
						/* runtime_address: */ reinterpret_cast<ZyanU64>(ip),
						/* buffer:          */ reinterpret_cast<const ZyanU8*>(ip),
						/* length:          */ 16,
						/* instruction:     */ &instruction))) {
					return;
				}
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				// Failed to read instruction bytes; IP likely points to unmapped/protected memory
				a_log.critical("ACCESS VIOLATION ANALYSIS: Unable to disassemble instruction at 0x{:016X} (memory not readable)"sv,
					reinterpret_cast<std::uintptr_t>(ip));
				return;
			}

			a_log.critical("ACCESS VIOLATION ANALYSIS:"sv);
			a_log.critical("\tInstruction: {}"sv, instruction.text);

			for (std::size_t i = 0; i < instruction.info.operand_count; ++i) {
				const auto& operand = instruction.operands[i];
				if (operand.type != ZYDIS_OPERAND_TYPE_MEMORY) {
					continue;
				}

				const auto baseValue = get_register_value(a_context, operand.mem.base);
				const auto indexValue = get_register_value(a_context, operand.mem.index);
				const auto scale = operand.mem.scale;
				auto displacement = static_cast<std::int64_t>(operand.mem.disp.value);

				std::optional<std::uint64_t> effectiveAddress;
				if (baseValue) {
					// Use signed arithmetic to handle negative displacements correctly
					effectiveAddress = static_cast<std::uint64_t>(static_cast<std::intptr_t>(*baseValue) + displacement);
					if (indexValue && scale > 0) {
						effectiveAddress = *effectiveAddress + (*indexValue * scale);
					}
				}

				const auto baseName = ZydisRegisterGetString(operand.mem.base);
				const auto indexName = ZydisRegisterGetString(operand.mem.index);
				if (baseValue) {
					const bool suspicious = (*baseValue == std::numeric_limits<std::size_t>::max()) || (*baseValue < 0x10000);
					a_log.critical("\tBase Register: {} = 0x{:016X}{}"sv,
						baseName ? baseName : "<none>"sv,
						*baseValue,
						*baseValue == 0 ? " (null pointer)"sv :
						suspicious      ? " (likely invalid)"sv :
										  ""sv);
				}
				if (indexValue) {
					a_log.critical("\tIndex Register: {} = 0x{:016X}"sv,
						indexName ? indexName : "<none>"sv,
						*indexValue);
				}

				const auto faultAddress = a_exception.ExceptionInformation[1];
				if (effectiveAddress && *effectiveAddress != faultAddress) {
					a_log.critical("\tComputed Address: 0x{:016X} ({})"sv, *effectiveAddress,
						faultAddress == std::numeric_limits<std::size_t>::max() ? explain_unreported_address(*effectiveAddress, instruction.info.meta.category) :
																				  "differs from the reported address"sv);
				}
				break;
			}
		}

		void print_exception(spdlog::logger& a_log, const ::EXCEPTION_RECORD& a_exception, std::span<const module_pointer> a_modules, const std::string& a_throwLocation = "", const ::CONTEXT* a_context = nullptr)
		{
#define EXCEPTION_CASE(a_code) \
	case a_code:               \
		return " \"" #a_code "\""sv

			// For C++ exceptions, the ExceptionAddress points to RaiseException in KERNELBASE.dll
			// The actual throw site is in Parameter[3] (module base)
			// We'll display both for clarity
			const auto eptr = a_exception.ExceptionAddress;
			const auto eaddr = reinterpret_cast<std::uintptr_t>(a_exception.ExceptionAddress);

			const auto post = [&]() {
				const auto mod = Introspection::get_module_for_pointer(eptr, a_modules);
				if (mod) {
					const auto pdbDetails = Crash::PDB::pdb_details(mod->path(), eaddr - mod->address());
					const auto assembly = mod->assembly((const void*)eaddr);
					if (!pdbDetails.empty())
						return fmt::format(
							" {}+{:07X}\t{} | {}"sv,
							mod->name(),
							eaddr - mod->address(),
							assembly,
							pdbDetails);
					return fmt::format(" {}+{:07X}\t{}"sv, mod->name(), eaddr - mod->address(), assembly);
				} else {
					return ""s;
				}
			}();

			const auto exception = [&]() {
				switch (a_exception.ExceptionCode) {
					EXCEPTION_CASE(EXCEPTION_ACCESS_VIOLATION);
					EXCEPTION_CASE(EXCEPTION_ARRAY_BOUNDS_EXCEEDED);
					EXCEPTION_CASE(EXCEPTION_BREAKPOINT);
					EXCEPTION_CASE(EXCEPTION_DATATYPE_MISALIGNMENT);
					EXCEPTION_CASE(EXCEPTION_FLT_DENORMAL_OPERAND);
					EXCEPTION_CASE(EXCEPTION_FLT_DIVIDE_BY_ZERO);
					EXCEPTION_CASE(EXCEPTION_FLT_INEXACT_RESULT);
					EXCEPTION_CASE(EXCEPTION_FLT_INVALID_OPERATION);
					EXCEPTION_CASE(EXCEPTION_FLT_OVERFLOW);
					EXCEPTION_CASE(EXCEPTION_FLT_STACK_CHECK);
					EXCEPTION_CASE(EXCEPTION_FLT_UNDERFLOW);
					EXCEPTION_CASE(EXCEPTION_ILLEGAL_INSTRUCTION);
					EXCEPTION_CASE(EXCEPTION_IN_PAGE_ERROR);
					EXCEPTION_CASE(EXCEPTION_INT_DIVIDE_BY_ZERO);
					EXCEPTION_CASE(EXCEPTION_INT_OVERFLOW);
					EXCEPTION_CASE(EXCEPTION_INVALID_DISPOSITION);
					EXCEPTION_CASE(EXCEPTION_NONCONTINUABLE_EXCEPTION);
					EXCEPTION_CASE(EXCEPTION_PRIV_INSTRUCTION);
					EXCEPTION_CASE(EXCEPTION_SINGLE_STEP);
					EXCEPTION_CASE(EXCEPTION_STACK_OVERFLOW);
				case CPP_EXCEPTION_CODE:
					return " \"C++ Exception\""sv;
				case STATUS_INVALID_CRUNTIME_PARAMETER:
					return " \"STATUS_INVALID_CRUNTIME_PARAMETER\" (a C runtime function rejected its arguments)"sv;
				case STATUS_FATAL_APP_EXIT:
					return " \"STATUS_FATAL_APP_EXIT\" (abort() was called)"sv;
				default:
					return ""sv;
				}
			}();

			a_log.critical("Unhandled exception{} at 0x{:012X}{}"sv, exception, eaddr, post);

			// Log exception flags with description
			a_log.critical("Exception Flags: 0x{:08X}{}"sv, a_exception.ExceptionFlags,
				(a_exception.ExceptionFlags & EXCEPTION_NONCONTINUABLE) ? " (Non-continuable)" :
				(a_exception.ExceptionFlags == 0)                       ? " (Continuable)" :
																		  "");

			// Log additional exception information for specific exception types
			if (a_exception.ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
				const auto accessType = a_exception.ExceptionInformation[0] == 0 ? "read" :
				                        a_exception.ExceptionInformation[0] == 1 ? "write" :
				                        a_exception.ExceptionInformation[0] == 8 ? "execute" :
				                                                                   "unknown";
				const auto faultAddress = a_exception.ExceptionInformation[1];
				a_log.critical("Access Violation: Tried to {} memory at 0x{:012X}"sv, accessType, faultAddress);
				if (a_context) {
					print_access_violation_analysis(a_log, a_exception, *a_context);
				}
			} else if (a_exception.ExceptionCode == EXCEPTION_IN_PAGE_ERROR) {
				const auto accessType = a_exception.ExceptionInformation[0] == 0 ? "read" :
				                        a_exception.ExceptionInformation[0] == 1 ? "write" :
				                        a_exception.ExceptionInformation[0] == 8 ? "execute" :
				                                                                   "unknown";
				const auto faultAddress = a_exception.ExceptionInformation[1];
				const auto ntStatus = a_exception.ExceptionInformation[2];
				a_log.critical("In-Page Error: Tried to {} memory at 0x{:012X}, NTSTATUS: 0x{:08X}"sv, accessType, faultAddress, ntStatus);
			} else if (IsCppException(a_exception)) {
				// Parse and display C++ exception details
				// Wrap entire C++ exception parsing in try-catch to prevent secondary crashes
				try {
					if (const auto cppExInfo = ParseCppException(a_exception)) {
						a_log.critical("");
						a_log.critical("C++ EXCEPTION:");

						// Use existing introspection system to analyze the exception object
						try {
							const std::size_t addresses[] = { cppExInfo->objectAddress };
							const auto analysis = Introspection::analyze_data(addresses, a_modules, [](std::size_t) { return "C++ EXCEPTION"s; });

							if (!analysis.empty() && !analysis[0].empty()) {
								// The introspection system provides full type information with details
								a_log.critical("\tType: {}"sv, analysis[0]);
							} else {
								// Fallback to our manual parsing if introspection fails
								a_log.critical("\tType: {}"sv, cppExInfo->typeName);
							}
						} catch (...) {
							// If introspection fails, use fallback type name
							a_log.critical("\tType: {}"sv, cppExInfo->typeName);
						}

						// Always try to extract additional info from the exception object (e.g., HRESULT)
						try {
							if (cppExInfo->what) {
								a_log.critical("\tInfo: {}"sv, *cppExInfo->what);
							}
						} catch (...) {
							a_log.critical("\tInfo: <failed to extract>"sv);
						}

						// Show the throw location if available (extracted from callstack)
						try {
							if (!a_throwLocation.empty()) {
								a_log.critical("\tThrow Location: {}"sv, a_throwLocation);
							}
						} catch (...) {
							a_log.critical("\tThrow Location: <failed to format>"sv);
						}

						// Log module information
						try {
							const auto modulePtr = reinterpret_cast<const void*>(cppExInfo->moduleBase);
							const auto mod = Introspection::get_module_for_pointer(modulePtr, a_modules);
							if (mod) {
								a_log.critical("\tModule: {}"sv, mod->name());
							}
						} catch (...) {
							a_log.critical("\tModule: <failed to determine>"sv);
						}
					} else {
						a_log.critical("C++ Exception: Failed to parse exception details");
					}
				} catch (const std::exception& e) {
					a_log.critical("C++ Exception: Fatal error during parsing - {}"sv, e.what());
				} catch (...) {
					a_log.critical("C++ Exception: Fatal error during parsing (unknown exception)"sv);
				}
			} else if (a_exception.NumberParameters > 0) {
				a_log.critical("Exception Information Parameters:");
				for (std::size_t i = 0; i < a_exception.NumberParameters; ++i) {
					try {
						const auto param = a_exception.ExceptionInformation[i];
						const std::size_t params[] = { param };
						const auto analysis = Introspection::analyze_data(params, a_modules, [&](std::size_t) { return fmt::format("Parameter[{}]"sv, i); });

						if (!analysis.empty() && !analysis[0].empty()) {
							a_log.critical("\tParameter[{}]: 0x{:012X} {}"sv, i, param, analysis[0]);
						} else {
							a_log.critical("\tParameter[{}]: 0x{:012X}"sv, i, param);
						}
					} catch (...) {
						a_log.critical("\tParameter[{}]: <failed to analyze>"sv, i);
					}
				}
			}

			// Check for nested exceptions (with depth limit to prevent infinite recursion)
			static thread_local int exception_depth = 0;
			constexpr int MAX_EXCEPTION_DEPTH = 10;
			if (a_exception.ExceptionRecord && exception_depth < MAX_EXCEPTION_DEPTH) {
				a_log.critical("Nested Exception (depth {}):", exception_depth + 1);
				++exception_depth;
				try {
					print_exception(a_log, *a_exception.ExceptionRecord, a_modules, "", nullptr);
				} catch (...) {
					a_log.critical("Failed to process nested exception at depth {}", exception_depth);
				}
				--exception_depth;
			} else if (a_exception.ExceptionRecord && exception_depth >= MAX_EXCEPTION_DEPTH) {
				a_log.critical("Nested exception depth limit reached ({}), stopping recursion", MAX_EXCEPTION_DEPTH);
			}
#undef EXCEPTION_CASE
		}

		void print_xse_plugins(spdlog::logger& a_log, std::span<const module_pointer> a_modules)
		{
			a_log.critical("SKSE PLUGINS:"sv);

			const auto ci = [](std::string_view a_lhs, std::string_view a_rhs) {
				const auto cmp = _strnicmp(a_lhs.data(), a_rhs.data(), std::min(a_lhs.size(), a_rhs.size()));
				return cmp == 0 && a_lhs.length() != a_rhs.length() ? a_lhs.length() < a_rhs.length() : cmp < 0;
			};

			const auto modules = [&]() {
				std::set<std::string_view, decltype(ci)> result;
				for (const auto& mod : a_modules) {
					result.insert(mod->name());
				}

				return result;
			}();

			// Helper: attempt to read FileVersion string from version resource
			auto get_file_version_string = [&](const std::filesystem::path& filename) -> std::optional<std::string> {
				DWORD handle = 0;
				const auto pathW = filename.wstring();
				const auto size = GetFileVersionInfoSizeW(pathW.c_str(), &handle);
				if (size == 0)
					return std::nullopt;

				std::vector<std::byte> data(size);
				if (!GetFileVersionInfoW(pathW.c_str(), handle, size, data.data()))
					return std::nullopt;

				// Try StringFileInfo translation entry first
				struct LANGANDCODEPAGE
				{
					WORD wLanguage;
					WORD wCodePage;
				};
				LANGANDCODEPAGE* trans = nullptr;
				UINT transLen = 0;
				if (VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<LPVOID*>(&trans), &transLen) && transLen >= sizeof(LANGANDCODEPAGE)) {
					wchar_t block[64];
					swprintf(block, std::size(block), L"\\StringFileInfo\\%04x%04x\\FileVersion", trans[0].wLanguage, trans[0].wCodePage);
					LPWSTR value = nullptr;
					UINT valueLen = 0;
					if (VerQueryValueW(data.data(), block, reinterpret_cast<LPVOID*>(&value), &valueLen) && valueLen > 0) {
						std::wstring ws(value, valueLen);
						// trim trailing whitespace/newlines
						while (!ws.empty() && iswspace(ws.back())) ws.pop_back();
						return util::utf16_to_utf8(ws).value_or(std::string());
					}
				}

				// Fallback: use fixed file info
				VS_FIXEDFILEINFO* ffi = nullptr;
				UINT ffiLen = 0;
				if (VerQueryValueW(data.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &ffiLen) && ffi) {
					const auto major = HIWORD(ffi->dwFileVersionMS);
					const auto minor = LOWORD(ffi->dwFileVersionMS);
					const auto build = HIWORD(ffi->dwFileVersionLS);
					const auto rev = LOWORD(ffi->dwFileVersionLS);
					return fmt::format("{}.{}.{}.{}", major, minor, build, rev);
				}

				return std::nullopt;
			};

			struct PluginInfo
			{
				std::string name;
				std::optional<REL::Version> version;
				std::optional<std::string> version_str;  // fallback raw/string version
				std::string md5;
			};

			std::vector<PluginInfo> plugins;
			for (const auto& m : modules) {
				try {
					std::filesystem::path pluginDir{ Crash::PDB::sPluginPath };
					std::filesystem::path filename = pluginDir;
					filename.append(m);
					if (std::filesystem::exists(filename)) {
						try {
							plugins.push_back({ std::string(m), REL::GetFileVersion(filename.wstring()), std::nullopt });
						} catch (const std::exception&) {
							// Fallback: try to read whatever version string we can from the file resources
							auto vs = get_file_version_string(filename);
							if (vs) {
								plugins.push_back({ std::string(m), std::nullopt, *vs });
							} else {
								plugins.push_back({ std::string(m), std::nullopt, std::nullopt });
							}
						}
						plugins.back().md5 = Crash::FileHash::CachedMd5(filename);
					}
				} catch (const std::exception& e) {
					a_log.critical("Skipping module {}:{}"sv, m, e.what());
				} catch (...) {
					a_log.critical("Skipping module {}:<unknown error>"sv, m);
				}
			}
			std::sort(plugins.begin(), plugins.end(),
				[=](const PluginInfo& a_lhs, const PluginInfo& a_rhs) { return ci(a_lhs.name, a_rhs.name); });

			for (const auto& p : plugins) {
				if (p.version) {
					const auto ver = [&]() {
						if (p.version) {
							std::span view{ p.version->begin(), p.version->end() };
							const auto it = std::find_if(view.rbegin(), view.rend(),
								[](std::uint16_t a_val) noexcept { return a_val != 0; });
							if (it != view.rend()) {
								std::string result = " v";
								std::string_view pre;
								for (std::size_t i = 0; i < static_cast<std::size_t>(view.rend() - it); ++i) {
									result += pre;
									result += fmt::to_string(view[i]);
									pre = "."sv;
								}
								return result;
							}
						}
						return ""s;
					}();
					a_log.critical("\t{}{} md5:{}"sv, p.name, ver, p.md5);
				} else if (p.version_str) {
					a_log.critical("\t{} v{} md5:{}"sv, p.name, *p.version_str, p.md5);
				} else {
					a_log.critical("\t{} md5:{}"sv, p.name, p.md5);
				}
			}
		}

		void print_modules(spdlog::logger& a_log, std::span<const module_pointer> a_modules)
		{
			a_log.critical("MODULES:"sv);

			const auto format = [&]() {
				const auto width = [&]() {
					std::size_t max = 0;
					std::for_each(a_modules.begin(), a_modules.end(),
						[&](auto&& a_elem) { max = std::max(max, a_elem->name().length()); });
					return max;
				}();

				return "\t{:<"s + fmt::to_string(width) + "} 0x{:012X}"s;
			}();

			for (const auto& mod : a_modules) {
				a_log.critical(fmt::runtime(format), mod->name(), mod->address());
			}
		}

		void print_plugins(spdlog::logger& a_log)
		{
			a_log.critical("PLUGINS:"sv);

			const auto datahandler = RE::TESDataHandler::GetSingleton();
			if (datahandler) {
				const auto lightCount = datahandler->GetLoadedLightModCount();
				const auto modCount = datahandler->GetLoadedModCount();
				a_log.critical("\tLight: {}\tRegular: {}\tTotal: {}"sv, lightCount, modCount, lightCount + modCount);
				const auto& files = datahandler->GetLoadedMods();
				const auto& smallfiles = datahandler->GetLoadedLightMods();
				const auto fileFormat = [&]() {
					return "\t[{:>02X}]{:"s + (lightCount ? "5"s : "1"s) + "}{}"s;
				}();
				for (auto i = 0; i < modCount; i++) {
					const auto file = files[i];
					a_log.critical(fmt::runtime(fileFormat), file->GetCompileIndex(), "", file->GetFilename());
				}
				for (auto i = 0; i < lightCount; i++) {
					const auto file = smallfiles[i];
					a_log.critical("\t[FE:{:>03X}] {}"sv, file->GetSmallFileCompileIndex(), file->GetFilename());
				}
			}
		}

		void print_game_state(spdlog::logger& a_log)
		{
			a_log.critical("GAME STATE:"sv);
			for (const auto& line : GameState::Describe()) {
				a_log.critical("	{}"sv, line);
			}
		}

		void print_missing_masters(spdlog::logger& a_log)
		{
			const auto lines = MissingMasters::Diagnose();
			if (lines.empty())
				return;

			a_log.critical(""sv);
			for (const auto& line : lines) {
				a_log.critical("{}"sv, line);
			}
		}

		void print_relevant_objects_section(spdlog::logger& a_log, const RelevantObjectsCollection& collection)
		{
			a_log.critical("POSSIBLE RELEVANT OBJECTS:"sv);

			try {
				const auto sortedObjects = collection.get_sorted();

				// Print up to 128 most relevant objects
				constexpr std::size_t MAX_OBJECTS = 128;
				const auto objectCount = std::min(sortedObjects.size(), MAX_OBJECTS);

				if (objectCount == 0) {
					a_log.critical("\tNone found"sv);
				} else {
					for (std::size_t i = 0; i < objectCount; ++i) {
						const auto& obj = sortedObjects[i];
						// Simplify the full analysis for concise display
						const auto simplified = Introspection::simplify_for_relevant_objects(obj.full_analysis);
						if (!simplified.empty()) {
							a_log.critical("\t{}: {}"sv, obj.location, simplified);
						}
					}
					if (sortedObjects.size() > MAX_OBJECTS) {
						a_log.critical("\t... and {} more (truncated)"sv, sortedObjects.size() - MAX_OBJECTS);
					}
				}
			} catch (const std::exception& e) {
				a_log.critical("\tFailed to print objects: {}"sv, e.what());
			} catch (...) {
				a_log.critical("\tFailed to print objects: unknown error"sv);
			}
		}

		void print_model_loading_section(spdlog::logger& a_log, std::int64_t a_faultTicks, const ::CONTEXT& a_context)
		{
			// Diagnostic-only: each source is read on its own so a failure in one never hides the other or the rest of the log.
			Crash::ModelDemandTracker::Report report;
			try {
				report = Crash::ModelDemandTracker::get_report(a_faultTicks);
			} catch (...) {}

			std::vector<ModelPathLookup::Hit> hits;
			try {
				constexpr std::size_t MAX_HITS = 8;
				if (const auto stack = get_stack_info(a_context))
					hits = ModelPathLookup::FindPathsOnStack(*stack, MAX_HITS);
			} catch (...) {}

			if (hits.empty() && report.requests.empty())
				return;

			a_log.critical(""sv);
			a_log.critical("MODEL LOADING (this thread):"sv);

			if (!hits.empty()) {
				a_log.critical("\tloading now (resource ids on the stack, innermost first):"sv);
				for (const auto& hit : hits) {
					a_log.critical("\t\t[RSP+0x{:X}] {}"sv, hit.stackOffset, hit.path);
				}
			}

			if (!report.requests.empty()) {
				if (report.inFlight) {
					a_log.critical("\tcrashed inside Demand (newest first):"sv);
				} else {
					a_log.critical("\trecent Demand requests (newest first):"sv);
				}
				for (const auto& request : report.requests) {
					a_log.critical("\t\t{:>9.3f} ms ago  {}{}"sv, request.ageMs, request.path, request.active ? "  (in progress)"sv : ""sv);
				}
			}
		}

		[[nodiscard]] bool is_hyperv_host() noexcept
		{
			int regs[4]{};
			__cpuid(regs, 0x40000000);
			char vendor[13]{};
			std::memcpy(vendor, &regs[1], 12);
			if ("Microsoft Hv"sv != vendor) {
				return false;
			}
			__cpuid(regs, 0x40000003);
			return (regs[1] & 1) != 0;  // CreatePartitions: only the root partition has it
		}

		void print_sysinfo(spdlog::logger& a_log)
		{
			a_log.critical("SYSTEM SPECS:"sv);

			const auto os = iware::system::OS_info();
			a_log.critical("\tOS: {} v{}.{}.{}"sv, os.full_name, os.major, os.minor, os.patch);

			a_log.critical("\tCPU: {} {}"sv, iware::cpu::vendor(), iware::cpu::model_name());

			// Add CPU core information
			try {
				const auto cores = iware::cpu::quantities();
				a_log.critical("\tCPU Cores: {} logical, {} physical, {} packages"sv, cores.logical, cores.physical, cores.packages);
			} catch (...) {
				a_log.critical("\tCPU Cores: Unable to determine"sv);
			}

			const auto vendor = [](iware::gpu::vendor_t a_vendor) {
				using vendor_t = iware::gpu::vendor_t;
				switch (a_vendor) {
				case vendor_t::intel:
					return "Intel"sv;
				case vendor_t::amd:
					return "AMD"sv;
				case vendor_t::nvidia:
					return "Nvidia"sv;
				case vendor_t::microsoft:
					return "Microsoft"sv;
				case vendor_t::qualcomm:
					return "Qualcomm"sv;
				case vendor_t::unknown:
				default:
					return "Unknown"sv;
				}
			};

			std::vector<std::string> gpus;  // Windows can list one GPU several times
			for (const auto& gpu : iware::gpu::device_properties()) {
				auto name = fmt::format("{} {}"sv, vendor(gpu.vendor), gpu.name);
				if (std::find(gpus.begin(), gpus.end(), name) == gpus.end()) {
					a_log.critical("\tGPU #{}: {}"sv, gpus.size() + 1, name);
					gpus.push_back(std::move(name));
				}
			}

			const auto gibibyte = [](std::uint64_t a_bytes) {
				constexpr double factor = 1024 * 1024 * 1024;
				return static_cast<double>(a_bytes) / factor;
			};

			const auto mem = iware::system::memory();
			a_log.critical("\tPHYSICAL MEMORY: {:.02f} GB/{:.02f} GB"sv,
				gibibyte(mem.physical_total - mem.physical_available), gibibyte(mem.physical_total));
			MEMORYSTATUSEX commit{ .dwLength = sizeof(commit) };
			if (::GlobalMemoryStatusEx(&commit)) {
				a_log.critical("\tCOMMITTED MEMORY: {:.02f} GB/{:.02f} GB (RAM + page file)"sv,
					gibibyte(commit.ullTotalPageFile - commit.ullAvailPageFile), gibibyte(commit.ullTotalPageFile));
			}

			// Process memory usage
			try {
				PROCESS_MEMORY_COUNTERS_EX pmc;
				if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
					a_log.critical("\tPROCESS MEMORY: Working Set: {:.02f} MB, Private: {:.02f} MB, Peak: {:.02f} MB"sv,
						static_cast<double>(pmc.WorkingSetSize) / (1024 * 1024),
						static_cast<double>(pmc.PrivateUsage) / (1024 * 1024),
						static_cast<double>(pmc.PeakWorkingSetSize) / (1024 * 1024));
					a_log.critical("\tPAGE FAULTS: {}"sv, pmc.PageFaultCount);
				}
			} catch (...) {
				a_log.critical("\tPROCESS MEMORY: Unable to determine"sv);
			}

			//https://forums.unrealengine.com/t/how-to-get-vram-usage-via-c/218627/2
			try {
				IDXGIFactory4* pFactory{};
				HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void**)&pFactory);
				if (FAILED(hr)) {
					a_log.critical("\tGPU MEMORY: Failed to create DXGI factory (HRESULT: {:#x})"sv, static_cast<uint32_t>(hr));
					return;
				}

				IDXGIAdapter3* adapter{};
				hr = pFactory->EnumAdapters(0, reinterpret_cast<IDXGIAdapter**>(&adapter));
				if (FAILED(hr)) {
					a_log.critical("\tGPU MEMORY: Failed to enumerate adapter (HRESULT: {:#x})"sv, static_cast<uint32_t>(hr));
					pFactory->Release();
					return;
				}

				DXGI_QUERY_VIDEO_MEMORY_INFO videoMemoryInfo;
				hr = adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &videoMemoryInfo);
				if (FAILED(hr)) {
					a_log.critical("\tGPU MEMORY: Failed to query video memory (HRESULT: {:#x})"sv, static_cast<uint32_t>(hr));
				} else {
					a_log.critical("\tGPU MEMORY: {:.02f}/{:.02f} GB"sv, gibibyte(videoMemoryInfo.CurrentUsage),
						gibibyte(videoMemoryInfo.Budget));
				}

				adapter->Release();
				pFactory->Release();
			} catch (const std::exception& e) {
				a_log.critical("\tGPU MEMORY: Exception occurred: {}"sv, e.what());
			} catch (...) {
				a_log.critical("\tGPU MEMORY: Unknown exception occurred"sv);
			}

			// Detect VM. VMAware reports a PC that hosts Hyper-V as a guest.
			if (!is_hyperv_host() && VM::detect(VM::DISABLE(VM::GAMARUE))) {
				a_log.critical("\tDetected Virtual Machine: {} ({}%)"sv, VM::brand(VM::MULTIPLE), VM::percentage());
			}
		}

		void print_process_info(spdlog::logger& a_log)
		{
			a_log.critical("PROCESS INFO:"sv);

			// Process ID and thread info
			const auto pid = GetCurrentProcessId();
			const auto tid = GetCurrentThreadId();
			a_log.critical("\tProcess ID: {}"sv, pid);
			a_log.critical("\tCrash Thread ID: {}"sv, tid);

			// Process uptime
			try {
				FILETIME creation_time, exit_time, kernel_time, user_time;
				if (GetProcessTimes(GetCurrentProcess(), &creation_time, &exit_time, &kernel_time, &user_time)) {
					FILETIME current_time;
					GetSystemTimeAsFileTime(&current_time);

					ULARGE_INTEGER creation, current;
					creation.LowPart = creation_time.dwLowDateTime;
					creation.HighPart = creation_time.dwHighDateTime;
					current.LowPart = current_time.dwLowDateTime;
					current.HighPart = current_time.dwHighDateTime;

					const auto uptime_ms = (current.QuadPart - creation.QuadPart) / 10000;  // Convert to milliseconds
					const auto uptime_sec = uptime_ms / 1000;
					const auto hours = uptime_sec / 3600;
					const auto minutes = (uptime_sec % 3600) / 60;
					const auto seconds = uptime_sec % 60;

					a_log.critical("\tProcess Uptime: {:02}:{:02}:{:02} ({}ms)"sv, hours, minutes, seconds, uptime_ms);
				}
			} catch (...) {
				a_log.critical("\tProcess Uptime: Unable to determine"sv);
			}

			// Working directory
			try {
				wchar_t current_dir[MAX_PATH];
				if (GetCurrentDirectoryW(MAX_PATH, current_dir)) {
					const std::wstring wdir(current_dir);
					const std::string dir = util::utf16_to_utf8(wdir).value_or(std::string());
					a_log.critical("\tWorking Directory: {}"sv, dir);
				}
			} catch (...) {
				a_log.critical("\tWorking Directory: Unable to determine"sv);
			}

			// Command line and executable information
			try {
				const auto cmd_line = GetCommandLineA();
				if (cmd_line) {
					a_log.critical("\tCommand Line: {}"sv, cmd_line);
				}

				// Extract executable path and provide file details
				wchar_t exePath[MAX_PATH];
				if (GetModuleFileNameW(nullptr, exePath, MAX_PATH)) {
					const std::filesystem::path exe_path(exePath);
					const auto hash = Crash::FileHash::CachedMd5(exe_path);
					a_log.critical("\tExecutable MD5: {}"sv, hash);

					// Also get file size and timestamp
					std::error_code ec;
					const auto file_size = std::filesystem::file_size(exe_path, ec);
					if (!ec) {
						a_log.critical("\tExecutable Size: {} bytes"sv, file_size);
					}

					const auto file_time = std::filesystem::last_write_time(exe_path, ec);
					if (!ec) {
						// Convert to time_t for logging
						const auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
							file_time - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
						const auto time_t_val = std::chrono::system_clock::to_time_t(sctp);
						std::tm tm_val{};
						if (localtime_s(&tm_val, &time_t_val) == 0) {
							a_log.critical("\tExecutable Modified: {:04}-{:02}-{:02} {:02}:{:02}:{:02}"sv,
								tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
								tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec);
						}
					}
				}
			} catch (...) {
				a_log.critical("\tCommand Line/Executable Info: <error retrieving>"sv);
			}

			// Process privilege level
			try {
				HANDLE token;
				if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
					TOKEN_ELEVATION elevation;
					DWORD size;
					if (GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size)) {
						a_log.critical("\tElevated: {}"sv, elevation.TokenIsElevated ? "Yes" : "No");
					}
					CloseHandle(token);
				}
			} catch (...) {
				a_log.critical("\tElevated: Unable to determine"sv);
			}
		}

		bool contains_case_insensitive(std::string_view haystack, std::string_view needle)
		{
			if (needle.empty()) {
				return false;
			}
			auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
				[](char a, char b) {
					return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
				});
			return it != haystack.end();
		}

		void print_thread_context(spdlog::logger& a_log, const Callstack* a_callstack, std::span<const module_pointer> a_modules)
		{
			a_log.critical("THREAD CONTEXT (HEURISTIC):"sv);

			if (!a_callstack) {
				a_log.critical("\tUnavailable"sv);
				return;
			}

			const auto frames = a_callstack->get_frame_info_strings(a_modules, 50);

			std::vector<std::string> indicators;
			auto add_indicator = [&](std::string_view label) {
				if (std::find(indicators.begin(), indicators.end(), label) == indicators.end()) {
					indicators.emplace_back(label);
				}
			};
			if (::GetCurrentThreadId() == mainThreadId) {
				add_indicator("Main thread"sv);
			}

			const auto settings = Settings::GetSingleton();
			if (settings) {
				for (const auto& [label, keywords] : settings->GetDebug().threadContextHeuristics) {
					for (const auto& frame : frames) {
						for (const auto& keyword : keywords) {
							if (contains_case_insensitive(frame, keyword)) {
								add_indicator(label);
								goto next_label;  // Found match for this label, skip to next label
							}
						}
					}
next_label:;
				}
			}

			const auto priority = GetThreadPriority(GetCurrentThread());
			a_log.critical("\tThread Priority: {}"sv, priority);

			if (indicators.empty()) {
				a_log.critical("\tLikely Role: Unknown (worker thread)"sv);
				return;
			}

			std::string joined;
			for (std::size_t i = 0; i < indicators.size(); ++i) {
				if (i > 0) {
					joined += ", ";
				}
				joined += indicators[i];
			}
			a_log.critical("\tLikely Role: {}"sv, joined);
		}

		std::vector<const void*> get_crash_frames(const Callstack& a_callstack, const ::CONTEXT& a_context, std::span<const module_pointer> a_modules)
		{
			auto frames = a_callstack.get_frame_addresses();
			if (frames.empty()) {
				if (const auto stack = get_stack_info(a_context)) {
					frames = scan_stack_for_frames(*stack, a_modules);
				}
			}
			return frames;
		}

		void print_main_thread(spdlog::logger& a_log, std::span<const void* const> a_crashFrames, std::span<const module_pointer> a_modules)
		{
			if (mainThreadId == 0 || mainThreadId == ::GetCurrentThreadId()) {
				return;
			}
			const auto exe = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
			for (const auto address : a_crashFrames) {
				const auto mod = Introspection::get_module_for_pointer(address, a_modules);
				if (mod && (mod->address() == exe || contains_case_insensitive(mod->path(), "SKSE/Plugins"sv))) {
					return;
				}
			}
			const auto data = CollectThreadData(mainThreadId, 0, a_modules, {}, {});
			if (!data) {
				return;
			}
			a_log.critical(""sv);
			a_log.critical("MAIN THREAD (the crashed thread ran no game or plugin code; this one may show what the game was doing):"sv);
			print_thread_stack(a_log, *data, a_modules);
		}

		void print_vrinfo(spdlog::logger& a_log)
		{
			static auto openvr = GetModuleHandle(L"openvr_api");  // dynamically attach to open_vr
			if (openvr) {
				static auto _VR_GetGenericInterface = reinterpret_cast<decltype(&VR_GetGenericInterface)>(GetProcAddress(openvr, "VR_GetGenericInterface"));
				static auto _VR_IsHmdPresent = reinterpret_cast<decltype(&VR_IsHmdPresent)>(GetProcAddress(openvr, "VR_IsHmdPresent"));
				static auto _VR_IsRuntimeInstalled = reinterpret_cast<decltype(&VR_IsRuntimeInstalled)>(GetProcAddress(openvr, "VR_IsRuntimeInstalled"));
				if (_VR_GetGenericInterface && _VR_IsHmdPresent && _VR_IsRuntimeInstalled && _VR_IsHmdPresent() && _VR_IsRuntimeInstalled()) {
					a_log.critical("VR SPECS:"sv);
					// Loading the SteamVR Runtime
					EVRInitError eError = VRInitError_None;
					auto HMD = (IVRSystem*)_VR_GetGenericInterface(IVRSystem_Version, &eError);

					if (eError != VRInitError_None) {
						const auto error_name = magic_enum::enum_name(eError);
						if (!error_name.empty()) {
							a_log.critical("\tUnable to initialize VR runtime: {} ({})"sv, error_name, static_cast<int>(eError));
						} else {
							a_log.critical("\tUnable to initialize VR runtime (Error: {})"sv, static_cast<int>(eError));
						}
						return;
					}

					// Find the actual HMD device by scanning all tracked devices
					// Don't assume k_unTrackedDeviceIndex_Hmd (0) is correct - with driver conflicts
					// or certain configurations, the wrong device may be at index 0
					TrackedDeviceIndex_t hmdIndex = k_unTrackedDeviceIndex_Hmd;
					for (TrackedDeviceIndex_t i = 0; i < k_unMaxTrackedDeviceCount; ++i) {
						if (HMD->IsTrackedDeviceConnected(i) && HMD->GetTrackedDeviceClass(i) == TrackedDeviceClass_HMD) {
							hmdIndex = i;
							if (i != k_unTrackedDeviceIndex_Hmd) {
								a_log.critical("\tNote: HMD found at device index {} instead of expected index 0"sv, i);
							}
							break;
						}
					}

					// Helper lambda for safe string property retrieval
					const auto get_string_prop = [&](ETrackedDeviceProperty prop, const std::string& name) {
						try {
							char propValue[k_unMaxPropertyStringSize] = {};
							ETrackedPropertyError error = TrackedProp_Success;
							HMD->GetStringTrackedDeviceProperty(hmdIndex, prop, propValue, std::size(propValue), &error);
							if (error == TrackedProp_UnknownProperty) {
								return;
							}

							if (error == TrackedProp_Success && propValue[0] != '\0') {
								a_log.critical("\t{}: {}"sv, name, propValue);
							} else {
								const auto error_name = magic_enum::enum_name(error);
								if (!error_name.empty() && error != TrackedProp_Success) {
									a_log.critical("\t{}: <error: {}>"sv, name, error_name);
								} else {
									a_log.critical("\t{}: <unavailable>"sv, name);
								}
							}
						} catch (...) {
							a_log.critical("\t{}: <exception>"sv, name);
						}
					};

					// Helper lambda for safe float property retrieval
					const auto get_float_prop = [&](ETrackedDeviceProperty prop, const std::string& name, float scale = 1.0f) {
						try {
							ETrackedPropertyError error = TrackedProp_Success;
							float value = HMD->GetFloatTrackedDeviceProperty(hmdIndex, prop, &error);

							if (error == TrackedProp_Success) {
								a_log.critical("\t{}: {:.2f}"sv, name, value * scale);
							} else {
								const auto error_name = magic_enum::enum_name(error);
								if (!error_name.empty()) {
									a_log.critical("\t{}: <error: {}>"sv, name, error_name);
								} else {
									a_log.critical("\t{}: <unavailable>"sv, name);
								}
							}
						} catch (...) {
							a_log.critical("\t{}: <exception>"sv, name);
						}
					};

					// Helper lambda for safe bool property retrieval
					const auto get_bool_prop = [&](ETrackedDeviceProperty prop, const std::string& name) {
						try {
							ETrackedPropertyError error = TrackedProp_Success;
							bool value = HMD->GetBoolTrackedDeviceProperty(hmdIndex, prop, &error);

							if (error == TrackedProp_Success) {
								a_log.critical("\t{}: {}"sv, name, value ? "Yes" : "No");
							} else {
								const auto error_name = magic_enum::enum_name(error);
								if (!error_name.empty()) {
									a_log.critical("\t{}: <error: {}>"sv, name, error_name);
								} else {
									a_log.critical("\t{}: <unavailable>"sv, name);
								}
							}
						} catch (...) {
							a_log.critical("\t{}: <exception>"sv, name);
						}
					};

					// Essential crash-relevant VR information
					get_string_prop(Prop_ModelNumber_String, "Model");
					get_string_prop(Prop_ManufacturerName_String, "Manufacturer");
					get_string_prop(Prop_HardwareRevision_String, "Hardware Revision");
					get_string_prop(Prop_DriverVersion_String, "Driver Version");
					get_string_prop(Prop_RenderModelName_String, "Render Model");
					get_string_prop(Prop_TrackingSystemName_String, "Tracking System");

					// Performance-critical display properties
					get_float_prop(Prop_DisplayFrequency_Float, "Display Frequency (Hz)");
					get_float_prop(Prop_UserIpdMeters_Float, "IPD (mm)", 1000.0f);

					// Get render target resolution (critical for performance analysis)
					try {
						uint32_t renderWidth = 0, renderHeight = 0;
						HMD->GetRecommendedRenderTargetSize(&renderWidth, &renderHeight);
						if (renderWidth > 0 && renderHeight > 0) {
							a_log.critical("\tRender Target Size: {}x{}"sv, renderWidth, renderHeight);
						} else {
							a_log.critical("\tRender Target Size: <unavailable>"sv);
						}
					} catch (...) {
						a_log.critical("\tRender Target Size: <error>"sv);
					}
				}
			}
		}

#undef SETTING_CASE

		// Crash analysis walks arbitrary, possibly corrupted game memory and can hang
		// (locks, bad linked lists, slow symbol loads). A hung handler freezes the game
		// with an incomplete log, so a watchdog records where it stuck and ends the process.
		constexpr DWORD HANDLER_TIMEOUT_MS = 120'000;
		constexpr DWORD LOADER_LOCK_TIMEOUT_MS = 60'000;
		constexpr DWORD LOADER_LOCK_WAIT_MS = 3'000;
		constexpr std::size_t MAX_FALLBACK_FRAMES = 64;
		std::atomic<DWORD> handlerTimeoutMs{ HANDLER_TIMEOUT_MS };
		std::atomic_bool handlerDone{ false };
		HANDLE handlerStartEvent{ nullptr };

		DWORD WINAPI HandlerWatchdog(LPVOID) noexcept
		{
			// Created at install time: starting a thread inside a crashing process is unreliable.
			::WaitForSingleObject(handlerStartEvent, INFINITE);
			for (DWORD waited = 0; waited < handlerTimeoutMs.load() || ::IsDebuggerPresent(); waited += 250) {
				if (handlerDone.load()) {
					return 0;
				}
				::Sleep(250);
			}
			if (handlerDone.load()) {
				return 0;
			}
			char msg[128]{};
			std::snprintf(msg, sizeof(msg), "===== CRASH LOGGER TIMEOUT =====\nCrash analysis did not finish within %lu s.",
				handlerTimeoutMs.load() / 1000);
			HandlerGuard::AppendNote(msg);
			::TerminateProcess(::GetCurrentProcess(), EXIT_FAILURE);
			return 0;
		}

		// Ends a report whose handler threw. The note repeats the captured stack, which may not be printed yet.
		void report_internal_error(std::shared_ptr<spdlog::logger>& a_log, std::filesystem::path& a_logPath, std::string_view a_error) noexcept
		{
			try {
				if (!a_log) {
					std::tie(a_log, a_logPath) = get_timestamped_log("crash-"sv, "crash log"s);
					HandlerGuard::SetLogPath(a_logPath.c_str());
				}
				a_log->flush();
				HandlerGuard::AppendNote(fmt::format("===== CRASH LOGGER INTERNAL ERROR =====\n{}", a_error).c_str());
			} catch (...) {
				::TerminateProcess(::GetCurrentProcess(), EXIT_FAILURE);
			}
		}

		std::int32_t __stdcall UnhandledExceptions(::EXCEPTION_POINTERS* a_exception) noexcept
		{
			// Stack overflow path: when the original crash is a stack overflow, the
			// thread has run past its guard page, so any subsequent code that pushes
			// non-trivial stack frames (notably safe_capture_stacktrace's 4 KB local
			// buffer + boost::stacktrace symbol resolution) faults again and we lose
			// the report. _resetstkoflw() commits a fresh guard page so the rest of
			// the handler has stack to run on. Must be called as early as possible.
			if (a_exception && a_exception->ExceptionRecord &&
				a_exception->ExceptionRecord->ExceptionCode == static_cast<DWORD>(EXCEPTION_STACK_OVERFLOW)) {
				::_resetstkoflw();
			}

			Crash::Breadcrumb::Mark(Crash::Breadcrumb::Kind::HandlerEntered,
				a_exception && a_exception->ExceptionRecord ? a_exception->ExceptionRecord->ExceptionCode : 0,
				a_exception && a_exception->ExceptionRecord ? reinterpret_cast<std::uintptr_t>(a_exception->ExceptionRecord->ExceptionAddress) : 0);
			Crash::FreezeWatchdog::StopForCrash();
			const bool faultInSymbolLookup = Crash::PDB::BeginCrashReport();
			const auto faultTicks = Crash::ModelDemandTracker::now_ticks();

			// Install the SEH-to-C++ exception translator
			_set_se_translator(seh_translator);

			std::filesystem::path crashLogPath;
			std::shared_ptr<spdlog::logger> log;
			bool limitedSystem = false;

			try {
				const auto& debugConfig = Settings::GetSingleton()->GetDebug();
				if (debugConfig.waitForDebugger) {
					while (!IsDebuggerPresent()) {
					}
					if (IsDebuggerPresent())
						DebugBreak();
				}
				if (handlerStartEvent) {
					::SetEvent(handlerStartEvent);  // start the watchdog before any analysis can hang
				}
				// The first thread in owns the report until it ends the process, uploads included. A fault
				// inside the handler on that thread ends the process (the log is flushed per section).
				static std::atomic<DWORD> owner{ 0 };
				DWORD current = 0;
				if (!owner.compare_exchange_strong(current, ::GetCurrentThreadId())) {
					if (current != ::GetCurrentThreadId()) {
						::Sleep(INFINITE);
					}
					char msg[160]{};
					std::snprintf(msg, sizeof(msg), "===== CRASH LOGGER INTERNAL ERROR =====\nThe crash handler itself crashed: exception 0x%08lX at 0x%p.",
						a_exception->ExceptionRecord->ExceptionCode, a_exception->ExceptionRecord->ExceptionAddress);
					HandlerGuard::AppendNote(msg);
					::TerminateProcess(::GetCurrentProcess(), EXIT_FAILURE);
				}
				HandlerGuard::ContainCrtFailures();

				// Create the log file before anything else so a failure later still leaves a file.
				auto [logPtr, logPath] = get_timestamped_log("crash-"sv, "crash log"s);
				log = logPtr;
				crashLogPath = logPath;
				Crash::Breadcrumb::Mark(Crash::Breadcrumb::Kind::LogOpened);
				HandlerGuard::SetLogPath(logPath.c_str());

				const auto modules = Modules::get_loaded_modules();
				const std::span cmodules{ modules.begin(), modules.end() };

				std::optional<Callstack> callstack;
				try {
					callstack.emplace(*a_exception->ExceptionRecord, a_exception->ContextRecord);
					for (const auto address : get_crash_frames(*callstack, *a_exception->ContextRecord, cmodules) | std::views::take(MAX_FALLBACK_FRAMES)) {
						const auto mod = Introspection::get_module_for_pointer(address, cmodules);
						HandlerGuard::AddFallbackFrame(mod ? mod->name() : "<no module>"sv,
							reinterpret_cast<std::uintptr_t>(address) - (mod ? mod->address() : 0));
					}
				} catch (...) {
					// Callstack construction failed, continue without it
				}

				const bool shuttingDown = HandlerGuard::ProcessShuttingDown();
				const bool loaderLockStuck = !shuttingDown && HandlerGuard::LoaderLockStuck(LOADER_LOCK_WAIT_MS);
				if (loaderLockStuck) {
					Crash::PDB::AvoidDllLoads();
					handlerTimeoutMs = LOADER_LOCK_TIMEOUT_MS;
				}
				limitedSystem = shuttingDown || loaderLockStuck;

				// Clean up old logs
				const auto& debug = Settings::GetSingleton()->GetDebug();
				clean_old_files(logPath.parent_path(), "crash-"sv, ".log", debug.maxCrashLogs, ".dmp");
				clean_old_files(logPath.parent_path(), "crash-"sv, ".dmp", debug.maxMinidumps);

				// Write minidump if requested
				if (debug.crashLogWriteMinidump && loaderLockStuck) {
					log->critical("Minidump skipped: Windows cannot write one while another thread holds the loader lock."sv);
				} else if (debug.crashLogWriteMinidump) {
					HandlerGuard::SetSection("write_minidump");
					try {
						auto dumpPath = logPath;
						dumpPath.replace_extension(".dmp");
						if (write_minidump(dumpPath, a_exception)) {
							log->critical("Minidump written to: {}", dumpPath.string());
						} else {
							log->critical("Failed to write minidump to: {}", dumpPath.string());
						}
					} catch (...) {
						log->critical("Exception while writing minidump");
					}
				}

				// Collection to gather relevant objects during analysis
				RelevantObjectsCollection relevantObjects;

				const auto print = [&](auto&& a_functor, std::string a_name = "", bool a_separate = true) {
					if (a_separate)
						log->critical(""sv);
					try {
						HandlerGuard::SetSection(a_name);
						auto start = std::chrono::steady_clock::now();

						a_functor();

						auto elapsed = std::chrono::steady_clock::now() - start;
						if (elapsed > std::chrono::seconds(5)) {
							logger::warn("Crash report section {} took {:.1f} s"sv, a_name,
								std::chrono::duration<double>(elapsed).count());
						}
					} catch (const std::exception& e) {
						log->critical("\t{}:\t{}"sv, a_name, e.what());
					} catch (...) {
						log->critical("\t{}:\tERROR"sv, a_name);
					}
					log->flush();
				};

				// Use common header logging function for crash info
				log_common_header_info(*log, ""sv, "CRASH TIME:"sv);
				if (faultInSymbolLookup) {
					log->critical("Symbol names are omitted: the crash happened inside a Crash Logger symbol lookup."sv);
				}
				if (loaderLockStuck) {
					log->critical("System details are omitted: another thread holds the Windows loader lock."sv);
				}
				if (shuttingDown) {
					log->critical("The game was already exiting when this crash happened; system details are omitted."sv);
				}
				log->flush();

				// Check for problematic modules early in crash log (for visibility in isolated crash log files)
				if (auto warning = find_problematic_module(cmodules)) {
					log_problematic_module_warning(*log, *warning, true, false);
					log->flush();
				}

				std::string throwLocation;
				if (callstack && IsCppException(*a_exception->ExceptionRecord)) {
					HandlerGuard::SetSection("throw_location");
					throwLocation = callstack->get_throw_location(cmodules);
				}

				print([&]() { print_exception(*log, *a_exception->ExceptionRecord, cmodules, throwLocation, a_exception->ContextRecord); }, "print_exception");

				// Reset introspection state once per crash (before all analysis)
				Introspection::reset_analysis_state();

				// Collect relevant objects from registers and stack (fast pass, no printing)
				HandlerGuard::SetSection("collect_relevant_objects");
				try {
					// Collect from registers
					const auto [regs, regAnalysis] = analyze_registers(*a_exception->ContextRecord, cmodules);
					for (std::size_t i = 0; i < regs.size(); ++i) {
						relevantObjects.add(regs[i].second, regAnalysis[i], std::string(regs[i].first), 0);
					}

					// Collect from stack (limited to first 512 entries)
					const auto stack_opt = get_stack_info(*a_exception->ContextRecord);
					if (stack_opt) {
						const auto& stack = *stack_opt;
						constexpr std::size_t MAX_SCAN = 512;
						const auto limited_stack = stack.subspan(0, std::min(stack.size(), MAX_SCAN));
						const auto stack_analyses = analyze_stack_blocks(limited_stack, cmodules);

						std::size_t global_idx = 0;
						for (std::size_t block_idx = 0; block_idx < stack_analyses.size(); ++block_idx) {
							const auto& analysis = stack_analyses[block_idx];
							for (std::size_t idx = 0; idx < analysis.size(); ++idx) {
								const auto distance = global_idx * sizeof(std::size_t);
								relevantObjects.add(stack[global_idx], analysis[idx],
									fmt::format("RSP+{:X}", distance), distance + 1000);
								++global_idx;
							}
						}
					}
				} catch (...) {
					// If object collection fails, continue without it
				}

				// Print relevant objects section (after exception, before other sections)
				print([&]() { print_relevant_objects_section(*log, relevantObjects); }, "print_relevant_objects");
				print([&]() { print_model_loading_section(*log, faultTicks, *a_exception->ContextRecord); }, "print_model_loading", false);

				print([&]() { print_process_info(*log); }, "print_process_info");
				print([&]() { print_thread_context(*log, callstack ? &(*callstack) : nullptr, cmodules); }, "print_thread_context");
				if (!limitedSystem) {
					print([&]() { print_sysinfo(*log); }, "print_sysinfo");
					if (REL::Module::IsVR())
						print([&]() { print_vrinfo(*log); }, "print_vrinfo");
				}

				print([&]() {
					try {
						const Callstack* callstack_ptr = callstack ? &(*callstack) : nullptr;
						Callstack fallback{ *a_exception->ExceptionRecord, a_exception->ContextRecord };
						if (!callstack_ptr) {
							callstack_ptr = &fallback;
						}

						const auto stack_opt = get_stack_info(*a_exception->ContextRecord);
						if (!stack_opt) {
							log->critical("CALL STACK (HYBRID):");
							log->critical("\tFAILED TO READ TIB");
							callstack_ptr->print(*log, cmodules);
							return;
						}

						const auto probable_frames = callstack_ptr->get_frame_addresses();
						print_hybrid_callstack(*log, probable_frames, *stack_opt, cmodules);
					} catch (const std::bad_alloc&) {
						log->critical("CALLSTACK ANALYSIS FAILED: Out of memory");
					} catch (...) {
						log->critical("CALLSTACK ANALYSIS FAILED: Unknown error in stack analysis");
						// Fallback: try to at least log the exception address
						try {
							const auto addr = reinterpret_cast<std::uintptr_t>(a_exception->ExceptionRecord->ExceptionAddress);
							log->critical("Exception occurred at address: 0x{:012X}", addr);
						} catch (...) {
							log->critical("Unable to retrieve exception address");
						}
					}
				},
					"hybrid_callstack");
				if (callstack) {
					print([&]() { print_main_thread(*log, get_crash_frames(*callstack, *a_exception->ContextRecord, cmodules), cmodules); }, "print_main_thread", false);
				}

				print([&]() { print_game_state(*log); }, "print_game_state");
				print([&]() { print_missing_masters(*log); }, "print_missing_masters", false);

				// Analyze registers and stack first, then backfill, then print
				HandlerGuard::SetSection("analyze_registers_and_stack");
				try {
					// Helper struct for uniform backfill processing
					struct AnalysisBlock
					{
						std::vector<std::string> analysis;
						std::span<const std::size_t> addresses;
					};
					std::vector<AnalysisBlock> allBlocks;

					// Analyze registers
					const auto [regs, regAnalysis] = analyze_registers(*a_exception->ContextRecord, cmodules);
					const auto [dummy_regs, regValues] = get_register_info(*a_exception->ContextRecord);
					allBlocks.push_back({ regAnalysis, regValues });

					// Analyze stack blocks
					const auto stack_opt = get_stack_info(*a_exception->ContextRecord);
					if (stack_opt) {
						const auto& stack = *stack_opt;
						constexpr std::size_t MAX_SCAN = 512;
						const auto scanSize = std::min(stack.size(), MAX_SCAN);

						constexpr std::size_t blockSize = 256;
						for (std::size_t off = 0; off < scanSize; off += blockSize) {
							auto block = stack.subspan(off, std::min<std::size_t>(scanSize - off, blockSize));
							auto analysis = Introspection::analyze_data(block, cmodules, [&](size_t i) { return fmt::format("RSP+{:X}", (off + i) * sizeof(std::size_t)); });
							allBlocks.push_back({ std::move(analysis), block });
						}
					}

					// Backfill all analyzed data uniformly
					for (auto& block : allBlocks) {
						Introspection::backfill_void_pointers(block.analysis, block.addresses);
					}

					// Extract backfilled results for printing
					auto& finalRegAnalysis = allBlocks[0].analysis;
					std::vector<std::vector<std::string>> stackAnalyses;
					for (size_t i = 1; i < allBlocks.size(); ++i) {
						stackAnalyses.push_back(std::move(allBlocks[i].analysis));
					}

					// Print with pre-analyzed data
					print([&]() { print_registers(*log, *a_exception->ContextRecord, cmodules, finalRegAnalysis); }, "print_registers");
					print([&]() { print_stack(*log, *a_exception->ContextRecord, cmodules, stackAnalyses); }, "print_raw_stack");
				} catch (...) {
					// Fallback to original behavior if analysis fails
					print([&]() { print_registers(*log, *a_exception->ContextRecord, cmodules); }, "print_registers");
					print([&]() { print_stack(*log, *a_exception->ContextRecord, cmodules); }, "print_raw_stack");
				}
				print([&]() { print_modules(*log, cmodules); }, "print_modules");
				print([&]() { print_xse_plugins(*log, cmodules); }, "print_xse_plugins");
				print([&]() { print_plugins(*log); }, "print_plugins");

				if (!faultInSymbolLookup && Crash::PDB::LookupsDisabled()) {
					log->critical("Some symbol names are omitted: a symbol lookup lock stayed busy."sv);
				}
				// Ensure all log data is written to disk before we try to open the file
				log->flush();
				handlerDone.store(true);
				Crash::Breadcrumb::Mark(Crash::Breadcrumb::Kind::HandlerDone);

			} catch (const SEHException& se) {
				report_internal_error(log, crashLogPath, fmt::format("SEH exception during crash log generation: {} (Code: 0x{:X})", se.what(), se.code()));
			} catch (const std::exception& e) {
				report_internal_error(log, crashLogPath, fmt::format("C++ exception during crash log generation: {}", e.what()));
			} catch (...) {
				report_internal_error(log, crashLogPath, "Unknown exception during crash log generation");
			}

			handlerDone.store(true);

			// Upload crash log to pastebin if enabled
			bool uploadedToWeb = false;
			if (!limitedSystem && Settings::GetSingleton()->GetDebug().autoUploadCrashLog) {
				try {
					const auto pasteUrl = upload_log_to_pastebin(crashLogPath);
					if (!pasteUrl.empty()) {
						RE::DebugMessageBox(fmt::format("Crash log uploaded to pastebin.com!\n\nURL: {}\n\n(URL copied to clipboard and opened in browser)", pasteUrl).c_str());
						uploadedToWeb = true;
					} else {
						RE::DebugMessageBox("Failed to upload crash log to pastebin.\nCheck that you have a valid Pastebin API Key in CrashLogger.ini\n\nGet a free key from: https://pastebin.com/doc_api#1");
					}
				} catch (...) {
					logger::error("Failed to upload crash log");
				}
			}

			// Auto-open crash log if enabled (skip if uploaded to web to avoid focus stealing)
			if (!uploadedToWeb && !limitedSystem) {
				auto_open_log(crashLogPath);
			}

			TerminateProcess(GetCurrentProcess(), EXIT_FAILURE);
			return EXCEPTION_CONTINUE_SEARCH;
		}

		void ReportCrtFailure(unsigned long a_code, void* a_address)
		{
			::CONTEXT context{};
			::RtlCaptureContext(&context);
			::EXCEPTION_RECORD record{};
			record.ExceptionCode = a_code;
			record.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
			record.ExceptionAddress = a_address;
			::EXCEPTION_POINTERS pointers{ &record, &context };
			UnhandledExceptions(&pointers);  // logs + TerminateProcess; never returns
		}

		std::int32_t _stdcall VectoredExceptions(::EXCEPTION_POINTERS* a_exception) noexcept
		{
			const auto code = a_exception && a_exception->ExceptionRecord ? a_exception->ExceptionRecord->ExceptionCode : 0u;

			// Record fatal-class exceptions with raw writes so a later session can tell whether
			// the process died before our handler ran.
			if (Crash::Breadcrumb::IsFatalClass(code)) {
				Crash::Breadcrumb::Mark(Crash::Breadcrumb::Kind::FatalException, code,
					reinterpret_cast<std::uintptr_t>(a_exception->ExceptionRecord->ExceptionAddress));
			}

			// Keep our top-level filter installed (defends against other plugins / ENB
			// overwriting SetUnhandledExceptionFilter). Skip the benign, very frequent
			// debugger name/print exceptions: re-arming on each of them
			// adds needless contention in a process that raises thousands per second.
			if (code != 0x406D1388 && code != 0x40010006 && code != 0x4001000A) {
				::SetUnhandledExceptionFilter(reinterpret_cast<::LPTOP_LEVEL_EXCEPTION_FILTER>(&UnhandledExceptions));
			}

			// __fastfail and /GS-cookie failures bypass SetUnhandledExceptionFilter; VEH catches them.
			// Continuing the search would end the process while another thread writes its report, so
			// every one enters the handler, which waits for that report or stops on re-entry.
			if (a_exception && a_exception->ExceptionRecord) {
				switch (a_exception->ExceptionRecord->ExceptionCode) {
				case 0xC0000409:  // STATUS_STACK_BUFFER_OVERRUN (__fastfail, /GS, abort)
				case 0xC0000602:  // STATUS_FAIL_FAST_EXCEPTION
				case 0xC0000374:  // STATUS_HEAP_CORRUPTION (RtlReportFatalFailure, same fastfail path)
					UnhandledExceptions(a_exception);
					break;
				default:
					break;
				}
			}
			return EXCEPTION_CONTINUE_SEARCH;
		}

		using RaiseException_t = ::LONG(NTAPI*)(::PEXCEPTION_RECORD, ::PCONTEXT, ::BOOLEAN);
		RaiseException_t g_raiseException = nullptr;

		::LONG NTAPI SecondChanceExceptions(::PEXCEPTION_RECORD a_record, ::PCONTEXT a_context, ::BOOLEAN a_firstChance)
		{
			// Second chance = dispatch found no handler, so the top-level filter never ran: the stack walk stopped at
			// code without unwind data (hook or JIT stubs) before it reached the thread start.
			if (!a_firstChance && a_record && a_context && !::IsDebuggerPresent()) {
				::EXCEPTION_POINTERS pointers{ a_record, a_context };
				UnhandledExceptions(&pointers);  // logs + TerminateProcess; never returns
			}
			return g_raiseException(a_record, a_context, a_firstChance);
		}

		struct RaiseExceptionTrampoline final : Xbyak::CodeGenerator
		{
			RaiseExceptionTrampoline(std::span<const std::uint8_t> a_displaced, std::uintptr_t a_resume)
			{
				for (const auto byte : a_displaced) {
					db(byte);
				}
				jmp(ptr[rip]);
				dq(a_resume);
			}
		};

		void InstallSecondChanceHook()
		{
			auto* const target = reinterpret_cast<std::uint8_t*>(::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "NtRaiseException"));

			// mov r10, rcx; mov eax, <syscall>; test byte ptr [7FFE0308h], 1; jne +3; syscall; ret; int 2Eh; ret
			static constexpr std::array<std::int16_t, 24> kExpected{ 0x4C, 0x8B, 0xD1, 0xB8, -1, -1, 0x00, 0x00, 0xF6, 0x04, 0x25, 0x08, 0x03, 0xFE, 0x7F, 0x01, 0x75, 0x03, 0x0F, 0x05, 0xC3, 0xCD, 0x2E, 0xC3 };
			if (!target || !std::equal(kExpected.begin(), kExpected.end(), target, [](std::int16_t a_expected, std::uint8_t a_byte) { return a_expected < 0 || a_expected == a_byte; })) {
				logger::warn("skipping second-chance exception hook: NtRaiseException signature mismatch"sv);
				return;
			}

			// The first 16 bytes are the two movs and the test, all position-independent.
			constexpr std::size_t kDisplaced = 16;
			RaiseExceptionTrampoline stub({ target, kDisplaced }, reinterpret_cast<std::uintptr_t>(target) + kDisplaced);
			stub.ready();
			g_raiseException = reinterpret_cast<RaiseException_t>(SKSE::GetTrampoline().allocate(stub));

			// ntdll is out of rel32 range of the trampoline: jmp [rip+0] with the absolute target.
			std::array<std::uint8_t, kDisplaced> patch{ 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
			const auto hook = reinterpret_cast<std::uintptr_t>(&SecondChanceExceptions);
			std::memcpy(patch.data() + 6, &hook, sizeof(hook));
			std::fill(patch.begin() + 14, patch.end(), static_cast<std::uint8_t>(0xCC));
			REL::safe_write(reinterpret_cast<std::uintptr_t>(target), patch.data(), patch.size());
			if (std::memcmp(target, patch.data(), patch.size()) != 0) {
				logger::warn("skipping second-chance exception hook: could not patch NtRaiseException"sv);
				return;
			}

			logger::info("installed second-chance exception hook"sv);
		}
	}  // namespace

	void Install(std::string a_crashPath)
	{
		// Set crash path first
		if (!a_crashPath.empty()) {
			crashPath = std::filesystem::path(a_crashPath);
			logger::info("Crash Logs will be written to {}", crashPath.string());
		}

		// Reserve a slice of stack guaranteed to be available when an exception
		// handler runs. Without this, a stack-overflow crash leaves the handler
		// with too little stack to capture the stacktrace and we observe
		// recursive crashes inside CrashLogger itself. 64 KB is enough for the
		// safe_capture_stacktrace + boost::stacktrace + spdlog write path.
		{
			ULONG stackGuarantee = 64 * 1024;
			::SetThreadStackGuarantee(&stackGuarantee);
		}

		mainThreadId = ::GetCurrentThreadId();  // SKSE loads plugins on the main thread

		// Report what the previous session left behind, then start recording this one.
		Crash::Breadcrumb::Install(crashPath);

		// The watchdog waits for the handler to start; see HandlerWatchdog.
		handlerStartEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (handlerStartEvent) {
			if (const auto thread = ::CreateThread(nullptr, 0, HandlerWatchdog, nullptr, 0, nullptr)) {
				::CloseHandle(thread);
			}
		}

		// Install crash handlers
		const auto success =
			::AddVectoredExceptionHandler(1, reinterpret_cast<::PVECTORED_EXCEPTION_HANDLER>(&VectoredExceptions));
		if (success == nullptr) {
			util::report_and_fail("failed to install vectored exception handler"sv);
		}
		logger::info("installed crash handlers"sv);

		InstallSecondChanceHook();
		HandlerGuard::ReportCrtFailures(&ReportCrtFailure);
		Crash::PDB::Preload();
		Crash::FileHash::Preload();

		// Start hotkey monitoring thread
		StartHotkeyMonitoring();

// Verify handlers are working by testing (in debug builds only)
#ifdef _DEBUG
		if (const auto& debugConfig = Settings::GetSingleton()->GetDebug();
			debugConfig.waitForDebugger) {
			logger::debug("Crash handler installation verified (debug mode)");
		}
#endif
	}
}  // namespace Crash
