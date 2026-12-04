#pragma once

#include "frame_descriptors.h"

namespace graphics::directx12 {

// Per-pipeline reflected descriptor set. Native register spaces retain the
// shader ABI; heap offsets are dense regardless of sparse register numbers.
class ShaderLayout {
public:
	struct Register {
		D3D12_DESCRIPTOR_RANGE_TYPE type;
		UINT space;
		UINT first;
		UINT count;
	};
	struct Tables {
		FrameDescriptors::Slot resources{}, samplers{};
	};

	ShaderLayout(ID3D12Device* device, const Register* ranges, std::size_t count);
	ShaderLayout(const ShaderLayout&) = delete;
	ShaderLayout& operator=(const ShaderLayout&) = delete;
	ID3D12RootSignature* signature() const noexcept { return _signature.Get(); }
	Tables reserve(FrameDescriptors& frame) const;
	D3D12_CPU_DESCRIPTOR_HANDLE cpuSlot(const Tables& tables, D3D12_DESCRIPTOR_RANGE_TYPE type,
		UINT space, UINT reg) const;
	// The material binder must populate every reserved descriptor, including
	// intentional shape-correct nulls, before applying these tables.
	void apply(ID3D12GraphicsCommandList* list, FrameDescriptors& frame, const Tables& tables) const;

private:
	struct DenseRange { Register shader; UINT offset; };
	Microsoft::WRL::ComPtr<ID3D12RootSignature> _signature;
	std::vector<DenseRange> _ranges;
	UINT _srvCount = 0, _samplerCount = 0;
	UINT _resourceStride = 0, _samplerStride = 0;
};

void requireStockShaderSupport(ID3D12Device* device);

} // namespace graphics::directx12
