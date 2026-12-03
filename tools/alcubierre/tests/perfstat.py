"""Frame-interval and GPU statistics of one or more perf.csv files written by ALCUBIERRE_PERF_FILE.

usage: perfstat.py [--from S] [--to S] [--lens] file.csv [file.csv ...]
  --from/--to  mission-time window in seconds (default: mission_s > 1.0 to the end)
  --lens       only frames in which the lens drew (lens_draws > 0)
Prints one line per file: n, interval p50/p99/worst-1% mean/max, frames over 16.7 and 33.4 ms, gpu_lens p50/p99, the share of the
GPU frame the lens takes (gpu_lens / gpu_frame, p50/p99), share of half-resolution frames.
"""
import argparse
import statistics


def load(path):
    names = None
    rows = []
    for line in open(path):
        if line.startswith('#'):
            names = line[1:].strip().split(',')
            continue
        if not line.strip():
            continue
        fields = line.strip().split(',')
        if names and len(fields) != len(names):
            continue  # a line cut short by the end of the run
        try:
            rows.append([number(x) for x in fields])
        except ValueError:
            pass
    return names, rows


def number(text):
    """A column as a float; the per-transit counter column of ALCUBIERRE_COUNTERS (id:integrated:deferred|...) is text and reads as 0."""
    try:
        return float(text)
    except ValueError:
        if ':' in text or text == '':
            return 0.0
        raise


def pct(values, q):
    if not values:
        return 0.0
    v = sorted(values)
    return v[min(len(v) - 1, int(len(v) * q))]


def stats(path, t0, t1, lens_only):
    names, rows = load(path)
    col = {n.strip(): i for i, n in enumerate(names)}
    sel = [r for r in rows if t0 <= r[col['mission_s']] <= t1 and (not lens_only or r[col['lens_draws']] > 0)]
    iv = [r[col['interval_us']] / 1000.0 for r in sel]
    if not iv:
        return None
    worst = sorted(iv, reverse=True)[:max(1, len(iv) // 100)]
    gl = [r[col['gpu_lens']] / 1000.0 for r in sel if r[col['gpu_lens']] > 0]
    half = [r[col['lens_half']] for r in sel if r[col['lens_draws']] > 0]
    ratio = [r[col['gpu_lens']] / r[col['gpu_frame']] for r in sel if r[col['gpu_lens']] > 0 and r[col['gpu_frame']] > 0]
    return {
        'n': len(iv), 'p50': pct(iv, 0.5), 'p99': pct(iv, 0.99), 'worst1': statistics.mean(worst), 'max': max(iv),
        'over16.7': sum(1 for x in iv if x > 16.7), 'over33': sum(1 for x in iv if x > 33.4),
        'gl50': pct(gl, 0.5), 'gl99': pct(gl, 0.99), 'half': (sum(half) / len(half)) if half else 0.0,
        # the share of the GPU frame the lens takes: unlike either time alone it does not move with the clock or the load of the GPU
        'ratio50': pct(ratio, 0.5), 'ratio99': pct(ratio, 0.99),
    }


def format_stats(s):
    if s is None:
        return 'no frames'
    return ('n %d iv p50 %.2f p99 %.2f worst1%% %.2f max %.2f >16.7 %d >33 %d | gpu_lens p50 %.2f p99 %.2f | lens/frame p50 %.3f p99 %.3f | half %.2f'
            % (s['n'], s['p50'], s['p99'], s['worst1'], s['max'], s['over16.7'], s['over33'], s['gl50'], s['gl99'], s['ratio50'], s['ratio99'], s['half']))


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('--from', dest='t0', type=float, default=1.0)
    ap.add_argument('--to', dest='t1', type=float, default=1e9)
    ap.add_argument('--lens', action='store_true')
    ap.add_argument('files', nargs='+')
    a = ap.parse_args()
    for f in a.files:
        print(f, format_stats(stats(f, a.t0, a.t1, a.lens)))
