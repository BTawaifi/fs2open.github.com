#include "engine_deferred_lights.h"

#include "deferred_ambient_pass.h"
#include "deferred_directional_pass.h"
#include "deferred_point_pass.h"
#include "graphics/light.h"
#include "graphics/shadows.h"
#include "graphics/util/uniform_structs.h"
#include "lighting/lighting.h"
#include "lighting/lighting_profiles.h"
#include "math/vecmat.h"

#include <algorithm>
#include <stdexcept>

// The renderer's unfiltered world light list, also consumed by stock GL
// deferred resolve. scene_lights is a separate, filtered model-light cache.
extern SCP_vector<light> Lights;

namespace graphics::directx12 {
namespace {

vec3d diffuseColor(const light& entry, const lighting_profiles::profile& profile, bool cockpit)
{
	// Type and overall profile adjustments are already applied by light_add_*.
	const auto intensity = cockpit ? profile.cockpit_light_intensity_modifier.handle(entry.intensity) : entry.intensity;
	vec3d diffuse;
	vm_vec_make(&diffuse, entry.r * intensity, entry.g * intensity, entry.b * intensity);
	return diffuse;
}

matrix_uniforms makeMatrices(const matrix4& view, const matrix4& projection, vec3d origin, matrix orientation)
{
	matrix4 model;
	vm_matrix4_set_transform(&model, &orientation, &origin);
	matrix_uniforms out{};
	vm_matrix4_x_matrix4(&out.modelViewMatrix, &view, &model);
	out.projMatrix = projection;
	return out;
}

} // namespace

bool stockDeferredHasDirectionalLight() noexcept
{
	return std::any_of(Lights.begin(), Lights.end(), [](const light& entry) { return entry.type == Light_Type::Directional; });
}

bool stockDeferredHasOnlyDirectionalLights() noexcept
{
	// Actual ambient is drawn from the stock ambient-color profile; an
	// Ambient entry in the unfiltered list is not an implemented light.
	return std::all_of(Lights.begin(), Lights.end(), [](const light& entry) { return entry.type == Light_Type::Directional; });
}

void drawStockDeferredLights(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const SceneTargets::DeferredLightingViews& target, DeferredAmbientPass& ambient, DeferredDirectionalPass& directional,
	DeferredPointPass& volume, const matrix4& view, const matrix4& projection, float nearPlane, bool openGlClipDepth,
	const DeferredEnvironment* environment, const DeferredDirectionalShadow* directionalShadow,
	const std::function<void()>& privateDirectionalOverride, const PrivatePointDraw& privatePointOverride,
	const SceneTargets::SampledColor* privateAmbientOcclusion)
{
	if (directionalShadow && privateDirectionalOverride) {
		throw std::invalid_argument("Choose exactly one DX12 private directional shadow path");
	}
	for (const auto& entry : Lights) {
		switch (entry.type) {
		case Light_Type::Directional:
		case Light_Type::Point:
		case Light_Type::Cone:
		case Light_Type::Tube:
			break;
		case Light_Type::Ambient:
		default:
			throw std::logic_error("D3D12 private stock deferred lighting cannot resolve an extra or unknown light type");
		}
	}

	const auto& profile = *lighting_profiles::current();
	const bool cockpit = Lighting_mode == lighting_mode::COCKPIT;
	const auto adjustedRadius = [&](float radius) {
		return cockpit ? profile.cockpit_light_radius_modifier.handle(radius) : radius;
	};

	// Match GL's stable type sort and grouped draw order without mutating Lights,
	// which other stock renderers may still use for the scene.
	if (privateDirectionalOverride) {
		privateDirectionalOverride();
	} else {
		bool firstDirectional = true;
		for (const auto& entry : Lights) {
			if (entry.type == Light_Type::Directional) {
				vec3d towardLight = entry.vec;
				vm_vec_negate(&towardLight);
				vec3d viewDirection;
				vm_vec_transform(&viewDirection, &towardLight, &view, false);
				if (firstDirectional && Shadow_quality != ShadowQuality::Disabled && !directionalShadow) {
					throw std::logic_error("D3D12 directional light requires its recorded cascades");
				}
				directional.draw(list, descriptors, upload, target, diffuseColor(entry, profile, cockpit), viewDirection, nearPlane,
					firstDirectional ? directionalShadow : nullptr);
				firstDirectional = false;
			}
		}
	}

	vec3d ambientColor;
	gr_get_ambient_light(&ambientColor);
	if (cockpit) {
		vm_vec_scale(&ambientColor, profile.cockpit_light_intensity_modifier.handle(1.0f));
	}
	ambient.draw(list, descriptors, upload, target, ambientColor, nearPlane, environment, privateAmbientOcclusion);

	for (const auto& entry : Lights) {
		if (entry.type == Light_Type::Point) {
			const auto matrices = makeMatrices(view, projection, entry.vec, vmd_identity_matrix);
			const auto diffuse = diffuseColor(entry, profile, cockpit);
			const auto radius = adjustedRadius(std::max(entry.rada, entry.radb));
			if (!privatePointOverride || !privatePointOverride(entry, matrices, diffuse, radius)) {
				volume.draw(list, descriptors, upload, target, matrices, diffuse, radius, entry.source_radius,
					nearPlane, openGlClipDepth);
			}
		}
	}
	for (const auto& entry : Lights) {
		if (entry.type == Light_Type::Cone) {
			const auto matrices = makeMatrices(view, projection, entry.vec, vmd_identity_matrix);
			const auto diffuse = diffuseColor(entry, profile, cockpit);
			const auto radius = adjustedRadius(std::max(entry.rada, entry.radb));
			if (!privatePointOverride || !privatePointOverride(entry, matrices, diffuse, radius)) {
				volume.drawCone(list, descriptors, upload, target, matrices, diffuse, radius, entry.vec2,
					entry.cone_angle, entry.cone_inner_angle, (entry.flags & LF_DUAL_CONE) != 0, nearPlane, openGlClipDepth);
			}
		}
	}
	for (const auto& entry : Lights) {
		if (entry.type == Light_Type::Tube) {
			vec3d direction, origin;
			matrix orientation;
			vm_vec_normalized_dir(&direction, &entry.vec, &entry.vec2);
			vm_vector_2_matrix_norm(&orientation, &direction, nullptr, nullptr);
			// GL backs the origin up by the raw radius even when cockpit radius
			// scaling applies to the cylinder's length and shader attenuation.
			vm_vec_scale_sub(&origin, &entry.vec2, &direction, entry.radb);
			const auto matrices = makeMatrices(view, projection, origin, orientation);
			const auto diffuse = diffuseColor(entry, profile, cockpit);
			const auto radius = adjustedRadius(entry.radb);
			if (!privatePointOverride || !privatePointOverride(entry, matrices, diffuse, radius)) {
				volume.drawTube(list, descriptors, upload, target, matrices, diffuse, radius, entry.source_radius,
					vm_vec_dist(&entry.vec, &entry.vec2), nearPlane, openGlClipDepth);
			}
		}
	}
}

} // namespace graphics::directx12
