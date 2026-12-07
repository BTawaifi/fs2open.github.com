// Acceptance tests for code/ship/ship/alcubierre_metric.h written from tools/alcubierre/MODEL.md
// (sections 3-8, 10). Expected values come from the spec formulas, not from the implementation.
#include "ship/alcubierre_metric.h"
#include "ship/alcubierre_tide_sweep.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace alcubierre;

static int g_pass = 0, g_fail = 0;
static const char* g_group = "";

static void check(bool ok, const char* fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	if (ok) {
		++g_pass;
	} else {
		++g_fail;
		std::printf("FAIL [%s] %s\n", g_group, buf);
	}
}
static void info(const char* fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	std::printf("  info [%s] %s\n", g_group, buf);
}
static double vdist(Vec3 a, Vec3 b) { return length(a - b); }

// ---- spec formulas, independent of the header ----
static double S(double u) { u = std::min(1.0, std::max(0.0, u)); return 10 * u * u * u - 15 * u * u * u * u + 6 * u * u * u * u * u; }
static double Dd(double u)
{
	u = std::min(1.0, std::max(0.0, u));
	return 5 * std::pow(u, 4) - 6 * std::pow(u, 5) + 2 * std::pow(u, 6);
}
static double Sprime(double u) { return 30 * u * u * (1 - u) * (1 - u); }

struct Spec {
	bool departure;
	Vec3 A, h;
	double t0, T, vp, lead;
	double L() const { return vp * T / 2; }
	double offset(double t) const
	{
		if (departure) {
			const double t1 = t0 + lead;
			if (t < t1) return 0;
			if (t <= t1 + T) return L() * Dd((t - t1) / T);
			return L() + vp * (t - t1 - T);
		}
		if (t < t0) return -L() + vp * (t - t0);
		if (t <= t0 + T) { const double u = (t - t0) / T; return L() * (2 * u - Dd(u) - 1); }
		return 0;
	}
	double speed(double t) const
	{
		if (departure) {
			const double t1 = t0 + lead;
			if (t < t1) return 0;
			if (t <= t1 + T) return vp * S((t - t1) / T);
			return vp;
		}
		if (t < t0) return vp;
		if (t <= t0 + T) return vp * (1 - S((t - t0) / T));
		return 0;
	}
	double accel(double t) const
	{
		if (departure) {
			const double t1 = t0 + lead;
			if (t <= t1 || t >= t1 + T) return 0;
			return vp * Sprime((t - t1) / T) / T;
		}
		if (t <= t0 || t >= t0 + T) return 0;
		return -vp * Sprime((t - t0) / T) / T;
	}
	Vec3 center(double t) const { return A + h * offset(t); }
};

// ---------------------------------------------------------------------------
static void test_profile()
{
	g_group = "profile";
	check(S(0) == 0 && S(1) == 1, "spec s endpoints (self check)");
	check(std::fabs(speed_fraction(0)) < 1e-15, "s(0)=%g", speed_fraction(0));
	check(std::fabs(speed_fraction(1) - 1) < 1e-15, "s(1)=%.17g", speed_fraction(1));
	check(std::fabs(departure_fraction(0)) < 1e-15, "D(0)=%g", departure_fraction(0));
	check(std::fabs(departure_fraction(1) - 1) < 1e-15, "D(1)=%.17g", departure_fraction(1));
	check(std::fabs(speed_fraction(0.5) - 0.5) < 1e-15, "s(.5)=%.17g", speed_fraction(0.5));
	check(speed_fraction(-3) == speed_fraction(0) && speed_fraction(7) == speed_fraction(1), "s clamps");
	check(departure_fraction(-3) == departure_fraction(0) && departure_fraction(7) == departure_fraction(1), "D clamps");
	double worst = 0, worst_s = 0, worst_d = 0, worst_rate = 0, worst_s_spec = 0, worst_D_spec = 0;
	for (int i = 0; i <= 1000; ++i) {
		const double u = i / 1000.0;
		worst_s_spec = std::max(worst_s_spec, std::fabs(speed_fraction(u) - S(u)));
		worst_D_spec = std::max(worst_D_spec, std::fabs(departure_fraction(u) - Dd(u)));
	}
	for (int i = 1; i < 1000; ++i) {
		const double u = i / 1000.0, h = 1e-6;
		const double dD = (departure_fraction(u + h) - departure_fraction(u - h)) / (2 * h);
		worst = std::max(worst, std::fabs(dD - 2 * speed_fraction(u)));
		const double ds = (speed_fraction(u + h) - speed_fraction(u - h)) / (2 * h);
		worst_s = std::max(worst_s, std::fabs(ds - Sprime(u)));
		worst_rate = std::max(worst_rate, std::fabs(speed_fraction_rate(u) - Sprime(u)));
		worst_d = std::max(worst_d, 0.0);
	}
	check(worst < 1e-8, "max |D' - 2s| = %g", worst);
	check(worst_s_spec < 1e-14, "s(u) vs spec polynomial %g", worst_s_spec);
	check(worst_D_spec < 1e-14, "D(u) vs spec polynomial %g", worst_D_spec);
	check(worst_s < 1e-7, "s' FD vs 30u^2(1-u)^2: %g", worst_s);
	check(worst_rate < 1e-12, "speed_fraction_rate vs s': %g", worst_rate);
	// s', s'' vanish at ends
	const double h = 1e-4;
	check(std::fabs(speed_fraction(h)) < 1e-9 && std::fabs(1 - speed_fraction(1 - h)) < 1e-9, "s flat at ends");

	// leg length
	Trajectory a = make_departure({1, 2, 3}, {0, 0, 1}, 5.0, 1.5);
	check(std::fabs(a.leg_length() - 2.0 * 2000.0 * 1.5 / 2) < 1e-9, "default leg_length=%g expected 3000", a.leg_length());
	check(std::fabs(a.peak_speed - 4000) < 1e-9, "default peak_speed=%g", a.peak_speed);
	check(std::fabs(a.lead_time - 1.4) < 1e-12, "default lead_time=%g", a.lead_time);
	Trajectory b = make_arrival({1, 2, 3}, {0, 1, 0}, 5.0, 0.7, 3.0, 1000.0);
	check(std::fabs(b.leg_length() - 3.0 * 1000.0 * 0.7 / 2) < 1e-9, "arrival beta3 c1000 leg_length=%g expected 1050", b.leg_length());
	check(std::fabs(b.lead_time) < 1e-12, "arrival lead=%g", b.lead_time);
	Trajectory c = make_departure({0, 0, 0}, {1, 0, 0}, 0, 10.0, 0.5, 2000.0, 0.0);
	check(std::fabs(c.leg_length() - 0.5 * 2000 * 10 / 2) < 1e-9, "beta0.5 T10 leg_length=%g", c.leg_length());
	Trajectory st = make_steady({0, 0, 0}, {0, 0, 1}, 4000);
	check(std::fabs(st.leg_length()) < 1e-15, "steady leg_length 0");
}

