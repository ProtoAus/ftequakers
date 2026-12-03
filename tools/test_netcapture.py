#!/usr/bin/env python3
"""Compile the production capture recorder against a controlled clock."""
from pathlib import Path
import os
import subprocess
import tempfile

RECORDER = Path(__file__).resolve().parents[1] / 'engine/client'
FIXTURE = r'''
#include <assert.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
typedef enum {false, true} qboolean;
#define min(a,b) ((a)<(b)?(a):(b))
#define max(a,b) ((a)>(b)?(a):(b))
#define ca_active 1
#define CP_QUAKEWORLD 1
#define UPDATE_MASK 63
#define Q_snprintfz snprintf
static struct {
    int state, protocol, demoplayback;
    struct { int incoming_sequence, outgoing_sequence, bytesin, bytesout, remote_address; } netchan;
} cls;
static struct { int lastackedmovesequence; struct {float latency;} outframes[64]; double gametime; } cl;
static double time_now;
static double Sys_DoubleTime(void) { return time_now; }
static float NG_Tick(void) { return .015f; }
static int NET_IsLoopBackAddress(const int *a) { return *a; }
static const char *va(const char *fmt, ...)
{
    static char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    return b;
}
static void Q_strncatz(char *dst, const char *src, size_t n)
{
    strncat(dst, src, n - strlen(dst) - 1);
}
#include "cl_netcapture.inc"
int main(void)
{
    const char *s;
    int i;
    time_now = 200;
    assert(!strcmp(CL_NetCapture_Query(1), "unavailable"));
    cls.state = ca_active;
    cls.protocol = CP_QUAKEWORLD;
    cls.netchan.remote_address = 1;
    assert(!strcmp(CL_NetCapture_Query(1), "unavailable"));
    cls.netchan.remote_address = 0;
    cls.demoplayback = 1;
    assert(!strcmp(CL_NetCapture_Query(1), "unavailable"));
    cls.demoplayback = 0;
    cls.netchan.incoming_sequence = 50;
    cls.netchan.outgoing_sequence = 54;
    assert(!strcmp(CL_NetCapture_Query(1), "recording"));
    // An eight-sequence jump with four choked and three unexplained.
    time_now += .025;
    cls.netchan.incoming_sequence += 8;
    cls.netchan.bytesin = 123;
    cl.lastackedmovesequence = 55;
    cl.outframes[55].latency = .175f;
    CL_NetCapture_Choke(4);
    CL_NetCapture_Packet();
    assert(nc.bin[0].gap == 3 && nc.bin[0].choke == 4 && nc.bin[0].rtts == 1);
    // A new packet with no new ACK does not resample RTT. A surplus choke
    // report does not double count the gap or spill into the next packet.
    time_now += .015;
    cls.netchan.incoming_sequence += 2;
    CL_NetCapture_Choke(9);
    CL_NetCapture_Packet();
    assert(nc.bin[0].gap == 3 && nc.bin[0].choke == 5 && nc.bin[0].rtts == 1);
    CL_NetCapture_Frame(time_now, false);
    cls.netchan.outgoing_sequence += 3;
    cls.netchan.bytesout = 456;
    time_now += .061;
    CL_NetCapture_Frame(time_now, false);
    CL_NetCapture_Prediction(time_now, .010);
    assert(nc.bin[0].out == 3 && nc.bin[0].slow25 == 1 && nc.bin[0].slow50 == 1);
    time_now += .070;
    CL_NetCapture_Frame(time_now, true);
    assert(nc.bin[0].slow50 == 1 && nc.bin[0].idle > 69);
    time_now = 210;
    CL_NetCapture_Frame(time_now, true);
    assert(nc.bin[5].in == 0 && nc.bin[5].readmax > 9950);
    time_now = 229.99;
    assert(!strcmp(CL_NetCapture_Query(0), "recording"));
    time_now = 230;
    cls.netchan.bytesout += 900;
    CL_NetCapture_Frame(time_now, false);
    assert(!CL_NetCapture_Active());
    s = CL_NetCapture_Query(0);
    assert(!CL_NetCapture_Active() && strstr(s, "123 B in / 456 B out"));
    assert(strstr(s, " 0: 2 3 3 5 | 1 175.0 175.0"));
    assert(strstr(s, "61.00 61.00 1 1 70 | 1 10.00 10.00"));
    for (i = 0; s[i]; i++) {}
    assert(i < 3200 && strstr(s, "28: 0 0 0 0"));
    CL_NetCapture_Query(1);
    assert(nc.bin[0].in == 0);
    CL_NetCapture_Clear();
    assert(!CL_NetCapture_Active() && !*CL_NetCapture_Query(0));
    puts("net capture: mode, boundaries, gap/choke/RTT, stalls, idle, formatting, clear passed");
}
'''

with tempfile.TemporaryDirectory(prefix='wos-netcapture-') as temp:
    c = Path(temp) / 'capture.c'
    out = Path(temp) / 'capture'
    c.write_text(FIXTURE)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c99', '-Wall', '-Wextra', '-Werror',
                    '-I', str(RECORDER), str(c), '-o', str(out), '-lm'], check=True)
    subprocess.run([str(out)], check=True)
