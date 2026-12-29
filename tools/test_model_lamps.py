#!/usr/bin/env python3
"""P3040: the light of a map's lamps on a model.

plugins/hl2/vbsp_model_lamps.h (C) chooses the lamps and writes them for the shader, sys/model_lamps.h (GLSL) lights
with them. Checks that the copies of the shader text are equal, that the C header compiles as gnu89 without a warning,
known values of both, that both give the same light for random lamps, and that Strata's fill lights are loaded so that
the baked fill does not fade with distance.
"""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
header = root / 'plugins/hl2/vbsp_model_lamps.h'
shared = (root / 'engine/shaders/vulkan/sys/model_lamps.h').read_text()

for name in ('plugins/hl2/glsl/vmt/vertexlit.glsl', 'engine/shaders/glsl/ftesurf_raytrace.glsl'):
    text = (root / name).read_text()
    begin = text.index('\n', text.index('//model_lamps.h begin')) + 1
    assert text[begin:text.index('//model_lamps.h end\n')] == shared, f'{name}: not the text of sys/model_lamps.h'
assert '#include "sys/model_lamps.h"' in (root / 'engine/shaders/vulkan/vmt/vertexlit.glsl').read_text()

C = r'''
#include "vbsp_model_lamps.h"
int main(void) { return 0; }
'''

