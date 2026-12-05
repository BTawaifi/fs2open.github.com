#pragma once

#include "engine_frame_bridge.h"
#include "native_openxr_scene_actor.h"

namespace graphics::directx12 {

// Gated bridge for a game-owned, already prepared render packet. The
// implementation binds the provided external eye scene/list before any stock
// draw callback. Draw only: don't call game_frame/game_do_full_frame nor
// replay legacy camera/HUD/script/network/time setup on either eye.
class PreparedOpenXRGameDraw {
public:
	virtual ~PreparedOpenXRGameDraw() = default;

	class EyeBinding {
	public:
		virtual ~EyeBinding() = default;
	};

	// Null means that the graphics dispatcher cannot safely target this eye.
	// Release the binding on exit so local screen and graphics state do not leak.
	// Null composition means the world scene is active. Otherwise this is
	// a HUD-only draw into the supplied FP16 composition.
	virtual std::unique_ptr<EyeBinding> bindExternalEye(const OpenXREyeSceneDraw::Context&,
		CompositionTarget* composition) const = 0;
	virtual bool drawPreparedWorld(const OpenXREyeSceneDraw::Context&) const = 0;
	// Reproject one prepared HUD panel for both eyes, not HUD gauge updates,
	// scripting or panel production. Retain GPU resources in context.upload
	// before referencing them on the command list; callback pointers are CPU-only.
	virtual bool drawPreparedHud(const OpenXREyeSceneDraw::Context&, CompositionTarget&) const = 0;
};

class NativeOpenXRStockDraw final : public OpenXREyeSceneDraw {
public:
	struct Packet {
		const PreparedOpenXRGameDraw& draws;
		// No tone means drawPreparedWorld provided display-ready sRGB. If set,
		// source is linear radiance and this adapter applies stock SDR tone map.
		std::optional<EngineFrameBridge::ToneMapping> tone;
	};

	explicit NativeOpenXRStockDraw(const NativeOpenXRBinding& binding);

	// Call once after the game tick. World/cockpit packet and HUD must be
	// prepared before this call and remain fixed through both eye callbacks.
	// The same packet is unbound even if XR omits/discards the frame.
	NativeOpenXRSession::FrameResult renderFrame(NativeOpenXRSession& session, const Packet& packet,
		XrDuration imageWaitBudget) noexcept;

	bool drawWorld(const Context& context) override;
	bool composeWorld(const Context& context, const SceneTargets::SampledColor& source,
		const FullscreenPass::Target& target) override;
	bool drawOverlays(const Context& context, CompositionTarget& composition) override;

private:
	enum class Phase { World, Composition, Overlay };
	bool expected(const Context& context, Phase phase) const noexcept;
	std::unique_ptr<FullscreenPass> _copy, _tone;
	const Packet* _packet = nullptr;
	Phase _phase = Phase::World;
	UINT _eye = 0;
	XrTime _displayTime = 0;
};

} // namespace graphics::directx12
