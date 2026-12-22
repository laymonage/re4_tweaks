#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>
#include <vector>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include "../dllmain.h"
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include "../Settings.h"
#include "XRSession.h"
#include "XRInput.h"
#include "VRMath.h"

#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d11.lib")

using Microsoft::WRL::ComPtr;
using namespace re4t::vr;

namespace
{
	constexpr XrTime PredictAhead = 30'000'000; // ns; a frame is recorded, then drawn, then picked up by the session thread
	constexpr float ScreenDistance = 3.2f, ScreenWidth = 3.6f; // metres

	// Images travel from the game to the session thread through these. The GPU can be more than a frame behind, so several
	// can be waiting for it, and none may be replaced before it is finished or the headset would never get a new image.
	enum class SlotState { Free, Writing, Drawing, Reading };
	struct Slot
	{
		SlotState state = SlotState::Free;
		uint32_t sequence = 0;
		ComPtr<IDirect3DTexture9> tex9[2];
		ComPtr<IDirect3DSurface9> surface9[2];
		ComPtr<ID3D11Texture2D> tex11[2];
		ComPtr<IDirect3DQuery9> done;
		View view;
		bool isScreen;
		float visibleHeight, aspect;
	} s_slots[4];
	std::mutex s_slotMutex;
	Slot* s_writing = nullptr; // render thread only
	std::atomic<uint32_t> s_dropped = 0;
	UINT s_width = 0, s_height = 0;
	std::atomic<bool> s_haveSlots = false;

	bool s_simulated = false;
	bool s_hasActions = false;
	std::atomic<bool> s_running = false;
	std::atomic<XrTime> s_displayTime = 0;
	std::atomic<bool> s_recentred = false;
	ComPtr<IDirect3DDevice9> s_device9;
	ComPtr<ID3D11Device> s_device11;
	ComPtr<ID3D11DeviceContext> s_context;

	XrInstance s_instance = XR_NULL_HANDLE;
	XrSession s_session = XR_NULL_HANDLE;
	XrSpace s_space = XR_NULL_HANDLE;
	XrSystemId s_system = XR_NULL_SYSTEM_ID;

	struct Swapchain
	{
		XrSwapchain handle = XR_NULL_HANDLE;
		std::vector<XrSwapchainImageD3D11KHR> images;
	} s_swapchains[2];

	// Covers the whole view to hide the cut between the world and the virtual screen
	class Fade
	{
		static constexpr float Seconds = 0.35f;
		Swapchain chain;
		std::vector<ComPtr<ID3D11RenderTargetView>> targets;
		XrSpace headSpace = XR_NULL_HANDLE;
		ULONGLONG start = 0;

	public:
		bool Create();
		void Start() { start = GetTickCount64(); }
		// False when there is nothing to fade
		bool Update(XrCompositionLayerQuad& layer);
	} s_fade;

	bool Ok(XrResult r, const char* what)
	{
		if (XR_SUCCEEDED(r))
			return true;
		char name[XR_MAX_RESULT_STRING_SIZE] = "?";
		if (s_instance)
			xrResultToString(s_instance, r, name);
		spd::log()->error("[VR] {} failed: {} ({})", what, name, (int)r);
		return false;
	}

	bool CreateInstance()
	{
		XrInstanceCreateInfo info{ XR_TYPE_INSTANCE_CREATE_INFO };
		const char* extensions[] = { XR_KHR_D3D11_ENABLE_EXTENSION_NAME, nullptr };
		if (re4t::cfg->bVRMotionControllers)
			extensions[1] = FrameControllerExtension();
		strcpy_s(info.applicationInfo.applicationName, "Resident Evil 4 VR");
		strcpy_s(info.applicationInfo.engineName, "re4_tweaks");
		info.applicationInfo.apiVersion = XR_API_VERSION_1_0;
		info.enabledExtensionCount = extensions[1] ? 2 : 1;
		info.enabledExtensionNames = extensions;
		if (!Ok(xrCreateInstance(&info, &s_instance), "xrCreateInstance"))
			return false;
		if (re4t::cfg->bVRMotionControllers)
			s_hasActions = CreateActions(s_instance, extensions[1] != nullptr);
		return true;
	}

