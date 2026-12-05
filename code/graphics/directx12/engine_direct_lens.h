#pragma once

#include "geometry.h"
#include "scene_targets.h"
#include "shader_layout.h"
#include "shader_pack.h"

namespace graphics::directx12 {

class EngineBitmaps;

// The stock Alcubierre direct ray pass (pass 0). The caller owns scene
// capture ordering and supplies the active environment handle if available.
class EngineDirectLens {
public:
	EngineDirectLens(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps);

	void draw(const SwapChain::Recording& recording, FrameUpload& upload, FrameDescriptors& descriptors,
		const SceneTargets::WritableViews& target, D3D12_RECT scissor, bool openGlClipDepth,
		const SceneTargets::SampledColor& source, distortion_material& material, primitive_type type,
		const vertex_layout& layout, int first, int count, gr_buffer_handle vertices, int environmentBitmap = -1);

private:
	ID3D12PipelineState* pipeline(const InputAssembly& input);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	EngineBitmaps& _bitmaps;
	ShaderLayout _layout;
	StockShaderPair _shader;
	int _rejectedCube = -1;
	unsigned _rejectedCubeSignature = 0;
	std::unordered_map<UINT, Microsoft::WRL::ComPtr<ID3D12PipelineState>> _pipelines;
};

} // namespace graphics::directx12
