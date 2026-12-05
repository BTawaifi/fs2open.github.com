# Windows DX12 acceptance handoff

Do not start from an unpublished checkpoint. The coordinator will nominate a
specific GitHub commit on `feat/directx12-alcubierre` only after the
implementation review. Replace `<candidate-sha>` with that commit and verify
`git rev-parse HEAD` plus a clean worktree before using any binary or shader
pack. Record any mismatch as BLOCKED, not as a renderer failure or pass.

## Build once, check different parts separately

Use existing binaries from that exact commit if available. Otherwise build
one final MSVC validation candidate as described in [README.md](README.md).
Do not rebuild the engine for every observation, switch the default renderer,
create a release, or start paid jobs. Use a scratch portable retail
installation and copied settings/pilot data. Keep stock, mod, capture, and
runtime paths separate from the player's everyday install. Do not update the
OS, driver, AMD runtime or OpenXR runtime as part of this test without asking.

1. **WARP**: run the standalone `fso_dx12_probe` and then the engine-linked
   `fso_dx12_viewport_probe` without hardware-only arguments. When Graphics
   Tools is installed, also check the debug queue. Run the explicit small
   motion or MSAA fixtures if the matching shaders are available. This does
   not verify retail assets, physical GPU output, or gameplay.
2. **Windows game**: run the VFS diagnostic, then start
   `-portable_mode -window -dx12` with a supported desktop profile. Try the
   renderer choice in a validation build and confirm `-opengl` or `-vulkan`
   overrides that saved choice. Exercise main hall, briefing, a video,
   FS1/FS2-compatible missions, HUD, cockpit, pause, screenshots, resize,
   fullscreen, alt-tab, mission restart, and clean exit. Keep genuine failures
   and unsupported explicit settings distinct. Do not silently change
   renderer, shadow/AA settings, or mission to obtain a pass.
3. **Alcubierre**: use matching assets, mission state and camera against the
   chosen reference renderer. Include moving/overlapping fields, clipped
   near-side geometry, cockpit and chase, particles, entry/exit, and a crowded
   field. Capture evidence for appearance and frame time separately.
4. **Optional hardware features**: run only features present in the nominated
   build, using the appropriate documented hardware path. Check physical HDR
   plus the packed output probe, all available SMAA presets, scoped MSAA world
   and separate cockpit behavior, DXR sun/local/forward/AO probes, AMD DX12
   FSR bridge, and OpenXR fixture/briefing preview. Where compiled and
   supported, also run the private [stock mission FSR](PRIVATE_FSR_MISSION.md)
   forward/deferred comparison and [authored mission XR preview](OPENXR_PROBE.md)
   with both simple and batched multi-LOD props. Report the scene portion
   each actually exercised. For DXR forward, require a proven eligible lit
   opaque forward draw; a mission screenshot can otherwise show only deferred
   or raster shading. For OpenXR, report successful compositor submission and
   manual visible headset output separately. Do not substitute WARP for a
   failed hardware feature or assume a probe proves ordinary gameplay support.

## Return one reproducible report

Include commit, engine build configuration, shader pack and fixture hashes,
Windows version, GPU and driver, graphics debug availability, and the exact
commands and effective settings. For each row report PASS, FAIL, or BLOCKED,
and include a log or capture reference. On first failure, retain the log,
state the shortest reproduction and whether the reference has the same
failure. Do not retry by changing several inputs at once. A feature that was
not compiled, a device that lacks it, or a runtime/headset/display you don't
have is BLOCKED. An unrequested check is NOT RUN. Never report a source
compile, shader audit, or simulated test as native execution.

Send the report back before changing or pushing the nominated branch. Keep
any candidate fixes as isolated patches with the same reproduction and check
results. The coordinator will integrate reviewed fixes in the same branch.
