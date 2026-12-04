#ifndef ALCUBIERRE_METRIC_H
#define ALCUBIERRE_METRIC_H

// Alcubierre shift metric with a prescribed bubble trajectory. The contract is
// tools/alcubierre/MODEL.md; section numbers in comments refer to it.
// Header-only, double precision, no engine includes. Lengths in engine units,
// time in seconds, dimensionless covariant spatial photon/particle momentum p.

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace alcubierre {

constexpr double kGameLightSpeed = 2000.0;
constexpr double kDefaultBetaPeak = 2.0;
constexpr double kDepartureLeadTime = 1.4;
constexpr double kHistoryWindow = 10.0;

// Samples of the static metric buffer's history that the lens reads (MODEL.md section 13.4): kBufferHistory ages from 0 to the
// history window, the first kBufferFine of them equally spaced up to a split age that follows the matched flow and the rest from
// the split to the window. The lens shader's ALC_BUFFER_HISTORY and ALC_BUFFER_FINE are the same numbers (uniforms.cpp asserts it).
constexpr int kBufferHistory = 32;
constexpr int kBufferFine = 20;
constexpr double kBufferDenseStep = 0.05;
constexpr int kBufferDenseSamples = static_cast<int>(kHistoryWindow / kBufferDenseStep + 0.5) + 1;

// Number of RK4 steps the particle integrators of the mechanics have taken (a test counter: the engine reads the difference over
// a frame when ALCUBIERRE_COUNTERS is set). It counts per thread, the mechanics run on the main thread, so steps that worker
// threads take at the same time do not move it.
inline thread_local unsigned long long g_particle_steps = 0;

struct Vec3 {
	double x = 0, y = 0, z = 0;
};

inline Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(Vec3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
inline Vec3 operator*(double s, Vec3 a) { return {a.x * s, a.y * s, a.z * s}; }
inline Vec3 operator/(Vec3 a, double s) { return {a.x / s, a.y / s, a.z / s}; }
inline Vec3 operator-(Vec3 a) { return {-a.x, -a.y, -a.z}; }
inline Vec3& operator+=(Vec3& a, Vec3 b) { a = a + b; return a; }
inline Vec3& operator-=(Vec3& a, Vec3 b) { a = a - b; return a; }
inline double dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(Vec3 a, Vec3 b)
{
	return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline double length(Vec3 a) { return std::sqrt(dot(a, a)); }
inline Vec3 normalized(Vec3 a)
{
	const double l = length(a);
	return l > 0.0 ? a / l : Vec3{0, 0, 1};
}

// Orthonormal frame; forward is the transit heading.
struct Frame {
	Vec3 right{1, 0, 0};
	Vec3 up{0, 1, 0};
	Vec3 forward{0, 0, 1};
};

inline Vec3 to_world(const Frame& f, Vec3 body) { return f.right * body.x + f.up * body.y + f.forward * body.z; }
inline Vec3 to_body(const Frame& f, Vec3 world) { return {dot(world, f.right), dot(world, f.up), dot(world, f.forward)}; }

enum class ShapeKind { CompactPoly, Tanh };

struct Shape {
	ShapeKind kind = ShapeKind::CompactPoly;
	double radius = 1;
	double sigma = 8; // Tanh only, in units of 1/radius

	// Radius below which the field is treated as exactly flat (f = 1).
	double inner() const
	{
		return kind == ShapeKind::CompactPoly ? 0.86 * radius : std::max(0.0, radius * (1.0 - 6.0 / sigma));
	}
	// Radius above which the field is treated as exactly zero.
	double outer() const
	{
		return kind == ShapeKind::CompactPoly ? 1.14 * radius : radius * (1.0 + 6.0 / sigma);
	}
};

inline double shape_f(const Shape& s, double r)
{
	if (s.kind == ShapeKind::CompactPoly) {
		const double a = s.inner(), b = s.outer();
		if (r <= a) return 1.0;
		if (r >= b) return 0.0;
		const double q = (r - a) / (b - a);
		return 1.0 - q * q * q * (10.0 + q * (-15.0 + 6.0 * q));
	}
	const double k = s.sigma / s.radius;
	return (std::tanh(k * (r + s.radius)) - std::tanh(k * (r - s.radius))) / (2.0 * std::tanh(k * s.radius));
}

inline double shape_df(const Shape& s, double r)
{
	if (s.kind == ShapeKind::CompactPoly) {
		const double a = s.inner(), b = s.outer();
		if (r <= a || r >= b) return 0.0;
		const double q = (r - a) / (b - a);
		const double om = 1.0 - q;
		return -30.0 * q * q * om * om / (b - a);
	}
	const double k = s.sigma / s.radius;
	const double ta = std::tanh(k * (r + s.radius)), tb = std::tanh(k * (r - s.radius));
	return k * ((1.0 - ta * ta) - (1.0 - tb * tb)) / (2.0 * std::tanh(k * s.radius));
}

inline double shape_d2f(const Shape& s, double r)
{
	if (s.kind == ShapeKind::CompactPoly) {
		const double a = s.inner(), b = s.outer();
		if (r <= a || r >= b) return 0.0;
		const double q = (r - a) / (b - a);
		return -60.0 * q * (1.0 - q) * (1.0 - 2.0 * q) / ((b - a) * (b - a));
	}
	const double k = s.sigma / s.radius;
	const double ta = std::tanh(k * (r + s.radius)), tb = std::tanh(k * (r - s.radius));
	return -k * k * (ta * (1.0 - ta * ta) - tb * (1.0 - tb * tb)) / std::tanh(k * s.radius);
}

// Section 4 smooth profile.
inline double speed_fraction(double u)
{
	u = std::clamp(u, 0.0, 1.0);
	return u * u * u * (10.0 + u * (-15.0 + 6.0 * u));
}

inline double departure_fraction(double u)
{
	u = std::clamp(u, 0.0, 1.0);
	const double u2 = u * u;
	return u2 * u2 * (5.0 + u * (-6.0 + 2.0 * u));
}

// d s / d u
inline double speed_fraction_rate(double u)
{
	u = std::clamp(u, 0.0, 1.0);
	const double om = 1.0 - u;
	return 30.0 * u * u * om * om;
}

// Place a light body at the moving heavy body's sampled contact. After the
// hit, keep only the part of the remaining translation that closes its contact
// plane; tangential motion and retreat must not drag the light body along.
inline Vec3 moving_hull_contact_anchor(Vec3 start, Vec3 end, Vec3 normal, double fraction)
{
	const auto hit = start + (end - start) * std::clamp(fraction, 0.0, 1.0);
	return hit + normal * std::max(0.0, dot(end - hit, normal));
}

// Sample an object's stored chord at a shared frame fraction. A zero-length
// sweep has only its endpoint, regardless of the requested fraction.
inline float sweep_sample_portion(float frame_fraction, float object_prefix)
{
	return object_prefix > 0.0f ? std::clamp(frame_fraction / object_prefix, 0.0f, 1.0f) : 1.0f;
}

// Relative swept-sphere broad phase; the ordinary engine still decides if
// there is an actual model surface hit.
inline bool swept_hulls_may_touch(Vec3 start, Vec3 end, double radius)
{
	const Vec3 delta = end - start;
	const double n = dot(delta, delta);
	const double at = n > 0.0 ? std::clamp(-dot(start, delta) / n, 0.0, 1.0) : 0.0;
	const Vec3 closest = start + delta * at;
	return dot(closest, closest) <= radius * radius;
}

// Keep the existing manual-player corridor; hull contact is handled by the engine.
inline double manual_departure_seconds(double authored_seconds)
{
	return std::max(authored_seconds, 2.0 * 12000.0 / (kDefaultBetaPeak * kGameLightSpeed));
}

enum class Leg { Departure, Arrival, Steady };

struct Trajectory {
	Leg leg = Leg::Steady;
	Vec3 anchor;
	Vec3 heading{0, 0, 1};
	double start_time = 0;
	double lead_time = 0;
	double leg_time = 1;
	double peak_speed = 0;

	double leg_length() const { return leg == Leg::Steady ? 0.0 : peak_speed * leg_time * 0.5; }
};

inline Trajectory make_departure(Vec3 anchor, Vec3 heading, double t0, double leg_time,
	double beta_peak = kDefaultBetaPeak, double c = kGameLightSpeed, double lead_time = kDepartureLeadTime)
{
	Trajectory t;
	t.leg = Leg::Departure;
	t.anchor = anchor;
	t.heading = normalized(heading);
	t.start_time = t0;
	t.lead_time = lead_time;
	t.leg_time = leg_time;
	t.peak_speed = beta_peak * c;
	return t;
}

inline Trajectory make_arrival(Vec3 anchor, Vec3 heading, double t0, double leg_time,
	double beta_peak = kDefaultBetaPeak, double c = kGameLightSpeed)
{
	Trajectory t;
	t.leg = Leg::Arrival;
	t.anchor = anchor;
	t.heading = normalized(heading);
	t.start_time = t0;
	t.lead_time = 0;
	t.leg_time = leg_time;
	t.peak_speed = beta_peak * c;
	return t;
}

inline Trajectory make_steady(Vec3 origin, Vec3 heading, double speed)
{
	Trajectory t;
	t.leg = Leg::Steady;
	t.anchor = origin;
	t.heading = normalized(heading);
	t.start_time = 0;
	t.leg_time = 1;
	t.peak_speed = speed;
	return t;
}

// Signed distance along the heading from the anchor.
inline double center_offset(const Trajectory& tr, double t)
{
	const double L = tr.leg_length();
	switch (tr.leg) {
	case Leg::Steady:
		return tr.peak_speed * (t - tr.start_time);
	case Leg::Departure: {
		const double t1 = tr.start_time + tr.lead_time;
		if (t <= t1) return 0.0;
		const double u = (t - t1) / tr.leg_time;
		if (u <= 1.0) return L * departure_fraction(u);
		return L + tr.peak_speed * (t - t1 - tr.leg_time);
	}
	case Leg::Arrival: {
		const double u = (t - tr.start_time) / tr.leg_time;
		if (u < 0.0) return -L + tr.peak_speed * (t - tr.start_time);
		if (u <= 1.0) return L * (2.0 * u - departure_fraction(u) - 1.0);
		return 0.0;
	}
	}
	return 0.0;
}

inline Vec3 center(const Trajectory& tr, double t) { return tr.anchor + tr.heading * center_offset(tr, t); }

inline double speed(const Trajectory& tr, double t)
{
	switch (tr.leg) {
	case Leg::Steady:
		return tr.peak_speed;
	case Leg::Departure: {
		const double t1 = tr.start_time + tr.lead_time;
		if (t <= t1) return 0.0;
		const double u = (t - t1) / tr.leg_time;
		return u <= 1.0 ? tr.peak_speed * speed_fraction(u) : tr.peak_speed;
	}
	case Leg::Arrival: {
		const double u = (t - tr.start_time) / tr.leg_time;
		if (u < 0.0) return tr.peak_speed;
		return u <= 1.0 ? tr.peak_speed * (1.0 - speed_fraction(u)) : 0.0;
	}
	}
	return 0.0;
}

// Native narrow phase returns a spatial fraction on the sampled hull chord.
// Recover the field clock at that projection before integrating tide on the
// realized prefix, instead of treating field speed as constant.
inline double swept_contact_clock(const Trajectory& tr, Vec3 drift, double t0, double t1, double fraction)
{
	if (fraction <= 0.0 || t1 <= t0) return t0;
	if (fraction >= 1.0) return t1;
	const double offset = center_offset(tr, t0);
	const auto displacement = [&](double t) {
		return tr.heading * (center_offset(tr, t) - offset) + drift * (t - t0);
	};
	const auto chord = displacement(t1);
	const double length_sq = dot(chord, chord);
	if (length_sq <= 1.0e-12) return t0 + fraction * (t1 - t0);
	const double target = fraction * length_sq;
	double lower = t0, upper = t1;
	for (int i = 0; i < 32; ++i) {
		const double mid = lower + 0.5 * (upper - lower);
		if (dot(displacement(mid), chord) < target) {
			lower = mid;
		} else {
			upper = mid;
		}
	}
	return lower;
}

inline double acceleration(const Trajectory& tr, double t)
{
	switch (tr.leg) {
	case Leg::Steady:
		return 0.0;
	case Leg::Departure: {
		const double u = (t - tr.start_time - tr.lead_time) / tr.leg_time;
		return (u > 0.0 && u < 1.0) ? tr.peak_speed * speed_fraction_rate(u) / tr.leg_time : 0.0;
	}
	case Leg::Arrival: {
		const double u = (t - tr.start_time) / tr.leg_time;
		return (u > 0.0 && u < 1.0) ? -tr.peak_speed * speed_fraction_rate(u) / tr.leg_time : 0.0;
	}
	}
	return 0.0;
}

// First time the carried centre reaches the open interior of a moving buffer.
// The defender endpoints are in the field's frame and interpolate linearly.
// Keep subdividing when the trajectory could bend materially away from its
// chord: the quintic speed profile has |acceleration| <= 1.875 * peak / leg.
// The caller can reject geometric contact while the brace is weak and accept
// a later point within the same crossing. Returns a negative time on a miss.
template <typename CanIntercept>
inline double buffer_intercept_time(const Trajectory& tr, Vec3 defender_begin, Vec3 defender_end,
	double t0, double t1, double radius, CanIntercept can_intercept)
{
	if (!(t1 > t0) || !(radius > 0.0)) {
		return -1.0;
	}
	const auto relative = [&](double t) {
		const double u = (t - t0) / (t1 - t0);
		return center(tr, t) - (defender_begin + (defender_end - defender_begin) * u);
	};
	const double flex_start = tr.start_time + (tr.leg == Leg::Departure ? tr.lead_time : 0.0);
	const auto acceleration_bound = [&](double from, double to) {
		if (tr.leg == Leg::Steady) {
			return 0.0;
		}
		// The speed derivative is symmetric and peaks at the midpoint,
		// so this is a bound even on a clipped, terminal interval.
		const double peak_at = std::clamp(flex_start + tr.leg_time * 0.5, from, to);
		return std::fabs(acceleration(tr, peak_at));
	};
	const double radius_sq = radius * radius;
	const auto search = [&](const auto& self, double lo, double hi, Vec3 a, Vec3 b, int depth) -> double {
		const Vec3 segment = b - a;
		const double segment_sq = dot(segment, segment);
		const double closest = segment_sq > 0.0 ? std::clamp(-dot(a, segment) / segment_sq, 0.0, 1.0) : 0.0;
		const Vec3 nearestPoint = a + segment * closest;
		const double span = hi - lo;
		const double bend = acceleration_bound(lo, hi) * span * span / 8.0;
		if (dot(nearestPoint, nearestPoint) >= (radius + bend) * (radius + bend)) {
			return -1.0;
		}
		const auto split = [&]() {
			const double mid = lo + 0.5 * span;
			const auto p = relative(mid);
			const double left = self(self, lo, mid, a, p, depth + 1);
			return left >= 0.0 ? left : self(self, mid, hi, p, b, depth + 1);
		};
		if (bend > std::max(1.0e-4, radius * 1.0e-3) && depth < 12) {
			return split();
		}

		// Start with a point actually inside, then find entry on the analytic path.
		const auto inside = [&](double t) {
			const auto x = relative(t);
			return dot(x, x) < radius_sq;
		};
		double witness = lo + span * closest;
		if (inside(lo)) {
			witness = lo;
		} else if (!inside(witness)) {
			witness = inside(hi) ? hi : lo + 0.5 * span;
			if (!inside(witness)) {
				// Near a tangent the actual path can dip inside even
				// where the closest point of its chord stays outside.
				return bend > 1.0e-8 && depth < 12 ? split() : -1.0;
			}
		}
		const auto boundary = [&](double outside, double interior) {
			for (int n = 0; n < 18; ++n) {
				const double mid = outside + (interior - outside) * 0.5;
				if (inside(mid)) {
					interior = mid;
				} else {
					outside = mid;
				}
			}
			return interior;
		};
		const double entry = witness == lo ? lo : boundary(lo, witness);
		if (can_intercept(entry)) {
			return entry;
		}
		const double exit = inside(hi) ? hi : boundary(hi, witness);
		// Strength is sampled only inside the buffer and can vary with the
		// contemporaneous brace ramp and load from any other transit.
		double last = entry;
		for (int i = 1; i <= 4; ++i) {
			double next = entry + (exit - entry) * (i / 4.0);
			if (next > last && inside(next) && can_intercept(next)) {
				for (int j = 0; j < 6; ++j) {
					const double mid = last + 0.5 * (next - last);
					if (can_intercept(mid)) {
						next = mid;
					} else {
						last = mid;
					}
				}
				return next;
			}
			last = next;
		}
		return -1.0;
	};
	return search(search, t0, t1, relative(t0), relative(t1), 0);
}

struct Field {
	Trajectory trajectory;
	Shape shape;
	double c = kGameLightSpeed;
};

inline Vec3 shift(const Field& f, double t, Vec3 x)
{
	const double r = length(x - center(f.trajectory, t));
	return f.trajectory.heading * (speed(f.trajectory, t) * shape_f(f.shape, r));
}

inline double hamiltonian(const Field& f, double t, Vec3 x, Vec3 p, double mu)
{
	return dot(shift(f, t, x), p) + f.c * std::sqrt(dot(p, p) + mu);
}

inline void derivatives(const Field& f, double t, Vec3 x, Vec3 p, double mu, Vec3& dxdt, Vec3& dpdt)
{
	const Vec3 rel = x - center(f.trajectory, t);
	const double r = length(rel);
	const double vs = speed(f.trajectory, t);
	const Vec3 h = f.trajectory.heading;
	const double root = std::sqrt(dot(p, p) + mu);
	dxdt = h * (vs * shape_f(f.shape, r)) + p * (root > 0.0 ? f.c / root : 0.0);
	if (r > 1e-12) {
		dpdt = rel * (-dot(h, p) * vs * shape_df(f.shape, r) / r);
	} else {
		dpdt = Vec3{};
	}
}

// Energy measured by an observer with coordinate velocity w, in the units of H (section 5).
inline double observer_energy(const Field& f, double t, Vec3 x, Vec3 p, double mu, Vec3 w)
{
	const Vec3 rel_v = w - shift(f, t, x);
	const double b2 = std::min(dot(rel_v, rel_v) / (f.c * f.c), 1.0 - 1e-12);
	const double gamma = 1.0 / std::sqrt(1.0 - b2);
	return gamma * (f.c * std::sqrt(dot(p, p) + mu) - dot(p, rel_v));
}

struct Hull {
	Frame frame;
	Vec3 semi_axes{1, 1, 1};
};

enum class RayClass { Sky, Hull, Horizon };

struct TraceOptions {
	double history = kHistoryWindow;
	double wall_step = 0.02;
	int max_steps = 200000;
};

struct RayResult {
	RayClass cls = RayClass::Sky;
	double t_emit = 0;
	Vec3 x_emit;
	Vec3 body_point;
	Vec3 sky_dir;
	double g = 1;
	int wall_steps = 0;
	int wall_crossings = 0;
};

namespace detail {

enum class Phase { Exterior, Wall, Interior };

struct Ray {
	double t = 0;
	Vec3 x;
	Vec3 p;
};

inline void rk4_step(const Field& f, double mu, Ray& s, double h)
{
	Vec3 k1x, k1p, k2x, k2p, k3x, k3p, k4x, k4p;
	derivatives(f, s.t, s.x, s.p, mu, k1x, k1p);
	derivatives(f, s.t + 0.5 * h, s.x + k1x * (0.5 * h), s.p + k1p * (0.5 * h), mu, k2x, k2p);
	derivatives(f, s.t + 0.5 * h, s.x + k2x * (0.5 * h), s.p + k2p * (0.5 * h), mu, k3x, k3p);
	derivatives(f, s.t + h, s.x + k3x * h, s.p + k3p * h, mu, k4x, k4p);
	s.x = s.x + (k1x + k2x * 2.0 + k3x * 2.0 + k4x) * (h / 6.0);
	s.p = s.p + (k1p + k2p * 2.0 + k3p * 2.0 + k4p) * (h / 6.0);
	s.t += h;
}

inline double relative_radius(const Field& f, const Ray& s) { return length(s.x - center(f.trajectory, s.t)); }

// Latest tau in [t_min, s.t] at which a straight unit-speed ray (travelling along p_hat, traced
// backward) is on the sphere of radius r_out around the bubble centre. Returns false if none.
inline bool find_exterior_entry(const Field& f, const Ray& s, double t_min, double& t_enter)
{
	const double c = f.c;
	const double r_out = f.shape.outer();
	const double vmax = std::fabs(f.trajectory.peak_speed);
	const double floor_step = 0.01 * r_out / (c + vmax);
	const Vec3 dir = normalized(s.p);
	double tau = s.t;
	double g = relative_radius(f, s) - r_out;
	if (g <= 0.0) {
		t_enter = s.t;
		return true;
	}
	while (tau > t_min) {
		const double step = std::max(g / (c + vmax), floor_step);
		const double next = std::max(tau - step, t_min);
		const Vec3 xn = s.x - dir * (c * (s.t - next));
		const double gn = length(xn - center(f.trajectory, next)) - r_out;
		if (gn <= 0.0) {
			double hi = tau, lo = next;
			for (int i = 0; i < 60; ++i) {
				const double mid = 0.5 * (hi + lo);
				const Vec3 xm = s.x - dir * (c * (s.t - mid));
				if (length(xm - center(f.trajectory, mid)) - r_out > 0.0) {
					hi = mid;
				} else {
					lo = mid;
				}
			}
			t_enter = hi;
			return true;
		}
		tau = next;
		g = gn;
	}
	return false;
}

// Advance a wall ray backward by a step h < 0 of at most |h|, stopping at the first boundary
// crossing. Returns 0 inside the wall, +1 left outward, -1 left inward.
inline int wall_step(const Field& f, Ray& s, double h)
{
	const double r_in = f.shape.inner(), r_out = f.shape.outer();
	Ray trial = s;
	rk4_step(f, 0.0, trial, h);
	const double r = relative_radius(f, trial);
	if (r > r_in && r < r_out) {
		s = trial;
		return 0;
	}
	const int side = r >= r_out ? 1 : -1;
	const double target = side > 0 ? r_out : r_in;
	double lo = 0.0, hi = 1.0; // fraction of the step
	for (int i = 0; i < 40; ++i) {
		const double mid = 0.5 * (lo + hi);
		Ray probe = s;
		rk4_step(f, 0.0, probe, h * mid);
		const double rm = relative_radius(f, probe);
		const bool beyond = side > 0 ? rm >= target : rm <= target;
		if (beyond) {
			hi = mid;
		} else {
			lo = mid;
		}
	}
	rk4_step(f, 0.0, s, h * hi);
	return side;
}

inline void finish_escaped(RayResult& res, const Ray& s, RayClass cls)
{
	res.cls = cls;
	res.t_emit = s.t;
	res.x_emit = s.x;
	const double pm = length(s.p);
	res.sky_dir = -normalized(s.p);
	res.g = pm > 0.0 ? 1.0 / pm : 1.0;
}

struct Entry {
	bool reached = false;
	double t = 0;
	Vec3 q;     // position relative to bubble centre at entry
	Vec3 p;     // momentum (constant through the interior)
};

// Shared tracer. When entry is non-null the trace stops at the first arrival in the flat
// interior and reports it, with no hull test.
inline RayResult trace_core(const Field& f, const Hull* hull, double t_obs, Vec3 x_obs, Vec3 view_dir,
	const TraceOptions& opt, Entry* entry)
{
	const double c = f.c;
	const double r_in = f.shape.inner(), r_out = f.shape.outer();
	const double t_min = t_obs - opt.history;
	RayResult res;
	Ray s;
	s.t = t_obs;
	s.x = x_obs;
	s.p = normalized(view_dir) * -1.0;

	const double r0 = relative_radius(f, s);
	Phase phase = r0 >= r_out ? Phase::Exterior : (r0 <= r_in ? Phase::Interior : Phase::Wall);
	int total_steps = 0;

	for (int guard = 0; guard < 512; ++guard) {
		if (phase == Phase::Exterior) {
			double t_enter = 0;
			if (!find_exterior_entry(f, s, t_min, t_enter)) {
				const Vec3 dir = normalized(s.p);
				s.x = s.x - dir * (c * (s.t - t_min));
				s.t = t_min;
				finish_escaped(res, s, RayClass::Sky);
				return res;
			}
			const Vec3 dir = normalized(s.p);
			s.x = s.x - dir * (c * (s.t - t_enter));
			s.t = t_enter;
			phase = Phase::Wall;
		} else if (phase == Phase::Wall) {
			bool left = false;
			while (!left) {
				if (s.t <= t_min || total_steps >= opt.max_steps) {
					finish_escaped(res, s, RayClass::Horizon);
					return res;
				}
				const double dt = opt.wall_step * (r_out - r_in) / (c + std::fabs(speed(f.trajectory, s.t)));
				const double h = -std::min(dt, s.t - t_min);
				++res.wall_steps;
				++total_steps;
				const int side = wall_step(f, s, h);
				if (side != 0) {
					++res.wall_crossings;
					phase = side > 0 ? Phase::Exterior : Phase::Interior;
					left = true;
				}
			}
		} else {
			const Vec3 center_now = center(f.trajectory, s.t);
			const Vec3 q = s.x - center_now;
			const Vec3 dir = normalized(s.p);
			if (entry) {
				entry->reached = true;
				entry->t = s.t;
				entry->q = q;
				entry->p = s.p;
				return res;
			}
			const double max_s = (s.t - t_min) * c;
			if (hull) {
				const Vec3 qb = to_body(hull->frame, q), pb = to_body(hull->frame, dir);
				const Vec3 Q{qb.x / hull->semi_axes.x, qb.y / hull->semi_axes.y, qb.z / hull->semi_axes.z};
				const Vec3 P{pb.x / hull->semi_axes.x, pb.y / hull->semi_axes.y, pb.z / hull->semi_axes.z};
				const double A = dot(P, P), B = -2.0 * dot(Q, P), C = dot(Q, Q) - 1.0;
				const double disc = B * B - 4.0 * A * C;
				if (C > 0.0 && disc >= 0.0 && A > 0.0) {
					const double s1 = (-B - std::sqrt(disc)) / (2.0 * A);
					if (s1 >= 0.0 && s1 <= max_s) {
						const Vec3 hit_q = q - dir * s1;
						res.cls = RayClass::Hull;
						res.t_emit = s.t - s1 / c;
						res.x_emit = center(f.trajectory, res.t_emit) + hit_q;
						res.body_point = to_body(hull->frame, hit_q);
						const double pm = length(s.p);
						res.g = pm > 0.0 ? 1.0 / pm : 1.0;
						return res;
					}
				}
			}
			const double qd = dot(q, dir);
			const double disc = qd * qd - (dot(q, q) - r_in * r_in);
			const double s_exit = qd + std::sqrt(std::max(disc, 0.0));
			if (s_exit > max_s) {
				s.x = s.x - dir * max_s;
				s.t = t_min;
				finish_escaped(res, s, RayClass::Horizon);
				return res;
			}
			s.t -= s_exit / c;
			s.x = center(f.trajectory, s.t) + (q - dir * s_exit);
			phase = Phase::Wall;
		}
	}
	finish_escaped(res, s, RayClass::Horizon);
	return res;
}

} // namespace detail

inline RayResult trace_backward(const Field& f, const Hull* hull, double t_obs, Vec3 x_obs, Vec3 view_dir,
	const TraceOptions& opt = {})
{
	return detail::trace_core(f, hull, t_obs, x_obs, view_dir, opt, nullptr);
}

struct ImageSolution {
	bool found = false;
	Vec3 view_dir;
	double t_emit = 0;
	double g = 1;
	double apparent_distance = 0;
	double miss = 0;
	int iterations = 0;
};

namespace detail {

struct ImageEval {
	bool entered = false;
	bool valid = false;
	Vec3 miss;
	double t_emit = 0;
	double g = 1;
};

inline ImageEval eval_image(const Field& f, const Vec3& y_rel, double t_obs, Vec3 x_obs, Vec3 d,
	const TraceOptions& opt)
{
	ImageEval e;
	Entry en;
	trace_core(f, nullptr, t_obs, x_obs, d, opt, &en);
	if (!en.reached) return e;
	e.entered = true;
	const Vec3 n = normalized(en.p) * -1.0;
	const Vec3 delta = y_rel - en.q;
	const double along = dot(delta, n);
	e.miss = delta - n * along;
	e.t_emit = en.t - along / f.c;
	const double pm = length(en.p);
	e.g = pm > 0.0 ? 1.0 / pm : 1.0;
	e.valid = along > 0.0 && e.t_emit >= t_obs - opt.history;
	return e;
}

inline void tangent_basis(Vec3 d, Vec3& e1, Vec3& e2)
{
	const Vec3 helper = std::fabs(d.y) < 0.9 ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
	e1 = normalized(cross(helper, d));
	e2 = cross(d, e1);
}

} // namespace detail

namespace detail {

struct Jacobian2 {
	Vec3 j1, j2;
	double a11 = 0, a12 = 0, a22 = 0, det = 0;
	bool ok = false;
};

inline Jacobian2 image_jacobian(const Field& f, const Vec3& y_rel, double t_obs, Vec3 x_obs, Vec3 d0, Vec3 e1, Vec3 e2,
	double u1, double u2, const ImageEval& at, const TraceOptions& opt)
{
	const double eps = 1e-4;
	Jacobian2 j;
	const ImageEval a = eval_image(f, y_rel, t_obs, x_obs, normalized(d0 + e1 * (u1 + eps) + e2 * u2), opt);
	const ImageEval b = eval_image(f, y_rel, t_obs, x_obs, normalized(d0 + e1 * u1 + e2 * (u2 + eps)), opt);
	if (!a.entered || !b.entered) return j;
	j.j1 = (a.miss - at.miss) / eps;
	j.j2 = (b.miss - at.miss) / eps;
	j.a11 = dot(j.j1, j.j1);
	j.a12 = dot(j.j1, j.j2);
	j.a22 = dot(j.j2, j.j2);
	j.det = j.a11 * j.a22 - j.a12 * j.a12;
	j.ok = std::fabs(j.det) > 1e-30;
	return j;
}

} // namespace detail

// View direction whose backward ray reaches body point y (relative to the bubble centre).
// Gauss-Newton on the analytic interior miss; the finite-difference Jacobian is reused
// until the residual stops falling quickly.
inline ImageSolution solve_image(const Field& f, const Frame& body, double t_obs, Vec3 x_obs, Vec3 y,
	Vec3 seed_dir, const TraceOptions& opt = {})
{
	using namespace detail;
	ImageSolution out;
	const Vec3 y_rel = to_world(body, y);
	const Vec3 d0 = normalized(seed_dir);
	Vec3 e1, e2;
	tangent_basis(d0, e1, e2);
	const double tol = 1e-4 * f.shape.radius;

	double u1 = 0, u2 = 0;
	ImageEval cur = eval_image(f, y_rel, t_obs, x_obs, d0, opt);
	if (!cur.entered) return out;
	double cur_norm = length(cur.miss);
	Jacobian2 jac;
	bool jac_fresh = false;
	int it = 0;
	for (; it < 40 && cur_norm >= tol; ++it) {
		if (!jac.ok) {
			jac = image_jacobian(f, y_rel, t_obs, x_obs, d0, e1, e2, u1, u2, cur, opt);
			jac_fresh = true;
			if (!jac.ok) break;
		}
		const double b1 = -dot(jac.j1, cur.miss), b2 = -dot(jac.j2, cur.miss);
		const double du1 = (b1 * jac.a22 - b2 * jac.a12) / jac.det;
		const double du2 = (jac.a11 * b2 - jac.a12 * b1) / jac.det;
		double scale = 1.0;
		bool improved = false;
		double previous_norm = cur_norm;
		for (int bt = 0; bt < 8; ++bt) {
			const double n1 = u1 + du1 * scale, n2 = u2 + du2 * scale;
			const ImageEval trial = eval_image(f, y_rel, t_obs, x_obs, normalized(d0 + e1 * n1 + e2 * n2), opt);
			if (trial.entered && length(trial.miss) < cur_norm) {
				u1 = n1;
				u2 = n2;
				cur = trial;
				cur_norm = length(trial.miss);
				improved = true;
				break;
			}
			scale *= 0.5;
		}
		if (!improved) {
			if (jac_fresh) break;
			jac.ok = false;
			continue;
		}
		jac_fresh = false;
		if (cur_norm > 0.4 * previous_norm) jac.ok = false;
	}
	out.iterations = it;
	out.miss = cur_norm;
	out.view_dir = normalized(d0 + e1 * u1 + e2 * u2);
	out.t_emit = cur.t_emit;
	out.g = cur.g;
	out.apparent_distance = f.c * (t_obs - cur.t_emit);
	out.found = cur.valid && cur_norm < tol;
	return out;
}

namespace detail {

// Latest emission time at which light from the body point at its flat-space retarded position
// can reach x_obs at t_obs. Returns false if none within the history window.
inline double retarded_gap(const Field& f, const Vec3& y_rel, double t_obs, Vec3 x_obs, double t)
{
	return length(x_obs - (center(f.trajectory, t) + y_rel)) - f.c * (t_obs - t);
}

inline bool flat_retarded_time(const Field& f, const Vec3& y_rel, double t_obs, Vec3 x_obs, double history,
	double& t_e)
{
	const double c = f.c;
	const double vmax = std::fabs(f.trajectory.peak_speed);
	const double t_min = t_obs - history;
	double tau = t_obs;
	double g = retarded_gap(f, y_rel, t_obs, x_obs, tau);
	if (g <= 0.0) {
		t_e = t_obs;
		return true;
	}
	const double floor_step = 1e-4;
	while (tau > t_min) {
		const double next = std::max(tau - std::max(g / (c + vmax), floor_step), t_min);
		const double gn = retarded_gap(f, y_rel, t_obs, x_obs, next);
		if (gn <= 0.0) {
			double hi = tau, lo = next;
			for (int i = 0; i < 60; ++i) {
				const double mid = 0.5 * (hi + lo);
				if (retarded_gap(f, y_rel, t_obs, x_obs, mid) > 0.0) {
					hi = mid;
				} else {
					lo = mid;
				}
			}
			t_e = hi;
			return true;
		}
		tau = next;
		g = gn;
	}
	return false;
}

} // namespace detail

namespace detail {
inline bool later_emission(const ImageSolution& a, const ImageSolution& b) { return a.t_emit > b.t_emit; }
}

inline std::vector<ImageSolution> solve_images(const Field& f, const Frame& body, double t_obs, Vec3 x_obs, Vec3 y,
	const Vec3* previous_dir, int max_images = 2, const TraceOptions& opt = {})
{
	using namespace detail;
	std::vector<ImageSolution> out;
	std::vector<Vec3> seeds;
	const Vec3 y_rel = to_world(body, y);
	if (previous_dir) seeds.push_back(normalized(*previous_dir));
	Vec3 flat_dir{0, 0, 1};
	bool have_flat = false;
	double t_e = 0;
	if (flat_retarded_time(f, y_rel, t_obs, x_obs, opt.history, t_e)) {
		flat_dir = normalized(center(f.trajectory, t_e) + y_rel - x_obs);
		seeds.push_back(flat_dir);
		have_flat = true;
	}
	const Vec3 base = previous_dir ? normalized(*previous_dir) : flat_dir;
	if (previous_dir || have_flat) {
		const Vec3 offset = x_obs - center(f.trajectory, t_obs);
		Vec3 n = cross(f.trajectory.heading, offset);
		if (length(n) < 1e-9 * std::max(1.0, length(offset))) {
			Vec3 e1, e2;
			tangent_basis(f.trajectory.heading, e1, e2);
			n = e1;
		}
		n = normalized(n);
		seeds.push_back(base - n * (2.0 * dot(base, n)));
	}
	for (const Vec3& seed : seeds) {
		ImageSolution sol = solve_image(f, body, t_obs, x_obs, y, seed, opt);
		if (!sol.found) continue;
		bool duplicate = false;
		for (const ImageSolution& other : out) {
			const double cs = std::clamp(dot(other.view_dir, sol.view_dir), -1.0, 1.0);
			if (std::acos(cs) < 1e-4) {
				duplicate = true;
				break;
			}
		}
		if (!duplicate) out.push_back(sol);
	}
	std::sort(out.begin(), out.end(), detail::later_emission);
	if (static_cast<int>(out.size()) > max_images) out.resize(static_cast<size_t>(max_images));
	return out;
}

// Primary image of a body point for rendering: the warm-started solution if it still converges,
// otherwise the latest-emission image among the section 6 seeds. found == false means no root.
inline ImageSolution solve_primary_image(const Field& f, const Frame& body, double t_obs, Vec3 x_obs, Vec3 y,
	const Vec3* previous_dir, const TraceOptions& opt = {})
{
	if (previous_dir) {
		const ImageSolution warm = solve_image(f, body, t_obs, x_obs, y, *previous_dir, opt);
		if (warm.found) return warm;
	}
	const std::vector<ImageSolution> all = solve_images(f, body, t_obs, x_obs, y, previous_dir, 2, opt);
	return all.empty() ? ImageSolution{} : all.front();
}

// Timelike (mu = 1) integration of a particle from t0 to t1; p is the Eulerian gamma*v/c.
inline void integrate_particle(const Field& f, double t0, double t1, Vec3& x, Vec3& p, double wall_step_factor = 0.02)
{
	const double c = f.c;
	const double r_in = f.shape.inner(), r_out = f.shape.outer();
	const double vp = std::fabs(f.trajectory.peak_speed);
	detail::Ray s;
	s.t = t0;
	s.x = x;
	s.p = p;
	int guard = 0;
	while (s.t < t1 && guard++ < 1000000) {
		const double rem = t1 - s.t;
		const double r = detail::relative_radius(f, s);
		const double root = std::sqrt(dot(s.p, s.p) + 1.0);
		const Vec3 vel = s.p * (c / root);
		if (r > r_out) {
			const double safe = (r - r_out) / (c + vp);
			if (safe >= rem) {
				s.x = s.x + vel * rem;
				s.t = t1;
				break;
			}
			if (safe > 1e-9) {
				s.x = s.x + vel * safe;
				s.t += safe;
				continue;
			}
		} else if (r < r_in) {
			const double safe = (r_in - r) / c;
			const Vec3 dx_s = center(f.trajectory, s.t + std::min(rem, safe)) - center(f.trajectory, s.t);
			if (safe >= rem) {
				s.x = s.x + dx_s + vel * rem;
				s.t = t1;
				break;
			}
			if (safe > 1e-9) {
				s.x = s.x + dx_s + vel * safe;
				s.t += safe;
				continue;
			}
		}
		const double dt = std::min(rem, wall_step_factor * (r_out - r_in) / (c + std::fabs(speed(f.trajectory, s.t)) +
			length(vel)));
		detail::rk4_step(f, 1.0, s, dt);
		++g_particle_steps;
	}
	x = s.x;
	p = s.p;
}

// Section 7: Gaussian-band spectral reconstruction, closed form.
namespace detail {

constexpr double kBandCenter[3] = {1.0 / 0.610, 1.0 / 0.545, 1.0 / 0.465};
constexpr double kBandWidth = 0.12;

inline std::array<double, 9> raw_matrix(double g)
{
	std::array<double, 9> m{};
	const double s = kBandWidth;
	for (int k = 0; k < 3; ++k) {
		for (int j = 0; j < 3; ++j) {
			const double var = g * g * s * s + s * s;
			const double d = g * kBandCenter[j] - kBandCenter[k];
			m[k * 3 + j] = g * g * g * (g * s) * s / std::sqrt(var) * std::exp(-d * d / (2.0 * var));
		}
	}
	return m;
}

inline std::array<double, 9> invert3(const std::array<double, 9>& a)
{
	const double c00 = a[4] * a[8] - a[5] * a[7];
	const double c01 = a[5] * a[6] - a[3] * a[8];
	const double c02 = a[3] * a[7] - a[4] * a[6];
	const double det = a[0] * c00 + a[1] * c01 + a[2] * c02;
	const double id = 1.0 / det;
	return {c00 * id, (a[2] * a[7] - a[1] * a[8]) * id, (a[1] * a[5] - a[2] * a[4]) * id,
		c01 * id, (a[0] * a[8] - a[2] * a[6]) * id, (a[2] * a[3] - a[0] * a[5]) * id,
		c02 * id, (a[1] * a[6] - a[0] * a[7]) * id, (a[0] * a[4] - a[1] * a[3]) * id};
}

inline const std::array<double, 9>& identity_inverse()
{
	static const std::array<double, 9> inv = invert3(raw_matrix(1.0));
	return inv;
}

} // namespace detail

inline std::array<double, 9> spectral_matrix(double g)
{
	g = std::clamp(g, 1.0 / 64.0, 64.0);
	const auto raw = detail::raw_matrix(g);
	const auto& inv = detail::identity_inverse();
	std::array<double, 9> m{};
	for (int r = 0; r < 3; ++r) {
		for (int c = 0; c < 3; ++c) {
			m[r * 3 + c] = raw[r * 3 + 0] * inv[0 * 3 + c] + raw[r * 3 + 1] * inv[1 * 3 + c] +
				raw[r * 3 + 2] * inv[2 * 3 + c];
		}
	}
	return m;
}

// rgb_obs = clamp(EXPOSURE * M(g) * rgb_emit, 0, 64)
inline Vec3 apply_spectrum(double g, Vec3 rgb)
{
	const auto m = spectral_matrix(g);
	Vec3 o{m[0] * rgb.x + m[1] * rgb.y + m[2] * rgb.z, m[3] * rgb.x + m[4] * rgb.y + m[5] * rgb.z,
		m[6] * rgb.x + m[7] * rgb.y + m[8] * rgb.z};
	return {std::clamp(o.x, 0.0, 64.0), std::clamp(o.y, 0.0, 64.0), std::clamp(o.z, 0.0, 64.0)};
}

// Section 8: free-fall cloud of one object crossing one field, carried across frames.
constexpr double kYieldStrain = 2.0e-3;
constexpr double kUltimateStrain = 5.0e-2;
constexpr double kMechanicsWallStep = 0.04;

inline double damage_fraction(double strain)
{
	return std::clamp((strain - kYieldStrain) / (kUltimateStrain - kYieldStrain), 0.0, 1.0);
}

// Largest absolute eigenvalue of a symmetric 3x3 matrix.
inline double max_principal(const double e[3][3])
{
	const double p1 = e[0][1] * e[0][1] + e[0][2] * e[0][2] + e[1][2] * e[1][2];
	const double q = (e[0][0] + e[1][1] + e[2][2]) / 3.0;
	if (p1 < 1.0e-30) {
		return std::max({std::fabs(e[0][0]), std::fabs(e[1][1]), std::fabs(e[2][2])});
	}
	const double p2 = (e[0][0] - q) * (e[0][0] - q) + (e[1][1] - q) * (e[1][1] - q) + (e[2][2] - q) * (e[2][2] - q) + 2.0 * p1;
	const double p = std::sqrt(p2 / 6.0);
	double b[3][3];
	for (int i = 0; i < 3; ++i) {
		for (int j = 0; j < 3; ++j) {
			b[i][j] = (e[i][j] - (i == j ? q : 0.0)) / p;
		}
	}
	const double det = b[0][0] * (b[1][1] * b[2][2] - b[1][2] * b[2][1]) - b[0][1] * (b[1][0] * b[2][2] - b[1][2] * b[2][0]) +
		b[0][2] * (b[1][0] * b[2][1] - b[1][1] * b[2][0]);
	const double phi = std::acos(std::clamp(det * 0.5, -1.0, 1.0)) / 3.0;
	const double e1 = q + 2.0 * p * std::cos(phi);
	const double e3 = q + 2.0 * p * std::cos(phi + 2.0943951023931953);
	const double e2 = 3.0 * q - e1 - e3;
	return std::max({std::fabs(e1), std::fabs(e2), std::fabs(e3)});
}

inline Vec3 momentum_from_velocity(Vec3 velocity, double c)
{
	const double speed = std::min(length(velocity), 0.999 * c);
	const double gamma = 1.0 / std::sqrt(1.0 - speed * speed / (c * c));
	return velocity * (gamma / c);
}

inline Vec3 velocity_from_momentum(Vec3 p, double c)
{
	return p * (c / std::sqrt(dot(p, p) + 1.0));
}

struct CrossingCloud {
	Vec3 axes[3];            // rigid body axes when the crossing began
	double extent = 0.0;
	Vec3 rel[6];             // cloud points relative to the centre, order +a0 -a0 +a1 -a1 +a2 -a2
	Vec3 p[6];               // their Eulerian momenta
	Vec3 centre_p;           // centre momentum at the end of the previous step
	Vec3 rotation_applied;   // rotation already given to the body, in world axes
	double peak_strain = 0.0;
	double damage_paid = 0.0; // damage fraction already charged
};

struct CrossingStep {
	Vec3 centre_delta;       // displacement relative to the Newtonian step
	Vec3 centre_dv;          // velocity change
	Vec3 rotation;           // incremental rotation vector (world axes)
	Vec3 angular_impulse;    // sum of r x dv over the cloud points, this step
	double strain = 0.0;     // max principal Green strain of the cloud now
	double damage_delta = 0.0; // fraction of hull_max newly incurred
};

// ---- Static metric buffer (MODEL.md section 13) ---------------------------------------------------
// A defender D carries its own compact shift shape f_D (a second bubble that is not moving relative to D) and, with
// strength s in [0,1], replaces the attacker's flow around itself by the matched flow u* (buffer_matched_flow):
//   b(t,x) = b_A(t,x) (1 - s f_D(|x - x_D(t)|)) + s f_D(|x - x_D(t)|) u(t),   u(t) = lambda(t) h.
// The slices stay flat, so the Hamiltonian of section 5 applies with the full gradient G_ij = d_i b_j:
//   dx/dt = b + c p / sqrt(p.p + mu),   dp_i/dt = -G_ij p_j.
// The path of the defender centre is a polyline over the interval of the frame (the centre follows the composite field).

constexpr int kBufferPathPoints = 5;
constexpr double kBufferRamp = 0.25;       // s, C2 turn-on and turn-off time of the buffer
constexpr int kDemandShells = 12;
constexpr int kDemandDirections = 16;
constexpr int kDemandSamples = kDemandShells * kDemandDirections;
constexpr int kAttackerShells = 6;         // quadrature of the attacker's wall shell when it is smaller than the defender's ball
constexpr int kAttackerDirections = 24;
constexpr int kFlowShells = 6;             // quadrature of the defender's wall shell for the matched flow
constexpr int kFlowDirections = 32;

struct Buffer {
	Shape shape;                            // f_D: compact shape of radius R_D around the defender
	double strength = 0.0;                  // s, after the turn-on ramp
	Vec3 path[kBufferPathPoints];           // defender centre in the field frame
	double flow[kBufferPathPoints] = {};    // matched flow u = flow * heading at the path times (MODEL.md section 13.1)
	double t_begin = 0.0;
	double t_end = 0.0;
};

inline double component(const Vec3& a, int i) { return i == 0 ? a.x : (i == 1 ? a.y : a.z); }

inline double buffer_path_position(const Buffer& d, double t, int& k)
{
	const double span = d.t_end - d.t_begin;
	if (span <= 0.0) {
		k = 0;
		return 0.0;
	}
	const double u = std::clamp((t - d.t_begin) / span, 0.0, 1.0) * (kBufferPathPoints - 1);
	k = std::min(static_cast<int>(u), kBufferPathPoints - 2);
	return u - k;
}

inline Vec3 buffer_centre(const Buffer& d, double t)
{
	int k = 0;
	const double w = buffer_path_position(d, t, k);
	if (d.t_end - d.t_begin <= 0.0) {
		return d.path[0];
	}
	return d.path[k] * (1.0 - w) + d.path[k + 1] * w;
}

// The matched flow along the heading at the clock t.
inline double buffer_flow(const Buffer& d, double t)
{
	int k = 0;
	const double w = buffer_path_position(d, t, k);
	if (d.t_end - d.t_begin <= 0.0) {
		return d.flow[0];
	}
	return d.flow[k] * (1.0 - w) + d.flow[k + 1] * w;
}

// Shift b and gradient G_ij = d b_j / d x_i of the composite at (t, x); `attacker_only` G is the attacker's alone.
inline void composite_field(const Field& f, const Buffer& d, double t, Vec3 x, Vec3& b, double G[3][3], double GA[3][3])
{
	const Vec3 h = f.trajectory.heading;
	const double vs = speed(f.trajectory, t);
	const Vec3 xa = center(f.trajectory, t);
	const Vec3 rel_a = x - xa;
	const double r_a = length(rel_a);
	const double fa = shape_f(f.shape, r_a);
	const double dfa = shape_df(f.shape, r_a);
	const Vec3 ba = h * (vs * fa);

	const Vec3 xd = buffer_centre(d, t);
	const Vec3 rel_d = x - xd;
	const double r_d = length(rel_d);
	const double fd = shape_f(d.shape, r_d);
	const double dfd = shape_df(d.shape, r_d);
	const Vec3 u = h * buffer_flow(d, t);
	const double s = d.strength;

	b = ba * (1.0 - s * fd) + u * (s * fd);
	const Vec3 na = r_a > 1e-12 ? rel_a / r_a : Vec3{};
	const Vec3 nd = r_d > 1e-12 ? rel_d / r_d : Vec3{};
	const Vec3 jump = u - ba;
	for (int i = 0; i < 3; ++i) {
		for (int j = 0; j < 3; ++j) {
			const double ga = vs * dfa * component(na, i) * component(h, j);
			if (GA) {
				GA[i][j] = ga;
			}
			G[i][j] = (1.0 - s * fd) * ga + s * dfd * component(nd, i) * component(jump, j);
		}
	}
}

inline void composite_derivatives(const Field& f, const Buffer& d, double t, Vec3 x, Vec3 p, double mu, Vec3& dxdt, Vec3& dpdt)
{
	Vec3 b;
	double G[3][3];
	composite_field(f, d, t, x, b, G, nullptr);
	const double root = std::sqrt(dot(p, p) + mu);
	dxdt = b + p * (root > 0.0 ? f.c / root : 0.0);
	dpdt = Vec3{-(G[0][0] * p.x + G[0][1] * p.y + G[0][2] * p.z), -(G[1][0] * p.x + G[1][1] * p.y + G[1][2] * p.z),
		-(G[2][0] * p.x + G[2][1] * p.y + G[2][2] * p.z)};
}

inline Vec3 composite_shift(const Field& f, const Buffer& d, double t, Vec3 x)
{
	Vec3 b;
	double G[3][3];
	composite_field(f, d, t, x, b, G, nullptr);
	return b;
}

namespace detail {

inline void rk4_step_composite(const Field& f, const Buffer& d, double mu, Ray& s, double h)
{
	Vec3 k1x, k1p, k2x, k2p, k3x, k3p, k4x, k4p;
	composite_derivatives(f, d, s.t, s.x, s.p, mu, k1x, k1p);
	composite_derivatives(f, d, s.t + 0.5 * h, s.x + k1x * (0.5 * h), s.p + k1p * (0.5 * h), mu, k2x, k2p);
	composite_derivatives(f, d, s.t + 0.5 * h, s.x + k2x * (0.5 * h), s.p + k2p * (0.5 * h), mu, k3x, k3p);
	composite_derivatives(f, d, s.t + h, s.x + k3x * h, s.p + k3p * h, mu, k4x, k4p);
	s.x = s.x + (k1x + k2x * 2.0 + k3x * 2.0 + k4x) * (h / 6.0);
	s.p = s.p + (k1p + k2p * 2.0 + k3p * 2.0 + k4p) * (h / 6.0);
	s.t += h;
}

// Distance to the nearest region of one field that has a gradient (its wall shell): 0 inside the shell.
inline double shell_distance(const Shape& shape, double r)
{
	const double a = shape.inner(), b = shape.outer();
	return r < a ? a - r : (r > b ? r - b : 0.0);
}

} // namespace detail

// Timelike (mu = 1) integration through the composite field. Free flight and flat interiors are crossed in large
// steps (the distance to the nearest wall shell over the fastest relative speed), a wall in steps of
// `wall_step_factor` of its width.
inline void integrate_particle_composite(const Field& f, const Buffer& d, double t0, double t1, Vec3& x, Vec3& p,
	double wall_step_factor = 0.02)
{
	const double c = f.c;
	const double vp = std::fabs(f.trajectory.peak_speed);
	const double width = std::min(f.shape.outer() - f.shape.inner(), d.shape.outer() - d.shape.inner());
	detail::Ray s;
	s.t = t0;
	s.x = x;
	s.p = p;
	int guard = 0;
	while (s.t < t1 && guard++ < 1000000) {
		const double rem = t1 - s.t;
		const double dist = std::min(detail::shell_distance(f.shape, length(s.x - center(f.trajectory, s.t))),
			d.strength > 0.0 ? detail::shell_distance(d.shape, length(s.x - buffer_centre(d, s.t))) : 1.0e30);
		const Vec3 vel = s.p * (c / std::sqrt(dot(s.p, s.p) + 1.0));
		const double wall_dt = wall_step_factor * width / (c + std::fabs(speed(f.trajectory, s.t)) + length(vel));
		const double dt = std::min(rem, dist > 0.0 ? std::max(dist / (c + vp), wall_dt) : wall_dt);
		detail::rk4_step_composite(f, d, 1.0, s, dt);
		++g_particle_steps;
	}
	x = s.x;
	p = s.p;
}

// Eulerian energy density of a flat-slice shift metric, rho = (K^2 - K_ij K^ij) / (16 pi), K_ij = (d_i b_j + d_j b_i) / 2,
// in geometric units (G = c = 1, length in engine units, so rho is in 1/u^2). Sign check against section 1 for the pure
// Alcubierre shift b = v f(r) h: K^2 - K_ij K^ij = -(v^2/2) f'^2 (1 - n.h^2), the section 1 density.
inline double shift_energy_density(const double G[3][3], double c)
{
	const double inv = 1.0 / c;
	const double trace = (G[0][0] + G[1][1] + G[2][2]) * inv;
	double kk = 0.0;
	for (int i = 0; i < 3; ++i) {
		for (int j = 0; j < 3; ++j) {
			const double k = 0.5 * (G[i][j] + G[j][i]) * inv;
			kk += k * k;
		}
	}
	return (trace * trace - kk) / (16.0 * 3.14159265358979323846);
}

// Sample i of shell k of `shells` equal-width shells between r_lo and r_hi about `centre`: a Fibonacci direction (each
// shell turned against the last) at the volume-mean radius of the shell, with the volume it stands for.
inline void shell_sample(Vec3 centre, double r_lo, double r_hi, int shells, int directions, int k, int i, Vec3& x, double& weight)
{
	const double golden = 2.399963229728653;
	const double r0 = r_lo + (r_hi - r_lo) * k / shells, r1 = r_lo + (r_hi - r_lo) * (k + 1) / shells;
	const double r3 = r1 * r1 * r1 - r0 * r0 * r0;
	const double r_mid = 0.75 * (r1 * r1 * r1 * r1 - r0 * r0 * r0 * r0) / r3;
	weight = (4.0 * 3.14159265358979323846 / 3.0) * r3 / directions;
	const double z = 1.0 - (2.0 * i + 1.0) / directions;
	const double rho_xy = std::sqrt(std::max(0.0, 1.0 - z * z));
	const double phi = golden * i + 0.7 * k;
	x = centre + Vec3{rho_xy * std::cos(phi), rho_xy * std::sin(phi), z} * r_mid;
}

// The flow u(t) = u h that the defender at `centre` carries inside its wall (MODEL.md section 13.1). The change of the
// shift gradient that the buffer makes, dG = d(f_D (u - b_A)) = f_D' n (u - b_A) - f_D G_A, is affine in u, so the
// L2 norm of dG over the ball is a quadratic in u with the isotropic curvature integral(f_D'^2) and the closed-form
// minimum
//   u* = integral(f_D' (f_D G_A^T n + f_D' b_A)) / integral(f_D'^2),
// taken over the defender's wall shell (f_D' is 0 elsewhere) by a fixed quadrature of kFlowShells x kFlowDirections
// samples. G_A^T n and b_A are along the heading, so u* = lambda h; lambda is returned. A small attacker bubble in a
// large defender gives lambda near 0 (the defender stays put); a defender in the flat interior of the attacker gives
// b_A there.
inline double buffer_matched_flow(const Field& f, const Shape& shape_d, Vec3 centre, double t)
{
	const double vs = speed(f.trajectory, t);
	const Vec3 xa = center(f.trajectory, t);
	// Both walls must overlap for any term of the quadrature to be non-zero (the attacker's shape and its slope vanish outside
	// its outer radius, the defender's outside its own): apart, the flow is 0 exactly.
	if (length(centre - xa) >= f.shape.outer() + shape_d.outer()) {
		return 0.0;
	}
	double numerator = 0.0;
	double denominator = 0.0;
	for (int k = 0; k < kFlowShells; ++k) {
		for (int i = 0; i < kFlowDirections; ++i) {
			Vec3 x;
			double w;
			shell_sample(centre, shape_d.inner(), shape_d.outer(), kFlowShells, kFlowDirections, k, i, x, w);
			const Vec3 rel_d = x - centre;
			const double r_d = length(rel_d);
			if (r_d < 1e-12) {
				continue;
			}
			const Vec3 n = rel_d / r_d;
			const double fd = shape_f(shape_d, r_d);
			const double dfd = shape_df(shape_d, r_d);
			const Vec3 rel_a = x - xa;
			const double r_a = length(rel_a);
			const double fa = shape_f(f.shape, r_a);
			const double dfa = shape_df(f.shape, r_a);
			const Vec3 na = r_a > 1e-12 ? rel_a / r_a : Vec3{};
			numerator += w * dfd * (fd * vs * dfa * dot(na, n) + dfd * vs * fa);
			denominator += w * dfd * dfd;
		}
	}
	return denominator > 1e-300 ? numerator / denominator : 0.0;
}

// Defender centre path over [t0, t1] and the matched flow along it. The centre follows the composite field of the
// buffer itself (b = (1 - s) b_A + s u at the centre, G scaled by 1 - s there): the path and the flow are refined
// from the attacker-only path in two rounds.
inline void buffer_set_path(const Field& f, Buffer& d, double t0, double t1, Vec3 start, Vec3 centre_p)
{
	d.t_begin = t0;
	d.t_end = t1;
	const double step = (t1 - t0) / (kBufferPathPoints - 1);
	Vec3 x = start;
	Vec3 p = centre_p;
	d.path[0] = x;
	for (int k = 1; k < kBufferPathPoints; ++k) {
		integrate_particle(f, t0 + step * (k - 1), t0 + step * k, x, p, kMechanicsWallStep);
		d.path[k] = x;
	}
	const int rounds = d.strength > 0.0 ? 3 : 1;
	for (int round = 0; round < rounds; ++round) {
		for (int k = 0; k < kBufferPathPoints; ++k) {
			d.flow[k] = buffer_matched_flow(f, d.shape, d.path[k], t0 + step * k);
		}
		if (round + 1 == rounds) {
			break;
		}
		Vec3 refined[kBufferPathPoints];
		x = start;
		p = centre_p;
		refined[0] = x;
		for (int k = 1; k < kBufferPathPoints; ++k) {
			integrate_particle_composite(f, d, t0 + step * (k - 1), t0 + step * k, x, p, kMechanicsWallStep);
			refined[k] = x;
		}
		for (int k = 0; k < kBufferPathPoints; ++k) {
			d.path[k] = refined[k];
		}
	}
}

// |rho(composite at s = 1) - rho(attacker alone)| at one point.
inline double demand_density(const Field& f, const Buffer& full, double t, Vec3 x)
{
	Vec3 b;
	double G[3][3], GA[3][3];
	composite_field(f, full, t, x, b, G, GA);
	return std::fabs(shift_energy_density(G, f.c) - shift_energy_density(GA, f.c));
}

// What the buffer costs at strength 1 at the clock t: the integral over the ball of radius r_out(f_D) around the
// defender of |rho(composite) - rho(attacker alone)|, by a fixed quadrature of kDemandSamples points (a Fibonacci
// set of kDemandDirections directions on each of kDemandShells shells, each shell turned against the last). When the
// attacker's bubble is smaller than the defender's, its wall shell (where its own density is) is sampled apart by
// kAttackerShells x kAttackerDirections points and left out of the ball quadrature; outside the defender's ball the
// composite is the attacker's field, so those points add nothing there.
inline double buffer_demand(const Field& f, const Buffer& d, double t)
{
	Buffer full = d;
	full.strength = 1.0;
	const double r_out = d.shape.outer();
	const Vec3 xd = buffer_centre(full, t);
	const Vec3 xa = center(f.trajectory, t);
	const bool small_attacker = f.shape.radius < d.shape.radius;
	double total = 0.0;
	for (int k = 0; k < kDemandShells; ++k) {
		for (int i = 0; i < kDemandDirections; ++i) {
			Vec3 x;
			double w;
			shell_sample(xd, 0.0, r_out, kDemandShells, kDemandDirections, k, i, x, w);
			if (small_attacker && detail::shell_distance(f.shape, length(x - xa)) <= 0.0) {
				continue;
			}
			total += w * demand_density(f, full, t, x);
		}
	}
	if (small_attacker) {
		for (int k = 0; k < kAttackerShells; ++k) {
			for (int i = 0; i < kAttackerDirections; ++i) {
				Vec3 x;
				double w;
				shell_sample(xa, f.shape.inner(), f.shape.outer(), kAttackerShells, kAttackerDirections, k, i, x, w);
				total += w * demand_density(f, full, t, x);
			}
		}
	}
	return total;
}

// s = min(1, sqrt(capacity / demand)): the demand is taken to grow as the square of the strength (the buffer's
// share of the gradient is linear in s and the density quadratic), so this is the largest s the capacity pays for.
inline double buffer_strength_for(double demand, double capacity)
{
	if (!(demand > capacity) || !(demand > 0.0)) {
		return 1.0;
	}
	return std::sqrt(std::max(capacity, 0.0) / demand);
}

// C2 turn-on or turn-off factor of the buffer for `elapsed` seconds since the switch.
inline double buffer_ramp(double elapsed)
{
	return speed_fraction(elapsed / kBufferRamp);
}

// Ages (seconds before the present, increasing, the first 0 and the last the window) of the `count` samples of the lens's
// history of the matched flow, in two stretches of equal spacing that the shader can bracket without a search: `fine` samples
// from age 0 to the returned split age and the rest from the split to the window. `flow` holds lambda at `dense_count` equally
// spaced ages 0, dense_step, ...; the split is the age by which 99.99 % of the variation of lambda has happened (the defender
// entering or leaving a wall), at least 0.15 and at most 0.85 of the window, so that the samples are dense where lambda changes
// and the shader's linear interpolation between samples follows it. The last hundredths of a percent matter: on the reference
// scene (buffer_reference.cpp check 5) a split at 97 % leaves a tail of 0.1 % of the variation to the coarse stretch, whose
// interval is 0.8 s, and the rays through it are off by several pixels. Returns the split age. `fine` is held to 2 .. count - 1 so
// that both stretches have at least one interval (the shader divides by their lengths).
inline double buffer_history_ages(const double* flow, int dense_count, double dense_step, int count, int fine, double* ages,
	double share = 0.9999)
{
	fine = std::clamp(fine, 2, std::max(count - 1, 2));
	const double window = dense_step * (dense_count - 1);
	double variation = 0.0;
	for (int i = 1; i < dense_count; ++i) {
		const double jump = std::fabs(flow[i] - flow[i - 1]);
		variation += std::isfinite(jump) ? jump : 0.0;
	}
	double split = 0.5 * window;
	if (variation > 0.0) {
		double running = 0.0;
		int i = 1;
		for (; i < dense_count - 1; ++i) {
			const double jump = std::fabs(flow[i] - flow[i - 1]);
			running += std::isfinite(jump) ? jump : 0.0;
			if (running >= share * variation) {
				break;
			}
		}
		split = dense_step * i;
	}
	split = std::clamp(split, std::min(0.15 * window, 0.4), 0.85 * window);
	for (int k = 0; k < count; ++k) {
		ages[k] = k < fine ? split * k / (fine - 1) : split + (window - split) * (k - fine + 1) / (count - fine);
	}
	ages[count - 1] = window;
	return split;
}

namespace detail {
inline void integrate_mechanics(const Field& f, const Buffer* buffer, double t0, double t1, Vec3& x, Vec3& p)
{
	if (buffer) {
		integrate_particle_composite(f, *buffer, t0, t1, x, p, kMechanicsWallStep);
	} else {
		integrate_particle(f, t0, t1, x, p, kMechanicsWallStep);
	}
}
} // namespace detail


inline void crossing_begin(CrossingCloud& cloud, const Vec3 axes[3], double extent, Vec3 centre_p)
{
	cloud = CrossingCloud{};
	cloud.extent = extent;
	cloud.centre_p = centre_p;
	for (int k = 0; k < 3; ++k) {
		cloud.axes[k] = axes[k];
		cloud.rel[2 * k] = axes[k] * extent;
		cloud.rel[2 * k + 1] = axes[k] * -extent;
		cloud.p[2 * k] = centre_p;
		cloud.p[2 * k + 1] = centre_p;
	}
}

// Advances the cloud and the centre over the single field interval [t0, t1]. `start` is the centre in the
// field frame at t0 and `centre_p` its Eulerian momentum there.
inline CrossingStep crossing_advance(const Field& f, CrossingCloud& cloud, double t0, double t1, Vec3 start, Vec3 centre_p,
	const Buffer* buffer = nullptr)
{
	CrossingStep out;
	const double dt = t1 - t0;
	const double c = f.c;
	const Vec3 v0 = velocity_from_momentum(centre_p, c);
	Vec3 xc = start;
	Vec3 pc = centre_p;
	detail::integrate_mechanics(f, buffer, t0, t1, xc, pc);
	out.centre_delta = xc - (start + v0 * dt);
	out.centre_dv = velocity_from_momentum(pc, c) - v0;

	// Momentum changes made outside the field (propulsion, collisions) are not charged to the cloud.
	const Vec3 external = centre_p - cloud.centre_p;
	const Vec3 xc_end = start + v0 * dt + out.centre_delta;
	for (int i = 0; i < 6; ++i) {
		Vec3 x = start + cloud.rel[i];
		Vec3 p = cloud.p[i] + external;
		const Vec3 vi0 = velocity_from_momentum(p, c);
		detail::integrate_mechanics(f, buffer, t0, t1, x, p);
		out.angular_impulse += cross(cloud.axes[i / 2] * ((i % 2 == 0) ? cloud.extent : -cloud.extent),
			velocity_from_momentum(p, c) - vi0);
		cloud.rel[i] = x - xc_end;
		cloud.p[i] = p;
	}
	cloud.centre_p = pc;

	Vec3 g[3];
	for (int k = 0; k < 3; ++k) {
		g[k] = (cloud.rel[2 * k] - cloud.rel[2 * k + 1]) / (2.0 * cloud.extent);
	}
	double strain[3][3];
	double m[3][3];
	for (int i = 0; i < 3; ++i) {
		for (int j = 0; j < 3; ++j) {
			strain[i][j] = 0.5 * (dot(g[i], g[j]) - (i == j ? 1.0 : 0.0));
			m[j][i] = dot(g[i], cloud.axes[j]);
		}
	}
	const Vec3 rotation_body{0.5 * (m[2][1] - m[1][2]), 0.5 * (m[0][2] - m[2][0]), 0.5 * (m[1][0] - m[0][1])};
	const Vec3 rotation = cloud.axes[0] * rotation_body.x + cloud.axes[1] * rotation_body.y + cloud.axes[2] * rotation_body.z;
	out.rotation = rotation - cloud.rotation_applied;
	cloud.rotation_applied = rotation;

	out.strain = max_principal(strain);
	cloud.peak_strain = std::max(cloud.peak_strain, out.strain);
	const double paid = damage_fraction(cloud.peak_strain);
	out.damage_delta = std::max(0.0, paid - cloud.damage_paid);
	cloud.damage_paid = std::max(cloud.damage_paid, paid);
	return out;
}

} // namespace alcubierre

#endif
