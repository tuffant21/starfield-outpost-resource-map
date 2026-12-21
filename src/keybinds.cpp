// Key bindings: controls.ini in the mod's data folder. One "name=key" line per action; a key is F1..F24, A..Z, 0..9, Num0..Num9, Num+ Num- Num* Num/ Num.,
// a few named keys (Insert, Home, PageUp, Up, Tab ...) or a raw virtual-key code written as 0x75. Empty or "None" turns the action off.
// The file is created when missing. Only a change made in the OSF Settings menu rewrites it, and only the changed values, so what the user edits stays.
#include "keybinds.h"
#include "log.h"

#include <windows.h>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>

namespace rs
{
	namespace
	{
		Keys g_keys;

		struct Named { const char* name; int vk; };
		const Named kNamed[] = {
			{ "Num+", VK_ADD }, { "Num-", VK_SUBTRACT }, { "Num*", VK_MULTIPLY }, { "Num/", VK_DIVIDE }, { "Num.", VK_DECIMAL },
			{ "Insert", VK_INSERT }, { "Delete", VK_DELETE }, { "Home", VK_HOME }, { "End", VK_END }, { "PageUp", VK_PRIOR }, { "PageDown", VK_NEXT },
			{ "Up", VK_UP }, { "Down", VK_DOWN }, { "Left", VK_LEFT }, { "Right", VK_RIGHT },
			{ "Tab", VK_TAB }, { "Space", VK_SPACE }, { "Backspace", VK_BACK }, { "Enter", VK_RETURN }, { "Pause", VK_PAUSE }, { "ScrollLock", VK_SCROLL },
			{ "Comma", VK_OEM_COMMA }, { "Period", VK_OEM_PERIOD }, { "Minus", VK_OEM_MINUS }, { "Equals", VK_OEM_PLUS }, { "Slash", VK_OEM_2 },
			{ "Backslash", VK_OEM_5 }, { "Semicolon", VK_OEM_1 }, { "Quote", VK_OEM_7 }, { "Tilde", VK_OEM_3 }, { "LeftBracket", VK_OEM_4 }, { "RightBracket", VK_OEM_6 },
			// alternative spellings accepted when reading (the first entry for a code above is what is shown)
			{ "NumPlus", VK_ADD }, { "NumMinus", VK_SUBTRACT }, { "NumMultiply", VK_MULTIPLY }, { "NumDivide", VK_DIVIDE }, { "NumDecimal", VK_DECIMAL },
			{ "Numpad+", VK_ADD }, { "Numpad-", VK_SUBTRACT }, { "Numpad*", VK_MULTIPLY }, { "Numpad/", VK_DIVIDE }, { "Numpad.", VK_DECIMAL },
			{ "PgUp", VK_PRIOR }, { "PgDn", VK_NEXT }, { "Return", VK_RETURN }, { "Ins", VK_INSERT }, { "Del", VK_DELETE },
		};

		std::string Lower(std::string s) { for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }
		std::string Trim(const std::string& s)
		{
			size_t a = 0, b = s.size();
			while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
			while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
			return s.substr(a, b - a);
		}

		// Name -> virtual-key code. 0 means "no key" (accepted); false means the text is not a key.
		bool ParseKey(const std::string& text, int& vk)
		{
			const std::string s = Lower(Trim(text));
			if (s.empty() || s == "none" || s == "off" || s == "disabled" || s == "unbound") { vk = 0; return true; }
			if (s.size() >= 2 && s[0] == 'f' && std::isdigit(static_cast<unsigned char>(s[1]))) {
				const int n = std::atoi(s.c_str() + 1);
				if (n >= 1 && n <= 24 && s.find_first_not_of("0123456789", 1) == std::string::npos) { vk = VK_F1 + n - 1; return true; }
			}
			if (s.size() == 1 && std::isalnum(static_cast<unsigned char>(s[0]))) { vk = std::toupper(static_cast<unsigned char>(s[0])); return true; }
			if (s.size() == 4 && s.compare(0, 3, "num") == 0 && std::isdigit(static_cast<unsigned char>(s[3]))) { vk = VK_NUMPAD0 + (s[3] - '0'); return true; }
			if (s.size() > 2 && s[0] == '0' && s[1] == 'x') {
				char* end = nullptr;
				const long v = std::strtol(s.c_str() + 2, &end, 16);
				if (end && !*end && v > 0 && v < 255) { vk = static_cast<int>(v); return true; }
				return false;
			}
			for (const Named& n : kNamed) if (s == Lower(n.name)) { vk = n.vk; return true; }
			return false;
		}

