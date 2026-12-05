#include "device.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

namespace graphics::directx12 {
namespace {

std::string describe(HRESULT code, const char* operation)
{
	char hex[16];
	std::snprintf(hex, sizeof(hex), "0x%08lX", static_cast<unsigned long>(static_cast<DWORD>(code)));
	return std::string(operation) + " failed (" + hex + ")";
}

} // namespace

HResultError::HResultError(HRESULT code, const char* operation)
	: std::runtime_error(describe(code, operation)), _code(code)
{
}

void check(HRESULT result, const char* operation)
{
	if (FAILED(result)) {
		throw HResultError(result, operation);
	}
}

Device Device::create(bool warp, bool debug)
{
	Device result;
	UINT factoryFlags = 0;
	if (debug) {
		Microsoft::WRL::ComPtr<ID3D12Debug> layer;
		check(D3D12GetDebugInterface(IID_PPV_ARGS(layer.GetAddressOf())), "Get D3D12 debug layer (install Windows Graphics Tools)");
		layer->EnableDebugLayer();
		factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
	}
	check(CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(result.factory.GetAddressOf())), "Create DXGI factory");

	if (warp) {
		Microsoft::WRL::ComPtr<IDXGIAdapter> software;
		check(result.factory->EnumWarpAdapter(IID_PPV_ARGS(software.GetAddressOf())), "Enumerate WARP adapter");
		check(D3D12CreateDevice(software.Get(), D3D_FEATURE_LEVEL_11_0,
			IID_PPV_ARGS(result.gpu.GetAddressOf())), "Create D3D12 WARP device");
	} else {
		// Prefer DXGI GPU preference ordering. Older runtimes can enumerate the ordinary list.
		Microsoft::WRL::ComPtr<IDXGIFactory6> preferred;
		result.factory.As(&preferred);
		for (UINT i = 0;; ++i) {
			Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
			const auto hr = preferred ?
				preferred->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
					IID_PPV_ARGS(adapter.GetAddressOf())) :
				result.factory->EnumAdapters1(i, adapter.GetAddressOf());
			if (hr == DXGI_ERROR_NOT_FOUND) {
				break;
			}
			check(hr, "Enumerate DXGI hardware adapter");
			DXGI_ADAPTER_DESC1 desc{};
			check(adapter->GetDesc1(&desc), "Read DXGI adapter description");
			if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
				continue;
			}
			if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
					IID_PPV_ARGS(result.gpu.ReleaseAndGetAddressOf())))) {
				break;
			}
		}
		if (!result.gpu) {
			throw HResultError(DXGI_ERROR_UNSUPPORTED, "Create D3D12 hardware device (no compatible adapter)");
		}
	}
	D3D12_COMMAND_QUEUE_DESC queue{};
	queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	check(result.gpu->CreateCommandQueue(&queue, IID_PPV_ARGS(result.graphicsQueue.GetAddressOf())), "Create D3D12 graphics queue");
	return result;
}

SwapChain::Event::Event() : handle(CreateEventW(nullptr, FALSE, FALSE, nullptr))
{
	if (!handle) {
		throw HResultError(HRESULT_FROM_WIN32(GetLastError()), "Create fence event");
	}
}

SwapChain::Event::~Event()
{
	CloseHandle(handle);
}

SwapChain::SwapChain(const Device& device, HWND window, UINT width, UINT height, OutputEncoding encoding)
	: _device(device.gpu), _queue(device.graphicsQueue), _window(window), _encoding(encoding), _width(width), _height(height)
{
	if (!window || !width || !height) {
		throw std::invalid_argument("D3D12 swap chain requires a window and nonzero drawable size");
	}
	DXGI_SWAP_CHAIN_DESC1 desc{};
	desc.Width = width;
	desc.Height = height;
	desc.Format = bufferFormat();
	desc.SampleDesc.Count = 1;
	desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	desc.BufferCount = BufferCount;
	desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	desc.Scaling = DXGI_SCALING_STRETCH;
	desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
	Microsoft::WRL::ComPtr<IDXGISwapChain1> chain;
	check(device.factory->CreateSwapChainForHwnd(_queue.Get(), window, &desc, nullptr, nullptr, chain.GetAddressOf()),
		"Create DXGI swap chain");
	check(chain.As(&_chain), "Get DXGI flip-model swap chain");
	if (_encoding == OutputEncoding::Hdr10) {
		check(device.factory.As(&_factory), "Get current D3D12 HDR factory");
		refreshOutputEncoding();
	}
	check(device.factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER), "Disable implicit DXGI fullscreen toggle");

	D3D12_DESCRIPTOR_HEAP_DESC views{};
	views.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	views.NumDescriptors = BufferCount;
	check(_device->CreateDescriptorHeap(&views, IID_PPV_ARGS(_rtvs.GetAddressOf())), "Create D3D12 RTV heap");
	for (auto& frame : _frames) {
		check(_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(frame.allocator.GetAddressOf())),
			"Create D3D12 frame allocator");
	}
	check(_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _frames[0].allocator.Get(), nullptr,
		IID_PPV_ARGS(_commands.GetAddressOf())), "Create D3D12 graphics list");
	check(_commands->Close(), "Close initial D3D12 command list");
	check(_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(_fence.GetAddressOf())), "Create D3D12 frame fence");
	bindTargets();
}

