#include "deferred_directional_pass.h"

#include "frame_upload.h"
#include "graphics/util/uniform_structs.h"
#include "math/vecmat.h"
#include "shader_pack.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace graphics::directx12 {
namespace {

constexpr ShaderLayout::Register Layout[] = {
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 0, 2},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 4},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 4},
};

constexpr ShaderLayout::Register ShadowLayout[]{
	Layout[0], Layout[1], Layout[2],
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 6, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, 64, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 0, 64, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, 224, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 0, 224, 1},
};
constexpr ShaderLayout::Register RayLayout[]{
	Layout[0], Layout[1], Layout[2],
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 64, 1},
};

using Cascades = DeferredDirectionalShadow::CascadeConstants;
static_assert(sizeof(Cascades) == 720 && offsetof(Cascades, projections) == 112 &&
	offsetof(Cascades, distances) == 624 && offsetof(Cascades, smoothness) == 656 && offsetof(Cascades, penumbra) == 688);

// Stock deferred order, not the MRT write order.
constexpr SceneTargets::Color Inputs[] = {
	SceneTargets::Color::Scene, SceneTargets::Color::Normal, SceneTargets::Color::Position, SceneTargets::Color::Specular,
};

static_assert(sizeof(deferred_light_data) == 80 && offsetof(deferred_light_data, diffuseLightColor) == 0 &&
	offsetof(deferred_light_data, lightDir) == 16);
static_assert(sizeof(deferred_global_data) == 112 && offsetof(deferred_global_data, invScreenWidth) == 64 &&
	offsetof(deferred_global_data, invScreenHeight) == 68 && offsetof(deferred_global_data, nearPlane) == 72);

void bindConstants(ID3D12Device* device, FrameUpload& upload, D3D12_CPU_DESCRIPTOR_HANDLE slot,
	const void* data, UINT size)
{
	const auto block = upload.uploadConstants(data, size);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{block.gpu, static_cast<UINT>(block.size)};
	device->CreateConstantBufferView(&cbv, slot);
}

Microsoft::WRL::ComPtr<ID3D12PipelineState> createDirectional(ID3D12Device* device, const ShaderLayout& layout,
	StockShader kind)
{
	const auto shader = embeddedStockShader(kind);
	if (!shader) {
		throw std::runtime_error("D3D12 deferred directional requires its audited stock shader");
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = layout.signature();
	pso.VS = shader.vertex;
	pso.PS = shader.pixel;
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
	Microsoft::WRL::ComPtr<ID3D12PipelineState> result;
	check(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(result.GetAddressOf())),
		"Create stock D3D12 deferred directional pipeline");
	return result;
}

bool finiteMatrix(const matrix4& value)
{
	return std::all_of(std::begin(value.a1d), std::end(value.a1d), [](float n) { return std::isfinite(n); });
}

void validateShadow(const DeferredDirectionalShadow& shadow, ID3D12Resource* destination)
{
	const auto& sample = shadow.depth;
	const auto& view = sample.view.Texture2DArray;
	const auto& args = shadow.cascades;
	const auto offset = args.common.cascade_offset;
	const auto count = args.common.cascade_count;
	if (!sample.image || sample.image == destination || sample.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DARRAY ||
		sample.view.Format != ShadowCascades::SampleFormat || view.FirstArraySlice || view.MostDetailedMip ||
		view.MipLevels != 1 || view.PlaneSlice || !view.ArraySize || view.ArraySize > DeferredDirectionalShadow::MaxCascades ||
		offset < 0 || count < 0 || offset > static_cast<int>(view.ArraySize) ||
		count > static_cast<int>(view.ArraySize) - offset || !finiteMatrix(args.common.shadow_mv_matrix) ||
		!finiteMatrix(shadow.inverseView)) {
		throw std::invalid_argument("Invalid native stock cascade shadow input");
	}
	const auto desc = sample.image->GetDesc();
	if (desc.Format != DXGI_FORMAT_R32_TYPELESS || desc.DepthOrArraySize != view.ArraySize ||
		desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width != desc.Height || !desc.Width ||
		desc.MipLevels != 1 || desc.SampleDesc.Count != 1 || !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
		throw std::invalid_argument("Native cascade shadow must use a D32 depth array");
	}
	float previous = 0;
	for (int i = offset; i < offset + count; ++i) {
		const auto distance = args.distances[i];
		if (!finiteMatrix(args.projections[i]) || !std::isfinite(distance) || distance <= previous ||
			!std::isfinite(args.smoothness[i]) || args.smoothness[i] < 0 || !std::isfinite(args.penumbra[i])) {
			throw std::invalid_argument("Invalid selected native shadow cascade or filter");
		}
		previous = distance;
	}
}

} // namespace

