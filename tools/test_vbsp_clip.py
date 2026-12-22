#!/usr/bin/env python3
"""Compare the production BSP clip-mask walk with a linear scan of every plane.
No assets or graphics runtime. Run: python3 tools/test_vbsp_clip.py
"""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'plugins/hl2/mod_vbsp.c').read_text()
start = source.index('static inline qboolean VBSP_ClipNode(')
clip = source[start:source.index('\n}', start) + 2]
assert source.count('if (clipflags && !VBSP_ClipNode(node, &clipflags))') == 2
assert '#define MAXFRUSTUMPLANES 7' in (root / 'engine/client/render.h').read_text()
fixture = r'''
#include <stdio.h>
#include <stdbool.h>
#include <assert.h>
typedef bool qboolean;
typedef struct {float minmaxs[6];} mnode_t;
static struct {int frustum[7];} frame,*refdef=&frame;
static struct {int ival;} enabled,*hl2_clipflags=&enabled;
static unsigned int seen;
static int test(const int *p)
{
    unsigned i=p-frame.frustum;
    assert(i<7);
    // Concatenate plane IDs (1..7), detecting duplicates and reordering.
    seen=(seen<<3)|(i+1);
    return *p;
}
#define BOX_ON_PLANE_SIDE(a,b,p) ((void)(a),(void)(b),test(p))
'''
checks = r'''
int main(void)
{
    mnode_t node={{0}};
    unsigned int cases=0;
    // Exhaust every subset of seven planes, every possible box-side return
    // value (even degenerate 0), and both settings of hl2_clipflags.
    for(unsigned sides=0;sides<(1u<<14);sides++) {
        for(unsigned i=0;i<7;i++) frame.frustum[i]=(sides>>(2*i))&3;
        for(enabled.ival=0;enabled.ival<2;enabled.ival++)
        for(unsigned mask=0;mask<128;mask++) {
            bool live=true;
            unsigned old=mask, now=mask;
            seen=0;
            for(unsigned i=0;i<7;i++) {
                if(!(old&(1u<<i))) continue;
                int side=test(frame.frustum+i);
                if(side==2){live=false;break;}
                if(side==1 && enabled.ival) old &= ~(1u<<i);
            }
            unsigned order=seen;
            seen=0;
            assert(VBSP_ClipNode(&node,&now)==live);
            assert(now==old && seen==order);
            cases++;
        }
    }
    printf("PASS: %u ordered plane walks, decisions and descendant masks\n",cases);
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'clip'
    portable = clip.replace('#if defined(__GNUC__) || defined(__clang__)', '#if 0')
    assert portable != clip
    for impl in (clip, portable):
        subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=c99', '-Wall', '-Wextra', '-Werror',
                        '-O2', '-x', 'c', '-', '-o', exe], input=fixture + impl + checks, text=True, check=True)
        subprocess.run([exe], check=True)
