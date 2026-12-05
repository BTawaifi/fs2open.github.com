# Staged stock Direct3D 12 SMAA

This code is not connected to the in-game antialiasing setting. It does not
alter the default stock shader pack, renderer selection, or FXAA.

Run `compile_smaa_probe.py --out BUILD/smaa` with the same Shaderc, SPIRV-Cross
and DXC tools as the stock shader probe. It audits Low/Medium/High/Ultra and
writes a separate manifest plus DXIL files. It checks the procedural vertex
input, single color output, stage agreement, exact descriptor arrays and
width/height constant offsets in both reflection formats.

A native regression can construct `StockSmaa` from a single matching preset
plus the shared resolve pair. Render one square/diagonal edge and a flat
control so the result can be compared to stock Vulkan on the same GPU at the
same dimensions. Repeat with a fully flat frame to verify edges cleared by
the preceding pass cannot leak when the edge shader discards. Include a case
with extended-range RGB, passing a bounded detection proxy to `filter` and the
real FP16 scene as its other input. Verify resolve preserves high RGB values
away from the edge and that no descriptor or state-barrier errors are reported.
Call `resolve` on the same command list and upload recording, after its target
is writable again. Resizing or changing the preset requires a replacement
adapter, and the old adapter must remain alive until its last queue submission
completes.

The isolated adapter owns the edges/weights/scratch and the same R8 search
and RG8 area lookup tables used by stock Vulkan. It does not own the HDR
detection proxy, scene or final target. No Windows/GPU pixel comparison is
implied by successful shader compilation.

## Offscreen Windows regression

Build the standalone `fso_dx12_probe` target in `tools/directx12`. Run:

```powershell
fso_dx12_probe.exe --warp --debug --smaa-shaders BUILD/smaa
fso_dx12_probe.exe --debug --smaa-shaders BUILD/smaa --smaa-capture dx12-high.rgba16f
```

This branch runs only when explicitly requested and does not create a window.
The test constructs the real stock adapter at SMAA High and reads back three
32×32 FP16 images. It checks that a diagonal is smoothed without smearing
distant pixels, that a flat detection view immediately after that frame does
not retain stale weights, and that smoothing preserves bright FP16 highlights.
The debug queue is checked after execution. No monitor HDR mode is required.

To compare against an independently captured stock Vulkan reference, add
`--smaa-reference vk-high.rgba16f`. The file is exactly three top-down,
tightly packed little-endian RGBA16F frames, with no header or row padding.
The fixture uses pixel centers and this input recipe for both backends (zero
based x/y):

| Frame | Scene RGB where x ≤ y | Scene RGB where x > y | Detection RGB |
|---|---:|---:|---|
| Diagonal | 0.25 | 1.0 | Same as scene |
| Cleared edges | 0.25 | 1.0 | 0.25 everywhere |
| Extended scene | 0.25 | 4.0 | 0.25 where x ≤ y; 1.0 otherwise |

Alpha is 1 throughout. Capture the post-resolve image before output gamma,
UI or swap-chain presentation. Maximum absolute per-channel difference is
0.008. The built-in CPU checks still run without a reference file; do not
treat a DX12 capture as independent Vulkan evidence.

## Injecting the adapter into a private game-side viewport test

Configure `FSO_D3D12_ENABLE_PRIVATE_GAME_VALIDATION=ON` and
`FSO_D3D12_EMBED_PRIVATE_SMAA=ON` to generate a separate private shader header.
Set `FSO_D3D12_SMAA_SHADERC`, `FSO_D3D12_SMAA_SPIRV_CROSS` and
`FSO_D3D12_SMAA_DXC` to point at compatible local tools. The source is recompiled
and audited as a build dependency; no external DXIL is loaded into the game
and nothing is added to the normal stock pack. The offscreen test now uses
the same HDR detection clamp pair for its extended-range case, so regenerate
older shader-output folders to add that pair.

A fixture may use `privateSmaaShaders(preset)`, create a `StockSmaa` for the
current composition extent, then call `ViewportRenderer::applySmaa` after
scene composition and before overlays. The default package query returns
no shaders. Retain the adapter until its last queue submission completes;
discard the current frame if the route throws. This is not wired into the
engine's selected antialiasing setting. The HDR leg uses the stock Vulkan
`CLAMP01` copy shader (upper cap at 1 in the shader implementation) for
detection only and always blends from the original FP16 composition.

With the private package enabled, build the linked `fso_dx12_viewport_probe`
target and run `fso_dx12_viewport_probe.exe --smaa --debug`. The flag selects
SMAA High through the real engine frame bridge on a WARP drawable. It tests a
diagonal with stock post disabled, with the stock per-scene override, and
with post enabled. The first two must match without filtering; the enabled
pass must smooth the diagonal without changing distant pixels. It rejects
the unembedded package and never falls back to FXAA.

The standalone offscreen probe also copies the textures sampled by the
actual weight pass back to the CPU and compares every texel with the checked
in stock assets: 160×560 RG8 UNORM area and 64×16 R8 UNORM search. Keep both
fixtures separate from normal CI and ordinary graphics options until they
run successfully on native Windows.

A private full game build can also use `-dx12 -dx12_dev_smaa` to validate
SMAA High in a mission. This does not set or save an AA preset or expose
a new graphics-menu item. Select ordinary **Anti Aliasing: None** and turn
on post processing before launch. The validation build needs the audited
SMAA package described above and the unmodified stock LUT assets (startup
checks their sizes and exact byte fingerprints). The usual DX12 desktop
checks still apply, including no VR, FSR or MSAA. Per-scene post overrides
and switching post processing off bypass this pass without selecting FXAA.
Ordinary `-dx12` launches and their AA options are unchanged.

Use `-dx12 -dx12_dev_smaa -dx12_dev_smaa_preset low|medium|high|ultra` to
test another stock preset in the game. Replace the list with one lowercase
name. Omitting the preset retains High. The preset flag alone is invalid,
and missing or unknown values are rejected rather than falling back.

For all presets through the linked frame bridge, run
`fso_dx12_viewport_probe.exe --debug --smaa-all`. To run just one, use
`--smaa --smaa-preset medium` (or another name). The offscreen FP16/LUT test
also accepts `--smaa-preset <name>` alongside `--smaa-shaders`; use that same
preset for any Vulkan reference. It exercises the stock HDR proxy without
requiring HDR display hardware. The existing HDR game validation switches
remain separate, and the stock post overrides still bypass the private
AA pass in either output mode.

The command-line preset matrix is also a portable compile-time test:
`c++ -std=c++17 -Icode tools/directx12/smaa_validation_options_test.cpp -o smaa-options-test`.
It has no graphics SDK, shader compiler or Windows dependency.

## Before exposing ordinary renderer options

Run the linked HDR output check on a physical Windows GPU and HDR-enabled
monitor: `fso_dx12_viewport_probe.exe --hdr10 --debug`. It now samples the
actual packed PQ backbuffer as well as the distinct clipped SDR PNG path.
It checks BT.2020 conversion and the configured peak in the app's encoded
buffer, not the monitor's measured output. HDR/SDR monitor changes and stock
mission output require separate validation.

Before adding SMAA to normal AA settings, run the linked all-preset probe and
offscreen reference suite on native Windows. The ordinary path still needs
the audited package in its normal shader distribution and a frame-safe live
preset switch; the current private selector is fixed for a validation launch.
