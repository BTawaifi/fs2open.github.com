#include "shadow_cascades.h"

namespace graphics::directx12 {
namespace {
constexpr auto SampleState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
}

ShadowCascades::ShadowCascades(ID3D12Device* device, UINT size, UINT cascades)
	: _size(size), _cascades(cascades), _descriptorStep(0)
{
	if (!device || !size || size > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || !cascades ||
		cascades > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION) {
		throw std::invalid_argument("Invalid D3D12 shadow cascade resource dimensions");
	}
	D3D12_RESOURCE_DESC image{};
	image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	image.Width = image.Height = size;
	image.DepthOrArraySize = static_cast<UINT16>(cascades);
	image.MipLevels = 1;
	image.Format = DXGI_FORMAT_R32_TYPELESS;
	image.SampleDesc.Count = 1;
	image.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_CLEAR_VALUE clear{};
	clear.Format = DepthFormat;
	clear.DepthStencil.Depth = 1;
	check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &image, SampleState, &clear,
		IID_PPV_ARGS(_image.GetAddressOf())), "Allocate D3D12 shadow cascade depth array");
	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
	heapDesc.NumDescriptors = cascades;
	check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(_views.GetAddressOf())), "Create D3D12 shadow cascade DSVs");
	_descriptorStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	D3D12_DEPTH_STENCIL_VIEW_DESC view{};
	view.Format = DepthFormat;
	view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
	view.Texture2DArray.ArraySize = 1;
	for (UINT i = 0; i < cascades; ++i) {
		view.Texture2DArray.FirstArraySlice = i;
		device->CreateDepthStencilView(_image.Get(), &view, dsv(i));
	}
}

void ShadowCascades::begin(const SwapChain::Recording& frame, FrameUpload& upload)
{
	if (!frame.commands || (_writing && _ticket->state != FrameUpload::SubmissionState::Discarded)) {
		throw std::logic_error("Native cascade writer needs no open pass unless its list was discarded");
	}
	const auto ticket = upload.ticket();
	upload.retain(_image.Get());
	upload.retain(_views.Get());
	_ticket = ticket;
	_list = frame.commands;
	_writing = true;
	_list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	transition(SampleState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	for (UINT i = 0; i < _cascades; ++i) {
		_list->ClearDepthStencilView(dsv(i), D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);
	}
}

void ShadowCascades::bind(const SwapChain::Recording& frame, const FrameUpload& upload, UINT slice)
{
	if (!_writing || !matches(frame, upload) || slice >= _cascades) {
		throw std::logic_error("Native cascade slice does not belong to the current writer");
	}
	const auto size = static_cast<float>(_size);
	const D3D12_VIEWPORT viewport{0, 0, size, size, 0, 1};
	const D3D12_RECT rectangle{0, 0, static_cast<LONG>(_size), static_cast<LONG>(_size)};
	const auto view = dsv(slice);
	_list->OMSetRenderTargets(0, nullptr, FALSE, &view);
	_list->RSSetViewports(1, &viewport);
	_list->RSSetScissorRects(1, &rectangle);
}

void ShadowCascades::end(const SwapChain::Recording& frame, const FrameUpload& upload)
{
	if (!_writing || !matches(frame, upload)) {
		throw std::logic_error("Native cascade writer does not match current recording");
	}
	_list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	transition(D3D12_RESOURCE_STATE_DEPTH_WRITE, SampleState);
	_writing = false;
}

std::optional<ShadowCascades::SampledDepth> ShadowCascades::sampled(const SwapChain::Recording& frame,
	const FrameUpload& upload) const noexcept
{
	if (_writing || !matches(frame, upload)) {
		return std::nullopt;
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = SampleFormat;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2DArray.MipLevels = 1;
	view.Texture2DArray.ArraySize = _cascades;
	return SampledDepth{_image.Get(), view};
}

bool ShadowCascades::matches(const SwapChain::Recording& frame, const FrameUpload& upload) const noexcept
{
	return frame.commands && frame.commands == _list && upload.owns(_ticket);
}

void ShadowCascades::transition(D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) const
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {_image.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
	_list->ResourceBarrier(1, &barrier);
}

D3D12_CPU_DESCRIPTOR_HANDLE ShadowCascades::dsv(UINT slice) const noexcept
{
	auto handle = _views->GetCPUDescriptorHandleForHeapStart();
	handle.ptr += static_cast<SIZE_T>(slice) * _descriptorStep;
	return handle;
}

D3D12_SAMPLER_DESC ShadowCascades::rawSampler() noexcept
{
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxAnisotropy = 1;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	return sampler;
}

D3D12_SAMPLER_DESC ShadowCascades::comparisonSampler() noexcept
{
	auto sampler = rawSampler();
	sampler.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
	return sampler;
}

} // namespace graphics::directx12
