#include "shader_layout.h"

#include <limits>

namespace graphics::directx12 {
namespace {
bool isSampler(D3D12_DESCRIPTOR_RANGE_TYPE type)
{
	return type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
}
} // namespace

void requireStockShaderSupport(ID3D12Device* device)
{
	if (!device) {
		throw std::invalid_argument("D3D12 shader support check requires a device");
	}
	D3D12_FEATURE_DATA_SHADER_MODEL shader{D3D_SHADER_MODEL_6_0};
	const auto result = device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shader, sizeof(shader));
	if (FAILED(result) || shader.HighestShaderModel < D3D_SHADER_MODEL_6_0) {
		throw HResultError(DXGI_ERROR_UNSUPPORTED, "Require D3D shader model 6.0 for translated FreeSpace shaders");
	}
	D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
	check(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)),
		"Query D3D12 stock shader binding support");
	// Stock material permutations use stage-visible arrays with deliberate
	// shape-correct fallbacks. Leave tier-1 devices out until their limits are
	// explicitly validated with every shared shader family.
	if (options.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_2) {
		throw HResultError(DXGI_ERROR_UNSUPPORTED, "Require binding tier 2 for native stock shaders");
	}
}

ShaderLayout::ShaderLayout(ID3D12Device* device, const Register* ranges, std::size_t count)
{
	if (!device || (count && !ranges)) {
		throw std::invalid_argument("Missing D3D12 shader layout input");
	}
	_resourceStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	_samplerStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
	std::vector<D3D12_DESCRIPTOR_RANGE> resources, samplers;
	for (std::size_t i = 0; i < count; ++i) {
		const auto& r = ranges[i];
		if (!r.count || UINT64(r.first) + r.count > std::numeric_limits<UINT>::max() ||
			(r.type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV && r.type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV &&
			 r.type != D3D12_DESCRIPTOR_RANGE_TYPE_UAV && r.type != D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)) {
			throw std::invalid_argument("Invalid D3D12 reflected descriptor range");
		}
		for (const auto& old : _ranges) {
			if (old.shader.type == r.type && old.shader.space == r.space && r.first < old.shader.first + old.shader.count &&
				old.shader.first < r.first + r.count) {
				throw std::invalid_argument("Overlapping D3D12 shader register ranges");
			}
		}
		const bool sampler = isSampler(r.type);
		auto& running = sampler ? _samplerCount : _srvCount;
		auto& table = sampler ? samplers : resources;
		const auto capacity = sampler ? FrameDescriptors::SamplerCapacity : FrameDescriptors::Capacity;
		if (r.count > capacity - running) {
			throw std::invalid_argument("D3D12 shader layout cannot fit its frame descriptor heap");
		}
		_ranges.push_back({r, running});
		table.push_back({r.type, r.count, r.first, r.space, running});
		running += r.count;
	}
	std::array<D3D12_ROOT_PARAMETER, 2> params{};
	UINT used = 0;
	for (const auto* table : {&resources, &samplers}) {
		if (!table->empty()) {
			auto& root = params[used++];
			root.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			root.DescriptorTable = {static_cast<UINT>(table->size()), table->data()};
			root.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		}
	}
	D3D12_ROOT_SIGNATURE_DESC desc{};
	desc.NumParameters = used;
	desc.pParameters = params.data();
	desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	Microsoft::WRL::ComPtr<ID3DBlob> bytes;
	check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, bytes.GetAddressOf(), nullptr),
		"Serialize compact FreeSpace D3D12 shader layout");
	check(device->CreateRootSignature(0, bytes->GetBufferPointer(), bytes->GetBufferSize(),
		IID_PPV_ARGS(_signature.GetAddressOf())), "Create native stock D3D12 root signature");
}

ShaderLayout::Tables ShaderLayout::reserve(FrameDescriptors& frame) const
{
	const auto reservation = frame.reserve(_srvCount, _samplerCount);
	return {reservation.resources, reservation.samplers};
}

D3D12_CPU_DESCRIPTOR_HANDLE ShaderLayout::cpuSlot(const Tables& tables, D3D12_DESCRIPTOR_RANGE_TYPE type,
	UINT space, UINT reg) const
{
	for (const auto& range : _ranges) {
		if (range.shader.type == type && range.shader.space == space && reg >= range.shader.first &&
			reg - range.shader.first < range.shader.count) {
			const bool sampler = isSampler(type);
			const auto& slot = sampler ? tables.samplers : tables.resources;
			if (!slot.owner || !slot.owner->owns(slot)) {
				throw std::logic_error("D3D12 descriptor table not reserved for this layout");
			}
			auto result = slot.cpu;
			result.ptr += SIZE_T(range.offset + reg - range.shader.first) * (sampler ? _samplerStride : _resourceStride);
			return result;
		}
	}
	throw std::out_of_range("D3D12 shader register is not declared in this layout");
}

void ShaderLayout::apply(ID3D12GraphicsCommandList* list, FrameDescriptors& frame, const Tables& tables) const
{
	if (!list || (_srvCount && !frame.owns(tables.resources)) || (_samplerCount && !frame.owns(tables.samplers)) ||
		(_srvCount && _samplerCount && tables.resources.pageIndex != tables.samplers.pageIndex)) {
		throw std::invalid_argument("Unreserved D3D12 shader layout");
	}
	std::array<ID3D12DescriptorHeap*, 2> heaps{};
	UINT count = 0;
	if (_srvCount) {
		heaps[count++] = tables.resources.heap;
	}
	if (_samplerCount) {
		heaps[count++] = tables.samplers.heap;
	}
	if (count) {
		list->SetDescriptorHeaps(count, heaps.data());
	}
	list->SetGraphicsRootSignature(_signature.Get());
	UINT root = 0;
	if (_srvCount) {
		list->SetGraphicsRootDescriptorTable(root++, tables.resources.gpu);
	}
	if (_samplerCount) {
		list->SetGraphicsRootDescriptorTable(root, tables.samplers.gpu);
	}
}

} // namespace graphics::directx12
