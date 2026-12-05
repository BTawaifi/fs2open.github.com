#include "deferred_point_pass.h"

#include "frame_upload.h"
#include "graphics/util/primitives.h"
#include "graphics/util/uniform_structs.h"
#include "lighting/lighting.h"
#include "shader_pack.h"

#include <algorithm>
#include <cmath>

namespace graphics::directx12 {
namespace {

constexpr ShaderLayout::Register Layout[] = {
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 0, 2},
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 1, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 4},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 4},
};

constexpr ShaderLayout::Register LocalRayLayout[]{
	Layout[0], Layout[1], Layout[2], Layout[3],
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 64, 1},
};

// Stock deferred order, not the MRT write order.
constexpr SceneTargets::Color Inputs[] = {
	SceneTargets::Color::Scene, SceneTargets::Color::Normal, SceneTargets::Color::Position, SceneTargets::Color::Specular,
};

static_assert(sizeof(deferred_light_data) == 80 && offsetof(deferred_light_data, diffuseLightColor) == 0 &&
	offsetof(deferred_light_data, coneAngle) == 12 && offsetof(deferred_light_data, coneInnerAngle) == 28 &&
	offsetof(deferred_light_data, coneDir) == 32 && offsetof(deferred_light_data, dualCone) == 44 &&
	offsetof(deferred_light_data, scale) == 48 && offsetof(deferred_light_data, lightRadius) == 60 &&
	offsetof(deferred_light_data, sourceRadius) == 72);
static_assert(sizeof(matrix_uniforms) == 128 && offsetof(matrix_uniforms, projMatrix) == 64);
static_assert(static_cast<int>(Light_Type::Point) == 1 && static_cast<int>(Light_Type::Tube) == 2 &&
	static_cast<int>(Light_Type::Cone) == 3);
static_assert(sizeof(deferred_global_data) == 112 && offsetof(deferred_global_data, invScreenWidth) == 64 &&
	offsetof(deferred_global_data, invScreenHeight) == 68 && offsetof(deferred_global_data, nearPlane) == 72);

void bindConstants(ID3D12Device* device, FrameUpload& upload, D3D12_CPU_DESCRIPTOR_HANDLE slot,
	const void* data, UINT size)
{
	const auto block = upload.uploadConstants(data, size);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{block.gpu, static_cast<UINT>(block.size)};
	device->CreateConstantBufferView(&cbv, slot);
}

Microsoft::WRL::ComPtr<ID3D12PipelineState> makePipeline(ID3D12Device& device, const ShaderLayout& layout,
	StockShader kind, const char* context)
{
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = layout.signature();
	const D3D12_INPUT_ELEMENT_DESC position{
		"TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0,
	};
	pso.InputLayout = {&position, 1};
	pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pso.RasterizerState.DepthClipEnable = TRUE;
	pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	pso.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
	pso.DepthStencilState.BackFace = pso.DepthStencilState.FrontFace;
	auto& blend = pso.BlendState.RenderTarget[0];
	blend.BlendEnable = TRUE;
	blend.SrcBlend = blend.SrcBlendAlpha = blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ONE;
	blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blend.LogicOp = D3D12_LOGIC_OP_NOOP;
	blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pso.SampleMask = UINT_MAX;
	pso.SampleDesc.Count = 1;
	pso.NumRenderTargets = 1;
	pso.RTVFormats[0] = SceneTargets::colorFormat(SceneTargets::Color::Composite);
	const auto shader = embeddedStockShader(kind);
	if (!shader) {
		throw std::runtime_error(context);
	}
	pso.VS = shader.vertex;
	pso.PS = shader.pixel;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
	check(device.CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(pipeline.GetAddressOf())), context);
	return pipeline;
}

} // namespace

DeferredPointPass::DeferredPointPass(ID3D12Device* device)
	: _device(device), _geometry(device), _layout(device, Layout, std::size(Layout))
{
	requireStockShaderSupport(device);
	_pointPipeline = makePipeline(*_device.Get(), _layout, StockShader::DeferredPoint, "Create stock D3D12 deferred point light pipeline");
	_conePipeline = makePipeline(*_device.Get(), _layout, StockShader::DeferredCone, "Create stock D3D12 deferred cone light pipeline");
	_tubePipeline = makePipeline(*_device.Get(), _layout, StockShader::DeferredTube, "Create stock D3D12 deferred tube light pipeline");

	const auto uploadMesh = [&](const graphics::util::generated_mesh& mesh) {
		const int vertexBuffer = _geometry.create(BufferStore::Usage::Static);
		const int indexBuffer = _geometry.create(BufferStore::Usage::Static);
		_geometry.replace(vertexBuffer, mesh.vertices.size() * sizeof(float), mesh.vertices.data());
		_geometry.replace(indexBuffer, mesh.indices.size() * sizeof(std::uint16_t), mesh.indices.data());
		return VolumeMesh{vertexBuffer, indexBuffer, static_cast<UINT>(mesh.indices.size())};
	};
	_sphere = uploadMesh(graphics::util::generate_sphere_mesh(16, 16));
	_cylinder = uploadMesh(graphics::util::generate_cylinder_mesh(16));
}

