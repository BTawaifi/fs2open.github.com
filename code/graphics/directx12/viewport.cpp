#include "viewport.h"
#include "engine_post_effects.h"
#include "shader_pack.h"
#include "stock_smaa.h"

#include <SDL3/SDL_video.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <exception>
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

std::optional<ViewportRenderer::Hdr10Output> validateHdr10(std::optional<ViewportRenderer::Hdr10Output> hdr10, bool warp)
{
	if (hdr10 && (warp || !std::isfinite(hdr10->paperWhiteNits) || !std::isfinite(hdr10->peakNits) ||
			hdr10->paperWhiteNits <= 0 || hdr10->peakNits < hdr10->paperWhiteNits || hdr10->peakNits > 10000)) {
		throw std::invalid_argument("D3D12 HDR10 requires hardware and 0 < paper white <= peak <= 10000 nits");
	}
	return hdr10;
}

SceneRenderScale validateScale(SceneRenderScale scale)
{
	if (!validSceneScale(scale)) {
		throw std::invalid_argument("D3D12 scene scale must be a positive ratio no larger than one");
	}
	return scale;
}

std::optional<SceneExtent> validateFixedScene(std::optional<SceneExtent> extent, SceneRenderScale scale)
{
	if (extent && (scale.numerator != scale.denominator || !extent->width || !extent->height ||
		extent->width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || extent->height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)) {
		throw std::invalid_argument("D3D12 fixed world extent requires valid dimensions and no relative scale");
	}
	return extent;
}

} // namespace

