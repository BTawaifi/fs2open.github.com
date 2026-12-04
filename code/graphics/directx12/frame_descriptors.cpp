#include "frame_descriptors.h"

namespace graphics::directx12 {
namespace {
constexpr auto HeapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
} // namespace

FrameDescriptors::FrameDescriptors(ID3D12Device* device)
{
	if (!device) {
		throw std::invalid_argument("D3D12 shader descriptors require a device");
	}
	_stride = device->GetDescriptorHandleIncrementSize(HeapType);
	D3D12_DESCRIPTOR_HEAP_DESC desc{};
	desc.Type = HeapType;
	desc.NumDescriptors = Capacity;
	desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	for (auto& heap : _heaps) {
		check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.GetAddressOf())), "Create per-frame D3D12 descriptor heap");
	}
	desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
	desc.NumDescriptors = SamplerCapacity;
	_samplerStride = device->GetDescriptorHandleIncrementSize(desc.Type);
	for (auto& heap : _samplers) {
		check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.GetAddressOf())), "Create per-frame D3D12 sampler heap");
	}
}

void FrameDescriptors::begin(UINT slot)
{
	if (_slot < SwapChain::BufferCount || slot >= SwapChain::BufferCount) {
		throw std::logic_error("Invalid D3D12 descriptor frame slot");
	}
	_slot = slot;
	_used = 0;
	_usedSamplers = 0;
}

void FrameDescriptors::seal() noexcept
{
	_slot = SwapChain::BufferCount;
}

ID3D12DescriptorHeap* FrameDescriptors::heap() const
{
	if (_slot >= SwapChain::BufferCount) {
		throw std::logic_error("D3D12 descriptor heap requested outside a frame");
	}
	return _heaps[_slot].Get();
}

FrameDescriptors::Slot FrameDescriptors::allocate(UINT count)
{
	auto* current = heap();
	if (!count || count > Capacity - _used) {
		throw std::length_error("D3D12 per-frame descriptor heap exhausted");
	}
	Slot result{current->GetCPUDescriptorHandleForHeapStart(), current->GetGPUDescriptorHandleForHeapStart()};
	const auto position = static_cast<UINT64>(_stride) * _used;
	result.cpu.ptr += static_cast<SIZE_T>(position);
	result.gpu.ptr += position;
	_used += count;
	return result;
}

ID3D12DescriptorHeap* FrameDescriptors::samplerHeap() const
{
	if (_slot >= SwapChain::BufferCount) {
		throw std::logic_error("D3D12 sampler heap requested outside a frame");
	}
	return _samplers[_slot].Get();
}

FrameDescriptors::Slot FrameDescriptors::allocateSamplers(UINT count)
{
	auto* current = samplerHeap();
	if (!count || count > SamplerCapacity - _usedSamplers) {
		throw std::length_error("D3D12 per-frame sampler heap exhausted");
	}
	Slot result{current->GetCPUDescriptorHandleForHeapStart(), current->GetGPUDescriptorHandleForHeapStart()};
	const auto position = static_cast<UINT64>(_samplerStride) * _usedSamplers;
	result.cpu.ptr += static_cast<SIZE_T>(position);
	result.gpu.ptr += position;
	_usedSamplers += count;
	return result;
}

} // namespace graphics::directx12
