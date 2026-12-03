"""Summary of the static metric buffer runs (cases j1 to j4 and jg): one table, no raw logs.

usage: buffer_summary.py <run folder> [<run folder> ...]
Each folder is a run_case output (trace.txt = the diagnostic trace, which carries the buffer lines; perf.csv; test-log.txt). Prints, per run, the
"Alcubierre buffer:" crossing lines (peak strain, damage, s, demand, capacity, shove), the brace / overload / end events,
and for a timing run the frame interval and lens GPU numbers of perfstat.py.
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import perfstat  # noqa: E402


def lines_of(path, prefix):
    out = []
    try:
        for line in open(path, errors='replace'):
            if prefix in line:
                out.append(line[line.index(prefix):].strip())
    except OSError:
        pass
    return out


def field(line, name):
    m = re.search(r'\b' + name + r'=([-\w.]+)', line)
    return m.group(1) if m else '?'


def summarise(folder):
    tag = os.path.basename(folder.rstrip('/\\'))
    print('== ' + tag)
    log = os.path.join(folder, 'trace.txt')
    for line in lines_of(log, 'Alcubierre buffer:'):
        if 'crossing end' in line:
            print('  crossing %-14s transit %-3s braced %s  strain %-9s damage %-8s (frac %-8s) s_min %-6s demand %-9s capacity %-8s shove %s'
                  % (field(line, 'ship'), field(line, 'transit'), field(line, 'braced'), field(line, 'peak_strain'),
                     field(line, 'hull_damage'), field(line, 'damage_fraction'), field(line, 's_min'), field(line, 'demand'),
                     field(line, 'capacity'), field(line, 'shove')))
            if 'tide_reached=' in line:
                print('    tide time reached %s integrated %s dropped %s owed %s error %s  orbital %s at anchors %s  deferred cells %s'
                      % (field(line, 'tide_reached'), field(line, 'tide_integrated'), field(line, 'tide_dropped'), field(line, 'tide_owed'),
                         field(line, 'tide_error'), field(line, 'orbital'), field(line, 'orbital_at_anchors'), field(line, 'deferred_cells')))
        else:
            print('  ' + line.replace('Alcubierre buffer: ', ''))
    perf = os.path.join(folder, 'perf.csv')
    if os.path.exists(perf) and os.path.basename(folder).startswith(('jg', 'g2', 'timing')):
        try:
            print('  timing: ' + perfstat.format_stats(perfstat.stats(perf, 1.0, 1e9, False)))
        except TypeError:
            print('  timing: perf.csv unreadable (run invalid)')
    tlog = os.path.join(folder, 'test-log.txt')
    for line in lines_of(tlog, 'def pos')[-2:]:
        print('  last ' + line)


if __name__ == '__main__':
    for f in sys.argv[1:]:
        summarise(f)
