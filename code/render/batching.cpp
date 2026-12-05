/*
 * Copyright (C) Freespace Open 2015.  All rights reserved.
 *
 * All source code herein is the property of Freespace Open. You may not sell 
 * or otherwise commercially exploit the source or things you created based on the 
 * source.
 *
*/

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <stdexcept>
#include "render/batching.h"
#include "globalincs/pstypes.h"
#include "globalincs/systemvars.h"
#include "graphics/2d.h"
#include "render/3d.h"
#include "graphics/material.h"
#include "tracing/tracing.h"
#include "ship/alcubierre_perf.h"
#include "ship/alcubierre_render.h"
#include "ship/shipfx.h"
#include "bmpman/bmpman.h"
#include "graphics/render_target_return.h"
#include "graphics/matrix.h"
#include "options/Option.h"

static SCP_map<batch_info, primitive_batch> Batching_primitives;
static SCP_map<batch_buffer_key, primitive_batch_buffer> Batching_buffers;
static int lineTexture = -1;
static bool Batching_private_renderer = false;

void primitive_batch::add_triangle(batch_vertex* v0, batch_vertex* v1, batch_vertex *v2)
{
	Vertices.push_back(*v0);
	Vertices.push_back(*v1);
	Vertices.push_back(*v2);
}

void primitive_batch::add_point_sprite(batch_vertex *p)
{
	Vertices.push_back(*p);
}

size_t primitive_batch::load_buffer(batch_vertex* buffer, size_t n_verts)
{
	size_t verts_to_render = Vertices.size();

	for ( size_t i = 0; i < verts_to_render; ++i) {
		buffer[n_verts+i] = Vertices[i];
	}

	return verts_to_render;
}

void primitive_batch::clear()
{
	Vertices.clear();
}

void primitive_batch::set_motion(size_t first_vertex, const vec3d* motion)
{
	if (motion == nullptr) {
		return;
	}
	for (size_t i = first_vertex; i < Vertices.size(); ++i) {
		Vertices[i].motion.xyzw = {motion->xyz.x, motion->xyz.y, motion->xyz.z, 1.0f};
	}
}

void batching_setup_vertex_layout(vertex_layout *layout, uint vert_mask)
{
	int stride = sizeof(batch_vertex);

	if ( vert_mask & vertex_format_data::mask(vertex_format_data::MOTION4) ) {
		layout->add_vertex_component(vertex_format_data::MOTION4, stride, (int)offsetof(batch_vertex, motion));
	}

	if ( vert_mask & vertex_format_data::mask(vertex_format_data::POSITION3) ) {
		layout->add_vertex_component(vertex_format_data::POSITION3, stride, (int)offsetof(batch_vertex, position));
	}

	if ( vert_mask & vertex_format_data::mask(vertex_format_data::TEX_COORD4) ) {
		layout->add_vertex_component(vertex_format_data::TEX_COORD4, stride, (int)offsetof(batch_vertex, tex_coord));
	}

	if ( vert_mask & vertex_format_data::mask(vertex_format_data::COLOR4) ) {
		layout->add_vertex_component(vertex_format_data::COLOR4, stride, (int)offsetof(batch_vertex, r));
	}

	if ( vert_mask & vertex_format_data::mask(vertex_format_data::RADIUS) ) {
		layout->add_vertex_component(vertex_format_data::RADIUS, stride, (int)offsetof(batch_vertex, radius));
	}

	if ( vert_mask & vertex_format_data::mask(vertex_format_data::UVEC) ) {
		layout->add_vertex_component(vertex_format_data::UVEC, stride, (int)offsetof(batch_vertex, uvec));
	}
}

void batching_init_buffer(primitive_batch_buffer *buffer, primitive_type prim_type, uint vertex_mask)
{
	batching_setup_vertex_layout(&buffer->layout, vertex_mask);

	buffer->buffer_num = gr_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming);
	buffer->buffer_ptr = NULL;
	buffer->buffer_size = 0;
	buffer->desired_buffer_size = 0;
	buffer->prim_type = prim_type;
}

static float Batching_tint[3] = {1.0f, 1.0f, 1.0f};
static int Batching_tint_depth = 0;

batching_tint_scope::batching_tint_scope(float red, float green, float blue)
{
	++Batching_tint_depth;
	for (int i = 0; i < 3; ++i) {
		Previous[i] = Batching_tint[i];
	}
	Batching_tint[0] = red;
	Batching_tint[1] = green;
	Batching_tint[2] = blue;
}

batching_tint_scope::~batching_tint_scope()
{
	--Batching_tint_depth;
	for (int i = 0; i < 3; ++i) {
		Batching_tint[i] = Previous[i];
	}
}

void batching_determine_blend_color(color *clr, int texture, float alpha)
{
	gr_alpha_blend blend_mode = material_determine_blend_mode(texture, true);

	if (Batching_tint_depth == 0) {
		const int value = fl2i(255.0f * alpha);
		if (blend_mode == ALPHA_BLEND_ADDITIVE) {
			gr_init_alphacolor(clr, value, value, value, 255);
		} else {
			gr_init_alphacolor(clr, 255, 255, 255, value);
		}
		return;
	}

	if ( blend_mode == ALPHA_BLEND_ADDITIVE ) {
		gr_init_alphacolor(clr, fl2i(255.0f*alpha*Batching_tint[0]), fl2i(255.0f*alpha*Batching_tint[1]), fl2i(255.0f*alpha*Batching_tint[2]), 255);
	} else {
		gr_init_alphacolor(clr, fl2i(255.0f*Batching_tint[0]), fl2i(255.0f*Batching_tint[1]), fl2i(255.0f*Batching_tint[2]), fl2i(255.0f*alpha));
	}
}

static int Batching_emitter_owner = -1;

batching_emitter_scope::batching_emitter_scope(int transit_id) : Previous(Batching_emitter_owner)
{
	Batching_emitter_owner = transit_id;
}

batching_emitter_scope::~batching_emitter_scope()
{
	Batching_emitter_owner = Previous;
}

// Which draw a sprite, beam or trail belongs to. Light that reaches the camera through the field of an Alcubierre bubble is
// bent with the scene, so it is drawn before the scene copy that the lens reads (layer 0). Everything else is outside
// every field and is drawn after the lenses, unbent (layer 1). An emitter that is partly on each side (layer 2) is drawn
// in both, and each fragment of it is kept in the draw it belongs to (alcubierre-layer.sdr). With no field in view every
// emitter is in layer 0, which is the order of the unmodified engine. Sample points on the emitter decide the layer.
// An entry map serves one straddled field per frame; the frame's first two straddled fields each get one.
static constexpr int ENTRY_MAPS = AlcubierreEntryMapSlots;
static int Entry_owner_ids[ENTRY_MAPS] = {-1, -1};
static int Entry_owner_frame = -1;
static int Layered_batch_frame = -1;
static int Straddler_batch_frame = -1;
// Native ownership is resolved at phase 0, after the nearest lens slots
// are known. Record distinct owners in actual emitter enqueue order.
static SCP_vector<int> Native_entry_candidates;
static int Native_entry_candidate_frame = -1;
static void batching_clear_straddlers(bool purge = false);


static bool batching_claim_entry_owner(int transit)
{
	if (transit < 0) {
		return false;
	}
	if (Entry_owner_frame != Framecount) {
		Entry_owner_frame = Framecount;
		for (auto& owner : Entry_owner_ids) {
			owner = -1;
		}
	}
	for (const int owner : Entry_owner_ids) {
		if (owner == transit) {
			return true;
		}
	}
	for (auto& owner : Entry_owner_ids) {
		if (owner < 0) {
			owner = transit;
			return true;
		}
	}
	return false;
}

static batch_layer batching_layer_of_points(const vec3d* points, int count, float radius)
{
	batch_layer result;
	const auto lensSupport = gr_alcubierre_lens_support();
	if (lensSupport == AlcubierreLensSupport::Unavailable) {
		return result;
	}
	int straddle = -1;
	const int kind = shipfx_alcubierre_classify_points(points, count, radius, Batching_emitter_owner, &straddle);
	if ( kind == 0 ) {
		return result;
	}
	result.layer = 1;
	if ( kind == 2 ) {
		if (lensSupport == AlcubierreLensSupport::DirectOnly) {
			// With no entry map, stock draws each straddler whole in the
			// first batch. Do not tag it for duplicate split draws.
			return {};
		}
		// One entry map serves one field, so at most ENTRY_MAPS fields are split per frame; a straddler of another field is
		// placed by its centre.
		if (lensSupport == AlcubierreLensSupport::NativeLayered && straddle >= 0) {
			result.layer = 2;
			result.entry_id = straddle;
			// Clipped sprites and polygons start their sample list at a corner,
			// not the centre. Use the visible samples' centroid for the whole
			// primitive fallback if this transit does not receive an entry map.
			auto centre = points[0];
			for (int i = 1; i < count; ++i) {
				vm_vec_add2(&centre, &points[i]);
			}
			vm_vec_scale(&centre, 1.0f / count);
			result.native_fallback_layer =
				shipfx_alcubierre_light_crosses_field(centre, Batching_emitter_owner) ? 0 : 1;
		} else if (batching_claim_entry_owner(straddle)) {
			result.layer = 2;
			result.entry_id = straddle;
		} else {
			result.layer = shipfx_alcubierre_light_crosses_field(points[0], Batching_emitter_owner) ? 0 : 1;
		}
	}
	return result;
}

batch_layer batching_layer_of(const vec3d& centre, float radius)
{
	if (!shipfx_alcubierre_has_fields()) {
		return {};
	}
	vec3d points[9];
	// What a viewer sees of a sprite larger than the view is the part inside it, and only that part is layered.
	const int visible = shipfx_alcubierre_visible_sprite_points(centre, radius, points);
	if (visible > 0) {
		return batching_layer_of_points(points, visible, 0.0f);
	}
	points[0] = centre;
	for (int axis = 0; axis < 3; ++axis) {
		points[1 + axis * 2] = centre;
		points[2 + axis * 2] = centre;
		points[1 + axis * 2].a1d[axis] += radius;
		points[2 + axis * 2].a1d[axis] -= radius;
	}
	return batching_layer_of_points(points, 7, radius);
}

batch_layer batching_layer_of(const vec3d& start, const vec3d& end, float radius)
{
	if (!shipfx_alcubierre_has_fields()) {
		return {};
	}
	vec3d points[5];
	vm_vec_avg(&points[0], &start, &end);
	points[1] = start;
	points[2] = end;
	vm_vec_avg(&points[3], &start, &points[0]);
	vm_vec_avg(&points[4], &points[0], &end);
	return batching_layer_of_points(points, 5, radius);
}

batch_layer batching_layer_of_vertices(const vertex* verts, int count)
{
	if (!shipfx_alcubierre_has_fields()) {
		return {};
	}
	vec3d points[4];
	count = std::min(count, 4);
	for (int i = 0; i < count; ++i) {
		points[i] = verts[i].world;
	}
	return batching_layer_of_points(points, count, 0.0f);
}

primitive_batch_buffer* batching_find_buffer(uint vertex_mask, primitive_type prim_type)
{
	batch_buffer_key query(vertex_mask, prim_type);

	SCP_map<batch_buffer_key, primitive_batch_buffer>::iterator iter = Batching_buffers.find(query);

	if ( iter == Batching_buffers.end() ) {
		primitive_batch_buffer *buffer = &Batching_buffers[query];

		batching_init_buffer(buffer, prim_type, vertex_mask);

		return buffer;
	} else {
		return &iter->second;
	}
}

