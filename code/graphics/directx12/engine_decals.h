#pragma once

#include "engine_bitmaps.h"
#include "engine_uniforms.h"
#include "scene_targets.h"
#include "shader_layout.h"
#include "shader_pack.h"

namespace graphics::directx12 {

// Stock instanced box decals in the deferred G-buffer.
class EngineDecals {
public:
	EngineDecals(ID3D12Device* device, BufferStore& buffers, EngineUniforms& uniforms, EngineBitmaps& bitmaps);
	void draw(const SwapChain::Recording& frame, FrameUpload& upload, FrameDescriptors& descriptors,
		const SceneTargets::DecalViews& target, const D3D12_RECT& clip, bool openGlDepth, const decal_material& material,
		primitive_type type, const vertex_layout& layout, int count, const indexed_vertex_source& source,
		gr_buffer_handle instanceBuffer, int instances);
private:
	ID3D12PipelineState* pipeline(bool sceneNormal, bool additiveDiffuse, bool additiveEmissive);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	EngineUniforms& _uniforms;
	EngineBitmaps& _bitmaps;
	ShaderLayout _layout;
	std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>, 8> _pipelines;
};

}
