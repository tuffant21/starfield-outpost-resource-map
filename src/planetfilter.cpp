// Planet map resource filter: see planetfilter.h.
#include "planetfilter.h"
#include "addr.h"
#include "inflight.h"
#include "log.h"

#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

namespace rs::pf
{
	using Microsoft::WRL::ComPtr;
	PassFn originalPass = nullptr;

	namespace
	{
		constexpr UINT kSide = 1024, kSlices = 2, kPitch = 4 * kSide;   // the maps: 1024 x 1024 RGBA8, two slices, one mip
		constexpr UINT64 kSliceBytes = UINT64(kPitch) * kSide;
		constexpr D3D12_RESOURCE_STATES kShaderResource = static_cast<D3D12_RESOURCE_STATES>(0xC0);   // pixel + non-pixel shader resource: what the game believes both textures are in right after the pass (seen in a barrier trace)
		constexpr int kMaxResources = 8;                  // the panel shows at most eight chips
		constexpr ULONGLONG kReleaseAfterMs = 2000;       // the map must have been closed this long before we let go of the game's textures (they are created just before the menu is noticed)
		constexpr ULONGLONG kParseDelayMs = 400;          // the game's copies are submitted well before this has passed
		constexpr ULONGLONG kCaptureGraceMs = 5000;       // the game's list with our copies is taken as finished this long after it was recorded when no fence confirmed it
		constexpr unsigned kMinTexels = 16;               // a colour seen on fewer texels than this is resampling noise, not a resource

		// Everything we hold on the GPU side. Guarded by g_mu. Released together, only when our last submission has finished.
		struct Gpu
		{
			ComPtr<ID3D12Device>              dev;
			ComPtr<ID3D12Resource>            pristine;      // copy of the game's output; in COPY_DEST between our uses
			ComPtr<ID3D12Resource>            output;        // the game's output texture of the current map session
			ComPtr<ID3D12Resource>            readback;      // the clean input map, both slices
			ComPtr<ID3D12RootSignature>       root;
			ComPtr<ID3D12PipelineState>       pso;
			ComPtr<ID3D12DescriptorHeap>      heap;          // [0] shader resource view of the pristine copy, [1] unordered access view of the output
			ComPtr<ID3D12CommandAllocator>    alloc;
			ComPtr<ID3D12GraphicsCommandList> list;
			ComPtr<ID3D12Fence>               fence;
			UINT64                            fenceValue = 0;
			bool                              failed = false;
			bool                              captured = false;   // the game's list holding our copies was recorded but no fence of ours has passed it yet
			ULONGLONG                         capturedAt = 0;
			bool Idle() const
			{
				if (captured && GetTickCount64() - capturedAt < kCaptureGraceMs) return false;   // those copies still reference pristine/readback
				return !fence || fence->GetCompletedValue() >= fenceValue;
			}
		};
		struct Resource { unsigned rgb; unsigned alpha; };   // a colour of the clean map and its alpha (the chip order)

		std::mutex g_mu;                        // g_gpu and everything below it
		Gpu g_gpu;
		std::vector<Resource> g_resources;      // the current planet's resources in chip order
		std::vector<Resource> g_previous;       // the list of the last session, to tell a new planet from a reopened map
		std::uint64_t g_previousHash = 0;       // hash of that session's clean map: the planet's identity (the colour list alone repeats between planets)
		ID3D12Device* g_lastDev = nullptr;      // non-owning identity of the device the history belongs to; survives the GPU cleanup of a closed map
		unsigned g_appliedHidden[kMaxResources]{}; int g_appliedCount = -1;   // what the output was last rewritten with (-1: not rewritten, the game's own output stands)
		UINT64 g_parseFence = 0; ULONGLONG g_parseAfter = 0;
		std::atomic<int> g_solo{ -1 };          // the one resource shown, or -1 for all
		std::atomic<bool> g_apply{ false };     // the output must be rewritten
		std::atomic<bool> g_needParse{ false }; // a readback of the clean map is on its way

