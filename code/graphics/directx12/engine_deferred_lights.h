#pragma once

#include "scene_targets.h"

struct matrix4;

namespace graphics::directx12 {

class DeferredAmbientPass;
class DeferredDirectionalPass;
class DeferredPointPass;

// Private unshadowed stock scene-light adapter. Call at deferred finish with
// the live scene camera, outside of any model instance. No IBL, RTAO, fog,
// or public renderer capability is provided.
void drawStockDeferredLights(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const SceneTargets::DeferredLightingViews& target, DeferredAmbientPass& ambient, DeferredDirectionalPass& directional,
	DeferredPointPass& volume, const matrix4& view, const matrix4& projection, float nearPlane, bool openGlClipDepth);

} // namespace graphics::directx12
