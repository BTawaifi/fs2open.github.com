#include "engine_shield_impact.h"

#include "graphics/material.h"
#include "graphics/matrix.h"
#include "graphics/shader_types.h"
#include "graphics/util/uniform_structs.h"
#include <cmath>

namespace graphics::directx12 {
namespace {
constexpr ShaderLayout::Register Layout[]{
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0, 2},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 1},
};
using Data = generic_data::shield_impact_data;
static_assert(sizeof(Data) == 176 && offsetof(Data, hitNormal) == 128 && offsetof(Data, shieldMapIndex) == 160);
}

EngineShieldImpact::EngineShieldImpact(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps)
	: _device(device), _buffers(buffers), _bitmaps(bitmaps), _layout(device, Layout, std::size(Layout)),
	  _shader(embeddedStockShader(StockShader::ShieldImpact))
{
	if (!_shader) {
		throw std::logic_error("D3D12 shield impact requires its audited stock shader pair");
	}
}

ID3D12PipelineState* EngineShieldImpact::pipeline(const InputAssembly& input, DXGI_FORMAT color, DXGI_FORMAT depth, bool additive)
{
	std::vector<UINT> key{static_cast<UINT>(color), static_cast<UINT>(depth), additive ? 1u : 0u};
	for (const auto& element : input.elements) {
		key.insert(key.end(), {element.SemanticIndex, element.Format, element.AlignedByteOffset});
	}
	if (const auto found = _pipelines.find(key); found != _pipelines.end()) {
		return found->second.Get();
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = _layout.signature();
	pso.VS = _shader.vertex;
	pso.PS = _shader.pixel;
	pso.InputLayout = {input.elements.data(), static_cast<UINT>(input.elements.size())};
	pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pso.RasterizerState.DepthClipEnable = TRUE;
	pso.DepthStencilState.DepthEnable = TRUE;
	pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
	pso.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
	pso.DepthStencilState.BackFace = pso.DepthStencilState.FrontFace;
	auto& blend = pso.BlendState.RenderTarget[0];
	blend.BlendEnable = TRUE;
	blend.SrcBlend = blend.SrcBlendAlpha = additive ? D3D12_BLEND_ONE : D3D12_BLEND_SRC_ALPHA;
	blend.DestBlend = blend.DestBlendAlpha = additive ? D3D12_BLEND_ONE : D3D12_BLEND_INV_SRC_ALPHA;
	blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blend.LogicOp = D3D12_LOGIC_OP_NOOP;
	blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pso.SampleMask = UINT_MAX;
	pso.SampleDesc.Count = 1;
	pso.NumRenderTargets = 1;
	pso.RTVFormats[0] = color;
	pso.DSVFormat = depth;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> state;
	check(_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(state.GetAddressOf())), "Create native stock D3D12 shield impact");
	return _pipelines.emplace(std::move(key), std::move(state)).first->second.Get();
}

void EngineShieldImpact::draw(const EnginePrimitives::DrawFrame& frame, shield_material& material, primitive_type type,
	const vertex_layout& layout, gr_buffer_handle vertices, int count)
{
	if (!count) {
		return;
	}
	const auto& target = frame.target;
	const float radius = material.get_impact_radius();
	const auto blend = material.get_blend_mode();
	const auto mask = material.get_color_mask();
	if (!frame.recording.commands || !target.color.ptr || !target.depth.ptr || target.depthFormat == DXGI_FORMAT_UNKNOWN ||
		target.flipClipY || !vertices.isValid() || type != PRIM_TYPE_TRIS || count < 0 || count % 3 ||
		!std::isfinite(radius) || radius <= 0.0f || material.get_cull_mode() ||
		material.get_fill_mode() != GR_FILL_MODE_SOLID || material.get_depth_bias() ||
		material.get_depth_mode() != ZBUFFER_TYPE_READ || material.is_stencil_enabled() ||
		material.get_clip_plane().enabled || material.has_buffer_blend_modes() ||
		!mask.x || !mask.y || !mask.z || !mask.w ||
		(blend != ALPHA_BLEND_ADDITIVE && blend != ALPHA_BLEND_ALPHA_BLEND_ALPHA)) {
		throw std::invalid_argument("Unsupported D3D12 stock shield impact material or geometry");
	}
	constexpr UINT attributes = (1u << VATTRIB_POSITION) | (1u << VATTRIB_NORMAL);
	const auto input = describeInput(layout, attributes);
	if (input.inputs != attributes || input.fallbackInputs || input.rgb3Offset || !input.sourceStride) {
		throw std::invalid_argument("D3D12 shield impact requires stock positions and normals");
	}
	auto* pso = pipeline(input, target.colorFormat, target.depthFormat, blend == ALPHA_BLEND_ADDITIVE);
	const auto& texture = _bitmaps.resolve(material.get_texture_map(TM_BASE_TYPE), false, frame.recording, frame.upload);
	if (texture.layerCount() != 1 || !texture.available(frame.upload)) {
		throw std::logic_error("D3D12 shield impact needs its selected animated texture frame");
	}
	Data data{};
	vec3d minimum{{{-radius, -radius, -radius}}}, maximum{{{radius, radius, radius}}};
	vm_matrix4_set_orthographic(&data.shieldProjMatrix, &maximum, &minimum);
	auto impactOrient = material.get_impact_orient();
	auto impactPos = material.get_impact_pos();
	vm_matrix4_set_inverse_transform(&data.shieldModelViewMatrix, &impactOrient, &impactPos);
	data.hitNormal = impactOrient.vec.fvec;
	data.srgb = target.hdr ? 1 : 0;
	data.color = material.get_color();
	data.shieldMapIndex = 0;
	matrix_uniforms matrices{gr_model_view_matrix, gr_projection_matrix};
	if (target.sourceClipDepth == DefaultMaterialPass::ClipDepth::OpenGL) {
		for (std::size_t i = 0; i < 4; ++i) {
			auto* rows = matrices.projMatrix.a1d + 4 * i;
			rows[2] = 0.5f * (rows[2] + rows[3]);
		}
	}
	const auto tables = _layout.reserve(frame.descriptors);
	const auto constants = [&](UINT reg, const void* value, UINT size) {
		const auto slice = frame.upload.uploadConstants(value, size);
		const D3D12_CONSTANT_BUFFER_VIEW_DESC view{slice.gpu, static_cast<UINT>(slice.size)};
		_device->CreateConstantBufferView(&view, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, reg));
	};
	constants(0, &data, sizeof(data));
	constants(1, &matrices, sizeof(matrices));
	frame.upload.retain(texture.resource());
	texture.createArrayView(_layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32));
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxAnisotropy = 1;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	_device->CreateSampler(&sampler, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32));
	auto* list = frame.recording.commands;
	_layout.apply(list, frame.descriptors, tables);
	list->SetPipelineState(pso);
	list->OMSetRenderTargets(1, &target.color, FALSE, &target.depth);
	list->RSSetViewports(1, &target.viewport);
	list->RSSetScissorRects(1, &target.scissor);
	recordPrimitives(list, _buffers, frame.upload, input, type, vertices, 0, 0, count);
}

}
