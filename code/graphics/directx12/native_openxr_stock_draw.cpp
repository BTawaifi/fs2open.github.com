#include "native_openxr_stock_draw.h"

#include "lighting/lighting_profiles.h"
#include "shader_pack.h"

#include <algorithm>
#include <cmath>

namespace graphics::directx12 {
namespace {

std::unique_ptr<FullscreenPass> pass(ID3D12Device& device, StockShader kind, UINT constantBytes)
{
	const auto shader = embeddedStockShader(kind);
	if (!shader) {
		throw std::runtime_error("OpenXR stock scene composition requires embedded copy and tone shaders");
	}
	return std::make_unique<FullscreenPass>(&device, CompositionTarget::Format, constantBytes, shader.vertex,
		shader.pixel);
}

bool validSdr(const EngineFrameBridge::ToneMapping& tone) noexcept
{
	using Mode = lighting_profiles::TonemapperAlgorithm;
	const std::array<float, 10> floats{tone.exposure, tone.x0, tone.y0, tone.x1, tone.toeB, tone.toeLnA,
		tone.shoulderB, tone.shoulderLnA, tone.shoulderOffsetX, tone.shoulderOffsetY};
	return tone.mode >= static_cast<int>(Mode::Linear) && tone.mode <= static_cast<int>(Mode::PPC_RGB) &&
		tone.hdrPaperwhite == 0 && tone.hdrPeak == 0 && tone.exposure >= 0 &&
		std::all_of(floats.begin(), floats.end(), [](float value) { return std::isfinite(value); });
}

} // namespace

NativeOpenXRStockDraw::NativeOpenXRStockDraw(const NativeOpenXRBinding& binding)
	: _copy(pass(binding.device(), StockShader::SceneCopy, 0)),
	  _tone(pass(binding.device(), StockShader::ToneMap, sizeof(EngineFrameBridge::ToneMapping)))
{
}

NativeOpenXRSession::FrameResult NativeOpenXRStockDraw::renderFrame(NativeOpenXRSession& session, const Packet& packet,
	XrDuration imageWaitBudget) noexcept
{
	if (_packet || !session.usesDrawOwner(static_cast<const OpenXREyeSceneDraw*>(this)) ||
		(packet.tone && !validSdr(*packet.tone))) {
		return {XR_ERROR_VALIDATION_FAILURE, false};
	}
	_packet = &packet;
	_eye = 0;
	_phase = Phase::World;
	_displayTime = 0;
	const auto result = session.frame(imageWaitBudget);
	_packet = nullptr;
	return result;
}

bool NativeOpenXRStockDraw::expected(const Context& context, Phase phase) const noexcept
{
	return _packet && _eye < 2 && context.pass.eyeIndex == _eye && _phase == phase &&
		((_eye == 0 && phase == Phase::World) || context.pass.displayTime == _displayTime);
}

bool NativeOpenXRStockDraw::drawWorld(const Context& context)
{
	if (!expected(context, Phase::World)) {
		return false;
	}
	if (_eye == 0) {
		_displayTime = context.pass.displayTime;
	}
	auto binding = _packet->draws.bindExternalEye(context, nullptr);
	if (!binding || !_packet->draws.drawPreparedWorld(context)) {
		return false;
	}
	_phase = Phase::Composition;
	return true;
}

bool NativeOpenXRStockDraw::composeWorld(const Context& context, const SceneTargets::SampledColor& source,
	const FullscreenPass::Target& target)
{
	if (!expected(context, Phase::Composition)) {
		return false;
	}
	const FullscreenPass::Source input{source.image, source.view};
	if (const auto& tone = _packet->tone) {
		_tone->draw(&context.pass.commands, context.descriptors, context.upload, target, input, &*tone);
	} else {
		_copy->draw(&context.pass.commands, context.descriptors, context.upload, target, input);
	}
	_phase = Phase::Overlay;
	return true;
}

bool NativeOpenXRStockDraw::drawOverlays(const Context& context, CompositionTarget& composition)
{
	if (!expected(context, Phase::Overlay)) {
		return false;
	}
	auto binding = _packet->draws.bindExternalEye(context, &composition);
	if (!binding || !_packet->draws.drawPreparedHud(context, composition)) {
		return false;
	}
	++_eye;
	_phase = Phase::World;
	return true;
}

} // namespace graphics::directx12