primitive_batch* batching_find_batch(int texture, batch_info::material_type material_id, primitive_type prim_type, bool thruster, int warp_slot, batch_layer layer)
{
	// Use the base texture for finding the batch item since all items can reuse the same texture array
	auto base_tex = bm_get_base_frame(texture);

	if (layer.layer == 2 && gr_alcubierre_lens_support() == AlcubierreLensSupport::NativeLayered) {
		if (layer.entry_id < 0) {
			layer = {};
		} else {
			if (Native_entry_candidate_frame != Framecount) {
				// Discard a missed previous phase 2 before accepting new
				// layer-2 vertices; phase-0 cleanup would delete both.
				if (Straddler_batch_frame != Framecount) {
					batching_clear_straddlers(true);
				}
				Native_entry_candidates.clear();
				Native_entry_candidate_frame = Framecount;
			}
			if (std::find(Native_entry_candidates.begin(), Native_entry_candidates.end(), layer.entry_id) ==
				Native_entry_candidates.end()) {
				Native_entry_candidates.push_back(layer.entry_id);
			}
		}
	}
	batch_info query(material_id, base_tex, prim_type, thruster);
	query.warp_slot = warp_slot;
	query.layer = layer.layer;
	query.entry_id = layer.entry_id;
	query.native_fallback_layer = layer.native_fallback_layer;
	if (layer.layer != 0) {
		Layered_batch_frame = Framecount;
		if (layer.layer == 2) {
			Straddler_batch_frame = Framecount;
		}
	}

	SCP_map<batch_info, primitive_batch>::iterator iter = Batching_primitives.find(query);

	if ( iter == Batching_primitives.end() ) {
		primitive_batch* batch = &Batching_primitives[query];

		*batch = primitive_batch(query);

		return batch;
	} else {
		return &iter->second;
	}
}

uint batching_determine_vertex_layout(batch_info *info)
{
	if ( info->prim_type == PRIM_TYPE_POINTS ) {
		return vertex_format_data::mask(vertex_format_data::POSITION3) 
			| vertex_format_data::mask(vertex_format_data::RADIUS) 
			| vertex_format_data::mask(vertex_format_data::UVEC)
			| vertex_format_data::mask(vertex_format_data::TEX_COORD4);
	}

	// Vulkan's effect shaders always read motion. OpenGL has no slot for it.
	const uint motion = gr_screen.mode == GraphicsAPI::Vulkan ? vertex_format_data::mask(vertex_format_data::MOTION4) : 0;

	if ( info->mat_type == batch_info::VOLUME_EMISSIVE || info->mat_type == batch_info::DISTORTION ||
	     info->mat_type == batch_info::WARP_BUBBLE ) {
		return vertex_format_data::mask(vertex_format_data::POSITION3) 
			| vertex_format_data::mask(vertex_format_data::COLOR4) 
			| vertex_format_data::mask(vertex_format_data::TEX_COORD4)
			| vertex_format_data::mask(vertex_format_data::RADIUS)
			| motion;
	} else {
		return vertex_format_data::mask(vertex_format_data::POSITION3) 
			| vertex_format_data::mask(vertex_format_data::COLOR4) 
			| vertex_format_data::mask(vertex_format_data::TEX_COORD4)
			| motion;
	}
}

void batching_add_bitmap_internal(primitive_batch *batch, int texture, vertex *pnt, int orient, float rad, color *clr, float depth)
{
	Assert(batch->get_render_info().prim_type == PRIM_TYPE_TRIS);

	float radius = rad;
	rad *= 1.41421356f;//1/0.707, becase these are the points of a square or width and height rad

	vec3d PNT(pnt->world);
	vec3d p[4];
	vec3d fvec, rvec, uvec;
	batch_vertex verts[6];

	// get the direction from the point to the eye
	vm_vec_sub(&fvec, &View_position, &PNT);
	vm_vec_normalize_safe(&fvec);

	// get an up vector in the general direction of what we want
	uvec = View_matrix.vec.uvec;

	// make a right vector from the f and up vector, this r vec is exactly what we want, so...
	vm_vec_cross(&rvec, &View_matrix.vec.fvec, &uvec);
	vm_vec_normalize_safe(&rvec);

	// fix the u vec with it
	vm_vec_cross(&uvec, &View_matrix.vec.fvec, &rvec);

	// move the center of the sprite based on the depth parameter
	if ( depth != 0.0f )
		vm_vec_scale_add(&PNT, &PNT, &fvec, depth);

	// move one of the verts to the left
	vm_vec_scale_add(&p[0], &PNT, &rvec, rad);

	// and one to the right
	vm_vec_scale_add(&p[2], &PNT, &rvec, -rad);

	// now move all oof the verts to were they need to be
	vm_vec_scale_add(&p[1], &p[2], &uvec, rad);
	vm_vec_scale_add(&p[3], &p[0], &uvec, -rad);
	vm_vec_scale_add(&p[0], &p[0], &uvec, rad);
	vm_vec_scale_add(&p[2], &p[2], &uvec, -rad);

	//move all the data from the vecs into the verts
	//tri 1
	verts[5].position = p[3];
	verts[4].position = p[2];
	verts[3].position = p[1];

	//tri 2
	verts[2].position = p[3];
	verts[1].position = p[1];
	verts[0].position = p[0];

	// set up the UV coords
	if ( orient & 1 ) {
		// tri 1
		verts[5].tex_coord.xyzw.x = 1.0f;
		verts[4].tex_coord.xyzw.x = 0.0f;
		verts[3].tex_coord.xyzw.x = 0.0f;

		// tri 2
		verts[2].tex_coord.xyzw.x = 1.0f;
		verts[1].tex_coord.xyzw.x = 0.0f;
		verts[0].tex_coord.xyzw.x = 1.0f;
	} else {
		// tri 1
		verts[5].tex_coord.xyzw.x = 0.0f;
		verts[4].tex_coord.xyzw.x = 1.0f;
		verts[3].tex_coord.xyzw.x = 1.0f;

		// tri 2
		verts[2].tex_coord.xyzw.x = 0.0f;
		verts[1].tex_coord.xyzw.x = 1.0f;
		verts[0].tex_coord.xyzw.x = 0.0f;
	}

	if ( orient & 2 ) {
		// tri 1
		verts[5].tex_coord.xyzw.y = 1.0f;
		verts[4].tex_coord.xyzw.y = 1.0f;
		verts[3].tex_coord.xyzw.y = 0.0f;

		// tri 2
		verts[2].tex_coord.xyzw.y = 1.0f;
		verts[1].tex_coord.xyzw.y = 0.0f;
		verts[0].tex_coord.xyzw.y = 0.0f;
	} else {
		// tri 1
		verts[5].tex_coord.xyzw.y = 0.0f;
		verts[4].tex_coord.xyzw.y = 0.0f;
		verts[3].tex_coord.xyzw.y = 1.0f;

		// tri 2
		verts[2].tex_coord.xyzw.y = 0.0f;
		verts[1].tex_coord.xyzw.y = 1.0f;
		verts[0].tex_coord.xyzw.y = 1.0f;
	}

	auto array_index = texture - batch->get_render_info().texture;
	for (int i = 0; i < 6 ; i++) {
		verts[i].r = clr->red;
		verts[i].g = clr->green;
		verts[i].b = clr->blue;
		verts[i].a = clr->alpha;

		verts[i].radius = radius;

		// Set array index
		verts[i].tex_coord.xyzw.z = (float) array_index;
		verts[i].tex_coord.xyzw.w = 1.0f;
	}

	batch->add_triangle(&verts[5], &verts[4], &verts[3]);
	batch->add_triangle(&verts[2], &verts[1], &verts[0]);
}

void batching_add_bitmap_rotated_internal(primitive_batch *batch, int texture, vertex *pnt, float angle, float rad, color *clr, float depth)
{
	Assert(batch->get_render_info().prim_type == PRIM_TYPE_TRIS);

	float radius = rad;
	rad *= 1.41421356f;//1/0.707, becase these are the points of a square or width and height rad

	extern float Physics_viewer_bank;
	angle -= Physics_viewer_bank;

	if ( angle < 0.0f )
		angle += PI2;
	else if ( angle > PI2 )
		angle -= PI2;

	vec3d PNT(pnt->world);
	vec3d p[4];
	vec3d fvec, rvec, uvec;
	batch_vertex verts[6];

	vm_vec_sub(&fvec, &View_position, &PNT);
	vm_vec_normalize_safe(&fvec);

	vm_rot_point_around_line(&uvec, &View_matrix.vec.uvec, angle, &vmd_zero_vector, &View_matrix.vec.fvec);

	vm_vec_cross(&rvec, &View_matrix.vec.fvec, &uvec);
	vm_vec_normalize_safe(&rvec);
	vm_vec_cross(&uvec, &View_matrix.vec.fvec, &rvec);

	vm_vec_scale_add(&PNT, &PNT, &fvec, depth);
	vm_vec_scale_add(&p[0], &PNT, &rvec, rad);
	vm_vec_scale_add(&p[2], &PNT, &rvec, -rad);

	vm_vec_scale_add(&p[1], &p[2], &uvec, rad);
	vm_vec_scale_add(&p[3], &p[0], &uvec, -rad);
	vm_vec_scale_add(&p[0], &p[0], &uvec, rad);
	vm_vec_scale_add(&p[2], &p[2], &uvec, -rad);


	//move all the data from the vecs into the verts
	//tri 1
	verts[5].position = p[3];
	verts[4].position = p[2];
	verts[3].position = p[1];

	//tri 2
	verts[2].position = p[3];
	verts[1].position = p[1];
	verts[0].position = p[0];

	//tri 1
	verts[5].tex_coord.xyzw.x = 0.0f;	verts[5].tex_coord.xyzw.y = 0.0f;
	verts[4].tex_coord.xyzw.x = 1.0f;	verts[4].tex_coord.xyzw.y = 0.0f;
	verts[3].tex_coord.xyzw.x = 1.0f;	verts[3].tex_coord.xyzw.y = 1.0f;

	//tri 2
	verts[2].tex_coord.xyzw.x = 0.0f;	verts[2].tex_coord.xyzw.y = 0.0f;
	verts[1].tex_coord.xyzw.x = 1.0f;	verts[1].tex_coord.xyzw.y = 1.0f;
	verts[0].tex_coord.xyzw.x = 0.0f;	verts[0].tex_coord.xyzw.y = 1.0f;

	auto array_index = texture - batch->get_render_info().texture;
	for (int i = 0; i < 6 ; i++) {
		verts[i].r = clr->red;
		verts[i].g = clr->green;
		verts[i].b = clr->blue;
		verts[i].a = clr->alpha;

		verts[i].radius = radius;
		verts[i].tex_coord.xyzw.z = (float)array_index;
		verts[i].tex_coord.xyzw.w = 1.0f;
	}

	batch->add_triangle(&verts[0], &verts[1], &verts[2]);
	batch->add_triangle(&verts[3], &verts[4], &verts[5]);
}

void batching_add_polygon_internal(primitive_batch *batch, int texture, const vec3d *pos, const matrix *orient, float width, float height, color *clr)
{
	Assert(batch->get_render_info().prim_type == PRIM_TYPE_TRIS);

	//idiot-proof
	if(width == 0 || height == 0)
		return;

	Assert(pos != NULL);
	Assert(orient != NULL);

	//Let's begin.

	const int NUM_VERTICES = 4;
	vec3d p[NUM_VERTICES] = { ZERO_VECTOR };
	batch_vertex v[NUM_VERTICES];

	p[0].xyz.x = width;
	p[0].xyz.y = height;

	p[1].xyz.x = -width;
	p[1].xyz.y = height;

	p[2].xyz.x = -width;
	p[2].xyz.y = -height;

	p[3].xyz.x = width;
	p[3].xyz.y = -height;

	auto array_index = texture - batch->get_render_info().texture;

	for(int i = 0; i < NUM_VERTICES; i++)
	{
		vec3d tmp = vmd_zero_vector;

		//Rotate correctly
		vm_vec_unrotate(&tmp, &p[i], orient);
		//Move to point in space
		vm_vec_add2(&tmp, pos);

		v[i].position = tmp;

		v[i].r = clr->red;
		v[i].g = clr->green;
		v[i].b = clr->blue;
		v[i].a = clr->alpha;
		v[i].tex_coord.xyzw.z = (float)array_index;
		v[i].tex_coord.xyzw.w = 1.0f;

		v[i].radius = MAX(width * 0.5f, height * 0.5f);
	}

	v[0].tex_coord.xyzw.x = 1.0f;
	v[0].tex_coord.xyzw.y = 0.0f;

	v[1].tex_coord.xyzw.x = 0.0f;
	v[1].tex_coord.xyzw.y = 0.0f;

	v[2].tex_coord.xyzw.x = 0.0f;
	v[2].tex_coord.xyzw.y = 1.0f;

	v[3].tex_coord.xyzw.x = 1.0f;
	v[3].tex_coord.xyzw.y = 1.0f;

	batch->add_triangle(&v[0], &v[1], &v[2]);
	batch->add_triangle(&v[0], &v[2], &v[3]);
}

