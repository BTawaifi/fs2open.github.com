#!/usr/bin/env python3
"""Make a small mod that gives every ship class of a mod set the Alcubierre warp (and, by default, a metric buffer).

Needs an FSO build with the Alcubierre warp. Sources are mod folders, .vp files or table files, listed in -mod order
(highest priority first). A folder contributes its own *.vp files and its loose data/tables files. Ship classes come from
ships.tbl and *-shp.tbm (#Ship Classes only). Missions inherit the updated
ship classes unless they explicitly override warp. The converter does not
edit .fs2 mission files. Use a separate output folder. The output mod holds:

  data/tables/!alcubierre-<name>-shp.tbm   one +nocreate block per class
  data/tables/!alcubierre-<name>-mod.tbm   interface opt-in for the metric buffer
  data/tables/alcubierre-snd.tbm           the charge and release sounds
  data/sounds/alcubierre_*.wav

Load it first:  -mod <out folder name>,<the mod>,...

Example (FreeSpace 2 retail + MediaVPs, from the FreeSpace 2 folder):
  python make_alcubierre_mod.py --name fs2 --out alcubierre-fs2 MVPS-5.0.3 .
"""

import argparse
import os
import re
import struct
import sys

SUPPORT_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "converter-assets")
SUPPORT_FILES = (
    os.path.join("tables", "alcubierre-snd.tbm"),
    os.path.join("sounds", "alcubierre_charge.wav"),
    os.path.join("sounds", "alcubierre_release.wav"),
    os.path.join("sounds", "alcubierre_intercept.wav"),
)

WARP_LINES = (
    "$Warpin native type: Alcubierre",
    "$Warpin Start Sound: alcubierre_charge",
    "$Warpin End Sound: alcubierre_release",
    "$Warpout native type: Alcubierre",
    "$Warpout Start Sound: alcubierre_charge",
    "$Warpout End Sound: alcubierre_release",
)

# Buffer capacity (MODEL.md section 13.2, energy in engine units) by the class's type flag, checked in this order.
FLAG_CAPACITY = (
    ("fighter", 40),
    ("bomber", 60),
    ("supercap", 2600),
    ("capital", 2600),
    ("corvette", 800),
    ("cruiser", 800),
)
DEFAULT_CAPACITY = 400

# Fallback when no source gives the class a type flag: the FreeSpace class prefix (GTF, SB, GVCv, ...).
NAME_CAPACITY = (
    (re.compile(r"^(GT|GV|PV|NT|S)F$", re.I | re.ASCII), 40),
    (re.compile(r"^(GT|GV|PV|S)B$", re.I | re.ASCII), 60),
    (re.compile(r"^(GT|GV|PV|S)D$", re.I | re.ASCII), 2600),
    (re.compile(r"^(GT|GV|PV|S)(C|Cv)$", re.I | re.ASCII), 800),
)

BLOCK_COMMENT = re.compile(r"/\*.*?\*/", re.S)
NAME_FIELD = re.compile(r"\$Name:\s*(.+)$", re.I | re.ASCII)
FLAGS_FIELD = re.compile(r"^\$Flags:\s*\((.*?)\)", re.S | re.M | re.I | re.ASCII)
BUFFER_FIELDS = re.compile(r"^\+(Capacity|Duration|Energy Drain|Lockout|Cooldown):", re.I | re.ASCII)
QUOTED = re.compile(r'"([^"]*)"')


def is_ship_table(file_name):
    name = file_name.lower()
    return name == "ships.tbl" or name.endswith("-shp.tbm")


