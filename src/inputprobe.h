#pragma once
// Developer diagnostics (hot-reload builds only, compiled out of release builds): logs the game's own signals for "which input device is the player using"
// next to ours, so a test session shows which of them follows the real device. See .ai/NOTES.md ("Controller caps ...") and the research notes.
#include <cstdint>

namespace rs
{
#ifdef ORM_DEV_PROBE
	// Called every frame by the menu code (game thread, menu lock held) with a menu's root object: samples at most every 50 ms and logs when anything changed.
	void InputProbeSample(void* menu, const char* where);
	// Called for every input event the map menu's input filter sees (device: 0 keyboard, 1 mouse, 2 gamepad; type: 0 button). Logs when the device changes.
	void InputProbeEvent(std::uint32_t device, std::uint32_t type);
#else
	inline void InputProbeSample(void*, const char*) {}
	inline void InputProbeEvent(std::uint32_t, std::uint32_t) {}
#endif
}
