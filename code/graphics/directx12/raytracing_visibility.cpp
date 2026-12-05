#include "raytracing_visibility.h"

#include "raytracing_geometry.h"
#include "viewport.h"

#include "graphics/shadows.h"

#include <cmath>
#include <cstddef>

namespace graphics::directx12 {
namespace {

constexpr DXGI_FORMAT VisibilityFormat = DXGI_FORMAT_R32_FLOAT;
constexpr DXGI_FORMAT GbufferFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr UINT Tile = 8;

struct alignas(16) VisibilityConstants {
	std::array<float, 12> rotation;
	std::array<float, 4> originNear;
	std::array<float, 4> directionFar;
	std::array<float, 4> biasCone;
	std::array<UINT, 4> cast;
};
static_assert(sizeof(VisibilityConstants) == 112);
static_assert(offsetof(VisibilityConstants, originNear) == 48);
static_assert(offsetof(VisibilityConstants, directionFar) == 64);
static_assert(offsetof(VisibilityConstants, biasCone) == 80);
static_assert(offsetof(VisibilityConstants, cast) == 96);

VisibilityConstants constantsFor(const RayTracingDirectionalVisibility::Parameters& p, const vec3d& tlasOrigin)
{
	const auto finiteVec = [](const vec3d& value) {
		return std::isfinite(value.xyz.x) && std::isfinite(value.xyz.y) && std::isfinite(value.xyz.z);
	};
	if (!finiteVec(p.worldViewAnchor) || !finiteVec(p.localViewOffset) || !finiteVec(tlasOrigin) ||
		!finiteVec(p.viewDirectionToLight) || !std::isfinite(p.nearPlane) || !std::isfinite(p.farPlane) ||
		p.nearPlane <= 0 || p.farPlane <= p.nearPlane || p.farPlane == 100000.0f ||
		!std::isfinite(p.biasMin) || !std::isfinite(p.biasMax) || p.biasMin < 0 || p.biasMax < p.biasMin ||
		!std::isfinite(p.angularRadiusTangent) || p.angularRadiusTangent < 0 || p.sampleCount > 16) {
		throw std::invalid_argument("Invalid D3D12 directional shadow parameters");
	}
	VisibilityConstants constants{};
	for (UINT row = 0; row < 3; ++row) {
		for (UINT column = 0; column < 3; ++column) {
			const auto value = p.inverseView.a2d[column][row];
			if (!std::isfinite(value)) {
				throw std::invalid_argument("Invalid D3D12 directional shadow inverse-view rotation");
			}
			constants.rotation[row * 4 + column] = value;
		}
	}
	// It's a rotation, not an affine/model transform. Require a nearly
	// orthonormal basis, including reflections already encoded by the view.
	for (UINT row = 0; row < 3; ++row) {
		for (UINT other = row; other < 3; ++other) {
			float dot = 0;
			for (UINT c = 0; c < 3; ++c) {
				dot += constants.rotation[row * 4 + c] * constants.rotation[other * 4 + c];
			}
			if (!std::isfinite(dot) || std::abs(dot - (row == other ? 1.0f : 0.0f)) > 0.001f) {
				throw std::invalid_argument("Invalid D3D12 directional shadow view basis");
			}
		}
	}
	const auto& d = p.viewDirectionToLight.xyz;
	const auto lenSq = d.x * d.x + d.y * d.y + d.z * d.z;
	if (!std::isfinite(lenSq) || lenSq <= 1e-12f) {
		throw std::invalid_argument("D3D12 directional shadow requires a direction toward the light");
	}
	const auto invLength = 1.0f / std::sqrt(lenSq);
	const auto& anchor = p.worldViewAnchor.xyz;
	const auto& local = p.localViewOffset.xyz;
	const auto& origin = tlasOrigin.xyz;
	constants.originNear = {(anchor.x - origin.x) + local.x, (anchor.y - origin.y) + local.y,
		(anchor.z - origin.z) + local.z, p.nearPlane};
	for (const auto value : constants.originNear) {
		if (!std::isfinite(value)) {
			throw std::invalid_argument("Invalid D3D12 directional shadow rebased camera origin");
		}
	}
	constants.directionFar = {d.x * invLength, d.y * invLength, d.z * invLength, p.farPlane};
	constants.biasCone = {p.biasMin, p.biasMax, p.angularRadiusTangent, 0};
	constants.cast = {p.allowViewerHull ? TLAS_MASK_ALL : SHADOW_RAY_CULL_MASK_EXCLUDE_VIEWER_HULL, p.sampleCount, 0, 0};
	return constants;
}

VisibilityConstants ambientConstants(const RayTracingDirectionalVisibility::AmbientOcclusionParameters& p,
	const vec3d& tlasOrigin)
{
	if (!std::isfinite(p.radius) || p.radius < 0 || !std::isfinite(p.strength) || p.strength < 0) {
		throw std::invalid_argument("Invalid D3D12 ray ambient occlusion radius or strength");
	}
	// Reuse exact validation and packing of view basis, rebased camera,
	// bias bounds and mask. Ray AO has its own payload for register 4.
	RayTracingDirectionalVisibility::Parameters common{};
	common.inverseView = p.inverseView;
	common.worldViewAnchor = p.worldViewAnchor;
	common.localViewOffset = p.localViewOffset;
	common.viewDirectionToLight.xyz.z = 1.0f;
	common.nearPlane = p.nearPlane;
	common.farPlane = p.farPlane;
	common.biasMin = p.biasMin;
	common.biasMax = p.biasMax;
	common.sampleCount = p.sampleCount;
	common.allowViewerHull = p.allowViewerHull;
	auto result = constantsFor(common, tlasOrigin);
	result.directionFar = {p.farPlane, p.radius, p.strength, 0};
	return result;
}

void validateSource(const SceneTargets::SampledColor& source, ID3D12Device& device, UINT width, UINT height)
{
	if (!source.image) {
		throw std::invalid_argument("Missing D3D12 directional shadow G-buffer input");
	}
	const auto d = source.image->GetDesc();
	if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width != width || d.Height != height ||
		d.DepthOrArraySize != 1 || d.MipLevels != 1 || d.SampleDesc.Count != 1 || d.Format != GbufferFormat ||
		(d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || source.view.Format != GbufferFormat ||
		source.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
		source.view.Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING ||
		source.view.Texture2D.MostDetailedMip != 0 || source.view.Texture2D.MipLevels != 1 ||
		source.view.Texture2D.PlaneSlice != 0) {
		throw std::invalid_argument("D3D12 directional shadow input is not a stock FP16 G-buffer texture");
	}
	Microsoft::WRL::ComPtr<IUnknown> actual, expected;
	check(source.image->GetDevice(IID_PPV_ARGS(&actual)), "Identify D3D12 directional shadow input device");
	check(device.QueryInterface(IID_PPV_ARGS(&expected)), "Identify D3D12 directional shadow dispatch device");
	if (actual.Get() != expected.Get()) {
		throw std::invalid_argument("D3D12 directional shadow input belongs to a different device");
	}
}

} // namespace

RayTracingDirectionalVisibility::RayTracingDirectionalVisibility(ViewportRenderer& viewport, const void* dxil,
	std::size_t dxilBytes, ShaderKind kind)
	: _viewport(viewport), _kind(kind), _identity(std::make_shared<int>(0))
{
	auto* device = viewport.device().gpu.Get();
	if (!supportsStockInlineRayQueries(*device) || !dxil || !dxilBytes) {
		throw std::invalid_argument("D3D12 directional visibility requires DXR 1.1 and SM 6.5 bytecode");
	}
	D3D12_FEATURE_DATA_FORMAT_SUPPORT format{VisibilityFormat, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
	check(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format)),
		"Query D3D12 directional visibility format");
	if (!(format.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD) ||
		!(format.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
		throw std::runtime_error("D3D12 directional visibility requires R32_FLOAT typed UAV stores and shader loads");
	}

	const D3D12_DESCRIPTOR_RANGE ranges[]{
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2, 0, 2},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3},
	};
	D3D12_ROOT_PARAMETER params[2]{};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[0].DescriptorTable = {3, ranges};
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	params[1].Descriptor = {0, 0};

	D3D12_ROOT_SIGNATURE_DESC rootDesc{};
	rootDesc.NumParameters = 2;
	rootDesc.pParameters = params;
	Microsoft::WRL::ComPtr<ID3DBlob> serialized;
	check(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
		&serialized, nullptr), "Serialize D3D12 directional shadow signature");
	check(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
		IID_PPV_ARGS(&_root)), "Create D3D12 directional shadow signature");
	D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
	pipeline.pRootSignature = _root.Get();
	pipeline.CS = {dxil, dxilBytes};
	check(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&_pipeline)),
		"Create D3D12 directional visibility compute pipeline");
}

