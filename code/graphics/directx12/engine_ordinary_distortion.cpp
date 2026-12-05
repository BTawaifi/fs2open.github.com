#include "engine_ordinary_distortion.h"

#include "graphics/material.h"
#include "graphics/matrix.h"
#include "graphics/shader_types.h"
#include "graphics/util/uniform_structs.h"

#include <cmath>
#include <cstring>

namespace graphics::directx12 {
namespace {

using DistortionData = generic_data::effect_distort_stock_data;
static_assert(sizeof(DistortionData) == 16 && offsetof(DistortionData, window_height) == 4);
static_assert(sizeof(matrix_uniforms) == 128 && offsetof(matrix_uniforms, projMatrix) == 64);

constexpr ShaderLayout::Register Layout[]{
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0, 2},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 160, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 160, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 192, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 192, 1},
};

const vertex_format_data& textureCoordinates(const vertex_layout& layout)
{
	using V = vertex_format_data;
	for (size_t i = 0; i < layout.get_num_vertex_components(); ++i) {
		const auto& uv = *layout.get_vertex_component(i);
		if (uv.format_type == V::TEX_COORD4 && !uv.buffer_number && !uv.divisor &&
			uv.offset <= uv.stride && uv.stride - uv.offset >= 4 * sizeof(float)) {
			return uv;
		}
	}
	throw std::invalid_argument("D3D12 distortion requires in-bounds TEX_COORD4 batch input");
}

void bindConstants(ID3D12Device* device, FrameUpload& upload, D3D12_CPU_DESCRIPTOR_HANDLE slot,
	const void* data, UINT bytes)
{
	const auto block = upload.uploadConstants(data, bytes);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{block.gpu, static_cast<UINT>(block.size)};
	device->CreateConstantBufferView(&cbv, slot);
}

} // namespace

EngineOrdinaryDistortion::EngineOrdinaryDistortion(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps)
	: _device(device), _buffers(buffers), _bitmaps(bitmaps), _layout(device, Layout, std::size(Layout)),
	  _shader(embeddedStockShader(StockShader::OrdinaryDistortion)),
	  _thrusterShader(embeddedStockShader(StockShader::ThrusterDistortion))
{
	if (!_shader) {
		throw std::runtime_error("D3D12 ordinary distortion requires its audited stock shader pair");
	}
	for (std::size_t i = 0; i < _noise.size(); i += 4) {
		_noise[i] = _noise[i + 1] = 128;
		_noise[i + 3] = 255;
	}
}

void EngineOrdinaryDistortion::advanceNoise(float frameTime)
{
	if (!std::isfinite(frameTime) || frameTime <= 0.0f) {
		return;
	}
	_noiseTimer += frameTime;
	if (_noiseTimer < 0.03f) {
		return;
	}
	_noiseTimer = 0.0f;
	for (std::size_t y = 0; y < NoiseSize; ++y) {
		auto* row = _noise.data() + y * NoiseSize * 4;
		// Stock ping-pong update scrolls columns 0..30 into 1..31.
		std::memmove(row + 4, row, (NoiseSize - 1) * 4);
		const auto nextChannel = [this]() {
			// Keep visual noise independent of the shared simulation RNG.
			_noiseState ^= _noiseState << 13;
			_noiseState ^= _noiseState >> 17;
			_noiseState ^= _noiseState << 5;
			return static_cast<std::uint8_t>(_noiseState);
		};
		row[0] = nextChannel();
		row[1] = nextChannel();
		row[2] = row[3] = 255;
	}
	_noiseImage.reset(); // Pending draws retain the older immutable revision.
}

void EngineOrdinaryDistortion::bindNoise(const SwapChain::Recording& recording, FrameUpload& upload,
	D3D12_CPU_DESCRIPTOR_HANDLE slot)
{
	constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
	if (!_noiseImage) {
		_noiseImage = std::make_unique<TextureUpload>(_device.Get(), NoiseSize, NoiseSize, 1, 1, format);
	}
	if (!_noiseImage->available(upload)) {
		const TextureUpload::Source source{_noise.data(), NoiseSize * 4, _noise.size()};
		_noiseImage->recordUpload(recording.commands, upload, &source, 1);
	}
	upload.retain(_noiseImage->resource());
	D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
	desc.Format = format;
	desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	desc.Texture2D.MipLevels = 1;
	_device->CreateShaderResourceView(_noiseImage->resource(), &desc, slot);
}

