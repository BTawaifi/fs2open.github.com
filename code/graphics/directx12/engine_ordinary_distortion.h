#pragma once

#include "engine_bitmaps.h"
#include "geometry.h"
#include "scene_targets.h"
#include "shader_layout.h"
#include "shader_pack.h"
#include <map>

namespace graphics::directx12 {

// Stock non-thruster scene distortion. Noise-map thrusters and the
// separate Alcubierre lens material are not supported by this pass.
class EngineOrdinaryDistortion {
public:
	EngineOrdinaryDistortion(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps);
	void draw(const SwapChain::Recording& recording, FrameUpload& upload, FrameDescriptors& descriptors,
		const SceneTargets::WritableViews& target, D3D12_RECT scissor, bool openGlClipDepth,
		const SceneTargets::SampledColor& source, distortion_material& material, primitive_type type,
		const vertex_layout& layout, int first, int count, gr_buffer_handle vertices);

private:
	ID3D12PipelineState* pipeline(const InputAssembly& input);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	EngineBitmaps& _bitmaps;
	ShaderLayout _layout;
	StockShaderPair _shader;
	std::map<std::array<UINT, 3>, Microsoft::WRL::ComPtr<ID3D12PipelineState>> _pipelines;
};

} // namespace graphics::directx12
