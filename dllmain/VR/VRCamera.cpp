#include <algorithm>
#include <cmath>
#include <cstring>
#include "../dllmain.h"
#include "../Game.h"
#include "../Settings.h"
#include "../Patches.h"
#include "VRCamera.h"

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

	bool UseVirtualScreen()
	{
		GLOBAL_WK* pG = GlobalPtr();
		const auto routine = (GLOBAL_WK::Routine0)pG->Rno0_20;
		const bool inWorld = routine == GLOBAL_WK::Routine0::MainLoop || (s_paused && routine == GLOBAL_WK::Routine0::Option);
		return !inWorld || !PlayerPtr() ||
			SubScreenWk->open_flag_2C != 0 ||
			FlagIsSet(pG->flags_STATUS_0_501C, uint32_t(Flags_STATUS::STA_MOVIE_ON)) ||
			FlagIsSet(pG->flags_STATUS_0_501C, uint32_t(Flags_STATUS::STA_MOVIE2_ON)) ||
			EvtMgr->IsAliveEvt(EvtMgr->NowExeEvtName_1C, 0, AliveEvtType::AliveEvtTypeNormal);
	}

	// While an item pickup message is shown, the game stops drawing the world and shows a still picture of it instead. That
	// picture has to stay with the head pose it was taken from, or it would follow the player's head around.
	bool IsWorldStill()
	{
		return FlagIsSet(GlobalPtr()->flags_STATUS_0_501C, uint32_t(Flags_STATUS::STA_SUSPEND));
	}

	bool GetView(View& view)
	{
		static View last;
		static bool hasLast = false;
		if (UseVirtualScreen())
			return hasLast = false;
		if (hasLast && IsWorldStill())
		{
			view = last;
			return true;
		}
		hasLast = LocateView(view);
		last = view;
		return hasLast;
	}

	void ApplyHead(CAMERA& cam, const View& view)
	{
		// The game camera decides where the player stands and which way is forward. Pitch and roll are left to the head.
		const Vec eye = cam.CamPoint_A4.Campos_0, target = cam.CamPoint_A4.Target_C;
		const float dx = target.x - eye.x, dz = target.z - eye.z, flat = std::sqrt(dx * dx + dz * dz);
		static float sinYaw = 0, cosYaw = 1;
		if (flat > 1.0f) // keep the last direction when looking straight up or down
		{
			sinYaw = -dx / flat;
			cosYaw = -dz / flat;
		}

		const auto& q = view.head.orientation;
		const float h[3][3] = {
			{ 1 - 2 * (q.y * q.y + q.z * q.z), 2 * (q.x * q.y - q.z * q.w), 2 * (q.x * q.z + q.y * q.w) },
			{ 2 * (q.x * q.y + q.z * q.w), 1 - 2 * (q.x * q.x + q.z * q.z), 2 * (q.y * q.z - q.x * q.w) },
			{ 2 * (q.x * q.z - q.y * q.w), 2 * (q.y * q.z + q.x * q.w), 1 - 2 * (q.x * q.x + q.y * q.y) } };
		const auto& p = view.head.position;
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
		View view;
		if (IsSessionRunning() && GetView(view))
		{
			CAMERA& cam = GlobalPtr()->Camera_74;
			memcpy(&s_original, &cam, sizeof(cam));
			s_changed = true;

			const uint32_t index = s_nextView++ % std::size(s_views);
			s_views[index] = view;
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
		TaskScheduler_orig();
		if (!s_cameraMoved && s_changed && s_viewObject)
		{
			RestoreCamera();
			s_paused = true;
			VIEW_move_hook(s_viewObject, nullptr);
			s_paused = false;
			s_cameraMoved = false;
		}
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
	if (start.size() != 1 || end.size() != 1 || tasks.size() != 1)
	{
		spd::log()->error("[VR] camera code not found ({} {} {}), VR stays off", start.size(), end.size(), tasks.size());
		return false;
	}
	ReadCall(start.get(0).get<uint32_t>(14), CameraControl_Check_orig);
	InjectHook(start.get(0).get<uint32_t>(14), CameraControl_Check_hook, HookType::Call);
	ReadCall(end.get(0).get<uint32_t>(11), VIEW_move_orig);
	InjectHook(end.get(0).get<uint32_t>(11), VIEW_move_hook, HookType::Jump);
	ReadCall(tasks.get(0).get<uint32_t>(7), TaskScheduler_orig);
	InjectHook(tasks.get(0).get<uint32_t>(7), TaskScheduler_hook, HookType::Call);
	return true;
}
