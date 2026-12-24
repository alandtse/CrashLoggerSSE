#pragma once

#include <filesystem>
#include <string>

namespace Crash::FileHash
{
	// MD5 of a file as lowercase hex, or a "<...>" diagnostic on failure.
	[[nodiscard]] std::string Md5(const std::filesystem::path& a_path);

	// Opens the MD5 provider. Opening it in the crash handler would hang while another thread holds the loader lock.
	void Preload();

	// Hashes the executable and every loaded SKSE plugin on a background thread.
	void StartBackgroundHashing();

	// Cached MD5 for the loaded module named like a_path's filename. A cache hit takes no lock and does no I/O;
	// a miss falls back to Md5(a_path), which allocates and reads the file.
	[[nodiscard]] std::string CachedMd5(const std::filesystem::path& a_path);
}
