// Outpost Resource Map - SFSE plugin for Starfield
// Shows which resources an outpost placed at the player's current position would be able to extract.
#include <windows.h>

#include "log.h"
#include "core_api.h"
#include "sfse_abi.h"
#include "version.h"

extern "C" __declspec(dllexport) constinit rs::sfse::PluginVersionData SFSEPlugin_Version = rs::sfse::MakeVersionData("Outpost Resource Map", rs::kPluginVersion);

extern "C" __declspec(dllexport) bool SFSEPlugin_Load(const void* sfse)
{
	RS_LOG_INFO("---- Outpost Resource Map " RS_VERSION_STRING " loading (exe base %p)", (void*)GetModuleHandleW(nullptr));
	if (!rs::CoreStart(sfse, true, nullptr)) {
		// The hooks were unwound, but the per-frame SFSE task is registered and lives in this module, so the DLL must stay loaded:
		// report success to SFSE instead of letting it unload code the game thread still calls.
		RS_LOG_ERROR("plugin: start failed, the overlay is disabled");
	}
	return true;
}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }
