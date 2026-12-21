// Key bindings: controls.ini in the mod's data folder. One "name=key" line per action; a key is F1..F24, A..Z, 0..9, Num0..Num9, Num+ Num- Num* Num/ Num.,
// a few named keys (Insert, Home, PageUp, Up, Tab ...) or a raw virtual-key code written as 0x75. Empty or "None" turns the action off.
// The file is only created when missing and never rewritten, so what the user edits stays.
#include "keybinds.h"
#include "log.h"

#include <windows.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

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
			"; Change a key and restart the game. A key is F1..F24, A..Z, 0..9, Num0..Num9, Num+ Num- Num* Num/ Num.,\n"
			"; Insert Delete Home End PageUp PageDown Up Down Left Right Tab Space Backspace Enter, or a raw code such as 0x75.\n"
			"; Leave a key empty (or write None) to switch that action off. Delete this file to get the defaults back.\n"
			";\n"
			"; The Outpost Resources key also switches the resource squares on the Surface Map while that map is open.\n"
			"panel=F1\n"
			"miniMap=F2\n"
			"biomeOverlay=F3\n"
			"coordinates=F4\n"
			"resourceColors=F5\n"
			"zoomIn=Num+\n"
			"zoomOut=Num-\n"
			"cycleResource=Num.\n"
			";\n"
			"; Controller (Xbox-style pads read through XInput). Buttons: LB RB LT RT A B X Y Start Back L3 R3 DPad_Up DPad_Down DPad_Left DPad_Right\n"
			"; (also L1 R1 L2 R2 View Menu). Join up to three with + (for example LB+LT); None turns an action off.\n"
			"; While the scanner is open: panel, miniMap, zoom and cycle. On the Surface Map: LB tap = cycle the resource, hold = switch the squares.\n"
			"pad_enabled=1\n"
			"pad_require_scanner=1\n"
			"pad_panel=LT\n"
			"pad_miniMap=RT\n"
			"pad_zoomIn=DPad_Up\n"
			"pad_zoomOut=DPad_Down\n"
			"pad_cycle=R3\n"
			"pad_surface=LB\n"
			"pad_hold_ms=500\n"
			"pad_trigger_press=120\n"
			"pad_trigger_release=60\n"
			"pad_labels=xbox\n";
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

	const Keys& GetKeys() { return g_keys; }

	void LoadKeys()
	{
		g_keys = Keys{};
		const std::filesystem::path path = DataDir() / L"controls.ini";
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
			const std::string name = Lower(Trim(line.substr(0, eq))), value = Trim(line.substr(eq + 1));
			if (name.rfind("pad_", 0) == 0) {   // controller settings; a bad value keeps that one default and never touches the keyboard keys
				PadKeys& p = g_keys.pad;
				static const char* const kBindNames[kPadBindCount] = { "pad_panel", "pad_minimap", "pad_zoomin", "pad_zoomout", "pad_cycle", "pad_surface" };   // lower case, in the order of kPadBinds
				PadBind* bind = nullptr;
				for (int i = 0; i < kPadBindCount && !bind; ++i) if (name == kBindNames[i]) bind = &(p.*kPadBinds[i]);
				const int num = std::atoi(value.c_str());
				if (bind) { PadBind b; if (ParsePadBind(value, b)) *bind = b; else RS_LOG_WARN("keys: \"%s\" is not a controller binding (setting \"%s\"), keeping the default", value.c_str(), name.c_str()); }
				else if (name == "pad_enabled") p.enabled = num != 0;
				else if (name == "pad_require_scanner") p.requireScanner = num != 0;
				else if (name == "pad_hold_ms") p.holdMs = num >= 150 && num <= 3000 ? num : p.holdMs;
				else if (name == "pad_trigger_press") p.triggerPress = num >= 20 && num <= 250 ? num : p.triggerPress;
				else if (name == "pad_trigger_release") p.triggerRelease = num >= 0 && num <= 240 ? num : p.triggerRelease;
				else if (name == "pad_labels") p.playStationNames = Lower(value) == "playstation";
				else RS_LOG_WARN("keys: unknown setting \"%s\" in controls.ini ignored", name.c_str());
				continue;
			}
			int* target = name == "panel" ? &g_keys.panel : name == "minimap" ? &g_keys.miniMap : name == "zoomin" ? &g_keys.zoomIn
				: name == "biomeoverlay" ? &g_keys.biome : name == "coordinates" ? &g_keys.coordinates : name == "resourcecolors" ? &g_keys.palette
				: name == "zoomout" ? &g_keys.zoomOut : name == "cycleresource" ? &g_keys.cycle : nullptr;
			if (!target) { RS_LOG_WARN("keys: unknown setting '%s' in controls.ini ignored", name.c_str()); continue; }
			int vk = 0;
			if (ParseKey(value, vk)) *target = vk;
			else RS_LOG_WARN("keys: '%s' is not a key name (setting '%s'), keeping %s", value.c_str(), name.c_str(), KeyName(*target).c_str());
		}
		if (g_keys.pad.triggerRelease >= g_keys.pad.triggerPress) g_keys.pad.triggerRelease = g_keys.pad.triggerPress / 2;
		const PadKeys& pk = g_keys.pad;
		RS_LOG_INFO("keys: pad %s (scanner needed: %d): panel=%s miniMap=%s zoomIn=%s zoomOut=%s cycle=%s surface=%s hold=%d ms", pk.enabled ? "on" : "off", pk.requireScanner ? 1 : 0, PadName(pk.panel, false).c_str(),
			PadName(pk.miniMap, false).c_str(), PadName(pk.zoomIn, false).c_str(), PadName(pk.zoomOut, false).c_str(), PadName(pk.cycle, false).c_str(), PadName(pk.surface, false).c_str(), pk.holdMs);
		RS_LOG_INFO("keys: panel=%s miniMap=%s zoomIn=%s zoomOut=%s cycleResource=%s coordinates=%s resourceColors=%s biomeOverlay=%s", KeyName(g_keys.panel).c_str(), KeyName(g_keys.miniMap).c_str(), KeyName(g_keys.zoomIn).c_str(),
			KeyName(g_keys.zoomOut).c_str(), KeyName(g_keys.cycle).c_str(), KeyName(g_keys.coordinates).c_str(), KeyName(g_keys.palette).c_str(), KeyName(g_keys.biome).c_str());
	}
}
