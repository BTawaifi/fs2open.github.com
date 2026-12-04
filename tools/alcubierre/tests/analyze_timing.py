"""Median over repeated runs of the frame statistics of the timing runs (run_case tags t-<case>-<lens>-<api>[-old]-r<n>).

usage: analyze_timing.py DIR [--from S]
DIR holds one folder per run, each with perf.csv. Prints one line per (case, lens, api, exe) with the median over its runs
of interval p50, p99, worst-1% mean and max (ms), the frames over 16.7 ms, and the single worst run's worst-1% mean.
"""
import argparse
import os
import re
import statistics
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from perfstat import stats  # noqa: E402

NAME = re.compile(r'^t-(?P<case>[a-z0-9]+)-(?P<lens>[a-z]+)-(?P<api>opengl|vulkan)(?P<old>-old)?-r(?P<rep>\d+)$')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dir')
    ap.add_argument('--from', dest='t0', type=float, default=1.0)
    a = ap.parse_args()
    groups = {}
    for name in sorted(os.listdir(a.dir)):
        m = NAME.match(name)
        csv = os.path.join(a.dir, name, 'perf.csv')
        if not m or not os.path.exists(csv):
            continue
        s = stats(csv, a.t0, 1e9, False)
        if s is None:
            continue
        key = (m['case'], m['api'], 'before' if m['old'] else 'new', m['lens'])
        groups.setdefault(key, []).append(s)
    print('case api exe lens | runs | median of p50 p99 worst1% max (ms) | >16.7 ms (median count) | worst run worst1%')
    for key in sorted(groups):
        runs = groups[key]
        med = lambda k: statistics.median(r[k] for r in runs)
        print('%s %s %s %s | %d | %.2f %.2f %.2f %.1f | %d | %.2f' % (key + (len(runs), med('p50'), med('p99'), med('worst1'), med('max'),
              med('over16.7'), max(r['worst1'] for r in runs))))


if __name__ == '__main__':
    main()
