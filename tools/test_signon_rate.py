#!/usr/bin/env python3
"""Exercise the client sign-on rate gate from cl_input.c, including legacy paths."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / 'engine/client/cl_input.c').read_text()
start = source.index('static float CL_SignonRate(void)')
rate = source[start:source.index('void CL_SendCmd (', start)]
call = source.index('if (cls.state < ca_active && !cls.download)', start)
select = source[call:source.index('if (!runningindepphys', call)]

stub = r'''
#include <assert.h>
#include <string.h>
#define min(a,b) ((a)<(b)?(a):(b))
enum { ca_connected, ca_onserver, ca_active, CP_QUAKEWORLD, PHYSMODE_SOURCE, NA_IRC };
static int runningindepphys;
static struct { int state, protocol, download; struct { struct { int type; } remote_address; } netchan; } cls;
enum { MLS_NOTLOADED, MLS_LOADING, MLS_LOADED, MLS_FAILED };
static struct model { int loadstate; } world;
static struct { struct model *worldmodel; int sendprespawn; const char *serverinfo; } cl;
static struct { int physicsmode; } movevars;
static struct { int ival; } cl_fastsignon;
static struct { float value; } cl_netfps;
static const char *InfoBuf_ValueForKey(const char **version, const char *name) {
    assert(!strcmp(name,"*version")); return *version;
}
'''
cases = r'''
int main(void) {
    cl_fastsignon.ival = 1; cl_netfps.value = 100;
    cls.state = ca_onserver; cls.protocol = CP_QUAKEWORLD;
    movevars.physicsmode = PHYSMODE_SOURCE; cl.serverinfo = "FTE test";
    assert(rate(100) == 12.5f);
    cl.worldmodel = &world; assert(rate(100) == 12.5f);
    world.loadstate = MLS_FAILED; assert(rate(100) == 12.5f);
    world.loadstate = MLS_LOADING; assert(rate(100) == 12.5f);
    world.loadstate = MLS_LOADED; cl.sendprespawn = 1; assert(rate(100) == 12.5f);
    cl.sendprespawn = 0; assert(rate(100) == 50);
    cl_netfps.value = 25; assert(rate(25) == 25);
    cl_netfps.value = 10; assert(rate(10) == 12.5f);
    cl_netfps.value = 100;
    cls.download = 1; assert(rate(100) == 100); cls.download = 0;
    cls.state = ca_active; assert(rate(100) == 100);
    cls.state = ca_connected; assert(rate(100) == 12.5f); cls.state = ca_onserver;
    cls.protocol = 0; assert(rate(100) == 12.5f); cls.protocol = CP_QUAKEWORLD;
    movevars.physicsmode = 0; assert(rate(100) == 12.5f); movevars.physicsmode = PHYSMODE_SOURCE;
    cl.serverinfo = "MVDSV"; assert(rate(100) == 12.5f);
    cl.serverinfo = ""; assert(rate(100) == 12.5f); cl.serverinfo = "FTE test";
    runningindepphys = 1; assert(rate(100) == 12.5f); runningindepphys = 0;
    cl_fastsignon.ival = 0; assert(rate(100) == 12.5f); cl_fastsignon.ival = 1;
    assert(rate(100) == 50);
#ifdef IRCCONNECT
    cls.netchan.remote_address.type = NA_IRC; assert(rate(100) == .5f);
#endif
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'signon.exe'
    code = stub + rate + 'static float rate(float wantfps) {\n' + select + 'return wantfps;\n}\n' + cases
    for flags in ([], ['-DIRCCONNECT']):
        subprocess.run(['cc', '-std=c99', '-Wall', '-Wextra', '-Werror', *flags,
                        '-x', 'c', '-', '-o', exe], input=code, text=True, check=True)
        subprocess.run([exe], check=True)
print('PASS: sign-on, rate cap, FTE/Source gates, legacy, IRC, downloads and active play')
