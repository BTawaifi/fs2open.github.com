#pragma once

#include "buffer_store.h"
#include "scene_targets.h"
#include "shader_layout.h"

struct vec3d;

namespace graphics {
struct matrix_uniforms;
struct deferred_light_data;
}

namespace graphics::directx12 {

// Stock unshadowed point and cone volumes share the stock indexed sphere.
// Each type uses its own scoped stock shader pipeline.
class DeferredPointPass {
public:
	explicit DeferredPointPass(ID3D12Device* device);
	void draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
		const vec3d& diffuseColor, float radius, float sourceRadius, float nearPlane, bool openGlClipDepth);

	void drawCone(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
		const vec3d& diffuseColor, float radius, const vec3d& coneDir, float coneAngle, float coneInnerAngle,
		bool dualCone, float nearPlane, bool openGlClipDepth);

private:
	void drawVolume(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
		deferred_light_data light, float nearPlane, bool openGlClipDepth, ID3D12PipelineState* pipeline);

	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore _geometry;
	ShaderLayout _layout;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pointPipeline, _conePipeline;
	int _vertexBuffer, _indexBuffer;
	UINT _indexCount;
};

} // namespace graphics::directx12
