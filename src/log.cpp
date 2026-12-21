#include "log.h"

#include <cctype>
#include <cstdarg>
#include <cstring>
#include <shlobj.h>

namespace rs
{
	namespace
	{
		std::filesystem::path DocumentsSubdir(const wchar_t* sub)
		{
			PWSTR docs = nullptr;
			std::filesystem::path p;
			if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) p = docs;
			CoTaskMemFree(docs);
			p /= sub;
			std::error_code ec;
			std::filesystem::create_directories(p, ec);
			return p;
		}

		// One append handle per module. FILE_APPEND_DATA makes each WriteFile an atomic append, also across the handles of the stub and
		// the reloaded cores. g_ioLock: writers hold it shared while they write; opening, closing and rotating hold it exclusively, so a
		// handle is never closed under a writer.
		std::atomic<HANDLE>   g_file{ nullptr };
		SRWLOCK               g_ioLock = SRWLOCK_INIT;
		std::atomic<DWORD>    g_openFailedAt{ 0 };
		std::atomic<unsigned> g_writes{ 0 };

		std::filesystem::path OldLogPath()
		{
			std::filesystem::path p = LogPath();
			p.replace_filename(L"OutpostResourceMap.old.log");
			return p;
		}

		// Size of the file at the log path; 0 when it does not exist.
		unsigned long long PathSize()
		{
			WIN32_FILE_ATTRIBUTE_DATA fa{};
			if (!GetFileAttributesExW(LogPath().c_str(), GetFileExInfoStandard, &fa)) return 0;
			return (static_cast<unsigned long long>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
		}

		// Caller holds g_ioLock exclusively and has no handle open. A log at or over the limit becomes OutpostResourceMap.old.log (replacing the
		// previous one), so the folder holds at most two files of about the limit each. If the move fails (the file is locked), the log keeps growing.
		void RotateIfLarge()
		{
			const unsigned long long max = g_logMaxBytes.load(std::memory_order_relaxed);
			if (max && PathSize() >= max) MoveFileExW(LogPath().c_str(), OldLogPath().c_str(), MOVEFILE_REPLACE_EXISTING);
		}

		bool OpenFile()
		{
			AcquireSRWLockExclusive(&g_ioLock);
			bool open = g_file.load(std::memory_order_acquire) != nullptr;
			if (!open) {
				const DWORD now = GetTickCount() | 1;
				const DWORD failed = g_openFailedAt.load(std::memory_order_relaxed);
				if (failed == 0 || now - failed >= 5000) {   // a log that cannot be opened is retried every 5 s, not on every line
					RotateIfLarge();
					HANDLE h = CreateFileW(LogPath().c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
					if (h == INVALID_HANDLE_VALUE) g_openFailedAt.store(now, std::memory_order_relaxed);
					else { g_file.store(h, std::memory_order_release); open = true; }
				}
			}
			ReleaseSRWLockExclusive(&g_ioLock);
			return open;
		}

		// Run every 128th line. Drops the handle (the next line reopens, rotating first when needed) if the file reached the size limit, or if
		// the file at the path is smaller than what this handle has seen, which means another module rotated or the user deleted it.
		void CheckRotation()
		{
			AcquireSRWLockExclusive(&g_ioLock);
			if (HANDLE h = g_file.load(std::memory_order_acquire)) {
				LARGE_INTEGER mine{};
				const unsigned long long path = PathSize(), max = g_logMaxBytes.load(std::memory_order_relaxed);
				if (!GetFileSizeEx(h, &mine) || path < static_cast<unsigned long long>(mine.QuadPart) || (max && path >= max)) {
					CloseHandle(h);
					g_file.store(nullptr, std::memory_order_release);
				}
			}
			ReleaseSRWLockExclusive(&g_ioLock);
		}
	}

	const std::filesystem::path& DataDir()
	{
		static const std::filesystem::path path = DocumentsSubdir(L"My Games\\Starfield\\SFSE\\OutpostResourceMap");
		return path;
	}

	const std::filesystem::path& LogPath()
	{
		static const std::filesystem::path path = DocumentsSubdir(L"My Games\\Starfield\\SFSE\\Logs") / L"OutpostResourceMap.log";
		return path;
	}

#ifdef RS_DEV_BUILD
	namespace
	{
		constexpr int kRing = 256;
		char                 g_ring[kRing][kLogTailLine];
		std::atomic<unsigned long long> g_ringSeq{ 0 };
		SRWLOCK              g_ringLock = SRWLOCK_INIT;

		void RingPush(const char* s, int len)
		{
			if (len > kLogTailLine - 1) len = kLogTailLine - 1;
			AcquireSRWLockExclusive(&g_ringLock);
			const unsigned long long seq = g_ringSeq.load(std::memory_order_relaxed);
			char* slot = g_ring[seq % kRing];
			memcpy(slot, s, len);
			slot[len] = 0;
			g_ringSeq.store(seq + 1, std::memory_order_release);
			ReleaseSRWLockExclusive(&g_ringLock);
		}
	}

	unsigned long long LogSeq() { return g_ringSeq.load(std::memory_order_acquire); }

	int LogTail(char (*out)[kLogTailLine], int maxLines)
	{
		AcquireSRWLockShared(&g_ringLock);
		const unsigned long long seq = g_ringSeq.load(std::memory_order_relaxed);
		int n = static_cast<int>(seq < static_cast<unsigned long long>(kRing) ? seq : kRing);
		if (n > maxLines) n = maxLines;
		for (int i = 0; i < n; ++i) memcpy(out[i], g_ring[(seq - n + i) % kRing], kLogTailLine);
		ReleaseSRWLockShared(&g_ringLock);
		return n;
	}
#endif

	const char* LogLevelName(LogLevel level)
	{
		switch (level) {
		case LogLevel::Off:   return "Off";
		case LogLevel::Error: return "Error";
		case LogLevel::Warn:  return "Warn";
		case LogLevel::Info:  return "Info";
		case LogLevel::Debug: return "Debug";
		case LogLevel::Trace: return "Trace";
		}
		return "Info";
	}

	bool ParseLogLevel(const char* text, LogLevel& out)
	{
		if (!text) return false;
		while (*text == ' ' || *text == '\t') ++text;
		size_t len = strlen(text);
		while (len > 0 && isspace(static_cast<unsigned char>(text[len - 1]))) --len;
		for (int i = 0; i <= static_cast<int>(LogLevel::Trace); ++i) {
			const char* name = LogLevelName(static_cast<LogLevel>(i));
			if (len == 1 && text[0] == static_cast<char>('0' + i)) { out = static_cast<LogLevel>(i); return true; }
			if (len == strlen(name) && _strnicmp(text, name, len) == 0) { out = static_cast<LogLevel>(i); return true; }
		}
		return false;
	}

	void Log(LogLevel level, const char* fmt, ...)
	{
		if (!LogEnabled(level)) return;
		static const char* const kTag[] = { "", "ERROR", "WARN ", "INFO ", "DEBUG", "TRACE" };
		char buf[1100];
		SYSTEMTIME t;
		GetLocalTime(&t);
		int n = snprintf(buf, sizeof(buf), "[%02d:%02d:%02d] [%s] ", t.wHour, t.wMinute, t.wSecond, kTag[static_cast<int>(level)]);
		va_list a;
		va_start(a, fmt);
		const int m = vsnprintf(buf + n, sizeof(buf) - n - 1, fmt, a);
		va_end(a);
		if (m < 0) return;
		n += (n + m < static_cast<int>(sizeof(buf)) - 1) ? m : static_cast<int>(sizeof(buf)) - 2 - n;
#ifdef RS_DEV_BUILD
		RingPush(buf, n);
#endif
		buf[n++] = '\n';

		for (int attempt = 0; attempt < 2; ++attempt) {
			AcquireSRWLockShared(&g_ioLock);
			const HANDLE h = g_file.load(std::memory_order_acquire);
			if (h) { DWORD written = 0; WriteFile(h, buf, static_cast<DWORD>(n), &written, nullptr); }
			ReleaseSRWLockShared(&g_ioLock);
			if (h) break;
			if (!OpenFile()) return;
		}
		if ((g_writes.fetch_add(1, std::memory_order_relaxed) & 127) == 127) CheckRotation();
	}

	void LogClose()
	{
		AcquireSRWLockExclusive(&g_ioLock);
		if (HANDLE h = g_file.exchange(nullptr, std::memory_order_acq_rel)) CloseHandle(h);
		ReleaseSRWLockExclusive(&g_ioLock);
	}
}
