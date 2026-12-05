#include "engine_frame_bridge.h"
#include "temporal_motion_resolve.h"
#include "engine_debug_groups.h"
#include "engine_batched_sprites.h"
#include "engine_direct_lens.h"
#include "engine_adaptive_lens_map.h"
#include "engine_shadow_caster.h"
#include "engine_imgui.h"
#include "engine_movies.h"
#include "engine_nanovg.h"
#include "engine_ordinary_distortion.h"
#include "engine_shield_impact.h"
#include "engine_post_effects.h"
#include "engine_particles.h"
#include "engine_deferred_models.h"
#include "engine_decals.h"
#include "engine_volumetrics.h"
#include "engine_deferred_lights.h"
#include "engine_model_transforms.h"
#include "deferred_ambient_pass.h"
#include "deferred_point_pass.h"
#include "deferred_directional_pass.h"
#include "engine_rocket_ui.h"
#include "shader_pack.h"
#include "stock_smaa.h"

#include "bmpman/bmpman.h"
#include "cmdline/cmdline.h"
#include "globalincs/systemvars.h"
#include "lighting/lighting.h"
#include "graphics/matrix.h"
#include "graphics/openxr.h"
#include "graphics/post_processing.h"
#include "globalincs/systemvars.h"
#include "graphics/shadows.h"
#include "mod_table/mod_table.h"
#include "graphics/util/uniform_structs.h"
#include "mission/missionparse.h"
#include "nebula/neb.h"
#include "nebula/volumetrics.h"
#include "osapi/osapi.h"
#include "pngutils/pngutils.h"
#include "render/batching.h"
#include "render/3d.h"
#include "ship/alcubierre_render.h"
#include "starfield/starfield.h"

#include <algorithm>
#include <exception>
#include <cstring>
#include <limits>
#include <filesystem>

extern float Gr_gamma;
extern bool gr_htl_projection_matrix_set;

extern float flFrametime;
extern float flRealframetime;

namespace graphics::directx12 {
namespace {

static_assert(sizeof(EngineFrameBridge::ToneMapping) == 52);
static_assert(offsetof(EngineFrameBridge::ToneMapping, hdrPaperwhite) == 44);

StockShaderPair requireShader(StockShader kind)
{
	const auto shader = embeddedStockShader(kind);
	if (!shader) {
		throw std::runtime_error("The D3D12 development frame bridge requires the audited stock shader pack");
	}
	return shader;
}

EngineForwardModels::ShaderPair modelShader(StockShader kind)
{
	const auto shader = requireShader(kind);
	return {shader.vertex, shader.pixel};
}

D3D12_VIEWPORT fullViewport(UINT width, UINT height)
{
	return {0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
}

bool nonempty(D3D12_RECT area)
{
	return area.left < area.right && area.top < area.bottom;
}

constexpr LONG nativeLensBandEdge(std::int64_t row, int logicalHeight, UINT nativeHeight)
{
	if (row <= 0) {
		return 0;
	}
	if (row >= logicalHeight) {
		return static_cast<LONG>(nativeHeight);
	}
	// Round only internal edges and use the same rule for the two bands
	// that share an edge. Keep native 2 x 2 derivative quads intact.
	return static_cast<LONG>((row * nativeHeight / logicalHeight) & ~std::int64_t{1});
}

static_assert(nativeLensBandEdge(2, 8, 13) == 2 && nativeLensBandEdge(4, 8, 13) == 6 &&
	nativeLensBandEdge(6, 8, 13) == 8 && nativeLensBandEdge(8, 8, 13) == 13);

float normalized(int value)
{
	return std::clamp(value, 0, 255) / 255.0f;
}

} // namespace

// Timestamp results are tied to the command list's real submission.
// Pending query handles own the readback; the frame keeps both GPU objects
// alive even if a caller deletes all handles before submission.
class EngineFrameBridge::TimestampQueries {
public:
	TimestampQueries(ID3D12Device* device, UINT64 frequency) : _device(device), _frequency(frequency) {}

	int create()
	{
		if (_handles.size() >= 4096 || _next == std::numeric_limits<int>::max()) {
			return -1;
		}
		const auto id = _next++;
		_handles.try_emplace(id);
		return id;
	}

	void erase(int id) { _handles.erase(id); }

	bool invalidate(int id)
	{
		auto it = _handles.find(id);
		if (it == _handles.end()) { return false; }
		it->second = {};
		return true;
	}

	void write(int id, const SwapChain::Recording& frame, FrameUpload& upload, SwapChain::Checkpoint checkpoint)
	{
		if (!_active || _active->used == Page::Size) {
			_active = std::make_shared<Page>(_device, upload.ticket(), std::move(checkpoint));
		}
		upload.retain(_active->queries.Get());
		upload.retain(_active->readback.Get());
		const auto index = _active->used++;
		frame.commands->EndQuery(_active->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
		frame.commands->ResolveQueryData(_active->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index, 1,
			_active->readback.Get(), index * sizeof(UINT64));
		_handles.at(id) = {_active, index};
	}

	bool available(int id) const
	{
		const auto it = _handles.find(id);
		return it == _handles.end() || !it->second.page ||
			it->second.page->ticket->state == FrameUpload::SubmissionState::Discarded ||
			(it->second.page->ticket->state == FrameUpload::SubmissionState::Submitted &&
				it->second.page->checkpoint.wait(0));
	}

	std::uint64_t read(int id) const
	{
		const auto it = _handles.find(id);
		if (it == _handles.end() || !it->second.page ||
			it->second.page->ticket->state != FrameUpload::SubmissionState::Submitted || !available(id)) {
			return 0;
		}
		const auto& sample = it->second;
		const SIZE_T offset = sample.index * sizeof(UINT64);
		const D3D12_RANGE range{offset, offset + sizeof(UINT64)};
		const D3D12_RANGE noWrites{0, 0};
		void* pixels = nullptr;
		check(sample.page->readback->Map(0, &range, &pixels), "Map D3D12 timestamp result");
		UINT64 ticks = 0;
		std::memcpy(&ticks, static_cast<const std::uint8_t*>(pixels) + offset, sizeof(ticks));
		sample.page->readback->Unmap(0, &noWrites);
		const auto ns = static_cast<long double>(ticks) * 1'000'000'000.0L / _frequency;
		return ns >= static_cast<long double>(std::numeric_limits<UINT64>::max())
			? std::numeric_limits<UINT64>::max() : static_cast<UINT64>(ns);
	}

	void endRecording() noexcept { _active.reset(); }

private:
	struct Page {
		static constexpr UINT Size = 256;
		Page(ID3D12Device* device, std::shared_ptr<const FrameUpload::Ticket> submission, SwapChain::Checkpoint fence)
			: ticket(std::move(submission)), checkpoint(std::move(fence))
		{
			D3D12_QUERY_HEAP_DESC queryDesc{};
			queryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
			queryDesc.Count = Size;
			check(device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&queries)), "Create D3D12 timestamp heap");
			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_READBACK;
			heap.CreationNodeMask = heap.VisibleNodeMask = 1;
			D3D12_RESOURCE_DESC resource{};
			resource.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			resource.Width = Size * sizeof(UINT64);
			resource.Height = resource.DepthOrArraySize = resource.MipLevels = 1;
			resource.SampleDesc.Count = 1;
			resource.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &resource, D3D12_RESOURCE_STATE_COPY_DEST,
				nullptr, IID_PPV_ARGS(&readback)), "Create D3D12 timestamp readback page");
		}
		std::shared_ptr<const FrameUpload::Ticket> ticket;
		SwapChain::Checkpoint checkpoint;
		Microsoft::WRL::ComPtr<ID3D12QueryHeap> queries;
		Microsoft::WRL::ComPtr<ID3D12Resource> readback;
		UINT used = 0;
	};
	struct Sample {
		std::shared_ptr<Page> page;
		UINT index = 0;
	};
	ID3D12Device* const _device;
	const UINT64 _frequency;
	int _next = 0;
	std::shared_ptr<Page> _active;
	std::unordered_map<int, Sample> _handles;
};

EngineFrameBridge::EngineFrameBridge(SDL_Window* window, screen& dispatch, Options options)
	: _dispatch(dispatch), _options(std::move(options)), _viewport(window, _options.warp, _options.debug, _options.hdr10,
		_options.modelMotion ? _options.modelMotion->sceneScale : SceneRenderScale{}, _options.fixedSceneExtent,
		_options.privateFsr && _options.privateFsr->stockNativeFallback)
{
	if (_options.nativeResolutionHud && (!_options.fixedSceneExtent || openxr_enabled())) {
		throw std::invalid_argument("D3D12 native-resolution HUD needs fixed-world mono desktop composition");
	}
	if (_options.fixedSceneExtent && (!_options.stockDesktopProfile || _options.privateFsr || _options.modelMotion)) {
		throw std::invalid_argument("D3D12 fixed world extent needs the stock desktop profile without private temporal rendering");
	}
	if ((_options.privateSmaaDesktopRequest && (!_options.stockDesktopProfile || !_options.privateSmaa)) ||
		(_options.privateSmaa && ((_options.stockDesktopProfile && !_options.privateSmaaDesktopRequest) ||
			_options.antiAliasing || openxr_enabled() || !privateSmaaShaders(*_options.privateSmaa) ||
			!stockSmaaLookupAssetsValid()))) {
		throw std::invalid_argument("Private DX12 SMAA needs the explicit mono validation request, audited shaders and stock lookup textures");
	}
	if (_options.hdr10) {
		// DXGI negotiation is lazy for SDR. The explicit hardware HDR test
		// must negotiate before the desktop owner changes stock global state.
		SwapChain::Recording validation{};
		if (!_viewport.beginFrame(validation)) {
			throw std::runtime_error("D3D12 HDR10 validation needs a visible drawable on an HDR-enabled display");
		}
		const auto hdrActive = _viewport.hdr10Active();
		_viewport.discardFrame();
		if (!hdrActive) {
			throw std::runtime_error("D3D12 HDR10 validation could not negotiate HDR on the current display");
		}
	}
	if (_options.modelMotion) {
		const auto& m = *_options.modelMotion;
		if (&_dispatch != &gr_screen || (!m.record && !_options.privateFsr) || !m.forward.ordinary || !m.forward.batched ||
			!m.forward.hull || !m.forward.batchedHull ||
			(_options.stockForwardCsm && (!m.forward.csm || !m.forward.batchedCsm)) ||
			(_options.deferredAmbient && (!m.deferred.ordinary || !m.deferred.batched))) {
			throw std::invalid_argument("DX12 private model-motion diagnostic needs the global scene and audited shader pairs");
		}
	}

	const bool mixedStockFsr = privateStockFsrMission() && _options.privateFsr->stockNativeFallback;
	const bool deferredStockFsr = privateStockFsrMission() && _options.privateFsr->stockDeferred;
	if (_options.modelMotion && _options.modelMotion->sceneScale.numerator != _options.modelMotion->sceneScale.denominator &&
		((_options.stockDesktopProfile && !privateStockFsrMission()) ||
			(!deferredStockFsr && (_options.deferredAmbient || _options.stockSceneDeferredLights)) ||
			_options.stockEnvironmentLighting || _options.stockVolumetricNebula || _options.stockShadowCaster ||
			_options.stockForwardCsm || _options.stockDeferredDirectionalCsm || _options.privateDirectionalRayVisibility ||
			_options.privatePointRayVisibility || _options.privateRayAmbient ||
			(!mixedStockFsr && (_options.sharedAlcubierreLayers || _options.adaptiveLensMapDivisor ||
				_options.adaptiveExactEntry || _options.ordinaryDistortion)) || (_options.softParticles &&
				(!_options.privateFsr || !_options.privateFsr->temporalParticles)) ||
			(_options.tablePostEffects && !privateStockFsrMission()))) {
		throw std::invalid_argument("DX12 scene scaling is limited to private forward model-motion diagnostics and direct lens");
	}

	if (_options.privateFsr) {
#ifndef FSO_D3D12_FSR_ADAPTER
		throw std::invalid_argument("Private DX12 FSR requires an explicitly configured matching AMD DX12 SDK build");
#else
		const auto& fsr = *_options.privateFsr;
		if (!_options.modelMotion || !_options.toneMapping || _options.warp || _options.hdr10 ||
			(!mixedStockFsr && _options.directLens != static_cast<bool>(fsr.directLensExpected)) ||
			_options.softParticles != static_cast<bool>(fsr.temporalParticles) ||
			(fsr.stockMission && (!fsr.temporalParticles || (!_options.tablePostEffects) ||
				(!mixedStockFsr && _options.directLens))) ||
			(fsr.stockNativeFallback && (!mixedStockFsr || !_options.stockDesktopProfile || fsr.directLensExpected ||
				!_options.directLens || !_options.ordinaryDistortion || !_options.sharedAlcubierreLayers ||
				!_options.adaptiveExactEntry || _options.adaptiveLensMapDivisor != 4)) ||
			(fsr.stockDeferred && (!deferredStockFsr || !_options.stockDesktopProfile || !_options.stockSceneDeferredLights ||
				!_options.deferredAmbient || _options.privateStockMsaa)) ||
			_options.privateSmaa || _options.antiAliasing || _options.bloomIntensity ||
			!fsr.runtimeDirectory.is_absolute() || !fsr.motionResolve.pShaderBytecode ||
			!fsr.motionResolve.BytecodeLength ||
			_options.modelMotion->sceneScale.numerator >= _options.modelMotion->sceneScale.denominator) {
			throw std::invalid_argument("Private DX12 FSR accepts only hardware scaled opaque model/tonemap fixtures");
		}
#endif
	}

	const auto device = _viewport.device().gpu.Get();
	if (_options.stockDesktopProfile) {
		// The DDS header policy is stable from bitmap-manager init to
		// teardown. Generic fixture profiles retain their existing policy.
		_desktopDds = EngineBitmaps::queryDdsCapabilities(device);
	}
	if (_options.privateStockMsaa) {
		if (!_options.stockDesktopProfile || !_options.stockSceneDeferredLights || !_options.deferredAmbient ||
			!_options.toneMapping || Cmdline_msaa_enabled != 0 || _options.modelMotion || _options.privateFsr ||
			_options.privateSmaa || _options.privateDirectionalRayVisibility || _options.privatePointRayVisibility ||
			_options.privateRayAmbient || openxr_enabled()) {
			throw std::invalid_argument(
				"Private DX12 MSAA requires stock mono deferred world rendering without normal MSAA, motion, FSR, SMAA or DXR shadows");
		}
		_stockMsaa = std::make_unique<StockMsaaResolve>(device, *_options.privateStockMsaa);
	}
	const auto primitive = requireShader(StockShader::DefaultMaterial);
	_primitives = std::make_unique<EnginePrimitives>(device, primitive.vertex, primitive.pixel,
		[this](bool needsDepthStencil) { return primitiveTarget(needsDepthStencil, false, stars_drawing_private_temporal_bitmap()); });
	_shieldImpact = std::make_unique<EngineShieldImpact>(device, _primitives->buffers(), _primitives->bitmaps());
	_batchedSprites = std::make_unique<EngineBatchedSprites>(device, _primitives->buffers(), _primitives->bitmaps());
	_rocketUI = std::make_unique<EngineRocketUI>(device, _primitives->buffers(), _primitives->bitmaps());
	_nanoVG = std::make_unique<EngineNanoVG>(device, _primitives->buffers(), _primitives->uniforms(), _primitives->bitmaps());
	_movies = std::make_unique<EngineMovies>(device, _primitives->buffers(), _primitives->bitmaps());
	_modelTransforms = std::make_unique<EngineModelTransforms>();
	if (_options.stockDeferredDirectionalCsm &&
		(!_options.stockShadowCaster || !_options.stockSceneDeferredLights || !_options.deferredAmbient)) {
		throw std::invalid_argument("Private directional CSM needs stock caster and deferred scene lighting");
	}
	if (_options.stockForwardCsm) {
		if (!_options.stockShadowCaster) {
			throw std::invalid_argument("Private forward CSM needs the stock cascade producer");
		}
		requireShader(StockShader::ForwardDynamicCsm);
		requireShader(StockShader::ForwardDynamicCsmBatched);
	}
	if (_options.stockShadowCaster) {
		_shadowCaster = std::make_unique<EngineShadowCaster>(device, _primitives->buffers(),
			_primitives->uniforms(), *_modelTransforms);
	}
	if (_options.stockDeferredDirectionalCsm) {
		requireShader(StockShader::DeferredDirectionalCsm);
	}
	if (_options.privateTubeRayReceiver) {
		if (!_options.privatePointRayVisibility) {
			throw std::invalid_argument("DX12 private tube visibility requires the audited local-light ray pipeline");
		}
		requireShader(StockShader::DeferredTubeRayVisibility);
	}
	if (_options.privateConeRayReceiver) {
		if (!_options.privatePointRayVisibility) {
			throw std::invalid_argument("DX12 private cone visibility requires the audited local-light ray pipeline");
		}
		requireShader(StockShader::DeferredConeRayVisibility);
	}
	if (_options.privatePointRayVisibility) {
		if (!_options.privateDirectionalRayVisibility || !_options.privatePointRayVisibility->pShaderBytecode ||
			!_options.privatePointRayVisibility->BytecodeLength) {
			throw std::invalid_argument("DX12 private point ray shadows require a prepared native ray scene and point visibility shader");
		}
		requireShader(StockShader::DeferredPointRayVisibility);
	}
	if (_options.privateForwardRayReceiver) {
		if (!_options.privateDirectionalRayVisibility || !_options.stockForwardCsm) {
			throw std::invalid_argument("DX12 private forward rays require the current native ray scene and raster fallback");
		}
		requireShader(StockShader::ForwardDynamicRay);
		requireShader(StockShader::ForwardDynamicRayBatched);
	}
	if (_options.privateRayAmbient) {
		const auto& ao = *_options.privateRayAmbient;
		if (!ao.shader.pShaderBytecode || !ao.shader.BytecodeLength ||
			ao.samples < 1 || ao.samples > 16) {
			throw std::invalid_argument("DX12 private ambient occlusion requires the audited native DXR scene and sample count");
		}
		requireShader(StockShader::DeferredAmbientRayAo);
		if (_options.stockEnvironmentLighting) {
			requireShader(StockShader::DeferredAmbientEnvironmentRayAo);
		}
	}
	if (_options.privateDirectionalRayVisibility || _options.privateRayAmbient) {
		if (_options.warp || !_options.stockSceneDeferredLights || !_options.deferredAmbient) {
			throw std::invalid_argument("DX12 private ray tracing needs the hardware stock deferred path");
		}
		const auto sun = _options.privateDirectionalRayVisibility.value_or(D3D12_SHADER_BYTECODE{});
		if (_options.privateDirectionalRayVisibility) {
			if (!sun.pShaderBytecode || !sun.BytecodeLength) {
				throw std::invalid_argument("DX12 private directional ray shadows need visibility bytecode");
			}
			requireShader(StockShader::DeferredDirectionalRayVisibility);
		}
		_directionalRayShadows = std::make_unique<EngineDirectionalRayShadows>(_viewport, _primitives->buffers(),
			sun.pShaderBytecode, sun.BytecodeLength,
			_options.privatePointRayVisibility.value_or(D3D12_SHADER_BYTECODE{}), _options.privateConeRayReceiver,
			_options.privateTubeRayReceiver,
			_options.privateRayAmbient ? _options.privateRayAmbient->shader : D3D12_SHADER_BYTECODE{},
			_options.privateRayAmbient ? _options.privateRayAmbient->samples : 0);
	}
	_models = std::make_unique<EngineForwardModels>(device, _primitives->buffers(), _primitives->uniforms(),
		_primitives->bitmaps(), modelShader(StockShader::ForwardDiffuse), modelShader(StockShader::ForwardDiffuseHdr),
		modelShader(StockShader::ForwardLit), modelShader(StockShader::ForwardLitHdr),
		[this] { return modelTarget(); }, _modelTransforms.get(), [this]() -> std::optional<ForwardModel::SceneSample> {
			if (_phase != Phase::Scene || _bitmapTarget || _fogOverride) {
				return std::nullopt; // Defined transparent-black model-effect fallback outside the world.
			}
			if (_deferredGeometry || _deferredLightViews || _shadowWriting) {
				throw std::logic_error("D3D12 cloak cannot sample unresolved world geometry");
			}
			if (const auto source = _viewport.modelEffectSnapshot()) {
				return ForwardModel::SceneSample{source->image, source->view};
			}
			return std::nullopt;
		}, _options.modelMotion ? &_options.modelMotion->forward : nullptr);
	if (_options.tablePostEffects) {
		const auto shaders = requireShader(StockShader::TablePostEffects);
		_tableEffects = std::make_unique<EnginePostEffects>(static_cast<bool>(_options.bloomIntensity), true);
		_tableEffectsPass = std::make_unique<FullscreenPass>(device, CompositionTarget::Format,
			sizeof(EnginePostEffects::Payload), shaders.vertex, _tableEffects->pixelShader(shaders.pixel));
		const auto shafts = requireShader(StockShader::StockLightshafts);
		_lightshafts = std::make_unique<EngineLightshafts>(device, CompositionTarget::Format, shafts.vertex, shafts.pixel);
	}
	if (_options.directLens) {
		_directLens = std::make_unique<EngineDirectLens>(device, _primitives->buffers(), _primitives->bitmaps());
	}
	if (_options.adaptiveLensMapDivisor) {
		if (!_directLens || _options.adaptiveLensMapDivisor > 16) {
			throw std::invalid_argument("D3D12 adaptive lens map needs the private direct lens and a valid divisor");
		}
		_adaptiveLensMap = std::make_unique<EngineAdaptiveLensMap>(device, _primitives->buffers());
	}
	if (_options.adaptiveExactEntry) {
		if (!_adaptiveLensMap) {
			throw std::invalid_argument("D3D12 exact lens entry needs the private transport map");
		}
		if (_options.sharedAlcubierreLayers) {
			for (auto& entry : _nativeEntries) {
				entry = std::make_unique<EngineAdaptiveLensMap>(device, _primitives->buffers(),
					EngineAdaptiveLensMap::Kind::EntryDepth);
			}
		} else {
			_adaptiveEntryMap = std::make_unique<EngineAdaptiveLensMap>(device, _primitives->buffers(),
				EngineAdaptiveLensMap::Kind::EntryDepth);
		}
	}
	if (_options.sharedAlcubierreLayers && !_options.adaptiveExactEntry) {
		throw std::invalid_argument("D3D12 shared lens layering needs native entry maps");
	}
	if (_options.ordinaryDistortion) {
		_ordinaryDistortion = std::make_unique<EngineOrdinaryDistortion>(device, _primitives->buffers(), _primitives->bitmaps());
	}
	if (_options.imgui) {
		_imgui = std::make_unique<EngineImGui>(_viewport.device(), window);
	}
	if (_options.softParticles) {
		_particles = std::make_unique<EngineParticles>(device, _primitives->buffers(), _primitives->bitmaps(),
			_options.privateFsr ? _options.privateFsr->temporalParticles : StockShaderPair{});
	}
	if (_options.stockEnvironmentLighting && (!_options.stockSceneDeferredLights || !_options.deferredAmbient)) {
		throw std::invalid_argument("D3D12 environment lighting requires the stock deferred path");
	}
	if (_options.deferredAmbient) {
		_deferredModels = std::make_unique<EngineDeferredModels>(device, _primitives->buffers(),
			_primitives->uniforms(), _primitives->bitmaps(), *_modelTransforms,
			_options.modelMotion ? &_options.modelMotion->deferred : nullptr);
		_decals = std::make_unique<EngineDecals>(device, _primitives->buffers(), _primitives->uniforms(), _primitives->bitmaps());
		_deferredAmbient = std::make_unique<DeferredAmbientPass>(device);
		if (_options.stockVolumetricNebula) {
			_volumetrics = std::make_unique<EngineVolumetrics>(device);
		}
		if (_options.stockEnvironmentLighting) {
			requireShader(StockShader::Irradiance);
			_deferredEnvironmentAmbient = std::make_unique<DeferredAmbientPass>(device, true);
		}
		if (_options.stockSceneDeferredLights || _options.deferredPointLights || _options.deferredConeLights || _options.deferredTubeLights) {
			_deferredPoint = std::make_unique<DeferredPointPass>(device);
		}
		if (_options.stockSceneDeferredLights || _options.deferredDirectionalLights) {
			_deferredDirectional = std::make_unique<DeferredDirectionalPass>(device);
		}
	}
	if (_options.timestamps) {
		UINT64 frequency = 0;
		if (SUCCEEDED(_viewport.device().graphicsQueue->GetTimestampFrequency(&frequency)) && frequency != 0) {
			_queries = std::make_unique<TimestampQueries>(device, frequency);
		}
	}
	const auto copy = requireShader(StockShader::SceneCopy);
	const auto tone = requireShader(StockShader::ToneMap);
	_copy = std::make_unique<FullscreenPass>(device, CompositionTarget::Format, 0, copy.vertex, copy.pixel);
	_tone = std::make_unique<FullscreenPass>(device, CompositionTarget::Format, sizeof(ToneMapping),
		tone.vertex, tone.pixel);
	try {
		install();
	} catch (...) {
		restoreCallbacks();
		throw;
	}
}

