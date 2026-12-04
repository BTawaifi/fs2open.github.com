#include "graphics/directx12/forward_model.h"
#include "graphics/directx12/shader_pack.h"

#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

namespace dx = graphics::directx12;
namespace {

using Pixel = std::array<std::uint8_t, 4>;
const Pixel Red{255, 0, 0, 255}, Blue{0, 0, 255, 255}, Green{0, 255, 0, 255}, Cutout{255, 255, 0, 0};
constexpr std::array<float, 4> Clear{1, 0, 0, 1};

std::vector<char> loadShader(const std::filesystem::path& path)
{
	std::ifstream stream(path, std::ios::binary | std::ios::ate);
	const auto size = stream.tellg();
	if (size < 4 || size > 1024 * 1024) {
		throw std::runtime_error("Missing or invalid model shader: " + path.string());
	}
	std::vector<char> data(static_cast<std::size_t>(size));
	stream.seekg(0);
	if (!stream.read(data.data(), size) || std::memcmp(data.data(), "DXBC", 4) != 0) {
		throw std::runtime_error("Could not read native model shader: " + path.string());
	}
	return data;
}

struct Vertex {
	float position[4], uv[4], normal[3], tangent[4];
};

Vertex vertex(float x, float y, float depth)
{
	return {{x, y, depth, 1}, {0.75f, 0.25f, 0, 1}, {0, 0, 1}, {1, 0, 0, 1}};
}

dx::FrameUpload::Slice stockModelConstants(dx::FrameUpload& uploads, std::int32_t layer)
{
	std::array<std::uint8_t, dx::ForwardModel::ModelDataBytes> block{};
	auto write = [&](std::size_t offset, const auto& value) {
		std::memcpy(block.data() + offset, &value, sizeof(value));
	};
	constexpr std::array<float, 16> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
	for (auto offset : {0, 64, 128, 192, 256, 1056, 1120, 1184}) {
		write(offset, identity);
	}
	write(320, std::array<float, 4>{1, 1, 1, 1});
	write(952, std::int32_t{-1}); // no effect can sample an unbound scene snapshot
	write(956, layer);
	return uploads.uploadConstants(block.data(), block.size());
}

struct DepthReadback {
	ID3D12Resource* depth;
	Microsoft::WRL::ComPtr<ID3D12Resource> copy;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};

	DepthReadback(ID3D12Device* device, ID3D12Resource* target) : depth(target)
	{
		const auto image = target->GetDesc();
		UINT64 bytes = 0;
		device->GetCopyableFootprints(&image, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
		D3D12_HEAP_PROPERTIES memory{};
		memory.Type = D3D12_HEAP_TYPE_READBACK;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = bytes;
		desc.Height = 1;
		desc.MipLevels = desc.DepthOrArraySize = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		dx::check(device->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(copy.GetAddressOf())),
			"Create stock model depth readback buffer");
	}

	void record(ID3D12GraphicsCommandList* list) const
	{
		D3D12_RESOURCE_BARRIER change{};
		change.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		change.Transition = {depth, 0, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE};
		list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
		list->ResourceBarrier(1, &change);
		D3D12_TEXTURE_COPY_LOCATION source{};
		source.pResource = depth;
		source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		D3D12_TEXTURE_COPY_LOCATION destination{};
		destination.pResource = copy.Get();
		destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		destination.PlacedFootprint = footprint;
		// D3D12 permits only a whole-subresource copy of a depth texture.
		list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
		std::swap(change.Transition.StateBefore, change.Transition.StateAfter);
		list->ResourceBarrier(1, &change);
	}

	float firstPixel() const
	{
		const auto offset = static_cast<SIZE_T>(footprint.Offset);
		const D3D12_RANGE read{offset, offset + sizeof(float)};
		void* mapped = nullptr;
		dx::check(copy->Map(0, &read, &mapped), "Read native model depth");
		float result;
		std::memcpy(&result, static_cast<const std::uint8_t*>(mapped) + offset, sizeof(result));
		const D3D12_RANGE written{};
		copy->Unmap(0, &written);
		return result;
	}
};

