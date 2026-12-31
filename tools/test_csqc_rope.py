#!/usr/bin/env python3
"""Compare the native rope path to cl_ropes.qc, including the real polygon fan writer."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

engine = Path(__file__).resolve().parents[1] / 'engine'
csqc = (engine / 'client/pr_csqc.c').read_text()
mathlib = (engine / 'common/mathlib.c').read_text()
macros = (engine / 'common/mathlib.h').read_text().splitlines()


def function(source, declaration):
    start = source.index(declaration)
    return source[start:source.index('\n}', start) + 2] + '\n'


fixture = r'''
#include <assert.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
#define QCBUILTIN
#define QDECL
#define min(a,b) ((a)<(b)?(a):(b))
#define BEF_LINES 1
#define BZ_Realloc realloc
#define G_FLOAT(i) pr_globals->args[i][0]
#define VM_VECTORARG(n,i) float *n = pr_globals->args[i]
enum {OFS_PARM0,OFS_PARM1,OFS_PARM2,OFS_PARM3,OFS_PARM4,OFS_PARM5,OFS_PARM6,OFS_RETURN};
struct globalvars_s {float args[8][3];};
typedef struct {int callargc;} pubprogfuncs_t;
typedef int shader_t;
typedef float vec3_t[3];
static int csqc_poly_2d, csqc_poly_flags, csqc_poly_origvert, csqc_poly_origidx;
static int csqc_poly_startvert, csqc_poly_startidx, flushes;
static shader_t material, *csqc_poly_shader = &material;
static int cl_numstrisvert, cl_maxstrisvert, cl_numstrisidx, cl_maxstrisidx;
static float (*cl_strisvertv)[3], (*cl_strisvertt)[2], (*cl_strisvertc)[4];
static unsigned short *cl_strisidx;
static void cl_stris_ExpandVerts(int n) {
    cl_maxstrisvert = n;
    cl_strisvertv = realloc(cl_strisvertv,n*sizeof(*cl_strisvertv));
    cl_strisvertt = realloc(cl_strisvertt,n*sizeof(*cl_strisvertt));
    cl_strisvertc = realloc(cl_strisvertc,n*sizeof(*cl_strisvertc));
}
static void CSQC_PolyFlush(void) { flushes++; csqc_poly_shader = NULL; }
static void (*R2D_Flush)(void) = CSQC_PolyFlush;
''' + '\n'.join(line for line in macros if line.startswith(('#define VectorAdd(', '#define VectorSubtract(',
    '#define VectorCopy(', '#define VectorMA(', '#define VectorScale(', '#define Vector2Set('))) + '\n'
fixture += function(mathlib, 'void CrossProduct (') + function(mathlib, 'float QDECL VectorNormalize (')
fixture += function(csqc, 'void QCBUILTIN PF_R_PolygonEnd(')
fixture += function(csqc, 'static void QCBUILTIN PF_R_RopeSpan(')
fixture += r'''
static void check(struct globalvars_s *g, int n, int step, int start) {
    float (*a)[3] = g->args;
    float v = 0;
    int i = start, origin = 0;
    pubprogfuncs_t vm = {7};
    a[5][0] = n; a[6][0] = step;
    flushes = csqc_poly_origidx = csqc_poly_origvert = cl_numstrisidx = 0;
    cl_numstrisvert = csqc_poly_startvert = start;
    cl_stris_ExpandVerts(start+2); // partial capacity, then enough for a span
    PF_R_RopeSpan(&vm, g);
    assert(a[7][0] == 1 && csqc_poly_shader == &material);
    int segs = (n+step-1)/step;
    assert(cl_numstrisidx == 6*segs && cl_numstrisvert == start+4*segs);
    assert(flushes == (cl_numstrisvert >= 32768));
    for (int j=0; j<segs; j++) {
        int k0 = j*step, k1 = min(n,k0+step);
        float next = v + a[3][2]*(k1-k0);
        const int winding[6] = {0,1,2,0,2,3};
        if (i+4-origin >= 32768) origin = i;
        for (int k=0; k<6; k++) assert(cl_strisidx[6*j+k] == i-origin+winding[k]);
        // Recompute every corner independently, drawing the same +/- sides as QC.
        for (int k=0; k<4; k++, i++) {
            float f = (float)(k<2?k0:k1)/n;
            float p[3], t[3], d[3], s[3];
            for (int z=0; z<3; z++) { p[z]=a[1][z]+a[2][z]*f; t[z]=a[2][z]; }
            p[2] -= a[3][0]*f*(1-f); t[2] -= a[3][0]*(1-2*f);
            for (int z=0; z<3; z++) d[z]=a[0][z]-p[z];
            CrossProduct(t,d,s);
            float len = sqrtf(s[0]*s[0]+s[1]*s[1]+s[2]*s[2]);
            int right = k==1 || k==2;
            for (int z=0; z<3; z++) {
                float offset = len ? s[z]*(1/len)*a[3][1] : 0;
                assert(cl_strisvertv[i][z] == (right ? p[z]+offset : p[z]-offset));
                assert(cl_strisvertc[i][z] == a[4][z]);
            }
            assert(cl_strisvertc[i][3]==1 && cl_strisvertt[i][0]==right);
            assert(cl_strisvertt[i][1] == (k<2?v:next));
        }
        v = next;
    }
    assert(csqc_poly_startvert==i && csqc_poly_startidx==cl_numstrisidx);
    assert(csqc_poly_origvert==origin && csqc_poly_origidx==(origin ? (origin-start)/4*6 : 0));
}
int main(void) {
    struct globalvars_s g = {{{100,-10,4},{0,2,7},{4,-100,3},{215,1.5f,.123f},{.7f,1,.3f}}};
    pubprogfuncs_t vm = {7};
    for (int n=4; n<=16; n++) for (int step=1; step<=2; step++) {
        check(&g,n,step,9); check(&g,n,step,32760);
    }
    memset(g.args[2],0,sizeof(g.args[2])); g.args[3][0]=0;
    check(&g,15,2,0);
    int verts=cl_numstrisvert, idx=cl_numstrisidx;
    const float bad[] = {-1,0,3,5.5f,17,NAN,INFINITY};
    for (unsigned i=0; i<sizeof(bad)/sizeof(*bad); i++) {
        g.args[5][0]=bad[i]; PF_R_RopeSpan(&vm,&g); assert(!g.args[7][0]);
        g.args[5][0]=8; g.args[6][0]=bad[i]; PF_R_RopeSpan(&vm,&g); assert(!g.args[7][0]);
        g.args[6][0]=1;
    }
    csqc_poly_2d=1; PF_R_RopeSpan(&vm,&g); assert(!g.args[7][0]); csqc_poly_2d=0;
    vm.callargc=6; PF_R_RopeSpan(&vm,&g); assert(!g.args[7][0]); vm.callargc=7;
    csqc_poly_startvert--; PF_R_RopeSpan(&vm,&g); assert(!g.args[7][0]); csqc_poly_startvert++;
    csqc_poly_shader=NULL; PF_R_RopeSpan(&vm,&g); assert(!g.args[7][0]);
    assert(verts==cl_numstrisvert && idx==cl_numstrisidx);
    free(cl_strisvertv); free(cl_strisvertt); free(cl_strisvertc); free(cl_strisidx);
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'rope'
    subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-O2', '-ffp-contract=off',
                    '-Wall', '-Werror', '-x', 'c', '-', '-lm', '-o', exe], input=fixture, text=True, check=True)
    subprocess.run([exe], check=True, timeout=15)
print('PASS: rope geometry, UVs, colour and fan indices, all 4-16 counts, both strides, 32k split and refusal')
