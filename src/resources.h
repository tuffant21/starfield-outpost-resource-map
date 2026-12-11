#pragma once
#include <string>
#include <vector>

namespace rs
{
	struct ResourceLine
	{
		std::string name;       // e.g. "Iron"
		std::string rarity;     // e.g. "Common"
		float       richness{ 0 };  // 0..1 normalised, what the game would report for this spot
	};

	struct Snapshot
	{
		bool                      valid{ false };   // false => game state not available yet
		std::string               status;           // human readable diagnostic
		float                     radius{ 0 };      // metres sampled around the player
		std::vector<ResourceLine> lines;
	};

	struct MapCellOut { float x, y, size; unsigned color; };   // metres relative to map centre (south-west corner); color 1 = scanned/empty, else ABGR
	struct MapLegendEntry { std::string name, rarity; unsigned color{}; float nearest{ -1.f }; float bearing{}; int rank{}; };
	struct MapView
	{
		bool valid{ false }; std::string filterName;
		float heading{}; int filter{ -1 }; bool scanning{};
		std::vector<MapCellOut> cells; std::vector<MapLegendEntry> legend;
	};
	// half = half-width of the view in metres, pan = offset of the map centre from the player (metres), mapPx = on-screen size
	// Only cells that hold a resource are returned. clip: optional world rectangle minx,miny,maxx,maxy.
	void GetMapView(MapView& out, float half, float panX, float panY, float mapPx, const float* clip = nullptr, bool wantCells = true, bool coarseOnly = false);   // wantCells = false: only the legend and status are filled in (cheap); coarseOnly = draw the coarse (32 m) cells only
	// Changes whenever any map cell changes; lets callers reuse what they drew from the cells.
	long long MapRevision();
	struct AreaEntry { std::string name, rarity; unsigned color{}; int rank{}; float coverage{}; };
	// Resources inside a circle (world metres) from the scanned grids; `known` = fraction of the circle that has been scanned.
	void GetAreaSummary(float cx, float cy, float radius, std::vector<AreaEntry>& out, float& known);
	void MapCycleFilter();
	// Tell the scanner what part of the world is on screen so the detailed scan follows it (world metres).
	void MapSetInterest(bool on, float cx, float cy, float half);
	// Surface Map zoomed far out: the fine scan is paused (and the coarse cells are the ones drawn).
	void MapSetCoarseOnly(bool on);

	// Called from the render thread once per frame (cheap; internally throttled).
	void Update(Snapshot& out);

	bool GetPlayerPos(float* out3);
	// Changes whenever the map is cleared (new planet, or the game re-centred its coordinates after a loading screen). Anything derived from world coordinates is stale then.
	int  MapGeneration();
	// True while the game's main-thread task is running (not at the main menu / loading screens).
	bool WorldActive();
	// Tells the scanner what is on screen. With nothing shown, scanning and outpost jobs stop completely.
	void SetViewsActive(bool wantArea, bool wantMap);
	float GetRadius();
	void InitWithSFSE(const void* sfse, bool registerTask = true);
	// Per-frame work when the task is driven from outside (hot-reload build); and the stop call made before the module is unloaded.
	void ResourcesTick();
	void ResourcesStop();
}
