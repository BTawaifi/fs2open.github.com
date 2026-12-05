#pragma once

#include "engine_bitmaps.h"
#include "engine_uniforms.h"
#include "forward_model.h"
#include "shader_pack.h"
#include "temporal_motion.h"

#include <optional>

namespace graphics::directx12 {

class EngineModelTransforms;

// Development model callback for a forward scene target. The complete
// backend must route other material families before exposing this dispatch.
class EngineForwardModels {
public:
	enum class ClipDepth { OpenGL, ZeroToOne };
	struct ShaderPair { D3D12_SHADER_BYTECODE vertex, pixel; };
	// Audited optional MRT bytecode. Underlying storage outlives this adapter.
	struct MotionShaders {
		StockShaderPair ordinary, batched, hull, batchedHull, csm, batchedCsm;
	};
	struct TemporalPoseDiagnostic {
		TemporalMatrix sourcePrior{}, stagedPrior{};
		bool usedAcceptedPose = false;
	};
	using PoseObserver = std::function<void(const TemporalPoseDiagnostic&)>;
	using BatchRowObserver = std::function<void(const TemporalBatchRowDiagnostic&)>;
	struct Frame {
		const SwapChain::Recording& recording;
		FrameUpload& upload;
		FrameDescriptors& descriptors;
		ForwardModel::Target target;
		DXGI_FORMAT colorFormat;
		DXGI_FORMAT depthFormat;
		ClipDepth sourceClipDepth;
		BOOL frontCounterClockwise;
		bool coverageAlpha = false;
		bool flipClipY = false;
		bool colorWritesEnabled = true;
		int globalStencilMode = GR_STENCIL_NONE;
		bool hullOptics = false;
		std::optional<ShadowCascades::SampledDepth> shadowDepth = std::nullopt;
		bool allowMissingShadowDepth = false;
		struct TemporalRaster {
			float jitterU, jitterV, mipLodBias;
			bool* wroteModel = nullptr;
			TemporalMatrix capturedWorldClip{};
			const TemporalMatrix* acceptedWorldClip = nullptr;
			TemporalObjectHistory* objectHistory = nullptr;
			const PoseObserver* poseObserver = nullptr;
			const BatchRowObserver* batchRowObserver = nullptr;
		};
		std::optional<TemporalRaster> temporalRaster = std::nullopt;
		// Only supplied for an explicitly selected ordinary world forward
		// scope; preview, cockpit/hull and temporal diagnostics keep CSM.
		std::optional<ForwardModel::RayScene> forwardRayShadow = std::nullopt;
	};
	using ActiveFrame = std::function<std::optional<Frame>()>;
	using SceneSource = std::function<std::optional<ForwardModel::SceneSample>()>;

	EngineForwardModels(ID3D12Device* device, BufferStore& buffers, EngineUniforms& uniforms,
		EngineBitmaps& bitmaps, ShaderPair diffuse, ShaderPair diffuseHdr, ShaderPair lit, ShaderPair litHdr,
		ActiveFrame activeFrame, EngineModelTransforms* transforms = nullptr, SceneSource sceneSource = {},
		const MotionShaders* motionShaders = nullptr);
	void install(screen& dispatch);

private:
	struct Cached {
		vertex_layout layout;
		std::size_t stride;
		ForwardModel::Format format;
		bool hdr, lit, fog;
		std::unique_ptr<ForwardModel> pipeline;
	};
	const ForwardModel& pipeline(const vertex_buffer& mesh, const ForwardModel::Format& format, bool hdr, bool lit, bool fog);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	EngineUniforms& _uniforms;
	EngineBitmaps& _bitmaps;
	const D3D12_FILTER _textureFilter;
	struct ShaderStorage { std::vector<std::uint8_t> vertex, pixel; };
	ShaderStorage _diffuse, _diffuseHdr, _lit, _litHdr;
	ActiveFrame _activeFrame;
	EngineModelTransforms* _transforms;
	SceneSource _sceneSource;
	MotionShaders _motionShaders;
	std::vector<Cached> _pipelines;
};

} // namespace graphics::directx12
