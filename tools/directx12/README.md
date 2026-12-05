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
4. Record startup to the main menu, retail and Alcubierre mission results, and
   normal exit separately. In-mission checks include cockpit and chase cameras,
   overlapping fields, particles crossing the lens, and focus/resize. Use the
   same mission and settings on the reference backend; neither successful PSO
   creation nor a single screenshot establishes gameplay or optical parity.

With an HDR-capable GPU and Windows HDR enabled on the current display,
`fso_dx12_probe.exe --hdr10-surface` separately tests the native 10-bit
PQ/BT.2020 swap chain and resize. It does not prove game HDR output,
paper-white mapping, or HDR capture. The game validation profile is still SDR.

## Release verification matrix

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
