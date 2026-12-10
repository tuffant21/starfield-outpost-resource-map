// Data source: calls the same engine routine the game's own "ResourceVeinHasKeyword" Papyrus native uses to answer
// "which resources exist at this coordinate". No address is hard-coded: the functions and globals come from the Address Library (addr.h),
// the player class from its RTTI name. Structure offsets are named in offsets.h and validated at run time (see Prepare / ScanForPlayer).
//   queryAt(mgr, const float* pos, Vec* out)  -> appends BGSResource* for that spot; free(unused, p) frees the returned buffer
//   getPlanet(ref, int* planetId, int* other)
#include "resources.h"
#include "log.h"
#include "addr.h"
#include "offsets.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstring>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <shlobj.h>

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

		bool Readable(std::uintptr_t a, std::size_t n, std::uintptr_t& regionEnd, std::uintptr_t& regionBegin)
		{
			if (a >= regionBegin && a + n <= regionEnd) return true;
			MEMORY_BASIC_INFORMATION mbi{};
			if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi))) return false;
			if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY))) return false;
			regionBegin = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
			regionEnd = regionBegin + mbi.RegionSize;
			return a + n <= regionEnd;
		}

		void ScanForPlayer()
		{
			const std::uintptr_t vptr = g_playerVtbl;
			if (!vptr) return;
			auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_base);
			auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(g_base + dos->e_lfanew);
			auto* sec = IMAGE_FIRST_SECTION(nt);
			std::uintptr_t rb = 0, re = 0;
			for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
				if (std::memcmp(sec[i].Name, ".data", 5) != 0) continue;
				const std::uintptr_t lo = g_base + sec[i].VirtualAddress;
				const std::uintptr_t hi = lo + sec[i].Misc.VirtualSize;
				for (std::uintptr_t a = lo; a + 8 <= hi; a += 8) {
					std::uintptr_t q = 0;
					if (!Readable(a, 8, re, rb)) { a = (re > a ? re : a + 0x1000) - 8; rb = re = 0; continue; }
					q = *reinterpret_cast<std::uintptr_t*>(a);
					if (q == vptr) {   // object embedded in .data
						std::uint32_t fid = 0;
						if (Rd(a + off::kFormId, fid) && fid == 0x14) { g_playerGlobal = a; g_playerStatic = true; return; }
						continue;
					}
					if (q < 0x10000 || q > 0x00007FFFFFFFFFFFull || (q & 7)) continue;
					std::uintptr_t rb2 = 0, re2 = 0;
					if (!Readable(q, 0x30, re2, rb2)) continue;
					if (*reinterpret_cast<std::uintptr_t*>(q) != vptr) continue;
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

		// ======================= persistent resource map =======================
		// Two grids per planet: a fine one (8 m) near the player and a coarse one (32 m) out to several km.
		// Each cell stores the set of resources found at its centre as a bitmask over a per-planet registry.
		// Cells nearest the player are probed first, inside a small per-frame time budget.
		constexpr std::uint64_t kUnscanned = ~0ull;

		struct Chunk
		{
			std::uint64_t m[4096];
			Chunk() { std::fill(std::begin(m), std::end(m), kUnscanned); }
		};

		struct Layer
		{
			float cell = 8.f, radius = 600.f;
			int   resetCells = 4;
			std::unordered_map<std::int64_t, std::unique_ptr<Chunk>> chunks;
			std::vector<std::pair<int, int>> offsets;
			float  offRadius = 0;
			size_t idx = 0;
			int    cx = INT32_MIN, cy = INT32_MIN;
			bool   bandsLogged = false, dirty = false;
			long long count = 0;
			std::unordered_set<std::int64_t> dataBlocks;   // 8x8-cell blocks in which at least one resource has been seen
			DWORD  lastPassDone = 0;
			static std::int64_t BK(int ix, int iy) { return CK(ix >> 3, iy >> 3); }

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
				if (c == kUnscanned) ++count;
				c = v;
				dirty = true;
			}
			void Clear() { lastKey = INT64_MIN; lastPtr = nullptr; dataBlocks.clear(); lastPassDone = 0; chunks.clear(); offsets.clear(); offRadius = 0; idx = 0; cx = cy = INT32_MIN; bandsLogged = false; dirty = false; count = 0; }
		};

		struct Ctx { bool valid = false; std::uintptr_t mgr = 0, player = 0; int planetId = 0; };
		Ctx g_ctx;

		struct RegEntry { std::uint32_t formId = 0; std::string edid, name, rarity, type; int rank = 0; unsigned color = 0; };

		std::mutex                                  g_mapLock;
		int                                         g_mapPlanet = 0;
		std::vector<RegEntry>                       g_reg;
		std::unordered_map<std::uint32_t, int>      g_regByForm;
		std::unordered_map<std::uintptr_t, int>     g_regByPtr;
		Layer                                       g_fine, g_coarse;
		bool                                        g_layersInit = false;
		DWORD                                       g_lastSave = 0;
		long long                                   g_queries = 0;
		double                                      g_queryMs = 0;
		int                                         g_filter = -1;             // -1 = all, else registry index
