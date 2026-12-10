#include "overlay.h"
#include "resources.h"
#include "surfacemap.h"
#include "camera.h"
#include "depthcap.h"
#include "log.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <atomic>
#include <thread>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstring>

#include "MinHook.h"
#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_win32.h"

namespace rs
{
	namespace
	{
		using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
		using ExecFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
		using ResizeFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

		PresentFn oPresent = nullptr;
		ExecFn    oExec = nullptr;
		ResizeFn  oResize = nullptr;

		ID3D12CommandQueue* g_queue = nullptr;

		struct Frame
		{
			ID3D12CommandAllocator* alloc{};
			ID3D12Resource*         backbuf{};
			D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
			UINT64                  fenceVal{};
		};

		bool                         g_init = false;
		bool                         g_failed = false;
		ID3D12Device*                g_dev = nullptr;
		ID3D12DescriptorHeap*        g_srvHeap = nullptr;
		ID3D12DescriptorHeap*        g_rtvHeap = nullptr;
		ID3D12GraphicsCommandList*   g_cl = nullptr;
		ID3D12Fence*                 g_fence = nullptr;
		HANDLE                       g_fenceEvent = nullptr;
		UINT64                       g_fenceCounter = 0;
		std::vector<Frame>           g_frames;
		UINT                         g_rtvInc = 0;
		HWND                         g_hwnd = nullptr;
		DXGI_FORMAT                  g_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;

		bool     g_panelOn = false;          // F6: the Outpost Resources panel (off by default)
		bool     g_miniVisible = false;
		float    g_zoomMini = 250.f;          // half-width of the mini map in metres (Numpad +/- zoom)
		bool     g_smEnabled = true;          // F10: draw resources over the in-game Surface Map
		bool     g_smActive = false;          // surface map open (and the overlay on) this frame
		Snapshot g_snap;

		void SrvAlloc(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
		{
			static UINT next = 0;
			const UINT inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			auto c = info->SrvDescriptorHeap->GetCPUDescriptorHandleForHeapStart();
			auto g = info->SrvDescriptorHeap->GetGPUDescriptorHandleForHeapStart();
			c.ptr += SIZE_T(next) * inc;
			g.ptr += UINT64(next) * inc;
			++next;
			*cpu = c;
			*gpu = g;
		}
		void SrvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_GPU_DESCRIPTOR_HANDLE) {}

		void ReleaseFrames()
		{
			for (auto& f : g_frames) {
				if (f.alloc) f.alloc->Release();
				if (f.backbuf) f.backbuf->Release();
			}
			g_frames.clear();
		}

		// release everything InitImGui created (used when initialisation fails part-way)
		void CleanupInit()
		{
			ReleaseFrames();
			if (g_cl) { g_cl->Release(); g_cl = nullptr; }
			if (g_fence) { g_fence->Release(); g_fence = nullptr; }
			if (g_fenceEvent) { CloseHandle(g_fenceEvent); g_fenceEvent = nullptr; }
			if (g_rtvHeap) { g_rtvHeap->Release(); g_rtvHeap = nullptr; }
			if (g_srvHeap) { g_srvHeap->Release(); g_srvHeap = nullptr; }
			if (g_dev) { g_dev->Release(); g_dev = nullptr; }
		}

		void WaitIdle()
		{
			if (!g_fence || !g_queue) return;
			const UINT64 v = ++g_fenceCounter;
			if (SUCCEEDED(g_queue->Signal(g_fence, v)) && g_fence->GetCompletedValue() < v) {
				g_fence->SetEventOnCompletion(v, g_fenceEvent);
				WaitForSingleObject(g_fenceEvent, 2000);
			}
		}

