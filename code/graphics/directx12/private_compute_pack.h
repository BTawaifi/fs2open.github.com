#pragma once

#include "device.h"

namespace graphics::directx12 {
enum class PrivateComputeShader { MotionDepthResolve, DirectionalRayVisibility, PointRayVisibility, AmbientRayOcclusion };

// Returns empty when the opt-in build-time audit/package is not configured.
D3D12_SHADER_BYTECODE embeddedPrivateCompute(PrivateComputeShader shader) noexcept;
}
