# Enable Alcubierre warp in your mod

Build the FreeSpace Open executable from this branch. The generator uses Python
3 and the included `converter-assets/` directory; it needs no Python packages.

From your FreeSpace 2 installation folder, adapt this Windows PowerShell example:

```powershell
py -3 'D:\src\fs2open\tools\alcubierre\make_alcubierre_mod.py' --name mymod --out WarpOverlay MyMod . --dry-run
```

1. Put your actual mod folder and its dependencies in priority order. The `.`
   at the end includes retail ship classes; omit it if you only want ship
   classes defined in your mod or its supplied dependencies.
2. Review the class count. Remove `--dry-run` to generate the separate
   `WarpOverlay` folder. Use `--no-buffer` to add warp without adding a metric
   buffer, or `--exclude 'pattern'` to skip matching classes. Use a new output
   folder, not one of the source mods.
3. Launch the new executable with `-mod WarpOverlay,MyMod` (and list any
   dependency folders after `MyMod` as you normally would). Load the overlay
   first. Removing it from the list returns you to your original mod.

The converter reads loose `ships.tbl` and `*-shp.tbm` tables and ship tables in
VP archives. Campaigns and custom missions inherit warp from their ship classes.
It does **not** edit `.fs2` missions, add departure cues, or replace a ship's
explicit mission-level warp settings. For one ship in one mission, set its
custom warp-in/out to native **Alcubierre** in FRED instead. In ship tables you
can use `$Warpin native type: Alcubierre` and `$Warpout native type: Alcubierre`.

The full [model notes](MODEL.md) and [live validation checklist][checks] are kept
separate from this minimal branch. Multiplayer uses conventional warp with conventional timing and sounds, and
does not enable metric bracing. Use matching patched executables and the same
mod data on host and client for converted missions. Older builds may reject
native table or mission keywords before they can reach a warp fallback.

For FRED, keep the standard FSO format to preserve native per-ship overrides.
Compatibility exports omit that new type field; the editor's internal Undo
snapshots retain it.

[checks]: https://github.com/BTawaifi/fs2open.github.com/blob/f08420d4b2706e9d9caca6fcd9a592efa0d6d273/tools/alcubierre/MERGE_CHECKLIST.md

### Near passes and interception

A warp near pass shows the existing optical distortion, but does not deal
passive damage to ships or change their position, orientation, or velocity.
Hull contact still uses normal collision rules. A metric buffer can engage
automatically and interrupt the incoming warp; its separately configured
capacity still determines whether it can hold. An overload weakens and can
shut down the buffer, but does not damage the defender's engines. New
generated overlays do not drain weapons or afterburner on brace; existing
tables can still explicitly configure that cost. Active warp bubbles
do not cancel each other just because their visible fields overlap. Loose
debris, asteroids and projectiles retain their existing field interactions.
Ship-versus-ship contact checks use a shared part of the frame when warp ends
early. This does not yet put weapon rays, moving submodels or non-ship hull
queries on the same collision clock.

### Compatibility notes

- Use a different overlay folder name per source mod. FreeSpace treats the first
  `-mod` entry as the primary mod, so the overlay gets its own per-mod settings.
  Existing settings are not deleted, but they aren't automatically copied.
  Primary-mod names reported to scripts and some custom HUD IDs can also change.
- A higher-priority source's table shadows lower copies with the same
  case-insensitive filename, even if the lower copy contains different classes
  or type flags. Buffer capacities are a heuristic, not a full simulation of
  ship table parsing; use `--keep` to retain hand-tuned capacities.
- New overlays bundle sounds but do not register a custom bubble animation.
  The engine uses the active game's default warp effect unless the game
  supplies a valid `Alcubierre Bubble` effect. If regenerating an old overlay,
  use a fresh output folder or move its generated `alcubierre-fbl.tbm` out of
  `data/tables` first: that old table required a retail animation that standalone
  games may not have.
