// Hot-reload stub (developer build only). This is the DLL SFSE loads; it is never unloaded. It loads the real plugin ("core") from a
// temporary copy of the freshly built DLL, drives it from the SFSE per-frame task, and swaps in a new copy whenever the build output
// changes (or on F11), without restarting the game.
#include "core_api.h"
#include "core_path.h"
#include "log.h"

#include <windows.h>
#include <cstdint>
#include <cwchar>
#include <string>

// Mirrors SFSE::PluginVersionData (size 0x25C), see main.cpp.
struct PluginVersionData
{
	std::uint32_t dataVersion;
	std::uint32_t pluginVersion;
	char          pluginName[256];
	char          author[256];
	std::uint32_t addressIndependence;
	std::uint32_t structureIndependence;
	std::uint32_t compatibleVersions[16];
	std::uint32_t seVersionRequired;
	std::uint32_t reservedNonBreaking;
	std::uint32_t reservedBreaking;
};
static_assert(sizeof(PluginVersionData) == 0x25C);

extern "C" __declspec(dllexport) constinit PluginVersionData SFSEPlugin_Version = {
	1,
	(0u << 24) | (2u << 16) | (1u << 4),   // 0.2.1
	"Outpost Resource Map (hot reload)",
	"tuffant21",
	1 << 2,
	1 << 3,
	{ 0 },
	0, 0, 0
};

namespace
{
	struct SFSEInterface { std::uint32_t sfseVersion, runtimeVersion, interfaceVersion; void* (*QueryInterface)(std::uint32_t); };
	struct SFSETaskInterface { std::uint32_t interfaceVersion; void (*AddTask)(void*); void (*AddPermanentTask)(void*); };

	const void*     g_sfse = nullptr;
	HMODULE         g_mod = nullptr;
	wchar_t         g_copy[MAX_PATH]{};
	CoreInitFn      g_init = nullptr;
	CoreTickFn      g_tick = nullptr;
	CoreShutdownFn  g_shut = nullptr;
	int             g_generation = 0;
	FILETIME        g_loadedTime{};        // timestamp of the build output that is currently loaded
	FILETIME        g_seenTime{};          // timestamp seen on the previous poll (a change must be stable before it is loaded)
	ULONGLONG       g_seenSize = 0;
	DWORD           g_lastPoll = 0;
	DWORD           g_lastFail = 0;
	bool            g_keyPrev = false;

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
		if (!GetBuildInfo(t, size) || size == 0) { rs::Log("hot reload: core build not found at the expected path"); return false; }
		swprintf(g_copy, MAX_PATH, L"%sOutpostResourceMapCore_%lu_%d.dll", TempDir().c_str(), GetTickCount(), g_generation + 1);
		if (!CopyFileW(kCorePath, g_copy, FALSE)) { rs::Log("hot reload: could not copy the core (still being written?), will retry"); return false; }
		HMODULE m = LoadLibraryW(g_copy);
		if (!m) { rs::Log("hot reload: LoadLibrary failed (error %lu)", GetLastError()); DeleteFileW(g_copy); return false; }
		auto init = reinterpret_cast<CoreInitFn>(GetProcAddress(m, "Core_Init"));
		auto tick = reinterpret_cast<CoreTickFn>(GetProcAddress(m, "Core_Tick"));
		auto shut = reinterpret_cast<CoreShutdownFn>(GetProcAddress(m, "Core_Shutdown"));
		if (!init || !tick || !shut) { rs::Log("hot reload: core is missing its exports"); FreeLibrary(m); DeleteFileW(g_copy); return false; }
		g_mod = m; g_init = init; g_tick = tick; g_shut = shut;
		++g_generation;
		g_loadedTime = t;
		rs::Log("hot reload: ---- core #%d loaded (%llu bytes)", g_generation, size);
		g_init(g_sfse, in);
		return true;
	}

	void Reload(const char* why)
	{
		rs::Log("hot reload: reloading (%s)", why);
		const DWORD tStart = GetTickCount();
		rs::HandOff h{};
		bool haveHand = false;
		if (g_mod) {
			g_tick = nullptr;   // stop driving the old core
			const bool quiet = g_shut && g_shut(&h);
			haveHand = quiet;
			if (quiet) { FreeLibrary(g_mod); DeleteFileW(g_copy); }
			else rs::Log("hot reload: old core could not be stopped safely and stays loaded (leaked on purpose)");
			g_mod = nullptr; g_init = nullptr; g_shut = nullptr;
		}
		const DWORD tStopped = GetTickCount();
		if (!LoadCore(haveHand ? &h : nullptr)) g_lastFail = GetTickCount();
		rs::Log("hot reload: took %lu ms to stop the old core and %lu ms to load and start the new one", tStopped - tStart, GetTickCount() - tStopped);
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
			const bool key = (GetAsyncKeyState(VK_F11) & 0x8000) && GameIsForeground();
			if (key && !g_keyPrev) { g_keyPrev = true; Reload("F11"); return; }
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
	rs::Log("---- Outpost Resource Map hot-reload stub loading");
	g_sfse = sfse;
	DeleteStaleCopies();
	if (!LoadCore(nullptr)) g_lastFail = GetTickCount();
	if (sfse) {
		auto* i = static_cast<const SFSEInterface*>(sfse);
		auto* t = static_cast<SFSETaskInterface*>(i->QueryInterface ? i->QueryInterface(4) : nullptr);
		if (t && t->AddPermanentTask) t->AddPermanentTask(&g_task);
		else rs::Log("hot reload: no SFSE task interface, the core will not be ticked");
	}
	return true;
}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }
