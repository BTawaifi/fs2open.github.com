"""Gate identical-scene stock captures against repeat-to-repeat noise for each renderer."""

import argparse
import base64
import io
from itertools import combinations, product
from pathlib import Path

import numpy as np
from PIL import Image


# Fraction of pixels with a maximum RGB delta >8, >32, and mean of that maximum (0–255).
# Allow a small excess over measured baseline noise. Reject unstable baselines instead of
# raising the tolerance until any candidate passes.
MARGIN = (0.0005, 0.0001, 0.08)
MAX_BASELINE_NOISE = (0.005, 0.001, 0.35)


def load(path):
    raw = path.read_bytes()
    prefix = b'data:image/png;base64,'
    if raw.startswith(prefix):
        raw = base64.b64decode(raw[len(prefix):], validate=True)
    with Image.open(io.BytesIO(raw)) as image:
        return np.asarray(image.convert('RGB'), dtype=np.int16)


def metrics(a, b):
    delta = np.abs(a - b).max(axis=2)
    return float((delta > 8).mean()), float((delta > 32).mean()), float(delta.mean())


def describe(row):
    return 'over 8: %.4f%%; over 32: %.4f%%; mean max-channel delta: %.4f' % (
        100 * row[0], 100 * row[1], row[2])


def check_api(root, api):
    baseline = sorted(root.glob(f'base-{api}-r*.png'))
    candidate = sorted(root.glob(f'new-{api}-r*.png'))
    print(f'== {api}: {len(baseline)} baseline frames, {len(candidate)} new frames')
    if len(baseline) < 2 or len(baseline) != len(candidate):
        print('  FAIL: need at least two balanced captures to measure the baseline noise.')
        return False
    frames = {path: load(path) for path in baseline + candidate}
    if len({frame.shape for frame in frames.values()}) != 1:
        for path, frame in frames.items():
            print(f'  {path.name}: {frame.shape}')
        print('  FAIL: capture dimensions do not match.')
        return False
    noise = [0.0] * len(MARGIN)
    for a, b in combinations(baseline, 2):
        row = metrics(frames[a], frames[b])
        noise = [max(x, y) for x, y in zip(noise, row)]
        print(f'  baseline {a.name} vs {b.name}: {describe(row)}')
    if any(x > limit for x, limit in zip(noise, MAX_BASELINE_NOISE)):
        print(f'  FAIL: unstable baseline; ceiling: {describe(MAX_BASELINE_NOISE)}')
        return False
    limit = [x + margin for x, margin in zip(noise, MARGIN)]
    print(f'  candidate limit: {describe(tuple(limit))}')
    passed = True
    for a, b in product(baseline, candidate):
        row = metrics(frames[a], frames[b])
        clean = all(x <= cap for x, cap in zip(row, limit))
        print(f'  {"PASS" if clean else "FAIL"} {a.name} vs {b.name}: {describe(row)}')
        passed &= clean
    return passed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder', type=Path)
    args = parser.parse_args()
    try:
        ok = [check_api(args.folder, api) for api in ('opengl', 'vulkan')]
    except (OSError, ValueError) as error:
        parser.exit(1, f'Stock A/B: unreadable capture: {error}\n')
    if not all(ok):
        parser.exit(1, 'Stock A/B failed: missing, unstable or materially different frames.\n')


if __name__ == '__main__':
    main()
