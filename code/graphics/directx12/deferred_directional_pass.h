#pragma once

#include "scene_targets.h"
#include "shader_layout.h"
#include "shadow_cascades.h"
#include "graphics/util/uniform_structs.h"

struct vec3d;

namespace graphics::directx12 {

struct DeferredDirectionalShadow {
	static constexpr UINT MaxCascades = 8;
	struct CascadeConstants {
		graphics::shadow_cascade_static_data common{};
		matrix4 projections[MaxCascades]{};
		float distances[MaxCascades]{};
		float smoothness[MaxCascades]{};
		float penumbra[MaxCascades]{};
	};
	ShadowCascades::SampledDepth depth{};
	matrix4 inverseView{};
	CascadeConstants cascades{};
	static std::size_t stockParameterBytes(UINT layers);
	static DeferredDirectionalShadow fromStock(const ShadowCascades::SampledDepth&, const matrix4& inverseView,
		const void* constants, std::size_t bytes, bool openGLClip);
};

// Stock unshadowed directional BRDF pass over the HDR deferred composite.
// The direction is in view space and points from the surface toward the light.
class DeferredDirectionalPass {
public:
	explicit DeferredDirectionalPass(ID3D12Device* device);
	void draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const vec3d& diffuseRgb,
		const vec3d& viewDirectionToLight, float nearPlane, const DeferredDirectionalShadow* shadow = nullptr) const;

private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	ShaderLayout _layout;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pipeline;
	mutable std::unique_ptr<ShaderLayout> _shadowLayout;
	mutable Microsoft::WRL::ComPtr<ID3D12PipelineState> _shadowPipeline;
};

} // namespace graphics::directx12
