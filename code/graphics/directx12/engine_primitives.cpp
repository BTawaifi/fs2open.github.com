#include "engine_primitives.h"

#include "engine_buffer_hooks.h"
#include "bmpman/bmpman.h"
#include "graphics/material.h"

namespace graphics::directx12 {

EnginePrimitives::EnginePrimitives(ID3D12Device* device, D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel,
	ActiveFrame activeFrame)
	: _activeFrame(std::move(activeFrame)), _buffers(device), _uniforms(_buffers), _bitmaps(device), _defaultPass(device, vertex, pixel)
{
	if (!_activeFrame) {
		throw std::invalid_argument("Native engine draw hooks require an active-frame source");
	}
}

void EnginePrimitives::install(screen& dispatch)
{
	installBufferHooks(dispatch, _buffers);
	_uniforms.install(dispatch);
	_bitmaps.install(dispatch);
	dispatch.gf_render_primitives = [this](material* params, primitive_type type, vertex_layout* layout, int first,
		int count, gr_buffer_handle buffer, size_t offset) {
		if (!params || !layout) {
			throw std::invalid_argument("Stock D3D12 primitive is missing material data");
		}
		if (count < 0 || first < 0) {
			throw std::invalid_argument("Invalid vertex range for stock D3D12 primitive");
		}
		if (params->get_shader_type() != SDR_TYPE_DEFAULT_MATERIAL || params->get_layer_filter() != 0) {
			throw std::invalid_argument("Unsupported shader family or Alcubierre layer for stock D3D12 primitive");
		}
		if (count == 0) {
			return;
		}
		const auto frame = _activeFrame();
		if (!frame) {
			// No active drawable (e.g., the window is minimized).
			return;
		}
		const auto& scissor = frame->target.scissor;
		if (scissor.right <= scissor.left || scissor.bottom <= scissor.top) {
			return;
		}
		const auto baseMap = params->get_texture_map(TM_BASE_TYPE);
		const bool mask = params->get_texture_type() == TCACHE_TYPE_AABITMAP;
		const auto& texture = _bitmaps.resolve(baseMap, mask, frame->recording, frame->upload);
		_defaultPass.draw(frame->recording.commands, _buffers, frame->upload, frame->descriptors, frame->target,
			{*params, *layout, type, buffer, offset, first, count, texture, 0, frame->alphaThreshold});
	};
}

} // namespace graphics::directx12
