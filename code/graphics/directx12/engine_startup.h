#pragma once

#include "engine_frame_bridge.h"
#include "osapi/osapi.h"

namespace graphics::directx12 {

// Private ownership boundary for the Windows development renderer. This
// does not register a renderer option with gr_init and intentionally leaves
// Gr_inited unset: unfinished game hooks must not be invoked as if ready.
// With a borrowed platform the caller keeps SDL video alive through teardown.
// Release shared model/bitmap/font consumers first; then the owner retires
// the shared model heaps and drains GPU work before its SDL window is
// destroyed. The OS only borrows the main viewport.
class EngineStartup {
public:
	// Run the stock gr_init sizing/color path before native window and
	// renderer setup; restore all bootstrap state on failure and teardown.
	static std::unique_ptr<EngineStartup> bootstrapGameWindow(os::GraphicsOperations& platform,
		const os::ViewPortProperties& props, EngineFrameBridge::Options options,
		int renderWidth, int renderHeight, int depth = 32, float centerAspectRatio = -1.0f);

	// Same ownership model as the real gr_init entry point: the native
	// startup keeps the SDL platform alive until after GPU/window teardown.
	static std::unique_ptr<EngineStartup> bootstrapGameWindow(std::unique_ptr<os::GraphicsOperations> platform,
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
	void installSharedGeometryHooks();
	void releaseSharedGeometryHooks() noexcept;
	void installLegacyDrawState();
	void restoreLegacyDrawState() noexcept;
	void drawStockSphere(material* state);

	std::unique_ptr<os::GraphicsOperations> _ownedPlatform;
	std::unique_ptr<os::Viewport> _viewport;
	std::unique_ptr<EngineFrameBridge> _bridge;
	std::function<void()> _restoreDispatch;
	std::function<void()> _restoreScreen;
	std::function<void()> _restoreGeometry;
	std::function<void()> _restoreLegacyDrawing;
	struct LegacyDrawState {
		bool cull = false;
		int fill = GR_FILL_MODE_SOLID;
		int bias = 0;
		int addressing = TMAP_ADDRESS_WRAP;
	} _legacyDrawState;
	gr_buffer_handle _sphereBuffer;
	vertex_layout _sphereLayout;
	int _sphereVertexCount = 0;
	bool _ownsShadowParams = false;
};

} // namespace graphics::directx12
