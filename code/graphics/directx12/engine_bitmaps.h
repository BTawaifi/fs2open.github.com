#pragma once

#include "texture_upload.h"

#include <unordered_map>

struct bitmap;
struct screen;

namespace graphics::directx12 {

// VFS/bitmap manager decodes assets through existing engine code. This table
// stages those decoded CPU bytes and publishes native Array SRVs for draws.
class EngineBitmaps {
public:
	explicit EngineBitmaps(ID3D12Device* device);
	void install(screen& target);
	const TextureUpload& resolve(int bitmap, bool alphaMask, const SwapChain::Recording& frame, FrameUpload& upload);
	bool stage(int handle, const bitmap& data);

private:
	struct Level {
		std::size_t offset, pitch, size;
	};
	struct Image {
		unsigned signature = 0;
		UINT width = 0, height = 0;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		std::vector<std::uint8_t> bytes;
		std::vector<Level> levels;
		std::unique_ptr<TextureUpload> native;
	};
	bool remember(int handle, bool alphaMask, Image image);
	void stageMask(int handle, const bitmap& data);
	const TextureUpload& uploadImage(Image& image, const SwapChain::Recording& frame, FrameUpload& upload);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	// Alpha mask and color interpretations must not alias the same native
	// texture, even when the bitmap manager uses the same logical handle.
	std::array<std::unordered_map<int, Image>, 2> _images;
	Image _white;
};

} // namespace graphics::directx12
