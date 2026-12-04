#include "default_material_pass.h"

#include "bmpman/bmpman.h"
#include "graphics/material.h"
#include "graphics/matrix.h"
#include "graphics/shader_types.h"
#include "graphics/util/uniform_structs.h"
#include "graphics/uniforms.h"

#include <limits>

namespace graphics::directx12 {
namespace {

constexpr ShaderLayout::Register Registers[] = {
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0, 2},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 1},
};

std::vector<std::uint8_t> shaderBytes(D3D12_SHADER_BYTECODE bytes)
{
	if (!bytes.pShaderBytecode || bytes.BytecodeLength < 4 ||
		std::memcmp(bytes.pShaderBytecode, "DXBC", 4) != 0) {
		throw std::invalid_argument("Expected stock default material shader bytecode");
	}
	const auto* data = static_cast<const std::uint8_t*>(bytes.pShaderBytecode);
	return {data, data + bytes.BytecodeLength};
}

D3D12_COMPARISON_FUNC comparison(ComparisionFunction f)
{
	switch (f) {
	case ComparisionFunction::Never: return D3D12_COMPARISON_FUNC_NEVER;
	case ComparisionFunction::Always: return D3D12_COMPARISON_FUNC_ALWAYS;
	case ComparisionFunction::Less: return D3D12_COMPARISON_FUNC_LESS;
	case ComparisionFunction::Greater: return D3D12_COMPARISON_FUNC_GREATER;
	case ComparisionFunction::Equal: return D3D12_COMPARISON_FUNC_EQUAL;
	case ComparisionFunction::NotEqual: return D3D12_COMPARISON_FUNC_NOT_EQUAL;
	case ComparisionFunction::LessOrEqual: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
	case ComparisionFunction::GreaterOrEqual: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
	}
	throw std::invalid_argument("Unknown engine stencil comparison");
}

D3D12_STENCIL_OP stencilOp(StencilOperation op)
{
	switch (op) {
	case StencilOperation::Keep: return D3D12_STENCIL_OP_KEEP;
	case StencilOperation::Zero: return D3D12_STENCIL_OP_ZERO;
	case StencilOperation::Replace: return D3D12_STENCIL_OP_REPLACE;
	case StencilOperation::Increment: return D3D12_STENCIL_OP_INCR_SAT;
	case StencilOperation::IncrementWrap: return D3D12_STENCIL_OP_INCR;
	case StencilOperation::Decrement: return D3D12_STENCIL_OP_DECR_SAT;
	case StencilOperation::DecrementWrap: return D3D12_STENCIL_OP_DECR;
	case StencilOperation::Invert: return D3D12_STENCIL_OP_INVERT;
	}
	throw std::invalid_argument("Unknown engine stencil operation");
}

D3D12_RENDER_TARGET_BLEND_DESC blend(const material& m, bool coverage)
{
	D3D12_RENDER_TARGET_BLEND_DESC b{};
	const auto mode = m.get_blend_mode();
	b.BlendEnable = mode != ALPHA_BLEND_NONE;
	b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	b.LogicOp = D3D12_LOGIC_OP_NOOP;
	switch (mode) {
	case ALPHA_BLEND_NONE: b.SrcBlend = D3D12_BLEND_ONE; b.DestBlend = D3D12_BLEND_ZERO; break;
	case ALPHA_BLEND_ADDITIVE: b.SrcBlend = b.DestBlend = D3D12_BLEND_ONE; break;
	case ALPHA_BLEND_ALPHA_ADDITIVE: b.SrcBlend = D3D12_BLEND_SRC_ALPHA; b.DestBlend = D3D12_BLEND_ONE; break;
	case ALPHA_BLEND_ALPHA_BLEND_ALPHA: b.SrcBlend = D3D12_BLEND_SRC_ALPHA; b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA; break;
	case ALPHA_BLEND_ALPHA_BLEND_SRC_COLOR: b.SrcBlend = D3D12_BLEND_SRC_COLOR; b.DestBlend = D3D12_BLEND_INV_SRC_COLOR; break;
	case ALPHA_BLEND_PREMULTIPLIED: b.SrcBlend = D3D12_BLEND_ONE; b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA; break;
	default: throw std::invalid_argument("Unknown engine blend mode");
	}
	if (coverage && (mode == ALPHA_BLEND_ADDITIVE || mode == ALPHA_BLEND_ALPHA_ADDITIVE)) {
		b.SrcBlendAlpha = D3D12_BLEND_ZERO;
		b.DestBlendAlpha = D3D12_BLEND_ONE;
	} else if (coverage && mode != ALPHA_BLEND_NONE) {
		b.SrcBlendAlpha = D3D12_BLEND_ONE;
		b.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
	} else {
		// DX12 disallows RGB-specific blend factors in alpha slots.
		b.SrcBlendAlpha = b.SrcBlend == D3D12_BLEND_SRC_COLOR ? D3D12_BLEND_SRC_ALPHA : b.SrcBlend;
		b.DestBlendAlpha = b.DestBlend == D3D12_BLEND_INV_SRC_COLOR ? D3D12_BLEND_INV_SRC_ALPHA : b.DestBlend;
	}
	const auto mask = m.get_color_mask();
	b.RenderTargetWriteMask = (mask.x ? D3D12_COLOR_WRITE_ENABLE_RED : 0) | (mask.y ? D3D12_COLOR_WRITE_ENABLE_GREEN : 0) |
		(mask.z ? D3D12_COLOR_WRITE_ENABLE_BLUE : 0) | (mask.w ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0);
	return b;
}

