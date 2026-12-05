#include "temporal_motion_resolve.h"

#include <algorithm>
#include <cmath>

namespace graphics::directx12 {
namespace {

DXGI_FORMAT depthView(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
	default: return DXGI_FORMAT_UNKNOWN;
	}
}

template <typename Values>
bool finite(const Values& values)
{
	return std::all_of(values.begin(), values.end(), [](float v) { return std::isfinite(v); });
}

bool sameDevice(ID3D12Device* device, ID3D12DeviceChild* child)
{
	Microsoft::WRL::ComPtr<ID3D12Device> owner;
	return SUCCEEDED(child->GetDevice(IID_PPV_ARGS(owner.GetAddressOf()))) && owner.Get() == device;
}

void requireTypedStore(ID3D12Device* device, DXGI_FORMAT format)
{
	D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format, {}, {}};
	check(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)),
		"Query native motion resolve format support");
	if (!(support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) ||
		!(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
		throw std::runtime_error("Native motion resolve lacks typed UAV store support");
	}
}

} // namespace

TemporalMotionResolve::TemporalMotionResolve(ID3D12Device* device, D3D12_SHADER_BYTECODE bytecode)
	: _device(device)
{
	if (!device || !bytecode.pShaderBytecode || !bytecode.BytecodeLength) {
		throw std::invalid_argument("Missing native motion resolve device or shader");
	}
	requireTypedStore(device, DXGI_FORMAT_R16G16_FLOAT);
	requireTypedStore(device, DXGI_FORMAT_R32_FLOAT);
	const D3D12_DESCRIPTOR_RANGE ranges[] = {
		{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0},
		{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 2}
	};
	D3D12_ROOT_PARAMETER parameters[2]{};
	parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[0].DescriptorTable = {2, ranges};
	parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	parameters[1].Descriptor = {0, 0};
	parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	D3D12_ROOT_SIGNATURE_DESC root{2, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
	Microsoft::WRL::ComPtr<ID3DBlob> serialized;
	check(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1,
		serialized.GetAddressOf(), nullptr), "Serialize native motion resolve root signature");
	check(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
		IID_PPV_ARGS(_root.GetAddressOf())), "Create native motion resolve root signature");
	D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
	pipeline.pRootSignature = _root.Get();
	pipeline.CS = bytecode;
	check(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(_pipeline.GetAddressOf())),
		"Create native motion resolve compute pipeline");
}

void TemporalMotionResolve::record(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors,
	FrameUpload& upload, const Images& images, const TemporalMotionConstants& constants) const
{
	if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !sameDevice(_device.Get(), list) ||
		!finite(constants.currentToPreviousClip) || !finite(constants.viewport) ||
		!finite(constants.depth) || !finite(constants.jitter) ||
		constants.viewport[2] <= 0 || constants.viewport[3] <= 0 || constants.depth[1] <= 0 ||
		constants.depth[0] < constants.depth[1] || constants.depth[2] <= constants.depth[0]) {
		throw std::invalid_argument("Invalid native motion resolve commands/constants");
	}
	ID3D12Resource* resources[] = {images.worldDepth, images.geometryMotion, images.motionOutput, images.depthOutput};
	D3D12_RESOURCE_DESC info[4]{};
	for (unsigned i = 0; i < 4; ++i) {
		if (!resources[i] || std::find(resources, resources + i, resources[i]) != resources + i ||
			!sameDevice(_device.Get(), resources[i])) {
			throw std::invalid_argument("Missing, aliased or foreign native motion resolve image");
		}
		info[i] = resources[i]->GetDesc();
		if (info[i].Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || info[i].DepthOrArraySize != 1 ||
			info[i].MipLevels != 1 || info[i].SampleDesc.Count != 1 ||
			info[i].Width != info[0].Width || info[i].Height != info[0].Height ||
			(i < 2 && (info[i].Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) ||
			(i >= 2 && !(info[i].Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
			throw std::invalid_argument("Incompatible native motion resolve extent, shape or resource flags");
		}
	}
	const auto worldView = depthView(info[0].Format);
	if (worldView == DXGI_FORMAT_UNKNOWN || info[1].Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
		info[2].Format != DXGI_FORMAT_R16G16_FLOAT || info[3].Format != DXGI_FORMAT_R32_FLOAT) {
		throw std::invalid_argument("Incompatible native motion resolve image formats");
	}
	const auto cb = upload.uploadConstants(&constants, sizeof(constants));
	for (auto* resource : resources) {
		upload.retain(resource);
	}
	upload.retain(_root.Get());
	upload.retain(_pipeline.Get());

	const auto slot = descriptors.allocate(4);
	const auto stride = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	for (unsigned i = 0; i < 2; ++i) {
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = i == 0 ? worldView : info[1].Format;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1;
		_device->CreateShaderResourceView(resources[i], &srv, {slot.cpu.ptr + i * stride});
	}
	for (unsigned i = 2; i < 4; ++i) {
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = info[i].Format;
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		_device->CreateUnorderedAccessView(resources[i], nullptr, &uav, {slot.cpu.ptr + i * stride});
	}
	list->SetDescriptorHeaps(1, &slot.heap);
	list->SetComputeRootSignature(_root.Get());
	list->SetPipelineState(_pipeline.Get());
	list->SetComputeRootDescriptorTable(0, slot.gpu);
	list->SetComputeRootConstantBufferView(1, cb.gpu);
	list->Dispatch(static_cast<UINT>((info[0].Width + 7) / 8), (info[0].Height + 7) / 8, 1);
}

} // namespace graphics::directx12
