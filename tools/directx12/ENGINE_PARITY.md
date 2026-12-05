# Whole-engine Direct3D 12 acceptance

**Status: experimental desktop renderer in Windows validation builds only.**
The existing default is unchanged; there is no release-ready DX12 build.
Standalone WARP, cross-compilation and shader probes exercise prerequisites only. The goal is a
complete renderer for the existing Windows game, not a separate warp renderer.
Physics, missions, multiplayer simulation, and scripting remain common code.

Run `python3 tools/directx12/backend_contract.py` to derive the current surface
from `code/graphics/2d.h`. Read the current count from that tool. The optional
`--backend` argument takes implementation paths and fails for missing or
obvious stub assignments. It is a guard against incomplete wiring, not proof
that an assigned implementation is correct. For perspective, the current
Vulkan inventory is complete at the assignment level but the checker still
flags its existing envmap dump and secondary viewport stubs. Do not silently
copy those as working DX12 features.

## Ordered implementation and release gates

| Gate | Must implement | Must exercise in native Windows runtime |
| --- | --- | --- |
| Backend bring-up | SDL HWND integration, descriptor heaps, back-buffer and allocator fences, resize/focus, device removal and unambiguous selection. Keep D3D12 out of defaults/config until the launch gate. | Graphics Tools debug layer with WARP and hardware; readbacks before/after resize; minimize/restore; repeated fullscreen/windowed transitions. |
| Resource model | Typed image views and depth/stencil, compressed formats, mip/cube/array textures, upload/readback staging, descriptor IDs and deferred retirement, dynamic and static buffers and constants. Use per-subresource states and ensure no writes through a descriptor still visible to the GPU. | Compare known uploads/readbacks, subresource copy/mip behavior, stencil, descriptors under forced reuse, and restart with debug queue clean. |
| Standard game drawing | Vertex layouts and indexed/instanced draws; shader keys, root signatures and PSO cache; model/texture variants; scene targets and snapshots; environment maps; shadows, deferred lighting, post-processing, AA, particles, beams, decals, fog and nebula. Match clip-space/depth conventions explicitly; do not fix mismatches by changing game materials. | Multiple stock FS2/FS1-compatible missions and a heavy mod; ship/texture/depth reference images; stock missions must not require Alcubierre data. |
| Whole user-facing pipeline | Launcher selection, menus, ship selection, tech room, briefing/debrief, movies, HUD/cockpit, scripting and SCPUI/Rocket, NanoVG, ImGui, screenshots and render-to-texture. | Start the game at its normal entry point and exercise all screens plus gameplay; verify resolution/aspect, alt-tab/fullscreen, and common mod UI flows. |
| Native warp | Reuse shared GLSL logic, including separate map, entry, resolve and warp hull passes; preserve unbent layers, transparent sorting, marker alpha, depth and mip/cubemap sampling. No reduced-quality default. | Cockpit/chase/near-capital, overlapping lenses, foreground occlusion, fade/exit, braces and particles; compare images, depth and frame timing to reference OpenGL/Vulkan. |
| Optional renderer features | Audit OpenXR, HDR, FSR/upscaling, ray queries and optional advanced shadows, plus secondary editor/viewports. Capability reporting must be honest while developing. An unsupported option is a documented parity gap, not a checkbox silently accepted. | Positive tests on capable hardware plus explicit fallback behavior; no unrelated changes to Vulkan, OpenGL, non-Windows or editor defaults. |
| Release | Native debug/optimized Windows builds, stable activation/config, repeatable screenshots and frame traces. | Full matrix above; hardware and WARP differentiated; complete stock and Alcubierre runs; switch among APIs; instrument real CPU/GPU pass timings before optimizing. |

## Backend seams

- Window and renderer selection: `freespace2/SDLGraphicsOperations.cpp`,
  `code/osapi/osapi.h`, `code/graphics/2d.cpp`, and `code/cmdline/cmdline.cpp`.
  Append the enum and keep all serialized values and default behavior stable.
  Derive HWND from SDL only on Windows. Never ask SDL for an OpenGL/Vulkan window
  to display the D3D12 swap chain.
- Draw and resource API: use `code/graphics/vulkan/gr_vulkan.cpp` to audit
  the shared call contracts; do not copy Vulkan-specific state assumptions.
  Check the bitmap manager, global GPU heaps, shader warmup, profiling and
  readback callers as well as the dispatch table.
