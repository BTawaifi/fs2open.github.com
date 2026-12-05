#pragma once

#include "native_openxr_binding.h"

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <vector>

namespace graphics::directx12 {

struct OpenXREyeSwapchainApi {
	PFN_xrEnumerateSwapchainFormats enumerateFormats = nullptr;
	PFN_xrCreateSwapchain create = nullptr;
	PFN_xrDestroySwapchain destroy = nullptr;
	PFN_xrEnumerateSwapchainImages enumerateImages = nullptr;
	PFN_xrAcquireSwapchainImage acquire = nullptr;
	PFN_xrWaitSwapchainImage wait = nullptr;
	PFN_xrReleaseSwapchainImage release = nullptr;

	static OpenXREyeSwapchainApi linked() noexcept;
};

// One color swapchain for one view. The caller owns the XR session and must
// destroy this helper before destroying that session. Use on the render thread.
class NativeOpenXREyeSwapchain {
public:
	NativeOpenXREyeSwapchain(XrSession session, const XrViewConfigurationView& view, const NativeOpenXRBinding& binding,
		std::initializer_list<DXGI_FORMAT> rendererFormats, OpenXREyeSwapchainApi api = OpenXREyeSwapchainApi::linked());
	~NativeOpenXREyeSwapchain();

	NativeOpenXREyeSwapchain(const NativeOpenXREyeSwapchain&) = delete;
	NativeOpenXREyeSwapchain& operator=(const NativeOpenXREyeSwapchain&) = delete;
	NativeOpenXREyeSwapchain(NativeOpenXREyeSwapchain&&) = delete;
	NativeOpenXREyeSwapchain& operator=(NativeOpenXREyeSwapchain&&) = delete;

	struct RenderTarget {
		ID3D12Resource* image;
		D3D12_CPU_DESCRIPTOR_HANDLE rtv;
		std::uint32_t width, height, imageIndex;
	};
	DXGI_FORMAT renderTargetFormat() const noexcept { return _format; }
	XrSwapchainSubImage fullImage() const noexcept;

	// Exactly one outstanding acquisition. A timeout leaves the same image
	// acquired; repeat wait (not acquire). Preserve session-loss status so
	// the caller can wind down the session while still accounting for a lease.
	XrResult acquire() noexcept;
	XrResult wait(XrDuration timeout) noexcept;
	// Usable only after a successful wait, and invalid after release/close.
	// Restore the runtime color state if changed and submit the final eye
	// work on the session's queue before calling release().
	static constexpr auto RuntimeColorState = D3D12_RESOURCE_STATE_RENDER_TARGET;
	std::optional<RenderTarget> readyTarget() const noexcept;
	ID3D12CommandQueue& graphicsQueue() const noexcept { return *_queue.Get(); }
	XrResult release() noexcept;

	// Caller must fence and retire submitted eye work (and discard any
	// unsubmitted lists) before close or destruction. No infinite XR wait:
	// an unwaited lease is polled once and is never released after a timeout.
	XrResult close() noexcept;

private:
	enum class Lease { Idle, Acquired, Ready };
	OpenXREyeSwapchainApi _api;
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> _queue;
	XrSwapchain _swapchain = XR_NULL_HANDLE;
	DXGI_FORMAT _format = DXGI_FORMAT_UNKNOWN;
	std::uint32_t _width = 0, _height = 0;
	std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> _images;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _rtvs;
	Lease _lease = Lease::Idle;
	std::uint32_t _index = 0;
};

} // namespace graphics::directx12
