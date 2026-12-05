#include "scene_targets.h"

#include <iterator>

namespace graphics::directx12 {
namespace {

constexpr DXGI_FORMAT Hdr = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT DepthResource = DXGI_FORMAT_R24G8_TYPELESS;
constexpr DXGI_FORMAT DepthSample = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
constexpr auto SamplingState = static_cast<D3D12_RESOURCE_STATES>(
	D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
constexpr std::array<DXGI_FORMAT, SceneTargets::ColorCount> Formats{
	Hdr, Hdr, Hdr, DXGI_FORMAT_R8G8B8A8_UNORM, Hdr, Hdr,
};
// Match the explicit-renderer scene start in VulkanRendererLoop.cpp.
constexpr std::array<std::array<float, 4>, SceneTargets::ColorCount> Defaults{{
	{0, 0, 0, 1}, {0, 0, 0, 0}, {0, 0, 0, 0},
	{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0},
}};

D3D12_RESOURCE_DESC texture(UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags)
{
	D3D12_RESOURCE_DESC d{};
	d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	d.Width = width;
	d.Height = height;
	d.DepthOrArraySize = 1;
	d.MipLevels = 1;
	d.Format = format;
	d.SampleDesc.Count = 1;
	d.Flags = flags;
	return d;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* target, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER b{};
	b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	b.Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
	return b;
}

} // namespace

SceneTargets::SceneTargets(ID3D12Device* device, UINT width, UINT height)
	: _device(device), _width(width), _height(height)
{
	if (!device || !width || !height) {
		throw std::invalid_argument("D3D12 scene targets require a device and nonzero extent");
	}

	D3D12_DESCRIPTOR_HEAP_DESC desc{};
	desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	desc.NumDescriptors = ColorCount;
	check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(_rtvs.GetAddressOf())), "Create D3D12 scene color descriptor heap");
	desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
	desc.NumDescriptors = 1;
	check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(_dsv.GetAddressOf())), "Create D3D12 scene depth descriptor heap");

	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = 1;
	heap.VisibleNodeMask = 1;
	auto rtv = _rtvs->GetCPUDescriptorHandleForHeapStart();
	const auto stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	for (UINT i = 0; i < ColorCount; ++i, rtv.ptr += stride) {
		const auto attachment = texture(width, height, Formats[i], D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		D3D12_CLEAR_VALUE optimized{};
		optimized.Format = Formats[i];
		for (UINT channel = 0; channel < 4; ++channel) {
			optimized.Color[channel] = Defaults[i][channel];
		}
		check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &attachment, SamplingState, &optimized,
			IID_PPV_ARGS(_colors[i].GetAddressOf())), "Allocate D3D12 scene color surface");
		device->CreateRenderTargetView(_colors[i].Get(), nullptr, rtv);
		_colorHandles[i] = rtv;
	}

	const auto depth = texture(width, height, DepthResource, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
	D3D12_CLEAR_VALUE depthClear{};
	depthClear.Format = DepthFormat;
	depthClear.DepthStencil = {1.0f, 0};
	check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &depth, SamplingState, &depthClear,
		IID_PPV_ARGS(_depth.GetAddressOf())), "Allocate sampleable D3D12 scene depth/stencil surface");
	D3D12_DEPTH_STENCIL_VIEW_DESC view{};
	view.Format = DepthFormat;
	view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
	_depthHandle = _dsv->GetCPUDescriptorHandleForHeapStart();
	device->CreateDepthStencilView(_depth.Get(), &view, _depthHandle);
}

