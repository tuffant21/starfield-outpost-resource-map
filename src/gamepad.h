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

	// The Surface Map button (pad_surface): a short press is a "tap", holding it for pad_hold_ms completes a "hold".
	int   PadSurfaceTakeTaps();
	int   PadSurfaceTakeDone();
	bool  PadSurfaceHeld();        // held long enough that it can no longer be a tap
	float PadSurfaceProgress();    // 0..1 while held

	// Which device was used last (decides which key-cap the hint buttons show).
	bool PadLastInputWasPad();
	void PadNoteKeyboard();

	// Releases the XInput library (hot reload).
	void PadStop();
}
