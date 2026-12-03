"""Pixel comparison of the stock frames captured by check_pass.ps1 (stock\\<base|new>-<api>-r<n>.png).

  python stock_frame_compare.py <stock folder>

For every API: baseline against baseline (the noise floor of the capture: same exe, different run), then every baseline
against every new frame. A frame file may be a PNG or the text 'data:image/png;base64,...' that the mission script writes.
"""
import base64
import glob
import io
import os
import sys

import numpy as np
from PIL import Image


def load(path):
    raw = open(path, 'rb').read()
    prefix = b'data:image/png;base64,'
    if raw.startswith(prefix):
        raw = base64.b64decode(raw[len(prefix):])
    return np.asarray(Image.open(io.BytesIO(raw)).convert('RGB')).astype(np.int16)


def compare(a, b):
    if a.shape != b.shape:
        return 'shape %s against %s' % (a.shape, b.shape)
    d = np.abs(a - b).max(axis=2)
    n = d.size
    return 'differing pixels %d of %d (%.4f%%), over 8 levels %d, over 32 levels %d, max %d, mean %.4f' % (
        int((d > 0).sum()), n, 100.0 * (d > 0).sum() / n, int((d > 8).sum()), int((d > 32).sum()), int(d.max()), float(d.mean()))


root = sys.argv[1]
incomplete = False
for api in ('opengl', 'vulkan'):
    base = sorted(glob.glob(os.path.join(root, 'base-%s-r*.png' % api)))
    new = sorted(glob.glob(os.path.join(root, 'new-%s-r*.png' % api)))
    print('== %s: %d baseline frames, %d new frames' % (api, len(base), len(new)))
    if not base or len(base) != len(new):
        incomplete = True
        continue
    for i in range(len(base)):
        for j in range(i + 1, len(base)):
            print('  noise floor %s vs %s: %s' % (os.path.basename(base[i]), os.path.basename(base[j]), compare(load(base[i]), load(base[j]))))
    for b in base:
        for n in new:
            print('  %s vs %s: %s' % (os.path.basename(b), os.path.basename(n), compare(load(b), load(n))))

if incomplete:
    sys.exit('Stock A/B evidence is missing or unbalanced.')
