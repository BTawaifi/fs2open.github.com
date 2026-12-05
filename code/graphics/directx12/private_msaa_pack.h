#pragma once

#include "stock_msaa_resolve.h"

#include <optional>

namespace graphics::directx12 {

std::optional<StockMsaaResolve::Shaders> embeddedPrivateMsaa(UINT samples) noexcept;

}