RayTracingDirectionalVisibility::Image RayTracingDirectionalVisibility::record(RayTracingShadowScene& sceneOwner,
	const RayTracingShadowScene::Result& scene, const SceneTargets::DeferredLightingViews& gbuffer,
	const Parameters& parameters)
{
	if (_kind != ShaderKind::Directional) {
		throw std::logic_error("DX12 directional payload does not match the ray visibility pipeline");
	}
	const auto constants = constantsFor(parameters, scene.origin);
	return recordQuery(sceneOwner.retainForQuery(scene), gbuffer, &constants, sizeof(constants));
}

RayTracingDirectionalVisibility::Image RayTracingDirectionalVisibility::record(RayTracingBuild& builder,
	const RayTracingBuild::TopLevel& top, const vec3d& sceneOrigin,
	const SceneTargets::DeferredLightingViews& gbuffer, const Parameters& parameters)
{
	if (_kind != ShaderKind::Directional) {
		throw std::logic_error("DX12 directional payload does not match the ray visibility pipeline");
	}
	const auto constants = constantsFor(parameters, sceneOrigin);
	return recordQuery(builder.retainForQuery(top), gbuffer, &constants, sizeof(constants));
}

RayTracingDirectionalVisibility::Image RayTracingDirectionalVisibility::recordPoint(RayTracingShadowScene& sceneOwner,
	const RayTracingShadowScene::Result& scene, const SceneTargets::DeferredLightingViews& gbuffer,
	const PointRayVisibilityParameters& parameters)
{
	if (_kind != ShaderKind::Point) {
		throw std::logic_error("DX12 point-light payload does not match the ray visibility pipeline");
	}
	auto withSceneOrigin = parameters;
	withSceneOrigin.tlasOrigin = scene.origin;
	const auto constants = stockPointRayVisibilityConstants(withSceneOrigin);
	return recordQuery(sceneOwner.retainForQuery(scene), gbuffer, &constants, sizeof(constants));
}

