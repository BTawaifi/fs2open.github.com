# Local test plan for the integrated Alcubierre branch

Use [`feat/alcubierre-merge-candidate`](https://github.com/BTawaifi/fs2open.github.com/tree/feat/alcubierre-merge-candidate) as one complete checkout. It includes the metric, engine, rendering, and converter changes together. You do not need to combine branches. Review splits and upstream merging are deferred until local playtesting is done.

## What to check in game

- **Compatibility:** compare stock warp effects, timing and sounds; explicit native types must fall back to conventional warp in multiplayer. Compare old custom warp names, namespaces and identifiers, mission exports, Lua handlers and subsystem replication against SCP master.
- **Flight and contacts:** check clear Alt+J, cancel, early solid stop, arrival, linked docks, scripted departure hooks, and class changes. Ship, prop, debris and asteroid geometry use a shared swept interval for native warp checks. Ordinary physical contact still damages ships; near passes do not. The automatic metric brace can intercept or enter lockout without damaging the defender's engines.
- **Rendering:** check stock-only, one lens, then two overlapping lenses in both renderers. Look for one draw per visible lens, correct far-to-near composition and clean fallback when lens textures are unavailable. Sample resolution, cockpit, resize and frame time; do not use compile-only shader checks as proof of synchronized Vulkan execution.
- **Costs:** use `ALCUBIERRE_PERF_FILE` to separate CPU, draw and copy costs. `gpu_copy` is the sum of scene snapshots and inter-lens refreshes. Compare matching scenes and resolutions; software-rendered measurements are not a GPU performance budget.

## Compare performance on your machine

Use the same mission, camera, renderer, resolution, quality preset, and frame-rate cap (or leave it disabled for both runs). Give the scene time to warm up. Capture a stock scene, one visible lens, then two visible overlapping lenses. In PowerShell, set a different output filename for each executable you run:

```powershell
$env:ALCUBIERRE_PERF_FILE = Join-Path $PWD 'alcubierre-perf.csv'
# Launch the engine with the same mission and options as the comparison run.
```

Within each capture, compare matching steady sections and group frames by `lens_draws`. Compare frame time percentiles and `gpu_copy` alongside `gpu_lens`; do not infer a total FPS gain from a copy timing alone. Keep Vulkan synchronization validation in a correctness run, not in the timed hardware comparison.

## Repeatable checks

From the checkout root on a C++17 toolchain:

```sh
c++ -std=c++17 -O2 -pthread -Icode tools/alcubierre/tests/test_metric.cpp -o /tmp/test-alcubierre-metric
/tmp/test-alcubierre-metric
c++ -std=c++17 -O2 -pthread -Icode tools/alcubierre/tests/test_worker_pool.cpp -o /tmp/test-alcubierre-worker
/tmp/test-alcubierre-worker
python3 tools/alcubierre/tests/test_mod_generator.py
```

Also build and run the engine tests with `FSO_BUILD_TESTS=ON`. For gameplay, run the branch and a stock control through the same FreeSpace assets and settings. Exercise an unbraced graze, forced and automatic brace, explicit-cost overload, true hull contact, two-peer multiplayer fallback, and blocked departure with an actually moving ship. Capture positions and events so a frame-rate cap, stationary fixture, menu hang, or fallback effect cannot be mistaken for a passing case.

## Boundaries

This adds an opt-in drive, not a replacement for the stock collision and weapons engine. Projectile rays and rotating submodel geometry still use their existing timing approximations; this is not a unified continuous event solver. New dual-bubble force, cancellation, and passive ship damage are not part of the change. Real Windows gameplay, editor round-trips, and hardware GPU performance need their own checks before treating this checklist as complete.
