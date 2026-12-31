#!/usr/bin/env python3
"""P3044: the shared material functions of sys/surf_surfaces.h, surf_layers.h and surf_water.h.

Checks that the OpenGL shaders carry the same text, that the ray tracer's text can stand in front of any material's
(gl_shader.c joins them), known values of the functions, and, with glslangValidator installed, that the three files compile.
"""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
tool = root / 'tools/surf_shader_text.py'
print(subprocess.run([sys.executable, '-B', tool, '--check'], check=True, capture_output=True, text=True).stdout.strip())

# Every item of a copy stands behind its own guard.
for path in [*(root / 'plugins/hl2/glsl/vmt').glob('*.glsl'), root / 'engine/shaders/glsl/ftesurf_raytrace.glsl']:
    for block in re.findall(r'//surf text begin[^\n]*\n(.*?)//surf text end', path.read_text(), re.S):
        depth = 0
        for line in block.split('\n'):
            depth += line.startswith('#if')
            depth -= line.startswith('#endif')
            assert depth or not re.match(r'(const|float|vec[234]|void|mat3) ', line), f'{path.name}: no guard: {line}'

shared = {n: (root / f'engine/shaders/vulkan/sys/surf_{n}.h').read_text() for n in ('surfaces', 'layers', 'water')}


def item(name, file):
    text = shared[file]
    start = re.search(rf'^(?:const )?\w+ {name}\b', text, re.M).start()
    return text[start:text.index(';' if text[start:].startswith('const') else '\n}', start) + 2] + '\n'


