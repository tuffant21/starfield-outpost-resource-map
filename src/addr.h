#pragma once
#include <cstdint>

// Version-independent access to game addresses.
//
// Code refers to things by Address Library ID. At start-up the file Data\SFSE\Plugins\versionlib-<ver>-0.bin that matches the
// running game is loaded and IDs are translated to addresses. Classes (vtables) can also be found from their RTTI type names,
// which survive game updates and need no library at all.
namespace rs::addr
{
	enum Id : std::uint32_t
	{
		QueryAt          = 51930,    // resource lookup: queryAt(mgr, pos, out)
		GetPlanet        = 52188,    // getPlanet(ref, planetId*, other*)
		Free             = 37286,    // engine free(unused, ptr)
		SurfaceMapUpdate = 94986,    // StarMap::SurfaceMapState per-frame update
		GlobalG          = 937609,   // global: world/planet service pointer
		BoundsObject     = 883589,   // global: object holding the surface map centre cell
		BoundsK          = 916832,   // global setting (int): half-size of the surface map terrain in 100 m cells
		BoundsMargin     = 916835,   // global setting (float): inset from that edge in metres
		PlayerVtable     = 452447,   // PlayerCharacter vtable
		SurfaceMapVtable = 447074,   // StarMap::SurfaceMapState vtable
		PlayerPointer    = 883420,   // global: pointer to the live PlayerCharacter (null until a game is loaded)
		PlayerCamera     = 937788,
		UiGlobal         = 937580,   // global: the game UI object (menu stack)
		// Scaleform GFx::Value::ObjectInterface (the objects of a menu movie); used by menuui.cpp
		GfxObjectRelease = 169746,
		GfxHasMember     = 169747,
		GfxSetText       = 169782,
		GfxGetMember     = 169748,
		GfxSetMember     = 169749,
		GfxInvoke        = 169750,
		GfxVisitMembers  = 169753,
		GfxAttachMovie   = 169785,
		// developer probe (inputprobe.cpp): the game's own device state
		InputDeviceMgr   = 937644,   // global: BSInputDeviceManager singleton pointer
		SettingGamepadEnable = 929482,   // setting bGamepadEnable:General
		SettingKbmDisabled   = 929485,   // setting bKeyboardMouseDisabled:General
	};

	// packedRuntime = the runtime version SFSE reports (major<<24 | minor<<16 | build<<4 | sub). Never fails hard.
	void Init(std::uint32_t packedRuntime);

	// Absolute address for an ID, or 0 when unknown for this game version.
	std::uintptr_t Resolve(Id id);

	// Reads one pointer-sized value; false when the address is not readable (guarded, never faults).
	bool ReadPtr(std::uintptr_t address, std::uintptr_t& out);

	// The RTTI class name of a polymorphic object (for example ".?AVNiNode@@") into `out`; "?" and false when it cannot be read.
	bool RttiNameOf(std::uintptr_t object, char* out, int cap);

	// Absolute address of the primary vtable of the class with this RTTI name (e.g. ".?AVPlayerCharacter@@"), or 0.
	std::uintptr_t FindVtableByRtti(const char* rttiName);

	// Every vtable of a class with its subobject offset (offset 0 = the primary one); the others belong to base classes at that offset inside the object. Returns the count.
	struct VtableAt { std::uint32_t offset; std::uintptr_t vtable; };
	int FindAllVtablesByRtti(const char* rttiName, VtableAt* out, int max);

	// Writes one line per ID (and how it was resolved) to the log.
	void LogSelfTest();
}
