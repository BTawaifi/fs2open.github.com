#pragma once

#include "native_openxr_swapchain.h"

#include <array>

namespace graphics::directx12 {

struct OpenXRSessionApi {
	PFN_xrCreateSession createSession;
	PFN_xrDestroySession destroySession;
	PFN_xrBeginSession beginSession;
	PFN_xrEndSession endSession;
	PFN_xrCreateReferenceSpace createSpace;
	PFN_xrDestroySpace destroySpace;
	PFN_xrEnumerateViewConfigurationViews enumerateViews;
	PFN_xrEnumerateEnvironmentBlendModes enumerateBlendModes;
	PFN_xrWaitFrame waitFrame;
	PFN_xrBeginFrame beginFrame;
	PFN_xrLocateViews locateViews;
	PFN_xrEndFrame endFrame;

	static OpenXRSessionApi linked() noexcept;
};

struct OpenXRStereoEye {
	XrView view;
	NativeOpenXREyeSwapchain::RenderTarget target;
	DXGI_FORMAT format;
};

class OpenXRStereoRenderer {
public:
	virtual ~OpenXRStereoRenderer() = default;

	// Use the per-eye pose and FOV in local XR space, with an independent
	// viewport, projection and depth target per eye. Submit on the bound
	// queue before returning. Both images must be back in RuntimeColorState.
	// If returning false, discard any unsubmitted recording and ensure any
	// submitted work still leaves images in RuntimeColorState.
	virtual bool submitEyes(const std::array<OpenXRStereoEye, 2>& eyes, XrTime displayTime,
		ID3D12CommandQueue& queue) noexcept = 0;

	// A false submission can be ordinary backpressure or a declined draw.
	// Report a latched graphics failure separately so the session does not
	// stay running while the renderer permanently drops frames.
	virtual bool graphicsFailed() const noexcept { return false; }

	// Identifies the draw object serving this renderer, not the D3D device.
	virtual const void* drawOwnerToken() const noexcept { return nullptr; }

	// Fence/retire all submitted work referencing either eye before teardown,
	// or confirm the device was removed and cannot execute further work.
	virtual void retireEyeWork() noexcept = 0;
};

// Owns one stereo session, LOCAL space, and two color swapchains. Instance,
// binding, renderer and their queue must outlive it. Route session events
// here from the instance event poll; never independently drive this session
// through another backend. Execute all calls on a single render thread.
class NativeOpenXRSession {
public:
	NativeOpenXRSession(XrInstance instance, XrSystemId system, const NativeOpenXRBinding& binding,
		OpenXRStereoRenderer& renderer, std::initializer_list<DXGI_FORMAT> formats,
		OpenXRSessionApi api = OpenXRSessionApi::linked(), OpenXREyeSwapchainApi eyeApi = OpenXREyeSwapchainApi::linked());
	~NativeOpenXRSession();

	NativeOpenXRSession(const NativeOpenXRSession&) = delete;
	NativeOpenXRSession& operator=(const NativeOpenXRSession&) = delete;

	XrSession session() const noexcept { return _session; }
	bool running() const noexcept { return _running && !_terminal; }
	bool terminal() const noexcept { return _terminal; }
	bool usesDrawOwner(const void* owner) const noexcept { return owner && _renderer.drawOwnerToken() == owner; }

	// Handles READY/STOPPING for this session, ignores foreign session events,
	// and stops rendering after EXITING or LOSS_PENDING.
	XrResult handleState(const XrEventDataSessionStateChanged& event) noexcept;

	struct FrameResult {
		XrResult status;
		bool submittedLayer;
	};

	// waitFrame paces the CPU according to the runtime. Each eye gets at
	// most half the caller's (finite) image-wait budget. Invalid views,
	// no-render frames and image timeout end with zero projection layers.
	FrameResult frame(XrDuration imageWaitBudget) noexcept;

private:
	void cleanup() noexcept;

	OpenXRSessionApi _api;
	const NativeOpenXRBinding& _binding;
	OpenXRStereoRenderer& _renderer;
	XrSession _session = XR_NULL_HANDLE;
	XrSpace _space = XR_NULL_HANDLE;
	std::array<std::unique_ptr<NativeOpenXREyeSwapchain>, 2> _eyes;
	std::array<bool, 2> _pendingWait{};
	bool _running = false;
	bool _terminal = false;
};

} // namespace graphics::directx12