RayTracingDirectionalVisibility::Image RayTracingDirectionalVisibility::recordPoint(RayTracingBuild& builder,
	const RayTracingBuild::TopLevel& top, const vec3d& sceneOrigin,
	const SceneTargets::DeferredLightingViews& gbuffer, const PointRayVisibilityParameters& parameters)
{
	if (_kind != ShaderKind::Point) {
		throw std::logic_error("DX12 point-light payload does not match the ray visibility pipeline");
	}
	auto withSceneOrigin = parameters;
	withSceneOrigin.tlasOrigin = sceneOrigin;
	const auto constants = stockPointRayVisibilityConstants(withSceneOrigin);
	return recordQuery(builder.retainForQuery(top), gbuffer, &constants, sizeof(constants));
}

RayTracingDirectionalVisibility::Image RayTracingDirectionalVisibility::recordAmbientOcclusion(
	RayTracingShadowScene& sceneOwner, const RayTracingShadowScene::Result& scene,
	const SceneTargets::DeferredLightingViews& gbuffer, const AmbientOcclusionParameters& parameters)
{
	if (_kind != ShaderKind::AmbientOcclusion) {
		throw std::logic_error("DX12 ambient occlusion payload does not match the ray visibility pipeline");
	}
	const auto constants = ambientConstants(parameters, scene.origin);
	return recordQuery(sceneOwner.retainForQuery(scene), gbuffer, &constants, sizeof(constants));
}

RayTracingDirectionalVisibility::Image RayTracingDirectionalVisibility::recordAmbientOcclusion(
	RayTracingBuild& builder, const RayTracingBuild::TopLevel& top, const vec3d& sceneOrigin,
	const SceneTargets::DeferredLightingViews& gbuffer, const AmbientOcclusionParameters& parameters)
{
	if (_kind != ShaderKind::AmbientOcclusion) {
		throw std::logic_error("DX12 ambient occlusion payload does not match the ray visibility pipeline");
	}
	const auto constants = ambientConstants(parameters, sceneOrigin);
	return recordQuery(builder.retainForQuery(top), gbuffer, &constants, sizeof(constants));
}