ID3D12PipelineState* EngineOrdinaryDistortion::pipeline(const InputAssembly& input, bool thruster)
{
	std::vector<UINT> offsets{thruster ? 1u : 0u};
	for (const auto& element : input.elements) {
		offsets.insert(offsets.end(), {element.SemanticIndex, element.Format, element.AlignedByteOffset});
	}
	if (const auto found = _pipelines.find(offsets); found != _pipelines.end()) {
		return found->second.Get();
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = _layout.signature();
	const auto& shaders = thruster ? _thrusterShader : _shader;
	if (!shaders) {
		throw std::logic_error("D3D12 thruster distortion requires its audited stock shader pair");
	}
	desc.VS = shaders.vertex;
	desc.PS = shaders.pixel;
	desc.InputLayout = {input.elements.data(), static_cast<UINT>(input.elements.size())};
	desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	desc.RasterizerState.DepthClipEnable = TRUE;
	desc.DepthStencilState.DepthEnable = TRUE;
	desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
	desc.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
	desc.DepthStencilState.BackFace = desc.DepthStencilState.FrontFace;
	auto& blend = desc.BlendState.RenderTarget[0];
	blend.BlendEnable = TRUE;
	blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_SRC_ALPHA;
	blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
	blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blend.LogicOp = D3D12_LOGIC_OP_NOOP;
	blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	desc.SampleMask = UINT_MAX;
	desc.SampleDesc.Count = 1;
	desc.NumRenderTargets = 1;
	desc.RTVFormats[0] = SceneTargets::colorFormat(SceneTargets::Color::Scene);
	desc.DSVFormat = SceneTargets::DepthFormat;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> result;
	check(_device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(result.GetAddressOf())),
		"Create D3D12 ordinary scene distortion pipeline");
	return _pipelines.emplace(offsets, std::move(result)).first->second.Get();
}

