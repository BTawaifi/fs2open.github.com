#pragma once

#include "frame_upload.h"
#include "frame_descriptors.h"
#include "texture_upload.h"

#include <array>

namespace graphics::directx12 {

// Native triangle path for untextured screen primitives. Draws into the
// acquired swap-chain color surface. It is independent of Lua and UI routing.
class SolidDraw {
public:
	struct Vertex {
		float x, y;
		std::array<std::uint8_t, 4> rgba;
	};
	struct Clip {
		LONG left, top, right, bottom;
	};

	explicit SolidDraw(ID3D12Device* device, DXGI_FORMAT format = SwapChain::Format);
	void triangles(const SwapChain::Recording& frame, FrameUpload& upload, const Vertex* vertices,
		UINT count, Clip clip) const;

private:
	Microsoft::WRL::ComPtr<ID3D12RootSignature> _signature;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pipeline;
};

// Native textured path for bitmap and glyph vertices. The texture and actual
// descriptor slot must remain alive through the acquired frame's retirement.
class BitmapDraw {
public:
	struct Vertex {
		float x, y, u, v;
		std::array<std::uint8_t, 4> rgba;
	};
	explicit BitmapDraw(ID3D12Device* device, DXGI_FORMAT format = SwapChain::Format);
	void triangles(const SwapChain::Recording& frame, FrameUpload& upload, FrameDescriptors& descriptors,
		const TextureUpload& texture, UINT layer, const Vertex* vertices, UINT count, SolidDraw::Clip clip) const;

private:
	Microsoft::WRL::ComPtr<ID3D12RootSignature> _signature;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pipeline;
};

} // namespace graphics::directx12
