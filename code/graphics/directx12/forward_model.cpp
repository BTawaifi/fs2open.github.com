#include "forward_model.h"

#include <algorithm>

namespace graphics::directx12 {
namespace {

constexpr UINT ModelSpace = 1, DiffuseRegister = 32, MaterialSlots = 16, SceneRegister = 160;
constexpr UINT TransformRegister = 96;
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
	if (format.rayShadows) {
		ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 6, 1});
		ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, 160, 1});
	}
	if (format.rasterShadows) {
		ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 6, 1});
		for (const UINT reg : {64u, 224u}) {
			ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, reg, 1});
			ranges.push_back({D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 0, reg, 1});
		}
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
	  _batchedTransforms(format.batchedTransforms), _normalSpec(format.normalSpec), _ambient(format.ambient), _dynamicMaterial(format.dynamicMaterial), _rasterShadows(format.rasterShadows),
	  _rayShadows(format.rayShadows), _geometryMotion(format.geometryMotion), _samples(format.samples)
{
	if (!vertex.BytecodeLength || !pixel.BytecodeLength || !vertex.pShaderBytecode || !pixel.pShaderBytecode ||
		!input.NumElements || !input.pInputElementDescs || format.color == DXGI_FORMAT_UNKNOWN ||
		((format.depthCompare || format.depthWrite) && !_hasDepth)) {
		throw std::invalid_argument("Stock model pipeline requires shaders, vertex input, color and any enabled depth");
	}
	if (_samples != 1 && ((_samples != 4 && _samples != 8 && _samples != 16) || !_hasGBuffer || _geometryMotion)) {
		throw std::invalid_argument("Native MSAA model pipeline requires the 4x/8x/16x stock G-buffer without motion");
	}
	if (_rayShadows && (_rasterShadows || _geometryMotion || _hullOptics || _hasGBuffer || !_hasDepth ||
		!_dynamicMaterial || !format.depthCompare || !format.depthWrite || format.blend != Blend::Opaque ||
		format.samples != 1 || format.stencil.enabled)) {
		throw std::invalid_argument("Native forward rays require ordinary single-sample opaque geometry, without CSM or motion");
	}
	if (_geometryMotion && (!_dynamicMaterial || !_hasDepth || !format.depthCompare)) {
		throw std::invalid_argument("Native motion output requires stock dynamic scene geometry and a depth test");
	}
	if (format.stencil.enabled && format.depth != DXGI_FORMAT_D24_UNORM_S8_UINT &&
		format.depth != DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
		throw std::invalid_argument("Stock model stencil requires a stencil-capable DSV");
	}
	if (_hullOptics && (_hasGBuffer || !_hasDepth || !format.depthCompare || !format.depthWrite ||
		format.color != DXGI_FORMAT_R16G16B16A16_FLOAT ||
		format.blend != Blend::Opaque || format.colorWriteMask != D3D12_COLOR_WRITE_ENABLE_ALL)) {
		throw std::invalid_argument("Stock hull optics requires opaque color and depth writes to the signed-alpha FP16 forward scene");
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
	if (_batchedTransforms && !_hasGBuffer && !_dynamicMaterial) {
		throw std::invalid_argument("Native transform-buffer permutation requires a compatible model variant");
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
	pso.RasterizerState.MultisampleEnable = _samples > 1;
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
	pso.SampleDesc.Count = _samples;
	pso.NumRenderTargets = 1;
	pso.RTVFormats[0] = format.color;
	if (_hasGBuffer) {
		pso.NumRenderTargets += ExtraGBufferTargets;
		std::copy(format.gBufferFormats.begin(), format.gBufferFormats.end(), pso.RTVFormats + 1);
	}
	if (_geometryMotion) {
		pso.BlendState.IndependentBlendEnable = TRUE;
		for (UINT i = 1; i < pso.NumRenderTargets; ++i) {
			pso.BlendState.RenderTarget[i] = pso.BlendState.RenderTarget[0];
		}
		const auto index = pso.NumRenderTargets++;
		pso.RTVFormats[index] = DXGI_FORMAT_R16G16B16A16_FLOAT;
		auto& motion = pso.BlendState.RenderTarget[index];
		motion.BlendEnable = TRUE;
		motion.SrcBlend = D3D12_BLEND_SRC_ALPHA;
		motion.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
		motion.BlendOp = D3D12_BLEND_OP_ADD;
		motion.SrcBlendAlpha = D3D12_BLEND_ONE;
		motion.DestBlendAlpha = D3D12_BLEND_ZERO;
		motion.BlendOpAlpha = D3D12_BLEND_OP_ADD;
		motion.LogicOp = D3D12_LOGIC_OP_NOOP;
		// Coverage only selects the RGB source; stock Vulkan does not store
		// it in the motion texture.
		motion.RenderTargetWriteMask = (format.colorWriteMask & D3D12_COLOR_WRITE_ENABLE_RED) != 0
			? D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE
			: 0;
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
	bindMaps(list, descriptors, upload, target, constants, Maps{&diffuse, glow, specular, normal, ambient},
		sampler, stencilRef, warp, transforms);
}

void ForwardModel::bindMaps(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const Target& target, const FrameUpload::Slice& constants, const Maps& maps, const D3D12_SAMPLER_DESC& sampler,
	UINT8 stencilRef, const FrameUpload::Slice* warp, const FrameUpload::Slice* transforms, const RasterShadow* shadow,
	const SceneSample* scene, const RayShadow* ray) const
{
	constexpr auto alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
	constexpr UINT paddedSize = (ModelDataBytes + alignment - 1) & ~(alignment - 1);
	constexpr UINT warpPaddedSize = (ModelWarpBytes + alignment - 1) & ~(alignment - 1);
	if (!list || !target.color.ptr || target.samples != _samples || _hasDepth != (target.depth.ptr != 0) || target.viewport.Width <= 0 ||
		target.viewport.Height <= 0 || target.scissor.left >= target.scissor.right ||
		target.scissor.top >= target.scissor.bottom || !constants.resource || !constants.gpu ||
		constants.gpu % alignment || constants.size < paddedSize || (!_dynamicMaterial && (!maps.diffuse || _normalSpec != (maps.specular != nullptr) ||
			_normalSpec != (maps.normal != nullptr) || _ambient != (maps.ambient != nullptr) ||
			_glow != (maps.glow != nullptr) || maps.misc)) ||
		_hullOptics != (warp != nullptr) || (warp &&
			(!warp->resource || !warp->gpu || warp->gpu % alignment || warp->size < warpPaddedSize))) {
		throw std::invalid_argument("Invalid stock model draw resources or targets");
	}
	if (_geometryMotion != (target.motion.ptr != 0)) {
		throw std::invalid_argument("Native motion PSO and motion RTV must be selected together");
	}
	if (std::any_of(target.gBuffer.begin(), target.gBuffer.end(), [this](D3D12_CPU_DESCRIPTOR_HANDLE handle) {
			return _hasGBuffer != (handle.ptr != 0);
		})) {
		throw std::invalid_argument("Stock model targets do not match the pipeline attachment count");
	}
	for (const auto* map : {maps.diffuse, maps.glow, maps.specular, maps.normal, maps.ambient, maps.misc}) {
		if (map) {
			if (!map->available(upload) || ((_dynamicMaterial || (map != maps.diffuse &&
				(map != maps.glow || _hasGBuffer))) && map->layerCount() != 1)) {
				throw std::invalid_argument("Stock model requires a resident texture view");
			}
			upload.retain(map->resource());
		}
	}
	if (_rayShadows != (ray != nullptr) || (ray && shadow)) {
		throw std::invalid_argument("D3D12 forward rays require their own native TLAS lease");
	}
	if (ray && (ray->query.commands != list || !ray->query.address ||
		ray->query.address % D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT ||
		!ray->constants.gpu || ray->constants.gpu % alignment ||
		ray->constants.size != ((CascadeConstantBytes + alignment - 1) & ~(alignment - 1)))) {
		throw std::invalid_argument("DX12 forward ray bindings disagree with the active recording or constants ABI");
	}
	if (_rasterShadows != (shadow != nullptr)) {
		throw std::invalid_argument("D3D12 forward CSM needs its current native cascade binding");
	}
	if (shadow) {
		const auto& depth = shadow->depth;
		const auto& data = shadow->constants;
		if (_hasGBuffer || _hullOptics || !_dynamicMaterial || !depth.image ||
			depth.view.Format != ShadowCascades::SampleFormat ||
			depth.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DARRAY || !depth.view.Texture2DArray.ArraySize ||
			data.gpu % alignment || !data.gpu || data.size != ((CascadeConstantBytes + alignment - 1) & ~(alignment - 1))) {
			throw std::invalid_argument("D3D12 forward shadow binding disagrees with native shader resources");
		}
		upload.retain(depth.image);
	}
	if (scene) {
		if (_hasGBuffer || !scene->image || scene->view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
			scene->view.Texture2D.MipLevels != 1 || scene->view.Texture2D.MostDetailedMip ||
			scene->view.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
			throw std::invalid_argument("D3D12 cloak needs a current, separate HDR world composite");
		}
		upload.retain(scene->image);
	}
	const auto tables = _layout.reserve(descriptors);
	if (ray) {
		const D3D12_CONSTANT_BUFFER_VIEW_DESC constants{ray->constants.gpu, static_cast<UINT>(ray->constants.size)};
		_device->CreateConstantBufferView(&constants, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 6));
		D3D12_SHADER_RESOURCE_VIEW_DESC as{};
		as.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
		as.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		as.RaytracingAccelerationStructure.Location = ray->query.address;
		_device->CreateShaderResourceView(nullptr, &as, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, 160));
	}
	if (shadow) {
		const auto& depth = shadow->depth;
		const auto& data = shadow->constants;
		const D3D12_CONSTANT_BUFFER_VIEW_DESC cascade{data.gpu, static_cast<UINT>(data.size)};
		_device->CreateConstantBufferView(&cascade, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, 6));
		for (const UINT reg : {64u, 224u}) {
			_device->CreateShaderResourceView(depth.image, &depth.view,
				_layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, reg));
			const auto s = reg == 64 ? ShadowCascades::comparisonSampler() : ShadowCascades::rawSampler();
			_device->CreateSampler(&s, _layout.cpuSlot(tables, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 0, reg));
		}
	}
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
	const TextureUpload* textures[MaterialSlots]{maps.diffuse, maps.glow, maps.specular, maps.normal,
		nullptr, maps.ambient, maps.misc};
	for (UINT i = 0; i < MaterialSlots; ++i) {
		const auto slot = slotFor(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, DiffuseRegister + i);
		if (textures[i]) {
			textures[i]->createArrayView(slot);
		} else {
			_device->CreateShaderResourceView(nullptr, &unusedMaterial, slot);
		}
	}
	const auto unusedScene = nullTexture(D3D12_SRV_DIMENSION_TEXTURE2D);
	_device->CreateShaderResourceView(scene ? scene->image : nullptr, scene ? &scene->view : &unusedScene,
		slotFor(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, SceneRegister));
	for (UINT reg = DiffuseRegister; reg < DiffuseRegister + MaterialSlots; ++reg) {
		_device->CreateSampler(&sampler, slotFor(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, reg));
	}
	auto sceneSampler = sampler;
	sceneSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sceneSampler.AddressU = sceneSampler.AddressV = sceneSampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	_device->CreateSampler(&sceneSampler, slotFor(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, SceneRegister));
	_layout.apply(list, descriptors, tables);
	list->SetPipelineState(_pipeline.Get());
	std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 2 + ExtraGBufferTargets> targets{};
	UINT targetCount = 1;
	targets[0] = target.color;
	if (_hasGBuffer) {
		std::copy(target.gBuffer.begin(), target.gBuffer.end(), targets.begin() + 1);
		targetCount += ExtraGBufferTargets;
	}
	if (_geometryMotion) {
		targets[targetCount++] = target.motion;
	}
	list->OMSetRenderTargets(targetCount, targets.data(), FALSE, _hasDepth ? &target.depth : nullptr);
	list->OMSetStencilRef(stencilRef);
	list->RSSetViewports(1, &target.viewport);
	list->RSSetScissorRects(1, &target.scissor);
}

} // namespace graphics::directx12
