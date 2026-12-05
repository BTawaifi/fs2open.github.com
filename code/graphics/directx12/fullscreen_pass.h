#pragma once

#include "frame_upload.h"
#include "shader_layout.h"

namespace graphics::directx12 {

// Stock one-input fullscreen passes (copy, tone map, final gamma encode).
// The owner must transition the source for sampling and the destination for
// rendering first and keep both resources alive until the queue fence.
// The pass borrows the destination: retaining DXGI images outside the
// swap-chain owner would block ResizeBuffers.
class FullscreenPass {
public:
	struct Source {
		ID3D12Resource* image;
		D3D12_SHADER_RESOURCE_VIEW_DESC view;
	};
	struct Target {
		ID3D12Resource* image;
		D3D12_CPU_DESCRIPTOR_HANDLE color;
		UINT width, height;
	};

	FullscreenPass(ID3D12Device* device, DXGI_FORMAT destinationFormat, UINT constantBytes,
		D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel,
		D3D12_SRV_DIMENSION sourceDimension = D3D12_SRV_DIMENSION_TEXTURE2D, bool additive = false,
		bool usesSceneDepth = false, bool pointSampleSource = false, UINT contiguousSources = 1, UINT destinationSamples = 1,
		bool normalizedIndependentDepth = false);
	void draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const Target& target, const Source& source, const void* constants = nullptr, const Source* depth = nullptr) const;

	// Opt-in array ABI: Texture2D/sampler pairs at registers 32..34 in space 1.
	void drawSources(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const Target& target, const Source* sources, UINT count, const void* constants = nullptr) const;

private:
	void record(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const Target& target, const Source* sources, UINT count, const void* constants, const Source* depth) const;
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	UINT _constantBytes;
	DXGI_FORMAT _destinationFormat;
	D3D12_SRV_DIMENSION _sourceDimension;
	bool _usesSceneDepth;
	bool _pointSampleSource;
	bool _normalizedIndependentDepth;
	UINT _contiguousSources, _destinationSamples;
	ShaderLayout _layout;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pipeline;
};

} // namespace graphics::directx12
