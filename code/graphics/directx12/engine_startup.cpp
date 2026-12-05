#include "engine_startup.h"
#include "deferred_directional_pass.h"
#include "private_compute_pack.h"
#include "private_msaa_pack.h"
#include "shader_pack.h"
#include "stock_smaa.h"

#include "bmpman/bmpman.h"
#include "graphics/grinternal.h"
#include "graphics/render.h"
#include "graphics/shadows.h"
#include "lighting/lighting.h"
#include "mod_table/mod_table.h"
#include "graphics/paths/PathRenderer.h"
#include "graphics/util/primitives.h"
#include "render/batching.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <limits>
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
constexpr AuditedVariant ForwardDynamic{StockShader::ForwardDynamic, "forward dynamic model"};
constexpr AuditedVariant ForwardDynamicBatched{StockShader::ForwardDynamicBatched, "forward dynamic batched model"};
constexpr AuditedVariant ForwardDynamicHull{StockShader::ForwardDynamicHull, "forward dynamic HDR hull"};
constexpr AuditedVariant ForwardDynamicBatchedHull{StockShader::ForwardDynamicBatchedHull, "forward dynamic batched HDR hull"};
constexpr AuditedVariant DeferredDynamic{StockShader::DeferredDynamic, "deferred dynamic model"};
constexpr AuditedVariant DeferredDynamicBatched{StockShader::DeferredDynamicBatched, "deferred dynamic batched model"};
constexpr AuditedVariant SoftParticleLayer{StockShader::SoftParticleLayer, "entry-layer soft particle"};
constexpr AuditedVariant ThrusterDistortion{StockShader::ThrusterDistortion, "stock thruster distortion"};
constexpr AuditedVariant TablePostEffects{StockShader::TablePostEffects, "stock table post effects"};
constexpr AuditedVariant StockLightshafts{StockShader::StockLightshafts, "stock lightshafts"};
constexpr AuditedVariant ShieldImpact{StockShader::ShieldImpact, "stock shield impact"};
constexpr std::array<AuditedVariant, 5> FxaaVariants{{
	{StockShader::FxaaLuma, "stock FXAA luma"},
	{StockShader::FxaaLumaHdr, "stock HDR FXAA detection"},
	{StockShader::FxaaLow, "stock FXAA low"},
	{StockShader::FxaaMedium, "stock FXAA medium"},
	{StockShader::FxaaHigh, "stock FXAA high"},
}};
constexpr std::array<AuditedVariant, 4> BloomVariants{{
	{StockShader::BloomBright, "stock bloom bright"},
	{StockShader::BloomHorizontal, "stock bloom horizontal blur"},
	{StockShader::BloomVertical, "stock bloom vertical blur"},
	{StockShader::BloomComposite, "stock bloom composite"},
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
constexpr AuditedVariant DeferredSceneFog{StockShader::DeferredSceneFog, "stock deferred scene fog"};
constexpr AuditedVariant DecalDerivatives{StockShader::DecalDerivatives, "stock projected decal without normal map"};
constexpr AuditedVariant DecalSceneNormal{StockShader::DecalSceneNormal, "stock projected decal with normal map"};
constexpr AuditedVariant ShadowCaster{StockShader::ShadowCaster, "stock shadow cascade caster"};
constexpr AuditedVariant ForwardCsm{StockShader::ForwardDynamicCsm, "stock forward raster CSM"};
constexpr AuditedVariant ForwardCsmBatched{StockShader::ForwardDynamicCsmBatched, "stock forward batched raster CSM"};
constexpr AuditedVariant DeferredCsm{StockShader::DeferredDirectionalCsm, "stock deferred directional raster CSM"};
constexpr AuditedVariant Irradiance{StockShader::Irradiance, "stock environment irradiance"};
constexpr AuditedVariant EnvironmentAmbient{StockShader::DeferredAmbientEnvironment, "stock environment ambient resolve"};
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
	bool fxaa;
	bool bloom;
	bool tablePostEffects;
	bool volumetricNebula;
	bool shadowCaster;
	bool forwardCsm;
	bool deferredCsm;
	bool environment;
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
	for (const auto variant : {DefaultMaterial, ToneMap, SceneCopy, Gamma, BatchedSprites, RocketUI, NanoVG, MovieYuv, ShieldImpact, ForwardDynamic, ForwardDynamicBatched}) {
		require(variant);
	}
	for (const auto& variant : ForwardVariants) {
		require(variant);
	}
	if (options.directLens) {
		require(DirectLens);
	}
	if (options.fxaa) {
		for (const auto& variant : FxaaVariants) {
			require(variant);
		}
	}
	if (options.tablePostEffects) {
		require(TablePostEffects);
		require(StockLightshafts);
	}
	if (options.shadowCaster) {
		require(ShadowCaster);
	}
	if (options.forwardCsm) {
		require(ForwardCsm);
		require(ForwardCsmBatched);
	}
	if (options.deferredCsm) {
		require(DeferredCsm);
	}
	if (options.environment) {
		require(Irradiance);
		require(EnvironmentAmbient);
	}
	if (options.bloom) {
		for (const auto& variant : BloomVariants) {
			require(variant);
		}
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
		require(ForwardDynamicHull);
		require(ForwardDynamicBatchedHull);
		for (const auto& variant : HullVariants) {
			require(variant);
		}
	}
	if (options.ordinaryDistortion) {
		require(OrdinaryDistortion);
		require(ThrusterDistortion);
	}
	if (options.softParticles) {
		require(SoftParticle);
		if (options.adaptiveExactEntry) {
			require(SoftParticleLayer);
		}
	}
	if (options.deferred) {
		for (const auto variant : {DeferredDiffuse, DeferredBatched, DeferredNormalSpec, DeferredNormalSpecAmbient,
			DeferredGlow, DeferredAmbient, DeferredUnlit, DeferredDynamic, DeferredDynamicBatched, DeferredSceneFog,
			DecalDerivatives, DecalSceneNormal}) {
			require(variant);
		}
		if (options.volumetricNebula) {
			for (const auto variant : {StockShader::VolumetricPlain, StockShader::VolumetricEdge,
				StockShader::VolumetricNoise, StockShader::VolumetricEdgeNoise}) {
				require({variant, "stock volumetric nebula"});
			}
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
	case SDR_TYPE_VOLUMETRIC_FOG: {
		constexpr unsigned edge = SDR_FLAG_VOLUMETRICS_DO_EDGE_SMOOTHING;
		constexpr unsigned noise = SDR_FLAG_VOLUMETRICS_NOISE;
		if (!options.deferred || !options.volumetricNebula || (flags & ~(edge | noise))) {
			return std::nullopt;
		}
		constexpr std::array variants{StockShader::VolumetricPlain, StockShader::VolumetricEdge,
			StockShader::VolumetricNoise, StockShader::VolumetricEdgeNoise};
		return variants[(flags & edge ? 1u : 0u) | (flags & noise ? 2u : 0u)];
	}
	case SDR_TYPE_SHADOW_MAP_GEN:
		return options.shadowCaster && (flags == 0 || flags == SDR_FLAG_SHADOW_FALLBACK) ?
			std::optional{ShadowCaster.shader} : std::nullopt;
	case SDR_TYPE_SCENE_FOG:
		return options.deferred && flags == 0 ? std::optional{DeferredSceneFog.shader} : std::nullopt;
	case SDR_TYPE_DECAL:
		if (!options.deferred) {
			return std::nullopt;
		}
		if (flags == 0) {
			return DecalDerivatives.shader;
		}
		return flags == SDR_FLAG_DECAL_USE_NORMAL_MAP ? std::optional{DecalSceneNormal.shader} : std::nullopt;
	case SDR_TYPE_SHIELD_DECAL:
		return flags == 0 ? std::optional{ShieldImpact.shader} : std::nullopt;
	case SDR_TYPE_EFFECT_PARTICLE:
		if (options.softParticles && options.adaptiveExactEntry && flags == SDR_FLAG_EFFECT_LAYERING) {
			return SoftParticleLayer.shader;
		}
		return options.softParticles && flags == 0 ? std::optional{SoftParticle.shader} : std::nullopt;
	case SDR_TYPE_EFFECT_DISTORTION:
		if (options.ordinaryDistortion && flags == 0) {
			return OrdinaryDistortion.shader;
		}
		return options.directLens && flags == SDR_FLAG_DISTORT_ALCUBIERRE ?
			std::optional{DirectLens.shader} : std::nullopt;
	case SDR_TYPE_MODEL: {
		constexpr unsigned mapped = MODEL_SDR_FLAG_SPEC | MODEL_SDR_FLAG_NORMAL | MODEL_SDR_FLAG_AMBIENT |
			MODEL_SDR_FLAG_MISC | MODEL_SDR_FLAG_TEAMCOLOR | MODEL_SDR_FLAG_THRUSTER | MODEL_SDR_FLAG_ALPHA_MULT;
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
			default: {
				constexpr unsigned required = MODEL_SDR_FLAG_DEFERRED | MODEL_SDR_FLAG_HDR;
				constexpr unsigned allowed = deferred | mapped | MODEL_SDR_FLAG_GLOW | MODEL_SDR_FLAG_TRANSFORM;
				if ((flags & required) != required || (flags & ~allowed)) {
					return std::nullopt;
				}
				return flags & MODEL_SDR_FLAG_TRANSFORM ? DeferredDynamicBatched.shader : DeferredDynamic.shader;
			}
			}
		}
		constexpr unsigned simple = MODEL_SDR_FLAG_DIFFUSE | MODEL_SDR_FLAG_LIGHT | MODEL_SDR_FLAG_HDR |
			MODEL_SDR_FLAG_GLOW | MODEL_SDR_FLAG_FOG;
		constexpr unsigned supported = simple | mapped | MODEL_SDR_FLAG_TRANSFORM;
		if (flags & MODEL_SDR_FLAG_SHADOWS) {
			if (!options.forwardCsm || (flags & ~(supported | MODEL_SDR_FLAG_SHADOWS))) {
				return std::nullopt;
			}
			return flags & MODEL_SDR_FLAG_TRANSFORM ? ForwardCsmBatched.shader : ForwardCsm.shader;
		}
		if (flags & MODEL_SDR_FLAG_HULL_OPTICS) {
			if (!options.hdrHull || !(flags & MODEL_SDR_FLAG_HDR) ||
				(flags & ~(supported | MODEL_SDR_FLAG_HULL_OPTICS))) {
				return std::nullopt;
			}
			if (flags & MODEL_SDR_FLAG_TRANSFORM) {
				return ForwardDynamicBatchedHull.shader;
			}
			if (!(flags & MODEL_SDR_FLAG_DIFFUSE) || (flags & (mapped | MODEL_SDR_FLAG_FOG))) {
				return ForwardDynamicHull.shader;
			}
			const unsigned index = (flags & MODEL_SDR_FLAG_LIGHT ? 1u : 0u) |
				(flags & MODEL_SDR_FLAG_GLOW ? 2u : 0u);
			return HullVariants[index].shader;
		}
		if (flags & ~supported) {
			return std::nullopt;
		}
		if (flags & MODEL_SDR_FLAG_TRANSFORM) {
			return ForwardDynamicBatched.shader;
		}
		if (!(flags & MODEL_SDR_FLAG_DIFFUSE) || (flags & mapped)) {
			return ForwardDynamic.shader;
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

// GL/Vulkan replace legacy state at a material bind. Do not use these
// callbacks to override the material's explicit native PSO and sampler.
template <typename Material, typename... Args, typename Track>
auto trackMaterialSet(std::function<void(Material*, Args...)> draw, Track track)
	-> std::function<void(Material*, Args...)>
{
	if (!draw) {
		return {};
	}
	return [draw = std::move(draw), track](Material* mat, Args... args) {
		if (mat) {
			track(*mat);
		}
		draw(mat, std::forward<Args>(args)...);
	};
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
	if (Gr_inited || gr_screen.mode != GraphicsAPI::Default || bmpman_count_bitmaps() >= 0 || os::getMainViewport() ||
		gr_immediate_buffer_handle.isValid()) {
		throw std::logic_error("Cannot start the D3D12 development renderer over an active graphics backend");
	}
	if (gr_screen.max_w <= 0 || gr_screen.max_h <= 0 || gr_screen.rendering_to_texture != -1 ||
		(gr_screen.custom_size && (gr_screen.max_w_unscaled <= 0 || gr_screen.max_h_unscaled <= 0))) {
		throw std::invalid_argument("D3D12 development startup requires bootstrapped onscreen size and scale");
	}
	if (!props.width || !props.height || !props.display || props.enable_opengl || props.enable_vulkan) {
		throw std::invalid_argument("D3D12 development startup requires a sized native viewport and a display");
	}
	if (options.privateSmaaDesktopRequest && (!options.stockDesktopProfile || !options.privateSmaa)) {
		throw std::invalid_argument("Private DX12 SMAA desktop selection needs an explicit valid validation configuration");
	}
	if (options.privateSmaa) {
		if ((options.stockDesktopProfile && !options.privateSmaaDesktopRequest) || options.antiAliasing) {
			throw std::invalid_argument("Private DX12 SMAA is exclusive validation, not a normal desktop AA setting");
		}
		if (!privateSmaaShaders(*options.privateSmaa)) {
			throw std::invalid_argument("Private DX12 SMAA requires FSO_D3D12_EMBED_PRIVATE_SMAA and audited stock shaders");
		}
		if (!stockSmaaLookupAssetsValid()) {
			throw std::invalid_argument("Private DX12 SMAA refuses modified stock area/search lookup textures");
		}
	}
	if (options.stockDesktopProfile && options.privateDirectionalRayVisibility) {
		const auto audited = embeddedPrivateCompute(PrivateComputeShader::DirectionalRayVisibility);
		const auto request = *options.privateDirectionalRayVisibility;
		if (!audited.pShaderBytecode || !audited.BytecodeLength || request.pShaderBytecode != audited.pShaderBytecode ||
			request.BytecodeLength != audited.BytecodeLength || options.warp || !options.stockSceneDeferredLights ||
			!light_deferred_enabled() || !options.stockShadowCaster || !options.stockForwardCsm ||
			options.stockDeferredDirectionalCsm || Shadow_quality == ShadowQuality::Disabled ||
			Shadow_render_method != ShadowRenderMethod::ShadowMap) {
			throw std::invalid_argument("Private DX12 directional ray shadows need the audited hardware stock deferred profile and only replace its deferred sun.");
		}
	}
	if (options.stockDesktopProfile && options.privatePointRayVisibility) {
		const auto audited = embeddedPrivateCompute(PrivateComputeShader::PointRayVisibility);
		const auto request = *options.privatePointRayVisibility;
		if (!options.privateDirectionalRayVisibility || !audited.pShaderBytecode || !audited.BytecodeLength ||
			request.pShaderBytecode != audited.pShaderBytecode || request.BytecodeLength != audited.BytecodeLength ||
			Max_rt_shadow_local_lights <= 0) {
			throw std::invalid_argument("Private DX12 point ray shadows need the audited point shader, prepared sun path and positive local light budget.");
		}
	}
	if (options.stockDesktopProfile && options.privateRayAmbient) {
		const auto audited = embeddedPrivateCompute(PrivateComputeShader::AmbientRayOcclusion);
		const auto& request = *options.privateRayAmbient;
		if (!options.stockSceneDeferredLights || !light_deferred_enabled() || options.warp ||
			!audited.pShaderBytecode || !audited.BytecodeLength || request.shader.pShaderBytecode != audited.pShaderBytecode || request.shader.BytecodeLength != audited.BytecodeLength ||
			request.samples < 1 || request.samples > 16) {
			throw std::invalid_argument("Private DX12 ambient occlusion needs the audited DXR profile and one to sixteen samples.");
		}
	}
	if (options.stockDesktopProfile && options.privateStockMsaa) {
		const auto request = *options.privateStockMsaa;
		const auto audited = embeddedPrivateMsaa(request.samples);
		if (!audited || request.vertex.pShaderBytecode != audited->vertex.pShaderBytecode ||
			request.vertex.BytecodeLength != audited->vertex.BytecodeLength ||
			request.pixel.pShaderBytecode != audited->pixel.pShaderBytecode ||
			request.pixel.BytecodeLength != audited->pixel.BytecodeLength) {
			throw std::invalid_argument("Private DX12 MSAA requires the exact embedded audited resolve pair.");
		}
	}
	const bool nativeCaster = options.stockShadowCaster;
	if (nativeCaster) {
		const auto count = static_cast<std::int64_t>(Num_shadow_cascades) + Num_cockpit_shadow_cascades;
		if (Num_shadow_cascades <= 0 || Num_cockpit_shadow_cascades < 0 || count > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION ||
			((options.stockDeferredDirectionalCsm || options.stockForwardCsm) && count > DeferredDirectionalShadow::MaxCascades) ||
			static_cast<std::size_t>(count) != Shadow_distances.size() ||
			static_cast<std::size_t>(count) != Shadow_smoothness_factor.size()) {
			throw std::invalid_argument("Private stock CSM needs a supported configured cascade set");
		}
		if (shadow_cascade_params_initialized()) {
			throw std::logic_error("Private native startup cannot replace active cascade parameters");
		}
	}
	const ShaderOptions shaders{options.directLens, options.ordinaryDistortion, options.softParticles,
		options.directLens && static_cast<bool>(options.toneMapping), options.deferredAmbient.has_value(),
		options.stockSceneDeferredLights || static_cast<bool>(options.deferredPointLights),
		options.stockSceneDeferredLights || static_cast<bool>(options.deferredDirectionalLights),
		static_cast<bool>(options.deferredConeLights), static_cast<bool>(options.deferredTubeLights),
		options.adaptiveLensMapDivisor > 0, options.adaptiveExactEntry, static_cast<bool>(options.antiAliasing),
		static_cast<bool>(options.bloomIntensity), options.tablePostEffects, options.stockVolumetricNebula,
		options.stockShadowCaster, options.stockForwardCsm, options.stockDeferredDirectionalCsm, options.stockEnvironmentLighting};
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
	if (shaders.volumetricNebula && !shaders.deferred) {
		throw std::invalid_argument("Private DX12 stock volumetric nebula requires deferred lighting");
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
			warmup = gr_screen.gf_maybe_create_shader, refresh = gr_screen.gf_recompile_all_shaders,
			coordinates = clipValues(ClipCoordinates), measures = clipValues(ClipMeasures)]() mutable noexcept {
		gr_screen.gf_set_clip = std::move(set);
		gr_screen.gf_reset_clip = std::move(reset);
		gr_screen.gf_get_property = std::move(property);
		gr_screen.gf_is_capable = std::move(capable);
		gr_screen.gf_maybe_create_shader = std::move(warmup);
		gr_screen.gf_recompile_all_shaders = std::move(refresh);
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
		gr_screen.gf_is_capable = [this](gr_capability capability) {
			// Do not opt into incomplete gameplay features based on hardware support.
			return (capability == gr_capability::CAPABILITY_TIMESTAMP_QUERY && _bridge->hasTimestamps()) ||
				(capability == gr_capability::CAPABILITY_SOFT_PARTICLES && _bridge->hasSoftParticles()) ||
				(capability == gr_capability::CAPABILITY_DEFERRED_LIGHTING && light_deferred_enabled() &&
					_bridge->hasDesktopDeferredLighting()) ||
				(capability == gr_capability::CAPABILITY_DISTORTION && _bridge->hasDesktopDistortion()) ||
				(capability == gr_capability::CAPABILITY_S3TC && _bridge->hasDesktopS3tc()) ||
				(capability == gr_capability::CAPABILITY_BPTC && _bridge->hasDesktopBptc()) ||
				(capability == gr_capability::CAPABILITY_SHADOWS && _bridge->hasDesktopShadows());
		};
		gr_screen.gf_maybe_create_shader = [shaders](shader_type type, unsigned flags) {
			return maybeWarmStockShader(type, flags, shaders);
		};
		gr_screen.gf_recompile_all_shaders = [shaders](const std::function<void(std::size_t, std::size_t)>& progress) {
			// On DX12 this request revalidates the immutable embedded pack;
			// there is no on-disk shader compiler or silent replacement.
			requireAuditedPack(shaders);
			if (progress) {
				progress(0, 1); // Stock menu treats current as the zero-based completed item.
			}
		};
		gr_screen.gf_reset_clip();
		initializingBitmaps = true;
		bm_init();
		installSharedGeometryHooks();
		installLegacyDrawState();
		initializeDevelopmentUniforms();
		initializedUniforms = true;
		if (nativeCaster) {
			_ownsShadowParams = true;
			shadow_cascade_params_init(); // Stock computes CPU frusta before beginning the first draw pass.
			if (!shadow_cascade_params_initialized()) {
				throw std::runtime_error("Private native startup could not allocate shadow cascade uniforms");
			}
		}
		initializeDevelopmentModelHeaps();
		initializedModelHeaps = true;
		if (paths::PathRenderer::instance()) {
			throw std::logic_error("Private DX12 startup cannot replace a live path renderer");
		}
		initializingPaths = true;
		std::function<float()> pathRatio;
		if (_bridge->ownsNativeResolutionHud()) {
			// Before a menu draw the swap chain can still be unacquired.
			// Query the actual drawable when NanoVG begins its own frame.
			pathRatio = [bridge = _bridge.get()] { return bridge->pathPixelRatio(); };
		}
		if (!paths::PathRenderer::init(std::move(pathRatio)) || !paths::PathRenderer::instance() ||
			!paths::PathRenderer::instance()->ready()) {
			throw std::runtime_error("Private DX12 startup could not start the stock path renderer");
		}
		batching_begin_private_renderer();
	} catch (...) {
		try { _bridge->discardFrame(); } catch (...) {}
		try { _bridge->drain(); } catch (...) {}
		if (initializingPaths) {
			paths::PathRenderer::shutdown();
		}
		if (initializedModelHeaps) {
			releaseDevelopmentModelHeaps();
		}
		if (_ownsShadowParams) {
			shadow_cascade_params_shutdown();
		}
		if (initializedUniforms) {
			releaseDevelopmentUniforms();
		}
		restoreLegacyDrawState();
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
	try { _bridge->drain(); } catch (...) {}
	batching_end_private_renderer();
	releaseDevelopmentImmediateBuffer();
	paths::PathRenderer::shutdown();
	restoreLegacyDrawState();
	releaseDevelopmentModelHeaps();
	if (_ownsShadowParams) {
		shadow_cascade_params_shutdown();
	}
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

void EngineStartup::installLegacyDrawState()
{
	_restoreLegacyDrawing = [cull = gr_screen.gf_set_cull, fill = gr_screen.gf_set_fill_mode,
			bias = gr_screen.gf_zbias, address = gr_screen.gf_set_texture_addressing, clear = gr_screen.gf_clear_states,
			model = gr_screen.gf_render_model, primitive = gr_screen.gf_render_primitives,
			batched = gr_screen.gf_render_primitives_batched, particle = gr_screen.gf_render_primitives_particle,
			distortion = gr_screen.gf_render_primitives_distortion, shield = gr_screen.gf_render_shield_impact,
			rocket = gr_screen.gf_render_rocket_primitives, nanovg = gr_screen.gf_render_nanovg,
			movie = gr_screen.gf_render_movie]() mutable noexcept {
		gr_screen.gf_set_cull = std::move(cull);
		gr_screen.gf_set_fill_mode = std::move(fill);
		gr_screen.gf_zbias = std::move(bias);
		gr_screen.gf_set_texture_addressing = std::move(address);
		gr_screen.gf_clear_states = std::move(clear);
		gr_screen.gf_render_model = std::move(model);
		gr_screen.gf_render_primitives = std::move(primitive);
		gr_screen.gf_render_primitives_batched = std::move(batched);
		gr_screen.gf_render_primitives_particle = std::move(particle);
		gr_screen.gf_render_primitives_distortion = std::move(distortion);
		gr_screen.gf_render_shield_impact = std::move(shield);
		gr_screen.gf_render_rocket_primitives = std::move(rocket);
		gr_screen.gf_render_nanovg = std::move(nanovg);
		gr_screen.gf_render_movie = std::move(movie);
	};
	gr_screen.gf_set_cull = [this](int mode) {
		return std::exchange(_legacyDrawState.cull, mode != 0) ? 1 : 0;
	};
	gr_screen.gf_set_fill_mode = [this](int mode) {
		_legacyDrawState.fill = mode == GR_FILL_MODE_WIRE ? GR_FILL_MODE_WIRE : GR_FILL_MODE_SOLID;
	};
	gr_screen.gf_zbias = [this](int bias) {
		if (bias == std::numeric_limits<int>::min()) {
			throw std::out_of_range("D3D12 legacy depth bias cannot be safely negated");
		}
		_legacyDrawState.bias = bias;
	};
	gr_screen.gf_set_texture_addressing = [this](int mode) {
		if (mode != TMAP_ADDRESS_WRAP && mode != TMAP_ADDRESS_CLAMP && mode != TMAP_ADDRESS_MIRROR) {
			throw std::invalid_argument("Unknown D3D12 legacy texture addressing");
		}
		_legacyDrawState.addressing = mode;
	};
	gr_screen.gf_clear_states = [this, clear = gr_screen.gf_clear_states] {
		_legacyDrawState = {};
		clear();
	};
	const auto track = [this](const material& value) {
		_legacyDrawState = {value.get_cull_mode(), value.get_fill_mode(), value.get_depth_bias(),
			value.get_texture_addressing()};
	};
	gr_screen.gf_render_model = trackMaterialSet(gr_screen.gf_render_model, track);
	gr_screen.gf_render_primitives = trackMaterialSet(gr_screen.gf_render_primitives, track);
	gr_screen.gf_render_primitives_batched = trackMaterialSet(gr_screen.gf_render_primitives_batched, track);
	gr_screen.gf_render_primitives_particle = trackMaterialSet(gr_screen.gf_render_primitives_particle, track);
	gr_screen.gf_render_primitives_distortion = trackMaterialSet(gr_screen.gf_render_primitives_distortion, track);
	gr_screen.gf_render_shield_impact = trackMaterialSet(gr_screen.gf_render_shield_impact, track);
	gr_screen.gf_render_rocket_primitives = trackMaterialSet(gr_screen.gf_render_rocket_primitives, track);
	gr_screen.gf_render_nanovg = trackMaterialSet(gr_screen.gf_render_nanovg, track);
	gr_screen.gf_render_movie = trackMaterialSet(gr_screen.gf_render_movie, track);
}

void EngineStartup::restoreLegacyDrawState() noexcept
{
	if (_restoreLegacyDrawing) {
		std::exchange(_restoreLegacyDrawing, {})();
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

// Bounded normal-executable entry point, not a renderer selector. VFS and
// initial options are ready; no gameplay or shared gr_close is entered.
int runDevelopmentGameProbe(std::unique_ptr<os::GraphicsOperations> platform, bool warp)
{
	try {
		constexpr unsigned width = 640, height = 480;
		os::ViewPortProperties props{};
		props.width = width;
		props.height = height;
		props.title = "FreeSpace Open Direct3D 12 diagnostic";
		props.display = gr_get_preferred_display();
		EngineFrameBridge::Options options{};
		options.warp = warp;
		options.gamma = [] { return 1.0f; };
		options.vsync = [] { return false; };
		auto startup = EngineStartup::bootstrapGameWindow(std::move(platform), props, std::move(options), width, height);
		struct DesktopUi {
			EngineFrameBridge& bridge;
			std::function<void()> cleanup;
			~DesktopUi()
			{
				try { bridge.discardFrame(); } catch (...) {}
				try { bridge.drain(); } catch (...) {}
				cleanup();
			}
		} desktop{startup->frameBridge(), initializeDevelopmentDesktopUi()};

		if (gr_set_cull(1) != 0 || gr_set_cull(0) != 1) {
			throw std::runtime_error("DX12 diagnostic did not preserve legacy cull state.");
		}
		auto bitmap = bm_load("ChoosePilot");
		if (bitmap < 0) {
			bitmap = bm_load("2_ChoosePilot");
		}
		if (bitmap < 0) {
			throw std::runtime_error("Stock ChoosePilot menu bitmap not found in the game VFS.");
		}
		constexpr std::array<UINT, 2> sample{width / 2, height / 2};
		auto render = [&](int red, int blue, bool draw) {
			gr_setup_frame();
			gr_set_clear_color(red, 0, blue);
			gr_clear();
			if (draw) {
				gr_set_bitmap(bitmap);
				gr_bitmap_uv(0, 0, width, height, 0.0f, 0.0f, 1.0f, 1.0f, GR_RESIZE_NONE);
				gr_set_color(255, 255, 255);
				gr_string(6, 6, "Direct3D 12", GR_RESIZE_NONE);
			}
			std::array<std::uint8_t, 4> pixel{};
			bool presented = false;
			struct RestoreFlip {
				std::function<void()> previous;
				~RestoreFlip() { gr_screen.gf_flip = std::move(previous); }
			} restore{gr_screen.gf_flip};
			gr_screen.gf_flip = [&] { presented = startup->frameBridge().flip(&pixel, sample); };
			// Exercise shared desktop frame retirement without dispatching Lua
			// game scripts. Only the native present adds diagnostic readback.
			gr_flip(false);
			if (!presented) {
				throw std::runtime_error("DX12 diagnostic could not present a frame.");
			}
			return pixel;
		};
		const auto clearBlue = render(0, 255, false);
		const auto clearRed = render(255, 0, false);
		const auto drawnBlue = render(0, 255, true);
		const auto drawnRed = render(255, 0, true);
		if (clearBlue[2] <= 240 || clearBlue[0] >= 15 || clearRed[0] <= 240 || clearRed[2] >= 15 ||
			(std::equal(clearBlue.begin(), clearBlue.begin() + 3, drawnBlue.begin()) &&
				std::equal(clearRed.begin(), clearRed.begin() + 3, drawnRed.begin()))) {
			throw std::runtime_error("DX12 diagnostic readback did not confirm the stock menu bitmap.");
		}
		bm_release(bitmap);
		mprintf(("PASS: DX12 %s, normal game VFS, desktop UI consumers and menu bitmap readback. Not a playthrough.\n",
			warp ? "WARP" : "hardware"));
		std::printf("PASS: DX12 %s, normal game VFS, desktop UI consumers and menu bitmap readback. Not a playthrough.\n",
			warp ? "WARP" : "hardware");
		return 0;
	} catch (const std::exception& e) {
		mprintf(("DX12 development diagnostic failed: %s\n", e.what()));
		std::fprintf(stderr, "DX12 development diagnostic failed: %s\n", e.what());
		return 1;
	}
}

} // namespace graphics::directx12