	bool Fade::Create()
	{
		XrSwapchainCreateInfo info{ XR_TYPE_SWAPCHAIN_CREATE_INFO };
		info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
		info.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
		info.width = info.height = 16;
		info.sampleCount = info.faceCount = info.arraySize = info.mipCount = 1;
		XrReferenceSpaceCreateInfo space{ XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
		space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
		space.poseInReferenceSpace.orientation.w = 1;
		if (!Ok(xrCreateReferenceSpace(s_session, &space, &headSpace), "head space for fading") ||
			!Ok(xrCreateSwapchain(s_session, &info, &chain.handle), "swapchain for fading"))
			return false;
		uint32_t n = 0;
		xrEnumerateSwapchainImages(chain.handle, 0, &n, nullptr);
		chain.images.assign(n, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
		xrEnumerateSwapchainImages(chain.handle, n, &n, (XrSwapchainImageBaseHeader*)chain.images.data());
		const CD3D11_RENDER_TARGET_VIEW_DESC desc(D3D11_RTV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
		for (auto& image : chain.images)
			if (FAILED(s_device11->CreateRenderTargetView(image.texture, &desc, &targets.emplace_back())))
			{
				targets.clear();
				return false;
			}
		return true;
	}

	bool Fade::Update(XrCompositionLayerQuad& layer)
	{
		const float black = 1 - (GetTickCount64() - start) / (Seconds * 1000);
		if (targets.empty() || !start || black <= 0)
			return false;
		uint32_t index = 0;
		XrSwapchainImageWaitInfo wait{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
		wait.timeout = XR_INFINITE_DURATION;
		if (XR_FAILED(xrAcquireSwapchainImage(chain.handle, nullptr, &index)) || XR_FAILED(xrWaitSwapchainImage(chain.handle, &wait)))
			return false;
		const float color[4] = { 0, 0, 0, std::min(black, 1.0f) };
		s_context->ClearRenderTargetView(targets[index].Get(), color);
		if (XR_FAILED(xrReleaseSwapchainImage(chain.handle, nullptr)))
			return false;
		layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
		layer.space = headSpace;
		layer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
		layer.subImage.swapchain = chain.handle;
		layer.subImage.imageRect.extent = { 16, 16 };
		layer.pose = { { 0, 0, 0, 1 }, { 0, 0, -1 } };
		layer.size = { 8, 8 };
		return true;
	}

	bool CreateDevice11()
	{
		PFN_xrGetD3D11GraphicsRequirementsKHR getRequirements = nullptr;
		xrGetInstanceProcAddr(s_instance, "xrGetD3D11GraphicsRequirementsKHR", (PFN_xrVoidFunction*)&getRequirements);
		XrGraphicsRequirementsD3D11KHR req{ XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR };
		if (!getRequirements || !Ok(getRequirements(s_instance, s_system, &req), "graphics requirements"))
			return false;

		ComPtr<IDXGIFactory1> factory;
		CreateDXGIFactory1(IID_PPV_ARGS(&factory));
		ComPtr<IDXGIAdapter1> adapter;
		for (UINT i = 0; factory && factory->EnumAdapters1(i, &adapter) == S_OK; i++)
		{
			DXGI_ADAPTER_DESC1 desc;
			adapter->GetDesc1(&desc);
			if (!memcmp(&desc.AdapterLuid, &req.adapterLuid, sizeof(LUID)))
				break;
			adapter.Reset();
		}
		const D3D_FEATURE_LEVEL level = std::max(req.minFeatureLevel, D3D_FEATURE_LEVEL_11_0);
		HRESULT hr = adapter ? D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &level, 1, D3D11_SDK_VERSION, &s_device11, nullptr, &s_context) : DXGI_ERROR_NOT_FOUND;
		if (FAILED(hr))
			spd::log()->error("[VR] can't create a D3D11 device on the headset's graphics card: {:#x}", (uint32_t)hr);
		return SUCCEEDED(hr);
	}

	bool CreateSwapchains()
	{
		uint32_t n = 0;
		xrEnumerateSwapchainFormats(s_session, 0, &n, nullptr);
		std::vector<int64_t> formats(n);
		xrEnumerateSwapchainFormats(s_session, n, &n, formats.data());
		int64_t format = 0;
		for (int64_t f : { (int64_t)DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, (int64_t)DXGI_FORMAT_B8G8R8A8_UNORM })
			if (!format && std::find(formats.begin(), formats.end(), f) != formats.end())
				format = f;
		if (!format)
		{
			spd::log()->error("[VR] the headset runtime has no BGRA8 swapchains");
			return false;
		}
		for (auto& chain : s_swapchains)
		{
			XrSwapchainCreateInfo info{ XR_TYPE_SWAPCHAIN_CREATE_INFO };
			info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
			info.format = format;
			info.width = s_width;
			info.height = s_height;
			info.sampleCount = info.faceCount = info.arraySize = info.mipCount = 1;
			if (!Ok(xrCreateSwapchain(s_session, &info, &chain.handle), "xrCreateSwapchain"))
				return false;
			xrEnumerateSwapchainImages(chain.handle, 0, &n, nullptr);
			chain.images.assign(n, { XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
			xrEnumerateSwapchainImages(chain.handle, n, &n, (XrSwapchainImageBaseHeader*)chain.images.data());
		}
		spd::log()->info("[VR] headset images: {}x{}, format {}", s_width, s_height, format);
		return true;
	}

	bool OpenSharedTextures()
	{
		for (auto& slot : s_slots)
			for (int eye = 0; eye < 2; eye++)
			{
				DWORD size = sizeof(HANDLE);
				HANDLE handle = nullptr;
				HRESULT hr = slot.tex9[eye]->GetPrivateData(__uuidof(IDXGIResource), &handle, &size);
				if (SUCCEEDED(hr))
					hr = s_device11->OpenSharedResource(handle, IID_PPV_ARGS(&slot.tex11[eye]));
				if (FAILED(hr))
				{
					spd::log()->error("[VR] can't share the game's images with the headset: {:#x}", (uint32_t)hr);
					return false;
				}
			}
		return true;
	}

	bool CreateSession()
	{
		XrGraphicsBindingD3D11KHR binding{ XR_TYPE_GRAPHICS_BINDING_D3D11_KHR };
		binding.device = s_device11.Get();
		XrSessionCreateInfo info{ XR_TYPE_SESSION_CREATE_INFO, &binding };
		info.systemId = s_system;
		if (!Ok(xrCreateSession(s_instance, &info, &s_session), "xrCreateSession"))
			return false;
		if (s_hasActions)
			s_hasActions = AttachActions(s_session);
		XrReferenceSpaceCreateInfo space{ XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
		space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
		space.poseInReferenceSpace.orientation.w = 1;
		return Ok(xrCreateReferenceSpace(s_session, &space, &s_space), "xrCreateReferenceSpace") && CreateSwapchains();
	}

	bool Locate(XrTime time, View& view)
	{
		XrViewLocateInfo info{ XR_TYPE_VIEW_LOCATE_INFO };
		info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
		info.displayTime = time;
		info.space = s_space;
		XrViewState state{ XR_TYPE_VIEW_STATE };
		XrView v[2] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } };
		uint32_t n = 0;
		constexpr XrViewStateFlags valid = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
		if (XR_FAILED(xrLocateViews(s_session, &info, &state, 2, &n, v)) || (state.viewStateFlags & valid) != valid)
			return false;

		const XrVector3f &a = v[0].pose.position, &b = v[1].pose.position;
		view.head.orientation = v[0].pose.orientation;
		view.head.position = { (a.x + b.x) / 2, (a.y + b.y) / 2, (a.z + b.z) / 2 };
		const float half = std::sqrt((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y) + (b.z - a.z) * (b.z - a.z)) / 2;
		view.eyeX[0] = -half;
		view.eyeX[1] = half;

		static bool logged = false;
		if (!logged)
		{
			logged = true;
			const auto &p = v[0].pose.orientation, &q = v[1].pose.orientation;
			const float cant = 2 * std::acos(std::min(1.0f, std::abs(p.x * q.x + p.y * q.y + p.z * q.z + p.w * q.w))) * 57.29578f;
			spd::log()->info("[VR] eyes {:.1f} mm apart, angled {:.2f} degrees", half * 2000, cant);
			if (cant > 0.5f)
				spd::log()->warn("[VR] this headset has angled displays, which aren't supported yet");
		}
		view.fov[0] = v[0].fov;
		view.fov[1] = v[1].fov;
		return true;
	}

	// Copies the newest finished images into the swapchains, if there are new ones
	bool UpdateSwapchains(View& view, bool& isScreen, float& visibleHeight, float& aspect)
	{
		Slot* newest = nullptr;
		{
			std::lock_guard lock(s_slotMutex);
			for (auto& s : s_slots)
			{
				if (s.state != SlotState::Drawing || s.done->GetData(nullptr, 0, 0) != S_OK || (newest && (int32_t)(s.sequence - newest->sequence) < 0))
					continue;
				if (newest)
					newest->state = SlotState::Free;
				newest = &s;
			}
			if (!newest)
				return false;
			// Older ones that finished out of turn are no longer wanted
			for (auto& s : s_slots)
				if (s.state == SlotState::Drawing && (int32_t)(s.sequence - newest->sequence) < 0)
					s.state = SlotState::Free;
			newest->state = SlotState::Reading;
		}

		const Slot& slot = *newest;
		view = slot.view;
		isScreen = slot.isScreen;
		visibleHeight = slot.visibleHeight;
		aspect = slot.aspect;
		bool ok = true;
		for (int eye = 0; eye < (isScreen ? 1 : 2) && ok; eye++)
		{
			uint32_t index = 0;
			XrSwapchainImageWaitInfo wait{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
			wait.timeout = XR_INFINITE_DURATION;
			ok = Ok(xrAcquireSwapchainImage(s_swapchains[eye].handle, nullptr, &index), "acquire image") &&
				Ok(xrWaitSwapchainImage(s_swapchains[eye].handle, &wait), "wait for image");
			if (ok)
			{
				s_context->CopyResource(s_swapchains[eye].images[index].texture, slot.tex11[eye].Get());
				ok = Ok(xrReleaseSwapchainImage(s_swapchains[eye].handle, nullptr), "release image");
			}
		}
		s_context->Flush();

		std::lock_guard lock(s_slotMutex);
		newest->state = SlotState::Free;
		return ok;
	}

	void LogHands()
	{
		Hand hands[2];
		ReadHands(s_space, s_displayTime, hands);
		for (int i = 0; i < 2; i++)
		{
			const Hand& h = hands[i];
			const XrVector3f& p = h.grip.position;
			spd::log()->info("[VR]   {} controller: {}, at {:.2f} {:.2f} {:.2f}, trigger {:.2f}, grip {:.2f}, stick {:.2f} {:.2f}, buttons {:#x}", i ? "right" : "left",
				h.tracked ? "tracked" : "not tracked", p.x, p.y, p.z, h.trigger, h.squeeze, h.stick.x, h.stick.y, h.buttons);
		}
	}

	void SessionLoop()
	{
		bool begun = false, haveImage = false, isScreen = false, wasScreen = false;
		float visibleHeight = 1, aspect = 1;
		View view = {};
		XrPosef screenPose = {};
		uint32_t frames = 0, newImages = 0;
		auto lastLog = GetTickCount64();
		XrTime recentreTime = 0;

		for (;;)
		{
			XrEventDataBuffer event{ XR_TYPE_EVENT_DATA_BUFFER };
			while (xrPollEvent(s_instance, &event) == XR_SUCCESS)
			{
				if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING)
				{
					s_running = false;
					return;
				}
				if (event.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING)
				{
					const auto change = (const XrEventDataReferenceSpaceChangePending*)&event;
					if (change->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL)
						recentreTime = std::max<XrTime>(change->changeTime, 1);
				}
				if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
				{
					const auto state = ((XrEventDataSessionStateChanged*)&event)->state;
					spd::log()->info("[VR] session state {}", (int)state);
					if (state == XR_SESSION_STATE_READY)
					{
						XrSessionBeginInfo info{ XR_TYPE_SESSION_BEGIN_INFO };
						info.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
						begun = Ok(xrBeginSession(s_session, &info), "xrBeginSession");
					}
					else if (state == XR_SESSION_STATE_STOPPING)
					{
						s_running = begun = false;
						xrEndSession(s_session);
					}
					else if (state == XR_SESSION_STATE_EXITING || state == XR_SESSION_STATE_LOSS_PENDING)
					{
						s_running = false;
						return;
					}
				}
				event = { XR_TYPE_EVENT_DATA_BUFFER };
			}
			if (!begun)
			{
				Sleep(20);
				continue;
			}

			XrFrameState frame{ XR_TYPE_FRAME_STATE };
			if (!Ok(xrWaitFrame(s_session, nullptr, &frame), "xrWaitFrame") || !Ok(xrBeginFrame(s_session, nullptr), "xrBeginFrame"))
			{
				s_running = false;
				return;
			}
			s_displayTime = frame.predictedDisplayTime;
			if (s_hasActions)
				SyncActions();
			s_running = true;
			if (recentreTime && s_displayTime >= recentreTime)
			{
				recentreTime = 0;
				s_recentred = true;
				wasScreen = false; // bring the virtual screen along
			}

			const bool screenBefore = isScreen;
			if (UpdateSwapchains(view, isScreen, visibleHeight, aspect))
			{
				if (haveImage && isScreen != screenBefore)
					s_fade.Start();
				haveImage = true;
				newImages++;
			}

			// The virtual screen stays where the player was looking when it appeared
			View now;
			if (haveImage && isScreen && !wasScreen && Locate(frame.predictedDisplayTime, now))
			{
				const XrVector3f forward = Rotate(now.head.orientation, { 0, 0, -1 });
				const float yaw = std::atan2(-forward.x, -forward.z);
				screenPose.orientation = { 0, std::sin(yaw / 2), 0, std::cos(yaw / 2) };
				const XrVector3f offset = Rotate(screenPose.orientation, { 0, 0, -ScreenDistance });
				screenPose.position = { now.head.position.x + offset.x, now.head.position.y, now.head.position.z + offset.z };
				wasScreen = true;
			}
			if (!isScreen)
				wasScreen = false;

			XrCompositionLayerProjectionView eyes[2] = {};
			for (int eye = 0; eye < 2; eye++)
			{
				const XrVector3f offset = Rotate(view.head.orientation, { view.eyeX[eye], 0, 0 });
				const XrVector3f& p = view.head.position;
				eyes[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
				eyes[eye].pose = { view.head.orientation, { p.x + offset.x, p.y + offset.y, p.z + offset.z } };
				eyes[eye].fov = view.fov[eye];
				eyes[eye].subImage.swapchain = s_swapchains[eye].handle;
				eyes[eye].subImage.imageRect.extent = { (int32_t)s_width, (int32_t)s_height };
			}
			XrCompositionLayerProjection world{ XR_TYPE_COMPOSITION_LAYER_PROJECTION };
			world.space = s_space;
			world.viewCount = 2;
			world.views = eyes;

			XrCompositionLayerQuad screen{ XR_TYPE_COMPOSITION_LAYER_QUAD };
			const int32_t rows = std::clamp((int32_t)(s_height * visibleHeight), 1, (int32_t)s_height);
			screen.space = s_space;
			screen.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
			screen.subImage.swapchain = s_swapchains[0].handle;
			screen.subImage.imageRect = { { 0, ((int32_t)s_height - rows) / 2 }, { (int32_t)s_width, rows } };
			screen.pose = screenPose;
			screen.size = { ScreenWidth, ScreenWidth / aspect };

			XrCompositionLayerQuad fade{ XR_TYPE_COMPOSITION_LAYER_QUAD };
			const XrCompositionLayerBaseHeader* const layers[] = { isScreen ? (const XrCompositionLayerBaseHeader*)&screen :
				(const XrCompositionLayerBaseHeader*)&world, (const XrCompositionLayerBaseHeader*)&fade };
			const bool show = haveImage && frame.shouldRender && (!isScreen || wasScreen);
			XrFrameEndInfo end{ XR_TYPE_FRAME_END_INFO };
			end.displayTime = frame.predictedDisplayTime;
			end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
			end.layerCount = show ? s_fade.Update(fade) ? 2 : 1 : 0;
			end.layers = layers;
			if (!Ok(xrEndFrame(s_session, &end), "xrEndFrame"))
				haveImage = false; // don't repeat a rejected layer

			frames++;
			if (GetTickCount64() - lastLog >= 5000)
			{
				const double seconds = (GetTickCount64() - lastLog) / 1000.0;
				spd::log()->info("[VR] headset {:.1f} Hz, {:.1f} new images per second, {} dropped, {}", frames / seconds, newImages / seconds, s_dropped.exchange(0), !show ? "nothing shown" : isScreen ? "virtual screen" : "world");
				if (s_hasActions)
					LogHands();
				frames = newImages = 0;
				lastLog = GetTickCount64();
			}
		}
	}

	void SessionThread()
	{
		spd::log()->info("[VR] starting OpenXR");
		if (!LoadLibraryA("openxr_loader.dll"))
		{
			spd::log()->error("[VR] openxr_loader.dll is missing, it belongs next to dinput8.dll");
			return;
		}
		if (!CreateInstance())
			return;
		XrInstanceProperties runtime{ XR_TYPE_INSTANCE_PROPERTIES };
		xrGetInstanceProperties(s_instance, &runtime);
		spd::log()->info("[VR] OpenXR runtime: {}", runtime.runtimeName);

		XrSystemGetInfo get{ XR_TYPE_SYSTEM_GET_INFO };
		get.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
		XrResult r;
		while ((r = xrGetSystem(s_instance, &get, &s_system)) == XR_ERROR_FORM_FACTOR_UNAVAILABLE)
			Sleep(3000); // headset not connected yet
		if (!Ok(r, "xrGetSystem"))
			return;

		XrViewConfigurationView config[2] = { { XR_TYPE_VIEW_CONFIGURATION_VIEW }, { XR_TYPE_VIEW_CONFIGURATION_VIEW } };
		uint32_t n = 0;
		xrEnumerateViewConfigurationViews(s_instance, s_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, config);
		spd::log()->info("[VR] headset recommends {}x{} per eye", config[0].recommendedImageRectWidth, config[0].recommendedImageRectHeight);

		if (CreateDevice11() && OpenSharedTextures() && CreateSession())
		{
			if (!s_fade.Create())
				spd::log()->warn("[VR] cuts to the virtual screen won't fade");
			SessionLoop();
		}
		spd::log()->info("[VR] headset session ended");
	}

	bool CreateSlots(IDirect3DSurface9* image)
	{
		D3DSURFACE_DESC desc;
		image->GetDesc(&desc);
		if (s_haveSlots)
			return desc.Width == s_width && desc.Height == s_height;
		static bool failed = false;
		if (failed)
			return false;

		for (auto& slot : s_slots)
		{
			HRESULT hr = s_device9->CreateQuery(D3DQUERYTYPE_EVENT, &slot.done);
			for (int eye = 0; eye < 2 && SUCCEEDED(hr); eye++)
			{
				HANDLE handle = nullptr;
				hr = s_device9->CreateTexture(desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &slot.tex9[eye], &handle);
				if (SUCCEEDED(hr))
					hr = slot.tex9[eye]->SetPrivateData(__uuidof(IDXGIResource), &handle, sizeof(handle), 0);
				if (SUCCEEDED(hr))
					hr = slot.tex9[eye]->GetSurfaceLevel(0, &slot.surface9[eye]);
			}
			if (FAILED(hr))
			{
				spd::log()->error("[VR] can't create the headset images: {:#x}", (uint32_t)hr);
				failed = true;
				return false;
			}
		}
		s_width = desc.Width;
		s_height = desc.Height;
		s_haveSlots = true;
		return true;
	}

	bool Copy(int eye, IDirect3DSurface9* image)
	{
		if (!CreateSlots(image))
			return false;
		if (eye == 0)
		{
			std::lock_guard lock(s_slotMutex);
			if (s_writing)
				s_writing->state = SlotState::Free; // the previous frame was never completed
			s_writing = nullptr;
			for (auto& s : s_slots)
				if (s.state == SlotState::Free)
					s_writing = &s;
			if (s_writing)
				s_writing->state = SlotState::Writing;
			else
				s_dropped++; // the GPU is too far behind
		}
		return s_writing && SUCCEEDED(s_device9->StretchRect(image, nullptr, s_writing->surface9[eye].Get(), nullptr, D3DTEXF_NONE));
	}

	void Finish()
	{
		static uint32_t sequence = 0;
		s_writing->done->Issue(D3DISSUE_END);
		s_writing->done->GetData(nullptr, 0, D3DGETDATA_FLUSH);

		std::lock_guard lock(s_slotMutex);
		s_writing->sequence = ++sequence;
		s_writing->state = SlotState::Drawing;
		s_writing = nullptr;
	}
}

void re4t::vr::StartSession(IDirect3DDevice9* device, bool simulated)
{
	if (s_device9)
		return;
	s_device9 = device;
	s_simulated = simulated;
	if (simulated)
	{
		s_running = true;
		return;
	}
	ComPtr<IDirect3DSurface9> target;
	if (SUCCEEDED(device->GetRenderTarget(0, &target)) && CreateSlots(target.Get()))
		std::thread(SessionThread).detach();
}

bool re4t::vr::IsSessionRunning()
{
	return s_running;
}

bool re4t::vr::LocateView(View& view)
{
	if (!s_running)
		return false;
	if (!s_simulated)
		return Locate(s_displayTime + PredictAhead, view);

	// Steam Frame's field of view, head turning 30 degrees either way and slowly looking up and down
	const float yaw = 0.52f * std::sin(GetTickCount64() / 2000.0f);
	const float pitch = -0.4f + 0.6f * std::cos(GetTickCount64() / 3100.0f);
	view.head.orientation = XrQuaternionf{ 0, std::sin(yaw / 2), 0, std::cos(yaw / 2) } * XrQuaternionf{ std::sin(pitch / 2), 0, 0, std::cos(pitch / 2) };
	const float walk = GetTickCount64() / 2500.0f; // around a circle of 30 cm
	view.head.position = { 0.3f * std::cos(walk), 0, 0.3f * std::sin(walk) };
	view.eyeX[0] = -0.0324f;
	view.eyeX[1] = 0.0324f;
	view.fov[0] = { -1.030f, 0.881f, 0.860f, -1.051f };
	view.fov[1] = { -0.878f, 1.031f, 0.867f, -1.042f };
	return true;
}

void re4t::vr::LocateHands(Hand (&hands)[2])
{
	hands[0] = hands[1] = {};
	if (!s_running || !re4t::cfg->bVRMotionControllers)
		return;
	if (!s_simulated)
	{
		if (s_hasActions)
			ReadHands(s_space, s_displayTime + PredictAhead, hands);
		return;
	}
	// The right hand points around independently of the head
	const float yaw = 0.7f * std::sin(GetTickCount64() / 1300.0f), pitch = 0.5f * std::sin(GetTickCount64() / 1700.0f);
	hands[1].tracked = true;
	hands[1].aim.orientation = XrQuaternionf{ 0, std::sin(yaw / 2), 0, std::cos(yaw / 2) } * XrQuaternionf{ std::sin(pitch / 2), 0, 0, std::cos(pitch / 2) };
	hands[1].aim.position = { 0.2f, -0.3f, -0.4f };
	hands[1].grip = hands[1].aim;
	hands[0].stick.y = GetTickCount64() / 4000 % 2 ? 0.8f : 0.0f; // walks forward now and then
}

bool re4t::vr::TakeRecentred()
{
	return s_recentred.exchange(false);
}

void re4t::vr::SubmitEye(int eye, IDirect3DSurface9* image, const View& view)
{
	if (s_simulated || !Copy(eye, image) || eye == 0)
		return;
	s_writing->view = view;
	s_writing->isScreen = false;
	Finish();
}

void re4t::vr::SubmitScreen(IDirect3DSurface9* image, float visibleHeight, float aspect)
{
	if (s_simulated || !Copy(0, image))
		return;
	s_writing->isScreen = true;
	s_writing->visibleHeight = visibleHeight;
	s_writing->aspect = aspect;
	Finish();
}
