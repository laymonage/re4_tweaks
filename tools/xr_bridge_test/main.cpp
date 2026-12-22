// Standalone 32-bit proof of the D3D9 -> OpenXR image bridge. No game, no injection.
//   xr_bridge_test classic|ex|on12        bridge + address-space checks, no headset
//   xr_bridge_test xrprobe                runtime / system query only
//   xr_bridge_test xr [seconds]           submit red (left) / blue (right) through route A
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d9.h>
#include <d3d9on12.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
using Microsoft::WRL::ComPtr;

static int g_fail = 0;
static bool Check(bool ok, const char* what, long code = 0) {
    printf("  [%s] %s", ok ? "PASS" : "FAIL", what);
    if (!ok) { printf(" (0x%08lX)", (unsigned long)code); ++g_fail; }
    printf("\n"); fflush(stdout);
    return ok;
}
static double Now() { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return 1000.0 * c.QuadPart / f.QuadPart; }
static double Pct(std::vector<double> v, double p) { std::sort(v.begin(), v.end()); return v[(size_t)(p * (v.size() - 1))]; }

struct VA { double freeMB, largestMB; };
static VA FreeVA() {
    VA r{}; MEMORY_BASIC_INFORMATION m; char* p = nullptr;
    while (VirtualQuery(p, &m, sizeof m)) {
        if (m.State == MEM_FREE) { double s = m.RegionSize / 1048576.0; r.freeMB += s; r.largestMB = std::max(r.largestMB, s); }
        char* n = (char*)m.BaseAddress + m.RegionSize; if (n <= p) break; p = n;
    }
    return r;
}
static HWND Window() {
    return CreateWindowA("STATIC", "xr_bridge_test", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, GetModuleHandleA(nullptr), nullptr);
}
static D3DPRESENT_PARAMETERS PP(HWND w) {
    D3DPRESENT_PARAMETERS p{}; p.BackBufferWidth = 640; p.BackBufferHeight = 480; p.BackBufferFormat = D3DFMT_A8R8G8B8;
    p.BackBufferCount = 1; p.SwapEffect = D3DSWAPEFFECT_DISCARD; p.hDeviceWindow = w; p.Windowed = TRUE;
    p.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE; return p;
}
// FPU_PRESERVE: a device made without it changes x87 precision process-wide.
static const DWORD kFlags = D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE | D3DCREATE_MULTITHREADED;
static const UINT kEye = 2160;

static void WaitGpu9(IDirect3DDevice9* d) {
    ComPtr<IDirect3DQuery9> q; d->CreateQuery(D3DQUERYTYPE_EVENT, &q); q->Issue(D3DISSUE_END);
    while (q->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE) YieldProcessor();
}