- Warp render graph: the shared ordering is in
  `freespace2/freespace.cpp`, `code/model/modelrender.cpp` and
  `code/render/batching.cpp`. Follow the current Vulkan pass contracts around
  `VulkanDrawAPI.cpp` and `VulkanPostProcessingDistortion.cpp`,
  then verify output parity against the game. State transitions, resource
  ownership and in-flight lifetime have to be designed for D3D12, not removed.

## Native implementation history

The entries below describe the scope and limitations at each earlier checkpoint.

The stock default-material primitive hook now has a native implementation:
shared color/texture/clip/depth/stencil state, native uploaded buffers and
bitmap mips, stock translated VS/PS, per-pass root tables, and indexed fan
expansion. The geometry adapter records actual model material-group index
ranges. A separate development pipeline now binds the real stock forward
diffuse ModelData block, texture array and depth, with a native Windows
pixel fixture for 16/32-bit indexed geometry, texture layers, ordered depth
and alpha cutout. The fixture is not a stock-game start; model variants and
the game selector are not yet registered. An engine-facing callback now
joins the native forward pipeline to the shared indexed group, bitmap and
uniform interfaces; unsupported variants fail explicitly. Its projection
input names the source depth convention and does not alter stock backends.

Texture state now commits when the native queue accepts a command list, not
when a copy is recorded or when the subsequent swap succeeds. Dropping a
recorded upload does not change the last submitted texture state, and GPU
objects are retained until the reused frame slot's fence has been waited.
The Windows probe includes a discard/retry with a subsequent sampled-image
readback. The common shader audit now checks reflected register/array ranges
against DXIL and compares vertex/pixel user varyings for compiled pairs.
These are development gates, not substitutes for the actual Windows mission.

Native descriptor reservations now keep a matched resource/sampler page per
draw, with each page retained by its frame slot until the fence is retired.
Rollover no longer limits even a dense model layout to one sampler page;
this is a correctness safeguard, not yet a performance benchmark.

Scene composition uses a separate checked single-sample fullscreen target. The
top-left D3D12 variant of the stock procedural triangle is tested with an
asymmetric HDR source for the stock tone mapper. The development viewport has an explicit SDR composition
FP16 target for scene + overlays and a final whole-frame SDR gamma leg, ordered like
the stock Vulkan path. The Windows fixture checks an alpha-blended overlay
before gamma and repeats composition after discarding a recording. These are
prerequisites; the shared game HUD, menus, HDR output, and resolution/fullscreen
flows still need to be routed and exercised.

The engine-linked viewport fixture also creates BGRA and R8 mask bitmaps
through the real bitmap manager, then draws them through the shared primitive
callback. Its pixel assertions cover BGRA channel order, a tinted mask
blended over an opaque stock primitive, and retrying the initial bitmap
upload after discarding the command list. The linked fixture is part of the
opt-in full Windows verification, not the routine standalone WARP smoke.

Opaque textured forward models can now select dedicated unlit/lit and SDR/HDR
stock shader pairs. The PSO cache distinguishes both flags and the audit
checks top-level ModelData plus the eight-element light array layout in both
SPIR-V and DXIL. The linked fixture submits an indexed textured primitive via
the shared model and uniform callbacks, then compares unlit and ambient-lit
readbacks. This does not enable the game selector or cover shadowed, deferred,
translucent or Alcubierre materials.

A private bridge now installs a subset of the real game-facing dispatch onto
the native viewport. It defers early clears until it knows whether a frame
will contain scene geometry, copies or tone-maps the completed scene before
the shared UI overlays, and applies SDR gamma once at flip. It restores the
previous dispatch and graphics state during teardown. The Windows fixture
uses the actual SDL development window factory and checks the early-clear
sequence, a negative OpenGL clip-space Z, viewport placement and callback
restoration. Ordinary GL/Vulkan startup is unchanged; there is no DX12 game
selection. Briefing/tech-room model previews, general render-to-texture,
movies, the remaining scene passes and Alcubierre still need production
routing and native Windows validation.

The bitmap adapter now identifies BC DDS through the bitmap manager's
storage type even when its flags are cleared, accepts 8-bit coverage, and
expands packed A1R5G5B5 channels to BGRA. It checks the slot signature and
does not alias unsupported texture collections as 2D. The legacy-color
fixture uses a CPU-backed bitmap; real DDS/PCX VFS assets, expanded PNG and
multi-channel mask formats still need parity verification.

The private startup owner now combines the actual SDL factory, shared
clip callbacks, and bitmap-manager initialization and teardown. It refuses
to replace a live backend. It borrows the main viewport registry entry
while active, but remains outside the renderer selector. The development fixture enters through
this owner, checks duplicate ownership rejection, and exercises tech-room
style depth-tested model draws without opening a gameplay scene. Same-box
and disjoint-box depth clear assertions distinguish a clipped clear from
accidentally erasing the whole menu depth attachment.

