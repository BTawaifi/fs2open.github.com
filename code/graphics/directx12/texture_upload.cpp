#include "texture_upload.h"
#include "fullscreen_pass.h"

#include <algorithm>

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
	D3D12_RESOURCE_STATES newState, UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
{
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition = {image, subresource, oldState, newState};
	list->ResourceBarrier(1, &barrier);
}

} // namespace

TextureUpload::TextureUpload(ID3D12Device* device, UINT width, UINT height, UINT16 layers, UINT16 levels, DXGI_FORMAT format,
	bool renderTarget, bool cube)
	: _device(device), _cube(cube)
{
	if (!device || !width || !height || !layers || !levels ||
		(cube && (layers != 6 || width != height)) ||
		(renderTarget ? ((!cube && layers != 1) ||
			(format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_R16G16B16A16_FLOAT &&
				format != DXGI_FORMAT_R32G32B32A32_FLOAT)) : !supported(format))) {
		throw std::invalid_argument("Unsupported or invalid D3D12 texture dimensions/format");
	}
	D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport{format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
	check(_device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &formatSupport, sizeof(formatSupport)),
		"Query D3D12 bitmap format support");
	const auto required = D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE |
		(cube ? D3D12_FORMAT_SUPPORT1_TEXTURECUBE : D3D12_FORMAT_SUPPORT1_NONE) |
		(levels > 1 ? D3D12_FORMAT_SUPPORT1_MIP : D3D12_FORMAT_SUPPORT1_NONE) |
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
		rtv.NumDescriptors = static_cast<UINT>(layers) * levels;
		check(_device->CreateDescriptorHeap(&rtv, IID_PPV_ARGS(_rtvHeap.GetAddressOf())), "Create D3D12 bitmap RTV heap");
		for (UINT layer = 0; layer < layers; ++layer) {
			for (UINT level = 0; level < levels; ++level) {
				D3D12_RENDER_TARGET_VIEW_DESC view{};
				view.Format = format;
				view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
				view.Texture2DArray.MipSlice = level;
				view.Texture2DArray.FirstArraySlice = layer;
				view.Texture2DArray.ArraySize = 1;
				_device->CreateRenderTargetView(_texture.Get(), &view, rtvFor(layer * levels + level));
			}
		}
		if (levels > 1) {
			auto scratch = _desc;
			scratch.DepthOrArraySize = 1;
			scratch.MipLevels = levels - 1;
			scratch.Flags = D3D12_RESOURCE_FLAG_NONE;
			check(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &scratch, ReadState,
				nullptr, IID_PPV_ARGS(_mipScratch.GetAddressOf())), "Create D3D12 bitmap mip scratch texture");
		}
	}
}

void TextureUpload::createCubeView(D3D12_CPU_DESCRIPTOR_HANDLE destination) const
{
	if (!destination.ptr) {
		throw std::invalid_argument("D3D12 cube sampling requires an SRV slot");
	}
	const auto view = describeCube();
	_device->CreateShaderResourceView(_texture.Get(), &view, destination);
}

