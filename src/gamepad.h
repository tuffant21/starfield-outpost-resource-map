#pragma once
// Controller input (Xbox-style pads through XInput). The plugin only reads the pad: the game still sees every press, so the actions that share a
// button with the game (LT / RT fire weapons) are only acted on while the scanner is open (see overlay.cpp). Polled from the 4 ms input thread.
#include "keybinds.h"

namespace rs
{
	enum PadAction { kPadPanel = 0, kPadMiniMap, kPadZoomIn, kPadZoomOut, kPadCycle, kPadBiome, kPadCoordinates, kPadPalette, kPadPlanetCycle, kPadSurfaceBiome, kPadSurfacePalette, kPadActionCount };

	// One poll (called every few milliseconds from the input thread). `focused` = the game window has the focus; when it has not, nothing fires.
	void PadPoll(const PadKeys& keys, bool focused);

	// Presses of a gameplay action since the last call (counted from rising edges, so a held button counts once).
	int PadTake(PadAction a);

	// The Surface Map has two actions. Show / hide: the pad_surface button or the surface key held down; keeping it down shows the fill, and after pad_hold_ms
	// (keyboard: hold_ms) the hold is "done". Cycle (counted as a "tap"): a press of pad_surface_cycle or the surface cycle key. Where both actions of a
	// device have the same binding, cycle is instead a press shorter than a quarter second.
	// It is only followed while PadSurfaceActive(true) (the Surface Map is open and no prompt is over it), and only for presses that began in that time:
	// a button held in gameplay, or already held when the map opens, does nothing.
	enum class PadSurfacePhase { Idle, Filling, Completed };   // Completed: the hold is done and the button is still down
	void  PadSurfaceActive(bool active);
	// One poll (every few ms, after PadPoll): `keyDown` / `cycleKeyDown` = the surface key / the surface cycle key is down.
	void  SurfaceHoldPoll(const Keys& keys, bool keyDown, bool cycleKeyDown, bool focused);
	int   PadSurfaceTakeTaps();
	int   PadSurfaceTakeDone();
	PadSurfacePhase PadSurfaceGetPhase();
	float PadSurfaceProgress();    // 0..1 while Filling

	// The bindings changed: the next poll only records what is held, so nothing already down counts as a press. Input thread.
	void PadRebaseline();
	// Releases the XInput library (hot reload).
	void PadStop();
}
