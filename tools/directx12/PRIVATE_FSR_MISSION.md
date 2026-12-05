# Private stock-mission FSR slice

This is a controlled engine-validation profile, not a player setting. The linked `--fsr-bridge` fixture and any compatible stock mission still require native Windows GPU validation.

## Prepare and launch

In addition to the documented Windows DX12 private game build and audited stock
pack, configure `FSO_D3D12_EMBED_PRIVATE_COMPUTE=ON`,
`FSO_D3D12_EMBED_PRIVATE_FSR_MISSION=ON` and
`FSO_D3D12_FSR_SDK_DIR=<matching DX12 SDK headers>`. Set the
`FSO_D3D12_FSR_MISSION_SHADERC`, `FSO_D3D12_FSR_MISSION_SPIRV_CROSS`,
`FSO_D3D12_FSR_MISSION_DXC`, and `FSO_D3D12_PRIVATE_COMPUTE_DXC` paths for
the same audited toolchain. CMake embeds fourteen audited stages; launch
accepts only the installed, matching DX12 runtime directory, not loose shaders.

In a scratch profile, leave ordinary FSR, HDR, native-resolution HUD, MSAA,
AA, environment capture and other private feature switches off. Enable
stock post processing, set bloom to zero, and keep table effects and lightshafts
inactive. With an even-sized drawable and the controlled mission prepared:

```powershell
& .\fs2_open_<build>.exe -portable_mode -window -dx12 -no_deferred -shadow_quality 0 -soft_particles -bloom_intensity 0 -dx12_dev_fsr_mission "C:\path\to\verified-dx12-fsr-runtime"
```

An eligible temporal frame selects a half-resolution world and preserves the
native HUD route. An ordinary cockpit view, active Alcubierre transit or
unsupported temporal background selects the regular full-resolution native
path before world raster. A drawable that cannot divide exactly follows
that same native path, and a skipped/minimized frame advances neither SDK
nor object history. The game still renders once. The native path
retains stock world/cockpit/distortion passes, renders without SDK jitter or
motion attachments, and invalidates temporal history before reentry. The
engine logs that selection separately; it is not an FSR witness. Content
outside the supported mono profiles or an unexpected world draw
after temporal raster starts fails closed rather than skipping or replaying.

For a positive temporal result, switch to a compatible external view or
author one from startup. Record loader/provider, exact mission, any
rejection, and GPU output separately. The first accepted temporal frame
reports `DX12 private stock mission FSR: authored scene and SDK dispatch submitted`.
That is a submission witness, not proof of GPU completion or visual correctness.
Do not infer compatible mission results from the linked synthetic viewport fixture.
The [original prop asset and FRED recipe](MISSION_PREVIEW_ASSET.md) can serve as
the separate opaque controlled baseline.

## Forward and deferred comparison

Start with the command above for forward. Repeat the same mission and camera
without `-no_deferred` and verify that stock deferred lighting is actually on.
The temporal deferred route requires one world G-buffer with a real, opaque
authored motion draw, and allows stock ambient and directional lighting only.
Do not add point/cone/tube lights, fog, projected decals or secondary deferred
passes. Use moving rigid and batched geometry and an unobstructed background
to check prior-pose motion, depth edges and low-to-native-size reconstruction.
Retain separate logs and captures for forward and deferred. The submission
witness alone cannot establish motion-vector correctness; the linked
`--fsr-bridge` fixture does not test the stock deferred route.

## Mission author contract

- Use a single ordinary perspective world camera with a full viewport and no viewer ship cockpit draw. Do not use XR, subspace effects, supernova, environment capture, or a nebula.
- For temporal rendering, use no procedural star sprites, sky models or
  motion debris. Empty background is the simplest baseline. Static,
  nonanimated stock sky bitmaps are also eligible: they use the same world
  projection jitter and rotation-only history on exact far-depth pixels
  without authored vectors. Changes to the bitmap set invalidate history
  before raster. Stock initialization may insert a default sun even with
  none authored; keep its sprite behind the temporal camera. A hidden sun
  still contributes stock directional lighting.
- Use ordinary opaque objects with stable engine signatures, real object-position/orientation draws, immutable model heaps, and supported model/submodel geometry. Avoid clipped or deformed effects, animated ship shaders, translucent geometry, native shadows, decals, engine glows/trails, beams, shields, explosions, and debug world primitives. At least one real opaque model must be submitted; a blank scene is not a positive test.
- For the optional terminal particle test, author unlayered soft triangles with stock straight-alpha or additive blending, without distortion. Every nonempty stock batch must belong to that class. Additive marks both masks fully wherever post-depth-fade RGB contributes, regardless of source alpha; black or fully occluded fragments leave both masks untouched. Unsupported queued entries reject the frame rather than being silently omitted.
- Alcubierre and cockpit results in this mode are native-size spatial
  frames, never motion-matched temporal optical reconstruction. MSAA
  remains outside this test profile. The separate linked
  synthetic diagnostic has its own predeclared direct-lens bypass; it is not
  evidence that a stock mission entered the native spatial branch.

## Frame boundaries

Preflight once after stock CPU camera setup and before scene raster. Confirm there are no pending stock batches and pass the supported-camera/background/content decision to the private bridge. The stock renderer still renders once; unsupported later draws fail closed.

After the opaque pass and remaining allowed world producers, validate the complete pending queue, then consume the original stock phase once as terminal soft particles. Do not also run the ordinary mixed and distortion flushes for this profile. On any failure, abandon the recording and clear that private pending queue (including borrowed upload items); never replay the scene in the same frame. HUD uses the ordinary native-size post-scene route. Only the actual accepted viewport ticket updates temporal camera and object history.
