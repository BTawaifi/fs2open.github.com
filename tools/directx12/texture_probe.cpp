#include "graphics/directx12/device.h"
#include "graphics/directx12/texture_upload.h"
#include "graphics/directx12/fullscreen_pass.h"
#include "graphics/directx12/shader_pack.h"
#include "graphics/directx12/stock_smaa.h"
#include "graphics/directx12/stock_msaa_resolve.h"
#include "graphics/directx12/scene_targets.h"
#include <d3dcompiler.h>
#include "graphics/opengl/SmaaAreaTex.h"
#include "graphics/opengl/SmaaSearchTex.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>

namespace dx = graphics::directx12;
namespace {

using Microsoft::WRL::ComPtr;
constexpr UINT Mips = 2;
constexpr UINT Layers = 2;
constexpr UINT Subresources = Mips * Layers;

struct LocalEvent {
	HANDLE value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	LocalEvent()
	{
		if (!value) {
			throw dx::HResultError(HRESULT_FROM_WIN32(GetLastError()), "Create texture transfer fence event");
		}
	}
	~LocalEvent() { CloseHandle(value); }
	LocalEvent(const LocalEvent&) = delete;
	LocalEvent& operator=(const LocalEvent&) = delete;
};

D3D12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE type)
{
	D3D12_HEAP_PROPERTIES value{};
	value.Type = type;
	value.CreationNodeMask = 1;
	value.VisibleNodeMask = 1;
	return value;
}

ComPtr<ID3D12Resource> makeBuffer(ID3D12Device* device, UINT64 size, D3D12_HEAP_TYPE type,
	D3D12_RESOURCE_STATES initialState)
{
	ComPtr<ID3D12Resource> buffer;
	auto properties = heap(type);
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = size;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	dx::check(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, initialState, nullptr,
		IID_PPV_ARGS(buffer.GetAddressOf())), "Create aligned texture transfer buffer");
	return buffer;
}

std::uint8_t pattern(UINT subresource, UINT row, UINT byte)
{
	return static_cast<std::uint8_t>((83u * subresource + 29u * row + 13u * byte) & 255u);
}

void transition(ID3D12GraphicsCommandList* commands, ID3D12Resource* image, UINT subresource,
	D3D12_RESOURCE_STATES oldState, D3D12_RESOURCE_STATES newState)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {image, subresource, oldState, newState};
	commands->ResourceBarrier(1, &barrier);
}

void waitForCopy(ID3D12Device* device, ID3D12Fence* fence, const LocalEvent& event)
{
	constexpr auto Removed = std::numeric_limits<UINT64>::max();
	auto completed = fence->GetCompletedValue();
	if (completed == Removed) {
		throw dx::HResultError(device->GetDeviceRemovedReason(), "Texture transfer device removed");
	}
	if (completed < 1) {
		dx::check(fence->SetEventOnCompletion(1, event.value), "Arm texture-transfer completion");
		const auto result = WaitForSingleObject(event.value, 10000);
		if (result != WAIT_OBJECT_0) {
			const auto error = result == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
			throw dx::HResultError(HRESULT_FROM_WIN32(error), "Wait for texture transfer");
		}
		completed = fence->GetCompletedValue();
		if (completed == Removed) {
			throw dx::HResultError(device->GetDeviceRemovedReason(), "Texture transfer device removed");
		}
		if (completed < 1) {
			throw dx::HResultError(E_FAIL, "Verify texture transfer completion");
		}
	}
}

void validateCubeTarget(const dx::Device& device)
{
	auto* gpu = device.gpu.Get();
	constexpr UINT side = 9, levels = 4, faces = 6, count = levels * faces;
	constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
	constexpr auto readable = static_cast<D3D12_RESOURCE_STATES>(
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	dx::TextureUpload cube(gpu, side, side, faces, levels, format, true, true);
	dx::FrameUpload upload(gpu);
	dx::FrameDescriptors descriptors(gpu);
	ComPtr<ID3D12CommandAllocator> allocator;
	dx::check(gpu->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf())),
		"Create cube target allocator");
	ComPtr<ID3D12GraphicsCommandList> commands;
	dx::check(gpu->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
		IID_PPV_ARGS(commands.GetAddressOf())), "Create cube target list");
	upload.begin(0);
	cube.beginRendering(commands.Get(), upload, 5);
	bool rejected = false;
	try {
		cube.prepareSampling(commands.Get(), upload);
	} catch (const std::logic_error&) {
		rejected = true;
	}
	if (!rejected) throw std::runtime_error("D3D12 allowed sampling a writable cubemap");
	cube.abandonRendering();
	dx::check(commands->Close(), "Close discarded cube target list");
	upload.finish(false);
	if (cube.available(upload)) throw std::runtime_error("Discarded cube initialization became readable");

	dx::check(allocator->Reset(), "Reset cube target allocator");
	dx::check(commands->Reset(allocator.Get(), nullptr), "Reset cube target list");
	upload.begin(0);
	descriptors.begin(0);
	std::unique_ptr<dx::FullscreenPass> mipPass;
	if (const auto shader = dx::embeddedStockShader(dx::StockShader::SceneCopy)) {
		mipPass = std::make_unique<dx::FullscreenPass>(gpu, format, 0, shader.vertex, shader.pixel);
	}
	for (UINT face : {2u, 5u}) {
		const std::array<float, 4> color{face == 2 ? 1.0f : 0.0f, 0, face == 5 ? 1.0f : 0.0f, 1};
		const auto rtv = cube.beginRendering(commands.Get(), upload, face);
		commands->ClearRenderTargetView(rtv, color.data(), 0, nullptr);
		cube.endRendering(commands.Get());
		if (mipPass) cube.generateMips(commands.Get(), descriptors, upload, *mipPass, face);
	}
	std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, count> footprints{};
	std::array<UINT, count> rows{};
	std::array<UINT64, count> rowBytes{};
	UINT64 bytes = 0;
	const auto desc = cube.resource()->GetDesc();
	gpu->GetCopyableFootprints(&desc, 0, count, 0, footprints.data(), rows.data(), rowBytes.data(), &bytes);
	if (!bytes || bytes > 65536) throw std::runtime_error("Unexpected cube readback footprint");
	const auto download = makeBuffer(gpu, bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
	for (UINT i = 0; i < count; ++i) {
		D3D12_TEXTURE_COPY_LOCATION source{}, destination{};
		source.pResource = cube.resource();
		source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		source.SubresourceIndex = i;
		destination.pResource = download.Get();
		destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		destination.PlacedFootprint = footprints[i];
		transition(commands.Get(), cube.resource(), i, readable, D3D12_RESOURCE_STATE_COPY_SOURCE);
		commands->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
		transition(commands.Get(), cube.resource(), i, D3D12_RESOURCE_STATE_COPY_SOURCE, readable);
	}
	dx::check(commands->Close(), "Close cube target list");
	descriptors.seal();
	ComPtr<ID3D12Fence> fence;
	dx::check(gpu->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())), "Create cube target fence");
	const LocalEvent event;
	ID3D12CommandList* lists[]{commands.Get()};
	device.graphicsQueue->ExecuteCommandLists(1, lists);
	upload.finish(true);
	dx::check(device.graphicsQueue->Signal(fence.Get(), 1), "Signal cube target completion");
	waitForCopy(gpu, fence.Get(), event);
	void* mapped = nullptr;
	const D3D12_RANGE read{0, static_cast<SIZE_T>(bytes)};
	dx::check(download->Map(0, &read, &mapped), "Map cube target readback");
	const auto* data = static_cast<const std::uint8_t*>(mapped);
	bool same = true;
	for (UINT i = 0; i < count; ++i) {
		const auto face = i / levels;
		const bool painted = (face == 2 || face == 5) && (i % levels == 0 || mipPass);
		const std::array<std::uint8_t, 4> expected{static_cast<std::uint8_t>(painted && face == 2 ? 255 : 0),
			0, static_cast<std::uint8_t>(painted && face == 5 ? 255 : 0), static_cast<std::uint8_t>(painted ? 255 : 0)};
		for (UINT y = 0; y < rows[i]; ++y) {
			const auto* row = data + footprints[i].Offset + y * footprints[i].Footprint.RowPitch;
			for (UINT64 b = 0; b < rowBytes[i]; ++b) same &= row[b] == expected[b % 4];
		}
	}
	const D3D12_RANGE noWrites{0, 0};
	download->Unmap(0, &noWrites);
	if (!same) throw std::runtime_error("Cube target lost face, mip or discarded-initialization separation");
	std::puts(mipPass ? "PASS: cubemap target isolation, discard and generated mips" :
		"PASS: cubemap target isolation and discard");
}

