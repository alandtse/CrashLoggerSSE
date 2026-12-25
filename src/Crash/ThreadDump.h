#pragma once

#include "Crash/CommonHeader.h"
#include "Crash/Modules/ModuleHandler.h"
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace spdlog
{
	class logger;
}

namespace Crash
{
	extern DWORD mainThreadId;

	// State of a thread captured while it was suspended.
	struct ThreadSnapshot
	{
		CONTEXT ctx{};
		std::vector<std::size_t> stack;    // top of the stack
		std::vector<const void*> callers;  // RIP and its callers, unwound from a copy of the stack
	};

	struct ThreadData
	{
		DWORD id;
		size_t index;
		std::vector<std::string> callstackModules;
		int priority;  // 2: RIP in game module, 1: any in stack, 0: none
		std::shared_ptr<ThreadSnapshot> snapshot;
	};

	std::optional<ThreadData> CollectThreadData(DWORD threadId, size_t index, std::span<const module_pointer> a_modules, const std::string& processName, const std::filesystem::path& pluginDir);
	// Prints RIP and its callers, then the other return addresses found at the top of the stack.
	void print_thread_stack(spdlog::logger& a_log, const ThreadData& a_data, std::span<const module_pointer> a_modules);
	void DumpSingleThread(spdlog::logger& a_log, const ThreadData& data, std::span<const module_pointer> a_modules);
	bool WriteAllThreadsDump(std::string_view a_trigger = "Manual Trigger", std::string_view a_context = {}, bool a_interactive = true);
	void HotkeyMonitorThreadFunction();
	void StartHotkeyMonitoring();
	void StopHotkeyMonitoring();

}  // namespace Crash
