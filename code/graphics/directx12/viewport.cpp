#include "viewport.h"

#include <SDL3/SDL_video.h>
#include <string>

namespace graphics::directx12 {
namespace {

HWND nativeWindow(SDL_Window* window)
{
	if (!window || (SDL_GetWindowFlags(window) & (SDL_WINDOW_OPENGL | SDL_WINDOW_VULKAN))) {
		throw std::invalid_argument("D3D12 requires a non-GL, non-Vulkan SDL window");
	}
	const auto properties = SDL_GetWindowProperties(window);
	auto hwnd = static_cast<HWND>(SDL_GetPointerProperty(properties, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
	if (!hwnd || !IsWindow(hwnd)) {
		throw std::runtime_error("Could not resolve the FreeSpace viewport's native HWND");
	}
	return hwnd;
}

} // namespace

ViewportRenderer::ViewportRenderer(SDL_Window* window, bool warp, bool debug)
	: _window(window), _hwnd(nativeWindow(window)), _device(Device::create(warp, debug)), _uploads(_device.gpu.Get()),
	  _descriptors(_device.gpu.Get())
{
}

bool ViewportRenderer::beginFrame(SwapChain::Recording& recording)
{
	recording = {};
	if (_active) {
		throw std::logic_error("Cannot acquire another D3D12 frame while recording");
	}
	const auto flags = SDL_GetWindowFlags(_window);
	int width = 0, height = 0;
	if (!SDL_GetWindowSizeInPixels(_window, &width, &height)) {
		throw std::runtime_error(std::string("D3D12 drawable query failed: ") + SDL_GetError());
	}
	if ((flags & SDL_WINDOW_MINIMIZED) || width <= 0 || height <= 0) {
		if (_swapChain) {
			_swapChain->resize(0, 0);
		}
		return false;
	}
	if (!_swapChain) {
		_swapChain = std::make_unique<SwapChain>(_device, _hwnd, static_cast<UINT>(width), static_cast<UINT>(height));
	} else {
		_swapChain->resize(static_cast<UINT>(width), static_cast<UINT>(height));
	}
	if (!_swapChain->beginFrame(recording)) {
		return false;
	}
	_uploads.begin(recording.slot);
	_descriptors.begin(recording.slot);
	_active = recording;
	return true;
}

bool ViewportRenderer::present(bool vsync)
{
	if (!_active) {
		throw std::logic_error("Cannot present before acquiring the D3D12 drawable");
	}
	// Do not pass ALLOW_TEARING until both monitor and swap-chain feature support
	// are negotiated. Interval zero alone is legal on a flip-model swap chain.
	_active.reset();
	_uploads.seal();
	_descriptors.seal();
	return _swapChain->submitFrame(vsync ? 1 : 0);
}

void ViewportRenderer::discardFrame()
{
	_active.reset();
	_uploads.seal();
	_descriptors.seal();
	if (_swapChain) {
		_swapChain->discardFrame();
	}
}

void ViewportRenderer::drawSolid(const SolidDraw::Vertex* vertices, UINT count, SolidDraw::Clip clip)
{
	if (!_active) {
		throw std::logic_error("Cannot draw outside an acquired D3D12 frame");
	}
	if (!_solid) {
		_solid = std::make_unique<SolidDraw>(_device.gpu.Get());
	}
	_solid->triangles(*_active, _uploads, vertices, count, clip);
}

void ViewportRenderer::drawBitmap(const TextureUpload& texture, UINT layer, const BitmapDraw::Vertex* vertices, UINT count,
	SolidDraw::Clip clip)
{
	if (!_active) {
		throw std::logic_error("Cannot draw a bitmap outside an acquired D3D12 frame");
	}
	if (!_bitmap) {
		_bitmap = std::make_unique<BitmapDraw>(_device.gpu.Get());
	}
	_bitmap->triangles(*_active, _uploads, _descriptors, texture, layer, vertices, count, clip);
}

} // namespace graphics::directx12
