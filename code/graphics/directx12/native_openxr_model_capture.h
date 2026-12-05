#pragma once

#include "native_openxr_prepared_draw.h"

class model_draw_list;

namespace graphics::directx12 {

struct OpenXRStaticPreviewView {
	vec3d basePosition;
	matrix baseOrientation;
	// If set, the stock queued materials must already be linear HDR scene
	// materials and the packet tone profile must be a supported SDR mapping.
	std::optional<EngineFrameBridge::ToneMapping> tone;
	// Optional already rendered, resident HUD panel. No HUD calls here.
	std::optional<NativeOpenXRPreparedPacket::Primitive> retainedHud;
	matrix4 hudProjection;
	std::shared_ptr<const NativeOpenXRTitlePanel> desktopTitle{};
};

// Private fixture seam. Prepare a stock static POF draw list once via
// model_render_queue + init_render (unlit, unbatched, no shadows/fog/effects).
// Call immediately, before another uniform allocation, flip or list reset.
// The immutable result owns material/constant copies; its borrowed engine
// geometry handles/metadata must stay live through synchronous XR submission.
std::unique_ptr<NativeOpenXRPreparedPacket> captureNativeOpenXRStaticPreview(
	NativeOpenXRPreparedRenderer& renderer, model_draw_list& prepared, OpenXRStaticPreviewView view);

} // namespace graphics::directx12
