#pragma once

#include "scene_targets.h"

struct matrix4;

namespace graphics::directx12 {

class DeferredAmbientPass;
struct DeferredEnvironment;
struct DeferredDirectionalShadow;
class DeferredDirectionalPass;
class DeferredPointPass;

// Private stock scene-light adapter. Optional IBL and directional shadows
// are accepted only with the matching resources. No RTAO or local shadows.
bool stockDeferredHasDirectionalLight() noexcept;
void drawStockDeferredLights(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const SceneTargets::DeferredLightingViews& target, DeferredAmbientPass& ambient, DeferredDirectionalPass& directional,
	DeferredPointPass& volume, const matrix4& view, const matrix4& projection, float nearPlane, bool openGlClipDepth,
	const DeferredEnvironment* environment = nullptr, const DeferredDirectionalShadow* directionalShadow = nullptr);

} // namespace graphics::directx12