The adapter uses the decoded allocation for still PNG palette and gray
expansion, and reads RGB/RGBA as mask coverage when explicitly requested.
Opaque stock forward models also bind an independent glow texture, with
separate packed animation indices and fence retention. The twelve-family
optional shader pack audits all 24 stages, including the new glow register
ranges. Fixtures cover RGBA mask coverage and a tinted stock glow pixel.
Native runs with these changes, actual VFS assets, public startup, the
remaining material families, and Alcubierre verification are still gates.

The private bootstrap shares the stock screen layout and restores its state
when the development owner exits. The frame bridge routes dynamic 2D bitmap
targets through the stock bind, draw, clear and sample hooks, with optional
depth and retained GPU resources. Both stock model and primitive draws
reflect clip Y for RTT, matching the existing positive-height Vulkan target
viewport; an asymmetric draw-and-sample fixture checks row orientation and
clip alignment. Static readback, cubemap faces, RTT mip generation and
dedicated blits are still open. The forward diffuse model supports depth,
blend and write masks, and stock fog for its lit/unlit, SDR/HDR and glow
variants. The fog vertex permutations preserve source clip distance before
the D3D12 depth conversion. This does not add the missing material families.

The normal game-effect snapshot hook can record an HDR scene copy and then
restore the active scene attachments without a clear. When shared batching
queues lens draws, a separate HDR snapshot can generate mips on demand.
Between lenses a dedicated refresh leaves the original distortion snapshot
intact; if no dedicated source is available the ordinary snapshot is the
fallback. An opt-in development hook now binds the stock direct Alcubierre
ray pass to that HDR input and the active scene depth, with audited
uniforms, stock batch vertices, and no cubemap. The private bridge now
lets shared batching queue a direct-only lens inside an active scene.
It does not advertise generic distortion: adaptive map, entry and resolve
paths, ordinary distortion, and visible output still need validation.
An embedded-shader fixture distinguishes the ordinary snapshot from the
updated smallest lens mip. Linked fixtures also cover startup, target
orientation, and known-pixel model blend/depth and fog. No linked Windows
engine runtime or physical GPU validation has run for this checkpoint.

Private startup can own the platform object like `gr_init` and report
native constant-buffer limits. The shared uniform ring can now take real
queue checkpoints: unsubmitted work is pending and discarded frames resolve
against the last actual submission. Primitive and textured forward-model
stencil and color-write gates are installed; actual HUD acceptance and
untextured/outline model rendering remain unverified.
A file-backed fixture covers indexed PNG and PCX, including independent
palette color, raw indices and HUD coverage. Audited DXIL is checked at
private startup; shader warmup maps only installed exact permutations.
The stock batched color path handles homogeneous file-backed EFF texture
arrays and keeps replaced resources fence-retained. ANI/APNG arrays,
layer-filtered sprites and motion-vector output remain gaps. The Rocket
adapter draws stock indexed textured or untextured triangles, with logical
translation, native scissor and alpha; full SCPUI and other UI backends
are not verified. Shared sphere geometry and line width are routed.
The private batcher releases its own buffers before renderer teardown, and
the linked fixture checks initial snapshot, far lens, refresh, then near
lens via the real queue. The desktop dispatch audit reports null required
hooks, not full capabilities. Complete UI, movies, remaining model passes,
runtime restart verification and actual game startup are still gates.

Private startup now owns the stock shared uniform manager and path
renderer. The native NanoVG adapter uses the stock edge-AA shaders and
software scissor, with native stencil for concave fills; RTT and animated
NanoVG textures are still gated. The native movie path draws stock YUV420
planes from owned streamed bitmap revisions. Recorded draws retain
older texture revisions through the frame fence, including same-list
replacement. File-backed EFF streams support single-mip, uncompressed
still images at the original dimensions; an 8-bit file-backed mask is
accepted only for PCX coverage. User-backed APNG HUD updates also support
the stock packed-color to coverage conversion. Compressed and array EFF
updates remain gated. The linked fixture checks the real path renderer,
movie color revisions, and replacement of an ordinary file-backed frame.

The linked direct-lens fixture also compares a stationary on-axis lens
sampling a frozen red HDR snapshot against a blue no-lens control at
the interior pixel. This can detect a no-op or unbound scene source
once run. It is not a moving-field optics comparison. These added
linked fixtures have not run on Windows at this checkpoint.

