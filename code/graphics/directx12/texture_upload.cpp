#include "texture_upload.h"

#include <cstring>
#include <limits>
#include <vector>

namespace graphics::directx12 {
namespace {

constexpr float TransparentBlack[4]{};

constexpr auto ReadState = static_cast<D3D12_RESOURCE_STATES>(
	D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

bool supported(DXGI_FORMAT f)
{
	switch (f) {
	case DXGI_FORMAT_R8_UNORM:
	case DXGI_FORMAT_R8G8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_BC1_UNORM:
	case DXGI_FORMAT_BC1_UNORM_SRGB:
	case DXGI_FORMAT_BC2_UNORM:
	case DXGI_FORMAT_BC2_UNORM_SRGB:
	case DXGI_FORMAT_BC3_UNORM:
	case DXGI_FORMAT_BC3_UNORM_SRGB:
	case DXGI_FORMAT_BC4_UNORM:
	case DXGI_FORMAT_BC5_UNORM:
	case DXGI_FORMAT_BC7_UNORM:
	case DXGI_FORMAT_BC7_UNORM_SRGB:
		return true;
	default:
		return false;
	}
}

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* image, D3D12_RESOURCE_STATES oldState,
	D3D12_RESOURCE_STATES newState)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {image, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, oldState, newState};
	list->ResourceBarrier(1, &barrier);
}

} // namespace

TextureUpload::TextureUpload(ID3D12Device* device, UINT width, UINT height, UINT16 layers, UINT16 levels, DXGI_FORMAT format,
	bool renderTarget, bool cube)
	: _device(device), _cube(cube)
{
	if (!device || !width || !height || !layers || !levels ||
		(cube && (renderTarget || layers != 6 || width != height)) ||
		(renderTarget ? (layers != 1 || levels != 1 ||
			(format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_R16G16B16A16_FLOAT &&
				format != DXGI_FORMAT_R32G32B32A32_FLOAT)) : !supported(format))) {
		throw std::invalid_argument("Unsupported or invalid D3D12 texture dimensions/format");
	}
	D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport{format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
	check(_device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &formatSupport, sizeof(formatSupport)),
		"Query D3D12 bitmap format support");
	const auto required = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE |
		(cube ? D3D12_FORMAT_SUPPORT1_TEXTURECUBE : D3D12_FORMAT_SUPPORT1_NONE) |
		(renderTarget ? D3D12_FORMAT_SUPPORT1_RENDER_TARGET : D3D12_FORMAT_SUPPORT1_NONE);
	if ((formatSupport.Support1 & required) != required) {
		throw HResultError(DXGI_ERROR_UNSUPPORTED, "Use D3D12 bitmap format as a sampled texture");
	}

	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = 1;
	heap.VisibleNodeMask = 1;
	_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	_desc.Width = width;
	_desc.Height = height;
	_desc.DepthOrArraySize = layers;
	_desc.MipLevels = levels;
	_desc.Format = format;
	_desc.SampleDesc.Count = 1;
	D3D12_CLEAR_VALUE clear{};
	if (renderTarget) {
		_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		clear.Format = format;
	}
	check(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &_desc,
		renderTarget ? ReadState : D3D12_RESOURCE_STATE_COPY_DEST, renderTarget ? &clear : nullptr,
		IID_PPV_ARGS(_texture.GetAddressOf())), "Create native D3D12 bitmap texture");
	if (renderTarget) {
		D3D12_DESCRIPTOR_HEAP_DESC rtv{};
		rtv.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		rtv.NumDescriptors = 1;
		check(_device->CreateDescriptorHeap(&rtv, IID_PPV_ARGS(_rtvHeap.GetAddressOf())), "Create D3D12 bitmap RTV heap");
		_device->CreateRenderTargetView(_texture.Get(), nullptr, _rtvHeap->GetCPUDescriptorHandleForHeapStart());
	}
}

