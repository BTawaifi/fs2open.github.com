#!/usr/bin/env python3
"""Report normal desktop DX12 ownership and source bindings without launching."""
import argparse
import json
import re
from backend_contract import GRAPHICS, RX_HOOK, bindings

DESKTOP = {
    "desktop startup and frame": ("gr_init; game_init", """get_property is_capable create_buffer delete_buffer
        update_buffer_data bind_uniform_buffer setup_frame flip clear clear_states set_clear_color set_clip reset_clip
        set_viewport bm_init bm_create bm_free_data bm_data bm_set_render_target render_primitives render_nanovg
        render_rocket_primitives imgui_new_frame imgui_render_draw_data render_movie"""),
    "stock mission and cockpit": ("game_start_mission; player cockpit", """post_process_set_defaults
        scene_texture_begin scene_texture_end render_model render_primitives_batched render_shield_impact override_fog"""),
    "video options": ("Graphics.Lighting and optionsmenu shader recompile", "recompile_all_shaders"),
    "POF full-nebula color sampling": ("neb2_pre_render (Fullneb and NEB2_RENDER_POF)", "get_region"),
    "desktop capture": ("pause and screenshot", "save_screen restore_screen free_screen print_screen"),
    "mission effect script": ("stock SEXP and scripting", "post_process_set_effect post_process_set_defaults"),
}
OPTIONAL = {
    "VR and eye layers": ("OpenXR only", """openxr_get_extensions openxr_test_capabilities openxr_create_session
        openxr_get_swapchain_format openxr_acquire_swapchain_buffers openxr_flip screen_layer_begin screen_layer_end"""),
    "editor and secondary debug windows": ("not the single SDL desktop game window", "create_viewport use_viewport"),
    "extra diagnostics and scripting": ("lab, scripting screenshot blobs and counters",
                                         "get_debug_stats get_memory_stats blob_screen dump_envmap"),
}

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--require-validated-launch", action="store_true")
    args = parser.parse_args()
    screen = (GRAPHICS / "2d.h").read_text(encoding="utf-8")
    hooks = set(RX_HOOK.findall(screen[screen.index("struct screen {"):screen.index("extern screen gr_screen")]))
    normal = (GRAPHICS / "2d.cpp").read_text(encoding="utf-8")
    assigned = set()
    for p in (GRAPHICS / "directx12").glob("*.cpp"):
        assigned.update(bindings(p.read_text(encoding="utf-8")))

    def summarize(paths):
        result = {}
        for key, (site, names) in paths.items():
            expected = {"gf_" + name for name in names.split()}
            unknown = sorted(expected - hooks)
            if unknown:
                raise RuntimeError(f"Desktop profile lists unknown callbacks in {key}: {unknown}")
            result[key] = {"call_site": site, "missing_explicit_bindings": sorted(expected - assigned),
                           "explicit_bindings": sorted(expected & assigned)}
        return result

    dispatch_start = normal.index("static bool gr_init_sub(")
    dispatch_end = normal.index("static void gr_initialize_shared_palette(", dispatch_start)
    legacy_dispatch = normal[dispatch_start:dispatch_end]
    print(json.dumps({
        "validated_for_normal_launch": False,
        "scope": "single Windows desktop game window, non-VR, non-editor",
        "normal_2d_cpp_native_switch_case": bool(re.search(r"case\s+GraphicsAPI::(?:Direct3D12|DirectX12|D3D12)\s*:", legacy_dispatch)),
        "private_ownership_route": {
            "entry_flag": "-dx12",
            "diagnostic_compatibility_alias": "-dx12_dev_game",
            "experiment_option": "Graphics.RenderAPI: Direct3D 12 (experimental), validation builds only",
            "validation_build_option": "FSO_D3D12_ENABLE_PRIVATE_GAME_VALIDATION (off by default, requires Windows DX12 and an audited pack)",
            "owner_present_in_source": "gr_adopt_private_dx12_game" in normal,
            "hardware_validation_gate_open": bool(re.search(r"PrivateDx12DesktopLaunchValidated\s*=\s*true", normal)),
            "why_separate": "Uses normal renderer selection but keeps DX12 off in ordinary builds and adopts a single native owner.",
        },
        "declared_hooks": len(hooks),
        "desktop": summarize(DESKTOP),
        "optional": summarize(OPTIONAL),
        "release_blockers": [
            "Private game ownership is deliberately gated. The diagnostic does not run normal game initialization or prove ordinary exit.",
            "Explicit assignments do not prove active options, native output, or full material or mod parity.",
            "Private profile permits SDR, allows forward or deferred lighting with or without post-processing, and supports FXAA and optional raster CSM. Hardware HDR10 is an explicit validation-only flag, not a game option. FSR, native-scale HUD, SMAA, MSAA and raytraced shadows remain gated. Stock RGBA8 volumetric nebulae are enabled in the private profile; native mission validation remains pending.",
            "Native stock S3TC (BC1/2/3) and BPTC (BC7) depend on sampled 2D/cube and mip support on the actual device. DX10 array/volume aliases are rejected.",
            "Ordinary game loop, loaded stock and mod missions, Alcubierre gameplay and physical GPU are unverified.",
        ],
        "diagnostic_only": {
            "modes": ["-dx12_dev_probe", "-dx12_dev_probe_warp"],
            "scope": "Normal executable VFS, reversible desktop cursor/font/palette services and menu bitmap pixel readback; not normal gameplay."
        },
    }, indent=2))
    return int(args.require_validated_launch)

if __name__ == "__main__":
    raise SystemExit(main())