// HD-Project-like load: DXT5 2048 with full mips (~5.3 MB each).
static const int kTex = 120;
static bool FillLevels(IDirect3DTexture9* t, BYTE v) {
    for (DWORD l = 0; l < t->GetLevelCount(); ++l) {
        D3DLOCKED_RECT r; D3DSURFACE_DESC d; t->GetLevelDesc(l, &d);
        if (FAILED(t->LockRect(l, &r, nullptr, 0))) return false;
        memset(r.pBits, v, r.Pitch * std::max(1u, (d.Height + 3) / 4)); t->UnlockRect(l);
    }
    return true;
}
static void TextureLoad(IDirect3DDevice9* d, bool managed) {
    VA a = FreeVA(); double t0 = Now(); std::vector<ComPtr<IDirect3DTexture9>> keep; bool ok = true;
    d->BeginScene();
    for (int i = 0; i < kTex && ok; ++i) {
        ComPtr<IDirect3DTexture9> t, s;
        if (managed) {
            ok = SUCCEEDED(d->CreateTexture(2048, 2048, 0, 0, D3DFMT_DXT5, D3DPOOL_MANAGED, &t, nullptr)) && FillLevels(t.Get(), (BYTE)i);
        } else {
            ok = SUCCEEDED(d->CreateTexture(2048, 2048, 0, 0, D3DFMT_DXT5, D3DPOOL_SYSTEMMEM, &s, nullptr)) && FillLevels(s.Get(), (BYTE)i)
              && SUCCEEDED(d->CreateTexture(2048, 2048, 0, 0, D3DFMT_DXT5, D3DPOOL_DEFAULT, &t, nullptr)) && SUCCEEDED(d->UpdateTexture(s.Get(), t.Get()));
        }
        if (ok) { // draw with it, as residency is only paid for on use
            struct V { float x, y, z, w, u, v; } q[3] = {{0,0,0,1,0,0},{8,0,0,1,1,0},{0,8,0,1,0,1}};
            d->SetTexture(0, t.Get()); d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1); d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, q, sizeof(V)); keep.push_back(t);
        }
    }
    d->SetTexture(0, nullptr); d->EndScene(); WaitGpu9(d); d->Present(nullptr, nullptr, nullptr, nullptr); WaitGpu9(d);
    VA b = FreeVA();
    Check(ok, managed ? "120 HD textures, MANAGED" : "120 HD textures, DEFAULT + staging");
    printf("  address space used %.0f MB (free %.0f MB, largest block %.0f MB), %.0f ms\n", a.freeMB - b.freeMB, b.freeMB, b.largestMB, Now() - t0);
}

static void RunClassic() {
    printf("classic D3D9 (what the game does today)\n"); VA v0 = FreeVA(); HWND w = Window();
    ComPtr<IDirect3D9> d3d; d3d.Attach(Direct3DCreate9(D3D_SDK_VERSION)); auto pp = PP(w); ComPtr<IDirect3DDevice9> d;
    HRESULT hr = d3d->CreateDevice(0, D3DDEVTYPE_HAL, w, kFlags, &pp, &d); if (!Check(SUCCEEDED(hr), "create device", hr)) return;
    printf("  device cost %.0f MB\n", v0.freeMB - FreeVA().freeMB);
    HANDLE sh = nullptr; ComPtr<IDirect3DTexture9> t;
    hr = d->CreateTexture(64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &t, &sh);
    Check(FAILED(hr), "shared texture is refused (expected)");
    TextureLoad(d.Get(), true);
}

