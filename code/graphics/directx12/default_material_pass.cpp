#include "default_material_pass.h"

#include "bmpman/bmpman.h"
#include "graphics/material.h"
#include "graphics/matrix.h"
#include "graphics/shader_types.h"
#include "graphics/util/uniform_structs.h"
#include "graphics/uniforms.h"

#include <cmath>
#include <limits>

namespace graphics::directx12 {
namespace {

constexpr ShaderLayout::Register Registers[] = {
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0, 2},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 1},
};

constexpr ShaderLayout::Register LayeredRegisters[] = {
	Registers[0], Registers[1], Registers[2],
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 192, 1},
};

struct BatchedColorData {
	float color[4];
	float intensity;
};
static_assert(sizeof(BatchedColorData) == 20 && offsetof(BatchedColorData, intensity) == 16);
struct BatchedLayerData {
	BatchedColorData base;
	float layerFilter;
};
static_assert(sizeof(BatchedLayerData) == 24 && offsetof(BatchedLayerData, layerFilter) == 20);
static_assert(sizeof(matrix_uniforms) == 128 && offsetof(matrix_uniforms, projMatrix) == 64);

std::vector<std::uint8_t> shaderBytes(D3D12_SHADER_BYTECODE bytes)
{
	if (!bytes.pShaderBytecode || bytes.BytecodeLength < 4 ||
		std::memcmp(bytes.pShaderBytecode, "DXBC", 4) != 0) {
		throw std::invalid_argument("Expected stock primitive shader bytecode");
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

D3D12_RENDER_TARGET_BLEND_DESC blend(const material& m, bool coverage, bool colorWritesEnabled)
{
	D3D12_RENDER_TARGET_BLEND_DESC b{};
	// This pass writes exactly attachment zero; surface-specific blending
	// takes precedence over the generic material mode, as in the engine.
	const auto mode = m.get_blend_mode(0);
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
	if (colorWritesEnabled) {
		b.RenderTargetWriteMask = (mask.x ? D3D12_COLOR_WRITE_ENABLE_RED : 0) | (mask.y ? D3D12_COLOR_WRITE_ENABLE_GREEN : 0) |
			(mask.z ? D3D12_COLOR_WRITE_ENABLE_BLUE : 0) | (mask.w ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0);
	}
	return b;
}

D3D12_DEPTH_STENCIL_DESC depthStencil(const material& m, DXGI_FORMAT format, int globalMode)
{
	if (globalMode != GR_STENCIL_NONE && globalMode != GR_STENCIL_READ && globalMode != GR_STENCIL_WRITE) {
		throw std::invalid_argument("Unknown stock D3D12 stencil mode");
	}
	D3D12_DEPTH_STENCIL_DESC out{};
	const auto depth = m.get_depth_mode();
	const bool explicitStencil = m.is_stencil_enabled();
	const bool stencil = explicitStencil || globalMode != GR_STENCIL_NONE;
	if (format == DXGI_FORMAT_UNKNOWN && (depth != ZBUFFER_TYPE_NONE || stencil)) {
		throw std::invalid_argument("Engine primitive requires an active depth/stencil target");
	}
	if (stencil && format != DXGI_FORMAT_D24_UNORM_S8_UINT &&
		format != DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
		throw std::invalid_argument("Engine primitive stencil state requires a stencil-capable DSV");
	}
	switch (depth) {
	case ZBUFFER_TYPE_NONE:
		out.DepthEnable = FALSE;
		out.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
		out.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		break;
	case ZBUFFER_TYPE_READ:
		out.DepthEnable = TRUE;
		out.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
		out.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
		break;
	case ZBUFFER_TYPE_WRITE:
		out.DepthEnable = TRUE;
		out.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
		out.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		break;
	case ZBUFFER_TYPE_FULL:
		out.DepthEnable = TRUE;
		out.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
		out.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
		break;
	default:
		throw std::invalid_argument("Unknown engine primitive depth mode");
	}
	out.StencilEnable = stencil;
	if (explicitStencil) {
		const auto& func = m.get_stencil_func();
		out.StencilReadMask = static_cast<UINT8>(func.mask & 0xff);
		out.StencilWriteMask = static_cast<UINT8>(m.get_stencil_mask() & 0xff);
		const auto operations = [&](const material::StencilOp& op) {
			return D3D12_DEPTH_STENCILOP_DESC{stencilOp(op.stencilFailOperation), stencilOp(op.depthFailOperation),
				stencilOp(op.successOperation), comparison(func.compare)};
		};
		out.FrontFace = operations(m.get_front_stencil_op());
		out.BackFace = operations(m.get_back_stencil_op());
	} else {
		// Stock gr_stencil_set: WRITE replaces passed pixels with
		// reference 1; READ rejects those same pixels (used by HUD masks).
		const bool write = globalMode == GR_STENCIL_WRITE;
		out.StencilReadMask = 0xff;
		out.StencilWriteMask = write ? 0xff : 0;
		out.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
			write ? D3D12_STENCIL_OP_REPLACE : D3D12_STENCIL_OP_KEEP,
			globalMode == GR_STENCIL_READ ? D3D12_COMPARISON_FUNC_NOT_EQUAL : D3D12_COMPARISON_FUNC_ALWAYS};
		out.BackFace = out.FrontFace;
	}
	return out;
}

D3D12_TEXTURE_ADDRESS_MODE samplerAddress(const material& state)
{
	D3D12_TEXTURE_ADDRESS_MODE address;
	switch (state.get_texture_addressing()) {
	case TMAP_ADDRESS_WRAP: address = D3D12_TEXTURE_ADDRESS_MODE_WRAP; break;
	case TMAP_ADDRESS_CLAMP: address = D3D12_TEXTURE_ADDRESS_MODE_CLAMP; break;
	case TMAP_ADDRESS_MIRROR: address = D3D12_TEXTURE_ADDRESS_MODE_MIRROR; break;
	default: throw std::invalid_argument("Unknown engine primitive texture addressing mode");
	}

	const auto map = state.get_texture_map(TM_BASE_TYPE);
	if (map >= 0 && bm_is_valid(map)) {
		const auto bitmapType = bm_get_tcache_type(map);
		const auto effectiveType = bitmapType != TCACHE_TYPE_NORMAL ? bitmapType : state.get_texture_type();
		// Match the stock cache: font and UI atlas edges do not wrap even
		// when world geometry left the global sampler addressing at repeat.
		if (effectiveType == TCACHE_TYPE_AABITMAP || effectiveType == TCACHE_TYPE_INTERFACE) {
			return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		}
	}
	return address;
}

} // namespace

