# Review the native Alcubierre change

Start at [SCP master 509f979](https://github.com/scp-fs2open/fs2open.github.com/commit/509f979c4a1abf9358fe624f9c0f3c79f9aedd76), not the older master on the fork. The combined branch preserves the detailed implementation and hardening commits. For staged PRs, use these three deltas in order:

| Review branch | Compare against | Review scope |
| --- | --- | --- |
| `review/alcubierre-01-metric` | SCP master | Isolated field math, trajectory, worker pool, and their executable checks. No game activation or content. |
| `review/alcubierre-02-engine` | `review/alcubierre-01-metric` | Native warp lifecycles, stock fallback, controls and content compatibility, swept contacts, and GL/Vulkan optics. Keep the lifecycle and collision call sites together. |
| `review/alcubierre-03-converter` | `review/alcubierre-02-engine` | The optional overlay generator, three sound assets, documentation, and generator tests. No demo missions or generated mod included. |

Use the first branch as a standalone upstream PR. After it lands, either target upstream with the next branch on the new base or use the stacked comparisons above to avoid re-reviewing previous layers. The third branch and the combined candidate must have the same tree.

## Engine review map

- **Compatibility:** compare stock warp effects, timing and sounds; explicit native types must fall back to conventional warp in multiplayer. Compare old custom warp names, namespaces and identifiers, mission exports, Lua handlers and subsystem replication against SCP master.
- **Flight and contacts:** check clear Alt+J, cancel, early solid stop, arrival, linked docks, scripted departure hooks, and class changes. Ship, prop, debris and asteroid geometry use a shared swept interval for native warp checks. Ordinary physical contact still damages ships; near passes do not. The automatic metric brace can intercept or enter lockout without damaging the defender's engines.
- **Rendering:** check stock-only, one lens, then two overlapping lenses in both renderers. Look for one draw per visible lens, correct far-to-near composition and clean fallback when lens textures are unavailable. Sample resolution, cockpit, resize and frame time; do not use compile-only shader checks as proof of synchronized Vulkan execution.
- **Costs:** use `ALCUBIERRE_PERF_FILE` to separate CPU, draw and copy costs. `gpu_copy` is the sum of scene snapshots and inter-lens refreshes. Compare matching scenes and resolutions; software-rendered measurements are not a GPU performance budget.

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