void validateTextureVolume(const dx::Device& device)
{
	constexpr UINT w = 5, h = 3, d = 4, row = 27, slice = row * h + 5;
	constexpr auto readable = static_cast<D3D12_RESOURCE_STATES>(
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	auto* gpu = device.gpu.Get();
	dx::TextureVolume volume(gpu, w, h, d);
	const auto desc = volume.resource()->GetDesc();
	const auto view = dx::TextureVolume::describe();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D || desc.DepthOrArraySize != d ||
		view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE3D || view.Format != DXGI_FORMAT_R8G8B8A8_UNORM) {
		throw std::runtime_error("D3D12 volume used a flat or incorrectly typed texture");
	}
	std::array<std::uint8_t, slice * d> pixels{};
	pixels.fill(0xdd);
	for (UINT z = 0; z < d; ++z)
		for (UINT y = 0; y < h; ++y)
			for (UINT x = 0; x < w * 4; ++x) pixels[z * slice + y * row + x] = pattern(z, y, x);
	dx::FrameUpload upload(gpu);
	ComPtr<ID3D12CommandAllocator> allocator;
	dx::check(gpu->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf())),
		"Create volume transfer allocator");
	ComPtr<ID3D12GraphicsCommandList> commands;
	dx::check(gpu->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
		IID_PPV_ARGS(commands.GetAddressOf())), "Create volume transfer list");
	upload.begin(0);
	bool rejected = false;
	try {
		volume.recordUpload(commands.Get(), upload, {pixels.data(), row, row, pixels.size()});
	} catch (const std::invalid_argument&) {
		rejected = true;
	}
	if (!rejected || volume.available(upload)) throw std::runtime_error("Invalid volume slice pitch was accepted");
	volume.recordUpload(commands.Get(), upload, {pixels.data(), row, slice, pixels.size()});
	dx::check(commands->Close(), "Close discarded volume upload");
	upload.finish(false);
	if (volume.available(upload)) throw std::runtime_error("Discarded volume upload was published");
	dx::check(allocator->Reset(), "Reset volume transfer allocator");
	dx::check(commands->Reset(allocator.Get(), nullptr), "Reopen volume transfer list");
	upload.begin(0);
	upload.allocate(17, 4);
	volume.recordUpload(commands.Get(), upload, {pixels.data(), row, slice, pixels.size()});
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed{};
	UINT rows = 0;
	UINT64 rowBytes = 0, total = 0;
	gpu->GetCopyableFootprints(&desc, 0, 1, 0, &placed, &rows, &rowBytes, &total);
	if (rows != h || rowBytes != w * 4 || placed.Footprint.Depth != d || !total || total > 65536) {
		throw std::runtime_error("Unexpected D3D12 volume footprint");
	}
	const auto download = makeBuffer(gpu, total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
	D3D12_TEXTURE_COPY_LOCATION input{}, output{};
	input.pResource = volume.resource();
	input.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	output.pResource = download.Get();
	output.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	output.PlacedFootprint = placed;
	transition(commands.Get(), volume.resource(), 0, readable, D3D12_RESOURCE_STATE_COPY_SOURCE);
	commands->CopyTextureRegion(&output, 0, 0, 0, &input, nullptr);
	transition(commands.Get(), volume.resource(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, readable);
	dx::check(commands->Close(), "Close volume transfer list");
	ComPtr<ID3D12Fence> fence;
	dx::check(gpu->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())), "Create volume transfer fence");
	const LocalEvent event;
	ID3D12CommandList* lists[]{commands.Get()};
	device.graphicsQueue->ExecuteCommandLists(1, lists);
	upload.finish(true);
	dx::check(device.graphicsQueue->Signal(fence.Get(), 1), "Signal volume transfer completion");
	waitForCopy(gpu, fence.Get(), event);
	void* mapped = nullptr;
	const D3D12_RANGE read{0, static_cast<SIZE_T>(total)};
	dx::check(download->Map(0, &read, &mapped), "Map volume readback");
	const auto* data = static_cast<const std::uint8_t*>(mapped) + placed.Offset;
	bool same = volume.submitted();
	for (UINT z = 0; z < d; ++z)
		for (UINT y = 0; y < h; ++y)
			for (UINT x = 0; x < w * 4; ++x) same &= data[(z * h + y) * placed.Footprint.RowPitch + x] == pattern(z, y, x);
	const D3D12_RANGE noWrites{0, 0};
	download->Unmap(0, &noWrites);
	if (!same) throw std::runtime_error("D3D12 volume copy mixed rows, slices or raw channels");
	std::puts("PASS: exact 3D volume rows/slices and discard/reupload");
}

