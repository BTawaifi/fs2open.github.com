#include "engine_imgui.h"

#include "composition_target.h"

#include "imgui.h"
#include "backends/imgui_impl_dx12.h"
#include "backends/imgui_impl_sdl3.h"

#include <algorithm>
#include <cmath>

namespace graphics::directx12 {
namespace {

constexpr std::uint64_t WaitTimeout = 5'000'000'000;

} // namespace

EngineImGui::EngineImGui(const Device& device, SDL_Window* window)
	: _context(ImGui::GetCurrentContext()), _device(device.gpu), _queue(device.graphicsQueue)
{
	if (!_context || !window || !device.gpu || !device.graphicsQueue ||
		ImGui::GetIO().BackendPlatformUserData || ImGui::GetIO().BackendRendererUserData ||
		!ImGui::GetIO().Fonts || ImGui::GetIO().Fonts->RefCount != 1) {
		throw std::invalid_argument("D3D12 ImGui needs one unused context, a private font atlas, and a native SDL window");
	}

	D3D12_DESCRIPTOR_HEAP_DESC heap{};
	heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	heap.NumDescriptors = DescriptorCount;
	check(device.gpu->CreateDescriptorHeap(&heap, IID_PPV_ARGS(_descriptors.GetAddressOf())),
		"Create native D3D12 ImGui descriptors");
	_increment = device.gpu->GetDescriptorHandleIncrementSize(heap.Type);

	if (!ImGui_ImplSDL3_InitForOther(window)) {
		throw std::runtime_error("Initialize SDL3 platform support for D3D12 ImGui");
	}
	ImGui_ImplDX12_InitInfo info{};
	info.Device = _device.Get();
	info.CommandQueue = _queue.Get();
	info.NumFramesInFlight = SwapChain::BufferCount;
	info.RTVFormat = CompositionTarget::Format;
	info.DSVFormat = DXGI_FORMAT_UNKNOWN;
	info.UserData = this;
	info.SrvDescriptorHeap = _descriptors.Get();
	info.SrvDescriptorAllocFn = allocate;
	info.SrvDescriptorFreeFn = release;
	if (!ImGui_ImplDX12_Init(&info)) {
		ImGui_ImplSDL3_Shutdown();
		throw std::runtime_error("Initialize native D3D12 renderer for ImGui");
	}
	if (!ImGui_ImplDX12_CreateDeviceObjects()) {
		ImGui_ImplDX12_Shutdown();
		ImGui_ImplSDL3_Shutdown();
		throw std::runtime_error("Create native D3D12 ImGui pipeline");
	}
}

EngineImGui::~EngineImGui()
{
	auto* previous = ImGui::GetCurrentContext();
	ImGui::SetCurrentContext(_context);
	ImGui_ImplDX12_Shutdown();
	ImGui_ImplSDL3_Shutdown();
	ImGui::SetCurrentContext(previous);
}

void EngineImGui::allocate(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* cpu,
	D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
{
	auto& self = *static_cast<EngineImGui*>(info->UserData);
	const auto it = std::find(self._used.begin(), self._used.end(), false);
	if (it == self._used.end()) {
		throw std::overflow_error("Native D3D12 ImGui descriptor budget exceeded");
	}
	const auto offset = static_cast<UINT>(it - self._used.begin()) * self._increment;
	*it = true;
	*cpu = self._descriptors->GetCPUDescriptorHandleForHeapStart();
	*gpu = self._descriptors->GetGPUDescriptorHandleForHeapStart();
	cpu->ptr += offset;
	gpu->ptr += offset;
}

bool EngineImGui::ownsDescriptor(UINT64 gpu) const noexcept
{
	const auto start = _descriptors->GetGPUDescriptorHandleForHeapStart().ptr;
	if (gpu < start) {
		return false;
	}
	const auto offset = gpu - start;
	const auto slot = offset / _increment;
	return offset % _increment == 0 && slot < _used.size() && _used[slot];
}

void EngineImGui::release(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE,
	D3D12_GPU_DESCRIPTOR_HANDLE gpu)
{
	auto& self = *static_cast<EngineImGui*>(info->UserData);
	if (self.ownsDescriptor(gpu.ptr)) {
		const auto start = self._descriptors->GetGPUDescriptorHandleForHeapStart().ptr;
		self._used[(gpu.ptr - start) / self._increment] = false;
	}
}

void EngineImGui::requireContext() const
{
	if (ImGui::GetCurrentContext() != _context || !ImGui::GetIO().Fonts || ImGui::GetIO().Fonts->RefCount != 1) {
		throw std::logic_error("D3D12 ImGui cannot render with a different context or shared atlas");
	}
}

void EngineImGui::newFrame()
{
	requireContext();
	ImGui_ImplDX12_NewFrame();
	// Shared gr_imgui_begin_frame owns SDL3_NewFrame and ImGui::NewFrame.
}

void EngineImGui::draw(const SwapChain::Recording& target, const SwapChain::Checkpoint& submission)
{
	requireContext();
	auto* data = ImGui::GetDrawData();
	if (!data || !data->Valid || data->DisplaySize.x <= 0 || data->DisplaySize.y <= 0) {
		return;
	}
	const auto frame = ImGui::GetFrameCount();
	if (_lastDraw == frame) {
		throw std::logic_error("D3D12 ImGui draw data was consumed twice in one ImGui frame");
	}
	if (!target.commands || !target.color || !target.rtv.ptr || !target.width || !target.height ||
		target.color->GetDesc().Format != CompositionTarget::Format || data->OwnerViewport != ImGui::GetMainViewport() ||
		!std::isfinite(data->DisplaySize.x) || !std::isfinite(data->DisplaySize.y)) {
		throw std::invalid_argument("D3D12 ImGui requires a matching main composition target");
	}
	const ImVec2 targetScale(static_cast<float>(target.width) / data->DisplaySize.x,
		static_cast<float>(target.height) / data->DisplaySize.y);
	if (!std::isfinite(targetScale.x) || !std::isfinite(targetScale.y)) {
		throw std::invalid_argument("Invalid D3D12 ImGui composition scale");
	}

	const auto textures = data->Textures;
	UINT creates = 0;
	bool deletes = false;
	if (textures) {
		for (const auto* texture : *textures) {
			if (!texture || texture->RefCount != 1 ||
				(texture->BackendUserData && !ownsDescriptor(texture->GetTexID()))) {
				throw std::invalid_argument("D3D12 ImGui texture belongs to another backend");
			}
			if (texture->Status == ImTextureStatus_WantCreate) {
				if (!texture->Pixels || texture->Width <= 0 || texture->Height <= 0 ||
					texture->Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
					texture->Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
					texture->Format != ImTextureFormat_RGBA32 || texture->BytesPerPixel != 4) {
					throw std::invalid_argument("Invalid native D3D12 ImGui atlas data");
				}
				++creates;
			}
			deletes |= texture->Status == ImTextureStatus_WantDestroy &&
				texture->UnusedFrames >= static_cast<int>(SwapChain::BufferCount);
		}
	}
	if (creates > static_cast<UINT>(std::count(_used.begin(), _used.end(), false))) {
		throw std::overflow_error("Native D3D12 ImGui has insufficient atlas descriptors");
	}
	for (const auto* list : data->CmdLists) {
		for (const auto& command : list->CmdBuffer) {
			if (command.UserCallback) {
				if (command.UserCallback != ImDrawCallback_ResetRenderState) {
					throw std::invalid_argument("Native D3D12 ImGui does not run external draw callbacks");
				}
				continue;
			}
			const auto* texture = command.TexRef._TexData;
			const auto known = textures && std::find(textures->begin(), textures->end(), texture) != textures->end();
			if (!texture || !known || (texture->Status != ImTextureStatus_WantCreate &&
				texture->Status != ImTextureStatus_WantUpdates && texture->Status != ImTextureStatus_OK)) {
				throw std::invalid_argument("Native D3D12 ImGui does not import external texture IDs");
			}
			if (texture->Status != ImTextureStatus_WantCreate && !ownsDescriptor(texture->GetTexID())) {
				throw std::invalid_argument("Native D3D12 ImGui texture belongs to another descriptor heap");
			}
		}
	}

	// The vendored renderer rotates its own upload ring per actual draw,
	// which isn't necessarily the swap-chain index after skip/discard.
	if (!_retirement[_next].wait(WaitTimeout)) {
		throw std::runtime_error("D3D12 ImGui upload slot has not retired");
	}
	if (deletes) {
		for (const auto& frameFence : _retirement) {
			if (!frameFence.wait(WaitTimeout)) {
				throw std::runtime_error("D3D12 ImGui atlas still referenced by a pending draw");
			}
		}
	}
	if (textures) {
		for (auto* texture : *textures) {
			if (texture->Status != ImTextureStatus_OK) {
				ImGui_ImplDX12_UpdateTexture(texture);
			}
		}
	}

	_lastDraw = frame;
	_retirement[_next] = submission;
	_next = (_next + 1) % SwapChain::BufferCount;
	auto* list = target.commands;
	ID3D12DescriptorHeap* heaps[] = {_descriptors.Get()};
	list->SetDescriptorHeaps(1, heaps);
	list->OMSetRenderTargets(1, &target.rtv, FALSE, nullptr);

	// Texture commands were processed after native queue-lifetime checks.
	struct RestoreDrawData {
		ImDrawData& draw;
		ImVector<ImTextureData*>* value;
		ImVec2 scale;
		~RestoreDrawData() { draw.Textures = value; draw.FramebufferScale = scale; }
	} restore{*data, textures, data->FramebufferScale};
	data->Textures = nullptr;
	// SDL's window drawable need not match the composition's native extent.
	data->FramebufferScale = targetScale;
	ImGui_ImplDX12_RenderDrawData(data, list);
}

} // namespace graphics::directx12
