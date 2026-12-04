#include "shader_pack.h"

#ifndef FSO_D3D12_EMBEDDED_STOCK_SHADERS
namespace graphics::directx12 {

StockShaderPair embeddedStockShader(StockShader) noexcept
{
	return {};
}

} // namespace graphics::directx12
#endif