void batching_add_quad_internal(primitive_batch* batch, int texture, vertex* verts, float trapezoidal_correction = 1.0f)
{
	Assert(batch->get_render_info().prim_type == PRIM_TYPE_TRIS);

	const int NUM_VERTICES = 4;
	batch_vertex v[NUM_VERTICES];

	auto array_index = texture - batch->get_render_info().texture;

	v[0].tex_coord = vm_vec4_new(verts[0].texture_position.u, verts[0].texture_position.v, (float)array_index, 1.0f);
	v[1].tex_coord = vm_vec4_new(verts[1].texture_position.u, verts[1].texture_position.v, (float)array_index, 1.0f);
	v[2].tex_coord = vm_vec4_new(verts[2].texture_position.u, verts[2].texture_position.v * trapezoidal_correction, (float)array_index, trapezoidal_correction);
	v[3].tex_coord = vm_vec4_new(verts[3].texture_position.u, verts[3].texture_position.v, (float)array_index, trapezoidal_correction);

	for ( int i = 0; i < NUM_VERTICES; i++ ) {
		v[i].position = verts[i].world;
		
		v[i].r = verts[i].r;
		v[i].g = verts[i].g;
		v[i].b = verts[i].b;
		v[i].a = verts[i].a;
	}

	batch->add_triangle(&v[0], &v[1], &v[2]);
	batch->add_triangle(&v[0], &v[2], &v[3]);
}

void batching_add_tri_internal(primitive_batch *batch, int texture, vertex *verts)
{
	Assert(batch->get_render_info().prim_type == PRIM_TYPE_TRIS);

	const int NUM_VERTICES = 3;
	batch_vertex v[NUM_VERTICES];

	auto array_index = texture - batch->get_render_info().texture;
	for ( int i = 0; i < NUM_VERTICES; i++ ) {
		v[i].position = verts[i].world;

		v[i].r = verts[i].r;
		v[i].g = verts[i].g;
		v[i].b = verts[i].b;
		v[i].a = verts[i].a;

		v[i].tex_coord.xyzw.x = verts[i].texture_position.u;
		v[i].tex_coord.xyzw.y = verts[i].texture_position.v;
		v[i].tex_coord.xyzw.z = (float)array_index;
		v[i].tex_coord.xyzw.w = 1.0f;
	}

	batch->add_triangle(&v[0], &v[1], &v[2]);
}

void batching_add_beam_internal(primitive_batch *batch, int texture, vec3d *start, vec3d *end, float width, color *clr, float offset)
{
	Assert(batch->get_render_info().prim_type == PRIM_TYPE_TRIS);

	vec3d p[4];
	batch_vertex verts[6];

	vec3d fvec, uvecs, uvece, evec;

	vm_vec_sub(&fvec, start, end);
	vm_vec_normalize_safe(&fvec);

	vm_vec_sub(&evec, &View_position, start);
	vm_vec_normalize_safe(&evec);

	vm_vec_cross(&uvecs, &fvec, &evec);
	vm_vec_normalize_safe(&uvecs);

	vm_vec_sub(&evec, &View_position, end);
	vm_vec_normalize_safe(&evec);

	vm_vec_cross(&uvece, &fvec, &evec);
	vm_vec_normalize_safe(&uvece);

	vm_vec_scale_add(&p[0], start, &uvecs, width);
	vm_vec_scale_add(&p[1], end, &uvece, width);
	vm_vec_scale_add(&p[2], end, &uvece, -width);
	vm_vec_scale_add(&p[3], start, &uvecs, -width);

	//move all the data from the vecs into the verts
	//tri 1
	verts[0].position = p[3];
	verts[1].position = p[2];
	verts[2].position = p[1];

	//tri 2
	verts[3].position = p[3];
	verts[4].position = p[1];
	verts[5].position = p[0];

	//set up the UV coords
	//tri 1
	verts[0].tex_coord.xyzw.x = 0.0f; verts[0].tex_coord.xyzw.y = 0.0f;
	verts[1].tex_coord.xyzw.x = 1.0f; verts[1].tex_coord.xyzw.y = 0.0f;
	verts[2].tex_coord.xyzw.x = 1.0f; verts[2].tex_coord.xyzw.y = 1.0f;

	//tri 2
	verts[3].tex_coord.xyzw.x = 0.0f; verts[3].tex_coord.xyzw.y = 0.0f;
	verts[4].tex_coord.xyzw.x = 1.0f; verts[4].tex_coord.xyzw.y = 1.0f;
	verts[5].tex_coord.xyzw.x = 0.0f; verts[5].tex_coord.xyzw.y = 1.0f;

	auto array_index = texture - batch->get_render_info().texture;
	for(int i = 0; i < 6; i++){
		verts[i].r = clr->red;
		verts[i].g = clr->green;
		verts[i].b = clr->blue;
		verts[i].a = clr->alpha;

		if(offset > 0.0f) {
			verts[i].radius = offset;
		} else {
			verts[i].radius = width;
		}
		verts[i].tex_coord.xyzw.z = (float)array_index;
		verts[i].tex_coord.xyzw.w = 1.0f;
	}

	batch->add_triangle(&verts[0], &verts[1], &verts[2]);
	batch->add_triangle(&verts[3], &verts[4], &verts[5]);
}

void batching_add_line_internal(primitive_batch *batch, int texture, vec3d *start, vec3d *end, float width1, float width2, color *clr)
{
	Assert(batch->get_render_info().prim_type == PRIM_TYPE_TRIS);

	vec3d p[4];
	batch_vertex verts[6];

	vec3d fvec, uvecs, uvece, evec;

	vm_vec_sub(&fvec, start, end);
	vm_vec_normalize_safe(&fvec);

	vm_vec_sub(&evec, &View_position, start);
	vm_vec_normalize_safe(&evec);

	vm_vec_cross(&uvecs, &fvec, &evec);
	vm_vec_normalize_safe(&uvecs);

	vm_vec_sub(&evec, &View_position, end);
	vm_vec_normalize_safe(&evec);

	vm_vec_cross(&uvece, &fvec, &evec);
	vm_vec_normalize_safe(&uvece);

	vm_vec_scale_add(&p[0], start, &uvecs, width1);
	vm_vec_scale_add(&p[1], end, &uvece, width2);
	vm_vec_scale_add(&p[2], end, &uvece, -width2);
	vm_vec_scale_add(&p[3], start, &uvecs, -width1);

	//move all the data from the vecs into the verts
	//tri 1
	verts[0].position = p[3];
	verts[1].position = p[2];
	verts[2].position = p[1];

	//tri 2
	verts[3].position = p[3];
	verts[4].position = p[1];
	verts[5].position = p[0];

	//set up the UV coords
	//tri 1
	verts[0].tex_coord.xyzw.x = 0.0f; verts[0].tex_coord.xyzw.y = 0.0f;
	verts[1].tex_coord.xyzw.x = 1.0f; verts[1].tex_coord.xyzw.y = 0.0f;
	verts[2].tex_coord.xyzw.x = 1.0f; verts[2].tex_coord.xyzw.y = 1.0f;

	//tri 2
	verts[3].tex_coord.xyzw.x = 0.0f; verts[3].tex_coord.xyzw.y = 0.0f;
	verts[4].tex_coord.xyzw.x = 1.0f; verts[4].tex_coord.xyzw.y = 1.0f;
	verts[5].tex_coord.xyzw.x = 0.0f; verts[5].tex_coord.xyzw.y = 1.0f;

	auto array_index = texture - batch->get_render_info().texture;
	for(batch_vertex &vert : verts){
		vert.r = clr->red;
		vert.g = clr->green;
		vert.b = clr->blue;
		vert.a = clr->alpha;

		vert.radius = width1;
		
		vert.tex_coord.xyzw.z = (float)array_index;
		vert.tex_coord.xyzw.w = 1.0f;
	}

	batch->add_triangle(&verts[0], &verts[1], &verts[2]);
	batch->add_triangle(&verts[3], &verts[4], &verts[5]);
}

void batching_add_laser_internal(primitive_batch *batch, int texture, const vec3d *p0, float width1, const vec3d *p1, float width2, int r, int g, int b)
{
	Assert(batch->get_render_info().prim_type == PRIM_TYPE_TRIS);

	width1 *= 0.5f;
	width2 *= 0.5f;

	vec3d uvec, fvec, rvec, center, reye;

	vm_vec_sub( &fvec, p0, p1 );
	vm_vec_normalize_safe( &fvec );

	vm_vec_avg( &center, p0, p1 ); // needed for the return value only
	vm_vec_sub(&reye, &Eye_position, &center);
	vm_vec_normalize(&reye);

	// compute the up vector
	vm_vec_cross(&uvec, &fvec, &reye);
	vm_vec_normalize_safe(&uvec);
	// ... the forward vector
	vm_vec_cross(&fvec, &uvec, &reye);
	vm_vec_normalize_safe(&fvec);
	// now recompute right vector, in case it wasn't entirely perpendiclar
	vm_vec_cross(&rvec, &uvec, &fvec);

	// Now have uvec, which is up vector and rvec which is the normal
	// of the face.

	vec3d start, end;

	vm_vec_scale_add(&start, p0, &fvec, -width1);
	vm_vec_scale_add(&end, p1, &fvec, width2);

	vec3d vecs[4];
	batch_vertex verts[6];

	vm_vec_scale_add( &vecs[0], &end, &uvec, width2 );
	vm_vec_scale_add( &vecs[1], &start, &uvec, width1 );
	vm_vec_scale_add( &vecs[2], &start, &uvec, -width1 );
	vm_vec_scale_add( &vecs[3], &end, &uvec, -width2 );

	verts[0].position = vecs[0];
	verts[1].position = vecs[1];
	verts[2].position = vecs[2];

	verts[3].position = vecs[0];
	verts[4].position = vecs[2];
	verts[5].position = vecs[3];

	auto array_index = texture - batch->get_render_info().texture;

	float ratio = width2 / width1;
	if (width1 <= 0.0f)
		ratio = 999.0f;

	verts[0].tex_coord = vm_vec4_new(1.0f, 0.0f, (float)array_index, ratio);
	verts[1].tex_coord = vm_vec4_new(0.0f, 0.0f, (float)array_index, 1.0f);
	verts[2].tex_coord = vm_vec4_new(0.0f, 1.0f, (float)array_index, 1.0f);
	verts[3].tex_coord = vm_vec4_new(1.0f, 0.0f, (float)array_index, ratio);
	verts[4].tex_coord = vm_vec4_new(0.0f, 1.0f, (float)array_index, 1.0f);
	verts[5].tex_coord = vm_vec4_new(1.0f, ratio, (float)array_index, ratio);

	for (auto& vert : verts) {
		vert.r = (ubyte)r;
		vert.g = (ubyte)g;
		vert.b = (ubyte)b;
		vert.a = 255;
	}

	batch->add_triangle(&verts[0], &verts[1], &verts[2]);
	batch->add_triangle(&verts[3], &verts[4], &verts[5]);
}

void batching_add_bitmap(int texture, vertex *pnt, int orient, float rad, float alpha, float depth)
{
	Assertion((texture >= 0), "batching_add_...() attempted for invalid texture");
	if ( texture < 0 ) {
		return;
	}

	primitive_batch *batch = batching_find_batch(texture, batch_info::FLAT_EMISSIVE, PRIM_TYPE_TRIS, false, -1, batching_layer_of(pnt->world, rad));

	color clr;
	batching_determine_blend_color(&clr, texture, alpha);

	batching_add_bitmap_internal(batch, texture, pnt, orient, rad, &clr, depth);
}

void batching_add_volume_bitmap(int texture, vertex *pnt, int orient, float rad, float alpha, float depth, const vec3d* motion)
{
	Assertion((texture >= 0), "batching_add_...() attempted for invalid texture");
	if ( texture < 0 ) {
		return;
	}

	const batch_layer layer = batching_layer_of(pnt->world, rad);
	primitive_batch *batch;
	
	if ( gr_is_capable(gr_capability::CAPABILITY_SOFT_PARTICLES) ) {
		batch = batching_find_batch(texture, batch_info::VOLUME_EMISSIVE, PRIM_TYPE_TRIS, false, -1, layer);
	} else {
		batch = batching_find_batch(texture, batch_info::FLAT_EMISSIVE, PRIM_TYPE_TRIS, false, -1, layer);
	}

	color clr;
	batching_determine_blend_color(&clr, texture, alpha);

	const size_t first_vertex = batch->num_verts();
	batching_add_bitmap_internal(batch, texture, pnt, orient, rad, &clr, depth);
	batch->set_motion(first_vertex, motion);
}

