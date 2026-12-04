#include "graphics/directx12/device.h"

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

	const auto upload = makeBuffer(gpu, bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
	const auto download = makeBuffer(gpu, bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
	const auto local = heap(D3D12_HEAP_TYPE_DEFAULT);
	ComPtr<ID3D12Resource> image;
	dx::check(gpu->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
		IID_PPV_ARGS(image.GetAddressOf())), "Create D3D12 two-layer, two-mip texture");

	const D3D12_RANGE noReads{0, 0};
	void* mapped = nullptr;
	dx::check(upload->Map(0, &noReads, &mapped), "Map texture upload buffer");
	auto* output = static_cast<std::uint8_t*>(mapped);
	for (UINT i = 0; i != Subresources; ++i) {
		for (UINT y = 0; y != rows[i]; ++y) {
			const auto offset = footprints[i].Offset + y * footprints[i].Footprint.RowPitch;
			for (UINT b = 0; b != rowBytes[i]; ++b) {
				output[offset + b] = pattern(i, y, b);
			}
		}
	}
	const D3D12_RANGE allBytes{0, static_cast<SIZE_T>(bytes)};
	upload->Unmap(0, &allBytes);

	ComPtr<ID3D12CommandAllocator> allocator;
	dx::check(gpu->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf())),
		"Create texture transfer allocator");
	ComPtr<ID3D12GraphicsCommandList> commands;
	dx::check(gpu->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
		IID_PPV_ARGS(commands.GetAddressOf())), "Create texture transfer command list");

	for (UINT i = 0; i != Subresources; ++i) {
		D3D12_TEXTURE_COPY_LOCATION staging{};
		staging.pResource = upload.Get();
		staging.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		staging.PlacedFootprint = footprints[i];
		D3D12_TEXTURE_COPY_LOCATION texture{};
		texture.pResource = image.Get();
		texture.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		texture.SubresourceIndex = i;
		commands->CopyTextureRegion(&texture, 0, 0, 0, &staging, nullptr);
		transition(commands.Get(), image.Get(), i, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	}
	// Different iteration order makes accidentally reusing the last footprint visible.
	for (UINT i = Subresources; i-- > 0;) {
		transition(commands.Get(), image.Get(), i, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
		D3D12_TEXTURE_COPY_LOCATION staging{};
		staging.pResource = download.Get();
		staging.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		staging.PlacedFootprint = footprints[i];
		D3D12_TEXTURE_COPY_LOCATION texture{};
		texture.pResource = image.Get();
		texture.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		texture.SubresourceIndex = i;
		commands->CopyTextureRegion(&staging, 0, 0, 0, &texture, nullptr);
		transition(commands.Get(), image.Get(), i, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	}
	dx::check(commands->Close(), "Close texture transfer list");
	ComPtr<ID3D12Fence> fence;
	dx::check(gpu->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())),
		"Create texture transfer fence");
	const LocalEvent event;
	ID3D12CommandList* lists[] = {commands.Get()};
	device.graphicsQueue->ExecuteCommandLists(1, lists);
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
	download->Unmap(0, &noReads);
	if (!same) {
		throw std::runtime_error("Texture array or mip readback did not match upload");
	}
	std::puts("PASS: exact upload/readback of both layers and mips");
}
