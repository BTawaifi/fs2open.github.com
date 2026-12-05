#pragma once

#include "device.h"
#include "hdr_output_retry.h"
#include "frame_upload.h"
#include "frame_descriptors.h"
#include "solid_draw.h"
#include "scene_targets.h"
#include "scene_extent.h"
#include "composition_target.h"

#include <memory>
#include <optional>

struct SDL_Window;

namespace graphics::generic_data { struct lightshaft_data; }

namespace graphics::directx12 {

class EngineLightshafts;
class StockSmaa;

// The game platform owns the SDL viewport. Destroy this renderer before SDL
// destroys that window. All rendering and window operations use the main thread.
class ViewportRenderer {
public:
	// The HDR leg expects the stock HdrScene tonemapper's extended sRGB:
	// SDR-space 1.0 in the FP16 composition remains paper white for UI.
	struct Hdr10Output {
		float paperWhiteNits;
		float peakNits;
	};
	ViewportRenderer(SDL_Window* window, bool warp = false, bool debug = false,
		std::optional<Hdr10Output> hdr10 = std::nullopt, SceneRenderScale sceneScale = {},
		std::optional<SceneExtent> fixedSceneExtent = std::nullopt, bool nativeSceneFallback = false);
	ViewportRenderer(const ViewportRenderer&) = delete;
	ViewportRenderer& operator=(const ViewportRenderer&) = delete;

