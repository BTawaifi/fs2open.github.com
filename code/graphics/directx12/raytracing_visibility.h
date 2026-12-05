#pragma once

#include "raytracing_scene.h"
#include "raytracing_point_visibility.h"
#include "scene_targets.h"

namespace graphics::directx12 {

// Staged per-light deferred directional visibility. No game registration:
// forward, local-light, and ambient-occlusion consumers are separate work.
class RayTracingDirectionalVisibility {
public:
	struct Parameters {
		matrix4 inverseView;
		// Rebase the world anchor first, then add an optional local camera
		// offset (cockpit leaning) to avoid precision loss in large scenes.
		vec3d worldViewAnchor;
		vec3d localViewOffset;
		vec3d viewDirectionToLight;
		float nearPlane;
		float farPlane;
		float biasMin;
		float biasMax;
		float angularRadiusTangent;
		UINT sampleCount;
		bool allowViewerHull;
	};

	class Image {
	public:
		Image() = default;
	private:
		friend class RayTracingDirectionalVisibility;
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		std::shared_ptr<const FrameUpload::Ticket> ticket;
		std::shared_ptr<const void> owner;
	};

	struct AmbientOcclusionParameters {
		matrix4 inverseView;
		vec3d worldViewAnchor;
		vec3d localViewOffset;
		float nearPlane;
		float farPlane; // GLOBAL_FAR_Z of the stock packed G-buffer.
		float radius;
		float strength;
		float biasMin;
		float biasMax;
		UINT sampleCount;
		bool allowViewerHull;
	};

	enum class ShaderKind { Directional, Point, AmbientOcclusion };
	// Exactly the audited cs_6_5 bytecode matching the explicit payload.
	RayTracingDirectionalVisibility(ViewportRenderer& viewport, const void* dxil, std::size_t dxilBytes,
		ShaderKind kind = ShaderKind::Directional);
	RayTracingDirectionalVisibility(const RayTracingDirectionalVisibility&) = delete;
	RayTracingDirectionalVisibility& operator=(const RayTracingDirectionalVisibility&) = delete;

	// Uses the active viewport list. G-buffer views must already be in a
	// shader-readable state including NON_PIXEL_SHADER_RESOURCE.
	Image record(RayTracingShadowScene& sceneOwner, const RayTracingShadowScene::Result& scene,
		const SceneTargets::DeferredLightingViews& gbuffer, const Parameters& parameters);
	// Synthetic native GPU fixtures can supply a real BLAS/TLAS from the
	// same viewport, without instantiating an entire stock mission.
	Image record(RayTracingBuild& builder, const RayTracingBuild::TopLevel& top, const vec3d& sceneOrigin,
		const SceneTargets::DeferredLightingViews& gbuffer, const Parameters& parameters);

	Image recordPoint(RayTracingShadowScene& sceneOwner, const RayTracingShadowScene::Result& scene,
		const SceneTargets::DeferredLightingViews& gbuffer, const PointRayVisibilityParameters& parameters);
	Image recordPoint(RayTracingBuild& builder, const RayTracingBuild::TopLevel& top, const vec3d& sceneOrigin,
		const SceneTargets::DeferredLightingViews& gbuffer, const PointRayVisibilityParameters& parameters);

	Image recordAmbientOcclusion(RayTracingShadowScene& sceneOwner, const RayTracingShadowScene::Result& scene,
		const SceneTargets::DeferredLightingViews& gbuffer, const AmbientOcclusionParameters& parameters);
	Image recordAmbientOcclusion(RayTracingBuild& builder, const RayTracingBuild::TopLevel& top, const vec3d& sceneOrigin,
		const SceneTargets::DeferredLightingViews& gbuffer, const AmbientOcclusionParameters& parameters);

	// The returned view is R32_FLOAT, 0=occluded, 1=fully visible. Its
	// resource is in shader-readable OR COPY_SOURCE state. Acquire again
	// on each consuming recording; use only on this viewport's native list.
	SceneTargets::SampledColor retainForRead(const Image& image);

private:
	Image recordQuery(RayTracingBuild::QueryLease query,
		const SceneTargets::DeferredLightingViews& gbuffer, const void* constants, std::size_t bytes);
	ViewportRenderer& _viewport;
	ShaderKind _kind;
	std::shared_ptr<const void> _identity;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> _root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pipeline;
};

} // namespace graphics::directx12
