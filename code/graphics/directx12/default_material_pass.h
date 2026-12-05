#pragma once

#include "geometry.h"
#include "shader_layout.h"
#include "texture_upload.h"
#include <map>

namespace graphics::directx12 {

// First engine material pipeline. Uses the translated shared
// default-material-v/f shaders, not a custom replacement for stock geometry.
class DefaultMaterialPass {
public:
	enum class ShaderFamily { Default, BatchedSprites, BatchedSpritesLayer };
	enum class ClipDepth { OpenGL, ZeroToOne };
	struct Target {
		D3D12_CPU_DESCRIPTOR_HANDLE color;
		D3D12_CPU_DESCRIPTOR_HANDLE depth;
		DXGI_FORMAT colorFormat;
		DXGI_FORMAT depthFormat;
		D3D12_VIEWPORT viewport;
		D3D12_RECT scissor;
		bool hdr;
		bool preserveCoverageAlpha;
		// Shared game matrices use [-W,W] depth except in Vulkan mode.
		ClipDepth sourceClipDepth = ClipDepth::ZeroToOne;
		BOOL frontCounterClockwise = TRUE;
		// Stock bitmap targets use a positive Vulkan viewport with the
		// Y-up RTT projection. Emulate that sign in D3D clip space.
		bool flipClipY = false;
		D3D12_CPU_DESCRIPTOR_HANDLE hudCoverage{};
		std::array<float, 2> rasterJitterUv{};
	};
	struct Request {
		const material& state;
		const vertex_layout& layout;
		primitive_type topology;
		gr_buffer_handle buffer;
		std::size_t byteOffset;
		int first;
		int count;
		// Includes a valid, white 2D-array fallback for untextured geometry.
		const TextureUpload& texture;
		UINT layer;
		float alphaThreshold;
		bool colorWritesEnabled = true;
		int globalStencilMode = GR_STENCIL_NONE;
		ID3D12Resource* entryDepth = nullptr;
		D3D12_SHADER_RESOURCE_VIEW_DESC entryDepthView{};
	};

	DefaultMaterialPass(ID3D12Device* device, D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel,
		ShaderFamily family = ShaderFamily::Default, D3D12_SHADER_BYTECODE hudPixel = {});
	bool prepareHudCoverage(const Target& target, const Request& draw) noexcept;
	void draw(ID3D12GraphicsCommandList* list, BufferStore& buffers, FrameUpload& upload,
		FrameDescriptors& descriptors, const Target& target, const Request& draw);

private:
	ID3D12PipelineState* pipeline(const InputAssembly& geometry, const Target& target, const Request& draw);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	ShaderLayout _layout;
	ShaderFamily _family;
	std::vector<std::uint8_t> _vertex, _pixel, _hudPixel;
	std::map<std::vector<int64_t>, Microsoft::WRL::ComPtr<ID3D12PipelineState>> _pipelines;
};

} // namespace graphics::directx12
