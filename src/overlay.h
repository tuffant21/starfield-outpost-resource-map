#pragma once
namespace rs
{
	// Installs the D3D12 Present hook. Returns false on failure.
	bool InstallOverlay();

	// State the game-menu buttons need (menuui.cpp): the resource squares on the Surface Map, and whether a prompt is open over the map.
	bool OverlaySurfaceOn();
	void OverlayToggleSurface();
	bool OverlayMapPromptOpen();

	// Hot reload: stops the input thread and tears down ImGui and every D3D object (hooks must already be removed and quiet).
	// False retains all GPU resources when the shared direct queue cannot be drained.
	bool OverlayStop();
}
