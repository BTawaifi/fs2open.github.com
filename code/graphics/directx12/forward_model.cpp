#include "forward_model.h"

#include <algorithm>

namespace graphics::directx12 {
namespace {

constexpr UINT ModelSpace = 1, DiffuseRegister = 32, MaterialSlots = 16, SceneRegister = 160;
// Match materialTextures[1] in the translated stock model shader.
constexpr UINT GlowRegister = DiffuseRegister + 1, TransformRegister = 96;
constexpr UINT SpecularRegister = DiffuseRegister + 2, NormalRegister = DiffuseRegister + 3;
constexpr UINT AmbientRegister = DiffuseRegister + 5;
constexpr ShaderLayout::Register Registers[] = {
	{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, ModelSpace, 0, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, ModelSpace, DiffuseRegister, MaterialSlots},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, ModelSpace, SceneRegister, 1},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, ModelSpace, DiffuseRegister, MaterialSlots},
	{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, ModelSpace, SceneRegister, 1},
};

ShaderLayout modelLayout(ID3D12Device* device, const ForwardModel::Format& format)
{
	std::vector<ShaderLayout::Register> ranges(std::begin(Registers), std::end(Registers));
	if (format.hullOptics) {
		ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_CBV, ModelSpace, 8, 1});
	}
	if (format.batchedTransforms) {
		ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, ModelSpace, TransformRegister, 1});
	}
	return ShaderLayout(device, ranges.data(), ranges.size());
}

D3D12_SHADER_RESOURCE_VIEW_DESC nullTexture(D3D12_SRV_DIMENSION dimension)
{
	D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	desc.ViewDimension = dimension;
	if (dimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
		desc.Texture2DArray.MipLevels = 1;
		desc.Texture2DArray.ArraySize = 1;
	} else {
		desc.Texture2D.MipLevels = 1;
	}
	return desc;
}

D3D12_RENDER_TARGET_BLEND_DESC blendState(const ForwardModel::Format& format)
{
	using Blend = ForwardModel::Blend;
	D3D12_RENDER_TARGET_BLEND_DESC color{};
	color.BlendEnable = format.blend != Blend::Opaque;
	switch (format.blend) {
	case Blend::Opaque: color.SrcBlend = D3D12_BLEND_ONE; color.DestBlend = D3D12_BLEND_ZERO; break;
	case Blend::Additive: color.SrcBlend = color.DestBlend = D3D12_BLEND_ONE; break;
	case Blend::AlphaAdditive: color.SrcBlend = D3D12_BLEND_SRC_ALPHA; color.DestBlend = D3D12_BLEND_ONE; break;
	case Blend::StraightAlpha: color.SrcBlend = D3D12_BLEND_SRC_ALPHA; color.DestBlend = D3D12_BLEND_INV_SRC_ALPHA; break;
	case Blend::SourceColor: color.SrcBlend = D3D12_BLEND_SRC_COLOR; color.DestBlend = D3D12_BLEND_INV_SRC_COLOR; break;
	case Blend::PremultipliedAlpha: color.SrcBlend = D3D12_BLEND_ONE; color.DestBlend = D3D12_BLEND_INV_SRC_ALPHA; break;
	default: throw std::invalid_argument("Unknown native model blend mode");
	}
	if (format.coverageAlpha && color.BlendEnable) {
		// UI composition alpha is coverage; additive draws do not increase it.
		const bool additive = format.blend == Blend::Additive || format.blend == Blend::AlphaAdditive;
		color.SrcBlendAlpha = additive ? D3D12_BLEND_ZERO : D3D12_BLEND_ONE;
		color.DestBlendAlpha = additive ? D3D12_BLEND_ONE : D3D12_BLEND_INV_SRC_ALPHA;
	} else {
		// D3D12's alpha slots disallow color factors; use their alpha component.
		color.SrcBlendAlpha = color.SrcBlend == D3D12_BLEND_SRC_COLOR ? D3D12_BLEND_SRC_ALPHA : color.SrcBlend;
		color.DestBlendAlpha = color.DestBlend == D3D12_BLEND_INV_SRC_COLOR ? D3D12_BLEND_INV_SRC_ALPHA : color.DestBlend;
	}
	color.BlendOp = color.BlendOpAlpha = D3D12_BLEND_OP_ADD;
	color.LogicOp = D3D12_LOGIC_OP_NOOP;
	color.RenderTargetWriteMask = format.colorWriteMask;
	return color;
}

} // namespace

