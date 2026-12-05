#include "engine_shadow_caster.h"

#include "graphics/shader_types.h"
#include "graphics/util/uniform_structs.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace graphics::directx12 {
namespace {
using Draw = graphics::shadow_uniform_data;
using Common = graphics::shadow_cascade_static_data;
static_assert(sizeof(matrix4) == 64 && sizeof(Draw) == 160 && sizeof(Common) == 112);
static_assert(offsetof(Draw, modelMatrix) == 64 && offsetof(Draw, clip_equation) == 128 &&
	offsetof(Draw, use_clip_plane) == 144 && offsetof(Draw, buffer_matrix_offset) == 148);
static_assert(offsetof(Common, cascade_offset) == 0 && offsetof(Common, cascade_count) == 4);
constexpr ShaderLayout::Register Registers[]{
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 6, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 7, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 96, 1},
};
constexpr UINT Inputs = (1u << VATTRIB_POSITION) | (1u << VATTRIB_MODELID);

void bindConstants(ID3D12Device* device, FrameUpload::Slice data, D3D12_CPU_DESCRIPTOR_HANDLE descriptor)
{
	const D3D12_CONSTANT_BUFFER_VIEW_DESC view{data.gpu, static_cast<UINT>(data.size)};
	device->CreateConstantBufferView(&view, descriptor);
}
}

EngineShadowCaster::EngineShadowCaster(ID3D12Device* device, BufferStore& buffers, EngineUniforms& uniforms,
	EngineModelTransforms& transforms)
	: _device(device), _buffers(buffers), _uniforms(uniforms), _transforms(transforms),
	  _layout(device, Registers, std::size(Registers)), _shaders(embeddedStockShader(StockShader::ShadowCaster))
{
	if (!_shaders) {
		throw std::runtime_error("D3D12 native stock cascade producer needs its audited depth-only pair");
	}
}

ID3D12PipelineState* EngineShadowCaster::pipeline(const InputAssembly& input)
{
	const auto& position = input.elements[0];
	const auto& id = input.elements[1];
	const std::array<UINT, 3> key{position.Format, position.AlignedByteOffset, id.AlignedByteOffset};
	if (const auto it = _pipelines.find(key); it != _pipelines.end()) {
		return it->second.Get();
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC state{};
	state.pRootSignature = _layout.signature();
	state.VS = _shaders.vertex;
	state.PS = _shaders.pixel;
	state.InputLayout = {input.elements.data(), static_cast<UINT>(input.elements.size())};
	state.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	state.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	state.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
	state.RasterizerState.FrontCounterClockwise = FALSE;
	// Same stock push-away bias plus slope, and no clip-plane truncation in Z.
	state.RasterizerState.DepthBias = 1024;
	state.RasterizerState.SlopeScaledDepthBias = 1;
	state.RasterizerState.DepthClipEnable = FALSE;
	state.DepthStencilState.DepthEnable = TRUE;
	state.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	state.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
	state.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_COMPARISON_FUNC_ALWAYS};
	state.DepthStencilState.BackFace = state.DepthStencilState.FrontFace;
	state.DSVFormat = ShadowCascades::DepthFormat;
	state.SampleMask = UINT_MAX;
	state.SampleDesc.Count = 1;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
	check(_device->CreateGraphicsPipelineState(&state, IID_PPV_ARGS(pso.GetAddressOf())), "Create stock cascade PSO");
	return _pipelines.emplace(key, std::move(pso)).first->second.Get();
}

