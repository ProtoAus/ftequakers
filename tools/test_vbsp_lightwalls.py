#!/usr/bin/env python3
"""P2579: a wall may only skip a light trace when the segment crosses a real occluder."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

hl2 = Path(__file__).resolve().parents[1] / 'plugins/hl2'
source = (hl2 / 'mod_vbsp.c').read_text()
load = source[source.index('static void VBSP_BuildOccluderBIH('):source.index('static void VBSP_BuildLightBIH(')]
assert load.index('if (!prv->brushlightopaque[') < load.index('l->type == BIH_BRUSH') < load.index('VBSP_LightWallBox(')
assert 'prv->numlightwalls < VBSP_LIGHTWALL_MAX' in load
assert load.index('VBSP_LightWallBox(') < load.index('VBSP_LightBoxAdd(prv->lightindex, &box);')
assert 'if (prv->lightindex && !prv->numlightwalls)' in load and 'prv->lightindex = NULL;' in load
assert 'rays >= 8 && wl->lamp.kind != MODELLAMP_SURFACE && VBSP_LightWallBlocked(&walls, point, wl->lamp.position, prv->lightwalls, prv->numlightwalls, prv->lightindex, i)' in ' '.join(source.split())
assert 'VBSP_WorldLightTrace(model, point, wl, rays >= 8 && wl->lamp.kind != MODELLAMP_SURFACE ? prv->lightindex : NULL)' in source
trace = source[source.index('static qboolean VBSP_WorldLightTrace('):]	# the prototype of VBSP_WorldLightVisible stands before it
trace = trace[:trace.index('static qboolean VBSP_WorldLightVisible(')]
assert trace.index('funcs.NativeTrace(') < trace.index('VBSP_LightBoxLearn(learn, wl - prv->worldlights, point, end, tr.plane.normal, tr.plane.dist);')
assert '!report && visbits && prv->numlightwalls && hl2_lt_occlusion && hl2_lt_occlusion->ival' in source

fixture = r'''
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define max(a,b) ((a)>(b)?(a):(b))
typedef float vec3_t[3];
typedef bool qboolean;
typedef struct { vec3_t normal; float dist; } mplane_t;
typedef struct { mplane_t *plane; } q2cbrushside_t;
typedef struct { vec3_t absmins, absmaxs; int numsides; q2cbrushside_t *brushside; } q2cbrush_t;
typedef struct { vec3_t mins, maxs; } model_t;
#include "vbsp_lightwalls.h"

// Check the old per-sample search both with and without a trace hint.
#define plain(s,a,b,w,n) VBSP_LightWallBlocked(s,a,b,w,n,NULL,0)

// Independently clip against all six planes, using no tolerance or midpoint.
static bool crosses(const q2cbrush_t *brush, const vec3_t a, const vec3_t b)
{
    double enter=0, leave=1;
    for (int i=0;i<brush->numsides;i++) {
        const mplane_t *p=brush->brushside[i].plane;
        double d0=-p->dist, d1=d0;
        for (int j=0;j<3;j++) { d0+=p->normal[j]*a[j]; d1+=p->normal[j]*b[j]; }
        if (d0>0 && d1>0) return false;
        if (d0>0) enter=fmax(enter,d0/(d0-d1));
        if (d1>0) leave=fmin(leave,d0/(d0-d1));
    }
    return enter<leave;
}
static uint32_t seed=2579;
static float offset(void)
{
    seed=seed*1664525u+1013904223u;
    return (int)(seed>>8)*(2048.0f/16777216.0f)-1024;
}
int main(void)
{
    model_t world={{-32768,-32768,-32768},{32768,32768,32768}};
    mplane_t planes[6]={0}; q2cbrushside_t sides[6];
    q2cbrush_t b={{-512,-512,0},{512,512,4},6,sides};
    struct vbsp_lightwall box;
    for(int i=0;i<6;i++) {
        sides[i].plane=&planes[i];
        planes[i].normal[i/2]=(i&1)?1:-1;
        planes[i].dist=(i&1)?b.absmaxs[i/2]:-b.absmins[i/2];
    }
    assert(VBSP_LightWallBox(&box,&b,&world));
    world.maxs[1]=100; // recursive BIH walk can cull this box, even on a direct crossing
    assert(!VBSP_LightWallBox(&box,&b,&world)); world.maxs[1]=32768;
    planes[3].normal[0]=.001f; assert(!VBSP_LightWallBox(&box,&b,&world)); planes[3].normal[0]=0;
    b.numsides=5; assert(!VBSP_LightWallBox(&box,&b,&world)); b.numsides=6;
    sides[0].plane=&planes[1]; assert(!VBSP_LightWallBox(&box,&b,&world)); sides[0].plane=&planes[0];
    b.absmaxs[0]=520; assert(!VBSP_LightWallBox(&box,&b,&world)); b.absmaxs[0]=512;
    assert(VBSP_LightWallBox(&box,&b,&world));
    vec3_t a={0,0,-8}, z={0,0,8};
    struct vbsp_lightwall_search hits={0};
    assert(!plain(&hits,a,z,&box,1));
    VBSP_LightWallPick(&box,1,a,hits.nearby); assert(plain(&hits,a,z,&box,1));
    z[2]=-1; assert(!plain(&hits,a,z,&box,1)); z[2]=8;
    a[1]=z[1]=511.99f; assert(!plain(&hits,a,z,&box,1));
    a[1]=z[1]=0; z[0]=32769; assert(!plain(&hits,a,z,&box,1));

    struct vbsp_lightbox boxes[20];
    struct vbsp_lightindex index={.boxes=boxes};
    struct vbsp_lightwall small;
    assert(VBSP_LightWallLarge(&box));
    b.absmins[0]=-8; b.absmaxs[0]=8;
    planes[0].dist=planes[1].dist=8;
    assert(VBSP_LightWallBox(&small,&b,&world));
    assert(!VBSP_LightWallLarge(&small));
    VBSP_LightBoxAdd(&index,&small);
    z[0]=0;
    memset(&hits,0,sizeof(hits));
    VBSP_LightBoxLearn(&index,7,a,z,planes[4].normal,NAN);
    assert(!index.hint[7]);
    VBSP_LightBoxLearn(&index,7,a,z,planes[4].normal,0);
    assert(index.hint[7]==1 && VBSP_LightWallBlocked(&hits,a,z,NULL,0,&index,7));
    VBSP_LightBoxLearn(&index,9,z,a,planes[5].normal,4);
    assert(index.hint[9]==1 && VBSP_LightWallBlocked(&hits,z,a,NULL,0,&index,9));
    a[0]=z[0]=10; // same light slot, ray no longer intersects
    assert(!VBSP_LightWallBlocked(&hits,a,z,NULL,0,&index,7+2048));
    a[0]=z[0]=0;
    small.lo[0]+=64; small.hi[0]+=64;
    for(int i=0;i<16;i++) VBSP_LightBoxAdd(&index,&small);
    VBSP_LightBoxLearn(&index,21,a,z,planes[4].normal,0);
    assert(!index.hint[21]); // bounded chain, no spurious hit

    // Five off-axis boxes. The closer sixth one wins the initial pick but
    // every target here misses it. Discover four, then fall back to traces.
    struct vbsp_lightwall bank[6];
    for(int i=0;i<6;i++) {
        bank[i]=box;
        bank[i].lo[0]+=i*1200; bank[i].hi[0]+=i*1200;
    }
    memset(&hits,0,sizeof(hits));
    VBSP_LightWallPick(bank,6,a,hits.nearby);
    assert(hits.nearby[5]==bank);
    for(int j=1;j<=4;j++) {
        z[0]=1920*j; // z=2 at 5/8 of the segment
        for(int i=0;i<7;i++) assert(!plain(&hits,a,z,bank,6));
        assert(plain(&hits,a,z,bank,6));
        assert(hits.numextra==j && hits.extra[j-1]==&bank[j]);
        assert(plain(&hits,a,z,bank,6));
    }
    z[0]=1920*5;
    for(int i=0;i<80;i++) assert(!plain(&hits,a,z,bank,6));
    z[0]=1920; z[1]=2000; assert(!plain(&hits,a,z,bank,6));
    memset(&hits,0,sizeof(hits));
    for(int i=0;i<80;i++) assert(!plain(&hits,a,z,bank,6));
    assert(hits.misses==16 && !hits.numextra);
    unsigned blocked=0;
    for(int axis=0;axis<3;axis++) {
        for(int j=0;j<3;j++) {
            float origin=j==axis ? -30000:29000;
            planes[2*j].dist=-(b.absmins[j]=origin);
            planes[2*j+1].dist=b.absmaxs[j]=origin+(j==axis?1:1024);
        }
        assert(VBSP_LightWallBox(&box,&b,&world));
        memset(&index,0,sizeof(index)); index.boxes=boxes;
        VBSP_LightBoxAdd(&index,&box); index.hint[7]=1;
        for(int i=0;i<50000;i++) {
            for(int j=0;j<3;j++) {
                float mid=.5f*(b.absmins[j]+b.absmaxs[j]);
                a[j]=mid+offset(); z[j]=mid+offset();
            }
            memset(&hits,0,sizeof(hits)); VBSP_LightWallPick(&box,1,a,hits.nearby);
            struct vbsp_lightwall_search alternate={0};
            alternate.misses=7;
            struct vbsp_lightwall_search fresh={0};
            bool learned=plain(&alternate,a,z,&box,1);
            assert(learned==VBSP_LightWallBlocked(&fresh,a,z,NULL,0,&index,7));
            if(learned) {
                assert(crosses(&b,a,z));
                assert(plain(&alternate,z,a,&box,1));
            }
            if (plain(&hits,a,z,&box,1)) {
                assert(learned);
                assert(crosses(&b,a,z)); blocked++;
            }
        }
    }
    assert(blocked>20000);
    printf("PASS: %u proven blockers in 150000 rays, world bounds, grazes, malformed and oblique boxes\n",blocked);
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'walls'
    subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-Wall', '-Wextra', '-Werror', '-O2', '-I', hl2,
                    '-x', 'c', '-', '-lm', '-o', exe], input=fixture, text=True, check=True)
    subprocess.run([exe], check=True)
