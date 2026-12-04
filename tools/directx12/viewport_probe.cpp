#include "graphics/directx12/shader_pack.h"
#include "graphics/directx12/viewport.h"

#include <SDL3/SDL.h>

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

void drawScene(dx::ViewportRenderer& viewport, const dx::FullscreenPass& tone)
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
	drawOverlay(viewport, {0, 255, 0, 128});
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
	require(static_cast<bool>(shader), "Engine library did not embed the stock tone map");
	// Keep the pass alive until viewport destruction even when submission throws.
	std::unique_ptr<dx::FullscreenPass> tone;
	dx::ViewportRenderer viewport(window.get(), true);
	tone = std::make_unique<dx::FullscreenPass>(viewport.device().gpu.Get(), dx::CompositionTarget::Format,
		sizeof(ToneMapping), shader.vertex, shader.pixel);

	dx::SwapChain::Recording frame{};
	require(viewport.beginFrame(frame), "Could not acquire initial SDL frame");
	const auto initialWidth = frame.width;
	const auto initialHeight = frame.height;
	viewport.beginComposition();
	drawOverlay(viewport, {255, 0, 0, 255});
	viewport.endComposition(1.0f);
	present(viewport, {255, 0, 0, 255});

	// Drop a recording between passes, then verify both render targets remain reusable.
	require(viewport.beginFrame(frame), "Could not acquire discard frame");
	viewport.beginScene(true);
	viewport.endScene();
	viewport.beginComposition();
	drawOverlay(viewport, {255, 0, 255, 255});
	viewport.discardFrame();

	require(viewport.beginFrame(frame), "Could not acquire scene frame after discard");
	drawScene(viewport, *tone);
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
	drawScene(viewport, *tone);
	present(viewport, {154, 181, 0, 255});
}

} // namespace

int main()
{
	try {
		run();
		std::puts("PASS: SDL HWND, native WARP viewport, stock scene and SDR gamma, discard, resize");
		return 0;
	} catch (const std::exception& error) {
		std::fprintf(stderr, "D3D12 SDL viewport fixture: %s\n", error.what());
		return 1;
	}
}
