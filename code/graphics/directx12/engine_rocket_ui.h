#pragma once

#include "engine_primitives.h"
#include <map>

namespace graphics::directx12 {

// Stock libRocket/SCPUI indexed triangles, with UI coordinates independent
// of the 3D camera and texture storage shared with engine bitmaps.
class EngineRocketUI {
public:
	EngineRocketUI(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps);

	void draw(const EnginePrimitives::DrawFrame& frame, const interface_material& material,
		primitive_type type, const vertex_layout& layout, int count, gr_buffer_handle vertices,
		gr_buffer_handle indices, int logicalWidth, int logicalHeight, UINT drawableWidth, UINT drawableHeight,
		bool colorWritesEnabled = true, int globalStencilMode = GR_STENCIL_NONE);

private:
	ID3D12PipelineState* pipeline(const InputAssembly& input, const DefaultMaterialPass::Target& target, UINT8 writeMask);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	EngineBitmaps& _bitmaps;
	ShaderLayout _layout;
	std::map<std::array<UINT, 6>, Microsoft::WRL::ComPtr<ID3D12PipelineState>> _pipelines;
};

} // namespace graphics::directx12
