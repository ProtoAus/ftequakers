#!/usr/bin/env python3
"""Exercise the presenter handoff routine from the candidate C source without a GPU."""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / 'engine/gl/gl_latewarp2.c').read_text()
look = re.search(r'static float LW2_Look\(.*?^}', src, re.S | re.M).group(0)
program = '''
#include <math.h>
#include <assert.h>
#include <stdio.h>
#define min(a,b) ((a)<(b)?(a):(b))
#define bound(a,b,c) ((b)<(a)?(a):((b)>(c)?(c):(b)))
typedef int qboolean;
typedef struct {float minpitch,maxpitch,viewpitch,maxdeg;} latewarp_snap_t;
static struct { float handoff[2], lookerror[2]; double lastlook; struct { unsigned capped, smoothed; } stats; } lw2;
''' + look + '''
int main(void) {
    latewarp_snap_t s = {-70,80,0,6};
    float p,y,seen,last;
    double t=10, dt=1./144;
    // Below cap: no smoothing and no artificial lag when a new frame arrives.
    LW2_Look(&s,0,t,0,2,&p,&y);
    assert(p==0 && y==2 && !lw2.stats.capped && !lw2.stats.smoothed);
    LW2_Look(&s,1,t+=dt,0,0,&p,&y);
    assert(p==0 && y==0 && !lw2.stats.capped && !lw2.stats.smoothed);
    // A turn of ten degrees after input drain, but the six-degree limit kept four hidden.
    LW2_Look(&s,0,t+=dt,0,10,&p,&y);
    assert(p==0 && y==6 && lw2.stats.capped==1);
    // Simulation draws the full ten degrees. Compare handoff with the old zero-offset behavior.
    LW2_Look(&s,1,t+=dt,0,0,&p,&y);
    seen=10+y;
    assert(seen>6 && seen<7);
    printf("144Hz handoff: %.3f deg first step instead of 4 deg\\n",seen-6);
    last=seen;
    for(int i=0;i<60;i++) {
        LW2_Look(&s,i%4==0,t+=dt,0,0,&p,&y);
        seen=10+y;
        assert(seen>=last && seen<=10);
        last=seen;
    }
    assert(seen==10);
    // Both axes share the radial cap, and the pitch does not overshoot the game clamp.
    LW2_Look(&s,0,t+=dt,7,7,&p,&y);
    assert(fabsf(hypotf(p,y)-6)<1e-5f);
    s.viewpitch=79;
    LW2_Look(&s,1,t+=dt,1,0,&p,&y);
    assert(s.viewpitch+p<=s.maxpitch);
    // P2368: full supported turn in a single update, without altering smaller deltas.
    // A fresh engagement has no residual handoff from the preceding six-degree case.
    lw2.handoff[0]=lw2.handoff[1]=lw2.lookerror[0]=lw2.lookerror[1]=0;
    s.viewpitch=0; s.maxdeg=30;
    LW2_Look(&s,0,t+=dt,0,0,&p,&y);
    LW2_Look(&s,1,t+=dt,12,16,&p,&y);
    assert(p==12 && y==16);
    LW2_Look(&s,0,t+=dt,24,32,&p,&y);
    assert(p==18 && y==24);
}
'''
with tempfile.TemporaryDirectory(prefix='latewarp2-handoff-') as tmp:
    c, exe = Path(tmp) / 'handoff.c', Path(tmp) / 'handoff'
    c.write_text(program)
    subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', str(c), '-lm', '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
