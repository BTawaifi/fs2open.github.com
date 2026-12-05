#!/usr/bin/env python3
"""Build selected unchanged FSO shaders into DXIL; this is not a runtime shader compiler."""
import argparse
import ctypes as c
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

SHADERS = {
    # First stock forward material: single scene RTV and real depth. This is
    # not a substitute for the separate deferred or motion-output variants.
    "model-forward-diffuse": ("main", ("FSO_D3D12_FORWARD", "MODEL_SDR_FLAG_DIFFUSE")),
    "model-forward-diffuse-hdr": ("main", ("FSO_D3D12_FORWARD", "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_HDR")),
    "model-forward-lit": ("main", ("FSO_D3D12_FORWARD", "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_LIGHT")),
    "model-forward-lit-hdr": ("main", ("FSO_D3D12_FORWARD", "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_LIGHT", "MODEL_SDR_FLAG_HDR")),
    "model-forward-glow": ("main", ("FSO_D3D12_FORWARD", "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_GLOW")),
    "model-forward-glow-hdr": ("main", ("FSO_D3D12_FORWARD", "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_GLOW", "MODEL_SDR_FLAG_HDR")),
    "model-forward-lit-glow": ("main", ("FSO_D3D12_FORWARD", "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_LIGHT", "MODEL_SDR_FLAG_GLOW")),
    "model-forward-lit-glow-hdr": ("main", ("FSO_D3D12_FORWARD", "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_LIGHT", "MODEL_SDR_FLAG_GLOW", "MODEL_SDR_FLAG_HDR")),
    "lens": ("effect-distort", ("FLAG_ALCUBIERRE",)),
    "particle-layer": ("effect", ("FLAG_ALCUBIERRE_LAYER",)),
    "bitmap-layer": ("batched", ("FLAG_ALCUBIERRE_LAYER",)),
    # The engine uses SMALL for normal materials. LARGE keeps the branchable material
    # controls in the compiled shader and exercises a separate uniform variant.
    "model-small": ("main", ("MODEL_SDR_FLAG_HULL_OPTICS", "MODEL_SDR_FLAG_LIGHT", "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_HDR")),
    "model-large": ("main", ("LARGE_SHADER",)),
}
SHADERS.update({
    name + "-fog": (base, flags + ("MODEL_SDR_FLAG_FOG",))
    for name, (base, flags) in SHADERS.items() if name.startswith("model-forward-")
})
SHADERS.update({
    name + "-hull": (SHADERS[name][0], SHADERS[name][1] + ("MODEL_SDR_FLAG_HULL_OPTICS",))
    for name in ("model-forward-diffuse-hdr", "model-forward-lit-hdr", "model-forward-glow-hdr", "model-forward-lit-glow-hdr")
})

def stock_stages(root):
    table = (root.parents[2] / "graphics/shader_types.cpp").read_text(encoding="utf-8")
    entries = re.findall(r'\{\s*SDR_TYPE_(\w+),\s*"([^"]+)",\s*"([^"]+)",', table)
    if not entries:
        raise RuntimeError("no shared stock vertex/fragment shaders located")
    for kind, vertex, pixel in entries:
        flags = ()
        if kind == "MODEL":
            flags = ("LARGE_SHADER",)
        elif kind == "POST_PROCESS_BLUR":
            flags = ("PASS_0",)
        elif kind == "POST_PROCESS_LIGHTSHAFTS":
            flags = ("SAMPLE_NUM 32",)
        elif kind == "POST_PROCESS_FXAA":
            flags = ("FXAA_GLSL_120 0", "FXAA_GLSL_130 1", "FXAA_GATHER4_ALPHA 1",
                     "FXAA_QUALITY_PRESET 26", "FXAA_QUALITY_EDGE_THRESHOLD (1.0/12.0)",
                     "FXAA_QUALITY_EDGE_THRESHOLD_MIN (1.0/24.0)", "FXAA_QUALITY_SUBPIX 0.33")
        elif kind.startswith("POST_PROCESS_SMAA_"):
            flags = ("SMAA_GLSL_4", "SMAA_PRESET_MEDIUM")
        elif kind in ("DEFERRED_CLEAR", "PASSTHROUGH_RENDER", "ENVMAP_SPHERE_WARP"):
            flags = ("FSO_D3D12",)
        elif kind == "COPY_WORLD":
            flags = ("FSO_D3D12", "FSO_D3D12_COPY_WORLD")
            yield "stock-copy_world-array", vertex, pixel, flags + ("COPY_ARRAY",)
        elif kind == "IRRADIANCE_MAP_GEN":
            flags = ("FSO_D3D12_FULLSCREEN_POSITION_ONLY",)
        elif kind == "MSAA_RESOLVE":
            flags = ("SAMPLES_4",)
        elif kind == "NANOVG":
            flags = ("EDGE_AA",)
        yield "stock-" + kind.lower(), vertex, pixel, flags


# Stock settings from graphics/shader_types.cpp.
FXAA_STAGES = tuple(
    (f"scene-fxaa-{level}", "post-v.sdr", "fxaa-f.sdr", ("FSO_D3D12_TOP_LEFT_FULLSCREEN",
        "FXAA_GLSL_120 0", "FXAA_GLSL_130 1", "FXAA_GATHER4_ALPHA 1",
        f"FXAA_QUALITY_PRESET {preset}", f"FXAA_QUALITY_EDGE_THRESHOLD (1.0/{threshold}.0)",
        f"FXAA_QUALITY_EDGE_THRESHOLD_MIN (1.0/{minimum}.0)", "FXAA_QUALITY_SUBPIX 0.33"))
    for level, preset, threshold, minimum in (("low",12,8,16), ("medium",26,12,24), ("high",39,15,32))
)

