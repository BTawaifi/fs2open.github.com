"""Case a analysis: sprite energy in the wall row against the control row, per capture.

usage: analyze_a.py [--shot rows_1] dir [dir ...]
The wall row is the row of blobs nearest the screen middle in y, the control row the one with the most blobs above it. The
energy of a blob is the luminance sum of its bounding box grown by 5 px. For each dir the control mean, then for each wall
blob E / control mean (1.0 = no change).
"""
import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from imgtools import blobs  # noqa: E402


def rows_of(bl, tol=12):
    rows = []
    for b in bl:
        for r in rows:
            if abs(r[0][0] - b[0]) <= tol:
                r.append(b)
                break
        else:
            rows.append([b])
    return rows


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('--shot', default='rows_1')
    ap.add_argument('dirs', nargs='+')
    a = ap.parse_args()
    for d in a.dirs:
        img = os.path.join(d, 'alct_a_%s.png' % a.shot)
        bl = blobs(img, 40.0, 6)
        rows = rows_of(bl)
        rows.sort(key=lambda r: -len(r))
        control = rows[0]
        ce = sorted(b[4] for b in control)
        mean = ce[len(ce) // 2]
        wall = [r for r in rows[1:] if abs(r[0][0] - 540) < 80]
        print(os.path.basename(d), 'control y %.0f n %d median E %.0f (min %.0f max %.0f)' % (control[0][0], len(control), mean, ce[0], ce[-1]))
        for r in wall:
            print('  wall row y %.0f:' % r[0][0], ' '.join('x%.0f:%.2f' % (b[1], b[4] / mean) for b in sorted(r, key=lambda b: b[1])))
