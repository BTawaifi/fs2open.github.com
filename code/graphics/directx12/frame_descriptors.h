#pragma once

#include "device.h"

#include <vector>

namespace graphics::directx12 {

// Paired shader-visible resource/sampler pages, held per in-flight frame.
// A draw reserves both ranges on the same page before publishing either;
// rolling over can never split one draw across incompatible heaps.
class FrameDescriptors {
public:
	static constexpr UINT Capacity = 4096;
	static constexpr UINT SamplerCapacity = 2048;

	struct Slot {
		D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
		D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
		ID3D12DescriptorHeap* heap = nullptr;
		const FrameDescriptors* owner = nullptr;
		UINT64 epoch = 0;
		std::size_t pageIndex = 0;
	};
	struct Reservation { Slot resources, samplers; };

	explicit FrameDescriptors(ID3D12Device* device);
	FrameDescriptors(const FrameDescriptors&) = delete;
	FrameDescriptors& operator=(const FrameDescriptors&) = delete;

	void begin(UINT slot);
	void seal() noexcept;
	Slot allocate(UINT count = 1);
	Reservation reserve(UINT resources, UINT samplers);
	bool owns(const Slot& slot) const noexcept;

private:
	struct Page {
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> resources, samplers;
		UINT used = 0;
		UINT usedSamplers = 0;
	};
	Page& page(std::size_t index);
	Slot take(ID3D12DescriptorHeap* heap, UINT stride, UINT& used, UINT count) const;
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	std::array<std::vector<Page>, SwapChain::BufferCount> _pages;
	UINT _slot = SwapChain::BufferCount;
	std::size_t _activePage = 0;
	UINT64 _epoch = 0;
	UINT _stride;
	UINT _samplerStride;
};

} // namespace graphics::directx12
