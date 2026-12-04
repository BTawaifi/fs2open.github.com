#pragma once

#include "buffer_store.h"
#include "graphics/2d.h"
#include <optional>

namespace graphics::directx12 {

// Explicit input ABI of the SPIRV-Cross compiled stock shaders.
struct InputAssembly {
	std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
	UINT stride = 0;
	UINT sourceStride = 0;
	UINT fallbackInputs = 0;
	std::optional<UINT> rgb3Offset;
	UINT rgb4Offset = 0;
	UINT inputs = 0;
};

InputAssembly describeInput(const vertex_layout& layout, UINT usedLocations);
D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType(primitive_type type);

// The caller binds the matching material pipeline and descriptor state. These
// functions own the engine-to-D3D12 geometry layout, offset and draw semantics.
void recordPrimitives(ID3D12GraphicsCommandList* list, BufferStore& buffers, FrameUpload& frame,
	const InputAssembly& input, primitive_type type, gr_buffer_handle vertices, std::size_t dataOffset,
	int vertexOffset, int count);
void recordModelPart(ID3D12GraphicsCommandList* list, BufferStore& buffers, FrameUpload& frame,
	const indexed_vertex_source& source, const vertex_buffer& mesh, std::size_t group);

} // namespace graphics::directx12
