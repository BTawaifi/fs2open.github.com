#pragma once

#include "geometry.h"
#include "temporal_motion.h"

namespace graphics::directx12 {

// Native frame-scoped copy of the shared model_batch_buffer::submit_buffer_data
// payload. Draws refer to immutable upload snapshots even when replaced mid-list.
class EngineModelTransforms {
public:
	using BatchRowObserver = std::function<void(const TemporalBatchRowDiagnostic&)>;
	struct TemporalBatch {
		TemporalObjectHistory& history;
		TemporalObjectHistory::Key geometryKey;
		bool anyVisible = false;
		const BatchRowObserver* observer = nullptr;
	};
	static constexpr int MaxTemporalSubmodels = 4096;
	void update(const void* data, std::size_t bytes);
	void clear() noexcept;
	FrameUpload::Slice bind(FrameUpload& upload, const BufferStore& buffers,
		const indexed_vertex_source& source, const vertex_buffer& mesh, std::size_t group,
		int matrixOffset, int previousStride, TemporalBatch* temporal = nullptr);

private:
	std::vector<std::uint8_t> _bytes;
	FrameUpload::Slice _uploaded{};
	std::shared_ptr<const FrameUpload::Ticket> _ticket;
};

} // namespace graphics::directx12
