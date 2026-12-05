#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace graphics::directx12 {

struct SceneExtent {
	std::uint32_t width, height;
};

struct SceneRenderScale {
	std::uint32_t numerator = 1, denominator = 1;
};

constexpr bool validSceneScale(SceneRenderScale scale) noexcept
{
	return scale.numerator > 0 && scale.denominator > 0 && scale.numerator <= scale.denominator;
}

// Window-system rounding can move one coordinate by a physical pixel even
// when the exact aspect ratio is constrained. No larger stretch is accepted.
constexpr bool compatibleFixedSceneAspect(SceneExtent world, SceneExtent output) noexcept
{
	if (!world.width || !world.height || !output.width || !output.height) {
		return false;
	}
	const auto x = std::uint64_t{output.width} * world.height;
	const auto y = std::uint64_t{output.height} * world.width;
	return (x >= y ? x - y : y - x) <= std::max(world.width, world.height);
}

// Normalized stock composition scales from a valid world/drawable pair.
constexpr float fixedWorldHudPixelRatio(SceneExtent world, SceneExtent drawable) noexcept
{
	return compatibleFixedSceneAspect(world, drawable)
		? std::max(1.0f, static_cast<float>(drawable.width) / static_cast<float>(world.width))
		: 1.0f;
}

// A strict experimental policy. Never silently stretch the camera or fall
// back to the desktop size on an incompatible/odd resize. For resolutions
// with no exact requested ratio the owner must choose another scale.
// uint32_t input products fit in uint64_t.
constexpr std::optional<SceneExtent> chooseSceneExtent(SceneExtent output, SceneRenderScale scale) noexcept
{
	if (!output.width || !output.height || !validSceneScale(scale)) {
		return std::nullopt;
	}
	const auto width = std::uint64_t{output.width} * scale.numerator;
	const auto height = std::uint64_t{output.height} * scale.numerator;
	if (width % scale.denominator || height % scale.denominator) {
		return std::nullopt;
	}
	return SceneExtent{static_cast<std::uint32_t>(width / scale.denominator),
		static_cast<std::uint32_t>(height / scale.denominator)};
}

// Captured when the engine requests the clear, not when it later selects
// world versus composition. Conservative floor/ceil preserves clipped edges.
struct LogicalSceneClip {
	std::int64_t x, y;
	std::int32_t width, height, logicalWidth, logicalHeight;
};

struct ScenePixelClip {
	std::int64_t left, top, right, bottom;
};

constexpr ScenePixelClip mapSceneClip(LogicalSceneClip clip, SceneExtent target) noexcept
{
	if (clip.logicalWidth <= 0 || clip.logicalHeight <= 0) {
		return {0, 0, target.width, target.height};
	}
	const auto edge = [](std::int64_t pos, std::int64_t source, std::uint32_t dest, bool end) {
		const auto scaled = std::clamp(pos, std::int64_t{0}, source) * dest;
		return (scaled + (end ? source - 1 : 0)) / source;
	};
	const auto left = edge(clip.x, clip.logicalWidth, target.width, false);
	const auto top = edge(clip.y, clip.logicalHeight, target.height, false);
	if (clip.width <= 0 || clip.height <= 0) {
		return {left, top, left, top};
	}
	const auto right = std::min<std::int64_t>(clip.x, clip.logicalWidth) + clip.width;
	const auto bottom = std::min<std::int64_t>(clip.y, clip.logicalHeight) + clip.height;
	return {left, top, edge(right, clip.logicalWidth, target.width, true),
		edge(bottom, clip.logicalHeight, target.height, true)};
}

} // namespace graphics::directx12
