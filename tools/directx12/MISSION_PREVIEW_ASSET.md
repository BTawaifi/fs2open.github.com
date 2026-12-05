# Controlled DX12 mission preview asset

This is a reproducible asset recipe for the private stock-object DX12 OpenXR and
FSR mission checks. It generates no mission and includes no game assets. Use a
separate scratch mod with your own licensed FreeSpace 2 installation and a
matching FSO/FRED build. The generator's checks are not proof of a FRED load,
a native Windows draw, headset presentation or FSR history acceptance.

## Generate the scratch mod

From the source checkout in PowerShell:

```powershell
$preview = Join-Path $env:TEMP "fs2-dx12-preview-clean"
New-Item -ItemType Directory -Path $preview
python tools/directx12/make_mission_preview_asset.py "$preview"
python tools/directx12/make_mission_preview_asset.py --verify "$preview"
```

Use a fresh path each time you generate. The generator refuses any nonempty
output directory, and verification never writes. If the launcher expects a
subdirectory of the game root, move this generated directory there or choose
that location initially. Load only this scratch mod and the licensed base
assets. Do not add MediaVPs or a global asset override for this check.

The output has an original, shallow closed panel, 120 × 70 × 16 units, in
`data/models/dx12-preview-panel.pof`. POF 2200 uses one `detail0` submodel, one LOD,
one material and a bounded six-quad BSP leaf. The only map is an asymmetric
four-color RGB TGA in `data/maps`, with no alpha or alternate texture names.
`data/tables/dx12-preview-prp.tbm` registers the class **DX12 Preview Panel** with
`"no lighting"`. See the generator for the aligned POF layout; it walks the
written-format shape independently before producing files.

## Author and verify two missions

1. Start FRED or QtFRED with the scratch mod active, make a plain single-player
   FreeSpace 2 mission, and keep one stock player-start ship, with no other
   ships, wings, jump nodes or waypoints. Keep the player stationary and don't
   fire for the baseline. In QtFRED choose **DX12 Preview Panel** in the Props
   dropdown and use Ctrl+Shift+click to place exactly one prop. Use Object
   Orientation to set the prop to `(0, 0, 250)` and its rotation to identity.
   Set the player start to `(0, 0, 0)` facing +Z, with zero pitch/bank/heading.
   Keep the prop's instance flags at defaults: no alpha multiplier, warp,
   animation or scripted rendering. Save to the scratch mod's `data/missions`.
2. In the Background editor set the number of stars to zero. No background
   bitmap, skybox, nebula, motion debris or environment mapping. For the FSR
   copy, don't rely on an empty Sun list: stock may insert a default sun at
   heading -60°. Use one valid base-game sun pointing directly opposite the
   fixed camera (candidate heading 180° for +Z, pitch/bank zero), and confirm
   from the saved view in-game that no sprite or halo is visible. Do not
   remove or patch the stock background draw for the test.
3. **XR mission copy:** keep first-person view on the player facing the prop
   (don't script a camera). Baseline in a normal renderer first: the center
   panel must be visibly opaque and show its distinct color blocks from the
   start. Use the private switch and hardware requirements in
   [OPENXR_PROBE.md](OPENXR_PROBE.md#private-loaded-mission-prop-slice).
   Capture the same desktop view and the acceptance log, and inspect both
   eyes on physical hardware. A drawn desktop panel alone isn't a stereo pass.
4. **FSR mission copy:** author an external full-viewport camera at
   `(0, 0, 0)` facing `(0, 0, 250)` from the first gameplay frame, and place
   the player-start ship behind it, e.g. `(0, 0, -1000)`, with zero velocity.
   In FRED Events, a candidate setup is a single `when true` event issuing
   `set-camera "DX12 Preview Camera"`, `set-camera-position 0 0 0`, and
   `set-camera-facing 0 0 250` with no interpolation or FOV override. Validate
   actual activation timing in the Windows native build: this event recipe
   is not proof of first-frame activation.
   An initial cockpit frame may legitimately render at full native size. If the first frame still enters
   the cockpit or the prop does not reach the accepted world queue, record
   the native fallback or rejection; neither counts as a temporal pass.
   Follow [PRIVATE_FSR_MISSION.md](PRIVATE_FSR_MISSION.md) for options,
   runtime/provider, background and temporal acceptance requirements. Leave
   optional particles out of this baseline.
5. For each positive result keep the saved FRED mission, build/commit, GPU
   adapter and runtime/provider versions, exact flags, log/rejection, and native
   screenshots (and headset evidence for XR). Do not run XR and FSR together.
   Avoid reporting a linked viewport, successful portable generation, or an
   empty/unsupported mission as positive native mission coverage.
