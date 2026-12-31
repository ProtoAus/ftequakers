#!/usr/bin/env python3
"""test_grass.py: Patch 3049, where the corners of a map's detail sprites are.
Compiles VBSP_DetailObject as it stands in plugins/hl2/mod_vbsp.c, with mod_vbsp_grass.h, and compares every corner with grass_cases.tsv
(290 cases, worked out before the change). Needs gcc; compiles for Windows too when MinGW is there. Usage: python3 tools/test_grass.py"""
import os, re, shutil, subprocess, sys, tempfile
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PRE = r'''#include <stdio.h>
#include <string.h>
#include <math.h>
typedef unsigned char qbyte; typedef float vec3_t[3], vec2_t[2], vecV_t[4]; typedef qbyte byte_vec4_t[4]; typedef unsigned int index_t; typedef int qboolean;
#define VectorCopy(a,b) ((b)[0]=(a)[0],(b)[1]=(a)[1],(b)[2]=(a)[2])
#define VectorSet(a,x,y,z) ((a)[0]=(x),(a)[1]=(y),(a)[2]=(z))
#define VectorClear(a) VectorSet(a,0,0,0)
#define Vector2Copy(a,b) ((b)[0]=(a)[0],(b)[1]=(a)[1])
#define bound(a,b,c) ((b)<(a)?(a):(b)>(c)?(c):(b))
static void AddPointToBounds(const float *v, float *lo, float *hi) { int i; for (i = 0; i < 3; i++) { if (v[i] < lo[i]) lo[i] = v[i]; if (v[i] > hi[i]) hi[i] = v[i]; } }
static const float *dirs[3];
static void Angles(const vec3_t a, vec3_t f, vec3_t r, vec3_t u) { (void)a; memcpy(f, dirs[0], 12); memcpy(r, dirs[1], 12); memcpy(u, dirs[2], 12); }
static struct { void (*AngleVectors)(const vec3_t, vec3_t, vec3_t, vec3_t); } mf = {Angles}, *modfuncs = &mf;
'''
MAIN = r'''
static const struct { int kind, turn, plain, spread, lean, flipped; float place[3], dir[3][3], rect[8]; } C[] = {
%s
};
int main(void)
{
	size_t i; unsigned int k, j;
	for (i = 0; i < sizeof(C)/sizeof(*C); i++)
	{
		vecV_t xyz[16]; vec3_t norm[16]; vec2_t st[16]; byte_vec4_t rgba[16]; index_t idx[24]; detailmesh_t m; detailobjlump_t o;
		memset(&m, 0, sizeof(m)); memset(&o, 0, sizeof(o)); memset(rgba, 0, sizeof(rgba)); m.xyz = xyz; m.norm = norm; m.st = st; m.rgba = rgba; m.idx = idx;
		VectorSet(m.mins, 1e9, 1e9, 1e9); VectorSet(m.maxs, -1e9, -1e9, -1e9);
		memcpy(o.origin, C[i].place, 12); o.type = C[i].kind; o.orientation = C[i].turn; o.sway = !C[i].plain; o.shapesize = C[i].spread; o.shapeangle = C[i].lean; o.scale = 1;
		o.light[0] = 255; o.light[1] = 64;
		for (j = 0; j < 3; j++) dirs[j] = C[i].dir[j];
		VBSP_DetailObject(&m, &o, C[i].rect, C[i].flipped);
		printf("@%%u %%u %%d", m.nv, VBSP_DetailVerts(&o), rgba[0][0] == 255 && rgba[0][1] == 136 && rgba[0][2] == 0 && rgba[0][3] == 255);
		for (k = 0; k < m.ni; k += 6) printf(" %%d", idx[k] == k/6*4 && idx[k+1] == idx[k]+1 && idx[k+2] == idx[k]+2 && idx[k+3] == idx[k] && idx[k+4] == idx[k]+2 && idx[k+5] == idx[k]+3);
		printf("|%%.9g %%.9g %%.9g %%.9g %%.9g %%.9g", m.mins[0], m.mins[1], m.mins[2], m.maxs[0], m.maxs[1], m.maxs[2]);
		for (k = 0; k < m.nv; k++) printf("|%%.9g %%.9g %%.9g %%.9g %%.9g %%.9g %%.9g %%.9g", xyz[k][0], xyz[k][1], xyz[k][2], norm[k][0], norm[k][1], st[k][0], st[k][1], norm[k][2]);
		printf("\n");
	}
	return 0;
}
'''
def nums(s): return [float(x) for x in s.split()]
def apart(a, b):
	"""the largest difference of two quads, from whichever corner and whichever way round; texture places count a thousandfold"""
	return min(max(max(abs(p - q) * (1 if n < 5 else 1000) for n, (p, q) in enumerate(zip(a[i], b[(s + d * i) % 4]))) for i in range(4)) for d in (1, -1) for s in range(4))
