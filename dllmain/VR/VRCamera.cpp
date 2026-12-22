#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>
#include "../dllmain.h"
#include "../Game.h"
#include "../Settings.h"
#include "../Patches.h"
#include "VRCamera.h"
#include "XRInput.h"
#include "VRMath.h"

using namespace re4t::vr;

namespace
{
	// The projection matrix is recorded into the render queue, so it also carries which view a frame was made for: element
	// [3][0], always 0 otherwise, holds a number far too small to affect the image.
	constexpr uint32_t TagBits = 0x10000000, TagMask = 0xFFFFFF00;
	View s_views[64];
	uint32_t s_nextView = 0;

	CAMERA s_original; // what the game had before we changed it
	bool s_changed = false;

	void(__fastcall* CameraControl_Check_orig)(void* self, void* edx);
	void(__fastcall* VIEW_move_orig)(void* self, void* edx);
	void(__cdecl* TaskScheduler_orig)();
	void* s_viewObject = nullptr;
	bool s_cameraMoved = false;
	bool s_paused = false; // paused in the world, which stays visible behind the options menu

	void** s_loadScreen; // cCard*, only exists while the load or save screen is open

	constexpr uint32_t HeadPart = 4, ChestPart = 2; // the same for all playable characters' skeletons

	cParts* GetPart(cModel* model, uint32_t index)
	{
		cParts* part = model->childParts_F4;
		while (part && index--)
			part = part->nextParts_F4;
		return part;
	}

	// cPlayer::r_no_1_FD, while r_no_0_FC is 0
	enum PlayerState : uint8_t { Idle, Walk, Back, Run, Turn, Turn180, Weapon, Aux = 10, Knife = 11, Boat = 15, Ladder = 16, Whistle = 20 };

	// Standing, moving or aiming, all under the player's control
	bool IsControlled(const cPlayer* player)
	{
		return player->r_no_0_FC == 0 && (player->r_no_1_FD <= Weapon || player->r_no_1_FD == Knife);
	}

	bool IsScopeCamera()
	{
		const uint8_t mode = CamCtrl->r0_34;
		return mode == 0xC || mode == 0x10 || mode == 0x12; // binoculars, scope, mounted gun
	}

	bool s_extraCamera = false; // the game uses another camera than its usual one

	// Moves with the player, in the game's own view
	bool IsFollowCamera()
	{
		switch (CamCtrl->r0_34)
		{
		case 0xA: // follows the player
		case 0xB: // looks at the player on the ground
		case 0xD: // looks down at an enemy
		case 0xF: // pushing something
		case 0x11: // moves with an animation
			return true;
		}
		return false;
	}

	// Whether the view is through the character's eyes. The game's own camera is used for scopes, ladders, and scripted
	// moments in which the player has no control.
	bool IsFirstPerson()
	{
		cPlayer* player = PlayerPtr();
		if (!re4t::cfg->bVRFirstPerson || !player || !GetPart(player, HeadPart) || IsScopeCamera())
			return false;
		if (IsControlled(player))
		{
			// Showing something else in the room. Cameras fixed to a place are also used while the player can move.
			const bool stopped = (GlobalPtr()->flags_STOP_0_170[0] & 0x90000000) != 0; // SPF_KEY, SPF_PL
			return !re4t::cfg->bVRCinemaPans || !(s_extraCamera || (stopped && !IsFollowCamera()));
		}
		const int cinema = re4t::cfg->iVRCinemaActions;
		if (player->r_no_0_FC != 0)
			return cinema < 2 || (!s_extraCamera && IsFollowCamera());
		switch (player->r_no_1_FD)
		{
		case Ladder:
			return cinema < 1;
		case Boat:
			return IsFollowCamera();
		case Aux:
		case Whistle:
			return true;
		}
		return cinema < 2;
	}

	bool IsCutscene()
	{
		GLOBAL_WK* pG = GlobalPtr();
		return FlagIsSet(pG->flags_STATUS_0_501C, uint32_t(Flags_STATUS::STA_MOVIE_ON)) ||
			FlagIsSet(pG->flags_STATUS_0_501C, uint32_t(Flags_STATUS::STA_MOVIE2_ON)) ||
			EvtMgr->IsAliveEvt(EvtMgr->NowExeEvtName_1C, 0, AliveEvtType::AliveEvtTypeNormal);
	}

	// Cameras that move by themselves are shown like a film, not from inside
	bool IsGameCamera()
	{
		return re4t::cfg->bVRFirstPerson ? !IsFirstPerson() : IsScopeCamera();
	}

	bool IsInWorld()
	{
		const auto routine = (GLOBAL_WK::Routine0)GlobalPtr()->Rno0_20;
		return PlayerPtr() && (routine == GLOBAL_WK::Routine0::MainLoop || (s_paused && routine == GLOBAL_WK::Routine0::Option));
	}

	bool UseVirtualScreen()
	{
		return !IsInWorld() || SubScreenWk->open_flag_2C != 0 || *s_loadScreen || IsCutscene() || IsGameCamera();
	}

	// Where the player's head counts as straight ahead at the character's eye height
	XrPosef s_centre = { { 0, 0, 0, 1 }, { 0, 0, 0 } };

