#ifndef ALCUBIERRE_RENDER_H
#define ALCUBIERRE_RENDER_H

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "globalincs/pstypes.h"
#include "globalincs/systemvars.h"
#include "math/vecmat.h"
#include "ship/alcubierre_metric.h"

// Plain data handed from the Alcubierre transit code (shipfx.cpp) to the model and effect
// renderers. See tools/alcubierre/MODEL.md sections 6 and 7.

constexpr int ALCUBIERRE_LATTICE_X = 7;
constexpr int ALCUBIERRE_LATTICE_Y = 7;
constexpr int ALCUBIERRE_LATTICE_Z = 9;
constexpr int ALCUBIERRE_LATTICE_MAX = ALCUBIERRE_LATTICE_X * ALCUBIERRE_LATTICE_Y * ALCUBIERRE_LATTICE_Z;

// A hull has up to two images per lattice point (MODEL.md section 6); each image set is drawn on its own.
constexpr int ALCUBIERRE_IMAGE_SETS = 2;
constexpr int ALCUBIERRE_INTERIOR_LIGHTS_MAX = 8;

// Samples of the defender's centre and matched-flow history that the lens shader reads, at the ages in `buffer_age`
// (MODEL.md section 13). The first ALCUBIERRE_BUFFER_FINE ages are equally spaced up to a split age that follows the flow, the
// rest from there to the oldest, which is the history window of the lens trace.
constexpr int ALCUBIERRE_BUFFER_HISTORY = alcubierre::kBufferHistory;
constexpr int ALCUBIERRE_BUFFER_FINE = alcubierre::kBufferFine;

// One light as the hull sees it from inside the bubble (MODEL.md section 7a, item 5).
struct AlcubierreInteriorLight {
	vec3d direction = vmd_zero_vector; // world space, from the hull toward where the light arrives from
	vec3d color = vmd_zero_vector;     // the light's colour times M(g_in) times the lensing magnification
};

// Solved hull image for the current camera. Body coordinates are relative to the bubble centre
// along the transit frame (right, up, forward = heading).
struct AlcubierreHullOptics {
	int transit_id = -1;               // the transit this hull image belongs to
	vec3d center = vmd_zero_vector;
	vec3d right = vmd_zero_vector;
	vec3d up = vmd_zero_vector;
	vec3d forward = vmd_zero_vector;
	vec3d box_min = vmd_zero_vector;
	vec3d box_max = vmd_zero_vector;
	// Lattice sample (ix * Y + iy) * Z + iz: xyz = displacement of the apparent position from the true one,
	// w = frequency ratio g (<= 0: no image).
	vec4 samples[ALCUBIERRE_LATTICE_MAX] = {};
	bool any_image = false;

	// Light that reaches the hull through the wall. Used for every draw of this transit's hull; when
	// interior_lit is false the engine's own lights apply.
	bool interior_lit = false;
	float interior_radius = 0.0f;      // r_in of the bubble: lights nearer than this to the centre are inside it
	float ambient_scale = 1.0f;        // mean luminance of M(g) over the interior directions
	int interior_light_count = 0;
	AlcubierreInteriorLight interior_lights[ALCUBIERRE_INTERIOR_LIGHTS_MAX];
};

