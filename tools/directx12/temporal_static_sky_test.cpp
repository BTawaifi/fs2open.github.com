#include "graphics/directx12/temporal_motion.h"

#include <cassert>
#include <cmath>
#include <limits>

using namespace graphics::directx12;

namespace {
// Near/far = 1/100, D3D [0,W] Z, horizontal projection scale 1.
TemporalMatrix viewProjection(float yaw, float translateX)
{
	const float c = std::cos(yaw), s = std::sin(yaw);
	constexpr float f = 100.0f / 99.0f;
	return {c, 0, f * s, s,
		0, 1, 0, 0,
		s, 0, -f * c, -c,
		translateX, 0, -f, 0};
}

TemporalMotionHistory::Camera camera(float yaw, float translateX)
{
	TemporalMotionHistory::Camera v{};
	v.viewProjection = viewProjection(yaw, translateX);
	v.skyViewProjection = viewProjection(yaw, 0);
	v.viewport = {0, 0, 1, 1};
	v.worldNear = v.cockpitNear = 1;
	v.farPlane = 100;
	return v;
}

bool near(float actual, float expected) { return std::abs(actual - expected) < 0.00003f; }
} // namespace

int main()
{
	TemporalMotionHistory history;
	constexpr std::array<float, 2> center{0.5f, 0.5f};
	constexpr std::array<float, 3> untracked{1000, 0, 0};
	constexpr float finiteDepth = 100.0f * (1.0f - 1.0f / 4.0f) / 99.0f;
	assert(history.begin(camera(0, -2)));
	history.finish(true);
	assert(history.begin(camera(0, 0)));
	const auto pureTranslation = history.constants();
	assert(pureTranslation.jitter[2] == 1.0f);
	assert(near(temporalMotionSample(pureTranslation, center, 1, untracked).motion[0], 0));
	assert(near(temporalMotionSample(pureTranslation, center, finiteDepth, untracked).motion[0], -0.25f));
	assert(near(temporalMotionSample(pureTranslation, center, 1, {0.3f, -0.4f, 0.1f}).motion[0], 0.3f));
	assert(!near(temporalMotionSample(pureTranslation, center, std::numeric_limits<float>::quiet_NaN(), untracked)
		.motion[0], 0)); // Invalid depth must not be mistaken for the exact sky clear.
	history.finish(false);

	assert(history.begin(camera(0.2f, -37)));
	history.finish(true);
	assert(history.begin(camera(0, 9)));
	const auto rotatedSky = temporalMotionSample(history.constants(), center, 1, untracked);
	assert(near(rotatedSky.motion[0], -0.5f * std::tan(0.2f)) && near(rotatedSky.motion[1], 0));
	history.finish(false);
	assert(history.begin(camera(0, 9)));
	assert(history.constants().jitter[2] == 0 && history.constants().depth[3] == 0);
	history.finish(true);
	auto invalidSky = camera(0, 0);
	invalidSky.skyViewProjection = TemporalMatrix{};
	assert(!history.begin(invalidSky));
}
