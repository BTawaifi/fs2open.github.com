#pragma once

#include "geometry.h"

namespace graphics::directx12 {

// Native frame-scoped copy of the shared model_batch_buffer::submit_buffer_data
// payload. Draws refer to immutable upload snapshots even when replaced mid-list.
class EngineModelTransforms {
public:
	void update(const void* data, std::size_t bytes);
	void clear() noexcept;
	FrameUpload::Slice bind(FrameUpload& upload, const BufferStore& buffers,
		const indexed_vertex_source& source, const vertex_buffer& mesh, std::size_t group,
		int matrixOffset, int previousStride);

private:
	std::vector<std::uint8_t> _bytes;
	FrameUpload::Slice _uploaded{};
	std::shared_ptr<const FrameUpload::Ticket> _ticket;
};

} // namespace graphics::directx12
