#!/usr/bin/env python3
"""Compare CSQC contact candidates against #438 + the game's two-unit check.

Run with python3 tools/test_surface_contact.py. CC may include sanitizers.
Uses the real mesh types, bound builder, triangle clipper and both searches.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ENGINE = Path(__file__).resolve().parents[1] / 'engine'


def functions():
    gl = (ENGINE / 'gl/gl_model.c').read_text()
    pr = (ENGINE / 'common/pr_bgcmd.c').read_text()
    math = (ENGINE / 'common/mathlib.c').read_text()
    bsp = (ENGINE / 'common/gl_q2bsp.c').read_text()

    def body(text, signature):
        start = text.index(signature)
        return text[start:text.index('\n}', start) + 2] + '\n'

    clip = body(pr, 'static float getsurface_clippointtri(')
    return '\n'.join((
        body(math, 'void CrossProduct ('), body(math, 'float QDECL VectorNormalize ('),
        body(bsp, 'void ClearBounds ('), body(bsp, 'void AddPointToBounds ('),
        gl[gl.index('static contactbounds_t *contactbounds['):gl.index('static contactbounds_t **Mod_ContactSlot(')],
        body(gl, 'static contactbounds_t **Mod_ContactSlot('),
        body(gl, 'const contactbounds_t *Mod_ContactBounds('),
        body(gl, 'static void Mod_BuildContactBounds('),
        pr[pr.index('#define TriangleNormal('):pr.index('static float getsurface_clippointpoly(')],
        clip.replace('for (j = 0; j < mesh->numindexes;',
                     'triangles += mesh->numindexes/3; for (j = 0; j < mesh->numindexes;'),
        body(pr, 'msurface_t *Mod_GetSurfaceNearPoint('), body(pr, 'static int Mod_SurfaceContact('),
    ))


PRE = r'''
#include "quakedef.h"
#include <float.h>
#undef NDEBUG
#include <assert.h>
#define MAX_MOD_KNOWN 2
static model_t models[MAX_MOD_KNOWN];
model_t *mod_known = models;
static int triangles;
#undef ZG_Malloc
#define ZG_Malloc(group, bytes) calloc(1, bytes)
#define PF_BuildSurfaceMesh(model, face) abort()
#define getsurface_clippointpoly(...) (abort(), 0.f)
'''

CASES = r'''
// The candidate need not be the nearest distant surface: QC discards it.
static int accepted(model_t *m, int i, pvec3_t p) {
    if (i < 0) return -1;
    pvec3_t clipped;
    float d = getsurface_clippointtri(m, &m->surfaces[m->firstmodelsurface+i], p, clipped, FLT_MAX);
    return d <= 4 ? i : -1;
}
static void check(model_t *m, float x, float y, float z, int expected) {
    pvec3_t p = {x,y,z};
    triangles = 0;
    msurface_t *ref = Mod_GetSurfaceNearPoint(m,p);
    int all = triangles;
    int old = accepted(m, ref ? ref - m->surfaces - m->firstmodelsurface : -1, p);
    triangles = 0;
    int candidate = Mod_SurfaceContact(m,p);
    int narrow = triangles;
    int got = accepted(m,candidate,p);
    assert(old == expected && got == old);
    if (!Mod_ContactBounds(m)) {
        assert(all > 0 && narrow == all);
    } else if (m == models) {
        assert(all > 2000 && narrow <= 8);
        if (z == 1000) assert(narrow == 0);
    } else {
        assert(all == 2 && narrow == (expected < 0 ? 0 : 2));
    }
}
int main(void) {
    enum { N = 1024 };
    static msurface_t faces[N+3];
    static mesh_t meshes[N+3];
    static vecV_t verts[N+3][4];
    static index_t indices[] = {0,1,2, 0,2,3};
    for (int i=0; i<N+3; ++i) {
        // Two identical faces, a chain of seams, and one raised vertex.
        float x = i < N ? i*16 : 0;
        for (int j=0; j<4; j++) {
            verts[i][j][0] = x + ((j == 1 || j == 2) ? 16 : 0);
            verts[i][j][1] = j >= 2 ? 16 : 0;
            verts[i][j][2] = i == N+1 && j == 2 ? 64 : 0;
        }
        faces[i].mesh = &meshes[i];
        meshes[i].xyz_array = verts[i]; meshes[i].numvertexes = 4;
        meshes[i].indexes = indices; meshes[i].numindexes = 6;
    }
    for (int i=0; i<2; i++) {
        model_t *m = &models[i];
        m->fromgame = fg_new; m->surfaces = faces;
        m->firstmodelsurface = i ? N+2 : 0;
        m->nummodelsurfaces = i ? 1 : N+2;
        Mod_BuildContactBounds(m);
        assert(!Mod_ContactBounds(m)); // unrelated fg_new formats
        check(m,4,4,0,0); // unindexed fallback, including the inline window
        m->engineflags |= MDLF_SOURCEBSP;
        Mod_BuildContactBounds(m);
        assert(Mod_ContactBounds(m));
    }
    check(models, 4,4,0,0); // coplanar tie
    check(models, 16,16,64,N+1); // displaced vertex
    check(models, 4,4,1000,-1);
    check(models, 24,8,2,1);
    check(models, 24,8,2.01f,-1);
    for (int i=1; i<N; i++) {
        check(models,16*i,8,0,i-1); // tie on shared edge
        check(models,16*i+0.125f,8,0.03125f,i);
    }
    check(&models[1], 4,4,0,0);
    check(&models[1], 16,16,64,-1); // no world geometry in the inline window
    for (int i=0; i<2; i++) free(contactbounds[i]);
    puts("PASS: contact picks, seams, ties, displacement, misses, inline models, fallback and triangle budget");
    return 0;
}
'''


def compile_fixture(path, cases=CASES):
    source = path.with_suffix('.c')
    source.write_text(PRE + functions() + cases)
    cc = shlex.split(os.environ.get('CC', 'cc'))
    subprocess.run([*cc, '-std=gnu11', '-Os', '-ffp-contract=off', '-Wall', '-Werror',
                    '-DGLQUAKE', '-DMULTITHREAD', '-DCONFIG_FILE_NAME=config_fteqw.h',
                    *(f'-I{ENGINE/d}' for d in ('common', 'client', 'gl', 'server', 'qclib')),
                    str(source), '-lm', '-o', str(path)], check=True)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / 'contact'
        compile_fixture(exe)
        subprocess.run([exe], check=True)
