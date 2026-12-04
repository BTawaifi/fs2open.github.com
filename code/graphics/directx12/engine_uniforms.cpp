#include "engine_uniforms.h"

namespace graphics::directx12 {

std::size_t EngineUniforms::indexOf(uniform_block_type block)
{
	const auto index = static_cast<std::size_t>(block);
	if (index >= static_cast<std::size_t>(uniform_block_type::NUM_BLOCK_TYPES)) {
		throw std::out_of_range("Unknown D3D12 engine uniform block");
	}
	return index;
}

void EngineUniforms::install(screen& dispatch)
{
	dispatch.gf_bind_uniform_buffer = [this](uniform_block_type type, std::size_t offset, std::size_t size,
		gr_buffer_handle buffer) {
		auto& range = _ranges[indexOf(type)];
		if (buffer.value() < 0 || size == 0) {
			range = {};
			return;
		}
		range = {buffer, offset, size};
	};
}

FrameUpload::Slice EngineUniforms::constants(uniform_block_type block, FrameUpload& frame,
	std::size_t requiredBytes) const
{
	const auto& range = _ranges[indexOf(block)];
	if (range.buffer.value() < 0 || !requiredBytes || range.size < requiredBytes) {
		throw std::invalid_argument("Missing or undersized D3D12 engine uniform binding");
	}
	const auto& bytes = _buffers.data(range.buffer.value());
	if (range.offset > bytes.size() || range.size > bytes.size() - range.offset) {
		throw std::out_of_range("D3D12 uniform binding exceeds the engine buffer");
	}
	return frame.uploadConstants(bytes.data() + range.offset, requiredBytes);
}

} // namespace graphics::directx12
