#pragma once

#include "buffer_store.h"

class polymodel;
class vertex_buffer;

namespace graphics::directx12 {

// Hardware prerequisites for stock inline ray queries; not a game capability.
bool supportsStockInlineRayQueries(ID3D12Device& device) noexcept;

// One geometry per opaque stock texture bucket, with texel alpha
// intentionally not inspected (matches stock raster and Vulkan casters).
// Supply full vertex/index heap views so model offsets are relative to them.
std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> stockRayTracingTriangles(
	const polymodel& model, const vertex_buffer& submodel,
	const BufferStore::View& vertices, const BufferStore::View& indices);

} // namespace graphics::directx12
