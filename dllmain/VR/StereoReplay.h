#pragma once
#include <d3d9.h>

// Draws every frame once per eye by replaying the game's recorded GX commands.
// The test modes measure the queue and check that replaying it is safe.
namespace re4t::vr
{
	enum class ReplayTest : int
	{
		Off = 0,
		Probe = 1,      // log queue statistics, play normally
		ZeroChange = 2, // play every frame twice with identical matrices and compare the images
		EyeOffset = 3,  // play every frame twice from two eye positions, save both images
		Simulated = 4,  // full stereo path with a fake headset, save both images
	};

#ifdef RE4T_VR
	void InitStereoReplay();
	void OnDeviceCreated(IDirect3DDevice9* device); // the real device, not our wrapper
	void OnDeviceReset();                           // releases our D3DPOOL_DEFAULT resources
#else
	inline void InitStereoReplay() {}
	inline void OnDeviceCreated(IDirect3DDevice9*) {}
	inline void OnDeviceReset() {}
#endif
}
