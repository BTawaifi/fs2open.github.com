#pragma once

#include "frame_upload.h"
#include <cstddef>

namespace graphics::directx12 {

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
	D3D12_CPU_DESCRIPTOR_HANDLE beginRendering(ID3D12GraphicsCommandList* list, FrameUpload& upload);
	void endRendering(ID3D12GraphicsCommandList* list);
	void abandonRendering() noexcept { _rendering = nullptr; }
	void prepareSampling(ID3D12GraphicsCommandList* list, FrameUpload& upload);
	void createArrayView(D3D12_CPU_DESCRIPTOR_HANDLE destination) const;
	void createCubeView(D3D12_CPU_DESCRIPTOR_HANDLE destination) const;

	ID3D12Resource* resource() const noexcept { return _texture.Get(); }
	bool available(const FrameUpload& upload) const noexcept;
	UINT layerCount() const noexcept { return _desc.DepthOrArraySize; }

private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	Microsoft::WRL::ComPtr<ID3D12Resource> _texture;
	D3D12_RESOURCE_DESC _desc{};
	std::shared_ptr<const FrameUpload::Ticket> _lastUpload;
	bool _previouslySubmitted = false;
	bool _cube = false;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _rtvHeap;
	ID3D12GraphicsCommandList* _rendering = nullptr;
};

} // namespace graphics::directx12