void DeferredPointPass::draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
	const vec3d& diffuseColor, float radius, float sourceRadius, float nearPlane, bool openGlClipDepth)
{
	if (!std::isfinite(sourceRadius) || sourceRadius < 0) {
		throw std::invalid_argument("Invalid D3D12 deferred point light source radius");
	}
	deferred_light_data light{};
	light.diffuseLightColor = diffuseColor;
	light.lightType = static_cast<int>(Light_Type::Point);
	light.lightRadius = radius;
	light.sourceRadius = sourceRadius;
	drawVolume(list, descriptors, upload, target, lightMatrices, light, nearPlane, openGlClipDepth,
		_pointPipeline.Get(), _sphere);
}

void DeferredPointPass::drawRayTracedPoint(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
	FrameUpload& upload, const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
	const vec3d& diffuseColor, float radius, float sourceRadius, float nearPlane, bool openGlClipDepth,
	const SceneTargets::SampledColor& visibility)
{
	if (!std::isfinite(sourceRadius) || sourceRadius < 0) {
		throw std::invalid_argument("Invalid D3D12 deferred point light source radius");
	}
	if (!_rayLocalLayout) {
		_rayLocalLayout = std::make_unique<ShaderLayout>(_device.Get(), LocalRayLayout, std::size(LocalRayLayout));
	}
	if (!_rayPointPipeline) {
		_rayPointPipeline = makePipeline(*_device.Get(), *_rayLocalLayout, StockShader::DeferredPointRayVisibility,
			"Create private D3D12 point ray visibility receiver");
	}
	deferred_light_data light{};
	light.diffuseLightColor = diffuseColor;
	light.lightType = static_cast<int>(Light_Type::Point);
	light.lightRadius = radius;
	light.sourceRadius = sourceRadius;
	light.enable_shadows = 1;
	drawVolume(list, descriptors, upload, target, lightMatrices, light, nearPlane, openGlClipDepth,
		_rayPointPipeline.Get(), _sphere, &visibility);
}

void DeferredPointPass::drawCone(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
	const vec3d& diffuseColor, float radius, const vec3d& coneDir, float coneAngle, float coneInnerAngle,
	bool dualCone, float nearPlane, bool openGlClipDepth)
{
	if (!std::isfinite(coneDir.xyz.x) || !std::isfinite(coneDir.xyz.y) || !std::isfinite(coneDir.xyz.z) ||
		!std::isfinite(coneAngle) || !std::isfinite(coneInnerAngle)) {
		throw std::invalid_argument("Invalid D3D12 deferred cone light direction or angle");
	}
	deferred_light_data light{};
	light.diffuseLightColor = diffuseColor;
	light.lightType = static_cast<int>(Light_Type::Cone);
	light.lightRadius = radius;
	light.coneDir = coneDir; // Stock GLSL receives l.vec2 verbatim.
	light.coneAngle = coneAngle;
	light.coneInnerAngle = coneInnerAngle;
	light.dualCone = dualCone ? 1 : 0;
	drawVolume(list, descriptors, upload, target, lightMatrices, light, nearPlane, openGlClipDepth,
		_conePipeline.Get(), _sphere);
}

void DeferredPointPass::drawRayTracedCone(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
	FrameUpload& upload, const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
	const vec3d& diffuseColor, float radius, const vec3d& coneDir, float coneAngle, float coneInnerAngle,
	bool dualCone, float nearPlane, bool openGlClipDepth, const SceneTargets::SampledColor& visibility)
{
	if (!std::isfinite(coneDir.xyz.x) || !std::isfinite(coneDir.xyz.y) || !std::isfinite(coneDir.xyz.z) ||
		!std::isfinite(coneAngle) || !std::isfinite(coneInnerAngle)) {
		throw std::invalid_argument("Invalid D3D12 deferred cone light direction or angle");
	}
	if (!_rayLocalLayout) {
		_rayLocalLayout = std::make_unique<ShaderLayout>(_device.Get(), LocalRayLayout, std::size(LocalRayLayout));
	}
	if (!_rayConePipeline) {
		_rayConePipeline = makePipeline(*_device.Get(), *_rayLocalLayout, StockShader::DeferredConeRayVisibility,
			"Create private D3D12 cone ray visibility receiver");
	}
	deferred_light_data light{};
	light.diffuseLightColor = diffuseColor;
	light.lightType = static_cast<int>(Light_Type::Cone);
	light.lightRadius = radius;
	light.coneDir = coneDir;
	light.coneAngle = coneAngle;
	light.coneInnerAngle = coneInnerAngle;
	light.dualCone = dualCone ? 1 : 0;
	light.enable_shadows = 1;
	drawVolume(list, descriptors, upload, target, lightMatrices, light, nearPlane, openGlClipDepth,
		_rayConePipeline.Get(), _sphere, &visibility);
}

