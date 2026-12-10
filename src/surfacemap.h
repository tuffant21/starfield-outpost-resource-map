#pragma once

namespace rs
{
	// Live camera of the game's Surface Map (StarMap::SurfaceMapState), read from its camera parameter object and NiCamera.
	struct SMCamera
	{
		float tx{}, ty{}, tz{};     // target (map centre) in world metres
		float px{}, py{}, pz{};     // camera position in world metres
		float dist{};               // camera distance from target
		bool  hasProj{ false };     // true when the game's own view-projection rows could be read
		float proj[16]{};           // rows x_clip, y_clip, depth, w (each: cx,cy,cz,c0) from the live NiCamera (+0x180)
	};

	// Hooks the per-frame update of the surface map controller. Call once after MinHook is initialised.
	bool InstallSurfaceMapHook();

	// True while the Surface Map is open (its update ran within the last ~150 ms); cheap.
	bool SurfaceMapOpen();

	// Fills `out` with the live camera; false when the map is closed or its camera data fails validation.
	bool GetSurfaceMapCamera(SMCamera& out);

	// World-space rectangle the Surface Map camera is clamped to (the terrain the game has loaded): minx, miny, maxx, maxy.
	bool GetSurfaceMapBounds(float* b4);
}
