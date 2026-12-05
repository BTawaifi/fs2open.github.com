#include "engine_post_effects.h"

#include "cfile/cfile.h"
#include "def_files/def_files.h"
#include "graphics/2d.h"
#include "graphics/grinternal.h"
#include "graphics/post_processing.h"
#include "io/timer.h"
#include "lighting/lighting.h"
#include "math/floating.h"
#include "mod_table/mod_table.h"
#include "render/3d.h"
#include "ship/ship.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string_view>
#include <stdexcept>

#ifdef FSO_D3D12_LOCAL_POST_SHADER
#include "d3d12-local-post.h"
#endif

extern float Sun_spot;
extern int Game_subspace_effect;

namespace graphics::directx12 {
namespace {
using Parameter = PostEffectUniformType;
constexpr int MaxLightshaftSamples = 512;
struct StockEffect { const char* define; Parameter uniform; };
constexpr StockEffect Effects[] = {
	{"FLAG_DISTORT_NOISE", Parameter::NoiseAmount},
	{"FLAG_SATURATION", Parameter::Saturation},
	{"FLAG_BRIGHTNESS", Parameter::Brightness},
	{"FLAG_CONTRAST", Parameter::Contrast},
	{"FLAG_GRAIN", Parameter::FilmGrain},
	{"FLAG_STRIPES", Parameter::TvStripes},
	{"FLAG_CUTOFF", Parameter::Cutoff},
	{"FLAG_DITH", Parameter::Dither},
	{"FLAG_TINT", Parameter::Tint},
};

static_assert(sizeof(generic_data::post_data) == 80 && offsetof(EnginePostEffects::Payload, nativeEffects) == 80 &&
	sizeof(EnginePostEffects::Payload) == 84 && offsetof(generic_data::post_data, tint) == 32 &&
	offsetof(generic_data::post_data, dither) == 44);

struct LightshaftConstants {
	float sun[2];
	float density, weight, falloff, intensity, cockpitIntensity;
	std::int32_t sampleCount;
	std::uint32_t hasCockpit;
};
static_assert(sizeof(LightshaftConstants) == 36 && offsetof(LightshaftConstants, sampleCount) == 28 &&
	offsetof(LightshaftConstants, hasCockpit) == 32);

unsigned effectBit(const post_effect_t& effect)
{
	for (unsigned i = 0; i < std::size(Effects); ++i) {
		if (effect.define_name == Effects[i].define && effect.uniform_type == Effects[i].uniform) {
			return 1u << i;
		}
	}
	throw std::runtime_error("DX12 cannot load a custom post-processing define/uniform: " + effect.name);
}

// A text checkout may turn LF into CRLF without changing the shader.
// Do not ignore other byte differences, including added directives.
bool equalShaderText(std::string_view a, std::string_view b)
{
	const auto nextByte = [](std::string_view& text) {
		if (text.size() > 1 && text[0] == '\r' && text[1] == '\n') {
			text.remove_prefix(1);
		}
		const auto byte = text.front();
		text.remove_prefix(1);
		return byte;
	};
	while (!a.empty() && !b.empty()) {
		if (nextByte(a) != nextByte(b)) {
			return false;
		}
	}
	return a.empty() && b.empty();
}

bool usesCustomShaderSource(const char* filename, std::string_view localSource = {}, bool* useLocal = nullptr)
{
	// Match the stock shader loader's opt-in policy. Finding a file in
	// the VFS does not turn it into an override when that policy is off.
	if (!Enable_external_shaders || !cf_exists_full(filename, CF_TYPE_EFFECTS)) {
		return false;
	}

	const auto stock = defaults_get_file(filename);
	const auto close = [](CFILE* file) { cfclose(file); };
	const std::unique_ptr<CFILE, decltype(close)> file(cfopen(filename, "rb", CF_TYPE_EFFECTS), close);
	if (!file || !stock.data || !stock.size) {
		return true;
	}
	const auto bytes = cfilelength(file.get());
	// Neither known source can grow by more than 2x from CRLF.
	if (bytes <= 0 || static_cast<std::size_t>(bytes) > std::max(stock.size, localSource.size()) * 2) {
		return true;
	}
	SCP_string source(static_cast<std::size_t>(bytes), '\0');
	if (cfread(source.data(), 1, bytes, file.get()) != bytes) {
		return true;
	}
	const std::string_view actual(source.data(), source.size());
	if (equalShaderText(actual, {static_cast<const char*>(stock.data), stock.size})) {
		return false;
	}
	if (useLocal && !localSource.empty() && equalShaderText(actual, localSource)) {
		*useLocal = true;
		return false;
	}
	return true;
}

bool finiteRGB(const vec3d& rgb)
{
	return std::isfinite(rgb.xyz.x) && std::isfinite(rgb.xyz.y) && std::isfinite(rgb.xyz.z);
}
} // namespace

EngineLightshafts::EngineLightshafts(ID3D12Device* device, DXGI_FORMAT sdrFormat,
	D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel)
	: _pass(device, sdrFormat, sizeof(LightshaftConstants), vertex, pixel,
		D3D12_SRV_DIMENSION_TEXTURE2D, true, true, true, 1, 1, true)
{
}

void EngineLightshafts::draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const FullscreenPass::Target& target, const FullscreenPass::Source& sceneDepth,
	const FullscreenPass::Source* cockpitDepth, const generic_data::lightshaft_data& stock, int sampleCount) const
{
	const auto validDepth = [](const FullscreenPass::Source& source) {
		if (!source.image || source.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
			source.view.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS || source.view.Texture2D.MipLevels != 1 ||
			source.view.Texture2D.MostDetailedMip != 0 || source.view.Texture2D.PlaneSlice != 0) {
			return false;
		}
		const auto desc = source.image->GetDesc();
		return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Format == DXGI_FORMAT_R24G8_TYPELESS &&
			desc.DepthOrArraySize == 1 && desc.SampleDesc.Count == 1 && desc.MipLevels == 1 &&
			desc.Width != 0 && desc.Height != 0;
	};
	if (!validDepth(sceneDepth) || (cockpitDepth && (!validDepth(*cockpitDepth) ||
		cockpitDepth->image == sceneDepth.image || cockpitDepth->image->GetDesc().Width != sceneDepth.image->GetDesc().Width ||
		cockpitDepth->image->GetDesc().Height != sceneDepth.image->GetDesc().Height)) ||
		sampleCount < 1 || sampleCount > MaxLightshaftSamples || !std::isfinite(stock.sun_pos.x) || !std::isfinite(stock.sun_pos.y) ||
		!std::isfinite(stock.density) || !std::isfinite(stock.weight) || !std::isfinite(stock.falloff) ||
		!std::isfinite(stock.intensity) || !std::isfinite(stock.cp_intensity)) {
		throw std::invalid_argument("Invalid stock lightshaft depth or constants");
	}
	const LightshaftConstants constants{{stock.sun_pos.x, stock.sun_pos.y}, stock.density, stock.weight, stock.falloff,
		stock.intensity, stock.cp_intensity, sampleCount, cockpitDepth ? 1u : 0u};
	// The root layout requires a second SRV; when no cockpit was rendered,
	// bind the valid world view again and suppress all cockpit sampling.
	_pass.draw(list, descriptors, upload, target, sceneDepth, &constants, cockpitDepth ? cockpitDepth : &sceneDepth);
}

