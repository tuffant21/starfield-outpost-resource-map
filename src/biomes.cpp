// Biome cache and sampling: which biome covers a 100 m grid cell, the colours/names of the biome records read from the game, and the
// once-a-second check that the native lookup agrees with the player's own biome. Moved out of resources.cpp unchanged.
#include "resources.h"
#include "resources_internal.h"
#include "maplayer.h"
#include "log.h"
#include "addr.h"
#include "offsets.h"
#include "saferead.h"

#include <windows.h>
#include <cmath>
#include <cstring>
#include <deque>
#include <unordered_set>

namespace rs::res
{
	std::unordered_map<std::uint32_t, BiomeEntry> g_biomes;
	std::array<BiomeCell, 256 * 256> g_biomeCells{};
	size_t g_biomeCount = 0;
	int g_viewGX = 0, g_viewGY = 0;
	std::unordered_set<std::int64_t> g_biomeRetry;
	std::deque<std::pair<std::int64_t, DWORD>> g_retryOrder;
	void ExpireBiomeRetries(DWORD now)
	{
		// Bound time under g_mapLock even after a long pause.
		for (int i = 0; i < 128 && !g_retryOrder.empty() && now - g_retryOrder.front().second >= 5000; ++i) {
			g_biomeRetry.erase(g_retryOrder.front().first);
			g_retryOrder.pop_front();
		}
	}

	void ClearBiomeGrid()
	{
		g_biomeCells.fill({});
		g_biomeCount = 0;
		g_biomeRetry.clear();
		g_retryOrder.clear();
	}
	std::string g_playerBiome;
	bool g_biomeReady = false;
	DWORD g_biomeCheck = 0, g_biomeReport = 0;
	unsigned g_biomeQueries = 0, g_biomeHits = 0, g_biomeFailures = 0;

