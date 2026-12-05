# Private native DX12 OpenXR probe

This is a separate Windows validation executable. It does not enable gameplay VR,
change the player's renderer, run any mission code, or run in the default CI job.

1. Configure the Windows MSVC engine build with
   `-DFSO_BUILD_D3D12_DEVELOPMENT=ON`, `-DFSO_BUILD_WITH_OPENXR=ON`, and
   `-DFSO_D3D12_SHADER_PACK_DIR=<prepared pack>` (see the shader pack steps in
   [README.md](README.md)).
2. Build just the opt-in target:
   `cmake --build <build> --config Release --target fso_dx12_openxr_probe`.
3. Connect the headset and select its OpenXR runtime in Windows. Run
   `fso_dx12_openxr_probe.exe --debug --frames 60`. The optional `--debug`
   requires Windows Graphics Tools. Put on the headset, look straight ahead,
   and optionally confirm the expected colored checkerboard ahead and smaller
   fixed HUD checker below center. This manual check is separate from the
   probe counters. Keep the runtime/GPU and headset model in the test report.
4. Repeat with `--stock-packet` to exercise the actual stock model queue,
   material settings, uniform ring and immutable prepared-packet capture.
   It queues one controlled textured indexed quad, captures it once before
   starting the session, and reuses it plus one retained stock bitmap HUD
   for both eyes. No packaged POF asset, desktop window, or game tick is used.

Both modes create the device on the hardware adapter LUID required
by OpenXR, check the required feature level, and record both eyes through the
linked OpenXR eye renderer, FP16 scene/composition targets and stock SDR encode.
The default mode uploads an immutable two-layer texture and requires recorded
checkerboard and HUD draws for each eye with different CPU-projected checker
centers. The stock-packet mode requires successful projection layer submission
through the captured model and retained HUD callbacks. Neither mode reads back
or verifies what the headset displayed. A software/WARP fallback, absent runtime,
unavailable headset, no renderable stereo frames or teardown error is a failure,
not a pass. With `--debug`, D3D12 debug-layer errors and message overflow fail
the test. The watchdog limits native/runtime hangs in this separate process.

A pass reports successful synthetic per-eye recording and OpenXR compositor
submission on that machine. It does not verify the game's prepared POF/cockpit/HUD capture, desktop mirror,
runtime diversity, controllers or interaction. The counters do not prove which
pixels the compositor finally displayed; verify the visuals in the headset too.

## Private in-game briefing model preview

After validating the standalone probe on the same Windows/runtime system, a
validation build can launch the normal game with
`-dx12 -dx12_dev_xr_model_preview` (do not add `-vr`). Open a mission briefing
and select a regular ship closeup. The optional preview borrows the game's
actual D3D12 queue/device, and refuses a runtime-adapter mismatch or absent
headset. It records the selected loaded POF's opaque primary LOD hull and its
supported rigid child hierarchy after the ordinary desktop Present. The
original briefing continues to draw on the desktop.

Visible children use their authored parent-relative offsets. Blown-off and
thruster subtrees are excluded. A visible moving, pose-mutated, translucent,
view-dependent, damaged or alternate-LOD branch, or a required replacement
texture, rejects the entire preview instead of silently hiding geometry.
Ordinary authored base texture animations can use up to 256 frames. Both eyes
consume one verified frame selected with the desktop closeup's stock mission
clock and selector; invalid timing, a stale selection, or an unverified bitmap
sequence rejects the preview. Other animated maps/effects are not added.
When the desktop briefing uses a supported single-line stock bitmap-font title,
the preview can retain a small opaque strip containing the already-drawn title
and its original background. Both eyes reuse the strip at its original pixel
size. Unsupported fonts/crops, absent or discarded desktop recordings, and
strips that do not fit the eye are omitted. The title is not rerendered, and
there is no gameplay HUD or briefing controls in the headset. This is not
VR gameplay or a full replica of the closeup: glow effects and shadows are
not drawn into the headset. An absent/unsupported selection stops the preview rather than requesting
another XR frame. Commit/briefing transitions do not call the XR frame loop.

