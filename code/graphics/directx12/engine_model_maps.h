#pragma once
#include "bmpman/bmpman.h"
#include "engine_bitmaps.h"
#include "forward_model.h"
#include "graphics/material.h"
#include "graphics/util/uniform_structs.h"
#include <cstring>

namespace graphics::directx12 {
inline ForwardModel::Maps resolveStockModelMaps(EngineBitmaps& bitmaps, const model_material& model,
	const SwapChain::Recording& recording, FrameUpload& upload, const FrameUpload::Slice& constants)
{
	using Data = graphics::model_uniform_data;
	const auto sample = [&](int handle, std::size_t offset) -> const TextureUpload* {
		if (handle < 0) {
			return nullptr;
		}
		std::int32_t packed;
		std::memcpy(&packed, constants.cpu + offset, sizeof(packed));
		if (!bm_is_valid(handle) || packed != bm_get_array_index(handle)) {
			throw std::logic_error("Native model bitmap disagrees with the stock uniform array slice");
		}
		const auto& texture = bitmaps.resolve(handle, false, recording, upload);
		if (texture.layerCount() != 1) {
			throw std::logic_error("Native model texture must resolve to the selected single layer");
		}
		constexpr std::int32_t nativeLayer = 0;
		std::memcpy(constants.cpu + offset, &nativeLayer, sizeof(nativeLayer));
		return &texture;
	};
	return {sample(model.get_texture_map(TM_BASE_TYPE), offsetof(Data, sBasemapIndex)),
		sample(model.get_texture_map(TM_GLOW_TYPE), offsetof(Data, sGlowmapIndex)),
		sample(model.get_specular_map(), offsetof(Data, sSpecmapIndex)),
		sample(model.get_texture_map(TM_NORMAL_TYPE), offsetof(Data, sNormalmapIndex)),
		sample(model.get_texture_map(TM_AMBIENT_TYPE), offsetof(Data, sAmbientmapIndex)),
		sample(model.get_texture_map(TM_MISC_TYPE), offsetof(Data, sMiscmapIndex))};
}
}
