#pragma once

#include "fullscreen_pass.h"
#include "smaa_validation_options.h"
#include "texture_upload.h"

namespace graphics::directx12 {

// Staged stock SMAA. One instance per extent/preset, one queue, no live game
// setting hookup. Caller owns the input/output transitions and GPU lifetimes.
// An HDR caller must supply its bounded detection proxy separately; original
// scene RGB always goes to neighborhood blending unmodified.
class StockSmaa {
public:
	struct ShaderPair { D3D12_SHADER_BYTECODE vertex, pixel; };
	struct Shaders { ShaderPair edge, weights, neighborhood, resolve, hdrDetection; };
	StockSmaa(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT compositionFormat, const Shaders& shaders);
	StockSmaa(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT compositionFormat,
		ShaderPair edge, ShaderPair weights, ShaderPair neighborhood, ShaderPair resolve);

	// Uses the stock Vulkan detection proxy for HDR only, so RGB from the
	// original scene is never clipped for neighborhood blending.
	void filterComposition(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const FullscreenPass::Source& scene, bool hdrActive);
	bool matchesExtent(UINT width, UINT height) const noexcept { return width == _width && height == _height; }

	// Both views must be full-size single-mip Texture2D. If recording throws,
	// discard the command list and its upload ticket, not just the failed pass.
	void filter(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const FullscreenPass::Source& scene, const FullscreenPass::Source& detection);
	// Called on the same list after filter; the caller may now resolve into
	// the original scene (which must have transitioned back to render-target).
	void resolve(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const FullscreenPass::Target& result);
	// Diagnostics only. Borrow sampled lookups from the filter's live recording;
	// the probe must restore shader-read state after copying the raw texels.
	std::array<FullscreenPass::Source, 2> lookupTexturesForValidation(const FrameUpload& upload) const;
	bool hasHdrDetectionStorageForValidation() const noexcept { return static_cast<bool>(_hdrDetection); }

private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	UINT _width, _height;
	DXGI_FORMAT _format;
	TextureUpload _area, _search, _edges, _weights, _filtered;
	FullscreenPass _edgePass, _weightsPass, _neighborhoodPass, _resolvePass;
	std::unique_ptr<FullscreenPass> _hdrDetectionPass;
	std::unique_ptr<TextureUpload> _hdrDetection;
	std::shared_ptr<const FrameUpload::Ticket> _filteredTicket;
	ID3D12GraphicsCommandList* _filteredList = nullptr;
};

// Absent in ordinary builds. Cannot load arbitrary bytecode at runtime.
std::optional<StockSmaa::Shaders> privateSmaaShaders(StockSmaaPreset preset) noexcept;
// CPU asset integrity verification before private startup; the offscreen
// probe independently verifies the GPU resource formats and copied texels.
bool stockSmaaLookupAssetsValid() noexcept;

} // namespace graphics::directx12
