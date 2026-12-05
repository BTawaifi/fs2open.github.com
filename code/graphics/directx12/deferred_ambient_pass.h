#pragma once

#include "scene_targets.h"
#include "shader_layout.h"

struct vec3d;
struct matrix4;

namespace graphics::directx12 {

struct DeferredEnvironment {
	SceneTargets::SampledColor reflection, irradiance;
	const matrix4& textureMatrix;
};

// Stock unshadowed ambient, optionally with IBL, over emissive in the HDR composite.
class DeferredAmbientPass {
public:
	explicit DeferredAmbientPass(ID3D12Device* device, bool environment = false);
	void draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const vec3d& ambientRgb, float nearPlane,
		const DeferredEnvironment* environment = nullptr, const SceneTargets::SampledColor* rayAo = nullptr) const;

private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	bool _environment;
	ShaderLayout _layout;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pipeline;
	mutable std::unique_ptr<ShaderLayout> _aoLayout;
	mutable Microsoft::WRL::ComPtr<ID3D12PipelineState> _aoPipeline;
};

} // namespace graphics::directx12
