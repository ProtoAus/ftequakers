#!/usr/bin/env python3
"""Check the two shipping look paths, including frame handoff and large turns, without a GPU."""
from pathlib import Path
import re
import subprocess
import tempfile

engine = Path(__file__).resolve().parents[1] / 'engine'
core = (engine / 'client/r_latewarp.c').read_text()
src = (engine / 'gl/gl_latewarp2.c').read_text()
shared = re.search(r'^float LateWarp_Look\(.*?^}', core, re.S | re.M)[0]
look = re.search(r'^float LW2_Look\(.*?^}', src, re.S | re.M)[0]
program = r'''
#include <math.h>
#include <assert.h>
#include <stdio.h>
#define bound(a,b,c) ((b)<(a)?(a):((b)>(c)?(c):(b)))
typedef struct {float minpitch,maxpitch,viewpitch,pitchpercount,yawpercount,debugturn[2];} latewarp_snap_t;
''' + shared + '\n' + look + r'''
int main(void) {
    latewarp_snap_t s = {-70,80,0,0.5f,-0.5f,{0,0}};
    double total[2]={-4,0},consumed[2]={0};
    float p,y;
    assert(LW2_Look(&s,total,consumed,&p,&y)==2 && p==0 && y==2);
    total[0]=-64; total[1]=48;
    assert(LW2_Look(&s,total,consumed,&p,&y)==40 && p==24 && y==32);
    total[0]=-1620;
    LW2_Look(&s,total,consumed,&p,&y);
    assert(y==810 && p==24);
    // New frame consumed the whole turn. No lag correction, even on the first presentation.
    consumed[0]=total[0]; consumed[1]=total[1];
    assert(!LW2_Look(&s,total,consumed,&p,&y) && !p && !y);
    total[0]+=360; total[1]+=240; s.viewpitch=79;
    LW2_Look(&s,total,consumed,&p,&y);
    assert(p==1 && y==-180);
    p=-300; y=-720;
    LateWarp_Look(0,-70,80,&p,&y);
    assert(p==-70 && y==-720);
    p=0; y=INFINITY;
    assert(!LateWarp_Look(0,-70,80,&p,&y) && !p && !y);
    puts("uncapped turn and handoff: small, combined 40 degrees, 810 degrees, reversed yaw, game pitch endpoints OK");
}
'''
with tempfile.TemporaryDirectory(prefix='latewarp2-handoff-') as tmp:
    c, exe = Path(tmp) / 'handoff.c', Path(tmp) / 'handoff'
    c.write_text(program)
    subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', str(c), '-lm', '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
