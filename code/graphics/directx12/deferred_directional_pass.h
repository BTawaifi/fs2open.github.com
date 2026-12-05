#pragma once

#include "scene_targets.h"
#include "shader_layout.h"

struct vec3d;

namespace graphics::directx12 {

// Stock unshadowed directional BRDF pass over the HDR deferred composite.
// The direction is in view space and points from the surface toward the light.
class DeferredDirectionalPass {
public:
	explicit DeferredDirectionalPass(ID3D12Device* device);
	void draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const vec3d& diffuseRgb,
		const vec3d& viewDirectionToLight, float nearPlane) const;

private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	ShaderLayout _layout;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pipeline;
};

} // namespace graphics::directx12
