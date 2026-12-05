#pragma once

#include "engine_frame_bridge.h"
#include "osapi/osapi.h"

namespace graphics::directx12 {

// Private ownership boundary for the Windows development renderer. This
// does not register a renderer option with gr_init and intentionally leaves
// Gr_inited unset: unfinished game hooks must not be invoked as if ready.
// The platform and SDL video subsystem must outlive the owner. Release shared
// bitmap/font consumers first; then the owner drains GPU work before its
// SDL window is destroyed. The OS only borrows the window as its main viewport.
class EngineStartup {
public:
	// Run the stock gr_init sizing/color path before native window and
	// renderer setup; restore all bootstrap state on failure and teardown.
	static std::unique_ptr<EngineStartup> bootstrapGameWindow(os::GraphicsOperations& platform,
		const os::ViewPortProperties& props, EngineFrameBridge::Options options,
		int renderWidth, int renderHeight, int depth = 32, float centerAspectRatio = -1.0f);

	// For callers that already set up the global screen size and scale.
	EngineStartup(os::GraphicsOperations& platform, const os::ViewPortProperties& props,
		EngineFrameBridge::Options options);
	~EngineStartup();

	EngineStartup(const EngineStartup&) = delete;
	EngineStartup& operator=(const EngineStartup&) = delete;

	os::Viewport& viewport() noexcept { return *_viewport; }
	EngineFrameBridge& frameBridge() noexcept { return *_bridge; }

private:
	std::unique_ptr<os::Viewport> _viewport;
	std::unique_ptr<EngineFrameBridge> _bridge;
	std::function<void()> _restoreClip;
	std::function<void()> _restoreScreen;
};

} // namespace graphics::directx12
