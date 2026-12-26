#pragma once

#include <filesystem>
#include <string>

namespace Crash::FileHash
{
	// MD5 of a file as lowercase hex, or a "<...>" diagnostic on failure.
	[[nodiscard]] std::string Md5(const std::filesystem::path& a_path);

	// Opens the MD5 provider. Opening it in the crash handler would hang while another thread holds the loader lock.
	void Preload();
}
