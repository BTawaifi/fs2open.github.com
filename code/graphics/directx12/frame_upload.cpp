#include "frame_upload.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace graphics::directx12 {
namespace {

constexpr UINT64 PageSize = 1u << 20;
constexpr UINT64 ConstantAlignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
constexpr UINT64 MaxConstantBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16ull;

UINT64 alignUp(UINT64 value, UINT64 alignment)
{
	if (!alignment || (alignment & (alignment - 1)) || value > std::numeric_limits<UINT64>::max() - (alignment - 1)) {
		throw std::invalid_argument("Invalid D3D12 upload alignment or size");
	}
	return (value + alignment - 1) & ~(alignment - 1);
}

} // namespace

FrameUpload::Page::Page(ID3D12Device* device, UINT64 pageSize)
	: capacity(pageSize)
{
	D3D12_HEAP_PROPERTIES props{};
	props.Type = D3D12_HEAP_TYPE_UPLOAD;
	props.CreationNodeMask = 1;
	props.VisibleNodeMask = 1;

	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = pageSize;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	check(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
		nullptr, IID_PPV_ARGS(resource.GetAddressOf())), "Allocate D3D12 transient upload page");
	void* address = nullptr;
	const D3D12_RANGE noRead{0, 0};
	check(resource->Map(0, &noRead, &address), "Persistently map D3D12 upload page");
	mapping = static_cast<std::uint8_t*>(address);
	gpu = resource->GetGPUVirtualAddress();
}

FrameUpload::Page::~Page()
{
	if (mapping) {
		// Pages stay mapped until all commands are retired. Null written range
		// conservatively covers all earlier frames that used this page.
		resource->Unmap(0, nullptr);
	}
}

FrameUpload::FrameUpload(ID3D12Device* device) : _device(device)
{
	if (!_device) {
		throw std::invalid_argument("D3D12 frame upload requires a device");
	}
}

void FrameUpload::begin(UINT slot)
{
	if (_slot != SwapChain::BufferCount || slot >= SwapChain::BufferCount) {
		throw std::logic_error("Invalid D3D12 transient upload frame slot");
	}
	_slot = slot;
	_activePage = 0;
	for (auto& page : _pages[slot]) {
		page->used = 0;
	}
}

void FrameUpload::seal() noexcept
{
	_slot = SwapChain::BufferCount;
}

FrameUpload::Slice FrameUpload::allocate(UINT64 size, UINT64 alignment)
{
	if (_slot >= SwapChain::BufferCount) {
		throw std::logic_error("D3D12 upload requested outside an acquired frame");
	}
	if (!size || size > std::numeric_limits<SIZE_T>::max() || alignment > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) {
		throw std::invalid_argument("Invalid D3D12 transient upload request size or alignment");
	}
	const auto required = alignUp(size, alignment);
	auto& pages = _pages[_slot];
	for (; _activePage < pages.size(); ++_activePage) {
		auto& page = *pages[_activePage];
		const UINT64 offset = alignUp(page.used, alignment);
		if (offset <= page.capacity && size <= page.capacity - offset) {
			page.used = offset + size;
			return {page.mapping + static_cast<SIZE_T>(offset), page.resource.Get(), page.gpu + offset, offset, size};
		}
	}
	const auto capacity = std::max(PageSize, required);
	auto page = std::make_unique<Page>(_device.Get(), capacity);
	page->used = size;
	const Slice slice{page->mapping, page->resource.Get(), page->gpu, 0, size};
	pages.push_back(std::move(page));
	return slice;
}

FrameUpload::Slice FrameUpload::uploadConstants(const void* data, UINT64 bytes)
{
	if (!data || !bytes || bytes > MaxConstantBytes) {
		throw std::invalid_argument("Invalid D3D12 constant-buffer data");
	}
	const auto padded = alignUp(bytes, ConstantAlignment);
	auto slice = allocate(padded, ConstantAlignment);
	std::memcpy(slice.cpu, data, static_cast<SIZE_T>(bytes));
	std::memset(slice.cpu + bytes, 0, static_cast<SIZE_T>(padded - bytes));
	return slice;
}

} // namespace graphics::directx12
