#pragma once

// Experimental FSR dispatch adapter for a native linear-HDR scene. It is not an
// engine capability: the renderer must still supply complete motion/depth, jitter
// and composition integration. The implementation requires the pinned AMD DX12
// SDK header and matching signed DX12 runtime DLLs (not the bundled Vulkan DLLs).
#include "device.h"

#include <cstdint>
#include <filesystem>
#include <memory>

namespace graphics::directx12 {

class ViewportRenderer;
class TemporalMotionResolve;
struct TemporalMotionConstants;

class TemporalUpscaler {
public:
	struct Extent { UINT width = 0, height = 0; };
	struct Jitter { float x = 0, y = 0, lodBias = 0; };
	struct Inputs {
		ID3D12Resource* color = nullptr;  // Render-sized FP16 RGBA, linear HDR.
		ID3D12Resource* depth = nullptr;  // Render-sized R32_FLOAT, finite standard depth [0,1].
		ID3D12Resource* motion = nullptr; // Render-sized RG16_FLOAT, unjittered, previous minus current UV.
		ID3D12Resource* output = nullptr; // Display-sized FP16 RGBA UAV, distinct from all inputs.
		float frameMilliseconds = 0;
		float cameraNear = 0, cameraFar = 0, verticalFov = 0;
		float preExposure = 1;
		bool discontinuity = false;
		ID3D12Resource* reactive = nullptr; // Optional paired render-size R8_UNORM masks.
		ID3D12Resource* composition = nullptr;
	};

	// The directory must be absolute and trusted by the application. No DLL
	// search in the working directory. The SDK selects a provider for the device.
	TemporalUpscaler(ViewportRenderer& viewport, const std::filesystem::path& runtimeDirectory,
		Extent render, Extent output);
	~TemporalUpscaler();

	TemporalUpscaler(const TemporalUpscaler&) = delete;
	TemporalUpscaler& operator=(const TemporalUpscaler&) = delete;

	// Before rasterizing: apply this frame's pixel-space jitter (Y down) and
	// texture LOD bias. A camera or mission reset is latched at the same point.
	Jitter beginFrame(bool resetHistory);
	// Records only on the owning viewport's active list. The caller owns
	// transitions and descriptor-heap rebind. A prefix before record invalidates
	// that frame's SDK jitter; skip upscaling that frame. Inputs must be
	// NON_PIXEL_SHADER_RESOURCE, output UNORDERED_ACCESS. A failed dispatch
	// may record commands: discard that unsubmitted segment. Replace the
	// adapter after any dispatch whose commands are discarded. The viewport must outlive the adapter.
	void record(const Inputs& inputs);
	// Private composed pass. Call only after the native scene's lens pass and
	// before bloom/tone/HUD. The real raster owner must have applied beginFrame()
	// jitter/LOD bias, own all visible motion producers, and chosen linear HDR.
	// The model-motion diagnostic cannot set completeGeometryMotion. Lens,
	// distortion, soft particles and other unmatched effects need authored
	// motion or an explicit reactive/no-history policy before enabling this.
	// Once any barriers are recorded, errors require discarding the segment.
	struct SceneParameters {
		float frameMilliseconds = 0, cameraVerticalFov = 0, preExposure = 1;
		bool linearHdr = false;
		bool completeGeometryMotion = false;
		bool appliedSdkRasterJitter = false;
	};
	struct SampledOutput {
		ID3D12Resource* image; // Borrowed for downstream draws within the same frame.
		D3D12_SHADER_RESOURCE_VIEW_DESC view;
	};
	SampledOutput recordScene(const TemporalMotionResolve& motionResolve, const TemporalMotionConstants& motion,
		const SceneParameters& frame);
	// After the frame closes, settle history from the accepted segment ticket
	// (including an accepted prefix), not Present's return value.
	// True only when this exact frame's recorded SDK dispatch ticket was submitted.
	bool finishFrame();

private:
	void recordImpl(const Inputs& inputs, bool pixelAndComputeRead);
	class Impl;
	std::shared_ptr<Impl> _impl;
	ViewportRenderer& _viewport;
};

} // namespace graphics::directx12
