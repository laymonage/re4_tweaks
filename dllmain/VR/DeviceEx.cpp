#include <algorithm>
#include <atomic>
#include "../dllmain.h"
#include "../Settings.h"
#include "DeviceEx.h"

namespace
{
	std::atomic<bool> s_isEx = false;

	using LoadFromMemory_t = HRESULT(WINAPI*)(IDirect3DDevice9*, LPCVOID, UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, DWORD, DWORD, D3DCOLOR, void*, void*, IDirect3DTexture9**);
	using LoadFromFile_t = HRESULT(WINAPI*)(IDirect3DDevice9*, LPCSTR, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, DWORD, DWORD, D3DCOLOR, void*, void*, IDirect3DTexture9**);
	LoadFromMemory_t LoadFromMemory_orig;
	LoadFromFile_t LoadFromFile_orig;

	// Asked for a default pool texture, D3DX fills a temporary system memory one and uploads it
	D3DPOOL TexturePool(D3DPOOL pool) { return s_isEx && pool == D3DPOOL_MANAGED ? D3DPOOL_DEFAULT : pool; }

	HRESULT WINAPI LoadFromMemory_hook(IDirect3DDevice9* device, LPCVOID data, UINT size, UINT width, UINT height, UINT mips, DWORD usage, D3DFORMAT format, D3DPOOL pool,
		DWORD filter, DWORD mipFilter, D3DCOLOR colorKey, void* info, void* palette, IDirect3DTexture9** texture)
	{
		return LoadFromMemory_orig(device, data, size, width, height, mips, usage, format, TexturePool(pool), filter, mipFilter, colorKey, info, palette, texture);
	}

	HRESULT WINAPI LoadFromFile_hook(IDirect3DDevice9* device, LPCSTR file, UINT width, UINT height, UINT mips, DWORD usage, D3DFORMAT format, D3DPOOL pool,
		DWORD filter, DWORD mipFilter, D3DCOLOR colorKey, void* info, void* palette, IDirect3DTexture9** texture)
	{
		return LoadFromFile_orig(device, file, width, height, mips, usage, format, TexturePool(pool), filter, mipFilter, colorKey, info, palette, texture);
	}

	char(__cdecl* GetDisplayMode_orig)(int width, int height, D3DDISPLAYMODE* mode);

	// Only the call made at startup is hooked. The game would pick the closest mode the monitor supports.
	char __cdecl GetStartupDisplayMode_hook(int width, int height, D3DDISPLAYMODE* mode)
	{
		char ret = GetDisplayMode_orig(width, height, mode);
		if (ret)
		{
			mode->Width = re4t::cfg->iVRRenderWidth;
			mode->Height = re4t::cfg->iVRRenderHeight;
			spd::log()->info("[VR] rendering at {}x{}", mode->Width, mode->Height);
		}
		return ret;
	}

	bool HasRenderSize() { return re4t::cfg->bVREnabled && re4t::cfg->iVRRenderWidth && re4t::cfg->iVRRenderHeight; }

	template <typename T>
	bool HookImport(const char* name, T hook, T& orig)
	{
		auto base = (uint8_t*)GetModuleHandleA(nullptr);
		auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
		auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		if (!dir.VirtualAddress)
			return false;

		for (auto desc = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); desc->Name; desc++)
		{
			if (!desc->OriginalFirstThunk)
				continue;
			auto names = (IMAGE_THUNK_DATA*)(base + desc->OriginalFirstThunk);
			auto addresses = (IMAGE_THUNK_DATA*)(base + desc->FirstThunk);
			for (; names->u1.AddressOfData; names++, addresses++)
			{
				if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) || strcmp((const char*)((IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData))->Name, name))
					continue;
				orig = (T)addresses->u1.Function;
				injector::WriteMemory(&addresses->u1.Function, (uintptr_t)hook, true);
				return true;
			}
		}
		return false;
	}
}

bool re4t::vr::IsDeviceEx()
{
	return s_isEx;
}

