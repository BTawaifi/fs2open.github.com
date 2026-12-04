#include "solid_draw.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>

namespace graphics::directx12 {
namespace {

constexpr char Shader[] = R"(
cbuffer ViewSize : register(b0) { float2 inverseSize; };
struct Varyings { float4 position : SV_Position; float4 color : COLOR0; };
Varyings VS(float2 position : POSITION, float4 color : COLOR0) {
	Varyings r;
	r.position = float4(position * inverseSize * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
	r.color = color;
	return r;
}
float4 PS(Varyings p) : SV_Target { return p.color; }
)";

constexpr char BitmapShader[] = R"(
cbuffer ViewSize : register(b0) { float2 inverseSize; float layer; };
Texture2DArray<float4> bitmap : register(t0);
SamplerState bitmapSampler : register(s0);
struct Varyings { float4 position : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
Varyings VS(float2 position : POSITION, float2 uv : TEXCOORD0, float4 color : COLOR0) {
	Varyings r;
	r.position = float4(position * inverseSize * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
	r.color = color;
	r.uv = uv;
	return r;
}
float4 PS(Varyings p) : SV_Target { return bitmap.Sample(bitmapSampler, float3(p.uv, layer)) * p.color; }
)";

Microsoft::WRL::ComPtr<ID3DBlob> compile(std::string_view source, const char* entry, const char* profile)
{
	Microsoft::WRL::ComPtr<ID3DBlob> code, diagnostics;
	const auto result = D3DCompile(source.data(), source.size(), "fso-directx12-screen", nullptr, nullptr,
		entry, profile, D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0,
		code.GetAddressOf(), diagnostics.GetAddressOf());
	if (FAILED(result) && diagnostics) {
		throw std::runtime_error(std::string(static_cast<const char*>(diagnostics->GetBufferPointer()),
			diagnostics->GetBufferSize()));
	}
	check(result, "Compile native D3D12 screen shader");
	return code;
}

Microsoft::WRL::ComPtr<ID3D12PipelineState> makePipeline(ID3D12Device* device, ID3D12RootSignature* signature,
	ID3DBlob* vs, ID3DBlob* ps, const D3D12_INPUT_ELEMENT_DESC* elements, UINT count, DXGI_FORMAT format)
{
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
	desc.pRootSignature = signature;
	desc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
	desc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
	desc.InputLayout = {elements, count};
	desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	desc.RasterizerState.DepthClipEnable = TRUE;
	desc.DepthStencilState.DepthEnable = FALSE;
	desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	desc.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_COMPARISON_FUNC_ALWAYS};
	desc.DepthStencilState.BackFace = desc.DepthStencilState.FrontFace;
	auto& color = desc.BlendState.RenderTarget[0];
	color.BlendEnable = TRUE;
	color.SrcBlend = D3D12_BLEND_SRC_ALPHA;
	color.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
	color.BlendOp = D3D12_BLEND_OP_ADD;
	color.SrcBlendAlpha = D3D12_BLEND_ONE;
	color.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
	color.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	color.LogicOp = D3D12_LOGIC_OP_NOOP;
	color.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	desc.SampleMask = std::numeric_limits<UINT>::max();
	desc.NumRenderTargets = 1;
	desc.RTVFormats[0] = format;
	desc.SampleDesc.Count = 1;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> result;
	check(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(result.GetAddressOf())), "Create native D3D12 screen pipeline");
	return result;
}

D3D12_RECT clipRect(const SwapChain::Recording& frame, SolidDraw::Clip clip)
{
	const auto width = static_cast<LONG>(frame.width);
	const auto height = static_cast<LONG>(frame.height);
	return {
		std::clamp(clip.left, 0L, width), std::clamp(clip.top, 0L, height),
		std::clamp(clip.right, 0L, width), std::clamp(clip.bottom, 0L, height),
	};
}

} // namespace

SolidDraw::SolidDraw(ID3D12Device* device, DXGI_FORMAT format)
{
	if (!device) {
		throw std::invalid_argument("D3D12 solid drawing requires a device");
	}
	D3D12_ROOT_PARAMETER constants{};
	constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	constants.Constants = {0, 0, 2};
	constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	D3D12_ROOT_SIGNATURE_DESC root{};
	root.NumParameters = 1;
	root.pParameters = &constants;
	root.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	Microsoft::WRL::ComPtr<ID3DBlob> rootBytes;
	check(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, rootBytes.GetAddressOf(), nullptr),
		"Serialize solid drawing root signature");
	check(device->CreateRootSignature(0, rootBytes->GetBufferPointer(), rootBytes->GetBufferSize(),
		IID_PPV_ARGS(_signature.GetAddressOf())), "Create solid drawing root signature");

	const auto vs = compile(Shader, "VS", "vs_5_0");
	const auto ps = compile(Shader, "PS", "ps_5_0");
	const D3D12_INPUT_ELEMENT_DESC elements[] = {
		{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(Vertex, x), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, offsetof(Vertex, rgba), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
	};

	_pipeline = makePipeline(device, _signature.Get(), vs.Get(), ps.Get(), elements, static_cast<UINT>(std::size(elements)), format);
}

