"""Counts the probe colours of make_probe_overlay.py in frame captures: how the pixels of the final lens pass got their ray.

  probe_count.py frame.png [frame2.png ...]

Per frame: pixels read from the map (green), traced in full by the reason the map block failed (magenta mixed touched and untouched,
yellow g or entry not smooth, red second difference, cyan third difference; half brightness where the block's largest g is below the
visibility floor), and pixels served dark by the floor (blue). The last line is the sum over the frames and the share of the pixels
of the lens pass that were traced in full.
"""
import sys

import numpy as np
from PIL import Image

PATTERNS = {
    'map': (0, 1, 0),
    'mixed': (1, 0, 1),
    'smooth': (1, 1, 0),
    'second': (1, 0, 0),
    'third': (0, 1, 1),
    'dark': (0, 0, 1),
}
TRACED = ('mixed', 'smooth', 'second', 'third')


def classify(rgb):
    top = rgb.max(axis=2)
    on = rgb >= 0.75 * top[..., None]
    off = rgb <= 0.25 * top[..., None]
    pure = (on | off).all(axis=2)
    full = pure & (top >= 190)
    half = pure & (top >= 95) & (top <= 165)
    counts = {}
    for name, bits in PATTERNS.items():
        match = (on == np.array(bits, dtype=bool)).all(axis=2)
        counts[name] = int((match & full).sum())
        counts[name + '_low'] = int((match & half).sum())
    return counts


def main():
    total = {}
    for path in sys.argv[1:]:
        rgb = np.asarray(Image.open(path).convert('RGB')).astype(np.int16)
        counts = classify(rgb)
        print(path.split('\\')[-1], ' '.join(f'{k}={v}' for k, v in counts.items() if v))
        for k, v in counts.items():
            total[k] = total.get(k, 0) + v
    traced = sum(total.get(k, 0) + total.get(k + '_low', 0) for k in TRACED)
    served = total.get('map', 0) + total.get('dark', 0)
    share = traced / max(traced + served, 1)
    print('total', ' '.join(f'{k}={v}' for k, v in total.items() if v), f'traced_share={share:.4f}')


main()
