#pragma once

#include "engine_forward_models.h"
#include "engine_primitives.h"
#include "viewport.h"

#include <unordered_map>
#include <vector>

struct AlcubierreBubbleView;

namespace graphics::directx12 {

class EngineDirectLens;
class EngineBatchedSprites;
class EngineRocketUI;
class EngineNanoVG;
class EngineMovies;
class EngineOrdinaryDistortion;
class EngineImGui;
class EngineParticles;
class EngineDeferredModels;
class EngineDebugGroups;
class EngineAdaptiveLensMap;
class DeferredAmbientPass;
class DeferredPointPass;
class DeferredDirectionalPass;
class EngineModelTransforms;

// Private development bridge for the game's shared draw dispatch. This is
// deliberately not a selectable renderer. The screen and SDL_Window must
// outlive the bridge. Install after screen/viewport state is initialized and
// before bm_init. Shut down shared bitmap users and bm_close before destroying
// the bridge, then destroy the SDL window. Do not replace callbacks while it
// owns the screen's dispatch table.
class EngineFrameBridge {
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
		bool warp = false;
		bool debug = false;
		EngineForwardModels::ClipDepth sourceClipDepth = EngineForwardModels::ClipDepth::OpenGL;
		BOOL modelFrontCounterClockwise = FALSE;
		BOOL primitiveFrontCounterClockwise = TRUE;
		// Empty functions use the game's gamma and vsync settings. An empty
		// tone mapping result means the scene is SDR and should be copied.
		std::function<bool()> vsync;
		std::function<float()> gamma;
		std::function<std::optional<ToneMapping>()> toneMapping;
		// Private probe gate only. Do not advertise full distortion,
		// adaptive lens map or environment-cubemap support.
		bool directLens = false;
		// Positive only for the private stock pass-1/pass-2 pilot.
		unsigned adaptiveLensMapDivisor = 0;
		bool adaptiveExactEntry = false;
		bool ordinaryDistortion = false;
		bool imgui = false;
		bool softParticles = false;
		// Private ambient-only development path, not full deferred lighting.
		std::optional<vec3d> deferredAmbient;
		bool stockSceneDeferredLights = false;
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
	// Readback is optional for development fixtures; the engine flip callback
	// never requests one or waits on a per-frame readback. False = no present.
	bool flip(std::array<std::uint8_t, 4>* readback = nullptr, std::array<UINT, 2> pixelAt = {});
	void discardFrame();

private:
	enum class Phase { Idle, Ready, Scene, Composition };
	struct Clear {
		std::array<float, 4> color;
		D3D12_RECT area;
	};

	bool acquire();
	void setupFrame() const;
	void beginComposition();
	void clearColor();
	void clearDepth(int enable);
	int setBitmapTarget(int handle, int face);
	void flushDepthClears(D3D12_CPU_DESCRIPTOR_HANDLE depth);
	void flushClears(const SwapChain::Recording& frame, D3D12_CPU_DESCRIPTOR_HANDLE target);
	std::optional<EnginePrimitives::DrawFrame> primitiveTarget(bool needsDepthStencil, bool useFullTarget = false);
	std::optional<EngineForwardModels::Frame> modelTarget();
	D3D12_RECT clip(UINT width, UINT height) const;
	std::optional<D3D12_VIEWPORT> drawViewport(UINT width, UINT height) const;
	void resetFrame() noexcept;
	void install();
	void installDeferred();
	void restoreCallbacks() noexcept;

	template <typename Callback> void remember(Callback& slot)
	{
		_restore.emplace_back([&slot, previous = slot]() mutable { slot = std::move(previous); });
	}

	screen& _dispatch;
	Options _options;
	std::vector<std::function<void()>> _restore;
	std::unique_ptr<EnginePrimitives> _primitives;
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
	std::unique_ptr<EngineOrdinaryDistortion> _ordinaryDistortion;
	std::unique_ptr<EngineImGui> _imgui;
	std::unique_ptr<EngineParticles> _particles;
	std::unique_ptr<EngineDeferredModels> _deferredModels;
	std::unique_ptr<DeferredAmbientPass> _deferredAmbient;
	std::unique_ptr<DeferredPointPass> _deferredPoint;
	std::unique_ptr<DeferredDirectionalPass> _deferredDirectional;
	std::unique_ptr<EngineModelTransforms> _modelTransforms;
	std::unique_ptr<SavedFrame> _savedComposition;
	int _savedCompositionId = 0;
	std::unique_ptr<FullscreenPass> _copy, _tone;
	std::unordered_map<gr_sync, std::unique_ptr<SwapChain::Checkpoint>> _syncs;
	// Destroy/drain the viewport before freeing PSOs and buffer/bitmap owners.
	ViewportRenderer _viewport;
	std::unique_ptr<EngineDebugGroups> _debugGroups;
	std::optional<ToneMapping> _sceneTone;
	std::optional<SceneTargets::DeferredLightingViews> _deferredLightViews;
	bool _deferredGeometry = false;
	std::optional<EngineBitmaps::RenderTarget> _bitmapTarget;
	std::optional<bool> _previousSceneHdr;
	std::vector<Clear> _clears;
	std::vector<D3D12_RECT> _depthClears;
	std::optional<std::array<int, 4>> _viewportRegion;
	std::string _pendingScreenshot;
	Phase _phase = Phase::Idle;
	bool _skipped = false;
	bool _clearStencil = false;
	float _alphaThreshold = 0;
};

} // namespace graphics::directx12
