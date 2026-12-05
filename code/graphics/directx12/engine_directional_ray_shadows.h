#pragma once

#include "raytracing_visibility.h"
#include "engine_deferred_lights.h"
#include "forward_model.h"

namespace graphics::directx12 {

class DeferredDirectionalPass;

// Private TLAS/receiver adapter. AO may run independently of the sun
// and local-light receivers, including with stock shadows disabled.
// The caller explicitly supplies audited compute shaders; there is no
// implicit CSM/RT substitution or normal graphics preference.
class EngineDirectionalRayShadows {
public:
	class PreparedCasters {
	public:
		PreparedCasters() = default;
	private:
		friend class EngineDirectionalRayShadows;
		std::shared_ptr<const void> owner;
		std::shared_ptr<const FrameUpload::Ticket> recording;
		std::optional<RayTracingShadowScene::Result> scene;
	};

	// AO-only passes nullptr/0 for the sun and leaves local bytecode and
	// local receiver switches unset. At least one receiver is required.
	EngineDirectionalRayShadows(ViewportRenderer& viewport, BufferStore& buffers,
		const void* visibilityDxil, std::size_t visibilityDxilBytes, D3D12_SHADER_BYTECODE pointVisibility = {},
		bool enableConeReceiver = false, bool enableTubeReceiver = false,
		D3D12_SHADER_BYTECODE ambientOcclusion = {}, UINT ambientOcclusionSamples = 0);
	EngineDirectionalRayShadows(const EngineDirectionalRayShadows&) = delete;
	EngineDirectionalRayShadows& operator=(const EngineDirectionalRayShadows&) = delete;

	// Call at the stock shadow-scene point with the real world Eye_position,
	// before entering either receiver pass. Do not carry a prepared scene
	// across submission, discard, or a readback that splits the recording.
	PreparedCasters prepareCasters();
	bool hasDirectionalShadows() const noexcept { return _visibility != nullptr; }

	// Replaces only the directional portion of stock deferred lighting.
	// Use the actual receiver view matrix and run once per lighting scope.
	// Ambient and unselected local lights still use their ordinary paths.
	void drawDirectional(const PreparedCasters& casters, DeferredDirectionalPass& directional,
		const SceneTargets::DeferredLightingViews& target, const matrix4& receiverView, float nearPlane);

	// Invoke only synchronously in the same deferred receiver resolve.
	PrivatePointDraw pointOverride(const PreparedCasters& casters, DeferredPointPass& point,
		const SceneTargets::DeferredLightingViews& target, const matrix4& receiverView,
		float nearPlane, bool openGlClipDepth);

	// Computes/retains AO once for the matching deferred ambient/IBL
	// receiver only. Null means stock all-visible (no caster/profile AO).
	std::optional<SceneTargets::SampledColor> ambientOcclusion(const PreparedCasters& casters,
		const SceneTargets::DeferredLightingViews& target, const matrix4& receiverView, float nearPlane);

	// Bind only for the ordinary world forward scope. A missing caster
	// or unsupported scope leaves the existing raster receiver intact.
	std::optional<ForwardModel::RayScene> forwardShadow(const PreparedCasters& casters);

private:
	void requirePrepared(const PreparedCasters& casters) const;
	ViewportRenderer& _viewport;
	std::shared_ptr<const void> _identity;
	RayTracingShadowScene _scene;
	std::unique_ptr<RayTracingDirectionalVisibility> _visibility;
	std::unique_ptr<RayTracingDirectionalVisibility> _pointVisibility;
	bool _coneReceiver = false;
	bool _tubeReceiver = false;
	std::unique_ptr<RayTracingDirectionalVisibility> _ambientOcclusion;
	UINT _ambientOcclusionSamples = 0;
};

} // namespace graphics::directx12