void validateStockIrradiance(const dx::Device& device)
{
	const auto shader = dx::embeddedStockShader(dx::StockShader::Irradiance);
	if (!shader) return;
	auto* gpu = device.gpu.Get();
	constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
	constexpr auto readable = static_cast<D3D12_RESOURCE_STATES>(
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	dx::TextureUpload source(gpu, 16, 16, 6, 1, format, true, true);
	dx::TextureUpload output(gpu, 16, 16, 6, 1, format, true, true);
	dx::FullscreenPass pass(gpu, format, sizeof(std::int32_t), shader.vertex, shader.pixel, D3D12_SRV_DIMENSION_TEXTURECUBE);
	dx::FrameUpload upload(gpu);
	dx::FrameDescriptors descriptors(gpu);
	ComPtr<ID3D12CommandAllocator> allocator;
	dx::check(gpu->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf())),
		"Create irradiance test allocator");
	ComPtr<ID3D12GraphicsCommandList> commands;
	dx::check(gpu->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
		IID_PPV_ARGS(commands.GetAddressOf())), "Create irradiance test list");
	upload.begin(0);
	descriptors.begin(0);
	const std::array<float, 4> green{0, 1, 0, 1};
	const auto sourceFace = source.beginRendering(commands.Get(), upload, 2);
	commands->ClearRenderTargetView(sourceFace, green.data(), 0, nullptr);
	source.endRendering(commands.Get());
	source.prepareSampling(commands.Get(), upload);
	const auto download = makeBuffer(gpu, 768, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
	for (std::int32_t face : {2, 3}) {
		const auto rtv = output.beginRendering(commands.Get(), upload, face);
		pass.draw(commands.Get(), descriptors, upload, {output.resource(), rtv, 16, 16},
			{source.resource(), source.describeCube()}, &face);
		output.endRendering(commands.Get());
		transition(commands.Get(), output.resource(), face, readable, D3D12_RESOURCE_STATE_COPY_SOURCE);
		D3D12_TEXTURE_COPY_LOCATION readback{}, texture{};
		readback.pResource = download.Get();
		readback.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		readback.PlacedFootprint.Offset = static_cast<UINT64>(face - 2) * D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
		readback.PlacedFootprint.Footprint = {format, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
		texture.pResource = output.resource();
		texture.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		texture.SubresourceIndex = face;
		const D3D12_BOX pixel{7, 7, 0, 8, 8, 1};
		commands->CopyTextureRegion(&readback, 0, 0, 0, &texture, &pixel);
		transition(commands.Get(), output.resource(), face, D3D12_RESOURCE_STATE_COPY_SOURCE, readable);
	}
	dx::check(commands->Close(), "Close irradiance test list");
	descriptors.seal();
	ComPtr<ID3D12Fence> fence;
	dx::check(gpu->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())), "Create irradiance test fence");
	const LocalEvent event;
	ID3D12CommandList* lists[]{commands.Get()};
	device.graphicsQueue->ExecuteCommandLists(1, lists);
	upload.finish(true);
	dx::check(device.graphicsQueue->Signal(fence.Get(), 1), "Signal irradiance completion");
	waitForCopy(gpu, fence.Get(), event);
	void* mapped = nullptr;
	const D3D12_RANGE read{0, 516};
	dx::check(download->Map(0, &read, &mapped), "Map irradiance readback");
	const auto* data = static_cast<const std::uint8_t*>(mapped);
	const bool facesMatch = data[0] == 0 && data[1] > 100 && data[2] == 0 &&
		data[512] == 0 && data[513] < 3 && data[514] == 0;
	const D3D12_RANGE noWrites{0, 0};
	download->Unmap(0, &noWrites);
	if (!facesMatch) throw std::runtime_error("D3D12 stock irradiance did not distinguish +Y from -Y");
	std::puts("PASS: stock irradiance cubemap face orientation");
}

} // namespace

