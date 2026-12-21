// Overlay settings: which views are open, loaded at start and saved when something changed. Moved out of overlay.cpp unchanged.
#include "overlay_internal.h"
#include "overlay.h"
#include "resources.h"
#include "log.h"

#include <cmath>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>

namespace rs::ov
{
namespace
{
	// ---- settings: which views are open, remembered in Documents\My Games\Starfield\SFSE\OutpostResourceMap\settings.ini
	// so they come back after a restart and after a hot reload. Written only when something changed; a missing or damaged file means defaults.
	// Every setting is one row of kSettingKeys (name, parse, write); the struct, the comparison and the table are the only places that list them.
	struct Settings
	{
		bool panel = false, mini = false, surface = true; float zoom = -1.f;
		float miniInner = 0.f, miniOuter = -1.f, overlayInner = 0.f, overlayOuter = -1.f;
		LogLevel logLevel = LogLevel::Info;
		int logMaxMB = 10;   // size limit of the log file, in MB
		bool gameColors = true, mapCoordinates = false, coordinateDMS = false, biome = false;
		unsigned ringRGB = 0xFFFFFF, otherRingRGB = 0xFFDC3C;   // 0xRRGGBB
		float fontSize = kDefaultFontSize;   // pixels; every panel scales with it
		bool operator==(const Settings& o) const
		{
			return panel == o.panel && mini == o.mini && surface == o.surface && std::fabs(zoom - o.zoom) < 0.01f
				&& miniInner == o.miniInner && miniOuter == o.miniOuter && overlayInner == o.overlayInner && overlayOuter == o.overlayOuter
				&& logLevel == o.logLevel && logMaxMB == o.logMaxMB && gameColors == o.gameColors && mapCoordinates == o.mapCoordinates && coordinateDMS == o.coordinateDMS && biome == o.biome
				&& ringRGB == o.ringRGB && otherRingRGB == o.otherRingRGB && fontSize == o.fontSize;
		}
	};
Settings g_savedSettings;
	Settings CurrentSettings() { return { g_panelOn, g_miniVisible, g_smEnabled, g_zoomMini, g_miniInner, g_miniOuter, g_overlayInner, g_overlayOuter, CurrentLogLevel(), LogMaxSizeMB(), UseGameResourceColors(), g_mapCoordinates, g_coordinateDMS, BiomeOverlayEnabled(), g_ringRGB, g_otherRingRGB, g_fontSize }; }
	void ApplySettings(const Settings& s)
	{
		g_panelOn = s.panel; g_miniVisible = s.mini; g_smEnabled = s.surface; g_zoomMini = s.zoom;
		g_miniInner = s.miniInner; g_miniOuter = s.miniOuter; g_overlayInner = s.overlayInner; g_overlayOuter = s.overlayOuter;
		g_mapCoordinates = s.mapCoordinates; g_coordinateDMS = s.coordinateDMS;
		g_ringRGB = s.ringRGB; g_otherRingRGB = s.otherRingRGB; g_fontSize = s.fontSize;
		SetUseGameResourceColors(s.gameColors);
		SetBiomeOverlay(s.biome);
		SetLogLevel(s.logLevel);
		SetLogMaxSizeMB(s.logMaxMB);
		SetCoordinateDisplayEnabled(g_mapCoordinates);
	}
	std::filesystem::path SettingsPath() { return DataDir() / L"settings.ini"; }

