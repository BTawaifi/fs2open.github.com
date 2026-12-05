#include "graphics/directx12/desktop_requirements.h"
#include "graphics/directx12/scene_extent.h"

using graphics::directx12::compatibleFixedSceneAspect;
using graphics::directx12::desktopResolutionDecision;
using Decision = graphics::directx12::DesktopResolutionDecision;

// Explicit distinct dimensions are deliberate world scaling, not a request
// to silently render at drawable size. Matching aspect alone is insufficient
// if the platform is not a regular resizable, constrained window.
static_assert(desktopResolutionDecision(1920, 1080, 1920, 1080, true, true, false) == Decision::Compatible);
static_assert(desktopResolutionDecision(1920, 1080, 1920, 1080, true, true, true) == Decision::Compatible);
static_assert(desktopResolutionDecision(1280, 720, 1920, 1080, true, true, false) == Decision::FixedWindowWorld);
static_assert(desktopResolutionDecision(1280, 720, 1920, 1080, true, true, true) == Decision::FixedWindowWorld);
static_assert(desktopResolutionDecision(1280, 720, 1920, 1080, true, false, false) == Decision::IndependentWorldSize);
static_assert(desktopResolutionDecision(1280, 720, 1920, 1200, true, true, false) == Decision::IndependentWorldSize);
static_assert(desktopResolutionDecision(1920, 1080, 1280, 720, true, true, false) == Decision::IndependentWorldSize);
static_assert(desktopResolutionDecision(1280, 720, 1920, 1080, false, false, false) == Decision::Compatible);
static_assert(desktopResolutionDecision(1280, 720, 1280, 721, false, true, true) == Decision::IndependentHudSize);
static_assert(desktopResolutionDecision(1920, 1080, 1280, 720, false, true, true) == Decision::Compatible);
static_assert(desktopResolutionDecision(-1, 1080, 1280, 720, false, true, false) == Decision::InvalidExtent);

// Window-manager integer rounding is tolerated by a pixel, not stretched
// across a different aspect ratio.
static_assert(compatibleFixedSceneAspect({320, 180}, {640, 360}));
static_assert(compatibleFixedSceneAspect({320, 180}, {962, 541}));
static_assert(!compatibleFixedSceneAspect({320, 180}, {960, 544}));
static_assert(!compatibleFixedSceneAspect({320, 180}, {0, 540}));

constexpr graphics::directx12::LogicalSceneClip clip{40, 25, 80, 50, 160, 100};
constexpr auto worldRect = graphics::directx12::mapSceneClip(clip, {160, 100});
constexpr auto outputRect = graphics::directx12::mapSceneClip(clip, {480, 300});
static_assert(worldRect.left == 40 && worldRect.top == 25 && worldRect.right == 120 && worldRect.bottom == 75);
static_assert(outputRect.left == 120 && outputRect.top == 75 && outputRect.right == 360 && outputRect.bottom == 225);

static_assert(graphics::directx12::fixedWorldHudPixelRatio({160, 100}, {320, 200}) == 2);
static_assert(graphics::directx12::fixedWorldHudPixelRatio({160, 100}, {480, 300}) == 3);
static_assert(graphics::directx12::fixedWorldHudPixelRatio({160, 100}, {80, 50}) == 1);
static_assert(graphics::directx12::fixedWorldHudPixelRatio({160, 100}, {480, 303}) == 1);

int main() {}