PRESENTATION_STAGES = (*FXAA_STAGES,
    ("scene-table-post-effects", "post-v.sdr", "post-f.sdr",
        ("FSO_D3D12_TOP_LEFT_FULLSCREEN", "FSO_D3D12_STOCK_POST_EFFECTS")),
    ("scene-lightshafts", "post-v.sdr", "ls-f.sdr",
        ("FSO_D3D12_TOP_LEFT_FULLSCREEN", "FSO_D3D12_STOCK_LIGHTSHAFTS")),
    ("scene-decal-derivatives", "decal-v.sdr", "decal-f.sdr", ("FSO_D3D12_DECAL",)),
    ("scene-decal-normal", "decal-v.sdr", "decal-f.sdr", ("FSO_D3D12_DECAL", "USE_NORMAL_MAP")),
    ("stock-shadow-caster", "shadow_map-v.sdr", "shadow_map-f.sdr", ("FSO_D3D12_SHADOW_CASTER",)),
    ("model-forward-dynamic-csm", "main-v.sdr", "main-f.sdr", ("LARGE_SHADER", "FSO_D3D12_FORWARD", "FSO_D3D12_FORWARD_CSM",
        "FSO_D3D12_NATIVE_DYNAMIC", "FSO_D3D12_NATIVE_UNBATCHED", "FSO_D3D12_NATIVE_FORWARD")),
    ("model-forward-dynamic-csm-batched", "main-v.sdr", "main-f.sdr", ("LARGE_SHADER", "FSO_D3D12_FORWARD", "FSO_D3D12_FORWARD_CSM",
        "FSO_D3D12_NATIVE_DYNAMIC", "FSO_D3D12_NATIVE_FORWARD")),
    ("model-forward-dynamic-ray", "main-v.sdr", "main-f.sdr", ("LARGE_SHADER", "FSO_D3D12_FORWARD", "FSO_D3D12_FORWARD_RAY",
        "FSO_D3D12_NATIVE_DYNAMIC", "FSO_D3D12_NATIVE_UNBATCHED", "FSO_D3D12_NATIVE_FORWARD", "MODEL_SDR_FLAG_RT_SHADOWS", "FSO_D3D12_ONE_RT_SUN")),
    ("model-forward-dynamic-ray-batched", "main-v.sdr", "main-f.sdr", ("LARGE_SHADER", "FSO_D3D12_FORWARD", "FSO_D3D12_FORWARD_RAY",
        "FSO_D3D12_NATIVE_DYNAMIC", "FSO_D3D12_NATIVE_FORWARD", "MODEL_SDR_FLAG_RT_SHADOWS", "FSO_D3D12_ONE_RT_SUN")),
    ("deferred-directional-csm", "deferred-v.sdr", "deferred-f.sdr",
        ("FSO_D3D12_DEFERRED_DIRECTIONAL", "FSO_D3D12_DEFERRED_DIRECTIONAL_CSM")),
    ("deferred-directional-ray-visibility", "deferred-v.sdr", "deferred-f.sdr",
        ("FSO_D3D12_DEFERRED_DIRECTIONAL", "FSO_D3D12_DEFERRED_DIRECTIONAL_RAY_VISIBILITY")),
    ("scene-fxaa-luma", "post-v.sdr", "fxaapre-f.sdr", ("FSO_D3D12_TOP_LEFT_FULLSCREEN", "FSO_D3D12_FXAA_SDR")),
    ("scene-fxaa-luma-hdr", "post-v.sdr", "fxaapre-f.sdr",
        ("FSO_D3D12_TOP_LEFT_FULLSCREEN", "FSO_D3D12_FXAA_SDR", "FSO_D3D12_FXAA_HDR_DETECTION")),
    ("model-forward-dynamic", "main-v.sdr", "main-f.sdr", ('LARGE_SHADER', 'FSO_D3D12_FORWARD', 'FSO_D3D12_NATIVE_DYNAMIC', 'FSO_D3D12_NATIVE_UNBATCHED', 'FSO_D3D12_NATIVE_FORWARD')),
    ("model-forward-dynamic-batched", "main-v.sdr", "main-f.sdr", ('LARGE_SHADER', 'FSO_D3D12_FORWARD', 'FSO_D3D12_NATIVE_DYNAMIC', 'FSO_D3D12_NATIVE_FORWARD')),
    ("model-forward-dynamic-hull", "main-v.sdr", "main-f.sdr", ('LARGE_SHADER', 'FSO_D3D12_FORWARD', 'FSO_D3D12_NATIVE_DYNAMIC', 'FSO_D3D12_NATIVE_UNBATCHED', 'FSO_D3D12_NATIVE_FORWARD', 'MODEL_SDR_FLAG_HULL_OPTICS')),
    ("model-forward-dynamic-batched-hull", "main-v.sdr", "main-f.sdr", ('LARGE_SHADER', 'FSO_D3D12_FORWARD', 'FSO_D3D12_NATIVE_DYNAMIC', 'FSO_D3D12_NATIVE_FORWARD', 'MODEL_SDR_FLAG_HULL_OPTICS')),
    ("model-deferred-diffuse-hdr-dynamic", "main-v.sdr", "main-f.sdr", ('LARGE_SHADER', 'FSO_D3D12_GBUFFER', 'FSO_D3D12_NATIVE_DYNAMIC', 'FSO_D3D12_NATIVE_UNBATCHED')),
    ("model-deferred-diffuse-hdr-dynamic-batched", "main-v.sdr", "main-f.sdr", ('LARGE_SHADER', 'FSO_D3D12_GBUFFER', 'FSO_D3D12_NATIVE_DYNAMIC')),
    ("stock-particle-soft-layer", "effect-v.sdr", "effect-f.sdr", ('FSO_D3D12_PARTICLE_COLOR', 'FLAG_ALCUBIERRE_LAYER', 'FSO_D3D12_BATCHED_ENTRY_LAYER')),
    ("distortion-thruster", "effect-distort-v.sdr", "effect-distort-f.sdr", ()),
    ("scene-bloom-bright", "post-v.sdr", "brightpass-f.sdr", ("FSO_D3D12_TOP_LEFT_FULLSCREEN",)),
    ("scene-bloom-horizontal", "post-v.sdr", "blur-f.sdr", ("FSO_D3D12_TOP_LEFT_FULLSCREEN", "PASS_0")),
    ("scene-bloom-vertical", "post-v.sdr", "blur-f.sdr", ("FSO_D3D12_TOP_LEFT_FULLSCREEN", "PASS_1")),
    ("scene-bloom-composite", "post-v.sdr", "bloom-comp-f.sdr", ("FSO_D3D12_TOP_LEFT_FULLSCREEN",)),
    ("scene-volumetric-plain", "post-v.sdr", "volumetric-f.sdr",
        ("FSO_D3D12_TOP_LEFT_FULLSCREEN", "FSO_D3D12_VOLUMETRICS")),
    ("scene-volumetric-edge", "post-v.sdr", "volumetric-f.sdr",
        ("FSO_D3D12_TOP_LEFT_FULLSCREEN", "FSO_D3D12_VOLUMETRICS", "DO_EDGE_SMOOTHING")),
    ("scene-volumetric-noise", "post-v.sdr", "volumetric-f.sdr",
        ("FSO_D3D12_TOP_LEFT_FULLSCREEN", "FSO_D3D12_VOLUMETRICS", "NOISE")),
    ("scene-volumetric-edge-noise", "post-v.sdr", "volumetric-f.sdr",
        ("FSO_D3D12_TOP_LEFT_FULLSCREEN", "FSO_D3D12_VOLUMETRICS", "DO_EDGE_SMOOTHING", "NOISE")),
    ("scene-fog-depth", "post-v.sdr", "fog-f.sdr", ("FSO_D3D12_TOP_LEFT_FULLSCREEN",)),
    ("scene-tonemap", "post-v.sdr", "tonemapping-f.sdr", ("FSO_D3D12_TOP_LEFT_FULLSCREEN",)),
    ("environment-irradiance", "post-v.sdr", "irrmap-f.sdr", ("FSO_D3D12_FULLSCREEN_POSITION_ONLY",)),
    ("scene-copy", "post-v.sdr", "copy-f.sdr", ("FSO_D3D12_TOP_LEFT_FULLSCREEN",)),
    ("scene-gamma", "post-v.sdr", "gamma-correct-f.sdr",
        ("FSO_D3D12_TOP_LEFT_FULLSCREEN", "FSO_D3D12_SDR_UNORM_GAMMA")),
    ("scene-gamma-hdr10", "post-v.sdr", "gamma-correct-f.sdr", ("FSO_D3D12_TOP_LEFT_FULLSCREEN", "HDR10_OUTPUT")),
    ("batched-sprites-color", "batched-v.sdr", "batched-f.sdr", ("FSO_D3D12_BATCHED_COLOR",)),
    ("batched-sprites-layer", "batched-v.sdr", "batched-f.sdr",
        ("FSO_D3D12_BATCHED_COLOR", "FLAG_ALCUBIERRE_LAYER", "FSO_D3D12_BATCHED_ENTRY_LAYER")),
    ("alcubierre-direct", "effect-distort-v.sdr", "effect-distort-f.sdr", ("FLAG_ALCUBIERRE", "FSO_D3D12_DIRECT_LENS")),
    ("stock-video-yuv", "video-v.sdr", "video-f.sdr", ("FSO_D3D12_VIDEO_YUV",)),
    ("private-xr-hud-mrt", "default-material-v.sdr", "default-material-f.sdr", ("FSO_D3D12_PRIVATE_XR_HUD_MRT",)),
    ("distortion-ordinary", "effect-distort-v.sdr", "effect-distort-f.sdr", ("FSO_D3D12_ORDINARY_DISTORTION",)),
    ("stock-particle-soft", "effect-v.sdr", "effect-f.sdr", ("FSO_D3D12_PARTICLE_COLOR",)),
    ("model-deferred-diffuse-hdr", "main-v.sdr", "main-f.sdr", ("FSO_D3D12_GBUFFER",
        "MODEL_SDR_FLAG_DEFERRED", "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_HDR", "MODEL_SDR_FLAG_LIGHT")),
    ("deferred-ambient", "deferred-v.sdr", "deferred-f.sdr", ("FSO_D3D12_DEFERRED_AMBIENT",)),
    ("deferred-ambient-environment", "deferred-v.sdr", "deferred-f.sdr", ("FSO_D3D12_DEFERRED_AMBIENT", "ENV_MAP")),
    ("deferred-ambient-ray-ao", "deferred-v.sdr", "deferred-f.sdr",
        ("FSO_D3D12_DEFERRED_AMBIENT", "FSO_D3D12_DEFERRED_AMBIENT_RAY_AO")),
    ("deferred-ambient-environment-ray-ao", "deferred-v.sdr", "deferred-f.sdr",
        ("FSO_D3D12_DEFERRED_AMBIENT", "ENV_MAP", "FSO_D3D12_DEFERRED_AMBIENT_RAY_AO")),
    ("deferred-point", "deferred-v.sdr", "deferred-f.sdr", ("FSO_D3D12_DEFERRED_POINT",)),
    ("deferred-point-ray-visibility", "deferred-v.sdr", "deferred-f.sdr",
        ("FSO_D3D12_DEFERRED_POINT", "FSO_D3D12_DEFERRED_POINT_RAY_VISIBILITY")),
    ("deferred-directional", "deferred-v.sdr", "deferred-f.sdr", ("FSO_D3D12_DEFERRED_DIRECTIONAL",)),
    ("alcubierre-lens-map", "effect-distort-v.sdr", "effect-distort-f.sdr", ("FLAG_ALCUBIERRE", "FSO_D3D12_DIRECT_LENS", "FSO_D3D12_LENS_MAP")),
    ("model-deferred-diffuse-hdr-normal-spec", "main-v.sdr", "main-f.sdr", ("FSO_D3D12_GBUFFER", "MODEL_SDR_FLAG_DEFERRED",
        "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_HDR", "MODEL_SDR_FLAG_LIGHT", "MODEL_SDR_FLAG_NORMAL", "MODEL_SDR_FLAG_SPEC")),
    ("model-deferred-diffuse-hdr-normal-spec-ambient", "main-v.sdr", "main-f.sdr", ("FSO_D3D12_GBUFFER", "MODEL_SDR_FLAG_DEFERRED",
        "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_HDR", "MODEL_SDR_FLAG_LIGHT", "MODEL_SDR_FLAG_NORMAL",
        "MODEL_SDR_FLAG_SPEC", "MODEL_SDR_FLAG_AMBIENT")),
    ("deferred-cone", "deferred-v.sdr", "deferred-f.sdr", ("FSO_D3D12_DEFERRED_CONE",)),
    ("deferred-cone-ray-visibility", "deferred-v.sdr", "deferred-f.sdr",
        ("FSO_D3D12_DEFERRED_CONE", "FSO_D3D12_DEFERRED_CONE_RAY_VISIBILITY")),
    ("alcubierre-lens-resolve", "effect-distort-v.sdr", "effect-distort-f.sdr",
        ("FLAG_ALCUBIERRE", "FSO_D3D12_DIRECT_LENS", "FSO_D3D12_LENS_RESOLVE")),
    ("alcubierre-entry-map", "effect-distort-v.sdr", "effect-distort-f.sdr",
        ("FLAG_ALCUBIERRE", "FSO_D3D12_DIRECT_LENS", "FSO_D3D12_LENS_MAP", "FSO_D3D12_ENTRY_MAP")),
    ("deferred-tube", "deferred-v.sdr", "deferred-f.sdr", ("FSO_D3D12_DEFERRED_TUBE",)),
    ("deferred-tube-ray-visibility", "deferred-v.sdr", "deferred-f.sdr",
        ("FSO_D3D12_DEFERRED_TUBE", "FSO_D3D12_DEFERRED_TUBE_RAY_VISIBILITY")),
    ("model-deferred-diffuse-hdr-normal-spec-ambient-glow", "main-v.sdr", "main-f.sdr",
        ("FSO_D3D12_GBUFFER", "MODEL_SDR_FLAG_DEFERRED", "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_HDR",
         "MODEL_SDR_FLAG_LIGHT", "MODEL_SDR_FLAG_NORMAL", "MODEL_SDR_FLAG_SPEC", "MODEL_SDR_FLAG_AMBIENT", "MODEL_SDR_FLAG_GLOW")),
    ("model-deferred-diffuse-hdr-unlit", "main-v.sdr", "main-f.sdr",
        ("FSO_D3D12_GBUFFER", "MODEL_SDR_FLAG_DEFERRED", "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_HDR")),
    ("model-deferred-diffuse-hdr-batched", "main-v.sdr", "main-f.sdr", ("FSO_D3D12_GBUFFER",
        "MODEL_SDR_FLAG_DEFERRED", "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_HDR", "MODEL_SDR_FLAG_LIGHT", "MODEL_SDR_FLAG_TRANSFORM")),
)

