#include "private_compute_pack.h"

#ifdef FSO_D3D12_PRIVATE_COMPUTE_SHADERS
#include "d3d12-private-compute.h"
#endif

namespace graphics::directx12 {

D3D12_SHADER_BYTECODE embeddedPrivateCompute(PrivateComputeShader shader) noexcept
{
#ifdef FSO_D3D12_PRIVATE_COMPUTE_SHADERS
	using namespace private_compute_data;
	switch (shader) {
	case PrivateComputeShader::MotionDepthResolve:
		return {temporal_motion_resolve, sizeof(temporal_motion_resolve)};
	case PrivateComputeShader::DirectionalRayVisibility:
		return {raytracing_visibility, sizeof(raytracing_visibility)};
	case PrivateComputeShader::PointRayVisibility:
		return {raytracing_point_visibility, sizeof(raytracing_point_visibility)};
	case PrivateComputeShader::AmbientRayOcclusion:
		return {raytracing_ambient_occlusion, sizeof(raytracing_ambient_occlusion)};
	}
#else
	(void)shader;
#endif
	return {};
}

}
