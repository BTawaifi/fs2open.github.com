#pragma once

#include "engine_batched_sprites.h"
#include "engine_forward_models.h"
#include "engine_deferred_models.h"
#include "engine_directional_ray_shadows.h"
#include "temporal_motion.h"
#include "temporal_upscaler.h"
#include "engine_primitives.h"
#include "shadow_cascades.h"
#include "viewport.h"
#include "stock_msaa_resolve.h"

#include <unordered_map>
#include <vector>

struct AlcubierreBubbleView;

namespace graphics::directx12 {

class EngineDirectLens;
class EngineRocketUI;
class EngineNanoVG;
class EngineMovies;
class EngineOrdinaryDistortion;
class EngineShieldImpact;
class EnginePostEffects;
class EngineLightshafts;
class EngineImGui;
class EngineParticles;
class EngineDecals;
class EngineVolumetrics;
class EngineDebugGroups;
class EngineAdaptiveLensMap;
class DeferredAmbientPass;
class DeferredPointPass;
class DeferredDirectionalPass;
class EngineModelTransforms;
class EngineShadowCaster;
class TemporalMotionResolve;
class StockSmaa;
enum class StockSmaaPreset;

// Private development bridge for the game's shared draw dispatch. This is
// deliberately not a selectable renderer. The screen and SDL_Window must
// outlive the bridge. Install after screen/viewport state is initialized and
// before bm_init. Shut down shared bitmap users and bm_close before destroying
// the bridge, then destroy the SDL window. Do not replace callbacks while it
// owns the screen's dispatch table.
class EngineFrameBridge {
	friend class NativeOpenXRPreparedRenderer;
public:
	struct ToneMapping {
		// Exact stock tonemapping-f.sdr payload, without std140 tail padding.
		float exposure = 1.0f;
		std::int32_t mode = 0;
		float x0 = 0, y0 = 0, x1 = 0, toeB = 0, toeLnA = 0, shoulderB = 0;
		float shoulderLnA = 0, shoulderOffsetX = 0, shoulderOffsetY = 0;
		float hdrPaperwhite = 0, hdrPeak = 0;
	};

