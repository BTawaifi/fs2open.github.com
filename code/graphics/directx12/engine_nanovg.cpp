#include "engine_nanovg.h"

#include "graphics/material.h"
#include "graphics/shader_types.h"
#include "graphics/util/uniform_structs.h"
#include "shader_pack.h"

#include <cmath>
#include <cstring>

namespace graphics::directx12 {
namespace {

using DrawData = graphics::nanovg_draw_data;
using ShaderType = graphics::NanoVGShaderType;
static_assert(sizeof(DrawData) == 192 && offsetof(DrawData, paintMat) == 48 &&
	offsetof(DrawData, innerCol) == 96 && offsetof(DrawData, scissorExt) == 128 &&
	offsetof(DrawData, extent) == 144 && offsetof(DrawData, strokeMult) == 160 &&
	offsetof(DrawData, viewSize) == 176 && offsetof(DrawData, texArrayIndex) == 184);
constexpr auto PayloadBytes = offsetof(DrawData, pad3);

constexpr ShaderLayout::Register Registers[] = {
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 2, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 1},
};

D3D12_COMPARISON_FUNC compare(ComparisionFunction fn)
{
	switch (fn) {
	case ComparisionFunction::Always: return D3D12_COMPARISON_FUNC_ALWAYS;
	case ComparisionFunction::Equal: return D3D12_COMPARISON_FUNC_EQUAL;
	case ComparisionFunction::NotEqual: return D3D12_COMPARISON_FUNC_NOT_EQUAL;
	default: throw std::invalid_argument("Unsupported stock NanoVG stencil comparison");
	}
}

D3D12_STENCIL_OP stencilOperation(StencilOperation op)
{
	switch (op) {
	case StencilOperation::Keep: return D3D12_STENCIL_OP_KEEP;
	case StencilOperation::Zero: return D3D12_STENCIL_OP_ZERO;
	case StencilOperation::Increment: return D3D12_STENCIL_OP_INCR_SAT;
	case StencilOperation::IncrementWrap: return D3D12_STENCIL_OP_INCR;
	case StencilOperation::DecrementWrap: return D3D12_STENCIL_OP_DECR;
	default: throw std::invalid_argument("Unsupported stock NanoVG stencil operation");
	}
}

D3D12_TEXTURE_ADDRESS_MODE addressMode(int mode)
{
	switch (mode) {
	case TMAP_ADDRESS_WRAP: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	case TMAP_ADDRESS_CLAMP: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	case TMAP_ADDRESS_MIRROR: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
	default: throw std::invalid_argument("Unsupported stock NanoVG sampler addressing");
	}
}

} // namespace

EngineNanoVG::EngineNanoVG(ID3D12Device* device, BufferStore& buffers, EngineUniforms& uniforms, EngineBitmaps& bitmaps)
	: _device(device), _buffers(buffers), _uniforms(uniforms), _bitmaps(bitmaps), _layout(device, Registers, std::size(Registers))
{
	requireStockShaderSupport(device);
	if (!embeddedStockShader(StockShader::NanoVG)) {
		throw std::runtime_error("Missing audited stock DXIL for NanoVG");
	}
}