void EngineShadowCaster::draw(const SwapChain::Recording& frame, FrameUpload& upload, FrameDescriptors& descriptors,
	ShadowCascades& targets, bool openGLClip, gr_buffer_handle ubo, std::size_t offset, std::size_t bytes,
	const vertex_buffer& mesh, const indexed_vertex_source& source, std::size_t group)
{
	if (group >= mesh.tex_buf.size()) {
		throw std::out_of_range("Stock shadow material group exceeds native model");
	}
	if (!mesh.tex_buf[group].n_verts) {
		return;
	}
	if (!frame.commands || !ubo.isValid() || bytes != sizeof(Draw) || mesh.tex_buf[group].n_verts % 3) {
		throw std::invalid_argument("Native stock caster needs an explicit shadow UBO and indexed triangles");
	}
	const auto& data = _buffers.data(ubo.value());
	if (offset > data.size() || bytes > data.size() - offset) {
		throw std::out_of_range("Stock shadow UBO range exceeds its buffer");
	}
	Draw draw;
	std::memcpy(&draw, data.data() + offset, bytes);
	auto input = describeInput(mesh.layout, Inputs);
	if (input.inputs != Inputs || input.fallbackInputs || input.elements.size() != 2 || input.stride != mesh.stride) {
		throw std::invalid_argument("Stock shadow model needs POSITION and MODEL_ID");
	}
	if (input.elements[0].SemanticIndex != VATTRIB_POSITION) {
		std::swap(input.elements[0], input.elements[1]);
	}
	if ((input.elements[0].Format != DXGI_FORMAT_R32G32B32_FLOAT && input.elements[0].Format != DXGI_FORMAT_R32G32B32A32_FLOAT) ||
		input.elements[1].Format != DXGI_FORMAT_R32_FLOAT) {
		throw std::invalid_argument("Invalid stock shadow position/ID lanes");
	}
	const auto bound = _uniforms.constants(uniform_block_type::ShadowCascadeParams, upload,
		sizeof(Common) + sizeof(matrix4) * targets.count());
	Common cascades;
	std::memcpy(&cascades, bound.cpu, sizeof(cascades));
	if (cascades.cascade_offset < 0 || cascades.cascade_count < 0 ||
		static_cast<UINT>(cascades.cascade_offset) > targets.count() ||
		static_cast<UINT>(cascades.cascade_count) > targets.count() - static_cast<UINT>(cascades.cascade_offset)) {
		throw std::out_of_range("Stock cascade draw range exceeds native array");
	}
	if (!cascades.cascade_count) {
		return;
	}
	const auto model = upload.uploadConstants(&draw, sizeof(draw));
	const auto raw = _transforms.bind(upload, _buffers, source, mesh, group, draw.buffer_matrix_offset, 0);
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = DXGI_FORMAT_R32_TYPELESS;
	view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Buffer.FirstElement = raw.offset / sizeof(UINT);
	view.Buffer.NumElements = static_cast<UINT>(raw.size / sizeof(UINT));
	view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
	auto* pso = pipeline(input);
	for (int i = 0; i < cascades.cascade_count; ++i) {
		const auto slice = static_cast<UINT>(cascades.cascade_offset + i);
		matrix4 projection;
		std::memcpy(&projection, bound.cpu + sizeof(cascades) + sizeof(projection) * slice, sizeof(projection));
		if (!std::all_of(std::begin(projection.a1d), std::end(projection.a1d), [](float n) { return std::isfinite(n); })) {
			throw std::invalid_argument("Invalid native caster projection");
		}
		if (openGLClip) {
			for (std::size_t column = 0; column < 4; ++column) {
				auto* row = projection.a1d + column * 4;
				row[2] = (row[2] + row[3]) * 0.5f;
			}
		}
		const auto tables = _layout.reserve(descriptors);
		bindConstants(_device.Get(), upload.uploadConstants(&projection, sizeof(projection)),
			_layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 6));
		bindConstants(_device.Get(), model, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 7));
		_device->CreateShaderResourceView(raw.resource, &view, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 96));
		targets.bind(frame, upload, slice);
		_layout.apply(frame.commands, descriptors, tables);
		frame.commands->SetPipelineState(pso);
		recordModelPart(frame.commands, _buffers, upload, source, mesh, group);
	}
}

} // namespace graphics::directx12
