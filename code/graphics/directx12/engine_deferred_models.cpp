#include "engine_deferred_models.h"
#include "engine_model_raster_state.h"
#include "engine_model_maps.h"

#include "bmpman/bmpman.h"
#include "graphics/2d.h"
#include "graphics/material.h"
#include "graphics/shader_types.h"
#include "graphics/util/uniform_structs.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace graphics::directx12 {
namespace {

#define MODEL_SDR_FLAG_MODE_CPP
#include "def_files/data/effects/model_shader_flags.h"
#undef MODEL_SDR_FLAG_MODE_CPP
#undef SDR_FLAG

using ModelData = graphics::model_uniform_data;
static_assert(offsetof(ModelData, projMatrix) == 192 && offsetof(ModelData, effect_num) == 952 &&
	offsetof(ModelData, sBasemapIndex) == 956 &&
	offsetof(ModelData, buffer_matrix_offset) == 860 &&
	offsetof(ModelData, prev_transform_stride) + sizeof(int) == ForwardModel::ModelDataBytes);
static_assert(SceneTargets::DeferredOutputCount == ForwardModel::ExtraGBufferTargets + 1);

D3D12_SAMPLER_DESC diffuseSampler(const model_material& material, D3D12_FILTER filter)
{
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = filter;
	switch (material.get_texture_addressing()) {
	case TMAP_ADDRESS_WRAP: sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP; break;
	case TMAP_ADDRESS_CLAMP: sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP; break;
	case TMAP_ADDRESS_MIRROR: sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_MIRROR; break;
	default: throw std::invalid_argument("Unsupported native G-buffer model sampler addressing");
	}
	sampler.AddressV = sampler.AddressW = sampler.AddressU;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxAnisotropy = 1;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	return sampler;
}

} // namespace

EngineDeferredModels::EngineDeferredModels(ID3D12Device* device, BufferStore& buffers, EngineUniforms& uniforms,
	EngineBitmaps& bitmaps, EngineModelTransforms& transforms)
	: _device(device), _buffers(buffers), _uniforms(uniforms), _bitmaps(bitmaps),
	  _textureFilter(gr_texture_filter_setting() ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT),
	  _transforms(transforms),
	  _shader(embeddedStockShader(StockShader::DeferredDiffuseHdr))
{
	if (!_shader) {
		throw std::runtime_error("D3D12 deferred model geometry requires an audited stock shader pair");
	}
}

const ForwardModel& EngineDeferredModels::pipeline(const InputAssembly& input, const model_material& material,
	BOOL frontCounterClockwise, bool batched, bool normalSpec, bool ambient, bool glow, bool unlit, bool dynamic)
{
	ForwardModel::Format format{SceneTargets::colorFormat(SceneTargets::Color::Scene), SceneTargets::DepthFormat};
	setModelRasterState(format, material, frontCounterClockwise);
	std::vector<UINT> key{static_cast<UINT>(format.cull), static_cast<UINT>(frontCounterClockwise),
		static_cast<UINT>(batched), static_cast<UINT>(normalSpec), static_cast<UINT>(format.fill),
		static_cast<UINT>(format.depthBias), static_cast<UINT>(format.slopeDepthBias),
		static_cast<UINT>(ambient), static_cast<UINT>(glow), static_cast<UINT>(unlit), static_cast<UINT>(dynamic)};
	for (const auto& element : input.elements) {
		key.insert(key.end(), {element.SemanticIndex, element.Format, element.AlignedByteOffset});
	}
	if (const auto found = _pipelines.find(key); found != _pipelines.end()) {
		return *found->second;
	}
	format.batchedTransforms = batched;
	format.normalSpec = normalSpec;
	format.ambient = ambient;
	format.glow = glow;
	format.dynamicMaterial = dynamic;
	for (UINT i = 0; i < format.gBufferFormats.size(); ++i) {
		format.gBufferFormats[i] = SceneTargets::colorFormat(static_cast<SceneTargets::Color>(i + 1));
	}
	const D3D12_INPUT_LAYOUT_DESC layout{input.elements.data(), static_cast<UINT>(input.elements.size())};
	const auto shader = dynamic ? embeddedStockShader(batched ? StockShader::DeferredDynamicBatched : StockShader::DeferredDynamic) :
		batched ? embeddedStockShader(StockShader::DeferredDiffuseHdrBatched) :
		unlit ? embeddedStockShader(StockShader::DeferredDiffuseHdrUnlit) :
		glow ? embeddedStockShader(StockShader::DeferredDiffuseHdrNormalSpecAmbientGlow) :
		ambient ? embeddedStockShader(StockShader::DeferredDiffuseHdrNormalSpecAmbient) :
		(normalSpec ? embeddedStockShader(StockShader::DeferredDiffuseHdrNormalSpec) : _shader);
	if (!shader) {
		throw std::runtime_error("D3D12 requested G-buffer shader is unavailable");
	}
	auto state = std::make_unique<ForwardModel>(_device.Get(), format, layout, shader.vertex, shader.pixel);
	return *_pipelines.emplace(std::move(key), std::move(state)).first->second;
}

