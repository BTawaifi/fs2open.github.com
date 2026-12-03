# Alcubierre stability branch

## Behavior changes

- A metric-buffer dropout, engine disablement, lost transit, rejected start, or overridden completion can now release the player's jump controls instead of leaving the game in Stage 2 or 3. A forced departure still rejects a normal Escape cancel; a real failure restores control, saved view, and stops the warp sound.
- Two concurrent Alcubierre effects cannot claim the same docked assembly. The claim is checked before any movement/collision flags are modified.
- Buffer overload publishes its accounting before dispatching engine destruction, and runs those callbacks after leaving the buffer registry iteration. Warp completion saves the transit ID before calling completion hooks that can replace the effect.
- Worker completion stops touching the job before declaring it complete. A zero-worker pool executes jobs inline. Interior light color and optical roots are displayed from one snapshot rather than combining ranks from different frames.
- Use `FSO::Alcubierre` in new tables. Bare `Alcubierre` still selects the warp on older tables unless the mod defined a legacy fireball with that ID, in which case the legacy fireball wins. Set `$Enable Alcubierre Interfaces: YES` under `#GAME SETTINGS` in a mod settings table to expose the extra control, native SEXP and settings. Explicitly placed Metric Buffer HUD gauges still load.
- The stock model shader keeps the OpenGL stage interface expected by older partial overrides. Alcubierre shader fields and most per-draw work are gated on the material variant. A mod that explicitly combines legacy external stages with the new warp variant must update those shaders.
- Lens resources are created on first actual use, not by a second scene during mission load. Stock and multiplayer sessions do not prewarm warp renderers. Whole-frame warp profiling is disabled in multiplayer.
- Test runs use fresh evidence, and timeouts clean up the process before deleting its temporary profile. Generator matching respects case-insensitive legacy table syntax.

## Validation gates before merge

- Fly a manual warp, cancel during charge, and complete an uninterrupted jump. Then interrupt an active player jump with a braced defender and separately with a scripted engine disablement. Repeat the interruption on a script-forced jump. Verify controls/view/audio recover on interruption and no debrief is triggered; a healthy forced jump must still complete.
- Run the completion-hook class change, warp-buffer re-entry case, and simultaneous docked departure checks with a pinned dialog/debug build. Verify no stale transit is left when a mission is restarted.
- Run stock mission and mod visuals, saved pilot bindings, HUD/SEXP/UI behavior, and multiplayer equivalence on the target builds. Isolated shader and parser checks are not live game validation.
- Profile stock Vulkan matrix rebinds and shared descriptor ABI, the first enabled warp after removing prewarm, and 4K enabled memory. The generic Vulkan matrix rebind change remains in place; source review suggests it prevents stale bindings, but pixel/performance parity still needs measurement.
- Check Lua render-hook primitives on the opted-in lensed hull path. This branch does not claim that the later render pass is visually identical to the legacy opaque path.

Use fresh binaries from known commits for A/B. A release label alone does not establish build provenance.