EngineFrameBridge::~EngineFrameBridge()
{
	try {
		discardFrame();
	} catch (...) {
		// A removed device can reject closing the command list.
	}
	try { drain(); } catch (...) {
		// Continue CPU teardown after device removal.
	}
	restoreCallbacks();
}

void EngineFrameBridge::drain()
{
	_viewport.drain();
}

void EngineFrameBridge::restoreCallbacks() noexcept
{
	for (auto it = _restore.rbegin(); it != _restore.rend(); ++it) {
		(*it)();
	}
	_restore.clear();
}

void EngineFrameBridge::install()
{
	remember(_dispatch.gf_create_buffer);
	remember(_dispatch.gf_delete_buffer);
	remember(_dispatch.gf_update_buffer_data);
	remember(_dispatch.gf_update_buffer_data_offset);
	remember(_dispatch.gf_map_buffer);
	remember(_dispatch.gf_flush_mapped_buffer);
	remember(_dispatch.gf_bind_uniform_buffer);
	remember(_dispatch.gf_sync_fence);
	remember(_dispatch.gf_sync_wait);
	remember(_dispatch.gf_sync_delete);
	remember(_dispatch.gf_create_query_object);
	remember(_dispatch.gf_query_value);
	remember(_dispatch.gf_query_value_available);
	remember(_dispatch.gf_get_query_value);
	remember(_dispatch.gf_delete_query_object);
	remember(_dispatch.gf_bm_init);
	remember(_dispatch.gf_bm_create);
	remember(_dispatch.gf_bm_data);
	remember(_dispatch.gf_bm_free_data);
	remember(_dispatch.gf_bm_make_render_target);
	remember(_dispatch.gf_bm_set_render_target);
	remember(_dispatch.gf_calculate_irrmap);
	remember(_dispatch.environment_maps_gpu_only);
	remember(_dispatch.environment_maps_need_retry);
	remember(_dispatch.environment_capture_disabled);
	remember(_dispatch.environment_irrmap_disabled_source);
	remember(_dispatch.gf_get_bitmap_from_texture);
	remember(_dispatch.gf_post_process_save_zbuffer);
	remember(_dispatch.gf_post_process_restore_zbuffer);
	remember(_dispatch.gf_update_texture);
	remember(_dispatch.gf_bm_page_in_start);
	remember(_dispatch.gf_bm_page_in_end);
	remember(_dispatch.gf_preload);
	remember(_dispatch.gf_push_debug_group);
	remember(_dispatch.gf_pop_debug_group);
	remember(_dispatch.gf_render_primitives);
	remember(_dispatch.gf_render_primitives_batched);
	remember(_dispatch.gf_render_rocket_primitives);
	remember(_dispatch.gf_render_nanovg);
	remember(_dispatch.gf_render_movie);
	remember(_dispatch.gf_render_model);
	remember(_dispatch.gf_render_shield_impact);
	remember(_dispatch.gf_post_process_set_effect);
	remember(_dispatch.gf_post_process_set_defaults);
	remember(_dispatch.gf_override_fog);
	remember(_dispatch.gf_start_decal_pass);
	remember(_dispatch.gf_projected_decals_capable);
	remember(_dispatch.gf_stop_decal_pass);
	remember(_dispatch.gf_render_decals);
	remember(_dispatch.gf_deferred_lighting_begin);
	remember(_dispatch.gf_deferred_lighting_msaa);
	remember(_dispatch.gf_deferred_lighting_end);
	remember(_dispatch.gf_deferred_lighting_finish);
	remember(_dispatch.gf_update_transform_buffer);
	remember(_dispatch.gf_render_primitives_distortion);
	remember(_dispatch.gf_render_primitives_particle);
	remember(_dispatch.gf_render_shadow_draw);
	remember(_dispatch.gf_shadow_map_start);
	remember(_dispatch.gf_shadow_map_end);
	remember(_dispatch.gf_shadow_preview_end);
	remember(_dispatch.gf_save_screen);
	remember(_dispatch.gf_restore_screen);
	remember(_dispatch.gf_free_screen);
	remember(_dispatch.gf_imgui_new_frame);
	remember(_dispatch.gf_imgui_render_draw_data);
	remember(_dispatch.gf_setup_frame);
	remember(_dispatch.gf_flip);
	remember(_dispatch.gf_print_screen);
	remember(_dispatch.gf_blob_screen);
	remember(_dispatch.gf_get_region);
	remember(_dispatch.gf_scene_texture_begin);
	remember(_dispatch.gf_scene_texture_end);
	remember(_dispatch.gf_copy_effect_texture);
	remember(_dispatch.gf_alcubierre_lens_support);
	remember(_dispatch.gf_stock_distortion_ready);
	remember(_dispatch.gf_alcubierre_prepare_entry);
	remember(_dispatch.gf_set_clear_color);
	remember(_dispatch.gf_clear);
	remember(_dispatch.gf_clear_states);
	remember(_dispatch.gf_zbuffer_clear);
	remember(_dispatch.gf_zbuffer_get);
	remember(_dispatch.gf_zbuffer_set);
	remember(_dispatch.gf_stencil_set);
	remember(_dispatch.gf_stencil_clear);
	remember(_dispatch.gf_set_color_buffer);
	_restore.emplace_back([previous = gr_stencil_mode] { gr_stencil_mode = previous; });
	remember(_dispatch.gf_alpha_mask_set);
	remember(_dispatch.gf_set_viewport);
	_restore.emplace_back([this, previous = _dispatch.current_clear_color] { _dispatch.current_clear_color = previous; });
	_restore.emplace_back([enabled = gr_zbuffering, mode = gr_zbuffering_mode, global = gr_global_zbuffering] {
		gr_zbuffering = enabled;
		gr_zbuffering_mode = mode;
		gr_global_zbuffering = global;
	});

	// This bridge's non-scene destination is SDR, including boxed model
	// previews. The scene can temporarily advertise HDR to the model packer.
	_restore.emplace_back([hdr = High_dynamic_range] { High_dynamic_range = hdr; });
	High_dynamic_range = false;
	_restore.emplace_back([deferred = Deferred_lighting] { Deferred_lighting = deferred; });
	Deferred_lighting = false;
	_primitives->install(_dispatch);
	if (_stockMsaa) {
		auto stencil = std::move(_dispatch.gf_stencil_set);
		_dispatch.gf_stencil_set = [this, stencil = std::move(stencil)](int mode) {
			if (_msaaDeferredPending && mode != GR_STENCIL_NONE) {
				throw std::logic_error("Private DX12 MSAA does not resolve world stencil writes");
			}
			return stencil(mode);
		};
	}
	// The normal mission loader resets effects even with no table manager.
	_dispatch.gf_post_process_set_effect = [this](const char* name, int value, const vec3d* rgb) {
		if (privateStockFsrMission() && _privateFsrRaster) {
			throw std::logic_error("Cannot mutate table effects during the private stock DX12 FSR world pass");
		}
		if (_tableEffects) {
			_tableEffects->setEffect(name, value, rgb);
		}
	};
	_dispatch.gf_post_process_set_defaults = [this] {
		if (privateStockFsrMission() && _privateFsrRaster) {
			throw std::logic_error("Cannot reset table effects during the private stock DX12 FSR world pass");
		}
		if (_tableEffects) {
			_tableEffects->setDefaults();
		}
	};
	_models->install(_dispatch);
	_dispatch.gf_override_fog = [this](bool suppress) { _fogOverride = suppress; };
	if (_shadowCaster) {
		_dispatch.gf_shadow_map_start = [this](matrix4* view, const matrix* light, vec3d* eye, bool first) {
			beginSharedShadowCast(view, light, eye, first);
		};
		_dispatch.gf_shadow_map_end = [this] { finishSharedShadowCast(); };
		_dispatch.gf_shadow_preview_end = [this] { _previewShadowReceivable = false; };
		_dispatch.gf_render_shadow_draw = [this](gr_buffer_handle data, std::size_t offset, std::size_t bytes,
			vertex_buffer* mesh, indexed_vertex_source* source, std::size_t group) {
			if (_shadowViewState && _skipped) {
				return;
			}
			if (!_shadowWriting || !mesh || !source) {
				throw std::logic_error("D3D12 stock cascade draw lacks its native caster scope");
			}
			// Native Default follows stock GL light-space Z, independently
			// of the fixture camera's configured clip convention.
			const bool gl = _shadowViewState || _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL;
			_shadowCaster->draw(*_viewport.activeFrame(), _viewport.transientUpload(), _viewport.transientDescriptors(),
				*_shadowTargets, gl, data, offset, bytes, *mesh, *source, group);
		};
	}
	_dispatch.gf_render_shield_impact = [this](shield_material* material, primitive_type type, vertex_layout* layout,
		gr_buffer_handle buffer, int count) {
		if (!count || _skipped) {
			return;
		}
		if (!material || !layout || _phase != Phase::Scene || _deferredGeometry || _bitmapTarget ||
			!_primitives->colorWritesEnabled() || _primitives->stencilMode() != GR_STENCIL_NONE) {
			throw std::logic_error("Native shield impact needs the active stock forward scene target");
		}
		if (const auto frame = primitiveTarget(true)) {
			_shieldImpact->draw(*frame, *material, type, *layout, buffer, count);
		}
	};
	_dispatch.gf_update_transform_buffer = [this](void* data, std::size_t bytes) {
		_modelTransforms->update(data, bytes);
	};
	if (_deferredAmbient && _deferredModels) {
		installDeferred();
	}
	if (_options.stockEnvironmentLighting) {
		_dispatch.environment_maps_gpu_only = true;
		_dispatch.environment_maps_need_retry = false;
		_dispatch.environment_capture_disabled = false;
		_dispatch.environment_irrmap_disabled_source = -1;
		_dispatch.gf_calculate_irrmap = [this] {
			if (ENVMAP < 0 || _dispatch.irrmap_render_target < 0) { return; }
			if (!acquire()) {
				_dispatch.environment_maps_need_retry = true;
				return;
			}
			if (_phase != Phase::Ready || _bitmapTarget) {
				throw std::logic_error("D3D12 irradiance generation must precede scene rendering");
			}
			auto& bitmaps = _primitives->bitmaps();
			if (bitmaps.generateIrradiance(ENVMAP, _dispatch.irrmap_render_target, *_viewport.activeFrame(),
				_viewport.transientDescriptors(), _viewport.transientUpload())) {
				_environmentWorkRecorded = true;
			} else {
				_dispatch.environment_irrmap_disabled_source = ENVMAP;
			}
		};
	}
	_dispatch.gf_bm_page_in_start = [this] { _primitives->bitmaps().beginPreload(_viewport.device().graphicsQueue.Get()); };
	_dispatch.gf_bm_page_in_end = [this] { _primitives->bitmaps().endPreload(); };
	_dispatch.gf_preload = [this](int handle, int aa) {
		return _phase == Phase::Idle ? _primitives->bitmaps().preload(handle, aa) : 0;
	};
	_dispatch.gf_render_primitives_batched = [this](batched_bitmap_material* material, primitive_type type,
		vertex_layout* layout, int first, int count, gr_buffer_handle buffer) {
		if (!count) {
			return;
		}
		if (!material || !layout) {
			throw std::invalid_argument("D3D12 stock batched sprite requires material and layout");
		}
		const auto stencil = _primitives->stencilMode();
		const auto draw = primitiveTarget(stencil != GR_STENCIL_NONE || material->is_stencil_enabled() ||
			material->get_depth_mode() != ZBUFFER_TYPE_NONE);
		if (draw) {
			const auto entry = material->get_layer_filter() ? nativeEntryLayer(material->get_layer_map()) : std::nullopt;
			_batchedSprites->draw(*draw, *material, type, *layout, first, count, buffer,
				stencil, _primitives->colorWritesEnabled(), entry ? &*entry : nullptr);
		}
	};
	_dispatch.gf_render_rocket_primitives = [this](interface_material* material, primitive_type type,
		vertex_layout* layout, int count, gr_buffer_handle vertices, gr_buffer_handle indices) {
		if (!count) {
			return;
		}
		if (!material || !layout) {
			throw std::invalid_argument("D3D12 Rocket UI requires material and layout");
		}
		if (usesScaledWorld() && !_bitmapTarget) {
			throw std::logic_error("DX12 UI/movie pass is not a scaled-world draw route");
		}
		const auto stencil = _primitives->stencilMode();
		const auto draw = primitiveTarget(stencil != GR_STENCIL_NONE || material->is_stencil_enabled());
		if (draw) {
			const auto width = _bitmapTarget ? _bitmapTarget->width : draw->recording.width;
			const auto height = _bitmapTarget ? _bitmapTarget->height : draw->recording.height;
			_rocketUI->draw(*draw, *material, type, *layout, count, vertices, indices, _dispatch.max_w,
				_dispatch.max_h, width, height, _primitives->colorWritesEnabled(), stencil);
		}
	};
	_dispatch.gf_render_nanovg = [this](nanovg_material* material, primitive_type type, vertex_layout* layout,
		int first, int count, gr_buffer_handle buffer) {
		if (!count) {
			return;
		}
		if (!material || !layout || _bitmapTarget) {
			throw std::invalid_argument("D3D12 NanoVG requires a material, layout and onscreen target");
		}
		if (usesScaledWorld() && !_options.fixedSceneExtent && !_bitmapTarget) {
			throw std::logic_error("DX12 NanoVG is not a temporally scaled world draw route");
		}
		// The stock starfield uses NanoVG in the open world pass. The
		// uniform scissor is logical; map it to the actual selected target.
		if (const auto draw = primitiveTarget(material->is_stencil_enabled(), true)) {
			const auto [width, height] = activeDrawExtent();
			_nanoVG->draw(*draw, *material, type, *layout, first, count, buffer, width, height,
				_primitives->colorWritesEnabled());
		}
	};
	_dispatch.gf_render_movie = [this](movie_material* material, primitive_type type, vertex_layout* layout,
		int count, gr_buffer_handle buffer, std::size_t offset) {
		if (!count) {
			return;
		}
		if (!material || !layout || _bitmapTarget || _primitives->stencilMode() != GR_STENCIL_NONE) {
			throw std::invalid_argument("D3D12 movie draw requires stock onscreen, non-stencil state");
		}
		if (usesScaledWorld() && !_bitmapTarget) {
			throw std::logic_error("DX12 UI/movie pass is not a scaled-world draw route");
		}
		if (const auto draw = primitiveTarget(false)) {
			_movies->draw(*draw, *material, type, *layout, count, buffer, offset, _dispatch.max_w, _dispatch.max_h,
				draw->recording.width, draw->recording.height, _primitives->colorWritesEnabled());
		}
	};
	_dispatch.gf_sync_fence = [this]() -> gr_sync {
		auto owned = std::make_unique<SwapChain::Checkpoint>(_viewport.synchronizationPoint());
		const auto token = owned.get();
		_syncs.emplace(token, std::move(owned));
		return token;
	};
	_dispatch.gf_sync_wait = [this](gr_sync token, std::uint64_t timeoutNs) {
		const auto it = _syncs.find(token);
		return !token || (it != _syncs.end() && it->second->wait(timeoutNs));
	};
	_dispatch.gf_sync_delete = [this](gr_sync token) { _syncs.erase(token); };
	if (_queries) {
		_dispatch.gf_create_query_object = [this] { return _queries->create(); };
		_dispatch.gf_query_value = [this](int id, QueryType type) {
			if (_queries->invalidate(id) && type == QueryType::Timestamp && acquire()) {
				_queries->write(id, *_viewport.activeFrame(), _viewport.transientUpload(), _viewport.synchronizationPoint());
			}
		};
		_dispatch.gf_query_value_available = [this](int id) { return _queries->available(id); };
		_dispatch.gf_get_query_value = [this](int id) { return _queries->read(id); };
		_dispatch.gf_delete_query_object = [this](int id) { _queries->erase(id); };
	}
	_dispatch.gf_bm_set_render_target = [this](int handle, int face) { return setBitmapTarget(handle, face); };
	_dispatch.gf_post_process_save_zbuffer = [this] {
		if (_phase == Phase::Scene && !_bitmapTarget && !_skipped) {
			if (_privateFsrRaster && privateStockFsrMission()) {
				throw std::logic_error("Private stock DX12 FSR rejected a cockpit after temporal raster began");
			}
			_viewport.beginCockpitDepth();
			// Preserve the stock save-depth contract without clearing the
			// world attachment that must be restored afterward.
			gr_zbuffering = gr_global_zbuffering = true;
			gr_zbuffering_mode = GR_ZBUFF_FULL;
		} else {
			clearDepth(true);
		}
	};
	_dispatch.gf_post_process_restore_zbuffer = [this] {
		if (_phase == Phase::Scene && !_bitmapTarget && !_skipped && _viewport.cockpitDepthActive()) {
			_viewport.endCockpitDepth();
		}
	};
	// Shared debug scopes can span lazy acquisition and multiple native passes.
	if (_options.debug) {
		_debugGroups = std::make_unique<EngineDebugGroups>();
		_dispatch.gf_push_debug_group = [this](const char* name) noexcept { _debugGroups->push(name); };
		_dispatch.gf_pop_debug_group = [this]() noexcept { _debugGroups->pop(); };
	} else {
		_dispatch.gf_push_debug_group = [](const char*) {};
		_dispatch.gf_pop_debug_group = [] {};
	}
	_dispatch.gf_setup_frame = [this] { setupFrame(); };
	_dispatch.gf_flip = [this] { flip(); };
	_dispatch.gf_blob_screen = [this] { return blobScreen(); };
	_dispatch.gf_get_region = [this](int front, int width, int height, ubyte* data) {
		getScreenRegion(front, width, height, data);
	};
	_dispatch.gf_save_screen = [this] {
		if (_savedComposition && _savedComposition->discarded()) {
			_savedComposition.reset();
		}
		if (_savedComposition || _phase == Phase::Scene || _bitmapTarget || !acquire()) {
			return -1;
		}
		if (_phase == Phase::Ready && !_clears.empty()) {
			beginComposition();
		}
		_savedComposition = _viewport.captureSavedComposition();
		if (!_savedComposition) {
			return -1;
		}
		_savedCompositionId = _savedCompositionId == INT_MAX ? 1 : _savedCompositionId + 1;
		return _savedCompositionId;
	};
	_dispatch.gf_restore_screen = [this](int id) {
		if (_phase == Phase::Scene || _bitmapTarget || (id >= 0 && _savedComposition && id != _savedCompositionId)) {
			throw std::logic_error("D3D12 screen restore requires a matching onscreen composition");
		}
		gr_reset_clip();
		if (!_savedComposition) {
			clearColor();
			return;
		}
		if (!acquire()) {
			return;
		}
		if (_phase == Phase::Ready) {
			beginComposition();
		}
		if (!_viewport.restoreSavedComposition(*_savedComposition, *_copy)) {
			clearColor();
		}
	};
	_dispatch.gf_free_screen = [this](int id) {
		if (_savedComposition && (id < 0 || id == _savedCompositionId)) {
			_savedComposition.reset();
		}
	};
	_dispatch.gf_print_screen = [this](const char* name) {
		if (!name || !*name || name[0] == '.' || std::string_view(name).find_first_of("/\\:") != std::string_view::npos) {
			throw std::invalid_argument("D3D12 screenshot requires a plain filename");
		}
		_pendingScreenshot = name;
	};
	_dispatch.gf_scene_texture_begin = [this] { beginScene(); };
	_dispatch.gf_scene_texture_end = [this] { endScene(); };
	// Capture the ordinary scene even when there is no lens. Dedicated
	// lens snapshots are only needed when shared batching queues a bubble.
	_dispatch.gf_copy_effect_texture = [this](EffectSnapshotMode mode) {
		if (_phase == Phase::Scene && !_skipped && !_bitmapTarget) {
			if (_privateFsrRaster && privateStockFsrMission()) {
				throw std::logic_error("Private stock DX12 FSR rejected a distortion snapshot after temporal raster began");
			}
			_adaptiveBubble = nullptr;
			_adaptiveReady = false;
			_entryReady = false;
			_viewport.captureEffectSnapshot(batching_warp_bubbles_queued(), mode == EffectSnapshotMode::LensRefresh);
		}
	};
	_dispatch.gf_stock_distortion_ready = [this] {
		return _ordinaryDistortion && _phase == Phase::Scene && !_skipped && !_bitmapTarget;
	};
	_dispatch.gf_alcubierre_lens_support = [this] {
		// Bubbles and sprites are queued even during deferred geometry.
		// Native map writes are gated separately on forward scene outputs.
		if (!_directLens || _phase != Phase::Scene || _skipped || _bitmapTarget) {
			return AlcubierreLensSupport::Unavailable;
		}
		return _options.sharedAlcubierreLayers ? AlcubierreLensSupport::NativeLayered : AlcubierreLensSupport::DirectOnly;
	};
	if (_options.sharedAlcubierreLayers) {
		_dispatch.gf_alcubierre_prepare_entry = [this](int slot, distortion_material* material, vertex_layout* layout,
			gr_buffer_handle buffer) {
			if (_privateFsrRaster && privateStockFsrMission()) {
				throw std::logic_error("Private stock DX12 FSR rejected Alcubierre preparation after temporal raster began");
			}
			return material && layout && prepareNativeEntry(slot, *material, *layout, buffer);
		};
	}
	if (_directLens || _ordinaryDistortion) {
		_dispatch.gf_render_primitives_distortion = [this](distortion_material* material, primitive_type type,
			vertex_layout* layout, int first, int count, gr_buffer_handle buffer) {
			if (_phase != Phase::Scene || _bitmapTarget || !material || !layout) {
				throw std::logic_error("D3D12 development direct lens requires an active stock scene");
			}
			if (_skipped) {
				return;
			}
			if (_privateFsrRaster && (privateStockFsrMission() || material->get_warp_bubble())) {
				// This would combine warped color with pre-lens world
				// history. It is too late to switch to the unjittered route.
				try { discardFrame(); } catch (...) {}
				throw std::logic_error(privateStockFsrMission()
					? "Private stock DX12 FSR rejected late distortion after temporal raster began"
					: "Private DX12 FSR rejected an undeclared direct lens after raster jitter");
			}
			const auto views = _viewport.activeSceneGeometry();
			const auto snapshot = material->get_warp_bubble()
				? _viewport.sampledLensSnapshot() : _viewport.sampledEffectSnapshot();
			const std::array<int, 4> full{0, 0, _dispatch.max_w, _dispatch.max_h};
			if (!snapshot || !views || (_viewportRegion && *_viewportRegion != full) ||
				_primitives->stencilMode() != GR_STENCIL_NONE || !_primitives->colorWritesEnabled()) {
				throw std::logic_error("D3D12 development direct lens requires a captured full scene");
			}
			auto scissor = clip(views->width, views->height);
			const bool glClip = _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL;
			if (material->get_warp_bubble() && _directLens) {
				if (_dispatch.max_h > 0 && views->height != static_cast<UINT>(_dispatch.max_h) &&
					_dispatch.clip_height > 0 && scissor.left == 0 && scissor.right == static_cast<LONG>(views->width)) {
					// The shared batcher submits full-width horizontal bands.
					// Unlike the conservative UI scissor, they must form a partition:
					// scaling top down and bottom up would blend shared rows twice.
					const auto top = static_cast<std::int64_t>(_dispatch.offset_y) + _dispatch.clip_top;
					scissor.top = nativeLensBandEdge(top, _dispatch.max_h, views->height);
					scissor.bottom = nativeLensBandEdge(top + _dispatch.clip_height, _dispatch.max_h, views->height);
				}
				const auto* sharedEntry = _options.sharedAlcubierreLayers ? nativeEntryFor(material->get_warp_bubble()) : nullptr;
				auto matchedMaterial = *material;
				if (sharedEntry) {
					// The entry map is full effort; do not shorten just the
					// optical trace, including when transport creation fails.
					matchedMaterial.set_lens_effort(0);
				}
				if (_adaptiveLensMap && material->get_lens_pass() == 0 &&
					(!_options.sharedAlcubierreLayers || alcubierre_lens_config().mode == 3)) {
					const auto divisor = _options.sharedAlcubierreLayers
						? static_cast<unsigned>(alcubierre_lens_config().map_divisor) : _options.adaptiveLensMapDivisor;
					const int width = static_cast<int>((views->width + divisor - 1) / divisor);
					const int height = static_cast<int>((views->height + divisor - 1) / divisor);
					if (_adaptiveBubble != material->get_warp_bubble()) {
						_adaptiveBubble = material->get_warp_bubble();
						_adaptiveReady = false;
						_entryReady = false;
						auto writer = matchedMaterial;
						writer.set_lens_pass(1, width, height, material->get_lens_tolerance());
						writer.set_blend_mode(ALPHA_BLEND_NONE);
						writer.set_depth_mode(ZBUFFER_TYPE_NONE);
						try {
							_adaptiveLensMap->write(*_viewport.activeFrame(), _viewport.transientUpload(),
								_viewport.transientDescriptors(), glClip, writer, type, *layout, first, count, buffer);
							_adaptiveReady = true;
						} catch (const HResultError& error) {
							if (error.code() != DXGI_ERROR_UNSUPPORTED && error.code() != E_OUTOFMEMORY) {
								throw;
							}
						}
						if (_adaptiveReady && _adaptiveEntryMap) {
							writer.set_lens_pass(3, static_cast<int>(views->width), static_cast<int>(views->height));
							try {
								_adaptiveEntryMap->write(*_viewport.activeFrame(), _viewport.transientUpload(),
									_viewport.transientDescriptors(), glClip, writer, type, *layout, first, count, buffer);
								_entryReady = true;
							} catch (const HResultError& error) {
								if (error.code() != DXGI_ERROR_UNSUPPORTED && error.code() != E_OUTOFMEMORY) {
									throw;
								}
							}
						}
					}
					if (_adaptiveReady) {
						const auto* entry = sharedEntry ? sharedEntry : (_entryReady ? _adaptiveEntryMap.get() : nullptr);
						auto resolve = matchedMaterial;
						resolve.set_lens_pass(entry ? 4 : 2, width, height, material->get_lens_tolerance());
						_directLens->draw(*_viewport.activeFrame(), _viewport.transientUpload(), _viewport.transientDescriptors(),
							*views, scissor, glClip, *snapshot, resolve, type, *layout, first, count, buffer,
							ENVMAP > 0 ? ENVMAP : -1, _adaptiveLensMap.get(), entry);
						return;
					}
				}
				_directLens->draw(*_viewport.activeFrame(), _viewport.transientUpload(), _viewport.transientDescriptors(),
					*views, scissor, glClip, *snapshot, matchedMaterial, type, *layout, first, count, buffer, ENVMAP > 0 ? ENVMAP : -1);
			} else if (!material->get_warp_bubble() && _ordinaryDistortion) {
				_ordinaryDistortion->draw(*_viewport.activeFrame(), _viewport.transientUpload(), _viewport.transientDescriptors(),
					*views, scissor, glClip, *snapshot, *material, type, *layout, first, count, buffer);
			} else {
				throw std::logic_error("This stock distortion draw is not enabled in the D3D12 private renderer");
			}
		};
	}
	if (_imgui) {
		_dispatch.gf_imgui_new_frame = [this] { _imgui->newFrame(); };
		_dispatch.gf_imgui_render_draw_data = [this] {
			if (_bitmapTarget || _phase == Phase::Scene || !acquire()) {
				return;
			}
			if (_phase == Phase::Ready) {
				beginComposition();
			}
			_imgui->draw(_viewport.activeComposition().value(), _viewport.synchronizationPoint());
		};
	}
	if (_particles) {
		_dispatch.gf_render_primitives_particle = [this](particle_material* material, primitive_type type, vertex_layout* layout,
			int first, int count, gr_buffer_handle buffer) {
			if (!count || _skipped) {
				return;
			}
			const std::array<int, 4> full{0, 0, _dispatch.max_w, _dispatch.max_h};
			if (!material || !layout || _phase != Phase::Scene || _bitmapTarget ||
				(_viewportRegion && *_viewportRegion != full) ||
				_primitives->stencilMode() != GR_STENCIL_NONE || !_primitives->colorWritesEnabled()) {
				throw std::logic_error("D3D12 soft particle draw requires a full active scene");
			}
			const auto views = _viewport.activeSceneGeometry().value();
			const auto entry = material->get_layer_filter() ? nativeEntryLayer(material->get_layer_map()) : std::nullopt;
			try {
				std::optional<EngineParticles::TemporalCoverage> coverage;
				if (_privateFsrRaster) {
					const auto blend = material->get_blend_mode();
					if (!_fsrModelDrawn || material->get_layer_filter() ||
						(blend != ALPHA_BLEND_ALPHA_BLEND_ALPHA && blend != ALPHA_BLEND_ADDITIVE)) {
						throw std::logic_error("Private temporal particles require a finished opaque model pass and supported unlayered blend");
					}
					coverage = EngineParticles::TemporalCoverage{_viewport.beginTemporalParticles(),
						_privateFsrRaster->jitterU, _privateFsrRaster->jitterV};
					_privateParticlePhase = true;
				}
				const auto sampled = _viewport.beginParticleDepth(!coverage && !gr_scene_depth_has_forward_hulls);
				try {
					_particles->draw(*_viewport.activeFrame(), _viewport.transientUpload(), _viewport.transientDescriptors(),
						views, clip(views.width, views.height),
						_options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL, _sceneTone.has_value(),
						sampled, *material, type, *layout, first, count, buffer, entry ? &*entry : nullptr,
						coverage ? &*coverage : nullptr);
				} catch (...) {
					_viewport.endParticleDepth();
					throw;
				}
				_viewport.endParticleDepth();
			} catch (...) {
				if (_privateFsrRaster) {
					const auto failure = std::current_exception();
					try { discardFrame(); } catch (...) {}
					std::rethrow_exception(failure);
				}
				throw;
			}
		};
	}
	_dispatch.gf_clear = [this] { clearColor(); };
	_dispatch.gf_clear_states = [this] {
		// Shared batching ends by resetting draw state. Cull, fill and
		// depth bias are already drawn from each D3D12 material's PSO.
		gr_zbuffering = gr_global_zbuffering = 1;
		gr_zbuffering_mode = GR_ZBUFF_READ;
		_alphaThreshold = 0;
		_primitives->resetOutputState();
		_primitives->uniforms().clearBindings();
		gr_matrix_on_frame();
	};
	_dispatch.gf_set_clear_color = [this](int red, int green, int blue) {
		auto& color = _dispatch.current_clear_color;
		color.red = static_cast<ubyte>(std::clamp(red, 0, 255));
		color.green = static_cast<ubyte>(std::clamp(green, 0, 255));
		color.blue = static_cast<ubyte>(std::clamp(blue, 0, 255));
		color.alpha = 255;
	};
	_dispatch.gf_zbuffer_clear = [this](int enable) { clearDepth(enable); };
	_dispatch.gf_stencil_clear = [this] {
		if (_msaaDeferredPending) {
			throw std::logic_error("Private DX12 MSAA does not resolve world stencil clears");
		}
		if (!acquire()) {
			return;
		}
		D3D12_CPU_DESCRIPTOR_HANDLE depth{};
		if (_bitmapTarget) {
			depth = _bitmapTarget->dsv;
		} else if (_phase == Phase::Scene) {
			depth = _viewport.activeSceneGeometry()->depth;
		} else if (_phase == Phase::Composition) {
			depth = _viewport.useCompositionDepth();
		} else {
			_clearStencil = true;
			return;
		}
		if (depth.ptr) {
			_viewport.activeFrame()->commands->ClearDepthStencilView(depth, D3D12_CLEAR_FLAG_STENCIL, 1, 0, 0, nullptr);
		}
	};
	_dispatch.gf_zbuffer_get = [] { return gr_global_zbuffering ? gr_zbuffering_mode : GR_ZBUFF_NONE; };
	_dispatch.gf_zbuffer_set = [](int mode) {
		const int previous = gr_zbuffering_mode;
		gr_zbuffering_mode = mode;
		gr_zbuffering = mode != GR_ZBUFF_NONE;
		return previous;
	};
	_dispatch.gf_alpha_mask_set = [this](int enable, float threshold) {
		_alphaThreshold = enable ? threshold : 0.0f;
		return enable; // same deprecated-mode return contract as GL and Vulkan
	};
	_dispatch.gf_set_viewport = [this](int x, int y, int width, int height) {
		_viewportRegion = {x, y, width, height};
	};
}

