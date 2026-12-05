#pragma once

#include "geometry.h"
#include "scene_targets.h"
#include "shader_layout.h"
#include "shader_pack.h"

#include <unordered_map>

struct AlcubierreBubbleView;

namespace graphics::directx12 {

// Stock pass 1 only: ray direction/depth/frequency map, not a scene color
// output or a substitute for the direct fallback. Reuse on one ordered queue.
class EngineAdaptiveLensMap {
public:
	static constexpr DXGI_FORMAT Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	EngineAdaptiveLensMap(ID3D12Device* device, BufferStore& buffers);

	// The caller rebinds its prior outputs after the independent map pass.
	void write(const SwapChain::Recording& recording, FrameUpload& upload, FrameDescriptors& descriptors,
		bool openGlClipDepth, distortion_material& material, primitive_type type, const vertex_layout& layout,
		int first, int count, gr_buffer_handle vertices);
	// The next draw may sample the most recent successfully recorded map
	// on the same list and upload ticket only, before another write.
	std::optional<SceneTargets::SampledColor> sampled(const SwapChain::Recording& recording, FrameUpload& upload,
		const distortion_material* forResolve = nullptr) const;

private:
	void ensure(UINT width, UINT height);
	ID3D12PipelineState* pipeline(const InputAssembly& input);

	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	ShaderLayout _layout;
	StockShaderPair _shader;
	std::unordered_map<UINT, Microsoft::WRL::ComPtr<ID3D12PipelineState>> _pipelines;
	Microsoft::WRL::ComPtr<ID3D12Resource> _map;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _rtv;
	std::shared_ptr<const FrameUpload::Ticket> _ready;
	ID3D12GraphicsCommandList* _readyList = nullptr;
	const AlcubierreBubbleView* _readyBubble = nullptr;
	int _readyEffort = 0;
};

} // namespace graphics::directx12
