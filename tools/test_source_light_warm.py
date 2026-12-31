#!/usr/bin/env python3
"""Check activation hints using the production baseline scan and sample ladder."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1] / 'engine'
alias = (root / 'gl/gl_alias.c').read_text()
main = (root / 'client/cl_main.c').read_text()
plugin = (root.parent / 'plugins/hl2/mod_vbsp.c').read_text()
assert main.index('Shader_DoReload();', main.index('void CL_MakeActive(')) < main.index('R_WarmSourceModelLights();') < main.index('SCR_LoadTimesEnd();', main.index('void CL_MakeActive('))
assert 'MDLF_SOURCEWIDEMEMO' in (root / 'gl/gl_model.c').read_text()
assert plugin.index('VBSP_BuildLightBIH(mod);') < plugin.index('mod->engineflags |= MDLF_SOURCEWIDEMEMO;')
assert 'if (prv->srcsamples && prv->srcwide && prv->wl_trace_model)' in plugin


def function(name):
    i = alias.index(name + '(')
    return alias[alias.rindex('\n', 0, i)+1:alias.index('\n}', i)+2]


fixture = r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#define countof(x) ((int)(sizeof(x)/sizeof(*x)))
#define VectorCopy(p,d) memcpy(d,p,sizeof(vec3_t))
#define VectorMA(p,s,v,d) do {for (int k=0;k<3;k++) (d)[k]=(p)[k]+(s)*(v)[k];} while(0)
#define VectorEquals(a,b) (!memcmp(a,b,sizeof(vec3_t)))
#define VectorInverse(a) do {for (int k=0;k<3;k++) (a)[k]=-(a)[k];} while(0)
#define SCR_LoadTimesStage(s) ((void)0)
#define Con_Printf(...) do {if (0) printf(__VA_ARGS__);} while (0)
typedef bool qboolean;
typedef float vec3_t[3],vec4_t[4];
typedef struct {int ival;float value;} cvar_t;
typedef struct {int hasillum;vec3_t illumposition;} galiasinfo_t;
typedef struct {vec3_t origin,axis[3];float scale;vec4_t srclight[22];} entity_t;
typedef struct {unsigned modelindex; vec3_t origin,angles;int scale;} entity_state_t;
typedef struct model_s {
    int engineflags,type,loadstate,LightPointFold;
    galiasinfo_t *meshinfo;
    bool (*LightPointSource)(struct model_s *,const float *,bool,float *);
} model_t;
enum { MDLF_SOURCEBSP=1, MDLF_SOURCEPITCH=2, MDLF_SOURCEWIDEMEMO=4, mod_alias=1, MLS_LOADED=1, QR_OPENGL=1, QR_VULKAN=2 };
static struct {model_t *worldmodel,*model_precache[4];unsigned allocated_client_slots;} cl;
static entity_state_t baselines[2000],*cl_baselines=baselines;
static int cl_baselines_count=10, qrenderer=QR_OPENGL, calls, allow=1;
static cvar_t r_modellight_fallback={1,1},r_srclight_warm={1,1},r_srclight={1,1}, cv={1,1};
static cvar_t blend={1,1},r_shadows={-1,-1};
static bool expect_nosun=true;
bool Sh_LiveSunPredicted(void) {return expect_nosun;}
static cvar_t *Cvar_FindVar(const char *s) {return !strcmp(s,"hl2_lt_blend")?&blend:&cv;}
static double now,step;
static double Sys_DoubleTime(void) {return now+=step;}
static vec3_t sample;
static bool solve(model_t *m,const float *p,bool nosun,float *out) {
    assert(m==cl.worldmodel && nosun==expect_nosun && out); ++calls; VectorCopy(p,sample); return allow;
}
static void AngleVectors(const float *angles,float *x,float *y,float *z) {
    assert(angles[0]==27); x[0]=1;y[1]=-1;z[2]=1;
}
#define MODELLIGHTCACHE_BUCKETS 4096
static struct {unsigned seq;double time;bool alternate,fold,nosun;vec3_t samplepoint,origin,shadelight,ambientlight,lightdir,shade0,ambient0,dir0;
    int keynum,src;model_t *model;float blend;} modellightcache_store[MODELLIGHTCACHE_BUCKETS];
typedef __typeof__(modellightcache_store[0]) modellightcache_t;
#define modellightcache modellightcache_store
static cvar_t r_modellight_cache={1,1};
static unsigned r_modellight_seq=1;
static double realtime=9;
static int folds_taken, animated;
static void R_AnimateLight(void) {++animated;}
static void R_SampleModelLightEx(entity_t *e, model_t *m, const float *p, vec3_t s, vec3_t a, vec3_t d, bool nosun) {
    assert(e && m && !p && nosun==expect_nosun); ++folds_taken; for (int k=0;k<3;k++) {s[k]=1;a[k]=2;d[k]=3;}
}
'''
checks = r'''
static void expect(int n) {calls=0;R_WarmSourceModelLights();assert(calls==n);}
int main(void) {
    galiasinfo_t mesh={1,{2,3,4}};
    model_t w={5,0,1,1,NULL,solve}, mdl={2,1,1,0,&mesh,NULL}, loading=mdl,not_src=mdl;
    loading.loadstate=0; not_src.engineflags=0;
    cl.worldmodel=&w; cl.model_precache[1]=&mdl;cl.model_precache[2]=&loading;cl.model_precache[3]=&not_src;
    cl.allocated_client_slots=1;
    const entity_state_t valid={1,{5,7,11},{27,0,0},32};
    for (int i=0;i<10;i++) baselines[i]=valid;
    baselines[2].modelindex=2;baselines[3].modelindex=3;baselines[4].modelindex=4;
    baselines[5].modelindex=0; baselines[6].angles[0]=NAN;baselines[7].origin[1]=INFINITY;
    baselines[8].angles[2]=-500;
    expect(1); assert(sample[0]==9 && sample[1]==13 && sample[2]==19);
    qrenderer=QR_VULKAN; expect_nosun=false; expect(1);
    r_shadows.value=2;expect_nosun=true;expect(1);
    qrenderer=0;expect(0);qrenderer=QR_OPENGL;
    r_shadows.value=0;expect_nosun=false;expect(1);
    r_srclight_warm.value=0;expect(0);r_srclight_warm.value=2;expect(0);r_srclight_warm.value=1;
    cv.ival=0;expect(0);cv.ival=2;expect(0);cv.ival=1;
    blend.ival=0;expect(0);blend.ival=1;expect(1);
    w.engineflags=1;expect(0);w.engineflags=5;
    w.loadstate=0;expect(0);w.loadstate=1;
    cl_baselines=NULL;expect(0);cl_baselines=baselines;
    r_srclight.ival=0;expect(0);r_srclight.ival=1;
    // Patch 2817: the entity's own model light entry beside it, once per light state
    assert(animated>0 && folds_taken==1);
    assert(modellightcache[9].seq==1 && modellightcache[9].keynum==9 && modellightcache[9].model==&mdl && modellightcache[9].fold &&
        modellightcache[9].nosun && modellightcache[9].time==9 && modellightcache[9].dir0[0]==3 && VectorEquals(modellightcache[9].origin,valid.origin));
    for (int i=1;i<9;i++) assert(!modellightcache[i].seq);
    r_modellight_seq=2;expect(1);assert(folds_taken==2 && modellightcache[9].seq==2 && !modellightcache[9].nosun);
    r_modellight_seq=3;r_modellight_cache.ival=0;expect(1);assert(folds_taken==2);r_modellight_cache.ival=1;
    allow=0;expect(5);assert(sample[2]==-37);allow=1;
    assert(!memcmp(&baselines[9],&valid,sizeof(valid)));
    for (int i=1;i<2000;i++) baselines[i]=valid;
    cl_baselines_count=2000;expect(1536);
    r_modellight_seq=4;folds_taken=0;expect(1536);assert(folds_taken==1536);
    step=.08;expect(1);
    r_modellight_seq=5;folds_taken=0;step=.012;expect(6);assert(folds_taken==6);	// the entries' time is not taken from the samples' (else 5)
    puts("PASS: GL/VK activation gates, exact sample hints, transformed illumination point, retry ladder, model light entries and budgets");
}
'''
body = '\n'.join(function(name) for name in ['R_ModelLightFold', 'R_SampleModelSrcLight', 'R_WarmSourceModelLights'])
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'warm'
    subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-O2', '-Wall', '-Wextra', '-x', 'c', '-', '-o', exe],
                   input=fixture+body+checks, text=True, check=True)
    subprocess.run([exe], check=True)