		// The one table of controller buttons (LT and RT are the triggers and handled separately from the button bits): the XInput bit, its Xbox / PlayStation name and the letter the
		// game's controller-button font draws for it. They are shown in this order. The font (measured from the game's own: "Genesis Controller  Buttons") has an icon for every letter:
		// A B C D = A B X Y, G = LB, L = RB, I = LT, N = RT, H / M = left / right stick click, O = menu, E = view; PlayStation: g m j o = L1 R1 L2 R2, a b c d = cross triangle square circle,
		// f / l = L3 / R3, e = share; T U V W = arrows left right down up.
		struct PadShown { unsigned short bit; bool lt, rt; const char* xbox; const char* ps; char xboxGlyph, psGlyph; };
		const PadShown kShown[] = {
			{ 0x0100, false, false, "LB", "L1", 'G', 'g' }, { 0x0200, false, false, "RB", "R1", 'L', 'm' },
			{ 0, true, false, "LT", "L2", 'I', 'j' }, { 0, false, true, "RT", "R2", 'N', 'o' },
			{ 0x1000, false, false, "A", "Cross", 'A', 'a' }, { 0x2000, false, false, "B", "Circle", 'B', 'd' },
			{ 0x4000, false, false, "X", "Square", 'C', 'c' }, { 0x8000, false, false, "Y", "Triangle", 'D', 'b' },
			{ 0x0010, false, false, "Menu", "Options", 'O', 'O' }, { 0x0020, false, false, "View", "Share", 'E', 'e' },
			{ 0x0040, false, false, "L3", "L3", 'H', 'f' }, { 0x0080, false, false, "R3", "R3", 'M', 'l' },
			{ 0x0001, false, false, "D-pad Up", "D-pad Up", 'W', 'W' }, { 0x0002, false, false, "D-pad Down", "D-pad Down", 'V', 'V' },
			{ 0x0004, false, false, "D-pad Left", "D-pad Left", 'T', 'T' }, { 0x0008, false, false, "D-pad Right", "D-pad Right", 'U', 'U' },
		};

		// Other spellings accepted in controls.ini (the lower case Xbox names above are accepted too), each pointing at the Xbox name of its entry.
		struct PadAlias { const char* name; const char* shown; };
		const PadAlias kPadAlias[] = {
			{ "l1", "LB" }, { "r1", "RB" }, { "l2", "LT" }, { "r2", "RT" }, { "lshoulder", "LB" }, { "rshoulder", "RB" },
			{ "start", "Menu" }, { "back", "View" }, { "select", "View" }, { "lthumb", "L3" }, { "rthumb", "R3" },
			{ "dpad_up", "D-pad Up" }, { "dpad_down", "D-pad Down" }, { "dpad_left", "D-pad Left" }, { "dpad_right", "D-pad Right" },
			{ "up", "D-pad Up" }, { "down", "D-pad Down" }, { "left", "D-pad Left" }, { "right", "D-pad Right" },
		};

		const PadShown* FindPadButton(const std::string& tok)
		{
			for (const PadShown& p : kShown) if (tok == Lower(p.xbox)) return &p;
			for (const PadAlias& a : kPadAlias) {
				if (tok != a.name) continue;
				for (const PadShown& p : kShown) if (!std::strcmp(p.xbox, a.shown)) return &p;
			}
			return nullptr;
		}

		// "LB+LT", "R3", "none": at most three buttons joined with +. False when a name is unknown (the caller keeps its default).
		bool ParsePadBind(const std::string& text, PadBind& out)
		{
			const std::string s = Lower(Trim(text));
			PadBind b;
			if (s.empty() || s == "none" || s == "off" || s == "disabled" || s == "unbound") { out = b; return true; }
			size_t pos = 0; int parts = 0;
			while (pos <= s.size()) {
				const size_t plus = s.find('+', pos);
				const std::string tok = Trim(s.substr(pos, plus == std::string::npos ? std::string::npos : plus - pos));
				const PadShown* n = FindPadButton(tok);
				if (!n || ++parts > 3) return false;
				b.buttons |= n->bit; b.lt = b.lt || n->lt; b.rt = b.rt || n->rt;
				if (plus == std::string::npos) break;
				pos = plus + 1;
			}
			out = b;
			return true;
		}