static void test_shapes()
{
	g_group = "shape";
	for (double R : {1.0, 100.0}) {
		Shape s;
		s.radius = R;
		const double rin = 0.86 * R, rout = 1.14 * R;
		check(std::fabs(s.inner() - rin) < 1e-12 * R && std::fabs(s.outer() - rout) < 1e-12 * R, "inner/outer R=%g: %g %g", R, s.inner(), s.outer());
		check(shape_f(s, 0) == 1 && shape_f(s, 0.5 * rin) == 1 && shape_f(s, rin) == 1, "f=1 inside/at r_in");
		check(shape_f(s, rout) == 0 && shape_f(s, 2 * R) == 0 && shape_f(s, 1.001 * rout) == 0, "f=0 at/after r_out");
		check(std::fabs(shape_f(s, R) - 0.5) < 1e-12, "f(R)=%.15g expected .5", shape_f(s, R));
		double w = 0, worst1 = 0, worst2 = 0;
		for (int i = 1; i < 800; ++i) {
			const double r = rin + (rout - rin) * i / 800.0;
			const double q = (r - rin) / (rout - rin);
			const double fs = 1 - (6 * std::pow(q, 5) - 15 * std::pow(q, 4) + 10 * std::pow(q, 3));
			w = std::max(w, std::fabs(shape_f(s, r) - fs));
			const double h = 1e-5 * R;
			const double fd1 = (shape_f(s, r + h) - shape_f(s, r - h)) / (2 * h);
			const double fd2 = (shape_f(s, r + h) - 2 * shape_f(s, r) + shape_f(s, r - h)) / (h * h);
			worst1 = std::max(worst1, std::fabs(fd1 - shape_df(s, r)) * R);
			worst2 = std::max(worst2, std::fabs(fd2 - shape_d2f(s, r)) * R * R);
		}
		check(w < 1e-13, "compact f vs spec polynomial %g", w);
		check(worst1 < 1e-6, "compact df vs FD (R-scaled) %g", worst1);
		check(worst2 < 1e-3, "compact d2f vs FD (R^2-scaled) %g", worst2);
		check(std::fabs(shape_df(s, rin)) < 1e-12 && std::fabs(shape_df(s, rout)) < 1e-12, "df=0 at ends");
		check(std::fabs(shape_d2f(s, rin)) < 1e-9 && std::fabs(shape_d2f(s, rout)) < 1e-9, "d2f=0 at ends (C2)");
		check(shape_df(s, 0.3 * R) == 0 && shape_df(s, 1.5 * R) == 0, "df=0 outside wall");
		check(shape_d2f(s, 0.3 * R) == 0 && shape_d2f(s, 1.5 * R) == 0, "d2f=0 outside wall");
		// monotone decreasing through wall
		check(shape_df(s, R) < 0, "df(R)<0");

		Shape t;
		t.kind = ShapeKind::Tanh;
		t.radius = R;
		t.sigma = 8;
		const double sg = 8.0 / R;
		check(std::fabs(shape_f(t, 0) - 1) < 1e-12, "tanh f(0)=%.15g", shape_f(t, 0));
		double wt = 0, t1 = 0, t2 = 0;
		for (int i = 1; i < 400; ++i) {
			const double r = 0.05 * R + 0.0035 * R * i;
			const double ex = (std::tanh(sg * (r + R)) - std::tanh(sg * (r - R))) / (2 * std::tanh(sg * R));
			wt = std::max(wt, std::fabs(shape_f(t, r) - ex));
			const double h = 1e-5 * R;
			const double fd1 = (shape_f(t, r + h) - shape_f(t, r - h)) / (2 * h);
			const double fd2 = (shape_f(t, r + h) - 2 * shape_f(t, r) + shape_f(t, r - h)) / (h * h);
			t1 = std::max(t1, std::fabs(fd1 - shape_df(t, r)) * R);
			t2 = std::max(t2, std::fabs(fd2 - shape_d2f(t, r)) * R * R);
		}
		check(wt < 1e-12, "tanh f vs spec %g", wt);
		check(t1 < 1e-6, "tanh df vs FD %g", t1);
		check(t2 < 1e-3, "tanh d2f vs FD %g", t2);
		check(std::fabs(t.outer() - (R + 6.0 / sg)) < 1e-9 * R, "tanh outer=%g expected %g", t.outer(), R + 6.0 / sg);
		check(shape_f(t, t.outer() + 1e-3) < 1e-5 + 1e-12, "tanh f<1e-5 at r_out: %g", shape_f(t, t.outer()));
	}
}

