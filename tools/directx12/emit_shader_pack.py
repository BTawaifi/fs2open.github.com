#!/usr/bin/env python3
"""Embed the validated stock Direct3D shaders in the engine without a runtime compiler."""
import argparse
import hashlib
import json
from pathlib import Path
import struct

from compile_shader_probe import shader_groups, shader_source, shader_profile

FAMILIES = {
    "DefaultMaterial": "stock-default_material",
    "PrivateXrHudMrt": "private-xr-hud-mrt",
    "ForwardDynamic": "model-forward-dynamic",
    "ForwardDynamicBatched": "model-forward-dynamic-batched",
    "ForwardDynamicHull": "model-forward-dynamic-hull",
    "ForwardDynamicBatchedHull": "model-forward-dynamic-batched-hull",
    "DeferredDynamic": "model-deferred-diffuse-hdr-dynamic",
    "DeferredDynamicBatched": "model-deferred-diffuse-hdr-dynamic-batched",
    "SoftParticleLayer": "stock-particle-soft-layer",
    "ThrusterDistortion": "distortion-thruster",
    "ForwardDiffuse": "model-forward-diffuse",
    "ForwardDiffuseHdr": "model-forward-diffuse-hdr",
    "ForwardLit": "model-forward-lit",
    "ForwardLitHdr": "model-forward-lit-hdr",
    "ForwardGlow": "model-forward-glow",
    "ForwardGlowHdr": "model-forward-glow-hdr",
    "ForwardLitGlow": "model-forward-lit-glow",
    "ForwardLitGlowHdr": "model-forward-lit-glow-hdr",
    "ToneMap": "scene-tonemap",
    "DeferredSceneFog": "scene-fog-depth",
    "VolumetricPlain": "scene-volumetric-plain",
    "VolumetricEdge": "scene-volumetric-edge",
    "VolumetricNoise": "scene-volumetric-noise",
    "VolumetricEdgeNoise": "scene-volumetric-edge-noise",
    "BloomBright": "scene-bloom-bright",
    "BloomHorizontal": "scene-bloom-horizontal",
    "BloomVertical": "scene-bloom-vertical",
    "BloomComposite": "scene-bloom-composite",
    "ShieldImpact": "stock-shield_decal",
    "DecalDerivatives": "scene-decal-derivatives",
    "DecalSceneNormal": "scene-decal-normal",
    "FxaaLuma": "scene-fxaa-luma",
    "FxaaLumaHdr": "scene-fxaa-luma-hdr",
    "FxaaLow": "scene-fxaa-low",
    "FxaaMedium": "scene-fxaa-medium",
    "FxaaHigh": "scene-fxaa-high",
    "TablePostEffects": "scene-table-post-effects",
    "StockLightshafts": "scene-lightshafts",
    "SceneCopy": "scene-copy",
    "Irradiance": "environment-irradiance",
    "Gamma": "scene-gamma",
    "GammaHdr10": "scene-gamma-hdr10",
    "BatchedSprites": "batched-sprites-color",
    "AlcubierreDirect": "alcubierre-direct",
    "RocketUI": "stock-rocket_ui",
    "NanoVG": "stock-nanovg",
    "MovieYuv": "stock-video-yuv",
    "OrdinaryDistortion": "distortion-ordinary",
    "SoftParticle": "stock-particle-soft",
    "DeferredDiffuseHdr": "model-deferred-diffuse-hdr",
    "DeferredAmbient": "deferred-ambient",
    "DeferredAmbientEnvironment": "deferred-ambient-environment",
    "DeferredAmbientRayAo": "deferred-ambient-ray-ao",
    "DeferredAmbientEnvironmentRayAo": "deferred-ambient-environment-ray-ao",
    "DeferredPoint": "deferred-point",
    "DeferredPointRayVisibility": "deferred-point-ray-visibility",
    "DeferredDirectional": "deferred-directional",
    "AlcubierreLensMap": "alcubierre-lens-map",
    "DeferredDiffuseHdrNormalSpec": "model-deferred-diffuse-hdr-normal-spec",
    "DeferredDiffuseHdrNormalSpecAmbient": "model-deferred-diffuse-hdr-normal-spec-ambient",
    "DeferredCone": "deferred-cone",
    "DeferredConeRayVisibility": "deferred-cone-ray-visibility",
    "AlcubierreLensResolve": "alcubierre-lens-resolve",
    "AlcubierreEntryMap": "alcubierre-entry-map",
    "DeferredTube": "deferred-tube",
    "DeferredTubeRayVisibility": "deferred-tube-ray-visibility",
    "DeferredDiffuseHdrNormalSpecAmbientGlow": "model-deferred-diffuse-hdr-normal-spec-ambient-glow",
    "DeferredDiffuseHdrUnlit": "model-deferred-diffuse-hdr-unlit",
    "BatchedSpritesLayer": "batched-sprites-layer",
    "DeferredDiffuseHdrBatched": "model-deferred-diffuse-hdr-batched",
    "ShadowCaster": "stock-shadow-caster",
    "ForwardDynamicCsm": "model-forward-dynamic-csm",
    "ForwardDynamicCsmBatched": "model-forward-dynamic-csm-batched",
    "ForwardDynamicRay": "model-forward-dynamic-ray",
    "ForwardDynamicRayBatched": "model-forward-dynamic-ray-batched",
    "DeferredDirectionalCsm": "deferred-directional-csm",
    "DeferredDirectionalRayVisibility": "deferred-directional-ray-visibility",
}
FAMILIES.update({
    kind + "Fog": group + "-fog"
    for kind, group in FAMILIES.items() if group.startswith("model-forward-") and "-dynamic" not in group
})
FAMILIES.update({
    kind + "Hull": FAMILIES[kind] + "-hull"
    for kind in ("ForwardDiffuseHdr", "ForwardLitHdr", "ForwardGlowHdr", "ForwardLitGlowHdr")
})

