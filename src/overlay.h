#pragma once
namespace rs
{
	// Installs the D3D12 Present hook. Returns false on failure.
	bool InstallOverlay();

	// Hot reload: stops the input thread and tears down ImGui and every D3D object (hooks must already be removed and quiet).
	void OverlayStop();
}
