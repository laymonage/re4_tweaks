#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <vector>
#include "../dllmain.h"
#include "../Game.h"
#include "../Settings.h"
#include "../Patches.h"
#include "StereoReplay.h"
#include "VRCamera.h"
#include "VRMath.h"
#include "XRSession.h"
#include "XRInput.h"

// The game thread records GX calls into a queue; GX_RenderThread swaps the two queues and plays the finished one.
// We hook the last call made before that playback loop. Whatever part of the queue we play ourselves is skipped by the
// game, because its loop continues from the queue's own read offset.
//
// A frame is always recorded up to GXCopyDisp, which composites, presents and releases per-frame resources, so it must
// run once. We replay everything before it, and leave GXCopyDisp to the game.

namespace
{
	using re4t::vr::operator+;
	using re4t::vr::operator-;
	using re4t::vr::operator*;

	constexpr uint32_t QueueCapacity = 0x300000;

	struct Queue
	{
		uint8_t data[QueueCapacity];
		uint32_t readPos;
		uint32_t writePos;
		uint32_t numCommands;
	};

	struct Command
	{
		void(__cdecl* func)(Command*);
		uint16_t size; // including this header
		uint16_t pad;
	};

	struct ProjectionCommand : Command
	{
		float mtx[4][4]; // [row][col], column vectors
		int type;        // 0 = perspective
	};
	static_assert(sizeof(ProjectionCommand) == 0x4C);

	struct MatrixCommand : Command
	{
		float mtx[3][4];
		int id;
	};

	struct IndirectMatrixCommand : Command
	{
		int id;
		float mtx[2][3]; // how far a texture shifts the pixels of another one
	};

	// How many per-frame GXCopyTex textures are used. GXCopyTex advances the counter only when it creates a texture, so
	// a replay has to see the same counter values as the first pass did, command by command.
	struct CopyTexState
	{
		uint8_t set;
		uint8_t used[2];
	};

	struct CopyTexCommand : Command
	{
		struct TexObj { int id; IDirect3DTexture9* texture; }* dest; // GXCopyTex_Impl writes { -1, texture }
		bool clear;
		int slot;
	};
	static_assert(sizeof(CopyTexCommand) == 0x14);

	// Screen copies that outlive the frame. Effects such as the blur filters read a slot before writing it, which blends
	// in the previous frame, so each eye needs its own set or it would see the other eye's image.
	constexpr int NumSlots = 24;
	struct SlotSize { int width, height; };
	struct EyeHistory
	{
		IDirect3DTexture9* textures[NumSlots] = {};
		SlotSize sizes[NumSlots] = {};
		std::map<CopyTexCommand::TexObj*, IDirect3DTexture9*> dests; // what this eye's last pass left in each texture object
	} s_history[2];
	int s_activeEye = 0; // whose textures are in the game's own slots
	IDirect3DTexture9** s_slotTextures;
	SlotSize* s_slotSizes;
	void* s_copyTexCmd;

	using Clock = std::chrono::steady_clock;

	void(__cdecl* FrameBegin_orig)();
	Queue** s_ppQueue;
	int* s_pDeviceLost;
	void* s_copyDisp;
	void* s_oneShot[6]; // image pack loads and texture creation
	void* s_setProjection;
	void* s_postProcess;
	void* s_loadPosMtx;
	void* s_loadTexMtx;
	void* s_setIndirectMtx;
	float* s_pViewportScale[4]; // GX screen lines to pixels: the setting, the value in use, and two saved copies
	uint32_t* s_pBackBufferHeight;
	uint32_t* s_pBackBufferWidth;
	CopyTexState* s_pCopyTex;
	float* s_pClearZ;
	D3DCOLOR* s_pClearColor;

	IDirect3DDevice9* s_device = nullptr;
	IDirect3DSurface9* s_image[2] = {}; // resolved image of each pass
	IDirect3DSurface9* s_sysmem[2] = {};
	D3DSURFACE_DESC s_imageDesc = {};

	re4t::vr::ReplayTest s_mode;
	std::vector<CopyTexState> s_copyTexHistory;

