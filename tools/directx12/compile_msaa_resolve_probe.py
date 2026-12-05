#!/usr/bin/env python3
"""Build and audit only the Direct3D 12 stock deferred MSAA resolve stages."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile

from compile_shader_probe import (
    compare_pair, compiler, dxil_contract, dxil_signatures, reflected_contract,
    remap_descriptors, shader_source,
)
from emit_shader_pack import check_dxil


def run(*args):
    return subprocess.run(args, check=True, text=True, capture_output=True).stdout


def compile_stage(args, source, scratch, shaderc, count, fragment):
    label = f"stock-msaa-resolve-{count}-{'f' if fragment else 'v'}"
    filename = "msaa-f.sdr" if fragment else "post-v.sdr"
    flags = ("FSO_D3D12_MSAA_RESOLVE", "FSO_D3D12_TOP_LEFT_FULLSCREEN", f"SAMPLES_{count}")
    text = shader_source(source, filename, flags)
    profile = "ps_6_0" if fragment else "vs_6_0"
    spv, hlsl, dxil = [scratch / f"{label}.{ext}" for ext in ("spv", "hlsl", "dxil")]
    spv.write_bytes(shaderc(text, label, int(fragment)))
    run(args.spirv_cross, str(spv), "--hlsl", "--shader-model", "60", "--output", str(hlsl))
    rewritten, _ = remap_descriptors(hlsl.read_text(encoding="utf-8"))
    hlsl.write_text(rewritten, encoding="utf-8")
    run(args.dxc, "-T", profile, "-E", "main", "-Fo", str(dxil), str(hlsl))
    binary = dxil.read_bytes()
    if not binary.startswith(b"DXBC") or not check_dxil(binary, profile):
        raise ValueError(f"{label}: invalid DXIL shader")
    dump = run(args.dxc, "-dumpbin", str(dxil))
    info = json.loads(run(args.spirv_cross, str(spv), "--reflect"))
    signature = dxil_signatures(dump)
    actual = dxil_contract(dump)
    reflected = {key: value["count"] for key, value in reflected_contract(info).items()}
    if fragment:
        constants, textures = info.get("ubos", []), info.get("textures", [])
        if (len(constants) != 1 or (constants[0]["set"], constants[0]["binding"], constants[0]["block_size"]) != (2, 0, 8)
                or len(textures) != 1 or (textures[0]["set"], textures[0]["binding"], textures[0]["type"],
                                         textures[0].get("array")) != (1, 1, "sampler2DMS", [6])):
            raise ValueError(f"{label}: wrong stock multisample texture and constants interface")
        members = info["types"][constants[0]["type"]]["members"]
        definitions = dump.split("; Buffer Definitions:", 1)[-1].split("; Resource Bindings:", 1)[0]
        if ([(field["type"], field["offset"]) for field in members] != [("int", 0), ("float", 4)]
                or re.findall(r"(?m)^;\s*(int|float)\s+\w+_m[01];\s*; Offset:\s*(\d+)", definitions)
                != [("int", "0"), ("float", "4")]):
            raise ValueError(f"{label}: stock resolve constants moved")
        expected = {("b", 0, 2): 1, ("t", 32, 1): 6}
        # Combined GLSL sampler2DMS reflects a sampler, but texelFetch emits
        # Texture2DMS.Load without a D3D12 sampler descriptor.
        if actual != expected or reflected != {**expected, ("s", 32, 1): 6}:
            raise ValueError(f"{label}: invalid D3D12 MSAA descriptor layout")
        if not re.search(r"(?m)^;\s*\w+\s+texture\s+f32\s+2dMS\s+T0\s+t32,space1\s+6\b", dump):
            raise ValueError(f"{label}: DXIL resource array is not Texture2DMS")
        sample_loads = re.findall(r"@dx\.op\.textureLoad\.f32\(i32 66, %dx\.types\.Handle [^,]+, i32 (%\d+),", dump)
        if max(Counter(sample_loads).values(), default=0) < 6:
            raise ValueError(f"{label}: expected six material/depth loads sharing the same sample index")
        outputs = {f"sv_target{i}": {"mask": "xyzw", "system": "TARGET", "type": "float"} for i in range(5)}
        outputs["sv_depth0"] = {"mask": "N/A", "system": "DEPTH", "type": "float"}
        if signature["out"] != outputs:
            raise ValueError(f"{label}: expected five color outputs and native writable depth")
    elif (actual or reflected or signature["in"] != {"sv_vertexid0": {"mask": "x", "system": "VERTID", "type": "uint"}}
          or signature["out"].get("sv_position0") != {"mask": "xyzw", "system": "POS", "type": "float"}):
        raise ValueError(f"{label}: invalid procedural fullscreen triangle")
    return label, binary, signature, {
        "samples": count, "dxil_sha256": hashlib.sha256(binary).hexdigest(),
        "source_sha256": hashlib.sha256(text.encode("utf-8")).hexdigest(),
        "profile": profile, "bindings": [(*key, value) for key, value in sorted(actual.items())],
    }


def write_header(header, records):
    header.parent.mkdir(parents=True, exist_ok=True)
    lines = ["// Generated from audited repository MSAA shaders.", "namespace private_msaa_data {"]
    for name, blob, _, record in records:
        samples = record["samples"]
        stage = "vs" if name.endswith("-v") else "ps"
        lines += [f"// DXIL SHA-256: {record['dxil_sha256']}",
                  f"alignas(16) constexpr unsigned char {stage}{samples}[] = {{"]
        lines += ["    " + ", ".join(f"0x{b:02x}" for b in blob[i:i + 24]) + ","
                  for i in range(0, len(blob), 24)]
        lines.append("};")
    lines.append("}")
    with tempfile.TemporaryDirectory(dir=header.parent, prefix="fso-private-msaa-") as directory:
        staged = Path(directory) / "verified.h"
        staged.write_text("\n".join(lines) + "\n", encoding="utf-8")
        staged.replace(header)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--embedded-header", type=Path)
    parser.add_argument("--shaderc", default="libshaderc.so.1")
    parser.add_argument("--spirv-cross", default="spirv-cross")
    parser.add_argument("--dxc", default="dxc")
    args = parser.parse_args()
    if not args.out and not args.embedded_header:
        parser.error("choose --out, --embedded-header, or both")
    source = Path(__file__).resolve().parents[2] / "code/def_files/data/effects"
    try:
        shaderc = compiler(args.shaderc)
        records = []
        with tempfile.TemporaryDirectory(prefix="fso-msaa-resolve-") as directory:
            for count in (4, 8, 16):
                vertex = compile_stage(args, source, Path(directory), shaderc, count, False)
                fragment = compile_stage(args, source, Path(directory), shaderc, count, True)
                if compare_pair(vertex[2], fragment[2]):
                    raise ValueError(f"MSAA {count}x: shader I/O pair disagrees")
                records.extend((vertex, fragment))
        if args.out:
            args.out.mkdir(parents=True, exist_ok=True)
            for name, code, _, _ in records:
                (args.out / f"{name}.dxil").write_bytes(code)
            (args.out / "msaa-resolve-probe.json").write_text(json.dumps(
                {name: record for name, _, _, record in records}, indent=2) + "\n", encoding="utf-8")
        if args.embedded_header:
            write_header(args.embedded_header, records)
        print("Validated stock D3D12 4x/8x/16x deferred MSAA resolve pairs")
    except (RuntimeError, ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"MSAA resolve probe failed: {getattr(error, 'stderr', None) or error}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
