// Hot-reload stub (developer build only). This is the DLL SFSE loads; it is never unloaded. It loads the real plugin ("core") from a
// temporary copy of the freshly built DLL, drives it from the SFSE per-frame task, and swaps in a new copy whenever the build output
// changes (or on the hot reload key, F11 unless rebound), without restarting the game.
#include "core_api.h"
#include "core_path.h"
#include "log.h"
#include "sfse_abi.h"
#include "version.h"

#include <windows.h>
#include <cstdint>
#include <cwchar>
#include <string>

extern "C" __declspec(dllexport) constinit rs::sfse::PluginVersionData SFSEPlugin_Version = rs::sfse::MakeVersionData("Outpost Resource Map (hot reload)", rs::kPluginVersion);

namespace
{

	const void*     g_sfse = nullptr;
	rs::HandOff     g_pending{};           // depth references from the stopped core, kept until a new core has taken them over
	bool            g_havePending = false;
	HMODULE         g_mod = nullptr;
	wchar_t         g_copy[MAX_PATH]{};
	CoreInitFn      g_init = nullptr;
	CoreTickFn      g_tick = nullptr;
	CoreShutdownFn  g_shut = nullptr;
	CoreReloadKeyFn g_reloadKey = nullptr;
	int             g_generation = 0;
	FILETIME        g_loadedTime{};        // timestamp of the build output that is currently loaded
	FILETIME        g_seenTime{};          // timestamp seen on the previous poll (a change must be stable before it is loaded)
	ULONGLONG       g_seenSize = 0;
	DWORD           g_lastPoll = 0;
	DWORD           g_lastFail = 0;
	bool            g_keyPrev = false;
	int             g_keyLast = VK_F11;

	std::wstring TempDir()
	{
		wchar_t t[MAX_PATH]{};
		GetTempPathW(MAX_PATH, t);
		std::wstring d = std::wstring(t) + L"OutpostResourceMapDev\\";
		CreateDirectoryW(d.c_str(), nullptr);
		return d;
	}

	void DeleteStaleCopies()
	{
		const std::wstring d = TempDir();
		WIN32_FIND_DATAW fd;
		if (HANDLE h = FindFirstFileW((d + L"OutpostResourceMapCore_*.dll").c_str(), &fd); h != INVALID_HANDLE_VALUE) {
			do { DeleteFileW((d + fd.cFileName).c_str()); } while (FindNextFileW(h, &fd));   // fails (and is skipped) for a copy still loaded
			FindClose(h);
		}
	}

