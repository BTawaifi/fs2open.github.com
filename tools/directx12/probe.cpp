#include "graphics/directx12/device.h"
#include "graphics/directx12/solid_draw.h"
#include "graphics/directx12/scene_targets.h"
#include "graphics/directx12/shader_layout.h"
#include <d3d12sdklayers.h>

#include <filesystem>
#include <cstdio>
#include <cstring>
#include <utility>

namespace dx = graphics::directx12;
void validateTextureCopies(const dx::Device& device);
void validateScenePresentation(const dx::Device& device, HWND window, const std::filesystem::path& path, bool embedded);
void validateStockModel(const dx::Device& device, HWND window, const std::filesystem::path& path, bool embedded);
void validateLensPipeline(const dx::Device& device, const std::filesystem::path& path);

namespace {

LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (message == WM_CLOSE) {
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

struct Window {
	HWND handle = nullptr;
	~Window()
	{
		if (handle) {
			DestroyWindow(handle);
		}
	}
};

void pumpMessages()
{
	MSG message{};
	while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
		if (message.message == WM_QUIT) {
			throw std::runtime_error("Probe window was closed before completing the test");
		}
		TranslateMessage(&message);
		DispatchMessageW(&message);
	}
}

void checkClear(dx::SwapChain& chain, const std::array<float, 4>& color, const std::array<std::uint8_t, 4>& expected)
{
	std::array<std::uint8_t, 4> pixel{};
	if (!chain.renderClear(color, &pixel)) {
		throw std::runtime_error("DXGI did not present the probe frame (window minimized or occluded)");
	}
	if (pixel != expected) {
		std::fprintf(stderr, "Unexpected RGBA pixel: %u, %u, %u, %u\n",
			static_cast<unsigned>(pixel[0]), static_cast<unsigned>(pixel[1]),
			static_cast<unsigned>(pixel[2]), static_cast<unsigned>(pixel[3]));
		throw std::runtime_error("D3D12 readback did not match the expected clear color");
	}
}

} // namespace

