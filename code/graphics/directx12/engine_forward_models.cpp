#include "engine_forward_models.h"

#include "bmpman/bmpman.h"
#include "geometry.h"
#include "shader_pack.h"
#include "graphics/material.h"
#include "graphics/shader_types.h"
#include "graphics/tmapper.h"
#include "graphics/util/uniform_structs.h"
#include "graphics/uniforms.h"

namespace graphics::directx12 {
namespace {

#define MODEL_SDR_FLAG_MODE_CPP
#include "def_files/data/effects/model_shader_flags.h"
#undef MODEL_SDR_FLAG_MODE_CPP
#undef SDR_FLAG

using ModelData = graphics::model_uniform_data;
constexpr std::uint32_t NativeFogOpenGLDepth = 0x40000000u; // Must match main-v.sdr.
static_assert(offsetof(ModelData, modelViewMatrix) == 0);
static_assert(offsetof(ModelData, projMatrix) == 192);
static_assert(offsetof(ModelData, textureMatrix) == 256);
static_assert(offsetof(ModelData, color) == 320);
static_assert(offsetof(ModelData, lights) == 336);
static_assert(graphics::MAX_UNIFORM_LIGHTS == 8 && sizeof(graphics::model_light) == 64);
static_assert(offsetof(graphics::model_light, position) == 0 &&
	offsetof(graphics::model_light, diffuse_color) == 16 &&
	offsetof(graphics::model_light, light_type) == 28 &&
	offsetof(graphics::model_light, direction) == 32 &&
	offsetof(graphics::model_light, attenuation) == 44 &&
	offsetof(graphics::model_light, ml_sourceRadius) == 48);
static_assert(offsetof(ModelData, fogNear) == 852 && offsetof(ModelData, fogDensity) == 856);
static_assert(offsetof(ModelData, clip_equation) == 864);
static_assert(offsetof(ModelData, effect_num) == 952);
static_assert(offsetof(ModelData, sBasemapIndex) == 956);
static_assert(offsetof(ModelData, fogColor) == 960);
static_assert(offsetof(ModelData, sGlowmapIndex) == 1024);
static_assert(offsetof(ModelData, flags) == 1048);
static_assert(offsetof(ModelData, warp_active) == 1052);
static_assert(offsetof(ModelData, prevModelMatrix) == 1056);
static_assert(offsetof(ModelData, velocity) == 1120);
static_assert(offsetof(ModelData, prev_transform_stride) + sizeof(int) == ForwardModel::ModelDataBytes);
static_assert(sizeof(model_warp_data) == ForwardModel::ModelWarpBytes &&
	offsetof(model_warp_data, warp_lattice) == 96 && ALCUBIERRE_LATTICE_MAX == 441);

std::vector<std::uint8_t> shaderBytes(D3D12_SHADER_BYTECODE code)
{
	if (!code.pShaderBytecode || code.BytecodeLength < 4 ||
		std::memcmp(code.pShaderBytecode, "DXBC", 4) != 0) {
		throw std::invalid_argument("Missing translated D3D12 forward model shader");
	}
	const auto* bytes = static_cast<const std::uint8_t*>(code.pShaderBytecode);
	return {bytes, bytes + code.BytecodeLength};
}

void validateMaterial(const model_material& material)
{
	constexpr auto supported = MODEL_SDR_FLAG_DIFFUSE | MODEL_SDR_FLAG_HDR | MODEL_SDR_FLAG_LIGHT |
		MODEL_SDR_FLAG_GLOW | MODEL_SDR_FLAG_FOG;
	const auto flags = material.get_shader_runtime_flags() | material.get_shader_runtime_early_flags();
	if (!(flags & MODEL_SDR_FLAG_DIFFUSE) || (flags & ~supported) ||
		material.uses_thick_outlines() || material.is_shadow_casting() || material.get_animated_effect() >= 0 ||
		material.has_buffer_blend_modes() || material.get_fill_mode() != GR_FILL_MODE_SOLID ||
		material.get_depth_bias()) {
		throw std::invalid_argument("Material requires a D3D12 model pipeline outside the diffuse forward subset");
	}
}

ForwardModel::Blend blendFor(gr_alpha_blend blend)
{
	using Blend = ForwardModel::Blend;
	switch (blend) {
	case ALPHA_BLEND_NONE: return Blend::Opaque;
	case ALPHA_BLEND_ADDITIVE: return Blend::Additive;
	case ALPHA_BLEND_ALPHA_ADDITIVE: return Blend::AlphaAdditive;
	case ALPHA_BLEND_ALPHA_BLEND_ALPHA: return Blend::StraightAlpha;
	case ALPHA_BLEND_ALPHA_BLEND_SRC_COLOR: return Blend::SourceColor;
	case ALPHA_BLEND_PREMULTIPLIED: return Blend::PremultipliedAlpha;
	default: throw std::invalid_argument("Unknown engine model blend mode");
	}
}

// Keep comparison and operation mapping in step with the primitive D3D12 PSO.
D3D12_COMPARISON_FUNC stencilComparison(ComparisionFunction f)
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
	throw std::invalid_argument("Unknown stock model stencil comparison");
}

D3D12_STENCIL_OP stencilOperation(StencilOperation op)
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
	throw std::invalid_argument("Unknown stock model stencil operation");
}

