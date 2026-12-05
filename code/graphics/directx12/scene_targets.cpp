#include "scene_targets.h"
#include "fullscreen_pass.h"
#include "shader_pack.h"

#include <algorithm>
#include <iterator>

namespace graphics::directx12 {
namespace {

constexpr DXGI_FORMAT Hdr = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT DepthResource = DXGI_FORMAT_R24G8_TYPELESS;
constexpr DXGI_FORMAT DepthSample = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
constexpr auto SamplingState = static_cast<D3D12_RESOURCE_STATES>(
	D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
constexpr std::array<DXGI_FORMAT, SceneTargets::ColorCount> Formats{
	Hdr, Hdr, Hdr, DXGI_FORMAT_R8G8B8A8_UNORM, Hdr, Hdr,
};
// Match the explicit-renderer scene start in VulkanRendererLoop.cpp.
constexpr std::array<std::array<float, 4>, SceneTargets::ColorCount> Defaults{{
	{0, 0, 0, 1}, {0, 0, 0, 0}, {0, 0, 0, 0},
	{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0},
}};

D3D12_RESOURCE_DESC texture(UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags)
{
	D3D12_RESOURCE_DESC d{};
	d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	d.Width = width;
	d.Height = height;
	d.DepthOrArraySize = 1;
	d.MipLevels = 1;
	d.Format = format;
	d.SampleDesc.Count = 1;
	d.Flags = flags;
	return d;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* target, D3D12_RESOURCE_STATES before,
	D3D12_RESOURCE_STATES after, UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
{
	D3D12_RESOURCE_BARRIER b{};
	b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	b.Transition = {target, subresource, before, after};
	return b;
}

D3D12_SHADER_RESOURCE_VIEW_DESC hdrView(UINT firstMip = 0, UINT levels = 1)
{
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = Hdr;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MostDetailedMip = firstMip;
	view.Texture2D.MipLevels = levels;
	return view;
}

D3D12_TEXTURE_COPY_LOCATION copyLocation(ID3D12Resource* resource, UINT mip)
{
	D3D12_TEXTURE_COPY_LOCATION location{};
	location.pResource = resource;
	location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	location.SubresourceIndex = mip;
	return location;
}

} // namespace

struct SceneTargets::LensSnapshot {
	LensSnapshot(ID3D12Device* device, UINT width, UINT height, const StockShaderPair& shader)
	{
		for (UINT extent = std::max(width, height); extent > 1; extent >>= 1) {
			++levels;
		}
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		heap.CreationNodeMask = heap.VisibleNodeMask = 1;
		auto lens = texture(width, height, Hdr, D3D12_RESOURCE_FLAG_NONE);
		lens.MipLevels = static_cast<UINT16>(levels);
		check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &lens, SamplingState, nullptr,
			IID_PPV_ARGS(image.GetAddressOf())), "Allocate D3D12 mipmapped lens source");
		if (levels <= 1) {
			return;
		}
		const auto intermediate = texture(std::max(1u, width >> 1), std::max(1u, height >> 1), Hdr,
			D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &intermediate,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(scratch.GetAddressOf())),
			"Allocate D3D12 lens mip scratch surface");
		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		heapDesc.NumDescriptors = 1;
		check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(rtvs.GetAddressOf())),
			"Create D3D12 lens mip RTV heap");
		rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
		device->CreateRenderTargetView(scratch.Get(), nullptr, rtv);
		downsample = std::make_unique<FullscreenPass>(device, Hdr, 0, shader.vertex, shader.pixel);
	}

	void copyBase(ID3D12GraphicsCommandList* list, ID3D12Resource* source,
		D3D12_RESOURCE_STATES sourceState) const
	{
		const D3D12_RESOURCE_BARRIER before[]{
			transition(source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE),
			transition(image.Get(), SamplingState, D3D12_RESOURCE_STATE_COPY_DEST, 0),
		};
		list->ResourceBarrier(static_cast<UINT>(std::size(before)), before);
		const auto src = copyLocation(source, 0);
		const auto dst = copyLocation(image.Get(), 0);
		list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		const D3D12_RESOURCE_BARRIER after[]{
			transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState),
			transition(image.Get(), D3D12_RESOURCE_STATE_COPY_DEST, SamplingState, 0),
		};
		list->ResourceBarrier(static_cast<UINT>(std::size(after)), after);
	}

	void buildMips(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		UINT width, UINT height) const
	{
		for (UINT level = 1; level < levels; ++level) {
			const UINT w = std::max(1u, width >> level), h = std::max(1u, height >> level);
			// Only the previous level is in the SRV. Downsample with a
			// linear sample at each destination pixel center, matching Vulkan's
			// filtered blit for non-power-of-two and non-square extents.
			downsample->draw(list, descriptors, upload, {scratch.Get(), rtv, w, h},
				{image.Get(), hdrView(level - 1)});
			list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
			const D3D12_RESOURCE_BARRIER before[]{
				transition(scratch.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
				transition(image.Get(), SamplingState, D3D12_RESOURCE_STATE_COPY_DEST, level),
			};
			list->ResourceBarrier(static_cast<UINT>(std::size(before)), before);
			const auto src = copyLocation(scratch.Get(), 0);
			const auto dst = copyLocation(image.Get(), level);
			const D3D12_BOX area{0, 0, 0, w, h, 1};
			list->CopyTextureRegion(&dst, 0, 0, 0, &src, &area);
			const D3D12_RESOURCE_BARRIER after[]{
				transition(scratch.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
				transition(image.Get(), D3D12_RESOURCE_STATE_COPY_DEST, SamplingState, level),
			};
			list->ResourceBarrier(static_cast<UINT>(std::size(after)), after);
		}
	}

	Microsoft::WRL::ComPtr<ID3D12Resource> image, scratch;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvs;
	D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
	std::unique_ptr<FullscreenPass> downsample;
	UINT levels = 1;
};

SceneTargets::SceneTargets(ID3D12Device* device, UINT width, UINT height)
	: _device(device), _width(width), _height(height)
{
	if (!device || !width || !height) {
		throw std::invalid_argument("D3D12 scene targets require a device and nonzero extent");
	}

	D3D12_DESCRIPTOR_HEAP_DESC desc{};
	desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	desc.NumDescriptors = ColorCount;
	check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(_rtvs.GetAddressOf())), "Create D3D12 scene color descriptor heap");
	desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
	desc.NumDescriptors = 1;
	check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(_dsv.GetAddressOf())), "Create D3D12 scene depth descriptor heap");

	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = 1;
	heap.VisibleNodeMask = 1;
	auto rtv = _rtvs->GetCPUDescriptorHandleForHeapStart();
	const auto stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	for (UINT i = 0; i < ColorCount; ++i, rtv.ptr += stride) {
		const auto attachment = texture(width, height, Formats[i], D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		D3D12_CLEAR_VALUE optimized{};
		optimized.Format = Formats[i];
		for (UINT channel = 0; channel < 4; ++channel) {
			optimized.Color[channel] = Defaults[i][channel];
		}
		check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &attachment, SamplingState, &optimized,
			IID_PPV_ARGS(_colors[i].GetAddressOf())), "Allocate D3D12 scene color surface");
		device->CreateRenderTargetView(_colors[i].Get(), nullptr, rtv);
		_colorHandles[i] = rtv;
	}

	const auto depth = texture(width, height, DepthResource, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
	D3D12_CLEAR_VALUE depthClear{};
	depthClear.Format = DepthFormat;
	depthClear.DepthStencil = {1.0f, 0};
	check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &depth, SamplingState, &depthClear,
		IID_PPV_ARGS(_depth.GetAddressOf())), "Allocate sampleable D3D12 scene depth/stencil surface");
	D3D12_DEPTH_STENCIL_VIEW_DESC view{};
	view.Format = DepthFormat;
	view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
	_depthHandle = _dsv->GetCPUDescriptorHandleForHeapStart();
	device->CreateDepthStencilView(_depth.Get(), &view, _depthHandle);
}