	// First person. Directions are the game's: forward is (sin, cos), and turning left increases them.
	float s_roomYaw = 0;       // which way s_centre faces in the game's world
	float s_headYaw = 0;       // which way the player looks
	float s_headPitch = 0;     // up is positive
	bool s_handAims = false;   // the right motion controller points the gun
	float s_handYaw = 0, s_handPitch = 0;
	float s_headTurn = 0;      // how far the head turned since the last frame
	bool s_align = true;       // face the way the character does, after the game's own camera or a jump to another place
	View s_view;               // this frame's head pose
	bool s_steering = false;   // the head and stick control the character this frame
	constexpr float EyeHeight = 1650, EyeForward = 80, HeadToEyes = 70; // from the feet; from the head bone

	float WrapAngle(float a) { return std::remainder(a, 6.2831853f); }

	XrQuaternionf YawRotation(float yaw) { return { 0, std::sin(yaw / 2), 0, std::cos(yaw / 2) }; }

	float GetYaw(const XrQuaternionf& q)
	{
		XrVector3f forward = Rotate(q, { 0, 0, -1 });
		if (std::abs(forward.y) > 0.9f) // nearly straight up or down, where the top of the head tells more
		{
			const XrVector3f up = Rotate(q, { 0, 1, 0 });
			forward = up * (forward.y > 0 ? -1.0f : 1.0f);
		}
		return std::atan2(-forward.x, -forward.z);
	}

	float FrameSeconds() { return GlobalPtr()->deltaTime_70 / 30.0f; }

	// Headset room to game world. OpenXR's forward is -z, the game's is +z.
	XrVector3f RoomToWorld(const XrVector3f& v) { return Rotate(YawRotation(s_roomYaw + 3.1415927f), v); }

	// The player's eyes relative to the character's feet, ignoring height, in game units
	XrVector3f GetEyeOffset(const View& view)
	{
		const XrVector3f p = Rotate(Conjugate(s_centre.orientation), view.head.position - s_centre.position) * UnitsPerMetre;
		const XrVector3f w = RoomToWorld({ p.x, 0, p.z });
		return { w.x + std::sin(s_roomYaw) * EyeForward, 0, w.z + std::cos(s_roomYaw) * EyeForward };
	}

	void SetEyeOffset(const View& view, const XrVector3f& offset)
	{
		const XrVector3f w = { offset.x - std::sin(s_roomYaw) * EyeForward, 0, offset.z - std::cos(s_roomYaw) * EyeForward };
		const XrVector3f p = Rotate(s_centre.orientation, Rotate(YawRotation(-s_roomYaw - 3.1415927f), w)) * (1 / UnitsPerMetre);
		s_centre.position.x = view.head.position.x - p.x;
		s_centre.position.z = view.head.position.z - p.z;
	}

	// Makes the player's current position the centre, looking in the given direction
	void Centre(const View& view, float worldYaw, bool height)
	{
		const float y = height ? view.head.position.y : s_centre.position.y;
		s_centre = { YawRotation(GetYaw(view.head.orientation)), { view.head.position.x, y, view.head.position.z } };
		s_roomYaw = s_headYaw = worldYaw;
	}

	// Turns the world around the player's eyes
	void TurnRoom(float angle)
	{
		const XrVector3f offset = GetEyeOffset(s_view);
		s_roomYaw = WrapAngle(s_roomYaw + angle);
		s_headYaw = WrapAngle(s_headYaw + angle);
		SetEyeOffset(s_view, offset);
	}

	// When the player really steps away from the character, the body follows. The game's collision checks can hold it back,
	// so how far the room moves with it is only known once the game is done with the character.
	struct
	{
		bool active = false;
		Vec from;
		float x, z, length; // direction
		bool walking;
	} s_follow;

	void FollowPlayer(cPlayer* player, bool walking)
	{
		constexpr float Slack = 40, MaxStep = 100;
		const XrVector3f eye = GetEyeOffset(s_view);
		const float x = eye.x - std::sin(s_headYaw) * EyeForward, z = eye.z - std::cos(s_headYaw) * EyeForward;
		const float away = std::hypot(x, z);
		if (away <= Slack)
			return;
		s_follow = { true, player->pos_94, x / away, z / away, std::min(away - Slack, MaxStep), walking };
		player->pos_94.x += s_follow.x * s_follow.length;
		player->pos_94.z += s_follow.z * s_follow.length;
	}

	void FinishFollowing()
	{
		if (!s_follow.active)
			return;
		s_follow.active = false;
		const Vec pos = PlayerPtr()->pos_94;
		const float dx = pos.x - s_follow.from.x, dz = pos.z - s_follow.from.z;
		const float along = std::clamp(dx * s_follow.x + dz * s_follow.z, 0.0f, s_follow.length);
		// Standing, the character can also slide along a wall. If the view slid along, the character would never catch up with
		// it. While walking, walls push back the walking too, so it can't be told apart.
		const float side = s_follow.walking ? 0 : std::clamp(dz * s_follow.x - dx * s_follow.z, -s_follow.length, s_follow.length);
		const float x = along * s_follow.x - side * s_follow.z, z = along * s_follow.z + side * s_follow.x;
		const XrVector3f eye = GetEyeOffset(s_view);
		SetEyeOffset(s_view, { eye.x - x, 0, eye.z - z });
	}