	struct Options {
		struct PointLight {
			matrix4 modelView;
			matrix4 projection;
			vec3d diffuse;
			float radius = 0;
			float sourceRadius = 0;
		};
		struct DirectionalLight {
			vec3d diffuse;
			vec3d viewDirectionToLight;
		};
		struct ConeLight {
			PointLight volume;
			vec3d direction;
			float outerAngle = 0;
			float innerAngle = 0;
			bool dual = false;
		};
		struct TubeLight {
			PointLight volume;
			float segmentLength = 0;
		};
		// Private diagnostic only: geometry motion excludes effects which lack
		// a native velocity shader. This does not enable temporal upscaling.
		struct ModelMotion {
			SceneRenderScale sceneScale{}; // Only the private forward-scene diagnostic may scale.
			EngineForwardModels::MotionShaders forward;
			EngineDeferredModels::MotionShaders deferred;
			std::function<void(const SwapChain::Recording&, FrameUpload&, FrameDescriptors&,
				const SceneTargets::MotionResolveInputs&, const TemporalMotionConstants&, bool linearHdr)> record;
		};
		std::optional<ModelMotion> modelMotion;
		// Private linked fixture only. No startup/launcher path sets this.
		struct PrivateFsr {
			std::filesystem::path runtimeDirectory;
			D3D12_SHADER_BYTECODE motionResolve;
			// Required with directLens. Must be known before raster starts,
			// not inferred from a draw after SDK jitter has been applied.
			std::function<bool()> directLensExpected = {};
			EngineForwardModels::PoseObserver observeModelPose = {};
			EngineForwardModels::BatchRowObserver observeBatchRow = {};
			StockShaderPair temporalParticles{};
			// Opt-in controlled stock mission producer, not renderer exposure.
			// Each scene requires a once-only pre-raster authorization.
			bool stockMission = false;
			bool stockNativeFallback = false; // Native optics/cockpit; never a temporal fallback after raster.
			bool stockDeferred = false; // Exact single-sample, opaque world G-buffer and physical motion.
		};
		std::optional<PrivateFsr> privateFsr;
		bool warp = false;
		bool debug = false;
		bool timestamps = false;
		// Experimental desktop owner chooses this explicitly. The callback
		// observes actual negotiated output, not the user's requested mode.
		std::optional<ViewportRenderer::Hdr10Output> hdr10;
		void (*hdrOutputChanged)(bool active) noexcept = nullptr;
		EngineForwardModels::ClipDepth sourceClipDepth = EngineForwardModels::ClipDepth::OpenGL;
		BOOL modelFrontCounterClockwise = FALSE;
		BOOL primitiveFrontCounterClockwise = TRUE;
		// Empty functions use the game's gamma and vsync settings. An empty
		// tone mapping result means the scene is SDR and should be copied.
		std::function<bool()> vsync;
		std::function<float()> gamma;
		std::function<std::optional<ToneMapping>()> toneMapping;
		std::function<AntiAliasMode()> antiAliasing;
		// Validation only, never resolved from the game AA preference.
		std::optional<StockSmaaPreset> privateSmaa;
		bool privateSmaaDesktopRequest = false; // Set only by the explicit private game switch.
		std::function<int()> bloomIntensity;
		// Native stock table effects; requires initialized game VFS.
		bool tablePostEffects = false;
		// Private probe gate only. Do not advertise full distortion,
		// adaptive lens map or environment-cubemap support.
		bool directLens = false;
		// Positive only for the private stock pass-1/pass-2 pilot.
		unsigned adaptiveLensMapDivisor = 0;
		bool adaptiveExactEntry = false;
		// Use the stock shared far/lens/near phases with native entry maps.
		bool sharedAlcubierreLayers = false;
		bool ordinaryDistortion = false;
		bool imgui = false;
		bool softParticles = false;
		// Private ambient-only development path, not full deferred lighting.
		std::optional<vec3d> deferredAmbient;
		bool stockSceneDeferredLights = false;
		bool stockDesktopProfile = false; // Only the gated normal game owner sets this.
		std::optional<SceneExtent> fixedSceneExtent; // World only; final composition stays drawable-sized.
		bool nativeResolutionHud = false; // Stock vector tessellation at the drawable scale for this fixed-world owner.
		// Explicit developer input only; ordinary MSAA settings remain disabled.
		std::optional<StockMsaaResolve::Shaders> privateStockMsaa;

		bool stockForwardCsm = false;
		bool stockShadowCaster = false;
		bool stockDeferredDirectionalCsm = false;
		// Hardware-only developer proof. Never set by the stock renderer
		// selector. Replaces deferred directional CSM only when supplied.
		std::optional<D3D12_SHADER_BYTECODE> privateDirectionalRayVisibility;
		std::optional<D3D12_SHADER_BYTECODE> privatePointRayVisibility;
		bool privateConeRayReceiver = false;
		bool privateTubeRayReceiver = false;
		bool privateForwardRayReceiver = false;
		struct RayAmbient {
			D3D12_SHADER_BYTECODE shader;
			UINT samples;
		};
		std::optional<RayAmbient> privateRayAmbient;
		bool stockVolumetricNebula = false;
		bool stockEnvironmentLighting = false;
		std::function<std::vector<PointLight>()> deferredPointLights;
		std::function<std::vector<DirectionalLight>()> deferredDirectionalLights;
		std::function<std::vector<ConeLight>()> deferredConeLights;
		std::function<std::vector<TubeLight>()> deferredTubeLights;
	};

	EngineFrameBridge(SDL_Window* window, screen& dispatch, Options options);
	~EngineFrameBridge();
	EngineFrameBridge(const EngineFrameBridge&) = delete;
	EngineFrameBridge& operator=(const EngineFrameBridge&) = delete;