void EngineFrameBridge::setupFrame() const
{
	// gr_flip() calls this after submitting the previous frame. Acquisition
	// stays lazy, so a clear before scene begin cannot force menu composition.
	if (_phase != Phase::Idle) {
		throw std::logic_error("D3D12 next-frame setup requires a completed or discarded frame");
	}
}

void EngineFrameBridge::installDeferred()
{
	// Native projected decals do not imply general instancing/independent blend.
	_dispatch.gf_projected_decals_capable = [this] {
		return _decals && !_msaaDeferredPending && _options.stockSceneDeferredLights && light_deferred_enabled() &&
			(_phase != Phase::Scene || sceneHasDeferredEncoding());
	};
	_dispatch.gf_start_decal_pass = [this] {
		if (_privateFsrRaster && privateStockFsrMission()) {
			throw std::logic_error("Private temporal DX12 G-buffer does not support active projected decals");
		}
		if (_msaaDeferredPending || !_deferredGeometry || _drawingDecals || _phase != Phase::Scene || _bitmapTarget) {
			throw std::logic_error("D3D12 projected decals require active single-sample or resolved G-buffer geometry");
		}
		if (!_skipped) {
			_viewport.beginDecals();
		}
		_drawingDecals = true;
	};
	_dispatch.gf_stop_decal_pass = [this] {
		if (!_drawingDecals) {
			throw std::logic_error("D3D12 projected decals have no open pass");
		}
		if (!_skipped) {
			_viewport.endDecals();
		}
		_drawingDecals = false;
	};
	_dispatch.gf_render_decals = [this](decal_material* material, primitive_type type, vertex_layout* layout,
		int indices, const indexed_vertex_source& source, const gr_buffer_handle& instances, int count) {
		if (_skipped || !count) {
			return;
		}
		const std::array<int, 4> full{0, 0, _dispatch.max_w, _dispatch.max_h};
		if (!_drawingDecals || !material || !layout || (_viewportRegion && *_viewportRegion != full)) {
			throw std::logic_error("D3D12 projected decals require the full native G-buffer");
		}
		const auto views = _viewport.decalViews();
		_decals->draw(*_viewport.activeFrame(), _viewport.transientUpload(), _viewport.transientDescriptors(),
			views, clip(views.width, views.height), _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL,
			*material, type, *layout, indices, source, instances, count);
	};
	const auto stockDeferredDisabled = [this] {
		return _options.stockSceneDeferredLights &&
			(!light_deferred_enabled() || (!_skipped && !sceneHasDeferredEncoding()));
	};
	_dispatch.gf_deferred_lighting_begin = [this, stockDeferredDisabled](bool clearNonColor) {
		if (_shadowWriting || _shadowViewState) {
			throw std::logic_error("Cannot begin deferred geometry during the native shadow caster scope");
		}
		if (stockDeferredDisabled()) {
			return;
		}
		if (_phase != Phase::Scene || _bitmapTarget || (!_skipped && !sceneHasDeferredEncoding()) ||
			_deferredGeometry || _deferredLightViews || (_privateFsrRaster &&
				(!privateStockFsrMission() || !_options.privateFsr->stockDeferred || _fsrDeferredResolved ||
					_viewport.cockpitDepthActive()))) {
			throw std::logic_error("D3D12 private deferred geometry requires a fresh stock scene");
		}
		if (!_skipped) {
			// Sun lights exist now (the stock stars were already queued).
			// Capture caster space once with the normal world camera; the
			// later cockpit G-buffer is intentionally camera-local.
			if (_directionalRayShadows && !_preparedRayCasters.has_value() && Lighting_mode == lighting_mode::NORMAL) {
				_preparedRayCasters = _directionalRayShadows->prepareCasters();
			}
			// Cockpit uses its existing single-sample depth scope after
			// the world is resolved. No-post/override world paths also
			// stay on their original single-sample encoding.
			if (_stockMsaa && _sceneTone && !_viewport.cockpitDepthActive()) {
				if (openxr_enabled() || _primitives->stencilMode() != GR_STENCIL_NONE) {
					throw std::logic_error("Private DX12 MSAA world pass needs mono raster without stencil");
				}
				_viewport.beginMsaaDeferredGeometry(*_stockMsaa);
				_msaaDeferredPending = true;
			} else {
				_viewport.beginDeferredGeometry(clearNonColor);
			}
		}
		_deferredGeometry = true;
		Deferred_lighting = true; // Stock model setup reads this while packing material uniforms.
	};
	_dispatch.gf_deferred_lighting_msaa = [this, stockDeferredDisabled] {
		if (!_deferredGeometry && stockDeferredDisabled()) {
			return;
		}
		if (!_deferredGeometry || Cmdline_msaa_enabled > 0) {
			throw std::logic_error("D3D12 deferred resolve requires its active G-buffer and no normal MSAA selection");
		}
		if (_msaaDeferredPending) {
			_viewport.resolveMsaaDeferredGeometry(*_stockMsaa, g3_get_hfov(Proj_fov));
			_msaaDeferredPending = false;
		}
	};
	_dispatch.gf_deferred_lighting_end = [this, stockDeferredDisabled] {
		if (!_deferredGeometry && stockDeferredDisabled()) {
			return;
		}
		if (!_deferredGeometry || _msaaDeferredPending) {
			throw std::logic_error("DX12 deferred lighting requires an active G-buffer resolved before the end callback");
		}
		if (!_skipped) {
			_deferredLightViews = _viewport.beginDeferredLighting();
		}
		_deferredGeometry = false;
		Deferred_lighting = false;
	};
	_dispatch.gf_deferred_lighting_finish = [this, stockDeferredDisabled] {
		if (_skipped || (!_deferredLightViews && stockDeferredDisabled())) {
			return;
		}
		if (!_deferredLightViews) {
			throw std::logic_error("D3D12 private deferred lighting has no G-buffer inputs");
		}
		if (_options.stockSceneDeferredLights) {
			if (_privateFsrRaster && (!stockDeferredHasOnlyDirectionalLights() || _fogOverride ||
				The_mission.flags[Mission::Mission_Flags::Fullneb] ||
				(The_mission.volumetrics && The_mission.volumetrics->get_enabled()))) {
				throw std::logic_error("Private temporal DX12 G-buffer requires ambient/directional without fog");
			}
			auto& bitmaps = _primitives->bitmaps();
			auto& upload = _viewport.transientUpload();
			const auto& frame = *_viewport.activeFrame();
			std::optional<DeferredEnvironment> environment;
			if (_deferredEnvironmentAmbient && _dispatch.environment_irrmap_disabled_source != ENVMAP &&
				bitmaps.hasIrradiance(ENVMAP, _dispatch.irrmap_render_target, upload)) {
				const auto& reflection = bitmaps.resolveCube(ENVMAP, frame, upload);
				const auto& irr = bitmaps.resolveCube(_dispatch.irrmap_render_target, frame, upload);
				environment.emplace(DeferredEnvironment{{reflection.resource(), reflection.describeCube()},
					{irr.resource(), irr.describeCube()}, gr_env_texture_matrix});
			}
			std::optional<DeferredDirectionalShadow> shadow;
			if (!_options.privateDirectionalRayVisibility && _options.stockDeferredDirectionalCsm && Shadow_quality != ShadowQuality::Disabled &&
				stockDeferredHasDirectionalLight()) {
				const auto depth = stockShadowDepth();
				if (!depth || shadows_use_raytracing()) {
					throw std::logic_error("D3D12 directional CSM requires the current raster cascade lease");
				}
				shadow_cascade_params_bind_deferred();
				const auto bytes = DeferredDirectionalShadow::stockParameterBytes(depth->view.Texture2DArray.ArraySize);
				const auto payload = _primitives->uniforms().constants(uniform_block_type::ShadowCascadeParams, upload, bytes);
				graphics::deferred_global_data global{};
				shadows_fill_deferred_global_data(global);
				shadow = DeferredDirectionalShadow::fromStock(*depth, global.inv_view_matrix, payload.cpu, bytes, true);
			}
			std::function<void()> directionalOverride;
			if (_options.privateDirectionalRayVisibility) {
				directionalOverride = [this] {
					if (!_preparedRayCasters) {
						throw std::logic_error("DX12 private directional ray shadows require the current world caster preparation before cockpit lighting");
					}
					_directionalRayShadows->drawDirectional(*_preparedRayCasters, *_deferredDirectional,
						*_deferredLightViews, gr_view_matrix, gr_near_plane);
				};
			}
			PrivatePointDraw pointOverride;
			if (_options.privatePointRayVisibility) {
				if (!_preparedRayCasters) {
					throw std::logic_error("DX12 private point ray shadows require the current world caster preparation");
				}
				pointOverride = _directionalRayShadows->pointOverride(*_preparedRayCasters, *_deferredPoint, *_deferredLightViews,
					gr_view_matrix, gr_near_plane, _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL);
			}
			std::optional<SceneTargets::SampledColor> ambientOcclusion;
			if (_options.privateRayAmbient) {
				if (!_preparedRayCasters) {
					throw std::logic_error("DX12 private ambient occlusion requires the current world caster preparation");
				}
				ambientOcclusion = _directionalRayShadows->ambientOcclusion(*_preparedRayCasters, *_deferredLightViews,
					gr_view_matrix, gr_near_plane);
			}
			drawStockDeferredLights(frame.commands, _viewport.transientDescriptors(),
				upload, *_deferredLightViews, environment ? *_deferredEnvironmentAmbient : *_deferredAmbient,
				*_deferredDirectional, *_deferredPoint, gr_view_matrix, gr_projection_matrix, gr_near_plane,
				_options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL,
				environment ? &*environment : nullptr, shadow ? &*shadow : nullptr, directionalOverride, pointOverride,
				ambientOcclusion ? &*ambientOcclusion : nullptr);
			finishDeferredScene();
			if (_privateFsrRaster) {
				_fsrDeferredResolved = true;
				_fsrModelDrawn = _fsrDeferredModelDrawn;
			}
			_deferredLightViews.reset();
			return;
		}
		_deferredAmbient->draw(_viewport.activeFrame()->commands, _viewport.transientDescriptors(),
			_viewport.transientUpload(), *_deferredLightViews, *_options.deferredAmbient, gr_near_plane);
		if (_deferredDirectional) {
			for (const auto& light : _options.deferredDirectionalLights()) {
				_deferredDirectional->draw(_viewport.activeFrame()->commands, _viewport.transientDescriptors(),
					_viewport.transientUpload(), *_deferredLightViews, light.diffuse, light.viewDirectionToLight, gr_near_plane);
			}
		}
		if (_deferredPoint && _options.deferredPointLights) {
			for (const auto& light : _options.deferredPointLights()) {
				const graphics::matrix_uniforms matrices{light.modelView, light.projection};
				_deferredPoint->draw(_viewport.activeFrame()->commands, _viewport.transientDescriptors(),
					_viewport.transientUpload(), *_deferredLightViews, matrices, light.diffuse, light.radius,
					light.sourceRadius, gr_near_plane, _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL);
			}
		}
		if (_deferredPoint && _options.deferredConeLights) {
			for (const auto& light : _options.deferredConeLights()) {
				const auto& volume = light.volume;
				const graphics::matrix_uniforms matrices{volume.modelView, volume.projection};
				_deferredPoint->drawCone(_viewport.activeFrame()->commands, _viewport.transientDescriptors(),
					_viewport.transientUpload(), *_deferredLightViews, matrices, volume.diffuse, volume.radius,
					light.direction, light.outerAngle, light.innerAngle, light.dual, gr_near_plane,
					_options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL);
			}
		}
		if (_deferredPoint && _options.deferredTubeLights) {
			for (const auto& light : _options.deferredTubeLights()) {
				const auto& volume = light.volume;
				const graphics::matrix_uniforms matrices{volume.modelView, volume.projection};
				_deferredPoint->drawTube(_viewport.activeFrame()->commands, _viewport.transientDescriptors(),
					_viewport.transientUpload(), *_deferredLightViews, matrices, volume.diffuse, volume.radius,
					volume.sourceRadius, light.segmentLength, gr_near_plane,
					_options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL);
			}
		}
		finishDeferredScene();
		_deferredLightViews.reset();
	};
	auto forward = _dispatch.gf_render_model;
	_dispatch.gf_render_model = [this, forward = std::move(forward)](model_material* material,
		indexed_vertex_source* source, vertex_buffer* mesh, std::size_t group) {
		if (!_deferredGeometry) {
			forward(material, source, mesh, group);
			return;
		}
		if (_skipped) {
			return;
		}
		if (!material || !source || !mesh || !_primitives->colorWritesEnabled() ||
			_primitives->stencilMode() != GR_STENCIL_NONE) {
			throw std::invalid_argument("Unsupported D3D12 private G-buffer model state");
		}
		const auto views = _viewport.deferredGeometryViews();
		if (views.motion.ptr && material->get_velocity_output() &&
			_motionCaptureSerial == gr_scene_camera_capture_serial()) {
			throw std::logic_error("DX12 deferred velocity requires the current scene camera capture");
		}
		const auto vp = drawViewport(views.width, views.height);
		const auto area = clip(views.width, views.height);
		if (vp && nonempty(area)) {
			auto temporal = _privateFsrRaster;
			if (temporal) {
				if (gr_scene_camera_capture_serial() - _motionCaptureSerial != 1) {
					throw std::logic_error("Private temporal DX12 G-buffer requires one captured world camera");
				}
				matrix4 current, previous;
				float captured[4];
				gr_get_velocity_camera(&current, &previous, captured);
				constexpr float full[]{0, 0, 1, 1};
				if (!std::equal(std::begin(captured), std::end(captured), std::begin(full))) {
					throw std::logic_error("Private temporal DX12 G-buffer camera must match the full physical viewport");
				}
				std::copy(std::begin(current.a1d), std::end(current.a1d), temporal->capturedWorldClip.begin());
				temporal->acceptedWorldClip = _modelMotionHistory.acceptedViewProjection();
				temporal->wroteModel = &_fsrDeferredModelDrawn;
			}
			_deferredModels->draw(*_viewport.activeFrame(), _viewport.transientUpload(), _viewport.transientDescriptors(),
				views, *vp, area, _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL,
				_options.modelFrontCounterClockwise, *material, *source, *mesh, group,
				_options.stockDeferredDirectionalCsm || _options.privateDirectionalRayVisibility.has_value(),
				temporal ? &*temporal : nullptr);
		}
	};
}

