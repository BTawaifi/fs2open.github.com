#include "engine_deferred_models.h"
#include "engine_model_raster_state.h"

#include "bmpman/bmpman.h"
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

D3D12_SAMPLER_DESC diffuseSampler(const model_material& material)
{
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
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
	: _device(device), _buffers(buffers), _uniforms(uniforms), _bitmaps(bitmaps), _transforms(transforms),
	  _shader(embeddedStockShader(StockShader::DeferredDiffuseHdr))
{
	if (!_shader) {
		throw std::runtime_error("D3D12 deferred model geometry requires an audited stock shader pair");
	}
}

const ForwardModel& EngineDeferredModels::pipeline(const InputAssembly& input, const model_material& material,
	BOOL frontCounterClockwise, bool batched, bool normalSpec, bool ambient, bool glow, bool unlit)
{
	ForwardModel::Format format{SceneTargets::colorFormat(SceneTargets::Color::Scene), SceneTargets::DepthFormat};
	setModelRasterState(format, material, frontCounterClockwise);
	std::vector<UINT> key{static_cast<UINT>(format.cull), static_cast<UINT>(frontCounterClockwise),
		static_cast<UINT>(batched), static_cast<UINT>(normalSpec), static_cast<UINT>(format.fill),
		static_cast<UINT>(format.depthBias), static_cast<UINT>(format.slopeDepthBias),
		static_cast<UINT>(ambient), static_cast<UINT>(glow), static_cast<UINT>(unlit)};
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
	for (UINT i = 0; i < format.gBufferFormats.size(); ++i) {
		format.gBufferFormats[i] = SceneTargets::colorFormat(static_cast<SceneTargets::Color>(i + 1));
	}
	const D3D12_INPUT_LAYOUT_DESC layout{input.elements.data(), static_cast<UINT>(input.elements.size())};
	const auto shader = batched ? embeddedStockShader(StockShader::DeferredDiffuseHdrBatched) :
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
	const model_material& material, const indexed_vertex_source& source, const vertex_buffer& mesh, std::size_t group)
{
	if (group >= mesh.tex_buf.size()) {
		throw std::out_of_range("Native G-buffer model material group does not exist");
	}
	if (!mesh.tex_buf[group].n_verts) {
		return;
	}
	constexpr auto unlitFlags = MODEL_SDR_FLAG_DEFERRED | MODEL_SDR_FLAG_DIFFUSE | MODEL_SDR_FLAG_HDR;
	constexpr auto supported = unlitFlags | MODEL_SDR_FLAG_LIGHT;
	const auto flags = material.get_shader_runtime_flags() | material.get_shader_runtime_early_flags();
	const auto batched = material.is_batched();
	const auto colorMask = material.get_color_mask();
	const bool unlit = !batched && flags == unlitFlags;
	constexpr auto mappedFlags = MODEL_SDR_FLAG_NORMAL | MODEL_SDR_FLAG_SPEC;
	constexpr auto ambientFlags = supported | mappedFlags | MODEL_SDR_FLAG_AMBIENT;
	const bool glow = !batched && flags == (ambientFlags | MODEL_SDR_FLAG_GLOW);
	const bool ambient = glow || (!batched && flags == ambientFlags);
	const bool normalSpec = ambient || (!batched && flags == (supported | mappedFlags));
	if ((!unlit && !normalSpec && flags != (supported | (batched ? MODEL_SDR_FLAG_TRANSFORM : 0))) ||
		material.get_shader_type() != SDR_TYPE_MODEL || material.get_hull_optics() ||
		material.get_layer_filter() || material.get_clip_plane().enabled || material.uses_thick_outlines() ||
		material.is_shadow_casting() || material.get_animated_effect() >= 0 || material.has_buffer_blend_modes() ||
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
	const auto bitmap = material.get_texture_map(TM_BASE_TYPE);
	if (!bm_is_valid(bitmap)) {
		throw std::invalid_argument("Native G-buffer model requires a stock diffuse bitmap");
	}
	const auto constants = _uniforms.constants(uniform_block_type::ModelData, upload, ForwardModel::ModelDataBytes);
	std::int32_t layer, effect;
	std::memcpy(&layer, constants.cpu + offsetof(ModelData, sBasemapIndex), sizeof(layer));
	std::memcpy(&effect, constants.cpu + offsetof(ModelData, effect_num), sizeof(effect));
	if (layer != bm_get_array_index(bitmap) || effect >= 0) {
		throw std::invalid_argument("Native G-buffer model uniform disagrees with the diffuse material or uses a ship effect");
	}
	// ModelData is populated by stock uniforms, and may refer to a specific
	// animated frame. The native bitmap cache gives each selected image its
	// own single-layer SRV, so only rewrite the indices after checking them.
	const TextureUpload* specular = nullptr;
	const TextureUpload* normal = nullptr;
	const TextureUpload* ambientMap = nullptr;
	const TextureUpload* glowMap = nullptr;
	constexpr std::int32_t NativeLayer = 0;
	if (normalSpec) {
		const auto resolveMap = [&](int handle, std::size_t offset) -> const TextureUpload* {
			std::int32_t recordedLayer;
			std::memcpy(&recordedLayer, constants.cpu + offset, sizeof(recordedLayer));
			if (!bm_is_valid(handle) || recordedLayer != bm_get_array_index(handle)) {
				throw std::invalid_argument("Native G-buffer material map disagrees with ModelData");
			}
			const auto& image = _bitmaps.resolve(handle, false, recording, upload);
			if (image.layerCount() != 1) {
				throw std::invalid_argument("Native G-buffer material requires one selected layer per map");
			}
			std::memcpy(constants.cpu + offset, &NativeLayer, sizeof(NativeLayer));
			return &image;
		};
		specular = resolveMap(material.get_specular_map(), offsetof(ModelData, sSpecmapIndex));
		normal = resolveMap(material.get_texture_map(TM_NORMAL_TYPE), offsetof(ModelData, sNormalmapIndex));
		if (ambient) {
			ambientMap = resolveMap(material.get_texture_map(TM_AMBIENT_TYPE), offsetof(ModelData, sAmbientmapIndex));
		}
		if (glow) {
			glowMap = resolveMap(material.get_texture_map(TM_GLOW_TYPE), offsetof(ModelData, sGlowmapIndex));
		}
	}
	const auto& diffuse = _bitmaps.resolve(bitmap, false, recording, upload);
	if (diffuse.layerCount() != 1) {
		throw std::invalid_argument("Native G-buffer model expected a single selected diffuse slice");
	}
	std::memcpy(constants.cpu + offsetof(ModelData, sBasemapIndex), &NativeLayer, sizeof(NativeLayer));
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
	pipeline(input, material, frontCounterClockwise, batched, normalSpec, ambient, glow, unlit).bind(recording.commands, descriptors, upload,
		output, constants, diffuse, diffuseSampler(material), glowMap, 0, nullptr,
		batched ? &transforms : nullptr, specular, normal, ambientMap);
	recordModelPart(recording.commands, _buffers, upload, source, mesh, group);
}

} // namespace graphics::directx12
