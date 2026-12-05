#pragma once

#include "buffer_store.h"
#include "scene_targets.h"
#include "shader_layout.h"

struct vec3d;

namespace graphics {
struct matrix_uniforms;
}

namespace graphics::directx12 {

// Stock unshadowed point volume, including the stock indexed sphere and
// the shader's finite source radius. Does not enable other light classes.
class DeferredPointPass {
public:
	explicit DeferredPointPass(ID3D12Device* device);
	void draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
		const vec3d& diffuseColor, float radius, float sourceRadius, float nearPlane, bool openGlClipDepth);

private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore _geometry;
	ShaderLayout _layout;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pipeline;
	int _vertexBuffer, _indexBuffer;
	UINT _indexCount;
};

} // namespace graphics::directx12
