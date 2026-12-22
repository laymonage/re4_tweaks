#include <atomic>
#include <cstring>
#include <string>
#include <vector>
#include "../dllmain.h"
#include "XRInput.h"

using namespace re4t::vr;

namespace
{
	XrInstance s_instance = XR_NULL_HANDLE;
	XrSession s_session = XR_NULL_HANDLE;
	XrActionSet s_actionSet = XR_NULL_HANDLE;
	XrPath s_hands[2];
	std::atomic<bool> s_attached = false;

	XrAction s_grip, s_aim, s_trigger, s_squeeze, s_stick;
	XrSpace s_gripSpaces[2], s_aimSpaces[2];

	struct ButtonAction
	{
		Button button;
		const char* name;
		XrAction action;
	} s_buttons[] = {
		{ ButtonA, "a" }, { ButtonB, "b" }, { ButtonX, "x" }, { ButtonY, "y" }, { ButtonStick, "stick_click" }, { ButtonBumper, "bumper" },
		{ ButtonMenu, "menu" }, { ButtonUp, "up" }, { ButtonDown, "down" }, { ButtonLeft, "left" }, { ButtonRight, "right" },
	};

	bool Ok(XrResult r, const char* what)
	{
		if (XR_SUCCEEDED(r))
			return true;
		spd::log()->error("[VR] controllers: {} failed ({})", what, (int)r);
		return false;
	}

	XrPath Path(const std::string& s)
	{
		XrPath path = XR_NULL_PATH;
		xrStringToPath(s_instance, s.c_str(), &path);
		return path;
	}

	bool CreateAction(XrAction& action, const char* name, XrActionType type)
	{
		XrActionCreateInfo info{ XR_TYPE_ACTION_CREATE_INFO };
		strcpy_s(info.actionName, name);
		strcpy_s(info.localizedActionName, name);
		info.actionType = type;
		info.countSubactionPaths = 2;
		info.subactionPaths = s_hands;
		return Ok(xrCreateAction(s_actionSet, &info, &action), name);
	}

	XrAction ButtonOf(Button button)
	{
		for (const auto& b : s_buttons)
			if (b.button == button)
				return b.action;
		return XR_NULL_HANDLE;
	}

	struct Binding
	{
		XrAction action;
		const char* path; // starting with l/ or r/ for one hand only
	};

	XrResult Suggest(XrPath profile, const std::vector<XrActionSuggestedBinding>& bindings)
	{
		XrInteractionProfileSuggestedBinding info{ XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING };
		info.interactionProfile = profile;
		info.countSuggestedBindings = (uint32_t)bindings.size();
		info.suggestedBindings = bindings.data();
		return xrSuggestInteractionProfileBindings(s_instance, &info);
	}

	// A single unknown path makes the runtime reject a whole profile, so each is tried by itself first
	bool SuggestProfile(const char* name, std::vector<Binding> bindings)
	{
		for (Binding pose : { Binding{ s_grip, "grip/pose" }, Binding{ s_aim, "aim/pose" } })
			bindings.push_back(pose);
		const XrPath profile = Path(std::string("/interaction_profiles/") + name);
		std::vector<XrActionSuggestedBinding> accepted;
		std::string rejected;
		for (const auto& b : bindings)
			for (int hand = 0; hand < 2; hand++)
			{
				const bool oneHand = b.path[1] == '/';
				if (oneHand && b.path[0] != "lr"[hand])
					continue;
				const std::string path = std::string(hand ? "/user/hand/right/input/" : "/user/hand/left/input/") + (b.path + (oneHand ? 2 : 0));
				const XrActionSuggestedBinding binding{ b.action, Path(path) };
				if (XR_SUCCEEDED(Suggest(profile, { binding })))
					accepted.push_back(binding);
				else
					rejected += " " + path.substr(11);
			}
		const bool ok = !accepted.empty() && XR_SUCCEEDED(Suggest(profile, accepted));
		spd::log()->info("[VR] controller profile {}: {} inputs{}{}", name, ok ? accepted.size() : 0, rejected.empty() ? "" : ", not available:", rejected);
		return ok;
	}

	template <typename State, typename Function>
	State Read(Function function, XrStructureType type, XrAction action, int hand)
	{
		XrActionStateGetInfo info{ XR_TYPE_ACTION_STATE_GET_INFO };
		info.action = action;
		info.subactionPath = s_hands[hand];
		State state{ type };
		if (XR_FAILED(function(s_session, &info, &state)) || !state.isActive)
			state = { type };
		return state;
	}

	bool LocatePose(XrSpace space, XrSpace base, XrTime time, XrPosef& pose)
	{
		XrSpaceLocation location{ XR_TYPE_SPACE_LOCATION };
		constexpr XrSpaceLocationFlags valid = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
		if (XR_FAILED(xrLocateSpace(space, base, time, &location)) || (location.locationFlags & valid) != valid)
			return false;
		pose = location.pose;
		return true;
	}
}

const char* re4t::vr::FrameControllerExtension()
{
	constexpr const char* Name = "XR_VALVE_frame_controller_interaction";
	uint32_t n = 0;
	xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr);
	std::vector<XrExtensionProperties> extensions(n, { XR_TYPE_EXTENSION_PROPERTIES });
	xrEnumerateInstanceExtensionProperties(nullptr, n, &n, extensions.data());
	for (const auto& e : extensions)
		if (!strcmp(e.extensionName, Name))
			return Name;
	return nullptr;
}

