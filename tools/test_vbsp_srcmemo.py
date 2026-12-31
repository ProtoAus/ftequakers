#!/usr/bin/env python3
"""Exercise the exact HL2 shader-light memo with a counting reference solver.
Run with python3 tools/test_vbsp_srcmemo.py. No assets or renderer needed.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'plugins/hl2/mod_vbsp.c').read_text()
header = (root / 'engine/client/render.h').read_text()
constants = '\n'.join(s for s in header.splitlines() if s.startswith(('#define SRCLIGHT_VEC4S', '#define SRCLIGHT_MAX')))
start = source.index('#define VBSP_SRC_SAMPLES ')
code = source[start:source.index('\n}', source.index('static qboolean VBSP_LightPointSource(', start)) + 2]
assert 'if (prv->numworldlights && !prv->numstrfill && qrenderer != QR_NONE)' in source
assert 'prv->srcsamples = plugfuncs->GMalloc(&mod->memgroup,' in source

fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
typedef float vec3_t[3];
typedef bool qboolean;
typedef struct {
    struct vbsp_srcsample *srcsamples;
    unsigned src_hits, src_misses, src_bad;
    int wl_suppress, wl_trace_model, srcwide;
} vbspinfo_t;
struct model_s { vbspinfo_t *meshinfo; int submodelof, map; };
typedef struct { int ival; } cvar_t;
static cvar_t cv[6]={{1},{1},{1},{1},{1},{1}};
static cvar_t *hl2_lt_srcmemo=cv, *hl2_lt_worldlight=cv+1, *hl2_lt_occlusion=cv+2,
              *hl2_lt_lightwalls=cv+3, *hl2_lt_sun=cv+4, *hl2_lt_blend=cv+5;
static int calls, fail, perturb;
#define Con_Printf(...) ((void)0)
static qboolean VBSP_LightPointSourceEx(struct model_s *m, const vec3_t point, qboolean nosun,
                                       float *out, qboolean report)
{
    assert(!report);
    calls++;
    if (fail) return false;
    for (int i=0;i<4*SRCLIGHT_VEC4S;i++) out[i]=i + 100*m->map;
    memcpy(out,point,sizeof(vec3_t));
    out[3]=nosun; out[4]=cv[4].ival; out[5]=cv[5].ival;
    out[4*SRCLIGHT_VEC4S-1]+=perturb;
    return true;
}
'''
checks = r'''
static struct vbsp_srcsample slots[2][VBSP_SRC_WIDE];
static vbspinfo_t maps[2];
static struct model_s model;
static vec3_t p;
static qboolean nosun;
static int checks;
static void check(int expected_calls)
{
    float ref[4*SRCLIGHT_VEC4S], got[4*SRCLIGHT_VEC4S];
    qboolean ok=VBSP_LightPointSourceEx(&model,p,nosun,ref,false);
    memset(got,0xaa,sizeof(got));
    calls=0;
    assert(VBSP_LightPointSource(&model,p,nosun,got)==ok);
    if (ok) assert(!memcmp(ref,got,sizeof(ref)));
    if (expected_calls>=0) assert(expected_calls==calls);
    checks++;
}
int main(void)
{
    for (int i=0;i<2;i++) {maps[i].srcsamples=slots[i];maps[i].wl_trace_model=1;}
    model.meshinfo=maps;
    check(1); check(0); // empty vs origin
    p[2]=-0.0f; check(1); check(0);
    nosun=true; check(1); check(0);
    for (int i=4;i<=5;i++) {cv[i].ival=0; check(1); check(0);}
    for (int i=0;i<4;i++) {cv[i].ival=0; check(1); check(1); cv[i].ival=1;}
    cv[3].ival=2; check(1); check(1); cv[3].ival=1;
    model.submodelof=1; check(1); model.submodelof=0;
    maps[0].wl_suppress=1; check(1); maps[0].wl_suppress=0;
    maps[0].wl_trace_model=0; check(1); maps[0].wl_trace_model=1;
    maps[0].srcsamples=NULL; check(1); maps[0].srcsamples=slots[0];
    check(0);
    model.meshinfo=maps+1; model.map=1; check(1); check(0);
    cv[0].ival=2; check(1); assert(maps[1].src_hits==1 && !maps[1].src_bad);
    perturb=1; check(1); assert(maps[1].src_bad==1); // detect a stale last float
    fail=1; check(1); assert(maps[1].src_bad==2);
    cv[0].ival=1; check(1); fail=0; check(1); check(0);
    // Distinct keys far outnumber slots. Even on collisions a stale answer fails.
    for(int i=0;i<4096;i++) {
        p[0]=40000+(i%13); p[1]=i; p[2]=-(i%19);
        check(1); check(0);
    }
    for(int i=4095;i>=0;i--) {
        p[0]=40000+(i%13); p[1]=i; p[2]=-(i%19);
        check(-1);
    }
    for (int i=VBSP_SRC_SAMPLES;i<VBSP_SRC_WIDE;i++) assert(!slots[1][i].flags);
    // Fill one wide probe chain across the end of the array. Invalidate its head
    // in compare mode, check through the hole, reuse the hole, then overflow.
    maps[1].srcwide=1;
    memset(slots[1],0,sizeof(slots[1]));
    float keys[10]; int found=0;
    p[1]=p[2]=0;
    for (unsigned i=0;found<10;i++) {
        assert(i<1000000);
        unsigned h=0;
        p[0]=(float)i;
        for(int a=0;a<3;a++) {
            unsigned bits; memcpy(&bits,p+a,sizeof(bits)); h=(h^bits)*16777619u;
        }
        if (((h^(h>>16)) & (VBSP_SRC_WIDE-1))==VBSP_SRC_WIDE-1) keys[found++]=p[0];
    }
    for(int i=0;i<8;i++) {p[0]=keys[i]; check(1);}
    for(int i=0;i<8;i++) {p[0]=keys[i]; check(0);}
    p[0]=keys[0]; cv[0].ival=2; fail=1; check(1); fail=0; cv[0].ival=1;
    p[0]=keys[7]; check(0); p[0]=keys[8]; check(1); check(0);
    p[0]=keys[9]; check(1); check(0); p[0]=keys[8]; check(1);
    p[0]=keys[6]; check(0); nosun=false; check(1); check(0);
    for (int i=0;i<12000;i++) {p[0]=i; check(-1);check(0);}
    printf("PASS: %d point, mode, map, failure, collision and stale-result checks\n", checks);
}
'''
with tempfile.TemporaryDirectory() as temp:
    exe = Path(temp) / 'samples'
    subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-O2', '-x', 'c', '-', '-o', exe], input=constants + fixture + code + checks, text=True, check=True)
    subprocess.run([exe], check=True)
