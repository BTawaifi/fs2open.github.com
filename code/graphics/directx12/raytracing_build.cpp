#include "raytracing_build.h"

#include "raytracing_geometry.h"
#include "viewport.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <unordered_set>

namespace graphics::directx12 {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT64 BuildAlignment = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;

UINT64 alignedBuildSize(UINT64 bytes)
{
	if (!bytes || bytes > std::numeric_limits<UINT64>::max() - (BuildAlignment - 1)) {
		throw std::runtime_error("Invalid D3D12 acceleration structure prebuild size");
	}
	return (bytes + BuildAlignment - 1) & ~(BuildAlignment - 1);
}

ComPtr<ID3D12Resource> allocateBuildBuffer(ID3D12Device& device, UINT64 bytes, D3D12_RESOURCE_STATES state)
{
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Width = bytes;
	desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> result;
	check(device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
		IID_PPV_ARGS(&result)), "Create D3D12 acceleration structure storage");
	const auto address = result->GetGPUVirtualAddress();
	if (!address || address % BuildAlignment) {
		throw std::runtime_error("D3D12 acceleration structure storage is not aligned");
	}
	return result;
}

ID3D12GraphicsCommandList& activeCommands(const ViewportRenderer& viewport)
{
	const auto* recording = viewport.activeFrame();
	if (!recording || !recording->commands) {
		throw std::logic_error("D3D12 ray builds require the owning viewport's active recording");
	}
	return *recording->commands;
}

void validateDevice(ID3D12DeviceChild& child, ID3D12Device& expected)
{
	// Compare canonical IUnknown on both sides, not COM interface pointer
	// values that may differ for the same underlying device.
	ComPtr<IUnknown> actualIdentity;
	ComPtr<IUnknown> expectedIdentity;
	check(child.GetDevice(IID_PPV_ARGS(&actualIdentity)), "Identify D3D12 ray geometry device");
	check(expected.QueryInterface(IID_PPV_ARGS(&expectedIdentity)), "Identify D3D12 ray build device");
	if (actualIdentity.Get() != expectedIdentity.Get()) {
		throw std::invalid_argument("D3D12 ray geometry belongs to a different device");
	}
}

bool contains(ID3D12Resource& buffer, UINT64 address, UINT64 length, UINT64 alignment)
{
	const auto desc = buffer.GetDesc();
	const auto begin = buffer.GetGPUVirtualAddress();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !begin || address < begin || address % alignment) {
		return false;
	}
	const auto offset = address - begin;
	return offset <= desc.Width && length <= desc.Width - offset;
}

void validateTriangles(const std::vector<D3D12_RAYTRACING_GEOMETRY_DESC>& geometry,
	ID3D12Resource& vertices, ID3D12Resource& indices)
{
	if (geometry.empty() || geometry.size() > D3D12_RAYTRACING_MAX_GEOMETRIES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE) {
		throw std::invalid_argument("Invalid D3D12 BLAS geometry count");
	}
	UINT64 primitiveCount = 0;
	for (const auto& entry : geometry) {
		if (entry.Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES ||
			entry.Flags != D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE) {
			throw std::invalid_argument("Unsupported non-opaque or non-triangle D3D12 BLAS geometry");
		}
		const auto& tri = entry.Triangles;
		constexpr UINT64 positionBytes = 3 * sizeof(float);
		const auto stride = tri.VertexBuffer.StrideInBytes;
		const UINT64 indexWidth = tri.IndexFormat == DXGI_FORMAT_R16_UINT ? 2 :
			(tri.IndexFormat == DXGI_FORMAT_R32_UINT ? 4 : 0);
		if (!indexWidth || tri.Transform3x4 || tri.VertexFormat != DXGI_FORMAT_R32G32B32_FLOAT ||
			!tri.VertexCount || !tri.IndexCount || tri.IndexCount % 3 ||
			stride < positionBytes || stride % sizeof(float) ||
			(tri.VertexCount - 1) > (std::numeric_limits<UINT64>::max() - positionBytes) / stride ||
			!contains(vertices, tri.VertexBuffer.StartAddress, (tri.VertexCount - 1) * stride + positionBytes, sizeof(float)) ||
			!contains(indices, tri.IndexBuffer, tri.IndexCount * indexWidth, indexWidth)) {
			throw std::invalid_argument("Invalid indexed POSITION3 stream for D3D12 BLAS");
		}
		primitiveCount += tri.IndexCount / 3;
		if (primitiveCount > D3D12_RAYTRACING_MAX_PRIMITIVES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE) {
			throw std::invalid_argument("Too many primitives for D3D12 BLAS");
		}
	}
}

bool usable(const FrameUpload& frame, const std::shared_ptr<const FrameUpload::Ticket>& ticket) noexcept
{
	return ticket && (ticket->state == FrameUpload::SubmissionState::Submitted ||
		(ticket->state == FrameUpload::SubmissionState::Recording && frame.owns(ticket)));
}

