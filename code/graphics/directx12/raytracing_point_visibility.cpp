#include "raytracing_point_visibility.h"

#include "graphics/shadows.h"

#include <cmath>
#include <stdexcept>

namespace graphics::directx12 {

PointRayVisibilityConstants stockPointRayVisibilityConstants(const PointRayVisibilityParameters& p)
{
	const auto finite = [](const vec3d& value) {
		return std::isfinite(value.xyz.x) && std::isfinite(value.xyz.y) && std::isfinite(value.xyz.z);
	};
	if (!finite(p.tlasOrigin) || !finite(p.worldViewAnchor) || !finite(p.localViewOffset) ||
		!std::isfinite(p.nearPlane) || p.nearPlane <= 0 || !std::isfinite(p.packedFarDistance) ||
		p.packedFarDistance <= p.nearPlane || p.packedFarDistance == 100000.0f ||
		!std::isfinite(p.influenceRadius) || p.influenceRadius <= 0 ||
		!std::isfinite(p.sourceRadius) || p.sourceRadius < 0 ||
		!std::isfinite(p.biasMin) || !std::isfinite(p.biasMax) || p.biasMin < 0 || p.biasMax < p.biasMin ||
		p.sampleCount > 16 || (p.cone && p.tube)) {
		throw std::invalid_argument("Invalid DX12 point-ray visibility parameters");
	}

	PointRayVisibilityConstants packed{};
	for (std::size_t row = 0; row < 3; ++row) {
		for (std::size_t col = 0; col < 3; ++col) {
			packed.rotation[4 * row + col] = p.inverseReceiverView.a2d[col][row];
		}
	}
	for (std::size_t a = 0; a < 3; ++a) {
		for (std::size_t b = a; b < 3; ++b) {
			float dot = 0;
			for (std::size_t c = 0; c < 3; ++c) {
				dot += packed.rotation[4 * a + c] * packed.rotation[4 * b + c];
			}
			if (!std::isfinite(dot) || std::abs(dot - (a == b ? 1.0f : 0.0f)) > 0.001f) {
				throw std::invalid_argument("DX12 point-ray visibility requires an inverse view rotation");
			}
		}
	}
	const auto& anchor = p.worldViewAnchor.xyz;
	const auto& local = p.localViewOffset.xyz;
	const auto& origin = p.tlasOrigin.xyz;
	packed.originNear = {(anchor.x - origin.x) + local.x, (anchor.y - origin.y) + local.y,
		(anchor.z - origin.z) + local.z, p.nearPlane};
	// GLSL modelViewMatrix[3].xyz is the light center in this same view.
	packed.lightCenterFar = {p.modelView.a2d[3][0], p.modelView.a2d[3][1], p.modelView.a2d[3][2], p.packedFarDistance};
	for (const auto& block : {packed.originNear, packed.lightCenterFar}) {
		for (const auto number : block) {
			if (!std::isfinite(number)) {
				throw std::invalid_argument("DX12 point-ray visibility requires a finite rebased camera and light center");
			}
		}
	}
	packed.radiiBias = {p.influenceRadius, p.sourceRadius, p.biasMin, p.biasMax};
	packed.cast = {p.allowViewerHull ? TLAS_MASK_ALL : SHADOW_RAY_CULL_MASK_EXCLUDE_VIEWER_HULL, p.sampleCount, 0, 0};
	if (p.cone) {
		if (!finite(p.cone->direction) || !std::isfinite(p.cone->outerCos)) {
			throw std::invalid_argument("Invalid DX12 cone-ray visibility direction or cutoff");
		}
		const auto& d = p.cone->direction.xyz;
		packed.shapeVectorAndValue = {d.x, d.y, d.z, p.cone->outerCos};
		packed.cast[2] = 1;
		packed.cast[3] = p.cone->dual ? 1 : 0;
	} else if (p.tube) {
		const auto length = p.tube->extendedLength;
		const auto& axis = p.modelView.a2d[2];
		if (!std::isfinite(length) || length < 2.0f * p.influenceRadius ||
			!std::isfinite(axis[0]) || !std::isfinite(axis[1]) || !std::isfinite(axis[2])) {
			throw std::invalid_argument("Invalid DX12 tube-ray visibility cylinder");
		}
		packed.shapeVectorAndValue = {-axis[0] * length, -axis[1] * length, -axis[2] * length, 0};
		for (const auto component : packed.shapeVectorAndValue) {
			if (!std::isfinite(component)) {
				throw std::invalid_argument("Invalid DX12 tube-ray visibility vector");
			}
		}
		packed.cast[2] = 2;
	}
	return packed;
}

} // namespace graphics::directx12