UINT EngineFrameBridge::deferredSamplesForValidation()
{
	return _deferredGeometry && !_skipped ? _viewport.deferredGeometryViews().samples : 0;
}

void EngineFrameBridge::finishDeferredScene()
{
	if (_fogOverride) {
		_viewport.finishDeferredLighting();
		return;
	}
	using Fog = graphics::generic_data::fog_data;
	static_assert(sizeof(Fog) == 48 && offsetof(Fog, clip_dist) == 32);
	std::optional<Fog> fog;
	if (The_mission.flags[Mission::Mission_Flags::Fullneb] && Neb2_render_mode != NEB2_RENDER_NONE) {
		fog.emplace();
		neb2_get_adjusted_fog_values(&fog->fog_start, &fog->fog_density);
		unsigned char red = 0, green = 0, blue = 0;
		neb2_get_fog_color(&red, &green, &blue);
		fog->fog_color.xyz.x = red / 255.0f;
		fog->fog_color.xyz.y = green / 255.0f;
		fog->fog_color.xyz.z = blue / 255.0f;
		fog->zNear = Min_draw_distance;
		fog->zFar = Max_draw_distance;
		fog->clip_dist = Neb2_fog_clip_distance;
		fog->clip_inf_dist = Neb2_fog_skybox_clip_distance;
		if (!_deferredFog) {
			const auto pair = requireShader(StockShader::DeferredSceneFog);
			_deferredFog = std::make_unique<FullscreenPass>(_viewport.device().gpu.Get(),
				SceneTargets::colorFormat(SceneTargets::Color::Scene), sizeof(Fog), pair.vertex, pair.pixel,
				D3D12_SRV_DIMENSION_TEXTURE2D, false, true);
		}
	}
	const auto* fogPass = fog ? _deferredFog.get() : nullptr;
	const auto* fogData = fog ? &*fog : nullptr;
	if (!The_mission.volumetrics || !The_mission.volumetrics->get_enabled()) {
		_viewport.finishDeferredLighting(fogPass, fogData);
		return;
	}
	const auto& nebula = *The_mission.volumetrics;
	if (!_volumetrics || !nebula.isVolumeBitmapValid()) {
		throw std::logic_error("DX12 volumetric fog requires the private stock option and initialized 3D bitmaps");
	}
	const auto* frame = _viewport.activeFrame();
	auto& upload = _viewport.transientUpload();
	auto& bitmaps = _primitives->bitmaps();
	const auto densityImage = bitmaps.resolveVolume(nebula.getVolumeBitmapHandle(), *frame, upload);
	const SceneTargets::SampledColor density{densityImage.image, densityImage.view};
	std::optional<SceneTargets::SampledColor> noise;
	if (nebula.getNoiseActive()) {
		const auto noiseImage = bitmaps.resolveVolume(nebula.getNoiseVolumeBitmapHandle(), *frame, upload);
		noise.emplace(SceneTargets::SampledColor{noiseImage.image, noiseImage.view});
	}
	const auto data = EngineVolumetrics::stockData(nebula);
	_viewport.finishDeferredLighting(fogPass, fogData, [&](const SceneTargets::VolumetricViews& target) {
		_volumetrics->draw(*frame, upload, _viewport.transientDescriptors(), target, density, noise ? &*noise : nullptr,
			nebula.getEdgeSmoothing(), data, *_copy);
	});
}

