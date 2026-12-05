#include "temporal_upscaler.h"
#include "viewport.h"
#include "temporal_motion_resolve.h"

#include <FidelityFX/api/include/dx12/ffx_api_dx12.h>
#include <FidelityFX/upscalers/include/ffx_upscale.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace graphics::directx12 {
namespace {

constexpr float Pi = 3.14159265358979323846f;

bool validExtent(TemporalUpscaler::Extent e)
{
	return e.width > 0 && e.height > 0 && e.width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
		e.height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
}

void checkFfx(ffxReturnCode_t result, const char* operation)
{
	if (result != FFX_API_RETURN_OK) {
		throw std::runtime_error(std::string(operation) + " (FSR API code " + std::to_string(result) + ")");
	}
}

class Library {
public:
	Library(const std::filesystem::path& directory, const wchar_t* name)
	{
		if (!directory.is_absolute()) {
			throw std::invalid_argument("The DX12 FSR runtime directory must be absolute");
		}
		const auto path = directory / name;
		_module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (!_module) {
			throw HResultError(HRESULT_FROM_WIN32(GetLastError()), "Load matching AMD DX12 FSR runtime DLL");
		}
	}
	~Library() { FreeLibrary(_module); }
	Library(const Library&) = delete;
	Library& operator=(const Library&) = delete;

	template <class Function>
	Function symbol(const char* name) const
	{
		const auto proc = GetProcAddress(_module, name);
		if (!proc) {
			throw std::runtime_error(std::string("Missing AMD DX12 FSR export: ") + name);
		}
		static_assert(sizeof(proc) == sizeof(Function));
		Function function;
		std::memcpy(&function, &proc, sizeof(function));
		return function;
	}

private:
	HMODULE _module{};
};

template <class Child>
void requireDevice(Child* child, ID3D12Device* expected)
{
	if (!child) {
		throw std::invalid_argument("Missing DX12 FSR command list or image");
	}
	Microsoft::WRL::ComPtr<ID3D12Device> owner;
	check(child->GetDevice(IID_PPV_ARGS(owner.GetAddressOf())), "Get DX12 FSR resource device");
	if (owner.Get() != expected) {
		throw std::invalid_argument("DX12 FSR resources and command list must belong to the context device");
	}
}

void requireTexture(ID3D12Resource* image, ID3D12Device* device, TemporalUpscaler::Extent e, DXGI_FORMAT format, bool uav)
{
	requireDevice(image, device);
	const auto d = image->GetDesc();
	if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width != e.width || d.Height != e.height ||
		d.Format != format || d.MipLevels != 1 || d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1 ||
		(d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || (uav && !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
		throw std::invalid_argument("DX12 FSR input/output GPU texture does not match its format, size or access contract");
	}
}

void validateCamera(const TemporalUpscaler::Inputs& i)
{
	if (!(std::isfinite(i.frameMilliseconds) && i.frameMilliseconds > 0 &&
		std::isfinite(i.cameraNear) && i.cameraNear > 0 && std::isfinite(i.cameraFar) && i.cameraFar > i.cameraNear &&
		std::isfinite(i.verticalFov) && i.verticalFov > 0 && i.verticalFov < Pi &&
		std::isfinite(i.preExposure) && i.preExposure > 0)) {
		throw std::invalid_argument("Invalid finite-projection or exposure parameters for DX12 FSR");
	}
}

constexpr auto SampledState = static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
	D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

Microsoft::WRL::ComPtr<ID3D12Resource> temporalTarget(ID3D12Device* gpu, TemporalUpscaler::Extent extent,
	DXGI_FORMAT format)
{
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = extent.width;
	desc.Height = extent.height;
	desc.DepthOrArraySize = desc.MipLevels = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	Microsoft::WRL::ComPtr<ID3D12Resource> image;
	check(gpu->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, SampledState, nullptr,
		IID_PPV_ARGS(image.GetAddressOf())), "Allocate ordered DX12 temporal pass image");
	return image;
}

D3D12_RESOURCE_BARRIER changeState(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER result{};
	result.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	result.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
	return result;
}

} // namespace

