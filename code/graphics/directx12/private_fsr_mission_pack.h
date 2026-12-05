#pragma once

#include "shader_pack.h"

#include <optional>

namespace graphics::directx12 {

struct PrivateFsrMissionShaders {
	StockShaderPair ordinary, batched, hull, batchedHull, deferredOrdinary, deferredBatched, particles;
};

std::optional<PrivateFsrMissionShaders> embeddedPrivateFsrMission() noexcept;

}
