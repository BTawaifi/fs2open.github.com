#pragma once

#include "fullscreen_pass.h"

namespace graphics::directx12 {

// Joint stock resolve of a multisampled deferred G-buffer. It is not a
// hardware color average: position selects the same weighted samples for
// color, material attributes and depth. No motion/stencil resolve.
class StockMsaaResolve {
public:
	static constexpr UINT ColorCount = 5; // Scene, Position, Normal, Specular, Emissive
	struct Shaders {
		UINT samples;
		D3D12_SHADER_BYTECODE vertex, pixel;
	};
	struct Sources {
		std::array<ID3D12Resource*, ColorCount> colors;
		ID3D12Resource* depth;
	};
	struct Target {
		std::array<ID3D12Resource*, ColorCount> colors;
		std::array<D3D12_CPU_DESCRIPTOR_HANDLE, ColorCount> rtvs;
		ID3D12Resource* depth;
		D3D12_CPU_DESCRIPTOR_HANDLE dsv;
		UINT width, height;
	};

	StockMsaaResolve(ID3D12Device* device, Shaders shaders);
	static void requireSupport(ID3D12Device* device, UINT samples);
	UINT sampleCount() const noexcept { return _samples; }

	// Caller provides native render-target/depth-write states, full-size
	// single-sample destination with preinitialized stencil, and typed
	// single-sample RTV/DSV handles. The pass transitions and restores read
	// sources, leaves destination writable, and unbinds the output merger.
	// An abandoned recording must be discarded as a whole. One ordered queue.
	void draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const Sources& sources, const Target& target, float horizontalFov) const;

private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	UINT _samples;
	ShaderLayout _layout;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pipeline;
};

// Frame-sized storage for the matching raster producer. It keeps the same
// resources across submissions on one ordered queue; resize requires a
// drain. The emissive seed uses the audited single-sample stock scene copy.
class StockMsaaGBuffer {
public:
	StockMsaaGBuffer(ID3D12Device* device, UINT width, UINT height, UINT samples,
		D3D12_SHADER_BYTECODE copyVertex, D3D12_SHADER_BYTECODE copyPixel);

	void begin(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const FullscreenPass::Source& background);
	const auto& colorHandles() const noexcept { return _colors; }
	D3D12_CPU_DESCRIPTOR_HANDLE depthHandle() const noexcept { return _depthView; }
	UINT samples() const noexcept { return _samples; }
	StockMsaaResolve::Sources sources() const noexcept;

private:
	UINT _width, _height, _samples;
	std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, StockMsaaResolve::ColorCount> _images;
	std::array<D3D12_CPU_DESCRIPTOR_HANDLE, StockMsaaResolve::ColorCount> _colors{};
	Microsoft::WRL::ComPtr<ID3D12Resource> _depth;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _rtvs, _dsv;
	D3D12_CPU_DESCRIPTOR_HANDLE _depthView{};
	std::unique_ptr<FullscreenPass> _seed;
};

} // namespace graphics::directx12