The private composition path can now run the stock SDL3/DX12 ImGui
overlay with its own font atlas descriptors and submission-retired
draw slots. External texture IDs and callbacks are deliberately
unsupported. Homogeneous color ANI and decoded 32-bit APNG assets can
use native bitmap arrays; the fixture distinguishes two APNG frames.
The ordinary non-thruster distortion draw uses the stock shader and
an independent pre-distortion scene source, but generic distortion
capability remains off pending thrusters and wider game acceptance.

The screenshot hook queues one opaque PNG from the final SDR drawable
on explicit request. Native readback supports a full top-down RGBA8
buffer with D3D row padding stripped, and it does not add a readback
or CPU wait to routine present calls. This does not implement the
offscreen icon/readback, HDR or scripting blob paths.

The private renderer can save a GPU-native pre-gamma composition and
restore it for pause/pop-up backgrounds without recapturing a swap
buffer, applying gamma twice, or waiting on the CPU. Discarded capture
tokens are dropped and restored images stay alive until submission.
Stock soft particle triangle/strip draws can sample native forward
scene depth in a scoped read pass with its writable DSV unbound.
Deferred-depth particles, point sprites, motion and filtered layers
remain gated.

A non-MSAA G-buffer resource seam separates five writable targets from
lighting input views and an independent composite image, then resumes
forward drawing with scene depth preserved. A private opaque HDR diffuse
G-buffer path and stock ambient additive resolve use these resources.
An opt-in single-type point-light pass uses the stock indexed sphere,
view-space attenuation and BRDF. The private G-buffer can consume a
validated stock batched transform table through a frame-owned raw SRV.
Other light types, RTAO, shadows, deferred point particles and public
capability remain gated. Linked fixtures pass real stock model and
transform data to these stages, but their Windows output is not verified.

Bounded legacy DDS reading can stage a native six-face cube and authored
mips; the direct lens can bind that cube or use stock no-environment
fallback. The loader also accepts stock-marked DX10 BC7 single cubes
with authored mips and native UNORM sampling. Other DX10 formats,
multiple cubes, resized software fallback and generated mips are gated.
An opaque private HDR hull path consumes the stock 441-sample ModelWarp
lattice and preserves the signed-alpha marker for the lens. Linked
cube and hull fixtures have not verified runtime optical output.
Bounded same-queue bitmap
preloading now batches supported still and mask texture uploads during
stock paging without presenting or waiting per bitmap. Unsupported cube
and animation arrays retain the stock CPU/lazy fallback rather than
reporting false native preload success.

The private deferred pipeline also covers stock unshadowed directional
lights and a non-batched HDR normal/specular model permutation with
independent bitmap maps. Shadowing and mixed material permutations are
still gated. Private startup owns the shared stock model vertex/index
heaps, with teardown before callback release; stock model unload must
still occur before the development owner is destroyed.

The native pass-1 Alcubierre writer generates the stock packed optical
transport into a separate float32 target. Its SRV is scoped to the write
recording, bubble and effort and cannot be exposed after discard. The
private lens can opt into paired pass-1/pass-2 adaptive rendering, with
the stock map acceptance, exact trace fallback and sampled scene depth.
The default shared lens route still uses direct tracing. Entry, map/entry
combination and layer passes remain disabled, and the native adaptive
optical image has not been verified on Windows.

The private deferred pipeline adds stock unshadowed cone volumes and a
normal/specular/AO variant. Baked AO red feeds the ambient visibility
channel; green modulates diffuse/specular before lighting. Model PSOs
apply solid/wire state and OpenGL-compatible filled-face depth bias.
These are separate exact shader/PSO subsets, not global graphics
capability claims.

The private stock light providers can also submit the unshadowed tube
cylinder, using the stock attenuation and material response. The exact
normal/specular/AO/glow variant writes glow to the emissive G-buffer,
which seeds the composite before all light additions. Stock light
collection and shadowed, environment and post-processing paths still
need integration and runtime verification.

The entry-depth pass has its own native float target and recording
lease. It writes stock view-axis entry depth and validity, not hardware
Z. A private pass-4 resolve uses exact entry retrace only with valid
transport and full-resolution entry maps for the same bubble; it can
fall back to pass 2 or direct tracing. Explicit private sprite draws can
consume the matching entry map using stock near/far filtering and the
corrected drawable-to-map row mapping. Shared pre-lens/far and post-lens
particle scheduling, multi-field layer ownership, and GPU validation
remain open. The optional debug device emits native
command-list scope markers without adding dependencies or balance changes
to normal rendering.