EnginePostEffects::EnginePostEffects(bool bloomAvailable, bool lightshaftsAvailable)
	: _lightshaftsAvailable(lightshaftsAvailable)
{
	if (Post_processing_manager) {
		throw std::logic_error("DX12 table effects cannot replace an active post-processing manager");
	}
	std::string_view localSource;
#ifdef FSO_D3D12_LOCAL_POST_SHADER
	localSource = {reinterpret_cast<const char*>(local_post_shader::source), sizeof(local_post_shader::source)};
#endif
	if (usesCustomShaderSource("post-f.sdr", localSource, &_useLocalShader) || usesCustomShaderSource("post-v.sdr") ||
		(_lightshaftsAvailable && usesCustomShaderSource("ls-f.sdr"))) {
		throw std::runtime_error("DX12 table effects require stock shaders or an exactly matching developer-built post-f.sdr");
	}

	_firstShipEffect = Ship_effects.size();
	auto manager = std::make_unique<PostProcessingManager>();
	try {
		if (!manager->parse_table()) {
			throw std::runtime_error("DX12 could not parse the stock-format post-processing table");
		}
		const auto& lightshafts = manager->getLightshaftParams();
		if (_lightshaftsAvailable && (lightshafts.samplenum < 1 || lightshafts.samplenum > MaxLightshaftSamples ||
			!std::isfinite(lightshafts.density) || !std::isfinite(lightshafts.weight) ||
			!std::isfinite(lightshafts.falloff) || !std::isfinite(lightshafts.intensity) || !std::isfinite(lightshafts.cpweight))) {
			throw std::runtime_error("Invalid D3D12 stock lightshaft table parameters");
		}
		for (const auto& effect : manager->getPostEffects()) {
			effectBit(effect);
			if (!std::isfinite(effect.div) || effect.div == 0.0f || !std::isfinite(effect.add) ||
				!std::isfinite(effect.default_intensity) || !finiteRGB(effect.default_rgb)) {
				throw std::runtime_error("Invalid D3D12 post-processing effect parameters: " + effect.name);
			}
		}
	} catch (...) {
		Ship_effects.resize(_firstShipEffect);
		throw;
	}
	_numShipEffects = Ship_effects.size() - _firstShipEffect;
	if (!_lightshaftsAvailable) {
		if (manager->getLightshaftParams().on) {
			mprintf(("DX12 table effects do not render lightshafts in this profile.\n"));
		}
		manager->getLightshaftParams().on = false;
	}
	manager->setBloomShadersOk(bloomAvailable);
	_manager = manager.get();
	Post_processing_manager = std::move(manager);
}

