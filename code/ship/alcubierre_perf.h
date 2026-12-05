#pragma once

// Per-frame timing of the Alcubierre transit code, written to the file named by the environment variable
// ALCUBIERRE_PERF_FILE. Without the variable every function here returns immediately.
//
// One CSV line per frame, written once the GPU timestamps of that frame have been read back:
//   frame, mission_s, interval_us, cpu lattice, lighting, process, hull_draw, lens_draw, scene, flip (us),
//   gpu scene, hull, lens (us), lens draw count
// With ALCUBIERRE_COUNTERS=1 (alcubierre_render.h) the columns that follow the usual ones are the work counters of the frame
// (RK4 steps of the mechanics, tide cells integrated and deferred, catch-up time dropped, lethal retries, the cumulative number of
// pipelines and shader programs created, the cells integrated and deferred by each transit as id:integrated:deferred joined with
// '|') and the thread cycle counts of the CPU sections.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <vector>

#include "globalincs/pstypes.h"
#include "globalincs/systemvars.h"
#include "graphics/2d.h"
#include "io/timer.h"
#include "ship/alcubierre_render.h"

// Cycles the calling thread has run, from QueryThreadCycleTime (shipfx.cpp); 0 where the counter does not exist.
std::uint64_t alcubierre_thread_cycles();