struct ModelStencil {
	ForwardModel::Stencil state;
	UINT8 reference = 0;
};

ModelStencil stencilFor(const model_material& material, int globalMode)
{
	ModelStencil result{};
	auto& stencil = result.state;
	if (material.is_stencil_enabled()) {
		const auto& func = material.get_stencil_func();
		const auto compare = stencilComparison(func.compare);
		const auto face = [compare](const material::StencilOp& op) {
			return D3D12_DEPTH_STENCILOP_DESC{stencilOperation(op.stencilFailOperation),
				stencilOperation(op.depthFailOperation), stencilOperation(op.successOperation), compare};
		};
		stencil.enabled = TRUE;
		stencil.readMask = static_cast<UINT8>(func.mask & 0xff);
		stencil.writeMask = static_cast<UINT8>(material.get_stencil_mask() & 0xff);
		stencil.front = face(material.get_front_stencil_op());
		stencil.back = face(material.get_back_stencil_op());
		result.reference = static_cast<UINT8>(func.ref & 0xff);
		return result;
	}
	switch (globalMode) {
	case GR_STENCIL_NONE:
		return result;
	case GR_STENCIL_READ:
		stencil.enabled = TRUE;
		stencil.front.StencilFunc = stencil.back.StencilFunc = D3D12_COMPARISON_FUNC_NOT_EQUAL;
		break;
	case GR_STENCIL_WRITE:
		stencil.enabled = TRUE;
		stencil.writeMask = 0xff;
		stencil.front.StencilPassOp = stencil.back.StencilPassOp = D3D12_STENCIL_OP_REPLACE;
		break;
	default:
		throw std::invalid_argument("Unknown stock model global stencil mode");
	}
	result.reference = 1;
	return result;
}

ForwardModel::Format formatFor(const model_material& material, const EngineForwardModels::Frame& frame, bool glow)
{
	ForwardModel::Format format{frame.colorFormat, frame.depthFormat};
	format.cull = material.get_cull_mode() ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
	// Reflecting the RTT projection matches Vulkan's viewport parity. Face
	// winding remains a framebuffer-space choice and should not flip again.
	format.frontCounterClockwise = frame.frontCounterClockwise;
	format.glow = glow;
	switch (material.get_depth_mode()) {
	case ZBUFFER_TYPE_NONE: format.depthCompare = format.depthWrite = FALSE; break;
	case ZBUFFER_TYPE_READ: format.depthCompare = TRUE; format.depthWrite = FALSE; break;
	case ZBUFFER_TYPE_WRITE: format.depthCompare = FALSE; format.depthWrite = TRUE; break;
	case ZBUFFER_TYPE_FULL: format.depthCompare = format.depthWrite = TRUE; break;
	default: throw std::invalid_argument("Unknown engine model depth mode");
	}
	format.blend = blendFor(material.get_blend_mode());
	const auto mask = material.get_color_mask();
	format.colorWriteMask = frame.colorWritesEnabled
		? (mask.x ? D3D12_COLOR_WRITE_ENABLE_RED : 0) | (mask.y ? D3D12_COLOR_WRITE_ENABLE_GREEN : 0) |
			(mask.z ? D3D12_COLOR_WRITE_ENABLE_BLUE : 0) | (mask.w ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0)
		: 0;
	format.coverageAlpha = frame.coverageAlpha;
	return format;
}

