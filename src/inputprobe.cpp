#include "inputprobe.h"

#ifdef ORM_DEV_PROBE
#include "addr.h"
#include "log.h"
#include "scaleform.h"

#include <windows.h>
#include <cstdio>
#include <cstring>

namespace rs
{
	namespace
	{
		// guarded reads of game memory (the layouts are the ones the research notes decoded for 1.16.244: nothing here is trusted)
		bool ReadBytes(std::uintptr_t address, std::uint8_t* out, int n)
		{
			__try { std::memcpy(out, reinterpret_cast<const void*>(address), n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		std::uint8_t ByteAt(std::uintptr_t base, int off)
		{
			std::uint8_t b = 0xEE;   // 0xEE: not readable
			ReadBytes(base + off, &b, 1);
			return b;
		}

		void Hex16(std::uintptr_t address, char* out, int cap)   // the first 16 bytes of a game object as hex, or "unreadable"
		{
			std::uint8_t b[16];
			if (!address || !ReadBytes(address, b, 16)) { std::snprintf(out, cap, "unreadable"); return; }
			int p = 0;
			for (int i = 0; i < 16 && p + 3 < cap; ++i) p += std::snprintf(out + p, cap - p, "%02X", b[i]);
		}

		// uiPlatform / uiController of a menu's root object (-1: no such member), through the guarded movie access
		void PlatformOf(void* menu, double& plat, double& ctrl)
		{
			plat = ctrl = -2;   // -2: the menu is not open
			if (!menu) return;
			gfx::Ref r;
			if (!r.Resolve(menu, "")) { plat = ctrl = -3; return; }   // -3: no root object
			plat = r.Num("uiPlatform", -1);
			ctrl = r.Num("uiController", -1);
		}

		DWORD g_lastSample = 0;
		char  g_lastLine[400] = {};
		std::uint32_t g_lastDevice = 99;
		int   g_events = 0;
	}

	void InputProbeSample(void* menu, const char* where)
	{
		const DWORD now = GetTickCount();
		if (now - g_lastSample < 50) return;
		g_lastSample = now;

		double hudP, hudC, menuP, menuC;
		PlatformOf(gfx::FindMenu(".?AVHUDMenu@@"), hudP, hudC);
		PlatformOf(menu, menuP, menuC);

		std::uintptr_t mgr = 0;
		const std::uintptr_t mgrGlobal = addr::Resolve(addr::InputDeviceMgr);
		if (mgrGlobal) addr::ReadPtr(mgrGlobal, mgr);
		char gp[40], kbm[40];
		Hex16(addr::Resolve(addr::SettingGamepadEnable), gp, sizeof(gp));
		Hex16(addr::Resolve(addr::SettingKbmDisabled), kbm, sizeof(kbm));

		char line[400];
		std::snprintf(line, sizeof(line), "hud(plat=%g ctrl=%g) %s(plat=%g ctrl=%g) mgr+60=%02X +96=%02X +97=%02X bGamepadEnable=%s bKeyboardMouseDisabled=%s",
			hudP, hudC, where, menuP, menuC, mgr ? ByteAt(mgr, 0x60) : 0xEE, mgr ? ByteAt(mgr, 0x96) : 0xEE, mgr ? ByteAt(mgr, 0x97) : 0xEE, gp, kbm);
		if (std::strcmp(line, g_lastLine) == 0) return;
		std::strcpy(g_lastLine, line);
		Log("probe: t=%lu %s", static_cast<unsigned long>(now), line);
	}

	void InputProbeEvent(std::uint32_t device, std::uint32_t type)
	{
		if (device == g_lastDevice || g_events >= 400) return;
		g_lastDevice = device;
		++g_events;
		Log("probe: t=%lu input event device=%u (0 keyboard, 1 mouse, 2 gamepad) type=%u", static_cast<unsigned long>(GetTickCount()), device, type);
	}
}
#endif
