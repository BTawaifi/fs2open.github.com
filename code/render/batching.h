/*
 * Copyright (C) Freespace Open 2015.  All rights reserved.
 *
 * All source code herein is the property of Freespace Open. You may not sell 
 * or otherwise commercially exploit the source or things you created based on the 
 * source.
 *
*/

#include "globalincs/pstypes.h"
#include "graphics/2d.h"
#include "graphics/material.h"

struct batch_vertex {
	vec3d position;
	vec4 tex_coord; // 4D coordinate since we also include the array index, and a trapezoidal correction value for laser bitmaps
	ubyte r, g, b, a;
	float radius;
	vec3d uvec;
	vec4 motion{}; // world space movement since last frame in xyz, w = 1 if it was supplied. Vulkan only.
};

struct batch_info {
	enum material_type {
		FLAT_EMISSIVE,
		VOLUME_EMISSIVE,
		DISTORTION,
		FLAT_OPAQUE,
		WARP_BUBBLE,
		NUM_RENDER_TYPES
	};

	material_type mat_type;
	int texture;
	primitive_type prim_type;
	bool thruster;	// only used by distortion
	int warp_slot = -1;	// only used by WARP_BUBBLE: which bubble's uniforms the batch draws with
	// 0 is drawn with the scene before the effect copy; 1 is drawn after the bubble lenses; 2 straddles the entry of
	// the field of transit entry_id and is drawn in both, each fragment in the layer it lies in (MODEL.md section 12).
	int layer = 0;
	int entry_id = -1;
	int native_fallback_layer = 0; // Draw whole on this side if no native slot is available.

	batch_info(): mat_type(FLAT_EMISSIVE), texture(-1), prim_type(PRIM_TYPE_TRIS), thruster(false) {}
	batch_info(material_type mat, int tex, primitive_type prim, bool thrust): mat_type(mat), texture(tex), prim_type(prim), thruster(thrust) {}

	bool operator < (const batch_info& batch) const {
		if ( mat_type != batch.mat_type ) {
			return mat_type < batch.mat_type;
		}

		if ( texture != batch.texture ) {
			return texture < batch.texture;
		}

		if ( prim_type != batch.prim_type ) {
			return prim_type < batch.prim_type;
		}

		if ( thruster != batch.thruster ) {
			return thruster != batch.thruster;
		}

		// Per-bubble batches differ only by slot; every other batch has -1 and compares equal, as before.
		if ( warp_slot != batch.warp_slot ) {
			return warp_slot < batch.warp_slot;
		}

		if ( layer != batch.layer ) {
			return layer < batch.layer;
		}

		if (entry_id != batch.entry_id) {
			return entry_id < batch.entry_id;
		}
		return native_fallback_layer < batch.native_fallback_layer;
	}
};

struct batch_buffer_key {
	uint Vertex_mask;
	primitive_type Prim_type;

	batch_buffer_key(): Vertex_mask(0), Prim_type(PRIM_TYPE_TRIS) {}
	batch_buffer_key(uint vertex_mask, primitive_type prim_type): Vertex_mask(vertex_mask), Prim_type(prim_type) {}

	bool operator < (const batch_buffer_key& key) const {
		if ( Vertex_mask != key.Vertex_mask ) {
			return Vertex_mask < key.Vertex_mask;
		}

		return Prim_type < key.Prim_type;
	}
};

class primitive_batch
{
	batch_info render_info;
	SCP_vector<batch_vertex> Vertices;

public:
	primitive_batch() : render_info() {}
	primitive_batch(batch_info info): render_info(info) {}

	batch_info &get_render_info() { return render_info; }

	void add_triangle(batch_vertex* v0, batch_vertex* v1, batch_vertex* v2);
	void add_point_sprite(batch_vertex *p);

	size_t load_buffer(batch_vertex* buffer, size_t n_verts);

	size_t num_verts() const noexcept { return Vertices.size(); }

	// Gives every vertex from first_vertex on the same movement since last frame. Null leaves them without.
	void set_motion(size_t first_vertex, const vec3d* motion);

	void clear();
};

struct primitive_batch_item {
	batch_info batch_item_info;
	size_t offset;
	size_t n_verts;

	primitive_batch *batch;
};

struct primitive_batch_buffer {
	vertex_layout layout;
	gr_buffer_handle buffer_num;

	void* buffer_ptr;
	size_t buffer_size;

	size_t desired_buffer_size;

	primitive_type prim_type;

	SCP_vector<primitive_batch_item> items;
};

// The layer of an emitter (batch_info::layer) and, for a straddler, the transit whose field it straddles.
struct batch_layer {
	int layer = 0;
	int entry_id = -1;
	int native_fallback_layer = 0; // Draw whole on this side if no native slot is available.
};

