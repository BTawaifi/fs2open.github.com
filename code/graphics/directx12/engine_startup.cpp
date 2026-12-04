#include "engine_startup.h"

#include "bmpman/bmpman.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace graphics::directx12 {
namespace {

// The same onscreen, clip-relative fields consumed by the shared UI. The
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

void requireOnscreenClip()
{
	if (gr_screen.rendering_to_texture != -1) {
		throw std::logic_error("D3D12 development startup does not support render-to-texture clipping");
	}
}

void setClip(int x, int y, int width, int height, int resizeMode)
{
	requireOnscreenClip();
	if (resizeMode < GR_RESIZE_NONE || resizeMode > GR_RESIZE_REPLACE) {
		throw std::invalid_argument("Invalid D3D12 development clip resize mode");
	}
	const auto& state = gr_screen;
	const bool resize = state.custom_size && resizeMode != GR_RESIZE_NONE && resizeMode != GR_RESIZE_REPLACE;
	x = std::max(0, x);
	y = std::max(0, y);
	width = std::max(0, width);
	height = std::max(0, height);
	if (resizeMode != GR_RESIZE_REPLACE) {
		const int limitX = resize ? state.max_w_unscaled : state.max_w;
		const int limitY = resize ? state.max_h_unscaled : state.max_h;
		x = std::min(x, limitX - 1);
		y = std::min(y, limitY - 1);
		width = std::min(width, limitX - x);
		height = std::min(height, limitY - y);
	}
	int ux = x, uy = y, uw = width, uh = height, ur = width - 1, ub = height - 1;
	if (resize) {
		gr_resize_screen_pos(&x, &y, &width, &height, resizeMode);
	} else if (state.custom_size) {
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
	requireOnscreenClip();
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

} // namespace

EngineStartup::EngineStartup(os::GraphicsOperations& platform, const os::ViewPortProperties& props,
	EngineFrameBridge::Options options)
{
	if (Gr_inited || gr_screen.mode != GraphicsAPI::Default || bmpman_count_bitmaps() >= 0) {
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
	_restoreClip = [set = gr_screen.gf_set_clip, reset = gr_screen.gf_reset_clip,
			coordinates = clipValues(ClipCoordinates), measures = clipValues(ClipMeasures)]() mutable noexcept {
		gr_screen.gf_set_clip = std::move(set);
		gr_screen.gf_reset_clip = std::move(reset);
		restoreClipValues(coordinates, ClipCoordinates);
		restoreClipValues(measures, ClipMeasures);
	};
	try {
		gr_screen.gf_set_clip = setClip;
		gr_screen.gf_reset_clip = resetClip;
		gr_screen.gf_reset_clip();
		bm_init();
	} catch (...) {
		bm_close();
		_restoreClip();
		throw;
	}
}

EngineStartup::~EngineStartup()
{
	// bm_close still needs the renderer's live free-data callbacks.
	bm_close();
	_restoreClip();
	// Then member destruction drains the bridge before releasing the window.
}

} // namespace graphics::directx12
