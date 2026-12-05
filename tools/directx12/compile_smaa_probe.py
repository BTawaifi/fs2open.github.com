#!/usr/bin/env python3
"""Opt-in stage compiler/audit for the isolated DX12 stock SMAA adapter."""
import argparse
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

PRESETS = ("low", "medium", "high", "ultra")
PHASES = {"edge": 1, "blend": 3, "neighbour": 2, "resolve": 1, "clamp": 1}


def run(*command):
    return subprocess.run(command, check=True, capture_output=True, text=True).stdout


def compile_stage(args, work, compile_spirv, root, phase, preset, fragment):
    suffix = "f" if fragment else "v"
    name = f"smaa-{phase}" + (f"-{preset}" if preset else "") + f"-{suffix}"
    if phase == "clamp":
        src = "copy-f.sdr" if fragment else "post-v.sdr"
    else:
        src = f"smaa-{phase}-{suffix}.sdr" if fragment or phase != "resolve" else "post-v.sdr"
    flags = ["FSO_D3D12_TOP_LEFT_FULLSCREEN"]
    if phase == "clamp":
        flags.append("CLAMP01")
    if preset:
        flags.extend(("SMAA_GLSL_4", "SMAA_PRESET_" + preset.upper()))
    text = shader_source(root, src, flags)
    profile = "ps_6_0" if fragment else "vs_6_0"
    spv, hlsl, dxil = [work / f"{name}.{ext}" for ext in ("spv", "hlsl", "dxil")]
    spv.write_bytes(compile_spirv(text, name, int(fragment)))
    run(args.spirv_cross, str(spv), "--hlsl", "--shader-model", "60", "--output", str(hlsl))
    rewritten, _ = remap_descriptors(hlsl.read_text(encoding="utf-8"))
    hlsl.write_text(rewritten, encoding="utf-8")
    run(args.dxc, "-T", profile, "-E", "main", "-Fo", str(dxil), str(hlsl))
    data = dxil.read_bytes()
    if not data.startswith(b"DXBC") or not check_dxil(data, profile):
        raise ValueError(f"{name}: invalid SM 6.0 shader container")
    dump = run(args.dxc, "-dumpbin", str(dxil))
    info = json.loads(run(args.spirv_cross, str(spv), "--reflect"))
    signature = dxil_signatures(dump)
    expected = {}
    if fragment:
        count = PHASES[phase]
        expected = {(kind, 32, 1): count for kind in ("t", "s")}
        textures = info.get("textures", [])
        if (len(textures) != 1 or (textures[0]["set"], textures[0]["binding"], textures[0]["type"]) != (1, 1, "sampler2D")
                or textures[0].get("array", []) != ([count] if count > 1 else [])):
            raise ValueError(f"{name}: wrong stock Texture2D descriptor array")
        if signature["out"] != {"sv_target0": {"system": "TARGET", "type": "float", "mask": "xyzw"}}:
            raise ValueError(f"{name}: expected a single float4 SV_Target0")
    elif (signature["in"] != {"sv_vertexid0": {"system": "VERTID", "type": "uint", "mask": "x"}}
          or signature["out"].get("sv_position0") != {"system": "POS", "type": "float", "mask": "xyzw"}):
        raise ValueError(f"{name}: expected procedural fullscreen triangle")
    if phase not in ("resolve", "clamp") and (not fragment or phase != "edge"):
        expected[("b", 0, 2)] = 1
        ubos = info.get("ubos", [])
        fields = info["types"][ubos[0]["type"]]["members"] if len(ubos) == 1 else []
        section = dump.split("; Buffer Definitions:", 1)[-1].split("; Resource Bindings:", 1)[0]
        if (len(ubos) != 1 or (ubos[0]["set"], ubos[0]["binding"], ubos[0]["block_size"]) != (2, 0, 8)
                or [(m["type"], m["offset"]) for m in fields] != [("vec2", 0)]
                or not re.search(r"float2\s+\w+_m0;\s*; Offset:\s*0\b", section)):
            raise ValueError(f"{name}: expected float2 width/height at offset zero in both layouts")
    if dxil_contract(dump) != expected or {key: value["count"] for key, value in reflected_contract(info).items()} != expected:
        raise ValueError(f"{name}: SPIR-V/DXIL resources disagree with exact native contract")
    return signature, name, data, {
        "sha256": hashlib.sha256(data).hexdigest(), "source_sha256": hashlib.sha256(text.encode()).hexdigest(),
        "profile": profile, "bindings": [(kind, reg, space, count) for (kind, reg, space), count in sorted(expected.items())],
        "signature": signature,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--preset", action="append", choices=PRESETS, help="Pick one or more presets; default is all four")
    output = parser.add_mutually_exclusive_group(required=True)
    output.add_argument("--out", type=Path)
    output.add_argument("--embedded-header", type=Path, help="Emit a private C++ shader header directly after audit")
    parser.add_argument("--shaderc", default="libshaderc.so.1")
    parser.add_argument("--dxc", default="dxc")
    parser.add_argument("--spirv-cross", default="spirv-cross")
    args = parser.parse_args()
    if args.embedded_header and args.preset:
        parser.error("--embedded-header requires the complete preset set")
    root = Path(__file__).resolve().parents[2] / "code/def_files/data/effects"
    try:
        compiler_instance = compiler(args.shaderc)
        validated = {}
        with tempfile.TemporaryDirectory(prefix="fso-smaa-") as work:
            for phase in PHASES:
                for preset in (args.preset or PRESETS) if phase not in ("resolve", "clamp") else (None,):
                    vs, ps = [compile_stage(args, Path(work), compiler_instance, root, phase, preset, fragment)
                              for fragment in (False, True)]
                    if compare_pair(vs[0], ps[0]):
                        raise ValueError(f"smaa-{phase}-{preset}: DXIL vertex/pixel signature mismatch")
                    for _, name, binary, manifest in (vs, ps):
                        validated[name] = binary, manifest
        if args.embedded_header:
            generated = ["// Generated by compile_smaa_probe.py. Do not edit.", "namespace private_smaa {"]
            for name, (binary, metadata) in validated.items():
                generated.append("// Source SHA-256: " + metadata["source_sha256"])
                generated.append(f"constexpr unsigned char {name.replace('-', '_')}[] = {{")
                for offset in range(0, len(binary), 20):
                    generated.append("    " + ", ".join(f"0x{byte:02x}" for byte in binary[offset:offset + 20]) + ",")
                generated.append("};")
            generated.append("}")
            args.embedded_header.parent.mkdir(parents=True, exist_ok=True)
            pending = None
            try:
                with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", newline="\n",
                                                 dir=args.embedded_header.parent, delete=False) as stream:
                    pending = Path(stream.name)
                    stream.write("\n".join(generated) + "\n")
                pending.replace(args.embedded_header)
            finally:
                if pending is not None:
                    pending.unlink(missing_ok=True)
        else:
            args.out.mkdir(parents=True, exist_ok=True)
            for name, (binary, _) in validated.items():
                (args.out / f"{name}.dxil").write_bytes(binary)
            (args.out / "smaa-probe.json").write_text(json.dumps(
                {name: manifest for name, (_, manifest) in validated.items()}, indent=2) + "\n", encoding="utf-8")
        print(f"Validated {len(validated)} isolated stock SMAA DXIL stages")
    except (ValueError, RuntimeError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Stock SMAA probe failed: {getattr(error, 'stderr', None) or error}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