volatile bool                               g_interestOn = false;      // Surface Map open: refine the detailed scan where the map looks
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

		std::filesystem::path MapDir()
		{
			PWSTR docs = nullptr;
			std::filesystem::path p;
			if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) { p = docs; CoTaskMemFree(docs); }
			p /= L"My Games\\Starfield\\SFSE\\OutpostResourceMap";
			std::error_code ec;
			std::filesystem::create_directories(p, ec);
			return p;
		}

		void InitLayers()
		{
			if (g_layersInit) return;
			g_layersInit = true;
			g_fine.cell = 8.f;    g_fine.radius = 600.f;    g_fine.resetCells = 4;
			g_coarse.cell = 32.f; g_coarse.radius = 5000.f; g_coarse.resetCells = 12;
		}

		void FillEntry(RegEntry& e, size_t index)
		{
			ParseEdid(e.edid, e.type, e.rarity, e.name);
			e.rank = RarityRank(e.rarity);
			e.color = kPalette[index % (sizeof(kPalette) / sizeof(kPalette[0]))];
		}

		void SaveGrid()   // caller holds g_mapLock
		{
			if (!g_mapPlanet || (g_fine.count == 0 && g_coarse.count == 0)) return;
			std::ofstream f(MapDir() / ("planet_" + std::to_string(g_mapPlanet) + ".dat"), std::ios::binary | std::ios::trunc);
			if (!f) return;
			auto w32 = [&](std::uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
			w32(0x324D5352);   // 'RSM2'
			w32(static_cast<std::uint32_t>(g_reg.size()));
			for (auto& e : g_reg) {
				const std::uint16_t len = static_cast<std::uint16_t>(e.edid.size());
				w32(e.formId);
				f.write(reinterpret_cast<const char*>(&len), 2);
				f.write(e.edid.data(), len);
			}
			Layer* layers[2] = { &g_fine, &g_coarse };
			w32(2);
			for (Layer* L : layers) {
				w32(static_cast<std::uint32_t>(L->cell));
				w32(static_cast<std::uint32_t>(L->chunks.size()));
				for (auto& kv : L->chunks) {
					w32(static_cast<std::uint32_t>(kv.first >> 32));
					w32(static_cast<std::uint32_t>(kv.first & 0xFFFFFFFF));
					f.write(reinterpret_cast<const char*>(kv.second->m), sizeof(kv.second->m));
				}
				L->dirty = false;
			}
			Log("map: saved planet %d (%lld fine + %lld coarse cells, %zu resources)", g_mapPlanet, g_fine.count, g_coarse.count, g_reg.size());
		}

		void LoadGrid(int planet)   // caller holds g_mapLock
		{
			InitLayers();
			g_mapPlanet = planet;
			g_reg.clear(); g_regByForm.clear(); g_regByPtr.clear(); g_fine.Clear(); g_coarse.Clear(); g_filter = -1;
			std::ifstream f(MapDir() / ("planet_" + std::to_string(planet) + ".dat"), std::ios::binary);
			auto r32 = [&]() { std::uint32_t v = 0; f.read(reinterpret_cast<char*>(&v), 4); return v; };
			if (!f || r32() != 0x324D5352) { Log("map: new planet %d (no saved map)", planet); return; }
			const std::uint32_t nreg = r32();
			if (nreg > 62) return;
			for (std::uint32_t i = 0; i < nreg; ++i) {
				RegEntry e;
				std::uint16_t len = 0;
				e.formId = r32();
				f.read(reinterpret_cast<char*>(&len), 2);
				e.edid.resize(len);
				f.read(e.edid.data(), len);
				FillEntry(e, g_reg.size());
				g_regByForm[e.formId] = static_cast<int>(g_reg.size());
				g_reg.push_back(e);
			}
			const std::uint32_t nl = r32();
			for (std::uint32_t l = 0; l < nl && f; ++l) {
				const std::uint32_t cell = r32(), nch = r32();
				Layer* L = (cell == static_cast<std::uint32_t>(g_fine.cell)) ? &g_fine : (cell == static_cast<std::uint32_t>(g_coarse.cell)) ? &g_coarse : nullptr;
				for (std::uint32_t c = 0; c < nch && f; ++c) {
					const std::int32_t ccx = static_cast<std::int32_t>(r32()), ccy = static_cast<std::int32_t>(r32());
					auto ch = std::make_unique<Chunk>();
					f.read(reinterpret_cast<char*>(ch->m), sizeof(ch->m));
					if (!L) continue;
					for (auto v : ch->m) if (v != kUnscanned) ++L->count;
					L->chunks[Layer::CK(ccx, ccy)] = std::move(ch);
				}
			}
			for (Layer* L : { &g_fine, &g_coarse })
				for (auto& kv : L->chunks) {
					const int ccx = static_cast<int>(kv.first >> 32), ccy = static_cast<int>(kv.first & 0xFFFFFFFF);
					for (int i = 0; i < 4096; ++i) { const std::uint64_t m = kv.second->m[i]; if (m != kUnscanned && m) L->dataBlocks.insert(Layer::BK(ccx * 64 + (i & 63), ccy * 64 + (i >> 6))); }
				}
			Log("map: loaded planet %d (%lld fine + %lld coarse cells, %zu resources)", planet, g_fine.count, g_coarse.count, g_reg.size());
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

		void LogBands(const Layer& L, const char* name, float px, float py)   // caller holds g_mapLock
		{
			int scanned[64] = {}, withRes[64] = {};
			const float band = L.cell >= 32.f ? 500.f : 100.f;
			for (auto& kv : L.chunks) {
				const int cx = static_cast<int>(kv.first >> 32), cy = static_cast<int>(kv.first & 0xFFFFFFFF);
				for (int i = 0; i < 4096; ++i) {
					const std::uint64_t m = kv.second->m[i];
					if (m == kUnscanned) continue;
					const int ix = cx * 64 + (i & 63), iy = cy * 64 + (i >> 6);
					const float d = std::hypot((ix + 0.5f) * L.cell - px, (iy + 0.5f) * L.cell - py);
					const int b = std::min(63, static_cast<int>(d / band));
					++scanned[b];
					if (m) ++withRes[b];
				}
			}
			Log("map[%s]: scan complete around (%.0f,%.0f); avg query %.1f us over %lld queries", name, px, py, g_queries ? g_queryMs * 1000.0 / g_queries : 0.0, g_queries);
			for (int b = 0; b < 64; ++b) if (scanned[b]) Log("   %5.0f-%5.0f m: %6d cells, %6d with resources (%.0f%%)", b * band, b * band + band - 1, scanned[b], withRes[b], 100.0 * withRes[b] / scanned[b]);
		}

		// Probe one cell; returns false on engine fault. Merges into the stored mask.
		bool ProbeCell(Layer& L, int ix, int iy, float pz, bool* sawResource)
		{
			std::uintptr_t buf[64];
			LARGE_INTEGER fq, a, b;
			QueryPerformanceFrequency(&fq);
			QueryPerformanceCounter(&a);
			const int n = QueryPointRaw(g_ctx.mgr, (ix + 0.5f) * L.cell, (iy + 0.5f) * L.cell, pz, buf, 64);
			QueryPerformanceCounter(&b);
			g_queryMs += 1000.0 * (b.QuadPart - a.QuadPart) / fq.QuadPart;
			++g_queries;
			if (n < 0) return false;
			std::uint64_t mask = 0;
			for (int i = 0; i < n; ++i) { const int r = RegIndexFor(buf[i]); if (r >= 0) mask |= (1ull << r); }
			const std::uint64_t cur = L.Get(ix, iy);
			L.Set(ix, iy, cur == kUnscanned ? mask : (cur | mask));
			if (sawResource) *sawResource = mask != 0;
			return true;
		}

		// A layer only trusts "empty" inside blocks where resources have been seen. Elsewhere it re-tests 9 sample
		// cells per block each pass, so data the game loads later (or a region it only has partially) gets picked up.
		bool ScanLayer(Layer& L, const char* name, float px, float py, float pz, long long deadlineTicks)
		{
			if (L.offRadius != L.radius || L.offsets.empty()) BuildOffsets(L);
			const int pcx = static_cast<int>(std::floor(px / L.cell)), pcy = static_cast<int>(std::floor(py / L.cell));
			const DWORD tnow = GetTickCount();
			const bool moved = L.cx == INT32_MIN || std::max(std::abs(pcx - L.cx), std::abs(pcy - L.cy)) >= L.resetCells;
			const bool stale = L.idx >= L.offsets.size() && tnow - L.lastPassDone > 30000;
			if (moved || stale) { L.cx = pcx; L.cy = pcy; L.idx = 0; L.bandsLogged = false; }
			LARGE_INTEGER now;
			static const bool isSample[8] = { false, true, false, false, true, false, true, false };
			for (; L.idx < L.offsets.size(); ++L.idx) {
				const int ix = L.cx + L.offsets[L.idx].first, iy = L.cy + L.offsets[L.idx].second;
				if ((L.idx & 1023) == 0) { QueryPerformanceCounter(&now); if (now.QuadPart > deadlineTicks) return true; }
				const std::uint64_t cur = L.Get(ix, iy);
				const std::int64_t bk = Layer::BK(ix, iy);
				bool inData = L.dataBlocks.count(bk) != 0;
				auto promote = [&]() -> bool {
					L.dataBlocks.insert(bk);
					inData = true;
					const int bx = (ix >> 3) << 3, by = (iy >> 3) << 3;
					for (int yy = 0; yy < 8; ++yy)
						for (int xx = 0; xx < 8; ++xx)
							if (L.Get(bx + xx, by + yy) == kUnscanned && !ProbeCell(L, bx + xx, by + yy, pz, nullptr)) return false;
					return true;
				};
				// A block whose neighbours mostly have data is inside the data area: its samples just missed (veins are patchy).
				if (!inData && (ix & 7) == 1 && (iy & 7) == 1) {
					int nb = 0;
					const int bx0 = ix >> 3, by0 = iy >> 3;
					for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) if ((dx || dy) && L.dataBlocks.count(Layer::CK(bx0 + dx, by0 + dy))) ++nb;
					if (nb >= 5 && !promote()) { g_ctx.valid = false; return true; }
				}
				const bool want = inData ? (cur == kUnscanned) : (isSample[ix & 7] && isSample[iy & 7]);
				if (!want) continue;
				bool saw = false;
				if (!ProbeCell(L, ix, iy, pz, &saw)) { g_ctx.valid = false; return true; }
				if (saw && !inData && !promote()) { g_ctx.valid = false; return true; }
				QueryPerformanceCounter(&now);
				if (now.QuadPart > deadlineTicks) { ++L.idx; return true; }
			}
			if (!L.bandsLogged) { L.bandsLogged = true; L.lastPassDone = GetTickCount(); LogBands(L, name, px, py); }
			return false;
		}

		// Runs every frame on the game thread.
		void MapFrame()
		{
			if (!g_ctx.valid) return;
			float px = 0, py = 0, pz = 0;
			Rd(g_ctx.player + off::kRefLocationX, px); Rd(g_ctx.player + off::kRefLocationX + 4, py); Rd(g_ctx.player + off::kRefLocationX + 8, pz);
			std::lock_guard lk(g_mapLock);
			InitLayers();
			if (g_mapPlanet != g_ctx.planetId) {
				if (g_mapPlanet) SaveGrid();
				LoadGrid(g_ctx.planetId);
			}
			LARGE_INTEGER fq, t0;
			QueryPerformanceFrequency(&fq);
			QueryPerformanceCounter(&t0);
			const long long deadline = t0.QuadPart + static_cast<long long>(fq.QuadPart * 0.0018);   // ~1.8 ms per frame
			float fx = px, fy = py;
			float want = 600.f;
			if (g_interestOn) {
				fx = g_icx; fy = g_icy;
				want = std::clamp(std::ceil(g_ihalf * 1.25f / 200.f) * 200.f, 600.f, 2600.f);   // quantised so the offset table is rarely rebuilt
			}
			g_fine.radius = want;
			if (!ScanLayer(g_fine, "fine", fx, fy, pz, deadline)) ScanLayer(g_coarse, "coarse", px, py, pz, deadline);
			const DWORD now = GetTickCount();
			if ((g_fine.dirty || g_coarse.dirty) && now - g_lastSave > 60000) { g_lastSave = now; SaveGrid(); }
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
s.pos[0] = j.cx; s.pos[1] = j.cy; s.pos[2] = j.cz;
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

		void Fail(const char* why, const float* pos)
		{
			Snapshot s;
			s.status = why ? why : "Unavailable";
			if (pos) std::memcpy(s.pos, pos, 12);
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

		struct Perf { double acc = 0, worst = 0; int n = 0; };
		Perf g_perfFrame, g_perfView, g_perfArea;
		DWORD g_perfLast = 0;
		inline void PerfAdd(Perf& p, double ms) { p.acc += ms; p.worst = std::max(p.worst, ms); ++p.n; }
		void PerfMaybeLog()
		{
			const DWORD now = GetTickCount();
			if (now - g_perfLast < 10000) return;
			if (g_perfLast && (g_perfFrame.n || g_perfView.n || g_perfArea.n))
				Log("perf (10 s): scan step avg %.2f / worst %.2f ms (%d), map view avg %.2f / worst %.2f ms (%d), outpost area job avg %.2f / worst %.2f ms over %d frames", g_perfFrame.n ? g_perfFrame.acc / g_perfFrame.n : 0.0, g_perfFrame.worst, g_perfFrame.n, g_perfView.n ? g_perfView.acc / g_perfView.n : 0.0, g_perfView.worst, g_perfView.n, g_perfArea.n ? g_perfArea.acc / g_perfArea.n : 0.0, g_perfArea.worst, g_perfArea.n);
			g_perfFrame = Perf{}; g_perfView = Perf{}; g_perfArea = Perf{};
			g_perfLast = now;
		}
		inline double QpcMs()
		{
			static LARGE_INTEGER fq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
			LARGE_INTEGER t; QueryPerformanceCounter(&t);
			return 1000.0 * static_cast<double>(t.QuadPart) / static_cast<double>(fq.QuadPart);
		}

		void Step()
		{
			if (!g_wantArea.load(std::memory_order_relaxed) && !g_wantMap.load(std::memory_order_relaxed)) return;   // nothing is shown: do no work
			if (g_wantMap.load(std::memory_order_relaxed)) { const double t0 = QpcMs(); MapFrame(); PerfAdd(g_perfFrame, QpcMs() - t0); PerfMaybeLog(); }
			const DWORD now = GetTickCount();
			if (!g_job.active) {
				if (now - g_lastTick < 250) return;
				g_lastTick = now;
				if (!g_resourcesOk) { Fail("Unsupported game version - see OutpostResourceMap.log", nullptr); return; }
				std::uintptr_t player = GetPlayer(), G = 0;
				if (!player) { Fail("Looking for player...", nullptr); return; }
				if (!Rd(g_globalG, G) || !G) { Fail("Waiting for world", nullptr); return; }
				float pos[3]{};
				for (int i = 0; i < 3; ++i) Rd(player + off::kRefLocationX + 4 * i, pos[i]);
				int planetId = 0;
				std::uintptr_t mgr = 0;
				const char* why = nullptr;
				if (Prepare(player, G, &planetId, &mgr, &why) != 0) { Fail(why, pos); return; }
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
				if (n < 0) { Fail("Engine call faulted", nullptr); return; }
				for (int i = 0; i < n; ++i) if (buf[i]) ++j.hits[buf[i]];
			}
			PerfAdd(g_perfArea, QpcMs() - tA);
			PerfMaybeLog();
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

void InitWithSFSE(const void* sfse)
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

		if (sfse) {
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

	void SetViewsActive(bool wantArea, bool wantMap)
	{
		g_wantArea.store(wantArea, std::memory_order_relaxed);
		g_wantMap.store(wantMap, std::memory_order_relaxed);
	}

int GetPlanetId() { std::lock_guard lk(g_mapLock); return g_ctx.valid ? g_ctx.planetId : 0; }

	bool WorldActive() { return g_stepTick != 0 && GetTickCount() - g_stepTick < 1500; }

	bool GetPlayerPos(float* out3)
	{
		const std::uintptr_t p = GetPlayer();
		if (!p) return false;
		for (int i = 0; i < 3; ++i) if (!Rd(p + off::kRefLocationX + 4 * i, out3[i])) return false;
		return true;
	}

	float GetRadius() { return g_radius; }

	void MapSetInterest(bool on, float cx, float cy, float half)
	{
		g_interestOn = on && half <= 2200.f;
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

	void GetMapView(MapView& out, float half, float panX, float panY, float mapPx, bool onlyResources, const float* clip)
	{
		const double tStart = QpcMs();
		out = MapView{};
		std::lock_guard lk(g_mapLock);
		if (!g_ctx.valid || !g_mapPlanet) { out.status = "Map: waiting for a planet surface"; return; }
		float px = 0, py = 0, yaw = 0;
		Rd(g_ctx.player + off::kRefLocationX, px); Rd(g_ctx.player + off::kRefLocationX + 4, py);
		Rd(g_ctx.player + off::kRefAngleZ, yaw);   // rotation z sits just before the position (x,y,z at +0x8C): radians, 0 = north, clockwise
		if (!std::isfinite(yaw) || std::fabs(yaw) > 7.f) yaw = 0.f;
		out.valid = true;
		out.px = px; out.py = py; out.heading = yaw;
		out.view = half;
		out.filter = g_filter;
		out.scanning = g_coarse.idx < g_coarse.offsets.size() || g_fine.idx < g_fine.offsets.size();
		out.progress = g_coarse.offsets.empty() ? 0.f : static_cast<float>(g_coarse.idx) / static_cast<float>(g_coarse.offsets.size());
		out.cellsKnown = static_cast<int>(g_fine.count + g_coarse.count);
		if (g_filter >= 0 && g_filter < static_cast<int>(g_reg.size())) out.filterName = g_reg[g_filter].name;
		const float mx = px + panX, my = py + panY;       // map centre in world metres
		out.centerDx = panX; out.centerDy = panY;
		const float ppm = mapPx / (2.f * half);

		auto colorFor = [&](std::uint64_t m) -> unsigned {
			if (!m) return 1;   // scanned, nothing here
			if (g_filter >= 0) return (m >> g_filter & 1) ? g_reg[g_filter].color : 1;
			int best = -1, bestRank = -1;
			for (size_t r = 0; r < g_reg.size(); ++r) if ((m >> r & 1) && g_reg[r].rank > bestRank) { best = static_cast<int>(r); bestRank = g_reg[r].rank; }
			return best >= 0 ? g_reg[best].color : 1;
		};

		auto emit = [&](const Layer& L, bool skipIfZoomedOut) {
			if (skipIfZoomedOut && half > 2600.f) return;
			const float cpx = L.cell * ppm;
			const int stride = std::max(1, static_cast<int>(std::ceil(2.2f / cpx)));
			const float span = L.cell * 64.f;
			for (auto& kv : L.chunks) {
				const int ccx = static_cast<int>(kv.first >> 32), ccy = static_cast<int>(kv.first & 0xFFFFFFFF);
				const float x0 = ccx * span, y0 = ccy * span;
				if (x0 > mx + half || x0 + span < mx - half || y0 > my + half || y0 + span < my - half) continue;
				bool blockHasData[64];
				if (!onlyResources) for (int by = 0; by < 8; ++by) for (int bx = 0; bx < 8; ++bx) blockHasData[by * 8 + bx] = L.dataBlocks.count(Layer::CK(ccx * 8 + bx, ccy * 8 + by)) != 0;
				for (int i = 0; i < 4096; ++i) {
					const std::uint64_t m = kv.second->m[i];
					if (m == kUnscanned) continue;
					if (!m && (onlyResources || !blockHasData[((i >> 6) >> 3) * 8 + ((i & 63) >> 3)])) continue;   // empty: nothing to draw / no information outside a data area
					const int ix = ccx * 64 + (i & 63), iy = ccy * 64 + (i >> 6);
					if (stride > 1 && ((ix % stride + stride) % stride || (iy % stride + stride) % stride)) continue;
					const float wx = ix * L.cell, wy = iy * L.cell;
					if (wx > mx + half || wx + L.cell < mx - half || wy > my + half || wy + L.cell < my - half) continue;
					if (clip && (wx + L.cell * 0.5f < clip[0] || wx + L.cell * 0.5f > clip[2] || wy + L.cell * 0.5f < clip[1] || wy + L.cell * 0.5f > clip[3])) continue;
					const unsigned col = colorFor(m);
					if (onlyResources && col == 1) continue;   // filtered out (or empty): not drawn at all
					out.cells.push_back({ wx - mx, wy - my, L.cell * stride, col });
				}
			}
		};
		out.cells.reserve(30000);
		emit(g_coarse, false);
		emit(g_fine, true);

		// legend: nearest known cell for each resource; recomputed at most once a second, and only if something changed
		static DWORD lastLegend = 0;
		static long long lastCount = -1;
		static float lastLx = 1e30f, lastLy = 1e30f;
		static std::vector<MapLegendEntry> cachedLegend;
		const DWORD now = GetTickCount();
		const long long cnt = g_fine.count + g_coarse.count;
		const bool legendMoved = (px - lastLx) * (px - lastLx) + (py - lastLy) * (py - lastLy) > 25.f;
		if (cachedLegend.size() != g_reg.size() || (now - lastLegend > 1000 && (cnt != lastCount || legendMoved))) {
			lastLegend = now; lastCount = cnt; lastLx = px; lastLy = py;
			cachedLegend.assign(g_reg.size(), MapLegendEntry{});
			float nd2[64], ndx[64], ndy[64];
			for (size_t r = 0; r < g_reg.size(); ++r) {
				cachedLegend[r].name = g_reg[r].name; cachedLegend[r].rarity = g_reg[r].rarity.empty() ? g_reg[r].type : g_reg[r].rarity + " " + g_reg[r].type;
				cachedLegend[r].color = g_reg[r].color; cachedLegend[r].rank = g_reg[r].rank; cachedLegend[r].nearest = -1.f;
				nd2[r] = 3.0e38f; ndx[r] = ndy[r] = 0.f;
			}
			for (const Layer* L : { &g_fine, &g_coarse }) {
				const bool isFine = (L == &g_fine);
				for (auto& kv : L->chunks) {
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
							if (isFine) ++cachedLegend[r].cells;
							if (d2 < nd2[r]) { nd2[r] = d2; ndx[r] = dx; ndy[r] = dy; }
						}
					}
				}
			}
			for (size_t r = 0; r < g_reg.size(); ++r) if (nd2[r] < 3.0e38f) { cachedLegend[r].nearest = std::sqrt(nd2[r]); cachedLegend[r].bearing = std::atan2(ndx[r], ndy[r]) * 57.29578f; }
		}
		out.legend = cachedLegend;
		PerfAdd(g_perfView, QpcMs() - tStart);
	}

	void Update(Snapshot& out)
	{
		if (!g_haveTask) Step();
		std::lock_guard g(g_lock);
		out = g_latest;
		if (!out.valid && out.status.empty()) out.status = "Starting...";
	}
}
