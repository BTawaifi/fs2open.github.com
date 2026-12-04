# Alcubierre warp showcase

A guided tour of the Alcubierre warp drive for people seeing it for the first time. It runs inside the game, explains each part with a caption, and shows only what the field produces: nothing in it is a separate effect. It uses retail FreeSpace 2 assets only (GTF Ulysses, GTF Hercules, GTD Orion, GTD Hecate, the `SunWhite` sun, and the `Nebula01` and `nbackblue1` backgrounds) and no new art. The two warp sounds are the ones the `alcubierre-demo` mod carries.

Read [MODEL.md](../MODEL.md) for what the drive simulates and [README.md](../README.md) for how it is built.

## What it is

An Alcubierre drive does not push a ship through space. It bends space: space ahead of a bubble is compressed and space behind it is stretched, so the ship sits at rest inside a bubble the field carries along. Light speed in the mission is 2000 u/s and a jump peaks at twice that. Everything you see is traced from the one field: stars are bent where their light crosses the bubble wall and change colour, the hull is drawn where its light comes from, and the engines are off while the field carries the ship.

## Running it

You need an engine built from this branch and a retail FreeSpace 2 installation. Copy the `data` folder here into a mod folder named `alcubierre-showcase`, then run:

```
fs2_open.exe -opengl -soft_particles -window -nomovies -mod alcubierre-showcase -start_mission alcubierre-showcase
```

Use `-vulkan` instead of `-opengl` for the Vulkan renderer, and `-start_mission alcubierre-showcase-nebula` for the nebula mission. In this source tree `build/Launch Alcubierre Showcase.cmd` does it: no argument for OpenGL, `vulkan` for Vulkan, `nebula` for the nebula mission (`build/Launch Alcubierre Showcase (Vulkan).cmd` is the Vulkan shortcut). The mission also has a briefing, which the Simulator room shows; the launchers skip it and the first caption says the same.

The mission is about three and a half minutes of scripted segments followed by your own jump. Segments 1 to 6 take the camera and the controls away from you; segment 7 gives both back. Press ESC for the game menu at any time.

## The segments

| Segment | What happens | What to watch |
| --- | --- | --- |
| Introduction | A text card. | The three things the drive does. |
| 1. Charge and departure | A Ulysses at rest starts its drive. | For the first 1.4 s the field is flat and nothing is bent; the thruster plume ramps down and the charge sound plays. Then the bubble leaves: stars near it are lensed and shifted in colour. |
| 2. A capital ship in front of another | An Orion jumps across the stern of a Hecate whose engine glows face the camera. | The glows hidden by the Orion's hull image, bent where their light crosses the bubble, and cleanly split where one straddles the wall. |
| 3. The hull image and the light tail | An Orion leaves, seen from behind and to one side, looking along its path. | The hull is drawn where its light comes from, not where the ship is; pairs of images near the path; the copy that stays after the departure until its light is gone, seen as a dark smear against the sun's glow. |
| 4. An arrival | A Ulysses arrives. | The delayed image of the hull settling onto its true pose; the arrival sound at the bubble; lights staying on; a faint plume returning at the nozzles over the 1.4 s after arrival. |
| 5. Arrive, then jump out at once | A Ulysses arrives and leaves the moment its arrival ends. | The plume follows the transit the ship is in. |
| 6. Two ships together | Two Ulysses arrive side by side and leave together. | Two separate bubbles, side by side. |
| 7. Your own jump | You fly. The script starts your drive, then you cancel it with ESC during the 1.4 s charge, then you jump for real. | "Subspace drive engaged" on the HUD; the cancel; the passenger view and the interior lighting; the cockpit and external views during the leg. |

If you do not press ESC in the cancel part, the script cancels the drive 0.9 s after it starts, as ESC would. Press Alt+J for the real jump, or wait: it starts by itself. The mission ends with the normal debriefing when the jump does. In the unattended video and capture modes the script keeps the ship where the jump ends for 9 s (it overrides the departure completion for your ship), so the view from inside the bubble is not cut off, then ends the mission.

The nebula mission (`alcubierre-showcase-nebula`) holds one segment: an Orion jumps out in a full nebula, to show that a ship drawn by the hull image is fogged by its distance like the same ship at rest. It is a separate mission because the nebula is a property of the whole mission.

## Lens resolution

When the bubble covers a large part of the screen the lens is rendered at half resolution and upsampled, which keeps 60 fps on modest GPUs and is a little softer. Change it in the in-game Options menu (Graphics, "Warp Lens Resolution": Full, Adaptive, Half; "Warp Lens Adaptive Coverage" is the screen share in percent above which Adaptive uses half resolution, default 15), with `-alc_lens_res 0|1|2` and `-alc_lens_cover <percent>` on the command line, or with the environment variables `ALCUBIERRE_LENS_RES=full|adaptive|half` and `ALCUBIERRE_LENS_COVER=<fraction>`. Full is the sharpest, Half is the fastest.

## Capture mode

For testing, a file `data/showcase-capture.txt` in the mod folder makes the script unattended: it saves a frame at fixed times into `data/s<segment>_<n>.txt` (a data URL of a PNG), writes `data/showcase-log.txt`, cancels your drive itself and quits at the debriefing. `data/showcase-only.txt` containing a segment number runs only that segment. Without these files nothing is written.

## Not in it

- The tide on nearby small craft and debris is not shown. The mechanics are real (MODEL.md section 8), but a crossing that touches a small ship takes the whole hull (the wall is steep), so there is nothing gentle to show and a safe, visible case is not a case the model produces.
- In the nebula mission the lens takes light that leaves the screen from the scene copy, not from the star cubemap (the cubemap has no nebula). The part of the screen the bubble covers therefore shows the fogged scene tinted by the Doppler shift; at the largest size the recorded frames show teal and green bands, which is the correct Doppler shift of purple fog (olive green at g = 0.85, teal green at g = 1.2). The hull image is fogged like the ship at rest.
- Shield impacts, transparent hull meshes and model fireballs are not split by the per-fragment layering (MODEL.md section 12); no segment relies on them.

## Files

- `data/missions/alcubierre-showcase.fs2`, `alcubierre-showcase-nebula.fs2`: the missions. Each ship of a segment is a mission ship with an arrival cue that never fires; the script brings it in with `makeShipArrive`. Ships flagged `no-arrival-warp` appear at once, the others arrive through the Alcubierre warp-in.
- `data/tables/alcubierre-showcase-shp.tbm`: sets `$Warpin type` and `$Warpout type` to `Alcubierre` on the four ship classes used.
- `data/tables/alcubierre-snd.tbm`, `alcubierre-fbl.tbm`, `data/sounds/`: the warp sounds and the bubble fireball entry, as in `alcubierre-demo`.
- `data/tables/alcubierre-showcase-sct.tbm`: the script. It draws only captions; the effects are the engine's.
