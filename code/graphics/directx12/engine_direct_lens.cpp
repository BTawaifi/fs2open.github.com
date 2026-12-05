#include "engine_direct_lens.h"
#include "engine_bitmaps.h"
#include "engine_adaptive_lens_map.h"

#include "bmpman/bmpman.h"
#include "bmpman/bm_internal.h"
#include "graphics/material.h"
#include "graphics/matrix.h"
#include "graphics/shader_types.h"
#include "graphics/uniforms.h"

#include <cmath>

namespace graphics::directx12 {
namespace {

using LensData = generic_data::effect_distort_data;
static_assert(sizeof(LensData) == 736 && offsetof(LensData, warp_anchor) == 16 &&
	offsetof(LensData, warp_misc) == 144 && offsetof(LensData, warp_grid) == 160 &&
	offsetof(LensData, warp_buf_c) == 208 && offsetof(LensData, warp_buf_t) == 720);
static_assert(sizeof(matrix_uniforms) == 128 && offsetof(matrix_uniforms, projMatrix) == 64);

constexpr ShaderLayout::Register Layout[]{
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0, 2},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, 96, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 0, 96, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 160, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 160, 1},
};

constexpr ShaderLayout::Register ResolveLayout[]{
	Layout[0], Layout[1], Layout[2], Layout[3], Layout[4],
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 192, 1},
};

void bindConstants(ID3D12Device* device, FrameUpload& upload, D3D12_CPU_DESCRIPTOR_HANDLE slot,
	const void* data, UINT bytes)
{
	const auto block = upload.uploadConstants(data, bytes);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{block.gpu, static_cast<UINT>(block.size)};
	device->CreateConstantBufferView(&cbv, slot);
}

} // namespace

EngineDirectLens::EngineDirectLens(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps)
	: _device(device), _buffers(buffers), _bitmaps(bitmaps), _layout(device, Layout, std::size(Layout)),
	  _shader(embeddedStockShader(StockShader::AlcubierreDirect))
{
	if (!_shader) {
		throw std::runtime_error("D3D12 direct lens requires its audited production shader pair");
	}
}

ID3D12PipelineState* EngineDirectLens::pipeline(const InputAssembly& input, bool resolve)
{
	auto& pipelines = resolve ? _resolvePipelines : _pipelines;
	if (resolve && !_resolveLayout) {
		_resolveShader = embeddedStockShader(StockShader::AlcubierreLensResolve);
		if (!_resolveShader) {
			throw std::runtime_error("D3D12 adaptive resolve requires its audited production shader pair");
		}
		_resolveLayout = std::make_unique<ShaderLayout>(_device.Get(), ResolveLayout, std::size(ResolveLayout));
	}
	const auto& shader = resolve ? _resolveShader : _shader;
	const auto offset = input.elements.front().AlignedByteOffset;
	if (const auto found = pipelines.find(offset); found != pipelines.end()) {
		return found->second.Get();
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = (resolve ? *_resolveLayout : _layout).signature();
	desc.VS = shader.vertex;
	desc.PS = shader.pixel;
	desc.InputLayout = {input.elements.data(), static_cast<UINT>(input.elements.size())};
	desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	desc.RasterizerState.DepthClipEnable = TRUE;
	desc.DepthStencilState.DepthEnable = TRUE;
	desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
	desc.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
	desc.DepthStencilState.BackFace = desc.DepthStencilState.FrontFace;
	auto& blend = desc.BlendState.RenderTarget[0];
	blend.BlendEnable = TRUE;
	blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_SRC_ALPHA;
	blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
	blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blend.LogicOp = D3D12_LOGIC_OP_NOOP;
	blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	desc.SampleMask = UINT_MAX;
	desc.SampleDesc.Count = 1;
	desc.NumRenderTargets = 1;
	desc.RTVFormats[0] = SceneTargets::colorFormat(SceneTargets::Color::Scene);
	desc.DSVFormat = SceneTargets::DepthFormat;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> result;
	check(_device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(result.GetAddressOf())),
		"Create D3D12 native Alcubierre direct lens pipeline");
	return pipelines.emplace(offset, std::move(result)).first->second.Get();
}

