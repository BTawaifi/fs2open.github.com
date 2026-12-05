#include "fullscreen_pass.h"

namespace graphics::directx12 {
namespace {

constexpr ShaderLayout::Register Registers[] = {
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0, 1},
};

ShaderLayout makeFullscreenLayout(ID3D12Device* device, bool constants, bool depth, UINT sources)
{
	if (sources < 1 || sources > 3 || (depth && sources != 1)) {
		throw std::invalid_argument("Invalid D3D12 fullscreen source descriptor count");
	}
	std::vector<ShaderLayout::Register> registers(std::begin(Registers),
		std::end(Registers) - (constants ? 0 : 1));
	registers[0].count = registers[1].count = sources;
	if (depth) {
		registers.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 128, 1});
		registers.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 128, 1});
	}
	return ShaderLayout(device, registers.data(), registers.size());
}

} // namespace

FullscreenPass::FullscreenPass(ID3D12Device* device, DXGI_FORMAT destinationFormat, UINT constantBytes,
	D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel, D3D12_SRV_DIMENSION sourceDimension, bool additive,
	bool usesSceneDepth, bool pointSampleSource, UINT contiguousSources, UINT destinationSamples, bool normalizedIndependentDepth)
	: _device(device), _constantBytes(constantBytes), _destinationFormat(destinationFormat),
	  _sourceDimension(sourceDimension), _usesSceneDepth(usesSceneDepth), _pointSampleSource(pointSampleSource),
	  _normalizedIndependentDepth(normalizedIndependentDepth),
	  _contiguousSources(contiguousSources), _destinationSamples(destinationSamples),
	  _layout(makeFullscreenLayout(device, constantBytes != 0, usesSceneDepth, contiguousSources))
{
	if (_constantBytes > D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16 || destinationFormat == DXGI_FORMAT_UNKNOWN ||
		(normalizedIndependentDepth && (!usesSceneDepth || !pointSampleSource || contiguousSources != 1)) ||
		(_sourceDimension != D3D12_SRV_DIMENSION_TEXTURE2D && _sourceDimension != D3D12_SRV_DIMENSION_TEXTURECUBE) ||
		(contiguousSources > 1 && _sourceDimension != D3D12_SRV_DIMENSION_TEXTURE2D) ||
		(destinationSamples != 1 && ((destinationSamples != 4 && destinationSamples != 8 && destinationSamples != 16) ||
			additive || usesSceneDepth || contiguousSources != 1 || _sourceDimension != D3D12_SRV_DIMENSION_TEXTURE2D)) ||
		!vertex.pShaderBytecode || !vertex.BytecodeLength || !pixel.pShaderBytecode || !pixel.BytecodeLength) {
		throw std::invalid_argument("Invalid D3D12 fullscreen shader contract");
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = _layout.signature();
	pso.VS = vertex;
	pso.PS = pixel;
	pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pso.RasterizerState.DepthClipEnable = TRUE;
	pso.RasterizerState.MultisampleEnable = _destinationSamples > 1;
	pso.DepthStencilState.DepthEnable = FALSE;
	pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
	pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
	pso.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
	pso.DepthStencilState.BackFace = pso.DepthStencilState.FrontFace;
	auto& color = pso.BlendState.RenderTarget[0];
	color.SrcBlend = color.SrcBlendAlpha = D3D12_BLEND_ONE;
	color.BlendEnable = additive ? TRUE : FALSE;
	color.DestBlend = color.DestBlendAlpha = additive ? D3D12_BLEND_ONE : D3D12_BLEND_ZERO;
	color.BlendOp = color.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	color.LogicOp = D3D12_LOGIC_OP_NOOP;
	color.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pso.SampleMask = UINT_MAX;
	pso.SampleDesc.Count = _destinationSamples;
	pso.NumRenderTargets = 1;
	pso.RTVFormats[0] = destinationFormat;
	check(_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(_pipeline.GetAddressOf())),
		"Create native stock D3D12 fullscreen pipeline");
}