# Explicit offline variants only. Do not include experimental MRT layouts in
# the normal shader-pack inventory or choose them in stock runtime pipelines.
MODEL_MOTION_STAGES = tuple(
    (name + "-motion", vertex, pixel, flags + ("FSO_D3D12_MODEL_MOTION",))
    for name, vertex, pixel, flags in PRESENTATION_STAGES
    if name.startswith(("model-forward-dynamic", "model-deferred-diffuse-hdr-dynamic"))
)


def expand(root, name, flags, stack=()):
    if name in stack:
        raise ValueError(f"recursive include: {stack + (name,)}")
    result = []
    for line in (root / name).read_text(encoding="utf-8").splitlines():
        simple = re.match(r'^\s*#include "([^"]+)"', line)
        conditional = re.match(r'^\s*#conditional_include ([+-])"([^"]+)" "([^"]+)"', line)
        if simple:
            result.extend(expand(root, simple[1], flags, stack+(name,)))
        elif conditional:
            sign, flag, filename = conditional.groups()
            if (flag in flags) == (sign == "+"):
                result.extend(expand(root, filename, flags, stack+(name,)))
        else:
            result.append(line)
    return result

def preprocess(lines):
    templates = {}
    out = []
    for line in lines:
        if line.lstrip().startswith("#predefine "):
            _, key, template = line.lstrip().split(" ", 2)
            if key in templates or template.count("%s") != 1:
                raise ValueError(f"bad shader substitution: {line}")
            templates[key] = template
        elif line.lstrip().startswith("#prereplace "):
            _, key, value = line.lstrip().split(" ", 2)
            out.append(templates[key] % value)
        else:
            out.append(line)
    return "\n".join(out) + "\n"

def compiler(path):
    dll_directory = None
    if os.name == "nt" and Path(path).is_file():
        path = str(Path(path).resolve())
        dll_directory = os.add_dll_directory(str(Path(path).parent))
    try:
        lib = c.CDLL(path)
    finally:
        if dll_directory:
            dll_directory.close()
    ptr, cp, size, integer = c.c_void_p, c.c_char_p, c.c_size_t, c.c_int

    def bind(name, restype, *args):
        fn = getattr(lib, "shaderc_" + name)
        fn.restype, fn.argtypes = restype, args
        return fn

    init = bind("compiler_initialize", ptr)
    init_options = bind("compile_options_initialize", ptr)
    free = bind("compiler_release", None, ptr)
    free_options = bind("compile_options_release", None, ptr)
    free_result = bind("result_release", None, ptr)
    set_env = bind("compile_options_set_target_env", None, ptr, integer, integer)
    set_opt = bind("compile_options_set_optimization_level", None, ptr, integer)
    compile_spirv = bind("compile_into_spv", ptr, ptr, cp, size, integer, cp, cp, ptr)
    status = bind("result_get_compilation_status", integer, ptr)
    error = bind("result_get_error_message", cp, ptr)
    length = bind("result_get_length", size, ptr)
    data = bind("result_get_bytes", ptr, ptr)

    def run(src, label, stage):
        instance, opts = init(), init_options()
        try:
            if not instance or not opts:
                raise RuntimeError("could not initialize shaderc")
            set_env(opts, 0, 1 << 22)  # Vulkan 1.0: same GLSL binding ABI as the engine.
            set_opt(opts, 2)
            text = src.encode("utf-8")
            result = compile_spirv(instance, text, len(text), stage, label.encode(), b"main", opts)
            try:
                if not result or status(result):
                    raise RuntimeError(error(result).decode() if result else "shaderc returned no result")
                return c.string_at(data(result), length(result))
            finally:
                if result:
                    free_result(result)
        finally:
            if opts:
                free_options(opts)
            if instance:
                free(instance)
    return run

def remap_descriptors(hlsl):
    # Vulkan allocates one binding for an entire descriptor array. HLSL consumes
    # successive registers. Reserve a non-overlapping interval for each source
    # binding; the future root signature can still pack heap offsets densely.
    stride = 32
    binding_map = {}
    def remap(match):
        dimensions, kind, binding, space = match.groups()
        count = 1
        for size in re.findall(r"\[([0-9]*)\]", dimensions):
            if not size:
                raise RuntimeError("unbounded descriptor array is outside this probe's ABI")
            count *= int(size)
        if not 1 <= count <= stride:
            raise RuntimeError(f"descriptor array of size {count} exceeds stride {stride}")
        base = int(binding) * stride
        key = f"{kind}{binding}, space{space}"
        if key in binding_map:
            raise RuntimeError(f"duplicate D3D register source {key}")
        binding_map[key] = {"register": base, "count": count}
        return f"{dimensions} : register({kind}{base}, space{space});"
    expression = r"((?:\[[0-9]*\])*)\s*:\s*register\(([tsu])(\d+),\s*space(\d+)\);"
    result = re.sub(expression, remap, hlsl)
    declared = re.findall(r"register\(([tsu]\d+(?:,\s*space\d+)?)\)", hlsl)
    if len(declared) != len(binding_map):
        raise RuntimeError("unrecognized resource declaration from SPIRV-Cross")
    return result, binding_map

def reflected_contract(info):
    result = {}
    classes = {"ubos":"b", "textures":"ts", "separate_images":"t", "separate_samplers":"s",
               "ssbos":"t", "images":"u", "acceleration_structures":"t"}
    for category, kinds in classes.items():
        for value in info.get(category, []):
            kind = "u" if category == "ssbos" and not value.get("readonly", False) else kinds
            dimensions = value.get("array", [])
            if any(not n for n in dimensions) or not all(value.get("array_size_is_literal", [])):
                raise RuntimeError("unbounded/nonliteral descriptor arrays not supported by this ABI audit")
            count = 1
            for dimension in dimensions:
                count *= dimension
            if count > 32:
                raise RuntimeError("descriptor array overlaps the next binding")
            for char in kind:
                space = value["set"]
                register = value["binding"] * (1 if char == "b" else 32)
                key = (char, register, space)
                if key in result:
                    raise RuntimeError(f"duplicate reflected descriptor {key}")
                result[key] = {"kind": char, "register": register, "space": space, "count": count,
                               "type": value["type"], "source_binding": value["binding"],
                               "bytes": value.get("block_size")}
    return result

def dxil_contract(dump):
    section = dump.split("; Resource Bindings:",1)[-1].split("; ViewId state:",1)[0]
    pattern = r"(?m)^;\s*\S+\s+\S+\s+\S+\s+\S+\s+(?:CB|[STU])\d+\s+(cb|[stu])(\d+)(?:,space(\d+))?\s+(\d+)\s*$"
    result = {}
    for kind, register, space, count in re.findall(pattern, section):
        key = (kind[-1], int(register), int(space or 0))
        if key in result:
            raise RuntimeError(f"duplicate reflected DXIL register {key}")
        result[key] = int(count)
    return result

# Named stock GLSL fields are stripped by shaderc's optimized SPIR-V.
# Compare the reflected member order to the host std140 offsets and DXIL.
FORWARD_MODEL_OFFSETS = (
    0, 64, 128, 192, 256, 320, 336, 848, 852, 856, 860, 864, 880, 884, 888, 892,
    896, 908, 912, 924, 928, 940, 944, 948, 952, 956, 960, 976, 988, 992, 1004, 1008,
    1012, 1016, 1020, 1024, 1028, 1032, 1036, 1040, 1044, 1048, 1056, 1120, 1184, 1248, 1256,
)