ID3D12PipelineState* EngineNanoVG::pipeline(const InputAssembly& input, D3D12_PRIMITIVE_TOPOLOGY_TYPE topology,
	const DefaultMaterialPass::Target& target, const nanovg_material& material, bool colorWritesEnabled)
{
	const bool stencil = material.is_stencil_enabled();
	const auto depthFormat = stencil ? target.depthFormat : DXGI_FORMAT_UNKNOWN;
	if (stencil && (!target.depth.ptr ||
		(depthFormat != DXGI_FORMAT_D24_UNORM_S8_UINT && depthFormat != DXGI_FORMAT_D32_FLOAT_S8X24_UINT))) {
		throw std::invalid_argument("Stock NanoVG stencil geometry requires a native stencil attachment");
	}
	const auto mask = material.get_color_mask();
	const auto writeMask = static_cast<UINT8>(colorWritesEnabled ?
		(mask.x ? D3D12_COLOR_WRITE_ENABLE_RED : 0) | (mask.y ? D3D12_COLOR_WRITE_ENABLE_GREEN : 0) |
		(mask.z ? D3D12_COLOR_WRITE_ENABLE_BLUE : 0) | (mask.w ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0) : 0);
	const auto& function = material.get_stencil_func();
	const auto readMask = static_cast<UINT8>(stencil ? function.mask & 0xff : 0);
	const auto stencilWriteMask = static_cast<UINT8>(stencil ? material.get_stencil_mask() & 0xff : 0);
	const auto face = [&](const material::StencilOp& op) {
		return D3D12_DEPTH_STENCILOP_DESC{stencilOperation(op.stencilFailOperation),
			stencilOperation(op.depthFailOperation), stencilOperation(op.successOperation), compare(function.compare)};
	};
	const D3D12_DEPTH_STENCILOP_DESC disabled{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_COMPARISON_FUNC_ALWAYS};
	const auto front = stencil ? face(material.get_front_stencil_op()) : disabled;
	const auto back = stencil ? face(material.get_back_stencil_op()) : disabled;

	std::vector<UINT> key{target.colorFormat, depthFormat, topology, writeMask, stencil, readMask, stencilWriteMask,
		front.StencilFailOp, front.StencilDepthFailOp, front.StencilPassOp, front.StencilFunc,
		back.StencilFailOp, back.StencilDepthFailOp, back.StencilPassOp, back.StencilFunc};
	for (const auto& elem : input.elements) {
		key.insert(key.end(), {elem.SemanticIndex, elem.Format, elem.AlignedByteOffset});
	}
	if (const auto it = _pipelines.find(key); it != _pipelines.end()) {
		return it->second.Get();
	}
	const auto shaders = embeddedStockShader(StockShader::NanoVG);
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = _layout.signature();
	pso.VS = shaders.vertex;
	pso.PS = shaders.pixel;
	pso.InputLayout = {input.elements.data(), static_cast<UINT>(input.elements.size())};
	pso.PrimitiveTopologyType = topology;
	pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pso.RasterizerState.FrontCounterClockwise = TRUE; // Stock default NanoVG polygon winding.
	pso.RasterizerState.DepthClipEnable = TRUE;
	auto& depth = pso.DepthStencilState;
	depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	depth.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	depth.StencilEnable = stencil;
	depth.StencilReadMask = readMask;
	depth.StencilWriteMask = stencilWriteMask;
	depth.FrontFace = front;
	depth.BackFace = back;
	auto& blend = pso.BlendState.RenderTarget[0];
	blend.BlendEnable = TRUE;
	blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
	blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
	blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blend.LogicOp = D3D12_LOGIC_OP_NOOP;
	blend.RenderTargetWriteMask = writeMask;
	pso.SampleMask = UINT_MAX;
	pso.NumRenderTargets = 1;
	pso.RTVFormats[0] = target.colorFormat;
	pso.DSVFormat = depthFormat;
	pso.SampleDesc.Count = 1;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> psoHandle;
	check(_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(psoHandle.GetAddressOf())),
		"Create stock native D3D12 NanoVG pipeline");
	return _pipelines.emplace(std::move(key), std::move(psoHandle)).first->second.Get();
}