std::size_t DeferredDirectionalShadow::stockParameterBytes(UINT layers)
{
	if (!layers || layers > MaxCascades) {
		throw std::invalid_argument("D3D12 shadow receiver supports 1 to 8 audited cascades");
	}
	return sizeof(graphics::shadow_cascade_static_data) + layers * sizeof(matrix4) + 3 * ((layers + 3u) & ~3u) * sizeof(float);
}

DeferredDirectionalShadow DeferredDirectionalShadow::fromStock(const ShadowCascades::SampledDepth& depth,
	const matrix4& inverseView, const void* constants, std::size_t bytes, bool openGLClip)
{
	const auto layers = depth.view.Texture2DArray.ArraySize;
	if (depth.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DARRAY || !constants ||
		bytes != stockParameterBytes(layers)) {
		throw std::invalid_argument("Stock cascade payload does not match D3D12 depth layers");
	}
	DeferredDirectionalShadow result{depth, inverseView, {}};
	auto* reader = static_cast<const std::uint8_t*>(constants);
	std::memcpy(&result.cascades.common, reader, sizeof(result.cascades.common));
	reader += sizeof(result.cascades.common);
	std::memcpy(result.cascades.projections, reader, layers * sizeof(matrix4));
	reader += layers * sizeof(matrix4);
	for (float* field : {result.cascades.distances, result.cascades.smoothness, result.cascades.penumbra}) {
		std::memcpy(field, reader, layers * sizeof(float));
		reader += ((layers + 3u) & ~3u) * sizeof(float);
	}
	if (openGLClip) {
		for (UINT i = 0; i < layers; ++i) {
			for (std::size_t c = 0; c < 4; ++c) {
				auto* row = result.cascades.projections[i].a1d + c * 4;
				row[2] = 0.5f * (row[2] + row[3]);
			}
		}
	}
	validateShadow(result, nullptr);
	return result;
}

DeferredDirectionalPass::DeferredDirectionalPass(ID3D12Device* device)
	: _device(device), _layout(device, Layout, std::size(Layout))
{
	requireStockShaderSupport(device);
	_pipeline = createDirectional(device, _layout, StockShader::DeferredDirectional);
}

void DeferredDirectionalPass::draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const SceneTargets::DeferredLightingViews& target, const vec3d& diffuseRgb,
	const vec3d& viewDirectionToLight, float nearPlane, const DeferredDirectionalShadow* shadow) const
{
	drawInternal(list, descriptors, upload, target, diffuseRgb, viewDirectionToLight, nearPlane, shadow, nullptr);
}

void DeferredDirectionalPass::drawRayTraced(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
	FrameUpload& upload, const SceneTargets::DeferredLightingViews& target, const vec3d& diffuseRgb,
	const vec3d& viewDirectionToLight, float nearPlane, const SceneTargets::SampledColor& visibility) const
{
	drawInternal(list, descriptors, upload, target, diffuseRgb, viewDirectionToLight, nearPlane, nullptr, &visibility);
}

