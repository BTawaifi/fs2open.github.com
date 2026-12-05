#include "stock_smaa.h"

#include "graphics/opengl/SmaaAreaTex.h"
#include "graphics/opengl/SmaaSearchTex.h"

#ifdef FSO_D3D12_PRIVATE_SMAA_SHADERS
#include "d3d12-private-smaa.h"
#endif

namespace graphics::directx12 {
namespace {
static_assert(AREATEX_WIDTH == 160 && AREATEX_HEIGHT == 560 && SEARCHTEX_WIDTH == 64 && SEARCHTEX_HEIGHT == 16);
static_assert(sizeof(areaTexBytes) == AREATEX_PITCH * AREATEX_HEIGHT && AREATEX_PITCH == AREATEX_WIDTH * 2);
static_assert(sizeof(searchTexBytes) == SEARCHTEX_PITCH * SEARCHTEX_HEIGHT && SEARCHTEX_PITCH == SEARCHTEX_WIDTH);

struct Metrics {
	float width, height, padding[2]{};
};
static_assert(sizeof(Metrics) == 16);

FullscreenPass::Source view(const TextureUpload& texture, DXGI_FORMAT format)
{
	D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
	desc.Format = format;
	desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	desc.Texture2D.MipLevels = 1;
	return {texture.resource(), desc};
}

bool sameExtent(const FullscreenPass::Source& source, UINT w, UINT h)
{
	if (!source.image || source.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
		source.view.Texture2D.MipLevels != 1 || source.view.Texture2D.MostDetailedMip != 0 ||
		source.view.Texture2D.PlaneSlice != 0) {
		return false;
	}
	const auto desc = source.image->GetDesc();
	return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize == 1 &&
		desc.SampleDesc.Count == 1 && desc.Width == w && desc.Height == h;
}
} // namespace

StockSmaa::StockSmaa(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT compositionFormat,
	ShaderPair edge, ShaderPair weights, ShaderPair neighborhood, ShaderPair resolve)
	: StockSmaa(device, width, height, compositionFormat, {edge, weights, neighborhood, resolve, {}})
{
}

StockSmaa::StockSmaa(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT compositionFormat,
	const Shaders& shaders)
	: _device(device), _width(width), _height(height), _format(compositionFormat),
	  _area(device, AREATEX_WIDTH, AREATEX_HEIGHT, 1, 1, DXGI_FORMAT_R8G8_UNORM),
	  _search(device, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, 1, 1, DXGI_FORMAT_R8_UNORM),
	  _edges(device, width, height, 1, 1, compositionFormat, true),
	  _weights(device, width, height, 1, 1, compositionFormat, true),
	  _filtered(device, width, height, 1, 1, compositionFormat, true),
	  _edgePass(device, compositionFormat, sizeof(Metrics), shaders.edge.vertex, shaders.edge.pixel),
	  _weightsPass(device, compositionFormat, sizeof(Metrics), shaders.weights.vertex, shaders.weights.pixel,
		  D3D12_SRV_DIMENSION_TEXTURE2D, false, false, false, 3),
	  _neighborhoodPass(device, compositionFormat, sizeof(Metrics), shaders.neighborhood.vertex, shaders.neighborhood.pixel,
		  D3D12_SRV_DIMENSION_TEXTURE2D, false, false, false, 2),
	  _resolvePass(device, compositionFormat, 0, shaders.resolve.vertex, shaders.resolve.pixel)
{
	const auto& proxy = shaders.hdrDetection;
	if (proxy.vertex.pShaderBytecode || proxy.pixel.pShaderBytecode || proxy.vertex.BytecodeLength ||
		proxy.pixel.BytecodeLength) {
		_hdrDetectionPass = std::make_unique<FullscreenPass>(device, compositionFormat, 0, proxy.vertex, proxy.pixel);
	}
}

void StockSmaa::filterComposition(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const FullscreenPass::Source& scene, bool hdrActive)
{
	if (!hdrActive) {
		filter(list, descriptors, upload, scene, scene);
		// The prior HDR recording retained this image in its upload slot.
		// Dropping the owner now frees its CPU-only RTV and lets the image
		// retire at the normal queue fence rather than stalling SDR.
		_hdrDetection.reset();
		return;
	}
	_filteredList = nullptr;
	_filteredTicket.reset();
	if (!list || !_hdrDetectionPass || !sameExtent(scene, _width, _height) || scene.view.Format != _format) {
		throw std::invalid_argument("HDR SMAA needs the audited detection pass and an exact scene extent");
	}
	if (!_hdrDetection) {
		_hdrDetection = std::make_unique<TextureUpload>(_device.Get(), _width, _height, 1, 1, _format, true);
	}
	const auto target = _hdrDetection->beginRendering(list, upload);
	try {
		_hdrDetectionPass->draw(list, descriptors, upload, {_hdrDetection->resource(), target, _width, _height}, scene);
		_hdrDetection->endRendering(list);
	} catch (...) {
		_hdrDetection->abandonRendering();
		throw;
	}
	filter(list, descriptors, upload, scene, view(*_hdrDetection, _format));
}

void StockSmaa::filter(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const FullscreenPass::Source& scene, const FullscreenPass::Source& detection)
{
	_filteredList = nullptr;
	_filteredTicket.reset();
	if (!list || !sameExtent(scene, _width, _height) || !sameExtent(detection, _width, _height) ||
		scene.view.Format != _format) {
		throw std::invalid_argument("Stock SMAA needs the real scene and detection view at its exact extent");
	}
	const TextureUpload::Source area{areaTexBytes, AREATEX_PITCH, sizeof(areaTexBytes)};
	const TextureUpload::Source search{searchTexBytes, SEARCHTEX_PITCH, sizeof(searchTexBytes)};
	if (!_area.available(upload)) {
		_area.recordUpload(list, upload, &area, 1);
	}
	if (!_search.available(upload)) {
		_search.recordUpload(list, upload, &search, 1);
	}
	upload.retain(_area.resource());
	upload.retain(_search.resource());
	upload.retain(scene.image);
	upload.retain(detection.image);
	const Metrics metrics{float(_width), float(_height)};
	const auto draw = [&](TextureUpload& texture, const FullscreenPass& pass, const FullscreenPass::Source* sources,
		UINT count, bool clear) {
		const auto target = texture.beginRendering(list, upload);
		try {
			if (clear) {
				constexpr float emptyEdge[4]{0.0f, 0.0f, 0.0f, 1.0f};
				list->ClearRenderTargetView(target, emptyEdge, 0, nullptr);
			}
			pass.drawSources(list, descriptors, upload, {texture.resource(), target, _width, _height}, sources, count, &metrics);
			texture.endRendering(list);
		} catch (...) {
			texture.abandonRendering();
			throw;
		}
	};
	draw(_edges, _edgePass, &detection, 1, true);
	const FullscreenPass::Source weightsInputs[]{
		view(_edges, _format), view(_area, DXGI_FORMAT_R8G8_UNORM), view(_search, DXGI_FORMAT_R8_UNORM)};
	draw(_weights, _weightsPass, weightsInputs, 3, false);
	const FullscreenPass::Source neighborhoodInputs[]{scene, view(_weights, _format)};
	draw(_filtered, _neighborhoodPass, neighborhoodInputs, 2, false);
	_filteredTicket = upload.ticket();
	_filteredList = list;
}

void StockSmaa::resolve(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
	const FullscreenPass::Target& result)
{
	if (!list || _filteredList != list || !_filteredTicket || !upload.owns(_filteredTicket) || !result.image ||
		result.width != _width || result.height != _height ||
		result.image->GetDesc().Width != _width || result.image->GetDesc().Height != _height) {
		throw std::invalid_argument("Stock SMAA resolve needs a same-recording filtered scene and exact extent");
	}
	_resolvePass.draw(list, descriptors, upload, result, view(_filtered, _format));
	_filteredTicket.reset();
	_filteredList = nullptr;
}

std::array<FullscreenPass::Source, 2> StockSmaa::lookupTexturesForValidation(const FrameUpload& upload) const
{
	if (!_filteredTicket || !upload.owns(_filteredTicket) || !_area.available(upload) || !_search.available(upload)) {
		throw std::logic_error("SMAA lookup validation requires the live filtered recording");
	}
	return {view(_area, DXGI_FORMAT_R8G8_UNORM), view(_search, DXGI_FORMAT_R8_UNORM)};
}

bool stockSmaaLookupAssetsValid() noexcept
{
	// Exact stock bytes, independent of resource row-pitch rounding.
	const auto fingerprint = [](const auto& data) {
		std::uint64_t hash = 14695981039346656037ull;
		for (const auto byte : data) {
			hash = (hash ^ byte) * 1099511628211ull;
		}
		return hash;
	};
	return fingerprint(areaTexBytes) == 0x247a58bbba65292dull && fingerprint(searchTexBytes) == 0x21c1fcf0aa631065ull;
}

std::optional<StockSmaa::Shaders> privateSmaaShaders(StockSmaaPreset preset) noexcept
{
#ifdef FSO_D3D12_PRIVATE_SMAA_SHADERS
	const auto pair = [](const auto& vs, const auto& ps) -> StockSmaa::ShaderPair {
		return {{vs, sizeof(vs)}, {ps, sizeof(ps)}};
	};
	using namespace private_smaa;
	const auto resolve = pair(smaa_resolve_v, smaa_resolve_f);
	const auto detection = pair(smaa_clamp_v, smaa_clamp_f);
	switch (preset) {
	case StockSmaaPreset::Low:
		return StockSmaa::Shaders{pair(smaa_edge_low_v, smaa_edge_low_f), pair(smaa_blend_low_v, smaa_blend_low_f),
			pair(smaa_neighbour_low_v, smaa_neighbour_low_f), resolve, detection};
	case StockSmaaPreset::Medium:
		return StockSmaa::Shaders{pair(smaa_edge_medium_v, smaa_edge_medium_f), pair(smaa_blend_medium_v, smaa_blend_medium_f),
			pair(smaa_neighbour_medium_v, smaa_neighbour_medium_f), resolve, detection};
	case StockSmaaPreset::High:
		return StockSmaa::Shaders{pair(smaa_edge_high_v, smaa_edge_high_f), pair(smaa_blend_high_v, smaa_blend_high_f),
			pair(smaa_neighbour_high_v, smaa_neighbour_high_f), resolve, detection};
	case StockSmaaPreset::Ultra:
		return StockSmaa::Shaders{pair(smaa_edge_ultra_v, smaa_edge_ultra_f), pair(smaa_blend_ultra_v, smaa_blend_ultra_f),
			pair(smaa_neighbour_ultra_v, smaa_neighbour_ultra_f), resolve, detection};
	}
#else
	(void)preset;
#endif
	return std::nullopt;
}

} // namespace graphics::directx12
