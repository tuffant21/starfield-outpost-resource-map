// Key bindings: controls.ini in the mod's data folder. One "name=key" line per action; a key is F1..F24, A..Z, 0..9, Num0..Num9, Num+ Num- Num* Num/ Num.,
// a few named keys (Insert, Home, PageUp, Up, Tab ...) or a raw virtual-key code written as 0x75. Empty or "None" turns the action off.
// The file is only created when missing and never rewritten, so what the user edits stays.
#include "keybinds.h"
#include "log.h"

#include <windows.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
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

		const char* kDefaultFile =
			"; Outpost Resource Map - key bindings\n"
			"; Change a key and restart the game. A key is F1..F24, A..Z, 0..9, Num0..Num9, Num+ Num- Num* Num/ Num.,\n"
			"; Insert Delete Home End PageUp PageDown Up Down Left Right Tab Space Backspace Enter, or a raw code such as 0x75.\n"
			"; Leave a key empty (or write None) to switch that action off. Delete this file to get the defaults back.\n"
			";\n"
			"; The Outpost Resources key also switches the resource squares on the Surface Map while that map is open.\n"
			"panel=F1\n"
			"miniMap=F2\n"
			"zoomIn=Num+\n"
			"zoomOut=Num-\n"
			"cycleResource=Num.\n";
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
			int* target = name == "panel" ? &g_keys.panel : name == "minimap" ? &g_keys.miniMap : name == "zoomin" ? &g_keys.zoomIn
				: name == "zoomout" ? &g_keys.zoomOut : name == "cycleresource" ? &g_keys.cycle : nullptr;
			if (!target) { Log("keys: unknown setting '%s' in controls.ini ignored", name.c_str()); continue; }
			int vk = 0;
			if (ParseKey(value, vk)) *target = vk;
			else Log("keys: '%s' is not a key name (setting '%s'), keeping %s", value.c_str(), name.c_str(), KeyName(*target).c_str());
		}
		Log("keys: panel=%s miniMap=%s zoomIn=%s zoomOut=%s cycleResource=%s", KeyName(g_keys.panel).c_str(), KeyName(g_keys.miniMap).c_str(), KeyName(g_keys.zoomIn).c_str(),
			KeyName(g_keys.zoomOut).c_str(), KeyName(g_keys.cycle).c_str());
	}
}