def read_vp_tables(path):
    """Yields (name, text) for every ship table under data/tables in a VP file."""
    with open(path, "rb") as f:
        header = f.read(16)
        if header[:4] != b"VPVP":
            print(f"warning: {path} is not a VP file, skipped", file=sys.stderr)
            return
        if len(header) < 16:
            sys.exit(f"error: malformed VP {path}: truncated header")
        _, dir_offset, count = struct.unpack("<iii", header[4:16])
        archive_size = os.fstat(f.fileno()).st_size
        entry = struct.Struct("<ii32si")
        if not 16 <= dir_offset <= archive_size or not 0 <= count <= (archive_size - dir_offset) // entry.size:
            sys.exit(f"error: malformed VP {path}: invalid or truncated directory")
        folders = []
        for index in range(count):
            f.seek(dir_offset + index * entry.size)
            index_bytes = f.read(entry.size)
            if len(index_bytes) != entry.size:
                sys.exit(f"error: malformed VP {path}: truncated directory entry {index + 1}")
            offset, size, raw_name, timestamp = entry.unpack(index_bytes)
            name = raw_name.split(b"\0")[0].decode("latin-1")
            if name == "..":
                if folders:
                    folders.pop()
                continue
            if size == 0 and timestamp == 0:
                folders.append(name.lower())
                continue
            if size < 0 or offset < 0 or (size > 0 and not 16 <= offset <= dir_offset - size):
                sys.exit(f"error: malformed VP {path}: invalid data range for {name!r}")
            if folders == ["data", "tables"] and is_ship_table(name):
                if size == 0:
                    yield name, ""
                    continue
                f.seek(offset)
                data = f.read(size)
                if len(data) != size:
                    sys.exit(f"error: malformed VP {path}: truncated data for {name!r}")
                yield name, data.decode("latin-1")


def read_loose_tables(tables_dir):
    if not os.path.isdir(tables_dir):
        return
    for name in sorted(os.listdir(tables_dir), key=str.lower):
        path = os.path.join(tables_dir, name)
        if os.path.isfile(path) and is_ship_table(name):
            with open(path, "rb") as f:
                yield name, f.read().decode("latin-1")


def read_source(path):
    """Yields (basename, label, text) for one source, loose tables before VPs."""
    if os.path.isdir(path):
        for name, text in read_loose_tables(os.path.join(path, "data", "tables")):
            yield name, f"{path}:{name}", text
        for vp in sorted(os.listdir(path), key=str.lower):
            if vp.lower().endswith(".vp") and os.path.isfile(os.path.join(path, vp)):
                for name, text in read_vp_tables(os.path.join(path, vp)):
                    yield name, f"{os.path.join(path, vp)}:{name}", text
    elif path.lower().endswith(".vp"):
        for name, text in read_vp_tables(path):
            yield name, f"{path}:{name}", text
    elif os.path.isfile(path):
        with open(path, "rb") as f:
            yield os.path.basename(path), path, f.read().decode("latin-1")
    else:
        sys.exit(f"error: source not found: {path}")


def strip_comments(text):
    text = BLOCK_COMMENT.sub("", text)
    return "\n".join(line.split(";", 1)[0].rstrip() for line in text.splitlines())


def class_blocks(text):
    """Yields (name, block text) for each $Name: block in the #Ship Classes sections of a table."""
    in_classes = False
    name = None
    block = []
    for line in strip_comments(text).splitlines():
        stripped = line.strip()
        if stripped.startswith("#"):
            if name is not None:
                yield name, "\n".join(block)
                name = None
            in_classes = stripped.lower().startswith("#ship classes")
            continue
        if not in_classes:
            continue
        match = NAME_FIELD.match(stripped)
        if match:
            if name is not None:
                yield name, "\n".join(block)
            name = match.group(1).strip()
            block = []
        elif name is not None:
            block.append(stripped)
    if name is not None:
        yield name, "\n".join(block)


def type_flags(block):
    flags = set()
    for match in FLAGS_FIELD.finditer(block):
        flags.update(flag.strip().lower() for flag in QUOTED.findall(match.group(1)))
    return flags


def capacity_from_flags(flags):
    for flag, capacity in FLAG_CAPACITY:
        if flag in flags:
            return capacity
    return None


def capacity_from_name(name):
    token = name.lstrip("@").split()[0] if name.lstrip("@").split() else ""
    for pattern, capacity in NAME_CAPACITY:
        if pattern.match(token):
            return capacity
    return DEFAULT_CAPACITY


def class_key(name):
    # The engine drops one legacy demo marker and looks the name up case-insensitively.
    return (name[1:] if name.startswith("@") else name).lower()


