#pragma once

#include "engine_model_transforms.h"
#include "engine_uniforms.h"
#include "shader_layout.h"
#include "shader_pack.h"
#include "shadow_cascades.h"

#include <map>

namespace graphics::directx12 {

// Stock indexed depth-only caster. Array slices are selected natively.
class EngineShadowCaster {
public:
	EngineShadowCaster(ID3D12Device*, BufferStore&, EngineUniforms&, EngineModelTransforms&);
	void draw(const SwapChain::Recording&, FrameUpload&, FrameDescriptors&, ShadowCascades&, bool openGLClip,
		gr_buffer_handle, std::size_t offset, std::size_t bytes, const vertex_buffer&, const indexed_vertex_source&,
		std::size_t group);
private:
	ID3D12PipelineState* pipeline(const InputAssembly&);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	EngineUniforms& _uniforms;
	EngineModelTransforms& _transforms;
	ShaderLayout _layout;
	StockShaderPair _shaders;
	std::map<std::array<UINT, 3>, Microsoft::WRL::ComPtr<ID3D12PipelineState>> _pipelines;
};

} // namespace graphics::directx12
