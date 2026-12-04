//
//

#include "uniforms.h"
#include "matrix.h"
#include "light.h"
#include "globalincs/systemvars.h"
#include "graphics/2d.h"
#include "shadows.h"
#include "nebula/neb.h"
#include "mod_table/mod_table.h"
#include "lighting/lighting.h"

#define MODEL_SDR_FLAG_MODE_CPP
#include "def_files/data/effects/model_shader_flags.h"

namespace {
void scale_matrix(matrix4& mat, const vec3d& scale) {
	mat.a2d[0][0] *= scale.xyz.x;
	mat.a2d[0][1] *= scale.xyz.x;
	mat.a2d[0][2] *= scale.xyz.x;

	mat.a2d[1][0] *= scale.xyz.y;
	mat.a2d[1][1] *= scale.xyz.y;
	mat.a2d[1][2] *= scale.xyz.y;

	mat.a2d[2][0] *= scale.xyz.z;
	mat.a2d[2][1] *= scale.xyz.z;
	mat.a2d[2][2] *= scale.xyz.z;
}

vec4 make_vec4(const vec3d& v, float w) {
	return {{v.xyz.x, v.xyz.y, v.xyz.z, w}};
}

// A transiting hull is lit by what reaches it through the bubble wall (MODEL.md section 7a, item 5): the
// solved interior lights replace the engine's directional and exterior lights, and the lights that are
// inside the bubble stay as they are.
void apply_interior_lighting(graphics::model_uniform_data* data_out, const AlcubierreHullOptics* optics)
{
	if (optics == nullptr || !optics->interior_lit) {
		return;
	}
	graphics::model_light kept[graphics::MAX_UNIFORM_LIGHTS];
	int kept_count = 0;
	vec3d center_view;
	vm_vec_transform(&center_view, &optics->center, &gr_view_matrix, true);
	for (int i = 0; i < data_out->n_lights; ++i) {
		const auto& light = data_out->lights[i];
		if (light.light_type == LT_DIRECTIONAL) {
			continue;
		}
		vec3d offset = {{{light.position.xyzw.x - center_view.xyz.x, light.position.xyzw.y - center_view.xyz.y,
			light.position.xyzw.z - center_view.xyz.z}}};
		if (vm_vec_mag(&offset) < optics->interior_radius) {
			kept[kept_count++] = light;
		}
	}

	int count = 0;
	for (int i = 0; i < optics->interior_light_count && count < static_cast<int>(graphics::MAX_UNIFORM_LIGHTS); ++i) {
		auto& light = data_out->lights[count++];
		light = graphics::model_light();
		const vec4 world = {{optics->interior_lights[i].direction.xyz.x, optics->interior_lights[i].direction.xyz.y,
			optics->interior_lights[i].direction.xyz.z, 0.0f}};
		vm_vec_transform(&light.position, &world, &gr_view_matrix);
		light.diffuse_color = optics->interior_lights[i].color;
		light.light_type = LT_DIRECTIONAL;
	}
	for (int i = 0; i < kept_count && count < static_cast<int>(graphics::MAX_UNIFORM_LIGHTS); ++i) {
		data_out->lights[count++] = kept[i];
	}
	data_out->n_lights = count;

	data_out->ambientFactor.xyz.x *= optics->ambient_scale;
	data_out->ambientFactor.xyz.y *= optics->ambient_scale;
	data_out->ambientFactor.xyz.z *= optics->ambient_scale;
}
}

