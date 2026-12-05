#include "raytracing_geometry.h"

#include "graphics/2d.h"
#include "model/model.h"

#include <limits>

namespace graphics::directx12 {
namespace {

UINT64 checkedAdd(UINT64 left, UINT64 right)
{
	if (right > std::numeric_limits<UINT64>::max() - left) {
		throw std::out_of_range("D3D12 ray geometry offset overflow");
	}
	return left + right;
}

UINT64 checkedMultiply(UINT64 count, UINT64 bytes)
{
	if (bytes && count > std::numeric_limits<UINT64>::max() / bytes) {
		throw std::out_of_range("D3D12 ray geometry size overflow");
	}
	return count * bytes;
}

D3D12_GPU_VIRTUAL_ADDRESS checkedGeometryAddress(const BufferStore::View& view, UINT64 offset, UINT64 bytes,
	UINT64 alignment)
{
	if (!view.resource || !view.address || offset > view.bytes || bytes > view.bytes - offset) {
		throw std::out_of_range("D3D12 ray geometry exceeds its bound input buffer");
	}
	const auto address = checkedAdd(view.address, offset);
	(void)checkedAdd(address, bytes);
	if (address % alignment) {
		throw std::invalid_argument("D3D12 ray geometry input is not component aligned");
	}
	return address;
}

bool isStockOpaqueBucket(std::size_t indexCount, bool hasBaseTexture, bool transparent)
{
	return indexCount != 0 && hasBaseTexture && !transparent;
}

D3D12_RAYTRACING_GEOMETRY_DESC makeStockTriangleDescriptor(
	const BufferStore::View& vertices, const BufferStore::View& indices, UINT64 vertexOffset, UINT64 indexOffset,
	UINT64 stride, UINT64 indexCount, UINT64 maxVertex, bool wideIndices)
{
	constexpr UINT64 PositionBytes = 3 * sizeof(float);
	const UINT64 indexBytes = wideIndices ? sizeof(std::uint32_t) : sizeof(std::uint16_t);
	if (!indexCount || indexCount % 3 || indexCount > std::numeric_limits<UINT>::max() ||
		maxVertex >= std::numeric_limits<UINT>::max() || stride < PositionBytes || stride % sizeof(float)) {
		throw std::invalid_argument("Invalid D3D12 triangle count, highest vertex, or position stride");
	}
	// D3D12 needs a count; Vulkan's maxVertex is the highest inclusive index.
	const auto vertexBytes = checkedAdd(checkedMultiply(maxVertex, stride), PositionBytes);
	D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
	geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	auto& triangles = geometry.Triangles;
	triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	triangles.VertexCount = static_cast<UINT>(maxVertex + 1);
	triangles.VertexBuffer = {checkedGeometryAddress(vertices, vertexOffset, vertexBytes, sizeof(float)), stride};
	triangles.IndexFormat = wideIndices ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
	triangles.IndexCount = static_cast<UINT>(indexCount);
	triangles.IndexBuffer = checkedGeometryAddress(indices, indexOffset, checkedMultiply(indexCount, indexBytes), indexBytes);
	return geometry;
}

} // namespace

bool supportsStockInlineRayQueries(ID3D12Device& device) noexcept
{
	D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
	D3D12_FEATURE_DATA_SHADER_MODEL shaderModel{D3D_SHADER_MODEL_6_5};
	return SUCCEEDED(device.CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) &&
		options.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1 &&
		SUCCEEDED(device.CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel))) &&
		shaderModel.HighestShaderModel >= D3D_SHADER_MODEL_6_5;
}

std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> stockRayTracingTriangles(
	const polymodel& model, const vertex_buffer& submodel,
	const BufferStore::View& vertices, const BufferStore::View& indices)
{
	if (!(submodel.flags & VB_FLAG_POSITION) || submodel.tex_buf.empty()) {
		return {};
	}
	const vertex_format_data* position = nullptr;
	for (std::size_t i = 0; i < submodel.layout.get_num_vertex_components(); ++i) {
		const auto* component = submodel.layout.get_vertex_component(i);
		if (component->format_type == vertex_format_data::POSITION3 && component->buffer_number == 0) {
			position = component;
			break;
		}
	}
	if (!position) {
		return {}; // Stock BLAS path also skips layouts without POSITION3.
	}
	if (checkedAdd(position->offset, 3 * sizeof(float)) > submodel.stride) {
		throw std::invalid_argument("D3D12 stock ray POSITION3 exceeds its interleaved stride");
	}
	const auto firstVertex = checkedAdd(model.vert_source.Base_vertex_offset, submodel.vertex_num_offset);
	const auto vertexOffset = checkedAdd(checkedMultiply(firstVertex, submodel.stride), position->offset);
	std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> result;
	UINT64 primitiveCount = 0;
	for (const auto& bucket : submodel.tex_buf) {
		const auto map = bucket.texture;
		if (!bucket.n_verts || map < 0) {
			continue;
		}
		if (map >= model.n_textures || map >= MAX_MODEL_TEXTURES) {
			throw std::out_of_range("D3D12 stock ray texture bucket is outside the model");
		}
		const auto& texture = model.maps[map];
		if (!isStockOpaqueBucket(bucket.n_verts, texture.textures[TM_BASE_TYPE].GetTexture() >= 0, texture.is_transparent)) {
			continue;
		}
		if (result.size() >= D3D12_RAYTRACING_MAX_GEOMETRIES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE ||
			checkedAdd(primitiveCount, bucket.n_verts / 3) > D3D12_RAYTRACING_MAX_PRIMITIVES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE) {
			throw std::out_of_range("D3D12 submodel exceeds acceleration structure build limits");
		}
		if (bucket.i_first > bucket.i_last) {
			throw std::invalid_argument("D3D12 stock ray bucket has no valid vertex interval");
		}
		result.push_back(makeStockTriangleDescriptor(vertices, indices, vertexOffset,
			checkedAdd(model.vert_source.Index_offset, bucket.index_offset), submodel.stride, bucket.n_verts, bucket.i_last,
			(bucket.flags & VB_FLAG_LARGE_INDEX) != 0));
		primitiveCount += bucket.n_verts / 3;
	}
	return result;
}

} // namespace graphics::directx12
