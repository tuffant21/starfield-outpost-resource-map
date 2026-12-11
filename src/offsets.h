#pragma once
// Game structure offsets.
//
// Functions, globals and class tables are never fixed: they come from the Address Library (addr.h) or from RTTI names. What the Address
// Library cannot translate is the layout of game structures, so the byte offsets of the fields this mod reads are collected here, each with
// where it comes from. All reads are done through SEH-guarded helpers and validated at run time (a feature switches itself off when a check
// fails), and the self-test in the log shows which checks passed.
namespace rs::off
{
	// --- TESForm / TESObjectREFR / PlayerCharacter
	// Source: CommonLibSF TESForm.h `formID // 28`. Run-time check: the player's form id must read 0x14.
	constexpr int kFormId = 0x28;
	// Source: CommonLibSF TESObjectREFR.h `OBJ_REFR data // 80` = { NiPoint3 angle // 00, NiPoint3 location // 0C }.
	// Run-time check: the position must be finite and sane (Prepare); the rotation must be within +/- 7 rad.
	constexpr int kRefAngleZ = 0x88;     // rotation about the vertical axis: 0x80 + 8
	constexpr int kRefLocationX = 0x8C;  // x, then y (+4), z (+8): 0x80 + 0x0C

	// --- BGSResource (the "resource" form returned by the vein lookup)
	// Source: CommonLibSF BGSResource.h `BGSEditorID formEditorID // A8`; the editor id string pointer is the second qword of that object.
	// Run-time check: the string must start with "Res" to be treated as a resource (ParseEdid).
	constexpr int kResourceEditorIdStr = 0xB0;

	// --- BSFixedString pool entry (engine string pool): flags, indirection pointer, characters
	// Found by reverse engineering (not in CommonLibSF). Run-time check: bounded reads, empty string on any failure.
	constexpr int kPoolFlags = 0x14, kPoolIndirect = 0x08, kPoolChars = 0x18;

	// --- world service global "G" (planet and resource manager)
	// Found by reverse engineering (not in CommonLibSF). Run-time check: planet id must match getPlanet(), manager must be non-null (Prepare).
	constexpr int kWorldPlanetId = 0x80, kWorldResourceMgr = 0x130;

	// --- Surface Map (StarMap::SurfaceMapState) controller, camera parameter object and NiCamera
	// Found by reverse engineering (not in CommonLibSF). Run-time checks: finite values, camera distance in range, projection rows
	// normalised (see GetSurfaceMapCamera).
	constexpr int kSmParams = 0x78;          // controller -> camera parameter object
	constexpr int kSmTarget = 0x30;          // params: target x,y,z
	constexpr int kSmCameraPos = 0x50;       // params: camera x,y,z
	constexpr int kSmDistance = 0x64;        // params: camera distance
	constexpr int kSmNiCamera = 0x20;        // params -> NiCamera
	constexpr int kNiCameraProj = 0x180;     // NiCamera: four view-projection rows (x, y, depth, w)
	constexpr int kSmBoundsCellX = 0x130, kSmBoundsCellY = 0x134;   // bounds object: centre cell (fallback +0xC4 / +0xC8 when unset)
	constexpr int kSmBoundsCellXAlt = 0xC4, kSmBoundsCellYAlt = 0xC8;

	// --- NiAVObject (all scene nodes, including NiCamera): world transform = 3 rotation rows then the translation, 16 bytes each
	// Run-time check: rotation rows must be unit length (camera.cpp).
	constexpr int kNiWorldTransform = 0x80;

	// --- The game's live camera: PlayerCamera (a TESCamera) -> cameraRoot (NiNode) -> NiCamera child
	// Layouts from CommonLibSF (TESCamera.h, NiAVObject.h); the same chain is used by other Starfield plugins. Run-time checks in camera.cpp:
	// the child must have the NiCamera vtable and its parent pointer must be the root.
	constexpr int kCameraRoot = 0x08;        // TESCamera: cameraRoot (NiNode*)
	constexpr int kNiParent = 0x38;          // NiAVObject: parent node
}