bool EngineFrameBridge::acquire()
{
	if (_phase == Phase::Idle) {
		_primitives->bitmaps().flushPreloadBeforeRender();
		SwapChain::Recording recording{};
		_skipped = !_viewport.beginFrame(recording);
		if (!_skipped && _options.hdrOutputChanged) {
			_options.hdrOutputChanged(_viewport.hdr10Active());
		}
		if (!_skipped && _debugGroups) {
			_debugGroups->startList(recording.commands);
		}
		_phase = Phase::Ready;
	}
	return !_skipped;
}

bool EngineFrameBridge::privateStockFsrDrawableNeedsNative() const noexcept
{
	if (!privateStockFsrMission() || !_options.modelMotion) {
		return false;
	}
	const auto extent = _viewport.drawableExtent();
	// No drawable is a normal skipped frame. A drawable whose dimensions
	// cannot be split exactly should use the pre-raster native route.
	return extent && !chooseSceneExtent(*extent, _options.modelMotion->sceneScale);
}

void EngineFrameBridge::authorizePrivateStockFsrScene(PrivateStockFsrPlan plan)
{
	if (!privateStockFsrMission() || _phase == Phase::Scene || _phase == Phase::Composition ||
		_bitmapTarget || _privateStockScenePlan) {
		throw std::logic_error("Private stock DX12 FSR authorization belongs before exactly one world scene");
	}
	const bool native = plan == PrivateStockFsrPlan::SpatialNative && _options.privateFsr->stockNativeFallback;
	if ((!native && plan != PrivateStockFsrPlan::TemporalScaled) ||
		!batching_private_temporal_queue_empty() || !privateStockFsrPostCompatible()) {
		throw std::logic_error("This stock mission frame is outside the private DX12 FSR scene subset");
	}
	_privateStockScenePlan = plan;
}

void EngineFrameBridge::beginScene(bool clear)
{
	if (privateStockFsrMission()) {
		const auto plan = std::exchange(_privateStockScenePlan, std::nullopt);
		if (!plan) {
			throw std::logic_error("Private stock DX12 FSR requires positive pre-raster mission authorization");
		}
		_privateStockSpatialScene = *plan == PrivateStockFsrPlan::SpatialNative;
		if (_privateStockSpatialScene) {
			// The old SDK life is held by its accepted upload ticket, not
			// by this owner. Reentry must never reuse temporal camera/poses.
			_privateFsr.reset();
			_modelMotionHistory.reset();
			_modelObjectHistory.reset();
		}
	}
	if (_options.modelMotion && openxr_enabled()) {
		throw std::logic_error("The native model-motion diagnostic is mono-only");
	}
	const bool drawable = acquire();
	if (_phase != Phase::Ready || _bitmapTarget || _shadowWriting) {
		throw std::logic_error("D3D12 scene start follows rendering already routed in this frame");
	}
	// Like stock GL, disabling post-processing does not disable stock
	// scene lighting. Keep its SDR color encoding all the way to the copy.
	// An explicit per-scene override retains the existing forward route.
	_stockSdrDeferredScene = _options.stockSceneDeferredLights &&
		!Gr_post_processing_enabled && !PostProcessing_override;
	if (drawable) {
		const bool stockPostAllowed = !_options.stockSceneDeferredLights ||
			(Gr_post_processing_enabled && !PostProcessing_override);
		_sceneTone = stockPostAllowed && _options.toneMapping ? _options.toneMapping() : std::nullopt;
		_sceneAA = stockPostAllowed && _options.antiAliasing ? _options.antiAliasing() : AntiAliasMode::None;
		if (_options.privateFsr && !_privateStockSpatialScene) {
			try {
				beginPrivateFsrRaster(clear);
			} catch (...) {
				const auto failure = std::current_exception();
				try { discardFrame(); } catch (...) {}
				std::rethrow_exception(failure);
			}
		}
		if (_ordinaryDistortion && Gr_framebuffer_effects.any_set()) {
			_ordinaryDistortion->advanceNoise(flFrametime);
		}
		try {
			if (_privateStockSpatialScene) {
				_viewport.selectNativeScene();
			}
			_viewport.beginScene(clear, _options.modelMotion && !_privateStockSpatialScene);
		} catch (...) {
			if (_options.privateFsr) {
				const auto failure = std::current_exception();
				try { discardFrame(); } catch (...) {}
				std::rethrow_exception(failure);
			}
			throw;
		}
		if (_privateStockSpatialScene) {
			_previousMotionCapture = Gr_motion_vectors_active;
			Gr_motion_vectors_active = false;
		}
		if (_options.modelMotion && !_privateFsrLensBypass && !_privateStockSpatialScene) {
			_motionSceneTicket = _viewport.transientUpload().ticket();
			_motionCaptureSerial = gr_scene_camera_capture_serial();
			_previousMotionCapture = Gr_motion_vectors_active;
			Gr_motion_vectors_active = true;
		}
		// Shared model setup reads this flag when it chooses the shader
		// material and packs its uniforms. It is scene-local, never a
		// declaration that this SDR output uses an HDR monitor swap chain.
		_previousSceneHdr = High_dynamic_range;
		High_dynamic_range = _sceneTone.has_value();
	}
	_phase = Phase::Scene;
	if (drawable) {
		const auto views = _viewport.activeSceneGeometry().value();
		flushClears(*_viewport.activeFrame(), views.color);
		if (!clear) {
			flushDepthClears(views.depth);
			if (_clearStencil) {
				_viewport.activeFrame()->commands->ClearDepthStencilView(views.depth, D3D12_CLEAR_FLAG_STENCIL, 1, 0, 0, nullptr);
			}
		}
	}
	_depthClears.clear();
	_clearStencil = false;
}

void EngineFrameBridge::endScene()
{
	if (_phase != Phase::Scene || _bitmapTarget || _shadowWriting || _shadowViewState) {
		throw std::logic_error("D3D12 scene end requires a corresponding scene start");
	}
	if (_previousSceneHdr) {
		High_dynamic_range = *_previousSceneHdr;
		_previousSceneHdr.reset();
	}
	std::optional<TemporalUpscaler::SampledOutput> fsrOutput;
	if (!_skipped) {
		try {
			if (privateStockFsrMission() && ((!_privateStockSpatialScene && !batching_private_temporal_queue_empty()) ||
				!privateStockFsrPostCompatible())) {
				throw std::logic_error("Private stock DX12 FSR ended with unsupported world batches or post settings");
			}
			_viewport.endScene();
			restoreModelMotionCapture();
			if (_options.modelMotion && !_privateFsrLensBypass && !_privateStockSpatialScene) {
				recordModelMotionDiagnostic();
			}
			if (_options.privateFsr && !_privateFsrLensBypass && !_privateStockSpatialScene) {
				fsrOutput = recordPrivateFsr();
			}
			applySceneBloom();
		} catch (...) {
			if (_options.privateFsr) {
				const auto failure = std::current_exception();
				try { discardFrame(); } catch (...) {}
				std::rethrow_exception(failure);
			}
			throw;
		}
	}
	_phase = Phase::Ready;
	if (fsrOutput) {
		try {
			beginComposition();
			const auto target = _viewport.activeComposition().value();
			_tone->draw(target.commands, _viewport.transientDescriptors(), _viewport.transientUpload(),
				{target.color, target.rtv, target.width, target.height}, {fsrOutput->image, fsrOutput->view}, &*_sceneTone);
		} catch (...) {
			const auto failure = std::current_exception();
			try { discardFrame(); } catch (...) {}
			std::rethrow_exception(failure);
		}
		return;
	}
	beginComposition();
	if (!_skipped) {
		if (_sceneTone) {
			_viewport.compositeScene(*_tone, &*_sceneTone);
		} else {
			_viewport.compositeScene(*_copy, nullptr);
		}
		if (_options.privateSmaa) {
			try {
				applySceneSmaa();
			} catch (...) {
				const auto failure = std::current_exception();
				try { discardFrame(); } catch (...) {}
				std::rethrow_exception(failure);
			}
		} else {
			applySceneFxaa();
		}
		applySceneLightshafts();
		applySceneTableEffects();
	}
}