D3D12_SHADER_RESOURCE_VIEW_DESC TextureUpload::describeCube() const
{
	if (!_cube) {
		throw std::invalid_argument("D3D12 cube sampling requires a native cube texture");
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = _desc.Format;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.TextureCube.MipLevels = _desc.MipLevels;
	return view;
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

D3D12_CPU_DESCRIPTOR_HANDLE TextureUpload::rtvFor(UINT subresource) const noexcept
{
	auto handle = _rtvHeap->GetCPUDescriptorHandleForHeapStart();
	handle.ptr += static_cast<SIZE_T>(subresource) * _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	return handle;
}

D3D12_CPU_DESCRIPTOR_HANDLE TextureUpload::beginRendering(ID3D12GraphicsCommandList* list, FrameUpload& upload,
	UINT layer, UINT mip)
{
	if (!_rtvHeap || layer >= _desc.DepthOrArraySize || mip >= _desc.MipLevels) {
		throw std::invalid_argument("D3D12 bitmap render target face or level is out of range");
	}
	prepareSampling(list, upload);
	_renderSubresource = layer * _desc.MipLevels + mip;
	transition(list, _texture.Get(), ReadState, D3D12_RESOURCE_STATE_RENDER_TARGET, _renderSubresource);
	_rendering = list;
	return rtvFor(_renderSubresource);
}

void TextureUpload::endRendering(ID3D12GraphicsCommandList* list)
{
	if (!list || _rendering != list) {
		throw std::logic_error("D3D12 bitmap render target requires its active command list");
	}
	list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
	transition(list, _texture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, ReadState, _renderSubresource);
	_rendering = nullptr;
}

void TextureUpload::generateMips(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const FullscreenPass& downsample, UINT layer)
{
	if (!_rtvHeap || !list || _rendering || layer >= _desc.DepthOrArraySize || !available(upload)) {
		throw std::logic_error("D3D12 mip generation requires a closed and initialized render target");
	}
	if (!_mipScratch) {
		return;
	}
	upload.retain(_texture.Get());
	upload.retain(_mipScratch.Get());
	for (UINT level = 1; level < _desc.MipLevels; ++level) {
		const auto base = layer * _desc.MipLevels;
		const auto previous = base + level - 1;
		const auto mip = base + level;
		const auto scratchMip = level - 1;
		// The stock fullscreen copy consumes Texture2D; use an independent
		// scratch mip of matching dimensions, never an aliased writable SRV.
		transition(list, _texture.Get(), ReadState, D3D12_RESOURCE_STATE_COPY_SOURCE, previous);
		transition(list, _mipScratch.Get(), ReadState, D3D12_RESOURCE_STATE_COPY_DEST, scratchMip);
		D3D12_TEXTURE_COPY_LOCATION from{}, to{};
		from.pResource = _texture.Get();
		from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		from.SubresourceIndex = previous;
		to.pResource = _mipScratch.Get();
		to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		to.SubresourceIndex = scratchMip;
		list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
		transition(list, _texture.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, ReadState, previous);
		transition(list, _mipScratch.Get(), D3D12_RESOURCE_STATE_COPY_DEST, ReadState, scratchMip);
		D3D12_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = _desc.Format;
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		view.Texture2D.MostDetailedMip = scratchMip;
		view.Texture2D.MipLevels = 1;
		const auto width = std::max(1u, static_cast<UINT>(_desc.Width) >> level);
		const auto height = std::max(1u, _desc.Height >> level);
		transition(list, _texture.Get(), ReadState, D3D12_RESOURCE_STATE_RENDER_TARGET, mip);
		downsample.draw(list, descriptors, upload, {_texture.Get(), rtvFor(mip), width, height}, {_mipScratch.Get(), view});
		list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
		transition(list, _texture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, ReadState, mip);
	}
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
		for (UINT subresource = 0; subresource < static_cast<UINT>(_desc.DepthOrArraySize) * _desc.MipLevels; ++subresource) {
			list->ClearRenderTargetView(rtvFor(subresource), TransparentBlack, 0, nullptr);
		}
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

TextureVolume::TextureVolume(ID3D12Device* device, UINT width, UINT height, UINT16 depth) : _device(device)
{
	constexpr UINT maxExtent = D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION;
	if (!device || !width || !height || !depth || width > maxExtent || height > maxExtent || depth > maxExtent) {
		throw std::invalid_argument("Invalid D3D12 volume extent");
	}
	D3D12_FEATURE_DATA_FORMAT_SUPPORT support{DXGI_FORMAT_R8G8B8A8_UNORM,
		D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
	check(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)), "Query D3D12 volume format");
	const auto required = D3D12_FORMAT_SUPPORT1_TEXTURE3D | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE;
	if ((support.Support1 & required) != required) {
		throw HResultError(DXGI_ERROR_UNSUPPORTED, "Use D3D12 RGBA8 as a sampled volume");
	}
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	heap.CreationNodeMask = heap.VisibleNodeMask = 1;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = depth;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
		nullptr, IID_PPV_ARGS(_resource.GetAddressOf())), "Create D3D12 volume texture");
}