class TemporalUpscaler::Impl {
public:
	Impl(const Device& device, const std::filesystem::path& directory, Extent input, Extent output)
		: effect(directory, L"amd_fidelityfx_upscaler_dx12.dll"),
		  loader(directory, L"amd_fidelityfx_loader_dx12.dll"),
		  create(loader.symbol<PfnFfxCreateContext>("ffxCreateContext")),
		  destroy(loader.symbol<PfnFfxDestroyContext>("ffxDestroyContext")),
		  query(loader.symbol<PfnFfxQuery>("ffxQuery")), dispatch(loader.symbol<PfnFfxDispatch>("ffxDispatch")),
		  gpu(device.gpu), renderExtent(input), outputExtent(output)
	{
		if (!gpu || !device.graphicsQueue || !validExtent(input) || !validExtent(output) || input.width > output.width ||
			input.height > output.height) {
			throw std::invalid_argument("DX12 FSR needs a device, graphics queue and supported image extents");
		}
		backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
		backend.device = gpu.Get();
		profile.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		profile.header.pNext = &backend.header;
		// Mirrors the Vulkan path: linear HDR, renderer-supplied regular finite
		// depth, unjittered render-resolution motion, SDK auto exposure.
		profile.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
		profile.maxRenderSize = {input.width, input.height};
		profile.maxUpscaleSize = {output.width, output.height};
		checkFfx(create(&context, &profile.header, nullptr), "Create native DX12 FSR upscaler");
		try {
			ffxQueryDescUpscaleGetJitterPhaseCount desc{};
			desc.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
			desc.renderWidth = input.width;
			desc.displayWidth = output.width;
			desc.pOutPhaseCount = &phaseCount;
			checkFfx(query(&context, &desc.header), "Get native DX12 FSR jitter phase count");
			if (phaseCount <= 0) {
				throw std::runtime_error("Invalid native DX12 FSR jitter phase count");
			}
		} catch (...) {
			destroy(&context, nullptr);
			throw;
		}
	}

	~Impl()
	{
		if (context) {
			destroy(&context, nullptr);
		}
	}

	Library effect, loader;
	PfnFfxCreateContext create;
	PfnFfxDestroyContext destroy;
	PfnFfxQuery query;
	PfnFfxDispatch dispatch;
	Microsoft::WRL::ComPtr<ID3D12Device> gpu;
	Microsoft::WRL::ComPtr<ID3D12Resource> pairedMotion, pairedDepth, sceneOutput;
	Extent renderExtent, outputExtent;
	ffxContext context{};
	ffxCreateBackendDX12Desc backend{};
	ffxCreateContextDescUpscale profile{};
	Jitter jitter{};
	int phaseCount = 0;
	int jitterIndex = 0;
	bool needsReset = true;
	bool frameOpen = false;
	bool attempted = false;
	bool recorded = false;
	bool poisoned = false;
	std::shared_ptr<const FrameUpload::Ticket> beginTicket, dispatchTicket;
};

namespace {

// A dedicated D3D12 child lets the viewport slot retain an SDK context and
// loader until the real queue fence, without teaching FrameUpload about FSR.
// The shared lifetime does not own the child, so no ownership cycle exists.
class RetainedSdk final : public IUnknown {
public:
	explicit RetainedSdk(std::shared_ptr<void> context) : _context(std::move(context)) {}
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
	{
		if (!out) {
			return E_POINTER;
		}
		*out = nullptr;
		if (!IsEqualIID(iid, __uuidof(IUnknown))) {
			return E_NOINTERFACE;
		}
		*out = static_cast<IUnknown*>(this);
		AddRef();
		return S_OK;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return ++_references; }
	ULONG STDMETHODCALLTYPE Release() override
	{
		const auto remaining = --_references;
		if (!remaining) {
			delete this;
		}
		return remaining;
	}

private:
	std::atomic<ULONG> _references{1};
	std::shared_ptr<void> _context;
};

constexpr GUID SdkLifetimeGuid{0x8b5304ad, 0x60b5, 0x4c10, {0x97, 0xe3, 0xa3, 0xc2, 0x11, 0xb6, 0x23, 0xbf}};

} // namespace

