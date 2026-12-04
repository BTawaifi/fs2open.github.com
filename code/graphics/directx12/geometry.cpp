#include "geometry.h"

#include "graphics/shader_types.h"

#include <limits>
#include <cstring>

namespace graphics::directx12 {
namespace {

struct Format {
	UINT location;
	DXGI_FORMAT dxgi;
	UINT bytes;
	UINT columns = 1;
};

Format formatOf(vertex_format_data::vertex_format f)
{
	using V = vertex_format_data;
	switch (f) {
	case V::POSITION4: return {VATTRIB_POSITION, DXGI_FORMAT_R32G32B32A32_FLOAT, 16};
	case V::POSITION3: return {VATTRIB_POSITION, DXGI_FORMAT_R32G32B32_FLOAT, 12};
	case V::POSITION2: return {VATTRIB_POSITION, DXGI_FORMAT_R32G32_FLOAT, 8};
	case V::COLOR3: return {VATTRIB_COLOR, DXGI_FORMAT_UNKNOWN, 3};
	case V::COLOR4: return {VATTRIB_COLOR, DXGI_FORMAT_R8G8B8A8_UNORM, 4};
	case V::COLOR4F: return {VATTRIB_COLOR, DXGI_FORMAT_R32G32B32A32_FLOAT, 16};
	case V::TEX_COORD2: return {VATTRIB_TEXCOORD, DXGI_FORMAT_R32G32_FLOAT, 8};
	case V::TEX_COORD4: return {VATTRIB_TEXCOORD, DXGI_FORMAT_R32G32B32A32_FLOAT, 16};
	case V::NORMAL: return {VATTRIB_NORMAL, DXGI_FORMAT_R32G32B32_FLOAT, 12};
	case V::TANGENT: return {VATTRIB_TANGENT, DXGI_FORMAT_R32G32B32A32_FLOAT, 16};
	case V::MODEL_ID: return {VATTRIB_MODELID, DXGI_FORMAT_R32_FLOAT, 4};
	case V::RADIUS: return {VATTRIB_RADIUS, DXGI_FORMAT_R32_FLOAT, 4};
	case V::UVEC: return {VATTRIB_UVEC, DXGI_FORMAT_R32G32B32_FLOAT, 12};
	case V::MATRIX4: return {VATTRIB_MODEL_MATRIX, DXGI_FORMAT_R32G32B32A32_FLOAT, 64, 4};
	case V::MOTION4: return {VATTRIB_EFFECT_MOTION, DXGI_FORMAT_R32G32B32A32_FLOAT, 16};
	}
	throw std::invalid_argument("Unrecognized engine vertex format in D3D12 draw");
}

std::size_t mul(std::size_t a, std::size_t b)
{
	if (b && a > std::numeric_limits<std::size_t>::max() / b) {
		throw std::overflow_error("D3D12 geometry byte range overflows");
	}
	return a * b;
}

std::size_t add(std::size_t a, std::size_t b)
{
	if (a > std::numeric_limits<std::size_t>::max() - b) {
		throw std::overflow_error("D3D12 geometry byte offset overflows");
	}
	return a + b;
}

UINT narrow(std::size_t n)
{
	if (n > std::numeric_limits<UINT>::max()) {
		throw std::overflow_error("D3D12 input-assembler count exceeds UINT");
	}
	return static_cast<UINT>(n);
}

D3D_PRIMITIVE_TOPOLOGY directTopology(primitive_type type)
{
	switch (type) {
	case PRIM_TYPE_POINTS: return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
	case PRIM_TYPE_LINES: return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
	case PRIM_TYPE_LINESTRIP: return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
	case PRIM_TYPE_TRIS: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
	case PRIM_TYPE_TRISTRIP: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
	case PRIM_TYPE_TRIFAN: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; // expanded on the CPU
	}
	throw std::invalid_argument("Unknown primitive topology in D3D12 draw");
}

} // namespace

InputAssembly describeInput(const vertex_layout& layout, UINT usedLocations)
{
	InputAssembly out;
	for (std::size_t i = 0; i < layout.get_num_vertex_components(); ++i) {
		const auto& component = *layout.get_vertex_component(i);
		auto format = formatOf(component.format_type);
		const auto available = ((1u << format.columns) - 1) << format.location;
		if (!(usedLocations & available)) {
			continue;
		}
		if (component.buffer_number != 0 || component.divisor != 0 || !component.stride ||
			component.offset > component.stride || format.bytes > component.stride - component.offset ||
			(out.sourceStride && out.sourceStride != component.stride) || (out.inputs & available)) {
			throw std::invalid_argument("Invalid or unsupported D3D12 single-stream layout");
		}
		out.sourceStride = narrow(component.stride);
		out.inputs |= available;
		UINT fieldOffset = narrow(component.offset);
		if (component.format_type == vertex_format_data::COLOR3) {
			// D3D12 has no packed RGB8 vertex input. Keep the original bytes
			// unchanged and append the expanded attribute in an aligned slot.
			out.rgb3Offset = fieldOffset;
			out.rgb4Offset = narrow(add(component.stride, 3) & ~std::size_t(3));
			fieldOffset = out.rgb4Offset;
			format.dxgi = DXGI_FORMAT_R8G8B8A8_UNORM;
		}
		for (UINT col = 0; col < format.columns; ++col) {
			if (usedLocations & (1u << (format.location + col))) {
				out.elements.push_back({"TEXCOORD", format.location + col, format.dxgi, 0,
					narrow(add(fieldOffset, col * 16)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0});
			}
		}
	}
	out.stride = out.rgb3Offset ? narrow(add(out.rgb4Offset, 4)) : out.sourceStride;
	out.fallbackInputs = usedLocations & ~out.inputs;
	constexpr UINT Allowed = (1u << VATTRIB_COLOR) | (1u << VATTRIB_TEXCOORD);
	if (out.fallbackInputs & ~Allowed || (out.fallbackInputs && !out.sourceStride)) {
		throw std::invalid_argument("Missing D3D12 vertex semantic required by current shader");
	}
	for (UINT index : {VATTRIB_COLOR, VATTRIB_TEXCOORD}) {
		if (out.fallbackInputs & (1u << index)) {
			out.elements.push_back({"TEXCOORD", index, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,
				index == VATTRIB_COLOR ? 0u : 16u, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1});
		}
	}
	return out;
}

D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType(primitive_type type)
{
	switch (type) {
	case PRIM_TYPE_POINTS: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
	case PRIM_TYPE_LINES:
	case PRIM_TYPE_LINESTRIP: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
	case PRIM_TYPE_TRIS:
	case PRIM_TYPE_TRISTRIP:
	case PRIM_TYPE_TRIFAN: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	}
	throw std::invalid_argument("Unknown D3D12 pipeline topology");
}

void recordPrimitives(ID3D12GraphicsCommandList* list, BufferStore& buffers, FrameUpload& frame,
	const InputAssembly& input, primitive_type type, gr_buffer_handle vertices, std::size_t dataOffset,
	int vertexOffset, int count)
{
	if (!count || (type == PRIM_TYPE_TRIFAN && count > 0 && count < 3)) {
		return;
	}
	if (!list || count < 0 || vertexOffset < 0 || (!input.elements.empty() && !input.stride)) {
		throw std::invalid_argument("Invalid D3D12 generic primitive draw");
	}
	if (input.stride) {
		const auto offset = add(dataOffset, mul(vertexOffset, input.sourceStride));
		const auto bytes = mul(count, input.sourceStride);
		D3D12_VERTEX_BUFFER_VIEW vb{};
		if (input.rgb3Offset) {
			const auto& raw = buffers.data(vertices.value());
			if (offset > raw.size() || bytes > raw.size() - offset) {
				throw std::out_of_range("Packed D3D12 vertex repack exceeds CPU source");
			}
			const UINT expandedBytes = narrow(mul(count, input.stride));
			const auto expanded = frame.allocate(expandedBytes, 4);
			for (int i = 0; i < count; ++i) {
				const auto* source = raw.data() + offset + std::size_t(i) * input.sourceStride;
				auto* target = expanded.cpu + std::size_t(i) * input.stride;
				std::memcpy(target, source, input.sourceStride);
				std::memcpy(target + input.rgb4Offset, source + *input.rgb3Offset, 3);
				target[input.rgb4Offset + 3] = 0xff;
			}
			vb = {expanded.gpu, expandedBytes, input.stride};
		} else {
			const auto view = buffers.bindRange(vertices.value(), offset, bytes, list, frame);
			vb = {view.address, narrow(bytes), input.stride};
		}
		list->IASetVertexBuffers(0, 1, &vb);
		if (input.fallbackInputs) {
			constexpr std::array<float, 8> fallback{1, 1, 1, 1, 0, 0, 0, 0};
			const auto staging = frame.allocate(sizeof(fallback), alignof(float));
			std::memcpy(staging.cpu, fallback.data(), sizeof(fallback));
			const D3D12_VERTEX_BUFFER_VIEW extra{staging.gpu, sizeof(fallback), sizeof(fallback)};
			list->IASetVertexBuffers(1, 1, &extra);
		}
	}
	list->IASetPrimitiveTopology(directTopology(type));
	const UINT base = input.stride ? 0 : static_cast<UINT>(vertexOffset);
	if (type != PRIM_TYPE_TRIFAN) {
		list->DrawInstanced(static_cast<UINT>(count), 1, base, 0);
		return;
	}
	const auto indexCount = narrow(mul(static_cast<UINT>(count - 2), 3));
	const auto bytes = narrow(mul(indexCount, sizeof(UINT)));
	const auto geometry = frame.allocate(bytes, alignof(UINT));
	auto* idx = reinterpret_cast<UINT*>(geometry.cpu);
	for (UINT i = 0; i < static_cast<UINT>(count - 2); ++i) {
		idx[i * 3] = base;
		idx[i * 3 + 1] = base + i + 1;
		idx[i * 3 + 2] = base + i + 2;
	}
	const D3D12_INDEX_BUFFER_VIEW ib{geometry.gpu, bytes, DXGI_FORMAT_R32_UINT};
	list->IASetIndexBuffer(&ib);
	list->DrawIndexedInstanced(indexCount, 1, 0, 0, 0);
}

void recordModelPart(ID3D12GraphicsCommandList* list, BufferStore& buffers, FrameUpload& frame,
	const indexed_vertex_source& source, const vertex_buffer& mesh, std::size_t group)
{
	if (!list || !source.Vbuffer_handle.isValid() || !source.Ibuffer_handle.isValid() || group >= mesh.tex_buf.size()) {
		throw std::invalid_argument("Invalid D3D12 indexed model part");
	}
	const auto& part = mesh.tex_buf[group];
	if (!part.n_verts) {
		return;
	}
	const bool wide = (part.flags & VB_FLAG_LARGE_INDEX) != 0;
	const auto indexBytes = wide ? sizeof(std::uint32_t) : sizeof(std::uint16_t);
	const auto offset = add(source.Index_offset, part.index_offset);
	const auto bytes = mul(part.n_verts, indexBytes);
	const auto base = add(source.Base_vertex_offset, mesh.vertex_num_offset);
	if (!mesh.stride || offset % indexBytes || base > static_cast<std::size_t>(std::numeric_limits<INT>::max())) {
		throw std::invalid_argument("Invalid D3D12 model stride, heap offset, or base vertex");
	}
	const auto vertex = buffers.bind(source.Vbuffer_handle.value(), list, frame);
	const auto index = buffers.bindRange(source.Ibuffer_handle.value(), offset, bytes, list, frame);
	if (base >= vertex.bytes / mesh.stride) {
		throw std::invalid_argument("D3D12 model base vertex outside heap");
	}
	// As in Vulkan: the vertex view starts at heap offset zero. Index view starts
	// at this material group's byte offset; BaseVertex handles the vertex offset.
	const D3D12_VERTEX_BUFFER_VIEW vb{vertex.address, narrow(vertex.bytes), narrow(mesh.stride)};
	const D3D12_INDEX_BUFFER_VIEW ib{index.address, narrow(bytes), wide ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT};
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->IASetVertexBuffers(0, 1, &vb);
	list->IASetIndexBuffer(&ib);
	list->DrawIndexedInstanced(narrow(part.n_verts), 1, 0, static_cast<INT>(base), 0);
}

} // namespace graphics::directx12
