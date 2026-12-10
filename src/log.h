#pragma once
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <windows.h>
#include <shlobj.h>
#include <filesystem>

namespace rs
{
	inline void Log(const char* fmt, ...)
	{
		static std::mutex m;
		static std::filesystem::path path = [] {
			PWSTR docs = nullptr;
			std::filesystem::path p;
			if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) { p = docs; CoTaskMemFree(docs); }
			p /= L"My Games\\Starfield\\SFSE\\Logs";
			std::error_code ec;
			std::filesystem::create_directories(p, ec);
			return p / L"OutpostResourceMap.log";
		}();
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
