#!/usr/bin/env python3
"""Native GoldSrc command-entry differential. Synthetic air, not a socket/QC test.

P2462: a cs16 lobby on a Source map runs each 10 ms step as its own part (sv_user.c), checking velocity
and touching triggers between them; the cases after "native parts" compare the client to that.

--client-source accepts a pre-fix cl_pred.c to demonstrate the acting failure.
It also runs tools/test_pm_ag_world.c's own suite, which no longer links alone (PM_NoclipStep, P2241).
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

from test_sourcepractice_predictreset import function

ROOT = Path(__file__).resolve().parents[1]
ENGINE = ROOT / 'engine'

HARNESS = r'''
#define main retained_world_checks
#include "test_pm_ag_world.c"
#undef main
#ifndef HAVE_SERVER
#error Need the server axial branch of WPhys_CheckVelocityInternal
#endif

/* Use the real entry check and mover, replacing only the entity container,
 * logging, and the unrelated radial branch's vector length dependency. */
typedef struct { struct { vec3_t velocity, origin; } *v; } fixture_edict_t;
#define wedict_t fixture_edict_t
#define Con_DPrintf(...) ((void)0)
#define Con_Printf(...) ((void)0)
#define Length(v) sqrtf(DotProduct(v,v))
cvar_t sv_nqplayerphysics, sv_maxvelocity;
__SERVER__
#undef wedict_t
__COMMON__

/* Instrument the input seen by QC, and allow a post-check body edit and
 * carrier cash-out. No mock movement math or prediction cache. */
static char *advertised, *cs16src, *tickparts;
static vec3_t observed;
static int edits, hooks, boost, nposts;
static float posts[8];
/* A booster touched in the first part only (the CSQC post-move trigger hook). */
static void post_move(float offset)
{
    if (nposts < 8) posts[nposts] = offset;
    nposts++;
    if (boost && offset == 0) pmove.velocity[0] = 5000;
}
static int pre_move(void)
{
    hooks++;
    VectorCopy(pmove.velocity, observed);
    if (edits) pmove.velocity[0] = 3400;
    return 0;
}
static void cash_out(void) { if (edits) pmove.velocity[0] += 600; }
static void CL_PredictDoorMove(float gamespeed)
{
    if (movevars.physicsmode == PHYSMODE_AG) PMAg_PlayerMove(gamespeed);
}
static char *info(const char *key)
{
    if (!strcmp(key,"sv_maxvelocity")) return advertised;
    if (!strcmp(key,"*lobby_cs16_source")) return cs16src;
    if (!strcmp(key,"fs_tickparts")) return tickparts;
    return "";
}
static model_t loaded;
client_state_t cl;
client_static_t cls;
static qboolean cl_pred_localchain;
static int cl_pred_diag_parts, cl_pred_diag_ticks, pmmemo_timed;
static double pmmemo_us, r_spikes_pmus, r_spikes_hookus;
static unsigned int r_spikes_pmoves;
int r_speeds_timing;
#define InfoBuf_ValueForKey(buf,key) info(key)
#define CL_NoclipSmoothTau() 0.055f
#define Sys_DoubleTime() 0.0
#undef Sys_IsMainThread
#define Sys_IsMainThread() 1
#undef CSQC_PredictPlayerPreMove
#undef CSQC_PredictConsumeBaseVel
#undef CSQC_PredictPortalAngles
#undef CSQC_PredictSaveBaseVel
#undef CSQC_PredictPlayerMove
#define CSQC_PredictPlayerPreMove(...) pre_move()
#define CSQC_PredictConsumeBaseVel(...) cash_out()
#define CSQC_PredictPortalAngles(...) ((void)0)
#define CSQC_PredictSaveBaseVel(...) ((void)0)
#define CSQC_PredictPlayerMove(seat,cmd,pos,off,ground) ((void)(pos),(void)(ground),post_move(off))
__CLIENT__

static player_state_t seed, predicted;
static usercmd_t input;
static void setup(const char *selector, float ms, float carry)
{
    const pmprofile_t *profile = PM_ProfileBySelector(selector);
    CHECK(profile);
    Reset();
    movevars.agprofile = profile->rate;
    movevars.ticrate = profile->tick;
    movevars.profilekind = profile->kind;
    CHECK(PMAg_ContextValid(&movevars));
    loaded.loadstate = MLS_LOADED;
    cl.worldmodel = &loaded;
    cl.playerview[0].maxspeed = movevars.maxspeed;
    cl.playerview[0].entgravity = cl.gamespeed = 1;
    cl.playerview[0].spectator = false;
    cls.demoplayback = 0;
    cl_pred_localchain = true;
    hooks = edits = boost = nposts = 0;
    advertised = "2000";
    cs16src = tickparts = "";
    memset(&seed,0,sizeof(seed)); memset(&input,0,sizeof(input));
    seed.pm_type = PM_NORMAL;
    seed.origin[2] = 1000;
    seed.pmsrc.msec_carry = carry;
    VectorSet(seed.velocity,-24000,-27000,0);
    input.msec = ms;
}
static void predict(void)
{
    player_state_t saved;
    memcpy(&saved,&seed,sizeof(saved));
    CL_PredictUsercmd(0,1,&seed,&predicted,&input);
    CHECK(!memcmp(&saved,&seed,sizeof(saved)));
    CHECK(hooks == (int)cl_pred_localchain);
}
static void compare(int ticks, qboolean uncapped)
{
    fixture_edict_t actor;
    typeof(*actor.v) body;
    vec3_t entry, pos, vel;
    float remainder;
    actor.v = &body;
    VectorCopy(seed.velocity,body.velocity); VectorCopy(seed.origin,body.origin);
    sv_maxvelocity.value = Q_atof(advertised);
    WPhys_CheckVelocityInternal(NULL,&actor,uncapped);
    VectorCopy(body.velocity,entry);
    if (edits) body.velocity[0] = 3400 + 600;
    VectorCopy(body.origin,pmove.origin); VectorCopy(body.velocity,pmove.velocity);
    pmove.cmd = input; pmove.pm_type = seed.pm_type;
    PMPlayer_Restore(&seed.pmsrc);
    PMAg_PlayerMove(1);
    CHECK(pmove.ticksrun == (unsigned int)ticks);
    VectorCopy(pmove.origin,pos); VectorCopy(pmove.velocity,vel);
    remainder = pmove.msec_carry;
    memset(&pmove,0,sizeof(pmove));
    predict();
    if (predicted.origin[0]!=pos[0] || predicted.origin[1]!=pos[1])
        fprintf(stderr,"server xy %.3f %.3f vs predicted %.3f %.3f; final vx %.3f vs %.3f\n",
            pos[0],pos[1],predicted.origin[0],predicted.origin[1],vel[0],predicted.velocity[0]);
    CHECK(!memcmp(pos,predicted.origin,sizeof(pos)));
    CHECK(!memcmp(vel,predicted.velocity,sizeof(vel)));
    CHECK(!memcmp(entry,observed,sizeof(entry)));
    CHECK(cl_pred_diag_ticks == ticks && predicted.pmsrc.msec_carry == remainder);
}
/* The lobby's native parts: each part checks the body, runs one tick, then touches triggers. */
static void compare_parts(int expect)
{
    fixture_edict_t actor;
    typeof(*actor.v) body;
    float parts[8], offset = 0;
    vec3_t pos, vel;
    float remainder;
    int n = PMAg_CS16CommandParts(seed.pmsrc.msec_carry, input.msec, parts), k;
    CHECK(n == expect);
    actor.v = &body;
    VectorCopy(seed.velocity,body.velocity); VectorCopy(seed.origin,body.origin);
    sv_maxvelocity.value = Q_atof(advertised);
    PMPlayer_Restore(&seed.pmsrc);
    for (k = 0; k < n; k++)
    {
        WPhys_CheckVelocityInternal(NULL,&actor,false);
        VectorCopy(body.origin,pmove.origin); VectorCopy(body.velocity,pmove.velocity);
        pmove.cmd = input; pmove.cmd.msec = parts[k]; pmove.pm_type = seed.pm_type;
        PMAg_PlayerMove(1);
        CHECK(pmove.ticksrun == 1);
        if (boost && k == 0) pmove.velocity[0] = 5000;
        VectorCopy(pmove.origin,body.origin); VectorCopy(pmove.velocity,body.velocity);
        offset += parts[k];
    }
    VectorCopy(body.origin,pos); VectorCopy(body.velocity,vel);
    remainder = pmove.msec_carry;
    memset(&pmove,0,sizeof(pmove));
    CL_PredictUsercmd(0,1,&seed,&predicted,&input);
    if (predicted.origin[0]!=pos[0] || predicted.velocity[0]!=vel[0])
        fprintf(stderr,"lobby parts x %.3f vx %.3f vs predicted x %.3f vx %.3f (%d parts seen)\n",
            pos[0],vel[0],predicted.origin[0],predicted.velocity[0],nposts);
    CHECK(hooks == n && nposts == n);
    for (offset = 0, k = 0; k < n; offset += parts[k], k++) CHECK(posts[k] == offset);
    CHECK(!memcmp(pos,predicted.origin,sizeof(pos)));
    CHECK(!memcmp(vel,predicted.velocity,sizeof(vel)));
    CHECK(cl_pred_diag_ticks == n && cl_pred_diag_parts == n && predicted.pmsrc.msec_carry == remainder);
}
int main(void)
{
    retained_world_checks();   /* test_pm_ag_world.c's own suite: it needs this file's PM_NoclipStep since P2241 */
    setup("ag-250",4,0); compare(1,false);
    NEAR(predicted.origin[0],-8,0.0001f); NEAR(predicted.origin[1],-8,0.0001f);
    CHECK(predicted.velocity[0]==-2000 && predicted.velocity[1]==-2000);
    setup("ag-100",0,0); compare(0,false); CHECK(predicted.velocity[0]==-2000);
    setup("ag-100",0,0); advertised="0"; compare(0,false); CHECK(predicted.velocity[0]==0);
    setup("ag-100",0,0); VectorSet(seed.velocity,NAN,370,INFINITY); compare(0,false);
    setup("cs16",4,0); compare(0,false); NEAR(predicted.pmsrc.msec_carry,0.004f,1e-7f);
    setup("cs16",4,0.006f); compare(1,false);
    setup("ag-1000",4,0); compare(4,false);
    setup("ag-250",4,0); VectorSet(seed.velocity,1800,-1800,3000); compare(1,false);
    CHECK(observed[0]==1800 && observed[1]==-1800 && observed[2]==2000);
    setup("ag-250",4,0); advertised="6123.5"; movevars.maxvelocity=900; compare(1,false);
    NEAR(predicted.origin[0],-24.494f,0.0001f); CHECK(predicted.velocity[0]==-900);
    setup("ag-250",4,0); edits=1; compare(1,false); NEAR(predicted.origin[0],16,0.0001f);
    setup("ag-250",4,0); seed.pm_type=PM_SPECTATOR; movevars.noclipsmooth=true;
    input.buttons=BUTTON_NOCLIP_SMOOTH; compare(1,true); CHECK(predicted.velocity[0]<-2000);
    setup("ag-250",0,0); advertised=""; predict(); CHECK(observed[0]==-24000);
    setup("ag-250",0,0); cl_pred_localchain=false; predict(); CHECK(predicted.velocity[0]==-24000);
    setup("ag-250",0,0); cl.playerview[0].spectator=true; predict(); CHECK(observed[0]==-24000);
    setup("ag-250",0,0); cls.demoplayback=DPB_MVD; predict(); CHECK(observed[0]==-24000);
    setup("ag-250",0,0); movevars.physicsmode=PHYSMODE_SOURCE; predict(); CHECK(observed[0]==-24000);
    /* native parts */
    setup("cs16",25,0); cs16src=tickparts="1"; boost=1; compare_parts(2);
    CHECK(predicted.velocity[0]==2000);   /* the booster's 5000 is capped before the second step */
    setup("cs16",25,0); cs16src=tickparts="1"; compare_parts(2);
    setup("cs16",25,0.006f); cs16src=tickparts="1"; boost=1; compare_parts(3);
    setup("cs16",4,0.006f); cs16src=tickparts="1"; compare(1,false); CHECK(nposts == 1);   /* one tick: one part */
    setup("cs16",25,0); tickparts="1"; boost=1; predict(); CHECK(nposts == 1 && predicted.velocity[0] == 5000);
    setup("cs16",25,0); cs16src="1"; boost=1; predict(); CHECK(nposts == 1);
    setup("cs16",25,0); cs16src=tickparts="1"; cl.gamespeed=2; predict(); CHECK(nposts == 1);
    setup("cs16",25,0); cs16src=tickparts="1"; cl.playerview[0].spectator=true; predict(); CHECK(nposts == 1);
    setup("ag-250",25,0); cs16src=tickparts="1"; predict(); CHECK(nposts == 1);   /* 4 ms ticks: not native parts */
    puts("PASS GoldSrc command entry: displacement, carry, caps, pre-hook, cash-out, noclip and scope controls");
    puts("PASS cs16 native parts: per-part check after a first-part booster, carried phase, one-tick and scope controls");
    return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cc', default='gcc')
    parser.add_argument('--client-source', type=Path, default=ENGINE / 'client/cl_pred.c')
    parser.add_argument('--work-dir', type=Path)
    args = parser.parse_args()
    client = args.client_source.read_text()
    server = (ENGINE / 'server/sv_phys.c').read_text()
    carry = (ENGINE / 'common/pm_player.c').read_text()
    source = HARNESS.replace('__SERVER__', function(server, 'static void WPhys_CheckVelocityInternal ('))
    source = source.replace('__COMMON__', '\n'.join([
        function((ENGINE / 'common/common.c').read_text(), 'float Q_atof ('),
        function((ENGINE / 'common/pmove.c').read_text(), 'void PM_NoclipStep('),
        function(carry, 'void PMPlayer_Store ('), function(carry, 'void PMPlayer_Restore (')]))
    source = source.replace('__CLIENT__', function(client, 'static void CL_PredictUsercmdPart (') +
                            '\n' + function(client, 'void CL_PredictUsercmd ('))
    with tempfile.TemporaryDirectory(prefix='ag-entry-', dir=args.work_dir) as temp:
        path = Path(temp) / 'entry.c'
        path.write_text(source)
        exe = path.with_suffix('')
        # -DMULTITHREAD: pmove.h's FTE_TLS (sys.h defines it only there), as the engine build does.
        subprocess.run([args.cc, '-std=gnu99', '-DMULTITHREAD', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                        '-ffp-contract=off', '-fno-strict-aliasing', '-I' + str(ROOT / 'tools'),
                        '-I' + str(ENGINE / 'client'), '-I' + str(ENGINE / 'common'), str(path),
                        str(ENGINE / 'common/pm_ag.c'), str(ENGINE / 'common/pm_ag_world.c'),
                        '-lm', '-o', str(exe)], check=True, timeout=60)
        subprocess.run([str(exe)], check=True, timeout=10)


if __name__ == '__main__':
    main()
