"""Summary of the work counters of runs made with ALCUBIERRE_COUNTERS=1 (columns after gpu_flush2 of perf.csv).

usage: counter_summary.py <run folder> [<run folder> ...]
Per run: the RK4 steps of the mechanics (total, largest frame), the tide cells integrated and deferred (total, largest frame), the
catch-up time dropped, the lethal retries, the pipelines and shader programs created after the first frame and at the first frame
the lens drew (with the CPU time of that frame's lens draw), the cells every transit integrated and deferred, and the thread
cycles of the CPU sections (sum over the frames of the lens, and of the others). Work counters do not depend on how fast the
machine ran, so they are what a fix is checked with; the cycles move less with the load than the microsecond timers do.
"""
import csv
import os
import sys


def rows_of(path):
    with open(path, newline='') as handle:
        reader = csv.reader(handle)
        header = None
        rows = []
        for fields in reader:
            if not fields:
                continue
            if fields[0].startswith('#'):
                header = [fields[0].lstrip('# ').strip()] + [f.strip() for f in fields[1:]]
                continue
            if header and len(fields) == len(header):
                rows.append(dict(zip(header, fields)))
    return header, rows


def number(row, name):
    try:
        return float(row[name])
    except (KeyError, ValueError):
        return 0.0


def summarise(folder):
    tag = os.path.basename(folder.rstrip('/\\'))
    path = os.path.join(folder, 'perf.csv')
    if not os.path.exists(path):
        print('== %s: no perf.csv' % tag)
        return
    header, rows = rows_of(path)
    print('== ' + tag)
    if not rows or 'rk4_steps' not in header:
        print('  no counter columns (ALCUBIERRE_COUNTERS was not set) or no frames')
        return
    rk4 = [number(r, 'rk4_steps') for r in rows]
    cells = [number(r, 'tide_cells') for r in rows]
    deferred = [number(r, 'tide_deferred') for r in rows]
    print('  frames %d  rk4 steps total %d (largest frame %d)  tide cells integrated %d (largest frame %d) deferred %d (largest frame %d)'
          % (len(rows), sum(rk4), max(rk4), sum(cells), max(cells), sum(deferred), max(deferred)))
    print('  catch-up dropped %.4f s  lethal retries %d' % (sum(number(r, 'catchup_dropped_s') for r in rows),
                                                          sum(number(r, 'lethal_retries') for r in rows)))
    creations = [number(r, 'creations') for r in rows]
    lens_rows = [r for r in rows if number(r, 'lens_draws') > 0]
    first_lens = lens_rows[0] if lens_rows else None
    line = '  creations at the first frame %d, after it %d' % (creations[0], max(creations) - creations[0])
    if first_lens:
        before = number(first_lens, 'creations')
        line += ' (at the first lens frame %d; created in and after it %d; cpu_lens_draw of that frame %.1f ms)' % (
            before, max(creations) - before, number(first_lens, 'cpu_lens_draw') / 1000.0)
    print(line)
    per_transit = {}
    for r in rows:
        for part in filter(None, r.get('tide_transits', '').split('|')):
            try:
                ident, done, left = (int(x) for x in part.split(':'))
            except ValueError:
                continue
            entry = per_transit.setdefault(ident, {'frames': 0, 'cells': 0, 'deferred': 0, 'peak': 0, 'first': None, 'starved': 0})
            entry['frames'] += 1
            if done == 0 and left > 0:
                entry['starved'] += 1
            entry['cells'] += done
            entry['deferred'] += left
            entry['peak'] = max(entry['peak'], done)
            if entry['first'] is None:
                entry['first'] = number(r, 'mission_s')
    for ident in sorted(per_transit):
        e = per_transit[ident]
        print('  transit %d: %d frames with tide work from %.2f s, cells integrated %d (largest frame %d), deferred %d, frames with cells deferred and none integrated %d'
              % (ident, e['frames'], e['first'], e['cells'], e['peak'], e['deferred'], e['starved']))
    cycle_names = [n for n in header if n.startswith('cyc_')]
    if cycle_names:
        print('  thread cycles (millions) over the run: ' + ', '.join(
            '%s %.1f' % (n[4:], sum(number(r, n) for r in rows) / 1.0e6) for n in cycle_names))


if __name__ == '__main__':
    for folder in sys.argv[1:]:
        summarise(folder)
