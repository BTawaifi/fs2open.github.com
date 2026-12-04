#include "frame_descriptors.h"

namespace graphics::directx12 {
namespace {
constexpr auto ResourceType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
constexpr auto SamplerType = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;

Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> makeHeap(ID3D12Device* device,
	D3D12_DESCRIPTOR_HEAP_TYPE type, UINT capacity)
{
	D3D12_DESCRIPTOR_HEAP_DESC desc{};
	desc.Type = type;
	desc.NumDescriptors = capacity;
	desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.GetAddressOf())),
		"Create retained D3D12 frame descriptor heap page");
	return heap;
}
} // namespace

FrameDescriptors::FrameDescriptors(ID3D12Device* device) : _device(device)
{
	if (!device) {
		throw std::invalid_argument("D3D12 shader descriptors require a device");
	}
	_stride = device->GetDescriptorHandleIncrementSize(ResourceType);
	_samplerStride = device->GetDescriptorHandleIncrementSize(SamplerType);
}

void FrameDescriptors::begin(UINT slot)
{
	if (_slot < SwapChain::BufferCount || slot >= SwapChain::BufferCount) {
		throw std::logic_error("Invalid D3D12 descriptor frame slot");
	}
	_slot = slot;
	++_epoch;
	_activePage = 0;
	for (auto& page : _pages[_slot]) {
		page.used = page.usedSamplers = 0;
	}
}

void FrameDescriptors::seal() noexcept
{
	_slot = SwapChain::BufferCount;
}

FrameDescriptors::Page& FrameDescriptors::page(std::size_t index)
{
	auto& pages = _pages[_slot];
	if (index == pages.size()) {
		Page next;
		next.resources = makeHeap(_device.Get(), ResourceType, Capacity);
		next.samplers = makeHeap(_device.Get(), SamplerType, SamplerCapacity);
		pages.push_back(std::move(next));
	}
	return pages.at(index);
}

FrameDescriptors::Slot FrameDescriptors::take(ID3D12DescriptorHeap* heap, UINT stride, UINT& used, UINT count) const
{
	if (!count) {
		return {};
	}
	Slot result{heap->GetCPUDescriptorHandleForHeapStart(), heap->GetGPUDescriptorHandleForHeapStart(),
		heap, this, _epoch, _activePage};
	const auto position = static_cast<UINT64>(stride) * used;
	result.cpu.ptr += static_cast<SIZE_T>(position);
	result.gpu.ptr += position;
	used += count;
	return result;
}

FrameDescriptors::Slot FrameDescriptors::allocate(UINT count)
{
	if (!count) {
		throw std::invalid_argument("Cannot reserve an empty D3D12 descriptor range");
	}
	return reserve(count, 0).resources;
}

FrameDescriptors::Reservation FrameDescriptors::reserve(UINT resources, UINT samplers)
{
	if (_slot >= SwapChain::BufferCount) {
		throw std::logic_error("D3D12 descriptor heap requested outside a frame");
	}
	if (resources > Capacity || samplers > SamplerCapacity) {
		throw std::length_error("A single D3D12 draw exceeds a descriptor page");
	}
	if (!resources && !samplers) {
		return {};
	}
	auto* current = &page(_activePage);
	if (resources > Capacity - current->used || samplers > SamplerCapacity - current->usedSamplers) {
		current = &page(_activePage + 1);
		++_activePage;
	}
	return {take(current->resources.Get(), _stride, current->used, resources),
		take(current->samplers.Get(), _samplerStride, current->usedSamplers, samplers)};
}

bool FrameDescriptors::owns(const Slot& slot) const noexcept
{
	return _slot < SwapChain::BufferCount && slot.heap && slot.owner == this && slot.epoch == _epoch;
}

} // namespace graphics::directx12
