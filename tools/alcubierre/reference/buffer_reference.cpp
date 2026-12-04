// CPU reference for the static metric buffer (tools/alcubierre/MODEL.md section 13).
//
// Everything here that checks the engine is written independently of the engine's composite code in
// code/ship/alcubierre_metric.h: the composite shift is coded again from the formula, gradients are finite differences,
// integrals use much smaller fixed steps, and photons are traced by a plain fixed-step integrator with no shell skipping.
// The engine side of each comparison is the header itself (what the game's mechanics run) and a C++ transcription of
// the lens shader's tracer (code/def_files/data/effects/alcubierre-lens.sdr, alcTraceComposite), which uses the same
// step policy as the GLSL.
//
//   buffer_reference.exe [--rd-factor 1.35] [--out file]
//
// Prints one section per check with the numbers the report quotes, and returns 0 only when every check is inside its bound.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

#include "../../../code/ship/alcubierre_metric.h"

using alcubierre::Vec3;
namespace alc = alcubierre;

static const double kPi = 3.14159265358979323846;
static int g_failures = 0;

static int env_int(const char* name, int fallback)
{
	const char* text = std::getenv(name);
	return text ? std::atoi(text) : fallback;
}

static double env_double(const char* name, double fallback)
{
	const char* text = std::getenv(name);
	return text ? std::atof(text) : fallback;
}

static void check(bool ok, const char* what, double value, double bound)
{
	std::printf("  %-64s %12.6g  (bound %g)  %s\n", what, value, bound, ok ? "ok" : "FAIL");
	if (!ok) {
		++g_failures;
	}
}

// ---- Independent composite field ----------------------------------------------------------------------------

struct RefScene {
	alc::Field attacker;
	alc::Shape shape_d;
	double s = 1.0;
	std::vector<Vec3> centre;   // defender centre sampled every `dt` from `t_begin`
	double t_begin = 0.0;
	double dt = 0.0;
	std::vector<double> lam;    // matched flow u = lam h sampled every `lam_dt` from `lam_t0` (the same flow at every time when it has two entries equal)
	double lam_t0 = 0.0;
	double lam_dt = 1.0;
	// When these are not empty the samples are at these (increasing) times instead of every dt / lam_dt: the history of the lens
	// is sampled at ages that follow the flow.
	std::vector<double> centre_times;
	std::vector<double> lam_times;
};

// Rounds and last change (u) of the centre path of the latest ref_build_centre.
static int g_ref_rounds = 0;
static double g_ref_change = 0.0;

template <class T>
static T ref_nonuniform(const std::vector<double>& times, const std::vector<T>& values, double t)
{
	if (t <= times.front()) {
		return values.front();
	}
	if (t >= times.back()) {
		return values.back();
	}
	const size_t k = size_t(std::upper_bound(times.begin(), times.end(), t) - times.begin());
	const double w = (t - times[k - 1]) / (times[k] - times[k - 1]);
	return values[k - 1] * (1.0 - w) + values[k] * w;
}

static Vec3 ref_attacker_shift(const alc::Field& f, double t, Vec3 x)
{
	const Vec3 xs = alc::center(f.trajectory, t);
	const double r = std::sqrt((x.x - xs.x) * (x.x - xs.x) + (x.y - xs.y) * (x.y - xs.y) + (x.z - xs.z) * (x.z - xs.z));
	return f.trajectory.heading * (alc::speed(f.trajectory, t) * alc::shape_f(f.shape, r));
}

static Vec3 ref_centre(const RefScene& sc, double t)
{
	if (!sc.centre_times.empty()) {
		return ref_nonuniform(sc.centre_times, sc.centre, t);
	}
	const double u = std::clamp((t - sc.t_begin) / sc.dt, 0.0, double(sc.centre.size() - 1));
	const size_t k = std::min(size_t(u), sc.centre.size() - 2);
	return sc.centre[k] * (1.0 - (u - k)) + sc.centre[k + 1] * (u - k);
}

static Vec3 axis_of(int k);

static double ref_lambda(const RefScene& sc, double t)
{
	if (sc.lam.empty()) {
		return 0.0;
	}
	if (!sc.lam_times.empty()) {
		return ref_nonuniform(sc.lam_times, sc.lam, t);
	}
	if (sc.lam.size() == 1) {
		return sc.lam[0];
	}
	const double u = std::clamp((t - sc.lam_t0) / sc.lam_dt, 0.0, double(sc.lam.size() - 1));
	const size_t k = std::min(size_t(u), sc.lam.size() - 2);
	return sc.lam[k] * (1.0 - (u - k)) + sc.lam[k + 1] * (u - k);
}

static Vec3 ref_shift(const RefScene& sc, double t, Vec3 x)
{
	const Vec3 xd = ref_centre(sc, t);
	const Vec3 ba = ref_attacker_shift(sc.attacker, t, x);
	const Vec3 u = sc.attacker.trajectory.heading * ref_lambda(sc, t);
	const double fd = alc::shape_f(sc.shape_d, alc::length(x - xd));
	return ba * (1.0 - sc.s * fd) + u * (sc.s * fd);
}

// Rest defender: p = 0 stays 0, so the centre and every cloud point follow the flow, dx/dt = b.
static void ref_integrate_flow(const RefScene& sc, double t0, double t1, double dt, Vec3& x)
{
	const int n = std::max(1, int(std::ceil((t1 - t0) / dt)));
	const double h = (t1 - t0) / n;
	double t = t0;
	for (int i = 0; i < n; ++i) {
		const Vec3 k1 = ref_shift(sc, t, x);
		const Vec3 k2 = ref_shift(sc, t + 0.5 * h, x + k1 * (0.5 * h));
		const Vec3 k3 = ref_shift(sc, t + 0.5 * h, x + k2 * (0.5 * h));
		const Vec3 k4 = ref_shift(sc, t + h, x + k3 * h);
		x = x + (k1 + k2 * 2.0 + k3 * 2.0 + k4) * (h / 6.0);
		t += h;
	}
}

// Matched flow of the defender at `xd`, by brute force: the L2 norm over the ball of the change the buffer makes to the shift
// gradient (central differences of the independently coded shifts) is a parabola in lambda; its minimum from three values.
static double ref_solve_lambda(const RefScene& sc, double t, Vec3 xd)
{
	// With the two walls apart the quadratic is lambda^2 times a positive integral: its minimum is 0.
	if (alc::length(xd - alc::center(sc.attacker.trajectory, t)) >= sc.attacker.shape.outer() + sc.shape_d.outer()) {
		return 0.0;
	}
	RefScene tmp = sc;
	tmp.s = 1.0;
	tmp.centre = {xd, xd};
	tmp.t_begin = t;
	tmp.dt = 1.0;
	RefScene alone = tmp;
	alone.s = 0.0;
	const double scale = std::fabs(alc::speed(sc.attacker.trajectory, t)) + 1.0;
	const double r_out = sc.shape_d.outer(), r_in = sc.shape_d.inner();
	double value[3];
	const double lambdas[3] = {-scale, 0.0, scale};
	const double h = 0.01 * (r_out - r_in);
	const int shells = 12, dirs = 300;
	for (int k = 0; k < 3; ++k) {
		tmp.lam = {lambdas[k]};
		double total = 0.0;
		for (int a = 0; a < shells; ++a) {
			const double r0 = r_in + (r_out - r_in) * a / shells, r1 = r_in + (r_out - r_in) * (a + 1) / shells;
			const double rm = 0.5 * (r0 + r1);
			const double weight = (4.0 * kPi / 3.0) * (r1 * r1 * r1 - r0 * r0 * r0) / dirs;
			for (int i = 0; i < dirs; ++i) {
				const double z = 1.0 - (2.0 * i + 1.0) / dirs;
				const double rxy = std::sqrt(std::max(0.0, 1.0 - z * z));
				const double phi = 2.399963229728653 * i + 0.7 * a;
				const Vec3 x = xd + Vec3{rxy * std::cos(phi), rxy * std::sin(phi), z} * rm;
				double norm = 0.0;
				for (int d = 0; d < 3; ++d) {
					const Vec3 e = axis_of(d) * h;
					const Vec3 dc = (ref_shift(tmp, t, x + e) - ref_shift(tmp, t, x - e)) / (2.0 * h);
					const Vec3 da = (ref_shift(alone, t, x + e) - ref_shift(alone, t, x - e)) / (2.0 * h);
					const Vec3 diff = dc - da;
					norm += alc::dot(diff, diff);
				}
				total += weight * norm;
			}
		}
		value[k] = total;
	}
	const double curvature = (value[0] + value[2] - 2.0 * value[1]) / (2.0 * scale * scale);
	const double slope = (value[2] - value[0]) / (2.0 * scale);
	return curvature > 0.0 ? -slope / (2.0 * curvature) : 0.0;
}

