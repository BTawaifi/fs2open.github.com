#pragma once

#include "device.h"

namespace graphics::directx12 {

// One shader-visible CBV/SRV/UAV heap per in-flight slot. The heap for a
// frame is never switched or rewritten before its submission fence retires.
class FrameDescriptors {
public:
	static constexpr UINT Capacity = 4096;
	static constexpr UINT SamplerCapacity = 2048;

	struct Slot {
		D3D12_CPU_DESCRIPTOR_HANDLE cpu;
		D3D12_GPU_DESCRIPTOR_HANDLE gpu;
	};

	explicit FrameDescriptors(ID3D12Device* device);
	FrameDescriptors(const FrameDescriptors&) = delete;
	FrameDescriptors& operator=(const FrameDescriptors&) = delete;

	void begin(UINT slot);
	void seal() noexcept;
	Slot allocate(UINT count = 1);
	Slot allocateSamplers(UINT count);
	ID3D12DescriptorHeap* heap() const;
	ID3D12DescriptorHeap* samplerHeap() const;

private:
	std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>, SwapChain::BufferCount> _heaps;
	std::array<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>, SwapChain::BufferCount> _samplers;
	UINT _slot = SwapChain::BufferCount;
	UINT _used = 0;
	UINT _usedSamplers = 0;
	UINT _stride;
	UINT _samplerStride;
};

} // namespace graphics::directx12
