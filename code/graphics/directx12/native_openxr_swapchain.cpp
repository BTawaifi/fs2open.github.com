#include "native_openxr_swapchain.h"

#ifndef XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_D3D12
#endif
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string>

namespace graphics::directx12 {
namespace {

using Microsoft::WRL::ComPtr;

void requireXr(XrResult result, const char* operation)
{
	if (result != XR_SUCCESS) {
		throw std::runtime_error(std::string(operation) + " failed with XrResult " + std::to_string(static_cast<int>(result)));
	}
}

constexpr bool completedLeaseCall(XrResult result) noexcept
{
	return result == XR_SUCCESS || result == XR_SESSION_LOSS_PENDING;
}

static_assert(completedLeaseCall(XR_SUCCESS) && completedLeaseCall(XR_SESSION_LOSS_PENDING));
static_assert(!completedLeaseCall(XR_TIMEOUT_EXPIRED) && !completedLeaseCall(XR_ERROR_SESSION_LOST));

// The runtime lists formats in preference order. Some render-target
// resources are typeless even though the advertised view format is typed.
bool matchesViewFormat(DXGI_FORMAT resource, DXGI_FORMAT view) noexcept
{
	if (resource == view) {
		return true;
	}
	switch (resource) {
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		return view == DXGI_FORMAT_R8G8B8A8_UNORM || view == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
		return view == DXGI_FORMAT_B8G8R8A8_UNORM || view == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:
		return view == DXGI_FORMAT_R16G16B16A16_FLOAT;
	case DXGI_FORMAT_R10G10B10A2_TYPELESS:
		return view == DXGI_FORMAT_R10G10B10A2_UNORM;
	default:
		return false;
	}
}

// A two-call enumeration may report a new required capacity before the
// second call. Retry that race, but don't spin or accept unbounded counts.
template<class T, class Enumerate>
std::vector<T> enumerateXr(Enumerate enumerate, const T& initial, const char* operation)
{
	for (int attempt = 0; attempt != 3; ++attempt) {
		uint32_t count = 0;
		requireXr(enumerate(0, &count, nullptr), operation);
		if (count == 0 || count > 4096) {
			throw std::runtime_error(std::string(operation) + " returned an invalid count");
		}
		std::vector<T> items(count, initial);
		const auto result = enumerate(count, &count, items.data());
		if (result == XR_ERROR_SIZE_INSUFFICIENT) {
			continue;
		}
		requireXr(result, operation);
		if (count == 0 || count > items.size()) {
			throw std::runtime_error(std::string(operation) + " returned an invalid count");
		}
		items.resize(count);
		return items;
	}
	throw std::runtime_error(std::string(operation) + " did not produce a stable list");
}

DXGI_FORMAT chooseFormat(const std::vector<int64_t>& offered, std::initializer_list<DXGI_FORMAT> rendererFormats,
	ID3D12Device& device)
{
	for (const auto xrFormat : offered) {
		const auto it = std::find_if(rendererFormats.begin(), rendererFormats.end(), [xrFormat](DXGI_FORMAT format) {
			return format != DXGI_FORMAT_UNKNOWN && static_cast<int64_t>(format) == xrFormat;
		});
		if (it == rendererFormats.end()) {
			continue;
		}
		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{*it, {}, {}};
		constexpr auto required = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_RENDER_TARGET;
		if (SUCCEEDED(device.CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
			(support.Support1 & required) == required) {
			return *it;
		}
	}
	throw std::runtime_error("No OpenXR color swapchain format matches the native renderer and device");
}

} // namespace

OpenXREyeSwapchainApi OpenXREyeSwapchainApi::linked() noexcept
{
	return {xrEnumerateSwapchainFormats, xrCreateSwapchain, xrDestroySwapchain, xrEnumerateSwapchainImages,
		xrAcquireSwapchainImage, xrWaitSwapchainImage, xrReleaseSwapchainImage};
}

NativeOpenXREyeSwapchain::NativeOpenXREyeSwapchain(XrSession session, const XrViewConfigurationView& view,
	const NativeOpenXRBinding& binding, std::initializer_list<DXGI_FORMAT> rendererFormats, OpenXREyeSwapchainApi api)
	: _api(api), _device(&binding.device()), _queue(&binding.graphicsQueue()),
	  _width(view.recommendedImageRectWidth), _height(view.recommendedImageRectHeight)
{
	if (session == XR_NULL_HANDLE || !api.enumerateFormats || !api.create || !api.destroy || !api.enumerateImages ||
		!api.acquire || !api.wait || !api.release || rendererFormats.size() == 0) {
		throw std::invalid_argument("OpenXR eye swapchain needs a session, full procedure table, and renderer formats");
	}
	if (view.type != XR_TYPE_VIEW_CONFIGURATION_VIEW || _width == 0 || _height == 0 ||
		_width > view.maxImageRectWidth || _height > view.maxImageRectHeight || view.maxSwapchainSampleCount == 0 ||
		_width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || _height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
		throw std::invalid_argument("Invalid OpenXR eye view configuration for a native color swapchain");
	}
	const auto formats = enumerateXr<int64_t>([&](uint32_t capacity, uint32_t* count, int64_t* data) {
		return api.enumerateFormats(session, capacity, count, data);
	}, 0, "Enumerate OpenXR eye swapchain formats");
	_format = chooseFormat(formats, rendererFormats, binding.device());

	const XrSwapchainCreateInfo create{XR_TYPE_SWAPCHAIN_CREATE_INFO, nullptr, 0,
		XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT,
		static_cast<int64_t>(_format), 1, _width, _height, 1, 1, 1};
	try {
		requireXr(api.create(session, &create, &_swapchain), "Create OpenXR eye swapchain");
		if (_swapchain == XR_NULL_HANDLE) {
			throw std::runtime_error("OpenXR did not assign its created eye swapchain");
		}
		const XrSwapchainImageD3D12KHR initial{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR, nullptr, nullptr};
		const auto images = enumerateXr<XrSwapchainImageD3D12KHR>([&](uint32_t capacity, uint32_t* count,
			XrSwapchainImageD3D12KHR* data) {
			return api.enumerateImages(_swapchain, capacity, count, reinterpret_cast<XrSwapchainImageBaseHeader*>(data));
		}, initial, "Enumerate native OpenXR eye images");
		_images.reserve(images.size());
		const D3D12_DESCRIPTOR_HEAP_DESC descriptors{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
			static_cast<UINT>(images.size()), D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
		check(_device->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(_rtvs.GetAddressOf())), "Create OpenXR eye RTV heap");
		auto rtv = _rtvs->GetCPUDescriptorHandleForHeapStart();
		const auto stride = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
		D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
		rtvDesc.Format = _format;
		rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;

		ComPtr<IUnknown> expectedDevice;
		check(_device.As(&expectedDevice), "Get the XR session binding's D3D12 device identity");
		for (const auto& image : images) {
			if (image.type != XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR || !image.texture) {
				throw std::runtime_error("OpenXR supplied an invalid D3D12 eye image");
			}
			ComPtr<IUnknown> resourceDevice;
			check(image.texture->GetDevice(IID_PPV_ARGS(resourceDevice.GetAddressOf())), "Get the OpenXR image's D3D12 device");
			const auto desc = image.texture->GetDesc();
			if (resourceDevice.Get() != expectedDevice.Get() || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
				desc.Width != _width || desc.Height != _height || desc.DepthOrArraySize != 1 || desc.MipLevels != 1 ||
				desc.SampleDesc.Count != 1 || !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
				!matchesViewFormat(desc.Format, _format)) {
				throw std::runtime_error("OpenXR eye image does not match the negotiated D3D12 color swapchain");
			}
			_images.emplace_back(image.texture); // Keep our own COM reference, not the runtime's reference.
			_device->CreateRenderTargetView(image.texture, &rtvDesc, rtv);
			rtv.ptr += stride;
		}
	} catch (...) {
		close(); // The constructor recorded no work on these images.
		throw;
	}
}

NativeOpenXREyeSwapchain::~NativeOpenXREyeSwapchain()
{
	close();
}

XrSwapchainSubImage NativeOpenXREyeSwapchain::fullImage() const noexcept
{
	return {_swapchain, {{0, 0}, {static_cast<int32_t>(_width), static_cast<int32_t>(_height)}}, 0};
}

XrResult NativeOpenXREyeSwapchain::acquire() noexcept
{
	if (_swapchain == XR_NULL_HANDLE || _lease != Lease::Idle) {
		return XR_ERROR_CALL_ORDER_INVALID;
	}
	const XrSwapchainImageAcquireInfo info{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO, nullptr};
	_index = std::numeric_limits<uint32_t>::max();
	const auto result = _api.acquire(_swapchain, &info, &_index);
	if (completedLeaseCall(result)) {
		_lease = Lease::Acquired;
		if (_index >= _images.size()) {
			return XR_ERROR_RUNTIME_FAILURE;
		}
	}
	return result;
}

XrResult NativeOpenXREyeSwapchain::wait(XrDuration timeout) noexcept
{
	if (_swapchain == XR_NULL_HANDLE || _lease != Lease::Acquired) {
		return XR_ERROR_CALL_ORDER_INVALID;
	}
	if (timeout < 0 || timeout == XR_INFINITE_DURATION) {
		return XR_ERROR_VALIDATION_FAILURE;
	}
	const XrSwapchainImageWaitInfo info{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, timeout};
	const auto result = _api.wait(_swapchain, &info);
	if (completedLeaseCall(result)) {
		_lease = Lease::Ready;
	}
	return result;
}

std::optional<NativeOpenXREyeSwapchain::RenderTarget> NativeOpenXREyeSwapchain::readyTarget() const noexcept
{
	if (_lease != Lease::Ready || _index >= _images.size()) {
		return std::nullopt;
	}
	auto rtv = _rtvs->GetCPUDescriptorHandleForHeapStart();
	rtv.ptr += static_cast<SIZE_T>(_index) * _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	return RenderTarget{_images[_index].Get(), rtv, _width, _height, _index};
}

XrResult NativeOpenXREyeSwapchain::release() noexcept
{
	if (_swapchain == XR_NULL_HANDLE || _lease != Lease::Ready) {
		return XR_ERROR_CALL_ORDER_INVALID;
	}
	const XrSwapchainImageReleaseInfo info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO, nullptr};
	const auto result = _api.release(_swapchain, &info);
	if (completedLeaseCall(result)) {
		_lease = Lease::Idle;
	}
	return result;
}

XrResult NativeOpenXREyeSwapchain::close() noexcept
{
	if (_swapchain == XR_NULL_HANDLE) {
		return XR_SUCCESS;
	}
	if (_lease == Lease::Acquired) {
		wait(0);
	}
	if (_lease == Lease::Ready) {
		release();
	}
	const auto result = _api.destroy(_swapchain);
	if (result == XR_SUCCESS || result == XR_ERROR_HANDLE_INVALID) {
		_swapchain = XR_NULL_HANDLE;
		_lease = Lease::Idle;
		_rtvs.Reset();
		_images.clear();
	}
	return result;
}

} // namespace graphics::directx12
