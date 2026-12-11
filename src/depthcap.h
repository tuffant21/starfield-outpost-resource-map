#pragma once
#include "surfacemap.h"
#include "core_api.h"
#include <d3d12.h>
#include <memory>

namespace rs
{
	// Tracks large depth+stencil D3D12 textures as the game creates them (needs MinHook initialised).
	bool InstallDepthTracking();

	// Call once per frame while the Surface Map overlay is drawn (render thread). Reads the scene depth buffer back asynchronously;
	// a worker thread turns it into a terrain height grid that is kept while the game runs. W/H = output size in pixels.
	void DepthTick(ID3D12Device* dev, ID3D12CommandQueue* q, const SMCamera& cam, float W, float H);

	// Hot reload: DepthStop joins the worker, waits for the GPU and releases everything (the tracked depth textures go to `out`);
	// DepthAdopt takes those textures over in the next copy.
	void DepthStop(HandOff* out);
	void DepthAdopt(const HandOff* in);

	// Terrain height (world z) at x,y; `fallback` where nothing is known. Lock-free.
	float TerrainHeightAt(float x, float y, float fallback);

	// Same, but returns false where the depth buffer has never seen ground. Lock-free.
	bool TerrainHeightKnown(float x, float y, float* z);

	// Same, with outlier heights replaced by the median of the neighbours (used to place map squares and the base circle).
	bool TerrainHeightRobust(float x, float y, float* z);

	// The newest depth capture; DepthHidden tells whether a world point is behind the terrain in that capture (so it should not be drawn).
	struct DepthView;
	std::shared_ptr<const DepthView> DepthViewLatest();
	bool DepthHidden(const DepthView& v, float x, float y, float z);

	// The terrain height at x,y as that depth capture sees it (bisection within +/- range of zGuess); false when it cannot tell.
	bool DepthSurfaceZ(const DepthView& v, float x, float y, float zGuess, float range, float* z);
}