# The functions that read no picture, as C++: just enough of GLSL's vectors for them.
CPP = r'''
#include <cmath>
#include <cstdio>
#include <initializer_list>
namespace glsl
{
struct vec2 { float x, y; vec2() {} vec2(float a, float b) : x(a), y(b) {} };
struct vec3 { float x, y, z; vec3() {} explicit vec3(float s) : x(s), y(s), z(s) {} vec3(float a, float b, float c) : x(a), y(b), z(c) {} };
struct mat3 { vec3 c[3]; mat3(vec3 a, vec3 b, vec3 d) : c{a, b, d} {} };
#define OP(o) \
static vec3 operator o(vec3 a, vec3 b) { return vec3(a.x o b.x, a.y o b.y, a.z o b.z); } \
static vec3 operator o(vec3 a, float s) { return vec3(a.x o s, a.y o s, a.z o s); } \
static vec2 operator o(vec2 a, vec2 b) { return vec2(a.x o b.x, a.y o b.y); } \
static vec2 operator o(vec2 a, float s) { return vec2(a.x o s, a.y o s); }
OP(+) OP(-) OP(*)
static vec2 operator*(float s, vec2 a) { return a*s; }
static float min(float a, float b) { return b < a ? b : a; }
static float max(float a, float b) { return a < b ? b : a; }
static float clamp(float v, float a, float b) { return min(max(v, a), b); }
static float abs(double v) { return fabs(v); }
static float fract(float v) { return v - floorf(v); }
static vec2 fract(vec2 v) { return vec2(fract(v.x), fract(v.y)); }
static float mod(float a, float b) { return a - b*floorf(a/b); }
static float step(float edge, float v) { return v < edge ? 0 : 1; }
static float mix(float a, float b, float t) { return a + (b - a)*t; }
static float inversesqrt(float v) { return 1/sqrtf(v); }
static float dot(vec3 a, vec3 b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
static vec3 clamp(vec3 v, float a, float b) { return vec3(clamp(v.x, a, b), clamp(v.y, a, b), clamp(v.z, a, b)); }
static vec3 mix(vec3 a, vec3 b, float t) { return a + (b - a)*t; }
static vec3 operator*(vec3 v, const mat3 &m) { return vec3(dot(v, m.c[0]), dot(v, m.c[1]), dot(v, m.c[2])); }
static vec3 operator*(const mat3 &m, vec3 v) { return m.c[0]*v.x + m.c[1]*v.y + m.c[2]*v.z; }
FUNCTIONS
}
using namespace glsl;
static int wrong;
static void near(const char *what, double got, double want, double within = 1e-4)
{
	if (!(fabs(got - want) <= within))
		printf("WRONG %s: %.9g, expected %.9g\n", what, got, want), wrong++;
}
int main()
{
	// water: clear at the shore, full at $fogend, level there; without a distance no fog and full strength
	near("murk at the shore", surf_water_murk(0, 100), 0); near("murk at the end", surf_water_murk(100, 100), 1);
	near("murk past the end", surf_water_murk(900, 100), 1); near("no murk", surf_water_murk(50, 0), 0);
	near("shore", surf_water_shore(0, 100), 0); near("away from the shore", surf_water_shore(50, 100), 1); near("no shore", surf_water_shore(0, 0), 1);
	near("bend at the shore", surf_water_bend(0, 100), 0); near("bend half way", surf_water_bend(50, 100), 0.5); near("bend, not set", surf_water_bend(5, 0), 1);
	for (float d = 0, last = -1; d < 120; d += 1)
	{
		float m = surf_water_murk(d, 100);
		if (m < last)
			near("murk falls", m, last);
		last = m;
	}
	near("mirror from above", surf_water_mirror(vec3(0, 0, 1), vec3(0, 0, 1)), 0.02, 1e-3); near("mirror at the edge", surf_water_mirror(vec3(1, 0, 0), vec3(0, 0, 1)), 1);

	// reflections: nothing set changes nothing; contrast squares; saturation 0 is grey; tint comes before contrast
	vec3 c = surf_cube_colour(vec3(.2f, .4f, .6f), vec3(1), 0, 1);
	near("plain red", c.x, .2); near("plain green", c.y, .4); near("plain blue", c.z, .6);
	c = surf_cube_colour(vec3(.5f), vec3(.5f), 1, 1); near("tint, then contrast", c.x, .0625);
	c = surf_cube_colour(vec3(.2f, .4f, .6f), vec3(1), 0, 0); near("grey", c.x, c.z); near("grey is between", c.x > .2 && c.x < .6, 1);

	// two layers: half way at the green value, all of one layer outside the soft zone
	near("edge", surf_layer_edge(.5f, vec2(.2f, .5f)), .5); near("below", surf_layer_edge(.2f, vec2(.2f, .5f)), 0); near("above", surf_layer_edge(.8f, vec2(.2f, .5f)), 1);
	near("hard edge below", surf_layer_edge(.49f, vec2(0, .5f)), 0); near("hard edge above", surf_layer_edge(.51f, vec2(0, .5f)), 1);

	// bumped light: a flat wall shares evenly, so it leaves the lightmap alone whatever is stored
	vec3 p = surf_three_parts(vec3(0, 0, 1));
	near("flat 1", p.x, 1/3.); near("flat 2", p.y, 1/3.); near("flat 3", p.z, 1/3.);
	near("flat wall", surf_three_light(p, vec3(.9f, .1f, .2f), true), 1); near("nothing stored", surf_three_light(p, vec3(0), true), 1);
	near("lit from its side", surf_three_light(surf_three_parts(surfl_DIRS.c[0]), vec3(1, 0, 0), true), 3);
	vec3 n = surf_three_normal(vec3(1)); near("even parts look out", n.z, 1); near("no parts look out", surf_three_normal(vec3(0)).z, 1);

	// flowing water: a copy starts anew only where it is not seen, both move the same way
	for (float beat : {0.f, .5f, 7.f, 63.5f, 64.f})
	{
		vec2 a, b, a2, b2; float s, s2, e = 1/1024.f;
		surf_stream_places(vec2(.3f, .4f), vec2(.1f, 0), beat + 64 - e, a, b, s);
		surf_stream_places(vec2(.3f, .4f), vec2(.1f, 0), beat + 64 + e, a2, b2, s2);
		near("share", s, s2, 3*e);
		if (fract(beat) == 0)
			near("a hidden", s, 1, 3*e), near("b goes on", b2.x - b.x, .1f*2*e);
		else
			near("b hidden", s, 0, 3*e), near("a goes on", a2.x - a.x, .1f*2*e);
	}
	// ripples: a move by 1 is one whole picture
	vec2 broad, middle, broad2, middle2;
	surf_ripple_places(vec2(3, 5), vec2(0, 0), vec2(0, 0), broad, middle); surf_ripple_places(vec2(3, 5), vec2(1, 0), vec2(0, 1), broad2, middle2);
	near("broad moves", broad.x - broad2.x, 1); near("middle moves", middle.y - middle2.y, 1);
	printf("%d wrong values\n", wrong);
	return wrong != 0;
}
'''
names = [('SURF_HUGE', 'surfaces'), ('SURF_TINY', 'surfaces'), ('SURF_MOST', 'surfaces'), ('SURF_LUMA', 'surfaces'), ('SURF_SHORE_PART', 'surfaces'),
         ('SURF_WATER_F0', 'surfaces'), ('surf_water_murk', 'surfaces'), ('surf_water_shore', 'surfaces'), ('surf_water_mirror', 'surfaces'),
         ('surf_cube_colour', 'surfaces'), ('surfl_BIG', 'layers'), ('surfl_TINY', 'layers'), ('surfl_STEP', 'layers'), ('surfl_DIRS', 'layers'),
         ('surfl_sum', 'layers'), ('surf_layer_edge', 'layers'), ('surf_three_parts', 'layers'), ('surf_three_normal', 'layers'), ('surf_three_light', 'layers'),
         ('surfw_broad_turn', 'water'), ('surfw_middle_turn', 'water'), ('surfw_lives', 'water'), ('surfw_part_step', 'water'), ('surfw_least_way', 'water'),
         ('surfw_turn', 'water'), ('surf_ripple_places', 'water'), ('surfw_new_part', 'water'), ('surf_stream_places', 'water'), ('surf_water_bend', 'water')]
functions = ''.join(item(*n) for n in names[:6]) + item('surf_ramp', 'surfaces') + ''.join(item(*n) for n in names[6:])
functions = re.sub(r'out (vec2|float) (\w+)', r'\1 &\2', functions)
with tempfile.TemporaryDirectory() as folder:
    folder = Path(folder)
    (folder / 'test.cpp').write_text(CPP.replace('FUNCTIONS', functions))
    subprocess.run([*shlex.split(os.environ.get('CXX', 'g++')), '-std=c++17', '-O1', '-Wall', '-Wno-unused-function', '-Werror', '-o', folder / 'test',
                    folder / 'test.cpp'], check=True)
    subprocess.run([folder / 'test'], check=True)
    if shutil.which('glslangValidator'):
        (folder / 'all.frag').write_text('#version 450\n' + ''.join(shared.values()) + 'layout(location=0) out vec4 c;\nvoid main() { c = vec4(surf_ramp(0.5, 0.0, 1.0)); }\n')
        subprocess.run(['glslangValidator', '-V', '-o', folder / 'all.spv', folder / 'all.frag'], check=True, stdout=subprocess.DEVNULL)
        print('the three files compile')
print('PASS')