void batching_add_volume_bitmap_rotated(int texture, vertex *pnt, float angle, float rad, float alpha, float depth, const vec3d* motion)
{
	Assertion((texture >= 0), "batching_add_...() attempted for invalid texture");
	if ( texture < 0 ) {
		return;
	}

	const batch_layer layer = batching_layer_of(pnt->world, rad);
	primitive_batch *batch;

	if ( gr_is_capable(gr_capability::CAPABILITY_SOFT_PARTICLES) ) {
		batch = batching_find_batch(texture, batch_info::VOLUME_EMISSIVE, PRIM_TYPE_TRIS, false, -1, layer);
	} else {
		batch = batching_find_batch(texture, batch_info::FLAT_EMISSIVE, PRIM_TYPE_TRIS, false, -1, layer);
	}

	color clr;
	batching_determine_blend_color(&clr, texture, alpha);

	const size_t first_vertex = batch->num_verts();
	batching_add_bitmap_rotated_internal(batch, texture, pnt, angle, rad, &clr, depth);
	batch->set_motion(first_vertex, motion);
}

// Ordinary distortion can use a native scene snapshot without changing
// the Alcubierre map and timer capabilities of the renderer.
static bool batching_stock_distortion_supported()
{
	if (gr_screen.gf_stock_distortion_ready) {
		return gr_screen.gf_stock_distortion_ready();
	}
	return gr_alcubierre_lens_support() == AlcubierreLensSupport::LegacyDistortion &&
		gr_is_capable(gr_capability::CAPABILITY_DISTORTION);
}

void batching_add_distortion_bitmap_rotated(int texture, vertex *pnt, float angle, float rad, float alpha, float depth)
{
	Assertion((texture >= 0), "batching_add_...() attempted for invalid texture");
	if ( texture < 0 ) {
		return;
	}

	if (!batching_stock_distortion_supported()) {
		return;
	}

	primitive_batch *batch = batching_find_batch(texture, batch_info::DISTORTION);

	color clr;
	batching_determine_blend_color(&clr, texture, alpha);

	batching_add_bitmap_rotated_internal(batch, texture, pnt, angle, rad, &clr, depth);
}

void batching_add_distortion_beam(int texture, vec3d *start, vec3d *end, float width, float intensity, float offset)
{
	Assertion((texture >= 0), "batching_add_...() attempted for invalid texture");
	if ( texture < 0 ) {
		return;
	}

	if (!batching_stock_distortion_supported()) {
		return;
	}

	primitive_batch *batch = batching_find_batch(texture, batch_info::DISTORTION, PRIM_TYPE_TRIS, true);

	color clr;
	batching_determine_blend_color(&clr, texture, intensity);

	batching_add_beam_internal(batch, texture, start, end, width, &clr, offset);
}

// One bubble per slot: the slot picks the batch, and the view is the bubble's own uniform data.
static AlcubierreBubbleView Warp_bubble_views[WARP_BUBBLE_SLOTS];
static int Warp_bubble_ids[WARP_BUBBLE_SLOTS];
// Filter of the straddlers being drawn (material::set_layer_filter): 0 none, 1 beyond the entry, 2 nearer.
static int Batching_split_filter = 0;
static int Warp_bubble_textures[WARP_BUBBLE_SLOTS];
static int Warp_bubble_used = 0;
static int Warp_bubble_frame = -1;

// Slots are handed out per frame in the order bubbles ask for them. When more bubbles than slots are live, the
// farthest bubble loses its lensing: a nearer one takes over the farthest slot and its view.
static int batching_claim_warp_bubble_slot(int bubble_id, const AlcubierreBubbleView& view, bool native, bool& needs_quad)
{
	needs_quad = true;
	if (Warp_bubble_frame != Framecount) {
		Warp_bubble_frame = Framecount;
		Warp_bubble_used = 0;
	}
	for (int i = 0; i < Warp_bubble_used; ++i) {
		if (Warp_bubble_ids[i] == bubble_id) {
			Warp_bubble_views[i] = view;
			needs_quad = false;
			return i;
		}
	}
	if (Warp_bubble_used < WARP_BUBBLE_SLOTS) {
		const int slot = Warp_bubble_used++;
		Warp_bubble_ids[slot] = bubble_id;
		Warp_bubble_views[slot] = view;
		return slot;
	}
	int farthest = 0;
	for (int i = 1; i < WARP_BUBBLE_SLOTS; ++i) {
		if (Warp_bubble_views[i].depth_plane > Warp_bubble_views[farthest].depth_plane) {
			farthest = i;
		}
	}
	if (view.depth_plane >= Warp_bubble_views[farthest].depth_plane) {
		return -1;
	}
	if (native) {
		// A native entry map and the lens quad must both use the current
		// owner's bitmap. Different fireballs can use different glow maps or
		// animation slices, so reusing the evicted owner's quad is incorrect.
		batch_info previous(batch_info::WARP_BUBBLE, bm_get_base_frame(Warp_bubble_textures[farthest]),
			PRIM_TYPE_TRIS, false);
		previous.warp_slot = farthest;
		const auto batch = Batching_primitives.find(previous);
		if (batch != Batching_primitives.end()) {
			batch->second.clear();
		}
	}
	Warp_bubble_ids[farthest] = bubble_id;
	Warp_bubble_views[farthest] = view;
	needs_quad = native;
	return farthest;
}

bool batching_warp_bubbles_queued()
{
	return Warp_bubble_frame == Framecount && Warp_bubble_used > 0;
}

const AlcubierreBubbleView* batching_get_warp_bubble_view(int slot)
{
	return slot >= 0 && slot < WARP_BUBBLE_SLOTS ? &Warp_bubble_views[slot] : nullptr;
}

static batch_vertex batching_warp_quad_vertex(float u, float v, float array_index)
{
	batch_vertex vertex;
	vertex.position = View_position;
	vertex.r = vertex.g = vertex.b = vertex.a = 255;
	vertex.tex_coord = vm_vec4_new(u, v, array_index, -1.0f);
	vertex.radius = 1.0f;
	return vertex;
}

static void batching_add_warp_quad(primitive_batch* batch, float array_index)
{
	batch_vertex corner[4] = {batching_warp_quad_vertex(1.0f, 0.0f, array_index), batching_warp_quad_vertex(0.0f, 0.0f, array_index),
		batching_warp_quad_vertex(0.0f, 1.0f, array_index), batching_warp_quad_vertex(1.0f, 1.0f, array_index)};
	batch->add_triangle(&corner[0], &corner[1], &corner[2]);
	batch->add_triangle(&corner[0], &corner[2], &corner[3]);
}

void batching_add_warp_bubble(int texture, int bubble_id, const AlcubierreBubbleView& view)
{
	const auto lensSupport = gr_alcubierre_lens_support();
	if (texture < 0 || lensSupport == AlcubierreLensSupport::Unavailable ||
		(lensSupport == AlcubierreLensSupport::LegacyDistortion &&
			!gr_is_capable(gr_capability::CAPABILITY_DISTORTION))) {
		return;
	}

	bool needs_quad = true;
	const int slot = batching_claim_warp_bubble_slot(bubble_id, view,
		lensSupport == AlcubierreLensSupport::NativeLayered, needs_quad);
	if (slot < 0 || !needs_quad) {
		return;
	}

	// A quad that fills the screen; the vertex shader places it from the texture coordinates. w < 0 marks it.
	Warp_bubble_textures[slot] = texture;
	auto* batch = batching_find_batch(texture, batch_info::WARP_BUBBLE, PRIM_TYPE_TRIS, false, slot);
	const auto array_index = static_cast<float>(texture - batch->get_render_info().texture);
	batching_add_warp_quad(batch, array_index);
}

void batching_add_beam(int texture, vec3d *start, vec3d *end, float width, float intensity)
{
	Assertion((texture >= 0), "batching_add_...() attempted for invalid texture");
	if ( texture < 0 ) {
		return;
	}

	primitive_batch *batch = batching_find_batch(texture, batch_info::FLAT_EMISSIVE, PRIM_TYPE_TRIS, false, -1, batching_layer_of(*start, *end, width));

	color clr;
	batching_determine_blend_color(&clr, texture, intensity);


	batching_add_beam_internal(batch, texture, start, end, width, &clr, 0.0f);
}

void batching_add_line(vec3d *start, vec3d *end, float widthStart, float widthEnd, color custom_color, bool translucent)
{
	color clr = custom_color;
	primitive_batch *batch;

	//The widths can't be negative. 
	if (widthStart < 0)
	{
		mprintf(("Warning: Neither end of a 3D line can have negative width. Attempted to draw a line with %f widthStart. Changing value to zero.\n", widthStart));
		widthStart = 0;
	}
	if (widthEnd < 0)
	{
		mprintf(("Warning: Neither end of a 3D line can have negative width. Attempted to draw a line with %f widthEnd. Changing value to zero.\n", widthEnd));
		widthEnd = 0;
	}

	//A line can't have zero width on both ends of it. (But it can have zero width on only one of the ends at a time)
	if (widthStart <= 0 && widthEnd <= 0)
	{
		mprintf(("Warning: The width of a 3D line should be > 0 on at least one tip. Attempted to draw a line with %f to %f. Line will not be drawn.\n", widthStart, widthEnd));
		return;
	}

	if (lineTexture < 0)
	{
		// Batches only sample this white texel. No render target or CPU
		// readback is needed, and BMPMan borrows the backing bytes.
		static ubyte whitePixel[4]{255, 255, 255, 255};
		lineTexture = bm_create(32, 1, 1, whitePixel, BMP_TEX_XPARENT);
		if (lineTexture < 0)
		{
			return;
		}
	}

	const batch_layer layer = batching_layer_of(*start, *end, std::max(widthStart, widthEnd));
	if (translucent){
		batch = batching_find_batch(lineTexture, batch_info::FLAT_EMISSIVE, PRIM_TYPE_TRIS, false, -1, layer);
	}
	else {
		batch = batching_find_batch(lineTexture, batch_info::FLAT_OPAQUE, PRIM_TYPE_TRIS, false, -1, layer);
	}
	
	batching_add_line_internal(batch, lineTexture, start, end, widthStart, widthEnd, &clr);
}

void batching_add_laser(int texture, const vec3d *p0, float width1, const vec3d *p1, float width2, int r, int g, int b, const vec3d* motion)
{
	Assertion((texture >= 0), "batching_add_laser() attempted for invalid texture");
	if ( texture < 0 ) {
		return;
	}

	primitive_batch *batch = batching_find_batch(texture, batch_info::FLAT_EMISSIVE, PRIM_TYPE_TRIS, false, -1, batching_layer_of(*p0, *p1, std::max(width1, width2)));

	const size_t first_vertex = batch->num_verts();
	batching_add_laser_internal(batch, texture, p0, width1, p1, width2, r, g, b);
	batch->set_motion(first_vertex, motion);
}

void batching_add_volume_polygon(int texture, const vec3d* pos, const matrix* orient, float width, float height, float alpha)
{
	Assertion((texture >= 0), "batching_add_volume_polygon() attempted for invalid texture");
	if (texture < 0) {
		return;
	}

	const batch_layer layer = batching_layer_of(*pos, std::max(width, height));
	primitive_batch* batch;

	if (gr_is_capable(gr_capability::CAPABILITY_SOFT_PARTICLES)) {
		batch = batching_find_batch(texture, batch_info::VOLUME_EMISSIVE, PRIM_TYPE_TRIS, false, -1, layer);
	} else {
		batch = batching_find_batch(texture, batch_info::FLAT_EMISSIVE, PRIM_TYPE_TRIS, false, -1, layer);
	}

	color clr;
	batching_determine_blend_color(&clr, texture, alpha);

	batching_add_polygon_internal(batch, texture, pos, orient, width, height, &clr);
}

void batching_add_polygon(int texture, vec3d *pos, matrix *orient, float width, float height, float alpha)
{
	Assertion((texture >= 0), "batching_add_polygon() attempted for invalid texture");
	if ( texture < 0 ) {
		return;
	}

	primitive_batch *batch = batching_find_batch(texture, batch_info::FLAT_EMISSIVE, PRIM_TYPE_TRIS, false, -1, batching_layer_of(*pos, std::max(width, height)));

	color clr;
	batching_determine_blend_color(&clr, texture, alpha);

	batching_add_polygon_internal(batch, texture, pos, orient, width, height, &clr);
}

