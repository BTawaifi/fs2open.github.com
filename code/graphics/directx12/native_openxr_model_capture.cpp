#include "native_openxr_model_capture.h"

#include "model/modelrender.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace graphics::directx12 {
namespace {

bool eligible(const queued_buffer_draw& draw, const graphics::model_uniform_data& data, bool linear)
{
	const auto& material = draw.render_material;
	if (!draw.vert_src || !draw.buffer || !draw.vert_src->Vbuffer_handle.isValid() ||
		!draw.vert_src->Ibuffer_handle.isValid() || draw.texi >= draw.buffer->tex_buf.size() ||
		!draw.buffer->tex_buf[draw.texi].n_verts || draw.transform_buffer_offset != INVALID_SIZE ||
		draw.prev_transform_stride != 0 || material.is_lit() || material.is_deferred() || material.is_batched() ||
		material.is_shadow_casting() || material.is_shadow_receiving() || material.get_hull_optics() ||
		material.is_fogged() || material.get_animated_effect() >= 0 || material.get_velocity_output() ||
		material.is_hdr() != linear || data.warp_active || data.use_clip_plane ||
		data.effect_num >= 0) {
		return false;
	}
	return std::all_of(std::begin(data.modelMatrix.a1d), std::end(data.modelMatrix.a1d),
		[](float value) { return std::isfinite(value); });
}

} // namespace

std::unique_ptr<NativeOpenXRPreparedPacket> captureNativeOpenXRStaticPreview(NativeOpenXRPreparedRenderer& renderer,
	model_draw_list& prepared, OpenXRStaticPreviewView view)
{
	NativeOpenXRPreparedPacket::Data data{view.basePosition, view.baseOrientation, {}, {}, std::move(view.retainedHud),
		view.hudProjection, std::move(view.tone), std::move(view.desktopTitle)};
	const bool linear = data.tone.has_value();
	if (!prepared.visitPreparedModelDraws([&](const queued_buffer_draw& draw, const graphics::model_uniform_data& constants) {
			if (!eligible(draw, constants, linear)) {
				return false;
			}
			// Values owned by this packet: exact ordinary ModelData bytes
			// (including model scale/transform and stock material settings),
			// textures/material flags, and bounded borrowed geometry metadata.
			auto& captured = data.worldModels.emplace_back(
				NativeOpenXRPreparedPacket::Model{draw.render_material, draw.vert_src, draw.buffer, draw.texi, {}});
			std::memcpy(&captured.constants, &constants, sizeof(constants));
			// Stock does not initialize the light count for unlit draws. Do
			// not inspect stale scratch bytes or derive light support from them.
			captured.constants.n_lights = 0;
			return true;
		}) || data.worldModels.empty()) {
		// No partial packet when any draw cannot be faithfully replayed.
		return nullptr;
	}
	return std::make_unique<NativeOpenXRPreparedPacket>(renderer, std::move(data));
}

} // namespace graphics::directx12
