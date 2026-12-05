#include "engine_startup.h"

#include "bmpman/bmpman.h"
#include "graphics/grinternal.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace graphics::directx12 {
namespace {

// The same clip-relative fields consumed by the shared UI. The
// bridge uses these fields to emit a top-left native scissor at draw time.
constexpr int screen::* ClipCoordinates[] = {
	&screen::offset_x, &screen::offset_y, &screen::clip_left, &screen::clip_top,
	&screen::clip_right, &screen::clip_bottom, &screen::clip_width, &screen::clip_height,
	&screen::offset_x_unscaled, &screen::offset_y_unscaled, &screen::clip_left_unscaled,
	&screen::clip_top_unscaled, &screen::clip_right_unscaled, &screen::clip_bottom_unscaled,
	&screen::clip_width_unscaled, &screen::clip_height_unscaled,
};
constexpr float screen::* ClipMeasures[] = {
	&screen::clip_aspect, &screen::clip_center_x, &screen::clip_center_y,
};

template <typename T, std::size_t N>
auto clipValues(T screen::* const (&members)[N])
{
	std::array<T, N> values{};
	for (std::size_t i = 0; i < N; ++i) {
		values[i] = gr_screen.*members[i];
	}
	return values;
}

template <typename T, std::size_t N>
void restoreClipValues(const std::array<T, N>& values, T screen::* const (&members)[N]) noexcept
{
	for (std::size_t i = 0; i < N; ++i) {
		gr_screen.*members[i] = values[i];
	}
}

void storeClip(int x, int y, int width, int height, int unscaledX, int unscaledY,
	int unscaledRight, int unscaledBottom, int unscaledWidth, int unscaledHeight)
{
	auto& state = gr_screen;
	state.offset_x = x;
	state.offset_y = y;
	state.clip_left = state.clip_top = 0;
	state.clip_width = width;
	state.clip_height = height;
	state.clip_right = width - 1;
	state.clip_bottom = height - 1;
	state.offset_x_unscaled = unscaledX;
	state.offset_y_unscaled = unscaledY;
	state.clip_left_unscaled = state.clip_top_unscaled = 0;
	state.clip_width_unscaled = unscaledWidth;
	state.clip_height_unscaled = unscaledHeight;
	state.clip_right_unscaled = unscaledRight;
	state.clip_bottom_unscaled = unscaledBottom;
	state.clip_aspect = height > 0 ? static_cast<float>(width) / height : 0.0f;
	state.clip_center_x = state.clip_right * 0.5f;
	state.clip_center_y = state.clip_bottom * 0.5f;
}

void setClip(int x, int y, int width, int height, int resizeMode)
{
	if (resizeMode < GR_RESIZE_NONE || resizeMode > GR_RESIZE_REPLACE) {
		throw std::invalid_argument("Invalid D3D12 development clip resize mode");
	}
	const auto& state = gr_screen;
	const bool offscreen = state.rendering_to_texture != -1;
	const bool resize = (state.custom_size || offscreen) && resizeMode != GR_RESIZE_NONE &&
		resizeMode != GR_RESIZE_REPLACE;
	x = std::max(0, x);
	y = std::max(0, y);
	width = std::max(0, width);
	height = std::max(0, height);
	if (resizeMode != GR_RESIZE_REPLACE) {
		int limitX = resize ? state.max_w_unscaled : state.max_w;
		int limitY = resize ? state.max_h_unscaled : state.max_h;
		// The stock bitmap manager stores the raw target dimensions in
		// max_*_unscaled on target entry. Convert those bounds only here.
		if (resize && offscreen) {
			gr_unsize_screen_pos(&limitX, &limitY);
		}
		x = std::min(x, std::max(0, limitX - 1));
		y = std::min(y, std::max(0, limitY - 1));
		width = std::min(width, std::max(0, limitX - x));
		height = std::min(height, std::max(0, limitY - y));
	}
	int ux = x, uy = y, uw = width, uh = height, ur = width - 1, ub = height - 1;
	if (resize) {
		gr_resize_screen_pos(&x, &y, &width, &height, resizeMode);
	} else if (state.custom_size || offscreen) {
		// Keep the stock full-screen unscale convention for bounds consumed
		// by bitmap/text code even when the input was already sized.
		gr_unsize_screen_pos(&ux, &uy);
		gr_unsize_screen_pos(&ur, &ub);
		gr_unsize_screen_pos(&uw, &uh);
	}
	storeClip(x, y, width, height, ux, uy, ur, ub, uw, uh);
}

void resetClip()
{
	int width = gr_screen.max_w;
	int height = gr_screen.max_h;
	int right = width - 1;
	int bottom = height - 1;
	if (gr_screen.custom_size) {
		gr_unsize_screen_pos(&right, &bottom);
		gr_unsize_screen_pos(&width, &height);
	}
	storeClip(0, 0, gr_screen.max_w, gr_screen.max_h, 0, 0, right, bottom, width, height);
}

bool getProperty(gr_property property, void* destination)
{
	if (!destination) {
		return false;
	}
	switch (property) {
	case gr_property::UNIFORM_BUFFER_OFFSET_ALIGNMENT:
		*static_cast<int*>(destination) = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
		return true;
	case gr_property::UNIFORM_BUFFER_MAX_SIZE:
		*static_cast<int*>(destination) = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
		return true;
	case gr_property::MAX_ANISOTROPY:
		// The audited stock samplers use point/linear filtering, not
		// anisotropic filtering. Report the enabled backend path, not the
		// highest theoretical device limit.
		*static_cast<float*>(destination) = 1.0f;
		return true;
	}
	return false;
}

bool hasCapability(gr_capability)
{
	// The prototype must not opt gameplay into partially implemented
	// paths. In particular the bitmap path handles some BC images, not all
	// collections, so let stock DDS conversion handle advertised formats.
	return false;
}

} // namespace