void EngineFrameBridge::recordModelMotionDiagnostic()
{
	const auto captures = gr_scene_camera_capture_serial() - _motionCaptureSerial;
	if (_privateFsrRaster && captures != 1) {
		throw std::logic_error("Private DX12 temporal scene requires exactly one fresh world camera capture");
	}
	if (!captures) {
		throw std::logic_error("DX12 model-motion diagnostic requires a new world camera capture in this scene");
	}
	const auto& frame = *_viewport.activeFrame();
	const auto render = _viewport.sceneExtent();
	const std::array<UINT, 2> extent{render.width, render.height};
	const bool cut = gr_consume_temporal_reset() || extent != _motionExtent ||
		(_privateFsrRaster && _modelObjectHistory.needsReset());
	_motionExtent = extent;
	TemporalMotionHistory::Camera camera{};
	matrix4 current, previous;
	gr_get_velocity_camera(&current, &previous, camera.viewport.data());
	std::copy(std::begin(current.a1d), std::end(current.a1d), camera.viewProjection.begin());
	if (_options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL) {
		camera.viewProjection = temporalD3dClipFromGl(camera.viewProjection);
	}
	if (_privateFsrRaster && privateStockFsrMission()) {
		if (_pendingStaticSky != stars_private_temporal_bitmap_revision()) {
			throw std::logic_error("The static stock sky changed after private FSR raster began");
		}
		if (_pendingStaticSky) {
			matrix4 sky{};
			gr_get_scene_sky_projection(&sky);
			TemporalMatrix skyProjection{};
			std::copy(std::begin(sky.a1d), std::end(sky.a1d), skyProjection.begin());
			camera.skyViewProjection = _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL ?
				temporalD3dClipFromGl(skyProjection) : skyProjection;
		}
	}
	camera.worldNear = Min_draw_distance;
	camera.cockpitNear = Min_draw_distance_cockpit;
	camera.farPlane = Max_draw_distance;
	// Motion clips remain unjittered. For the strict FSR subset the model
	// draw applied this offset only to the separate raster projection copy.
	if (_privateFsrRaster) {
		camera.jitterUv = {_privateFsrRaster->jitterU, _privateFsrRaster->jitterV};
	}
	if (!_modelMotionHistory.begin(camera, cut)) {
		throw std::logic_error("DX12 model-motion diagnostic requires an actual captured world camera");
	}
	if (_options.modelMotion->record) {
		_options.modelMotion->record(frame, _viewport.transientUpload(), _viewport.transientDescriptors(),
			_viewport.finishedMotionInputs(), _modelMotionHistory.constants(), _sceneTone.has_value());
	}
}

bool EngineFrameBridge::privateStockFsrPostCompatible() const
{
	return Gr_post_processing_enabled && !PostProcessing_override && Gr_fsr_mode == FsrMode::Off &&
		light_deferred_enabled() == _options.privateFsr->stockDeferred &&
		Shadow_quality == ShadowQuality::Disabled && Cmdline_msaa_enabled == 0 && gr_bloom_intensity() == 0 &&
		_tableEffects && !_tableEffects->activePayload() && !_tableEffects->activeLightshafts();
}

#ifdef FSO_D3D12_FSR_ADAPTER
static constexpr bool fullPrivateFsrClear(D3D12_RECT area, UINT width, UINT height) noexcept
{
	return area.left == 0 && area.top == 0 && area.right == static_cast<LONG>(width) &&
		area.bottom == static_cast<LONG>(height);
}

static constexpr bool neutralPrivateFsrClear(const std::array<float, 4>& color, LogicalSceneClip logical) noexcept
{
	return color[0] == 0.0f && color[1] == 0.0f && color[2] == 0.0f && color[3] == 1.0f &&
		logical.x == 0 && logical.y == 0 && logical.logicalWidth > 0 && logical.logicalHeight > 0 &&
		logical.width == logical.logicalWidth && logical.height == logical.logicalHeight;
}

static_assert(fullPrivateFsrClear({0, 0, 1280, 720}, 1280, 720));
static_assert(!fullPrivateFsrClear({0, 0, 1279, 720}, 1280, 720));
static_assert(neutralPrivateFsrClear({0, 0, 0, 1}, {0, 0, 1280, 720, 1280, 720}));
static_assert(!neutralPrivateFsrClear({0, 0.25f, 0, 1}, {0, 0, 1280, 720, 1280, 720}));
static_assert(!neutralPrivateFsrClear({0, 0, 0, 1}, {1, 0, 1280, 720, 1280, 720}));
#endif

void EngineFrameBridge::beginPrivateFsrRaster(bool clear)
{
#ifdef FSO_D3D12_FSR_ADAPTER
	const auto& frame = *_viewport.activeFrame();
	const auto extent = _viewport.sceneExtent();
	const bool stock = privateStockFsrMission();
	const bool stockColor = _clears.empty() || (_clears.size() == 1 &&
		fullPrivateFsrClear(_clears.front().area, frame.width, frame.height) &&
		neutralPrivateFsrClear(_clears.front().color, _clears.front().logical));
	// g3_start_frame queues the first clear when game_zbuffer is enabled
	// (the stock default); game_render_frame then always queues the second.
	const bool stockDepth = !_depthClears.empty() && _depthClears.size() <= 2 && !_clearStencil &&
		std::all_of(_depthClears.begin(), _depthClears.end(), [&](const DepthClear& request) {
			return fullPrivateFsrClear(request.drawableArea, frame.width, frame.height);
		});
	if (!clear || !_sceneTone || !Gr_post_processing_enabled || PostProcessing_override ||
		!std::holds_alternative<float>(Proj_fov) ||
		(stock ? !stockColor || !stockDepth || !privateStockFsrPostCompatible() : !_clears.empty())) {
		throw std::logic_error("Private DX12 FSR requires an uninterrupted perspective HDR scene and neutral full-view clears");
	}
	if (stock) {
		// game_do_full_frame may queue a black color clear (DETAIL_FLAG_CLEAR)
		// and the two stock depth callsites may queue identical full clears.
		// SceneTargets begin(clear=true) clears color/depth on the scaled
		// target once. Do not replay those clears on a different target.
		_clears.clear();
		_depthClears.clear();
	}
	_pendingStaticSky = stock ? stars_private_temporal_bitmap_revision() : std::nullopt;
	if (_pendingStaticSky != _acceptedStaticSky) {
		// An authored background replacement is a cut before SDK
		// jitter, never a promise of continuity from the last submit.
		_privateFsr.reset();
		_modelMotionHistory.reset();
		_modelObjectHistory.reset();
	}
	const auto& declaredLens = _options.privateFsr->directLensExpected;
	if (declaredLens && declaredLens()) {
		// No reactive mask can reconstruct correspondence through this
		// color-only optical warp. Render it unjittered and present spatially.
		// In-flight SDK resources remain retained by their submitted slots.
		_privateFsr.reset();
		_modelMotionHistory.reset();
		_modelObjectHistory.reset();
		_privateFsrLensBypass = true;
		return;
	}
	if (!_privateMotionResolve) {
		_privateMotionResolve = std::make_shared<TemporalMotionResolve>(_viewport.device().gpu.Get(),
			_options.privateFsr->motionResolve);
	}
	const bool replacement = !_privateFsr || extent.width != _fsrExtent.width || extent.height != _fsrExtent.height ||
		frame.width != _fsrOutputExtent.width || frame.height != _fsrOutputExtent.height;
	if (replacement) {
		_privateFsr = std::make_shared<TemporalUpscaler>(_viewport, _options.privateFsr->runtimeDirectory,
			TemporalUpscaler::Extent{extent.width, extent.height}, TemporalUpscaler::Extent{frame.width, frame.height});
		_fsrExtent = extent;
		_fsrOutputExtent = {frame.width, frame.height};
		_modelMotionHistory.reset();
		_modelObjectHistory.reset();
	}
	const auto jitter = _privateFsr->beginFrame(replacement);
	_modelObjectHistory.begin();
	_fsrModelDrawn = _fsrDeferredModelDrawn = _fsrDeferredResolved = false;
	_privateFsrRaster = EngineForwardModels::Frame::TemporalRaster{jitter.x / extent.width, jitter.y / extent.height,
		jitter.lodBias, &_fsrModelDrawn, {}, nullptr, &_modelObjectHistory,
		_options.privateFsr->observeModelPose ? &_options.privateFsr->observeModelPose : nullptr,
		_options.privateFsr->observeBatchRow ? &_options.privateFsr->observeBatchRow : nullptr};
#else
	(void)clear;
	throw std::logic_error("Private DX12 FSR SDK adapter unavailable");
#endif
}

std::optional<TemporalUpscaler::SampledOutput> EngineFrameBridge::recordPrivateFsr()
{
#ifdef FSO_D3D12_FSR_ADAPTER
	if (!_privateFsr || !_privateFsrRaster || !_fsrModelDrawn || !_sceneTone ||
		(_options.privateFsr->stockDeferred && (!_fsrDeferredResolved || !_fsrDeferredModelDrawn)) ||
		!std::holds_alternative<float>(Proj_fov)) {
		throw std::logic_error("Private DX12 FSR requires at least one real authored model in this HDR scene");
	}
	const TemporalUpscaler::SceneParameters info{flRealframetime * 1000.0f, std::get<float>(Proj_fov),
		1.0f, true, true, true};
	return _privateFsr->recordScene(*_privateMotionResolve, _modelMotionHistory.constants(), info);
#else
	throw std::logic_error("Private DX12 FSR SDK adapter unavailable");
#endif
}

void EngineFrameBridge::restoreModelMotionCapture() noexcept
{
	if (_previousMotionCapture) {
		Gr_motion_vectors_active = *_previousMotionCapture;
		_previousMotionCapture.reset();
	}
}

void EngineFrameBridge::settleModelMotion() noexcept
{
	bool accepted = _motionSceneTicket && _motionSceneTicket->state == FrameUpload::SubmissionState::Submitted;
#ifdef FSO_D3D12_FSR_ADAPTER
	if (_privateFsrRaster) {
		try {
			// Settle the SDK even when the scene ticket was rejected, but
			// neither ticket alone can advance the paired temporal histories.
			const bool dispatchAccepted = _privateFsr && _privateFsr->finishFrame();
			accepted = accepted && dispatchAccepted;
			if (accepted && privateStockFsrMission() && !_privateStockFsrSubmissionLogged) {
				_privateStockFsrSubmissionLogged = true;
				mprintf(("DX12 private stock mission FSR: authored scene and SDK dispatch submitted\n"));
			}
		} catch (...) {
			accepted = false;
		}
		if (!accepted) {
			_privateFsr.reset();
		}
		_privateFsrRaster.reset();
		_modelObjectHistory.finish(accepted);
		_acceptedStaticSky = accepted ? _pendingStaticSky : std::nullopt;
	} else if (privateStockFsrMission()) {
		// Native or skipped (e.g. minimized) frames are not temporal
		// samples. The next acquisition starts a new SDK/object history.
		_privateFsr.reset();
		_modelObjectHistory.reset();
		_acceptedStaticSky.reset();
	}
#endif
	_pendingStaticSky.reset();
	if (_options.modelMotion) {
		_modelMotionHistory.finish(accepted);
		_motionSceneTicket.reset();
	}
}

void EngineFrameBridge::applySceneBloom()
{
	const auto intensity = _sceneTone && _options.bloomIntensity ? _options.bloomIntensity() : 0;
	if (intensity <= 0) {
		return;
	}
	constexpr std::array shaders{StockShader::BloomBright, StockShader::BloomHorizontal,
		StockShader::BloomVertical, StockShader::BloomComposite};
	for (std::size_t i = 0; i < shaders.size(); ++i) {
		if (!_bloomPasses[i]) {
			const auto pair = requireShader(shaders[i]);
			_bloomPasses[i] = std::make_unique<FullscreenPass>(_viewport.device().gpu.Get(),
				SceneTargets::colorFormat(SceneTargets::Color::Scene), i == 0 ? 0 : 16,
				pair.vertex, pair.pixel, D3D12_SRV_DIMENSION_TEXTURE2D, i == shaders.size() - 1);
		}
	}
	_viewport.applyBloom(*_bloomPasses[0], *_bloomPasses[1], *_bloomPasses[2], *_bloomPasses[3],
		*_copy, static_cast<float>(intensity) / 100.0f);
}

void EngineFrameBridge::applySceneLightshafts()
{
	if (_sceneTone && _lightshafts && _tableEffects) {
		if (const auto payload = _tableEffects->activeLightshafts()) {
			_viewport.applyLightshafts(*_lightshafts, payload->stock, payload->sampleCount);
		}
	}
}

void EngineFrameBridge::applySceneTableEffects()
{
	if (_tableEffects && Gr_post_processing_enabled && !PostProcessing_override) {
		if (const auto payload = _tableEffects->activePayload()) {
			_viewport.applyTablePostEffects(*_tableEffectsPass, *_copy, &*payload);
		}
	}
}

void EngineFrameBridge::applySceneSmaa()
{
	if (!Gr_post_processing_enabled || PostProcessing_override) {
		return;
	}
	if (openxr_enabled()) {
		throw std::logic_error("Private DX12 SMAA validation is mono-only");
	}
	const auto target = _viewport.activeComposition().value();
	if (!_smaa || !_smaa->matchesExtent(target.width, target.height)) {
		// A drawable extent change already drained the prior viewport
		// submissions before opening this frame.
		const auto shaders = privateSmaaShaders(*_options.privateSmaa);
		if (!shaders) {
			throw std::logic_error("Missing audited private DX12 SMAA shader package");
		}
		_smaa = std::make_unique<StockSmaa>(_viewport.device().gpu.Get(), target.width, target.height,
			CompositionTarget::Format, *shaders);
	}
	_viewport.applySmaa(*_smaa);
}

void EngineFrameBridge::applySceneFxaa()
{
	if (!gr_is_fxaa_mode(_sceneAA)) {
		return;
	}
	const auto index = static_cast<std::size_t>(_sceneAA) - static_cast<std::size_t>(AntiAliasMode::FXAA_Low);
	constexpr std::array variants{StockShader::FxaaLow, StockShader::FxaaMedium, StockShader::FxaaHigh};
	const auto makePass = [this](StockShader variant, DXGI_FORMAT format, UINT constants) {
		const auto shader = requireShader(variant);
		return std::make_unique<FullscreenPass>(_viewport.device().gpu.Get(), format,
			constants, shader.vertex, shader.pixel);
	};
	const bool hdr10 = _viewport.hdr10Active();
	auto& luma = hdr10 ? _fxaaHdrLuma : _fxaaLuma;
	if (!luma) {
		luma = makePass(hdr10 ? StockShader::FxaaLumaHdr : StockShader::FxaaLuma, ViewportRenderer::FxaaLumaFormat, 0);
	}
	auto& edges = _fxaaEdges.at(index);
	if (!edges) {
		edges = makePass(variants.at(index), CompositionTarget::Format, 4 * sizeof(float));
	}
	_viewport.applyFxaa(*luma, *edges);
}

void EngineFrameBridge::beginComposition()
{
	if (_phase != Phase::Ready) {
		throw std::logic_error("D3D12 menu/HUD composition requires an available frame");
	}
	if (!_skipped) {
		_viewport.beginComposition();
		const auto target = _viewport.activeComposition().value();
		flushClears(target, target.rtv);
		if (!_depthClears.empty()) {
			flushDepthClears(_viewport.useCompositionDepth());
		}
		if (_clearStencil) {
			target.commands->ClearDepthStencilView(_viewport.useCompositionDepth(), D3D12_CLEAR_FLAG_STENCIL, 1, 0, 0, nullptr);
		}
	}
	_clearStencil = false;
	_phase = Phase::Composition;
}

float EngineFrameBridge::displayGamma() const
{
	// Stock GL/Vulkan use an identity transfer when the command-line flag
	// disables game gamma. Use the same policy for desktop readback and Present.
	return Cmdline_no_set_gamma ? 1.0f : (_options.gamma ? _options.gamma() : Gr_gamma);
}

