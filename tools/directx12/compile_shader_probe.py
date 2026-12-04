#!/usr/bin/env python3
"""Build selected unchanged FSO shaders into DXIL; this is not a runtime shader compiler."""
import argparse
import ctypes as c
import json
from pathlib import Path
import re
import subprocess

SHADERS = {
    "lens": ("effect-distort", ("FLAG_ALCUBIERRE",)),
    "particle-layer": ("effect", ("FLAG_ALCUBIERRE_LAYER",)),
    "bitmap-layer": ("batched", ("FLAG_ALCUBIERRE_LAYER",)),
    # The engine uses SMALL for normal materials. LARGE keeps the branchable material
    # controls in the compiled shader and exercises a separate uniform variant.
    "model-small": ("main", ("MODEL_SDR_FLAG_HULL_OPTICS", "MODEL_SDR_FLAG_LIGHT", "MODEL_SDR_FLAG_DIFFUSE", "MODEL_SDR_FLAG_HDR")),
    "model-large": ("main", ("LARGE_SHADER",)),
}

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
        elif kind == "MSAA_RESOLVE":
            flags = ("SAMPLES_4",)
        yield "stock-" + kind.lower(), vertex, pixel, flags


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
    lib = c.CDLL(path)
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
               "ssbos":"t", "images":"u"}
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

def dxil_signatures(dump):
    # Read the first signature tables (not the later PSV interpolation tables).
    block = dump.split("; Pipeline Runtime Information:",1)[0]
    result = {"in": {}, "out": {}}
    active = None
    expression = re.compile(r"^;\s*(\w+)\s+(\d+)\s+([xyzw]+|N/A)\s+(?:\d+|N/A)\s+(\w+)\s+(\w+)")
    for line in block.splitlines():
        if line.startswith("; Input signature:"):
            active = "in"
        elif line.startswith("; Output signature:"):
            active = "out"
        elif active and (match := expression.match(line)):
            name,index,mask,system,fmt = match.groups()
            result[active][name.lower()+index] = {"mask": mask, "system": system, "type": fmt}
    return result

def compare_pair(vertex, pixel):
    mismatch = []
    for key, dst in pixel["in"].items():
        if dst["system"] != "NONE":
            continue
        src = vertex["out"].get(key)
        if src is None or src["type"] != dst["type"] or not set(dst["mask"]).issubset(src["mask"]):
            mismatch.append(key)
    return mismatch


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--shaderc", default="libshaderc.so.1")
    p.add_argument("--spirv-cross", default="spirv-cross")
    p.add_argument("--dxc", default="dxc")
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--stock", action="store_true", help="Also compile one selected vertex/fragment permutation per shared stock shader")
    p.add_argument("--require-all", action="store_true", help="Fail if any selected stage cannot translate or compile")
    args = p.parse_args()
    src = Path(__file__).resolve().parents[2] / "code/def_files/data/effects"
    args.out.mkdir(parents=True, exist_ok=True)
    compile_spirv = compiler(args.shaderc)
    status = {}
    groups = [(key, f"{base}-v.sdr", f"{base}-f.sdr", flags) for key, (base, flags) in SHADERS.items()]
    if args.stock:
        groups.extend(stock_stages(src))
    for group, vertex, pixel, flags in groups:
        for name, stage, profile, filename in (("v", 0, "vs_6_0", vertex), ("f", 1, "ps_6_0", pixel)):
            key = f"{group}-{name}"
            try:
                defines = "".join(f"#define {flag}\n" for flag in flags)
                header = "#version 450\n#extension GL_ARB_separate_shader_objects : enable\n"
                header += "#define GLOBAL_FAR_Z 1000000.0\n#define NUM_SHADOW_CASCADES 8\n#define MAX_RT_SHADOW_LIGHTS 4\n"
                text = header + defines + preprocess(expand(src, filename, flags))
                spv, hlsl, dxil = [args.out / f"{key}.{ext}" for ext in ("spv", "hlsl", "dxil")]
                for path in (spv, hlsl, dxil):
                    path.unlink(missing_ok=True)
                spv.write_bytes(compile_spirv(text, key, stage))
                subprocess.run([args.spirv_cross, str(spv), "--hlsl", "--shader-model", "60", "--output", str(hlsl)],
                               check=True, text=True, capture_output=True)
                rewritten, bindings = remap_descriptors(hlsl.read_text(encoding="utf-8"))
                hlsl.write_text(rewritten, encoding="utf-8")
                subprocess.run([args.dxc, "-T", profile, "-E", "main", "-Fo", str(dxil), str(hlsl)],
                               check=True, text=True, capture_output=True)
                if dxil.read_bytes()[:4] != b"DXBC":
                    raise RuntimeError("DXC did not emit a DXIL container")
                reflected = subprocess.run([args.spirv_cross, str(spv), "--reflect"],
                                           check=True, text=True, capture_output=True)
                contract = reflected_contract(json.loads(reflected.stdout))
                dump = subprocess.run([args.dxc, "-dumpbin", str(dxil)], check=True, text=True, capture_output=True).stdout
                actual = dxil_contract(dump)
                if any(k not in contract or contract[k]["count"] != n for k,n in actual.items()):
                    raise RuntimeError(f"DXIL descriptor binding disagrees with SPIR-V reflection: {actual}")
                registers = sorted(set(re.findall(r"register\(([^)]+)\)", hlsl.read_text(encoding="utf-8"))))
                status[key] = {"dxil_bytes": dxil.stat().st_size, "registers": registers, "resource_remap": bindings,
                               "resource_contract": [contract[k] for k in sorted(actual)],
                               "signature": dxil_signatures(dump)}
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
