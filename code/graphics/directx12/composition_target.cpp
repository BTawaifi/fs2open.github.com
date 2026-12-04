#include "composition_target.h"

namespace graphics::directx12 {
namespace {

constexpr std::array<float, 4> Clear{0, 0, 0, 1};
constexpr auto Sample = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
constexpr auto Write = D3D12_RESOURCE_STATE_RENDER_TARGET;

} // namespace

CompositionTarget::CompositionTarget(ID3D12Device* device, UINT width, UINT height)
	: _width(width), _height(height)
{
	if (!device || !width || !height) {
		throw std::invalid_argument("D3D12 composition requires a device and nonzero extent");
	}
	D3D12_DESCRIPTOR_HEAP_DESC descriptors{};
	descriptors.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	descriptors.NumDescriptors = 1;
	check(device->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(_heap.GetAddressOf())),
		"Create D3D12 composition RTV heap");
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC image{};
	image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	image.Width = width;
	image.Height = height;
	image.DepthOrArraySize = image.MipLevels = 1;
	image.Format = Format;
	image.SampleDesc.Count = 1;
	image.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	D3D12_CLEAR_VALUE clear{};
	clear.Format = Format;
	for (std::size_t i = 0; i < Clear.size(); ++i) {
		clear.Color[i] = Clear[i];
	}
	check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &image, Sample, &clear,
		IID_PPV_ARGS(_image.GetAddressOf())), "Allocate D3D12 display-referred composition target");
	device->CreateRenderTargetView(_image.Get(), nullptr, _heap->GetCPUDescriptorHandleForHeapStart());
}

void CompositionTarget::barrier(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES before,
	D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER transition{};
	transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	transition.Transition = {_image.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
	list->ResourceBarrier(1, &transition);
}

void CompositionTarget::begin(ID3D12GraphicsCommandList* list)
{
	if (!list || _active) {
		throw std::logic_error("D3D12 composition requires a command list and no open composition pass");
	}
	barrier(list, Sample, Write);
	const auto handle = _heap->GetCPUDescriptorHandleForHeapStart();
	list->OMSetRenderTargets(1, &handle, FALSE, nullptr);
	list->ClearRenderTargetView(handle, Clear.data(), 0, nullptr);
	_active = list;
}

FullscreenPass::Target CompositionTarget::writable(ID3D12GraphicsCommandList* list) const
{
	if (!list || list != _active) {
		throw std::logic_error("D3D12 composition requires its active command list");
	}
	return {_image.Get(), _heap->GetCPUDescriptorHandleForHeapStart(), _width, _height};
}

FullscreenPass::Source CompositionTarget::end(ID3D12GraphicsCommandList* list)
{
	writable(list);
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	barrier(list, Write, Sample);
	_active = nullptr;
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = Format;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MipLevels = 1;
	return {_image.Get(), view};
}

} // namespace graphics::directx12