D3D12_SHADER_BYTECODE EnginePostEffects::pixelShader(D3D12_SHADER_BYTECODE stock) const
{
#ifdef FSO_D3D12_LOCAL_POST_SHADER
	if (_useLocalShader) {
		return {local_post_shader::dxil, sizeof(local_post_shader::dxil)};
	}
#endif
	return stock;
}

EnginePostEffects::~EnginePostEffects()
{
	if (Post_processing_manager.get() == _manager) {
		Post_processing_manager.reset();
	}
	if (Ship_effects.size() >= _firstShipEffect + _numShipEffects) {
		Ship_effects.erase(Ship_effects.begin() + _firstShipEffect,
			Ship_effects.begin() + _firstShipEffect + _numShipEffects);
	}
}

void EnginePostEffects::setEffect(const char* name, int value, const vec3d* rgb)
{
	if (!name || !Gr_post_processing_enabled) {
		return;
	}
	if (!stricmp("lightshafts", name)) {
		if (!_lightshaftsAvailable) {
			if (value) {
				throw std::invalid_argument("DX12 private table effects do not support lightshafts in this profile");
			}
			return;
		}
		auto& lightshafts = _manager->getLightshaftParams();
		lightshafts.intensity = value / 100.0f;
		lightshafts.on = !!value;
		return;
	}
	for (auto& effect : _manager->getPostEffects()) {
		if (stricmp(name, effect.name.c_str())) {
			continue;
		}
		const float intensity = static_cast<float>(value) / effect.div + effect.add;
		if (!std::isfinite(intensity) || (rgb && !finiteRGB(*rgb))) {
			throw std::invalid_argument("Non-finite D3D12 post-processing effect parameter");
		}
		effect.intensity = intensity;
		if (rgb && !(vmd_zero_vector == *rgb)) {
			effect.rgb = *rgb;
		}
		break;
	}
}

