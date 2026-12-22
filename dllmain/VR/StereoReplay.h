#pragma once
#include <d3d9.h>

// M0 instrumentation for the VR port: measures the game's GX command queue and tests replaying it.
namespace re4t::vr
{
	enum class ReplayTest : int
	{
		Off = 0,        // nothing is hooked
		Probe = 1,      // log queue statistics, play normally
		ZeroChange = 2, // play every frame twice with identical matrices and compare the images
		EyeOffset = 3,  // play every frame twice from two eye positions, save both images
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