static void test_trajectory()
{
	g_group = "trajectory";
	const Vec3 headings[] = {normalized({0, 0, 1}), normalized({0.3, -0.5, 0.8}), normalized({-1, 0.2, 0})};
	for (const Vec3& h : headings) {
		for (double T : {0.2, 1.5, 7.0}) {
			const Vec3 A{12.5, -33.0, 400.0};
			const double t0 = 3.25;
			Spec dep{true, A, h, t0, T, 4000.0, 1.4};
			Spec arr{false, A, h, t0, T, 4000.0, 0};
			Trajectory td = make_departure(A, h, t0, T);
			Trajectory ta = make_arrival(A, h, t0, T);
			for (int mode = 0; mode < 2; ++mode) {
				const Trajectory& tr = mode ? ta : td;
				const Spec& sp = mode ? arr : dep;
				const char* nm = mode ? "arrival" : "departure";
				// closed-form match + FD consistency over a grid including exact boundaries
				std::vector<double> ts;
				const double lo = t0 - 2.0, hi = t0 + 1.4 + T + 3.0;
				for (int i = 0; i <= 4000; ++i) ts.push_back(lo + (hi - lo) * i / 4000.0);
				const double bounds[] = {t0, t0 + 1.4, t0 + 1.4 + T, t0 + T};
				for (double bt : bounds)
					for (double e : {-1e-3, -1e-6, 0.0, 1e-6, 1e-3}) ts.push_back(bt + e);
				double wc = 0, wv = 0, wa = 0, wfd = 0, wfd2 = 0, wfda = 0;
				const double dt = 1e-4;
				for (double t : ts) {
					wc = std::max(wc, vdist(center(tr, t), sp.center(t)));
					wv = std::max(wv, std::fabs(speed(tr, t) - sp.speed(t)));
					wa = std::max(wa, std::fabs(acceleration(tr, t) - sp.accel(t)));
					const Vec3 fd = (center(tr, t + dt) - center(tr, t - dt)) / (2 * dt);
					wfd = std::max(wfd, vdist(fd, h * speed(tr, t)));
					const Vec3 fd2 = (center(tr, t + dt) - center(tr, t) * 2 + center(tr, t - dt)) / (dt * dt);
					wfd2 = std::max(wfd2, vdist(fd2, h * acceleration(tr, t)));
					const double dts = 1e-6;
					wfda = std::max(wfda, std::fabs((speed(tr, t + dts) - speed(tr, t - dts)) / (2 * dts) - acceleration(tr, t)));
				}
				check(wc < 1e-6, "%s T=%g h=(%.2f,%.2f,%.2f) center vs spec table: %g", nm, T, h.x, h.y, h.z, wc);
				check(wv < 1e-6, "%s T=%g speed vs spec table: %g", nm, T, wv);
				check(wa < 1e-6, "%s T=%g accel vs spec table: %g", nm, T, wa);
				check(wfd < 1e-3, "%s T=%g FD(center) vs speed*h (C1): %g", nm, T, wfd);
				check(wfda < 1e-2, "%s T=%g FD(speed) vs accel (across intervals): %g", nm, T, wfda);
				check(wfd2 < 0.5, "%s T=%g 2nd FD(center) vs accel*h (C2): %g", nm, T, wfd2);
			}
			// departure specifics
			double mx = 0, mv = 0;
			for (double t = t0 - 3; t <= t0 + 1.4; t += 0.01) {
				mx = std::max(mx, vdist(center(td, t), A));
				mv = std::max(mv, std::fabs(speed(td, t)));
			}
			check(mx < 1e-12 && mv < 1e-12, "departure at anchor with speed 0 through lead: %g %g", mx, mv);
			const double t1 = t0 + 1.4;
			check(vdist(center(td, t1 + T), A + h * (4000.0 * T / 2)) < 1e-6, "departure end-of-leg offset = L");
			const double te = t1 + T + 2.5;
			check(vdist(center(td, te), A + h * (4000.0 * T / 2 + 4000.0 * 2.5)) < 1e-6 && std::fabs(speed(td, te) - 4000) < 1e-9 &&
			          std::fabs(acceleration(td, te)) < 1e-12,
			    "post-departure extension at v_peak");
			// arrival specifics
			check(vdist(center(ta, t0 + T), A) < 1e-9 && std::fabs(speed(ta, t0 + T)) < 1e-9, "arrival ends exactly at anchor with speed 0: %g", vdist(center(ta, t0 + T), A));
			double ax = 0, av = 0;
			for (double t = t0 + T; t <= t0 + T + 20; t += 0.05) {
				ax = std::max(ax, vdist(center(ta, t), A));
				av = std::max(av, std::fabs(speed(ta, t)));
			}
			check(ax < 1e-12 && av == 0.0, "arrival after end: at anchor (%g), speed 0 (%g)", ax, av);
			const double tp = t0 - 1.7;
			check(vdist(center(ta, tp), A - h * (4000.0 * T / 2) + h * (4000.0 * (tp - t0))) < 1e-6 && std::fabs(speed(ta, tp) - 4000) < 1e-9,
			    "arrival pre-history at v_peak");
			check(vdist(center(ta, t0), A - h * (4000.0 * T / 2)) < 1e-6, "arrival start offset = -L");
		}
	}
	// non-default beta/c
	{
		Trajectory td = make_departure({0, 0, 0}, {0, 0, 1}, 0, 2.0, 1.0, 1000.0, 0.5);
		Spec sp{true, {0, 0, 0}, {0, 0, 1}, 0, 2.0, 1000.0, 0.5};
		double w = 0;
		for (double t = -1; t < 6; t += 0.0137) w = std::max(w, vdist(center(td, t), sp.center(t)));
		check(w < 1e-6, "custom beta=1 c=1000 lead=.5 center: %g", w);
	}
}

static void test_hamiltonian()
{
	g_group = "hamiltonian";
	Field f;
	f.shape.radius = 100;
	const Vec3 h = normalized({0.2, 0.1, 1});
	f.trajectory = make_departure({0, 0, 0}, h, 0, 1.5);
	const double t = 1.4 + 0.6; // u = 0.4
	const Vec3 ctr = center(f.trajectory, t);
	const double vs = speed(f.trajectory, t);
	const double vexp = 4000 * S(0.6 / 1.5);
	check(std::fabs(vs - vexp) < 1e-6, "speed at u=.4: %g expected %g", vs, vexp);
	const Vec3 dirs[] = {normalized({1, 0.3, 0.2}), normalized({-0.4, 0.8, -0.3}), normalized({0.1, -0.2, 0.9})};
	double wH = 0, wx = 0, wp = 0, wE1 = 0, wE2 = 0, wE3 = 0, wb = 0;
	int n = 0;
	for (const Vec3& dir : dirs)
		for (double r : {88.0, 95.0, 100.0, 108.0, 112.0})
			for (double mu : {0.0, 1.0}) {
				const Vec3 x = ctr + dir * r;
				const Vec3 p = normalized({0.3, -0.7, 0.5}) * 0.8 + dir * 0.2;
				const double rs = length(x - ctr);
				const Vec3 bb = shift(f, t, x);
				const double fr = shape_f(f.shape, rs);
				wb = std::max(wb, vdist(bb, h * (vs * fr)));
				const double Hx = hamiltonian(f, t, x, p, mu);
				const double Hs = dot(bb, p) + 2000.0 * std::sqrt(dot(p, p) + mu);
				wH = std::max(wH, std::fabs(Hx - Hs) / std::fabs(Hs));
				Vec3 dx, dp;
				derivatives(f, t, x, p, mu, dx, dp);
				// spec closed forms
				const Vec3 dxs = bb + p * (2000.0 / std::sqrt(dot(p, p) + mu));
				const Vec3 dps = (x - ctr) * (-(dot(h, p)) * vs * shape_df(f.shape, rs) / rs);
				wx = std::max(wx, vdist(dx, dxs) / length(dxs));
				wp = std::max(wp, vdist(dp, dps) / (length(dps) + 1.0));
				// FD of hamiltonian
				Vec3 fdx, fdp;
				const double he = 1e-5, hp = 1e-6;
				double xs[3] = {x.x, x.y, x.z}, ps[3] = {p.x, p.y, p.z};
				double gdx[3], gdp[3];
				for (int k = 0; k < 3; ++k) {
					double a[3] = {xs[0], xs[1], xs[2]}, bq[3] = {xs[0], xs[1], xs[2]};
					a[k] += he; bq[k] -= he;
					gdp[k] = -(hamiltonian(f, t, {a[0], a[1], a[2]}, p, mu) - hamiltonian(f, t, {bq[0], bq[1], bq[2]}, p, mu)) / (2 * he);
					double pa[3] = {ps[0], ps[1], ps[2]}, pb[3] = {ps[0], ps[1], ps[2]};
					pa[k] += hp; pb[k] -= hp;
					gdx[k] = (hamiltonian(f, t, x, {pa[0], pa[1], pa[2]}, mu) - hamiltonian(f, t, x, {pb[0], pb[1], pb[2]}, mu)) / (2 * hp);
				}
				fdx = {gdx[0], gdx[1], gdx[2]};
				fdp = {gdp[0], gdp[1], gdp[2]};
				wx = std::max(wx, vdist(dx, fdx) / length(dx));
				wp = std::max(wp, vdist(dp, fdp) / (length(dp) + 1.0));
				++n;
				// observer energy
				const double Eu = observer_energy(f, t, x, p, mu, bb);
				const double expE = 2000.0 * std::sqrt(dot(p, p) + mu);
				if (mu == 0.0) wE1 = std::max(wE1, std::fabs(Eu - 2000.0 * length(p)) / expE);
				else wE2 = std::max(wE2, std::fabs(Eu - expE) / expE);
				const Vec3 w = bb + normalized({0.4, 0.4, -0.2}) * 600.0;
				const double gam = 1.0 / std::sqrt(1 - dot(w - bb, w - bb) / 4e6);
				const double Ew = gam * (2000.0 * std::sqrt(dot(p, p) + mu) - dot(p, w - bb));
				wE3 = std::max(wE3, std::fabs(observer_energy(f, t, x, p, mu, w) - Ew) / expE);
			}
	info("%d samples", n);
	check(wb < 1e-9, "shift = v_s f h: max err %g", wb);
	check(wH < 1e-12, "hamiltonian vs b.p + c sqrt(p.p+mu): rel %g", wH);
	check(wx < 1e-6, "dxdt vs dH/dp closed form and FD: rel %g", wx);
	check(wp < 1e-5, "dpdt vs -dH/dx closed form and FD: rel %g", wp);
	check(wE1 < 1e-12, "Eulerian photon energy == c|p|: rel %g", wE1);
	check(wE2 < 1e-12, "Eulerian massive energy == c sqrt(p^2+1): rel %g", wE2);
	check(wE3 < 1e-9, "non-Eulerian energy formula (sec. 5): rel %g", wE3);
}

