# Alcubierre warp demo

Playing the campaigns, the metric buffer controls, adding the warp to other mods (`make_alcubierre_mod.py`) and sharing
a build: see [USER_GUIDE.md](USER_GUIDE.md).

Build the `Freespace2` CMake target and copy `alcubierre-demo` into a FreeSpace 2 installation. With a single-player pilot, launch the rebuilt engine with `-mod alcubierre-demo -start_mission alcubierre-range -soft_particles`.

Hold position for the two Ulysses fighters, then watch the Orion pass side-on and the Hecate fly away. The port fighter's arrival brings the outer wall of its field to within 72.8 u of Alpha 1; at that range the wall's steep gradient strains Alpha 1 (see the table below). Restart and press Alt+J for your own cockpit departure. The normal mission debrief follows the jump.

Use `$Warpin native type: Alcubierre` and `$Warpout native type: Alcubierre` on a species, ship class, or mission ship. The bubble radius is at least 1.35 times the hull radius, and the existing warp radius fields can increase it. The `Alcubierre Bubble` fireball entry selects the texture the effect pass uses. Optional warp sounds play locally for the warping pilot. Multiplayer uses the standard engine path.

## What is simulated

[MODEL.md](MODEL.md) is the contract: one hypothetical spacetime, the original Alcubierre shift metric with a prescribed bubble trajectory and a hypothetical external control of `v_s(t)`. The simulator does not model a source for the exotic stress-energy, and none is known. Motion, hull image, background lensing and mechanical loads all read the same field, evaluated by `code/ship/alcubierre_metric.h` (engine) and by the CPU reference solver (`reference/`).

- **One scale.** Light speed is `2000 u/s` for every body. A transit peaks at beta 2 (`4000 u/s` relative to the drift frame), so a 1.5 s fighter leg is 3000 u long and a 3.7 s Orion leg is about 7500 u. Ordinary flight stays below 0.05 c.
- **Motion.** The center follows the trajectory table of MODEL.md section 4: departures charge for 1.4 s with the field present but `v_s = 0`, then the speed rises through a smooth C2 ramp; arrivals start at beta 2 and ramp down to rest exactly at the mission placement with the configured drift. The bubble radius never changes and there is no collapse, ring, residual pulse or fade. The comoving ship feels no thrust. The warp itself applies no force to it.
- **Hull image.** The rigid hull is drawn where its light comes from. Each frame the CPU solves, for the current camera, which view direction reaches each point of a 3x3x5 body-frame lattice around the transit assembly (backward ray trace, exact flat segments, RK4 in the wall, Newton solve on the interior miss). The model vertex shader interpolates that lattice, so the hull is displaced, sheared and delayed by the field, and it disappears when no light from it can reach the camera. The lattice stores each point's displacement from its true position, so a hull whose lattice was not re-solved for a frame still moves with the ship. The hull fragment colour goes through the Doppler/spectral matrix of MODEL.md section 7. There is no beta-based fade, no constant-velocity light-delay, and no hard cut at despawn. The lattice is not solved for a transit whose swept bubble is outside the view, a rootless point retries the full seed search only every eighth frame, and a 4 ms per-frame budget limits the solve (the points it does not reach keep their last displacement for a frame or two).
- **Light tail.** Gameplay despawn is on schedule. After a departure the engine keeps drawing a render-only copy of the departed assembly from the analytic post-departure trajectory through the same lattice solve until no lattice point has a root, its apparent size is under half a pixel, or `2T + 10 s` pass. The copy takes no part in collisions, targeting, radar or mission logs. Arrival bubbles keep their lensing alive until the light that crossed the field before it stopped has reached the camera.
- **Background lensing.** One tracer serves interior and exterior views. For each pixel the fragment shader integrates the camera ray backward through the time-dependent field using the bubble's own analytic trajectory (passed as per-bubble uniforms), with exact flat segments, RK4 in the wall, a history window and a horizon class. Escaped rays read the framebuffer at the direction they arrive from and are shifted by the spectral matrix. Rays that hit the hull core are left alone so the separately drawn hull image shows. There is no glowing sphere, portal sprite or rim.
- **Nearby matter.** Every free object that the swept wall reaches is a centre point plus six cloud points on its axes, integrated along timelike geodesics over the same frame interval as the object's own step. The centre gets the displacement and velocity change. The six points stay free-falling for the whole crossing, and the Green strain of that cloud against the rigid hull, taken at its running peak, maps to `WARP_TIDE` damage (yield 0.2 %, ultimate 5 %, bypasses shields), so the damage of one crossing does not depend on the frame rate. The antisymmetric and differential parts change orientation and spin. A vacuum or an empty volume produces no change. There is no EMP, radial shove or particle fan. A ship carried by a field that aborts or ends leaves at its drift velocity.
- **Engines.** Thruster, RCS and glow point intensity ramps down over the 1.4 s departure charge, stays off while the field carries the ship, and ramps back up over 1.4 s after an arrival completes.

