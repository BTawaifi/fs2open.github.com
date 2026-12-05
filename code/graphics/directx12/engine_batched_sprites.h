#pragma once

#include "engine_primitives.h"

struct AlcubierreBubbleView;

namespace graphics::directx12 {

class EngineAdaptiveLensMap;

// Stock color-only batched bitmaps. Shared batches supply world-space
// POSITION3/COLOR4/TEX_COORD4, with projective UV and a constant per-triangle array slice in UV.z.
class EngineBatchedSprites {
public:
	EngineBatchedSprites(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps);
	// Private callers can explicitly select the current native entry map.
	// Stock bitmap IDs are not mapped into this experimental route.
	static constexpr int CurrentPrivateEntry = -2;

	struct EntryLayer {
		const EngineAdaptiveLensMap& map;
		const AlcubierreBubbleView& bubble;
	};
	// Filter 1 (behind) or 2 (near): supply the same bubble's pass-3
	// entry map, recorded on this frame, at full scene resolution.
	void draw(const EnginePrimitives::DrawFrame& frame, batched_bitmap_material& material, primitive_type type,
		const vertex_layout& layout, int first, int count, gr_buffer_handle vertices,
		int globalStencilMode = GR_STENCIL_NONE, bool colorWritesEnabled = true, const EntryLayer* entryLayer = nullptr);

private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	EngineBitmaps& _bitmaps;
	DefaultMaterialPass _pass;
	std::unique_ptr<DefaultMaterialPass> _entryPass;
};

} // namespace graphics::directx12