static bool MakeD3D11(const LUID* luid, ComPtr<ID3D11Device>& dev, ComPtr<ID3D11DeviceContext>& ctx) {
    ComPtr<IDXGIFactory1> f; CreateDXGIFactory1(IID_PPV_ARGS(&f)); ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 ds; a->GetDesc1(&ds);
        if (!memcmp(&ds.AdapterLuid, luid, sizeof(LUID))) {
            printf("  adapter: %ls\n", ds.Description); D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
            return SUCCEEDED(D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx));
        }
    }
    return false;
}
struct RouteA {
    ComPtr<IDirect3D9Ex> d3d; ComPtr<IDirect3DDevice9Ex> d9; ComPtr<ID3D11Device> d11; ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDirect3DTexture9> t9[2]; ComPtr<IDirect3DSurface9> s9[2]; ComPtr<ID3D11Texture2D> t11[2]; D3DPRESENT_PARAMETERS pp;
    bool Init(const LUID* want, UINT w, UINT h) {
        HRESULT hr = Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d); if (!Check(SUCCEEDED(hr), "Direct3DCreate9Ex", hr)) return false;
        UINT ad = 0; LUID l{}; bool found = false;
        for (UINT i = 0; i < d3d->GetAdapterCount(); ++i) { d3d->GetAdapterLUID(i, &l); if (!want || !memcmp(&l, want, sizeof l)) { ad = i; found = true; break; } }
        if (!Check(found, "D3D9 adapter matches requested GPU")) return false;
        HWND wnd = Window(); pp = PP(wnd);
        hr = d3d->CreateDeviceEx(ad, D3DDEVTYPE_HAL, wnd, kFlags, &pp, nullptr, &d9); if (!Check(SUCCEEDED(hr), "create D3D9Ex device", hr)) return false;
        if (!Check(MakeD3D11(&l, d11, ctx), "create D3D11 device on same GPU")) return false;
        for (int i = 0; i < 2; ++i) {
            HANDLE sh = nullptr;
            hr = d9->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &t9[i], &sh);
            if (SUCCEEDED(hr)) hr = d11->OpenSharedResource(sh, IID_PPV_ARGS(&t11[i]));
            if (!Check(SUCCEEDED(hr), "shared eye texture opens in D3D11", hr)) return false;
            t9[i]->GetSurfaceLevel(0, &s9[i]);
        }
        return true;
    }
    DWORD Read(int i) {
        D3D11_TEXTURE2D_DESC d; t11[i]->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.MiscFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> s; d11->CreateTexture2D(&d, nullptr, &s); ctx->CopyResource(s.Get(), t11[i].Get());
        D3D11_MAPPED_SUBRESOURCE m; if (FAILED(ctx->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return 0;
        DWORD v = *(DWORD*)((char*)m.pData + (d.Height / 2) * m.RowPitch + (d.Width / 2) * 4); ctx->Unmap(s.Get(), 0); return v;
    }
};
static void RunEx() {
    printf("route A: D3D9Ex -> D3D11 shared texture\n"); VA v0 = FreeVA(); RouteA a; if (!a.Init(nullptr, kEye, kEye)) return;
    printf("  devices + 2 eye targets cost %.0f MB\n", v0.freeMB - FreeVA().freeMB);
    int bad = 0; std::vector<double> t; ComPtr<IDirect3DSurface9> src;
    a.d9->CreateRenderTarget(kEye, kEye, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &src, nullptr);
    for (int i = 0; i < 200; ++i) {
        DWORD c[2] = { 0xFF000000u | (i * 7919u & 0xFFFFFF), 0xFF000000u | (i * 104729u & 0xFFFFFF) }; double s = Now();
        for (int e = 0; e < 2; ++e) { a.d9->ColorFill(src.Get(), nullptr, c[e]); a.d9->StretchRect(src.Get(), nullptr, a.s9[e].Get(), nullptr, D3DTEXF_NONE); }
        WaitGpu9(a.d9.Get()); t.push_back(Now() - s);
        if (i % 10 == 0) for (int e = 0; e < 2; ++e) bad += a.Read(e) != c[e];
    }
    Check(bad == 0, "changing pixels verified on the D3D11 side (40 readbacks)", bad);
    printf("  copy both %ux%u eyes + GPU wait: median %.3f ms, p95 %.3f ms (idle GPU)\n", kEye, kEye, Pct(t, .5), Pct(t, .95));
    ComPtr<IDirect3DTexture9> m; HRESULT hr = a.d9->CreateTexture(64, 64, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &m, nullptr);
    Check(FAILED(hr), "MANAGED refused (expected; wrapper must emulate)");
    // Does DEFAULT content survive a resize without being released?
    ComPtr<IDirect3DTexture9> k; ComPtr<IDirect3DSurface9> ks; a.d9->CreateTexture(64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &k, nullptr); k->GetSurfaceLevel(0, &ks);
    a.d9->ColorFill(ks.Get(), nullptr, 0xFF123456); a.pp.BackBufferWidth = 800; a.pp.BackBufferHeight = 600;
    hr = a.d9->ResetEx(&a.pp, nullptr); Check(SUCCEEDED(hr), "ResetEx with live DEFAULT resources", hr);
    hr = a.d9->Reset(&a.pp); Check(SUCCEEDED(hr), "plain Reset (what the game calls) with live DEFAULT resources", hr);
    ComPtr<IDirect3DSurface9> sys; a.d9->CreateOffscreenPlainSurface(64, 64, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr); a.d9->GetRenderTargetData(ks.Get(), sys.Get());
    D3DLOCKED_RECT r{}; DWORD px = 0; if (SUCCEEDED(sys->LockRect(&r, nullptr, D3DLOCK_READONLY))) { px = *(DWORD*)r.pBits; sys->UnlockRect(); }
    Check(px == 0xFF123456, "content survived both resets", px);
    TextureLoad(a.d9.Get(), false);
}

static void RunOn12() {
    printf("route B: D3D9On12 -> D3D12\n"); VA v0 = FreeVA(); D3D9ON12_ARGS args{}; args.Enable9On12 = TRUE;
    auto create = (IDirect3D9*(WINAPI*)(UINT, D3D9ON12_ARGS*, UINT))GetProcAddress(LoadLibraryA("d3d9.dll"), "Direct3DCreate9On12");
    if (!Check(create != nullptr, "Direct3DCreate9On12 exported")) return;
    ComPtr<IDirect3D9> d3d; d3d.Attach(create(D3D_SDK_VERSION, &args, 1)); if (!Check(d3d != nullptr, "create interface")) return;
    auto pp = PP(Window()); ComPtr<IDirect3DDevice9> d; HRESULT hr = d3d->CreateDevice(0, D3DDEVTYPE_HAL, pp.hDeviceWindow, kFlags, &pp, &d); if (!Check(SUCCEEDED(hr), "create device", hr)) return;
    ComPtr<IDirect3DDevice9On12> on12; hr = d.As(&on12); if (!Check(SUCCEEDED(hr), "device is really 9On12", hr)) return;
    ComPtr<ID3D12Device> d12; hr = on12->GetD3D12Device(IID_PPV_ARGS(&d12)); if (!Check(SUCCEEDED(hr), "adopt D3D12 device", hr)) return;
    D3D12_COMMAND_QUEUE_DESC qd{}; ComPtr<ID3D12CommandQueue> q; d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    ComPtr<ID3D12CommandAllocator> al; d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
    ComPtr<ID3D12GraphicsCommandList> cl; d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al.Get(), nullptr, IID_PPV_ARGS(&cl)); cl->Close();
    ComPtr<ID3D12Fence> fence; d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)); HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    ComPtr<IDirect3DTexture9> t[2]; ComPtr<IDirect3DSurface9> s[2]; ComPtr<ID3D12Resource> dst, rb;
    for (int e = 0; e < 2; ++e) { hr = d->CreateTexture(kEye, kEye, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &t[e], nullptr); if (!Check(SUCCEEDED(hr), "eye texture", hr)) return; t[e]->GetSurfaceLevel(0, &s[e]); }
    printf("  devices + 2 eye targets cost %.0f MB\n", v0.freeMB - FreeVA().freeMB);
    UINT64 fv = 0; int bad = 0, err = 0; std::vector<double> tm; D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; 
    for (int i = 0; i < 200 && !err; ++i) {
        DWORD c[2] = { 0xFF000000u | (i * 7919u & 0xFFFFFF), 0xFF000000u | (i * 104729u & 0xFFFFFF) }; double t0 = Now();
        for (int e = 0; e < 2; ++e) d->ColorFill(s[e].Get(), nullptr, c[e]);
        for (int e = 0; e < 2; ++e) {
            ComPtr<ID3D12Resource> r; hr = on12->UnwrapUnderlyingResource(t[e].Get(), q.Get(), IID_PPV_ARGS(&r)); if (FAILED(hr)) { Check(false, "unwrap", hr); err = 1; break; }
            D3D12_RESOURCE_DESC rd = r->GetDesc();
            if (!dst) {
                UINT64 total; d12->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total); D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT; rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&dst));
                D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                hp.Type = D3D12_HEAP_TYPE_READBACK; d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb));
            }
            bool read = i % 10 == 0; al->Reset(); cl->Reset(al.Get(), nullptr); D3D12_RESOURCE_BARRIER b{}; b.Transition.pResource = r.Get(); b.Transition.Subresource = 0;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE; cl->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION sl{ r.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }, dl{ dst.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }; cl->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
            if (read) { D3D12_TEXTURE_COPY_LOCATION bl{ rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }; bl.PlacedFootprint = fp; cl->CopyTextureRegion(&bl, 0, 0, 0, &sl, nullptr); }
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter); cl->ResourceBarrier(1, &b); cl->Close();
            ID3D12CommandList* ls[] = { cl.Get() }; q->ExecuteCommandLists(1, ls); q->Signal(fence.Get(), ++fv);
            ID3D12Fence* pf = fence.Get(); hr = on12->ReturnUnderlyingResource(t[e].Get(), 1, &fv, &pf); if (FAILED(hr)) { Check(false, "return", hr); err = 1; break; }
            if (fence->GetCompletedValue() < fv) { fence->SetEventOnCompletion(fv, ev); WaitForSingleObject(ev, 5000); }
            if (read) { char* p; rb->Map(0, nullptr, (void**)&p); bad += *(DWORD*)(p + fp.Offset + (kEye / 2) * fp.Footprint.RowPitch + (kEye / 2) * 4) != c[e]; rb->Unmap(0, nullptr); }
        }
        tm.push_back(Now() - t0);
    }
    Check(!err && bad == 0, "changing pixels verified on the D3D12 side (40 readbacks)", bad);
    printf("  copy both %ux%u eyes + GPU wait: median %.3f ms, p95 %.3f ms (idle GPU)\n", kEye, kEye, Pct(tm, .5), Pct(tm, .95));
    TextureLoad(d.Get(), true);
}

