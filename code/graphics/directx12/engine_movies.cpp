#include "engine_movies.h"

#include "bmpman/bmpman.h"
#include "graphics/material.h"
#include "graphics/shader_types.h"
#include "graphics/util/uniform_structs.h"

#include <cmath>
#include <limits>

namespace graphics::directx12 {
namespace {

constexpr ShaderLayout::Register Registers[] = {
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 1, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 4, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 3},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 3},
};

static_assert(sizeof(matrix_uniforms) == 128 && offsetof(matrix_uniforms, projMatrix) == 64);
static_assert(sizeof(movie_uniforms) == 16 && offsetof(movie_uniforms, alpha) == 0);

InputAssembly movieInput(const vertex_layout& layout)
{
	constexpr auto attributes = (1u << VATTRIB_POSITION) | (1u << VATTRIB_TEXCOORD);
	if (layout.get_num_vertex_components() != 2 ||
		!layout.resident_vertex_format(vertex_format_data::POSITION2) ||
		!layout.resident_vertex_format(vertex_format_data::TEX_COORD2)) {
		throw std::invalid_argument("D3D12 movie requires stock POSITION2/TEX_COORD2 vertices");
	}
	auto input = describeInput(layout, attributes);
	if (input.inputs != attributes || !input.stride || input.fallbackInputs ||
		input.sourceStride != input.stride || input.rgb3Offset) {
		throw std::invalid_argument("Invalid D3D12 stock movie input layout");
	}
	return input;
}

void bindConstants(ID3D12Device* device, FrameUpload& upload, D3D12_CPU_DESCRIPTOR_HANDLE slot,
	const void* data, UINT bytes)
{
	const auto block = upload.uploadConstants(data, bytes);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{block.gpu, static_cast<UINT>(block.size)};
	device->CreateConstantBufferView(&cbv, slot);
}

} // namespace

EngineMovies::EngineMovies(ID3D12Device* device, BufferStore& buffers, EngineBitmaps& bitmaps)
	: _device(device), _buffers(buffers), _bitmaps(bitmaps), _layout(device, Registers, std::size(Registers)),
	  _shader(embeddedStockShader(StockShader::MovieYuv))
{
	requireStockShaderSupport(device);
	if (!_shader) {
		throw std::runtime_error("D3D12 movie requires its audited stock YUV shader pair");
	}
}

ID3D12PipelineState* EngineMovies::pipeline(const InputAssembly& input,
	const DefaultMaterialPass::Target& target, UINT8 writeMask)
{
	std::array<UINT, 5> key{target.colorFormat, target.preserveCoverageAlpha, writeMask, 0, 0};
	for (const auto& elem : input.elements) {
		key[elem.SemanticIndex == VATTRIB_POSITION ? 3 : 4] = elem.AlignedByteOffset;
	}
	if (const auto existing = _pipelines.find(key); existing != _pipelines.end()) {
		return existing->second.Get();
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = _layout.signature();
	pso.VS = _shader.vertex;
	pso.PS = _shader.pixel;
	pso.InputLayout = {input.elements.data(), static_cast<UINT>(input.elements.size())};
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
	blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
	blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
	blend.SrcBlendAlpha = target.preserveCoverageAlpha ? D3D12_BLEND_ONE : D3D12_BLEND_SRC_ALPHA;
	blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	blend.LogicOp = D3D12_LOGIC_OP_NOOP;
	blend.RenderTargetWriteMask = writeMask;
	pso.NumRenderTargets = 1;
	pso.RTVFormats[0] = target.colorFormat;
	pso.SampleMask = std::numeric_limits<UINT>::max();
	pso.SampleDesc.Count = 1;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> state;
	check(_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(state.GetAddressOf())),
		"Create stock D3D12 movie pipeline");
	return _pipelines.emplace(key, std::move(state)).first->second.Get();
}