int main(int argc, char* argv[])
{
	bool warp = false;
	bool debug = false;
	bool embeddedModel = false;
	bool embeddedPresentation = false;
	std::filesystem::path lens, model, presentation;
	for (int i = 1; i < argc; ++i) {
		if (std::strcmp(argv[i], "--warp") == 0) {
			warp = true;
		} else if (std::strcmp(argv[i], "--debug") == 0) {
			debug = true;
		} else if (std::strcmp(argv[i], "--lens") == 0 && i + 1 < argc) {
			lens = argv[++i];
		} else if (std::strcmp(argv[i], "--embedded-model") == 0) {
			embeddedModel = true;
		} else if (std::strcmp(argv[i], "--model") == 0 && i + 1 < argc) {
			model = argv[++i];
		} else if (std::strcmp(argv[i], "--embedded-presentation") == 0) {
			embeddedPresentation = true;
		} else if (std::strcmp(argv[i], "--presentation") == 0 && i + 1 < argc) {
			presentation = argv[++i];
		} else {
			std::fprintf(stderr, "Usage: fso_dx12_probe [--warp] [--debug] [--lens shader-directory] [--model shader-directory | --embedded-model] [--presentation shader-directory | --embedded-presentation]\n");
			return 2;
		}
	}

	if ((embeddedPresentation && !presentation.empty()) || (embeddedModel && !model.empty())) {
		std::fputs("Choose either embedded or external shaders for each fixture\n", stderr);
		return 2;
	}

	try {
		const auto module = GetModuleHandleW(nullptr);
		const wchar_t name[] = L"FSOD3D12Probe";
		WNDCLASSW klass{};
		klass.lpfnWndProc = windowProc;
		klass.hInstance = module;
		klass.lpszClassName = name;
		if (!RegisterClassW(&klass)) {
			throw dx::HResultError(HRESULT_FROM_WIN32(GetLastError()), "Register probe window class");
		}
		Window window{CreateWindowW(name, L"FreeSpace Open D3D12 probe", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
			CW_USEDEFAULT, CW_USEDEFAULT, 640, 480, nullptr, nullptr, module, nullptr)};
		if (!window.handle) {
			throw dx::HResultError(HRESULT_FROM_WIN32(GetLastError()), "Create probe window");
		}
		pumpMessages();

		const auto device = dx::Device::create(warp, debug);
		Microsoft::WRL::ComPtr<ID3D12InfoQueue> diagnostics;
		if (debug) {
			dx::check(device.gpu.As(&diagnostics), "Read D3D12 debug queue");
		}
		validateTextureCopies(device);
		if (embeddedPresentation || !presentation.empty()) {
			validateScenePresentation(device, window.handle, presentation, embeddedPresentation);
			std::puts("PASS: stock HDR tone map, top-left orientation, FP16 overlay composition, final SDR gamma and discard/reuse");
		}
		if (embeddedModel || !model.empty()) {
			validateStockModel(device, window.handle, model, embeddedModel);
			std::puts("PASS: native stock forward model, texture layers, 16/32-bit index subranges, depth and alpha cutout");
		}
		if (!lens.empty()) {
			validateLensPipeline(device, lens);
			std::puts("PASS: native D3D12 Alcubierre lens PSO creation (no warp drawing)");
		}
		{
			dx::FrameUpload uploads(device.gpu.Get());
			dx::SceneTargets geometry(device.gpu.Get(), 64, 48);
			dx::SolidDraw solid(device.gpu.Get());
			dx::FrameDescriptors descriptors(device.gpu.Get());
			dx::BitmapDraw bitmap(device.gpu.Get());
			dx::TextureUpload image(device.gpu.Get(), 2, 2, 2, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
			dx::SwapChain chain(device, window.handle, 480, 320);
			const std::array<float, 4> green{0, 1, 0, 1};
			const std::array<float, 4> red{1, 0, 0, 1};
			checkClear(chain, red, {255, 0, 0, 255});
			dx::SwapChain::Recording frame{};
			if (!chain.beginFrame(frame)) {
				throw std::runtime_error("No acquired D3D12 frame for the draw test");
			}
			const auto submittedFence = chain.checkpoint();
			if (submittedFence.wait(0) || submittedFence.wait(1'000'000)) {
				throw std::runtime_error("D3D12 checkpoint completed before recording submission");
			}
			uploads.begin(frame.slot);
			const std::array<std::uint8_t, 4> blue{0, 0, 255, 255};
			const std::array<dx::SolidDraw::Vertex, 3> triangle{{
				{0.0f, 0.0f, blue}, {48.0f, 0.0f, blue}, {0.0f, 48.0f, blue},
			}};
			frame.commands->ClearRenderTargetView(frame.rtv, red.data(), 0, nullptr);
			solid.triangles(frame, uploads, triangle.data(), static_cast<UINT>(triangle.size()), {0, 0, 48, 48});
			std::array<std::uint8_t, 4> drawn{};
			if (!chain.submitFrame(1, &drawn, [](void* context) noexcept { static_cast<dx::FrameUpload*>(context)->finish(true); }, &uploads) || drawn != blue) {
				throw std::runtime_error("D3D12 solid triangle did not reach the acquired back buffer");
			}
			if (!submittedFence.wait(0)) {
				throw std::runtime_error("D3D12 checkpoint did not resolve after readback completion");
			}
			const std::array<std::uint8_t, 4> white{255, 255, 255, 255};
			const std::array<std::uint8_t, 4> greenPx{0, 255, 0, 255};
			const std::array firstLayer{blue, blue, blue, blue};
			const std::array secondLayer{greenPx, greenPx, greenPx, greenPx};
			const std::array<dx::TextureUpload::Source, 2> layers{{
				{firstLayer.data(), 8, 16}, {secondLayer.data(), 8, 16},
			}};
			if (!chain.beginFrame(frame)) {
				throw std::runtime_error("No acquired D3D12 frame for the discard-and-reupload test");
			}
			const auto abandonedFence = chain.checkpoint();
			uploads.begin(frame.slot);
			image.recordUpload(frame.commands, uploads, layers.data(), static_cast<UINT>(layers.size()));
			if (!image.available(uploads)) {
				throw std::runtime_error("A same-list texture upload was not visible to later draws");
			}
			chain.discardFrame();
			uploads.finish(false);
			if (!abandonedFence.wait(0)) {
				throw std::runtime_error("D3D12 discarded checkpoint did not resolve to the completed predecessor");
			}
			if (image.available(uploads)) {
				throw std::runtime_error("A discarded D3D12 upload incorrectly published texture contents");
			}
			if (!chain.beginFrame(frame)) {
				throw std::runtime_error("No acquired D3D12 frame for the textured draw test");
			}
			uploads.begin(frame.slot);
			descriptors.begin(frame.slot);

			image.recordUpload(frame.commands, uploads, layers.data(), static_cast<UINT>(layers.size()));
			const std::array<dx::BitmapDraw::Vertex, 3> textured{{
				{0.0f, 0.0f, 0.0f, 0.0f, white}, {48.0f, 0.0f, 1.0f, 0.0f, white}, {0.0f, 48.0f, 0.0f, 1.0f, white},
			}};
			const dx::ShaderLayout::Register pageRegisters[] = {
				{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 32, 2},
				{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 32, 2},
			};
			const dx::ShaderLayout pageLayout(device.gpu.Get(), pageRegisters, std::size(pageRegisters));
			const auto previous = pageLayout.reserve(descriptors);
			// Fill the first sampler page while leaving room for SRVs. A draw
			// needing two samplers must move BOTH heaps to the next page.
			const auto fill = descriptors.reserve(0, dx::FrameDescriptors::SamplerCapacity - 2);
			const auto next = pageLayout.reserve(descriptors);
			if (fill.samplers.heap != previous.samplers.heap || next.samplers.heap == previous.samplers.heap ||
				next.resources.heap == previous.resources.heap ||
				next.resources.pageIndex != next.samplers.pageIndex ||
				!descriptors.owns(previous.resources) || !descriptors.owns(previous.samplers)) {
				throw std::runtime_error("D3D12 descriptor rollover broke a paired table reservation");
			}
			for (const auto* table : {&previous, &next}) {
				for (UINT reg = 32; reg <= 33; ++reg) {
					image.createArrayView(pageLayout.cpuSlot(*table, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, reg));
					D3D12_SAMPLER_DESC sample{};
					sample.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
					sample.AddressU = sample.AddressV = sample.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
					sample.MaxAnisotropy = 1;
					sample.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
					sample.MaxLOD = D3D12_FLOAT32_MAX;
					device.gpu->CreateSampler(&sample,
						pageLayout.cpuSlot(*table, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, reg));
				}
			}
			pageLayout.apply(frame.commands, descriptors, next);
			pageLayout.apply(frame.commands, descriptors, previous);
			frame.commands->ClearRenderTargetView(frame.rtv, red.data(), 0, nullptr);
			bitmap.triangles(frame, uploads, descriptors, image, 1, textured.data(),
				static_cast<UINT>(textured.size()), {0, 0, 48, 48});
			descriptors.seal();
			if (!chain.submitFrame(1, &drawn, [](void* context) noexcept { static_cast<dx::FrameUpload*>(context)->finish(true); }, &uploads) || drawn != greenPx) {
				throw std::runtime_error("D3D12 textured triangle did not sample the expected array layer");
			}
			if (descriptors.owns(previous.resources)) {
				throw std::runtime_error("D3D12 descriptor reservation survived sealing");
			}
			std::puts("PASS: paired descriptor page rollover and earlier table rebinding");
			if (!chain.beginFrame(frame)) {
				throw std::runtime_error("No acquired D3D12 frame for the discard test");
			}
			geometry.beginGeometry(frame.commands, true);
			chain.discardFrame();
			geometry.abandonGeometry();
			if (!chain.beginFrame(frame)) {
				throw std::runtime_error("No acquired D3D12 frame for geometry transitions");
			}
			geometry.beginGeometry(frame.commands, true);
			geometry.endGeometry(frame.commands);
			descriptors.begin(frame.slot);
			geometry.colorView(dx::SceneTargets::Color::Scene, descriptors.allocate().cpu);
			geometry.depthView(descriptors.allocate().cpu);
			descriptors.seal();
			frame.commands->ClearRenderTargetView(frame.rtv, red.data(), 0, nullptr);
			if (!chain.submitFrame(1, &drawn) || drawn != std::array<std::uint8_t, 4>{255, 0, 0, 255}) {
				throw std::runtime_error("D3D12 geometry transitions did not preserve the swap-chain target");
			}
			checkClear(chain, red, {255, 0, 0, 255});
			// Push past the swap-chain ring without a CPU readback wait on every frame.
			for (unsigned i = 0; i != 12; ++i) {
				pumpMessages();
				if (!chain.renderClear(i % 2 ? red : green)) {
					throw std::runtime_error("Probe window occluded during the frame-ring test");
				}
			}
			chain.resize(0, 0);
			if (chain.renderClear(green)) {
				throw std::runtime_error("Minimized swap chain submitted a frame");
			}
			chain.resize(719, 400);
			if (chain.width() != 719 || chain.height() != 400) {
				throw std::runtime_error("Swap-chain resize was not applied");
			}
			checkClear(chain, green, {0, 255, 0, 255});
			if (!chain.beginFrame(frame)) {
				throw std::runtime_error("No acquired D3D12 frame for the screenshot test");
			}
			// 719x4 is not a legal D3D footprint pitch. A green band only
			// below the first row distinguishes strip-padding from flipping.
			const D3D12_RECT band{0, 1, 719, 400};
			frame.commands->ClearRenderTargetView(frame.rtv, red.data(), 0, nullptr);
			frame.commands->ClearRenderTargetView(frame.rtv, green.data(), 1, &band);
			dx::SwapChain::Screenshot shot;
			if (!chain.submitFrame(1, &drawn, nullptr, nullptr, {718, 399}, &shot) ||
				shot.width != 719 || shot.height != 400 || shot.rgba.size() != 719 * 400 * 4u || drawn != greenPx) {
				throw std::runtime_error("D3D12 full screenshot and simultaneous point readback did not agree");
			}
			const auto matches = [&](size_t x, size_t y, const std::array<std::uint8_t, 4>& expected) {
				return std::memcmp(shot.rgba.data() + (y * shot.width + x) * 4, expected.data(), expected.size()) == 0;
			};
			constexpr std::array<std::uint8_t, 4> RedPixel{255, 0, 0, 255};
			if (!matches(0, 0, RedPixel) || !matches(718, 0, RedPixel) ||
				!matches(0, 1, greenPx) || !matches(718, 399, greenPx)) {
				throw std::runtime_error("D3D12 screenshot row padding, order or channel conversion failed");
			}
			std::puts("PASS: full screenshot RGBA readback and unaligned-width row packing");
			chain.finish();
		}
		if (diagnostics) {
			bool hasErrors = false;
			const auto count = diagnostics->GetNumStoredMessagesAllowedByRetrievalFilter();
			for (UINT64 i = 0; i != count; ++i) {
				SIZE_T length = 0;
				dx::check(diagnostics->GetMessage(i, nullptr, &length), "Size D3D12 debug message");
				auto* entry = static_cast<D3D12_MESSAGE*>(::operator new(length));
				const auto hr = diagnostics->GetMessage(i, entry, &length);
				if (SUCCEEDED(hr) && (entry->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
						entry->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION)) {
					std::fprintf(stderr, "D3D12 validation: %s\n", entry->pDescription);
					hasErrors = true;
				}
				::operator delete(entry);
				dx::check(hr, "Read D3D12 debug message");
			}
			if (hasErrors || diagnostics->GetNumMessagesDiscardedByMessageCountLimit()) {
				throw std::runtime_error("D3D12 debug queue contained errors or dropped messages");
			}
		}
		std::printf("PASS: D3D12 %s, frame ring, minimize/resize, present, and two RGBA readbacks\n",
			warp ? "WARP" : "hardware");
		return 0;
	} catch (const std::exception& ex) {
		std::fprintf(stderr, "FAIL: %s\n", ex.what());
		return 1;
	}
}
