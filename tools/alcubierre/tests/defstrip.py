"""Close-up strips of the defender of a buffer test run (cases j1 to j4): a crop around the projected position of the
defender in every dense frame between two mission times, enlarged, labelled with the mission time.

usage: defstrip.py <run folder> <case> <t0> <t1> <out png>

The position comes from the "def pos" lines of test-log.txt (every 0.25 s, linear interpolation) and the camera of the
case (the same fixed camera as the scene script); F_PX is the focal length in pixels fitted to the 0.9 rad camera.
"""
import math
import os
import re
import sys

from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import collage  # noqa: E402

F_PX = 753.0
HALF = 90
SCALE = 3
CAMERAS = {  # case: (scene base B, camera offset from B, target offset from B)
    'j1': ((240000.0, 0.0, 12000.0), (1300.0, 2600.0, 2800.0), (0.0, 0.0, 2800.0)),
    'j2': ((260000.0, 0.0, 12000.0), (1300.0, 2600.0, 3000.0), (0.0, 0.0, 3000.0)),
    'j3': ((280000.0, 0.0, 12000.0), (3000.0, 2800.0, 1500.0), (900.0, 0.0, 1500.0)),
    'j4': ((300000.0, 0.0, 12000.0), (1000.0, 2000.0, 3000.0), (0.0, 0.0, 3000.0)),
}


def sub(a, b):
    return [a[i] - b[i] for i in range(3)]


def dot(a, b):
    return sum(a[i] * b[i] for i in range(3))


def cross(a, b):
    return [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]


def unit(a):
    n = math.sqrt(dot(a, a))
    return [x / n for x in a]


def project(case, p):
    base, cam_off, tgt_off = CAMERAS[case]
    cam = [base[i] + cam_off[i] for i in range(3)]
    tgt = [base[i] + tgt_off[i] for i in range(3)]
    f = unit(sub(tgt, cam))
    r = unit(cross([0.0, 1.0, 0.0], f))
    u = cross(f, r)
    d = sub(p, cam)
    z = dot(d, f)
    return 960.0 + F_PX * dot(d, r) / z, 540.0 - F_PX * dot(d, u) / z


def def_track(folder):
    pts = []
    for line in open(os.path.join(folder, 'test-log.txt'), errors='replace'):
        m = re.match(r'([\d.]+) f\d+ def pos=\(([-\d.]+),([-\d.]+),([-\d.]+)\)', line)
        if m:
            pts.append((float(m.group(1)), [float(m.group(2)), float(m.group(3)), float(m.group(4))]))
    return pts


def at(pts, t):
    if t <= pts[0][0]:
        return pts[0][1]
    for i in range(1, len(pts)):
        if pts[i][0] >= t:
            w = (t - pts[i - 1][0]) / max(1e-9, pts[i][0] - pts[i - 1][0])
            return [pts[i - 1][1][k] + w * (pts[i][1][k] - pts[i - 1][1][k]) for k in range(3)]
    return pts[-1][1]


def main(folder, case, t0, t1, out):
    pts = def_track(folder)
    tiles = []
    for _, t, path in collage.shots(folder):
        if t < t0 or t > t1:
            continue
        x, y = project(case, at(pts, t))
        x0 = int(max(0, min(1920 - 2 * HALF, x - HALF)))
        y0 = int(max(0, min(1080 - 2 * HALF, y - HALF)))
        img = Image.open(path).convert('RGB').crop((x0, y0, x0 + 2 * HALF, y0 + 2 * HALF))
        img = img.resize((2 * HALF * SCALE, 2 * HALF * SCALE), Image.NEAREST)
        draw = ImageDraw.Draw(img)
        draw.rectangle((0, 0, img.width, 20), fill=(0, 0, 0))
        draw.text((4, 2), '%s t=%.3f' % (os.path.basename(folder), t), fill=(255, 255, 0), font=collage.font(15))
        tiles.append(img)
    cols = 6
    collage.sheet(tiles, cols, (len(tiles) + cols - 1) // cols, out)
    print(out, len(tiles), 'tiles')


if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2], float(sys.argv[3]), float(sys.argv[4]), sys.argv[5])