		const char* kDefaultFile =
			"; Outpost Resource Map - key bindings\n"
			"; Change a key and restart the game (or use OSF Settings, if installed, to change it in game). A key is F1..F24, A..Z, 0..9, Num0..Num9, Num+ Num- Num* Num/ Num.,\n"
			"; Insert Delete Home End PageUp PageDown Up Down Left Right Tab Space Backspace Enter, or a raw code such as 0x75.\n"
			"; Leave a key empty (or write None) to switch that action off. Delete this file to get the defaults back.\n"
			";\n"
			"; Each screen can have its own keys. Without a line here, these match the one in brackets:\n"
			";   surface (panel: held to show or hide the resources), surface_cycle and planet_cycle (cycleResource),\n"
			";   surface_biomeOverlay (biomeOverlay), surface_resourceColors (resourceColors, but F5 while that is F4)\n"
			"panel=F1\n"
			"miniMap=F2\n"
			"biomeOverlay=F3\n"
			"coordinates=F4\n"
			"resourceColors=F4\n"
			"zoomIn=Num+\n"
			"zoomOut=Num-\n"
			"cycleResource=Num.\n"
			"hold_ms=500\n"
			";\n"
			"; Controller (Xbox-style pads read through XInput). Buttons: LB RB LT RT A B X Y Start Back L3 R3 DPad_Up DPad_Down DPad_Left DPad_Right\n"
			"; (also L1 R1 L2 R2 View Menu). Join up to three with + (for example LB+LT); None turns an action off.\n"
			"; While the scanner is open: panel, miniMap, zoom, cycle, biomeOverlay and resourceColors. On the Surface Map: hold pad_surface to show\n"
			"; or hide the resources, and press pad_surface_cycle to show one at a time. Without a line here, these match the one in brackets:\n"
			"; pad_planet_cycle (pad_cycle), pad_surface_biomeOverlay (pad_biomeOverlay), pad_surface_resourceColors (pad_resourceColors).\n"
			"pad_enabled=1\n"
			"pad_require_scanner=1\n"
			"pad_panel=LT\n"
			"pad_miniMap=RT\n"
			"pad_zoomIn=DPad_Up\n"
			"pad_zoomOut=DPad_Down\n"
			"pad_cycle=L3\n"
			"pad_biomeOverlay=None\n"
			"pad_coordinates=None\n"
			"pad_resourceColors=None\n"
			"pad_surface=LB\n"
			"pad_surface_cycle=L3\n"
			"pad_hold_ms=500\n"
			"pad_trigger_press=120\n"
			"pad_trigger_release=60\n"
			"pad_labels=xbox\n"
#ifdef RS_DEV_BUILD
			"\n"
			"; Developer build only\n"
			"logWindow=F8\n"
			"reload=F11\n"
#endif
			;
	}

