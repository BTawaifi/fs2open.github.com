#include "engine_adaptive_lens_map.h"

#include "graphics/material.h"
#include "graphics/matrix.h"
#include "graphics/shader_types.h"
#include "graphics/uniforms.h"

#include <algorithm>
#include <cmath>

namespace graphics::directx12 {
namespace {

using LensData = generic_data::effect_distort_data;
static_assert(sizeof(LensData) == 736 && offsetof(LensData, warp_grid) == 160 &&
	offsetof(LensData, warp_buf_c) == 208 && offsetof(LensData, warp_buf_t) == 720);
static_assert(sizeof(matrix_uniforms) == 128 && offsetof(matrix_uniforms, projMatrix) == 64);
constexpr auto ReadState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
constexpr ShaderLayout::Register Registers[]{{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0, 2}};

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* map, D3D12_RESOURCE_STATES before,
	D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {map, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
	list->ResourceBarrier(1, &barrier);
}

void bindConstants(ID3D12Device* device, FrameUpload& upload, D3D12_CPU_DESCRIPTOR_HANDLE slot,
	const void* data, UINT bytes)
{
	const auto block = upload.uploadConstants(data, bytes);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{block.gpu, static_cast<UINT>(block.size)};
	device->CreateConstantBufferView(&cbv, slot);
}

} // namespace

EngineAdaptiveLensMap::EngineAdaptiveLensMap(ID3D12Device* device, BufferStore& buffers, Kind kind)
	: _device(device), _buffers(buffers), _layout(device, Registers, std::size(Registers)),
	  _kind(kind), _shader(embeddedStockShader(kind == Kind::EntryDepth
			? StockShader::AlcubierreEntryMap : StockShader::AlcubierreLensMap))
{
	if (!_shader) {
		throw std::runtime_error("D3D12 Alcubierre map requires its audited stock map shader");
	}
}

void EngineAdaptiveLensMap::ensure(UINT width, UINT height)
{
	if (_unavailable && (_unavailable->width != width || _unavailable->height != height)) {
		_unavailable.reset();
	}
	if (_map && _map->GetDesc().Width == width && _map->GetDesc().Height == height) {
		return;
	}
	if (_unavailable) {
		throw HResultError(_unavailable->reason, "Native D3D12 optional lens map unavailable at this extent");
	}
	const auto allocationCheck = [&](HRESULT result, const char* operation) {
		if (result == E_OUTOFMEMORY || result == DXGI_ERROR_UNSUPPORTED) {
			_unavailable = UnavailableExtent{width, height, result};
		}
		check(result, operation);
	};
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = desc.MipLevels = 1;
	desc.Format = Format;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_CLEAR_VALUE clear{};
	clear.Format = Format;
	Microsoft::WRL::ComPtr<ID3D12Resource> map;
	allocationCheck(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, ReadState, &clear,
		IID_PPV_ARGS(map.GetAddressOf())), "Allocate native D3D12 Alcubierre map");
	D3D12_DESCRIPTOR_HEAP_DESC rtv{};
	rtv.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	rtv.NumDescriptors = 1;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> views;
	allocationCheck(_device->CreateDescriptorHeap(&rtv, IID_PPV_ARGS(views.GetAddressOf())), "Create native D3D12 lens map RTV");
	_device->CreateRenderTargetView(map.Get(), nullptr, views->GetCPUDescriptorHandleForHeapStart());
	_map = std::move(map);
	_rtv = std::move(views);
}

ID3D12PipelineState* EngineAdaptiveLensMap::pipeline(const InputAssembly& input)
{
	const auto offset = input.elements.front().AlignedByteOffset;
	if (const auto cached = _pipelines.find(offset); cached != _pipelines.end()) {
		return cached->second.Get();
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = _layout.signature();
	desc.VS = _shader.vertex;
	desc.PS = _shader.pixel;
	desc.InputLayout = {input.elements.data(), static_cast<UINT>(input.elements.size())};
	desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	desc.RasterizerState.DepthClipEnable = TRUE;
	desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	desc.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
	desc.DepthStencilState.BackFace = desc.DepthStencilState.FrontFace;
	auto& blend = desc.BlendState.RenderTarget[0];
	blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
	blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
	blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blend.LogicOp = D3D12_LOGIC_OP_NOOP;
	blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	desc.SampleMask = UINT_MAX;
	desc.SampleDesc.Count = 1;
	desc.NumRenderTargets = 1;
	desc.RTVFormats[0] = Format;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
	check(_device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf())),
		"Create D3D12 Alcubierre lens map pipeline");
	return _pipelines.emplace(offset, std::move(pso)).first->second.Get();
}

