# Alcubierre warp and Static Metric Buffer: handoff for new agents

Current state as of 2026-12-04. Read this first, then `MODEL.md` (the physics contract) and `tests/README.md` (the test bench).
`Alcubierre Warp Realism Handoff.md` is the original assignment from 2026-11-30 and is kept for history only.
`USER_GUIDE.md` is the player/modder guide (launcher, buffer controls and gauge options, `make_alcubierre_mod.py`, sharing).

## 1. What this is

FreeSpace Open, checkout `D:\Games\FreespaceOpen\src\fs2open`, branch `alcubierre-warp` (base commit `e76af2844`).
Everything below is **uncommitted** in the working tree. Nothing has been committed, pushed or opened as a PR.

- **Alcubierre warp:** ships warp with a prescribed Alcubierre metric. Lensing, Doppler shift, retarded and multiple hull
  images, passenger view and the hull strain ("tide") on matter crossing a wall all come from that one field
  (`MODEL.md` sections 1-12). No decorative effects: "what we see is what physics shows".
- **Static Metric Buffer:** a defender countermeasure. A braced ship raises its own field that matches the attacker's
  flow across its hull, so the hull is carried rigidly instead of strained. The matched flow minimises the field
  energy; an attacker whose hull centre enters a braced defender drops out of warp. Capacity, overload, lockout,
  cooldown, AI and player auto-brace, a control, a SEXP and a HUD gauge (`MODEL.md` section 13).
- **Tide damage by hull cells:** large hulls are split into cells; only cells a wall reaches are strained, so damage
  scales with the swept part of the hull. Wrecks keep being carried by a wall but take no further damage.

## 2. User rules (non-negotiable)

From the user's global instructions and this project's sessions:

- Work is done by agents (Sonnet for implementation); the coordinator verifies and reports. After every batch an
  **independent read-only review agent** checks the change. The implementer never claims independent verification.
- **Edit everything first, then build once** (plus at most one fix-up build), then run only the checks that verify the
  change. No unit tests. Max 3 experiment rounds per item. Agents must act, not measure forever. Time cap per batch
  (4-5 h).
- **The machine is often busy.** Verify with deterministic evidence: work counters, the fixed-step switch, invariants,
  the CPU reference solver, frozen-frame captures. Wall-clock timing is provisional and never the only evidence.
- Never commit, push, open PRs or create git worktrees unless the user asks. When asked: split PRs by concern, one per
  branch, and **no attribution lines** ("Generated with Claude", Claude co-author trailers) anywhere.