TemporalUpscaler::TemporalUpscaler(ViewportRenderer& viewport, const std::filesystem::path& directory,
	Extent render, Extent output)
	: _impl(std::make_shared<Impl>(viewport.device(), directory, render, output)), _viewport(viewport)
{
}

TemporalUpscaler::~TemporalUpscaler() = default;

TemporalUpscaler::Jitter TemporalUpscaler::beginFrame(bool resetHistory)
{
	auto& p = *_impl;
	if (p.frameOpen || p.poisoned || !_viewport.activeFrame()) {
		throw std::logic_error("DX12 FSR requires an active viewport frame, settled history and a usable context");
	}
	auto beginTicket = _viewport.transientUpload().ticket();
	p.needsReset |= resetHistory;
	if (p.needsReset) {
		p.jitterIndex = 0;
	}
	ffxQueryDescUpscaleGetJitterOffset desc{};
	desc.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
	desc.index = p.jitterIndex;
	desc.phaseCount = p.phaseCount;
	desc.pOutX = &p.jitter.x;
	desc.pOutY = &p.jitter.y;
	checkFfx(p.query(&p.context, &desc.header), "Get native DX12 FSR jitter");
	if (!std::isfinite(p.jitter.x) || !std::isfinite(p.jitter.y)) {
		throw std::runtime_error("DX12 FSR returned a non-finite jitter sample");
	}
	p.jitter.lodBias = std::log2(static_cast<float>(p.renderExtent.width) / p.outputExtent.width) - 1.0f;
	p.beginTicket = std::move(beginTicket);
	p.frameOpen = true;
	return p.jitter;
}

void TemporalUpscaler::record(const Inputs& i)
{
	recordImpl(i, false);
}