	bool GetBuildInfo(FILETIME& t, ULONGLONG& size)
	{
		WIN32_FILE_ATTRIBUTE_DATA fa{};
		if (!GetFileAttributesExW(kCorePath, GetFileExInfoStandard, &fa)) return false;
		t = fa.ftLastWriteTime;
		size = (static_cast<ULONGLONG>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
		return true;
	}

	bool LoadCore(const rs::HandOff* in)
	{
		FILETIME t{}; ULONGLONG size = 0;
		if (!GetBuildInfo(t, size) || size == 0) { RS_LOG_ERROR("hot reload: core build not found at the expected path"); return false; }
		swprintf(g_copy, MAX_PATH, L"%sOutpostResourceMapCore_%lu_%d.dll", TempDir().c_str(), GetTickCount(), g_generation + 1);
		if (!CopyFileW(kCorePath, g_copy, FALSE)) { RS_LOG_WARN("hot reload: could not copy the core (still being written?), will retry"); return false; }
		HMODULE m = LoadLibraryW(g_copy);
		if (!m) { RS_LOG_ERROR("hot reload: LoadLibrary failed (error %lu)", GetLastError()); DeleteFileW(g_copy); return false; }
		auto init = reinterpret_cast<CoreInitFn>(GetProcAddress(m, "Core_Init"));
		auto tick = reinterpret_cast<CoreTickFn>(GetProcAddress(m, "Core_Tick"));
		auto shut = reinterpret_cast<CoreShutdownFn>(GetProcAddress(m, "Core_Shutdown"));
		if (!init || !tick || !shut) { RS_LOG_ERROR("hot reload: core is missing its exports"); FreeLibrary(m); DeleteFileW(g_copy); return false; }
		g_mod = m; g_init = init; g_shut = shut;
		g_reloadKey = reinterpret_cast<CoreReloadKeyFn>(GetProcAddress(m, "Core_ReloadKey"));
		++g_generation;
		g_loadedTime = t;
		RS_LOG_INFO("hot reload: ---- core #%d loaded (%llu bytes)", g_generation, size);
		const bool started = g_init(g_sfse, in);
		// Once Core_Init has run the core owns the depth references (on failure it released them while unwinding): drop the pending copy.
		if (in == &g_pending) { g_pending = rs::HandOff{}; g_havePending = false; }
		if (!started) {
			RS_LOG_ERROR("hot reload: the core failed to start");
			rs::HandOff leftover{};
			if (g_shut(&leftover)) { rs::ReleaseHandOff(leftover); FreeLibrary(g_mod); DeleteFileW(g_copy); }
			else RS_LOG_ERROR("hot reload: the failed core could not be stopped safely and stays loaded (leaked on purpose)");
			g_mod = nullptr; g_init = nullptr; g_shut = nullptr; g_reloadKey = nullptr;
			return false;
		}
		g_tick = tick;
		return true;
	}

	void Reload(const char* why)
	{
		RS_LOG_INFO("hot reload: reloading (%s)", why);
		const DWORD tStart = GetTickCount();
		if (g_mod) {
			g_tick = nullptr;   // stop driving the old core
			rs::HandOff h{};
			const bool quiet = g_shut && g_shut(&h);
			if (quiet) {
				if (g_havePending) rs::ReleaseHandOff(g_pending);   // cannot happen while a core is loaded; never overwrite references
				g_pending = h; g_havePending = true;
				FreeLibrary(g_mod); DeleteFileW(g_copy);
			}
			else RS_LOG_ERROR("hot reload: old core could not be stopped safely and stays loaded (leaked on purpose)");
			g_mod = nullptr; g_init = nullptr; g_shut = nullptr; g_reloadKey = nullptr;
		}
		const DWORD tStopped = GetTickCount();
		if (!LoadCore(g_havePending ? &g_pending : nullptr)) g_lastFail = GetTickCount();
		RS_LOG_INFO("hot reload: took %lu ms to stop the old core and %lu ms to load and start the new one", tStopped - tStart, GetTickCount() - tStopped);
	}

	bool GameIsForeground()
	{
		DWORD pid = 0;
		GetWindowThreadProcessId(GetForegroundWindow(), &pid);
		return pid == GetCurrentProcessId();
	}

	struct ITask { virtual void Run() = 0; virtual void Destroy() = 0; };
	struct StubTask : ITask
	{
		void Run() override
		{
			if (g_tick) g_tick();
// the key is checked every frame (a tap is shorter than one second); only the file check below is throttled
			// F11 while no core is loaded, so a failed load can still be retried. A key that was just rebound and is
			// still held does not count as a press.
			const int vk = g_reloadKey ? g_reloadKey() : VK_F11;
			const bool key = vk > 0 && vk <= 255 && (GetAsyncKeyState(vk) & 0x8000) && GameIsForeground();
			const bool rebound = vk != g_keyLast;
			g_keyLast = vk;
			if (key && !g_keyPrev && !rebound) { g_keyPrev = true; Reload("hot reload key"); return; }
			g_keyPrev = key;
			const DWORD now = GetTickCount();
			if (now - g_lastPoll < 1000) return;
			g_lastPoll = now;

			FILETIME t{}; ULONGLONG size = 0;
			if (!GetBuildInfo(t, size) || size == 0) return;
			if (g_mod && CompareFileTime(&t, &g_loadedTime) == 0) return;      // nothing new
			if (!g_mod && now - g_lastFail < 3000) return;                      // a failed load is retried every 3 s
			const bool stable = CompareFileTime(&t, &g_seenTime) == 0 && size == g_seenSize;
			g_seenTime = t; g_seenSize = size;
			if (stable) Reload("new build");
		}
		void Destroy() override {}
	};
	StubTask g_task;
}

extern "C" __declspec(dllexport) bool SFSEPlugin_Load(const void* sfse)
{
	RS_LOG_INFO("---- Outpost Resource Map hot-reload stub loading");
	g_sfse = sfse;
	DeleteStaleCopies();
	if (!LoadCore(nullptr)) g_lastFail = GetTickCount();
	if (sfse) {
		auto* t = rs::sfse::TaskInterface(sfse);
		if (t && t->AddPermanentTask) t->AddPermanentTask(&g_task);
		else RS_LOG_WARN("hot reload: no SFSE task interface, the core will not be ticked");
	}
	return true;
}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }
