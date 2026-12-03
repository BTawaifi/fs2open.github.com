// CPU reference solver for the Alcubierre transit model (tools/alcubierre/MODEL.md).
// Shares code/ship/alcubierre_metric.h with the engine. Writes PPM frames, a sparse ray log
// and a JSON summary to the output directory (default build/alcubierre-reference).

#include "../../../code/ship/alcubierre_metric.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace alcubierre;
namespace fs = std::filesystem;

namespace {

constexpr double kPi = 3.14159265358979323846;

struct FrameSpec {
	std::string label;
	double t;
};

struct Scenario {
	std::string name;
	std::string group;
	Field field;
	Hull hull;
	bool has_hull = true;
	double hull_exist_min = -1e30; // hull emits only at or after this time
	Vec3 obs;
	Vec3 forward{0, 0, 1};
	Vec3 up{0, 1, 0};
	double fov_deg = 60;
	std::vector<FrameSpec> frames;
	// Departure only: gameplay despawn time (end of the leg).
	bool departure = false;
	double despawn_time = 0;
	bool arrival = false;
	double arrival_complete = 0;
};

struct Config {
	Vec3 semi{170, 130, 560};
	double length = 0; // 0 = 2 * semi.z
	int size = 192;
	std::string out = "build/alcubierre-reference";
	double beta = 2.0;
	int ray_log_stride = 16;
};

struct Counts {
	long sky = 0, hull = 0, horizon = 0;
	long wall_steps = 0;
	long wall_crossings = 0;
};

struct Camera {
	Vec3 pos, right, up, forward;
	double tan_half;
};

Camera make_camera(const Scenario& s)
{
	Camera c;
	c.pos = s.obs;
	c.forward = normalized(s.forward);
	c.right = normalized(cross(c.forward, s.up));
	c.up = cross(c.right, c.forward);
	c.tan_half = std::tan(0.5 * s.fov_deg * kPi / 180.0);
	return c;
}

Vec3 pixel_direction(const Camera& c, int x, int y, int size)
{
	const double u = ((x + 0.5) / size * 2.0 - 1.0) * c.tan_half;
	const double v = (1.0 - (y + 0.5) / size * 2.0) * c.tan_half;
	return normalized(c.forward + c.right * u + c.up * v);
}

double smooth_line(double distance, double half_width)
{
	return std::clamp(1.0 - distance / half_width, 0.0, 1.0);
}

Vec3 hsv_to_rgb(double h, double s, double v)
{
	h = h - std::floor(h);
	const double hh = h * 6.0;
	const int i = static_cast<int>(hh);
	const double f = hh - i;
	const double p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
	switch (i % 6) {
	case 0: return {v, t, p};
	case 1: return {q, v, p};
	case 2: return {p, v, t};
	case 3: return {p, q, v};
	case 4: return {t, p, v};
	default: return {v, p, q};
	}
}

struct Fiducial {
	Vec3 dir;
	double radius_deg;
	Vec3 color;
};

const std::vector<Fiducial>& fiducials()
{
	static const std::vector<Fiducial> list = {
		{normalized({0, 0, 1}), 4.5, {1.0, 0.25, 0.2}},
		{normalized({0, 0, -1}), 4.5, {0.2, 0.5, 1.0}},
		{normalized({1, 0, 0}), 4.5, {0.2, 1.0, 0.3}},
		{normalized({-1, 0, 0}), 4.5, {1.0, 0.9, 0.2}},
		{normalized({0, 1, 0}), 4.5, {1.0, 1.0, 1.0}},
		{normalized({0.5, 0.3, 0.8}), 3.0, {0.9, 0.3, 0.9}},
		{normalized({-0.6, -0.2, 0.75}), 3.0, {0.3, 0.9, 0.9}},
	};
	return list;
}

// Directional sky: latitude/longitude grid with coloured meridians and fiducial discs.
Vec3 sky_color(Vec3 dir)
{
	const double lat = std::asin(std::clamp(dir.y, -1.0, 1.0)) * 180.0 / kPi;
	double lon = std::atan2(dir.x, dir.z) * 180.0 / kPi;
	Vec3 col{0.015, 0.02, 0.04};
	for (const Fiducial& f : fiducials()) {
		const double ang = std::acos(std::clamp(dot(dir, f.dir), -1.0, 1.0)) * 180.0 / kPi;
		if (ang < f.radius_deg) {
			const double shade = 0.55 + 0.45 * std::sqrt(1.0 - (ang / f.radius_deg) * (ang / f.radius_deg));
			return f.color * shade;
		}
	}
	const double lat_step = 15.0;
	const double lat_d = std::fabs(lat - std::round(lat / lat_step) * lat_step);
	const double cos_lat = std::max(std::sqrt(std::max(0.0, 1.0 - dir.y * dir.y)), 0.05);
	const double lon_d = std::fabs(lon - std::round(lon / 15.0) * 15.0) * cos_lat;
	const double lat_w = smooth_line(lat_d, 0.35);
	const double lon_w = smooth_line(lon_d, 0.35);
	if (lat_w > 0) col = col + Vec3{0.55, 0.55, 0.55} * lat_w * (std::fabs(lat) < 0.5 ? 1.5 : 1.0);
	if (lon_w > 0) {
		const int idx = static_cast<int>(std::lround(lon / 15.0));
		const Vec3 mc = hsv_to_rgb(idx / 24.0, 0.85, 0.95);
		col = col + mc * lon_w * 0.9;
	}
	return col;
}

Vec3 hull_color(const Hull& h, Vec3 body_point, bool& unused)
{
	(void)unused;
	const Vec3 n{body_point.x / h.semi_axes.x, body_point.y / h.semi_axes.y, body_point.z / h.semi_axes.z};
	const double theta = std::atan2(n.x, n.z) * 180.0 / kPi;
	const double phi = std::asin(std::clamp(n.y / std::max(length(n), 1e-9), -1.0, 1.0)) * 180.0 / kPi;
	const int ci = static_cast<int>(std::floor(theta / 20.0)) + static_cast<int>(std::floor(phi / 20.0));
	Vec3 albedo = (ci & 1) ? Vec3{0.80, 0.78, 0.72} : Vec3{0.30, 0.30, 0.34};
	if (n.z > 0.93) albedo = {0.95, 0.15, 0.85};
	if (n.z < -0.93) albedo = {0.95, 0.55, 0.1};
	if (n.y > 0.93) albedo = {0.1, 0.85, 0.95};
	const Vec3 normal_body = normalized({body_point.x / (h.semi_axes.x * h.semi_axes.x),
		body_point.y / (h.semi_axes.y * h.semi_axes.y), body_point.z / (h.semi_axes.z * h.semi_axes.z)});
	const Vec3 normal = to_world(h.frame, normal_body);
	const double lambert = std::max(0.0, dot(normal, normalized({0.4, 0.7, -0.5})));
	return albedo * (0.35 + 0.65 * lambert);
}

struct Shaded {
	RayResult ray;
	Vec3 color;
};

Shaded shade_ray(const Scenario& s, double t, Vec3 d, const TraceOptions& opt)
{
	const Hull* hull = s.has_hull ? &s.hull : nullptr;
	Shaded out;
	out.ray = trace_backward(s.field, hull, t, s.obs, d, opt);
	if (out.ray.cls == RayClass::Hull && out.ray.t_emit < s.hull_exist_min) {
		out.ray = trace_backward(s.field, nullptr, t, s.obs, d, opt);
	}
	bool unused = false;
	Vec3 base = out.ray.cls == RayClass::Hull ? hull_color(s.hull, out.ray.body_point, unused) : sky_color(out.ray.sky_dir);
	out.color = std::fabs(out.ray.g - 1.0) > 1e-4 ? apply_spectrum(out.ray.g, base) : base;
	return out;
}

unsigned char to_byte(double v)
{
	const double c = std::clamp(v, 0.0, 1.0);
	return static_cast<unsigned char>(std::lround(std::pow(c, 1.0 / 2.2) * 255.0));
}

struct FrameResult {
	Counts counts;
	double seconds = 0;
	long rays = 0;
};

FrameResult render_frame(const Scenario& s, const FrameSpec& f, const Config& cfg, const fs::path& dir,
	std::ofstream& ray_log)
{
	const int n = cfg.size;
	const Camera cam = make_camera(s);
	std::vector<unsigned char> rgb(static_cast<size_t>(n) * n * 3);
	std::vector<RayResult> results(static_cast<size_t>(n) * n);
	const auto t0 = std::chrono::steady_clock::now();
	TraceOptions opt;
#pragma omp parallel for schedule(dynamic, 4)
	for (int y = 0; y < n; ++y) {
		for (int x = 0; x < n; ++x) {
			const Shaded sh = shade_ray(s, f.t, pixel_direction(cam, x, y, n), opt);
			const size_t i = static_cast<size_t>(y) * n + x;
			results[i] = sh.ray;
			rgb[i * 3 + 0] = to_byte(sh.color.x);
			rgb[i * 3 + 1] = to_byte(sh.color.y);
			rgb[i * 3 + 2] = to_byte(sh.color.z);
		}
	}
	FrameResult fr;
	fr.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	fr.rays = static_cast<long>(n) * n;
	for (int y = 0; y < n; ++y) {
		for (int x = 0; x < n; ++x) {
			const RayResult& r = results[static_cast<size_t>(y) * n + x];
			switch (r.cls) {
			case RayClass::Sky: ++fr.counts.sky; break;
			case RayClass::Hull: ++fr.counts.hull; break;
			case RayClass::Horizon: ++fr.counts.horizon; break;
			}
			fr.counts.wall_steps += r.wall_steps;
			fr.counts.wall_crossings += r.wall_crossings;
			if (cfg.ray_log_stride > 0 && x % cfg.ray_log_stride == cfg.ray_log_stride / 2 &&
				y % cfg.ray_log_stride == cfg.ray_log_stride / 2) {
				const char* cls = r.cls == RayClass::Sky ? "Sky" : (r.cls == RayClass::Hull ? "Hull" : "Horizon");
				ray_log << s.name << ',' << f.label << ',' << x << ',' << y << ',' << cls << ',' << r.t_emit << ','
						<< r.g << ',' << r.wall_steps << ',' << r.wall_crossings << '\n';
			}
		}
	}
	fs::create_directories(dir);
	std::ofstream ppm(dir / (f.label + ".ppm"), std::ios::binary);
	ppm << "P6\n" << n << ' ' << n << "\n255\n";
	ppm.write(reinterpret_cast<const char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
	return fr;
}

// Number of Hull rays on a coarse grid; used to find the last/first hull light time of a view.
long hull_pixels(const Scenario& s, double t, int grid)
{
	const Camera cam = make_camera(s);
	TraceOptions opt;
	long count = 0;
#pragma omp parallel for reduction(+ : count) schedule(dynamic, 4)
	for (int y = 0; y < grid; ++y) {
		for (int x = 0; x < grid; ++x) {
			const Shaded sh = shade_ray(s, t, pixel_direction(cam, x, y, grid), opt);
			if (sh.ray.cls == RayClass::Hull) ++count;
		}
	}
	return count;
}

double refine_edge(const Scenario& s, double t_has, double t_not, int grid, bool want_has_at_first)
{
	double a = t_has, b = t_not;
	for (int i = 0; i < 12; ++i) {
		const double m = 0.5 * (a + b);
		const bool has = hull_pixels(s, m, grid) > 0;
		if (has == want_has_at_first) {
			a = m;
		} else {
			b = m;
		}
	}
	return a;
}

// Body-frame lattice for the lattice solve (3 x 3 x 5 over the hull bounding box).
std::vector<Vec3> lattice_points(const Hull& h)
{
	std::vector<Vec3> pts;
	for (int i = 0; i < 3; ++i)
		for (int j = 0; j < 3; ++j)
			for (int k = 0; k < 5; ++k)
				pts.push_back({h.semi_axes.x * (i - 1), h.semi_axes.y * (j - 1), h.semi_axes.z * (k - 2) * 0.5});
	return pts;
}

struct LatticeScan {
	double last_time = -1;
	double first_time = -1;
	int roots_at_despawn = 0;
	double ms_per_frame = 0;
	int samples = 0;
};

// Last time at which any lattice point has an image root (departure) using warm-started solves.
LatticeScan scan_lattice(const Scenario& s, double t_begin, double t_end, double dt)
{
	LatticeScan out;
	const std::vector<Vec3> pts = lattice_points(s.hull);
	std::vector<Vec3> prev(pts.size());
	std::vector<bool> have(pts.size(), false);
	const auto wall_begin = std::chrono::steady_clock::now();
	for (double t = t_begin; t <= t_end + 1e-9; t += dt) {
		int roots = 0;
		for (size_t i = 0; i < pts.size(); ++i) {
			TraceOptions image_opt;
			image_opt.wall_step = 0.1;
			const ImageSolution sol = solve_primary_image(s.field, s.hull.frame, t, s.obs, pts[i],
				have[i] ? &prev[i] : nullptr, image_opt);
			bool found = false;
			if (sol.found && sol.t_emit >= s.hull_exist_min) {
				prev[i] = sol.view_dir;
				have[i] = true;
				found = true;
			}
			if (found) ++roots;
			else have[i] = false;
		}
		if (roots > 0) {
			out.last_time = t;
			if (out.first_time < 0) out.first_time = t;
		}
		if (std::fabs(t - t_begin) < 1e-9) out.roots_at_despawn = roots;
		++out.samples;
	}
	const double total_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wall_begin).count();
	out.ms_per_frame = out.samples > 0 ? total_ms / out.samples : 0;
	return out;
}

struct Convergence {
	double max_angle = 0;
	long mismatched = 0;
	long compared = 0;
	double mean_steps_coarse = 0, mean_steps_fine = 0;
};

Convergence wall_convergence(const Scenario& s, double t, int grid)
{
	const Camera cam = make_camera(s);
	TraceOptions coarse, fine;
	fine.wall_step = coarse.wall_step * 0.5;
	Convergence c;
	long steps_a = 0, steps_b = 0;
	for (int y = 0; y < grid; ++y) {
		for (int x = 0; x < grid; ++x) {
			const Vec3 d = pixel_direction(cam, x, y, grid);
			const Shaded a = shade_ray(s, t, d, coarse), b = shade_ray(s, t, d, fine);
			++c.compared;
			steps_a += a.ray.wall_steps;
			steps_b += b.ray.wall_steps;
			if (a.ray.cls != b.ray.cls) {
				++c.mismatched;
				continue;
			}
			const Vec3 va = a.ray.cls == RayClass::Hull ? normalized(a.ray.x_emit - s.obs) : a.ray.sky_dir;
			const Vec3 vb = b.ray.cls == RayClass::Hull ? normalized(b.ray.x_emit - s.obs) : b.ray.sky_dir;
			const double ang = std::acos(std::clamp(dot(va, vb), -1.0, 1.0));
			c.max_angle = std::max(c.max_angle, ang);
		}
	}
	c.mean_steps_coarse = static_cast<double>(steps_a) / c.compared;
	c.mean_steps_fine = static_cast<double>(steps_b) / c.compared;
	return c;
}

Frame frame_from_rows(Vec3 right, Vec3 up, Vec3 forward) { return Frame{right, up, forward}; }

double warp_time_rule(double length) { return std::clamp(1.5 + length * 0.002, 1.5, 7.0); }

Scenario base_mission(const Config& cfg, const std::string& name, bool arrival, const std::string& view)
{
	Scenario s;
	s.name = name;
	s.group = arrival ? "orion_arrival" : "orion_departure";
	const Vec3 anchor{-400, 280, 3000};
	const Vec3 heading{1, 0, 0};
	s.hull.frame = frame_from_rows({0, 0, -1}, {0, 1, 0}, {1, 0, 0});
	s.hull.semi_axes = cfg.semi;
	const double hull_radius = std::max({cfg.semi.x, cfg.semi.y, cfg.semi.z});
	const double length = cfg.length > 0 ? cfg.length : 2.0 * cfg.semi.z;
	const double T = warp_time_rule(length);
	s.field.shape.kind = ShapeKind::CompactPoly;
	s.field.shape.radius = 1.35 * hull_radius;
	if (arrival) {
		s.field.trajectory = make_arrival(anchor, heading, 0.0, T, cfg.beta);
		s.hull_exist_min = 0.0;
		s.arrival = true;
		s.arrival_complete = T;
	} else {
		s.field.trajectory = make_departure(anchor, heading, 0.0, T, cfg.beta);
		s.departure = true;
		s.despawn_time = kDepartureLeadTime + T;
	}
	const double d_ext = 3000.0;
	if (view == "side") {
		s.obs = {0, 0, 0};
		s.forward = normalized(anchor - s.obs);
		s.fov_deg = 75;
	} else if (view == "ahead") {
		s.obs = anchor + heading * d_ext;
		s.forward = -heading;
		s.fov_deg = 75;
	} else if (view == "behind") {
		s.obs = anchor - heading * d_ext;
		s.forward = heading;
		s.fov_deg = 75;
	} else { // cockpit: inside the bubble, slightly forward and above the centre, looking along the heading
		s.obs = anchor + to_world(s.hull.frame, Vec3{0, 30, 250});
		s.forward = heading;
		s.fov_deg = 100;
	}
	if (view == "ahead" || view == "behind") s.up = {0, 1, 0};
	s.name = name;
	return s;
}

void add_departure_frames(Scenario& s)
{
	const double T = s.field.trajectory.leg_time, t1 = kDepartureLeadTime;
	s.frames = {{"a_before", 0.5}, {"b_engaged", t1 + 0.25 * T}, {"c_beta1", t1 + 0.5 * T}, {"d_beta2_despawn", t1 + T},
		{"e_after_0p5s", t1 + T + 0.5}, {"f_after_1p5s", t1 + T + 1.5}, {"g_after_3s", t1 + T + 3.0},
		{"h_after_6s", t1 + T + 6.0}};
}

void add_arrival_frames(Scenario& s)
{
	const double T = s.field.trajectory.leg_time;
	s.frames = {{"a_before_spawn", -0.5}, {"b_beta2_spawn", 0.0}, {"c_beta1", 0.5 * T}, {"d_late", 0.8 * T},
		{"e_complete", T}, {"f_after_0p5s", T + 0.5}, {"g_after_1p5s", T + 1.5}, {"h_after_3s", T + 3.0}};
}

Scenario steady_scene(const Config& cfg, const std::string& name, const std::string& view)
{
	Scenario s;
	s.name = name;
	s.group = "steady_tanh";
	s.field.shape.kind = ShapeKind::Tanh;
	s.field.shape.radius = 3000.0;
	s.field.shape.sigma = 8.0;
	s.field.trajectory = make_steady({0, 0, 0}, {0, 0, 1}, 2.0 * kGameLightSpeed);
	s.hull.semi_axes = cfg.semi;
	const double R = s.field.shape.radius;
	if (view == "ahead") {
		s.obs = {0, 0, 2.5 * R};
		s.forward = {0, 0, -1};
		s.fov_deg = 60;
	} else if (view == "behind") {
		s.obs = {0, 0, -2.5 * R};
		s.forward = {0, 0, 1};
		s.fov_deg = 60;
	} else if (view == "lateral") {
		s.obs = {2.5 * R, 0, 0};
		s.forward = {-1, 0, 0};
		s.fov_deg = 60;
	} else if (view == "interior_forward") {
		s.obs = {0.01 * R, 0.01 * R, 0};
		s.forward = {0, 0, 1};
		s.fov_deg = 120;
	} else {
		s.obs = {0.01 * R, 0.01 * R, 0};
		s.forward = {0, 0, -1};
		s.fov_deg = 120;
	}
	if (std::strncmp(view.c_str(), "interior", 8) == 0) {
		s.frames = {{"t0", 0.0}};
	} else {
		// The bubble passes the observer: frames before, at and after the closest approach.
		s.frames = {{"a_t-3.75", -3.75}, {"b_t-1.875", -1.875}, {"c_t0", 0.0}, {"d_t1.875", 1.875}, {"e_t3.75", 3.75}};
	}
	return s;
}

Scenario control_scene(const Config& cfg, const std::string& name, double beta)
{
	Scenario s;
	s.name = name;
	s.group = "controls";
	s.field.shape.kind = ShapeKind::CompactPoly;
	s.field.shape.radius = 1.35 * std::max({cfg.semi.x, cfg.semi.y, cfg.semi.z});
	s.field.trajectory = make_steady({0, 0, 0}, {0, 0, 1}, beta * kGameLightSpeed);
	s.hull.semi_axes = cfg.semi;
	s.obs = {0, 0, -3000};
	s.forward = {0, 0, 1};
	s.fov_deg = 40;
	s.frames = {{"t0", 0.0}};
	return s;
}

std::string json_num(double v)
{
	std::ostringstream o;
	o << std::setprecision(9) << v;
	return o.str();
}

} // namespace

