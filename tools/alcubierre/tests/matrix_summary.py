"""Summary table of a run_matrix.ps1 output folder (OutRoot/summary.md).

usage: matrix_summary.py OutRoot [--target MS] [--from S]
One row per (case, api, mode, exe): valid runs, median over them of interval p50, p99, worst-1% mean and max (ms), frames over
the target, stall frames (interval over 60 ms, or gpu_lens over 50 ms) summed over the runs, and PASS/FAIL of the median
worst-1% against the target. Timing on a busy machine is noise-limited, so the minimum over the runs of p50, p99 and worst-1% is
listed next to the median (a slow stretch of the machine only ever adds time), with the share of the GPU frame the lens takes
(gpu_lens / gpu_frame, which moves less with the load than either alone) and the number of runs whose load.txt (machine CPU load
in percent before the start and after the end of the run, written by run_case.ps1) was above the gate: those runs are marked
`load` and the row says how many of its runs they are. Runs whose valid.txt is not 'valid' are listed and left out. When a run holds
alct_<case>_<name>.png captures (cases f2, f3) the linear-light energy of each against full_1 is added.
"""
import argparse
import os
import re
import statistics
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from perfstat import load, stats  # noqa: E402

LOAD_GATE = 25


def load_flag(run_dir):
    """True when the machine was busier than LOAD_GATE percent at the start or the end of the run; None when load.txt is missing."""
    path = os.path.join(run_dir, 'load.txt')
    if not os.path.exists(path):
        return None
    values = [int(x) for x in re.findall(r'=(-?\d+)', open(path).read())]
    return any(v > LOAD_GATE for v in values)


NAME = re.compile(r'^(?P<prefix>[a-z0-9]+)-(?P<case>[a-z0-9]+)-(?P<mode>[a-z]+)-(?P<api>opengl|vulkan)(?P<old>-old)?-r(?P<rep>\d+)$')


def stall_frames(csv):
    names, rows = load(csv)
    col = {n.strip(): i for i, n in enumerate(names)}
    return sum(1 for r in rows if r[col['mission_s']] > 1.0 and (r[col['interval_us']] > 60000 or r[col['gpu_lens']] > 50000))


def energy_rows(out_root, run):
    try:
        import numpy as np
        from PIL import Image
    except ImportError:
        return []
    d = os.path.join(out_root, run)
    pngs = sorted(f for f in os.listdir(d) if f.startswith('alct_') and f.endswith('_full_1.png'))
    if not pngs:
        return []

    def lin(path):
        c = np.asarray(Image.open(path).convert('RGB')).astype(float) / 255
        return np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)
    base_name = pngs[0]
    stem = base_name[:base_name.index('_full_1')]
    base = lin(os.path.join(d, base_name))
    out = []
    for f in sorted(os.listdir(d)):
        if f.startswith(stem) and f.endswith('.png'):
            e = lin(os.path.join(d, f)).sum() / base.sum()
            out.append('%s %+.2f%%' % (f[len('alct_'):-4], (e - 1) * 100))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('root')
    ap.add_argument('--target', type=float, default=16.7)
    ap.add_argument('--from', dest='t0', type=float, default=1.0)
    a = ap.parse_args()
    groups, invalid, energy = {}, [], []
    for run in sorted(os.listdir(a.root)):
        m = NAME.match(run)
        d = os.path.join(a.root, run)
        if not m or not os.path.isdir(d):
            continue
        vfile = os.path.join(d, 'valid.txt')
        v = open(vfile).read().strip() if os.path.exists(vfile) else 'INVALID: no validity marker'
        if os.path.exists(os.path.join(a.root, run + '.error.txt')):
            v = 'INVALID: runner error (see error.txt)'
        if v != 'valid':
            invalid.append('%s %s' % (run, v))
            continue
        csv = os.path.join(d, 'perf.csv')
        try:
            s = stats(csv, a.t0, 1e9, False)
            if not s:
                invalid.append(f'{run} INVALID: no usable frame timings')
                continue
            s['stalls'] = stall_frames(csv)
            s['loaded'] = load_flag(d)
        except (OSError, KeyError, TypeError, IndexError, ValueError) as err:
            invalid.append(f'{run} INVALID: cannot read frame timings ({err})')
            continue
        groups.setdefault((m['case'], m['api'], m['mode'], 'before' if m['old'] else 'new'), []).append(s)
        e = energy_rows(a.root, run)
        if e:
            energy.append('%s: %s' % (run, ', '.join(e)))
    lines = ['# Matrix summary (%s)' % a.root, '',
             'target: median worst-1%% <= %.1f ms' % a.target, '',
             'load gate: a run is flagged `load` when the machine CPU was above %d %% at its start or end' % LOAD_GATE, '',
             '| case | api | mode | exe | valid runs | p50 | p99 | worst-1%% | max | min p50 | min p99 | min worst-1%% | lens/frame p50 | frames > %.1f | stall frames | load | result |' % a.target,
             '| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |']
    for key in sorted(groups):
        r = groups[key]
        med = lambda k: statistics.median(x[k] for x in r)
        ok = 'PASS' if med('worst1') <= a.target else 'FAIL'
        low = lambda k: min(x[k] for x in r)
        flagged = sum(1 for x in r if x['loaded'])
        unknown = sum(1 for x in r if x['loaded'] is None)
        load = '%d of %d' % (flagged, len(r)) if not unknown else 'unknown'
        lines.append('| %s | %s | %s | %s | %d | %.2f | %.2f | %.2f | %.1f | %.2f | %.2f | %.2f | %.3f | %d | %d | %s | %s |' % (key + (
                     len(r), med('p50'), med('p99'), med('worst1'), med('max'), low('p50'), low('p99'), low('worst1'), med('ratio50'),
                     med('over16.7'), sum(x['stalls'] for x in r), load, ok)))
    if energy:
        lines += ['', '## Energy against full_1 of the same run (linear light)', ''] + ['- ' + e for e in energy]
    if not groups:
        lines += ['', 'No valid timing runs.']
    if invalid:
        lines += ['', '## Invalid runs (excluded)', ''] + ['- ' + i for i in invalid]
    elapsed = os.path.join(a.root, 'matrix-elapsed.txt')
    if os.path.exists(elapsed):
        lines += ['', open(elapsed).read().strip()]
    text = '\n'.join(lines) + '\n'
    open(os.path.join(a.root, 'summary.md'), 'w').write(text)
    print(text)
    # Timing targets are reported, not gates. Missing/invalid evidence is a gate.
    return int(not groups or bool(invalid))


if __name__ == '__main__':
    sys.exit(main())