// Exercises the layout and state-ordering plumbing needed for both stock
// bitmap paging and the warp compositor. This does not render a texture.
void validateTextureCopies(const dx::Device& device)
{
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = 19; // Deliberately neither a power of two nor row-pitch aligned.
	desc.Height = 11;
	desc.DepthOrArraySize = Layers;
	desc.MipLevels = Mips;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;

	auto* gpu = device.gpu.Get();
	std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, Subresources> footprints{};
	std::array<UINT, Subresources> rows{};
	std::array<UINT64, Subresources> rowBytes{};
	UINT64 bytes = 0;
	gpu->GetCopyableFootprints(&desc, 0, Subresources, 0, footprints.data(), rows.data(), rowBytes.data(), &bytes);
	if (!bytes || bytes > 65536) {
		throw std::runtime_error("Unexpected texture transfer footprint size");
	}
	for (UINT i = 0; i != Subresources; ++i) {
		const auto& footprint = footprints[i];
		const auto mip = i % Mips;
		if (rows[i] != desc.Height >> mip || rowBytes[i] != (desc.Width >> mip) * 4 ||
			footprint.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT != 0 ||
			footprint.Footprint.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT != 0 ||
			footprint.Footprint.RowPitch < rowBytes[i] ||
			footprint.Offset + (rows[i] - 1) * footprint.Footprint.RowPitch + rowBytes[i] > bytes) {
			throw std::runtime_error("Invalid footprint for array texture subresource");
		}
	}

	const auto download = makeBuffer(gpu, bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
	dx::FrameUpload upload(gpu);
	dx::TextureUpload image(gpu, static_cast<UINT>(desc.Width), desc.Height, Layers, Mips, desc.Format);
	std::array<std::vector<std::uint8_t>, Subresources> storage;
	std::array<dx::TextureUpload::Source, Subresources> sources{};
	for (UINT i = 0; i < Subresources; ++i) {
		const auto stride = rowBytes[i] + 7; // Intentionally not D3D12-aligned.
		storage[i].resize(static_cast<std::size_t>(stride * rows[i]));
		for (UINT y = 0; y < rows[i]; ++y) {
			for (UINT b = 0; b < rowBytes[i]; ++b) {
				storage[i][y * stride + b] = pattern(i, y, b);
			}
		}
		sources[i] = {storage[i].data(), stride, storage[i].size()};
	}
	const D3D12_RANGE allBytes{0, static_cast<SIZE_T>(bytes)};
	void* mapped = nullptr;

	ComPtr<ID3D12CommandAllocator> allocator;
	dx::check(gpu->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf())),
		"Create texture transfer allocator");
	ComPtr<ID3D12GraphicsCommandList> commands;
	dx::check(gpu->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
		IID_PPV_ARGS(commands.GetAddressOf())), "Create texture transfer command list");

	upload.begin(0);
	auto invalid = sources;
	invalid[0].sizeBytes = 1;
	bool rejected = false;
	try {
		image.recordUpload(commands.Get(), upload, invalid.data(), Subresources);
	} catch (const std::invalid_argument&) {
		rejected = true;
	}
	if (!rejected || image.available(upload)) {
		throw std::runtime_error("Invalid D3D12 row data was not rejected before recording");
	}
	// Force a nonzero staging suballocation offset and verify the array path uses it.
	upload.allocate(31, 4);
	image.recordUpload(commands.Get(), upload, sources.data(), Subresources);
	constexpr auto readable = static_cast<D3D12_RESOURCE_STATES>(
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

	// Different iteration order makes accidentally reusing the last footprint visible.
	for (UINT i = Subresources; i-- > 0;) {
		transition(commands.Get(), image.resource(), i, readable, D3D12_RESOURCE_STATE_COPY_SOURCE);
		D3D12_TEXTURE_COPY_LOCATION staging{};
		staging.pResource = download.Get();
		staging.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		staging.PlacedFootprint = footprints[i];
		D3D12_TEXTURE_COPY_LOCATION texture{};
		texture.pResource = image.resource();
		texture.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		texture.SubresourceIndex = i;
		commands->CopyTextureRegion(&staging, 0, 0, 0, &texture, nullptr);
		transition(commands.Get(), image.resource(), i, D3D12_RESOURCE_STATE_COPY_SOURCE, readable);
	}
	dx::check(commands->Close(), "Close texture transfer list");
	ComPtr<ID3D12Fence> fence;
	dx::check(gpu->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())),
		"Create texture transfer fence");
	const LocalEvent event;
	ID3D12CommandList* lists[] = {commands.Get()};
	device.graphicsQueue->ExecuteCommandLists(1, lists);
	upload.finish(true);
	dx::check(device.graphicsQueue->Signal(fence.Get(), 1), "Signal texture transfer completion");
	waitForCopy(gpu, fence.Get(), event);

	dx::check(download->Map(0, &allBytes, &mapped), "Map texture readback buffer");
	auto* input = static_cast<const std::uint8_t*>(mapped);
	bool same = true;
	for (UINT i = 0; i != Subresources; ++i) {
		for (UINT y = 0; y != rows[i]; ++y) {
			const auto offset = footprints[i].Offset + y * footprints[i].Footprint.RowPitch;
			for (UINT b = 0; b != rowBytes[i]; ++b) {
				same &= input[offset + b] == pattern(i, y, b);
			}
		}
	}
	const D3D12_RANGE noWrites{0, 0};
	download->Unmap(0, &noWrites);
	if (!same) {
		throw std::runtime_error("Texture array or mip readback did not match upload");
	}
	std::puts("PASS: exact upload/readback of both layers and mips");
	validateCubeTarget(device);
	validateTextureVolume(device);
	validateStockIrradiance(device);
}

namespace {
constexpr UINT SmaaSide = 32;
using HalfPixel = std::array<std::uint16_t, 4>;
using SmaaImage = std::array<HalfPixel, SmaaSide * SmaaSide>;

std::vector<std::uint8_t> readFixtureBytes(const std::filesystem::path& path, size_t maximum)
{
	std::ifstream stream(path, std::ios::binary | std::ios::ate);
	const auto length = stream.tellg();
	if (length <= 0 || static_cast<std::uint64_t>(length) > maximum) {
		throw std::runtime_error("Missing or invalid SMAA fixture input: " + path.string());
	}
	std::vector<std::uint8_t> result(static_cast<size_t>(length));
	stream.seekg(0);
	if (!stream.read(reinterpret_cast<char*>(result.data()), static_cast<std::streamsize>(result.size()))) {
		throw std::runtime_error("Could not read SMAA fixture input: " + path.string());
	}
	return result;
}

float decodeHalf(std::uint16_t bits)
{
	const unsigned power = (bits >> 10) & 0x1f, mantissa = bits & 0x3ff;
	if (power == 31) {
		throw std::runtime_error("Stock SMAA emitted a nonfinite pixel");
	}
	const auto value = power ? std::ldexp(1.0f + float(mantissa) / 1024.0f, int(power) - 15) :
		std::ldexp(float(mantissa), -24);
	return bits & 0x8000 ? -value : value;
}

void compareSmaaReference(const std::filesystem::path& path, const std::array<SmaaImage, 3>& images)
{
	const auto expected = readFixtureBytes(path, sizeof(images));
	if (expected.size() != sizeof(images)) {
		throw std::runtime_error("SMAA reference must contain exactly three tight RGBA16F images");
	}
	size_t offset = 0;
	for (const auto& image : images) {
		for (const auto& pixel : image) {
			for (const auto half : pixel) {
				std::uint16_t ref;
				std::memcpy(&ref, expected.data() + offset, sizeof(ref));
				offset += sizeof(ref);
				if (std::abs(decodeHalf(half) - decodeHalf(ref)) > 0.008f) {
					throw std::runtime_error("SMAA pixels differ from the supplied reference at byte " + std::to_string(offset - 2));
				}
			}
		}
	}
}
} // namespace

