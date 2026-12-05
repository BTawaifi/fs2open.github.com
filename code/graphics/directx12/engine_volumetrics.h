#pragma once

#include "scene_targets.h"
#include "shader_layout.h"
#include "shader_pack.h"
#include "texture_upload.h"

class volumetric_nebula;
namespace graphics::generic_data { struct volumetric_fog_data; }

namespace graphics::directx12 {

class EngineVolumetrics {
public:
	explicit EngineVolumetrics(ID3D12Device* device);
	void draw(const SwapChain::Recording& frame, FrameUpload& upload, FrameDescriptors& descriptors,
		const SceneTargets::VolumetricViews& target, const SceneTargets::SampledColor& volume,
		const SceneTargets::SampledColor* noise, bool smoothEdges,
		const generic_data::volumetric_fog_data& data, const FullscreenPass& copy);
	static generic_data::volumetric_fog_data stockData(const volumetric_nebula& nebula);
private:
	ID3D12PipelineState* pipeline(bool smoothEdges, bool noise);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	ShaderLayout _layout;
	std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>, 4> _pipelines;
	std::unique_ptr<TextureUpload> _emissive;
};

}