	// Position the player's room is centred on
	Vec GetBodyView()
	{
		cPlayer* player = PlayerPtr();
		const Vec feet = player->pos_94, head = GetPart(player, HeadPart)->world_70;

		// Following the animated head makes people sick, so while walking and aiming the view is at a fixed place above the
		// feet. Climbing, falling and being knocked down do move it.
		const bool steady = IsControlled(player);
		const Vec fixed(std::sin(s_roomYaw) * EyeForward, EyeHeight, std::cos(s_roomYaw) * EyeForward);
		const Vec target = steady ? fixed : Vec(head.x - feet.x, head.y - feet.y + HeadToEyes, head.z - feet.z);

		static Vec moved; // difference from the fixed place
		static uint32_t lastFrame = 0;
		const uint32_t frame = GlobalPtr()->frameCounter_530C;
		const float rate = frame - lastFrame > 30 ? 1.0f : 1 - std::exp(-6 * FrameSeconds());
		if (frame != lastFrame)
			moved = Vec(moved.x + (target.x - fixed.x - moved.x) * rate, moved.y + (target.y - fixed.y - moved.y) * rate, moved.z + (target.z - fixed.z - moved.z) * rate);
		lastFrame = frame;
		return Vec(feet.x + fixed.x + moved.x, feet.y + fixed.y + moved.y, feet.z + fixed.z + moved.z);
	}

	// Reads the head and the right stick, before the game's logic
	void UpdateHead()
	{
		s_steering = false;
		if (!s_changed || !IsFirstPerson() || s_align || !LocateView(s_view))
			return;
		// The poses can already have jumped before the headset tells us, so use the direction from a moment earlier
		static float yaws[20] = {};
		static uint32_t next = 0;
		if (TakeRecentred())
		{
			Centre(s_view, yaws[next % std::size(yaws)], true);
			std::fill(std::begin(yaws), std::end(yaws), s_headYaw);
		}

		const XrQuaternionf relative = Conjugate(s_centre.orientation) * s_view.head.orientation;
		const float yaw = WrapAngle(s_roomYaw + GetYaw(relative));
		yaws[next++ % std::size(yaws)] = yaw;
		s_headTurn = WrapAngle(yaw - s_headYaw);
		s_headYaw = yaw;
		s_headPitch = std::asin(std::clamp(Rotate(relative, { 0, 0, -1 }).y, -1.0f, 1.0f));
		s_steering = true;

		Hand hands[2];
		LocateHands(hands);
		s_handAims = hands[1].tracked;
		if (s_handAims)
		{
			const XrQuaternionf aim = Conjugate(s_centre.orientation) * hands[1].aim.orientation;
			const float up = std::clamp(Rotate(aim, { 0, 0, -1 }).y, -1.0f, 1.0f);
			s_handPitch = std::asin(up);
			if (std::abs(up) < 0.95f) // no direction when pointing straight up or down
				s_handYaw = WrapAngle(s_roomYaw + GetYaw(aim));
		}

		if (!isController() && !re4t::cfg->iVRReplayTest)
			return;
		const JOY& joy = JoyPtr()[0];
		static float held = 0;
		held = (joy.on_14 & JOY_RS) ? held + FrameSeconds() : 0;
		if (held > 0.5f)
		{
			Centre(s_view, s_headYaw, true);
			held = -1000; // once per press
		}

		// While a weapon is raised the stick can be aiming
		const cPlayer* player = PlayerPtr();
		if (player->r_no_0_FC != 0 || player->r_no_1_FD >= Weapon || (GlobalPtr()->flags_STOP_0_170[0] & 0x90000000)) // SPF_KEY, SPF_PL
			return;
		const int stick = joy.rightStick_X_8;
		constexpr int Dead = 16, Full = 70, Snap = 40;
		constexpr float Radians = 3.14159265f / 180;
		static bool snapped = false;
		if (re4t::cfg->fVRSnapTurnAngle > 0)
		{
			if (std::abs(stick) < Dead)
				snapped = false;
			else if (std::abs(stick) > Snap && !snapped)
			{
				snapped = true;
				TurnRoom(-std::copysign(re4t::cfg->fVRSnapTurnAngle * Radians, (float)stick));
			}
		}
		else if (std::abs(stick) > Dead)
			TurnRoom(-std::clamp(stick / (float)Full, -1.0f, 1.0f) * re4t::cfg->fVRSmoothTurnSpeed * Radians * FrameSeconds());
	}

	using PlayerFunc = void(__cdecl*)(cPlayer* player);
	PlayerFunc s_playerFuncs[Knife + 1];

