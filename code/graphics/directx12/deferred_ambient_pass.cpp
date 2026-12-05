#include "deferred_ambient_pass.h"

#include "frame_upload.h"
#include "graphics/util/uniform_structs.h"
#include "shader_pack.h"

#include <cmath>
#include <vector>

namespace graphics::directx12 {
namespace {

constexpr ShaderLayout::Register Layout[] = {
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 0, 2},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 3},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 3},
};

constexpr ShaderLayout::Register EnvironmentLayout[] = {
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 0, 2},
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 1, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 4},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 4},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, 96, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, 128, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 0, 96, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 0, 128, 1},
};

constexpr ShaderLayout::Register AmbientAoInput{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 64, 1};

// Stock deferred order, not the MRT write order.
constexpr SceneTargets::Color Inputs[] = {
	SceneTargets::Color::Scene, SceneTargets::Color::Normal, SceneTargets::Color::Position, SceneTargets::Color::Specular,
};

static_assert(sizeof(matrix_uniforms) == 128 && offsetof(matrix_uniforms, modelViewMatrix) == 0);
static_assert(sizeof(deferred_light_data) == 80 && offsetof(deferred_light_data, diffuseLightColor) == 0);
static_assert(sizeof(deferred_global_data) == 112 && offsetof(deferred_global_data, invScreenWidth) == 64 &&
	offsetof(deferred_global_data, invScreenHeight) == 68 && offsetof(deferred_global_data, nearPlane) == 72);

void bindConstants(ID3D12Device* device, FrameUpload& upload, D3D12_CPU_DESCRIPTOR_HANDLE slot,
	const void* data, UINT size)
{
	const auto block = upload.uploadConstants(data, size);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{block.gpu, static_cast<UINT>(block.size)};
	device->CreateConstantBufferView(&cbv, slot);
}

Microsoft::WRL::ComPtr<ID3D12PipelineState> makeAmbientPipeline(ID3D12Device& device, const ShaderLayout& layout,
	StockShader kind)
{
	const auto shader = embeddedStockShader(kind);
	if (!shader) {
		throw std::runtime_error("D3D12 deferred ambient requires its audited stock shader");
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
	check(device.CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(result.GetAddressOf())),
		"Create stock D3D12 deferred ambient pipeline");
	return result;
}

} // namespace

DeferredAmbientPass::DeferredAmbientPass(ID3D12Device* device, bool environment)
	: _device(device), _environment(environment), _layout(device, environment ? EnvironmentLayout : Layout,
		environment ? std::size(EnvironmentLayout) : std::size(Layout))
{
	requireStockShaderSupport(device);
	_pipeline = makeAmbientPipeline(*_device.Get(), _layout, _environment ?
		StockShader::DeferredAmbientEnvironment : StockShader::DeferredAmbient);
}