void batching_add_quad(int texture, vertex *verts, float trapezoidal_correction)
{
	Assertion((texture >= 0), "batching_add_quad() attempted for invalid texture");
	if ( texture < 0 ) {
		return;
	}

	primitive_batch *batch = batching_find_batch(texture, batch_info::FLAT_EMISSIVE, PRIM_TYPE_TRIS, false, -1, batching_layer_of_vertices(verts, 4));

	batching_add_quad_internal(batch, texture, verts, trapezoidal_correction);
}

void batching_add_quad(int texture, vertex *verts, primitive_batch *batch, float trapezoidal_correction)
{
	Assertion((texture >= 0), "batching_add_quad() attempted for invalid texture");
	if ( texture < 0 ) {
		return;
	}

	batching_add_quad_internal(batch, texture, verts, trapezoidal_correction);
}
void batching_add_tri(int texture, vertex *verts)
{
	Assertion((texture >= 0), "batching_add_tri() attempted for invalid texture");
	if ( texture < 0 ) {
		return;
	}

	primitive_batch *batch = batching_find_batch(texture, batch_info::FLAT_EMISSIVE, PRIM_TYPE_TRIS, false, -1, batching_layer_of_vertices(verts, 3));

	batching_add_tri_internal(batch, texture, verts);
}

void batching_add_tri(int texture, vertex *verts, primitive_batch *batch)
{
	Assertion((texture >= 0), "batching_add_tri() attempted for invalid texture");
	if ( texture < 0 ) {
		return;
	}

	batching_add_tri_internal(batch, texture, verts);
}

// The lens map: the bubble lens traced at 1 / ALCUBIERRE_LENS_MAP_DIV (default half) resolution on each axis, in RGBA32F (escape direction, then g, or -1
// where the ray never touches the field). The full-resolution pass reads it (effect-distort-f.sdr).
bool Render_target_returns_to_scene = false;
static int Lens_map_handle = -1;
static int Lens_map_screen_w = 0;
static int Lens_map_screen_h = 0;
static bool Lens_map_failed = false;

static int batching_get_lens_map()
{
	if (alcubierre_lens_config().mode != 3) {
		return -1;
	}
	AlcubierreSlowStep slow_step("lens map target");
	// A failed creation is retried when the screen size changes; until then every pixel is traced by the full-resolution pass.
	if (Lens_map_failed) {
		if (Lens_map_screen_w == gr_screen.max_w && Lens_map_screen_h == gr_screen.max_h) {
			return -1;
		}
		Lens_map_failed = false;
	}
	if (Lens_map_handle >= 0 && (!bm_is_valid(Lens_map_handle) || Lens_map_screen_w != gr_screen.max_w || Lens_map_screen_h != gr_screen.max_h)) {
		if (bm_is_valid(Lens_map_handle)) {
			bm_release(Lens_map_handle, 1);
		}
		Lens_map_handle = -1;
	}
	if (Lens_map_handle < 0) {
		const int divisor = alcubierre_lens_config().map_divisor;
		Lens_map_handle = bm_make_render_target((gr_screen.max_w + divisor - 1) / divisor, (gr_screen.max_h + divisor - 1) / divisor,
			BMP_FLAG_RENDER_TARGET_DYNAMIC | BMP_FLAG_RENDER_TARGET_FLOAT32);
		if (Lens_map_handle < 0) {
			Lens_map_failed = true;
			Lens_map_screen_w = gr_screen.max_w;
			Lens_map_screen_h = gr_screen.max_h;
			return -1;
		}
		Lens_map_screen_w = gr_screen.max_w;
		Lens_map_screen_h = gr_screen.max_h;
	}
	return Lens_map_handle;
}

static int batching_lens_effort();

static bool batching_render_lens_map(primitive_batch_item* item, primitive_type prim_type, vertex_layout* layout,
	gr_buffer_handle buffer_num, int lens_map)
{
	AlcubierreSlowStep slow_step("lens map pass");
	int map_w = 0, map_h = 0;
	bm_get_info(lens_map, &map_w, &map_h);
	const matrix4 scene_projection = gr_projection_matrix;
	const matrix4 scene_last_projection = gr_last_projection_matrix;
	Render_target_returns_to_scene = true;
	if (!bm_set_render_target(lens_map, 0)) {
		Render_target_returns_to_scene = false;
		return false;
	}
	distortion_material material_def;
	material_set_distortion(&material_def, item->batch_item_info.texture, false);
	material_def.set_blend_mode(ALPHA_BLEND_NONE);
	material_def.set_depth_mode(ZBUFFER_TYPE_NONE);
	material_def.set_warp_bubble(batching_get_warp_bubble_view(item->batch_item_info.warp_slot));
	material_def.set_lens_pass(1, map_w, map_h);
	material_def.set_lens_effort(batching_lens_effort());
	gr_restore_projection_matrices(scene_projection, scene_last_projection);
	const int map_query = alcubierre_perf::gpu_begin();
	gr_render_primitives_distortion(&material_def, prim_type, layout, (int)item->offset, (int)item->n_verts, buffer_num);
	alcubierre_perf::gpu_end(alcubierre_perf::GPU_MAP, map_query);
	bm_set_render_target(-1);
	gr_restore_projection_matrices(scene_projection, scene_last_projection);
	Render_target_returns_to_scene = false;
	return true;
}

// The precision of the geodesics of the final lens pass. 0 Full: the lens map is read where the interpolation of the
// escape direction is exact to the default tolerance. 1 Adaptive: the loose tolerance while the bubble covers more than
// the threshold share of the screen (with hysteresis). 2 Half: always the loose tolerance. The loose tolerance lets a
// pixel interpolate its escape direction from the half-resolution lens map where the full tolerance would trace its own
// ray; the colour is always shaded at full resolution from that direction, so stars stay sharp and the energy is that
// of the exact lens. The values come from the options (Graphics.AlcubierreLensResolution and
// Graphics.AlcubierreLensCoverage, also set by the command line flags -alc_lens_res and -alc_lens_cover) and
// ALCUBIERRE_LENS_RES / ALCUBIERRE_LENS_COVER override them.
static int Lens_res_option = 1;
static int Lens_cover_option = 15;

// coverity[GLOBAL_INIT_ORDER] -- safe; OptionBuilder::finish() uses Meyers singleton
static auto LensResOption __UNUSED = options::OptionBuilder<int>("Graphics.AlcubierreLensResolution",
                     std::pair<const char*, int>{"Warp Lens Resolution", -1},
                     std::pair<const char*, int>{"Precision of the warp bubble lens. Half, and Adaptive while the bubble covers a large part of the screen, trace fewer rays and interpolate their directions; colours are always shaded at full resolution.", -1})
                     .category(std::make_pair("Graphics", 1825))
                     .level(options::ExpertLevel::Advanced)
                     .values({{0, {"Full", -1}}, {1, {"Adaptive", -1}}, {2, {"Half", -1}}})
                     .default_val(1)
                     .bind_to(&Lens_res_option)
                     .importance(55)
                     .flags({options::OptionFlags::AlcubierreInterface})
                     .finish();

// coverity[GLOBAL_INIT_ORDER] -- safe; OptionBuilder::finish() uses Meyers singleton
static auto LensCoverOption __UNUSED = options::OptionBuilder<int>("Graphics.AlcubierreLensCoverage",
                     std::pair<const char*, int>{"Warp Lens Adaptive Coverage", -1},
                     std::pair<const char*, int>{"Percentage of the screen the warp bubble must cover before the Adaptive lens resolution switches to half resolution.", -1})
                     .category(std::make_pair("Graphics", 1825))
                     .level(options::ExpertLevel::Advanced)
                     .range(1, 100)
                     .default_val(15)
                     .bind_to(&Lens_cover_option)
                     .importance(54)
                     .flags({options::OptionFlags::AlcubierreInterface})
                     .finish();

static int batching_lens_res_mode()
{
	static int env = -2;
	if (env == -2) {
		env = -1;
		if (const char* text = std::getenv("ALCUBIERRE_LENS_RES")) {
			if (!stricmp(text, "full") || !strcmp(text, "0")) {
				env = 0;
			} else if (!stricmp(text, "adaptive") || !strcmp(text, "1")) {
				env = 1;
			} else if (!stricmp(text, "half") || !strcmp(text, "2")) {
				env = 2;
			}
		}
	}
	return env >= 0 ? env : std::clamp(Lens_res_option, 0, 2);
}

static float batching_lens_cover_threshold()
{
	static float env = -1.0f;
	if (env < 0.0f) {
		const char* text = std::getenv("ALCUBIERRE_LENS_COVER");
		env = text ? std::clamp(static_cast<float>(std::atof(text)), 0.001f, 1.0f) : 0.0f;
	}
	return env > 0.0f ? env : static_cast<float>(std::clamp(Lens_cover_option, 1, 100)) / 100.0f;
}

// The share of the screen that the sphere of the bubble projects to (1 when the camera is inside it).
static float batching_bubble_coverage(const AlcubierreBubbleView& view)
{
	const float distance = vm_vec_mag(&view.anchor);
	if (distance <= view.radius) {
		return 1.0f;
	}
	if (view.anchor.xyz.z <= 0.0f) {
		return 0.0f;
	}
	const float tangent = view.radius / std::sqrt(distance * distance - view.radius * view.radius);
	const float radius_px = tangent * std::fabs(gr_projection_matrix.a2d[1][1]) * 0.5f * static_cast<float>(gr_screen.max_h);
	return std::min(1.0f, PI * radius_px * radius_px / (static_cast<float>(gr_screen.max_w) * static_cast<float>(gr_screen.max_h)));
}

// The GPU time of the lens passes of Adaptive, measured with timestamp queries that are read two frames after they
// were written (a result is polled, never waited for). When the lens takes long on the GPU, whatever the cause (a large
// bubble, or a GPU clock that has dropped and is ramping up again), the geodesic tolerance is loosened one step per
// level, and it is restored when the time has been short for a while.
struct LensGpuSample {
	int begin;
	int end;
	int frame;
};

static SCP_vector<LensGpuSample> Lens_gpu_samples;
static int Lens_pressure = 0; // 0 as configured, 1 loose tolerance, 2 looser
static int Lens_calm_frames = 0;
static constexpr float LENS_GPU_LOOSE_MS = 12.0f;
static constexpr float LENS_GPU_LOOSER_MS = 24.0f;
static constexpr int LENS_CALM_FRAMES = 30;

static void batching_lens_pressure_update(float frame_ms)
{
	if (!alcubierre_lens_config().governor) {
		Lens_pressure = 0;
		return;
	}
	const float enter[3] = {0.0f, LENS_GPU_LOOSE_MS, LENS_GPU_LOOSER_MS};
	int wanted = 0;
	for (int level = 1; level <= 2; ++level) {
		// A level is entered above its threshold and left below half of it.
		const float threshold = level <= Lens_pressure ? 0.5f * enter[level] : enter[level];
		if (frame_ms > threshold) {
			wanted = level;
		}
	}
	if (wanted >= Lens_pressure) {
		Lens_pressure = wanted;
		Lens_calm_frames = 0;
	} else if (++Lens_calm_frames >= LENS_CALM_FRAMES) {
		Lens_pressure = wanted;
		Lens_calm_frames = 0;
	}
}

static bool batching_native_lens_timestamps()
{
	return gr_screen.gf_is_capable && gr_is_capable(gr_capability::CAPABILITY_TIMESTAMP_QUERY) &&
		gr_screen.gf_create_query_object && gr_screen.gf_query_value && gr_screen.gf_query_value_available &&
		gr_screen.gf_get_query_value && gr_screen.gf_delete_query_object;
}

static void batching_delete_lens_sample(const LensGpuSample& sample)
{
	gr_delete_query_object(sample.begin);
	gr_delete_query_object(sample.end);
}