void EngineDeferredModels::draw(const SwapChain::Recording& recording, FrameUpload& upload,
	FrameDescriptors& descriptors, const SceneTargets::DeferredGeometryViews& target,
	const D3D12_VIEWPORT& viewport, D3D12_RECT scissor, bool openGlClipDepth, BOOL frontCounterClockwise,
	const model_material& material, const indexed_vertex_source& source, const vertex_buffer& mesh, std::size_t group,
	bool deferredShadows)
{
	if (group >= mesh.tex_buf.size()) {
		throw std::out_of_range("Native G-buffer model material group does not exist");
	}
	if (!mesh.tex_buf[group].n_verts) {
		return;
	}
	constexpr auto unlitFlags = MODEL_SDR_FLAG_DEFERRED | MODEL_SDR_FLAG_DIFFUSE | MODEL_SDR_FLAG_HDR;
	constexpr auto supported = unlitFlags | MODEL_SDR_FLAG_LIGHT;
	// Stock raster shadows are resolved by the directional light pass, not G-buffer geometry.
	const auto packedFlags = material.get_shader_runtime_flags() | material.get_shader_runtime_early_flags();
	const auto flags = deferredShadows ? packedFlags & ~MODEL_SDR_FLAG_SHADOWS : packedFlags;
	const auto batched = material.is_batched();
	const auto colorMask = material.get_color_mask();
	const bool unlit = !batched && flags == unlitFlags;
	constexpr auto mappedFlags = MODEL_SDR_FLAG_NORMAL | MODEL_SDR_FLAG_SPEC;
	constexpr auto ambientFlags = supported | mappedFlags | MODEL_SDR_FLAG_AMBIENT;
	const bool glow = !batched && flags == (ambientFlags | MODEL_SDR_FLAG_GLOW);
	const bool ambient = glow || (!batched && flags == ambientFlags);
	const bool normalSpec = ambient || (!batched && flags == (supported | mappedFlags));
	constexpr auto required = MODEL_SDR_FLAG_DEFERRED | MODEL_SDR_FLAG_HDR;
	constexpr auto allowed = supported | mappedFlags | MODEL_SDR_FLAG_AMBIENT | MODEL_SDR_FLAG_GLOW |
		MODEL_SDR_FLAG_MISC | MODEL_SDR_FLAG_TEAMCOLOR | MODEL_SDR_FLAG_THRUSTER |
		MODEL_SDR_FLAG_ALPHA_MULT | MODEL_SDR_FLAG_TRANSFORM;
	const bool dynamic = !unlit && !normalSpec && flags != (supported | (batched ? MODEL_SDR_FLAG_TRANSFORM : 0));
	if ((flags & required) != required || (flags & ~allowed) ||
		material.get_shader_type() != SDR_TYPE_MODEL || material.get_hull_optics() ||
		material.get_layer_filter() ||
		material.is_shadow_casting() || material.get_animated_effect() > 1 || material.has_buffer_blend_modes() ||
		material.is_stencil_enabled() ||
		material.get_depth_mode() != ZBUFFER_TYPE_FULL || material.get_blend_mode() != ALPHA_BLEND_NONE ||
		!colorMask.x || !colorMask.y || !colorMask.z || !colorMask.w) {
		throw std::invalid_argument("Material needs unsupported D3D12 G-buffer model features");
	}
	if (!recording.commands || !target.depth.ptr || !target.width || !target.height ||
		std::any_of(target.colors.begin(), target.colors.end(), [](auto h) { return !h.ptr; }) ||
		!std::isfinite(viewport.Width) || !std::isfinite(viewport.Height) || viewport.Width <= 0 || viewport.Height <= 0 ||
		scissor.left < 0 || scissor.top < 0 || scissor.right > static_cast<LONG>(target.width) ||
		scissor.bottom > static_cast<LONG>(target.height)) {
		throw std::invalid_argument("Invalid native D3D12 G-buffer targets");
	}
	if (scissor.left >= scissor.right || scissor.top >= scissor.bottom) {
		return;
	}
	const UINT attribs = (1u << VATTRIB_POSITION) | (1u << VATTRIB_TEXCOORD) |
		(batched ? (1u << VATTRIB_MODELID) : 0) |
		(1u << VATTRIB_NORMAL) | (1u << VATTRIB_TANGENT);
	const auto input = describeInput(mesh.layout, attribs);
	if (input.fallbackInputs || input.rgb3Offset || input.stride != mesh.stride || input.inputs != attribs) {
		throw std::invalid_argument("Invalid indexed layout for native diffuse G-buffer models");
	}
	const auto constants = _uniforms.constants(uniform_block_type::ModelData, upload, ForwardModel::ModelDataBytes);
	int effect;
	std::memcpy(&effect, constants.cpu + offsetof(ModelData, effect_num), sizeof(effect));
	if (effect != std::max(-1, material.get_animated_effect())) {
		throw std::logic_error("D3D12 G-buffer ModelData effect disagrees with material");
	}
	// Arrival/departure and destroyed ship models can be clipped even when
	// opaque and deferred. The stock VS clips from this draw's ModelData.
	int useClipPlane;
	std::memcpy(&useClipPlane, constants.cpu + offsetof(ModelData, use_clip_plane), sizeof(useClipPlane));
	if (useClipPlane != (material.is_clipped() ? 1 : 0)) {
		throw std::logic_error("D3D12 G-buffer ModelData clip plane disagrees with material");
	}
	const auto maps = resolveStockModelMaps(_bitmaps, material, recording, upload, constants);
	if (dynamic) {
		std::memcpy(constants.cpu + offsetof(ModelData, flags), &flags, sizeof(flags));
	}
	if (openGlClipDepth) {
		matrix4 projection;
		std::memcpy(&projection, constants.cpu + offsetof(ModelData, projMatrix), sizeof(projection));
		for (std::size_t column = 0; column < 4; ++column) {
			auto* row = projection.a1d + column * 4;
			row[2] = (row[2] + row[3]) * 0.5f;
		}
		std::memcpy(constants.cpu + offsetof(ModelData, projMatrix), &projection, sizeof(projection));
	}
	ForwardModel::Target output{target.colors.front(), target.depth, viewport, scissor};
	std::copy(target.colors.begin() + 1, target.colors.end(), output.gBuffer.begin());
	FrameUpload::Slice transforms{};
	if (batched) {
		int matrixOffset, previousStride;
		std::memcpy(&matrixOffset, constants.cpu + offsetof(ModelData, buffer_matrix_offset), sizeof(matrixOffset));
		std::memcpy(&previousStride, constants.cpu + offsetof(ModelData, prev_transform_stride), sizeof(previousStride));
		transforms = _transforms.bind(upload, _buffers, source, mesh, group, matrixOffset, previousStride);
	}
	pipeline(input, material, frontCounterClockwise, batched, normalSpec, ambient, glow, unlit, dynamic)
		.bindMaps(recording.commands, descriptors, upload, output, constants, maps,
			diffuseSampler(material, _textureFilter), 0, nullptr, batched ? &transforms : nullptr);
	recordModelPart(recording.commands, _buffers, upload, source, mesh, group);
}

} // namespace graphics::directx12