# The shader text as C++: just enough of GLSL's vectors for it.
CPP = r'''
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include "vbsp_model_lamps.h"

namespace glsl
{
struct vec3
{
	union { struct { float x, y, z; }; struct { float r, g, b; }; };
	vec3() {}
	explicit vec3(float s) : x(s), y(s), z(s) {}
	vec3(float a, float b, float c) : x(a), y(b), z(c) {}
	vec3 &operator+=(vec3 o) { x += o.x; y += o.y; z += o.z; return *this; }
	vec3 &operator/=(float s) { x /= s; y /= s; z /= s; return *this; }
};
struct vec4
{
	union { struct { float x, y, z, w; }; vec3 xyz, rgb; };
	vec4() {}
	vec4(const vec4 &o) : x(o.x), y(o.y), z(o.z), w(o.w) {}
};
static vec3 operator-(vec3 a, vec3 b) { return vec3(a.x-b.x, a.y-b.y, a.z-b.z); }
static vec3 operator-(vec3 a) { return vec3(-a.x, -a.y, -a.z); }
static vec3 operator*(vec3 a, vec3 b) { return vec3(a.x*b.x, a.y*b.y, a.z*b.z); }
static vec3 operator*(float s, vec3 a) { return vec3(a.x*s, a.y*s, a.z*s); }
static vec3 operator*(vec3 a, float s) { return s*a; }
static vec3 operator/(vec3 a, float s) { return vec3(a.x/s, a.y/s, a.z/s); }
static float max(float a, float b) { return a < b ? b : a; }
static float min(float a, float b) { return b < a ? b : a; }
static float abs(float a) { return fabsf(a); }
static float pow(float a, float b) { return powf(a, b); }
static float dot(vec3 a, vec3 b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
static float length(vec3 a) { return sqrtf(dot(a, a)); }
static vec3 max(vec3 a, vec3 b) { return vec3(max(a.x, b.x), max(a.y, b.y), max(a.z, b.z)); }
static vec3 clamp(vec3 v, float a, float b) { return vec3(min(max(v.x, a), b), min(max(v.y, a), b), min(max(v.z, a), b)); }
#include "model_lamps.h"
}
using glsl::vec3;
using glsl::vec4;

static int wrong;
static void near(const char *what, double got, double want, double within)
{
	if (!(fabs(got - want) <= within))
	{
		if (wrong++ < 20)
			printf("WRONG %s: %.9g, expected %.9g\n", what, got, want);
	}
}
static const double degree = 3.14159265358979323846 / 180;
static modellamp lamp(int kind)
{
	modellamp l;
	memset(&l, 0, sizeof(l));
	l.kind = kind;
	l.colour[0] = l.colour[1] = l.colour[2] = 1;
	l.facing[2] = -1;
	return l;
}
// the light of l at the origin, times 10000, looked at from `at` degrees beside its axis; the lamp is 100 units above
static double cone(double inner, double outer, double at, float power)
{
	modellamp l = lamp(MODELLAMP_CONE);
	float zero[3] = {0, 0, 0}, dir[3];
	l.falloff_square = 1;
	l.position[2] = 100;
	l.facing[0] = sin(at*degree);
	l.facing[2] = -cos(at*degree);
	l.cone_inner = cos(inner*degree);
	l.cone_outer = cos(outer*degree);
	l.cone_power = power;
	return ModelLamp_Share(&l, zero, dir) * 1e4;
}
static void known_values()
{
	float zero[3] = {0, 0, 0}, dir[3];
	modellamp l = lamp(MODELLAMP_POINT);
	l.position[0] = 100;
	l.falloff_square = 1;
	near("point lamp", ModelLamp_Share(&l, zero, dir), 1e-4, 1e-10);
	near("its direction", dir[0], 1, 1e-7);
	l.falloff_square = 0;
	near("no distance numbers: dark", ModelLamp_Share(&l, zero, dir), 0, 0);
	l.falloff_const = 1; l.falloff_linear = -1;
	near("a negative sum: dark", ModelLamp_Share(&l, zero, dir), 0, 0);

	const double full = cos(30*degree), dark = cos(45*degree), half = (cos(37.5*degree) - dark) / (full - dark);
	near("cone, inside", cone(30, 45, 10, 3), 1, 1e-6);
	near("cone, edge", cone(30, 45, 37.5, 1), half, 1e-4);
	near("cone, power 0 is 1", cone(30, 45, 37.5, 0), half, 1e-4);
	near("cone, power 2", cone(30, 45, 37.5, 2), half*half, 1e-4);
	near("cone, outside", cone(30, 45, 46, 1), 0, 0);

	l = lamp(MODELLAMP_SURFACE);
	l.position[2] = 100;
	near("glowing face", ModelLamp_Share(&l, zero, dir) * 1e4, 1, 1e-6);
	l.reach = 99.9f;
	near("beyond its reach", ModelLamp_Share(&l, zero, dir), 0, 0);
	l.reach = 0; l.facing[2] = 1;
	near("behind the face", ModelLamp_Share(&l, zero, dir), 0, 0);
	l = lamp(MODELLAMP_SUN);
	near("sun", ModelLamp_Share(&l, zero, dir), 1, 0);
	near("toward the sun", dir[2], 1, 0);

	// a leaf 30 units long with a lit sample at one end and a dark one at the other
	modelambient s[2];
	float maxs[3] = {30, 0, 0}, at[3] = {10, 0, 0}, sides[6][3];
	memset(s, 0, sizeof(s));
	s[0].sides[2][1] = 1;
	s[1].place[0] = 255;
	ModelLamp_BlendAmbient(zero, maxs, s, 2, at, sides);
	near("ambient between two samples", sides[2][1], 0.8, 1e-6);
	ModelLamp_BlendAmbient(zero, maxs, s, 2, zero, sides);
	near("ambient on a sample", sides[2][1], 1, 0);

	// five lamps of strength 1 5 3 3 2 for four places, then one as strong as the weakest that is kept
	modellampchoice kept;
	modellamppick left = {};
	modellamp m[6];
	const float strength[6] = {1, 5, 3, 3, 2, 2}, up[3] = {0, 0, 1};
	const int order[4] = {1, 2, 3, 4};
	memset(&kept, 0, sizeof(kept));
	for (int i = 0; i < 6; i++)
	{
		m[i] = lamp(MODELLAMP_POINT);
		m[i].colour[0] = strength[i]; m[i].colour[1] = m[i].colour[2] = 0;
		near("somebody is left over", ModelLamp_Offer(&kept, &m[i], up, 1, &left), i >= 4, 0);
		if (i == 4) near("the weakest goes", left.lamp - m, 0, 0);
		if (i == 5) near("of equals the later one goes", left.lamp - m, 5, 0);
	}
	for (int i = 0; i < 4; i++)
		near("place", kept.place[i].lamp - m, order[i], 0);
	memset(sides, 0, sizeof(sides));
	const float slant[3] = {0.6f, -0.8f, 0};
	ModelLamp_AddToSides(sides, m[1].colour, slant, 0.5f);
	near("the rest, +x", sides[0][0], 1.5, 1e-6);
	near("the rest, -y", sides[3][0], 2, 1e-6);
	near("the rest, +y", sides[2][0], 0, 0);

	for (float x : {0.0f, 0.001f, 0.01f, 0.18f, 1.0f, 4.0f})
		near("display curve", glsl::ModelLight_Display(vec3(x)).y, x <= 0.0031308 ? 12.92*x : 1.055*std::pow(x, 1/2.4) - 0.055, 2e-6);
}
static void both_sides_agree()
{
	std::mt19937 random(3040);
	auto number = [&]{ return ((int)(random()%2001) - 1000) / 7.0f; };
	double worst = 0;
	int lamps = 0;
	for (int k = 0; k < 1000000; k++)
	{
		modellamp l = lamp(random()%4);
		float point[3], dir[3], packed[16], longest = 0;
		vec4 v[4];
		for (int j = 0; j < 3; j++)
		{
			l.position[j] = number();
			l.colour[j] = random()%1000;
			l.facing[j] = number();
			point[j] = number();
			longest += l.facing[j]*l.facing[j];
		}
		if (!(longest > 0))
			continue;
		for (float &f : l.facing) f /= sqrtf(longest);
		l.cone_inner = ((int)(random()%200) - 100) / 100.0f;
		l.cone_outer = ((int)(random()%200) - 100) / 100.0f;
		l.cone_power = random()%5;
		l.falloff_const = random()%3;
		l.falloff_linear = random()%3;
		l.falloff_square = 1;
		const float share = ModelLamp_Share(&l, point, dir);
		ModelLamp_Pack(&l, packed);
		for (int j = 0; j < 4; j++)
		{
			v[j].x = packed[4*j]; v[j].y = packed[4*j+1]; v[j].z = packed[4*j+2]; v[j].w = packed[4*j+3];
		}
		const float reach = glsl::ModelLight_Reach(v[0], v[1], v[2], v[3], vec3(point[0], point[1], point[2]));
		worst = fmax(worst, fabs(reach - share) / (fabs(share) + 1e-7));
		lamps++;
	}
	near("largest difference between C and shader", worst, 0, 2e-3);
	for (int k = 0; k < 200000; k++)
	{
		float sides[6][3], n[3] = {number(), number(), k%7 ? number() : 0}, got[3];
		const float len = sqrtf(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]);
		vec3 s[6];
		if (!(len > 0.01f))
			continue;
		for (float &f : n) f /= len;
		for (int i = 0; i < 6; i++)
		{
			for (float &f : sides[i]) f = fabsf(number()) / 100;
			s[i] = vec3(sides[i][0], sides[i][1], sides[i][2]);
		}
		ModelLamp_AmbientAlong(sides, n, got);
		const vec3 want = glsl::ModelLight_Ambient(s[0], s[1], s[2], s[3], s[4], s[5], vec3(n[0], n[1], n[2]));
		near("ambient light, C against shader", fabsf(want.x-got[0]) + fabsf(want.y-got[1]) + fabsf(want.z-got[2]), 0, 1e-5);
	}
	printf("%i lamps, C and shader at most %.2g apart\n", lamps, worst);
}
int main()
{
	known_values();
	both_sides_agree();
	return wrong != 0;
}
'''