template <typename Index>
void modelFrame(const dx::ForwardModel& pipeline, dx::SwapChain& chain, dx::FrameUpload& uploads,
	dx::FrameDescriptors& descriptors, D3D12_CPU_DESCRIPTOR_HANDLE depth, dx::TextureUpload& diffuse,
	const DepthReadback& depthReadback, bool reverse, bool cutout, Pixel expect, float expectedDepth,
	bool coplanar = false, const dx::ForwardModel* readModel = nullptr)
{
	dx::SwapChain::Recording frame{};
	if (!chain.beginFrame(frame)) {
		throw std::runtime_error("Stock D3D12 model probe window was occluded");
	}
	uploads.begin(frame.slot);
	descriptors.begin(frame.slot);
	const std::array<Pixel, 4> first{Red, Blue, Red, Red}, second{Red, Green, Red, Red},
		third{Red, Cutout, Red, Red};
	const std::array<dx::TextureUpload::Source, 3> source{{{first.data(), 8, 16},
		{second.data(), 8, 16}, {third.data(), 8, 16}}};
	if (!diffuse.available(uploads)) {
		diffuse.recordUpload(frame.commands, uploads, source.data(), static_cast<UINT>(source.size()));
	}
	frame.commands->ClearRenderTargetView(frame.rtv, Clear.data(), 0, nullptr);
	frame.commands->ClearDepthStencilView(depth, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);

	// Three poison vertices on the opposite side, then separate near/far
	// model parts. The expected pixel needs both index offsets and base vertex.
	const float farDepth = coplanar ? 0.25f : 0.75f;
	const std::array vertices{vertex(0.6f, -0.6f, 0.1f), vertex(1, -0.6f, 0.1f), vertex(0.6f, -1, 0.1f),
		vertex(-1, 1, 0.25f), vertex(0.5f, 1, 0.25f), vertex(-1, -0.5f, 0.25f),
		vertex(-1, 1, farDepth), vertex(0.5f, 1, farDepth), vertex(-1, -0.5f, farDepth)};
	const std::array<Index, 15> indices{0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 0, 0};
	auto vb = uploads.allocate(sizeof(vertices), alignof(float));
	auto ib = uploads.allocate(sizeof(indices), alignof(Index));
	std::memcpy(vb.cpu, vertices.data(), sizeof(vertices));
	std::memcpy(ib.cpu, indices.data(), sizeof(indices));
	const D3D12_VERTEX_BUFFER_VIEW vertexView{vb.gpu, sizeof(vertices), sizeof(Vertex)};
	const D3D12_INDEX_BUFFER_VIEW indexView{ib.gpu + 4 * sizeof(Index), sizeof(indices) - 4 * sizeof(Index),
		sizeof(Index) == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
	const dx::ForwardModel::Target target{frame.rtv, depth,
		{0, 0, static_cast<float>(frame.width), static_cast<float>(frame.height), 0, 1},
		{0, 0, static_cast<LONG>(frame.width), static_cast<LONG>(frame.height)}};

	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxAnisotropy = 1;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	auto draw = [&](bool nearPart) {
		const auto constants = stockModelConstants(uploads, nearPart ? (cutout ? 2 : 1) : 0);
		const auto& active = nearPart && readModel ? *readModel : pipeline;
		active.bind(frame.commands, descriptors, uploads, target, constants, diffuse, sampler);
		frame.commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		frame.commands->IASetVertexBuffers(0, 1, &vertexView);
		frame.commands->IASetIndexBuffer(&indexView);
		frame.commands->DrawIndexedInstanced(3, 1, nearPart ? 3 : 6, 2, 0);
	};
	draw(!reverse);
	draw(reverse);
	depthReadback.record(frame.commands);
	descriptors.seal();
	Pixel actual{};
	if (!chain.submitFrame(1, &actual, [](void* context) noexcept { static_cast<dx::FrameUpload*>(context)->finish(true); },
		&uploads) || actual != expect) {
		throw std::runtime_error("Stock indexed model readback mismatch: " + std::to_string(actual[0]) + "," +
			std::to_string(actual[1]) + "," + std::to_string(actual[2]) + "," + std::to_string(actual[3]));
	}
	const auto actualDepth = depthReadback.firstPixel();
	if (actualDepth != expectedDepth) {
		throw std::runtime_error("Stock indexed model depth readback mismatch: " + std::to_string(actualDepth));
	}
}

} // namespace