	bool beginFrame(SwapChain::Recording& recording);
	SwapChain::Checkpoint synchronizationPoint();
	// Optional top-left pixel readback waits for the submitted frame.
	bool present(bool vsync, std::array<std::uint8_t, 4>* readback = nullptr, std::array<UINT, 2> pixelAt = {},
		SwapChain::Screenshot* screenshot = nullptr, SwapChain::Hdr10Pixel* hdr10Validation = nullptr);
	void discardFrame();
	void drain();
	// Synchronously sample this frame's actual recorded color. Open
	// world/deferred phases are deliberately unsupported.
	SwapChain::Screenshot readbackRgba8(ID3D12Resource* source, UINT subresource, D3D12_RESOURCE_STATES sourceState,
		const D3D12_BOX& region);
	SwapChain::Screenshot readbackComposition(float gamma, const D3D12_BOX& region);
	bool hdr10Active() const noexcept
	{
		return _swapChain && _swapChain->outputEncoding() == SwapChain::OutputEncoding::Hdr10;
	}
	void drawSolid(const SolidDraw::Vertex* vertices, UINT count, SolidDraw::Clip clip);
	void drawBitmap(const TextureUpload& texture, UINT layer, const BitmapDraw::Vertex* vertices, UINT count, SolidDraw::Clip clip);
	// The private scale affects only world attachments. All drawable, output,
	// composition, HUD and screenshot extents keep their normal meaning.
	// Direct scene authors must use this physical extent for their viewport,
	// scissor and raster jitter. The stock private FSR owner may select the
	// separate full-drawable, no-motion pool once before scene recording.
	SceneExtent sceneExtent() const;
	std::optional<SceneExtent> drawableExtent() const noexcept;
	void selectNativeScene();
	SceneTargets& beginScene(bool clear, bool geometryMotion = false);
	SceneTargets::MotionResolveInputs finishedMotionInputs();
	void endScene();
	void beginCockpitDepth();
	void endCockpitDepth();
	bool cockpitDepthActive() const noexcept { return _sceneOpen && _scene->cockpitDepthActive(); }
	// Menu-only frames may open composition without a scene. If there is a
	// scene, finish geometry, open composition, then tone-map/copy before UI.
	void beginComposition();
	std::optional<SwapChain::Recording> activeComposition() const;
	D3D12_CPU_DESCRIPTOR_HANDLE useCompositionDepth();
	D3D12_CPU_DESCRIPTOR_HANDLE activeCompositionDepth() const noexcept;
	void endComposition(float gamma);
	const SwapChain::Recording* activeFrame() const noexcept { return _active ? &*_active : nullptr; }
	std::optional<SceneTargets::WritableViews> activeSceneGeometry() const;
	std::optional<SceneTargets::SampledColor> sampledLensSnapshot() const;
	std::optional<SceneTargets::SampledColor> sampledEffectSnapshot() const;
	std::optional<SceneTargets::SampledColor> modelEffectSnapshot();
	void captureEffectSnapshot(bool wantLens = false, bool lensRefresh = false);
	SceneTargets::SampledColor beginParticleDepth(bool allowPosition);
	SceneTargets::ParticleMaskHandles beginTemporalParticles();
	void endParticleDepth();
	void beginDeferredGeometry(bool clearNonColor);
	void beginMsaaDeferredGeometry(const StockMsaaResolve& resolve);
	void resolveMsaaDeferredGeometry(const StockMsaaResolve& resolve, float horizontalFov);
	SceneTargets::DeferredGeometryViews deferredGeometryViews();
	void beginDecals();
	SceneTargets::DecalViews decalViews() const;
	void endDecals();
	SceneTargets::DeferredLightingViews beginDeferredLighting();
	void finishDeferredLighting(const FullscreenPass* fog = nullptr, const void* fogData = nullptr,
		const SceneTargets::VolumetricDraw& volumetric = {});
	std::unique_ptr<SavedFrame> captureSavedComposition();
	bool restoreSavedComposition(const SavedFrame& saved, const FullscreenPass& copy);
	// Tone-map/copy into the active composition before HUD drawing. The
	// caller must keep the supplied pass alive through frame retirement.
	void compositeScene(const FullscreenPass& pass, const void* constants);
	void applyLightshafts(const EngineLightshafts& pass, const generic_data::lightshaft_data& constants, int sampleCount);
	// Preserve stock GLSL luminance precision for the edge search.
	static constexpr DXGI_FORMAT FxaaLumaFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
	void applyFxaa(const FullscreenPass& luma, const FullscreenPass& edges);
	// Private injected adapter only; no renderer menu/startup selection.
	// Caller retains the adapter until completion, and discards the frame if this throws.
	void applySmaa(StockSmaa& smaa);
	void applyTablePostEffects(const FullscreenPass& effect, const FullscreenPass& copy, const void* constants);
	void applyBloom(const FullscreenPass& bright, const FullscreenPass& blurX, const FullscreenPass& blurY,
		const FullscreenPass& composite, const FullscreenPass& copy, float intensity);
	const Device& device() const noexcept { return _device; }
	FrameUpload& transientUpload() noexcept { return _uploads; }
	FrameDescriptors& transientDescriptors() noexcept { return _descriptors; }

private:
	SwapChain::Screenshot flushStableReadback(ID3D12Resource* source, UINT subresource,
		D3D12_RESOURCE_STATES sourceState, const D3D12_BOX& region, bool compositionCommitted);
	void encodeDisplay(const FullscreenPass::Source& source, const FullscreenPass::Target& target, float gamma, bool hdr10);
	SwapChain::Screenshot readbackSdrComposition(const FullscreenPass::Source& source, float gamma,
		const D3D12_BOX& region);
	void restoreCompositionAfterReadback();
	void selectScenePool(bool native) noexcept;
	SDL_Window* _window;
	HWND _hwnd;
	const std::optional<Hdr10Output> _hdr10;
	const SceneRenderScale _sceneScale;
	const std::optional<SceneExtent> _fixedSceneExtent;
	const bool _nativeSceneFallback;
	Device _device;
	HMONITOR _outputMonitor = nullptr;
	HdrOutputRetry _hdrOutputRetry;
	// Swap chain drains before upload pages are destroyed (reverse member order).
	FrameUpload _uploads;
	FrameDescriptors _descriptors;
	std::array<std::unique_ptr<SolidDraw>, 2> _solid;
	std::array<std::unique_ptr<BitmapDraw>, 2> _bitmap;
	// Keep the inactive pool alive until the same swap-chain drain as
	// the active pool. An accepted command list may still borrow either.
	std::unique_ptr<SceneTargets> _scene, _alternateScene;
	std::unique_ptr<CompositionTarget> _composition;
	std::unique_ptr<TextureUpload> _fxaaLuma;
	std::unique_ptr<TextureUpload> _tableEffectsScratch;
	std::array<std::unique_ptr<TextureUpload>, 2> _bloom;
	std::unique_ptr<FullscreenPass> _gammaPass, _hdr10GammaPass;
	std::unique_ptr<TextureUpload> _compositionReadback;
	std::unique_ptr<SwapChain> _swapChain;
	std::optional<SwapChain::Recording> _active;
	std::optional<FullscreenPass::Source> _hdr10Pending;
	float _hdr10PendingGamma = 1.0f;
	bool _compositionOpen = false;
	bool _compositionEncoded = false;
	bool _compositionInitialized = false;
	bool _sceneOpen = false;
	bool _sceneTouched = false;
	bool _sceneInitialized = false, _alternateSceneInitialized = false;
	bool _nativeSceneSelected = false;
	bool _sceneSelectionLocked = false;
	bool _incompatibleFixedAspectLogged = false;
};

} // namespace graphics::directx12