def pair(got, want):
	left = list(want); worst = 0
	for q in got:
		e, k = min((apart(q, w), k) for k, w in enumerate(left)); worst = max(worst, e); left.pop(k)
	return worst
def main():
	s = open(ROOT + '/plugins/hl2/mod_vbsp.c', encoding='utf-8', errors='replace').read()
	a = s.index('typedef struct\n{\n\tvec3_t\torigin, angles;\n\tunsigned short model, leaf;'); body = s[a:s.index('typedef struct { unsigned int key, idx; } detailkey_t;')]
	rows = [l.split('\t') for l in open(ROOT + '/tools/grass_cases.tsv').read().splitlines()[1:]]; cases = []
	for r in rows:
		n = [int(x) for x in r[:3]]; rect = [float(x) for x in r[7:15]]; quads = [[nums(c) for c in q.split(' , ')] for q in r[18].split(' ; ')]
		for flipped in (1, 0):
			t = rect if flipped or n[0] != 1 else rect[:4] + [rect[6], rect[5], rect[4], rect[7]]	# a single sprite that is not flipped is mirrored: swapped here, swapped back there
			cases.append((n + [round(float(r[16]) * 255), int(r[15]), flipped], r[3:7], t, quads, r))
	fl = lambda v: ','.join('%.9gf' % x if '.' in '%.9g' % x or 'e' in '%.9g' % x else '%.9g' % x for x in v)
	init = ',\n'.join('{%s,{%s},{%s},{%s}}' % (','.join(map(str, c[0])), fl(nums(c[1][0])), ','.join('{%s}' % fl(nums(v)) for v in c[1][1:]), fl(c[2])) for c in cases)
	with tempfile.TemporaryDirectory() as d:
		open(d + '/t.c', 'w').write(PRE + '#include "%s/plugins/hl2/mod_vbsp_grass.h"\n' % ROOT + body + MAIN % init)
		w = ['-std=gnu89', '-O2', '-Wall', '-Wextra', '-Werror', d + '/t.c', '-lm']
		subprocess.run(['gcc', *w, '-fsanitize=address,undefined', '-fno-sanitize-recover', '-o', d + '/t'], check=True)
		if shutil.which('x86_64-w64-mingw32-gcc'): subprocess.run(['x86_64-w64-mingw32-gcc', *w, '-o', d + '/t.exe'], check=True); print('compiles for Windows')
		out = subprocess.run([d + '/t'], stdout=-1, text=True, check=True).stdout.splitlines()
	assert len(out) == len(cases); worst = 0; bad = 0
	for c, l in zip(cases, out):
		f = l[1:].split('|'); h = [int(x) for x in f[0].split()]; v = [nums(x) for x in f[2:]]; lo, hi = nums(f[1])[:3], nums(f[1])[3:]
		ok = h[0] == h[1] == len(c[3]) * 4 and all(h[2:]); e = pair([[q[:7] for q in v[i:i + 4]] for i in range(0, len(v), 4)], c[3]) if ok else 9e9
		turns = c[0][0] == 1 and c[0][1] != 0; ok = ok and all(q[7] == (turns and c[0][1] == 1) for q in v)
		for q in v:	# the box around a cell holds every corner, wherever the viewer stands
			r = (abs(q[3]) + abs(q[4])) if turns else 0; ok = ok and all(lo[i] <= q[i] - r + 0.01 and hi[i] >= q[i] + r - 0.01 for i in range(3))
		worst = max(worst, e)
		if not ok or e > 0.01: bad += 1; print('WRONG', c[4][:18], 'flipped', c[0][5], 'off by', e)
	print('%d objects, farthest corner %.4f units off, %d wrong: %s' % (len(cases), worst, bad, 'FAILED' if bad else 'PASS')); return 1 if bad else 0
sys.exit(main())
