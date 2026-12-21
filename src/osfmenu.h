#pragma once
namespace rs
{
	// The mod's page in OSF Settings (https://github.com/ozooma10/osf-settings), when that mod is installed. It edits controls.ini and
	// settings.ini; those stay the only saved settings.

	// Render thread, once per frame: registers the page, applies what was changed in the menu, and shows in-game toggles on the page.
	void OsfMenuFrame();
	// Removes the page. No frame may be running. False when OSF still holds the save callback (the module must then stay loaded).
	bool OsfMenuStop();
}