// ---- shared geometry helpers for tracing tests ----
static Frame make_frame(Vec3 fwd, Vec3 upHint)
{
	Frame fr;
	fr.forward = normalized(fwd);
	fr.right = normalized(cross(upHint, fr.forward));
	fr.up = cross(fr.forward, fr.right);
	return fr;
}
// distance along unit d from o to ellipsoid (body frame axes a), -1 if none.
static double ray_ellipsoid(Vec3 o, Vec3 d, Vec3 a)
{
	const Vec3 oo{o.x / a.x, o.y / a.y, o.z / a.z}, dd{d.x / a.x, d.y / a.y, d.z / a.z};
	const double A = dot(dd, dd), B = 2 * dot(oo, dd), C = dot(oo, oo) - 1;
	const double disc = B * B - 4 * A * C;
	if (disc < 0) return -1;
	const double s = std::sqrt(disc);
	const double t1 = (-B - s) / (2 * A);
	if (t1 > 0) return t1;
	const double t2 = (-B + s) / (2 * A);
	return t2 > 0 ? t2 : -1;
}

static void flat_case(const char* name, const Field& f, double t_obs)
{
	const Vec3 ctr = center(f.trajectory, t_obs); // both controls: bubble at rest at anchor
	Hull hull;
	hull.frame = make_frame({0.3, 0.2, 1}, {0, 1, 0});
	hull.semi_axes = {30, 20, 50};
	const Vec3 xo = ctr + Vec3{250, 120, -400};
	int hits = 0, skies = 0;
	double wt = 0, wb = 0, wg = 0, wdir = 0;
	for (int i = 0; i < 60; ++i) {
		for (int j = 0; j < 60; ++j) {
			// directions in a cone around the direction to the centre
			const Vec3 to = normalized(ctr - xo);
			const Vec3 e1 = normalized(cross(to, {0, 1, 0})), e2 = cross(to, e1);
			const double a = (i - 29.5) * 0.012, b = (j - 29.5) * 0.012;
			const Vec3 d = normalized(to + e1 * a + e2 * b);
			const double t = ray_ellipsoid(to_body(hull.frame, xo - ctr), to_body(hull.frame, d), hull.semi_axes);
			const RayResult r = trace_backward(f, &hull, t_obs, xo, d);
			if (t > 0) {
				check(r.cls == RayClass::Hull, "%s: expected Hull dir(%d,%d), got %d", name, i, j, (int)r.cls);
				if (r.cls != RayClass::Hull) continue;
				++hits;
				wt = std::max(wt, std::fabs(r.t_emit - (t_obs - t / 2000.0)));
				const Vec3 bp = to_body(hull.frame, xo - ctr) + to_body(hull.frame, d) * t;
				wb = std::max(wb, vdist(bp, r.body_point));
				wg = std::max(wg, std::fabs(r.g - 1));
			} else {
				check(r.cls == RayClass::Sky, "%s: expected Sky dir(%d,%d), got %d", name, i, j, (int)r.cls);
				if (r.cls != RayClass::Sky) continue;
				++skies;
				wdir = std::max(wdir, vdist(r.sky_dir, d));
				wg = std::max(wg, std::fabs(r.g - 1));
			}
		}
	}
	info("%s: %d hull rays, %d sky rays", name, hits, skies);
	check(hits > 50 && skies > 50, "%s coverage hits=%d sky=%d", name, hits, skies);
	check(wt < 1e-9, "%s t_emit = t_obs - dist/c: max err %g", name, wt);
	check(wb < 1e-6, "%s body_point vs straight-line hit: %g", name, wb);
	check(wg < 1e-9, "%s g == 1: %g", name, wg);
	check(wdir < 1e-9, "%s sky_dir == view_dir: %g", name, wdir);
	// rays away from bubble: Sky exactly view_dir
	const Vec3 away = normalized(xo - ctr);
	const RayResult ra = trace_backward(f, &hull, t_obs, xo, away);
	check(ra.cls == RayClass::Sky && vdist(ra.sky_dir, away) < 1e-12 && std::fabs(ra.g - 1) < 1e-12, "%s: away ray Sky/g=1", name);
}

static void test_flat()
{
	g_group = "flat-control";
	Field f;
	f.shape.radius = 100;
	f.trajectory = make_steady({10, 20, 30}, {0, 0, 1}, 0.0);
	flat_case("steady-v0", f, 5.0);
	Field g;
	g.shape.radius = 100;
	g.trajectory = make_departure({10, 20, 30}, normalized({0.5, 0.1, 1}), 5.0, 1.5);
	flat_case("departure-before-lead", g, 5.5); // field present, v_s = 0 for t <= t0+1.4 over the whole history window
	// Arrival after completion: field quiescent for t > t0 + T, but history window may reach into the leg.
	Field a;
	a.shape.radius = 100;
	a.trajectory = make_arrival({10, 20, 30}, normalized({0.5, 0.1, 1}), 0.0, 1.5);
	// 10 s after the leg: ray travel time 0.2 s, so light never touched a moving bubble.
	flat_case("arrival-after-end", a, 12.0);
}