SceneTargets::~SceneTargets() = default;

void SceneTargets::beginGeometry(ID3D12GraphicsCommandList* list, bool clear)
{
	if (_active || !list) {
		throw std::logic_error("Cannot start a second D3D12 scene geometry pass");
	}
	std::array<D3D12_RESOURCE_BARRIER, ColorCount + 1> barriers{};
	for (UINT i = 0; i < ColorCount; ++i) {
		barriers[i] = transition(_colors[i].Get(), SamplingState, D3D12_RESOURCE_STATE_RENDER_TARGET);
	}
	barriers.back() = transition(_depth.Get(), SamplingState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	list->OMSetRenderTargets(ColorCount, _colorHandles.data(), FALSE, &_depthHandle);
	if (clear) {
		for (UINT i = 0; i < ColorCount; ++i) {
			list->ClearRenderTargetView(_colorHandles[i], Defaults[i].data(), 0, nullptr);
		}
		list->ClearDepthStencilView(_depthHandle, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
	}
	_active = list;
	_phase = Phase::Forward;
	_deferredFinished = false;
	_effectReady = _lensReady = _particleDepthReading = false;
}

void SceneTargets::endGeometry(ID3D12GraphicsCommandList* list)
{
	requirePhase(list, Phase::Forward);
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	std::array<D3D12_RESOURCE_BARRIER, ColorCount + 1> barriers{};
	for (UINT i = 0; i < ColorCount; ++i) {
		barriers[i] = transition(_colors[i].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, SamplingState);
	}
	barriers.back() = transition(_depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, SamplingState);
	list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	_active = nullptr;
	_effectReady = _lensReady = false;
}

void SceneTargets::abandonGeometry() noexcept
{
	_active = nullptr;
	_phase = Phase::Forward;
	_deferredFinished = false;
	_effectReady = _lensReady = _particleDepthReading = false;
}

SceneTargets::SampledColor SceneTargets::beginParticleDepth(ID3D12GraphicsCommandList* list)
{
	requirePhase(list, Phase::Forward);
	if (_deferredFinished) {
		throw std::logic_error("D3D12 soft particles do not yet support deferred scene-depth semantics");
	}
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const auto barrier = transition(_depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	list->ResourceBarrier(1, &barrier);
	_particleDepthReading = true;
	return describeDepth();
}

void SceneTargets::endParticleDepth(ID3D12GraphicsCommandList* list)
{
	if (!list || list != _active || !_particleDepthReading || _phase != Phase::Forward) {
		throw std::logic_error("D3D12 soft particle depth was not bound on this command list");
	}
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const auto barrier = transition(_depth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
		D3D12_RESOURCE_STATE_DEPTH_WRITE);
	list->ResourceBarrier(1, &barrier);
	_particleDepthReading = false;
	restoreGeometryTargets(list);
}

void SceneTargets::requirePhase(ID3D12GraphicsCommandList* list, Phase phase) const
{
	if (!list || list != _active || _phase != phase || _particleDepthReading) {
		throw std::logic_error("D3D12 scene attachment operation requires the matching active pass and command list");
	}
}

void SceneTargets::beginDeferredGeometry(ID3D12GraphicsCommandList* list, bool clearNonColor)
{
	requirePhase(list, Phase::Forward);
	if (_deferredFinished || _effectReady || _lensReady) {
		throw std::logic_error("D3D12 deferred geometry must precede scene-effect captures and cannot repeat");
	}
	auto* scene = _colors[static_cast<UINT>(Color::Scene)].Get();
	auto* emissive = _colors[static_cast<UINT>(Color::Emissive)].Get();
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const D3D12_RESOURCE_BARRIER before[]{
		transition(scene, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
		transition(emissive, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST),
	};
	list->ResourceBarrier(static_cast<UINT>(std::size(before)), before);
	list->CopyResource(emissive, scene);
	const D3D12_RESOURCE_BARRIER after[]{
		transition(scene, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
		transition(emissive, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET),
	};
	list->ResourceBarrier(static_cast<UINT>(std::size(after)), after);
	list->OMSetRenderTargets(DeferredOutputCount, _colorHandles.data(), FALSE, &_depthHandle);
	if (clearNonColor) {
		// Like the stock single-sample pass, preserve incoming emissive
		// and depth; only the optional G-buffer channels are reset here.
		for (const auto color : {Color::Position, Color::Normal, Color::Specular, Color::Composite}) {
			const auto index = static_cast<UINT>(color);
			list->ClearRenderTargetView(_colorHandles[index], Defaults[index].data(), 0, nullptr);
		}
	}
	_phase = Phase::DeferredGeometry;
}

SceneTargets::DeferredGeometryViews SceneTargets::deferredGeometryViews(ID3D12GraphicsCommandList* list) const
{
	requirePhase(list, Phase::DeferredGeometry);
	DeferredGeometryViews result{{}, _depthHandle, _width, _height};
	std::copy_n(_colorHandles.begin(), result.colors.size(), result.colors.begin());
	return result;
}

SceneTargets::DeferredLightingViews SceneTargets::beginDeferredLighting(ID3D12GraphicsCommandList* list)
{
	requirePhase(list, Phase::DeferredGeometry);
	const auto compositeIndex = static_cast<UINT>(Color::Composite);
	const auto emissiveIndex = static_cast<UINT>(Color::Emissive);
	auto* emissive = _colors[emissiveIndex].Get();
	auto* composite = _colors[compositeIndex].Get();
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	std::array<D3D12_RESOURCE_BARRIER, ColorCount + 1> before{};
	for (UINT i = 0; i < DeferredOutputCount; ++i) {
		before[i] = transition(_colors[i].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
			i == emissiveIndex ? D3D12_RESOURCE_STATE_COPY_SOURCE : SamplingState);
	}
	before[compositeIndex] = transition(composite, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
	before.back() = transition(_depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, SamplingState);
	list->ResourceBarrier(static_cast<UINT>(before.size()), before.data());
	list->CopyResource(composite, emissive);
	const D3D12_RESOURCE_BARRIER after[]{
		transition(emissive, D3D12_RESOURCE_STATE_COPY_SOURCE, SamplingState),
		transition(composite, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET),
	};
	list->ResourceBarrier(static_cast<UINT>(std::size(after)), after);
	list->OMSetRenderTargets(1, &_colorHandles[compositeIndex], FALSE, nullptr);
	_phase = Phase::DeferredLighting;

	DeferredLightingViews result{{}, describeDepth(), composite, _colorHandles[compositeIndex], _width, _height};
	for (UINT i = 0; i < DeferredOutputCount; ++i) {
		result.colors[i] = describeColor(static_cast<Color>(i));
	}
	return result;
}

void SceneTargets::finishDeferredLighting(ID3D12GraphicsCommandList* list)
{
	requirePhase(list, Phase::DeferredLighting);
	const auto sceneIndex = static_cast<UINT>(Color::Scene);
	auto* scene = _colors[sceneIndex].Get();
	auto* composite = _colors[static_cast<UINT>(Color::Composite)].Get();
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const D3D12_RESOURCE_BARRIER before[]{
		transition(composite, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
		transition(scene, SamplingState, D3D12_RESOURCE_STATE_COPY_DEST),
	};
	list->ResourceBarrier(static_cast<UINT>(std::size(before)), before);
	list->CopyResource(scene, composite);
	std::array<D3D12_RESOURCE_BARRIER, ColorCount + 1> after{};
	for (UINT i = 0; i < ColorCount; ++i) {
		const auto previous = i == sceneIndex ? D3D12_RESOURCE_STATE_COPY_DEST :
			(i == static_cast<UINT>(Color::Composite) ? D3D12_RESOURCE_STATE_COPY_SOURCE : SamplingState);
		after[i] = transition(_colors[i].Get(), previous, D3D12_RESOURCE_STATE_RENDER_TARGET);
	}
	after.back() = transition(_depth.Get(), SamplingState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	list->ResourceBarrier(static_cast<UINT>(after.size()), after.data());
	_phase = Phase::Forward;
	_deferredFinished = true;
	restoreGeometryTargets(list);
}

void SceneTargets::requireActiveSnapshotList(ID3D12GraphicsCommandList* list) const
{
	requirePhase(list, Phase::Forward);
}

void SceneTargets::restoreGeometryTargets(ID3D12GraphicsCommandList* list) const noexcept
{
	list->OMSetRenderTargets(_deferredFinished ? 1 : ColorCount, _colorHandles.data(), FALSE, &_depthHandle);
}

void SceneTargets::captureEffectSnapshot(ID3D12GraphicsCommandList* list)
{
	requireActiveSnapshotList(list);
	if (!_effect) {
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		heap.CreationNodeMask = 1;
		heap.VisibleNodeMask = 1;
		const auto desc = texture(_width, _height, Hdr, D3D12_RESOURCE_FLAG_NONE);
		check(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, SamplingState, nullptr,
			IID_PPV_ARGS(_effect.GetAddressOf())), "Allocate D3D12 HDR scene effect snapshot");
	}

	// The scene color is still bound for writes when the engine requests
	// this copy. Order those writes and any reads of the previous snapshot
	// before copying; afterwards restore the HDR attachments without clears.
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	auto* scene = _colors[static_cast<UINT>(Color::Scene)].Get();
	const D3D12_RESOURCE_BARRIER before[]{
		transition(scene, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
		transition(_effect.Get(), SamplingState, D3D12_RESOURCE_STATE_COPY_DEST),
	};
	list->ResourceBarrier(static_cast<UINT>(std::size(before)), before);
	list->CopyResource(_effect.Get(), scene);
	const D3D12_RESOURCE_BARRIER after[]{
		transition(scene, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
		transition(_effect.Get(), D3D12_RESOURCE_STATE_COPY_DEST, SamplingState),
	};
	list->ResourceBarrier(static_cast<UINT>(std::size(after)), after);
	restoreGeometryTargets(list);
	_effectReady = true;
	_lensReady = false;
}

void SceneTargets::captureEffectSnapshot(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
	FrameUpload& upload, bool wantLens, bool lensRefresh)
{
	requireActiveSnapshotList(list);
	if (wantLens && !_lensAttempted) {
		_lensAttempted = true;
		const auto shader = embeddedStockShader(StockShader::SceneCopy);
		if (shader) {
			try {
				_lens = std::make_unique<LensSnapshot>(_device.Get(), _width, _height, shader);
			} catch (const HResultError& error) {
				// Ordinary distortion remains usable when the optional
				// lens allocation or pipeline is unsupported. Never swallow
				// removal or other fatal/unclassified device errors.
				if (error.code() != E_OUTOFMEMORY && error.code() != E_INVALIDARG &&
					error.code() != DXGI_ERROR_UNSUPPORTED) {
					throw;
				}
			}
		}
	}
	const bool lensOnly = lensRefresh && wantLens && _lensReady;
	if (!lensOnly) {
		captureEffectSnapshot(list);
	}
	if (!wantLens || !_lens) {
		return;
	}

	_lensReady = false;
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	auto* source = lensOnly ? _colors[static_cast<UINT>(Color::Scene)].Get() : _effect.Get();
	_lens->copyBase(list, source, lensOnly ? D3D12_RESOURCE_STATE_RENDER_TARGET : SamplingState);
	try {
		_lens->buildMips(list, descriptors, upload, _width, _height);
	} catch (...) {
		restoreGeometryTargets(list);
		throw;
	}
	restoreGeometryTargets(list);
	_lensReady = true;
}

std::optional<SceneTargets::SampledColor> SceneTargets::sampledEffectSnapshot(ID3D12GraphicsCommandList* list) const
{
	if (!list || list != _active || !_effectReady) {
		return std::nullopt;
	}
	return SampledColor{_effect.Get(), hdrView()};
}

std::optional<SceneTargets::SampledColor> SceneTargets::sampledLensSnapshot(ID3D12GraphicsCommandList* list) const
{
	if (list && list == _active && _lensReady) {
		return SampledColor{_lens->image.Get(), hdrView(0, _lens->levels)};
	}
	return sampledEffectSnapshot(list);
}

DXGI_FORMAT SceneTargets::colorFormat(Color color)
{
	return Formats.at(static_cast<UINT>(color));
}

SceneTargets::WritableViews SceneTargets::sceneGeometryViews(ID3D12GraphicsCommandList* list) const
{
	requirePhase(list, Phase::Forward);
	return {_colorHandles[static_cast<UINT>(Color::Scene)], _depthHandle, _width, _height};
}

SceneTargets::SampledColor SceneTargets::sampledColor(Color color) const
{
	if (_active) {
		throw std::logic_error("Cannot sample D3D12 scene colors during geometry writes");
	}
	return describeColor(color);
}

SceneTargets::SampledColor SceneTargets::describeColor(Color color) const
{
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = colorFormat(color);
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MipLevels = 1;
	return {_colors.at(static_cast<UINT>(color)).Get(), view};
}

void SceneTargets::colorView(Color color, D3D12_CPU_DESCRIPTOR_HANDLE slot) const
{
	const auto sampled = sampledColor(color);
	_device->CreateShaderResourceView(sampled.image, &sampled.view, slot);
}

void SceneTargets::depthView(D3D12_CPU_DESCRIPTOR_HANDLE slot) const
{
	if (_active) {
		throw std::logic_error("Cannot sample D3D12 scene depth during geometry writes");
	}
	const auto sampled = describeDepth();
	_device->CreateShaderResourceView(sampled.image, &sampled.view, slot);
}

SceneTargets::SampledColor SceneTargets::describeDepth() const
{
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = DepthSample;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MipLevels = 1;
	return {_depth.Get(), view};
}

} // namespace graphics::directx12