D3D12_DEPTH_STENCIL_DESC depthStencil(const material& m, DXGI_FORMAT format)
{
	D3D12_DEPTH_STENCIL_DESC out{};
	const auto depth = m.get_depth_mode();
	if (format == DXGI_FORMAT_UNKNOWN && (depth != ZBUFFER_TYPE_NONE || m.is_stencil_enabled())) {
		throw std::invalid_argument("Engine primitive requires an active depth/stencil target");
	}
	out.DepthEnable = depth != ZBUFFER_TYPE_NONE;
	out.DepthWriteMask = (depth == ZBUFFER_TYPE_WRITE || depth == ZBUFFER_TYPE_FULL) ?
		D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
	out.DepthFunc = (depth == ZBUFFER_TYPE_READ || depth == ZBUFFER_TYPE_FULL) ?
		D3D12_COMPARISON_FUNC_LESS : D3D12_COMPARISON_FUNC_ALWAYS;
	out.StencilEnable = m.is_stencil_enabled();
	const auto& func = m.get_stencil_func();
	out.StencilReadMask = static_cast<UINT8>(func.mask & 0xff);
	out.StencilWriteMask = static_cast<UINT8>(m.get_stencil_mask() & 0xff);
	const auto operations = [&](const material::StencilOp& op) {
		return D3D12_DEPTH_STENCILOP_DESC{stencilOp(op.stencilFailOperation), stencilOp(op.depthFailOperation),
			stencilOp(op.successOperation), comparison(func.compare)};
	};
	out.FrontFace = operations(m.get_front_stencil_op());
	out.BackFace = operations(m.get_back_stencil_op());
	return out;
}

} // namespace

DefaultMaterialPass::DefaultMaterialPass(ID3D12Device* device, D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel)
	: _device(device), _layout(device, Registers, std::size(Registers)), _vertex(shaderBytes(vertex)), _pixel(shaderBytes(pixel))
{
	requireStockShaderSupport(device);
}

ID3D12PipelineState* DefaultMaterialPass::pipeline(const InputAssembly& ia, const Target& target, const Request& draw)
{
	D3D12_GRAPHICS_PIPELINE_STATE_DESC state{};
	state.pRootSignature = _layout.signature();
	state.VS = {_vertex.data(), _vertex.size()};
	state.PS = {_pixel.data(), _pixel.size()};
	state.InputLayout = {ia.elements.data(), static_cast<UINT>(ia.elements.size())};
	state.PrimitiveTopologyType = topologyType(draw.topology);
	state.RasterizerState.FillMode = draw.state.get_fill_mode() == GR_FILL_MODE_WIRE ?
		D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
	state.RasterizerState.CullMode = draw.state.get_cull_mode() ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
	// D3D viewport top-left matches Vulkan geometry's flipped viewport convention.
	state.RasterizerState.FrontCounterClockwise = TRUE;
	state.RasterizerState.DepthClipEnable = TRUE;
	state.RasterizerState.DepthBias = draw.state.get_depth_bias();
	state.DepthStencilState = depthStencil(draw.state, target.depthFormat);
	state.BlendState.RenderTarget[0] = blend(draw.state, target.preserveCoverageAlpha);
	state.NumRenderTargets = 1;
	state.RTVFormats[0] = target.colorFormat;
	state.DSVFormat = target.depthFormat;
	state.SampleMask = std::numeric_limits<UINT>::max();
	state.SampleDesc.Count = 1;
	const auto& b = state.BlendState.RenderTarget[0];
	const auto& d = state.DepthStencilState;
	const auto& f = d.FrontFace;
	const auto& r = d.BackFace;
	std::vector<int64_t> key{
		state.PrimitiveTopologyType, state.RasterizerState.FillMode, state.RasterizerState.CullMode,
		state.RasterizerState.DepthBias, target.colorFormat, target.depthFormat, b.BlendEnable,
		b.SrcBlend, b.DestBlend, b.SrcBlendAlpha, b.DestBlendAlpha, b.RenderTargetWriteMask,
		d.DepthEnable, d.DepthWriteMask, d.DepthFunc, d.StencilEnable, d.StencilReadMask, d.StencilWriteMask,
		f.StencilFunc, f.StencilFailOp, f.StencilDepthFailOp, f.StencilPassOp,
		r.StencilFunc, r.StencilFailOp, r.StencilDepthFailOp, r.StencilPassOp,
	};
	for (const auto& elem : ia.elements) {
		key.insert(key.end(), {elem.SemanticIndex, elem.Format, elem.InputSlot, elem.AlignedByteOffset,
			elem.InputSlotClass, elem.InstanceDataStepRate});
	}
	const auto existing = _pipelines.find(key);
	if (existing != _pipelines.end()) {
		return existing->second.Get();
	}
	Microsoft::WRL::ComPtr<ID3D12PipelineState> compiled;
	check(_device->CreateGraphicsPipelineState(&state, IID_PPV_ARGS(compiled.GetAddressOf())),
		"Create shared stock default-material D3D12 pipeline");
	return _pipelines.emplace(std::move(key), std::move(compiled)).first->second.Get();
}