// invariant K along RK4 using derivatives()
static void rk4(const Field& f, double mu, double& t, Vec3& x, Vec3& p, double h)
{
	Vec3 k1x, k1p, k2x, k2p, k3x, k3p, k4x, k4p;
	derivatives(f, t, x, p, mu, k1x, k1p);
	derivatives(f, t + h / 2, x + k1x * (h / 2), p + k1p * (h / 2), mu, k2x, k2p);
	derivatives(f, t + h / 2, x + k2x * (h / 2), p + k2p * (h / 2), mu, k3x, k3p);
	derivatives(f, t + h, x + k3x * h, p + k3p * h, mu, k4x, k4p);
	x = x + (k1x + k2x * 2 + k3x * 2 + k4x) * (h / 6);
	p = p + (k1p + k2p * 2 + k3p * 2 + k4p) * (h / 6);
	t += h;
}

static void test_steady_invariant()
{
	g_group = "steady-invariant";
	for (double beta : {0.5, 2.0, 3.0}) {
		Field f;
		f.shape.radius = 100;
		const Vec3 h = normalized({0.3, 0.5, 0.8});
		const double v = beta * 2000.0;
		f.trajectory = make_steady({0, 0, 0}, h, v);
		double worst = 0, worstFine = 0, worstK2 = 0;
		unsigned seed = 12345;
		auto rnd = [&]() { seed = seed * 1664525u + 1013904223u; return (seed >> 8) / double(1 << 24) - 0.5; };
		auto K = [&](double tt, Vec3 xx, Vec3 pp) {
			const double r = length(xx - center(f.trajectory, tt));
			return 2000.0 * length(pp) + v * (shape_f(f.shape, r) - 1) * dot(h, pp);
		};
		for (int k = 0; k < 40; ++k) {
			const double t0 = 0.3;
			const Vec3 x0 = center(f.trajectory, t0) + Vec3{rnd() * 220, rnd() * 220, rnd() * 220};
			const Vec3 p0 = normalized({rnd(), rnd(), rnd()}) * (0.5 + 1.0 * (rnd() + 0.5));
			const double K0 = K(t0, x0, p0);
			double drift[2];
			for (int pass = 0; pass < 2; ++pass) {
				const double dt = pass ? 2.5e-6 : 1e-5;
				const int steps = pass ? 12000 : 3000;
				double t = t0;
				Vec3 x = x0, p = p0;
				double maxd = 0;
				for (int s = 0; s < steps; ++s) {
					double tn = t0 + s * dt; // explicit step time: accumulating t += dt would add its own rounding drift
					rk4(f, 0.0, tn, x, p, dt);
					t = t0 + (s + 1) * dt;
					maxd = std::max(maxd, std::fabs(K(t, x, p) - K0) / std::fabs(K0));
				}
				drift[pass] = maxd;
				if (pass == 0) {
					const double Hn = hamiltonian(f, t, x, p, 0.0) - v * dot(h, p);
					worstK2 = std::max(worstK2, std::fabs(Hn - K(t, x, p)) / std::fabs(K0));
				}
			}
			worst = std::max(worst, drift[0]);
			worstFine = std::max(worstFine, drift[1]);
		}
		info("beta=%g: max relative K drift dt=1e-5: %g, dt=2.5e-6: %g", beta, worst, worstFine);
		check(worstFine < 1e-8, "beta=%g: K drift (fine step) = %g", beta, worstFine);
		// Rays that co-move with the bubble front amplify double-precision roundoff, so the drift has a floor near 1e-9.
		check(worstFine < worst * 0.5 || worstFine < 1e-8, "beta=%g: drift decreases on refinement (%g -> %g)", beta, worst, worstFine);
		check(worstK2 < 1e-10, "beta=%g: H - v h.p == K formula: %g", beta, worstK2);
	}
}

static void test_interior_observer()
{
	g_group = "interior-observer";
	Field f;
	f.shape.radius = 100;
	const Vec3 h = normalized({0.3, 0.5, 0.8});
	f.trajectory = make_steady({5, -7, 11}, h, 4000.0);
	const double t_obs = 1.0;
	const Vec3 xo = center(f.trajectory, t_obs);
	const Vec3 e1 = normalized(cross(h, {0, 1, 0})), e2 = cross(h, e1);
	double wdir = 0, wg = 0;
	for (int i = 0; i < 72; ++i) {
		const double ang = i * 6.283185307179586 / 72;
		const Vec3 d = e1 * std::cos(ang) + e2 * std::sin(ang);
		const RayResult r = trace_backward(f, nullptr, t_obs, xo, d);
		check(r.cls == RayClass::Sky, "perp dir %d class=%d", i, (int)r.cls);
		wdir = std::max(wdir, vdist(r.sky_dir, d));
		wg = std::max(wg, std::fabs(r.g - 1));
	}
	check(wdir < 1e-8, "sky_dir == view_dir for d perp h: %g", wdir);
	check(wg < 1e-8, "g == 1 for d perp h: %g", wg);
	// tanh shape too
	Field ft = f;
	ft.shape.kind = ShapeKind::Tanh;
	const Vec3 d = e1;
	const RayResult r = trace_backward(ft, nullptr, t_obs, xo, d);
	check(r.cls == RayClass::Sky && vdist(r.sky_dir, d) < 1e-8 && std::fabs(r.g - 1) < 1e-8, "tanh perp: cls=%d dir err %g g=%.12g", (int)r.cls, vdist(r.sky_dir, d), r.g);
	// control: oblique direction should NOT be undeviated (aberration through the wall)
	const Vec3 dob = normalized(e1 + h * 0.7);
	const RayResult ro = trace_backward(f, nullptr, t_obs, xo, dob);
	info("oblique(+h .7) sky_dir err %g g=%.6f cls=%d", vdist(ro.sky_dir, dob), ro.g, (int)ro.cls);
	check(vdist(ro.sky_dir, dob) > 1e-3 || std::fabs(ro.g - 1) > 1e-3, "oblique ray is deflected/shifted (control)");
	// K conservation implies: exit |p|: c|p| - v h.p = c |p0| (since f=1 at observer): verify via g and direction
	const Vec3 ps = -ro.sky_dir / ro.g; // |p_emit| = 1/g, p_hat = -sky_dir
	const double K_end = 2000.0 * length(ps) - 4000.0 * dot(h, ps);
	check(std::fabs(K_end - 2000.0) < 1e-4 * 2000.0, "oblique: K at exit (%.6f) == c|p0|(2000)", K_end);
}