def kept_buffer_lines(path):
    """Returns {class key: buffer lines} so hand-tuned buffers survive regeneration."""
    with open(path, "rb") as f:
        text = f.read().decode("latin-1")
    kept = {}
    for name, block in class_blocks(text):
        lines = block.splitlines()
        starts = [i for i, line in enumerate(lines) if line.lower().startswith("$alcubierre buffer:")]
        if starts:
            buffer = [lines[starts[0]]]
            for line in lines[starts[0] + 1:]:
                if not line:
                    continue
                if not BUFFER_FIELDS.match(line):
                    break
                buffer.append(line)
            kept[class_key(name)] = buffer
    return kept


def collect_classes(sources, exclude):
    """Returns ({name: capacity}, {name: 'flags', 'base' or 'name'}, [(label, count)]).

    Ignore lower-priority copies of the same case-insensitive table filename,
    as CFILE does. Among visible tables, the first recognizable type flag
    supplies the sizing heuristic; an untyped variant can use its base class."""
    names = {}
    typed = {}
    scanned = []
    visible_tables = {}
    for source in sources:
        for basename, label, text in read_source(source):
            table_key = basename.lower()
            if table_key in visible_tables:
                print(f"  {label}: shadowed by {visible_tables[table_key]}, skipped")
                continue
            visible_tables[table_key] = label
            count = 0
            for name, block in class_blocks(text):
                if any(pattern.search(name) for pattern in exclude):
                    continue
                count += 1
                key = class_key(name)
                names.setdefault(key, name)
                if typed.get(key) is None:
                    typed[key] = capacity_from_flags(type_flags(block))
            scanned.append((label, count))
    capacities = {}
    rule = {}
    for key, name in names.items():
        base = key.split("#", 1)[0].rstrip()
        if typed[key] is not None:
            capacities[name] = typed[key]
            rule[name] = "flags"
        elif base != key and typed.get(base) is not None:
            capacities[name] = typed[base]
            rule[name] = "base"
        else:
            capacities[name] = capacity_from_name(name)
            rule[name] = "name"
    return capacities, rule, scanned


def ship_table_text(capacities, buffer, kept):
    what = "the Alcubierre warp and a metric buffer" if buffer else "the Alcubierre warp"
    lines = [
        f"; Generated by tools/alcubierre/make_alcubierre_mod.py: gives these ship classes {what}.",
        "; Classes missing from the loaded mod set are skipped (+nocreate).",
        "#Ship Classes",
        "",
    ]
    for name, capacity in capacities.items():
        lines.append(f"$Name: {name}")
        lines.append("+nocreate")
        lines.extend(WARP_LINES)
        if buffer and class_key(name) in kept:
            lines.extend(kept[class_key(name)])
        elif buffer:
            lines.extend(("$Alcubierre Buffer: YES", f"+Capacity: {capacity}", "+Duration: 4",
                          "+Energy Drain: 20", "+Lockout: 25"))
        lines.append("")
    lines.append("#End")
    return "\n".join(lines) + "\n"


def planned_files(out_dir, name, table_bytes, buffer):
    """Returns [(destination, bytes)] for every file the mod needs."""
    tables = os.path.join(out_dir, "data", "tables")
    # A warp-only overlay must not turn off interfaces enabled by another mod.
    interface_setting = "$Enable Alcubierre Interfaces: YES\n" if buffer else ""
    mod_table = f"#GAME SETTINGS\n{interface_setting}#END\n".encode("ascii")
    files = [
        (os.path.join(tables, f"!alcubierre-{name}-shp.tbm"), table_bytes),
        (os.path.join(tables, f"!alcubierre-{name}-mod.tbm"), mod_table),
    ]
    for relative in SUPPORT_FILES:
        source = os.path.join(SUPPORT_DIR, relative)
        if not os.path.isfile(source):
            sys.exit(f"error: support file missing: {source}")
        with open(source, "rb") as f:
            files.append((os.path.join(out_dir, "data", relative), f.read()))
    return files


def conflicting(files):
    clashes = []
    for destination, data in files:
        if os.path.exists(destination):
            with open(destination, "rb") as f:
                if f.read() != data:
                    clashes.append(destination)
    return clashes


def write_files(files):
    for destination, data in files:
        os.makedirs(os.path.dirname(destination), exist_ok=True)
        with open(destination, "wb") as f:
            f.write(data)


