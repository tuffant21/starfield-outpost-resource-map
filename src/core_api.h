#pragma once
// Interface between the permanent dev stub and the reloadable core (hot-reload build only), plus the shared start/stop used by both
// the release plugin and the core.
#include <cstdint>
#include <unknwn.h>

namespace rs
{
	// State carried from one core to the next across a reload.
	struct HandOff
	{
		int   texCount = 0;
		void* tex[16]{};            // ID3D12Resource* depth textures; each carries one reference that the next core takes over
	};

	// Drops the references a HandOff carries (when it will not be passed on). Safe to call twice.
	inline void ReleaseHandOff(HandOff& h)
	{
		for (int i = 0; i < h.texCount && i < 16; ++i) {
			if (h.tex[i]) static_cast<IUnknown*>(h.tex[i])->Release();
			h.tex[i] = nullptr;
		}
		h.texCount = 0;
	}

	// Installs every hook and starts the plugin. registerTask: add the per-frame SFSE task (false when the dev stub drives Tick).
	// Returns false when the overlay hooks could not be installed. Everything installed so far is then unwound (hooks disabled and
	// MinHook uninitialised; with registerTask == false the whole core is stopped and the depth references it adopted from `in` are
	// released), so the caller may unload the module if CoreStop(nullptr) reports true.
	bool CoreStart(const void* sfse, bool registerTask, const HandOff* in);
	// Per-frame work on the game's main thread (only used when registerTask is false).
	void CoreTick();
	// Removes the hooks, waits until no thread runs plugin code, releases everything. Returns false (and leaves the module
	// loaded and quiet) if that could not be done safely; `out` is filled only on success. Returns true at once when the core is not
	// running (never started, or already stopped). `out` may be null (the depth references are then released).
	bool CoreStop(HandOff* out);
}

extern "C"
{
	typedef bool (*CoreInitFn)(const void* sfse, const rs::HandOff* in);
	typedef void (*CoreTickFn)();
	typedef int (*CoreReloadKeyFn)();  // virtual-key code of the hot reload key, 0 = unbound
	typedef bool (*CoreShutdownFn)(rs::HandOff* out);
}
