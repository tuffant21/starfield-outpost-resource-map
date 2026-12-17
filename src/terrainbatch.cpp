// Surface Map terrain batch: the quads are uploaded once per change at Present and drawn in one instanced call, either recorded into the
// game's own composite pass (before the native UI) or into the overlay command list at Present. Moved out of overlay.cpp unchanged.
#include "overlay_internal.h"
#include "resources.h"
#include "log.h"
#include "gpudiag.h"
#include "depthcap.h"
#include "addr.h"
#include "inflight.h"
#include "surfacemap.h"
#include "overlay.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <cstring>

#include "MinHook.h"

namespace rs::ov
{
	CompositeFn originalComposite = nullptr;
	FindPassResourceFn findPassResource = nullptr;

	// Pass arguments of the composite: the resource lookup context and the entry table (input at +0, output at +0x20).
	// Dereferences game memory: call only inside __try.
	struct PassArgs { void* lookup; unsigned char* entries; };
	static inline PassArgs DecodePass(void* pass)
	{
		auto* args = static_cast<void**>(pass);
		auto* desc = static_cast<unsigned char*>(args[0]);
		auto* entries = desc + 0x10;
		if (*reinterpret_cast<const int*>(desc + 8) >= 0)
			entries = *reinterpret_cast<unsigned char**>(entries);
		return { args[1], entries };
	}

