#include "engine_frame_bridge.h"
#include "shader_pack.h"

#include "cmdline/cmdline.h"

#include <algorithm>

extern float Gr_gamma;

namespace graphics::directx12 {
namespace {

static_assert(sizeof(EngineFrameBridge::ToneMapping) == 52);
static_assert(offsetof(EngineFrameBridge::ToneMapping, hdrPaperwhite) == 44);

StockShaderPair requireShader(StockShader kind)
{
	const auto shader = embeddedStockShader(kind);
	if (!shader) {
		throw std::runtime_error("The D3D12 development frame bridge requires the audited stock shader pack");
	}
	return shader;
}

EngineForwardModels::ShaderPair modelShader(StockShader kind)
{
	const auto shader = requireShader(kind);
	return {shader.vertex, shader.pixel};
}

D3D12_VIEWPORT fullViewport(UINT width, UINT height)
{
	return {0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
}

bool nonempty(D3D12_RECT area)
{
	return area.left < area.right && area.top < area.bottom;
}

float normalized(int value)
{
	return std::clamp(value, 0, 255) / 255.0f;
}

} // namespace

EngineFrameBridge::EngineFrameBridge(SDL_Window* window, screen& dispatch, Options options)
	: _dispatch(dispatch), _options(std::move(options)), _viewport(window, _options.warp, _options.debug)
{
	const auto device = _viewport.device().gpu.Get();
	const auto primitive = requireShader(StockShader::DefaultMaterial);
	_primitives = std::make_unique<EnginePrimitives>(device, primitive.vertex, primitive.pixel,
		[this] { return primitiveTarget(); });
	_models = std::make_unique<EngineForwardModels>(device, _primitives->buffers(), _primitives->uniforms(),
		_primitives->bitmaps(), modelShader(StockShader::ForwardDiffuse), modelShader(StockShader::ForwardDiffuseHdr),
		modelShader(StockShader::ForwardLit), modelShader(StockShader::ForwardLitHdr),
		[this] { return modelTarget(); });
	const auto copy = requireShader(StockShader::SceneCopy);
	const auto tone = requireShader(StockShader::ToneMap);
	_copy = std::make_unique<FullscreenPass>(device, CompositionTarget::Format, 0, copy.vertex, copy.pixel);
	_tone = std::make_unique<FullscreenPass>(device, CompositionTarget::Format, sizeof(ToneMapping),
		tone.vertex, tone.pixel);
	try {
		install();
	} catch (...) {
		restoreCallbacks();
		throw;
	}
}

EngineFrameBridge::~EngineFrameBridge()
{
	try {
		discardFrame();
	} catch (...) {
		// A removed device can reject closing the command list. Viewport
		// destruction still owns queue retirement.
	}
	restoreCallbacks();
}

void EngineFrameBridge::restoreCallbacks() noexcept
{
	for (auto it = _restore.rbegin(); it != _restore.rend(); ++it) {
		(*it)();
	}
	_restore.clear();
}

void EngineFrameBridge::install()
{
	remember(_dispatch.gf_create_buffer);
	remember(_dispatch.gf_delete_buffer);
	remember(_dispatch.gf_update_buffer_data);
	remember(_dispatch.gf_update_buffer_data_offset);
	remember(_dispatch.gf_map_buffer);
	remember(_dispatch.gf_flush_mapped_buffer);
	remember(_dispatch.gf_bind_uniform_buffer);
	remember(_dispatch.gf_bm_init);
	remember(_dispatch.gf_bm_create);
	remember(_dispatch.gf_bm_data);
	remember(_dispatch.gf_bm_free_data);
	remember(_dispatch.gf_render_primitives);
	remember(_dispatch.gf_render_model);
	remember(_dispatch.gf_setup_frame);
	remember(_dispatch.gf_flip);
	remember(_dispatch.gf_scene_texture_begin);
	remember(_dispatch.gf_scene_texture_end);
	remember(_dispatch.gf_set_clear_color);
	remember(_dispatch.gf_clear);
	remember(_dispatch.gf_zbuffer_clear);
	remember(_dispatch.gf_zbuffer_get);
	remember(_dispatch.gf_zbuffer_set);
	remember(_dispatch.gf_alpha_mask_set);
	remember(_dispatch.gf_set_viewport);
	_restore.emplace_back([this, previous = _dispatch.current_clear_color] { _dispatch.current_clear_color = previous; });
	_restore.emplace_back([enabled = gr_zbuffering, mode = gr_zbuffering_mode, global = gr_global_zbuffering] {
		gr_zbuffering = enabled;
		gr_zbuffering_mode = mode;
		gr_global_zbuffering = global;
	});

	// This bridge's non-scene destination is SDR, including boxed model
	// previews. The scene can temporarily advertise HDR to the model packer.
	_restore.emplace_back([hdr = High_dynamic_range] { High_dynamic_range = hdr; });
	High_dynamic_range = false;
	_primitives->install(_dispatch);
	_models->install(_dispatch);
	_dispatch.gf_setup_frame = [this] { setupFrame(); };
	_dispatch.gf_flip = [this] { flip(); };
	_dispatch.gf_scene_texture_begin = [this] { beginScene(); };
	_dispatch.gf_scene_texture_end = [this] { endScene(); };
	_dispatch.gf_clear = [this] { clearColor(); };
	_dispatch.gf_set_clear_color = [this](int red, int green, int blue) {
		auto& color = _dispatch.current_clear_color;
		color.red = static_cast<ubyte>(std::clamp(red, 0, 255));
		color.green = static_cast<ubyte>(std::clamp(green, 0, 255));
		color.blue = static_cast<ubyte>(std::clamp(blue, 0, 255));
		color.alpha = 255;
	};
	_dispatch.gf_zbuffer_clear = [this](int enable) { clearDepth(enable); };
	_dispatch.gf_zbuffer_get = [] { return gr_global_zbuffering ? gr_zbuffering_mode : GR_ZBUFF_NONE; };
	_dispatch.gf_zbuffer_set = [](int mode) {
		const int previous = gr_zbuffering_mode;
		gr_zbuffering_mode = mode;
		gr_zbuffering = mode != GR_ZBUFF_NONE;
		return previous;
	};
	_dispatch.gf_alpha_mask_set = [this](int enable, float threshold) {
		_alphaThreshold = enable ? threshold : 0.0f;
		return enable; // same deprecated-mode return contract as GL and Vulkan
	};
	_dispatch.gf_set_viewport = [this](int x, int y, int width, int height) {
		_viewportRegion = {x, y, width, height};
	};
}

void EngineFrameBridge::setupFrame() const
{
	// gr_flip() calls this after submitting the previous frame. Acquisition
	// stays lazy, so a clear before scene begin cannot force menu composition.
	if (_phase != Phase::Idle) {
		throw std::logic_error("D3D12 next-frame setup requires a completed or discarded frame");
	}
}

bool EngineFrameBridge::acquire()
{
	if (_phase == Phase::Idle) {
		SwapChain::Recording unused{};
		_skipped = !_viewport.beginFrame(unused);
		_phase = Phase::Ready;
	}
	return !_skipped;
}

void EngineFrameBridge::beginScene(bool clear)
{
	const bool drawable = acquire();
	if (_phase != Phase::Ready) {
		throw std::logic_error("D3D12 scene start follows rendering already routed in this frame");
	}
	if (drawable) {
		_sceneTone = _options.toneMapping ? _options.toneMapping() : std::nullopt;
		_viewport.beginScene(clear);
		// Shared model setup reads this flag when it chooses the shader
		// material and packs its uniforms. It is scene-local, never a
		// declaration that this SDR output uses an HDR monitor swap chain.
		_previousSceneHdr = High_dynamic_range;
		High_dynamic_range = _sceneTone.has_value();
	}
	_phase = Phase::Scene;
	if (drawable) {
		const auto views = _viewport.activeSceneGeometry().value();
		flushClears(*_viewport.activeFrame(), views.color);
		if (!clear) {
			flushDepthClears(views.depth);
		}
	}
	_depthClears.clear();
}

void EngineFrameBridge::endScene()
{
	if (_phase != Phase::Scene) {
		throw std::logic_error("D3D12 scene end requires a corresponding scene start");
	}
	if (_previousSceneHdr) {
		High_dynamic_range = *_previousSceneHdr;
		_previousSceneHdr.reset();
	}
	if (!_skipped) {
		_viewport.endScene();
	}
	_phase = Phase::Ready;
	beginComposition();
	if (!_skipped) {
		if (_sceneTone) {
			_viewport.compositeScene(*_tone, &*_sceneTone);
		} else {
			_viewport.compositeScene(*_copy, nullptr);
		}
	}
}

void EngineFrameBridge::beginComposition()
{
	if (_phase != Phase::Ready) {
		throw std::logic_error("D3D12 menu/HUD composition requires an available frame");
	}
	if (!_skipped) {
		_viewport.beginComposition();
		const auto target = _viewport.activeComposition().value();
		flushClears(target, target.rtv);
		if (!_depthClears.empty()) {
			flushDepthClears(_viewport.useCompositionDepth());
		}
	}
	_phase = Phase::Composition;
}

bool EngineFrameBridge::flip(std::array<std::uint8_t, 4>* readback)
{
	try {
		if (_phase == Phase::Scene) {
			throw std::logic_error("D3D12 flip cannot close an unfinished game scene");
		}
		if (!acquire()) {
			resetFrame();
			return false;
		}
		if (_phase == Phase::Ready) {
			beginComposition();
		}
		const float gamma = _options.gamma ? _options.gamma() : Gr_gamma;
		const bool vsync = _options.vsync ? _options.vsync() : !Cmdline_no_vsync;
		_viewport.endComposition(gamma);
		const bool presented = _viewport.present(vsync, readback);
		resetFrame();
		return presented;
	} catch (...) {
		// A failing close/present must not leave the logical phase active.
		// Preserve the first failure if the device rejects discard as well.
		try { discardFrame(); } catch (...) {}
		throw;
	}
}

void EngineFrameBridge::resetFrame() noexcept
{
	_phase = Phase::Idle;
	_skipped = false;
	_depthClears.clear();
	if (_previousSceneHdr) {
		High_dynamic_range = *_previousSceneHdr;
		_previousSceneHdr.reset();
	}
	_sceneTone.reset();
	_clears.clear();
	_viewportRegion.reset();
}

void EngineFrameBridge::discardFrame()
{
	resetFrame();
	_viewport.discardFrame();
}

D3D12_RECT EngineFrameBridge::clip(UINT width, UINT height) const
{
	const auto full = D3D12_RECT{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
	if (_dispatch.max_w <= 0 || _dispatch.max_h <= 0) {
		return full;
	}
	// The engine's UI coordinates may be logical SDL pixels and the target
	// native pixel dimensions. Scale clipped edges, not just width/height.
	using Int = std::int64_t;
	const auto edge = [](Int p, Int source, Int target, bool last) {
		const Int scaled = std::clamp<Int>(p, 0, source) * target;
		return static_cast<LONG>((scaled + (last ? source - 1 : 0)) / source);
	};
	const Int x = static_cast<Int>(_dispatch.offset_x) + _dispatch.clip_left;
	const Int y = static_cast<Int>(_dispatch.offset_y) + _dispatch.clip_top;
	const auto left = edge(x, _dispatch.max_w, width, false);
	const auto top = edge(y, _dispatch.max_h, height, false);
	if (_dispatch.clip_width <= 0 || _dispatch.clip_height <= 0) {
		return {left, top, left, top};
	}
	return {left, top, edge(x + _dispatch.clip_width, _dispatch.max_w, width, true),
		edge(y + _dispatch.clip_height, _dispatch.max_h, height, true)};
}

std::optional<D3D12_VIEWPORT> EngineFrameBridge::drawViewport(UINT width, UINT height) const
{
	if (!_viewportRegion || _dispatch.max_w <= 0 || _dispatch.max_h <= 0) {
		return fullViewport(width, height);
	}
	const auto [x, y, w, h] = *_viewportRegion;
	if (w <= 0 || h <= 0) {
		return std::nullopt;
	}
	const auto sx = static_cast<float>(width) / _dispatch.max_w;
	const auto sy = static_cast<float>(height) / _dispatch.max_h;
	// Common matrix.cpp sends onscreen viewport coordinates with a bottom-left
	// origin, including for baseline OpenGL/Vulkan. Our render targets are
	// top-left and the D3D viewport has a positive height.
	D3D12_VIEWPORT viewport{sx * x, sy * (float(_dispatch.max_h) - y - h), sx * w, sy * h, 0, 1};
	if (viewport.TopLeftX < D3D12_VIEWPORT_BOUNDS_MIN || viewport.TopLeftY < D3D12_VIEWPORT_BOUNDS_MIN ||
		viewport.TopLeftX + viewport.Width > D3D12_VIEWPORT_BOUNDS_MAX ||
		viewport.TopLeftY + viewport.Height > D3D12_VIEWPORT_BOUNDS_MAX) {
		throw std::out_of_range("D3D12 game viewport exceeds native coordinate bounds");
	}
	return viewport;
}

void EngineFrameBridge::flushClears(const SwapChain::Recording& frame, D3D12_CPU_DESCRIPTOR_HANDLE target)
{
	for (const auto& request : _clears) {
		frame.commands->ClearRenderTargetView(target, request.color.data(), 1, &request.area);
	}
	_clears.clear();
}

void EngineFrameBridge::clearColor()
{
	if (!acquire()) {
		return;
	}
	const auto& frame = *_viewport.activeFrame();
	const auto area = clip(frame.width, frame.height);
	if (!nonempty(area)) {
		return;
	}
	const auto& color = _dispatch.current_clear_color;
	_clears.push_back({{normalized(color.red), normalized(color.green), normalized(color.blue), 1.0f}, area});
	if (_phase == Phase::Scene) {
		flushClears(frame, _viewport.activeSceneGeometry().value().color);
	} else if (_phase == Phase::Composition) {
		flushClears(frame, _viewport.activeComposition().value().rtv);
	}
}

void EngineFrameBridge::flushDepthClears(D3D12_CPU_DESCRIPTOR_HANDLE depth)
{
	if (!_depthClears.empty()) {
		const auto* frame = _viewport.activeFrame();
		frame->commands->ClearDepthStencilView(depth, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0,
			static_cast<UINT>(_depthClears.size()), _depthClears.data());
		_depthClears.clear();
	}
}

void EngineFrameBridge::clearDepth(int enable)
{
	gr_zbuffering = gr_global_zbuffering = enable != 0;
	gr_zbuffering_mode = enable ? GR_ZBUFF_FULL : GR_ZBUFF_NONE;
	if (!enable || !acquire()) {
		return;
	}
	const auto& frame = *_viewport.activeFrame();
	const auto area = clip(frame.width, frame.height);
	if (!nonempty(area)) {
		return;
	}
	_depthClears.push_back(area);
	if (_phase == Phase::Scene) {
		flushDepthClears(_viewport.activeSceneGeometry().value().depth);
	} else if (_phase == Phase::Composition) {
		flushDepthClears(_viewport.useCompositionDepth());
	}
	// Otherwise the stock sequence has not declared scene or menu intent
	// yet. Queue the clear with its original clip and use the chosen target.
}

std::optional<EnginePrimitives::DrawFrame> EngineFrameBridge::primitiveTarget()
{
	if (!acquire()) {
		return std::nullopt;
	}
	const auto& frame = *_viewport.activeFrame();
	const auto area = clip(frame.width, frame.height);
	const auto vp = drawViewport(frame.width, frame.height);
	if (!nonempty(area) || !vp) {
		return std::nullopt;
	}
	if (_phase == Phase::Ready) {
		beginComposition();
	}
	const auto depthConvention = _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL
		? DefaultMaterialPass::ClipDepth::OpenGL : DefaultMaterialPass::ClipDepth::ZeroToOne;
	DefaultMaterialPass::Target target{};
	if (_phase == Phase::Scene) {
		const auto views = _viewport.activeSceneGeometry().value();
		target = {views.color, views.depth, SceneTargets::colorFormat(SceneTargets::Color::Scene),
			SceneTargets::DepthFormat, *vp, area, _sceneTone.has_value(), false,
			depthConvention, _options.primitiveFrontCounterClockwise};
	} else {
		const auto composed = _viewport.activeComposition().value();
		const auto depth = _viewport.activeCompositionDepth();
		target = {composed.rtv, depth, CompositionTarget::Format,
			depth.ptr ? CompositionTarget::DepthFormat : DXGI_FORMAT_UNKNOWN, *vp, area, false, true,
			depthConvention, _options.primitiveFrontCounterClockwise};
	}
	return EnginePrimitives::DrawFrame{frame, _viewport.transientUpload(), _viewport.transientDescriptors(),
		target, _alphaThreshold};
}

std::optional<EngineForwardModels::Frame> EngineFrameBridge::modelTarget()
{
	if (!acquire()) {
		return std::nullopt;
	}
	const auto& frame = *_viewport.activeFrame();
	const auto area = clip(frame.width, frame.height);
	const auto vp = drawViewport(frame.width, frame.height);
	if (!nonempty(area) || !vp) {
		return std::nullopt;
	}
	if (_phase == Phase::Ready) {
		beginComposition();
	}
	D3D12_CPU_DESCRIPTOR_HANDLE color{}, depth{};
	DXGI_FORMAT colorFormat, depthFormat;
	if (_phase == Phase::Scene) {
		const auto views = _viewport.activeSceneGeometry().value();
		color = views.color;
		depth = views.depth;
		colorFormat = SceneTargets::colorFormat(SceneTargets::Color::Scene);
		depthFormat = SceneTargets::DepthFormat;
	} else {
		color = _viewport.activeComposition().value().rtv;
		depth = _viewport.useCompositionDepth();
		colorFormat = CompositionTarget::Format;
		depthFormat = CompositionTarget::DepthFormat;
	}
	return EngineForwardModels::Frame{frame, _viewport.transientUpload(),
		_viewport.transientDescriptors(), {color, depth, *vp, area},
		colorFormat, depthFormat, _options.sourceClipDepth, _options.modelFrontCounterClockwise};
}

} // namespace graphics::directx12
