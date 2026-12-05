#include "buffer_store.h"

#include <cstring>
#include <algorithm>
#include <limits>

namespace graphics::directx12 {
namespace {

void checkRange(const std::vector<std::uint8_t>& data, std::size_t offset, std::size_t size)
{
	if (offset > data.size() || size > data.size() - offset) {
		throw std::out_of_range("D3D12 buffer byte range exceeds allocation");
	}
}

Microsoft::WRL::ComPtr<ID3D12Resource> deviceBuffer(ID3D12Device* device, UINT64 bytes)
{
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = bytes;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	Microsoft::WRL::ComPtr<ID3D12Resource> result;
	check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
		IID_PPV_ARGS(result.GetAddressOf())), "Create native D3D12 stock buffer");
	return result;
}

} // namespace

BufferStore::BufferStore(ID3D12Device* device) : _device(device)
{
	if (!device) {
		throw std::invalid_argument("D3D12 buffer store requires a device");
	}
}

int BufferStore::create(Usage usage)
{
	if (_next == std::numeric_limits<int>::max()) {
		throw std::overflow_error("D3D12 engine buffer handles exhausted");
	}
	const int handle = _next;
	_entries.try_emplace(handle, usage);
	++_next;
	return handle;
}

BufferStore::Entry& BufferStore::lookup(int handle)
{
	return _entries.at(handle);
}

const std::vector<std::uint8_t>& BufferStore::data(int handle) const
{
	return _entries.at(handle).bytes;
}

std::optional<std::uint64_t> BufferStore::staticRevision(int handle) const noexcept
{
	const auto entry = _entries.find(handle);
	if (entry == _entries.end() || entry->second.usage != Usage::Static || entry->second.bytes.empty()) {
		return std::nullopt;
	}
	return entry->second.version;
}

void BufferStore::erase(int handle)
{
	// Bound GPU copies are retained by FrameUpload until their slot fence.
	_entries.erase(handle);
}

void BufferStore::invalidate(Entry& entry)
{
	if (++entry.version == 0) {
		entry.version = 1;
		entry.boundVersion = 0;
	}
}

void BufferStore::replace(int handle, std::size_t bytes, const void* data)
{
	auto& entry = lookup(handle);
	std::vector<std::uint8_t> copy(bytes);
	if (bytes && data) {
		std::memcpy(copy.data(), data, bytes);
	}
	entry.bytes.swap(copy);
	invalidate(entry);
}

void BufferStore::update(int handle, std::size_t offset, std::size_t bytes, const void* data)
{
	auto& entry = lookup(handle);
	const bool streaming = entry.usage == Usage::Streaming || entry.usage == Usage::Dynamic;
	if (bytes && streaming && (offset > entry.bytes.size() || bytes > entry.bytes.size() - offset)) {
		if (!data || bytes > std::numeric_limits<std::size_t>::max() - offset) {
			throw std::invalid_argument("Overflow or missing data in D3D12 dynamic buffer update");
		}
		// Preserve a caller source if it happens to point at the shadow bytes.
		std::vector<std::uint8_t> expanded(offset + bytes);
		std::memcpy(expanded.data() + offset, data, bytes);
		if (!entry.bytes.empty()) {
			std::memcpy(expanded.data(), entry.bytes.data(), std::min(offset, entry.bytes.size()));
		}
		entry.bytes.swap(expanded);
		invalidate(entry);
		return;
	}
	checkRange(entry.bytes, offset, bytes);
	if (bytes) {
		if (!data) {
			throw std::invalid_argument("Missing D3D12 partial buffer data");
		}
		std::memmove(entry.bytes.data() + offset, data, bytes);
		invalidate(entry);
	}
}

void* BufferStore::map(int handle)
{
	auto& entry = lookup(handle);
	if (entry.usage != Usage::Persistent) {
		return nullptr;
	}
	return entry.bytes.empty() ? nullptr : entry.bytes.data();
}

void BufferStore::flush(int handle, std::size_t offset, std::size_t size)
{
	auto& entry = lookup(handle);
	checkRange(entry.bytes, offset, size);
	if (entry.usage != Usage::Persistent) {
		throw std::logic_error("D3D12 buffer is not persistently mapped");
	}
	if (size) {
		invalidate(entry);
	}
}

BufferStore::View BufferStore::bind(int handle, ID3D12GraphicsCommandList* list, FrameUpload& frame)
{
	auto& entry = lookup(handle);
	if (!list || entry.bytes.empty()) {
		throw std::invalid_argument("Cannot bind an empty or unrecorded D3D12 engine buffer");
	}

	const bool resident = entry.usage == Usage::Static || entry.usage == Usage::Persistent;
	const auto ticket = frame.ticket();
	const bool alreadyCurrent = entry.boundVersion == entry.version && entry.pending &&
		(frame.owns(entry.pending) || (resident && entry.pending->state == FrameUpload::SubmissionState::Submitted));
	if (alreadyCurrent) {
		if (resident) {
			frame.retain(entry.resident.Get());
		}
		return entry.bound;
	}

	if (entry.pending && entry.pending->state == FrameUpload::SubmissionState::Recording &&
		!frame.owns(entry.pending)) {
		throw std::logic_error("D3D12 buffer has a pending recording on another frame");
	}

	const auto bytes = static_cast<UINT64>(entry.bytes.size());
	const auto staging = frame.allocate(bytes, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
	std::memcpy(staging.cpu, entry.bytes.data(), entry.bytes.size());

	if (resident) {
		auto native = deviceBuffer(_device.Get(), bytes);
		frame.retain(native.Get());
		list->CopyBufferRegion(native.Get(), 0, staging.resource, staging.offset, bytes);
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition = {native.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
			D3D12_RESOURCE_STATE_GENERIC_READ};
		list->ResourceBarrier(1, &barrier);
		entry.resident = std::move(native);
		entry.bound = {entry.resident.Get(), entry.resident->GetGPUVirtualAddress(), 0, bytes};
	} else {
		entry.bound = {staging.resource, staging.gpu, staging.offset, bytes};
	}
	entry.pending = ticket;
	entry.boundVersion = entry.version;
	return entry.bound;
}

BufferStore::View BufferStore::bindRange(int handle, std::size_t offset, std::size_t bytes,
	ID3D12GraphicsCommandList* list, FrameUpload& frame)
{
	const auto& entry = lookup(handle);
	checkRange(entry.bytes, offset, bytes);
	if (!bytes || !list) {
		throw std::invalid_argument("Empty range or missing command list for D3D12 buffer draw");
	}
	if (entry.usage == Usage::Dynamic || entry.usage == Usage::Streaming) {
		const auto staging = frame.allocate(bytes, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
		std::memcpy(staging.cpu, entry.bytes.data() + offset, bytes);
		return {staging.resource, staging.gpu, staging.offset, bytes};
	}
	const auto full = bind(handle, list, frame);
	return {full.resource, full.address + offset, full.offset + offset, bytes};
}

} // namespace graphics::directx12