An active usable preview uses OpenXR frame pacing on the game render thread;
this can delay desktop frames even while not focused, and a stalled headset
runtime can block it. The 4 ms limit applies only to waiting for the acquired
eye images; the native frame wait has no application timeout. Teardown polls
briefly for STOPPING and then still has to retire queued GPU work and destroy
native objects. It is not a guaranteed time limit or a standalone watchdog.
Keep this option off in ordinary play and use the separate probe first.

### Private loaded-mission prop slice

Use a private validation build with OpenXR support, physical matching DX12 GPU,
and a headset runtime. Launch with `-dx12 -dx12_dev_xr_mission_preview` (not
`-vr` or the briefing preview flag). Disable shadows. Use a quiet first-person
single-player test mission. Start with one prop, then place up to four
mission-authored FRED props wholly inside the desktop view. A prop spawned
at runtime by Lua or SEXP does not qualify. Use single-submodel, single-LOD
POFs with opaque RGB and no auxiliary maps or glow effects; give classes
`$Flags: ("no lighting")` for the baseline test. Do not add other rendering
objects, even offscreen. Avoid scripted object rendering, scene/lens effects,
nebula and transits. The player hull is not in the ordinary first-person
world queue; the cockpit stays desktop-only.

The stock world queues each prop only once. The first single-submodel test
uses the same private unbatched path described above; supported multi-submodel
props keep their ordinary desktop batch. The preview retains each object's exact
insertion range and uses the stock globally sorted draw order. Both eyes submit only after the exact
desktop command list was accepted. The first accepted stereo projection
prints “recorded both eyes and submitted the stock world prop projection”.
A clipped/offscreen prop, another object contribution, a missing draw, or
changed asset/texture lifetime rejects the whole projection.
This is neither a perceptual headset result nor full VR gameplay. Remove the
flag for identical ordinary desktop renderer policy. Active runtimes can pace
the game thread in `xrWaitFrame`; the 4 ms limit applies only to XR image wait.


For the directional-lit variant, drop `"no lighting"` from that prop class and
use a POF with valid vertex normals. Disable environment mapping as well as
shadows. Test with zero or one ordinary sun first, then add a second coloured
sun. The supported ceiling is the stock buffered directional-light count.
Any point, cone, tube or explicit ambient light object rejects the lit slice;
the stock global ambient term remains supported. Pose and translations of the
head must not rotate the suns with the camera or change their intensity; their
view vectors and stock forward specular are evaluated separately for each eye.
This uses the stock forward-lit shader, not the desktop deferred-light resolve,
and is not a claim of pixel parity. Lit and unlit props may be mixed; the
local-light/environment restrictions apply to the complete projection if it
contains any lit prop. An all-unlit set ignores unrelated lights.

With the stock VFNT bitmap-font mission timer enabled in this control mission,
the same native projection can also carry its `MM:SS` digits. The ordinary
timer invocation is not replayed: its stock glyph draws (including any
enabled shadow pass) write to both targets. The second target stores
transparent premultiplied coverage with the exact original clipping, and its
accepted desktop command list is required before either eye can sample it.
The digits retain the desktop panel's aspect ratio in an eye-relative overlay.
Their frame artwork, time-compression multiplier, scripts, cockpit displays,
other gauges, flash, and popup overlays are not included. Unsupported font,
blend, texture, drawable extent, target, or submission state leaves the
desktop timer unchanged and omits the optional eye overlay.


For the multi-submodel/LOD case, use one authored prop with a rigid child in
each of two POF detail trees, up to four unique LOD roots and 128 total
submodels. All nodes must be static; do not add animation, damage/debris,
thrusters, viewboxes, arcs, transparency, substitutions or extra maps. Move
the player across the authored LOD threshold while the prop stays inside the
desktop frustum. Both eyes should use the same actual desktop-selected LOD,
with its rigid child offsets and hidden-row mask. The diagnostic neither
selects LOD independently per eye nor disables batching on that desktop prop.
Temporal/previous-row batches, mixed LOD buffers and unclaimed rows are
unsupported and omit the complete projection rather than mixing geometry.
