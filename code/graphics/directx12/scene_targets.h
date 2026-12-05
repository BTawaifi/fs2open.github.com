#pragma once

#include "device.h"

#include <optional>

namespace graphics::directx12 {

// Native scene attachments in the engine's G-buffer order. An instance may
// be reused across submissions on one ordered graphics queue. It must outlive
// all submissions that reference it; resize/replacement requires a drain.
class SceneTargets {
public:
	enum class Color : UINT { Scene, Position, Normal, Specular, Emissive, Composite, Count };
	static constexpr UINT ColorCount = static_cast<UINT>(Color::Count);
	static constexpr DXGI_FORMAT DepthFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;

	SceneTargets(ID3D12Device* device, UINT width, UINT height);
	SceneTargets(const SceneTargets&) = delete;
	SceneTargets& operator=(const SceneTargets&) = delete;

	// Start with attachments writable, establish stock clears if requested.
	void beginGeometry(ID3D12GraphicsCommandList* list, bool clear);
	// End with balanced transitions; sampled depth/color are now available.
	void endGeometry(ID3D12GraphicsCommandList* list);
	// Only if the calling command list was discarded and never submitted.
	void abandonGeometry() noexcept { _active = nullptr; _effectReady = false; }

	struct WritableViews {
		D3D12_CPU_DESCRIPTOR_HANDLE color, depth;
		UINT width, height;
	};
	// Only valid during the active scene pass. Use colorView/depthView
	// after endGeometry for read-only shader descriptors.
	WritableViews sceneGeometryViews(ID3D12GraphicsCommandList* list) const;
	struct SampledColor {
		ID3D12Resource* image;
		D3D12_SHADER_RESOURCE_VIEW_DESC view;
	};
	// Capture the current HDR scene mid-pass, without clearing or changing
	// other attachments. Until the separate mipmapped lens source exists,
	// LensRefresh also uses this ordinary-effect fallback, as Vulkan does.
	// Both the capture and a later shader read must use the active recording.
	void captureEffectSnapshot(ID3D12GraphicsCommandList* list);
	std::optional<SampledColor> sampledEffectSnapshot(ID3D12GraphicsCommandList* list) const;
	SampledColor sampledColor(Color color) const;
	void colorView(Color color, D3D12_CPU_DESCRIPTOR_HANDLE slot) const;
	void depthView(D3D12_CPU_DESCRIPTOR_HANDLE slot) const;
	static DXGI_FORMAT colorFormat(Color color);
	UINT width() const noexcept { return _width; }
	UINT height() const noexcept { return _height; }

private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, ColorCount> _colors;
	Microsoft::WRL::ComPtr<ID3D12Resource> _effect;
	Microsoft::WRL::ComPtr<ID3D12Resource> _depth;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _rtvs, _dsv;
	std::array<D3D12_CPU_DESCRIPTOR_HANDLE, ColorCount> _colorHandles{};
	D3D12_CPU_DESCRIPTOR_HANDLE _depthHandle{};
	ID3D12GraphicsCommandList* _active = nullptr;
	bool _effectReady = false;
	UINT _width, _height;
};

} // namespace graphics::directx12