// Apparent position of a world point of the hull, from the lattice. Same interpolation as warpHullImage in
// main-v.sdr: trilinear over the eight surrounding samples, samples without an image left out of the average.
// Returns false when none of the eight has an image (the point is then drawn where it is).
// `z_step` > 1 reads every z_step-th lattice plane along the long axis (a coarser lattice made of the same samples).
inline bool alcubierre_displace_point(const AlcubierreHullOptics& optics, const vec3d& world, vec3d& apparent, float& g, int z_step = 1)
{
	vec3d relative;
	vm_vec_sub(&relative, &world, &optics.center);
	const float body[3] = {vm_vec_dot(&relative, &optics.right), vm_vec_dot(&relative, &optics.up),
		vm_vec_dot(&relative, &optics.forward)};
	const float box_min[3] = {optics.box_min.xyz.x, optics.box_min.xyz.y, optics.box_min.xyz.z};
	const float box_max[3] = {optics.box_max.xyz.x, optics.box_max.xyz.y, optics.box_max.xyz.z};
	const int count[3] = {ALCUBIERRE_LATTICE_X, ALCUBIERRE_LATTICE_Y, (ALCUBIERRE_LATTICE_Z - 1) / z_step + 1};
	int base[3];
	float frac[3];
	for (int axis = 0; axis < 3; ++axis) {
		const float size = std::max(box_max[axis] - box_min[axis], 0.001f);
		const float unit = std::min(std::max((body[axis] - box_min[axis]) / size, 0.0f), 1.0f);
		const float grid = unit * static_cast<float>(count[axis] - 1);
		base[axis] = std::min(static_cast<int>(std::floor(grid)), count[axis] - 2);
		frac[axis] = grid - static_cast<float>(base[axis]);
	}
	float displacement[3] = {0.0f, 0.0f, 0.0f};
	float g_sum = 0.0f;
	float weight_sum = 0.0f;
	for (int corner = 0; corner < 8; ++corner) {
		const int offset[3] = {corner & 1, (corner >> 1) & 1, (corner >> 2) & 1};
		float weight = 1.0f;
		for (int axis = 0; axis < 3; ++axis) {
			weight *= offset[axis] ? frac[axis] : 1.0f - frac[axis];
		}
		const int index = ((base[0] + offset[0]) * ALCUBIERRE_LATTICE_Y + base[1] + offset[1]) * ALCUBIERRE_LATTICE_Z + (base[2] + offset[2]) * z_step;
		const vec4& sample = optics.samples[index];
		if (sample.xyzw.w > 0.0f) {
			displacement[0] += sample.xyzw.x * weight;
			displacement[1] += sample.xyzw.y * weight;
			displacement[2] += sample.xyzw.z * weight;
			g_sum += sample.xyzw.w * weight;
			weight_sum += weight;
		}
	}
	if (weight_sum < 0.0001f) {
		apparent = world;
		g = 1.0f;
		return false;
	}
	apparent.xyz.x = world.xyz.x + displacement[0] / weight_sum;
	apparent.xyz.y = world.xyz.y + displacement[1] / weight_sum;
	apparent.xyz.z = world.xyz.z + displacement[2] / weight_sum;
	g = g_sum / weight_sum;
	return true;
}

// The bubble lens is traced at half resolution on each axis into an offscreen lens map; the full-resolution pass reads
// the map where the four nearest entries agree and traces its own ray elsewhere (effect-distort-f.sdr). Environment
// variables for measurement: ALCUBIERRE_LENS_MODE (3 lens map, the default; 1 every pixel traced),
// ALCUBIERRE_LENS_TOL (largest second difference of the escape direction across the sixteen nearest entries, in pixels,
// that is still interpolated; the interpolation error is an eighth of it) and ALCUBIERRE_LENS_HALF_TOL (the same for
// the Half and Adaptive precision).
struct AlcubierreLensConfig {
	int mode = 3;
	float tolerance = 1.0f;
	float loose_tolerance = 4.0f;  // the same, for the Half and Adaptive lens precision (ALCUBIERRE_LENS_HALF_TOL)
	int map_divisor = 2; // the lens map has one entry per map_divisor pixels on each axis
	bool governor = true; // Adaptive loosens its tolerance while the lens takes long on the GPU (ALCUBIERRE_LENS_GOVERNOR=0 turns it off)
};

