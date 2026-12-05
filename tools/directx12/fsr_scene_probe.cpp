// Explicit physical-GPU FSR fixture. Uses known synthetic geometry/motion
// only. An independently verified pinned AMD DX12 runtime is required.
#include "../../freespace2/SDLGraphicsOperations.h"
#include "graphics/directx12/private_compute_pack.h"
#include "graphics/directx12/shader_pack.h"
#include "graphics/directx12/temporal_motion_resolve.h"
#include "graphics/directx12/temporal_upscaler.h"
#include "graphics/directx12/viewport.h"

#include <SDL3/SDL.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace dx = graphics::directx12;
using Microsoft::WRL::ComPtr;
namespace {

constexpr float WorldNear = 1.0f, CockpitNear = 0.125f, Far = 100.0f, VerticalFov = 1.0f;
constexpr float WorldDeviceDepth = 0.5f;
constexpr float InverseZ = (1 - WorldDeviceDepth) / WorldNear + WorldDeviceDepth / Far;
constexpr char RasterShader[] = R"(
cbuffer Draw : register(b0) {
	float4 placement; // current X, prior submitted X, physical raster jitter X,Y in clip units
	float4 depth;     // device Z, inverse view Z
};
float4 vertex(uint index : SV_VertexID) : SV_Position
{
	const float2 q[6] = {
		float2(-1,-1),float2(1,-1),float2(1,1),float2(-1,-1),float2(1,1),float2(-1,1)
	};
	float2 xy = q[index] * float2(0.36f, 0.38f);
	xy.x += placement.x;
	return float4(xy + placement.zw, depth.x, 1);
}
struct Fragment { float4 color : SV_Target0; float4 motion : SV_Target1; };
Fragment fragment()
{
	Fragment f;
	f.color = float4(0.025, 0.15, 1.6, 1); // positive linear HDR after synthetic world pass
	f.motion = float4(0.5 * (placement.y - placement.x), 0, depth.y, 1);
	return f;
}
)";

void require(bool value, const char* error)
{
	if (!value) {
		throw std::runtime_error(error);
	}
}

ComPtr<ID3DBlob> shader(const char* entry, const char* profile)
{
	ComPtr<ID3DBlob> result, errors;
	const auto hr = D3DCompile(RasterShader, std::strlen(RasterShader), "repo_fsr_fixture.hlsl", nullptr, nullptr,
		entry, profile, D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0,
		result.GetAddressOf(), errors.GetAddressOf());
	if (FAILED(hr) && errors) {
		throw std::runtime_error(std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()));
	}
	dx::check(hr, "Compile repository synthetic FSR raster fixture");
	return result;
}

class Geometry {
public:
	explicit Geometry(ID3D12Device* gpu)
	{
		D3D12_ROOT_PARAMETER constants{};
		constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		constants.Constants = {0, 0, 8};
		constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_SIGNATURE_DESC root{1, &constants, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
		ComPtr<ID3DBlob> signature;
		dx::check(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1,
			signature.GetAddressOf(), nullptr), "Create synthetic geometry root layout");
		dx::check(gpu->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(),
			IID_PPV_ARGS(_root.GetAddressOf())), "Create synthetic geometry root signature");
		const auto vertex = shader("vertex", "vs_5_0");
		const auto pixel = shader("fragment", "ps_5_0");
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
		pso.pRootSignature = _root.Get();
		pso.VS = {vertex->GetBufferPointer(), vertex->GetBufferSize()};
		pso.PS = {pixel->GetBufferPointer(), pixel->GetBufferSize()};
		pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pso.RasterizerState.DepthClipEnable = TRUE;
		pso.DepthStencilState.DepthEnable = TRUE;
		pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
		pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
		pso.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
			D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
		pso.DepthStencilState.BackFace = pso.DepthStencilState.FrontFace;
		auto& blend = pso.BlendState.RenderTarget[0];
		blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
		blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
		blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
		blend.LogicOp = D3D12_LOGIC_OP_NOOP;
		blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		pso.SampleMask = UINT_MAX;
		pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pso.NumRenderTargets = 2;
		pso.RTVFormats[0] = pso.RTVFormats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;
		pso.DSVFormat = dx::SceneTargets::DepthFormat;
		pso.SampleDesc.Count = 1;
		dx::check(gpu->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(_pipeline.GetAddressOf())),
			"Create synthetic motion/depth raster pipeline");
	}

	void draw(dx::ViewportRenderer& viewport, dx::TemporalUpscaler::Jitter jitter, float x, float previousX)
	{
		const auto scene = viewport.activeSceneGeometry().value();
		require(scene.motion.ptr && scene.depth.ptr, "Expected active physical motion and depth attachments");
		auto* const list = viewport.activeFrame()->commands;
		viewport.transientUpload().retain(_root.Get());
		viewport.transientUpload().retain(_pipeline.Get());
		const std::array<float, 8> constants{x, previousX, 2 * jitter.x / scene.width, -2 * jitter.y / scene.height,
			WorldDeviceDepth, InverseZ, 0, 0};
		const float background[4]{0.08f, 0.005f, 0.005f, 1};
		list->ClearRenderTargetView(scene.color, background, 0, nullptr);
		const D3D12_CPU_DESCRIPTOR_HANDLE outputs[]{scene.color, scene.motion};
		list->OMSetRenderTargets(2, outputs, FALSE, &scene.depth);
		list->SetGraphicsRootSignature(_root.Get());
		list->SetGraphicsRoot32BitConstants(0, static_cast<UINT>(constants.size()), constants.data(), 0);
		list->SetPipelineState(_pipeline.Get());
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		const D3D12_VIEWPORT vp{0, 0, static_cast<float>(scene.width), static_cast<float>(scene.height), 0, 1};
		const D3D12_RECT clip{0, 0, static_cast<LONG>(scene.width), static_cast<LONG>(scene.height)};
		list->RSSetViewports(1, &vp);
		list->RSSetScissorRects(1, &clip);
		list->DrawInstanced(6, 1, 0, 0);
	}

