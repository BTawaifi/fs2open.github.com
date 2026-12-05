#pragma once

#include "frame_descriptors.h"
#include "frame_upload.h"
#include "temporal_motion.h"

namespace graphics::directx12 {

// Computes matched motion/depth for FSR from *resolved* physical object motion
// and scene depth. Object motion RGB is previous-current unjittered UV, then
// inverse positive view depth. Clear its R channel to 1000 for untouched pixels.
// The caller owns transitions (inputs NON_PIXEL_SHADER_RESOURCE, outputs
// UNORDERED_ACCESS), downstream barriers and descriptor/pipeline rebind.
class TemporalMotionResolve {
public:
	struct Images {
		ID3D12Resource* worldDepth = nullptr; // R24G8_TYPELESS, R32_TYPELESS or R32_FLOAT.
		ID3D12Resource* geometryMotion = nullptr; // R16G16B16A16_FLOAT.
		ID3D12Resource* motionOutput = nullptr; // R16G16_FLOAT UAV.
		ID3D12Resource* depthOutput = nullptr; // R32_FLOAT UAV.
	};

	TemporalMotionResolve(ID3D12Device* device, D3D12_SHADER_BYTECODE auditedComputeShader);
	void record(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
		FrameUpload& upload, const Images& images, const TemporalMotionConstants& constants) const;

private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> _root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pipeline;
};

} // namespace graphics::directx12