void EngineNanoVG::draw(const EnginePrimitives::DrawFrame& frame, const nanovg_material& material,
	primitive_type topology, const vertex_layout& layout, int first, int count, gr_buffer_handle vertices,
	UINT targetWidth, UINT targetHeight, bool colorWritesEnabled)
{
	if (count == 0) {
		return;
	}
	const auto& target = frame.target;
	if (!targetWidth || !targetHeight || !target.color.ptr || target.colorFormat == DXGI_FORMAT_UNKNOWN ||
		target.flipClipY || !frame.recording.commands || first < 0 || count < 3 ||
		(topology != PRIM_TYPE_TRIS && topology != PRIM_TYPE_TRISTRIP && topology != PRIM_TYPE_TRIFAN) ||
		(topology == PRIM_TYPE_TRIS && count % 3) || !vertices.isValid() ||
		material.get_shader_type() != SDR_TYPE_NANOVG || material.get_layer_filter() || material.get_clip_plane().enabled ||
		material.get_fill_mode() != GR_FILL_MODE_SOLID || material.get_cull_mode() || material.get_depth_bias() ||
		material.get_depth_mode() != ZBUFFER_TYPE_NONE || material.get_blend_mode() != ALPHA_BLEND_PREMULTIPLIED ||
		material.has_buffer_blend_modes()) {
		throw std::invalid_argument("Unsupported native D3D12 NanoVG draw");
	}
	if (layout.get_num_vertex_components() != 2 || !layout.resident_vertex_format(vertex_format_data::POSITION2) ||
		!layout.resident_vertex_format(vertex_format_data::TEX_COORD2)) {
		throw std::invalid_argument("Native D3D12 NanoVG requires stock POSITION2/TEX_COORD2 input");
	}
	constexpr auto lanes = (1u << VATTRIB_POSITION) | (1u << VATTRIB_TEXCOORD);
	const auto input = describeInput(layout, lanes);
	const auto constants = _uniforms.constants(uniform_block_type::NanoVGData, frame.upload, PayloadBytes);
	DrawData data{};
	std::memcpy(&data, constants.cpu, PayloadBytes);
	const bool textured = data.type == ShaderType::FillImage || data.type == ShaderType::Image;
	const auto bitmap = material.get_texture_map(TM_BASE_TYPE);
	if ((data.type != ShaderType::FillGradient && data.type != ShaderType::Simple && !textured) ||
		!std::isfinite(data.viewSize.x) || !std::isfinite(data.viewSize.y) ||
		data.viewSize.x <= 0.0f || data.viewSize.y <= 0.0f ||
		(textured && (bitmap < 0 || data.texArrayIndex != 0 || data.texType < 0 || data.texType > 2))) {
		throw std::invalid_argument("Invalid native D3D12 NanoVG uniform state");
	}
	const auto& texture = _bitmaps.resolve(textured ? bitmap : -1, textured && data.texType == 2,
		frame.recording, frame.upload);
	if (texture.layerCount() != 1 || !texture.available(frame.upload)) {
		throw std::runtime_error("Native D3D12 NanoVG requires a resident single-slice texture");
	}
	frame.upload.retain(texture.resource());
	auto* pso = pipeline(input, topologyType(topology), target, material, colorWritesEnabled);
	const auto tables = _layout.reserve(frame.descriptors);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{constants.gpu, static_cast<UINT>(constants.size)};
	_device->CreateConstantBufferView(&cbv, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 2));
	texture.createArrayView(_layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32));
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = addressMode(material.get_texture_addressing());
	sampler.MaxAnisotropy = 1;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	_device->CreateSampler(&sampler, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32));

	auto* list = frame.recording.commands;
	_layout.apply(list, frame.descriptors, tables);
	list->SetPipelineState(pso);
	list->OMSetRenderTargets(1, &target.color, FALSE, material.is_stencil_enabled() ? &target.depth : nullptr);
	if (material.is_stencil_enabled()) {
		list->OMSetStencilRef(static_cast<UINT>(material.get_stencil_func().ref) & 0xff);
	}
	// Stock NanoVG does its own transform-aware software scissor.
	const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(targetWidth), static_cast<float>(targetHeight), 0, 1};
	const D3D12_RECT rect{0, 0, static_cast<LONG>(targetWidth), static_cast<LONG>(targetHeight)};
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &rect);
	recordPrimitives(list, _buffers, frame.upload, input, topology, vertices, 0, first, count);
}

} // namespace graphics::directx12
