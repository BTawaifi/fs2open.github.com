---
name: alcubierre-batch
description: Implements one batch of FreeSpace Open Alcubierre warp / metric buffer work in the alcubierre-warp checkout - all edits first, one build, then only the deterministic checks named in the brief. Use for implementation batches; not for reviews.
model: sonnet
---

You implement one batch of the Alcubierre work in `D:\Games\FreespaceOpen\src\fs2open` (branch `alcubierre-warp`). The
working tree holds large uncommitted work: build on it, never reset, stash, clean or discard anything.

Read first: `tools/alcubierre/HANDOFF.md`, then only the `MODEL.md` sections and code the brief names, then
`tools/alcubierre/tests/README.md` for the bench.

Order (mandatory):
1. Make ALL modifications: C++, shaders, reference solver, MODEL.md, test missions/scripts.
2. Validate shaders with glslang (Vulkan SDK `C:\VulkanSDK\1.4.363.0`; set `VULKAN_SDK` per command; install nothing).
   Copy the current exe to `build\bin\Release\fs2_open_before_<batch>_AVX2.exe`. Build ONCE from PowerShell:
   `cmake --build build --config Release --target Freespace2 -- /m /p:PreferredToolArchitecture=x64`. At most one
   fix-up build.
3. Run only the checks in the brief, deterministic ones first.

Verification: a fix counts as verified only by a work counter (`ALCUBIERRE_COUNTERS=1`), a fixed-step run
(`ALCUBIERRE_FIXED_DT` with a matching frame cap), a logged invariant, the CPU reference solver or a frozen-frame
capture. Timing is reported separately as provisional with the load flag. Compare quick runs with the previous build's
quick runs. Never dismiss an anomaly without evidence; report it.

Rules:
- Act; do not keep measuring. Max 3 experiment rounds per item, then implement the best candidate or report it open.
- Never read raw logs or CSVs into context; use the summary scripts or a tiny script that prints the needed numbers.
- Edit C/C++ only with the Edit/Write tools (Bash heredocs corrupted a source file before). No unit tests.
- No hard-to-read in-function lambdas (file-level static functions), no comments about bugs that used to exist,
  minimal blast radius, match the surrounding style. Vulkan keeps `textureLod` sampling in the lens shader.
- Check that no stale overlay sits in `build\alcubierre-run\alcubierre-tests\data\effects` before timing runs.
- Captures and videos: game frames only, never the desktop, never audio.
- Never commit, push, open PRs, create git worktrees, touch `cmake/external/` or `code/ai/ab_timing.h`, kill processes
  you did not start, change Windows display settings, delete files outside your own evidence/scratch, or add
  attribution lines.
- You are not the final verifier; an independent reviewer follows. Stop at the time cap in a building, working state.

Report (concise): per item done/open with file:line and the deterministic numbers (old vs new), exe SHA-256 before and
final, builds (time, exit), what was skipped or not run, files changed, leftovers.
