#include "native_openxr_scene_actor.h"

#include "shader_pack.h"

#include <cmath>

namespace graphics::directx12 {
namespace {

constexpr DXGI_FORMAT stagingFormat(DXGI_FORMAT eye) noexcept
{
	switch (eye) {
	case NativeOpenXRSceneActor::RgbaFormat: return DXGI_FORMAT_R8G8B8A8_UNORM;
	case NativeOpenXRSceneActor::BgraFormat: return DXGI_FORMAT_B8G8R8A8_UNORM;
	default: return DXGI_FORMAT_UNKNOWN;
	}
}

constexpr bool copyCompatible(DXGI_FORMAT destination, DXGI_FORMAT advertised) noexcept
{
	switch (advertised) {
	case NativeOpenXRSceneActor::RgbaFormat:
		return destination == advertised || destination == DXGI_FORMAT_R8G8B8A8_TYPELESS;
	case NativeOpenXRSceneActor::BgraFormat:
		return destination == advertised || destination == DXGI_FORMAT_B8G8R8A8_TYPELESS;
	default:
		return false;
	}
}

bool usableCopyTarget(const OpenXRStereoEye& eye) noexcept
{
	const auto& target = eye.target;
	if (!target.image || !target.width || !target.height) {
		return false;
	}
	const auto desc = target.image->GetDesc();
	return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Width == target.width &&
		desc.Height == target.height && desc.DepthOrArraySize == 1 && desc.MipLevels == 1 &&
		desc.SampleDesc.Count == 1 && desc.SampleDesc.Quality == 0 && copyCompatible(desc.Format, eye.format);
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* image, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {image, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
	return barrier;
}

bool finiteOrigin(const vec3d& origin) noexcept
{
	return std::isfinite(origin.xyz.x) && std::isfinite(origin.xyz.y) && std::isfinite(origin.xyz.z);
}

} // namespace

struct NativeOpenXRSceneActor::Targets {
	SceneTargets scene;
	CompositionTarget composition;
	Microsoft::WRL::ComPtr<ID3D12Resource> encoded;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> encodedRtv;
	FullscreenPass gamma;
	const DXGI_FORMAT eyeFormat;

	Targets(ID3D12Device* device, const OpenXRStereoEye& eye, const StockShaderPair& shaders)
		: scene(device, eye.target.width, eye.target.height), composition(device, eye.target.width, eye.target.height),
		  gamma(device, stagingFormat(eye.format), sizeof(std::array<float, 4>), shaders.vertex, shaders.pixel),
		  eyeFormat(eye.format)
	{
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = eye.target.width;
		desc.Height = eye.target.height;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = stagingFormat(eye.format);
		desc.SampleDesc.Count = 1;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		heap.CreationNodeMask = heap.VisibleNodeMask = 1;
		check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
			nullptr, IID_PPV_ARGS(encoded.GetAddressOf())), "Allocate D3D12 OpenXR SDR encode target");
		D3D12_DESCRIPTOR_HEAP_DESC view{};
		view.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		view.NumDescriptors = 1;
		check(device->CreateDescriptorHeap(&view, IID_PPV_ARGS(encodedRtv.GetAddressOf())), "Allocate D3D12 OpenXR SDR RTV");
		device->CreateRenderTargetView(encoded.Get(), nullptr, encodedRtv->GetCPUDescriptorHandleForHeapStart());
	}
};

struct NativeOpenXRSceneActor::Transients {
	explicit Transients(ID3D12Device* device) : upload(device), descriptors(device) {}
	FrameUpload upload;
	FrameDescriptors descriptors;
};

NativeOpenXRSceneActor::NativeOpenXRSceneActor(const NativeOpenXRBinding& binding, OpenXREyeSceneDraw& draw, Options options)
	: _device(&binding.device()), _draw(draw), _options(options)
{
	if (!setOrigin(options.origin) || !setGamma(options.gamma) || !std::isfinite(options.worldUnitsPerMetre) ||
		options.worldUnitsPerMetre <= 0.0f || !std::isfinite(options.nearPlane) || !std::isfinite(options.farPlane) ||
		options.nearPlane <= 0.0f || options.farPlane <= options.nearPlane ||
		!embeddedStockShader(StockShader::Gamma)) {
		throw std::invalid_argument("OpenXR scene requires valid camera/gamma options and the stock SDR Gamma shader");
	}
}

NativeOpenXRSceneActor::~NativeOpenXRSceneActor() = default;

bool NativeOpenXRSceneActor::setOrigin(const vec3d& origin) noexcept
{
	if (_recordingSlot || !finiteOrigin(origin)) {
		return false;
	}
	_options.origin = origin;
	return true;
}

bool NativeOpenXRSceneActor::setGamma(float gamma) noexcept
{
	if (_recordingSlot || !std::isfinite(gamma) || gamma <= 0.0f) {
		return false;
	}
	_options.gamma = gamma;
	return true;
}

