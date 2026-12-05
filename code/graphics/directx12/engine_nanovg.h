#pragma once

#include "engine_primitives.h"
#include <map>

namespace graphics::directx12 {

// Native consumer of stock NanoVGRenderer's draw ranges and NanoVGData.
class EngineNanoVG {
public:
	EngineNanoVG(ID3D12Device* device, BufferStore& buffers, EngineUniforms& uniforms, EngineBitmaps& bitmaps);
	void draw(const EnginePrimitives::DrawFrame& frame, const nanovg_material& material, primitive_type topology,
		const vertex_layout& layout, int first, int count, gr_buffer_handle vertices,
		UINT targetWidth, UINT targetHeight, bool colorWritesEnabled = true);

private:
	ID3D12PipelineState* pipeline(const InputAssembly& input, D3D12_PRIMITIVE_TOPOLOGY_TYPE topology,
		const DefaultMaterialPass::Target& target, const nanovg_material& material, bool colorWritesEnabled);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	EngineUniforms& _uniforms;
	EngineBitmaps& _bitmaps;
	ShaderLayout _layout;
	std::map<std::vector<UINT>, Microsoft::WRL::ComPtr<ID3D12PipelineState>> _pipelines;
};

} // namespace graphics::directx12
