#include "bmpman/bmpman.h"
#include "graphics/directx12/engine_primitives.h"
#include "graphics/directx12/shader_pack.h"
#include "graphics/material.h"
#include "graphics/matrix.h"
#include "graphics/directx12/viewport.h"

#include <SDL3/SDL.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>

namespace dx = graphics::directx12;
namespace {

struct Video {
	Video()
	{
		if (!SDL_Init(SDL_INIT_VIDEO)) {
			throw std::runtime_error(std::string("SDL video init: ") + SDL_GetError());
		}
	}
	~Video() { SDL_Quit(); }
};

struct ToneMapping {
	float exposure;
	std::int32_t mode;
	float options[11]{};
};
static_assert(sizeof(ToneMapping) == 52);

void require(bool result, const char* context)
{
	if (!result) {
		throw std::runtime_error(context);
	}
}

using Pixel = std::array<std::uint8_t, 4>;

void present(dx::ViewportRenderer& viewport, const Pixel& expected)
{
	Pixel actual{};
	require(viewport.present(true, &actual), "SDL viewport did not present");
	for (std::size_t i = 0; i < expected.size(); ++i) {
		if (std::abs(int(actual[i]) - int(expected[i])) > 2) {
			throw std::runtime_error("Unexpected SDL viewport output: " + std::to_string(actual[0]) + "," +
				std::to_string(actual[1]) + "," + std::to_string(actual[2]) + "," + std::to_string(actual[3]));
		}
	}
}

void drawOverlay(dx::ViewportRenderer& viewport, const Pixel& color)
{
	const auto composition = viewport.activeComposition();
	require(composition.has_value(), "The SDL viewport did not expose its active composition target");
	const dx::SolidDraw::Vertex vertices[] = {{0, 0, color}, {32, 0, color}, {0, 32, color}};
	viewport.drawSolid(vertices, 3, {0, 0, 32, 32});
}

std::optional<dx::EnginePrimitives::DrawFrame> activeMenuPrimitiveTarget(dx::ViewportRenderer& viewport)
{
	const auto target = viewport.activeComposition();
	if (!target) {
		return std::nullopt;
	}
	const auto* frame = viewport.activeFrame();
	// Use the composition descriptor, not the swap-chain RTV. The underlying
	// recording reference lives in ViewportRenderer through the callback.
	return dx::EnginePrimitives::DrawFrame{
		*frame, viewport.transientUpload(), viewport.transientDescriptors(),
		{target->rtv, {}, dx::CompositionTarget::Format, DXGI_FORMAT_UNKNOWN,
			{0, 0, static_cast<float>(target->width), static_cast<float>(target->height), 0, 1},
			{0, 0, static_cast<LONG>(target->width), static_cast<LONG>(target->height)},
			false, true},
		0.0f,
	};
}

void drawStockOverlay(screen& dispatch, const Pixel& color, bool blend)
{
	// Exercise the same POSITION2/COLOR4 layout used by game primitives.
	struct Vertex {
		float x, y;
		Pixel color;
	};
	const Vertex triangle[] = {{-1, 1, color}, {0, 1, color}, {-1, 0, color}};
	vertex_layout layout;
	layout.add_vertex_component(vertex_format_data::POSITION2, sizeof(Vertex), offsetof(Vertex, x));
	layout.add_vertex_component(vertex_format_data::COLOR4, sizeof(Vertex), offsetof(Vertex, color));
	material state;
	state.set_cull_mode(false);
	state.set_depth_mode(ZBUFFER_TYPE_NONE);
	state.set_blend_mode(blend ? ALPHA_BLEND_ALPHA_BLEND_ALPHA : ALPHA_BLEND_NONE);
	const auto buffer = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
	try {
		dispatch.gf_update_buffer_data(buffer, sizeof(triangle), triangle);
		dispatch.gf_render_primitives(&state, PRIM_TYPE_TRIS, &layout, 0, 3, buffer, 0);
	} catch (...) {
		dispatch.gf_delete_buffer(buffer);
		throw;
	}
	dispatch.gf_delete_buffer(buffer);
}

// Use public bitmap manager entry points, not pre-staged native textures.
// The first draw must pass through bm_lock, gr_screen.gf_bm_data and
// EngineBitmaps before the stock shader samples it.
struct BitmapSession {
	BitmapSession() { bm_init(); }
	~BitmapSession() { bm_close(); }