	// Standing, walking and running. The game turns the character with the stick and walks forward. Here the body turns with
	// the head, and the stick only decides where the steps go.
	void MovePlayer(cPlayer* player, PlayerFunc move)
	{
		player->ang_A0.y = WrapAngle(player->ang_A0.y + WrapAngle(s_headYaw - player->ang_A0.y) * (1 - std::exp(-12 * FrameSeconds())));

		constexpr uint64_t Forward = 1, Backward = 2, Right = 4, Left = 8, Directions = 0xF;
		const uint64_t buttons = Key_btn_on();
		const bool moving = (buttons & Directions) != 0;
		float x = float(((buttons & Right) != 0) - ((buttons & Left) != 0)), y = float(((buttons & Forward) != 0) - ((buttons & Backward) != 0));
		const JOY& joy = JoyPtr()[0];
		if (isController() && std::hypot((float)joy.leftStick_X_0, (float)joy.leftStick_Y_4) > 16) // mouse movement otherwise
		{
			x = (float)joy.leftStick_X_0;
			y = (float)joy.leftStick_Y_4;
		}
		const float direction = std::atan2(x, y); // clockwise from straight ahead
		if (moving)
			SetKey_btn_on((buttons & ~Directions) | (std::abs(direction) > 2.0f ? Backward : Forward));

		const Vec before = player->pos_94;
		const float yaw = player->ang_A0.y;
		move(player);
		SetKey_btn_on(buttons);
		if (!isController())
			TurnRoom(WrapAngle(player->ang_A0.y - yaw)); // the mouse
		player->ang_A0.y = yaw;
		if (player->r_no_0_FC != 0 || player->r_no_1_FD > Turn)
			return;

		if (moving)
		{
			const float length = std::hypot(player->pos_94.x - before.x, player->pos_94.z - before.z);
			player->pos_94.x = before.x + std::sin(s_headYaw - direction) * length;
			player->pos_94.z = before.z + std::cos(s_headYaw - direction) * length;
		}
		FollowPlayer(player, moving);
	}

	// How far the character's arms are raised, from -1 to 1
	struct AimHeight
	{
		float current, target, delay;
	}* s_aimHeight;

	// The gun turns with the head and with the stick. The view only starts to turn when the stick has moved the gun well to
	// the side.
	void AimPlayer(cPlayer* player, PlayerFunc move)
	{
		player->ang_A0.y = s_handAims ? s_handYaw : WrapAngle(player->ang_A0.y + s_headTurn);

		static float stickHeight = 0;
		static uint32_t lastFrame = 0;
		const uint32_t frame = GlobalPtr()->frameCounter_530C;
		if (frame - lastFrame > 2)
			stickHeight = 0;
		lastFrame = frame;
		constexpr float Highest = 1.24f, Lowest = 1.06f; // measured angles of the gun at 1 and -1
		if (s_handAims)
			stickHeight = 0;
		const float pitch = s_handAims ? s_handPitch : s_headPitch;
		const float headHeight = pitch / (pitch > 0 ? Highest : Lowest);
		const float height = std::clamp(headHeight + stickHeight, -1.0f, 1.0f);
		s_aimHeight->current = s_aimHeight->target = height;
		player->Wep_7D8->m_CenterX_28 = height * 1.5707964f; // the gun sways around this

		move(player);
		if (s_handAims) // the stick doesn't aim
		{
			player->ang_A0.y = s_handYaw;
			return FollowPlayer(player, false);
		}
		constexpr int UpOrDown = 0xC; // direction buttons
		if (JoyPtr()[0].leftStick_Y_4 || ((int)JoyPtr()[0].on_14 & UpOrDown)) // the gun also sways by itself
			stickHeight = std::clamp(stickHeight + s_aimHeight->target - height, -1.0f - headHeight, 1.0f - headHeight);
		constexpr float Free = 0.6f;
		const float side = WrapAngle(player->ang_A0.y - s_headYaw);
		if (std::abs(side) > Free)
			TurnRoom(side - std::copysign(Free, side));
		FollowPlayer(player, false);
	}

	template<int State>
	void __cdecl PlayerState_hook(cPlayer* player)
	{
		if (!s_steering || player != PlayerPtr())
			return s_playerFuncs[State](player);

		if constexpr (State == Weapon || State == Knife)
			AimPlayer(player, s_playerFuncs[State]);
		else if constexpr (State == Turn180)
		{
			// At once instead of with an animation, which would leave the view behind
			TurnRoom(3.1415927f);
			player->ang_A0.y = s_headYaw;
			player->r_no_1_FD = Idle;
			player->r_no_2_FE = player->r_no_3_FF = 0;
			player->m_BbtnCnt_54A = 0; // the same button press counts for two frames, and would turn back again
		}
		else
			MovePlayer(player, s_playerFuncs[State]);
	}

	// Shrinks the character's head into the chest while the model is prepared for drawing
	class HideHead
	{
		struct Saved
		{
			cParts* part;
			Mtx matrix;
		};
		static std::vector<Saved>& List()
		{
			static std::vector<Saved> list;
			return list;
		}

	public:
		HideHead()
		{
			auto& saved = List();
			saved.clear();
			if (!s_changed || !IsFirstPerson())
				return;
			cParts* const head = GetPart(PlayerPtr(), HeadPart);
			const auto& chest = GetPart(PlayerPtr(), ChestPart)->mat_C;
			for (cParts* part = PlayerPtr()->childParts_F4; part; part = part->nextParts_F4)
			{
				cCoord* parent = part;
				while (parent && parent != head && parent != PlayerPtr())
					parent = parent->pParent_6C;
				if (parent != head)
					continue;
				Saved& s = saved.emplace_back();
				s.part = part;
				memcpy(s.matrix, part->mat_C, sizeof(Mtx));
				for (int r = 0; r < 3; r++)
				{
					for (int c = 0; c < 3; c++)
						part->mat_C[r][c] *= 0.001f;
					part->mat_C[r][3] = chest[r][3];
				}
			}
		}

