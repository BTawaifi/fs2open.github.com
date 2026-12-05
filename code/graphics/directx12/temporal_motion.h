#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>

namespace graphics::directx12 {

// Shared CPU/GPU contract for the native motion gather. Matrices are
// column-major and use +Y up, finite forward [0,1] clip depth.
using TemporalMatrix = std::array<float, 16>;
using TemporalVector = std::array<float, 4>;
struct alignas(16) TemporalMotionConstants {
	TemporalMatrix currentToPreviousClip{};
	TemporalVector viewport{}; // Offset x/y and size x/y, in full render UVs.
	TemporalVector depth{}; // World near, cockpit near, far, history valid (0/1).
	TemporalVector jitter{}; // x/y full-render UVs (right/down), z accepted sky history.
	TemporalMatrix currentToPreviousSkyClip{};
};

class TemporalMotionHistory {
public:
	struct Camera {
		TemporalMatrix viewProjection{}; // Unjittered; convert stock GL Z first.
		TemporalVector viewport{};
		float worldNear = 0, cockpitNear = 0, farPlane = 0;
		std::array<float, 2> jitterUv{};
		std::optional<TemporalMatrix> skyViewProjection; // Rotation only; same projection/clip convention.
	};

	// One history per rendered view. Call on camera/mission cuts, and on
	// resize even if the normalized viewport stayed the same.
	void reset() noexcept;
	bool begin(const Camera& camera, bool discontinuity = false) noexcept;
	void finish(bool submitted) noexcept;
	const TemporalMotionConstants& constants() const noexcept { return _constants; }
	const TemporalMatrix& objectPreviousViewProjection() const noexcept { return _objectPrevious; }
	// For geometry recorded before begin(); never exposes an unsubmitted
	// capture, or a stale camera after a skipped/discarded frame.
	const TemporalMatrix* acceptedViewProjection() const noexcept
	{
		return _valid ? &_committed.viewProjection : nullptr;
	}

private:
	Camera _committed{}, _pending{};
	TemporalMotionConstants _constants{};
	TemporalMatrix _objectPrevious{};
	bool _valid = false, _recording = false;
};

TemporalMatrix temporalD3dClipFromGl(TemporalMatrix matrix) noexcept;

// CPU-only rendered affine model poses, keyed by actual immutable geometry
// identity. The accepted map is exactly the last accepted scene's visible
// keyed draws, not a long-lived object registry.
class TemporalObjectHistory {
public:
	using Key = std::array<std::uint64_t, 24>;
	void begin();
	const TemporalMatrix* observe(const Key& key, const TemporalMatrix& pose);
	void finish(bool accepted) noexcept;
	void reset() noexcept;
	bool needsReset() const noexcept { return _missingPrior; }

private:
	std::map<Key, TemporalMatrix> _accepted, _current;
	bool _active = false, _missingPrior = false;
};

// Stock batched matrix payload uses w=0 for a rendered submodel and w=1
// for an absent/blown-off slot. It becomes 1 in the vertex transform.
// Updates the draw-private prior only if a visible accepted row exists.
bool stageAcceptedStockBatchRow(TemporalObjectHistory& history, const TemporalObjectHistory::Key& key,
	const TemporalMatrix& current, TemporalMatrix& previous, bool* usedAccepted = nullptr);

struct TemporalBatchRowDiagnostic {
	std::size_t submodelId = 0;
	TemporalMatrix sourcePrior{}, stagedPrior{};
	bool visible = false;
	bool usedAccepted = false;
};

// CPU reference for the fullscreen shader ABI. B falls back to camera motion
// when no geometry wrote its own vector (R=1000 sentinel). Geometry motion is
// previous minus current unjittered UV, and B is inverse positive view depth.
struct TemporalMotionSample {
	std::array<float, 2> motion{};
	float depth = 1;
};
TemporalMotionSample temporalMotionSample(const TemporalMotionConstants& constants,
	std::array<float, 2> sampleUv, float worldDepth, std::array<float, 3> drawnMotion) noexcept;

} // namespace graphics::directx12
