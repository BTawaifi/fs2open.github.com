#pragma once

#include "fullscreen_pass.h"

namespace graphics::directx12 {

// Frozen, pre-gamma composition independent of the window and swap chain.
class SavedFrame {
public:
	std::optional<FullscreenPass::Source> source(FrameUpload& upload) const;
	bool discarded() const noexcept {
		return _ticket && _ticket->state == FrameUpload::SubmissionState::Discarded;
	}

private:
	friend class CompositionTarget;
	SavedFrame() = default;
	Microsoft::WRL::ComPtr<ID3D12Resource> _image;
	std::shared_ptr<const FrameUpload::Ticket> _ticket;
};

// SDR display-referred scene + overlays, before the final user gamma slider.
// Owned by the viewport, never a DXGI image. Release only after draining work
// on the ordered direct queue. Each submitted pass returns to sample state.
class CompositionTarget {
public:
	static constexpr DXGI_FORMAT Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	static constexpr DXGI_FORMAT DepthFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;

	CompositionTarget(ID3D12Device* device, UINT width, UINT height);
	CompositionTarget(const CompositionTarget&) = delete;
	CompositionTarget& operator=(const CompositionTarget&) = delete;

	void begin(ID3D12GraphicsCommandList* list, bool clear = true);
	// Reopen the same composition after a synchronous prefix readback.
	void resumeAfterReadback(ID3D12GraphicsCommandList* list);
	FullscreenPass::Target writable(ID3D12GraphicsCommandList* list) const;
	// Lazy attachment: ordinary menus/HUD do not allocate or clear depth.
	D3D12_CPU_DESCRIPTOR_HANDLE useDepth(ID3D12GraphicsCommandList* list);
	D3D12_CPU_DESCRIPTOR_HANDLE activeDepth() const noexcept;
	// Captures current open composition or the previous closed composition.
	// Caller verifies the latter was initialized by a prior submission.
	std::unique_ptr<SavedFrame> captureSaved(ID3D12GraphicsCommandList* list, FrameUpload& upload) const;
	FullscreenPass::Source end(ID3D12GraphicsCommandList* list);
	// For a command list that is discarded, never submitted.
	void abandon() noexcept { _active = nullptr; }

private:
	void barrier(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _heap, _depthHeap;
	Microsoft::WRL::ComPtr<ID3D12Resource> _image, _depth;
	ID3D12GraphicsCommandList* _active = nullptr;
	UINT _width, _height;
	bool _depthCleared = false;
};

} // namespace graphics::directx12