DefaultMaterialPass::DefaultMaterialPass(ID3D12Device* device, D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel,
	ShaderFamily family, D3D12_SHADER_BYTECODE hudPixel)
	: _device(device), _layout(device, family == ShaderFamily::BatchedSpritesLayer ? LayeredRegisters : Registers,
		  family == ShaderFamily::BatchedSpritesLayer ? std::size(LayeredRegisters) : std::size(Registers)), _family(family),
	  _vertex(shaderBytes(vertex)), _pixel(shaderBytes(pixel)),
	  _hudPixel(hudPixel.BytecodeLength ? shaderBytes(hudPixel) : std::vector<std::uint8_t>{})
{
	requireStockShaderSupport(device);
}

ID3D12PipelineState* DefaultMaterialPass::pipeline(const InputAssembly& ia, const Target& target, const Request& draw)
{
	D3D12_GRAPHICS_PIPELINE_STATE_DESC state{};
	state.pRootSignature = _layout.signature();
	state.VS = {_vertex.data(), _vertex.size()};
	const auto& pixel = target.hudCoverage.ptr ? _hudPixel : _pixel;
	state.PS = {pixel.data(), pixel.size()};
	state.InputLayout = {ia.elements.data(), static_cast<UINT>(ia.elements.size())};
	state.PrimitiveTopologyType = topologyType(draw.topology);
	switch (draw.state.get_fill_mode()) {
	case GR_FILL_MODE_WIRE: state.RasterizerState.FillMode = D3D12_FILL_MODE_WIREFRAME; break;
	case GR_FILL_MODE_SOLID: state.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; break;
	default: throw std::invalid_argument("Unknown engine primitive fill mode");
	}
	state.RasterizerState.CullMode = draw.state.get_cull_mode() ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
	// Match stock Vulkan's same framebuffer winding test on the
	// onscreen and RTT paths, despite the different viewport transforms.
	state.RasterizerState.FrontCounterClockwise = target.frontCounterClockwise;
	state.RasterizerState.DepthClipEnable = TRUE;
	const auto bias = draw.state.get_depth_bias();
	if (bias == std::numeric_limits<INT>::min()) {
		throw std::out_of_range("D3D12 primitive depth bias is outside the supported range");
	}
	state.RasterizerState.DepthBias = -bias;
	state.RasterizerState.SlopeScaledDepthBias = bias < 0 ? 1.0f : 0.0f;
	state.DepthStencilState = depthStencil(draw.state, target.depthFormat, draw.globalStencilMode);
	state.BlendState.RenderTarget[0] = blend(draw.state, target.preserveCoverageAlpha, draw.colorWritesEnabled);
	state.NumRenderTargets = 1;
	state.RTVFormats[0] = target.colorFormat;
	if (target.hudCoverage.ptr) {
		state.NumRenderTargets = 2;
		state.RTVFormats[1] = target.colorFormat;
		state.BlendState.IndependentBlendEnable = TRUE;
		state.BlendState.RenderTarget[1] = blend(draw.state, true, draw.colorWritesEnabled);
	}
	state.DSVFormat = target.depthFormat;
	state.SampleMask = std::numeric_limits<UINT>::max();
	state.SampleDesc.Count = 1;
	const auto& b = state.BlendState.RenderTarget[0];
	const auto& d = state.DepthStencilState;
	const auto& f = d.FrontFace;
	const auto& r = d.BackFace;
	std::vector<int64_t> key{
		state.PrimitiveTopologyType, state.RasterizerState.FillMode, state.RasterizerState.CullMode,
		state.RasterizerState.FrontCounterClockwise, state.RasterizerState.DepthBias,
		bias < 0,
		target.colorFormat, target.depthFormat, state.NumRenderTargets, b.BlendEnable,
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
		"Create shared stock primitive D3D12 pipeline");
	return _pipelines.emplace(std::move(key), std::move(compiled)).first->second.Get();
}