		~HideHead()
		{
			for (const Saved& s : List())
				memcpy(s.part->mat_C, s.matrix, sizeof(Mtx));
		}
	};

	// Item pickups hide the whole world and show a picture of it behind the item instead. One flat picture can't work for
	// two eyes and a moving head, so the world stays visible: it is drawn with the display flags from before the pickup, and
	// the picture only clears the depth, which keeps the item in front. The game's logic still sees its own flags.
	constexpr uint32_t DisplayBit(Flags_DISP flag) { return 0x80000000u >> uint32_t(flag); }
	constexpr uint32_t WorldHidden = DisplayBit(Flags_DISP::DPF_EM) | DisplayBit(Flags_DISP::DPF_OBJ) | DisplayBit(Flags_DISP::DPF_SCR);

	void(__cdecl* ModelTrans_orig)(cModel* model);
	void(__cdecl* Trans_orig)();
	void(__cdecl* Render_orig)();
	void(__cdecl* DrawPicture_orig)();
	void(__cdecl* GXSetColorUpdate)(uint8_t enable);
	cModel* s_pickup = nullptr; // the item being shown this frame
	uint32_t s_worldDisplay = 0; // Flags_DISP from before the world was hidden
	bool s_keepWorld = false;

	// Shows the world while in scope
	class ShowWorld
	{
		uint32_t display = 0;
		bool suspended = false;

	public:
		ShowWorld()
		{
			if (!s_keepWorld)
				return;
			GLOBAL_WK* pG = GlobalPtr();
			display = pG->Flags_DISP_0_58[0];
			suspended = FlagIsSet(pG->flags_STATUS_0_501C, uint32_t(Flags_STATUS::STA_SUSPEND));
			// The player and partner are hidden a moment earlier, so that is part of the remembered flags
			const uint32_t people = DisplayBit(Flags_DISP::DPF_PL) | DisplayBit(Flags_DISP::DPF_SUBCHAR);
			pG->Flags_DISP_0_58[0] = display & s_worldDisplay & ~people;
			FlagSet(pG->flags_STATUS_0_501C, uint32_t(Flags_STATUS::STA_SUSPEND), false); // skips drawing too
		}

		~ShowWorld()
		{
			if (!s_keepWorld)
				return;
			GlobalPtr()->Flags_DISP_0_58[0] = display;
			FlagSet(GlobalPtr()->flags_STATUS_0_501C, uint32_t(Flags_STATUS::STA_SUSPEND), suspended);
		}
	};

	// Pickups also replace the room's light settings with their own, and add lights for the item
	uint8_t* s_brightnessScale; // [2]
	struct LightState
	{
		struct Light
		{
			bool alive;
			uint8_t mask;
			GXColor color;
		};
		std::vector<Light> lights;
		uint32_t kinds[8];
		cLightEnv environment;
		cLightTune tune;
		uint8_t scale[2];

		void Read()
		{
			lights.resize(LightMgr->m_nArray_8);
			for (uint32_t i = 0; i < lights.size(); i++)
			{
				const cLight& light = *LightMgr->get(i);
				lights[i] = { (light.be_flag_4 & 0x201) == 1, light.EnableMask_F, light.DispCol_13C };
			}
			memcpy(kinds, LightMgr->LightEnableFlag_128, sizeof(kinds));
			memcpy(&environment, &LightMgr->LightEnv_20, sizeof(environment));
			memcpy(&tune, &LightMgr->m_Tune_180, sizeof(tune));
			memcpy(scale, s_brightnessScale, sizeof(scale));
		}

		void Write() const // lights that didn't exist yet are turned off
		{
			for (uint32_t i = 0; i < lights.size() && i < LightMgr->m_nArray_8; i++)
			{
				cLight& light = *LightMgr->get(i);
				if ((light.be_flag_4 & 0x201) != 1)
					continue;
				light.EnableMask_F = lights[i].alive ? lights[i].mask : 0;
				if (lights[i].alive)
					light.DispCol_13C = lights[i].color;
			}
			memcpy(LightMgr->LightEnableFlag_128, kinds, sizeof(kinds));
			memcpy(&LightMgr->LightEnv_20, &environment, sizeof(environment));
			memcpy(&LightMgr->m_Tune_180, &tune, sizeof(tune));
			memcpy(s_brightnessScale, scale, sizeof(scale));
		}
	};
	LightState s_worldLights, s_itemLights;
	bool s_usingWorldLights = false;

	void UseWorldLights(bool use)
	{
		if (use == s_usingWorldLights)
			return;
		s_usingWorldLights = use;
		if (use)
		{
			s_itemLights.Read();
			s_worldLights.Write();
		}
		else
			s_itemLights.Write();
	}

	void UpdateKeepWorld()
	{
		uint32_t& display = GlobalPtr()->Flags_DISP_0_58[0];
		const bool hidden = (display & WorldHidden) == WorldHidden;
		if (!hidden)
		{
			s_worldDisplay = display;
			s_worldLights.Read();
		}
		s_keepWorld = hidden && s_pickup && s_changed;
		// Also read by the render thread at any time, so it can't be switched back and forth
		if (s_keepWorld)
			display &= s_worldDisplay | ~DisplayBit(Flags_DISP::DPF_FILTER);
	}