SwapChain::~SwapChain()
{
	// Do not submit uncommitted work; no GPU state changed for this frame.
	if (_recording) {
		_commands->Close();
		_recording = false;
		resolveCheckpoint(_nextFence - 1);
	}
	// A partially submitted fatal frame may have executed but not signaled.
	// Its checkpoint cannot be released as complete even during teardown.
	failCheckpoint();
	// Best effort during unwinding. Do not hang indefinitely on a removed or hung device.
	if (_fence && (_executed || _nextFence > 1) && SUCCEEDED(_device->GetDeviceRemovedReason())) {
		try {
			finish();
		} catch (...) {
		}
	}
}

void SwapChain::checkDevice(HRESULT result, const char* operation) const
{
	if (FAILED(result)) {
		const auto removed = _device->GetDeviceRemovedReason();
		check(FAILED(removed) ? removed : result, operation);
	}
}

bool SwapChain::monitorSupportsHdr10(IDXGIFactory1& factory, HMONITOR monitor) noexcept
{
	if (!monitor) {
		return false;
	}
	for (UINT a = 0;; ++a) {
		Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
		if (FAILED(factory.EnumAdapters1(a, adapter.GetAddressOf()))) {
			return false;
		}
		for (UINT o = 0;; ++o) {
			Microsoft::WRL::ComPtr<IDXGIOutput> output;
			if (FAILED(adapter->EnumOutputs(o, output.GetAddressOf()))) {
				break;
			}
			DXGI_OUTPUT_DESC desc{};
			if (FAILED(output->GetDesc(&desc)) || desc.Monitor != monitor || !desc.AttachedToDesktop) {
				continue;
			}
			Microsoft::WRL::ComPtr<IDXGIOutput6> advanced;
			DXGI_OUTPUT_DESC1 advancedDesc{};
			return SUCCEEDED(output.As(&advanced)) && SUCCEEDED(advanced->GetDesc1(&advancedDesc)) &&
				advancedDesc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
		}
	}
}