void TextureVolume::recordUpload(ID3D12GraphicsCommandList* list, FrameUpload& upload, const Source& source)
{
	if (!list || !source.pixels || !source.sizeBytes || source.sizeBytes > std::numeric_limits<SIZE_T>::max()) {
		throw std::invalid_argument("Invalid D3D12 volume source");
	}
	if (_ticket && _ticket->state != FrameUpload::SubmissionState::Discarded) {
		throw std::logic_error("A D3D12 volume is immutable after recording its upload");
	}
	const auto desc = _resource->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed{};
	UINT rows = 0;
	UINT64 rowBytes = 0, total = 0;
	_device->GetCopyableFootprints(&desc, 0, 1, 0, &placed, &rows, &rowBytes, &total);
	const UINT64 depth = desc.DepthOrArraySize;
	if (rows != desc.Height || rowBytes != desc.Width * 4 || placed.Footprint.Depth != depth ||
		!total || total > std::numeric_limits<SIZE_T>::max() || placed.Offset >= total ||
		placed.Footprint.RowPitch < rowBytes || source.rowPitch < rowBytes || source.sizeBytes < rowBytes ||
		(rows - 1) > (source.sizeBytes - rowBytes) / source.rowPitch) {
		throw std::invalid_argument("Invalid D3D12 volume footprint or row pitch");
	}
	const auto lastSourceRow = static_cast<UINT64>(rows - 1) * source.rowPitch + rowBytes;
	const auto gpuSlicePitch = static_cast<UINT64>(placed.Footprint.RowPitch) * rows;
	const auto lastGpuRow = gpuSlicePitch - placed.Footprint.RowPitch + rowBytes;
	if (source.slicePitch < lastSourceRow || (depth - 1) > (source.sizeBytes - lastSourceRow) / source.slicePitch ||
		lastGpuRow > total - placed.Offset || (depth - 1) > (total - placed.Offset - lastGpuRow) / gpuSlicePitch) {
		throw std::invalid_argument("D3D12 volume copy is missing one or more slices");
	}
	const auto ticket = upload.ticket();
	upload.retain(_resource.Get());
	const auto staging = upload.allocate(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
	const auto* input = static_cast<const std::uint8_t*>(source.pixels);
	for (UINT64 z = 0; z < depth; ++z) {
		for (UINT64 y = 0; y < rows; ++y) {
			std::memcpy(staging.cpu + placed.Offset + z * gpuSlicePitch + y * placed.Footprint.RowPitch,
				input + z * source.slicePitch + y * source.rowPitch, static_cast<SIZE_T>(rowBytes));
		}
	}
	D3D12_TEXTURE_COPY_LOCATION inputLocation{}, outputLocation{};
	inputLocation.pResource = staging.resource;
	inputLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	inputLocation.PlacedFootprint = placed;
	inputLocation.PlacedFootprint.Offset += staging.offset;
	outputLocation.pResource = _resource.Get();
	outputLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	list->CopyTextureRegion(&outputLocation, 0, 0, 0, &inputLocation, nullptr);
	transition(list, _resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, ReadState);
	_ticket = ticket;
}

bool TextureVolume::available(const FrameUpload& upload) const noexcept
{
	return _ticket && (submitted() || upload.owns(_ticket));
}

D3D12_SHADER_RESOURCE_VIEW_DESC TextureVolume::describe() noexcept
{
	D3D12_SHADER_RESOURCE_VIEW_DESC view{};
	view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.Texture3D.MipLevels = 1;
	return view;
}

} // namespace graphics::directx12