	void __cdecl ModelTrans_pickup_hook(cModel* model)
	{
		s_pickup = model;
		ModelTrans_orig(model);
	}

	// During pickups the game only draws the effects that belong to the item, so the others need a second pass
	BOOL(__cdecl* EspTrans_orig)();
	uint8_t** s_effects; // cEspSystem*

	BOOL __cdecl EspTrans_hook()
	{
		const BOOL result = EspTrans_orig();
		uint32_t* status = GlobalPtr()->flags_STATUS_0_501C;
		if (!s_keepWorld || !*s_effects || !FlagIsSet(status, uint32_t(Flags_STATUS::STA_ITEM_GET)))
			return result;

		constexpr uint32_t EffectSize = 0x168;
		constexpr uint8_t Active = 1; // cEsp::m_Be_flg_14
		constexpr uint16_t FollowsItem = 0x8000; // cEsp::m_Eff_core_4.Core_flg_0
		uint8_t* effects = *(uint8_t**)(*s_effects + 0xC5E0);
		const uint32_t count = *(uint32_t*)(*s_effects + 0xC5E8);
		static std::vector<uint8_t*> hidden;
		hidden.clear();
		for (uint8_t* effect = effects; effect != effects + count * EffectSize; effect += EffectSize)
			if ((effect[0x14] & Active) && (*(uint16_t*)(effect + 4) & FollowsItem))
			{
				effect[0x14] &= ~Active;
				hidden.push_back(effect);
			}
		FlagSet(status, uint32_t(Flags_STATUS::STA_ITEM_GET), false);
		EspTrans_orig();
		FlagSet(status, uint32_t(Flags_STATUS::STA_ITEM_GET), true);
		for (uint8_t* effect : hidden)
			effect[0x14] |= Active;
		return result;
	}

	void __cdecl Trans_hook()
	{
		HideHead hideHead;
		if (!s_keepWorld)
			return Trans_orig();
		ShowWorld show;
		// Already drawn in front, not a second time with the world
		const uint32_t visible = s_pickup->be_flag_4 & 2;
		s_pickup->be_flag_4 &= ~2;
		UseWorldLights(true);
		Trans_orig();
		UseWorldLights(false);
		s_pickup->be_flag_4 |= visible;
	}

	void __cdecl Render_hook()
	{
		ShowWorld show;
		if (s_keepWorld)
			UseWorldLights(true);
		Render_orig();
		UseWorldLights(false);
	}

	void __cdecl PictureColorUpdate_hook(uint8_t enable)
	{
		GXSetColorUpdate(s_keepWorld ? 0 : enable);
	}

	void __cdecl DrawPicture_hook()
	{
		UseWorldLights(false); // everything after this is the item
		DrawPicture_orig();
		GXSetColorUpdate(1);
	}

	void ApplyHead(CAMERA& cam, const View& view)
	{
		// The game decides where the player stands and which way is forward. Pitch and roll are left to the head.
		Vec eye = cam.CamPoint_A4.Campos_0;
		const Vec target = cam.CamPoint_A4.Target_C;
		const float dx = target.x - eye.x, dz = target.z - eye.z, flat = std::sqrt(dx * dx + dz * dz);
		static float sinYaw = 0, cosYaw = 1;
		if (flat > 1.0f) // keep the last direction when looking straight up or down
		{
			sinYaw = -dx / flat;
			cosYaw = -dz / flat;
		}
		if (IsFirstPerson())
		{
			const Vec feet = PlayerPtr()->pos_94;
			static Vec lastFeet;
			if (std::hypot(feet.x - lastFeet.x, feet.z - lastFeet.z) > 1500)
				s_align = true;
			lastFeet = feet;
			if (s_align)
				Centre(view, PlayerPtr()->ang_A0.y, false);
			else
				FinishFollowing();
			s_follow.active = s_align = false;
			eye = GetBodyView();
			sinYaw = -std::sin(s_roomYaw);
			cosYaw = -std::cos(s_roomYaw);
		}

		const XrQuaternionf toCentre = Conjugate(s_centre.orientation);
		const XrQuaternionf q = toCentre * view.head.orientation;
		const float h[3][3] = {
			{ 1 - 2 * (q.y * q.y + q.z * q.z), 2 * (q.x * q.y - q.z * q.w), 2 * (q.x * q.z + q.y * q.w) },
			{ 2 * (q.x * q.y + q.z * q.w), 1 - 2 * (q.x * q.x + q.z * q.z), 2 * (q.y * q.z - q.x * q.w) },
			{ 2 * (q.x * q.z - q.y * q.w), 2 * (q.y * q.z + q.x * q.w), 1 - 2 * (q.x * q.x + q.y * q.y) } };
		const XrVector3f p = Rotate(toCentre, view.head.position - s_centre.position);
		const float px = p.x * UnitsPerMetre, py = p.y * UnitsPerMetre, pz = p.z * UnitsPerMetre;

		auto& m = cam.mat_0; // camera to world
		for (int c = 0; c < 3; c++)
		{
			m[0][c] = cosYaw * h[0][c] + sinYaw * h[2][c];
			m[1][c] = h[1][c];
			m[2][c] = -sinYaw * h[0][c] + cosYaw * h[2][c];
		}
		m[0][3] = eye.x + cosYaw * px + sinYaw * pz;
		m[1][3] = eye.y + py;
		m[2][3] = eye.z - sinYaw * px + cosYaw * pz;

		auto& v = cam.v_mat_30; // world to camera
		for (int r = 0; r < 3; r++)
		{
			for (int c = 0; c < 3; c++)
				v[r][c] = m[c][r];
			v[r][3] = -(m[0][r] * m[0][3] + m[1][r] * m[1][3] + m[2][r] * m[2][3]);
		}

		const float dist = cam.Distance_F4;
		cam.CamPoint_A4.Campos_0 = Vec(m[0][3], m[1][3], m[2][3]);
		cam.CamPoint_A4.Target_C = Vec(m[0][3] - m[0][2] * dist, m[1][3] - m[1][2] * dist, m[2][3] - m[2][2] * dist);
		cam.Up_C4 = Vec(m[0][1], m[1][1], m[2][1]);

		// Used for culling (at a fixed 4:3) and screen effects, so it has to contain what both eyes see
		float tanX = 0, tanY = 0;
		for (const auto& f : view.fov)
		{
			tanX = std::max({ tanX, std::tan(-f.angleLeft), std::tan(f.angleRight) });
			tanY = std::max({ tanY, std::tan(f.angleUp), std::tan(-f.angleDown) });
		}
		const float tanHalf = std::max(tanY, tanX * 0.75f) * 1.05f;
		cam.CamPoint_A4.Fovy_1C = 2 * std::atan(tanHalf) * 57.29578f;
		cam.ProjMat_64[0][0] = 0.75f / tanHalf;
		cam.ProjMat_64[1][1] = 1.0f / tanHalf;
	}

