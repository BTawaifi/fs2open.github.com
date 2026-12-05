#pragma once

#include "device.h"

#include <memory>
#include <openxr/openxr.h>

struct XrGraphicsBindingD3D12KHR;

namespace graphics::directx12 {

// Data returned by the enabled XR_KHR_D3D12_enable extension. The adapter
// LUID identifies the runtime's adapter, not the system GPU preference.
class NativeOpenXRRequirements {
public:
	static constexpr const char* ExtensionName = "XR_KHR_D3D12_enable";

	// The instance must already have enabled ExtensionName. Call this
	// before selecting the graphics device or creating any XR session.
	static NativeOpenXRRequirements query(XrInstance instance, XrSystemId system, PFN_xrGetInstanceProcAddr getProcAddress);

	LUID adapterLuid() const noexcept { return _adapterLuid; }
	D3D_FEATURE_LEVEL minimumFeatureLevel() const noexcept { return _minimumFeatureLevel; }
	Microsoft::WRL::ComPtr<IDXGIAdapter1> findAdapter(IDXGIFactory4& factory) const;

private:
	NativeOpenXRRequirements(LUID adapterLuid, D3D_FEATURE_LEVEL minimumFeatureLevel) noexcept;
	LUID _adapterLuid;
	D3D_FEATURE_LEVEL _minimumFeatureLevel;
};

// Keeps both COM objects and the graphics chain node alive at stable addresses.
// The caller must retain it for the lifetime of anything using the binding.
// This does not create a session or make the graphics backend XR-capable.
class NativeOpenXRBinding {
public:
	NativeOpenXRBinding(const NativeOpenXRRequirements& requirements, const Device& device);
	~NativeOpenXRBinding();

	NativeOpenXRBinding(const NativeOpenXRBinding&) = delete;
	NativeOpenXRBinding& operator=(const NativeOpenXRBinding&) = delete;
	NativeOpenXRBinding(NativeOpenXRBinding&&) = delete;
	NativeOpenXRBinding& operator=(NativeOpenXRBinding&&) = delete;

	const XrGraphicsBindingD3D12KHR& chainNode() const noexcept;
	ID3D12Device& device() const noexcept;
	ID3D12CommandQueue& graphicsQueue() const noexcept;

private:
	struct Storage;
	std::unique_ptr<Storage> _storage;
};

} // namespace graphics::directx12