void TemporalUpscaler::recordImpl(const Inputs& i, bool pixelAndComputeRead)
{
	auto& p = *_impl;
	const auto* active = _viewport.activeFrame();
	if (!active || !p.frameOpen || p.attempted || p.poisoned ||
		!_viewport.transientUpload().owns(p.beginTicket)) {
		throw std::logic_error("Begin exactly one DX12 FSR recording for each frame");
	}
	auto* commands = active->commands;
	validateCamera(i);
	requireDevice(commands, p.gpu.Get());
	if (commands->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || i.output == i.color || i.output == i.depth ||
		i.output == i.motion) {
		throw std::invalid_argument("DX12 FSR needs a direct list and a distinct output image");
	}
	requireTexture(i.color, p.gpu.Get(), p.renderExtent, DXGI_FORMAT_R16G16B16A16_FLOAT, false);
	requireTexture(i.depth, p.gpu.Get(), p.renderExtent, DXGI_FORMAT_R32_FLOAT, false);
	requireTexture(i.motion, p.gpu.Get(), p.renderExtent, DXGI_FORMAT_R16G16_FLOAT, false);
	requireTexture(i.output, p.gpu.Get(), p.outputExtent, DXGI_FORMAT_R16G16B16A16_FLOAT, true);
	if (i.reactive || i.composition) {
		if (!i.reactive || !i.composition || i.reactive == i.composition) {
			throw std::invalid_argument("DX12 FSR requires distinct paired reactive/composition masks");
		}
		requireTexture(i.reactive, p.gpu.Get(), p.renderExtent, DXGI_FORMAT_R8_UNORM, false);
		requireTexture(i.composition, p.gpu.Get(), p.renderExtent, DXGI_FORMAT_R8_UNORM, false);
		ffxQueryDescUpscaleGetResourceRequirements requirements{};
		requirements.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS;
		checkFfx(p.query(&p.context, &requirements.header), "Query native DX12 FSR particle mask requirements");
		const auto features = requirements.required_resources | requirements.optional_resources;
		constexpr auto masks = FFX_API_QUERY_RESOURCE_INPUT_REACTIVEMASK | FFX_API_QUERY_RESOURCE_INPUT_TRANSPARENCYCOMPOSITION;
		if ((features & masks) != masks) {
			throw std::runtime_error("Selected native DX12 FSR provider does not declare both particle masks");
		}
	}

	ffxDispatchDescUpscale desc{};
	desc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
	desc.commandList = commands;
	const auto readState = pixelAndComputeRead ? FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ : FFX_API_RESOURCE_STATE_COMPUTE_READ;
	desc.color = ffxApiGetResourceDX12(i.color, readState);
	desc.depth = ffxApiGetResourceDX12(i.depth, readState);
	desc.motionVectors = ffxApiGetResourceDX12(i.motion, readState);
	if (i.reactive) {
		desc.reactive = ffxApiGetResourceDX12(i.reactive, readState);
		desc.transparencyAndComposition = ffxApiGetResourceDX12(i.composition, readState);
	}
	desc.output = ffxApiGetResourceDX12(i.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
	desc.jitterOffset = {p.jitter.x, p.jitter.y};
	desc.motionVectorScale = {static_cast<float>(p.renderExtent.width), static_cast<float>(p.renderExtent.height)};
	desc.renderSize = {p.renderExtent.width, p.renderExtent.height};
	desc.upscaleSize = {p.outputExtent.width, p.outputExtent.height};
	desc.frameTimeDelta = i.frameMilliseconds;
	desc.preExposure = i.preExposure;
	desc.reset = p.needsReset || i.discontinuity;
	desc.cameraNear = i.cameraNear;
	desc.cameraFar = i.cameraFar;
	desc.cameraFovAngleVertical = i.verticalFov;
	desc.viewSpaceToMetersFactor = 1.0f;
	// Obtain the actual recording segment ticket immediately before dispatch.
	// A screenshot readback may submit this segment before Present runs.
	auto& uploads = _viewport.transientUpload();
	Microsoft::WRL::ComPtr<ID3D12Fence> token;
	check(p.gpu->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(token.GetAddressOf())),
		"Create DX12 FSR lifetime token");
	Microsoft::WRL::ComPtr<IUnknown> lifetime;
	lifetime.Attach(new RetainedSdk(_impl));
	check(token->SetPrivateDataInterface(SdkLifetimeGuid, lifetime.Get()), "Attach DX12 FSR lifetime token");
	uploads.retain(i.color);
	uploads.retain(i.depth);
	uploads.retain(i.motion);
	uploads.retain(i.output);
	if (i.reactive) {
		uploads.retain(i.reactive);
		uploads.retain(i.composition);
	}
	uploads.retain(token.Get());
	p.dispatchTicket = p.beginTicket;
	p.attempted = true;
	const auto result = p.dispatch(&p.context, &desc.header);
	p.recorded = result == FFX_API_RETURN_OK;
	p.poisoned = !p.recorded;
	checkFfx(result, "Record native DX12 FSR upscaling");
}

