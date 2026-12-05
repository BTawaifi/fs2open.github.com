# Staged DX12 stock deferred MSAA resolve

This stage does not enable MSAA in the game. The ordinary setting still
rejects it. `compile_msaa_resolve_probe.py --out BUILD/msaa` accepts the same
Shaderc, SPIRV-Cross and DXC options as the other shader probes. It compiles
and audits three shader pairs (4×, 8×, 16×), separately from the default
shader pack. Use exactly the pair whose manifest matches the source samples.

`StockMsaaResolve` accepts five already-rasterized MSAA targets (scene,
position, normal, specular, emissive) plus a typeless D24/S8 depth target.
It requires equal extents and the same quality-zero sample count in every
source. It temporarily transitions all six sources for shader reads and
returns them to their original writable states. Its output is the existing
single-sample G-buffer color formats plus depth, using the view-space
median/weights from the stock shader so the resolved material and depth
agree at edges. It does not resolve stencil or velocity; callers must
preserve/init stencil and avoid this route when native motion is selected.

First link this adapter with a private matched G-buffer raster producer.
Consume its resolved geometry before deferred lighting; GL/Vulkan use the
same ordering. A Windows regression must vary color, position, material
and depth by sample (a uniform clear cannot distinguish a joint resolve
from a hardware color average). Include empty/background pixels, disjoint
foreground/background depths, world/optional cockpit scopes, unsupported
sample/format rejection, and single-sample fallback with MSAA disabled.
This stage's compiled shader and ABI checks do not prove GPU pixels.

## Paired raster validation

A fresh cleared world scene can explicitly call
`SceneTargets::beginMsaaDeferredGeometry`. The phase seeds the MSAA emissive
attachment from the preexisting single-sample sky/background, then clears the
multisampled depth and other MRTs. Stock deferred model draws use a PSO keyed
by the producer's sample count. Call `resolveMsaaDeferredGeometry` on that same
recording and upload ticket before entering decals or deferred lighting.
The optional phase refuses cockpit-only, motion-vector, non-cleared, and
sample-count-changing requests. It cannot retain preexisting world depth;
the caller must not draw depth-tested foreground before beginning the phase.
The ordinary game bridge still does not select this route.

Build the standalone probe with the audited stock shader pack for its
scene-copy pair, then point it at the MSAA shader output:

```powershell
fso_dx12_probe.exe --warp --debug --msaa-shaders BUILD/msaa
```

The opt-in offscreen fixture performs an actual sample-frequency 4× raster
draw, not just a multisampled clear. Three far samples and one near sample
have different scene/material/depth outputs. It verifies that the chosen
material and depth agree, that the untouched background's emissive seed
survives, and that deferred lighting rejects an unresolved MSAA phase.
The adapter also requires the device to report multisample shader loads for
the actual typed color and depth SRV formats.

The private stock engine bridge can inject an audited pair and use the same
phase through the stock deferred model dispatch. Normal MSAA remains Off.
The existing world resolve callback is called before deferred lighting even
with normal MSAA Off. The later cockpit depth scope deliberately stays
single-sampled; no-post or per-scene override likewise uses its prior route.
Projected decals are available only after the world resolve switches back to
single-sample attachments. They sample the distinct resolved normal copy and
read-only resolved depth view. Unresolved decals, stencil, direct color/depth
clears, and non-model raster are rejected rather than applied to the wrong
attachments.

With the optional private MSAA pack embedded, run
`fso_dx12_viewport_probe.exe --stock-msaa --debug` for the real stock-model
bridge test. It checks 4× world and 1× cockpit attachment selection, that
world lighting reads the resolved 1× targets, normal no-post bypass, and
visible pixels from actual textured stock geometry. It also compares an
in-bounds projected glow decal with the same decal projected outside the
resolved surface. Native runtime results
are separate from shader audit and Windows cross-compilation.
