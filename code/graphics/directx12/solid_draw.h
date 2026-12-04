#pragma once

#include "frame_upload.h"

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

	explicit SolidDraw(ID3D12Device* device);
	void triangles(const SwapChain::Recording& frame, FrameUpload& upload, const Vertex* vertices,
		UINT count, Clip clip) const;

private:
	Microsoft::WRL::ComPtr<ID3D12RootSignature> _signature;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pipeline;
};

} // namespace graphics::directx12
