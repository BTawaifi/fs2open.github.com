#include "native_openxr_eye_renderer.h"

#include <exception>
#include <limits>
#include <stdexcept>

namespace graphics::directx12 {
namespace {

constexpr auto Removed = std::numeric_limits<UINT64>::max();

bool sameComObject(IUnknown& a, IUnknown& b) noexcept
{
	if (&a == &b) {
		return true;
	}
	Microsoft::WRL::ComPtr<IUnknown> first, second;
	return SUCCEEDED(a.QueryInterface(IID_PPV_ARGS(first.GetAddressOf()))) &&
		SUCCEEDED(b.QueryInterface(IID_PPV_ARGS(second.GetAddressOf()))) && first.Get() == second.Get();
}

constexpr bool compatibleColorFormat(DXGI_FORMAT resource, DXGI_FORMAT rtv) noexcept
{
	// XR view formats are typed. The runtime may allocate typeless textures
	// of that exact family, but must not supply a different typed resource.
	switch (rtv) {
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		return resource == rtv || resource == DXGI_FORMAT_R8G8B8A8_TYPELESS;
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		return resource == rtv || resource == DXGI_FORMAT_B8G8R8A8_TYPELESS;
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
		return resource == rtv || resource == DXGI_FORMAT_R16G16B16A16_TYPELESS;
	case DXGI_FORMAT_R10G10B10A2_UNORM:
		return resource == rtv || resource == DXGI_FORMAT_R10G10B10A2_TYPELESS;
	default:
		return false;
	}
}

constexpr bool canReuse(UINT64 slotFence, UINT64 complete) noexcept
{
	return complete != Removed && slotFence <= complete;
}

static_assert(canReuse(0, 0) && !canReuse(2, 1) && canReuse(2, 2) && !canReuse(0, Removed));
static_assert(compatibleColorFormat(DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB));
static_assert(!compatibleColorFormat(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB));

} // namespace

NativeOpenXREyeRenderer::NativeOpenXREyeRenderer(const NativeOpenXRBinding& binding, OpenXREyeDrawRecorder& recorder)
	: _recorder(recorder), _device(&binding.device()), _queue(&binding.graphicsQueue())
{
	check(_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(_fence.GetAddressOf())), "Create D3D12 OpenXR eye fence");
	for (auto& slot : _slots) {
		check(_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(slot.allocator.GetAddressOf())),
			"Create D3D12 OpenXR eye allocator");
		check(_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr,
			IID_PPV_ARGS(slot.commands.GetAddressOf())), "Create D3D12 OpenXR eye commands");
		check(slot.commands->Close(), "Close initial D3D12 OpenXR eye commands");
	}
	_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!_event) {
		check(HRESULT_FROM_WIN32(GetLastError()), "Create D3D12 OpenXR eye retirement event");
	}
}

NativeOpenXREyeRenderer::~NativeOpenXREyeRenderer()
{
	retireEyeWork();
	CloseHandle(_event);
}

bool NativeOpenXREyeRenderer::graphicsFailure(HRESULT error) noexcept
{
	const auto removal = _device->GetDeviceRemovedReason();
	_failed = true;
	_outcome = Outcome::GraphicsFailure;
	_error = FAILED(removal) ? removal : error;
	return false;
}

