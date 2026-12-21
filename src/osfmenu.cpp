// OSF Settings page, registered as a "runtime provider": we hand OSF the page definition and the current values, and it hands every
// edit back to SaveValues. Key bindings are written to controls.ini there; view settings are applied on the render thread (which owns
// them) and reach settings.ini the usual way. Without OSF Settings nothing here does anything.
#include "osfmenu.h"
#include "osf_api.h"
#include "keybinds.h"
#include "log.h"
#include "overlay_internal.h"

#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace rs
{
	namespace
	{
		constexpr const char* kModId = "outpostresourcemap";
		constexpr const char* kKeyPrefix = "key_";     // a controls.ini line
		constexpr const char* kViewPrefix = "view_";   // a settings.ini line
		constexpr int kUnboundVk = 255;                // OSF's value for "no key"
		constexpr const char* kCustom = "Custom";      // a controller binding from controls.ini that is not in the dropdown

		using Values = std::map<std::string, std::string>;   // setting id -> value in canonical text form (see Canonical)

		enum class Type { Flag, Int, Float, Key, Pad, Choice, Text };
		struct Item
		{
			const char* id;        // prefix + name of the ini line
			const char* label;
			const char* hint;
			Type type;
			const char* extra;     // Int / Float: min and max members of the definition; Choice: the options
		};
		const Item kItems[] = {
			{ "key_panel", "Outpost Resources Panel", "Shows or hides the panel listing the resources an outpost beacon placed where you stand could extract, and how much of the area each covers.", Type::Key, "" },
			{ "key_miniMap", "Mini Map", "Shows or hides the mini map of nearby resources, with a legend of the nearest of each.", Type::Key, "" },
			{ "key_zoomIn", "Mini Map Zoom In", "Shows a smaller area on the mini map, in 50 m steps down to 50 m.", Type::Key, "" },
			{ "key_zoomOut", "Mini Map Zoom Out", "Shows a larger area on the mini map, in 50 m steps up to 600 m.", Type::Key, "" },
			{ "key_surface", "Show / Hide Resources (Hold)", "On the Surface Map, hold to show or hide all resource squares. Uses the Outpost Resources Panel key until you set it. It may be the same key as Cycle Resources: then tap cycles and hold shows or hides.", Type::Key, "" },
			{ "key_surface_cycle", "Cycle Resources", "Shows one resource at a time on the Surface Map.", Type::Key, "" },
			{ "key_surface_biomeOverlay", "Biome Tint", "Turns the biome tint on or off while the Surface Map is open.", Type::Key, "" },
			{ "key_surface_resourceColors", "Color Palette", "Switches resource colors while the Surface Map is open.", Type::Key, "" },
			{ "key_planet_cycle", "Cycle Resources", "Shows one resource at a time on the planet map.", Type::Key, "" },
			{ "key_hold_ms", "Hold Time (ms)", "How long to hold Show / Hide Resources, from 150 to 3000 milliseconds.", Type::Int, "\"min\":150,\"max\":3000" },
			{ "key_coordinates", "Latitude / Longitude", "Shows or hides the estimated latitude and longitude on the Surface Map. XYZ is always shown.", Type::Key, "" },
			{ "key_cycleResource", "Cycle Resources", "Shows one resource at a time. Each press moves to the next, and after the last one all are shown again.", Type::Key, "" },
#ifdef RS_DEV_BUILD
			{ "key_logWindow", "Log Window", "Shows or hides a window with the newest log lines. Developer builds only.", Type::Key, "" },
			{ "key_reload", "Hot Reload", "Reloads the newest build of the mod without restarting the game. Developer builds only.", Type::Key, "" },
#endif
			{ "key_biomeOverlay", "Biome Tint", "Turns the biome tint on or off on the mini map and the Surface Map.", Type::Key, "" },
			{ "key_resourceColors", "Color Palette", "Switches between the game's own resource colors and this mod's colors.", Type::Key, "" },
			{ "key_pad_enabled", "Controller Bindings", "Turns all of this mod's controller buttons on or off. The keyboard is not affected.", Type::Flag, "" },
			{ "key_pad_labels", "PlayStation Button Names", "Names buttons L1, R1, L2 and R2 in the on-screen hints, for PlayStation controllers.", Type::Flag, "" },
			{ "key_pad_require_scanner", "Only While the Scanner Is Open", "When on, the gameplay buttons work only while the scanner is open. The triggers also fire your weapons, so leaving this on is recommended.", Type::Flag, "" },
			{ "key_pad_panel", "Outpost Resources Panel", "Shows or hides the panel listing the resources an outpost beacon placed where you stand could extract.", Type::Pad, "" },
			{ "key_pad_miniMap", "Mini Map", "Shows or hides the mini map of nearby resources.", Type::Pad, "" },
			{ "key_pad_zoomIn", "Mini Map Zoom In", "Shows a smaller area on the mini map, in 50 m steps down to 50 m.", Type::Pad, "" },
			{ "key_pad_zoomOut", "Mini Map Zoom Out", "Shows a larger area on the mini map, in 50 m steps up to 600 m.", Type::Pad, "" },
			{ "key_pad_surface", "Show / Hide Resources (Hold)", "On the Surface Map, hold to show or hide all resource squares. It may be the same button as Cycle Resources: then tap cycles and hold shows or hides.", Type::Pad, "" },
			{ "key_pad_surface_cycle", "Cycle Resources", "Shows one resource at a time on the Surface Map.", Type::Pad, "" },
			{ "key_pad_surface_biomeOverlay", "Biome Tint", "Turns the biome tint on or off while the Surface Map is open.", Type::Pad, "" },
			{ "key_pad_surface_resourceColors", "Color Palette", "Switches resource colors while the Surface Map is open.", Type::Pad, "" },
			{ "key_pad_planet_cycle", "Cycle Resources", "Shows one resource at a time on the planet map.", Type::Pad, "" },
			{ "key_pad_biomeOverlay", "Biome Tint", "Turns the biome tint on or off on the mini map and the Surface Map. Not bound by default.", Type::Pad, "" },
			{ "key_pad_coordinates", "Latitude / Longitude", "Shows or hides the estimated latitude and longitude on the Surface Map. Not bound by default.", Type::Pad, "" },
			{ "key_pad_resourceColors", "Color Palette", "Switches between the game's own resource colors and this mod's colors. Not bound by default.", Type::Pad, "" },
			{ "key_pad_hold_ms", "Hold Time (ms)", "How long to hold Show / Hide Resources, from 150 to 3000 milliseconds.", Type::Int, "\"min\":150,\"max\":3000" },
			{ "key_pad_cycle", "Cycle Resources", "Shows one resource at a time in gameplay, while the scanner is open.", Type::Pad, "" },
			{ "view_UseGameResourceColors", "Game Resource Colors", "Draws resources in the game's own colors. Turn off to use this mod's colors.", Type::Flag, "" },
			{ "view_biomeOverlay", "Biome Tint", "Tints the mini map and the Surface Map by biome.", Type::Flag, "" },
			{ "view_mapCoordinates", "Latitude / Longitude on the Surface Map", "Shows estimated latitude and longitude for you and the selected point. They are estimates, not the game's own figures.", Type::Flag, "" },
			{ "view_coordinateFormat", "Coordinate Format", "Shows latitude and longitude in radians, or in degrees, minutes and seconds (DMS).", Type::Choice, "{\"radians\":\"Radians\",\"dms\":\"DMS\"}" },
			{ "view_fontSize", "Text Size (Pixels)", "Size of the text in this mod's panels (default 13). Panels grow with it; the mini map square keeps its size. Raise it for a large TV.", Type::Float, "\"min\":1" },
			{ "view_miniMapInnerRing", "Mini Map Inner Ring (m)", "Radius of the first ring on the mini map. It also sets an area in the Outpost Resources Panel. 0 hides it, -1 uses the outpost radius.", Type::Float, "\"min\":-1,\"max\":10000000" },
			{ "view_miniMapOuterRing", "Mini Map Outer Ring (m)", "Radius of the second ring on the mini map. It also sets an area in the Outpost Resources Panel. 0 hides it, -1 uses the outpost radius.", Type::Float, "\"min\":-1,\"max\":10000000" },
			{ "view_overlayInnerRing", "Surface Map Inner Ring (m)", "Radius of the first ring around the selected point on the Surface Map. 0 hides it, -1 uses the outpost radius.", Type::Float, "\"min\":-1,\"max\":10000000" },
			{ "view_overlayOuterRing", "Surface Map Outer Ring (m)", "Radius of the second ring around the selected point on the Surface Map. 0 hides it, -1 uses the outpost radius.", Type::Float, "\"min\":-1,\"max\":10000000" },
			{ "view_ringColor", "Outpost Radius Ring Color", "Color of a ring drawn at the outpost radius: six hex digits (RRGGBB), or white, yellow, green, red, blue, cyan, magenta, orange or black.", Type::Text, "" },
			{ "view_otherRingColor", "Other Ring Color", "Color of a ring drawn at any other radius: six hex digits (RRGGBB), or white, yellow, green, red, blue, cyan, magenta, orange or black.", Type::Text, "" },
			{ "view_LogLevel", "Log Level", "How much the mod writes to its log file. Info is normal; choose Debug before reproducing a bug you want to report.", Type::Choice, "[\"Off\",\"Error\",\"Warn\",\"Info\",\"Debug\",\"Trace\"]" },
			{ "view_LogMaxSizeMB", "Log Size Limit (MB)", "When the log reaches this size it is kept as OutpostResourceMap.old.log and a new log starts.", Type::Int, "\"min\":1,\"max\":1024" },
		};
		// The headings of the page. OSF folds headings named "Tab - Part" into one sidebar section "Tab" that lists all its parts.
		struct Section { const char* name; const char* ids; };
		const Section kSections[] = {
			{ "Keyboard - Gameplay", "key_panel key_miniMap key_zoomIn key_zoomOut key_cycleResource key_biomeOverlay key_resourceColors" },
			{ "Keyboard - Surface Map", "key_surface key_hold_ms key_surface_cycle key_surface_biomeOverlay key_coordinates key_surface_resourceColors" },
			{ "Keyboard - Planet Map", "key_planet_cycle" },
			{ "Controller - General", "key_pad_enabled key_pad_labels" },
			{ "Controller - Gameplay", "key_pad_require_scanner key_pad_panel key_pad_miniMap key_pad_zoomIn key_pad_zoomOut key_pad_cycle key_pad_biomeOverlay key_pad_resourceColors" },
			{ "Controller - Surface Map", "key_pad_surface key_pad_hold_ms key_pad_surface_cycle key_pad_surface_biomeOverlay key_pad_coordinates key_pad_surface_resourceColors" },
			{ "Controller - Planet Map", "key_pad_planet_cycle" },
			{ "Display", "view_UseGameResourceColors view_biomeOverlay view_mapCoordinates view_coordinateFormat view_fontSize" },
			{ "Rings", "view_miniMapInnerRing view_miniMapOuterRing view_overlayInnerRing view_overlayOuterRing view_ringColor view_otherRingColor" },
			{ "Logging", "view_LogLevel view_LogMaxSizeMB" },
#ifdef RS_DEV_BUILD
			{ "Developer", "key_logWindow key_reload" },
#endif
		};
		// the view settings an in-game key can change while the game runs
		const char* const kToggles[] = { "view_UseGameResourceColors", "view_biomeOverlay", "view_mapCoordinates" };

		const char* const kPadChoices[] = { "None", "LB", "RB", "LT", "RT", "A", "B", "X", "Y", "Menu", "View", "L3", "R3",
			"D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "LB+RB", "LB+LT", "RB+RT", "LT+RT",
			"LB+A", "LB+B", "LB+X", "LB+Y", "RB+A", "RB+B", "RB+X", "RB+Y", "LB+R3", "RB+R3" };

		osf::IProviders* g_api = nullptr;
		std::uint64_t g_registration = 0;
		bool g_gaveUp = false;
		DWORD g_nextTry = 0, g_firstTry = 0, g_nextCheck = 0;

		std::mutex g_mu;   // the two below; never held while calling OSF (its Unregister waits for SaveValues)
		Values g_shown;    // what the page holds
		std::vector<std::pair<std::string, std::string>> g_pendingView;   // settings.ini lines to apply on the render thread

		bool StartsWith(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }
		const Item* Find(const std::string& id)
		{
			for (const Item& i : kItems) if (id == i.id) return &i;
			return nullptr;
		}

		// One spelling per value, so that an unchanged one compares equal whatever form OSF writes it in.
		std::string Canonical(Type type, const std::string& v)
		{
			if (type == Type::Flag) return v == "true" || v == "1" ? "1" : "0";
			if (type == Type::Int || type == Type::Float || type == Type::Key) {
				char b[32];
				std::snprintf(b, sizeof(b), "%.9g", static_cast<double>(static_cast<float>(std::strtod(v.c_str(), nullptr))));
				return b;
			}
			return v;
		}

		std::string PadChoice(const PadBind& b)
		{
			const std::string name = b.Bound() ? PadName(b, false) : "None";
			for (const char* c : kPadChoices) if (name == c) return name;
			return kCustom;
		}

		// the current value of one setting; `keys` supplies the controls.ini ones and `defaults` asks for the built-in value
		std::string ValueOf(const Item& item, const Keys& keys, bool defaults)
		{
			const std::string id = item.id;
			if (StartsWith(id, kViewPrefix)) return Canonical(item.type, ov::SettingText(id.substr(std::strlen(kViewPrefix)).c_str(), defaults));
			const std::string name = id.substr(std::strlen(kKeyPrefix));
			const PadKeys& p = keys.pad;
			if (name == "pad_enabled") return p.enabled ? "1" : "0";
			if (name == "pad_require_scanner") return p.requireScanner ? "1" : "0";
			if (name == "pad_labels") return p.playStationNames ? "1" : "0";
			if (name == "pad_hold_ms") return std::to_string(p.holdMs);
			if (name == "pad_surface_cycle") return PadChoice(p.surfaceCycle);
			if (name == "hold_ms") return std::to_string(keys.holdMs);
			if (item.type == Type::Pad) {
				static const char* const kNames[kPadBindCount] = { "pad_panel", "pad_miniMap", "pad_zoomIn", "pad_zoomOut", "pad_cycle", "pad_biomeOverlay", "pad_coordinates", "pad_resourceColors", "pad_planet_cycle", "pad_surface_biomeOverlay", "pad_surface_resourceColors", "pad_surface" };   // the order of kPadBinds
				for (int i = 0; i < kPadBindCount; ++i) if (name == kNames[i]) return PadChoice(p.*kPadBinds[i]);
			}
			const int vk = name == "surface" ? keys.surface : name == "surface_cycle" ? keys.surfaceCycle : name == "planet_cycle" ? keys.planetCycle
				: name == "surface_biomeOverlay" ? keys.surfaceBiome : name == "surface_resourceColors" ? keys.surfacePalette : name == "panel" ? keys.panel
				: name == "miniMap" ? keys.miniMap : name == "biomeOverlay" ? keys.biome : name == "coordinates" ? keys.coordinates
				: name == "resourceColors" ? keys.palette : name == "zoomIn" ? keys.zoomIn : name == "zoomOut" ? keys.zoomOut : name == "cycleResource" ? keys.cycle
#ifdef RS_DEV_BUILD
				: name == "logWindow" ? keys.logWindow : name == "reload" ? keys.reload
#endif
				: keys.cycle;
			// Esc and the mouse buttons cannot be shown by the menu: they appear unbound, and controls.ini keeps them until the key is changed here
			const bool shown = vk > 0 && vk < kUnboundVk && vk != VK_ESCAPE && vk > VK_XBUTTON2;
			return std::to_string(shown ? vk : kUnboundVk);
		}

		std::string Quote(const std::string& s)
		{
			std::string out = "\"";
			for (char c : s) {
				if (c == '"' || c == '\\') out += '\\';
				if (static_cast<unsigned char>(c) >= 0x20) out += c;
			}
			return out + '"';
		}
		std::string JsonValue(Type type, const std::string& v)
		{
			if (type == Type::Flag) return v == "1" ? "true" : "false";
			if (type == Type::Pad || type == Type::Choice || type == Type::Text) return Quote(v);
			return v;
		}

		// the page definition (with the built-in defaults, for the menu's reset) and the current values
		void Build(std::string& schema, std::string& values, Values& shown)
		{
			const Keys current = GetKeys(), builtIn{};
			schema = "{\"title\":\"Outpost Resource Map\",\"description\":\"Changes are saved to controls.ini and settings.ini.\",\"groups\":{";
			values = "{";
			for (const Section& section : kSections) {
				if (&section != kSections) schema += "],";
				schema += Quote(section.name) + ":[";
				std::istringstream ids(section.ids);
				std::string base;
				for (bool first = true; ids >> base; first = false) {
					const Item& item = *Find(base);
					const std::string id = base;
					const std::string now = ValueOf(item, current, false), def = ValueOf(item, builtIn, true);
					if (!first) schema += ",";
					const char* type = item.type == Type::Flag ? "bool" : item.type == Type::Int ? "int" : item.type == Type::Float ? "float"
						: item.type == Type::Key ? "key" : item.type == Type::Text ? "string" : "enum";
					schema += "{\"key\":" + Quote(id) + ",\"type\":\"" + type + "\",\"label\":" + Quote(item.label);
					if (*item.hint) schema += ",\"hint\":" + Quote(item.hint);
					schema += ",\"default\":" + JsonValue(item.type, def);
					if (item.type == Type::Int || item.type == Type::Float) schema += std::string(",") + item.extra;
					if (item.type == Type::Choice) schema += std::string(",\"options\":") + item.extra;
					if (item.type == Type::Pad) {
						schema += ",\"options\":{";   // value : shown name
						for (const char* c : kPadChoices) {
						if (c != kPadChoices[0]) schema += ",";
						std::string shownName = c;
						if (StartsWith(shownName, "D-pad")) shownName[2] = 'P';
						schema += Quote(c) + ":" + Quote(shownName);
					}
						if (now == kCustom) schema += "," + Quote(kCustom) + ":" + Quote(kCustom);
						schema += "}";
					}
					schema += "}";
					shown[id] = now;
					if (values.size() > 1) values += ",";
					values += Quote(id) + ":" + JsonValue(item.type, now);
			}
			}
			schema += "]}}";
			values += "}";
		}

		// reads the flat object OSF passes back: strings, numbers and booleans
		bool ParseObject(const char* p, Values& out)
		{
			auto space = [&] { while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p; };
			auto text = [&](std::string& s) {
				if (*p != '"') return false;
				for (++p; *p && *p != '"'; ++p) {
					if (*p == '\\' && p[1]) ++p;   // our ids and values are plain ASCII: \" \\ \/ are the only escapes that can matter
					s += *p;
				}
				if (*p != '"') return false;
				++p;
				return true;
			};
			space();
			if (*p++ != '{') return false;
			space();
			if (*p == '}') return true;
			for (;;) {
				std::string key, value;
				space();
				if (!text(key)) return false;
				space();
				if (*p++ != ':') return false;
				space();
				if (*p == '"') { if (!text(value)) return false; }
				else while (*p && *p != ',' && *p != '}' && *p != ' ' && *p != '\r' && *p != '\n') value += *p++;
				out[key] = value;
				space();
				if (*p == ',') { ++p; continue; }
				return *p == '}';
			}
		}

		// the value as the text of its ini line
		std::string IniText(const Item& item, const std::string& v)
		{
			if (item.type == Type::Key) {
				const int vk = std::atoi(v.c_str());
				return vk > 0 && vk < kUnboundVk ? KeyName(vk) : "None";
			}
			if (!std::strcmp(item.id, "key_pad_labels")) return v == "1" ? "playstation" : "xbox";
			return v;
		}

		// Stores what differs from the page's last state. Settings changed by an in-game key since then are not in the difference, so
		// an edit of something else does not undo them.
		bool Save(const char* valuesJson)
		{
			Values edited;
			if (!valuesJson || !ParseObject(valuesJson, edited)) return false;
			std::vector<std::pair<std::string, std::string>> keys, view;
			Values changed;
			std::lock_guard lock(g_mu);
			for (const auto& [id, raw] : edited) {
				const Item* item = Find(id);
				if (!item) continue;
				const std::string value = Canonical(item->type, raw);
				const auto it = g_shown.find(id);
				if (it != g_shown.end() && it->second == value) continue;
				changed[id] = value;
				if (StartsWith(id, kViewPrefix)) {
					const std::string name = id.substr(std::strlen(kViewPrefix));
					if (!ov::ValidSetting(name.c_str(), value)) { RS_LOG_WARN("osf: \"%s\" is not a valid value for %s", value.c_str(), name.c_str()); return false; }
					view.emplace_back(name, value);
				} else if (value != kCustom) {
					keys.emplace_back(id.substr(std::strlen(kKeyPrefix)), IniText(*item, value));
				}
			}
			if (!keys.empty() && !SetKeys(keys)) return false;
			for (const auto& [id, value] : changed) g_shown[id] = value;
			g_pendingView.insert(g_pendingView.end(), view.begin(), view.end());
			return true;
		}

		bool SaveValues(const char*, const char* valuesJson, void*) noexcept
		{
			try { return Save(valuesJson); }
			catch (...) { RS_LOG_ERROR("osf: saving a menu change failed"); return false; }
		}

		void Register()
		{
			std::string schema, values;
			Values shown;
			Build(schema, values, shown);
			{ std::lock_guard lock(g_mu); g_shown = std::move(shown); }
			g_registration = 0;
			const osf::Status status = g_api->Register(kModId, schema.c_str(), values.c_str(), &SaveValues, nullptr, &g_registration);
			if (status == osf::Status::Ok) return;
			g_registration = 0;
			if (status != osf::Status::NotReady) { g_gaveUp = true; RS_LOG_WARN("osf: OSF Settings refused the page (status %u) - no menu", static_cast<unsigned>(status)); }
		}

		// OSF Settings loads during SFSE's plugin load, so it is there by the first frames; it is looked for during the first minute only.
		void Connect(DWORD now)
		{
			if (!g_firstTry) g_firstTry = now | 1u;
			if (now < g_nextTry) return;
			g_nextTry = now + 2000;
			if (!g_api) {
				if (const HMODULE module = GetModuleHandleW(osf::kModuleName)) {
					const auto request = reinterpret_cast<osf::AcquireFn>(GetProcAddress(module, osf::kProvidersExport));
					std::uint32_t version = 0;
					auto* api = request ? static_cast<osf::IProviders*>(request(osf::kProvidersVersion, &version)) : nullptr;
					if (api && (version >> 16) == (osf::kProvidersVersion >> 16)) g_api = api;
					else { g_gaveUp = true; RS_LOG_WARN("osf: this version of OSF Settings has no compatible provider service - no menu"); return; }
				}
			}
			if (g_api) {
				Register();
				if (g_registration) RS_LOG_INFO("osf: settings page added to OSF Settings");
			}
			if (!g_registration && now - g_firstTry > 60000) {
				g_gaveUp = true;
				if (g_api) RS_LOG_WARN("osf: OSF Settings did not become ready - no menu");
			}
		}

		void ApplyPending()
		{
			std::vector<std::pair<std::string, std::string>> pending;
			{
				// Save holds g_mu while it writes controls.ini: the render thread does not wait for that, it applies next frame
				std::unique_lock lock(g_mu, std::try_to_lock);
				if (!lock) return;
				pending.swap(g_pendingView);
			}
			for (const auto& [name, value] : pending) ov::ApplySetting(name.c_str(), value);
		}

		// A row no longer shows the current value: a binding that matches another one, or an in-game toggle. OSF keeps the values of a registered page, so it is registered anew.
		void SyncPage()
		{
			Values shown;
			{
				std::unique_lock lock(g_mu, std::try_to_lock);
				if (!lock || !g_pendingView.empty()) return;   // being saved, or not applied yet
				shown = g_shown;
			}
			const Keys keys = GetKeys();
			bool stale = false;
			for (const auto& [id, value] : shown) {
				bool watched = StartsWith(id, kKeyPrefix);
				for (const char* toggle : kToggles) watched = watched || id == toggle;
				if (watched && ValueOf(*Find(id), keys, false) != value) { stale = true; break; }
			}
			if (stale && g_api->Unregister(g_registration) == osf::Status::Ok) {
				g_registration = 0;
				ApplyPending();   // an edit saved since the check above, so the new page shows it
				g_firstTry = 0;   // if OSF is not ready now, Connect gets its full minute again
				g_nextTry = 0;
				Register();
			}
		}
	}

	void OsfMenuFrame()
	{
		const DWORD now = GetTickCount();
		if (!g_registration) {
			if (!g_gaveUp) Connect(now);
			return;
		}
		ApplyPending();
		if (now < g_nextCheck) return;
		g_nextCheck = now + 500;
		SyncPage();
	}

	bool OsfMenuStop()
	{
		if (g_registration && g_api->Unregister(g_registration) != osf::Status::Ok) return false;
		g_registration = 0;
		ApplyPending();
		return true;
	}
}
