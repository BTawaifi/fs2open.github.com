#!/usr/bin/env python3
"""Generate a controlled, original FreeSpace DX12 preview prop (no game assets)."""
from __future__ import annotations

import argparse
from math import ceil, sqrt
from pathlib import Path
import struct


STEM = "dx12-preview-panel"
PROP_NAME = "DX12 Preview Panel"
VERSION = 2200
EXTENTS = (60.0, 35.0, 8.0)
RADIUS = float(ceil(sqrt(sum(edge * edge for edge in EXTENTS))))
ZERO = (0.0, 0.0, 0.0)
MINS = tuple(-edge for edge in EXTENTS)
UVS = ((0.0, 1.0), (1.0, 1.0), (1.0, 0.0), (0.0, 0.0))
EOF, DEFPOINTS, TMAPPOLY, BOUNDBOX = 0, 1, 3, 5
TEXTURE_EDGE = 64
MODEL_PATH = Path("data/models") / f"{STEM}.pof"
TEXTURE_PATH = Path("data/maps") / f"{STEM}.tga"
TABLE_PATH = Path("data/tables/dx12-preview-prp.tbm")


def packed(fmt, *values):
    return struct.pack("<" + fmt, *values)


def vec(values):
    return packed("3f", *values)


def name(value):
    raw = value.encode("ascii")
    return packed("i", len(raw)) + raw


def pof_chunk(tag, payload):
    # POF file chunks store their payload size, excluding the 8-byte header.
    return packed("4si", tag, len(payload)) + payload


def bsp_chunk(op, payload):
    # BSP opcodes store their full size including the header.
    return packed("2i", op, 8 + len(payload)) + payload


def faces():
    for axis in range(3):
        u, v = (axis + 1) % 3, (axis + 2) % 3
        for side in (-1, 1):
            center = [0.0, 0.0, 0.0]
            normal = center.copy()
            center[axis] = side * EXTENTS[axis]
            normal[axis] = float(side)
            positions = []
            for corner_u, corner_v in ((-1, -1), (1, -1), (1, 1), (-1, 1)):
                point = center.copy()
                point[u] = corner_u * EXTENTS[u]
                point[v] = side * corner_v * EXTENTS[v]
                positions.append(tuple(point))
            yield tuple(normal), tuple(center), positions


def make_pof():
    # Source contract: code/model/modelsinc.h, read_model_file() in modelread.cpp,
    # bsp_polygon_data::process_bsp() in modelinterp.cpp and the linked
    # BOUNDBOX/textured-polygon leaf in model_collide_parse_bsp().
    mesh = list(faces())
    points = [(point, normal) for normal, _, corners in mesh for point in corners]
    offset = 20 + len(points)  # 24 one-byte normal counts: positions already aligned.
    bsp = bsp_chunk(
        DEFPOINTS, packed("3i", len(points), len(points), offset) +
        bytes([1] * len(points)) + b"".join(vec(point) + vec(normal) for point, normal in points),
    )
    bsp += bsp_chunk(BOUNDBOX, vec(MINS) + vec(EXTENTS))
    for face, (normal, center, corners) in enumerate(mesh):
        radius = sqrt(sum((corners[0][i] - center[i]) ** 2 for i in range(3)))
        vertices = b"".join(packed("2H2f", 4 * face + i, 4 * face + i, *uv)
                            for i, uv in enumerate(UVS))
        bsp += bsp_chunk(TMAPPOLY, vec(normal) + vec(center) + packed("f2i", radius, 4, 0) + vertices)
    bsp += packed("2i", EOF, 0)

    # HDR2: radius, tiling flags, submodel count, bounds, LOD/debris, mass/MOI,
    # cross sections/lights. OBJ2: radius/parent first; v2200 has no translation fields.
    header = packed("f2i", RADIUS, 0, 1) + vec(MINS) + vec(EXTENTS)
    header += packed("3if", 1, 0, 0, 1.0) + vec(ZERO)
    header += packed("9f2i", 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0)
    model = packed("ifi", 0, RADIUS, -1) + vec(ZERO) + vec(ZERO) + vec(MINS) + vec(EXTENTS)
    model += name("detail0") + name("") + packed("4i", -1, -1, 0, len(bsp)) + bsp
    return (packed("4si", b"PSPO", VERSION) + pof_chunk(b"HDR2", header) +
            pof_chunk(b"OBJ2", model) + pof_chunk(b"TXTR", packed("i", 1) + name(STEM)))


def make_tga():
    # Uncompressed 24-bit true color, top origin, zero alpha attribute bits.
    result = bytearray(packed("3B2HB4H2B", 0, 0, 2, 0, 0, 0, 0, 0,
                              TEXTURE_EDGE, TEXTURE_EDGE, 24, 0x20))
    palette = ((242, 42, 34), (42, 220, 80), (29, 105, 235), (242, 211, 54))
    for y in range(TEXTURE_EDGE):
        for x in range(TEXTURE_EDGE):
            color = palette[(y >= 32) * 2 + (x >= 32)]
            if x in (30, 31, 32, 33) or y in (30, 31, 32, 33):
                color = (242, 242, 242)
            if x < 4 and y < 15:
                color = (24, 24, 24)
            result.extend(reversed(color))  # RGB palette is stored as BGR.
    return bytes(result)