void SwapChain::negotiateOutputEncoding(IDXGIFactory1& factory, HWND window)
{
	constexpr auto hdr10 = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
	if (!monitorSupportsHdr10(factory, MonitorFromWindow(window, MONITOR_DEFAULTTONULL))) {
		throw HResultError(DXGI_ERROR_UNSUPPORTED, "D3D12 HDR10 requires Windows HDR on the current display");
	}
	UINT support = 0;
	checkDevice(_chain->CheckColorSpaceSupport(hdr10, &support), "Check D3D12 HDR10 swap-chain color space");
	if (!(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) {
		throw HResultError(DXGI_ERROR_UNSUPPORTED, "D3D12 HDR10 color space is unavailable for presentation");
	}
	checkDevice(_chain->SetColorSpace1(hdr10), "Set D3D12 HDR10 swap-chain color space");
}

void SwapChain::refreshOutputEncoding()
{
	if (_encoding == OutputEncoding::Sdr) {
		return;
	}
	if (_recording) {
		throw std::logic_error("Cannot refresh D3D12 output color during recording");
	}
	if (!_factory->IsCurrent()) {
		Microsoft::WRL::ComPtr<IDXGIFactory1> current;
		checkDevice(CreateDXGIFactory1(IID_PPV_ARGS(current.GetAddressOf())), "Refresh D3D12 HDR factory");
		_factory = std::move(current);
	}
	negotiateOutputEncoding(*_factory.Get(), _window);
}

void SwapChain::bindTargets()
{
	auto handle = _rtvs->GetCPUDescriptorHandleForHeapStart();
	const auto stride = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	for (UINT i = 0; i != BufferCount; ++i, handle.ptr += stride) {
		auto& frame = _frames[i];
		checkDevice(_chain->GetBuffer(i, IID_PPV_ARGS(frame.target.GetAddressOf())), "Get DXGI back buffer");
		frame.rtv = handle;
		_device->CreateRenderTargetView(frame.target.Get(), nullptr, frame.rtv);
	}
}

void SwapChain::wait(UINT64 value)
{
	constexpr UINT64 Removed = std::numeric_limits<UINT64>::max();
	const auto completed = _fence->GetCompletedValue();
	if (completed == Removed) {
		checkDevice(DXGI_ERROR_DEVICE_REMOVED, "Query D3D12 fence");
	}
	if (completed >= value) {
		return;
	}
	checkDevice(_fence->SetEventOnCompletion(value, _event.handle), "Arm D3D12 fence event");
	const auto status = WaitForSingleObject(_event.handle, 10000);
	if (status != WAIT_OBJECT_0) {
		const auto error = status == WAIT_TIMEOUT ? HRESULT_FROM_WIN32(ERROR_TIMEOUT) : HRESULT_FROM_WIN32(GetLastError());
		checkDevice(error, "Wait for D3D12 fence");
	}
	const auto reached = _fence->GetCompletedValue();
	if (reached == Removed || reached < value) {
		// A device loss or a stale completion must never authorize allocator reuse.
		checkDevice(reached == Removed ? DXGI_ERROR_DEVICE_REMOVED : E_FAIL, "Verify D3D12 fence completion");
	}
}

UINT64 SwapChain::signal()
{
	// UINT64_MAX is reserved as GetCompletedValue's device-removed sentinel.
	if (_nextFence == std::numeric_limits<UINT64>::max()) {
		throw std::overflow_error("D3D12 fence sequence exhausted");
	}
	const auto target = _nextFence;
	checkDevice(_queue->Signal(_fence.Get(), target), "Signal D3D12 graphics fence");
	++_nextFence;
	return target;
}

bool SwapChain::Checkpoint::wait(std::uint64_t timeoutNs) const
{
	if (!_fence) {
		return true;
	}
	if (_frameTarget && _frameTarget->failed) {
		throw std::logic_error("D3D12 checkpoint has no valid submission fence");
	}
	const auto target = _frameTarget ? _frameTarget->value : std::optional<UINT64>{_value};
	constexpr auto removed = std::numeric_limits<UINT64>::max();
	const auto isComplete = [&]() {
		const auto completed = _fence->GetCompletedValue();
		if (completed == removed) {
			const auto reason = _device->GetDeviceRemovedReason();
			check(FAILED(reason) ? reason : DXGI_ERROR_DEVICE_REMOVED, "Query D3D12 checkpoint fence");
		}
		return target && completed >= *target;
	};
	if (isComplete()) {
		return true;
	}
	if (!target || !timeoutNs) {
		return false;
	}

	// Managers normally poll an older ring segment and return on the first
	// counter read. For the finite slow path poll the real fence without
	// arming an event that might outlive a timed-out/deleted checkpoint.
	using Clock = std::chrono::steady_clock;
	using Nanoseconds = std::chrono::nanoseconds;
	const auto start = Clock::now();
	for (;;) {
		const auto elapsed = static_cast<std::uint64_t>(
			std::chrono::duration_cast<Nanoseconds>(Clock::now() - start).count());
		if (elapsed >= timeoutNs) {
			return false;
		}
		if (timeoutNs - elapsed >= 1000000) {
			Sleep(1);
		} else {
			SwitchToThread();
		}
		if (isComplete()) {
			return true;
		}
	}
}

SwapChain::Checkpoint SwapChain::checkpoint()
{
	if (_failed) {
		throw std::logic_error("Cannot checkpoint a failed D3D12 swap chain");
	}
	Checkpoint result;
	result._device = _device;
	result._fence = _fence;
	if (_recording) {
		if (!_frameCheckpoint) {
			_frameCheckpoint = std::make_shared<Checkpoint::FrameTarget>();
		}
		result._frameTarget = _frameCheckpoint;
	} else {
		result._value = _nextFence - 1;
	}
	return result;
}

void SwapChain::resolveCheckpoint(UINT64 value) noexcept
{
	if (_frameCheckpoint) {
		_frameCheckpoint->value = value;
		_frameCheckpoint.reset();
	}
}

void SwapChain::failCheckpoint() noexcept
{
	if (_frameCheckpoint) {
		_frameCheckpoint->failed = true;
		_frameCheckpoint.reset();
	}
}

void SwapChain::finish()
{
	if (_recording) {
		throw std::logic_error("Cannot drain a recording D3D12 frame");
	}
	wait(signal());
}

void SwapChain::resize(UINT width, UINT height)
{
	if (_recording) {
		throw std::logic_error("Cannot resize during D3D12 frame recording");
	}
	if (_failed) {
		throw std::logic_error("D3D12 swap chain cannot be reused after failure");
	}
	if (!width || !height) {
		_minimized = true;
		return;
	}
	_minimized = false;
	if (width == _width && height == _height) {
		return;
	}
	_failed = true;
	finish();
	for (auto& frame : _frames) {
		frame.target.Reset();
		frame.fence = 0;
	}
	checkDevice(_chain->ResizeBuffers(BufferCount, width, height, bufferFormat(), 0), "Resize DXGI back buffers");
	refreshOutputEncoding();
	bindTargets();
	_width = width;
	_height = height;
	_occluded = false;
	_failed = false;
}

void SwapChain::transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = resource;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = before;
	barrier.Transition.StateAfter = after;
	_commands->ResourceBarrier(1, &barrier);
}