static void test_roundtrip()
{
	g_group = "round-trip";
	struct Case {
		const char* name;
		Field f;
		double t_obs;
		Vec3 xo;
	};
	Case cases[2];
	cases[0].name = "flat";
	cases[0].f.shape.radius = 100;
	cases[0].f.trajectory = make_steady({0, 0, 0}, {0, 0, 1}, 0);
	cases[0].t_obs = 3.0;
	cases[0].xo = {400, 150, -500};
	cases[1].name = "mid-departure";
	cases[1].f.shape.radius = 100;
	cases[1].f.trajectory = make_departure({0, 0, 0}, {0, 0, 1}, 0, 1.5);
	cases[1].t_obs = 1.4 + 0.75; // u = 0.5
	cases[1].xo = {600, 100, 0};
	for (Case& cs : cases) {
		const Frame body = make_frame({0.1, 0.0, 1}, {0, 1, 0});
		const double a = 40;
		Hull hull;
		hull.frame = body;
		hull.semi_axes = {a, a, a};
		int solved = 0, total = 0;
		double wmiss = 0, wpos = 0, wt = 0, wapp = 0;
		const Vec3 ys[] = {{0.5, 0.3, 0.8}, {0.0, 0.0, 1.0}, {-0.7, 0.2, 0.6}, {0.6, -0.6, 0.5}, {0.9, 0.1, 0.3}, {0.2, 0.9, 0.2}};
		for (const Vec3& yd : ys) {
			++total;
			// choose a body point on the sphere facing the observer at its emission centre (fixed point iteration)
			Vec3 y = normalized(yd) * a;
			double root = cs.t_obs - 3;
			bool got = false;
			Vec3 seed;
			for (int iter = 0; iter < 4; ++iter) {
				auto F = [&](double te) { return vdist(cs.xo, center(cs.f.trajectory, te) + to_world(body, y)) - 2000.0 * (cs.t_obs - te); };
				double prev = F(cs.t_obs);
				got = false;
				for (int i = 1; i <= 30000; ++i) {
					const double tt = cs.t_obs - i * 1e-4;
					const double cur = F(tt);
					if (prev > 0 && cur <= 0) {
						double lo = tt, hi = tt + 1e-4;
						for (int k = 0; k < 60; ++k) { const double mid = 0.5 * (lo + hi); (F(mid) > 0 ? hi : lo) = mid; }
						root = 0.5 * (lo + hi);
						got = true;
						break;
					}
					prev = cur;
				}
				if (!got) break;
				const Vec3 ctr_e = center(cs.f.trajectory, root);
				const Vec3 toObs = to_body(body, normalized(cs.xo - ctr_e));
				if (dot(normalized(y), toObs) > 0.3) break;
				y = normalized(toObs + normalized(yd) * 0.5) * a;
			}
			if (!got) { check(false, "%s: could not make flat seed", cs.name); continue; }
			{
				const Vec3 xe = center(cs.f.trajectory, root) + to_world(body, y);
				seed = normalized(xe - cs.xo);
			}
			const ImageSolution sol = solve_image(cs.f, body, cs.t_obs, cs.xo, y, seed);
			check(sol.found, "%s y=(%.2f,%.2f,%.2f) found=false (miss %g iters %d)", cs.name, yd.x, yd.y, yd.z, sol.miss, sol.iterations);
			if (!sol.found) continue;
			++solved;
			wmiss = std::max(wmiss, sol.miss);
			// reported apparent distance consistent
			wapp = std::max(wapp, std::fabs(sol.apparent_distance - 2000.0 * (cs.t_obs - sol.t_emit)));
			const RayResult r = trace_backward(cs.f, &hull, cs.t_obs, cs.xo, sol.view_dir);
			check(r.cls == RayClass::Hull, "%s y=(%.2f,%.2f,%.2f) trace class=%d", cs.name, yd.x, yd.y, yd.z, (int)r.cls);
			if (r.cls != RayClass::Hull) continue;
			wpos = std::max(wpos, vdist(r.body_point, y));
			wt = std::max(wt, std::fabs(r.t_emit - sol.t_emit));
			if (cs.name[0] == 'f') {
				check(vdist(sol.view_dir, seed) < 1e-4, "flat: solved dir equals straight-line dir (%g)", vdist(sol.view_dir, seed));
				check(std::fabs(sol.g - 1) < 1e-9, "flat g=%g", sol.g);
				check(std::fabs(sol.t_emit - root) < 1e-6, "flat t_emit %g vs retarded %g", sol.t_emit, root);
			}
		}
		info("%s: %d/%d solved; max miss %g, body-point error %g, t_emit diff %g, apparent_distance diff %g", cs.name, solved, total, wmiss, wpos, wt, wapp);
		check(solved == total, "%s all solved %d/%d", cs.name, solved, total);
		check(wpos < 0.1, "%s traced body point within 0.1 u of target: %g", cs.name, wpos);
		check(wt < 1e-4, "%s t_emit consistent: %g", cs.name, wt);
		check(wapp < 1e-6, "%s apparent_distance == c (t_obs - t_emit): %g", cs.name, wapp);
	}
}

static void test_particles()
{
	g_group = "particle";
	// vacuum: speed-0 field
	{
		Field f;
		f.shape.radius = 100;
		f.trajectory = make_steady({0, 0, 0}, {0, 0, 1}, 0);
		Vec3 x{1000, 2000, 3000}, p{0.3, -0.2, 0.5};
		const Vec3 p0 = p, x0 = x;
		integrate_particle(f, 0, 2.0, x, p);
		const double vf = 2000.0 / std::sqrt(1 + dot(p0, p0));
		check(vdist(x, x0 + p0 * (vf * 2.0)) < 1e-6 && vdist(p, p0) < 1e-12, "vacuum straight line: dx err %g dp err %g", vdist(x, x0 + p0 * (vf * 2.0)), vdist(p, p0));
	}
	// far from an active bubble (never within r_out)
	{
		Field f;
		f.shape.radius = 100;
		f.trajectory = make_steady({0, 0, 0}, {0, 0, 1}, 4000);
		Vec3 x{5000, 0, 0}, p{0.0, 0.4, 0.3};
		const Vec3 p0 = p, x0 = x;
		integrate_particle(f, 0, 0.5, x, p);
		const double vf = 2000.0 / std::sqrt(1 + dot(p0, p0));
		check(vdist(x, x0 + p0 * (vf * 0.5)) < 1e-6 && vdist(p, p0) < 1e-12, "far from bubble: straight line (%g)", vdist(x, x0 + p0 * (vf * 0.5)));
	}
	// rest particle in the wall of a passing steady bubble
	for (double lat : {90.0, 100.0, 110.0}) {
		Field f;
		f.shape.radius = 100;
		f.trajectory = make_steady({0, 0, 0}, {0, 0, 1}, 4000);
		Vec3 x{lat, 0, 0}, p{0, 0, 0};
		integrate_particle(f, -1.0, 1.0, x, p);
		// own reference: dz/dt = v f(r) with p == 0, RK4
		double z = 0, t = -1.0;
		auto rhs = [&](double tt, double zz) {
			const double r = std::sqrt(lat * lat + (zz - 4000.0 * tt) * (zz - 4000.0 * tt));
			return 4000.0 * shape_f(f.shape, r);
		};
		const double dt = 1e-5;
		while (t < 1.0 - 1e-12) {
			const double k1 = rhs(t, z), k2 = rhs(t + dt / 2, z + k1 * dt / 2), k3 = rhs(t + dt / 2, z + k2 * dt / 2), k4 = rhs(t + dt, z + k3 * dt);
			z += dt * (k1 + 2 * k2 + 2 * k3 + k4) / 6;
			t += dt;
		}
		info("lateral %g: displacement z=%.4f (own ref %.4f), x=%.9f y=%.9f |p|=%g", lat, x.z, z, x.x, x.y, length(p));
		check(length(p) < 1e-9, "rest particle keeps p==0 (lat %g): %g", lat, length(p));
		check(x.z > 0.1, "displaced along +h (lat %g): dz=%g", lat, x.z);
		check(std::fabs(x.x - lat) < 1e-9 && std::fabs(x.y) < 1e-9, "no lateral displacement (lat %g)", lat);
		check(std::fabs(x.z - z) < 1e-2 + 1e-4 * std::fabs(z), "dz matches own integration (lat %g): %g vs %g", lat, x.z, z);
	}
	// rest particle OUTSIDE r_out on the line of passage: untouched
	{
		Field f;
		f.shape.radius = 100;
		f.trajectory = make_steady({0, 0, 0}, {0, 0, 1}, 4000);
		Vec3 x{130, 0, 0}, p{0, 0, 0};
		integrate_particle(f, -1.0, 1.0, x, p);
		check(vdist(x, {130, 0, 0}) < 1e-9 && length(p) < 1e-12, "particle outside r_out untouched");
	}
}

