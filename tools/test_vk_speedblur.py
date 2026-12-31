#!/usr/bin/env python3
"""P2575: production camera ramp, unjittered clip transform and Vulkan pass ordering."""
import subprocess
import tempfile
from pathlib import Path

engine = Path(__file__).resolve().parents[1] / 'engine'
vk = (engine / 'vk/vk_init.c').read_text()
gl = (engine / 'gl/gl_rmain.c').read_text()
shared = (engine / 'client/r_speedblur.h').read_text()
post = (engine / 'vk/vk_speedblur.h').read_text()
render = (engine / 'client/render.h').read_text()
start = render.index('static inline float R_ViewmodelDepthLimit(')
limit = render[start:render.index('\n}', start)+2]


def matrices(text, prefix):
    start = text.index('static void ' + prefix + 'MatMul(')
    end = text.index('\n}', text.index('static qboolean ' + prefix + 'MatInvert(', start))
    return text[start:end+2].replace(prefix, 'R_TAA_')


assert matrices(vk, 'VK_TAA_') == matrices(gl, 'R_TAA_')
assert 'R_SpeedBlur_Params(' in gl and 'R_SpeedBlur_Params(' in post
for text, taa in ((vk, 'VK_TAA_SetupView();'), (gl, 'R_TAA_SetupView();')):
    assert text.index('m_projection_view[2+4*2] *= 0.333;') < text.index('R_SpeedBlur_Capture();') < text.index(taa)
assert vk.index('rt = VK_TAA_Pass(') < vk.index('rt = VK_SpeedBlur_Pass(') < vk.index('rt = VK_FSR_Pass(')
assert 'vk.sourcedepth = &scene->q_depth;' in post and 'vk.sourcecolour = &source->q_colour;' in post
assert post.index('out->rpassflags = source->rpassflags & RP_COLOURMASK;') < post.index('VKBE_RT_Gen(out,') < post.index('VK_TAA_DepthLayout(scene, true)')
assert post.index('VK_TAA_DepthLayout(scene, true)') < post.index('VKBE_RT_Begin(out)') < post.index('R2D_ScalePic(') < post.index('VKBE_RT_End(out);') < post.index('VK_TAA_DepthLayout(scene, false)')
assert 'VKBE_RT_Gen(&vkspeedblur_rt, NULL, 0, 0, true, RT_IMAGEFLAGS);' in vk
fixture = r'''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
typedef unsigned long long quint64_t;
typedef bool qboolean;
typedef float vec3_t[3];
typedef struct {float value; int ival;} cvar_t;
static double realtime;
static quint64_t r_map_serial;
static struct {vec3_t vieworg, motionvel; bool motionvel_known; float m_projection_std[16], m_projection_view[16], m_view[16];} r_refdef;
#define Con_Printf printf
#define bound(lo,x,hi) ((x)<(lo)?(lo):(x)>(hi)?(hi):(x))
#define DotProduct(x,y) ((x)[0]*(y)[0]+(x)[1]*(y)[1]+(x)[2]*(y)[2])
#define VectorLength(x) sqrt(DotProduct(x,x))
#define VectorClear(x) memset(x,0,sizeof(vec3_t))
#define VectorCopy(x,y) memcpy(y,x,sizeof(vec3_t))
#define VectorScale(x,s,y) do {for (int a=0;a<3;a++) (y)[a]=(x)[a]*(s);} while(0)
#define VectorSubtract(x,y,z) do {for (int a=0;a<3;a++) (z)[a]=(x)[a]-(y)[a];} while(0)
''' + matrices(vk, 'VK_TAA_') + '\n' + limit + '\n' + shared + r'''
cvar_t r_speedblur, r_speedblur_shutter, r_speedblur_minspeed, r_speedblur_fullspeed, r_speedblur_max, r_speedblur_samples, r_speedblur_debug;
int main(void)
{
    float m[16], a[4];
    r_speedblur_max.value=.05f; r_speedblur_shutter.value=.012f; r_speedblur_samples.ival=16;
    r_speedblur_minspeed.value=900; r_speedblur_fullspeed.value=1600;
    assert(!R_SpeedBlur_Begin());
    realtime=.05; r_refdef.vieworg[0]=100;
    float estimated=R_SpeedBlur_Begin(); assert(estimated>.5 && estimated<.55);
    r_refdef.motionvel_known=true; assert(!R_SpeedBlur_Begin()); // a paused replay overrides a moving camera
    r_refdef.motionvel[1]=1250; assert(R_SpeedBlur_Begin()==.5f);
    r_refdef.motionvel[1]=2000; assert(R_SpeedBlur_Begin()==1);
    r_speedblur_shutter.value=0; assert(!R_SpeedBlur_Begin());
    r_speedblur_shutter.value=.012f; assert(R_SpeedBlur_Begin()==1);
    r_refdef.m_projection_std[0]=r_refdef.m_projection_std[5]=1;
    r_refdef.m_projection_std[10]=r_refdef.m_projection_std[11]=-1; r_refdef.m_projection_std[14]=-4;
    // A rotated camera far from the origin: +Y in world is +X in camera.
    r_refdef.m_view[4]=r_refdef.m_view[10]=r_refdef.m_view[15]=1; r_refdef.m_view[1]=-1;
    r_refdef.m_view[12]=-65536; r_refdef.m_view[13]=180000;
    assert(R_ViewmodelDepthLimit(r_refdef.m_projection_std)==1); // before squeezing, the whole world would be masked
    r_refdef.m_projection_view[10]=-.333f; r_refdef.m_projection_view[11]=-1;
    speedblur.capture=true; R_SpeedBlur_Capture();
    assert(!speedblur.capture && speedblur.captured); r_refdef.m_projection_std[8]=.2f;
    assert(R_SpeedBlur_Params(720,m,a) && a[0]==1 && a[1]==18 && fabs(a[2]-.6665)<1e-6 && a[3]>16 && a[3]<17);
    // z=-100 gives NDC depth .96. A 12-unit move shifts NDC x by .12, without y or depth drift.
    assert(fabs(m[8]*.96 + m[12] - .12)<1e-5 && m[9]==0 && m[13]==0 && m[15]==1);
    r_speedblur_max.value=3; r_speedblur_samples.ival=100;
    assert(R_SpeedBlur_Params(720,m,a) && a[1]==180 && a[3]>=32 && a[3]<33);
    memset(speedblur.p,0,sizeof(speedblur.p)); assert(!R_SpeedBlur_Params(720,m,a));
    r_refdef.motionvel_known=false; realtime+=.05; r_refdef.vieworg[0]+=10000; assert(!R_SpeedBlur_Begin());
    realtime+=.05; r_refdef.vieworg[0]+=100; assert(R_SpeedBlur_Begin()>0);
    r_map_serial++; assert(!R_SpeedBlur_Begin());
    realtime+=.4; r_refdef.vieworg[0]+=1500; assert(!R_SpeedBlur_Begin());
    puts("PASS: speed blur ramp, pause, teleport, map and stall, unjittered clip transform, shutter, caps and RT ordering");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'speedblur'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-x', 'c', '-', '-lm', '-o', exe],
                   input=fixture, text=True, check=True)
    subprocess.run([exe], check=True)
