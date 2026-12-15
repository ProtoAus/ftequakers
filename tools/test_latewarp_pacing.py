#!/usr/bin/env python3
"""Exercise the shipping C calculations against a controlled clock and display, no window or device needed."""
from pathlib import Path
import re
import subprocess
import tempfile

engine = Path(__file__).resolve().parents[1] / 'engine'
core = (engine / 'client/r_latewarp.c').read_text()
wl = (engine / 'gl/gl_vidwayland.c').read_text()
presenter = (engine / 'gl/gl_latewarp2.c').read_text()


def functions(source, *names):
    return '\n'.join(re.search(r'^\w[\w ]*\b' + name + r'\([^;\n]*\)\n\{.*?^}', source, re.S | re.M)[0]
                     for name in names) + '\n'


program = r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
typedef int qboolean;
typedef float vec3_t[3];
#define min(a,b) ((a)<(b)?(a):(b))
#define bound(a,b,c) ((b)<(a)?(a):((b)>(c)?(c):(b)))
#define VectorCopy(src,dst) memcpy(dst,src,sizeof(vec3_t))
#define VectorScale(v,s,out) do {float k=(s); for(int i=0;i<3;i++) (out)[i]=(v)[i]*k;} while(0)
#define VectorLength(v) hypotf(hypotf((v)[0],(v)[1]),(v)[2])
#define countof(a) (sizeof(a)/sizeof((a)[0]))
#define Vector4Set(v,a,b,c,d) do {(v)[0]=(a);(v)[1]=(b);(v)[2]=(c);(v)[3]=(d);} while(0)
typedef struct {int x,y,width,height;} vrect_t;
static struct {vrect_t vrect;} lw;
static struct {int width,height;} vid={3840,2160};
static float r_latewarp_params[4];
typedef float vecV_t[4],vec2_t[2],avec4_t[4];
typedef unsigned index_t;
typedef struct {int numvertexes,numindexes; void *xyz_array,*st_array,*lmst_array[1],*colors4f_array[1],*indexes;} mesh_t;
static double clock_s;
static double Sys_DoubleTime(void) {return clock_s;}
static int probes, hud, driver;
#define PRED_RING 16
typedef struct {int ival; float value;} cvar_t;
cvar_t cl_maxfps, sys_framepacing;
static double g_pred_target,g_pred_start,g_pred_ontime,g_present_interval,g_present_base,g_pred_ring[PRED_RING];
static int g_pred_stale,g_pred_head,g_pred_count;
static float CL_MaxFPSFloor(float fps) {return fps;}
static struct {int ival;} r_latewarp_cap;
static bool latewarp2_active;
enum { STAT_FS_TASPAUSE, STAT_FS_TIMESCALE, PM_FREEZE };
static struct {int paused; float gamespeed;} cl;
typedef struct {int pmovetype; float statsf[2];} playerview_t;
enum { PIPELINE_VRR_UNKNOWN, PIPELINE_VRR_ACTIVE, PIPELINE_VRR_ENABLED, PIPELINE_VRR_FIXED, PIPELINE_VRR_DISABLED };
static struct {int vrr; float outputhz; char vrroutput[32];} pipelineinfo;
struct wloutput_s {char name[32];};
static struct {int presentation_version, vrr_feedback, vrr_output_overflow, vrr_drm_overflow, vrr_driver;
               double vrr_nextfeedback, vrr_feedback_time, vrr_nextprobe; float vrr_maxhz;} w;
