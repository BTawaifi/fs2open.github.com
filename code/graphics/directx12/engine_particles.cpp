#include "engine_particles.h"
#include "engine_adaptive_lens_map.h"

#include "graphics/material.h"
#include "graphics/matrix.h"
#include "graphics/shader_types.h"
#include "graphics/util/uniform_structs.h"

#include <cmath>
#include <cstring>

namespace graphics::directx12 {
namespace {

struct ParticleData {
	float width, height, nearZ, farZ;
	std::int32_t linearDepth, srgb, blendAlpha, layerFilter;
};
static_assert(sizeof(ParticleData) == 32 && offsetof(ParticleData, blendAlpha) == 24 &&
	offsetof(ParticleData, layerFilter) == 28);
static_assert(sizeof(matrix_uniforms) == 128 && offsetof(matrix_uniforms, projMatrix) == 64);

constexpr ShaderLayout::Register Layout[]{
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0, 2},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 128, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 128, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 192, 1},
};

const vertex_format_data& textureCoordinates(const vertex_layout& layout)
{
	for (std::size_t index = 0; index < layout.get_num_vertex_components(); ++index) {
		const auto& uv = *layout.get_vertex_component(index);
		if (uv.format_type == vertex_format_data::TEX_COORD4 && uv.buffer_number == 0 && uv.divisor == 0 &&
			uv.offset <= uv.stride && uv.stride - uv.offset >= sizeof(float) * 4) {
			return uv;
		}
	}
	throw std::invalid_argument("D3D12 soft particles require a stock TEX_COORD4 stream");
}

void bindConstants(ID3D12Device* device, FrameUpload& upload, D3D12_CPU_DESCRIPTOR_HANDLE slot,
	const void* data, UINT bytes)
{
	const auto block = upload.uploadConstants(data, bytes);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{block.gpu, static_cast<UINT>(block.size)};
	device->CreateConstantBufferView(&cbv, slot);
}

} // namespace

EngineParticles::EngineParticles(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps, StockShaderPair temporal)
	: _device(device), _buffers(buffers), _bitmaps(bitmaps), _layout(device, Layout, std::size(Layout)),
	  _shader(embeddedStockShader(StockShader::SoftParticle)),
	  _layerShader(embeddedStockShader(StockShader::SoftParticleLayer)), _temporal(temporal)
{
	if (!_shader) {
		throw std::runtime_error("D3D12 soft particles require an audited stock shader pair");
	}
}

ID3D12PipelineState* EngineParticles::pipeline(const InputAssembly& input, gr_alpha_blend mode, bool layered, bool temporal)
{
	std::vector<UINT> key{static_cast<UINT>(mode), layered ? 1u : 0u, temporal ? 1u : 0u};
	for (const auto& element : input.elements) {
		key.insert(key.end(), {element.SemanticIndex, element.Format, element.AlignedByteOffset});
	}
	if (const auto found = _pipelines.find(key); found != _pipelines.end()) {
		return found->second.Get();
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = _layout.signature();
	const auto& shaders = temporal ? _temporal : (layered ? _layerShader : _shader);
	if (!shaders) {
		throw std::logic_error("D3D12 particles require the audited layered shader pair");
	}
	desc.VS = shaders.vertex;
	desc.PS = shaders.pixel;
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
	blend.BlendEnable = TRUE;
	const bool additive = mode == ALPHA_BLEND_ADDITIVE;
	blend.SrcBlend = blend.SrcBlendAlpha = additive ? D3D12_BLEND_ONE : D3D12_BLEND_SRC_ALPHA;
	blend.DestBlend = blend.DestBlendAlpha = additive ? D3D12_BLEND_ONE : D3D12_BLEND_INV_SRC_ALPHA;
	blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blend.LogicOp = D3D12_LOGIC_OP_NOOP;
	blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	desc.SampleMask = UINT_MAX;
	desc.SampleDesc.Count = 1;
	desc.NumRenderTargets = 1;
	desc.RTVFormats[0] = SceneTargets::colorFormat(SceneTargets::Color::Scene);
	if (temporal) {
		desc.NumRenderTargets = 3;
		desc.BlendState.IndependentBlendEnable = TRUE;
		for (UINT i = 1; i < 3; ++i) {
			desc.RTVFormats[i] = DXGI_FORMAT_R8_UNORM;
			auto& coverage = desc.BlendState.RenderTarget[i];
			coverage = blend;
			// union = A + currentMask * (1-A), same visible footprint.
			coverage.SrcBlend = D3D12_BLEND_ONE;
			coverage.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
			coverage.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED;
		}
	}
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
	check(_device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf())),
		"Create stock native D3D12 soft particle pipeline");
	return _pipelines.emplace(std::move(key), std::move(pso)).first->second.Get();
}

