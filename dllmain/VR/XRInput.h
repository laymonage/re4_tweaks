#pragma once
#include <cstdint>
#include <openxr/openxr.h>

// Motion controllers. Everything here is optional: without them the game is played with a gamepad.
namespace re4t::vr
{
	enum Button : uint32_t
	{
		ButtonA = 1, ButtonB = 2, ButtonX = 4, ButtonY = 8, ButtonStick = 0x10, ButtonBumper = 0x20, ButtonMenu = 0x40,
		ButtonUp = 0x80, ButtonDown = 0x100, ButtonLeft = 0x200, ButtonRight = 0x400,
	};

	struct Hand
	{
		bool tracked = false;
		XrPosef grip = {}, aim = {}; // in the same space as View::head
		float trigger = 0, squeeze = 0;
		XrVector2f stick = {};
		uint32_t buttons = 0;
	};

	// Name of the Steam Frame controllers' extension if the runtime has it, otherwise nullptr
	const char* FrameControllerExtension();

	// Session thread. A failure only means there are no motion controllers.
	bool CreateActions(XrInstance instance, bool hasFrameControllers);
	bool AttachActions(XrSession session);
	void SyncActions();

	// Adds the motion controllers to the game's gamepad
	bool InitGamepad();

	// left (0), right (1)
	void ReadHands(XrSpace space, XrTime time, Hand (&hands)[2]);
}
