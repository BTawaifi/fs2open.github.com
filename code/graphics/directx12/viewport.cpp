#include "viewport.h"
#include "shader_pack.h"

#include <SDL3/SDL_video.h>
#include <cmath>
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
		const auto changed = _swapChain->width() != static_cast<UINT>(width) ||
		                     _swapChain->height() != static_cast<UINT>(height);
		_swapChain->resize(static_cast<UINT>(width), static_cast<UINT>(height));
		if (changed) {
			// Resize has drained submissions that could reference the old scene.
			_scene.reset();
			_composition.reset();
			_compositionInitialized = false;
			_sceneInitialized = false;
		}
	}
	if (!_swapChain->beginFrame(recording)) {
		return false;
	}
	_uploads.begin(recording.slot);
	_descriptors.begin(recording.slot);
	_active = recording;
	_compositionEncoded = false;
	return true;
}

SwapChain::Checkpoint ViewportRenderer::synchronizationPoint()
{
	return _swapChain ? _swapChain->checkpoint() : SwapChain::Checkpoint{};
}

bool ViewportRenderer::present(bool vsync, std::array<std::uint8_t, 4>* readback, std::array<UINT, 2> pixelAt,
	SwapChain::Screenshot* screenshot)
{
	if (!_active) {
		throw std::logic_error("Cannot present before acquiring the D3D12 drawable");
	}
	// Do not pass ALLOW_TEARING until both monitor and swap-chain feature support
	// are negotiated. Interval zero alone is legal on a flip-model swap chain.
	if (_sceneOpen || _compositionOpen) {
		throw std::logic_error("Close active D3D12 passes before presentation");
	}
	_active.reset();
	_descriptors.seal();
	return _swapChain->submitFrame(vsync ? 1 : 0, readback, [](void* context) noexcept {
		auto& viewport = *static_cast<ViewportRenderer*>(context);
		viewport._uploads.finish(true);
		viewport._sceneInitialized |= viewport._sceneTouched;
		viewport._sceneTouched = false;
		viewport._compositionInitialized |= viewport._compositionEncoded;
	}, this, pixelAt, screenshot);
}

void ViewportRenderer::discardFrame()
{
	_active.reset();
	_sceneTouched = false;
	if (_swapChain) {
		_swapChain->discardFrame();
	}
	if (_compositionOpen) {
		_composition->abandon();
		_compositionOpen = false;
	}
	_uploads.finish(false);
	_descriptors.seal();
	if (_sceneOpen) {
		_scene->abandonGeometry();
		_sceneOpen = false;
	}
}

void ViewportRenderer::drawSolid(const SolidDraw::Vertex* vertices, UINT count, SolidDraw::Clip clip)
{
	if (!_active || _sceneOpen || _compositionEncoded) {
		throw std::logic_error("Cannot draw to the swap chain outside the D3D12 presentation pass");
	}
	const auto composition = activeComposition();
	auto& renderer = _solid[composition ? 1 : 0];
	if (!renderer) {
		renderer = std::make_unique<SolidDraw>(_device.gpu.Get(), composition ? CompositionTarget::Format : SwapChain::Format);
	}
	renderer->triangles(composition.value_or(*_active), _uploads, vertices, count, clip);
}

void ViewportRenderer::drawBitmap(const TextureUpload& texture, UINT layer, const BitmapDraw::Vertex* vertices, UINT count,
	SolidDraw::Clip clip)
{
	if (!_active || _sceneOpen || _compositionEncoded) {
		throw std::logic_error("Cannot draw a bitmap outside the D3D12 presentation pass");
	}
	const auto composition = activeComposition();
	auto& renderer = _bitmap[composition ? 1 : 0];
	if (!renderer) {
		renderer = std::make_unique<BitmapDraw>(_device.gpu.Get(), composition ? CompositionTarget::Format : SwapChain::Format);
	}
	renderer->triangles(composition.value_or(*_active), _uploads, _descriptors, texture, layer, vertices, count, clip);
}

SceneTargets& ViewportRenderer::beginScene(bool clear)
{
	if (!_active || _sceneOpen || _compositionOpen || _compositionEncoded) {
		throw std::logic_error("D3D12 scene geometry requires an acquired frame and no open pass");
	}
	if (!_scene) {
		_scene = std::make_unique<SceneTargets>(_device.gpu.Get(), _active->width, _active->height);
		clear = true;
	}
	_scene->beginGeometry(_active->commands, clear || (!_sceneInitialized && !_sceneTouched));
	_sceneOpen = true;
	_sceneTouched = true;
	return *_scene;
}

std::optional<SceneTargets::WritableViews> ViewportRenderer::activeSceneGeometry() const
{
	if (!_active || !_sceneOpen) {
		return std::nullopt;
	}
	return _scene->sceneGeometryViews(_active->commands);
}

std::optional<SceneTargets::SampledColor> ViewportRenderer::sampledLensSnapshot() const
{
	return _active && _sceneOpen ? _scene->sampledLensSnapshot(_active->commands) : std::nullopt;
}

std::optional<SceneTargets::SampledColor> ViewportRenderer::sampledEffectSnapshot() const
{
	return _active && _sceneOpen ? _scene->sampledEffectSnapshot(_active->commands) : std::nullopt;
}

