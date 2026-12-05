#pragma once

#include "composition_target.h"
#include "frame_descriptors.h"
#include "native_openxr_camera.h"
#include "native_openxr_eye_renderer.h"
#include "scene_targets.h"

#include <exception>

namespace graphics::directx12 {

// The caller supplies stock draw callbacks, not a second game frame.
// All drawing uses the actor's current list and fence-owned transient stores.
class OpenXREyeSceneDraw {
public:
	virtual ~OpenXREyeSceneDraw() = default;

	struct Context {
		const OpenXREyeDrawRecorder::Pass& pass;
		const OpenXRTrackingInfo::OpenXREyeInfo& camera;
		const matrix4& nativeProjection;
		SceneTargets& scene;
		FrameDescriptors& descriptors;
		FrameUpload& upload;
	};

	// Complete nested deferred/particle/etc. phases, leaving geometry open
	// for the actor to close. No access to the desktop viewport or swap chain.
	virtual bool drawWorld(const Context& context) = 0;

	// The input can be HDR scene radiance; apply the game's selected SDR
	// tone map (or SDR scene copy) before returning a display-sRGB composition.
	// A false return abandons both eyes; no unchecked HDR feed can publish.
	virtual bool composeWorld(const Context& context, const SceneTargets::SampledColor& source,
		const FullscreenPass::Target& target) = 0;

	// Target is active and uses stock SDR UI colors; optional depth is exposed
	// via composition.useDepth. No desktop screenshot, mirror or presentation.
	virtual bool drawOverlays(const Context&, CompositionTarget&) { return true; }
};

// OpenXR's runtime images are SRGB textures, while stock Gamma encodes into
// a UNORM image. Stage in the matching linear channel layout, then copy bits
// to the runtime image (no second sRGB transfer curve). No HDR/linear input
// support, temporal history or desktop WSI handling is implied.
class NativeOpenXRSceneActor final : public OpenXREyeDrawRecorder {
public:
	static constexpr auto RgbaFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	static constexpr auto BgraFormat = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;

	struct Options {
		vec3d origin{};
		float worldUnitsPerMetre = 1.0f;
		float nearPlane = 0.1f;
		float farPlane = 100000.0f;
		float gamma = 1.0f;
	};

	// Destroy the session and recorder (retiring all slots) before this actor.
	// Keep the same eye dimensions/format for this actor's session lifetime.
	NativeOpenXRSceneActor(const NativeOpenXRBinding& binding, OpenXREyeSceneDraw& draw, Options options);
	~NativeOpenXRSceneActor() override;

	const void* drawOwnerToken() const noexcept override { return &_draw; }
	bool beginStereo(UINT slot, const std::array<OpenXRStereoEye, 2>& eyes, XrTime displayTime) noexcept override;
	bool recordEye(const Pass& pass) noexcept override;
	void onSubmitted(UINT slot) noexcept override;
	void releaseSlot(UINT slot) noexcept override;

	// No new recenter/slider values while CPU recording is active.
	bool setOrigin(const vec3d& origin) noexcept;
	bool setGamma(float gamma) noexcept;
	std::exception_ptr lastError() const noexcept { return _lastError; }

private:
	struct Targets;
	struct Transients;
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	OpenXREyeSceneDraw& _draw;
	Options _options;
	std::array<std::unique_ptr<Targets>, 2> _targets;
	std::array<std::unique_ptr<Transients>, NativeOpenXREyeRenderer::SlotCount> _slots;
	std::optional<UINT> _recordingSlot;
	std::optional<NativeOpenXRCameras> _cameras;
	std::exception_ptr _lastError;
};

} // namespace graphics::directx12
