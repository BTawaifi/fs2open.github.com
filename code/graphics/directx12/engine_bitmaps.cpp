#include "engine_bitmaps.h"

#include "graphics/2d.h"
#include "bmpman/bmpman.h"
#include "bmpman/bm_internal.h"
#include "graphics/util/pixel_swizzle.h"

#include <algorithm>
#include <cstring>

namespace graphics::directx12 {
namespace {

struct Compression {
	DXGI_FORMAT format;
	UINT bytesPerBlock;
	int bpp;
	UINT lockFlags;
};

Compression compressed(BM_TYPE type)
{
	switch (type) {
	case BM_TYPE_DXT1: return {DXGI_FORMAT_BC1_UNORM, 8, 24, BMP_TEX_DXT1};
	case BM_TYPE_DXT3: return {DXGI_FORMAT_BC2_UNORM, 16, 32, BMP_TEX_DXT3};
	case BM_TYPE_DXT5: return {DXGI_FORMAT_BC3_UNORM, 16, 32, BMP_TEX_DXT5};
	case BM_TYPE_BC7: return {DXGI_FORMAT_BC7_UNORM, 16, 32, BMP_TEX_BC7};
	default: return {DXGI_FORMAT_UNKNOWN, 0, 0, 0};
	}
}

bool isCubemap(BM_TYPE type)
{
	return type == BM_TYPE_CUBEMAP_DDS || type == BM_TYPE_CUBEMAP_DXT1 ||
		type == BM_TYPE_CUBEMAP_DXT3 || type == BM_TYPE_CUBEMAP_DXT5;
}

void expand1555(const std::uint8_t* pixels, std::uint8_t* result, std::size_t count)
{
	const auto expand = [](UINT sample) {
		return static_cast<std::uint8_t>((sample << 3) | (sample >> 2));
	};
	for (std::size_t i = 0; i < count; ++i) {
		// The shared texture convention is A1R5G5B5. Byte reads also
		// support unaligned caller-owned bitmap buffers.
		const UINT value = pixels[i * 2] | (static_cast<UINT>(pixels[i * 2 + 1]) << 8);
		result[i * 4] = expand(value & 31u);
		result[i * 4 + 1] = expand((value >> 5) & 31u);
		result[i * 4 + 2] = expand((value >> 10) & 31u);
		result[i * 4 + 3] = (value & 0x8000u) ? 255 : 0;
	}
}

} // namespace

EngineBitmaps::EngineBitmaps(ID3D12Device* device) : _device(device)
{
	if (!device) {
		throw std::invalid_argument("The native bitmap store requires a D3D12 device");
	}
	_white.width = _white.height = 1;
	_white.format = DXGI_FORMAT_R8G8B8A8_UNORM;
	_white.bytes = {255, 255, 255, 255};
	_white.levels = {{0, 4, 4}};
}

bool EngineBitmaps::stage(int handle, const bitmap& data)
{
	const auto* pixels = reinterpret_cast<const std::uint8_t*>(data.data);
	if (!pixels || data.w <= 0 || data.h <= 0 || !bm_is_valid(handle)) {
		return false;
	}
	const auto* slot = bm_get_slot(handle, true);
	if (!slot || slot->entry.type == BM_TYPE_NONE || data.d > 1 ||
		isCubemap(slot->entry.comp_type) || (data.flags & BMP_TEX_CUBEMAP) ||
		data.w > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || data.h > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
		return false;
	}
	Image image;
	image.signature = slot->entry.signature;
	image.width = static_cast<UINT>(data.w);
	image.height = static_cast<UINT>(data.h);
	const auto c = compressed(slot->entry.comp_type);
	// DDS decoder resets bitmap::flags to zero even for BC1/2/3/7;
	// comp_type is the authoritative format of those on-disk bytes.
	if (c.bytesPerBlock) {
		image.format = c.format;
		const auto count = std::max(1, bm_get_num_mipmaps(handle));
		int maxLevels = 1;
		for (auto edge = std::max(image.width, image.height); edge > 1; edge >>= 1) {
			++maxLevels;
		}
		if (count > maxLevels || !slot->entry.mem_taken) {
			return false;
		}
		std::size_t total = 0;
		UINT w = image.width, h = image.height;
		for (int i = 0; i < count; ++i) {
			const std::size_t pitch = ((w + 3) / 4) * c.bytesPerBlock;
			const std::size_t bytes = pitch * ((h + 3) / 4);
			if (total > slot->entry.mem_taken || bytes > slot->entry.mem_taken - total) {
				return false;
			}
			image.levels.push_back({total, pitch, bytes});
			total += bytes;
			w = std::max(1u, w >> 1);
			h = std::max(1u, h >> 1);
		}
		image.bytes.assign(pixels, pixels + total);
	} else {
		// Unsupported compressed formats (for example ETC2) are not BGRA.
		if (bm_is_compressed(handle) || (data.flags & BMP_TEX_COMP)) {
			return false;
		}
		const auto count = static_cast<std::size_t>(image.width) * image.height;
		const auto& entry = slot->entry;
		const bool stillPng = (entry.type == BM_TYPE_PNG && !entry.info.ani.apng.is_apng) ||
			(entry.type == BM_TYPE_EFF && entry.info.ani.eff.type == BM_TYPE_PNG);
		if (data.bpp == 16 && stillPng) {
			// libpng reports gray+alpha as two channels, not A1R5G5B5.
			// Until the PNG expansion path lands, reject rather than misrender it.
			return false;
		}
		// PCX and ANI mask decoders produce 8-bit coverage but need not
		// preserve BMP_AABITMAP. Never reinterpret these bytes as color.
		if (data.bpp == 8) {
			// The user-bitmap lock can relabel a multichannel caller
			// buffer as 8bpp without converting its bytes.
			if ((entry.type == BM_TYPE_USER && entry.info.user.bpp != 8) || count > entry.mem_taken) return false;
			image.format = DXGI_FORMAT_R8_UNORM;
			image.bytes.assign(pixels, pixels + count);
			image.levels = {{0, image.width, count}};
		} else if (data.bpp == 16 || data.bpp == 24 || data.bpp == 32) {
			if (count * (data.bpp / 8) > entry.mem_taken) return false;
			image.format = DXGI_FORMAT_B8G8R8A8_UNORM;
			image.bytes.resize(count * 4);
			if (data.bpp == 16) {
				expand1555(pixels, image.bytes.data(), count);
			} else if (data.bpp == 24) {
				graphics::util::expand_BGR_to_BGRA(pixels, image.bytes.data(), count);
			} else {
				std::memcpy(image.bytes.data(), pixels, image.bytes.size());
			}
			image.levels = {{0, image.width * 4, image.bytes.size()}};
		} else {
			return false;
		}
	}
	auto& variants = _images[image.format == DXGI_FORMAT_R8_UNORM ? 1 : 0];
	const auto previous = variants.find(handle);
	if (previous != variants.end()) {
		const auto& old = previous->second;
		const auto sameLevel = [](const Level& a, const Level& b) {
			return a.offset == b.offset && a.pitch == b.pitch && a.size == b.size;
		};
		if (old.signature == image.signature && old.width == image.width &&
			old.height == image.height && old.format == image.format &&
			std::equal(old.levels.begin(), old.levels.end(), image.levels.begin(), image.levels.end(), sameLevel) &&
			old.bytes == image.bytes) {
			// bm_lock forwards data on repeated locks. Identical bytes keep
			// the resident GPU version and any pending upload transaction.
			return true;
		}
	}
	variants.insert_or_assign(handle, std::move(image));
	return true;
}

const TextureUpload& EngineBitmaps::uploadImage(Image& image, const SwapChain::Recording& frame, FrameUpload& upload)
{
	if (!image.native) {
		image.native = std::make_unique<TextureUpload>(_device.Get(), image.width, image.height, 1,
			static_cast<UINT16>(image.levels.size()), image.format);
	}
	if (!image.native->available(upload)) {
		std::vector<TextureUpload::Source> sources;
		sources.reserve(image.levels.size());
		for (const auto& l : image.levels) {
			sources.push_back({image.bytes.data() + l.offset, l.pitch, l.size});
		}
		image.native->recordUpload(frame.commands, upload, sources.data(), static_cast<UINT>(sources.size()));
	}
	return *image.native;
}

const TextureUpload& EngineBitmaps::resolve(int handle, bool alphaMask, const SwapChain::Recording& frame, FrameUpload& upload)
{
	if (handle < 0) {
		return uploadImage(_white, frame, upload);
	}
	if (!bm_is_valid(handle)) {
		throw std::invalid_argument("Invalid FreeSpace bitmap handle for Direct3D");
	}
	const auto* slot = bm_get_slot(handle, true);
	if (!slot || slot->entry.type == BM_TYPE_NONE) {
		throw std::invalid_argument("No live FreeSpace bitmap slot for Direct3D");
	}
	const auto c = compressed(slot->entry.comp_type);
	if (slot->entry.type == BM_TYPE_3D || isCubemap(slot->entry.comp_type) ||
		(bm_is_compressed(handle) && (!c.bytesPerBlock || alphaMask)) ||
		(alphaMask && slot->entry.type == BM_TYPE_USER && slot->entry.info.user.bpp != 8)) {
		throw std::invalid_argument("Unsupported Direct3D bitmap format for a 2D texture or mask");
	}
	auto& variants = _images[alphaMask ? 1 : 0];
	auto found = variants.find(handle);
	if (found != variants.end() && found->second.signature != slot->entry.signature) {
		variants.erase(found);
		found = variants.end();
	}
	if (found == variants.end()) {
		const int depth = c.bytesPerBlock ? c.bpp : (alphaMask ? 8 : 32);
		const UINT flags = c.bytesPerBlock ? c.lockFlags : (alphaMask ? BMP_AABITMAP : BMP_TEX_XPARENT);
		auto* image = bm_lock(handle, static_cast<ubyte>(depth), flags);
		if (!image) {
			throw std::runtime_error("Could not decode engine bitmap for D3D12");
		}
		// Shared bitmap manager already invokes the installed data callback.
		bm_unlock(handle);
		found = variants.find(handle);
		if (found == variants.end()) {
			throw std::runtime_error("Bitmap decoder returned no supported native D3D12 image");
		}
	}
	return uploadImage(found->second, frame, upload);
}

void EngineBitmaps::install(screen& target)
{
	// The shared bitmap manager invokes these at slot allocation and when
	// creating CPU-backed bitmaps. Native images here are created only on
	// first resolve; no per-slot graphics data is required.
	target.gf_bm_init = [](bitmap_slot*) {};
	target.gf_bm_create = [](bitmap_slot*) {};
	target.gf_bm_data = [this](int handle, bitmap* data) { return data && stage(handle, *data); };
	target.gf_bm_free_data = [this](bitmap_slot* slot, bool) {
		if (slot) {
			// Shared bitmap-manager animations call this once per slot.
			if (slot->entry.type != BM_TYPE_NONE) {
				for (auto& variants : _images) {
					variants.erase(slot->entry.handle);
				}
			}
		}
	};
}

} // namespace graphics::directx12