void validateStockSmaa(const dx::Device& device, const std::filesystem::path& shaderDirectory,
	const std::filesystem::path& reference, const std::filesystem::path& capture, dx::StockSmaaPreset preset)
{
	if (!reference.empty() && !capture.empty() && std::filesystem::exists(capture) &&
		std::filesystem::equivalent(reference, capture)) {
		throw std::invalid_argument("Choose a different SMAA capture path from the supplied reference");
	}
	auto* gpu = device.gpu.Get();
	const auto shaders = [&](const std::string& phase) {
		const auto vs = readFixtureBytes(shaderDirectory / (phase + "-v.dxil"), 8u * 1024 * 1024);
		const auto ps = readFixtureBytes(shaderDirectory / (phase + "-f.dxil"), 8u * 1024 * 1024);
		if (vs.size() < 32 || ps.size() < 32 || std::memcmp(vs.data(), "DXBC", 4) || std::memcmp(ps.data(), "DXBC", 4)) {
			throw std::runtime_error("SMAA fixture expects the offline audited SM6 shader stages");
		}
		return std::array<std::vector<std::uint8_t>, 2>{vs, ps};
	};
	const auto pair = [](const auto& bytes) -> dx::StockSmaa::ShaderPair {
		return {{bytes[0].data(), bytes[0].size()}, {bytes[1].data(), bytes[1].size()}};
	};
	const auto name = dx::stockSmaaPresetName(preset);
	if (name.empty()) {
		throw std::invalid_argument("Unknown stock SMAA fixture preset");
	}
	const auto variant = "-" + std::string(name);
	const auto edge = shaders("smaa-edge" + variant), blend = shaders("smaa-blend" + variant),
		neighborhood = shaders("smaa-neighbour" + variant), resolve = shaders("smaa-resolve"), clamp = shaders("smaa-clamp");

	constexpr auto format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	constexpr auto readable = static_cast<D3D12_RESOURCE_STATES>(
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	dx::StockSmaa smaa(gpu, SmaaSide, SmaaSide, format,
		{pair(edge), pair(blend), pair(neighborhood), pair(resolve), pair(clamp)});
	if (smaa.hasHdrDetectionStorageForValidation()) {
		throw std::runtime_error("Stock SMAA eagerly allocated its HDR-only detection buffer");
	}
	dx::TextureUpload scene(gpu, SmaaSide, SmaaSide, 1, 1, format, true);
	dx::TextureUpload detection(gpu, SmaaSide, SmaaSide, 1, 1, format, true);
	dx::TextureUpload result(gpu, SmaaSide, SmaaSide, 1, 1, format, true);
	const auto view = [](dx::TextureUpload& texture) {
		D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
		desc.Format = texture.resource()->GetDesc().Format;
		desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		desc.Texture2D.MipLevels = 1;
		return dx::FullscreenPass::Source{texture.resource(), desc};
	};
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	UINT rows = 0;
	UINT64 rowBytes = 0, total = 0;
	const auto resultDesc = result.resource()->GetDesc();
	gpu->GetCopyableFootprints(&resultDesc, 0, 1, 0, &footprint, &rows, &rowBytes, &total);
	if (rows != SmaaSide || rowBytes != SmaaSide * sizeof(HalfPixel) || !total) {
		throw std::runtime_error("Bad FP16 SMAA readback footprint");
	}
	const auto download = makeBuffer(gpu, total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
	struct LutReadback {
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
		ComPtr<ID3D12Resource> buffer;
		UINT64 bytes = 0;
	};
	std::array<LutReadback, 2> lookups;
	const auto recordLookups = [&](ID3D12GraphicsCommandList* list,
		const std::array<dx::FullscreenPass::Source, 2>& sources) {
		for (unsigned i = 0; i < sources.size(); ++i) {
			const auto& source = sources[i];
			const UINT width = i == 0 ? 160 : 64, height = i == 0 ? 560 : 16, bytesPerPixel = i == 0 ? 2 : 1;
			const auto lutFormat = i == 0 ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8_UNORM;
			const auto desc = source.image->GetDesc();
			if (desc.Width != width || desc.Height != height || desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1 ||
				desc.MipLevels != 1 || desc.Format != lutFormat || source.view.Format != lutFormat ||
				source.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D) {
				throw std::runtime_error("SMAA lookup texture dimensions or UNORM formats drifted");
			}
			auto& read = lookups[i];
			UINT actualRows = 0;
			UINT64 actualRowBytes = 0;
			gpu->GetCopyableFootprints(&desc, 0, 1, 0, &read.footprint, &actualRows, &actualRowBytes, &read.bytes);
			if (actualRows != height || actualRowBytes != width * bytesPerPixel || !read.bytes) {
				throw std::runtime_error("Invalid SMAA lookup staging footprint");
			}
			read.buffer = makeBuffer(gpu, read.bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
			D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
			src.pResource = source.image;
			src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			dst.pResource = read.buffer.Get();
			dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			dst.PlacedFootprint = read.footprint;
			transition(list, src.pResource, 0, readable, D3D12_RESOURCE_STATE_COPY_SOURCE);
			list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
			transition(list, src.pResource, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, readable);
		}
	};
	dx::FrameUpload upload(gpu);
	dx::FrameDescriptors descriptors(gpu);
	std::array<SmaaImage, 3> images{};
	const auto paint = [&](ID3D12GraphicsCommandList* list, dx::TextureUpload& target, float bright, bool diagonal) {
		const auto rtv = target.beginRendering(list, upload);
		const float dark[]{0.25f, 0.25f, 0.25f, 1}, light[]{bright, bright, bright, 1};
		list->ClearRenderTargetView(rtv, dark, 0, nullptr);
		if (diagonal) {
			for (LONG y = 0; y < static_cast<LONG>(SmaaSide) - 1; ++y) {
				const D3D12_RECT row{y + 1, y, SmaaSide, y + 1};
				list->ClearRenderTargetView(rtv, light, 1, &row);
			}
		}
		target.endRendering(list);
	};

	for (unsigned test = 0; test < images.size(); ++test) {
		ComPtr<ID3D12CommandAllocator> allocator;
		dx::check(gpu->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf())),
			"Create SMAA fixture allocator");
		ComPtr<ID3D12GraphicsCommandList> commands;
		dx::check(gpu->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
			IID_PPV_ARGS(commands.GetAddressOf())), "Create SMAA fixture command list");
		upload.begin(0);
		descriptors.begin(0);
		// Identical asymmetric diagonal in every real scene. The second
		// frame detects no edges: uncleared previous edges would distort it.
		paint(commands.Get(), scene, test == 2 ? 4.0f : 1.0f, true);
		if (test == 1) {
			paint(commands.Get(), detection, 1.0f, false);
			smaa.filter(commands.Get(), descriptors, upload, view(scene), view(detection));
		} else {
			smaa.filterComposition(commands.Get(), descriptors, upload, view(scene), test == 2);
		}
		if (smaa.hasHdrDetectionStorageForValidation() != (test == 2)) {
			throw std::runtime_error("Stock SMAA allocated HDR detection for SDR or failed to allocate for HDR");
		}
		if (!test) {
			recordLookups(commands.Get(), smaa.lookupTexturesForValidation(upload));
		}
		const auto rtv = result.beginRendering(commands.Get(), upload);
		smaa.resolve(commands.Get(), descriptors, upload, {result.resource(), rtv, SmaaSide, SmaaSide});
		result.endRendering(commands.Get());
		transition(commands.Get(), result.resource(), 0, readable, D3D12_RESOURCE_STATE_COPY_SOURCE);
		D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
		src.pResource = result.resource();
		src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dst.pResource = download.Get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst.PlacedFootprint = footprint;
		commands->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		transition(commands.Get(), result.resource(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, readable);
		if (test == 2) {
			// Switch back to SDR before submitting the HDR pass. The HDR
			// detection texture must remain referenced by this upload slot,
			// and the earlier FP16 result copy must still be correct.
			smaa.filterComposition(commands.Get(), descriptors, upload, view(scene), false);
			if (smaa.hasHdrDetectionStorageForValidation()) {
				throw std::runtime_error("Stock SMAA did not release its HDR detection buffer on SDR");
			}
			const auto sdrTarget = result.beginRendering(commands.Get(), upload);
			smaa.resolve(commands.Get(), descriptors, upload, {result.resource(), sdrTarget, SmaaSide, SmaaSide});
			result.endRendering(commands.Get());
		}
		descriptors.seal();
		dx::check(commands->Close(), "Close SMAA fixture commands");
		ComPtr<ID3D12Fence> fence;
		dx::check(gpu->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())), "Create SMAA fixture fence");
		const LocalEvent event;
		ID3D12CommandList* lists[]{commands.Get()};
		device.graphicsQueue->ExecuteCommandLists(1, lists);
		upload.finish(true);
		dx::check(device.graphicsQueue->Signal(fence.Get(), 1), "Signal SMAA fixture completion");
		waitForCopy(gpu, fence.Get(), event);
		void* mapped = nullptr;
		const D3D12_RANGE reading{0, static_cast<SIZE_T>(total)}, noWrites{0, 0};
		dx::check(download->Map(0, &reading, &mapped), "Map SMAA fixture FP16 readback");
		const auto* bytes = static_cast<const std::uint8_t*>(mapped) + footprint.Offset;
		for (UINT y = 0; y < SmaaSide; ++y) {
			std::memcpy(images[test].data() + y * SmaaSide, bytes + y * footprint.Footprint.RowPitch,
				static_cast<size_t>(rowBytes));
		}
		download->Unmap(0, &noWrites);
		if (!test) {
			for (unsigned i = 0; i < lookups.size(); ++i) {
				const auto& read = lookups[i];
				const auto* expected = i == 0 ? areaTexBytes : searchTexBytes;
				const unsigned pitch = i == 0 ? AREATEX_PITCH : SEARCHTEX_PITCH;
				const unsigned height = i == 0 ? AREATEX_HEIGHT : SEARCHTEX_HEIGHT;
				const D3D12_RANGE all{0, static_cast<SIZE_T>(read.bytes)};
				dx::check(read.buffer->Map(0, &all, &mapped), "Map stock SMAA lookup readback");
				const auto* pixels = static_cast<const std::uint8_t*>(mapped) + read.footprint.Offset;
				bool identical = true;
				for (unsigned row = 0; row < height; ++row) {
					identical &= std::memcmp(pixels + row * read.footprint.Footprint.RowPitch, expected + row * pitch, pitch) == 0;
				}
				read.buffer->Unmap(0, &noWrites);
				if (!identical) {
					throw std::runtime_error("GPU SMAA lookup bytes do not match the exact stock asset");
				}
			}
		}
	}

	for (unsigned test = 0; test < images.size(); ++test) {
		unsigned blended = 0;
		const float bright = test == 2 ? 4.0f : 1.0f;
		for (UINT y = 0; y < SmaaSide; ++y) {
			for (UINT x = 0; x < SmaaSide; ++x) {
				const auto& pixel = images[test][y * SmaaSide + x];
				const float r = decodeHalf(pixel[0]);
				const auto difference = int(x) - int(y);
				const auto original = difference > 0 ? bright : 0.25f;
				if (std::abs(r - decodeHalf(pixel[1])) > 0.002f || std::abs(r - decodeHalf(pixel[2])) > 0.002f ||
					std::abs(decodeHalf(pixel[3]) - 1.0f) > 0.002f || r < 0.248f || r > bright + 0.002f ||
					((test == 1 || std::abs(difference) > 3) && std::abs(r - original) > 0.002f)) {
					throw std::runtime_error("SMAA violated the CPU color, edge-locality, orientation, or cleared-edge oracle");
				}
				blended += r > 0.252f && r < bright - 0.002f;
			}
		}
		if ((test == 1 && blended) || (test != 1 && blended < 8)) {
			throw std::runtime_error("SMAA did not smooth the diagonal or leaked a prior frame's edge weights");
		}
	}
	if (!reference.empty()) {
		compareSmaaReference(reference, images);
		std::puts("PASS: all SMAA FP16 pixels match supplied reference within 0.008/channel");
	}
	if (!capture.empty()) {
		std::ofstream output(capture, std::ios::binary | std::ios::trunc);
		if (!output.write(reinterpret_cast<const char*>(images.data()), sizeof(images))) {
			throw std::runtime_error("Could not write SMAA FP16 fixture images");
		}
	}
	std::printf("PASS: stock SMAA %.*s exact LUT bytes, diagonal, per-frame edge clear, HDR range and orientation\n",
		static_cast<int>(name.size()), name.data());
}