	void beginScene(bool clear = true);
	void endScene();
	bool ownsNativeResolutionHud() const noexcept { return _options.nativeResolutionHud; }
	float pathPixelRatio() const noexcept;
	bool privateStockFsrMission() const noexcept
	{
		return _options.privateFsr && _options.privateFsr->stockMission;
	}
	enum class PrivateStockFsrPlan { TemporalScaled, SpatialNative, Reject };
	bool privateStockFsrSceneSkipped() const noexcept { return privateStockFsrMission() && _phase == Phase::Scene && _skipped; }
	bool privateStockFsrDrawableNeedsNative() const noexcept;
	void authorizePrivateStockFsrScene(PrivateStockFsrPlan plan);
	void authorizePrivateStockFsrScene(bool eligible)
	{
		authorizePrivateStockFsrScene(eligible ? PrivateStockFsrPlan::TemporalScaled : PrivateStockFsrPlan::Reject);
	}
	// Readback is optional for development fixtures; the engine flip callback
	// never requests one or waits on a per-frame readback. False = no present.
	bool flip(std::array<std::uint8_t, 4>* readback = nullptr, std::array<UINT, 2> pixelAt = {});
	void discardFrame();
	bool beginStockShadowCast(UINT size, UINT cascades);
	void finishStockShadowCast();
	std::optional<ShadowCascades::SampledDepth> stockShadowDepth();
	void drain();
	ID3D12Device* nativeDeviceForDiagnostics() const noexcept { return _viewport.device().gpu.Get(); }
	UINT deferredSamplesForValidation(); // Zero outside an active drawable G-buffer.
	bool hasTimestamps() const noexcept { return _queries != nullptr; }
	bool hasSoftParticles() const noexcept { return _particles != nullptr; }
	bool hasDesktopDeferredLighting() const noexcept
	{
		// The shared material queue also uses this to decide whether model
		// fog belongs to the G-buffer resolve or to the forward model itself.
		// The Lab's explicit temporary override can bypass our deferred pass.
		// The global no-post option instead retains stock SDR deferred lighting.
		return ownsDesktopDeferredLighting() && (_phase != Phase::Scene || _skipped || sceneHasDeferredEncoding());
	}
	bool hasDesktopDistortion() const noexcept
	{
		return _options.stockDesktopProfile && _options.sharedAlcubierreLayers && _directLens && _ordinaryDistortion;
	}
	bool hasDesktopS3tc() const noexcept { return _desktopDds.s3tc; }
	bool hasDesktopBptc() const noexcept { return _desktopDds.bptc; }
	bool hasDesktopShadows() const noexcept
	{
		// Both desktop profiles retain the same raster caster/forward
		// path. Only the explicit private profile substitutes the
		// audited deferred sun receiver; it still satisfies "Shadows".
		return _options.stockDesktopProfile && _options.stockShadowCaster && _options.stockForwardCsm && _shadowCaster &&
			ownsDesktopDeferredLighting() && (_options.stockDeferredDirectionalCsm ||
				(_directionalRayShadows && _directionalRayShadows->hasDirectionalShadows()));
	}

private:
	enum class Phase { Idle, Ready, Scene, Composition };
	bool sceneHasDeferredEncoding() const noexcept { return _sceneTone.has_value() || _stockSdrDeferredScene; }
	bool ownsDesktopDeferredLighting() const noexcept
	{
		return _options.stockDesktopProfile && _options.stockSceneDeferredLights && _options.toneMapping &&
			_deferredAmbient && _deferredModels && _deferredDirectional && _deferredPoint;
	}

	struct Clear {
		std::array<float, 4> color;
		D3D12_RECT area;
		LogicalSceneClip logical;
	};