GLSL = '''
void main()
{
	vec4 v = vec4(0.5);
	vec3 n = vec3(0.0, 0.0, 1.0);
	%s = vec4(ModelLight_Display(ModelLight_Ambient(n, n, n, n, n, n, n) + ModelLight_Lamp(v, v, v, v, n, n, true) +
		vec3(ModelLight_Reach(v, v, v, v, n) * ModelLight_Facing(v, v, v, n, n, false))), 1.0);
}
'''

# Strata's fill lights as mod_vbsp.c loads them for its own baking, with the text of the loader itself.
source = (root / 'plugins/hl2/mod_vbsp.c').read_text()
def part(first, last):
    start = source.index(first)
    return source[start:source.index(last, start) + len(last)]
FILL = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vbsp_model_lamps.h"
typedef int qboolean;
typedef unsigned char qbyte;
typedef float vec3_t[3];
enum { false, true };
#define LittleLong(x) (x)
#define LittleFloat(x) (x)
#define VectorScale(a, s, o) ((o)[0] = (a)[0]*(s), (o)[1] = (a)[1]*(s), (o)[2] = (a)[2]*(s))
#define Con_Printf(...) ((void)0)
typedef struct { float value; } cvar_t;
typedef struct { int fileofs, filelen, version; } vlump_t;
typedef struct { struct modellamp *strfill; size_t numstrfill; qboolean strinpass, strbake; } vbspinfo_t;
typedef struct { void *meshinfo; int memgroup; const char *name; } model_t;
static cvar_t scale = {0.5f}, *hl2_lt_strata_fill = &scale;
static float inpass;
static float GetFloat(const char *name) { (void)name; return inpass; }
static void *GMalloc(int *group, size_t size) { (void)group; return calloc(1, size); }
static struct { float (*GetFloat)(const char *); } cvarfuncs_ = {GetFloat}, *cvarfuncs = &cvarfuncs_;
static struct { void *(*GMalloc)(int *, size_t); } plugfuncs_ = {GMalloc}, *plugfuncs = &plugfuncs_;
''' + part('typedef struct\n{\t//All members are 4 bytes', '} vlightrec_t;\n') + part('typedef struct\n{\n\tfloat\tposition[3];\n\tfloat\tcolour[3];\n\tfloat\tfacing[3];\n\tfloat\tshadow_shift[3];', '} vlightrec21_t;\n') + \
    part('static void VBSP_WorldLight21 (', '\n}\n') + part('static void VBSP_LoadStrataFill(', '\n}\n') + \
    part('static qboolean VBSP_StrataFillAt(', '\n}\n') + r'''
