#pragma once

#include "globalincs/pstypes.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace graphics::directx12 {

struct ConeRayVisibilityShape {
	vec3d direction; // Stock coneDir, passed verbatim in receiver view space.
	float outerCos;
	bool dual;
};

struct TubeRayVisibilityShape {
	float extendedLength; // Unextended segment + two adjusted radii, stock scale.z.
};

// Exact constants for one ordinary deferred point, cone, or tube receiver. The staged
// compute shader uses stock FP16 position/normal t0/t1, the current native
// TLAS t2, and an R32_FLOAT UAV at u0. This is not an in-game option.
struct PointRayVisibilityParameters {
	matrix4 inverseReceiverView;
	matrix4 modelView; // Same light-volume model/view matrix as the stock point receiver.
	vec3d tlasOrigin;
	vec3d worldViewAnchor;
	vec3d localViewOffset; // For cockpit-local camera lean, applied after rebasing.
	float nearPlane;
	float packedFarDistance; // GLOBAL_FAR_Z used in the G-buffer shader.
	float influenceRadius;
	float sourceRadius;
	float biasMin;
	float biasMax;
	std::uint32_t sampleCount;
	bool allowViewerHull;
	std::optional<ConeRayVisibilityShape> cone;
	std::optional<TubeRayVisibilityShape> tube;
};

struct alignas(16) PointRayVisibilityConstants {
	std::array<float, 12> rotation;
	std::array<float, 4> originNear;
	std::array<float, 4> lightCenterFar;
	std::array<float, 4> radiiBias;
	std::array<std::uint32_t, 4> cast;
	std::array<float, 4> shapeVectorAndValue;
};
static_assert(sizeof(PointRayVisibilityConstants) == 128);
static_assert(offsetof(PointRayVisibilityConstants, originNear) == 48);
static_assert(offsetof(PointRayVisibilityConstants, lightCenterFar) == 64);
static_assert(offsetof(PointRayVisibilityConstants, radiiBias) == 80);
static_assert(offsetof(PointRayVisibilityConstants, cast) == 96);
static_assert(offsetof(PointRayVisibilityConstants, shapeVectorAndValue) == 112);

PointRayVisibilityConstants stockPointRayVisibilityConstants(const PointRayVisibilityParameters& parameters);

} // namespace graphics::directx12
