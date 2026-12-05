#include "engine_decals.h"

#include "graphics/material.h"
#include "graphics/util/uniform_structs.h"
#include "math/vecmat.h"

#include <cstring>

namespace graphics::directx12 {
namespace {

constexpr ShaderLayout::Register Layout[]{
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 2, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 3, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 3},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 3},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 128, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 192, 1},
};
constexpr D3D12_INPUT_ELEMENT_DESC Input[]{
	{"TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
	{"TEXCOORD", 8, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
	{"TEXCOORD", 9, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
	{"TEXCOORD", 10, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
	{"TEXCOORD", 11, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 48, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
};

static_assert(sizeof(vec3d) == 12 && sizeof(matrix4) == 64);
static_assert(sizeof(decal_globals) == 272 && offsetof(decal_globals, viewportSize) == 256);
static_assert(sizeof(decal_info) == 32 && offsetof(decal_info, glow_blend_mode) == 16);

bool additive(gr_alpha_blend mode)
{
	if (mode != ALPHA_BLEND_ADDITIVE && mode != ALPHA_BLEND_ALPHA_BLEND_ALPHA) {
		throw std::invalid_argument("D3D12 projected decals support stock additive or alpha blending");
	}
	return mode == ALPHA_BLEND_ADDITIVE;
}

D3D12_RENDER_TARGET_BLEND_DESC blend(bool active, bool add)
{
	D3D12_RENDER_TARGET_BLEND_DESC result{};
	result.BlendEnable = active ? TRUE : FALSE;
	result.SrcBlend = result.SrcBlendAlpha = add ? D3D12_BLEND_ONE : D3D12_BLEND_SRC_ALPHA;
	result.DestBlend = result.DestBlendAlpha = add ? D3D12_BLEND_ONE : D3D12_BLEND_INV_SRC_ALPHA;
	result.BlendOp = result.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	result.LogicOp = D3D12_LOGIC_OP_NOOP;
	result.RenderTargetWriteMask = active ?
		D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE : 0;
	return result;
}
}

EngineDecals::EngineDecals(ID3D12Device* device, BufferStore& buffers, EngineUniforms& uniforms, EngineBitmaps& bitmaps)
	: _device(device), _buffers(buffers), _uniforms(uniforms), _bitmaps(bitmaps), _layout(device, Layout, std::size(Layout))
{
}

ID3D12PipelineState* EngineDecals::pipeline(bool sceneNormal, bool additiveDiffuse, bool additiveEmissive)
{
	const auto key = (sceneNormal ? 1u : 0u) | (additiveDiffuse ? 2u : 0u) | (additiveEmissive ? 4u : 0u);
	auto& state = _pipelines.at(key);
	if (state) {
		return state.Get();
	}
	const auto shader = embeddedStockShader(sceneNormal ? StockShader::DecalSceneNormal : StockShader::DecalDerivatives);
	if (!shader) {
		throw std::logic_error("D3D12 projected decal shader variant is unavailable");
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = _layout.signature();
	pso.VS = shader.vertex;
	pso.PS = shader.pixel;
	pso.InputLayout = {Input, static_cast<UINT>(std::size(Input))};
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
	pso.BlendState.IndependentBlendEnable = TRUE;
	pso.NumRenderTargets = SceneTargets::ColorCount;
	for (UINT i = 0; i < pso.NumRenderTargets; ++i) {
		pso.RTVFormats[i] = SceneTargets::colorFormat(static_cast<SceneTargets::Color>(i));
		pso.BlendState.RenderTarget[i] = blend(false, true);
	}
	pso.BlendState.RenderTarget[static_cast<UINT>(SceneTargets::Color::Scene)] = blend(true, additiveDiffuse);
	pso.BlendState.RenderTarget[static_cast<UINT>(SceneTargets::Color::Normal)] = blend(true, true);
	pso.BlendState.RenderTarget[static_cast<UINT>(SceneTargets::Color::Emissive)] = blend(true, additiveEmissive);
	pso.DSVFormat = SceneTargets::DepthFormat;
	pso.SampleDesc.Count = 1;
	pso.SampleMask = UINT_MAX;
	check(_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(state.GetAddressOf())), "Create D3D12 stock projected decal pipeline");
	return state.Get();
}

void EngineDecals::draw(const SwapChain::Recording& frame, FrameUpload& upload, FrameDescriptors& descriptors,
	const SceneTargets::DecalViews& target, const D3D12_RECT& clip, bool openGlDepth, const decal_material& material,
	primitive_type type, const vertex_layout& layout, int count, const indexed_vertex_source& source,
	gr_buffer_handle instanceBuffer, int instances)
{
	if (!count || !instances || clip.left >= clip.right || clip.top >= clip.bottom) {
		return;
	}
	const auto mask = material.get_color_mask();
	if (type != PRIM_TYPE_TRIS || count < 0 || count % 3 || instances < 0 || !frame.commands ||
		!source.Vbuffer_handle.isValid() || !source.Ibuffer_handle.isValid() || !instanceBuffer.isValid() ||
		source.Base_vertex_offset || source.Index_offset || layout.get_num_vertex_components() != 2 ||
		material.get_shader_type() != SDR_TYPE_DECAL || material.get_depth_mode() != ZBUFFER_TYPE_READ ||
		material.get_cull_mode() || material.is_stencil_enabled() || material.get_clip_plane().enabled ||
		material.get_fill_mode() != GR_FILL_MODE_SOLID || material.get_depth_bias() ||
		material.get_blend_mode(1) != ALPHA_BLEND_ADDITIVE || !mask.x || !mask.y || !mask.z || mask.w ||
		!target.readDepth.ptr || !target.depth.image || !target.normal.image || !target.width || !target.height) {
		throw std::invalid_argument("Unsupported stock D3D12 projected decal draw");
	}
	const auto& box = *layout.get_vertex_component(0);
	const auto& inst = *layout.get_vertex_component(1);
	using V = vertex_format_data;
	if (box.format_type != V::POSITION3 || box.offset || box.buffer_number || box.divisor || box.stride != sizeof(vec3d) ||
		inst.format_type != V::MATRIX4 || inst.offset || inst.buffer_number != 1 || inst.divisor != 1 || inst.stride != sizeof(matrix4)) {
		throw std::invalid_argument("D3D12 decal requires stock indexed box and matrix instance streams");
	}
	const auto& vertexBytes = _buffers.data(source.Vbuffer_handle.value());
	const auto& indexBytes = _buffers.data(source.Ibuffer_handle.value());
	const auto indexSize = static_cast<std::size_t>(count) * sizeof(std::uint32_t);
	const auto instanceSize = static_cast<std::size_t>(instances) * sizeof(matrix4);
	if (vertexBytes.empty() || vertexBytes.size() > UINT_MAX || vertexBytes.size() % sizeof(vec3d) ||
		indexSize > UINT_MAX || instanceSize > UINT_MAX || indexSize > indexBytes.size() ||
		instanceSize > _buffers.data(instanceBuffer.value()).size()) {
		throw std::out_of_range("D3D12 decal geometry exceeds its stock buffers");
	}
	for (std::size_t byte = 0; byte < indexSize; byte += sizeof(std::uint32_t)) {
		std::uint32_t index;
		std::memcpy(&index, indexBytes.data() + byte, sizeof(index));
		if (index >= vertexBytes.size() / sizeof(vec3d)) {
			throw std::out_of_range("D3D12 decal index exceeds its projection box geometry");
		}
	}
	const auto global = _uniforms.constants(uniform_block_type::DecalGlobals, upload, sizeof(decal_globals));
	const auto info = _uniforms.constants(uniform_block_type::DecalInfo, upload, sizeof(decal_info));
	decal_globals globals;
	decal_info data;
	std::memcpy(&globals, global.cpu, sizeof(globals));
	std::memcpy(&data, info.cpu, sizeof(data));
	if (openGlDepth) {
		for (std::size_t column = 0; column < 4; ++column) {
			auto* rows = globals.projMatrix.a1d + column * 4;
			rows[2] = (rows[2] + rows[3]) * 0.5f;
		}
		if (!vm_inverse_matrix4(&globals.invProjMatrix, &globals.projMatrix)) {
			throw std::invalid_argument("D3D12 decal projection is singular");
		}
	}
	globals.viewportSize.x = static_cast<float>(target.width);
	globals.viewportSize.y = static_cast<float>(target.height);
	std::memcpy(global.cpu, &globals, sizeof(globals));
	const bool addDiffuse = additive(material.get_blend_mode(0)), addEmissive = additive(material.get_blend_mode(2));
	if (data.diffuse_blend_mode != int(addDiffuse) || data.glow_blend_mode != int(addEmissive)) {
		throw std::invalid_argument("D3D12 decal blend uniforms disagree with material");
	}
	auto* pso = pipeline(data.normal_index < 0, addDiffuse, addEmissive);
	auto* list = frame.commands;
	const auto vertices = _buffers.bind(source.Vbuffer_handle.value(), list, upload);
	const auto indices = _buffers.bindRange(source.Ibuffer_handle.value(), 0, indexSize, list, upload);
	const auto instanced = _buffers.bindRange(instanceBuffer.value(), 0, instanceSize, list, upload);
	const auto tables = _layout.reserve(descriptors);
	const auto slot = [&](D3D12_DESCRIPTOR_RANGE_TYPE kind, UINT space, UINT reg) {
		return _layout.cpuSlot(tables, kind, space, reg);
	};
	const D3D12_CONSTANT_BUFFER_VIEW_DESC gcbv{global.gpu, static_cast<UINT>(global.size)}, icbv{info.gpu, static_cast<UINT>(info.size)};
	_device->CreateConstantBufferView(&gcbv, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 2));
	_device->CreateConstantBufferView(&icbv, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 3));
	_device->CreateShaderResourceView(target.depth.image, &target.depth.view, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 128));
	_device->CreateShaderResourceView(target.normal.image, &target.normal.view, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 192));
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	sampler.MaxAnisotropy = 1;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	D3D12_SHADER_RESOURCE_VIEW_DESC empty{};
	empty.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	empty.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	empty.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	empty.Texture2DArray.MipLevels = empty.Texture2DArray.ArraySize = 1;
	const int maps[]{material.get_texture_map(TM_BASE_TYPE), material.get_texture_map(TM_GLOW_TYPE),
		material.get_texture_map(TM_NORMAL_TYPE)};
	const int slices[]{data.diffuse_index, data.glow_index, data.normal_index};
	for (UINT i = 0; i < std::size(maps); ++i) {
		const auto view = slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32 + i);
		if (maps[i] < 0 && slices[i] == -1) {
			_device->CreateShaderResourceView(nullptr, &empty, view);
		} else {
			if (maps[i] < 0 || slices[i] < 0 || static_cast<UINT>(slices[i]) >= _bitmaps.arrayLayerCount(maps[i])) {
				throw std::invalid_argument("D3D12 decal texture slice is outside stock animation");
			}
			const auto& texture = _bitmaps.resolveArray(maps[i], frame, upload);
			upload.retain(texture.resource());
			texture.createArrayView(view);
		}
		_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32 + i));
	}
	const D3D12_VERTEX_BUFFER_VIEW vbo[]{
		{vertices.address, static_cast<UINT>(vertexBytes.size()), sizeof(vec3d)},
		{instanced.address, static_cast<UINT>(instanceSize), sizeof(matrix4)},
	};
	const D3D12_INDEX_BUFFER_VIEW ibo{indices.address, static_cast<UINT>(indexSize), DXGI_FORMAT_R32_UINT};
	const D3D12_VIEWPORT viewport{0, 0, globals.viewportSize.x, globals.viewportSize.y, 0, 1};
	_layout.apply(list, descriptors, tables);
	list->SetPipelineState(pso);
	list->OMSetRenderTargets(SceneTargets::ColorCount, target.colors.data(), FALSE, &target.readDepth);
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &clip);
	list->IASetVertexBuffers(0, static_cast<UINT>(std::size(vbo)), vbo);
	list->IASetIndexBuffer(&ibo);
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->DrawIndexedInstanced(static_cast<UINT>(count), static_cast<UINT>(instances), 0, 0, 0);
}

}
