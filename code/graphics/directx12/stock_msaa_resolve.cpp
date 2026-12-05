#include "stock_msaa_resolve.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace graphics::directx12 {
namespace {
constexpr DXGI_FORMAT Hdr = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT DepthResource = DXGI_FORMAT_R24G8_TYPELESS;
constexpr DXGI_FORMAT DepthWrite = DXGI_FORMAT_D24_UNORM_S8_UINT;
constexpr DXGI_FORMAT DepthRead = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
constexpr std::array <DXGI_FORMAT, StockMsaaResolve::ColorCount> Formats{Hdr, Hdr, Hdr, DXGI_FORMAT_R8G8B8A8_UNORM, Hdr};
constexpr ShaderLayout::Register Ranges[]{
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, StockMsaaResolve::ColorCount + 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0, 1},
};
struct Metrics {
	std::int32_t samples;
	float horizontalFov;
};
static_assert(sizeof(Metrics) == 8 && offsetof(Metrics, horizontalFov) == 4);

void requireSampleSupport(ID3D12Device* device, DXGI_FORMAT format, UINT samples)
{
	D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{format, samples, D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0};
	check(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels)),
		"Query stock D3D12 MSAA G-buffer sample count");
	if (!levels.NumQualityLevels) {
		throw HResultError(DXGI_ERROR_UNSUPPORTED, "Stock D3D12 MSAA sample count unavailable for a G-buffer format");
	}
}

bool validAttachment(ID3D12Resource* resource, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS type,
	UINT width, UINT height, UINT samples)
{
	if (!resource) {
		return false;
	}
	const auto desc = resource->GetDesc();
	return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Width == width && desc.Height == height &&
		desc.DepthOrArraySize == 1 && desc.MipLevels == 1 && desc.Format == format &&
		desc.SampleDesc.Count == samples && desc.SampleDesc.Quality == 0 && (desc.Flags & type) == type &&
		(samples == 1 || !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE));
}

D3D12_RESOURCE_BARRIER sampleBarrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
	return barrier;
}
} // namespace

void StockMsaaResolve::requireSupport(ID3D12Device* device, UINT samples)
{
	if (!device || (samples != 4 && samples != 8 && samples != 16)) {
		throw std::invalid_argument("Native stock MSAA requires a device and 4x, 8x or 16x samples");
	}
	for (const auto format : {Hdr, DXGI_FORMAT_R8G8B8A8_UNORM, DepthWrite}) {
		requireSampleSupport(device, format, samples);
	}
	for (const auto format : {Hdr, DXGI_FORMAT_R8G8B8A8_UNORM, DepthRead}) {
		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
		check(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)),
			"Query typed multisample shader loads for stock D3D12 G-buffer");
		if (!(support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD)) {
			throw HResultError(DXGI_ERROR_UNSUPPORTED, "Stock MSAA requires typed Texture2DMS loads, including depth");
		}
	}
}

StockMsaaResolve::StockMsaaResolve(ID3D12Device* device, Shaders shaders)
	: _device(device), _samples(shaders.samples), _layout(device, Ranges, std::size(Ranges))
{
	if ((_samples != 4 && _samples != 8 && _samples != 16) || !shaders.vertex.pShaderBytecode ||
		!shaders.vertex.BytecodeLength || !shaders.pixel.pShaderBytecode || !shaders.pixel.BytecodeLength) {
		throw std::invalid_argument("Stock D3D12 MSAA resolve requires an audited 4, 8 or 16 sample shader pair");
	}
	requireSupport(device, _samples);
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = _layout.signature();
	pso.VS = shaders.vertex;
	pso.PS = shaders.pixel;
	pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pso.RasterizerState.DepthClipEnable = TRUE;
	pso.DepthStencilState.DepthEnable = TRUE;
	pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	pso.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
	pso.DepthStencilState.BackFace = pso.DepthStencilState.FrontFace;
	pso.SampleMask = UINT_MAX;
	pso.SampleDesc.Count = 1;
	pso.DSVFormat = DepthWrite;
	pso.NumRenderTargets = ColorCount;
	pso.BlendState.IndependentBlendEnable = TRUE;
	for (UINT i = 0; i < ColorCount; ++i) {
		pso.RTVFormats[i] = Formats[i];
		auto& output = pso.BlendState.RenderTarget[i];
		output.SrcBlend = output.SrcBlendAlpha = D3D12_BLEND_ONE;
		output.DestBlend = output.DestBlendAlpha = D3D12_BLEND_ZERO;
		output.BlendOp = output.BlendOpAlpha = D3D12_BLEND_OP_ADD;
		output.LogicOp = D3D12_LOGIC_OP_NOOP;
		output.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	}
	check(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(_pipeline.GetAddressOf())),
		"Create stock D3D12 joint G-buffer MSAA resolve pipeline");
}