ViewportRenderer::ViewportRenderer(SDL_Window* window, bool warp, bool debug, std::optional<Hdr10Output> hdr10,
	SceneRenderScale sceneScale, std::optional<SceneExtent> fixedSceneExtent, bool nativeSceneFallback)
	: _window(window), _hwnd(nativeWindow(window)), _hdr10(validateHdr10(hdr10, warp)),
	  _sceneScale(validateScale(sceneScale)), _fixedSceneExtent(validateFixedScene(fixedSceneExtent, _sceneScale)),
	  _nativeSceneFallback(nativeSceneFallback), _device(Device::create(warp, debug)),
	  _uploads(_device.gpu.Get()), _descriptors(_device.gpu.Get())
{
	if (_nativeSceneFallback && (_fixedSceneExtent || _sceneScale.numerator == _sceneScale.denominator)) {
		throw std::invalid_argument("DX12 native scene fallback requires a separate strictly scaled world pool");
	}
	if (_hdr10) {
		const auto shader = embeddedStockShader(StockShader::GammaHdr10);
		if (!shader) {
			throw std::runtime_error("D3D12 HDR10 composition requires the embedded stock PQ output shader");
		}
		_hdr10GammaPass = std::make_unique<FullscreenPass>(_device.gpu.Get(), DXGI_FORMAT_R10G10B10A2_UNORM,
			4 * sizeof(float), shader.vertex, shader.pixel);
	}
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
	const auto widthPx = static_cast<UINT>(width);
	const auto heightPx = static_cast<UINT>(height);
	if (_fixedSceneExtent && !compatibleFixedSceneAspect(*_fixedSceneExtent, {widthPx, heightPx})) {
		// Ignore transient incompatible window sizes without touching our
		// existing drawable or world resources. The next matching size
		// resumes through the normal resize path.
		if (!_incompatibleFixedAspectLogged) {
			std::fputs("DX12 fixed world: waiting for a matching window aspect before presenting\n", stderr);
			_incompatibleFixedAspectLogged = true;
		}
		return false;
	}
	_incompatibleFixedAspectLogged = false;
	using Encoding = SwapChain::OutputEncoding;
	auto encoding = hdr10Active() ? Encoding::Hdr10 : Encoding::Sdr;
	bool rechecked = false;
	if (_hdr10) {
		const auto monitor = MonitorFromWindow(_hwnd, MONITOR_DEFAULTTONULL);
		const bool moved = monitor != _outputMonitor;
		const bool factoryStale = !_device.factory->IsCurrent();
		if (moved) {
			_hdrOutputRetry.refreshEnvironment();
		}
		const bool retry = _hdrOutputRetry.pending() && _hdrOutputRetry.consumeIfDue(GetTickCount64());
		if (!_swapChain || moved || factoryStale || retry) {
			rechecked = true;
			_outputMonitor = monitor;
			bool current = !factoryStale;
			if (factoryStale) {
				Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
				if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(factory.GetAddressOf())))) {
					_device.factory = std::move(factory);
					_hdrOutputRetry.refreshEnvironment();
					current = true;
				}
			}
			encoding = current && SwapChain::monitorSupportsHdr10(*_device.factory.Get(), monitor)
				? Encoding::Hdr10 : Encoding::Sdr;
		}
	}

	const bool resized = _swapChain && (_swapChain->width() != widthPx || _swapChain->height() != heightPx);
	bool changed = resized || (_swapChain && _swapChain->outputEncoding() != encoding);
	if (_swapChain && _swapChain->outputEncoding() != encoding) {
		_swapChain->finish();
		_swapChain.reset(); // DXGI allows only one flip-model swap chain per HWND.
	}
	try {
		if (!_swapChain) {
			_swapChain = std::make_unique<SwapChain>(_device, _hwnd, widthPx, heightPx, encoding);
		} else {
			_swapChain->resize(widthPx, heightPx);
			if (rechecked && !resized && hdr10Active()) {
				_swapChain->refreshOutputEncoding();
			}
		}
	} catch (const HResultError& error) {
		if (encoding != Encoding::Hdr10 || error.code() != DXGI_ERROR_UNSUPPORTED) {
			throw;
		}
		// The output can change between enumeration and negotiation. An
		// unsupported display is a request fallback, not a device failure.
		if (_swapChain) {
			_swapChain->finish();
			_swapChain.reset();
			changed = true;
		}
		_swapChain = std::make_unique<SwapChain>(_device, _hwnd, widthPx, heightPx);
		// Enumeration can report HDR before presentation accepts the
		// color space. Retry once even if the monitor/factory stay put.
		_hdrOutputRetry.unavailable(GetTickCount64());
	}
	if (hdr10Active()) {
		_hdrOutputRetry.negotiated();
	}
	if (changed) {
		// Resize or format switch drained submissions using our old targets.
		if (!_fixedSceneExtent) {
			_scene.reset();
			_alternateScene.reset();
			_sceneInitialized = _alternateSceneInitialized = false;
		}
		_composition.reset();
		_compositionReadback.reset();
		_compositionInitialized = false;
	}
	if (!_swapChain->beginFrame(recording)) {
		return false;
	}
	_active = recording;
	selectScenePool(false);
	_sceneSelectionLocked = false;
	try {
		_uploads.begin(recording.slot);
		_descriptors.begin(recording.slot);
	} catch (...) {
		const auto failure = std::current_exception();
		try { discardFrame(); } catch (...) {}
		recording = {};
		std::rethrow_exception(failure);
	}
	_compositionEncoded = false;
	return true;
}

SwapChain::Checkpoint ViewportRenderer::synchronizationPoint()
{
	return _swapChain ? _swapChain->checkpoint() : SwapChain::Checkpoint{};
}