// Reads frames at least two draws old without ever waiting. Native deferred
// discard marks an expired query ready with no value, not a fast frame.
static void batching_lens_gpu_poll(bool native = false)
{
	size_t used = 0;
	int current_frame = -1;
	float frame_ms = 0.0f;
	for (; used < Lens_gpu_samples.size(); ++used) {
		const LensGpuSample& sample = Lens_gpu_samples[used];
		const int age = Framecount - sample.frame;
		if (age < 2) {
			break;
		}
		if (!gr_query_value_available(sample.begin) || !gr_query_value_available(sample.end)) {
			if (native && age > 8) {
				continue;
			}
			break;
		}
		const std::uint64_t begin = gr_get_query_value(sample.begin);
		const std::uint64_t end = gr_get_query_value(sample.end);
		if (native && (begin == 0 || end == 0)) {
			continue;
		}
		if (current_frame >= 0 && sample.frame != current_frame) {
			batching_lens_pressure_update(frame_ms);
			frame_ms = 0.0f;
		}
		current_frame = sample.frame;
		frame_ms += end > begin ? static_cast<float>(end - begin) * 1.0e-6f : 0.0f;
	}
	if (current_frame >= 0) {
		batching_lens_pressure_update(frame_ms);
	}
	for (size_t i = 0; i < used; ++i) {
		batching_delete_lens_sample(Lens_gpu_samples[i]);
	}
	Lens_gpu_samples.erase(Lens_gpu_samples.begin(), Lens_gpu_samples.begin() + used);
	while (Lens_gpu_samples.size() > 16) {
		batching_delete_lens_sample(Lens_gpu_samples.front());
		Lens_gpu_samples.erase(Lens_gpu_samples.begin());
	}
}

static int batching_lens_gpu_begin()
{
	const int query = gr_create_query_object();
	if (query >= 0) {
		gr_query_value(query, QueryType::Timestamp);
	}
	return query;
}

static void batching_lens_gpu_end(int begin)
{
	if (begin < 0) {
		return;
	}
	const int end = gr_create_query_object();
	if (end < 0) {
		gr_delete_query_object(begin);
		return;
	}
	gr_query_value(end, QueryType::Timestamp);
	Lens_gpu_samples.push_back({begin, end, Framecount});
}

// Half always, and Adaptive while the lens takes long on the GPU, stop the exterior scan of a ray early.
static int batching_lens_effort()
{
	const int mode = batching_lens_res_mode();
	return (mode == 2 || (mode == 1 && Lens_pressure >= 1)) ? 1 : 0;
}

// The tolerance of the map read: the configured one, or the loose one (twice it at the second pressure level).
static float batching_lens_tolerance(bool loose)
{
	if (!loose) {
		return alcubierre_lens_config().tolerance;
	}
	return alcubierre_lens_config().loose_tolerance * (Lens_pressure >= 2 ? 2.0f : 1.0f);
}

// Slots are reassigned by render traversal each frame, so native adaptive
// hysteresis follows the warp transit, not the transient rendering slot.
struct NativeLensHistory {
	struct Entry { int transit = -1; bool loose = false; };
	struct Bucket { int frame = -1; std::array<Entry, WARP_BUBBLE_SLOTS> entries{}; };
	std::array<Bucket, 2> buckets{};

	constexpr bool update(int frame, int transit, bool adaptive, float coverage, float threshold)
	{
		auto& current = buckets[frame & 1];
		const auto& previous = buckets[(frame & 1) ^ 1];
		if (current.frame != frame) {
			current = {};
			current.frame = frame;
		}
		bool wasLoose = false;
		if (frame > 0 && previous.frame == frame - 1) {
			for (const auto& entry : previous.entries) {
				if (entry.transit == transit) {
					wasLoose = entry.loose;
					break;
				}
			}
		}
		const bool loose = adaptive && coverage > (wasLoose ? 0.7f * threshold : threshold);
		for (auto& entry : current.entries) {
			if (entry.transit == transit || entry.transit < 0) {
				entry = {transit, loose};
				break;
			}
		}
		return loose;
	}
};

static_assert([] {
	NativeLensHistory history;
	return history.update(4, 11, true, 0.6f, 0.5f) &&
		!history.update(4, 12, true, 0.4f, 0.5f) &&
		!history.update(5, 12, true, 0.4f, 0.5f) &&
		history.update(5, 11, true, 0.4f, 0.5f) &&
		!history.update(7, 11, true, 0.4f, 0.5f);
}(), "Native lens hysteresis follows a transit through slot swaps and forgets missed frames");

static NativeLensHistory Native_lens_history;

// Adaptive switches to loose tolerance above the threshold and back to
// default below 70% of it. Legacy keeps its original slot-based history.
static bool batching_lens_use_loose(int slot, const AlcubierreBubbleView* view, bool native = false)
{
	static bool state[WARP_BUBBLE_SLOTS] = {};
	if (view == nullptr || slot < 0 || slot >= WARP_BUBBLE_SLOTS) {
		return false;
	}
	const int mode = batching_lens_res_mode();
	const float coverage = batching_bubble_coverage(*view);
	bool loose = mode == 2;
	if (native) {
		const bool localLoose = Native_lens_history.update(Framecount, Warp_bubble_ids[slot], mode == 1,
			coverage, mode == 1 ? batching_lens_cover_threshold() : 0.0f);
		loose |= mode == 1 && (localLoose || Lens_pressure > 0);
	} else if (mode == 1) {
		const float threshold = batching_lens_cover_threshold();
		state[slot] = state[slot] ? coverage > 0.7f * threshold : coverage > threshold;
		loose = state[slot] || Lens_pressure > 0;
	} else {
		state[slot] = false;
	}
	alcubierre_perf::note_lens(loose, coverage);
	return loose;
}

static int batching_get_entry_map(int index);
static int batching_entry_index(int entry_id);
static bool batching_entry_map_ready();
static bool batching_layer_entry_ready(int entry_id);
static int batching_layer_entry_handle(int entry_id);

static void batching_apply_layer_filter(material* material_def, const primitive_batch_item* item)
{
	if (item->batch_item_info.layer == 2 && Batching_split_filter != 0 &&
		batching_layer_entry_ready(item->batch_item_info.entry_id)) {
		material_def->set_layer_filter(Batching_split_filter, batching_layer_entry_handle(item->batch_item_info.entry_id));
	}
}

// Diagnostic: ALCUBIERRE_LAYER_ONLY=1 draws only the straddler fragments beyond the entry, 2 only the nearer ones.
static int batching_layer_only()
{
	static int only = -1;
	if (only < 0) {
		const char* text = std::getenv("ALCUBIERRE_LAYER_ONLY");
		only = text ? std::atoi(text) : 0;
	}
	return only;
}

// The number of horizontal bands the final lens pass is drawn in (ALCUBIERRE_LENS_TILES, default 4, 1 for a single draw).
static int batching_lens_tile_count()
{
	static int tiles = 0;
	if (tiles == 0) {
		const char* text = std::getenv("ALCUBIERRE_LENS_TILES");
		tiles = text ? std::clamp(std::atoi(text), 1, 16) : 4;
	}
	return tiles;
}

// The final lens pass draws its quad once per band, each draw scissored to its band, so that no single draw covers the
// whole render target. The bands are an even number of rows tall, which keeps the 2 x 2 pixel quads of the screen-space
// derivatives whole; every pixel belongs to exactly one band.
static void batching_render_lens_tiles(distortion_material* material_def, const primitive_batch_item* item, vertex_layout* layout,
	gr_buffer_handle buffer_num)
{
	AlcubierreSlowStep slow_step("lens final pass");
	const int tiles = batching_lens_tile_count();
	const int height = gr_screen.max_h;
	if (tiles <= 1 || height < 2 * tiles) {
		gr_render_primitives_distortion(material_def, PRIM_TYPE_TRIS, layout, (int)item->offset, (int)item->n_verts, buffer_num);
		return;
	}
	for (int band = 0; band < tiles; ++band) {
		const int top = (height * band / tiles) & ~1;
		const int bottom = band + 1 == tiles ? height : ((height * (band + 1) / tiles) & ~1);
		if (bottom <= top) {
			continue;
		}
		gr_set_clip(0, top, gr_screen.max_w, bottom - top, GR_RESIZE_NONE);
		gr_render_primitives_distortion(material_def, PRIM_TYPE_TRIS, layout, (int)item->offset, (int)item->n_verts, buffer_num);
	}
	gr_reset_clip();
}

void batching_render_batch_item(primitive_batch_item* item,
	vertex_layout* layout,
	primitive_type prim_type,
	gr_buffer_handle buffer_num)
{
	if (item->batch_item_info.layer == 2 && batching_layer_only() != 0 && Batching_split_filter != 0 &&
		Batching_split_filter != batching_layer_only() && batching_layer_entry_ready(item->batch_item_info.entry_id)) {
		return;
	}
	GR_DEBUG_SCOPE("Batching render item");
	TRACE_SCOPE(tracing::RenderBatchItem);

	if ( item->batch_item_info.mat_type == batch_info::VOLUME_EMISSIVE ) { // Cmdline_softparticles
		particle_material material_def;

		material_set_unlit_volume(&material_def, item->batch_item_info.texture, prim_type == PRIM_TYPE_POINTS);
		material_def.set_velocity_output(true);
		batching_apply_layer_filter(&material_def, item);
		gr_render_primitives_particle(&material_def, prim_type, layout, (int)item->offset, (int)item->n_verts, buffer_num);
	} else if ( item->batch_item_info.mat_type == batch_info::DISTORTION ||
	            item->batch_item_info.mat_type == batch_info::WARP_BUBBLE ) {
		distortion_material material_def;

		material_set_distortion(&material_def, item->batch_item_info.texture, item->batch_item_info.thruster);
		if (item->batch_item_info.mat_type == batch_info::DISTORTION) {
			gr_render_primitives_distortion(&material_def, PRIM_TYPE_TRIS, layout, (int)item->offset, (int)item->n_verts, buffer_num);
			return;
		}

		const AlcubierreBubbleView* view = batching_get_warp_bubble_view(item->batch_item_info.warp_slot);
		material_def.set_warp_bubble(view);
		alcubierre_perf::Scope perf_scope(alcubierre_perf::CPU_LENS_DRAW, alcubierre_perf::GPU_LENS);
		const auto lensSupport = gr_alcubierre_lens_support();
		if (lensSupport == AlcubierreLensSupport::NativeLayered) {
			// Native targets belong to the bridge; pass 0 carries the
			// stock fallback and the bridge may promote to resolve 2/4.
			if (alcubierre_lens_config().mode == 3) {
				const bool loose = batching_lens_use_loose(item->batch_item_info.warp_slot, view, true);
				material_def.set_lens_pass(0, 0, 0, batching_lens_tolerance(loose));
				material_def.set_lens_effort(batching_lens_effort());
			}
			const bool measure = alcubierre_lens_config().mode == 3 && alcubierre_lens_config().governor &&
				batching_lens_res_mode() == 1 && batching_native_lens_timestamps();
			const int query = measure ? batching_lens_gpu_begin() : -1;
			batching_render_lens_tiles(&material_def, item, layout, buffer_num);
			batching_lens_gpu_end(query);
			return;
		}
		if (lensSupport == AlcubierreLensSupport::DirectOnly) {
			// Retain the stock tiled scissor and far-to-near snapshots;
			// pass 0 comes from the unchanged distortion material default.
			batching_render_lens_tiles(&material_def, item, layout, buffer_num);
			return;
		}
		const bool loose = alcubierre_lens_config().mode == 3 && batching_lens_use_loose(item->batch_item_info.warp_slot, view);
		const bool adaptive = alcubierre_lens_config().mode == 3 && batching_lens_res_mode() == 1;
		const int gpu_query = adaptive ? batching_lens_gpu_begin() : -1;
		const int lens_map = batching_get_lens_map();
		if (lens_map >= 0 && batching_render_lens_map(item, prim_type, layout, buffer_num, lens_map)) {
			material_set_distortion(&material_def, lens_map, false);
			material_def.set_warp_bubble(view);
			int map_w = 0, map_h = 0;
			bm_get_info(lens_map, &map_w, &map_h);
			// Pass 4 reads the lens map like pass 2 and traces the depth it writes exactly, as the entry map is.
			material_def.set_lens_pass(batching_entry_map_ready() ? 4 : 2, map_w, map_h, batching_lens_tolerance(loose));
			material_def.set_lens_effort(batching_lens_effort());
		}
		batching_render_lens_tiles(&material_def, item, layout, buffer_num);
		batching_lens_gpu_end(gpu_query);
	} else if ( item->batch_item_info.mat_type == batch_info::FLAT_OPAQUE) {
		batched_bitmap_material material_def;

		material_set_batched_opaque_bitmap(&material_def, item->batch_item_info.texture, 2.0f);
		material_def.set_velocity_output(true);
		batching_apply_layer_filter(&material_def, item);
		gr_render_primitives_batched(&material_def, PRIM_TYPE_TRIS, layout, (int)item->offset, (int)item->n_verts, buffer_num);
	} else {
		batched_bitmap_material material_def;

		material_set_batched_bitmap(&material_def, item->batch_item_info.texture, 1.0f, 2.0f);
		material_def.set_velocity_output(true);
		batching_apply_layer_filter(&material_def, item);
		gr_render_primitives_batched(&material_def, PRIM_TYPE_TRIS, layout, (int)item->offset, (int)item->n_verts, buffer_num);
	}
}

