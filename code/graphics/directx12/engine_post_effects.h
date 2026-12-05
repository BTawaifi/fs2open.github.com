#pragma once

#include "fullscreen_pass.h"
#include "graphics/util/uniform_structs.h"

#include <cstdint>
#include <optional>

namespace graphics {
class PostProcessingManager;
}

namespace graphics::directx12 {

// Isolated stock lightshaft draw. Its owner must keep the depth resources
// shader-readable and the SDR composition attachment writable until the draw.
// An absent cockpit depth explicitly bypasses the cockpit mask.
class EngineLightshafts {
public:
	explicit EngineLightshafts(ID3D12Device* device, DXGI_FORMAT sdrFormat,
		D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel);

	void draw(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const FullscreenPass::Target& target, const FullscreenPass::Source& sceneDepth,
		const FullscreenPass::Source* cockpitDepth, const generic_data::lightshaft_data& stock,
		int sampleCount) const;

private:
	FullscreenPass _pass;
};

// Embedded stock table effects with optional identity-checked developer pixel shader.
class EnginePostEffects {
public:
	struct Payload {
		generic_data::post_data stock{};
		std::uint32_t nativeEffects = 0;
	};

	struct LightshaftPayload {
		generic_data::lightshaft_data stock{};
		int sampleCount;
	};

	explicit EnginePostEffects(bool bloomAvailable, bool lightshaftsAvailable = false);
	~EnginePostEffects();
	EnginePostEffects(const EnginePostEffects&) = delete;
	EnginePostEffects& operator=(const EnginePostEffects&) = delete;

	D3D12_SHADER_BYTECODE pixelShader(D3D12_SHADER_BYTECODE stock) const;
	void setEffect(const char* name, int value, const vec3d* rgb);
	void setDefaults();
	std::optional<Payload> activePayload() const;
	std::optional<LightshaftPayload> activeLightshafts() const;

private:
	PostProcessingManager* _manager = nullptr;
	bool _lightshaftsAvailable;
	bool _useLocalShader = false;
	std::size_t _firstShipEffect = 0;
	std::size_t _numShipEffects = 0;
};

} // namespace graphics::directx12
