"""Small image helpers for the test-mod captures.

  imgtools.py diff a.png b.png            pixel differences (mean, count over 8 and 32 levels)
  imgtools.py sheet out.png cols width a.png b.png ...   contact sheet
  imgtools.py blobs a.png [min_lum]       sprite blobs and their summed luminance (window grown by 5 px)
"""
import sys

import numpy as np
from PIL import Image


def load(path):
    return np.asarray(Image.open(path).convert('RGB')).astype(float)


def diff(a, b):
    d = np.abs(load(a) - load(b)).max(axis=2)
    return {'mean': float(d.mean()), 'gt8': int((d > 8).sum()), 'gt32': int((d > 32).sum())}


def sheet(out, cols, width, files):
    ims = [Image.open(f).convert('RGB') for f in files]
    h = int(width * ims[0].height / ims[0].width)
    rows = (len(ims) + cols - 1) // cols
    s = Image.new('RGB', (cols * width, rows * h))
    for i, im in enumerate(ims):
        s.paste(im.resize((width, h), Image.LANCZOS), ((i % cols) * width, (i // cols) * h))
    s.save(out)


def blobs(path, min_lum=40.0, min_size=8, max_h=80):
    from scipy import ndimage as ndi
    lum = load(path).mean(axis=2)
    lab, n = ndi.label(lum > min_lum)
    out = []
    for ys, xs in ndi.find_objects(lab):
        h = ys.stop - ys.start
        w = xs.stop - xs.start
        if h < min_size or w < min_size or h > max_h:
            continue
        y0 = max(0, ys.start - 5)
        x0 = max(0, xs.start - 5)
        e = lum[y0:ys.stop + 5, x0:xs.stop + 5].sum()
        out.append(((ys.start + ys.stop) / 2, (xs.start + xs.stop) / 2, w, h, float(e)))
    out.sort()
    return out


if __name__ == '__main__':
    cmd = sys.argv[1]
    if cmd == 'diff':
        print(diff(sys.argv[2], sys.argv[3]))
    elif cmd == 'sheet':
        sheet(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), sys.argv[5:])
    elif cmd == 'blobs':
        for r in blobs(sys.argv[2], float(sys.argv[3]) if len(sys.argv) > 3 else 40.0):
            print('y %.0f x %.0f w %d h %d E %.0f' % r)
