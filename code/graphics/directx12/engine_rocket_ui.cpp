#include "engine_rocket_ui.h"

#include "graphics/material.h"
#include "graphics/shader_types.h"
#include "graphics/util/uniform_structs.h"
#include "shader_pack.h"

#include <cmath>
#include <cstring>
#include <limits>

namespace graphics::directx12 {
namespace {

using RocketData = graphics::generic_data::rocketui_data;
static_assert(offsetof(RocketData, projMatrix) == 0 && offsetof(RocketData, offset) == 64 &&
	offsetof(RocketData, textured) == 72 && offsetof(RocketData, baseMapIndex) == 76 &&
	offsetof(RocketData, horizontalSwipeOffset) == 80 && sizeof(RocketData) == 96);
constexpr UINT RocketPayloadBytes = 84;

constexpr ShaderLayout::Register Registers[] = {
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 1},
};

InputAssembly rocketInput(const vertex_layout& layout)
{
	if (layout.get_num_vertex_components() != 3 ||
		!layout.resident_vertex_format(vertex_format_data::POSITION2) ||
		!layout.resident_vertex_format(vertex_format_data::COLOR4) ||
		!layout.resident_vertex_format(vertex_format_data::TEX_COORD2)) {
		throw std::invalid_argument("D3D12 Rocket UI requires the stock position, packed color and UV layout");
	}
	constexpr UINT Attributes = (1u << VATTRIB_POSITION) | (1u << VATTRIB_COLOR) | (1u << VATTRIB_TEXCOORD);
	auto input = describeInput(layout, Attributes);
	if (input.inputs != Attributes || input.fallbackInputs || input.rgb3Offset ||
		!input.stride || input.stride != input.sourceStride) {
		throw std::invalid_argument("Invalid indexed D3D12 Rocket UI input layout");
	}
	return input;
}

} // namespace

EngineRocketUI::EngineRocketUI(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps)
	: _device(device), _buffers(buffers), _bitmaps(bitmaps), _layout(device, Registers, std::size(Registers))
{
	requireStockShaderSupport(device);
	if (!embeddedStockShader(StockShader::RocketUI)) {
		throw std::runtime_error("Missing audited stock DXIL for Rocket UI");
	}
}

ID3D12PipelineState* EngineRocketUI::pipeline(const InputAssembly& input,
	const DefaultMaterialPass::Target& target, UINT8 writeMask)
{
	std::array<UINT, 6> key{target.colorFormat, target.preserveCoverageAlpha, writeMask, 0, 0, 0};
	for (const auto& elem : input.elements) {
		// Stock shader locations POSITION, COLOR, UV are TEXCOORD0, 1, 2.
		key.at(3 + elem.SemanticIndex) = elem.AlignedByteOffset;
	}
	if (const auto existing = _pipelines.find(key); existing != _pipelines.end()) {
		return existing->second.Get();
	}
	const auto shaders = embeddedStockShader(StockShader::RocketUI);
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = _layout.signature();
	pso.VS = shaders.vertex;
	pso.PS = shaders.pixel;
	pso.InputLayout = {input.elements.data(), static_cast<UINT>(input.elements.size())};
	pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pso.RasterizerState.DepthClipEnable = TRUE;
	pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	pso.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
	pso.DepthStencilState.BackFace = pso.DepthStencilState.FrontFace;
	auto& blend = pso.BlendState.RenderTarget[0];
	blend.BlendEnable = TRUE;
	blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
	blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
	// On the composed UI layer alpha represents coverage, not another
	// color channel multiplied by the source coverage a second time.
	blend.SrcBlendAlpha = target.preserveCoverageAlpha ? D3D12_BLEND_ONE : D3D12_BLEND_SRC_ALPHA;
	blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blend.LogicOp = D3D12_LOGIC_OP_NOOP;
	blend.RenderTargetWriteMask = writeMask;
	pso.NumRenderTargets = 1;
	pso.RTVFormats[0] = target.colorFormat;
	pso.SampleMask = std::numeric_limits<UINT>::max();
	pso.SampleDesc.Count = 1;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> state;
	check(_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(state.GetAddressOf())),
		"Create stock D3D12 Rocket UI pipeline");
	return _pipelines.emplace(key, std::move(state)).first->second.Get();
}

