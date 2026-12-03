"""Case a differential: the straddling ship alone, from the same frozen instant rendered without it (base_1) and with it (hull_1).

usage: analyze_a_diff.py dir [dir ...]
The ship's pixels are those where hull_1 differs from base_1 by more than 8 levels. Prints the mean luminance of those
pixels per 20 px column bin and the largest local dip: the bin whose mean is lowest relative to the mean of the bins
two to four steps away on both sides (1.0 = no dip). The wall position follows from the image (the dip, if there is one,
sits where the ship crosses the lensed region), so no coordinates are needed.
"""
import os
import sys

import numpy as np
from PIL import Image


def load(path):
    return np.asarray(Image.open(path).convert('RGB')).astype(float)


def analyse(d):
    base = load(os.path.join(d, 'alct_a_base_1.png'))
    hull = load(os.path.join(d, 'alct_a_hull_1.png'))
    mask = np.abs(hull - base).max(axis=2) > 8
    lum = hull.mean(axis=2)
    xs = np.where(mask.any(axis=0))[0]
    if len(xs) == 0:
        print(d, 'no ship pixels')
        return
    bins = []
    for x0 in range(int(xs.min()) // 20 * 20, int(xs.max()) + 1, 20):
        m = mask[:, x0:x0 + 20]
        if m.sum() >= 40:
            bins.append((x0, float(lum[:, x0:x0 + 20][m].mean()), int(m.sum())))
    worst = (1.0, None)
    for i, (x0, mean, n) in enumerate(bins):
        around = [bins[j][1] for j in range(len(bins)) if 2 <= abs(j - i) <= 4]
        if len(around) >= 2:
            ratio = mean / max(np.mean(around), 1e-6)
            if ratio < worst[0]:
                worst = (ratio, x0)
    print(d, 'ship pixels', int(mask.sum()), 'columns', int(xs.min()), int(xs.max()), 'largest dip %.3f at x=%s' % worst)
    print('  profile (x: mean luminance):', ' '.join('%d:%.0f' % (b[0], b[1]) for b in bins))
    ref_path = os.path.join(d, 'alct_a_ref_1.png')
    if os.path.exists(ref_path):
        # The same ship at the same pose outside every bubble: its mean luminance per bin, over its own pixels (those
        # that differ from the frame's dark sky), and the ratio of the shown ship to it.
        ref = load(ref_path)
        ref_lum = ref.mean(axis=2)
        ref_mask = ref.max(axis=2) > 40
        ratios = []
        for x0, mean, n in bins:
            m = ref_mask[:, x0:x0 + 20]
            if m.sum() >= 40:
                ratios.append((x0, mean / max(float(ref_lum[:, x0:x0 + 20][m].mean()), 1e-6)))
        print('  reference (same ship, no bubble) ratio shown/reference per bin:', ' '.join('%d:%.2f' % r for r in ratios))
        if ratios:
            worst_ratio = min(ratios, key=lambda r: r[1])
            print('  lowest shown/reference ratio %.2f at x=%d' % (worst_ratio[1], worst_ratio[0]))


if __name__ == '__main__':
    for d in sys.argv[1:]:
        analyse(d)
