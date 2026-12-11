#pragma once
namespace rs
{
	// Yaw (radians, 0 = north, clockwise) of the game's live camera - the view the player sees in first person, third person, vehicles and ships -
	// as opposed to the direction the player body faces. Read from the PlayerCamera singleton's NiCamera (see camera.cpp). Returns false while the camera
	// cannot be read (no game loaded, unsupported game version); use the player's heading meanwhile. Render thread only.
	bool GetCameraYaw(float* yawRad);
}
