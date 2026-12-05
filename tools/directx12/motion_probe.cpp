// Standalone, opt-in WARP diagnostic, not a game or AMD SDK test.
// Pass the audited cs_6_0 DXIL built from temporal_motion_resolve.hlsl.
#include "graphics/directx12/temporal_motion_resolve.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace dx = graphics::directx12;
using Microsoft::WRL::ComPtr;

namespace {

void transition(ID3D12GraphicsCommandList* commands, ID3D12Resource* image,
	D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {image, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
	commands->ResourceBarrier(1, &barrier);
}

ComPtr<ID3D12Resource> allocate(ID3D12Device* gpu, const D3D12_RESOURCE_DESC& desc, D3D12_HEAP_TYPE type,
	D3D12_RESOURCE_STATES state)
{
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = type;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	ComPtr<ID3D12Resource> result;
	dx::check(gpu->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
		IID_PPV_ARGS(result.GetAddressOf())), "Allocate WARP motion probe image/readback");
	return result;
}

ComPtr<ID3D12Resource> texture(ID3D12Device* gpu, DXGI_FORMAT format, bool output)
{
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = 3;
	desc.Height = 1;
	desc.DepthOrArraySize = desc.MipLevels = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.Flags = output ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	return allocate(gpu, desc, D3D12_HEAP_TYPE_DEFAULT,
		output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_RENDER_TARGET);
}

ComPtr<ID3D12Resource> copyReadback(ID3D12Device* gpu, ID3D12GraphicsCommandList* list, ID3D12Resource* image)
{
	const auto textureDesc = image->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	UINT64 bytes = 0;
	gpu->GetCopyableFootprints(&textureDesc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
	D3D12_RESOURCE_DESC staging{};
	staging.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	staging.Width = bytes;
	staging.Height = staging.DepthOrArraySize = staging.MipLevels = 1;
	staging.SampleDesc.Count = 1;
	staging.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	auto result = allocate(gpu, staging, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
	transition(list, image, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
	D3D12_TEXTURE_COPY_LOCATION to{};
	to.pResource = result.Get();
	to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	to.PlacedFootprint = footprint;
	D3D12_TEXTURE_COPY_LOCATION from{};
	from.pResource = image;
	from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
	return result;
}

template <typename Row>
Row firstRow(ID3D12Resource* readback)
{
	Row result{};
	const D3D12_RANGE read{0, sizeof(result)}, written{0, 0};
	void* mapped{};
	dx::check(readback->Map(0, &read, &mapped), "Map WARP motion probe pixel results");
	std::memcpy(&result, mapped, sizeof(result));
	readback->Unmap(0, &written);
	return result;
}

void test(const wchar_t* shader)
{
	std::ifstream file{std::filesystem::path(shader), std::ios::binary};
	const std::vector<char> bytes{std::istreambuf_iterator<char>(file), {}};
	if (bytes.size() < 4 || std::memcmp(bytes.data(), "DXBC", 4)) {
		throw std::invalid_argument("Expected explicit temporal_motion_resolve.cs_6_0 DXIL");
	}
	const auto device = dx::Device::create(true, false);
	auto* gpu = device.gpu.Get();
	dx::FrameUpload upload(gpu);
	dx::FrameDescriptors descriptors(gpu);
	dx::TemporalMotionResolve resolve(gpu, {bytes.data(), bytes.size()});
	auto sceneDepth = texture(gpu, DXGI_FORMAT_R32_FLOAT, false);
	auto geometry = texture(gpu, DXGI_FORMAT_R16G16B16A16_FLOAT, false);
	auto motion = texture(gpu, DXGI_FORMAT_R16G16_FLOAT, true);
	auto depth = texture(gpu, DXGI_FORMAT_R32_FLOAT, true);
	ComPtr<ID3D12CommandAllocator> allocator;
	ComPtr<ID3D12GraphicsCommandList> list;
	dx::check(gpu->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf())),
		"Create WARP motion probe command allocator");
	dx::check(gpu->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
		IID_PPV_ARGS(list.GetAddressOf())), "Create WARP motion probe commands");
	D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
	heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	heapDesc.NumDescriptors = 2;
	ComPtr<ID3D12DescriptorHeap> heap;
	dx::check(gpu->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.GetAddressOf())), "Create WARP motion probe RTVs");
	const auto worldRtv = heap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_CPU_DESCRIPTOR_HANDLE motionRtv{worldRtv.ptr +
		gpu->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)};
	gpu->CreateRenderTargetView(sceneDepth.Get(), nullptr, worldRtv);
	gpu->CreateRenderTargetView(geometry.Get(), nullptr, motionRtv);
	const float world[4]{0.0f, 0, 0, 0};
	const float sentinel[4]{1000, 0, 0, 0};
	const float object[4]{0.125f, -0.25f, 0.5f, 0};
	const float cockpit[4]{-0.5f, 0.25f, 2.0f, 0};
	const D3D12_RECT objectRect{1, 0, 2, 1}, cockpitRect{2, 0, 3, 1};
	list->ClearRenderTargetView(worldRtv, world, 0, nullptr);
	list->ClearRenderTargetView(motionRtv, sentinel, 0, nullptr);
	list->ClearRenderTargetView(motionRtv, object, 1, &objectRect);
	list->ClearRenderTargetView(motionRtv, cockpit, 1, &cockpitRect);
	for (auto* input : {sceneDepth.Get(), geometry.Get()}) {
		transition(list.Get(), input, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	}

	dx::TemporalMotionConstants constants{};
	constants.currentToPreviousClip = {1,0,0,0, 0,1,0,0, 0,0,1,0, .5f,0,0,1};
	constants.viewport = {0, 0, 1, 1};
	constants.depth = {1.0f, 0.125f, 32.0f, 1};
	constants.jitter = {0.0125f, 0.0f, 0, 0};
	upload.begin(0);
	descriptors.begin(0);
	resolve.record(list.Get(), descriptors, upload, {sceneDepth.Get(), geometry.Get(), motion.Get(), depth.Get()}, constants);
	auto motionReadback = copyReadback(gpu, list.Get(), motion.Get());
	auto depthReadback = copyReadback(gpu, list.Get(), depth.Get());
	ComPtr<ID3D12Fence> fence;
	dx::check(gpu->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())), "Create WARP probe fence");
	dx::check(list->Close(), "Close WARP motion commands");
	ID3D12CommandList* submitted[]{list.Get()};
	device.graphicsQueue->ExecuteCommandLists(1, submitted);
	upload.finish(true);
	descriptors.seal();
	dx::check(device.graphicsQueue->Signal(fence.Get(), 1), "Signal WARP motion probe fence");
	dx::check(fence->SetEventOnCompletion(1, nullptr), "Wait for WARP motion probe readback");

	// Camera fallback adds +0.25 X; authored world and cockpit motions
	// are exact representable halfs and must not be replaced by camera motion.
	const auto velocities = firstRow<std::array<std::uint16_t, 6>>(motionReadback.Get());
	if (velocities != std::array<std::uint16_t, 6>{0x3400, 0, 0x3000, 0xb400, 0xb800, 0x3400}) {
		throw std::runtime_error("WARP motion vectors disagree for camera, physical object or cockpit");
	}
	const auto depths = firstRow<std::array<float, 3>>(depthReadback.Get());
	const std::array<float, 3> inverse{1.0f, 0.5f, 2.0f};
	for (std::size_t i = 0; i < depths.size(); ++i) {
		const float expected = (32.0f / 31.875f) * (1.0f - 0.125f * inverse[i]);
		if (!(std::abs(depths[i] - expected) < 0.00001f)) {
			throw std::runtime_error("WARP matched depth disagrees for camera, physical object or cockpit");
		}
	}
	printf("PASS WARP temporal gather: sentinel/camera, authored object and nearer cockpit depth\n");
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
	if (argc != 2) {
		std::fputs("Usage: motion_probe.exe temporal_motion_resolve.dxil\n", stderr);
		return 2;
	}
	try {
		test(argv[1]);
	} catch (const std::exception& error) {
		std::fprintf(stderr, "%s\n", error.what());
		return 1;
	}
}