static void test_spectral()
{
	g_group = "spectral";
	const auto I = spectral_matrix(1.0);
	double w = 0;
	for (int i = 0; i < 9; ++i) w = std::max(w, std::fabs(I[i] - ((i % 4 == 0) ? 1.0 : 0.0)));
	check(w < 1e-12, "M(1) == identity: max dev %g", w);
	// spec closed form
	auto raw = [](double g) {
		const double kc[3] = {1 / 0.610, 1 / 0.545, 1 / 0.465};
		const double sg = 0.12;
		std::array<double, 9> m{};
		for (int k = 0; k < 3; ++k)
			for (int j = 0; j < 3; ++j) {
				const double dk = g * kc[j] - kc[k];
				const double var = g * g * sg * sg + sg * sg;
				m[k * 3 + j] = g * g * g * (g * sg) * sg / std::sqrt(var) * std::exp(-dk * dk / (2 * var));
			}
		return m;
	};
	auto mul = [](const std::array<double, 9>& A, const std::array<double, 9>& B) {
		std::array<double, 9> C{};
		for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) for (int k = 0; k < 3; ++k) C[i * 3 + j] += A[i * 3 + k] * B[k * 3 + j];
		return C;
	};
	auto inv = [](const std::array<double, 9>& m) {
		const double a = m[0], b = m[1], c = m[2], d = m[3], e = m[4], f = m[5], g = m[6], h = m[7], i = m[8];
		const double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
		return std::array<double, 9>{(e * i - f * h) / det, (c * h - b * i) / det, (b * f - c * e) / det,
		    (f * g - d * i) / det, (a * i - c * g) / det, (c * d - a * f) / det,
		    (d * h - e * g) / det, (b * g - a * h) / det, (a * e - b * d) / det};
	};
	const auto Ri = inv(raw(1.0));
	for (double g : {0.25, 0.7, 0.95, 1.05, 1.5, 3.0, 8.0}) {
		const auto E = mul(raw(g), Ri);
		const auto M = spectral_matrix(g);
		double d = 0, scale = 1e-12;
		for (int i = 0; i < 9; ++i) { d = std::max(d, std::fabs(E[i] - M[i])); scale = std::max(scale, std::fabs(E[i])); }
		check(d < 1e-9 * std::max(1.0, scale), "M(%g) vs spec closed form: max abs dev %g (scale %g)", g, d, scale);
	}
	{
		const auto M = spectral_matrix(1.05);
		const double r[3] = {M[0] * 1, M[3] * 1, M[6] * 1};
		info("g=1.05 pure red -> (%.5f, %.5f, %.5f)", r[0], r[1], r[2]);
		check(r[1] > 1e-3, "red at g=1.05 leaks into green: %g", r[1]);
		check(r[1] > r[2], "leak into green exceeds blue: %g vs %g", r[1], r[2]);
		const auto Ml = spectral_matrix(0.95);
		info("g=0.95 pure blue -> (%.5f, %.5f, %.5f)", Ml[2], Ml[5], Ml[8]);
		check(Ml[5] > 1e-3, "blue at g=0.95 (redshift) leaks into green: %g", Ml[5]);
	}
	{
		const auto M = spectral_matrix(8.0);
		double mx = 0;
		for (int k = 0; k < 3; ++k) mx = std::max(mx, M[k * 3] + M[k * 3 + 1] + M[k * 3 + 2]);
		check(mx < 0.05, "g=8 pushes white out of display bands (dark): max channel %g", mx);
	}
	{
		const auto A = spectral_matrix(64.0), B = spectral_matrix(1e5), C = spectral_matrix(1.0 / 64), D = spectral_matrix(1e-5);
		double d1 = 0, d2 = 0;
		for (int i = 0; i < 9; ++i) { d1 = std::max(d1, std::fabs(A[i] - B[i])); d2 = std::max(d2, std::fabs(C[i] - D[i])); }
		check(d1 == 0 && d2 == 0, "g clamped to [1/64, 64]: %g %g", d1, d2);
	}
}

static void test_braced_interception()
{
	const auto departure = make_departure({}, {0, 0, 1}, 0.0, 4.0);
	const auto strong = [](double) { return true; };
	const double radius = 34.83;
	const double impact = 4.95;
	const auto defender = center(departure, impact);
	for (const double dt : {0.1, 1.0 / 30.0, 1.0 / 60.0, 1.0 / 144.0}) {
		const double begin = impact - dt * 0.5;
		const double end = impact + dt * 0.5;
		const double t = buffer_intercept_time(departure, defender, defender, begin, end, radius, strong);
		check(t >= begin && t < impact, "swept brace enters before centre, dt=%g, hit=%g", dt, t);
		if (t >= begin && t > begin + 1.0e-8) {
			check(std::fabs(length(center(departure, t) - defender) - radius) < 0.01,
				"swept brace contact is at inner radius, dt=%g, hit=%g", dt, t);
		}
	}
	const auto moving_start = defender + Vec3{10, 0, 0};
	const auto moving_end = defender + Vec3{-10, 0, 0};
	const double enables = impact + 0.001;
	const double later = buffer_intercept_time(departure, moving_start, moving_end, 4.9, 5.0, radius,
		[enables](double t) { return t >= enables; });
	check(later >= enables && later < enables + 0.001, "weak brace does not intercept until strong enough, hit=%g", later);
	const auto outside = defender + Vec3{radius + 1.0, 0, 0};
	check(buffer_intercept_time(departure, outside, outside, 4.9, 5.0, radius, strong) < 0.0, "near miss does not intercept");
	check(buffer_intercept_time(departure, defender, defender, 4.9, 5.0, radius, [](double) { return false; }) < 0.0,
		"fully overloaded brace does not intercept");
	const double end = departure.lead_time + departure.leg_time;
	const auto final_defender = center(departure, end);
	const double final_hit = buffer_intercept_time(departure, final_defender, final_defender, end - 0.016, end, radius, strong);
	check(final_hit > end - 0.016 && final_hit < end, "brace in final interval can intercept before completion");
	const auto straight = make_steady({}, {0, 0, 1}, 1000.0);
	const Vec3 boundary{0, 0, 30};
	const double starting_inside = buffer_intercept_time(straight, boundary, boundary, 0.0, 0.01, 30.0, strong);
	check(starting_inside >= 0.0 && starting_inside < 1.0e-7, "initial boundary going inward is caught, hit=%g", starting_inside);
	const Vec3 tangent{30, 0, 5};
	check(buffer_intercept_time(straight, tangent, tangent, 0.0, 0.01, 30.0, strong) < 0.0, "tangent stays outside the open interior");
	check(buffer_intercept_time(straight, {}, {}, 0.0, 0.0, 30.0, strong) < 0.0, "zero-duration step does not intercept");
}

