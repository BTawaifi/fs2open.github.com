#ifndef ALCUBIERRE_CLEARANCE_H
#define ALCUBIERRE_CLEARANCE_H

#include "ship/alcubierre_metric.h"

#include <limits>
#include <optional>

namespace alcubierre {

// Conservative solid envelope of a model; using oriented bounds rather than
// its circumsphere matters for long, narrow transports and capital ships.
struct ClearanceHull {
	Vec3 center;
	Frame frame;
	Vec3 half;
};

// Enclose the two poses the ordinary collision pass will use. For fixed
// orientation this also encloses the entire linearly moving hull.
inline ClearanceHull clearance_motion_envelope(ClearanceHull current, const ClearanceHull& previous)
{
	const auto delta = to_body(current.frame, previous.center - current.center);
	const auto extent = [&](Vec3 axis) {
		return std::fabs(dot(axis, previous.frame.right)) * previous.half.x +
			std::fabs(dot(axis, previous.frame.up)) * previous.half.y +
			std::fabs(dot(axis, previous.frame.forward)) * previous.half.z;
	};
	const Vec3 previous_half{extent(current.frame.right), extent(current.frame.up), extent(current.frame.forward)};
	const Vec3 from{std::min(-current.half.x, delta.x - previous_half.x), std::min(-current.half.y, delta.y - previous_half.y),
		std::min(-current.half.z, delta.z - previous_half.z)};
	const Vec3 to{std::max(current.half.x, delta.x + previous_half.x), std::max(current.half.y, delta.y + previous_half.y),
		std::max(current.half.z, delta.z + previous_half.z)};
	current.center += to_world(current.frame, (to + from) * 0.5);
	current.half = (to - from) * 0.5;
	return current;
}

namespace clearance_detail {

struct Axis {
	Vec3 normal;
	double separation;
	double extent;
};
using Pair = std::vector<Axis>;

inline Pair separating_axes(const ClearanceHull& a, const ClearanceHull& b, double margin)
{
	const std::array<Vec3, 3> av{a.frame.right, a.frame.up, a.frame.forward};
	const std::array<Vec3, 3> bv{b.frame.right, b.frame.up, b.frame.forward};
	const Vec3 offset = a.center - b.center;
	Pair result;
	result.reserve(15);
	const auto add = [&](Vec3 axis) {
		const double norm = length(axis);
		if (norm < 1.0e-7) {
			return;
		}
		axis = axis / norm;
		const auto extent = [&](const auto& directions, Vec3 half) {
			return std::fabs(dot(axis, directions[0])) * half.x + std::fabs(dot(axis, directions[1])) * half.y +
				std::fabs(dot(axis, directions[2])) * half.z;
		};
		result.push_back({axis, dot(offset, axis), extent(av, a.half) + extent(bv, b.half) + margin});
	};
	for (const auto& axis : av) {
		add(axis);
	}
	for (const auto& axis : bv) {
		add(axis);
	}
	for (const auto& left : av) {
		for (const auto& right : bv) {
			add(cross(left, right));
		}
	}
	return result;
}

inline bool intersects_origin(const Pair& pair)
{
	return std::all_of(pair.cbegin(), pair.cend(), [](const auto& axis) { return std::fabs(axis.separation) < axis.extent; });
}

struct Interval { double begin, end; };

inline std::optional<Interval> blocked_interval(const Pair& pair, Vec3 direction)
{
	Interval span{0.0, std::numeric_limits<double>::infinity()};
	for (const auto& axis : pair) {
		const double speed = dot(direction, axis.normal);
		if (std::fabs(speed) < 1.0e-9) {
			if (std::fabs(axis.separation) >= axis.extent) {
				return std::nullopt;
			}
			continue;
		}
		const double a = (-axis.extent - axis.separation) / speed;
		const double b = (axis.extent - axis.separation) / speed;
		span.begin = std::max(span.begin, std::min(a, b));
		span.end = std::min(span.end, std::max(a, b));
		if (span.begin >= span.end) {
			return std::nullopt;
		}
	}
	return span;
}

} // namespace clearance_detail

// Return one translation for the complete moving assembly. Only search when
// its restored hull envelopes overlap. Each candidate exits the union of
// obstructed intervals, so a second ship cannot trap the translated group.
inline Vec3 clearance_translation(const std::vector<ClearanceHull>& moving,
	const std::vector<ClearanceHull>& blockers, double margin)
{
	using namespace clearance_detail;
	std::vector<Pair> pairs;
	std::vector<Vec3> directions;
	for (const auto& a : moving) {
		for (const auto& b : blockers) {
			auto pair = separating_axes(a, b, margin);
			if (intersects_origin(pair)) {
				for (const auto& axis : pair) {
					const auto same_direction = [&](Vec3 existing) { return std::fabs(dot(existing, axis.normal)) > 1.0 - 1.0e-7; };
					if (std::none_of(directions.cbegin(), directions.cend(), same_direction)) {
						directions.push_back(axis.normal);
					}
				}
			}
			pairs.emplace_back(std::move(pair));
		}
	}
	if (directions.empty()) {
		return {};
	}
	const double slop = std::max(0.01, margin * 0.125);
	const auto clear_distance = [&](Vec3 direction) {
		std::vector<Interval> blocked;
		blocked.reserve(pairs.size());
		for (const auto& pair : pairs) {
			if (const auto span = blocked_interval(pair, direction)) {
				blocked.push_back(*span);
			}
		}
		std::sort(blocked.begin(), blocked.end(), [](auto a, auto b) { return a.begin < b.begin; });
		double distance = 0.0;
		for (const auto span : blocked) {
			if (span.begin > distance) {
				break;
			}
			if (span.end >= distance) {
				distance = span.end + slop;
			}
		}
		return distance;
	};
	double best = std::numeric_limits<double>::infinity();
	Vec3 translation;
	for (const auto normal : directions) {
		for (const auto direction : {normal, -normal}) {
			const double distance = clear_distance(direction);
			if (distance < best) {
				best = distance;
				translation = direction * distance;
			}
		}
	}
	return translation;
}

} // namespace alcubierre

#endif
