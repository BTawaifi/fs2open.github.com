#include "engine_primitives.h"

#include "engine_buffer_hooks.h"
#include "shader_pack.h"
#include "bmpman/bmpman.h"
#include "graphics/material.h"

namespace graphics::directx12 {

EnginePrimitives::EnginePrimitives(ID3D12Device* device, D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel,
	ActiveFrame activeFrame)
	: _activeFrame(std::move(activeFrame)), _buffers(device), _uniforms(_buffers), _bitmaps(device), _defaultPass(device, vertex, pixel,
		DefaultMaterialPass::ShaderFamily::Default, embeddedStockShader(StockShader::PrivateXrHudMrt).pixel)
{
	if (!_activeFrame) {
		throw std::invalid_argument("Native engine draw hooks require an active-frame source");
	}
}

void EnginePrimitives::resetOutputState() noexcept
{
	_colorWritesEnabled = true;
	_stencilMode = gr_stencil_mode = GR_STENCIL_NONE;
}

bool EnginePrimitives::beginHudCapture(HudCapture capture) noexcept
{
	if (_hudCapture || !capture.list || !capture.upload || !capture.ticket || !capture.desktop.ptr ||
		!capture.coverage.ptr || !embeddedStockShader(StockShader::PrivateXrHudMrt)) {
		return false;
	}
	_hudCapture.emplace(capture);
	return true;
}

bool EnginePrimitives::endHudCapture() noexcept
{
	const bool keep = _hudCapture && _hudCapture->used && _hudCapture->valid;
	_hudCapture.reset();
	return keep;
}

void EnginePrimitives::install(screen& dispatch)
{
	installBufferHooks(dispatch, _buffers);
	_uniforms.install(dispatch);
	_bitmaps.install(dispatch);
	dispatch.gf_set_color_buffer = [this](int mode) {
		const int previous = _colorWritesEnabled ? 1 : 0;
		_colorWritesEnabled = mode != 0;
		return previous;
	};
	dispatch.gf_stencil_set = [this](int mode) {
		switch (mode) {
		case GR_STENCIL_NONE:
		case GR_STENCIL_READ:
		case GR_STENCIL_WRITE:
			break;
		default:
			throw std::invalid_argument("Unknown stock D3D12 stencil mode");
		}
		const auto previous = _stencilMode;
		_stencilMode = gr_stencil_mode = mode;
		return previous;
	};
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
		const auto needsDepthStencil = params->get_depth_mode() != ZBUFFER_TYPE_NONE ||
			params->is_stencil_enabled() || _stencilMode != GR_STENCIL_NONE;
		const auto frame = _activeFrame(needsDepthStencil);
		if (!frame) {
			if (_hudCapture) _hudCapture->valid = false;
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
		const DefaultMaterialPass::Request request{*params, *layout, type, buffer, offset, first, count, texture, 0,
			frame->alphaThreshold, _colorWritesEnabled, _stencilMode};
		auto target = frame->target;
		if (auto& capture = _hudCapture; capture && capture->valid) {
			if (frame->recording.commands == capture->list && &frame->upload == capture->upload &&
				frame->upload.owns(capture->ticket) && capture->ticket->state == FrameUpload::SubmissionState::Recording &&
				target.color.ptr == capture->desktop.ptr) {
				target.hudCoverage = capture->coverage;
				capture->valid = _defaultPass.prepareHudCoverage(target, request);
				capture->used |= capture->valid;
			} else {
				capture->valid = false;
			}
			if (!capture->valid) target.hudCoverage = {};
		}
		_defaultPass.draw(frame->recording.commands, _buffers, frame->upload, frame->descriptors, target, request);
	};
}

} // namespace graphics::directx12