void DeferredPointPass::drawTube(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
	const vec3d& diffuseColor, float radius, float sourceRadius, float segmentLength, float nearPlane, bool openGlClipDepth)
{
	const auto extendedLength = segmentLength + 2.0f * radius;
	if (!std::isfinite(sourceRadius) || sourceRadius < 0 || !std::isfinite(extendedLength) || segmentLength < 0) {
		throw std::invalid_argument("Invalid D3D12 deferred tube light source radius or length");
	}
	deferred_light_data light{};
	light.diffuseLightColor = diffuseColor;
	light.lightType = static_cast<int>(Light_Type::Tube);
	light.lightRadius = radius;
	light.sourceRadius = sourceRadius;
	light.scale.xyz.z = extendedLength;
	drawVolume(list, descriptors, upload, target, lightMatrices, light, nearPlane, openGlClipDepth,
		_tubePipeline.Get(), _cylinder);
}

void DeferredPointPass::drawRayTracedTube(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
	FrameUpload& upload, const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
	const vec3d& diffuseColor, float radius, float sourceRadius, float segmentLength, float nearPlane,
	bool openGlClipDepth, const SceneTargets::SampledColor& visibility)
{
	const auto extendedLength = segmentLength + 2.0f * radius;
	if (!std::isfinite(sourceRadius) || sourceRadius < 0 || !std::isfinite(extendedLength) || segmentLength < 0) {
		throw std::invalid_argument("Invalid D3D12 deferred tube light source radius or length");
	}
	if (!_rayLocalLayout) {
		_rayLocalLayout = std::make_unique<ShaderLayout>(_device.Get(), LocalRayLayout, std::size(LocalRayLayout));
	}
	if (!_rayTubePipeline) {
		_rayTubePipeline = makePipeline(*_device.Get(), *_rayLocalLayout, StockShader::DeferredTubeRayVisibility,
			"Create private D3D12 tube ray visibility receiver");
	}
	deferred_light_data light{};
	light.diffuseLightColor = diffuseColor;
	light.lightType = static_cast<int>(Light_Type::Tube);
	light.lightRadius = radius;
	light.sourceRadius = sourceRadius;
	light.scale.xyz.z = extendedLength;
	light.enable_shadows = 1;
	drawVolume(list, descriptors, upload, target, lightMatrices, light, nearPlane, openGlClipDepth,
		_rayTubePipeline.Get(), _cylinder, &visibility);
}