bool sameNativeLayout(const vertex_layout& left, const vertex_layout& right)
{
	if (left.get_num_vertex_components() != right.get_num_vertex_components()) {
		return false;
	}
	for (std::size_t i = 0; i != left.get_num_vertex_components(); ++i) {
		const auto& a = *left.get_vertex_component(i);
		const auto& b = *right.get_vertex_component(i);
		// The shared equality deliberately omits stream and instance divisor.
		// They matter here: an unsupported layout must not hit a valid PSO.
		if (!(a == b) || a.buffer_number != b.buffer_number || a.divisor != b.divisor) {
			return false;
		}
	}
	return true;
}

void rebaseModelLayer(const FrameUpload::Slice& constants, const TextureUpload& texture, int bitmap, std::size_t offset)
{
	std::int32_t packedLayer = -1;
	std::memcpy(&packedLayer, constants.cpu + offset, sizeof(packedLayer));
	if (texture.layerCount() != 1 || packedLayer != bm_get_array_index(bitmap)) {
		throw std::logic_error("Native model bitmap handle disagrees with its packed layer");
	}
	constexpr std::int32_t NativeLayer = 0;
	std::memcpy(constants.cpu + offset, &NativeLayer, sizeof(NativeLayer));
}

D3D12_SAMPLER_DESC samplerFor(const model_material& material)
{
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	const auto addressing = material.get_texture_addressing();
	switch (addressing) {
	case TMAP_ADDRESS_WRAP: sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP; break;
	case TMAP_ADDRESS_CLAMP: sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP; break;
	case TMAP_ADDRESS_MIRROR: sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_MIRROR; break;
	default: throw std::invalid_argument("Unsupported native model sampler addressing");
	}
	sampler.AddressV = sampler.AddressW = sampler.AddressU;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxAnisotropy = 1;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	return sampler;
}

} // namespace

EngineForwardModels::EngineForwardModels(ID3D12Device* device, BufferStore& buffers, EngineUniforms& uniforms,
	EngineBitmaps& bitmaps, ShaderPair diffuse, ShaderPair diffuseHdr, ShaderPair lit, ShaderPair litHdr, ActiveFrame activeFrame)
	: _device(device), _buffers(buffers), _uniforms(uniforms), _bitmaps(bitmaps),
	  _diffuse{shaderBytes(diffuse.vertex), shaderBytes(diffuse.pixel)},
	  _diffuseHdr{shaderBytes(diffuseHdr.vertex), shaderBytes(diffuseHdr.pixel)},
	  _lit{shaderBytes(lit.vertex), shaderBytes(lit.pixel)},
	  _litHdr{shaderBytes(litHdr.vertex), shaderBytes(litHdr.pixel)},
	  _activeFrame(std::move(activeFrame))
{
	if (!_device || !_activeFrame) {
		throw std::invalid_argument("Native model draws require a device and scene target provider");
	}
}

