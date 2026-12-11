#pragma once
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <windows.h>
#include <shlobj.h>
#include <filesystem>

// Log file: Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log. Log() appends a line; every part of the plugin (including the hot-reload
// stub and earlier reloaded cores) writes to the same file.
namespace rs
{
	// Folder for the mod's own data: settings.ini (remembered views) and controls.ini (key bindings).
	inline std::filesystem::path DataDir()
	{
		PWSTR docs = nullptr;
		std::filesystem::path p;
		if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) { p = docs; CoTaskMemFree(docs); }
		p /= L"My Games\\Starfield\\SFSE\\OutpostResourceMap";
		std::error_code ec;
		std::filesystem::create_directories(p, ec);
		return p;
	}

	inline const std::filesystem::path& LogPath()
	{
		static const std::filesystem::path path = [] {
			PWSTR docs = nullptr;
			std::filesystem::path p;
			if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) { p = docs; CoTaskMemFree(docs); }
			p /= L"My Games\\Starfield\\SFSE\\Logs";
			std::error_code ec;
			std::filesystem::create_directories(p, ec);
			return p / L"OutpostResourceMap.log";
		}();
		return path;
	}

	inline void Log(const char* fmt, ...)
	{
		static std::mutex m;
		const std::filesystem::path& path = LogPath();
		char buf[1024];
		va_list a;
		va_start(a, fmt);
		vsnprintf(buf, sizeof(buf), fmt, a);
		va_end(a);
		std::lock_guard g(m);
		if (FILE* f = _wfopen(path.c_str(), L"a")) {
			SYSTEMTIME t;
			GetLocalTime(&t);
			fprintf(f, "[%02d:%02d:%02d] %s\n", t.wHour, t.wMinute, t.wSecond, buf);
			fclose(f);
		}
	}
}