SceneTargets::SampledColor ViewportRenderer::beginParticleDepth()
{
	if (!_active || !_sceneOpen) {
		throw std::logic_error("D3D12 soft particles require an active scene");
	}
	return _scene->beginParticleDepth(_active->commands);
}

void ViewportRenderer::endParticleDepth()
{
	_scene->endParticleDepth(_active->commands);
}

void ViewportRenderer::beginDeferredGeometry(bool clearNonColor)
{
	if (!_active || !_sceneOpen) {
		throw std::logic_error("D3D12 deferred geometry requires an active scene");
	}
	_scene->beginDeferredGeometry(_active->commands, clearNonColor);
}

SceneTargets::DeferredGeometryViews ViewportRenderer::deferredGeometryViews()
{
	return _scene->deferredGeometryViews(_active->commands);
}

SceneTargets::DeferredLightingViews ViewportRenderer::beginDeferredLighting()
{
	return _scene->beginDeferredLighting(_active->commands);
}

void ViewportRenderer::finishDeferredLighting()
{
	_scene->finishDeferredLighting(_active->commands);
}

std::unique_ptr<SavedFrame> ViewportRenderer::captureSavedComposition()
{
	if (!_active || !_composition || _sceneOpen || (!_compositionOpen && !_compositionInitialized)) {
		return nullptr;
	}
	return _composition->captureSaved(_active->commands, _uploads);
}

bool ViewportRenderer::restoreSavedComposition(const SavedFrame& saved, const FullscreenPass& copy)
{
	if (!_active || !_compositionOpen) {
		return false;
	}
	const auto source = saved.source(_uploads);
	if (!source) {
		return false;
	}
	copy.draw(_active->commands, _descriptors, _uploads, _composition->writable(_active->commands), *source);
	return true;
}

void ViewportRenderer::captureEffectSnapshot(bool wantLens, bool lensRefresh)
{
	if (_active && _sceneOpen) {
		_scene->captureEffectSnapshot(_active->commands, _descriptors, _uploads, wantLens, lensRefresh);
	}
}

void ViewportRenderer::compositeScene(const FullscreenPass& pass, const void* constants)
{
	if (!_active || _sceneOpen || !_sceneTouched || !_scene || !_compositionOpen) {
		throw std::logic_error("D3D12 scene composition requires a closed scene pass and an open composition");
	}
	const auto sampled = _scene->sampledColor(SceneTargets::Color::Scene);
	pass.draw(_active->commands, _descriptors, _uploads, _composition->writable(_active->commands),
		{sampled.image, sampled.view}, constants);
}

void ViewportRenderer::endScene()
{
	if (!_active || !_sceneOpen) {
		throw std::logic_error("No D3D12 scene geometry pass is open");
	}
	_scene->endGeometry(_active->commands);
	_sceneOpen = false;
}

void ViewportRenderer::beginComposition()
{
	if (!_active || _sceneOpen || _compositionOpen || _compositionEncoded) {
		throw std::logic_error("D3D12 composition requires an acquired, unencoded frame and no open pass");
	}
	if (!_composition) {
		_composition = std::make_unique<CompositionTarget>(_device.gpu.Get(), _active->width, _active->height);
	}
	_composition->begin(_active->commands);
	_compositionOpen = true;
}

std::optional<SwapChain::Recording> ViewportRenderer::activeComposition() const
{
	if (!_compositionOpen || !_active) {
		return std::nullopt;
	}
	const auto target = _composition->writable(_active->commands);
	return SwapChain::Recording{_active->commands, target.image, target.color, _active->slot,
		target.width, target.height};
}

D3D12_CPU_DESCRIPTOR_HANDLE ViewportRenderer::useCompositionDepth()
{
	if (!_active || !_compositionOpen) {
		throw std::logic_error("Composition depth requires an open D3D12 menu/HUD pass");
	}
	return _composition->useDepth(_active->commands);
}

D3D12_CPU_DESCRIPTOR_HANDLE ViewportRenderer::activeCompositionDepth() const noexcept
{
	return _compositionOpen ? _composition->activeDepth() : D3D12_CPU_DESCRIPTOR_HANDLE{};
}

void ViewportRenderer::endComposition(float gamma)
{
	if (!_active || !_compositionOpen || !std::isfinite(gamma)) {
		throw std::logic_error("D3D12 final encode requires an active composition and finite gamma");
	}
	// Match generic_data::gamma_encode_data for the stock SDR gamma variant.
	const std::array<float, 4> data{gamma, 0, 0, 0};
	if (!_gammaPass) {
		const auto shader = embeddedStockShader(StockShader::Gamma);
		if (!shader) {
			throw std::runtime_error("D3D12 composition requires the embedded stock SDR gamma shader");
		}
		_gammaPass = std::make_unique<FullscreenPass>(_device.gpu.Get(), SwapChain::Format,
			static_cast<UINT>(sizeof(data)), shader.vertex, shader.pixel);
	}
	const auto source = _composition->end(_active->commands);
	_gammaPass->draw(_active->commands, _descriptors, _uploads,
		{_active->color, _active->rtv, _active->width, _active->height}, source, data.data());
	_compositionOpen = false;
	_compositionEncoded = true;
}

} // namespace graphics::directx12
