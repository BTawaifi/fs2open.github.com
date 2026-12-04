#pragma once

#include "device.h"
#include "frame_upload.h"
#include "frame_descriptors.h"
#include "solid_draw.h"
#include "scene_targets.h"
#include "fullscreen_pass.h"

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
	bool present(bool vsync);
	void discardFrame();
	void drawSolid(const SolidDraw::Vertex* vertices, UINT count, SolidDraw::Clip clip);
	void drawBitmap(const TextureUpload& texture, UINT layer, const BitmapDraw::Vertex* vertices, UINT count, SolidDraw::Clip clip);
	SceneTargets& beginScene(bool clear);
	void endScene();
	const SwapChain::Recording* activeFrame() const noexcept { return _active ? &*_active : nullptr; }
	std::optional<SceneTargets::WritableViews> activeSceneGeometry() const;
	// Tonemap/copy into a distinct, caller-owned composition target. The
	// caller still owns HUD/menu composition and final gamma presentation.
	void compositeScene(const FullscreenPass& pass, const FullscreenPass::Target& target, const void* constants);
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
	std::unique_ptr<SolidDraw> _solid;
	std::unique_ptr<BitmapDraw> _bitmap;
	std::unique_ptr<SceneTargets> _scene;
	std::unique_ptr<SwapChain> _swapChain;
	std::optional<SwapChain::Recording> _active;
	bool _sceneOpen = false;
	bool _sceneTouched = false;
	bool _sceneInitialized = false;
};

} // namespace graphics::directx12
