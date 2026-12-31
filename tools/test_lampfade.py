#!/usr/bin/env python3
"""P3047: how bright a map's lamp is at a distance (engine/gl/gl_lampfade.h).

Compiles the header by itself (gnu89, no warning, with undefined behaviour checked) and compares its curves with
lampfade_cases.tsv: distances of lamps in real maps, ordinary ones, tiny and huge ones, and the limits between them.
"""
import math
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
header = root / 'engine/gl/gl_lampfade.h'
cases = [line.split('\t') for line in (root / 'tools/lampfade_cases.tsv').read_text().splitlines() if line and line[0] != '#']

PROGRAM = r'''
#include <stdio.h>
#include "gl_lampfade.h"
int main (void)
{
	float half, zero, radius, curve[3];
	while (scanf("%f %f %f", &half, &zero, &radius) == 3)
	{
		curve[0] = curve[1] = curve[2] = -1;
		LampFade_Curve(half, zero, radius, curve);
		printf("%.9g %.9g %.9g\n", curve[0], curve[1], curve[2]);
	}
	return 0;
}
'''


def at(curve, distance):
    return curve[0] + distance * (curve[1] + distance * curve[2])


def lowest(curve, radius):
    points = [0, radius]
    if curve[2] > 0 and 0 < -curve[1] / (2 * curve[2]) < radius:
        points.append(-curve[1] / (2 * curve[2]))
    return min(at(curve, d) for d in points)


with tempfile.TemporaryDirectory() as temporary:
    work = Path(temporary)
    (work / 'lampfade.c').write_text(PROGRAM)
    options = ['-std=gnu89', '-O2', '-Wall', '-Wextra', '-Werror', '-I', str(header.parent), str(work / 'lampfade.c')]
    subprocess.run([*shlex.split(os.environ.get('CC', 'gcc')), *options, '-fsanitize=undefined', '-lm', '-o', str(work / 'lampfade')], check=True)
    windows = shutil.which('x86_64-w64-mingw32-gcc')
    if windows:
        subprocess.run([windows, *options, '-c', '-o', str(work / 'lampfade.obj')], check=True)
    run = subprocess.run([str(work / 'lampfade')], input='\n'.join(' '.join(c[1:4]) for c in cases), capture_output=True, text=True, check=True)
assert not run.stderr, run.stderr
answers = [[float(x) for x in line.split()] for line in run.stdout.splitlines()]
assert len(answers) == len(cases) > 300

worst = 0
for (kind, *numbers), got in zip(cases, answers):
    half, zero, radius, *want = map(float, numbers)
    what = f'{kind} {half:g} {zero:g} {radius:g}: {got}, not {want}'
    assert all(map(math.isfinite, got)), what
    if not any(got):
        assert kind != 'curve', what
        continue
    assert kind != 'none' and lowest(got, radius) > 0, what
    if kind == 'curve':
        off = max(abs(at(got, d) / at(want, d) - 1) for d in [radius * i / 256 for i in range(257)] + [half, 1])
        assert off <= 1e-4, what
        assert abs(at(got, half) - 2) < 1e-4, f'{half:g} {zero:g}: not half as bright at the 50% distance'
        worst = max(worst, off)
print(f'PASS: {len(cases)} lamps, at most {100 * worst:.4f} % from the wanted curve' + (', compiles for Windows' if windows else ''))