void batching_allocate_and_load_buffer(primitive_batch_buffer *draw_queue, bool retain_straddlers)
{
	Assert(draw_queue != NULL);

	if ( draw_queue->buffer_size < draw_queue->desired_buffer_size ) {
		if ( draw_queue->buffer_ptr != NULL ) {
			vm_free(draw_queue->buffer_ptr);
		}

		draw_queue->buffer_size = draw_queue->desired_buffer_size;
		draw_queue->buffer_ptr = vm_malloc(draw_queue->desired_buffer_size);
	}

	draw_queue->desired_buffer_size = 0;
	
	size_t offset = 0;
	size_t num_items = draw_queue->items.size();

	for ( size_t i = 0; i < num_items; ++i ) {
		primitive_batch_item *item = &draw_queue->items[i];

		item->offset = offset;
		item->n_verts = item->batch->load_buffer((batch_vertex*)draw_queue->buffer_ptr, offset);
		if (!(retain_straddlers && item->batch_item_info.layer == 2 &&
			batching_layer_entry_ready(item->batch_item_info.entry_id))) {
			item->batch->clear();
		}

		offset += item->n_verts;
	}

	// if there are no items in this batch, we will never render it and thus there is no need to update it in vmem
	if (num_items && draw_queue->buffer_num.isValid()) {
		gr_update_buffer_data(draw_queue->buffer_num, draw_queue->buffer_size, draw_queue->buffer_ptr);
	}
}

// The entry map of the straddlers (alcubierre-layer.sdr): for each pixel, the view depth at
// which its ray first reaches the field. It is traced once before the scene copy and read by both draws of a straddler.
static int Entry_map_handles[ENTRY_MAPS] = {-1, -1};
static int Entry_map_screen_w[ENTRY_MAPS] = {0, 0};
static int Entry_map_screen_h[ENTRY_MAPS] = {0, 0};
static bool Entry_map_failed[ENTRY_MAPS] = {false, false};
static bool Entry_map_ready = false;
static bool Native_entry_map_ready[ENTRY_MAPS]{};
static gr_buffer_handle Native_entry_quad_buffer;
static vertex_layout Native_entry_quad_layout;
static int Straddler_frame = -1;

static bool batching_entry_map_ready()
{
	return Entry_map_ready;
}

static int batching_entry_index(int entry_id)
{
	if (entry_id < 0) {
		return -1;
	}
	for (int i = 0; i < ENTRY_MAPS; ++i) {
		if (Entry_owner_ids[i] == entry_id) {
			return i;
		}
	}
	return -1;
}

static bool batching_layer_entry_ready(int entry_id)
{
	const int index = batching_entry_index(entry_id);
	if (!Entry_map_ready || index < 0) {
		return false;
	}
	const auto support = gr_alcubierre_lens_support();
	return support == AlcubierreLensSupport::LegacyDistortion ||
		(support == AlcubierreLensSupport::NativeLayered && Native_entry_map_ready[index]);
}

static int batching_layer_entry_handle(int entry_id)
{
	const int index = batching_entry_index(entry_id);
	return gr_alcubierre_lens_support() == AlcubierreLensSupport::NativeLayered
		? gr_alcubierre_native_entry_token(index) : batching_get_entry_map(index);
}

static int batching_get_entry_map(int index)
{
	if (index < 0 || index >= ENTRY_MAPS) {
		return -1;
	}
	int& handle = Entry_map_handles[index];
	if (Entry_map_failed[index]) {
		if (Entry_map_screen_w[index] == gr_screen.max_w && Entry_map_screen_h[index] == gr_screen.max_h) {
			return -1;
		}
		Entry_map_failed[index] = false;
	}
	if (handle >= 0 && (!bm_is_valid(handle) || Entry_map_screen_w[index] != gr_screen.max_w || Entry_map_screen_h[index] != gr_screen.max_h)) {
		if (bm_is_valid(handle)) {
			bm_release(handle, 1);
		}
		handle = -1;
	}
	if (handle < 0) {
		// One texel per pixel: a fragment is compared with the entry of its own pixel.
		handle = bm_make_render_target(gr_screen.max_w, gr_screen.max_h,
			BMP_FLAG_RENDER_TARGET_DYNAMIC | BMP_FLAG_RENDER_TARGET_FLOAT32);
		Entry_map_screen_w[index] = gr_screen.max_w;
		Entry_map_screen_h[index] = gr_screen.max_h;
		if (handle < 0) {
			Entry_map_failed[index] = true;
			return -1;
		}
	}
	return handle;
}

static int batching_find_bubble_slot(int bubble_id)
{
	if (Warp_bubble_frame != Framecount) {
		return -1;
	}
	for (int i = 0; i < Warp_bubble_used; ++i) {
		if (Warp_bubble_ids[i] == bubble_id) {
			return i;
		}
	}
	return -1;
}

static bool batching_render_native_entry_map(int slot, int index)
{
	if (slot < 0 || Warp_bubble_textures[slot] < 0 || !gr_screen.gf_alcubierre_prepare_entry) {
		return false;
	}
	if (!Native_entry_quad_buffer.isValid()) {
		Native_entry_quad_layout = vertex_layout{};
		batch_info info(batch_info::WARP_BUBBLE, -1, PRIM_TYPE_TRIS, false);
		batching_setup_vertex_layout(&Native_entry_quad_layout, batching_determine_vertex_layout(&info));
		const batch_vertex corner[4]{batching_warp_quad_vertex(1.0f, 0.0f, 0.0f), batching_warp_quad_vertex(0.0f, 0.0f, 0.0f),
			batching_warp_quad_vertex(0.0f, 1.0f, 0.0f), batching_warp_quad_vertex(1.0f, 1.0f, 0.0f)};
		const batch_vertex vertices[6]{corner[0], corner[1], corner[2], corner[0], corner[2], corner[3]};
		Native_entry_quad_buffer = gr_create_buffer(BufferType::Vertex, BufferUsageHint::Static);
		if (!Native_entry_quad_buffer.isValid()) {
			return false;
		}
		gr_update_buffer_data(Native_entry_quad_buffer, sizeof(vertices), vertices);
	}

	distortion_material material_def;
	material_set_distortion(&material_def, bm_get_base_frame(Warp_bubble_textures[slot]), false);
	material_def.set_warp_bubble(batching_get_warp_bubble_view(slot));
	return gr_screen.gf_alcubierre_prepare_entry(index, &material_def, &Native_entry_quad_layout, Native_entry_quad_buffer);
}

// Traces the entry of the field of one bubble into the entry map, with the pass of the lens shader that writes it.
static bool batching_render_entry_map(int slot, int index)
{
	const int entry_map = batching_get_entry_map(index);
	if (entry_map < 0 || slot < 0 || Warp_bubble_textures[slot] < 0) {
		return false;
	}
	static gr_buffer_handle quad_buffer;
	static vertex_layout quad_layout;
	static bool quad_ready = false;
	if (!quad_ready) {
		batch_info info(batch_info::WARP_BUBBLE, -1, PRIM_TYPE_TRIS, false);
		batching_setup_vertex_layout(&quad_layout, batching_determine_vertex_layout(&info));
		const batch_vertex corner[4] = {batching_warp_quad_vertex(1.0f, 0.0f, 0.0f), batching_warp_quad_vertex(0.0f, 0.0f, 0.0f),
			batching_warp_quad_vertex(0.0f, 1.0f, 0.0f), batching_warp_quad_vertex(1.0f, 1.0f, 0.0f)};
		const batch_vertex vertices[6] = {corner[0], corner[1], corner[2], corner[0], corner[2], corner[3]};
		quad_buffer = gr_create_buffer(BufferType::Vertex, BufferUsageHint::Static);
		gr_update_buffer_data(quad_buffer, sizeof(vertices), vertices);
		quad_ready = true;
	}

	const int base_texture = bm_get_base_frame(Warp_bubble_textures[slot]);
	int map_w = 0, map_h = 0;
	bm_get_info(entry_map, &map_w, &map_h);
	const matrix4 scene_projection = gr_projection_matrix;
	const matrix4 scene_last_projection = gr_last_projection_matrix;
	Render_target_returns_to_scene = true;
	if (!bm_set_render_target(entry_map, 0)) {
		Render_target_returns_to_scene = false;
		return false;
	}
	distortion_material material_def;
	material_set_distortion(&material_def, base_texture, false);
	material_def.set_blend_mode(ALPHA_BLEND_NONE);
	material_def.set_depth_mode(ZBUFFER_TYPE_NONE);
	material_def.set_warp_bubble(batching_get_warp_bubble_view(slot));
	material_def.set_lens_pass(3, map_w, map_h);
	gr_restore_projection_matrices(scene_projection, scene_last_projection);
	const int entry_query = alcubierre_perf::gpu_begin();
	gr_render_primitives_distortion(&material_def, PRIM_TYPE_TRIS, &quad_layout, 0, 6, quad_buffer);
	alcubierre_perf::gpu_end(alcubierre_perf::GPU_ENTRY, entry_query);
	bm_set_render_target(-1);
	gr_restore_projection_matrices(scene_projection, scene_last_projection);
	Render_target_returns_to_scene = false;
	return true;
}

static size_t batching_straddler_vertices()
{
	size_t count = 0;
	for (auto& bi : Batching_primitives) {
		if (bi.first.layer == 2) {
			count += bi.second.num_verts();
		}
	}
	return count;
}

static void batching_clear_straddlers(bool purge)
{
	for (auto it = Batching_primitives.begin(); it != Batching_primitives.end();) {
		if (it->first.layer != 2) {
			++it;
		} else if (purge) {
			it = Batching_primitives.erase(it);
		} else {
			it->second.clear();
			++it;
		}
	}
}

// phase 0: sprites of layer 0 and the scene-side half of the straddlers (drawn before the scene copy); 1: distortions
// and lenses; 2: sprites of layer 1 and the other half of the straddlers.
void batching_load_buffers(int phase)
{
	GR_DEBUG_SCOPE("Batching load buffers");
	TRACE_SCOPE(tracing::LoadBatchingBuffers);

	for (auto &buffer_iter : Batching_buffers) {
		// zero out the buffers
		buffer_iter.second.desired_buffer_size = 0;
	}

	// assign primitive batch items
	for (auto &bi : Batching_primitives) {
		const bool is_distortion = bi.first.mat_type == batch_info::DISTORTION || bi.first.mat_type == batch_info::WARP_BUBBLE;
		if ( is_distortion != (phase == 1) ) {
			continue;
		}
		if (is_distortion) {
			const bool ordinary = bi.first.mat_type == batch_info::DISTORTION;
			const auto lensSupport = gr_alcubierre_lens_support();
			const bool supported = ordinary && gr_screen.gf_stock_distortion_ready ? gr_screen.gf_stock_distortion_ready() :
				lensSupport != AlcubierreLensSupport::Unavailable && !(ordinary && lensSupport == AlcubierreLensSupport::DirectOnly);
			if (!supported) {
				// The native scope may have ended since enqueue. Never carry
				// a stale unsupported draw into a later frame.
				if (bi.second.num_verts() > 0) {
					bi.second.clear();
				}
				continue;
			}
		}
		if ( !is_distortion ) {
			int layer = bi.first.layer;
			if (layer == 2 && gr_alcubierre_lens_support() == AlcubierreLensSupport::NativeLayered &&
				batching_entry_index(bi.first.entry_id) < 0) {
				// A straddler that cannot get a surviving native map is
				// drawn whole on its classified centre side, exactly once.
				layer = bi.first.native_fallback_layer;
			}
			if ( phase == 2 ? (layer == 0 || (layer == 2 && !batching_layer_entry_ready(bi.first.entry_id))) : layer == 1 ) {
				continue;
			}
		}

		size_t num_verts = bi.second.num_verts();

		if ( num_verts > 0 ) {
			batch_info render_info = bi.second.get_render_info();
			uint vertex_mask = batching_determine_vertex_layout(&render_info);

			primitive_batch_buffer *buffer = batching_find_buffer(vertex_mask, render_info.prim_type);
			primitive_batch_item draw_item;

			draw_item.batch_item_info = render_info;
			draw_item.offset = 0;
			draw_item.n_verts = num_verts;
			draw_item.batch = &bi.second;

			buffer->desired_buffer_size += num_verts * sizeof(batch_vertex);
			buffer->items.push_back(draw_item);
		}
	}

	for (auto &buffer_iter : Batching_buffers) {
		batching_allocate_and_load_buffer(&buffer_iter.second, phase == 0 && Entry_map_ready);
	}
}