TemporalUpscaler::SampledOutput TemporalUpscaler::recordScene(const TemporalMotionResolve& resolve,
	const TemporalMotionConstants& motion, const SceneParameters& info)
{
	auto& p = *_impl;
	const auto* active = _viewport.activeFrame();
	auto& upload = _viewport.transientUpload();
	if (!active || !p.frameOpen || p.attempted || p.poisoned || !upload.owns(p.beginTicket) ||
		!info.linearHdr || !info.completeGeometryMotion || !info.appliedSdkRasterJitter ||
		active->width != p.outputExtent.width || active->height != p.outputExtent.height ||
		std::abs(motion.jitter[0] - p.jitter.x / static_cast<float>(p.renderExtent.width)) > 1e-7f ||
		std::abs(motion.jitter[1] - p.jitter.y / static_cast<float>(p.renderExtent.height)) > 1e-7f ||
		!std::isfinite(motion.jitter[0]) || !std::isfinite(motion.jitter[1])) {
		throw std::logic_error("DX12 FSR scene pass requires real SDK jitter and complete linear-HDR motion in the active frame");
	}
	const auto scene = _viewport.finishedMotionInputs();
	auto* const hdr = scene.postLensColor.image;
	requireTexture(hdr, p.gpu.Get(), p.renderExtent, DXGI_FORMAT_R16G16B16A16_FLOAT, false);
	if (!p.pairedMotion || !p.pairedDepth || !p.sceneOutput) {
		auto vector = temporalTarget(p.gpu.Get(), p.renderExtent, DXGI_FORMAT_R16G16_FLOAT);
		auto depth = temporalTarget(p.gpu.Get(), p.renderExtent, DXGI_FORMAT_R32_FLOAT);
		auto output = temporalTarget(p.gpu.Get(), p.outputExtent, DXGI_FORMAT_R16G16B16A16_FLOAT);
		p.pairedMotion = std::move(vector);
		p.pairedDepth = std::move(depth);
		p.sceneOutput = std::move(output);
	}
	Inputs inputs{hdr, p.pairedDepth.Get(), p.pairedMotion.Get(), p.sceneOutput.Get(),
		info.frameMilliseconds, motion.depth[1], motion.depth[2], info.cameraVerticalFov, info.preExposure,
		motion.depth[3] == 0};
	if (scene.particles) {
		auto* const opaque = scene.particles->opaqueOnly.image;
		requireTexture(opaque, p.gpu.Get(), p.renderExtent, DXGI_FORMAT_R16G16B16A16_FLOAT, false);
		if (opaque == hdr) {
			throw std::logic_error("Native temporal particles need distinct opaque and post-transparency HDR color");
		}
		inputs.reactive = scene.particles->reactive.image;
		inputs.composition = scene.particles->composition.image;
	}
	validateCamera(inputs);
	for (auto* resource : {inputs.motion, inputs.depth, inputs.output}) {
		upload.retain(resource);
	}
	auto* const commands = active->commands;
	const auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	const D3D12_RESOURCE_BARRIER before[]{changeState(inputs.motion, SampledState, uav),
		changeState(inputs.depth, SampledState, uav), changeState(inputs.output, SampledState, uav)};
	// A post-lens scene uses its original matched color/depth extent; the
	// gather writes only the remapped depth and physical motion for FSR.
	// Exceptions after recording begins require discarding the entire segment.
	try {
		commands->ResourceBarrier(3, before);
		resolve.record(commands, _viewport.transientDescriptors(), upload,
			{scene.worldDepth.image, scene.geometryMotion.image, inputs.motion, inputs.depth}, motion);
		const D3D12_RESOURCE_BARRIER matched[]{changeState(inputs.motion, uav, SampledState),
			changeState(inputs.depth, uav, SampledState)};
		commands->ResourceBarrier(2, matched);
		recordImpl(inputs, true);
		const auto sampled = changeState(inputs.output, uav, SampledState);
		commands->ResourceBarrier(1, &sampled);
	} catch (...) {
		p.poisoned = true;
		throw;
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2D.MipLevels = 1;
	return {inputs.output, view};
}

bool TemporalUpscaler::finishFrame()
{
	auto& p = *_impl;
	if (!p.frameOpen) {
		throw std::logic_error("DX12 FSR cannot settle a closed frame");
	}
	const auto ticket = p.dispatchTicket;
	if (_viewport.activeFrame() || (ticket && ticket->state == FrameUpload::SubmissionState::Recording)) {
		throw std::logic_error("DX12 FSR cannot settle an unsubmitted active recording");
	}
	const bool accepted = ticket && ticket->state == FrameUpload::SubmissionState::Submitted;
	if (accepted && !p.recorded) {
		throw std::logic_error("A failed DX12 FSR dispatch was submitted; stop using this context");
	}
	// A recorded but discarded dispatch can have advanced SDK-internal
	// state or scheduled resource initialization that never ran. A history
	// reset is not a guarantee that those side effects are recoverable.
	p.poisoned |= static_cast<bool>(ticket) && !accepted;
	p.needsReset = !accepted;
	if (accepted) {
		p.jitterIndex = p.jitterIndex == p.phaseCount - 1 ? 0 : p.jitterIndex + 1;
	}
	p.beginTicket.reset();
	p.dispatchTicket.reset();
	p.attempted = p.recorded = p.frameOpen = false;
	return accepted;
}

} // namespace graphics::directx12
