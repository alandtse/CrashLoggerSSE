#include "Crash/FileHash.h"

#include "Crash/Modules/ModuleHandler.h"
#include "Crash/PDB/PdbHandler.h"

#include <atomic>
#include <bcrypt.h>
#include <memory>
#include <thread>
#include <vector>

namespace Crash::FileHash
{
	namespace
	{
		constexpr std::size_t READ_CHUNK = 1 << 20;
		constexpr ULONG MD5_LENGTH = 16;

		struct Entry
		{
			std::string name;
			std::filesystem::path path;
			std::string md5;
			std::atomic<bool> ready{ false };
		};

		// Entries must not be added or resized once published: the crash handler reads them without a lock.
		std::vector<Entry> g_entries;
		std::atomic<bool> g_published{ false };

		class OffHeapBuffer
		{
		public:
			explicit OffHeapBuffer(std::size_t a_size) :
				_data(static_cast<BYTE*>(::VirtualAlloc(nullptr, a_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))) {}
			~OffHeapBuffer()
			{
				if (_data) {
					::VirtualFree(_data, 0, MEM_RELEASE);
				}
			}
			OffHeapBuffer(const OffHeapBuffer&) = delete;
			OffHeapBuffer& operator=(const OffHeapBuffer&) = delete;

			[[nodiscard]] BYTE* data() const noexcept { return _data; }

		private:
			BYTE* _data;
		};

		struct HandleCloser
		{
			void operator()(HANDLE a_handle) const noexcept { ::CloseHandle(a_handle); }
		};

		struct HashDestroyer
		{
			void operator()(BCRYPT_HASH_HANDLE a_hash) const noexcept { ::BCryptDestroyHash(a_hash); }
		};

		[[nodiscard]] std::string win32_error(DWORD a_error)
		{
			LPSTR buffer = nullptr;
			const auto size = ::FormatMessageA(
				FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
				nullptr, a_error, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), reinterpret_cast<LPSTR>(&buffer), 0, nullptr);
			if (size == 0) {
				return fmt::format("Error {:#x}", a_error);
			}
			std::string message(buffer, size);
			::LocalFree(buffer);
			while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) {
				message.pop_back();
			}
			return fmt::format("Error {:#x}: {}", a_error, message);
		}

		[[nodiscard]] BCRYPT_ALG_HANDLE md5_provider()
		{
			static const BCRYPT_ALG_HANDLE provider = []() -> BCRYPT_ALG_HANDLE {
				BCRYPT_ALG_HANDLE handle = nullptr;
				return BCRYPT_SUCCESS(::BCryptOpenAlgorithmProvider(&handle, BCRYPT_MD5_ALGORITHM, nullptr, 0)) ? handle : nullptr;
			}();
			return provider;
		}

		[[nodiscard]] std::vector<Entry> modules_to_hash()
		{
			const std::filesystem::path pluginDir{ Crash::PDB::sPluginPath };
			const auto exeName = util::module_name();
			std::vector<std::pair<std::string, std::filesystem::path>> selected;
			for (const auto& module : Modules::get_loaded_modules()) {
				const std::string name{ module->name() };
				if (string::iequals(name, exeName)) {
					selected.emplace_back(name, std::filesystem::path{ module->path() });
				} else if (std::error_code ec; std::filesystem::exists(pluginDir / name, ec)) {
					selected.emplace_back(name, pluginDir / name);
				}
			}

			std::vector<Entry> entries(selected.size());
			for (std::size_t i = 0; i < selected.size(); ++i) {
				entries[i].name = std::move(selected[i].first);
				entries[i].path = std::move(selected[i].second);
			}
			return entries;
		}
	}

	std::string Md5(const std::filesystem::path& a_path)
	{
		const auto provider = md5_provider();
		if (!provider) {
			return "<MD5 provider unavailable>";
		}

		const auto rawFile = ::CreateFileW(a_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
		if (rawFile == INVALID_HANDLE_VALUE) {
			return fmt::format("<file not accessible - {}>", win32_error(::GetLastError()));
		}
		const std::unique_ptr<void, HandleCloser> file{ rawFile };

		const OffHeapBuffer buffer{ READ_CHUNK };
		if (!buffer.data()) {
			return fmt::format("<buffer allocation failed - {}>", win32_error(::GetLastError()));
		}

		BCRYPT_HASH_HANDLE rawHash = nullptr;
		if (const auto status = ::BCryptCreateHash(provider, &rawHash, nullptr, 0, nullptr, 0, 0); !BCRYPT_SUCCESS(status)) {
			return fmt::format("<BCryptCreateHash failed - {:#x}>", static_cast<std::uint32_t>(status));
		}
		const std::unique_ptr<void, HashDestroyer> hash{ rawHash };

		for (DWORD read = 0;;) {
			if (!::ReadFile(file.get(), buffer.data(), static_cast<DWORD>(READ_CHUNK), &read, nullptr)) {
				return fmt::format("<read failed - {}>", win32_error(::GetLastError()));
			}
			if (read == 0) {
				break;
			}
			if (const auto status = ::BCryptHashData(hash.get(), buffer.data(), read, 0); !BCRYPT_SUCCESS(status)) {
				return fmt::format("<BCryptHashData failed - {:#x}>", static_cast<std::uint32_t>(status));
			}
		}

		BYTE digest[MD5_LENGTH];
		if (const auto status = ::BCryptFinishHash(hash.get(), digest, MD5_LENGTH, 0); !BCRYPT_SUCCESS(status)) {
			return fmt::format("<BCryptFinishHash failed - {:#x}>", static_cast<std::uint32_t>(status));
		}
		std::string result;
		result.reserve(MD5_LENGTH * 2);
		for (const auto byte : digest) {
			fmt::format_to(std::back_inserter(result), "{:02x}", byte);
		}
		return result;
	}

	void Preload()
	{
		(void)md5_provider();
	}

	void StartBackgroundHashing()
	{
		static std::atomic<bool> started{ false };
		if (started.exchange(true)) {
			return;
		}

		std::thread([]() {
			::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
			try {
				g_entries = modules_to_hash();
				g_published.store(true, std::memory_order_release);
				std::size_t hashed = 0;
				for (auto& entry : g_entries) {
					auto md5 = Md5(entry.path);
					if (md5.starts_with('<')) {
						logger::warn("Could not hash {}: {}"sv, entry.name, md5);
						continue;
					}
					entry.md5 = std::move(md5);
					entry.ready.store(true, std::memory_order_release);
					++hashed;
				}
				logger::info("Hashed {} of {} modules for crash logs"sv, hashed, g_entries.size());
			} catch (const std::exception& e) {
				logger::warn("Background module hashing failed: {}"sv, e.what());
			} catch (...) {
				logger::warn("Background module hashing failed"sv);
			}
		}).detach();
	}

	std::string CachedMd5(const std::filesystem::path& a_path)
	{
		if (g_published.load(std::memory_order_acquire)) {
			const auto name = a_path.filename().string();
			for (const auto& entry : g_entries) {
				if (string::iequals(entry.name, name) && entry.ready.load(std::memory_order_acquire)) {
					return entry.md5;
				}
			}
		}
		return Md5(a_path);
	}
}