	double Ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }

	bool IsOneShot(const void* f) { return std::find(std::begin(s_oneShot), std::end(s_oneShot), f) != std::end(s_oneShot); }

	uint64_t Hash(const uint8_t* p, uint32_t size)
	{
		uint64_t h = 1469598103934665603ull;
		for (uint32_t i = 0; i + 4 <= size; i += 4)
			h = (h ^ *(const uint32_t*)(p + i)) * 1099511628211ull;
		return h;
	}

	// GXSetProjection and another 4x4 matrix call are recorded by identical code, so tell them apart by what they end up
	// calling: command -> jump thunk -> GXSetProjection_Impl
	bool IsSetProjection(const uint8_t* cmd)
	{
		static const uint8_t impl[] = { 0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x0C, 0x85, 0xC0, 0x75, 0x7C, 0xA3 };
		for (int i = 0; i < 24; i++)
		{
			if (cmd[i] != 0xE8)
				continue;
			const uint8_t* p = cmd + i + 5 + *(const int32_t*)(cmd + i + 1);
			while (*p == 0xE9)
				p += 5 + *(const int32_t*)(p + 1);
			return !memcmp(p, impl, sizeof(impl));
		}
		return false;
	}

	void ReleaseImages()
	{
		for (int i = 0; i < 2; i++)
		{
			if (s_image[i]) { s_image[i]->Release(); s_image[i] = nullptr; }
			if (s_sysmem[i]) { s_sysmem[i]->Release(); s_sysmem[i] = nullptr; }
		}
	}

	void SwitchEye(int eye)
	{
		if (eye == s_activeEye)
			return;

		EyeHistory& from = s_history[s_activeEye];
		EyeHistory& to = s_history[eye];
		memcpy(from.textures, s_slotTextures, sizeof(from.textures));
		memcpy(from.sizes, s_slotSizes, sizeof(from.sizes));
		memcpy(s_slotTextures, to.textures, sizeof(to.textures));
		memcpy(s_slotSizes, to.sizes, sizeof(to.sizes));
		memset(to.textures, 0, sizeof(to.textures)); // owned by the game's slots now

		// Texture objects live in game memory that may have been reused since, so only touch those that still hold exactly
		// what the other eye wrote
		for (auto& d : to.dests)
		{
			auto other = from.dests.find(d.first);
			if (other != from.dests.end() && d.first->id == -1 && d.first->texture == other->second)
				d.first->texture = d.second;
		}
		s_activeEye = eye;
	}

	void ReleaseHistory()
	{
		for (auto& h : s_history)
		{
			for (auto& t : h.textures)
				if (t) t->Release();
			h = EyeHistory();
		}
		s_activeEye = 0;
	}

	bool Capture(int index)
	{
		IDirect3DSurface9* rt = nullptr;
		if (FAILED(s_device->GetRenderTarget(0, &rt)))
			return false;

		D3DSURFACE_DESC desc;
		rt->GetDesc(&desc);
		if (s_image[0] && (desc.Width != s_imageDesc.Width || desc.Height != s_imageDesc.Height || desc.Format != s_imageDesc.Format))
			ReleaseImages();

		HRESULT hr = S_OK;
		for (int i = 0; i < 2 && !s_image[1] && SUCCEEDED(hr); i++)
		{
			hr = s_device->CreateRenderTarget(desc.Width, desc.Height, desc.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &s_image[i], nullptr);
			if (SUCCEEDED(hr))
				hr = s_device->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &s_sysmem[i], nullptr);
		}
		s_imageDesc = desc;
		if (SUCCEEDED(hr))
			hr = s_device->StretchRect(rt, nullptr, s_image[index], nullptr, D3DTEXF_NONE);
		rt->Release();

		if (FAILED(hr))
		{
			spd::log()->error("[VR] capture failed: {:#x}, format {}, samples {}", (uint32_t)hr, (int)desc.Format, (int)desc.MultiSampleType);
			ReleaseImages();
			return false;
		}
		return true;
	}

	// step: saves every nth pixel, for smaller files
	void SaveBmp(const char* name, const D3DLOCKED_RECT& r, UINT step = 1)
	{
		const UINT width = s_imageDesc.Width / step, height = s_imageDesc.Height / step;
		const std::filesystem::path dir = std::filesystem::path(rootPath) / "vr_captures";
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);
		BITMAPFILEHEADER fh = {};
		BITMAPINFOHEADER ih = {};
		const DWORD size = width * height * 4;
		fh.bfType = 0x4D42;
		fh.bfOffBits = sizeof(fh) + sizeof(ih);
		fh.bfSize = fh.bfOffBits + size;
		ih.biSize = sizeof(ih);
		ih.biWidth = width;
		ih.biHeight = -(LONG)height;
		ih.biPlanes = 1;
		ih.biBitCount = 32;
		std::ofstream f(dir / name, std::ios::binary);
		f.write((const char*)&fh, sizeof(fh));
		f.write((const char*)&ih, sizeof(ih));
		std::vector<uint32_t> row(width);
		for (UINT y = 0; y < height; y++)
		{
			const auto src = (const uint32_t*)((const char*)r.pBits + y * step * r.Pitch);
			for (UINT x = 0; x < width; x++)
				row[x] = src[x * step];
			f.write((const char*)row.data(), width * 4);
		}
	}

	// Reads both images back. Slow, so only done now and then.
	void CompareImages(uint32_t frame, const char* label)
	{
		D3DLOCKED_RECT r[2];
		for (int i = 0; i < 2; i++)
			if (FAILED(s_device->GetRenderTargetData(s_image[i], s_sysmem[i])) || FAILED(s_sysmem[i]->LockRect(&r[i], nullptr, D3DLOCK_READONLY)))
			{
				if (i) s_sysmem[0]->UnlockRect();
				spd::log()->error("[VR] image readback failed");
				return;
			}

		uint32_t differ = 0, lit = 0;
		int maxDelta = 0;
		for (UINT y = 0; y < s_imageDesc.Height; y++)
		{
			const uint8_t* a = (const uint8_t*)r[0].pBits + y * r[0].Pitch;
			const uint8_t* b = (const uint8_t*)r[1].pBits + y * r[1].Pitch;
			for (UINT x = 0; x < s_imageDesc.Width; x++, a += 4, b += 4)
			{
				int d = 0;
				for (int c = 0; c < 3; c++)
					d = std::max(d, std::abs(a[c] - b[c]));
				differ += d != 0;
				maxDelta = std::max(maxDelta, d);
				lit += (a[0] | a[1] | a[2]) > 8;
			}
		}
		const double total = double(s_imageDesc.Width) * s_imageDesc.Height;
		spd::log()->info("[VR] compare {} frame {} room {:#x}: {:.4f}% pixels differ, max delta {}, {:.1f}% of image lit",
			label, frame, GlobalPtr() ? GlobalPtr()->curRoomId_4FAC : 0, 100.0 * differ / total, maxDelta, 100.0 * lit / total);

		if (s_mode == re4t::vr::ReplayTest::Simulated)
		{
			for (int i = 0; i < 2; i++)
				SaveBmp(fmt::format("{}_{:05}_{}.bmp", label, frame, i + 1).c_str(), r[i], 5);
			s_sysmem[0]->UnlockRect();
			s_sysmem[1]->UnlockRect();
			return;
		}

		// Keep the latest images and the worst mismatch
		static double worst = 0;
		if (lit > total * 0.2)
		{
			const bool isWorst = differ / total > worst;
			for (int i = 0; i < 2; i++)
			{
				const std::string suffix = std::string("_") + label + (i ? "_2.bmp" : "_1.bmp");
				SaveBmp(("last" + suffix).c_str(), r[i]);
				if (isWorst)
					SaveBmp(("worst" + suffix).c_str(), r[i]);
			}
			if (isWorst)
				worst = differ / total;
		}
		s_sysmem[0]->UnlockRect();
		s_sysmem[1]->UnlockRect();
	}

	// The state GXCopyDisp leaves behind for the next frame
	void ClearForReplay(IDirect3DSurface9* rt, IDirect3DSurface9* depth, D3DCOLOR color, float z)
	{
		s_device->SetRenderTarget(0, rt); // also resets the viewport to the whole target
		s_device->SetDepthStencilSurface(depth);
		DWORD scissor = 0;
		s_device->GetRenderState(D3DRS_SCISSORTESTENABLE, &scissor);
		s_device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
		s_device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, color, z, 0);
		s_device->SetRenderState(D3DRS_SCISSORTESTENABLE, scissor);
	}

	constexpr float PanelDistance = 2.5f, PanelHalfWidth = 1.75f; // metres
	constexpr float VisibleLines = 336.0f, ScreenAspect = 4.0f / 3.0f;

	// The HUD, menus and messages are drawn on a panel that stays put in the room, so text is steady to read. It only moves
	// back in front of the player once they look or step well away from it.
	class Panel
	{
		float yaw = 0, pitch = 0;
		XrVector3f origin = {}; // where the player's head was
		bool following = false;
		Clock::time_point last = {};

	public:
		// Relative to the head, in metres
		XrVector3f center, right, up;

		void Update(const XrPosef& head)
		{
			const XrVector3f forward = re4t::vr::Rotate(head.orientation, { 0, 0, -1 });
			const float headYaw = std::atan2(-forward.x, -forward.z);
			const float headPitch = std::asin(std::clamp(forward.y, -1.0f, 1.0f));
			const auto now = Clock::now();
			const float dt = float(Ms(last, now) / 1000.0);
			last = now;
			if (dt > 0.5f) // it wasn't being shown
			{
				yaw = headYaw;
				pitch = headPitch;
				origin = head.position;
				following = false;
			}

			const float dYaw = std::remainder(headYaw - yaw, 6.2831853f), dPitch = headPitch - pitch;
			const XrVector3f move = head.position - origin;
			const float distance = std::sqrt(move.x * move.x + move.y * move.y + move.z * move.z);
			if (std::abs(dYaw) > 0.45f || std::abs(dPitch) > 0.35f || distance > 0.3f)
				following = true;
			else if (std::abs(dYaw) < 0.03f && std::abs(dPitch) < 0.03f && distance < 0.03f)
				following = false;
			if (following)
			{
				const float t = 1 - std::exp(-4 * dt);
				yaw += dYaw * t;
				pitch += dPitch * t;
				origin = origin + move * t;
			}

			const float sy = std::sin(yaw / 2), cy = std::cos(yaw / 2), sp = std::sin(pitch / 2), cp = std::cos(pitch / 2);
			const XrQuaternionf facing = { cy * sp, sy * cp, -sy * sp, cy * cp }; // yaw, then pitch
			const XrQuaternionf toHead = re4t::vr::Conjugate(head.orientation);
			center = re4t::vr::Rotate(toHead, origin + re4t::vr::Rotate(facing, { 0, 0, -PanelDistance }) - head.position);
			right = re4t::vr::Rotate(toHead, re4t::vr::Rotate(facing, { 1, 0, 0 }));
			up = re4t::vr::Rotate(toHead, re4t::vr::Rotate(facing, { 0, 1, 0 }));
		}
	} s_panel;

	// How one eye sees the frame
	struct EyeView
	{
		float x = 0, y = 0;           // projection scale
		float shiftX = 0, shiftY = 0; // projection centre
		float eyeX = 0;               // game units
		float hazeX = 1, hazeY = 1;   // see MakeEyeView
		float panel[3][3];            // takes the game's screen (x, y, w) to the panel as this eye sees it
		float clip[4][4];             // edges of the panel's visible part
	};

	EyeView MakeEyeView(const re4t::vr::View& view, int eye)
	{
		const XrFovf& f = view.fov[eye];
		const float l = std::tan(f.angleLeft), r = std::tan(f.angleRight), u = std::tan(f.angleUp), d = std::tan(f.angleDown);
		EyeView e = { 2 / (r - l), 2 / (u - d), (r + l) / (r - l), (u + d) / (u - d), view.eyeX[eye] * re4t::vr::UnitsPerMetre };

		// Heat haze shifts pixels by a part of the whole image, which covers a much larger angle in the headset
		if (view.gameFov > 1)
		{
			constexpr float VisibleHeight = 0.75f; // 336 of 448 lines
			const float scale = std::tan(view.gameFov * 0.5f * 0.0174532924f);
			e.hazeX = e.x * ScreenAspect * scale;
			e.hazeY = e.y * VisibleHeight * scale;
		}

		// w is made larger than the game's own, so depth stays in range when part of the panel is nearer than its centre
		constexpr float s = 2 / PanelDistance;
		XrVector3f center = s_panel.center;
		center.x -= view.eyeX[eye];
		const XrVector3f columns[3] = { s_panel.right * (PanelHalfWidth * s), s_panel.up * (PanelHalfWidth / ScreenAspect * s), center * s };
		auto& p = e.panel;
		for (int c = 0; c < 3; c++)
		{
			const XrVector3f& v = columns[c];
			p[0][c] = e.x * v.x + e.shiftX * v.z;
			p[1][c] = e.y * v.y + e.shiftY * v.z;
			p[2][c] = -v.z;
		}

		// Inverse (up to a positive factor), to express the panel's edges in this eye's clip space
		float inv[3][3];
		for (int i = 0; i < 3; i++)
			for (int j = 0; j < 3; j++)
				inv[i][j] = p[(j + 1) % 3][(i + 1) % 3] * p[(j + 2) % 3][(i + 2) % 3] - p[(j + 1) % 3][(i + 2) % 3] * p[(j + 2) % 3][(i + 1) % 3];
		const float sign = p[0][0] * inv[0][0] + p[0][1] * inv[1][0] + p[0][2] * inv[2][0] < 0 ? -1.0f : 1.0f;
		const float edges[4][3] = { { 1, 0, 1 }, { -1, 0, 1 }, { 0, 1, VisibleLines / 448.0f }, { 0, -1, VisibleLines / 448.0f } };
		for (int i = 0; i < 4; i++)
		{
			float plane[3] = {};
			for (int j = 0; j < 3; j++)
				for (int k = 0; k < 3; k++)
					plane[j] += sign * edges[i][k] * inv[k][j];
			const float all[4] = { plane[0], plane[1], 0, plane[2] };
			memcpy(e.clip[i], all, sizeof(all));
		}
		return e;
	}

	// Hides whatever the game draws outside the visible part of its screen, such as the letterbox bars
	void ClipToPanel(const EyeView* e)
	{
		s_device->SetRenderState(D3DRS_CLIPPLANEENABLE, e ? 0xF : 0);
		for (int i = 0; e && i < 4; i++)
			s_device->SetClipPlane(i, e->clip[i]);
	}

	// Fades and full-screen filters are drawn with a depth range of 10000 or more, 2D elements with 100
	bool IsFullScreen(const ProjectionCommand* cmd)
	{
		return cmd->type != 0 && cmd->mtx[2][2] > 0 && cmd->mtx[2][2] < 0.00011f;
	}

	void SetEyeProjection(ProjectionCommand* cmd, const EyeView& e, bool isPanel)
	{
		auto& m = cmd->mtx;
		const bool isMainCamera = re4t::vr::FindView(m) != nullptr;
		if (isMainCamera)
			m[3][0] = 0;
		if (isMainCamera && !isPanel) // the HUD uses the main camera too
		{
			const float world[2][4] = { { e.x, 0, e.shiftX, -e.x * e.eyeX }, { 0, e.y, e.shiftY, 0 } };
			memcpy(m, world, sizeof(world));
		}
		else if (isPanel && IsFullScreen(cmd))
			ClipToPanel(nullptr);
		else if (isPanel)
		{
			for (int c = 0; c < 4; c++)
			{
				const float x = m[0][c], y = m[1][c], w = m[3][c];
				m[0][c] = e.panel[0][0] * x + e.panel[0][1] * y + e.panel[0][2] * w;
				m[1][c] = e.panel[1][0] * x + e.panel[1][1] * y + e.panel[1][2] * w;
				m[3][c] = e.panel[2][0] * x + e.panel[2][1] * y + e.panel[2][2] * w;
			}
			ClipToPanel(&e);
		}
	}

	// Heat haze, splashes and glass show a copy of the screen, found by projecting their position with the main camera. That
	// has to be the projection the eye's image was drawn with, or the copy is shifted and the effect's outline shows.
	struct ScreenTexture
	{
		float cameraX = 0, cameraY = 0; // the main camera's projection scale
		float positions[10][3][4] = {}; // model to camera, by matrix slot

		void Remember(const MatrixCommand* cmd)
		{
			if (cmd->id >= 0 && cmd->id / 3 < (int)std::size(positions))
				memcpy(positions[cmd->id / 3], cmd->mtx, sizeof(cmd->mtx));
		}

		// Such a matrix is C_MTXLightPerspective * position. Anything else is left alone. Some effects add an offset to the
		// centre of the copy (0.5, 0.5).
		bool Fix(MatrixCommand* cmd, const EyeView& e) const
		{
			auto& m = cmd->mtx;
			float centreX, centreY;
			const auto matches = [&](const float(&p)[3][4]) {
				int largest = 0;
				for (int c = 1; c < 3; c++)
					if (std::abs(p[2][c]) > std::abs(p[2][largest]))
						largest = c;
				if (std::abs(p[2][largest]) < 0.001f)
					return false;
				centreX = -(m[0][largest] - 0.5f * cameraX * p[0][largest]) / p[2][largest];
				centreY = -(m[1][largest] + 0.5f * cameraY * p[1][largest]) / p[2][largest];
				if (std::abs(centreX - 0.5f) > 0.4f || std::abs(centreY - 0.5f) > 0.4f)
					return false;

				float size = 0, error = 0;
				for (int c = 0; c < 4; c++)
				{
					const float w = -p[2][c];
					const float scale = c == 3 ? 0.001f : 1.0f; // units to about metres
					size += std::abs(m[2][c]) * scale;
					error += (std::abs(m[2][c] - w) + std::abs(m[0][c] - (0.5f * cameraX * p[0][c] + centreX * w)) +
						std::abs(m[1][c] - (-0.5f * cameraY * p[1][c] + centreY * w))) * scale;
				}
				return size > 0.1f && error < size * 0.01f;
			};
			if (!cameraX)
				return false;
			for (const auto& p : positions)
			{
				if (!matches(p))
					continue;
				for (int c = 0; c < 4; c++)
				{
					const float w = -p[2][c];
					m[0][c] = 0.5f * (e.x * p[0][c] + e.shiftX * p[2][c]) + (0.5f + (centreX - 0.5f) * e.hazeX) * w;
					m[1][c] = -0.5f * (e.y * p[1][c] + e.shiftY * p[2][c]) + (0.5f + (centreY - 0.5f) * e.hazeY) * w;
				}
				m[0][3] -= 0.5f * e.x * e.eyeX;
				return true;
			}
			return false;
		}
	} s_screenTexture;

	// Moves the eye sideways by eyeX game units: P' = P * T(-eyeX, 0, 0)
	void PlayCommand(Command* cmd, float eyeX)
	{
		auto proj = (ProjectionCommand*)cmd;
		if (eyeX == 0.0f || (void*)cmd->func != s_setProjection || proj->type != 0)
		{
			cmd->func(cmd);
			return;
		}
		const float saved = proj->mtx[0][3];
		proj->mtx[0][3] -= proj->mtx[0][0] * eyeX;
		cmd->func(cmd);
		proj->mtx[0][3] = saved;
	}

	struct Stats
	{
		uint32_t frames = 0, commands = 0, splitQueues = 0, afterCopyDisp = 0, argsChanged = 0, screenTextures = 0, hazes = 0;
		uint32_t maxBytes = 0, maxCommands = 0;
		double passMs[2] = {}, maxPassMs[2] = {};
		std::map<void*, uint32_t> histogram;
		std::set<std::vector<float>> projections;
		Clock::time_point start = Clock::now();
	} s_stats;

	void PlayPass(Queue* q, uint32_t end, int eye, float eyeX, const EyeView* view = nullptr)
	{
		bool isPanel = false; // everything after post processing is 2D
		size_t screenCopyAt = SIZE_MAX; // the last command that placed a screen copy
		const bool first = eye == 0;
		SwitchEye(eye);
		auto& dests = s_history[eye].dests;
		dests.clear();
		size_t i = 0;
		if (first)
			s_copyTexHistory.clear();

		for (uint32_t pos = 0; pos < end; i++)
		{
			auto cmd = (Command*)(q->data + pos);
			pos += cmd->size;
			q->readPos = pos;

			if (first)
				s_copyTexHistory.push_back(*s_pCopyTex);
			else
				*s_pCopyTex = s_copyTexHistory[i];

			if (cmd->func && (first || !IsOneShot((void*)cmd->func)))
			{
				isPanel |= (void*)cmd->func == s_postProcess;
				if (view && (void*)cmd->func == s_setProjection)
				{
					auto proj = (ProjectionCommand*)cmd;
					float saved[4][4];
					memcpy(saved, proj->mtx, sizeof(saved));
					if (re4t::vr::FindView(proj->mtx))
					{
						s_screenTexture.cameraX = proj->mtx[0][0];
						s_screenTexture.cameraY = proj->mtx[1][1];
					}
					SetEyeProjection(proj, *view, isPanel);
					cmd->func(cmd);
					memcpy(proj->mtx, saved, sizeof(saved));
				}
				else if (view && (void*)cmd->func == s_loadTexMtx)
				{
					auto load = (MatrixCommand*)cmd;
					float saved[3][4];
					memcpy(saved, load->mtx, sizeof(saved));
					if (s_screenTexture.Fix(load, *view))
					{
						s_stats.screenTextures++;
						screenCopyAt = i;
					}
					cmd->func(cmd);
					memcpy(load->mtx, saved, sizeof(saved));
				}
				else if (view && (void*)cmd->func == s_setIndirectMtx && screenCopyAt < i && i - screenCopyAt < 10)
				{
					auto shift = (IndirectMatrixCommand*)cmd;
					float saved[2][3];
					memcpy(saved, shift->mtx, sizeof(saved));
					for (int c = 0; c < 3; c++)
					{
						shift->mtx[0][c] *= view->hazeX;
						shift->mtx[1][c] *= view->hazeY;
					}
					cmd->func(cmd);
					memcpy(shift->mtx, saved, sizeof(saved));
					s_stats.hazes++;
				}
				else
				{
					if (view && (void*)cmd->func == s_loadPosMtx)
						s_screenTexture.Remember((MatrixCommand*)cmd);
					PlayCommand(cmd, eyeX);
				}
				if ((void*)cmd->func == s_copyTexCmd)
				{
					auto copy = (CopyTexCommand*)cmd;
					if (copy->slot != 7 && copy->slot != 8 && copy->dest->id == -1) // 7 and 8 are per-frame textures
						dests[copy->dest] = copy->dest->texture;
				}
			}
		}
	}

	double FreeAddressSpaceMB(double& largest)
	{
		double total = 0;
		largest = 0;
		MEMORY_BASIC_INFORMATION m;
		for (char* p = nullptr; VirtualQuery(p, &m, sizeof(m)); p = (char*)m.BaseAddress + m.RegionSize)
		{
			if (m.State == MEM_FREE)
			{
				total += m.RegionSize / 1048576.0;
				largest = std::max(largest, m.RegionSize / 1048576.0);
			}
			if ((char*)m.BaseAddress + m.RegionSize <= p)
				break;
		}
		return total;
	}

	void LogStats()
	{
		const auto now = Clock::now();
		const double ms = Ms(s_stats.start, now);
		if (ms < 5000 || !s_stats.frames)
			return;

		double largest;
		const double freeMB = FreeAddressSpaceMB(largest);
		const uint32_t n = s_stats.frames;
		spd::log()->info("[VR] room {:#x}: {:.1f} fps, queue max {} KB of 3072, commands avg {} max {}, queues without GXCopyDisp {}, commands after GXCopyDisp {}, distinct projections {}",
			GlobalPtr() ? GlobalPtr()->curRoomId_4FAC : 0, n * 1000.0 / ms, s_stats.maxBytes / 1024, s_stats.commands / n, s_stats.maxCommands,
			s_stats.splitQueues, s_stats.afterCopyDisp, s_stats.projections.size());
		spd::log()->info("[VR]   address space free {:.0f} MB, largest block {:.0f} MB", freeMB, largest);
		if (s_stats.screenTextures)
			spd::log()->info("[VR]   screen copies projected per eye: {}, heat haze scaled: {}", s_stats.screenTextures, s_stats.hazes);
		if (s_mode >= re4t::vr::ReplayTest::ZeroChange)
			spd::log()->info("[VR]   CPU per pass: A avg {:.2f} max {:.2f} ms, B avg {:.2f} max {:.2f} ms; frames whose arguments changed during pass A: {}",
				s_stats.passMs[0] / n, s_stats.maxPassMs[0], s_stats.passMs[1] / n, s_stats.maxPassMs[1], s_stats.argsChanged);

		for (auto& p : s_stats.projections)
			spd::log()->info("[VR]   projection type {} [{:.4f} {:.4f} {:.4f} {:.4f} | {:.6f} {:.4f}]", (int)p[0], p[1], p[2], p[3], p[4], p[5], p[6]);

		std::vector<std::pair<uint32_t, void*>> top;
		for (auto& h : s_stats.histogram)
			top.push_back({ h.second, h.first });
		std::sort(top.rbegin(), top.rend());
		std::string line;
		for (auto& t : top)
			line += fmt::format(" {:x}:{:.1f}", (uintptr_t)t.second, double(t.first) / n);
		spd::log()->info("[VR]   commands per frame:{}", line);

		s_stats = Stats();
	}

	// The game scales its 448-line screen by width only, for a widescreen image. Its screen filters break when the image is
	// taller than that, so in the headset the 448 lines always fill the image. The virtual screen undoes the stretching.
	void SetViewportScale(bool fill)
	{
		static float normal = 0, ours = 0;
		if (*s_pViewportScale[0] != ours)
			normal = *s_pViewportScale[0]; // the game has set it
		const float scale = fill ? *s_pBackBufferHeight / 448.0f : normal;
		// The saved copies too: the game thread saves and restores the setting around its shadow pass, and would otherwise
		// bring back the old value
		ours = scale;
		for (float* p : s_pViewportScale)
			*p = scale;
	}

	// The game sets its own scale again in every frame. The game thread is recording the next frame at that time, and places
	// its screen effects with it, so the value has to be put right immediately.
	void(__cdecl* VIConfigure_orig)(uint16_t width, uint16_t height);
	void __cdecl VIConfigure_hook(uint16_t width, uint16_t height)
	{
		VIConfigure_orig(width, height);
		SetViewportScale(re4t::vr::IsSessionRunning());
	}

	// Projects a position onto a copy of the screen. The game expects the copy to hold only its 336 visible lines, but in the
	// headset it has all 448.
	float* __cdecl LightPerspective_hook(float* m, float fovY, float aspect, float scaleS, float scaleT, float transS, float transT)
	{
		if (re4t::vr::IsSessionRunning() && std::abs(aspect - ScreenAspect) < 0.001f && scaleT < 0)
			scaleT = -0.5f;
		const float cot = 1 / std::tan(fovY * 0.5f * 0.0174532924f);
		const float result[12] = { cot / aspect * scaleS, 0, -transS, 0, 0, cot * scaleT, -transT, 0, 0, 0, -1, 0 };
		memcpy(m, result, sizeof(result));
		return m;
	}

	void DrawForHeadset(Queue* q, uint32_t end, const re4t::vr::View* view)
	{
		IDirect3DSurface9* rt = nullptr;
		IDirect3DSurface9* depth = nullptr;
		D3DVIEWPORT9 viewport;
		s_device->GetRenderTarget(0, &rt);
		s_device->GetDepthStencilSurface(&depth);
		s_device->GetViewport(&viewport);

		if (view)
		{
			static uint32_t frame = 0;
			const bool save = s_mode == re4t::vr::ReplayTest::Simulated && ++frame % 120 == 0;
			const re4t::vr::View current = *view;
			s_panel.Update(current.head);
			const D3DCOLOR clearColor = *s_pClearColor;
			const float clearZ = *s_pClearZ;
			CopyTexState copyTexEnd;
			bool saved = false;
			for (int eye = 0; eye < 2; eye++)
			{
				if (eye)
				{
					ClearForReplay(rt, depth, clearColor, clearZ);
					s_device->SetViewport(&viewport);
				}
				const EyeView eyeView = MakeEyeView(current, eye);
				PlayPass(q, end, eye, 0, &eyeView);
				ClipToPanel(nullptr);
				if (!eye)
					copyTexEnd = *s_pCopyTex;
				re4t::vr::SubmitEye(eye, rt, current);
				if (save && (!eye || saved))
					saved = Capture(eye);
			}
			*s_pCopyTex = copyTexEnd;
			if (saved)
				CompareImages(frame, "eyes");
		}
		else
		{
			PlayPass(q, end, 0, 0);
			static uint32_t frame = 0;
			if (s_mode == re4t::vr::ReplayTest::Simulated && ++frame % 120 == 0 && Capture(0) && Capture(1))
				CompareImages(frame, "screen");
			re4t::vr::SubmitScreen(rt, VisibleLines / 448.0f, ScreenAspect * 448.0f / VisibleLines);
		}
		if (rt) rt->Release();
		if (depth) depth->Release();
	}

	void __cdecl FrameBegin_hook()
	{
		FrameBegin_orig();

		Queue* q = *s_ppQueue;
		if (!q || *s_pDeviceLost || !s_device || !q->writePos)
			return;

		// Not earlier: loading the OpenXR runtime while the graphics driver is still starting up can deadlock, as both load
		// DLLs and take the driver's locks in opposite order
		static int framesDrawn = 0;
		if (s_postProcess && framesDrawn < 60 && ++framesDrawn == 60 && (s_mode == re4t::vr::ReplayTest::Off || s_mode == re4t::vr::ReplayTest::Simulated))
			re4t::vr::StartSession(s_device, s_mode == re4t::vr::ReplayTest::Simulated);

		if (s_postProcess)
			SetViewportScale(re4t::vr::IsSessionRunning());

		// Find where the frame ends
		uint32_t end = 0, count = 0;
		const re4t::vr::View* view = nullptr;
		bool found = false;
		while (end < q->writePos)
		{
			auto cmd = (Command*)(q->data + end);
			if (cmd->size < sizeof(Command))
			{
				spd::log()->error("[VR] malformed command at {:#x}, leaving this frame alone", end);
				return;
			}
			if (s_mode != re4t::vr::ReplayTest::Off)
				s_stats.histogram[(void*)cmd->func]++;
			if (!view && (void*)cmd->func == s_setProjection)
				view = re4t::vr::FindView(((ProjectionCommand*)cmd)->mtx);
			if ((void*)cmd->func == s_setProjection && s_stats.projections.size() < 24)
			{
				auto p = (ProjectionCommand*)cmd;
				s_stats.projections.insert({ (float)p->type, p->mtx[0][0], p->mtx[1][1], p->mtx[0][p->type ? 3 : 2], p->mtx[1][p->type ? 3 : 2], p->mtx[2][2], p->mtx[2][3] });
			}
			if ((void*)cmd->func == s_copyDisp)
			{
				found = true;
				break;
			}
			end += cmd->size;
			count++;
		}

		if (found)
		{
			auto disp = (Command*)(q->data + end);
			s_stats.afterCopyDisp += end + disp->size < q->writePos;
		}
		else
			s_stats.splitQueues++;
		s_stats.frames++;
		s_stats.commands += count;
		s_stats.maxCommands = std::max(s_stats.maxCommands, count);
		s_stats.maxBytes = std::max(s_stats.maxBytes, q->writePos);

		const bool isTest = s_mode == re4t::vr::ReplayTest::ZeroChange || s_mode == re4t::vr::ReplayTest::EyeOffset;
		if (!isTest && found && end && re4t::vr::IsSessionRunning())
			DrawForHeadset(q, end, view);
		else if (isTest && found && end)
		{
			static uint32_t frame = 0;
			frame++;
			const bool compare = frame % 120 == 0;
			const float eye = s_mode == re4t::vr::ReplayTest::EyeOffset ? 32.0f : 0.0f; // 64mm apart

			IDirect3DSurface9* rt = nullptr;
			IDirect3DSurface9* depth = nullptr;
			D3DVIEWPORT9 viewport;
			s_device->GetRenderTarget(0, &rt);
			s_device->GetDepthStencilSurface(&depth);
			s_device->GetViewport(&viewport);
			const D3DCOLOR clearColor = *s_pClearColor;
			const float clearZ = *s_pClearZ;

			const uint64_t hash = compare ? Hash(q->data, end) : 0;
			const auto t0 = Clock::now();
			PlayPass(q, end, 0, -eye);
			const auto t1 = Clock::now();
			const CopyTexState copyTexEnd = *s_pCopyTex;
			if (compare && Hash(q->data, end) != hash)
				s_stats.argsChanged++;
			const bool captured = compare && Capture(0);

			ClearForReplay(rt, depth, clearColor, clearZ);
			s_device->SetViewport(&viewport);

			const auto t2 = Clock::now();
			PlayPass(q, end, 1, eye);
			const auto t3 = Clock::now();
			*s_pCopyTex = copyTexEnd;
			if (captured && Capture(1))
				CompareImages(frame, "AB");

			if (rt) rt->Release();
			if (depth) depth->Release();

			const double ms[2] = { Ms(t0, t1), Ms(t2, t3) };
			for (int i = 0; i < 2; i++)
			{
				s_stats.passMs[i] += ms[i];
				s_stats.maxPassMs[i] = std::max(s_stats.maxPassMs[i], ms[i]);
			}
			// q->readPos now points at GXCopyDisp; the game carries on from there
		}

		if (s_mode != re4t::vr::ReplayTest::Off)
			LogStats();
	}
}