bool re4t::vr::CreateActions(XrInstance instance, bool hasFrameControllers)
{
	s_instance = instance;
	s_hands[0] = Path("/user/hand/left");
	s_hands[1] = Path("/user/hand/right");

	XrActionSetCreateInfo info{ XR_TYPE_ACTION_SET_CREATE_INFO };
	strcpy_s(info.actionSetName, "game");
	strcpy_s(info.localizedActionSetName, "Game");
	if (!Ok(xrCreateActionSet(instance, &info, &s_actionSet), "action set") ||
		!CreateAction(s_grip, "grip", XR_ACTION_TYPE_POSE_INPUT) || !CreateAction(s_aim, "aim", XR_ACTION_TYPE_POSE_INPUT) ||
		!CreateAction(s_trigger, "trigger", XR_ACTION_TYPE_FLOAT_INPUT) || !CreateAction(s_squeeze, "squeeze", XR_ACTION_TYPE_FLOAT_INPUT) ||
		!CreateAction(s_stick, "stick", XR_ACTION_TYPE_VECTOR2F_INPUT))
		return false;
	for (auto& b : s_buttons)
		if (!CreateAction(b.action, b.name, XR_ACTION_TYPE_BOOLEAN_INPUT))
			return false;

	const XrAction a = ButtonOf(ButtonA), b = ButtonOf(ButtonB), x = ButtonOf(ButtonX), y = ButtonOf(ButtonY), menu = ButtonOf(ButtonMenu),
		click = ButtonOf(ButtonStick), bumper = ButtonOf(ButtonBumper);
	bool any = false;
	if (hasFrameControllers)
		any |= SuggestProfile("valve/frame_controller_valve", { { s_trigger, "trigger/value" }, { s_squeeze, "squeeze/value" }, { s_stick, "thumbstick" },
			{ click, "thumbstick/click" }, { bumper, "bumper/click" }, { a, "r/a/click" }, { b, "r/b/click" }, { x, "r/x/click" }, { y, "r/y/click" },
			{ menu, "r/menu/click" }, { menu, "l/view/click" }, { ButtonOf(ButtonUp), "l/dpad_up/click" }, { ButtonOf(ButtonDown), "l/dpad_down/click" },
			{ ButtonOf(ButtonLeft), "l/dpad_left/click" }, { ButtonOf(ButtonRight), "l/dpad_right/click" } });
	any |= SuggestProfile("oculus/touch_controller", { { s_trigger, "trigger/value" }, { s_squeeze, "squeeze/value" }, { s_stick, "thumbstick" },
		{ click, "thumbstick/click" }, { a, "r/a/click" }, { b, "r/b/click" }, { x, "l/x/click" }, { y, "l/y/click" }, { menu, "l/menu/click" } });
	any |= SuggestProfile("valve/index_controller", { { s_trigger, "trigger/value" }, { s_squeeze, "squeeze/value" }, { s_stick, "thumbstick" },
		{ click, "thumbstick/click" }, { a, "r/a/click" }, { b, "r/b/click" }, { x, "l/a/click" }, { y, "l/b/click" } });
	return any;
}

bool re4t::vr::AttachActions(XrSession session)
{
	s_session = session;
	for (int hand = 0; hand < 2; hand++)
	{
		XrActionSpaceCreateInfo info{ XR_TYPE_ACTION_SPACE_CREATE_INFO };
		info.subactionPath = s_hands[hand];
		info.poseInActionSpace.orientation.w = 1;
		info.action = s_grip;
		if (!Ok(xrCreateActionSpace(session, &info, &s_gripSpaces[hand]), "grip space"))
			return false;
		info.action = s_aim;
		if (!Ok(xrCreateActionSpace(session, &info, &s_aimSpaces[hand]), "aim space"))
			return false;
	}
	XrSessionActionSetsAttachInfo attach{ XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO };
	attach.countActionSets = 1;
	attach.actionSets = &s_actionSet;
	s_attached = Ok(xrAttachSessionActionSets(session, &attach), "attaching");
	return s_attached;
}

void re4t::vr::SyncActions()
{
	if (!s_attached)
		return;
	const XrActiveActionSet active{ s_actionSet, XR_NULL_PATH };
	XrActionsSyncInfo info{ XR_TYPE_ACTIONS_SYNC_INFO };
	info.countActiveActionSets = 1;
	info.activeActionSets = &active;
	xrSyncActions(s_session, &info); // fails harmlessly while the SteamVR menu is open
}

void re4t::vr::ReadHands(XrSpace space, XrTime time, Hand (&hands)[2])
{
	for (int i = 0; i < 2; i++)
	{
		Hand& hand = hands[i] = {};
		if (!s_attached)
			continue;
		hand.tracked = LocatePose(s_gripSpaces[i], space, time, hand.grip) && LocatePose(s_aimSpaces[i], space, time, hand.aim);
		hand.trigger = Read<XrActionStateFloat>(xrGetActionStateFloat, XR_TYPE_ACTION_STATE_FLOAT, s_trigger, i).currentState;
		hand.squeeze = Read<XrActionStateFloat>(xrGetActionStateFloat, XR_TYPE_ACTION_STATE_FLOAT, s_squeeze, i).currentState;
		hand.stick = Read<XrActionStateVector2f>(xrGetActionStateVector2f, XR_TYPE_ACTION_STATE_VECTOR2F, s_stick, i).currentState;
		for (const auto& b : s_buttons)
			if (Read<XrActionStateBoolean>(xrGetActionStateBoolean, XR_TYPE_ACTION_STATE_BOOLEAN, b.action, i).currentState)
				hand.buttons |= b.button;
	}
}
