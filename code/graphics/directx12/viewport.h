#pragma once

#include "device.h"
#include "frame_upload.h"
#include "frame_descriptors.h"
#include "solid_draw.h"
#include "scene_targets.h"
#include "composition_target.h"

#include <memory>
#include <optional>

struct SDL_Window;

namespace graphics::directx12 {

// The game platform owns the SDL viewport. Destroy this renderer before SDL
// destroys that window. All rendering and window operations use the main thread.
class ViewportRenderer {
public:
	ViewportRenderer(SDL_Window* window, bool warp = false, bool debug = false);
	ViewportRenderer(const ViewportRenderer&) = delete;
	ViewportRenderer& operator=(const ViewportRenderer&) = delete;

	bool beginFrame(SwapChain::Recording& recording);
	SwapChain::Checkpoint synchronizationPoint();
	// Optional top-left pixel readback waits for the submitted frame.
	bool present(bool vsync, std::array<std::uint8_t, 4>* readback = nullptr, std::array<UINT, 2> pixelAt = {},
		SwapChain::Screenshot* screenshot = nullptr);
	void discardFrame();
	void drain();
	// Synchronously sample this frame's actual recorded color. Open
	// world/deferred phases are deliberately unsupported.
	SwapChain::Screenshot readbackRgba8(ID3D12Resource* source, UINT subresource, D3D12_RESOURCE_STATES sourceState,
		const D3D12_BOX& region);
	SwapChain::Screenshot readbackComposition(float gamma, const D3D12_BOX& region);
	void drawSolid(const SolidDraw::Vertex* vertices, UINT count, SolidDraw::Clip clip);
	void drawBitmap(const TextureUpload& texture, UINT layer, const BitmapDraw::Vertex* vertices, UINT count, SolidDraw::Clip clip);
	SceneTargets& beginScene(bool clear);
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
	void endParticleDepth();
	void beginDeferredGeometry(bool clearNonColor);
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
	// Preserve stock GLSL luminance precision for the edge search.
	static constexpr DXGI_FORMAT FxaaLumaFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
	void applyFxaa(const FullscreenPass& luma, const FullscreenPass& edges);
	void applyTablePostEffects(const FullscreenPass& effect, const FullscreenPass& copy, const void* constants);
	void applyBloom(const FullscreenPass& bright, const FullscreenPass& blurX, const FullscreenPass& blurY,
		const FullscreenPass& composite, const FullscreenPass& copy, float intensity);
	const Device& device() const noexcept { return _device; }
	FrameUpload& transientUpload() noexcept { return _uploads; }
	FrameDescriptors& transientDescriptors() noexcept { return _descriptors; }

private:
	SwapChain::Screenshot flushStableReadback(ID3D12Resource* source, UINT subresource,
		D3D12_RESOURCE_STATES sourceState, const D3D12_BOX& region, bool compositionCommitted);
	void encodeDisplay(const FullscreenPass::Source& source, const FullscreenPass::Target& target, float gamma);
	void restoreCompositionAfterReadback();
	SDL_Window* _window;
	HWND _hwnd;
	Device _device;
	// Swap chain drains before upload pages are destroyed (reverse member order).
	FrameUpload _uploads;
	FrameDescriptors _descriptors;
	std::array<std::unique_ptr<SolidDraw>, 2> _solid;
	std::array<std::unique_ptr<BitmapDraw>, 2> _bitmap;
	std::unique_ptr<SceneTargets> _scene;
	std::unique_ptr<CompositionTarget> _composition;
	std::unique_ptr<TextureUpload> _fxaaLuma;
	std::unique_ptr<TextureUpload> _tableEffectsScratch;
	std::array<std::unique_ptr<TextureUpload>, 2> _bloom;
	std::unique_ptr<FullscreenPass> _gammaPass;
	std::unique_ptr<TextureUpload> _compositionReadback;
	std::unique_ptr<SwapChain> _swapChain;
	std::optional<SwapChain::Recording> _active;
	bool _compositionOpen = false;
	bool _compositionEncoded = false;
	bool _compositionInitialized = false;
	bool _sceneOpen = false;
	bool _sceneTouched = false;
	bool _sceneInitialized = false;
};

} // namespace graphics::directx12