	void RestoreCamera()
	{
		if (s_changed)
			memcpy(&GlobalPtr()->Camera_74, &s_original, sizeof(s_original));
		s_changed = false;
	}

	void __fastcall CameraControl_Check_hook(void* self, void* edx)
	{
		RestoreCamera();
		CameraControl_Check_orig(self, edx);
	}

	// Last step of CameraMove: the camera is final, and the culling volume is about to be built from it
	void __fastcall VIEW_move_hook(void* self, void* edx)
	{
		s_viewObject = self;
		s_cameraMoved = true;
		const Vec used = GlobalPtr()->Camera_74.CamPoint_A4.Campos_0, usual = CamCtrl->Camera_60.CamPoint_A4.Campos_0;
		s_extraCamera = std::hypot(used.x - usual.x, used.y - usual.y, used.z - usual.z) > 300; // more than an earthquake
		if (!IsInWorld() || IsCutscene() || IsGameCamera())
			s_align = true;
		View view;
		if (IsSessionRunning() && !UseVirtualScreen() && LocateView(view))
		{
			CAMERA& cam = GlobalPtr()->Camera_74;
			memcpy(&s_original, &cam, sizeof(cam));
			s_changed = true;

			const uint32_t index = s_nextView++ % std::size(s_views);
			s_views[index] = view;
			s_views[index].gameFov = s_original.CamPoint_A4.Fovy_1C;
			ApplyHead(cam, view);
			const uint32_t tag = TagBits | index;
			memcpy(&cam.ProjMat_64[3][0], &tag, sizeof(tag));

			// No letterbox bars. The game clears this flag every frame.
			FlagSet(GlobalPtr()->flags_DEBUG_0_60, uint32_t(Flags_DEBUG::DBG_CINESCO_OFF), true);
		}
		VIEW_move_orig(self, edx);
	}

	// Runs all of the game's logic for a frame. The camera isn't updated while the game is paused, but the player's head
	// still moves.
	void __cdecl TaskScheduler_hook()
	{
		s_cameraMoved = false;
		s_pickup = nullptr;
		UpdateHead();
		TaskScheduler_orig();
		static bool pausedInWorld = false; // stays set while a screen without the world is open in the pause menu
		if (s_cameraMoved || s_changed)
			pausedInWorld = s_changed;
		if (!s_cameraMoved && pausedInWorld && s_viewObject)
		{
			RestoreCamera();
			s_paused = true;
			VIEW_move_hook(s_viewObject, nullptr);
			s_paused = false;
			s_cameraMoved = false;
		}
		UpdateKeepWorld();
	}
}

const View* re4t::vr::FindView(const float mtx[4][4])
{
	uint32_t tag;
	memcpy(&tag, &mtx[3][0], sizeof(tag));
	return (tag & TagMask) == TagBits ? &s_views[(tag & ~TagMask) % std::size(s_views)] : nullptr;
}

