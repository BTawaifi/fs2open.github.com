# Direct3D 12 development and validation

The standalone probe tests the native Windows backend without starting the game.
It calls D3D12 and DXGI directly. Hardware selection excludes software adapters;
`--warp` explicitly selects Windows' built-in software adapter. The engine also
has a separate, opt-in private game validation path. The Windows validation build exposes an experimental renderer choice;
ordinary builds and defaults are unchanged.

## What the probe verifies when it runs

- A real HWND swap chain, direct command queue, two back buffers, and a separate
  allocator for each buffer.
- Reuse only after the corresponding fence has completed. Present and resize
  failures are surfaced; a failed swap-chain object must not be reused.
- Two exact RGBA readbacks before and after resize, multiple frames without a
  per-frame readback wait, and no frame submission while the drawable is zero.
- With `--debug`, failure on errors or dropped messages in the D3D12 debug queue.
- With `--lens`, creation of full-precision map and HDR resolve PSOs from the
  unchanged source lens programs translated to DXIL. This does **not** issue a
  lens draw, verify Windows startup, or establish optical parity.

- An exact upload/readback of a two-layer, two-mip texture with unaligned source rows.
- Paired descriptor-heap rollover and rebinding an earlier reservation.
- With `--model`, draw a stock forward diffuse fixture using a three-layer checker
  texture, real ModelData, nonzero index offsets/base vertex, depth testing, and
  alpha cutout; compare exact color and float-depth readbacks across both index
  widths, equal depths, and read-only depth masking. This is not
  a running mission or a deferred/material-variant parity test.
- With `--presentation`, tone-map the real HDR scene attachment through
  the stock shader and validate an asymmetric source and known SDR pixel.
  Repeat after discarding an open composition, blend a translucent screen
  primitive in the FP16 composition target, and check final whole-frame gamma.

## Engine development components

The Windows build can compile the in-progress backend into the engine with
`-DFSO_BUILD_D3D12_DEVELOPMENT=ON`. It deliberately does not register an API
until the draw dispatch is implemented. The SDL adapter resolves the existing
native window handle, manages drawable resize and acquires/presents an
explicit command list. Native implementations also exist for frame-fenced
vertex/constant upload pages, solid and textured triangles with clipping, and
staged bitmap uploads with mip and array subresources. Shader-visible
descriptors are fenced per frame, as are temporary vertices/constants. A separate
six-target scene color/position/normal/specular/emissive/composite and typed
depth/stencil allocation carries the stock G-buffer format/ordering contract. Draw and staged-upload
checks are wired into the standalone Windows probe. The private validation
build adopts the backend during normal game initialization; this path has not
yet passed the native gameplay gates below.

## Build and run on Windows

Use a Developer PowerShell with Visual Studio C++ and the Windows SDK:

```powershell
cmake -S tools/directx12 -B build-dx12-probe -A x64
cmake --build build-dx12-probe --config Release
.\build-dx12-probe\Release\fso_dx12_probe.exe
.\build-dx12-probe\Release\fso_dx12_probe.exe --warp
```

Run in a visible interactive Windows session. Add `--debug` if the Windows
Graphics Tools optional feature is installed. With the shader outputs present,
append `--lens .\shader-out`, `--model .\shader-out` or `--presentation .\shader-out`.

The Windows x64 probe was cross-compiled and linked with LLVM-MinGW, warnings as
errors. It imports `d3d12.dll` and `dxgi.dll`. It was **not executed on Windows**
in that build environment.

## Offline shader check

With Python 3.9+, Shaderc, SPIRV-Cross, and DXC:

```sh
python3 tools/directx12/compile_shader_probe.py \
  --spirv-cross spirv-cross --dxc dxc --out shader-out --require-all
```

The probe selects lens, layered particles, layered batched bitmaps, small/large
models (including hull optics), and single-target forward diffuse models
with and without HDR. Use `--group model-forward-diffuse` (or `--group model-forward-lit` for lighting) to compile only
the pair needed by the indexed Windows fixture. It does not change the
GPU algorithms. SPIRV-Cross produces SM6 HLSL from the engine's Vulkan-style
binding declarations. A Vulkan descriptor array occupies one binding, whereas
HLSL assigns a register to each member. In the model shaders, the span of
`t1[16]` overlapped a texture at `t5` (and the same for its samplers). The probe
preserves descriptor set as register space, assigns each texture/sampler/UAV
binding 32 register numbers, and rejects unbounded or oversized arrays. The
JSON manifest records the ranges; eventual heap offsets need not be sparse.
The root signature probe uses that mapping for the lens. Do not mistake the
offline remap or an independently compiled VS/PS pair for validated binding or
visual correctness.