	// Verified from the two input lookups and viewport setup in the 1.16.244 composite.
	// Sample the read-only graph on its recording thread. Never retain a graph pointer.
	static void TraceComposite(void* pass)
	{
		static std::atomic<ULONGLONG> nextSample{ 0 };
		auto due = nextSample.load(std::memory_order_relaxed);
		const auto now = GetTickCount64();
		if (now < due || !nextSample.compare_exchange_strong(due, now + 5000)) return;
		__try {
			const PassArgs a = DecodePass(pass);
			const auto* ui = findPassResource(a.lookup, a.entries);
			const auto* output = findPassResource(a.lookup, a.entries + 0x20);
			if (ui && output) {
				RS_VERBOSE_LOG("surface composite: UI input=%p output=%p outputSize=%ux%u RTV table=%p",
					static_cast<const void*>(ui), static_cast<const void*>(output),
					*reinterpret_cast<const UINT*>(output + 0x14), *reinterpret_cast<const UINT*>(output + 0x18),
					*reinterpret_cast<void* const*>(output + 8));
			} else {
				RS_VERBOSE_LOG("surface composite: graph input available=%d output available=%d", ui != nullptr, output != nullptr);
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			nextSample.store(~ULONGLONG{0});
			Log("surface composite: graph trace unavailable, disabling trace");
		}
	}

	ComPtr<ID3D12RootSignature> terrainRoot;
	ComPtr<ID3D12PipelineState> terrainPipeline;
	std::atomic<bool> terrainFailed{ false };
	std::atomic<UINT64> terrainFrame{ 1 }, terrainDrawn{ 0 };
	UINT outputWidth = 0, outputHeight = 0;
	bool compatibleOutput = false;
	void CheckOutput(const D3D12_RESOURCE_DESC& bb)
	{
		outputWidth = static_cast<UINT>(bb.Width);
		outputHeight = bb.Height;
		compatibleOutput = bb.Format == DXGI_FORMAT_R8G8B8A8_UNORM && bb.SampleDesc.Count == 1 && bb.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	}

	std::array<TerrainBatch, kTerrainPoolSize> terrainPool;
	std::mutex terrainMutex;
	static TerrainBatch* terrainCurrent = nullptr;   // the published batch; guarded by terrainMutex
	std::atomic<bool> terrainPublished{ false };
	bool terrainWanted = false; // Present thread only
	bool drawPresentBatch = false;
	std::atomic<unsigned> terrainPending{ 0 };

	static bool BuildTerrainPipeline(ID3D12Device* device)
	{
		D3D12_ROOT_PARAMETER params[2]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[1].Constants.Num32BitValues = 2;
		params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		D3D12_ROOT_SIGNATURE_DESC root{ 2, params };
		ComPtr<ID3DBlob> serialized, vs, ps;
		constexpr char shader[] = R"(
			struct Quad { float2 p[4]; uint rgba; };
			StructuredBuffer<Quad> quads : register(t0);
			cbuffer Projection : register(b0) { float2 pixelScale; }
			struct Vertex { float4 pos : SV_Position; float4 color : COLOR; };
			Vertex VS(uint id : SV_VertexID, uint instance : SV_InstanceID) {
				Vertex v;
				Quad q = quads[instance];
				uint rgba = q.rgba;
				float2 p = q.p[id < 2 ? id : 5 - id];
				v.pos = float4(p * pixelScale + float2(-1, 1), 0, 1);
				v.color = float4(rgba & 255, (rgba >> 8) & 255, (rgba >> 16) & 255, rgba >> 24) / 255.0;
				return v;
			}
			float4 PS(Vertex v) : SV_Target { return v.color; }
		)";
		if (FAILED(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr))
			|| FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&terrainRoot)))
			|| FAILED(D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, nullptr))
			|| FAILED(D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps, nullptr))) return false;
		D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
		p.pRootSignature = terrainRoot.Get();
		p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
		p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
		p.SampleMask = UINT_MAX;
		p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		p.RasterizerState.DepthClipEnable = TRUE;
		p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		p.NumRenderTargets = 1;
		p.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		p.SampleDesc.Count = 1;
		auto& b = p.BlendState.RenderTarget[0];
		b.BlendEnable = TRUE;
		b.SrcBlend = D3D12_BLEND_SRC_ALPHA;
		b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
		b.BlendOp = D3D12_BLEND_OP_ADD;
		b.SrcBlendAlpha = D3D12_BLEND_ONE;
		b.DestBlendAlpha = D3D12_BLEND_ZERO;
		b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
		b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
		if (FAILED(device->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&terrainPipeline)))) return false;
		terrainRoot->SetName(L"OutpostResourceMap terrain root signature");   // names show in DRED reports and graphics debuggers
		terrainPipeline->SetName(L"OutpostResourceMap terrain pipeline");
		return true;
	}

	void InvalidateTerrain()
	{
		std::lock_guard guard(terrainMutex);
		terrainCurrent = nullptr;
		terrainPublished = false;
		++terrainFrame;
	}

	bool ReleaseTerrainGpu()
	{
		InvalidateTerrain();   // nothing new is reserved from here on
		if (terrainPending.load()) return false;
		std::lock_guard guard(terrainMutex);
		for (const auto& slot : terrainPool) {
			if (slot.busy || slot.recording) return false;
			if (slot.value && slot.fence) {
				const auto done = slot.fence->GetCompletedValue();
				if (done != UINT64_MAX && done < slot.value) return false;   // a removed device (UINT64_MAX) has nothing left to wait for
			}
		}
		for (auto& slot : terrainPool) slot = {};
		terrainPipeline.Reset();
		terrainRoot.Reset();
		return true;
	}

	// Present is the only writer. Unpublish before choosing a slot. The native
	// recorder reserves it under the same lock, then records without the lock.
	bool PublishTerrain(ID3D12Device* device, const std::vector<SmQuad>& quads, int generation, bool preUI)
	{
		TerrainBatch* batch = nullptr;
		{
			std::lock_guard guard(terrainMutex);
			terrainCurrent = nullptr;
			for (auto& slot : terrainPool) {
				if (slot.busy) continue;
				if (slot.value) {
					const auto done = slot.fence->GetCompletedValue();
					if (done == UINT64_MAX || done < slot.value) continue;
				}
				batch = &slot;
				break;
			}
		}
		if (!batch) {
			terrainPublished = false;
			return true; // pool busy, use Present and retry on the next frame
		}
		if (!terrainPipeline && !BuildTerrainPipeline(device)) return false;
		if (!batch->fence) {
			if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&batch->fence)))) return false;
			batch->fence->SetName(L"OutpostResourceMap terrain fence");
		}
		const size_t bytes = quads.size() * sizeof(SmQuad);
		if (!batch->upload || batch->upload->GetDesc().Width < bytes) {
			// Geometric growth: small increases in the quad count must not reallocate a buffer every frame.
			const UINT64 old = batch->upload ? batch->upload->GetDesc().Width : 0;
			const UINT64 want = std::max<UINT64>(bytes, old + old / 2);
			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_UPLOAD;
			heap.CreationNodeMask = heap.VisibleNodeMask = 1;
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = (want + 65535) & ~UINT64(65535);
			desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			batch->upload.Reset();
			batch->mapped = nullptr;
			if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&batch->upload)))) return false;
			batch->upload->SetName(L"OutpostResourceMap terrain quads");
		}
		if (!batch->mapped) {
			const D3D12_RANGE read{ 0, 0 };
			if (FAILED(batch->upload->Map(0, &read, &batch->mapped))) { batch->mapped = nullptr; return false; }
		}
		if (bytes) std::memcpy(batch->mapped, quads.data(), bytes);
		batch->count = static_cast<UINT>(quads.size());
		batch->generation = generation;
		batch->preUI = preUI;
		batch->width = outputWidth; batch->height = outputHeight;
		std::lock_guard guard(terrainMutex);
		terrainCurrent = batch;
		terrainPublished = true;
		return true;
	}

	// The quads last uploaded: an identical rebuild (a depth refresh that changed nothing visible) is not uploaded again.
	std::vector<SmQuad> lastPublishedQuads;
	static int lastPublishedGeneration = -1;
	static bool lastPublishedPreUI = false;
	bool TerrainUnchanged(const std::vector<SmQuad>& quads, int generation, bool preUI)
	{
		return terrainPublished.load() && generation == lastPublishedGeneration && preUI == lastPublishedPreUI
			&& quads.size() == lastPublishedQuads.size()
			&& (quads.empty() || std::memcmp(quads.data(), lastPublishedQuads.data(), quads.size() * sizeof(SmQuad)) == 0);
	}
	void RememberPublished(const std::vector<SmQuad>& quads, int generation, bool preUI)
	{
		lastPublishedQuads = quads; lastPublishedGeneration = generation; lastPublishedPreUI = preUI;
	}

	// Present thread, once per frame. A reservation whose command list never reached ExecuteCommandLists (the game dropped the list)
	// would keep its slot busy forever, and six such events exhaust the pool so OverlayStop could never finish. After ten Presents
	// (graph latency can span a few frames) stop reserving (terrainFailed) and log once; the slot stays busy, so the upload is never released while the list could still run.
	void AgeTerrainReservations()
	{
		if (!terrainPending.load()) return;
		std::lock_guard guard(terrainMutex);
		for (auto& slot : terrainPool) {
			if (!slot.recording) { slot.unmatchedPresents = 0; continue; }
			if (++slot.unmatchedPresents >= 10 && !terrainFailed.exchange(true))
				Log("surface composite: a terrain command list was never submitted, terrain batching disabled");
		}
	}

	TerrainBatch* ReserveTerrain(ID3D12CommandList* list, bool preUI, UINT w, UINT h, UINT64 frame)
	{
		std::lock_guard guard(terrainMutex);
		auto* batch = terrainCurrent;
		if (!batch || batch->preUI != preUI || batch->generation != MapGeneration() || batch->busy) return nullptr;
		if (preUI && (batch->width != w || batch->height != h || frame != terrainFrame || terrainDrawn == frame)) return nullptr;
		batch->busy = true;
		batch->recording = list;
		batch->unmatchedPresents = 0;
		++terrainPending;
		return batch;
	}

	// Match before forwarding. A game thread can reset/reuse the list as soon
	// as ExecuteCommandLists returns. Keep the upload reserved through Signal.
	void MatchTerrainLists(TerrainSubmissions& submitted, UINT count, ID3D12CommandList* const* lists)
	{
		std::lock_guard guard(terrainMutex);
		size_t i = 0;
		for (auto& slot : terrainPool) {
			if (!slot.recording || std::find(lists, lists + count, slot.recording) == lists + count) continue;
			submitted[i++] = &slot;
			slot.recording = nullptr;
			--terrainPending;
		}
	}

	void TerrainSubmitted(ID3D12CommandQueue* queue, const TerrainSubmissions& submitted)
	{
		for (auto* batch : submitted) {
			if (!batch) break;
			// Consecutive reads of immutable data are ordered on one queue.
			// A different queue cannot supersede an unfinished fence.
			if ((batch->queue && batch->queue.Get() != queue && batch->fence->GetCompletedValue() != batch->value)
				|| FAILED(queue->Signal(batch->fence.Get(), ++batch->value))) {
				if (!terrainFailed.exchange(true)) Log("surface composite: unconfirmed terrain submission, retaining GPU resources");
				continue; // busy remains set, preventing reuse and unload
			}
			if (batch->queue.Get() != queue) batch->queue = queue;
			std::lock_guard guard(terrainMutex);
			batch->busy = false;
		}
	}

	void RecordTerrain(ID3D12GraphicsCommandList* list, const TerrainBatch& batch, UINT w, UINT h)
	{
		const D3D12_VIEWPORT viewport{ 0.f, 0.f, float(w), float(h), 0.f, 1.f };
		const D3D12_RECT scissor{ 0, 0, LONG(w), LONG(h) };
		list->RSSetViewports(1, &viewport);
		list->RSSetScissorRects(1, &scissor);
		list->SetGraphicsRootSignature(terrainRoot.Get());
		list->SetPipelineState(terrainPipeline.Get());
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		list->SetGraphicsRootShaderResourceView(0, batch.upload->GetGPUVirtualAddress());
		const float scale[] = { 2.f / w, -2.f / h };
		list->SetGraphicsRoot32BitConstants(1, 2, scale, 0);
		list->DrawInstanced(4, batch.count, 0, 0);
	}

	static void DrawCompositeTerrain(void* graph, void* pass)
	{
		if (terrainFailed.load() || !terrainPublished.load()) return;
		const auto frame = terrainFrame.load();
		__try {
			const PassArgs a = DecodePass(pass);
			const auto* output = findPassResource(a.lookup, a.entries + 0x20);
			if (!output) return;
			const UINT w = *reinterpret_cast<const UINT*>(output + 0x14);
			const UINT h = *reinterpret_cast<const UINT*>(output + 0x18);
			if (!w || !h || !findPassResource(a.lookup, a.entries)) return; // require the native movie input too
			const auto* rtv = *reinterpret_cast<const D3D12_CPU_DESCRIPTOR_HANDLE* const*>(output + 8);
			using GraphContextFn = const unsigned char* (*)(void*);
			const auto context = reinterpret_cast<GraphContextFn>(addr::Resolve(addr::RenderGraphContext));
			if (!rtv || !rtv->ptr || !context) return;
			const auto* data = context(graph);
			if (!data) return;
			auto* list = *reinterpret_cast<ID3D12GraphicsCommandList* const*>(data + 0x60);
			if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
			const auto* batch = ReserveTerrain(list, true, w, h, frame);
			if (!batch) return;
			list->OMSetRenderTargets(1, rtv, FALSE, nullptr);
			RecordTerrain(list, *batch, w, h);
			terrainDrawn = frame;
			gpudiag::Note(gpudiag::Op::NativeTerrain, nullptr, list, frame, 0, batch->count);
			static std::atomic<bool> logged{ false };
			if (!logged.exchange(true)) Log("surface composite: recorded pre-UI terrain (%u quads, 1 draw)", batch->count);
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			terrainFailed = true;
			terrainDrawn = 0;
			Log("surface composite: terrain draw disabled after a fault");
		}
	}

	// The command list the composite pass records into (null if it cannot be read).
	static ID3D12CommandList* CompositeList(void* graph)
	{
		__try {
			using GraphContextFn = const unsigned char* (*)(void*);
			const auto context = reinterpret_cast<GraphContextFn>(addr::Resolve(addr::RenderGraphContext));
			const auto* data = context ? context(graph) : nullptr;
			return data ? *reinterpret_cast<ID3D12CommandList* const*>(data + 0x60) : nullptr;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return nullptr;
		}
	}

	void HookComposite(void* renderer, void* graph, void* pass)
	{
		InFlight inflight;
		if (!g_stopping && OverlaySurfaceOn() && SurfaceMapOpen()) {
			if (VerboseLogsEnabled()) TraceComposite(pass);
			DepthNoteCompositeList(CompositeList(graph));   // depth copies under frame generation follow this list (DepthAfterCompositeSubmit)
			DrawCompositeTerrain(graph, pass);
		}
		originalComposite(renderer, graph, pass);
	}
}
