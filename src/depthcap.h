#pragma once
#include "surfacemap.h"
#include "core_api.h"
#include <d3d12.h>
#include <memory>

namespace rs
{
	// Tracks large depth+stencil D3D12 textures as the game creates them (needs MinHook initialised).
	bool InstallDepthTracking();
	// Retire pre-resize candidates without releasing any pending GPU-copy reference.
	void DepthBeginResize();
	// Current depth texture creation serial (monotonic across created depth resources).
	UINT64 DepthCurrentSerial();
	// Retire depth candidates created before `minSerial`, preserving textures created at or after it.
	void DepthRetireBefore(UINT64 minSerial);
	// End a map session without losing validated same-world terrain.
	void DepthClose();
	// Render thread. Releases the GPU objects a Surface Map session created (readback buffer, copy list, allocator, fence) so none is alive when the
	// game tears its device down. They are rebuilt on the next session. Returns false while the last copy has not finished: call again next frame.
	bool DepthReleaseGpu();

	// The overlay's D3D12 device (null: not known yet). Depth textures other devices create from then on are not tracked: a copy recorded
	// with the overlay's device cannot read them.
	void DepthSetDevice(ID3D12Device* dev);

	// Call once per frame while the Surface Map overlay is drawn (render thread). Reads the scene depth buffer back asynchronously;
	// a worker thread turns it into a terrain height grid that is kept while the game runs. W/H = output size in pixels.
	void DepthTick(ID3D12Device* dev, ID3D12CommandQueue* q, const SMCamera& cam, float W, float H);

	// Frame generation support (see g_defer in depthcap.cpp). The composite-pass hook reports the command list it ran on; the
	// ExecuteCommandLists hook asks whether a submission contains one (before forwarding it) and, if so, calls DepthAfterCompositeSubmit
	// after forwarding it, which submits an armed depth copy on the same queue.
	void DepthNoteCompositeList(ID3D12CommandList* list);
	bool DepthMatchComposite(UINT count, ID3D12CommandList* const* lists);
	void DepthAfterCompositeSubmit(ID3D12CommandQueue* q);

	// Join the worker. Pass null to retain all resources if OverlayStop could not
	// confirm queue completion. Otherwise transfer tracked textures to the next core.
	void DepthStop(HandOff* out);
	void DepthAdopt(const HandOff* in);

	// Terrain height (world z) at x,y; `fallback` where nothing is known. Lock-free.
	float TerrainHeightAt(float x, float y, float fallback);

	// Same, but returns false where the depth buffer has never seen ground. Lock-free.
	bool TerrainHeightKnown(float x, float y, float* z);

	// Same, with outlier heights replaced by the median of the neighbours (used to place map squares and the base circle).
	bool TerrainHeightRobust(float x, float y, float* z, bool requireSupport = false);

	// Even values identify completed terrain updates. Odd means the worker is writing.
	unsigned TerrainRevision();

	// The newest depth capture; DepthHidden tells whether a world point is behind the terrain in that capture (so it should not be drawn).
	struct DepthView;
	std::shared_ptr<const DepthView> DepthViewLatest(const SMCamera& cam);
	bool DepthHidden(const DepthView& v, float x, float y, float z);

	// The terrain height at x,y as that depth capture sees it (bisection within +/- range of zGuess); false when it cannot tell.
	bool DepthSurfaceZ(const DepthView& v, float x, float y, float zGuess, float range, float* z);
}