void StockMsaaResolve::draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const Sources& sources, const Target& target, float horizontalFov) const
{
	if (!list || !target.width || !target.height || target.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		target.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || !std::isfinite(horizontalFov) ||
		horizontalFov <= 0.0f || horizontalFov >= 3.1415927f || !target.dsv.ptr ||
		!validAttachment(sources.depth, DepthResource, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
			target.width, target.height, _samples) ||
		!validAttachment(target.depth, DepthResource, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, target.width, target.height, 1)) {
		throw std::invalid_argument("Invalid native stock MSAA resolve depth/extent/FOV");
	}
	for (UINT i = 0; i < ColorCount; ++i) {
		if (!target.rtvs[i].ptr ||
			!validAttachment(sources.colors[i], Formats[i], D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
				target.width, target.height, _samples) ||
			!validAttachment(target.colors[i], Formats[i], D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, target.width, target.height, 1) ||
			std::find(sources.colors.begin(), sources.colors.begin() + i, sources.colors[i]) != sources.colors.begin() + i ||
			std::find(target.colors.begin(), target.colors.begin() + i, target.colors[i]) != target.colors.begin() + i) {
			throw std::invalid_argument("Invalid or aliased native stock MSAA resolve G-buffer color views");
		}
	}
	// Finish all transient allocations/validations before altering attachment states.
	upload.retain(_pipeline.Get());
	upload.retain(_layout.signature());
	const auto tables = _layout.reserve(descriptors);
	const Metrics metrics{static_cast<std::int32_t>(_samples), horizontalFov};
	const auto block = upload.uploadConstants(&metrics, sizeof(metrics));
	const D3D12_CONSTANT_BUFFER_VIEW_DESC constants{block.gpu, static_cast<UINT>(block.size)};
	_device->CreateConstantBufferView(&constants, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0));
	D3D12_RESOURCE_BARRIER barriers[ColorCount + 1]{};
	for (UINT i = 0; i <= ColorCount; ++i) {
		const bool depth = i == ColorCount;
		auto* source = depth ? sources.depth : sources.colors[i];
		upload.retain(source);
		upload.retain(depth ? target.depth : target.colors[i]);
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = depth ? DepthRead : Formats[i];
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		_device->CreateShaderResourceView(source, &srv, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32 + i));
		barriers[i] = sampleBarrier(source, depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET);
	}
	// _layout.apply validates the active descriptor page before mutating
	// attachment state. texelFetch maps to Texture2DMS.Load: no sampler.
	_layout.apply(list, descriptors, tables);
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	list->ResourceBarrier(ColorCount + 1, barriers);
	const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(target.width), static_cast<float>(target.height), 0, 1};
	const D3D12_RECT scissor{0, 0, static_cast<LONG>(target.width), static_cast<LONG>(target.height)};
	list->OMSetRenderTargets(ColorCount, target.rtvs.data(), FALSE, &target.dsv);
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &scissor);
	list->SetPipelineState(_pipeline.Get());
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->DrawInstanced(3, 1, 0, 0);
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	for (auto& barrier : barriers) {
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	}
	list->ResourceBarrier(ColorCount + 1, barriers);
}

