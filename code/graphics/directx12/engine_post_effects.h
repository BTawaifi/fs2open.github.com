#pragma once

#include "graphics/util/uniform_structs.h"

#include <cstdint>
#include <optional>

namespace graphics {
class PostProcessingManager;
}

namespace graphics::directx12 {

// Embedded implementation of stock table effects, not custom shader overrides.
class EnginePostEffects {
public:
	struct Payload {
		generic_data::post_data stock{};
		std::uint32_t nativeEffects = 0;
	};

	explicit EnginePostEffects(bool bloomAvailable);
	~EnginePostEffects();
	EnginePostEffects(const EnginePostEffects&) = delete;
	EnginePostEffects& operator=(const EnginePostEffects&) = delete;

	void setEffect(const char* name, int value, const vec3d* rgb);
	void setDefaults();
	std::optional<Payload> activePayload() const;

private:
	PostProcessingManager* _manager = nullptr;
	std::size_t _firstShipEffect = 0;
	std::size_t _numShipEffects = 0;
};

} // namespace graphics::directx12