inline AlcubierreLensConfig alcubierre_lens_load_config()
{
	AlcubierreLensConfig c;
	if (const char* text = std::getenv("ALCUBIERRE_LENS_MODE")) {
		c.mode = std::atoi(text);
	}
	if (const char* text = std::getenv("ALCUBIERRE_LENS_MAP_DIV")) {
		c.map_divisor = std::clamp(std::atoi(text), 1, 8);
	}
	if (const char* text = std::getenv("ALCUBIERRE_LENS_TOL")) {
		c.tolerance = static_cast<float>(std::atof(text));
	}
	if (const char* text = std::getenv("ALCUBIERRE_LENS_GOVERNOR")) {
		c.governor = std::atoi(text) != 0;
	}
	if (const char* text = std::getenv("ALCUBIERRE_LENS_HALF_TOL")) {
		c.loose_tolerance = std::clamp(static_cast<float>(std::atof(text)), 0.1f, 64.0f);
	}
	// One line naming every diagnostic variable that is set, so that a run can show which ones were active.
	static const char* const names[] = {"ALCUBIERRE_LENS_RES", "ALCUBIERRE_LENS_COVER", "ALCUBIERRE_LENS_MODE", "ALCUBIERRE_LENS_TOL",
		"ALCUBIERRE_LENS_HALF_TOL", "ALCUBIERRE_LENS_GOVERNOR", "ALCUBIERRE_LENS_MAP_DIV", "ALCUBIERRE_LENS_TILES", "ALCUBIERRE_PERF_FILE", "ALCUBIERRE_TRACE_FILE",
		"ALCUBIERRE_WORKERS", "ALCUBIERRE_NODE_ERROR", "ALCUBIERRE_MEASURE", "ALCUBIERRE_COUNTERS", "ALCUBIERRE_FIXED_DT"};
	SCP_string active;
	for (const char* name : names) {
		if (const char* text = std::getenv(name)) {
			if (!strcmp(name, "ALCUBIERRE_PERF_FILE") || !strcmp(name, "ALCUBIERRE_TRACE_FILE")) {
				text = "set";
			}
			active += name;
			active += "=";
			active += text;
			active += " ";
		}
	}
	mprintf(("Alcubierre lens config: mode=%d tolerance=%.2f loose_tolerance=%.2f map_divisor=%d env: %s\n", c.mode, c.tolerance,
		c.loose_tolerance, c.map_divisor, active.c_str()));
	return c;
}

inline const AlcubierreLensConfig& alcubierre_lens_config()
{
	static const AlcubierreLensConfig config = alcubierre_lens_load_config();
	return config;
}

// Test switches (tools/alcubierre/tests/README.md), both read once and both off unless set.
//
// ALCUBIERRE_COUNTERS=1 adds work counters and thread cycle counts to the columns of the ALCUBIERRE_PERF_FILE and logs every
// pipeline or shader program created after the first mission frame.
//
// ALCUBIERRE_FIXED_DT=<seconds> makes the clock of every transit and the mechanics of the wall advance by that step in each
// frame that runs (instead of by the frame time), and the clock of the static metric buffer (brace and release times) by the
// same step, so that the wall's effect on nearby matter does not depend on the load of the machine. Single player only. Mission
// events keep real mission time.
inline bool alcubierre_read_counters_flag()
{
	const char* text = std::getenv("ALCUBIERRE_COUNTERS");
	return text != nullptr && std::atoi(text) != 0;
}

inline bool alcubierre_counters_enabled()
{
	static const bool enabled = alcubierre_read_counters_flag();
	return enabled && !(Game_mode & GM_MULTIPLAYER);
}

inline bool alcubierre_collect_creation_counts()
{
	static const bool perf_file = [] {
		const char* path = std::getenv("ALCUBIERRE_PERF_FILE");
		return path && *path;
	}();
	return !(Game_mode & GM_MULTIPLAYER) && (perf_file || alcubierre_counters_enabled());
}

inline double alcubierre_read_fixed_step()
{
	const char* text = std::getenv("ALCUBIERRE_FIXED_DT");
	if (text == nullptr) {
		return 0.0;
	}
	const double step = std::atof(text);
	return (step >= 0.0005 && step <= 0.25) ? step : 0.0;
}

inline double alcubierre_fixed_step()
{
	static const double step = alcubierre_read_fixed_step();
	return step;
}

void shipfx_alcubierre_trace_event(const char* text);

// Number of pipelines and shader programs created so far, with a log line for each when the counters are on.
inline std::atomic<unsigned>& alcubierre_creation_counter()
{
	static std::atomic<unsigned> count{0};
	return count;
}

class AlcubierreCreationNote {
  public:
	AlcubierreCreationNote(const char* kind, const char* what)
		: m_kind(kind), m_what(what), m_count(alcubierre_collect_creation_counts()), m_log(alcubierre_counters_enabled()),
		  m_start(m_log ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{})
	{
	}

