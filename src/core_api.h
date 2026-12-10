#pragma once
// Interface between the permanent dev stub and the reloadable core (hot-reload build only), plus the shared start/stop used by both
// the release plugin and the core.
#include <cstdint>

namespace rs
{
	// State carried from one core to the next across a reload.
	struct HandOff
	{
		int   viewMode = -1;        // -1 unknown, 0 third person, 1 first person
		int   texCount = 0;
		void* tex[16]{};            // ID3D12Resource* depth textures; each carries one reference that the next core takes over
	};

	// Installs every hook and starts the plugin. registerTask: add the per-frame SFSE task (false when the dev stub drives Tick).
	bool CoreStart(const void* sfse, bool registerTask, const HandOff* in);
	// Per-frame work on the game's main thread (only used when registerTask is false).
	void CoreTick();
	// Removes the hooks, waits until no thread runs plugin code, releases everything. Returns false (and leaves the module
	// loaded and quiet) if that could not be done safely; `out` is filled only on success.
	bool CoreStop(HandOff* out);
}

extern "C"
{
	typedef bool (*CoreInitFn)(const void* sfse, const rs::HandOff* in);
	typedef void (*CoreTickFn)();
	typedef bool (*CoreShutdownFn)(rs::HandOff* out);
}