std::unique_ptr<EngineStartup> EngineStartup::bootstrapGameWindow(os::GraphicsOperations& platform,
	const os::ViewPortProperties& props, EngineFrameBridge::Options options,
	int renderWidth, int renderHeight, int depth, float centerAspectRatio)
{
	auto restore = initializeDevelopmentScreen(renderWidth, renderHeight, depth, centerAspectRatio);
	try {
		auto startup = std::make_unique<EngineStartup>(platform, props, std::move(options));
		startup->_restoreScreen = std::move(restore);
		return startup;
	} catch (...) {
		restore();
		throw;
	}
}

std::unique_ptr<EngineStartup> EngineStartup::bootstrapGameWindow(std::unique_ptr<os::GraphicsOperations> platform,
	const os::ViewPortProperties& props, EngineFrameBridge::Options options,
	int renderWidth, int renderHeight, int depth, float centerAspectRatio)
{
	if (!platform) {
		throw std::invalid_argument("D3D12 development startup requires a platform");
	}
	auto startup = bootstrapGameWindow(*platform, props, std::move(options), renderWidth, renderHeight,
		depth, centerAspectRatio);
	startup->_ownedPlatform = std::move(platform);
	return startup;
}

EngineStartup::EngineStartup(os::GraphicsOperations& platform, const os::ViewPortProperties& props,
	EngineFrameBridge::Options options)
{
	if (Gr_inited || gr_screen.mode != GraphicsAPI::Default || bmpman_count_bitmaps() >= 0 || os::getMainViewport()) {
		throw std::logic_error("Cannot start the D3D12 development renderer over an active graphics backend");
	}
	if (gr_screen.max_w <= 0 || gr_screen.max_h <= 0 || gr_screen.rendering_to_texture != -1 ||
		(gr_screen.custom_size && (gr_screen.max_w_unscaled <= 0 || gr_screen.max_h_unscaled <= 0))) {
		throw std::invalid_argument("D3D12 development startup requires bootstrapped onscreen size and scale");
	}
	if (!props.width || !props.height || !props.display || props.enable_opengl || props.enable_vulkan) {
		throw std::invalid_argument("D3D12 development startup requires a sized native viewport and a display");
	}
	_viewport = platform.createDirect3D12DevelopmentViewport(props);
	if (!_viewport || !_viewport->toSDLWindow()) {
		throw std::runtime_error("Could not create a Windows D3D12 development viewport");
	}
	_bridge = std::make_unique<EngineFrameBridge>(_viewport->toSDLWindow(), gr_screen, std::move(options));
	_restoreDispatch = [set = gr_screen.gf_set_clip, reset = gr_screen.gf_reset_clip,
			property = gr_screen.gf_get_property, capable = gr_screen.gf_is_capable,
			coordinates = clipValues(ClipCoordinates), measures = clipValues(ClipMeasures)]() mutable noexcept {
		gr_screen.gf_set_clip = std::move(set);
		gr_screen.gf_reset_clip = std::move(reset);
		gr_screen.gf_get_property = std::move(property);
		gr_screen.gf_is_capable = std::move(capable);
		restoreClipValues(coordinates, ClipCoordinates);
		restoreClipValues(measures, ClipMeasures);
	};
	if (!os::registerBorrowedMainViewport(*_viewport)) {
		throw std::logic_error("Could not register the D3D12 development main viewport");
	}
	bool initializingBitmaps = false;
	try {
		gr_screen.gf_set_clip = setClip;
		gr_screen.gf_reset_clip = resetClip;
		gr_screen.gf_get_property = getProperty;
		gr_screen.gf_is_capable = hasCapability;
		gr_screen.gf_reset_clip();
		initializingBitmaps = true;
		bm_init();
	} catch (...) {
		if (initializingBitmaps) {
			bm_close();
		}
		_restoreDispatch();
		os::unregisterBorrowedMainViewport(*_viewport);
		throw;
	}
}

EngineStartup::~EngineStartup()
{
	// Discard restores stock render-target state. It can still need the
	// active bitmap and clip dispatch, so do this before either is closed.
	try {
		_bridge->discardFrame();
	} catch (...) {
		// The bridge still drains the graphics queue during destruction.
	}
	// bm_close still needs the renderer's live free-data callbacks.
	bm_close();
	_restoreDispatch();
	_bridge.reset();
	os::unregisterBorrowedMainViewport(*_viewport);
	_viewport.reset();
	if (_restoreScreen) {
		_restoreScreen();
	}
}

} // namespace graphics::directx12