static XrInstance g_inst = XR_NULL_HANDLE;
static bool XrOk(XrResult r, const char* what) {
    char s[XR_MAX_RESULT_STRING_SIZE] = "?"; if (g_inst) xrResultToString(g_inst, r, s); else snprintf(s, sizeof s, "%d", (int)r);
    bool ok = XR_SUCCEEDED(r); printf("  [%s] %s: %s\n", ok ? "PASS" : "FAIL", what, s); fflush(stdout); g_fail += !ok; return ok;
}
static void RunXr(bool session, int seconds) {
    printf("OpenXR from a 32-bit process\n"); uint32_t n = 0;
    if (!XrOk(xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr), "enumerate extensions")) return;
    std::vector<XrExtensionProperties> ex(n, { XR_TYPE_EXTENSION_PROPERTIES }); xrEnumerateInstanceExtensionProperties(nullptr, n, &n, ex.data());
    auto has = [&](const char* e) { for (auto& x : ex) if (!strcmp(x.extensionName, e)) return true; return false; };
    for (auto e : { "XR_KHR_D3D11_enable", "XR_KHR_D3D12_enable", "XR_VALVE_frame_controller_interaction", "XR_KHR_generic_controller", "XR_KHR_composition_layer_cylinder", "XR_FB_display_refresh_rate", "XR_KHR_composition_layer_depth", "XR_EXT_hand_tracking" }) printf("  %-42s %s\n", e, has(e) ? "yes" : "no");
    std::vector<const char*> en{ "XR_KHR_D3D11_enable" }; XrInstanceCreateInfo ci{ XR_TYPE_INSTANCE_CREATE_INFO };
    strcpy_s(ci.applicationInfo.applicationName, "bridge test"); ci.applicationInfo.apiVersion = XR_API_VERSION_1_0; ci.enabledExtensionCount = 1; ci.enabledExtensionNames = en.data();
    if (!XrOk(xrCreateInstance(&ci, &g_inst), "create instance")) return;
    XrInstanceProperties ip{ XR_TYPE_INSTANCE_PROPERTIES }; xrGetInstanceProperties(g_inst, &ip); printf("  runtime: %s %u.%u.%u\n", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion), XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));
    XrSystemGetInfo si{ XR_TYPE_SYSTEM_GET_INFO }; si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY; XrSystemId sys;
    if (!XrOk(xrGetSystem(g_inst, &si, &sys), "find headset")) { xrDestroyInstance(g_inst); return; }
    XrSystemProperties sp{ XR_TYPE_SYSTEM_PROPERTIES }; xrGetSystemProperties(g_inst, sys, &sp); printf("  headset: %s\n", sp.systemName);
    XrViewConfigurationView vc[2] = { { XR_TYPE_VIEW_CONFIGURATION_VIEW }, { XR_TYPE_VIEW_CONFIGURATION_VIEW } };
    xrEnumerateViewConfigurationViews(g_inst, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, vc); UINT w = vc[0].recommendedImageRectWidth, h = vc[0].recommendedImageRectHeight; printf("  recommended eye size: %ux%u\n", w, h);
    PFN_xrGetD3D11GraphicsRequirementsKHR req; xrGetInstanceProcAddr(g_inst, "xrGetD3D11GraphicsRequirementsKHR", (PFN_xrVoidFunction*)&req);
    XrGraphicsRequirementsD3D11KHR gr{ XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR }; if (!XrOk(req(g_inst, sys, &gr), "graphics requirements") || !session) { xrDestroyInstance(g_inst); return; }
    RouteA a; if (!a.Init(&gr.adapterLuid, w, h)) return;
    XrGraphicsBindingD3D11KHR gb{ XR_TYPE_GRAPHICS_BINDING_D3D11_KHR }; gb.device = a.d11.Get(); XrSessionCreateInfo sc{ XR_TYPE_SESSION_CREATE_INFO, &gb }; sc.systemId = sys; XrSession ses;
    if (!XrOk(xrCreateSession(g_inst, &sc, &ses), "create session")) return;
    xrEnumerateSwapchainFormats(ses, 0, &n, nullptr); std::vector<int64_t> fm(n); xrEnumerateSwapchainFormats(ses, n, &n, fm.data()); int64_t fmt = 0;
    for (int64_t f : { (int64_t)DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, (int64_t)DXGI_FORMAT_B8G8R8A8_UNORM }) if (!fmt && std::count(fm.begin(), fm.end(), f)) fmt = f;
    Check(fmt != 0, "runtime accepts BGRA8 swapchains"); if (!fmt) return; printf("  swapchain format %lld\n", fmt);
    XrSwapchain ch[2]; std::vector<XrSwapchainImageD3D11KHR> im[2];
    for (int e = 0; e < 2; ++e) {
        XrSwapchainCreateInfo c{ XR_TYPE_SWAPCHAIN_CREATE_INFO }; c.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT; c.format = fmt; c.sampleCount = 1; c.width = w; c.height = h; c.faceCount = c.arraySize = c.mipCount = 1;
        if (!XrOk(xrCreateSwapchain(ses, &c, &ch[e]), "create swapchain")) return; xrEnumerateSwapchainImages(ch[e], 0, &n, nullptr); im[e].assign(n, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR }); xrEnumerateSwapchainImages(ch[e], n, &n, (XrSwapchainImageBaseHeader*)im[e].data());
    }
    XrReferenceSpaceCreateInfo rs{ XR_TYPE_REFERENCE_SPACE_CREATE_INFO }; rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL; rs.poseInReferenceSpace.orientation.w = 1; XrSpace space; xrCreateReferenceSpace(ses, &rs, &space);
    bool run = false, quit = false; int frames = 0, shown = 0; double start = Now(), first = 0; float ipd = 0;
    while (!quit && Now() - start < seconds * 1000.0 + 20000) {
        XrEventDataBuffer e{ XR_TYPE_EVENT_DATA_BUFFER };
        while (xrPollEvent(g_inst, &e) == XR_SUCCESS) {
            if (e.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) { auto st = ((XrEventDataSessionStateChanged*)&e)->state; printf("  session state %d\n", (int)st); fflush(stdout);
                if (st == XR_SESSION_STATE_READY) { XrSessionBeginInfo b{ XR_TYPE_SESSION_BEGIN_INFO }; b.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; run = XrOk(xrBeginSession(ses, &b), "begin session"); }
                if (st == XR_SESSION_STATE_STOPPING) { xrEndSession(ses); run = false; } if (st == XR_SESSION_STATE_EXITING || st == XR_SESSION_STATE_LOSS_PENDING) quit = true; }
            e = { XR_TYPE_EVENT_DATA_BUFFER };
        }
        if (!run) { Sleep(20); continue; }
        XrFrameState fs{ XR_TYPE_FRAME_STATE }; if (XR_FAILED(xrWaitFrame(ses, nullptr, &fs))) break; xrBeginFrame(ses, nullptr);
        XrViewLocateInfo vl{ XR_TYPE_VIEW_LOCATE_INFO }; vl.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; vl.displayTime = fs.predictedDisplayTime; vl.space = space;
        XrViewState vs{ XR_TYPE_VIEW_STATE }; XrView v[2] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } }; xrLocateViews(ses, &vl, &vs, 2, &n, v);
        XrCompositionLayerProjectionView pv[2]{}; XrCompositionLayerProjection pl{ XR_TYPE_COMPOSITION_LAYER_PROJECTION }; const XrCompositionLayerBaseHeader* layers[] = { (XrCompositionLayerBaseHeader*)&pl }; bool draw = fs.shouldRender && (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
        if (draw) {
            a.d9->ColorFill(a.s9[0].Get(), nullptr, 0xFFC00000); a.d9->ColorFill(a.s9[1].Get(), nullptr, 0xFF0000C0); WaitGpu9(a.d9.Get());
            for (int i = 0; i < 2; ++i) { uint32_t ix; xrAcquireSwapchainImage(ch[i], nullptr, &ix); XrSwapchainImageWaitInfo wi{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO }; wi.timeout = XR_INFINITE_DURATION; xrWaitSwapchainImage(ch[i], &wi); a.ctx->CopyResource(im[i][ix].texture, a.t11[i].Get()); xrReleaseSwapchainImage(ch[i], nullptr);
                pv[i] = { XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW }; pv[i].pose = v[i].pose; pv[i].fov = v[i].fov; pv[i].subImage.swapchain = ch[i]; pv[i].subImage.imageRect.extent = { (int)w, (int)h }; }
            pl.space = space; pl.viewCount = 2; pl.views = pv; ipd = v[1].pose.position.x - v[0].pose.position.x; if (!shown++) { first = Now(); for (int i = 0; i < 2; ++i) printf("  eye %d fov L%.1f R%.1f U%.1f D%.1f deg\n", i, v[i].fov.angleLeft * 57.2958f, v[i].fov.angleRight * 57.2958f, v[i].fov.angleUp * 57.2958f, v[i].fov.angleDown * 57.2958f); }
        }
        XrFrameEndInfo fe{ XR_TYPE_FRAME_END_INFO }; fe.displayTime = fs.predictedDisplayTime; fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE; fe.layerCount = draw ? 1 : 0; fe.layers = layers; XrResult r = xrEndFrame(ses, &fe); if (XR_FAILED(r)) { XrOk(r, "end frame"); break; } ++frames;
        if (first && Now() - first > seconds * 1000.0) { xrRequestExitSession(ses); first = Now() + 1e9; }
    }
    Check(shown > 0, "frames submitted with content"); printf("  frames %d, with content %d, eye separation x %.1f mm\n", frames, shown, ipd * 1000); xrDestroyInstance(g_inst);
}
int main(int c, char** v) {
    std::string m = c > 1 ? v[1] : ""; printf("free address space at start: %.0f MB\n", FreeVA().freeMB);
    if (m == "classic") RunClassic(); else if (m == "ex") RunEx(); else if (m == "on12") RunOn12(); else if (m == "xrprobe") RunXr(false, 0); else if (m == "xr") RunXr(true, c > 2 ? atoi(v[2]) : 10); else { puts("modes: classic ex on12 xrprobe xr"); return 2; }
    printf("%s\n", g_fail ? "RESULT: FAILED" : "RESULT: OK"); fflush(stdout); return g_fail != 0;
}
