#pragma once

#include "device.h"

#include <array>
#include <memory>
#include <vector>
#include <unordered_set>

namespace graphics::directx12 {

// CPU-write-only upload pages for transient model, UI, and uniform data.
// A slot is reset only after the swap chain has waited the slot's fence.
class FrameUpload {
public:
	struct Slice {
		std::uint8_t* cpu = nullptr;
		ID3D12Resource* resource = nullptr;
		D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
		UINT64 offset = 0;
		UINT64 size = 0;
	};

	enum class SubmissionState { Recording, Submitted, Discarded };
	struct Ticket {
		SubmissionState state = SubmissionState::Recording;
	};

	explicit FrameUpload(ID3D12Device* device);
	~FrameUpload();
	FrameUpload(const FrameUpload&) = delete;
	FrameUpload& operator=(const FrameUpload&) = delete;

	void begin(UINT slot);
	// Call finish(true) exactly after ExecuteCommandLists accepted the list,
	// regardless of Present status; finish(false) for a discarded list.
	void finish(bool submitted) noexcept;
	// The real queue accepted a prefix. Resolve its tickets without
	// reclaiming storage or ending this frame slot for the resumed suffix.
	void commitPrefix() noexcept;
	void retain(ID3D12DeviceChild* object);
	std::shared_ptr<const Ticket> ticket();
	bool owns(const std::shared_ptr<const Ticket>& ticket) const noexcept;
	Slice allocate(UINT64 size, UINT64 alignment);
	Slice uploadConstants(const void* data, UINT64 bytes);

private:
	struct Page {
		Page(ID3D12Device* device, UINT64 pageSize);
		~Page();
		Page(const Page&) = delete;
		Page& operator=(const Page&) = delete;

		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		std::uint8_t* mapping = nullptr;
		D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
		UINT64 capacity = 0;
		UINT64 used = 0;
	};

	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	std::array<std::vector<std::unique_ptr<Page>>, SwapChain::BufferCount> _pages;
	struct Resources {
		std::unordered_set<ID3D12DeviceChild*> seen;
		std::vector<Microsoft::WRL::ComPtr<ID3D12DeviceChild>> retained;
	};
	std::array<Resources, SwapChain::BufferCount> _resources;
	std::shared_ptr<Ticket> _ticket;
	UINT _slot = SwapChain::BufferCount;
	std::size_t _activePage = 0;
};

} // namespace graphics::directx12