bool ForwardModel::Stencil::operator==(const Stencil& other) const noexcept
{
	const auto sameFace = [](const D3D12_DEPTH_STENCILOP_DESC& a, const D3D12_DEPTH_STENCILOP_DESC& b) {
		return a.StencilFailOp == b.StencilFailOp && a.StencilDepthFailOp == b.StencilDepthFailOp &&
			a.StencilPassOp == b.StencilPassOp && a.StencilFunc == b.StencilFunc;
	};
	return enabled == other.enabled && (!enabled || (readMask == other.readMask && writeMask == other.writeMask &&
		sameFace(front, other.front) && sameFace(back, other.back)));
}

ForwardModel::ForwardModel(ID3D12Device* device, const Format& format, const D3D12_INPUT_LAYOUT_DESC& input,
	D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel)
	: _device(device), _layout(modelLayout(device, format)),
	  _glow(format.glow),
	  _hasDepth(format.depth != DXGI_FORMAT_UNKNOWN),
	  _hasGBuffer(std::any_of(format.gBufferFormats.begin(), format.gBufferFormats.end(),
		  [](DXGI_FORMAT value) { return value != DXGI_FORMAT_UNKNOWN; })), _hullOptics(format.hullOptics),
	  _batchedTransforms(format.batchedTransforms), _normalSpec(format.normalSpec), _ambient(format.ambient)
{
	if (!vertex.BytecodeLength || !pixel.BytecodeLength || !vertex.pShaderBytecode || !pixel.pShaderBytecode ||
		!input.NumElements || !input.pInputElementDescs || format.color == DXGI_FORMAT_UNKNOWN ||
		((format.depthCompare || format.depthWrite) && !_hasDepth)) {
		throw std::invalid_argument("Stock model pipeline requires shaders, vertex input, color and any enabled depth");
	}
	if (format.stencil.enabled && format.depth != DXGI_FORMAT_D24_UNORM_S8_UINT &&
		format.depth != DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
		throw std::invalid_argument("Stock model stencil requires a stencil-capable DSV");
	}
	if (_hullOptics && (_hasGBuffer || !_hasDepth || !format.depthCompare || !format.depthWrite ||
		format.color != DXGI_FORMAT_R16G16B16A16_FLOAT ||
		format.blend != Blend::Opaque || format.colorWriteMask != D3D12_COLOR_WRITE_ENABLE_ALL)) {
		throw std::invalid_argument("Stock hull optics requires opaque color and depth writes to the signed-alpha HDR forward scene");
	}
	if (_hasGBuffer && (!_hasDepth || !format.depthWrite || !format.depthCompare ||
		format.blend != Blend::Opaque || format.stencil.enabled ||
		format.colorWriteMask != D3D12_COLOR_WRITE_ENABLE_ALL ||
		std::any_of(format.gBufferFormats.begin(), format.gBufferFormats.end(),
			[](DXGI_FORMAT value) { return value == DXGI_FORMAT_UNKNOWN; }))) {
		throw std::invalid_argument("Stock G-buffer model pipeline requires opaque MRT writes and depth");
	}
	if (_normalSpec && (!_hasGBuffer || _batchedTransforms || _hullOptics)) {
		throw std::invalid_argument("Native normal/specular model requires an unmixed G-buffer pipeline");
	}
	if (_ambient && !_normalSpec) {
		throw std::invalid_argument("Native model AO requires its stock normal/specular permutation");
	}
	if (_hasGBuffer && _glow && !_ambient) {
		throw std::invalid_argument("Native G-buffer glow requires the mapped stock AO permutation");
	}
	if (_batchedTransforms && (!_hasGBuffer || _hullOptics)) {
		throw std::invalid_argument("Native transform-buffer permutation is limited to private G-buffer geometry");
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = _layout.signature();
	pso.VS = vertex;
	pso.PS = pixel;
	pso.InputLayout = input;
	pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso.RasterizerState.FillMode = format.fill;
	pso.RasterizerState.DepthBias = format.depthBias;
	pso.RasterizerState.SlopeScaledDepthBias = format.slopeDepthBias ? 1.0f : 0.0f;
	pso.RasterizerState.CullMode = format.cull;
	pso.RasterizerState.FrontCounterClockwise = format.frontCounterClockwise;
	pso.RasterizerState.DepthClipEnable = TRUE;
	pso.DepthStencilState.DepthEnable = format.depthCompare || format.depthWrite;
	pso.DepthStencilState.DepthWriteMask = format.depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
	pso.DepthStencilState.DepthFunc = format.depthCompare ? D3D12_COMPARISON_FUNC_LESS : D3D12_COMPARISON_FUNC_ALWAYS;
	const Stencil stencil = format.stencil.enabled ? format.stencil : Stencil{};
	pso.DepthStencilState.StencilEnable = stencil.enabled;
	pso.DepthStencilState.StencilReadMask = stencil.readMask;
	pso.DepthStencilState.StencilWriteMask = stencil.writeMask;
	pso.DepthStencilState.FrontFace = stencil.front;
	pso.DepthStencilState.BackFace = stencil.back;
	pso.BlendState.RenderTarget[0] = blendState(format);
	pso.SampleMask = UINT_MAX;
	pso.SampleDesc.Count = 1;
	pso.NumRenderTargets = 1;
	pso.RTVFormats[0] = format.color;
	if (_hasGBuffer) {
		pso.NumRenderTargets += ExtraGBufferTargets;
		std::copy(format.gBufferFormats.begin(), format.gBufferFormats.end(), pso.RTVFormats + 1);
	}
	pso.DSVFormat = format.depth;
	check(_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(_pipeline.GetAddressOf())),
		"Create stock native D3D12 forward model pipeline");
}