// Layer of an emitter that reaches `radius` around a point, a segment, or the corners of a polygon. With no field in view
// the layer is 0, as in the unmodified engine.
batch_layer batching_layer_of(const vec3d& centre, float radius);
batch_layer batching_layer_of(const vec3d& start, const vec3d& end, float radius);
batch_layer batching_layer_of_vertices(const vertex* verts, int count);

primitive_batch* batching_find_batch(int texture, batch_info::material_type material_id, primitive_type prim_type = PRIM_TYPE_TRIS, bool thruster = false, int warp_slot = -1, batch_layer layer = batch_layer());

// Multiplies the colour of every sprite and beam queued while it is alive: the spectral shift of the glows of a
// transiting ship. Each factor is in [0, 1]; the brightness of a sprite stays in its alpha argument.
class batching_tint_scope {
  public:
	batching_tint_scope(float red, float green, float blue);
	~batching_tint_scope();
	batching_tint_scope(const batching_tint_scope&) = delete;
	batching_tint_scope& operator=(const batching_tint_scope&) = delete;

  private:
	float Previous[3];
};

// Names the Alcubierre transit whose hull the sprites and beams queued while it is alive sit on (-1: none). Light from
// such an emitter is not bent by that transit's own field: its position already follows the hull image.
class batching_emitter_scope {
  public:
	explicit batching_emitter_scope(int transit_id);
	~batching_emitter_scope();
	batching_emitter_scope(const batching_emitter_scope&) = delete;
	batching_emitter_scope& operator=(const batching_emitter_scope&) = delete;

  private:
	int Previous;
};

void batching_add_bitmap(int texture, vertex *pnt, int orient, float rad, float alpha = 1.0f, float depth = 0.0f);
// Optional motion is the world space movement since last frame, for motion vectors. Without it the effect takes the
// motion of whatever is behind it.
void batching_add_volume_bitmap(int texture, vertex *pnt, int orient, float rad, float alpha = 1.0f, float depth = 0.0f, const vec3d* motion = nullptr);
void batching_add_volume_bitmap_rotated(int texture, vertex *pnt, float angle, float rad, float alpha = 1.0f, float depth = 0.0f, const vec3d* motion = nullptr);
void batching_add_distortion_bitmap_rotated(int texture, vertex *pnt, float angle, float rad, float alpha = 1.0f, float depth = 0.0f);
constexpr int WARP_BUBBLE_SLOTS = 16;
void batching_add_warp_bubble(int texture, int bubble_id, const AlcubierreBubbleView& view);
const AlcubierreBubbleView* batching_get_warp_bubble_view(int slot);
// True when a warp bubble has been queued in this frame (its lens will read the scene copy).
bool batching_warp_bubbles_queued();
void batching_add_distortion_beam(int texture, vec3d *start, vec3d *end, float width, float intensity, float offset);
void batching_add_beam(int texture, vec3d *start, vec3d *end, float width, float intensity);
void batching_add_line(vec3d *start, vec3d *end, float widthStart, float widthEnd, color custom_color, bool translucent = true);
void batching_add_polygon(int texture, vec3d *pos, matrix *orient, float width, float height, float alpha = 1.0f);
void batching_add_volume_polygon(int texture, const vec3d* pos, const matrix* orient, float width, float height, float alpha = 1.0f);
void batching_add_laser(int texture, const vec3d *p0, float width1, const vec3d *p1, float width2, int r = 255, int g = 255, int b = 255, const vec3d* motion = nullptr);
void batching_add_quad(int texture, vertex *verts, float trapezoidal_correction = 1.0f);
void batching_add_tri(int texture, vertex *verts);

//these require some blurring the lines between things, but finding the batch in every call gets expensive in some cases such as trails.
void batching_add_quad(int texture, vertex *verts, primitive_batch* batch, float trapezoidal_correction = 1.0f);
void batching_add_tri(int texture, vertex *verts, primitive_batch* batch);

void batching_render_all(bool render_distortions = false);
// Private stock FSR route. Validate before consuming; never drop or
// reorder unrelated items to manufacture a particle-only terminal pass.
void batching_render_private_temporal_particles();
bool batching_private_temporal_queue_empty() noexcept;
void batching_discard_private_temporal_queue() noexcept;

// Builds the pipelines of the warp bubble lens and of the layered emitters once, with zero-area draws.

void batching_shutdown();

// A private renderer may only acquire a fresh process-global batcher. End
// while the same renderer still owns gr_screen's buffer and bitmap dispatch.
void batching_begin_private_renderer();
void batching_end_private_renderer() noexcept;
