#include "engine_bitmaps.h"
#include "fullscreen_pass.h"
#include "shader_pack.h"

#include "graphics/2d.h"
#include "bmpman/bmpman.h"
#include "bmpman/bm_internal.h"
#include "cfile/cfile.h"
#include "ddsutils/bcdec.h"
#include "graphics/util/pixel_swizzle.h"
#include "pcxutils/pcxutils.h"

#include <algorithm>
#include <cstring>
#include <limits>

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

bool isPcx(const bitmap_entry& entry)
{
	return entry.type == BM_TYPE_PCX ||
		(entry.type == BM_TYPE_EFF && entry.info.ani.eff.type == BM_TYPE_PCX);
}

bool isStillPng(const bitmap_entry& entry)
{
	return (entry.type == BM_TYPE_PNG && !entry.info.ani.apng.is_apng) ||
		(entry.type == BM_TYPE_EFF && entry.info.ani.eff.type == BM_TYPE_PNG &&
			!entry.info.ani.apng.is_apng);
}

bool isAnimatedPng(const bitmap_entry& entry)
{
	return entry.type == BM_TYPE_PNG && entry.info.ani.apng.is_apng;
}

bool canArray(const bitmap_entry& entry)
{
	return entry.type == BM_TYPE_EFF || entry.type == BM_TYPE_ANI ||
		(isAnimatedPng(entry) && entry.bm.true_bpp == 32);
}

bool supportsSampledDds(ID3D12Device* device, DXGI_FORMAT format, bool cube) noexcept
{
	if (!device) {
		return false;
	}
	D3D12_FEATURE_DATA_FORMAT_SUPPORT data{format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
	const auto required = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE |
		D3D12_FORMAT_SUPPORT1_MIP | (cube ? D3D12_FORMAT_SUPPORT1_TEXTURECUBE : D3D12_FORMAT_SUPPORT1_NONE);
	return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &data, sizeof(data))) &&
		(data.Support1 & required) == required;
}

struct BlockDecoder {
	void (*decode)(const void*, void*, int);
	UINT bytes;
};
BlockDecoder blockDecoder(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_BC1_UNORM: return {bcdec_bc1, BCDEC_BC1_BLOCK_SIZE};
	case DXGI_FORMAT_BC2_UNORM: return {bcdec_bc2, BCDEC_BC2_BLOCK_SIZE};
	case DXGI_FORMAT_BC3_UNORM: return {bcdec_bc3, BCDEC_BC3_BLOCK_SIZE};
	case DXGI_FORMAT_BC7_UNORM: return {bcdec_bc7, BCDEC_BC7_BLOCK_SIZE};
	default: return {};
	}
}

SCP_string ddsFilename(SCP_string filename)
{
	if (filename.size() < 4 || stricmp(filename.c_str() + filename.size() - 4, ".dds")) {
		filename += ".dds";
	}
	return filename;
}

bool isPlainBc7Dds(const bitmap_entry& entry)
{
	// BMPMan's DDS_BC7 tag does not distinguish DX10 cubemaps or arrays
	// from ordinary 2D images. Never treat their first face as a bitmap.
	if (entry.type != BM_TYPE_DDS &&
		(entry.type != BM_TYPE_EFF || entry.info.ani.eff.type != BM_TYPE_DDS)) {
		return false;
	}
	const auto filename = ddsFilename(entry.type == BM_TYPE_EFF ? entry.info.ani.eff.filename : entry.filename);
	const auto close = [](CFILE* file) { if (file) cfclose(file); };
	const std::unique_ptr<CFILE, decltype(close)> file(cfopen(filename.c_str(), "rb", entry.dir_type), close);
	std::array<std::uint8_t, 148> header{};
	if (!file || cfread(header.data(), 1, static_cast<int>(header.size()), file.get()) != static_cast<int>(header.size())) {
		return false;
	}
	const auto get = [&header](std::size_t at) {
		return static_cast<UINT>(header[at]) | (static_cast<UINT>(header[at + 1]) << 8) |
			(static_cast<UINT>(header[at + 2]) << 16) | (static_cast<UINT>(header[at + 3]) << 24);
	};
	const auto format = get(128);
	return get(0) == 0x20534444 && get(4) == 124 && get(76) == 32 && (get(80) & 4) &&
		get(84) == 0x30315844 && get(112) == 0 && !(get(8) & 0x800000) && get(24) <= 1 &&
		get(132) == 3 && get(136) == 0 && get(140) == 1 &&
		(format == DXGI_FORMAT_BC7_TYPELESS || format == DXGI_FORMAT_BC7_UNORM || format == DXGI_FORMAT_BC7_UNORM_SRGB) &&
		get(16) == static_cast<UINT>(entry.bm.w) && get(12) == static_cast<UINT>(entry.bm.h) &&
		std::max(1u, get(28)) == static_cast<UINT>(std::max(1, entry.num_mipmaps)) &&
		cfilelength(file.get()) >= static_cast<int>(header.size()) &&
		static_cast<std::size_t>(cfilelength(file.get()) - static_cast<int>(header.size())) == entry.mem_taken;
}

std::size_t decodedBytes(const bitmap_entry& entry, const bitmap& data, std::size_t pixels)
{
	// bm_lock_png allocates four bytes per source pixel, even when the
	// transformed libpng rows contain fewer channels. mem_taken comes from
	// the file header and can be smaller than the transformed palette data.
	// Only the real decoder-owned bitmap gets that allocation guarantee.
	if (&data == &entry.bm) {
		if (isStillPng(entry)) {
			return pixels * 4;
		}
		// bm_lock_ani allocates w*h*(decoded bpp/8) for each frame, but
		// updates mem_taken only for the one slot that triggered the bulk decode.
		if (entry.type == BM_TYPE_ANI && (data.bpp == 8 || data.bpp == 16 || data.bpp == 32)) {
			return pixels * (data.bpp / 8);
		}
	}
	return entry.mem_taken;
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

struct EngineBitmaps::PreloadBatch {
	explicit PreloadBatch(ID3D12Device* device) : upload(device)
	{
		check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
			IID_PPV_ARGS(allocator.GetAddressOf())), "Create D3D12 bitmap preload allocator");
		check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
			IID_PPV_ARGS(commands.GetAddressOf())), "Create D3D12 bitmap preload commands");
		upload.begin(0);
	}
	FrameUpload upload;
	Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> commands;
	UINT64 fenceValue = 0;
	bool encoded = false;
};

EngineBitmaps::DdsCapabilities EngineBitmaps::queryDdsCapabilities(ID3D12Device* device) noexcept
{
	return {
		supportsSampledDds(device, DXGI_FORMAT_BC1_UNORM, true) &&
			supportsSampledDds(device, DXGI_FORMAT_BC2_UNORM, true) &&
			supportsSampledDds(device, DXGI_FORMAT_BC3_UNORM, true),
		supportsSampledDds(device, DXGI_FORMAT_BC7_UNORM, true),
	};
}

EngineBitmaps::EngineBitmaps(ID3D12Device* device) : _device(device)
{
	if (!device) {
		throw std::invalid_argument("The native bitmap store requires a D3D12 device");
	}
	_white.width = _white.height = 1;
	_white.format = DXGI_FORMAT_R8G8B8A8_UNORM;
	_white.bytes = {255, 255, 255, 255};
	_white.levels = {{0, 4, 4}};
	_neutralVolume.width = _neutralVolume.height = _neutralVolume.depth = 1;
	_neutralVolume.bytes = {0, 0, 0, 0};
}

EngineBitmaps::~EngineBitmaps()
{
	drainPreloads();
}

void EngineBitmaps::beginPreload(ID3D12CommandQueue* queue)
{
	if (!queue || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
		(_preloadQueue && _preloadQueue.Get() != queue) || _preloadArmed || _preloadBroken) {
		throw std::logic_error("Invalid D3D12 bitmap paging queue or lifecycle");
	}
	Microsoft::WRL::ComPtr<ID3D12Device> device;
	check(queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf())), "Query D3D12 bitmap preload device");
	if (device.Get() != _device.Get()) {
		throw std::invalid_argument("D3D12 bitmap preload queue must belong to the renderer device");
	}
	if (!_preloadFence) {
		check(_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(_preloadFence.GetAddressOf())),
			"Create D3D12 bitmap preload fence");
	}
	_preloadQueue = queue;
	reapPreloads();
	_preloadRemaining = 64ull << 20;
	_preloadArmed = true;
}

void EngineBitmaps::reapPreloads()
{
	const auto completed = _preloadFence->GetCompletedValue();
	if (completed == std::numeric_limits<UINT64>::max()) {
		check(DXGI_ERROR_DEVICE_REMOVED, "Poll D3D12 bitmap preload fence");
	}
	for (auto& batch : _preloadSubmitted) {
		if (batch && batch->fenceValue && batch->fenceValue <= completed) {
			batch.reset();
		}
	}
}

