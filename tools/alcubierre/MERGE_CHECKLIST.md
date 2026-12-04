# Alcubierre: upstream merge checklist

**Verdict: ready for review; hold the merge until the runtime gates below pass.**
This stack carries the solid-collision behavior from `bdf6789b`. It does not
restore phasing, add an exit snap, or change warp damage tuning.

## Pass 1: bases, dependency pins and packaging

- [x] Compare the feature with the fork's `master` (`e76e844d`) and upstream
  `master` (`e2236685`). Both trial merges were conflict-free. The fork is
  behind upstream, so use the upstream compare for feature review, not the
  much larger fork-master diff. The review branch starts at upstream master.
- [x] No changed submodule pins, third-party manifests, CMake dependency
  versions, or CI workflows relative to upstream. Existing libRocket pin
  checked out. All three new shader includes are in the embedded source list.
  Vanilla assets and the separate, opt-in demo data were kept distinct.
- [x] Verify the rebased tree retains upstream's turret protection SEXP and
  editor reorder wiring. No conflict markers or whitespace failures.
- [ ] Before merging, fetch upstream again and run the required upstream PR
  checks on the resulting merge SHA. Repeat this checklist if relevant base
  files moved.

## Pass 2: runtime and compatibility seams

- [x] FRED reorder header now declares its own container dependency instead
  of relying on a PCH or a prior include. No editor slot logic changed.
- [x] Silent subsystem death now tracks committed children that are also
  explicitly named by the same SEXP. They no longer produce a second
  notification or host callback. Scope guards detect a class replacement
  initiated from Lua. Existing mods keep the legacy destruction hook timing;
  only mods with Alcubierre interfaces enabled receive the precommit hook.
- [x] Checked the new turret SEXP against the operator registry, argument
  typing, evaluation and help; the warp brace operator has its own ID and
  remains opt-in. The new control is appended and unbound, and legacy custom
  `FSO::Alcubierre` fireballs remain distinct from native warp.
- [x] Traced ordering from transit movement to ordinary object collision to
  deferred completion, then checked stock/default and multiplayer fallback
  branches. This was source review, not live contact or network evidence.
- [ ] Windows gameplay: compare conventional warp and a stock campaign
  against master. Test a clear exit, a capital 10 km ahead, a moving
  transport at arrival, and a braced intercept with and without a long
  frame. Confirm abort returns control, and compare hull damage from a
  normal ram vs Alt+J so the drive does not become a better weapon.
- [ ] Classic FRED + QtFRED: reorder ships/props/waypoints; round-trip native
  warp, legacy fireballs, and a mission using both new SEXPs.
- [ ] Host/client: native warp falls back to conventional and braces stay
  disabled. Test a parent-plus-child silent death, including a script hook
  that repairs or replaces a subsystem, and verify HP, logs and one
  notification per committed death.

## Pass 3: build and renderer validation

- [x] Linux Debug game and test executable linked without graphics backends.
  GoogleTest: 409 passed, 1 renderer-only test skipped.
- [x] Standalone checks: 11,239 geometry/metric assertions under UBSan,
  worker-pool checks, and 4 Python tooling tests.
- [x] All 13 changed OpenGL/Vulkan translation units passed syntax checks
  with CMake's backend definitions. Compiled and linked 14 representative
  stock/warp GLSL programs on Mesa OpenGL. Compiled 28 Vulkan shader
  stage/flag combinations to SPIR-V. These are not a GPU frame capture.
- [x] Full Linux Debug game build linked with both OpenGL and Vulkan enabled.
  The linked executable returned valid launcher JSON. This only exercises the
  launcher entry point; it does not initialize either renderer in a mission.
- [ ] Stock frame comparison and Vulkan synchronization validation, including
  overlapping lenses, fallback targets, and recovery after resize. Developer
  steps: [runtime smoke checklist](tests/AUDIT_SMOKE.md).

## Reviewer order

Review the editor header, mod opt-in and standalone math separately. Review
the Lua/network commit before the native integration. The rendering commit
adds shader and backend plumbing but has no producer for lens work; the next
commit wires it into the scene and transit lifetime. Demo assets, test tools
and documentation are separate. Treat these as an ordered series, not as
independent gameplay patches. See the narrowly scoped upstream
[turret operator PR](https://github.com/scp-fs2open/fs2open.github.com/pull/8173)
and the [slot reorder PR](https://github.com/scp-fs2open/fs2open.github.com/pull/7715)
for the specific integration boundaries used here. The author's earlier
[damage-hook PR](https://github.com/scp-fs2open/fs2open.github.com/pull/7894)
and [tools-only batch-runner PR](https://github.com/scp-fs2open/fs2open.github.com/pull/7898)
also illustrate keeping the engine API and tooling separate.
