#pragma once

#include "frame_upload.h"

#include <unordered_map>

namespace graphics::directx12 {

// Implements persistent engine buffer handles and command-list-safe revisions.
// Static buffers become GPU-local on demand; streaming/dynamic buffers use
// frame-owned upload memory. CPU staging remains the source of partial updates.
class BufferStore {
public:
	enum class Usage { Static, Dynamic, Streaming, Persistent };
	struct View {
		ID3D12Resource* resource = nullptr;
		D3D12_GPU_VIRTUAL_ADDRESS address = 0;
		UINT64 offset = 0;
		UINT64 bytes = 0;
	};

	explicit BufferStore(ID3D12Device* device);
	int create(Usage usage);
	void erase(int handle);
	void replace(int handle, std::size_t bytes, const void* data);
	void update(int handle, std::size_t offset, std::size_t bytes, const void* data);
	void* map(int handle);
	void flush(int handle, std::size_t offset, std::size_t bytes);
	View bind(int handle, ID3D12GraphicsCommandList* list, FrameUpload& frame);
	View bindRange(int handle, std::size_t offset, std::size_t bytes,
		ID3D12GraphicsCommandList* list, FrameUpload& frame);
	const std::vector<std::uint8_t>& data(int handle) const;
	// Cross-frame immutable geometry cache key. Missing, mapped, dynamic
	// and streaming buffers deliberately never provide a static revision.
	std::optional<std::uint64_t> staticRevision(int handle) const noexcept;

private:
	struct Entry {
		explicit Entry(Usage mode) : usage(mode) {}
		Usage usage;
		std::vector<std::uint8_t> bytes;
		std::uint64_t version = 1;
		std::uint64_t boundVersion = 0;
		View bound;
		Microsoft::WRL::ComPtr<ID3D12Resource> resident;
		std::shared_ptr<const FrameUpload::Ticket> pending;
	};
	Entry& lookup(int handle);
	static void invalidate(Entry& entry);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	std::unordered_map<int, Entry> _entries;
	int _next = 0;
};

} // namespace graphics::directx12