void SceneTargets::beginGeometry(ID3D12GraphicsCommandList* list, bool clear)
{
	if (_active || !list) {
		throw std::logic_error("Cannot start a second D3D12 scene geometry pass");
	}
	std::array<D3D12_RESOURCE_BARRIER, ColorCount + 1> barriers{};
	for (UINT i = 0; i < ColorCount; ++i) {
		barriers[i] = transition(_colors[i].Get(), SamplingState, D3D12_RESOURCE_STATE_RENDER_TARGET);
	}
	barriers.back() = transition(_depth.Get(), SamplingState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	list->OMSetRenderTargets(ColorCount, _colorHandles.data(), FALSE, &_depthHandle);
	if (clear) {
		for (UINT i = 0; i < ColorCount; ++i) {
			list->ClearRenderTargetView(_colorHandles[i], Defaults[i].data(), 0, nullptr);
		}
		list->ClearDepthStencilView(_depthHandle, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
	}
	_active = list;
	_effectReady = false;
}

void SceneTargets::endGeometry(ID3D12GraphicsCommandList* list)
{
	if (!list || list != _active) {
		throw std::logic_error("Cannot end a D3D12 scene pass on another command list");
	}
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	std::array<D3D12_RESOURCE_BARRIER, ColorCount + 1> barriers{};
	for (UINT i = 0; i < ColorCount; ++i) {
		barriers[i] = transition(_colors[i].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, SamplingState);
	}
	barriers.back() = transition(_depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, SamplingState);
	list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	_active = nullptr;
	_effectReady = false;
}

void SceneTargets::captureEffectSnapshot(ID3D12GraphicsCommandList* list)
{
	if (!list || list != _active) {
		throw std::logic_error("D3D12 effect snapshots require the active scene command list");
	}
	if (!_effect) {
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		heap.CreationNodeMask = 1;
		heap.VisibleNodeMask = 1;
		const auto desc = texture(_width, _height, Hdr, D3D12_RESOURCE_FLAG_NONE);
		check(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, SamplingState, nullptr,
			IID_PPV_ARGS(_effect.GetAddressOf())), "Allocate D3D12 HDR scene effect snapshot");
	}

	// The scene color is still bound for writes when the engine requests
	// this copy. Order those writes and any reads of the previous snapshot
	// before copying; afterwards restore the HDR attachments without clears.
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	auto* scene = _colors[static_cast<UINT>(Color::Scene)].Get();
	const D3D12_RESOURCE_BARRIER before[]{
		transition(scene, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
		transition(_effect.Get(), SamplingState, D3D12_RESOURCE_STATE_COPY_DEST),
	};
	list->ResourceBarrier(static_cast<UINT>(std::size(before)), before);
	list->CopyResource(_effect.Get(), scene);
	const D3D12_RESOURCE_BARRIER after[]{
		transition(scene, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
		transition(_effect.Get(), D3D12_RESOURCE_STATE_COPY_DEST, SamplingState),
	};
	list->ResourceBarrier(static_cast<UINT>(std::size(after)), after);
	list->OMSetRenderTargets(ColorCount, _colorHandles.data(), FALSE, &_depthHandle);
	_effectReady = true;
}

std::optional<SceneTargets::SampledColor> SceneTargets::sampledEffectSnapshot(ID3D12GraphicsCommandList* list) const
{
	if (!list || list != _active || !_effectReady) {
		return std::nullopt;
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = Hdr;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MipLevels = 1;
	return SampledColor{_effect.Get(), view};
}

DXGI_FORMAT SceneTargets::colorFormat(Color color)
{
	return Formats.at(static_cast<UINT>(color));
}

SceneTargets::WritableViews SceneTargets::sceneGeometryViews(ID3D12GraphicsCommandList* list) const
{
	if (!list || _active != list) {
		throw std::logic_error("D3D12 scene render targets require their active command list");
	}
	return {_colorHandles[static_cast<UINT>(Color::Scene)], _depthHandle, _width, _height};
}

SceneTargets::SampledColor SceneTargets::sampledColor(Color color) const
{
	if (_active) {
		throw std::logic_error("Cannot sample D3D12 scene colors during geometry writes");
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = colorFormat(color);
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MipLevels = 1;
	return {_colors.at(static_cast<UINT>(color)).Get(), view};
}

void SceneTargets::colorView(Color color, D3D12_CPU_DESCRIPTOR_HANDLE slot) const
{
	const auto sampled = sampledColor(color);
	_device->CreateShaderResourceView(sampled.image, &sampled.view, slot);
}

void SceneTargets::depthView(D3D12_CPU_DESCRIPTOR_HANDLE slot) const
{
	if (_active) {
		throw std::logic_error("Cannot sample D3D12 scene depth during geometry writes");
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = DepthSample;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MipLevels = 1;
	_device->CreateShaderResourceView(_depth.Get(), &view, slot);
}

} // namespace graphics::directx12
