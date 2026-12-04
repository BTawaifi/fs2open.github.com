"""Writes the test missions of the Alcubierre test mod (data/missions/alct-<case>.fs2).

Every mission holds only the player's ship; the scenes are built by data/tables/alcubierre-tests-sct.tbm, which picks
its case from the mission file name. Missions marked nebula use the full nebula of the showcase nebula mission.

usage: python gen_missions.py [output directory]
"""
import os
import sys

CASES = {
    # case: (title, nebula)
    "a": ("Wall straddler, frozen frame (brightness at the wall)", False),
    "b": ("One ship straddling two bubbles, frozen frame", False),
    "c": ("Shield impacts, transparent hull and model fireballs inside the lens", False),
    "d": ("Player jump inside the bubble in a full nebula", True),
    "e": ("Player jump from a moving start (thrust, afterburner, fuel, HUD, trail)", False),
    "f2": ("Full against Adaptive at one instant, straddler scene", False),
    "f3": ("Full against Adaptive at one instant, Orion hull image scene", False),
    "g2": ("Heavy lens timing: a capital ship in front of another (showcase segment 2)", False),
    "g3": ("Heavy lens timing: hull image and light tail (showcase segment 3)", False),
    "g6": ("Heavy lens timing: two fighters arrive and leave together (showcase segment 6)", False),
    "g6t": ("Heavy lens timing: segment 6 with frame captures at the bubble close", False),
    "g8": ("Heavy lens timing: fog and the hull image (showcase segment 8)", True),
    "i": ("Lighting of the hull across the onset of the field", False),
    "h": ("First use of the Alcubierre warp in a mission (shader and pipeline stall)", False),
    "j1": ("Static metric buffer: an arriving attacker's wall sweeps a cruiser", False),
    "j2": ("Static metric buffer: an attacker departs off a cruiser's bow", False),
    "j3": ("Static metric buffer: an attacker passes alongside a cruiser", False),
    "j4": ("Static metric buffer: a frigate in a destroyer's wall (overload, lockout)", False),
    "j5": ("Static metric buffer: the j1 wall seen from inside the braced cruiser (cockpit camera)", False),
    "k1": ("Static metric buffer: a fighter warps in through a destroyer", False),
    "k2": ("Static metric buffer: a fighter warps out through a destroyer", False),
    "k3": ("Static metric buffer: a cruiser warps in through a destroyer", False),
    "k4": ("Static metric buffer: a cruiser warps out through a destroyer", False),
    "k5": ("Static metric buffer: a fighter warps in inside a destroyer's volume", False),
    "k6": ("Static metric buffer: a fighter warps in through another fighter (fighter wall on a fighter hull)", False),
    "jg": ("Static metric buffer timing: the g2 lens scene with a braced cruiser in the wall", False),
    "j6": ("Static metric buffer timing: the j5 cockpit camera without frame captures", False),
    "j7": ("Static metric buffer: the player's own cruiser in the j1 wall, option Game.AlcubierreAutoBrace", False),
    "j8": ("Static metric buffer: the player's own cruiser in the j1 wall seen from its own view with the HUD (brace gauge)", False),
    "radii": ("Model radii of the campaign buffer table classes", False),
    "kf1": ("Static metric buffer: k1 with a camera that follows the carried destroyer", False),
    "kf3": ("Static metric buffer: k3 with a camera that follows the carried destroyer", False),
    "kb1": ("Static metric buffer: k1 in a nebula (bright background for the wall)", True),
    "kb3": ("Static metric buffer: k3 in a nebula (bright background for the wall)", True),
    "m1": ("Static metric buffer: a destroyer's wall over a destroyer", False),
    "m2": ("Two destroyer bubbles near each other (departure and arrival in adjacent lanes)", False),
    "n1": ("Static metric buffer: the tide cell budget, 48 Orions in the wall of an arriving Fenris", False),
    "n2": ("Static metric buffer: a docked Fenris and Poseidon in the j1 wall", False),
    "n3": ("Static metric buffer: two arriving Fenris walls share the tide cell budget at 48 Orions", False),
    "gd1": ("Static metric buffer: the j1 wall over a cruiser with a guardian hull", False),
}