int EngineBitmaps::preload(int handle, int alphaMask)
{
	if (!_preloadArmed || _preloadBroken || handle < 0 || !bm_is_valid(handle)) {
		return 0;
	}
	const auto* slot = bm_get_slot(handle, true);
	int layers = 0;
	if (!slot || slot->entry.type == BM_TYPE_NONE || isCubemap(slot->entry.comp_type) ||
		slot->entry.type == BM_TYPE_RENDER_TARGET_DYNAMIC || slot->entry.type == BM_TYPE_RENDER_TARGET_STATIC ||
		bm_get_base_frame(handle, &layers) != handle || layers != 1) {
		// The paging callback identifies one logical bitmap, whereas
		// cube and animation array draws require a distinct aggregate SRV.
		return 0;
	}
	Image* image = nullptr;
	try {
		image = &decodedImage(handle, alphaMask != 0);
	} catch (const std::invalid_argument&) {
		return 0;
	} catch (const std::runtime_error&) {
		return 0;
	}
	FrameUpload residentQuery(_device.Get());
	const auto& query = _preloadActive ? _preloadActive->upload : residentQuery;
	if (image->native && image->native->available(query)) {
		return 1;
	}
	// Bound staging, including row and placement padding; stock will keep
	// loading the remaining CPU bitmaps when the GPU budget is exhausted.
	UINT64 cost = 0;
	for (const auto& level : image->levels) {
		if (!level.pitch || !level.size || level.size % level.pitch) {
			return 0;
		}
		const auto paddedRow = (static_cast<UINT64>(level.pitch) + 255) & ~255ull;
		cost += paddedRow * (level.size / level.pitch) + 511;
	}
	if (!cost || cost > _preloadRemaining) {
		return 0;
	}
	if (!_preloadActive) {
		reapPreloads();
		if (std::all_of(_preloadSubmitted.begin(), _preloadSubmitted.end(), [](const auto& x) { return bool(x); })) {
			return 0;
		}
		_preloadActive = std::make_unique<PreloadBatch>(_device.Get());
	}
	try {
		SwapChain::Recording recording{};
		recording.commands = _preloadActive->commands.Get();
		uploadImage(*image, recording, _preloadActive->upload);
	} catch (const HResultError& error) {
		if (error.code() == E_OUTOFMEMORY || error.code() == DXGI_ERROR_UNSUPPORTED ||
			error.code() == E_INVALIDARG) {
			return 0;
		}
		throw;
	}
	_preloadActive->encoded = true;
	_preloadRemaining -= cost;
	return 1;
}

void EngineBitmaps::flushPreloadBeforeRender()
{
	if (_preloadBroken) {
		throw std::logic_error("D3D12 bitmap preload queue previously failed");
	}
	if (_preloadFence && std::any_of(_preloadSubmitted.begin(), _preloadSubmitted.end(), [](const auto& x) {
			return bool(x);
		})) {
		reapPreloads();
	}
	if (!_preloadActive) {
		return;
	}
	if (!_preloadActive->encoded) {
		_preloadActive->commands->Close();
		_preloadActive.reset();
		return;
	}
	auto free = std::find_if(_preloadSubmitted.begin(), _preloadSubmitted.end(), [](const auto& x) { return !x; });
	if (free == _preloadSubmitted.end() || _preloadNextValue == std::numeric_limits<UINT64>::max()) {
		throw std::logic_error("No available D3D12 bitmap preload submission slot");
	}
	check(_preloadActive->commands->Close(), "Close D3D12 bitmap preload");
	*free = std::move(_preloadActive);
	auto& batch = **free;
	ID3D12CommandList* lists[] = {batch.commands.Get()};
	_preloadQueue->ExecuteCommandLists(1, lists);
	batch.upload.finish(true);
	const auto signal = _preloadQueue->Signal(_preloadFence.Get(), _preloadNextValue);
	if (FAILED(signal)) {
		_preloadBroken = true;
		check(signal, "Signal D3D12 bitmap preload");
	}
	batch.fenceValue = _preloadNextValue++;
}

void EngineBitmaps::endPreload()
{
	_preloadArmed = false;
	flushPreloadBeforeRender();
}

void EngineBitmaps::drainPreloads() noexcept
{
	if (_preloadActive) {
		// A never-submitted command list is discarded at teardown.
		_preloadActive->commands->Close();
		_preloadActive.reset();
	}
	if (!_preloadQueue || !_preloadFence || FAILED(_device->GetDeviceRemovedReason()) ||
		std::none_of(_preloadSubmitted.begin(), _preloadSubmitted.end(), [](const auto& x) { return bool(x); })) {
		return;
	}
	UINT64 endValue = 0;
	for (const auto& batch : _preloadSubmitted) {
		if (!batch) {
			continue;
		}
		if (!batch->fenceValue) {
			// Also closes the lifetime of a list Execute accepted but
			// whose signal failed. This is exceptional, not per preload.
			endValue = _preloadNextValue;
			while (FAILED(_preloadQueue->Signal(_preloadFence.Get(), endValue))) {
				if (FAILED(_device->GetDeviceRemovedReason())) {
					return;
				}
				Sleep(10);
			}
			break;
		}
		endValue = std::max(endValue, batch->fenceValue);
	}
	if (_preloadFence->GetCompletedValue() >= endValue) {
		return;
	}
	// Do not arm a transient event whose handle could outlive a timeout.
	while (_preloadFence->GetCompletedValue() < endValue &&
		SUCCEEDED(_device->GetDeviceRemovedReason())) {
		Sleep(1);
	}
}

