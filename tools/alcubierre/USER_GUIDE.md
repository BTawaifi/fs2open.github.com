# Alcubierre warp: player and modder guide

How to play with the Alcubierre warp, what the metric buffer in your cockpit is, how to put the warp in other mods, and
how to share it. The physics is in [MODEL.md](MODEL.md); the agent handoff is [HANDOFF.md](HANDOFF.md).

The warp needs the Alcubierre engine build (`fs2_open_alcubierre_play_AVX2.exe` or any build of the `alcubierre-warp`
branch). Stock FreeSpace Open ignores the warp type and fails on the `$Alcubierre Buffer:` table field.

## 1. Play the FS1 and FS2 campaigns

Double-click `build\Launch Alcubierre Campaign.cmd`, or run it with words after it:

```powershell
& 'D:\Games\FreespaceOpen\src\fs2open\build\Launch Alcubierre Campaign.cmd'
```

```powershell
& 'D:\Games\FreespaceOpen\src\fs2open\build\Launch Alcubierre Campaign.cmd' fs1 vulkan
```

| Word | Effect |
| --- | --- |
| (none) | FreeSpace 2: retail + MediaVPs 5.0.2, OpenGL |
| `fs1` | FreeSpace 1: FS Port 3.7.3 + FS Port MediaVPs 4.7.2 + HD Mainhalls 1.7.3 (on MediaVPs 4.7.3, which FS Port MediaVPs requires) |
| `vulkan` | Vulkan renderer. Keep the frame cap on: uncapped Vulkan has a known stall |

Pick or create a pilot, then choose the campaign in the Campaign Room. Every ship class warps with the Alcubierre warp
and has a metric buffer. Multiplayer is not supported: the warp's push and the buffer are switched off in multiplayer.

**Updating FS2 to MediaVPs 5.0.3.** Install `MVPS` 5.0.3 in Knossos. Then, in `build\alcubierre-run`, add a link to it
next to the others and change the launcher's mod list:

```powershell
New-Item -ItemType Junction -Path 'D:\Games\FreespaceOpen\src\fs2open\build\alcubierre-run\MVPS-5.0.3' -Target 'D:\Games\FreespaceOpen\FS2\MVPS-5.0.3'
```

In `build\Launch Alcubierre Campaign.cmd` change `set MODS=alcubierre-campaign,MVPS-5.0.2` to
`set MODS=alcubierre-campaign,MVPS-5.0.3`. Leave the `fs1` line alone.

## 2. The metric buffer (the gauge in your cockpit)

The buffer is the countermeasure to the warp. When the wall of someone's warp bubble sweeps over a ship it stretches the
hull and can tear it apart. A braced buffer cancels the warp field locally for about 4 seconds, so the wall passes with
little or no damage. A warp still forming on top of a braced ship is cut off.

An intercepted player warp gets a short cockpit cue and a steady **Warp intercepted** notification. The cue doesn’t apply
damage or add a control lockout; an actual hull collision can still damage or destroy the ship. A graze or overload alone
does not play the cue.

- **Cost.** While braced and under a wall, the ship loses weapon energy and afterburner fuel. If the wall needs more than
  the buffer's capacity, the buffer weakens, damages the engines, and buffer **and warp** lock out for 25 s.
- **While braced or locked out you cannot warp.** The warp key then says
  `Metric buffer braced or locked out. Cannot engage subspace drive.`
- After a brace there is a 2 s cooldown before the next one.

**Your controls**

These controls, the advanced options, and the automatically added HUD gauge are available when the active mod
opts in. The supplied Alcubierre mods do so. For a manual mod setup, add the following in a file such as
`data/tables/alcubierre-interfaces-mod.tbm`:

```text
#GAME SETTINGS
$Enable Alcubierre Interfaces: YES
#END
```

Without this flag the stock controls and options lists stay unchanged, and the engine does not claim the
`alcubierre-brace` SEXP name from Lua mods. A specifically tabled `+Metric Buffer:` HUD gauge is still supported;
the opt-in does not create a metric buffer on ships without a buffer table entry.

