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
float                     pos[3]{};
		float                     radius{ 0 };      // metres sampled around pos
std::vector<ResourceLine> lines;
	};

	struct MapCellOut { float x, y, size; unsigned color; };   // metres relative to map centre (south-west corner); color 1 = scanned/empty, else ABGR
	struct MapLegendEntry { std::string name, rarity; unsigned color{}; int cells{}; float nearest{ -1.f }; float bearing{}; int rank{}; };
	struct MapView
	{
		bool valid{ false }; std::string status, filterName;
		float px{}, py{}, heading{}, view{ 250 }, centerDx{}, centerDy{}, progress{}; int filter{ -1 }; bool scanning{}; int cellsKnown{};
		std::vector<MapCellOut> cells; std::vector<MapLegendEntry> legend;
	};
	// half = half-width of the view in metres, pan = offset of the map centre from the player (metres), mapPx = on-screen size
	// onlyResources: skip empty cells (the Surface Map overlay draws nothing for them); clip: optional world rectangle minx,miny,maxx,maxy.
	void GetMapView(MapView& out, float half, float panX, float panY, float mapPx, bool onlyResources = false, const float* clip = nullptr);
	struct AreaEntry { std::string name, rarity; unsigned color{}; int rank{}; float coverage{}; };
	// Resources inside a circle (world metres) from the scanned grids; `known` = fraction of the circle that has been scanned.
	void GetAreaSummary(float cx, float cy, float radius, std::vector<AreaEntry>& out, float& known);
	void MapCycleFilter();
	// Tell the scanner what part of the world is on screen so the detailed scan follows it (world metres).
	void MapSetInterest(bool on, float cx, float cy, float half);

	// Called from the render thread once per frame (cheap; internally throttled).
	void Update(Snapshot& out);

bool GetPlayerPos(float* out3);
	int  GetPlanetId();   // planet the player is on (0 = unknown)
	// True while the game's main-thread task is running (not at the main menu / loading screens).
	bool WorldActive();
	// Tells the scanner what is on screen. With nothing shown, scanning and outpost jobs stop completely.
	void SetViewsActive(bool wantArea, bool wantMap);
	float GetRadius();
	void InitWithSFSE(const void* sfse);
}
