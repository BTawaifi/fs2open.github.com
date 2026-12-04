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

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--shaderc", default="libshaderc.so.1")
    p.add_argument("--spirv-cross", default="spirv-cross")
    p.add_argument("--dxc", default="dxc")
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--require-all", action="store_true", help="Fail if a tested shader variant cannot be compiled or linked")
    args = p.parse_args()
    src = Path(__file__).resolve().parents[2] / "code/def_files/data/effects"
    args.out.mkdir(parents=True, exist_ok=True)
    compile_spirv = compiler(args.shaderc)
    status = {}
    for group, (filename, flags) in SHADERS.items():
        for name, stage, profile in (("v", 0, "vs_6_0"), ("f", 1, "ps_6_0")):
            key = f"{group}-{name}"
            try:
                defines = "".join(f"#define {flag}\n" for flag in flags)
                header = "#version 450\n#extension GL_ARB_separate_shader_objects : enable\n"
                header += "#define GLOBAL_FAR_Z 1000000.0\n#define NUM_SHADOW_CASCADES 4\n#define MAX_RT_SHADOW_LIGHTS 16\n"
                text = header + defines + preprocess(expand(src, f"{filename}-{name}.sdr", flags))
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
                registers = sorted(set(re.findall(r"register\(([^)]+)\)", hlsl.read_text(encoding="utf-8"))))
                status[key] = {"dxil_bytes": dxil.stat().st_size, "registers": registers, "resource_remap": bindings}
                print(f"PASS {key} ({dxil.stat().st_size} bytes)")
            except (RuntimeError, subprocess.CalledProcessError) as error:
                details = error.stderr if isinstance(error, subprocess.CalledProcessError) else str(error)
                status[key] = {"error": details}
                print(f"FAIL {key}: {details}")
    (args.out / "shader-probe.json").write_text(json.dumps(status, indent=2) + "\n")
    return int(args.require_all and any("error" in v for v in status.values()))

if __name__ == "__main__":
    raise SystemExit(main())