def print_summary(capacities, rule, scanned):
    for label, count in scanned:
        print(f"  {label}: {count} classes")
    print(f"{len(capacities)} ship classes")
    groups = {}
    for name, capacity in capacities.items():
        groups.setdefault(capacity, []).append(name)
    for capacity in sorted(groups):
        names = groups[capacity]
        print(f"  capacity {capacity}: {len(names)}  e.g. {', '.join(names[:5])}")
    by_base = sum(1 for name in capacities if rule[name] == "base")
    if by_base:
        print(f"  {by_base} variant classes ('Base#variant') sized like their base class")
    by_name = [name for name in capacities if rule[name] == "name"]
    if by_name:
        flags = "/".join(flag for flag, _ in FLAG_CAPACITY)
        print(f"  {len(by_name)} classes have no {flags} flag; capacity from the class prefix or {DEFAULT_CAPACITY}")


def canonical_path(path):
    return os.path.normcase(os.path.realpath(path))


def check_output_paths(out_dir, files, input_files):
    output = canonical_path(out_dir)
    inputs = {canonical_path(path) for path in input_files}
    for destination, _ in files:
        target = canonical_path(destination)
        if not target.startswith(os.path.join(output, "")):
            sys.exit(f"error: output file resolves outside the overlay: {destination}")
        if target in inputs or (os.path.isfile(destination) and any(
            os.path.isfile(path) and os.path.samefile(destination, path) for path in input_files
        )):
            sys.exit(f"error: output file would overwrite an input: {destination}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("sources", nargs="+", help="mod folders, .vp files or table files, highest priority first")
    parser.add_argument("--out", required=True, help="output mod folder (created if missing)")
    parser.add_argument("--name", default="mod", help="table file suffix: !alcubierre-<name>-shp.tbm")
    parser.add_argument("--no-buffer", action="store_true", help="warp only, no metric buffer blocks")
    parser.add_argument("--exclude", action="append", default=[], metavar="REGEX",
                        help="skip classes whose name matches (repeatable)")
    parser.add_argument("--keep", metavar="TBM",
                        help="existing Alcubierre ship table whose buffer blocks are copied for the classes it lists")
    parser.add_argument("--dry-run", action="store_true", help="print the summary and write nothing")
    parser.add_argument("--force", action="store_true", help="overwrite output files that differ")
    args = parser.parse_args()

    if not re.fullmatch(r"[A-Za-z0-9_.-]+", args.name):
        sys.exit("error: --name may only use letters, digits, '_', '-' and '.'")
    output = canonical_path(args.out)
    if any(os.path.isdir(source) and canonical_path(source) == output for source in args.sources):
        sys.exit("error: --out must be separate from the source mod folders")
    exclude = [re.compile(pattern) for pattern in args.exclude]
    capacities, rule, scanned = collect_classes(args.sources, exclude)
    if not capacities:
        sys.exit("error: no ship classes found in the sources")
    print_summary(capacities, rule, scanned)
    kept = kept_buffer_lines(args.keep) if args.keep else {}
    if kept:
        print(f"  {sum(1 for name in capacities if class_key(name) in kept)} buffer blocks kept from {args.keep}")

    table_bytes = ship_table_text(capacities, not args.no_buffer, kept).encode("latin-1")
    files = planned_files(args.out, args.name, table_bytes, not args.no_buffer)
    check_output_paths(args.out, files, args.sources + ([args.keep] if args.keep else []))
    if args.dry_run:
        print("dry run: nothing written")
        return
    # Older versions copied an FBL whose mandatory retail animation can fail
    # at startup in standalone conversions. Never delete an existing mod file.
    old_fbl = os.path.join(args.out, "data", "tables", "alcubierre-fbl.tbm")
    if os.path.exists(old_fbl):
        sys.exit(f"error: legacy bubble table exists: {old_fbl}. "
                 "Use a new output folder, or move that table out of the overlay and retry.")
    clashes = conflicting(files)
    if clashes and not args.force:
        print("error: these files exist with other content (use --force to overwrite):", file=sys.stderr)
        for path in clashes:
            print(f"  {path}", file=sys.stderr)
        sys.exit(1)
    write_files(files)
    print(f"wrote {args.out} (load it first: -mod {os.path.basename(os.path.normpath(args.out))},...)")


if __name__ == "__main__":
    main()