const ForwardModel& EngineForwardModels::pipeline(const vertex_buffer& mesh, const ForwardModel::Format& format,
	bool hdr, bool lit, bool fog)
{
	for (const auto& entry : _pipelines) {
		const auto& f = entry.format;
		if (entry.hdr == hdr && entry.lit == lit && entry.fog == fog && f.color == format.color && f.depth == format.depth &&
			f.depthWrite == format.depthWrite && f.cull == format.cull && f.glow == format.glow &&
			f.depthCompare == format.depthCompare && f.blend == format.blend &&
			f.colorWriteMask == format.colorWriteMask && f.coverageAlpha == format.coverageAlpha &&
			f.stencil == format.stencil && f.hullOptics == format.hullOptics &&
			f.frontCounterClockwise == format.frontCounterClockwise && entry.stride == mesh.stride &&
			sameNativeLayout(entry.layout, mesh.layout)) {
			return *entry.pipeline;
		}
	}
	constexpr UINT Attributes = (1u << VATTRIB_POSITION) | (1u << VATTRIB_TEXCOORD) |
		(1u << VATTRIB_NORMAL) | (1u << VATTRIB_TANGENT);
	const auto layout = describeInput(mesh.layout, Attributes);
	if (layout.fallbackInputs || layout.rgb3Offset || layout.stride != mesh.stride || layout.inputs != Attributes) {
		throw std::invalid_argument("Invalid indexed vertex layout for native stock forward models");
	}
	const auto& shaders = lit ? (hdr ? _litHdr : _lit) : (hdr ? _diffuseHdr : _diffuse);
	StockShaderPair selected{{shaders.vertex.data(), shaders.vertex.size()}, {shaders.pixel.data(), shaders.pixel.size()}};
	if (format.hullOptics) {
		const auto shader = format.glow
			? (lit ? StockShader::ForwardLitGlowHdrHull : StockShader::ForwardGlowHdrHull)
			: (lit ? StockShader::ForwardLitHdrHull : StockShader::ForwardDiffuseHdrHull);
		selected = embeddedStockShader(shader);
		if (!selected) {
			throw std::runtime_error("Stock native D3D12 hull-optics shader pack is unavailable");
		}
	} else if (fog) {
		const auto kind = format.glow
			? (lit ? (hdr ? StockShader::ForwardLitGlowHdrFog : StockShader::ForwardLitGlowFog)
				   : (hdr ? StockShader::ForwardGlowHdrFog : StockShader::ForwardGlowFog))
			: (lit ? (hdr ? StockShader::ForwardLitHdrFog : StockShader::ForwardLitFog)
				   : (hdr ? StockShader::ForwardDiffuseHdrFog : StockShader::ForwardDiffuseFog));
		selected = embeddedStockShader(kind);
		if (!selected) {
			throw std::runtime_error("Stock native D3D12 fog shader pack is unavailable");
		}
	} else if (format.glow) {
		const auto kind = lit ? (hdr ? StockShader::ForwardLitGlowHdr : StockShader::ForwardLitGlow)
			: (hdr ? StockShader::ForwardGlowHdr : StockShader::ForwardGlow);
		selected = embeddedStockShader(kind);
		if (!selected) {
			throw std::runtime_error("Stock native D3D12 glow shader pack is unavailable");
		}
	}
	auto native = std::make_unique<ForwardModel>(_device.Get(), format,
		D3D12_INPUT_LAYOUT_DESC{layout.elements.data(), static_cast<UINT>(layout.elements.size())},
		selected.vertex, selected.pixel);
	_pipelines.push_back({mesh.layout, mesh.stride, format, hdr, lit, fog, std::move(native)});
	return *_pipelines.back().pipeline;
}

