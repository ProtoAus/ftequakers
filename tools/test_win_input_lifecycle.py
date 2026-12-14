#!/usr/bin/env python3
"""Run in_win.c's key-clear and late-touchpad paths with synthetic Linux C99 adapters.

Use --source path/to/in_win.c for an alternate checkout. This tests state transitions,
not Windows event delivery, thread ordering or physical devices.
"""
import argparse
import hashlib
from pathlib import Path
import re
import subprocess


def production(text):
    def function(name):
        # First definition: the USINGRAWINPUT branch, not the fallback stub.
        match = re.search(r"^(?:static )?(?:void|int|qboolean) " + name +
                          r"\([^;\n]*\)\n\{.*?^\}", text, re.M | re.S)
        if not match:
            raise ValueError(f"missing in_win.c definition: {name}")
        return match.group()

    names = ["KeyboardControl", "IsRDPDevice", "HandleValid", "Refuse", "PadReleases",
             "PadRegister", "PadDeRegister", "MouseRegisterFlags", "MouseRegister",
             "AddPad", "PadRead"]
    if "INS_RawInput_InitPadMouse(" in text:  # absent on the pre-fix control
        names.insert(0, "InitPadMouse")
    if "INS_RawInput_PadHandoff(" in text:
        names.append("PadHandoff")
    bodies = [function("INS_KeySource"), *(function("INS_RawInput_" + n) for n in names)]

    # Only the touchpad enumeration and handle-less mouse branches need adapters.
    enum = function("INS_EnumerateDevices")
    pad = enum[enum.index("\tif (rawpadcount > 0)"):enum.index("\tif (nohandlemouse.numbuttons)")]
    mouse = function("INS_RawInput_MouseRead")
    route = mouse[mouse.index("\t\t\tif (!raw->header.hDevice)"):
                  mouse.index("\t\t\telse\n\t\t\t\tin_raw_unenum++")]
    extra = mouse[mouse.index("\t// extra buttons\n"):mouse.rindex("\n}")]
    if not pad or not route or not extra:
        raise ValueError("missing touchpad branch")
    return "\n".join(bodies + ["static void enumerate_pad(void) {", pad, "}",
                               "static void extra_buttons(mouse_t *mouse) { int j, tbuttons;", extra, "}",
                               "static mouse_t *routed; static void route(void) { mouse_t *mouse = NULL;",
                               route, "routed = mouse; }",
                               "static mouse_t *route_motion(void) { routed = NULL; route(); return routed; }"])


