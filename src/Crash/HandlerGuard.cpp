#include "Crash/HandlerGuard.h"

#include <Windows.h>
#include <intrin.h>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iterator>
#include <stdexcept>

namespace Crash::HandlerGuard
{
	namespace
	{
		wchar_t g_logPath[MAX_PATH * 2]{};
		char g_section[64]{ "startup" };
		char g_fallbackStack[8192]{};
		std::size_t g_fallbackLength{ 0 };
		CrtFailureReporter g_reportCrtFailure{ nullptr };

		void append(HANDLE a_file, const char* a_text) noexcept
		{
			DWORD written = 0;
			::WriteFile(a_file, a_text, static_cast<DWORD>(std::strlen(a_text)), &written, nullptr);
		}

		void on_invalid_parameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, std::uintptr_t)
		{
			throw std::runtime_error("C runtime rejected an invalid parameter");
		}

		void report_invalid_parameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, std::uintptr_t)
		{
			g_reportCrtFailure(STATUS_INVALID_CRUNTIME_PARAMETER, _ReturnAddress());
		}

		void report_abort(int)
		{
			// The CRT resets the handler before each call; without it a second abort() ends the process mid-report.
			std::signal(SIGABRT, report_abort);
			g_reportCrtFailure(STATUS_FATAL_APP_EXIT, _ReturnAddress());
		}

		[[noreturn]] void on_terminate()
		{
			AppendNote("===== CRASH LOGGER INTERNAL ERROR =====\nAn exception escaped the crash handler.");
			::TerminateProcess(::GetCurrentProcess(), EXIT_FAILURE);
			std::abort();
		}
	}

	void SetLogPath(const wchar_t* a_path) noexcept
	{
		if (std::wcslen(a_path) < std::size(g_logPath)) {
			std::copy_n(a_path, std::wcslen(a_path) + 1, g_logPath);
		}
	}

	void SetSection(std::string_view a_name) noexcept
	{
		const auto length = std::min(a_name.size(), std::size(g_section) - 1);
		std::copy_n(a_name.data(), length, g_section);
		g_section[length] = '\0';
	}

	const char* Section() noexcept
	{
		return g_section;
	}

	void AddFallbackFrame(std::string_view a_module, std::size_t a_offset) noexcept
	{
		const auto space = std::size(g_fallbackStack) - g_fallbackLength;
		const auto length = std::snprintf(g_fallbackStack + g_fallbackLength, space, "\t%.*s+%07zX\n",
			static_cast<int>(a_module.size()), a_module.data(), a_offset);
		if (length > 0 && static_cast<std::size_t>(length) < space) {
			g_fallbackLength += static_cast<std::size_t>(length);
		} else {
			g_fallbackStack[g_fallbackLength] = '\0';
		}
	}

	void AppendNote(const char* a_text) noexcept
	{
		if (!g_logPath[0]) {
			return;
		}
		const auto file = ::CreateFileW(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) {
			return;
		}
		append(file, "\n");
		append(file, a_text);
		append(file, "\nStopped in section: ");
		append(file, g_section);
		append(file, "\nThe crash log above is incomplete.\n");
		if (g_fallbackLength > 0) {
			append(file, "CALL STACK (module+offset only):\n");
			append(file, g_fallbackStack);
		}
		::CloseHandle(file);
	}

	void ContainCrtFailures() noexcept
	{
		::_set_thread_local_invalid_parameter_handler(on_invalid_parameter);
		std::set_terminate(on_terminate);
	}

	void ReportCrtFailures(CrtFailureReporter a_report) noexcept
	{
		g_reportCrtFailure = a_report;
		if (const auto previous = ::_set_invalid_parameter_handler(report_invalid_parameter)) {
			::_set_invalid_parameter_handler(previous);
		}
		if (const auto previous = std::signal(SIGABRT, report_abort); previous != SIG_DFL && previous != SIG_ERR) {
			std::signal(SIGABRT, previous);
		}
	}

	bool LoaderLockStuck(unsigned long a_waitMs) noexcept
	{
		using Lock_t = LONG(NTAPI*)(ULONG, ULONG*, ULONG_PTR*);
		using Unlock_t = LONG(NTAPI*)(ULONG, ULONG_PTR);
		const auto ntdll = ::GetModuleHandleW(L"ntdll.dll");
		const auto lock = reinterpret_cast<Lock_t>(::GetProcAddress(ntdll, "LdrLockLoaderLock"));
		const auto unlock = reinterpret_cast<Unlock_t>(::GetProcAddress(ntdll, "LdrUnlockLoaderLock"));
		if (!lock || !unlock) {
			return false;
		}

		constexpr ULONG TRY_ONLY = 2;
		constexpr ULONG ACQUIRED = 1;
		constexpr unsigned long POLL_MS = 50;
		for (unsigned long waited = 0;; waited += POLL_MS) {
			ULONG state = 0;
			ULONG_PTR cookie = 0;
			if (lock(TRY_ONLY, &state, &cookie) < 0) {
				return false;
			}
			if (state == ACQUIRED) {
				unlock(0, cookie);
				return false;
			}
			if (waited >= a_waitMs) {
				return true;
			}
			::Sleep(POLL_MS);
		}
	}

	bool ProcessShuttingDown() noexcept
	{
		using InProgress_t = BOOLEAN(NTAPI*)();
		const auto inProgress = reinterpret_cast<InProgress_t>(
			::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress"));
		return inProgress && inProgress();
	}
}