void EngineAdaptiveLensMap::write(const SwapChain::Recording& recording, FrameUpload& upload,
	FrameDescriptors& descriptors, bool openGlClipDepth, distortion_material& material, primitive_type type,
	const vertex_layout& layout, int first, int count, gr_buffer_handle vertices)
{
	_ready.reset();
	_readyList = nullptr;
	const auto* bubble = material.get_warp_bubble();
	const auto mask = material.get_color_mask();
	const auto width = material.get_lens_map_width();
	const auto height = material.get_lens_map_height();
	if (!recording.commands || !bubble || material.get_lens_pass() != (_kind == Kind::EntryDepth ? 3 : 1) ||
		material.get_thruster_rendering() || material.get_cull_mode() || material.get_depth_mode() != ZBUFFER_TYPE_NONE ||
		material.get_fill_mode() != GR_FILL_MODE_SOLID || material.get_depth_bias() || material.is_stencil_enabled() ||
		material.has_buffer_blend_modes() || material.get_blend_mode() != ALPHA_BLEND_NONE ||
		!mask.x || !mask.y || !mask.z || !mask.w ||
		type != PRIM_TYPE_TRIS || first < 0 || count != 6 || !vertices.isValid() ||
		!std::isfinite(bubble->depth_plane) || bubble->depth_plane <= 0.0f ||
		width <= 0 || width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		height <= 0 || height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
		throw std::invalid_argument("Invalid stock D3D12 Alcubierre lens map material or geometry");
	}
	const auto input = describeInput(layout, 1u << VATTRIB_TEXCOORD);
	if (input.elements.size() != 1 || input.fallbackInputs ||
		input.elements.front().Format != DXGI_FORMAT_R32G32B32A32_FLOAT) {
		throw std::invalid_argument("D3D12 lens map needs the stock TEX_COORD4 carrier");
	}
	matrix_uniforms matrices{gr_model_view_matrix, gr_projection_matrix};
	auto& proj = matrices.projMatrix.a1d;
	if (!std::all_of(std::begin(proj), std::end(proj), [](float x) { return std::isfinite(x); }) ||
		proj[0] == 0.0f || proj[5] == 0.0f || proj[11] >= 0.0f || proj[15] != 0.0f) {
		throw std::invalid_argument("D3D12 lens map requires the stock perspective projection");
	}
	if (openGlClipDepth) {
		for (std::size_t column = 0; column < 4; ++column) {
			auto* entry = proj + column * 4;
			entry[2] = (entry[2] + entry[3]) * 0.5f;
		}
	}
	LensData lens{};
	lens.window_width = static_cast<float>(width);
	lens.window_height = static_cast<float>(height);
	lens.warp_bubble = 1.0f;
	uniforms::convert_warp_bubble(&lens, *bubble, material);
	auto* pso = pipeline(input);
	ensure(static_cast<UINT>(width), static_cast<UINT>(height));
	const auto ticket = upload.ticket();
	upload.retain(_map.Get());
	const auto tables = _layout.reserve(descriptors);
	bindConstants(_device.Get(), upload, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0),
		&lens, sizeof(lens));
	bindConstants(_device.Get(), upload, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 1),
		&matrices, sizeof(matrices));
	auto* list = recording.commands;
	_layout.apply(list, descriptors, tables);
	const D3D12_RECT scissor{0, 0, width, height};
	const D3D12_VIEWPORT viewport{0, 0, lens.window_width, lens.window_height, 0, 1};
	const auto rtv = _rtv->GetCPUDescriptorHandleForHeapStart();
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	transition(list, _map.Get(), ReadState, D3D12_RESOURCE_STATE_RENDER_TARGET);
	constexpr float zero[4]{};
	list->ClearRenderTargetView(rtv, zero, 0, nullptr);
	list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
	list->RSSetScissorRects(1, &scissor);
	list->RSSetViewports(1, &viewport);
	list->SetPipelineState(pso);
	const auto finish = [&] {
		list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
		transition(list, _map.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, ReadState);
	};
	try {
		recordPrimitives(list, _buffers, upload, input, type, vertices, 0, first, count);
	} catch (...) {
		finish();
		throw;
	}
	finish();
	_ready = ticket;
	_readyList = list;
	_readyBubble = bubble;
	_readyEffort = material.get_lens_effort();
}

bool EngineAdaptiveLensMap::ready(const SwapChain::Recording& recording, const FrameUpload& upload) const noexcept
{
	return _ready && recording.commands && recording.commands == _readyList && upload.owns(_ready);
}

bool EngineAdaptiveLensMap::entryReady(const SwapChain::Recording& recording, const FrameUpload& upload,
	const AlcubierreBubbleView& bubble, UINT width, UINT height) const noexcept
{
	return _kind == Kind::EntryDepth && _readyBubble == &bubble && ready(recording, upload) &&
		_map->GetDesc().Width == width && _map->GetDesc().Height == height;
}

std::optional<SceneTargets::SampledColor> EngineAdaptiveLensMap::sampled(const SwapChain::Recording& recording,
	FrameUpload& upload, const distortion_material* forResolve) const
{
	if (!ready(recording, upload)) {
		return std::nullopt;
	}
	if (forResolve && (_kind != Kind::Transport || forResolve->get_warp_bubble() != _readyBubble ||
		forResolve->get_lens_effort() != _readyEffort)) {
		return std::nullopt;
	}
	upload.retain(_map.Get());
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = Format;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MipLevels = 1;
	return SceneTargets::SampledColor{_map.Get(), view};
}

} // namespace graphics::directx12