		// The newest texture of each kind, as the game creates them (see NoteTexture). We hold a reference so the pointer cannot dangle by the time the pass runs.
		std::mutex g_texMu;
		ComPtr<ID3D12Resource> g_texOut, g_texClean;
		std::atomic<bool> g_holding{ false };         // something of the game's is held (textures or our copies of them)
		std::atomic<ULONGLONG> g_lastActive{ 0 };     // the last time a candidate texture was created or the map was seen open

		constexpr char kShader[] = R"(
			cbuffer C : register(b0) { uint4 colors[2]; uint count; uint hiddenMask; };   // every resource colour (0xRRGGBB) and a bit per hidden one
			Texture2DArray<float4> src : register(t0);
			RWTexture2DArray<float4> dst : register(u0);
			// index of the resource whose flat colour this is (a margin of 2 per channel absorbs rounding), or -1 for a blended edge pixel / nothing
			int Match(int3 p)
			{
				[loop] for (uint i = 0; i < count; ++i) {
					uint v = colors[i >> 2][i & 3];
					int3 h = int3((v >> 16) & 255, (v >> 8) & 255, v & 255);
					int3 d = abs(p - h);
					if (max(d.x, max(d.y, d.z)) <= 2) return (int)i;
				}
				return -1;
			}
			[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
			{
				float4 c = src.Load(int4(id.x, id.y, id.z, 0));
				int3 p = int3(round(c.rgb * 255.0));
				int k = Match(p);
				// no filter (hiddenMask 0): the game's own output stands, blended edges included. Filtering: only a shown resource's flat colour stays;
				// everything else (hidden resources, blended edges, halos, outlines) is cleared, and nothing stays nothing.
				bool keep = hiddenMask == 0 || (k >= 0 && ((hiddenMask >> k) & 1) == 0);
				dst[id] = keep ? c : float4(0, 0, 0, 0);
			}
		)";