An opt-in adapter packs the actual stock unshadowed light list, applies
stock cockpit profiles and resolves directional, ambient, point, cone
and tube lights without global state mutation. Shadow-enabled and
unsupported light lists fail closed. The private unlit diffuse G-buffer
variant sends base color to emissive while preserving depth and clearing
albedo RGB, specular and ambient visibility to avoid relighting.

## Combined recovery and desktop launch gate

This development worktree extends the history above. The native stock batcher
can prepare independent entry maps before far draws, retain them through
lens refreshes, and schedule matching near draws. Missing maps fall back to a
single unsplit draw for the affected field. This covers shared phase ordering
in fixtures, not measured in-game optics. The native viewport can own
separate world and cockpit depth/stencil attachments, and its bitmap service
can render and mipmap independent cubemap faces.

The development-only executable flags deliberately distinguish use cases:

- `-dx12_dev_probe` uses a hardware adapter for the diagnostic.
- `-dx12_dev_probe_warp` uses software rendering for the same diagnostic.
- `-dx12` or the advanced **Direct3D 12 (experimental)** renderer option
  selects the native desktop owner in Windows validation builds only.
  `-dx12_dev_game` remains an alias for older test instructions. Enable
  `-DFSO_D3D12_ENABLE_PRIVATE_GAME_VALIDATION=ON` alongside DX12 development
  support and the audited shader pack. The renderer is not selectable in
  ordinary builds, is not the default, and still checks the desktop profile.

The executable probe exercises the stock VFS and desktop UI setup, then
verifies a retail player-menu bitmap by readback. It does not load a mission.
`tools/directx12/desktop_preflight.py --require-validated-launch` is expected
to reject normal release readiness until there is native test evidence.
An assigned callback or a successful build is not proof a renderer can play
a mission. Use a scratch retail installation and `-portable_mode` for a
private launch, since an ordinary game session can write pilot and settings
data. Do not enable VR, editor windows, HDR10, or unimplemented upscalers in
the stock test profile. The private menu offers only None and FXAA for
post-process anti-aliasing, and hides MSAA, HDR and raytraced-shadow controls.

Stock lightshafts use the audited shader, sample current world and completed
cockpit depth, and run after FXAA and before stock table effects. A new scene
cannot borrow a previous cockpit mask. The linked Windows probe covers those
paths but is separate from real stock mission visuals.

The HDR10 viewport encoder has a separate opt-in hardware entry point:
`-dx12 -dx12_dev_hdr10 -hdr 200,1000`. It requires successful output
negotiation, does not enable the regular HDR menu, and is not native test
evidence. The following optional paths do not change the shipping renderer or its
default settings. See [README.md](README.md) for invocation details.

| Area | What the current source supports | What remains unverified or unsupported |
| --- | --- | --- |
| HDR10 | Hardware-only explicit desktop path; distinct SDR screenshot and packed PQ readbacks in the linked probe. | Physical HDR output, display transitions, stock gameplay and normal HDR option. |
| SMAA | Opt-in desktop Low, Medium, High and Ultra using audited shader pairs and stock lookup textures. | Native visual/reference comparisons for the linked presets and normal menu support. |
| Ray queries | Explicit deferred first-sun and finite point/cone/tube receiver paths; each local receiver is opt-in and ineligible lights use ordinary shading. Added private ambient/IBL AO and inline rays for a narrow first-sun forward model path. | Native/game parity and positive forward coverage. |
| FSR | Opt-in AMD SDK dispatch and a controlled actual mission path for opaque authored-motion models, including an ambient/directional-only deferred profile, scaled depth and native-resolution HUD. Incompatible preflight cases use the native spatial path. | Native AMD run, complete stock and Alcubierre history/coverage, normal gameplay/setting. |
| OpenXR | Private headset probe, loaded briefing preview and controlled authored mission preview, with static batched desktop LOD capture and a once-rendered timer overlay. | Native headset run, general mission world, cockpit and HUD coverage, controller/mirror parity, and desktop pacing with a stalled runtime. |

The current-frame PNG callback can capture an active RGBA8 2D target or
desktop composition without presenting. It does not substitute an earlier
frame for an unsupported capture. The classic POF nebula thumbnail asks for
world-pass region pixels and is outside the private desktop readback scope.
Stock full-nebula missions and the nebula SEXP use HTL instead; the POF
thumbnail is legacy debug/editor-only and normally not compiled in.

During implementation, run focused Windows cross-compiles, generated shader
ABI checks, and the small standalone native probe. Reserve the opt-in linked
Windows workflow for the whole implementation candidate. Verify linked WARP,
stock mission and Alcubierre gameplay, and a physical Windows adapter as
separate results; say explicitly when a test environment is unavailable.
