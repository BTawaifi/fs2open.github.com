#include "graphics/directx12/device.h"
#include "graphics/directx12/solid_draw.h"
#include "graphics/directx12/scene_targets.h"
#include "graphics/directx12/shader_layout.h"
#include "graphics/directx12/smaa_validation_options.h"
#include <d3d12sdklayers.h>

#include <filesystem>
#include <cstdio>
#include <cstring>
#include <utility>

namespace dx = graphics::directx12;
void validateTextureCopies(const dx::Device& device);
void validateStockMsaa(const dx::Device& device, const std::filesystem::path& shaderDirectory);
void validateScenePresentation(const dx::Device& device, HWND window, const std::filesystem::path& path, bool embedded);
void validateStockModel(const dx::Device& device, HWND window, const std::filesystem::path& path, bool embedded);
void validateLensPipeline(const dx::Device& device, const std::filesystem::path& path);
void validateStockSmaa(const dx::Device& device, const std::filesystem::path& shaderDirectory,
	const std::filesystem::path& reference, const std::filesystem::path& capture, dx::StockSmaaPreset preset);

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

void checkDebugQueue(ID3D12InfoQueue* diagnostics, bool fail = true)
{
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
		if (fail && (hasErrors || diagnostics->GetNumMessagesDiscardedByMessageCountLimit())) {
			throw std::runtime_error("D3D12 debug queue contained errors or dropped messages");
		}
	}
}

void validateHdr10Surface(const dx::Device& device, HWND window)
{
	dx::SwapChain chain(device, window, 480, 320, dx::SwapChain::OutputEncoding::Hdr10);
	// ST.2084 optical transfer for a neutral 100 nit patch (100/10000).
	constexpr float pq100 = 0.5080784215f;
	constexpr std::array<float, 4> patch{pq100, pq100, pq100, 1.0f};
	for (const auto& extent : {std::array<UINT, 2>{480, 320}, std::array<UINT, 2>{512, 352}}) {
		chain.resize(extent[0], extent[1]);
		dx::SwapChain::Recording frame{};
		if (!chain.beginFrame(frame) || frame.color->GetDesc().Format != DXGI_FORMAT_R10G10B10A2_UNORM ||
			frame.width != extent[0] || frame.height != extent[1]) {
			throw std::runtime_error("D3D12 HDR10 did not acquire the expected 10-bit back buffer");
		}
		frame.commands->ClearRenderTargetView(frame.rtv, patch.data(), 0, nullptr);
		bool rejectedSdrReadback = false;
		std::array<std::uint8_t, 4> pixel{};
		try {
			chain.submitFrame(1, &pixel);
		} catch (const std::logic_error&) {
			rejectedSdrReadback = true;
		}
		if (!rejectedSdrReadback || !chain.canRecord()) {
			throw std::runtime_error("D3D12 HDR10 accepted RGBA8 capture or abandoned a recoverable recording");
		}
		if (!chain.submitFrame(1)) {
			throw std::runtime_error("D3D12 HDR10 probe frame was occluded or not presented");
		}
		pumpMessages();
	}
	chain.finish();
}

} // namespace