void DefaultMaterialPass::draw(ID3D12GraphicsCommandList* list, BufferStore& buffers, FrameUpload& upload,
	FrameDescriptors& descriptors, const Target& target, const Request& draw)
{
	if (!draw.count) {
		return;
	}
	if (!list || !target.color.ptr || (target.depthFormat != DXGI_FORMAT_UNKNOWN && !target.depth.ptr) ||
		!draw.texture.available(upload) || draw.layer >= draw.texture.layerCount()) {
		throw std::invalid_argument("Missing native default-material draw resources");
	}
	const auto ia = describeInput(draw.layout, (1u << VATTRIB_POSITION) | (1u << VATTRIB_COLOR) |
		(1u << VATTRIB_TEXCOORD));
	auto* pso = pipeline(ia, target, draw);
	genericData_default_material_v_sdr data{};
	const auto& plane = draw.state.get_clip_plane();
	if (plane.enabled) {
		data.modelMatrix = gr_model_matrix_stack.get_transform();
		data.clipEnabled = 1;
		data.clipEquation.a1d[0] = plane.normal.xyz.x;
		data.clipEquation.a1d[1] = plane.normal.xyz.y;
		data.clipEquation.a1d[2] = plane.normal.xyz.z;
		data.clipEquation.a1d[3] = -vm_vec_dot(&plane.normal, &plane.position);
	} else {
		vm_matrix4_set_identity(&data.modelMatrix);
	}
	const auto rgba = draw.state.get_color();
	for (unsigned i = 0; i < 4; ++i) {
		data.color.a1d[i] = rgba.a1d[i];
	}
	data.baseMapIndex = static_cast<int>(draw.layer);
	data.alphaTexture = draw.state.get_texture_type() == TCACHE_TYPE_AABITMAP;
	data.noTexturing = draw.state.get_texture_map(TM_BASE_TYPE) < 0;
	data.srgb = target.hdr;
	data.intensity = draw.state.get_color_scale();
	data.alphaThreshold = draw.alphaThreshold;
	const graphics::matrix_uniforms matrices{gr_model_view_matrix, gr_projection_matrix};
	const auto generic = upload.uploadConstants(&data, sizeof(data));
	const auto viewProj = upload.uploadConstants(&matrices, sizeof(matrices));
	upload.retain(draw.texture.resource());
	const auto tables = _layout.reserve(descriptors);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC culled{generic.gpu, static_cast<UINT>(generic.size)};
	const D3D12_CONSTANT_BUFFER_VIEW_DESC transforms{viewProj.gpu, static_cast<UINT>(viewProj.size)};
	_device->CreateConstantBufferView(&culled, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0));
	_device->CreateConstantBufferView(&transforms, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 1));
	draw.texture.createArrayView(_layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32));
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	const auto address = draw.state.get_texture_addressing() == TMAP_ADDRESS_WRAP ?
		D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = address;
	sampler.MaxAnisotropy = 1;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	_device->CreateSampler(&sampler, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32));

	_layout.apply(list, descriptors, tables);
	list->SetPipelineState(pso);
	list->OMSetRenderTargets(1, &target.color, FALSE, target.depth.ptr ? &target.depth : nullptr);
	list->OMSetStencilRef(static_cast<UINT>(draw.state.get_stencil_func().ref & 0xff));
	list->RSSetViewports(1, &target.viewport);
	list->RSSetScissorRects(1, &target.scissor);
	recordPrimitives(list, buffers, upload, ia, draw.topology, draw.buffer, draw.byteOffset, draw.first, draw.count);
}

} // namespace graphics::directx12