namespace alcubierre_perf {

enum CpuSection {
	CPU_LATTICE,
	CPU_LIGHTING,
	CPU_PROCESS,
	CPU_HULL_DRAW,
	CPU_LENS_DRAW,
	CPU_SCENE,
	CPU_FLIP,
	CPU_BUFFER,
	CPU_COUNT
};

// GPU_COPY sums the initial scene copy for effects and all subsequent copies between lenses (including mip generation).
// GPU_POST is the post-processing at the end of the 3D scene and GPU_FRAME is
// everything from the start of the scene queue to the page flip, so that GPU_FRAME less the other sections is the rest.
// GPU_PARTICLES covers trails, particles and beams, GPU_POOFS the nebula poofs and GPU_BATCH the batched effects drawn before
// the scene copy. GPU_MID is the whole distortion phase of the batcher (batching_render_all(true): the bubble lenses and what is
// drawn around them), GPU_COCKPIT the viewer's cockpit and the sunspot after the lens, GPU_UI everything from the end of the 3D
// scene to the page flip. GPU_FLUSH1 and GPU_FLUSH2 are the two batch flushes of the distortion phase (the bubble lenses are
// drawn in the first; the second draws the emitters that lie in front of every field).
enum GpuSection { GPU_SCENE, GPU_HULL, GPU_LENS, GPU_MAP, GPU_ENTRY, GPU_COPY, GPU_POST, GPU_FRAME, GPU_PARTICLES, GPU_POOFS, GPU_BATCH,
	GPU_MID, GPU_COCKPIT, GPU_UI, GPU_FLUSH1, GPU_FLUSH2, GPU_COUNT };

struct GpuPair {
	int begin = -1;
	int end = -1;
};

// Work of the frame that does not depend on how long it took (ALCUBIERRE_COUNTERS).
struct Counters {
	std::uint64_t rk4_steps = 0;
	int tide_cells = 0;
	int tide_deferred = 0;
	double catchup_dropped_s = 0.0;
	int lethal_retries = 0;
	unsigned creations = 0;
	unsigned ordinary_snapshot_copies = 0;
	unsigned lens_snapshot_copies = 0;
	std::vector<std::array<int, 3>> transits;   // transit id, cells integrated, cells deferred
};

struct FrameRecord {
	std::int64_t frame = 0;
	double mission = 0.0;
	double interval_us = 0.0;
	double cpu_us[CPU_COUNT] = {};
	std::uint64_t cpu_cycles[CPU_COUNT] = {};
	Counters counters;
	int lens_half = 0;
	double lens_cover = 0.0;
	std::vector<GpuPair> gpu[GPU_COUNT];
};

struct State {
	bool initialised = false;
	FILE* file = nullptr;
	std::int64_t frame = 0;
	std::uint64_t previous_begin_us = 0;
	FrameRecord current;
	std::deque<FrameRecord> pending;
	int lines_since_flush = 0;
	int frame_query = -1;
	int ui_query = -1;
};

inline State& state()
{
	static State instance;
	return instance;
}

inline bool enabled()
{
	if (Game_mode & GM_MULTIPLAYER) {
		return false;
	}
	State& s = state();
	if (!s.initialised) {
		s.initialised = true;
		if (const char* path = std::getenv("ALCUBIERRE_PERF_FILE")) {
			s.file = fopen(path, "a");
			if (s.file) {
				fprintf(s.file, "# frame,mission_s,interval_us,cpu_lattice,cpu_lighting,cpu_process,cpu_hull_draw,cpu_lens_draw,"
					"cpu_scene,cpu_flip,gpu_scene,gpu_hull,gpu_lens,lens_draws,gpu_lens_map,gpu_entry_map,lens_half,lens_cover,"
					"gpu_copy,gpu_post,gpu_frame,gpu_particles,gpu_poofs,gpu_batch,gpu_mid,gpu_cockpit,gpu_ui,gpu_flush1,gpu_flush2");
				if (alcubierre_counters_enabled()) {
					fprintf(s.file, ",rk4_steps,tide_cells,tide_deferred,catchup_dropped_s,lethal_retries,creations,tide_transits,"
						"cpu_buffer,cyc_lattice,cyc_lighting,cyc_process,cyc_hull_draw,cyc_lens_draw,cyc_scene,cyc_flip,cyc_buffer,"
						"ordinary_snapshot_copies,lens_snapshot_copies");
				}
				fprintf(s.file, "\n");
			}
		}
	}
	return s.file != nullptr;
}

inline bool pair_available(const GpuPair& pair)
{
	return pair.begin < 0 || pair.end < 0 || (gr_query_value_available(pair.begin) && gr_query_value_available(pair.end));
}

inline void release_pairs(FrameRecord& record)
{
	for (auto& list : record.gpu) {
		for (const GpuPair& pair : list) {
			if (pair.begin >= 0) {
				gr_delete_query_object(pair.begin);
			}
			if (pair.end >= 0) {
				gr_delete_query_object(pair.end);
			}
		}
		list.clear();
	}
}

inline bool record_available(const FrameRecord& record)
{
	for (const auto& list : record.gpu) {
		for (const GpuPair& pair : list) {
			if (!pair_available(pair)) {
				return false;
			}
		}
	}
	return true;
}

inline double gpu_total_us(const FrameRecord& record, int section)
{
	double total = 0.0;
	for (const GpuPair& pair : record.gpu[section]) {
		if (pair.begin >= 0 && pair.end >= 0) {
			const std::uint64_t a = gr_get_query_value(pair.begin);
			const std::uint64_t b = gr_get_query_value(pair.end);
			total += a != 0 && b > a ? static_cast<double>(b - a) / 1000.0 : 0.0;
		}
	}
	return total;
}

inline void write_record(State& s, FrameRecord& record)
{
	const double gpu_scene = gpu_total_us(record, GPU_SCENE);
	const double gpu_hull = gpu_total_us(record, GPU_HULL);
	const double gpu_lens = gpu_total_us(record, GPU_LENS);
	const double gpu_map = gpu_total_us(record, GPU_MAP);
	const double gpu_entry = gpu_total_us(record, GPU_ENTRY);
	const double gpu_copy = gpu_total_us(record, GPU_COPY);
	const double gpu_post = gpu_total_us(record, GPU_POST);
	const double gpu_frame = gpu_total_us(record, GPU_FRAME);
	const double gpu_particles = gpu_total_us(record, GPU_PARTICLES);
	const double gpu_poofs = gpu_total_us(record, GPU_POOFS);
	const double gpu_batch = gpu_total_us(record, GPU_BATCH);
	const double gpu_mid = gpu_total_us(record, GPU_MID);
	const double gpu_cockpit = gpu_total_us(record, GPU_COCKPIT);
	const double gpu_ui = gpu_total_us(record, GPU_UI);
	const double gpu_flush1 = gpu_total_us(record, GPU_FLUSH1);
	const double gpu_flush2 = gpu_total_us(record, GPU_FLUSH2);
	fprintf(s.file, "%lld,%.3f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%d,%.1f,%.1f,%d,%.3f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f",
		static_cast<long long>(record.frame), record.mission, record.interval_us, record.cpu_us[CPU_LATTICE],
		record.cpu_us[CPU_LIGHTING], record.cpu_us[CPU_PROCESS], record.cpu_us[CPU_HULL_DRAW], record.cpu_us[CPU_LENS_DRAW],
		record.cpu_us[CPU_SCENE], record.cpu_us[CPU_FLIP], gpu_scene, gpu_hull, gpu_lens,
		static_cast<int>(record.gpu[GPU_LENS].size()), gpu_map, gpu_entry, record.lens_half, record.lens_cover, gpu_copy,
		gpu_post, gpu_frame, gpu_particles, gpu_poofs, gpu_batch, gpu_mid, gpu_cockpit, gpu_ui, gpu_flush1, gpu_flush2);
	if (alcubierre_counters_enabled()) {
		const Counters& c = record.counters;
		fprintf(s.file, ",%llu,%d,%d,%.4f,%d,%u,", static_cast<unsigned long long>(c.rk4_steps), c.tide_cells, c.tide_deferred,
			c.catchup_dropped_s, c.lethal_retries, c.creations);
		for (size_t i = 0; i < c.transits.size(); ++i) {
			fprintf(s.file, "%s%d:%d:%d", i ? "|" : "", c.transits[i][0], c.transits[i][1], c.transits[i][2]);
		}
		fprintf(s.file, ",%.1f", record.cpu_us[CPU_BUFFER]);
		const CpuSection order[] = {CPU_LATTICE, CPU_LIGHTING, CPU_PROCESS, CPU_HULL_DRAW, CPU_LENS_DRAW, CPU_SCENE, CPU_FLIP, CPU_BUFFER};
		for (CpuSection section : order) {
			fprintf(s.file, ",%llu", static_cast<unsigned long long>(record.cpu_cycles[section]));
		}
		fprintf(s.file, ",%u,%u", c.ordinary_snapshot_copies, c.lens_snapshot_copies);
	}
	fprintf(s.file, "\n");
	release_pairs(record);
	if (++s.lines_since_flush >= 30) {
		s.lines_since_flush = 0;
		fflush(s.file);
	}
}

// Called once per frame, first thing in obj_render_queue_all.
inline void frame_begin()
{
	if (!enabled()) {
		return;
	}
	State& s = state();
	const std::uint64_t now = timer_get_microseconds();
	if (s.previous_begin_us != 0) {
		s.current.interval_us = static_cast<double>(now - s.previous_begin_us);
		s.pending.push_back(std::move(s.current));
	}
	s.previous_begin_us = now;
	s.current = FrameRecord();
	s.current.counters.creations = alcubierre_creation_counter().load();
	s.current.frame = ++s.frame;
	s.current.mission = f2fl(Missiontime);
	if (s.frame_query >= 0) {
		gr_delete_query_object(s.frame_query);
	}
	s.frame_query = gr_create_query_object();
	if (s.frame_query >= 0) {
		gr_query_value(s.frame_query, QueryType::Timestamp);
	}

	// A record is only read once two later frames have been submitted, so the readback never asks for a frame the GPU
	// may still be working on, and availability is polled without waiting.
	while (s.pending.size() > 2 && record_available(s.pending.front())) {
		write_record(s, s.pending.front());
		s.pending.pop_front();
	}
	while (s.pending.size() > 12) {
		release_pairs(s.pending.front());
		s.pending.pop_front();
	}
}

inline int gpu_begin();
inline void gpu_end(GpuSection section, int begin_query);

// Opens the GPU_UI span at the end of the 3D scene; frame_end closes it.
inline void ui_begin()
{
	if (Game_mode & GM_MULTIPLAYER) {
		return;
	}
	State& s = state();
	if (s.file) {
		s.ui_query = gpu_begin();
	}
}

// Called just before the page flip: closes the GPU_FRAME span opened by frame_begin.
inline void frame_end()
{
	if (Game_mode & GM_MULTIPLAYER) {
		return;
	}
	State& s = state();
	if (!s.file || s.frame_query < 0) {
		return;
	}
	gpu_end(GPU_UI, s.ui_query);
	s.ui_query = -1;
	const int begin = s.frame_query;
	s.frame_query = -1;
	const int query = gr_create_query_object();
	if (query < 0) {
		gr_delete_query_object(begin);
		return;
	}
	gr_query_value(query, QueryType::Timestamp);
	GpuPair pair;
	pair.begin = begin;
	pair.end = query;
	s.current.gpu[GPU_FRAME].push_back(pair);
}

inline void add_cpu(CpuSection section, double us, std::uint64_t cycles = 0)
{
	if (Game_mode & GM_MULTIPLAYER) {
		return;
	}
	if (state().file) {
		state().current.cpu_us[section] += us;
		state().current.cpu_cycles[section] += cycles;
	}
}

// Thread cycles for the cpu sections: 0 (and no system call) unless the counters are on.
inline std::uint64_t cycles_now()
{
	return alcubierre_counters_enabled() ? alcubierre_thread_cycles() : 0;
}

// The counters of the frame being recorded, or null when they are off.
inline Counters* counters()
{
	return !(Game_mode & GM_MULTIPLAYER) && alcubierre_counters_enabled() && state().file ? &state().current.counters : nullptr;
}

// Count copies submitted by the renderer, even if mip generation later falls back.
inline void note_snapshot_copy(bool lens_source)
{
	auto& s = state();
	if (s.file && alcubierre_counters_enabled()) {
		auto& c = s.current.counters;
		if (lens_source) {
			++c.lens_snapshot_copies;
		} else {
			++c.ordinary_snapshot_copies;
		}
	}
}

inline void note_lens(bool half, double cover)
{
	if (state().file) {
		state().current.lens_half = half ? 1 : 0;
		state().current.lens_cover = std::max(state().current.lens_cover, cover);
	}
}

inline int gpu_begin()
{
	if (Game_mode & GM_MULTIPLAYER) {
		return -1;
	}
	if (!state().file) {
		return -1;
	}
	// Private or reduced renderers may not publish a complete asynchronous
	// timestamp lifecycle. Keep CPU profiling active without calling an
	// absent dispatch hook (including the top-level game pass timers).
	if (!gr_screen.gf_create_query_object || !gr_screen.gf_query_value ||
		!gr_screen.gf_query_value_available || !gr_screen.gf_get_query_value ||
		!gr_screen.gf_delete_query_object) {
		return -1;
	}
	const int query = gr_create_query_object();
	if (query >= 0) {
		gr_query_value(query, QueryType::Timestamp);
	}
	return query;
}

inline void gpu_end(GpuSection section, int begin_query)
{
	if (!state().file || begin_query < 0) {
		return;
	}
	const int query = gr_create_query_object();
	if (query < 0) {
		gr_delete_query_object(begin_query);
		return;
	}
	gr_query_value(query, QueryType::Timestamp);
	GpuPair pair;
	pair.begin = begin_query;
	pair.end = query;
	state().current.gpu[section].push_back(pair);
}

// Scoped CPU and GPU timing of one section.
class Scope {
  public:
	Scope(CpuSection cpu, int gpu) : m_cpu(cpu), m_gpu(gpu), m_start(0), m_query(-1), m_cycles(0)
	{
		if (enabled()) {
			m_start = timer_get_microseconds();
			m_cycles = cycles_now();
			if (m_gpu >= 0) {
				m_query = gpu_begin();
			}
		}
	}

	~Scope()
	{
		if (m_start == 0) {
			return;
		}
		add_cpu(m_cpu, static_cast<double>(timer_get_microseconds() - m_start), m_cycles != 0 ? cycles_now() - m_cycles : 0);
		if (m_gpu >= 0) {
			gpu_end(static_cast<GpuSection>(m_gpu), m_query);
		}
	}

	Scope(const Scope&) = delete;
	Scope& operator=(const Scope&) = delete;

  private:
	CpuSection m_cpu;
	int m_gpu;
	std::uint64_t m_start;
	int m_query;
	std::uint64_t m_cycles;
};

} // namespace alcubierre_perf
