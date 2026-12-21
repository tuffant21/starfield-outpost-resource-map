#pragma once
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <windows.h>

// Log file: Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log. Log() appends a line; every part of the plugin (including the hot-reload
// stub and earlier reloaded cores) writes to the same file. Each module keeps one append-only handle open (opened on first use, shared with the
// other modules, closed by LogClose) and writes a line with a single WriteFile; implementation in log.cpp.
namespace rs
{
	// Severity of a log line, and the threshold chosen by `LogLevel=` in settings.ini. A line is written when its level is at or below the
	// configured one: Off writes nothing, Error only failures, Warn adds degraded-but-running situations, Info (the default) adds one-time
	// lifecycle lines, Debug adds state-change diagnostics for bug reports, Trace adds per-event/per-capture detail (large logs).
	enum class LogLevel : int { Off = 0, Error = 1, Warn = 2, Info = 3, Debug = 4, Trace = 5 };

	inline std::atomic<int> g_logLevel{ static_cast<int>(LogLevel::Info) };   // Info until settings.ini is read, so startup lines are kept
	inline bool LogEnabled(LogLevel level) { return static_cast<int>(level) <= g_logLevel.load(std::memory_order_relaxed); }
	inline LogLevel CurrentLogLevel() { return static_cast<LogLevel>(g_logLevel.load(std::memory_order_relaxed)); }
	inline void SetLogLevel(LogLevel level) { g_logLevel.store(static_cast<int>(level), std::memory_order_relaxed); }
	// Size limit of OutpostResourceMap.log in bytes (settings.ini LogMaxSizeMB). A log that reaches it is moved to OutpostResourceMap.old.log,
	// replacing the previous one, and a new log starts: at most about twice the limit on disk. 0 means no limit.
	inline std::atomic<unsigned long long> g_logMaxBytes{ 10ull << 20 };
	inline int  LogMaxSizeMB() { return static_cast<int>(g_logMaxBytes.load(std::memory_order_relaxed) >> 20); }
	inline void SetLogMaxSizeMB(int mb) { g_logMaxBytes.store(static_cast<unsigned long long>(mb < 0 ? 0 : mb) << 20, std::memory_order_relaxed); }
	const char* LogLevelName(LogLevel level);   // "Off", "Error", ...
	// Accepts a name (any case) or a digit 0-5. Returns false and leaves `out` untouched for anything else.
	bool ParseLogLevel(const char* text, LogLevel& out);

	// Folder for the mod's own data: settings.ini (remembered views) and controls.ini (key bindings). Created and resolved once.
	const std::filesystem::path& DataDir();
	const std::filesystem::path& LogPath();

	// Writes one line "[HH:MM:SS] [LEVEL] text" if `level` is enabled. Prefer the RS_LOG_* macros: they skip argument evaluation when disabled.
	void Log(LogLevel level, const char* fmt, ...);
	// Closes this module's log handle (the next Log reopens it). Call when the module stops or unloads.
	void LogClose();

#ifdef RS_DEV_BUILD
	// Developer build only: the newest log lines are also kept in memory so the overlay can show them (Log Window key, default F8). The ring lives in this module, so a
	// reloaded core shows the lines it logged itself.
	constexpr int kLogTailLine = 240;
	// Monotonic count of lines logged; changes whenever a line is added.
	unsigned long long LogSeq();
	// Copies up to maxLines of the newest lines, oldest first, into out. Returns how many were copied.
	int LogTail(char (*out)[kLogTailLine], int maxLines);
#endif

	// Cheap gate for RS_LOG_THROTTLED: true at most once per `intervalMs` for the given per-call-site timestamp.
	inline bool LogThrottleOpen(std::atomic<unsigned long>& last, unsigned long intervalMs)
	{
		const unsigned long now = GetTickCount() | 1;   // never 0, so 0 means "never logged"
		unsigned long prev = last.load(std::memory_order_relaxed);
		if (prev != 0 && now - prev < intervalMs) return false;
		return last.compare_exchange_strong(prev, now, std::memory_order_relaxed);
	}
}

// One macro per level. Arguments are not evaluated (and nothing is formatted or written) when the level is disabled.
#define RS_LOG(level, ...) do { if (::rs::LogEnabled(level)) ::rs::Log((level), __VA_ARGS__); } while (false)
#define RS_LOG_ERROR(...) RS_LOG(::rs::LogLevel::Error, __VA_ARGS__)   // something failed; a feature is off or unusable
#define RS_LOG_WARN(...)  RS_LOG(::rs::LogLevel::Warn,  __VA_ARGS__)   // degraded or unexpected, but the plugin keeps working
#define RS_LOG_INFO(...)  RS_LOG(::rs::LogLevel::Info,  __VA_ARGS__)   // one-time lifecycle and configuration lines
#define RS_LOG_DEBUG(...) RS_LOG(::rs::LogLevel::Debug, __VA_ARGS__)   // state changes and summaries, for bug reports
#define RS_LOG_TRACE(...) RS_LOG(::rs::LogLevel::Trace, __VA_ARGS__)   // per-event detail; can be large

// Logs at most once per `interval_ms` from this call site (arguments are not evaluated when throttled or disabled). For messages in per-frame code.
#define RS_LOG_THROTTLED(level, interval_ms, ...) do { \
		static ::std::atomic<unsigned long> rsLogLast_{ 0 }; \
		if (::rs::LogEnabled(level) && ::rs::LogThrottleOpen(rsLogLast_, (interval_ms))) ::rs::Log((level), __VA_ARGS__); \
	} while (false)
