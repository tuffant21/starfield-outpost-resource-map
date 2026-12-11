#pragma once
#include <string>

namespace rs
{
	// The keys that control the mod, as Windows virtual-key codes (0 = unbound). Read once at start-up from
	// Documents\My Games\Starfield\SFSE\OutpostResourceMap\controls.ini (written with the defaults when it does not exist).
	struct Keys
	{
		int panel = 0x70;      // F1: Outpost Resources panel; while the Surface Map is open: the Surface Map overlay
		int miniMap = 0x71;    // F2: mini map
		int zoomIn = 0x6B;     // Num+: mini map zoom in
		int zoomOut = 0x6D;    // Num-: mini map zoom out
		int cycle = 0x6E;      // Num.: show one resource at a time (press again to cycle)
	};

	void LoadKeys();
	const Keys& GetKeys();

	// Readable name of a virtual-key code for on-screen hints and the log ("F1", "Num+", "K"); empty for 0.
	std::string KeyName(int vk);
}