bool NativeOpenXRSceneActor::beginStereo(UINT slot, const std::array<OpenXRStereoEye, 2>& eyes, XrTime) noexcept
{
	if (_recordingSlot || slot >= _slots.size()) {
		return false;
	}
	_lastError = nullptr;
	try {
		auto cameras = makeNativeOpenXRCameras({eyes[0].view, eyes[1].view}, _options.origin, _options.worldUnitsPerMetre,
			_options.nearPlane, _options.farPlane);
		if (!cameras) {
			return false;
		}
		for (UINT i = 0; i < eyes.size(); ++i) {
			const auto& eye = eyes[i];
			if (!usableCopyTarget(eye) ||
				(_targets[i] && (_targets[i]->eyeFormat != eye.format || _targets[i]->scene.width() != eye.target.width ||
					_targets[i]->scene.height() != eye.target.height))) {
				return false;
			}
		}
		const auto shaders = embeddedStockShader(StockShader::Gamma);
		for (UINT i = 0; i < eyes.size(); ++i) {
			if (!_targets[i]) {
				_targets[i] = std::make_unique<Targets>(_device.Get(), eyes[i], shaders);
			}
		}
		auto& storage = _slots[slot];
		if (!storage) {
			storage = std::make_unique<Transients>(_device.Get());
		}
		// Separate stores owned by each XR recorder slot. These are not
		// indexed by a desktop back buffer; page zero is local to each.
		_recordingSlot = slot;
		storage->upload.begin(0);
		storage->descriptors.begin(0);
		_cameras = std::move(cameras);
		return true;
	} catch (...) {
		_lastError = std::current_exception();
		return false;
	}
}

bool NativeOpenXRSceneActor::recordEye(const Pass& pass) noexcept
{
	if (_recordingSlot != pass.slot || !_cameras || pass.eyeIndex >= _targets.size()) {
		return false;
	}
	auto& target = *_targets[pass.eyeIndex];
	auto& slot = *_slots[pass.slot];
	auto* list = &pass.commands;
	try {
		OpenXREyeSceneDraw::Context context{pass, _cameras->tracking.eyes[pass.eyeIndex],
			_cameras->nativeProjection[pass.eyeIndex], target.scene,
			slot.descriptors, slot.upload};
		target.scene.beginGeometry(list, true, &slot.upload);
		if (!_draw.drawWorld(context)) {
			return false;
		}
		target.scene.endGeometry(list);
		target.composition.begin(list);
		if (!_draw.composeWorld(context, target.scene.sampledColor(SceneTargets::Color::Scene),
			target.composition.writable(list)) || !_draw.drawOverlays(context, target.composition)) {
			return false;
		}
		const auto source = target.composition.end(list);
		const auto width = pass.eye.target.width;
		const auto height = pass.eye.target.height;
		const std::array<float, 4> data{_options.gamma, 0.0f, 0.0f, 0.0f};
		target.gamma.draw(list, slot.descriptors, slot.upload,
			{target.encoded.Get(), target.encodedRtv->GetCPUDescriptorHandleForHeapStart(), width, height}, source, data.data());

		constexpr auto colorState = NativeOpenXREyeSwapchain::RuntimeColorState;
		auto* const eyeImage = pass.eye.target.image;
		const D3D12_RESOURCE_BARRIER copy[] = {
			transition(target.encoded.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
			transition(eyeImage, colorState, D3D12_RESOURCE_STATE_COPY_DEST),
		};
		list->ResourceBarrier(2, copy);
		list->CopyResource(eyeImage, target.encoded.Get());
		const D3D12_RESOURCE_BARRIER restore[] = {
			transition(eyeImage, D3D12_RESOURCE_STATE_COPY_DEST, colorState),
			transition(target.encoded.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
		};
		list->ResourceBarrier(2, restore);
		return true;
	} catch (...) {
		_lastError = std::current_exception();
		return false;
	}
}

void NativeOpenXRSceneActor::onSubmitted(UINT slot) noexcept
{
	if (_recordingSlot == slot) {
		_slots[slot]->descriptors.seal();
		_slots[slot]->upload.finish(true);
		_recordingSlot.reset();
		_cameras.reset();
	}
}

void NativeOpenXRSceneActor::releaseSlot(UINT slot) noexcept
{
	if (_recordingSlot == slot) {
		// Neither eye was executed. Unwind CPU-side pass tracking without
		// adding any barriers to a discarded command list.
		for (const auto& target : _targets) {
			if (target) {
				target->composition.abandon();
				target->scene.abandonGeometry();
			}
		}
		_slots[slot]->descriptors.seal();
		_slots[slot]->upload.finish(false);
		_recordingSlot.reset();
		_cameras.reset();
	}
	// Executed upload/descriptor storage survives until the recorder proves
	// its fence and the next beginStereo reuses this slot.
}

} // namespace graphics::directx12