void ForwardModel::bind(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const Target& target, const FrameUpload::Slice& constants, const TextureUpload& diffuse,
	const D3D12_SAMPLER_DESC& sampler, const TextureUpload* glow, UINT8 stencilRef, const FrameUpload::Slice* warp,
	const FrameUpload::Slice* transforms, const TextureUpload* specular, const TextureUpload* normal,
	const TextureUpload* ambient) const
{
	constexpr auto alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
	constexpr UINT paddedSize = (ModelDataBytes + alignment - 1) & ~(alignment - 1);
	constexpr UINT warpPaddedSize = (ModelWarpBytes + alignment - 1) & ~(alignment - 1);
	if (!list || !target.color.ptr || _hasDepth != (target.depth.ptr != 0) || target.viewport.Width <= 0 ||
		target.viewport.Height <= 0 || target.scissor.left >= target.scissor.right ||
		target.scissor.top >= target.scissor.bottom || !constants.resource || !constants.gpu ||
		constants.gpu % alignment || constants.size < paddedSize || !diffuse.available(upload) ||
		_normalSpec != (specular != nullptr) || _normalSpec != (normal != nullptr) ||
		(specular && (!specular->available(upload) || specular->layerCount() != 1)) ||
		(normal && (!normal->available(upload) || normal->layerCount() != 1)) ||
		_ambient != (ambient != nullptr) || (ambient && (!ambient->available(upload) || ambient->layerCount() != 1)) ||
		_glow != (glow != nullptr) || (glow && (!glow->available(upload) || (_hasGBuffer && glow->layerCount() != 1))) ||
		_hullOptics != (warp != nullptr) || (warp &&
			(!warp->resource || !warp->gpu || warp->gpu % alignment || warp->size < warpPaddedSize))) {
		throw std::invalid_argument("Invalid stock model draw resources or targets");
	}
	if (std::any_of(target.gBuffer.begin(), target.gBuffer.end(), [this](D3D12_CPU_DESCRIPTOR_HANDLE handle) {
			return _hasGBuffer != (handle.ptr != 0);
		})) {
		throw std::invalid_argument("Stock model targets do not match the pipeline attachment count");
	}
	upload.retain(diffuse.resource());
	if (glow) {
		upload.retain(glow->resource());
	}
	if (specular) {
		upload.retain(specular->resource());
		upload.retain(normal->resource());
	}
	if (ambient) {
		upload.retain(ambient->resource());
	}
	const auto tables = _layout.reserve(descriptors);
	const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{constants.gpu, paddedSize};
	_device->CreateConstantBufferView(&cbv, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, ModelSpace, 0));
	if (warp) {
		const D3D12_CONSTANT_BUFFER_VIEW_DESC warpView{warp->gpu, warpPaddedSize};
		_device->CreateConstantBufferView(&warpView,
			_layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, ModelSpace, 8));
	}
	auto slotFor = [&](D3D12_DESCRIPTOR_RANGE_TYPE type, UINT reg) {
		return _layout.cpuSlot(tables, type, ModelSpace, reg);
	};
	if (_batchedTransforms != (transforms != nullptr) ||
		(transforms && (!transforms->resource || transforms->offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT ||
			!transforms->size || transforms->size % (16 * sizeof(float)) || transforms->size / sizeof(UINT) > UINT_MAX ||
			transforms->offset > transforms->resource->GetDesc().Width ||
			transforms->size > transforms->resource->GetDesc().Width - transforms->offset))) {
		throw std::invalid_argument("Stock batched model requires its bounded native transform SRV");
	}
	if (transforms) {
		D3D12_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = DXGI_FORMAT_R32_TYPELESS;
		view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		view.Buffer.FirstElement = transforms->offset / sizeof(UINT);
		view.Buffer.NumElements = static_cast<UINT>(transforms->size / sizeof(UINT));
		view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		_device->CreateShaderResourceView(transforms->resource, &view,
			slotFor(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, TransformRegister));
	}
	const auto unusedMaterial = nullTexture(D3D12_SRV_DIMENSION_TEXTURE2DARRAY);
	diffuse.createArrayView(slotFor(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, DiffuseRegister));
	for (UINT reg = DiffuseRegister + 1; reg < DiffuseRegister + MaterialSlots; ++reg) {
		const auto slot = slotFor(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, reg);
		if (reg == GlowRegister && glow) {
			glow->createArrayView(slot);
		} else if (reg == SpecularRegister && specular) {
			specular->createArrayView(slot);
		} else if (reg == NormalRegister && normal) {
			normal->createArrayView(slot);
		} else if (reg == AmbientRegister && ambient) {
			ambient->createArrayView(slot);
		} else {
			_device->CreateShaderResourceView(nullptr, &unusedMaterial, slot);
		}
	}
	const auto unusedScene = nullTexture(D3D12_SRV_DIMENSION_TEXTURE2D);
	_device->CreateShaderResourceView(nullptr, &unusedScene, slotFor(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, SceneRegister));
	for (UINT reg = DiffuseRegister; reg < DiffuseRegister + MaterialSlots; ++reg) {
		_device->CreateSampler(&sampler, slotFor(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, reg));
	}
	_device->CreateSampler(&sampler, slotFor(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, SceneRegister));
	_layout.apply(list, descriptors, tables);
	list->SetPipelineState(_pipeline.Get());
	if (_hasGBuffer) {
		std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 1 + ExtraGBufferTargets> targets{};
		targets.front() = target.color;
		std::copy(target.gBuffer.begin(), target.gBuffer.end(), targets.begin() + 1);
		list->OMSetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), FALSE, &target.depth);
	} else {
		list->OMSetRenderTargets(1, &target.color, FALSE, _hasDepth ? &target.depth : nullptr);
	}
	list->OMSetStencilRef(stencilRef);
	list->RSSetViewports(1, &target.viewport);
	list->RSSetScissorRects(1, &target.scissor);
}

} // namespace graphics::directx12
