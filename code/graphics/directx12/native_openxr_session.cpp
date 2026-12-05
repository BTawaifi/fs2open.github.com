#include "native_openxr_session.h"

#ifndef XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_D3D12
#endif
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <stdexcept>
#include <string>

namespace graphics::directx12 {
namespace {

constexpr auto Stereo = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
constexpr auto RequiredTracking = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;

void requireXr(XrResult result, const char* operation)
{
	if (result != XR_SUCCESS) {
		throw std::runtime_error(std::string(operation) + " failed with XrResult " + std::to_string(static_cast<int>(result)));
	}
}

// Prefer errors and session loss to a previously reported timeout/discard.
XrResult combine(XrResult previous, XrResult next) noexcept
{
	if (previous == XR_ERROR_SESSION_LOST || previous == XR_ERROR_INSTANCE_LOST) {
		return previous;
	}
	if (XR_FAILED(next) || (next == XR_SESSION_LOSS_PENDING && XR_SUCCEEDED(previous)) || previous == XR_SUCCESS) {
		return next;
	}
	return previous;
}

} // namespace

OpenXRSessionApi OpenXRSessionApi::linked() noexcept
{
	return {xrCreateSession, xrDestroySession, xrBeginSession, xrEndSession, xrCreateReferenceSpace,
		xrDestroySpace, xrEnumerateViewConfigurationViews, xrEnumerateEnvironmentBlendModes, xrWaitFrame, xrBeginFrame, xrLocateViews, xrEndFrame};
}

NativeOpenXRSession::NativeOpenXRSession(XrInstance instance, XrSystemId system, const NativeOpenXRBinding& binding,
	OpenXRStereoRenderer& renderer, std::initializer_list<DXGI_FORMAT> formats, OpenXRSessionApi api,
	OpenXREyeSwapchainApi eyeApi)
	: _api(api), _binding(binding), _renderer(renderer)
{
	if (instance == XR_NULL_HANDLE || system == XR_NULL_SYSTEM_ID || !_api.createSession || !_api.destroySession
		|| !_api.beginSession || !_api.endSession || !_api.createSpace || !_api.destroySpace || !_api.enumerateViews
		|| !_api.enumerateBlendModes
		|| !_api.waitFrame || !_api.beginFrame || !_api.locateViews || !_api.endFrame) {
		throw std::invalid_argument("OpenXR stereo session requires a valid instance, system and dispatch");
	}

	try {
		std::array<XrViewConfigurationView, 2> views{};
		for (auto& view : views) {
			view.type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
		}
		uint32_t count = 0;
		requireXr(_api.enumerateViews(instance, system, Stereo, static_cast<uint32_t>(views.size()), &count,
			views.data()), "xrEnumerateViewConfigurationViews");
		if (count != views.size()) {
			throw std::runtime_error("OpenXR primary stereo did not return two views");
		}

		// This desktop renderer has no passthrough/alpha contract. Confirm
		// opaque composition before creating the session.
		requireXr(_api.enumerateBlendModes(instance, system, Stereo, 0, &count, nullptr),
			"xrEnumerateEnvironmentBlendModes(count)");
		if (count == 0 || count > 64) {
			throw std::runtime_error("OpenXR reported an invalid blend-mode count");
		}
		std::vector<XrEnvironmentBlendMode> modes(count);
		requireXr(_api.enumerateBlendModes(instance, system, Stereo, static_cast<uint32_t>(modes.size()), &count,
			modes.data()), "xrEnumerateEnvironmentBlendModes");
		if (count > modes.size() || std::find(modes.begin(), modes.begin() + count, XR_ENVIRONMENT_BLEND_MODE_OPAQUE)
			== modes.begin() + count) {
			throw std::runtime_error("OpenXR stereo requires opaque composition");
		}

		XrSessionCreateInfo create{};
		create.type = XR_TYPE_SESSION_CREATE_INFO;
		create.next = &binding.chainNode();
		create.systemId = system;
		requireXr(_api.createSession(instance, &create, &_session), "xrCreateSession");

		XrReferenceSpaceCreateInfo local{};
		local.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO;
		local.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
		local.poseInReferenceSpace.orientation.w = 1.0f;
		requireXr(_api.createSpace(_session, &local, &_space), "xrCreateReferenceSpace(LOCAL)");
		for (size_t i = 0; i < _eyes.size(); ++i) {
			_eyes[i] = std::make_unique<NativeOpenXREyeSwapchain>(_session, views[i], binding, formats, eyeApi);
		}
	} catch (...) {
		cleanup();
		throw;
	}
}

NativeOpenXRSession::~NativeOpenXRSession()
{
	cleanup();
}

void NativeOpenXRSession::cleanup() noexcept
{
	if (_eyes[0] || _eyes[1]) {
		_renderer.retireEyeWork();
	}
	for (auto& eye : _eyes) {
		eye.reset();
	}
	if (_space != XR_NULL_HANDLE) {
		_api.destroySpace(_space);
		_space = XR_NULL_HANDLE;
	}
	if (_session != XR_NULL_HANDLE) {
		// Destruction may be needed without a STOPPING event (e.g. runtime loss).
		// xrEndSession is legal only after STOPPING, not in general teardown.
		_api.destroySession(_session);
		_session = XR_NULL_HANDLE;
	}
	_running = false;
}

XrResult NativeOpenXRSession::handleState(const XrEventDataSessionStateChanged& event) noexcept
{
	if (event.session != _session || _terminal) {
		return XR_SUCCESS;
	}
	XrResult result = XR_SUCCESS;
	switch (event.state) {
	case XR_SESSION_STATE_READY:
		if (!_running) {
			XrSessionBeginInfo begin{};
			begin.type = XR_TYPE_SESSION_BEGIN_INFO;
			begin.primaryViewConfigurationType = Stereo;
			result = _api.beginSession(_session, &begin);
			_running = result == XR_SUCCESS;
		}
		break;
	case XR_SESSION_STATE_STOPPING:
		if (_running) {
			result = _api.endSession(_session);
			_running = false;
		}
		break;
	case XR_SESSION_STATE_EXITING:
	case XR_SESSION_STATE_LOSS_PENDING:
		_running = false;
		_terminal = true;
		break;
	default:
		break;
	}
	if (XR_FAILED(result) || result == XR_SESSION_LOSS_PENDING) {
		_terminal = true;
		_running = false;
	}
	return result;
}

NativeOpenXRSession::FrameResult NativeOpenXRSession::frame(XrDuration imageWaitBudget) noexcept
{
	if (!running()) {
		return {XR_ERROR_SESSION_NOT_RUNNING, false};
	}
	if (imageWaitBudget < 0 || imageWaitBudget == XR_INFINITE_DURATION) {
		return {XR_ERROR_VALIDATION_FAILURE, false};
	}
	XrFrameWaitInfo wait{};
	wait.type = XR_TYPE_FRAME_WAIT_INFO;
	XrFrameState state{};
	state.type = XR_TYPE_FRAME_STATE;
	const auto waited = _api.waitFrame(_session, &wait, &state);
	if (XR_FAILED(waited)) {
		_terminal = true;
		return {waited, false};
	}

	XrFrameBeginInfo begin{};
	begin.type = XR_TYPE_FRAME_BEGIN_INFO;
	const auto begun = _api.beginFrame(_session, &begin);
	if (XR_FAILED(begun)) {
		_terminal = true;
		return {combine(waited, begun), false};
	}
	auto status = combine(waited, begun);
	std::array<XrCompositionLayerProjectionView, 2> projections{};
	XrCompositionLayerProjection layer{};
	layer.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
	layer.space = _space;
	layer.viewCount = static_cast<uint32_t>(projections.size());
	layer.views = projections.data();
	bool rendered = false;

	if (status == XR_SUCCESS && state.shouldRender) {
		XrViewLocateInfo locate{};
		locate.type = XR_TYPE_VIEW_LOCATE_INFO;
		locate.viewConfigurationType = Stereo;
		locate.displayTime = state.predictedDisplayTime;
		locate.space = _space;
		XrViewState viewState{};
		viewState.type = XR_TYPE_VIEW_STATE;
		std::array<XrView, 2> views{};
		for (auto& view : views) {
			view.type = XR_TYPE_VIEW;
		}
		uint32_t count = 0;
		status = _api.locateViews(_session, &locate, &viewState, static_cast<uint32_t>(views.size()), &count,
			views.data());
		if (status == XR_SUCCESS && count == views.size()
			&& (viewState.viewStateFlags & RequiredTracking) == RequiredTracking) {
			std::array<OpenXRStereoEye, 2> ready{};
			for (size_t i = 0; i < _eyes.size(); ++i) {
				auto& eye = *_eyes[i];
				if (!_pendingWait[i]) {
					status = eye.acquire();
					_pendingWait[i] = status == XR_SUCCESS || status == XR_SESSION_LOSS_PENDING;
					if (status != XR_SUCCESS) {
						break;
					}
				}
				status = eye.wait(imageWaitBudget / 2);
				if (status == XR_SUCCESS || status == XR_SESSION_LOSS_PENDING) {
					_pendingWait[i] = false;
				}
				if (status != XR_SUCCESS) {
					break;
				}
				const auto target = eye.readyTarget();
				if (!target) {
					status = XR_ERROR_RUNTIME_FAILURE;
					break;
				}
				ready[i] = {views[i], *target, eye.renderTargetFormat()};
				projections[i].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
				projections[i].pose = views[i].pose;
				projections[i].fov = views[i].fov;
				projections[i].subImage = eye.fullImage();
			}
			if (status == XR_SUCCESS) {
				rendered = _renderer.submitEyes(ready, state.predictedDisplayTime, _binding.graphicsQueue());
				if (!rendered && _renderer.graphicsFailed()) {
					// Still release waited images and close the begun frame.
					status = XR_ERROR_RUNTIME_FAILURE;
				}
			}
		}
	}

	// Zero layers on timeout, discarded frames, lost tracking, a declined
	// draw, or session loss. Release only successfully waited images. Keep an
	// acquired timed-out image tied to that eye for a future wait, not acquire.
	for (const auto& eye : _eyes) {
		if (eye->readyTarget()) {
			status = combine(status, eye->release());
		}
	}
	const auto* projectionLayer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&layer);
	XrFrameEndInfo end{};
	end.type = XR_TYPE_FRAME_END_INFO;
	end.displayTime = state.predictedDisplayTime;
	end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
	const bool submitLayer = rendered && status == XR_SUCCESS;
	end.layerCount = submitLayer ? 1 : 0;
	end.layers = submitLayer ? &projectionLayer : nullptr;
	const auto ended = _api.endFrame(_session, &end);
	status = combine(status, ended);
	if (XR_FAILED(status) || status == XR_SESSION_LOSS_PENDING) {
		_terminal = true;
	}
	return {status, submitLayer && ended == XR_SUCCESS};
}

} // namespace graphics::directx12
