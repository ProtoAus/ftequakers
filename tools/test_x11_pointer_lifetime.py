#!/usr/bin/env python3
"""Exercise the engine's XI2 motion and hierarchy handlers against a fake device list.

Requires C99 and XInput2 headers. Never connects to an X server or sends input.
"""
import argparse
from pathlib import Path
import subprocess


PRE = r'''
#include <X11/extensions/XInput2.h>
#include <float.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
typedef bool qboolean;
#define countof(a) (sizeof(a)/sizeof(*(a)))
#define Z_Malloc(bytes) calloc(1, bytes)
#define Z_Free free
#define Con_DPrintf(...) ((void)0)
#define DEVID_UNSET (-1)
#define XIM_XI2 1
static int x11_input_method = XIM_XI2, mouse_grabbed = 1;
static int in_rawmice_live, in_rawkbd_live, in_rawpath_live, in_raw_injected = -1;
static struct {int pixelwidth, pixelheight;} vid;
static Display *vid_dpy = (Display *)1;
static int delivered;
static void IN_MouseMove(int id, int absolute, double x, double y, double a, double b) { ++delivered; }
'''

POST = r'''
static XIDeviceInfo devices[] = {
    {.deviceid=4, .name="Virtual core XTEST pointer", .use=XISlavePointer, .enabled=True},
    {.deviceid=5, .name="A", .use=XISlavePointer, .enabled=True},
    {.deviceid=6, .name="B", .use=XISlavePointer, .enabled=True}
};
static int listed = 3, query_ok = 1;
static XIDeviceInfo *query(Display *display, int id, int *n) {
    if (!query_ok) return NULL;
    if (id == XIAllDevices) { *n = listed; return devices; }
    for (int i = 0; i < listed; ++i)
        if (devices[i].deviceid == id) { *n = 1; return &devices[i]; }
    return NULL;
}
static void release(XIDeviceInfo *unused) {}
static void change(int id, int flags) {
    XIHierarchyInfo info = {.deviceid=id, .flags=flags};
    XIHierarchyEvent ev = {.num_info=1, .info=&info};
    dispatch(XI_HierarchyChanged, &ev);
}
static int motion(int id, unsigned char mask) {
    int before = delivered;
    double value = 3;
    XIRawEvent ev = {.deviceid=id, .sourceid=id, .valuators={1, &mask, &value}, .raw_values=&value};
    dispatch(XI_RawMotion, &ev);
    return delivered - before;
}
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAILED line %d: %s\n", __LINE__, #x); return 1; } } while (0)
int main(void) {
    xi2.pXIQueryDevice = query;
    xi2.pXIFreeDeviceInfo = release;
    change(5, XISlaveAdded);
    CHECK(in_rawmice_live == 2 && in_rawpath_live == 1);
    motion(5, 4);                           /* scroll isn't movement */
    CHECK(motion(4, 1) == 1);
    CHECK(motion(5, 1) == 1 && motion(6, 2) == 1);
    CHECK(motion(4, 1) == 0);
    listed = 2; change(6, XISlaveRemoved); /* A still matters */
    CHECK(in_rawmice_live == 1 && motion(4, 1) == 0);
    query_ok = 0; change(9, XISlaveAdded);
    query_ok = 1; change(9, XISlaveRemoved);
    CHECK(motion(4, 1) == 0);
    listed = 1; change(5, XISlaveRemoved);
    CHECK(in_rawmice_live == 0 && in_rawpath_live == 1);
    CHECK(motion(4, 1) == 1);               /* last moved pointer gone */
    CHECK(in_raw_injected == 5);            /* taken and ignored reports both counted */
    listed = 3; change(5, XISlaveAdded);
    CHECK(motion(4, 1) == 1 && motion(5, 1) == 1);
    devices[1].name = "replacement";        /* new list already reuses the id */
    change(5, XISlaveRemoved);
    CHECK(motion(4, 1) == 1);
    motion(6, 2); devices[2].enabled = False; change(6, XIDeviceDisabled);
    CHECK(motion(4, 1) == 1);
    devices[2].enabled = True; change(6, XIDeviceEnabled);
    CHECK(motion(4, 1) == 1 && motion(6, 1) == 1 && motion(4, 1) == 0);
    query_ok = 0; change(6, XISlaveDetached);
    query_ok = 1; change(6, XISlaveAttached);
    CHECK(motion(4, 1) == 1);
    free(xi2.deviceinfo);
    puts("PASS XI2: motion, scrolling, unrelated and failed queries, last removal, reused id, disable, reconnect");
    return 0;
}
'''


def unit(text):
    def section(start, stop):
        at = text.index(start)
        return text[at:text.index(stop, at)]
    # The client can build without XInput2.h. Compare the local event layout
    # and constants with the system definitions used to generate the events.
    abi = ''
    if 'XIHierarchyInfo' in text:
        abi = section('#define XISlaveRemoved', '#define XI_RawButtonPress').replace('XI', 'LocalXI')
        for flag in ('XISlaveRemoved', 'XISlaveDetached', 'XIDeviceDisabled'):
            abi += f'typedef char check_{flag}[Local{flag} == {flag} ? 1 : -1];\n'
        for kind, fields in [('XIHierarchyInfo', ('deviceid', 'flags')), ('XIHierarchyEvent', ('num_info', 'info'))]:
            abi += f'typedef char check_{kind}[sizeof(Local{kind}) == sizeof({kind}) ? 1 : -1];\n'
            for f in fields:
                abi += f'typedef char check_{kind}_{f}[offsetof(Local{kind}, {f}) == offsetof({kind}, {f}) ? 1 : -1];\n'
    xi2 = text.rindex('static struct\n{', 0, text.index('void *libxi;'))
    return (PRE + abi + text[xi2:text.index('static qboolean XI2_Init(', xi2)]
            + section('static qboolean x11_relseen;', '/*----')
            + 'static void dispatch(int type, void *data) { XEvent event; event.xcookie.data=data; switch(type) {\n'
            + section('case XI_RawMotion:', 'default:') + '}}\n' + POST)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, default=Path(__file__).resolve().parents[1] / 'engine/gl/gl_vidlinuxglx.c')
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--cc', default='cc')
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    src = args.out / 'xi2.c'
    exe = args.out.resolve() / 'xi2'
    src.write_text(unit(args.source.read_text()))
    # The upstream XI2 handler advances a cooked-value pointer but uses only raw values.
    subprocess.run([args.cc, '-std=c99', '-Wall', '-Werror', '-Wno-unused-but-set-variable',
                    '-O2', str(src), '-o', str(exe)], check=True)
    return subprocess.run([str(exe)]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