private:
	ComPtr<ID3D12RootSignature> _root;
	ComPtr<ID3D12PipelineState> _pipeline;
};

dx::TemporalMotionHistory::Camera camera(dx::SceneExtent extent, dx::TemporalUpscaler::Jitter jitter)
{
	const float scale = 1 / std::tan(VerticalFov / 2);
	const float inv = 1 / (Far - WorldNear);
	dx::TemporalMotionHistory::Camera result{};
	result.viewProjection = {scale * extent.height / extent.width, 0, 0, 0, 0, scale, 0, 0,
		0, 0, -Far * inv, -1, 0, 0, -Far * WorldNear * inv, 0};
	result.viewport = {0, 0, 1, 1};
	result.worldNear = WorldNear;
	result.cockpitNear = CockpitNear;
	result.farPlane = Far;
	result.jitterUv = {jitter.x / extent.width, jitter.y / extent.height};
	return result;
}

void checkDebug(ID3D12InfoQueue* queue)
{
	if (!queue) {
		return;
	}
	for (UINT64 i = 0; i < queue->GetNumStoredMessages(); ++i) {
		SIZE_T bytes{};
		dx::check(queue->GetMessage(i, nullptr, &bytes), "Get FSR fixture debug message length");
		const auto storage = std::make_unique<std::uint8_t[]>(bytes);
		auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.get());
		dx::check(queue->GetMessage(i, message, &bytes), "Get FSR fixture debug message");
		if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR || message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
			throw std::runtime_error(message->pDescription);
		}
	}
}

