#pragma once

#include "engine_primitives.h"

namespace graphics::directx12 {

// Stock color-only batched bitmaps. Shared batches supply world-space
// POSITION3/COLOR4/TEX_COORD4, with projective UV and a constant per-triangle array slice in UV.z.
class EngineBatchedSprites {
public:
	EngineBatchedSprites(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps);

	void draw(const EnginePrimitives::DrawFrame& frame, batched_bitmap_material& material, primitive_type type,
		const vertex_layout& layout, int first, int count, gr_buffer_handle vertices,
		int globalStencilMode = GR_STENCIL_NONE, bool colorWritesEnabled = true);

private:
	BufferStore& _buffers;
	EngineBitmaps& _bitmaps;
	DefaultMaterialPass _pass;
};

} // namespace graphics::directx12
