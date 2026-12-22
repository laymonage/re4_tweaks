#pragma once
#include <d3d9.h>

// Runs the game on a D3D9Ex device, the only kind whose textures can be shared with D3D11 (and so with OpenXR).
// Ex has no D3DPOOL_MANAGED. Managed resources become D3DPOOL_DEFAULT ones, which on Ex survive a device reset and don't
// keep a copy in the game's 32-bit address space.
// Without RE4T_VR (BuildVR in dllmain.vcxproj) these do nothing.
namespace re4t::vr
{
#ifdef RE4T_VR
	void InitDeviceEx();
	IDirect3D9* CreateD3D9(UINT sdkVersion); // nullptr if VR is off or Ex isn't available
	HRESULT CreateDeviceEx(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND focusWindow, DWORD flags, D3DPRESENT_PARAMETERS* params, IDirect3DDevice9** device);
	bool IsDeviceEx();

	// The game renders at the headset's resolution, so its window can't be the same size as the image
	void FitWindow(int& width, int& height);

	void ConvertManagedBuffer(D3DPOOL& pool);
	void ConvertManagedTexture(D3DPOOL& pool, DWORD& usage, UINT width, UINT height, UINT levels, D3DFORMAT format);
#else
	inline void InitDeviceEx() {}
	inline IDirect3D9* CreateD3D9(UINT) { return nullptr; }
	inline HRESULT CreateDeviceEx(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**) { return E_NOTIMPL; }
	inline bool IsDeviceEx() { return false; }
	inline void FitWindow(int&, int&) {}
	inline void ConvertManagedBuffer(D3DPOOL&) {}
	inline void ConvertManagedTexture(D3DPOOL&, DWORD&, UINT, UINT, UINT, D3DFORMAT) {}
#endif
}