static int wrong;
static void light(const vbspinfo_t *v, int lamp, float x, float y, float z, float want, const char *what)
{
	vec3_t point = {x, y, z}, colour = {0, 0, 0}, dir;
	const qboolean lit = VBSP_StrataFillAt(&v->strfill[lamp], point, colour, dir);
	if (lit != (want > 0) || fabsf(colour[0] - want) > 1e-5f*want || fabsf(colour[1] - 2*want) > 2e-5f*want)
		printf("FAIL %s: %g, not %g\n", what, colour[0], want), wrong++;
}
int main(void)
{
	vlightrec21_t rec[4];
	vbspinfo_t v = {0};
	model_t mod = {&v, 0, "test"};
	vlump_t lump = {0, sizeof(rec), 2};
	memset(rec, 0, sizeof(rec));
	for (int i = 0; i < 4; i++)
	{	//colour 3 6 9, half of it by the scale; the constant 0.02
		VectorScale(((vec3_t){1, 2, 3}), 3, rec[i].colour);
		rec[i].facing[2] = -1;
		rec[i].kind = MODELLAMP_POINT | 2<<8;
		rec[i].falloff_const = 0.02f;
		rec[i].falloff_linear = 1e-3f;
		rec[i].falloff_square = 1e-6f;
		rec[i].reach = 100;		//never read for the fill
		rec[i].cone_power = 5;	//nor this
	}
	rec[1].kind |= 1<<16;		//a static light: not the fill's
	rec[2].kind = MODELLAMP_CONE | 2<<8;
	rec[2].cone_inner = rec[2].cone_outer = 0.5f;	//no width: a hard edge at 60 degrees
	rec[3].kind = MODELLAMP_CONE | 2<<8;
	rec[3].cone_inner = 1;		//a width: soft from the axis to 90 degrees
	VBSP_LoadStrataFill(&mod, (qbyte*)rec, &lump);
	if (v.numstrfill != 3 || !v.strbake)
		return puts("FAIL: the wrong lamps were taken as fill"), 1;
	light(&v, 0, 0, 0, -10, 75, "fill lamp, near");
	light(&v, 0, 0, 30000, 0, 75, "fill lamp, far: it does not fade");
	light(&v, 1, 0, 0, -10, 75, "cone without a width, on the axis");
	light(&v, 1, 1700, 0, -1000, 75, "the same just inside the edge");
	light(&v, 1, 1760, 0, -1000, 0, "the same just outside");
	light(&v, 2, 0, 0, -50, 75, "cone with a width, on the axis");
	light(&v, 2, 3000, 0, -4000, 60, "the same at 4/5 of the way");
	inpass = 1;
	VBSP_LoadStrataFill(&mod, (qbyte*)rec, &lump);
	if (v.strbake)
		puts("FAIL: baked although the renderer draws the fill"), wrong++;
	return wrong != 0;
}
'''

with tempfile.TemporaryDirectory() as temporary:
    work = Path(temporary)
    (work / 'lamps.c').write_text(C)
    (work / 'lamps.cpp').write_text(CPP)
    include = ['-I', str(header.parent), '-I', str(root / 'engine/shaders/vulkan/sys')]
    compilers = [shlex.split(os.environ.get('CC', 'gcc'))]
    if shutil.which('x86_64-w64-mingw32-gcc'):
        compilers.append(['x86_64-w64-mingw32-gcc'])
    for cc in compilers:
        subprocess.run([*cc, '-std=gnu89', '-O2', '-Wall', '-Wextra', '-Wdeclaration-after-statement', '-Werror', *include,
                        '-c', str(work / 'lamps.c'), '-o', str(work / 'lamps.o')], check=True)
    subprocess.run([*shlex.split(os.environ.get('CXX', 'g++')), '-std=c++17', '-O2', '-Wall', '-Wno-unused-function', '-Werror', *include,
                    str(work / 'lamps.cpp'), '-o', str(work / 'lamps')], check=True)
    subprocess.run([str(work / 'lamps')], check=True)
    (work / 'fill.c').write_text(FILL)
    subprocess.run([*compilers[0], '-std=gnu99', '-O2', '-Wall', '-Werror', *include, str(work / 'fill.c'), '-lm', '-o', str(work / 'fill')], check=True)
    subprocess.run([str(work / 'fill')], check=True)
    versions = 0
    if shutil.which('glslangValidator'):
        for version in ('110', '120', '150', '330', '460', '100', '300 es'):
            es = version in ('100', '300 es')
            modern = version in ('150', '330', '460', '300 es')
            out = 'colour' if modern else 'gl_FragColor'
            text = f'#version {version}\n' + ('precision mediump float;\n' if es else '') + ('out vec4 colour;\n' if modern else '')
            (work / 'lamps.frag').write_text(text + shared + GLSL % out)
            subprocess.run(['glslangValidator', str(work / 'lamps.frag')], check=True, stdout=subprocess.DEVNULL)
            versions += 1
print(f'PASS: two copies of the shader text, {len(compilers)} C compiler(s), known values, C against shader, the baked fill, {versions} GLSL versions')
