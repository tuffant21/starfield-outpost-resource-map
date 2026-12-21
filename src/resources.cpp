// Data source: calls the same engine routine the game's own "ResourceVeinHasKeyword" Papyrus native uses to answer
// "which resources exist at this coordinate". No address is hard-coded: the functions and globals come from the Address Library (addr.h),
// the player class from its RTTI name. Structure offsets are named in offsets.h and validated at run time (see Prepare, GetPlayer).
//   queryAt(mgr, const float* pos, Vec* out)  -> appends BGSResource* for that spot; free(unused, p) frees the returned buffer
//   getPlanet(ref, int* planetId, int* other)
#include "resources.h"
#include "beacon.h"
#include "log.h"
#include "addr.h"
#include "offsets.h"
#include "resources_internal.h"
#include "maplayer.h"
#include "saferead.h"
#include "sfse_abi.h"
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
#include <array>
#include <deque>
#include <mutex>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rs
{
	static std::atomic<bool> g_useGameResourceColors{ true };
	static std::atomic<bool> g_paletteDirty{ false };
	void SetUseGameResourceColors(bool enabled) { if (g_useGameResourceColors.exchange(enabled) != enabled) g_paletteDirty = true; }
	bool UseGameResourceColors() { return g_useGameResourceColors.load(); }
	static std::atomic<bool> g_biomeOverlay{ false };
	void SetBiomeOverlay(bool enabled) { if (g_biomeOverlay.exchange(enabled) != enabled) g_paletteDirty = true; }
	bool BiomeOverlayEnabled() { return g_biomeOverlay.load(); }
	static std::atomic<bool> g_handscannerOpen{ false };
	static std::atomic<int> g_scannerDiagnosticRequest{ 0 };
	void ObserveHandscanner(bool open) {
		g_handscannerOpen.store(open);
		if (LogEnabled(LogLevel::Debug)) g_scannerDiagnosticRequest.store(open ? 2 : 1);
	}
	namespace res   // shared with resources_coords.cpp and biomes.cpp: declared in resources_internal.h
	{

		using QueryAtFn = void (*)(void* mgr, const void* pos, void* outVec);
		using FreeFn = void (*)(void* unused, void* p);

		struct Vec3Q { std::uintptr_t begin, end, cap; };

		std::uintptr_t g_base = 0;
		std::uintptr_t g_globalG = 0;      // address of the global that holds G (resolved at start-up)
		std::uintptr_t g_playerVtbl = 0;   // PlayerCharacter vtable (RTTI, cross-checked with the Address Library)
		bool           g_resourcesOk = false;   // everything the outpost panel and maps need was found
		QueryAtFn      g_query = nullptr;
		GetPlanetFn    g_getPlanet = nullptr;
		FreeFn         g_free = nullptr;

		std::atomic<RingRange> g_panelRings{ RingRange{} };

		std::mutex g_lock;
		Snapshot   g_latest;      // written on the game thread (or render thread fallback)
		bool       g_haveTask = false;
		DWORD      g_lastTick = 0;
		std::string g_lastLogged;
		std::string g_lastStatus;
		int            g_dbgCur = 0;
		int            g_dbgPlanet = 0;

		// Reads x,y,z of a reference (the player). Unreadable components keep their previous value; returns whether all three were read.
		bool ReadPos(std::uintptr_t ref, float* xyz)
		{
			bool ok = true;
			for (int i = 0; i < 3; ++i) ok = rs::SafeRead(ref + off::kRefLocationX + i * 4, xyz[i]) && ok;
			return ok;
		}

		// 64-bit key of a pair of signed grid coordinates (cells, chunks or 100 m biome squares).

		// ---- the live PlayerCharacter
		// A global in the game's data holds the pointer (Address Library id addr::PlayerPointer). It is null before a game is loaded, so every read is
		// checked: the object must carry the PlayerCharacter vtable and the player's form id (0x14).
		std::uintptr_t g_playerGlobal = 0;   // address of the global that holds the pointer (0 = unknown for this game version)

		std::uintptr_t GetPlayer()
		{
			if (!g_playerGlobal) return 0;
			std::uintptr_t p = 0, vt = 0;
			std::uint32_t fid = 0;
			if (!rs::SafeRead(g_playerGlobal, p) || p < 0x10000 || (p & 7) || !rs::SafeRead(p, vt) || vt != g_playerVtbl || !rs::SafeRead(p + off::kFormId, fid) || fid != 0x14) return 0;
			static bool s_logged = false;
			if (!s_logged) { s_logged = true; RS_LOG_INFO("player found: %p (global at rva 0x%llX)", reinterpret_cast<void*>(p), static_cast<unsigned long long>(g_playerGlobal - g_base)); }
			return p;
		}

		// Mirrors the engine's BSFixedString pool entry access: chars at +0x18, bit1 of flags(+0x14) => indirection via +0x08.
		std::string PoolString(std::uintptr_t p)
		{
			if (!p) return {};
			std::uint32_t fl = 0;
			if (!rs::SafeRead(p + off::kPoolFlags, fl)) return {};
			for (int i = 0; i < 8 && (fl >> 1 & 1); ++i) {
				std::uintptr_t q = 0;
				if (!rs::SafeRead(p + off::kPoolIndirect, q) || !q) return {};
				p = q;
				if (!rs::SafeRead(p + off::kPoolFlags, fl)) return {};
			}
			char buf[96]{};
			for (int i = 0; i < 95; ++i) {
				char c = 0;
				if (!rs::SafeRead(p + off::kPoolChars + i, c) || !c) break;
				buf[i] = c;
			}
			return buf;
		}

		// A biome's names: editor id and display name, with the "<ID=...>" localisation prefix removed.
		void ReadBiomeNames(std::uintptr_t form, std::string& name, std::string& editor)
		{
			std::uintptr_t ptr = 0;
			if (rs::SafeRead(form + off::kBiomeEditorIdStr, ptr)) editor = PoolString(ptr);
			if (rs::SafeRead(form + off::kBiomeFullNameCurrent, ptr)) name = PoolString(ptr);
			if (name.rfind("<ID=", 0) == 0) { const auto end = name.find('>'); if (end != std::string::npos) name.erase(0, end + 1); }
		}

		// Read-only diagnostic candidate. A worldspace's biome need not be the biome at
		// every coordinate, so do not expose it as a verified player/tile biome yet.
		void ProbeWorldspaceBiome(bool force = false)
		{
			if (!LogEnabled(LogLevel::Debug) || !g_haveTask) return;
			if (!addr::Resolve(addr::BiomeAtCell)) return;
			static DWORD lastPoll = 0;
			const DWORD now = GetTickCount();
			if (!force && lastPoll && now - lastPoll < 1000) return;
			lastPoll = now;
			std::uintptr_t cell = 0, world = 0, biome = 0;
			std::uint32_t cellId = 0, biomeId = 0;
			char type[96]{};
			std::string worldType, biomeType;
			const char* reason = "player unavailable";
			bool ready = false;
			std::string name, editor;
			static std::uintptr_t cachedCell = 0, cachedWorld = 0;
			static std::uint32_t cachedCellId = 0;
			static int cachedGeneration = -1;
			const int generation = MapGeneration();
			const auto player = GetPlayer();
			if (player && rs::SafeRead(player + off::kRefParentCell, cell) && cell && addr::RttiNameOf(cell, type, sizeof(type)) && std::strcmp(type, ".?AVTESObjectCELL@@") == 0 && rs::SafeRead(cell + off::kFormId, cellId)) {
				const bool worldRead = rs::SafeRead(cell + off::kCellWorldspace, world);
				const bool worldRTTI = worldRead && world && addr::RttiNameOf(world, type, sizeof(type));
				worldType = worldRTTI ? type : "unavailable";
				reason = !worldRead ? "worldspace field unreadable" : !world ? "worldspace field is null" : !worldRTTI ? "worldspace RTTI unreadable" : "worldspace RTTI mismatch";
				if (worldRTTI && std::strcmp(type, ".?AVTESWorldSpace@@") == 0) {
					if (!force && cachedCell == cell && cachedCellId == cellId && cachedWorld == world && cachedGeneration == generation) return;
					const bool biomeRead = rs::SafeRead(world + off::kWorldspaceBiome, biome);
					const bool biomeRTTI = biomeRead && biome && addr::RttiNameOf(biome, type, sizeof(type));
					biomeType = biomeRTTI ? type : "unavailable";
					reason = !biomeRead ? "biome field unreadable" : !biome ? "biome field is null" : !biomeRTTI ? "biome RTTI unreadable" : "biome RTTI mismatch or form ID unreadable";
					if (biomeRTTI && std::strcmp(type, ".?AVBGSBiome@@") == 0 && rs::SafeRead(biome + off::kFormId, biomeId)) {
						ReadBiomeNames(biome, name, editor);
						ready = !editor.empty() || !name.empty();
						reason = ready ? "candidate read; biome-at-player still unverified" : "biome strings unavailable";
					}
				}
			} else if (player) reason = "parent cell unavailable or type mismatch";
			if (ready) { cachedCell = cell; cachedCellId = cellId; cachedWorld = world; cachedGeneration = generation; }
			else { cachedCell = cachedWorld = 0; cachedGeneration = -1; }
			std::string report = std::to_string(cellId) + ":" + std::to_string(biomeId) + ":" + name + ":" + editor + ":" + reason;
			static std::string lastReport;
			if (force || report != lastReport) {
				RS_LOG_DEBUG("biome probe: cell=%08X biome=%08X name='%s' editor='%s' generation=%d result=%s; worldspace metadata only, not per-point classification", cellId, biomeId, name.c_str(), editor.c_str(), generation, reason);
				RS_LOG_DEBUG("biome probe chain: player=%p cell=%p world=%p worldRTTI='%s' biome=%p biomeRTTI='%s' forced=%d", reinterpret_cast<void*>(player), reinterpret_cast<void*>(cell), reinterpret_cast<void*>(world), worldType.c_str(), reinterpret_cast<void*>(biome), biomeType.c_str(), force);
				lastReport = std::move(report);
			}
		}

		std::uintptr_t GuardedFormLookup(std::uint32_t id)
		{
			const auto address = addr::Resolve(addr::LookupForm); // already gated to verified runtime/RVA
			if (!address || !id) return 0;
			__try { return reinterpret_cast<std::uintptr_t (*)(std::uint32_t)>(address)(id); }
			__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
		}

		void LogPlanetBiomeCandidate(std::uint32_t planet, std::uint32_t candidate)
		{
			if (!LogEnabled(LogLevel::Debug) || !g_haveTask) return;
			static DWORD lastPoll = 0;
			static std::uint32_t lastPlanet = ~0u, lastCandidate = ~0u;
			static int lastGeneration = -1;
			const int generation = MapGeneration();
			const DWORD now = GetTickCount();
			if (lastPoll && now - lastPoll < 1000 && planet == lastPlanet && candidate == lastCandidate && generation == lastGeneration) return;
			lastPoll = now;
			const auto biome = GuardedFormLookup(candidate);
			std::uint32_t actualID = 0;
			char type[96]{};
			const bool valid = biome && rs::SafeRead(biome + off::kFormId, actualID) && actualID == candidate && addr::RttiNameOf(biome, type, sizeof(type)) && std::strcmp(type, ".?AVBGSBiome@@") == 0;
			std::string name, editor;
			if (valid) ReadBiomeNames(biome, name, editor);
			const char* expected = candidate == 0x23C0CE ? "MountainsLifeKreet / Mountains" : candidate == 0x2C9985 ? "VolcanicRoughLifeKreet / Volcanic" : candidate == 0x1DFE04 ? "MountainsNoLife15 / Mountains" : candidate == 0x25F48B ? "HillsNoLife01 / Hills" : candidate == 0xE66AF ? "DesertRockyNoLife09 / Rocky Desert" : "not in supplied reference list";
			static std::string lastReport;
			const std::string report = std::to_string(planet) + ":" + std::to_string(candidate) + ":" + std::to_string(generation) + ":" + type + ":" + name + ":" + editor;
			if (report != lastReport) {
				RS_LOG_DEBUG("planet-biome output: existing getPlanet id=52188 planet=%08X secondOutput=%08X lookup=%p observedForm=%08X RTTI='%s' verifiedBIOM=%d name='%s' editor='%s' expected='%s' generation=%d; player biome output; BIOM identity verified against observed boundary crossings", planet, candidate, reinterpret_cast<void*>(biome), actualID, type, valid, name.c_str(), editor.c_str(), expected, generation);
				lastReport = report;
			}
			lastPlanet = planet; lastCandidate = candidate; lastGeneration = generation;
		}

		// ---------- raw engine calls (POD only, SEH protected) ----------
		int Prepare(std::uintptr_t player, std::uintptr_t G, int* planetIdOut, std::uintptr_t* mgrOut, const char** why)
		{
			__try {
				const int cur0 = *reinterpret_cast<int*>(G + off::kWorldPlanetId);
				g_dbgCur = cur0;
				if (cur0 == 0) { *why = "Not on a planet"; return -1; }
				float pos[3]{};
				ReadPos(player, pos);
				const float px = pos[0], py = pos[1], pz = pos[2];
				const float lim = 5.0e6f;
				if (!(px > -lim && px < lim && py > -lim && py < lim && pz > -lim && pz < lim)) { *why = "Waiting for game to load"; return -1; }
				int planetId = 0, other = 0;
				if (!g_getPlanet(reinterpret_cast<void*>(player), &planetId, &other)) { *why = "Not on a planet surface"; return -1; }
				g_dbgPlanet = planetId;
				if (cur0 != planetId) { *why = "Planet not loaded"; return -1; }
				const std::uintptr_t mgr = *reinterpret_cast<std::uintptr_t*>(G + off::kWorldResourceMgr);
				if (!mgr) { *why = "Resource manager not ready"; return -1; }
				LogPlanetBiomeCandidate(static_cast<std::uint32_t>(planetId), static_cast<std::uint32_t>(other));
				*planetIdOut = planetId;
				*mgrOut = mgr;
				*why = nullptr;
				return 0;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				*why = "Engine call faulted";
				return -1;
			}
		}

		void LogScannerDiagnostics()
		{
			if (!LogEnabled(LogLevel::Debug) || !g_haveTask) return;
			const int request = g_scannerDiagnosticRequest.exchange(0);
			const bool open = g_handscannerOpen.load();
			static DWORD lastPulse = 0;
			const DWORD now = GetTickCount();
			if (!request && (!open || (lastPulse && now - lastPulse < 1000))) return;
			lastPulse = now;
			const auto player = GetPlayer();
			float xyz[3]{};
			bool positionOK = player != 0 && ReadPos(player, xyz);
			for (float v : xyz) positionOK = positionOK && std::isfinite(v);
			std::uintptr_t cell = 0, world = 0, G = 0, mgr = 0;
			std::uint32_t cellID = 0;
			if (player && rs::SafeRead(player + off::kRefParentCell, cell) && cell) { rs::SafeRead(cell + off::kFormId, cellID); rs::SafeRead(cell + off::kCellWorldspace, world); }
			int planet = 0; const char* why = "world unavailable";
			const bool worldOK = player && g_resourcesOk && rs::SafeRead(g_globalG, G) && G && Prepare(player, G, &planet, &mgr, &why) == 0;
			RS_LOG_DEBUG("handscanner snapshot: event=%s observedOpen=%d planet=%08X worldValid=%d reason=%s generation=%d cell=%08X world=%p xyzValid=%d xyz=(%.3f,%.3f,%.3f); survey counters/POI anchors not yet instrumented", request == 2 ? "open-observed" : request == 1 ? "close-observed" : "one-second-pulse", open, planet, worldOK, worldOK ? "ready" : why ? why : "unavailable", MapGeneration(), cellID, reinterpret_cast<void*>(world), positionOK, xyz[0], xyz[1], xyz[2]);
			ProbeWorldspaceBiome(request != 0);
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

		Ctx g_ctx;

		struct RegEntry { std::uint32_t formId = 0; std::string edid, name, rarity, type; int rank = 0; unsigned color = 0, overrideColor = 0, gameColor = 0; bool gameColorValid = false; };

		std::mutex                                  g_mapLock;
		int                                         g_mapPlanet = 0;
			std::atomic<int>                           g_mapGen{ 0 };             // bumped whenever the map is cleared (see MapGeneration)
			std::atomic<bool>                          g_worldGone{ false };      // the game left the planet (a loading screen, fast travel) since the map was last cleared
		std::vector<RegEntry>                       g_reg;
		std::unordered_map<std::uint32_t, int>      g_regByForm;
		std::unordered_map<std::uintptr_t, int>     g_regByPtr;
		Layer                                       g_fine, g_coarse;
		bool                                        g_layersInit = false;
		std::atomic<long long> g_mapRev{ 0 };  // changes to drawable cells, filter or palette
		std::atomic<long long> g_scanRev{ 0 }; // coverage includes empty cells
		unsigned long long g_legendRev = 0;     // sorted legend rows, protected by g_mapLock
		long long g_resourceRev = 0;           // nearest-resource search, protected by g_mapLock
		int                                         g_filter = -1;             // -1 = all, else registry index
		// Written by the render thread, read by the game thread. The area is a small seqlock (single writer) so the three floats are read together.
		std::atomic<bool>                           g_interestOn{ false };     // Surface Map open: refine the detailed scan where the map looks
		std::atomic<bool>                           g_coarseOnly{ false };     // Surface Map zoomed far out: draw only the coarse cells and skip the fine scan
		std::atomic<unsigned>                       g_interestSeq{ 0 };
		std::atomic<float>                          g_icx{ 0 }, g_icy{ 0 }, g_ihalf{ 0 };
		void ReadInterest(float& cx, float& cy, float& half)
		{
			for (;;) {
				const unsigned s0 = g_interestSeq.load(std::memory_order_acquire);
				cx = g_icx.load(std::memory_order_relaxed); cy = g_icy.load(std::memory_order_relaxed); half = g_ihalf.load(std::memory_order_relaxed);
				std::atomic_thread_fence(std::memory_order_acquire);
				if (!(s0 & 1) && s0 == g_interestSeq.load(std::memory_order_relaxed)) return;
			}
		}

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

		// The most recent drawn view of the mini map [0] and the Surface Map [1] (world rectangles, under g_mapLock): chunks they touch are never evicted.
		float g_keepRect[2][4]{};
		DWORD g_keepTick[2]{};

		void FillEntry(RegEntry& e, size_t index)
		{
			ParseEdid(e.edid, e.type, e.rarity, e.name);
			e.rank = RarityRank(e.rarity);
			e.color = e.overrideColor = kPalette[index % (sizeof(kPalette) / sizeof(kPalette[0]))];
		}

		void ApplyPaletteChange() // caller holds g_mapLock; never rescans resource/biome membership
		{
			if (!g_paletteDirty.exchange(false)) return;
			const bool game = UseGameResourceColors();
			for (auto& entry : g_reg) entry.color = game && entry.gameColorValid ? entry.gameColor : entry.overrideColor;
			++g_mapRev;
			++g_legendRev;
			RS_LOG_DEBUG("map appearance: resourcePalette=%s biomeOverlay=%d; cached colors and membership preserved", game ? "game" : "override", BiomeOverlayEnabled());
		}

			// A new planet (or the first one after a load or reload) starts from an empty map: nothing is read from or written to disk.
		void LoadGrid(int planet)   // caller holds g_mapLock
		{
			InitLayers();
			g_mapPlanet = planet;
			++g_mapGen;
			g_biomes.clear(); ClearBiomeGrid(); g_playerBiome.clear(); g_biomeReady = false; g_biomeCheck = g_biomeReport = 0;
			g_reg.clear(); g_regByForm.clear(); g_regByPtr.clear(); g_fine.Clear(); g_coarse.Clear(); g_filter = -1;
			RS_LOG_INFO("map: new planet %d, scanning from scratch", planet);
		}

		int RegIndexFor(std::uintptr_t ptr)   // caller holds g_mapLock
		{
			auto it = g_regByPtr.find(ptr);
			if (it != g_regByPtr.end()) return it->second;
			std::uint32_t fid = 0;
			std::uintptr_t edidPtr = 0;
			rs::SafeRead(ptr + off::kFormId, fid);
			rs::SafeRead(ptr + off::kResourceEditorIdStr, edidPtr);
			auto f = g_regByForm.find(fid);
			int idx;
			if (f != g_regByForm.end()) idx = f->second;
			else {
				if (g_reg.size() >= 62) { g_regByPtr[ptr] = -1; return -1; }   // registry full: remember the miss so this pointer is not parsed again
				RegEntry e;
				e.formId = fid;
				e.edid = PoolString(edidPtr);
				FillEntry(e, g_reg.size());
				{ // Cache both palettes once per resource; runtime toggles only recolor cached entries.
					char typeName[96]{};
					float rgb[3]{};
					addr::RttiNameOf(ptr, typeName, sizeof(typeName));
					bool valid = addr::Resolve(addr::BiomeAtCell) && std::strcmp(typeName, ".?AVBGSResource@@") == 0 && e.edid.rfind("Res", 0) == 0 && rs::SafeRead(ptr + off::kResourceSurfaceColor, rgb[0]) && rs::SafeRead(ptr + off::kResourceSurfaceColor + 4, rgb[1]) && rs::SafeRead(ptr + off::kResourceSurfaceColor + 8, rgb[2]);
					for (float value : rgb) valid = valid && std::isfinite(value) && value >= 0.f && value <= 1.f;
					if (valid) {
						const auto channel = [](float value) { return static_cast<unsigned>(std::lround(value * 255.f)); };
						e.gameColor = 0xFF000000u | channel(rgb[0]) | (channel(rgb[1]) << 8) | (channel(rgb[2]) << 16);
						e.gameColorValid = true;
						if (UseGameResourceColors()) e.color = e.gameColor;
						RS_LOG_DEBUG("resource palette: %s form=%08X source=loaded-IRES-TINC field=E0 rgb=(%.9f,%.9f,%.9f)", e.edid.c_str(), fid, rgb[0], rgb[1], rgb[2]);
						RS_LOG_DEBUG("resource color bytes: %s form=%08X TINC_RGB=(%u,%u,%u) displayABGR=%08X", e.edid.c_str(), fid, channel(rgb[0]), channel(rgb[1]), channel(rgb[2]), e.gameColor);
					} else if (UseGameResourceColors()) RS_LOG_WARN("resource palette: %s form=%08X loaded IRES TINC unavailable/invalid; using override palette", e.edid.c_str(), fid);
				}
				idx = static_cast<int>(g_reg.size());
				g_regByForm[fid] = idx;
				g_reg.push_back(std::move(e));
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
			if (nv != cur) {
				++g_scanRev;
				// Empty coarse terrain affects coverage, never the drawn squares.
				// A newly scanned fine cell can still hide a coarse resource.
				if (nv || cur != kUnscanned) { ++g_resourceRev; ++g_mapRev; }
				else if (&L == &g_fine) {
					// Match GetMapView's coarse-centre test, including negative coordinates.
					const float scale = g_coarse.cell / g_fine.cell;
					const int x = static_cast<int>(std::floor(ix / scale));
					const int y = static_cast<int>(std::floor(iy / scale));
					if (ix == std::floor((x + 0.5f) * scale) && iy == std::floor((y + 0.5f) * scale)) {
						const auto coarse = g_coarse.Get(x, y);
						if (coarse && coarse != kUnscanned) ++g_mapRev;
					}
				}
			}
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
			if (moved) {   // the scan centre travelled: drop chunks left far behind (the map must not grow without bound over hours of flying), but never ones on screen
				float keep[2][4]; int nkeep = 0;
				for (int s = 0; s < 2; ++s) if (g_keepTick[s] && tnow - g_keepTick[s] < 3000) std::memcpy(keep[nkeep++], g_keepRect[s], sizeof(keep[0]));
				const int keepChunks = static_cast<int>(std::ceil(L.radius / (L.cell * 64.f))) + 2;
				if (L.EvictFar(pcx, pcy, keepChunks, keep, nkeep)) { ++g_resourceRev; ++g_mapRev; }
			}
			if (L.settling && !L.rescanning && L.passDone && L.idx >= L.offsets.size() && tnow >= L.nextRescan) { L.rescanning = true; L.passDone = false; L.idx = 0; L.changed = 0; }   // time for another look at the empty cells
			LARGE_INTEGER now;
			const int near2 = L.refreshCells * L.refreshCells;
			for (; L.idx < L.offsets.size(); ++L.idx) {
				const int ox = L.offsets[L.idx].first, oy = L.offsets[L.idx].second;
				const int ix = L.cx + ox, iy = L.cy + oy;
				if ((L.idx & (g_biomeReady ? 63 : 1023)) == 0) { QueryPerformanceCounter(&now); if (now.QuadPart > deadlineTicks) return true; }
				SampleBiome((ix + 0.5f) * L.cell, (iy + 0.5f) * L.cell);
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
					if (L.changed > 0) { L.quiet = 0; RS_LOG_DEBUG("map[%s]: %lld empty cells now hold resources (the game was still loading them)", name, L.changed); }
					else if (++L.quiet >= 2) { L.settling = false; L.settleEnd = GetTickCount(); }
				}
				if (L.settling) L.nextRescan = GetTickCount() + 8000;
				if (!L.passLogged) { L.passLogged = true; RS_LOG_DEBUG("map[%s]: first pass complete, %lld cells scanned around (%.0f, %.0f)", name, L.count, px, py); }
			}
			return false;
		}

		// Runs every frame on the game thread while a map is shown. Works in short slices and releases g_mapLock between them,
		// so the render thread (GetMapView) is never kept waiting for the whole per-frame budget.
		void MapFrame()
		{
			if (!g_ctx.valid) return;
			float px = 0, py = 0, pz = 0;
			rs::SafeRead(g_ctx.player + off::kRefLocationX, px); rs::SafeRead(g_ctx.player + off::kRefLocationX + 4, py); rs::SafeRead(g_ctx.player + off::kRefLocationX + 8, pz);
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
					ExpireBiomeRetries(GetTickCount());
					CheckBiomePath(px, py);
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
					cr = std::ceil(cr / 250.f) * 250.f;   // quantised so a changing terrain size does not rebuild (and sort) the ~76k-entry offset table every time

					g_coarse.radius = cr;
					float fx = px, fy = py;
					float want = 1000.f;
					if (g_interestOn) {   // the Surface Map is open: refine the fine scan where it looks
						float ihalf = 0;
						ReadInterest(fx, fy, ihalf);
						want = std::clamp(std::ceil(ihalf * 1.25f / 200.f) * 200.f, 1000.f, 2600.f);   // quantised so the offset table is rarely rebuilt
					}
					g_fine.radius = want;
						more = ScanLayer(g_coarse, "coarse", ccx, ccy, pz, deadline) || (!(g_interestOn && g_coarseOnly) && ScanLayer(g_fine, "fine", fx, fy, pz, deadline));   // coarse first: the whole map appears quickly; zoomed far out the fine scan is not needed
					ok = g_ctx.valid;
				}
				if (!more || !ok) break;
			}
		}

		// ---------- area sampling job ----------
		struct Pt { float x, y; bool outer; };

		// One reusable stencil per report. Sample each zone at grid resolution, with
		// bounded work even for huge overrides. Never count the inner boundary twice.
		struct AreaStencil {
			RingRange rings{};
			std::vector<Pt> pts;
			int total[2]{};

			void PreparePoints(RingRange next)
			{
				if (rings == next) return;
				rings = next;
				pts.clear();
				total[0] = total[1] = 0;
				for (int zone = 0; zone < 2; ++zone) {
					const double radius = zone ? rings.outer : rings.primary;
					if (radius <= 0) continue;
					const double inner = zone ? rings.primary : 0.;
					const double step = std::max(8., radius / 96.);
					const int n = static_cast<int>(std::floor(radius / step));
					for (int iy = -n; iy <= n; ++iy) for (int ix = -n; ix <= n; ++ix) {
						const double d2 = (ix * ix + iy * iy) * step * step;
						if (d2 > radius * radius || (zone && d2 <= inner * inner)) continue;
						pts.push_back({ float(ix * step), float(iy * step), zone != 0 });
						++total[zone];
					}
					if (zone && total[1] < 8) {
						// A very thin annulus can fall between lattice points.
						const float mid = float(0.5 * (inner + radius));
						const int count = std::max(8, int(6.2831853 * mid / step));
						for (int i = 0; i < count; ++i) {
							const float angle = 6.2831853f * i / count;
							pts.push_back({ mid * std::cos(angle), mid * std::sin(angle), true });
						}
						total[1] += count;
					}
				}
			}
		};

		struct Job
		{
			bool active = false;
			float cx = 0, cy = 0, cz = 0;
			int planetId = 0;
			std::uintptr_t mgr = 0;
			AreaStencil stencil;
			size_t idx = 0;
			// Per resource pointer: samples that hit in the inner / outer zone. A handful of entries, so a flat vector beats a node-based map.
			std::vector<std::pair<std::uintptr_t, std::array<int, 2>>> hits;
			void CountHit(std::uintptr_t r, bool outer)
			{
				for (auto& h : hits) if (h.first == r) { ++h.second[outer]; return; }
				hits.push_back({ r, {} });
				++hits.back().second[outer];
			}
		};
		Job   g_job;
		bool  g_haveResult = false;
		float g_lastCx = 0, g_lastCy = 0;
		DWORD g_lastDone = 0;

		void Publish(Snapshot&& s)
		{
			std::lock_guard g(g_lock);
			s.revision = g_latest.revision + 1;
			g_latest = std::move(s);
		}

		void Finish(Job& j)
		{
			Snapshot s;
			s.valid = true;
			s.rings = j.stencil.rings;
			struct Row { std::uintptr_t r; int c; bool outer; };
			std::vector<Row> rows;
			for (const auto& [id, counts] : j.hits)
				rows.push_back({ id, counts[0] ? counts[0] : counts[1], counts[0] == 0 });
			std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
				if (a.outer != b.outer) return !a.outer;
				return a.c != b.c ? a.c > b.c : a.r < b.r;   // ties by pointer: same order the former std::map gave
			});
			std::string key = std::to_string(s.rings.primary) + "/" + std::to_string(s.rings.outer);
			for (auto& row : rows) {
				std::uintptr_t edidPtr = 0;
				rs::SafeRead(row.r + off::kResourceEditorIdStr, edidPtr);
				const std::string edid = PoolString(edidPtr);
				ResourceLine l;
				std::string type, rarity;
				ParseEdid(edid, type, rarity, l.name);
				l.rarity = rarity.empty() ? type : (type.empty() ? rarity : rarity + " " + type);
				l.outerOnly = row.outer;
				l.richness = float(row.c) / j.stencil.total[row.outer];
				s.lines.push_back(l);
				key += (row.outer ? "outer:" : "primary:") + edid + ";";
			}
			if (key != g_lastLogged) {
				g_lastLogged = key;
				RS_LOG_INFO("area r=%.0fm around (%.0f, %.0f) planet %d: %d resources, %zu samples", s.rings.Extent(), j.cx, j.cy, j.planetId, (int)rows.size(), j.stencil.pts.size());
				for (size_t i = 0; i < rows.size(); ++i) {
					std::uint32_t fid = 0; rs::SafeRead(rows[i].r + off::kFormId, fid);
					RS_LOG_DEBUG("   %08X %s %-28s %5.1f%%", fid, rows[i].outer ? "outer" : "primary", s.lines[i].name.c_str(), s.lines[i].richness * 100.f);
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
				RS_LOG_DEBUG("status '%s': planetOfPlayer=%d currentPlanet=%d", s.status.c_str(), g_dbgPlanet, g_dbgCur);
			}
			g_haveResult = false;
			g_job.active = false;
			{ std::lock_guard lk(g_mapLock); g_ctx.valid = false; }
			{   // Same failure as the one already published: a new snapshot would only force the render thread to deep-copy it again
				std::lock_guard g(g_lock);
				if (!g_latest.valid && g_latest.status == s.status) return;
			}
			Publish(std::move(s));
		}

		// One scheduling step; call every frame on the game's main thread.
		// What the overlay currently shows decides what work is done: nothing shown = nothing scanned.
		std::atomic<bool> g_wantArea{ true };    // outpost panel visible
		std::atomic<bool> g_wantMap{ false };    // mini map or Surface Map overlay visible

		std::atomic<DWORD> g_stepTick{ 0 };   // last time the main-thread task ran

		void Step()
		{
			{   // note when the game leaves the planet surface (loading screen, fast travel), even while nothing is shown: the same check the scan makes, every 250 ms
				static DWORD s_lastWorldCheck = 0;
				const DWORD t = GetTickCount();
				std::uintptr_t G = 0;
				if (t - s_lastWorldCheck >= 250 && g_playerGlobal && rs::SafeRead(g_globalG, G) && G) {
					s_lastWorldCheck = t;
					const std::uintptr_t pl = GetPlayer();
					int pid = 0; std::uintptr_t mgr = 0; const char* why = nullptr;
					if (pl && Prepare(pl, G, &pid, &mgr, &why) != 0 && std::strcmp(why, "Engine call faulted") != 0) {
						// Cancel the old scan now. The map reset can stay pending across new panel scans.
						g_job.active = false;
						g_haveResult = false;
						std::lock_guard lk(g_mapLock);
						g_ctx.valid = false;
						g_worldGone.store(true, std::memory_order_relaxed);
					}
				}
			}
			LogScannerDiagnostics(); // remains active with views hidden, verbose-only and on game thread
			if (!g_wantArea.load(std::memory_order_relaxed)) g_job.active = false;
			if (!g_wantArea.load(std::memory_order_relaxed) && !g_wantMap.load(std::memory_order_relaxed)) { RefreshCoordinateEstimates(); return; }   // nothing is shown: do no work
			ProbeWorldspaceBiome(); // once-second identity check; successful metadata cached by cell/world/generation
			if (g_wantMap.load(std::memory_order_relaxed)) MapFrame();
			RefreshCoordinateEstimates();
			const DWORD now = GetTickCount();
			if (!g_job.active) {
				if (now - g_lastTick < 250) return;
				g_lastTick = now;
				if (!g_resourcesOk) { Fail("Unsupported game version - see OutpostResourceMap.log"); return; }
				std::uintptr_t player = GetPlayer(), G = 0;
				if (!player) { Fail("Looking for player..."); return; }
				if (!rs::SafeRead(g_globalG, G) || !G) { Fail("Waiting for world"); return; }
				float pos[3]{};
				ReadPos(player, pos);
				int planetId = 0;
				std::uintptr_t mgr = 0;
				const char* why = nullptr;
				if (Prepare(player, G, &planetId, &mgr, &why) != 0) { Fail(why); return; }
				g_lastStatus.clear();
				{ std::lock_guard lk(g_mapLock); g_ctx = { true, mgr, player, planetId }; }
				if (!g_wantArea.load(std::memory_order_relaxed)) return;   // only the maps need the context; no outpost-panel job
				const float moved = std::hypot(pos[0] - g_lastCx, pos[1] - g_lastCy);
				const RingRange rings = g_panelRings.load();
				if (rings.primary <= 0) return;
				if (rings.Extent() > 1e7f) return;
				const bool radiusChanged = rings != g_latest.rings || planetId != g_job.planetId || mgr != g_job.mgr;
				if (g_haveResult && !radiusChanged && moved < 10.0f && now - g_lastDone < 20000) return;   // resources do not move: rescan only after walking 10 m (or every 20 s)
				Job& j = g_job;
				j.active = true;
				j.cx = pos[0]; j.cy = pos[1]; j.cz = pos[2];
				j.stencil.PreparePoints(rings);
				j.planetId = planetId;
				j.mgr = mgr;
				j.idx = 0;
				j.hits.clear();
			}
			if (!g_wantArea.load(std::memory_order_relaxed) || g_job.stencil.rings != g_panelRings.load()) { g_job.active = false; return; }
			Job& j = g_job;
			std::uintptr_t buf[64];
			const double tA = QpcMs(), tEnd = tA + 0.35;   // spend at most ~0.35 ms of a frame on the scan
			for (int k = 0; j.idx < j.stencil.pts.size(); ++k, ++j.idx) {
				if ((k & 7) == 7 && QpcMs() > tEnd) break;
				const Pt& p = j.stencil.pts[j.idx];
				const int n = QueryPointRaw(j.mgr, j.cx + p.x, j.cy + p.y, j.cz, buf, 64);
				if (n < 0) { Fail("Engine call faulted"); return; }
				for (int i = 0; i < n; ++i) if (buf[i]) j.CountHit(buf[i], p.outer);
			}
			if (j.idx >= j.stencil.pts.size()) {
				j.active = false;
				Finish(j);
			}
		}

		// ---- SFSE task interface (runs on the game's main thread every frame)
		struct ITask { virtual void Run() = 0; virtual void Destroy() = 0; };
		struct TickTask : ITask
		{
			void Run() override { g_stepTick = GetTickCount(); RefreshBeaconRadius(); Step(); }
			void Destroy() override {}
		};
		TickTask g_task;
	}
	using namespace res;

	void InitWithSFSE(const void* sfse, bool registerTask)
	{
		g_base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
		if (sfse) {
			auto* i = static_cast<const rs::sfse::SFSEInterface*>(sfse);
			RS_LOG_INFO("SFSE %08X, runtime %08X", i->sfseVersion, i->runtimeVersion);
			addr::Init(i->runtimeVersion);
		} else {
			RS_LOG_WARN("no SFSE interface: cannot determine the game version");
		}
		addr::LogSelfTest();

		g_query = reinterpret_cast<QueryAtFn>(addr::Resolve(addr::QueryAt));
		g_getPlanet = reinterpret_cast<GetPlanetFn>(addr::Resolve(addr::GetPlanet));
		g_free = reinterpret_cast<FreeFn>(addr::Resolve(addr::Free));
		g_globalG = addr::Resolve(addr::GlobalG);
		g_playerGlobal = addr::Resolve(addr::PlayerPointer);

		// the player class is found by its RTTI name (survives updates); the library entry is only a cross-check / fallback
		{
			const DWORD t0 = GetTickCount();
			const std::uintptr_t byRtti = addr::FindVtableByRtti(".?AVPlayerCharacter@@");
			const std::uintptr_t byId = addr::Resolve(addr::PlayerVtable);
			g_playerVtbl = byRtti ? byRtti : byId;
			RS_LOG_DEBUG("self-test: PlayerCharacter vtable by RTTI %s (base+0x%llX), by id %s%s; %lu ms", byRtti ? "found" : "NOT found", (unsigned long long)(byRtti ? byRtti - g_base : 0),
				byId ? "found" : "missing", (byRtti && byId && byRtti != byId) ? " - DISAGREES, using RTTI" : "", GetTickCount() - t0);
		}
		g_resourcesOk = g_query && g_getPlanet && g_free && g_globalG && g_playerGlobal && g_playerVtbl;
		if (!g_resourcesOk) RS_LOG_ERROR("resources: required game functions are not available for this game version; outpost panel and maps are disabled");

		if (!registerTask) {
			g_haveTask = true;   // the caller (hot-reload stub) runs ResourcesTick every frame
			RS_LOG_INFO("resources: driven by an external tick");
		} else if (sfse) {
			auto* t = rs::sfse::TaskInterface(sfse);
			if (t && t->AddPermanentTask) {
				t->AddPermanentTask(&g_task);
				g_haveTask = true;
				RS_LOG_INFO("resources: running on main-thread task");
			}
		}
		if (!g_haveTask) {
			RS_LOG_WARN("resources: no task interface, falling back to render thread");
			RS_LOG_WARN("beacon radius: live read unavailable without game-thread task; outer -1 fallback=250m yellow");
		}
	}

	void ResourcesTick() { g_task.Run(); }

	void ResourcesStop()   // before a hot reload: free the map right away instead of waiting for the old module to unload
	{
		std::lock_guard lk(g_mapLock);
		g_fine.Clear(); g_coarse.Clear();
		g_biomes.clear(); ClearBiomeGrid(); g_playerBiome.clear(); g_biomeReady = false; g_biomeCheck = g_biomeReport = 0;
			g_reg.clear(); g_regByForm.clear(); g_regByPtr.clear();
		g_mapPlanet = 0;
	}

	void SetViewsActive(bool wantArea, bool wantMap)
	{
		g_wantArea.store(wantArea, std::memory_order_relaxed);
		g_wantMap.store(wantMap, std::memory_order_relaxed);
	}
	int MapGeneration() { return g_mapGen.load(std::memory_order_relaxed); }

	bool WorldActive() { const DWORD t = g_stepTick.load(std::memory_order_relaxed); return t != 0 && GetTickCount() - t < 1500; }

	bool GetPlayerPos(float* out3)
	{
		const std::uintptr_t p = GetPlayer();
		if (!p) return false;
		return ReadPos(p, out3);
	}

	void SetPanelRings(RingRange rings) { g_panelRings.store(rings); }

		void MapSetCoarseOnly(bool on) { g_coarseOnly = on; }

	void MapSetInterest(bool on, float cx, float cy, float half)
	{
		g_interestOn = on && half <= 5200.f;
		const unsigned s = g_interestSeq.load(std::memory_order_relaxed);
		g_interestSeq.store(s + 1, std::memory_order_relaxed);   // odd: write in progress
		std::atomic_thread_fence(std::memory_order_release);
		g_icx.store(cx, std::memory_order_relaxed); g_icy.store(cy, std::memory_order_relaxed); g_ihalf.store(half, std::memory_order_relaxed);
		g_interestSeq.store(s + 2, std::memory_order_release);
	}

	const AreaSummary& GetAreaSummary(float cx, float cy, RingRange rings)
	{
		static AreaSummary out;
		static AreaStencil stencil;
		static float lastX = NAN, lastY = NAN;
		static DWORD sampled = 0;
		static int generation = -1;
		static long long scan = -1;
		static bool palette = false;
		static bool unavailable = false;   // the last attempt found no map context: retry at the same pace as a normal refresh, not every frame
		const DWORD now = GetTickCount();
		const bool nearby = std::fabs(cx - lastX) < 0.5f && std::fabs(cy - lastY) < 0.5f;
		if (unavailable && now - sampled < 250u) return out;
		if (generation == MapGeneration() && palette == UseGameResourceColors() && rings == stencil.rings
			&& ((cx == lastX && cy == lastY && scan == g_scanRev) || now - sampled < (nearby ? 250u : 66u))) return out;

		stencil.PreparePoints(rings);
		out.rows.clear();
		out.hasOuter = false;
		out.partial = true;
		int hits[2][64]{}, scanned[2]{};
		std::lock_guard lk(g_mapLock);
		if (!g_mapPlanet || !g_ctx.valid || g_mapPlanet != g_ctx.planetId) { generation = -1; unavailable = true; sampled = now; return out; }
		unavailable = false;
		for (const auto& p : stencil.pts) {
			const float wx = cx + p.x, wy = cy + p.y;
			if (std::fabs(wx) > 1e7f || std::fabs(wy) > 1e7f) continue;
			auto sample = [&](const Layer& l) { return l.Get(int(std::floor(wx / l.cell)), int(std::floor(wy / l.cell))); };
			auto m = sample(g_fine);
			if (m == kUnscanned) m = sample(g_coarse);
			if (m == kUnscanned) continue;
			++scanned[p.outer];
			for (; m; m &= m - 1) ++hits[p.outer][std::countr_zero(m)];
		}
		out.partial = scanned[0] < stencil.total[0] || scanned[1] < stencil.total[1];
		for (size_t b = 0; b < g_reg.size(); ++b) {
			const bool outer = !hits[0][b];
			if (!hits[outer][b]) continue;
			const auto& reg = g_reg[b];
			out.rows.push_back({ reg.name, reg.rarity, reg.color, reg.rank, float(hits[outer][b]) / scanned[outer], outer });
			out.hasOuter |= outer;
		}
		std::sort(out.rows.begin(), out.rows.end(), [](const AreaEntry& a, const AreaEntry& b) {
			if (a.outerOnly != b.outerOnly) return !a.outerOnly;
			return a.rank != b.rank ? a.rank > b.rank : a.coverage > b.coverage;
		});
		scan = g_scanRev.load();
		generation = MapGeneration(); palette = UseGameResourceColors();
		lastX = cx; lastY = cy; sampled = now;
		return out;
	}

	void MapCycleFilter()
	{
		std::lock_guard lk(g_mapLock);
		const int n = static_cast<int>(g_reg.size());
		g_filter = (g_filter + 2 > n) ? -1 : g_filter + 1;
		++g_mapRev;   // the drawn squares are rebuilt only when the revision changes: without this a new filter showed after the next depth refresh (up to a second later)
	}

	bool MapSelectColor(unsigned rgb)
	{
		std::lock_guard lk(g_mapLock);
		for (int i = 0; i < static_cast<int>(g_reg.size()); ++i) {
			const RegEntry& e = g_reg[i];
			if (!e.gameColorValid) continue;
			const unsigned r = e.gameColor & 0xFF, g = (e.gameColor >> 8) & 0xFF, b = (e.gameColor >> 16) & 0xFF;   // the game colour is stored ABGR
			if (r != (rgb >> 16 & 0xFF) || g != (rgb >> 8 & 0xFF) || b != (rgb & 0xFF)) continue;
			g_filter = g_filter == i ? -1 : i;
			++g_mapRev;
			return true;
		}
		return false;
	}

	long long MapRevision()
	{
		// Apply F5 before the Surface Map decides whether to reuse its geometry.
		if (g_paletteDirty.load()) { std::lock_guard lk(g_mapLock); ApplyPaletteChange(); }
		return g_mapRev.load(std::memory_order_relaxed);
	}

	void GetMapView(MapView& out, float half, float panX, float panY, float mapPx, const float* clip, bool wantCells, bool coarseOnly, bool mini)
	{
		// Reuse the caller's storage. A status-only refresh leaves its visible
		// cells intact so a new depth image can reproject the same data.
		out.valid = false;
		out.filterName.clear();
		std::lock_guard lk(g_mapLock);
		ApplyPaletteChange();
		if (!g_ctx.valid || !g_mapPlanet || g_mapPlanet != g_ctx.planetId) return;
		float ppos[3]{}, yaw = 0;
		ReadPos(g_ctx.player, ppos);
		const float px = ppos[0], py = ppos[1];
		rs::SafeRead(g_ctx.player + off::kRefAngleZ, yaw);   // rotation z sits just before the position (x,y,z at +0x8C): radians, 0 = north, clockwise
		if (!std::isfinite(yaw) || std::fabs(yaw) > 7.f) yaw = 0.f;
		out.valid = true;
		out.heading = yaw;
		out.playerBiome = g_playerBiome;
		out.filter = g_filter;
		out.scanning = g_coarse.idx < g_coarse.offsets.size() || g_fine.idx < g_fine.offsets.size();
		if (g_filter >= 0 && g_filter < static_cast<int>(g_reg.size())) out.filterName = g_reg[g_filter].name;
		const float mx = px + panX, my = py + panY;       // map centre in world metres
		if (!std::isfinite(mx) || !std::isfinite(my) || std::fabs(mx) > 1e7f || std::fabs(my) > 1e7f) { out.valid = false; return; }
		g_viewGX = BiomeGrid(mx);
		g_viewGY = BiomeGrid(my);
		{
			const int s = mini ? 0 : 1;
			g_keepRect[s][0] = mx - half; g_keepRect[s][1] = my - half; g_keepRect[s][2] = mx + half; g_keepRect[s][3] = my + half;
			g_keepTick[s] = GetTickCount() | 1;   // never 0: 0 means "no view yet"
		}
		// A turn changes only the mini map transform. Keep the same visible cells.
		if (wantCells && out.generation == MapGeneration() && mini
			&& out.revision == g_mapRev.load() && out.centerX == mx && out.centerY == my
			&& out.half == half && out.pixels == mapPx && out.mini) wantCells = false;
		if (wantCells) {
			out.mini = mini;
			out.generation = MapGeneration(); out.revision = g_mapRev.load();
			out.centerX = mx; out.centerY = my; out.half = half; out.pixels = mapPx;
			out.cells.clear(); out.biomeCells.clear(); out.swatches.clear();
			++out.cellVersion;
		}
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
			L.ForEachCell(
				[&](int ccx, int ccy, const Chunk&) {
					const float x0 = ccx * span, y0 = ccy * span;
					return !(x0 > mx + half || x0 + span < mx - half || y0 > my + half || y0 + span < my - half);
				},
				[&](int ix, int iy, std::uint64_t m) {
					if (stride > 1 && ((ix % stride + stride) % stride || (iy % stride + stride) % stride)) return;
					const float wx = ix * L.cell, wy = iy * L.cell;
					if (wx > mx + half || wx + L.cell < mx - half || wy > my + half || wy + L.cell < my - half) return;
					if (clip && (wx + L.cell * 0.5f < clip[0] || wx + L.cell * 0.5f > clip[2] || wy + L.cell * 0.5f < clip[1] || wy + L.cell * 0.5f > clip[3])) return;
					const unsigned col = colorCached(m);
					if (col == 1) return;   // filtered out
					if (hiddenBy && hiddenBy->Get(static_cast<int>(std::floor((wx + L.cell * 0.5f) / hiddenBy->cell)), static_cast<int>(std::floor((wy + L.cell * 0.5f) / hiddenBy->cell))) != kUnscanned) return;   // the fine layer covers this spot
					out.cells.push_back({ wx - mx, wy - my, L.cell * stride, col });
				});
		};
		if (wantCells) {
			emit(g_coarse, coarseOnly ? nullptr : &g_fine);
			if (!coarseOnly) emit(g_fine, nullptr);
		}

		// Biome membership is sampled once per native 100m grid cell in the existing resource pass.
		if (wantCells && BiomeOverlayEnabled()) {
			const float minX = clip ? std::max(mx - half, clip[0]) : mx - half;
			const float maxX = clip ? std::min(mx + half, clip[2]) : mx + half;
			const float minY = clip ? std::max(my - half, clip[1]) : my - half;
			const float maxY = clip ? std::min(my + half, clip[3]) : my + half;
			// Probe visible grid keys, not every accumulated membership entry on each frame.
			if (minX <= maxX && minY <= maxY) for (int gx = BiomeGrid(minX) - 1; gx <= BiomeGrid(maxX); ++gx) {
				for (int gy = BiomeGrid(minY) - 1; gy <= BiomeGrid(maxY); ++gy) {
					const auto& cell = BiomeSlot(gx, gy);
					if (!cell.id || cell.x != gx || cell.y != gy) continue;
					const float wx = gx * 100.f, wy = gy * 100.f;
					if (wx + 100.f < minX || wy + 100.f < minY) continue;
					const auto entry = g_biomes.find(cell.id);
					if (entry == g_biomes.end()) continue;
					out.biomeCells.push_back({ wx - mx, wy - my, 100.f, entry->second.color, cell.id });
					if (!out.mini && std::none_of(out.swatches.begin(), out.swatches.end(), [&](const auto& b) { return b.id == cell.id; }))
						out.swatches.push_back({ cell.id, entry->second.color | 0xff000000u, entry->second.name });
				}
			}
		}

		// legend: nearest known cell for each resource; recomputed at most every 2 s, and only if a cell changed or the player moved
		static DWORD lastLegend = 0;
		static long long lastCount = -1;
		static float lastLx = 1e30f, lastLy = 1e30f;
		static std::vector<MapLegendEntry> cachedLegend;
		const DWORD now = GetTickCount();
		const long long cnt = g_resourceRev; // palette, biome and empty-cell changes do not affect distances
		const bool legendMoved = (px - lastLx) * (px - lastLx) + (py - lastLy) * (py - lastLy) > 25.f;
		static int legendGeneration = -1;
		if (legendGeneration != MapGeneration() || cachedLegend.size() != g_reg.size() || (now - lastLegend > 2000 && (cnt != lastCount || legendMoved))) {
			++g_legendRev;
			legendGeneration = MapGeneration();
			lastLegend = now; lastCount = cnt; lastLx = px; lastLy = py;
			cachedLegend.assign(g_reg.size(), MapLegendEntry{});
			float nd2[64], ndx[64], ndy[64];
			for (size_t r = 0; r < g_reg.size(); ++r) {
				cachedLegend[r].name = g_reg[r].name; cachedLegend[r].rarity = g_reg[r].rarity.empty() ? g_reg[r].type : g_reg[r].rarity + " " + g_reg[r].type;
				cachedLegend[r].color = g_reg[r].color; cachedLegend[r].rank = g_reg[r].rank; cachedLegend[r].nearest = -1.f;
				nd2[r] = 3.0e38f; ndx[r] = ndy[r] = 0.f;
			}
			for (const Layer* L : { &g_fine, &g_coarse }) {   // fine and coarse cells may overlap; the nearest of either counts
				const float span = L->cell * 64.f;
				L->ForEachCell(
					[&](int ccx, int ccy, const Chunk& ch) {   // skip a chunk that cannot beat the nearest cell found so far for any resource it holds
						const float x0 = ccx * span, y0 = ccy * span;
						const float ddx = std::max({ x0 - px, 0.f, px - (x0 + span) }), ddy = std::max({ y0 - py, 0.f, py - (y0 + span) });
						const float chunkMin2 = ddx * ddx + ddy * ddy;
						for (std::uint64_t a = ch.any; a; a &= a - 1) {
							const int r = static_cast<int>(std::countr_zero(a));
							if (r < static_cast<int>(g_reg.size()) && chunkMin2 < nd2[r]) return true;
						}
						return false;
					},
					[&](int ix, int iy, std::uint64_t m) {
						const float dx = (ix + 0.5f) * L->cell - px, dy = (iy + 0.5f) * L->cell - py;
						const float d2 = dx * dx + dy * dy;
						while (m) {
							const int r = static_cast<int>(std::countr_zero(m));
							m &= m - 1;
							if (r >= static_cast<int>(g_reg.size())) break;
							if (d2 < nd2[r]) { nd2[r] = d2; ndx[r] = dx; ndy[r] = dy; }
						}
					});
			}
			for (size_t r = 0; r < g_reg.size(); ++r) if (nd2[r] < 3.0e38f) { cachedLegend[r].nearest = std::sqrt(nd2[r]); cachedLegend[r].bearing = std::atan2(ndx[r], ndy[r]) * 57.29578f; }
		}
		// Reuse the sorted rows until distances or swatches change.
		if (out.legendRevision != g_legendRev || out.legend.size() != cachedLegend.size()) {
			out.legend = cachedLegend;
			for (size_t i = 0; i < out.legend.size(); ++i) out.legend[i].color = g_reg[i].color;
			std::sort(out.legend.begin(), out.legend.end(), [](const auto& a, const auto& b) {
				return a.rank != b.rank ? a.rank > b.rank : a.name < b.name;
			});
			out.legendRevision = g_legendRev;
		}
	}

	void Update(Snapshot& out)
	{
		if (!g_haveTask) Step();
		std::lock_guard g(g_lock);
		if (out.revision != g_latest.revision) out = g_latest;
		if (!out.valid && out.status.empty()) out.status = "Starting...";
	}
}