void EngineDirectLens::draw(const SwapChain::Recording& recording, FrameUpload& upload, FrameDescriptors& descriptors,
	const SceneTargets::WritableViews& target, D3D12_RECT scissor, bool openGlClipDepth,
	const SceneTargets::SampledColor& source, distortion_material& material, primitive_type type,
	const vertex_layout& layout, int first, int count, gr_buffer_handle vertices, int environmentBitmap,
	const EngineAdaptiveLensMap* adaptiveMap, const EngineAdaptiveLensMap* entryMap)
{
	const auto* bubble = material.get_warp_bubble();
	const auto& mask = material.get_color_mask();
	const auto pass = material.get_lens_pass();
	if (!bubble || (pass != 0 && pass != 2 && pass != 4) || material.get_thruster_rendering() ||
		material.get_cull_mode() || material.get_depth_mode() != ZBUFFER_TYPE_READ ||
		material.get_fill_mode() != GR_FILL_MODE_SOLID || material.get_depth_bias() != 0 ||
		material.is_stencil_enabled() || material.has_buffer_blend_modes() ||
		material.get_blend_mode() != ALPHA_BLEND_ALPHA_BLEND_ALPHA || !mask.x || !mask.y || !mask.z || !mask.w ||
		type != PRIM_TYPE_TRIS || first < 0 || count != 6 ||
		!std::isfinite(bubble->depth_plane) || bubble->depth_plane <= 0.0f) {
		throw std::invalid_argument("Unsupported material or geometry for D3D12 Alcubierre lens");
	}
	if (!recording.commands || !target.color.ptr || !target.depth.ptr || !target.width || !target.height ||
		!source.image || source.view.Format != SceneTargets::colorFormat(SceneTargets::Color::Scene) ||
		source.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
		source.view.Texture2D.MostDetailedMip != 0 || !source.view.Texture2D.MipLevels ||
		source.image->GetDesc().Width != target.width || source.image->GetDesc().Height != target.height) {
		throw std::invalid_argument("D3D12 Alcubierre lens requires a matching HDR scene source");
	}
	if (scissor.left < 0 || scissor.top < 0 || scissor.right > static_cast<LONG>(target.width) ||
		scissor.bottom > static_cast<LONG>(target.height)) {
		throw std::invalid_argument("D3D12 Alcubierre scissor is outside the HDR scene");
	}
	if (scissor.left >= scissor.right || scissor.top >= scissor.bottom) {
		return;
	}

	const auto input = describeInput(layout, 1u << VATTRIB_TEXCOORD);
	if (input.elements.size() != 1 || input.elements.front().Format != DXGI_FORMAT_R32G32B32A32_FLOAT) {
		throw std::invalid_argument("D3D12 Alcubierre lens requires the stock TEX_COORD4 batch layout");
	}
	const bool resolveRequested = pass == 2 || (pass == 4 && entryMap &&
		entryMap->entryReady(recording, upload, *bubble, target.width, target.height));
	const auto map = resolveRequested && adaptiveMap ? adaptiveMap->sampled(recording, upload, &material) : std::nullopt;
	const auto mapWidth = material.get_lens_map_width();
	const auto mapHeight = material.get_lens_map_height();
	const bool resolve = map && map->image != source.image && mapWidth > 0 && mapHeight > 0 &&
		map->image->GetDesc().Width == static_cast<UINT>(mapWidth) &&
		map->image->GetDesc().Height == static_cast<UINT>(mapHeight);
	// An adaptive request without its required current-recording maps keeps the exact direct trace.
	auto* pso = pipeline(input, resolve);
	const auto& shaderLayout = resolve ? *_resolveLayout : _layout;
	LensData lens{};
	lens.window_width = static_cast<float>(target.width);
	lens.window_height = static_cast<float>(target.height);
	lens.warp_bubble = 1.0f;
	uniforms::convert_warp_bubble(&lens, *bubble, material);
	const TextureUpload* environment = nullptr;
	const auto* environmentSlot = uniforms::warp_environment_usable() && environmentBitmap >= 0 && bm_is_valid(environmentBitmap)
		? bm_get_slot(environmentBitmap, true) : nullptr;
	if (environmentSlot && (_rejectedCube != environmentBitmap ||
		_rejectedCubeSignature != environmentSlot->entry.signature)) {
		try {
			environment = &_bitmaps.resolveCube(environmentBitmap, recording, upload);
		} catch (const HResultError& error) {
			if (error.code() != DXGI_ERROR_UNSUPPORTED) {
				throw;
			}
		} catch (const std::invalid_argument&) {
			// Unsupported cube formats retain the stock no-environment fade.
		} catch (const std::runtime_error&) {
			// Missing or malformed legacy DDS.
		}
		if (!environment) {
			_rejectedCube = environmentBitmap;
			_rejectedCubeSignature = environmentSlot->entry.signature;
		}
	}
	lens.warp_misc.xyzw.z = environment ? 1.0f : 0.0f;
	matrix_uniforms matrices{gr_model_view_matrix, gr_projection_matrix};
	if (!std::isfinite(matrices.projMatrix.a1d[0]) || matrices.projMatrix.a1d[0] == 0.0f ||
		!std::isfinite(matrices.projMatrix.a1d[5]) || matrices.projMatrix.a1d[5] == 0.0f) {
		throw std::invalid_argument("D3D12 Alcubierre lens requires a finite perspective projection");
	}
	if (openGlClipDepth) {
		// The same row remap used by stock DX12 geometry also affects the
		// coefficients the lens uses to write its per-pixel entry depth.
		for (size_t column = 0; column < 4; ++column) {
			auto* entry = matrices.projMatrix.a1d + column * 4;
			entry[2] = (entry[2] + entry[3]) * 0.5f;
		}
	}
	const auto tables = shaderLayout.reserve(descriptors);
	const auto slot = [&](D3D12_DESCRIPTOR_RANGE_TYPE type, UINT space, UINT reg) {
		return shaderLayout.cpuSlot(tables, type, space, reg);
	};
	bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0), &lens, sizeof(lens));
	bindConstants(_device.Get(), upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 1), &matrices, sizeof(matrices));
	_device->CreateShaderResourceView(source.image, &source.view, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 160));
	if (resolve) {
		_device->CreateShaderResourceView(map->image, &map->view, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 192));
	}
	const auto cubeSlot = slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, 96);
	if (environment) {
		environment->createCubeView(cubeSlot);
	} else {
		D3D12_SHADER_RESOURCE_VIEW_DESC absent{};
		absent.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		absent.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
		absent.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		absent.TextureCube.MipLevels = 1;
		_device->CreateShaderResourceView(nullptr, &absent, cubeSlot);
	}
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxAnisotropy = 1;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 160));
	_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 0, 96));
	auto* list = recording.commands;
	shaderLayout.apply(list, descriptors, tables);
	const D3D12_VIEWPORT viewport{0, 0, lens.window_width, lens.window_height, 0, 1};
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &scissor);
	list->OMSetRenderTargets(1, &target.color, FALSE, &target.depth);
	list->SetPipelineState(pso);
	recordPrimitives(list, _buffers, upload, input, type, vertices, 0, first, count);
}

} // namespace graphics::directx12
