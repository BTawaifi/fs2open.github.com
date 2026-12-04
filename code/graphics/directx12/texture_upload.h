#pragma once

#include "frame_upload.h"
#include <cstddef>

namespace graphics::directx12 {

// First native texture path: one-plane 2D/array textures, including block-
// compressed bitmap formats. State is uniform across subresources at the
// boundaries of an upload; depth/render-target paths are separate.
class TextureUpload {
public:
	struct Source {
		const void* pixels;
		UINT64 rowPitch;
		UINT64 sizeBytes;
	};

	TextureUpload(ID3D12Device* device, UINT width, UINT height, UINT16 layers, UINT16 levels, DXGI_FORMAT format);
	TextureUpload(const TextureUpload&) = delete;
	TextureUpload& operator=(const TextureUpload&) = delete;

	// Copy data into this frame's owned upload pages and record the copies. The
	// receiving texture must stay live until the frame's fence completes. If the
	// caller discards the list, it must discard this texture or locate its last
	// submitted state and restore it before any later recording.
	void recordUpload(ID3D12GraphicsCommandList* list, FrameUpload& upload, const Source* sources, UINT count);
	void createArrayView(D3D12_CPU_DESCRIPTOR_HANDLE destination) const;

	ID3D12Resource* resource() const noexcept { return _texture.Get(); }
	bool hasRecordedUpload() const noexcept { return _recordedUpload; }
	UINT layerCount() const noexcept { return _desc.DepthOrArraySize; }

private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	Microsoft::WRL::ComPtr<ID3D12Resource> _texture;
	D3D12_RESOURCE_DESC _desc{};
	bool _recordedUpload = false;
};

} // namespace graphics::directx12