	bool acquire();
	void setupFrame() const;
	void beginComposition();
	float displayGamma() const;
	void applySceneFxaa();
	void applySceneSmaa();
	void applySceneLightshafts();
	void applySceneTableEffects();
	void applySceneBloom();
	void clearColor();
	void clearDepth(int enable);
	std::optional<SwapChain::Screenshot> captureCurrentRgba(const D3D12_BOX& region, bool allowBitmap);
	SCP_string blobScreen();
	void getScreenRegion(int front, int width, int height, ubyte* data);
	int setBitmapTarget(int handle, int face);
	void flushDepthClears(D3D12_CPU_DESCRIPTOR_HANDLE depth);
	void flushClears(const SwapChain::Recording& frame, D3D12_CPU_DESCRIPTOR_HANDLE target);
	LogicalSceneClip logicalClip() const noexcept;
	SceneExtent activeDrawExtent() const;
	bool usesScaledWorld() const noexcept;
	std::optional<EnginePrimitives::DrawFrame> primitiveTarget(bool needsDepthStencil, bool useFullTarget = false, bool stockStaticBitmap = false);
	std::optional<EngineForwardModels::Frame> modelTarget();
	D3D12_RECT clip(UINT width, UINT height) const;
	std::optional<D3D12_VIEWPORT> drawViewport(UINT width, UINT height) const;
	void resetFrame() noexcept;
	void recordModelMotionDiagnostic();
	void settleModelMotion() noexcept;
	void restoreModelMotionCapture() noexcept;
	void beginPrivateFsrRaster(bool clear);
	bool privateStockFsrPostCompatible() const;
	std::optional<TemporalUpscaler::SampledOutput> recordPrivateFsr();
	bool prepareNativeEntry(int slot, distortion_material& material, const vertex_layout& layout, gr_buffer_handle buffer);
	std::optional<EngineBatchedSprites::EntryLayer> nativeEntryLayer(int token);
	const EngineAdaptiveLensMap* nativeEntryFor(const AlcubierreBubbleView* bubble);
	void install();
	void installDeferred();
	void finishDeferredScene();
	void beginSharedShadowCast(matrix4* view, const matrix* light, const vec3d* eye, bool first);
	void finishSharedShadowCast();
	void restoreSharedShadowView() noexcept;
	void restoreCallbacks() noexcept;

	template <typename Callback> void remember(Callback& slot)
	{
		_restore.emplace_back([&slot, previous = slot]() mutable { slot = std::move(previous); });
	}

