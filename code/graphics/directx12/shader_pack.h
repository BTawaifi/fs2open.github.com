#pragma once

#include "device.h"

namespace graphics::directx12 {

enum class StockShader {
	AlcubierreDirect,
	BatchedSprites,
	DefaultMaterial,
	ForwardDiffuse,
	ForwardDynamic,
	ForwardDynamicBatched,
	ForwardDynamicHull,
	ForwardDynamicBatchedHull,
	DeferredDynamic,
	DeferredDynamicBatched,
	SoftParticleLayer,
	ThrusterDistortion,
	ForwardDiffuseHdr,
	ForwardLit,
	ForwardLitHdr,
	ToneMap,
	DeferredSceneFog,
	VolumetricPlain,
	VolumetricEdge,
	VolumetricNoise,
	VolumetricEdgeNoise,
	BloomBright,
	BloomHorizontal,
	BloomVertical,
	BloomComposite,
	ShieldImpact,
	DecalDerivatives,
	DecalSceneNormal,
	FxaaLuma,
	FxaaLow,
	FxaaMedium,
	FxaaHigh,
	TablePostEffects,
	SceneCopy,
	Irradiance,
	Gamma,
	ForwardGlow,
	ForwardGlowHdr,
	ForwardLitGlow,
	ForwardLitGlowHdr,
	ForwardDiffuseFog,
	ForwardDiffuseHdrFog,
	ForwardLitFog,
	ForwardLitHdrFog,
	ForwardGlowFog,
	ForwardGlowHdrFog,
	ForwardLitGlowFog,
	ForwardLitGlowHdrFog,
	RocketUI,
	NanoVG,
	MovieYuv,
	OrdinaryDistortion,
	SoftParticle,
	DeferredDiffuseHdr,
	DeferredAmbient,
	DeferredAmbientEnvironment,
	DeferredPoint,
	DeferredDirectional,
	AlcubierreLensMap,
	DeferredDiffuseHdrNormalSpec,
	DeferredDiffuseHdrNormalSpecAmbient,
	DeferredCone,
	AlcubierreLensResolve,
	AlcubierreEntryMap,
	DeferredTube,
	DeferredDiffuseHdrNormalSpecAmbientGlow,
	DeferredDiffuseHdrUnlit,
	BatchedSpritesLayer,
	DeferredDiffuseHdrBatched,
	ForwardDiffuseHdrHull,
	ForwardLitHdrHull,
	ForwardGlowHdrHull,
	ForwardLitGlowHdrHull,
	ShadowCaster,
	ForwardDynamicCsm,
	ForwardDynamicCsmBatched,
	DeferredDirectionalCsm,
};

struct StockShaderPair {
	D3D12_SHADER_BYTECODE vertex{};
	D3D12_SHADER_BYTECODE pixel{};
	explicit operator bool() const noexcept { return vertex.BytecodeLength && pixel.BytecodeLength; }
};

// Empty in a development build compiled without a prepared stock shader pack.
// Does not change the game's shader override policy or enable a renderer.
StockShaderPair embeddedStockShader(StockShader shader) noexcept;

} // namespace graphics::directx12
