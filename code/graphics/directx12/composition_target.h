#pragma once

#include "fullscreen_pass.h"

namespace graphics::directx12 {

// SDR display-referred scene + overlays, before the final user gamma slider.
// Owned by the viewport, never a DXGI image. Release only after draining work
// on the ordered direct queue. Each submitted pass returns to sample state.
class CompositionTarget {
public:
	static constexpr DXGI_FORMAT Format = DXGI_FORMAT_R16G16B16A16_FLOAT;

	CompositionTarget(ID3D12Device* device, UINT width, UINT height);
	CompositionTarget(const CompositionTarget&) = delete;
	CompositionTarget& operator=(const CompositionTarget&) = delete;

	void begin(ID3D12GraphicsCommandList* list);
	FullscreenPass::Target writable(ID3D12GraphicsCommandList* list) const;
	FullscreenPass::Source end(ID3D12GraphicsCommandList* list);
	// For a command list that is discarded, never submitted.
	void abandon() noexcept { _active = nullptr; }

private:
	void barrier(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _heap;
	Microsoft::WRL::ComPtr<ID3D12Resource> _image;
	ID3D12GraphicsCommandList* _active = nullptr;
	UINT _width, _height;
};

} // namespace graphics::directx12
