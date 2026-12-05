#include "engine_volumetrics.h"

#include "fullscreen_pass.h"
#include "graphics/2d.h"
#include "graphics/matrix.h"
#include "graphics/util/uniform_structs.h"
#include "lighting/lighting.h"
#include "nebula/volumetrics.h"
#include "render/3d.h"

#include <algorithm>
#include <cmath>

extern SCP_vector<light> Lights;

namespace graphics::directx12 {
namespace {
constexpr ShaderLayout::Register Layout[]{
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 2},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 2},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 128, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 128, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 160, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 160, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 192, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 192, 1},
};
using FogData = generic_data::volumetric_fog_data;
static_assert(sizeof(FogData) == 288 && offsetof(FogData, stepsize) == 172 &&
	offsetof(FogData, directionalLightSampleSteps) == 252 && offsetof(FogData, fov) == 276);

bool positive(float v) { return std::isfinite(v) && v > 0.0f; }

bool validVolume(const SceneTargets::SampledColor& volume)
{
	if (!volume.image || volume.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE3D ||
		volume.view.Format != DXGI_FORMAT_R8G8B8A8_UNORM || volume.view.Texture3D.MostDetailedMip != 0 ||
		volume.view.Texture3D.MipLevels != 1) {
		return false;
	}
	const auto desc = volume.image->GetDesc();
	return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && desc.SampleDesc.Count == 1 &&
		desc.Width && desc.Height && desc.DepthOrArraySize && desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
}
}

EngineVolumetrics::EngineVolumetrics(ID3D12Device* device)
	: _device(device), _layout(device, Layout, std::size(Layout))
{
}

ID3D12PipelineState* EngineVolumetrics::pipeline(bool smoothEdges, bool noise)
{
	const unsigned variant = (smoothEdges ? 1u : 0u) | (noise ? 2u : 0u);
	auto& state = _pipelines.at(variant);
	if (state) {
		return state.Get();
	}
	constexpr std::array variants{StockShader::VolumetricPlain, StockShader::VolumetricEdge,
		StockShader::VolumetricNoise, StockShader::VolumetricEdgeNoise};
	const auto pair = embeddedStockShader(variants[variant]);
	if (!pair) {
		throw std::logic_error("D3D12 volumetrics needs its audited stock shader variant");
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = _layout.signature();
	pso.VS = pair.vertex;
	pso.PS = pair.pixel;
	pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pso.RasterizerState.DepthClipEnable = TRUE;
	pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	pso.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
	pso.DepthStencilState.BackFace = pso.DepthStencilState.FrontFace;
	auto& blend = pso.BlendState.RenderTarget[0];
	blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
	blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
	blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blend.LogicOp = D3D12_LOGIC_OP_NOOP;
	blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pso.SampleMask = UINT_MAX;
	pso.SampleDesc.Count = 1;
	pso.NumRenderTargets = 1;
	pso.RTVFormats[0] = SceneTargets::colorFormat(SceneTargets::Color::Scene);
	check(_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(state.GetAddressOf())),
		"Create native stock D3D12 volumetric fog pipeline");
	return state.Get();
}

FogData EngineVolumetrics::stockData(const volumetric_nebula& nebula)
{
	FogData data{};
	// The shared camera is still set here. Invert it without altering the
	// projection for other consumers or replacing the stock ray convention.
	if (!vm_inverse_matrix4(&data.p_inv, &gr_projection_matrix) ||
		!vm_inverse_matrix4(&data.v_inv, &gr_view_matrix)) {
		throw std::logic_error("D3D12 volumetric nebula needs invertible view and projection matrices");
	}
	data.cameraPos = Eye_position;
	data.zNear = Min_draw_distance;
	data.zFar = Max_draw_distance;
	for (const auto& light : Lights) {
		if (light.type == Light_Type::Directional) {
			data.globalLightDirection = light.vec;
			data.globalLightDiffuse.xyz.x = light.r * light.intensity;
			data.globalLightDiffuse.xyz.y = light.g * light.intensity;
			data.globalLightDiffuse.xyz.z = light.b * light.intensity;
			break;
		}
	}
	data.nebPos = nebula.getPos();
	data.nebSize = nebula.getSize();
	data.stepsize = nebula.getStepsize();
	data.opacitydistance = nebula.getOpacityDistance();
	data.alphalimit = nebula.getAlphaLim();
	std::tie(data.nebColor[0], data.nebColor[1], data.nebColor[2]) = nebula.getNebulaColor();
	data.udfScale = nebula.getUDFScale();
	data.emissiveSpreadFactor = nebula.getEmissiveSpread();
	data.emissiveIntensity = nebula.getEmissiveIntensity();
	data.emissiveFalloff = nebula.getEmissiveFalloff();
	data.henyeyGreensteinCoeff = nebula.getHenyeyGreensteinCoeff();
	data.directionalLightSampleSteps = nebula.getGlobalLightSteps();
	data.directionalLightStepSize = nebula.getGlobalLightStepsize();
	std::tie(data.noiseColor[0], data.noiseColor[1], data.noiseColor[2]) = nebula.getNoiseColor();
	data.noiseColorScale1 = std::get<0>(nebula.getNoiseColorScale());
	data.noiseColorScale2 = std::get<1>(nebula.getNoiseColorScale());
	data.noiseColorIntensity = nebula.getNoiseColorIntensity();
	data.aspect = gr_screen.clip_aspect;
	data.fov = g3_get_hfov(Proj_fov);
	return data;
}