	BitmapSession(const BitmapSession&) = delete;
	BitmapSession& operator=(const BitmapSession&) = delete;
};

void drawStockBitmap(screen& dispatch, int handle, bool alphaMask)
{
	struct Vertex {
		float x, y, u, v;
	};
	const Vertex quad[] = {{-1, 1, 0, 0}, {-1, 0, 0, 1}, {0, 1, 1, 0}, {0, 0, 1, 1}};
	vertex_layout layout;
	layout.add_vertex_component(vertex_format_data::POSITION2, sizeof(Vertex), offsetof(Vertex, x));
	layout.add_vertex_component(vertex_format_data::TEX_COORD2, sizeof(Vertex), offsetof(Vertex, u));
	material state;
	state.set_cull_mode(false);
	state.set_depth_mode(ZBUFFER_TYPE_NONE);
	state.set_texture_map(TM_BASE_TYPE, handle);
	if (alphaMask) {
		state.set_texture_type(material::TEX_TYPE_AABITMAP);
		state.set_color(0, 255, 0, 255);
		state.set_blend_mode(ALPHA_BLEND_ALPHA_BLEND_ALPHA);
	} else {
		state.set_blend_mode(ALPHA_BLEND_NONE);
	}
	const auto buffer = dispatch.gf_create_buffer(BufferType::Vertex, BufferUsageHint::Streaming, false);
	try {
		dispatch.gf_update_buffer_data(buffer, sizeof(quad), quad);
		dispatch.gf_render_primitives(&state, PRIM_TYPE_TRISTRIP, &layout, 0, 4, buffer, 0);
	} catch (...) {
		dispatch.gf_delete_buffer(buffer);
		throw;
	}
	dispatch.gf_delete_buffer(buffer);
}

void drawScene(dx::ViewportRenderer& viewport, const dx::FullscreenPass& tone, screen& dispatch)
{
	viewport.beginScene(true);
	const auto geometry = viewport.activeSceneGeometry();
	require(geometry.has_value(), "SDL viewport did not open stock scene targets");
	constexpr std::array<float, 4> red{0.25f, 0, 0, 1};
	viewport.activeFrame()->commands->ClearRenderTargetView(geometry->color, red.data(), 0, nullptr);
	viewport.endScene();
	viewport.beginComposition();
	const ToneMapping settings{2.0f, 0};
	viewport.compositeScene(tone, &settings);
	drawStockOverlay(dispatch, {0, 255, 0, 128}, true);
	viewport.endComposition(2.0f);
}

void run()
{
	Video video;
	const std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(
		SDL_CreateWindow("FreeSpace D3D12 SDL viewport fixture", 360, 240, SDL_WINDOW_RESIZABLE), SDL_DestroyWindow);
	if (!window) {
		throw std::runtime_error(std::string("SDL window creation: ") + SDL_GetError());
	}
	SDL_PumpEvents();
	const auto shader = dx::embeddedStockShader(dx::StockShader::ToneMap);
	const auto primitiveShader = dx::embeddedStockShader(dx::StockShader::DefaultMaterial);
	require(shader && primitiveShader, "Engine library did not embed the stock tone map and material shaders");
	// Keep the pass alive until viewport destruction even when submission throws.
	std::unique_ptr<dx::FullscreenPass> tone;
	std::unique_ptr<dx::EnginePrimitives> primitives;
	dx::ViewportRenderer viewport(window.get(), true);
	tone = std::make_unique<dx::FullscreenPass>(viewport.device().gpu.Get(), dx::CompositionTarget::Format,
		sizeof(ToneMapping), shader.vertex, shader.pixel);
	primitives = std::make_unique<dx::EnginePrimitives>(viewport.device().gpu.Get(),
		primitiveShader.vertex, primitiveShader.pixel, [&viewport] { return activeMenuPrimitiveTarget(viewport); });
	// bmpman dispatches through the actual global engine callback table.
	auto& dispatch = gr_screen;
	primitives->install(dispatch);
	std::array<Pixel, 4> colorPixels{{{20, 40, 160, 255}, {20, 40, 160, 255},
		{20, 40, 160, 255}, {20, 40, 160, 255}}};
	std::array<std::uint8_t, 4> maskPixels{128, 128, 128, 128};
	BitmapSession bitmaps;
	const auto color = bm_create(32, 2, 2, colorPixels.data(), BMP_TEX_XPARENT);
	const auto mask = bm_create(8, 2, 2, maskPixels.data(), BMP_AABITMAP);
	require(color >= 0 && mask >= 0, "Bitmap manager could not create fixture textures");
	vm_matrix4_set_identity(&gr_model_view_matrix);
	vm_matrix4_set_identity(&gr_projection_matrix);

	dx::SwapChain::Recording frame{};
	require(viewport.beginFrame(frame), "Could not acquire initial SDL frame");
	const auto initialWidth = frame.width;
	const auto initialHeight = frame.height;
	viewport.beginComposition();
	drawStockOverlay(dispatch, {255, 0, 0, 255}, false);
	viewport.endComposition(1.0f);
	present(viewport, {255, 0, 0, 255});

	// Discard the first bitmap upload, then draw the same handle again. Its
	// resource only becomes resident once the replacement commands submit.
	require(viewport.beginFrame(frame), "Could not acquire bitmap discard frame");
	viewport.beginComposition();
	drawStockBitmap(dispatch, color, false);
	viewport.discardFrame();

	require(viewport.beginFrame(frame), "Could not acquire stock bitmap frame");
	viewport.beginComposition();
	drawStockBitmap(dispatch, color, false);
	viewport.endComposition(1.0f);
	present(viewport, {160, 40, 20, 255}); // CPU bytes were BGRA.

	require(viewport.beginFrame(frame), "Could not acquire alpha mask frame");
	viewport.beginComposition();
	drawStockOverlay(dispatch, {255, 0, 0, 255}, false);
	drawStockBitmap(dispatch, mask, true);
	viewport.endComposition(1.0f);
	present(viewport, {127, 128, 0, 255}); // R8 coverage of a green glyph over red.

	// Drop a recording between passes, then verify both render targets remain reusable.
	require(viewport.beginFrame(frame), "Could not acquire discard frame");
	viewport.beginScene(true);
	viewport.endScene();
	viewport.beginComposition();
	drawOverlay(viewport, {255, 0, 255, 255});
	viewport.discardFrame();

	require(viewport.beginFrame(frame), "Could not acquire scene frame after discard");
	drawScene(viewport, *tone, dispatch);
	present(viewport, {154, 181, 0, 255});

	require(SDL_SetWindowSize(window.get(), 480, 300) && SDL_SyncWindow(window.get()),
		"SDL failed to resize the viewport");
	SDL_PumpEvents();
	require(viewport.beginFrame(frame), "Could not acquire resized SDL frame");
	require(frame.width != initialWidth && frame.height != initialHeight,
		"DXGI did not replace its buffers at the new drawable size");
	int width = 0, height = 0;
	require(SDL_GetWindowSizeInPixels(window.get(), &width, &height) &&
		frame.width == static_cast<UINT>(width) && frame.height == static_cast<UINT>(height),
		"DXGI buffers do not match the SDL drawable");
	drawScene(viewport, *tone, dispatch);
	present(viewport, {154, 181, 0, 255});
}

} // namespace

int main()
{
	try {
		run();
		std::puts("PASS: SDL HWND, native WARP viewport, stock primitive and bitmap dispatch, R8 mask, SDR gamma, discard, resize");
		return 0;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "D3D12 SDL viewport fixture: %s\n", error.what());
		return 1;
	}
}
