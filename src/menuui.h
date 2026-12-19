#pragma once
// The mod's buttons inside the game's own menus (Scaleform GFx / ActionScript movies, reached through scaleform.h):
//   Surface Map: the game's hold-to-fill RESOURCES button (switches the resource squares) and a "cycle resources" entry in the hint bar.
//   Scanner view: hint-bar buttons for the Outpost Resources panel, the mini map and cycling the resources.
//   Planet map: a "cycle resources" entry in the same hint bar (the planet map and the Surface Map are one menu and share it), which steps through the resources shown on the globe.
// Everything is guarded: when a call into a movie keeps failing the feature switches itself off for the rest of the session and writes one line to the log.
namespace rs
{
	// Resolves the game's menu functions and installs the hooks (the map's click filter, the scanner's and the map's per-frame functions). False when something needed is missing (logged).
	bool InstallMenuUi();

	// Hot reload / shutdown: stops all work (the hooks themselves are removed by the caller).
	void MenuUiStop();

	// Called every frame the Surface Map is open (from the Surface Map state update).
	void MenuUiMapFrame();

	// True while the Resources button is showing on the Surface Map (it then handles the panel key / pad button hold itself).
	bool MenuUiMapButtonLive();
}
