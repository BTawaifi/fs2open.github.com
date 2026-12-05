#pragma once

#include "buffer_store.h"
#include "graphics/2d.h"

namespace graphics::directx12 {

// Engine callers bind logical byte ranges. Each consuming draw snapshots its
// current range into the active frame's D3D12-aligned constant storage; later
// mutations and command lists cannot change constants of an earlier draw.
class EngineUniforms {
public:
	explicit EngineUniforms(const BufferStore& buffers) : _buffers(buffers) {}
	void install(screen& dispatch);
	void clearBindings() noexcept { _ranges = {}; }
	FrameUpload::Slice constants(uniform_block_type block, FrameUpload& frame,
		std::size_t requiredBytes) const;

private:
	struct Range {
		gr_buffer_handle buffer;
		std::size_t offset = 0;
		std::size_t size = 0;
	};
	static std::size_t indexOf(uniform_block_type block);
	const BufferStore& _buffers;
	std::array<Range, static_cast<std::size_t>(uniform_block_type::NUM_BLOCK_TYPES)> _ranges{};
};

} // namespace graphics::directx12
