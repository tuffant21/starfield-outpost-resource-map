#pragma once
#include <string>
#include <vector>

namespace rs
{
	// Set at startup from settings.ini; applies to map cells and their legends.
	void SetUseGameResourceColors(bool enabled);
	bool UseGameResourceColors();
	void SetBiomeOverlay(bool enabled);
	bool BiomeOverlayEnabled();
	// UI menu observation only; requests a guarded game-thread diagnostic snapshot.
	void ObserveHandscanner(bool open);
	// Bounded coordinate calibration and optional diagnostics after the existing update; no new detour.
	void LogSurfaceMapMarkers(void* state);
	struct CoordinateEstimate {
		bool valid = false;
		double latitude = 0, longitude = 0; // canonical radians, estimated from native grid centers
		float xyz[3]{};
		int generation = -1;
		unsigned long sampledAt = 0;
	};
	// Render thread requests a selected point; native sampling remains on the game thread.
	void SetCoordinateDisplayEnabled(bool enabled);
	bool CoordinateSamplingNeeded();
	void RequestMapCoordinates(float x, float y, float z, bool fresh);
	void GetCoordinateEstimates(CoordinateEstimate& player, CoordinateEstimate& selected);
	// Sorted, distinct positive radii. outer == 0 means one circle.
	struct RingRange {
		float primary = 0, outer = 0;
		float Extent() const { return outer > 0 ? outer : primary; }
		bool operator==(const RingRange&) const = default;
	};
	void SetPanelRings(RingRange rings);

	struct ResourceLine
	{
		std::string name;       // e.g. "Iron"
		std::string rarity;     // e.g. "Common"
		bool outerOnly = false;
		float       richness{ 0 };  // 0..1 normalised, what the game would report for this spot
	};

	struct Snapshot
	{
		bool                      valid{ false };   // false => game state not available yet
		std::string               status;           // human readable diagnostic
		RingRange                 rings;
		unsigned long long        revision = 0;
		std::vector<ResourceLine> lines;
	};

	struct MapCellOut { float x, y, size; unsigned color; unsigned biomeId = 0; };   // metres relative to map centre (south-west corner); color 1 = scanned/empty, else ABGR
	struct MapLegendEntry { std::string name, rarity; unsigned color{}; float nearest{ -1.f }; float bearing{}; int rank{}; };
	struct BiomeSwatch { unsigned id, color; std::string name; bool visible = false; };
	struct MapView
	{
		bool valid{ false }, mini{ false }; std::string filterName;
		float heading{}; int filter{ -1 }; bool scanning{};
		std::vector<MapCellOut> cells, biomeCells; std::vector<MapLegendEntry> legend;
		std::string playerBiome;
		std::vector<BiomeSwatch> swatches;
		float centerX{}, centerY{}, half{}, pixels{};
		int generation = -1;
		long long revision = -1;
		unsigned long long cellVersion = 0;
		unsigned long long legendRevision{};
	};
	// half = half-width of the view in metres, pan = offset of the map centre from the player (metres), mapPx = on-screen size
	// Only cells that hold a resource are returned. clip: optional world rectangle minx,miny,maxx,maxy.
	void GetMapView(MapView& out, float half, float panX, float panY, float mapPx, const float* clip = nullptr, bool wantCells = true, bool coarseOnly = false, bool mini = false);   // wantCells = false: refresh status and legend, retain existing cell arrays; coarseOnly = draw the coarse (32 m) cells only
	// Tracks drawable cell, filter and palette changes within a map generation.
	long long MapRevision();
	struct AreaEntry { std::string name, rarity; unsigned color{}; int rank{}; float coverage{}; bool outerOnly{}; };
	// The selected point uses grid samples. Keep the cached result on the render thread.
	struct AreaSummary {
		std::vector<AreaEntry> rows;
		bool partial = true, hasOuter = false;
	};
	const AreaSummary& GetAreaSummary(float cx, float cy, RingRange rings);
	void MapCycleFilter();
	// Shows only the resource whose game colour is this (0xRRGGBB); the same one again shows all. False when no resource of the planet has that colour.
	bool MapSelectColor(unsigned rgb);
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
	void InitWithSFSE(const void* sfse, bool registerTask = true);
	// Per-frame work when the task is driven from outside (hot-reload build); and the stop call made before the module is unloaded.
	void ResourcesTick();
	void ResourcesStop();
}