bool EngineFrameBridge::flip(std::array<std::uint8_t, 4>* readback, std::array<UINT, 2> pixelAt)
{
	if (_shadowWriting || _shadowViewState) {
		throw std::logic_error("Cannot submit with an unfinished native cascade pass");
	}
	try {
		if (_phase == Phase::Scene || _bitmapTarget) {
			throw std::logic_error("D3D12 flip cannot close an unfinished game scene");
		}
		if (!acquire()) {
			settleModelMotion();
			resetFrame();
			return false;
		}
		// A minimized frame has no image. Retain the request for a drawable frame.
		auto screenshotName = std::exchange(_pendingScreenshot, {});
		if (_phase == Phase::Ready) {
			beginComposition();
		}
		const float gamma = displayGamma();
		const bool vsync = _options.vsync ? _options.vsync() : !Cmdline_no_vsync;
		_viewport.endComposition(gamma);
		if (_debugGroups) {
			_debugGroups->finishList();
		}
		SwapChain::Screenshot screenshot;
		const bool presented = _viewport.present(vsync, readback, pixelAt, screenshotName.empty() ? nullptr : &screenshot);
		settleModelMotion();
		resetFrame();
		if (!screenshot.rgba.empty()) {
			for (std::size_t i = 3; i < screenshot.rgba.size(); i += 4) {
				screenshot.rgba[i] = 255;
			}
			std::error_code error;
			std::filesystem::create_directories(os_get_config_path("screenshots").c_str(), error);
			const auto relative = "screenshots/" + screenshotName + ".png";
			const auto path = os_get_config_path(relative.c_str());
			if (error || !png_write_bitmap(path.c_str(), screenshot.width, screenshot.height, false, screenshot.rgba.data())) {
				ReleaseWarning(LOCATION, "Failed to write screenshot to \"%s\".", path.c_str());
			}
		}
		return presented;
	} catch (...) {
		// A failing close/present must not leave the logical phase active.
		// Preserve the first failure if the device rejects discard as well.
		try { discardFrame(); } catch (...) {}
		throw;
	}
}

bool EngineFrameBridge::prepareNativeEntry(int slot, distortion_material& material, const vertex_layout& layout,
	gr_buffer_handle buffer)
{
	const std::array<int, 4> full{0, 0, _dispatch.max_w, _dispatch.max_h};
	if (slot < 0 || slot >= AlcubierreEntryMapSlots || !_nativeEntries[slot] || _phase != Phase::Scene ||
		_skipped || _bitmapTarget || _deferredGeometry || (_viewportRegion && *_viewportRegion != full)) {
		return false;
	}
	_nativeEntryBubbles[slot] = nullptr;
	const auto views = _viewport.activeSceneGeometry();
	const auto recording = _viewport.activeFrame();
	if (!views || !recording || !material.get_warp_bubble()) {
		return false;
	}
	auto writer = material;
	writer.set_lens_pass(3, views->width, views->height);
	writer.set_blend_mode(ALPHA_BLEND_NONE);
	writer.set_depth_mode(ZBUFFER_TYPE_NONE);
	const bool glClip = _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL;
	const auto restore = [&] {
		recording->commands->OMSetRenderTargets(1, &views->color, FALSE, &views->depth);
	};
	try {
		_nativeEntries[slot]->write(*recording, _viewport.transientUpload(), _viewport.transientDescriptors(),
			glClip, writer, PRIM_TYPE_TRIS, layout, 0, 6, buffer);
	} catch (const HResultError& error) {
		restore();
		if (error.code() != DXGI_ERROR_UNSUPPORTED && error.code() != E_OUTOFMEMORY) {
			throw;
		}
		return false;
	} catch (...) {
		restore();
		throw;
	}
	restore();
	_nativeEntryBubbles[slot] = material.get_warp_bubble();
	return true;
}

std::optional<EngineBatchedSprites::EntryLayer> EngineFrameBridge::nativeEntryLayer(int token)
{
	if (_phase != Phase::Scene || _skipped || _bitmapTarget || _deferredGeometry) {
		return std::nullopt;
	}
	const auto recording = _viewport.activeFrame();
	const auto views = _viewport.activeSceneGeometry();
	if (!recording || !views) {
		return std::nullopt;
	}
	const auto matches = [&](const auto* map, const auto* bubble) {
		return map && bubble && map->entryReady(*recording, _viewport.transientUpload(), *bubble, views->width, views->height);
	};
	for (int slot = 0; slot < AlcubierreEntryMapSlots; ++slot) {
		if (token == gr_alcubierre_native_entry_token(slot) && matches(_nativeEntries[slot].get(), _nativeEntryBubbles[slot])) {
			return EngineBatchedSprites::EntryLayer{*_nativeEntries[slot], *_nativeEntryBubbles[slot]};
		}
	}
	if (token == EngineBatchedSprites::CurrentPrivateEntry && _entryReady &&
		matches(_adaptiveEntryMap.get(), _adaptiveBubble)) {
		return EngineBatchedSprites::EntryLayer{*_adaptiveEntryMap, *_adaptiveBubble};
	}
	return std::nullopt;
}

const EngineAdaptiveLensMap* EngineFrameBridge::nativeEntryFor(const AlcubierreBubbleView* bubble)
{
	for (int slot = 0; bubble && slot < AlcubierreEntryMapSlots; ++slot) {
		if (bubble == _nativeEntryBubbles[slot]) {
			const auto entry = nativeEntryLayer(gr_alcubierre_native_entry_token(slot));
			if (entry) {
				return &entry->map;
			}
		}
	}
	return nullptr;
}

void EngineFrameBridge::beginSharedShadowCast(matrix4* view, const matrix* light, const vec3d* eye, bool first)
{
	if (&_dispatch != &gr_screen || !view || !light || !eye || _bitmapTarget ||
		_deferredGeometry || _deferredLightViews || _viewport.cockpitDepthActive() || !shadow_cascade_params_initialized()) {
		throw std::logic_error("Shared native shadows need initialized cascades and a stable framebuffer");
	}
	if (first) {
		const auto count = static_cast<std::int64_t>(Num_shadow_cascades) + Num_cockpit_shadow_cascades;
		if (_shadowViewState || Num_shadow_cascades <= 0 || Num_cockpit_shadow_cascades < 0 ||
			count > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION) {
			throw std::logic_error("Invalid first pass for native shadow cascade scope");
		}
		// Clear once. Viewer/cockpit subpasses share the same array and differ in view.
		beginStockShadowCast(shadows_map_resolution(), static_cast<UINT>(count));
		_shadowViewState = ShadowViewState{gr_env_texture_matrix, gr_htl_projection_matrix_set, Glowpoint_override};
		gr_htl_projection_matrix_set = true;
		Glowpoint_override = true;
	} else {
		if (!_shadowViewState) {
			throw std::logic_error("Native shadow subpass has no first pass");
		}
		gr_end_view_matrix();
	}
	gr_set_view_matrix(eye, light);
	*view = gr_view_matrix;
}

void EngineFrameBridge::restoreSharedShadowView() noexcept
{
	if (_shadowViewState) {
		gr_end_view_matrix();
		gr_env_texture_matrix = _shadowViewState->environment;
		gr_htl_projection_matrix_set = _shadowViewState->projectionActive;
		Glowpoint_override = _shadowViewState->glowpointsOverridden;
		_shadowViewState.reset();
	}
}

void EngineFrameBridge::finishSharedShadowCast()
{
	if (!_shadowViewState) {
		return; // Stock may end without a sun/active shadow pass.
	}
	restoreSharedShadowView();
	if (_shadowWriting) {
		finishStockShadowCast();
	}
	gr_zbuffer_set(ZBUFFER_TYPE_FULL);
}

bool EngineFrameBridge::beginStockShadowCast(UINT size, UINT cascades)
{
	if (!_shadowCaster || _shadowWriting || _bitmapTarget || _deferredGeometry || _deferredLightViews) {
		throw std::logic_error("Private native caster needs stable stock scene targets");
	}
	_previewShadowReceivable = false;
	if (!acquire()) {
		return false;
	}
	_shadowForPreview = _phase != Phase::Scene;
	if (!_shadowTargets || _shadowSize != size || _shadowTargets->count() != cascades) {
		_shadowTargets = std::make_unique<ShadowCascades>(_viewport.device().gpu.Get(), size, cascades);
		_shadowSize = size;
	}
	_shadowTargets->begin(*_viewport.activeFrame(), _viewport.transientUpload());
	_shadowWriting = true;
	return true;
}

void EngineFrameBridge::finishStockShadowCast()
{
	if (!_shadowWriting) {
		throw std::logic_error("No open private native caster pass");
	}
	const auto* recording = _viewport.activeFrame();
	_shadowTargets->end(*recording, _viewport.transientUpload());
	_shadowWriting = false;
	if (const auto views = _viewport.activeSceneGeometry()) {
		recording->commands->OMSetRenderTargets(1, &views->color, FALSE, &views->depth);
	} else if (const auto composition = _viewport.activeComposition()) {
		const auto depth = _viewport.activeCompositionDepth();
		recording->commands->OMSetRenderTargets(1, &composition->rtv, FALSE, depth.ptr ? &depth : nullptr);
	}
	_previewShadowReceivable = _shadowForPreview;
}

std::optional<ShadowCascades::SampledDepth> EngineFrameBridge::stockShadowDepth()
{
	// Never reuse a world/cockpit camera on menu geometry, or a finished
	// menu preview's cascades for an unrelated draw in the same list.
	if (_shadowForPreview ? (!_previewShadowReceivable || _phase == Phase::Scene) : _phase != Phase::Scene) {
		return std::nullopt;
	}
	const auto* recording = _viewport.activeFrame();
	return _shadowTargets && recording ?
		_shadowTargets->sampled(*recording, _viewport.transientUpload()) : std::nullopt;
}

void EngineFrameBridge::resetFrame() noexcept
{
	restoreModelMotionCapture();
	_privateFsrLensBypass = false;
	_privateParticlePhase = false;
	_privateStockScenePlan.reset();
	_privateStockSpatialScene = false;
	_shadowWriting = false;
	_shadowForPreview = _previewShadowReceivable = false;
	_environmentWorkRecorded = false;
	_phase = Phase::Idle;
	_skipped = false;
	if (_queries) {
		_queries->endRecording();
	}
	_depthClears.clear();
	_clearStencil = false;
	if (_previousSceneHdr) {
		High_dynamic_range = *_previousSceneHdr;
		_previousSceneHdr.reset();
	}
	_sceneTone.reset();
	_stockSdrDeferredScene = false;
	_nativeEntryBubbles.fill(nullptr);
	_deferredGeometry = _drawingDecals = _fogOverride = _msaaDeferredPending = false;
	Deferred_lighting = false;
	_deferredLightViews.reset();
	_preparedRayCasters.reset();
	_adaptiveBubble = nullptr;
	_adaptiveReady = false;
	_entryReady = false;
	if (_modelTransforms) {
		_modelTransforms->clear();
	}
	_clears.clear();
	_viewportRegion.reset();
}

void EngineFrameBridge::discardFrame()
{
	if (privateStockFsrMission()) {
		batching_discard_private_temporal_queue();
	}
	restoreSharedShadowView();
	if (_environmentWorkRecorded) {
		_dispatch.environment_maps_need_retry = true;
	}
	_pendingScreenshot.clear();
	std::exception_ptr restoreError;
	if (&_dispatch == &gr_screen && _dispatch.rendering_to_texture >= 0) {
		// Restore the shared screen dimensions and orthographic projection
		// before abandoning this command list.
		try { bm_set_render_target(-1); } catch (...) { restoreError = std::current_exception(); }
	}
	_primitives->bitmaps().abandonTarget();
	_bitmapTarget.reset();
	resetFrame();
	if (_debugGroups) {
		_debugGroups->finishList();
	}
	try {
		_viewport.discardFrame();
	} catch (...) {
		settleModelMotion();
		throw;
	}
	settleModelMotion();
	if (_savedComposition && _savedComposition->discarded()) {
		_savedComposition.reset();
	}
	if (restoreError) {
		std::rethrow_exception(restoreError);
	}
}

