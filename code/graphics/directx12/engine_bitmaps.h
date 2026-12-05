#pragma once

#include "texture_upload.h"

#include <unordered_map>

struct bitmap;
struct bitmap_entry;
struct screen;

namespace graphics::directx12 {

// VFS/bitmap manager decodes assets through existing engine code. This table
// stages those decoded CPU bytes and publishes native Array SRVs for draws.
class EngineBitmaps {
public:
	explicit EngineBitmaps(ID3D12Device* device);
	~EngineBitmaps();
	void install(screen& target);
	const TextureUpload& resolve(int bitmap, bool alphaMask, const SwapChain::Recording& frame, FrameUpload& upload);
	// Stock batches use the base bitmap key with a per-vertex slice.
	UINT arrayLayerCount(int handle) const;
	const TextureUpload& resolveArray(int handle, const SwapChain::Recording& frame, FrameUpload& upload);
	const TextureUpload& resolveCube(int handle, const SwapChain::Recording& frame, FrameUpload& upload);
	bool stage(int handle, const bitmap& data);
	void beginPreload(ID3D12CommandQueue* queue);
	int preload(int handle, int alphaMask);
	void flushPreloadBeforeRender();
	void endPreload();

	struct RenderTarget {
		D3D12_CPU_DESCRIPTOR_HANDLE rtv, dsv;
		DXGI_FORMAT format;
		UINT width, height;
	};
	bool canRenderTo(int handle, int face) const;
	RenderTarget beginTarget(int handle, const SwapChain::Recording& frame, FrameUpload& upload);
	void endTarget(const SwapChain::Recording& frame);
	void abandonTarget() noexcept;

	static constexpr DXGI_FORMAT TargetDepthFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;

private:
	struct Level {
		std::size_t offset, pitch, size;
	};
	struct Image {
		unsigned signature = 0;
		std::uint64_t revision = 0;
		bool streamed = false;
		UINT width = 0, height = 0;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		std::vector<std::uint8_t> bytes;
		std::vector<Level> levels;
		std::unique_ptr<TextureUpload> native;
	};
	struct ImageArray {
		std::vector<std::uint64_t> revisions;
		std::unique_ptr<TextureUpload> native;
	};
	struct PreloadBatch;
	void reapPreloads();
	void drainPreloads() noexcept;
	struct TargetImage {
		std::unique_ptr<TextureUpload> color;
		Microsoft::WRL::ComPtr<ID3D12Resource> depth;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dsv;
		std::shared_ptr<const FrameUpload::Ticket> depthInitialized;
		DXGI_FORMAT format;
		UINT width, height;
	};
	int makeTarget(int handle, int* width, int* height, int* bpp, int* levels, int flags);
	void updateTexture(int handle, int bpp, const std::uint8_t* data, int width, int height);
	bool remember(int handle, bool alphaMask, Image image);
	void stageMask(int handle, const bitmap& data);
	void stagePcxVariant(int handle, const bitmap_entry& entry, bool alphaMask);
	Image& decodedImage(int handle, bool alphaMask);
	Image decodeCube(const bitmap_entry& entry);
	const TextureUpload& uploadImage(Image& image, const SwapChain::Recording& frame, FrameUpload& upload);
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	// Alpha mask and color interpretations must not alias the same native
	// texture, even when the bitmap manager uses the same logical handle.
	std::array<std::unordered_map<int, Image>, 2> _images;
	Image _white;
	std::uint64_t _nextRevision = 1;
	std::unordered_map<int, ImageArray> _arrays;
	std::unordered_map<int, Image> _cubes;
	std::unordered_map<int, std::shared_ptr<TargetImage>> _targets;
	// Keep a released-but-current target alive until its write state is closed.
	std::shared_ptr<TargetImage> _activeTarget;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> _preloadQueue;
	Microsoft::WRL::ComPtr<ID3D12Fence> _preloadFence;
	std::unique_ptr<PreloadBatch> _preloadActive;
	std::array<std::unique_ptr<PreloadBatch>, 4> _preloadSubmitted;
	UINT64 _preloadNextValue = 1;
	UINT64 _preloadRemaining = 0;
	bool _preloadArmed = false;
	bool _preloadBroken = false;
};

} // namespace graphics::directx12