ComPtr<ID3D12Resource> recordBuild(ID3D12Device5& device, FrameUpload& frame, ID3D12GraphicsCommandList& commands,
	const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& input)
{
	if (commands.GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
		throw std::invalid_argument("D3D12 acceleration structures require the renderer's direct queue");
	}
	ComPtr<ID3D12GraphicsCommandList4> rayCommands;
	check(commands.QueryInterface(IID_PPV_ARGS(&rayCommands)), "Acquire D3D12 DXR command interface");
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes{};
	device.GetRaytracingAccelerationStructurePrebuildInfo(&input, &sizes);
	auto scratch = allocateBuildBuffer(device, alignedBuildSize(sizes.ScratchDataSizeInBytes),
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	auto result = allocateBuildBuffer(device, alignedBuildSize(sizes.ResultDataMaxSizeInBytes),
		D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
	frame.retain(scratch.Get());
	frame.retain(result.Get());
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc{};
	desc.Inputs = input;
	desc.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
	desc.DestAccelerationStructureData = result->GetGPUVirtualAddress();
	rayCommands->BuildRaytracingAccelerationStructure(&desc, 0, nullptr);

	// Fresh scratch is never reused. Publish this result to later builds
	// or ray queries, including those on the next in-order submission.
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barrier.UAV.pResource = result.Get();
	commands.ResourceBarrier(1, &barrier);
	return result;
}

} // namespace

RayTracingBuild::RayTracingBuild(ViewportRenderer& viewport)
	: _viewport(viewport), _frame(viewport.transientUpload()), _identity(std::make_shared<int>(0))
{
	auto& device = *viewport.device().gpu.Get();
	if (!supportsStockInlineRayQueries(device)) {
		throw std::runtime_error("D3D12 ray builds require DXR Tier 1.1 and Shader Model 6.5");
	}
	check(device.QueryInterface(IID_PPV_ARGS(&_device)), "Acquire D3D12 DXR device interface");
}

RayTracingBuild::BottomLevel RayTracingBuild::recordBottomLevel(
	const std::vector<D3D12_RAYTRACING_GEOMETRY_DESC>& geometry, ID3D12Resource& vertices, ID3D12Resource& indices)
{
	auto& commands = activeCommands(_viewport);
	validateDevice(vertices, *_device.Get());
	validateDevice(indices, *_device.Get());
	validateTriangles(geometry, vertices, indices);
	BottomLevel bottom;
	bottom.owner = _identity;
	bottom.ticket = _frame.ticket();
	_frame.retain(&vertices);
	_frame.retain(&indices);

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS input{};
	input.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	input.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	input.NumDescs = static_cast<UINT>(geometry.size());
	input.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	input.pGeometryDescs = geometry.data();
	bottom.resource = recordBuild(*_device.Get(), _frame, commands, input);
	return bottom;
}

bool RayTracingBuild::canReuseBottomLevel(const BottomLevel& bottom) const noexcept
{
	return _viewport.activeFrame() && bottom.resource && bottom.owner == _identity && usable(_frame, bottom.ticket);
}

RayTracingBuild::TopLevel RayTracingBuild::recordTopLevel(const std::vector<Instance>& instances)
{
	auto& commands = activeCommands(_viewport);
	if (instances.empty() || instances.size() > D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE) {
		throw std::invalid_argument("Invalid D3D12 TLAS instance count");
	}
	std::vector<D3D12_RAYTRACING_INSTANCE_DESC> descriptors;
	descriptors.reserve(instances.size());
	std::unordered_set<ID3D12Resource*> seen;
	TopLevel top;
	top.owner = _identity;
	top.ticket = _frame.ticket();
	for (const auto& instance : instances) {
		const auto& geometry = instance.geometry;
		if (!canReuseBottomLevel(geometry) || !instance.mask || instance.mask > 0xff || instance.id > 0xffffff) {
			throw std::invalid_argument("Invalid D3D12 TLAS instance or unsubmitted BLAS");
		}
		for (const auto element : instance.transform) {
			if (!std::isfinite(element)) {
				throw std::invalid_argument("Non-finite D3D12 TLAS instance transform");
			}
		}
		const auto& t = instance.transform;
		const auto minor = [&](UINT a, UINT b, UINT c, UINT d) {
			return static_cast<double>(t[a]) * t[b] - static_cast<double>(t[c]) * t[d];
		};
		const auto determinant = t[0] * minor(5, 10, 6, 9) - t[1] * minor(4, 10, 6, 8) +
			t[2] * minor(4, 9, 5, 8);
		if (determinant == 0) {
			throw std::invalid_argument("Singular D3D12 TLAS instance transform");
		}
		D3D12_RAYTRACING_INSTANCE_DESC desc{};
		std::memcpy(desc.Transform, instance.transform.data(), sizeof(desc.Transform));
		desc.InstanceID = instance.id;
		desc.InstanceMask = instance.mask;
		desc.AccelerationStructure = geometry.resource->GetGPUVirtualAddress();
		descriptors.push_back(desc);
		if (seen.emplace(geometry.resource.Get()).second) {
			top.dependencies.push_back(geometry.resource);
			_frame.retain(geometry.resource.Get());
		}
	}
	const auto bytes = descriptors.size() * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
	const auto upload = _frame.allocate(bytes, D3D12_RAYTRACING_INSTANCE_DESCS_BYTE_ALIGNMENT);
	std::memcpy(upload.cpu, descriptors.data(), bytes);

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS input{};
	input.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	input.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	input.NumDescs = static_cast<UINT>(descriptors.size());
	input.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	input.InstanceDescs = upload.gpu;
	top.resource = recordBuild(*_device.Get(), _frame, commands, input);
	return top;
}

RayTracingBuild::QueryLease RayTracingBuild::retainForQuery(const TopLevel& top)
{
	auto& commands = activeCommands(_viewport);
	if (!top.resource || top.owner != _identity || !usable(_frame, top.ticket)) {
		throw std::invalid_argument("D3D12 ray query requires a live TLAS issued by this builder");
	}
	_frame.retain(top.resource.Get());
	for (const auto& dependency : top.dependencies) {
		_frame.retain(dependency.Get());
	}
	return {&commands, top.resource->GetGPUVirtualAddress()};
}

} // namespace graphics::directx12