std::optional<SwapChain::Screenshot> EngineFrameBridge::captureCurrentRgba(const D3D12_BOX& region, bool allowBitmap)
{
	const auto* frame = _viewport.activeFrame();
	if (_skipped || !frame || _phase == Phase::Scene || _shadowWriting || _shadowViewState) {
		return std::nullopt;
	}
	auto& bitmaps = _primitives->bitmaps();
	const auto bitmapHandle = _dispatch.rendering_to_texture;
	const auto face = _dispatch.rendering_to_face;
	ID3D12Resource* image = nullptr;
	if (_bitmapTarget) {
		if (!allowBitmap || !bitmaps.canRenderTo(bitmapHandle, face) || !(image = bitmaps.activeReadbackColor())) {
			return std::nullopt;
		}
	} else if (_phase != Phase::Composition || !_viewport.activeComposition()) {
		return std::nullopt;
	}

	try {
		if (image) {
			_bitmapTarget.reset();
			bitmaps.endTarget(*frame, _viewport.transientDescriptors(), _viewport.transientUpload());
		}
		if (_debugGroups) _debugGroups->finishList();
		if (_queries) _queries->endRecording(); // Future timestamps get the suffix's new ticket.
		constexpr auto sample = static_cast<D3D12_RESOURCE_STATES>(
			D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		auto result = image ? _viewport.readbackRgba8(image, 0, sample, region) :
			_viewport.readbackComposition(displayGamma(), region);
		const auto* resumed = _viewport.activeFrame();
		if (_debugGroups) _debugGroups->startList(resumed->commands);
		if (image) {
			_bitmapTarget = bitmaps.beginTarget(bitmapHandle, *resumed, _viewport.transientUpload(), face);
		}
		return result;
	} catch (...) {
		// A prefix may already be accepted, so only abandon the incomplete
		// suffix; never use a previous frame or pretend that no work executed.
		const auto failure = std::current_exception();
		try { discardFrame(); } catch (...) {}
		std::rethrow_exception(failure);
	}
}

SCP_string EngineFrameBridge::blobScreen()
{
	const auto* frame = _viewport.activeFrame();
	if (!frame) return {};
	const bool bitmapCapture = _bitmapTarget.has_value();
	const D3D12_BOX region{0, 0, 0, bitmapCapture ? _bitmapTarget->width : frame->width,
		bitmapCapture ? _bitmapTarget->height : frame->height, 1};
	auto result = captureCurrentRgba(region, true);
	if (!result) return {};
	if (!bitmapCapture) {
		for (std::size_t i = 3; i < result->rgba.size(); i += 4) result->rgba[i] = 255;
	}
	// Stock OpenGL/Vulkan RTT blobs use the opposite row order from
	// native on-screen PNGs; SCPUI icon scripts depend on that flip.
	return "data:image/png;base64," + png_b64_bitmap(result->width, result->height, bitmapCapture, result->rgba.data());
}

void EngineFrameBridge::getScreenRegion(int front, int width, int height, ubyte* data)
{
	const auto* frame = _viewport.activeFrame();
	if (_skipped || !data || width <= 0 || height <= 0) {
		return;
	}
	// Exact legacy top-left 32-bit back-buffer region; no front-buffer,
	// world-pass or logical/drawable scaling approximation.
	if (!frame || front != 0 || _bitmapTarget || _phase != Phase::Composition ||
		_dispatch.bits_per_pixel != 32 ||
		_dispatch.max_w != static_cast<int>(frame->width) || _dispatch.max_h != static_cast<int>(frame->height) ||
		width > _dispatch.max_w || height > _dispatch.max_h) {
		throw std::logic_error("D3D12 region readback requires an active 32-bit desktop composition at drawable resolution");
	}
	const D3D12_BOX region{0, 0, 0, static_cast<UINT>(width), static_cast<UINT>(height), 1};
	const auto result = captureCurrentRgba(region, false);
	if (!result) return;
	const auto row = static_cast<std::size_t>(width) * 4;
	for (int y = 0; y < height; ++y) {
		// glReadPixels visits the selected top-left region bottom-up.
		std::memcpy(data + static_cast<std::size_t>(y) * row,
			result->rgba.data() + static_cast<std::size_t>(height - 1 - y) * row, row);
	}
}

int EngineFrameBridge::setBitmapTarget(int handle, int face)
{
	if (_shadowWriting || _shadowViewState) {
		throw std::logic_error("Cannot replace render targets during the native shadow caster scope");
	}
	auto& bitmaps = _primitives->bitmaps();
	const bool envTarget = _options.stockEnvironmentLighting && handle >= 0 &&
		handle == _dispatch.envmap_render_target;
	if (handle >= 0 && !bitmaps.canRenderTo(handle, face)) {
		return 0;
	}
	if (handle >= 0 && !acquire()) {
		if (envTarget) { _dispatch.environment_maps_need_retry = true; }
		return 0;
	}
	if (_bitmapTarget) {
		_bitmapTarget.reset();
		bitmaps.endTarget(*_viewport.activeFrame(), _viewport.transientDescriptors(), _viewport.transientUpload());
	}
	_viewportRegion.reset();
	if (handle >= 0) {
		_bitmapTarget = bitmaps.beginTarget(handle, *_viewport.activeFrame(), _viewport.transientUpload(), face);
		if (envTarget && _phase == Phase::Ready) { _environmentWorkRecorded = true; }
	}
	return 1;
}

float EngineFrameBridge::pathPixelRatio() const noexcept
{
	if (!_options.nativeResolutionHud || !_options.fixedSceneExtent || _phase == Phase::Scene || _bitmapTarget) {
		return 1.0f;
	}
	const auto drawable = _viewport.drawableExtent();
	return drawable ? fixedWorldHudPixelRatio(*_options.fixedSceneExtent, *drawable) : 1.0f;
}

bool EngineFrameBridge::usesScaledWorld() const noexcept
{
	return _phase == Phase::Scene && !_privateStockSpatialScene && (_options.fixedSceneExtent ||
		(_options.modelMotion && _options.modelMotion->sceneScale.numerator != _options.modelMotion->sceneScale.denominator));
}

SceneExtent EngineFrameBridge::activeDrawExtent() const
{
	if (_bitmapTarget) {
		return {_bitmapTarget->width, _bitmapTarget->height};
	}
	if (usesScaledWorld()) {
		return _viewport.sceneExtent();
	}
	const auto& frame = *_viewport.activeFrame();
	return {frame.width, frame.height};
}

LogicalSceneClip EngineFrameBridge::logicalClip() const noexcept
{
	const auto x = static_cast<std::int64_t>(_dispatch.offset_x) + _dispatch.clip_left;
	const auto y = static_cast<std::int64_t>(_dispatch.offset_y) + _dispatch.clip_top;
	return {x, y, _dispatch.clip_width, _dispatch.clip_height, _dispatch.max_w, _dispatch.max_h};
}

static D3D12_RECT mappedClip(LogicalSceneClip clip, SceneExtent target)
{
	const auto rect = mapSceneClip(clip, target);
	return {static_cast<LONG>(rect.left), static_cast<LONG>(rect.top),
		static_cast<LONG>(rect.right), static_cast<LONG>(rect.bottom)};
}

D3D12_RECT EngineFrameBridge::clip(UINT width, UINT height) const
{
	return mappedClip(logicalClip(), {width, height});
}

std::optional<D3D12_VIEWPORT> EngineFrameBridge::drawViewport(UINT width, UINT height) const
{
	if (!_viewportRegion || _dispatch.max_w <= 0 || _dispatch.max_h <= 0) {
		return fullViewport(width, height);
	}
	const auto [x, y, w, h] = *_viewportRegion;
	if (w <= 0 || h <= 0) {
		return std::nullopt;
	}
	const auto sx = static_cast<float>(width) / _dispatch.max_w;
	const auto sy = static_cast<float>(height) / _dispatch.max_h;
	// Common matrix.cpp sends onscreen viewport coordinates with a bottom-left
	// origin, including for baseline OpenGL/Vulkan. Our render targets are
	// top-left and the D3D viewport has a positive height.
	// Stock render-to-texture viewports instead arrive with top-origin y.
	const float top = _bitmapTarget ? float(y) : float(_dispatch.max_h) - y - h;
	D3D12_VIEWPORT viewport{sx * x, sy * top, sx * w, sy * h, 0, 1};
	if (viewport.TopLeftX < D3D12_VIEWPORT_BOUNDS_MIN || viewport.TopLeftY < D3D12_VIEWPORT_BOUNDS_MIN ||
		viewport.TopLeftX + viewport.Width > D3D12_VIEWPORT_BOUNDS_MAX ||
		viewport.TopLeftY + viewport.Height > D3D12_VIEWPORT_BOUNDS_MAX) {
		throw std::out_of_range("D3D12 game viewport exceeds native coordinate bounds");
	}
	return viewport;
}

void EngineFrameBridge::flushClears(const SwapChain::Recording& frame, D3D12_CPU_DESCRIPTOR_HANDLE target)
{
	for (const auto& request : _clears) {
		const auto area = usesScaledWorld() ? mappedClip(request.logical, _viewport.sceneExtent()) : request.area;
		if (nonempty(area)) {
			frame.commands->ClearRenderTargetView(target, request.color.data(), 1, &area);
		}
	}
	_clears.clear();
}

void EngineFrameBridge::clearColor()
{
	if (_msaaDeferredPending) {
		throw std::logic_error("Private DX12 MSAA forbids direct world color clears after beginning G-buffer geometry");
	}
	if (!acquire()) {
		return;
	}
	if (_phase == Phase::Scene && _privateFsrRaster && !_bitmapTarget) {
		throw std::logic_error("Private DX12 FSR forbids mid-scene color clears");
	}
	const auto& frame = *_viewport.activeFrame();
	const auto [width, height] = activeDrawExtent();
	const auto area = clip(width, height);
	if (!nonempty(area)) {
		return;
	}
	const auto& color = _dispatch.current_clear_color;
	if (_bitmapTarget) {
		const float value[] = {normalized(color.red), normalized(color.green), normalized(color.blue), 1.0f};
		frame.commands->ClearRenderTargetView(_bitmapTarget->rtv, value, 1, &area);
		return;
	}
	_clears.push_back({{normalized(color.red), normalized(color.green), normalized(color.blue), 1.0f}, area, logicalClip()});
	if (_phase == Phase::Scene) {
		flushClears(frame, _viewport.activeSceneGeometry().value().color);
	} else if (_phase == Phase::Composition) {
		flushClears(frame, _viewport.activeComposition().value().rtv);
	}
}

void EngineFrameBridge::flushDepthClears(D3D12_CPU_DESCRIPTOR_HANDLE depth)
{
	if (!_depthClears.empty()) {
		const auto* frame = _viewport.activeFrame();
		const auto world = usesScaledWorld();
		const auto extent = world ? _viewport.sceneExtent() : SceneExtent{frame->width, frame->height};
		for (const auto& request : _depthClears) {
			const auto area = world ? mappedClip(request.logical, extent) : request.drawableArea;
			if (nonempty(area)) {
				frame->commands->ClearDepthStencilView(depth, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 1, &area);
			}
		}
		_depthClears.clear();
	}
}

void EngineFrameBridge::clearDepth(int enable)
{
	if (enable && _msaaDeferredPending) {
		throw std::logic_error("Private DX12 MSAA forbids direct world depth clears after beginning G-buffer geometry");
	}
	gr_zbuffering = gr_global_zbuffering = enable != 0;
	gr_zbuffering_mode = enable ? GR_ZBUFF_FULL : GR_ZBUFF_NONE;
	if (!enable || !acquire()) {
		return;
	}
	if (_phase == Phase::Scene && _privateFsrRaster && !_bitmapTarget) {
		throw std::logic_error("Private DX12 FSR forbids mid-scene depth clears");
	}
	const auto& frame = *_viewport.activeFrame();
	const auto [width, height] = activeDrawExtent();
	const auto area = clip(width, height);
	if (!nonempty(area)) {
		return;
	}
	if (_bitmapTarget) {
		if (_bitmapTarget->dsv.ptr) {
			frame.commands->ClearDepthStencilView(_bitmapTarget->dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 1, &area);
		}
		return;
	}
	_depthClears.push_back({area, logicalClip()});
	if (_phase == Phase::Scene) {
		flushDepthClears(_deferredGeometry ? _viewport.deferredGeometryViews().depth :
			_viewport.activeSceneGeometry().value().depth);
	} else if (_phase == Phase::Composition) {
		flushDepthClears(_viewport.useCompositionDepth());
	}
	// Otherwise the stock sequence has not declared scene or menu intent
	// yet. Queue the clear with its original clip and use the chosen target.
}

std::optional<EnginePrimitives::DrawFrame> EngineFrameBridge::primitiveTarget(bool needsDepthStencil, bool useFullTarget, bool stockStaticBitmap)
{
	if (_msaaDeferredPending) {
		throw std::logic_error("Private DX12 MSAA raster accepts deferred model draws only");
	}
	if (!acquire()) {
		return std::nullopt;
	}
	const bool temporalWorldPrimitive = _phase == Phase::Scene && _privateFsrRaster && !_bitmapTarget;
	const bool skyRaster = temporalWorldPrimitive && privateStockFsrMission() && _pendingStaticSky &&
		stockStaticBitmap && !needsDepthStencil && _pendingStaticSky == stars_private_temporal_bitmap_revision();
	if (temporalWorldPrimitive && !skyRaster) {
		throw std::logic_error("Private DX12 FSR rejects untracked world primitives");
	}
	const auto& frame = *_viewport.activeFrame();
	const auto [width, height] = activeDrawExtent();
	const auto area = useFullTarget ? D3D12_RECT{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)}
		: clip(width, height);
	const auto vp = useFullTarget ? std::optional<D3D12_VIEWPORT>{fullViewport(width, height)} : drawViewport(width, height);
	if (!nonempty(area) || !vp) {
		return std::nullopt;
	}
	if (_phase == Phase::Ready && !_bitmapTarget) {
		beginComposition();
	}
	const auto depthConvention = _options.sourceClipDepth == EngineForwardModels::ClipDepth::OpenGL
		? DefaultMaterialPass::ClipDepth::OpenGL : DefaultMaterialPass::ClipDepth::ZeroToOne;
	DefaultMaterialPass::Target target{};
	if (_bitmapTarget) {
		target = {_bitmapTarget->rtv, _bitmapTarget->dsv, _bitmapTarget->format,
			_bitmapTarget->dsv.ptr ? EngineBitmaps::TargetDepthFormat : DXGI_FORMAT_UNKNOWN,
			*vp, area, High_dynamic_range, false, depthConvention, _options.primitiveFrontCounterClockwise, true};
	} else if (_phase == Phase::Scene) {
		const auto views = _viewport.activeSceneGeometry().value();
		target = {views.color, views.depth, SceneTargets::colorFormat(SceneTargets::Color::Scene),
			SceneTargets::DepthFormat, *vp, area, _sceneTone.has_value(), false,
			depthConvention, _options.primitiveFrontCounterClockwise};
	} else {
		const auto composed = _viewport.activeComposition().value();
		const auto depth = needsDepthStencil ? _viewport.useCompositionDepth() : _viewport.activeCompositionDepth();
		target = {composed.rtv, depth, CompositionTarget::Format,
			depth.ptr ? CompositionTarget::DepthFormat : DXGI_FORMAT_UNKNOWN, *vp, area, false, true,
			depthConvention, _options.primitiveFrontCounterClockwise};
	}
	if (skyRaster) {
		if (vp->TopLeftX != 0 || vp->TopLeftY != 0 || vp->Width != width || vp->Height != height ||
			area.left != 0 || area.top != 0 || area.right != static_cast<LONG>(width) ||
			area.bottom != static_cast<LONG>(height)) {
			throw std::logic_error("Private DX12 FSR sky needs the same full world viewport as its motion gather");
		}
		target.rasterJitterUv = {_privateFsrRaster->jitterU, _privateFsrRaster->jitterV};
	}
	return EnginePrimitives::DrawFrame{frame, _viewport.transientUpload(), _viewport.transientDescriptors(),
		target, _alphaThreshold};
}

std::optional<EngineForwardModels::Frame> EngineFrameBridge::modelTarget()
{
	if (!acquire()) {
		return std::nullopt;
	}
	if (_privateParticlePhase && _phase == Phase::Scene && !_bitmapTarget) {
		try { discardFrame(); } catch (...) {}
		throw std::logic_error("Private DX12 temporal particles must remain the terminal world pass");
	}
	const auto& frame = *_viewport.activeFrame();
	const auto [width, height] = activeDrawExtent();
	if (_phase == Phase::Scene && _privateFsrRaster && !_bitmapTarget && _viewport.cockpitDepthActive()) {
		throw std::logic_error("Private DX12 FSR fixture rejects cockpit rendering");
	}
	const auto area = clip(width, height);
	const auto vp = drawViewport(width, height);
	if (!nonempty(area) || !vp) {
		return std::nullopt;
	}
	if (_phase == Phase::Scene && _privateFsrRaster && !_bitmapTarget &&
		(vp->TopLeftX != 0 || vp->TopLeftY != 0 || vp->Width != width || vp->Height != height ||
			area.left != 0 || area.top != 0 || area.right != static_cast<LONG>(width) ||
			area.bottom != static_cast<LONG>(height))) {
		throw std::logic_error("Private DX12 FSR fixture requires an unscissored full-scene raster viewport");
	}
	if (_phase == Phase::Ready && !_bitmapTarget) {
		beginComposition();
	}
	D3D12_CPU_DESCRIPTOR_HANDLE color{}, depth{}, motion{};
	DXGI_FORMAT colorFormat, depthFormat;
	if (_bitmapTarget) {
		color = _bitmapTarget->rtv;
		depth = _bitmapTarget->dsv;
		colorFormat = _bitmapTarget->format;
		depthFormat = depth.ptr ? EngineBitmaps::TargetDepthFormat : DXGI_FORMAT_UNKNOWN;
	} else if (_phase == Phase::Scene) {
		const auto views = _viewport.activeSceneGeometry().value();
		color = views.color;
		depth = views.depth;
		motion = _privateFsrLensBypass ? D3D12_CPU_DESCRIPTOR_HANDLE{} : views.motion;
		const auto captures = gr_scene_camera_capture_serial() - _motionCaptureSerial;
		if (_privateFsrRaster && captures != 1) {
			throw std::logic_error("Private DX12 temporal draw requires exactly one fresh world camera capture");
		}
		if (motion.ptr && !captures) {
			// Model geometry must not read stale camera uniforms from before
			// this scene. Background rendering uses other callbacks.
			throw std::logic_error("DX12 forward velocity requires the current scene camera capture");
		}
		if (motion.ptr && usesScaledWorld()) {
			matrix4 current, previous;
			float captured[4];
			gr_get_velocity_camera(&current, &previous, captured);
			const float raster[4]{vp->TopLeftX / width, vp->TopLeftY / height, vp->Width / width, vp->Height / height};
			for (std::size_t i = 0; i < std::size(captured); ++i) {
				if (!std::isfinite(captured[i]) || std::abs(captured[i] - raster[i]) > 0.00001f) {
					throw std::logic_error("Scaled DX12 motion camera and physical raster viewport do not match");
				}
			}
			if (_privateFsrRaster) {
				std::copy(std::begin(current.a1d), std::end(current.a1d), _privateFsrRaster->capturedWorldClip.begin());
				_privateFsrRaster->acceptedWorldClip = _modelMotionHistory.acceptedViewProjection();
			}
		}
		colorFormat = SceneTargets::colorFormat(SceneTargets::Color::Scene);
		depthFormat = SceneTargets::DepthFormat;
	} else {
		color = _viewport.activeComposition().value().rtv;
		depth = _viewport.useCompositionDepth();
		colorFormat = CompositionTarget::Format;
		depthFormat = CompositionTarget::DepthFormat;
	}
	const bool csm = _options.stockForwardCsm && !_bitmapTarget && !_shadowWriting &&
		(_phase == Phase::Scene || (_phase == Phase::Composition && _previewShadowReceivable));
	// HUD and bitmap models do not inherit world/cockpit cascades. A menu
	// preview receives only the lease published by its own completed caster.
	const bool allowMissingShadowDepth = _phase == Phase::Composition || _bitmapTarget ||
		(csm && Static_light.empty());
	std::optional<ForwardModel::RayScene> forwardRayShadow;
	if (_options.privateForwardRayReceiver && _phase == Phase::Scene && _preparedRayCasters &&
		!_bitmapTarget && !_shadowWriting && !_fogOverride && !_viewport.cockpitDepthActive() &&
		!_deferredGeometry && !_deferredLightViews && !motion.ptr && Lighting_mode == lighting_mode::NORMAL) {
		forwardRayShadow = _directionalRayShadows->forwardShadow(*_preparedRayCasters);
	}
	return EngineForwardModels::Frame{frame, _viewport.transientUpload(),
		_viewport.transientDescriptors(), {color, depth, *vp, area, {}, motion},
		colorFormat, depthFormat, _options.sourceClipDepth, _options.modelFrontCounterClockwise,
		false, _bitmapTarget.has_value(), _primitives->colorWritesEnabled(), _primitives->stencilMode(),
		// Scene color remains FP16 with a signed alpha lane even when the
		// stock material uses SDR encoding and presentation bypasses tone mapping.
		_directLens && _phase == Phase::Scene && !_bitmapTarget,
		csm ? stockShadowDepth() : std::nullopt, allowMissingShadowDepth,
		_phase == Phase::Scene && !_bitmapTarget ? _privateFsrRaster : std::nullopt, forwardRayShadow};
}

} // namespace graphics::directx12
