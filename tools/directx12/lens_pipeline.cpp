#include "graphics/directx12/device.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <vector>

namespace dx = graphics::directx12;
namespace {

std::vector<char> loadShader(const std::filesystem::path& path)
{
	std::ifstream stream(path, std::ios::binary | std::ios::ate);
	const auto size = stream.tellg();
	if (size < 4 || size > 8 * 1024 * 1024) {
		throw std::runtime_error("Missing or invalid probe shader: " + path.string());
	}
	std::vector<char> data(static_cast<std::size_t>(size));
	stream.seekg(0);
	if (!stream.read(data.data(), size)) {
		throw std::runtime_error("Could not load probe shader: " + path.string());
	}
	return data;
}

D3D12_DESCRIPTOR_RANGE range(D3D12_DESCRIPTOR_RANGE_TYPE type, UINT binding, UINT space, UINT count = 1)
{
	return {type, count, binding, space, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
}

} // namespace

void validateLensPipeline(const dx::Device& device, const std::filesystem::path& path)
{
	const auto vertex = loadShader(path / "lens-v.dxil");
	const auto pixel = loadShader(path / "lens-f.dxil");

	// The offline probe ABI preserves descriptor set as register space and assigns
	// 32 registers per texture/sampler binding. Keep heap offsets dense anyway.
	// b0/b1 in space2 are the warp generic and matrix UBOs shared with Vulkan.
	const std::array resources{
		range(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 2, 2),
		range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 96, 0),
		range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 32, 1),
		range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 128, 1),
		range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 160, 1),
		range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 192, 1),
	};
	const std::array samplers{
		range(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 96, 0),
		range(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 32, 1),
		range(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 128, 1),
		range(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 160, 1),
		range(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 192, 1),
	};
	std::array<D3D12_ROOT_PARAMETER, 2> params{};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[0].DescriptorTable = {static_cast<UINT>(resources.size()), resources.data()};
	params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[1].DescriptorTable = {static_cast<UINT>(samplers.size()), samplers.data()};
	params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC signature{};
	signature.NumParameters = static_cast<UINT>(params.size());
	signature.pParameters = params.data();
	signature.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	Microsoft::WRL::ComPtr<ID3DBlob> serialized;
	Microsoft::WRL::ComPtr<ID3DBlob> error;
	const auto hr = D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1,
		serialized.GetAddressOf(), error.GetAddressOf());
	if (FAILED(hr) && error) {
		throw std::runtime_error(std::string(static_cast<const char*>(error->GetBufferPointer()), error->GetBufferSize()));
	}
	dx::check(hr, "Serialize lens root signature");
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	dx::check(device.gpu->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
		IID_PPV_ARGS(root.GetAddressOf())), "Create lens root signature");

	const std::array<D3D12_INPUT_ELEMENT_DESC, 4> input{{
		{"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 6, DXGI_FORMAT_R32_FLOAT, 0, 48, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
	}};
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = root.Get();
	pso.VS = {vertex.data(), vertex.size()};
	pso.PS = {pixel.data(), pixel.size()};
	pso.InputLayout = {input.data(), static_cast<UINT>(input.size())};
	pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pso.RasterizerState.DepthClipEnable = TRUE;
	pso.DepthStencilState.DepthEnable = TRUE;
	pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	pso.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_COMPARISON_FUNC_ALWAYS};
	pso.DepthStencilState.BackFace = pso.DepthStencilState.FrontFace;
	auto& color = pso.BlendState.RenderTarget[0];
	color.SrcBlend = D3D12_BLEND_ONE;
	color.DestBlend = D3D12_BLEND_ZERO;
	color.BlendOp = D3D12_BLEND_OP_ADD;
	color.SrcBlendAlpha = D3D12_BLEND_ONE;
	color.DestBlendAlpha = D3D12_BLEND_ZERO;
	color.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	color.LogicOp = D3D12_LOGIC_OP_NOOP;
	color.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pso.SampleMask = UINT_MAX;
	pso.SampleDesc.Count = 1;
	pso.NumRenderTargets = 1;
	pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;

	// Check creation of both the full-precision map target and HDR scene resolve.
	// This does not draw; resource transitions and visual parity are later gates.
	for (const auto format : {DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT}) {
		pso.RTVFormats[0] = format;
		Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
		dx::check(device.gpu->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(pipeline.GetAddressOf())),
			"Create D3D12 Alcubierre lens pipeline");
	}
}
