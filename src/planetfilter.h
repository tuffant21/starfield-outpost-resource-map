#pragma once
// Planet map resource filter: shows one resource at a time on the planet map's globe.
//
// The game builds the planet map's resource overlay once, when the map opens, in a compute pass (class ImageProcessCreateResourceMapRenderPass): a clean 1024x1024 map
// (RGBA8, 2 slices) goes in, an upscaled colour map of the same layout comes out, and the globe samples that output. In the clean map each resource has one colour (RGB),
// and its alpha grows with the resource's place in the panel's chip row (alpha = 255 * (chip + 2) / 7 for the first resources seen), so sorting by alpha gives the chip order.
//
// Right after the pass we record two copies in the game's own command list: the output (kept as a pristine copy) and the clean map (read back to the CPU to learn the colours
// and their order). When the display changes, a compute shader in OUR command list, submitted at Present, rewrites the output from the pristine copy keeping only the shown
// resource's flat colour while a filter is active (the hidden resources and the blended edges around them are cleared). Nothing else of the game's command lists or of its pipeline-state cache is touched. Everything held of the game's is released when the map has been
// closed for a few seconds.
#include <d3d12.h>
#include <cstdint>

namespace rs::pf
{
	// Where to hook: the pass's execute function (slot 7 of the vtable of ImageProcessCreateResourceMapRenderPass, found by its RTTI name), or 0. Only returned when it is exactly
	// the function verified for game version 1.16.244 (the same rule as the Address Library IDs in addr.h): on another version the hook is not installed and the filter stays off.
	std::uintptr_t PassTarget();

	using PassFn = void (*)(void* self, void* graph, void* pass);
	extern PassFn originalPass;
	// MinHook detour of slot 7 of the pass's vtable: runs the pass, then records the copies.
	void HookPass(void* self, void* graph, void* pass);

	// Called for every texture the game creates (from the resource-creation hooks): remembers the newest of the planet map's two resource textures. Any thread; cheap for others.
	void NoteTexture(void* resource, const D3D12_RESOURCE_DESC* desc);

	// Steps the display: all resources, then one at a time in chip order, then all again. No effect until the map's data is known. Any thread.
	void Cycle();

	// Shows only the resource whose colour (0xRRGGBB) is this one; the same resource again shows all. False when no resource of the last planet map has that colour. Any thread.
	bool SelectColor(unsigned rgb);
	// Present thread, every frame: works out what the map shows and applies a pending change on `queue`, which must be the queue that runs the game's scene (where the pass's
	// copies were recorded), so the signal and the rewrite are ordered after them. A null queue does nothing. Cheap when there is nothing to do.
	// With the planet map closed for a while it lets go of everything it holds of the game's.
	void Frame(ID3D12Device* dev, ID3D12CommandQueue* queue, bool planetMapOpen);
	// Releases every GPU object. False (and nothing released) while our last submission or the game's list holding our copies may still be running.
	// queuesDrained: the caller has waited for the scene queue, so the game's list is known to be finished.
	bool Stop(bool queuesDrained);
}
