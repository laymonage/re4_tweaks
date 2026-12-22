#include <algorithm>
#include <cmath>
#include "../dllmain.h"
#include <Xinput.h>
#include "../Settings.h"
#include "VRCamera.h"
#include "XRInput.h"

// Presents the motion controllers to the game as its first gamepad, together with a real one if there is any
namespace
{
	decltype(&XInputGetState) XInputGetState_orig;

	SHORT MergeAxis(SHORT pad, float hand)
	{
		const auto value = (SHORT)(std::clamp(hand, -1.0f, 1.0f) * 32767);
		return std::abs((int)value) > std::abs((int)pad) ? value : pad;
	}

	DWORD WINAPI XInputGetState_hook(DWORD index, XINPUT_STATE* state)
	{
		const DWORD result = XInputGetState_orig(index, state);
		if (index != 0 || !state)
			return result;
		re4t::vr::Hand hands[2];
		re4t::vr::LocateHands(hands);
		if (!hands[0].tracked && !hands[1].tracked)
			return result;
		if (result != ERROR_SUCCESS)
			*state = {};

		XINPUT_GAMEPAD& pad = state->Gamepad;
		pad.sThumbLX = MergeAxis(pad.sThumbLX, hands[0].stick.x);
		pad.sThumbLY = MergeAxis(pad.sThumbLY, hands[0].stick.y);
		pad.sThumbRX = MergeAxis(pad.sThumbRX, hands[1].stick.x);
		pad.sThumbRY = MergeAxis(pad.sThumbRY, hands[1].stick.y);
		pad.bLeftTrigger = std::max(pad.bLeftTrigger, (BYTE)(std::clamp(hands[0].trigger, 0.0f, 1.0f) * 255));
		pad.bRightTrigger = std::max(pad.bRightTrigger, (BYTE)(std::clamp(hands[1].trigger, 0.0f, 1.0f) * 255));

		using namespace re4t::vr;
		constexpr struct { uint32_t button; WORD pad; } Shared[] = {
			{ ButtonA, XINPUT_GAMEPAD_A }, { ButtonB, XINPUT_GAMEPAD_B }, { ButtonX, XINPUT_GAMEPAD_X }, { ButtonY, XINPUT_GAMEPAD_Y },
			{ ButtonUp, XINPUT_GAMEPAD_DPAD_UP }, { ButtonDown, XINPUT_GAMEPAD_DPAD_DOWN },
			{ ButtonLeft, XINPUT_GAMEPAD_DPAD_LEFT }, { ButtonRight, XINPUT_GAMEPAD_DPAD_RIGHT },
		};
		for (int i = 0; i < 2; i++)
		{
			const Hand& hand = hands[i];
			for (const auto& s : Shared)
				if (hand.buttons & s.button)
					pad.wButtons |= s.pad;
			if (hand.buttons & ButtonStick)
				pad.wButtons |= i ? XINPUT_GAMEPAD_RIGHT_THUMB : XINPUT_GAMEPAD_LEFT_THUMB;
			if (hand.buttons & ButtonMenu) // the only one on some controllers is on the left
				pad.wButtons |= i ? XINPUT_GAMEPAD_START : XINPUT_GAMEPAD_BACK;
			// Squeezing stands in for the bumpers, which many controllers don't have
			if ((hand.buttons & ButtonBumper) || hand.squeeze > 0.7f)
				pad.wButtons |= i ? XINPUT_GAMEPAD_RIGHT_SHOULDER : XINPUT_GAMEPAD_LEFT_SHOULDER;
		}
		static DWORD packet = 0;
		state->dwPacketNumber = ++packet;
		return ERROR_SUCCESS;
	}
}

bool re4t::vr::InitGamepad()
{
	constexpr WORD GetStateOrdinal = 2;
	auto base = (uint8_t*)GetModuleHandleW(nullptr);
	auto headers = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
	const auto& dir = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	for (auto import = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); import->Name; import++)
	{
		if (_stricmp((const char*)base + import->Name, "XINPUT1_3.dll") || !import->OriginalFirstThunk)
			continue;
		auto name = (IMAGE_THUNK_DATA*)(base + import->OriginalFirstThunk);
		auto slot = (IMAGE_THUNK_DATA*)(base + import->FirstThunk);
		for (; name->u1.Ordinal; name++, slot++)
		{
			if (!IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal) || IMAGE_ORDINAL(name->u1.Ordinal) != GetStateOrdinal)
				continue;
			XInputGetState_orig = (decltype(XInputGetState_orig))slot->u1.Function;
			injector::WriteMemory(&slot->u1.Function, (DWORD)&XInputGetState_hook, true);
			return true;
		}
	}
	return false;
}
