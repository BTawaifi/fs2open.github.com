#pragma once

#include "math/vecmat.h"

#include <array>
#include <memory>
#include <string_view>

class model_draw_list;
class polymodel;
struct polymodel_instance;

namespace graphics::directx12 {

class EngineFrameBridge;

// Hidden game-owned DX12/OpenXR asset preview only. Construct after native
// game renderer startup, destroy it before that renderer. No legacy XR
// hooks, no gameplay simulation, and no desktop acquisition in this path.
class NativeOpenXRGamePreview {
public:
	explicit NativeOpenXRGamePreview(EngineFrameBridge& bridge);
	~NativeOpenXRGamePreview();
	NativeOpenXRGamePreview(const NativeOpenXRGamePreview&) = delete;
	NativeOpenXRGamePreview& operator=(const NativeOpenXRGamePreview&) = delete;

	// Snapshot the exact stock non-object/non-skybox mission clock at the
	// ordinary desktop model draw. Consumed once for the matching selection.
	void noteBriefingTextureClock(int model, int instance, int elapsedMs) noexcept;

	// Only after the ordinary desktop title glyph draw, before its Present.
	void captureBriefingTitle(int model, int instance, std::string_view text, const void* fontIdentity, unsigned logicalBandHeight) noexcept;

	// Same render thread, after normal briefing gr_flip. Borrow the loaded
	// model only within this call; synchronous packet recording retains GPU
	// resources in the native XR slot. Null ends any active preview without
	// waiting for a new frame. Only a matching, previously recorded stock
	// title strip can accompany the supported hull; no gameplay HUD.
	void renderBriefingHull(const polymodel* model, const polymodel_instance* instance, const matrix& orientation,
		bool hasReplacementTextures, std::string_view titleText) noexcept;
	void endBriefing() noexcept;

	void beginMissionFrame(const vec3d& position, const matrix& orientation, float zNear, float zFar) noexcept;
	void sealMissionCapture() noexcept;
	bool canCaptureMissionFrame() const noexcept;
	bool admitMissionProp(const polymodel& model, const polymodel_instance& instance, bool lit) const noexcept;
	// One exact insertion range for each fully desktop-visible stock prop.
	// Replay still follows the stock sorted draw order, never prop order.
	static constexpr std::size_t MaxMissionProps = 4;
	struct MissionPropRange {
		std::size_t first = 0, count = 0;
		bool lit = false;
		// Expanded prop: exact stock batch span and authored model. The
		// latter is never retained outside synchronous prepared capture.
		const polymodel* batchedModel = nullptr;
		std::size_t batchFirst = 0, batchCount = 0;
	};
	using MissionPropRanges = std::array<MissionPropRange, MaxMissionProps>;
	void captureMissionWorld(model_draw_list& world, const MissionPropRanges& ranges, std::size_t propCount) noexcept;
	bool beginMissionTimeHud() noexcept;
	void endMissionTimeHud() noexcept;
	void renderMissionFrame() noexcept;
	void endMission() noexcept;

private:
	struct State;
	std::unique_ptr<State> _state;
};

} // namespace graphics::directx12

// Owned/defined by the private DX12 game renderer startup, never populated
// for legacy OpenXR or public production renderer builds.
graphics::directx12::NativeOpenXRGamePreview* gr_private_dx12_openxr_preview() noexcept;
graphics::directx12::NativeOpenXRGamePreview* gr_private_dx12_xr_mission_preview() noexcept;
