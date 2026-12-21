// Surface coordinate calibration and estimation (player and selected point), plus the marker/reference diagnostics that share its
// native calls. Moved out of resources.cpp unchanged.
#include "resources.h"
#include "resources_internal.h"
#include "log.h"
#include "addr.h"
#include "offsets.h"
#include "saferead.h"

#include <windows.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace rs
{
	using namespace res;
	static std::mutex g_coordinateLock;
	struct CoordinateRequest { float xyz[3]{}; int generation = -1; DWORD requestedAt = 0; unsigned session = 0; };
	// Native plain-value surface coordinate: face byte at0, normalized U/V doubles at8/10.
	struct SurfaceCoordinate { unsigned char face = 255, padding[7]{}; double u = NAN, v = NAN; };
	static_assert(sizeof(SurfaceCoordinate) == 24);
	struct CoordinateAnchor { double x = 0, y = 0, lat = 0, lon = 0; std::uint32_t form = 0, handle = 0; SurfaceCoordinate surface; };
	struct CoordinateCalibration {
		int generation = -1, count = 0; std::uint32_t planet = 0; std::uintptr_t world = 0; CoordinateAnchor anchors[3]{};
		unsigned checks = 0; double maxResidual = 0;
	};
	static CoordinateCalibration g_coordinateCalibration;
	static std::unordered_set<std::uint64_t> g_coordinateChecks;
	static void ObserveCoordinateAnchor(std::uint32_t form, std::uint32_t handle, const float* xyz, const double* pair);
	static CoordinateRequest g_coordinateRequest;
	static std::atomic<bool> g_pointPending{ false };
	static std::atomic<bool> g_coordinateDisplayEnabled{ false };
	void SetCoordinateDisplayEnabled(bool enabled) { g_coordinateDisplayEnabled = enabled; }
	bool CoordinateSamplingNeeded() { return g_coordinateDisplayEnabled.load(); }
	static CoordinateEstimate g_playerCoordinates, g_selectedCoordinates;
	void RefreshCoordinateEstimates();

	void RequestMapCoordinates(float x, float y, float z, bool fresh)
	{
		if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x) > 1e7f || std::fabs(y) > 1e7f) return;
		std::lock_guard lock(g_coordinateLock);
		const int generation = MapGeneration();
		const bool changed = generation != g_coordinateRequest.generation || x != g_coordinateRequest.xyz[0]
			|| y != g_coordinateRequest.xyz[1] || !(z == g_coordinateRequest.xyz[2] || (std::isnan(z) && std::isnan(g_coordinateRequest.xyz[2])));
		if (fresh) g_selectedCoordinates.valid = false;
		g_coordinateRequest = { { x, y, z }, generation, GetTickCount(), g_coordinateRequest.session + unsigned(fresh) };
		if (changed || !g_selectedCoordinates.valid) g_pointPending = true;
	}

	void GetCoordinateEstimates(CoordinateEstimate& player, CoordinateEstimate& selected)
	{
		std::lock_guard lock(g_coordinateLock);
		player = g_playerCoordinates; selected = g_selectedCoordinates;
		const auto now = GetTickCount(); const int generation = MapGeneration();
		for (auto* value : { &player, &selected })
			if (!WorldActive() || value->generation != generation || now - value->sampledAt > 2500) value->valid = false;
	}

	// POD native-call boundary: inferred from native callers 16DE577..594 and 91099D..9DF,
	// gated to independently mapped format-5 IDs. Angles are diagnostic raw A/B until axis,
	// placement-vs-reference semantics and effective precision have been checked in game.
	static bool DiagnosticReferenceAngles(std::uintptr_t ref, std::uint32_t* planet, double* pair)
	{
		const auto fn = addr::Resolve(addr::ReferencePlanetAngles);
		if (!fn || !ref) return false;
		__try {
			reinterpret_cast<void (*)(std::uint32_t*, double*, void*, void*)>(fn)(planet, pair, reinterpret_cast<void*>(ref), nullptr);
			return *planet != 0 && std::isfinite(pair[0]) && std::isfinite(pair[1]);
		} __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	static bool DiagnosticGridAngles(std::uintptr_t world, const float* xyz, double* pair)
	{
		const auto fn = addr::Resolve(addr::PointSurfaceAngles);
		if (!fn || !world) return false;
		__try {
			reinterpret_cast<void (*)(void*, double*, const float*)>(fn)(reinterpret_cast<void*>(world), pair, xyz);
			return std::isfinite(pair[0]) && std::isfinite(pair[1]);
		} __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	static bool ReadGridSurfaceCoordinate(std::uintptr_t world, int gx, int gy, SurfaceCoordinate* out)
	{
		const auto fn = addr::Resolve(addr::GridSurfaceCoordinate); unsigned char mode = 0;
		if (!world || !fn || !rs::SafeRead(world + off::kWorldSurfaceMode, mode)) return false;
		const auto context = world + (mode == 3 ? off::kWorldSurfaceContextAlt : off::kWorldSurfaceContext);
		const int xy[2] = { gx, gy };
		__try { reinterpret_cast<void (*)(void*, SurfaceCoordinate*, const void*, const int*)>(fn)(reinterpret_cast<void*>(world), out, reinterpret_cast<const void*>(context), xy); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		return out->face <= 3 && std::isfinite(out->u) && std::isfinite(out->v) && std::fabs(out->u) <= 0.500001 && std::fabs(out->v) <= 0.500001;
	}

	static bool ProjectSurfaceCoordinate(const SurfaceCoordinate* point, double* pair)
	{
		const auto fn = addr::Resolve(addr::SurfaceCoordinateAngles);
		if (!fn || point->face > 3 || !std::isfinite(point->u) || !std::isfinite(point->v)
			|| std::fabs(point->u) > 0.5 || std::fabs(point->v) > 0.5) return false;
		// Pure native projection math: no POI lookup, memory scan or coordinate quantization.
		__try { reinterpret_cast<void (*)(double*, const SurfaceCoordinate*)>(fn)(pair, point); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		return std::isfinite(pair[0]) && std::isfinite(pair[1]);
	}

	static bool FitCoordinates(const CoordinateCalibration& fit, double x, double y, double& lat, double& lon, bool& inside)
	{
		constexpr double pi = 3.1415926535897932384626433832795;
		if (fit.count != 3) return false;
		const auto& a = fit.anchors[0]; const auto& b = fit.anchors[1]; const auto& c = fit.anchors[2];
		const double det = (b.y-c.y)*(a.x-c.x) + (c.x-b.x)*(a.y-c.y);
		if (std::fabs(det) < 10000.0) return false; // at least one 100m grid-square area
		const double wa = ((b.y-c.y)*(x-c.x) + (c.x-b.x)*(y-c.y)) / det;
		const double wb = ((c.y-a.y)*(x-c.x) + (a.x-c.x)*(y-c.y)) / det;
		const double wc = 1.0-wa-wb;
		if (a.surface.face != b.surface.face || a.surface.face != c.surface.face) return false;
		SurfaceCoordinate surface;
		surface.face = a.surface.face;
		surface.u = wa*a.surface.u + wb*b.surface.u + wc*c.surface.u;
		surface.v = wa*a.surface.v + wb*b.surface.v + wc*c.surface.v;
		double pair[2] = { NAN, NAN };
		if (!ProjectSurfaceCoordinate(&surface, pair)) return false;
		lat = pair[1]; lon = std::remainder(pair[0], 2*pi);
		inside = wa >= -1e-9 && wb >= -1e-9 && wc >= -1e-9;
		return std::isfinite(lat) && std::isfinite(lon) && std::fabs(lat) <= pi*0.5;
	}

	static void ObserveCoordinateAnchor(std::uint32_t form, std::uint32_t handle, const float* xyz, const double* pair)
	{
		if (!handle || !std::isfinite(pair[0]) || !std::isfinite(pair[1])) return;
		const int gx = BiomeGrid(xyz[0]), gy = BiomeGrid(xyz[1]);
		const auto key = GridKey(gx, gy);
		const double x = (gx + 0.5)*100.0, y = (gy + 0.5)*100.0;
		std::uintptr_t world = 0; std::uint32_t planet = 0; SurfaceCoordinate surface; double projected[2] = { NAN, NAN };
		if (!rs::SafeRead(g_globalG, world) || !world || !rs::SafeRead(world + off::kWorldPlanetId, planet) || !planet || !ReadGridSurfaceCoordinate(world, gx, gy, &surface)
			|| !ProjectSurfaceCoordinate(&surface, projected)
			|| std::fabs(projected[0]-pair[0]) > 1e-9 || std::fabs(projected[1]-pair[1]) > 1e-9) {
			RS_LOG_DEBUG("coordinate calibration: rejected POI form=%08X face=%u U=%.12g V=%.12g projectedRaw=(%.9f,%.9f) referenceRaw=(%.9f,%.9f); surface/native-angle disagreement, no model anchor stored", form, unsigned(surface.face), surface.u, surface.v, projected[0], projected[1], pair[0], pair[1]); return;
		}
		std::lock_guard lock(g_coordinateLock);
		auto& fit = g_coordinateCalibration;
		if (fit.generation != MapGeneration() || fit.planet != planet || fit.world != world) { fit = {}; fit.generation = MapGeneration(); fit.planet = planet; fit.world = world; g_coordinateChecks.clear(); }
		for (int i = 0; i < fit.count; ++i) if (fit.anchors[i].x == x && fit.anchors[i].y == y) return;
		if (fit.count && surface.face != fit.anchors[0].surface.face) return; // fit one native face at a time
		if (fit.count < 3) {
			if (fit.count == 2) {
				const auto& a = fit.anchors[0]; const auto& b = fit.anchors[1];
				if (std::fabs((b.x-a.x)*(y-a.y) - (b.y-a.y)*(x-a.x)) < 10000.0) return;
			}
			fit.anchors[fit.count++] = { x, y, pair[1], pair[0], form, handle, surface };
			RS_LOG_DEBUG("coordinate calibration anchor: slot=%d form=%08X handle=%08X refXY=(%.3f,%.3f) nativeCenterXY=(%.3f,%.3f) Lat(Y)=%.9f Lon(X)=%.9f face=%u U=%.12g V=%.12g generation=%d", fit.count, form, handle, xyz[0], xyz[1], x, y, pair[1], pair[0], unsigned(surface.face), surface.u, surface.v, fit.generation);
			if (fit.count == 3) RS_LOG_DEBUG("coordinate calibration: first three non-collinear distinct POI grid centers collected; XYZ-to-native-surface affine model plus native nonlinear angular projection; awaiting independent check generation=%d", fit.generation);
			if (fit.count == 3) {
				const auto& a = fit.anchors[0]; const auto& b = fit.anchors[1]; const auto& c = fit.anchors[2];
				const double det = (b.x-a.x)*(c.y-a.y)-(b.y-a.y)*(c.x-a.x);
				const double ux = ((b.surface.u-a.surface.u)*(c.y-a.y)-(c.surface.u-a.surface.u)*(b.y-a.y))/det;
				const double uy = ((b.x-a.x)*(c.surface.u-a.surface.u)-(c.x-a.x)*(b.surface.u-a.surface.u))/det;
				const double vx = ((b.surface.v-a.surface.v)*(c.y-a.y)-(c.surface.v-a.surface.v)*(b.y-a.y))/det;
				const double vy = ((b.x-a.x)*(c.surface.v-a.surface.v)-(c.x-a.x)*(b.surface.v-a.surface.v))/det;
				RS_LOG_DEBUG("coordinate formula: face=%u U=%.12g + %.12g*X + %.12g*Y V=%.12g + %.12g*X + %.12g*Y generation=%d; then native surface-to-angle projection, planet/worldcell-specific", unsigned(a.surface.face), a.surface.u-ux*a.x-uy*a.y, ux, uy, a.surface.v-vx*a.x-vy*a.y, vx, vy, fit.generation);
			}
			return;
		}
		if (g_coordinateChecks.size() >= 64) g_coordinateChecks.clear();
		if (!g_coordinateChecks.insert(key).second) return;
		double lat = 0, lon = 0; bool inside = false;
		if (!FitCoordinates(fit, x, y, lat, lon, inside)) return;
		constexpr double pi = 3.1415926535897932384626433832795;
		const double residual = std::hypot(lat-pair[1], std::remainder(lon-pair[0], 2*pi)*std::cos(pair[1]));
		++fit.checks; fit.maxResidual = std::max(fit.maxResidual, residual);
		RS_LOG_DEBUG("coordinate calibration check: form=%08X nativeCenterXY=(%.3f,%.3f) fitLat(Y)=%.9f fitLon(X)=%.9f nativeLat(Y)=%.9f nativeLon(X)=%.9f angularResidual=%.12g maxResidual=%.12g checks=%u accepted=%d insideAnchorTriangle=%d generation=%d; 5e-7 rad acceptance threshold is not a metre-accuracy guarantee", form, x, y, lat, lon, pair[1], pair[0], residual, fit.maxResidual, fit.checks, fit.maxResidual <= 5e-7, inside, fit.generation);
	}

	// Four native readings are coordinates of 100m CELL CENTERS, not of arbitrary
	// POI XYZ sharing those cells. Native 78D660 adds 0.5 before normalizing each grid
	// axis (constant 4F046A8=0.5). Interpolate that centered lattice, not POI positions.
	void RefreshCoordinateEstimates()
	{
		constexpr double pi = 3.1415926535897932384626433832795;
		struct AngularNode { double lon, lat; };
		static std::unordered_map<std::uint64_t, AngularNode> nodes;
		static int cacheGeneration = -1, cachePlanet = 0;
		static std::uintptr_t cacheWorld = 0;
		static DWORD lastPoll = 0;
		static std::uintptr_t cachePlayer = 0;
		static bool contextReady = false;
		static std::vector<std::uint64_t> activeNodes;
		static size_t playerNodes = 0;
		if (!CoordinateSamplingNeeded()) return;
		const DWORD now = GetTickCount();
		const int generation = MapGeneration();
		const bool poll = !lastPoll || now - lastPoll >= 1000;
		// Coalesce movement to the latest point on the next game tick. A still
		// cursor only needs the normal heartbeat, as do the player and logs.
		if (!poll && !g_pointPending.load()) return;
		CoordinateRequest request; CoordinateCalibration calibration;
		{
			std::lock_guard lock(g_coordinateLock);
			request = g_coordinateRequest;
			calibration = g_coordinateCalibration;
			g_pointPending = false;
		}
		const bool wantSelected = request.generation == generation && GetTickCount() - request.requestedAt <= 2500;
		if (!poll && !wantSelected) return;
		CoordinateEstimate player, selected;
		player.generation = selected.generation = generation;
		player.sampledAt = selected.sampledAt = now;
		std::uintptr_t world = 0;
		int planet = g_ctx.planetId, biome = 0; std::uint32_t worldPlanet = 0;
		const auto ref = GetPlayer();
		const bool context = g_haveTask && g_ctx.valid && !g_worldGone.load()
			&& addr::Resolve(addr::PointSurfaceAngles) && ref && rs::SafeRead(g_globalG, world) && world
			&& rs::SafeRead(world + off::kWorldPlanetId, worldPlanet) && planet != 0 && worldPlanet == static_cast<std::uint32_t>(planet);
		const bool changedContext = cacheGeneration != generation || cachePlayer != ref || cachePlanet != planet || cacheWorld != world;
		const bool refreshPlayer = poll || changedContext;
		if (refreshPlayer) {
			lastPoll = now;
			if (changedContext) {
				nodes.clear(); cacheGeneration = generation; cachePlanet = planet; cacheWorld = world; cachePlayer = ref;
				if (context) RS_LOG_DEBUG("coordinate cache: reset generation=%d planet=%08X world=%p; native 100m center lattice", generation, planet, reinterpret_cast<void*>(world));
			}
			contextReady = context && ReadPlayerBiome(ref, &planet, &biome) && planet == g_ctx.planetId;
		}
		if (context && contextReady) {
			const bool trace = refreshPlayer && LogEnabled(LogLevel::Trace);
			unsigned newQueries = 0, cacheHits = 0;
			// The first five keys at most belong to the player. Keep those across
			// point-only updates and replace only the cursor stencil.
			activeNodes.resize(refreshPlayer ? 0 : playerNodes);
			auto nodeAt = [&](int gx, int gy, AngularNode& out) {
				const auto key = GridKey(gx, gy);
				activeNodes.push_back(key);
				const auto found = nodes.find(key);
				if (found != nodes.end()) { out = found->second; ++cacheHits; return true; }
				const float center[3] = { (gx + 0.5f) * 100.f, (gy + 0.5f) * 100.f, 0.f };
				if (BiomeGrid(center[0]) != gx || BiomeGrid(center[1]) != gy) return false;
				double raw[2] = { NAN, NAN }; ++newQueries;
				if (!DiagnosticGridAngles(world, center, raw) || std::fabs(raw[0]) > pi + 1e-9 || std::fabs(raw[1]) > pi * 0.5 + 1e-9) return false;
				out = { raw[0], raw[1] }; nodes.emplace(key, out);
				if (trace) RS_LOG_TRACE("coordinate grid node: generation=%d grid=(%d,%d) centerXY=(%.3f,%.3f) Lat(Y)=%.9f Lon(X)=%.9f source=native-center", generation, gx, gy, center[0], center[1], out.lat, out.lon);
				return true;
			};
			auto estimate = [&](const char* role, const float* xyz, CoordinateEstimate& out) {
				std::memcpy(out.xyz, xyz, sizeof(out.xyz));
				if (!std::isfinite(xyz[0]) || !std::isfinite(xyz[1]) || std::fabs(xyz[0]) > 1e7f || std::fabs(xyz[1]) > 1e7f) return;
				const double latticeX = double(xyz[0]) / 100.0 - 0.5;
				const double latticeY = double(xyz[1]) / 100.0 - 0.5;
				const int x0 = static_cast<int>(std::floor(latticeX)), y0 = static_cast<int>(std::floor(latticeY));
				const double fx = latticeX - x0, fy = latticeY - y0;
				double modelLat = 0, modelLon = 0; bool withinTriangle = false;
				if (calibration.generation == generation && calibration.planet == worldPlanet && calibration.world == world && calibration.checks > 0 && calibration.maxResidual <= 5e-7
					&& FitCoordinates(calibration, xyz[0], xyz[1], modelLat, modelLon, withinTriangle)) {
					out.latitude = modelLat; out.longitude = modelLon; out.valid = true;
					if (trace) RS_LOG_TRACE("coordinate estimate: role=%s xyz=(%.3f,%.3f,%.3f) Lat(Y)=%.9f Lon(X)=%.9f source=calibrated-native-projection checks=%u maxControlResidual=%.12g insideAnchorTriangle=%d planet=%08X generation=%d; continuous estimate, accuracy unverified away from control points", role, xyz[0], xyz[1], xyz[2], out.latitude, out.longitude, calibration.checks, calibration.maxResidual, withinTriangle, planet, generation);
					return;
				}
				AngularNode corners[4]{};
				if (!nodeAt(x0, y0, corners[0]) || !nodeAt(x0 + 1, y0, corners[1])
					|| !nodeAt(x0, y0 + 1, corners[2]) || !nodeAt(x0 + 1, y0 + 1, corners[3])) return;
				const double weights[] = { (1-fx)*(1-fy), fx*(1-fy), (1-fx)*fy, fx*fy };
				double vector[3]{};
				// Blend unit vectors: longitude wrap at +/-pi is handled without an artificial discontinuity.
				for (int i = 0; i < 4; ++i) {
					const double radius = std::cos(corners[i].lat);
					vector[0] += weights[i] * radius * std::cos(corners[i].lon);
					vector[1] += weights[i] * radius * std::sin(corners[i].lon);
					vector[2] += weights[i] * std::sin(corners[i].lat);
				}
				const double horizontal = std::hypot(vector[0], vector[1]);
				if (!std::isfinite(horizontal) || !std::isfinite(vector[2]) || std::hypot(horizontal, vector[2]) < 0.5) return;
				out.latitude = std::atan2(vector[2], horizontal);
				out.longitude = std::atan2(vector[1], vector[0]); out.valid = true;
				if (!trace) return;
				double fitLat = 0, fitLon = 0; bool inside = false;
				const bool fitAvailable = calibration.generation == generation && calibration.planet == worldPlanet && calibration.world == world && FitCoordinates(calibration, xyz[0], xyz[1], fitLat, fitLon, inside);
				const double gridLat = out.latitude, gridLon = out.longitude;
				const double fitDelta = fitAvailable ? std::hypot(fitLat-gridLat, std::remainder(fitLon-gridLon, 2*pi)*std::cos(gridLat)) : NAN;
				// Unvalidated models remain diagnostic; the checked model takes the fast path above.
				RS_LOG_TRACE("coordinate method: role=%s selected=%s fitAvailable=%d independentChecks=%u insideAnchorTriangle=%d fitVsGridRadians=%.12g fitLat(Y)=%.9f fitLon(X)=%.9f gridInterpolationLat(Y)=%.9f gridInterpolationLon(X)=%.9f generation=%d", role, "cached-grid-interpolation", fitAvailable, fitAvailable ? calibration.checks : 0u, inside, fitDelta, fitLat, fitLon, gridLat, gridLon, generation);
				AngularNode raw{};
				const auto it = nodes.find(GridKey(BiomeGrid(xyz[0]), BiomeGrid(xyz[1])));
				const bool rawValid = it != nodes.end();
				if (rawValid) raw = it->second;
				RS_LOG_TRACE("coordinate estimate: role=%s xyz=(%.3f,%.3f,%.3f) Lat(Y)=%.9f Lon(X)=%.9f nativeGridValid=%d nativeLat(Y)=%.9f nativeLon(X)=%.9f stencil=(%d,%d)..(%d,%d) weights=(%.6f,%.6f,%.6f,%.6f) planet=%08X generation=%d source=estimated-native-centers-see-coordinate-method; estimate, accuracy unverified", role, xyz[0], xyz[1], xyz[2], out.latitude, out.longitude, rawValid, raw.lat, raw.lon, x0, y0, x0+1, y0+1, weights[0], weights[1], weights[2], weights[3], planet, generation);
			};
			if (refreshPlayer) {
				float xyz[3]{};
				if (ReadPos(ref, xyz)) estimate("player", xyz, player);
				playerNodes = activeNodes.size();
			}
			if (wantSelected) estimate("cursor-or-center", request.xyz, selected);
			for (auto it = nodes.begin(); it != nodes.end();) {
				if (std::find(activeNodes.begin(), activeNodes.end(), it->first) == activeNodes.end()) it = nodes.erase(it);
				else ++it;
			}
			if (trace) RS_LOG_TRACE("coordinate cache: generation=%d nodes=%zu newQueries=%u hits=%u playerValid=%d selectedValid=%d; successful nodes reused across map views", generation, nodes.size(), newQueries, cacheHits, player.valid, selected.valid);
		} else {
			contextReady = false;
			if (poll) RS_LOG_TRACE("coordinate estimate: context unavailable generation=%d; no geographic estimate published", generation);
		}
		std::lock_guard lock(g_coordinateLock);
		if (refreshPlayer || !context) g_playerCoordinates = player;
		if (request.session == g_coordinateRequest.session) g_selectedCoordinates = selected;
	}

	static void LogReferenceAngleSample(const char* role, std::uintptr_t ref, std::uint32_t markerHandle)
	{
		std::uint32_t id = 0, planet = 0; float xyz[3]{};
		if (!ref || !rs::SafeRead(ref + off::kFormId, id)) return;
		for (int i = 0; i < 3; ++i) if (!rs::SafeRead(ref + off::kRefLocationX + 4 * i, xyz[i])) return;
		for (float value : xyz) if (!std::isfinite(value) || std::fabs(value) > 1e7f) return;
		double pair[2] = { NAN, NAN }, grid[2] = { NAN, NAN };
		const bool read = DiagnosticReferenceAngles(ref, &planet, pair);
		std::uintptr_t world = 0, cell = 0; std::uint32_t worldPlanet = 0, cellId = 0;
		rs::SafeRead(ref + off::kRefParentCell, cell); if (cell) rs::SafeRead(cell + off::kFormId, cellId);
		const bool gridRead = read && rs::SafeRead(g_globalG, world) && world && rs::SafeRead(world + off::kWorldPlanetId, worldPlanet)
			&& worldPlanet == planet && DiagnosticGridAngles(world, xyz, grid);
		if (read && gridRead && std::strncmp(role, "marker-", 7) == 0 && pair[0] == grid[0] && pair[1] == grid[1])
			ObserveCoordinateAnchor(id, markerHandle, xyz, pair);
		RS_LOG_TRACE("position angle probe: role=%s form=%08X handle=%08X cell=%08X planet=%08X xyz=(%.3f,%.3f,%.3f) referenceRead=%d rawA=%.9f rawB=%.9f candidateLat(Y)=%.9f candidateLon(X)=%.9f gridRead=%d gridA=%.9f gridB=%.9f matches100mGrid=%d generation=%d; raw doubles, axis order/POI-anchor semantics pending; not a 1m precision claim", role, id, markerHandle, cellId, planet, xyz[0], xyz[1], xyz[2], read, pair[0], pair[1], pair[1], pair[0], gridRead, grid[0], grid[1], read && gridRead && pair[0] == grid[0] && pair[1] == grid[1], MapGeneration());
	}

	// 2B6860 mirrors the engine's GetSmartPointer(handle, NiPointer&) wrapper. It
	// transfers a retained object into the output; 384600 is the same release used
	// by the wrapper for its previous output. Never treat a native handle as a FormID.
	static bool DiagnosticResolveHandle(std::uint32_t handle, std::uintptr_t* owned)
	{
		const auto lookup = addr::Resolve(addr::ResolveReferenceHandle);
		if (!handle || !lookup || !addr::Resolve(addr::ReleaseReference)) return false;
		__try { return reinterpret_cast<bool (*)(const std::uint32_t*, std::uintptr_t*)>(lookup)(&handle, owned); }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	static void DiagnosticReleaseReference(std::uintptr_t ref)
	{
		const auto release = addr::Resolve(addr::ReleaseReference);
		if (!ref || !release) return;
		__try { reinterpret_cast<void (*)(void*)>(release)(reinterpret_cast<void*>(ref)); }
		__except (EXCEPTION_EXECUTE_HANDLER) { RS_LOG_WARN("POI reference release: fault ref=%p", reinterpret_cast<void*>(ref)); }
	}

	// Validate the MSVC RTTI base list rather than guessing from derived class names.
	// Same public ABI structures used by the existing beacon property-sheet reader.
	static bool DiagnosticIsReference(std::uintptr_t ref)
	{
		__try {
			const auto vt = *reinterpret_cast<const std::uintptr_t*>(ref);
			const auto col = *reinterpret_cast<const std::uintptr_t*>(vt - 8);
			const auto* c = reinterpret_cast<const std::uint32_t*>(col);
			if (c[0] != 1 || c[1] != 0 || g_base + c[5] != col) return false;
			const auto* hierarchy = reinterpret_cast<const std::uint32_t*>(g_base + c[4]);
			if (!hierarchy[2] || hierarchy[2] > 256) return false;
			const auto* bases = reinterpret_cast<const std::uint32_t*>(g_base + hierarchy[3]);
			for (std::uint32_t i = 0; i < hierarchy[2]; ++i) {
				const auto* bd = reinterpret_cast<const std::uint32_t*>(g_base + bases[i]);
				const auto* name = reinterpret_cast<const char*>(g_base + bd[0] + 16);
				if (std::strcmp(name, ".?AVTESObjectREFR@@") == 0) return true;
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {}
		return false;
	}

	static void LogMarkerHandleReference(std::uint32_t handle, const float* markerXYZ)
	{
		if (!handle) return; // synthetic player/center marker has no native handle
		struct OwnedReference {
			std::uintptr_t ptr = 0;
			~OwnedReference() { DiagnosticReleaseReference(ptr); }
		} ref;
		const bool resolved = DiagnosticResolveHandle(handle, &ref.ptr);
		std::uint32_t formId = 0; char type[128]{};
		const bool isReference = ref.ptr && DiagnosticIsReference(ref.ptr);
		const bool identity = isReference && rs::SafeRead(ref.ptr + off::kFormId, formId) && formId
			&& GuardedFormLookup(formId) == ref.ptr;
		if (ref.ptr) addr::RttiNameOf(ref.ptr, type, sizeof(type));
		float xyz[3] = { NAN, NAN, NAN }; bool position = identity;
		for (int i = 0; i < 3 && identity; ++i)
			position = rs::SafeRead(ref.ptr + off::kRefLocationX + i * 4, xyz[i]) && std::isfinite(xyz[i]) && position;
		const float delta = position ? std::hypot(std::hypot(xyz[0] - markerXYZ[0], xyz[1] - markerXYZ[1]), xyz[2] - markerXYZ[2]) : NAN;
		RS_LOG_TRACE("POI handle resolution: handle=%08X resolved=%d ref=%p form=%08X RTTI='%s' referenceBase=%d formLookupMatch=%d xyzValid=%d markerXYZ=(%.3f,%.3f,%.3f) refXYZ=(%.3f,%.3f,%.3f) deltaMetres=%.6f generation=%d; reference retained through angle query", handle, resolved, reinterpret_cast<void*>(ref.ptr), formId, type, isReference, identity, position, markerXYZ[0], markerXYZ[1], markerXYZ[2], xyz[0], xyz[1], xyz[2], delta, MapGeneration());
		if (resolved && identity && position) LogReferenceAngleSample("marker-handle-reference", ref.ptr, handle);
	}

	void LogSurfaceMapMarkers(void* state)
	{
		if (!CoordinateSamplingNeeded() || !g_haveTask) return;
		static DWORD lastFrame = 0, lastPoll = 0;
		static int generation = -1;
		static std::uintptr_t previousState = 0;
		struct MarkerStamp { std::uint64_t hash{}; std::uint32_t handle{}; bool valid{}; };
		static std::array<MarkerStamp, 64> seen{};
		const DWORD now = GetTickCount();
		const bool reopened = !lastFrame || now - lastFrame > 500 || previousState != reinterpret_cast<std::uintptr_t>(state);
		lastFrame = now; previousState = reinterpret_cast<std::uintptr_t>(state);
		if (!reopened && lastPoll && now - lastPoll < 1000) return;   // runs every Surface Map frame: throttle before any address resolution, game read or lock
		lastPoll = now;
		if (!addr::Resolve(addr::ReferencePlanetAngles)) return;
		{
			std::uintptr_t world = 0; std::uint32_t planet = 0;
			rs::SafeRead(g_globalG, world); if (world) rs::SafeRead(world + off::kWorldPlanetId, planet);
			std::lock_guard lock(g_coordinateLock);
			if (g_coordinateCalibration.generation == MapGeneration() && g_coordinateCalibration.world == world
				&& g_coordinateCalibration.planet == planet && g_coordinateCalibration.checks > 0) return;
		}
		if (generation != MapGeneration()) { generation = MapGeneration(); seen.fill({}); }
		const auto self = reinterpret_cast<std::uintptr_t>(state);
		std::uintptr_t vt = 0, begin = 0, end = 0, capacity = 0;
		if (!self || !rs::SafeRead(self, vt) || vt != addr::Resolve(addr::SurfaceMapVtable)
			|| !rs::SafeRead(self + off::kSmMarkers, begin) || !rs::SafeRead(self + off::kSmMarkersEnd, end)
			|| !rs::SafeRead(self + off::kSmMarkersCapacity, capacity) || end < begin || capacity < end
			|| (end - begin) % 0x80 || (end - begin) / 0x80 > 4096 || (capacity - begin) / 0x80 > 8192) {
			RS_LOG_DEBUG("POI marker snapshot: state=%p rejected owner/vector layout generation=%d", state, generation); return;
		}
		const size_t count = (end - begin) / 0x80;
		const auto inspected = std::min(count, seen.size());
		std::fill(seen.begin() + inspected, seen.end(), MarkerStamp{});
		RS_LOG_DEBUG("POI marker snapshot: reopened=%d state=%p records=%zu inspected=%zu generation=%d source=SurfaceMapState+8B8; markers contain local XYZ, no verified angular fields", reopened, state, count, inspected, generation);
		const auto player = GetPlayer();
		const bool playerIdentity = player && GuardedFormLookup(0x14) == player;
		static int previousPlayerIdentity = -1;
		if (previousPlayerIdentity != int(playerIdentity) || reopened) {
			RS_LOG_DEBUG("POI identity check: playerLookupMatchesValidatedPlayer=%d generation=%d; each handle also checks reference RTTI base and numeric form lookup", playerIdentity, generation);
			previousPlayerIdentity = int(playerIdentity);
		}
		LogReferenceAngleSample("player", player, 0);
		for (size_t i = 0; i < inspected; ++i) {
			struct MarkerBytes { unsigned char data[0x80]; } snapshot{};
			if (!rs::SafeRead(begin + i * 0x80, snapshot)) { seen[i] = {}; continue; }
			const auto& raw = snapshot.data;
			float xyz[3]; std::uint32_t handle = 0;
			std::uintptr_t text[3]{};
			std::memcpy(xyz, raw, sizeof(xyz)); std::memcpy(&handle, raw + 0x40, 4);
			std::memcpy(text, raw + 0x28, sizeof(text));
			std::uint64_t hash = 14695981039346656037ull;
			for (unsigned char value : raw) { hash ^= value; hash *= 1099511628211ull; }
			auto& old = seen[i];
			if (!reopened && old.valid && old.handle == handle && old.hash == hash) continue;
			old = { hash, handle, true };
			RS_LOG_TRACE("POI marker: index=%zu handle=%08X xyz=(%.3f,%.3f,%.3f) name28='%s' name30='%s' name38='%s' kind=%u flags64-6D=%02X,%02X,%02X,%02X,%02X,%02X,%02X,%02X,%02X,%02X generation=%d", i, handle, xyz[0], xyz[1], xyz[2], PoolString(text[0]).c_str(), PoolString(text[1]).c_str(), PoolString(text[2]).c_str(), unsigned(raw[0x60]) | (unsigned(raw[0x61]) << 8), raw[0x64], raw[0x65], raw[0x66], raw[0x67], raw[0x68], raw[0x69], raw[0x6A], raw[0x6B], raw[0x6C], raw[0x6D], generation);
			LogMarkerHandleReference(handle, xyz);
			{
				std::lock_guard lock(g_coordinateLock);
				if (g_coordinateCalibration.generation == generation && g_coordinateCalibration.checks > 0) break;   // only this generation's calibration ends the scan
			}
		}
	}
}
