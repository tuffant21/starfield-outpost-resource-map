#pragma once
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <windows.h>
#include <shlobj.h>
#include <filesystem>
#include <vector>

// Log file: Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log. Log() appends a line; LogTail() reads the newest lines back
// (used by the on-screen log panel, F7). The panel reads the file instead of keeping its own copy, so lines written by every part of the
// plugin - including the hot-reload stub and earlier reloaded cores - show up in one place.
namespace rs
{
	// Folder for the mod's own data: settings.ini.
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

	// The newest `maxLines` lines of the log, oldest first. Only the last 64 KB of the file are read.
	inline void LogTail(std::vector<std::string>& out, size_t maxLines)
	{
		out.clear();
		FILE* f = _wfopen(LogPath().c_str(), L"rb");
		if (!f) return;
		fseek(f, 0, SEEK_END);
		const long size = ftell(f);
		const long start = size > 65536 ? size - 65536 : 0;
		fseek(f, start, SEEK_SET);
		std::string buf(static_cast<size_t>(size - start), '\0');
		buf.resize(fread(buf.data(), 1, buf.size(), f));
		fclose(f);
		size_t pos = 0;
		if (start > 0) { const size_t nl = buf.find('\n'); pos = nl == std::string::npos ? buf.size() : nl + 1; }   // drop a cut-off first line
		while (pos < buf.size()) {
			size_t nl = buf.find('\n', pos);
			if (nl == std::string::npos) nl = buf.size();
			std::string line = buf.substr(pos, nl - pos);
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (!line.empty()) out.push_back(std::move(line));
			pos = nl + 1;
		}
		if (out.size() > maxLines) out.erase(out.begin(), out.end() - static_cast<std::ptrdiff_t>(maxLines));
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