void DeferredPointPass::drawVolume(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const SceneTargets::DeferredLightingViews& target, const matrix_uniforms& lightMatrices,
	deferred_light_data light, float nearPlane, bool openGlClipDepth,
	ID3D12PipelineState* pipeline, const VolumeMesh& mesh, const SceneTargets::SampledColor* visibility)
{
	const auto& diffuseColor = light.diffuseLightColor;
	const auto radius = light.lightRadius;
	const auto finiteMatrix = [](const matrix4& matrix) {
		return std::all_of(std::begin(matrix.a1d), std::end(matrix.a1d), [](float v) { return std::isfinite(v); });
	};
	if (!list || !target.composite || !target.output.ptr || !target.width || !target.height ||
		!std::isfinite(nearPlane) || nearPlane <= 0 || !std::isfinite(radius * 1.05f) || radius <= 0 ||
		!std::isfinite(diffuseColor.xyz.x) ||
		!std::isfinite(diffuseColor.xyz.y) || !std::isfinite(diffuseColor.xyz.z) ||
		!finiteMatrix(lightMatrices.modelViewMatrix) || !finiteMatrix(lightMatrices.projMatrix)) {
		throw std::invalid_argument("Invalid D3D12 deferred light volume inputs");
	}
	const auto matchesTarget = [&target](ID3D12Resource* image, DXGI_FORMAT format) {
		if (!image) {
			return false;
		}
		const auto desc = image->GetDesc();
		return desc.Width == target.width && desc.Height == target.height && desc.Format == format &&
			desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize == 1 &&
			desc.MipLevels == 1 && desc.SampleDesc.Count == 1;
	};
	if (!matchesTarget(target.composite, SceneTargets::colorFormat(SceneTargets::Color::Composite))) {
		throw std::invalid_argument("D3D12 deferred light volume requires the stock non-MSAA composite");
	}
	for (const auto kind : Inputs) {
		const auto& input = target.colors[static_cast<UINT>(kind)];
		const auto format = SceneTargets::colorFormat(kind);
		if (!matchesTarget(input.image, format) || input.image == target.composite || input.view.Format != format ||
			input.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
			input.view.Texture2D.MostDetailedMip || input.view.Texture2D.MipLevels != 1) {
			throw std::invalid_argument("D3D12 deferred light volume requires independent stock G-buffer inputs");
		}
	}

	light.scale.xyz.x = light.scale.xyz.y = radius * 1.05f;
	if (light.lightType != static_cast<int>(Light_Type::Tube)) {
		light.scale.xyz.z = light.scale.xyz.x;
	}
	matrix_uniforms matrices = lightMatrices;
	if (openGlClipDepth) {
		for (std::size_t column = 0; column < 4; ++column) {
			auto* row = matrices.projMatrix.a1d + column * 4;
			row[2] = (row[2] + row[3]) * 0.5f;
		}
	}
	deferred_global_data global{};
	global.invScreenWidth = 1.0f / target.width;
	global.invScreenHeight = 1.0f / target.height;
	global.nearPlane = nearPlane;
	const auto& layout = visibility ? *_rayLocalLayout : _layout;
	const auto tables = layout.reserve(descriptors);
	const auto slot = [&](D3D12_DESCRIPTOR_RANGE_TYPE kind, UINT space, UINT reg) {
		return layout.cpuSlot(tables, kind, space, reg);
	};
	if (visibility) {
		const auto& view = visibility->view;
		if (!matchesTarget(visibility->image, DXGI_FORMAT_R32_FLOAT) || visibility->image == target.composite ||
			view.Format != DXGI_FORMAT_R32_FLOAT || view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
			view.Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING ||
			view.Texture2D.MostDetailedMip || view.Texture2D.MipLevels != 1 || view.Texture2D.PlaneSlice ||
			view.Texture2D.ResourceMinLODClamp != 0) {
			throw std::invalid_argument("DX12 local ray shadows need a matching single-layer R32_FLOAT visibility image");
		}
		Microsoft::WRL::ComPtr<IUnknown> sourceDevice, drawDevice;
		check(visibility->image->GetDevice(IID_PPV_ARGS(&sourceDevice)), "Identify DX12 local ray visibility device");
		check(_device->QueryInterface(IID_PPV_ARGS(&drawDevice)), "Identify DX12 local light receiver device");
		if (sourceDevice.Get() != drawDevice.Get()) {
			throw std::invalid_argument("DX12 local ray visibility belongs to a different device");
		}
		upload.retain(visibility->image);
		upload.retain(pipeline);
		upload.retain(layout.signature());
		_device->CreateShaderResourceView(visibility->image, &view, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 64));
	}
	bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 0), &light, sizeof(light));
	bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 1), &global, sizeof(global));
	bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 1), &matrices, sizeof(matrices));
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxAnisotropy = 1;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	for (UINT i = 0; i < std::size(Inputs); ++i) {
		const auto& input = target.colors[static_cast<UINT>(Inputs[i])];
		upload.retain(input.image);
		_device->CreateShaderResourceView(input.image, &input.view, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32 + i));
		_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32 + i));
	}
	upload.retain(target.composite);
	const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(target.width), static_cast<float>(target.height), 0, 1};
	const D3D12_RECT rect{0, 0, static_cast<LONG>(target.width), static_cast<LONG>(target.height)};
	layout.apply(list, descriptors, tables);
	list->OMSetRenderTargets(1, &target.output, FALSE, nullptr);
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &rect);
	list->SetPipelineState(pipeline);
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	const auto vertices = _geometry.bind(mesh.vertexBuffer, list, upload);
	const auto indices = _geometry.bind(mesh.indexBuffer, list, upload);
	const D3D12_VERTEX_BUFFER_VIEW vb{vertices.address, static_cast<UINT>(vertices.bytes), 3 * sizeof(float)};
	const D3D12_INDEX_BUFFER_VIEW ib{indices.address, static_cast<UINT>(indices.bytes), DXGI_FORMAT_R16_UINT};
	list->IASetVertexBuffers(0, 1, &vb);
	list->IASetIndexBuffer(&ib);
	list->DrawIndexedInstanced(mesh.indexCount, 1, 0, 0, 0);
}

} // namespace graphics::directx12
