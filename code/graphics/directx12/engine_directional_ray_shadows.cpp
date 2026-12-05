#include "engine_directional_ray_shadows.h"

#include "deferred_directional_pass.h"
#include "deferred_point_pass.h"
#include "viewport.h"

#include "globalincs/systemvars.h"
#include "graphics/light.h"
#include "graphics/shadows.h"
#include "lighting/lighting.h"
#include "lighting/lighting_profiles.h"
#include "math/vecmat.h"
#include "object/object.h"
#include "render/3d.h"
#include "ship/ship.h"

#include <algorithm>
#include <cmath>

// Same stable world light list as engine_deferred_lights.cpp.
extern SCP_vector<light> Lights;

namespace graphics::directx12 {
namespace {

bool firstSunMayCast()
{
	return Shadow_quality != ShadowQuality::Disabled && Max_rt_shadow_lights > 0;
}

bool localLightsMayCast()
{
	// Supplying the audited point bytecode is the explicit private
	// quality override; never mutate or use the normal RT quality setting.
	return Shadow_quality != ShadowQuality::Disabled && Max_rt_shadow_local_lights > 0;
}

std::vector<const light*> chosenLocalLights(bool allowCones, bool allowTubes)
{
	struct Candidate {
		const light* source;
		float distanceSquared;
	};
	std::vector<Candidate> eligible;
	// Vulkan stable-sorts by Light_Type, then gathers sphere lights and
	// appends tubes. After filtering to the sphere/cylinder groups this
	// orders points before cones before tubes, preserving each type's
	// insertion order. Rank together by stock Eye_position and let
	// unsupported types consume their original slots.
	for (const auto kind : {Light_Type::Point, Light_Type::Cone, Light_Type::Tube}) {
		for (const auto& entry : Lights) {
			if (entry.type != kind || (entry.flags & LF_NO_RT_SHADOW)) {
				continue;
			}
			vec3d offset;
			vm_vec_sub(&offset, &entry.vec, &Eye_position);
			const auto distanceSquared = vm_vec_mag_squared(&offset);
			if (std::isfinite(distanceSquared)) {
				eligible.push_back({&entry, distanceSquared});
			}
		}
	}
	std::sort(eligible.begin(), eligible.end(), [](const Candidate& a, const Candidate& b) {
		return a.distanceSquared < b.distanceSquared;
	});
	// The private full-screen dispatch uses no point tile list; bound
	// worst-case diagnostic work to stock's smallest local-light budget.
	const auto cap = std::min(eligible.size(), static_cast<std::size_t>(std::clamp(Max_rt_shadow_local_lights, 0, 4)));
	std::vector<const light*> points;
	for (std::size_t i = 0; i < cap; ++i) {
		if (eligible[i].source->type == Light_Type::Point ||
			(allowCones && eligible[i].source->type == Light_Type::Cone) ||
			(allowTubes && eligible[i].source->type == Light_Type::Tube)) {
			points.push_back(eligible[i].source);
		}
	}
	return points;
}

struct ReceiverOrigin {
	vec3d anchor;
	vec3d offset;
	bool allowViewerHull = false;
};

ReceiverOrigin receiverOrigin(bool cockpit)
{
	ReceiverOrigin result{Eye_position, vmd_zero_vector, false};
	if (cockpit && Viewer_obj) {
		result.anchor = Viewer_obj->pos;
		result.offset = leaning_position;
		if (Viewer_obj->type == OBJ_SHIP && Viewer_obj->instance >= 0) {
			result.allowViewerHull = ship_render_player_ship_casts_shadow_on_cockpit();
		}
	}
	return result;
}

matrix4 inverseStockRayReceiverView()
{
	// The cockpit renderer switches gr_view_matrix back to the world
	// camera before shading its completed G-buffer. Stock Vulkan uses the
	// separately saved geometry view for inverse ray reprojection, while
	// light directions and volume model-view still use the current view.
	matrix4 inverse{};
	if (!vm_inverse_matrix4(&inverse, &Shadow_view_matrix_render)) {
		throw std::logic_error("Private DX12 ray lighting requires the stock captured receiver view");
	}
	return inverse;
}

RayTracingDirectionalVisibility::Parameters parametersFor(const light& entry, const vec3d& viewDirection,
	float nearPlane, bool cockpit)
{
	RayTracingDirectionalVisibility::Parameters parameters{};
	parameters.inverseView = inverseStockRayReceiverView();
	const auto origin = receiverOrigin(cockpit);
	parameters.worldViewAnchor = origin.anchor;
	parameters.localViewOffset = origin.offset;
	parameters.allowViewerHull = origin.allowViewerHull;
	parameters.viewDirectionToLight = viewDirection;
	parameters.nearPlane = nearPlane;
	// Must match the embedded DX12 G-buffer and deferred GLSL specializations
	// (GLOBAL_FAR_Z in compile_shader_probe.py), not a runtime viewport far clip.
	parameters.farPlane = 1000000.0f;
	parameters.biasMin = Rt_shadow_bias_min;
	parameters.biasMax = Rt_shadow_bias_max;
	parameters.angularRadiusTangent = entry.source_radius;
	parameters.sampleCount = static_cast<UINT>(std::clamp(shadows_rt_sample_count(), 0, 16));
	return parameters;
}

} // namespace

EngineDirectionalRayShadows::EngineDirectionalRayShadows(ViewportRenderer& viewport, BufferStore& buffers,
	const void* visibilityDxil, std::size_t visibilityDxilBytes, D3D12_SHADER_BYTECODE pointVisibility,
	bool enableConeReceiver, bool enableTubeReceiver, D3D12_SHADER_BYTECODE ambientOcclusion,
	UINT ambientOcclusionSamples)
	: _viewport(viewport), _identity(std::make_shared<int>(0)), _scene(viewport, buffers),
	_coneReceiver(enableConeReceiver), _tubeReceiver(enableTubeReceiver), _ambientOcclusionSamples(ambientOcclusionSamples)
{
	const auto hasSun = visibilityDxil && visibilityDxilBytes;
	const auto hasLocal = pointVisibility.pShaderBytecode && pointVisibility.BytecodeLength;
	const auto hasAo = ambientOcclusion.pShaderBytecode && ambientOcclusion.BytecodeLength &&
		_ambientOcclusionSamples >= 1 && _ambientOcclusionSamples <= 16;
	if (static_cast<bool>(visibilityDxil) != static_cast<bool>(visibilityDxilBytes) ||
		static_cast<bool>(pointVisibility.pShaderBytecode) != static_cast<bool>(pointVisibility.BytecodeLength)) {
		throw std::invalid_argument("Private DX12 ray visibility needs complete audited shader bytecode");
	}
	if ((_coneReceiver || _tubeReceiver) && !hasLocal) {
		throw std::invalid_argument("Private DX12 cone/tube ray receivers need the audited local compute shader");
	}
	if (hasLocal && !hasSun) {
		throw std::invalid_argument("Private DX12 local ray shadows require audited directional shadows");
	}
	if ((ambientOcclusion.pShaderBytecode || ambientOcclusion.BytecodeLength || _ambientOcclusionSamples) && !hasAo) {
		throw std::invalid_argument("Private DX12 ray AO requires audited compute bytecode and 1 to 16 explicit samples");
	}
	if (!hasSun && !hasAo) {
		throw std::invalid_argument("Private DX12 ray lighting needs at least a directional or ambient occlusion receiver");
	}
	if (hasSun) {
		_visibility = std::make_unique<RayTracingDirectionalVisibility>(viewport, visibilityDxil, visibilityDxilBytes);
	}
	if (hasLocal) {
		_pointVisibility = std::make_unique<RayTracingDirectionalVisibility>(viewport, pointVisibility.pShaderBytecode,
			pointVisibility.BytecodeLength, RayTracingDirectionalVisibility::ShaderKind::Point);
	}
	if (hasAo) {
		_ambientOcclusion = std::make_unique<RayTracingDirectionalVisibility>(viewport, ambientOcclusion.pShaderBytecode,
			ambientOcclusion.BytecodeLength, RayTracingDirectionalVisibility::ShaderKind::AmbientOcclusion);
	}
}

EngineDirectionalRayShadows::PreparedCasters EngineDirectionalRayShadows::prepareCasters()
{
	if (!_viewport.activeFrame() || !_viewport.activeFrame()->commands) {
		throw std::logic_error("D3D12 directional ray caster preparation needs an acquired viewport frame");
	}
	PreparedCasters casters;
	casters.owner = _identity;
	casters.recording = _viewport.transientUpload().ticket();
	const auto needsSun = _visibility && firstSunMayCast() && std::any_of(Lights.begin(), Lights.end(), [](const light& entry) {
		return entry.type == Light_Type::Directional;
	});
	// Point lights may be queued by model glowpoints after this world
	// caster prepass. Never infer their eventual absence from Lights here;
	// select the finished receiver scope's lights at deferred resolve.
	// Stock RTAO is independent of sun/shadow selection. Build casters
	// even in a sunless scene whose chosen lighting profile enables AO.
	const bool needsAo = _ambientOcclusion && lighting_profiles::current_rtao_radius() > 0.001f &&
		lighting_profiles::current_rtao_strength() > 0;
	if (needsSun || (_pointVisibility && localLightsMayCast()) || needsAo) {
		casters.scene = _scene.record();
	}
	return casters;
}

void EngineDirectionalRayShadows::requirePrepared(const PreparedCasters& casters) const
{
	const auto* active = _viewport.activeFrame();
	if (!active || !active->commands || casters.owner != _identity ||
		!_viewport.transientUpload().owns(casters.recording) ||
		casters.recording->state != FrameUpload::SubmissionState::Recording) {
		throw std::logic_error("D3D12 deferred ray draw needs caster preparation from this recording");
	}
}

void EngineDirectionalRayShadows::drawDirectional(const PreparedCasters& casters, DeferredDirectionalPass& directional,
	const SceneTargets::DeferredLightingViews& target, const matrix4& receiverView, float nearPlane)
{
	if (!_visibility) {
		throw std::logic_error("Private DX12 AO-only receiver must not replace the ordinary directional light pass");
	}
	requirePrepared(casters);
	auto& upload = _viewport.transientUpload();
	auto* list = _viewport.activeFrame()->commands;
	auto& descriptors = _viewport.transientDescriptors();
	const auto* profile = lighting_profiles::current();
	const auto cockpit = Lighting_mode == lighting_mode::COCKPIT;
	bool first = true;
	for (const auto& entry : Lights) {
		if (entry.type != Light_Type::Directional) {
			continue;
		}
		vec3d towardLight = entry.vec;
		vm_vec_negate(&towardLight);
		vec3d viewDirection;
		vm_vec_transform(&viewDirection, &towardLight, &receiverView, false);
		const auto intensity = cockpit ? profile->cockpit_light_intensity_modifier.handle(entry.intensity) : entry.intensity;
		vec3d diffuse;
		vm_vec_make(&diffuse, entry.r * intensity, entry.g * intensity, entry.b * intensity);
		if (first && casters.scene && firstSunMayCast()) {
			const auto input = parametersFor(entry, viewDirection, nearPlane, cockpit);
			const auto image = _visibility->record(_scene, *casters.scene, target, input);
			const auto visibility = _visibility->retainForRead(image);
			directional.drawRayTraced(list, descriptors, upload, target, diffuse, viewDirection, nearPlane, visibility);
		} else {
			// Empty TLAS is exactly fully visible. Subsequent suns retain
			// the unchanged unshadowed path in this staged first-sun scope.
			directional.draw(list, descriptors, upload, target, diffuse, viewDirection, nearPlane);
		}
		first = false;
	}
}

PrivatePointDraw EngineDirectionalRayShadows::pointOverride(const PreparedCasters& casters, DeferredPointPass& point,
	const SceneTargets::DeferredLightingViews& target, const matrix4&, float nearPlane, bool openGlClipDepth)
{
	if (!_pointVisibility || !localLightsMayCast()) {
		return {};
	}
	requirePrepared(casters);
	if (!casters.scene) {
		return {}; // No caster is stock all-visible, so use the same native BRDF.
	}
	auto selected = chosenLocalLights(_coneReceiver, _tubeReceiver);
	if (selected.empty()) {
		return {};
	}
	PointRayVisibilityParameters params{};
	params.inverseReceiverView = inverseStockRayReceiverView();
	const auto origin = receiverOrigin(Lighting_mode == lighting_mode::COCKPIT);
	params.worldViewAnchor = origin.anchor;
	params.localViewOffset = origin.offset;
	params.allowViewerHull = origin.allowViewerHull;
	params.nearPlane = nearPlane;
	params.packedFarDistance = 1000000.0f; // Stock embedded G-buffer specialization.
	params.biasMin = Rt_shadow_bias_min;
	params.biasMax = Rt_shadow_bias_max;
	params.sampleCount = static_cast<UINT>(std::clamp(shadows_rt_sample_count(), 0, 16));

	return [this, &casters, &point, &target, selected = std::move(selected), params, nearPlane, openGlClipDepth](
			   const light& source, const matrix_uniforms& matrices, const vec3d& diffuse, float radius) {
		if (std::find(selected.begin(), selected.end(), &source) == selected.end()) {
			return false;
		}
		requirePrepared(casters);
		auto input = params;
		input.modelView = matrices.modelViewMatrix;
		input.influenceRadius = radius;
		input.sourceRadius = source.source_radius;
		float tubeLength = 0;
		if (source.type == Light_Type::Cone) {
			input.cone = ConeRayVisibilityShape{source.vec2, source.cone_angle, (source.flags & LF_DUAL_CONE) != 0};
		} else if (source.type == Light_Type::Tube) {
			tubeLength = vm_vec_dist(&source.vec, &source.vec2);
			input.tube = TubeRayVisibilityShape{tubeLength + 2.0f * radius};
		}
		const auto image = _pointVisibility->recordPoint(_scene, *casters.scene, target, input);
		const auto visibility = _pointVisibility->retainForRead(image);
		auto* commands = _viewport.activeFrame()->commands;
		auto& descriptors = _viewport.transientDescriptors();
		auto& upload = _viewport.transientUpload();
		if (input.cone) {
			point.drawRayTracedCone(commands, descriptors, upload, target, matrices, diffuse, radius,
				input.cone->direction, input.cone->outerCos, source.cone_inner_angle, input.cone->dual,
				nearPlane, openGlClipDepth, visibility);
		} else if (input.tube) {
			point.drawRayTracedTube(commands, descriptors, upload, target, matrices, diffuse, radius,
				source.source_radius, tubeLength, nearPlane, openGlClipDepth, visibility);
		} else {
			point.drawRayTracedPoint(commands, descriptors, upload, target, matrices, diffuse, radius,
				source.source_radius, nearPlane, openGlClipDepth, visibility);
		}
		return true;
	};
}

std::optional<SceneTargets::SampledColor> EngineDirectionalRayShadows::ambientOcclusion(const PreparedCasters& casters,
	const SceneTargets::DeferredLightingViews& target, const matrix4&, float nearPlane)
{
	if (!_ambientOcclusion) {
		return std::nullopt;
	}
	requirePrepared(casters);
	const auto radius = lighting_profiles::current_rtao_radius();
	const auto strength = lighting_profiles::current_rtao_strength();
	if (!casters.scene || radius <= 0.001f || strength <= 0.0f) {
		return std::nullopt;
	}

	RayTracingDirectionalVisibility::AmbientOcclusionParameters params{};
	params.inverseView = inverseStockRayReceiverView();
	const auto origin = receiverOrigin(Lighting_mode == lighting_mode::COCKPIT);
	params.worldViewAnchor = origin.anchor;
	params.localViewOffset = origin.offset;
	params.allowViewerHull = origin.allowViewerHull;
	params.nearPlane = nearPlane;
	params.farPlane = 1000000.0f;
	params.radius = radius;
	params.strength = strength;
	params.biasMin = Rt_shadow_bias_min;
	params.biasMax = Rt_shadow_bias_max;
	params.sampleCount = _ambientOcclusionSamples;
	const auto image = _ambientOcclusion->recordAmbientOcclusion(_scene, *casters.scene, target, params);
	return _ambientOcclusion->retainForRead(image);
}

std::optional<ForwardModel::RayScene> EngineDirectionalRayShadows::forwardShadow(const PreparedCasters& casters)
{
	if (!_visibility) {
		return std::nullopt; // AO-only leaves the existing forward receiver intact.
	}
	requirePrepared(casters);
	if (Lighting_mode != lighting_mode::NORMAL || !casters.scene || !firstSunMayCast()) {
		return std::nullopt;
	}
	const auto& anchor = Eye_position.xyz;
	const auto& origin = casters.scene->origin.xyz;
	return ForwardModel::RayScene{_scene.retainForQuery(*casters.scene),
		{anchor.x - origin.x, anchor.y - origin.y, anchor.z - origin.z}};
}

} // namespace graphics::directx12