void EngineMovies::draw(const EnginePrimitives::DrawFrame& frame, const movie_material& material,
	primitive_type type, const vertex_layout& layout, int count, gr_buffer_handle vertices,
	std::size_t byteOffset, int logicalWidth, int logicalHeight, UINT drawableWidth, UINT drawableHeight,
	bool colorWritesEnabled)
{
	const auto& target = frame.target;
	if (!count || target.scissor.left >= target.scissor.right || target.scissor.top >= target.scissor.bottom) {
		return;
	}
	const auto alpha = material.get_color().xyzw.w;
	if (type != PRIM_TYPE_TRISTRIP || count != 4 || !vertices.isValid() ||
		!frame.recording.commands || !target.color.ptr || target.colorFormat == DXGI_FORMAT_UNKNOWN ||
		logicalWidth <= 0 || logicalHeight <= 0 || !drawableWidth || !drawableHeight ||
		material.get_shader_type() != SDR_TYPE_VIDEO_PROCESS || !std::isfinite(alpha) ||
		material.get_depth_mode() != ZBUFFER_TYPE_NONE || material.is_stencil_enabled() ||
		material.get_cull_mode() || material.get_fill_mode() != GR_FILL_MODE_SOLID || material.get_depth_bias() ||
		material.get_layer_filter() || material.get_clip_plane().enabled || material.has_buffer_blend_modes() ||
		material.get_blend_mode() != ALPHA_BLEND_ALPHA_BLEND_ALPHA) {
		throw std::invalid_argument("Invalid or unsupported stock D3D12 movie draw");
	}
	const auto input = movieInput(layout);
	const auto& source = _buffers.data(vertices.value());
	if (byteOffset > source.size() || static_cast<std::size_t>(count) >
		(source.size() - byteOffset) / input.stride) {
		throw std::out_of_range("D3D12 movie vertex span exceeds the immediate buffer");
	}
	const int handles[] = {material.getYtex(), material.getUtex(), material.getVtex()};
	std::array<const TextureUpload*, 3> planes{};
	std::array<D3D12_RESOURCE_DESC, 3> images{};
	for (std::size_t i = 0; i < planes.size(); ++i) {
		if (!bm_is_valid(handles[i])) {
			throw std::invalid_argument("D3D12 movie requires three live YUV planes");
		}
		auto& texture = _bitmaps.resolve(handles[i], true, frame.recording, frame.upload);
		const auto image = texture.resource()->GetDesc();
		if (!texture.available(frame.upload) || texture.layerCount() != 1 || image.Format != DXGI_FORMAT_R8_UNORM ||
			image.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || image.MipLevels != 1) {
			throw std::runtime_error("D3D12 movie requires single-slice R8 plane textures");
		}
		planes[i] = &texture;
		images[i] = image;
	}
	for (std::size_t i = 1; i < images.size(); ++i) {
		if (images[0].Width / 2 != images[i].Width || images[0].Height / 2 != images[i].Height) {
			throw std::invalid_argument("D3D12 movie requires stock YUV420 plane dimensions");
		}
	}

	const auto mask = material.get_color_mask();
	const auto writeMask = static_cast<UINT8>(colorWritesEnabled
		? (mask.x ? D3D12_COLOR_WRITE_ENABLE_RED : 0) | (mask.y ? D3D12_COLOR_WRITE_ENABLE_GREEN : 0) |
			(mask.z ? D3D12_COLOR_WRITE_ENABLE_BLUE : 0) | (mask.w ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0)
		: 0);
	auto* pso = pipeline(input, target, writeMask);
	matrix_uniforms matrices{};
	vm_matrix4_set_identity(&matrices.modelViewMatrix);
	matrices.projMatrix.a1d[0] = 2.0f / logicalWidth;
	matrices.projMatrix.a1d[5] = -2.0f / logicalHeight;
	matrices.projMatrix.a1d[12] = -1.0f;
	matrices.projMatrix.a1d[13] = 1.0f;
	matrices.projMatrix.a1d[14] = 0.5f;
	matrices.projMatrix.a1d[15] = 1.0f;

	const auto tables = _layout.reserve(frame.descriptors);
	const auto slot = [&](D3D12_DESCRIPTOR_RANGE_TYPE kind, UINT space, UINT reg) {
		return _layout.cpuSlot(tables, kind, space, reg);
	};
	bindConstants(_device.Get(), frame.upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 1), &matrices, sizeof(matrices));
	bindConstants(_device.Get(), frame.upload, slot(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 4), &alpha, sizeof(alpha));
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.MaxAnisotropy = 1;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	for (UINT i = 0; i < planes.size(); ++i) {
		frame.upload.retain(planes[i]->resource());
		planes[i]->createArrayView(slot(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32 + i));
		_device->CreateSampler(&sampler, slot(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32 + i));
	}
	auto* list = frame.recording.commands;
	const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(drawableWidth), static_cast<float>(drawableHeight), 0, 1};
	_layout.apply(list, frame.descriptors, tables);
	list->SetPipelineState(pso);
	list->OMSetRenderTargets(1, &target.color, FALSE, nullptr);
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &target.scissor);
	recordPrimitives(list, _buffers, frame.upload, input, type, vertices, byteOffset, 0, count);
}

} // namespace graphics::directx12