	std::string KeyName(int vk)
	{
		if (vk <= 0) return {};
		if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
		if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) return std::string(1, static_cast<char>(vk));
		if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return "Num" + std::to_string(vk - VK_NUMPAD0);
		for (const Named& n : kNamed) if (n.vk == vk) return n.name;
		char b[16];
		snprintf(b, sizeof(b), "0x%X", vk);
		return b;
	}

	namespace
	{
		// the binding written with one piece per button, joined with "+"
		template <class Piece>
		std::string JoinPad(const PadBind& b, Piece piece)
		{
			std::string s;
			for (const PadShown& p : kShown) {
				if (!((p.bit && (b.buttons & p.bit)) || (p.lt && b.lt) || (p.rt && b.rt))) continue;
				if (!s.empty()) s += '+';
				s += piece(p);
			}
			return s;
		}
	}

	std::string PadName(const PadBind& b, bool ps)
	{
		return JoinPad(b, [&](const PadShown& p) { return std::string(ps ? p.ps : p.xbox); });
	}

	std::string PadGlyphs(const PadBind& b, bool ps)
	{
		return JoinPad(b, [&](const PadShown& p) { return std::string(1, ps ? p.psGlyph : p.xboxGlyph); });
	}

	namespace
	{
		std::mutex g_keysLock;                       // g_keys: read by the input, render and menu threads, changed by the OSF Settings menu
		std::atomic<unsigned> g_keysGeneration{ 0 };

		// The bindings that match another one until controls.ini has a line for them. Bit i of Keys::set / PadKeys::set is row i.
		struct KeyFollower { const char* name; int Keys::* key; const char* leaderName; int Keys::* leader; };
		const KeyFollower kKeyFollowers[] = {
			{ "surface", &Keys::surface, "panel", &Keys::panel },
			{ "surface_cycle", &Keys::surfaceCycle, "cycleResource", &Keys::cycle },
			{ "planet_cycle", &Keys::planetCycle, "cycleResource", &Keys::cycle },
			{ "surface_biomeOverlay", &Keys::surfaceBiome, "biomeOverlay", &Keys::biome },
			{ "surface_resourceColors", &Keys::surfacePalette, "resourceColors", &Keys::palette },
		};
		struct PadFollower { const char* name; PadBind PadKeys::* bind; const char* leaderName; PadBind PadKeys::* leader; };
		const PadFollower kPadFollowers[] = {
			{ "pad_surface_cycle", &PadKeys::surfaceCycle, "pad_surface", &PadKeys::surface },
			{ "pad_planet_cycle", &PadKeys::planetCycle, "pad_cycle", &PadKeys::cycle },
			{ "pad_surface_biomeOverlay", &PadKeys::surfaceBiome, "pad_biomeOverlay", &PadKeys::biome },
			{ "pad_surface_resourceColors", &PadKeys::surfacePalette, "pad_resourceColors", &PadKeys::palette },
		};

		void Follow(Keys& keys)
		{
			for (unsigned i = 0; i < std::size(kKeyFollowers); ++i) if (!(keys.set >> i & 1)) keys.*kKeyFollowers[i].key = keys.*kKeyFollowers[i].leader;
			for (unsigned i = 0; i < std::size(kPadFollowers); ++i) if (!(keys.pad.set >> i & 1)) keys.pad.*kPadFollowers[i].bind = keys.pad.*kPadFollowers[i].leader;
			// Except the Surface Map's color palette while resourceColors is at its default: F4 is latitude / longitude there, so it is F5.
			if (!(keys.set >> 4 & 1) && keys.palette == Keys{}.palette) keys.surfacePalette = Keys{}.surfacePalette;
			// Except the Surface Map's cycle button while pad_surface is at its default: that one is L3. A player who moved pad_surface
			// (which used to do both) keeps cycling on the button they chose.
			const PadKeys defaults;
			if (!(keys.pad.set & 1) && keys.pad.surface == defaults.surface) keys.pad.surfaceCycle = defaults.surfaceCycle;   // bit 0: pad_surface_cycle
		}

		// one "name=value" line of controls.ini
		void ApplyLine(Keys& keys, const std::string& name, const std::string& value)
		{
			if (name.rfind("pad_", 0) == 0) {   // controller settings; a bad value keeps that one default and never touches the keyboard keys
				PadKeys& p = keys.pad;
				static const char* const kBindNames[kPadBindCount] = { "pad_panel", "pad_minimap", "pad_zoomin", "pad_zoomout", "pad_cycle", "pad_biomeoverlay", "pad_coordinates", "pad_resourcecolors", "pad_planet_cycle", "pad_surface_biomeoverlay", "pad_surface_resourcecolors", "pad_surface" };   // lower case, in the order of kPadBinds
				PadBind* bind = nullptr;
				for (int i = 0; i < kPadBindCount && !bind; ++i) if (name == kBindNames[i]) bind = &(p.*kPadBinds[i]);
				const int num = std::atoi(value.c_str());
				if (name == "pad_surface_cycle") bind = &p.surfaceCycle;
				if (bind) {
					PadBind b;
					if (!ParsePadBind(value, b)) { RS_LOG_WARN("keys: \"%s\" is not a controller binding (setting \"%s\"), keeping the default", value.c_str(), name.c_str()); return; }
					*bind = b;
					for (unsigned i = 0; i < std::size(kPadFollowers); ++i) if (name == Lower(kPadFollowers[i].name)) p.set |= 1u << i;
				}
				else if (name == "pad_enabled") p.enabled = num != 0;
				else if (name == "pad_require_scanner") p.requireScanner = num != 0;
				else if (name == "pad_hold_ms") p.holdMs = num >= 150 && num <= 3000 ? num : p.holdMs;
				else if (name == "pad_trigger_press") p.triggerPress = num >= 20 && num <= 250 ? num : p.triggerPress;
				else if (name == "pad_trigger_release") p.triggerRelease = num >= 0 && num <= 240 ? num : p.triggerRelease;
				else if (name == "pad_labels") p.playStationNames = Lower(value) == "playstation";
				else RS_LOG_WARN("keys: unknown setting \"%s\" in controls.ini ignored", name.c_str());
				return;
			}
			if (name == "hold_ms") {
				const int ms = std::atoi(value.c_str());
				if (ms >= 150 && ms <= 3000) keys.holdMs = ms; else RS_LOG_WARN("keys: hold_ms must be 150 to 3000, keeping %d", keys.holdMs);
				return;
			}
			int* target = name == "panel" ? &keys.panel : name == "minimap" ? &keys.miniMap : name == "zoomin" ? &keys.zoomIn
				: name == "biomeoverlay" ? &keys.biome : name == "coordinates" ? &keys.coordinates : name == "resourcecolors" ? &keys.palette
				: name == "zoomout" ? &keys.zoomOut : name == "cycleresource" ? &keys.cycle : nullptr;
#ifdef RS_DEV_BUILD
			if (name == "logwindow") target = &keys.logWindow;
			if (name == "reload") target = &keys.reload;
#endif
			unsigned follower = 0;
			for (unsigned i = 0; i < std::size(kKeyFollowers); ++i) if (name == Lower(kKeyFollowers[i].name)) { target = &(keys.*kKeyFollowers[i].key); follower = 1u << i; }
			if (!target) { RS_LOG_WARN("keys: unknown setting '%s' in controls.ini ignored", name.c_str()); return; }
			int vk = 0;
			if (ParseKey(value, vk)) { *target = vk; keys.set |= follower; }
			else RS_LOG_WARN("keys: '%s' is not a key name (setting '%s'), keeping %s", value.c_str(), name.c_str(), KeyName(*target).c_str());
		}

		void FixTriggers(Keys& keys)
		{
			if (keys.pad.triggerRelease >= keys.pad.triggerPress) keys.pad.triggerRelease = keys.pad.triggerPress / 2;
		}

		std::filesystem::path ControlsPath() { return DataDir() / L"controls.ini"; }
	}

	Keys GetKeys()
	{
		std::lock_guard lock(g_keysLock);
		return g_keys;
	}

	unsigned KeysGeneration() { return g_keysGeneration.load(); }

	void LoadKeys()
	{
		Keys keys;
		const std::filesystem::path path = ControlsPath();
		std::error_code ec;
		if (!std::filesystem::exists(path, ec)) {
			std::ofstream out(path, std::ios::trunc);
			if (out) out << kDefaultFile;
		}
		std::ifstream f(path);
		std::string line;
		while (f && std::getline(f, line)) {
			const size_t eq = line.find('=');
			const std::string t = Trim(line);
			if (eq == std::string::npos || t.empty() || t[0] == ';' || t[0] == '#') continue;
			ApplyLine(keys, Lower(Trim(line.substr(0, eq))), Trim(line.substr(eq + 1)));
		}
		FixTriggers(keys);
		Follow(keys);
		{
			std::lock_guard lock(g_keysLock);
			g_keys = keys;
		}
		const PadKeys& pk = keys.pad;
		RS_LOG_INFO("keys: pad biomeOverlay=%s coordinates=%s resourceColors=%s", PadName(pk.biome, false).c_str(), PadName(pk.coordinates, false).c_str(), PadName(pk.palette, false).c_str());
		RS_LOG_INFO("keys: surface=%s hold=%d ms surface_cycle=%s planet_cycle=%s surface_biomeOverlay=%s surface_resourceColors=%s", KeyName(keys.surface).c_str(), keys.holdMs, KeyName(keys.surfaceCycle).c_str(), KeyName(keys.planetCycle).c_str(), KeyName(keys.surfaceBiome).c_str(), KeyName(keys.surfacePalette).c_str());
		RS_LOG_INFO("keys: pad surface_cycle=%s planet_cycle=%s surface_biomeOverlay=%s surface_resourceColors=%s", PadName(pk.surfaceCycle, false).c_str(), PadName(pk.planetCycle, false).c_str(), PadName(pk.surfaceBiome, false).c_str(), PadName(pk.surfacePalette, false).c_str());
		RS_LOG_INFO("keys: pad %s (scanner needed: %d): panel=%s miniMap=%s zoomIn=%s zoomOut=%s cycle=%s surface=%s hold=%d ms", pk.enabled ? "on" : "off", pk.requireScanner ? 1 : 0, PadName(pk.panel, false).c_str(),
			PadName(pk.miniMap, false).c_str(), PadName(pk.zoomIn, false).c_str(), PadName(pk.zoomOut, false).c_str(), PadName(pk.cycle, false).c_str(), PadName(pk.surface, false).c_str(), pk.holdMs);
		RS_LOG_INFO("keys: panel=%s miniMap=%s zoomIn=%s zoomOut=%s cycleResource=%s coordinates=%s resourceColors=%s biomeOverlay=%s", KeyName(keys.panel).c_str(), KeyName(keys.miniMap).c_str(), KeyName(keys.zoomIn).c_str(),
			KeyName(keys.zoomOut).c_str(), KeyName(keys.cycle).c_str(), KeyName(keys.coordinates).c_str(), KeyName(keys.palette).c_str(), KeyName(keys.biome).c_str());
	}

	bool SetKeys(const std::vector<std::pair<std::string, std::string>>& changes)
	{
		// A change made in the menu is for that one binding: any that was only matching it gets a line with its value of now.
		auto lines = changes;
		{
			const Keys now = GetKeys();
			auto changed = [&](const char* name) { for (const auto& c : changes) if (Lower(c.first) == Lower(name)) return true; return false; };
			for (unsigned i = 0; i < std::size(kKeyFollowers); ++i) {
				const KeyFollower& f = kKeyFollowers[i];
				const std::string text = KeyName(now.*f.key);
				if (!(now.set >> i & 1) && changed(f.leaderName) && !changed(f.name)) lines.emplace_back(f.name, text.empty() ? "None" : text);
			}
			for (unsigned i = 0; i < std::size(kPadFollowers); ++i) {
				const PadFollower& f = kPadFollowers[i];
				const std::string text = PadName(now.pad.*f.bind, false);
				if (!(now.pad.set >> i & 1) && changed(f.leaderName) && !changed(f.name)) lines.emplace_back(f.name, text.empty() ? "None" : text);
			}
		}
		const std::filesystem::path path = ControlsPath();
		std::string text;
		{
			std::ifstream f(path, std::ios::binary);
			std::error_code ec;
			if (f) text.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
			else if (!std::filesystem::exists(path, ec) && !ec) text = kDefaultFile;
			else { RS_LOG_WARN("keys: could not read controls.ini"); return false; }   // the defaults would replace the player's file
		}
		// only the value of a named line changes: comments, order, unknown lines and line endings stay as the player left them
		std::vector<bool> written(lines.size(), false);
		std::string out;
		for (size_t pos = 0; pos < text.size();) {
			size_t end = text.find('\n', pos);
			end = end == std::string::npos ? text.size() : end + 1;
			std::string line = text.substr(pos, end - pos);
			pos = end;
			const size_t eq = line.find('=');
			const std::string t = Trim(line);
			if (eq != std::string::npos && !t.empty() && t[0] != ';' && t[0] != '#') {
				const std::string name = Lower(Trim(line.substr(0, eq)));
				for (size_t i = 0; i < lines.size(); ++i) {
					if (name != Lower(lines[i].first)) continue;
					const size_t eol = line.find_first_of("\r\n");
					line = line.substr(0, eq + 1) + lines[i].second + (eol == std::string::npos ? std::string() : line.substr(eol));
					written[i] = true;
					break;
				}
			}
			out += line;
		}
		for (size_t i = 0; i < lines.size(); ++i) {
			if (written[i]) continue;
			if (!out.empty() && out.back() != '\n') out += '\n';
			out += lines[i].first + "=" + lines[i].second + "\n";
		}
		// written beside the file and renamed over it, so a failed write leaves the player's file as it was
		std::filesystem::path temp = path;
		temp += L".tmp";
		std::ofstream f(temp, std::ios::binary | std::ios::trunc);
		if (f) f << out;
		f.close();
		std::error_code ec;
		if (f) std::filesystem::rename(temp, path, ec);
		if (!f || ec) {
			std::filesystem::remove(temp, ec);
			RS_LOG_WARN("keys: could not write controls.ini");
			return false;
		}
		{
			std::lock_guard lock(g_keysLock);
			for (const auto& [name, value] : lines) ApplyLine(g_keys, Lower(name), value);
			FixTriggers(g_keys);
			Follow(g_keys);
		}
		g_keysGeneration.fetch_add(1);
		return true;
	}
}
