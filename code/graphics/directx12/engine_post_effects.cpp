#include "engine_post_effects.h"

#include "cfile/cfile.h"
#include "def_files/def_files.h"
#include "graphics/2d.h"
#include "graphics/grinternal.h"
#include "graphics/post_processing.h"
#include "io/timer.h"
#include "mod_table/mod_table.h"
#include "ship/ship.h"

#include <cmath>
#include <memory>
#include <string_view>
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

bool usesCustomShaderSource(const char* filename)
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
	// Even an all-LF stock file can never grow by more than 2x from CRLF.
	if (bytes <= 0 || static_cast<std::size_t>(bytes) > stock.size * 2) {
		return true;
	}
	SCP_string source(static_cast<std::size_t>(bytes), '\0');
	if (cfread(source.data(), 1, bytes, file.get()) != bytes) {
		return true;
	}
	return !equalShaderText({source.data(), source.size()}, {static_cast<const char*>(stock.data), stock.size});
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
	if (usesCustomShaderSource("post-f.sdr") || usesCustomShaderSource("post-v.sdr")) {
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
