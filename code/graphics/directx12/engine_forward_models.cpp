#include "engine_forward_models.h"
#include "deferred_directional_pass.h"
#include "engine_model_raster_state.h"
#include "engine_model_maps.h"
#include "engine_model_motion.h"
#include "engine_model_transforms.h"
#include <algorithm>

#include "bmpman/bmpman.h"
#include "geometry.h"
#include "shader_pack.h"
#include "graphics/2d.h"
#include "graphics/material.h"
#include "graphics/shader_types.h"
#include "graphics/shadows.h"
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

bool requiresDynamicModel(const model_material& material)
{
	constexpr auto simple = MODEL_SDR_FLAG_DIFFUSE | MODEL_SDR_FLAG_HDR | MODEL_SDR_FLAG_LIGHT |
		MODEL_SDR_FLAG_GLOW | MODEL_SDR_FLAG_FOG;
	constexpr auto supported = simple | MODEL_SDR_FLAG_SPEC | MODEL_SDR_FLAG_NORMAL | MODEL_SDR_FLAG_AMBIENT |
		MODEL_SDR_FLAG_MISC | MODEL_SDR_FLAG_TEAMCOLOR | MODEL_SDR_FLAG_THRUSTER | MODEL_SDR_FLAG_ALPHA_MULT |
		MODEL_SDR_FLAG_TRANSFORM | MODEL_SDR_FLAG_SHADOWS;
	const auto flags = material.get_shader_runtime_flags() | material.get_shader_runtime_early_flags();
	// Thickness is requested unconditionally by the stock HUD wireframe gauge.
	// Like other backends without CAPABILITY_THICK_OUTLINE, keep ordinary
	// geometry/stencil rendering rather than treating that request as fatal.
	if ((flags & ~supported) || material.get_layer_filter() ||
		material.is_shadow_casting() || material.get_animated_effect() > 2 || material.has_buffer_blend_modes()) {
		throw std::invalid_argument("Material requires an unsupported D3D12 forward model feature");
	}
	// The narrow hull permutations bake in HDR sampling. The audited
	// dynamic hull pairs use the stock runtime HDR flag instead, preserving
	// SDR color encoding while still writing the signed hull marker.
	return !(flags & MODEL_SDR_FLAG_DIFFUSE) || (flags & ~simple) ||
		(material.get_hull_optics() && (!material.is_hdr() || material.is_fogged()));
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
	// Face winding is a framebuffer-space choice; RTT projection parity is
	// already handled independently from the rasterizer.
	setModelRasterState(format, material, frame.frontCounterClockwise);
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

D3D12_SAMPLER_DESC samplerFor(const model_material& material, D3D12_FILTER filter)
{
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = filter;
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
	EngineBitmaps& bitmaps, ShaderPair diffuse, ShaderPair diffuseHdr, ShaderPair lit, ShaderPair litHdr, ActiveFrame activeFrame,
	EngineModelTransforms* transforms, SceneSource sceneSource, const MotionShaders* motionShaders)
	: _device(device), _buffers(buffers), _uniforms(uniforms), _bitmaps(bitmaps),
	  _textureFilter(gr_texture_filter_setting() ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT),
	  _diffuse{shaderBytes(diffuse.vertex), shaderBytes(diffuse.pixel)},
	  _diffuseHdr{shaderBytes(diffuseHdr.vertex), shaderBytes(diffuseHdr.pixel)},
	  _lit{shaderBytes(lit.vertex), shaderBytes(lit.pixel)},
	  _litHdr{shaderBytes(litHdr.vertex), shaderBytes(litHdr.pixel)},
	  _activeFrame(std::move(activeFrame)), _transforms(transforms), _sceneSource(std::move(sceneSource)),
	  _motionShaders(motionShaders ? *motionShaders : MotionShaders{})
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
			f.dynamicMaterial == format.dynamicMaterial && f.batchedTransforms == format.batchedTransforms &&
			f.rasterShadows == format.rasterShadows && f.rayShadows == format.rayShadows &&
			f.geometryMotion == format.geometryMotion &&
			f.frontCounterClockwise == format.frontCounterClockwise && f.fill == format.fill &&
			f.depthBias == format.depthBias && f.slopeDepthBias == format.slopeDepthBias &&
			entry.stride == mesh.stride &&
			sameNativeLayout(entry.layout, mesh.layout)) {
			return *entry.pipeline;
		}
	}
	const UINT Attributes = (1u << VATTRIB_POSITION) | (1u << VATTRIB_TEXCOORD) |
		(format.batchedTransforms ? (1u << VATTRIB_MODELID) : 0u) |
		(1u << VATTRIB_NORMAL) | (1u << VATTRIB_TANGENT);
	const auto layout = describeInput(mesh.layout, Attributes);
	if (layout.fallbackInputs || layout.rgb3Offset || layout.stride != mesh.stride || layout.inputs != Attributes) {
		throw std::invalid_argument("Invalid indexed vertex layout for native stock forward models");
	}
	const auto& shaders = lit ? (hdr ? _litHdr : _lit) : (hdr ? _diffuseHdr : _diffuse);
	StockShaderPair selected{{shaders.vertex.data(), shaders.vertex.size()}, {shaders.pixel.data(), shaders.pixel.size()}};
	if (format.geometryMotion) {
		selected = format.rasterShadows ? (format.batchedTransforms ? _motionShaders.batchedCsm : _motionShaders.csm) :
			format.hullOptics ? (format.batchedTransforms ? _motionShaders.batchedHull : _motionShaders.hull) :
			(format.batchedTransforms ? _motionShaders.batched : _motionShaders.ordinary);
		if (!selected) {
			throw std::runtime_error("Audited opt-in DX12 forward model motion shader unavailable");
		}
	} else if (format.dynamicMaterial) {
		const auto shader = format.rayShadows
			? (format.batchedTransforms ? StockShader::ForwardDynamicRayBatched : StockShader::ForwardDynamicRay)
			: format.rasterShadows
			? (format.batchedTransforms ? StockShader::ForwardDynamicCsmBatched : StockShader::ForwardDynamicCsm)
			: format.hullOptics
				? (format.batchedTransforms ? StockShader::ForwardDynamicBatchedHull : StockShader::ForwardDynamicHull)
				: (format.batchedTransforms ? StockShader::ForwardDynamicBatched : StockShader::ForwardDynamic);
		selected = embeddedStockShader(shader);
		if (!selected) {
			throw std::runtime_error("Dynamic stock D3D12 forward shader pair unavailable");
		}
	} else if (format.hullOptics) {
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
		const bool materialDynamic = requiresDynamicModel(*material);
		const bool motion = frame->target.motion.ptr && material->get_velocity_output() &&
			frame->colorWritesEnabled && material->get_color_mask().x;
		if (motion && frame->flipClipY) {
			throw std::logic_error("Native model velocity does not support a flip-Y scene target");
		}
		const bool dynamic = materialDynamic || motion;
		const auto glowMap = material->get_texture_map(TM_GLOW_TYPE);
		auto sampler = samplerFor(*material, _textureFilter);
		const auto stencil = stencilFor(*material, frame->globalStencilMode);
		auto format = formatFor(*material, *frame, !dynamic && glowMap >= 0);
		format.dynamicMaterial = dynamic;
		format.geometryMotion = motion;
		format.batchedTransforms = material->is_batched();
		format.stencil = stencil.state;
		const bool fog = material->is_fogged();
		format.hullOptics = material->get_hull_optics() != nullptr;
		if (frame->temporalRaster) {
			const auto mask = material->get_color_mask();
			const auto flags = material->get_shader_runtime_flags() | material->get_shader_runtime_early_flags();
			if (!motion || !material->is_hdr() || fog || format.hullOptics ||
				material->get_animated_effect() >= 0 || format.blend != ForwardModel::Blend::Opaque ||
				(flags & MODEL_SDR_FLAG_THRUSTER) || !std::isfinite(material->get_thrust_scale()) ||
				material->get_thrust_scale() > 0 ||
				!format.depthWrite || !format.depthCompare || format.stencil.enabled ||
				!mask.x || !mask.y || !mask.z || !mask.w || !frame->temporalRaster->wroteModel) {
				throw std::logic_error("Private DX12 temporal raster supports only opaque HDR models with authored velocity");
			}
			if (material->get_texture_lod_bias()) {
				sampler.MipLODBias = frame->temporalRaster->mipLodBias;
			}
		}
		if (format.hullOptics && !frame->hullOptics) {
			throw std::invalid_argument("D3D12 hull optics requires an opt-in signed-alpha forward scene");
		}
		std::optional<ForwardModel::RasterShadow> shadow;
		std::optional<ForwardModel::RayShadow> ray;
		const bool ordinaryRayReceiver = frame->forwardRayShadow && !motion && !frame->temporalRaster &&
			!format.hullOptics && !format.stencil.enabled && format.depthCompare && format.depthWrite &&
			format.blend == ForwardModel::Blend::Opaque && material->get_animated_effect() < 0 &&
			!frame->flipClipY && !frame->allowMissingShadowDepth;
		if (material->is_lit() && material->is_shadow_receiving() && ordinaryRayReceiver) {
			const auto& input = *frame->forwardRayShadow;
			const auto& pos = input.viewOrigin;
			// This stock ABI remains shared with CSM; only the ray fields
			// have meaning in the inline-ray PS. Identity projection fields
			// keep the unused stock VS shadow varyings finite.
			DeferredDirectionalShadow::CascadeConstants packed{};
			vm_matrix4_set_identity(&packed.common.shadow_mv_matrix);
			for (auto& projection : packed.projections) {
				vm_matrix4_set_identity(&projection);
			}
			packed.common.rtShadowBiasMin = Rt_shadow_bias_min;
			packed.common.rtShadowBiasMax = Rt_shadow_bias_max;
			packed.common.rtShadowSampleCount = shadows_rt_sample_count();
			packed.common.shadow_ray_cull_mask = SHADOW_RAY_CULL_MASK_EXCLUDE_VIEWER_HULL;
			packed.common.shadow_ray_view_origin.xyz = {pos[0], pos[1], pos[2]};
			ray = ForwardModel::RayShadow{frame->upload.uploadConstants(&packed, sizeof(packed)), input.query};
			format.dynamicMaterial = true;
			format.rayShadows = true;
		} else if (material->is_lit() && material->is_shadow_receiving() && (!frame->allowMissingShadowDepth || frame->shadowDepth)) {
			// Stock never receives ordinary world shadows on an apparent Alcubierre hull.
			if (format.hullOptics || !frame->shadowDepth) {
				throw std::logic_error("Native forward shadow receiver requires its current cascade lease and ordinary geometry");
			}
			const auto& depth = *frame->shadowDepth;
			const auto bytes = DeferredDirectionalShadow::stockParameterBytes(depth.view.Texture2DArray.ArraySize);
			const auto params = _uniforms.constants(uniform_block_type::ShadowCascadeParams, frame->upload, bytes);
			matrix4 identity;
			vm_matrix4_set_identity(&identity);
			const auto packed = DeferredDirectionalShadow::fromStock(depth, identity, params.cpu, bytes, true);
			static_assert(sizeof(packed.cascades) == ForwardModel::CascadeConstantBytes);
			shadow = ForwardModel::RasterShadow{
				frame->upload.uploadConstants(&packed.cascades, sizeof(packed.cascades)), packed.depth};
			format.rasterShadows = true;
		}
		const auto& selectedPipeline = pipeline(*mesh, format, material->is_hdr(), material->is_lit(), fog);
		auto constants = _uniforms.constants(uniform_block_type::ModelData, frame->upload, ForwardModel::ModelDataBytes);
		std::optional<TemporalObjectHistory::Key> batchKey;
		if (motion) {
			requireStockModelMotion(constants, format.batchedTransforms);
		}
		if (frame->temporalRaster) {
			batchKey = stageAcceptedTemporalModel(constants, *frame->temporalRaster, _buffers, *material, *source,
				*mesh, group, format.batchedTransforms, bool((material->get_shader_runtime_flags() |
					material->get_shader_runtime_early_flags()) & MODEL_SDR_FLAG_DIFFUSE));
		}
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
		const auto maps = resolveStockModelMaps(_bitmaps, *material, frame->recording, frame->upload, constants);
		int effect;
		std::memcpy(&effect, constants.cpu + offsetof(ModelData, effect_num), sizeof(effect));
		if (effect != std::max(-1, material->get_animated_effect())) {
			throw std::logic_error("D3D12 forward ModelData effect disagrees with material");
		}
		std::optional<ForwardModel::SceneSample> scene;
		if (effect == 2 && _sceneSource) {
			scene = _sceneSource();
			if (scene) {
				const auto surface = scene->image->GetDesc();
				// Native SV_Position uses drawable pixels, not the logical
				// viewport dimensions carried in the shared ModelData.
				const float reciprocals[]{1.0f / static_cast<float>(surface.Width),
					1.0f / static_cast<float>(surface.Height)};
				static_assert(offsetof(ModelData, vpheight) == offsetof(ModelData, vpwidth) + sizeof(float));
				std::memcpy(constants.cpu + offsetof(ModelData, vpwidth), reciprocals, sizeof(reciprocals));
			}
		}
		// Null SRV is the stock transparent-black fallback for effects
		// drawn outside the world scene, e.g. a HUD target model.
		const bool glDepth = frame->sourceClipDepth == ClipDepth::OpenGL;
		if (dynamic || fog) {
			const auto rawFlags = material->get_shader_runtime_flags() | material->get_shader_runtime_early_flags();
			const std::uint32_t flags = (rawFlags & ~MODEL_SDR_FLAG_SHADOWS) |
				(format.rasterShadows ? MODEL_SDR_FLAG_SHADOWS : 0) | ((fog && glDepth) ? NativeFogOpenGLDepth : 0);
			std::memcpy(constants.cpu + offsetof(ModelData, flags), &flags, sizeof(flags));
		}
		if ((glDepth && !fog) || frame->flipClipY || frame->temporalRaster) {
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
				if (frame->temporalRaster) {
					// Positive SDK Y jitter is down in image space. Apply it
					// only to raster placement; motion uses the original clips.
					values[0] += 2 * frame->temporalRaster->jitterU * values[3];
					values[1] -= 2 * frame->temporalRaster->jitterV * values[3];
				}
			}
			std::memcpy(constants.cpu + offsetof(ModelData, projMatrix), &projection, sizeof(projection));
		}
		std::optional<FrameUpload::Slice> transforms;
		bool visibleTemporalModel = !format.batchedTransforms;
		if (format.batchedTransforms) {
			if (!_transforms) {
				throw std::logic_error("D3D12 batched forward model needs shared transform storage");
			}
			int offset, stride;
			std::memcpy(&offset, constants.cpu + offsetof(ModelData, buffer_matrix_offset), sizeof(offset));
			std::memcpy(&stride, constants.cpu + offsetof(ModelData, prev_transform_stride), sizeof(stride));
			if (batchKey) {
				EngineModelTransforms::TemporalBatch temporal{*frame->temporalRaster->objectHistory, *batchKey,
					false, frame->temporalRaster->batchRowObserver};
				transforms = _transforms->bind(frame->upload, _buffers, *source, *mesh, group, offset, stride, &temporal);
				const int privateBase = 0;
				std::memcpy(constants.cpu + offsetof(ModelData, buffer_matrix_offset), &privateBase, sizeof(privateBase));
				visibleTemporalModel = temporal.anyVisible;
			} else {
				transforms = _transforms->bind(frame->upload, _buffers, *source, *mesh, group, offset, stride);
			}
		}
		auto output = frame->target;
		if (!motion) {
			output.motion = {};
		}
		selectedPipeline.bindMaps(frame->recording.commands, frame->descriptors, frame->upload, output,
			constants, maps, sampler, stencil.reference, warp ? &*warp : nullptr, transforms ? &*transforms : nullptr,
			shadow ? &*shadow : nullptr, scene ? &*scene : nullptr, ray ? &*ray : nullptr);
		recordModelPart(frame->recording.commands, _buffers, frame->upload, *source, *mesh, group);
		if (frame->temporalRaster && visibleTemporalModel) {
			*frame->temporalRaster->wroteModel = true;
		}
	};
}

} // namespace graphics::directx12