void FullscreenPass::draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const Target& target, const Source& source, const void* constants, const Source* depth) const
{
	record(list, descriptors, upload, target, &source, 1, constants, depth);
}

void FullscreenPass::drawSources(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const Target& target, const Source* sources, UINT count, const void* constants) const
{
	record(list, descriptors, upload, target, sources, count, constants, nullptr);
}

void FullscreenPass::record(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const Target& target, const Source* sources, UINT count, const void* constants, const Source* depth) const
{
	if (!list || !target.image || !sources || count != _contiguousSources ||
		!target.color.ptr || !target.width || !target.height ||
		target.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || target.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		static_cast<bool>(_constantBytes) != static_cast<bool>(constants) || _usesSceneDepth != (depth != nullptr)) {
		throw std::invalid_argument("Invalid D3D12 fullscreen pass targets or constants");
	}
	const auto output = target.image->GetDesc();
	if (output.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || output.Format != _destinationFormat ||
		output.SampleDesc.Count != _destinationSamples || (_destinationSamples > 1 && output.SampleDesc.Quality != 0) ||
		target.width > output.Width || target.height > output.Height) {
		throw std::invalid_argument("Fullscreen pass requires a compatible output format and sample count");
	}
	for (UINT n = 0; n < count; ++n) {
		const auto& source = sources[n];
		if (!source.image || target.image == source.image) {
			throw std::invalid_argument("Fullscreen input is absent or aliases the output");
		}
		const auto input = source.image->GetDesc();
		if (input.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || input.SampleDesc.Count != 1 ||
			source.view.ViewDimension != _sourceDimension ||
			(_sourceDimension == D3D12_SRV_DIMENSION_TEXTURECUBE && (input.DepthOrArraySize != 6 || input.Width != input.Height)) ||
			source.view.Format == DXGI_FORMAT_UNKNOWN) {
			throw std::invalid_argument("Fullscreen pass requires compatible, single-sample texture views");
		}
	}
	if (depth && (!depth->image || depth->image == target.image ||
		depth->view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D || depth->view.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
		(!_normalizedIndependentDepth &&
			(depth->image->GetDesc().Width != target.width || depth->image->GetDesc().Height != target.height)) ||
		depth->image->GetDesc().SampleDesc.Count != 1)) {
		throw std::invalid_argument("D3D12 fullscreen depth source disagrees with the target");
	}
	const auto tables = _layout.reserve(descriptors);
	D3D12_SAMPLER_DESC sampler{};
	sampler.Filter = _pointSampleSource ? D3D12_FILTER_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.MaxAnisotropy = 1;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	for (UINT n = 0; n < count; ++n) {
		_device->CreateShaderResourceView(sources[n].image, &sources[n].view,
			_layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32 + n));
		_device->CreateSampler(&sampler, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32 + n));
	}
	if (depth) {
		// Exact full-size pixel centers do not need depth filtering.
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
		_device->CreateShaderResourceView(depth->image, &depth->view,
			_layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 128));
		_device->CreateSampler(&sampler, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 128));
	}
	if (_constantBytes) {
		const auto block = upload.uploadConstants(constants, _constantBytes);
		const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{block.gpu, static_cast<UINT>(block.size)};
		_device->CreateConstantBufferView(&cbv, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 2, 0));
	}
	_layout.apply(list, descriptors, tables);
	const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(target.width), static_cast<float>(target.height), 0, 1};
	const D3D12_RECT rect{0, 0, static_cast<LONG>(target.width), static_cast<LONG>(target.height)};
	list->OMSetRenderTargets(1, &target.color, FALSE, nullptr);
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &rect);
	list->SetPipelineState(_pipeline.Get());
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->DrawInstanced(3, 1, 0, 0);
}

} // namespace graphics::directx12