	screen& _dispatch;
	Options _options;
	std::vector<std::function<void()>> _restore;
	std::unique_ptr<EnginePrimitives> _primitives;
	EngineBitmaps::DdsCapabilities _desktopDds{};
	std::unique_ptr<EngineBatchedSprites> _batchedSprites;
	std::unique_ptr<EngineRocketUI> _rocketUI;
	std::unique_ptr<EngineNanoVG> _nanoVG;
	std::unique_ptr<EngineMovies> _movies;
	std::unique_ptr<EngineForwardModels> _models;
	std::unique_ptr<EngineDirectLens> _directLens;
	std::unique_ptr<EngineAdaptiveLensMap> _adaptiveLensMap;
	std::unique_ptr<EngineAdaptiveLensMap> _adaptiveEntryMap;
	const AlcubierreBubbleView* _adaptiveBubble = nullptr;
	bool _adaptiveReady = false;
	bool _entryReady = false;
	std::array<std::unique_ptr<EngineAdaptiveLensMap>, AlcubierreEntryMapSlots> _nativeEntries;
	std::array<const AlcubierreBubbleView*, AlcubierreEntryMapSlots> _nativeEntryBubbles{};
	std::unique_ptr<EngineOrdinaryDistortion> _ordinaryDistortion;
	std::unique_ptr<EngineShieldImpact> _shieldImpact;
	std::unique_ptr<EnginePostEffects> _tableEffects;
	std::unique_ptr<EngineLightshafts> _lightshafts;
	std::unique_ptr<FullscreenPass> _tableEffectsPass;
	std::unique_ptr<EngineImGui> _imgui;
	std::unique_ptr<EngineParticles> _particles;
	std::unique_ptr<EngineDeferredModels> _deferredModels;
	std::unique_ptr<EngineDecals> _decals;
	std::unique_ptr<DeferredAmbientPass> _deferredAmbient, _deferredEnvironmentAmbient;
	std::unique_ptr<DeferredPointPass> _deferredPoint;
	std::unique_ptr<DeferredDirectionalPass> _deferredDirectional;
	std::unique_ptr<EngineModelTransforms> _modelTransforms;
	std::unique_ptr<EngineShadowCaster> _shadowCaster;
	std::unique_ptr<ShadowCascades> _shadowTargets;
	UINT _shadowSize = 0;
	bool _shadowWriting = false;
	bool _shadowForPreview = false;
	bool _previewShadowReceivable = false;
	struct ShadowViewState {
		matrix4 environment;
		bool projectionActive, glowpointsOverridden;
	};
	std::optional<ShadowViewState> _shadowViewState;
	std::unique_ptr<SavedFrame> _savedComposition;
	int _savedCompositionId = 0;
	std::unique_ptr<FullscreenPass> _copy, _tone;
	std::unordered_map<gr_sync, std::unique_ptr<SwapChain::Checkpoint>> _syncs;
	std::unique_ptr<StockSmaa> _smaa;
	std::unique_ptr<StockMsaaResolve> _stockMsaa;
	// Destroy/drain the viewport before freeing PSOs and buffer/bitmap owners.
	ViewportRenderer _viewport;
	std::unique_ptr<EngineDirectionalRayShadows> _directionalRayShadows;
	std::optional<EngineDirectionalRayShadows::PreparedCasters> _preparedRayCasters;
	std::unique_ptr<EngineDebugGroups> _debugGroups;
	class TimestampQueries;
	std::unique_ptr<TimestampQueries> _queries;
	std::optional<ToneMapping> _sceneTone;
	bool _stockSdrDeferredScene = false;
	AntiAliasMode _sceneAA = AntiAliasMode::None;
	std::unique_ptr<FullscreenPass> _fxaaLuma;
	std::unique_ptr<FullscreenPass> _fxaaHdrLuma;
	std::array<std::unique_ptr<FullscreenPass>, 3> _fxaaEdges;
	std::array<std::unique_ptr<FullscreenPass>, 4> _bloomPasses;
	std::optional<SceneTargets::DeferredLightingViews> _deferredLightViews;
	bool _deferredGeometry = false;
	bool _msaaDeferredPending = false;
	bool _drawingDecals = false;
	bool _fogOverride = false;
	std::unique_ptr<FullscreenPass> _deferredFog;
	std::unique_ptr<EngineVolumetrics> _volumetrics;
	std::optional<EngineBitmaps::RenderTarget> _bitmapTarget;
	std::optional<bool> _previousSceneHdr;
	std::optional<bool> _previousMotionCapture;
	std::shared_ptr<const FrameUpload::Ticket> _motionSceneTicket;
	TemporalMotionHistory _modelMotionHistory;
	TemporalObjectHistory _modelObjectHistory;
	std::shared_ptr<TemporalUpscaler> _privateFsr;
	std::shared_ptr<TemporalMotionResolve> _privateMotionResolve;
	std::optional<EngineForwardModels::Frame::TemporalRaster> _privateFsrRaster;
	std::optional<std::uint64_t> _pendingStaticSky, _acceptedStaticSky;
	SceneExtent _fsrExtent{};
	SceneExtent _fsrOutputExtent{};
	bool _fsrModelDrawn = false;
	bool _fsrDeferredModelDrawn = false, _fsrDeferredResolved = false;
	bool _privateFsrLensBypass = false;
	[[maybe_unused]] bool _privateStockFsrSubmissionLogged = false;
	bool _privateParticlePhase = false;
	std::optional<PrivateStockFsrPlan> _privateStockScenePlan;
	bool _privateStockSpatialScene = false;
	std::array<UINT, 2> _motionExtent{};
	std::uint64_t _motionCaptureSerial = 0;
	std::vector<Clear> _clears;
	struct DepthClear { D3D12_RECT drawableArea; LogicalSceneClip logical; };
	std::vector<DepthClear> _depthClears;
	std::optional<std::array<int, 4>> _viewportRegion;
	std::string _pendingScreenshot;
	Phase _phase = Phase::Idle;
	bool _environmentWorkRecorded = false;
	bool _skipped = false;
	bool _clearStencil = false;
	float _alphaThreshold = 0;
};

} // namespace graphics::directx12
