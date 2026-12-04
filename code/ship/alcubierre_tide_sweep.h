#ifndef ALCUBIERRE_TIDE_SWEEP_H
#define ALCUBIERRE_TIDE_SWEEP_H

#include "alcubierre_metric.h"

#include <limits>
#include <optional>

namespace alcubierre {

// Preserve the old contact decision at grazing distances. A 24-step ternary
// search could have sampled up to this much of the chord away from the true
// minimum. Distance to the sphere is 1-Lipschitz in position.
inline std::optional<bool> tide_sphere_reaches(Vec3 from, Vec3 to, Vec3 center, double radius, double reach)
{
	const Vec3 relative = from - center;
	const Vec3 delta = to - from;
	const double span_sq = dot(delta, delta);
	if (!std::isfinite(span_sq) || !std::isfinite(radius) || !std::isfinite(reach) || radius < 0.0 || reach <= 0.0) {
		return std::nullopt;
	}

	const double along = span_sq > 0.0 ? std::clamp(-dot(relative, delta) / span_sq, 0.0, 1.0) : 0.0;
	const double center_distance = length(relative + delta * along);
	if (!std::isfinite(center_distance)) {
		return std::nullopt;
	}
	const double distance = std::max(0.0, center_distance - radius);
	// 0.000060 > (2/3)^24. Scale the rounding allowance using the full
	// coordinate magnitudes so offset/relative arithmetic cancellation is covered.
	constexpr double search_uncertainty = 0.000060;
	const auto scale = std::max({1.0, std::fabs(from.x), std::fabs(from.y), std::fabs(from.z),
		std::fabs(to.x), std::fabs(to.y), std::fabs(to.z),
		std::fabs(center.x), std::fabs(center.y), std::fabs(center.z), radius, reach});
	const double margin = search_uncertainty * std::sqrt(span_sq) +
		64.0 * std::numeric_limits<double>::epsilon() * scale;
	if (std::fabs(distance - reach) <= margin) {
		return std::nullopt;
	}
	return distance < reach;
}

} // namespace alcubierre

#endif // ALCUBIERRE_TIDE_SWEEP_H
