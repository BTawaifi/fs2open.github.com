// Standalone CPU test; no DX12 SDK or executable required.
#include "graphics/directx12/smaa_validation_options.h"

namespace dx = graphics::directx12;

constexpr bool validatesEveryFlagCombination()
{
	using dx::SmaaRequestError;
	constexpr std::array<std::string_view, 9> names{"low", "medium", "high", "ultra", "", "LOW", "ultr", "2", " low"};
	for (unsigned flags = 0; flags < 16; ++flags) {
		const bool enabled = flags & 1, presetFlag = flags & 2, explicitlyDx12 = flags & 4, conflicting = flags & 8;
		for (std::size_t i = 0; i < names.size(); ++i) {
			const auto actual = dx::resolvePrivateSmaaRequest(enabled, presetFlag, names[i], explicitlyDx12, conflicting);
			if (!enabled || !explicitlyDx12 || conflicting || (presetFlag && i >= dx::StockSmaaPresets.size())) {
				const auto expected = !enabled ? (presetFlag ? SmaaRequestError::PresetRequiresSmaa : SmaaRequestError::None) :
					(!explicitlyDx12 || conflicting) ? SmaaRequestError::RendererConflict : SmaaRequestError::InvalidPreset;
				if (actual.preset || actual.error != expected) {
					return false;
				}
			} else {
				const auto expected = presetFlag ? dx::StockSmaaPresets[i] : dx::StockSmaaPreset::High;
				if (!actual.preset || *actual.preset != expected || actual.error != SmaaRequestError::None) {
					return false;
				}
			}
		}
	}
	for (const auto preset : dx::StockSmaaPresets) {
		if (dx::parseStockSmaaPreset(dx::stockSmaaPresetName(preset)) != preset) {
			return false;
		}
	}
	return true;
}

static_assert(validatesEveryFlagCombination());
int main() {}
