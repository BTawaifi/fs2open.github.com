# Attach an authored collision mesh to a bone

Standalone authoring utility for the local POF Tools 1.5.3 SKIN branch (feature/skin-chunk at a93e791c). The original editor and game are untouched. It accepts non-convex geometry and holes without converting the authored triangles to boxes or a convex hull.

## Workflow

1. Make a low-poly watertight collision shell. Apply transforms, triangulate, weld coincident vertices, and make normals face outward. Export Wavefront OBJ positions/triangle faces in FreeSpace submodel-local XYZ axes and model units. This utility deliberately does not guess a Blender convention, units, placement, or handedness.
2. Pick a valid POF 23.02 with SKIN plus a named parent bone. Supply the X/Y/Z bone-local displacement for the proxy origin. Use zero displacement if the OBJ already contains the intended bone-local displacement.

    .\attach_obj_proxy.exe input.pof output.pof authored_ring.obj Bone.001 proxy_ring 0.2 0.3 0.4

3. Use the output in a test-only ship definition. Fire through a designed gap and into a solid surface before and after moving the parent bone. The tool leaves existing hull collision policy unchanged. If the original visible mesh should not collide, deliberately set $nocollide_this_only on that visible submodel through your normal authoring path and retest.

For multiple custom shapes, repeat using the previous output as the new input, a fresh destination, and a unique proxy name. Each mesh becomes a separate authored rigid proxy.

## Rules, limitations, and safety

- One connected, closed, outward-wound triangle shell per invocation. OBJ metadata for material, normal and UV is ignored; all collision faces get the invisible texture. Outward triangle winding sets the face normals. Degenerate, duplicate, ambiguous, non-finite, open, inward, and topologically non-manifold input is rejected; unused/coincident vertices must be cleaned before import.
- Topology is validated, but a self-intersection scan is not performed. Check shells for geometric self-intersections in your DCC editor. Avoid performance-heavy visual meshes as proxies. The proxy moves rigidly with its chosen bone; visual GPU blending doesn't bend its collision triangles.
- Require name prefix proxy_ (maximum 31 ASCII bytes with letters, digits or underscore) to avoid reserved POF submodel naming semantics. Input and output must differ and the destination must not already exist. Source POF and OBJ are read-only.
- Round-trips the complete generated POF before creating the output. Checks original raw SKIN bytes and authored triangles/indices/winding, texture table, proxy marker, offset and parent. Copies original chunks verbatim apart from necessary HDR2 bookkeeping and TXTR only when the invisible texture must be added.


### Exact overlap query limits

The engine's explicit checkHullMeshOverlap query supports up to 512 triangles and 2,048 input points per proxy. The CLI emits a warning when an otherwise valid mesh exceeds either count and still exports its complete authored triangles. Such a proxy is not supported by that exact pair API; this importer does not promise that an oversized mesh meets a particular projectile- or ray-query performance target. For exact pair testing, simplify the shell while preserving intended holes, or author several smaller, individually closed proxies and query their pairs explicitly.

A geometric hole remains a hole in the authored proxy; point/cast results also depend on all other eligible geometry on the model. Existing visible hull collision is intentionally preserved. BSP and skin flags make the new geometry invisible but collision-eligible: the stored POF child names the selected bone as its parent, uses the requested local offset, receives the invisible texture and $collide_invisible, and starts with no branch-disabling property of its own. Do not place a proxy under a parent with a no-collision-subtree setting. The tool rejects that ancestry rather than emitting a misleading noncolliding result. The CLI neither fills holes nor detects geometric self-intersections; use a DCC solid check and a real center-hole miss / rim-hit mission after editing.
## Build against your local POF Tools

Use the same Rust compiler as the local compiled pof library. The tests reused Rust 1.97.0 (2d8144b78) and the existing target/debug/deps/libpof-788f74a623101ba3.rlib:

    $deps = 'D:\Games\FreespaceOpen\tools\pof-tools-src\target\debug\deps'
    rustc --edition=2021 -L "dependency=$deps" --extern "pof=$deps\libpof-788f74a623101ba3.rlib" attach_obj_proxy.rs -o attach_obj_proxy.exe

If the cached library doesn't exist, build the local pof crate via Cargo into a separate scratch target, then replace the library path. The report describes linking against a local library, not permission to redistribute that compiled dependency.

## Offline proof

- Torus/ring attached to Bone.001: 128 authored positions / 256 winding-preserved triangles.
- Concave cavity attached to Bone.001: 16 / 28.
- Rigged Figure, arm_joint_L_2: ring worked with existing invisible texture table.
- Five refusal cases passed: missing parent, duplicate proxy, existing output, open and inward-wound shell. Negative tests left no new output and source POF SHA-256 did not change.

The proof folder contains local test artifacts. Reproduce from the source, this guide, and the original OBJ proof meshes. These offline importer checks complement, but do not substitute for, native engine projectile and collision mission runs.