bool NativeOpenXREyeRenderer::targetValid(const OpenXRStereoEye& eye) const noexcept
{
	const auto& target = eye.target;
	if (!target.image || !target.rtv.ptr || !target.width || !target.height ||
		target.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || target.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
		return false;
	}
	Microsoft::WRL::ComPtr<ID3D12Device> owner;
	if (FAILED(target.image->GetDevice(IID_PPV_ARGS(owner.GetAddressOf()))) || !sameComObject(*owner.Get(), *_device.Get())) {
		return false;
	}
	const auto desc = target.image->GetDesc();
	return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.MipLevels == 1 && desc.DepthOrArraySize == 1 &&
		desc.Width == target.width && desc.Height == target.height && desc.SampleDesc.Count == 1 &&
		(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0 && compatibleColorFormat(desc.Format, eye.format);
}

void NativeOpenXREyeRenderer::releaseSlot(UINT index) noexcept
{
	auto& slot = _slots[index];
	if (slot.actorUsed) {
		_recorder.releaseSlot(index);
		slot.actorUsed = false;
	}
	slot.eyes = {};
	slot.fence = 0;
}

bool NativeOpenXREyeRenderer::submitEyes(const std::array<OpenXRStereoEye, 2>& eyes, XrTime displayTime,
	ID3D12CommandQueue& queue) noexcept
{
	if (_failed) {
		return false;
	}
	_error = S_OK;
	if (!sameComObject(queue, *_queue.Get()) || !targetValid(eyes[0]) || !targetValid(eyes[1]) ||
		sameComObject(*eyes[0].target.image, *eyes[1].target.image) || eyes[0].target.rtv.ptr == eyes[1].target.rtv.ptr) {
		_outcome = Outcome::InvalidTarget;
		return false;
	}

	const auto completed = _fence->GetCompletedValue();
	if (completed == Removed) {
		return graphicsFailure(DXGI_ERROR_DEVICE_REMOVED);
	}
	if (_lastSignaled >= Removed - 1) {
		return graphicsFailure(E_UNEXPECTED);
	}
	UINT slotIndex = SlotCount;
	for (UINT candidate = 0; candidate < SlotCount; ++candidate) {
		const auto index = (_nextSlot + candidate) % SlotCount;
		if (canReuse(_slots[index].fence, completed)) {
			slotIndex = index;
			break;
		}
	}
	if (slotIndex == SlotCount) {
		_outcome = Outcome::Busy;
		return false;
	}

	releaseSlot(slotIndex);
	auto& slot = _slots[slotIndex];
	auto result = slot.allocator->Reset();
	if (FAILED(result)) {
		return graphicsFailure(result);
	}
	result = slot.commands->Reset(slot.allocator.Get(), nullptr);
	if (FAILED(result)) {
		return graphicsFailure(result);
	}

	slot.actorUsed = true;
	bool recorded = _recorder.beginStereo(slotIndex, eyes, displayTime);
	for (UINT i = 0; recorded && i < eyes.size(); ++i) {
		const auto& eye = eyes[i];
		const auto& target = eye.target;
		slot.eyes[i] = target.image;
		// OpenXR supplies the resource in RuntimeColorState; no desktop
		// PRESENT transition is legal. Actor must restore any state it changes.
		const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(target.width), static_cast<float>(target.height), 0, 1};
		const D3D12_RECT scissor{0, 0, static_cast<LONG>(target.width), static_cast<LONG>(target.height)};
		slot.commands->RSSetViewports(1, &viewport);
		slot.commands->RSSetScissorRects(1, &scissor);
		slot.commands->OMSetRenderTargets(1, &target.rtv, FALSE, nullptr);
		if (!_recorder.recordEye({*slot.commands.Get(), eye, viewport, scissor, displayTime, slotIndex, i, _queue.Get()})) {
			recorded = false;
			break;
		}
	}

	result = slot.commands->Close();
	if (!recorded || FAILED(result)) {
		// No GPU commands were queued; partial or invalid recording cannot
		// update either eye's state or publish a projection.
		releaseSlot(slotIndex);
		if (FAILED(result)) {
			return graphicsFailure(result);
		}
		_outcome = Outcome::DrawDeclined;
		return false;
	}

	ID3D12CommandList* commands[] = {slot.commands.Get()};
	_queue->ExecuteCommandLists(1, commands);
	_recorder.onSubmitted(slotIndex);
	const auto nextFence = _lastSignaled + 1;
	result = _queue->Signal(_fence.Get(), nextFence);
	if (FAILED(result)) {
		// Do not reset the submitted list, return its actor storage, or treat
		// any earlier fence as retirement of this last execution.
		_executedWithoutFence = true;
		return graphicsFailure(result);
	}
	slot.fence = _lastSignaled = nextFence;
	_nextSlot = (slotIndex + 1) % SlotCount;
	_outcome = Outcome::Submitted;
	return true;
}

void NativeOpenXREyeRenderer::retireEyeWork() noexcept
{
	auto completed = _fence->GetCompletedValue();
	if (_executedWithoutFence && completed != Removed && SUCCEEDED(_device->GetDeviceRemovedReason())) {
		// Retry a tail signal once before allowing teardown. There is no
		// fence proving safety after ExecuteCommandLists until Signal succeeds.
		const auto next = _lastSignaled + 1;
		if (SUCCEEDED(_queue->Signal(_fence.Get(), next))) {
			_lastSignaled = next;
			_executedWithoutFence = false;
		}
	}
	completed = _fence->GetCompletedValue();
	if (!_executedWithoutFence && completed != Removed && completed < _lastSignaled &&
		SUCCEEDED(_device->GetDeviceRemovedReason())) {
		if (SUCCEEDED(_fence->SetEventOnCompletion(_lastSignaled, _event))) {
			// Only teardown waits. Normal stereo rendering drops a frame if
			// all slots are busy. Never release an unretired runtime image.
			WaitForSingleObject(_event, INFINITE);
		}
		completed = _fence->GetCompletedValue();
	}
	if (completed != Removed && SUCCEEDED(_device->GetDeviceRemovedReason()) &&
		(_executedWithoutFence || completed < _lastSignaled)) {
		// Unrecoverable API failure without a completion/removal proof. Letting
		// session destruction free these GPU resources would violate lifetime.
		std::terminate();
	}
	_executedWithoutFence = false;
	for (UINT i = 0; i < SlotCount; ++i) {
		releaseSlot(i);
	}
}

} // namespace graphics::directx12
