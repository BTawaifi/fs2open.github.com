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

// Stock unshadowed local light volumes use the stock indexed sphere or cylinder.
// Each type uses its own scoped stock shader pipeline.
class DeferredPointPass {
public:
	explicit DeferredPointPass(ID3D12Device* device);
	void draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
		const vec3d& diffuseColor, float radius, float sourceRadius, float nearPlane, bool openGlClipDepth);

	void drawRayTracedPoint(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
		const vec3d& diffuseColor, float radius, float sourceRadius, float nearPlane, bool openGlClipDepth,
		const SceneTargets::SampledColor& visibility);

	void drawCone(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
		const vec3d& diffuseColor, float radius, const vec3d& coneDir, float coneAngle, float coneInnerAngle,
		bool dualCone, float nearPlane, bool openGlClipDepth);

	void drawRayTracedCone(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
		const vec3d& diffuseColor, float radius, const vec3d& coneDir, float coneAngle, float coneInnerAngle,
		bool dualCone, float nearPlane, bool openGlClipDepth, const SceneTargets::SampledColor& visibility);

	// lightMatrices places the cylinder at the extended origin using the stock tube orientation.
	void drawTube(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
		const vec3d& diffuseColor, float radius, float sourceRadius, float segmentLength,
		float nearPlane, bool openGlClipDepth);

	void drawRayTracedTube(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
		const vec3d& diffuseColor, float radius, float sourceRadius, float segmentLength,
		float nearPlane, bool openGlClipDepth, const SceneTargets::SampledColor& visibility);

private:
	struct VolumeMesh {
		int vertexBuffer;
		int indexBuffer;
		UINT indexCount;
	};

	void drawVolume(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
		deferred_light_data light, float nearPlane, bool openGlClipDepth,
		ID3D12PipelineState* pipeline, const VolumeMesh& mesh,
		const SceneTargets::SampledColor* visibility = nullptr);

	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore _geometry;
	ShaderLayout _layout;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pointPipeline, _conePipeline, _tubePipeline;
	VolumeMesh _sphere, _cylinder;
	std::unique_ptr<ShaderLayout> _rayLocalLayout;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _rayPointPipeline, _rayConePipeline, _rayTubePipeline;
};

} // namespace graphics::directx12