def check_dxil(data, profile):
    if len(data) < 32:
        return False
    size, count = struct.unpack_from("<2I", data, 24)
    if size != len(data) or count > (size - 32) // 4:
        return False
    # shader-kind high word: ps=0, vs=1; major/minor encoded as 0x60.
    _, major, minor = profile.split("_")
    kind = 1 if profile.startswith("vs_") else 0
    model = int(major) * 16 + int(minor)
    programs = []
    for i in range(count):
        offset, = struct.unpack_from("<I", data, 32 + 4 * i)
        if offset < 32 + 4 * count or offset + 8 > size:
            return False
        length, = struct.unpack_from("<I", data, offset + 4)
        if length > size - offset - 8:
            return False
        if data[offset:offset+4] == b"DXIL":
            if length < 24 or data[offset+16:offset+20] != b"DXIL":
                return False
            version, = struct.unpack_from("<I", data, offset + 8)
            programs.append(version)
    return programs == [(kind << 16) | model]

def payload(directory, manifest, key, profile, source):
    data = (directory / f"{key}.dxil").read_bytes()
    entry = manifest.get(key, {})
    if (not data.startswith(b"DXBC") or len(data) < 32 or len(data) > 8 * 1024 * 1024
            or len(data) != entry.get("dxil_bytes") or entry.get("profile") != profile
            or hashlib.sha256(data).hexdigest() != entry.get("sha256")
            or hashlib.sha256(source.encode("utf-8")).hexdigest() != entry.get("source_sha256")
            or not check_dxil(data, profile)):
        raise ValueError(f"Shader payload is absent, invalid, or disagrees with manifest: {key}")
    return data

def generate(directory):
    src = Path(__file__).resolve().parents[2] / "code/def_files/data/effects"
    groups = {name: (vertex, pixel, flags) for name, vertex, pixel, flags in shader_groups(src, True)}
    manifest = json.loads((directory / "shader-probe.json").read_text(encoding="utf-8"))
    pairs = json.loads((directory / "pair-probe.json").read_text(encoding="utf-8"))
    lines = [
        '// Generated by tools/directx12/emit_shader_pack.py. Do not edit.',
        '#include "graphics/directx12/shader_pack.h"',
        'namespace graphics::directx12 {',
        'namespace {',
    ]
    cases = []
    for kind, prefix in FAMILIES.items():
        if pairs.get(prefix) != []:
            raise ValueError(f"Missing or failed shader interface check: {prefix}")
        vertex, pixel, flags = groups[prefix]
        for stage, suffix, filename in (("v", "VS", vertex), ("f", "PS", pixel)):
            profile = shader_profile(stage, flags)
            blob = payload(directory, manifest, f"{prefix}-{stage}", profile, shader_source(src, filename, flags))
            name = kind + suffix
            lines.append(f"constexpr std::uint8_t {name}[] = {{")
            for i in range(0, len(blob), 20):
                lines.append("    " + ", ".join(f"0x{x:02x}" for x in blob[i:i+20]) + ",")
            lines.append("};")
        cases.append(f"	case StockShader::{kind}: return {{{{{kind}VS, sizeof({kind}VS)}}, {{{kind}PS, sizeof({kind}PS)}}}};")
    lines += [
        '} // namespace',
        'StockShaderPair embeddedStockShader(StockShader shader) noexcept',
        '{',
        '	switch (shader) {',
        *cases,
        '	default: return {};',
        '	}',
        '}',
        '} // namespace graphics::directx12',
    ]
    return "\n".join(lines) + "\n"

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    try:
        result = generate(args.input)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    staging = args.output.with_suffix(args.output.suffix + ".tmp")
    staging.write_text(result, encoding="utf-8")
    staging.replace(args.output)

if __name__ == "__main__":
    main()
