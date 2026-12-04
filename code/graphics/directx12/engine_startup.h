#pragma once

#include "engine_frame_bridge.h"
#include "osapi/osapi.h"

namespace graphics::directx12 {

// Private ownership boundary for the Windows development renderer. This
// is not registered with gr_init's renderer selector. Bootstrap gr_screen
// with the shared onscreen size/scale state before calling this, and leave
// the public mode unset (Default). The platform must outlive the owner.
//
// The owner keeps its window out of the osapi viewport registry for now:
// that registry cannot independently unregister an owned main viewport.
// Use viewport() for consumers with an explicit window lifetime. Shut down
// shared GPU/font/bitmap consumers before releasing the owner.
class EngineStartup {
public:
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
};

} // namespace graphics::directx12