bool ViewportRenderer::present(bool vsync, std::array<std::uint8_t, 4>* readback, std::array<UINT, 2> pixelAt,
	SwapChain::Screenshot* screenshot, SwapChain::Hdr10Pixel* hdr10Validation)
{
	if (!_active) {
		throw std::logic_error("Cannot present before acquiring the D3D12 drawable");
	}
	// Do not pass ALLOW_TEARING until both monitor and swap-chain feature support
	// are negotiated. Interval zero alone is legal on a flip-model swap chain.
	if (_sceneOpen || _compositionOpen) {
		throw std::logic_error("Close active D3D12 passes before presentation");
	}
	if (hdr10Validation && !hdr10Active()) {
		throw std::logic_error("Packed PQ validation needs an active HDR10 viewport");
	}
	try {
		if (hdr10Active()) {
			if (!_hdr10Pending) {
				throw std::logic_error("D3D12 HDR10 presentation requires a completed composition");
			}
			if ((readback || hdr10Validation) && (pixelAt[0] >= _active->width || pixelAt[1] >= _active->height)) {
				throw std::out_of_range("D3D12 HDR capture pixel is outside the drawable");
			}
			if (screenshot || readback) {
				const D3D12_BOX region = screenshot
					? D3D12_BOX{0, 0, 0, _active->width, _active->height, 1}
					: D3D12_BOX{pixelAt[0], pixelAt[1], 0, pixelAt[0] + 1, pixelAt[1] + 1, 1};
				// Match stock HDR PNG semantics: clip the app-owned pre-gamma
				// extended-sRGB composition to SDR; never copy packed PQ.
				auto capture = readbackSdrComposition(*_hdr10Pending, 1.0f, region);
				if (readback) {
					const auto offset = screenshot ? 4 * (static_cast<std::size_t>(pixelAt[1]) * capture.width + pixelAt[0]) : 0;
					std::copy_n(capture.rgba.data() + offset, readback->size(), readback->data());
					readback = nullptr;
				}
				if (screenshot) {
					*screenshot = std::move(capture);
					screenshot = nullptr;
				}
			}
			encodeDisplay(*_hdr10Pending, {_active->color, _active->rtv, _active->width, _active->height},
				_hdr10PendingGamma, true);
			_compositionEncoded = true;
		}
		return _swapChain->submitFrame(vsync ? 1 : 0, readback, [](void* context) noexcept {
			auto& viewport = *static_cast<ViewportRenderer*>(context);
			// Only transfer recording ownership after ExecuteCommandLists.
			// Invalid readback coordinates or staging allocation can fail
			// before then; the caller can retry or abandon that same list.
			viewport._active.reset();
			viewport._hdr10Pending.reset();
			viewport._descriptors.seal();
			viewport._uploads.finish(true);
			viewport._sceneInitialized |= viewport._sceneTouched;
			viewport._sceneTouched = false;
			viewport._compositionInitialized |= viewport._compositionEncoded;
		}, this, pixelAt, screenshot, hdr10Validation);
	} catch (...) {
		if (!_swapChain->canRecord()) {
			const auto failure = std::current_exception();
			try { discardFrame(); } catch (...) {}
			std::rethrow_exception(failure);
		}
		throw;
	}
}

