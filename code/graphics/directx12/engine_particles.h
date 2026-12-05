#pragma once

#include "engine_batched_sprites.h"
#include "engine_bitmaps.h"
#include "geometry.h"
#include "scene_targets.h"
#include "shader_layout.h"
#include "shader_pack.h"

#include <map>

namespace graphics::directx12 {

// Stock color-only soft particles for the non-temporal forward scene. The
// caller opens/closes the sampled-depth scope around each draw.
class EngineParticles {
public:
	struct TemporalCoverage {
		SceneTargets::ParticleMaskHandles masks;
		float jitterU, jitterV;
	};
	EngineParticles(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps,
		StockShaderPair temporal = {});
	void draw(const SwapChain::Recording& recording, FrameUpload& upload, FrameDescriptors& descriptors,
		const SceneTargets::WritableViews& target, D3D12_RECT clip, bool openGlClipDepth, bool hdr,
		const SceneTargets::SampledColor& depth, particle_material& material, primitive_type topology,
		const vertex_layout& layout, int first, int count, gr_buffer_handle vertices,
		const EngineBatchedSprites::EntryLayer* entryLayer = nullptr, const TemporalCoverage* coverage = nullptr);

private:
	ID3D12PipelineState* pipeline(const InputAssembly& input, gr_alpha_blend mode, bool layered, bool temporal);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	EngineBitmaps& _bitmaps;
	ShaderLayout _layout;
	StockShaderPair _shader, _layerShader, _temporal;
	std::map<std::vector<UINT>, Microsoft::WRL::ComPtr<ID3D12PipelineState>> _pipelines;
};

} // namespace graphics::directx12
