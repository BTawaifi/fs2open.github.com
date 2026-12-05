#pragma once

#include "scene_targets.h"
#include "shader_layout.h"

struct vec3d;

namespace graphics::directx12 {

// Stock no-IBL, no-RTAO ambient term, added over emissive in the HDR
// deferred composite. Other light kinds and fog are separate passes.
class DeferredAmbientPass {
public:
	explicit DeferredAmbientPass(ID3D12Device* device);
	void draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const vec3d& ambientRgb, float nearPlane) const;

private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	ShaderLayout _layout;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pipeline;
};

} // namespace graphics::directx12