	// Reject malformed/non-finite numbers; invalid settings retain their current default/value.
	bool ParseSettingNumber(const std::string& text, float& value)
	{
		char* end = nullptr;
		const float v = std::strtof(text.c_str(), &end);
		if (end == text.c_str() || !std::isfinite(v)) return false;
		while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
		if (*end) return false;
		value = v;
		return true;
	}
	template <bool Settings::* M> bool ParseFlag(Settings& s, const std::string& v)
	{
		float f;
		if (!ParseSettingNumber(v, f) || (f != 0.f && f != 1.f)) return false;   // "10" or "1x" is not a boolean
		s.*M = f == 1.f;
		return true;
	}
	template <bool Settings::* M> void WriteFlag(std::ostream& o, const Settings& s) { o << (s.*M ? 1 : 0); }
	// LogLevel: a name (Off, Error, Warn, Info, Debug, Trace; any case) or 0-5. Invalid values keep the default (Info).
	bool g_levelKeySeen = false, g_legacyVerbose = false;
	bool ParseLogLevelSetting(Settings& s, const std::string& v)
	{
		LogLevel l;
		if (!ParseLogLevel(v.c_str(), l)) return false;
		s.logLevel = l; g_levelKeySeen = true;
		return true;
	}
	void WriteLogLevelSetting(std::ostream& o, const Settings& s) { o << LogLevelName(s.logLevel); }
	// LogMaxSizeMB: whole megabytes, 1 to 1024. Anything else keeps the default (10).
	bool ParseLogMaxSize(Settings& s, const std::string& v)
	{
		float f;
		if (!ParseSettingNumber(v, f) || f != std::floor(f) || f < 1.f || f > 1024.f) return false;
		s.logMaxMB = static_cast<int>(f);
		return true;
	}
	void WriteLogMaxSize(std::ostream& o, const Settings& s) { o << s.logMaxMB; }
	// Old VerboseLogs=1 key: read only, never written. It means Debug unless LogLevel is also present.
	bool ParseLegacyVerbose(Settings&, const std::string& v) { if (v == "1") g_legacyVerbose = true; return v == "0" || v == "1"; }
	template <float Settings::* M> bool ParseZoom(Settings& s, const std::string& v)
	{
		float z;
		if (!ParseSettingNumber(v, z) || !(z == -1.f || (z >= 50.f && z <= 600.f))) return false;
		s.*M = z;
		return true;
	}
	// Any positive finite size is accepted (no upper limit); zero, negative or non-numeric values keep the default.
	template <float Settings::* M> bool ParseFontSize(Settings& s, const std::string& v)
	{
		float f;
		if (!ParseSettingNumber(v, f) || !(f > 0.f)) return false;
		s.*M = f;
		return true;
	}
	template <float Settings::* M> bool ParseRing(Settings& s, const std::string& v)
	{
		float r;
		if (!ParseSettingNumber(v, r) || !(r == -1.f || (r >= 0.f && r <= 1e7f))) return false;
		s.*M = r;
		return true;
	}
	// A color is six hex digits (RRGGBB, optionally after # or 0x) or one of a few names. Anything else is invalid and keeps the default.
	template <unsigned Settings::* M> bool ParseColor(Settings& s, const std::string& v)
	{
		static const struct { const char* name; unsigned rgb; } kNames[] = {
			{ "white", 0xFFFFFF }, { "yellow", 0xFFDC3C }, { "green", 0x46E65A }, { "red", 0xFF4646 }, { "blue", 0x4696FF },
			{ "cyan", 0x3CE6E6 }, { "magenta", 0xE650E6 }, { "orange", 0xFF9632 }, { "black", 0x000000 } };
		std::string t;
		for (char c : v) t += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		for (const auto& n : kNames) if (t == n.name) { s.*M = n.rgb; return true; }
		if (!t.empty() && t[0] == '#') t.erase(0, 1);
		else if (t.size() > 2 && t[0] == '0' && t[1] == 'x') t.erase(0, 2);
		if (t.size() != 6 || t.find_first_not_of("0123456789abcdef") != std::string::npos) return false;
		s.*M = static_cast<unsigned>(std::strtoul(t.c_str(), nullptr, 16));
		return true;
	}
	template <unsigned Settings::* M> void WriteColor(std::ostream& o, const Settings& s)
	{
		const auto flags = o.flags();
		o << std::uppercase << std::hex << std::setw(6) << std::setfill('0') << (s.*M & 0xFFFFFF);
		o.flags(flags); o << std::setfill(' ') << std::dec;
	}
	template <float Settings::* M> void WriteFloat(std::ostream& o, const Settings& s) { o << s.*M; }
	bool ParseFormat(Settings& s, const std::string& v)
	{
		if (v == "radians") s.coordinateDMS = false;
		else if (v == "dms") s.coordinateDMS = true;
		else return false;
		return true;
	}
	void WriteFormat(std::ostream& o, const Settings& s) { o << (s.coordinateDMS ? "dms" : "radians"); }

