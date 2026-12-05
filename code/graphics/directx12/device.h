#pragma once

// Windows-only backend building block. This scaffold does not register a GraphicsAPI.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

namespace graphics::directx12 {

class HResultError : public std::runtime_error {
public:
	HResultError(HRESULT code, const char* operation);
	HRESULT code() const noexcept { return _code; }

private:
	HRESULT _code;
};

void check(HRESULT result, const char* operation);

struct Device {
	Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
	Microsoft::WRL::ComPtr<ID3D12Device> gpu;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> graphicsQueue;

	// WARP and the debug layer are explicitly requested. Never fall back to WARP silently.
	static Device create(bool warp, bool debug);
};

class SwapChain {
public:
	static constexpr UINT BufferCount = 2;
	static constexpr DXGI_FORMAT Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	enum class OutputEncoding { Sdr, Hdr10 };

	// HDR10 only negotiates the presentation surface. Its caller must
	// output PQ/BT.2020 pixels; the game viewport still uses SDR.
	SwapChain(const Device& device, HWND window, UINT width, UINT height,
		OutputEncoding encoding = OutputEncoding::Sdr);
	// Use a current factory: existing swap chains can retain stale output objects.
	static bool monitorSupportsHdr10(IDXGIFactory1& factory, HMONITOR monitor) noexcept;
	OutputEncoding outputEncoding() const noexcept { return _encoding; }
	DXGI_FORMAT bufferFormat() const noexcept
	{
		return _encoding == OutputEncoding::Hdr10 ? DXGI_FORMAT_R10G10B10A2_UNORM : Format;
	}
	~SwapChain();
	SwapChain(const SwapChain&) = delete;
	SwapChain& operator=(const SwapChain&) = delete;

	struct Recording {
		ID3D12GraphicsCommandList* commands;
		ID3D12Resource* color;
		D3D12_CPU_DESCRIPTOR_HANDLE rtv;
		UINT slot;
		UINT width;
		UINT height;
	};

	// Acquires a fenced frame, opens the command list and transitions the color
	// to RENDER_TARGET. The caller must leave it in that state when submitting.
	// All returned pointers expire at submit/discard/resize.
	bool beginFrame(Recording& recording);
	struct Screenshot {
		UINT width = 0, height = 0;
		std::vector<std::uint8_t> rgba; // Tight, top-down swap-chain RGBA8.
	};
	// Validation-only sample of the actual R10G10B10A2 PQ backbuffer. This
	// packed value is not an SDR screenshot or a display luminance reading.
	struct Hdr10Pixel {
		std::uint32_t packed = 0;
		constexpr std::uint32_t red() const noexcept { return packed & 1023; }
		constexpr std::uint32_t green() const noexcept { return (packed >> 10) & 1023; }
		constexpr std::uint32_t blue() const noexcept { return (packed >> 20) & 1023; }
		constexpr std::uint32_t alpha() const noexcept { return packed >> 30; }
	};
	using Submission = void (*)(void* context) noexcept;
	// Optional readback waits for this submission; normal presents never
	// allocate or map the readback resource. Outputs survive later resizes.
	bool submitFrame(UINT syncInterval, std::array<std::uint8_t, 4>* readback = nullptr,
		Submission onSubmit = nullptr, void* context = nullptr, std::array<UINT, 2> pixelAt = {},
		Screenshot* screenshot = nullptr, Hdr10Pixel* hdr10Validation = nullptr);
	void discardFrame();
	bool canRecord() const noexcept { return _recording && !_failed; }
	// Submit the recorded prefix, synchronously read current same-list
	// RGBA8 2D pixels and resume on the same unpresented drawable.
	// HDR and array/cube sources are not accepted by this capture path.
	// The owner must first stabilize every open non-swapchain attachment.
	Screenshot readbackAndResume(ID3D12Resource* source, UINT subresource, D3D12_RESOURCE_STATES sourceState,
		const D3D12_BOX& region, Submission onSubmit = nullptr, void* context = nullptr);

	// A graphics-queue checkpoint. Requesting one while a frame is being
	// recorded defers it to that frame's real submission fence. A discarded
	// frame resolves to the last preceding queue signal instead. Like
	// SwapChain itself, checkpoints are used on the render thread only.
	class Checkpoint {
	public:
		// Before the viewport has ever submitted GPU work, the default
		// checkpoint is already complete.
		Checkpoint() = default;
		// Zero polls. A still-recording, unsubmitted frame returns false
		// immediately; waiting here cannot advance the render thread.
		bool wait(std::uint64_t timeoutNs) const;

	private:
		friend class SwapChain;
		struct FrameTarget {
			std::optional<UINT64> value;
			bool failed = false;
		};
		Microsoft::WRL::ComPtr<ID3D12Device> _device;
		Microsoft::WRL::ComPtr<ID3D12Fence> _fence;
		std::shared_ptr<const FrameTarget> _frameTarget;
		UINT64 _value = 0;
	};
	Checkpoint checkpoint();

	// Clear/readback helper used by the standalone probe.
	// The caller must stop using this instance after any error.
	bool renderClear(const std::array<float, 4>& color, std::array<std::uint8_t, 4>* readback = nullptr);
	void resize(UINT width, UINT height);
	// Refresh a negotiated HDR color space after a monitor move even if
	// the drawable size did not change. Call only between recordings.
	void refreshOutputEncoding();
	void finish();
	UINT width() const noexcept { return _width; }
	UINT height() const noexcept { return _height; }

private:
	struct Event {
		HANDLE handle = nullptr;
		Event();
		~Event();
		Event(const Event&) = delete;
		Event& operator=(const Event&) = delete;
	};
	struct Frame {
		Microsoft::WRL::ComPtr<ID3D12Resource> target;
		Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
		D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
		UINT64 fence = 0;
	};
	void bindTargets();
	void negotiateOutputEncoding(IDXGIFactory1& factory, HWND window);
	void wait(UINT64 value);
	UINT64 signal();
	void resolveCheckpoint(UINT64 value) noexcept;
	void failCheckpoint() noexcept;
	void transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);
	void prepareReadback(UINT64 bytes);
	void checkDevice(HRESULT result, const char* operation) const;
	bool submit(UINT syncInterval, std::array<std::uint8_t, 4>* readback, Submission onSubmit, void* context,
		std::array<UINT, 2> pixelAt, Screenshot* screenshot, Hdr10Pixel* hdr10Validation);

	Microsoft::WRL::ComPtr<IDXGIFactory1> _factory;
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> _queue;
	Microsoft::WRL::ComPtr<IDXGISwapChain3> _chain;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _rtvs;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> _commands;
	Microsoft::WRL::ComPtr<ID3D12Fence> _fence;
	Microsoft::WRL::ComPtr<ID3D12Resource> _readback;
	std::array<Frame, BufferCount> _frames;
	Event _event;
	std::shared_ptr<Checkpoint::FrameTarget> _frameCheckpoint;
	UINT64 _nextFence = 1;
	const HWND _window;
	const OutputEncoding _encoding;
	UINT _width = 0;
	UINT _height = 0;
	UINT _recordingIndex = 0;
	bool _recording = false;
	bool _executed = false;
	bool _minimized = false;
	bool _occluded = false;
	// Retain resources until teardown on a fatal partial submission or device error.
	bool _failed = false;
};

} // namespace graphics::directx12
