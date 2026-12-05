#pragma once

#include "frame_upload.h"

#include <functional>
#include <memory>
#include <optional>

namespace graphics::directx12 {

class FrameDescriptors;
class FullscreenPass;
class StockMsaaGBuffer;
class StockMsaaResolve;

// Native scene attachments in the engine's G-buffer order. An instance may
// be reused across submissions on one ordered graphics queue. It must outlive
// all submissions that reference it; resize/replacement requires a drain.
class SceneTargets {
public:
	enum class Color : UINT { Scene, Position, Normal, Specular, Emissive, Composite, Count };
	static constexpr UINT ColorCount = static_cast<UINT>(Color::Count);
	static constexpr UINT DeferredOutputCount = static_cast<UINT>(Color::Composite);
	static constexpr DXGI_FORMAT DepthFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;

	SceneTargets(ID3D12Device* device, UINT width, UINT height, bool geometryMotion = false);
	~SceneTargets();
	SceneTargets(const SceneTargets&) = delete;
	SceneTargets& operator=(const SceneTargets&) = delete;

	// Start with attachments writable, establish stock clears if requested.
	void beginGeometry(ID3D12GraphicsCommandList* list, bool clear, FrameUpload* upload = nullptr);
	// End with balanced transitions; sampled depth/color are now available.
	void endGeometry(ID3D12GraphicsCommandList* list);
	// Only if the calling command list was discarded and never submitted.
	void abandonGeometry() noexcept;
	void beginCockpitDepth(ID3D12GraphicsCommandList* list);
	void endCockpitDepth(ID3D12GraphicsCommandList* list);
	bool hasGeometryMotion() const noexcept { return static_cast<bool>(_geometryMotion); }
	bool cockpitDepthActive() const noexcept { return _cockpitDepthActive; }