namespace graphics {
namespace uniforms {

bool warp_environment_usable()
{
	return Neb2_render_mode == NEB2_RENDER_NONE;
}

void convert_model_warp(model_warp_data* data_out, const AlcubierreHullOptics& optics)
{
	data_out->warp_center = make_vec4(optics.center, 1.0f);
	data_out->warp_right = make_vec4(optics.right, static_cast<float>(ALCUBIERRE_LATTICE_X));
	data_out->warp_up = make_vec4(optics.up, static_cast<float>(ALCUBIERRE_LATTICE_Y));
	data_out->warp_forward = make_vec4(optics.forward, static_cast<float>(ALCUBIERRE_LATTICE_Z));
	data_out->warp_box_min = make_vec4(optics.box_min, 0.0f);
	data_out->warp_box_max = make_vec4(optics.box_max, 0.0f);
	for (int i = 0; i < ALCUBIERRE_LATTICE_MAX; ++i) {
		data_out->warp_lattice[i] = optics.samples[i];
	}
}

void convert_model_material(model_uniform_data* data_out,
							const model_material& material,
							const matrix4& model_transform,
							const vec3d& scale,
							size_t transform_buffer_offset,
							const matrix4& prev_model_transform,
							int prev_transform_stride) {
	auto shader_flags = material.get_shader_flags();

	Assertion(gr_model_matrix_stack.depth() == 1, "Uniform conversion does not respect previous transforms! "
		"Model matrix stack must be empty!");

	matrix4 scaled_matrix = model_transform;
	scale_matrix(scaled_matrix, scale);

	data_out->modelMatrix = scaled_matrix;
	data_out->prevModelMatrix = prev_model_transform;
	scale_matrix(data_out->prevModelMatrix, scale);
	data_out->prev_transform_stride = prev_transform_stride;
	gr_get_velocity_uniforms(&data_out->velocity);
	data_out->viewMatrix = gr_view_matrix;
	vm_matrix4_x_matrix4(&data_out->modelViewMatrix, &gr_view_matrix, &scaled_matrix);
	data_out->projMatrix = gr_projection_matrix;
	data_out->textureMatrix = gr_texture_matrix;

	data_out->color = material.get_color();

	data_out->vpwidth = 1.0f / i2fl(gr_screen.max_w);
	data_out->vpheight = 1.0f / i2fl(gr_screen.max_h);

	data_out->effect_num = -1;
	data_out->anim_timer = 0;
	data_out->use_clip_plane = 0;

	data_out->warp_active = material.get_hull_optics() != nullptr ? 1 : 0;

	data_out->flags = material.get_shader_runtime_early_flags() | material.get_shader_runtime_flags();

	if (material.get_animated_effect() >= 0) {
		data_out->anim_timer = material.get_animated_effect_time();
		data_out->effect_num = material.get_animated_effect();
	}

	data_out->sBasemapIndex = 0;
	data_out->sAmbientmapIndex = 0;
	data_out->sGlowmapIndex = 0;
	data_out->sMiscmapIndex = 0;
	data_out->sNormalmapIndex = 0;
	data_out->sSpecmapIndex = 0;

	if (material.is_clipped()) {
		auto& clip_info = material.get_clip_plane();

		data_out->use_clip_plane = true;

		vec4 clip_equation;
		clip_equation.xyzw.x = clip_info.normal.xyz.x;
		clip_equation.xyzw.y = clip_info.normal.xyz.y;
		clip_equation.xyzw.z = clip_info.normal.xyz.z;
		clip_equation.xyzw.w = -vm_vec_dot(&clip_info.normal, &clip_info.position);
		data_out->clip_equation = clip_equation;
	}

	if (material.is_lit()) {
		int num_lights = MIN(Num_active_gr_lights, (int)graphics::MAX_UNIFORM_LIGHTS);
		data_out->n_lights = num_lights;

		gr_lighting_fill_uniforms(data_out->lights, sizeof(data_out->lights));

		float light_factor = material.get_light_factor();
		data_out->diffuseFactor.xyz.x = gr_light_color[0] * light_factor;
		data_out->diffuseFactor.xyz.y = gr_light_color[1] * light_factor;
		data_out->diffuseFactor.xyz.z = gr_light_color[2] * light_factor;
		gr_get_ambient_light(&data_out->ambientFactor);
		apply_interior_lighting(data_out, material.get_hull_optics());

		if (material.get_light_factor() > 0.25f && Cmdline_emissive) {
			data_out->emissionFactor.xyz.x = gr_light_emission[0];
			data_out->emissionFactor.xyz.y = gr_light_emission[1];
			data_out->emissionFactor.xyz.z = gr_light_emission[2];
		} else {
			data_out->emissionFactor.xyz.x = gr_light_zero[0];
			data_out->emissionFactor.xyz.y = gr_light_zero[1];
			data_out->emissionFactor.xyz.z = gr_light_zero[2];
		}

	}
	data_out->defaultGloss = 0.6f;

	if (material.get_texture_map(TM_BASE_TYPE) >= 0) {
		if (material.is_desaturated()) {
			data_out->desaturate = 1;
		} else {
			data_out->desaturate = 0;
		}


		switch (material.get_blend_mode()) {
		case ALPHA_BLEND_PREMULTIPLIED:
			data_out->blend_alpha = 1;
			break;
		case ALPHA_BLEND_ADDITIVE:
			data_out->blend_alpha = 2;
			break;
		default:
			data_out->blend_alpha = 0;
			break;
		}

		data_out->sBasemapIndex = bm_get_array_index(material.get_texture_map(TM_BASE_TYPE));
	}

	if (material.get_texture_map(TM_GLOW_TYPE) >= 0) {
		data_out->sGlowmapIndex = bm_get_array_index(material.get_texture_map(TM_GLOW_TYPE));
	}


	bool is_spec_gloss;
	const auto specular_map = material.get_specular_map(&is_spec_gloss);
	if (specular_map >= 0) {
		data_out->sSpecmapIndex = bm_get_array_index(specular_map);
		data_out->gammaSpec = is_spec_gloss ? 1 : 0;
		data_out->alphaGloss = is_spec_gloss ? 1 : 0;
	}
	
	if (material.get_texture_map(TM_NORMAL_TYPE) >= 0) {
		data_out->sNormalmapIndex = bm_get_array_index(material.get_texture_map(TM_NORMAL_TYPE));
	}

	if (material.get_texture_map(TM_AMBIENT_TYPE) >= 0) {
		data_out->sAmbientmapIndex = bm_get_array_index(material.get_texture_map(TM_AMBIENT_TYPE));
	}

	if (material.get_texture_map(TM_MISC_TYPE) >= 0) {
		data_out->sMiscmapIndex = bm_get_array_index(material.get_texture_map(TM_MISC_TYPE));
	}



	if (material.is_batched()) {
		data_out->buffer_matrix_offset = (int) transform_buffer_offset;
	}

	// Team colors are passed to the shader here, but the shader needs to handle their application.
	// By default, this is handled through the r and g channels of the misc map, but this can be changed
	// in the shader; test versions of this used the normal map r and b channels
	if (material.get_texture_map(TM_MISC_TYPE) > 0 && material.is_team_color_set()) {
		auto& tm_clr = material.get_team_color();
		vec3d stripe_color;
		vec3d base_color;

		stripe_color.xyz.x = tm_clr.stripe.r;
		stripe_color.xyz.y = tm_clr.stripe.g;
		stripe_color.xyz.z = tm_clr.stripe.b;

		base_color.xyz.x = tm_clr.base.r;
		base_color.xyz.y = tm_clr.base.g;
		base_color.xyz.z = tm_clr.base.b;

		data_out->stripe_color = stripe_color;
		data_out->base_color = base_color;

		data_out->team_glow_enabled = bm_has_alpha_channel(material.get_texture_map(TM_MISC_TYPE)) ? 1 : 0;
	}

	if (material.get_thrust_scale() > 0.0f) {
		data_out->thruster_scale = material.get_thrust_scale();
	}


	if (material.is_fogged()) {
		auto& fog_params = material.get_fog();

		if (fog_params.enabled) {
			float fog_near, fog_density;
			neb2_get_adjusted_fog_values(&fog_near, &fog_density);
			data_out->fogNear = fog_near;
			data_out->fogDensity = fog_density;

			data_out->fogColor.xyzw.x = i2fl(fog_params.r) / 255.0f;
			data_out->fogColor.xyzw.y = i2fl(fog_params.g) / 255.0f;
			data_out->fogColor.xyzw.z = i2fl(fog_params.b) / 255.0f;
			data_out->fogColor.xyzw.w = 1.0f;
		}
	}

	if ( shader_flags & MODEL_SDR_FLAG_THICK_OUTLINES ) {
		data_out->outlineWidth = material.get_outline_thickness();
	}

	if (material.is_alpha_mult_active()) {
		data_out->alphaMult = material.get_alpha_mult();
	}
}

// w of warp_grid: the smoothness tolerance, in pixels, of the lens map read.
static float lens_pass_tolerance(const distortion_material& material)
{
	return material.get_lens_tolerance() > 0.0f ? material.get_lens_tolerance() : alcubierre_lens_config().tolerance;
}

void convert_warp_bubble(graphics::generic_data::effect_distort_data* data_out, const AlcubierreBubbleView& view,
	const distortion_material& material) {
	data_out->warp_anchor = make_vec4(view.anchor, view.radius);
	data_out->warp_heading = make_vec4(view.heading, view.light_speed);
	data_out->warp_right = make_vec4(view.right, view.history);
	data_out->warp_up = make_vec4(view.up, view.arriving ? 1.0f : 0.0f);
	data_out->warp_clock = {{view.time, view.lead_time, view.leg_time, view.peak_speed}};
	data_out->warp_view_x = make_vec4(view.view_x, 0.0f);
	data_out->warp_view_y = make_vec4(view.view_y, 0.0f);
	data_out->warp_view_z = make_vec4(view.view_z, 0.0f);
	data_out->warp_misc = {{view.depth_plane, static_cast<float>(material.get_lens_effort()), 0.0f, 0.0f}};
	data_out->warp_grid = {{static_cast<float>(material.get_lens_pass()), static_cast<float>(material.get_lens_map_width()),
		static_cast<float>(material.get_lens_map_height()), lens_pass_tolerance(material)}};
	static_assert(ALCUBIERRE_BUFFER_HISTORY == 32 && ALCUBIERRE_BUFFER_FINE == 20,
		"effect_distort_data and the distortion shaders hold 32 history samples, the first 20 of them in the fine stretch (ALC_BUFFER_HISTORY and ALC_BUFFER_FINE of alcubierre-lens.sdr)");
	data_out->warp_buf_a = {{view.buffer_radius, view.buffer_hull, view.buffer_strength, view.buffer_age[ALCUBIERRE_BUFFER_HISTORY - 1]}};
	data_out->warp_buf_b = {{view.buffer_on, view.buffer_off, view.buffer_margin, view.buffer_flow_small ? 1.0f : 0.0f}};
	for (int k = 0; k < ALCUBIERRE_BUFFER_HISTORY; ++k) {
		data_out->warp_buf_c[k] = make_vec4(view.buffer_centre[k], view.buffer_flow[k]);
	}
	data_out->warp_buf_t = {{view.buffer_age[ALCUBIERRE_BUFFER_FINE - 1], 0.0f, 0.0f, 0.0f}};
}

void convert_shadow_material(shadow_uniform_data* data_out,
							 const matrix4& model_transform,
							 const vec3d& scale,
							 size_t transform_buffer_offset)
{
	matrix4 scaled_matrix = model_transform;

	scale_matrix(scaled_matrix, scale);

	data_out->modelMatrix = scaled_matrix;

	vm_matrix4_x_matrix4(&data_out->modelViewMatrix, &gr_view_matrix, &scaled_matrix);

	data_out->buffer_matrix_offset = (int) transform_buffer_offset;
}

}
}