// The path of the defender's centre through the composite field of the buffer itself and the flow along it: from the path of
// the attacker alone, rounds of (flow at `samples` times along the path, path through the composite) until the path changes by
// less than 1e-3 u between two rounds, at most 8 (the fixed point of the centre path and the flow it is carried by).
static void ref_build_centre(RefScene& sc, double t0, double t1, Vec3 start, int samples = 81)
{
	sc.t_begin = t0;
	const int n = int(std::ceil((t1 - t0) / 5.0e-4));
	sc.dt = (t1 - t0) / n;
	sc.centre.assign(n + 1, start);
	RefScene plain = sc;
	plain.s = 0.0;
	plain.centre.assign(2, start);
	plain.dt = t1 - t0;
	Vec3 x = start;
	for (int i = 1; i <= n; ++i) {
		ref_integrate_flow(plain, t0 + (i - 1) * sc.dt, t0 + i * sc.dt, sc.dt / 4.0, x);
		sc.centre[i] = x;
	}
	sc.lam_t0 = t0;
	sc.lam_dt = (t1 - t0) / (samples - 1);
	sc.lam.assign(samples, 0.0);
	const int rounds = sc.s > 0.0 ? 8 : 0;
	g_ref_rounds = 0;
	g_ref_change = 0.0;
	for (int round = 0; round < rounds; ++round) {
		for (int k = 0; k < samples; ++k) {
			const double t = t0 + k * sc.lam_dt;
			sc.lam[k] = ref_solve_lambda(sc, t, ref_centre(sc, t));
		}
		RefScene next = sc;
		x = start;
		next.centre[0] = x;
		for (int i = 1; i <= n; ++i) {
			ref_integrate_flow(sc, t0 + (i - 1) * sc.dt, t0 + i * sc.dt, sc.dt / 4.0, x);
			next.centre[i] = x;
		}
		double change = 0.0;
		for (int i = 0; i <= n; ++i) {
			change = std::max(change, alc::length(next.centre[i] - sc.centre[i]));
		}
		sc.centre = next.centre;
		g_ref_rounds = round + 1;
		g_ref_change = change;
		if (change < 1.0e-3) {
			break;
		}
	}
}

static Vec3 axis_of(int k)
{
	return k == 0 ? Vec3{1, 0, 0} : (k == 1 ? Vec3{0, 1, 0} : Vec3{0, 0, 1});
}

// Peak Green strain of the six-point cloud over [t0, t1] by direct flow integration.
static double ref_peak_strain(const RefScene& sc, double t0, double t1, Vec3 start, double extent, double& shove)
{
	const int steps = int(std::ceil((t1 - t0) / 2.0e-3));
	Vec3 pts[6];
	for (int k = 0; k < 3; ++k) {
		pts[2 * k] = start + axis_of(k) * extent;
		pts[2 * k + 1] = start - axis_of(k) * extent;
	}
	Vec3 centre = start;
	double peak = 0.0;
	const double h = (t1 - t0) / steps;
	for (int i = 0; i < steps; ++i) {
		for (auto& p : pts) {
			ref_integrate_flow(sc, t0 + i * h, t0 + (i + 1) * h, h / 8.0, p);
		}
		ref_integrate_flow(sc, t0 + i * h, t0 + (i + 1) * h, h / 8.0, centre);
		Vec3 g[3];
		for (int k = 0; k < 3; ++k) {
			g[k] = (pts[2 * k] - pts[2 * k + 1]) / (2.0 * extent);
		}
		double e[3][3];
		for (int a = 0; a < 3; ++a) {
			for (int b = 0; b < 3; ++b) {
				e[a][b] = 0.5 * (alc::dot(g[a], g[b]) - (a == b ? 1.0 : 0.0));
			}
		}
		peak = std::max(peak, alc::max_principal(e));
	}
	shove = alc::length(centre - start);
	return peak;
}

// ---- Scenes ----------------------------------------------------------------------------------------------

struct Scene {
	const char* name;
	double radius_a;       // R_A
	double hull_d;         // defender hull radius
	double leg_time;
	double along;          // defender distance from the anchor along the heading
	double lateral;        // defender lateral offset
};

static alc::Field make_attacker(const Scene& s)
{
	alc::Field f;
	f.trajectory = alc::make_departure({0, 0, 0}, {0, 0, 1}, 0.0, s.leg_time);
	f.shape.kind = alc::ShapeKind::CompactPoly;
	f.shape.radius = s.radius_a;
	return f;
}

// Time at which the wall is closest to the defender.
static double closest_time(const alc::Field& f, Vec3 x_d, double t_begin, double t_end)
{
	double best = 1e30, t_best = t_begin;
	for (double t = t_begin; t <= t_end; t += 1.0e-3) {
		const double d = alc::length(x_d - alc::center(f.trajectory, t));
		if (d < best) {
			best = d;
			t_best = t;
		}
	}
	return t_best;
}

struct CrossingResult {
	double peak_strain = 0.0;
	double shove = 0.0;
	double demand = 0.0;
};

