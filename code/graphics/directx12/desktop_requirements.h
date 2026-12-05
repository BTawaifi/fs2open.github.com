#pragma once

#include <cstdint>
#include <string>

namespace graphics::directx12 {

// Effective settings, already resolved from command-line options, saved
// preferences and the mod's defaults. Checking these doesn't alter any of them.
struct DesktopSettings {
	bool vr = false;
	bool hdr10 = false;
	bool fsr = false;
	bool supportedAntiAliasing = true;
	bool msaa = false;
	bool raytracedShadows = false;
};

enum class DesktopResolutionDecision { Compatible, FixedWindowWorld, InvalidExtent, IndependentWorldSize, IndependentHudSize };

// Evaluate resolved startup sizes, after the stock mode/window overrides.
// An implicit fullscreen drawable may differ from logical UI coordinates;
// an explicit separate world resolution must not be silently ignored.
constexpr DesktopResolutionDecision desktopResolutionDecision(
	int worldWidth, int worldHeight, int outputWidth, int outputHeight, bool explicitExtent, bool ordinaryWindow, bool nativeResHud) noexcept
{
	if (worldWidth <= 0 || worldHeight <= 0 || outputWidth <= 0 || outputHeight <= 0) {
		return DesktopResolutionDecision::InvalidExtent;
	}
	if (explicitExtent && (outputWidth != worldWidth || outputHeight != worldHeight)) {
		const auto sameAspect = std::int64_t(worldWidth) * outputHeight == std::int64_t(outputWidth) * worldHeight;
		if (!ordinaryWindow || !sameAspect || outputWidth < worldWidth || outputHeight < worldHeight) {
			return DesktopResolutionDecision::IndependentWorldSize;
		}
		return DesktopResolutionDecision::FixedWindowWorld;
	}
	// Stock's HUD option only requests an additional composition scale
	// above 1x. An equal or smaller output does not activate that feature.
	if (nativeResHud && (outputWidth > worldWidth || outputHeight > worldHeight)) {
		return DesktopResolutionDecision::IndependentHudSize;
	}
	return DesktopResolutionDecision::Compatible;
}

inline std::string desktopConfigurationError(const DesktopSettings& settings)
{
	std::string problems;
	const auto add = [&problems](bool blocked, const char* problem) {
		if (!blocked) {
			return;
		}
		if (problems.empty()) {
			problems = "Direct3D 12 cannot start with the current graphics settings:";
		}
		problems += "\n- ";
		problems += problem;
	};
	add(settings.vr, "Virtual Reality: remove -vr. DX12 currently needs a desktop window.");
	add(settings.hdr10, "HDR10: turn off HDR and remove -hdr if present.");
	add(settings.fsr, "AMD FSR: choose Off and remove -fsr if present.");
	add(!settings.supportedAntiAliasing, "Anti Aliasing: choose None or an FXAA mode.");
	add(settings.msaa, "Multisample Anti Aliasing: choose Off (or remove -msaa).");
	add(settings.raytracedShadows, "Shadow Render Method: choose Shadow Maps, or turn off shadows.");
	if (!problems.empty()) {
		problems += "\n\nYou can restart with -opengl or -vulkan (if that renderer is built) to change the saved settings.";
	}
	return problems;
}

} // namespace graphics::directx12