int main(int argc, char** argv)
{
	Config cfg;
	for (int i = 1; i < argc; ++i) {
		const std::string a = argv[i];
		if (a == "--out" && i + 1 < argc) cfg.out = argv[++i];
		else if (a == "--size" && i + 1 < argc) cfg.size = std::atoi(argv[++i]);
		else if (a == "--beta" && i + 1 < argc) cfg.beta = std::atof(argv[++i]);
		else if (a == "--length" && i + 1 < argc) cfg.length = std::atof(argv[++i]);
		else if (a == "--semi" && i + 1 < argc) {
			double x, y, z;
			if (std::sscanf(argv[++i], "%lf,%lf,%lf", &x, &y, &z) == 3) cfg.semi = {x, y, z};
		}
	}
	const fs::path out_dir = cfg.out;
	fs::create_directories(out_dir);
	std::ofstream ray_log(out_dir / "ray_log.csv");
	ray_log << "scenario,frame,px,py,class,t_emit,g,wall_steps,wall_crossings\n";

	std::vector<Scenario> scenes;
	scenes.push_back(control_scene(cfg, "control_flat", 0.0));
	scenes.push_back(control_scene(cfg, "control_beta0p1", 0.1));
	for (const char* v : {"ahead", "behind", "lateral", "interior_forward", "interior_backward"}) {
		scenes.push_back(steady_scene(cfg, std::string("steady_") + v, v));
	}
	for (const char* v : {"side", "ahead", "behind", "cockpit"}) {
		Scenario d = base_mission(cfg, std::string("orion_departure_") + v, false, v);
		add_departure_frames(d);
		scenes.push_back(d);
		Scenario a = base_mission(cfg, std::string("orion_arrival_") + v, true, v);
		add_arrival_frames(a);
		scenes.push_back(a);
	}

	std::ostringstream json;
	json << "{\n  \"hull_semi_axes\": [" << cfg.semi.x << ", " << cfg.semi.y << ", " << cfg.semi.z << "],\n"
		 << "  \"game_light_speed\": " << kGameLightSpeed << ",\n  \"beta_peak\": " << cfg.beta << ",\n"
		 << "  \"image_size\": " << cfg.size << ",\n  \"scenarios\": [\n";
	double total_seconds = 0;
	long total_rays = 0;
	bool first_scene = true;
	for (Scenario& s : scenes) {
		std::printf("scenario %s\n", s.name.c_str());
		std::fflush(stdout);
		if (!first_scene) json << ",\n";
		first_scene = false;
		json << "    {\"name\": \"" << s.name << "\", \"group\": \"" << s.group << "\", \"observer\": ["
			 << s.obs.x << ", " << s.obs.y << ", " << s.obs.z << "], \"bubble_radius\": " << s.field.shape.radius
			 << ", \"leg_time\": " << s.field.trajectory.leg_time << ", \"leg_length\": "
			 << s.field.trajectory.leg_length() << ",\n      \"frames\": [\n";
		bool first_frame = true;
		for (const FrameSpec& f : s.frames) {
			const FrameResult fr = render_frame(s, f, cfg, out_dir / s.name, ray_log);
			total_seconds += fr.seconds;
			total_rays += fr.rays;
			if (!first_frame) json << ",\n";
			first_frame = false;
			json << "        {\"label\": \"" << f.label << "\", \"t\": " << json_num(f.t) << ", \"sky\": " << fr.counts.sky
				 << ", \"hull\": " << fr.counts.hull << ", \"horizon\": " << fr.counts.horizon
				 << ", \"mean_wall_steps\": " << json_num(static_cast<double>(fr.counts.wall_steps) / fr.rays)
				 << ", \"seconds\": " << json_num(fr.seconds) << "}";
		}
		json << "\n      ]";

		if (s.name == "steady_interior_forward" || s.name == "steady_interior_backward") {
			// Transverse directions at a near-centred interior observer: sky direction versus view direction.
			double worst = 0;
			const Vec3 heading = s.field.trajectory.heading;
			for (int k = 0; k < 360; k += 5) {
				const double a = k * kPi / 180.0;
				const Vec3 d{std::cos(a), std::sin(a), 0.0};
				const RayResult r = trace_backward(s.field, nullptr, 0.0, s.obs, d);
				const double ang = std::acos(std::clamp(dot(r.sky_dir, d), -1.0, 1.0));
				worst = std::max(worst, ang);
				(void)heading;
			}
			json << ",\n      \"transverse_max_deflection_rad\": " << json_num(worst);
		}

		if (s.departure) {
			const double t_d = s.despawn_time;
			const double cap = 2.0 * s.field.trajectory.leg_time + 10.0;
			const int grid = 96;
			double last = -1;
			long last_count = 0;
			const double dt = 0.1;
			for (double t = t_d; t <= t_d + cap + 1e-9; t += dt) {
				const long c = hull_pixels(s, t, grid);
				if (c > 0) {
					last = t;
					last_count = c;
				}
			}
			double refined = last;
			if (last >= 0 && last + dt <= t_d + cap) refined = refine_edge(s, last, last + dt, grid, true);
			const LatticeScan lat = scan_lattice(s, t_d, t_d + cap, 0.1);
			json << ",\n      \"last_hull_ray_time_after_despawn\": "
				 << (last >= 0 ? json_num(refined - t_d) : std::string("null"))
				 << ", \"hull_pixels_at_last_sample\": " << last_count << ", \"pixel_grid\": " << grid
				 << ", \"despawn_time\": " << json_num(t_d) << ", \"scan_cap_after_despawn\": " << json_num(cap)
				 << ",\n      \"last_lattice_root_time_after_despawn\": "
				 << (lat.last_time >= 0 ? json_num(lat.last_time - t_d) : std::string("null"))
				 << ", \"lattice_roots_at_despawn\": " << lat.roots_at_despawn << ", \"lattice_points\": 45"
				 << ", \"lattice_solve_ms_per_frame_single_thread\": " << json_num(lat.ms_per_frame);
		}
		if (s.arrival) {
			const int grid = 96;
			double first = -1;
			const double dt = 0.05;
			for (double t = 0.0; t <= s.arrival_complete + 12.0; t += dt) {
				if (hull_pixels(s, t, grid) > 0) {
					first = t;
					break;
				}
			}
			double refined = first;
			if (first > dt) refined = refine_edge(s, first, first - dt, grid, true);
			json << ",\n      \"first_hull_ray_time_after_spawn\": "
				 << (first >= 0 ? json_num(refined) : std::string("null"));
		}
		if (s.group != "controls" && !s.frames.empty()) {
			const FrameSpec& cf = s.frames[std::min<size_t>(2, s.frames.size() - 1)];
			const Convergence c = wall_convergence(s, cf.t, 24);
			json << ",\n      \"wall_step_convergence\": {\"frame\": \"" << cf.label << "\", \"max_direction_diff_rad\": "
				 << json_num(c.max_angle) << ", \"class_mismatches\": " << c.mismatched << ", \"compared\": "
				 << c.compared << ", \"mean_wall_steps_h\": " << json_num(c.mean_steps_coarse)
				 << ", \"mean_wall_steps_h_over_2\": " << json_num(c.mean_steps_fine) << "}";
		}
		json << "\n    }";
	}
	json << "\n  ],\n  \"timing\": {\"total_rays\": " << total_rays << ", \"frame_seconds_total\": "
		 << json_num(total_seconds) << ", \"rays_per_second\": " << json_num(total_rays / std::max(total_seconds, 1e-9))
		 << "}\n}\n";
	std::ofstream(out_dir / "summary.json") << json.str();
	std::printf("done: %s\n", (out_dir / "summary.json").string().c_str());
	return 0;
}