void SolidDraw::triangles(const SwapChain::Recording& frame, FrameUpload& upload, const Vertex* vertices, UINT count, Clip clip) const
{
	if (!count) {
		return;
	}
	if (!frame.commands || !frame.width || !frame.height || !vertices || count % 3 ||
		count > std::numeric_limits<UINT>::max() / sizeof(Vertex)) {
		throw std::invalid_argument("Invalid Direct3D solid triangle batch");
	}
	const auto width = static_cast<LONG>(frame.width);
	const auto height = static_cast<LONG>(frame.height);
	const D3D12_RECT rect = clipRect(frame, clip);
	if (rect.right <= rect.left || rect.bottom <= rect.top) {
		return;
	}

	const auto bytes = static_cast<UINT>(count * sizeof(Vertex));
	const auto slice = upload.allocate(bytes, alignof(Vertex));
	std::memcpy(slice.cpu, vertices, bytes);
	const D3D12_VERTEX_BUFFER_VIEW vb{slice.gpu, bytes, sizeof(Vertex)};
	const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1};
	const std::array<float, 2> inverseSize{1.0f / viewport.Width, 1.0f / viewport.Height};

	auto* list = frame.commands;
	list->OMSetRenderTargets(1, &frame.rtv, FALSE, nullptr);
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &rect);
	list->SetGraphicsRootSignature(_signature.Get());
	list->SetPipelineState(_pipeline.Get());
	list->SetGraphicsRoot32BitConstants(0, 2, inverseSize.data(), 0);
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->IASetVertexBuffers(0, 1, &vb);
	list->DrawInstanced(count, 1, 0, 0);
}

BitmapDraw::BitmapDraw(ID3D12Device* device, DXGI_FORMAT format)
{
	if (!device) {
		throw std::invalid_argument("D3D12 bitmap drawing requires a device");
	}
	D3D12_DESCRIPTOR_RANGE image{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
	std::array<D3D12_ROOT_PARAMETER, 2> params{};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[0].Constants = {0, 0, 3};
	params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[1].DescriptorTable = {1, &image};
	params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_STATIC_SAMPLER_DESC sampler{};
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.MaxAnisotropy = 1;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_ROOT_SIGNATURE_DESC root{};
	root.NumParameters = static_cast<UINT>(params.size());
	root.pParameters = params.data();
	root.NumStaticSamplers = 1;
	root.pStaticSamplers = &sampler;
	root.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	Microsoft::WRL::ComPtr<ID3DBlob> rootBytes;
	check(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, rootBytes.GetAddressOf(), nullptr),
		"Serialize bitmap drawing root signature");
	check(device->CreateRootSignature(0, rootBytes->GetBufferPointer(), rootBytes->GetBufferSize(),
		IID_PPV_ARGS(_signature.GetAddressOf())), "Create bitmap drawing root signature");
	const auto vs = compile(BitmapShader, "VS", "vs_5_0");
	const auto ps = compile(BitmapShader, "PS", "ps_5_0");
	const D3D12_INPUT_ELEMENT_DESC elements[] = {
		{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(Vertex, x), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(Vertex, u), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
		{"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, offsetof(Vertex, rgba), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
	};
	_pipeline = makePipeline(device, _signature.Get(), vs.Get(), ps.Get(), elements, static_cast<UINT>(std::size(elements)), format);
}

void BitmapDraw::triangles(const SwapChain::Recording& frame, FrameUpload& upload, FrameDescriptors& descriptors,
	const TextureUpload& texture, UINT layer, const Vertex* vertices, UINT count, SolidDraw::Clip clip) const
{
	if (!count) {
		return;
	}
	if (!frame.commands || !frame.width || !frame.height || !vertices || count % 3 ||
		count > std::numeric_limits<UINT>::max() / sizeof(Vertex) ||
		!texture.available(upload) || layer >= texture.layerCount()) {
		throw std::invalid_argument("Invalid Direct3D bitmap triangle batch");
	}
	const auto rect = clipRect(frame, clip);
	if (rect.right <= rect.left || rect.bottom <= rect.top) {
		return;
	}
	const auto bytes = static_cast<UINT>(count * sizeof(Vertex));
	const auto slice = upload.allocate(bytes, alignof(Vertex));
	std::memcpy(slice.cpu, vertices, bytes);
	upload.retain(texture.resource());
	const auto descriptor = descriptors.allocate();
	texture.createArrayView(descriptor.cpu);
	const D3D12_VERTEX_BUFFER_VIEW vb{slice.gpu, bytes, sizeof(Vertex)};
	const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(frame.width), static_cast<float>(frame.height), 0, 1};
	const std::array<float, 3> constants{1.0f / viewport.Width, 1.0f / viewport.Height, static_cast<float>(layer)};
	auto* list = frame.commands;
	ID3D12DescriptorHeap* heaps[] = {descriptor.heap};
	list->SetDescriptorHeaps(1, heaps);
	list->OMSetRenderTargets(1, &frame.rtv, FALSE, nullptr);
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &rect);
	list->SetGraphicsRootSignature(_signature.Get());
	list->SetPipelineState(_pipeline.Get());
	list->SetGraphicsRoot32BitConstants(0, 3, constants.data(), 0);
	list->SetGraphicsRootDescriptorTable(1, descriptor.gpu);
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->IASetVertexBuffers(0, 1, &vb);
	list->DrawInstanced(count, 1, 0, 0);
}

} // namespace graphics::directx12
