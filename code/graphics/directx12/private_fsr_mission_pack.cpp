#include "private_fsr_mission_pack.h"

#ifdef FSO_D3D12_PRIVATE_FSR_MISSION_SHADERS
#include "d3d12-private-fsr-mission.h"
#endif

namespace graphics::directx12 {

std::optional<PrivateFsrMissionShaders> embeddedPrivateFsrMission() noexcept
{
#ifdef FSO_D3D12_PRIVATE_FSR_MISSION_SHADERS
	using namespace private_fsr_mission_data;
	const auto pair = [](const auto& vs, const auto& ps) {
		return StockShaderPair{{vs, sizeof(vs)}, {ps, sizeof(ps)}};
	};
	return PrivateFsrMissionShaders{pair(ordinary_v, ordinary_f), pair(batched_v, batched_f),
		pair(hull_v, hull_f), pair(batchedHull_v, batchedHull_f), pair(deferredOrdinary_v, deferredOrdinary_f),
		pair(deferredBatched_v, deferredBatched_f), pair(particles_v, particles_f)};
#else
	return std::nullopt;
#endif
}

}