void EnginePostEffects::setDefaults()
{
	for (auto& effect : _manager->getPostEffects()) {
		effect.intensity = effect.default_intensity;
		effect.rgb = effect.default_rgb;
	}
	_manager->resetLightshaftParams();
	if (!_lightshaftsAvailable) {
		_manager->getLightshaftParams().on = false;
	}
}

std::optional<EnginePostEffects::LightshaftPayload> EnginePostEffects::activeLightshafts() const
{
	if (!_lightshaftsAvailable || !Gr_post_processing_enabled || PostProcessing_override ||
		Game_subspace_effect || !gr_sunglare_enabled() || !gr_lightshafts_enabled()) {
		return std::nullopt;
	}
	for (int i = 0; i < light_get_global_count(); ++i) {
		if (!light_has_glare(i)) {
			continue;
		}
		vec3d direction;
		light_get_global_dir(&direction, i);
		if (vm_vec_dot(&direction, &Eye_matrix.vec.fvec) <= 0.7f) {
			continue;
		}
		const auto& params = _manager->getLightshaftParams();
		LightshaftPayload payload{};
		payload.stock.sun_pos.x = asinf_safe(vm_vec_dot(&direction, &Eye_matrix.vec.rvec)) / PI * 1.5f + 0.5f;
		payload.stock.sun_pos.y = 0.5f - asinf_safe(vm_vec_dot(&direction, &Eye_matrix.vec.uvec)) / PI *
			1.5f * gr_screen.clip_aspect; // Native sampled V grows down.
		payload.stock.density = params.density;
		payload.stock.weight = params.weight;
		payload.stock.falloff = params.falloff;
		payload.stock.intensity = Sun_spot * params.intensity;
		payload.stock.cp_intensity = Sun_spot * params.cpweight * params.intensity;
		payload.sampleCount = params.samplenum;
		return payload;
	}
	return std::nullopt;
}

std::optional<EnginePostEffects::Payload> EnginePostEffects::activePayload() const
{
	if (!Gr_post_processing_enabled) {
		return std::nullopt;
	}
	Payload payload{};
	for (const auto& effect : _manager->getPostEffects()) {
		if (!effect.always_on && effect.intensity == effect.default_intensity) {
			continue;
		}
		payload.nativeEffects |= effectBit(effect);
		const auto value = effect.intensity;
		switch (effect.uniform_type) {
		case Parameter::NoiseAmount: payload.stock.noise_amount = value; break;
		case Parameter::Saturation: payload.stock.saturation = value; break;
		case Parameter::Brightness: payload.stock.brightness = value; break;
		case Parameter::Contrast: payload.stock.contrast = value; break;
		case Parameter::FilmGrain: payload.stock.film_grain = value; break;
		case Parameter::TvStripes: payload.stock.tv_stripes = value; break;
		case Parameter::Cutoff: payload.stock.cutoff = value; break;
		case Parameter::Dither: payload.stock.dither = value; break;
		case Parameter::Tint: payload.stock.tint = effect.rgb; break;
		default: throw std::logic_error("Unexpected unembedded D3D12 table effect");
		}
	}
	if (!payload.nativeEffects) {
		return std::nullopt;
	}
	if ((payload.nativeEffects & 1u) && (payload.stock.noise_amount == 0.0f || payload.stock.noise_amount == -0.002f)) {
		throw std::invalid_argument("D3D12 distort noise has an undefined zero modulus");
	}
	if (payload.nativeEffects & ((1u << 0) | (1u << 4))) {
		payload.stock.timer = static_cast<float>((timer_get_milliseconds() % 100) + 1);
	}
	return payload;
}

} // namespace graphics::directx12
