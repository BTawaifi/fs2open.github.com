#include "native_openxr_binding.h"

#ifndef XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_D3D12
#endif
#include <openxr/openxr_platform.h>

#include <stdexcept>
#include <string>
#include <string_view>

namespace graphics::directx12 {
namespace {

using Microsoft::WRL::ComPtr;

static_assert(std::string_view(NativeOpenXRRequirements::ExtensionName) == XR_KHR_D3D12_ENABLE_EXTENSION_NAME);

constexpr bool sameAdapterLuid(LUID left, LUID right) noexcept
{
	return left.HighPart == right.HighPart && left.LowPart == right.LowPart;
}

static_assert(sameAdapterLuid(LUID{17, -1}, LUID{17, -1}));
static_assert(!sameAdapterLuid(LUID{17, -1}, LUID{17, 0}));
static_assert(!sameAdapterLuid(LUID{17, -1}, LUID{18, -1}));

void checkXr(XrResult result, const char* operation)
{
	if (result != XR_SUCCESS) {
		throw std::runtime_error(std::string(operation) + " failed with XrResult " + std::to_string(static_cast<int>(result)));
	}
}

void validateDevice(const NativeOpenXRRequirements& requirements, ID3D12Device* gpu, ID3D12CommandQueue* queue)
{
	if (!gpu || !queue) {
		throw std::invalid_argument("OpenXR D3D12 binding needs a device and a graphics queue");
	}
	if (!sameAdapterLuid(gpu->GetAdapterLuid(), requirements.adapterLuid())) {
		throw std::invalid_argument("D3D12 device is not on the OpenXR runtime's required adapter");
	}
	if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
		throw std::invalid_argument("OpenXR D3D12 binding needs a direct command queue");
	}

	// Compare COM identities, not arbitrary interface pointer addresses.
	ComPtr<IUnknown> deviceIdentity;
	check(gpu->QueryInterface(IID_PPV_ARGS(deviceIdentity.GetAddressOf())), "Get OpenXR D3D12 device identity");
	ComPtr<IUnknown> queueDeviceIdentity;
	check(queue->GetDevice(IID_PPV_ARGS(queueDeviceIdentity.GetAddressOf())), "Get OpenXR graphics queue device");
	if (deviceIdentity.Get() != queueDeviceIdentity.Get()) {
		throw std::invalid_argument("OpenXR D3D12 queue belongs to a different device");
	}

	const auto requestedLevel = requirements.minimumFeatureLevel();
	D3D12_FEATURE_DATA_FEATURE_LEVELS levels{1, &requestedLevel, {}};
	const auto result = gpu->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels));
	if (FAILED(result) || levels.MaxSupportedFeatureLevel < requestedLevel) {
		throw std::runtime_error("D3D12 device does not support the OpenXR runtime's minimum feature level");
	}
}

} // namespace

NativeOpenXRRequirements::NativeOpenXRRequirements(LUID adapter, D3D_FEATURE_LEVEL featureLevel) noexcept
	: _adapterLuid(adapter), _minimumFeatureLevel(featureLevel)
{
}

NativeOpenXRRequirements NativeOpenXRRequirements::query(XrInstance instance, XrSystemId system,
	PFN_xrGetInstanceProcAddr getProcAddress)
{
	if (instance == XR_NULL_HANDLE || system == XR_NULL_SYSTEM_ID || !getProcAddress) {
		throw std::invalid_argument("OpenXR D3D12 requirements need a runtime instance, system, and procedure resolver");
	}
	PFN_xrVoidFunction proc = nullptr;
	checkXr(getProcAddress(instance, "xrGetD3D12GraphicsRequirementsKHR", &proc), "Load OpenXR D3D12 requirements");
	if (!proc) {
		throw std::runtime_error("The OpenXR runtime did not supply xrGetD3D12GraphicsRequirementsKHR");
	}
	const auto getRequirements = reinterpret_cast<PFN_xrGetD3D12GraphicsRequirementsKHR>(proc);
	XrGraphicsRequirementsD3D12KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR, nullptr, {}, {}};
	checkXr(getRequirements(instance, system, &requirements), "Query OpenXR D3D12 requirements");
	if (requirements.minFeatureLevel < D3D_FEATURE_LEVEL_11_0) {
		throw std::runtime_error("The OpenXR runtime reported an invalid D3D12 minimum feature level");
	}
	return NativeOpenXRRequirements(requirements.adapterLuid, requirements.minFeatureLevel);
}

Microsoft::WRL::ComPtr<IDXGIAdapter1> NativeOpenXRRequirements::findAdapter(IDXGIFactory4& factory) const
{
	ComPtr<IDXGIAdapter1> adapter;
	check(factory.EnumAdapterByLuid(_adapterLuid, IID_PPV_ARGS(adapter.GetAddressOf())), "Find the OpenXR runtime's D3D12 adapter");
	DXGI_ADAPTER_DESC1 desc{};
	check(adapter->GetDesc1(&desc), "Inspect the OpenXR runtime's D3D12 adapter");
	if (!sameAdapterLuid(desc.AdapterLuid, _adapterLuid)) {
		throw std::runtime_error("DXGI did not return the OpenXR runtime's exact D3D12 adapter");
	}
	return adapter;
}

struct NativeOpenXRBinding::Storage {
	explicit Storage(const Device& device)
		: gpu(device.gpu), queue(device.graphicsQueue),
		  node{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR, nullptr, gpu.Get(), queue.Get()}
	{
	}

	ComPtr<ID3D12Device> gpu;
	ComPtr<ID3D12CommandQueue> queue;
	XrGraphicsBindingD3D12KHR node;
};

NativeOpenXRBinding::NativeOpenXRBinding(const NativeOpenXRRequirements& requirements, const Device& device)
{
	validateDevice(requirements, device.gpu.Get(), device.graphicsQueue.Get());
	_storage = std::make_unique<Storage>(device);
}

NativeOpenXRBinding::~NativeOpenXRBinding() = default;

const XrGraphicsBindingD3D12KHR& NativeOpenXRBinding::chainNode() const noexcept
{
	return _storage->node;
}

ID3D12Device& NativeOpenXRBinding::device() const noexcept
{
	return *_storage->gpu.Get();
}

ID3D12CommandQueue& NativeOpenXRBinding::graphicsQueue() const noexcept
{
	return *_storage->queue.Get();
}

} // namespace graphics::directx12
