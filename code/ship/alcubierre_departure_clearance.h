#pragma once

#include "ship/alcubierre_clearance.h"

namespace alcubierre {

// Manual departure is a real run out of the immediate battle space, not
// an instant exit. Keep longer authored legs, but give a normal player an
// at-least-12-km corridor even in a short-duration fighter.
constexpr double kManualDepartureDistance = 12000.0;
inline double manual_departure_seconds(double authored_seconds)
{
	return std::max(authored_seconds, 2.0 * kManualDepartureDistance / (kDefaultBetaPeak * kGameLightSpeed));
}

// Earliest overlap of two translationally moving hull envelopes. Keep the
// poses' end-frame orientations fixed for this short interval. Subdivide
// only candidate curves: the smoothstep launch has |a| <= 1.875*v_peak/T,
// so its distance from the chord is bounded by |a| * interval^2 / 8.
template <typename RelativeOffset>
inline std::optional<double> first_departure_contact(ClearanceHull mover, const ClearanceHull& blocker,
	double begin, double end, double acceleration_bound, const RelativeOffset& relative_offset)
{
	if (!(end > begin)) {
		return std::nullopt;
	}
	const auto radius = length(mover.half) + length(blocker.half);
	const auto reference = mover.center;
	const auto search = [&](const auto& self, double lo, double hi, Vec3 a, Vec3 b, int depth) -> std::optional<double> {
		const Vec3 chord = b - a;
		const Vec3 relative = reference + a - blocker.center;
		const double span = hi - lo;
		const double bend = acceleration_bound * span * span / 8.0;
		const double norm = dot(chord, chord);
		const double closest = norm > 0.0 ? std::clamp(-dot(relative, chord) / norm, 0.0, 1.0) : 0.0;
		const Vec3 near = relative + chord * closest;
		if (dot(near, near) > (radius + bend) * (radius + bend)) {
			return std::nullopt;
		}

		mover.center = reference + a;
		// Use an expanded SAT before subdividing, then solve the normal
		// hull contact at the leaf. No sphere-only capital-ship veto.
		const auto axes = clearance_detail::separating_axes(mover, blocker, bend > 0.02 && depth < 12 ? bend : 0.0);
		const auto interval = clearance_detail::blocked_interval(axes, chord);
		if (!interval || interval->begin > 1.0 + 1.0e-10) {
			return std::nullopt;
		}
		if (bend > 0.02 && depth < 12) {
			const double mid = lo + span * 0.5;
			const auto m = relative_offset(mid);
			if (const auto first = self(self, lo, mid, a, m, depth + 1)) {
				return first;
			}
			return self(self, mid, hi, m, b, depth + 1);
		}
		// Compare the actual estimated contact with metric-buffer contact.
		// The shared abort path clears the hull before restoring collision.
		return lo + span * std::clamp(interval->begin, 0.0, 1.0);
	};
	return search(search, begin, end, relative_offset(begin), relative_offset(end), 0);
}

} // namespace alcubierre
