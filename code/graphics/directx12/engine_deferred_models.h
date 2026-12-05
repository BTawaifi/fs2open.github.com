#pragma once

#include "engine_bitmaps.h"
#include "engine_forward_models.h"
#include "engine_uniforms.h"
#include "engine_model_transforms.h"
#include "forward_model.h"
#include "geometry.h"
#include "scene_targets.h"
#include "shader_pack.h"

#include <map>

namespace graphics::directx12 {

// Private native G-buffer geometry for the stock diffuse HDR
// permutation. Does not advertise deferred lighting capability.
class EngineDeferredModels {
public:
	// Audited optional MRT bytecode. Underlying storage outlives this adapter.
	struct MotionShaders { StockShaderPair ordinary, batched; };

	EngineDeferredModels(ID3D12Device* device, BufferStore& buffers, EngineUniforms& uniforms, EngineBitmaps& bitmaps,
		EngineModelTransforms& transforms, const MotionShaders* motionShaders = nullptr);
	void draw(const SwapChain::Recording& recording, FrameUpload& upload, FrameDescriptors& descriptors,
		const SceneTargets::DeferredGeometryViews& target, const D3D12_VIEWPORT& viewport, D3D12_RECT scissor,
		bool openGlClipDepth, BOOL frontCounterClockwise, const model_material& material,
		const indexed_vertex_source& source, const vertex_buffer& mesh, std::size_t group, bool deferredShadows = false,
		const EngineForwardModels::Frame::TemporalRaster* temporal = nullptr);

private:
	const ForwardModel& pipeline(const InputAssembly& input, const model_material& material, BOOL frontCounterClockwise,
		bool batched, bool normalSpec, bool ambient, bool glow, bool unlit, bool dynamic, bool motion, UINT samples);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	EngineUniforms& _uniforms;
	EngineBitmaps& _bitmaps;
	const D3D12_FILTER _textureFilter;
	EngineModelTransforms& _transforms;
	StockShaderPair _shader;
	MotionShaders _motionShaders;
	std::map<std::vector<UINT>, std::unique_ptr<ForwardModel>> _pipelines;
};

} // namespace graphics::directx12
