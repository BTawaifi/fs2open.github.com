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
	void drawSolid(const SolidDraw::Vertex* vertices, UINT count, SolidDraw::Clip clip);
	void drawBitmap(const TextureUpload& texture, UINT layer, const BitmapDraw::Vertex* vertices, UINT count, SolidDraw::Clip clip);
	SceneTargets& beginScene(bool clear);
	void endScene();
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
	void captureEffectSnapshot(bool wantLens = false, bool lensRefresh = false);
	SceneTargets::SampledColor beginParticleDepth();
	void endParticleDepth();
	void beginDeferredGeometry(bool clearNonColor);
	SceneTargets::DeferredGeometryViews deferredGeometryViews();
	SceneTargets::DeferredLightingViews beginDeferredLighting();
	void finishDeferredLighting();
	std::unique_ptr<SavedFrame> captureSavedComposition();
	bool restoreSavedComposition(const SavedFrame& saved, const FullscreenPass& copy);
	// Tone-map/copy into the active composition before HUD drawing. The
	// caller must keep the supplied pass alive through frame retirement.
	void compositeScene(const FullscreenPass& pass, const void* constants);
	const Device& device() const noexcept { return _device; }
	FrameUpload& transientUpload() noexcept { return _uploads; }
	FrameDescriptors& transientDescriptors() noexcept { return _descriptors; }

private:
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
	std::unique_ptr<FullscreenPass> _gammaPass;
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
