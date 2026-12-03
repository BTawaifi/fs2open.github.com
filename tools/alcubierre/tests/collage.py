"""Contact sheets of a buffer test run (cases j1 to j4) from the engine's own frame dumps.

usage:
  collage.py run   <run folder> <out folder> <lo> <hi>                 per-run sheets (lossless PNG)
  collage.py pair  <off run folder> <on run folder> <out folder> <lo> <hi>   off | on sheets at the same shot index
  collage.py video <run folder> <out mp4>                              MP4 of all frames at 20 fps (1 s of video = 1 s of mission)

A run folder is a run_case output made with -Capture -Dense: one frame every 0.05 s of mission time from 1.0 s
(alct_<case>_shotNNN.png) and test-log.txt, whose "saved shotNNN" lines carry the mission time at which each frame was
saved (the tile label). Sheets take every 0.5 s of the run and every frame from lo to hi (scheduled scene time, the wall
crossing). Tiles are a crop of the frame scaled by TILE_SCALE; a sheet holds COLS x ROWS tiles.
"""
import os
import re
import sys

from PIL import Image, ImageDraw, ImageFont

CROP = (200, 240, 1720, 840)  # band of the 1920x1080 frame where the defender, the wall and the backdrop are, 1520x600
TILE_SCALE = 0.5
COLS, ROWS = 4, 6
PAIR_COLS, PAIR_ROWS = 2, 6


def font(size):
    for name in ('consola.ttf', 'arial.ttf'):
        try:
            return ImageFont.truetype('C:/Windows/Fonts/' + name, size)
        except OSError:
            pass
    return ImageFont.load_default()


def shots(folder):
    """[(index, mission time, png path)] in order."""
    times = {}
    for line in open(os.path.join(folder, 'test-log.txt'), errors='replace'):
        m = re.match(r'([\d.]+) f\d+ saved shot(\d+)', line)
        if m:
            times[int(m.group(2))] = float(m.group(1))
    out = []
    for name in sorted(os.listdir(folder)):
        m = re.match(r'alct_\w+_shot(\d+)\.png$', name)
        if m and int(m.group(1)) in times:
            out.append((int(m.group(1)), times[int(m.group(1))], os.path.join(folder, name)))
    return out


def selected(items, lo, hi):
    out = []
    for i, t, p in items:
        e = 1.0 + 0.05 * (i - 1)
        if (i - 1) % 10 == 0 or lo - 0.001 <= e <= hi + 0.001:
            out.append((i, t, p))
    return out


def tile(path, label):
    img = Image.open(path).convert('RGB').crop(CROP)
    size = (int(img.width * TILE_SCALE), int(img.height * TILE_SCALE))
    img = img.resize(size, Image.LANCZOS)
    draw = ImageDraw.Draw(img)
    draw.rectangle((0, 0, img.width, 22), fill=(0, 0, 0))
    draw.text((6, 3), label, fill=(255, 255, 0), font=font(16))
    return img


def sheet(tiles, cols, rows, path):
    if not tiles:
        return
    w, h = tiles[0].size
    out = Image.new('RGB', (cols * w, rows * h), (24, 24, 24))
    for i, t in enumerate(tiles):
        out.paste(t, ((i % cols) * w, (i // cols) * h))
    out.save(path)


def run_sheets(folder, out_dir, lo, hi):
    tag = os.path.basename(folder.rstrip('/\\'))
    os.makedirs(out_dir, exist_ok=True)
    items = selected(shots(folder), lo, hi)
    per = COLS * ROWS
    for s in range(0, len(items), per):
        part = items[s:s + per]
        tiles = [tile(p, '%s  t=%.3f s  #%d' % (tag, t, i)) for i, t, p in part]
        name = os.path.join(out_dir, '%s-sheet%02d.png' % (tag, s // per + 1))
        sheet(tiles, COLS, ROWS, name)
        print(name, '%.3f..%.3f s' % (part[0][1], part[-1][1]))


def pair_sheets(off_dir, on_dir, out_dir, lo, hi):
    off = {i: (t, p) for i, t, p in shots(off_dir)}
    on = {i: (t, p) for i, t, p in shots(on_dir)}
    tag_off = os.path.basename(off_dir.rstrip('/\\'))
    tag_on = os.path.basename(on_dir.rstrip('/\\'))
    keep = {i for i, _, _ in selected(shots(on_dir), lo, hi)}
    common = sorted(set(off) & set(on) & keep)
    os.makedirs(out_dir, exist_ok=True)
    per = PAIR_COLS * PAIR_ROWS
    base = re.sub(r'-(off|on)-', '-pair-', tag_on)
    for s in range(0, len(common), per):
        tiles = []
        for i in common[s:s + per]:
            tiles.append(tile(off[i][1], 'OFF %.3f s #%d' % (off[i][0], i)))
            tiles.append(tile(on[i][1], 'ON  %.3f s #%d' % (on[i][0], i)))
        name = os.path.join(out_dir, '%s-sheet%02d.png' % (base, s // per + 1))
        sheet(tiles, PAIR_COLS * 2, PAIR_ROWS, name)
        print(name, 'index %d..%d' % (common[s], common[min(s + per, len(common)) - 1]))


def video(folder, out_mp4):
    import subprocess
    items = shots(folder)
    listing = os.path.join(folder, 'frames.txt')
    with open(listing, 'w') as f:
        for _, _, p in items:
            f.write("file '%s'\nduration 0.05\n" % os.path.abspath(p).replace(chr(92), '/'))
    subprocess.run(['ffmpeg', '-v', 'error', '-y', '-f', 'concat', '-safe', '0', '-i', listing, '-vf', 'fps=20', '-c:v', 'libx264',
                    '-crf', '12', '-preset', 'slow', '-pix_fmt', 'yuv420p', out_mp4], check=True)
    os.remove(listing)
    print(out_mp4, len(items), 'frames')


if __name__ == '__main__':
    if sys.argv[1] == 'run':
        run_sheets(sys.argv[2], sys.argv[3], float(sys.argv[4]), float(sys.argv[5]))
    elif sys.argv[1] == 'pair':
        pair_sheets(sys.argv[2], sys.argv[3], sys.argv[4], float(sys.argv[5]), float(sys.argv[6]))
    elif sys.argv[1] == 'video':
        video(sys.argv[2], sys.argv[3])