The core Alcubierre DXIL outputs built and passed Microsoft's DXIL validator on Linux.

Use `--stock --require-all` to additionally walk the common shader type
table, with an extra world-copy array variant. This includes
explicit D3D12 bindings for deferred clear, passthrough, world copy (2D and
array), and environment-map export. The checker verifies reflected resource
bindings and user varyings for the selected pairs. A SPIRV-Cross build that
rejects layered vertex output cannot translate the stock shadow stage; the
tool reports that as a failure, not as support. The shared GLSL keeps
its existing OpenGL/Vulkan paths; the declarations for those cases are
gated on defines injected only by this D3D12 tool. This audit does not cover
every quality permutation, geometry/ray-tracing stages, PSO creation, resource
binding at runtime, or visual correctness.

## Optional embedded stock shader pack

Build the audited stock pack using the same shader group selection as the
Windows smoke workflow. Configure the probe or the development engine with `-DFSO_D3D12_SHADER_PACK_DIR=<directory>`.
The emitter validates each DXIL bytecode hash, stage profile, current expanded
GLSL hash and the pair's interface audit before embedding the bytes. This
does not require Python or shader tools at runtime. The smoke test uses
`--embedded-model --embedded-presentation` to draw using those embedded pairs.
The Windows engine build consumes the same audited pack from that CI run.
The native MSVC target `check_d3d12_viewport` also links the engine's `code`
library and uses SDL3 to present and read back a tone-mapped scene and
menu-style overlays drawn via the stock primitive dispatch before and after
resize. It also exercises the stock desktop profile and checks an unlit
model through the real shared deferred callbacks. It does not launch the
game's menus or a mission. A passing fixture does not establish full shader
coverage or reproducible release builds.
On Windows with the optional Graphics Tools feature installed, run the built
`fso_dx12_viewport_probe.exe --debug` directly to also check the D3D12 device
queues for errors, corruption and dropped messages after the fixture paths
shut down. The standard CI invocation does not require Graphics Tools.

## Private game validation on Windows

This is separate from the standalone probe and engine-linked WARP fixture above.
Use an interactive Windows desktop with a supported hardware adapter, an audited
pack, and a scratch copy of a working retail installation. Do not point test
builds at the primary pilot or settings directory.

1. In the engine build recipe in
   [the native smoke workflow](../../.github/workflows/d3d12-native-smoke.yml),
   use the audited shader folder and keep
   `-DFSO_D3D12_ENABLE_PRIVATE_GAME_VALIDATION=ON`. This flag is off in ordinary
   builds. For gameplay validation, also enable `-DFSO_BUILD_WITH_FFMPEG=ON`:
   the linked CI fixture deliberately omits the decoder and cannot prove
   retail cutscene playback. Copy the engine and its required runtime DLLs into
   the scratch game folder, then set that folder as the working directory.
2. Run the engine with `-portable_mode -dx12_dev_probe_warp` for the stock VFS,
   UI setup, and menu-bitmap diagnostic on WARP. This is not the normal game
   loop. Save the actual result separately from the next run.
3. Run the same executable with `-portable_mode -window -dx12` to exercise
   normal initialization on hardware. `-dx12_dev_game` remains a compatibility
   flag. Separately, select **Direct3D 12 (experimental)** under advanced
   graphics options and restart, then verify you can override a saved choice
   with `-opengl` or `-vulkan`. Use SDR, deferred lighting and post-processing;
   leave MSAA, SMAA, FSR, native-resolution HUD and VR off. Do not combine
   renderer or probe flags. Record the adapter and retain any startup rejection.
   Once the baseline works, repeat a stock and an Alcubierre scene with
   `-no_post_process`, leaving deferred lighting enabled. Compare with stock
   OpenGL: the lighting should still be deferred, with no tone mapping.
   Also test `-no_deferred` with post on and off; forward models should
   retain their lighting and raster shadows without a G-buffer resolve.
4. Record startup to the main menu, retail and Alcubierre mission results, and
   normal exit separately. In-mission checks include cockpit and chase cameras,
   overlapping fields, particles crossing the lens, and focus/resize. Use the
   same mission and settings on the reference backend; neither successful PSO
   creation nor a single screenshot establishes gameplay or optical parity.

