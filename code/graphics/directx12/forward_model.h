#pragma once

#include "shader_layout.h"
#include "shadow_cascades.h"
#include "raytracing_build.h"
#include "texture_upload.h"

namespace graphics::directx12 {

// Stock diffuse model pipeline machinery. Forward and deferred callers
// choose distinct matched shader and attachment contracts.
class ForwardModel {
public:
	static constexpr UINT ModelDataBytes = 1260;
	static constexpr UINT ModelWarpBytes = 7152;
	static constexpr UINT ExtraGBufferTargets = 4;
	enum class Blend { Opaque, Additive, AlphaAdditive, StraightAlpha, SourceColor, PremultipliedAlpha };
	struct Stencil {
		BOOL enabled = FALSE;
		UINT8 readMask = 0xff;
		UINT8 writeMask = 0;
		D3D12_DEPTH_STENCILOP_DESC front{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
			D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
		D3D12_DEPTH_STENCILOP_DESC back = front;

		bool operator==(const Stencil& other) const noexcept;
	};
	struct Format {
		DXGI_FORMAT color;
		DXGI_FORMAT depth;
		D3D12_CULL_MODE cull = D3D12_CULL_MODE_NONE;
		BOOL frontCounterClockwise = FALSE;
		BOOL depthWrite = TRUE;
		bool glow = false;
		BOOL depthCompare = TRUE; // LESS when true, ALWAYS otherwise.
		Blend blend = Blend::Opaque;
		UINT8 colorWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		bool coverageAlpha = false;
		Stencil stencil{};
		std::array<DXGI_FORMAT, ExtraGBufferTargets> gBufferFormats{};
		bool hullOptics = false;
		bool batchedTransforms = false;
		bool normalSpec = false;
		bool ambient = false;
		D3D12_FILL_MODE fill = D3D12_FILL_MODE_SOLID;
		INT depthBias = 0;
		bool slopeDepthBias = false;
		bool dynamicMaterial = false;
		bool rasterShadows = false;
		bool rayShadows = false; // Explicit first-sun world forward ray-query variant.
		bool geometryMotion = false; // Requires an audited MRT motion shader and active scene.
		UINT samples = 1; // Multisampling is staged only for opaque deferred G-buffer draws.
	};
	struct Target {
		D3D12_CPU_DESCRIPTOR_HANDLE color, depth;
		D3D12_VIEWPORT viewport;
		D3D12_RECT scissor;
		std::array<D3D12_CPU_DESCRIPTOR_HANDLE, ExtraGBufferTargets> gBuffer{};
		D3D12_CPU_DESCRIPTOR_HANDLE motion{};
		UINT samples = 1;
	};

	ForwardModel(ID3D12Device* device, const Format& format, const D3D12_INPUT_LAYOUT_DESC& input,
		D3D12_SHADER_BYTECODE vertex, D3D12_SHADER_BYTECODE pixel);
	void bind(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const Target& target, const FrameUpload::Slice& constants, const TextureUpload& diffuse,
		const D3D12_SAMPLER_DESC& sampler, const TextureUpload* glow = nullptr, UINT8 stencilRef = 0,
		const FrameUpload::Slice* warp = nullptr, const FrameUpload::Slice* transforms = nullptr,
		const TextureUpload* specular = nullptr, const TextureUpload* normal = nullptr,
		const TextureUpload* ambient = nullptr) const;
	struct Maps {
		const TextureUpload* diffuse = nullptr;
		const TextureUpload* glow = nullptr;
		const TextureUpload* specular = nullptr;
		const TextureUpload* normal = nullptr;
		const TextureUpload* ambient = nullptr;
		const TextureUpload* misc = nullptr;
	};
	static constexpr UINT CascadeConstantBytes = 720;
	struct RasterShadow {
		FrameUpload::Slice constants;
		ShadowCascades::SampledDepth depth;
	};
	struct RayScene {
		RayTracingBuild::QueryLease query;
		std::array<float, 3> viewOrigin;
	};
	struct RayShadow {
		FrameUpload::Slice constants;
		RayTracingBuild::QueryLease query;
	};
	struct SceneSample {
		ID3D12Resource* image;
		D3D12_SHADER_RESOURCE_VIEW_DESC view;
	};
	void bindMaps(ID3D12GraphicsCommandList* list, FrameDescriptors& descriptors, FrameUpload& upload,
		const Target& target, const FrameUpload::Slice& constants, const Maps& maps,
		const D3D12_SAMPLER_DESC& sampler, UINT8 stencilRef = 0, const FrameUpload::Slice* warp = nullptr,
		const FrameUpload::Slice* transforms = nullptr, const RasterShadow* shadow = nullptr,
		const SceneSample* scene = nullptr, const RayShadow* ray = nullptr) const;

private:
	Microsoft::WRL::ComPtr<ID3D12Device> _device;
	ShaderLayout _layout;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> _pipeline;
	bool _glow;
	bool _hasDepth;
	bool _hasGBuffer;
	bool _hullOptics;
	bool _batchedTransforms;
	bool _normalSpec;
	bool _ambient;
	bool _dynamicMaterial;
	bool _rasterShadows;
	bool _rayShadows;
	bool _geometryMotion;
	UINT _samples;
};

} // namespace graphics::directx12
