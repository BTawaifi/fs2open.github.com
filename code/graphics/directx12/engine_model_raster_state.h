#pragma once

#include "forward_model.h"
#include "graphics/material.h"

#include <limits>
#include <stdexcept>

namespace graphics::directx12 {

inline void setModelRasterState(ForwardModel::Format& format, const model_material& material,
	BOOL frontCounterClockwise)
{
	format.cull = material.get_cull_mode() ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
	format.frontCounterClockwise = frontCounterClockwise;
	switch (material.get_fill_mode()) {
	case GR_FILL_MODE_SOLID: format.fill = D3D12_FILL_MODE_SOLID; break;
	case GR_FILL_MODE_WIRE: format.fill = D3D12_FILL_MODE_WIREFRAME; break;
	default: throw std::invalid_argument("Unknown stock D3D12 model fill mode");
	}
	// Stock OpenGL enables polygon offset for filled faces only. A positive
	// stock bias pulls the model closer; a negative bias pushes it away and
	// adds slope-scaled offset. Native depth-format quantization still applies.
	const auto bias = material.get_depth_bias();
	if (format.fill == D3D12_FILL_MODE_WIREFRAME) {
		format.depthBias = 0;
		format.slopeDepthBias = false;
	} else {
		if (bias == std::numeric_limits<INT>::min()) {
			throw std::out_of_range("D3D12 model depth bias is outside the supported range");
		}
		format.depthBias = -bias;
		format.slopeDepthBias = bias < 0;
	}
}

} // namespace graphics::directx12
