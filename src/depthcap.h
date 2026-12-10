#pragma once
#include "surfacemap.h"
#include <d3d12.h>

namespace rs
{
	// Tracks large depth+stencil D3D12 textures as the game creates them (needs MinHook initialised).
	bool InstallDepthTracking();

	// Call once per frame while the Surface Map overlay is drawn (render thread). Reads the scene depth buffer back asynchronously;
	// a worker thread turns it into a persistent terrain height grid. W/H = output size in pixels.
	void DepthTick(ID3D12Device* dev, ID3D12CommandQueue* q, const SMCamera& cam, float W, float H);

	// Terrain height (world z) at x,y; `fallback` where nothing is known. Lock-free.
	float TerrainHeightAt(float x, float y, float fallback);

	// Same, but returns false where the depth buffer has never seen ground. Lock-free.
	bool TerrainHeightKnown(float x, float y, float* z);
}
