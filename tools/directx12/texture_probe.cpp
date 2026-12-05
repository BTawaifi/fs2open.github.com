#include "graphics/directx12/device.h"
#include "graphics/directx12/texture_upload.h"
#include "graphics/directx12/fullscreen_pass.h"
#include "graphics/directx12/shader_pack.h"

#include <cstdio>
#include <cstdint>
#include <limits>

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
