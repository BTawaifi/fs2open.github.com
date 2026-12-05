#include "engine_startup.h"
#include "shader_pack.h"

#include "bmpman/bmpman.h"
#include "graphics/grinternal.h"
#include "graphics/paths/PathRenderer.h"
#include "graphics/util/primitives.h"
#include "render/batching.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>
#include <stdexcept>
#include <utility>

namespace graphics::directx12 {
namespace {

#define MODEL_SDR_FLAG_MODE_CPP
#include "def_files/data/effects/model_shader_flags.h"
#undef MODEL_SDR_FLAG_MODE_CPP
#undef SDR_FLAG

struct AuditedVariant {
	StockShader shader;
	const char* name;
};
// Model index bits are lit=1, HDR=2, glow=4, fog=8. All are diffuse
// variants; do not use any as a substitute for an untextured model.
constexpr std::array<AuditedVariant, 16> ForwardVariants{{
	{StockShader::ForwardDiffuse, "forward diffuse"},
	{StockShader::ForwardLit, "forward lit diffuse"},
	{StockShader::ForwardDiffuseHdr, "forward diffuse HDR"},
	{StockShader::ForwardLitHdr, "forward lit diffuse HDR"},
	{StockShader::ForwardGlow, "forward diffuse/glow"},
	{StockShader::ForwardLitGlow, "forward lit diffuse/glow"},
	{StockShader::ForwardGlowHdr, "forward diffuse/glow HDR"},
	{StockShader::ForwardLitGlowHdr, "forward lit diffuse/glow HDR"},
	{StockShader::ForwardDiffuseFog, "forward diffuse fog"},
	{StockShader::ForwardLitFog, "forward lit diffuse fog"},
	{StockShader::ForwardDiffuseHdrFog, "forward diffuse HDR fog"},
	{StockShader::ForwardLitHdrFog, "forward lit diffuse HDR fog"},
	{StockShader::ForwardGlowFog, "forward diffuse/glow fog"},
	{StockShader::ForwardLitGlowFog, "forward lit diffuse/glow fog"},
	{StockShader::ForwardGlowHdrFog, "forward diffuse/glow HDR fog"},
	{StockShader::ForwardLitGlowHdrFog, "forward lit diffuse/glow HDR fog"},
}};
constexpr AuditedVariant DefaultMaterial{StockShader::DefaultMaterial, "default material"};
constexpr AuditedVariant ToneMap{StockShader::ToneMap, "SDR tone map"};
constexpr AuditedVariant SceneCopy{StockShader::SceneCopy, "scene copy"};
constexpr AuditedVariant Gamma{StockShader::Gamma, "SDR gamma"};
constexpr AuditedVariant BatchedSprites{StockShader::BatchedSprites, "batched color sprites"};
constexpr AuditedVariant RocketUI{StockShader::RocketUI, "Rocket UI"};
constexpr AuditedVariant NanoVG{StockShader::NanoVG, "NanoVG edge anti-alias"};
constexpr AuditedVariant MovieYuv{StockShader::MovieYuv, "movie YUV"};
constexpr AuditedVariant DirectLens{StockShader::AlcubierreDirect, "private Alcubierre direct lens"};
constexpr AuditedVariant OrdinaryDistortion{StockShader::OrdinaryDistortion, "private ordinary distortion"};
constexpr AuditedVariant SoftParticle{StockShader::SoftParticle, "private soft particle"};
constexpr std::array<AuditedVariant, 4> HullVariants{{
	{StockShader::ForwardDiffuseHdrHull, "private HDR hull diffuse"},
	{StockShader::ForwardLitHdrHull, "private HDR lit hull diffuse"},
	{StockShader::ForwardGlowHdrHull, "private HDR hull diffuse/glow"},
	{StockShader::ForwardLitGlowHdrHull, "private HDR lit hull diffuse/glow"},
}};
constexpr AuditedVariant DeferredDiffuse{StockShader::DeferredDiffuseHdr, "private deferred diffuse model"};
constexpr AuditedVariant DeferredBatched{StockShader::DeferredDiffuseHdrBatched, "private deferred batched model"};
constexpr AuditedVariant DeferredNormalSpec{StockShader::DeferredDiffuseHdrNormalSpec, "private deferred normal/spec model"};
constexpr AuditedVariant DeferredNormalSpecAmbient{StockShader::DeferredDiffuseHdrNormalSpecAmbient, "private deferred AO model"};
constexpr AuditedVariant DeferredCone{StockShader::DeferredCone, "private deferred cone"};
constexpr AuditedVariant DeferredTube{StockShader::DeferredTube, "private deferred tube"};
constexpr AuditedVariant DeferredGlow{StockShader::DeferredDiffuseHdrNormalSpecAmbientGlow, "private deferred glow model"};
constexpr AuditedVariant DeferredUnlit{StockShader::DeferredDiffuseHdrUnlit, "private deferred unlit model"};
constexpr AuditedVariant LensMap{StockShader::AlcubierreLensMap, "private adaptive map"};
constexpr AuditedVariant LensResolve{StockShader::AlcubierreLensResolve, "private adaptive resolve"};
constexpr AuditedVariant LensEntryMap{StockShader::AlcubierreEntryMap, "private adaptive entry-depth"};
constexpr AuditedVariant BatchedEntryLayer{StockShader::BatchedSpritesLayer, "private entry-layer sprites"};
constexpr AuditedVariant DeferredAmbient{StockShader::DeferredAmbient, "private deferred ambient"};
constexpr AuditedVariant DeferredPoint{StockShader::DeferredPoint, "private deferred point"};
constexpr AuditedVariant DeferredDirectional{StockShader::DeferredDirectional, "private deferred directional"};

struct ShaderOptions {
	bool directLens;
	bool ordinaryDistortion;
	bool softParticles;
	bool hdrHull;
	bool deferred;
	bool deferredPoint;
	bool deferredDirectional;
	bool deferredCone;
	bool deferredTube;
	bool adaptiveLens;
	bool adaptiveExactEntry;
};

bool hasAuditedPair(StockShader shader)
{
	const auto pair = embeddedStockShader(shader);
	const auto valid = [](const D3D12_SHADER_BYTECODE& code) {
		return code.pShaderBytecode && code.BytecodeLength >= 4 &&
			std::memcmp(code.pShaderBytecode, "DXBC", 4) == 0;
	};
	return valid(pair.vertex) && valid(pair.pixel);
}

void requireAuditedPack(const ShaderOptions& options)
{
	const auto require = [](const AuditedVariant& variant) {
		if (!hasAuditedPair(variant.shader)) {
			throw std::runtime_error(std::string("D3D12 development startup missing audited DXIL pair: ") +
				variant.name);
		}
	};
	for (const auto variant : {DefaultMaterial, ToneMap, SceneCopy, Gamma, BatchedSprites, RocketUI, NanoVG, MovieYuv}) {
		require(variant);
	}
	for (const auto& variant : ForwardVariants) {
		require(variant);
	}
	if (options.directLens) {
		require(DirectLens);
	}
	if (options.adaptiveLens) {
		require(LensMap);
		require(LensResolve);
	}
	if (options.adaptiveExactEntry) {
		require(LensEntryMap);
		require(BatchedEntryLayer);
	}
	if (options.hdrHull) {
		for (const auto& variant : HullVariants) {
			require(variant);
		}
	}
	if (options.ordinaryDistortion) {
		require(OrdinaryDistortion);
	}
	if (options.softParticles) {
		require(SoftParticle);
	}
	if (options.deferred) {
		for (const auto variant : {DeferredDiffuse, DeferredBatched, DeferredNormalSpec, DeferredNormalSpecAmbient,
			DeferredGlow, DeferredAmbient, DeferredUnlit}) {
			require(variant);
		}
		if (options.deferredPoint || options.deferredCone || options.deferredTube) {
			require(DeferredPoint);
			require(DeferredCone);
			require(DeferredTube);
		}
		if (options.deferredDirectional) {
			require(DeferredDirectional);
		}
	}
}

std::optional<StockShader> warmupVariant(shader_type type, unsigned flags, const ShaderOptions& options)
{
	switch (type) {
	case SDR_TYPE_DEFAULT_MATERIAL:
		return flags == 0 ? std::optional{DefaultMaterial.shader} : std::nullopt;
	case SDR_TYPE_POST_PROCESS_TONEMAPPING:
		return flags == 0 ? std::optional{ToneMap.shader} : std::nullopt;
	case SDR_TYPE_COPY:
		return flags == 0 ? std::optional{SceneCopy.shader} : std::nullopt;
	case SDR_TYPE_GAMMA_BLIT:
		return flags == 0 ? std::optional{Gamma.shader} : std::nullopt;
	case SDR_TYPE_BATCHED_BITMAP:
		if (options.adaptiveExactEntry && flags == SDR_FLAG_EFFECT_LAYERING) {
			return BatchedEntryLayer.shader;
		}
		return flags == 0 ? std::optional{BatchedSprites.shader} : std::nullopt;
	case SDR_TYPE_ROCKET_UI:
		return flags == 0 ? std::optional{RocketUI.shader} : std::nullopt;
	case SDR_TYPE_NANOVG:
		return flags == SDR_FLAG_NANOVG_EDGE_AA ? std::optional{NanoVG.shader} : std::nullopt;
	case SDR_TYPE_VIDEO_PROCESS:
		return flags == 0 ? std::optional{MovieYuv.shader} : std::nullopt;
	case SDR_TYPE_EFFECT_PARTICLE:
		return options.softParticles && flags == 0 ? std::optional{SoftParticle.shader} : std::nullopt;
	case SDR_TYPE_EFFECT_DISTORTION:
		if (options.ordinaryDistortion && flags == 0) {
			return OrdinaryDistortion.shader;
		}
		return options.directLens && flags == SDR_FLAG_DISTORT_ALCUBIERRE ?
			std::optional{DirectLens.shader} : std::nullopt;
	case SDR_TYPE_MODEL: {
		if (flags & MODEL_SDR_FLAG_DEFERRED) {
			if (!options.deferred) {
				return std::nullopt;
			}
			constexpr unsigned deferred = MODEL_SDR_FLAG_DEFERRED | MODEL_SDR_FLAG_DIFFUSE |
				MODEL_SDR_FLAG_HDR | MODEL_SDR_FLAG_LIGHT;
			switch (flags) {
			case deferred & ~MODEL_SDR_FLAG_LIGHT: return DeferredUnlit.shader;
			case deferred: return DeferredDiffuse.shader;
			case deferred | MODEL_SDR_FLAG_TRANSFORM: return DeferredBatched.shader;
			case deferred | MODEL_SDR_FLAG_NORMAL | MODEL_SDR_FLAG_SPEC: return DeferredNormalSpec.shader;
			case deferred | MODEL_SDR_FLAG_NORMAL | MODEL_SDR_FLAG_SPEC | MODEL_SDR_FLAG_AMBIENT:
				return DeferredNormalSpecAmbient.shader;
			case deferred | MODEL_SDR_FLAG_NORMAL | MODEL_SDR_FLAG_SPEC | MODEL_SDR_FLAG_AMBIENT | MODEL_SDR_FLAG_GLOW:
				return DeferredGlow.shader;
			default: return std::nullopt;
			}
		}
		if (flags & MODEL_SDR_FLAG_HULL_OPTICS) {
			constexpr unsigned needed = MODEL_SDR_FLAG_HULL_OPTICS | MODEL_SDR_FLAG_DIFFUSE | MODEL_SDR_FLAG_HDR;
			constexpr unsigned allowed = needed | MODEL_SDR_FLAG_LIGHT | MODEL_SDR_FLAG_GLOW;
			if (!options.hdrHull || (flags & needed) != needed || (flags & ~allowed)) {
				return std::nullopt;
			}
			const unsigned index = (flags & MODEL_SDR_FLAG_LIGHT ? 1u : 0u) |
				(flags & MODEL_SDR_FLAG_GLOW ? 2u : 0u);
			return HullVariants[index].shader;
		}
		constexpr unsigned supported = MODEL_SDR_FLAG_DIFFUSE | MODEL_SDR_FLAG_LIGHT |
			MODEL_SDR_FLAG_HDR | MODEL_SDR_FLAG_GLOW | MODEL_SDR_FLAG_FOG;
		if (!(flags & MODEL_SDR_FLAG_DIFFUSE) || (flags & ~supported)) {
			return std::nullopt;
		}
		const unsigned index = (flags & MODEL_SDR_FLAG_LIGHT ? 1u : 0u) |
			(flags & MODEL_SDR_FLAG_HDR ? 2u : 0u) | (flags & MODEL_SDR_FLAG_GLOW ? 4u : 0u) |
			(flags & MODEL_SDR_FLAG_FOG ? 8u : 0u);
		return ForwardVariants[index].shader;
	}
	default:
		return std::nullopt;
	}
}

int maybeWarmStockShader(shader_type type, unsigned flags, const ShaderOptions& options)
{
	const auto kind = warmupVariant(type, flags, options);
	// This ID names an exact embedded pair, not an eagerly created D3D12
	// PSO. PSOs still depend on input layout, blend/depth, and target format.
	return kind && hasAuditedPair(*kind) ? static_cast<int>(*kind) : -1;
}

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
	const ShaderOptions shaders{options.directLens, options.ordinaryDistortion, options.softParticles,
		options.directLens && static_cast<bool>(options.toneMapping), options.deferredAmbient.has_value(),
		options.stockSceneDeferredLights || static_cast<bool>(options.deferredPointLights),
		options.stockSceneDeferredLights || static_cast<bool>(options.deferredDirectionalLights),
		static_cast<bool>(options.deferredConeLights), static_cast<bool>(options.deferredTubeLights),
		options.adaptiveLensMapDivisor > 0, options.adaptiveExactEntry};
	if (options.stockSceneDeferredLights && (options.deferredPointLights || options.deferredDirectionalLights ||
		options.deferredConeLights || options.deferredTubeLights)) {
		throw std::invalid_argument("Private DX12 stock lights cannot mix with fixture light providers");
	}
	if (shaders.adaptiveExactEntry && !shaders.adaptiveLens) {
		throw std::invalid_argument("Private DX12 exact lens entry requires an adaptive map");
	}
	if (shaders.adaptiveLens && (!shaders.directLens || options.adaptiveLensMapDivisor > 16)) {
		throw std::invalid_argument("Private DX12 adaptive lens requires the direct path and a valid divisor");
	}
	if (shaders.deferred && !options.toneMapping) {
		throw std::invalid_argument("Private DX12 deferred lighting requires an HDR scene provider");
	}
	if (shaders.deferred && (!std::isfinite(options.deferredAmbient->xyz.x) ||
		!std::isfinite(options.deferredAmbient->xyz.y) || !std::isfinite(options.deferredAmbient->xyz.z))) {
		throw std::invalid_argument("Private DX12 deferred lighting requires finite ambient color");
	}
	if (!shaders.deferred && (shaders.deferredPoint || shaders.deferredDirectional || shaders.deferredCone || shaders.deferredTube)) {
		throw std::invalid_argument("Private DX12 light providers require the deferred geometry and ambient path");
	}
	requireAuditedPack(shaders);
	_viewport = platform.createDirect3D12DevelopmentViewport(props);
	if (!_viewport || !_viewport->toSDLWindow()) {
		throw std::runtime_error("Could not create a Windows D3D12 development viewport");
	}
	_bridge = std::make_unique<EngineFrameBridge>(_viewport->toSDLWindow(), gr_screen, std::move(options));
	_restoreDispatch = [set = gr_screen.gf_set_clip, reset = gr_screen.gf_reset_clip,
			property = gr_screen.gf_get_property, capable = gr_screen.gf_is_capable,
			warmup = gr_screen.gf_maybe_create_shader, coordinates = clipValues(ClipCoordinates), measures = clipValues(ClipMeasures)]() mutable noexcept {
		gr_screen.gf_set_clip = std::move(set);
		gr_screen.gf_reset_clip = std::move(reset);
		gr_screen.gf_get_property = std::move(property);
		gr_screen.gf_is_capable = std::move(capable);
		gr_screen.gf_maybe_create_shader = std::move(warmup);
		restoreClipValues(coordinates, ClipCoordinates);
		restoreClipValues(measures, ClipMeasures);
	};
	if (!os::registerBorrowedMainViewport(*_viewport)) {
		throw std::logic_error("Could not register the D3D12 development main viewport");
	}
	bool initializingBitmaps = false;
	bool initializedUniforms = false;
	bool initializedModelHeaps = false;
	bool initializingPaths = false;
	try {
		gr_screen.gf_set_clip = setClip;
		gr_screen.gf_reset_clip = resetClip;
		gr_screen.gf_get_property = getProperty;
		gr_screen.gf_is_capable = hasCapability;
		gr_screen.gf_maybe_create_shader = [shaders](shader_type type, unsigned flags) {
			return maybeWarmStockShader(type, flags, shaders);
		};
		gr_screen.gf_reset_clip();
		initializingBitmaps = true;
		bm_init();
		installSharedGeometryHooks();
		initializeDevelopmentUniforms();
		initializedUniforms = true;
		initializeDevelopmentModelHeaps();
		initializedModelHeaps = true;
		if (paths::PathRenderer::instance()) {
			throw std::logic_error("Private DX12 startup cannot replace a live path renderer");
		}
		initializingPaths = true;
		if (!paths::PathRenderer::init() || !paths::PathRenderer::instance() ||
			!paths::PathRenderer::instance()->ready()) {
			throw std::runtime_error("Private DX12 startup could not start the stock path renderer");
		}
		batching_begin_private_renderer();
	} catch (...) {
		if (initializingPaths) {
			paths::PathRenderer::shutdown();
		}
		if (initializedModelHeaps) {
			releaseDevelopmentModelHeaps();
		}
		if (initializedUniforms) {
			releaseDevelopmentUniforms();
		}
		releaseSharedGeometryHooks();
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
	batching_end_private_renderer();
	paths::PathRenderer::shutdown();
	releaseDevelopmentModelHeaps();
	releaseDevelopmentUniforms();
	releaseSharedGeometryHooks();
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


void EngineStartup::installSharedGeometryHooks()
{
	_restoreGeometry = [lineWidth = gr_screen.gf_set_line_width, sphere = gr_screen.gf_sphere,
			oldWidth = gr_screen.line_width, oldLuaWidth = gr_lua_screen.line_width]() mutable noexcept {
		gr_screen.gf_set_line_width = std::move(lineWidth);
		gr_screen.gf_sphere = std::move(sphere);
		gr_screen.line_width = oldWidth;
		gr_lua_screen.line_width = oldLuaWidth;
	};
	// NanoVG reads the shared width at path creation; this is not a claim of
	// wide hardware 3D line support. Mirror OpenGL's per-Lua-context value.
	gr_screen.gf_set_line_width = [](float width) {
		if (!std::isfinite(width) || width <= 0.0f) {
			throw std::invalid_argument("Invalid D3D12 shared line width");
		}
		if (gr_lua_context_active()) {
			gr_lua_screen.line_width = width;
		} else {
			gr_screen.line_width = width;
		}
	};
	gr_screen.gf_sphere = [this](material* state, float /* ignored by legacy backends too */) {
		drawStockSphere(state);
	};
}

void EngineStartup::releaseSharedGeometryHooks() noexcept
{
	if (_sphereBuffer.isValid()) {
		try {
			// The BufferStore retains submitted storage through the frame
			// fence even after the logical handle is deleted.
			gr_delete_buffer(_sphereBuffer);
		} catch (...) {
			// Bridge destruction also owns the store after an error.
		}
		_sphereBuffer = {};
	}
	if (_restoreGeometry) {
		_restoreGeometry();
		_restoreGeometry = {};
	}
}

void EngineStartup::drawStockSphere(material* state)
{
	if (!state) {
		throw std::invalid_argument("D3D12 stock sphere requires a material");
	}
	if (!_sphereBuffer.isValid()) {
		// Same topology/ordering as the other backends. Expand indices
		// once into the existing nonindexed native default material path.
		// Like the stock backends, use the shared transform without extra scale.
		const auto mesh = graphics::util::generate_sphere_mesh(16, 16);
		SCP_vector<float> expanded;
		expanded.reserve(mesh.indices.size() * 3);
		for (const auto index : mesh.indices) {
			const auto first = static_cast<std::size_t>(index) * 3;
			expanded.push_back(mesh.vertices.at(first));
			expanded.push_back(mesh.vertices.at(first + 1));
			expanded.push_back(mesh.vertices.at(first + 2));
		}
		if (!_sphereLayout.get_num_vertex_components()) {
			_sphereLayout.add_vertex_component(vertex_format_data::POSITION3, sizeof(float) * 3, 0);
		}
		const auto buffer = gr_create_buffer(BufferType::Vertex, BufferUsageHint::Static);
		if (!buffer.isValid()) {
			throw std::runtime_error("Could not allocate D3D12 stock sphere geometry");
		}
		try {
			gr_update_buffer_data(buffer, expanded.size() * sizeof(float), expanded.data());
		} catch (...) {
			gr_delete_buffer(buffer);
			throw;
		}
		_sphereVertexCount = static_cast<int>(mesh.indices.size());
		_sphereBuffer = buffer;
	}
	gr_render_primitives(state, PRIM_TYPE_TRIS, &_sphereLayout, 0, _sphereVertexCount, _sphereBuffer, 0);
}

} // namespace graphics::directx12
