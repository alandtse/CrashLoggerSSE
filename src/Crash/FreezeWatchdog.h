#pragma once

namespace Crash::FreezeWatchdog
{
	// Starts a background thread that writes a thread dump when the main thread stops running queued tasks
	// while the game is in the foreground. Does nothing if disabled in the settings.
	void Start();

	// Tells the watchdog a save is loading, which uses the longer busy threshold.
	void SetLoading(bool a_loading) noexcept;

	// Stops freeze dumps for the rest of the session: the crash handler blocks the main thread while it logs.
	void StopForCrash() noexcept;
}
