#pragma once

#include "device.h"
#include <array>

struct SDL_Window;
struct ImGuiContext;
struct ImGui_ImplDX12_InitInfo;

namespace graphics::directx12 {

// Private stock overlay. The caller owns the existing context and SDL window,
// and must retire the viewport queue before destroying this renderer.
class EngineImGui {
public:
	EngineImGui(const Device& device, SDL_Window* window);
	~EngineImGui();
	EngineImGui(const EngineImGui&) = delete;
	EngineImGui& operator=(const EngineImGui&) = delete;

	void newFrame();
	void draw(const SwapChain::Recording& target, const SwapChain::Checkpoint& submission);

private:
	static constexpr UINT DescriptorCount = 64;
	static void allocate(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* cpu,
		D3D12_GPU_DESCRIPTOR_HANDLE* gpu);
	static void release(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
		D3D12_GPU_DESCRIPTOR_HANDLE gpu);
	bool ownsDescriptor(UINT64 gpu) const noexcept;
	void requireContext() const;

	ImGuiContext* _context = nullptr;
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> _queue;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> _descriptors;
	UINT _increment = 0;
	std::array<bool, DescriptorCount> _used{};
	std::array<SwapChain::Checkpoint, SwapChain::BufferCount> _retirement{};
	UINT _next = 0;
	int _lastDraw = -1;
};

} // namespace graphics::directx12
