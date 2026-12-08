#pragma once

#include <filesystem>
#include <string>

namespace Crash::FileHash
{
	// MD5 of a file as lowercase hex, or a "<...>" diagnostic on failure.
	[[nodiscard]] std::string Md5(const std::filesystem::path& a_path);

	// Hashes the executable and every loaded SKSE plugin on a background thread.
	void StartBackgroundHashing();

	// Cached MD5 for the loaded module named like a_path's filename, else hashes a_path inline.
	// Lock-free, so it is safe inside the crash handler.
	[[nodiscard]] std::string CachedMd5(const std::filesystem::path& a_path);
}