### Additional hardware-only HDR10 checks

With Windows HDR enabled on the current display, `fso_dx12_probe.exe
--hdr10-surface` tests the native 10-bit PQ/BT.2020 swap chain and resize.
`fso_dx12_viewport_probe.exe --hdr10` separately tests extended-range
composition, HDR presentation and SDR screenshot conversion; add `--debug`
only if Graphics Tools is installed.

HDR10 game validation is deliberately separate from the default SDR path.
On a validation build, run `-portable_mode -window -dx12
-dx12_dev_hdr10 -hdr 200,1000` with post-processing enabled. Start with AA
off, then repeat with FXAA. Verify paper white, highlights, SDR PNG capture,
and fallback/recovery when the window moves between HDR and SDR monitors.
No ordinary HDR menu entry is enabled for DX12.

### Private first-sun DXR validation

Build with the stock shader pack, `FSO_D3D12_ENABLE_PRIVATE_GAME_VALIDATION=ON`
and `FSO_D3D12_EMBED_PRIVATE_COMPUTE=ON`. On a hardware adapter with DXR Tier
1.1 and Shader Model 6.5, run `-portable_mode -window -dx12 -dx12_dev_dxr_sun`.
Keep stock deferred lighting and shadows on, and leave the ordinary shadow
method at **Shadow Map**. Compare with the same scene and flags minus
`-dx12_dev_dxr_sun`. Exercise both world and deferred cockpit lighting.

The private request replaces only the first deferred sun's shadow visibility.
Other suns and local lights retain their existing lighting; forward shading
still uses raster shadows. The switch does not add ray-traced forward shadows,
local-light shadows, or ambient occlusion, and does not enable the normal
Ray Traced option. WARP and an omitted shader package are not substitutes.
On hardware, run the separate DXR visibility probe as well, and report
startup, probe, and game results independently.

For a separate opt-in, use `-dx12_dev_dxr_point` in place of the sun switch.
This adds deferred visibility for selected eligible point lights within the
configured local-light budget, capped at four ranked candidates for this
diagnostic, and includes the first-sun path. Cone and tube lights retain their
ordinary shading but still count toward the same ranked budget. This switch
does not add forward ray shadows, AO, or any saved option.
Use `-dx12_dev_dxr_cone` to additionally trace eligible stock single- and
dual-cone lights within that same local budget. The point-only flag keeps
cone lights on the ordinary shading path. Use `-dx12_dev_dxr_tube` to also
trace the selected stock tube lights; the finite ray ends at the emitter
point chosen by the stock cylinder calculation.
Use `-dx12_dev_dxr_ao 1` for private closest-hit ambient occlusion. It
requires deferred lighting but not a particular shadow method or shadow
quality. It may be combined with an explicit private shadow flag. The count
is 1–16, independent of saved AO quality; the current mod lighting profile
sets radius and strength. Ray AO multiplies baked AO in the ambient/environment
pass and does not modify the emissive, sun or local-light passes.
For a native AO-only check, compare an ambient-lit sunless scene with shadow
quality Off, then repeat in a sunlit scene leaving ordinary Shadow Maps on.
Treat the isolated ray mask, final ambient color and preservation of ordinary
raster shadows as separate checks.
`-dx12_dev_dxr_forward` adds inline queries against the original TLAS for the
first sun on eligible lit, opaque, full-depth forward models. Cockpit,
preview, translucent, animated and unsupported draws retain their raster
path. Demonstrate a real eligible forward draw before calling this tested;
a normal scene screenshot can exercise only deferred lighting or fallback.

Use a reproducible scene with a point light, receiver and rigid caster; compare
against the sun-only flag and confirm that lights excluded by the stock local
budget retain ordinary lighting. The current implementation needs a physical
Windows DXR run.

The optional CMake path `FSO_D3D12_FSR_SDK_DIR` builds only the isolated
SDK dispatch adapter against matching local AMD headers. It does not fetch
runtime DLLs, enable the upscaler, or substitute for engine motion/depth
integration. The Vulkan-only runtime bundle is not a DX12 runtime.