void SwapChain::prepareReadback(UINT64 bytes)
{
	if (_readback && _readback->GetDesc().Width >= bytes) {
		return;
	}
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_READBACK;
	heap.CreationNodeMask = 1;
	heap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = bytes;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
	checkDevice(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
		nullptr, IID_PPV_ARGS(buffer.GetAddressOf())), "Create D3D12 framebuffer readback buffer");
	_readback = std::move(buffer);
}

bool SwapChain::beginFrame(Recording& recording)
{
	if (_failed || _recording) {
		throw std::logic_error("Cannot begin a D3D12 frame in the current state");
	}
	recording = {};
	if (_minimized) {
		return false;
	}
	_failed = true;
	if (_occluded) {
		const auto probe = _chain->Present(0, DXGI_PRESENT_TEST);
		checkDevice(probe, "Test DXGI presentation");
		if (probe == DXGI_STATUS_OCCLUDED) {
			_failed = false;
			return false;
		}
		_occluded = false;
	}

	_recordingIndex = _chain->GetCurrentBackBufferIndex();
	auto& frame = _frames.at(_recordingIndex);
	wait(frame.fence);
	checkDevice(frame.allocator->Reset(), "Reset D3D12 frame allocator");
	checkDevice(_commands->Reset(frame.allocator.Get(), nullptr), "Reset D3D12 command list");
	transition(frame.target.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
	recording = {_commands.Get(), frame.target.Get(), frame.rtv, _recordingIndex, _width, _height};
	_recording = true;
	_failed = false;
	return true;
}

void SwapChain::discardFrame()
{
	if (!_recording) {
		return;
	}
	_recording = false;
	_failed = true;
	// No ExecuteCommandLists is issued on discard. The prior queue fence
	// is still necessary if older work remains in flight.
	resolveCheckpoint(_nextFence - 1);
	checkDevice(_commands->Close(), "Close discarded D3D12 graphics list");
	_failed = false;
}

SwapChain::Screenshot SwapChain::readbackAndResume(ID3D12Resource* source, UINT subresource,
	D3D12_RESOURCE_STATES sourceState, const D3D12_BOX& region, Submission onSubmit, void* context)
{
	if (!_recording || _failed || !source ||
		sourceState == D3D12_RESOURCE_STATE_COPY_DEST || sourceState == D3D12_RESOURCE_STATE_COPY_SOURCE ||
		region.left >= region.right || region.top >= region.bottom || region.front != 0 || region.back != 1) {
		throw std::invalid_argument("Invalid D3D12 current-recording readback");
	}
	auto& frame = _frames[_recordingIndex];
	const auto sourceDesc = source->GetDesc();
	if (sourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || sourceDesc.Format != Format ||
		sourceDesc.SampleDesc.Count != 1 || sourceDesc.DepthOrArraySize != 1 || !sourceDesc.MipLevels ||
		subresource >= sourceDesc.MipLevels ||
		(source == frame.target.Get() && (subresource || sourceState != D3D12_RESOURCE_STATE_RENDER_TARGET))) {
		throw std::invalid_argument("D3D12 readback requires one single-sample, non-array RGBA8 texture subresource");
	}
	const auto mip = subresource % sourceDesc.MipLevels;
	const auto sourceWidth = (std::max)(UINT64{1}, sourceDesc.Width >> mip);
	const auto sourceHeight = (std::max)(UINT{1}, sourceDesc.Height >> mip);
	if (region.right > sourceWidth || region.bottom > sourceHeight) {
		throw std::out_of_range("D3D12 readback rectangle exceeds its texture subresource");
	}
	Screenshot pixels;
	pixels.width = region.right - region.left;
	pixels.height = region.bottom - region.top;
	auto footprintDesc = sourceDesc;
	footprintDesc.Width = pixels.width;
	footprintDesc.Height = pixels.height;
	footprintDesc.DepthOrArraySize = footprintDesc.MipLevels = 1;
	footprintDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	UINT rows = 0;
	UINT64 rowBytes = 0, bytes = 0;
	_device->GetCopyableFootprints(&footprintDesc, 0, 1, 0, &footprint, &rows, &rowBytes, &bytes);
	if (rows != pixels.height || rowBytes != UINT64{pixels.width} * 4 || bytes > std::numeric_limits<SIZE_T>::max() ||
		!rows || bytes < rowBytes || rowBytes > pixels.rgba.max_size() / rows) {
		throw std::runtime_error("Invalid D3D12 readback footprint");
	}
	const auto row = static_cast<std::size_t>(rowBytes);
	pixels.rgba.resize(row * rows);
	prepareReadback(bytes); // Allocation failures do not alter the open list.
	_commands->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {source, subresource, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE};
	_commands->ResourceBarrier(1, &barrier);
	D3D12_TEXTURE_COPY_LOCATION from{}, to{};
	from.pResource = source;
	from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	from.SubresourceIndex = subresource;
	to.pResource = _readback.Get();
	to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	to.PlacedFootprint = footprint;
	_commands->CopyTextureRegion(&to, 0, 0, 0, &from, &region);
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
	barrier.Transition.StateAfter = sourceState;
	_commands->ResourceBarrier(1, &barrier);

	// If the resumed suffix is discarded, the actual back buffer must
	// already be in PRESENT. This transition does not call DXGI Present.
	transition(frame.target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
	_failed = true;
	checkDevice(_commands->Close(), "Close D3D12 readback prefix");
	_recording = false;
	ID3D12CommandList* lists[]{_commands.Get()};
	_executed = true;
	_queue->ExecuteCommandLists(1, lists);
	if (onSubmit) {
		onSubmit(context);
	}
	try {
		frame.fence = signal();
		resolveCheckpoint(frame.fence);
	} catch (...) {
		failCheckpoint();
		throw;
	}
	wait(frame.fence);
	void* data = nullptr;
	const D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
	checkDevice(_readback->Map(0, &range, &data), "Map current D3D12 readback");
	const auto* first = static_cast<const std::uint8_t*>(data) + footprint.Offset;
	for (UINT y = 0; y < rows; ++y) {
		std::memcpy(pixels.rgba.data() + y * row, first + static_cast<SIZE_T>(y) * footprint.Footprint.RowPitch, row);
	}
	const D3D12_RANGE noWrites{0, 0};
	_readback->Unmap(0, &noWrites);
	checkDevice(frame.allocator->Reset(), "Reset allocator after D3D12 readback");
	checkDevice(_commands->Reset(frame.allocator.Get(), nullptr), "Resume D3D12 recording after readback");
	transition(frame.target.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
	_recording = true;
	_failed = false;
	return pixels;
}

bool SwapChain::submitFrame(UINT syncInterval, std::array<std::uint8_t, 4>* readback, Submission onSubmit, void* context,
	std::array<UINT, 2> pixelAt, Screenshot* screenshot, Hdr10Pixel* hdr10Validation)
{
	return submit(syncInterval, readback, onSubmit, context, pixelAt, screenshot, hdr10Validation);
}

bool SwapChain::renderClear(const std::array<float, 4>& color, std::array<std::uint8_t, 4>* readback)
{
	Recording recording{};
	if (!beginFrame(recording)) {
		return false;
	}
	recording.commands->ClearRenderTargetView(recording.rtv, color.data(), 0, nullptr);
	return submit(1, readback, nullptr, nullptr, {}, nullptr, nullptr);
}

bool SwapChain::submit(UINT syncInterval, std::array<std::uint8_t, 4>* readback, Submission onSubmit, void* context,
	std::array<UINT, 2> pixelAt, Screenshot* screenshot, Hdr10Pixel* hdr10Validation)
{
	if (!_recording || _failed || syncInterval > 4) {
		throw std::logic_error("Cannot submit a D3D12 frame in the current state");
	}
	if ((readback || screenshot) && _encoding != OutputEncoding::Sdr) {
		throw std::logic_error("D3D12 display readback requires SDR RGBA8; HDR10 is packed PQ");
	}
	if (hdr10Validation && _encoding != OutputEncoding::Hdr10) {
		throw std::logic_error("Packed PQ validation readback requires an HDR10 backbuffer");
	}
	if ((readback || hdr10Validation) && (pixelAt[0] >= _width || pixelAt[1] >= _height)) {
		throw std::out_of_range("D3D12 readback pixel is outside the drawable");
	}
	auto& frame = _frames[_recordingIndex];
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
	footprint.Footprint = {bufferFormat(), 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
	UINT64 copyBytes = sizeof(std::uint32_t);
	size_t packedRowBytes = 0;
	Screenshot pixels;
	if (screenshot) {
		const auto desc = frame.target->GetDesc();
		UINT rows = 0;
		UINT64 rowBytes = 0;
		_device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &rowBytes, &copyBytes);
		if (rows != _height || rowBytes != UINT64{_width} * 4 ||
			copyBytes < rowBytes || copyBytes > std::numeric_limits<SIZE_T>::max() ||
			!rows || rowBytes > pixels.rgba.max_size() / rows) {
			throw std::runtime_error("Invalid D3D12 screenshot footprint");
		}
		packedRowBytes = static_cast<size_t>(rowBytes);
		pixels.width = _width;
		pixels.height = _height;
		pixels.rgba.resize(packedRowBytes * rows);
	}
	if (readback || screenshot || hdr10Validation) {
		prepareReadback(screenshot ? copyBytes : D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
	}
	_failed = true;
	if (readback || screenshot || hdr10Validation) {
		transition(frame.target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
		D3D12_TEXTURE_COPY_LOCATION source{};
		source.pResource = frame.target.Get();
		source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		D3D12_TEXTURE_COPY_LOCATION dest{};
		dest.pResource = _readback.Get();
		dest.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dest.PlacedFootprint = footprint;
		const D3D12_BOX region{pixelAt[0], pixelAt[1], 0, pixelAt[0] + 1, pixelAt[1] + 1, 1};
		_commands->CopyTextureRegion(&dest, 0, 0, 0, &source, screenshot ? nullptr : &region);
		transition(frame.target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
	} else {
		transition(frame.target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
	}
	checkDevice(_commands->Close(), "Close D3D12 graphics list");
	_recording = false;
	ID3D12CommandList* lists[] = {_commands.Get()};
	_executed = true;
	_queue->ExecuteCommandLists(1, lists);
	if (onSubmit) {
		onSubmit(context);
	}
	const auto presented = _chain->Present(syncInterval, 0);
	// Signal even when Present fails: the submitted commands may still be in flight.
	try {
		frame.fence = signal();
		resolveCheckpoint(frame.fence);
	} catch (...) {
		// Commands may have executed, but there is no fence by which to
		// certify completion. Do not let callers poll an orphaned ticket.
		failCheckpoint();
		throw;
	}
	checkDevice(presented, "Present DXGI frame");
	_occluded = presented == DXGI_STATUS_OCCLUDED;
	if (readback || screenshot || hdr10Validation) {
		wait(frame.fence);
		const D3D12_RANGE readRange{0, static_cast<SIZE_T>(copyBytes)};
		void* data = nullptr;
		checkDevice(_readback->Map(0, &readRange, &data), "Map D3D12 framebuffer readback");
		const auto* rows = static_cast<const std::uint8_t*>(data) + footprint.Offset;
		if (screenshot) {
			for (UINT y = 0; y < _height; ++y) {
				std::memcpy(pixels.rgba.data() + static_cast<size_t>(y) * packedRowBytes,
					rows + static_cast<size_t>(y) * footprint.Footprint.RowPitch, packedRowBytes);
			}
		}
		if (readback) {
			const auto at = screenshot ? static_cast<size_t>(pixelAt[1]) * footprint.Footprint.RowPitch +
				static_cast<size_t>(pixelAt[0]) * 4 : 0;
			std::memcpy(readback->data(), rows + at, readback->size());
		}
		if (hdr10Validation) {
			std::memcpy(&hdr10Validation->packed, rows, sizeof(hdr10Validation->packed));
		}
		const D3D12_RANGE noWrites{0, 0};
		_readback->Unmap(0, &noWrites);
		if (screenshot) {
			*screenshot = std::move(pixels);
		}
	}
	_failed = false;
	return !_occluded;
}

} // namespace graphics::directx12
