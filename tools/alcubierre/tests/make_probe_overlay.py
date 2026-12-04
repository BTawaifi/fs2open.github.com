"""Builds a shader overlay (a directory with an effects/ folder, for run_case.ps1 -OverlayDir) from the engine's own lens shaders.

  make_probe_overlay.py OUT_DIR [--probe] [--emulate-floor none|consistent|mixed] [--layout HISTORY FINE]

--probe          the final lens pass of every pixel the field touches (or a block of the lens map that failed to serve) is written as a
                 flat colour that says how the pixel got its ray (read back by probe_count.py): green read from the map, magenta /
                 yellow / red / cyan traced in full because the sixteen map entries mixed touched with untouched / g or entry not
                 smooth / second difference too large / third difference too large, blue served as dark by the visibility floor
                 (--emulate-floor); a traced pixel is at half brightness where the largest g of its sixteen entries is below the
                 visibility floor, which is the g below which the spectrum of alcubierre-spectrum.sdr is black.
--emulate-floor  with --probe: the pixels the shipped rule would serve from the map without a trace: `consistent` the blocks whose sixteen
                 entries all agree on touched and whose largest g is below the floor, `mixed` also the blocks that mix touched with
                 untouched where every touched entry is below the floor.
--layout H F     rewrites the history size declared in effect-distort-f.sdr (an executable built before the history was extended to
                 10 s has 16 samples, 10 of them fine; its embedded alcubierre-lens.sdr and effect-distort-v.sdr already match). Only
                 effect-distort-f.sdr is written: an overlay of alcubierre-lens.sdr crashes an executable built from other sources.
"""
import argparse
import pathlib
import re
import sys

REPO = pathlib.Path(__file__).resolve().parents[3]
SRC = REPO / 'code' / 'def_files' / 'data' / 'effects'
FLOOR = '0.1'


def read(name):
    return (SRC / name).read_bytes().decode('utf-8').replace('\r\n', '\n')


def sub_once(text, old, new):
    if text.count(old) != 1:
        sys.exit('expected exactly one occurrence of: ' + old.strip()[:70])
    return text.replace(old, new)


def relayout(text, history):
    text = re.sub(r'warp_buf_c\[\d+\]', f'warp_buf_c[{history}]', text)
    return text


PROBE_GLOBALS = f'''// probe overlay: why a pixel was not served by the lens map
int alcMapReason = 0;
bool alcMapLow = false;
const float ALC_PROBE_FLOOR = {FLOOR};

'''

PROBE_COLOUR = '''vec4 alcProbeColour(bool fromMap, int reason, bool low)
{
	vec3 colour = vec3(0.0, 1.0, 0.0);
	if (reason == 5) {
		colour = vec3(0.0, 0.0, 1.0);
	} else if (!fromMap) {
		colour = reason == 1 ? vec3(1.0, 0.0, 1.0) : (reason == 2 ? vec3(1.0, 1.0, 0.0) : (reason == 3 ? vec3(1.0, 0.0, 0.0) : vec3(0.0, 1.0, 1.0)));
	}
	return vec4(colour * (low && !fromMap ? 0.5 : 1.0), 1.0);
}

'''

DARK = '''{
		alcMapReason = 5;
		trace.kind = 1;
		trace.g = 1.0e-6;
		trace.sky = viewDirection;
		trace.entry = 0.0;
		return true;
	}
'''


def probe(text, emulate):
    text = sub_once(text, 'bool alcReadLensMap(vec3 viewDirection,', PROBE_GLOBALS + 'bool alcReadLensMap(vec3 viewDirection,')
    top = '\tfloat gAll = 0.0;\n\tfor (int k = 0; k < 16; ++k) {\n\t\tgAll = max(gAll, abs(texel[k].w));\n\t}\n\talcMapLow = gAll < ALC_PROBE_FLOOR;\n'
    if emulate == 'mixed':
        top += '\tif (alcMapLow && gAll > 0.0) ' + DARK
    text = sub_once(text, '\tvec3 sky[16];\n\tbool touched = texel[5].w != 0.0;', top + '\tvec3 sky[16];\n\tbool touched = texel[5].w != 0.0;')
    text = sub_once(text, '\t\tif ((texel[k].w != 0.0) != touched) {\n\t\t\treturn false;',
                    '\t\tif ((texel[k].w != 0.0) != touched) {\n\t\t\talcMapReason = 1;\n\t\t\treturn false;')
    if emulate == 'consistent':
        text = sub_once(text, '\tif (!touched) {\n\t\ttrace.kind = 0;', '\tif (touched && alcMapLow) ' + DARK + '\tif (!touched) {\n\t\ttrace.kind = 0;')
    text = sub_once(text, '\tif (gSecond > 0.01 * gMax * max(1.0, warp_grid.w) || !entrySmooth) {\n\t\treturn false;',
                    '\tif (gSecond > 0.01 * gMax * max(1.0, warp_grid.w) || !entrySmooth) {\n\t\talcMapReason = 2;\n\t\treturn false;')
    text = sub_once(text, '\t\tif (second * pixelsPerRadian > 4.0 * warp_grid.w) {\n\t\t\treturn false;',
                    '\t\tif (second * pixelsPerRadian > 4.0 * warp_grid.w) {\n\t\t\talcMapReason = 3;\n\t\t\treturn false;')
    text = sub_once(text, '\t\tif (third * pixelsPerRadian > warp_grid.w) {\n\t\t\treturn false;',
                    '\t\tif (third * pixelsPerRadian > warp_grid.w) {\n\t\t\talcMapReason = 4;\n\t\t\treturn false;')
    text = sub_once(text, 'vec4 renderWarpBubble(vec2 screenUV, vec2 screenSize)', PROBE_COLOUR + 'vec4 renderWarpBubble(vec2 screenUV, vec2 screenSize)')
    text = sub_once(text, '\tif (!fromMap) {\n\t\ttrace = alcTrace(viewDirection, false);\n\t}\n\talcEntryDepth = trace.entry * viewDirection.z;\n',
                    '\tif (!fromMap) {\n\t\ttrace = alcTrace(viewDirection, false);\n\t}\n'
                    '\talcEntryDepth = trace.entry * viewDirection.z;\n'
                    '\tif (!fromMap || trace.kind != 0) {\n\t\treturn alcProbeColour(fromMap, alcMapReason, alcMapLow);\n\t}\n')
    return text


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--probe', action='store_true')
    ap.add_argument('--emulate-floor', choices=['none', 'consistent', 'mixed'], default='none')
    ap.add_argument('--layout', nargs=2, type=int)
    args = ap.parse_args()
    out = pathlib.Path(args.out) / 'effects'
    out.mkdir(parents=True, exist_ok=True)
    files = {}
    files['effect-distort-f.sdr'] = read('effect-distort-f.sdr')
    if args.probe:
        files['effect-distort-f.sdr'] = probe(files['effect-distort-f.sdr'], args.emulate_floor)
    if args.layout:
        for name in files:
            files[name] = relayout(files[name], args.layout[0])
    for name, text in files.items():
        (out / name).write_bytes(text.encode('utf-8'))
    print('wrote', ', '.join(sorted(files)), 'to', out)


main()
