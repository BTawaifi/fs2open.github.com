#pragma once

#include "default_material_pass.h"
#include "engine_bitmaps.h"
#include "engine_uniforms.h"
#include <optional>

namespace graphics::directx12 {

// Engine callback implementation for the stock default-material primitive
// hook. Frame and target come from the actual backend scene/viewport owner.
class EnginePrimitives {
public:
	struct DrawFrame {
		const SwapChain::Recording& recording;
		FrameUpload& upload;
		FrameDescriptors& descriptors;
		DefaultMaterialPass::Target target;
		float alphaThreshold;
	};
	using ActiveFrame = std::function<std::optional<DrawFrame>(bool needsDepthStencil)>;

	EnginePrimitives(ID3D12Device* device, D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel, ActiveFrame activeFrame);
	void install(screen& dispatch);
	void resetOutputState() noexcept;
	struct HudCapture {
		ID3D12GraphicsCommandList* list;
		FrameUpload* upload;
		std::shared_ptr<const FrameUpload::Ticket> ticket;
		D3D12_CPU_DESCRIPTOR_HANDLE desktop, coverage;
		bool used = false;
		bool valid = true;
	};
	bool beginHudCapture(HudCapture capture) noexcept;
	bool endHudCapture() noexcept;
	bool colorWritesEnabled() const noexcept { return _colorWritesEnabled; }
	int stencilMode() const noexcept { return _stencilMode; }
	BufferStore& buffers() noexcept { return _buffers; }
	EngineUniforms& uniforms() noexcept { return _uniforms; }
	EngineBitmaps& bitmaps() noexcept { return _bitmaps; }

private:
	ActiveFrame _activeFrame;
	BufferStore _buffers;
	EngineUniforms _uniforms;
	EngineBitmaps _bitmaps;
	DefaultMaterialPass _defaultPass;
	std::optional<HudCapture> _hudCapture;
	bool _colorWritesEnabled = true;
	int _stencilMode = GR_STENCIL_NONE;
};

} // namespace graphics::directx12
