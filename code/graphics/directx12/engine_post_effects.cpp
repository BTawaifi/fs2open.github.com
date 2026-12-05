#include "engine_post_effects.h"

#include "cfile/cfile.h"
#include "graphics/2d.h"
#include "graphics/grinternal.h"
#include "graphics/post_processing.h"
#include "io/timer.h"
#include "ship/ship.h"

#include <cmath>
#include <stdexcept>

namespace graphics::directx12 {
namespace {
using Parameter = PostEffectUniformType;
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

unsigned effectBit(const post_effect_t& effect)
{
	for (unsigned i = 0; i < std::size(Effects); ++i) {
		if (effect.define_name == Effects[i].define && effect.uniform_type == Effects[i].uniform) {
			return 1u << i;
		}
	}
	throw std::runtime_error("DX12 cannot load a custom post-processing define/uniform: " + effect.name);
}

bool finiteRGB(const vec3d& rgb)
{
	return std::isfinite(rgb.xyz.x) && std::isfinite(rgb.xyz.y) && std::isfinite(rgb.xyz.z);
}
} // namespace

EnginePostEffects::EnginePostEffects(bool bloomAvailable)
{
	if (Post_processing_manager) {
		throw std::logic_error("DX12 table effects cannot replace an active post-processing manager");
	}
	if (cf_exists_full("post-f.sdr", CF_TYPE_EFFECTS) || cf_exists_full("post-v.sdr", CF_TYPE_EFFECTS)) {
		throw std::runtime_error("DX12 table effects do not support a replacement post-processing shader");
	}

	_firstShipEffect = Ship_effects.size();
	auto manager = std::make_unique<PostProcessingManager>();
	try {
		if (!manager->parse_table()) {
			throw std::runtime_error("DX12 could not parse the stock-format post-processing table");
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
	if (manager->getLightshaftParams().on) {
		mprintf(("DX12 table effects do not render lightshafts.\n"));
	}
	manager->getLightshaftParams().on = false;
	manager->setBloomShadersOk(bloomAvailable);
	_manager = manager.get();
	Post_processing_manager = std::move(manager);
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
		if (value) {
			throw std::invalid_argument("DX12 private table effects do not support lightshafts");
		}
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
	_manager->getLightshaftParams().on = false;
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
