#!/usr/bin/env python3
"""Compile the actual net_graph packet recorder with transport/rendering stubs."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source', type=Path,
                    default=Path(__file__).resolve().parents[1] / 'engine/gl/gl_ngraph.c')
ns = parser.parse_args()
source = ns.source.read_text()
# Keep the real ring, reset/sequence logic and sample callbacks. Rendering and
# tick/ping values aren't under test; accepted packets come from the fake netchan.
start = source.index('#define NG_RING')
end = source.index('static const char *NG_Colour', start)
chunk = source[start:end]
start = chunk.index('static float NG_Tick')
end = chunk.index('static void NG_Push', start)
chunk = chunk[:start] + 'static float NG_Tick(void) { return 0.015f; }\n' + chunk[end:]
stubs = r'''
#include <math.h>
#include <stdio.h>
#include <string.h>
#define min(a,b) ((a)<(b)?(a):(b))
#define max(a,b) ((a)>(b)?(a):(b))
#define bound(lo,x,hi) max(lo,min(x,hi))
#define UPDATE_MASK 63
#define ca_connected 2
#define false 0
#define true 1
typedef int qboolean;
typedef unsigned short conchar_t;
typedef float vec2_t[2], vec4_t[4];
typedef struct {float latency;} outframe_t;
static struct {int ival;} net_graph = {1};
static struct {int state, demoplayback; struct {int incoming_sequence;} netchan;} cls = {2, 0, {0}};
static struct {int lastackedmovesequence; outframe_t outframes[64]; double gametime;} cl;
static double realtime;
static double Sys_DoubleTime(void) { return realtime; }
'''
checks = r'''
static int failures;
static void recv(int seq, int choke, double at)
{
    cls.netchan.incoming_sequence = seq;
    realtime = at;
    CL_NetGraph_Choke(choke);
    CL_NetGraph_Packet();
}
static void expect(const char *name, const char *expected)
{
    char actual[NG_RING+1];
    unsigned int i, n = min(ng.n, NG_RING);
    for (i = 0; i < n; ++i)
        actual[i] = "PLC"[ng.col[(ng.n - n + i) & (NG_RING-1)].kind];
    actual[n] = 0;
    int pass = !strcmp(actual, expected);
    printf("%s %s (%s expected %s)\n", pass ? "PASS" : "FAIL", name, actual, expected);
    failures += !pass;
    ng.active = false;
}
int main(void)
{
    recv(10,0,1); recv(11,0,1.015); expect("clean", "PP");
    recv(10,0,1); recv(13,0,1.045); expect("loss only", "PLLP");
    recv(10,0,1); recv(13,2,1.045); expect("choke only", "PCCP");
    recv(10,0,1); recv(14,2,1.060); expect("mixed", "PLCCP");
    recv(10,0,1); recv(12,4,1.030); expect("bound to sequence gap", "PCP");
    recv(10,0,1); recv(11,4,1.015); recv(12,0,1.030); expect("stale choke not carried", "PPP");
    recv(10,0,1); recv(13,-1,1.045); expect("negative count cannot create loss", "PLLP");
    recv(10,0,1); recv(77,3,1.045); expect("large gap resets", "P");
    recv(10,0,1); recv(13,2,4); expect("stall resets", "P");
    return !!failures;
}
'''
with tempfile.TemporaryDirectory(prefix='netgraph-choke-') as tmp:
    root = Path(tmp)
    (root / 'test.c').write_text(stubs + chunk + checks)
    subprocess.run([*shlex.split(os.getenv('CC', 'cc')), '-std=c99', '-Wall', '-Wextra', '-Werror',
                    'test.c', '-lm', '-o', 'test'], cwd=root, check=True)
    raise SystemExit(subprocess.run([root / 'test'], cwd=root).returncode)