void DeferredAmbientPass::draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const SceneTargets::DeferredLightingViews& target, const vec3d& ambientRgb, float nearPlane,
	const DeferredEnvironment* environment, const SceneTargets::SampledColor* rayAo) const
{
	if (!list || _environment != static_cast<bool>(environment) || !target.composite || !target.output.ptr || !target.width || !target.height ||
		!std::isfinite(nearPlane) || nearPlane <= 0 ||
		!std::isfinite(ambientRgb.xyz.x) || !std::isfinite(ambientRgb.xyz.y) || !std::isfinite(ambientRgb.xyz.z)) {
		throw std::invalid_argument("Invalid D3D12 deferred ambient inputs");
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
		throw std::invalid_argument("D3D12 deferred ambient requires the stock non-MSAA composite");
	}
	const auto inputCount = _environment ? std::size(Inputs) : std::size(Inputs) - 1;
	for (UINT i = 0; i < inputCount; ++i) {
		const auto kind = Inputs[i];
		const auto& input = target.colors[static_cast<UINT>(kind)];
		const auto format = SceneTargets::colorFormat(kind);
		if (!matchesTarget(input.image, format) || input.image == target.composite || input.view.Format != format ||
			input.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
			input.view.Texture2D.MostDetailedMip || input.view.Texture2D.MipLevels != 1) {
			throw std::invalid_argument("D3D12 deferred ambient requires independent stock G-buffer inputs");
		}
	}

	deferred_light_data light{};
	light.diffuseLightColor = ambientRgb;
	deferred_global_data global{};
	global.invScreenWidth = 1.0f / target.width;
	global.invScreenHeight = 1.0f / target.height;
	global.nearPlane = nearPlane;
	if (rayAo) {
		const auto& view = rayAo->view;
		if (!matchesTarget(rayAo->image, DXGI_FORMAT_R32_FLOAT) || rayAo->image == target.composite ||
			view.Format != DXGI_FORMAT_R32_FLOAT || view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
			view.Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING ||
			view.Texture2D.MostDetailedMip || view.Texture2D.MipLevels != 1 || view.Texture2D.PlaneSlice ||
			view.Texture2D.ResourceMinLODClamp != 0) {
			throw std::invalid_argument("DX12 ambient occlusion needs a matching single-layer R32_FLOAT image");
		}
		Microsoft::WRL::ComPtr<IUnknown> sourceDevice, drawDevice;
		check(rayAo->image->GetDevice(IID_PPV_ARGS(&sourceDevice)), "Identify DX12 ray AO device");
		check(_device->QueryInterface(IID_PPV_ARGS(&drawDevice)), "Identify DX12 ambient receiver device");
		if (sourceDevice.Get() != drawDevice.Get()) {
			throw std::invalid_argument("DX12 ray AO belongs to a different device");
		}
		if (!_aoPipeline) {
			std::vector<ShaderLayout::Register> registers;
			if (_environment) {
				registers.assign(std::begin(EnvironmentLayout), std::end(EnvironmentLayout));
			} else {
				registers.assign(std::begin(Layout), std::end(Layout));
			}
			registers.push_back(AmbientAoInput);
			auto layout = std::make_unique<ShaderLayout>(_device.Get(), registers.data(), registers.size());
			_aoPipeline = makeAmbientPipeline(*_device.Get(), *layout, _environment ?
				StockShader::DeferredAmbientEnvironmentRayAo : StockShader::DeferredAmbientRayAo);
			_aoLayout = std::move(layout);
		}
	}
	const auto& layout = rayAo ? *_aoLayout : _layout;
	const auto tables = layout.reserve(descriptors);
	const auto slot = [&](D3D12_DESCRIPTOR_RANGE_TYPE kind, UINT space, UINT reg) {
		return layout.cpuSlot(tables, kind, space, reg);
	};
	if (rayAo) {
		upload.retain(rayAo->image);
		upload.retain(_aoPipeline.Get());
		upload.retain(layout.signature());
		_device->CreateShaderResourceView(rayAo->image, &rayAo->view, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 64));
	}
	bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 0), &light, sizeof(light));
	bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 1), &global, sizeof(global));
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxAnisotropy = 1;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	for (UINT i = 0; i < inputCount; ++i) {
		const auto& input = target.colors[static_cast<UINT>(Inputs[i])];
		upload.retain(input.image);
		_device->CreateShaderResourceView(input.image, &input.view, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32 + i));
		_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32 + i));
	}
	if (environment) {
		const matrix_uniforms matrices{environment->textureMatrix, {}};
		bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 1), &matrices, sizeof(matrices));
		auto bindCube = [&](const auto& cube, UINT reg) {
			if (!cube.image || cube.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURECUBE ||
				cube.image->GetDesc().DepthOrArraySize != 6 || cube.image == target.composite) {
				throw std::invalid_argument("D3D12 deferred environment requires separate native cube views");
			}
			upload.retain(cube.image);
			_device->CreateShaderResourceView(cube.image, &cube.view, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, reg));
			_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 0, reg));
		};
		bindCube(environment->reflection, 96);
		bindCube(environment->irradiance, 128);
	}
	upload.retain(target.composite);
	const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(target.width), static_cast<float>(target.height), 0, 1};
	const D3D12_RECT rect{0, 0, static_cast<LONG>(target.width), static_cast<LONG>(target.height)};
	layout.apply(list, descriptors, tables);
	list->OMSetRenderTargets(1, &target.output, FALSE, nullptr);
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &rect);
	list->SetPipelineState(rayAo ? _aoPipeline.Get() : _pipeline.Get());
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->DrawInstanced(3, 1, 0, 0);
}

} // namespace graphics::directx12
