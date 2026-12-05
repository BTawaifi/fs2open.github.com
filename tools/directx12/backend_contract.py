#!/usr/bin/env python3
"""Inventory every renderer hook; reject a candidate with missing or stub routes."""

import argparse
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]
GRAPHICS = ROOT / "code/graphics"
RX_HOOK = re.compile(r"\b(gf_\w+)\s*(?=;|=|\)\s*\()")
RX_BIND = re.compile(r"\b(?:gr_screen|_dispatch|dispatch|target)\.(gf_\w+)\s*=(?!=)\s*([^;]+);")
RX_STUB = re.compile(r"^(?:nullptr$|(?:\w+::)*\w*(?:stub|noop)\w*\b)|\{\s*\}$|\{\s*return\s+nullptr$", re.I)
OPTIONAL_HOOKS = {
    "gf_alcubierre_lens_support", "gf_alcubierre_prepare_entry", "gf_stock_distortion_ready",
    "gf_projected_decals_capable", "gf_shadow_preview_end",
}


GROUPS = {
    "window-frame": r"flip|setup_frame|(?:create|set|use)_viewport|clear|set_clear_color|clear_states",
    "textures-buffers": r"bm_.*|preload|(?:create|delete|map|flush_mapped|update)_buffer(?:_data(?:_offset)?)?|"
                        r"update_(?:texture|transform_buffer)|bind_uniform_buffer|set_texture_addressing",
    "draw-state": r"(?:set|reset)_clip|alpha_mask_set|zbuffer_.*|stencil_.*|set_cull|set_color_buffer|set_fill_mode|"
                  r"set_line_width|zbias|override_fog",
    "scene-materials-effects": r"render_(?:model|decals|shield_impact|primitives(?:_.*)?|shadow_draw)|model_(?:loaded|unloaded)|"
                               r"(?:start|stop)_decal_pass|shadow_map_.*|shadow_preview_end|calculate_irrmap|projected_decals_capable",
    "frame-graph-and-post": r"scene_texture_.*|screen_layer_.*|deferred_lighting_.*|post_process_.*|copy_effect_texture|alcubierre_.*|stock_distortion_ready",
    "ui-video": r"bitmap|rect|sphere|render_(?:movie|nanovg|rocket_primitives)|imgui_.*",
    "synchronization-and-diagnostics": r"sync_.*|.*query.*|get_(?:property|debug_stats|memory_stats)|"
                                       r"is_capable|.*debug_group|maybe_create_shader|recompile_all_shaders",
    "readback": r"(?:print|blob|save|restore|free)_screen|get_region|get_bitmap_from_texture|dump_envmap",
    "openxr": r"openxr_.*",
}

def bindings(text):
    routes = {}
    for match in RX_BIND.finditer(text):
        value = " ".join(match[2].split())
        if not value.startswith("std::move("):
            routes.setdefault(match[1], set()).add(value)
    return routes

def main():
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("--backend", type=Path, nargs="+", help="Implementation files containing gr_screen hook assignments")
    o = args.parse_args()
    text = (GRAPHICS / "2d.h").read_text(encoding="utf-8")
    # The screen struct precedes gr_screen's declaration. Inline callers follow it.
    start = text.find("struct screen {")
    end = text.find("extern screen gr_screen", start)
    if start < 0 or end < 0:
        raise SystemExit("The engine graphics contract moved. Update the inventory parser.")
    hooks = sorted(set(RX_HOOK.findall(text[start:end])))
    if not hooks:
        raise SystemExit("Graphics contract unexpectedly empty.")
    group = {name: [] for name in GROUPS}
    for hook in hooks:
        groups = [name for name, pattern in GROUPS.items() if re.fullmatch(pattern, hook[3:])]
        if len(groups) != 1:
            raise SystemExit(f"Categorize new or ambiguous renderer hook: {hook} ({groups})")
        group[groups[0]].append(hook)
    refs = {}
    for name, filename in (("opengl", "opengl/gropengl.cpp"), ("vulkan", "vulkan/gr_vulkan.cpp")):
        assigned = bindings((GRAPHICS / filename).read_text(encoding="utf-8"))
        refs[name] = {"assigned": len(set(assigned) & set(hooks)), "not_directly_assigned": sorted(set(hooks) - set(assigned))}
    result = {"total_hooks": len(hooks), "groups": group, "references": refs}
    if o.backend:
        assigned = {}
        for path in o.backend:
            for hook, routes in bindings(path.read_text(encoding="utf-8")).items():
                assigned.setdefault(hook, set()).update(routes)
        not_bound = set(hooks) - set(assigned)
        missing = sorted(not_bound - OPTIONAL_HOOKS)
        suspicious = {k: sorted(routes) for k, routes in sorted(assigned.items())
                      if k in hooks and all(RX_STUB.search(route) for route in routes)}
        result["candidate"] = {"missing": missing, "missing_optional": sorted(not_bound & OPTIONAL_HOOKS),
                               "suspicious_routes": suspicious}
        print(json.dumps(result, indent=2))
        return int(bool(missing or suspicious))
    print(json.dumps(result, indent=2))
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