void re4t::vr::InitDeviceEx()
{
	if (!re4t::cfg->bVREnabled)
		return;

	if (!HookImport("D3DXCreateTextureFromFileInMemoryEx", LoadFromMemory_hook, LoadFromMemory_orig) ||
		!HookImport("D3DXCreateTextureFromFileExA", LoadFromFile_hook, LoadFromFile_orig))
	{
		spd::log()->error("[VR] D3DX imports not found, VR stays off");
		re4t::cfg->bVREnabled = false;
		return;
	}

	if (HasRenderSize())
	{
		auto pattern = hook::pattern("8B 85 ? ? ? ? 8B 8D ? ? ? ? 8D 95 ? ? ? ? 52 50 51 E8 ? ? ? ? 83 C4");
		ReadCall(pattern.count(1).get(0).get<uint32_t>(21), GetDisplayMode_orig);
		InjectHook(pattern.count(1).get(0).get<uint32_t>(21), GetStartupDisplayMode_hook);
	}
}

void re4t::vr::FitWindow(int& width, int& height)
{
	if (!HasRenderSize() || width <= 0 || height <= 0)
		return;
	const float scale = std::min({ 1.0f, 0.8f * GetSystemMetrics(SM_CXSCREEN) / width, 0.8f * GetSystemMetrics(SM_CYSCREEN) / height });
	width = int(width * scale);
	height = int(height * scale);
}

IDirect3D9* re4t::vr::CreateD3D9(UINT sdkVersion)
{
	if (!re4t::cfg->bVREnabled)
		return nullptr;

	IDirect3D9Ex* d3d = nullptr;
	auto create = (HRESULT(WINAPI*)(UINT, IDirect3D9Ex**))GetProcAddress(LoadLibraryA("d3d9.dll"), "Direct3DCreate9Ex");
	HRESULT hr = create ? create(sdkVersion, &d3d) : E_NOTIMPL;
	if (FAILED(hr))
		spd::log()->error("[VR] Direct3DCreate9Ex failed: {:#x}", (uint32_t)hr);
	return d3d;
}

HRESULT re4t::vr::CreateDeviceEx(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND focusWindow, DWORD flags, D3DPRESENT_PARAMETERS* params, IDirect3DDevice9** device)
{
	*device = nullptr;
	IDirect3D9Ex* ex = nullptr;
	if (!re4t::cfg->bVREnabled || FAILED(d3d->QueryInterface(IID_PPV_ARGS(&ex))))
		return E_NOINTERFACE;

	D3DDISPLAYMODEEX mode = { sizeof(mode), params->BackBufferWidth, params->BackBufferHeight, params->FullScreen_RefreshRateInHz, params->BackBufferFormat, D3DSCANLINEORDERING_PROGRESSIVE };
	IDirect3DDevice9Ex* deviceEx = nullptr;
	HRESULT hr = ex->CreateDeviceEx(adapter, type, focusWindow, flags | D3DCREATE_MULTITHREADED, params, params->Windowed ? nullptr : &mode, &deviceEx);
	ex->Release();
	if (SUCCEEDED(hr))
	{
		s_isEx = true;
		*device = deviceEx;
		spd::log()->info("[VR] running on a D3D9Ex device");
	}
	else
		spd::log()->error("[VR] CreateDeviceEx failed: {:#x}", (uint32_t)hr);
	return hr;
}

void re4t::vr::ConvertManagedBuffer(D3DPOOL& pool)
{
	pool = TexturePool(pool);
}

// Only textures the game fills by locking them get here (small video planes). Default pool ones must be dynamic for that.
void re4t::vr::ConvertManagedTexture(D3DPOOL& pool, DWORD& usage, UINT width, UINT height, UINT levels, D3DFORMAT format)
{
	if (TexturePool(pool) == pool)
		return;
	spd::log()->info("[VR] managed texture {}x{}, {} levels, format {} made dynamic", width, height, levels, (int)format);
	pool = D3DPOOL_DEFAULT;
	usage |= D3DUSAGE_DYNAMIC;
}