- Never touch `cmake/external/` or `code/ai/ab_timing.h` (the user's unrelated untracked files). Never reset, stash,
  clean or discard work. Ask before deleting anything; deletions are listed and confirmed first.
- Never kill processes you did not start (the user may run other FSO builds). Never change Windows display settings.
- Videos and screenshots: game frames only, never the desktop, never audio. Test video review is done through HQ
  collages (`tests/collage.py`, `tests/defstrip.py`).
- Code style: no hard-to-read in-function lambdas (file-level static functions), no comments describing bugs that
  used to exist, minimal blast radius, match surrounding style.
- Use the Edit/Write tools for C/C++ sources. Bash heredocs collapsed backslashes and wrote NUL bytes into a source
  file once. Run builds from PowerShell (Git Bash mangles `/m`).
- Reports: lead with the outcome, short arrow chains, separate observed facts from inferences, say what was not run.

## 3. Build

```
cmake --build build --config Release --target Freespace2 -- /m /p:PreferredToolArchitecture=x64
```

- Output: `build\bin\Release\fs2_open_26_3_0_x64_AVX2.exe`. A standard build after touching `shipfx.cpp` takes about
  10-18 minutes; a no-change build about 1 minute.
- Shaders are embedded (`code/def_files/data/effects/*.sdr`). Validate shader edits with glslang first (Vulkan SDK at
  `C:\VulkanSDK\1.4.363.0`; `VULKAN_SDK` is not set in the shell, set it per command). Vulkan compiles `.sdr` at run
  time and caches SPIR-V per source hash, so the first run after a shader edit compiles once.
- Kept executables in `build\bin\Release`: the current build, `fs2_open_alcubierre_play_AVX2.exe` (the campaign play
  copy), `fs2_open_baseline_AVX2.exe` (stock engine for the stock A/B), `fs2_open_before_buffer_AVX2.exe` (batch 9
  final, the baseline for the idle-machine A/B), `fs2_open_before_buffer4_AVX2.exe` (batch 3 final). Before each batch
  copy the current exe to `fs2_open_before_<batch>_AVX2.exe`.

## 4. Play the campaigns

```
& 'D:\Games\FreespaceOpen\src\fs2open\build\Launch Alcubierre Campaign.cmd'          # FS2 (retail + MediaVPs 5.0.2)
& 'D:\Games\FreespaceOpen\src\fs2open\build\Launch Alcubierre Campaign.cmd' fs1      # FS1 (FS Port + FS Port MediaVPs)
```

Add `vulkan` for the Vulkan renderer. The launcher runs `fs2_open_alcubierre_play_AVX2.exe` from the portable root
`build\alcubierre-run` (mods there are junctions to `D:\Games\FreespaceOpen\FS2\...`).

- `build\alcubierre-run\alcubierre-campaign\data\tables\!alcubierre-campaign-shp.tbm`: every one of the 230 retail,
  MVPS, FS Port classes gets `+nocreate` Alcubierre warp in/out, the warp sounds and a `$Alcubierre Buffer:` block.
  Capacities: 44 warships tuned from a CPU demand sweep (matched-size demand about 1.57 x hull radius); the other 186
  by name: fighters 40, bombers 60, other cruisers/corvettes 800, other destroyers 2600, everything else 400. The
  leading `!` makes it parse last (modular tables parse in reverse alphabetical order). This file lives only under
  `build\` and is not in git; backups are in the session scratchpad only.
- `alcubierre-campaign-autotest` (test only) skips the command briefing and briefing for unattended runs. Never put it
  in the play mod list.
- Options are saved in `build\alcubierre-run\data\alcubierre_settings.ini`. `AlcubierreAutoBrace=true` (the default is
  now on in code too). Test missions that exercise the option may write it back to false; reset it before playing.

## 5. Test bench (`tools/alcubierre/tests`, details in its README)

- Missions are generated by `mod/gen_missions.py`; scenes are Lua in `mod/data/tables/alcubierre-tests-sct.tbm`. Each
  run copies the mod to `build\alcubierre-run\alcubierre-tests`.
- `run_case.ps1` (one run), `run_matrix.ps1` (cases x APIs x modes x repeats, old/new interleaved, validity checks),
  `check_pass.ps1 -Quick` (about 2-4 min: g2/g3 uncapped adaptive on both APIs plus f3 energy) and the full pass
  (once per batch, sections chosen to match what changed).
- Shader iteration without builds: put edited `.sdr` files in `<overlay>\effects\` and pass `-OverlayDir`. Make sure no
  stale overlay is left in `build\alcubierre-run\alcubierre-tests\data\effects` before timing runs.
- Test-only switches (all inert unless set, all ignored in multiplayer):
  - `ALCUBIERRE_PERF_FILE` (per-frame CPU/GPU timers CSV), `ALCUBIERRE_COUNTERS=1` (work counters: rk4 steps, tide cells
    integrated/deferred per transit, catch-up dropped, lethal retries, pipeline creations, thread cycles),
    `ALCUBIERRE_FIXED_DT=<s>` (constant field and mechanics step; must be paired with a matching frame cap, otherwise
    the field clock runs faster or slower than mission time), `ALCUBIERRE_TRACE_FILE`, lens switches
    (`ALCUBIERRE_LENS_RES`, `_GOVERNOR`, `_TILES`, `_MODE`, `_TOL`), `ALCUBIERRE_NODE_ERROR`, `ALCUBIERRE_MEASURE`.
- Summaries: `matrix_summary.py` (min-of-N, gpu_lens/gpu_frame ratio, load flag from `load.txt`, 25 % gate),
  `counter_summary.py`, `buffer_summary.py`, `perfstat.py`. Read only these; never dump raw logs into an agent context.
- CPU reference solver: `tools/alcubierre/reference/` (`buffer_reference.cpp`); all checks passed in batch 4.
- Scene families: a-i (warp optics and timing, g2/g3/g6/g8 timing), f2/f3 (same-instant lens mode energy), j1-j8
  (buffer: arrival, departure, pass-by, overload, cockpit, auto-brace, HUD), k1-k6 (ships warping through a GTD Orion),
  m1/m2 (capital vs capital), n1-n3 (48-Orion budget stress, two transits), gd1 (guardian ship).
- Known measurement traps: Vulkan timing depends on the exe file name (a renamed copy of the same bytes stalls less;
  suspected driver per-app profile, unconfirmed). Compare quick runs against the previous build's quick runs, not an
  older batch. The old exe cannot parse `$Alcubierre Buffer:`; use `-OldTables` (stripped overlay `ov_old/`).

## 6. Where things are

- Physics and design: `MODEL.md` sections 1-12 (warp), 13.1-13.9 (buffer and batches 1-4), 13.7 limits.
- Main code: `code/ship/alcubierre_metric.h` (metric, geodesics, composite field, demand, matched flow, crossing
  cloud), `code/ship/shipfx.cpp` (transits, lattice, tide cells, buffer state, AI prediction, counters),
  `code/ship/alcubierre_render.h`, `code/ship/alcubierre_perf.h`, `code/render/batching.cpp` (lens passes, governor,
  tiles, two-bubble path, prewarm), `code/def_files/data/effects/alcubierre-lens.sdr` and `effect-distort-*.sdr`,
  `freespace2/freespace.cpp` (`game_prewarm_alcubierre`), Vulkan/OpenGL plumbing under `code/graphics`, ship table
  parse in `code/ship/ship.cpp`, SEXP `alcubierre-brace` in `code/parse/sexp.cpp`, control `BRACE_METRIC_BUFFER`
  (last in the control enum), HUD gauge in `code/hud/hud.cpp`, option `Game.AlcubierreAutoBrace` in `shipfx.cpp`.
- Evidence: `build\alcubierre-perf-evidence\<batch>\` (batch5-9, buffer, buffer2-4, play-*). Old media was deleted on
  2026-12-04 to free disk space; the `.md`/`.txt` summaries remain. `tests/README.md` and `check_pass.ps1` usage
  comments still name some deleted exes (`before_batch7/8`, `batch8_preguard`); the parameter defaults do not.

## 7. Last build (2026-12-04)

Play exe = current build, with two fixes from the batch 4 review on top of batch 4:
- Tide catch-up is charged to the 256-cell frame budget by integrated time (one unit per frame interval), so a cell
  catching up on deferred time cannot do many frames of work in one slot (`alcubierre_cell_budget_units`, shipfx.cpp).
- `game_prewarm_alcubierre` now goes through the deferred-lighting sequence before prewarming, so the Vulkan lens
  pipelines are built for the scene pass they draw in, not the G-buffer pass.

Checked on this build (evidence `build\alcubierre-perf-evidence\play-final\`, one run each):
- Vulkan g2 with counters: pipeline creations stop at frame 7 (57 total), none at or after the first lens frame
  (frame 568, `cpu_lens_draw` 43 us; batch 4 created 2 pipelines there, 3-5 ms warm, about 3.3 s cold).
- n3 (two transits, 48 Orions) OpenGL at fixed dt 1/60 with counters: `cpu_process` max 19.8 ms and at most 60,623 RK4
  steps in a frame (batch 4: 56.5 ms, 246,840), tide invariant error 0 and dropped time 0 on all 96 crossing lines.
- FS1 and FS2 campaign starts were checked on the previous build only (same tables).
SHA-256 of the play exe: `65839C70F257A5171931ADE9A5289AA212E821DC7894FDA86B7D9DFEC56BB0CA`.

## 8. Feature status

Done and verified by counters, fixed-step runs or the reference solver (batches 1-4): composite field and geodesics,
energy demand and strength rule, matched flow and dropout, overload through the subsystem path, ramp/cooldown,
own-warp brace end, guardian handling, lethal hit kills, wrecks carried, tide cells with the box rule and
frame-rate-independent anchor (code reviewed; see open item), deferred-cell catch-up with no starvation, docked
assemblies carried together, lens flow history (32 samples over 10 s), cockpit black sky confirmed physical by CPU
trace, HUD gauge, auto-brace option, Vulkan textureLod sampling (batch 9 stall fix).

## 9. Open items (ranked)

1. Not yet checked on the last build: Vulkan `j6` (cockpit) creations, a cold-cache Vulkan run, and the damage numbers
   of k1/k3/j1 under the new catch-up budget (budget units change only which frame a cell is integrated in).
2. Braced cockpit view costs about 5x the unbraced lens (OpenGL 40 vs 8 ms, Vulkan 31 vs 6 ms). Only 1.4 % of pixels
   trace in full; the lens map pass itself is the cost. Needs a C++ change (e.g. a coarser cockpit lens map).
3. Idle-machine A/B, postponed until the user reports an idle machine:
   `pwsh tools\alcubierre\tests\run_matrix.ps1 -OutRoot build\alcubierre-perf-evidence\ab-idle -Cases g2,g3,g6,g8,j6 -Apis opengl,vulkan -Modes adaptive -Repeats 4 -OldExe fs2_open_before_buffer_AVX2.exe -Uncapped`
   Check every `load.txt` is under the gate; judge on min-of-runs, lens/frame and counters. Quick-tier stalls seen
   since buffer batch 2 are undetermined (machine was loaded).
4. From the batch 4 review, not yet fixed: the braced differential mixes time intervals for catch-up cells (spurious
   torque under budget pressure); owed time after the leg end is never integrated; `orbital` log fields are filled
   only on the braced branch; the `static_assert` in `uniforms.cpp` should compare against the struct size; creation
   notes log every creation and format a string even with counters off.
5. Frame-rate independence of the cell anchor is shown by code, not by evidence: rerun k1 at fixed dt 1/30 and 1/120
   with matching frame caps and log the anchor at first contact.
6. The m1 braced Orion spin (0.0838 rad/s = 2pi/75) is most likely the Orion's own AI turning, not the tide. Confirm
   with a brace-only m1 run or a per-frame `delta_omega` log.
7. Docked ships warp badly (user report, 2026-12-04, seen in campaign play): while two ships are docked, each can
   jump at a different moment instead of the pair leaving or arriving as one assembly, and the docked jump looks wrong.
   Not yet reproduced or traced; start from how a docked assembly's members are registered in a transit in
   `code/ship/shipfx.cpp` and whether each member starts its own warp. Related: in the n2 test the docked partner turns
   about 40 degrees while carried; cause not isolated.
8. Campaign capacities: 186 classes by name heuristic, `#` variants use the base class; not tuned in-game.
9. Warp optics carried over from batches 5-9: 60 Hz worst-1% target (16.7 ms) unmet on g2/g8; hull lattice worst error
   25-35 px at folds; per-fragment layering for shields, glass and fireballs; g8 OpenGL post-lens sprite cost
   (ordinary phase-2 sprites); about 100 ms mission-start hitch; untranslated warp-key refusal strings; FRED/qtFRED
   presentation of the new SEXP unchecked.

## 10. Queued work (user approved or requested)

- **Pulverization** (approved, next after the buffer): a ship killed by warp tide fractures along the principal strain
  directions; fragments are spawned where strain peaked and move as free-fall geodesics through the same field; no
  stock fireball for the fracture; capped fragment count; zero cost when unused. Other deaths unchanged.
- **Whole-game optimisation audit** (requested: "I want everything optimized", HUD and every system, not only the
  warp). Not started; plan it as separate PRs per concern with identical output.
- **PRs:** when the user asks, split by concern (warp core, lens/rendering, buffer, test bench, campaign tables are
  build-only and not for upstream).

## 11. Agent brief template

1. State the checkout, branch, "uncommitted work: build on it, never reset/stash/clean".
2. List the exact items with file:line and the evidence that will prove each one (counter, invariant, fixed-step run,
   reference check). Timing is secondary.
3. Mandatory order: all edits, shader validation, one build (+1 fix-up), then only the listed checks; list what to skip.
4. Copy the current exe to `fs2_open_before_<batch>_AVX2.exe` first; evidence under
   `build\alcubierre-perf-evidence\<batch>\`.
5. Repeat the rules of section 2 (no commits/worktrees/attribution, untouchable paths, no killing other processes,
   game-frames-only captures, Edit/Write for C++, PowerShell builds, no unit tests, time cap).
6. Report: per item done/open with file:line and numbers, exe SHA before/final, builds, what was skipped, files
   changed, leftovers. Then run an independent read-only review agent on the result.