The optional [local DX12 table-post shader workflow](LOCAL_POST_SHADER.md)
audits one explicitly selected matching fragment replacement at build time.
It is not a general runtime mod shader compiler.
The [staged stock MSAA resolve](STAGED_MSAA.md) jointly selects material,
color and depth. An optional embedded package and explicit `-dx12 -dx12_dev_msaa 4`
route cleared, post-enabled deferred world geometry through the matched
multisample producer and resolve. Cockpit and no-post rendering stay
single-sampled; projected decals run only after the world targets resolve.
Stencil writes and direct clears cannot target the unresolved MSAA scope.
There is no change to the saved MSAA setting.

The opt-in `fso_dx12_motion_probe` checks a real WARP motion/depth
resolve given `temporal_motion_resolve.hlsl` compiled as `cs_6_0` (entry
`main`). The linked `fso_dx12_ray_visibility_probe` requires a physical
DXR 1.1 GPU and `raytracing_visibility.hlsl` compiled as `cs_6_5` (entry
`main`). Build each by its explicit CMake target and pass the matching
DXIL file as the first argument. The ray probe accepts `--debug` when
Graphics Tools is installed. Neither target runs in the routine smoke job.
Add `--point` to the ray probe in an embedded-compute build for an
independent finite-emitter test with both world and cockpit masks and
single/dual cone cutoffs and tube range. The synthetic input validates the
masks, not stock scene rendering or full local-light shading.
Use `--ao` to check nearest-hit falloff, finite radius and actual ambient
attenuation on a separate synthetic fixture.
Use `--forward` for a real opaque forward draw with an audited inline query,
blocked/clear TLAS controls and rejection of missing or foreign recording
leases. This does not prove which materials a real mission routes to forward.

For a private validation build that consumes these shaders directly,
`FSO_D3D12_EMBED_PRIVATE_COMPUTE=ON` and `FSO_D3D12_PRIVATE_COMPUTE_DXC`
compile the repo-owned HLSL and verify the profile, thread-group size,
constant offsets, resource bindings and inline ray-query contract before
embedding it. This option alone does not enable motion, FSR or ray shadows.

With the pinned AMD DX12 headers configured and a verified AMD DX12 runtime
directory, the explicit `fso_dx12_fsr_scene_probe` target checks a scaled
synthetic scene, native motion/depth resolve, accepted and discarded history,
and the hardware SDK output. Pass the absolute DX12 runtime directory, not the
Vulkan DLL bundle. The linked viewport probe additionally accepts
`--fsr-bridge <absolute-runtime-dir> <audited-motion-shader-dir> [--debug]`.
Use `compile_shader_probe.py --experimental-model-motion --require-all` plus the
groups `model-forward-dynamic-motion`, `model-forward-dynamic-batched-motion`,
`model-forward-dynamic-hull-motion`, and
`model-forward-dynamic-batched-hull-motion`. This exercises one opaque
stock model draw through the private frame bridge. A declared direct lens
frame uses the original spatial composition without FSR jitter or history.
The next clean frame restarts the temporal history. Supported non-batched
opaque models use their last accepted visible pose, keyed by object and exact
static geometry. A new or reappearing pose triggers a conservative reset.
The opt-in batched support stages accepted visible stock submodel rows into
a private copy of the transform buffer. It does not overwrite the shared stock
buffer; rotation or offsets from unsupported effects are not inferred.
The optional terminal straight-alpha or additive soft-particle phase uses
the same SDK raster jitter and paired, render-resolution reactive and
composition masks while leaving opaque depth and motion intact. Visible
additive RGB marks both masks even with zero source alpha. Prepare the opt-in
`stock-particle-soft-temporal` pair with
`compile_shader_probe.py --experimental-temporal-particle --require-all`.
Pass its output directory via `--fsr-particle-shaders` to the existing linked
`--fsr-bridge` probe. This requires a matching AMD provider that accepts both
masks. The private test checks the pre-upscale coverage and opaque/final HDR
pixels. It does not establish subpixel accuracy or final motion/ghosting
quality in a real mission, enable arbitrary transparency, or change the
normal Graphics menu. A separate opt-in [controlled stock mission](PRIVATE_FSR_MISSION.md)
uses the real engine scene lifecycle and can route known cockpit or
Alcubierre frames to stock full-resolution native rendering before jitter.
The compatible temporal subset also understands static bitmap sky rotation.
This is not ordinary game FSR support. See the
[original prop and FRED fixture recipe](MISSION_PREVIEW_ASSET.md) for a shared
opaque baseline with the private OpenXR mission preview.