void EngineForwardModels::install(screen& dispatch)
{
	dispatch.gf_render_model = [this](model_material* material, indexed_vertex_source* source,
		vertex_buffer* mesh, std::size_t group) {
		if (!material || !source || !mesh || group >= mesh->tex_buf.size()) {
			throw std::invalid_argument("Missing native indexed model data");
		}
		if (!mesh->tex_buf[group].n_verts) {
			return;
		}
		const auto frame = _activeFrame();
		if (!frame) {
			return; // No drawable, e.g. minimized.
		}
		validateMaterial(*material);
		const auto map = material->get_texture_map(TM_BASE_TYPE);
		const auto glowMap = material->get_texture_map(TM_GLOW_TYPE);
		const auto sampler = samplerFor(*material);
		const auto stencil = stencilFor(*material, frame->globalStencilMode);
		auto format = formatFor(*material, *frame, glowMap >= 0);
		format.stencil = stencil.state;
		const bool fog = material->is_fogged();
		format.hullOptics = material->get_hull_optics() != nullptr;
		if (format.hullOptics && (!frame->hullOptics || !material->is_hdr() || fog)) {
			throw std::invalid_argument("D3D12 hull optics currently requires an opt-in HDR forward draw without fog");
		}
		const auto& selectedPipeline = pipeline(*mesh, format, material->is_hdr(), material->is_lit(), fog);
		auto constants = _uniforms.constants(uniform_block_type::ModelData, frame->upload, ForwardModel::ModelDataBytes);
		std::optional<FrameUpload::Slice> warp;
		int packedWarp = 0;
		std::memcpy(&packedWarp, constants.cpu + offsetof(ModelData, warp_active), sizeof(packedWarp));
		if (format.hullOptics) {
			if (packedWarp != 1) {
				throw std::logic_error("D3D12 transiting hull is missing its shared ModelData flag");
			}
			warp = _uniforms.constants(uniform_block_type::ModelWarp, frame->upload, ForwardModel::ModelWarpBytes);
			// The stock shader uses these dimensions as indices into exactly
			// 441 samples. Do not let malformed bound data index outside it.
			const auto dim = [&warp](std::size_t offset) {
				float count;
				std::memcpy(&count, warp->cpu + offset + 3 * sizeof(float), sizeof(count));
				return count;
			};
			if (dim(offsetof(model_warp_data, warp_right)) != ALCUBIERRE_LATTICE_X ||
				dim(offsetof(model_warp_data, warp_up)) != ALCUBIERRE_LATTICE_Y ||
				dim(offsetof(model_warp_data, warp_forward)) != ALCUBIERRE_LATTICE_Z) {
				throw std::invalid_argument("D3D12 ModelWarp dimensions do not match the stock shader lattice");
			}
		} else if (packedWarp) {
			throw std::logic_error("D3D12 non-hull draw cannot carry active hull optics data");
		}
		// The shared model packer addresses animated frames in a logical bitmap
		// array. Our texture table binds the selected frame as its own 1-layer
		// native array, so rebase ONLY this draw-private snapshot.
		const auto& texture = _bitmaps.resolve(map, false, frame->recording, frame->upload);
		rebaseModelLayer(constants, texture, map, offsetof(ModelData, sBasemapIndex));
		const auto* glow = glowMap >= 0 ? &_bitmaps.resolve(glowMap, false, frame->recording, frame->upload) : nullptr;
		if (glow) {
			rebaseModelLayer(constants, *glow, glowMap, offsetof(ModelData, sGlowmapIndex));
		}
		const bool glDepth = frame->sourceClipDepth == ClipDepth::OpenGL;
		if (fog) {
			// Fog distance must use the original clip Z. The fog vertex
			// shader remaps to [0,W] only after computing that distance.
			std::uint32_t flags;
			std::memcpy(&flags, constants.cpu + offsetof(ModelData, flags), sizeof(flags));
			flags = (flags & ~NativeFogOpenGLDepth) | (glDepth ? NativeFogOpenGLDepth : 0);
			std::memcpy(constants.cpu + offsetof(ModelData, flags), &flags, sizeof(flags));
		}
		if ((glDepth && !fog) || frame->flipClipY) {
			// Stage only this draw's projection. Other backends' camera
			// matrices and the shared uniform buffer remain unchanged.
			matrix4 projection;
			std::memcpy(&projection, constants.cpu + offsetof(ModelData, projMatrix), sizeof(projection));
			for (std::size_t column = 0; column != 4; ++column) {
				auto* values = projection.a1d + column * 4;
				if (glDepth && !fog) {
					values[2] = 0.5f * (values[2] + values[3]);
				}
				if (frame->flipClipY) {
					values[1] = -values[1];
				}
			}
			std::memcpy(constants.cpu + offsetof(ModelData, projMatrix), &projection, sizeof(projection));
		}
		selectedPipeline.bind(frame->recording.commands, frame->descriptors, frame->upload, frame->target,
			constants, texture, sampler, glow, stencil.reference, warp ? &*warp : nullptr);
		recordModelPart(frame->recording.commands, _buffers, frame->upload, *source, *mesh, group);
	};
}

} // namespace graphics::directx12