	struct SettingKey { const char* name; bool (*parse)(Settings&, const std::string&); void (*write)(std::ostream&, const Settings&); };
	const SettingKey kSettingKeys[] = {
		{ "panel", ParseFlag<&Settings::panel>, WriteFlag<&Settings::panel> },
		{ "miniMap", ParseFlag<&Settings::mini>, WriteFlag<&Settings::mini> },
		{ "surfaceMap", ParseFlag<&Settings::surface>, WriteFlag<&Settings::surface> },
		{ "miniMapZoom", ParseZoom<&Settings::zoom>, WriteFloat<&Settings::zoom> },
		{ "miniMapInnerRing", ParseRing<&Settings::miniInner>, WriteFloat<&Settings::miniInner> },
		{ "miniMapOuterRing", ParseRing<&Settings::miniOuter>, WriteFloat<&Settings::miniOuter> },
		{ "overlayInnerRing", ParseRing<&Settings::overlayInner>, WriteFloat<&Settings::overlayInner> },
		{ "overlayOuterRing", ParseRing<&Settings::overlayOuter>, WriteFloat<&Settings::overlayOuter> },
		{ "ringColor", ParseColor<&Settings::ringRGB>, WriteColor<&Settings::ringRGB> },
		{ "otherRingColor", ParseColor<&Settings::otherRingRGB>, WriteColor<&Settings::otherRingRGB> },
		{ "LogLevel", ParseLogLevelSetting, WriteLogLevelSetting },
		{ "LogMaxSizeMB", ParseLogMaxSize, WriteLogMaxSize },
		{ "VerboseLogs", ParseLegacyVerbose, nullptr },   // legacy, read only
		{ "UseGameResourceColors", ParseFlag<&Settings::gameColors>, WriteFlag<&Settings::gameColors> },
		{ "mapCoordinates", ParseFlag<&Settings::mapCoordinates>, WriteFlag<&Settings::mapCoordinates> },
		{ "biomeOverlay", ParseFlag<&Settings::biome>, WriteFlag<&Settings::biome> },
		{ "coordinateFormat", ParseFormat, WriteFormat },
		{ "fontSize", ParseFontSize<&Settings::fontSize>, WriteFloat<&Settings::fontSize> },
	};
	bool WriteSettings(const Settings& s)
	{
		std::ofstream f(SettingsPath(), std::ios::trunc);
		if (!f) return false;
		f << std::setprecision(std::numeric_limits<float>::max_digits10);
		for (const auto& key : kSettingKeys) { if (!key.write) continue; f << key.name << '='; key.write(f, s); f << '\n'; }
		f.close();
		return static_cast<bool>(f);
	}
}

	// Migration from earlier versions. The data folder has been the same since 0.1.0, so nothing moves; this removes what old versions left in it.
	// Version 0.1.0 cached each planet's scan in planet_<id>.dat (no later version reads them). Returns how many files were removed.
	int RemoveStaleDataFiles()
	{
		int removed = 0;
		std::error_code ec;
		for (std::filesystem::directory_iterator it(DataDir(), ec), end; !ec && it != end; it.increment(ec)) {
			const std::wstring name = it->path().filename().wstring();
			if (name.size() <= 11 || name.compare(0, 7, L"planet_") != 0 || name.compare(name.size() - 4, 4, L".dat") != 0) continue;
			const std::wstring id = name.substr(7, name.size() - 11);
			if (id.find_first_not_of(L"0123456789") != std::wstring::npos) continue;   // only our own file names
			std::error_code rm;
			if (it->is_regular_file(rm) && std::filesystem::remove(it->path(), rm)) ++removed;
			else RS_LOG_WARN("migration: could not remove the old cache file %ls", name.c_str());
		}
		return removed;
	}