bool DefaultMaterialPass::prepareHudCoverage(const Target& target, const Request& draw) noexcept
{
	const auto mode = draw.state.get_blend_mode();
	const auto& mask = draw.state.get_color_mask();
	// Only layout-identical ordinary HUD source-over draws can be retained.
	// Reject auxiliary coverage without touching the original draw on any
	// bad state or optional MRT pipeline creation failure.
	if (!target.hudCoverage.ptr || _hudPixel.empty() || _family != ShaderFamily::Default ||
		target.hdr || target.flipClipY || target.colorFormat != DXGI_FORMAT_R16G16B16A16_FLOAT ||
		draw.state.get_depth_mode() != ZBUFFER_TYPE_NONE || draw.state.is_stencil_enabled() ||
		draw.globalStencilMode != GR_STENCIL_NONE || !draw.colorWritesEnabled || !mask.x || !mask.y || !mask.z || !mask.w ||
		draw.state.get_clip_plane().enabled || draw.state.has_buffer_blend_modes() ||
		draw.state.get_texture_map(TM_BASE_TYPE) < 0 || draw.state.get_texture_type() != TCACHE_TYPE_AABITMAP ||
		(mode != ALPHA_BLEND_ALPHA_BLEND_ALPHA && mode != ALPHA_BLEND_PREMULTIPLIED)) {
		return false;
	}
	try {
		const auto ia = describeInput(draw.layout, (1u << VATTRIB_POSITION) | (1u << VATTRIB_COLOR) |
			(1u << VATTRIB_TEXCOORD));
		return pipeline(ia, target, draw) != nullptr;
	} catch (...) {
		return false;
	}
}

