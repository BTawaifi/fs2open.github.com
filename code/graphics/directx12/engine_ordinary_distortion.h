#pragma once

#include "engine_bitmaps.h"
#include "geometry.h"
#include "scene_targets.h"
#include "shader_layout.h"
#include "shader_pack.h"
#include <map>

namespace graphics::directx12 {

// Stock screen-space distortion, including animated noise-map thrusters.
// Alcubierre uses a distinct pipeline.
class EngineOrdinaryDistortion {
public:
	EngineOrdinaryDistortion(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps);
	void advanceNoise(float frameTime);
	void draw(const SwapChain::Recording& recording, FrameUpload& upload, FrameDescriptors& descriptors,
		const SceneTargets::WritableViews& target, D3D12_RECT scissor, bool openGlClipDepth,
		const SceneTargets::SampledColor& source, distortion_material& material, primitive_type type,
		const vertex_layout& layout, int first, int count, gr_buffer_handle vertices);

private:
	ID3D12PipelineState* pipeline(const InputAssembly& input, bool thruster);
	void bindNoise(const SwapChain::Recording& recording, FrameUpload& upload, D3D12_CPU_DESCRIPTOR_HANDLE slot);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	EngineBitmaps& _bitmaps;
	ShaderLayout _layout;
	StockShaderPair _shader, _thrusterShader;
	std::map<std::vector<UINT>, Microsoft::WRL::ComPtr<ID3D12PipelineState>> _pipelines;
	static constexpr UINT NoiseSize = 32;
	std::array<std::uint8_t, NoiseSize * NoiseSize * 4> _noise{};
	std::unique_ptr<TextureUpload> _noiseImage;
	std::uint32_t _noiseState = 0xeb6d7aa1u;
	float _noiseTimer = 0.0f;
};

} // namespace graphics::directx12
