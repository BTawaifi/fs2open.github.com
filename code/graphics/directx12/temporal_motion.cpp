#include "temporal_motion.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>

namespace graphics::directx12 {
namespace {

template <typename Values>
bool finite(const Values& values)
{
	return std::all_of(values.begin(), values.end(), [](float component) { return std::isfinite(component); });
}

bool invert(const TemporalMatrix& in, TemporalMatrix& out)
{
	double m[4][8]{};
	for (std::size_t row = 0; row < 4; ++row) {
		for (std::size_t col = 0; col < 4; ++col) {
			m[row][col] = in[col * 4 + row];
		}
		m[row][row + 4] = 1;
	}
	for (std::size_t col = 0; col < 4; ++col) {
		auto pivot = col;
		for (auto row = col + 1; row < 4; ++row) {
			if (std::abs(m[row][col]) > std::abs(m[pivot][col])) {
				pivot = row;
			}
		}
		if (m[pivot][col] == 0) {
			return false;
		}
		std::swap(m[col], m[pivot]);
		const auto divisor = m[col][col];
		for (auto& value : m[col]) {
			value /= divisor;
		}
		for (std::size_t row = 0; row < 4; ++row) {
			if (row == col) {
				continue;
			}
			const auto factor = m[row][col];
			for (std::size_t x = 0; x < 8; ++x) {
				m[row][x] -= factor * m[col][x];
			}
		}
	}
	for (std::size_t row = 0; row < 4; ++row) {
		for (std::size_t col = 0; col < 4; ++col) {
			out[col * 4 + row] = static_cast<float>(m[row][col + 4]);
		}
	}
	return finite(out);
}

TemporalVector transform(const TemporalMatrix& matrix, const TemporalVector& vector)
{
	TemporalVector result{};
	for (std::size_t row = 0; row < 4; ++row) {
		for (std::size_t col = 0; col < 4; ++col) {
			result[row] += matrix[col * 4 + row] * vector[col];
		}
	}
	return result;
}

TemporalMatrix multiply(const TemporalMatrix& left, const TemporalMatrix& right)
{
	TemporalMatrix result{};
	for (std::size_t col = 0; col < 4; ++col) {
		const auto start = col * 4;
		const auto v = transform(left, {right[start], right[start + 1], right[start + 2], right[start + 3]});
		std::copy(v.begin(), v.end(), result.begin() + start);
	}
	return result;
}

} // namespace

static_assert(sizeof(TemporalMotionConstants) == 176 && offsetof(TemporalMotionConstants, currentToPreviousSkyClip) == 112,
	"GPU constant ABI");

void TemporalMotionHistory::reset() noexcept
{
	_valid = false;
	_recording = false;
	_constants = {};
	_objectPrevious = {};
}

bool TemporalMotionHistory::begin(const Camera& camera, bool discontinuity) noexcept
{
	if (_recording) {
		return false;
	}
	TemporalMatrix inverse{}, inverseSky{};
	if (!finite(camera.viewProjection) || !finite(camera.viewport) || !finite(camera.jitterUv) ||
		!std::isfinite(camera.worldNear) || !std::isfinite(camera.cockpitNear) || !std::isfinite(camera.farPlane) ||
		camera.cockpitNear <= 0 || camera.worldNear < camera.cockpitNear || camera.farPlane <= camera.worldNear ||
		camera.viewport[0] < 0 || camera.viewport[1] < 0 || camera.viewport[2] <= 0 || camera.viewport[3] <= 0 ||
		camera.viewport[0] + camera.viewport[2] > 1.000001f || camera.viewport[1] + camera.viewport[3] > 1.000001f ||
		!invert(camera.viewProjection, inverse) ||
		(camera.skyViewProjection && (!finite(*camera.skyViewProjection) || !invert(*camera.skyViewProjection, inverseSky)))) {
		reset();
		return false;
	}
	_pending = camera;
	_recording = true;
	_valid = _valid && !discontinuity && camera.viewport == _committed.viewport &&
		camera.worldNear == _committed.worldNear && camera.cockpitNear == _committed.cockpitNear &&
		camera.farPlane == _committed.farPlane;
	_constants.currentToPreviousClip = _valid ? multiply(_committed.viewProjection, inverse) : TemporalMatrix{};
	_valid = _valid && finite(_constants.currentToPreviousClip);
	_objectPrevious = _valid ? _committed.viewProjection : camera.viewProjection;
	_constants.viewport = camera.viewport;
	_constants.depth = {camera.worldNear, camera.cockpitNear, camera.farPlane, _valid ? 1.0f : 0.0f};
	_constants.jitter = {camera.jitterUv[0], camera.jitterUv[1], 0, 0};
	_constants.currentToPreviousSkyClip = {};
	if (_valid && camera.skyViewProjection && _committed.skyViewProjection) {
		const auto relativeSky = multiply(*_committed.skyViewProjection, inverseSky);
		if (!finite(relativeSky)) {
			reset();
			return false;
		}
		_constants.currentToPreviousSkyClip = relativeSky;
		_constants.jitter[2] = 1;
	}
	return true;
}

void TemporalMotionHistory::finish(bool submitted) noexcept
{
	if (submitted && _recording) {
		_committed = _pending;
		_valid = true;
	} else {
		_valid = false;
	}
	_recording = false;
}

TemporalMatrix temporalD3dClipFromGl(TemporalMatrix matrix) noexcept
{
	for (std::size_t c = 0; c < 16; c += 4) {
		matrix[c + 2] = 0.5f * matrix[c + 2] + 0.5f * matrix[c + 3];
	}
	return matrix;
}

void TemporalObjectHistory::begin()
{
	if (_active) {
		throw std::logic_error("Cannot overlap native object motion histories");
	}
	_active = true;
	_missingPrior = false;
}

const TemporalMatrix* TemporalObjectHistory::observe(const Key& key, const TemporalMatrix& pose)
{
	if (!_active || !finite(pose) || pose[3] != 0 || pose[7] != 0 || pose[11] != 0 || pose[15] != 1) {
		throw std::logic_error("Native object motion requires an active frame and a real finite affine pose");
	}
	const auto [where, inserted] = _current.emplace(key, pose);
	if (!inserted && where->second != pose) {
		throw std::logic_error("Native object motion got multiple incompatible poses for the same immutable geometry");
	}
	const auto previous = _accepted.find(key);
	if (previous == _accepted.end()) {
		_missingPrior = true;
		return nullptr;
	}
	return &previous->second;
}

void TemporalObjectHistory::finish(bool accepted) noexcept
{
	if (accepted && _active) {
		_accepted.swap(_current);
	} else {
		_accepted.clear();
	}
	_current.clear();
	_active = _missingPrior = false;
}

void TemporalObjectHistory::reset() noexcept
{
	finish(false);
}

bool stageAcceptedStockBatchRow(TemporalObjectHistory& history, const TemporalObjectHistory::Key& key,
	const TemporalMatrix& current, TemporalMatrix& previous, bool* usedAccepted)
{
	if (usedAccepted) {
		*usedAccepted = false;
	}
	const auto stockRow = [](const TemporalMatrix& row) {
		return finite(row) && row[3] == 0 && row[7] == 0 && row[11] == 0 &&
			(row[15] == 0 || row[15] == 1);
	};
	if (!stockRow(current) || !stockRow(previous)) {
		throw std::logic_error("Native batched motion needs finite stock affine rows and exact visibility markers");
	}
	if (current[15] != 0) {
		return false; // Never keep a hidden/blown-off pose in accepted history.
	}
	auto affine = current;
	affine[15] = 1;
	if (const auto* accepted = history.observe(key, affine)) {
		previous = *accepted;
		previous[15] = 0;
		if (usedAccepted) {
			*usedAccepted = true;
		}
	}
	// For a miss the actual old stock row stays intact; the gather resets
	// history instead of inventing a previous position.
	return true;
}

TemporalMotionSample temporalMotionSample(const TemporalMotionConstants& constants,
	std::array<float, 2> sampleUv, float worldDepth, std::array<float, 3> drawnMotion) noexcept
{
	const float sceneNear = constants.depth[0], cockpitNear = constants.depth[1], farPlane = constants.depth[2];
	TemporalMotionSample result{};
	if (cockpitNear <= 0 || sceneNear < cockpitNear || farPlane <= sceneNear) {
		return result;
	}
	const double depthScale = static_cast<double>(farPlane) / (farPlane - cockpitNear);
	const bool fromGeometry = finite(drawnMotion) && std::abs(drawnMotion[0]) < 100 && drawnMotion[2] > 0;
	const float d = std::isfinite(worldDepth) ? std::clamp(worldDepth, 0.0f, 1.0f) : 1.0f;
	const double inverseDepth = fromGeometry ? drawnMotion[2] :
		(1.0 - d) / sceneNear + static_cast<double>(d) / farPlane;
	result.depth = static_cast<float>(std::clamp(depthScale * (1.0 - cockpitNear * inverseDepth), 0.0, 1.0));
	if (constants.depth[3] == 0) {
		return result; // History invalid: keep the matched depth, not stale vectors.
	}
	if (fromGeometry) {
		result.motion = {drawnMotion[0], drawnMotion[1]};
		return result;
	}
	const auto& rect = constants.viewport;
	const float ux = sampleUv[0] - constants.jitter[0];
	const float uy = sampleUv[1] - constants.jitter[1];
	const auto& reprojection = constants.jitter[2] != 0 && worldDepth == 1.0f ?
		constants.currentToPreviousSkyClip : constants.currentToPreviousClip;
	const auto previous = transform(reprojection,
		{2 * ((ux - rect[0]) / rect[2]) - 1, 1 - 2 * ((uy - rect[1]) / rect[3]), d, 1});
	if (finite(previous) && previous[3] > 0) {
		const std::array<float, 2> motion = {
			(0.5f + 0.5f * (previous[0] / previous[3])) * rect[2] + rect[0] - ux,
			(0.5f - 0.5f * (previous[1] / previous[3])) * rect[3] + rect[1] - uy
		};
		if (finite(motion)) {
			result.motion = {std::clamp(motion[0], -65504.0f, 65504.0f),
				std::clamp(motion[1], -65504.0f, 65504.0f)};
		}
	}
	return result;
}

} // namespace graphics::directx12
