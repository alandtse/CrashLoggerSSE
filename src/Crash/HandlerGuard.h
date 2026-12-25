#pragma once

#include <cstddef>
#include <string_view>

// Keeps a crash handler that hangs or faults from losing its report. Notes are written with raw Win32
// calls from static buffers, so they work while another thread owns the log, the heap or the loader lock.
namespace Crash::HandlerGuard
{
	void SetLogPath(const wchar_t* a_path) noexcept;

	// Best-effort: read by another thread without synchronization.
	void SetSection(std::string_view a_name) noexcept;
	[[nodiscard]] const char* Section() noexcept;

	// Adds one "module+offset" frame to the stack that every note ends with.
	void AddFallbackFrame(std::string_view a_module, std::size_t a_offset) noexcept;

	void AppendNote(const char* a_text) noexcept;

	// Makes CRT failures on this thread throw or leave a note: by default they end the process through
	// __fastfail, which no in-process handler sees.
	void ContainCrtFailures() noexcept;

	// Calls a_report for the same failures on every other thread. Covers modules that share this CRT DLL.
	using CrtFailureReporter = void (*)(unsigned long a_code, void* a_address);
	void ReportCrtFailures(CrtFailureReporter a_report) noexcept;

	// True if another thread kept the loader lock for the whole wait, so loading a DLL here would hang.
	[[nodiscard]] bool LoaderLockStuck(unsigned long a_waitMs) noexcept;

	[[nodiscard]] bool ProcessShuttingDown() noexcept;
}