bool EngineBitmaps::stage(int handle, const bitmap& data)
{
	const auto* pixels = reinterpret_cast<const std::uint8_t*>(data.data);
	if (!pixels || data.w <= 0 || data.h <= 0 || !bm_is_valid(handle)) {
		return false;
	}
	const auto* slot = bm_get_slot(handle, true);
	if (slot && slot->entry.type == BM_TYPE_3D) {
		return stageVolume(handle, slot->entry, data);
	}
	if (!slot || slot->entry.type == BM_TYPE_NONE || data.d > 1 ||
		isCubemap(slot->entry.comp_type) || (data.flags & BMP_TEX_CUBEMAP) ||
		data.w > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || data.h > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
		return false;
	}
	// Once an explicit update supplants bm_create's borrowed CPU
	// pointer, a later bm_lock must not re-stage that stale backing store.
	for (const auto& variants : _images) {
		const auto previous = variants.find(handle);
		if (previous != variants.end() && previous->second.streamed &&
			previous->second.signature == slot->entry.signature) {
			return true;
		}
	}
	Image image;
	image.signature = slot->entry.signature;
	image.width = static_cast<UINT>(data.w);
	image.height = static_cast<UINT>(data.h);
	const auto c = compressed(slot->entry.comp_type);
	// DDS decoder resets bitmap::flags to zero even for BC1/2/3/7;
	// comp_type is the authoritative format of those on-disk bytes.
	if (c.bytesPerBlock) {
		if (slot->entry.comp_type == BM_TYPE_BC7 && !isPlainBc7Dds(slot->entry)) {
			return false;
		}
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
		if (image.width % 4 || image.height % 4 || !supportsSampledDds(_device.Get(), image.format, false)) {
			image = expandCompressed(image, 1, false);
		}
	} else {
		// Unsupported compressed formats (for example ETC2) are not BGRA.
		if (bm_is_compressed(handle) || (data.flags & BMP_TEX_COMP)) {
			return false;
		}
		const auto count = static_cast<std::size_t>(image.width) * image.height;
		const auto& entry = slot->entry;
		const auto png = isStillPng(entry);
		const auto capacity = decodedBytes(entry, data, count);
		// ANI mask decoders produce 8-bit coverage but need not preserve
		// BMP_AABITMAP. An 8-bit still PNG instead stores gray.
		if (data.bpp == 8 && isPcx(entry)) {
			// PCX gauge coverage and raw index masks have the same
			// footprint but differ semantically. bmpman can cache either,
			// and the PCX decoder does not leave flags identifying which.
			// Keep the lock successful without treating these bytes as AA.
			return true;
		}
		if (data.bpp == 8 && !png) {
			// A direct AABITMAP lock of a multichannel user bitmap can
			// relabel the backing bytes as 8bpp without converting them.
			if ((entry.type == BM_TYPE_USER && entry.info.user.bpp != 8) || count > capacity) return false;
			image.format = DXGI_FORMAT_R8_UNORM;
			image.bytes.assign(pixels, pixels + count);
			image.levels = {{0, image.width, count}};
		} else if ((data.bpp == 8 && png) || data.bpp == 16 || data.bpp == 24 || data.bpp == 32) {
			const auto channels = static_cast<std::size_t>(data.bpp / 8);
			if (count * channels > capacity) return false;
			image.format = DXGI_FORMAT_B8G8R8A8_UNORM;
			image.bytes.resize(count * 4);
			if (png && channels < 3) {
				for (std::size_t i = 0; i < count; ++i) {
					const auto gray = pixels[i * channels];
					auto* output = image.bytes.data() + i * 4;
					output[0] = output[1] = output[2] = gray;
					output[3] = channels == 2 ? pixels[i * channels + 1] : 255;
				}
			} else if (data.bpp == 16) {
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
	const bool alphaMask = image.format == DXGI_FORMAT_R8_UNORM;
	if (remember(handle, alphaMask, std::move(image))) {
		// A callback can supply new bytes for the same signature (e.g.
		// a caller-owned user bitmap). Don't serve an old derived mask.
		_images[alphaMask ? 0 : 1].erase(handle);
	}
	return true;
}

bool EngineBitmaps::stageVolume(int handle, const bitmap_entry& entry, const bitmap& data)
{
	constexpr int MaxStockExtent = 1 << 8;
	if (entry.type != BM_TYPE_3D || entry.comp_type != BM_TYPE_NONE || !data.data ||
		data.bpp != 32 || entry.info.user.bpp != 32 ||
		reinterpret_cast<const void*>(data.data) != entry.info.user.data ||
		data.w != entry.bm.w || data.h != entry.bm.h || data.d != entry.bm.d || data.rowsize != data.w ||
		data.w <= 0 || data.h <= 0 || data.d <= 0 ||
		data.w > MaxStockExtent || data.h > MaxStockExtent || data.d > MaxStockExtent) {
		return false;
	}
	const auto count = static_cast<std::size_t>(data.w) * data.h * data.d * 4;
	if (entry.mem_taken != count) return false;
	const auto* input = reinterpret_cast<const std::uint8_t*>(data.data);
	const auto previous = _volumes.find(handle);
	if (previous != _volumes.end() && previous->second.signature == entry.signature &&
		previous->second.bytes.size() == count && std::equal(input, input + count, previous->second.bytes.begin())) {
		return true;
	}
	// Match stock Vulkan's byte order exactly, w then y then z, without BGRA swizzle.
	VolumeImage image;
	image.signature = entry.signature;
	image.width = static_cast<UINT>(data.w);
	image.height = static_cast<UINT>(data.h);
	image.depth = static_cast<UINT16>(data.d);
	image.bytes.assign(input, input + count);
	_volumes.insert_or_assign(handle, std::move(image));
	return true;
}

EngineBitmaps::VolumeSample EngineBitmaps::resolveVolume(int handle, const SwapChain::Recording& frame, FrameUpload& upload)
{
	VolumeImage* image = &_neutralVolume;
	if (handle != -1) {
		const auto* slot = handle >= 0 && bm_is_valid(handle) ? bm_get_slot(handle, true) : nullptr;
		if (!slot || slot->entry.type != BM_TYPE_3D || slot->entry.info.user.bpp != 32) {
			throw std::invalid_argument("D3D12 stock volume requires a live RGBA8 BMPMan 3D handle");
		}
		auto found = _volumes.find(handle);
		if (found == _volumes.end() || found->second.signature != slot->entry.signature) {
			if (!bm_lock(handle, 32, BMP_TEX_XPARENT)) {
				throw std::runtime_error("Could not acquire stock BMPMan volume data for D3D12");
			}
			bm_unlock(handle);
			found = _volumes.find(handle);
			if (found == _volumes.end() || found->second.signature != slot->entry.signature) {
				throw std::runtime_error("Stock BMPMan volume did not stage as native RGBA8");
			}
		}
		image = &found->second;
	}
	if (!image->native) {
		image->native = std::make_unique<TextureVolume>(_device.Get(), image->width, image->height, image->depth);
	}
	if (image->native->submitted() && !image->bytes.empty()) {
		std::vector<std::uint8_t>().swap(image->bytes);
	}
	if (!image->native->available(upload)) {
		const UINT64 row = static_cast<UINT64>(image->width) * 4;
		image->native->recordUpload(frame.commands, upload, {image->bytes.data(), row, row * image->height, image->bytes.size()});
	}
	upload.retain(image->native->resource());
	return {image->native->resource(), TextureVolume::describe()};
}

bool EngineBitmaps::remember(int handle, bool alphaMask, Image image)
{
	auto& variants = _images[alphaMask ? 1 : 0];
	const auto previous = variants.find(handle);
	if (previous != variants.end()) {
		const auto& old = previous->second;
		const auto sameLevel = [](const Level& a, const Level& b) {
			return a.offset == b.offset && a.pitch == b.pitch && a.size == b.size;
		};
		if (old.signature == image.signature && old.streamed == image.streamed && old.width == image.width &&
			old.height == image.height && old.format == image.format &&
			std::equal(old.levels.begin(), old.levels.end(), image.levels.begin(), image.levels.end(), sameLevel) &&
			old.bytes == image.bytes) {
			// bm_lock forwards data on repeated locks. Identical bytes keep
			// the resident GPU version and any pending upload transaction.
			return false;
		}
	}
	image.revision = _nextRevision++;
	variants.insert_or_assign(handle, std::move(image));
	return true;
}

void EngineBitmaps::updateTexture(int handle, int bpp, const std::uint8_t* data, int width, int height)
{
	if (!data || !bm_is_valid(handle) || width <= 0 || height <= 0 ||
		width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		(bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32)) {
		return;
	}
	const auto* slot = bm_get_slot(handle, true);
	if (!slot) {
		return;
	}
	const auto& entry = slot->entry;
	if (entry.bm.w != width || entry.bm.h != height || entry.bm.d > 1) {
		return;
	}
	const bool alphaMask = bpp == 8;
	auto srcBpp = bpp;
	if (entry.type == BM_TYPE_USER) {
		const auto originalBpp = entry.info.user.bpp;
		if (alphaMask && (originalBpp == 24 || originalBpp == 32)) {
			// Generic HUD APNG streaming requests an R8 destination but
			// supplies the packed pixels of its original user bitmap.
			srcBpp = originalBpp;
		} else if (bpp != originalBpp && !(bpp >= 24 && originalBpp >= 24)) {
			return;
		}
	} else {
		// EFF streaming uses a file-backed first-frame handle and feeds
		// it decoded pixels from a separate, same-sized frame slot. Admit
		// only single-mip still formats, not arrays or block-compressed data.
		const bool pcx = entry.type == BM_TYPE_PCX;
		const bool still = pcx || entry.type == BM_TYPE_JPG || entry.type == BM_TYPE_TGA ||
			(entry.type == BM_TYPE_PNG && isStillPng(entry)) ||
			(entry.type == BM_TYPE_DDS && entry.comp_type == BM_TYPE_DDS);
		// The PCX AABITMAP decoder is known to emit 8-bit coverage. Other
		// still decoders can ignore that request; don't guess their source bpp.
		if (!still || entry.num_mipmaps > 1 || (alphaMask && !pcx)) {
			return;
		}
	}
	const auto count = static_cast<std::size_t>(width) * height;
	Image image;
	image.signature = entry.signature;
	image.streamed = true;
	image.width = static_cast<UINT>(width);
	image.height = static_cast<UINT>(height);
	image.format = alphaMask ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
	if (alphaMask && srcBpp > 8) {
		const auto stride = static_cast<std::size_t>(srcBpp / 8);
		image.bytes.resize(count);
		for (std::size_t i = 0; i < count; ++i) {
			const auto* color = data + i * stride;
			const unsigned luminance = (static_cast<unsigned>(color[0]) + color[1] + color[2]) / 3;
			image.bytes[i] = static_cast<std::uint8_t>(stride == 4 ? luminance * color[3] / 255 : luminance);
		}
	} else if (alphaMask || srcBpp == 32) {
		image.bytes.assign(data, data + count * (alphaMask ? 1 : 4));
	} else {
		image.bytes.resize(count * 4);
		if (srcBpp == 24) {
			graphics::util::expand_BGR_to_BGRA(data, image.bytes.data(), count);
		} else if (isStillPng(entry)) {
			// The shared libpng decoder strips 16-bit channels; 16bpp
			// here is gray plus alpha, not a packed 1555 texel.
			for (std::size_t i = 0; i < count; ++i) {
				auto* color = image.bytes.data() + i * 4;
				color[0] = color[1] = color[2] = data[i * 2];
				color[3] = data[i * 2 + 1];
			}
		} else {
			expand1555(data, image.bytes.data(), count);
		}
	}
	image.levels = {{0, static_cast<std::size_t>(width) * (alphaMask ? 1 : 4), image.bytes.size()}};
	if (remember(handle, alphaMask, std::move(image))) {
		// An explicit update changes the source for either interpretation.
		// Its older native resources are retained by their recorded draws.
		_images[alphaMask ? 0 : 1].erase(handle);
	}
}

void EngineBitmaps::stageMask(int handle, const bitmap& data)
{
	const auto* slot = bm_get_slot(handle, true);
	if (!slot || data.w <= 0 || data.h <= 0 || data.d > 1 ||
		data.w > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || data.h > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
		throw std::runtime_error("Invalid FreeSpace bitmap dimensions for a D3D12 mask");
	}
	const auto& entry = slot->entry;
	const auto* pixels = reinterpret_cast<const std::uint8_t*>(data.data);
	const auto count = static_cast<std::size_t>(data.w) * data.h;
	const auto channels = static_cast<std::size_t>(data.bpp / 8);
	if (!pixels || data.bpp % 8 || channels < 1 || channels > 4 ||
		count * channels > decodedBytes(entry, data, count) ||
		(channels == 2 && !isStillPng(entry)) ||
		(entry.type == BM_TYPE_USER && data.bpp != entry.info.user.bpp)) {
		throw std::runtime_error("Unsupported FreeSpace bitmap data for a D3D12 mask");
	}
	Image image;
	image.signature = entry.signature;
	image.width = static_cast<UINT>(data.w);
	image.height = static_cast<UINT>(data.h);
	image.format = DXGI_FORMAT_R8_UNORM;
	image.bytes.resize(count);
	image.levels = {{0, image.width, count}};
	for (std::size_t i = 0; i < count; ++i) {
		const auto* pixel = pixels + i * channels;
		unsigned luminance = 0;
		const auto components = std::min(channels, std::size_t{3});
		for (std::size_t c = 0; c < components; ++c) {
			luminance += pixel[c];
		}
		// Match the stock OpenGL RGB(A) AA upload. A decoded gray+alpha
		// PNG has a real alpha channel; don't average it as color.
		if (channels == 2) {
			luminance = static_cast<unsigned>(pixel[0]) * pixel[1] / 255u;
		} else {
			luminance /= static_cast<unsigned>(components);
			if (channels == 4) {
				luminance = luminance * pixel[3] / 255u;
			}
		}
		image.bytes[i] = static_cast<std::uint8_t>(luminance);
	}
	remember(handle, true, std::move(image));
}

void EngineBitmaps::stagePcxVariant(int handle, const bitmap_entry& entry, bool alphaMask)
{
	if (entry.bm.w <= 0 || entry.bm.h <= 0 || entry.bm.w > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		entry.bm.h > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
		throw std::runtime_error("Invalid PCX dimensions for the D3D12 bitmap store");
	}
	// bmpman keeps the bytes from the first lock; a later lock doesn't
	// change a palette-color bitmap into gauge coverage or vice versa.
	// Decode the missing interpretation without unloading the shared slot.
	const auto* filename = entry.type == BM_TYPE_EFF ? entry.info.ani.eff.filename : entry.filename;
	Image image;
	image.signature = entry.signature;
	image.width = static_cast<UINT>(entry.bm.w);
	image.height = static_cast<UINT>(entry.bm.h);
	const int channels = alphaMask ? 1 : 4;
	const auto pitch = static_cast<std::size_t>(image.width) * channels;
	image.format = alphaMask ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
	image.bytes.resize(pitch * image.height);
	if (pcx_read_bitmap(filename, image.bytes.data(), nullptr, channels, alphaMask, false, entry.dir_type,
		entry.bm.w, entry.bm.h) !=
		PCX_ERROR_NONE) {
		throw std::runtime_error("Could not decode the D3D12 PCX bitmap interpretation");
	}
	image.levels = {{0, pitch, image.bytes.size()}};
	remember(handle, alphaMask, std::move(image));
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
	if (slot->entry.type == BM_TYPE_RENDER_TARGET_DYNAMIC ||
		slot->entry.type == BM_TYPE_RENDER_TARGET_STATIC) {
		const auto target = _targets.find(handle);
		if (alphaMask || target == _targets.end() || target->second->color->isCube()) {
			throw std::invalid_argument("Cannot resolve this D3D12 render target as a 2D color texture");
		}
		target->second->color->prepareSampling(frame.commands, upload);
		return *target->second->color;
	}
	return uploadImage(decodedImage(handle, alphaMask), frame, upload);
}

EngineBitmaps::Image EngineBitmaps::decodeCube(const bitmap_entry& entry)
{
	struct CloseFile {
		void operator()(CFILE* file) const { if (file) cfclose(file); }
	};
	// Single-open read: stock DDS locks reopen the file after bmpman has
	// chosen an allocation. Do not trust that earlier extent on a loose file.
	// bm_reload stores the replacement's logical name without the suffix.
	const auto filename = ddsFilename(entry.filename);
	std::unique_ptr<CFILE, CloseFile> file(cfopen(filename.c_str(), "rb", entry.dir_type));
	std::array<std::uint8_t, 128> header{};
	if (!file || cfread(header.data(), 1, static_cast<int>(header.size()), file.get()) != static_cast<int>(header.size())) {
		throw std::runtime_error("Could not read the native D3D12 cube DDS header");
	}
	const auto u32 = [&header](std::size_t offset) {
		return static_cast<UINT>(header[offset]) | (static_cast<UINT>(header[offset + 1]) << 8) |
			(static_cast<UINT>(header[offset + 2]) << 16) | (static_cast<UINT>(header[offset + 3]) << 24);
	};
	const auto width = u32(16), height = u32(12), flags = u32(8), caps2 = u32(112);
	const auto mips = std::max(1u, u32(28));
	constexpr UINT CubeAndAllFaces = 0xfe00;
	if (u32(0) != 0x20534444 || u32(4) != 124 || u32(76) != 32 || caps2 != CubeAndAllFaces ||
		(flags & 0x800000) || u32(24) > 1 || !width || width != height ||
		width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || width != static_cast<UINT>(entry.bm.w) ||
		height != static_cast<UINT>(entry.bm.h) || mips != static_cast<UINT>(std::max(1, entry.num_mipmaps))) {
		throw std::invalid_argument("D3D12 cube requires one complete square DDS with unchanged metadata");
	}
	UINT maxMips = 1;
	for (auto extent = width; extent > 1; extent >>= 1) {
		++maxMips;
	}
	if (mips > maxMips) {
		throw std::invalid_argument("Invalid mip count for native D3D12 cube DDS");
	}
	const auto pixelFlags = u32(80);
	UINT blockBytes = 0, channels = 0;
	bool opaque = false;
	std::size_t payloadOffset = header.size();
	DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;
	if (pixelFlags & 4) { // DDPF_FOURCC
		switch (u32(84)) {
		case 0x31545844: format = DXGI_FORMAT_BC1_UNORM; blockBytes = 8; break; // DXT1
		case 0x33545844: format = DXGI_FORMAT_BC2_UNORM; blockBytes = 16; break; // DXT3
		case 0x35545844: format = DXGI_FORMAT_BC3_UNORM; blockBytes = 16; break; // DXT5
		case 0x30315844: { // DX10
			std::array<std::uint8_t, 20> dx10{};
			if (cfread(dx10.data(), 1, static_cast<int>(dx10.size()), file.get()) != static_cast<int>(dx10.size())) {
				throw std::runtime_error("Truncated native D3D12 cube DDS DX10 header");
			}
			payloadOffset += dx10.size();
			const auto field = [&dx10](std::size_t i) {
				return static_cast<UINT>(dx10[i]) | (static_cast<UINT>(dx10[i + 1]) << 8) |
					(static_cast<UINT>(dx10[i + 2]) << 16) | (static_cast<UINT>(dx10[i + 3]) << 24);
			};
			const auto typed = field(0);
			const auto alphaMode = field(16);
			// DDS DX10 resourceDimension=3 is TEXTURE2D, miscFlag=4
			// is TEXTURECUBE, and arraySize counts complete cubes.
			if (field(4) != 3 || field(8) != 4 || field(12) != 1 ||
				(alphaMode != 0 && alphaMode != 1 && alphaMode != 3) ||
				(typed != DXGI_FORMAT_BC7_TYPELESS && typed != DXGI_FORMAT_BC7_UNORM &&
					typed != DXGI_FORMAT_BC7_UNORM_SRGB)) {
				throw std::invalid_argument("D3D12 DX10 DDS cubes require a single stock BC7 cube");
			}
			// Stock bmpman collapses the accepted BC7 DX10 tags, and the
			// Vulkan/GL environment input samples BC7 UNORM. Do not apply
			// a second implicit sRGB decode specifically to native DX12.
			format = DXGI_FORMAT_BC7_UNORM;
			blockBytes = 16;
			break;
		}
		default: throw std::invalid_argument("Unsupported compressed format for native D3D12 cube DDS");
		}
	} else {
		const auto bpp = u32(88), alpha = u32(104);
		if (!(pixelFlags & 0x40) || (bpp != 24 && bpp != 32) || u32(92) != 0xff0000 ||
			u32(96) != 0x00ff00 || u32(100) != 0x0000ff ||
			(alpha && (bpp != 32 || alpha != 0xff000000)) ||
			(bool(pixelFlags & 1) != bool(alpha))) {
			throw std::invalid_argument("D3D12 uncompressed cube DDS requires legacy BGR(A) channels");
		}
		channels = bpp / 8;
		opaque = !alpha;
		if ((flags & 8) && u32(20) != width * channels) {
			throw std::invalid_argument("D3D12 cube DDS does not yet support padded pixel rows");
		}
	}
	const auto fileLength = cfilelength(file.get());
	if (fileLength < static_cast<int>(payloadOffset)) {
		throw std::runtime_error("D3D12 cube DDS does not contain a complete header");
	}
	const auto limit = static_cast<std::size_t>(fileLength);
	std::size_t fileBytes = payloadOffset, nativeBytes = 0;
	Image image;
	image.signature = entry.signature;
	image.width = width;
	image.height = height;
	image.format = format;
	// Both DDS and D3D subresources are face-major, then mip-major:
	// +X, -X, +Y, -Y, +Z, -Z. Keep each mip's exact texel/block footprint.
	for (UINT face = 0; face < 6; ++face) {
		for (UINT mip = 0; mip < mips; ++mip) {
			const auto extent = std::max(1u, width >> mip);
			const auto rowPitch = blockBytes ? ((extent + 3u) / 4u) * blockBytes : extent * 4u;
			const auto rows = blockBytes ? ((extent + 3u) / 4u) : extent;
			const auto size = static_cast<std::size_t>(rowPitch) * rows;
			const auto fileSize = blockBytes ? size : static_cast<std::size_t>(extent) * extent * channels;
			if (fileSize > limit - fileBytes || size > std::numeric_limits<std::size_t>::max() - nativeBytes) {
				throw std::runtime_error("D3D12 cube DDS subresource exceeds the file or native allocation");
			}
			fileBytes += fileSize;
			image.levels.push_back({nativeBytes, rowPitch, size});
			nativeBytes += size;
		}
	}
	if (fileBytes != limit) {
		throw std::runtime_error("D3D12 cube DDS payload does not match all declared faces and mips");
	}
	image.bytes.resize(nativeBytes);
	std::vector<std::uint8_t> bgr;
	for (std::size_t i = 0; i < image.levels.size(); ++i) {
		const auto& level = image.levels[i];
		auto* destination = image.bytes.data() + level.offset;
		const auto size = static_cast<int>(channels == 3 ? level.size / 4 * 3 : level.size);
		if (channels == 3) {
			bgr.resize(static_cast<std::size_t>(size));
		}
		if (cfread(channels == 3 ? bgr.data() : destination, 1, size, file.get()) != size) {
			throw std::runtime_error("Truncated native D3D12 cube DDS subresource");
		}
		if (channels == 3) {
			graphics::util::expand_BGR_to_BGRA(bgr.data(), destination, level.size / 4);
		} else if (channels == 4 && opaque) {
			for (std::size_t alpha = 3; alpha < level.size; alpha += 4) {
				destination[alpha] = 255;
			}
		}
	}
	return image;
}

const TextureUpload& EngineBitmaps::resolveCube(int handle, const SwapChain::Recording& frame, FrameUpload& upload)
{
	const auto* slot = handle >= 0 && bm_is_valid(handle) ? bm_get_slot(handle, true) : nullptr;
	if (slot && slot->entry.type == BM_TYPE_RENDER_TARGET_DYNAMIC) {
		const auto found = _targets.find(handle);
		if (found == _targets.end() || !found->second->color->isCube()) {
			throw std::invalid_argument("D3D12 cubemap sampling requires a cube render target");
		}
		auto& target = *found->second->color;
		target.prepareSampling(frame.commands, upload);
		return target;
	}
	// Supported DX10 BC7 uses a shared bitmap compression tag for both
	// ordinary 2D and cubes when BPTC is advertised. The reopened header
	// must establish the complete shape before allocating any cube.
	if (!slot || slot->entry.type != BM_TYPE_DDS ||
		(!isCubemap(slot->entry.comp_type) && slot->entry.comp_type != BM_TYPE_BC7)) {
		throw std::invalid_argument("D3D12 cube sampling requires a live file-backed DDS cubemap");
	}
	auto found = _cubes.find(handle);
	if (found == _cubes.end() || found->second.signature != slot->entry.signature) {
		auto cube = decodeCube(slot->entry);
		if (blockDecoder(cube.format).decode &&
			(cube.width % 4 || !supportsSampledDds(_device.Get(), cube.format, true))) {
			cube = expandCompressed(cube, 6, false);
		}
		found = _cubes.insert_or_assign(handle, std::move(cube)).first;
	}
	auto& image = found->second;
	if (!image.native) {
		image.native = std::make_unique<TextureUpload>(_device.Get(), image.width, image.height, 6,
			static_cast<UINT16>(image.levels.size() / 6), image.format, false, true);
	}
	upload.retain(image.native->resource());
	if (!image.native->available(upload)) {
		std::vector<TextureUpload::Source> sources;
		sources.reserve(image.levels.size());
		for (const auto& level : image.levels) {
			sources.push_back({image.bytes.data() + level.offset, level.pitch, level.size});
		}
		image.native->recordUpload(frame.commands, upload, sources.data(), static_cast<UINT>(sources.size()));
	}
	return *image.native;
}

EngineBitmaps::Image EngineBitmaps::expandCompressed(const Image& source, UINT faces, bool alphaMask)
{
	const auto decoder = blockDecoder(source.format);
	const bool expanded = alphaMask && source.format == DXGI_FORMAT_R8G8B8A8_UNORM;
	if ((!decoder.decode && !expanded) || !faces || source.levels.size() % faces || source.levels.empty() ||
		(alphaMask && faces != 1)) {
		throw std::invalid_argument("Invalid D3D12 BC fallback texture shape");
	}
	const auto levels = static_cast<UINT>(source.levels.size() / faces);
	Image result;
	result.signature = source.signature;
	result.width = source.width;
	result.height = source.height;
	result.format = alphaMask ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
	const UINT outBytes = alphaMask ? 1 : 4;
	const auto coverage = [](const std::uint8_t* pixel) {
		return static_cast<std::uint8_t>(((unsigned(pixel[0]) + pixel[1] + pixel[2]) / 3) * pixel[3] / 255);
	};
	alignas(16) std::array<std::uint8_t, 16> packed{};
	alignas(16) std::array<std::uint8_t, 64> tile{};
	for (UINT face = 0; face < faces; ++face) {
		for (UINT mip = 0; mip < (alphaMask ? 1u : levels); ++mip) {
			const auto& level = source.levels[face * levels + mip];
			const auto width = std::max(1u, source.width >> mip), height = std::max(1u, source.height >> mip);
			const auto cols = (width + 3u) / 4u, rows = (height + 3u) / 4u;
			const auto sourcePitch = expanded ? width * 4u : cols * decoder.bytes;
			const auto sourceRows = expanded ? height : rows;
			if (level.offset > source.bytes.size() || level.size > source.bytes.size() - level.offset ||
				level.pitch != sourcePitch || level.size != level.pitch * sourceRows) {
				throw std::invalid_argument("Invalid D3D12 BC fallback texture footprint");
			}
			const auto pitch = width * outBytes;
			const auto offset = result.bytes.size(), size = static_cast<std::size_t>(pitch) * height;
			result.levels.push_back({offset, pitch, size});
			result.bytes.resize(offset + size);
			if (expanded) {
				for (std::size_t pixel = 0; pixel < size; ++pixel) {
					result.bytes[offset + pixel] = coverage(source.bytes.data() + level.offset + pixel * 4);
				}
				continue;
			}
			for (UINT by = 0; by < rows; ++by) {
				for (UINT bx = 0; bx < cols; ++bx) {
					const auto start = level.offset + by * level.pitch + bx * decoder.bytes;
					std::memcpy(packed.data(), source.bytes.data() + start, decoder.bytes);
					decoder.decode(packed.data(), tile.data(), 16);
					for (UINT y = 0; y < 4 && y + by * 4 < height; ++y) {
						for (UINT x = 0; x < 4 && x + bx * 4 < width; ++x) {
							const auto* in = tile.data() + (y * 4 + x) * 4;
							auto* out = result.bytes.data() + offset + (by * 4 + y) * pitch + (bx * 4 + x) * outBytes;
							if (alphaMask) {
								*out = coverage(in);
							} else {
								std::memcpy(out, in, 4);
							}
						}
					}
				}
			}
		}
	}
	return result;
}

EngineBitmaps::Image& EngineBitmaps::decodedImage(int handle, bool alphaMask)
{
	const auto* slot = bm_get_slot(handle, true);
	if (!slot || slot->entry.type == BM_TYPE_NONE) {
		throw std::invalid_argument("No live FreeSpace bitmap slot for Direct3D");
	}
	const auto c = compressed(slot->entry.comp_type);
	if (slot->entry.type == BM_TYPE_3D || isCubemap(slot->entry.comp_type) ||
		(bm_is_compressed(handle) && !c.bytesPerBlock) ||
		(alphaMask && slot->entry.type == BM_TYPE_USER && slot->entry.info.user.bpp == 16)) {
		throw std::invalid_argument("Unsupported Direct3D bitmap format for a 2D texture or mask");
	}
	auto& variants = _images[alphaMask ? 1 : 0];
	auto found = variants.find(handle);
	if (found != variants.end() && found->second.signature != slot->entry.signature) {
		variants.erase(found);
		found = variants.end();
	}
	if (found == variants.end()) {
		const auto& entry = slot->entry;
		if (entry.comp_type == BM_TYPE_BC7 && !isPlainBc7Dds(entry)) {
			throw std::invalid_argument("D3D12 BC7 2D cannot alias a cube, volume or texture array");
		}
		if (alphaMask && c.bytesPerBlock) {
			auto mask = expandCompressed(decodedImage(handle, false), 1, true);
			remember(handle, true, std::move(mask));
			return variants.at(handle);
		}
		const auto color = _images[0].find(handle);
		if (alphaMask && color != _images[0].end() && color->second.streamed &&
			color->second.signature == entry.signature) {
			const auto& source = color->second;
			Image mask;
			mask.signature = entry.signature;
			mask.streamed = true;
			mask.width = source.width;
			mask.height = source.height;
			mask.format = DXGI_FORMAT_R8_UNORM;
			mask.bytes.resize(static_cast<std::size_t>(mask.width) * mask.height);
			for (std::size_t i = 0; i < mask.bytes.size(); ++i) {
				const auto* bgra = source.bytes.data() + i * 4;
				mask.bytes[i] = static_cast<std::uint8_t>(
					((static_cast<unsigned>(bgra[0]) + bgra[1] + bgra[2]) / 3) * bgra[3] / 255);
			}
			mask.levels = {{0, mask.width, mask.bytes.size()}};
			remember(handle, true, std::move(mask));
			return variants.at(handle);
		}
		if (isPcx(entry)) {
			stagePcxVariant(handle, entry, alphaMask);
			return variants.at(handle);
		}
		const bool multichannelUserMask = alphaMask && entry.type == BM_TYPE_USER && entry.info.user.bpp > 8;
		const bool lockCoverage = alphaMask && !multichannelUserMask;
		// Reduced ANI frames use the shared decoder's 16-bit color resize
		// loop. Keep that bulk decode at its supported output depth.
		const int depth = c.bytesPerBlock ? c.bpp : lockCoverage ? 8 :
			multichannelUserMask ? entry.info.user.bpp : entry.type == BM_TYPE_ANI ? 16 : 32;
		const UINT flags = c.bytesPerBlock ? c.lockFlags : lockCoverage ? BMP_AABITMAP :
			multichannelUserMask ? BMP_TEX_OTHER : BMP_TEX_XPARENT;
		auto* image = bm_lock(handle, depth, flags);
		if (!image) {
			throw std::runtime_error("Could not decode engine bitmap for D3D12");
		}
		struct Unlock {
			int handle;
			~Unlock() { bm_unlock(handle); }
		} unlock{handle};
		// The shared data callback has staged the engine interpretation.
		// If this draw wants coverage from that color image, derive it only
		// here while the exact decoded bytes are still locked.
		found = variants.find(handle);
		if (alphaMask && found == variants.end()) {
			stageMask(handle, *image);
			found = variants.find(handle);
		}
		if (found == variants.end()) {
			throw std::runtime_error("Bitmap decoder returned no supported native D3D12 image");
		}
	}
	return found->second;
}

std::uint8_t* EngineBitmaps::lookupBitmap(int handle, int* widthOut, int* heightOut)
{
	if (widthOut) *widthOut = 0;
	if (heightOut) *heightOut = 0;
	if (!widthOut || !heightOut || handle < 0 || !bm_is_valid(handle)) {
		return nullptr;
	}
	const auto* slot = bm_get_slot(handle, true);
	// BMPMan caches lookup bytes by handle. User bitmap backing memory
	// can change before its first explicit streamed revision.
	if (!slot || slot->entry.type == BM_TYPE_USER || slot->entry.type == BM_TYPE_RENDER_TARGET_STATIC ||
		slot->entry.type == BM_TYPE_RENDER_TARGET_DYNAMIC || slot->entry.type == BM_TYPE_3D ||
		isCubemap(slot->entry.comp_type) || (slot->entry.comp_type == BM_TYPE_BC7 && !isPlainBc7Dds(slot->entry))) {
		return nullptr;
	}
	const bool hasAlpha = bm_has_alpha_channel(handle);
	const Image* image;
	try {
		image = &decodedImage(handle, false);
	} catch (const std::invalid_argument&) {
		return nullptr;
	} catch (const std::runtime_error&) {
		return nullptr;
	}
	if (image->streamed || !image->width || !image->height || image->levels.empty()) {
		return nullptr;
	}
	const auto w = static_cast<std::size_t>(image->width);
	const auto h = static_cast<std::size_t>(image->height);
	const auto& top = image->levels.front();
	const auto channels = hasAlpha ? 4u : 3u;
	void (*decode)(const void*, void*, int) = nullptr;
	std::size_t blockBytes = 0, pixelBytes = 0;
	switch (image->format) {
	case DXGI_FORMAT_BC1_UNORM: decode = bcdec_bc1; blockBytes = BCDEC_BC1_BLOCK_SIZE; break;
	case DXGI_FORMAT_BC2_UNORM: decode = bcdec_bc2; blockBytes = BCDEC_BC2_BLOCK_SIZE; break;
	case DXGI_FORMAT_BC3_UNORM: decode = bcdec_bc3; blockBytes = BCDEC_BC3_BLOCK_SIZE; break;
	case DXGI_FORMAT_BC7_UNORM: decode = bcdec_bc7; blockBytes = BCDEC_BC7_BLOCK_SIZE; break;
	case DXGI_FORMAT_R8_UNORM: pixelBytes = 1; break;
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM: pixelBytes = 4; break;
	default: return nullptr;
	}
	const auto sourceRows = decode ? (h + 3) / 4 : h;
	const auto sourceRowBytes = decode ? ((w + 3) / 4) * blockBytes : w * pixelBytes;
	if (top.offset > image->bytes.size() || top.size > image->bytes.size() - top.offset ||
		top.pitch < sourceRowBytes || top.size < sourceRowBytes ||
		(sourceRows - 1) > (top.size - sourceRowBytes) / top.pitch) {
		return nullptr;
	}
	auto* dst = static_cast<std::uint8_t*>(vm_malloc(w * h * channels, memory::quiet_alloc));
	if (!dst) return nullptr;
	const auto* src = image->bytes.data() + top.offset;
	if (decode) {
		// The shared BC decoder produces RGBA. Crop padded edge blocks.
		alignas(16) std::array<std::uint8_t, 16> packed{};
		alignas(16) std::array<std::uint8_t, 64> tile{};
		for (std::size_t by = 0; by < sourceRows; ++by) {
			const auto copyRows = std::min<std::size_t>(4, h - by * 4);
			for (std::size_t bx = 0; bx < (w + 3) / 4; ++bx) {
				const auto copyWidth = std::min<std::size_t>(4, w - bx * 4);
				std::memcpy(packed.data(), src + by * top.pitch + bx * blockBytes, blockBytes);
				decode(packed.data(), tile.data(), 16);
				for (std::size_t row = 0; row < copyRows; ++row) {
					auto* out = dst + ((by * 4 + row) * w + bx * 4) * channels;
					const auto* in = tile.data() + row * 16;
					if (hasAlpha) std::memcpy(out, in, copyWidth * 4);
					else graphics::util::convert_RGBA8888_to_RGB888(in, out, copyWidth);
				}
			}
		}
	} else {
		for (std::size_t y = 0; y < h; ++y) {
			const auto* in = src + y * top.pitch;
			auto* out = dst + y * w * channels;
			switch (image->format) {
			case DXGI_FORMAT_R8_UNORM:
				if (hasAlpha) graphics::util::expand_R8_to_RGBA(in, out, w);
				else graphics::util::expand_R8_to_RGB(in, out, w);
				break;
			case DXGI_FORMAT_B8G8R8A8_UNORM:
				if (hasAlpha) graphics::util::convert_BGRA8888_to_RGBA8888(in, out, w);
				else graphics::util::convert_BGRA8888_to_RGB888(in, out, w);
				break;
			default:
				if (hasAlpha) std::memcpy(out, in, w * 4);
				else graphics::util::convert_RGBA8888_to_RGB888(in, out, w);
				break;
			}
		}
	}
	*widthOut = static_cast<int>(w);
	*heightOut = static_cast<int>(h);
	return dst;
}

UINT EngineBitmaps::arrayLayerCount(int handle) const
{
	if (handle < 0 || !bm_is_valid(handle)) {
		throw std::invalid_argument("Invalid D3D12 animated bitmap handle");
	}
	int layers = 0;
	if (bm_get_base_frame(handle, &layers) != handle || layers < 1 ||
		layers > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION ||
		handle > std::numeric_limits<int>::max() - (layers - 1)) {
		throw std::invalid_argument("D3D12 animated bitmap requires a valid base frame and layer count");
	}
	const auto* slot = bm_get_slot(handle, true);
	if (!slot || slot->entry.type == BM_TYPE_NONE ||
		(layers > 1 && (!bm_is_texture_array(handle) || !canArray(slot->entry)))) {
		throw std::invalid_argument("D3D12 bitmap arrays require homogeneous stock animation frames");
	}
	return static_cast<UINT>(layers);
}

const TextureUpload& EngineBitmaps::resolveArray(int handle, const SwapChain::Recording& frame, FrameUpload& upload)
{
	const auto layers = arrayLayerCount(handle);
	if (layers == 1) {
		return resolve(handle, false, frame, upload);
	}
	std::vector<const Image*> images;
	std::vector<std::uint64_t> revisions;
	images.reserve(layers);
	revisions.reserve(layers);
	const auto type = bm_get_type(handle);
	const auto memberSlot = [handle, type](int member, UINT layer) {
		const auto* slot = bm_is_valid(member) ? bm_get_slot(member, true) : nullptr;
		if (!slot || !canArray(slot->entry) || slot->entry.type != type ||
			bm_get_base_frame(member) != handle || bm_get_array_index(member) != static_cast<int>(layer)) {
			throw std::invalid_argument("D3D12 bitmap array is missing a contiguous animation member");
		}
		return slot;
	};
	for (int attempt = 0; attempt < 2; ++attempt) {
		images.clear();
		// A later ANI/APNG cache miss can bulk-decode all CPU frames, and
		// bump earlier slot signatures. Do not keep cache references while
		// invoking locks. Gather only after the whole family was touched.
		for (UINT i = 0; i < layers; ++i) {
			const int member = handle + static_cast<int>(i);
			memberSlot(member, i);
			decodedImage(member, false);
		}
		for (UINT i = 0; i < layers; ++i) {
			const int member = handle + static_cast<int>(i);
			const auto* slot = memberSlot(member, i);
			const auto found = _images[0].find(member);
			if (found == _images[0].end() || found->second.signature != slot->entry.signature) {
				break;
			}
			images.push_back(&found->second);
		}
		if (images.size() == layers) {
			break;
		}
	}
	if (images.size() != layers) {
		throw std::runtime_error("D3D12 could not obtain a coherent animation array decode");
	}
	for (const auto* decoded : images) {
		const auto& image = *decoded;
		if (image.levels.empty() || image.levels.size() > D3D12_REQ_MIP_LEVELS) {
			throw std::runtime_error("Invalid D3D12 animated bitmap mip chain");
		}
		if (decoded != images.front()) {
			const auto& first = *images.front();
			const auto sameLevel = [](const Level& a, const Level& b) {
				return a.pitch == b.pitch && a.size == b.size;
			};
			if (image.width != first.width || image.height != first.height || image.format != first.format ||
				!std::equal(image.levels.begin(), image.levels.end(), first.levels.begin(), first.levels.end(), sameLevel)) {
				throw std::invalid_argument("D3D12 bitmap array frames do not have the same native format and extent");
			}
		}
		revisions.push_back(image.revision);
	}

	const auto found = _arrays.find(handle);
	const bool matching = found != _arrays.end() && found->second.revisions == revisions;
	if (matching && found->second.native->available(upload)) {
		return *found->second.native;
	}

	// D3D12 subresources are mip-major within each array layer. Upload
	// from the decoded residents without making a second CPU bitmap copy.
	const auto& first = *images.front();
	std::vector<TextureUpload::Source> sources;
	sources.reserve(layers * first.levels.size());
	for (const auto* image : images) {
		for (const auto& level : image->levels) {
			sources.push_back({image->bytes.data() + level.offset, level.pitch, level.size});
		}
	}
	if (matching) {
		// The old upload may have been discarded before executing.
		found->second.native->recordUpload(frame.commands, upload, sources.data(), static_cast<UINT>(sources.size()));
		return *found->second.native;
	}
	// Never repurpose a submitted native texture for new frame contents.
	// Command lists may still reference the old array; FrameUpload owns
	// those references until their slot fence retires.
	ImageArray replacement;
	replacement.revisions = std::move(revisions);
	replacement.native = std::make_unique<TextureUpload>(_device.Get(), first.width, first.height,
		static_cast<UINT16>(layers), static_cast<UINT16>(first.levels.size()), first.format);
	replacement.native->recordUpload(frame.commands, upload, sources.data(), static_cast<UINT>(sources.size()));
	return *_arrays.insert_or_assign(handle, std::move(replacement)).first->second.native;
}

int EngineBitmaps::makeTarget(int handle, int* width, int* height, int* bpp, int* levels, int flags)
{
	// Dynamic targets are GPU-only. Static CPU readback is a separate feature.
	constexpr int supportedFlags = BMP_FLAG_RENDER_TARGET_DYNAMIC | BMP_FLAG_CUBEMAP |
		BMP_FLAG_RENDER_TARGET_MIPMAP | BMP_FLAG_RENDER_TARGET_HDR |
		BMP_FLAG_RENDER_TARGET_FLOAT32 | BMP_FLAG_RENDER_TARGET_DEPTH_ATTACHMENT;
	const bool cube = (flags & BMP_FLAG_CUBEMAP) != 0;
	if (handle < 0 || !width || !height || !bpp || !levels || (flags & ~supportedFlags) ||
		*width <= 0 || *height <= 0 || *width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		*height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || (cube && *width != *height)) {
		return 0;
	}
	const auto format = (flags & BMP_FLAG_RENDER_TARGET_FLOAT32) ? DXGI_FORMAT_R32G32B32A32_FLOAT :
		(flags & BMP_FLAG_RENDER_TARGET_HDR) ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
	UINT16 mipCount = 1;
	if (flags & BMP_FLAG_RENDER_TARGET_MIPMAP) {
		for (auto extent = std::max(*width, *height); extent > 1; extent >>= 1) {
			++mipCount;
		}
	}
	try {
		auto target = std::make_shared<TargetImage>();
		if (mipCount > 1) {
			auto& pass = _targetMipPasses[format];
			if (!pass) {
				const auto shader = embeddedStockShader(StockShader::SceneCopy);
				if (!shader) {
					return 0;
				}
				pass = std::make_unique<FullscreenPass>(_device.Get(), format, 0, shader.vertex, shader.pixel);
			}
			target->mipPass = pass.get();
		}
		target->width = static_cast<UINT>(*width);
		target->height = static_cast<UINT>(*height);
		target->format = format;
		target->color = std::make_unique<TextureUpload>(_device.Get(), target->width, target->height,
			cube ? 6 : 1, mipCount, format, true, cube);
		if (flags & BMP_FLAG_RENDER_TARGET_DEPTH_ATTACHMENT) {
			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_DEFAULT;
			heap.CreationNodeMask = heap.VisibleNodeMask = 1;
			D3D12_RESOURCE_DESC depth{};
			depth.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			depth.Width = target->width;
			depth.Height = target->height;
			depth.DepthOrArraySize = cube ? 6 : 1;
			depth.MipLevels = 1;
			depth.Format = TargetDepthFormat;
			depth.SampleDesc.Count = 1;
			depth.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
			D3D12_CLEAR_VALUE clear{};
			clear.Format = TargetDepthFormat;
			clear.DepthStencil.Depth = 1.0f;
			check(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &depth, D3D12_RESOURCE_STATE_DEPTH_WRITE,
				&clear, IID_PPV_ARGS(target->depth.GetAddressOf())), "Create D3D12 bitmap depth target");
			D3D12_DESCRIPTOR_HEAP_DESC dsv{};
			dsv.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
			dsv.NumDescriptors = depth.DepthOrArraySize;
			check(_device->CreateDescriptorHeap(&dsv, IID_PPV_ARGS(target->dsv.GetAddressOf())), "Create D3D12 bitmap DSV heap");
			auto handleAtFace = target->dsv->GetCPUDescriptorHandleForHeapStart();
			const auto stride = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
			for (UINT face = 0; face < dsv.NumDescriptors; ++face, handleAtFace.ptr += stride) {
				D3D12_DEPTH_STENCIL_VIEW_DESC view{};
				view.Format = TargetDepthFormat;
				view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
				view.Texture2DArray.FirstArraySlice = face;
				view.Texture2DArray.ArraySize = 1;
				_device->CreateDepthStencilView(target->depth.Get(), &view, handleAtFace);
			}
		}
		_targets.insert_or_assign(handle, std::move(target));
	} catch (const HResultError&) {
		return 0;
	} catch (const std::bad_alloc&) {
		return 0;
	}
	*bpp = format == DXGI_FORMAT_R32G32B32A32_FLOAT ? 128 : format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 64 : 32;
	*levels = mipCount;
	return 1;
}

bool EngineBitmaps::canRenderTo(int handle, int face) const
{
	const auto found = _targets.find(handle);
	if (!bm_is_valid(handle) || bm_is_render_target(handle) != BM_TYPE_RENDER_TARGET_DYNAMIC || found == _targets.end()) {
		return false;
	}
	return found->second->color->isCube() ? face >= 0 && face < 6 : face == -1 || face == 0;
}

EngineBitmaps::RenderTarget EngineBitmaps::beginTarget(int handle, const SwapChain::Recording& frame,
	FrameUpload& upload, int face)
{
	if (_activeTarget || !canRenderTo(handle, face)) {
		throw std::logic_error("D3D12 requires a valid bitmap target and no open bitmap render pass");
	}
	const auto& target = _targets.at(handle);
	const auto layer = static_cast<UINT>(std::max(face, 0));
	const auto start = target->dsv ? target->dsv->GetCPUDescriptorHandleForHeapStart() : D3D12_CPU_DESCRIPTOR_HANDLE{};
	const auto stride = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	const D3D12_CPU_DESCRIPTOR_HANDLE dsv{start.ptr ? start.ptr + static_cast<SIZE_T>(layer) * stride : 0};
	if (target->depthInitialized &&
		target->depthInitialized->state == FrameUpload::SubmissionState::Recording &&
		!upload.owns(target->depthInitialized)) {
		throw std::logic_error("D3D12 bitmap depth initialization is pending on another recording");
	}
	const bool initializeDepth = dsv.ptr && (!target->depthInitialized ||
		target->depthInitialized->state == FrameUpload::SubmissionState::Discarded);
	const auto depthTicket = initializeDepth ? upload.ticket() : nullptr;
	if (target->depth) {
		upload.retain(target->depth.Get());
	}
	const auto rtv = target->color->beginRendering(frame.commands, upload, layer);
	if (initializeDepth) {
		for (UINT i = 0; i < target->color->layerCount(); ++i) {
			frame.commands->ClearDepthStencilView({start.ptr + static_cast<SIZE_T>(i) * stride},
				D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
		}
		target->depthInitialized = depthTicket;
	}
	++target->contentRevision;
	target->irradianceTicket.reset();
	_activeTarget = target;
	_activeTargetFace = layer;
	return {rtv, dsv, target->format, target->width, target->height};
}

void EngineBitmaps::endTarget(const SwapChain::Recording& frame, FrameDescriptors& descriptors, FrameUpload& upload)
{
	if (!_activeTarget) {
		throw std::logic_error("No active D3D12 bitmap render target");
	}
	const auto target = std::move(_activeTarget);
	target->color->endRendering(frame.commands);
	if (target->mipPass) {
		target->color->generateMips(frame.commands, descriptors, upload, *target->mipPass, _activeTargetFace);
	}
}

void EngineBitmaps::abandonTarget() noexcept
{
	if (_activeTarget) {
		_activeTarget->color->abandonRendering();
		_activeTarget.reset();
	}
}

ID3D12Resource* EngineBitmaps::activeReadbackColor() const noexcept
{
	return _activeTarget && !_activeTarget->color->isCube() && _activeTarget->format == DXGI_FORMAT_R8G8B8A8_UNORM
		? _activeTarget->color->resource() : nullptr;
}

bool EngineBitmaps::generateIrradiance(int environment, int target, const SwapChain::Recording& frame,
	FrameDescriptors& descriptors, FrameUpload& upload)
{
	if (_activeTarget || !frame.commands || environment < 0 || environment == target || !bm_is_valid(environment) ||
		!canRenderTo(target, 0)) {
		return false;
	}
	const auto output = _targets.at(target);
	if (!output->color->isCube() || output->width != 16 || output->height != 16 || output->depth ||
		output->format != DXGI_FORMAT_R8G8B8A8_UNORM || !output->mipPass) {
		return false; // Stock irrmap-f.sdr hardcodes the 16px face extent.
	}
	if (!_irradiancePass) {
		const auto shader = embeddedStockShader(StockShader::Irradiance);
		if (!shader) {
			return false;
		}
		_irradiancePass = std::make_unique<FullscreenPass>(_device.Get(), output->format, sizeof(std::int32_t),
			shader.vertex, shader.pixel, D3D12_SRV_DIMENSION_TEXTURECUBE);
	}
	const TextureUpload* input;
	try {
		input = &resolveCube(environment, frame, upload);
	} catch (const HResultError& error) {
		if (error.code() == DXGI_ERROR_UNSUPPORTED || error.code() == E_INVALIDARG) return false;
		throw;
	} catch (const std::invalid_argument&) {
		return false;
	} catch (const std::runtime_error&) {
		return false; // malformed DDS payload
	}
	if (!input->resource() || input->resource() == output->color->resource()) {
		return false;
	}
	const auto ticket = upload.ticket();
	output->irradianceTicket.reset();
	for (std::int32_t face = 0; face < 6; ++face) {
		const auto view = beginTarget(target, frame, upload, face);
		try {
			_irradiancePass->draw(frame.commands, descriptors, upload,
				{output->color->resource(), view.rtv, view.width, view.height},
				{input->resource(), input->describeCube()}, &face);
			endTarget(frame, descriptors, upload);
		} catch (...) {
			abandonTarget();
			throw; // The partial recording must be dropped by its owner.
		}
	}
	output->irradianceSource = environment;
	output->irradianceSourceSignature = bm_get_slot(environment, true)->entry.signature;
	const auto dynamicSource = _targets.find(environment);
	output->irradianceSourceRevision = dynamicSource != _targets.end() ? dynamicSource->second->contentRevision : 0;
	output->irradianceTicket = ticket;
	return true;
}

bool EngineBitmaps::hasIrradiance(int environment, int target, const FrameUpload& upload) const
{
	const auto it = _targets.find(target);
	if (it == _targets.end() || it->second->irradianceSource != environment || !bm_is_valid(environment)) {
		return false;
	}
	const auto* slot = bm_get_slot(environment, true);
	const auto dynamicSource = _targets.find(environment);
	const auto revision = dynamicSource != _targets.end() ? dynamicSource->second->contentRevision : 0;
	const auto& ticket = it->second->irradianceTicket;
	return slot && slot->entry.signature == it->second->irradianceSourceSignature &&
		revision == it->second->irradianceSourceRevision && ticket &&
		(ticket->state == FrameUpload::SubmissionState::Submitted || upload.owns(ticket));
}

void EngineBitmaps::install(screen& target)
{
	// CPU-backed images are created only on first resolve. Render targets
	// allocate eagerly to report unsupported formats through bmpman.
	target.gf_bm_init = [](bitmap_slot*) {};
	target.gf_bm_create = [](bitmap_slot*) {};
	target.gf_bm_data = [this](int handle, bitmap* data) { return data && stage(handle, *data); };
	target.gf_update_texture = [this](int handle, int bpp, const ubyte* data, int width, int height) {
		updateTexture(handle, bpp, data, width, height);
	};
	target.gf_get_bitmap_from_texture = [this](int handle, int* width, int* height) {
		return lookupBitmap(handle, width, height);
	};
	target.gf_bm_make_render_target = [this](int handle, int* width, int* height, int* bpp, int* levels, int flags) {
		return makeTarget(handle, width, height, bpp, levels, flags);
	};
	target.gf_bm_free_data = [this](bitmap_slot* slot, bool) {
		if (slot) {
			// Shared bitmap-manager animations call this once per slot.
			if (slot->entry.type != BM_TYPE_NONE) {
				_targets.erase(slot->entry.handle);
				_cubes.erase(slot->entry.handle);
				_volumes.erase(slot->entry.handle);
				if (canArray(slot->entry)) {
					_arrays.erase(slot->entry.info.ani.first_frame);
				}
				for (auto& variants : _images) {
					variants.erase(slot->entry.handle);
				}
			}
		}
	};
}

} // namespace graphics::directx12