		bool CreateFrames(IDXGISwapChain3* sc, UINT count)
		{
			ReleaseFrames();
			g_frames.resize(count);
			auto h = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
			for (UINT i = 0; i < count; ++i) {
				auto& f = g_frames[i];
				if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.alloc)))) return false;
				if (FAILED(sc->GetBuffer(i, IID_PPV_ARGS(&f.backbuf)))) return false;
				f.rtv = h;
				g_dev->CreateRenderTargetView(f.backbuf, nullptr, f.rtv);
				h.ptr += g_rtvInc;
			}
			return true;
		}

		bool InitImGui(IDXGISwapChain* sc)
		{
			IDXGISwapChain3* sc3 = nullptr;
			if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) { Log("overlay: swapchain is not IDXGISwapChain3"); return false; }
			DXGI_SWAP_CHAIN_DESC desc{};
			sc3->GetDesc(&desc);
			g_hwnd = desc.OutputWindow;
			g_fmt = desc.BufferDesc.Format;
			if (FAILED(sc3->GetDevice(IID_PPV_ARGS(&g_dev)))) { Log("overlay: GetDevice failed (not a D3D12 swapchain?)"); sc3->Release(); return false; }

			const UINT n = desc.BufferCount;
			D3D12_DESCRIPTOR_HEAP_DESC sd{};
			sd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			sd.NumDescriptors = 64;
			sd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
			D3D12_DESCRIPTOR_HEAP_DESC rd{};
			rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
			rd.NumDescriptors = n;
			if (FAILED(g_dev->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&g_srvHeap))) ||
				FAILED(g_dev->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&g_rtvHeap)))) { sc3->Release(); CleanupInit(); return false; }
			g_rtvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
			if (!CreateFrames(sc3, n)) { sc3->Release(); CleanupInit(); return false; }
			if (FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_frames[0].alloc, nullptr, IID_PPV_ARGS(&g_cl)))) { sc3->Release(); CleanupInit(); return false; }
			g_cl->Close();