RayTracingDirectionalVisibility::Image RayTracingDirectionalVisibility::recordQuery(RayTracingBuild::QueryLease query,
	const SceneTargets::DeferredLightingViews& gbuffer, const void* constants, std::size_t bytes)
{
	const auto* active = _viewport.activeFrame();
	if (!active || !active->commands) {
		throw std::logic_error("D3D12 directional visibility requires an acquired viewport frame");
	}
	auto& upload = _viewport.transientUpload();
	auto* commands = active->commands;
	auto* device = _viewport.device().gpu.Get();
	const auto width = gbuffer.width;
	const auto height = gbuffer.height;
	if (!width || !height || width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
		throw std::invalid_argument("Invalid D3D12 directional visibility dimensions");
	}
	const auto& position = gbuffer.colors[static_cast<UINT>(SceneTargets::Color::Position)];
	const auto& normal = gbuffer.colors[static_cast<UINT>(SceneTargets::Color::Normal)];
	validateSource(position, *device, width, height);
	validateSource(normal, *device, width, height);
	if (position.image == normal.image) {
		throw std::invalid_argument("D3D12 directional visibility requires distinct position and normal targets");
	}
	if (query.commands != commands) {
		throw std::invalid_argument("D3D12 directional shadow scene belongs to a different viewport recording");
	}

	Image image;
	image.owner = _identity;
	image.ticket = upload.ticket();
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = desc.MipLevels = 1;
	desc.Format = VisibilityFormat;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.VisibleNodeMask = heap.CreationNodeMask = 1;
	check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		nullptr, IID_PPV_ARGS(&image.resource)), "Create D3D12 directional visibility image");

	upload.retain(position.image);
	upload.retain(normal.image);
	upload.retain(image.resource.Get());
	upload.retain(_root.Get());
	upload.retain(_pipeline.Get());
	const auto cb = upload.uploadConstants(constants, bytes);
	const auto slot = _viewport.transientDescriptors().allocate(4);
	const auto stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	auto cpu = slot.cpu;
	device->CreateShaderResourceView(position.image, &position.view, cpu);
	cpu.ptr += stride;
	device->CreateShaderResourceView(normal.image, &normal.view, cpu);
	cpu.ptr += stride;
	D3D12_SHADER_RESOURCE_VIEW_DESC sceneView{};
	sceneView.Format = DXGI_FORMAT_UNKNOWN;
	sceneView.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
	sceneView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	sceneView.RaytracingAccelerationStructure.Location = query.address;
	device->CreateShaderResourceView(nullptr, &sceneView, cpu);
	cpu.ptr += stride;
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
	uav.Format = VisibilityFormat;
	uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	device->CreateUnorderedAccessView(image.resource.Get(), nullptr, &uav, cpu);

	auto* descriptorHeap = slot.heap;
	commands->SetDescriptorHeaps(1, &descriptorHeap);
	commands->SetComputeRootSignature(_root.Get());
	commands->SetPipelineState(_pipeline.Get());
	commands->SetComputeRootDescriptorTable(0, slot.gpu);
	commands->SetComputeRootConstantBufferView(1, cb.gpu);
	commands->Dispatch((width + Tile - 1) / Tile, (height + Tile - 1) / Tile, 1);

	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {image.resource.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE)};
	commands->ResourceBarrier(1, &barrier);
	return image;
}

SceneTargets::SampledColor RayTracingDirectionalVisibility::retainForRead(const Image& image)
{
	auto& upload = _viewport.transientUpload();
	if (!_viewport.activeFrame() || !image.resource || image.owner != _identity || !image.ticket ||
		(image.ticket->state != FrameUpload::SubmissionState::Submitted &&
			!(image.ticket->state == FrameUpload::SubmissionState::Recording && upload.owns(image.ticket)))) {
		throw std::invalid_argument("D3D12 directional visibility read requires a live image from this pass");
	}
	upload.retain(image.resource.Get());
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = VisibilityFormat;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MipLevels = 1;
	return {image.resource.Get(), view};
}

} // namespace graphics::directx12