| What | Where | Default |
| --- | --- | --- |
| Brace by hand | Options → Controls → Ship tab → `Brace Metric Buffer` | not bound to a key |
| Brace automatically | Options → Game (advanced options) → `Automatic Metric Buffer` | on |
| Show or hide the gauge | Options → Game (advanced options) → `Metric Buffer Gauge` | shown |
| Move the gauge | Options → Game (advanced options) → `Metric Buffer Gauge Left/Right` and `Up/Down` | 0 (top centre, under the target box) |

With the automatic option on you can ignore the buffer: your ship braces by itself when a wall is about to reach it, as
AI ships do. The settings are saved in `build\alcubierre-run\data\alcubierre_settings.ini`.

**Bracing by hand.** Bind a key first: Options → Controls → Ship tab → select `Brace Metric Buffer` → bind a free key
(it ships unbound so it cannot clash with an existing key). In flight, press it when a warp is about to arrive or leave
next to you: the brace lasts `+Duration` seconds (4 by default) and the gauge shows `BRACED`. You cannot brace while
your own ship is warping, during the 2 s cooldown or a lockout, or with destroyed engines. Pressing it again while
braced does nothing; the brace ends by itself when the wall has passed or the time runs out. Watch the gauge's
`DEMAND x / capacity`: above the capacity the buffer overloads.

**The HUD gauge** shows `METRIC BUFFER READY` (with the capacity), `BRACED` (with strength `S` and `DEMAND x / capacity`),
`COOLDOWN t`, `LOCKOUT t` or `OFFLINE` (engines out). It appears only when your ship class has a buffer.

**Hiding or moving the gauge.** Use the `Metric Buffer Gauge` options above. The left/right slider moves it by up to
half the screen width each way, the up/down slider from 20 % of the screen height up to 90 % down. The HUD config screen
does not list it: that screen only knows the retail gauge set. To remove the buffer itself from the ships you fly
instead: in `build\alcubierre-run\alcubierre-campaign\data\tables\!alcubierre-campaign-shp.tbm` delete the
`$Alcubierre Buffer:` line and the `+Capacity`, `+Duration`, `+Energy Drain`, `+Lockout` lines under each fighter and
bomber class (back up the file first). AI ships of those classes lose their buffer too.

**Mission designers:** In a mod that opts in as above, the native SEXP `alcubierre-brace <ship> [<enable-auto> [<brace-now>]]` braces a ship, turns its automatic
bracing on or off, and with `brace-now` false releases a brace without lockout.

## 3. Put the warp in another mod

### The quick way: the generator

`tools/alcubierre/make_alcubierre_mod.py` (Python 3, no extra packages) reads a mod set's ship tables and writes a small
mod that gives every ship class the warp and a buffer.

```powershell
cd 'D:\Games\FreespaceOpen\FS2'
python D:\Games\FreespaceOpen\src\fs2open\tools\alcubierre\make_alcubierre_mod.py --name mymod --out alcubierre-mymod MyMod-1.0 MVPS-5.0.3 .
```

- **Sources** are mod folders, `.vp` files or table files, in the same order as the `-mod` list (highest priority first).
  Add `.` (the FreeSpace 2 folder) for the retail ships. A folder contributes its own `.vp` files and `data/tables`.
- **Output** (`--out` folder): `data/tables/!alcubierre-<name>-shp.tbm` (one `+nocreate` block per class),
  `alcubierre-fbl.tbm` (the bubble), `alcubierre-snd.tbm` and the three warp sounds.
- **Updating an existing overlay:** copy the updated `alcubierre-snd.tbm` and `alcubierre_intercept.wav` from the demo,
  or regenerate it. Without those assets, the engine uses the existing warp-failure sound at reduced volume.
- **Load it first:** `-mod alcubierre-mymod,MyMod-1.0,MVPS-5.0.3`. In Knossos, make it a mod that depends on the target mod.

| Option | Effect |
| --- | --- |
| `--no-buffer` | warp only, no metric buffers (no gauge either) |
| `--exclude REGEX` | skip classes whose name matches, e.g. `--exclude "NavBuoy|Cargo"` (repeatable) |
| `--keep FILE` | copy the buffer blocks of an existing Alcubierre table for the classes it lists (keeps hand-tuned values) |
| `--dry-run` | print what it found and write nothing |
| `--force` | overwrite output files that differ (without it the tool refuses) |