void run(const std::filesystem::path& runtime, bool debug)
{
	require(runtime.is_absolute() && std::filesystem::is_regular_file(runtime / L"amd_fidelityfx_loader_dx12.dll") &&
		std::filesystem::is_regular_file(runtime / L"amd_fidelityfx_upscaler_dx12.dll"),
		"Supply an absolute directory with the independently verified pinned AMD DX12 loader and upscaler DLLs");
	const auto compute = dx::embeddedPrivateCompute(dx::PrivateComputeShader::MotionDepthResolve);
	const auto copyPair = dx::embeddedStockShader(dx::StockShader::SceneCopy);
	require(compute.pShaderBytecode && compute.BytecodeLength && static_cast<bool>(copyPair),
		"Configure the audited embedded private compute and stock shader packs before building the FSR fixture");
	SDLGraphicsOperations platform;
	os::ViewPortProperties props{};
	props.title = "FreeSpace DX12 private FSR GPU probe";
	props.width = 640;
	props.height = 480;
	props.display = SDL_GetPrimaryDisplay();
	require(props.display != 0, "FSR fixture requires an active desktop display");
	const auto window = platform.createDirect3D12DevelopmentViewport(props);
	require(window && window->toSDLWindow(), "FSR fixture could not create its SDL D3D12 window");
	SDL_PumpEvents();
	dx::ViewportRenderer viewport(window->toSDLWindow(), false, debug, std::nullopt, {1, 2});
	auto* const gpu = viewport.device().gpu.Get();
	ComPtr<ID3D12InfoQueue> diagnostics;
	if (debug) {
		dx::check(viewport.device().gpu.As(&diagnostics), "Attach FSR fixture debug info queue");
	}
	Geometry geometry(gpu);
	dx::TemporalMotionResolve gather(gpu, compute);
	dx::FullscreenPass copy(gpu, dx::CompositionTarget::Format, 0, copyPair.vertex, copyPair.pixel);
	dx::TemporalMotionHistory history;
	std::unique_ptr<dx::TemporalUpscaler> upscaler;
	float acceptedX = 0;

	const auto frame = [&](float x, bool submitted, bool reset, bool checkPoison) {
		dx::SwapChain::Recording recording{};
		require(viewport.beginFrame(recording), "FSR fixture must remain visible and unminimized");
		const auto extent = viewport.sceneExtent();
		require(extent.width * 2 == recording.width && extent.height * 2 == recording.height,
			"Expected exact 2x scene/output scale");
		const auto create = [&] {
			return std::make_unique<dx::TemporalUpscaler>(viewport, runtime, dx::TemporalUpscaler::Extent{extent.width, extent.height},
				dx::TemporalUpscaler::Extent{recording.width, recording.height});
		};
		if (checkPoison) {
			bool poisoned = false;
			try {
				(void)upscaler->beginFrame(false);
			} catch (const std::logic_error&) {
				poisoned = true;
			}
			require(poisoned, "Discarded AMD dispatch unexpectedly allowed unsafe context reuse");
			upscaler = create();
		} else if (!upscaler) {
			upscaler = create();
		}
		const auto jitter = upscaler->beginFrame(reset);
		// No textures are sampled by the synthetic raster shader; mip LOD
		// bias is therefore intentionally inapplicable rather than fabricated.
		require(history.begin(camera(extent, jitter), reset), "Expected valid synthetic stock-projection history");
		require((history.constants().depth[3] != 0) != reset, "Synthetic accepted temporal history disagrees");
		viewport.beginScene(true, true);
		geometry.draw(viewport, jitter, x, reset ? x : acceptedX);
		viewport.endScene(); // No optical/post effects in this known synthetic scene.
		const auto ticket = viewport.transientUpload().ticket();
		const dx::TemporalUpscaler::SceneParameters params{16.667f, VerticalFov, 1.0f, true, true, true};
		const auto image = upscaler->recordScene(gather, history.constants(), params);
		require(image.image && image.image->GetDesc().Width == recording.width &&
			image.image->GetDesc().Height == recording.height, "Expected real display-sized AMD output");
		if (submitted) {
			viewport.beginComposition();
			const auto target = viewport.activeComposition().value();
			copy.draw(target.commands, viewport.transientDescriptors(), viewport.transientUpload(),
				{target.color, target.rtv, target.width, target.height}, {image.image, image.view});
			viewport.endComposition(1.0f);
			std::array<std::uint8_t, 4> pixel{};
			const auto xPixel = static_cast<UINT>((0.5f + 0.5f * x) * target.width);
			require(viewport.present(true, &pixel, {xPixel, target.height / 2}), "FSR fixture could not present AMD result");
			require(pixel[2] > 20 && pixel[2] > 2 * pixel[1] && pixel[2] > 2 * pixel[0],
				"FSR output did not preserve the blue HDR object at the current projected location");
			acceptedX = x;
		} else {
			viewport.discardFrame();
		}
		require(ticket->state == (submitted ? dx::FrameUpload::SubmissionState::Submitted :
			dx::FrameUpload::SubmissionState::Discarded), "FSR fixture lost actual frame submission ownership");
		upscaler->finishFrame();
		history.finish(submitted);
	};
	// The reset sample center must lie outside both the last accepted
	// quad and the abandoned quad, with the reset quad fully on screen.
	constexpr float halfWidth = 0.36f;
	constexpr float lastAccepted = 0.12f, abandoned = 0.22f, afterReset = 0.62f;
	static_assert(afterReset - lastAccepted > halfWidth && afterReset - abandoned > halfWidth &&
		afterReset + halfWidth < 1.0f);
	frame(-0.55f, true, true, false);
	frame(lastAccepted, true, false, false);
	frame(abandoned, false, false, false);
	frame(afterReset, true, true, true);
	frame(-0.35f, true, false, false);
	viewport.drain();
	upscaler.reset();
	checkDebug(diagnostics.Get());
	std::puts("PASS: hardware DX12 FSR output pixels, dispatch with authored motion/depth inputs, 2x output and discard/reset");
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
	if (argc < 2 || argc > 3 || (argc == 3 && std::wstring_view(argv[2]) != L"--debug")) {
		std::fputs("Usage: fso_dx12_fsr_scene_probe.exe <absolute-verified-amd-dx12-runtime-dir> [--debug]\n", stderr);
		return 2;
	}
	try {
		run(std::filesystem::path(argv[1]), argc == 3);
	} catch (const std::exception& error) {
		std::fprintf(stderr, "Private DX12 FSR GPU fixture: %s\n", error.what());
		return 1;
	}
}
