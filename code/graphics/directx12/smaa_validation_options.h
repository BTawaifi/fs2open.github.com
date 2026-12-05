#pragma once

#include <array>
#include <optional>
#include <string_view>

namespace graphics::directx12 {

// Internal validation choices, not Graphics.AntiAlias options or saved values.
enum class StockSmaaPreset { Low, Medium, High, Ultra };
inline constexpr std::array StockSmaaPresets{
	StockSmaaPreset::Low, StockSmaaPreset::Medium, StockSmaaPreset::High, StockSmaaPreset::Ultra};

constexpr std::string_view stockSmaaPresetName(StockSmaaPreset preset) noexcept
{
	switch (preset) {
	case StockSmaaPreset::Low: return "low";
	case StockSmaaPreset::Medium: return "medium";
	case StockSmaaPreset::High: return "high";
	case StockSmaaPreset::Ultra: return "ultra";
	}
	return {};
}

constexpr std::optional<StockSmaaPreset> parseStockSmaaPreset(std::string_view name) noexcept
{
	for (const auto preset : StockSmaaPresets) {
		if (name == stockSmaaPresetName(preset)) {
			return preset;
		}
	}
	return std::nullopt;
}

enum class SmaaRequestError { None, PresetRequiresSmaa, RendererConflict, InvalidPreset };
struct SmaaRequest {
	std::optional<StockSmaaPreset> preset;
	SmaaRequestError error = SmaaRequestError::None;
};

constexpr SmaaRequest resolvePrivateSmaaRequest(bool enabled, bool presetFlag, std::string_view name,
	bool explicitDx12, bool conflictingRendererOrProbe) noexcept
{
	if (!enabled) {
		return {std::nullopt, presetFlag ? SmaaRequestError::PresetRequiresSmaa : SmaaRequestError::None};
	}
	if (!explicitDx12 || conflictingRendererOrProbe) {
		return {std::nullopt, SmaaRequestError::RendererConflict};
	}
	if (!presetFlag) {
		return {StockSmaaPreset::High};
	}
	const auto preset = parseStockSmaaPreset(name);
	return {preset, preset ? SmaaRequestError::None : SmaaRequestError::InvalidPreset};
}

} // namespace graphics::directx12