With OpenXR builds, the explicit `fso_dx12_openxr_probe` target checks runtime
adapter matching, stereo command recording, compositor submission and teardown.
Use `--debug --frames 60` with Windows Graphics Tools; the separate
`--stock-packet` mode uses a small controlled stock model queue. See
[OpenXR probe instructions](OPENXR_PROBE.md) for separate headset visual checks.
Both probes require real compatible hardware, do not run in ordinary CI, and
do not validate stock mission gameplay.

The optional `-dx12 -dx12_dev_xr_model_preview` desktop launch is separate
from `-vr`: in a compatible validation build it previews a supported
selected briefing ship hull using the same game D3D12 device and queue.
It requires an available headset/runtime and exact adapter match at startup;
with this explicit flag a failed check stops launch rather than silently
substituting another device. Only a supported stock title strip already drawn by the desktop can be
copied into both eyes. It does not show the full briefing UI, normal mission,
HUD, cockpit or animated submodels in the headset. The separate
`-dx12_dev_xr_mission_preview` mode is for one supported real mission prop
captured from the exact ordinary world queue, and also leaves the rest of
gameplay, cockpit and HUD desktop-only. A compatible lit prop uses stock
per-eye forward lighting with ambient and directional lights only, not parity
with desktop deferred lighting. Test unsupported selections,
leaving the briefing and headset visibility/focus separately. In this private
diagnostic, runtime frame pacing executes on the desktop render thread.
See the dedicated [OpenXR instructions](OPENXR_PROBE.md) for limits.

For ordinary validation in windowed mode, explicit `-render_res` and
`-window_res` can request a smaller fixed world at the same aspect ratio as
the initial window. World geometry, bloom and stock lens maps use that fixed
size; scene tone/copy writes to drawable-sized composition for AA, overlays
and screenshots. Compatible window resizing (with a one-pixel rounding
tolerance) preserves the world targets; shrinking can downsample the
fixed scene. A larger aspect mismatch skips acquisition instead of
stretching. The linked `--fixed-world` fixture checks this native target
separation, retained lens allocation, and normalized cockpit-depth
lightshafts; the standalone clip test separately checks queued-clear remap.
In this fixed-world mono profile, the native-resolution HUD option supplies
the current drawable-to-world pixel ratio to the stock vector path renderer;
world and bitmap-target paths still use 1x, and ImGui keeps its own target
mapping. This does not implement legacy XR screen layers or logical-region
readback. It is separate from the private FSR mission's relative half-size
world and from native OpenXR previews.

## Release verification matrix

Use the [Windows agent acceptance handoff](WINDOWS_AGENT_ACCEPTANCE.md) after
the exact implementation candidate is nominated.

Keep results tied to the exact source revision, shader pack, test assets and
adapter. A later executable or shader pack needs its own evidence.

| Gate | Required checks | What a pass does not prove |
| --- | --- | --- |
| Native Windows WARP | Run the final-only workflow: audited shader pack, standalone probe including embedded model and presentation passes, then the engine-linked `check_d3d12_viewport`. Run the linked fixture with `--debug` on a setup with Graphics Tools and require clean device queues. | Retail assets, physical hardware or a real playthrough. |
| Windows game on hardware | With FFmpeg enabled and scratch retail assets, run the VFS diagnostic, then a normal private launch. Check pilot select, main hall, briefing preview, a decoded cutscene, stock FS1 and FS2 mission start/play/end/restart, cockpit, pause and screenshot, window resize/minimize/restore, and clean exit. | Alcubierre visual parity or performance. |
| Same-mission renderer comparison | Compare against OpenGL or Vulkan with matching assets and settings: raster shadows on/off, stock post/FXAA, moving and overlapping Alcubierre fields in cockpit and chase views, near-side occlusion, layered particles, crowded field limits and scaled output. Capture matched views and record GPU pass times. | Other GPUs, settings or unsupported feature paths not included in the run. |

Cross-compilation and shader ABI checks are useful prerequisites, not
substitutes for running DXGI, the shaders and the game on native Windows.

Microsoft references: [D3D12 graphics samples](https://github.com/microsoft/DirectX-Graphics-Samples),
[Fence completion](https://learn.microsoft.com/windows/win32/api/d3d12/nf-d3d12-id3d12fence-getcompletedvalue),
[DXCompiler](https://github.com/microsoft/DirectXShaderCompiler).
