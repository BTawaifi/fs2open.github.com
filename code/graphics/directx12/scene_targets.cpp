#include "scene_targets.h"
#include "fullscreen_pass.h"
#include "shader_pack.h"
#include "stock_msaa_resolve.h"

#include <algorithm>
#include <iterator>

namespace graphics::directx12 {
namespace {

constexpr DXGI_FORMAT Hdr = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr std::array<float, 4> MotionClear{1000, 0, 0, 0};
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

SceneTargets::SceneTargets(ID3D12Device* device, UINT width, UINT height, bool geometryMotion)
	: _device(device), _width(width), _height(height)
{
	if (!device || !width || !height) {
		throw std::invalid_argument("D3D12 scene targets require a device and nonzero extent");
	}

	D3D12_DESCRIPTOR_HEAP_DESC desc{};
	desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	desc.NumDescriptors = ColorCount + (geometryMotion ? 1 : 0);
	check(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(_rtvs.GetAddressOf())), "Create D3D12 scene color descriptor heap");
	desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
	desc.NumDescriptors = 4;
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

	if (geometryMotion) {
		const auto attachment = texture(width, height, Hdr, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		D3D12_CLEAR_VALUE clear{};
		clear.Format = Hdr;
		std::copy(MotionClear.begin(), MotionClear.end(), clear.Color);
		check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &attachment, SamplingState, &clear,
			IID_PPV_ARGS(_geometryMotion.GetAddressOf())), "Allocate D3D12 scene geometry motion");
		_motionHandle = rtv;
		device->CreateRenderTargetView(_geometryMotion.Get(), nullptr, _motionHandle);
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
	view.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL;
	_readDepthHandle = _depthHandle;
	_readDepthHandle.ptr += 2 * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	device->CreateDepthStencilView(_depth.Get(), &view, _readDepthHandle);
}

SceneTargets::~SceneTargets() = default;

void SceneTargets::beginGeometry(ID3D12GraphicsCommandList* list, bool clear, FrameUpload* upload)
{
	if (_active || !list) {
		throw std::logic_error("Cannot start a second D3D12 scene geometry pass");
	}
	if (_geometryMotion) {
		if (!clear || !upload) {
			throw std::invalid_argument("Native motion requires a cleared scene and active upload slot");
		}
		auto ticket = upload->ticket();
		if (upload->owns(_motionTicket)) {
			throw std::logic_error("Native geometry motion allows one cleared scene per recording segment");
		}
		upload->retain(_geometryMotion.Get());
		upload->retain(_depth.Get());
		_motionTicket = std::move(ticket);
		_motionList = list;
		const auto barrier = transition(_geometryMotion.Get(), SamplingState, D3D12_RESOURCE_STATE_RENDER_TARGET);
		list->ResourceBarrier(1, &barrier);
		list->ClearRenderTargetView(_motionHandle, MotionClear.data(), 0, nullptr);
	}
	std::array<D3D12_RESOURCE_BARRIER, ColorCount + 1> barriers{};
	for (UINT i = 0; i < ColorCount; ++i) {
		barriers[i] = transition(_colors[i].Get(), SamplingState, D3D12_RESOURCE_STATE_RENDER_TARGET);
	}
	barriers.back() = transition(_depth.Get(), SamplingState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());

	if (clear) {
		for (UINT i = 0; i < ColorCount; ++i) {
			list->ClearRenderTargetView(_colorHandles[i], Defaults[i].data(), 0, nullptr);
		}
		list->ClearDepthStencilView(_depthHandle, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
	}
	_active = list;
	_temporalParticles = false;
	_phase = Phase::Forward;
	_msaaWorldAllowed = clear && !_geometryMotion;
	_deferredFinished = false;
	_cockpitDepthActive = _cockpitDepthFinished = _worldDeferredFinished = _worldPositionOverwritten = false;
	_effectReady = _modelEffectReady = _lensReady = _particleDepthReading = _particleReadsPosition = false;
	restoreGeometryTargets(list);
}

void SceneTargets::endGeometry(ID3D12GraphicsCommandList* list)
{
	requirePhase(list, Phase::Forward);
	if (_cockpitDepthActive) {
		throw std::logic_error("Restore D3D12 world depth before closing the scene");
	}
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	std::array<D3D12_RESOURCE_BARRIER, ColorCount + 1> barriers{};
	for (UINT i = 0; i < ColorCount; ++i) {
		barriers[i] = transition(_colors[i].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, SamplingState);
	}
	barriers.back() = transition(_depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, SamplingState);
	list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	if (_geometryMotion) {
		const auto barrier = transition(_geometryMotion.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, SamplingState);
		list->ResourceBarrier(1, &barrier);
	}
	if (_temporalParticles) {
		const D3D12_RESOURCE_BARRIER masks[]{
			transition(_particleMasks[0].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, SamplingState),
			transition(_particleMasks[1].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, SamplingState)};
		list->ResourceBarrier(2, masks);
	}

	_active = nullptr;
	_effectReady = _modelEffectReady = _lensReady = false;
}

void SceneTargets::abandonGeometry() noexcept
{
	_temporalParticles = false;
	_msaaTicket.reset();
	_msaaWorldAllowed = false;
	_motionTicket.reset();
	_motionList = nullptr;
	_active = nullptr;
	_phase = Phase::Forward;
	_deferredFinished = false;
	_cockpitDepthActive = _cockpitDepthFinished = _worldDeferredFinished = _worldPositionOverwritten = false;
	_effectReady = _modelEffectReady = _lensReady = _particleDepthReading = _particleReadsPosition = false;
}

ID3D12Resource* SceneTargets::activeDepthImage() const noexcept
{
	return _cockpitDepthActive ? _cockpitDepth.Get() : _depth.Get();
}

D3D12_CPU_DESCRIPTOR_HANDLE SceneTargets::activeDepthHandle() const noexcept
{
	return _cockpitDepthActive ? _cockpitDepthHandle : _depthHandle;
}

void SceneTargets::allocateCockpitDepth()
{
	if (_cockpitDepth) {
		return;
	}
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	const auto depth = texture(_width, _height, DepthResource, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
	D3D12_CLEAR_VALUE clear{};
	clear.Format = DepthFormat;
	clear.DepthStencil = {1.0f, 0};
	check(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &depth, SamplingState, &clear,
		IID_PPV_ARGS(_cockpitDepth.GetAddressOf())), "Allocate separate D3D12 cockpit depth/stencil");
	D3D12_DEPTH_STENCIL_VIEW_DESC view{};
	view.Format = DepthFormat;
	view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
	_cockpitDepthHandle = _depthHandle;
	_cockpitDepthHandle.ptr += _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	_device->CreateDepthStencilView(_cockpitDepth.Get(), &view, _cockpitDepthHandle);
	view.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL;
	_readCockpitDepthHandle = _readDepthHandle;
	_readCockpitDepthHandle.ptr += _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	_device->CreateDepthStencilView(_cockpitDepth.Get(), &view, _readCockpitDepthHandle);
}

void SceneTargets::beginCockpitDepth(ID3D12GraphicsCommandList* list)
{
	requirePhase(list, Phase::Forward);
	if (_cockpitDepthActive) {
		throw std::logic_error("D3D12 cockpit depth scopes cannot nest");
	}
	allocateCockpitDepth();
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const auto barrier = transition(_cockpitDepth.Get(), SamplingState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	list->ResourceBarrier(1, &barrier);
	list->ClearDepthStencilView(_cockpitDepthHandle, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
		1.0f, 0, 0, nullptr);
	_worldDeferredFinished = _deferredFinished;
	_deferredFinished = false;
	_cockpitDepthActive = true;
	restoreGeometryTargets(list);
}

void SceneTargets::endCockpitDepth(ID3D12GraphicsCommandList* list)
{
	requirePhase(list, Phase::Forward);
	if (!_cockpitDepthActive) {
		throw std::logic_error("No D3D12 cockpit depth scope to restore");
	}
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const auto barrier = transition(_cockpitDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, SamplingState);
	list->ResourceBarrier(1, &barrier);
	_cockpitDepthActive = false;
	_cockpitDepthFinished = true;
	_deferredFinished = _worldDeferredFinished;
	_worldDeferredFinished = false;
	restoreGeometryTargets(list);
}

SceneTargets::SampledColor SceneTargets::beginParticleDepth(ID3D12GraphicsCommandList* list, bool allowPosition)
{
	requirePhase(list, Phase::Forward);
	_particleReadsPosition = allowPosition && _deferredFinished && (_cockpitDepthActive || !_worldPositionOverwritten);
	auto source = _particleReadsPosition ? describeColor(Color::Position) : describeDepth();
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const auto barrier = transition(source.image,
		_particleReadsPosition ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_DEPTH_WRITE,
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	list->ResourceBarrier(1, &barrier);
	_particleDepthReading = true;
	return source;
}

void SceneTargets::endParticleDepth(ID3D12GraphicsCommandList* list)
{
	if (!list || list != _active || !_particleDepthReading || _phase != Phase::Forward) {
		throw std::logic_error("D3D12 soft particle depth was not bound on this command list");
	}
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const auto barrier = transition(_particleReadsPosition ? describeColor(Color::Position).image : activeDepthImage(),
		D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
		_particleReadsPosition ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_DEPTH_WRITE);
	list->ResourceBarrier(1, &barrier);
	_particleDepthReading = _particleReadsPosition = false;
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
	if (_deferredFinished || (!_cockpitDepthActive && (_effectReady || _lensReady))) {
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
	bindDeferredGeometryTargets(list);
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

void SceneTargets::beginMsaaDeferredGeometry(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
	FrameUpload& upload, const StockMsaaResolve& resolve)
{
	requirePhase(list, Phase::Forward);
	if (!_msaaWorldAllowed || _cockpitDepthActive || _deferredFinished || _effectReady || _lensReady ||
		(_msaa && _msaa->samples() != resolve.sampleCount())) {
		throw std::logic_error("DX12 MSAA requires a fresh cleared world scene, no motion, and a stable sample count");
	}
	if (!_msaa) {
		const auto copy = embeddedStockShader(StockShader::SceneCopy);
		if (!copy) {
			throw std::runtime_error("DX12 MSAA background seed requires audited stock scene-copy shaders");
		}
		_msaa = std::make_unique<StockMsaaGBuffer>(_device.Get(), _width, _height, resolve.sampleCount(), copy.vertex, copy.pixel);
	}
	const auto background = describeColor(Color::Scene);
	auto ticket = upload.ticket();
	_msaa->begin(list, descriptors, upload, {background.image, background.view});
	_msaaTicket = std::move(ticket);
	_msaaWorldAllowed = false;
	_phase = Phase::MsaaDeferredGeometry;
}

void SceneTargets::resolveMsaaDeferredGeometry(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
	FrameUpload& upload, const StockMsaaResolve& resolve, float horizontalFov)
{
	requirePhase(list, Phase::MsaaDeferredGeometry);
	if (!upload.owns(_msaaTicket) || _msaa->samples() != resolve.sampleCount()) {
		throw std::logic_error("DX12 MSAA resolve must use the raster recording and its matching sample count");
	}
	static_assert(DeferredOutputCount == StockMsaaResolve::ColorCount);
	StockMsaaResolve::Target target{{}, {}, _depth.Get(), _depthHandle, _width, _height};
	for (UINT i = 0; i < DeferredOutputCount; ++i) {
		target.colors[i] = _colors[i].Get();
		target.rtvs[i] = _colorHandles[i];
	}
	resolve.draw(list, descriptors, upload, _msaa->sources(), target, horizontalFov);
	_msaaTicket.reset();
	_phase = Phase::DeferredGeometry;
	bindDeferredGeometryTargets(list);
}

SceneTargets::DeferredGeometryViews SceneTargets::deferredGeometryViews(ID3D12GraphicsCommandList* list) const
{
	if (_phase == Phase::MsaaDeferredGeometry) {
		requirePhase(list, Phase::MsaaDeferredGeometry);
		return {_msaa->colorHandles(), _msaa->depthHandle(), _width, _height, {}, _msaa->samples()};
	}
	requirePhase(list, Phase::DeferredGeometry);
	DeferredGeometryViews result{{}, activeDepthHandle(), _width, _height, _motionHandle};
	std::copy_n(_colorHandles.begin(), result.colors.size(), result.colors.begin());
	return result;
}

void SceneTargets::beginDecals(ID3D12GraphicsCommandList* list)
{
	requirePhase(list, Phase::DeferredGeometry);
	auto* normal = _colors[static_cast<UINT>(Color::Normal)].Get();
	auto* depth = activeDepthImage();
	// After stock MSAA resolution these are the original single-sample
	// attachments, not the multisample aliases bound during model raster.
	if (normal == depth || normal->GetDesc().SampleDesc.Count != 1 || depth->GetDesc().SampleDesc.Count != 1 ||
		normal->GetDesc().Format != Hdr || depth->GetDesc().Format != DepthResource) {
		throw std::logic_error("DX12 decal snapshot requires resolved single-sample scene normal and depth");
	}
	if (!_decalNormal) {
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		heap.CreationNodeMask = heap.VisibleNodeMask = 1;
		auto desc = normal->GetDesc();
		desc.Flags = D3D12_RESOURCE_FLAG_NONE;
		check(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, SamplingState,
			nullptr, IID_PPV_ARGS(_decalNormal.GetAddressOf())), "Create D3D12 pre-decal normal snapshot");
	}
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const D3D12_RESOURCE_BARRIER before[]{
		transition(normal, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
		transition(_decalNormal.Get(), SamplingState, D3D12_RESOURCE_STATE_COPY_DEST),
		transition(depth, D3D12_RESOURCE_STATE_DEPTH_WRITE,
			D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
	};
	list->ResourceBarrier(static_cast<UINT>(std::size(before)), before);
	list->CopyResource(_decalNormal.Get(), normal);
	const D3D12_RESOURCE_BARRIER after[]{
		transition(normal, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
		transition(_decalNormal.Get(), D3D12_RESOURCE_STATE_COPY_DEST, SamplingState),
	};
	list->ResourceBarrier(static_cast<UINT>(std::size(after)), after);
	_phase = Phase::Decals;
}

SceneTargets::DecalViews SceneTargets::decalViews(ID3D12GraphicsCommandList* list) const
{
	requirePhase(list, Phase::Decals);
	auto normal = describeColor(Color::Normal);
	const auto depth = describeDepth();
	const auto readDepth = _cockpitDepthActive ? _readCockpitDepthHandle : _readDepthHandle;
	if (!_decalNormal || _decalNormal.Get() == normal.image || _decalNormal.Get() == depth.image ||
		!readDepth.ptr || readDepth.ptr == activeDepthHandle().ptr) {
		throw std::logic_error("DX12 decals require a distinct normal snapshot and the read-only resolved DSV");
	}
	normal.image = _decalNormal.Get();
	return {_colorHandles, readDepth, depth, normal, _width, _height};
}

void SceneTargets::endDecals(ID3D12GraphicsCommandList* list)
{
	requirePhase(list, Phase::Decals);
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const auto barrier = transition(activeDepthImage(),
		D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	list->ResourceBarrier(1, &barrier);
	bindDeferredGeometryTargets(list);
	_phase = Phase::DeferredGeometry;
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
	before.back() = transition(activeDepthImage(), D3D12_RESOURCE_STATE_DEPTH_WRITE, SamplingState);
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

void SceneTargets::finishDeferredLighting(ID3D12GraphicsCommandList* list, FrameDescriptors* descriptors,
	FrameUpload* upload, const FullscreenPass* fog, const void* fogData, const VolumetricDraw& volumetric)
{
	requirePhase(list, Phase::DeferredLighting);
	if (fog && (!descriptors || !upload || !fogData)) {
		throw std::invalid_argument("D3D12 deferred fog requires frame storage and constants");
	}
	const auto sceneIndex = static_cast<UINT>(Color::Scene);
	auto* scene = _colors[sceneIndex].Get();
	auto* composite = _colors[static_cast<UINT>(Color::Composite)].Get();
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const bool hasFog = fog || volumetric;
	const auto compositeRead = hasFog ? SamplingState : D3D12_RESOURCE_STATE_COPY_SOURCE;
	const auto sceneWrite = hasFog ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_COPY_DEST;
	const D3D12_RESOURCE_BARRIER before[]{
		transition(composite, D3D12_RESOURCE_STATE_RENDER_TARGET, compositeRead),
		transition(scene, SamplingState, sceneWrite),
	};
	list->ResourceBarrier(static_cast<UINT>(std::size(before)), before);
	try {
		if (fog) {
			const auto color = describeColor(Color::Composite);
			const auto sample = describeDepth();
			const FullscreenPass::Source depth{sample.image, sample.view};
			fog->draw(list, *descriptors, *upload, {scene, _colorHandles[sceneIndex], _width, _height},
				{color.image, color.view}, fogData, &depth);
			list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
			if (volumetric) {
				// Stock ordering: volume samples the fogged scene but the
				// original emissive. It cannot read its own RTV.
				const D3D12_RESOURCE_BARRIER copyIn[]{
					transition(scene, sceneWrite, D3D12_RESOURCE_STATE_COPY_SOURCE),
					transition(composite, compositeRead, D3D12_RESOURCE_STATE_COPY_DEST),
				};
				list->ResourceBarrier(static_cast<UINT>(std::size(copyIn)), copyIn);
				list->CopyResource(composite, scene);
				const D3D12_RESOURCE_BARRIER copyOut[]{
					transition(scene, D3D12_RESOURCE_STATE_COPY_SOURCE, sceneWrite),
					transition(composite, D3D12_RESOURCE_STATE_COPY_DEST, compositeRead),
				};
				list->ResourceBarrier(static_cast<UINT>(std::size(copyOut)), copyOut);
			}
		}
		if (volumetric) {
			volumetric({_colorHandles[sceneIndex], describeColor(Color::Composite), describeColor(Color::Emissive),
				describeDepth(), _width, _height});
			list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
		} else if (!fog) {
			list->CopyResource(scene, composite);
		}
	} catch (...) {
		list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
		const D3D12_RESOURCE_BARRIER abort[]{
			transition(composite, compositeRead, D3D12_RESOURCE_STATE_RENDER_TARGET),
			transition(scene, sceneWrite, SamplingState),
		};
		list->ResourceBarrier(static_cast<UINT>(std::size(abort)), abort);
		throw;
	}

	std::array<D3D12_RESOURCE_BARRIER, ColorCount + 1> after{};
	UINT barrierCount = 0;
	for (UINT i = 0; i < ColorCount; ++i) {
		const auto previous = i == sceneIndex ? sceneWrite :
			(i == static_cast<UINT>(Color::Composite) ? compositeRead : SamplingState);
		if (previous != D3D12_RESOURCE_STATE_RENDER_TARGET) {
			after[barrierCount++] = transition(_colors[i].Get(), previous, D3D12_RESOURCE_STATE_RENDER_TARGET);
		}
	}
	after[barrierCount++] = transition(activeDepthImage(), SamplingState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	list->ResourceBarrier(barrierCount, after.data());
	_phase = Phase::Forward;
	_deferredFinished = true;
	// Cockpit uses a fresh DSV but borrows and replaces the scene G-buffer.
	_worldPositionOverwritten |= _cockpitDepthActive;
	restoreGeometryTargets(list);
}

void SceneTargets::requireActiveSnapshotList(ID3D12GraphicsCommandList* list) const
{
	requirePhase(list, Phase::Forward);
	if (_cockpitDepthActive) {
		throw std::logic_error("Cannot overwrite the world scene snapshot inside a D3D12 cockpit depth scope");
	}
}

void SceneTargets::restoreGeometryTargets(ID3D12GraphicsCommandList* list) const noexcept
{
	const auto depth = activeDepthHandle();
	if (_geometryMotion) {
		const D3D12_CPU_DESCRIPTOR_HANDLE targets[]{_colorHandles[0], _motionHandle};
		list->OMSetRenderTargets(static_cast<UINT>(std::size(targets)), targets, FALSE, &depth);
	} else {
		list->OMSetRenderTargets(_deferredFinished ? 1 : ColorCount, _colorHandles.data(), FALSE, &depth);
	}
}

void SceneTargets::bindDeferredGeometryTargets(ID3D12GraphicsCommandList* list) const noexcept
{
	const auto depth = activeDepthHandle();
	if (_geometryMotion) {
		std::array<D3D12_CPU_DESCRIPTOR_HANDLE, DeferredOutputCount + 1> targets{};
		std::copy_n(_colorHandles.begin(), DeferredOutputCount, targets.begin());
		targets.back() = _motionHandle;
		list->OMSetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), FALSE, &depth);
	} else {
		list->OMSetRenderTargets(DeferredOutputCount, _colorHandles.data(), FALSE, &depth);
	}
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
	const bool lensOnly = lensRefresh && wantLens && _lensReady && !_lensFailed;
	if (!lensOnly) {
		captureEffectSnapshot(list);
	}
	if (!wantLens || !_lens || _lensFailed) {
		return;
	}

	_lensReady = false;
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	auto* source = lensOnly ? _colors[static_cast<UINT>(Color::Scene)].Get() : _effect.Get();
	_lens->copyBase(list, source, lensOnly ? D3D12_RESOURCE_STATE_RENDER_TARGET : SamplingState);
	try {
		_lens->buildMips(list, descriptors, upload, _width, _height);
	} catch (const HResultError& error) {
		restoreGeometryTargets(list);
		if (error.code() != E_OUTOFMEMORY && error.code() != DXGI_ERROR_UNSUPPORTED) {
			throw;
		}
		// Each completed mip dispatch left its resources in their normal
		// states; the failed allocation was before the next copy barriers.
		// Do not publish a partial chain or release objects already bound
		// by earlier passes in this recording.
		_lensFailed = true;
		if (lensOnly) {
			// Unlike the initial snapshot, a lens-only refresh did not
			// update the ordinary copy. Refresh it now, so the next bubble
			// still sees farther bubbles rendered earlier in this scene.
			captureEffectSnapshot(list);
		}
		return;
	} catch (...) {
		restoreGeometryTargets(list);
		throw;
	}
	restoreGeometryTargets(list);
	_lensReady = true;
}

std::optional<SceneTargets::SampledColor> SceneTargets::modelEffectSnapshot(ID3D12GraphicsCommandList* list)
{
	requirePhase(list, Phase::Forward);
	if (!_deferredFinished || _cockpitDepthActive || (!_modelEffectReady && _worldPositionOverwritten)) {
		// No current world composite exists in this scope. The forward
		// model callback binds transparent black, not an earlier frame.
		return std::nullopt;
	}
	if (!_modelEffectReady) {
		auto* composite = _colors[static_cast<UINT>(Color::Composite)].Get();
		if (!_modelEffect) {
			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_DEFAULT;
			heap.CreationNodeMask = heap.VisibleNodeMask = 1;
			auto desc = composite->GetDesc();
			desc.Flags = D3D12_RESOURCE_FLAG_NONE;
			check(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, SamplingState,
				nullptr, IID_PPV_ARGS(_modelEffect.GetAddressOf())), "Allocate D3D12 stock model-effect composite snapshot");
		}
		list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
		const D3D12_RESOURCE_BARRIER before[]{
			transition(composite, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
			transition(_modelEffect.Get(), SamplingState, D3D12_RESOURCE_STATE_COPY_DEST),
		};
		list->ResourceBarrier(static_cast<UINT>(std::size(before)), before);
		list->CopyResource(_modelEffect.Get(), composite);
		const D3D12_RESOURCE_BARRIER after[]{
			transition(composite, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
			transition(_modelEffect.Get(), D3D12_RESOURCE_STATE_COPY_DEST, SamplingState),
		};
		list->ResourceBarrier(static_cast<UINT>(std::size(after)), after);
		restoreGeometryTargets(list);
		_modelEffectReady = true;
	}
	auto view = describeColor(Color::Composite);
	view.image = _modelEffect.Get();
	return view;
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
	return {_colorHandles[static_cast<UINT>(Color::Scene)], activeDepthHandle(), _width, _height, _motionHandle};
}

SceneTargets::MotionResolveInputs SceneTargets::motionResolveInputs(ID3D12GraphicsCommandList* list,
	FrameUpload& upload) const
{
	if (!_geometryMotion || _active || !list || list != _motionList || !upload.owns(_motionTicket)) {
		throw std::logic_error("Native motion resolve requires the finished scene in this recording segment");
	}
	// Only the depth attachment changes in cockpit scope, as in Vulkan.
	// An authored cockpit sample carries its own inverse view Z in motion B;
	// faint cockpit samples preserve all of the existing RGB motion/depth.
	// The restored world depth is used only when no draw authored motion.
	MotionResolveInputs result{describeDepth(), {_geometryMotion.Get(), hdrView()}, describeColor(Color::Scene)};
	if (_temporalParticles) {
		auto maskView = hdrView();
		maskView.Format = DXGI_FORMAT_R8_UNORM;
		result.particles = ParticleCoverage{{_particleOpaqueSnapshot.Get(), hdrView()},
			{_particleMasks[0].Get(), maskView}, {_particleMasks[1].Get(), maskView}};
	}
	return result;
}

SceneTargets::ParticleMaskHandles SceneTargets::beginTemporalParticles(ID3D12GraphicsCommandList* list, FrameUpload& upload)
{
	requirePhase(list, Phase::Forward);
	if (_cockpitDepthActive || _deferredFinished || !_geometryMotion || !upload.owns(_motionTicket) || list != _motionList) {
		throw std::logic_error("Native temporal particles require the current opaque forward-motion scene");
	}
	if (_temporalParticles) {
		return _particleMaskHandles;
	}
	if (!_particleMaskRtvs) {
		D3D12_DESCRIPTOR_HEAP_DESC rtvs{};
		rtvs.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		rtvs.NumDescriptors = 2;
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		check(_device->CreateDescriptorHeap(&rtvs, IID_PPV_ARGS(heap.GetAddressOf())), "Create temporal-particle mask RTVs");
		D3D12_HEAP_PROPERTIES properties{};
		properties.Type = D3D12_HEAP_TYPE_DEFAULT;
		properties.CreationNodeMask = properties.VisibleNodeMask = 1;
		const auto opaque = texture(_width, _height, Hdr, D3D12_RESOURCE_FLAG_NONE);
		check(_device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &opaque, SamplingState, nullptr,
			IID_PPV_ARGS(_particleOpaqueSnapshot.ReleaseAndGetAddressOf())), "Allocate opaque temporal-particle snapshot");
		const auto mask = texture(_width, _height, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		auto handle = heap->GetCPUDescriptorHandleForHeapStart();
		const auto stride = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
		for (std::size_t i = 0; i < _particleMasks.size(); ++i) {
			check(_device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &mask, SamplingState, nullptr,
				IID_PPV_ARGS(_particleMasks[i].ReleaseAndGetAddressOf())), "Allocate temporal particle mask");
			_device->CreateRenderTargetView(_particleMasks[i].Get(), nullptr, handle);
			_particleMaskHandles[i] = handle;
			handle.ptr += stride;
		}
		_particleMaskRtvs = std::move(heap);
	}
	auto* scene = _colors[0].Get();
	upload.retain(scene);
	upload.retain(_particleOpaqueSnapshot.Get());
	for (const auto& mask : _particleMasks) {
		upload.retain(mask.Get());
	}
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	const D3D12_RESOURCE_BARRIER begin[]{
		transition(scene, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
		transition(_particleOpaqueSnapshot.Get(), SamplingState, D3D12_RESOURCE_STATE_COPY_DEST),
		transition(_particleMasks[0].Get(), SamplingState, D3D12_RESOURCE_STATE_RENDER_TARGET),
		transition(_particleMasks[1].Get(), SamplingState, D3D12_RESOURCE_STATE_RENDER_TARGET)};
	list->ResourceBarrier(4, begin);
	list->CopyResource(_particleOpaqueSnapshot.Get(), scene);
	const D3D12_RESOURCE_BARRIER copied[]{
		transition(scene, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
		transition(_particleOpaqueSnapshot.Get(), D3D12_RESOURCE_STATE_COPY_DEST, SamplingState)};
	list->ResourceBarrier(2, copied);
	const float zero[4]{};
	for (const auto handle : _particleMaskHandles) {
		list->ClearRenderTargetView(handle, zero, 0, nullptr);
	}
	_temporalParticles = true;
	return _particleMaskHandles;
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

void SceneTargets::blendPostSceneColor(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
	FrameUpload& upload, const FullscreenPass& pass, const SampledColor& source, const void* constants)
{
	const auto index = static_cast<UINT>(Color::Scene);
	auto* scene = _colors[index].Get();
	if (!list || _active || !source.image || source.image == scene) {
		throw std::logic_error("D3D12 HDR post color requires a closed scene and distinct source");
	}
	const auto before = transition(scene, SamplingState, D3D12_RESOURCE_STATE_RENDER_TARGET);
	const auto after = transition(scene, D3D12_RESOURCE_STATE_RENDER_TARGET, SamplingState);
	list->ResourceBarrier(1, &before);
	const auto restore = [&] {
		list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
		list->ResourceBarrier(1, &after);
	};
	try {
		pass.draw(list, descriptors, upload, {scene, _colorHandles[index], _width, _height},
			{source.image, source.view}, constants);
	} catch (...) {
		restore();
		throw;
	}
	restore();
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

SceneTargets::LightshaftDepth SceneTargets::lightshaftDepth() const
{
	if (_active || _cockpitDepthActive) {
		throw std::logic_error("Native lightshafts require a completed scene depth pass");
	}
	const auto world = describeDepth();
	return {world, _cockpitDepthFinished ? std::optional<SampledColor>{{_cockpitDepth.Get(), world.view}} : std::nullopt};
}

SceneTargets::SampledColor SceneTargets::describeDepth() const
{
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = DepthSample;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MipLevels = 1;
	return {activeDepthImage(), view};
}

} // namespace graphics::directx12
