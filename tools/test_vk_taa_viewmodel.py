#!/usr/bin/env python3
"""Exercise Vulkan TAA's viewmodel cutoff using the engine's actual projections."""
import os
import shlex
import subprocess
import tempfile
from pathlib import Path

engine = Path(__file__).resolve().parents[1] / 'engine'
vk = (engine / 'vk/vk_init.c').read_text()
shader = (engine / 'shaders/vulkan/ftesurf_taa.glsl').read_text()


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index('\n}', start) + 2] + '\n'


# Both depth samplers feed the same motion decision and the same parameter block.
assert 'if (d < e_taaparams.y)' in shader and 'prevtc = tc;' in shader
assert 'texelFetch(s_depth, p, 0)' in shader and 'texture2D(s_depth, uv)' in shader
resolve = function(vk, 'static struct vk_rendertarg *VK_TAA_Pass(')
assert resolve.index('params[1] = vktaa.vmdepth;') < resolve.index('VKBE_TAAUniforms(reproj, reprojfar, params, size);')
assert 'sh = VK_TAA_Shader(ms, parity);' in resolve
shutdown = function(vk, 'static void VK_Shutdown_PostProc(void)\n{')
assert 'memset(&vktaa, 0, sizeof(vktaa));' in shutdown
viewport = function(vk, 'void VK_SetupViewPortProjection(')
squeeze = viewport[viewport.index('r_refdef.m_projection_view[2+4*0] *='):viewport.index('if (speedblur.capture')]
assert viewport.index(squeeze) < viewport.index('VK_TAA_SetupView();')

fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <math.h>
#define bound(low,x,high) fminf(high, fmaxf(low,x))
typedef bool qboolean;
static struct { float m_projection_std[16], m_projection_view[16], m_view[16]; } r_refdef;
typedef int shader_t;
static struct { float vmdepth, fardepth, jx, jy; double curpv[16], curpvfar[16]; bool curpvset; shader_t *shader[2][2]; } vktaa;
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#define SUF_NONE 0
static int registers, expected;
static shader_t shaders[8];
static const char *va(const char *fmt, ...)
{
    static char text[2][256]; static int next;
    char *result = text[next ^= 1];
    va_list args; va_start(args,fmt); vsnprintf(result,256,fmt,args); va_end(args);
    return result;
}
static shader_t *R_RegisterShader(const char *name, int flags, const char *script)
{
    const char *names[] = {"fte_taa0", "fte_taa1", "fte_taams0", "fte_taams1"};
    assert(flags == 0 && !strcmp(name, names[expected%4]));
    assert(strstr(script, expected&2 ? "program ftesurf_taa_ms\n" : "program ftesurf_taa\n"));
    assert(strstr(script, expected&1 ? "$rt:rt/$taa0" : "$rt:rt/$taa1"));
    registers++;
    return &shaders[expected];
}
''' + function((engine / 'common/mathlib.c').read_text(), 'void Matrix4x4_CM_Projection_Offset(') + \
    function((engine / 'client/render.h').read_text(), 'static inline float R_ViewmodelDepthLimit(') + \
    function(vk, 'static void VK_TAA_MatMul(') + function(vk, 'static void VK_TAA_SetupView(') + \
    function(vk, 'static shader_t *VK_TAA_Shader(') + r'''
static float depth(const float *p, float distance)
{
    // ftetransform maps GL clip z to (z+w)/2 before the perspective divide.
    float z = p[14] - distance*p[10], w = p[15] - distance*p[11];
    return (z+w)/(2*w);
}
int main(void)
{
    for (int generation=0; generation<2; generation++) {
        memset(&vktaa, 0, sizeof(vktaa));
        for (int frame=0; frame<10000; frame++) {
            expected = generation*4 + frame%4;
            assert(VK_TAA_Shader(!!(frame&2),frame&1) == &shaders[expected]);
        }
        assert(registers == 4*(generation+1));
    }
    float *world = r_refdef.m_projection_std, *weapon = r_refdef.m_projection_view;
    for (int i=0; i<16; i+=5) r_refdef.m_view[i] = 1;
    for (int far=0; far<=4096; far+=4096) {
        Matrix4x4_CM_Projection_Offset(world,-45,45,-30,30,2,far,false);
        Matrix4x4_CM_Projection_Offset(weapon,-32,32,-24,24,2,far,false);
''' + squeeze + r'''
        vktaa.jx = .001f; vktaa.jy = -.002f;
        VK_TAA_SetupView();
        assert(vktaa.curpvset && vktaa.curpv[8] == 0 && weapon[8] == vktaa.jx);
        assert(depth(weapon,20) > .3333f); // the old cutoff missed the held weapon
        assert(depth(weapon,20) < vktaa.vmdepth && depth(weapon,96) < vktaa.vmdepth);
        assert(depth(world,8) > vktaa.vmdepth && depth(world,20) > vktaa.vmdepth);
        assert(fabsf(vktaa.fardepth - depth(world,1024)) < 1e-6f);
        assert(fabsf(vktaa.vmdepth - depth(weapon,1e7f)) < 1e-6f); // not a fixed 2/3 either
    }
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'taa_viewmodel'
    subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-x', 'c', '-', '-lm', '-o', exe], input=fixture, text=True, check=True)
    subprocess.run([exe], check=True)
print('PASS: Vulkan TAA holds the viewmodel, not the wall; both far planes, jitter, depth variants, history and reload')
