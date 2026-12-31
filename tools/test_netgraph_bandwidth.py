#!/usr/bin/env python3
"""Compile the HUD's bandwidth row with the real socket-rate sampler."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


engine = Path(__file__).resolve().parents[1] / 'engine'
hud = (engine / 'gl/gl_ngraph.c').read_text()
net = (engine / 'common/net_wins.c').read_text()
row = hud[hud.index('static void NG_FormatBandwidth('):hud.index('static float NG_Width(')]
rates = net[net.index('static void NET_RollRates('):net.index('#ifdef HAVE_CLIENT\n//for demo playback')]
stubs = r'''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#define Q_snprintfz snprintf
enum {NG_BANDWIDTH_IN, NG_BANDWIDTH_OUT};
typedef bool qboolean;
typedef struct {
    unsigned int timemark, packetsin, packetsout, bytesin, bytesout;
    float packetsinrate, packetsoutrate, bytesinrate, bytesoutrate;
} ftenet_connections_t;
static struct { bool demoplayback; ftenet_connections_t *sockets; } cls;
static unsigned int now;
static unsigned int Sys_Milliseconds(void) { return now; }
static char fields[2][192];
static char *va(const char *fmt, ...)
{
    static char buf[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return buf;
}
static void NG_Parse(int line, const char *s)
{
    assert(line == NG_BANDWIDTH_IN || line == NG_BANDWIDTH_OUT);
    snprintf(fields[line], sizeof(fields[line]), "%s", s);
}
'''
checks = r'''
static void check(float bytes, const char *expected)
{
    char label[56];
    NG_FormatBandwidth(label, sizeof(label), bytes);
    if (strcmp(label, expected))
        fprintf(stderr, "%.3f B/s: '%s', expected '%s'\n", bytes, label, expected);
    assert(!strcmp(label, expected));
}
static void check_fields(const char *in, const char *out)
{
    char expected[192];
    snprintf(expected, sizeof(expected), "^xbbbIn: ^xfff%s   ", in);
    assert(!strcmp(fields[NG_BANDWIDTH_IN], expected));
    snprintf(expected, sizeof(expected), "^xbbbOut: ^xfff%s", out);
    assert(!strcmp(fields[NG_BANDWIDTH_OUT], expected));
}
int main(void)
{
    ftenet_connections_t socket = {0};
    check(-1, "--");
    check(NAN, "--");
    check(INFINITY, "--");
    check(0, "0.00 kB/s");
    check(123, "0.12 kB/s");
    check(1000, "1.00 kB/s");
    check(200000, "200.00 kB/s");
    check(1500000, "1500.00 kB/s");

    NG_BuildBandwidth();
    check_fields("--", "--");
    cls.sockets = &socket;
    now = 2000;
    socket.bytesin = 48000;
    socket.bytesout = 8420;
    NG_BuildBandwidth();
    assert(socket.timemark == now && !socket.bytesin && !socket.bytesout);
    check_fields("24.00 kB/s", "4.21 kB/s");
    now += 250;
    NG_BuildBandwidth();
    check_fields("24.00 kB/s", "4.21 kB/s"); /* a text refresh does not clear a live sample */
    now += 1000;
    NG_BuildBandwidth();
    check_fields("0.00 kB/s", "0.00 kB/s");
    cls.demoplayback = true;
    socket.bytesin = 50000;
    now += 2000;
    NG_BuildBandwidth();
    assert(socket.bytesin == 50000);
    check_fields("--", "--");
    puts("net_graph bandwidth: rates, direction, idle, and demo checks passed");
}
'''
with tempfile.TemporaryDirectory(prefix='netgraph-bandwidth-') as tmp:
    root = Path(tmp)
    (root / 'test.c').write_text(stubs + rates + row + checks)
    subprocess.run([*shlex.split(os.getenv('CC', 'cc')), '-std=c99', '-Wall', '-Wextra', '-Werror',
                    'test.c', '-lm', '-o', 'test'], cwd=root, check=True)
    subprocess.run([root / 'test'], cwd=root, check=True)
