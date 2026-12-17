#pragma once
// Diagnostics for lost GPU devices ("device lost" crashes): what the mod submitted to the GPU recently, the moment the device is removed, and the
// D3D12 DRED report (which command lists were running, the faulting address) when DRED is on. Everything here is bounded: a fixed ring of
// recent submissions, a few counters, and one wait registration per device.
#include <d3d12.h>
#include <cstdint>

namespace rs::gpudiag
{
	enum class Op : std::uint8_t
	{
		OverlayFrame,      // overlay list executed at Present: queue, swapchain, value = fence value, extra = back buffer index | flags << 8
		DepthCopy,         // depth readback copy executed: queue, object = the depth texture, value = fence value
		NativeTerrain,     // terrain recorded into the game's own composite command list: object = that list, extra = quad count
		PassThrough,       // a Present passed through while another thread was drawing: object = swapchain, extra = the drawing thread
		Refused,           // no queue could be chosen for a swapchain: object = swapchain
		Init,              // overlay initialised: queue, object = swapchain, extra = back buffer count
		Reset,             // overlay released for a new device or swapchain: object = the new swapchain
		Count
	};

	// Records one event (any thread, a few times per frame at most). `completed` is the fence value known complete at that moment (0 if none).
	void Note(Op op, const void* queue, const void* object, std::uint64_t value = 0, std::uint64_t completed = 0, unsigned extra = 0);

	// Switches DRED (breadcrumbs and page-fault reporting) on for D3D12 devices created from now on (on in this test build). Must run before
	// the game creates its device (at plugin load). Costs a little GPU time.
	void EnableDred();

	// Watches `dev` for removal (a fence of our own that only completes when the device is lost) and logs the reason, the recent submissions and
	// the DRED report at that moment, from a thread-pool thread. One device at a time; Unwatch blocks until a running report has finished.
	void Watch(ID3D12Device* dev);
	void Unwatch();

	// The same report, from a caller that found the device removed (once per device; later calls do nothing).
	void ReportRemoval(ID3D12Device* dev, const char* foundBy);

	// Once per call site interval: counters of what was submitted since the last summary (VerboseLogs only). Call once per frame.
	void Tick();
}