def verify_forward_model_resources(actual, fragment, hull=False, batched=False, csm=False, cloak=False, ray=False):
    # Match forward_model.cpp's deliberately narrow native root layout. A
    # reflected shader can agree with itself yet still need an unbound range.
    allowed = {("b", 0, 1): 1}
    required = dict(allowed)
    if not fragment and hull:
        allowed[("b", 8, 1)] = required[("b", 8, 1)] = 1
    if csm:
        allowed[("b", 6, 0)] = required[("b", 6, 0)] = 1
        if fragment:
            for key in (("t", 64, 0), ("s", 64, 0), ("t", 224, 0), ("s", 224, 0)):
                allowed[key] = required[key] = 1
    if ray:
        allowed[("b", 6, 0)] = required[("b", 6, 0)] = 1
        if fragment:
            allowed[("t", 160, 0)] = required[("t", 160, 0)] = 1
    if not fragment and batched:
        allowed[("t", 96, 1)] = required[("t", 96, 1)] = 1
    if fragment:
        material = {("t", 32, 1): 16, ("s", 32, 1): 16}
        allowed.update(material)
        required.update(material)
        # Effect 2 actively consumes t160/s160 in the native forward path.
        # Deferred variants may still carry the branch but never admit it.
        scene_color = {("t", 160, 1): 1, ("s", 160, 1): 1}
        allowed.update(scene_color)
        if cloak:
            required.update(scene_color)
    if (any(allowed.get(key) != size for key, size in actual.items())
            or any(actual.get(key) != size for key, size in required.items())):
        raise RuntimeError(f"DXIL resource ranges disagree with native forward model bindings: {actual}")


def verify_forward_model_constants(info, dump, hull=False, fragment=False):
    blocks = [b for b in info.get("ubos", []) if (b["set"], b["binding"]) == (1, 0)]
    if len(blocks) != 1 or blocks[0]["block_size"] != 1260:
        raise RuntimeError("Unexpected forward ModelData block size or binding")
    block = blocks[0]
    members = info["types"][block["type"]]["members"]
    offsets = tuple(sorted((*FORWARD_MODEL_OFFSETS, 1052))) if hull else FORWARD_MODEL_OFFSETS
    if tuple(m["offset"] for m in members) != offsets:
        raise RuntimeError("SPIR-V ModelData member offsets disagree with host layout")
    # std140 aligns each of the eight shared model_light entries to a
    # 64-byte stride; top-level member offsets alone cannot catch repacking
    # inside the array when the lit variant starts consuming these values.
    light_array = members[6]
    light_offsets = (0, 16, 28, 32, 44, 48)
    if (light_array.get("array") != [8] or light_array.get("array_stride") != 64
            or tuple(m["offset"] for m in info["types"][light_array["type"]]["members"]) != light_offsets):
        raise RuntimeError("SPIR-V forward light array disagrees with host layout")
    # Match each top-level variable by the numeric member suffix emitted by
    # SPIRV-Cross. Nested light fields have different names and offsets.
    section = dump.split("; Buffer Definitions:", 1)[-1].split("; Resource Bindings:", 1)[0]
    candidates = re.split(r"(?m)^; cbuffer ", section)
    model = [b for b in candidates if re.search(r"\bSize:\s*1260\b", b)]
    if len(model) != 1:
        raise RuntimeError("DXIL expected one stock ModelData block")
    if hull and not fragment:
        warp = [b for b in candidates if re.search(r"\bSize:\s*7152\b", b)]
        if len(warp) != 1 or not re.search(r"_m6\[441\]", warp[0]):
            raise RuntimeError("DXIL model warp lattice disagrees with native uniform storage")
        w = [b for b in info.get("ubos", []) if (b["set"], b["binding"]) == (1, 8)]
        if len(w) != 1 or w[0]["block_size"] != 7152:
            raise RuntimeError("Unexpected stock model warp block")
        m = info["types"][w[0]["type"]]["members"]
        if tuple(p["offset"] for p in m) != (0, 16, 32, 48, 64, 80, 96) or m[6].get("array_stride") != 16 or m[6].get("array") != [441]:
            raise RuntimeError("SPIR-V model warp samples disagree with native uniform storage")
    section = model[0]
    rows = re.findall(r"(?m)^;\s*.*?\b_\d+_m(\d+)(?:\[\d+\])?;[; ]*; Offset:\s*(\d+)", section)
    actual = {int(name): int(offset) for name, offset in rows}
    if actual != dict(enumerate(offsets)):
        raise RuntimeError("DXIL ModelData member offsets disagree with host layout")
    light_rows = re.findall(r"(?m)^;\s+(?:float\d*|int) _m(\d+);\s+; Offset:\s*(\d+)", section)
    expected_light_rows = {i: FORWARD_MODEL_OFFSETS[6] + offset for i, offset in enumerate(light_offsets)}
    if ({int(name): int(offset) for name, offset in light_rows} != expected_light_rows
            or not re.search(r"_\d+_m6\[8\];", section)):
        raise RuntimeError("DXIL forward light array disagrees with host layout")

def verify_direct_lens(info, dump, fragment, map_only=False, resolve=False):
    resources = {("b", 0, 2): 1}
    if not fragment:
        resources[("b", 1, 2)] = 1
    if fragment and not map_only:
        resources.update({("t", 160, 1): 1, ("s", 160, 1): 1})
        resources.update({("t", 96, 0): 1, ("s", 96, 0): 1})
        textures = sorted((t["set"], t["binding"], t["type"]) for t in info.get("textures", []))
        expected_textures = [(0, 3, "samplerCube"), (1, 5, "sampler2D")]
        if resolve:
            resources[("t", 192, 1)] = 1
            expected_textures.append((1, 6, "sampler2D"))
        if textures != expected_textures:
            raise RuntimeError("Direct lens cube/scene SRV shapes disagree with the native ABI")
    if dxil_contract(dump) != resources:
        raise RuntimeError("DXIL direct lens resources disagree with native bindings")
    offsets = (0, 4, 8, 12, *range(16, 209, 16), 720)
    bindings = {0: (736, offsets)}
    if not fragment:
        bindings[1] = (128, (0, 64))
    blocks = info.get("ubos", [])
    if {b["binding"] for b in blocks if b["set"] == 2} != bindings.keys() or len(blocks) != len(bindings):
        raise RuntimeError("Unexpected direct lens uniform blocks")
    for b in blocks:
        size, expected = bindings[b["binding"]]
        members = info["types"][b["type"]]["members"]
        if b["block_size"] != size or tuple(m["offset"] for m in members) != expected:
            raise RuntimeError("SPIR-V direct lens offsets disagree with host layout")
        if b["binding"] == 0 and (members[16].get("array") != [32] or members[16].get("array_stride") != 16):
            raise RuntimeError("SPIR-V direct lens history array disagrees with host layout")
        if b["binding"] == 1 and not all(m.get("matrix_stride") == 16 for m in members):
            raise RuntimeError("SPIR-V direct lens matrix stride disagrees with host layout")
    constants = dump.split("; Buffer Definitions:", 1)[-1].split("; Resource Bindings:", 1)[0]
    reflected = {}
    for _, kind, index, history, offset in re.findall(
            r"(?m)^;\s+(?:(row_major)\s+)?(float\w*) _\d+_m(\d+)(\[32\])?;\s+; Offset:\s*(\d+)", constants):
        reflected.setdefault(kind == "float4x4", {})[int(index)] = int(offset)
        if kind != "float4x4" and (bool(history) != (index == "16")):
            raise RuntimeError("DXIL direct lens history array disagrees with host layout")
    if reflected != {bool(i): dict(enumerate(expected)) for i, (_, expected) in bindings.items()}:
        raise RuntimeError("DXIL direct lens member offsets disagree with host layout")

def verify_batched_sprites(info, dump, signature, fragment, layered=False):
    resources = {("b", 0, 2): 1}
    resources.update({("t", 32, 1): 1, ("s", 32, 1): 1} if fragment else {("b", 1, 2): 1})
    if fragment and layered:
        resources[("t", 192, 1)] = 1
    if dxil_contract(dump) != resources:
        raise RuntimeError("DXIL batched sprite resources disagree with native bindings")
    bindings = {(2, 0): (24, (0, 16, 20), ("vec4", "float", "float")) if layered
                else (20, (0, 16), ("vec4", "float"))}
    if not fragment:
        bindings[(2, 1)] = (128, (0, 64), ("mat4", "mat4"))
    blocks = info.get("ubos", [])
    if {(b["set"], b["binding"]) for b in blocks} != bindings.keys() or len(blocks) != len(bindings):
        raise RuntimeError("Unexpected batched sprite uniform blocks")
    for b in blocks:
        size, offsets, types = bindings[b["set"], b["binding"]]
        members = info["types"][b["type"]]["members"]
        if (b["block_size"] != size or tuple(m["offset"] for m in members) != offsets
                or tuple(m["type"] for m in members) != types):
            raise RuntimeError("SPIR-V batched sprite uniforms disagree with host layout")
        if b["binding"] == 1 and not all(m.get("matrix_stride") == 16 for m in members):
            raise RuntimeError("SPIR-V batched sprite matrix stride disagrees with host layout")
    textures = sorted((t["set"], t["binding"], t["type"]) for t in info.get("textures", []))
    expected_textures = [(1, 1, "sampler2DArray")] if fragment else []
    if fragment and layered:
        expected_textures.append((1, 6, "sampler2D"))
    if textures != expected_textures:
        raise RuntimeError("SPIR-V batched sprite base map must be one texture array")
    constants = dump.split("; Buffer Definitions:", 1)[-1].split("; Resource Bindings:", 1)[0]
    rows = re.findall(r"(?m)^;\s+(?:row_major\s+)?(float\w*|int) _\d+_m(\d+);\s+; Offset:\s*(\d+)", constants)
    expected_rows = [("float4", "0", "0"), ("float", "1", "16")]
    if layered:
        expected_rows.append(("float", "2", "20"))
    if not fragment:
        expected_rows += [("float4x4", "0", "0"), ("float4x4", "1", "64")]
    if sorted(rows) != sorted(expected_rows):
        raise RuntimeError("DXIL batched sprite uniform offsets disagree with host layout")
    expected_inputs = {"texcoord0", "texcoord1"} if fragment else {"texcoord0", "texcoord1", "texcoord2"}
    if fragment and layered:
        expected_inputs.add("sv_position0")
    expected_outputs = {"sv_target0"} if fragment else {"texcoord0", "texcoord1", "sv_position0"}
    if (signature["in"].keys() != expected_inputs or signature["out"].keys() != expected_outputs
            or any(entry["mask"] != "xyzw" or entry["type"] != "float"
                   for stream in signature.values() for entry in stream.values())):
        raise RuntimeError("DXIL batched sprite signatures disagree with stock POSITION3/COLOR4/TEX_COORD4")


