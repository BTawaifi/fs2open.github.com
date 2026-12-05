#pragma once

#include "frame_upload.h"
#include <cstddef>

namespace graphics::directx12 {

class FrameDescriptors;
class FullscreenPass;

// First native texture path: one-plane 2D/array textures, including block-
// compressed bitmap formats. State is uniform across subresources at the
// boundaries of an upload. Single-layer render targets reuse the array SRV.
class TextureUpload {
public:
	struct Source {
		const void* pixels;
		UINT64 rowPitch;
		UINT64 sizeBytes;
	};

	TextureUpload(ID3D12Device* device, UINT width, UINT height, UINT16 layers, UINT16 levels, DXGI_FORMAT format,
		bool renderTarget = false, bool cube = false);
	TextureUpload(const TextureUpload&) = delete;
	TextureUpload& operator=(const TextureUpload&) = delete;

	// Queue an upload in the current frame. State and resource ownership are
	// journaled until ExecuteCommandLists; a dropped recording never changes
	// the last submitted texture state.
	void recordUpload(ID3D12GraphicsCommandList* list, FrameUpload& upload, const Source* sources, UINT count);
	// Render targets begin and end each submitted recording in shader-read
	// state. The bridge must end an active target before submitting or abandon
	// it when discarding. CPU-only RTV descriptors are copied during recording.
	D3D12_CPU_DESCRIPTOR_HANDLE beginRendering(ID3D12GraphicsCommandList* list, FrameUpload& upload, UINT layer = 0, UINT mip = 0);
	void endRendering(ID3D12GraphicsCommandList* list);
	void generateMips(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const FullscreenPass& downsample, UINT layer);
	void abandonRendering() noexcept { _rendering = nullptr; }
	void prepareSampling(ID3D12GraphicsCommandList* list, FrameUpload& upload);
	void createArrayView(D3D12_CPU_DESCRIPTOR_HANDLE destination) const;
	void createCubeView(D3D12_CPU_DESCRIPTOR_HANDLE destination) const;
	D3D12_SHADER_RESOURCE_VIEW_DESC describeCube() const;
	bool isCube() const noexcept { return _cube; }

	ID3D12Resource* resource() const noexcept { return _texture.Get(); }
	bool available(const FrameUpload& upload) const noexcept;
	UINT layerCount() const noexcept { return _desc.DepthOrArraySize; }

private:
	D3D12_CPU_DESCRIPTOR_HANDLE rtvFor(UINT subresource) const noexcept;
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	Microsoft::WRL::ComPtr<ID3D12Resource> _texture;
	D3D12_RESOURCE_DESC _desc{};
	std::shared_ptr<const FrameUpload::Ticket> _lastUpload;
	bool _previouslySubmitted = false;
	bool _cube = false;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _rtvHeap;
	Microsoft::WRL::ComPtr<ID3D12Resource> _mipScratch;
	UINT _renderSubresource = 0;
	ID3D12GraphicsCommandList* _rendering = nullptr;
};

// An immutable native Texture3D subresource. Alignment affects staging only.
class TextureVolume {
public:
	struct Source { const void* pixels; UINT64 rowPitch, slicePitch, sizeBytes; };
	TextureVolume(ID3D12Device* device, UINT width, UINT height, UINT16 depth);
	void recordUpload(ID3D12GraphicsCommandList* list, FrameUpload& upload, const Source& source);
	bool available(const FrameUpload& upload) const noexcept;
	bool submitted() const noexcept { return _ticket && _ticket->state == FrameUpload::SubmissionState::Submitted; }
	ID3D12Resource* resource() const noexcept { return _resource.Get(); }
	static D3D12_SHADER_RESOURCE_VIEW_DESC describe() noexcept;
private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	Microsoft::WRL::ComPtr<ID3D12Resource> _resource;
	std::shared_ptr<const FrameUpload::Ticket> _ticket;
};

} // namespace graphics::directx12