	~AlcubierreCreationNote()
	{
		if (!m_count) {
			return;
		}
		const unsigned number = ++alcubierre_creation_counter();
		if (m_log && !(Game_mode & GM_MULTIPLAYER)) {
			const auto now = std::chrono::steady_clock::now();
			char text[256];
			snprintf(text, sizeof(text), "Alcubierre creation %u: %s %s, %lld us", number, m_kind, m_what,
				static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(now - m_start).count()));
			mprintf(("%s\n", text));
			shipfx_alcubierre_trace_event(text);
		}
	}

	AlcubierreCreationNote(const AlcubierreCreationNote&) = delete;
	AlcubierreCreationNote& operator=(const AlcubierreCreationNote&) = delete;

  private:
	const char* m_kind;
	const char* m_what;
	bool m_count;
	bool m_log;
	std::chrono::steady_clock::time_point m_start;
};

// With the counters on, logs a step of the lens draw that took more than 20 ms (which of them a frame hitch is spent in).
class AlcubierreSlowStep {
  public:
	explicit AlcubierreSlowStep(const char* what)
		: m_what(what), m_enabled(alcubierre_counters_enabled()),
		  m_start(m_enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}) {}

	~AlcubierreSlowStep()
	{
		if (!m_enabled || (Game_mode & GM_MULTIPLAYER)) {
			return;
		}
		const long long us = static_cast<long long>(
			std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - m_start).count());
		if (us > 20000) {
			char text[160];
			snprintf(text, sizeof(text), "Alcubierre slow step: %s, %lld us", m_what, us);
			mprintf(("%s\n", text));
			shipfx_alcubierre_trace_event(text);
		}
	}

	AlcubierreSlowStep(const AlcubierreSlowStep&) = delete;
	AlcubierreSlowStep& operator=(const AlcubierreSlowStep&) = delete;

  private:
	const char* m_what;
	bool m_enabled;
	std::chrono::steady_clock::time_point m_start;
};

// Everything the background-lensing shader needs for one bubble, in the camera's view space.
struct AlcubierreBubbleView {
	vec3d anchor = vmd_zero_vector;   // field-frame origin at the current time
	vec3d heading = vmd_zero_vector;
	vec3d right = vmd_zero_vector;
	vec3d up = vmd_zero_vector;
	// The camera's view axes in world coordinates: world = view_x * x + view_y * y + view_z * z.
	vec3d view_x = vmd_zero_vector;
	vec3d view_y = vmd_zero_vector;
	vec3d view_z = vmd_zero_vector;
	float radius = 1.0f;
	float light_speed = 2000.0f;
	float time = 0.0f;                 // bubble clock
	float lead_time = 0.0f;
	float leg_time = 1.0f;
	float peak_speed = 0.0f;
	float history = 10.0f;
	float depth_plane = 1.0f;          // view-space depth of the quad that carries the effect
	bool arriving = false;

	// Static metric buffer of one braced defender whose bubble overlaps this one (MODEL.md section 13). buffer_radius 0:
	// no buffer, and the lens runs its single-field path for every pixel.
	float buffer_radius = 0.0f;        // R_D
	float buffer_hull = 0.0f;          // hull radius of the defender
	float buffer_strength = 0.0f;      // s before the turn-on ramp
	float buffer_on = 0.0f;            // bubble clock at which the turn-on began
	float buffer_off = 1.0e9f;         // bubble clock at which the turn-off began
	float buffer_age[ALCUBIERRE_BUFFER_HISTORY] = {};      // seconds before the present of each sample, increasing, the first 0
	vec3d buffer_centre[ALCUBIERRE_BUFFER_HISTORY] = {};   // defender centre at clock - age, relative to the anchor, view axes
	float buffer_flow[ALCUBIERRE_BUFFER_HISTORY] = {};     // matched flow u = flow * heading at the same times
	float buffer_margin = 0.0f;        // how far the sampled centres leave the straight line from the first to the last
	bool buffer_flow_small = false;    // the flow shifts the image by under half a pixel: only rays that meet the attacker's wall need the composite
};

#endif
