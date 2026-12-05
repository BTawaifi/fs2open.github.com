#pragma once

#include "geometry.h"
#include "scene_targets.h"
#include "shader_layout.h"
#include "shader_pack.h"

#include <unordered_map>

struct AlcubierreBubbleView;

namespace graphics::directx12 {

// Private stock map writer: pass 1 stores ray transport, pass 3 stores exact
// entry depth. Each instance has its own output and recording lease; callers
// keep a separate instance per live entry map. Reuse on one ordered queue.
class EngineAdaptiveLensMap {
public:
	static constexpr DXGI_FORMAT Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	enum class Kind { Transport, EntryDepth };
	EngineAdaptiveLensMap(ID3D12Device* device, BufferStore& buffers, Kind kind = Kind::Transport);

	// The caller rebinds its prior outputs after the independent map pass.
	void write(const SwapChain::Recording& recording, FrameUpload& upload, FrameDescriptors& descriptors,
		bool openGlClipDepth, distortion_material& material, primitive_type type, const vertex_layout& layout,
		int first, int count, gr_buffer_handle vertices);
	// The next draw may sample the most recent successfully recorded map
	// on the same list and upload ticket only, before another write. A
	// forResolve material qualifies only transport, never an entry-depth map.
	std::optional<SceneTargets::SampledColor> sampled(const SwapChain::Recording& recording, FrameUpload& upload,
		const distortion_material* forResolve = nullptr) const;
	// Pass 4 requires proof that the separate full-resolution exact-depth
	// map exists, but the resolve shader does not sample that texture.
	bool entryReady(const SwapChain::Recording& recording, const FrameUpload& upload,
		const AlcubierreBubbleView& bubble, UINT width, UINT height) const noexcept;

private:
	bool ready(const SwapChain::Recording& recording, const FrameUpload& upload) const noexcept;
	void ensure(UINT width, UINT height);
	ID3D12PipelineState* pipeline(const InputAssembly& input);

	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	BufferStore& _buffers;
	ShaderLayout _layout;
	const Kind _kind;
	StockShaderPair _shader;
	std::unordered_map<UINT, Microsoft::WRL::ComPtr<ID3D12PipelineState>> _pipelines;
	Microsoft::WRL::ComPtr<ID3D12Resource> _map;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _rtv;
	struct UnavailableExtent { UINT width, height; HRESULT reason; };
	std::optional<UnavailableExtent> _unavailable;
	std::shared_ptr<const FrameUpload::Ticket> _ready;
	ID3D12GraphicsCommandList* _readyList = nullptr;
	const AlcubierreBubbleView* _readyBubble = nullptr;
	int _readyEffort = 0;
};

} // namespace graphics::directx12