void EngineOrdinaryDistortion::draw(const SwapChain::Recording& recording, FrameUpload& upload,
	FrameDescriptors& descriptors, const SceneTargets::WritableViews& target, D3D12_RECT scissor,
	bool openGlClipDepth, const SceneTargets::SampledColor& source, distortion_material& material,
	primitive_type type, const vertex_layout& layout, int first, int count, gr_buffer_handle vertices)
{
	const auto mask = material.get_color_mask();
	if (material.get_warp_bubble() || material.get_lens_pass() != 0 ||
		material.get_cull_mode() || material.get_depth_mode() != ZBUFFER_TYPE_READ ||
		material.get_fill_mode() != GR_FILL_MODE_SOLID || material.get_depth_bias() ||
		material.is_stencil_enabled() || material.has_buffer_blend_modes() || material.get_layer_filter() ||
		material.get_clip_plane().enabled || material.get_blend_mode() != ALPHA_BLEND_ALPHA_BLEND_ALPHA ||
		!mask.x || !mask.y || !mask.z || !mask.w || !vertices.isValid() ||
		type != PRIM_TYPE_TRIS || first < 0 || count < 0 || count % 3) {
		throw std::invalid_argument("Unsupported material or geometry for D3D12 ordinary distortion");
	}
	if (!recording.commands || !target.color.ptr || !target.depth.ptr || !target.width || !target.height ||
		!source.image || source.view.Format != SceneTargets::colorFormat(SceneTargets::Color::Scene) ||
		source.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
		source.view.Texture2D.MostDetailedMip != 0 || source.view.Texture2D.MipLevels != 1 ||
		source.image->GetDesc().Width != target.width || source.image->GetDesc().Height != target.height ||
		scissor.left < 0 || scissor.top < 0 || scissor.right > static_cast<LONG>(target.width) ||
		scissor.bottom > static_cast<LONG>(target.height)) {
		throw std::invalid_argument("D3D12 distortion requires the current unfiltered HDR scene capture");
	}
	if (!count || scissor.left >= scissor.right || scissor.top >= scissor.bottom) {
		return;
	}

	using V = vertex_format_data;
	const bool thruster = material.get_thruster_rendering();
	const UINT attributes = (1u << VATTRIB_POSITION) | (1u << VATTRIB_COLOR) | (1u << VATTRIB_TEXCOORD) |
		(thruster ? (1u << VATTRIB_RADIUS) : 0u);
	const auto input = describeInput(layout, attributes);
	if (!layout.resident_vertex_format(V::POSITION3) || !layout.resident_vertex_format(V::COLOR4) ||
		(thruster && !layout.resident_vertex_format(V::RADIUS)) ||
		input.inputs != attributes || input.fallbackInputs || input.rgb3Offset || !input.sourceStride) {
		throw std::invalid_argument("D3D12 distortion requires stock POSITION3/COLOR4/TEX_COORD4");
	}
	const auto& uv = textureCoordinates(layout);
	const auto& data = _buffers.data(vertices.value());
	const auto vertexCount = data.size() / uv.stride;
	if (static_cast<std::size_t>(first) > vertexCount ||
		static_cast<std::size_t>(count) > vertexCount - static_cast<std::size_t>(first)) {
		throw std::out_of_range("D3D12 distortion vertices exceed the stock batch buffer");
	}
	const auto handle = material.get_texture_map(TM_BASE_TYPE);
	const auto layers = _bitmaps.arrayLayerCount(handle);
	float triangleLayer = 0.0f;
	for (int i = 0; i < count; ++i) {
		float layer = 0;
		const auto pos = (static_cast<std::size_t>(first) + i) * uv.stride + uv.offset + 2 * sizeof(float);
		std::memcpy(&layer, data.data() + pos, sizeof(layer));
		if (!std::isfinite(layer) || layer < 0 || layer >= static_cast<float>(layers) || std::floor(layer) != layer) {
			throw std::invalid_argument("D3D12 distortion batch references an invalid bitmap layer");
		}
		if (i % 3 == 0) {
			triangleLayer = layer;
		} else if (layer != triangleLayer) {
			throw std::invalid_argument("D3D12 distortion triangle interpolates between bitmap layers");
		}
	}
	auto* pso = pipeline(input, thruster);
	const auto& texture = _bitmaps.resolveArray(handle, recording, upload);
	if (!texture.available(upload) || texture.layerCount() != layers) {
		throw std::runtime_error("D3D12 distortion could not resolve its stock base texture");
	}
	upload.retain(texture.resource());
	upload.retain(source.image);

	const DistortionData dimensions{static_cast<float>(target.width), static_cast<float>(target.height), thruster ? 1.0f : 0.0f, 0};
	matrix_uniforms matrices{gr_model_view_matrix, gr_projection_matrix};
	if (openGlClipDepth) {
		for (size_t column = 0; column < 4; ++column) {
			auto* entry = matrices.projMatrix.a1d + column * 4;
			entry[2] = (entry[2] + entry[3]) * 0.5f;
		}
	}
	const auto tables = _layout.reserve(descriptors);
	const auto slot = [&](D3D12_DESCRIPTOR_RANGE_TYPE type, UINT space, UINT reg) {
		return _layout.cpuSlot(tables, type, space, reg);
	};
	bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0), &dimensions, sizeof(dimensions));
	bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 1), &matrices, sizeof(matrices));
	texture.createArrayView(slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32));
	_device->CreateShaderResourceView(source.image, &source.view, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 160));
	const auto noiseSlot = slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 192);
	if (thruster) {
		bindNoise(recording, upload, noiseSlot);
	} else {
		D3D12_SHADER_RESOURCE_VIEW_DESC unused{};
		unused.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		unused.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		unused.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		unused.Texture2D.MipLevels = 1;
		_device->CreateShaderResourceView(nullptr, &unused, noiseSlot);
	}

	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxAnisotropy = 1;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 160));
	switch (material.get_texture_addressing()) {
	case TMAP_ADDRESS_CLAMP: break;
	case TMAP_ADDRESS_WRAP: sampler.AddressU = sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP; break;
	case TMAP_ADDRESS_MIRROR: sampler.AddressU = sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_MIRROR; break;
	default: throw std::invalid_argument("Unsupported D3D12 distortion texture address mode");
	}
	_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32));
	sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	sampler.MaxLOD = 0.0f;
	_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 192));

	auto* list = recording.commands;
	_layout.apply(list, descriptors, tables);
	const D3D12_VIEWPORT viewport{0, 0, dimensions.window_width, dimensions.window_height, 0, 1};
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &scissor);
	list->OMSetRenderTargets(1, &target.color, FALSE, &target.depth);
	list->SetPipelineState(pso);
	recordPrimitives(list, _buffers, upload, input, type, vertices, 0, first, count);
}

} // namespace graphics::directx12