void ViewportRenderer::discardFrame()
{
	_active.reset();
	_hdr10Pending.reset();
	_sceneTouched = false;
	std::exception_ptr closeFailure;
	if (_swapChain) {
		try {
			_swapChain->discardFrame();
		} catch (...) {
			closeFailure = std::current_exception();
		}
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
	if (closeFailure) {
		std::rethrow_exception(closeFailure);
	}
}

void ViewportRenderer::drain()
{
	if (_swapChain) {
		_swapChain->finish();
	}
}

SwapChain::Screenshot ViewportRenderer::flushStableReadback(ID3D12Resource* source, UINT subresource,
	D3D12_RESOURCE_STATES sourceState, const D3D12_BOX& region, bool compositionCommitted)
{
	if (!_active || _sceneOpen || _compositionOpen || (_compositionEncoded && !_hdr10Pending)) {
		throw std::logic_error("D3D12 readback requires all persistent attachments to be closed");
	}
	struct Prefix {
		ViewportRenderer& renderer;
		bool composition;
		bool accepted = false;
	} prefix{*this, compositionCommitted};
	try {
		return _swapChain->readbackAndResume(source, subresource, sourceState, region, [](void* context) noexcept {
			auto& prefix = *static_cast<Prefix*>(context);
			prefix.accepted = true;
			auto& viewport = prefix.renderer;
			viewport._uploads.commitPrefix();
			viewport._sceneInitialized |= viewport._sceneTouched;
			viewport._sceneTouched = false;
			viewport._compositionInitialized |= prefix.composition;
		}, &prefix);
	} catch (...) {
		if (prefix.accepted) {
			// If a post-submit signal, wait or reset failed, preserve all
			// accepted prefix references through device/queue teardown.
			_uploads.finish(true);
			_descriptors.seal();
			_active.reset();
		}
		throw;
	}
}

void ViewportRenderer::restoreCompositionAfterReadback()
{
	if (_active && _swapChain->canRecord()) {
		_composition->resumeAfterReadback(_active->commands);
		_compositionOpen = true;
	}
}

SwapChain::Screenshot ViewportRenderer::readbackRgba8(ID3D12Resource* source, UINT subresource,
	D3D12_RESOURCE_STATES sourceState, const D3D12_BOX& region)
{
	if (!_active || _sceneOpen || _compositionEncoded) {
		throw std::logic_error("D3D12 bitmap readback requires a frame outside the world pass");
	}
	const bool suspended = _compositionOpen;
	if (suspended) {
		_composition->end(_active->commands);
		_compositionOpen = false;
	}
	try {
		auto result = flushStableReadback(source, subresource, sourceState, region, suspended);
		if (suspended) restoreCompositionAfterReadback();
		return result;
	} catch (...) {
		if (suspended && !_compositionOpen) restoreCompositionAfterReadback();
		throw;
	}
}

SwapChain::Screenshot ViewportRenderer::readbackComposition(float gamma, const D3D12_BOX& region)
{
	if (!_active || _sceneOpen || !_compositionOpen || _compositionEncoded || !std::isfinite(gamma)) {
		throw std::logic_error("D3D12 current display readback requires open composition");
	}
	if (region.left >= region.right || region.top >= region.bottom || region.right > _active->width ||
		region.bottom > _active->height || region.front != 0 || region.back != 1) {
		throw std::out_of_range("D3D12 display readback region is outside current composition");
	}
	const auto source = _composition->end(_active->commands);
	_compositionOpen = false;
	try {
		auto result = readbackSdrComposition(source, hdr10Active() ? 1.0f : gamma, region);
		restoreCompositionAfterReadback();
		return result;
	} catch (...) {
		// The staging pass may have recorded barriers or committed a
		// prefix. Abandon only the remaining suffix rather than leave a
		// partially closed composition reusable by a caller.
		try { discardFrame(); } catch (...) {}
		throw;
	}
}

SwapChain::Screenshot ViewportRenderer::readbackSdrComposition(const FullscreenPass::Source& source, float gamma,
	const D3D12_BOX& region)
{
	if (!_compositionReadback) {
		_compositionReadback = std::make_unique<TextureUpload>(_device.gpu.Get(),
			_active->width, _active->height, 1, 1, SwapChain::Format, true);
	}
	try {
		const auto rtv = _compositionReadback->beginRendering(_active->commands, _uploads);
		auto* image = _compositionReadback->resource();
		encodeDisplay(source, {image, rtv, _active->width, _active->height}, gamma, false);
		_compositionReadback->endRendering(_active->commands);
		constexpr auto sample = static_cast<D3D12_RESOURCE_STATES>(
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		return flushStableReadback(image, 0, sample, region, true);
	} catch (...) {
		// Any partially written staging target belongs to the abandoned list.
		_compositionReadback->abandonRendering();
		throw;
	}
}

void ViewportRenderer::drawSolid(const SolidDraw::Vertex* vertices, UINT count, SolidDraw::Clip clip)
{
	if (!_active || _sceneOpen || _compositionEncoded) {
		throw std::logic_error("Cannot draw to the swap chain outside the D3D12 presentation pass");
	}
	const auto composition = activeComposition();
	if (hdr10Active() && !composition) {
		throw std::logic_error("D3D12 HDR10 draws require the FP16 composition target");
	}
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
	if (hdr10Active() && !composition) {
		throw std::logic_error("D3D12 HDR10 draws require the FP16 composition target");
	}
	auto& renderer = _bitmap[composition ? 1 : 0];
	if (!renderer) {
		renderer = std::make_unique<BitmapDraw>(_device.gpu.Get(), composition ? CompositionTarget::Format : SwapChain::Format);
	}
	renderer->triangles(composition.value_or(*_active), _uploads, _descriptors, texture, layer, vertices, count, clip);
}

void ViewportRenderer::selectScenePool(bool native) noexcept
{
	if (native != _nativeSceneSelected) {
		_scene.swap(_alternateScene);
		std::swap(_sceneInitialized, _alternateSceneInitialized);
		_nativeSceneSelected = native;
	}
}

void ViewportRenderer::selectNativeScene()
{
	if (!_nativeSceneFallback || !_active || _nativeSceneSelected || _sceneSelectionLocked ||
		_sceneOpen || _sceneTouched || _compositionOpen || _compositionEncoded) {
		throw std::logic_error("DX12 native world fallback must be selected once before scene recording");
	}
	selectScenePool(true);
}

std::optional<SceneExtent> ViewportRenderer::drawableExtent() const noexcept
{
	if (_active) {
		return SceneExtent{_active->width, _active->height};
	}
	int width = 0, height = 0;
	if ((SDL_GetWindowFlags(_window) & SDL_WINDOW_MINIMIZED) ||
		!SDL_GetWindowSizeInPixels(_window, &width, &height) || width <= 0 || height <= 0) {
		return std::nullopt;
	}
	return SceneExtent{static_cast<UINT>(width), static_cast<UINT>(height)};
}

SceneExtent ViewportRenderer::sceneExtent() const
{
	if (!_active) {
		throw std::logic_error("D3D12 scene extent requires an active drawable");
	}
	if (_nativeSceneSelected) {
		return {_active->width, _active->height};
	}
	if (_fixedSceneExtent) {
		return *_fixedSceneExtent;
	}
	const auto extent = chooseSceneExtent({_active->width, _active->height}, _sceneScale);
	if (!extent) {
		throw std::invalid_argument("D3D12 experimental scene scale cannot preserve the drawable aspect at this size");
	}
	return *extent;
}

SceneTargets& ViewportRenderer::beginScene(bool clear, bool geometryMotion)
{
	if (!_active || _sceneOpen || _compositionOpen || _compositionEncoded || (_nativeSceneSelected && geometryMotion)) {
		throw std::logic_error("D3D12 scene requires an acquired frame, no open pass, and no motion in the native fallback pool");
	}
	_sceneSelectionLocked = true;
	const auto extent = sceneExtent();
	if (!_scene) {
		_scene = std::make_unique<SceneTargets>(_device.gpu.Get(), extent.width, extent.height, geometryMotion);
		clear = true;
	}
	if (_scene->hasGeometryMotion() != geometryMotion || _scene->width() != extent.width || _scene->height() != extent.height) {
		throw std::logic_error("Native scene attachment layout cannot change during viewport ownership");
	}
	_scene->beginGeometry(_active->commands, clear || (!_sceneInitialized && !_sceneTouched), geometryMotion ? &_uploads : nullptr);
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

std::optional<SceneTargets::SampledColor> ViewportRenderer::modelEffectSnapshot()
{
	if (!_active || !_sceneOpen) {
		throw std::logic_error("D3D12 model effects need an open native scene");
	}
	return _scene->modelEffectSnapshot(_active->commands);
}

std::optional<SceneTargets::SampledColor> ViewportRenderer::sampledEffectSnapshot() const
{
	return _active && _sceneOpen ? _scene->sampledEffectSnapshot(_active->commands) : std::nullopt;
}

SceneTargets::SampledColor ViewportRenderer::beginParticleDepth(bool allowPosition)
{
	if (!_active || !_sceneOpen) {
		throw std::logic_error("D3D12 soft particles require an active scene");
	}
	return _scene->beginParticleDepth(_active->commands, allowPosition);
}

SceneTargets::ParticleMaskHandles ViewportRenderer::beginTemporalParticles()
{
	if (!_active || !_sceneOpen) {
		throw std::logic_error("Native temporal particles require an active scene");
	}
	return _scene->beginTemporalParticles(_active->commands, _uploads);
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

void ViewportRenderer::beginMsaaDeferredGeometry(const StockMsaaResolve& resolve)
{
	if (!_active || !_sceneOpen || !_scene) {
		throw std::logic_error("DX12 MSAA deferred geometry requires an active world scene");
	}
	_scene->beginMsaaDeferredGeometry(_active->commands, _descriptors, _uploads, resolve);
}

void ViewportRenderer::resolveMsaaDeferredGeometry(const StockMsaaResolve& resolve, float horizontalFov)
{
	if (!_active || !_sceneOpen || !_scene) {
		throw std::logic_error("DX12 MSAA resolve requires the active world scene");
	}
	_scene->resolveMsaaDeferredGeometry(_active->commands, _descriptors, _uploads, resolve, horizontalFov);
}

SceneTargets::DeferredGeometryViews ViewportRenderer::deferredGeometryViews()
{
	return _scene->deferredGeometryViews(_active->commands);
}

void ViewportRenderer::beginDecals()
{
	if (!_active || !_sceneOpen) {
		throw std::logic_error("D3D12 decals require active deferred scene geometry");
	}
	_scene->beginDecals(_active->commands);
}

SceneTargets::DecalViews ViewportRenderer::decalViews() const
{
	if (!_active || !_sceneOpen) {
		throw std::logic_error("D3D12 decal views require an active scene");
	}
	return _scene->decalViews(_active->commands);
}

void ViewportRenderer::endDecals()
{
	if (!_active || !_sceneOpen) {
		throw std::logic_error("D3D12 decals cannot end outside their scene");
	}
	_scene->endDecals(_active->commands);
}

SceneTargets::DeferredLightingViews ViewportRenderer::beginDeferredLighting()
{
	return _scene->beginDeferredLighting(_active->commands);
}

void ViewportRenderer::finishDeferredLighting(const FullscreenPass* fog, const void* fogData,
	const SceneTargets::VolumetricDraw& volumetric)
{
	_scene->finishDeferredLighting(_active->commands, &_descriptors, &_uploads, fog, fogData, volumetric);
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

void ViewportRenderer::applyLightshafts(const EngineLightshafts& pass, const generic_data::lightshaft_data& constants,
	int sampleCount)
{
	if (!_active || _sceneOpen || !_sceneTouched || !_scene || !_compositionOpen) {
		throw std::logic_error("D3D12 lightshafts need a finished scene and writable desktop composition");
	}
	const auto depth = _scene->lightshaftDepth();
	std::optional<FullscreenPass::Source> cockpit;
	if (depth.cockpit) {
		cockpit.emplace(FullscreenPass::Source{depth.cockpit->image, depth.cockpit->view});
	}
	pass.draw(_active->commands, _descriptors, _uploads, _composition->writable(_active->commands),
		{depth.world.image, depth.world.view}, cockpit ? &*cockpit : nullptr, constants, sampleCount);
}

void ViewportRenderer::endScene()
{
	if (!_active || !_sceneOpen) {
		throw std::logic_error("No D3D12 scene geometry pass is open");
	}
	_scene->endGeometry(_active->commands);
	_sceneOpen = false;
}

SceneTargets::MotionResolveInputs ViewportRenderer::finishedMotionInputs()
{
	if (!_active || _sceneOpen || !_sceneTouched || !_scene || _compositionOpen || _compositionEncoded) {
		throw std::logic_error("Native motion requires finished geometry before composition");
	}
	return _scene->motionResolveInputs(_active->commands, _uploads);
}

void ViewportRenderer::beginCockpitDepth()
{
	if (!_active || !_sceneOpen) {
		throw std::logic_error("D3D12 cockpit depth requires an active scene");
	}
	_scene->beginCockpitDepth(_active->commands);
}

void ViewportRenderer::endCockpitDepth()
{
	if (!_active || !_sceneOpen) {
		throw std::logic_error("D3D12 world depth restore requires an active scene");
	}
	_scene->endCockpitDepth(_active->commands);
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

void ViewportRenderer::applyBloom(const FullscreenPass& bright, const FullscreenPass& blurX,
	const FullscreenPass& blurY, const FullscreenPass& composite, const FullscreenPass& copy, float intensity)
{
	if (!_active || !_sceneTouched || !_scene || _sceneOpen || _compositionOpen || !(intensity > 0.0f)) {
		throw std::logic_error("D3D12 bloom requires a closed HDR scene before tone mapping");
	}
	const auto width = std::max(1u, _scene->width() / 2);
	const auto height = std::max(1u, _scene->height() / 2);
	UINT levels = 1;
	while (levels < 4 && (std::max(width, height) >> levels)) {
		++levels;
	}
	const auto format = SceneTargets::colorFormat(SceneTargets::Color::Scene);
	for (auto& image : _bloom) {
		if (!image || image->resource()->GetDesc().Width != width || image->resource()->GetDesc().Height != height) {
			image = std::make_unique<TextureUpload>(_device.gpu.Get(), width, height, 1,
				static_cast<UINT16>(levels), format, true);
		}
	}
	auto* list = _active->commands;
	D3D12_SHADER_RESOURCE_VIEW_DESC mipChain{};
	mipChain.Format = format;
	mipChain.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	mipChain.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	mipChain.Texture2D.MipLevels = levels;
	const auto drawMip = [&](TextureUpload& target, UINT mip, const FullscreenPass& pass,
		const FullscreenPass::Source& source, const void* constants) {
		const auto rtv = target.beginRendering(list, _uploads, 0, mip);
		try {
			pass.draw(list, _descriptors, _uploads,
				{target.resource(), rtv, std::max(1u, width >> mip), std::max(1u, height >> mip)}, source, constants);
		} catch (...) {
			target.endRendering(list);
			throw;
		}
		target.endRendering(list);
	};
	const auto hdr = _scene->sampledColor(SceneTargets::Color::Scene);
	drawMip(*_bloom[0], 0, bright, {hdr.image, hdr.view}, nullptr);
	_bloom[0]->generateMips(list, _descriptors, _uploads, copy, 0);
	struct BloomData { float value; std::int32_t level; std::uint32_t pad[2]; };
	static_assert(sizeof(BloomData) == 16 && offsetof(BloomData, level) == 4);
	for (int iteration = 0; iteration != 2; ++iteration) {
		for (unsigned axis = 0; axis != 2; ++axis) {
			const bool vertical = axis == 0;
			for (UINT mip = 0; mip < levels; ++mip) {
				const auto size = std::max(1u, (vertical ? height : width) >> mip);
				const BloomData filter{1.0f / static_cast<float>(size), static_cast<std::int32_t>(mip), {}};
				drawMip(*_bloom[1 - axis], mip, vertical ? blurY : blurX, {_bloom[axis]->resource(), mipChain}, &filter);
			}
		}
	}
	const BloomData weight{intensity, static_cast<std::int32_t>(levels), {}};
	_scene->blendPostSceneColor(list, _descriptors, _uploads, composite, {_bloom[0]->resource(), mipChain}, &weight);
}

void ViewportRenderer::applyFxaa(const FullscreenPass& luma, const FullscreenPass& edges)
{
	if (!_active || !_compositionOpen || _sceneOpen) {
		throw std::logic_error("D3D12 FXAA requires a tone-mapped scene before overlays");
	}
	auto* list = _active->commands;
	const auto target = _composition->writable(list);
	if (!_fxaaLuma || _fxaaLuma->resource()->GetDesc().Width != target.width ||
		_fxaaLuma->resource()->GetDesc().Height != target.height) {
		_fxaaLuma = std::make_unique<TextureUpload>(_device.gpu.Get(), target.width, target.height, 1, 1,
			FxaaLumaFormat, true);
	}
	const auto source = _composition->end(list);
	try {
		const auto scratchRtv = _fxaaLuma->beginRendering(list, _uploads);
		try {
			luma.draw(list, _descriptors, _uploads,
				{_fxaaLuma->resource(), scratchRtv, target.width, target.height}, source);
		} catch (...) {
			_fxaaLuma->endRendering(list);
			throw;
		}
		_fxaaLuma->endRendering(list);
	} catch (...) {
		_composition->begin(list, false);
		throw;
	}
	// The stock edge shader discards non-edges. Retain the tonemapped
	// scene when reopening the composition color attachment.
	_composition->begin(list, false);
	D3D12_SHADER_RESOURCE_VIEW_DESC scratch{};
	scratch.Format = FxaaLumaFormat;
	scratch.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	scratch.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	scratch.Texture2D.MipLevels = 1;
	const std::array<float, 4> dimensions{static_cast<float>(target.width), static_cast<float>(target.height), 0, 0};
	edges.draw(list, _descriptors, _uploads, target, {_fxaaLuma->resource(), scratch}, dimensions.data());
}

void ViewportRenderer::applySmaa(StockSmaa& smaa)
{
	if (!_active || !_compositionOpen || _sceneOpen || !_sceneTouched || !_scene) {
		throw std::logic_error("D3D12 SMAA requires a composed scene before overlays");
	}
	auto* list = _active->commands;
	const auto target = _composition->writable(list);
	if (!smaa.matchesExtent(target.width, target.height)) {
		throw std::invalid_argument("D3D12 SMAA adapter does not match the current drawable extent");
	}
	const auto source = _composition->end(list);
	try {
		smaa.filterComposition(list, _descriptors, _uploads, source, hdr10Active());
	} catch (...) {
		_composition->begin(list, false);
		throw;
	}
	_composition->begin(list, false);
	smaa.resolve(list, _descriptors, _uploads, target);
}

void ViewportRenderer::applyTablePostEffects(const FullscreenPass& effect, const FullscreenPass& copy,
	const void* constants)
{
	if (!_active || !_compositionOpen || _sceneOpen || !constants) {
		throw std::logic_error("D3D12 table post effects require a composed SDR scene before overlays");
	}
	auto* list = _active->commands;
	const auto target = _composition->writable(list);
	if (!_tableEffectsScratch || _tableEffectsScratch->resource()->GetDesc().Width != target.width ||
		_tableEffectsScratch->resource()->GetDesc().Height != target.height) {
		_tableEffectsScratch = std::make_unique<TextureUpload>(_device.gpu.Get(), target.width, target.height, 1, 1,
			CompositionTarget::Format, true);
	}
	const auto source = _composition->end(list);
	try {
		const auto scratchRtv = _tableEffectsScratch->beginRendering(list, _uploads);
		try {
			effect.draw(list, _descriptors, _uploads,
				{_tableEffectsScratch->resource(), scratchRtv, target.width, target.height}, source, constants);
		} catch (...) {
			_tableEffectsScratch->endRendering(list);
			throw;
		}
		_tableEffectsScratch->endRendering(list);
	} catch (...) {
		_composition->begin(list, false);
		throw;
	}
	_composition->begin(list, false);
	D3D12_SHADER_RESOURCE_VIEW_DESC scratch{};
	scratch.Format = CompositionTarget::Format;
	scratch.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	scratch.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	scratch.Texture2D.MipLevels = 1;
	copy.draw(list, _descriptors, _uploads, target, {_tableEffectsScratch->resource(), scratch});
}

void ViewportRenderer::encodeDisplay(const FullscreenPass::Source& source, const FullscreenPass::Target& target, float gamma,
	bool hdr10)
{
	// Match generic_data::gamma_encode_data. In HDR, the stock shader
	// decodes extended sRGB and maps paper white and clipped peak to PQ.
	const std::array<float, 4> data{gamma, hdr10 ? _hdr10->paperWhiteNits : 0.0f,
		hdr10 ? _hdr10->peakNits : 0.0f, 0.0f};
	if (!hdr10 && !_gammaPass) {
		const auto shader = embeddedStockShader(StockShader::Gamma);
		if (!shader) {
			throw std::runtime_error("D3D12 composition requires the embedded stock SDR gamma shader");
		}
		_gammaPass = std::make_unique<FullscreenPass>(_device.gpu.Get(), SwapChain::Format,
			static_cast<UINT>(sizeof(data)), shader.vertex, shader.pixel);
	}
	const auto& pass = hdr10 ? _hdr10GammaPass : _gammaPass;
	pass->draw(_active->commands, _descriptors, _uploads, target, source, data.data());
}

void ViewportRenderer::endComposition(float gamma)
{
	if (!_active || !_compositionOpen || !std::isfinite(gamma)) {
		throw std::logic_error("D3D12 final encode requires an active composition and finite gamma");
	}
	const auto source = _composition->end(_active->commands);
	if (hdr10Active()) {
		// Defer the PQ encode so optional PNG capture can safely submit a
		// prefix with an SDR conversion before touching the HDR back buffer.
		_hdr10Pending = source;
		_hdr10PendingGamma = gamma;
		_compositionOpen = false;
		_compositionEncoded = true; // Closed to further scene/UI draws.
		return;
	}
	encodeDisplay(source, {_active->color, _active->rtv, _active->width, _active->height}, gamma, false);
	_compositionOpen = false;
	_compositionEncoded = true;
}

} // namespace graphics::directx12