	// Native callers 9788F0/9A961F pass a plain pair of signed grid coordinates.
	// Main-thread only. No fabricated CELL/reference objects or player movement.
	std::uint32_t BiomeAtGrid(std::uintptr_t world, int x, int y)
	{
		const auto fn = addr::Resolve(addr::BiomeAtCell);
		if (!g_haveTask || !fn || !world) return 0;
		const int xy[2] = { x, y };
		__try { return reinterpret_cast<std::uint32_t (*)(void*, const int*)>(fn)(reinterpret_cast<void*>(world), xy); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
	}

	const BiomeEntry* CacheBiome(std::uint32_t id)
	{
		if (!id || !addr::Resolve(addr::BiomeAtCell)) return nullptr;
		auto found = g_biomes.find(id);
		if (found != g_biomes.end()) return &found->second;
		const auto form = GuardedFormLookup(id);
		char type[96]{}; std::uint32_t actual = 0, colors[4]{};
		if (!form || !rs::SafeRead(form + off::kFormId, actual) || actual != id
			|| !addr::RttiNameOf(form, type, sizeof(type)) || std::strcmp(type, ".?AVBGSBiome@@") != 0) return nullptr;
		if (!rs::SafeRead(form + off::kBiomeColor, colors[0])) return nullptr;
		const bool rockRead = rs::SafeRead(form + off::kBiomeRockTint, colors[1]);
		const bool surface1Read = rs::SafeRead(form + off::kBiomeSurface1, colors[2]);
		const bool surface2Read = rs::SafeRead(form + off::kBiomeSurface2, colors[3]);
		BiomeEntry e;
		ReadBiomeNames(form, e.name, e.editor);
		if (e.name.empty()) e.name = e.editor.empty() ? "Unknown biome" : e.editor;
		// Compare RGB only: native alpha does not distinguish our fixed-25% tints.
		// Existing assignments never change as more biomes are encountered in this worldcell.
		auto collisionWith = [&](unsigned rgb) {
			std::uint32_t first = 0;
			for (const auto& [otherId, entry] : g_biomes)
				if (entry.rgb == rgb && (!first || otherId < first)) first = otherId;
			return first;
		};
		unsigned c = colors[0];
		const char* selected = "CNAM-main";
		const char* reason = "main-nonblack";
		if ((c & 0x00FFFFFFu) == 0) {
			if (surface1Read) { c = colors[2]; selected = "BMC1-surface1"; reason = "main-black"; }
			else reason = "main-black-surface1-unreadable";
		}
		const auto initialCollision = collisionWith(c & 0x00FFFFFFu);
		if (initialCollision) {
			if (rockRead) { c = colors[1]; selected = "BMC3-rockTint"; reason = "chosen-rgb-collision"; }
			else reason = "chosen-rgb-collision-rockTint-unreadable";
		}
		const auto remainingCollision = collisionWith(c & 0x00FFFFFFu);
		e.rgb = c & 0x00FFFFFFu;
		// File/native uint32 is AARRGGBB (bytes BGRA); ImGui needs AABBGGRR.
		e.color = 0x40000000u | ((c >> 16) & 255u) | (c & 0xFF00u) | ((c & 255u) << 16);
		RS_LOG_DEBUG("biome record: form=%08X ptr=%p name='%s' editor='%s' CNAM=%08X BMC3=%08X BMC1=%08X BMC2=%08X tintRGB=(%u,%u,%u) opacity=25%% source=loaded-BIOM generation=%d", id, reinterpret_cast<void*>(form), e.name.c_str(), e.editor.c_str(), colors[0], colors[1], colors[2], colors[3], (c >> 16) & 255, (c >> 8) & 255, c & 255, MapGeneration());
		RS_LOG_DEBUG("biome tint selection: form=%08X selected=%s reason=%s rgb=%06X initialCollision=%08X unresolvedCollision=%08X reads(main,rock,surface1,surface2)=(1,%d,%d,%d) generation=%d; assignment cached until worldcell/origin reset", id, selected, reason, e.rgb, initialCollision, remainingCollision, rockRead, surface1Read, surface2Read, MapGeneration());
		return &g_biomes.emplace(id, std::move(e)).first->second;
	}

	// Native point conversion at 7BD05E..7BD0CC is floor(floatXY * 0.01f), including negative positions.
	int BiomeGrid(float metres) { return static_cast<int>(std::floor(metres * 0.01f)); }

	bool ReadPlayerBiome(std::uintptr_t player, int* planet, int* biome)
	{
		__try { return g_getPlanet && g_getPlanet(reinterpret_cast<void*>(player), planet, biome) != 0; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	void CheckBiomePath(float px, float py)
	{
		const DWORD now = GetTickCount();
		if (g_biomeCheck && now - g_biomeCheck < 1000) return;
		if (!std::isfinite(px) || !std::isfinite(py) || std::fabs(px) > 1e7f || std::fabs(py) > 1e7f) { g_biomeReady = false; return; }
		g_biomeCheck = now;
		std::uintptr_t world = 0, cell = 0, data = 0;
		int planet = 0, expected = 0, xy[2]{};
		char cellType[96]{}; std::uint8_t cellFlags = 0;
		bool ok = false;
		if (g_haveTask && addr::Resolve(addr::BiomeAtCell) && rs::SafeRead(g_globalG, world) && world
			&& rs::SafeRead(g_ctx.player + off::kRefParentCell, cell) && cell
			&& addr::RttiNameOf(cell, cellType, sizeof(cellType)) && std::strcmp(cellType, ".?AVTESObjectCELL@@") == 0
			&& rs::SafeRead(cell + off::kCellFlagsCurrent, cellFlags) && !(cellFlags & 1) && rs::SafeRead(cell + off::kCellData, data) && data
			&& rs::SafeRead(data, xy[0]) && rs::SafeRead(data + 4, xy[1])) {
			ok = ReadPlayerBiome(g_ctx.player, &planet, &expected);
		}
		const int gx = BiomeGrid(px), gy = BiomeGrid(py);
		const auto observed = ok && planet == g_ctx.planetId ? BiomeAtGrid(world, gx, gy) : 0;
		const auto* entry = ok ? CacheBiome(static_cast<std::uint32_t>(expected)) : nullptr;
		const bool ready = entry && observed == static_cast<std::uint32_t>(expected) && observed && gx == xy[0] && gy == xy[1];
		g_playerBiome = entry ? entry->name : "unavailable";
		static std::uint32_t lastExpected = 0;
		if (ready != g_biomeReady || lastExpected != static_cast<std::uint32_t>(expected) || !g_biomeReport) {
			RS_LOG_TRACE("biome path: playerXY=(%.3f,%.3f) nativeGrid=(%d,%d) parentGrid=(%d,%d) expected=%08X queried=%08X validated=%d planet=%08X generation=%d", px, py, gx, gy, xy[0], xy[1], expected, observed, ready, planet, MapGeneration());
			lastExpected = expected;
		}
		if (ready && !g_biomeReady) { // revisit existing scan positions, retain all resource and successful biome results
			for (Layer* layer : { &g_coarse, &g_fine }) { layer->idx = 0; layer->passDone = false; }
		}
		g_biomeReady = ready;
		if (!g_biomeReport || now - g_biomeReport >= 5000) {
			RS_LOG_DEBUG("biome cache: generation=%d validated=%d cells=%zu records=%zu newQueries=%u hits=%u unavailable=%u; cached membership retained across map views", MapGeneration(), ready, g_biomeCount, g_biomes.size(), g_biomeQueries, g_biomeHits, g_biomeFailures);
			g_biomeReport = now; g_biomeQueries = g_biomeHits = g_biomeFailures = 0;
		}
	}

	void SampleBiome(float x, float y)
	{
		if (!g_biomeReady) return;
		const int gx = BiomeGrid(x), gy = BiomeGrid(y);
		auto& slot = BiomeSlot(gx, gy);
		if (slot.id && slot.x == gx && slot.y == gy) { if (LogEnabled(LogLevel::Debug)) ++g_biomeHits; return; }
		if (slot.id && std::abs(slot.x - g_viewGX) <= 62 && std::abs(slot.y - g_viewGY) <= 62) return;
		const auto key = Layer::CK(gx, gy);
		if (g_biomeRetry.contains(key)) return;
		std::uintptr_t world = 0;
		const auto id = rs::SafeRead(g_globalG, world) ? BiomeAtGrid(world, gx, gy) : 0;
		if (LogEnabled(LogLevel::Debug)) ++g_biomeQueries;
		if (!CacheBiome(id)) {
			if (g_retryOrder.size() >= 16384) {
				g_biomeRetry.erase(g_retryOrder.front().first);
				g_retryOrder.pop_front();
			}
			g_biomeRetry.insert(key);
			g_retryOrder.emplace_back(key, GetTickCount());
			if (LogEnabled(LogLevel::Debug)) ++g_biomeFailures;
			return;
		}
		if (!slot.id) ++g_biomeCount;
		slot = { gx, gy, id };
		if (BiomeOverlayEnabled()) ++g_mapRev;
		// Bounded detail; aggregate counters above cover the full scan without per-sample log spam.
		if (g_biomeCount <= 16) RS_LOG_TRACE("biome sample: xy=(%.3f,%.3f) grid=(%d,%d) biome=%08X generation=%d", x, y, gx, gy, id, MapGeneration());
	}
}
