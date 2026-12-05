#pragma once

#include "frame_upload.h"

#include <optional>

namespace graphics::directx12 {

// Same-list D32 depth resource, with an independent DSV per cascade.
class ShadowCascades {
public:
	static constexpr DXGI_FORMAT DepthFormat = DXGI_FORMAT_D32_FLOAT;
	static constexpr DXGI_FORMAT SampleFormat = DXGI_FORMAT_R32_FLOAT;
	struct SampledDepth {
		ID3D12Resource* image;
		D3D12_SHADER_RESOURCE_VIEW_DESC view;
	};

	ShadowCascades(ID3D12Device* device, UINT size, UINT cascades);
	ShadowCascades(const ShadowCascades&) = delete;
	ShadowCascades& operator=(const ShadowCascades&) = delete;
	void begin(const SwapChain::Recording& frame, FrameUpload& upload);
	void bind(const SwapChain::Recording& frame, const FrameUpload& upload, UINT cascade);
	void end(const SwapChain::Recording& frame, const FrameUpload& upload);
	std::optional<SampledDepth> sampled(const SwapChain::Recording& frame, const FrameUpload& upload) const noexcept;
	UINT count() const noexcept { return _cascades; }
	static D3D12_SAMPLER_DESC comparisonSampler() noexcept;
	static D3D12_SAMPLER_DESC rawSampler() noexcept;

private:
	bool matches(const SwapChain::Recording& frame, const FrameUpload& upload) const noexcept;
	void transition(D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) const;
	D3D12_CPU_DESCRIPTOR_HANDLE dsv(UINT slice) const noexcept;
	Microsoft::WRL::ComPtr<ID3D12Resource> _image;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _views;
	std::shared_ptr<const FrameUpload::Ticket> _ticket;
	ID3D12GraphicsCommandList* _list = nullptr;
	UINT _size, _cascades, _descriptorStep;
	bool _writing = false;
};

} // namespace graphics::directx12