bool re4t::vr::InitCamera()
{
	auto start = hook::pattern("53 8B 1D ? ? ? ? 56 57 B9 ? ? ? ? E8 ? ? ? ? A1 ? ? ? ? F7 80");
	auto end = hook::pattern("83 C4 18 5F 5E B9 ? ? ? ? 5B E9");
	auto tasks = hook::pattern("81 60 54 FF FB FF FF E8 ? ? ? ? 68 ? ? ? ? 6A 05 E8");
	auto trans = hook::pattern("85 72 54 75 05 E8 ? ? ? ? 8D 85");
	auto render = hook::pattern("83 C0 60 6A 10 50 E8 ? ? ? ? E8 ? ? ? ? 6A 05 68 ? ? ? ? E8 ? ? ? ? E8 ? ? ? ? E8");
	auto pickup = hook::pattern("8B 41 48 50 E8 ? ? ? ? 59 C3");
	auto picture = hook::pattern("53 53 E8 ? ? ? ? 83 C4 10 E8 ? ? ? ? B9 ? ? ? ? E8 ? ? ? ? 5B 8B E5 5D C3");
	auto scale = hook::pattern("8A 56 40 88 15 ? ? ? ? 8A 46 41 5E A2");
	auto effects = hook::pattern("F7 40 58 00 00 00 04 8B 88 ? ? ? ? 89 4D FC 75 0A E8");
	auto loadScreen = hook::pattern("A1 ? ? ? ? 8B F0 85 C0 74 14 8D 88");
	auto playerFuncs = hook::pattern("0F B6 90 FD 00 00 00 C6 80 70 05 00 00 00 50 8B 04 95 ? ? ? ? FF D0 83 C4 04 5D C3");
	auto aimHeight = hook::pattern("D9 05 ? ? ? ? 56 D9 55 FC 51 D9 05");
	auto effectSystem = hook::pattern("8B 3D ? ? ? ? 89 7D D4 85 FF 75 11");
	if (start.size() != 1 || end.size() != 1 || tasks.size() != 1 || trans.size() != 1 || render.size() != 1 ||
		pickup.size() != 1 || picture.size() != 1 || scale.size() != 1 || effects.size() != 1 || effectSystem.size() != 1 ||
		loadScreen.size() != 1 || playerFuncs.size() != 1 || aimHeight.size() != 1)
	{
		spd::log()->error("[VR] camera code not found ({} {} {} {} {} {} {} {} {} {} {} {} {}), VR stays off", start.size(), end.size(), tasks.size(),
			trans.size(), render.size(), pickup.size(), picture.size(), scale.size(),
			effects.size(), effectSystem.size(), loadScreen.size(), playerFuncs.size(), aimHeight.size());
		return false;
	}
	s_aimHeight = *aimHeight.get(0).get<AimHeight*>(2);
	s_loadScreen = *loadScreen.get(0).get<void**>(1);
	PlayerFunc* const functions = *playerFuncs.get(0).get<PlayerFunc*>(18);
	const std::pair<PlayerState, PlayerFunc> hooks[] = { { Idle, PlayerState_hook<Idle> }, { Walk, PlayerState_hook<Walk> },
		{ Back, PlayerState_hook<Back> }, { Run, PlayerState_hook<Run> }, { Turn, PlayerState_hook<Turn> },
		{ Turn180, PlayerState_hook<Turn180> }, { Weapon, PlayerState_hook<Weapon> }, { Knife, PlayerState_hook<Knife> } };
	for (const auto& [state, function] : hooks)
	{
		s_playerFuncs[state] = functions[state];
		injector::WriteMemory(&functions[state], function, true);
	}
	ReadCall(picture.get(0).get<uint32_t>(10), DrawPicture_orig);
	s_effects = *effectSystem.get(0).get<uint8_t**>(2);
	s_brightnessScale = *scale.get(0).get<uint8_t*>(5);
	uint8_t* colorCall = (uint8_t*)DrawPicture_orig + 0x24; // GXSetColorUpdate(1)
	if (colorCall[-2] != 0x6A || colorCall[-1] != 1 || colorCall[0] != 0xE8)
	{
		spd::log()->error("[VR] pickup picture code not found, VR stays off");
		return false;
	}
	ReadCall(colorCall, GXSetColorUpdate);
	InjectHook(colorCall, PictureColorUpdate_hook, HookType::Call);
	InjectHook(picture.get(0).get<uint32_t>(10), DrawPicture_hook, HookType::Call);
	ReadCall(pickup.get(0).get<uint32_t>(4), ModelTrans_orig);
	InjectHook(pickup.get(0).get<uint32_t>(4), ModelTrans_pickup_hook, HookType::Call);
	ReadCall(effects.get(0).get<uint32_t>(18), EspTrans_orig);
	InjectHook(effects.get(0).get<uint32_t>(18), EspTrans_hook, HookType::Call);
	ReadCall(trans.get(0).get<uint32_t>(5), Trans_orig);
	InjectHook(trans.get(0).get<uint32_t>(5), Trans_hook, HookType::Call);
	ReadCall(render.get(0).get<uint32_t>(33), Render_orig);
	InjectHook(render.get(0).get<uint32_t>(33), Render_hook, HookType::Call);

	ReadCall(start.get(0).get<uint32_t>(14), CameraControl_Check_orig);
	InjectHook(start.get(0).get<uint32_t>(14), CameraControl_Check_hook, HookType::Call);
	ReadCall(end.get(0).get<uint32_t>(11), VIEW_move_orig);
	InjectHook(end.get(0).get<uint32_t>(11), VIEW_move_hook, HookType::Jump);
	ReadCall(tasks.get(0).get<uint32_t>(7), TaskScheduler_orig);
	InjectHook(tasks.get(0).get<uint32_t>(7), TaskScheduler_hook, HookType::Call);
	return true;
}
