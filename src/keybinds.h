#pragma once
#include <string>

namespace rs
{
	// A controller binding: XInput button bits held together with the triggers (LT / RT). An empty one (nothing set) means "unbound".
	struct PadBind
	{
		unsigned short buttons = 0;
		bool lt = false, rt = false;
		bool Bound() const { return buttons != 0 || lt || rt; }
	};

	// Controller settings from controls.ini ("pad_*" keys). Every field has a default, because the file is never rewritten.
	struct PadKeys
	{
		bool enabled = true;           // pad_enabled
		bool requireScanner = true;    // pad_require_scanner: the gameplay actions only work while the scanner is open
		PadBind panel{ 0, true, false };          // LT: Outpost Resources panel (scanner open)
		PadBind miniMap{ 0, false, true };        // RT: mini map (scanner open)
		PadBind zoomIn{ 0x0001, false, false };   // D-pad up: mini map zoom in
		PadBind zoomOut{ 0x0002, false, false };  // D-pad down: mini map zoom out
		PadBind cycle{ 0x0080, false, false };    // right stick click: cycle the resource shown (scanner open)
		PadBind surface{ 0x0100, false, false };  // LB on the Surface Map: tap cycles the resource, hold switches the squares
		int holdMs = 500;              // pad_hold_ms: how long LB is held to switch the squares
		int triggerPress = 120;        // pad_trigger_press / pad_trigger_release: trigger values (0..255) that count as pressed / released
		int triggerRelease = 60;
		bool playStationNames = false; // pad_labels=playstation: L1 R1 L2 R2 in hints
	};

	// The keys that control the mod, as Windows virtual-key codes (0 = unbound). Read once at start-up from
	// Documents\My Games\Starfield\SFSE\OutpostResourceMap\controls.ini (written with the defaults when it does not exist).
	struct Keys
	{
		int panel = 0x70;      // F1: Outpost Resources panel; while the Surface Map is open: the Surface Map overlay
		int miniMap = 0x71;    // F2: mini map
		int zoomIn = 0x6B;     // Num+: mini map zoom in
		int zoomOut = 0x6D;    // Num-: mini map zoom out
		int cycle = 0x6E;      // Num.: show one resource at a time (press again to cycle)
		PadKeys pad;
	};

	void LoadKeys();
	const Keys& GetKeys();

	// Readable name of a virtual-key code for on-screen hints and the log ("F1", "Num+", "K"); empty for 0.
	std::string KeyName(int vk);

	// Readable name of a controller binding ("LT", "LB+RT", "R3"); empty when unbound.
	std::string PadName(const PadBind& b, bool playStation);

	// The same binding as text for the game's controller-button font ("Genesis Controller  Buttons": one letter per button icon, "+" between the buttons of a chord); empty when unbound.
	std::string PadGlyphs(const PadBind& b, bool playStation);
}