void EngineRocketUI::draw(const EnginePrimitives::DrawFrame& frame, const interface_material& material,
	primitive_type type, const vertex_layout& layout, int count, gr_buffer_handle vertices, gr_buffer_handle indices,
	int logicalWidth, int logicalHeight, UINT drawableWidth, UINT drawableHeight, bool colorWritesEnabled,
	int globalStencilMode)
{
	const auto& target = frame.target;
	if (!count || target.scissor.left >= target.scissor.right || target.scissor.top >= target.scissor.bottom) {
		return;
	}
	const auto offset = material.get_offset();
	const auto swipe = material.get_horizontal_swipe();
	const auto bitmap = material.get_texture_map(TM_BASE_TYPE);
	if (count < 0 || count % 3 || type != PRIM_TYPE_TRIS || !vertices.isValid() || !indices.isValid() ||
		logicalWidth <= 0 || logicalHeight <= 0 || !drawableWidth || !drawableHeight || !frame.recording.commands ||
		!target.color.ptr || target.colorFormat == DXGI_FORMAT_UNKNOWN ||
		material.get_shader_type() != SDR_TYPE_ROCKET_UI || material.is_textured() != (bitmap >= 0) ||
		material.get_texture_type() != TCACHE_TYPE_INTERFACE ||
		material.get_depth_mode() != ZBUFFER_TYPE_NONE || material.is_stencil_enabled() ||
		globalStencilMode != GR_STENCIL_NONE || material.get_cull_mode() ||
		material.get_fill_mode() != GR_FILL_MODE_SOLID || material.get_depth_bias() ||
		material.get_layer_filter() || material.get_clip_plane().enabled || material.has_buffer_blend_modes() ||
		material.get_blend_mode() != ALPHA_BLEND_ALPHA_BLEND_ALPHA ||
		!std::isfinite(offset.x) || !std::isfinite(offset.y) || std::isnan(swipe)) {
		throw std::invalid_argument("Invalid or unsupported stock D3D12 Rocket UI draw");
	}
	const auto input = rocketInput(layout);
	const auto& rawVertices = _buffers.data(vertices.value());
	const auto& rawIndices = _buffers.data(indices.value());
	const auto indexBytes = static_cast<std::uint64_t>(count) * sizeof(std::uint32_t);
	if (rawVertices.empty() || rawVertices.size() % input.stride || indexBytes > rawIndices.size() ||
		indexBytes > std::numeric_limits<UINT>::max() || rawVertices.size() > std::numeric_limits<UINT>::max()) {
		throw std::out_of_range("D3D12 Rocket UI index or vertex span exceeds its native buffer");
	}
	const auto vertexCount = rawVertices.size() / input.stride;
	for (int i = 0; i < count; ++i) {
		std::uint32_t index;
		std::memcpy(&index, rawIndices.data() + sizeof(index) * static_cast<std::size_t>(i), sizeof(index));
		if (index >= vertexCount) {
			throw std::out_of_range("D3D12 Rocket UI index references a missing vertex");
		}
	}

	const auto mask = material.get_color_mask();
	const auto writeMask = static_cast<UINT8>(colorWritesEnabled
		? (mask.x ? D3D12_COLOR_WRITE_ENABLE_RED : 0) | (mask.y ? D3D12_COLOR_WRITE_ENABLE_GREEN : 0) |
			(mask.z ? D3D12_COLOR_WRITE_ENABLE_BLUE : 0) | (mask.w ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0)
		: 0);
	auto* pso = pipeline(input, target, writeMask);
	const auto& texture = _bitmaps.resolve(bitmap, false, frame.recording, frame.upload);
	if (texture.layerCount() != 1 || !texture.available(frame.upload)) {
		throw std::runtime_error("Stock D3D12 Rocket UI requires a ready single-frame texture");
	}
	frame.upload.retain(texture.resource());
	RocketData data{};
	// Both native windows and native texture targets are top-left. This is
	// the stock 2D projection composed with the viewport, without mutating
	// any shared projection/view state or temporarily changing a viewport.
	data.projMatrix.a1d[0] = 2.0f / logicalWidth;
	data.projMatrix.a1d[5] = -2.0f / logicalHeight;
	data.projMatrix.a1d[12] = -1.0f;
	data.projMatrix.a1d[13] = 1.0f;
	data.projMatrix.a1d[14] = 0.5f;
	data.projMatrix.a1d[15] = 1.0f;
	data.offset = offset;
	data.textured = bitmap >= 0 ? 1 : 0;
	data.baseMapIndex = 0;
	data.horizontalSwipeOffset = swipe; // Positive infinity is the stock no-swipe value.
	const auto constants = frame.upload.uploadConstants(&data, RocketPayloadBytes);
	const auto tables = _layout.reserve(frame.descriptors);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{constants.gpu, static_cast<UINT>(constants.size)};
	_device->CreateConstantBufferView(&cbv, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0));
	texture.createArrayView(_layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32));
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.MaxAnisotropy = 1;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	_device->CreateSampler(&sampler, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32));
	auto* list = frame.recording.commands;
	const auto vertexSlice = _buffers.bind(vertices.value(), list, frame.upload);
	const auto indexSlice = _buffers.bindRange(indices.value(), 0, indexBytes, list, frame.upload);
	const D3D12_VERTEX_BUFFER_VIEW vb{vertexSlice.address, static_cast<UINT>(vertexSlice.bytes), input.stride};
	const D3D12_INDEX_BUFFER_VIEW ib{indexSlice.address, static_cast<UINT>(indexSlice.bytes), DXGI_FORMAT_R32_UINT};
	const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(drawableWidth), static_cast<float>(drawableHeight), 0, 1};
	_layout.apply(list, frame.descriptors, tables);
	list->SetPipelineState(pso);
	list->OMSetRenderTargets(1, &target.color, FALSE, nullptr);
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &target.scissor);
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->IASetVertexBuffers(0, 1, &vb);
	list->IASetIndexBuffer(&ib);
	list->DrawIndexedInstanced(static_cast<UINT>(count), 1, 0, 0, 0);
}

} // namespace graphics::directx12