StockMsaaGBuffer::StockMsaaGBuffer(ID3D12Device* device, UINT width, UINT height, UINT samples,
	D3D12_SHADER_BYTECODE copyVertex, D3D12_SHADER_BYTECODE copyPixel)
	: _width(width), _height(height), _samples(samples)
{
	if (!width || !height || width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
		throw std::invalid_argument("Invalid native multisample G-buffer extent");
	}
	StockMsaaResolve::requireSupport(device, samples);
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_DESCRIPTOR_HEAP_DESC views{};
	views.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	views.NumDescriptors = static_cast<UINT>(_colors.size());
	check(device->CreateDescriptorHeap(&views, IID_PPV_ARGS(_rtvs.GetAddressOf())), "Create stock MSAA G-buffer RTV heap");
	auto handle = _rtvs->GetCPUDescriptorHandleForHeapStart();
	const auto stride = device->GetDescriptorHandleIncrementSize(views.Type);
	D3D12_RESOURCE_DESC image{};
	image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	image.Width = width;
	image.Height = height;
	image.DepthOrArraySize = 1;
	image.MipLevels = 1;
	image.SampleDesc.Count = samples;
	image.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	for (UINT i = 0; i < _colors.size(); ++i) {
		image.Format = Formats[i];
		D3D12_CLEAR_VALUE clear{};
		clear.Format = image.Format;
		check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &image, D3D12_RESOURCE_STATE_RENDER_TARGET,
			&clear, IID_PPV_ARGS(_images[i].GetAddressOf())), "Allocate stock MSAA G-buffer color");
		const D3D12_RENDER_TARGET_VIEW_DESC view{image.Format, D3D12_RTV_DIMENSION_TEXTURE2DMS, {}};
		device->CreateRenderTargetView(_images[i].Get(), &view, handle);
		_colors[i] = handle;
		handle.ptr += stride;
	}
	views.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
	views.NumDescriptors = 1;
	check(device->CreateDescriptorHeap(&views, IID_PPV_ARGS(_dsv.GetAddressOf())), "Create stock MSAA G-buffer DSV heap");
	_depthView = _dsv->GetCPUDescriptorHandleForHeapStart();
	image.Format = DepthResource;
	image.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	D3D12_CLEAR_VALUE clearDepth{};
	clearDepth.Format = DepthWrite;
	clearDepth.DepthStencil = {1.0f, 0};
	check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &image, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearDepth,
		IID_PPV_ARGS(_depth.GetAddressOf())), "Allocate stock typeless MSAA G-buffer depth");
	const D3D12_DEPTH_STENCIL_VIEW_DESC depthView{DepthWrite, D3D12_DSV_DIMENSION_TEXTURE2DMS, D3D12_DSV_FLAG_NONE, {}};
	device->CreateDepthStencilView(_depth.Get(), &depthView, _depthView);
	_seed = std::make_unique<FullscreenPass>(device, Hdr, 0, copyVertex, copyPixel,
		D3D12_SRV_DIMENSION_TEXTURE2D, false, false, true, 1, samples);
}

void StockMsaaGBuffer::begin(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const FullscreenPass::Source& background)
{
	if (!list || !validAttachment(background.image, Hdr, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, _width, _height, 1) ||
		(background.image->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
		background.view.Format != Hdr || background.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
		background.view.Texture2D.MostDetailedMip != 0 || background.view.Texture2D.MipLevels != 1 ||
		background.view.Texture2D.PlaneSlice != 0) {
		throw std::invalid_argument("Stock MSAA emissive needs same-extent single-sample scene color");
	}
	for (const auto& image : _images) {
		upload.retain(image.Get());
	}
	upload.retain(_depth.Get());
	upload.retain(background.image);
	auto barrier = sampleBarrier(background.image, D3D12_RESOURCE_STATE_RENDER_TARGET);
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	list->ResourceBarrier(1, &barrier);
	try {
		_seed->draw(list, descriptors, upload, {_images.back().Get(), _colors.back(), _width, _height}, background);
	} catch (...) {
		list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->ResourceBarrier(1, &barrier);
		throw;
	}
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	list->ResourceBarrier(1, &barrier);
	for (UINT i = 0; i + 1 < _colors.size(); ++i) {
		constexpr float blank[4]{};
		list->ClearRenderTargetView(_colors[i], blank, 0, nullptr);
	}
	list->ClearDepthStencilView(_depthView, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
	list->OMSetRenderTargets(static_cast<UINT>(_colors.size()), _colors.data(), FALSE, &_depthView);
}

StockMsaaResolve::Sources StockMsaaGBuffer::sources() const noexcept
{
	StockMsaaResolve::Sources result{};
	for (UINT i = 0; i < result.colors.size(); ++i) {
		result.colors[i] = _images[i].Get();
	}
	result.depth = _depth.Get();
	return result;
}

} // namespace graphics::directx12
