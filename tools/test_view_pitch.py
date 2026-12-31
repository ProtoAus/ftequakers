#!/usr/bin/env python3
"""Patch 2420: the pitch limits against real view, command, predicted-snap, angle-message and late-warp code.

Extracts those functions (and literal blocks from cl_input.c, cl_parse.c and gl_latewarp2.c) unchanged, compiles them
with the real headers, mathlib.c and the engine's -Os -ffp-contract=off, and runs test_view_pitch.c. The baseline's
copies are renamed Base_. Commands use CL_SendCmd's timing and CL_AccumlateInput's order: clamp, sample, resample, then
CL_FinishMove, which replaces the resampled angles on a command's first frame. Door turns, mouse movement and messages
are synthetic: this does not run the client, a server, QC, a renderer or the late warp's presenter thread.

  python3 tools/test_view_pitch.py                        this tree (must pass)
  python3 tools/test_view_pitch.py --rev 9fa2e9875        a commit (that one must fail)
  python3 tools/test_view_pitch.py --source DIR           another checkout or a deliberately broken copy
  --baseline   the commit that "bit for bit" compares with; move it if CL_ClampPitch is changed on purpose
"""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from test_sourcepractice_predictreset import function as body

ROOT = Path(__file__).resolve().parents[1]
BASELINE = '9fa2e9875'
CLAMP = 'void CL_ClampPitch (int pnum, float frametime)'
HELPER = 'float CL_SignedAngle (float angle)'    # none before Patch 2420
WARP = 'static latewarp_why_t LW_ComputeWarp(float *H)'
FINISH = 'static void CL_FinishMove (usercmd_t *cmd, int pnum)'
# what the baseline defines as well as the tree under test
NAMES = ('CL_ClampPitch CL_FinishMove CL_PushAngleSample CL_AngleAt CL_AngleHistoryFollow CL_ClearAngleHistory '
         'cl_tickprev cl_anghist cl_anghist_head cl_anghist_len Command_Build LW_ComputeWarp predsnap_t predsnaps predsrv '
         'pred_trace_until pred_snap_lastseq PredAngNorm PredAngClose PredAngExact PredAngCompose PredAngTargetClose '
         'CSQC_PredictAngleReset CSQC_PredictAngleFlush CSQC_PredictAngleApplySnap CSQC_PredictAngleCorrectLegacy '
         'CSQC_PredictPortalAngles CSQC_PredictAngleCorrect CSQC_PredictAngleAbsolute').split()
FLAGS = ['-std=gnu11', '-Os', '-ffp-contract=off', '-DCONFIG_FILE_NAME=config_fteqw.h', '-DGLQUAKE', '-DMULTITHREAD',
         '-Wall', '-Wno-pointer-sign', '-Wno-unknown-pragmas', '-Wno-strict-aliasing', '-Wno-unused-function', '-Wno-unused-variable',
         '-ffunction-sections', '-fdata-sections']


def function(source, signature):
    if source.count(signature + '\n{') != 1:    # the definition, not a declaration
        raise ValueError('missing or ambiguous: ' + signature)
    return body(source, signature + '\n{')


def cut(source, first, last):
    if source.count(first) != 1:
        raise ValueError('missing or ambiguous: ' + first)
    start = source.index(first)
    return source[start:source.index(last, start)]


def message(parse, name):
    """The NetQuake copy of a message case: the same angle reads and stores as QuakeWorld's, and nothing else."""
    nq = parse[parse.rindex('case svcfte_setangledelta:'):]
    body = nq[nq.index('case %s:' % name):]
    return body[body.index(':') + 1:body.index('break;')]


def history(inp):
    return [cut(inp, '#define CL_ANGHIST 16', 'extern cvar_t cl_predict_angleexact;').split('typedef struct')[0],
            'static struct { int snapped; } cl_tickprev[MAX_SPLITS];',
            function(inp, 'void CL_AngleHistoryFollow(int plnum, const vec3_t before)')]


def snaps(csqc):
    return [cut(csqc, '#define PRED_SNAP_RING 8', '/*Recorded, never printed while recording'),
            cut(csqc, 'static int pred_snap_lastseq[MAX_SPLITS];', '/*FTESurf Patch 754: a module with the pre-move hook')]


def build(inp):
    """CL_FinishMove, and what CL_AccumlateInput does to the view and the command's angles, in its order."""
    clamp = '\tCL_ClampPitch(plnum, frametime);\n'
    above = 'above, and is identical to it with in_vraim 0.*/\n'
    sample = cut(inp, above, '\n\tcmd->fservertime = cl.servertime;')
    finish = cut(inp, '\tif (!cmd->msec && framemsecs)\n', '\n\tif (cl.movesequence >= 1)')
    if inp.count(clamp) != 1 or not inp.index(clamp) < inp.index(sample) < inp.index(finish):
        raise ValueError('CL_AccumlateInput no longer clamps, samples and finishes in that order')
    return [function(inp, FINISH),
            'static void Command_Build(int plnum, float frametime)\n{\n\tusercmd_t *cmd = &cl_pendingcmd[plnum];\n'
            '\tint i;\n\tvec3_t resampled;\n%s%s%s}' % (clamp, sample[len(above):], finish)]