if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))) || !(g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr))) { sc3->Release(); CleanupInit(); return false; }

			IMGUI_CHECKVERSION();
			ImGui::CreateContext();
			ImGuiIO& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
			ImGui::StyleColorsDark();
			ImGui_ImplWin32_Init(g_hwnd);

			ImGui_ImplDX12_InitInfo ii;
			ii.Device = g_dev;
			ii.CommandQueue = g_queue;
			ii.NumFramesInFlight = static_cast<int>(n);
			ii.RTVFormat = g_fmt;
			ii.SrvDescriptorHeap = g_srvHeap;
			ii.SrvDescriptorAllocFn = SrvAlloc;
			ii.SrvDescriptorFreeFn = SrvFree;
			if (!ImGui_ImplDX12_Init(&ii)) { sc3->Release(); ImGui_ImplWin32_Shutdown(); ImGui::DestroyContext(); CleanupInit(); return false; }
			sc3->Release();
			Log("overlay: ImGui initialised (%u buffers, fmt %d)", n, int(g_fmt));
			return true;
		}

		// Key presses are latched by a 4 ms polling thread so a tap is never lost between two (possibly slow) frames.
		std::atomic<int> g_press[256];
		std::atomic<bool> g_inputThreadStarted{ false };
		int Pressed(int vk) { return g_press[vk & 255].exchange(0); }

		void InputThread()
		{
static const int keys[] = { VK_F6, VK_F8, VK_F10, VK_ADD, VK_SUBTRACT, VK_DECIMAL };
			bool prev[256] = {};
			for (;;) {
				Sleep(4);
				const bool focused = g_hwnd && GetForegroundWindow() == g_hwnd;
				for (int vk : keys) {
					const bool d = focused && (GetAsyncKeyState(vk) & 0x8000) != 0;
					if (d && !prev[vk]) g_press[vk].fetch_add(1);
					prev[vk] = d;
				}
			}
		}

		void EnsureInputThread() { if (!g_inputThreadStarted.exchange(true)) std::thread(InputThread).detach(); }

		void DrawMiniMap();

		void DrawSurfaceMapOverlay(const SMCamera& cam);

		void DrawUI()
		{
			{
				const bool smOpen = SurfaceMapOpen();
				SMCamera cam;
				g_smActive = g_smEnabled && smOpen && GetSurfaceMapCamera(cam);
				if (g_smActive) { SetViewsActive(false, true); DrawSurfaceMapOverlay(cam); return; }
				if (smOpen) { SetViewsActive(false, false); return; }   // surface map open with the overlay off: show nothing at all
			}
			SetViewsActive(g_panelOn, g_miniVisible);
// no panels at the main menu or on loading screens: the game world is not running, or no planet surface is loaded
			const bool worldOk = WorldActive();
			const bool snapShown = g_snap.valid || g_snap.status.rfind("Unsupported", 0) == 0 || g_snap.status.rfind("Engine", 0) == 0;
if (g_panelOn && worldOk && snapShown) {
	ImGui::SetNextWindowPos(ImVec2(24.f, 140.f), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowBgAlpha(0.55f);
	ImGui::Begin("Outpost Resources", nullptr,
		ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings);
	if (!g_snap.valid) {
		ImGui::TextUnformatted(g_snap.status.c_str());
	} else {
		if (g_snap.lines.empty()) ImGui::TextUnformatted("No resources within this radius");
		for (auto& l : g_snap.lines) ImGui::Text("%-20s %-20s %3.0f%%", l.name.c_str(), l.rarity.c_str(), l.richness * 100.f);
	}
	ImGui::Separator();
	ImGui::TextDisabled("F6 this panel   F8 mini map");
	ImGui::End();
}
MapSetInterest(false, 0, 0, 0);
			if (g_miniVisible && worldOk) DrawMiniMap();
		}

		const char* Compass(float deg)
		{
			static const char* n[] = { "N", "NE", "E", "SE", "S", "SW", "W", "NW" };
			int i = static_cast<int>(std::floor((deg + 22.5f) / 45.f)) & 7;
			return n[i];
		}

		void FmtDist(char* buf, size_t n, float m)
		{
			if (m >= 1000.f) snprintf(buf, n, "%.1f km", m / 1000.f); else snprintf(buf, n, "%.0f m", m);
		}

		// Heading-up mini map: the map rotates so the direction the player faces is always up.
		void DrawMiniMap()
		{
			ImGuiIO& io = ImGui::GetIO();
			const float half = g_zoomMini;
			const float S = 300.f;
			MapView mv;
			GetMapView(mv, half * 1.45f, 0.f, 0.f, S * 1.45f);   // request the corners too: the rotated square needs a larger area
			if (!mv.valid) return;   // no planet surface loaded (main menu, space, loading): draw nothing
			ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 24.f, 140.f), ImGuiCond_Always, ImVec2(1.f, 0.f));
			ImGui::SetNextWindowBgAlpha(0.65f);
			ImGui::Begin("Resource Mini Map", nullptr,
				ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar);
	ImGui::BeginGroup();
	const ImVec2 p0 = ImGui::GetCursorScreenPos();
			ImDrawList* dl = ImGui::GetWindowDrawList();
			dl->AddRectFilled(p0, ImVec2(p0.x + S, p0.y + S), IM_COL32(12, 14, 18, 255));
			dl->PushClipRect(p0, ImVec2(p0.x + S, p0.y + S), true);
			const float ppm = S / (2.f * half);
			const ImVec2 c(p0.x + S * 0.5f, p0.y + S * 0.5f);   // the player is always at the centre
			static float s_heading = 0.f;   // follows the viewport camera; falls back to the player's body heading until the camera is found
			{ float cy; if (GetCameraYaw(&cy)) s_heading = cy; else if (!std::isfinite(s_heading) || s_heading == 0.f) s_heading = mv.heading; }
			const float sn = std::sin(s_heading), cs = std::cos(s_heading);
			// world offset (east dx, north dy) -> screen, with the facing direction up
			auto toScreen = [&](float dx, float dy) { return ImVec2(c.x + (dx * cs - dy * sn) * ppm, c.y - (dx * sn + dy * cs) * ppm); };
			for (auto& cell : mv.cells) {
				const float s = cell.size + 0.6f / ppm;
				dl->AddQuadFilled(toScreen(cell.x, cell.y), toScreen(cell.x + s, cell.y), toScreen(cell.x + s, cell.y + s), toScreen(cell.x, cell.y + s),
					cell.color == 1 ? IM_COL32(34, 38, 46, 255) : cell.color);
			}
			// range rings around the player at a readable step
			{
				static const float steps[] = { 25, 50, 100, 250, 500, 1000, 2000, 5000 };
				float step = steps[7];
				for (float s : steps) if (s * ppm >= S * 0.12f) { step = s; break; }
				for (float r = step; r < half * 2.f && r * ppm < S * 1.5f; r += step) {
					dl->AddCircle(c, r * ppm, IM_COL32(255, 255, 255, 34), 64);
					char t[24]; FmtDist(t, sizeof(t), r);
					dl->AddText(ImVec2(c.x + r * ppm * 0.7071f + 2.f, c.y - r * ppm * 0.7071f - 12.f), IM_COL32(255, 255, 255, 120), t);
				}
			}
			dl->AddCircle(c, GetRadius() * ppm, IM_COL32(255, 255, 255, 120), 64, 1.5f);   // outpost radius
			// player arrow: fixed, pointing up (the map turns instead)
			const float L = 10.f;
			dl->AddTriangleFilled(ImVec2(c.x, c.y - L), ImVec2(c.x - L * 0.55f, c.y + L * 0.6f), ImVec2(c.x + L * 0.55f, c.y + L * 0.6f), IM_COL32(255, 255, 255, 255));
			// north marker on the rim, moving as the map turns
			{
				const ImVec2 n = toScreen(0.f, half * 0.88f);
				dl->AddText(ImVec2(n.x - 4.f, n.y - 7.f), IM_COL32(255, 120, 120, 230), "N");
			}
			dl->PopClipRect();
			dl->AddRect(p0, ImVec2(p0.x + S, p0.y + S), IM_COL32(255, 255, 255, 60));
			ImGui::Dummy(ImVec2(S, S));
			char vd[24]; FmtDist(vd, sizeof(vd), half);
			ImGui::TextDisabled("%s   view +/-%s%s", mv.filter >= 0 ? mv.filterName.c_str() : "all resources", vd, mv.scanning ? "   scanning..." : "");
			ImGui::EndGroup();
			ImGui::SameLine();
			ImGui::BeginGroup();
			std::vector<const MapLegendEntry*> rows;
			for (auto& e : mv.legend) rows.push_back(&e);
			std::sort(rows.begin(), rows.end(), [](auto a, auto b) { return a->rank != b->rank ? a->rank > b->rank : a->name < b->name; });
			for (auto* e : rows) {
				const ImVec2 q = ImGui::GetCursorScreenPos();
				dl->AddRectFilled(q, ImVec2(q.x + 10, q.y + 12), e->color);
				ImGui::Dummy(ImVec2(14, 0));
				ImGui::SameLine();
				if (e->nearest >= 0) { char d[24]; FmtDist(d, sizeof(d), e->nearest); ImGui::Text("%-16s %8s %-2s", e->name.c_str(), d, Compass(e->bearing)); }
				else ImGui::TextDisabled("%-16s  not found yet", e->name.c_str());
			}
			ImGui::EndGroup();
			ImGui::End();
		}

		// ---------------- in-game Surface Map overlay ----------------
		// Projects world points with the game's own view-projection rows (read from its live camera).
		struct Proj
		{
			float M[16];
			float sw, sh;
			inline bool Project(float x, float y, float z, ImVec2& out) const
			{
				const float wc = M[12] * x + M[13] * y + M[14] * z + M[15];
				if (wc < 1.f) return false;
				const float inv = 1.f / wc;
				const float xc = M[0] * x + M[1] * y + M[2] * z + M[3];
				const float yc = M[4] * x + M[5] * y + M[6] * z + M[7];
				out = ImVec2((xc * inv + 1.f) * 0.5f * sw, (1.f - yc * inv) * 0.5f * sh);
				return true;
			}
		};

		// Where the mouse cursor points on the terrain: casts a ray through the cursor pixel using the game's own projection and
		// walks it down until it meets the terrain height grid. Returns false if the cursor is outside the window or over unseen terrain.
		bool CursorGround(const SMCamera& cam, float W, float H, float* gx, float* gy)
		{
			POINT pt;
			RECT rc;
			if (!g_hwnd || !GetCursorPos(&pt) || !ScreenToClient(g_hwnd, &pt) || !GetClientRect(g_hwnd, &rc) || rc.right <= 0 || rc.bottom <= 0) return false;
			const float sx = pt.x * W / rc.right, sy = pt.y * H / rc.bottom;
			if (sx < 0 || sy < 0 || sx > W || sy > H) return false;
			const float a = 2.f * sx / W - 1.f, b = 1.f - 2.f * sy / H;
			const float* M = cam.proj;
			const float A[9] = { M[0], M[1], M[2], M[4], M[5], M[6], M[12], M[13], M[14] };
			const float det = A[0] * (A[4] * A[8] - A[5] * A[7]) - A[1] * (A[3] * A[8] - A[5] * A[6]) + A[2] * (A[3] * A[7] - A[4] * A[6]);
			if (std::fabs(det) < 1e-9f) return false;
			const float id = 1.f / det;
			const float inv[9] = {
				(A[4] * A[8] - A[5] * A[7]) * id, (A[2] * A[7] - A[1] * A[8]) * id, (A[1] * A[5] - A[2] * A[4]) * id,
				(A[5] * A[6] - A[3] * A[8]) * id, (A[0] * A[8] - A[2] * A[6]) * id, (A[2] * A[3] - A[0] * A[5]) * id,
				(A[3] * A[7] - A[4] * A[6]) * id, (A[1] * A[6] - A[0] * A[7]) * id, (A[0] * A[4] - A[1] * A[3]) * id };
			auto pointAt = [&](float zv, float& x, float& y, float& z) {   // world point on the cursor ray at view depth zv
				const float rx = a * zv - M[3], ry = b * zv - M[7], rz = zv - M[15];
				x = inv[0] * rx + inv[1] * ry + inv[2] * rz;
				y = inv[3] * rx + inv[4] * ry + inv[5] * rz;
				z = inv[6] * rx + inv[7] * ry + inv[8] * rz;
			};
			const float z0 = cam.dist * 0.2f, z1 = cam.dist * 3.f, step = std::clamp(cam.dist * 0.004f, 2.f, 20.f);
			float prevZ = z0, x, y, z, th;
			bool prevAbove = false, havePrev = false;
			for (float zv = z0; zv <= z1; zv += step) {
				pointAt(zv, x, y, z);
				if (!TerrainHeightKnown(x, y, &th)) { havePrev = false; continue; }
				const bool above = z > th;
				if (havePrev && prevAbove && !above) {            // crossed the surface between prevZ and zv: refine
					float lo = prevZ, hi = zv;
					for (int i = 0; i < 14; ++i) {
						const float mid = 0.5f * (lo + hi);
						pointAt(mid, x, y, z);
						if (TerrainHeightKnown(x, y, &th) && z > th) lo = mid; else hi = mid;
					}
					pointAt(0.5f * (lo + hi), x, y, z);
					*gx = x; *gy = y;
					return true;
				}
				prevAbove = above; prevZ = zv; havePrev = true;
			}
			return false;
		}

		void DrawSurfaceMapOverlay(const SMCamera& cam)
		{
			if (!cam.hasProj) return;
			LARGE_INTEGER t0, t1, fq;
			QueryPerformanceCounter(&t0);
			ImGuiIO& io = ImGui::GetIO();
			const float W = io.DisplaySize.x, H = io.DisplaySize.y;
			Proj pr;
			std::memcpy(pr.M, cam.proj, sizeof(pr.M));
			pr.sw = W; pr.sh = H;

			DepthTick(g_dev, g_queue, cam, W, H);
			float pp[3]{};
			if (!GetPlayerPos(pp)) return;
			const float focal = W * 0.5f * cam.proj[0];                 // pixel focal length
			const float half = std::min(6000.f, cam.dist * 1.15f);      // world area to request: about one camera distance around the target
			const float ppm = focal / cam.dist;                         // pixels per metre at the target
			float bnd[4]{};
			const bool haveBounds = GetSurfaceMapBounds(bnd);           // only draw inside the terrain the game has loaded
			MapView mv;
			GetMapView(mv, half, cam.tx - pp[0], cam.ty - pp[1], ppm * 2.f * half, true, haveBounds ? bnd : nullptr);
			MapSetInterest(true, cam.tx, cam.ty, std::min(cam.dist, 1400.f));
			if (!mv.valid) return;

			ImDrawList* dl = ImGui::GetBackgroundDrawList();
			// keep clear of the game's own UI: info panel (left), side tab, bottom prompts
			const float uiX = W * 0.25f, uiY0 = H * 0.04f, uiY1 = H * 0.70f, uiY2 = H * 0.90f;
			int drawn = 0;
			for (const auto& c : mv.cells) {
				const float wx = cam.tx + c.x, wy = cam.ty + c.y, s = c.size, hs = s * 0.5f;
				float z;
				if (!TerrainHeightKnown(wx + hs, wy + hs, &z)) continue;   // no terrain here (not seen by the depth buffer yet)
				ImVec2 mid;
				if (!pr.Project(wx + hs, wy + hs, z, mid)) continue;
				if (mid.x < -60.f || mid.x > W + 60.f || mid.y < -60.f || mid.y > H + 60.f) continue;
				if ((mid.x < uiX && mid.y > uiY0 && mid.y < uiY1) || mid.y > uiY2) continue;
				ImVec2 a, b, d, e;
				if (!pr.Project(wx, wy, z, a) || !pr.Project(wx + s, wy, z, b) || !pr.Project(wx + s, wy + s, z, d) || !pr.Project(wx, wy + s, z, e)) continue;
				dl->AddQuadFilled(a, b, d, e, (c.color & 0x00FFFFFF) | 0xAA000000);
				++drawn;
			}

			// self-check: where the player should be (compare with the game's own player icon)
			ImVec2 me;
			if (pr.Project(pp[0], pp[1], pp[2], me)) {
				dl->AddCircle(me, 16.f, IM_COL32(255, 255, 0, 255), 24, 2.f);
				dl->AddCircle(me, 22.f, IM_COL32(0, 0, 0, 160), 24, 1.f);
			}

			// "if I build here": outpost-radius circle around the mouse cursor (the map centre when the cursor is not over terrain)
			float bx = cam.tx, by = cam.ty;
			{ float gx, gy; if (CursorGround(cam, W, H, &gx, &gy) && (!haveBounds || (gx >= bnd[0] && gx <= bnd[2] && gy >= bnd[1] && gy <= bnd[3]))) { bx = gx; by = gy; } }
			{
				const float R = GetRadius();
				ImVec2 ring[73];
				int nr = 0;
				for (int k = 0; k <= 72; ++k) {
					const float a = 6.2831853f * k / 72.f;
					const float rx = bx + R * std::cos(a), ry = by + R * std::sin(a);
					if (haveBounds && (rx < bnd[0] || rx > bnd[2] || ry < bnd[1] || ry > bnd[3])) continue;
					if (pr.Project(rx, ry, TerrainHeightAt(rx, ry, cam.tz), ring[nr])) ++nr;
				}
				if (nr > 2) dl->AddPolyline(ring, nr, IM_COL32(255, 255, 255, 230), ImDrawFlags_None, 2.f);
				ImVec2 ctr;
				if (pr.Project(bx, by, TerrainHeightAt(bx, by, cam.tz), ctr)) {
					dl->AddLine(ImVec2(ctr.x - 9, ctr.y), ImVec2(ctr.x + 9, ctr.y), IM_COL32(255, 255, 255, 230), 2.f);
					dl->AddLine(ImVec2(ctr.x, ctr.y - 9), ImVec2(ctr.x, ctr.y + 9), IM_COL32(255, 255, 255, 230), 2.f);
				}
			}

			// legend, top-right
			const float lx = W - 330.f, ly = 70.f;
			std::vector<const MapLegendEntry*> rows;
			for (auto& e2 : mv.legend) rows.push_back(&e2);
			std::sort(rows.begin(), rows.end(), [](auto a2, auto b2) { return a2->rank != b2->rank ? a2->rank > b2->rank : a2->name < b2->name; });
			dl->AddRectFilled(ImVec2(lx - 10, ly - 8), ImVec2(W - 20, ly + 26.f + rows.size() * 20.f), IM_COL32(10, 12, 16, 200), 4.f);
			dl->AddText(ImVec2(lx, ly), IM_COL32(255, 255, 255, 230), "Nearest to you");
			float yy = ly + 22.f;
			for (auto* e2 : rows) {
				dl->AddRectFilled(ImVec2(lx, yy + 2), ImVec2(lx + 12, yy + 14), e2->color);
				char line[96];
				if (e2->nearest >= 0) snprintf(line, sizeof(line), "%-14s %6.0f m %s", e2->name.c_str(), e2->nearest, Compass(e2->bearing)); else snprintf(line, sizeof(line), "%-14s not found yet", e2->name.c_str());
				dl->AddText(ImVec2(lx + 20, yy), IM_COL32(235, 235, 235, 235), line);
				yy += 20.f;
			}
			{
				std::vector<AreaEntry> area;
				float known = 0.f;
				GetAreaSummary(bx, by, GetRadius(), area, known);
				float y2 = yy + 10.f;
				dl->AddRectFilled(ImVec2(lx - 10, y2 - 6.f), ImVec2(W - 20, y2 + 28.f + std::max<size_t>(1, area.size()) * 20.f), IM_COL32(10, 12, 16, 200), 4.f);
				char hd[96];
				snprintf(hd, sizeof(hd), "Build at the +%s", known < 0.95f ? "  scanning..." : "");
				dl->AddText(ImVec2(lx, y2), IM_COL32(255, 255, 255, 230), hd);
				y2 += 22.f;
				if (area.empty()) dl->AddText(ImVec2(lx, y2), IM_COL32(200, 200, 200, 220), "no resources found");
				for (auto& e3 : area) {
					dl->AddRectFilled(ImVec2(lx, y2 + 2), ImVec2(lx + 12, y2 + 14), e3.color);
					char l3[96];
					snprintf(l3, sizeof(l3), "%-14s %3.0f%%", e3.name.c_str(), e3.coverage * 100.f);
					dl->AddText(ImVec2(lx + 20, y2), IM_COL32(235, 235, 235, 235), l3);
					y2 += 20.f;
				}
			}
			char info[128];
			snprintf(info, sizeof(info), "Surface map resources ON   F10 off   Num . to cycle resources");
			{
				const ImVec2 ts = ImGui::CalcTextSize(info);
				const float tx0 = W * 0.5f - ts.x * 0.5f;
				dl->AddRectFilled(ImVec2(tx0 - 10.f, 3.f), ImVec2(tx0 + ts.x + 10.f, 13.f + ts.y), IM_COL32(10, 12, 16, 200), 4.f);
				dl->AddText(ImVec2(tx0, 8.f), IM_COL32(255, 255, 255, 230), info);
			}

			// cost of this overlay, logged every 10 s while it is shown
			QueryPerformanceCounter(&t1);
			QueryPerformanceFrequency(&fq);
			static double acc = 0, worst = 0; static int frames = 0; static DWORD last = 0;
			const double ms = 1000.0 * (t1.QuadPart - t0.QuadPart) / fq.QuadPart;
			acc += ms; worst = std::max(worst, ms); ++frames;
			const DWORD now = GetTickCount();
			if (now - last > 10000) { if (last) Log("perf (10 s): surface overlay avg %.2f / worst %.2f ms over %d frames, %d cells drawn", acc / frames, worst, frames, drawn); last = now; acc = worst = 0; frames = 0; }
		}

		void Render(IDXGISwapChain* sc)
		{
			IDXGISwapChain3* sc3 = nullptr;
			if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) return;
			const UINT idx = sc3->GetCurrentBackBufferIndex();
			sc3->Release();
			if (idx >= g_frames.size()) return;
			auto& f = g_frames[idx];

			if (g_fence->GetCompletedValue() < f.fenceVal) {
				g_fence->SetEventOnCompletion(f.fenceVal, g_fenceEvent);
				WaitForSingleObject(g_fenceEvent, 2000);
			}

			ImGui_ImplDX12_NewFrame();
			ImGui_ImplWin32_NewFrame();
			ImGui::NewFrame();
			DrawUI();
			ImGui::Render();

			f.alloc->Reset();
			g_cl->Reset(f.alloc, nullptr);
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = f.backbuf;
			b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
			b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
			g_cl->ResourceBarrier(1, &b);
			g_cl->OMSetRenderTargets(1, &f.rtv, FALSE, nullptr);
			g_cl->SetDescriptorHeaps(1, &g_srvHeap);
			ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_cl);
			b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
			b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
			g_cl->ResourceBarrier(1, &b);
			g_cl->Close();
			ID3D12CommandList* lists[] = { g_cl };
			g_queue->ExecuteCommandLists(1, lists);
			f.fenceVal = ++g_fenceCounter;
			g_queue->Signal(g_fence, f.fenceVal);
		}

		HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* sc, UINT sync, UINT flags)
		{
			if (g_failed) SetViewsActive(false, false);   // overlay unusable: do no background work either
			if (!g_failed && g_queue) {
				if (!g_init) {
					g_init = InitImGui(sc);
					if (!g_init) { g_failed = true; Log("overlay: init failed, overlay disabled"); }
				}
				if (g_init) {
					EnsureInputThread();
					if (Pressed(VK_F6) & 1) g_panelOn = !g_panelOn;      // F6: Outpost Resources panel
					if (Pressed(VK_F10) & 1) g_smEnabled = !g_smEnabled;
					if (Pressed(VK_F8) & 1) g_miniVisible = !g_miniVisible;   // F8: mini map
					const bool smOpenNow = SurfaceMapOpen();
					const bool needRender = g_panelOn || g_miniVisible || (g_smEnabled && smOpenNow);
					if (!needRender || (!g_smEnabled && smOpenNow)) {
						// nothing to show (also: Surface Map open with its overlay toggled off): no drawing, no scanning, no depth readback
						SetViewsActive(false, false);
						MapSetInterest(false, 0, 0, 0);
					} else {
						const bool zoomOk = g_miniVisible && !g_smActive;   // +/- only act on the mini map
for (int i = Pressed(VK_ADD); i > 0; --i) if (zoomOk) g_zoomMini = std::max(60.f, g_zoomMini * 0.8f);        // zoom in
						for (int i = Pressed(VK_SUBTRACT); i > 0; --i) if (zoomOk) g_zoomMini = std::min(600.f, g_zoomMini * 1.25f);   // zoom out
						for (int i = Pressed(VK_DECIMAL); i > 0; --i) MapCycleFilter();
						if (!g_smActive && g_panelOn) Update(g_snap);   // only the outpost panel needs the snapshot
						__try { Render(sc); } __except (EXCEPTION_EXECUTE_HANDLER) { g_failed = true; Log("overlay: exception while rendering, disabled"); }
					}
				}
			}
			return oPresent(sc, sync, flags);
		}

		void STDMETHODCALLTYPE HookExec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* l)
		{
			if (!g_queue) {
				D3D12_COMMAND_QUEUE_DESC d = q->GetDesc();
				if (d.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) { g_queue = q; Log("overlay: captured direct queue %p", (void*)q); }
			}
			oExec(q, n, l);
		}

		HRESULT STDMETHODCALLTYPE HookResize(IDXGISwapChain* sc, UINT bc, UINT w, UINT h, DXGI_FORMAT fmt, UINT fl)
		{
			if (g_init) { WaitIdle(); ReleaseFrames(); }
			HRESULT hr = oResize(sc, bc, w, h, fmt, fl);
			if (g_init && SUCCEEDED(hr)) {
				IDXGISwapChain3* sc3 = nullptr;
				if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) {
					DXGI_SWAP_CHAIN_DESC d{};
					sc3->GetDesc(&d);
					if (d.BufferCount != g_rtvHeap->GetDesc().NumDescriptors) { g_failed = true; Log("overlay: buffer count changed, disabled"); }
					else if (!CreateFrames(sc3, d.BufferCount)) { g_failed = true; Log("overlay: recreate frames failed, disabled"); ReleaseFrames(); }
					sc3->Release();
				}
			}
			return hr;
		}

		LRESULT CALLBACK DummyProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }
	}

	bool InstallOverlay()
	{
		// Build a throw-away device/queue/swapchain just to read the vtables.
		WNDCLASSEXW wc{ sizeof(wc), CS_CLASSDC, DummyProc, 0, 0, GetModuleHandleW(nullptr), nullptr, nullptr, nullptr, nullptr, L"RS_Dummy", nullptr };
		RegisterClassExW(&wc);
		HWND hwnd = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);

		ID3D12Device* dev = nullptr;
		ID3D12CommandQueue* q = nullptr;
		IDXGIFactory4* fac = nullptr;
		IDXGISwapChain1* sc1 = nullptr;
		bool ok = false;
		do {
			if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) break;
			D3D12_COMMAND_QUEUE_DESC qd{};
			qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
			if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) break;
			if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) break;
			DXGI_SWAP_CHAIN_DESC1 sd{};
			sd.BufferCount = 2;
			sd.Width = 100; sd.Height = 100;
			sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			sd.SampleDesc.Count = 1;
			if (FAILED(fac->CreateSwapChainForHwnd(q, hwnd, &sd, nullptr, nullptr, &sc1))) break;

			void** scvt = *reinterpret_cast<void***>(sc1);
			void** qvt = *reinterpret_cast<void***>(q);
			void* presentAddr = scvt[8];
			void* resizeAddr = scvt[13];
			void* execAddr = qvt[10];

			if (MH_Initialize() != MH_OK) break;
			if (MH_CreateHook(presentAddr, reinterpret_cast<void*>(&HookPresent), reinterpret_cast<void**>(&oPresent)) != MH_OK) break;
			if (MH_CreateHook(resizeAddr, reinterpret_cast<void*>(&HookResize), reinterpret_cast<void**>(&oResize)) != MH_OK) break;
			if (MH_CreateHook(execAddr, reinterpret_cast<void*>(&HookExec), reinterpret_cast<void**>(&oExec)) != MH_OK) break;
			if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) break;
			ok = true;
		} while (false);

		if (sc1) sc1->Release();
		if (fac) fac->Release();
		if (q) q->Release();
		if (dev) dev->Release();
		DestroyWindow(hwnd);
		UnregisterClassW(wc.lpszClassName, wc.hInstance);
		Log("overlay: hooks %s", ok ? "installed" : "FAILED");
		return ok;
	}
}
