#include "native_openxr_camera.h"

#include "math/vecmat.h"
#include "render/3d.h"

#include <algorithm>
#include <cmath>

namespace graphics::directx12 {
namespace {

bool finite(const vec3d& value) noexcept
{
	return std::isfinite(value.xyz.x) && std::isfinite(value.xyz.y) && std::isfinite(value.xyz.z);
}

vec3d engineOffset(const XrVector3f& position, float scale) noexcept
{
	return vec3d{{{position.x * scale, position.y * scale, -position.z * scale}}};
}

bool projection(const XrFovf& fov, float nearPlane, float farPlane, matrix4& result) noexcept
{
	constexpr float HalfPi = 1.57079632679489661923f;
	const auto validAngle = [](float angle) { return std::isfinite(angle) && angle > -HalfPi && angle < HalfPi; };
	if (!validAngle(fov.angleLeft) || !validAngle(fov.angleRight) || !validAngle(fov.angleDown)
		|| !validAngle(fov.angleUp) || fov.angleLeft >= fov.angleRight || fov.angleDown >= fov.angleUp) {
		return false;
	}

	const double l = std::tan(static_cast<double>(fov.angleLeft));
	const double r = std::tan(static_cast<double>(fov.angleRight));
	const double d = std::tan(static_cast<double>(fov.angleDown));
	const double u = std::tan(static_cast<double>(fov.angleUp));
	const double z = static_cast<double>(farPlane) / (static_cast<double>(farPlane) - nearPlane);
	// Same column-major, camera-facing -Z convention as graphics/matrix.cpp.
	// Clip Y stays up (D3D's positive-height viewport maps +Y to the image top).
	// Z/W maps near to 0 and far to 1, without the bridge's GLSL depth remap.
	result.a1d[0] = static_cast<float>(2.0 / (r - l));
	result.a1d[5] = static_cast<float>(2.0 / (u - d));
	result.a1d[8] = static_cast<float>((r + l) / (r - l));
	result.a1d[9] = static_cast<float>((u + d) / (u - d));
	result.a1d[10] = static_cast<float>(-z);
	result.a1d[11] = -1.0f;
	result.a1d[14] = static_cast<float>(-z * nearPlane);
	return std::all_of(std::begin(result.a1d), std::end(result.a1d), [](float v) { return std::isfinite(v); });
}

} // namespace

std::optional<NativeOpenXRCameras> makeNativeOpenXRCameras(const std::array<XrView, 2>& views,
	const vec3d& origin, float worldUnitsPerMetre, float nearPlane, float farPlane) noexcept
{
	if (!std::isfinite(worldUnitsPerMetre) || worldUnitsPerMetre <= 0.0f || !finite(origin) ||
		!std::isfinite(nearPlane) || !std::isfinite(farPlane) || nearPlane <= 0.0f || farPlane <= nearPlane) {
		return std::nullopt;
	}

	NativeOpenXRCameras cameras{};
	for (size_t i = 0; i < views.size(); ++i) {
		const auto& view = views[i];
		auto& eye = cameras.tracking.eyes[i];
		const auto position = engineOffset(view.pose.position, worldUnitsPerMetre);
		eye.offset = {{{position.xyz.x - origin.xyz.x, position.xyz.y - origin.xyz.y, position.xyz.z - origin.xyz.z}}};
		const auto& q = view.pose.orientation;
		const auto normSq = static_cast<double>(q.x) * q.x + static_cast<double>(q.y) * q.y
			+ static_cast<double>(q.z) * q.z + static_cast<double>(q.w) * q.w;
		// Only correct small numerical drift. Reject invalid tracking input,
		// don't turn a bogus non-unit pose into a credible camera by accident.
		if (!finite(eye.offset) || !std::isfinite(normSq) || std::abs(normSq - 1.0) > 0.01
			|| !projection(view.fov, nearPlane, farPlane, cameras.nativeProjection[i])) {
			return std::nullopt;
		}
		const auto invNorm = static_cast<float>(1.0 / std::sqrt(normSq));
		vm_quaternion_to_matrix(&eye.orientation, q.x * invNorm, q.y * invNorm, -q.z * invNorm, -q.w * invNorm);
		eye.zoom = asymmetric_fov{view.fov.angleLeft, view.fov.angleRight, view.fov.angleUp, view.fov.angleDown}
			* (1.0f / PROJ_FOV_FACTOR);
	}
	return cameras;
}

std::optional<vec3d> nativeOpenXRStereoOrigin(const std::array<XrView, 2>& views, float worldUnitsPerMetre) noexcept
{
	if (!std::isfinite(worldUnitsPerMetre) || worldUnitsPerMetre <= 0.0f) {
		return std::nullopt;
	}
	const auto left = engineOffset(views[0].pose.position, worldUnitsPerMetre);
	const auto right = engineOffset(views[1].pose.position, worldUnitsPerMetre);
	const vec3d midpoint{{{0.5f * left.xyz.x + 0.5f * right.xyz.x, 0.5f * left.xyz.y + 0.5f * right.xyz.y,
		0.5f * left.xyz.z + 0.5f * right.xyz.z}}};
	return finite(midpoint) ? std::optional<vec3d>{midpoint} : std::nullopt;
}

} // namespace graphics::directx12
