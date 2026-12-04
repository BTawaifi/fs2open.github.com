#pragma once

#include "graphics/util/uniform_structs.h"
#include "material.h"

/**
 * @file
 *
 * @brief Contains procedures for converting rendering data into their GPU uniform representations
 */

namespace graphics {
namespace uniforms {

void convert_model_material(model_uniform_data* data_out,
							const model_material& material,
							const matrix4& model_transform,
							const vec3d& scale,
							size_t transform_buffer_offset,
							const matrix4& prev_model_transform,
							int prev_transform_stride);

// Fills the hull image lattice block of a transiting hull's draw.
void convert_model_warp(model_warp_data* data_out, const AlcubierreHullOptics& optics);

/**
 * @brief Whether rays that leave the screen through a warp bubble may take their colour from the environment cubemap
 * The cubemap holds the stars only; in a full nebula the scene is mostly fog, so there the lens keeps to the scene copy.
 */
bool warp_environment_usable();

// Fills the Alcubierre bubble fields of the distortion uniforms.
void convert_warp_bubble(graphics::generic_data::effect_distort_data* data_out, const AlcubierreBubbleView& view,
	const distortion_material& material);

void convert_shadow_material(shadow_uniform_data* data_out,
							 const matrix4& model_transform,
							 const vec3d& scale,
							 size_t transform_buffer_offset);

}
}