void validateStockMsaa(const dx::Device& device, const std::filesystem::path& shaderDirectory)
{
	auto* gpu = device.gpu.Get();
	constexpr UINT side = 32, samples = 4;
	const auto vertex = readFixtureBytes(shaderDirectory / "stock-msaa-resolve-4-v.dxil", 8u * 1024 * 1024);
	const auto pixel = readFixtureBytes(shaderDirectory / "stock-msaa-resolve-4-f.dxil", 8u * 1024 * 1024);
	dx::StockMsaaResolve resolve(gpu, {samples, {vertex.data(), vertex.size()}, {pixel.data(), pixel.size()}});
	dx::SceneTargets scene(gpu, side, side);
	dx::FrameDescriptors descriptors(gpu);
	dx::FrameUpload upload(gpu);

	// Actual sample-frequency geometry raster, unlike a uniform MSAA clear.
	// Three far samples win the stock lower median. The lone near sample
	// contributes blue instead of red and a different depth/material.
	constexpr char writer[] = R"hlsl(
		float4 VS(uint id : SV_VertexID) : SV_Position {
			float2 uv = float2((id << 1) & 2, id & 2);
			return float4(uv * 2 - 1, 0, 1);
		}
		struct GBuffer {
			float4 color : SV_Target0;
			float4 position : SV_Target1;
			float4 normal : SV_Target2;
			float4 spec : SV_Target3;
			float4 emissive : SV_Target4;
			float depth : SV_Depth;
		};
		GBuffer PS(uint sample : SV_SampleIndex) {
			GBuffer outValue;
			bool farSample = sample != 0;
			outValue.color = farSample ? float4(0.25,0,0,1) : float4(0,0,1,1);
			outValue.position = farSample ? float4(2,3,0.05,1) : float4(6,7,0.01,1);
			outValue.normal = farSample ? float4(0,1,0,0.5) : float4(1,0,0,1);
			outValue.spec = farSample ? float4(0.75,0.25,0.5,1) : float4(0,0,0,1);
			outValue.emissive = farSample ? float4(0,0,0.5,1) : float4(1,0,0,1);
			outValue.depth = farSample ? 0.75 : 0.25;
			return outValue;
		}
	)hlsl";
	const auto shader = [&](const char* entry, const char* target) {
		ComPtr<ID3DBlob> code, errors;
		const auto hr = D3DCompile(writer, sizeof(writer) - 1, "synthetic MSAA writer", nullptr, nullptr, entry, target,
			D3DCOMPILE_ENABLE_STRICTNESS, 0, code.GetAddressOf(), errors.GetAddressOf());
		if (FAILED(hr) && errors) {
			throw std::runtime_error(static_cast<const char*>(errors->GetBufferPointer()));
		}
		dx::check(hr, "Compile synthetic MSAA sample-frequency writer");
		return code;
	};
	const auto vs = shader("VS", "vs_5_0"), ps = shader("PS", "ps_5_0");
	dx::ShaderLayout layout(gpu, nullptr, 0);
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = layout.signature();
	pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
	pso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
	pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pso.RasterizerState.DepthClipEnable = TRUE;
	pso.RasterizerState.MultisampleEnable = TRUE;
	pso.DepthStencilState.DepthEnable = TRUE;
	pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
	pso.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_COMPARISON_FUNC_ALWAYS};
	pso.DepthStencilState.BackFace = pso.DepthStencilState.FrontFace;
	pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso.SampleMask = UINT_MAX;
	pso.SampleDesc.Count = samples;
	pso.DSVFormat = dx::SceneTargets::DepthFormat;
	pso.NumRenderTargets = dx::SceneTargets::DeferredOutputCount;
	pso.BlendState.IndependentBlendEnable = TRUE;
	for (UINT i = 0; i < pso.NumRenderTargets; ++i) {
		pso.RTVFormats[i] = dx::SceneTargets::colorFormat(static_cast<dx::SceneTargets::Color>(i));
		auto& blend = pso.BlendState.RenderTarget[i];
		blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
		blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
		blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
		blend.LogicOp = D3D12_LOGIC_OP_NOOP;
		blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	}
	ComPtr<ID3D12PipelineState> pipeline;
	dx::check(gpu->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(pipeline.GetAddressOf())),
		"Create MSAA positive fixture raster PSO");

	ComPtr<ID3D12CommandAllocator> allocator;
	dx::check(gpu->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf())),
		"Create MSAA fixture allocator");
	ComPtr<ID3D12GraphicsCommandList> commands;
	dx::check(gpu->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
		IID_PPV_ARGS(commands.GetAddressOf())), "Create MSAA fixture command list");
	upload.begin(0);
	descriptors.begin(0);
	scene.beginGeometry(commands.Get(), true, &upload);
	const float background[]{0, 0.25f, 0, 1};
	commands->ClearRenderTargetView(scene.sceneGeometryViews(commands.Get()).color, background, 0, nullptr);
	scene.beginMsaaDeferredGeometry(commands.Get(), descriptors, upload, resolve);
	bool earlyLightingRejected = false;
	try {
		scene.beginDeferredLighting(commands.Get());
	} catch (const std::logic_error&) {
		earlyLightingRejected = true;
	}
	if (!earlyLightingRejected) {
		throw std::runtime_error("Deferred lighting accepted an unresolved multisample G-buffer");
	}
	const auto geometry = scene.deferredGeometryViews(commands.Get());
	if (geometry.samples != samples || geometry.motion.ptr || !geometry.depth.ptr) {
		throw std::runtime_error("MSAA scene route did not expose its matching raster attachments");
	}
	const D3D12_VIEWPORT viewport{0, 0, side, side, 0, 1};
	const D3D12_RECT left{0, 0, side / 2, side};
	commands->RSSetViewports(1, &viewport);
	commands->RSSetScissorRects(1, &left);
	commands->SetGraphicsRootSignature(layout.signature());
	commands->SetPipelineState(pipeline.Get());
	commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	commands->DrawInstanced(3, 1, 0, 0);
	scene.resolveMsaaDeferredGeometry(commands.Get(), descriptors, upload, resolve, 1.0f);
	if (scene.deferredGeometryViews(commands.Get()).samples != 1) {
		throw std::runtime_error("Deferred geometry did not return to single-sample attachments after resolve");
	}
	const auto targets = scene.beginDeferredLighting(commands.Get());

	struct Readback {
		ComPtr<ID3D12Resource> buffer;
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
		UINT64 bytes = 0;
	};
	std::array<Readback, dx::SceneTargets::DeferredOutputCount + 1> copies{};
	constexpr auto sampling = static_cast<D3D12_RESOURCE_STATES>(
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	for (UINT i = 0; i < copies.size(); ++i) {
		auto& copy = copies[i];
		auto* image = i == targets.colors.size() ? targets.depth.image : targets.colors[i].image;
		const auto desc = image->GetDesc();
		UINT rows = 0;
		UINT64 rowBytes = 0;
		gpu->GetCopyableFootprints(&desc, 0, 1, 0, &copy.footprint, &rows, &rowBytes, &copy.bytes);
		const auto bytesPerPixel = i == 3 || i == targets.colors.size() ? 4u : 8u;
		if (desc.SampleDesc.Count != 1 || rows != side || rowBytes != side * bytesPerPixel) {
			throw std::runtime_error("Resolved G-buffer cannot be read as its exact depth/color format");
		}
		copy.buffer = makeBuffer(gpu, copy.bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
		D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
		src.pResource = image;
		src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dst.pResource = copy.buffer.Get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst.PlacedFootprint = copy.footprint;
		transition(commands.Get(), image, 0, sampling, D3D12_RESOURCE_STATE_COPY_SOURCE);
		commands->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		transition(commands.Get(), image, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, sampling);
	}
	scene.finishDeferredLighting(commands.Get());
	scene.endGeometry(commands.Get());
	descriptors.seal();
	dx::check(commands->Close(), "Close MSAA fixture commands");
	ComPtr<ID3D12Fence> fence;
	dx::check(gpu->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())), "Create MSAA fixture fence");
	const LocalEvent event;
	ID3D12CommandList* lists[]{commands.Get()};
	device.graphicsQueue->ExecuteCommandLists(1, lists);
	upload.finish(true);
	dx::check(device.graphicsQueue->Signal(fence.Get(), 1), "Signal MSAA fixture completion");
	waitForCopy(gpu, fence.Get(), event);

	constexpr std::array<float, 4> expected[]{
		{0.25f, 0, 0, 1}, {2, 3, 0.05f, 1}, {0, 1, 0, 0.5f}, {0.75f, 0.25f, 0.5f, 1}, {0, 0, 0.5f, 1},
	};
	for (UINT i = 0; i < copies.size(); ++i) {
		const auto& copy = copies[i];
		void* mapped = nullptr;
		const D3D12_RANGE read{0, static_cast<SIZE_T>(copy.bytes)}, noWrites{0, 0};
		dx::check(copy.buffer->Map(0, &read, &mapped), "Map sample-varying MSAA resolve result");
		const auto* row = static_cast<const std::uint8_t*>(mapped) + copy.footprint.Offset +
			(side / 2) * copy.footprint.Footprint.RowPitch;
		std::array<float, 4> observed{}, seeded{};
		if (i == targets.colors.size()) {
			std::uint32_t packed = 0;
			std::memcpy(&packed, row + side, sizeof(packed));
			observed[0] = float(packed & 0xffffffu) / float(0xffffffu);
			std::memcpy(&packed, row + side * 3, sizeof(packed));
			seeded[0] = float(packed & 0xffffffu) / float(0xffffffu);
		} else if (i == 3) {
			for (unsigned channel = 0; channel < observed.size(); ++channel) {
				observed[channel] = float(row[side + channel]) / 255.0f;
			}
		} else {
			HalfPixel leftPixel{}, rightPixel{};
			std::memcpy(leftPixel.data(), row + side * 2, sizeof(leftPixel));
			std::memcpy(rightPixel.data(), row + side * 6, sizeof(rightPixel));
			for (unsigned channel = 0; channel < observed.size(); ++channel) {
				observed[channel] = decodeHalf(leftPixel[channel]);
				if (i == 4) {
					seeded[channel] = decodeHalf(rightPixel[channel]);
				}
			}
		}
		copy.buffer->Unmap(0, &noWrites);
		if (i == targets.colors.size()) {
			if (std::abs(observed[0] - 0.75f) > 0.0002f || std::abs(seeded[0] - 1.0f) > 0.0002f) {
				throw std::runtime_error("MSAA stock depth did not match the representative color sample or clear depth");
			}
		} else {
			for (unsigned channel = 0; channel < observed.size(); ++channel) {
				if (std::abs(observed[channel] - expected[i][channel]) > 0.006f ||
					(i == 4 && std::abs(seeded[channel] - background[channel]) > 0.006f)) {
					throw std::runtime_error("MSAA stock attribute resolve mixed near/far samples or lost the seeded background");
				}
			}
		}
	}
	std::puts("PASS: native 4x MSAA G-buffer raster, stock joint single-sample material/depth resolve and background preservation");
}
