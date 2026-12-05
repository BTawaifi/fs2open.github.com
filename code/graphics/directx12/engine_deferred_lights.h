#pragma once

#include "scene_targets.h"

#include <functional>

struct matrix4;
struct vec3d;
struct light;
namespace graphics { struct matrix_uniforms; }

namespace graphics::directx12 {

class DeferredAmbientPass;
struct DeferredEnvironment;
struct DeferredDirectionalShadow;
class DeferredDirectionalPass;
class DeferredPointPass;

// Synchronous hook for explicitly prepared private local-light draws.
// False leaves the existing receiver unchanged.
using PrivatePointDraw = std::function<bool(const light&, const matrix_uniforms&, const vec3d&, float)>;

// Optional private directional/local hooks replace only their own draws.
// Ambient and unselected lights retain stock handling.
bool stockDeferredHasDirectionalLight() noexcept;
bool stockDeferredHasOnlyDirectionalLights() noexcept;
void drawStockDeferredLights(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const SceneTargets::DeferredLightingViews& target, DeferredAmbientPass& ambient, DeferredDirectionalPass& directional,
	DeferredPointPass& volume, const matrix4& view, const matrix4& projection, float nearPlane, bool openGlClipDepth,
	const DeferredEnvironment* environment = nullptr, const DeferredDirectionalShadow* directionalShadow = nullptr,
	const std::function<void()>& privateDirectionalOverride = {}, const PrivatePointDraw& privatePointOverride = {},
	const SceneTargets::SampledColor* privateAmbientOcclusion = nullptr);

} // namespace graphics::directx12