void EngineParticles::draw(const SwapChain::Recording& recording, FrameUpload& upload, FrameDescriptors& descriptors,
	const SceneTargets::WritableViews& target, D3D12_RECT clip, bool openGlClipDepth, bool hdr,
	const SceneTargets::SampledColor& depth, particle_material& material, primitive_type topology,
	const vertex_layout& layout, int first, int count, gr_buffer_handle vertices,
	const EngineBatchedSprites::EntryLayer* entryLayer, const TemporalCoverage* coverage)
{
	if (!count) {
		return;
	}
	const auto mode = material.get_blend_mode();
	const auto mask = material.get_color_mask();
	const auto filter = material.get_layer_filter();
	if (material.get_shader_type() != SDR_TYPE_EFFECT_PARTICLE || material.get_point_sprite_mode() ||
		filter < 0 || filter > 2 || ((filter != 0) != (entryLayer != nullptr)) ||
		material.get_clip_plane().enabled ||
		material.get_cull_mode() || material.get_fill_mode() != GR_FILL_MODE_SOLID || material.get_depth_bias() ||
		material.get_depth_mode() != ZBUFFER_TYPE_NONE || material.is_stencil_enabled() ||
		material.has_buffer_blend_modes() || !mask.x || !mask.y || !mask.z || !mask.w ||
		(mode != ALPHA_BLEND_ADDITIVE && mode != ALPHA_BLEND_ALPHA_BLEND_ALPHA) ||
		(topology != PRIM_TYPE_TRIS && topology != PRIM_TYPE_TRISTRIP) ||
		first < 0 || count < 3 || (topology == PRIM_TYPE_TRIS && count % 3) || !vertices.isValid()) {
		throw std::invalid_argument("Unsupported material or geometry for D3D12 soft particles");
	}
	const bool linearDepth = depth.view.Format == SceneTargets::colorFormat(SceneTargets::Color::Position);
	if (coverage && (!hdr || filter || entryLayer || linearDepth ||
		!coverage->masks[0].ptr || !coverage->masks[1].ptr ||
		!std::isfinite(coverage->jitterU) || !std::isfinite(coverage->jitterV))) {
		throw std::invalid_argument("Private temporal particles require unlayered HDR coverage and paired native depth");
	}
	if (!recording.commands || !target.color.ptr || !target.width || !target.height ||
		!depth.image || (!linearDepth && depth.view.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS) ||
		depth.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
		depth.view.Texture2D.MostDetailedMip != 0 || depth.view.Texture2D.MipLevels != 1 ||
		depth.image->GetDesc().Width != target.width || depth.image->GetDesc().Height != target.height ||
		clip.left < 0 || clip.top < 0 || clip.right > static_cast<LONG>(target.width) ||
		clip.bottom > static_cast<LONG>(target.height) ||
		!std::isfinite(Min_draw_distance) || !std::isfinite(Max_draw_distance) ||
		Min_draw_distance <= 0 || Max_draw_distance <= Min_draw_distance) {
		throw std::invalid_argument("D3D12 soft particles require stock clip distances and an active sampled scene depth");
	}
	if (clip.left >= clip.right || clip.top >= clip.bottom) {
		return;
	}

	std::optional<SceneTargets::SampledColor> entry;
	if (entryLayer) {
		if (!entryLayer->map.entryReady(recording, upload, entryLayer->bubble, target.width, target.height)) {
			throw std::logic_error("D3D12 split particles require the current full-resolution entry map");
		}
		entry = entryLayer->map.sampled(recording, upload);
		if (!entry || !entry->image) {
			throw std::logic_error("D3D12 split particle entry map lease expired");
		}
	}

	using V = vertex_format_data;
	if (!layout.resident_vertex_format(V::POSITION3) || !layout.resident_vertex_format(V::COLOR4) ||
		!layout.resident_vertex_format(V::RADIUS)) {
		throw std::invalid_argument("D3D12 soft particles require POSITION3/COLOR4/TEX_COORD4/RADIUS");
	}
	constexpr UINT attributes = (1u << VATTRIB_POSITION) | (1u << VATTRIB_COLOR) |
		(1u << VATTRIB_TEXCOORD) | (1u << VATTRIB_RADIUS);
	const auto input = describeInput(layout, attributes);
	const auto& uv = textureCoordinates(layout);
	const auto& raw = _buffers.data(vertices.value());
	const auto vertexCount = raw.size() / uv.stride;
	if (input.inputs != attributes || input.fallbackInputs || input.rgb3Offset ||
		static_cast<std::size_t>(first) > vertexCount ||
		static_cast<std::size_t>(count) > vertexCount - static_cast<std::size_t>(first)) {
		throw std::out_of_range("D3D12 soft particle vertex span exceeds its stock batch");
	}

	const auto bitmap = material.get_texture_map(TM_BASE_TYPE);
	const auto layers = _bitmaps.arrayLayerCount(bitmap);
	float triangleLayer = 0;
	for (int i = 0; i < count; ++i) {
		float layer;
		const auto offset = (static_cast<std::size_t>(first) + i) * uv.stride + uv.offset + 2 * sizeof(float);
		std::memcpy(&layer, raw.data() + offset, sizeof(layer));
		if (!std::isfinite(layer) || layer < 0 || layer >= static_cast<float>(layers) || std::floor(layer) != layer) {
			throw std::invalid_argument("D3D12 soft particle vertices reference an invalid bitmap layer");
		}
		if (i == 0 || (topology == PRIM_TYPE_TRIS && i % 3 == 0)) {
			triangleLayer = layer;
		} else if (layer != triangleLayer) {
			throw std::invalid_argument("D3D12 soft particle primitives interpolate between bitmap layers");
		}
	}
	const auto& texture = _bitmaps.resolveArray(bitmap, recording, upload);
	if (!texture.available(upload) || texture.layerCount() != layers) {
		throw std::runtime_error("D3D12 soft particles need a resident texture-array view");
	}
	auto* pso = pipeline(input, mode, entry.has_value(), coverage != nullptr);
	upload.retain(texture.resource());
	upload.retain(depth.image);
	if (entry) {
		upload.retain(entry->image);
	}
	const ParticleData data{static_cast<float>(target.width), static_cast<float>(target.height), Min_draw_distance,
		Max_draw_distance, linearDepth ? 1 : 0, hdr ? 1 : 0, mode == ALPHA_BLEND_ADDITIVE ? 0 : 1, filter};
	matrix_uniforms matrices{gr_model_view_matrix, gr_projection_matrix};
	if (openGlClipDepth || coverage) {
		for (std::size_t column = 0; column < 4; ++column) {
			auto* entry = matrices.projMatrix.a1d + column * 4;
			if (openGlClipDepth) {
				entry[2] = (entry[2] + entry[3]) * 0.5f;
			}
			if (coverage) {
				entry[0] += 2 * coverage->jitterU * entry[3];
				entry[1] -= 2 * coverage->jitterV * entry[3];
			}
		}
	}
	const auto tables = _layout.reserve(descriptors);
	const auto slot = [&](D3D12_DESCRIPTOR_RANGE_TYPE type, UINT space, UINT reg) {
		return _layout.cpuSlot(tables, type, space, reg);
	};
	bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0), &data, sizeof(data));
	bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 1), &matrices, sizeof(matrices));
	texture.createArrayView(slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32));
	_device->CreateShaderResourceView(depth.image, &depth.view, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 128));
	D3D12_SHADER_RESOURCE_VIEW_DESC emptyEntry{};
	emptyEntry.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	emptyEntry.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	emptyEntry.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	emptyEntry.Texture2D.MipLevels = 1;
	_device->CreateShaderResourceView(entry ? entry->image : nullptr, entry ? &entry->view : &emptyEntry,
		slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 192));
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.MaxAnisotropy = 1;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 128));
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	switch (material.get_texture_addressing()) {
	case TMAP_ADDRESS_CLAMP: break;
	case TMAP_ADDRESS_WRAP: sampler.AddressU = sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP; break;
	case TMAP_ADDRESS_MIRROR: sampler.AddressU = sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_MIRROR; break;
	default: throw std::invalid_argument("Unsupported D3D12 soft particle sampler addressing");
	}
	_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32));

	auto* list = recording.commands;
	const D3D12_VIEWPORT viewport{0, 0, data.width, data.height, 0, 1};
	_layout.apply(list, descriptors, tables);
	list->SetPipelineState(pso);
	if (coverage) {
		const D3D12_CPU_DESCRIPTOR_HANDLE outputs[]{target.color, coverage->masks[0], coverage->masks[1]};
		list->OMSetRenderTargets(3, outputs, FALSE, nullptr);
	} else {
		list->OMSetRenderTargets(1, &target.color, FALSE, nullptr);
	}
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &clip);
	recordPrimitives(list, _buffers, upload, input, topology, vertices, 0, first, count);
}

} // namespace graphics::directx12