`On Alcubierre Warp Pulse` still reports the start and end of a transit with `hv.Self`, `hv.Arriving`, and `hv.Forming`.

## Limits and approximations (see MODEL.md section 9 and the implementation notes)

- Non-field objects use instant light. Retardation, lensing and Doppler apply to light that interacts with an Alcubierre field and to the transiting hull's own image.
- One field per ray, one rendered image per hull lattice point (the image the warm start from the previous frame's direction converges to; a point without a previous direction takes the later-emitted image of the seed search; secondary images exist in the solver and the reference but are not drawn).
- The lensed background comes from the current framebuffer. Light from offscreen or occluded directions is unavailable and lensing fades at the screen border.
- The hull image is a trilinear lattice of 45 solved points, not a per-vertex solve; its interpolation error is not measured. Lighting, shadows received and motion are those of the hull's rest frame. The transiting hull casts no shadow, receives no decals, and has zero object motion vectors (Vulkan); its thrusters and glow points are off during the leg.
- The wall is steep (18 u wide for a fighter, gradient up to 4000 u/s), so a crossing that overlaps a small ship at all can give strains far above the 5 % ultimate and take the whole hull. The strain falls very quickly with distance: see the demo pass table.
- The Lua prototype in `alcubierre-lua` is the old stock-portal trial and does not use any of this.

## Which passes load Alpha 1

`alcubierre-range` (Alpha 1 at the origin, hull 250, object radius 14.1, so the cloud offset is 7.05 u). Strain is the largest principal Green strain of the free-fall cloud (MODEL.md section 8); damage is `250 Phi(strain)`.

| Transit | Closest approach of the centre to Alpha 1 | Peak strain | Damage to Alpha 1 |
| --- | --- | --- | --- |
| Port Fighter arrival (3 s) | 72.2 u, wall `r_out` = 74.1 u | 0.0415 (game) | 205.7 (game, OpenGL) |
| Starboard Fighter arrival (8 s) | 103 u | 0 | 0 |
| Port Fighter departure (about 14 s) | depends on its heading after the arrival (see below) | 0 in the game run (heading 125 u clear) | 0 |
| Starboard Fighter departure | 202 u in the game run | 0 | 0 |
| Port Destroyer (Orion) arrival and departure | about 2940 u, `r_out` = 1886 u | 0 | 0 |
| Starboard Destroyer (Hecate) arrival | 2101 u, `r_out` = 1789 u (the ship is tilted 4.25 degrees in the mission file so the capsule stays 300 u clear; untilted it passed at 1720 u and took strain 0.47) | 0 | 0 |
| Starboard Destroyer departure | 5480 u | 0 | 0 |

The fighters drift and turn slowly after they arrive (their orientation is not the mission file's), so the Port Fighter's departure heading is whatever the physics leaves it with. With the mission file's heading (-z) its departure would sweep Alpha 1 at 56 u and take the whole hull. Moving the Port Fighter's start 2 u further from Alpha 1 in x (to -45) lowers the arrival graze to about 43 % of the hull; to -47 about 14 %.

## CPU reference solver

`reference/build.ps1` compiles `reference/alcubierre_reference.cpp` (it includes the same metric header as the engine) with MinGW g++ into `build/alcubierre-reference-bin/` and runs it, then `reference/make_images.py` writes PNGs and one contact sheet per scenario under `build/alcubierre-reference/`. It renders a fixed latitude/longitude sky with coloured meridians, static fiducial discs and an opaque checkered hull, for flat and low-speed controls, the paper-style steady tanh bubble from four observer positions, and the Orion departure and arrival seen from the side, ahead, behind and the cockpit. `summary.json` lists class counts per frame, the last Hull-class ray time after despawn for each departure view, wall-step convergence and timing. `ray_log.csv` has a sparse per-frame ray log.
