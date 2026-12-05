#include "private_msaa_pack.h"

#ifdef FSO_D3D12_PRIVATE_MSAA_SHADERS
#include "d3d12-private-msaa.h"
#endif

namespace graphics::directx12 {

std::optional<StockMsaaResolve::Shaders> embeddedPrivateMsaa(UINT samples) noexcept
{
#ifdef FSO_D3D12_PRIVATE_MSAA_SHADERS
	using namespace private_msaa_data;
	switch (samples) {
	case 4: return StockMsaaResolve::Shaders{4, {vs4, sizeof(vs4)}, {ps4, sizeof(ps4)}};
	case 8: return StockMsaaResolve::Shaders{8, {vs8, sizeof(vs8)}, {ps8, sizeof(ps8)}};
	case 16: return StockMsaaResolve::Shaders{16, {vs16, sizeof(vs16)}, {ps16, sizeof(ps16)}};
	default: break;
	}
#else
	(void)samples;
#endif
	return std::nullopt;
}

}
