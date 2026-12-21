// C exports of the reloadable core (hot-reload build only). The permanent stub loads this DLL and calls these.
#include "core_api.h"
#include "keybinds.h"
#include <windows.h>

extern "C"
{
	__declspec(dllexport) bool Core_Init(const void* sfse, const rs::HandOff* in) { return rs::CoreStart(sfse, false, in); }
	__declspec(dllexport) void Core_Tick() { rs::CoreTick(); }
	__declspec(dllexport) int Core_ReloadKey() { return rs::GetKeys().reload; }
	__declspec(dllexport) bool Core_Shutdown(rs::HandOff* out) { return rs::CoreStop(out); }
}