void validateStockModel(const dx::Device& device, HWND window, const std::filesystem::path& directory, bool embedded)
{
	dx::requireStockShaderSupport(device.gpu.Get());
	std::vector<char> vertexShader, pixelShader;
	dx::StockShaderPair shaders{};
	if (embedded) {
		shaders = dx::embeddedStockShader(dx::StockShader::ForwardDiffuse);
		if (!shaders) {
			throw std::runtime_error("Stock shader pack not embedded in this probe");
		}
	} else {
		vertexShader = loadShader(directory / "model-forward-diffuse-v.dxil");
		pixelShader = loadShader(directory / "model-forward-diffuse-f.dxil");
		shaders = {{vertexShader.data(), vertexShader.size()}, {pixelShader.data(), pixelShader.size()}};
	}
	const D3D12_INPUT_ELEMENT_DESC elements[] = {
		{"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Vertex, position), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Vertex, uv), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 3, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, normal), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 4, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Vertex, tangent), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
	};
	constexpr UINT width = 480, height = 320;
	constexpr auto DepthFormat = DXGI_FORMAT_D32_FLOAT;
	Microsoft::WRL::ComPtr<ID3D12Resource> depth;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> depthHeap;
	D3D12_DESCRIPTOR_HEAP_DESC heap{};
	heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
	heap.NumDescriptors = 1;
	dx::check(device.gpu->CreateDescriptorHeap(&heap, IID_PPV_ARGS(depthHeap.GetAddressOf())), "Create model probe DSV heap");
	D3D12_HEAP_PROPERTIES memory{};
	memory.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC image{};
	image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	image.Width = width;
	image.Height = height;
	image.DepthOrArraySize = image.MipLevels = 1;
	image.Format = DepthFormat;
	image.SampleDesc.Count = 1;
	image.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	D3D12_CLEAR_VALUE depthClear{};
	depthClear.Format = DepthFormat;
	depthClear.DepthStencil.Depth = 1;
	dx::check(device.gpu->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &image,
		D3D12_RESOURCE_STATE_DEPTH_WRITE, &depthClear, IID_PPV_ARGS(depth.GetAddressOf())),
		"Create stock model probe depth target");
	const auto depthHandle = depthHeap->GetCPUDescriptorHandleForHeapStart();
	device.gpu->CreateDepthStencilView(depth.Get(), nullptr, depthHandle);

	const dx::ForwardModel model(device.gpu.Get(), {dx::SwapChain::Format, DepthFormat},
		{elements, std::size(elements)}, shaders.vertex, shaders.pixel);
	dx::FrameUpload uploads(device.gpu.Get());
	dx::FrameDescriptors descriptors(device.gpu.Get());
	dx::TextureUpload diffuse(device.gpu.Get(), 2, 2, 3, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
	const dx::ForwardModel modelReadOnly(device.gpu.Get(), {dx::SwapChain::Format, DepthFormat, D3D12_CULL_MODE_NONE, FALSE, FALSE},
		{elements, std::size(elements)}, shaders.vertex, shaders.pixel);
	if (embedded) {
		const auto hdr = dx::embeddedStockShader(dx::StockShader::ForwardDiffuseHdr);
		if (!hdr) {
			throw std::runtime_error("Missing embedded HDR forward shader");
		}
		const dx::ForwardModel hdrPipeline(device.gpu.Get(), {DXGI_FORMAT_R16G16B16A16_FLOAT, DepthFormat},
			{elements, std::size(elements)}, hdr.vertex, hdr.pixel);
	}
	const DepthReadback readback(device.gpu.Get(), depth.Get());
	dx::SwapChain chain(device, window, width, height);
	modelFrame<std::uint16_t>(model, chain, uploads, descriptors, depthHandle, diffuse, readback, false, false, Green, 0.25f);
	modelFrame<std::uint32_t>(model, chain, uploads, descriptors, depthHandle, diffuse, readback, true, false, Green, 0.25f);
	modelFrame<std::uint32_t>(model, chain, uploads, descriptors, depthHandle, diffuse, readback, false, true, Blue, 0.75f);
	modelFrame<std::uint32_t>(model, chain, uploads, descriptors, depthHandle, diffuse, readback, false, false, Green, 0.25f, true);
	modelFrame<std::uint32_t>(model, chain, uploads, descriptors, depthHandle, diffuse, readback, false, false, Blue, 0.75f, false, &modelReadOnly);
	chain.finish();
}