void TextureUpload::createCubeView(D3D12_CPU_DESCRIPTOR_HANDLE destination) const
{
	if (!_cube || !destination.ptr) {
		throw std::invalid_argument("D3D12 cube sampling requires a native cube texture and SRV slot");
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = _desc.Format;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.TextureCube.MipLevels = _desc.MipLevels;
	_device->CreateShaderResourceView(_texture.Get(), &view, destination);
}

void TextureUpload::recordUpload(ID3D12GraphicsCommandList* list, FrameUpload& upload, const Source* sources, UINT count)
{
	if (_rtvHeap || !list || !sources || count != static_cast<UINT>(_desc.DepthOrArraySize) * _desc.MipLevels) {
		throw std::invalid_argument("D3D12 texture upload must provide each subresource in mip/layer order");
	}
	std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(count);
	std::vector<UINT> rows(count);
	std::vector<UINT64> rowBytes(count);
	UINT64 total = 0;
	_device->GetCopyableFootprints(&_desc, 0, count, 0, footprints.data(), rows.data(), rowBytes.data(), &total);
	if (!total || total > std::numeric_limits<SIZE_T>::max()) {
		throw std::runtime_error("Could not obtain a valid D3D12 texture copy footprint");
	}

	// Validate every row before recording a transition (or touching caller bytes).
	for (UINT i = 0; i < count; ++i) {
		const auto& s = sources[i];
		const auto& layout = footprints[i];
		if (!rows[i] || !rowBytes[i] || !s.pixels || s.rowPitch < rowBytes[i] || s.sizeBytes < rowBytes[i] ||
		    s.sizeBytes > std::numeric_limits<SIZE_T>::max() || (s.sizeBytes - rowBytes[i]) / s.rowPitch < rows[i] - 1 ||
		    layout.Offset >= total || layout.Footprint.RowPitch < rowBytes[i] ||
		    total - layout.Offset < rowBytes[i] ||
		    (total - layout.Offset - rowBytes[i]) / layout.Footprint.RowPitch < rows[i] - 1) {
			throw std::invalid_argument("D3D12 texture source does not include all required texel/block rows");
		}
	}

	if (_lastUpload && _lastUpload->state == FrameUpload::SubmissionState::Recording && !upload.owns(_lastUpload)) {
		throw std::logic_error("D3D12 texture upload is pending on another recording");
	}
	const bool wasReadable = available(upload);
	const auto ticket = upload.ticket();
	upload.retain(_texture.Get());
	const auto staging = upload.allocate(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
	for (UINT i = 0; i < count; ++i) {
		const auto* cpu = static_cast<const std::uint8_t*>(sources[i].pixels);
		auto* target = staging.cpu + static_cast<SIZE_T>(footprints[i].Offset);
		for (UINT y = 0; y < rows[i]; ++y) {
			std::memcpy(target + static_cast<UINT64>(y) * footprints[i].Footprint.RowPitch,
				cpu + static_cast<UINT64>(y) * sources[i].rowPitch, static_cast<SIZE_T>(rowBytes[i]));
		}
	}

	if (wasReadable) {
		transition(list, _texture.Get(), ReadState, D3D12_RESOURCE_STATE_COPY_DEST);
	}
	for (UINT i = 0; i < count; ++i) {
		D3D12_TEXTURE_COPY_LOCATION source{};
		source.pResource = staging.resource;
		source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		source.PlacedFootprint = footprints[i];
		source.PlacedFootprint.Offset += staging.offset;
		D3D12_TEXTURE_COPY_LOCATION destination{};
		destination.pResource = _texture.Get();
		destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		destination.SubresourceIndex = i;
		list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
	}
	transition(list, _texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, ReadState);
	_previouslySubmitted |= _lastUpload && _lastUpload->state == FrameUpload::SubmissionState::Submitted;
	_lastUpload = ticket;
}

bool TextureUpload::available(const FrameUpload& upload) const noexcept
{
	if (_lastUpload && _lastUpload->state == FrameUpload::SubmissionState::Recording) {
		return upload.owns(_lastUpload);
	}
	return _previouslySubmitted || (_lastUpload && _lastUpload->state == FrameUpload::SubmissionState::Submitted);
}

D3D12_CPU_DESCRIPTOR_HANDLE TextureUpload::beginRendering(ID3D12GraphicsCommandList* list, FrameUpload& upload)
{
	if (!_rtvHeap || !list || _rendering ||
		(_lastUpload && _lastUpload->state == FrameUpload::SubmissionState::Recording && !upload.owns(_lastUpload))) {
		throw std::logic_error("Invalid D3D12 bitmap render-target recording");
	}
	const auto initialize = !available(upload);
	const auto ticket = initialize ? upload.ticket() : nullptr;
	upload.retain(_texture.Get());
	const auto rtv = _rtvHeap->GetCPUDescriptorHandleForHeapStart();
	transition(list, _texture.Get(), ReadState, D3D12_RESOURCE_STATE_RENDER_TARGET);
	if (initialize) {
		list->ClearRenderTargetView(rtv, TransparentBlack, 0, nullptr);
		_lastUpload = ticket;
	}
	_rendering = list;
	return rtv;
}

void TextureUpload::endRendering(ID3D12GraphicsCommandList* list)
{
	if (!list || _rendering != list) {
		throw std::logic_error("D3D12 bitmap render target requires its active command list");
	}
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	transition(list, _texture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, ReadState);
	_rendering = nullptr;
}

void TextureUpload::prepareSampling(ID3D12GraphicsCommandList* list, FrameUpload& upload)
{
	if (!_rtvHeap || !list || _rendering ||
		(_lastUpload && _lastUpload->state == FrameUpload::SubmissionState::Recording && !upload.owns(_lastUpload))) {
		throw std::logic_error("Cannot sample a bound or differently recorded D3D12 bitmap render target");
	}
	upload.retain(_texture.Get());
	if (!available(upload)) {
		// A target may be sampled before its first paint. Initialize to
		// transparent black, and retry if this command list is abandoned.
		const auto ticket = upload.ticket();
		transition(list, _texture.Get(), ReadState, D3D12_RESOURCE_STATE_RENDER_TARGET);
		list->ClearRenderTargetView(_rtvHeap->GetCPUDescriptorHandleForHeapStart(), TransparentBlack, 0, nullptr);
		transition(list, _texture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, ReadState);
		_lastUpload = ticket;
	}
}

void TextureUpload::createArrayView(D3D12_CPU_DESCRIPTOR_HANDLE destination) const
{
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = _desc.Format;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture2DArray.MipLevels = _desc.MipLevels;
	view.Texture2DArray.ArraySize = _desc.DepthOrArraySize;
	_device->CreateShaderResourceView(_texture.Get(), &view, destination);
}

} // namespace graphics::directx12
