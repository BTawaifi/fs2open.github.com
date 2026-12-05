#pragma once

#include "graphics/openxr.h"

#include <openxr/openxr.h>

namespace graphics::directx12 {

struct NativeOpenXRCameras {
	OpenXRTrackingInfo tracking;
	// Only for native D3D consumers of [0,W] depth. The stock graphics
	// helpers use tracking.eyes[i].zoom and their existing clip conversion.
	std::array<matrix4, 2> nativeProjection;
};

// Render-thread pure adapter: identical engine axes, orientation and zoom
// convention as the stock XR path. Origin is a recenter offset in engine world
// units after handedness/scale conversion. A recenter should be latched by the
// caller once for both eyes, not recomputed every frame.
std::optional<NativeOpenXRCameras> makeNativeOpenXRCameras(const std::array<XrView, 2>& views,
	const vec3d& origin, float worldUnitsPerMetre, float nearPlane, float farPlane) noexcept;

// Optional stock-equivalent recenter: midpoint of a valid stereo view pair,
// converted into engine axes and world units before use as the origin.
std::optional<vec3d> nativeOpenXRStereoOrigin(const std::array<XrView, 2>& views, float worldUnitsPerMetre) noexcept;

} // namespace graphics::directx12
