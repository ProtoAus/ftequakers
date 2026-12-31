#!/usr/bin/env python3
"""Exercise the real GL history scheduler and lifetime with a mock buffer API.

The companion test_raytrace_materials.py runs the fragment code on Mesa.
"""
from pathlib import Path
import subprocess
import tempfile

engine = Path(__file__).resolve().parents[1] / 'engine'
test = r'''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <string.h>
#define APIENTRY
#define M_PI 3.141592653589793
#define GL_UNSIGNED_INT 0x1405
#define GL_DYNAMIC_COPY_ARB 0x88EA
#define GL_BUFFER_SIZE_ARB 0x8764
#define Con_Printf(...) ((void)0)
#define max(a,b) ((a)>(b)?(a):(b))
#define bound(a,b,c) ((b)<(a)?(a):(b)>(c)?(c):(b))
#define XYZ(n) do { for(int j=0;j<3;j++) { n; } } while(0)
#define VectorSubtract(a,b,c) XYZ((c)[j]=(a)[j]-(b)[j])
#define VectorScale(a,s,b) XYZ((b)[j]=(a)[j]*(s))
#define DotProduct(a,b) ((a)[0]*(b)[0]+(a)[1]*(b)[1]+(a)[2]*(b)[2])
typedef bool qboolean;
typedef unsigned int GLuint, GLenum, GLbitfield;
typedef unsigned long long quint64_t;
typedef int GLint, GLsizei;
typedef float vec3_t[3], vec4_t[4];
typedef struct {int ival; float value;} cvar_t;
cvar_t r_raytrace_temporal, r_raytrace_history, r_raytrace_cone, r_raytrace_motion, r_raytrace_temporal_debug;
static struct { float glversion; int maxglslversion, gles; } gl_config;
static struct { struct { int x,y,width,height,maxheight; } pxrect; } r_refdef;
static struct { vec4_t camera[197]; } rays;
static quint64_t scr_frame_serial;
static int buffers, bytes, clears, barriers, fail;
static GLuint bound[2];
static void get(GLenum what, GLint *v) { *v = what==0x90DE ? 134217728 : 2; }
static void gen(GLsizei n, GLuint *b) { assert(n==2 && !buffers); b[0]=1; b[1]=2; buffers=2; }
static void drop(GLsizei n, GLuint *b) { assert(n==2 && b[0]==1 && b[1]==2); buffers=0; }
static void bind(GLenum t, GLuint b) { assert(t==0x90D2 && b<=2); }
static void data(GLenum t, GLsizei n, const void *p, GLenum usage) { bytes=n; }
static void slot(GLenum t, GLuint index, GLuint b) { assert(index<2); bound[index]=b; }
static void barrier(GLbitfield flag) { assert(flag==0x2000 && bound[0]!=bound[1]); barriers++; }
static void query(GLenum t, GLenum param, GLint *v) { *v=fail ? 0 : bytes; }
static void clear(GLenum t, GLenum kind, GLenum fmt, GLenum type, const void *p) { assert(!p); clears++; }
static void *proc(char *name) {
    if (!strcmp(name,"glBindBufferBase")) return (void*)slot;
    if (!strcmp(name,"glMemoryBarrier")) return (void*)barrier;
    if (!strcmp(name,"glClearBufferData")) return (void*)clear;
    if (!strcmp(name,"glGetBufferParameteriv")) return (void*)query;
    return NULL;
}
#define qglGetIntegerv get
static void (*qglGenBuffersARB)(GLsizei,GLuint*)=gen;
static void (*qglDeleteBuffersARB)(GLsizei,GLuint*)=drop;
static void (*qglBindBufferARB)(GLenum,GLuint)=bind;
static void (*qglBufferDataARB)(GLenum,GLsizei,const void*,GLenum)=data;
#include "gl_rayhistory.h"
static void draw(int period) {
    int before=barriers, seq=rayhistory.sequence;
    scr_frame_serial++;
    Ray_HistoryBegin();
    if (period==-1) {
        assert(!GLR_RayHistoryActive() && !bound[0] && !bound[1]);
        assert(barriers==before && rayhistory.sequence==seq && !rayhistory.mode);
        return;
    }
    assert(GLR_RayHistoryActive() && buffers==2 && bound[0] && bound[1] && bound[0]!=bound[1]);
    assert(rays.camera[191][2]==rayhistory.sequence && rays.camera[191][3]==period);
    assert(bound[1]==1+(rayhistory.sequence&1));
    Ray_HistoryEnd();
    assert(!GLR_RayHistoryActive() && !bound[0] && !bound[1] && barriers==before+1);
}
int main(void) {
    r_refdef.pxrect.width=1280; r_refdef.pxrect.height=r_refdef.pxrect.maxheight=720;
    rays.camera[3][2]=1; rays.camera[1][0]=2; rays.camera[1][3]=0.001f; rays.camera[2][1]=0.5f;
    rays.camera[4][1]=1; rays.camera[4][3]=1;
    r_raytrace_temporal.ival=2; r_raytrace_history.value=5;
    gl_config.glversion=4.2f; gl_config.maxglslversion=420;
    GLR_InitRayHistoryAPI(proc); Ray_HistoryBegin(); assert(rayhistory.failed && !buffers);
    Ray_HistoryRelease();
    gl_config.glversion=4.3f; gl_config.maxglslversion=430;
    GLR_InitRayHistoryAPI(proc);
    fail=1; Ray_HistoryBegin(); assert(rayhistory.failed && !buffers && !clears);
    fail=0; Ray_HistoryBegin(); assert(rayhistory.failed && !buffers);
    Ray_HistoryRelease();
    draw(0); draw(4);
    assert(clears==2 && bytes==1280*720*40 && rays.camera[196][0]==0.75f);
    assert(rays.camera[193][0]==0.5f && rays.camera[193][3]==0.001f && rays.camera[194][1]==2);
    r_raytrace_motion.value=8;
    rays.camera[0][0]+=6; draw(2);
    rays.camera[0][0]+=10; draw(-1);
    rays.camera[0][0]+=10; draw(-1); draw(0); draw(4);
    r_raytrace_temporal_debug.ival=1;
    rays.camera[0][0]+=10; draw(0);
    r_raytrace_temporal_debug.ival=0;
    r_raytrace_motion.value=0;
    rays.camera[0][0]+=10; draw(2);
    rays.camera[0][0]+=100; draw(-1); draw(0); draw(4);
    rays.camera[3][2]=-1; draw(-1); draw(0); draw(4);
    scr_frame_serial++; draw(0);
    r_raytrace_temporal.ival=1; draw(0); draw(2);
    rays.camera[4][2]=2; draw(0); draw(2);
    rays.camera[4][1]=0.4f; draw(0); draw(2);
    rays.camera[9][3]=0.5f; draw(0);
    rays.camera[4][3]=2; draw(0);
    r_refdef.pxrect.width=640; draw(0); assert(clears==4);
    rayhistory.sequence=0xffffff; draw(0); assert(clears==6 && rayhistory.sequence==1);
    r_refdef.pxrect.width=4096; r_refdef.pxrect.height=r_refdef.pxrect.maxheight=2160;
    Ray_HistoryBegin(); assert(!buffers && !GLR_RayHistoryActive() && rayhistory.failed);
    Ray_HistoryRelease();
    r_raytrace_temporal.ival=0; Ray_HistoryBegin(); assert(!buffers && !rayhistory.failed);
    return 0;
}
'''
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / 'history'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', '-I', engine / 'gl', '-x', 'c', '-', '-lm', '-o', exe],
                   input=test, text=True, check=True)
    subprocess.run([exe], check=True)
print('Temporal: GL fallback, buffer lifetime, previous projection, motion, cuts, settings and frame continuity passed')