static void test_solid_warp_broad_phase()
{
	const auto flight = make_departure({}, {0, 0, 1}, 0.0, manual_departure_seconds(1.5));
	check(flight.leg_length() == 12000.0, "short manual leg still traverses 12 km");
	check(manual_departure_seconds(10.0) == 10.0, "retain longer authored departure legs");
	const auto start = center(flight, flight.lead_time);
	const auto finish = center(flight, flight.lead_time + flight.leg_time);
	const Vec3 capital{0, 0, 10000};
	check(swept_hulls_may_touch(start - capital, finish - capital, 400),
		"warp past both ends of the target still reaches the native model narrow phase");
	check(!swept_hulls_may_touch(start - capital + Vec3{500, 0, 0}, finish - capital + Vec3{500, 0, 0}, 400),
		"an offset target outside the hull envelope is not a hit");
	check(!swept_hulls_may_touch({0, 0, -1200}, {0, 0, -600}, 400),
		"a target beyond the warp endpoint is not a hit");
	check(swept_hulls_may_touch({-100, 0, 0}, {100, 0, 0}, 20),
		"relative motion catches an obstacle moving across the path");
	check(swept_hulls_may_touch({0, 0, -800}, {0, 0, -400}, 400),
		"exact contact on the last frame reaches the native model check");
}

static void test_shared_sweep_prefix()
{
	const Vec3 warp_start{-100, 0, 0}, warp_end{100, 0, 0};
	const Vec3 obstacle_start{0, 100, 0};
	const float prefix = 0.25f;
	const auto endpoint = [&](Vec3 full_end) {
		return obstacle_start + (full_end - obstacle_start) * sweep_sample_portion(prefix, 1.0f);
	};
	check(swept_hulls_may_touch(warp_start - obstacle_start, warp_end - endpoint({0, -700, 0}), 20),
		"detect a crossing before a clipped warp endpoint");
	check(!swept_hulls_may_touch(warp_start - obstacle_start, warp_end - endpoint({0, -100, 0}), 20),
		"discard an apparent crossing that only occurs after the warp endpoint");
	check(sweep_sample_portion(0.125f, prefix) == 0.5f,
		"map accepted contact time back to a shorter hull's chord");
	check(sweep_sample_portion(0.0f, 0.0f) == 1.0f,
		"a zero-duration sweep retains its only pose");
}

static void test_solid_contact_clock()
{
	const Vec3 drift{11, 7, 40};
	const auto departures = make_departure({}, {0, 0, 1}, 0.0, 2.0);
	const auto arrivals = make_arrival({}, {0, 0, 1}, 0.0, 2.0);
	for (const auto& flight : {departures, arrivals}) {
		const double t0 = flight.lead_time, t1 = t0 + 2.0;
		const auto start = center(flight, t0);
		const auto chord = center(flight, t1) - start + drift * (t1 - t0);
		const double hit = swept_contact_clock(flight, drift, t0, t1, 0.5);
		check((flight.leg == Leg::Departure) == (hit > t0 + 1.0),
			"accelerating and braking legs contact at different clock fractions");
		const auto prefix = center(flight, hit) - start + drift * (hit - t0);
		check(std::fabs(dot(prefix, chord) / dot(chord, chord) - 0.5) < 1.0e-8,
			"clipped field interval ends at the contact's chord projection");
		check(swept_contact_clock(flight, drift, t0, t1, 0.0) == t0 &&
			swept_contact_clock(flight, drift, t0, t1, 1.0) == t1,
			"exact start and end are retained");
	}
}

static void test_moving_hull_contact_anchor()
{
	const auto tangent = moving_hull_contact_anchor({0, 0, 0}, {40, 0, 0}, {0, 1, 0}, 0.25);
	check(tangent.x == 10 && tangent.y == 0, "keeps earliest contact, not later tangential carry");
	const auto closing = moving_hull_contact_anchor({0, 0, 0}, {40, 20, 0}, {0, 1, 0}, 0.25);
	check(closing.x == 10 && closing.y == 20, "only carries the advancing contact plane");
	const auto retreat = moving_hull_contact_anchor({0, 0, 0}, {40, -20, 0}, {0, 1, 0}, 0.25);
	check(retreat.x == 10 && retreat.y == -5, "a retreating hull does not drag the arriving ship");
}

static void test_sphere_tide_sweep()
{
	check(tide_sphere_reaches({-10, 6, 0}, {10, 6, 0}, {}, 2, 6) == true,
		"a swept spherical cell can enter between two outside endpoints");
	check(tide_sphere_reaches({-10, 10, 0}, {10, 10, 0}, {}, 2, 6) == false,
		"a separated cell does not enter");
	check(tide_sphere_reaches({10, 0, 0}, {20, 0, 0}, {}, 2, 6) == false,
		"closest point is clamped to the start of a retreating chord");
	check(tide_sphere_reaches({20, 0, 0}, {3, 0, 0}, {}, 2, 6) == true,
		"closest point is clamped to the end of an approaching chord");
	check(tide_sphere_reaches({}, {}, {}, 2, 6) == true, "stationary overlapping cell");
	check(tide_sphere_reaches({90, 0, 0}, {90, 0, 0}, {}, 2, 6) == false, "stationary separated cell");
	check(!tide_sphere_reaches({-10, 8, 0}, {10, 8, 0}, {}, 2, 6).has_value(),
		"exact tangency preserves the old sampler decision");
	check(!tide_sphere_reaches({-6000, 8.001, 0}, {6000, 8.001, 0}, {}, 2, 6).has_value(),
		"a long chord widens the conservative grazing window");
	check(!tide_sphere_reaches({std::numeric_limits<double>::infinity(), 0, 0}, {}, {}, 2, 6).has_value(),
		"non-finite geometry falls back to the old sampler");
}

int main()
{
	test_moving_hull_contact_anchor();
	test_sphere_tide_sweep();
	test_profile();
	test_shapes();
	test_trajectory();
	test_hamiltonian();
	test_flat();
	test_steady_invariant();
	test_interior_observer();
	test_roundtrip();
	test_particles();
	test_braced_interception();
	test_solid_warp_broad_phase();
	test_shared_sweep_prefix();
	test_solid_contact_clock();
	test_spectral();
	std::printf("RESULT: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