	struct WritableViews {
		D3D12_CPU_DESCRIPTOR_HANDLE color, depth;
		UINT width, height;
		D3D12_CPU_DESCRIPTOR_HANDLE motion{};
	};
	// Only valid during the active scene pass. Use colorView/depthView
	// after endGeometry for read-only shader descriptors.
	WritableViews sceneGeometryViews(ID3D12GraphicsCommandList* list) const;
	struct SampledColor {
		ID3D12Resource* image;
		D3D12_SHADER_RESOURCE_VIEW_DESC view;
	};
	struct ParticleCoverage {
		SampledColor opaqueOnly, reactive, composition;
	};
	using ParticleMaskHandles = std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2>;
	// Captures the last opaque scene exactly once before the first terminal
	// particle draw. The two masks remain writable through that phase.
	ParticleMaskHandles beginTemporalParticles(ID3D12GraphicsCommandList* list, FrameUpload& upload);
	// A same-frame view of both inputs after endGeometry. Motion B carries
	// the chosen geometry sample's view depth, including a cockpit winner.
	struct MotionResolveInputs {
		SampledColor worldDepth, geometryMotion;
		// World scene color after distortion/Alcubierre lens and before
		// post-processing or HUD. The caller declares if it is linear HDR.
		SampledColor postLensColor;
		std::optional<ParticleCoverage> particles = std::nullopt;
	};
	MotionResolveInputs motionResolveInputs(ID3D12GraphicsCommandList* list, FrameUpload& upload) const;
	struct LightshaftDepth {
		SampledColor world;
		std::optional<SampledColor> cockpit;
	};
	// The viewport must advertise a scene finished in the current frame.
	LightshaftDepth lightshaftDepth() const;
	// Soft particles read depth in their pixel shader with no DSV bound.
	// Close this scope before resuming geometry/depth writes.
	SampledColor beginParticleDepth(ID3D12GraphicsCommandList* list, bool allowPosition);
	void endParticleDepth(ID3D12GraphicsCommandList* list);
	struct DeferredGeometryViews {
		std::array<D3D12_CPU_DESCRIPTOR_HANDLE, DeferredOutputCount> colors;
		D3D12_CPU_DESCRIPTOR_HANDLE depth;
		UINT width, height;
		D3D12_CPU_DESCRIPTOR_HANDLE motion{};
		UINT samples = 1;
	};
	struct DecalViews {
		std::array<D3D12_CPU_DESCRIPTOR_HANDLE, ColorCount> colors;
		D3D12_CPU_DESCRIPTOR_HANDLE readDepth;
		SampledColor depth, normal;
		UINT width, height;
	};
	void beginDecals(ID3D12GraphicsCommandList* list);
	DecalViews decalViews(ID3D12GraphicsCommandList* list) const;
	void endDecals(ID3D12GraphicsCommandList* list);
	struct DeferredLightingViews {
		std::array<SampledColor, DeferredOutputCount> colors;
		SampledColor depth;
		ID3D12Resource* composite;
		D3D12_CPU_DESCRIPTOR_HANDLE output;
		UINT width, height;
	};
	// Non-MSAA resource seam for an actual MRT draw and lighting pass. The
	// caller must supply stock G-buffer PSOs and light draws; this does not
	// declare the renderer's deferred-lighting path available.
	void beginDeferredGeometry(ID3D12GraphicsCommandList* list, bool clearNonColor);
	// Opt-in world-only MSAA producer. The cleared forward scene may contain
	// background color but must not already contain depth-tested geometry.
	// Record only deferred model draws until the paired resolve. Motion,
	// cockpit, unresolved decals, and repeated starts are rejected.
	void beginMsaaDeferredGeometry(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
		FrameUpload& upload, const StockMsaaResolve& resolve);
	void resolveMsaaDeferredGeometry(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
		FrameUpload& upload, const StockMsaaResolve& resolve, float horizontalFov);
	DeferredGeometryViews deferredGeometryViews(ID3D12GraphicsCommandList* list) const;
	DeferredLightingViews beginDeferredLighting(ID3D12GraphicsCommandList* list);
	struct VolumetricViews {
		D3D12_CPU_DESCRIPTOR_HANDLE output;
		SampledColor composite, emissive, depth;
		UINT width, height;
	};
	using VolumetricDraw = std::function<void(const VolumetricViews&)>;
	void finishDeferredLighting(ID3D12GraphicsCommandList* list, FrameDescriptors* descriptors = nullptr,
		FrameUpload* upload = nullptr, const FullscreenPass* fog = nullptr, const void* fogData = nullptr,
		const VolumetricDraw& volumetric = {});
	// Capture the current HDR scene mid-pass, without clearing or changing
	// other attachments. All captures and reads use the active recording.
	void captureEffectSnapshot(ID3D12GraphicsCommandList* list);
	// A lens refresh captures the current HDR image without replacing the
	// ordinary snapshot when the dedicated chain is already current.
	void captureEffectSnapshot(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
		FrameUpload& upload, bool wantLens, bool lensRefresh);
	std::optional<SampledColor> sampledEffectSnapshot(ID3D12GraphicsCommandList* list) const;
	// Stock cloak samples resolved lighting, not the later distortion/lens
	// captures. Lazily freeze it for the current world-scene recording.
	std::optional<SampledColor> modelEffectSnapshot(ID3D12GraphicsCommandList* list);
	std::optional<SampledColor> sampledLensSnapshot(ID3D12GraphicsCommandList* list) const;
	SampledColor sampledColor(Color color) const;
	void blendPostSceneColor(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const FullscreenPass& pass, const SampledColor& source, const void* constants);
	void colorView(Color color, D3D12_CPU_DESCRIPTOR_HANDLE slot) const;
	void depthView(D3D12_CPU_DESCRIPTOR_HANDLE slot) const;
	static DXGI_FORMAT colorFormat(Color color);
	UINT width() const noexcept { return _width; }
	UINT height() const noexcept { return _height; }

private:
	enum class Phase { Forward, DeferredGeometry, MsaaDeferredGeometry, Decals, DeferredLighting };
	struct LensSnapshot;
	SampledColor describeColor(Color color) const;
	SampledColor describeDepth() const;
	void requirePhase(ID3D12GraphicsCommandList* list, Phase phase) const;
	void requireActiveSnapshotList(ID3D12GraphicsCommandList* list) const;
	void restoreGeometryTargets(ID3D12GraphicsCommandList* list) const noexcept;
	void bindDeferredGeometryTargets(ID3D12GraphicsCommandList* list) const noexcept;
	ID3D12Resource* activeDepthImage() const noexcept;
	D3D12_CPU_DESCRIPTOR_HANDLE activeDepthHandle() const noexcept;
	void allocateCockpitDepth();
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, ColorCount> _colors;
	Microsoft::WRL::ComPtr<ID3D12Resource> _effect, _decalNormal, _modelEffect, _geometryMotion;
	std::unique_ptr<LensSnapshot> _lens;
	std::unique_ptr<StockMsaaGBuffer> _msaa;
	std::shared_ptr<const FrameUpload::Ticket> _msaaTicket;
	bool _msaaWorldAllowed = false;
	Microsoft::WRL::ComPtr<ID3D12Resource> _depth, _cockpitDepth;
	Microsoft::WRL::ComPtr<ID3D12Resource> _particleOpaqueSnapshot;
	std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> _particleMasks;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _particleMaskRtvs;
	ParticleMaskHandles _particleMaskHandles{};
	bool _temporalParticles = false;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _rtvs, _dsv;
	std::array<D3D12_CPU_DESCRIPTOR_HANDLE, ColorCount> _colorHandles{};
	D3D12_CPU_DESCRIPTOR_HANDLE _depthHandle{}, _cockpitDepthHandle{}, _readDepthHandle{}, _readCockpitDepthHandle{};
	D3D12_CPU_DESCRIPTOR_HANDLE _motionHandle{};
	std::shared_ptr<const FrameUpload::Ticket> _motionTicket;
	ID3D12GraphicsCommandList* _motionList = nullptr;
	ID3D12GraphicsCommandList* _active = nullptr;
	Phase _phase = Phase::Forward;
	bool _deferredFinished = false;
	bool _cockpitDepthActive = false;
	bool _cockpitDepthFinished = false;
	bool _worldDeferredFinished = false;
	bool _worldPositionOverwritten = false;
	bool _effectReady = false;
	bool _modelEffectReady = false;
	bool _lensReady = false;
	bool _lensAttempted = false;
	// A partially recorded mip chain stays alive until safe extent
	// teardown but cannot be published or retried on this extent.
	bool _lensFailed = false;
	bool _particleDepthReading = false;
	bool _particleReadsPosition = false;
	UINT _width, _height;
};

} // namespace graphics::directx12
