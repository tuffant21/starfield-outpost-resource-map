#pragma once
#include <string>
#include <utility>
#include <vector>

namespace rs
{
	// A controller binding: XInput button bits held together with the triggers (LT / RT). An empty one (nothing set) means "unbound".
	struct PadBind
	{
		unsigned short buttons = 0;
		bool lt = false, rt = false;
		bool Bound() const { return buttons != 0 || lt || rt; }
		bool operator==(const PadBind& o) const { return buttons == o.buttons && lt == o.lt && rt == o.rt; }
	};

	// Controller settings from controls.ini ("pad_*" keys). Every field has a default, because a line may be missing from the file.
	struct PadKeys
	{
		bool enabled = true;           // pad_enabled
		bool requireScanner = true;    // pad_require_scanner: the gameplay actions only work while the scanner is open
		PadBind panel{ 0, true, false };          // LT: Outpost Resources panel (scanner open)
		PadBind miniMap{ 0, false, true };        // RT: mini map (scanner open)
		PadBind zoomIn{ 0x0001, false, false };   // D-pad up: mini map zoom in
		PadBind zoomOut{ 0x0002, false, false };  // D-pad down: mini map zoom out
		PadBind cycle{ 0x0040, false, false };    // left stick click: cycle the resource shown (scanner open)
		PadBind biome, coordinates, palette;      // pad_biomeOverlay, pad_coordinates, pad_resourceColors: unbound until set
		PadBind surface{ 0x0100, false, false };  // LB on the Surface Map: held to show / hide the resources
		// The bindings of the other screens. Without a line of their own in controls.ini they match another one (see Keys::set).
		PadBind surfaceCycle{ 0x0040, false, false };  // pad_surface_cycle: L3; matches pad_surface if that was moved off LB
		PadBind planetCycle{ 0x0040, false, false };   // pad_planet_cycle: matches pad_cycle
		PadBind surfaceBiome, surfacePalette;          // pad_surface_biomeOverlay, pad_surface_resourceColors
		unsigned set = 0;                              // which of these four have their own line
		int holdMs = 500;              // pad_hold_ms: how long LB is held to switch the squares
		int triggerPress = 120;        // pad_trigger_press / pad_trigger_release: trigger values (0..255) that count as pressed / released
		int triggerRelease = 60;
		bool playStationNames = false; // pad_labels=playstation: L1 R1 L2 R2 in hints
	};

	// Every binding of PadKeys as a member pointer, so loops (the ini reader, the poll, the caps signature) do not list the fields by hand.
	// All but the last are the press actions in the order of enum PadAction (gamepad.h); surface is last.
	inline constexpr PadBind PadKeys::* kPadBinds[] = { &PadKeys::panel, &PadKeys::miniMap, &PadKeys::zoomIn, &PadKeys::zoomOut, &PadKeys::cycle, &PadKeys::biome, &PadKeys::coordinates, &PadKeys::palette, &PadKeys::planetCycle, &PadKeys::surfaceBiome, &PadKeys::surfacePalette, &PadKeys::surface };
	inline constexpr int kPadBindCount = static_cast<int>(sizeof(kPadBinds) / sizeof(kPadBinds[0]));

	// The keys that control the mod, as Windows virtual-key codes (0 = unbound). Read at start-up from
	// Documents\My Games\Starfield\SFSE\OutpostResourceMap\controls.ini (written with the defaults when it does not exist).
	struct Keys
	{
		int panel = 0x70;      // F1: Outpost Resources panel
		// The bindings of the other screens. Without a line of their own in controls.ini they match the one named; `set` says which have a line.
		int surface = 0x70;        // surface: held on the Surface Map to show / hide the resources (panel)
		int surfaceCycle = 0x6E;   // surface_cycle (cycleResource)
		int planetCycle = 0x6E;    // planet_cycle (cycleResource)
		int surfaceBiome = 0x72;   // surface_biomeOverlay (biomeOverlay)
		int surfacePalette = 0x74; // surface_resourceColors: F5 while resourceColors is at its default, else the same
		unsigned set = 0;
		int holdMs = 500;      // hold_ms: how long the Surface Map key is held to show / hide
		int miniMap = 0x71;    // F2: mini map
		int biome = 0x72;       // F3: biome tint on both maps
		int coordinates = 0x73; // F4: Surface Map latitude/longitude section (XYZ always shown)
		int palette = 0x73;     // F4: game/plugin resource colors
		int zoomIn = 0x6B;     // Num+: mini map zoom in
		int zoomOut = 0x6D;    // Num-: mini map zoom out
		int cycle = 0x6E;      // Num.: show one resource at a time (press again to cycle)
#ifdef RS_DEV_BUILD
		int logWindow = 0x77;  // F8: developer log window
		int reload = 0x7A;     // F11: hot reload
#endif
		PadKeys pad;
	};

	void LoadKeys();
	// A copy, safe on any thread.
	Keys GetKeys();
	// Counts the changes made by SetKeys, for what is derived from the bindings.
	unsigned KeysGeneration();
	// Writes these "name, value" lines to controls.ini and applies them. False (nothing applied) when the file cannot be written.
	bool SetKeys(const std::vector<std::pair<std::string, std::string>>& lines);

	// Readable name of a virtual-key code for on-screen hints and the log ("F1", "Num+", "K"); empty for 0.
	std::string KeyName(int vk);

	// Readable name of a controller binding ("LT", "LB+RT", "R3"); empty when unbound.
	std::string PadName(const PadBind& b, bool playStation);

	// The same binding as text for the game's controller-button font ("Genesis Controller  Buttons": one letter per button icon, "+" between the buttons of a chord); empty when unbound.
	std::string PadGlyphs(const PadBind& b, bool playStation);
}