# Cases whose player ship is not the Hercules (the class needs a buffer block in the test ship table).
PLAYER_CLASS = {"j7": "GTC Fenris", "j8": "GTC Fenris"}

HEAD = """#Mission Info

$Version: 0.10
$Name: XSTR("{title}", -1)
$Author: Alcubierre test mod
$Created: 12/02/26 at 00:00:00
$Modified: 12/02/26 at 00:00:00
$Notes:
Test mission {case} of the Alcubierre test mod. The camera is scripted and the mission quits by itself.
$End Notes:

$Mission Desc:
 XSTR("{title}", -1)
$end_multi_text

+Game Type Flags: 1
+Flags: {flags}
{nebawacs}$AI Profile: FS2 RETAIL

#Command Briefing

#Briefing
$start_briefing
$num_stages: 1

$start_stage
$multi_text
XSTR("Test mission {case}.", -1)
$end_multi_text
$voice: none
$camera_pos: 0.0, 0.0, -400.0
$camera_orient:
	1.0, 0.0, 0.0,
	0.0, 1.0, 0.0,
	0.0, 0.0, 1.0
$camera_time: 500
$num_lines: 0
$num_icons: 0
$Flags: 0
$formula: ( true )
$end_stage

$end_briefing

#Debriefing_info
$Num stages: 0

#Players
$Starting Shipname: Alpha 1
$Ship Choices: (
    "{player}" 4
)
+Weaponry Pool: (
    "Rockeye" 100
)

#Objects

$Name: Alpha 1
$Class: {player}
$Team: Friendly
$Location: 0, 0, 0
$Orientation:
    1, 0, 0,
    0, 1, 0,
    0, 0, 1
$AI Behavior: None
$Cargo 1: XSTR("Nothing", -1)
+Initial Velocity: 0
+Initial Hull: 100
+Subsystem: Pilot
$Arrival Location: Hyperspace
$Arrival Cue: ( false )
$Departure Location: Hyperspace
$Departure Cue: ( false )
$Determination: 10
+Flags: ( "cargo-known" "player-start" )
+Flags2: ( )
+Respawn priority: 0
+Group: 0
+Use Table Score:
+Score: 0

#Wings

$Name: Alpha
$Waves: 1
$Wave Threshold: 0
$Special Ship: 0
$Arrival Location: Hyperspace
$Arrival Cue: ( true )
$Departure Location: Hyperspace
$Departure Cue: ( false )
$Ships: ( "Alpha 1" )
+Hotkey: 0
+Flags: ( )

#Events
#Goals
#Waypoints
#Messages
#Reinforcements

#Background bitmaps
$Num stars: 2500
$Ambient light level: {ambient}
$Sun: SunWhite
+Angles: 0 0 180
+Scale: 1.0
{neb}
#Asteroid Fields
#Music
$Event Music: None
$Briefing Music: None

#End
"""


def mission(case, title, nebula):
    return HEAD.format(
        title=title,
        case=case,
        player=PLAYER_CLASS.get(case, "GTF Hercules"),
        flags=1028 if nebula else 1024,
        nebawacs="+NebAwacs: 6000.000000\n" if nebula else "",
        ambient=0 if nebula else 7895160,
        neb="+Neb2: nbackblue1\n\n+Neb2Flags: 48\n" if nebula else "",
    )


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "data", "missions")
    os.makedirs(out, exist_ok=True)
    for case, (title, nebula) in CASES.items():
        path = os.path.join(out, "alct-%s.fs2" % case)
        with open(path, "w", newline="\n", encoding="ascii") as f:
            f.write(mission(case, title, nebula))
        print(path)


if __name__ == "__main__":
    main()