def verify_rocket_ui(info, dump, actual, signature, fragment):
    # Keep the stock ShaderLayout and host RocketData in lockstep.
    required = {("b", 0, 2): 1}
    if fragment:
        required.update({("t", 32, 1): 1, ("s", 32, 1): 1})
        textures = [(t["set"], t["binding"], t["type"]) for t in info.get("textures", [])]
        if textures != [(1, 1, "sampler2DArray")]:
            raise RuntimeError("Rocket UI expects one stock 2D-array texture")
    if actual != required:
        raise RuntimeError(f"DXIL Rocket UI bindings disagree with native root layout: {actual}")
    blocks = info.get("ubos", [])
    if len(blocks) != 1 or (blocks[0]["set"], blocks[0]["binding"], blocks[0]["block_size"]) != (2, 0, 84):
        raise RuntimeError("Unexpected Rocket UI constant block")
    members = info["types"][blocks[0]["type"]]["members"]
    offsets = (0, 64, 72, 76, 80)
    section = dump.split("; Buffer Definitions:", 1)[-1].split("; Resource Bindings:", 1)[0]
    rows = re.findall(r"(?m)^;\s*.*?\b_\d+_m(\d+);[; ]*; Offset:\s*(\d+)", section)
    if (tuple(m["offset"] for m in members) != offsets
            or {int(i): int(offset) for i, offset in rows} != dict(enumerate(offsets))):
        raise RuntimeError("Rocket UI constant offsets disagree with the native draw ABI")
    if not fragment:
        inputs = {name: (value["mask"], value["type"]) for name, value in signature["in"].items()}
        if inputs != {"texcoord0": ("xy", "float"), "texcoord1": ("xyzw", "float"), "texcoord2": ("xy", "float")}:
            raise RuntimeError(f"Unexpected D3D12 Rocket UI vertex inputs: {inputs}")

def verify_ui_media(group, info, dump, actual, signature, fragment):
    if group == "stock-nanovg":
        binding, block_size = 2, 188
        offsets = (0, 48, 96, 112, 128, 136, 144, 152, 156, 160, 164, 168, 172, 176, 184)
        texture_count = 1
    else:
        binding, block_size = (4, 64) if fragment else (1, 128)
        offsets = (0, 16) if fragment else (0, 64)
        texture_count = 3
    required = {("b", binding, 2): 1}
    if fragment:
        required.update({("t", 32, 1): texture_count, ("s", 32, 1): texture_count})
        textures = info.get("textures", [])
        if len(textures) != 1 or (textures[0]["set"], textures[0]["binding"], textures[0]["type"]) != (1, 1, "sampler2DArray"):
            raise RuntimeError(f"{group} does not use the expected stock image planes")
    blocks = info.get("ubos", [])
    if (actual != required or len(blocks) != 1
            or (blocks[0]["set"], blocks[0]["binding"], blocks[0]["block_size"]) != (2, binding, block_size)):
        raise RuntimeError(f"{group} bindings disagree with the native ABI")
    members = info["types"][blocks[0]["type"]]["members"]
    section = dump.split("; Buffer Definitions:", 1)[-1].split("; Resource Bindings:", 1)[0]
    rows = re.findall(r"(?m)^;\s*.*?\b_\d+_m(\d+)(?:\[\d+\])?;[; ]*; Offset:\s*(\d+)", section)
    if (tuple(m["offset"] for m in members) != offsets
            or {int(i): int(offset) for i, offset in rows} != dict(enumerate(offsets))):
        raise RuntimeError(f"{group} constant offsets disagree with the native ABI")
    if not fragment and set(signature["in"]) != {"texcoord0", "texcoord2"}:
        raise RuntimeError(f"{group} does not use the stock position and UV lanes")

def verify_table_post_effects(info, dump, actual, signature, fragment):
    required = {("b", 0, 2): 1, ("t", 32, 1): 1, ("s", 32, 1): 1} if fragment else {}
    if actual != required:
        raise RuntimeError("Table post-processing resources disagree with native fullscreen ABI")
    if not fragment:
        if any(i["system"] == "NONE" for i in signature["in"].values()):
            raise RuntimeError("Table post-processing needs a procedural fullscreen triangle")
        return
    blocks = info.get("ubos", [])
    textures = info.get("textures", [])
    if (len(blocks) != 1 or (blocks[0]["set"], blocks[0]["binding"], blocks[0]["block_size"]) != (2, 0, 84)
            or not any((t["set"], t["binding"], t["type"]) == (1, 1, "sampler2D") for t in textures)):
        raise RuntimeError("Table post-processing needs its 84-byte stock-plus-mask block and SDR image")
    offsets = (0, 4, 8, 12, 16, 20, 24, 28, 32, 44, 48, 60, 64, 76, 80)
    members = info["types"][blocks[0]["type"]]["members"]
    section = dump.split("; Buffer Definitions:", 1)[-1].split("; Resource Bindings:", 1)[0]
    dxil = re.findall(r"(?m)^;\s*.*?\b_\d+_m(\d+);[; ]*; Offset:\s*(\d+)", section)
    if (tuple(m["offset"] for m in members) != offsets or members[-1]["type"] != "uint"
            or {int(i): int(o) for i, o in dxil} != dict(enumerate(offsets))):
        raise RuntimeError("Table post-processing constant offsets disagree with native ABI")

def verify_ordinary_distortion(info, actual, signature, fragment):
    required = {("b", 0 if fragment else 1, 2): 1}
    if fragment:
        required.update({(kind, slot, 1): 1 for kind in ("s", "t") for slot in (32, 160)})
    blocks = info.get("ubos", [])
    if (actual != required or len(blocks) != 1 or
            (blocks[0]["set"], blocks[0]["binding"], blocks[0]["block_size"]) !=
            (2, 0 if fragment else 1, 12 if fragment else 128)):
        raise RuntimeError("Ordinary distortion resources disagree with native root layout")
    members = info["types"][blocks[0]["type"]]["members"]
    if tuple(m["offset"] for m in members) != ((0, 4, 8) if fragment else (0, 64)):
        raise RuntimeError("Ordinary distortion constants disagree with the native ABI")
    if not fragment and set(signature["in"]) != {"texcoord0", "texcoord1", "texcoord2"}:
        raise RuntimeError("Ordinary distortion requires stock position, color and UV lanes")

def verify_soft_particle(info, actual, signature, fragment, layered=False):
    required = {("b", 0 if fragment else 1, 2): 1}
    if fragment:
        required.update({(kind, slot, 1): 1 for kind in ("s", "t") for slot in (32, 128)})
        if layered:
            required[("t", 192, 1)] = 1
    blocks = info.get("ubos", [])
    if (actual != required or len(blocks) != 1 or
            (blocks[0]["set"], blocks[0]["binding"], blocks[0]["block_size"]) !=
            (2, 0 if fragment else 1, (32 if layered else 28) if fragment else 128)):
        raise RuntimeError("Soft particle resources disagree with the native ABI")
    members = info["types"][blocks[0]["type"]]["members"]
    if tuple(m["offset"] for m in members) != (((0, 4, 8, 12, 16, 20, 24, 28) if layered else (0, 4, 8, 12, 16, 20, 24)) if fragment else (0, 64)):
        raise RuntimeError("Soft particle constant offsets disagree with native ABI")
    if not fragment and set(signature["in"]) != {"texcoord0", "texcoord1", "texcoord2", "texcoord6"}:
        raise RuntimeError("Soft particles require stock position, color, UV and radius")

def dxil_signatures(dump):
    # Read the first signature tables (not the later PSV interpolation tables).
    block = dump.split("; Pipeline Runtime Information:",1)[0]
    result = {"in": {}, "out": {}}
    active = None
    seen = set()
    expression = re.compile(r"^;\s*(\w+)\s+(\d+)\s+([xyzw]+|N/A)\s+(\d+|N/A|oDepth\w*|oMask|oStencilRef)\s+(\w+)\s+(\w+)\b")
    for line in block.splitlines():
        if line.startswith("; Input signature:"):
            active = "in"
            seen.add(active)
        elif line.startswith("; Output signature:"):
            active = "out"
            seen.add(active)
        elif active and (match := expression.match(line)):
            name, index, mask, register, system, fmt = match.groups()
            result[active][name.lower() + index] = {"mask": mask, "register": register, "system": system, "type": fmt}
        elif active and re.match(r"^;\s*\w+\s+\d+\s+", line):
            raise RuntimeError(f"Unrecognized DXIL signature row: {line}")
    if seen != {"in", "out"}:
        raise RuntimeError("DXIL input/output signature tables were not found")
    return result

def compare_pair(vertex, pixel):
    mismatch = []
    for key, dst in pixel["in"].items():
        # These values are carried by the VS→PS signature. Rasterizer-only
        # inputs (e.g. SV_IsFrontFace and SV_SampleIndex) have no VS producer.
        if dst["system"] not in {"NONE", "POS", "CLIPDST", "CULLDST"}:
            continue
        src = vertex["out"].get(key)
        if (src is None or src["type"] != dst["type"] or src["system"] != dst["system"] or
                src["register"] != dst["register"] or not set(dst["mask"]).issubset(src["mask"])):
            mismatch.append(key)
    return mismatch