// One bubble is a lens over the scene copy. Compose far to near, refreshing the
// copy before each additional lens: a moving field can cover rays far from its
// initial anchor, and refraction can sample outside its unrefracted footprint.
static bool batching_bubble_farther(const primitive_batch_item* first, const primitive_batch_item* second)
{
	return batching_get_warp_bubble_view(first->batch_item_info.warp_slot)->depth_plane >
		batching_get_warp_bubble_view(second->batch_item_info.warp_slot)->depth_plane;
}

static void batching_render_bubble_items(primitive_batch_buffer* buffer)
{
	SCP_vector<primitive_batch_item*> bubbles;
	for (auto& item : buffer->items) {
		if (item.batch_item_info.mat_type == batch_info::WARP_BUBBLE) {
			bubbles.push_back(&item);
		}
	}
	std::sort(bubbles.begin(), bubbles.end(), batching_bubble_farther);
	for (size_t i = 0; i < bubbles.size(); ++i) {
		if (i > 0) {
			const int copy_query = alcubierre_perf::gpu_begin();
			gr_copy_effect_texture(EffectSnapshotMode::LensRefresh);
			alcubierre_perf::gpu_end(alcubierre_perf::GPU_COPY, copy_query);
		}
		batching_render_batch_item(bubbles[i], &buffer->layout, buffer->prim_type, buffer->buffer_num);
	}
}

void batching_render_buffer(primitive_batch_buffer *buffer)
{
	GR_DEBUG_SCOPE("Batching render buffer");
	TRACE_SCOPE(tracing::RenderBatchBuffer);

	size_t num_batches = buffer->items.size();

	for ( int j = 0; j < batch_info::NUM_RENDER_TYPES; ++j ) {
		if ( j == batch_info::WARP_BUBBLE ) {
			batching_render_bubble_items(buffer);
			continue;
		}
		for ( size_t i = 0; i < num_batches; ++i ) {
			if ( buffer->items[i].batch_item_info.mat_type != j ) {
				continue;
			}

			batching_render_batch_item(&buffer->items[i], &buffer->layout, buffer->prim_type, buffer->buffer_num);
		}
	}

	buffer->items.clear();
}

static void batching_flush_phase(int phase)
{
	if (phase == 0) {
		if (Straddler_frame >= 0 && Straddler_frame != Framecount &&
			(!Batching_private_renderer || Straddler_batch_frame != Framecount)) {
			batching_clear_straddlers(Batching_private_renderer);
		}
		Straddler_frame = -1;
		Entry_map_ready = false;
		const size_t straddler_vertices = Straddler_batch_frame == Framecount ? batching_straddler_vertices() : 0;
		const auto lensSupport = gr_alcubierre_lens_support();
		if (lensSupport == AlcubierreLensSupport::NativeLayered) {
			// Fill maps only from owners whose final lens survived the
			// nearest-field cap. If writing a map fails, the next owner
			// can still use its slot; successful splits are independent.
			std::fill_n(Entry_owner_ids, ENTRY_MAPS, -1);
			std::fill_n(Native_entry_map_ready, ENTRY_MAPS, false);
			int next = 0;
			if (straddler_vertices > 0 && Native_entry_candidate_frame == Framecount) {
				for (const int owner : Native_entry_candidates) {
					const int slot = batching_find_bubble_slot(owner);
					if (slot >= 0 && batching_render_native_entry_map(slot, next)) {
						Entry_owner_ids[next] = owner;
						Native_entry_map_ready[next++] = true;
						if (next == ENTRY_MAPS) {
							break;
						}
					}
				}
			}
			Entry_map_ready = next != 0;
			if (straddler_vertices > 0) {
				Straddler_frame = Framecount;
			}
		}
		if (straddler_vertices > 0 && lensSupport == AlcubierreLensSupport::LegacyDistortion) {
			// Every straddled field needs its map; if one cannot be traced, the straddlers are all drawn whole.
			bool all_ready = true;
			bool any_owner = false;
			for (int i = 0; i < ENTRY_MAPS; ++i) {
				if (Entry_owner_ids[i] >= 0) {
					any_owner = true;
					all_ready = batching_render_entry_map(batching_find_bubble_slot(Entry_owner_ids[i]), i) && all_ready;
				}
			}
			Entry_map_ready = any_owner && all_ready;
			Straddler_frame = Framecount;
			char text[160];
			snprintf(text, sizeof(text), "straddlers: %zu vertices split at the entry of transits %d and %d, entry maps %s", straddler_vertices,
				Entry_owner_ids[0], Entry_owner_ids[1], Entry_map_ready ? "ready" : "unavailable, drawn whole");
			shipfx_alcubierre_trace_event(text);
		}
	}
	Batching_split_filter = phase == 0 ? (Entry_map_ready ? 1 : 0) : (phase == 2 ? 2 : 0);
	batching_load_buffers(phase);

	for ( auto& buffer : Batching_buffers ) {
		batching_render_buffer(&buffer.second);
	}
}

void batching_render_all(bool render_distortions)
{
	GR_DEBUG_SCOPE("Batching render all");
	TRACE_SCOPE(tracing::DrawEffects);

	const int flush1_query = render_distortions ? alcubierre_perf::gpu_begin() : -1;
	batching_flush_phase(render_distortions ? 1 : 0);
	alcubierre_perf::gpu_end(alcubierre_perf::GPU_FLUSH1, flush1_query);

	if (render_distortions) {
		const auto lensSupport = gr_alcubierre_lens_support();
		if (lensSupport == AlcubierreLensSupport::LegacyDistortion) {
			batching_lens_gpu_poll();
		} else if (lensSupport == AlcubierreLensSupport::NativeLayered && batching_native_lens_timestamps()) {
			batching_lens_gpu_poll(true);
		}
		// Emitters that are outside every field are drawn over the lenses, unbent.
		if (Layered_batch_frame == Framecount) {
			const int flush2_query = alcubierre_perf::gpu_begin();
			batching_flush_phase(2);
			if (lensSupport == AlcubierreLensSupport::NativeLayered) {
				// Native owners include candidates that did not get a map;
				// do not retain per-transit batch keys after both draws.
				batching_clear_straddlers(true);
			}
			alcubierre_perf::gpu_end(alcubierre_perf::GPU_FLUSH2, flush2_query);
		}
		gr_scene_depth_has_forward_hulls = false;
		Entry_map_ready = false;
		Straddler_frame = -1;
	}

	gr_clear_states();
}

void batching_render_private_temporal_particles()
{
	if (!Batching_private_renderer || gr_screen.mode != GraphicsAPI::Direct3D12 || !Gr_motion_vectors_active ||
		!gr_screen.gf_render_primitives_particle || batching_warp_bubbles_queued() ||
		Layered_batch_frame == Framecount || gr_scene_depth_has_forward_hulls) {
		throw std::logic_error("Private temporal terminal batch requires the unlayered native world-motion scene");
	}
	for (const auto& item : Batching_primitives) {
		const auto count = item.second.num_verts();
		if (!count) {
			continue;
		}
		const auto& info = item.first;
		if (info.mat_type != batch_info::VOLUME_EMISSIVE || info.prim_type != PRIM_TYPE_TRIS ||
			info.layer != 0 || info.thruster || count % 3) {
			throw std::logic_error("Private temporal terminal batch rejected an unsupported soft particle item");
		}
		const auto blend = material_determine_blend_mode(info.texture, true);
		if (blend != ALPHA_BLEND_ALPHA_BLEND_ALPHA && blend != ALPHA_BLEND_ADDITIVE) {
			throw std::logic_error("Private temporal terminal batch rejected an unsupported soft particle blend");
		}
	}
	// This stock phase now contains only the vetted terminal class; use
	// its original queue consumption + blend ordering, once.
	batching_render_all(false);
	for (const auto& item : Batching_primitives) {
		if (item.second.num_verts()) {
			throw std::logic_error("Private temporal terminal batch did not consume its exact validated queue");
		}
	}
}

bool batching_private_temporal_queue_empty() noexcept
{
	return Batching_private_renderer && !batching_warp_bubbles_queued() &&
		std::none_of(Batching_primitives.begin(), Batching_primitives.end(),
			[](const auto& item) { return item.second.num_verts() != 0; }) &&
		std::none_of(Batching_buffers.begin(), Batching_buffers.end(),
			[](const auto& buffer) { return !buffer.second.items.empty(); });
}

void batching_discard_private_temporal_queue() noexcept
{
	if (!Batching_private_renderer || gr_screen.mode != GraphicsAPI::Direct3D12) {
		return;
	}
	// Draw items borrow batches; retire the references before clearing the
	// pending vertices. GPU-side resources follow the viewport discard.
	for (auto& buffer : Batching_buffers) {
		buffer.second.items.clear();
		buffer.second.desired_buffer_size = 0;
	}
	Batching_primitives.clear();
	Layered_batch_frame = Straddler_batch_frame = Straddler_frame = Entry_owner_frame = -1;
	Entry_map_ready = false;
	std::fill_n(Native_entry_map_ready, ENTRY_MAPS, false);
	Native_entry_candidates.clear();
	Native_entry_candidate_frame = -1;
	Batching_split_filter = 0;
	Warp_bubble_frame = -1;
	Warp_bubble_used = 0;
	gr_scene_depth_has_forward_hulls = false;
}

void batching_shutdown()
{
	for ( auto buffer_iter = Batching_buffers.begin(); buffer_iter != Batching_buffers.end(); ++buffer_iter ) {
		primitive_batch_buffer *batch_buffer = &buffer_iter->second;

		if ( batch_buffer->buffer_ptr != NULL ) {
			vm_free(batch_buffer->buffer_ptr);
			batch_buffer->buffer_ptr = nullptr;
		}
	}
}

void batching_begin_private_renderer()
{
	if (Batching_private_renderer || !Batching_buffers.empty() || !Batching_primitives.empty() ||
		lineTexture >= 0 || !gr_screen.gf_delete_buffer || !gr_screen.gf_alcubierre_lens_support) {
		throw std::logic_error("Private graphics renderer requires a fresh stock batcher");
	}
	Batching_private_renderer = true;
}

void batching_end_private_renderer() noexcept
{
	if (!Batching_private_renderer) {
		return;
	}
	for (const auto& sample : Lens_gpu_samples) {
		try { batching_delete_lens_sample(sample); } catch (...) {}
	}
	Lens_gpu_samples.clear();
	Lens_pressure = Lens_calm_frames = 0;
	Native_lens_history = {};
	if (Native_entry_quad_buffer.isValid()) {
		try { gr_delete_buffer(Native_entry_quad_buffer); } catch (...) {}
		Native_entry_quad_buffer = gr_buffer_handle{};
	}
	for (auto& entry : Batching_buffers) {
		const auto handle = entry.second.buffer_num;
		if (handle.isValid()) {
			try {
				gr_delete_buffer(handle);
			} catch (...) {
				// The owner's buffer store still retires unreleased handles.
			}
		}
	}
	batching_shutdown();
	Batching_buffers.clear();
	Batching_primitives.clear();
	// bm_close owns the bitmap allocation; do not leave its handle cached.
	lineTexture = -1;
	Layered_batch_frame = Straddler_batch_frame = Straddler_frame = Entry_owner_frame = -1;
	for (auto& owner : Entry_owner_ids) {
		owner = -1;
	}
	Entry_map_ready = false;
	Native_entry_candidates.clear();
	Native_entry_candidate_frame = -1;
	Batching_split_filter = 0;
	Warp_bubble_frame = -1;
	Warp_bubble_used = 0;
	Batching_private_renderer = false;
}