def make_table():
    # prop.cpp reads the modular table in this order. Closeup prevents load
    # during table parsing; the actual FRED/mission render still loads the POF.
    return (f"#PROPS\n\n$Name: {PROP_NAME}\n$POF file: {MODEL_PATH.name}\n"
            '$Closeup_pos: 0 0 -250\n$Closeup_zoom: 0.5\n'
            '$Detail distance: ( 0 )\n$Flags: ( "no lighting" )\n\n#End\n').encode("ascii")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def verify_pof(raw):
    """Independently walk engine-format boundaries; this is not a game run."""
    require(struct.unpack_from("<4si", raw) == (b"PSPO", 2200), "Invalid POF header")
    chunks = {}
    offset = 8
    while offset < len(raw):
        tag, length = struct.unpack_from("<4si", raw, offset)
        offset += 8
        require(length >= 0 and offset + length <= len(raw) and tag not in chunks, "Invalid POF chunk")
        chunks[tag] = raw[offset:offset + length]
        offset += length
    require(tuple(chunks) == (b"HDR2", b"OBJ2", b"TXTR"), "Unexpected POF chunk sequence")
    hdr, model, texture = (chunks[tag] for tag in (b"HDR2", b"OBJ2", b"TXTR"))
    require(len(hdr) == 108 and struct.unpack_from("<2i", hdr, 4) == (0, 1) and
            struct.unpack_from("<3i", hdr, 36) == (1, 0, 0), "Model/LOD count or header mismatch")
    require(struct.unpack_from("<ifi", model) == (0, RADIUS, -1), "Invalid root submodel")
    require(struct.unpack_from("<2i", texture) == (1, len(STEM)) and texture[8:] == STEM.encode("ascii"),
            "Invalid diffuse texture reference")
    size = 60
    for expected in (b"detail0", b""):
        length, = struct.unpack_from("<i", model, size)
        size += 4
        require(model[size:size + length] == expected, "Unexpected submodel name or properties")
        size += length
    rotation, axis, reserved, bsp_size = struct.unpack_from("<4i", model, size)
    bsp = model[size + 16:]
    require((rotation, axis, reserved, bsp_size) == (-1, -1, 0, len(bsp)), "Invalid submodel fields")
    op, length, points, normals, data = struct.unpack_from("<5i", bsp)
    require((op, points, normals) == (1, 24, 24) and length == data + points * 24 and
            data == 20 + points and data % 4 == 0 and bsp[20:data] == b"\x01" * points,
            "Invalid DEFPOINTS storage")
    expected_positions = [vertex for _, _, face in faces() for vertex in face]
    for i, point in enumerate(expected_positions):
        require(struct.unpack_from("<3f", bsp, data + i * 24) == point, "Wrong BSP position")
    require(struct.unpack_from("<2i6f", bsp, length) == (5, 32, *MINS, *EXTENTS), "Invalid BSP leaf bounds")
    offset = length + 32
    for face, (normal, center, corners) in enumerate(faces()):
        require(struct.unpack_from("<2i6f", bsp, offset) == (3, 92, *normal, *center),
                "Invalid BSP textured polygon")
        require(struct.unpack_from("<2i", bsp, offset + 36) == (4, 0), "Invalid BSP texture/vertex count")
        for corner, uv in enumerate(UVS):
            index = face * 4 + corner
            require(struct.unpack_from("<2H2f", bsp, offset + 44 + corner * 12) == (index, index, *uv),
                    "Invalid polygon indices or UV")
        # Ensure each quad is nondegenerate and its first triangle faces out.
        a = [corners[1][i] - corners[0][i] for i in range(3)]
        b = [corners[2][i] - corners[0][i] for i in range(3)]
        cross = [a[(i + 1) % 3] * b[(i + 2) % 3] - a[(i + 2) % 3] * b[(i + 1) % 3] for i in range(3)]
        require(sum(c * n for c, n in zip(cross, normal)) > 0, "Inward or degenerate BSP polygon")
        offset += 92
    require(bsp[offset:] == b"\0" * 8, "Missing or invalid BSP end marker")


def read_assets():
    model, texture, table = make_pof(), make_tga(), make_table()
    verify_pof(model)
    require(len(texture) == 18 + TEXTURE_EDGE ** 2 * 3 and
            struct.unpack_from("<HHBB", texture, 12) == (TEXTURE_EDGE, TEXTURE_EDGE, 24, 0x20),
            "Invalid RGB TGA without alpha")
    return {MODEL_PATH: model, TEXTURE_PATH: texture, TABLE_PATH: table}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scratch", type=Path, help="An existing empty, separate scratch mod directory")
    parser.add_argument("--verify", action="store_true", help="Verify existing output without writing")
    args = parser.parse_args()
    if not args.scratch.is_dir():
        parser.error("scratch directory must already exist")
    try:
        assets = read_assets()
        if args.verify:
            for relative, expected in assets.items():
                require((args.scratch / relative).read_bytes() == expected, f"Unexpected bytes: {relative}")
        else:
            require(not any(args.scratch.iterdir()), "scratch directory must be empty")
            for relative, data in assets.items():
                target = args.scratch / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                with target.open("xb") as output:
                    output.write(data)
    except (OSError, ValueError, struct.error) as error:
        parser.error(str(error))
    print(f"{'Verified' if args.verify else 'Generated'} original preview assets in {args.scratch}")
    print(f"Prop class: {PROP_NAME}. Create the mission in FRED; native rendering has not been validated.")


if __name__ == "__main__":
    main()
