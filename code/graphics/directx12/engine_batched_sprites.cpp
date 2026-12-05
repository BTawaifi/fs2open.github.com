#include "engine_batched_sprites.h"

#include "bmpman/bmpman.h"
#include "graphics/material.h"
#include "shader_pack.h"

#include <cmath>
#include <cstring>

namespace graphics::directx12 {
namespace {

const vertex_format_data& spriteUv(const vertex_layout& layout)
{
	if (!layout.resident_vertex_format(vertex_format_data::POSITION3) ||
		!layout.resident_vertex_format(vertex_format_data::COLOR4) ||
		!layout.resident_vertex_format(vertex_format_data::TEX_COORD4)) {
		throw std::invalid_argument("D3D12 batched sprites require the stock POSITION3/COLOR4/TEX_COORD4 layout");
	}
	for (std::size_t i = 0; i < layout.get_num_vertex_components(); ++i) {
		const auto& component = *layout.get_vertex_component(i);
		if (component.format_type == vertex_format_data::TEX_COORD4) {
			if (component.buffer_number || component.divisor || component.offset > component.stride ||
				component.stride - component.offset < sizeof(float) * 4) {
				throw std::invalid_argument("D3D12 batched sprites require in-bounds per-vertex texture coordinates");
			}
			return component;
		}
	}
	throw std::logic_error("D3D12 batched sprite layout is missing TEX_COORD4");
}

} // namespace

EngineBatchedSprites::EngineBatchedSprites(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps)
	: _buffers(buffers), _bitmaps(bitmaps),
	  _pass(device, embeddedStockShader(StockShader::BatchedSprites).vertex,
		  embeddedStockShader(StockShader::BatchedSprites).pixel, DefaultMaterialPass::ShaderFamily::BatchedSprites)
{
}

void EngineBatchedSprites::draw(const EnginePrimitives::DrawFrame& frame, batched_bitmap_material& material,
	primitive_type type, const vertex_layout& layout, int first, int count, gr_buffer_handle vertices,
	int globalStencilMode, bool colorWritesEnabled)
{
	if (!count) {
		return;
	}
	if (type != PRIM_TYPE_TRIS || first < 0 || count < 0 || count % 3 ||
		material.get_shader_type() != SDR_TYPE_BATCHED_BITMAP || material.get_layer_filter() != 0 ||
		material.get_clip_plane().enabled || material.get_texture_type() == TCACHE_TYPE_AABITMAP ||
		!std::isfinite(material.get_color_scale())) {
		throw std::invalid_argument("Unsupported stock D3D12 batched sprite material or geometry");
	}
	const auto handle = material.get_texture_map(TM_BASE_TYPE);
	// Stock batching groups by bm_get_base_frame and preserves each
	// animated sprite's frame in UV.z. Use the same bmpman layer count.
	const auto layers = _bitmaps.arrayLayerCount(handle);
	const auto& uv = spriteUv(layout);
	const auto& raw = _buffers.data(vertices.value());
	const auto vertexCount = raw.size() / uv.stride;
	if (static_cast<std::size_t>(first) > vertexCount || static_cast<std::size_t>(count) >
		vertexCount - static_cast<std::size_t>(first)) {
		throw std::out_of_range("D3D12 batched sprite vertex span exceeds its native buffer");
	}
	float triangleLayer = 0.0f;
	for (int i = 0; i < count; ++i) {
		float layerAndProjection[2];
		const auto at = (static_cast<std::size_t>(first) + i) * uv.stride + uv.offset + sizeof(float) * 2;
		std::memcpy(layerAndProjection, raw.data() + at, sizeof(layerAndProjection));
		const auto layer = layerAndProjection[0];
		if (!std::isfinite(layer) || layer < 0.0f || layer >= static_cast<float>(layers) ||
			std::floor(layer) != layer || !std::isfinite(layerAndProjection[1]) || layerAndProjection[1] <= 0.0f) {
			throw std::invalid_argument("D3D12 batched sprite vertices require a valid array slice and projective UV");
		}
		if (i % 3 == 0) {
			triangleLayer = layer;
		} else if (layer != triangleLayer) {
			throw std::invalid_argument("D3D12 batched sprite triangles must not interpolate between bitmap layers");
		}
	}
	const auto& texture = _bitmaps.resolveArray(handle, frame.recording, frame.upload);
	_pass.draw(frame.recording.commands, _buffers, frame.upload, frame.descriptors, frame.target,
		{material, layout, type, vertices, 0, first, count, texture, 0, 0.0f, colorWritesEnabled, globalStencilMode});
}

} // namespace graphics::directx12