int main(int argc, char* argv[])
{
	bool warp = false;
	bool debug = false;
	bool optionalDebug = false;
	bool hdr10Surface = false;
	bool embeddedModel = false;
	bool embeddedPresentation = false;
	std::filesystem::path lens, model, presentation, smaa, smaaReference, smaaCapture, msaa;
	std::optional<dx::StockSmaaPreset> smaaPreset;
	for (int i = 1; i < argc; ++i) {
		if (std::strcmp(argv[i], "--warp") == 0) {
			warp = true;
		} else if (std::strcmp(argv[i], "--debug") == 0) {
			debug = true;
		} else if (std::strcmp(argv[i], "--debug-if-available") == 0) {
			optionalDebug = true;
		} else if (std::strcmp(argv[i], "--hdr10-surface") == 0) {
			hdr10Surface = true;
		} else if (std::strcmp(argv[i], "--lens") == 0 && i + 1 < argc) {
			lens = argv[++i];
		} else if (std::strcmp(argv[i], "--msaa-shaders") == 0 && i + 1 < argc && msaa.empty()) {
			msaa = argv[++i];
		} else if (std::strcmp(argv[i], "--smaa-shaders") == 0 && i + 1 < argc && smaa.empty()) {
			smaa = argv[++i];
		} else if (std::strcmp(argv[i], "--smaa-preset") == 0 && i + 1 < argc && !smaaPreset) {
			smaaPreset = dx::parseStockSmaaPreset(argv[++i]);
			if (!smaaPreset) {
				std::fputs("SMAA preset must be low, medium, high or ultra\n", stderr);
				return 2;
			}
		} else if (std::strcmp(argv[i], "--smaa-reference") == 0 && i + 1 < argc && smaaReference.empty()) {
			smaaReference = argv[++i];
		} else if (std::strcmp(argv[i], "--smaa-capture") == 0 && i + 1 < argc && smaaCapture.empty()) {
			smaaCapture = argv[++i];
		} else if (std::strcmp(argv[i], "--embedded-model") == 0) {
			embeddedModel = true;
		} else if (std::strcmp(argv[i], "--model") == 0 && i + 1 < argc) {
			model = argv[++i];
		} else if (std::strcmp(argv[i], "--embedded-presentation") == 0) {
			embeddedPresentation = true;
		} else if (std::strcmp(argv[i], "--presentation") == 0 && i + 1 < argc) {
			presentation = argv[++i];
		} else {
			std::fprintf(stderr, "Usage: fso_dx12_probe [--hdr10-surface [--debug]] or [--warp] [--debug | --debug-if-available] [--lens shader-directory] [--model shader-directory | --embedded-model] [--presentation shader-directory | --embedded-presentation]\n");
			std::fputs("  or: fso_dx12_probe --msaa-shaders directory [--warp] [--debug]\n", stderr);
			std::fputs("  or: fso_dx12_probe --smaa-shaders directory [--warp] [--debug] [--smaa-preset name] [--smaa-reference file] [--smaa-capture file]\n", stderr);
			return 2;
		}
	}

	if ((smaa.empty() && (!smaaReference.empty() || !smaaCapture.empty() || smaaPreset)) ||
		(!smaa.empty() && (hdr10Surface || embeddedModel || embeddedPresentation || !lens.empty() || !model.empty() || !presentation.empty()))) {
		std::fputs("SMAA is a standalone offscreen probe; require --smaa-shaders and do not combine with other fixtures\n", stderr);
		return 2;
	}

	if (!msaa.empty() && (!smaa.empty() || hdr10Surface || embeddedModel || embeddedPresentation ||
			!lens.empty() || !model.empty() || !presentation.empty())) {
		std::fputs("MSAA is a standalone offscreen probe; do not combine with other fixtures\n", stderr);
		return 2;
	}
	if (hdr10Surface && (warp || embeddedModel || embeddedPresentation || !lens.empty() || !model.empty() || !presentation.empty())) {
		std::fputs("--hdr10-surface is a standalone hardware display probe; only --debug may accompany it\n", stderr);
		return 2;
	}

	if ((embeddedPresentation && !presentation.empty()) || (embeddedModel && !model.empty())) {
		std::fputs("Choose either embedded or external shaders for each fixture\n", stderr);
		return 2;
	}

	Microsoft::WRL::ComPtr<ID3D12InfoQueue> diagnostics;
	try {
		if (optionalDebug && !debug) {
			Microsoft::WRL::ComPtr<ID3D12Debug> layer;
			Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
			debug = SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(layer.GetAddressOf()))) &&
				SUCCEEDED(CreateDXGIFactory2(DXGI_CREATE_FACTORY_DEBUG, IID_PPV_ARGS(factory.GetAddressOf())));
			std::puts(debug ? "Using D3D12 debug layer" : "Optional D3D12 debug layer unavailable");
		}
		if (!smaa.empty() || !msaa.empty()) {
			const auto device = dx::Device::create(warp, debug);
			if (debug) {
				dx::check(device.gpu.As(&diagnostics), "Read offscreen D3D12 AA debug queue");
			}
			if (!msaa.empty()) {
				validateStockMsaa(device, msaa);
			} else {
				validateStockSmaa(device, smaa, smaaReference, smaaCapture, smaaPreset.value_or(dx::StockSmaaPreset::High));
			}
			checkDebugQueue(diagnostics.Get());
			return 0;
		}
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
		if (debug) {
			dx::check(device.gpu.As(&diagnostics), "Read D3D12 debug queue");
		}
		if (hdr10Surface) {
			validateHdr10Surface(device, window.handle);
			checkDebugQueue(diagnostics.Get());
			std::puts("PASS: D3D12 hardware HDR10 surface and resize (no game HDR rendering)");
			return 0;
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
			geometry.beginCockpitDepth(frame.commands);
			chain.discardFrame();
			geometry.abandonGeometry();
			if (geometry.cockpitDepthActive()) {
				throw std::runtime_error("Discarded D3D12 recording retained its cockpit depth scope");
			}
			if (!chain.beginFrame(frame)) {
				throw std::runtime_error("No acquired D3D12 frame for geometry transitions");
			}
			geometry.beginGeometry(frame.commands, true);
			const auto worldDsv = geometry.sceneGeometryViews(frame.commands).depth;
			geometry.beginDeferredGeometry(frame.commands, true);
			const auto worldLights = geometry.beginDeferredLighting(frame.commands);
			geometry.finishDeferredLighting(frame.commands);
			geometry.captureEffectSnapshot(frame.commands);
			const auto worldEffect = geometry.sampledEffectSnapshot(frame.commands);
			geometry.beginCockpitDepth(frame.commands);
			const auto cockpitDsv = geometry.sceneGeometryViews(frame.commands).depth;
			if (!worldDsv.ptr || !cockpitDsv.ptr || worldDsv.ptr == cockpitDsv.ptr) {
				throw std::runtime_error("D3D12 cockpit and world shared a depth/stencil attachment");
			}
			geometry.beginDeferredGeometry(frame.commands, true);
			if (geometry.deferredGeometryViews(frame.commands).depth.ptr != cockpitDsv.ptr) {
				throw std::runtime_error("D3D12 cockpit deferred geometry wrote world depth");
			}
			const auto cockpitLights = geometry.beginDeferredLighting(frame.commands);
			if (cockpitLights.depth.image == worldLights.depth.image) {
				throw std::runtime_error("D3D12 cockpit deferred light samples world depth");
			}
			geometry.finishDeferredLighting(frame.commands);
			geometry.endCockpitDepth(frame.commands);
			const auto restoredEffect = geometry.sampledEffectSnapshot(frame.commands);
			if (geometry.sceneGeometryViews(frame.commands).depth.ptr != worldDsv.ptr || !worldEffect ||
				!restoredEffect || worldEffect->image != restoredEffect->image || geometry.cockpitDepthActive()) {
				throw std::runtime_error("D3D12 cockpit depth restore lost world depth or effect snapshot");
			}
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
			if (!chain.beginFrame(frame)) throw std::runtime_error("Could not acquire current-frame readback probe");
			uploads.begin(frame.slot);
			const auto prefixTicket = uploads.ticket();
			const auto prefixFence = chain.checkpoint();
			const auto previousUpload = uploads.allocate(16, 4);
			const UINT prefixSlot = frame.slot;
			dx::TextureUpload hdr(device.gpu.Get(), 4, 4, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, true);
			dx::TextureUpload cube(device.gpu.Get(), 4, 4, 6, 1, DXGI_FORMAT_R8G8B8A8_UNORM, true, true);
			constexpr auto sample = static_cast<D3D12_RESOURCE_STATES>(
				D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			for (auto* source : {hdr.resource(), cube.resource()}) {
				bool unsupported = false;
				try {
					chain.readbackAndResume(source, 0, sample, {0, 0, 0, 1, 1, 1});
				} catch (const std::invalid_argument&) {
					unsupported = true;
				}
				if (!unsupported || !chain.canRecord() || prefixFence.wait(0)) {
					throw std::runtime_error("Unsupported HDR or cube readback altered the active frame");
				}
			}
			bool activeResizeRejected = false;
			try {
				chain.resize(0, 0);
			} catch (const std::logic_error&) {
				activeResizeRejected = true;
			}
			if (!activeResizeRejected || !chain.canRecord()) {
				throw std::runtime_error("Active D3D12 recording accepted a minimize resize");
			}
			frame.commands->ClearRenderTargetView(frame.rtv, red.data(), 0, nullptr);
			const std::array<float, 4> translucent{0, 1, 0, 0};
			const D3D12_RECT secondRow{17, 40, 20, 41};
			frame.commands->ClearRenderTargetView(frame.rtv, translucent.data(), 1, &secondRow);
			const D3D12_BOX region{17, 39, 0, 20, 41, 1};
			const auto current = chain.readbackAndResume(frame.color, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, region,
				[](void* context) noexcept { static_cast<dx::FrameUpload*>(context)->commitPrefix(); }, &uploads);
			const auto suffixTicket = uploads.ticket();
			const auto suffixUpload = uploads.allocate(16, 4);
			if (current.width != 3 || current.height != 2 || current.rgba.size() != 24 || !prefixFence.wait(0) ||
				prefixTicket->state != dx::FrameUpload::SubmissionState::Submitted ||
				suffixTicket->state != dx::FrameUpload::SubmissionState::Recording || prefixTicket == suffixTicket ||
				(previousUpload.resource == suffixUpload.resource && previousUpload.offset == suffixUpload.offset) ||
				std::memcmp(current.rgba.data(), RedPixel.data(), 4) != 0 ||
				current.rgba[12] != 0 || current.rgba[13] != 255 || current.rgba[14] != 0 || current.rgba[15] != 0) {
				throw std::runtime_error("Current-frame region readback lost rows, alpha, or upload submission identity");
			}
			// Discard only the suffix. The executed prefix was not presented
			// and must remain in the same buffer with a legal PRESENT state.
			frame.commands->ClearRenderTargetView(frame.rtv, red.data(), 0, nullptr);
			chain.discardFrame();
			uploads.finish(false);
			if (suffixTicket->state != dx::FrameUpload::SubmissionState::Discarded ||
				!chain.beginFrame(frame) || frame.slot != prefixSlot ||
				!chain.submitFrame(1, &drawn, nullptr, nullptr, {17, 40}) ||
				drawn != std::array<std::uint8_t, 4>{0, 255, 0, 0}) {
				throw std::runtime_error("Current-frame readback implicitly presented or discarded accepted prefix pixels");
			}
			// Minimizing after an accepted prefix must not reopen or leave
			// stale drawable handles; resizing must use fresh image dimensions.
			chain.resize(0, 0);
			if (chain.beginFrame(frame) || frame.commands || frame.color) {
				throw std::runtime_error("Minimized D3D12 readback lifecycle exposed a stale drawable");
			}
			chain.resize(701, 383);
			if (!chain.beginFrame(frame) || frame.width != 701 || frame.height != 383) {
				throw std::runtime_error("D3D12 readback lifecycle did not acquire the resized drawable");
			}
			frame.commands->ClearRenderTargetView(frame.rtv, green.data(), 0, nullptr);
			const auto resized = chain.readbackAndResume(frame.color, 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
				{700, 382, 0, 701, 383, 1});
			if (resized.width != 1 || resized.height != 1 || resized.rgba.size() != 4 ||
				std::memcmp(resized.rgba.data(), greenPx.data(), 4) != 0 ||
				current.rgba.size() != 24 || std::memcmp(current.rgba.data(), RedPixel.data(), 4) != 0) {
				throw std::runtime_error("D3D12 resize readback reused stale image or changed owned CPU pixels");
			}
			chain.discardFrame();
			chain.finish();
			std::puts("PASS: scoped RGBA readback, rejected HDR/cubemap, and minimize/resize");
		}
		dx::SwapChain::Checkpoint abandonedAfterRestart;
		{
			dx::SwapChain restarted(device, window.handle, 389, 221);
			dx::SwapChain::Recording frame{};
			if (!restarted.beginFrame(frame)) throw std::runtime_error("Could not restart DXGI on the same HWND");
			const std::array<float, 4> blue{0, 0, 1, 1};
			frame.commands->ClearRenderTargetView(frame.rtv, blue.data(), 0, nullptr);
			const auto pixels = restarted.readbackAndResume(frame.color, 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
				{388, 220, 0, 389, 221, 1});
			if (pixels.rgba != std::vector<std::uint8_t>{0, 0, 255, 255}) {
				throw std::runtime_error("Same-HWND restart readback returned stale pixels");
			}
			abandonedAfterRestart = restarted.checkpoint();
			if (abandonedAfterRestart.wait(0)) {
				throw std::runtime_error("Restarted suffix resolved before teardown");
			}
			// Destructor discards only this suffix and retires accepted work.
		}
		if (!abandonedAfterRestart.wait(0)) {
			throw std::runtime_error("Swapchain teardown did not retire the discarded restart suffix");
		}
		{
			dx::SwapChain reopened(device, window.handle, 389, 221);
			checkClear(reopened, {1, 0, 0, 1}, {255, 0, 0, 255});
		}
		std::puts("PASS: same-HWND restart after a committed prefix and discarded suffix");
		checkDebugQueue(diagnostics.Get());
		std::printf("PASS: D3D12 %s, frame ring, minimize/resize, present, and two RGBA readbacks\n",
			warp ? "WARP" : "hardware");
		return 0;
	} catch (const std::exception& ex) {
		std::fprintf(stderr, "FAIL: %s\n", ex.what());
		try {
			checkDebugQueue(diagnostics.Get(), false);
		} catch (const std::exception& debugError) {
			std::fprintf(stderr, "D3D12 diagnostics: %s\n", debugError.what());
		}
		return 1;
	}
}