// The engine's mechanics path (alc::crossing_advance with the composite) over a crossing at frame time `frame`.
static CrossingResult engine_crossing(const alc::Field& f, const alc::Shape& shape_d, Vec3 x_d, double extent, double s,
	double t_from, double t_to, double frame)
{
	alc::CrossingCloud cloud;
	const Vec3 axes[3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
	alc::crossing_begin(cloud, axes, extent, Vec3{});
	CrossingResult out;
	Vec3 position = x_d;
	for (double t = t_from; t < t_to - 1e-12; t += frame) {
		const double t1 = std::min(t + frame, t_to);
		alc::Buffer buffer;
		buffer.shape = shape_d;
		buffer.strength = s;
		alc::buffer_set_path(f, buffer, t, t1, position, Vec3{});
		const alc::CrossingStep step = alc::crossing_advance(f, cloud, t, t1, position, Vec3{}, s > 0.0 ? &buffer : nullptr);
		position = position + step.centre_delta;
		out.demand = std::max(out.demand, alc::buffer_demand(f, buffer, t1));
	}
	out.peak_strain = cloud.peak_strain;
	out.shove = alc::length(position - x_d);
	return out;
}

// ---- Check 1: energy density sign and gradient --------------------------------------------------------------

static void check_energy_and_gradient()
{
	std::printf("[1] energy density (section 1 sign) and analytic gradient\n");
	// Pure Alcubierre shift b = v f(r) h, c = 1: rho = -(v^2 / 32 pi) (rho_perp^2 / r^2) f'^2.
	alc::Shape shape;
	shape.radius = 1.0;
	const double v = 2.0, c = 1.0;
	std::mt19937 rng(7);
	std::uniform_real_distribution<double> uni(-1.2, 1.2);
	double worst = 0.0;
	for (int i = 0; i < 400; ++i) {
		const Vec3 x{uni(rng), uni(rng), uni(rng)};
		const double r = alc::length(x);
		if (r < 0.9 * shape.outer() && r > 0.05 && r > shape.inner()) {
			const double df = alc::shape_df(shape, r);
			double G[3][3] = {};
			for (int a = 0; a < 3; ++a) {
				G[a][2] = v * df * (a == 0 ? x.x : (a == 1 ? x.y : x.z)) / r;
			}
			const double numeric = alc::shift_energy_density(G, c);
			const double rho_perp2 = x.x * x.x + x.y * x.y;
			const double closed = -(v * v / (32.0 * kPi)) * (rho_perp2 / (r * r)) * df * df;
			worst = std::max(worst, std::fabs(numeric - closed) / (std::fabs(closed) + 1e-12));
		}
	}
	check(worst < 1e-12, "max relative difference to the section 1 closed form", worst, 1e-12);

	// Composite gradient against a central difference of the composite shift.
	Scene sc{"grad", 540.0, 180.0, 2.0, 1500.0, 100.0};
	alc::Field f = make_attacker(sc);
	alc::Buffer d;
	d.shape.radius = 1.35 * sc.hull_d;
	d.strength = 0.7;
	const Vec3 x_d{sc.lateral, 0, sc.along};
	const double t = closest_time(f, x_d, 1.4, 4.4) - 0.15;
	d.t_begin = t - 0.01;
	d.t_end = t + 0.01;
	for (auto& p : d.path) {
		p = x_d;
	}
	for (auto& flow : d.flow) {
		flow = 250.0;
	}
	double max_err = 0.0, max_g = 0.0;
	std::uniform_real_distribution<double> around(-300.0, 300.0);
	int used = 0;
	for (int i = 0; i < 3000; ++i) {
		const Vec3 x = x_d + Vec3{around(rng), around(rng), around(rng)};
		Vec3 b;
		double G[3][3];
		alc::composite_field(f, d, t, x, b, G, nullptr);
		const double h = 1.0e-3;
		for (int a = 0; a < 3; ++a) {
			Vec3 e{};
			(a == 0 ? e.x : (a == 1 ? e.y : e.z)) = h;
			const Vec3 plus = alc::composite_shift(f, d, t, x + e), minus = alc::composite_shift(f, d, t, x - e);
			const Vec3 dv = (plus - minus) / (2.0 * h);
			for (int j = 0; j < 3; ++j) {
				max_err = std::max(max_err, std::fabs(G[a][j] - alc::component(dv, j)));
				max_g = std::max(max_g, std::fabs(G[a][j]));
			}
		}
		++used;
	}
	std::printf("  %d random points, largest |G| %.4g 1/s\n", used, max_g);
	check(max_err < 1e-3 * max_g, "max |analytic - finite difference| of d_i b_j / max |G|", max_err / max_g, 1e-3);
}

// ---- Check 2: strain, shove and demand ----------------------------------------------------------------------

static void check_crossings()
{
	std::printf("[2] crossing strain and shove, reference flow integral against the engine mechanics\n");
	const Scene scenes[] = {
		{"j1/j2 cruiser through the wall (lateral 0)", 540.0, 180.0, 2.0, 1500.0, 0.0},
		{"j3 alongside (lateral 400)", 540.0, 180.0, 2.0, 1500.0, 400.0},
		{"j4 frigate in a destroyer wall", 540.0, 60.0, 2.0, 1500.0, 0.0},
		{"m1 Orion hull in an Orion wall (departure form of the arrival)", 1654.4, 1225.5, 2.0, 1500.0, 0.0},
	};
	for (const Scene& sc : scenes) {
		std::printf(" %s\n", sc.name);
		const alc::Field f = make_attacker(sc);
		const Vec3 x_d{sc.lateral, 0, sc.along};
		const double tc = closest_time(f, x_d, 1.4, 1.4 + sc.leg_time + 1.0);
		const double extent = std::min(0.5 * sc.hull_d, 0.12 * sc.radius_a);
		alc::Shape shape_d;
		shape_d.radius = 1.35 * sc.hull_d;
		const double t_from = tc - 0.5, t_to = tc + 0.5;
		const double s_values[] = {0.0, 0.5, 1.0};
		double strain_off = 0.0;
		for (double s : s_values) {
			RefScene ref;
			ref.attacker = f;
			ref.shape_d = shape_d;
			ref.s = s;
			ref_build_centre(ref, t_from, t_to, x_d);
			double shove_ref = 0.0;
			const double strain_ref = ref_peak_strain(ref, t_from, t_to, x_d, extent, shove_ref);
			const CrossingResult e60 = engine_crossing(f, shape_d, x_d, extent, s, t_from, t_to, 1.0 / 60.0);
			const CrossingResult e240 = engine_crossing(f, shape_d, x_d, extent, s, t_from, t_to, 1.0 / 240.0);
			if (s == 0.0) {
				strain_off = strain_ref;
			}
			std::printf("  s=%.1f  strain: reference %.6f  engine 60 Hz %.6f  engine 240 Hz %.6f   shove: reference %.2f  engine %.2f   demand(s=1) %.4g   [reference centre path: %d rounds, last change %.1e u]\n",
				s, strain_ref, e60.peak_strain, e240.peak_strain, shove_ref, e60.shove, e60.demand, g_ref_rounds, g_ref_change);
			const double scale = std::max(strain_off, 1e-4);
			check(std::fabs(e60.peak_strain - strain_ref) < 0.05 * scale + 2e-5, "  |engine 60 Hz - reference| strain (5 % of off-run strain)",
				std::fabs(e60.peak_strain - strain_ref), 0.05 * scale + 2e-5);
			check(std::fabs(e60.shove - shove_ref) < 0.02 * std::max(shove_ref, 1.0) + 0.5, "  |engine - reference| shove distance (u)",
				std::fabs(e60.shove - shove_ref), 0.02 * std::max(shove_ref, 1.0) + 0.5);
			if (s == 1.0) {
				check(e60.peak_strain < 0.02 * std::max(strain_off, 1e-4) + 1e-5, "  buffered strain at s=1 against the off-run strain (2 %)",
					e60.peak_strain / std::max(strain_off, 1e-4), 0.02);
			}
		}
	}
}

// Dense reference demand: the integral of |rho(composite at s = 1) - rho(attacker alone)| by 40 shells x 1500 directions over the
// ball, and, when the attacker's bubble is the smaller, by 40 x 1500 over its own wall shell with the ball integral leaving that
// shell out (the composite is the attacker's field outside the ball, so the shell integral needs no clipping).
static double ref_dense_demand(const RefScene& ref, const RefScene& alone, double t, Vec3 x_d, const alc::Field& f)
{
	const double r_out = ref.shape_d.outer();
	const Vec3 xa = alc::center(f.trajectory, t);
	const bool small = f.shape.radius < ref.shape_d.radius;
	const int shells = 40, dirs = 1500;
	const double h = 0.05;
	double dense = 0.0;
	for (int part = 0; part < (small ? 2 : 1); ++part) {
		const Vec3 centre = part == 0 ? x_d : xa;
		const double lo = part == 0 ? 0.0 : f.shape.inner(), hi = part == 0 ? r_out : f.shape.outer();
		for (int k = 0; k < shells; ++k) {
			const double r0 = lo + (hi - lo) * k / shells, r1 = lo + (hi - lo) * (k + 1) / shells;
			const double rm = 0.5 * (r0 + r1);
			const double weight = (4.0 * kPi / 3.0) * (r1 * r1 * r1 - r0 * r0 * r0) / dirs;
			for (int i = 0; i < dirs; ++i) {
				const double z = 1.0 - (2.0 * i + 1.0) / dirs;
				const double rxy = std::sqrt(std::max(0.0, 1.0 - z * z));
				const double phi = 2.399963229728653 * i + 0.7 * k;
				const Vec3 x = centre + Vec3{rxy * std::cos(phi), rxy * std::sin(phi), z} * rm;
				if (small && part == 0 && alc::detail::shell_distance(f.shape, alc::length(x - xa)) <= 0.0) {
					continue;
				}
				double Gc[3][3], Ga[3][3];
				for (int a = 0; a < 3; ++a) {
					Vec3 e = axis_of(a) * h;
					const Vec3 pc = ref_shift(ref, t, x + e), mc = ref_shift(ref, t, x - e);
					const Vec3 pa = ref_shift(alone, t, x + e), ma = ref_shift(alone, t, x - e);
					for (int j = 0; j < 3; ++j) {
						Gc[a][j] = (alc::component(pc, j) - alc::component(mc, j)) / (2 * h);
						Ga[a][j] = (alc::component(pa, j) - alc::component(ma, j)) / (2 * h);
					}
				}
				dense += weight * std::fabs(alc::shift_energy_density(Gc, f.c) - alc::shift_energy_density(Ga, f.c));
			}
		}
	}
	return dense;
}

static void check_demand_scene(const Scene& sc, const double* offsets, int count, double bound)
{
	std::printf(" %s: R_A %.0f, hull %.0f (R_D %.0f)\n", sc.name, sc.radius_a, sc.hull_d, 1.35 * sc.hull_d);
	const alc::Field f = make_attacker(sc);
	const Vec3 x_d{sc.lateral, 0, sc.along};
	const double tc = closest_time(f, x_d, 1.4, 4.4);
	alc::Buffer d;
	d.shape.radius = 1.35 * sc.hull_d;
	d.strength = 1.0;
	double worst = 0.0, peak_dense = 0.0, worst_flow = 0.0, peak_flow = 0.0;
	for (int n = 0; n < count; ++n) {
		const double t = tc + offsets[n];
		d.t_begin = t - 0.01;
		d.t_end = t + 0.01;
		for (auto& p : d.path) {
			p = x_d;
		}
		RefScene ref;
		ref.attacker = f;
		ref.shape_d = d.shape;
		ref.s = 1.0;
		ref.t_begin = t - 0.01;
		ref.dt = 0.02;
		ref.centre = {x_d, x_d};
		const double lam_ref = ref_solve_lambda(ref, t, x_d);
		const double lam_engine = alc::buffer_matched_flow(f, d.shape, x_d, t);
		for (auto& flow : d.flow) {
			flow = lam_engine;
		}
		ref.lam = {lam_ref};
		RefScene alone = ref;
		alone.s = 0.0;
		const double engine = alc::buffer_demand(f, d, t);
		const double dense = ref_dense_demand(ref, alone, t, x_d, f);
		worst = std::max(worst, std::fabs(engine - dense));
		peak_dense = std::max(peak_dense, dense);
		worst_flow = std::max(worst_flow, std::fabs(lam_engine - lam_ref));
		peak_flow = std::max(peak_flow, std::fabs(lam_ref));
		std::printf("  t = tc %+.2f s: lambda engine %.5g reference %.5g (v_s %.5g)  demand engine %.5g, dense %.5g\n", offsets[n], lam_engine, lam_ref,
			alc::speed(f.trajectory, t), engine, dense);
	}
	check(worst < bound * peak_dense, "worst |engine - dense| demand over the crossing / peak dense demand", peak_dense > 0 ? worst / peak_dense : 0.0, bound);
	check(worst_flow < 0.05 * std::max(peak_flow, 1.0), "worst |lambda engine - reference| / max(peak |lambda|, 1)", worst_flow / std::max(peak_flow, 1.0), 0.05);
}

static void check_demand()
{
	std::printf("[3] matched flow and demand: engine quadratures against dense references\n");
	const double wide[] = {-0.4, -0.3, -0.2, -0.1, 0.0, 0.1, 0.2, 0.3, 0.4};
	check_demand_scene(Scene{"cruiser in an Orion-sized wall", 540.0, 180.0, 2.0, 1500.0, 0.0}, wide, 9, 0.1);
	const double narrow[] = {-0.03, -0.015, 0.0, 0.015, 0.03};
	check_demand_scene(Scene{"fighter-sized wall in a large hull", 19.0, 1225.0, 2.0, 1500.0, 0.0}, narrow, 5, 0.1);
}

// ---- Check 4: lens rays ------------------------------------------------------------------------------------

struct RayOut {
	int kind = 0;       // 0 untouched, 1 escaped, 3 horizon
	Vec3 sky;
	double g = 1.0;
	double oldest_touch_age = 0.0;   // seconds before the observation of the oldest moment the ray was inside a wall (ref_dense_ray)
};

struct LensScene {
	alc::Field f;
	alc::Buffer d;           // a path over the whole history (a polyline)
	double r_in_d = 0.0;
	double on = -1e9, off = 1e9;
	double ramp_s = 1.0;
};

static double lens_strength(const LensScene& L, double t)
{
	return L.ramp_s * alc::buffer_ramp(t - L.on) * (1.0 - alc::buffer_ramp(t - L.off));
}

// Plain fixed-step trace: backward in time from (t_obs, x_obs) along -p, p = -view; always RK4, never skipping.
static RayOut lens_reference(const LensScene& L, double t_obs, Vec3 x_obs, Vec3 view, double dt, double history)
{
	RayOut out;
	out.sky = view;
	alc::detail::Ray r;
	r.t = t_obs;
	r.x = x_obs;
	r.p = view * -1.0;
	bool touched = false;
	alc::Buffer d = L.d;
	const double t_min = t_obs - history;
	while (r.t > t_min) {
		const double h = -std::min(dt, r.t - t_min);
		d.strength = lens_strength(L, r.t + 0.5 * h);
		const double r_a = alc::length(r.x - alc::center(L.f.trajectory, r.t));
		const double r_d = alc::length(r.x - alc::buffer_centre(d, r.t));
		// The defender's field is where the flow differs from the attacker's shift (the same criterion as the shader).
		const bool wall_d = d.strength > 0 && std::fabs(alc::buffer_flow(d, r.t) - alc::speed(L.f.trajectory, r.t) * alc::shape_f(L.f.shape, r_a)) > 1.0e-3 * L.f.c;
		if (r_a < L.f.shape.outer() || (wall_d && r_d < d.shape.outer())) {
			touched = true;
		}
		alc::detail::rk4_step_composite(L.f, d, 0.0, r, h);
		if (!(alc::length(r.x) < 1e12)) {
			break;
		}
	}
	const double r_a = alc::length(r.x - alc::center(L.f.trajectory, r.t));
	const double r_d = alc::length(r.x - alc::buffer_centre(d, r.t));
	const bool wall_end = lens_strength(L, r.t) > 0 && std::fabs(alc::buffer_flow(d, r.t) - alc::speed(L.f.trajectory, r.t) * alc::shape_f(L.f.shape, r_a)) > 1.0e-3 * L.f.c;
	const bool inside = r_a < L.f.shape.outer() || (wall_end && r_d < d.shape.outer());
	out.kind = inside ? 3 : (touched ? 1 : 0);
	const double pn = alc::length(r.p);
	out.sky = r.p * (-1.0 / pn);
	out.g = 1.0 / pn;
	return out;
}

// Transcription of alcTraceComposite (GLSL): shell-distance sphere tracing, wall steps of 0.3 of the width of the wall the point
// is in, and no wall of the defender where the flow equals the attacker's shift (|u - b_A| under 1e-3 c).
static RayOut lens_shader(const LensScene& L, double t_obs, Vec3 x_obs, Vec3 view, bool* hull_hit, double history)
{
	RayOut out;
	out.sky = view;
	const double c = L.f.c;
	const double ra = L.f.shape.radius, rd = L.d.shape.radius;
	const double v_max = std::fabs(L.f.trajectory.peak_speed);
	const double width_a = ra * 0.28, width_d = rd * 0.28;
	const double floor_step = 0.01 * std::min(ra, rd) * 1.14 / (c + v_max);
	const double t_min = t_obs - history;
	alc::detail::Ray r;
	r.t = t_obs;
	r.x = x_obs;
	r.p = view * -1.0;
	bool touched = false;
	bool trapped = false;
	int wall_steps = 0;
	alc::Buffer d = L.d;
	*hull_hit = false;
	for (int i = 0; i < 256 && r.t > t_min; ++i) {
		const double s = lens_strength(L, r.t);
		d.strength = s;
		const double r_a = alc::length(r.x - alc::center(L.f.trajectory, r.t));
		const double r_d = alc::length(r.x - alc::buffer_centre(d, r.t));
		const double speed = alc::speed(L.f.trajectory, r.t);
		const bool wall_d = s > 0.0 && std::fabs(alc::buffer_flow(d, r.t) - speed * alc::shape_f(L.f.shape, r_a)) > 1.0e-3 * c;
		const double d_a = alc::detail::shell_distance(L.f.shape, r_a);
		const double d_d = wall_d ? alc::detail::shell_distance(L.d.shape, r_d) : 1e30;
		const double dist = std::min(d_a, d_d);
		if (r_a < 1.14 * ra || (wall_d && r_d < 1.14 * rd)) {
			touched = true;
		}
		const double width = d_a <= 0.0 ? (d_d <= 0.0 ? std::min(width_a, width_d) : width_a) : width_d;
		double dt = dist > 0.0 ? std::max(dist / (c + v_max), floor_step) : 0.3 * width / (c + std::fabs(speed));
		if (dist <= 0.0 && ++wall_steps > 96) {
			trapped = true;  // still inside a wall after 96 wall steps: a horizon ray, classed at once
			break;
		}
		dt = std::min(dt, r.t - t_min);
		alc::detail::rk4_step_composite(L.f, d, 0.0, r, -dt);
	}
	const double s_end = lens_strength(L, r.t);
	d.strength = s_end;
	const double r_a_end = alc::length(r.x - alc::center(L.f.trajectory, r.t));
	const bool wall_end = s_end > 0 && std::fabs(alc::buffer_flow(d, r.t) - alc::speed(L.f.trajectory, r.t) * alc::shape_f(L.f.shape, r_a_end)) > 1.0e-3 * c;
	const bool inside = trapped || r_a_end < 1.14 * ra || (wall_end && alc::length(r.x - alc::buffer_centre(d, r.t)) < 1.14 * rd);
	const double pn = alc::length(r.p);
	out.kind = inside ? 3 : (touched ? 1 : 0);
	out.sky = r.p * (-1.0 / pn);
	out.g = 1.0 / pn;
	return out;
}

static void check_lens_scene(const Scene& sc, Vec3 observer_offset, bool aim_at_attacker, double step, int half_n, int max_mismatch,
	int min_compared, double s0_bound)
{
	std::printf(" %s: R_A %.0f, hull %.0f (R_D %.0f)\n", sc.name, sc.radius_a, sc.hull_d, 1.35 * sc.hull_d);
	LensScene L;
	L.f = make_attacker(sc);
	L.d.shape.radius = 1.35 * sc.hull_d;
	const Vec3 x_d{sc.lateral, 0, sc.along};
	// Defender path over the history: at rest, shoved by the flow as the engine does (a polyline of 5 points).
	const double tc = closest_time(L.f, x_d, 1.4, 4.4);
	const double t_obs = tc + 0.3;
	const double history = 3.0;
	RefScene ref;
	ref.attacker = L.f;
	ref.shape_d = L.d.shape;
	ref.s = 0.0;
	ref.centre = {x_d, x_d};
	ref.t_begin = t_obs - history;
	ref.dt = history;
	// Centre path from the flow of the attacker alone, 4 segments.
	L.d.t_begin = t_obs - history;
	L.d.t_end = t_obs;
	Vec3 x = x_d;
	L.d.path[0] = x;
	for (int k = 1; k < alc::kBufferPathPoints; ++k) {
		ref_integrate_flow(ref, t_obs - history + (k - 1) * history / 4, t_obs - history + k * history / 4, 1.0e-3, x);
		L.d.path[k] = x;
	}
	RefScene full = ref;
	full.s = 1.0;
	for (int k = 0; k < alc::kBufferPathPoints; ++k) {
		L.d.flow[k] = ref_solve_lambda(full, t_obs - history + k * history / 4, L.d.path[k]);
	}
	L.on = tc - 0.8;
	L.off = 1e9;
	L.ramp_s = 1.0;

	const Vec3 observer = L.d.path[4] + observer_offset;
	std::printf("  observer %.0f u from the defender, bubble clock %.3f s, defender at rest then shoved %.1f u, lambda at the end %.5g (v_s %.5g)\n",
		alc::length(observer - L.d.path[4]), t_obs, alc::length(L.d.path[4] - L.d.path[0]), L.d.flow[4], alc::speed(L.f.trajectory, t_obs));
	// The attacker as the observer sees it: the centre at the emission time t_e with |centre(t_e) - observer| = c (t_obs - t_e).
	double t_emit = t_obs;
	for (double t = t_obs; t > t_obs - history && aim_at_attacker; t -= 1.0e-4) {
		t_emit = t;
		if (alc::length(alc::center(L.f.trajectory, t) - observer) <= L.f.c * (t_obs - t)) {
			break;
		}
	}
	const Vec3 target = aim_at_attacker ? alc::center(L.f.trajectory, t_emit) : L.d.path[4];
	const Vec3 axis = alc::normalized(target - observer);
	const Vec3 right = alc::normalized(alc::cross(axis, Vec3{0, 1, 0}));
	const Vec3 up = alc::cross(right, axis);
	const double pixel = 0.5 / 1080.0;  // radians per pixel for a 0.5 rad vertical field of view at 1080p
	int touched = 0, horizons = 0, kind_mismatch = 0;
	double worst_px = 0.0, worst_g = 0.0, mean_px = 0.0;
	int compared = 0;
	for (int iy = -half_n; iy <= half_n; ++iy) {
		for (int ix = -half_n; ix <= half_n; ++ix) {
			const double ax = ix * step, ay = iy * step;
			const Vec3 view = alc::normalized(axis + right * ax + up * ay);
			bool hull = false;
			const RayOut s = lens_shader(L, t_obs, observer, view, &hull, history);
			const RayOut r = lens_reference(L, t_obs, observer, view, 4.0e-5, history);
			if (s.kind == 0 && r.kind == 0) {
				continue;
			}
			++touched;
			horizons += (s.kind == 3);
			if (s.kind != r.kind) {
				++kind_mismatch;
				continue;
			}
			if (s.kind != 1) {
				continue;
			}
			const double angle = std::acos(std::clamp(alc::dot(s.sky, r.sky), -1.0, 1.0));
			worst_px = std::max(worst_px, angle / pixel);
			mean_px += angle / pixel;
			worst_g = std::max(worst_g, std::fabs(s.g - r.g) / r.g);
			++compared;
		}
	}
	std::printf("  %d touched rays of %d, %d compared escapes, %d horizon, %d kind mismatches\n", touched, (2 * half_n + 1) * (2 * half_n + 1), compared,
		horizons, kind_mismatch);
	check(compared > min_compared, "rays compared", compared, min_compared);
	check(kind_mismatch <= max_mismatch, "kind mismatches", kind_mismatch, max_mismatch);
	check(worst_px < 2.0, "worst escape direction difference (pixels at 1080p, 0.5 rad)", worst_px, 2.0);
	check(compared > 0 && mean_px / compared < 0.25, "mean escape direction difference (pixels)", compared ? mean_px / compared : 0, 0.25);
	check(worst_g < 0.01, "worst relative frequency ratio difference", worst_g, 0.01);

	// A buffer at s = 0 must be the attacker alone, exactly.
	LensScene off = L;
	off.ramp_s = 0.0;
	double worst_off = 0.0;
	for (int i = 0; i < 200; ++i) {
		const Vec3 view = alc::normalized(axis + right * ((i - 100) * step * 0.2) + up * (step * 0.3));
		bool hull = false;
		const RayOut a = lens_shader(off, t_obs, observer, view, &hull, history);
		alc::Field single = L.f;
		RayOut b = lens_reference(LensScene{single, L.d, 0, -1e9, 1e9, 0.0}, t_obs, observer, view, 4.0e-5, history);
		if (a.kind == 1 && b.kind == 1) {
			worst_off = std::max(worst_off, std::acos(std::clamp(alc::dot(a.sky, b.sky), -1.0, 1.0)) / pixel);
		}
	}
	check(worst_off < s0_bound, "s = 0 composite against itself fixed-step (pixels)", worst_off, s0_bound);
}

static void check_lens()
{
	std::printf("[4] lens rays: shader policy against a plain fixed-step trace, composite field\n");
	check_lens_scene(Scene{"lens", 540.0, 180.0, 2.0, 1500.0, 0.0}, Vec3{900, 150, -2600}, false, 0.006, 30, 3721 / 50, 200, 2.0);
	// A bubble of 19 u in a defender of 1654 u: the step follows the narrow wall of the attacker and not that of the defender. The
	// s = 0 bound is 4 px here: that check is the single-field step policy (0.3 of a 5 u wall) at grazing rays, not the buffer.
	check_lens_scene(Scene{"small attacker in a large defender", 19.0, 1225.0, 2.0, 1500.0, 0.0}, Vec3{900, 150, -2600}, true, 0.0006, 30, 0, 50, 4.0);
}

// ---- Check 5: the history of the lens ----------------------------------------------------------------------------------
// The lens reads the defender's centre and matched flow at sixteen ages and interpolates linearly between them. The reference
// traces the same rays through the composite field of the shift definition itself (ref_shift, gradients by central differences,
// fixed RK4 steps) with the dense centre path and flow, and with the flow and the centre reduced to the sixteen adaptive samples
// of the engine (alc::buffer_history_ages), and to the eight samples every 0.4 s that the lens read before.

struct RefRay {
	Vec3 x;
	Vec3 p;
};

static void ref_ray_rate(const RefScene& sc, double c, double h, double t, const RefRay& r, RefRay& rate)
{
	rate.x = ref_shift(sc, t, r.x) + r.p * (c / alc::length(r.p));
	double along[3];
	for (int i = 0; i < 3; ++i) {
		const Vec3 e = axis_of(i) * h;
		const Vec3 db = (ref_shift(sc, t, r.x + e) - ref_shift(sc, t, r.x - e)) / (2.0 * h);
		along[i] = -alc::dot(db, r.p);
	}
	rate.p = Vec3{along[0], along[1], along[2]};
}

static void ref_ray_step(const RefScene& sc, double c, double fd, double t, double h, RefRay& r)
{
	RefRay k1, k2, k3, k4;
	ref_ray_rate(sc, c, fd, t, r, k1);
	ref_ray_rate(sc, c, fd, t + 0.5 * h, RefRay{r.x + k1.x * (0.5 * h), r.p + k1.p * (0.5 * h)}, k2);
	ref_ray_rate(sc, c, fd, t + 0.5 * h, RefRay{r.x + k2.x * (0.5 * h), r.p + k2.p * (0.5 * h)}, k3);
	ref_ray_rate(sc, c, fd, t + h, RefRay{r.x + k3.x * h, r.p + k3.p * h}, k4);
	r.x = r.x + (k1.x + k2.x * 2.0 + k3.x * 2.0 + k4.x) * (h / 6.0);
	r.p = r.p + (k1.p + k2.p * 2.0 + k3.p * 2.0 + k4.p) * (h / 6.0);
}

static bool ref_in_wall_d(const RefScene& sc, double t, double r_a)
{
	return sc.s > 0.0 &&
		std::fabs(ref_lambda(sc, t) - alc::speed(sc.attacker.trajectory, t) * alc::shape_f(sc.attacker.shape, r_a)) > 1.0e-3 * sc.attacker.c;
}

// A ray traced backward from the observer at t_obs through the composite field of the reference scene, to the oldest time of the
// history: untouched, escaped (with its direction and frequency ratio at the end) or horizon.
static RayOut ref_dense_ray(const RefScene& sc, double t_obs, Vec3 x_obs, Vec3 view, double step, double history)
{
	const double c = sc.attacker.c;
	const double fd = 1.0e-3 * std::min(sc.attacker.shape.radius, sc.shape_d.radius);
	RayOut out;
	out.sky = view;
	RefRay r{x_obs, view * -1.0};
	double t = t_obs;
	const double t_min = t_obs - history;
	bool touched = false;
	// Outside both supports the shift is zero and the ray flies straight, so the step is lengthened to the time the nearer wall
	// needs to reach it from the least distance it can have (at half the combined speed of ray and walls).
	const double reach_rate = 2.0 * (c + std::fabs(sc.attacker.trajectory.peak_speed));
	while (t > t_min) {
		const double r_a = alc::length(r.x - alc::center(sc.attacker.trajectory, t));
		const double r_d = alc::length(r.x - ref_centre(sc, t));
		if (r_a < sc.attacker.shape.outer() || (ref_in_wall_d(sc, t, r_a) && r_d < sc.shape_d.outer())) {
			touched = true;
			out.oldest_touch_age = t_obs - t;
		}
		double h = std::min(step, t - t_min);
		const double margin = std::min(r_a - sc.attacker.shape.outer(), sc.s > 0.0 ? r_d - sc.shape_d.outer() : 1.0e30);
		if (margin > 0.0) {
			h = std::min(t - t_min, std::max(h, std::min(0.01, margin / reach_rate)));
		}
		ref_ray_step(sc, c, fd, t, -h, r);
		t -= h;
		if (!(alc::length(r.x) < 1.0e12)) {
			break;
		}
	}
	const double r_a = alc::length(r.x - alc::center(sc.attacker.trajectory, t));
	const bool inside = r_a < sc.attacker.shape.outer() ||
		(ref_in_wall_d(sc, t, r_a) && alc::length(r.x - ref_centre(sc, t)) < sc.shape_d.outer());
	out.kind = inside ? 3 : (touched ? 1 : 0);
	const double pn = alc::length(r.p);
	out.sky = r.p * (-1.0 / pn);
	out.g = 1.0 / pn;
	return out;
}

// The scene with its centre and flow read only at the given ages (seconds before t_obs, increasing), linearly in between.
static RefScene ref_sampled(const RefScene& dense, const double* ages, int count, double t_obs)
{
	RefScene out = dense;
	out.centre.clear();
	out.lam.clear();
	out.centre_times.clear();
	out.lam_times.clear();
	for (int k = count - 1; k >= 0; --k) {
		const double t = t_obs - ages[k];
		out.centre_times.push_back(t);
		out.centre.push_back(ref_centre(dense, t));
		out.lam_times.push_back(t);
		out.lam.push_back(ref_lambda(dense, t));
	}
	return out;
}

struct RayDifference {
	int touched = 0;
	int compared = 0;
	int kind_mismatch = 0;
	double worst_px = 0.0;
	double mean_px = 0.0;
	double worst_g = 0.0;
	double worst_age = 0.0;      // oldest touch age (s) of the ray with the worst direction difference
	double oldest_age = 0.0;     // oldest touch age of any ray compared
};

static void ref_accumulate(RayDifference& total, const RayOut& dense, const RayOut& test)
{
	if (dense.kind == 0 && test.kind == 0) {
		return;
	}
	++total.touched;
	if (dense.kind != test.kind) {
		++total.kind_mismatch;
		return;
	}
	if (dense.kind != 1) {
		return;
	}
	const double pixel = 0.5 / 1080.0;
	const double angle = std::acos(std::clamp(alc::dot(dense.sky, test.sky), -1.0, 1.0)) / pixel;
	if (angle > total.worst_px) {
		total.worst_px = angle;
		total.worst_age = dense.oldest_touch_age;
	}
	total.oldest_age = std::max(total.oldest_age, dense.oldest_touch_age);
	total.mean_px += angle;
	total.worst_g = std::max(total.worst_g, std::fabs(dense.g - test.g) / dense.g);
	++total.compared;
}

static void check_lens_history()
{
	// The engine's history: alc::kBufferHistory samples (the first alc::kBufferFine of them in the fine stretch) over the whole
	// trace window alc::kHistoryWindow. REF5_COUNT, REF5_FINE and REF5_WINDOW replace them for an experiment. The rays are traced
	// through the whole window; the batch-3 history (16 samples, the first 10 fine, over 2.8 s, the oldest held beyond) is
	// compared on the same rays.
	const int count = std::clamp(env_int("REF5_COUNT", alc::kBufferHistory), 4, 64);
	const int fine = std::clamp(env_int("REF5_FINE", alc::kBufferFine), 2, count - 1);
	const double window = env_double("REF5_WINDOW", alc::kHistoryWindow);
	std::printf("[5] lens history: %d adaptive samples (%d fine) over %.1f s against eight uniform ones and the 16 samples over 2.8 s of batch 3, "
		"rays traced through the shift definition over %.1f s\n", count, fine, window, window);
	const Scene sc{"lens", 540.0, 180.0, 2.0, 1500.0, 0.0};
	const alc::Field f = make_attacker(sc);
	const Vec3 x_d{sc.lateral, 0, sc.along};
	const double tc = closest_time(f, x_d, 1.4, 4.4);
	const double t_obs = tc + 0.3;
	RefScene dense;
	dense.attacker = f;
	dense.shape_d.radius = 1.35 * sc.hull_d;
	dense.s = 1.0;
	ref_build_centre(dense, t_obs - window, t_obs, x_d, static_cast<int>(window / 0.02) + 1);
	std::printf("  dense reference: centre path %d rounds, last change %.1e u, shove %.1f u\n", g_ref_rounds, g_ref_change,
		alc::length(ref_centre(dense, t_obs) - x_d));

	const double dense_step = alc::kBufferDenseStep;
	const int dense_count = static_cast<int>(window / dense_step + 0.5) + 1;
	std::vector<double> dense_flow(dense_count);
	for (int j = 0; j < dense_count; ++j) {
		dense_flow[j] = ref_lambda(dense, t_obs - j * dense_step);
	}
	std::vector<double> ages(count);
	const double split = alc::buffer_history_ages(dense_flow.data(), dense_count, dense_step, count, fine, ages.data(), env_double("REF5_SHARE", 0.9999));
	std::printf("  split age of the adaptive samples: %.3f s\n", split);
	double old_ages[16];
	alc::buffer_history_ages(dense_flow.data(), 57, dense_step, 16, 10, old_ages, 0.97);
	double uniform_ages[8];
	for (int k = 0; k < 8; ++k) {
		uniform_ages[k] = 0.4 * k;
	}
	std::printf("  adaptive ages:");
	for (double age : ages) {
		std::printf(" %.2f", age);
	}
	double flow_peak = 0.0;
	for (double value : dense_flow) {
		flow_peak = std::max(flow_peak, std::fabs(value));
	}
	std::printf("\n  flow lambda at t_obs %.5g, peak |lambda| %.5g\n", dense_flow[0], flow_peak);
	const RefScene adaptive = ref_sampled(dense, ages.data(), count, t_obs);
	const RefScene batch3 = ref_sampled(dense, old_ages, 16, t_obs);
	const RefScene uniform = ref_sampled(dense, uniform_ages, 8, t_obs);

	const Vec3 observer = ref_centre(dense, t_obs) + Vec3{900, 150, -2600};
	const Vec3 axis = alc::normalized(ref_centre(dense, t_obs) - observer);
	const Vec3 right = alc::normalized(alc::cross(axis, Vec3{0, 1, 0}));
	const Vec3 up = alc::cross(right, axis);
	RayDifference adaptive_diff, batch3_diff, uniform_diff;
	const int half_n = 10;
	const double step = 0.008;
	for (int iy = -half_n; iy <= half_n; ++iy) {
		for (int ix = -half_n; ix <= half_n; ++ix) {
			const Vec3 view = alc::normalized(axis + right * (ix * step) + up * (iy * step));
			const RayOut truth = ref_dense_ray(dense, t_obs, observer, view, 4.0e-4, window);
			ref_accumulate(adaptive_diff, truth, ref_dense_ray(adaptive, t_obs, observer, view, 4.0e-4, window));
			ref_accumulate(batch3_diff, truth, ref_dense_ray(batch3, t_obs, observer, view, 4.0e-4, window));
			ref_accumulate(uniform_diff, truth, ref_dense_ray(uniform, t_obs, observer, view, 4.0e-4, window));
		}
	}
	const RayDifference* diffs[3] = {&adaptive_diff, &batch3_diff, &uniform_diff};
	char adaptive_name[48];
	std::snprintf(adaptive_name, sizeof(adaptive_name), "adaptive %d over %.1f s", count, window);
	const char* names[3] = {adaptive_name, "batch 3: 16 over 2.8 s", "uniform 8 x 0.4 s (before)"};
	for (int i = 0; i < 3; ++i) {
		const RayDifference& d = *diffs[i];
		std::printf("  %-28s %d touched, %d compared, %d kind mismatches, worst %.3f px (age of that ray %.2f s), mean %.4f px, worst g %.5f, "
			"oldest touch of any ray %.2f s\n", names[i], d.touched, d.compared, d.kind_mismatch, d.worst_px, d.worst_age,
			d.compared ? d.mean_px / d.compared : 0.0, d.worst_g, d.oldest_age);
	}
	check(adaptive_diff.compared > 50, "adaptive: rays compared", adaptive_diff.compared, 50);
	check(adaptive_diff.kind_mismatch <= 3, "adaptive: kind mismatches", adaptive_diff.kind_mismatch, 3);
	check(adaptive_diff.worst_px < 2.0, "adaptive: worst escape direction difference (pixels at 1080p, 0.5 rad)", adaptive_diff.worst_px, 2.0);
	check(adaptive_diff.compared > 0 && adaptive_diff.mean_px / adaptive_diff.compared < 0.25, "adaptive: mean escape direction difference (pixels)",
		adaptive_diff.compared ? adaptive_diff.mean_px / adaptive_diff.compared : 0.0, 0.25);
	check(adaptive_diff.worst_g < 0.01, "adaptive: worst relative frequency ratio difference", adaptive_diff.worst_g, 0.01);
}

// ---- Check 6: the cockpit of the braced cruiser (case j5) ----------------------------------------------------------------
// The j1 wall seen from the pilot's seat: an Orion (R_A = 1.35 x 1225.5) arrives 2000 u ahead of a Fenris (hull 134.2, R_D 181.2) and
// the camera sits at the Fenris 20 u above its centre and looks back along the attacker's path. For each clock of the attacker
// the lens policy (the shader transcription) classes a grid of rays (0.9 rad across); the distribution of the kinds and of the
// frequency ratio g is printed, and at the clock with most horizon rays the rays are repeated with the fixed-step trace.

struct CockpitCounts {
	int untouched = 0;
	int escaped = 0;
	int horizon = 0;
	std::vector<double> g;
};

static void check_cockpit()
{
	std::printf("[6] j5 cockpit camera: kinds of rays and frequency ratio g, braced cruiser, arriving Orion\n");
	LensScene L;
	L.f.trajectory = alc::make_arrival({0, 0, 3000}, {0, 0, 1}, 0.0, 2.0);
	L.f.shape.kind = alc::ShapeKind::CompactPoly;
	L.f.shape.radius = 1.35 * 1225.5;
	L.d.shape.radius = 1.35 * 134.2;
	const Vec3 x_d{0, 0, 1000};
	const double history = 3.0;
	const int half_n = 15;
	const double step = 0.03;
	double best_horizon = -1.0;
	double best_t = 0.0;
	for (double t_obs = -0.6; t_obs <= 2.61; t_obs += 0.2) {
		RefScene ref;
		ref.attacker = L.f;
		ref.shape_d = L.d.shape;
		ref.s = 0.0;
		ref.centre = {x_d, x_d};
		ref.t_begin = t_obs - history;
		ref.dt = history;
		L.d.t_begin = t_obs - history;
		L.d.t_end = t_obs;
		Vec3 x = x_d;
		L.d.path[0] = x;
		for (int k = 1; k < alc::kBufferPathPoints; ++k) {
			ref_integrate_flow(ref, t_obs - history + (k - 1) * history / 4, t_obs - history + k * history / 4, 1.0e-3, x);
			L.d.path[k] = x;
		}
		RefScene full = ref;
		full.s = 1.0;
		for (int k = 0; k < alc::kBufferPathPoints; ++k) {
			L.d.flow[k] = ref_solve_lambda(full, t_obs - history + k * history / 4, L.d.path[k]);
		}
		L.on = t_obs - 10.0;
		L.off = 1e9;
		L.ramp_s = 1.0;
		const Vec3 observer = L.d.path[4] + Vec3{0, 20, 0};
		const Vec3 axis{0, 0, -1};
		const Vec3 right{1, 0, 0};
		const Vec3 up{0, 1, 0};
		CockpitCounts counts;
		for (int iy = -half_n; iy <= half_n; ++iy) {
			for (int ix = -half_n; ix <= half_n; ++ix) {
				bool hull = false;
				const RayOut s = lens_shader(L, t_obs, observer, alc::normalized(axis + right * (ix * step) + up * (iy * step)), &hull, history);
				if (s.kind == 0) {
					++counts.untouched;
				} else if (s.kind == 1) {
					++counts.escaped;
					counts.g.push_back(s.g);
				} else {
					++counts.horizon;
				}
			}
		}
		std::sort(counts.g.begin(), counts.g.end());
		std::printf("  clock %5.2f  untouched %4d  escaped %4d  horizon %4d", t_obs, counts.untouched, counts.escaped, counts.horizon);
		if (!counts.g.empty()) {
			std::printf("   g min %.4f  median %.4f  max %.4f  share below 0.05: %.2f", counts.g.front(), counts.g[counts.g.size() / 2], counts.g.back(),
				double(std::lower_bound(counts.g.begin(), counts.g.end(), 0.05) - counts.g.begin()) / double(counts.g.size()));
		}
		std::printf("\n");
		if (counts.horizon > best_horizon) {
			best_horizon = counts.horizon;
			best_t = t_obs;
		}
	}
	// The instant with most horizon rays, against the fixed-step trace (a coarser grid: the trace is 4e-5 s steps over 3 s).
	const double t_obs = best_t;
	RefScene ref;
	ref.attacker = L.f;
	ref.shape_d = L.d.shape;
	ref.s = 0.0;
	ref.centre = {x_d, x_d};
	ref.t_begin = t_obs - history;
	ref.dt = history;
	L.d.t_begin = t_obs - history;
	L.d.t_end = t_obs;
	Vec3 x = x_d;
	L.d.path[0] = x;
	for (int k = 1; k < alc::kBufferPathPoints; ++k) {
		ref_integrate_flow(ref, t_obs - history + (k - 1) * history / 4, t_obs - history + k * history / 4, 1.0e-3, x);
		L.d.path[k] = x;
	}
	RefScene full = ref;
	full.s = 1.0;
	for (int k = 0; k < alc::kBufferPathPoints; ++k) {
		L.d.flow[k] = ref_solve_lambda(full, t_obs - history + k * history / 4, L.d.path[k]);
	}
	const Vec3 observer = L.d.path[4] + Vec3{0, 20, 0};
	int compared = 0, mismatch = 0, horizon_ref = 0, horizon_policy = 0;
	for (int iy = -5; iy <= 5; ++iy) {
		for (int ix = -5; ix <= 5; ++ix) {
			const Vec3 view = alc::normalized(Vec3{0, 0, -1} + Vec3{1, 0, 0} * (ix * 0.09) + Vec3{0, 1, 0} * (iy * 0.09));
			bool hull = false;
			const RayOut s = lens_shader(L, t_obs, observer, view, &hull, history);
			const RayOut r = lens_reference(L, t_obs, observer, view, 4.0e-5, history);
			++compared;
			mismatch += (s.kind != r.kind) ? 1 : 0;
			horizon_policy += (s.kind == 3) ? 1 : 0;
			horizon_ref += (r.kind == 3) ? 1 : 0;
		}
	}
	std::printf("  at clock %.2f (most horizon rays): fixed-step reference against the policy on %d rays: %d kind mismatches, horizon %d (reference) %d (policy)\n",
		t_obs, compared, mismatch, horizon_ref, horizon_policy);
	check(mismatch <= 2, "cockpit: kind mismatches policy against fixed-step reference", mismatch, 2);
}

int main(int argc, char** argv)
{
	(void)argc;
	(void)argv;
	check_energy_and_gradient();
	check_crossings();
	check_demand();
	check_lens();
	check_lens_history();
	check_cockpit();
	std::printf(g_failures ? "FAILED: %d checks\n" : "ALL CHECKS PASSED\n", g_failures);
	return g_failures ? 1 : 0;
}