def pace(inp):
    """CL_SendCmd's timing while playing, with its whole-tick interval: the same statements, no network."""
    lag = '\t\t\tcmdlag = spare + msecsround;\n'
    if inp.count(lag) != 1:
        raise ValueError('missing or ambiguous: ' + lag)
    return [function(inp, 'static float CL_FilterTimeMS (double time, double intervalms, float limit)'),
            'static void Command_Pace(double frametime, double snapms)\n{\n\tfloat wantfps = 1000 / snapms, usetime, '
            'spare = 0;\n\taccumulate = false;\n\tmsecs += frametime*1000;\n\tfullsend = true;\n\tmsecstouse = 0;\n'
            '%s%s%s\taccumulate = true;\n}' % (
                cut(inp, '\t\t\t\tif (snapms > 0 && cls.state == ca_active)\n\t\t\t\t\tspare =',
                    '\t\t\t\t}\n\t\t\t}\n\t\t\telse\n\t\t\t{\n\t\t\t\tspare = 0;'), lag,
                cut(inp, '\t\tif (msecstouse > 200) // cap',
                    '\n\t\tif (cls.protocol == CP_NETQUAKE)\n\t\t\tframemsecs = 1000*'))]


def baseline(read):
    inp, csqc = read('client/cl_input.c'), read('client/pr_csqc.c')
    parts = [function(inp, CLAMP)] + history(inp) + build(inp) + snaps(csqc) + \
            [function(read('client/r_latewarp.c'), WARP)]
    return re.sub(r'\b(%s)\b' % '|'.join(NAMES), r'Base_\1', '\n'.join(parts)) + '\n'


def subject(read):
    inp, parse, csqc = read('client/cl_input.c'), read('client/cl_parse.c'), read('client/pr_csqc.c')
    warp, present = read('client/r_latewarp.c'), read('gl/gl_latewarp2.c')
    parts = [function(read('client/cl_pred.c'), 'float LerpAngles360(float to, float from, float frac)')]
    if HELPER + '\n{' in inp:
        parts.append(function(inp, HELPER))
    # the command code's clamps go through the harness, which checks each one
    parts += [function(inp, CLAMP)] + history(inp) + ['#define CL_ClampPitch Test_Clamp'] + build(inp) + \
             ['#undef CL_ClampPitch'] + pace(inp) + snaps(csqc)
    parts += [
        'static void Message_Delta(int destsplit)\n{\n\tint i;\n\tvec3_t ang, angbefore;\n%s}' % message(parse, 'svcfte_setangledelta'),
        'static void Message_Absolute(int destsplit)\n{\n\tint i;\n\tvec3_t ang, angbefore;\n%s}' % message(parse, 'svc_setangle'),
        function(warp, 'static float LW_AngleDiff(float a, float b)'),
        function(warp, 'static latewarp_why_t LW_PlayersAngles(const vec3_t drawn)'),
        function(warp, 'static qboolean LW_MovingClock(const playerview_t *pv)'),
        function(warp, 'float LateWarp_Look(float viewpitch, float minpitch, float maxpitch, float *pitch, float *yaw)'),
        function(warp, 'void LateWarp_Snapshot(latewarp_snap_t *snap)'),
        function(warp, WARP),
        function(present, 'static float LW2_Look(const latewarp_snap_t *sn, const double *total, const double *counts, float *dpitch, float *dyaw)'),
        'static float Presenter_Turn(const latewarp_snap_t *sn, float dpitch)\n{ double t[2]={0,dpitch},c[2]={0}; float y; LW2_Look(sn,t,c,&dpitch,&y); return dpitch; }',
    ]
    return '\n'.join(parts) + '\n'


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    where = ap.add_mutually_exclusive_group()
    where.add_argument('--source', type=Path, default=ROOT, help='tree to test')
    where.add_argument('--rev', help='commit to test instead')
    ap.add_argument('--baseline', default=BASELINE)
    ap.add_argument('--seed', default='1952')
    ap.add_argument('--scale', default='4', help='random cases, 1 for a quick run')
    ap.add_argument('--cc', default='gcc')
    ap.add_argument('--cflags', default='', help='extra compiler flags, e.g. a sanitizer')
    ap.add_argument('--work-dir', type=Path, help='keep the generated code and program here')
    args = ap.parse_args()

    def at(rev):
        return lambda f: subprocess.run(['git', '-C', str(ROOT), 'show', '%s:engine/%s' % (rev, f)],
                                        check=True, capture_output=True, text=True).stdout

    def tree(f):
        return (args.source / 'engine' / f).read_text()

    read, base = at(args.rev) if args.rev else tree, at(args.baseline)
    with tempfile.TemporaryDirectory() as temp:
        work = args.work_dir or Path(temp)
        work.mkdir(parents=True, exist_ok=True)
        (work / 'subject.inc').write_text(subject(read))
        (work / 'baseline.inc').write_text(baseline(base))
        (work / 'mathlib.c').write_text(read('common/mathlib.c'))
        cc = [args.cc] + FLAGS + args.cflags.split() + ['-I' + str(work)] + \
             ['-I' + str(ROOT / 'engine' / d) for d in ('client', 'common', 'gl', 'server', 'qclib')]
        # mathlib.c's unused Q_rsqrt warns on its own; everything else must be clean
        subprocess.run(cc + ['-Wno-uninitialized', '-c', str(work / 'mathlib.c'), '-o', str(work / 'mathlib.o')], check=True)
        exe = work / 'test_view_pitch'
        subprocess.run(cc + ['-Werror', str(Path(__file__).with_suffix('.c')), str(work / 'mathlib.o'),
                             '-Wl,--gc-sections', '-lm', '-o', str(exe)], check=True)
        return subprocess.run([str(exe.resolve()), args.seed, args.scale], timeout=600).returncode


if __name__ == '__main__':
    sys.exit(main())
