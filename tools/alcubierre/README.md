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
separate from this minimal branch. Multiplayer uses the conventional warp path.

[checks]: https://github.com/BTawaifi/fs2open.github.com/blob/f08420d4b2706e9d9caca6fcd9a592efa0d6d273/tools/alcubierre/MERGE_CHECKLIST.md
