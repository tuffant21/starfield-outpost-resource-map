// Outpost Resource Map - SFSE plugin for Starfield
// Shows which resources an outpost placed at the player's current position would be able to extract.
#include <windows.h>
#include <cstdint>
#include <cstring>

#include "log.h"
#include "overlay.h"
#include "resources.h"
#include "surfacemap.h"
#include "depthcap.h"
#include "camera.h"

namespace
{
	constexpr std::uint32_t Pack(std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d)
	{
		return ((a & 0xFF) << 24) | ((b & 0xFF) << 16) | ((c & 0xFFF) << 4) | (d & 0xF);
	}
}

// Mirrors SFSE::PluginVersionData (size 0x25C).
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
Pack(0, 1, 0, 0),
	"Outpost Resource Map",
"tuffant21",
	1 << 2,  // kAddressIndependence_AddressLibraryV2: every address comes from the Address Library (1.15.216+) or RTTI
	1 << 3,  // kStructureIndependence_1_14_70_Layout: game structure offsets are validated at run time and features switch off if they fail
	{ 0 },   // no fixed version list: SFSE only needs versionlib-<ver>-0.bin to exist
	0, 0, 0
};

extern "C" __declspec(dllexport) bool SFSEPlugin_Load(const void* sfse)
{
	rs::Log("---- Outpost Resource Map 0.1.0 loading (exe base %p)", (void*)GetModuleHandleW(nullptr));
	rs::InitWithSFSE(sfse);
	rs::InstallOverlay();
	rs::InstallSurfaceMapHook();
	rs::InstallDepthTracking();
	rs::InstallViewModeHook();
	return true;
}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID) { return TRUE; }
