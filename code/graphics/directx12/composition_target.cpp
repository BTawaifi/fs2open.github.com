#include "composition_target.h"

namespace graphics::directx12 {
namespace {

constexpr std::array<float, 4> Clear{0, 0, 0, 1};
constexpr auto Sample = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
constexpr auto Write = D3D12_RESOURCE_STATE_RENDER_TARGET;

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER result{};
	result.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	result.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
	return result;
}

D3D12_SHADER_RESOURCE_VIEW_DESC compositionView()
{
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = CompositionTarget::Format;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MipLevels = 1;
	return view;
}

} // namespace

std::optional<FullscreenPass::Source> SavedFrame::source(FrameUpload& upload) const
{
	if (!_ticket || (_ticket->state != FrameUpload::SubmissionState::Submitted && !upload.owns(_ticket))) {
		return std::nullopt;
	}
	// Logical screen free or replacement does not release in-flight GPU work.
	upload.retain(_image.Get());
	return FullscreenPass::Source{_image.Get(), compositionView()};
}

CompositionTarget::CompositionTarget(ID3D12Device* device, UINT width, UINT height)
	: _device(device), _width(width), _height(height)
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

void CompositionTarget::begin(ID3D12GraphicsCommandList* list, bool clear)
{
	if (!list || _active) {
		throw std::logic_error("D3D12 composition requires a command list and no open composition pass");
	}
	barrier(list, Sample, Write);
	const auto handle = _heap->GetCPUDescriptorHandleForHeapStart();
	list->OMSetRenderTargets(1, &handle, FALSE, nullptr);
	if (clear) {
		list->ClearRenderTargetView(handle, Clear.data(), 0, nullptr);
	}
	_active = list;
	_depthCleared = false;
}

void CompositionTarget::resumeAfterReadback(ID3D12GraphicsCommandList* list)
{
	const bool preserveDepth = _depthCleared;
	begin(list, false);
	_depthCleared = preserveDepth;
}

FullscreenPass::Target CompositionTarget::writable(ID3D12GraphicsCommandList* list) const
{
	if (!list || list != _active) {
		throw std::logic_error("D3D12 composition requires its active command list");
	}
	return {_image.Get(), _heap->GetCPUDescriptorHandleForHeapStart(), _width, _height};
}

D3D12_CPU_DESCRIPTOR_HANDLE CompositionTarget::useDepth(ID3D12GraphicsCommandList* list)
{
	writable(list);
	if (!_depth) {
		// Publish the depth resource and its view together. Failed creation
		// must not leave a half-initialized persistent composition target.
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> descriptors;
		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
		heapDesc.NumDescriptors = 1;
		check(_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(descriptors.GetAddressOf())),
			"Create D3D12 composition DSV heap");
		Microsoft::WRL::ComPtr<ID3D12Resource> depth;
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		heap.CreationNodeMask = heap.VisibleNodeMask = 1;
		D3D12_RESOURCE_DESC image{};
		image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		image.Width = _width;
		image.Height = _height;
		image.DepthOrArraySize = image.MipLevels = 1;
		image.Format = DepthFormat;
		image.SampleDesc.Count = 1;
		image.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
		D3D12_CLEAR_VALUE clear{};
		clear.Format = DepthFormat;
		clear.DepthStencil.Depth = 1.0f;
		check(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &image,
			D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, IID_PPV_ARGS(depth.GetAddressOf())),
			"Allocate D3D12 composition preview depth/stencil");
		_device->CreateDepthStencilView(depth.Get(), nullptr, descriptors->GetCPUDescriptorHandleForHeapStart());
		_depth = std::move(depth);
		_depthHeap = std::move(descriptors);
	}
	const auto view = _depthHeap->GetCPUDescriptorHandleForHeapStart();
	if (!_depthCleared) {
		// Initialize before the first preview only, so a previous frame or
		// discarded recording cannot affect this frame's depth or stencil.
		list->ClearDepthStencilView(view, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
		_depthCleared = true;
	}
	return view;
}

D3D12_CPU_DESCRIPTOR_HANDLE CompositionTarget::activeDepth() const noexcept
{
	return _active && _depthCleared ? _depthHeap->GetCPUDescriptorHandleForHeapStart()
		: D3D12_CPU_DESCRIPTOR_HANDLE{};
}

std::unique_ptr<SavedFrame> CompositionTarget::captureSaved(ID3D12GraphicsCommandList* list, FrameUpload& upload) const
{
	if (!list || (_active && _active != list)) {
		throw std::logic_error("D3D12 cannot save composition from a different recording");
	}
	auto snapshot = std::unique_ptr<SavedFrame>(new SavedFrame);
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	auto image = _image->GetDesc();
	image.Flags = D3D12_RESOURCE_FLAG_NONE;
	check(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &image, D3D12_RESOURCE_STATE_COPY_DEST,
		nullptr, IID_PPV_ARGS(snapshot->_image.GetAddressOf())), "Allocate D3D12 saved composition");
	// Allocate and pin both images before recording barriers. The source
	// layout returns to its original state on both ordered paths.
	snapshot->_ticket = upload.ticket();
	upload.retain(snapshot->_image.Get());
	upload.retain(_image.Get());
	const auto sourceState = _active ? Write : Sample;
	if (_active) {
		list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	}
	const auto read = transition(_image.Get(), sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);
	list->ResourceBarrier(1, &read);
	list->CopyResource(snapshot->_image.Get(), _image.Get());
	const D3D12_RESOURCE_BARRIER copied[]{
		transition(snapshot->_image.Get(), D3D12_RESOURCE_STATE_COPY_DEST, Sample),
		transition(_image.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState),
	};
	list->ResourceBarrier(2, copied);
	if (_active) {
		const auto color = _heap->GetCPUDescriptorHandleForHeapStart();
		const auto depth = activeDepth();
		list->OMSetRenderTargets(1, &color, FALSE, depth.ptr ? &depth : nullptr);
	}
	return snapshot;
}

FullscreenPass::Source CompositionTarget::end(ID3D12GraphicsCommandList* list)
{
	writable(list);
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	barrier(list, Write, Sample);
	_active = nullptr;
	return {_image.Get(), compositionView()};
}

} // namespace graphics::directx12