		bool BuildPipeline(ID3D12Device* dev)
		{
			D3D12_DESCRIPTOR_RANGE ranges[2]{};
			ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; ranges[0].NumDescriptors = 1; ranges[0].OffsetInDescriptorsFromTableStart = 0;
			ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; ranges[1].NumDescriptors = 1; ranges[1].OffsetInDescriptorsFromTableStart = 1;
			D3D12_ROOT_PARAMETER params[2]{};
			params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			params[0].DescriptorTable = { 2, ranges };
			params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			params[1].Constants = { 0, 0, 10 };   // eight colours, their count, the hidden mask
			D3D12_ROOT_SIGNATURE_DESC rd{ 2, params };
			ComPtr<ID3DBlob> serialized, cs, err;
			if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &err))
				|| FAILED(dev->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&g_gpu.root)))) return false;
			if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &cs, &err))) {
				RS_LOG_ERROR("planet filter: shader compile failed: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
				return false;
			}
			D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
			pd.pRootSignature = g_gpu.root.Get();
			pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
			D3D12_DESCRIPTOR_HEAP_DESC hd{};
			hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 2; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
			if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_gpu.pso))) || FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_gpu.heap)))
				|| FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_gpu.alloc)))
				|| FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_gpu.alloc.Get(), nullptr, IID_PPV_ARGS(&g_gpu.list)))) return false;
			g_gpu.list->Close();
			return SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_gpu.fence)));
		}

		// The game's own recording command list for this pass (a pointer inside the graph context). Reads game memory: guarded, and kept free of objects with destructors.
		ID3D12GraphicsCommandList* GameList(void* graph)
		{
			__try {
				using GraphContextFn = const unsigned char* (*)(void*);
				const auto context = reinterpret_cast<GraphContextFn>(addr::Resolve(addr::RenderGraphContext));
				const auto* data = context ? context(graph) : nullptr;
				return data ? *reinterpret_cast<ID3D12GraphicsCommandList* const*>(data + 0x60) : nullptr;
			} __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
		}

		// Right after the pass, in the game's command list: a pristine copy of the output and a readback of the clean map.
		void Capture(void* graph)
		{
			ID3D12GraphicsCommandList* const list = GameList(graph);
			if (!list) return;
			ComPtr<ID3D12Resource> out, clean;
			{ std::lock_guard t(g_texMu); out = g_texOut; clean = g_texClean; }
			if (!out || !clean) return;
			ComPtr<ID3D12Device> dev;
			list->GetDevice(IID_PPV_ARGS(&dev));
			if (!dev) return;
			std::lock_guard g(g_mu);
			if (g_gpu.dev.Get() != dev.Get()) {
				g_gpu = Gpu{}; g_gpu.dev = dev;
				if (g_lastDev != dev.Get()) { g_resources.clear(); g_previous.clear(); g_previousHash = 0; g_solo = -1; g_lastDev = dev.Get(); }   // only a new device drops the selection: the GPU cleanup of a closed map keeps it
			}
			if (!g_gpu.pristine) {
				D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
				D3D12_RESOURCE_DESC pd = out->GetDesc(); pd.Flags = D3D12_RESOURCE_FLAG_NONE;
				if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &pd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_gpu.pristine)))) { RS_LOG_ERROR("planet filter: could not create the pristine copy"); return; }
			}
			if (!g_gpu.readback) {
				D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
				D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = kSliceBytes * kSlices; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
				bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_gpu.readback)))) { RS_LOG_ERROR("planet filter: could not create the readback buffer"); return; }
			}
			D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			// the output: written by the pass (unordered access) -> copy source -> back, where the game's next barrier expects it
			b.Transition.pResource = out.Get();
			b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
			list->ResourceBarrier(1, &b);
			list->CopyResource(g_gpu.pristine.Get(), out.Get());
			std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
			list->ResourceBarrier(1, &b);
			// the clean map: read by the pass (shader resource) -> copy source -> back
			b.Transition.pResource = clean.Get();
			b.Transition.StateBefore = kShaderResource; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
			list->ResourceBarrier(1, &b);
			for (UINT s = 0; s < kSlices; ++s) {
				D3D12_TEXTURE_COPY_LOCATION dst{}; dst.pResource = g_gpu.readback.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				dst.PlacedFootprint.Offset = kSliceBytes * s;
				dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, kSide, kSide, 1, kPitch };
				D3D12_TEXTURE_COPY_LOCATION src{}; src.pResource = clean.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = s;
				list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
			}
			std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
			list->ResourceBarrier(1, &b);
			g_gpu.output = out;
			g_gpu.captured = true; g_gpu.capturedAt = GetTickCount64();
			g_needParse = true; g_parseFence = 0; g_parseAfter = GetTickCount64() + kParseDelayMs;
			g_apply = false;   // the output is the game's own again; rewritten once the colours are known (when a filter is active)
			g_appliedCount = -1;
		}

		// The clean map has one colour per resource (its alpha tells the chip order) and zero where there is nothing: collect the colours that cover a noticeable area.
		void ParseReadback()
		{
			void* p = nullptr; D3D12_RANGE read{ 0, static_cast<SIZE_T>(kSliceBytes * kSlices) };
			if (FAILED(g_gpu.readback->Map(0, &read, &p)) || !p) return;
			struct Seen { unsigned rgba; unsigned count; };
			std::vector<Seen> seen;
			Seen* last = nullptr;   // neighbouring pixels nearly always hold the same value
			const auto* bytes = static_cast<const unsigned char*>(p);
			for (UINT s = 0; s < kSlices; ++s)
				for (UINT y = 0; y < kSide; ++y) {
					const unsigned char* px = bytes + kSliceBytes * s + UINT64(kPitch) * y;
					for (UINT x = 0; x < kSide; ++x, px += 4) {
						if (!(px[0] | px[1] | px[2])) continue;
						const unsigned rgba = px[0] | (px[1] << 8) | (px[2] << 16) | (unsigned(px[3]) << 24);
						if (last && last->rgba == rgba) { ++last->count; continue; }
						last = nullptr;
						for (auto& e : seen) if (e.rgba == rgba) { last = &e; break; }
						if (!last && seen.size() < 64) { seen.push_back({ rgba, 0 }); last = &seen.back(); }   // (a push_back may move the others: `last` is only used before the next one)
						if (last) ++last->count;
					}
				}
			std::uint64_t hash = 1469598103934665603ull;   // FNV-1a over the whole clean map (runs once per opened map)
			for (const auto* w = static_cast<const std::uint64_t*>(p), *we = w + kSliceBytes * kSlices / 8; w != we; ++w) hash = (hash ^ *w) * 1099511628211ull;
			const D3D12_RANGE none{ 0, 0 };
			g_gpu.readback->Unmap(0, &none);

			std::vector<Resource> found;
			for (const auto& e : seen)
				if (e.count >= kMinTexels && (e.rgba >> 24))   // stray values (resampling) cover a few texels; a small real resource covers more and has an alpha (its chip)
					found.push_back({ ((e.rgba & 255) << 16) | (((e.rgba >> 8) & 255) << 8) | ((e.rgba >> 16) & 255), e.rgba >> 24 });
			std::sort(found.begin(), found.end(), [](const Resource& a, const Resource& b) { return a.alpha != b.alpha ? a.alpha < b.alpha : a.rgb < b.rgb; });
			if (found.size() > kMaxResources) found.resize(kMaxResources);

			bool same = hash == g_previousHash && found.size() == g_previous.size();
			for (size_t i = 0; same && i < found.size(); ++i) same = found[i].rgb == g_previous[i].rgb;
			if (!same) g_solo = -1;   // another planet: show everything again
			if (g_solo.load() >= static_cast<int>(found.size())) g_solo = -1;
			g_previous = found; g_previousHash = hash; g_resources = std::move(found);
			RS_LOG_INFO("planet filter: %zu resource(s) on this planet map%s", g_resources.size(), same ? " (same planet as before)" : "");
			for (const auto& r : g_resources) RS_LOG_DEBUG("planet filter:   colour %06X (alpha %u)", r.rgb, r.alpha);
			g_apply = g_solo.load() >= 0;
		}

		// Lets go of everything we hold of the game's (our references to its textures and our copies). False while our own last submission may still be running.
		bool ReleaseHeld()
		{
			if (!g_gpu.Idle()) return false;
			// textures and the holding flag change together: a creation thread cannot install a new texture between them and have its flag cleared
			std::lock_guard t(g_texMu);
			g_texOut.Reset(); g_texClean.Reset();
			g_gpu = Gpu{};
			g_apply = false; g_needParse = false; g_appliedCount = -1;
			g_holding = false;
			return true;
		}

		// Rewrites the output from the pristine copy with the hidden colours cleared, in our own command list.
		void Rewrite(ID3D12Device* dev, ID3D12CommandQueue* queue, const unsigned* hidden, int count)
		{
			const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_gpu.heap->GetCPUDescriptorHandleForHeapStart();
			D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
			sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
			sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			sv.Texture2DArray = { 0, 1, 0, kSlices, 0, 0.f };
			dev->CreateShaderResourceView(g_gpu.pristine.Get(), &sv, cpu);
			cpu.ptr += inc;
			D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
			uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
			uv.Texture2DArray = { 0, 0, kSlices, 0 };
			dev->CreateUnorderedAccessView(g_gpu.output.Get(), nullptr, &uv, cpu);

			unsigned consts[kMaxResources + 2]{};
			const int n = static_cast<int>(g_resources.size());
			for (int i = 0; i < n; ++i) {
				consts[i] = g_resources[i].rgb;
				for (int h = 0; h < count; ++h) if (hidden[h] == consts[i]) consts[kMaxResources + 1] |= 1u << i;
			}
			consts[kMaxResources] = static_cast<unsigned>(n);

			g_gpu.alloc->Reset();
			g_gpu.list->Reset(g_gpu.alloc.Get(), g_gpu.pso.Get());
			ID3D12DescriptorHeap* heaps[] = { g_gpu.heap.Get() };
			g_gpu.list->SetDescriptorHeaps(1, heaps);
			g_gpu.list->SetComputeRootSignature(g_gpu.root.Get());
			g_gpu.list->SetComputeRootDescriptorTable(0, g_gpu.heap->GetGPUDescriptorHandleForHeapStart());
			g_gpu.list->SetComputeRoot32BitConstants(1, kMaxResources + 2, consts, 0);
			D3D12_RESOURCE_BARRIER b[2]{};
			b[0].Type = b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b[0].Transition.pResource = g_gpu.pristine.Get(); b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			b[1].Transition.pResource = g_gpu.output.Get(); b[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			b[1].Transition.StateBefore = kShaderResource; b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			g_gpu.list->ResourceBarrier(2, b);
			g_gpu.list->Dispatch(kSide / 8, kSide / 8, kSlices);
			D3D12_RESOURCE_BARRIER u{}; u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; u.UAV.pResource = g_gpu.output.Get();
			g_gpu.list->ResourceBarrier(1, &u);
			std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
			std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
			g_gpu.list->ResourceBarrier(2, b);
			g_gpu.list->Close();
			ID3D12CommandList* lists[] = { g_gpu.list.Get() };
			queue->ExecuteCommandLists(1, lists);
			queue->Signal(g_gpu.fence.Get(), ++g_gpu.fenceValue);
			g_appliedCount = count;
			std::memcpy(g_appliedHidden, hidden, sizeof(unsigned) * count);
		}
	}

	std::uintptr_t PassTarget()
	{
		constexpr int kExecuteSlot = 7;                       // (this, graph, pass): dispatches the compute shaders
		constexpr std::uintptr_t kVerifiedRva = 0x2B448D0;    // that function in 1.16.244
		std::uintptr_t vtable = addr::FindVtableByRtti(".?AVImageProcessCreateResourceMapRenderPass@CreationRendererPrivate@@"), target = 0;
		if (!vtable || !addr::ReadPtr(vtable + kExecuteSlot * sizeof(void*), target) || !target) return 0;
		const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
		if (target - base != kVerifiedRva) { RS_LOG_WARN("planet filter: the resource-map pass is at base+0x%llX, not where it was verified (base+0x%llX): filter off", static_cast<unsigned long long>(target - base), static_cast<unsigned long long>(kVerifiedRva)); return 0; }
		return target;
	}

	void NoteTexture(void* resource, const D3D12_RESOURCE_DESC* d)
	{
		// the pass output (render target + unordered access) and the clean input map (unordered access): 1024 x 1024, 2 slices, one mip, RGBA8
		if (d->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d->Width != kSide || d->Height != kSide || d->DepthOrArraySize != kSlices || d->MipLevels != 1
			|| d->Format != DXGI_FORMAT_R8G8B8A8_TYPELESS || d->SampleDesc.Count != 1) return;
		const unsigned flags = static_cast<unsigned>(d->Flags);
		const unsigned kRtvUav = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kUav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		if (flags != kRtvUav && flags != kUav) return;
		ComPtr<ID3D12Resource> texture(static_cast<ID3D12Resource*>(resource));   // takes a reference
		std::lock_guard g(g_texMu);
		(flags == kRtvUav ? g_texOut : g_texClean) = texture;
		g_holding = true;
		g_lastActive = GetTickCount64();
	}

	void HookPass(void* self, void* graph, void* pass)
	{
		InFlight inflight;
		originalPass(self, graph, pass);
		if (!g_stopping) Capture(graph);
	}

	void Cycle()
	{
		std::lock_guard g(g_mu);
		const int n = static_cast<int>(g_resources.size());
		if (n < 2 || !g_gpu.output) return;
		const int next = g_solo.load() + 1;
		g_solo = next >= n ? -1 : next;
		g_apply = true;
		RS_LOG_DEBUG("planet filter: showing %s", g_solo.load() < 0 ? "all resources" : "one resource");
	}

	bool SelectColor(unsigned rgb)
	{
		std::lock_guard g(g_mu);
		if (g_resources.size() < 2 || !g_gpu.output) return false;
		const auto close = [](unsigned a, unsigned b) { return a > b ? a - b <= 2 : b - a <= 2; };
		for (int i = 0; i < static_cast<int>(g_resources.size()); ++i) {
			const unsigned c = g_resources[i].rgb;
			if (!close(c >> 16 & 0xFF, rgb >> 16 & 0xFF) || !close(c >> 8 & 0xFF, rgb >> 8 & 0xFF) || !close(c & 0xFF, rgb & 0xFF)) continue;
			g_solo = g_solo.load() == i ? -1 : i;
			g_apply = true;
			RS_LOG_DEBUG("planet filter: showing %s", g_solo.load() < 0 ? "all resources" : "one resource");
			return true;
		}
		return false;
	}

	void Frame(ID3D12Device* dev, ID3D12CommandQueue* queue, bool planetMapOpen)
	{
		if (!dev || !queue) return;
		if (!planetMapOpen) {
			if (g_holding.load() && GetTickCount64() - g_lastActive.load() > kReleaseAfterMs) { std::lock_guard g(g_mu); ReleaseHeld(); }
			return;
		}
		g_lastActive = GetTickCount64();   // an open map keeps what it holds
		if (!g_needParse && !g_apply) return;   // (two flags read without the lock: a change is picked up on the next frame)
		std::lock_guard g(g_mu);
		if (g_gpu.failed || !g_gpu.pristine || !g_gpu.output || g_gpu.dev.Get() != dev) return;
		if (!g_gpu.root && !BuildPipeline(dev)) { g_gpu.failed = true; RS_LOG_ERROR("planet filter: pipeline creation failed, filter disabled"); return; }

		if (g_needParse) {
			if (!g_parseFence) {
				// a signal on this queue after the game's copies were submitted: when it passes, the readback holds the data
				if (GetTickCount64() >= g_parseAfter) { queue->Signal(g_gpu.fence.Get(), ++g_gpu.fenceValue); g_parseFence = g_gpu.fenceValue; }
			} else if (g_gpu.fence->GetCompletedValue() >= g_parseFence) {
				g_needParse = false; g_gpu.captured = false;   // our signal came after the game's list on this queue: its copies are done
				ParseReadback();
			}
		}
		if (!g_apply || g_needParse || !g_gpu.Idle()) return;   // (still running: try again next frame)

		unsigned hidden[kMaxResources]{}; int count = 0;
		const int solo = g_solo.load();
		if (solo >= 0) for (int i = 0; i < static_cast<int>(g_resources.size()); ++i) if (i != solo) hidden[count++] = g_resources[i].rgb;
		g_apply = false;
		const bool unchanged = count == g_appliedCount && std::memcmp(hidden, g_appliedHidden, sizeof(unsigned) * count) == 0;
		const bool nothingToDo = count == 0 && g_appliedCount < 0;   // nothing was hidden yet and nothing is now: the game's own output stands
		if (!unchanged && !nothingToDo) Rewrite(dev, queue, hidden, count);
	}

	bool Stop(bool queuesDrained)
	{
		std::lock_guard g(g_mu);
		if (queuesDrained) g_gpu.captured = false;   // the caller waited for the scene queue: the game's list has finished
		if (!ReleaseHeld()) return false;
		g_resources.clear(); g_previous.clear(); g_previousHash = 0; g_lastDev = nullptr; g_solo = -1;
		return true;
	}
}