def shader_profile(stage, flags):
    model = "6_5" if "FSO_D3D12_FORWARD_RAY" in flags else "6_0"
    return ("vs_" if stage == "v" else "ps_") + model


def shader_source(root, name, flags):
    defines = "".join(f"#define {flag}\n" for flag in flags)
    if "FSO_D3D12_FORWARD_RAY" in flags:
        header = "#version 460\n#extension GL_EXT_ray_query : require\n#extension GL_ARB_separate_shader_objects : enable\n"
    else:
        header = "#version 450\n#extension GL_ARB_separate_shader_objects : enable\n"
    light_count = 1 if "FSO_D3D12_ONE_RT_SUN" in flags else 4
    header += f"#define GLOBAL_FAR_Z 1000000.0\n#define NUM_SHADOW_CASCADES 8\n#define MAX_RT_SHADOW_LIGHTS {light_count}\n"
    return header + defines + preprocess(expand(root, name, flags))

def shader_groups(root, include_stock):
    groups = [(key, f"{base}-v.sdr", f"{base}-f.sdr", flags) for key, (base, flags) in SHADERS.items()]
    groups.extend(PRESENTATION_STAGES)
    if include_stock:
        groups.extend(stock_stages(root))
    return groups

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--shaderc", default="libshaderc.so.1")
    p.add_argument("--spirv-cross", default="spirv-cross")
    p.add_argument("--dxc", default="dxc")
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--stock", action="store_true", help="Also compile one selected vertex/fragment permutation per shared stock shader")
    p.add_argument("--experimental-model-motion", action="store_true",
                   help="Include unpublished motion-output model variants (select individual --group pairs)")
    p.add_argument("--experimental-temporal-particle", action="store_true",
                   help="Include unpublished terminal soft-particle coverage pair")
    p.add_argument("--group", action="append", help="Only compile a named shader pair (repeat to select several)")
    p.add_argument("--require-all", action="store_true", help="Fail if any selected stage cannot translate or compile")
    args = p.parse_args()
    src = Path(__file__).resolve().parents[2] / "code/def_files/data/effects"
    args.out.mkdir(parents=True, exist_ok=True)
    compile_spirv = compiler(args.shaderc)
    status = {}
    groups = shader_groups(src, args.stock)
    if args.experimental_model_motion:
        groups.extend(MODEL_MOTION_STAGES)
    if args.experimental_temporal_particle:
        groups.append(("stock-particle-soft-temporal", "effect-v.sdr", "effect-f.sdr",
                       ("FSO_D3D12_PARTICLE_COLOR", "FSO_D3D12_PARTICLE_TEMPORAL")))
    names = [group for group, *_ in groups]
    duplicates = {name for name in names if names.count(name) > 1}
    if duplicates:
        p.error(f"duplicate shader group(s): {', '.join(sorted(duplicates))}")
    if args.group:
        missing = set(args.group) - {group for group, *_ in groups}
        if missing:
            p.error(f"unknown shader group(s): {', '.join(sorted(missing))}")
        groups = [item for item in groups if item[0] in args.group]
    for group, vertex, pixel, flags in groups:
        for name, stage, filename in (("v", 0, vertex), ("f", 1, pixel)):
            profile = shader_profile(name, flags)
            key = f"{group}-{name}"
            try:
                text = shader_source(src, filename, flags)
                spv, hlsl, dxil = [args.out / f"{key}.{ext}" for ext in ("spv", "hlsl", "dxil")]
                for path in (spv, hlsl, dxil):
                    path.unlink(missing_ok=True)
                spv.write_bytes(compile_spirv(text, key, stage))
                subprocess.run([args.spirv_cross, str(spv), "--hlsl", "--shader-model", "65" if profile.endswith("6_5") else "60", "--output", str(hlsl)],
                               check=True, text=True, capture_output=True)
                rewritten, bindings = remap_descriptors(hlsl.read_text(encoding="utf-8"))
                hlsl.write_text(rewritten, encoding="utf-8")
                subprocess.run([args.dxc, "-T", profile, "-E", "main", "-Fo", str(dxil), str(hlsl)],
                               check=True, text=True, capture_output=True)
                binary = dxil.read_bytes()
                if binary[:4] != b"DXBC":
                    raise RuntimeError("DXC did not emit a DXIL container")
                reflected = subprocess.run([args.spirv_cross, str(spv), "--reflect"],
                                           check=True, text=True, capture_output=True)
                reflection = json.loads(reflected.stdout)
                contract = reflected_contract(reflection)
                dump = subprocess.run([args.dxc, "-dumpbin", str(dxil)], check=True, text=True, capture_output=True).stdout
                actual = dxil_contract(dump)
                if any(k not in contract or contract[k]["count"] != n for k,n in actual.items()):
                    raise RuntimeError(f"DXIL descriptor binding disagrees with SPIR-V reflection: {actual}")
                registers = sorted(set(re.findall(r"register\(([^)]+)\)", hlsl.read_text(encoding="utf-8"))))
                motion_group = group.endswith("-motion")
                base_group = group[:-7] if motion_group else group
                if group.startswith("model-forward-") or group.startswith("model-deferred-diffuse-hdr"):
                    verify_forward_model_constants(reflection, dump, hull=base_group.endswith("-hull"), fragment=name == "f")
                    csm = "-csm" in group
                    ray = "FSO_D3D12_FORWARD_RAY" in flags
                    if ray and name == "f":
                        accel = reflection.get("acceleration_structures", [])
                        if (len(accel) != 1 or (accel[0]["set"], accel[0]["binding"]) != (0, 5)
                                or "Raytracing tier 1.1 features" not in dump
                                or "call void @dx.op.rayQuery_TraceRayInline" not in dump
                                or "call i1 @dx.op.rayQuery_Proceed" not in dump):
                            raise RuntimeError("Native forward ray variant lacks its stock AS or inline-ray instructions")
                    verify_forward_model_resources(actual, fragment=name == "f", hull=base_group.endswith("-hull"),
                                                   cloak=group.startswith("model-forward-"),
                                                   batched=base_group.endswith(("-batched", "-batched-hull")), csm=csm, ray=ray)
                    if csm or ray:
                        shadow = [b for b in reflection.get("ubos", []) if (b["set"], b["binding"]) == (0, 6)]
                        offsets = (0, 4, 8, 12, 16, 20, 24, 28, 32, 96, 108, 112, 624, 656, 688)
                        if len(shadow) != 1 or shadow[0]["block_size"] != 720 or tuple(m["offset"] for m in
                                reflection["types"][shadow[0]["type"]]["members"]) != offsets:
                            raise RuntimeError("Forward model CSM layout disagrees with stock cascade constants")
                        section = dump.split("; Buffer Definitions:", 1)[-1].split("; Resource Bindings:", 1)[0]
                        native = [b for b in re.split(r"(?m)^; cbuffer ", section) if re.search(r"\bSize:\s*720\b", b)]
                        if len(native) != 1 or tuple(int(v) for v in re.findall(
                                r"_m\d+(?:\[\d+\])?;\s*; Offset:\s*(\d+)", native[0])) != offsets:
                            raise RuntimeError("DXIL CSM layout disagrees with native cascade constants")
                        if csm and name == "f":
                            textures = {(t["set"], t["binding"]): t["type"] for t in reflection.get("textures", [])}
                            if textures.get((0, 2)) != "sampler2DArrayShadow" or textures.get((0, 7)) != "sampler2DArray":
                                raise RuntimeError("Forward CSM needs native comparison and raw arrays")
                if group in ("alcubierre-direct", "alcubierre-lens-map", "alcubierre-entry-map", "alcubierre-lens-resolve"):
                    verify_direct_lens(reflection, dump, fragment=name == "f",
                                       map_only=group in ("alcubierre-lens-map", "alcubierre-entry-map"),
                                       resolve=group == "alcubierre-lens-resolve")
                signature = dxil_signatures(dump)
                if name == "f":
                    expected_targets = None
                    if group.startswith("model-deferred-diffuse-hdr"):
                        expected_targets = 6 if motion_group else 5
                    elif group.startswith("model-forward-") and motion_group:
                        expected_targets = 2
                    if expected_targets is not None and set(signature["out"]) != {
                        f"sv_target{i}" for i in range(expected_targets)
                    }:
                        raise RuntimeError("D3D12 model color outputs disagree with the audited MRT layout")
                    if motion_group and expected_targets is not None:
                        motion_target = signature["out"][f"sv_target{expected_targets - 1}"]
                        if motion_target["mask"] != "xyzw" or motion_target["type"] != "float":
                            raise RuntimeError("D3D12 geometry motion needs RGBA: UV motion, inverse depth and coverage")
                if group == "stock-shadow-caster":
                    if name == "v":
                        expected = {("b", 6, 0): 1, ("b", 7, 1): 1, ("t", 96, 1): 1}
                        blocks = {(b["set"], b["binding"]): (b["block_size"], tuple(
                            m["offset"] for m in reflection["types"][b["type"]]["members"]))
                            for b in reflection.get("ubos", [])}
                        if actual != expected or blocks != {(0, 6): (64, (0,)),
                                                            (1, 7): (152, (0, 64, 128, 144, 148))}:
                            raise RuntimeError("Stock shadow caster constants disagree with native root layout")
                        transforms = reflection.get("ssbos", [])
                        if len(transforms) != 1 or not transforms[0].get("readonly") or (
                                reflection["types"][transforms[0]["type"]]["members"][0].get("array_stride") != 64):
                            raise RuntimeError("Stock caster needs the read-only matrix transform SRV")
                        dump_block = dump.split("; Buffer Definitions:", 1)[-1].split("; Resource Bindings:", 1)[0]
                        if sorted(int(x) for x in re.findall(r"_m\d+;\s*; Offset:\s*(\d+)", dump_block)) != [
                                0, 0, 64, 128, 144, 148]:
                            raise RuntimeError("DXIL shadow caster offsets disagree with std140")
                        if set(signature["in"]) != {"texcoord0", "texcoord5"} or set(signature["out"]) != {
                                "sv_position0", "sv_clipdistance0"}:
                            raise RuntimeError("Stock caster requires POSITION, MODEL_ID and native clip distance")
                    elif actual or signature["in"] or signature["out"]:
                        raise RuntimeError("Stock caster pixel stage must be depth-only")
                if group == "deferred-directional-csm":
                    expected = {("b", 0, 0): 1, ("b", 1, 0): 1, ("b", 6, 0): 1,
                                ("t", 32, 1): 4, ("s", 32, 1): 4,
                                ("t", 64, 0): 1, ("s", 64, 0): 1, ("t", 224, 0): 1, ("s", 224, 0): 1} if name == "f" else {}
                    if actual != expected:
                        raise RuntimeError("Native directional CSM resources disagree with stock bindings")
                    if name == "f":
                        shadow = [b for b in reflection.get("ubos", []) if (b["set"], b["binding"]) == (0, 6)]
                        offsets = (0, 4, 8, 12, 16, 20, 24, 28, 32, 96, 108, 112, 624, 656, 688)
                        if len(shadow) != 1 or shadow[0]["block_size"] != 720 or tuple(m["offset"] for m in
                                reflection["types"][shadow[0]["type"]]["members"]) != offsets:
                            raise RuntimeError("Directional CSM uniform layout disagrees with native caster/receiver")
                        dump_block = dump.split("; Buffer Definitions:", 1)[-1].split("; Resource Bindings:", 1)[0]
                        layout = [b for b in re.split(r"(?m)^; cbuffer ", dump_block) if re.search(r"\bSize:\s*720\b", b)]
                        if len(layout) != 1 or tuple(int(v) for v in re.findall(
                                r"_m\d+(?:\[\d+\])?;\s*; Offset:\s*(\d+)", layout[0])) != offsets:
                            raise RuntimeError("DXIL directional CSM constants disagree with stock cascade layout")
                        textures = {(t["set"], t["binding"]): t["type"] for t in reflection.get("textures", [])}
                        if textures.get((0, 2)) != "sampler2DArrayShadow" or textures.get((0, 7)) != "sampler2DArray":
                            raise RuntimeError("Directional CSM needs compare and raw array sampling")
                if group == "deferred-directional-ray-visibility":
                    expected = {("b", 0, 0): 1, ("b", 1, 0): 1, ("t", 32, 1): 4,
                                ("s", 32, 1): 4, ("t", 64, 1): 1} if name == "f" else {}
                    if actual != expected:
                        raise RuntimeError("D3D12 directional ray visibility disagrees with the native root layout")
                    if name == "f":
                        result = signature["out"].get("sv_target0", {})
                        if (set(signature["out"]) != {"sv_target0"} or result.get("type") != "float"
                                or result.get("mask") != "xyzw" or set(signature["in"]) != {"sv_position0"}
                                or "call %dx.types.ResRet.f32 @dx.op.textureLoad.f32" not in dump):
                            raise RuntimeError("Directional ray visibility requires unfiltered loads and one stock float4 output")
                if group in ("deferred-ambient", "deferred-ambient-ray-ao", "deferred-directional"):
                    count = 3 if group.startswith("deferred-ambient") else 4
                    expected = {("b", 0, 0): 1, ("b", 1, 0): 1, ("t", 32, 1): count, ("s", 32, 1): count} if name == "f" else {}
                    if name == "f" and group == "deferred-ambient-ray-ao":
                        expected[("t", 64, 1)] = 1
                    if actual != expected:
                        raise RuntimeError("D3D12 deferred ambient resources disagree with native root layout")
                if group in ("environment-irradiance", "deferred-ambient-environment", "deferred-ambient-environment-ray-ao"):
                    expected = {}
                    if name == "f" and group == "environment-irradiance":
                        expected = {("t", 32, 1): 1, ("s", 32, 1): 1, ("b", 0, 2): 1}
                        blocks = reflection.get("ubos", [])
                        if len(blocks) != 1 or blocks[0]["block_size"] != 4 or tuple(
                                m["offset"] for m in reflection["types"][blocks[0]["type"]]["members"]) != (0,):
                            raise RuntimeError("Irradiance face constant differs from the native CBV")
                    elif name == "f":
                        expected = {("b", 0, 0): 1, ("b", 1, 0): 1, ("b", 1, 2): 1,
                                    ("t", 32, 1): 4, ("s", 32, 1): 4,
                                    ("t", 96, 0): 1, ("s", 96, 0): 1,
                                    ("t", 128, 0): 1, ("s", 128, 0): 1}
                        if group == "deferred-ambient-environment-ray-ao":
                            expected[("t", 64, 1)] = 1
                        matrix = [b for b in reflection.get("ubos", []) if b["set"] == 2 and b["binding"] == 1]
                        if len(matrix) != 1 or matrix[0]["block_size"] != 128 or tuple(
                                m["offset"] for m in reflection["types"][matrix[0]["type"]]["members"]) != (0, 64):
                            raise RuntimeError("Environment matrix layout differs from stock matrix_uniforms")
                    if name == "f":
                        cubes = {(t["set"], t["binding"]) for t in reflection.get("textures", [])
                                 if t["type"] == "samplerCube"}
                        if cubes != ({(1, 1)} if group == "environment-irradiance" else {(0, 3), (0, 4)}):
                            raise RuntimeError("Irradiance/environment input must use stock cube descriptors")
                    if actual != expected:
                        raise RuntimeError("D3D12 irradiance/environment resources disagree with native root layout")
                if group.endswith("-ray-ao") and name == "f":
                    target = signature["out"].get("sv_target0", {})
                    if (set(signature["out"]) != {"sv_target0"} or target.get("mask") != "xyzw"
                            or target.get("type") != "float" or set(signature["in"]) != {"sv_position0"}
                            or "call %dx.types.ResRet.f32 @dx.op.textureLoad.f32" not in dump):
                        raise RuntimeError("D3D12 ray AO ambient requires unfiltered visibility and one stock float4 output")
                if group in ("deferred-point", "deferred-point-ray-visibility", "deferred-cone",
                             "deferred-cone-ray-visibility", "deferred-tube", "deferred-tube-ray-visibility"):
                    expected = {("b", 0, 0): 1, ("b", 1, 2): 1}
                    if name == "f":
                        expected.update({("b", 1, 0): 1, ("t", 32, 1): 4, ("s", 32, 1): 4})
                        if group in ("deferred-point-ray-visibility", "deferred-cone-ray-visibility", "deferred-tube-ray-visibility"):
                            expected[("t", 64, 1)] = 1
                            color = signature["out"].get("sv_target0", {})
                            if (set(signature["out"]) != {"sv_target0"} or color.get("mask") != "xyzw"
                                    or color.get("type") != "float" or "sv_position0" not in signature["in"]
                                    or "call %dx.types.ResRet.f32 @dx.op.textureLoad.f32" not in dump):
                                raise RuntimeError("D3D12 local ray visibility requires an unfiltered load and stock float4 output")
                    if actual != expected:
                        raise RuntimeError("D3D12 deferred point resources disagree with native root layout")
                if group == "stock-rocket_ui":
                    verify_rocket_ui(reflection, dump, actual, signature, fragment=name == "f")
                if group in ("stock-nanovg", "stock-video-yuv"):
                    verify_ui_media(group, reflection, dump, actual, signature, fragment=name == "f")
                if group == "stock-shield_decal":
                    expected = {("b", 0, 2): 1}
                    if name == "v":
                        expected[("b", 1, 2)] = 1
                        if set(signature["in"]) != {"texcoord0", "texcoord3"}:
                            raise RuntimeError("Shield vertex input does not match stock position and normal")
                    else:
                        expected.update({("t", 32, 1): 1, ("s", 32, 1): 1})
                    if actual != expected:
                        raise RuntimeError("Shield impact binding does not match native layout")
                    offsets = {0: (0, 64, 128, 140, 144, 160), 1: (0, 64)}
                    for block in reflection.get("ubos", []):
                        members = reflection["types"][block["type"]]["members"]
                        if block["set"] != 2 or tuple(m["offset"] for m in members) != offsets.get(block["binding"]):
                            raise RuntimeError("Stock shield block ABI mismatch")
                if group.startswith("scene-decal-"):
                    expected = {("b", 2, 1): 1}
                    if name == "f":
                        expected.update({("b", 3, 2): 1, ("t", 32, 1): 3, ("s", 32, 1): 3, ("t", 128, 1): 1})
                        if group.endswith("-normal"):
                            expected[("t", 192, 1)] = 1
                        if set(signature["out"]) != {f"sv_target{i}" for i in range(6)}:
                            raise RuntimeError("Decal requires six stock color outputs with native masks")
                    elif set(signature["in"]) != {"texcoord0", *(f"texcoord{i}" for i in range(8, 12))}:
                        raise RuntimeError("Decal vertex adapter expects stock box and instance inputs")
                    if actual != expected:
                        raise RuntimeError("Stock decal resources disagree with native layout")
                    layouts = {(1, 2): (0,64,128,192,256), (2, 3): (0,4,8,12,16)}
                    for block in reflection.get("ubos", []):
                        if tuple(m["offset"] for m in reflection["types"][block["type"]]["members"]) != layouts.get((block["set"], block["binding"])):
                            raise RuntimeError("Stock decal uniform offsets disagree with host layout")
                if group.startswith("scene-volumetric-"):
                    expected = {("b", 0, 2): 1, ("t", 32, 1): 2, ("s", 32, 1): 2,
                                ("t", 128, 1): 1, ("s", 128, 1): 1,
                                ("t", 160, 1): 1, ("s", 160, 1): 1} if name == "f" else {}
                    if name == "f" and group.endswith("noise"):
                        expected.update({("t", 192, 1): 1, ("s", 192, 1): 1})
                    if actual != expected:
                        raise RuntimeError("Volumetric resources differ from native stock layout")
                    if name == "f":
                        volumes = sorted((t["binding"], t["type"]) for t in reflection.get("textures", [])
                                         if t["binding"] in (5, 6))
                        if volumes != ([(5, "sampler3D"), (6, "sampler3D")] if group.endswith("noise") else [(5, "sampler3D")]):
                            raise RuntimeError("Volumetric density/noise bindings must be Texture3D")
                        blocks = reflection.get("ubos", [])
                        offsets = (0,64,128,140,144,156,160,172,176,188,192,204,208,
                                   220,224,228,232,236,240,252,256,260,264,268,272,276)
                        if len(blocks) != 1 or blocks[0]["block_size"] != 280 or tuple(
                                m["offset"] for m in reflection["types"][blocks[0]["type"]]["members"]) != offsets:
                            raise RuntimeError("Volumetric stock uniform ABI differs from native")
                if group == "scene-lightshafts":
                    expected = {("b", 0, 2): 1, ("t", 32, 1): 1, ("s", 32, 1): 1,
                                ("t", 128, 1): 1, ("s", 128, 1): 1} if name == "f" else {}
                    if actual != expected:
                        raise RuntimeError("Stock lightshaft bindings differ from native point-sampled depth inputs")
                    if name == "f":
                        blocks = reflection.get("ubos", [])
                        if len(blocks) != 1 or blocks[0]["block_size"] != 36 or tuple(
                                m["offset"] for m in reflection["types"][blocks[0]["type"]]["members"]) != (0, 8, 12, 16, 20, 24, 28, 32):
                            raise RuntimeError("Stock lightshaft constants differ from native host layout")
                if group == "scene-fog-depth":
                    expected = {("b", 0, 2): 1, ("t", 32, 1): 1, ("s", 32, 1): 1,
                                ("t", 128, 1): 1, ("s", 128, 1): 1} if name == "f" else {}
                    if actual != expected:
                        raise RuntimeError("Deferred scene fog bindings differ from native fullscreen depth input")
                    if name == "f":
                        blocks = reflection.get("ubos", [])
                        if len(blocks) != 1 or blocks[0]["block_size"] != 36 or tuple(
                                m["offset"] for m in reflection["types"][blocks[0]["type"]]["members"]) != (0, 12, 16, 20, 24, 28, 32):
                            raise RuntimeError("Deferred scene fog constants differ from stock host layout")
                if group.startswith("scene-bloom-"):
                    expected = {("t", 32, 1): 1, ("s", 32, 1): 1} if name == "f" else {}
                    if name == "f" and not group.endswith("-bright"):
                        expected[("b", 0, 2)] = 1
                        blocks = reflection.get("ubos", [])
                        if len(blocks) != 1 or tuple(
                                m["offset"] for m in reflection["types"][blocks[0]["type"]]["members"][:2]) != (0, 4):
                            raise RuntimeError("DXIL bloom constants disagree with native block")
                    if actual != expected:
                        raise RuntimeError("DXIL bloom resources disagree with native fullscreen layout")
                if group in ("scene-gamma", "scene-gamma-hdr10"):
                    expected = {("t", 32, 1): 1, ("s", 32, 1): 1, ("b", 0, 2): 1} if name == "f" else {}
                    if actual != expected:
                        raise RuntimeError("DXIL gamma resources disagree with native fullscreen layout")
                    if name == "f":
                        blocks = reflection.get("ubos", [])
                        if len(blocks) != 1 or tuple(
                                (m["type"], m["offset"]) for m in reflection["types"][blocks[0]["type"]]["members"][:3]
                        ) != (("float", 0), ("float", 4), ("float", 8)):
                            raise RuntimeError("Stock gamma constants disagree with host luminance parameters")
                        section = dump.split("; Buffer Definitions:", 1)[-1].split("; Resource Bindings:", 1)[0]
                        if tuple(map(int, re.findall(r"float\s+\w+_m[012];\s*; Offset:\s*(\d+)", section))) != (0, 4, 8):
                            raise RuntimeError("DXIL gamma constants disagree with stock luminance parameters")
                if group.startswith("scene-fxaa-"):
                    expected = {("t", 32, 1): 1, ("s", 32, 1): 1} if name == "f" else {}
                    if name == "f" and group not in ("scene-fxaa-luma", "scene-fxaa-luma-hdr"):
                        expected[("b", 0, 2)] = 1
                        blocks = reflection.get("ubos", [])
                        if len(blocks) != 1 or blocks[0]["block_size"] != 16 or tuple(
                                m["offset"] for m in reflection["types"][blocks[0]["type"]]["members"]) != (0, 4, 8, 12):
                            raise RuntimeError("DXIL FXAA dimensions disagree with native data")
                    if actual != expected:
                        raise RuntimeError("DXIL FXAA inputs disagree with native fullscreen layout")
                if group == "distortion-thruster":
                    required = {("b", 0, 2): 1}
                    if name == "v":
                        required[("b", 1, 2)] = 1
                        if set(signature["in"]) != {"texcoord0", "texcoord1", "texcoord2", "texcoord6"}:
                            raise RuntimeError("Stock thruster distortion requires radius input")
                    else:
                        required.update({(kind, slot, 1): 1 for kind in ("s", "t") for slot in (32, 160, 192)})
                    if actual != required:
                        raise RuntimeError("Stock thruster distortion root layout differs from audited shader")
                if group == "scene-table-post-effects":
                    verify_table_post_effects(reflection, dump, actual, signature, fragment=name == "f")
                if group == "distortion-ordinary":
                    verify_ordinary_distortion(reflection, actual, signature, fragment=name == "f")
                if group in ("stock-particle-soft", "stock-particle-soft-layer", "stock-particle-soft-temporal"):
                    verify_soft_particle(reflection, actual, signature, fragment=name == "f",
                                         layered=group.endswith("-layer"))
                    if group.endswith("-temporal") and name == "f":
                        targets = signature["out"]
                        if set(targets) != {"sv_target0", "sv_target1", "sv_target2"} or any(
                                target["type"] != "float" or target["mask"] != "xyzw" for target in targets.values()):
                            raise RuntimeError("Temporal particles need exact color and two alpha-coverage outputs")
                if group in ("batched-sprites-color", "batched-sprites-layer"):
                    verify_batched_sprites(reflection, dump, signature, fragment=name == "f", layered=group == "batched-sprites-layer")
                if group in ("alcubierre-direct", "alcubierre-lens-resolve"):
                    if name == "v" and set(signature["in"]) != {"texcoord2"}:
                        raise RuntimeError("DXIL direct lens vertex input must be stock TEX_COORD4")
                    if name == "f" and "sv_depth0" not in signature["out"]:
                        raise RuntimeError("DXIL direct lens fragment shader must write entry depth")
                if group in ("alcubierre-lens-map", "alcubierre-entry-map"):
                    if name == "v" and set(signature["in"]) != {"texcoord2"}:
                        raise RuntimeError("DXIL lens-map vertex input must be stock TEX_COORD4")
                    if name == "f" and set(signature["out"]) != {"sv_target0"}:
                        raise RuntimeError("DXIL lens-map pass must only write its transport target")
                if group == "private-xr-hud-mrt" and name == "f":
                    targets = signature["out"]
                    if set(targets) != {"sv_target0", "sv_target1"} or any(
                            item.get("type") != "float" or item.get("mask") != "xyzw" for item in targets.values()):
                        raise RuntimeError("DXIL private XR HUD output must duplicate stock RGBA to both color targets")
                if name == "v" and "sv_position0" not in signature["out"]:
                    raise RuntimeError("DXIL vertex signature lacks SV_Position")
                status[key] = {"dxil_bytes": len(binary), "sha256": hashlib.sha256(binary).hexdigest(),
                               "source_sha256": hashlib.sha256(text.encode("utf-8")).hexdigest(), "profile": profile,
                               "registers": registers, "resource_remap": bindings,
                               "resource_contract": [contract[k] for k in sorted(actual)],
                               "signature": signature}
                print(f"PASS {key} ({dxil.stat().st_size} bytes)")
            except (RuntimeError, subprocess.CalledProcessError) as error:
                details = error.stderr if isinstance(error, subprocess.CalledProcessError) else str(error)
                status[key] = {"error": details}
                print(f"FAIL {key}: {details}")
    pairs = {}
    for group, *_ in groups:
        v, p = status[group + "-v"], status[group + "-f"]
        if "signature" in v and "signature" in p:
            mismatches = compare_pair(v["signature"], p["signature"])
            pairs[group] = mismatches
            if mismatches:
                print(f"PAIR MISMATCH {group}: {', '.join(mismatches)}")
    (args.out / "shader-probe.json").write_text(json.dumps(status, indent=2) + "\n")
    (args.out / "pair-probe.json").write_text(json.dumps(pairs, indent=2) + "\n")
    return int(args.require_all and (any("error" in v for v in status.values()) or any(pairs.values())))

if __name__ == "__main__":
    raise SystemExit(main())
