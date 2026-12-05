#include "engine_model_transforms.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace graphics::directx12 {
namespace {

static_assert(sizeof(matrix4) == 64);
constexpr std::size_t MatrixBytes = sizeof(matrix4);

std::size_t add(std::size_t a, std::size_t b)
{
	if (b > std::numeric_limits<std::size_t>::max() - a) {
		throw std::out_of_range("Native batched model offset overflow");
	}
	return a + b;
}

const vertex_format_data& modelIdLayout(const vertex_buffer& mesh)
{
	for (std::size_t i = 0; i < mesh.layout.get_num_vertex_components(); ++i) {
		const auto& component = *mesh.layout.get_vertex_component(i);
		if (component.format_type == vertex_format_data::MODEL_ID && !component.buffer_number &&
			!component.divisor && component.stride == mesh.stride && component.offset <= mesh.stride &&
			mesh.stride - component.offset >= sizeof(float)) {
			return component;
		}
	}
	throw std::invalid_argument("Native batched model needs an in-bounds stock MODEL_ID stream");
}

} // namespace

void EngineModelTransforms::update(const void* data, std::size_t bytes)
{
	if (!data || !bytes || bytes % MatrixBytes || bytes > std::numeric_limits<UINT>::max()) {
		throw std::invalid_argument("D3D12 batched model transform upload must contain complete stock matrices");
	}
	const auto* first = static_cast<const std::uint8_t*>(data);
	_bytes.assign(first, first + bytes);
	_uploaded = {};
	_ticket.reset();
}

void EngineModelTransforms::clear() noexcept
{
	_bytes.clear();
	_uploaded = {};
	_ticket.reset();
}

FrameUpload::Slice EngineModelTransforms::bind(FrameUpload& upload, const BufferStore& buffers,
	const indexed_vertex_source& source, const vertex_buffer& mesh, std::size_t group,
	int matrixOffset, int previousStride, TemporalBatch* temporal)
{
	if (_bytes.empty() || matrixOffset < 0 || previousStride < 0 ||
		group >= mesh.tex_buf.size() || !source.Ibuffer_handle.isValid() || !source.Vbuffer_handle.isValid() ||
		!mesh.stride) {
		throw std::invalid_argument("Native batched model requires transforms, stock offsets, and indexed geometry");
	}
	const auto matrixCount = _bytes.size() / MatrixBytes;
	const auto endOfPrevious = add(static_cast<std::size_t>(matrixOffset), static_cast<std::size_t>(previousStride));
	if (endOfPrevious >= matrixCount) {
		throw std::out_of_range("Native batched model transform uniform offset exceeds its uploaded table");
	}
	if (temporal && (previousStride <= 0 || previousStride > MaxTemporalSubmodels ||
		static_cast<std::size_t>(previousStride) > matrixCount - endOfPrevious)) {
		throw std::out_of_range("Native temporal batch needs complete bounded current/previous stock spans");
	}
	std::vector<bool> referenced;
	if (temporal) {
		referenced.resize(static_cast<std::size_t>(previousStride));
	}
	const auto& ids = modelIdLayout(mesh);
	const auto& vertices = buffers.data(source.Vbuffer_handle.value());
	const auto& indices = buffers.data(source.Ibuffer_handle.value());
	const auto& part = mesh.tex_buf[group];
	const auto wide = (part.flags & VB_FLAG_LARGE_INDEX) != 0;
	const auto indexSize = wide ? sizeof(std::uint32_t) : sizeof(std::uint16_t);
	const auto indexStart = add(source.Index_offset, part.index_offset);
	const auto vertexBase = add(source.Base_vertex_offset, mesh.vertex_num_offset);
	const auto vertexCount = vertices.size() / mesh.stride;
	if (indexStart % indexSize || indexStart > indices.size() ||
		part.n_verts > (indices.size() - indexStart) / indexSize ||
		vertexBase >= vertexCount) {
		throw std::out_of_range("Native batched model index span exceeds its source geometry");
	}
	// Validate only the material-group indexed vertices. This matters for a
	// packed vertex heap that contains unrelated models and model ID ranges.
	for (std::size_t i = 0; i < part.n_verts; ++i) {
		std::uint32_t index;
		const auto* element = indices.data() + indexStart + i * indexSize;
		if (wide) {
			std::memcpy(&index, element, sizeof(index));
		} else {
			std::uint16_t narrow;
			std::memcpy(&narrow, element, sizeof(narrow));
			index = narrow;
		}
		if (index >= vertexCount - vertexBase) {
			throw std::out_of_range("Native batched model index exceeds the stock vertex heap");
		}
		float id;
		const auto at = (vertexBase + index) * mesh.stride + ids.offset;
		std::memcpy(&id, vertices.data() + at, sizeof(id));
		if (!std::isfinite(id) || id < 0 || std::floor(id) != id ||
			static_cast<double>(id) >= matrixCount - endOfPrevious ||
			(previousStride > 0 && static_cast<double>(id) >= previousStride)) {
			throw std::out_of_range("Native batched model references a submodel outside its transform table");
		}
		if (temporal) {
			referenced[static_cast<std::size_t>(id)] = true;
		}
	}
	if (temporal) {
		// This draw's base becomes zero. Preserve its full current/previous
		// block and original ID/stride addressing, without touching _bytes
		// or any existing shared GPU upload from this command list.
		const auto bytes = 2 * referenced.size() * MatrixBytes;
		auto local = upload.allocate(bytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
		std::memcpy(local.cpu, _bytes.data() + static_cast<std::size_t>(matrixOffset) * MatrixBytes, bytes);
		for (std::size_t id = 0; id < referenced.size(); ++id) {
			if (!referenced[id]) {
				continue;
			}
			auto key = temporal->geometryKey;
			static_assert(TemporalObjectHistory::Key{}.size() == 24);
			key[22] = id + 1; // Zero is reserved for the non-batched pose.
			key[23] = ids.offset;
			TemporalMatrix current{}, previous{};
			auto* const prior = local.cpu + (referenced.size() + id) * MatrixBytes;
			std::memcpy(current.data(), local.cpu + id * MatrixBytes, MatrixBytes);
			std::memcpy(previous.data(), prior, MatrixBytes);
			TemporalBatchRowDiagnostic diagnostic{id, previous};
			diagnostic.visible = stageAcceptedStockBatchRow(temporal->history, key, current, previous, &diagnostic.usedAccepted);
			temporal->anyVisible |= diagnostic.visible;
			std::memcpy(prior, previous.data(), MatrixBytes);
			if (temporal->observer) {
				std::memcpy(diagnostic.stagedPrior.data(), prior, MatrixBytes);
				(*temporal->observer)(diagnostic);
			}
		}
		return local;
	}
	if (!_uploaded.resource || !upload.owns(_ticket)) {
		_uploaded = upload.allocate(_bytes.size(), D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
		std::memcpy(_uploaded.cpu, _bytes.data(), _bytes.size());
		_ticket = upload.ticket();
	}
	return _uploaded;
}

} // namespace graphics::directx12
