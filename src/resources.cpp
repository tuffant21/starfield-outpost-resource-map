// Data source: calls the same engine routine the game's own "ResourceVeinHasKeyword" Papyrus native uses to answer
// "which resources exist at this coordinate". No address is hard-coded: the functions and globals come from the Address Library (addr.h),
// the player class from its RTTI name. Structure offsets are named in offsets.h and validated at run time (see Prepare / ScanForPlayer).
//   queryAt(mgr, const float* pos, Vec* out)  -> appends BGSResource* for that spot; free(unused, p) frees the returned buffer
//   getPlanet(ref, int* planetId, int* other)
#include "resources.h"
#include "log.h"
#include "addr.h"
#include "offsets.h"
#include "surfacemap.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstring>
#include <atomic>
#include <map>
#include <mutex>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rs
{
	namespace
	{

		using QueryAtFn = void (*)(void* mgr, const void* pos, void* outVec);
		using GetPlanetFn = std::uint8_t (*)(void* ref, int* planetId, int* other);
		using FreeFn = void (*)(void* unused, void* p);

		struct Vec3Q { std::uintptr_t begin, end, cap; };

		std::uintptr_t g_base = 0;
		std::uintptr_t g_globalG = 0;      // address of the global that holds G (resolved at start-up)
		std::uintptr_t g_playerVtbl = 0;   // PlayerCharacter vtable (RTTI, cross-checked with the Address Library)
		bool           g_resourcesOk = false;   // everything the outpost panel and maps need was found
		QueryAtFn      g_query = nullptr;
		GetPlanetFn    g_getPlanet = nullptr;
		FreeFn         g_free = nullptr;

		float g_radius = 150.f;   // OutpostBuildAreaRadius of the beacon (Starfield.esm: OutpostBeaconActivator = 150)
		float g_spacing = 9.f;   // sample spacing of the outpost-area job (about 870 points for a 150 m circle)
		std::mutex g_lock;
		Snapshot   g_latest;      // written on the game thread (or render thread fallback)
		bool       g_haveTask = false;
		DWORD      g_lastTick = 0;
		std::string g_lastLogged;
		std::string g_lastStatus;
		int            g_dbgCur = 0;
		int            g_dbgPlanet = 0;

		template <class T>
		bool Rd(std::uintptr_t addr, T& out)
		{
			__try { out = *reinterpret_cast<const T*>(addr); return true; }
			__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		// ---- locate the live PlayerCharacter by scanning the exe's global data for a pointer to an object whose
		// first qword is the PlayerCharacter vtable and whose formID (+0x28) is 0x14.
		std::uintptr_t g_playerGlobal = 0;   // address of the global that holds the pointer (0 = not found yet)
		bool           g_playerStatic = false;
		DWORD          g_lastScan = 0;

		// Committed, readable memory regions of the process, sorted, taken once per search. Checking a candidate pointer is then a binary search
// instead of a VirtualQuery call (that call per candidate made the search freeze the game for about ten seconds).
		struct MemRegion { std::uintptr_t begin, end; };

		std::vector<MemRegion> SnapshotRegions()
		{
			std::vector<MemRegion> out;
			std::uintptr_t a = 0x10000;
			MEMORY_BASIC_INFORMATION mbi{};
			while (a < 0x00007FFFFFFE0000ull && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi))) {
				const std::uintptr_t b = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress), e = b + mbi.RegionSize;
				const bool readable = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))
				&& (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY));
				if (readable) { if (!out.empty() && out.back().end == b) out.back().end = e; else out.push_back({ b, e }); }
				a = e;
			}
			return out;
		}

		bool InRegions(const std::vector<MemRegion>& r, std::uintptr_t a, std::size_t n)
		{
			auto it = std::upper_bound(r.begin(), r.end(), a, [](std::uintptr_t v, const MemRegion& m) { return v < m.begin; });
			if (it == r.begin()) return false;
			--it;
			return a >= it->begin && a + n <= it->end;
		}

		void ScanForPlayer()
		{
			const std::uintptr_t vptr = g_playerVtbl;
			if (!vptr) return;
			const std::vector<MemRegion> regions = SnapshotRegions();
			auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_base);
			auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(g_base + dos->e_lfanew);
			auto* sec = IMAGE_FIRST_SECTION(nt);
			for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
				if (std::memcmp(sec[i].Name, ".data", 5) != 0) continue;
				const std::uintptr_t lo = g_base + sec[i].VirtualAddress;
				const std::uintptr_t hi = lo + sec[i].Misc.VirtualSize;
				for (std::uintptr_t a = lo; a + 8 <= hi; a += 8) {
					std::uintptr_t q = 0;
					if (!Rd(a, q)) continue;
					if (q == vptr) {   // object embedded in .data
						std::uint32_t fid = 0;
						if (Rd(a + off::kFormId, fid) && fid == 0x14) { g_playerGlobal = a; g_playerStatic = true; return; }
						continue;
					}
					if (q < 0x10000 || q > 0x00007FFFFFFFFFFFull || (q & 7)) continue;
					if (!InRegions(regions, q, 0x30)) continue;
					std::uintptr_t first = 0;
					if (!Rd(q, first) || first != vptr) continue;
					std::uint32_t fid = 0;
					if (Rd(q + off::kFormId, fid) && fid == 0x14) { g_playerGlobal = a; g_playerStatic = false; return; }
				}
			}
		}

		std::uintptr_t GetPlayer()
		{
			if (!g_playerGlobal) {
				const DWORD now = GetTickCount();
				if (now - g_lastScan < 3000) return 0;
				g_lastScan = now;
				ScanForPlayer();
				if (g_playerGlobal)
					Log("player found: %s at rva 0x%llX", g_playerStatic ? "embedded object" : "global pointer", (unsigned long long)(g_playerGlobal - g_base));
				else
					return 0;
			}
			if (g_playerStatic) return g_playerGlobal;
			std::uintptr_t p = 0;
			Rd(g_playerGlobal, p);
			return p;
		}

		// Mirrors the engine's BSFixedString pool entry access: chars at +0x18, bit1 of flags(+0x14) => indirection via +0x08.
		std::string PoolString(std::uintptr_t p)
		{
			if (!p) return {};
			std::uint32_t fl = 0;
			if (!Rd(p + off::kPoolFlags, fl)) return {};
			for (int i = 0; i < 8 && (fl >> 1 & 1); ++i) {
				std::uintptr_t q = 0;
				if (!Rd(p + off::kPoolIndirect, q) || !q) return {};
				p = q;
				if (!Rd(p + off::kPoolFlags, fl)) return {};
			}
			char buf[96]{};
			for (int i = 0; i < 95; ++i) {
				char c = 0;
				if (!Rd(p + off::kPoolChars + i, c) || !c) break;
				buf[i] = c;
			}
			return buf;
		}

		// ---------- raw engine calls (POD only, SEH protected) ----------
		int Prepare(std::uintptr_t player, std::uintptr_t G, int* planetIdOut, std::uintptr_t* mgrOut, const char** why)
		{
			__try {
				const int cur0 = *reinterpret_cast<int*>(G + off::kWorldPlanetId);
				g_dbgCur = cur0;
				if (cur0 == 0) { *why = "Not on a planet"; return -1; }
				float px = 0, py = 0, pz = 0;
				Rd(player + off::kRefLocationX, px); Rd(player + off::kRefLocationX + 4, py); Rd(player + off::kRefLocationX + 8, pz);
				const float lim = 5.0e6f;
				if (!(px > -lim && px < lim && py > -lim && py < lim && pz > -lim && pz < lim)) { *why = "Waiting for game to load"; return -1; }
				int planetId = 0, other = 0;
				if (!g_getPlanet(reinterpret_cast<void*>(player), &planetId, &other)) { *why = "Not on a planet surface"; return -1; }
				g_dbgPlanet = planetId;
				if (cur0 != planetId) { *why = "Planet not loaded"; return -1; }
				const std::uintptr_t mgr = *reinterpret_cast<std::uintptr_t*>(G + off::kWorldResourceMgr);
				if (!mgr) { *why = "Resource manager not ready"; return -1; }
				*planetIdOut = planetId;
				*mgrOut = mgr;
				*why = nullptr;
				return 0;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				*why = "Engine call faulted";
				return -1;
			}
		}

		// Resources whose area covers the point (x,y,z). Returns count, or -1 on fault.
		int QueryPointRaw(std::uintptr_t mgr, float x, float y, float z, std::uintptr_t* out, int maxOut)
		{
			alignas(16) float p[8] = { x, y, z, 0, 0, 0, 0, 0 };
			Vec3Q v{ 0, 0, 0 };
			__try { g_query(reinterpret_cast<void*>(mgr), p, &v); } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
			int w = 0;
			__try {   // copy the result out; a fault here must not skip the free below
				int n = static_cast<int>((v.end - v.begin) / 8);
				if (n < 0 || n > 256) n = 0;
				for (int i = 0; i < n && w < maxOut; ++i) out[w++] = reinterpret_cast<std::uintptr_t*>(v.begin)[i];
			} __except (EXCEPTION_EXECUTE_HANDLER) { w = -1; }
			if (v.begin) { __try { g_free(nullptr, reinterpret_cast<void*>(v.begin)); } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; } }
			return w;
		}

		// "ResInorgCommonNickel" -> type "Inorganic", rarity "Common", name "Nickel"
		void ParseEdid(const std::string& edid, std::string& type, std::string& rarity, std::string& name)
		{
			std::string t = edid;
			auto strip = [&](const char* pfx) { const size_t n = std::strlen(pfx); if (t.compare(0, n, pfx) == 0) { t.erase(0, n); return true; } return false; };
			strip("Res");
			if (strip("Inorg")) type = "Inorganic"; else if (strip("Org")) type = "Organic"; else if (strip("Atmo")) type = "Atmospheric";
			if (strip("Uncommon")) rarity = "Uncommon"; else if (strip("Common")) rarity = "Common"; else if (strip("Rare")) rarity = "Rare";
			else if (strip("Exotic")) rarity = "Exotic"; else if (strip("Unique")) rarity = "Unique";
			std::string out;
			for (size_t i = 0; i < t.size(); ++i) {
				if (i && std::isupper(static_cast<unsigned char>(t[i])) && !std::isupper(static_cast<unsigned char>(t[i - 1])) && t[i - 1] != ' ') out += ' ';
				out += (t[i] == '_') ? ' ' : t[i];
			}
			name = out.empty() ? edid : out;
		}

		// ======================= resource map =======================
		// Two grids, kept in memory only (never saved): they are rebuilt after a game load, a planet change, a loading screen / fast travel (the game re-centres its
		// coordinates then) and a hot reload.
		//   coarse - 32 m cells: a 5 km disc around the player, or - while the Surface Map is open - a disc around the centre of its terrain square that reaches the
		//            square's corners. Every cell is probed, so the whole map is there within seconds.
		//   fine   -  8 m cells around the player (1 km) or around what the Surface Map looks at (up to 2.6 km); where it has scanned, it replaces the coarse cells on screen.
		// The game loads its resource data gradually, so cells that answered "nothing" early are asked again while a layer is settling (see Layer).
		// Each cell stores the set of resources found at its centre as a bitmask over a per-planet registry.
		// Cells nearest the scan centre are probed first, inside a small per-frame time budget.
		constexpr std::uint64_t kUnscanned = ~0ull;

		struct Chunk
		{
			std::uint64_t m[4096];
			int           nres = 0;   // cells in this chunk that hold at least one resource (lets drawing skip empty chunks)
			Chunk() { std::fill(std::begin(m), std::end(m), kUnscanned); }
		};

		struct Layer
		{
			float cell = 8.f, radius = 600.f;   // cell size and scan radius, metres
			int   resetCells = 4;               // restart the pass when the scan centre has moved this many cells
			int   refreshCells = 0;             // cells around the centre that are asked again every pass and REPLACED by the live answer
			std::unordered_map<std::int64_t, std::unique_ptr<Chunk>> chunks;   // 64 x 64 cells each
			std::vector<std::pair<int, int>> offsets;   // cell offsets of the scan disc, nearest first
			float  offRadius = 0;
			size_t idx = 0;                     // progress through `offsets`
			int    cx = INT32_MIN, cy = INT32_MIN;   // scan centre (cell coordinates) of the current pass
			bool   passDone = false, passLogged = false;
			long long count = 0;                // cells scanned
			DWORD  lastPassDone = 0;
			// The game loads its resource data gradually after a load, so a cell that answered "nothing" early may have something later. While settling,
			// cells that came back empty are asked again, in separate passes 8 s apart, until two passes in a row find nothing new.
			bool   settling = true, rescanning = false;
			int    quiet = 0;                   // consecutive rescan passes that found nothing new
			long long changed = 0;              // empty cells that turned out to hold a resource during the current rescan pass
			DWORD  nextRescan = 0, settleEnd = 0;

			static std::int64_t CK(int a, int b) { return (static_cast<std::int64_t>(a) << 32) | static_cast<std::uint32_t>(b); }
			static int Slot(int ix, int iy) { return (ix & 63) + ((iy & 63) << 6); }
			mutable std::int64_t lastKey = INT64_MIN;   // one-entry cache: consecutive lookups usually hit the same chunk (all callers hold g_mapLock)
			mutable Chunk*       lastPtr = nullptr;
			std::uint64_t Get(int ix, int iy) const
			{
				const std::int64_t key = CK(ix >> 6, iy >> 6);
				Chunk* p;
				if (key == lastKey) p = lastPtr;
				else { auto it = chunks.find(key); p = it == chunks.end() ? nullptr : it->second.get(); lastKey = key; lastPtr = p; }
				return p ? p->m[Slot(ix, iy)] : kUnscanned;
			}
			void Set(int ix, int iy, std::uint64_t v)
			{
				const std::int64_t key = CK(ix >> 6, iy >> 6);
				auto& p = chunks[key];
				if (!p) { p = std::make_unique<Chunk>(); if (key == lastKey) lastPtr = p.get(); }
				auto& c = p->m[Slot(ix, iy)];
				if (c == kUnscanned) ++count; else if (c) --p->nres;
				if (v) ++p->nres;
				c = v;
			}
			void Clear() { lastKey = INT64_MIN; lastPtr = nullptr; lastPassDone = 0; chunks.clear(); offsets.clear(); offRadius = 0; idx = 0; cx = cy = INT32_MIN; passDone = passLogged = false; count = 0; settling = true; rescanning = false; quiet = 0; changed = 0; nextRescan = settleEnd = 0; }
		};

		struct Ctx { bool valid = false; std::uintptr_t mgr = 0, player = 0; int planetId = 0; };
		Ctx g_ctx;

		struct RegEntry { std::uint32_t formId = 0; std::string edid, name, rarity, type; int rank = 0; unsigned color = 0; };

		std::mutex                                  g_mapLock;
		int                                         g_mapPlanet = 0;
			std::atomic<int>                           g_mapGen{ 0 };             // bumped whenever the map is cleared (see MapGeneration)
			std::atomic<bool>                          g_worldGone{ false };      // the game left the planet (a loading screen, fast travel) since the map was last cleared
		std::vector<RegEntry>                       g_reg;
		std::unordered_map<std::uint32_t, int>      g_regByForm;
		std::unordered_map<std::uintptr_t, int>     g_regByPtr;
		Layer                                       g_fine, g_coarse;
		bool                                        g_layersInit = false;
		std::atomic<long long>                       g_mapRev{ 0 };   // bumped whenever any cell changes (invalidates the legend and the drawn squares)
		int                                         g_filter = -1;             // -1 = all, else registry index
		volatile bool                               g_interestOn = false;      // Surface Map open: refine the detailed scan where the map looks
			volatile bool                               g_coarseOnly = false;      // Surface Map zoomed far out: draw only the coarse cells and skip the fine scan
		volatile float                              g_icx = 0, g_icy = 0, g_ihalf = 0;

		const unsigned kPalette[] = {
			0xFF4DA6FF, 0xFFFF7043, 0xFF66D17A, 0xFFFFD54F, 0xFFBA68C8, 0xFF4DD0E1, 0xFFF06292, 0xFFAED581,
			0xFFFFB74D, 0xFF9575CD, 0xFF4DB6AC, 0xFFE57373, 0xFF81C784, 0xFFFFF176, 0xFF64B5F6, 0xFFA1887F };  // ABGR for ImGui

		int RarityRank(const std::string& r)
		{
			if (r.rfind("Unique", 0) == 0) return 5;
			if (r.rfind("Exotic", 0) == 0) return 4;
			if (r.rfind("Rare", 0) == 0) return 3;
			if (r.rfind("Uncommon", 0) == 0) return 2;
			if (r.rfind("Common", 0) == 0) return 1;
			return 0;
		}

		void InitLayers()
		{
			if (g_layersInit) return;
			g_layersInit = true;
			g_fine.cell = 8.f;    g_fine.radius = 1000.f;    g_fine.resetCells = 4;
			g_fine.refreshCells = 20;   // 160 m: the beacon radius plus a margin. The game's current answer always wins here
			g_coarse.cell = 32.f; g_coarse.radius = 5000.f; g_coarse.resetCells = 12;
				g_coarse.refreshCells = 0;   // the coarse scan is centred on the terrain, not on the player; the fine layer refreshes the ground around the player
		}

		void FillEntry(RegEntry& e, size_t index)
		{
			ParseEdid(e.edid, e.type, e.rarity, e.name);
			e.rank = RarityRank(e.rarity);
			e.color = kPalette[index % (sizeof(kPalette) / sizeof(kPalette[0]))];
		}

			// A new planet (or the first one after a load or reload) starts from an empty map: nothing is read from or written to disk.
		void LoadGrid(int planet)   // caller holds g_mapLock
		{
			InitLayers();
			g_mapPlanet = planet;
			++g_mapGen;
			g_reg.clear(); g_regByForm.clear(); g_regByPtr.clear(); g_fine.Clear(); g_coarse.Clear(); g_filter = -1;
			Log("map: new planet %d, scanning from scratch", planet);
		}

		int RegIndexFor(std::uintptr_t ptr)   // caller holds g_mapLock
		{
			auto it = g_regByPtr.find(ptr);
			if (it != g_regByPtr.end()) return it->second;
			std::uint32_t fid = 0;
			std::uintptr_t edidPtr = 0;
			Rd(ptr + off::kFormId, fid);
			Rd(ptr + off::kResourceEditorIdStr, edidPtr);
			auto f = g_regByForm.find(fid);
			int idx;
			if (f != g_regByForm.end()) idx = f->second;
			else {
				if (g_reg.size() >= 62) return -1;
				RegEntry e;
				e.formId = fid;
				e.edid = PoolString(edidPtr);
				FillEntry(e, g_reg.size());
				idx = static_cast<int>(g_reg.size());
				g_regByForm[fid] = idx;
				g_reg.push_back(e);
			}
			g_regByPtr[ptr] = idx;
			return idx;
		}

		void BuildOffsets(Layer& L)
		{
			L.offsets.clear();
			const int n = static_cast<int>(std::ceil(L.radius / L.cell));
			const float r2 = (L.radius / L.cell) * (L.radius / L.cell);
			for (int dy = -n; dy <= n; ++dy)
				for (int dx = -n; dx <= n; ++dx)
					if (static_cast<float>(dx * dx + dy * dy) <= r2) L.offsets.push_back({ dx, dy });
			std::sort(L.offsets.begin(), L.offsets.end(), [](auto& a, auto& b) { return a.first * a.first + a.second * a.second < b.first * b.first + b.second * b.second; });
			L.offRadius = L.radius;
		}


		// Probe one cell; returns false on engine fault. Normally merges into the stored mask (data may stream in later); replace = trust the live answer.
		bool ProbeCell(Layer& L, int ix, int iy, float pz, bool replace)
		{
			std::uintptr_t buf[64];
			const int n = QueryPointRaw(g_ctx.mgr, (ix + 0.5f) * L.cell, (iy + 0.5f) * L.cell, pz, buf, 64);
			if (n < 0) return false;
			std::uint64_t mask = 0;
			for (int i = 0; i < n; ++i) { const int r = RegIndexFor(buf[i]); if (r >= 0) mask |= (1ull << r); }
			const std::uint64_t cur = L.Get(ix, iy);
			const std::uint64_t nv = (cur == kUnscanned || replace) ? mask : (cur | mask);
			if (nv != cur) ++g_mapRev;
			if (L.rescanning && cur == 0 && nv != 0) ++L.changed;
			L.Set(ix, iy, nv);
			return true;
		}

		inline double QpcMs()
		{
			static LARGE_INTEGER fq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
			LARGE_INTEGER t; QueryPerformanceCounter(&t);
			return 1000.0 * static_cast<double>(t.QuadPart) / static_cast<double>(fq.QuadPart);
		}

		// Scans the cells around the layer's centre that have not been scanned yet, nearest first. Cells close to the centre are asked again
		// on every pass and replaced by the game's current answer (terrain data streams in around the player); further out a cell is probed
		// once and then kept. Returns true while work remains (time budget used up, or an engine fault).
		bool ScanLayer(Layer& L, const char* name, float px, float py, float pz, long long deadlineTicks)
		{
			if (L.offRadius != L.radius || L.offsets.empty()) BuildOffsets(L);
			const int pcx = static_cast<int>(std::floor(px / L.cell)), pcy = static_cast<int>(std::floor(py / L.cell));
			const DWORD tnow = GetTickCount();
			const bool moved = L.cx == INT32_MIN || std::max(std::abs(pcx - L.cx), std::abs(pcy - L.cy)) >= L.resetCells;
			const bool stale = L.idx >= L.offsets.size() && tnow - L.lastPassDone > 30000;   // finished a while ago: refresh the area near the centre again
			if (moved || stale) { L.cx = pcx; L.cy = pcy; L.idx = 0; L.passDone = false; }
			if (L.settling && !L.rescanning && L.passDone && L.idx >= L.offsets.size() && tnow >= L.nextRescan) { L.rescanning = true; L.passDone = false; L.idx = 0; L.changed = 0; }   // time for another look at the empty cells
			LARGE_INTEGER now;
			const int near2 = L.refreshCells * L.refreshCells;
			for (; L.idx < L.offsets.size(); ++L.idx) {
				const int ox = L.offsets[L.idx].first, oy = L.offsets[L.idx].second;
				const int ix = L.cx + ox, iy = L.cy + oy;
				if ((L.idx & 1023) == 0) { QueryPerformanceCounter(&now); if (now.QuadPart > deadlineTicks) return true; }
				const std::uint64_t cur = L.Get(ix, iy);
				if (cur != kUnscanned && !(L.rescanning && cur == 0) && ox * ox + oy * oy > near2) continue;   // already scanned and not close to the centre: keep it (empty ones are asked again while rescanning)
				if (!ProbeCell(L, ix, iy, pz, cur != kUnscanned)) { g_ctx.valid = false; return true; }
				QueryPerformanceCounter(&now);
				if (now.QuadPart > deadlineTicks) { ++L.idx; return true; }
			}
			if (!L.passDone) {
				L.passDone = true; L.lastPassDone = GetTickCount();
				if (L.rescanning) {
					L.rescanning = false;
					if (L.changed > 0) { L.quiet = 0; Log("map[%s]: %lld empty cells now hold resources (the game was still loading them)", name, L.changed); }
					else if (++L.quiet >= 2) { L.settling = false; L.settleEnd = GetTickCount(); }
				}
				if (L.settling) L.nextRescan = GetTickCount() + 8000;
				if (!L.passLogged) { L.passLogged = true; Log("map[%s]: first pass complete, %lld cells scanned around (%.0f, %.0f)", name, L.count, px, py); }
			}
			return false;
		}

		// Runs every frame on the game thread while a map is shown. Works in short slices and releases g_mapLock between them,
		// so the render thread (GetMapView) is never kept waiting for the whole per-frame budget.
		void MapFrame()
		{
			if (!g_ctx.valid) return;
			float px = 0, py = 0, pz = 0;
			Rd(g_ctx.player + off::kRefLocationX, px); Rd(g_ctx.player + off::kRefLocationX + 4, py); Rd(g_ctx.player + off::kRefLocationX + 8, pz);
			const double budgetMs = g_interestOn ? 3.0 : 1.8;   // per frame; a bit more while the Surface Map is open so it fills in sooner
			const double sliceMs = 0.5;
			const double t0 = QpcMs();
			for (;;) {
				const double used = QpcMs() - t0;
				if (used >= budgetMs) break;
				bool more, ok;
				{
					std::lock_guard lk(g_mapLock);
					InitLayers();
					// after a loading screen the game may have re-centred its coordinates on the new spot (even on the same planet), so what was scanned before no longer applies
					if (g_worldGone.exchange(false)) g_mapPlanet = 0;
					if (g_mapPlanet != g_ctx.planetId) LoadGrid(g_ctx.planetId);
					LARGE_INTEGER fq, now;
					QueryPerformanceFrequency(&fq);
					QueryPerformanceCounter(&now);
					const long long deadline = now.QuadPart + static_cast<long long>(fq.QuadPart * std::min(sliceMs, budgetMs - used) / 1000.0);
					// The coarse scan covers the whole Surface Map terrain: a disc around the terrain square's centre that reaches its corners. (A disc around the
					// player is not enough when the player stands near an edge of that square.) Only while the Surface Map is open (the bounds are not reliable before): otherwise a 5 km disc around the player.
					static bool s_wasOpen = false;   // opening the Surface Map: look at the empty cells again if the last look was a while ago
					if (g_interestOn && !s_wasOpen) for (Layer* l : { &g_coarse, &g_fine }) if (!l->settling && GetTickCount() - l->settleEnd > 60000) { l->settling = true; l->quiet = 0; l->nextRescan = 0; }
					s_wasOpen = g_interestOn;
					float ccx = px, ccy = py, cr = 5000.f, bnd[4];
					if (g_interestOn && GetSurfaceMapBounds(bnd)) { ccx = 0.5f * (bnd[0] + bnd[2]); ccy = 0.5f * (bnd[1] + bnd[3]); cr = 0.5f * std::hypot(bnd[2] - bnd[0], bnd[3] - bnd[1]) + 150.f; }
					g_coarse.radius = cr;
					float fx = px, fy = py;
					float want = 1000.f;
					if (g_interestOn) {   // the Surface Map is open: refine the fine scan where it looks
						fx = g_icx; fy = g_icy;
						want = std::clamp(std::ceil(g_ihalf * 1.25f / 200.f) * 200.f, 1000.f, 2600.f);   // quantised so the offset table is rarely rebuilt
					}
					g_fine.radius = want;
						more = ScanLayer(g_coarse, "coarse", ccx, ccy, pz, deadline) || (!(g_interestOn && g_coarseOnly) && ScanLayer(g_fine, "fine", fx, fy, pz, deadline));   // coarse first: the whole map appears quickly; zoomed far out the fine scan is not needed
					ok = g_ctx.valid;
				}
				if (!more || !ok) break;
			}
		}

		// ---------- area sampling job ----------
		struct Pt { float x, y; };
		struct Job
		{
			bool active = false;
			float cx = 0, cy = 0, cz = 0, radius = 0;
			int planetId = 0;
			std::uintptr_t mgr = 0;
			std::vector<Pt> pts;
			size_t idx = 0;
			std::map<std::uintptr_t, int> hits;
		};
		Job   g_job;
		bool  g_haveResult = false;
		float g_lastCx = 0, g_lastCy = 0;
		DWORD g_lastDone = 0;

		void BuildPoints(Job& j)
		{
			j.pts.clear();
			j.pts.push_back({ 0, 0 });
			const float sp = g_spacing;
			constexpr float kTwoPi = 6.2831853f;
			for (float r = sp; r <= j.radius + 0.01f; r += sp) {
				const int n = std::max(6, static_cast<int>(std::lround(kTwoPi * r / sp)));
				const float off = (static_cast<int>(r / sp) & 1) ? 0.5f * kTwoPi / n : 0.f;
				for (int k = 0; k < n; ++k) {
					const float a = off + kTwoPi * k / n;
					j.pts.push_back({ r * std::cos(a), r * std::sin(a) });
				}
			}
		}

		void Publish(Snapshot&& s)
		{
			std::lock_guard g(g_lock);
			g_latest = std::move(s);
		}

		void Finish(Job& j)
		{
			Snapshot s;
			s.valid = true;
			s.radius = j.radius;
			struct Row { std::uintptr_t r; int c; };
			std::vector<Row> rows;
			for (auto& kv : j.hits) rows.push_back({ kv.first, kv.second });
			std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.c > b.c; });
			std::string key;
			for (auto& row : rows) {
				std::uintptr_t edidPtr = 0;
				Rd(row.r + off::kResourceEditorIdStr, edidPtr);
				const std::string edid = PoolString(edidPtr);
				ResourceLine l;
				std::string type, rarity;
				ParseEdid(edid, type, rarity, l.name);
				l.rarity = rarity.empty() ? type : (type.empty() ? rarity : rarity + " " + type);
				l.richness = static_cast<float>(row.c) / static_cast<float>(std::max<size_t>(1, j.pts.size()));
				s.lines.push_back(l);
				key += edid + ";";
			}
			if (key != g_lastLogged) {
				g_lastLogged = key;
				Log("area r=%.0fm around (%.0f, %.0f) planet %d: %d resources, %zu samples", j.radius, j.cx, j.cy, j.planetId, (int)rows.size(), j.pts.size());
				for (size_t i = 0; i < rows.size(); ++i) {
					std::uint32_t fid = 0; Rd(rows[i].r + off::kFormId, fid);
					Log("   %08X %-28s %5.1f%%", fid, s.lines[i].name.c_str(), s.lines[i].richness * 100.f);
				}
			}
			g_haveResult = true;
			g_lastCx = j.cx; g_lastCy = j.cy;
			g_lastDone = GetTickCount();
			Publish(std::move(s));
		}

		void Fail(const char* why)
		{
			Snapshot s;
			s.status = why ? why : "Unavailable";
			if (s.status != g_lastStatus) {
				g_lastStatus = s.status;
				Log("status '%s': planetOfPlayer=%d currentPlanet=%d", s.status.c_str(), g_dbgPlanet, g_dbgCur);
			}
			g_haveResult = false;
			g_job.active = false;
			{ std::lock_guard lk(g_mapLock); g_ctx.valid = false; }
			Publish(std::move(s));
		}

		// One scheduling step; call every frame on the game's main thread.
		// What the overlay currently shows decides what work is done: nothing shown = nothing scanned.
		std::atomic<bool> g_wantArea{ true };    // outpost panel visible
		std::atomic<bool> g_wantMap{ false };    // mini map or Surface Map overlay visible

		DWORD g_stepTick = 0;   // last time the main-thread task ran

		void Step()
		{
			{   // note when the game leaves the planet surface (loading screen, fast travel), even while nothing is shown: the same check the scan makes, every 250 ms
				static DWORD s_lastWorldCheck = 0;
				const DWORD t = GetTickCount();
				std::uintptr_t G = 0;
				if (t - s_lastWorldCheck >= 250 && g_playerGlobal && Rd(g_globalG, G) && G) {
					s_lastWorldCheck = t;
					const std::uintptr_t pl = GetPlayer();
					int pid = 0; std::uintptr_t mgr = 0; const char* why = nullptr;
					if (pl && Prepare(pl, G, &pid, &mgr, &why) != 0 && std::strcmp(why, "Engine call faulted") != 0) g_worldGone.store(true, std::memory_order_relaxed);
				}
			}
			if (!g_wantArea.load(std::memory_order_relaxed) && !g_wantMap.load(std::memory_order_relaxed)) return;   // nothing is shown: do no work
			if (g_wantMap.load(std::memory_order_relaxed)) MapFrame();
			const DWORD now = GetTickCount();
			if (!g_job.active) {
				if (now - g_lastTick < 250) return;
				g_lastTick = now;
				if (!g_resourcesOk) { Fail("Unsupported game version - see OutpostResourceMap.log"); return; }
				std::uintptr_t player = GetPlayer(), G = 0;
				if (!player) { Fail("Looking for player..."); return; }
				if (!Rd(g_globalG, G) || !G) { Fail("Waiting for world"); return; }
				float pos[3]{};
				for (int i = 0; i < 3; ++i) Rd(player + off::kRefLocationX + 4 * i, pos[i]);
				int planetId = 0;
				std::uintptr_t mgr = 0;
				const char* why = nullptr;
				if (Prepare(player, G, &planetId, &mgr, &why) != 0) { Fail(why); return; }
				g_lastStatus.clear();
				{ std::lock_guard lk(g_mapLock); g_ctx = { true, mgr, player, planetId }; }
				if (!g_wantArea.load(std::memory_order_relaxed)) return;   // only the maps need the context; no outpost-panel job
				const float moved = std::hypot(pos[0] - g_lastCx, pos[1] - g_lastCy);
				const bool radiusChanged = g_haveResult && std::fabs(g_radius - g_latest.radius) > 0.5f;
				if (g_haveResult && !radiusChanged && moved < 10.0f && now - g_lastDone < 20000) return;   // resources do not move: rescan only after walking 10 m (or every 20 s)
				Job& j = g_job;
				j.active = true;
				j.cx = pos[0]; j.cy = pos[1]; j.cz = pos[2];
				j.radius = g_radius;
				j.planetId = planetId;
				j.mgr = mgr;
				j.idx = 0;
				j.hits.clear();
				BuildPoints(j);
			}
			if (!g_wantArea.load(std::memory_order_relaxed)) { g_job.active = false; return; }
			Job& j = g_job;
			std::uintptr_t buf[64];
			const double tA = QpcMs(), tEnd = tA + 0.35;   // spend at most ~0.35 ms of a frame on the scan
			for (int k = 0; j.idx < j.pts.size(); ++k, ++j.idx) {
				if ((k & 7) == 7 && QpcMs() > tEnd) break;
				const Pt& p = j.pts[j.idx];
				const int n = QueryPointRaw(j.mgr, j.cx + p.x, j.cy + p.y, j.cz, buf, 64);
				if (n < 0) { Fail("Engine call faulted"); return; }
				for (int i = 0; i < n; ++i) if (buf[i]) ++j.hits[buf[i]];
			}
			if (j.idx >= j.pts.size()) {
				j.active = false;
				Finish(j);
			}
		}

		// ---- SFSE task interface (runs on the game's main thread every frame)
		struct ITask { virtual void Run() = 0; virtual void Destroy() = 0; };
		struct TickTask : ITask
		{
			void Run() override { g_stepTick = GetTickCount(); Step(); }
			void Destroy() override {}
		};
		TickTask g_task;

		struct SFSEInterface
		{
			std::uint32_t sfseVersion, runtimeVersion, interfaceVersion;
			void* (*QueryInterface)(std::uint32_t);
		};
		struct SFSETaskInterface
		{
			std::uint32_t interfaceVersion;
			void (*AddTask)(void*);
			void (*AddPermanentTask)(void*);
		};
	}

	void InitWithSFSE(const void* sfse, bool registerTask)
	{
		g_base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
		if (sfse) {
			auto* i = static_cast<const SFSEInterface*>(sfse);
			Log("SFSE %08X, runtime %08X", i->sfseVersion, i->runtimeVersion);
			addr::Init(i->runtimeVersion);
		} else {
			Log("no SFSE interface: cannot determine the game version");
		}
		addr::LogSelfTest();

		g_query = reinterpret_cast<QueryAtFn>(addr::Resolve(addr::QueryAt));
		g_getPlanet = reinterpret_cast<GetPlanetFn>(addr::Resolve(addr::GetPlanet));
		g_free = reinterpret_cast<FreeFn>(addr::Resolve(addr::Free));
		g_globalG = addr::Resolve(addr::GlobalG);

		// the player class is found by its RTTI name (survives updates); the library entry is only a cross-check / fallback
		{
			const DWORD t0 = GetTickCount();
			const std::uintptr_t byRtti = addr::FindVtableByRtti(".?AVPlayerCharacter@@");
			const std::uintptr_t byId = addr::Resolve(addr::PlayerVtable);
			g_playerVtbl = byRtti ? byRtti : byId;
			Log("self-test: PlayerCharacter vtable by RTTI %s (base+0x%llX), by id %s%s; %lu ms", byRtti ? "found" : "NOT found", (unsigned long long)(byRtti ? byRtti - g_base : 0),
				byId ? "found" : "missing", (byRtti && byId && byRtti != byId) ? " - DISAGREES, using RTTI" : "", GetTickCount() - t0);
		}
		g_resourcesOk = g_query && g_getPlanet && g_free && g_globalG && g_playerVtbl;
		if (!g_resourcesOk) Log("resources: required game functions are not available for this game version; outpost panel and maps are disabled");

		if (!registerTask) {
			g_haveTask = true;   // the caller (hot-reload stub) runs ResourcesTick every frame
			Log("resources: driven by an external tick");
		} else if (sfse) {
			auto* i = static_cast<const SFSEInterface*>(sfse);
			auto* t = static_cast<SFSETaskInterface*>(i->QueryInterface ? i->QueryInterface(4) : nullptr);
			if (t && t->AddPermanentTask) {
				t->AddPermanentTask(&g_task);
				g_haveTask = true;
				Log("resources: running on main-thread task");
			}
		}
		if (!g_haveTask) Log("resources: no task interface, falling back to render thread");
	}

	void ResourcesTick() { g_task.Run(); }

	void ResourcesStop()   // before a hot reload: free the map right away instead of waiting for the old module to unload
	{
		std::lock_guard lk(g_mapLock);
		g_fine.Clear(); g_coarse.Clear();
		g_reg.clear(); g_regByForm.clear(); g_regByPtr.clear();
		g_mapPlanet = 0;
	}

	void SetViewsActive(bool wantArea, bool wantMap)
	{
		g_wantArea.store(wantArea, std::memory_order_relaxed);
		g_wantMap.store(wantMap, std::memory_order_relaxed);
	}
	int MapGeneration() { return g_mapGen.load(std::memory_order_relaxed); }

	bool WorldActive() { return g_stepTick != 0 && GetTickCount() - g_stepTick < 1500; }

	bool GetPlayerPos(float* out3)
	{
		const std::uintptr_t p = GetPlayer();
		if (!p) return false;
		for (int i = 0; i < 3; ++i) if (!Rd(p + off::kRefLocationX + 4 * i, out3[i])) return false;
		return true;
	}

	float GetRadius() { return g_radius; }

		void MapSetCoarseOnly(bool on) { g_coarseOnly = on; }

	void MapSetInterest(bool on, float cx, float cy, float half)
	{
		g_interestOn = on && half <= 5200.f;
		g_icx = cx; g_icy = cy; g_ihalf = half;
	}

	void GetAreaSummary(float cx, float cy, float radius, std::vector<AreaEntry>& out, float& known)
	{
		static float lcx = 1e30f, lcy = 0, lr = 0, lknown = 0;
		static DWORD lt = 0;
		static std::vector<AreaEntry> lout;
		const DWORD tnow = GetTickCount();
		if (tnow - lt < 250 && std::fabs(cx - lcx) < 0.5f && std::fabs(cy - lcy) < 0.5f && std::fabs(radius - lr) < 0.5f) { out = lout; known = lknown; return; }
		out.clear();
		known = 0.f;
		std::lock_guard lk(g_mapLock);
		if (!g_mapPlanet || g_reg.empty()) return;
		std::vector<int> hits(g_reg.size(), 0);
		int total = 0, scanned = 0;
		const float step = 8.f;
		for (float dy = -radius; dy <= radius; dy += step)
			for (float dx = -radius; dx <= radius; dx += step) {
				if (dx * dx + dy * dy > radius * radius) continue;
				++total;
				const float wx = cx + dx, wy = cy + dy;
				std::uint64_t m = g_fine.Get(static_cast<int>(std::floor(wx / g_fine.cell)), static_cast<int>(std::floor(wy / g_fine.cell)));
					if (m == kUnscanned) m = g_coarse.Get(static_cast<int>(std::floor(wx / g_coarse.cell)), static_cast<int>(std::floor(wy / g_coarse.cell)));
				if (m == kUnscanned) continue;
				++scanned;
				for (size_t b = 0; b < g_reg.size(); ++b) if (m >> b & 1) ++hits[b];
			}
		known = total ? static_cast<float>(scanned) / static_cast<float>(total) : 0.f;
		for (size_t b = 0; b < g_reg.size(); ++b) {
			if (!hits[b]) continue;
			AreaEntry e;
			e.name = g_reg[b].name;
			e.rarity = g_reg[b].rarity.empty() ? g_reg[b].type : g_reg[b].rarity + " " + g_reg[b].type;
			e.color = g_reg[b].color; e.rank = g_reg[b].rank;
			e.coverage = scanned ? static_cast<float>(hits[b]) / static_cast<float>(scanned) : 0.f;
			out.push_back(e);
		}
		std::sort(out.begin(), out.end(), [](const AreaEntry& a, const AreaEntry& b) { return a.rank != b.rank ? a.rank > b.rank : a.coverage > b.coverage; });
		lcx = cx; lcy = cy; lr = radius; lknown = known; lt = tnow; lout = out;
	}

	void MapCycleFilter()
	{
		std::lock_guard lk(g_mapLock);
		const int n = static_cast<int>(g_reg.size());
		g_filter = (g_filter + 2 > n) ? -1 : g_filter + 1;
	}

	long long MapRevision() { return g_mapRev.load(std::memory_order_relaxed); }

	void GetMapView(MapView& out, float half, float panX, float panY, float mapPx, const float* clip, bool wantCells, bool coarseOnly)
	{
		out = MapView{};
		std::lock_guard lk(g_mapLock);
		if (!g_ctx.valid || !g_mapPlanet) return;
		float px = 0, py = 0, yaw = 0;
		Rd(g_ctx.player + off::kRefLocationX, px); Rd(g_ctx.player + off::kRefLocationX + 4, py);
		Rd(g_ctx.player + off::kRefAngleZ, yaw);   // rotation z sits just before the position (x,y,z at +0x8C): radians, 0 = north, clockwise
		if (!std::isfinite(yaw) || std::fabs(yaw) > 7.f) yaw = 0.f;
		out.valid = true;
		out.heading = yaw;
		out.filter = g_filter;
		out.scanning = g_coarse.idx < g_coarse.offsets.size() || g_fine.idx < g_fine.offsets.size();
		if (g_filter >= 0 && g_filter < static_cast<int>(g_reg.size())) out.filterName = g_reg[g_filter].name;
		const float mx = px + panX, my = py + panY;       // map centre in world metres
		const float ppm = mapPx / (2.f * half);

		auto colorFor = [&](std::uint64_t m) -> unsigned {
			if (!m) return 1;   // scanned, nothing here
			if (g_filter >= 0) return (m >> g_filter & 1) ? g_reg[g_filter].color : 1;
			int best = -1, bestRank = -1;
			for (size_t r = 0; r < g_reg.size(); ++r) if ((m >> r & 1) && g_reg[r].rank > bestRank) { best = static_cast<int>(r); bestRank = g_reg[r].rank; }
			return best >= 0 ? g_reg[best].color : 1;
		};

		// Hybrid detail: coarse cells wherever they exist, fine cells replace them where the fine layer has scanned. Zoomed far out only
		// every n-th cell is drawn (n times larger), so the number of squares stays bounded.
		std::uint64_t cachedMask = 0; unsigned cachedCol = 1;   // colorFor() for the last mask seen: neighbouring cells usually share it
		bool     haveCached = false;
		auto colorCached = [&](std::uint64_t m) -> unsigned {
			if (haveCached && m == cachedMask) return cachedCol;
			cachedMask = m; cachedCol = colorFor(m); haveCached = true;
			return cachedCol;
		};
		if (wantCells) out.cells.reserve(30000);
		auto emit = [&](const Layer& L, const Layer* hiddenBy) {
			const float cpx = L.cell * ppm;
			const int stride = std::max(1, static_cast<int>(std::ceil(2.2f / cpx)));
			const float span = L.cell * 64.f;
			for (auto& kv : L.chunks) {
				if (!kv.second->nres) continue;   // only empty cells in this chunk: nothing to draw
				const int ccx = static_cast<int>(kv.first >> 32), ccy = static_cast<int>(kv.first & 0xFFFFFFFF);
				const float x0 = ccx * span, y0 = ccy * span;
				if (x0 > mx + half || x0 + span < mx - half || y0 > my + half || y0 + span < my - half) continue;
				for (int i = 0; i < 4096; ++i) {
					const std::uint64_t m = kv.second->m[i];
					if (m == kUnscanned || !m) continue;   // not scanned yet, or nothing here
					const int ix = ccx * 64 + (i & 63), iy = ccy * 64 + (i >> 6);
					if (stride > 1 && ((ix % stride + stride) % stride || (iy % stride + stride) % stride)) continue;
					const float wx = ix * L.cell, wy = iy * L.cell;
					if (wx > mx + half || wx + L.cell < mx - half || wy > my + half || wy + L.cell < my - half) continue;
					if (clip && (wx + L.cell * 0.5f < clip[0] || wx + L.cell * 0.5f > clip[2] || wy + L.cell * 0.5f < clip[1] || wy + L.cell * 0.5f > clip[3])) continue;
					const unsigned col = colorCached(m);
					if (col == 1) continue;   // filtered out
					if (hiddenBy && hiddenBy->Get(static_cast<int>(std::floor((wx + L.cell * 0.5f) / hiddenBy->cell)), static_cast<int>(std::floor((wy + L.cell * 0.5f) / hiddenBy->cell))) != kUnscanned) continue;   // the fine layer covers this spot
					out.cells.push_back({ wx - mx, wy - my, L.cell * stride, col });
				}
			}
		};
		if (wantCells) {
			emit(g_coarse, coarseOnly ? nullptr : &g_fine);
			if (!coarseOnly) emit(g_fine, nullptr);
		}

		// legend: nearest known cell for each resource; recomputed at most every 2 s, and only if a cell changed or the player moved
		static DWORD lastLegend = 0;
		static long long lastCount = -1;
		static float lastLx = 1e30f, lastLy = 1e30f;
		static std::vector<MapLegendEntry> cachedLegend;
		const DWORD now = GetTickCount();
		const long long cnt = g_mapRev;   // changes whenever any cell changes, including a resource being removed
		const bool legendMoved = (px - lastLx) * (px - lastLx) + (py - lastLy) * (py - lastLy) > 25.f;
		if (cachedLegend.size() != g_reg.size() || (now - lastLegend > 2000 && (cnt != lastCount || legendMoved))) {
			lastLegend = now; lastCount = cnt; lastLx = px; lastLy = py;
			cachedLegend.assign(g_reg.size(), MapLegendEntry{});
			float nd2[64], ndx[64], ndy[64];
			for (size_t r = 0; r < g_reg.size(); ++r) {
				cachedLegend[r].name = g_reg[r].name; cachedLegend[r].rarity = g_reg[r].rarity.empty() ? g_reg[r].type : g_reg[r].rarity + " " + g_reg[r].type;
				cachedLegend[r].color = g_reg[r].color; cachedLegend[r].rank = g_reg[r].rank; cachedLegend[r].nearest = -1.f;
				nd2[r] = 3.0e38f; ndx[r] = ndy[r] = 0.f;
			}
			for (const Layer* L : { &g_fine, &g_coarse }) {   // fine and coarse cells may overlap; the nearest of either counts
				for (auto& kv : L->chunks) {
					if (!kv.second->nres) continue;
					const int ccx = static_cast<int>(kv.first >> 32), ccy = static_cast<int>(kv.first & 0xFFFFFFFF);
					for (int i = 0; i < 4096; ++i) {
						std::uint64_t m = kv.second->m[i];
						if (m == kUnscanned || !m) continue;
						const float dx = (ccx * 64 + (i & 63) + 0.5f) * L->cell - px, dy = (ccy * 64 + (i >> 6) + 0.5f) * L->cell - py;
						const float d2 = dx * dx + dy * dy;
						while (m) {
							const int r = static_cast<int>(std::countr_zero(m));
							m &= m - 1;
							if (r >= static_cast<int>(g_reg.size())) break;
							if (d2 < nd2[r]) { nd2[r] = d2; ndx[r] = dx; ndy[r] = dy; }
						}
					}
				}
			}
			for (size_t r = 0; r < g_reg.size(); ++r) if (nd2[r] < 3.0e38f) { cachedLegend[r].nearest = std::sqrt(nd2[r]); cachedLegend[r].bearing = std::atan2(ndx[r], ndy[r]) * 57.29578f; }
		}
		out.legend = cachedLegend;
	}

	void Update(Snapshot& out)
	{
		if (!g_haveTask) Step();
		std::lock_guard g(g_lock);
		out = g_latest;
		if (!out.valid && out.status.empty()) out.status = "Starting...";
	}
}
