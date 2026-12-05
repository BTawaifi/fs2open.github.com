#pragma once

#include "native_openxr_session.h"

namespace graphics::directx12 {

class OpenXREyeDrawRecorder {
public:
	virtual ~OpenXREyeDrawRecorder() = default;

	struct Pass {
		ID3D12GraphicsCommandList& commands;
		const OpenXRStereoEye& eye;
		D3D12_VIEWPORT viewport;
		D3D12_RECT scissor;
		XrTime displayTime;
		UINT slot, eyeIndex;
		ID3D12CommandQueue* queue = nullptr;
	};

	// Called after slot retirement and before either eye. A declined stereo
	// records no GPU work; releaseSlot still follows.
	virtual bool beginStereo(UINT, const std::array<OpenXRStereoEye, 2>&, XrTime) noexcept { return true; }
	// Called immediately after ExecuteCommandLists, even if signaling its
	// retirement fence subsequently fails. Do not release slot storage here.
	virtual void onSubmitted(UINT) noexcept {}
	virtual const void* drawOwnerToken() const noexcept { return nullptr; }

	// Record draw commands synchronously on the given open list. The eye
	// image enters and must leave RuntimeColorState. This callback must not
	// close/submit the list, retain the pass, or advance game simulation.
	// Any referenced descriptors, uploads, PSOs and resources remain alive
	// per slot until releaseSlot, even when recording fails.
	virtual bool recordEye(const Pass& pass) noexcept = 0;
	virtual void releaseSlot(UINT slot) noexcept = 0;
};

// Concrete renderer for the isolated NativeOpenXRSession. The actor must
// outlive this object, and the session must be destroyed before both.
class NativeOpenXREyeRenderer final : public OpenXRStereoRenderer {
public:
	static constexpr UINT SlotCount = 3;

	enum class Outcome { None, Submitted, Busy, InvalidTarget, DrawDeclined, GraphicsFailure };

	NativeOpenXREyeRenderer(const NativeOpenXRBinding& binding, OpenXREyeDrawRecorder& recorder);
	~NativeOpenXREyeRenderer() override;

	NativeOpenXREyeRenderer(const NativeOpenXREyeRenderer&) = delete;
	NativeOpenXREyeRenderer& operator=(const NativeOpenXREyeRenderer&) = delete;

	bool submitEyes(const std::array<OpenXRStereoEye, 2>& eyes, XrTime displayTime,
		ID3D12CommandQueue& queue) noexcept override;
	bool graphicsFailed() const noexcept override { return _failed; }
	const void* drawOwnerToken() const noexcept override { return _recorder.drawOwnerToken(); }
	void retireEyeWork() noexcept override;

	Outcome lastOutcome() const noexcept { return _outcome; }
	HRESULT lastError() const noexcept { return _error; }

private:
	struct Slot {
		Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
		Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> commands;
		std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 2> eyes;
		UINT64 fence = 0;
		bool actorUsed = false;
	};
	void releaseSlot(UINT slot) noexcept;
	bool graphicsFailure(HRESULT error) noexcept;
	bool targetValid(const OpenXRStereoEye& eye) const noexcept;

	OpenXREyeDrawRecorder& _recorder;
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> _queue;
	Microsoft::WRL::ComPtr<ID3D12Fence> _fence;
	std::array<Slot, SlotCount> _slots;
	HANDLE _event = nullptr;
	UINT64 _lastSignaled = 0;
	UINT _nextSlot = 0;
	bool _executedWithoutFence = false;
	bool _failed = false;
	Outcome _outcome = Outcome::None;
	HRESULT _error = S_OK;
};

} // namespace graphics::directx12