	namespace
	{
		const SettingKey* FindSetting(const char* name)
		{
			for (const auto& k : kSettingKeys) if (!std::strcmp(k.name, name)) return &k;
			return nullptr;
		}
	}

	std::string SettingText(const char* name, bool builtIn)
	{
		const SettingKey* key = FindSetting(name);
		if (!key || !key->write) return {};
		std::ostringstream o;
		o << std::setprecision(std::numeric_limits<float>::max_digits10);
		key->write(o, builtIn ? Settings{} : CurrentSettings());
		return o.str();
	}

	bool ValidSetting(const char* name, const std::string& value)
	{
		const SettingKey* key = FindSetting(name);
		Settings scratch;
		return key && key->parse(scratch, value);
	}

	void ApplySetting(const char* name, const std::string& value)
	{
		const SettingKey* key = FindSetting(name);
		Settings s = CurrentSettings();
		if (key && key->parse(s, value)) ApplySettings(s);
	}

	void LoadSettings()
	{
		std::error_code settingsError;
		const bool missing = !std::filesystem::exists(SettingsPath(), settingsError) && !settingsError;
		g_levelKeySeen = g_legacyVerbose = false;
		bool obsoleteKeys = false;   // keys of earlier versions found in settings.ini: rewritten once below, keeping every current value
		Settings loaded;   // defaults; a missing or invalid LogLevel means Info
		std::ifstream f(SettingsPath());
		std::string line;
		while (f && std::getline(f, line)) {
			const size_t eq = line.find('=');
			if (eq == std::string::npos) continue;
			const std::string key = line.substr(0, eq);
			std::string val = line.substr(eq + 1);
			while (!val.empty() && std::isspace(static_cast<unsigned char>(val.back()))) val.pop_back();   // CRLF files
			if (key == "log" || key == "VerboseLogs") obsoleteKeys = true;   // "log" came with 0.2.0, VerboseLogs was replaced by LogLevel
			for (const auto& k : kSettingKeys)
				if (key == k.name) { if (!k.parse(loaded, val)) RS_LOG_WARN("settings: invalid value \"%s\" for %s in settings.ini, keeping the default", val.c_str(), k.name); break; }
		}
		if (!g_levelKeySeen && g_legacyVerbose) loaded.logLevel = LogLevel::Debug;   // settings.ini from before LogLevel existed
		ApplySettings(loaded);
		g_savedSettings = CurrentSettings();
		if (missing && !WriteSettings(g_savedSettings)) RS_LOG_WARN("settings: could not create defaults");
		RS_LOG_INFO("logging: LogLevel=%s, LogMaxSizeMB=%d", LogLevelName(CurrentLogLevel()), LogMaxSizeMB());
		if (const int n = RemoveStaleDataFiles()) RS_LOG_INFO("migration: removed %d old cache file(s) from the data folder", n);
		if (obsoleteKeys && !missing) {
			if (WriteSettings(g_savedSettings)) RS_LOG_INFO("migration: settings.ini rewritten without keys of earlier versions (values kept)");
			else RS_LOG_WARN("migration: could not rewrite settings.ini, the old keys stay");
		}
	}
	void SaveSettingsIfChanged()
	{
		const Settings s = CurrentSettings();
		if (s == g_savedSettings) return;
		static bool writeFailed = false;
		static DWORD lastFailure = 0;
		const DWORD now = GetTickCount();
		if (writeFailed && now - lastFailure < 5000) return;
		if (WriteSettings(s)) { g_savedSettings = s; writeFailed = false; }
		else { if (!writeFailed) RS_LOG_WARN("settings: could not write settings.ini, will retry"); writeFailed = true; lastFailure = now; } // Keep dirty state; retry at most once per five seconds.
	}
}
