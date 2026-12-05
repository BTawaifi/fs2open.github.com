#include "graphics/directx12/composition_target.h"
#include "graphics/directx12/scene_targets.h"
#include "graphics/directx12/shader_pack.h"
#include "graphics/directx12/solid_draw.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace dx = graphics::directx12;
namespace {

std::vector<char> loadShader(const std::filesystem::path& path)
{
	std::ifstream stream(path, std::ios::binary | std::ios::ate);
	const auto size = stream.tellg();
	if (size < 4 || size > 1024 * 1024) {
		throw std::runtime_error("Missing or invalid presentation shader: " + path.string());
	}
	std::vector<char> data(static_cast<std::size_t>(size));
	stream.seekg(0);
	if (!stream.read(data.data(), size) || std::memcmp(data.data(), "DXBC", 4) != 0) {
		throw std::runtime_error("Could not read presentation shader: " + path.string());
	}
	return data;
}

struct ToneMapping {
	float exposure;
	std::int32_t mode;
	float options[11];
};
static_assert(sizeof(ToneMapping) == 52, "Match the stock tonemapping shader's payload");

} // namespace

void validateScenePresentation(const dx::Device& device, HWND window, const std::filesystem::path& directory,
	bool embedded)
{
	std::vector<char> toneVertex, tonePixel, gammaVertex, gammaPixel;
	dx::StockShaderPair tone{}, gamma{};
	if (embedded) {
		tone = dx::embeddedStockShader(dx::StockShader::ToneMap);
		gamma = dx::embeddedStockShader(dx::StockShader::Gamma);
		if (!tone || !gamma) {
			throw std::runtime_error("The probe was built without the embedded stock presentation shaders");
		}
	} else {
		toneVertex = loadShader(directory / "scene-tonemap-v.dxil");
		tonePixel = loadShader(directory / "scene-tonemap-f.dxil");
		gammaVertex = loadShader(directory / "scene-gamma-v.dxil");
		gammaPixel = loadShader(directory / "scene-gamma-f.dxil");
		tone = {{toneVertex.data(), toneVertex.size()}, {tonePixel.data(), tonePixel.size()}};
		gamma = {{gammaVertex.data(), gammaVertex.size()}, {gammaPixel.data(), gammaPixel.size()}};
	}
	dx::SceneTargets scene(device.gpu.Get(), 8, 6);
	dx::FrameUpload upload(device.gpu.Get());
	dx::FrameDescriptors descriptors(device.gpu.Get());
	dx::requireStockShaderSupport(device.gpu.Get());
	std::fputs("Checking stock tone mapping to SDR\n", stderr);
	dx::FullscreenPass pass(device.gpu.Get(), dx::SwapChain::Format, sizeof(ToneMapping), tone.vertex, tone.pixel);
	dx::CompositionTarget composition(device.gpu.Get(), 16, 12);
	std::fputs("Checking stock gamma to SDR\n", stderr);
	dx::FullscreenPass gammaPass(device.gpu.Get(), dx::SwapChain::Format, 16, gamma.vertex, gamma.pixel);
	std::fputs("Checking stock tone mapping to FP16\n", stderr);
	dx::FullscreenPass compositionPass(device.gpu.Get(), dx::CompositionTarget::Format, sizeof(ToneMapping),
		tone.vertex, tone.pixel);
	dx::SolidDraw overlay(device.gpu.Get(), dx::CompositionTarget::Format);
	dx::SwapChain chain(device, window, 480, 320);
	dx::SwapChain::Recording frame{};
	if (!chain.beginFrame(frame)) {
		throw std::runtime_error("No acquired D3D12 presentation fixture frame");
	}
	upload.begin(frame.slot);
	descriptors.begin(frame.slot);
	scene.beginGeometry(frame.commands, true);
	const auto targets = scene.sceneGeometryViews(frame.commands);
	const std::array<float, 4> colors[] = {{0.25f, 0, 0, 1}, {0, 0, 0.75f, 1}, {0, 0.75f, 0, 1}};
	const D3D12_RECT rects[] = {{0, 0, 4, 3}, {4, 0, 8, 3}, {0, 3, 8, 6}};
	for (size_t i = 0; i != std::size(rects); ++i) {
		frame.commands->ClearRenderTargetView(targets.color, colors[i].data(), 1, &rects[i]);
	}
	scene.endGeometry(frame.commands);
	ToneMapping constants{};
	constants.exposure = 2.0f;
	constants.mode = 0; // Stock linear clamp + gamma display encoding.
	const auto input = scene.sampledColor(dx::SceneTargets::Color::Scene);
	const dx::FullscreenPass::Target output{frame.color, frame.rtv, frame.width, frame.height};
	bool rejectedAlias = false;
	try {
		pass.draw(frame.commands, descriptors, upload, output, {frame.color, input.view}, &constants);
	} catch (const std::invalid_argument&) {
		rejectedAlias = true;
	}
	if (!rejectedAlias) {
		throw std::runtime_error("D3D12 fullscreen pass accepted aliasing its output");
	}
	pass.draw(frame.commands, descriptors, upload, output, {input.image, input.view}, &constants);
	descriptors.seal();
	std::array<std::uint8_t, 4> pixel{};
	const auto submitted = chain.submitFrame(1, &pixel,
		[](void* context) noexcept { static_cast<dx::FrameUpload*>(context)->finish(true); }, &upload);
	// Only the upper-left source region is red. The shader evaluates
	// pow(0.25*2.0, 1/2.2) before RGBA8 quantization.
	constexpr int ExpectedRed = 186;
	if (!submitted || std::abs(static_cast<int>(pixel[0]) - ExpectedRed) > 1 || pixel[1] || pixel[2] || pixel[3] != 255) {
		throw std::runtime_error("HDR scene tone map readback disagreed with source orientation or color: " +
			std::to_string(pixel[0]) + "," + std::to_string(pixel[1]) + "," + std::to_string(pixel[2]) +
			"," + std::to_string(pixel[3]));
	}
	// Cancel an open composition, then reuse the same resource. No recorded
	// barrier from the dropped frame may affect the next submission.
	if (!chain.beginFrame(frame)) {
		throw std::runtime_error("Failed to acquire the D3D12 discard fixture");
	}
	composition.begin(frame.commands);
	chain.discardFrame();
	composition.abandon();

	if (!chain.beginFrame(frame)) {
		throw std::runtime_error("Failed to acquire the D3D12 composition fixture");
	}
	upload.begin(frame.slot);
	descriptors.begin(frame.slot);
	composition.begin(frame.commands);
	const auto target = composition.writable(frame.commands);
	compositionPass.draw(frame.commands, descriptors, upload, target, {input.image, input.view}, &constants);
	constexpr std::array<std::uint8_t, 4> Green{0, 255, 0, 128};
	const dx::SolidDraw::Vertex triangle[] = {{0, 0, Green}, {16, 0, Green}, {0, 12, Green}};
	overlay.triangles({frame.commands, target.image, target.color, frame.slot, target.width, target.height},
		upload, triangle, 3, {0, 0, 16, 12});
	const auto displaySource = composition.end(frame.commands);
	const std::array<float, 4> gammaData{2, 0, 0, 0};
	gammaPass.draw(frame.commands, descriptors, upload, {frame.color, frame.rtv, frame.width, frame.height},
		displaySource, gammaData.data());
	descriptors.seal();
	const auto compositeSubmitted = chain.submitFrame(1, &pixel,
		[](void* context) noexcept { static_cast<dx::FrameUpload*>(context)->finish(true); }, &upload);
	// Blend 50% green over the SDR scene before gamma. Applying gamma before
	// UI would instead leave the green near 128 and the red near 109.
	if (!compositeSubmitted || std::abs(static_cast<int>(pixel[0]) - 154) > 2 ||
		std::abs(static_cast<int>(pixel[1]) - 181) > 2 || pixel[2] || pixel[3] != 255) {
		throw std::runtime_error("D3D12 whole-frame gamma or overlay blend readback failed: " +
			std::to_string(pixel[0]) + "," + std::to_string(pixel[1]) + "," + std::to_string(pixel[2]) +
			"," + std::to_string(pixel[3]));
	}

	if (embedded) {
		// Exercise independent G-buffer read and composite write, then
		// restore the scene for forward work. No claim of a light shader.
		{
			const auto shader = dx::embeddedStockShader(dx::StockShader::SceneCopy);
			dx::FullscreenPass lightingCopy(device.gpu.Get(), dx::SceneTargets::colorFormat(dx::SceneTargets::Color::Scene),
				0, shader.vertex, shader.pixel);
			if (!chain.beginFrame(frame)) {
				throw std::runtime_error("Failed to acquire D3D12 deferred fixture");
			}
			upload.begin(frame.slot);
			descriptors.begin(frame.slot);
			scene.beginGeometry(frame.commands, true);
			scene.beginDeferredGeometry(frame.commands, true);
			const auto gbuffer = scene.deferredGeometryViews(frame.commands);
			constexpr float green[4]{0, 0.25f, 0, 1};
			frame.commands->ClearRenderTargetView(gbuffer.colors[1], green, 0, nullptr);
			const auto lighting = scene.beginDeferredLighting(frame.commands);
			lightingCopy.draw(frame.commands, descriptors, upload,
				{lighting.composite, lighting.output, lighting.width, lighting.height},
				{lighting.colors[1].image, lighting.colors[1].view});
			scene.finishDeferredLighting(frame.commands);
			if (!scene.sceneGeometryViews(frame.commands).depth.ptr) {
				throw std::runtime_error("D3D12 deferred resolve did not restore the scene depth");
			}
			scene.endGeometry(frame.commands);
			const auto resolved = scene.sampledColor(dx::SceneTargets::Color::Scene);
			pass.draw(frame.commands, descriptors, upload, {frame.color, frame.rtv, frame.width, frame.height},
				{resolved.image, resolved.view}, &constants);
			descriptors.seal();
			const auto drawn = chain.submitFrame(1, &pixel,
				[](void* context) noexcept { static_cast<dx::FrameUpload*>(context)->finish(true); }, &upload);
			if (!drawn || pixel[0] || std::abs(static_cast<int>(pixel[1]) - ExpectedRed) > 1 ||
				pixel[2] || pixel[3] != 255) {
				throw std::runtime_error("D3D12 deferred resolve did not return the composite color");
			}
		}

		// A later lens refresh must not replace the ordinary distortion input.
		// Sample the generated smallest lens mip instead of just checking SRV flags.
		for (const bool readLens : {false, true}) {
			if (!chain.beginFrame(frame)) {
				throw std::runtime_error("Failed to acquire the D3D12 snapshot fixture");
			}
			upload.begin(frame.slot);
			descriptors.begin(frame.slot);
			scene.beginGeometry(frame.commands, true);
			if (scene.sampledLensSnapshot(frame.commands)) {
				throw std::runtime_error("D3D12 lens snapshot leaked between scene recordings");
			}
			const auto color = scene.sceneGeometryViews(frame.commands).color;
			constexpr std::array<float, 4> Red{0.25f, 0, 0, 1};
			constexpr std::array<float, 4> Blue{0, 0, 0.25f, 1};
			frame.commands->ClearRenderTargetView(color, Red.data(), 0, nullptr);
			scene.captureEffectSnapshot(frame.commands, descriptors, upload, true, false);
			frame.commands->ClearRenderTargetView(color, Blue.data(), 0, nullptr);
			scene.captureEffectSnapshot(frame.commands, descriptors, upload, true, true);
			const auto ordinary = scene.sampledEffectSnapshot(frame.commands);
			const auto lens = scene.sampledLensSnapshot(frame.commands);
			if (!ordinary || !lens || ordinary->image == lens->image || lens->view.Texture2D.MipLevels != 4) {
				throw std::runtime_error("D3D12 ordinary and mipmapped lens snapshots are not independent");
			}
			auto source = readLens ? *lens : *ordinary;
			if (readLens) {
				source.view.Texture2D.MostDetailedMip = source.view.Texture2D.MipLevels - 1;
				source.view.Texture2D.MipLevels = 1;
			}
			pass.draw(frame.commands, descriptors, upload, {frame.color, frame.rtv, frame.width, frame.height},
				{source.image, source.view}, &constants);
			scene.endGeometry(frame.commands);
			descriptors.seal();
			const auto snapshotSubmitted = chain.submitFrame(1, &pixel,
				[](void* context) noexcept { static_cast<dx::FrameUpload*>(context)->finish(true); }, &upload);
			if (!snapshotSubmitted || std::abs(static_cast<int>(pixel[readLens ? 2 : 0]) - ExpectedRed) > 1 ||
				pixel[readLens ? 0 : 2] || pixel[1] || pixel[3] != 255) {
				throw std::runtime_error("D3D12 snapshot refresh or generated lens mip returned the wrong color");
			}
		}
	}
	chain.finish();
}
