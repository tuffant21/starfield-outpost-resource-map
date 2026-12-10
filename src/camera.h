#pragma once
namespace rs
{
	// Hooks the player's "IsFirstPerson" update so the first/third person state is known the moment it changes. Call after MinHook is initialised.
	bool InstallViewModeHook();

	// Yaw (radians, 0 = north, clockwise) of the game's live viewport camera for the current view (first or third person), as opposed to the
	// direction the player body faces. Returns false while no suitable camera is known (use the player's heading meanwhile).
	bool GetCameraYaw(float* yawRad);
}