**Buffer sizes it picks** (the `+Capacity` energy, MODEL.md section 13.2): from the class's type flag in the ship table:
fighter 40, bomber 60, cruiser or corvette 800, capital or supercap 2600. A `Base#variant` class with no such flag takes
its base class's size; anything else gets 40/60/800/2600 from an FS-style name prefix (`GTF`, `SB`, `GVCv`, `SD`, ...)
or 400. These are rough. Big ships may need more: the campaign's tuned values are about 2500 for an Orion, 3800 for a
Hades, 6600 for the Sathanas and 11000 for the Colossus. Edit the numbers in the generated table, or use `--keep`.

Example: regenerate the campaign table exactly (FS1 + FS2 classes, tuned capacities kept):

```powershell
cd 'D:\Games\FreespaceOpen\src\fs2open\build\alcubierre-run'
python ..\..\tools\alcubierre\make_alcubierre_mod.py --name campaign --out regen --keep 'alcubierre-campaign\data\tables\!alcubierre-campaign-shp.tbm' fsport-mediavps-4.7.2 fsport-3.7.3 MjnMHs-1.7.3 MVPS-4.7.3 .
```

### By hand

Copy `alcubierre-fbl.tbm`, `alcubierre-snd.tbm` and `data/sounds/alcubierre_*.wav` from `tools/alcubierre/alcubierre-demo/data`
into your mod, then add a table whose name starts with `!` (so it loads last), for example
`data/tables/!alcubierre-mymod-shp.tbm`:

```
#Ship Classes

$Name: GTD Orion
+nocreate
$Warpin native type: Alcubierre
$Warpin Start Sound: alcubierre_charge
$Warpin End Sound: alcubierre_release
$Warpout native type: Alcubierre
$Warpout Start Sound: alcubierre_charge
$Warpout End Sound: alcubierre_release
$Alcubierre Buffer: YES
+Capacity: 2500
+Duration: 4
+Energy Drain: 20
+Lockout: 25

#End
```

`+nocreate` skips a class the loaded mods do not have. Buffer fields: `+Capacity` (energy the buffer can cancel),
`+Duration` (3 to 5 s, default 4), `+Energy Drain` (default 0), `+Lockout` (default 25 s), `+Cooldown` (default 2 s).
Leave out the `$Alcubierre Buffer:` block for no buffer. `$Warpin native type: Alcubierre` also works on a species or on a
single ship in a mission.

## 4. Share it with the community

The warp is an engine change, so players need the engine build as well as the tables.

**A test release (now).** Zip:

- `build\bin\Release\fs2_open_alcubierre_play_AVX2.exe` and the DLLs next to it: `SDL3.dll`, `OpenAL32.dll`,
  `freetype281.dll`, `shaderc_shared.dll`, `vulkan-1.dll`, `avcodec-57.dll`, `avformat-57.dll`, `avutil-55.dll`,
  `swresample-2.dll`, `swscale-4.dll`, `amd_fidelityfx_loader_vk.dll`, `amd_fidelityfx_upscaler_vk.dll`;
- the table mod: `alcubierre-campaign` without its `*.hdp` pilot files and `*.log` files, or a mod made by the generator;
- a readme with the mod list (section 1), the buffer controls (section 2) and the known limits: no multiplayer, keep the
  frame cap on under Vulkan.

Do not include `alcubierre-campaign-autotest` (it skips briefings, for test runs only), the MediaVPs, FS Port or the
retail `.vp` files: players install those themselves. Post it in the Hard Light Productions forum (hard-light.net) or
upload it to FSNebula as a mod with a custom engine build.

**Into FreeSpace Open itself (later).** The lasting route is pull requests to `scp-fs2open/fs2open.github.com`, split
by topic (renderer plumbing, warp, buffer, tables and options), after the open items in HANDOFF.md section 9. Once
merged, every FSO build has it and any mod turns it on with the table above.
