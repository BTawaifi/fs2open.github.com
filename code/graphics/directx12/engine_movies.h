#pragma once

#include "engine_primitives.h"
#include "shader_pack.h"
#include <map>

namespace graphics::directx12 {

// Stock software-decoded YUV movies use three single-slice R8 textures
// and the shared immediate buffer's POSITION2/TEX_COORD2 layout.
class EngineMovies {
public:
	EngineMovies(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps);

	void draw(const EnginePrimitives::DrawFrame& frame, const movie_material& material,
		primitive_type type, const vertex_layout& layout, int count, gr_buffer_handle vertices,
		std::size_t byteOffset, int logicalWidth, int logicalHeight, UINT drawableWidth, UINT drawableHeight,
		bool colorWritesEnabled = true);

private:
	ID3D12PipelineState* pipeline(const InputAssembly& input, const DefaultMaterialPass::Target& target,
		UINT8 writeMask);

	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	EngineBitmaps& _bitmaps;
	ShaderLayout _layout;
	StockShaderPair _shader;
	std::map<std::array<UINT, 5>, Microsoft::WRL::ComPtr<ID3D12PipelineState>> _pipelines;
};

} // namespace graphics::directx12