#define WL_DRM_VRR 1
#define Q_strncpyz(dst,src,len) snprintf(dst,len,"%s",src)
static void WL_AskFeedbackFor(unsigned frame, int probe) {assert(!frame && probe); probes++;}
static int R_PipelineHud_Active(void) {return hud;}
static int WL_PollDriverVRR(const struct wloutput_s *o) {assert(o); return driver;}
typedef struct {vec3_t velocity,debugmove;} latewarp_snap_t;
#define VectorClear(v) memset(v,0,sizeof(vec3_t))
static struct {int vsync, caphz, quit;} lw2;
static int polls;
static bool WL_PresenterWaitInput(double s) {
    assert(s>0 && s<=0.010); polls++;
    clock_s += s + .00008; // force a tiny overshoot so the clock needn't tick during the final spin
    clock_s += 1e-9;
    return true;
}
'''
program += core[core.index('#define LW_NV'):core.index('static mesh_t\tlw_mesh;')] + 'static mesh_t lw_mesh;\n'
program += functions(core, 'LW_BuildMesh', 'LateWarp2_Cap', 'LateWarp2_AutoCap', 'LateWarp_RenderFPS', 'LW_MovingClock')
for platform in ['linux', 'win']:
    pacing = (engine / f'client/sys_{platform}.c').read_text()
    program += functions(pacing, 'Sys_FramePacePresentTarget').replace('PresentTarget(', f'PresentTarget_{platform}(')
program += functions(wl, 'WL_PipelineVRR')
program += functions(presenter, 'LW2_Move', 'LW2_Cap', 'LW2_Callback', 'LW2_WaitForCap')
program += r'''
// Interpolate like the rasterizer and divide at the fragment. Compare to direct projection in view NDC.
static void projection(void) {
    float H[9]={.8660254f,0,-.5f, 0,1,0, .5f,0,.8660254f};
    lw.vrect=(vrect_t){35,17,3721,1997};
    for(int flip=0;flip<2;flip++) for(int turn=0;turn<2;turn++) {
        LW_BuildMesh(turn ? H : NULL,flip);
        assert(lw_mesh.numvertexes==4 && lw_mesh.numindexes==6);
        for(int i=1;i<100;i++) for(int j=1;j<100;j++) {
            double u=i*.01,v=j*.01, x=2*u-1,y=1-2*v;
            double z=H[6]*x+H[8], sx=turn ? (H[0]*x+H[2])/z : x, sy=turn ? y/z : y;
            double tx=(35+(sx+1)*3721/2), ty=(17+(1-sy)*1997/2);
            if (flip) ty=2160-ty;
            double s=0,t=0,d=0;
            double weight[4]={1-fmax(u,v),fmax(u-v,0),fmax(v-u,0),fmin(u,v)};
            for(int k=0;k<4;k++) {
                s+=weight[k]*lw_st[k][0]; t+=weight[k]*lw_st[k][1];
                d+=weight[k]*(r_latewarp_params[1]*lw_lmst[k][0]+
                    r_latewarp_params[2]*lw_lmst[k][1]+r_latewarp_params[3]);
            }
            assert(fabs(s/d*3840-tx)<.01 && fabs(t/d*2160-ty)<.01);
        }
    }
    puts("projection at 4K: identity and 30 degree turn, both origins, odd viewport, under 0.01 pixel OK");
}
static void deadlines(double (*deadline)(void)) {
    const int fps[]={150,300,340,600};
    for(int i=0;i<4;i++) {
        clock_s=5;
        cl_maxfps.value=fps[i];
        sys_framepacing.ival=4;
        double dt=1./fps[i];
        assert(fabs(deadline()-clock_s-dt)<1e-10);
        clock_s+=2.2*dt;
        assert(fabs(deadline()-clock_s-.8*dt)<1e-10); // skip overdue slots
        sys_framepacing.ival=5;
        g_pred_start=clock_s-.0004; g_pred_target=clock_s+.0002;
        assert(deadline()==g_pred_target && !g_pred_start && g_pred_ontime==g_pred_target);
        assert(deadline()==0); // must not pace a second time
        g_pred_start=clock_s-.004;g_pred_target=clock_s-.0002;
        assert(deadline()<clock_s && !g_pred_ontime); // no extra frame of latency on overruns
        sys_framepacing.ival=0;
        assert(deadline()==0);
    }
}
int main(void) {
    projection();
    deadlines(Sys_FramePacePresentTarget_linux);
    deadlines(Sys_FramePacePresentTarget_win);
    puts("Linux/Windows deadlines: paced and overdue slots at 150/300/340/600 FPS OK");
    struct wloutput_s output={"DP-1"};
    w.presentation_version=3;
    r_latewarp_cap.ival=-20;
    clock_s=8;
    pipelineinfo.outputhz=359.96f;
    WL_PipelineVRR(&output);
    assert(!probes && LateWarp_RenderFPS(600)==600);
    latewarp2_active=true;
    WL_PipelineVRR(&output);
    assert(probes==1 && !LateWarp2_AutoCap()); // unknown, no HUD
    w.vrr_feedback=PIPELINE_VRR_ACTIVE; w.vrr_feedback_time=clock_s; w.vrr_maxhz=359.96f;
    pipelineinfo.outputhz=0;
    WL_PipelineVRR(&output);
    assert(probes==1 && LateWarp2_AutoCap()==340);
    assert(LateWarp_RenderFPS(600)==340 && LateWarp_RenderFPS(300)==300);
    assert(LateWarp_RenderFPS(150)==150 && LateWarp_RenderFPS(0)==340);
    WL_PipelineVRR(NULL); // no single output
    assert(!LateWarp2_AutoCap());
    WL_PipelineVRR(&output);
    r_latewarp_cap.ival=-10;
    assert(LateWarp2_AutoCap()==350);
    w.vrr_feedback=PIPELINE_VRR_FIXED; driver=PIPELINE_VRR_ENABLED;
    WL_PipelineVRR(&output);
    assert(!LateWarp2_AutoCap()); // a fresh explicit fixed-rate report overrides DRM
    clock_s+=1; pipelineinfo.outputhz=144;
    WL_PipelineVRR(&output);
    assert(probes==2 && LateWarp2_AutoCap()==134);
    clock_s+=1; driver=PIPELINE_VRR_DISABLED; WL_PipelineVRR(&output);
    assert(!LateWarp2_AutoCap());
    clock_s+=1; driver=PIPELINE_VRR_ENABLED; WL_PipelineVRR(&output);
    for (int i=0;i<3;i++) {
        const int manual[]={0,340,-200};
        r_latewarp_cap.ival=manual[i];
        assert(!LateWarp2_AutoCap() && LateWarp_RenderFPS(600)==600);
    }
    r_latewarp_cap.ival=-10; pipelineinfo.outputhz=0;
    assert(!LateWarp2_AutoCap());
    pipelineinfo.outputhz=144; latewarp2_active=false;
    assert(LateWarp_RenderFPS(600)==600);
    puts("rate: active/fixed, DRM enabled/disabled, unknown, multi-output, refresh change, lower and manual caps OK");
    lw2.vsync=1;
    for (int sign=-1;sign<=1;sign+=2) {
        lw2.caphz=sign*340;
        assert(LW2_Callback()==(sign>0));
        for(int i=0;i<200;i++) {
            double last=clock_s;
            LW2_WaitForCap(last,0.00022);
            assert(clock_s-last > 1./340-.000221 && clock_s-last < 1./340-.000219);
            clock_s+=.00009;
            LW2_WaitForCap(last,0);
            assert(clock_s-last>=1./340 && clock_s-last<1./340+.000001);
        }
    }
    polls=0; LW2_WaitForCap(clock_s-.020,0); assert(!polls);
    lw2.caphz=0; LW2_WaitForCap(clock_s,0); assert(!polls);
    puts("presenter: independent and adaptive 340 FPS, budgeted sample then swap, no catch-up, live disable OK");
    latewarp_snap_t s={{3000,4000,0},{0,0,0}};
    vec3_t m;
    playerview_t pv={0,{0,1}};
    cl.gamespeed=1;
    assert(LW_MovingClock(&pv));
    cl.paused=1; assert(!LW_MovingClock(&pv)); cl.paused=0;
    pv.statsf[STAT_FS_TASPAUSE]=1; assert(!LW_MovingClock(&pv)); pv.statsf[STAT_FS_TASPAUSE]=0;
    pv.statsf[STAT_FS_TIMESCALE]=.25f; assert(!LW_MovingClock(&pv)); pv.statsf[STAT_FS_TIMESCALE]=1;
    pv.pmovetype=PM_FREEZE; assert(!LW_MovingClock(&pv));
    assert(fabsf(LW2_Move(&s,.020,m)-100)<.001f && fabsf(m[1]-80)<.001f);
    assert(LW2_Move(&s,-1,m)==0);
    assert(LW2_Move(&s,1,m)==1250 && m[0]==750 && m[1]==1000); // stale-frame age guard, not distance
    s.velocity[0]=60000; s.velocity[1]=-80000;
    assert(LW2_Move(&s,.125,m)==12500 && m[0]==7500 && m[1]==-10000);
    s.debugmove[0]=-1600;
    assert(LW2_Move(&s,0,m)==1600 && m[0]==-1600 && m[1]==0);
    s.debugmove[0]=INFINITY;
    assert(!LW2_Move(&s,.1,m) && !m[0] && !m[1]);
    puts("translation: full velocity and forced offsets, stale frame, pause and invalid input OK");
}
'''

with tempfile.TemporaryDirectory(prefix='latewarp-pacing-') as tmp:
    c, exe = Path(tmp) / 'test.c', Path(tmp) / 'test'
    c.write_text(program)
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', str(c), '-lm', '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=5)