void re4t::vr::OnDeviceCreated(IDirect3DDevice9* device)
{
	s_device = device;
}

void re4t::vr::OnDeviceReset()
{
	ReleaseHistory();
	ReleaseImages();
}

void re4t::vr::InitStereoReplay()
{
	s_mode = (ReplayTest)re4t::cfg->iVRReplayTest;
	if (s_mode == ReplayTest::Off && !re4t::cfg->bVREnabled)
		return;

	auto begin = hook::pattern("E8 ? ? ? ? 8B 35 ? ? ? ? 8B 8E 00 00 30 00 8B 3D ? ? ? ? 3B 0D");
	auto loop = hook::pattern("39 1D ? ? ? ? 74 41 8B 08 81 F9 ? ? ? ? 74 37 81 F9 ? ? ? ? 74 2F 81 F9 ? ? ? ? 74 27 81 F9 ? ? ? ? 74 1F 81 F9 ? ? ? ? 74 17 81 F9 ? ? ? ? 74 0F 81 F9 ? ? ? ? 74 07");
	auto proj = hook::pattern("B9 10 00 00 00 C7 00 ? ? ? ? F3 A5 8B 4D 0C 5F 89 48 48 5E 5D C3");
	auto copyTex = hook::pattern("0F B6 0D ? ? ? ? 8B 55 10 51 52");
	auto slots = hook::pattern("8D 04 82 8D 3C 85 ? ? ? ? 85 FF 74 16 39 0C C5 ? ? ? ? 75 0D");
	auto copyCmd = hook::pattern("89 48 08 8B 4D 10 C7 00 ? ? ? ? 88 50 0C 89 48 10 5D C3");
	auto clear = hook::pattern("D9 05 ? ? ? ? 8B 08 8B 15 ? ? ? ? 57 51 D9 1C 24 52 6A 07");
	for (size_t i = 0; i < proj.size(); i++)
	{
		auto cmd = *proj.get(i).get<void*>(7);
		if (IsSetProjection((const uint8_t*)cmd))
			s_setProjection = cmd;
	}
	if (begin.size() != 1 || loop.size() != 1 || !s_setProjection || copyTex.size() != 1 || clear.size() != 1 || slots.size() != 1 || copyCmd.size() != 1)
	{
		spd::log()->error("[VR] unsupported game version ({} {} {} {} {} {} {}), VR stays off", begin.size(), loop.size(), proj.size(), copyTex.size(), clear.size(), slots.size(), copyCmd.size());
		return;
	}

	s_ppQueue = *begin.get(0).get<Queue**>(7);
	s_pDeviceLost = *loop.get(0).get<int*>(2);
	s_copyDisp = *loop.get(0).get<void*>(12);
	for (int i = 0; i < 6; i++)
		s_oneShot[i] = *loop.get(0).get<void*>(20 + i * 8);
	s_pCopyTex = *copyTex.get(0).get<CopyTexState*>(3);
	s_slotTextures = *slots.get(0).get<IDirect3DTexture9**>(6);
	s_slotSizes = *slots.get(0).get<SlotSize*>(17);
	s_copyTexCmd = *copyCmd.get(0).get<void*>(8);
	s_pClearZ = *clear.get(0).get<float*>(2);
	s_pClearColor = *clear.get(0).get<D3DCOLOR*>(10);

	if (re4t::cfg->bVREnabled)
	{
		// Render(): GXDoPostProcess(); ExecOt(0x13);
		auto post = hook::pattern("E8 ? ? ? ? 6A 13 E8 ? ? ? ? A1");
		auto scale = hook::pattern("74 2B D9 1D ? ? ? ? D9 45 0C D9 15 ? ? ? ? D9 45 F8 D9 1D ? ? ? ? D9 1D");
		auto size = hook::pattern("55 8B EC A1 ? ? ? ? DB 05 ? ? ? ? 83 EC 08 85 C0 79 06 D8 05 ? ? ? ? 0F B7 4D 08");
		auto save = hook::pattern("C7 04 01 ? ? ? ? D9 05 ? ? ? ? D9 15 ? ? ? ? D9 1D ? ? ? ? C3"); // [0] saves, [1] restores
		auto configure = hook::pattern("0F B7 48 0A 0F B7 50 08 51 52 E8");
		auto light = hook::pattern("55 8B EC D9 45 0C DC 0D ? ? ? ? D9 5D 0C D9 45 0C DC 0D ? ? ? ? D9 5D 0C D9 45 0C E8 ? ? ? ? D9 5D 0C D9 45 0C 8B 45 08 D9 E8 DE F1 D9 5D 0C D9 45 0C D9 C0 D8 75 10 D8 4D 14");
		auto posMtx = hook::pattern("BA 3C 00 00 00 66 89 50 04 01 91 04 00 30 00 FF 81 08 00 30 00 57 8D 78 08 B9 0C 00 00 00 C7 00 ? ? ? ? F3 A5"); // [0] normals, [1] positions
		auto texMtx = hook::pattern("C7 00 ? ? ? ? F3 A5 8B 4D 0C 5F 89 48 38 89 50 3C 5E");
		auto indirect = hook::pattern("C7 00 ? ? ? ? 8B 11 89 50 0C 8B 51 04 89 50 10 8B 51 08 89 50 14 8B 51 0C 89 50 18 8B 51 10 89 50 1C 8B 49 14 8A 55 10");
		uint32_t* configureCall = nullptr;
		for (size_t i = 0; i < configure.size() && size.size() == 1; i++)
		{
			const uint8_t* p = configure.get(i).get<uint8_t>(10);
			p += 5 + *(const int32_t*)(p + 1);
			while (*p == 0xE9)
				p += 5 + *(const int32_t*)(p + 1);
			if (p == size.get(0).get<uint8_t>(0))
				configureCall = configure.get(i).get<uint32_t>(10);
		}
		if (post.size() != 1 || scale.size() != 1 || size.size() != 1 || save.size() != 2 || !configureCall || light.size() != 1 ||
			posMtx.size() != 2 || texMtx.size() != 1 || indirect.size() != 1 || !InitCamera())
		{
			spd::log()->error("[VR] unsupported game version ({} {} {} {} {} {} {} {} {}), VR stays off", post.size(), scale.size(), size.size(),
				save.size(), configureCall != nullptr, light.size(), posMtx.size(), texMtx.size(), indirect.size());
			return;
		}
		if (re4t::cfg->bVRMotionControllers && !re4t::vr::InitGamepad())
			spd::log()->error("[VR] can't add the motion controllers to the game's gamepad");
		s_loadPosMtx = *posMtx.get(1).get<void*>(32);
		s_setIndirectMtx = *indirect.get(0).get<void*>(2);
		s_loadTexMtx = *texMtx.get(0).get<void*>(2);
		ReadCall(configureCall, VIConfigure_orig);
		InjectHook(configureCall, VIConfigure_hook, HookType::Call);
		InjectHook(light.get(0).get<uint32_t>(0), LightPerspective_hook, HookType::Jump); // replaced completely
		// Its recorder stores the command with: mov dword ptr [ecx+eax], imm32
		const uint8_t* p = post.get(0).get<uint8_t>(0);
		p += 5 + *(const int32_t*)(p + 1);
		while (*p == 0xE9)
			p += 5 + *(const int32_t*)(p + 1);
		for (int i = 0; i < 0x60 && !s_postProcess; i++)
			if (p[i] == 0xC7 && p[i + 1] == 0x04)
				s_postProcess = *(void**)(p + i + 3);
		s_pViewportScale[0] = *scale.get(0).get<float*>(13);
		s_pViewportScale[1] = *scale.get(0).get<float*>(28);
		s_pViewportScale[2] = *save.get(0).get<float*>(15);
		s_pViewportScale[3] = *save.get(0).get<float*>(21);
		s_pBackBufferWidth = *size.get(0).get<uint32_t*>(4);
		s_pBackBufferHeight = *size.get(0).get<uint32_t*>(0x35);
	}

	ReadCall(begin.get(0).get<uint32_t>(0), FrameBegin_orig);
	InjectHook(begin.get(0).get<uint32_t>(0), FrameBegin_hook);
	spd::log()->info("[VR] queue replay test mode {} active", (int)s_mode);
}