void DefaultMaterialPass::draw(ID3D12GraphicsCommandList* list, BufferStore& buffers, FrameUpload& upload,
	FrameDescriptors& descriptors, const Target& target, const Request& draw)
{
	if (draw.count == 0 || target.scissor.right <= target.scissor.left ||
		target.scissor.bottom <= target.scissor.top) {
		return;
	}
	if (draw.count < 0 || draw.first < 0 || !std::isfinite(draw.alphaThreshold) ||
		!list || !target.color.ptr || !(target.viewport.Width > 0) || !(target.viewport.Height > 0) ||
		(target.depthFormat != DXGI_FORMAT_UNKNOWN && !target.depth.ptr) ||
		!draw.texture.available(upload) || draw.layer >= draw.texture.layerCount()) {
		throw std::invalid_argument("Missing native default-material draw resources");
	}
	const bool layered = _family == ShaderFamily::BatchedSpritesLayer;
	const int layerFilter = draw.state.get_layer_filter();
	if ((layered && (!draw.entryDepth || (layerFilter != 1 && layerFilter != 2) ||
			draw.entryDepthView.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D)) ||
		(!layered && (draw.entryDepth || layerFilter))) {
		throw std::invalid_argument("Mismatched D3D12 batched entry-depth bindings");
	}
	const auto ia = describeInput(draw.layout, (1u << VATTRIB_POSITION) | (1u << VATTRIB_COLOR) |
		(1u << VATTRIB_TEXCOORD));
	auto* pso = pipeline(ia, target, draw);
	const auto rgba = draw.state.get_color();
	const auto generic = [&] {
		if (_family != ShaderFamily::Default) {
			const BatchedColorData data{{rgba.a1d[0], rgba.a1d[1], rgba.a1d[2], rgba.a1d[3]},
				draw.state.get_color_scale()};
			if (layered) {
				const BatchedLayerData withLayer{data, static_cast<float>(layerFilter)};
				return upload.uploadConstants(&withLayer, sizeof(withLayer));
			}
			return upload.uploadConstants(&data, sizeof(data));
		}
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
		for (unsigned i = 0; i < 4; ++i) {
			data.color.a1d[i] = rgba.a1d[i];
		}
		data.baseMapIndex = static_cast<int>(draw.layer);
		data.alphaTexture = draw.state.get_texture_type() == TCACHE_TYPE_AABITMAP;
		data.noTexturing = draw.state.get_texture_map(TM_BASE_TYPE) < 0;
		data.srgb = target.hdr;
		data.intensity = draw.state.get_color_scale();
		data.alphaThreshold = draw.alphaThreshold;
		return upload.uploadConstants(&data, sizeof(data));
	}();
	graphics::matrix_uniforms matrices{gr_model_view_matrix, gr_projection_matrix};
	if (target.flipClipY) {
		for (std::size_t column = 0; column < 4; ++column) {
			matrices.projMatrix.a1d[column * 4 + 1] *= -1.0f;
		}
	}
	switch (target.sourceClipDepth) {
	case ClipDepth::OpenGL:
		// Remap only clip Z: z' = (z + w) / 2. Keep shared GL matrices
		// untouched and leave homogeneous W unchanged.
		for (std::size_t column = 0; column < 4; ++column) {
			auto* position = matrices.projMatrix.a1d + column * 4;
			position[2] = 0.5f * (position[2] + position[3]);
		}
		break;
	case ClipDepth::ZeroToOne:
		break;
	default:
		throw std::invalid_argument("Unknown clip-depth convention for engine primitive");
	}
	if (target.rasterJitterUv[0] != 0 || target.rasterJitterUv[1] != 0) {
		// Ordinary targets keep their original shared projection. Only
		// the approved static sky draw gets the stock FSR world jitter.
		for (std::size_t column = 0; column < 4; ++column) {
			auto* position = matrices.projMatrix.a1d + column * 4;
			position[0] += 2 * target.rasterJitterUv[0] * position[3];
			position[1] -= 2 * target.rasterJitterUv[1] * position[3];
		}
	}
	const auto viewProj = upload.uploadConstants(&matrices, sizeof(matrices));
	upload.retain(draw.texture.resource());
	const auto tables = _layout.reserve(descriptors);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC culled{generic.gpu, static_cast<UINT>(generic.size)};
	const D3D12_CONSTANT_BUFFER_VIEW_DESC transforms{viewProj.gpu, static_cast<UINT>(viewProj.size)};
	_device->CreateConstantBufferView(&culled, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0));
	_device->CreateConstantBufferView(&transforms, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 1));
	draw.texture.createArrayView(_layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32));
	if (layered) {
		upload.retain(draw.entryDepth);
		_device->CreateShaderResourceView(draw.entryDepth, &draw.entryDepthView,
			_layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 192));
	}
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	const auto address = samplerAddress(draw.state);
	sampler.AddressU = sampler.AddressV = sampler.AddressW = address;
	sampler.MaxAnisotropy = 1;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	_device->CreateSampler(&sampler, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32));

	_layout.apply(list, descriptors, tables);
	list->SetPipelineState(pso);
	if (target.hudCoverage.ptr) {
		const D3D12_CPU_DESCRIPTOR_HANDLE color[] = {target.color, target.hudCoverage};
		list->OMSetRenderTargets(2, color, FALSE, target.depth.ptr ? &target.depth : nullptr);
	} else {
		list->OMSetRenderTargets(1, &target.color, FALSE, target.depth.ptr ? &target.depth : nullptr);
	}
	const auto stencilReference = draw.state.is_stencil_enabled()
		? static_cast<UINT>(draw.state.get_stencil_func().ref & 0xff)
		: draw.globalStencilMode == GR_STENCIL_NONE ? 0u : 1u;
	list->OMSetStencilRef(stencilReference);
	list->RSSetViewports(1, &target.viewport);
	list->RSSetScissorRects(1, &target.scissor);
	recordPrimitives(list, buffers, upload, ia, draw.topology, draw.buffer, draw.byteOffset, draw.first, draw.count);
}

} // namespace graphics::directx12
