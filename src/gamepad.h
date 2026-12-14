#pragma once
// Controller input (Xbox-style pads through XInput). The plugin only reads the pad: the game still sees every press, so the actions that share a
// button with the game (LT / RT fire weapons) are only acted on while the scanner is open (see overlay.cpp). Polled from the 4 ms input thread.
#include "keybinds.h"

namespace rs
{
	enum PadAction { kPadPanel = 0, kPadMiniMap, kPadZoomIn, kPadZoomOut, kPadCycle, kPadActionCount };

	// One poll (called every few milliseconds from the input thread). `focused` = the game window has the focus; when it has not, nothing fires.
	void PadPoll(const PadKeys& keys, bool focused);

	// Presses of a gameplay action since the last call (counted from rising edges, so a held button counts once).
	int PadTake(PadAction a);

	// The Surface Map button: held down on the controller (pad_surface) or on the keyboard (the panel key). Keeping it down shows the fill, and after pad_hold_ms the hold is "done".
	// A controller press shorter than a quarter second is a "tap" instead (cycles the resource); the keyboard has no tap.
	// It is only followed while PadSurfaceActive(true) (the Surface Map is open and no prompt is over it), and only for presses that began in that time:
	// a button held in gameplay, or already held when the map opens, does nothing.
	enum class PadSurfacePhase { Idle, Filling, Completed };   // Completed: the hold is done and the button is still down
	void  PadSurfaceActive(bool active);
	// One poll of the button (every few ms, after PadPoll): `keyDown` = the panel key is down.
	void  SurfaceHoldPoll(const PadKeys& keys, bool keyDown, bool focused);
	int   PadSurfaceTakeTaps();
	int   PadSurfaceTakeDone();
	PadSurfacePhase PadSurfaceGetPhase();
	float PadSurfaceProgress();    // 0..1 while Filling

	// Releases the XInput library (hot reload).
	void PadStop();
}