void EngineVolumetrics::draw(const SwapChain::Recording& frame, FrameUpload& upload, FrameDescriptors& descriptors,
	const SceneTargets::VolumetricViews& target, const SceneTargets::SampledColor& volume,
	const SceneTargets::SampledColor* noise, bool smoothEdges, const FogData& data, const FullscreenPass& copy)
{
	if (!frame.commands || !target.output.ptr || !target.width || !target.height || !target.composite.image ||
		!target.emissive.image || !target.depth.image || !validVolume(volume) || (noise && !validVolume(*noise)) ||
		!positive(data.zNear) || !positive(data.zFar) || data.zNear >= data.zFar ||
		!positive(data.nebSize.xyz.x) || !positive(data.nebSize.xyz.y) || !positive(data.nebSize.xyz.z) ||
		!positive(data.stepsize) || !positive(data.opacitydistance) || !positive(data.alphalimit) ||
		data.alphalimit > 1 || !positive(data.fov) || !positive(data.aspect) ||
		(noise && (!positive(data.noiseColorScale1) || !positive(data.noiseColorScale2)))) {
		throw std::invalid_argument("D3D12 stock volumetric fog needs valid 3D textures and scene parameters");
	}
	UINT levels = 1;
	for (auto size = std::max(target.width, target.height); size > 1; size >>= 1) {
		++levels;
	}
	const auto format = SceneTargets::colorFormat(SceneTargets::Color::Scene);
	if (!_emissive || _emissive->resource()->GetDesc().Width != target.width ||
		_emissive->resource()->GetDesc().Height != target.height) {
		_emissive = std::make_unique<TextureUpload>(_device.Get(), target.width, target.height,
			1, static_cast<UINT16>(levels), format, true);
	}
	auto* pso = pipeline(smoothEdges, noise != nullptr);
	auto* list = frame.commands;
	const auto emissive = _emissive->beginRendering(list, upload);
	try {
		copy.draw(list, descriptors, upload, {_emissive->resource(), emissive, target.width, target.height},
			{target.emissive.image, target.emissive.view});
	} catch (...) {
		_emissive->endRendering(list);
		throw;
	}
	_emissive->endRendering(list);
	_emissive->generateMips(list, descriptors, upload, copy, 0);
	D3D12_SHADER_RESOURCE_VIEW_DESC mipChain{};
	mipChain.Format = format;
	mipChain.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	mipChain.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	mipChain.Texture2D.MipLevels = levels;
	const auto tables = _layout.reserve(descriptors);
	const auto slot = [&](D3D12_DESCRIPTOR_RANGE_TYPE kind, UINT reg) {
		return _layout.cpuSlot(tables, kind, 1, reg);
	};
	const auto bind = [&](UINT reg, const SceneTargets::SampledColor& source) {
		_device->CreateShaderResourceView(source.image, &source.view, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, reg));
	};
	bind(32, target.composite);
	bind(33, {_emissive->resource(), mipChain});
	bind(128, target.depth);
	bind(160, volume);
	bind(192, noise ? *noise : SceneTargets::SampledColor{nullptr, volume.view});
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.MaxAnisotropy = 1;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	for (const auto reg : {32u, 33u, 160u, 192u}) {
		// The stock post mip sampler limits explicit LOD to the first 4.
		sampler.MaxLOD = reg == 33u ? 4.0f : 0.0f;
		_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, reg));
	}
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 128));
	const auto constants = upload.uploadConstants(&data, sizeof(data));
	const D3D12_CONSTANT_BUFFER_VIEW_DESC view{constants.gpu, static_cast<UINT>(constants.size)};
	_device->CreateConstantBufferView(&view, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0));
	upload.retain(volume.image);
	if (noise) {
		upload.retain(noise->image);
	}
	_layout.apply(list, descriptors, tables);
	list->SetPipelineState(pso);
	list->OMSetRenderTargets(1, &target.output, FALSE, nullptr);
	const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(target.width), static_cast<float>(target.height), 0, 1};
	const D3D12_RECT scissor{0, 0, static_cast<LONG>(target.width), static_cast<LONG>(target.height)};
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &scissor);
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->DrawInstanced(3, 1, 0, 0);
}

}