HARNESS = r'''
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); ++failures; } } while (0)
#define countof(a) (sizeof(a)/sizeof((a)[0]))
#define RAW_PUBLISH() ((void)0)
#define RAW_ACQUIRE() ((void)0)
#define Con_DPrintf(...) ((void)0)
#define Q_strncpyz(dst, src, n) snprintf(dst, n, "%s", src)
#define DEVID_UNSET (-1)
#define MAX_RI_DEVICE_SIZE 512
#define RAWPAD_WINDOW 0.5
#define RI_RAWBUTTON_MASK 0x3e0
#define RI_MOUSE_WHEEL 0x400

typedef int qboolean, LPARAM;
typedef unsigned DWORD;
typedef struct { const char *name; int page, usage; } Device, *HANDLE;
typedef struct { int usUsagePage, usUsage; DWORD dwFlags; void *hwndTarget; } RAWINPUTDEVICE;
typedef struct { unsigned cbSize, dwType; struct { int usUsagePage, usUsage; } hid; } RID_DEVICE_INFO;
typedef struct {
    struct { int dwType; HANDLE hDevice; } header;
    struct { struct { int lLastX, lLastY, usFlags, usButtonFlags, ulRawButtons; } mouse; } data;
} RAWINPUT;
typedef struct { char sysname[512]; int qdeviceid, numbuttons, oldbuttons, held, rawdown; } mouse_t;
typedef struct { unsigned char held[32]; } keyboard_t;
enum { RIM_TYPEMOUSE, RIM_TYPEKEYBOARD, RIM_TYPEHID, RIDI_DEVICEINFO, RIDI_DEVICENAME };
enum { RIDEV_REMOVE=1, RIDEV_NOLEGACY=48, RIDEV_APPKEYS=1024, RIDEV_NOHOTKEYS=512, RIDEV_DEVNOTIFY=8192 };
static RAWINPUT packet, *raw;
static mouse_t padmouse, rawmice[1], nohandlemouse;
int rawbuttondown[5];
double rawbuttontime[5];
static int ups, pad_ups, btn_reports;
static struct { int activeapp; } vid = {1};
enum { K_MOUSE1 = 100, SRCK_RAWBTN = 1, SRC_NOHANDLE = 2 };
void IN_KeyEvent(int id, int down, int key, int code) {
    CHECK((id == 3 || id == 7) && !down && key >= K_MOUSE1 && key < K_MOUSE1 + 16 && !code);
    if (id == 7) pad_ups |= 1 << (key - K_MOUSE1);
    else ups |= 1 << (key - K_MOUSE1);
}
static keyboard_t rawkbd[1], nohandlekbd;
static int rawmicecount, rawkbdcount, rawinput_quiesced, rawinput_readdepth;
static double now = 1, rawpad_lasttime = -1;
static double Sys_DoubleTime(void) { return now; }

// Source observations are local counters; no OS messages or hooks.
typedef enum { RAWKBD_REMOVE, RAWKBD_OPTIN, RAWKBD_OBSERVE, RAWKBD_CLEARHELD, RAWKBD_QUIESCE, RAWKBD_RESUME } rawkbdop_t;
enum { GUARD_TOUCH=2, GUARD_KEYS=4, SRCK_KEYS=0 };
static int keysrc_held[256], rawkey_rawheld[256], rawkey_legheld[256], rawkey_nuppending;
static double rawkey_uptime[256], rawkey_uppending[256];
static int rawkbd_observe, rawkbd_nolegacy, in_raw_legacykey, in_raw_kbdnohandle, taken;
static int INS_CheckedSource(int guard) { CHECK(guard == GUARD_KEYS); return 1; }
static void INS_SourceTaken(int kind, int from) {
    if (kind == SRCK_RAWBTN) { CHECK(from == SRC_NOHANDLE); ++btn_reports; }
    else { CHECK(kind == SRCK_KEYS && from == 1); ++taken; }
}
#define INS_RawKeyExpire(t) ((void)(t))
#define INS_RawKeyReset() ((void)0)
#define INS_RawInput_KeyObserveAvailability() ((void)0)

static HANDLE rawpad[4], rawrefused[16];
static int rawpadcount, rawrefusedcount, rawpad_registered, rawmouse_registered, rawmouse_nolegacy;
static int rawhot_mice, rawhot_rdp, rawrdp_bound, in_raw_nolegacy_live, in_rawpads_live;
static int in_raw_padreports, in_raw_padoff, in_raw_touchpad, in_raw_padrelease, guard_applied, rawmouse_moved;
static int padbuttondown[5], padbtn_up[5]={2,8,32,128,512}, padbtn_down[5]={1,4,16,64,256};
static int mouse_calls, pad_calls, removals, info_calls, name_calls, changes, listed;
static bool accept_mouse = true, accept_pad = true;
static int registration(const RAWINPUTDEVICE *r, unsigned count, unsigned size) {
    CHECK(count == 1 && size == sizeof(*r) && !r->hwndTarget);
    if (r->usUsagePage == 1 && r->usUsage == 2) {
        ++mouse_calls;
        return accept_mouse;
    }
    CHECK(r->usUsagePage == 13 && r->usUsage == 5);
    if (r->dwFlags == RIDEV_REMOVE) { ++removals; return 1; }
    CHECK(r->dwFlags == 0);
    ++pad_calls;
    return accept_pad;
}
static int device_info(HANDLE h, unsigned cmd, void *out, int *size) {
    if (cmd == RIDI_DEVICEINFO) {
        RID_DEVICE_INFO *info = out;
        CHECK(*size == (int)sizeof(*info) && info->cbSize == sizeof(*info));
        ++info_calls;
        info->dwType = RIM_TYPEHID;
        info->hid.usUsagePage = h->page;
        info->hid.usUsage = h->usage;
        return sizeof(*info);
    }
    CHECK(cmd == RIDI_DEVICENAME);
    ++name_calls;
    return snprintf(out, *size, "%s", h->name);
}
static int (*_RRID)(const RAWINPUTDEVICE *, unsigned, unsigned) = registration;
static int (*_GRIDIA)(HANDLE, unsigned, void *, int *) = device_info;
void IN_DeviceChange(int added, const char *type, int id, int count, const char *name) {
    CHECK(added && !strcmp(type, "touchpad") && id == DEVID_UNSET && count == 1);
    CHECK(!strcmp(name, "pad-one") && rawpadcount == 1 && in_rawpads_live == 1);
    ++changes;
}
static void *ctx;
static void callback(void *context, const char *type, const char *name, int *id) {
    CHECK(context == ctx && !strcmp(type, "touchpad") && !strcmp(name, "pad-one"));
    CHECK(id == &padmouse.qdeviceid);
    ++listed;
}
static mouse_t *INS_RawInput_NoHandle(void) { CHECK(false); return NULL; }

/*PRODUCTION*/

static void keys(int sc, RAWINPUT *buffer) {
    raw = buffer;
    taken = 0;
    INS_KeySource(true, sc << 16);
    CHECK(taken == 1 && keysrc_held[sc]);
    INS_KeySource(true, sc << 16);
    CHECK(taken == 1);
    rawkey_legheld[sc] = 1;
    CHECK(INS_RawInput_KeyboardControl(RAWKBD_CLEARHELD) == 0);
    CHECK(!rawkey_legheld[sc] && !keysrc_held[sc]);
    INS_KeySource(true, sc << 16);
    CHECK(taken == 2);
    printf("raw buffer %s: presses counted after press/repeat/clear/press = %d\n", raw ? "on" : "off", taken);
}
static void report(HANDLE h) {
    raw->header.dwType = RIM_TYPEHID;
    raw->header.hDevice = h;
    INS_RawInput_PadRead();
}
int main(void) {
    Device wrong = {"not-pad",13,4}, first = {"pad-one",13,5}, second = {"pad-two",13,5};
    keys(30, NULL);
    keys(31, &packet);

    // Raw mice disabled, then mouse registration refused (including its fallback).
    CHECK(!INS_RawInput_MouseRegister() && mouse_calls == 1 && !pad_calls);
    rawhot_mice = true;
    accept_mouse = false;
    CHECK(INS_RawInput_MouseRegister() == 1 && mouse_calls == 3 && !pad_calls);
    accept_mouse = true;
    accept_pad = false;
    CHECK(!INS_RawInput_MouseRegister() && pad_calls == 1 && !rawpad_registered);
    report(&first);
    CHECK(!info_calls && !rawpadcount && !in_rawpads_live && !in_raw_padreports);

    accept_pad = true;
    CHECK(!INS_RawInput_MouseRegister() && pad_calls == 2 && rawpad_registered);
    enumerate_pad();
    CHECK(!listed && !changes && !rawpadcount && !in_rawpads_live);
    printf("zero pads: subscriptions attempted=%d registered=%d live=%d listed=%d\n",
           pad_calls, rawpad_registered, in_rawpads_live, listed);
    // Exercise the late-binding unit even on a control that skipped subscription.
    if (!rawpad_registered) INS_RawInput_PadRegister();
    report(&wrong);
    CHECK(info_calls == 1 && !name_calls && !rawpadcount && !changes && !in_raw_padreports);
    report(&first);
    CHECK(name_calls == 1 && rawpadcount == 1 && rawpad[0] == &first && in_rawpads_live == 1);
    CHECK(changes == 1 && !strcmp(padmouse.sysname, first.name));
    CHECK(padmouse.qdeviceid == DEVID_UNSET && padmouse.numbuttons == 16);
    CHECK(in_raw_padreports == 1 && rawpad_lasttime == now);
    padmouse.qdeviceid = 7;
    ++now;
    report(&first);
    CHECK(rawpadcount == 1 && name_calls == 1 && changes == 1 && in_raw_padreports == 2);
    report(&second);
    enumerate_pad();
    CHECK(name_calls == 2 && rawpadcount == 2 && rawpad[0] == &first && rawpad[1] == &second);
    CHECK(in_raw_padreports == 3 && rawpad_lasttime == now && listed == 1 && changes == 1);
    CHECK(padmouse.qdeviceid == 7 && !strcmp(padmouse.sysname, first.name) && padmouse.numbuttons == 16);
    printf("late pads: collections=%d reports=%d changes=%d listed=%d id=%d buttons=%d\n",
           rawpadcount, in_raw_padreports, changes, listed, padmouse.qdeviceid, padmouse.numbuttons);

    raw->header.dwType = RIM_TYPEMOUSE;
    raw->header.hDevice = NULL;
    raw->data.mouse.lLastX = 1;
    raw->data.mouse.usButtonFlags = padbtn_down[0];
    CHECK(route_motion() == NULL && !in_raw_touchpad && !padbuttondown[0]); // legacy fallback
    raw->data.mouse.usButtonFlags = 0;
    rawmicecount = 1;
    guard_applied = GUARD_TOUCH; // touchpad opted out
    CHECK(route_motion() == NULL && in_raw_padoff == 1 && !in_raw_touchpad);
    guard_applied = 0;
    CHECK(route_motion() == &padmouse && in_raw_touchpad == 1);

    // A drag started before first contact. Release its button on the old id,
    // without losing simultaneous pad motion or a new button on the pad.
    nohandlemouse.qdeviceid = 3;
    nohandlemouse.numbuttons = 16;
    nohandlemouse.rawdown = nohandlemouse.held = rawbuttondown[0] = 1;
    raw->data.mouse.usButtonFlags = padbtn_up[0];
    raw->data.mouse.lLastX = 0;
    CHECK(!route_motion() && !nohandlemouse.held && !nohandlemouse.rawdown && !rawbuttondown[0]);
    CHECK(ups == 1 && btn_reports == 1 && in_raw_touchpad == 1 && rawbuttontime[0] == now);
    nohandlemouse.held = 2 | 64;
    nohandlemouse.oldbuttons = 64;
    raw->data.mouse.usButtonFlags = padbtn_up[1] | padbtn_down[2];
    raw->data.mouse.lLastX = 2;
    CHECK(route_motion() == &padmouse && raw->data.mouse.lLastX == 2 && padbuttondown[2]);
    CHECK(!nohandlemouse.held && !nohandlemouse.oldbuttons && raw->data.mouse.usButtonFlags == padbtn_down[2]);
    CHECK(ups == (1 | 2 | 64) && btn_reports == 2);

    // Both devices release after the contact window. The pad's late-UP
    // filter must not swallow the other pointer's UP, or pass new motion.
    ups = 0;
    nohandlemouse.held = nohandlemouse.rawdown = 1;
    padmouse.held = padmouse.oldbuttons = 64 | 128;
    ++now;
    raw->data.mouse.ulRawButtons = 128 | 256; // release 7, retain 8, don't start 9
    raw->data.mouse.usButtonFlags = padbtn_up[0] | padbtn_up[2];
    raw->data.mouse.lLastX = 4;
    CHECK(route_motion() == &padmouse && raw->data.mouse.usButtonFlags == padbtn_up[2]);
    CHECK(!padbuttondown[2] && !raw->data.mouse.lLastX && in_raw_padrelease == 1);
    CHECK(ups == 1 && !nohandlemouse.held && !nohandlemouse.rawdown && btn_reports == 3);
    extra_buttons(&padmouse);
    CHECK(pad_ups == 64 && padmouse.oldbuttons == 128 && padmouse.held == 128);
    printf("mixed late release: old id UP mask=%d pad UP mask=%d remaining dx=%d extra UP mask=%d\n",
           ups, raw->data.mouse.usButtonFlags, raw->data.mouse.lLastX, pad_ups);
    raw->data.mouse.usButtonFlags = padbtn_down[1];
    raw->data.mouse.ulRawButtons = 256;
    CHECK(route_motion() == &padmouse && !raw->data.mouse.usButtonFlags && !raw->data.mouse.ulRawButtons);
    extra_buttons(&padmouse);
    CHECK(pad_ups == (64 | 128) && !padmouse.held && !padmouse.oldbuttons && in_raw_padrelease == 2);
    INS_RawInput_PadDeRegister();
    CHECK(removals == 1 && !rawpad_registered);
    ++now;
    report(&first);
    CHECK(in_raw_padreports == 3 && rawpad_lasttime < now);
    printf("touchpad: opted out=%d accepted=%d removals=%d failures=%d\n",
           in_raw_padoff, in_raw_touchpad, removals, failures);
    return failures != 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--source", type=Path,
                        default=Path(__file__).resolve().parents[1] / "engine/client/in_win.c")
    args = parser.parse_args()
    exact = production(args.source.read_text())
    print("in_win.c slices sha256:", hashlib.sha256(exact.encode()).hexdigest(), flush=True)
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    src, exe = out / "win_input_lifecycle.c", out / "win_input_lifecycle"
    src.write_text(HARNESS.replace("/*PRODUCTION*/", exact))
    subprocess.run(["cc", "-std=c99", "-Wall", "-Wextra", "-Werror", src, "-o", exe], check=True)
    return subprocess.run([exe]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