void DeferredDirectionalPass::drawInternal(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
	FrameUpload& upload, const SceneTargets::DeferredLightingViews& target, const vec3d& diffuseRgb,
	const vec3d& viewDirectionToLight, float nearPlane, const DeferredDirectionalShadow* shadow,
	const SceneTargets::SampledColor* visibility) const
{
	const auto squaredLength = vm_vec_mag_squared(&viewDirectionToLight);
	if (!list || !target.composite || !target.output.ptr || !target.width || !target.height ||
		!std::isfinite(nearPlane) || nearPlane <= 0 ||
		!std::isfinite(diffuseRgb.xyz.x) || !std::isfinite(diffuseRgb.xyz.y) || !std::isfinite(diffuseRgb.xyz.z) ||
		!std::isfinite(squaredLength) || squaredLength < 1e-12f) {
		throw std::invalid_argument("Invalid D3D12 deferred directional inputs");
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
		throw std::invalid_argument("D3D12 deferred directional requires the stock non-MSAA composite");
	}
	for (const auto kind : Inputs) {
		const auto& input = target.colors[static_cast<UINT>(kind)];
		const auto format = SceneTargets::colorFormat(kind);
		if (!matchesTarget(input.image, format) || input.image == target.composite || input.view.Format != format ||
			input.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
			input.view.Texture2D.MostDetailedMip || input.view.Texture2D.MipLevels != 1) {
			throw std::invalid_argument("D3D12 deferred directional requires independent stock G-buffer inputs");
		}
	}

	deferred_light_data light{};
	light.diffuseLightColor = diffuseRgb;
	light.lightDir = viewDirectionToLight;
	deferred_global_data global{};
	global.invScreenWidth = 1.0f / target.width;
	global.invScreenHeight = 1.0f / target.height;
	global.nearPlane = nearPlane;
	if (shadow) {
		validateShadow(*shadow, target.composite);
		if (!_shadowPipeline) {
			auto layout = std::make_unique<ShaderLayout>(_device.Get(), ShadowLayout, std::size(ShadowLayout));
			_shadowPipeline = createDirectional(_device.Get(), *layout, StockShader::DeferredDirectionalCsm);
			_shadowLayout = std::move(layout);
		}
		light.enable_shadows = 1;
		global.inv_view_matrix = shadow->inverseView;
	}
	if (visibility) {
		const auto& view = visibility->view;
		if (!matchesTarget(visibility->image, DXGI_FORMAT_R32_FLOAT) || visibility->image == target.composite ||
			view.Format != DXGI_FORMAT_R32_FLOAT || view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
			view.Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING ||
			view.Texture2D.MostDetailedMip || view.Texture2D.MipLevels != 1 || view.Texture2D.PlaneSlice ||
			view.Texture2D.ResourceMinLODClamp != 0) {
			throw std::invalid_argument("D3D12 directional ray shadow requires same-size single-layer R32_FLOAT visibility");
		}
		Microsoft::WRL::ComPtr<IUnknown> sourceDevice, drawDevice;
		check(visibility->image->GetDevice(IID_PPV_ARGS(&sourceDevice)), "Identify D3D12 ray visibility device");
		check(_device->QueryInterface(IID_PPV_ARGS(&drawDevice)), "Identify D3D12 deferred light device");
		if (sourceDevice.Get() != drawDevice.Get()) {
			throw std::invalid_argument("D3D12 ray visibility belongs to a different device");
		}
		if (!_rayPipeline) {
			auto layout = std::make_unique<ShaderLayout>(_device.Get(), RayLayout, std::size(RayLayout));
			_rayPipeline = createDirectional(_device.Get(), *layout, StockShader::DeferredDirectionalRayVisibility);
			_rayLayout = std::move(layout);
		}
		light.enable_shadows = 1;
	}
	const auto& layout = visibility ? *_rayLayout : (shadow ? *_shadowLayout : _layout);
	const auto tables = layout.reserve(descriptors);
	const auto slot = [&](D3D12_DESCRIPTOR_RANGE_TYPE kind, UINT space, UINT reg) {
		return layout.cpuSlot(tables, kind, space, reg);
	};
	if (shadow) {
		const auto& depth = shadow->depth;
		bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 6),
			&shadow->cascades, sizeof(shadow->cascades));
		upload.retain(depth.image);
		for (const UINT reg : {64u, 224u}) {
			_device->CreateShaderResourceView(depth.image, &depth.view, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, reg));
			const auto sampler = reg == 64 ? ShadowCascades::comparisonSampler() : ShadowCascades::rawSampler();
			_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 0, reg));
		}
	}
	if (visibility) {
		upload.retain(visibility->image);
		upload.retain(_rayPipeline.Get());
		upload.retain(layout.signature());
		_device->CreateShaderResourceView(visibility->image, &visibility->view,
			slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 64));
	}
	bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 0), &light, sizeof(light));
	bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 1), &global, sizeof(global));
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
	list->SetPipelineState(visibility ? _rayPipeline.Get() : (shadow ? _shadowPipeline.Get() : _pipeline.Get()));
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->DrawInstanced(3, 1, 0, 0);
}

} // namespace graphics::directx12
