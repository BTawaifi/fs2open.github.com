#pragma once

#include "engine_primitives.h"
#include "shader_layout.h"
#include "shader_pack.h"
#include <map>

namespace graphics::directx12 {

class EngineShieldImpact {
public:
	EngineShieldImpact(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps);
	void draw(const EnginePrimitives::DrawFrame& frame, shield_material& material, primitive_type type,
		const vertex_layout& layout, gr_buffer_handle vertices, int count);
private:
	ID3D12PipelineState* pipeline(const InputAssembly& input, DXGI_FORMAT color, DXGI_FORMAT depth, bool additive);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	EngineBitmaps& _bitmaps;
	ShaderLayout _layout;
	StockShaderPair _shader;
	std::map<std::vector<UINT>, Microsoft::WRL::ComPtr<ID3D12PipelineState>> _pipelines;
};

}
