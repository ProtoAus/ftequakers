/*
Copyright (C) 1996-1997 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/

/*
================================================================================
  pm_source.c -- Counter-Strike: Source player movement.  (FTESurf)

  A self-contained port of Valve's CGameMovement, selected by
  `pm_physicsmode 1` and dispatched from the top of PM_PlayerMove().
  QuakeWorld's movement in pmove.c is NOT touched -- this engine tree is
  shared with other games, and pm_physicsmode defaults to 0, so nothing
  changes for them.

  WHY A SEPARATE MODULE RATHER THAN PATCHING pmove.c
  --------------------------------------------------
  The two are the same shape but differ in about a dozen load-bearing places,
  and each difference is the sort that silently ruins surfing:

    * PM_ClipVelocity has no "adjust" pass, so float error leaves a residual
      into-plane component at overbounce 1.0 and the player sticks to ramps.
    * PM_SlideMove zeroes velocity when DotProduct(vel, primal_velocity) <= 0.
      Source has no such bail -- it uses allFraction -- and that difference
      kills momentum in ramp corners.
    * pmove.c:854 passes movevars.accelerate to PM_AirAccelerate, so
      sv_airaccelerate is dead code in the QW path.
    * Gravity is applied in one step, not split either side of the move.
    * There is no surfaceFriction, and no duck at all.

  REFERENCES (authority order)
    1. gamemovement_momentummod.cpp -- the real CGameMovement.  Line numbers in
       the comments below refer to that file, in Momentum Mod's public archive
       at github.com/momentum-mod/game (Source 1 SDK Licence; their development
       went closed-source in 2020 and the open tree was left up deliberately).
       No code from it is reproduced here -- this is a clean-room reimplement-
       ation against the behaviour it documents.
    2. Values measured in-engine against the above and recorded, per patch, in
       ENGINE_PATCHES.md.
    3. A separate reference set of numeric test vectors, used for cross-checking
       arithmetic only -- its *tunings* are CS:GO-flavoured and are NOT used.

  COORDINATE CONVENTION
  Source puts the player origin at the FEET (hull 0..72), unlike Quake's
  centred origin.  This module does not care -- it uses whatever hull the
  entity supplies -- but the mod sets a Source-shaped hull so that VBSP
  entity placement lines up.

  GRAVITY DIRECTION
  Source has no equivalent of FTE's arbitrary gravitydir, so this module
  assumes -Z and forces it on entry.  Wallwalk/6dof are not reachable here.
================================================================================
*/

#include "quakedef.h"

#ifdef HAVE_CLIENT
#include "cl_master.h"
#endif
#include "pm_thread.h"
#include "pm_ag.h"
#include "pm_stamina.h"
#include "com_bih_ts.h"

/* Patch 1467: the mover's per-command state, one a thread (a tas_rollout_batch worker binds its own) */
// P1344: command-local annotation; only the chosen StepMove path survives.
// 0 no observed ramp, 1 world ramp, 2 nonworld, 3 ambiguous/unsupported.
typedef struct
{
	int kind;
	vec3_t normal, point;
	float distance;
} pms_tas_contact_t;
typedef struct
{
	float frametime;			//the tick being simulated: always movevars.ticrate
	qboolean bankgravity_observe, bankgravity_used;	//P1129: armed only around a real server move
	qboolean tas_contact_observe;
	pms_tas_contact_t tas_contact;
	qboolean tas_wall;			//P1449: a wall or ceiling clipped this command (no ramp band, no floor)
	vec3_t forward, right, up;
	vec3_t standmins, standmaxs;
	qboolean warned_hullfloor;
	float forwardmove, sidemove, upmove;
	float maxspeed;
	qboolean surfed;
	qboolean portalcrossed;
	qboolean haveportals;
	qboolean anyslide;
	int slidecontact, slidetick;
	int momslide;				//Patch 882: pmove.momslide at mover 10, else 0
	qboolean physslide;			//Patch 882: pms_anyslide before the trigger slide joined it
	qboolean interacted;		//P1709: ground or an airborne hit this tick (Momentum's GetInteraction(0).tick)
	qboolean topcat;			//P1709: the top-of-tick CategorizePosition is running
} pms_state_t;
static pms_state_t pms_main;
static FTE_TLS pms_state_t *pms_ctx = &pms_main;
size_t PMSrc_ThreadStateSize(void) { return sizeof(pms_state_t); }
const void *PMSrc_MainState(void) { return &pms_main; }	//a worker starts from a copy (its latches)
void PMSrc_ThreadState(void *state) { pms_ctx = state ? state : &pms_main; }
#define pms_frametime				(pms_ctx->frametime)
#define pms_bankgravity_observe		(pms_ctx->bankgravity_observe)
#define pms_bankgravity_used		(pms_ctx->bankgravity_used)
#define pms_tas_contact_observe		(pms_ctx->tas_contact_observe)
#define pms_tas_contact				(pms_ctx->tas_contact)
#define pms_tas_wall				(pms_ctx->tas_wall)
#define pms_forward					(pms_ctx->forward)
#define pms_right					(pms_ctx->right)
#define pms_up						(pms_ctx->up)
#define pms_standmins				(pms_ctx->standmins)
#define pms_standmaxs				(pms_ctx->standmaxs)
#define pms_warned_hullfloor		(pms_ctx->warned_hullfloor)
#define pms_forwardmove				(pms_ctx->forwardmove)
#define pms_sidemove				(pms_ctx->sidemove)
#define pms_upmove					(pms_ctx->upmove)
#define pms_maxspeed				(pms_ctx->maxspeed)
#define pms_surfed					(pms_ctx->surfed)
#define pms_portalcrossed			(pms_ctx->portalcrossed)
#define pms_haveportals				(pms_ctx->haveportals)
#define pms_anyslide				(pms_ctx->anyslide)
#define pms_slidecontact			(pms_ctx->slidecontact)
#define pms_slidetick				(pms_ctx->slidetick)
#define pms_interacted				(pms_ctx->interacted)
#define pms_topcat					(pms_ctx->topcat)
#define pms_momslide				(pms_ctx->momslide)
#define pms_physslide				(pms_ctx->physslide)

/* ---------------------------------------------------------------- constants */

/* Surfaces with normal.z >= this are ground; anything steeper leaves you
   airborne and sliding.  This single number is the whole of surfing.
   Overridable via pm_standablenormal for experimentation. */
#define PMSRC_STANDABLE_DEFAULT     0.7f

/* Source's trace epsilon, 1/32 unit. */
#define PMSRC_DIST_EPSILON          0.03125f

/* TryPlayerMove: 4 bumps against at most 5 accumulated planes.

   FTESurf Patch 172: the bump count is now pm_bumpcount and this is only its
   fallback.  Momentum ships sv_ramp_bumpcount 8 (min 4, max 16,
   mom_gamemovement.cpp:42) because its ramp recovery spends bumps re-tracing,
   and four is not enough budget to both recover and still finish the move.
   The clip-plane ceiling stays a constant: it sizes an array, and Source's
   crease logic is written around exactly five. */
#define PMSRC_MAX_BUMPS             4
#define PMSRC_MAX_BUMPS_LIMIT       16
#define PMSRC_MAX_CLIP_PLANES       5

/* FTESurf Patch 177, the ramp fix.  How far to nudge the origin out along a
   recovered plane before re-tracing -- Momentum's sv_ramp_initial_retrace_length,
   which ships 0.2 and this is its fallback.  The same number also scales the
   27-direction search's hull expansion, at (bumpcount * 2) * this.

   The ceiling is OURS, not Momentum's: the value arrives over serverinfo and is
   therefore whatever the other end sent, and it is a distance the player is
   teleported by, once per bump.  At 4 with a 16-bump budget that is already 64
   units of free movement; past that a hostile or broken server could walk you
   through a wall using nothing but a movevar. */
#define PMSRC_RAMP_RETRACE          0.2f
#define PMSRC_RAMP_RETRACE_LIMIT    4.0f

/* The push applied when the crease turns out to be one plane twice over.  See
   the degenerate-crease block in PMSrc_TryPlayerMove; Momentum's own comment
   says 2.0 works and jitters, so 20 it is (cpp:2865). */
#define PMSRC_RAMP_UNSTICK_PUSH     20.0f

/* CategorizePosition: anyone rising faster than this is taken to be airborne.
   gamemovement_momentummod.cpp:3822.  NOT movementmath's 180 -- that value is
   from a CS:GO-flavoured sandbox. */
#define PMSRC_NON_JUMP_VELOCITY     140.0f

/* CategorizePosition traces this far down looking for ground.  cpp:3810.

   FTESurf Patch 172: now pm_groundtracedist, and this is the fallback.  It is
   worth knowing what this number IS before tuning it: it is the width of the
   band in which you count as standing on a surface without touching it, so it
   is also the amount by which your takeoff height -- and therefore your jump
   apex -- can vary from one jump to the next.  That is the variance
   pm_jumpzoffset exists to remove.  Momentum's own default has moved (1.0 in
   the 0.8.7 source, 2.0 in today's build); 2.0 is stock Source and ours. */
#define PMSRC_GROUND_TRACE_DIST     2.0f

/* Duck transition times, seconds.  Source TIME_TO_DUCK / TIME_TO_UNDUCK. */
#define PMSRC_TIME_TO_DUCK          0.4f
#define PMSRC_TIME_TO_UNDUCK        0.2f
/* GAMEMOVEMENT_DUCK_TIME, milliseconds. */
#define PMSRC_DUCK_TIMER            1000.0f

/* CS:S speed modifiers.  Run 250 -> walk 130, duck 85. */
#define PMSRC_DUCK_SPEED_MODIFIER   0.34f

/* Eye heights above the feet.  Momentum g_ViewVectorsMom, mom_gamerules.cpp:34-40.
   Note the standing eye at 64 is deliberately ABOVE the 62-unit hull crown. */
#define PMSRC_VIEWHEIGHT_DEFAULT    64.0f
#define PMSRC_DUCKVIEWHEIGHT_DEFAULT 47.0f

/* Noclip flies at this multiple of maxspeed; +speed doubles it again. */
#define PMSRC_NOCLIP_SPEED          4.0f

/* Guard the fixed-tick loop.  A 50ms usercmd at 0.015 is 3 ticks; anything
   past 8 means the config is wrong, and running hundreds of ticks inside one
   command would hitch far worse than dropping the excess. */
#define PMSRC_MAX_TICKS             8

/* Slack so 15.0000001ms still counts as one whole 15ms tick. */
#define PMSRC_TICK_EPSILON          1e-5f

/* Board telemetry (Patch 131).  A ramp is the band between "steep enough that
   you are airborne on it" and "steep enough that it is a wall": the top is
   standable (0.7) and the bottom 0.1, about 84 degrees.  The 0.1 is a
   judgement rather than an engine constant -- past it the surface takes your
   speed head-on and grading it as a landing is meaningless.

   BOARD_AIRGATE is how long you must have been OFF a ramp for the next
   contact to count as a new one.  Without it a sustained ride re-boards every
   tick, because gravity pushes into the face every tick and so the clip fires
   every tick.  0.08s is two-thirds of a jump's worth of air at 66Hz -- long
   enough to reject a graze, short enough to catch a real ramp-to-ramp
   transfer. */
#define PMSRC_MIN_RAMP_NZ           0.1f
#define PMSRC_BOARD_AIRGATE         0.08f

/* ------------------------------------------------------------------- state */



void PMSrc_BankGravityBegin(qboolean enabled)
{
	pms_bankgravity_observe = enabled;
	pms_bankgravity_used = false;
}

qboolean PMSrc_BankGravityEnd(void)
{
	qboolean used = pms_bankgravity_used;
	pms_bankgravity_observe = pms_bankgravity_used = false;
	return used;
}


void PMSrc_TASContactBegin(qboolean enabled)
{
	pms_tas_contact_observe = enabled;
	memset(&pms_tas_contact, 0, sizeof(pms_tas_contact));
	pms_tas_wall = false;
}

/* P1449: read before PMSrc_TASContactEnd (which clears it). tas_rollout cuts flights that brush a wall. */
qboolean PMSrc_TASContactWall(void)
{
	return pms_tas_contact_observe && pms_tas_wall;
}

int PMSrc_TASContactEnd(vec3_t normal, float *distance, vec3_t point)
{
	int kind = pms_tas_contact_observe ? pms_tas_contact.kind : 0;
	VectorClear(normal);
	VectorClear(point);
	*distance = 0;
	if (kind == 1 || kind == 2)
	{
		VectorCopy(pms_tas_contact.normal, normal);
		VectorCopy(pms_tas_contact.point, point);
		*distance = pms_tas_contact.distance;
	}
	PMSrc_TASContactBegin(false);
	return kind;
}

// Recovery's normal can be synthesized; its trace distance/entity is unrelated.
// Keep the mover's existing substitution, but never call that a real BSP plane.
static void PMSrc_TASContactRecovery(trace_t *trace, const vec3_t normal)
{
	VectorCopy(normal, trace->plane.normal);
	if (pms_tas_contact_observe) pms_tas_contact.kind = 3;
}

static void PMSrc_TASContactHit(const trace_t *trace)
{
	int kind;
	if (!pms_tas_contact_observe || pms_tas_contact.kind == 3) return;
	if (!isfinite(trace->plane.dist) || !isfinite(trace->plane.normal[0]) ||
		!isfinite(trace->plane.normal[1]) || !isfinite(trace->plane.normal[2]) ||
		!isfinite(trace->endpos[0]) || !isfinite(trace->endpos[1]) || !isfinite(trace->endpos[2]) ||
		fabs(DotProduct(trace->plane.normal, trace->plane.normal) - 1) > 0.01f)
	{
		pms_tas_contact.kind = 3;
		return;
	}
	kind = trace->entnum >= 0 && trace->entnum < pmove.numphysent &&
		pmove.numphysent <= MAX_PHYSENTS ?
		(pmove.physents[trace->entnum].info == 0 ? 1 : 2) : 3;
	if (pms_tas_contact.kind)
		if (kind != pms_tas_contact.kind ||
			DotProduct(pms_tas_contact.normal, trace->plane.normal) < 0.99999f ||
			fabs(pms_tas_contact.distance - trace->plane.dist) > 0.1f)
			kind = 3;
	pms_tas_contact.kind = kind;
	VectorCopy(trace->plane.normal, pms_tas_contact.normal);
	VectorCopy(trace->endpos, pms_tas_contact.point);
	pms_tas_contact.distance = trace->plane.dist;
}


/* The STANDING hull, captured from the entity on entry.  The duck hull is
   derived from it, so a mod can change player size without the engine
   needing to know about it. */

/* One-shot latch for the "mins[2] is not 0" warning below.  Per session, not
   per map: this is a mod bug, it is loud once, and PMSrc_PlayerMove runs every
   usercmd -- an unlatched Con_Printf here would be 66 lines a second. */

/* Move values for this tick, after CheckParameters/duck cropping. */

/* Set when this tick clipped against a non-standable plane -- i.e. you are
   surfing.  Reported to the mod so the HUD can say so. */

static cvar_t pm_jumpzdebug = CVARD("pm_jumpzdebug", "0",
	"Print successful Source jump-height corrections (also requires developer). Does not change movement.");

extern cvar_t pm_noround;
//bih_sourceclip, bih_phybrushes, bih_phyfix, bih_phypick: com_bih_ts.h (Patches 492, 764, 888, 1248; 1467 a thread's)
extern cvar_t pm_dispprobe;	//FTESurf Patch 256, temporary -- defined in common.c
extern cvar_t pm_ladderprobe;	//FTESurf Patch 260, temporary -- defined in common.c

/*FTESurf Patch 258 put the reader here; Patch 317 moved it to com_bih.c as
  BIH_ProbeReport, because that file owns the bih_probe_* record and is linked
  into the client as well as the server -- so the mover and `solid_here` now
  print the same line, and the record can name the MODEL a triangle came from
  rather than only which of the five planes won.

  Declared here rather than by including com_bih.h: that header has no include
  guard and pulls in the whole q2cbrush_t/bihleaf_s family, none of which this
  file has any business seeing.  Patch 258 declared its three the same way.  The
  canonical copies are in com_bih.h beside the prototype. */
//bih_probe_plane, bih_probe_kind, bih_probe_model: com_bih_ts.h (Patch 1467)
void BIH_ProbeReport (const trace_t *t, const char *tag);

/* pmove.c owns these; we reuse its touch list so trigger_push / teleports
   fire exactly as they do in the QuakeWorld path. */
void PM_AddTouchedEnt (int num);

/* --------------------------------------------------------------- utilities */

static float PMSrc_Standable (void)
{
	if (movevars.standablenormal > 0)
		return movevars.standablenormal;
	return PMSRC_STANDABLE_DEFAULT;
}

/* FTESurf Patch 172.  Both of these are read every tick and both are clamped
   rather than merely defaulted, because a movevar arriving from serverinfo is
   whatever the other end sent: 0 would mean "never find ground" and a large
   bump count would mean an unbounded trace budget inside one command. */
static float PMSrc_GroundTraceDist (void)
{
	if (movevars.groundtracedist > 0)
		return movevars.groundtracedist;
	return PMSRC_GROUND_TRACE_DIST;
}

static int PMSrc_BumpCount (void)
{
	int n = (int)movevars.bumpcount;
	if (n < PMSRC_MAX_BUMPS)
		n = PMSRC_MAX_BUMPS;
	if (n > PMSRC_MAX_BUMPS_LIMIT)
		n = PMSRC_MAX_BUMPS_LIMIT;
	return n;
}

/* FTESurf Patch 177.  Clamped for the same reason the two above are, and see
   PMSRC_RAMP_RETRACE_LIMIT for why the ceiling matters more here than usual. */
static float PMSrc_RampRetrace (void)
{
	float n = movevars.rampretrace;
	if (!(n > 0))
		return PMSRC_RAMP_RETRACE;
	if (n > PMSRC_RAMP_RETRACE_LIMIT)
		return PMSRC_RAMP_RETRACE_LIMIT;
	return n;
}

static trace_t PMSrc_TraceHull (vec3_t start, vec3_t end)
{
	return PM_PlayerTrace (start, end, MASK_PLAYERSOLID);
}

/* ---- FTESurf Patch 203: portals in Source movement --------------------------

   PMSrc_TraceHull above is the ONLY trace entry point in this file and it has
   about eighteen call sites: ground probes, the step-up and step-down tests,
   duck clearance, stuck recovery, the ramp fix's 27-direction search.
   PM_PlayerTracePortals cannot simply be substituted for it, because taking a
   portal is not a query -- it rewrites pmove.angles and pmove.velocity as a
   side effect.  A "is there floor two units below me" probe that silently
   teleported the player and spun their view would be a worse bug than the one
   this patch is fixing.

   So exactly one call site gets the portal-aware trace: the top-level bump in
   PMSrc_TryPlayerMove, which is the direct analogue of QuakeWorld's
   PM_SlideMove (pmove.c:240) and the only place in this file that owns the
   player's whole move for the tick.

   pms_portalcrossed is how that fact escapes the function.  PMSrc_StepMove runs
   the move TWICE -- flat, then stepped up 18 and back down -- restoring origin
   and velocity between the attempts but NOT angles, so without a flag a
   crossing in the flat attempt would be taken a second time in the stepped one:
   two rotations for one doorway, and a final position derived from the far side
   of a portal the player passed through once. */

/* FTESurf Patch 206: does this map have portals at all?  Cached once per tick
   in PMSrc_PlayerMove.

   P203 asked the narrower question -- "did THIS trace stop on a portal?" -- via
   trace.entnum, and that question cannot be answered.  PM_PortalCSG stamps
   entnum only when the move leaves through the portal plane itself; a move that
   enters the carved region and exits through a SIDE plane has been elongated
   through solid wall and still reports the world.  Anything that trusted entnum
   would reuse that trace and walk the player into the brushwork with no
   transform run.  So the gate is the coarse one, and on the 1290 maps with no
   portals it is one early-out and nothing changes. */

/* ---- FTESurf Patch 280: func_slide -------------------------------------------

   Momentum's slide is a TRIGGER (trigger_momentum_slide, mom_triggers.cpp:1665):
   touching it sets m_pPlayer->m_CurrentSlideTrigger, and the mover then treats
   the player as never grounded (SetGroundEntity, mom_gamemovement.cpp:2995-3010),
   skips gravity if the trigger says so (:1883-1897), lets a jump through only
   when AllowingJump && !StuckOnGround (:1971-1976, :3006) and snaps the player
   back onto the surface at the end of the tick when StuckOnGround (:2126-2129,
   StuckGround :2221).  The shipped game replaced the trigger with func_slide, a
   SOLID brush whose faces ARE the slide (momentum.fgd:10041-10046 in the Steam
   install: stayonslide / allowjump / disablegravity, the same three keys).  So
   "touching the trigger" becomes "the ground probe hit a slide brush":

     pms_anyslide     per command: pm_slide is on AND some physent is a slide.
                      One byte scan; on the 1293 maps with no func_slide nothing
                      below is reachable, whatever pm_slide says.
     pms_slidecontact the flag byte of the slide face under the most recent
                      CategorizePosition probe (0: none).
     pms_slidetick    the same, latched once per tick after the tick's first
                      CategorizePosition -- Momentum's trigger state is constant
                      for a tick (touches are processed after the move), and the
                      gravity/jump/duck/stick gates all read this one.

   Nothing here is carried between ticks or commands: it is re-derived from the
   trace every tick, so there is no new prediction state and nothing to add to
   pmsourcestate_t. */

static void PMSrc_StayOnGround (void);	/* defined below; TryPlayerMove's slide retrace needs it first */

/* The slide flag byte of the physent a trace hit, or 0.  Patch 882: inside a
   trigger_momentum_slide the trigger's flags hold whatever the probe found --
   Momentum's slide state is the trigger, contact or not (cpp:1929). */
static int PMSrc_SlideFlagsOfTrace (const trace_t *tr)
{
	if (!pms_physslide || tr->fraction >= 1.0f || tr->entnum <= 0 || tr->entnum >= pmove.numphysent)
		return pms_momslide;
	return pms_momslide | pmove.physents[tr->entnum].slideflags;
}

/* SetGroundEntity's exception (cpp:3003-3009): the slide allows jumping, is not
   the kind that holds you down (a jump off that one would throw you up the slope),
   and the jump is being asked for this tick -- edge-triggered, or held with autobunny. */
static qboolean PMSrc_SlideAllowsJumpNow (int flags)
{
	qboolean pressed = (pmove.cmd.buttons & BUTTON_JUMP) &&
	                   (movevars.autobunny || !(pmove.oldbuttons & BUTTON_JUMP));
	return (flags & PMSLIDE_ALLOWJUMP) && !(flags & PMSLIDE_STAYON) && pressed;
}

/* Momentum's CloseEnough(Vector, Vector, FLT_EPSILON), which the ramp fix uses
   everywhere it asks "is this the same plane" or "is this plane empty".  An
   exact VectorCompare would do for the empty test -- a cleared vector really is
   all zeroes -- but not for the same-plane test, where both sides came out of a
   trace and one of them has been through a normalise. */
static qboolean PMSrc_VecCloseEnough (const vec3_t a, const vec3_t b)
{
	return (fabs(a[0] - b[0]) <= FLT_EPSILON &&
	        fabs(a[1] - b[1]) <= FLT_EPSILON &&
	        fabs(a[2] - b[2]) <= FLT_EPSILON);
}

/* A plane normal a trace could plausibly have produced.  Momentum spells this
   out inline in three places (cpp:2452, :2519 and IsValidMovementTrace's
   :2132); a normal with a component past 1 is not a unit vector and did not
   come from geometry -- it is the uninitialised or garbage plane that a
   start-solid trace leaves behind, and clipping against it is how a surfer gets
   launched sideways through a ramp. */
static qboolean PMSrc_PlaneIsSane (const vec3_t n)
{
	return (fabs(n[0]) <= 1.0f && fabs(n[1]) <= 1.0f && fabs(n[2]) <= 1.0f);
}

/* Source's SimpleSpline -- smoothstep, 3t^2 - 2t^3.  Zero derivative at both
   ends, which is why the CS:S crouch has no visible snap at either end. */
static float PMSrc_SimpleSpline (float value)
{
	float sqr;
	if (value <= 0)
		return 0;
	if (value >= 1)
		return 1;
	sqr = value * value;
	return (3 * sqr) - (2 * sqr * value);
}

/*
  Carry the cross-command state in and out of the global pmove struct.
  See pmsourcestate_t in pmove.h for why every one of these fields matters
  to prediction.
*/
void PMSrc_SaveState (pmsourcestate_t *out)
{
	out->surfacefriction = pmove.surfacefriction;
	out->ducktime        = pmove.ducktime;
	out->ducking         = pmove.ducking;
	out->ducked          = pmove.ducked;
	out->msec_carry      = pmove.msec_carry;
	out->oldbuttons      = pmove.oldbuttons;
	out->stamina         = pmove.stamina;
	out->rampoff         = pmove.rampoff;
	out->boardcount      = pmove.boardcount;
	out->rampcontact     = pmove.rampcontact;
	out->srcladder       = pmove.srcladder;		//Patch 260
	VectorCopy (pmove.srcladdernormal, out->srcladdernormal);
	VectorCopy (pmove.portaloffset, out->portaloffset);
	out->landticks       = pmove.landticks;		//Patch 882
	out->waterjumpremaining = pmove.waterjumpremaining;
	Vector2Copy(pmove.waterjumpdir, out->waterjumpdir);
	out->agwaterjump = pmove.agwaterjump;
}

void PMSrc_LoadState (const pmsourcestate_t *in)
{
	pmove.surfacefriction = in->surfacefriction;
	pmove.ducktime        = in->ducktime;
	pmove.ducking         = in->ducking;
	pmove.ducked          = in->ducked;
	pmove.msec_carry      = in->msec_carry;
	pmove.oldbuttons      = in->oldbuttons;
	pmove.stamina         = in->stamina;
	pmove.rampoff         = in->rampoff;
	pmove.boardcount      = in->boardcount;
	pmove.rampcontact     = in->rampcontact;
	pmove.srcladder       = in->srcladder;		//Patch 260
	VectorCopy (in->srcladdernormal, pmove.srcladdernormal);
	VectorCopy (in->portaloffset, pmove.portaloffset);
	pmove.landticks       = in->landticks;		//Patch 882
	pmove.waterjumpremaining = in->waterjumpremaining;
	Vector2Copy(in->waterjumpdir, pmove.waterjumpdir);
	pmove.agwaterjump = in->agwaterjump;
}

/*
==================
PMSrc_ClipVelocity   (cpp:3159)

The single most important function for surfing.

The difference from FTE's PM_ClipVelocity is the "adjust" pass at the end.
Without it, floating-point error leaves a small residual component pointing
INTO the plane at overbounce 1.0; on a ramp that residual is re-clipped every
tick and the player sticks instead of sliding.  Note also that Source does NOT
snap small components to zero the way PM_ClipVelocity's STOP_EPSILON does --
that snapping is another source of ramp stutter.
==================
*/
static int PMSrc_ClipVelocity (vec3_t in, vec3_t normal, vec3_t out, float overbounce)
{
	float	backoff;
	float	change;
	float	adjust;
	int		blocked = 0;
	int		i;

	if (normal[2] > 0)
		blocked |= 1;		/* floor */
	/* FTESurf Patch 172: an epsilon compare, not `!normal[2]`.  A plane whose
	   normal is 1e-9 off vertical is a wall, and exact-float equality says it
	   is not.  Momentum tests CloseEnough(normal.z, 0, FLT_EPSILON) at
	   mom_gamemovement.cpp:2757 for the same reason.  Cosmetic today, since
	   every caller in this file discards the return -- fixed because the next
	   person to start using it should not have to discover this. */
	if (fabs (normal[2]) <= FLT_EPSILON)
		blocked |= 2;		/* wall / step */

	backoff = DotProduct (in, normal) * overbounce;

	for (i = 0; i < 3; i++)
	{
		change = normal[i] * backoff;
		out[i] = in[i] - change;
	}

	/* rounding can leave a trace of speed into the surface: take that out too */
	adjust = DotProduct (out, normal);
	if (adjust < 0.0f)
		VectorMA (out, -adjust, normal, out);

	return blocked;
}

/* P1709: pm_fixslopes 2 is Momentum 0.10's surf/bhop (sv_rngfix_enable on), 3 its ahop (GAMEMODE_AHOP
   skips RNGFix's collision and step halves, adds the HL2 jump boost).  Mover 14; below it, 1. */
static int PMSrc_RNGFix (void)
{
	if (movevars.sourceversion < 14 || !(movevars.fixslopes >= 2))	/* a NaN reads as SV_PMSrcVer reads it */
		return 0;
	return movevars.fixslopes >= 3 ? 3 : 2;
}

/* P2716: pm_fixslopes 2.5 is 2 without the two halves that take the boost off a wedge you run up and leave with no
   jump, which Trick Surf's pads are built on. StepMove is Source's: the stepped speed AND the slide's upward speed
   (off: mom_mv_fix_nojump_slope_boosts). The uphill rule waits for a held autohop jump; without one it would land
   the launch back on the wedge a tick later. An engine from before reads 2.5 as 2. */
static qboolean PMSrc_WedgeBoost (void)
{
	return PMSrc_RNGFix () == 2 && movevars.fixslopes > 2;
}

/* P1709: RNGFix's uphill rule (mom_gamemovement.cpp:2578-2614).  An airborne hit on a standable face
   we move into, whose clip would not gain 2D speed, is not taken: the move ends at the contact with the
   velocity whole, and CategorizePosition lands it.  Without it an uphill displacement taxes every hop. */
static qboolean PMSrc_RNGFixUphill (const trace_t *pm)
{
	vec3_t out, n;
	if (PMSrc_RNGFix () != 2 || pmove.onground || pmove.waterlevel >= 2 || pms_slidetick || pmove.srcladder || pmove.onladder)
		return false;
	if (PMSrc_WedgeBoost () && !(movevars.autobunny && (pmove.cmd.buttons & BUTTON_JUMP)))
		return false;
	if (pm->allsolid || !(pm->fraction < 1.0f) || pm->plane.normal[2] < PMSrc_Standable () ||
		pmove.velocity[2] > PMSRC_NON_JUMP_VELOCITY)
		return false;
	if (pm->plane.normal[0] * pmove.velocity[0] + pm->plane.normal[1] * pmove.velocity[1] >= 0)
		return false;
	if (pms_interacted && pm->fraction == 0)	/* wedged under a ceiling: the clip is the way out */
		return false;
	VectorCopy (pm->plane.normal, n);
	PMSrc_ClipVelocity (pmove.velocity, n, out, 1.0f);
	return out[0]*out[0] + out[1]*out[1] <= pmove.velocity[0]*pmove.velocity[0] + pmove.velocity[1]*pmove.velocity[1];
}

/*
==================
PMSrc_CheckVelocity   (cpp:3060)

Note the clamp is PER AXIS, not on the magnitude.  A player moving diagonally
can therefore exceed sv_maxvelocity in total speed, which is real CS:S
behaviour and matters at surf speeds.
==================
*/
static void PMSrc_CheckVelocity (void)
{
	float maxvel = movevars.maxvelocity;
	int i;

	if (maxvel <= 0)
		maxvel = 3500;

	for (i = 0; i < 3; i++)
	{
		if (pmove.velocity[i] != pmove.velocity[i])	/* NaN */
			pmove.velocity[i] = 0;
		if (pmove.origin[i] != pmove.origin[i])
			pmove.origin[i] = 0;

		if (pmove.velocity[i] > maxvel)
			pmove.velocity[i] = maxvel;
		else if (pmove.velocity[i] < -maxvel)
			pmove.velocity[i] = -maxvel;
	}
}

/* ----------------------------------------------------------------- gravity */

/*
  Gravity is applied in two halves, one either side of the move
  (cpp:1261 / cpp:1702).  This is leapfrog/symplectic integration: it makes
  the trajectory independent of tick rate to second order, which is why a
  Source jump reaches the same height at 66 and 128 tick.  Applying it in one
  step -- what pmove.c:828 does -- does not.
*/
static void PMSrc_StartGravity (void)
{
	float ent_gravity = movevars.entgravity;

	/* FTESurf Patch 280: func_slide "disablegravity".  cpp:1891-1897 returns
	   before the base class, so basevelocity is not applied either. */
	if (pms_slidetick & PMSLIDE_NOGRAVITY)
		return;

	if (!ent_gravity)
		ent_gravity = 1.0;

	pmove.velocity[2] -= (ent_gravity * movevars.gravity * 0.5f * pms_frametime);
	pmove.velocity[2] += pmove.basevelocity[2] * pms_frametime;
	pmove.basevelocity[2] = 0;

	PMSrc_CheckVelocity ();
}

static void PMSrc_FinishGravity (void)
{
	float ent_gravity = movevars.entgravity;

	/* FTESurf Patch 280: cpp:1883-1889.  Also covers CheckJumpButton's own
	   FinishGravity call, as the virtual override does in Momentum. */
	if (pms_slidetick & PMSLIDE_NOGRAVITY)
		return;

	if (pmove.waterjumptime)
		return;

	if (!ent_gravity)
		ent_gravity = 1.0;

	pmove.velocity[2] -= (ent_gravity * movevars.gravity * pms_frametime * 0.5f);

	PMSrc_CheckVelocity ();
}

// Shadow only: the velocity half of CheckVelocity, without touching the body.
static void PMSrc_BankGravitySanitize(vec3_t velocity)
{
	float maxvel = movevars.maxvelocity;
	int i;
	if (maxvel <= 0) maxvel = 3500;
	for (i = 0; i < 3; ++i)
	{
		if (velocity[i] != velocity[i]) velocity[i] = 0;
		if (velocity[i] > maxvel) velocity[i] = maxvel;
		else if (velocity[i] < -maxvel) velocity[i] = -maxvel;
	}
}

// P1129: compare only the undiscarded full-walk finish, not speculative probes.
static qboolean PMSrc_BankGravityFinishChanged(const vec3_t before, const vec3_t after, const vec3_t projection)
{
	vec3_t normal;
	float d;
	int i;
	if (!pms_bankgravity_observe || pmove.onground ||
		(pms_slidetick & PMSLIDE_NOGRAVITY) || pmove.waterjumptime ||
		!movevars.entgravity || movevars.entgravity == 1 || pms_frametime <= 0)
		return false;
	// Shadow only: match FinishGravity, CheckVelocity and the accepted tail.
	VectorCopy(before, normal);
	normal[2] -= (1.0f * movevars.gravity * pms_frametime * 0.5f);
	PMSrc_BankGravitySanitize(normal);
	if (projection)
	{
		d = DotProduct(normal, projection);
		VectorMA(normal, -d, projection, normal);
	}
	// Matched exceptional outputs are not a surviving difference either.
	for (i = 0; i < 3; ++i)
		if (normal[i] != after[i] && !(isnan(normal[i]) && isnan(after[i])))
			return true;
	return false;
}

/* ------------------------------------------------------- accel / friction */

/*
==================
PMSrc_Friction   (cpp:1644)

Note: speed is the 3D magnitude and the whole 3D velocity is scaled -- but
FullWalkMove zeroes velocity[2] immediately before calling this, so in
practice it is a 2D operation.  Kept 3D to match Source exactly.
==================
*/
static void PMSrc_Friction (void)
{
	float	speed, newspeed, control;
	float	friction;
	float	drop = 0;

	if (pmove.waterjumptime)
		return;

	speed = VectorLength (pmove.velocity);
	if (speed < 0.1f)
		return;

	if (pmove.onground)
	{
		friction = movevars.friction * pmove.surfacefriction;

		/* The loss is proportional to speed; under stopspeed it stays at
		   what stopspeed itself would lose. */
		control = (speed < movevars.stopspeed) ? movevars.stopspeed : speed;
		drop += control * friction * pms_frametime;
	}

	newspeed = speed - drop;
	if (newspeed < 0)
		newspeed = 0;

	if (newspeed != speed)
	{
		newspeed /= speed;
		VectorScale (pmove.velocity, newspeed, pmove.velocity);
	}
}

/* Patch 3034: a tick on the ground costs a tired player flat speed, after the
   friction and before the push of the move keys.  Only PMSrc_FullWalkMove calls
   it, once, where it has just run the friction: a jump, the air, swimming, a
   ladder and a slide without ground under it never get there.  Measured in CS:S. */
static void PMSrc_TiredGround (void)
{
	float factor;

	if (!PMStamina_On (movevars.stamina) || pmove.waterjumptime)
		return;	/* a water jump has no friction either */

	factor = PMStamina_GroundFactor (movevars.stamina, movevars.staminarecovery,
		pmove.stamina, pms_frametime);
	pmove.velocity[0] *= factor;
	pmove.velocity[1] *= factor;
}

/*
==================
PMSrc_Accelerate   (cpp:1833)
==================
*/
static void PMSrc_Accelerate (vec3_t wishdir, float wishspeed, float accel)
{
	float	addspeed, accelspeed, currentspeed;
	int		i;

	if (pmove.pm_type == PM_DEAD)
		return;
	if (pmove.waterjumptime)
		return;

	currentspeed = DotProduct (pmove.velocity, wishdir);
	addspeed = wishspeed - currentspeed;
	if (addspeed <= 0)
		return;

	accelspeed = accel * pms_frametime * wishspeed * pmove.surfacefriction;
	if (accelspeed > addspeed)
		accelspeed = addspeed;

	for (i = 0; i < 3; i++)
		pmove.velocity[i] += accelspeed * wishdir[i];
}

/*
==================
PMSrc_AirAccelerate   (cpp:1718)

THE surf function.  The asymmetry is deliberate and is what makes air-strafing
work: `addspeed` is computed against wishspeed CLAMPED to 30 u/s, but
`accelspeed` is computed from the UNCLAMPED wishspeed.  So the amount you may
add along wishdir is tiny, while the rate at which you may add it is large --
which means that as long as your velocity's projection onto wishdir stays
below 30, you keep gaining, with no cap on the resulting speed.
==================
*/
static void PMSrc_AirAccelerate (vec3_t wishdir, float wishspeed, float accel)
{
	float	addspeed, accelspeed, currentspeed;
	float	wishspd = wishspeed;
	float	cap;
	int		i;

	if (pmove.pm_type == PM_DEAD)
		return;
	if (pmove.waterjumptime)
		return;

	cap = movevars.maxairspeed;
	if (cap <= 0)
		cap = 30;

	if (wishspd > cap)
		wishspd = cap;

	currentspeed = DotProduct (pmove.velocity, wishdir);
	addspeed = wishspd - currentspeed;
	if (addspeed <= 0)
		return;

	/* NOTE: full wishspeed here, not the clamped wishspd. */
	accelspeed = accel * wishspeed * pms_frametime * pmove.surfacefriction;
	if (accelspeed > addspeed)
		accelspeed = addspeed;

	for (i = 0; i < 3; i++)
		pmove.velocity[i] += accelspeed * wishdir[i];
}

/* ------------------------------------------------------------ the move loop */

/*
==================
PMSrc_IsValidMovementTrace   (cpp:109)

FTESurf Patch 177.  "Did this trace actually tell us anything?"

A swept hull trace against a surf ramp does not always come back with a usable
answer.  The two failure modes this catches are the whole reason ramp bugs
exist:

  * the trace STARTED inside the brush.  The player is a hull, the ramp is a
    plane, and one tick's worth of clipping leaves you a fraction of a unit
    inside it often enough to matter.  Source's answer is startsolid with no
    plane and fraction 0, and the stock move loop reads that as "you may not
    move", which is the dead stop on a seam.
  * the trace reports a clean sweep to an endpos that is itself solid.  That is
    a precision artefact of triangle-soup (displacement) tracing, and taking the
    move would tunnel the player into the world.  So the last check re-tests the
    destination with an UNSWEPT hull, which cannot lie about it.

Momentum's version has a third test (cpp:125-129) that is dead: it is the
fraction-is-zero test above ANDed with an extra condition, so it can only be
reached when the earlier one has already returned.  Dropped rather than copied,
because a check that cannot fire reads like a check that can.
==================
*/
static qboolean PMSrc_IsValidMovementTrace (trace_t *tr)
{
	trace_t	stuck;

	/* You can be stuck without any plane information at all, so this has to
	   come first -- cpp:113 says the same in fewer words. */
	if (tr->allsolid || tr->startsolid)
		return false;

	/* Patch 492: not on fixrampbugs 2.  Current Momentum (mom_mv_fix_slide_bugs)
	   lets a fraction-0 hit reach the two-plane crease, as stock Source does:
	   surf_voyager's start pocket and V troughs end where its recording does
	   only that way.  0.8.7's rule nudged 0.2 off the face instead. */
	if (fabs(tr->fraction) <= FLT_EPSILON && !(movevars.fixrampbugs >= 2))	//the clip's and the pin's test, so a NaN partitions alike
		return false;

	if (!PMSrc_PlaneIsSane (tr->plane.normal))
		return false;

	stuck = PMSrc_TraceHull (tr->endpos, tr->endpos);
	if (stuck.startsolid || fabs(stuck.fraction - 1.0f) > FLT_EPSILON)
		return false;

	return true;
}

/* FTESurf Patch 813, mover 8: a fraction-0 hit on a plane this move already clipped
   against, with no progress since.  The hull was left nearer that face than a float32
   origin resolves (1/512 past 16384), so the parallel retrace dips into it, the loop
   files the same plane five times and clears the velocity: Lex's dead stop on
   surf_colin_blaster_69000's curve.  0.8.7's IsValidMovementTrace refuses every
   fraction-0 trace; Patch 492 lets them reach the crease for voyager's V troughs, and
   voyager's flight never repeats a plane, so only the repeat is refused.  In the air
   two equal planes can no longer be filed, so the crease's same-plane push below is
   unreachable there, as in 0.8.7.  Brush faces only: triangle normals of one face
   need not be bit-equal. */
static qboolean PMSrc_SamePlaneAgain (const trace_t *tr, vec3_t planes[], int numplanes)
{
	int i;

	if (movevars.sourceversion < 8 || movevars.fixrampbugs < 2 || fabs(tr->fraction) > FLT_EPSILON)
		return false;
	for (i = 0; i < numplanes; i++)
		if (PMSrc_VecCloseEnough (planes[i], tr->plane.normal))
			return true;
	return false;
}

/* FTESurf Patch 2754: can a portal have a say in a sweep of the player's box between
   these corners?  PM_PortalCSG acts only where the sweep starts or ends within the box's
   support of the portal's plane and inside its aperture grown by the box; the contact
   kind (PM_ContactWallHull) within 32 of its plane and inside its oval, moved by at most
   the standing height; a hit on the portal itself needs the sweep to cross that aperture.
   All of it lies within `r` of the portal's origin on every axis.  A portal with a model,
   or a number that is not one, counts as near. */
static qboolean PMSrc_PortalNear (const vec3_t lo, const vec3_t hi, float grow)
{
	const physent_t *pe;
	float r;
	int i, k;

	for (i = 0; i < pmove.numphysent; i++)
	{
		pe = &pmove.physents[i];
		if (!pe->isportal)
			continue;
		if (pe->model)
			return true;
		r = 256 + 4*grow + 2*fabs(movevars.standheight) + 2*(fabs(pe->portalhalf[0]) + fabs(pe->portalhalf[1]));
		for (k = 0; k < 3; k++)
			r += 2*(fabs(pe->mins[k]) + fabs(pe->maxs[k])) + fabs(pmove.player_mins[k]) + fabs(pmove.player_maxs[k]);
		for (k = 0; k < 3; k++)
			if (pe->origin[k] + r < lo[k] || pe->origin[k] - r > hi[k])
				break;
		if (k == 3)
			return true;
	}
	return false;
}

/*
==================
PMSrc_FindRecoveryPlane   (cpp:2486)

The last resort, when the move loop knows the player is stuck on a ramp and has
no plane to push away from -- not from this trace, not from any plane
accumulated earlier this tick.

Trace the intended move 27 times, once per combination of {-o, 0, +o} on each
axis, with the hull grown to match.  Sum every normal that comes back sane and
normalise the sum.  That average is deliberately not "the nearest surface": in
the case this exists for the player is wedged, several faces are touching at
once, and the direction that gets them out is the one they all agree on.

o is (bumpcount * 2) * pm_rampretrace, so each failed recovery searches wider
than the last.  bumpcount is at least 1 here -- the caller can only reach this
after a previous pass set stuck_on_ramp -- which matters, because at bumpcount 0
every offset would be zero and this would be the same trace 27 times.

Patch 2754: at the foot of a dense wall (bhop_canals) 207 of 216 sweeps started solid
and were dropped below, after a walk over the whole wall each: 7 ms a tick.  Their walk
ends at the first solid it starts in (bih_solidends).  Not near a portal: its carve can
take a startsolid back (PMSrc_PortalNear).

The hull growth is Momentum's, asymmetric and odd-looking, and copied as-is
(cpp:2494-2509): half the offset on the trailing face and a quarter on the
leading one.  The point is only that the probe box is bigger than the player, so
it can find a face the player's own hull is already inside of.
==================
*/
static qboolean PMSrc_FindRecoveryPlane (vec3_t start, vec3_t end, int bumpcount, vec3_t out)
{
	vec3_t	savemins, savemaxs;
	vec3_t	offset, offmins, offmaxs;
	vec3_t	tstart, tend;
	float	offsets[3];
	float	retrace = PMSrc_RampRetrace ();
	int		i, j, h, k;
	int		found = 0;
	qboolean solidends;

	offsets[0] = (bumpcount * 2) * -retrace;
	offsets[1] = 0.0f;
	offsets[2] = (bumpcount * 2) *  retrace;

	for (k = 0; k < 3; k++)
	{
		tstart[k] = min(start[k], end[k]) - offsets[2];
		tend[k] = max(start[k], end[k]) + offsets[2];
	}
	solidends = !PMSrc_PortalNear (tstart, tend, offsets[2]);

	VectorCopy (pmove.player_mins, savemins);
	VectorCopy (pmove.player_maxs, savemaxs);
	VectorClear (out);

	for (i = 0; i < 3; i++)
	for (j = 0; j < 3; j++)
	for (h = 0; h < 3; h++)
	{
		trace_t tr;

		offset[0] = offsets[i];
		offset[1] = offsets[j];
		offset[2] = offsets[h];

		for (k = 0; k < 3; k++)
		{
			offmins[k] = offset[k] * 0.5f;
			offmaxs[k] = offset[k] * 0.5f;
			if (offset[k] > 0)	offmins[k] *= 0.5f;
			if (offset[k] < 0)	offmaxs[k] *= 0.5f;

			pmove.player_mins[k] = savemins[k] - offmins[k];
			pmove.player_maxs[k] = savemaxs[k] + offmaxs[k];
		}

		VectorAdd (start, offset, tstart);
		VectorSubtract (end, offset, tend);

		bih_solidends = solidends;
		tr = PMSrc_TraceHull (tstart, tend);
		bih_solidends = 0;

		/* Sane plane, and a real impact from a start that was not itself
		   inside a brush -- otherwise we would be averaging in the same
		   garbage normal we are here to escape.  cpp:2519. */
		if (PMSrc_PlaneIsSane (tr.plane.normal) &&
			tr.fraction > 0.0f && tr.fraction < 1.0f && !tr.startsolid)
		{
			found++;
			VectorAdd (out, tr.plane.normal, out);
		}
	}

	VectorCopy (savemins, pmove.player_mins);
	VectorCopy (savemaxs, pmove.player_maxs);

	if (!found || VectorLength (out) <= FLT_EPSILON)
	{
		VectorClear (out);
		return false;
	}

	VectorNormalize (out);
	return true;
}

/*
==================
PMSrc_TryPlayerMove   (cpp:2582)

Differences from FTE's PM_SlideMove that matter:

  * The airborne first-impact branch (numplanes == 1 && !onground) clips
    against a floor/ramp with overbounce 1.0 and against a wall with
    1.0 + sv_bounce*(1 - surfaceFriction).  PM_SlideMove always uses 1.
  * There is no "DotProduct(velocity, primal_velocity) <= 0 => stop dead"
    bail on the first-impact branch -- only on the multi-plane branch.  QW
    applies it unconditionally, which zeroes your speed in ramp corners.
  * allFraction == 0 (never moved at all) zeroes velocity, which is the
    correct anti-jitter guard and is not the same thing as the QW bail.

FTESurf Patch 177 -- the ramp fix (pm_fixrampbugs), cpp:2393.

Stock Source has exactly one answer when a movement trace comes back useless:
stop.  On a surf ramp a useless trace is not an error, it is Tuesday -- you are
a box riding a plane at a few hundred units a second, and a fraction of a unit
of overlap at a tick boundary is the normal case rather than the exceptional
one.  So "stop" becomes the dead stop on a seam, and the variant where the
recovery push happens to point the wrong way becomes the launch.

Momentum's loop carries three things stock Source does not:

  * fixed_origin, a working origin SEPARATE from pmove.origin.  Recovery nudges
    fixed_origin and re-traces from it; pmove.origin is only ever assigned from
    a trace that actually succeeded.  A failed recovery therefore costs a bump
    and nothing else -- it cannot move the player.
  * valid_plane / has_valid_plane, the plane to push away from, looked for in
    three places in order of how much we trust it: this trace's own normal, then
    the planes already accumulated this tick walked BACKWARDS (most recent
    first), then the 27-direction search.
  * stuck_on_ramp, which turns the next pass of the loop into a recovery pass.

Two of the gates below read backwards until you notice what they are for:

  * the unswept re-test now only runs on the FIRST bump (or on the ground, or
    with the fix off).  On later bumps PMSrc_IsValidMovementTrace already ran
    and already did that exact test, so the old code's version would be the
    second of two identical traces.
  * pm.allsolid no longer returns 4 while the fix is on.  Being in a solid is
    the state the recovery path exists to get out of; returning early is
    conceding it.

Everything here is bound to pm_fixrampbugs, INCLUDING the degenerate-crease
push, which Momentum applies unconditionally.  Same reason as Patch 176: 0 has
to be exactly the previous build or the cvar is not a bisection.
==================
*/
// A big change in heading is not a crash if the accepted move still
// carries speed. Account for velocity redirected upwards on a ramp.
qboolean PMSrc_QuakeCrashStopped(const vec3_t entry, const vec3_t exit)
{
	float before = VectorLength(entry), after = VectorLength(exit);
	return after <= 480 && before - after >= max(70, before * 0.32f);
}

static void PMSrc_ObserveWall(const trace_t *tr, const vec3_t before, const vec3_t after)
{
	float speed, into, lost;
	if (!pmove.qp_crash_track || tr->entnum < 0 || tr->entnum >= pmove.numphysent ||
		(tr->entnum != 0 && (!pmove.physents[tr->entnum].model || pmove.physents[tr->entnum].isportal)) ||
		tr->fraction >= 1 || tr->startsolid || tr->allsolid || fabsf(tr->plane.normal[2]) > 0.22f || pmove.ducked || pmove.waterlevel > 1)
		return;
	speed = sqrtf(before[0]*before[0] + before[1]*before[1]);
	into = -(before[0]*tr->plane.normal[0] + before[1]*tr->plane.normal[1]);
	lost = into - max(0, -(after[0]*tr->plane.normal[0] + after[1]*tr->plane.normal[1]));
	if (speed < 170 || lost < max(85, speed * 0.30f) || lost <= pmove.qp_crash_loss)
		return;
	pmove.qp_crash_loss = lost;
	VectorCopy(tr->endpos, pmove.qp_crash_org);
	VectorCopy(tr->plane.normal, pmove.qp_crash_normal);
	VectorCopy(before, pmove.qp_crash_vel);
}

static int PMSrc_TryPlayerMoveCore (vec3_t firstdest, trace_t *firsttrace, qboolean *firstclear, qboolean crash_air)
{
	int			bumpcount;
	vec3_t		dir;
	float		d;
	int			numplanes;
	vec3_t		planes[PMSRC_MAX_CLIP_PLANES];
	vec3_t		primal_velocity, original_velocity;
	vec3_t		new_velocity;
	vec3_t		fixed_origin;
	vec3_t		valid_plane;
	int			i, j;
	trace_t		pm;
	vec3_t		end;
	float		time_left, allFraction;
	float		tookportal;		/*P203: fraction of this bump spent reaching a portal plane, 0 if none*/
	int			blocked = 0;
	float		standable = PMSrc_Standable();
	int			numbumps = PMSrc_BumpCount ();
	qboolean	fixramps = (movevars.fixrampbugs != 0);
	qboolean	stuck_on_ramp = false;		/* assume we are not stuck yet */
	qboolean	has_valid_plane = false;	/* no plane information gathered yet */

	if (firstclear) *firstclear = false;
	numplanes = 0;
	VectorCopy (pmove.velocity, original_velocity);
	VectorCopy (pmove.velocity, primal_velocity);
	VectorCopy (pmove.origin, fixed_origin);
	VectorClear (new_velocity);
	VectorClear (valid_plane);

	/* Both of these are read by the recovery block from the PREVIOUS pass of
	   the loop, which cannot happen before a pass has run -- stuck_on_ramp
	   starts false.  Cleared anyway so the read is defined rather than merely
	   unreachable. */
	memset (&pm, 0, sizeof(pm));
	VectorClear (end);

	allFraction = 0;
	time_left = pms_frametime;
	tookportal = 0;
	pms_portalcrossed = false;	/*P203: per-CALL, so StepMove's second attempt starts clean*/

	for (bumpcount = 0; bumpcount < numbumps; bumpcount++)
	{
		if (!pmove.velocity[0] && !pmove.velocity[1] && !pmove.velocity[2])
			break;

		if (stuck_on_ramp && fixramps)
		{
			/* ---- FTESurf Patch 177: recovery  (cpp:2437) ---------------- */
			if (!has_valid_plane)
			{
				/* First choice: the normal the failed trace did give us.  A
				   startsolid trace usually has none, but when it has one it is
				   the face we are inside of, which is exactly the face to push
				   away from.  Refuse the plane we already tried, or we would
				   nudge along it forever. */
				if (!PMSrc_VecCloseEnough (pm.plane.normal, vec3_origin) &&
					!PMSrc_VecCloseEnough (valid_plane, pm.plane.normal))
				{
					VectorCopy (pm.plane.normal, valid_plane);
					has_valid_plane = true;
				}
				else
				{
					/* Second choice: a plane already clipped this tick, newest
					   first.  On a ramp seam the plane that stopped us is
					   usually the one we were riding a moment ago. */
					for (i = numplanes; i-- > 0; )
					{
						if (!PMSrc_VecCloseEnough (planes[i], vec3_origin) &&
							PMSrc_PlaneIsSane (planes[i]) &&
							!PMSrc_VecCloseEnough (valid_plane, planes[i]))
						{
							VectorCopy (planes[i], valid_plane);
							has_valid_plane = true;
							break;
						}
					}
				}
			}

			if (has_valid_plane)
			{
				/* Clip against it as if the collision had happened normally --
				   floor rules above the standable cut, wall rules below, the
				   same split the airborne first-impact branch uses. */
				if (valid_plane[2] >= standable && valid_plane[2] <= 1.0f)
					PMSrc_ClipVelocity (pmove.velocity, valid_plane, pmove.velocity, 1);
				else
					PMSrc_ClipVelocity (pmove.velocity, valid_plane, pmove.velocity,
						1.0f + movevars.bounce * (1 - pmove.surfacefriction));
				VectorCopy (pmove.velocity, original_velocity);
			}
			else
			{
				/* Third choice, and there is no fourth: search for one.  Note
				   the `continue` -- finding a plane costs this bump, and the
				   nudge below happens on the NEXT pass.  That is deliberate:
				   the search only tells us which way is out, and we want the
				   clip above applied before we move. */
				if (PMSrc_FindRecoveryPlane (fixed_origin, end, bumpcount, valid_plane))
				{
					has_valid_plane = true;
					continue;
				}
			}

			if (has_valid_plane)
			{	/* Out along the plane, and try again from there. */
				VectorMA (fixed_origin, PMSrc_RampRetrace (), valid_plane, fixed_origin);
			}
			else
			{	/* 27 traces found nothing.  Whatever this is, it is not a ramp
				   we can push off; give up on recovery and let the ordinary
				   path have the bump. */
				stuck_on_ramp = false;
				continue;
			}
		}

		VectorMA (fixed_origin, time_left, pmove.velocity, end);

		tookportal = 0;

		/* P203/P206: on a map with portals the cached first trace is never
		   reused.  It was taken with a plain hull sweep, so at best it knows the
		   aperture is there without knowing how to go through it -- and at worst
		   PM_PortalCSG already elongated it through the wall while leaving
		   entnum reading "world", in which case reusing it moves the player into
		   solid with no transform run.  Neither case is distinguishable after
		   the fact, so re-trace through the branch below that can traverse. */
		if (firstdest && VectorCompare (end, firstdest) && !pms_haveportals)
			pm = *firsttrace;
		else if (stuck_on_ramp && has_valid_plane && fixramps)
		{
			/* Re-trace from the nudged origin, and keep the plane we recovered
			   rather than whatever this trace reports -- the trace is here to
			   find out how far we get, not what we are standing against.
			   cpp:2569.  Deliberately NOT portal-aware: this is a recovery
			   probe from an origin we invented, and a traversal launched from an
			   invented position would be one the player never actually made. */
			pm = PMSrc_TraceHull (fixed_origin, end);
			PMSrc_TASContactRecovery (&pm, valid_plane);
		}
		else
		{
			pm = PM_PlayerTracePortals (pmove.origin, end, MASK_PLAYERSOLID, &tookportal);
			if (!tookportal && PMSrc_RNGFixUphill (&pm))
				pm.fraction = 1.0f;	/* P1709: endpos is the contact; the loop stops there */
		}

		if (tookportal)
		{
			/* ---- FTESurf Patch 203: we went through ----------------------

			   PM_PlayerTracePortals has already transformed pmove.origin's
			   destination, rewritten pmove.angles and pmove.velocity into the
			   far side's frame, re-traced from there and validated the landing.
			   `pm` is that far-side trace.  Everything this loop was carrying
			   describes the near side and is now meaningless.

			   The origin is moved HERE rather than being left to the
			   `pm.fraction > 0` block below, because a crossing that emerges
			   flush against something has fraction 0 -- and then the block
			   never runs, the origin stays on the near side, and the player is
			   left behind holding somebody else's angles and velocity.

			   allFraction is credited with the portal fraction for the same
			   family of reasons: without it, a bump spent entirely on reaching
			   the portal plane looks like "never moved at all" to the guard at
			   the bottom of this function, which answers that by deleting the
			   player's velocity.  A surfer entering a portal at 1500 u/s would
			   arrive stopped.  PM_SlideMove has no analogue of this because it
			   has no allFraction. */
			VectorCopy (pm.endpos, pmove.origin);
			VectorCopy (pmove.origin, fixed_origin);

			time_left -= time_left * tookportal;
			allFraction += tookportal;

			VectorCopy (pmove.velocity, primal_velocity);
			VectorCopy (pmove.velocity, original_velocity);
			numplanes = 0;

			/* Patch 177's ramp state is all near-side too: a plane we were
			   riding a moment ago is not a plane we can push off now. */
			has_valid_plane = false;
			stuck_on_ramp = false;
			VectorClear (valid_plane);

			/* Cached once per tick at the top of PMSrc_PlayerMove, from angles
			   that have just changed. */
			AngleVectors (pmove.angles, pms_forward, pms_right, pms_up);

			pms_portalcrossed = true;
			pmove.portalcrossings++;	/*Patch 346*/
		}

		/* ---- FTESurf Patch 256: the displacement-seam probe -----------------

		   TEMPORARY, and gated at 0.  It exists to decide ONE question: when the
		   player snags walking across a displacement seam, is the trace stopping
		   on a phantom (a triangle's face plane applied outside the region where
		   it is valid, because BIH_ClipToTriangle builds 11 of the 16 separating
		   planes an AABB sweep needs), or on the four-unit slab that Patch 256's
		   winding fix removes?

		   Read it like this, walking a seam with pm_dispprobe 1:
		     - a clean 4-6 unit lip, normal (0,0,1), and it disappears with
		       hl2_dispwinding 0/1 -> the winding was the whole bug.
		     - fraction<1 with a normal whose z is between roughly 0.2 and 0.7
		       while the surface under you is much flatter than that -> the
		       missing bevels, and com_bih.c needs the other five planes.
		     - startsolid at all -> neither; say so, because the analysis says
		       it cannot happen from normal locomotion.

		   Only grounded and only when the sweep is actually stopped, or it
		   prints every frame of every jump.

		   ---- FTESurf Patch 317: and THAT is why it never said anything about a
		   surf ramp.  `pmove.onground` is set by CategorizePosition only when the
		   surface under you has normal.z >= standable (0.7).  A surf ramp is
		   steeper than that by definition -- the boreas ramp measures 0.587, i.e.
		   54 degrees -- so a player RIDING one is airborne, and mode 1 is switched
		   off for exactly the case under investigation.  Patch 258's snag01 run
		   probed surf_boreas, printed nothing, and the map was ruled out.

		   So mode 1 is left alone (every existing script keeps its meaning) and
		   the ungrounded case gets its own modes:
		     1 = grounded only, every stopped tick          (Patch 256 behaviour)
		     2 = grounded or not, CHANGE-LATCHED            (use this for surf)
		     3 = grounded or not, every tick                (the firehose)
		     4 = grounded or not, HARD STOPS ONLY, latched  (use this to find a wall)
		   Mode 2 exists because a surfer clips every single tick -- gravity keeps
		   pushing into the face -- so an unlatched print here really is 66 lines a
		   second, which is the thing the warning above pms_warned_hullfloor is
		   about.  The latch carries the run length with it, because a latch that
		   hides duration is worse than no latch.

		   Mode 4 is the one to reach for when the question is "what stopped me".
		   Riding a ramp clips every tick at a HEALTHY fraction -- 0.4 to 0.8 -- and
		   those lines are the ones that bury the interesting one.  A wall is a
		   fraction at or near zero, or a startsolid.  Filtering to those turned a
		   210 KB log with 190 contacts into the four lines that mattered. */
		if (pm_dispprobe.ival && pm.fraction < 1 && Sys_IsMainThread() &&	/* Patch 1467: its latches are the main thread's */
		    (pmove.onground || pm_dispprobe.ival >= 2) &&
		    (pm_dispprobe.ival != 4 || pm.fraction < 0.05 || pm.startsolid))
		{
			static int			lastplane, lastkind, lastheld;
			static const void   *lastmodel;
			static vec3_t		lastnorm;
			qboolean			changed;

			changed = (pm_dispprobe.ival != 2 && pm_dispprobe.ival != 4) ||
			          lastplane != bih_probe_plane ||
			          lastkind  != bih_probe_kind ||
			          lastmodel != (const void*)bih_probe_model ||
			          fabs(lastnorm[0]-pm.plane.normal[0]) > 0.001 ||
			          fabs(lastnorm[1]-pm.plane.normal[1]) > 0.001 ||
			          fabs(lastnorm[2]-pm.plane.normal[2]) > 0.001;

			if (!changed)
				lastheld++;
			else
			{
				if ((pm_dispprobe.ival == 2 || pm_dispprobe.ival == 4) && lastheld)
					Con_Printf ("[dispprobe]   (the previous contact held %i more ticks)\n", lastheld);
				lastheld = 0;
				lastplane = bih_probe_plane;
				lastkind  = bih_probe_kind;
				lastmodel = (const void*)bih_probe_model;
				VectorCopy (pm.plane.normal, lastnorm);

				Con_Printf ("[dispprobe] frac %.4f norm %.3f %.3f %.3f  ss %i as %i  onground %i  "
				            "org %.1f %.1f %.1f -> %.1f %.1f %.1f\n",
				            pm.fraction, pm.plane.normal[0], pm.plane.normal[1],
				            pm.plane.normal[2], pm.startsolid, pm.allsolid, pmove.onground?1:0,
				            pmove.origin[0], pmove.origin[1], pmove.origin[2],
				            pm.endpos[0], pm.endpos[1], pm.endpos[2]);
				BIH_ProbeReport (&pm, "[dispprobe]");	//Patch 258, rewritten by Patch 317
			}
		}

		/* Only from the second bump on, and only in the air.  On the first bump
		   the unswept re-test below covers it, and on the ground a bad trace is
		   a wall, not a ramp.  cpp:2616.
		   P203: and never on the bump that crossed a portal.  That trace can
		   legitimately have fraction 0 (emerging flush) and a plane belonging to
		   the far side's geometry; IsValidMovementTrace would read it as a ramp
		   failure and "recover" the player along a plane from the other room. */
		if (bumpcount && fixramps && !pmove.onground && !tookportal &&
		    (!PMSrc_IsValidMovementTrace (&pm) || PMSrc_SamePlaneAgain (&pm, planes, numplanes)))
		{
			has_valid_plane = false;
			stuck_on_ramp = true;
			continue;
		}

		if (pm.allsolid && !fixramps)
		{	/* trapped in a solid */
			VectorClear (pmove.velocity);
			return 4;
		}

		if (pm.fraction > 0)
		{
			if ((!bumpcount || pmove.onground || !fixramps) && pm.fraction == 1)
			{
				/* A swept box can report a clean pass while the END position
				   is inside geometry (a precision issue in triangle-soup
				   tracing).  Re-test unswept; if we would end up stuck,
				   refuse the move rather than tunnel into the world. */
				trace_t stuck = PMSrc_TraceHull (pm.endpos, pm.endpos);
				if (stuck.startsolid || stuck.fraction != 1.0f)
				{
					/* Patch 177: on the first bump this is where a ramp bug
					   announces itself, and it is recoverable.  Everywhere else
					   it still means stop.  cpp:2654. */
					if (!bumpcount && fixramps)
					{
						has_valid_plane = false;
						stuck_on_ramp = true;
						continue;
					}
					VectorClear (pmove.velocity);
					break;
				}
			}

			if (fixramps)
			{	/* We moved, so nothing is stuck and last tick's plane is stale. */
				has_valid_plane = false;
				stuck_on_ramp = false;
			}

			VectorCopy (pmove.velocity, original_velocity);
			VectorCopy (pm.endpos, pmove.origin);
			VectorCopy (pmove.origin, fixed_origin);

			/* Patch 177: inside the fraction > 0 block, where Momentum has it
			   (cpp:2688).  It used to be counted at the trace, which meant a
			   bump spent entirely on a refused move still looked like progress
			   to the allFraction == 0 guard at the bottom -- so a player who
			   never moved at all kept their velocity, and on a ramp that
			   velocity accumulates without bound. */
			allFraction += pm.fraction;
			numplanes = 0;
		}

		if (pm.fraction == 1)
		{
			// P1131: only the first actual, endpoint-validated whole move.
			if (firstclear && !bumpcount && !pm.startsolid && !pm.allsolid &&
				!pms_portalcrossed && VectorCompare(pm.endpos, end))
				*firstclear = true;
			break;		/* moved the entire distance */
		}

		if (pm.entnum > 0)
			PM_AddTouchedEnt (pm.entnum);
		if (!pmove.onground)
			pms_interacted = true;	/* P1709 */

		if (pm.plane.normal[2] > standable)
			blocked |= 1;		/* floor */
		if (fabs (pm.plane.normal[2]) <= FLT_EPSILON)
			blocked |= 2;		/* step / wall -- epsilon, see PMSrc_ClipVelocity */

		/* Report surfing: we clipped against something too steep to stand
		   on but not a vertical wall. */
		if (pm.plane.normal[2] > 0.05f && pm.plane.normal[2] < standable)
			pms_surfed = true;

		/* FTESurf board telemetry (Patch 131).

		   A "ramp" is the band a surfer can actually ride: standable is the
		   top (0.7, Source's own cut -- above it you are simply standing) and
		   PMSRC_MIN_RAMP_NZ the bottom (0.1, ~84 deg, above which it is a
		   wall you hit rather than a face you board).  fabs because a
		   displacement triangle's winding can face down while being the
		   surface you ride.

		   Recording the plane and the PRE-CLIP velocity here is the whole
		   point: one line further down PMSrc_ClipVelocity destroys exactly
		   the component we want to report, and no amount of after-the-fact
		   tracing recovers which plane took it. */
		{
			float nz = fabs(pm.plane.normal[2]);
			if (nz < PMSRC_MIN_RAMP_NZ || pm.plane.normal[2] < -standable)
				pms_tas_wall = true;	/* P1449 */
			if (nz >= PMSRC_MIN_RAMP_NZ && nz <= standable)
			{
				PMSrc_TASContactHit(&pm);
				pmove.rampcontact = 1;

				/* Patch 137: the plane THIS tick clipped, unlatched.  The
				   board fields below only update on a new arrival, so on a
				   long ride down a curving ramp they go stale -- which is
				   fine for grading the landing and wrong for telling the
				   strafe bar which plane it is on now. */
				VectorCopy (pm.plane.normal, pmove.rampnormal);

				/* A NEW board, not another tick of the same ride.  Sustained
				   surfing clips every tick -- gravity keeps pushing into the
				   face -- so an un-gated edge test would grade a ride as
				   thousands of perfect landings. */
				if (pmove.rampoff >= PMSRC_BOARD_AIRGATE)
				{
					VectorCopy (pm.plane.normal, pmove.boardnormal);
					VectorCopy (original_velocity, pmove.boardvelocity);
					pmove.boardcount += 1;
				}
				pmove.rampoff = 0;
			}
		}

		time_left -= time_left * pm.fraction;

		if (numplanes >= PMSRC_MAX_CLIP_PLANES)
		{	/* shouldn't happen */
			VectorClear (pmove.velocity);
			break;
		}

		VectorCopy (pm.plane.normal, planes[numplanes]);
		numplanes++;

		// Only the real airborne move arms this capture in its caller; never
		// observe the speculative stair/ramp trials in this shared clip loop.
		// This is only a candidate: the server must also check the velocity
		// left by the complete move, after ramp corrections and all clips.
		if (crash_air && pmove.qp_crash_track && !pmove.srcladder)
		{
			vec3_t clipped;
			PMSrc_ClipVelocity(original_velocity, pm.plane.normal, clipped, 1);
			PMSrc_ObserveWall(&pm, original_velocity, clipped);
		}
		if (numplanes == 1 && pmove.pm_type == PM_NORMAL && !pmove.onground)
		{
			/* Airborne first impact.  This is the surf path. */
			for (i = 0; i < numplanes; i++)
			{
				if (planes[i][2] > standable)
				{	/* floor or shallow slope */
					PMSrc_ClipVelocity (original_velocity, planes[i], new_velocity, 1);
					VectorCopy (new_velocity, original_velocity);
				}
				else
				{
					PMSrc_ClipVelocity (original_velocity, planes[i], new_velocity,
						1.0f + movevars.bounce * (1 - pmove.surfacefriction));
				}
			}
			VectorCopy (new_velocity, pmove.velocity);
			VectorCopy (new_velocity, original_velocity);
		}
		else
		{
			for (i = 0; i < numplanes; i++)
			{
				PMSrc_ClipVelocity (original_velocity, planes[i], pmove.velocity, 1);

				for (j = 0; j < numplanes; j++)
					if (j != i)
					{
						if (DotProduct (pmove.velocity, planes[j]) < 0)
							break;	/* not ok */
					}
				if (j == numplanes)
					break;
			}

			if (i != numplanes)
			{	/* go along this plane -- velocity already set by the clip */
				;
			}
			else
			{	/* go along the crease */
				if (numplanes != 2)
				{
					VectorClear (pmove.velocity);
					break;
				}

				/* ---- FTESurf Patch 177: vertical rampbug  (cpp:2856) ----

				   Two clip planes and they are the SAME plane.  That is not a
				   crease, it is a surfer who has sunk into the ramp: the face
				   did not push them out far enough, so the next trace hits it
				   again and the loop believes it is wedged between two
				   surfaces.  The cross product of a vector with itself is zero,
				   so the crease code below would set velocity to nothing and
				   the ride would end in a dead stop, mid-ramp, for no reason
				   the player can see.

				   Push away from the face instead, and only in x/y -- z belongs
				   to gravity, and adding to it here would be a free boost that
				   scales with how badly the player happened to clip. */
				if (fixramps && PMSrc_VecCloseEnough (planes[0], planes[1]))
				{
					VectorMA (original_velocity, PMSRC_RAMP_UNSTICK_PUSH, planes[0], new_velocity);
					pmove.velocity[0] = new_velocity[0];
					pmove.velocity[1] = new_velocity[1];
					break;
				}

				CrossProduct (planes[0], planes[1], dir);
				VectorNormalize (dir);
				d = DotProduct (dir, pmove.velocity);
				VectorScale (dir, d, pmove.velocity);
			}

			/* If the new velocity opposes where we started, stop dead --
			   this avoids tiny oscillations in sloping corners.  Note this
			   is inside the multi-plane branch ONLY. */
			d = DotProduct (pmove.velocity, primal_velocity);
			if (d <= 0)
			{
				VectorClear (pmove.velocity);
				break;
			}
		}
	}

	if (allFraction == 0)
	{
		/* FTESurf Patch 280, cpp:2904-2930.  A move that went nowhere is a dead
		   stop -- except while sliding, where Momentum retraces to `end`, the
		   destination the loop last tried (post-clip: the "wanted direction" its
		   comment means, for the slope-to-flat seam on bhop_w1s2 where the crease
		   logic wedges a slider against an obtuse corner): clear means go there
		   and re-seat, anything else is the usual stop.  `end` is the loop's own,
		   as in the reference.  It has been computed whenever a bump ran, and a
		   bump runs whenever the entry velocity is non-zero (the only exit above
		   :1124 on bump 0 is that zero check), hence the primal_velocity guard.

		   Two things the reference does not say.  The loop's last trace of this
		   segment ran from pmove.origin, or from the nudged fixed_origin under
		   Patch 177 recovery; a retrace from pmove.origin can only answer
		   differently after such a nudge, which is also the only way the
		   reference's two traces differ, so on a plain wedge this arm is inert
		   and honest about it.  And the one way the retrace CAN pass is the one
		   it must not act on: a swept trace that reports clean while its end
		   point is inside geometry, the case the unswept re-test at :1256 refuses
		   (Patch 177, cpp:2654).  Without the same re-test this arm walked the
		   player into the position that re-test had just rejected.  DEVIATION:
		   the re-test is repeated here; the reference does not, and can tunnel.
		   startsolid counts as "found something" because this engine's trace
		   reports fraction 1 for a start in solid that gets out (Source's does
		   not), and a move launched from inside geometry is not one to keep. */
		if (pms_slidetick && (primal_velocity[0] || primal_velocity[1] || primal_velocity[2]))
		{
			pm = PMSrc_TraceHull (pmove.origin, end);
			if (pm.fraction < 1.0f || pm.startsolid)
				VectorClear (pmove.velocity);
			else
			{
				trace_t stuck = PMSrc_TraceHull (end, end);
				if (stuck.startsolid || stuck.fraction != 1.0f)
					VectorClear (pmove.velocity);
				else
				{
					VectorCopy (end, pmove.origin);
					PMSrc_StayOnGround ();
				}
			}
		}
		else
			VectorClear (pmove.velocity);
	}

	return blocked;
}

static int PMSrc_TryPlayerMove (vec3_t firstdest, trace_t *firsttrace)
{
	return PMSrc_TryPlayerMoveCore(firstdest, firsttrace, NULL, false);
}

/*
==================
PMSrc_StayOnGround   (cpp:1870)

Keeps you glued to the floor going downhill instead of taking a series of
tiny hops.  Traces up 2 first so a slight overlap doesn't defeat the
downward trace.
==================
*/
static void PMSrc_StayOnGround (void)
{
	trace_t trace;
	vec3_t start, end;

	/* Momentum's sv_snap_to_ground / mom_mv_snap_to_ground: once you count as
	   grounded, your height is set to that of the floor itself.  Ships at
	   1 there and here; off, you take a series of tiny hops downhill instead of
	   staying glued, which also means CategorizePosition sees you leave the
	   ground and come back. */
	if (!movevars.snaptoground)
		return;

	VectorCopy (pmove.origin, start);
	VectorCopy (pmove.origin, end);
	start[2] += 2;
	end[2] -= movevars.stepheight;

	/* Raise the start by up to 2 units, less if something is overhead. */
	trace = PMSrc_TraceHull (pmove.origin, start);
	VectorCopy (trace.endpos, start);

	/* From that clear spot, look for the floor below. */
	trace = PMSrc_TraceHull (start, end);

	if (trace.fraction > 0.0f &&			/* it moved at all */
		trace.fraction < 1.0f &&			/* and met a surface */
		!trace.startsolid &&				/* without starting inside one */
		trace.plane.normal[2] >= PMSrc_Standable())	/* flat enough to stand on */
	{
		/* FTESurf Patch 172: 1/64, not half of it.

		   Source leaves you be until the gap is wider than half its origin step,
		   and that step is 1/32 of a unit, so the threshold is 1/64.  We had taken
		   half of 1/64 instead, which is 1/128 -- half the distance, so we snapped in
		   roughly twice as many cases as Source does.  Every one of those
		   extra snaps is an origin move that nothing asked for, on ground you
		   were already close enough to. */
		float delta = fabs (pmove.origin[2] - trace.endpos[2]);
		if (delta > (1.0f / 64.0f))
			VectorCopy (trace.endpos, pmove.origin);
	}
}

/*
==================
PMSrc_StuckGround   (cpp:2221)   -- FTESurf Patch 280, func_slide "stayonslide"

Momentum traces 8192 down and accepts only if the surface it finds is the
trigger's own bottom face (its B-C test), so the real reach is the trigger's
height above the surface.  A func_slide has no volume: the brush IS the surface,
so the test is "the thing below is a stayonslide brush" and the reach is a
constant.  64 covers every case that can arise: this only runs when the tick
STARTED in contact (pms_slidetick), and one tick at sv_maxvelocity 3500 x
pm_ticrate 0.015 can open at most 52.5 units of gap.
==================
*/
#define PMSRC_SLIDE_STICK_DIST	64.0f

static qboolean PMSrc_StuckGround (vec3_t bankplane)
{
	trace_t	tr;
	vec3_t	end;
	float	d;

	VectorCopy (pmove.origin, end);
	end[2] -= PMSRC_SLIDE_STICK_DIST;
	tr = PMSrc_TraceHull (pmove.origin, end);
	if (tr.fraction >= 1.0f || tr.startsolid || !(PMSrc_SlideFlagsOfTrace (&tr) & PMSLIDE_STAYON))
		return false;

	/* cpp:2286-2291: onto the surface, reject the velocity normal to it, seat. */
	VectorCopy (tr.endpos, pmove.origin);
	d = DotProduct (pmove.velocity, tr.plane.normal);
	VectorMA (pmove.velocity, -d, tr.plane.normal, pmove.velocity);
	PMSrc_StayOnGround ();
	VectorCopy(tr.plane.normal, bankplane);
	return true;
}

/*
==================
PMSrc_StepMove   (cpp:1549)

Try the move flat, then try it stepped up 18 units and back down, and keep
whichever travelled further horizontally.  When the stepped result wins, the
vertical velocity is taken from the FLAT attempt -- otherwise stepping would
inject upward velocity you never asked for.
==================
*/
static void PMSrc_StepMove (vec3_t vecDestination, trace_t *trace)
{
	vec3_t vecEndPos;
	vec3_t vecPos, vecVel;
	vec3_t vecDownPos, vecDownVel;
	vec3_t vecUpPos;
	trace_t t;
	float flDownDist, flUpDist;
	pms_tas_contact_t contactBefore, contactDown;
	qboolean wallBefore, wallDown;	/* P1449: the wall note follows the attempt kept, as the contact does */

	contactBefore = pms_tas_contact;
	wallBefore = pms_tas_wall;
	VectorCopy (vecDestination, vecEndPos);
	VectorCopy (pmove.origin, vecPos);
	VectorCopy (pmove.velocity, vecVel);

	/* Slide move down (the flat attempt). */
	PMSrc_TryPlayerMove (vecEndPos, trace);

	/* FTESurf Patch 203.  A portal was traversed, so pmove.origin is in the
	   other room and pmove.angles has been rotated.  Everything below this line
	   would undo that: the stepped attempt restores origin and velocity from
	   vecPos/vecVel and runs the move a SECOND time -- through the same portal,
	   rotating the view again -- and then picks a winner by comparing horizontal
	   distance travelled, which across a portal is not a comparison of anything.
	   Take the crossing and stop. */
	if (pms_portalcrossed)
		return;

	/* P1709: RNGFix keeps a flat attempt that leaves the ground rising (cpp:409). */
	if (PMSrc_RNGFix () == 2 && !PMSrc_WedgeBoost () && pmove.velocity[2] > PMSRC_NON_JUMP_VELOCITY)
		return;

	VectorCopy (pmove.origin, vecDownPos);
	VectorCopy (pmove.velocity, vecDownVel);
	contactDown = pms_tas_contact;
	wallDown = pms_tas_wall;

	/* Reset only annotation with the trial; movement policy is unchanged. */
	pms_tas_contact = contactBefore;
	pms_tas_wall = wallBefore;
	/* Reset and try again, stepped up. */
	VectorCopy (vecPos, pmove.origin);
	VectorCopy (vecVel, pmove.velocity);

	VectorCopy (pmove.origin, vecEndPos);
	vecEndPos[2] += movevars.stepheight + PMSRC_DIST_EPSILON;

	t = PMSrc_TraceHull (pmove.origin, vecEndPos);
	if (!t.startsolid && !t.allsolid)
		VectorCopy (t.endpos, pmove.origin);

	PMSrc_TryPlayerMove (NULL, NULL);

	/* P203: same as above, for the stepped attempt.  The step-down trace that
	   follows would drag the player 18 units toward whatever is under them on
	   the far side of the portal, and the flat attempt's saved position is on
	   the near side, so neither branch of the comparison below is meaningful. */
	if (pms_portalcrossed)
		return;

	/* Move back down a stair. */
	VectorCopy (pmove.origin, vecEndPos);
	vecEndPos[2] -= movevars.stepheight + PMSRC_DIST_EPSILON;

	t = PMSrc_TraceHull (pmove.origin, vecEndPos);

	/* Patch 256's probe, second half.  This is where a phantom actually costs
	   the step: the analysis says the plane here is NOT zeroed by a startsolid,
	   it is a real face normal belonging to a triangle whose footprint the
	   player is not over, and it reads as too steep to stand on.  If the probe
	   shows normal.z sitting between ~0.2 and 0.7 while the terrain underfoot is
	   nearly flat, that is the missing bevels and not the winding. */
	if (pm_dispprobe.ival && t.plane.normal[2] < PMSrc_Standable())
	{
		Con_Printf ("[dispprobe] step-down REJECTED: norm %.3f %.3f %.3f "
		            "(need z >= %.3f)  ss %i\n",
		            t.plane.normal[0], t.plane.normal[1], t.plane.normal[2],
		            PMSrc_Standable(), t.startsolid);
		BIH_ProbeReport (&t, "[dispprobe]");	//Patch 258, rewritten by Patch 317
	}

	/* If we didn't land on something standable, the step was pointless. */
	if (t.plane.normal[2] < PMSrc_Standable())
	{
		VectorCopy (vecDownPos, pmove.origin);
		VectorCopy (vecDownVel, pmove.velocity);
		pms_tas_contact = contactDown;
		pms_tas_wall = wallDown;
		return;
	}

	if (!t.startsolid && !t.allsolid)
		VectorCopy (t.endpos, pmove.origin);

	VectorCopy (pmove.origin, vecUpPos);

	/* Decide which attempt went further, horizontally. */
	flDownDist = (vecDownPos[0] - vecPos[0]) * (vecDownPos[0] - vecPos[0]) +
	             (vecDownPos[1] - vecPos[1]) * (vecDownPos[1] - vecPos[1]);
	flUpDist   = (vecUpPos[0] - vecPos[0]) * (vecUpPos[0] - vecPos[0]) +
	             (vecUpPos[1] - vecPos[1]) * (vecUpPos[1] - vecPos[1]);

	if (flDownDist > flUpDist)
	{
		VectorCopy (vecDownPos, pmove.origin);
		VectorCopy (vecDownVel, pmove.velocity);
		pms_tas_contact = contactDown;
		pms_tas_wall = wallDown;
	}
	else if (PMSrc_RNGFix () != 2 || PMSrc_WedgeBoost ())
	{	/* keep the stepped position, but the flat move's Z velocity (RNGFix keeps the stepped one whole) */
		pmove.velocity[2] = vecDownVel[2];
	}
}

/* ------------------------------------------------------------------ hulls */

/*
  Hull ownership.

  FTE normally takes pmove.player_mins/maxs straight from the entity
  (sv_user.c:7752-7758), but duck lives in here now, so the engine has to own
  the height.  Taking the standing height from the entity would be circular:
  the server resizes the edict to match our duck state, so next tick the
  entity would report the DUCKED hull as if it were the standing one.

  So: width and floor come from the entity (a mod may legitimately change
  those), height comes from movevars.  Stateless, and correct no matter what
  the entity currently says.
*/
static float PMSrc_StandHeight (void)
{
	return movevars.standheight > 0 ? movevars.standheight : 62;
}

static float PMSrc_DuckHeight (void)
{
	return movevars.duckheight > 0 ? movevars.duckheight : 45;
}

/*
  FTESurf Patch 754: take the server's completed posture from its hull.

  pmsrc is never networked, so the client replays from its OWN duck state.  When
  the server forces one (a save load's run_forceduck, a retry) or the client
  mispredicted one, the two simulations disagree until the player's own duck
  input happens to reconcile them -- in mid-air every Duck/UnDuck then shifts one
  side by PMSrc_AirDuckShift and not the other.  The acked snapshot's size is the
  hull the server's move ended in (sv_user.c pushes it onto the edict), so a
  Source hull (floor 0, a known height) that disagrees wins, as the server's
  completed posture does at a load.  A transition in progress has the standing
  hull on both sides and is left alone.
*/
void PMSrc_ReconcileHull (pmsourcestate_t *s, const vec3_t mins, const vec3_t maxs, float servereye)
{
	float h = maxs[2] - mins[2];
	qboolean ducked;

	if (movevars.physicsmode == PHYSMODE_AG)
	{
		if (mins[2] == -18 && maxs[2] == 18) ducked = true;
		else if (mins[2] == -36 && maxs[2] == 36) ducked = false;
		else return;
		if (s->ducked != ducked)
		{
			s->ducked = ducked; s->ducking = false; s->ducktime = 0;
		}
		return;
	}
	if (movevars.physicsmode != PHYSMODE_SOURCE || mins[2] != 0)
		return;
	if (fabs(h - PMSrc_DuckHeight()) < 0.5f)
		ducked = true;
	else if (fabs(h - PMSrc_StandHeight()) < 0.5f)
		ducked = false;
	else
		return;
	if (s->ducked == ducked)
		return;
	/* Standing hull, ducked replay, duck held: a duck the server has not finished
	   (ducking, so its eye is already lower) or a forced stand (the full standing
	   eye).  The server's view height stat tells them apart. */
	if (!ducked && (s->oldbuttons & BUTTON_DUCK))
		if (servereye < (movevars.viewheight > 0 ? movevars.viewheight : PMSRC_VIEWHEIGHT_DEFAULT) - 0.5f)
			return;
	s->ducked = ducked;
	s->ducking = false;
	s->ducktime = 0;
}

/*
==================
PMSrc_ApplyStandHull / PMSrc_ApplyHull

WIDTH AND FLOOR COME FROM THE ENTITY, HEIGHT FROM MOVEVARS -- AND THE HEIGHT MUST
BE RECOMPUTED EVERY TIME, NEVER COPIED.

pms_standmaxs is captured raw from the entity at the top of PMSrc_PlayerMove, and
the entity is whatever the LAST move left it as: sv_user.c:8134-8137 writes the
ducked hull back onto the edict, and sv_user.c:7926-7932 reads it in again next
command.  So while you are ducked, pms_standmaxs[2] is the DUCKED height wearing
the standing name.

PMSrc_ApplyHull always survived that because it overwrites [2] itself.
PMSrc_CanUnduck did not -- it copied pms_standmaxs whole, so the "can I fit if I
stand up?" trace ran with the box you were already standing in, always fitted, and
you stood straight into the ceiling.  The forced-crouch branch in PMSrc_Duck is a
correct port of Source's and had simply never been reachable.

Hence one function that both callers use.  Momentum sidesteps the whole problem by
passing the literal VEC_HULL_MIN/VEC_HULL_MAX constants to UTIL_TraceHull
(mom_gamemovement.cpp:736); this is the same idea with the size still owned by the
mod rather than the engine.
==================
*/
static void PMSrc_ApplyStandHull (void)
{
	VectorCopy (pms_standmins, pmove.player_mins);
	VectorCopy (pms_standmaxs, pmove.player_maxs);

	/* The WIDTH is the mod's.  The vertical extent is not: in Source the origin
	   is the feet, so the box runs 0..standheight and neither end is inherited.
	   Deriving the top from an inherited bottom is what let a stray mins.z=-16
	   move the whole box down 16 and put the eye at 80 -- see the pin and the
	   warning in PMSrc_PlayerMove for how that happened and how it is caught. */
	pmove.player_mins[2] = 0;
	pmove.player_maxs[2] = PMSrc_StandHeight();
}

/* Apply the hull matching the current duck state to pmove. */
static void PMSrc_ApplyHull (void)
{
	PMSrc_ApplyStandHull ();
	if (pmove.ducked)
		pmove.player_maxs[2] = pmove.player_mins[2] + PMSrc_DuckHeight();
}

/* How much SHORTER the ducked box is: 62 - 45 = 17. */
static float PMSrc_HullDelta (void)
{
	return PMSrc_StandHeight() - PMSrc_DuckHeight();
}

/*
  How far the ORIGIN moves when the duck state flips in MID-AIR.

  Momentum's IGameMode::GetViewScale() is 0.5 for every CS-based mode
  (mom_system_gamemode.h:57 -- CGameMode_Surf does not override it).

  Momentum lifts you by that share of the height the hull loses in FinishDuck
  (mom_gamemovement.cpp:1114), and lowers you by it in FinishUnDuck (:1076) and
  CanUnduck (:733).  At 0.5 and a 17-unit delta that is 8.5, so the box loses 8.5
  off the bottom and 8.5 off the top and the head comes DOWN as the feet come up.

  Build 40 and earlier used the whole delta here, which kept the head still and
  lifted the feet by 18.  That was read off CGameMovement, the base class, which
  has no view scale -- and it is why the report "when you're in the air and duck,
  you lose hull from the top and bottom" was answered wrongly in Patch 241.  The
  report was right.
*/
static float PMSrc_AirDuckShift (void)
{
	float scale = movevars.viewscale;
	if (scale <= 0 || scale > 1)
		scale = 0.5f;
	return scale * PMSrc_HullDelta ();
}

/* -------------------------------------------------------------- eye height */

static float PMSrc_ViewHeight (void)
{
	return movevars.viewheight > 0 ? movevars.viewheight : PMSRC_VIEWHEIGHT_DEFAULT;
}

static float PMSrc_DuckViewHeight (void)
{
	return movevars.duckviewheight > 0 ? movevars.duckviewheight : PMSRC_DUCKVIEWHEIGHT_DEFAULT;
}

/*
==================
PMSrc_DuckFraction / PMSrc_SetDuckedEyeOffset
  (cpp:4258, CGameMovement::SetDuckedEyeOffset)

fraction 0 == standing, 1 == fully ducked.  The eye is the ONLY thing that
moves smoothly during a crouch: the hull snaps at the end of the transition,
the eye slides for the whole of it.  That slide is the camera smoothing you
feel in CS:S when you tap crouch.

WHY THIS IS DERIVED RATHER THAN WRITTEN AT EACH TRANSITION
----------------------------------------------------------
Source calls SetDuckedEyeOffset from four places inside Duck().  Doing the
same here would break at high framerates: this module runs a FIXED 66 Hz tick
and carries the remainder, so at 300 fps most usercmds run ZERO ticks -- and
on those the eye would keep whatever value the last command left, or worse,
whatever the entry seed wrote.  The result is visible jitter for the whole
0.4 s of the crouch.

So the fraction is computed as a pure function of the carried duck state
(ducktime + ducking + ducked + oldbuttons) once per move, after the ticks.
Same numbers, same spline, but the answer no longer depends on how many ticks
happened to fit in this command.

The three-state read needs oldbuttons, not just `ducked`: releasing crouch
PART WAY DOWN leaves ducking=true and ducked=false while running the UNDUCK
timeline (Duck() inverts the remaining time for exactly this case), so `ducked`
alone cannot tell a duck-in from a duck-out.

Source also corrects the ducked offset by how far apart the bottoms of the two
hulls are, because in HL2 the ducked hull's floor is not at the same height as the
standing one.  In the Source player convention both mins.z are 0 (the origin is
at the feet), so the correction is 0 here and is dropped rather than carried as
a constant zero.
==================
*/
static float PMSrc_DuckFraction (void)
{
	float secs;

	if (!pmove.ducking)
		return pmove.ducked ? 1.0f : 0.0f;

	secs = (PMSRC_DUCK_TIMER - pmove.ducktime) * 0.001f;
	if (secs < 0)
		secs = 0;

	if (pmove.oldbuttons & BUTTON_DUCK)		/* going down */
		return PMSrc_SimpleSpline (secs / PMSRC_TIME_TO_DUCK);

	return PMSrc_SimpleSpline (1.0f - (secs / PMSRC_TIME_TO_UNDUCK));
}

static void PMSrc_SetDuckedEyeOffset (float fraction)
{
	pmove.viewheight = (PMSrc_DuckViewHeight() * fraction) +
	                   (PMSrc_ViewHeight() * (1.0f - fraction));
}

/* P917: expose the unclipped posture and world-space limit to rendering.
   No filtering, new mover state, traces or physics/evidence changes. */
float PMSrc_UnclippedViewHeight (void)
{
	float fraction = PMSrc_DuckFraction();
	return PMSrc_DuckViewHeight() * fraction + PMSrc_ViewHeight() * (1.0f - fraction);
}

float PMSrc_ClipRenderEye (float rawheight, float worldlimit, float renderfeet)
{
	return max(0, min(rawheight, worldlimit - renderfeet));
}

/* P916: Source-derived 12-unit head clearance, view only. Sweep a valid body
   top rather than an eye-height top already inside a low roof (view > hull).
   This gives the same ceiling estimate without a startsolid blind spot. */
static void PMSrc_ClipEye (void)
{
	vec3_t end, savedmaxs;
	float nominal, top;
	trace_t tr;

	if (movevars.sourceversion < 11 || pmove.pm_type != PM_NORMAL)
		return;
	nominal = pmove.ducked && !pmove.ducking ? PMSrc_DuckViewHeight() : PMSrc_ViewHeight();
	VectorCopy(pmove.player_maxs, savedmaxs);
	top = min(savedmaxs[2], nominal);
	pmove.player_maxs[2] = top;
	VectorCopy(pmove.origin, end);
	end[2] += nominal + 12 - top;
	tr = PMSrc_TraceHull(pmove.origin, end);
	VectorCopy(savedmaxs, pmove.player_maxs);
	if (tr.startsolid || tr.allsolid)
		pmove.viewheight = min(pmove.viewheight, max(0, top - 12));
	else if (tr.fraction < 1)
		pmove.viewheight = min(pmove.viewheight, max(0, top + tr.endpos[2] - pmove.origin[2] - 12));
}

/* -------------------------------------------------------------- categorize */

/*
  FTESurf Patch 176.  Source's trace_t::DidHit() is
  `fraction < 1 || allsolid || startsolid`, NOT `fraction < 1`.  The two
  disagree in exactly the case the edge fix below cares about -- a trace that
  begins inside a brush reports fraction 1 and has certainly hit something --
  so the distinction is load-bearing here even though it is invisible
  elsewhere in this file.
*/
static qboolean PMSrc_TraceDidHit (trace_t *tr)
{
	return (tr->fraction < 1.0f || tr->allsolid || tr->startsolid);
}

/*
  The velocity the NEXT tick will start from, before it collides with
  anything: PMSrc_StartGravity's half step.  Pure -- no globals, no traces --
  so pm_selftest can pin it with no map loaded.
*/
static void PMSrc_NextTickVelocity (vec3_t vel, float dt, float gravity,
                                    float entgravity, vec3_t out)
{
	if (!entgravity)
		entgravity = 1.0f;
	VectorCopy (vel, out);
	out[2] -= entgravity * gravity * 0.5f * dt;
}


/*
==================
PMSrc_SlopeLandingGains   (cpp:1857)

The slope rule, factored out of PMSrc_CategorizePosition so that the one part
of Patch 176 that is pure arithmetic can be tested without a map.

`nextvel` is next tick's velocity (PMSrc_NextTickVelocity, possibly already
clipped once by the edge fix -- see the note there).  This clips it against
the candidate landing plane into `out`, and returns whether that collision
GAINS horizontal speed over `curvel`.

That single comparison is both of Momentum's slope cvars at once:

  * downhill, the collision converts fall into forward motion, |out.xy| rises,
    and we adopt it.  That is mom_mv_fix_downhill_slopes: the gain from the
    collision is never missed.
  * uphill, the collision is a tax -- stock Source robs you of speed you
    already had -- so we decline it and keep what we came in with.  That is
    mom_mv_fix_uphill_slopes: ground first where a collision would cost speed.

The plan wrote this as (vel, normal, dt, gravity); it did not survive contact
with the reference, because when the edge fix runs and its fall trace hits,
cpp:1792 clips vecNextVelocity a FIRST time against the fall plane and the
half step of gravity has already been spent.  Recomputing it here would apply
gravity twice on exactly the frames the edge fix exists for.  So the caller
owns the gravity step and this owns the clip.
==================
*/
static qboolean PMSrc_SlopeLandingGains (vec3_t nextvel, vec3_t curvel,
                                         vec3_t normal, vec3_t out)
{
	float after, before;

	PMSrc_ClipVelocity (nextvel, normal, out, 1.0f);

	after  = out[0]    * out[0]    + out[1]    * out[1];
	before = curvel[0] * curvel[0] + curvel[1] * curvel[1];

	return after > before;
}

/*
==================
PMSrc_WouldEdgebug   (cpp:1761)

Momentum's sv_edge_fix.  Answers one question: if we DON'T ground the player
now, would they still be on the ground one tick from now?

An edgebug is landing on the very lip of a ramp and sliding off it in the same
tick, so the game grounds you, zeroes your fall, and then drops you again --
free speed, and stock Source hands it out or withholds it depending on where
in the tick you happened to arrive.  That is the RNG.  Simulating the tick
forward removes it in both directions: a genuine edgebug becomes reliable
rather than lucky, and an accidental one stops happening at all.

Three traces, and only on the frame a landing is being considered:

  1. the fall -- where the next tick's velocity would carry us.  Skipped when
     the ground trace already reported fraction 0, i.e. we are flush against
     the surface already;
  2. the slide -- clip against what we fell into, then run the FULL tick along
     the surface.  cpp:1794 is explicit that this uses the whole frametime
     rather than the remainder, so a max-distance edgebug is consistent;
  3. the ground test under wherever that ended up.

`nextvel` is updated by step 2's clip, exactly as cpp:1792 does, because the
caller then clips it a second time against the landing plane.

Dropped from the reference deliberately: cpp:1774's GetInteraction(0) branch,
which reuses the collision this player already recorded this tick when the
ground trace came back flush.  We keep no per-tick collision record and adding
one for this would be a large change for one fallback; the reference's own
third branch (cpp:1783, `pmFall = pm`) is what it uses when that record is
absent, and that is what we use always.
==================
*/
static qboolean PMSrc_WouldEdgebug (trace_t *ground, vec3_t nextvel)
{
	trace_t	fall, slide, under;
	vec3_t	end, gpoint;

	if (ground->fraction != 0.0f)
	{
		VectorMA (pmove.origin, pms_frametime, nextvel, end);
		fall = PMSrc_TraceHull (pmove.origin, end);
	}
	else
		fall = *ground;

	if (!PMSrc_TraceDidHit (&fall))
		return true;			/* misses the ground entirely next tick */

	PMSrc_ClipVelocity (nextvel, fall.plane.normal, nextvel, 1.0f);

	VectorMA (fall.endpos, pms_frametime, nextvel, end);
	slide = PMSrc_TraceHull (pmove.origin, end);

	VectorCopy (slide.endpos, gpoint);
	gpoint[2] -= PMSrc_GroundTraceDist ();
	under = PMSrc_TraceHull (slide.endpos, gpoint);

	return !PMSrc_TraceDidHit (&under);
}

/*
==================
PMSrc_CategorizePosition   (cpp:3786)

Ground detection, and therefore surf detection.  Four things differ from
PM_CategorizePosition:

  * The "moving up too fast to be on ground" threshold is 140, not 180.
  * A failed ground trace retries in four quadrants, so standing on the
    corner of a ledge still counts as ground.
  * surfaceFriction drops to 0.25 while airborne and moving upward, which
    feeds back into Accelerate/AirAccelerate.
  * (Patch 176) finding a standable plane is not the same as landing on it.
    See the landing decision below.
==================
*/
static void PMSrc_CategorizePosition (void)
{
	vec3_t		point;
	trace_t		pm;
	float		standable = PMSrc_Standable();
	int			cont;
	qboolean	entryground = pmove.onground;

	/* Full grip until this call finds otherwise: the last tick's value must not linger. */
	pmove.surfacefriction = 1.0f;

	VectorCopy (pmove.origin, point);
	point[2] -= PMSrc_GroundTraceDist ();

	if (pmove.velocity[2] > PMSRC_NON_JUMP_VELOCITY)
	{
		pmove.onground = false;
		VectorClear (pmove.groundnormal);

		/* FTESurf Patch 280: Momentum's slide state is the TRIGGER the player is
		   inside, which an ascent does not leave; ours is what the ground probe
		   found, and this arm skips the probe.  So probe anyway -- for contact
		   only, never for ground -- or a slider crossing 140 u/s of rise (the
		   crest of any stayonslide or disablegravity ramp) would have gravity,
		   jump and duck fall back to their no-slide rules mid-slide.  One hull
		   trace per tick, and only on a map that has a func_slide. */
		pms_slidecontact = 0;
		if (pms_anyslide)
		{
			pm = PMSrc_TraceHull (pmove.origin, point);
			pms_slidecontact = PMSrc_SlideFlagsOfTrace (&pm);
		}
	}
	else
	{
		qboolean overportal = false;
		pm = PMSrc_TraceHull (pmove.origin, point);
		if (pms_haveportals && pm.fraction < 1.0f && pmove.physents[pm.entnum].isportal == PM_PORTAL_CONTACT)
		{	/* P1929: over an open portal there is no ground, and a quarter of the hull reaching past the opening must
			   not find some.  One whose exit is blocked is the plain surface it is on. */
			physent_t *pe = &pmove.physents[pm.entnum];
			overportal = PM_ContactPortalOpen (pe);
			if (!overportal)
			{
				pe->nonsolid = true;
				pm = PMSrc_TraceHull (pmove.origin, point);
				pe->nonsolid = false;
			}
		}

		if (!overportal && movevars.groundquadrants && (pm.fraction == 1.0f || pm.plane.normal[2] < standable))
		{
			/* The whole hull met air or a steep face.  One quarter of it may
			   still rest on something flat enough, so ask each in turn.  cpp:3859.

			   This is Momentum's TryTouchGroundInQuadrants
			   (mom_gamemovement.cpp:1737) and today's
			   mom_mv_check_ground_quadrants: where the floor is not level, each
			   quarter of the hull gets a ground test of its own, and one that
			   passes will do.  We have always done it; Patch 172 only
			   makes it switchable, so it can be taken out of the picture when
			   something else is being bisected. */
			trace_t best = pm;
			vec3_t savemins, savemaxs;
			vec3_t qmins, qmaxs;
			int q;
			float halfx, halfy;

			VectorCopy (pmove.player_mins, savemins);
			VectorCopy (pmove.player_maxs, savemaxs);
			halfx = (savemaxs[0] - savemins[0]) * 0.5f;
			halfy = (savemaxs[1] - savemins[1]) * 0.5f;

			for (q = 0; q < 4; q++)
			{
				VectorCopy (savemins, qmins);
				VectorCopy (savemaxs, qmaxs);
				if (q & 1)	qmins[0] += halfx; else qmaxs[0] -= halfx;
				if (q & 2)	qmins[1] += halfy; else qmaxs[1] -= halfy;

				VectorCopy (qmins, pmove.player_mins);
				VectorCopy (qmaxs, pmove.player_maxs);

				pm = PMSrc_TraceHull (pmove.origin, point);
				if (pm.fraction < 1.0f && pm.plane.normal[2] >= standable)
				{
					best = pm;
					break;
				}
			}

			VectorCopy (savemins, pmove.player_mins);
			VectorCopy (savemaxs, pmove.player_maxs);
			pm = best;
		}

		/* FTESurf Patch 280: what is under the probe.  Read AFTER the quadrant
		   retest so a slide found under one corner counts, as it would ground. */
		pms_slidecontact = PMSrc_SlideFlagsOfTrace (&pm);

		if (pm.fraction == 1.0f || pm.plane.normal[2] < standable)
		{
			pmove.onground = false;
			VectorCopy (pm.plane.normal, pmove.groundnormal);

			/* Moving up while airborne: quarter friction.  cpp:3868. */
			if (pmove.velocity[2] > 0.0f)
				pmove.surfacefriction = 0.25f;
		}
		else if (pms_slidecontact && !PMSrc_SlideAllowsJumpNow (pms_slidecontact))
		{
			/* FTESurf Patch 280: a standable plane that belongs to a func_slide.
			   Momentum's SetGroundEntity (cpp:2995-3010) is handed pm and drops
			   it -- ground stays NULL -- unless the slide allows the jump being
			   asked for right now, in which case grounding proceeds below so
			   CheckJumpButton finds a floor.  surfacefriction is NOT quartered:
			   that is the no-standable-plane arm above (cpp:1739-1747), and here
			   there is a real surface under us.  This is the whole of "slides at
			   shallow angles": no ground means no Friction, no WalkMove, AirMove's
			   30 u/s cap, and gravity clipped along the face every tick.

			   DELIBERATE DEVIATION, so nobody re-ports it by accident: in the
			   reference the landing decision (cpp:1750-1865) runs first, on every
			   slide tick, and its slope-fix adoption of the clipped NEXT-tick
			   velocity (cpp:1857-1860) precedes the SetGroundEntity that drops
			   the ground -- so a trigger slide re-adopts a half-gravity-projected
			   velocity every tick it gains 2d speed, on top of both gravity
			   half-steps.  The shipped func_slide's C++ is not public, that
			   compounding is a quirk of the trigger's code path rather than a
			   documented rule, and it would make the B arm's acceleration
			   unpredictable; so the landing block is skipped here and a slide
			   accelerates at exactly g*sin(theta) along the face.  To port the
			   reference literally instead: delete this arm and, at the end of
			   the Patch 176 block, before 'if (!grounded)', add
			   'if (pms_slidecontact && !PMSrc_SlideAllowsJumpNow (pms_slidecontact)) grounded = false;'. */
			pmove.onground = false;
			VectorCopy (pm.plane.normal, pmove.groundnormal);
		}
		else
		{
			/* ---- FTESurf Patch 176: the landing decision  (cpp:1750) ----

			   A standable plane is under us.  Stock Source grounds on it, full
			   stop, and that is the single largest source of surf RNG: whether
			   you land on a ramp or keep riding it is decided by where inside
			   a 1.5-unit band the tick boundary happened to fall.

			   Momentum decides it by looking one tick ahead instead.  Both
			   halves below run ONLY on the airborne -> grounded transition;
			   once you are standing, nothing here is reachable, which is why
			   walking and prestrafe are untouched by this patch.

			   This is cpp:1847-1864, the sv_rngfix_enable == 0 arm.  The other
			   arm (cpp:1812) skips the 140 test entirely on modes that allow
			   bhop, which for us would mean pm_autobunny silently disabling
			   half the fix; rngfix ships off in this tree and that arm is the
			   less tested of the two, so this is the one to port. */
			qboolean wasonground = pmove.onground;
			qboolean grounded = true;

			/* P1709: Source with sv_optimizedmovement does not categorize at the top of a tick
			   (gamemovement.cpp PlayerMove), so a body still rising past 140 u/s when the last tick
			   ended (before its FinishGravity) lands at the END of this one; ours landed here and
			   jumped a tick early from up to pm_groundtracedist above an upslope.  Any other airborne
			   body is grounded here as before: QC clears FL_ONGROUND on a teleport or load and this is
			   what re-grounds it, as m_bGameCodeMovedPlayer does in Source. */
			if (!wasonground && pms_topcat && PMSrc_RNGFix () &&
				pmove.velocity[2] + (movevars.entgravity ? movevars.entgravity : 1) * movevars.gravity * 0.5f * pms_frametime > PMSRC_NON_JUMP_VELOCITY)
				grounded = false;
			else if (!wasonground && PMSrc_RNGFix ())
			{
				/* P1709: the sv_rngfix_enable arm (cpp:1806-1838).  Every mode we run can bhop, so a
				   standable plane always lands; the next tick's clip is adopted only if it gains 2D
				   speed.  An uphill landing keeps what it came in with, at any vertical speed. */
				vec3_t	nextvel, clipped;

				PMSrc_NextTickVelocity (pmove.velocity, pms_frametime,
					movevars.gravity, movevars.entgravity, nextvel);
				if (movevars.fixedges &&
					!(movevars.autobunny && (pmove.cmd.buttons & BUTTON_JUMP)) &&
					PMSrc_WouldEdgebug (&pm, nextvel))
					grounded = false;
				else if (PMSrc_SlopeLandingGains (nextvel, pmove.velocity, pm.plane.normal, clipped))
					VectorCopy (clipped, pmove.velocity);
			}
			else if (!wasonground && (movevars.fixslopes || movevars.fixedges))
			{
				vec3_t	nextvel, clipped;
				qboolean gains;

				PMSrc_NextTickVelocity (pmove.velocity, pms_frametime,
					movevars.gravity, movevars.entgravity, nextvel);

				/* Holding jump with autobunny means the player has already
				   asked not to be on the ground next tick, so simulating a
				   landing to decide whether to allow one is meaningless.
				   cpp:1761's HasAutoBhop() && IN_JUMP. */
				if (movevars.fixedges &&
					!(movevars.autobunny && (pmove.cmd.buttons & BUTTON_JUMP)))
				{
					if (PMSrc_WouldEdgebug (&pm, nextvel))
						grounded = false;
				}

				if (movevars.fixslopes)
				{
					gains = PMSrc_SlopeLandingGains (nextvel, pmove.velocity,
					                                 pm.plane.normal, clipped);

					/* A plane that would still be throwing us upward at more
					   than 140 u/s next tick is a ramp we are riding, not a
					   floor we have landed on.  cpp:1853.

					   Momentum leaves this test OUTSIDE sv_slope_fix, so it
					   applies even with every fix off.  We bind it to
					   pm_fixslopes on purpose: these cvars exist so a
					   regression can be bisected against the build before
					   them, and `pm_fixslopes 0 pm_fixedges 0` has to be
					   exactly that build -- stock Source, ground on the first
					   standable plane -- or it is not a bisection.  The
					   Momentum-faithful setting is the default, 1. */
					if (clipped[2] > PMSRC_NON_JUMP_VELOCITY)
						grounded = false;

					/* Adopt only if we are actually landing.  Declining the
					   landing and keeping the collision's velocity would be
					   the worst of both: cpp:1857 is inside the accept. */
					else if (grounded && gains)
						VectorCopy (clipped, pmove.velocity);
				}
			}

			if (!grounded)
			{
				/* Declined.  Stay airborne against the plane we are touching.
				   Note the reference does NOT drop surfacefriction to 0.25
				   here -- that is the no-standable-plane case above, and there
				   is a real surface under us. */
				pmove.onground = false;
				VectorCopy (pm.plane.normal, pmove.groundnormal);
			}
			else
			{
				pmove.onground = !pm.startsolid;
				if (pmove.onground)
				{
					pms_interacted = true;	/* P1709: SetGroundEntity's interaction */
					/* P1713: Source's SetGroundEntity zeroes vertical speed whenever it sets a ground
					   (gamemovement.cpp; Momentum's override goes through it too).
					   At the foot of FullWalkMove that changes nothing, but a landing made BEFORE this
					   tick's jump -- the top-of-tick categorize after a teleport or a load, an unduck
					   onto the floor, a ladder's -- otherwise hands CheckJumpButton the fall: ahop_coast's
					   teleport exits arrive falling at 298 u/s and the jump came out at 0, a tick late.
					   Frozen states (PM_NONE/PM_FREEZE) are ours, not Source's, and keep their speed. */
					if (movevars.sourceversion >= 15 && pmove.pm_type != PM_NONE && pmove.pm_type != PM_FREEZE)
						pmove.velocity[2] = 0;
				}
				if (!wasonground && pmove.onground)
					pmove.landticks = 0;	/* Patch 882: Momentum's OnLand, m_iLandTick */
				pmove.groundent = pm.entnum;
				VectorCopy (pm.plane.normal, pmove.groundnormal);
				pmove.waterjumptime = 0;

				if (pm.entnum > 0)
					PM_AddTouchedEnt (pm.entnum);
			}
		}
	}

	if (entryground && !pmove.onground)
		pms_interacted = true;	/* P1709: leaving the ground (cpp:3054-3060) */

	/* Water level, same scheme as PM_CategorizePosition. */
	pmove.waterlevel = 0;
	pmove.watertype = FTECONTENTS_EMPTY;

	VectorCopy (pmove.origin, point);
	point[2] = pmove.origin[2] + pmove.player_mins[2] + 1;
	cont = PM_PointContents (point);
	if (cont & FTECONTENTS_FLUID)
	{
		pmove.watertype = cont;
		pmove.waterlevel = 1;
		point[2] = pmove.origin[2] + (pmove.player_mins[2] + pmove.player_maxs[2]) * 0.5f;
		cont = PM_PointContents (point);
		if (cont & FTECONTENTS_FLUID)
		{
			pmove.waterlevel = 2;
			point[2] = pmove.origin[2] + pmove.player_maxs[2] - 2;
			cont = PM_PointContents (point);
			if (cont & FTECONTENTS_FLUID)
				pmove.waterlevel = 3;
		}
	}
}

/* ------------------------------------------------------------------- duck */

static qboolean PMSrc_CanUnduck (void)
{
	trace_t trace;
	vec3_t newOrigin;
	vec3_t savemins, savemaxs;
	qboolean ok;

	VectorCopy (pmove.origin, newOrigin);

	/* Patch 280: sliding counts as grounded here (cpp:722).  The FGD wants a
	   crouch on a slide, and getting up from it, to go as on a plain floor. */
	if (!pmove.onground && !pms_slidetick)
	{
		/* Standing up in mid-air drops the origin back down by the same amount
		   ducking raised it, so test the move that would actually happen. */
		newOrigin[2] -= PMSrc_AirDuckShift ();
	}

	/* Test with the STANDING hull -- that is what we would become.  This MUST go
	   through PMSrc_ApplyStandHull: pms_standmaxs[2] is whatever the entity last
	   reported, which is the DUCKED height for the whole time this function is
	   worth calling.  See the comment on PMSrc_ApplyStandHull. */
	VectorCopy (pmove.player_mins, savemins);
	VectorCopy (pmove.player_maxs, savemaxs);
	PMSrc_ApplyStandHull ();

	trace = PMSrc_TraceHull (pmove.origin, newOrigin);
	ok = !(trace.startsolid || trace.fraction != 1.0f);

	VectorCopy (savemins, pmove.player_mins);
	VectorCopy (savemaxs, pmove.player_maxs);

	return ok;
}

static void PMSrc_FinishDuck (void)
{
	if (pmove.ducked)
	{
		if (PMSrc_RNGFix () == 3)
			pmove.ducking = false;	/* P1709: Momentum's FinishDuck always ends the transition (cpp:1109) */
		return;
	}

	pmove.ducked = true;
	pmove.ducking = false;

	/* On the ground the feet stay put (both hulls have mins.z == 0 in the
	   Source convention, so the ground adjustment is a no-op).  In mid-air
	   the origin comes UP by the view-scaled half of the hull difference --
	   this is the crouch-jump, and at 0.5 the box also loses the other half
	   off the TOP. */
	if (!pmove.onground && !pms_slidetick)	/* Patch 280: cpp:1124, sliding ducks like ground */
		pmove.origin[2] += PMSrc_AirDuckShift ();

	/* In mid-air the eye SNAPS here.  Unlike build 40, that IS visible: the
	   origin rises 8.5 while the eye offset drops the full 17, so the absolute
	   eye falls by 8.5 -- exactly as the head does.  Momentum behaves the same
	   way and for the same reason.  PMSrc_DuckFraction picks the value up from
	   the state at the end of the move. */
	PMSrc_ApplyHull ();
	PMSrc_CategorizePosition ();
}

static void PMSrc_FinishUnDuck (void)
{
	if (!pmove.onground && !pms_slidetick)	/* Patch 280: cpp:1065 */
		pmove.origin[2] -= PMSrc_AirDuckShift ();

	pmove.ducked = false;
	pmove.ducking = false;
	pmove.ducktime = 0;

	PMSrc_ApplyHull ();
	PMSrc_CategorizePosition ();
}

/*
  The maxspeed this tick actually runs at, after every modifier Source applies
  before CheckParameters.  They scale the speed limit rather than the move
  values, so they hold for CheckParameters' clamp as well as for Accelerate.
  Tiredness is not among them: it leaves the limit alone (Patch 3034).

  Walk (FTESurf Patch 171): CS:S walks by REDUCING m_flMaxSpeed by
  CS_PLAYER_SPEED_WALK_MODIFIER in CCSPlayer::HandleSpeedChanges.  Quake
  instead scales the move VALUES clientside with cl_movespeedkey, and FTESurf
  used to borrow that -- which only gives the right answer while
  cl_forwardspeed happens to equal maxspeed, because once the values exceed it
  the clamp is what decides everything.  That coupling is why raising the move
  values to Momentum's 450 would otherwise have turned the walk key into a 0.9x
  amble.  Here it is 0.52 of whatever maxspeed currently is, for free, and it
  compounds with the duck crop exactly as Source's does (Duck() runs later).

  No per-command state: Source tracks m_bIsWalking across the button edge, but
  what it derives is a pure function of the button, so reading the bit is
  identical and needs nothing added to pmsourcestate_t.
*/
/* P1074: readonly input-state query; never borrow a previous player's pmove. */
float PMSrc_MaxSpeedForInputs (int pm_type, int buttons)
{
	float ms = movevars.maxspeed > 0 ? movevars.maxspeed : 250;
	qboolean spec = (pm_type == PM_SPECTATOR || pm_type == PM_OLD_SPECTATOR);

	if (!spec && movevars.walkspeed > 0 && (buttons & BUTTON_SPEED))
		ms *= movevars.walkspeed;

	//Patch 1589: HL2 sprints on +speed, HL2_SPRINT_SPEED / HL2_NORM_SPEED of whatever maxspeed is.
	if (!spec && PM_ProfileHL2(movevars.profilekind) && (buttons & BUTTON_SPEED))
		ms = ms * 320 / 190;

	return ms;
}

static float PMSrc_EffectiveMaxSpeed (void)
{
	int buttons = pmove.cmd.buttons;
	if (PM_ProfileHL2(movevars.profilekind) && pmove.ducked)
		buttons &= ~BUTTON_SPEED;	//Patch 1589: HL2's CanSprint refuses while fully ducked
	return PMSrc_MaxSpeedForInputs(pmove.pm_type, buttons);
}

/*
  Scale move inputs, never the velocity the player already has.
  Base Source scales by 1/3; CS:S uses its own 0.34 speed modifier, which is
  what produces the familiar 85 u/s crouch speed from a 250 u/s run.
*/
static void PMSrc_CropDuckMove (void)
{
	float frac = movevars.duckspeed > 0 ? movevars.duckspeed : PMSRC_DUCK_SPEED_MODIFIER;
	pms_forwardmove *= frac;
	pms_sidemove    *= frac;
	pms_upmove      *= frac;
}

static void PMSrc_HandleDuckingSpeedCrop (void)
{
	if (pmove.ducked && pmove.onground)
		PMSrc_CropDuckMove ();
}

// P2676: Momentum records the reduced wish on both edges of an airborne
// crouch. Sample before Duck changes the hull. A ground takeoff already
// passes through the ground crop; never charge it twice.
static qboolean PMSrc_CropAirDuck (void)
{
	return movevars.sourceversion >= 24 && pmove.pm_type == PM_NORMAL &&
		!pmove.onground && (pmove.ducked || (pmove.cmd.buttons & BUTTON_DUCK));
}

/*
==================
PMSrc_Duck   (cpp:4316)

The CS:S subset.  Source's duck-jump machinery (m_flJumpTime / bInDuckJump)
is gated on `gpGlobals->maxClients == 1` at cpp:2530 -- it only ever runs in
single-player HL2 -- so in a CS:S build bDuckJump is permanently false and
that whole branch is dead.  This implements what is left, which is the duck
and unduck transitions.
==================
*/
static void PMSrc_Duck (void)
{
	int buttonsChanged  = (pmove.oldbuttons ^ pmove.cmd.buttons);
	int buttonsPressed  = buttonsChanged & pmove.cmd.buttons;
	int buttonsReleased = buttonsChanged & pmove.oldbuttons;
	qboolean bInAir  = !pmove.onground && !pms_slidetick;	/* Patch 280: cpp:949-955 and :1022, "(!bIsSliding && bInAir)" -- sliding counts as ground for the duck timer */
	qboolean bInDuck = pmove.ducked;
	qboolean wantduck = (pmove.cmd.buttons & BUTTON_DUCK) ? true : false;

	if (wantduck)
		pmove.oldbuttons |= BUTTON_DUCK;
	else
		pmove.oldbuttons &= ~BUTTON_DUCK;

	if (pmove.pm_type == PM_DEAD)
		return;

	PMSrc_HandleDuckingSpeedCrop ();

	if (!wantduck && !pmove.ducking && !bInDuck)
		return;

	if (wantduck)
	{
		if ((buttonsPressed & BUTTON_DUCK) && !bInDuck)
		{
			pmove.ducktime = PMSRC_DUCK_TIMER;
			pmove.ducking = true;
		}

		if (pmove.ducking)
		{
			float flDuckMilliseconds = PMSRC_DUCK_TIMER - pmove.ducktime;
			float flDuckSeconds;
			if (flDuckMilliseconds < 0)
				flDuckMilliseconds = 0;
			flDuckSeconds = flDuckMilliseconds * 0.001f;

			/* Ducking in the air is INSTANT -- that is the crouch-jump and
			   the mid-air hull shrink surf maps are built around. */
			if (flDuckSeconds > PMSRC_TIME_TO_DUCK || bInDuck || bInAir)
				PMSrc_FinishDuck ();
			/* else: mid-transition on the ground.  The hull stays the full 72
			   units; only the eye slides, and PMSrc_DuckFraction derives that
			   from ducktime after the tick loop.  cpp:4405. */
		}
	}
	else
	{
		/* Released duck part-way through ducking: invert the remaining time
		   so the unduck takes proportionally as long.  cpp:4437-4448. */
		if ((buttonsReleased & BUTTON_DUCK))
		{
			if (bInDuck)
				pmove.ducktime = PMSRC_DUCK_TIMER;
			else if (pmove.ducking && !pmove.ducked)
			{
				float unduckMs   = 1000.0f * PMSRC_TIME_TO_UNDUCK;
				float duckMs     = 1000.0f * PMSRC_TIME_TO_DUCK;
				float elapsedMs  = PMSRC_DUCK_TIMER - pmove.ducktime;
				float fracDucked = elapsedMs / duckMs;
				pmove.ducktime = PMSRC_DUCK_TIMER - unduckMs + fracDucked * unduckMs;
			}
		}

		if (PMSrc_CanUnduck ())
		{
			if (pmove.ducking || pmove.ducked)
			{
				float flDuckMilliseconds = PMSRC_DUCK_TIMER - pmove.ducktime;
				float flDuckSeconds;
				if (flDuckMilliseconds < 0)
					flDuckMilliseconds = 0;
				flDuckSeconds = flDuckMilliseconds * 0.001f;

				if (flDuckSeconds > PMSRC_TIME_TO_UNDUCK || bInAir)
					PMSrc_FinishUnDuck ();
				else
					pmove.ducking = true;	/* standing back up; cpp:4470 */
			}
		}
		else
		{
			/* Stuck under something.  Stay ducked and reset the timer so we
			   pop up the moment we clear it. */
			if (pmove.ducktime != PMSRC_DUCK_TIMER)
			{
				pmove.ducktime = PMSRC_DUCK_TIMER;
				pmove.ducked = true;
				pmove.ducking = false;
				PMSrc_ApplyHull ();
			}
		}
	}
}

/* ------------------------------------------------------------------- jump */

/*
==================
PMSrc_CheckJumpButton   (cpp:2376)

Two details that are easy to get wrong and both matter:

  * The impulse is ADDED to velocity[2] when standing, but ASSIGNED when
    ducked (cpp:2474-2487).  Adding is what lets you keep upward velocity
    from a ramp.
  * FinishGravity() is called HERE, and again at the end of FullWalkMove --
    so on the jump tick, gravity's second half is applied twice.  That is
    real Source behaviour (cpp:2520 and cpp:2133) and it is why the measured
    apex is slightly under the 45 units the continuous maths predicts.
    Do not "fix" this.
==================
*/
/* Patch 882: momcool in whole ticks, rounded up (0.2 s at 0.015 is 14). */
static int PMSrc_BhopCooldownTicks (void)
{
	if (!(pmove.momcool > 0) || pms_frametime <= 0)
		return 0;
	return (int)ceil (min (pmove.momcool, 60.0f) / pms_frametime - 0.001f);
}

/* Patch 1589: HL2's single-player jump boost (gamemovement.cpp CheckJumpButton, HL2_DLL,
   maxClients 1), along the flat view axis. pre: fmove * frac, unclamped (accelerated hopping).
   post: clamped to maxspeed * (1 + frac), but the sign still comes from fmove after the clamp,
   so a negative remainder speeds up a player facing away from the travel direction (ABH). */
static void PMSrc_HL2JumpBoost (void)
{
	vec3_t axis;
	float frac = ((pmove.cmd.buttons & BUTTON_SPEED) || pmove.ducked) ? 0.1f : 0.5f;
	float add;

	VectorSet (axis, pms_forward[0], pms_forward[1], 0);
	VectorNormalize (axis);
	if (movevars.profilekind == PMPROFILE_HL2POST || PMSrc_RNGFix () == 3)
	{
		float limit = pms_maxspeed * (1 + frac);
		float speed = sqrt (pmove.velocity[0]*pmove.velocity[0] + pmove.velocity[1]*pmove.velocity[1]);
		add = fabs (pms_forwardmove * frac);
		if (add + speed > limit)
			add -= add + speed - limit;
		if (pms_forwardmove < 0)
			add = -add;
	}
	else
		add = pms_forwardmove * frac;
	pmove.velocity[0] += axis[0] * add;
	pmove.velocity[1] += axis[1] * add;
}

static qboolean PMSrc_CheckJumpButton (void)
{
	float flMul;

	if (pmove.pm_type == PM_DEAD)
	{
		pmove.oldbuttons |= BUTTON_JUMP;
		return false;
	}

	if (pmove.waterjumptime || (movevars.sourceversion >= 11 && pmove.waterjumpremaining > 0))
		return false;

	if (pmove.waterlevel >= 2)
	{	/* swim up */
		if (pmove.watertype == FTECONTENTS_WATER)
			pmove.velocity[2] = 100;
		else if (pmove.watertype == FTECONTENTS_SLIME)
			pmove.velocity[2] = 80;
		else
			pmove.velocity[2] = 50;
		pmove.oldbuttons |= BUTTON_JUMP;
		return false;
	}

	if (!pmove.onground)
	{
		pmove.oldbuttons |= BUTTON_JUMP;
		return false;	/* in air, so no effect */
	}

	/* Patch 882: limitmovement's "prevent bhopping" (cpp:1359).  Refused without
	   marking the button held, so a held jump goes as the cooldown ends. */
	if (movevars.sourceversion >= 10 && (pmove.momlimit & PMLIM_BHOP) &&
		pmove.landticks < PMSrc_BhopCooldownTicks ())
		return false;

	/* Must release and re-press to jump again -- unless autobunny is on,
	   which is how every surf server is configured. */
	if (!movevars.autobunny && (pmove.oldbuttons & BUTTON_JUMP))
		return false;

	/* P1709: Momentum's ahop cannot jump in the unduck transition (cpp:1390-1394). */
	if (PMSrc_RNGFix () == 3 && pmove.ducking && pmove.ducked && !(pmove.cmd.buttons & BUTTON_DUCK))
		return false;

	pmove.onground = false;
	pmove.jump_held = true;
	pms_interacted = true;	/* P1709: leaving the ground is an interaction (cpp:3054-3060) */

	flMul = movevars.jumpvelocity;
	if (flMul <= 0)
		flMul = 268.3281572999747f;

	/* ASSIGN while ducking, ADD while standing -- and "ducking" means Source's
	   `m_bDucking || FL_DUCKING`, i.e. the TRANSITION counts, not just the
	   finished duck (cpp:2472).  We tested only pmove.ducked, which is
	   FL_DUCKING alone, and that is worth almost exactly two units of height.

	   The tick applies gravity in three half-steps -- StartGravity before this,
	   FinishGravity at the end of this function, and FinishGravity again at the
	   end of FullWalkMove -- and at 800/66.67Hz a half-step is 6.0 u/s.  So
	   velocity[2] is -6 when we get here.

	   MEASURE THE HEIGHT AGAINST THE VELOCITY THE MOVE IS PERFORMED WITH.  This
	   is leapfrog integration: the drift uses the mid-step velocity, so the
	   apex is (v_drift + g*dt/2)^2 / 2g and NOT v_end^2 / 2g -- taking v_end
	   loses the 3.8 units the jump tick itself travels.

	     ADD    -> 262.33 here, drift 256.33, apex (256.33+6)^2/1600 = 43.01
	     ASSIGN -> 268.33 here, drift 262.33, apex (262.33+6)^2/1600 = 45.00

	   -- the assign throws away that first -6, which is the whole difference.
	   (Patch 168's block below explains why the 43.01 is the anomaly and 45.00
	   is the honest number, and how pm_normalizejump gets both to 45.00.)

	   The ground duck takes 0.4s, and that window is where most crouch-jumps
	   are actually pressed -- so the case Source gives the HIGHER jump to was
	   the one case we gave the lower one.  pm_selftest pins both. */
	/*
	  FTESurf Patch 168: Momentum's mom_mv_normalize_jump_height.

	  Everything above this comment describes stock Source, and stock Source's
	  jump height is NOT constant.  Work the tick through, at 800/66.67Hz where
	  a half-step of gravity is 6.0 u/s.  The height a leapfrog integrator
	  actually reaches is (v_drift + g*dt/2)^2 / 2g, where v_drift is the
	  velocity the move is performed with -- NOT the velocity left at the end of
	  the tick, which is half a step later:

	    ADD     StartGravity -6, +268.33, FinishGravity -6  -> drift 256.33 -> 43.01 units
	    ASSIGN  StartGravity -6, =268.33, FinishGravity -6  -> drift 262.33 -> 45.00 units

	  Two units, on every jump you take without crouching, and it is the whole
	  of "I can't make jumps here that I can make in Momentum".

	  Look at where the two units GO and the fix writes itself.  The ADD case
	  loses exactly one half-step because FinishGravity is charged twice on a
	  jump tick -- once here, once at the end of FullWalkMove -- and the ASSIGN
	  case only looks correct because throwing away StartGravity's half-step
	  happens to cancel the duplicate.  Two bugs cancelling is not the same as
	  no bug: the cancellation holds only from rest, and ASSIGN additionally
	  discards any real upward velocity you had, which CategorizePosition
	  permits up to NON_JUMP_VELOCITY (140 u/s) of.

	  So normalising is not a fudge factor.  Add unconditionally (which is what
	  keeps ramp-given rise) and drop the duplicate FinishGravity, and the
	  height becomes

	      (v0 - g*dt/2 + I + g*dt/2)^2 / 2g  ==  (v0 + I)^2 / 2g

	  -- exactly the ideal apex, free of dt, free of duck state, and still
	  additive over whatever vertical speed you brought with you.  At the
	  defaults that is 268.3281572999747^2 / 1600 = 45.0 units flat.

	  pm_normalizejump 0 restores stock Source verbatim, and pm_selftest pins
	  both sets of numbers so neither can drift.

	  NOT IMPLEMENTED: Momentum's mode 2, which evens out the landing height and
	  nothing else, ladder jumps excepted.  It is a separate correction.  Any
	  non-zero value here means mode 1.
	*/
	/*
	  FTESurf Patch 241 -- AND THE OTHER HALF OF WHAT PATCH 168 REMOVED.

	  Patch 168's argument above is right about the ADD and wrong about what it
	  cost.  Stock Source ASSIGNS while ducked or mid-duck, and that assign was
	  doing two jobs: buying back the duplicate FinishGravity (which normalising
	  handles properly), and CAPPING the jump when you arrive already rising.
	  Normalising kept the first job and quietly dropped the second, so after
	  Patch 168 there is no state in which the impulse is capped at all -- where
	  stock Source capped it in exactly the state a surfer spends most of their
	  time in.

	  What that opens.  CategorizePosition (:1685) will call you grounded with
	  up to NON_JUMP_VELOCITY -- 140 u/s -- of rise still on the clock, and
	  pm_groundtracedist means you count as standing on a floor you are not
	  touching.  Put those together with a trigger_teleport, which drops you one
	  unit above its destination with your velocity intact (sv_entities.qc,
	  trigger_teleport_touch, and Source's own tmp.z++ before it), and with
	  pm_autobunny re-firing the jump on the first grounded tick without a
	  button release, and the two jumps ADD:

	      apex = (inbound + 268.328)^2 / 1600
	          inbound   0  ->   45.0   (the whole point of normalising)
	          inbound 100  ->   84.8
	          inbound 140  ->  104.2   -- 2.3x a jump, from a teleport

	  Reported as "quake 2 double bounce ... I got teleported, and the next frame
	  I guess I was on the floor and got bounced even higher, combining 2 jumps".
	  It is exactly that, and the arithmetic above is where the height comes from.

	  THE FIX IS NOT AN ASSIGN.  An unconditional assign is what Patch 168 was
	  right to refuse: it would also delete rise you EARNED.  Instead, undo the
	  half-step StartGravity just took to recover the velocity we entered the
	  tick with, and discard only an upward one.  From rest that subtracts zero,
	  so every pinned number in pm_selftest is untouched; from a handed rise it
	  collapses to the from-rest case exactly.

	  ONLY the gravity half-step is undone, not StartGravity's other term, and
	  the difference is smaller than it looks.  Source applies a carrier's
	  VERTICAL base velocity as an acceleration, not as a launch:

	      velocity[2] += basevelocity[2] * frametime;   basevelocity[2] = 0;

	  (PMSrc_StartGravity, faithful to cpp.)  PMSrc_WalkMove's
	  VectorAdd(velocity, basevelocity) at :2424 cannot put it back either --
	  velocity[2] has just been zeroed at :2420-2422 and basevelocity[2] is
	  already 0 by then, so that path carries the horizontal component only.

	  So `inbound` above picks up exactly one tick of a carrier's vertical push:
	  1.5 u/s off a lift rising at 100, or about 11 u/s off a Source pad
	  authored as `basevelocity 0 0 1140` at 100 Hz -- see Patch 240, which gave
	  basevelocity a writer and found that the port tool appears to have written
	  a velocity where Source wants an acceleration.  Discarding one tick of it
	  is both negligible and the right side to be on: that push is the world
	  moving this tick, not speed the player brought to the jump.

	  A downward inbound is left alone.  It cannot normally occur -- the
	  previous tick's `if (onground) velocity[2] = 0` at the foot of
	  FullWalkMove zeroes it -- and discarding it would be a buff, not a fix.
	  (P1713: it did occur, on a landing made earlier in the same tick -- the
	  top-of-tick categorize after a teleport.  From mover 15 CategorizePosition
	  zeroes it there, as Source's SetGroundEntity does, so it arrives as 0.)

	  pm_jumpaddrise 1 restores build 38 byte for byte, and pm_selftest pins
	  both sides.  The case that used to read "normalized: adds to inbound rise"
	  is now that cvar's case: see the jump block in PMSrc_SelfTest_f, which
	  says so where it changed.
	*/
	if (movevars.normalizejump)
	{
		if (!movevars.jumpaddrise)
		{
			float ent_gravity = movevars.entgravity;
			float inbound;

			if (!ent_gravity)
				ent_gravity = 1.0f;

			inbound = pmove.velocity[2] +
				(ent_gravity * movevars.gravity * 0.5f * pms_frametime);

			if (inbound > 0)
				pmove.velocity[2] -= inbound;
		}
		pmove.velocity[2] += flMul;
	}
	else if (pmove.ducked || pmove.ducking)
		pmove.velocity[2]  = flMul;
	else
		pmove.velocity[2] += flMul;

	/* Patch 3034: tired legs jump lower.  The pool from before this jump decides
	   how much, then the jump sets a new one. */
	if (PMStamina_On (movevars.stamina))
	{
		pmove.velocity[2] = PMStamina_JumpVelocity (movevars.stamina, movevars.staminarecovery,
			pmove.stamina, pmove.velocity[2]);
		pmove.stamina = PMStamina_AfterJump (movevars.stamina, movevars.staminarecovery,
			movevars.staminajumpcost, pmove.stamina);
	}

	if (PM_ProfileHL2 (movevars.profilekind) || PMSrc_RNGFix () == 3)
		PMSrc_HL2JumpBoost ();

	if (movevars.normalizejump)
	{
		/*
		  FTESurf Patch 172: Momentum's sv_jump_z_offset, and this is a REWRITE
		  of what Patch 168 guessed at.

		  Patch 168 went by the help string, which promises some extra height at
		  takeoff, and implemented an increase: origin[2] += offset.
		  The real thing (mom_gamemovement.cpp:1596-1616) is not an increase at
		  all.  It traces DOWN to the ground, then UP by the offset from the
		  contact point, and puts you there.  It PINS the takeoff height.

		  Which matters because of what pm_groundtracedist is.  You count as
		  standing on a surface anywhere within that band without touching it,
		  so stock Source's takeoff height -- and therefore its apex -- varies
		  by the full width of the band, up to two units, depending on nothing
		  you did.  Adding a constant to that keeps every bit of the variance
		  and just moves it up.  Tracing to the surface first deletes it.

		  So the jump is 45.0 + jumpzoffset above the SURFACE, every time,
		  rather than 45.0 + jumpzoffset above wherever in the band you
		  happened to be floating.  At Momentum's 1.5 that is 46.5.

		  Every trace is checked and the whole thing is skipped if any of them
		  says no: this runs at the top of a jump, and refusing to move is
		  always safe, while an unchecked move under a low ceiling is not.
		*/
		/* P1709: Momentum 0.10 runs the pin at any offset; its 2026 demos take off from the floor itself
		   (sv_jump_z_offset 0), its 2025 ones 1.5 above it. */
		if ((movevars.jumpzoffset > 0 && PMSrc_RNGFix () != 3) || PMSrc_RNGFix () == 2)
		{
			vec3_t down, up;
			trace_t tr;

			VectorCopy (pmove.origin, down);
			down[2] -= PMSrc_GroundTraceDist () + 0.1f;

			tr = PMSrc_TraceHull (pmove.origin, down);
			if (tr.fraction != 1.0f && !tr.startsolid && !tr.allsolid)
			{
				VectorCopy (tr.endpos, up);
				up[2] += movevars.jumpzoffset;

				tr = PMSrc_TraceHull (tr.endpos, up);
				if (tr.fraction == 1.0f && !tr.startsolid && !tr.allsolid)
				{
					/* Opt-in diagnostics only; normalization below always runs. */
					if (pm_jumpzdebug.ival)
						Con_DPrintf ("jump z: moving player %s %.4f (%.4f => %.4f)\n",
							(tr.endpos[2] >= pmove.origin[2]) ? "up" : "down",
							fabs (tr.endpos[2] - pmove.origin[2]),
							pmove.origin[2], tr.endpos[2]);

					VectorCopy (tr.endpos, pmove.origin);
				}
			}
		}
	}
	else
		PMSrc_FinishGravity ();

	pmove.oldbuttons |= BUTTON_JUMP;
	return true;
}

/* --------------------------------------------------------------- the moves */

/* Build wishdir/wishspeed from the move values.  Shared by WalkMove and
   AirMove; both flatten forward/right onto the horizontal plane first. */
static float PMSrc_WishDir (vec3_t wishdir)
{
	vec3_t forward, right;
	vec3_t wishvel;
	float wishspeed;
	int i;

	VectorCopy (pms_forward, forward);
	VectorCopy (pms_right, right);

	forward[2] = 0;
	right[2] = 0;
	VectorNormalize (forward);
	VectorNormalize (right);

	for (i = 0; i < 2; i++)
		wishvel[i] = forward[i] * pms_forwardmove + right[i] * pms_sidemove;
	wishvel[2] = 0;

	VectorCopy (wishvel, wishdir);
	wishspeed = VectorNormalize (wishdir);

	if (wishspeed != 0.0f && wishspeed > pms_maxspeed)
		wishspeed = pms_maxspeed;

	return wishspeed;
}

/*
==================
PMSrc_WalkMove   (cpp:1906)
==================
*/
static void PMSrc_WalkMove (void)
{
	vec3_t wishdir;
	float wishspeed;
	float spd;
	vec3_t dest;
	trace_t pm;
	qboolean oldground = pmove.onground;

	wishspeed = PMSrc_WishDir (wishdir);

	pmove.velocity[2] = 0;
	PMSrc_Accelerate (wishdir, wishspeed, movevars.accelerate);
	pmove.velocity[2] = 0;

	VectorAdd (pmove.velocity, pmove.basevelocity, pmove.velocity);

	spd = VectorLength (pmove.velocity);
	if (spd < 1.0f)
	{
		VectorClear (pmove.velocity);
		VectorSubtract (pmove.velocity, pmove.basevelocity, pmove.velocity);
		return;
	}

	/* First try moving straight to the destination, staying at this height. */
	dest[0] = pmove.origin[0] + pmove.velocity[0] * pms_frametime;
	dest[1] = pmove.origin[1] + pmove.velocity[1] * pms_frametime;
	dest[2] = pmove.origin[2];

	/* ---- FTESurf Patch 206: the grounded walk-through ------------------------

	   This trace IS the whole move for a player walking on the floor, and when
	   it comes back clean the function returns right here without ever reaching
	   PMSrc_TryPlayerMove -- the one site P203 made portal-aware.  That was
	   harmless only while the aperture was an unpassable box.  Now that P206's
	   window accepts a standing player, PM_PortalCSG ELONGATES this trace
	   through the wall, so a clean fraction of 1 is exactly what a successful
	   carve looks like: the player would be walked bodily into the far side of
	   the entry wall with no transform, no rotation and no velocity change.

	   So on a map with portals this trace is the portal-aware one, and a
	   crossing here is committed the same way PMSrc_TryPlayerMove commits it. */
	if (pms_haveportals)
	{
		float tookportal = 0;
		pm = PM_PlayerTracePortals (pmove.origin, dest, MASK_PLAYERSOLID, &tookportal);
		if (tookportal)
		{
			VectorCopy (pm.endpos, pmove.origin);
			VectorSubtract (pmove.velocity, pmove.basevelocity, pmove.velocity);
			AngleVectors (pmove.angles, pms_forward, pms_right, pms_up);
			pms_portalcrossed = true;
			pmove.portalcrossings++;	/*Patch 346*/
			/* No StayOnGround: it traces 2 up then stepheight+2 down and snaps
			   the player to whatever it finds, which one tick after emerging
			   from a doorway is a floor they have no relationship to yet. */
			return;
		}
	}
	else
		pm = PMSrc_TraceHull (pmove.origin, dest);

	if (pm.fraction == 1)
	{
		VectorCopy (pm.endpos, pmove.origin);
		VectorSubtract (pmove.velocity, pmove.basevelocity, pmove.velocity);
		PMSrc_StayOnGround ();
		return;
	}

	/* Don't walk up stairs if we weren't on the ground to begin with. */
	if (!oldground && pmove.waterlevel == 0)
	{
		VectorSubtract (pmove.velocity, pmove.basevelocity, pmove.velocity);
		return;
	}

	if (pmove.waterjumptime)
	{
		VectorSubtract (pmove.velocity, pmove.basevelocity, pmove.velocity);
		return;
	}

	{
		vec3_t before;
		VectorCopy(pmove.velocity, before);
		PMSrc_StepMove (dest, &pm);
		// Only report the direct wall if the resolved step actually lost speed.
		PMSrc_ObserveWall(&pm, before, pmove.velocity);
	}

	VectorSubtract (pmove.velocity, pmove.basevelocity, pmove.velocity);

	/* FTESurf Patch 203: not after a portal.  StayOnGround traces 2 up then
	   stepheight+2 down and snaps the player to whatever it lands on -- which,
	   one tick after emerging from a doorway, is a floor the player has no
	   relationship to yet.  Worse for a portal in a floor or ceiling, where it
	   would pull them straight back through.  CategorizePosition runs on the
	   next tick and re-establishes ground honestly. */
	if (!pms_portalcrossed)
		PMSrc_StayOnGround ();
}

/*
==================
PMSrc_AirMove   (cpp:1764)
==================
*/
static void PMSrc_AirMove (qboolean *firstclear, vec3_t firstvelocity)
{
	vec3_t wishdir;
	float wishspeed;

	wishspeed = PMSrc_WishDir (wishdir);

	PMSrc_AirAccelerate (wishdir, wishspeed, movevars.airaccelerate);

	VectorAdd (pmove.velocity, pmove.basevelocity, pmove.velocity);
	PMSrc_TryPlayerMoveCore (NULL, NULL, firstclear, true);
	// Observer-only stack copy: the accepted path includes the carrier.
	if (firstvelocity) VectorCopy(pmove.velocity, firstvelocity);
	VectorSubtract (pmove.velocity, pmove.basevelocity, pmove.velocity);
}

/* Patch 538: Source WaterMove's trace-free input/drag stage. Unlike walking,
   swimming uses the full view vectors. Separate so numeric controls exercise it. */
static void PMSrc_WaterVelocity (void)
{
	vec3_t wishvel;
	float wishspeed, speed, newspeed, addspeed, accelspeed;
	int i;

	for (i = 0; i < 3; i++)
		wishvel[i] = pms_forward[i]*pms_forwardmove + pms_right[i]*pms_sidemove;
	if (pmove.cmd.buttons & BUTTON_JUMP)
		wishvel[2] += movevars.maxspeed;
	else if (!pms_forwardmove && !pms_sidemove && !pms_upmove)
		wishvel[2] -= movevars.watersinkspeed;
	else
		wishvel[2] += pms_upmove + bound(0, pms_forwardmove*pms_forward[2]*2, movevars.maxspeed);

	wishspeed = VectorNormalize(wishvel);
	wishspeed = min(wishspeed, pms_maxspeed) * 0.8f;
	speed = VectorLength(pmove.velocity);
	newspeed = max(0, speed - pms_frametime*speed*movevars.friction*pmove.surfacefriction);
	if (newspeed < 0.1f)
		newspeed = 0;
	if (speed)
		VectorScale(pmove.velocity, newspeed/speed, pmove.velocity);

	//Source uses total post-friction speed, NOT a dry-ground dot-product accel.
	addspeed = wishspeed - newspeed;
	if (wishspeed >= 0.1f && addspeed > 0)
	{
		accelspeed = min(addspeed, movevars.accelerate*wishspeed*pms_frametime*pmove.surfacefriction);
		VectorMA(pmove.velocity, accelspeed, wishvel, pmove.velocity);
	}
}

static void PMSrc_WaterMove (void)
{
	vec3_t dest, start;
	trace_t tr;

	PMSrc_WaterVelocity();
	VectorAdd(pmove.velocity, pmove.basevelocity, pmove.velocity);
	//Retain the established crossing/rotation/carrier path on portal maps;
	//do not commit a speculative down-step at a portal destination.
	if (pms_haveportals)
	{
		PMSrc_TryPlayerMove(NULL, NULL);
		VectorSubtract(pmove.velocity, pmove.basevelocity, pmove.velocity);
		return;
	}
	VectorMA(pmove.origin, pms_frametime, pmove.velocity, dest);
	tr = PMSrc_TraceHull(pmove.origin, dest);
	if (tr.fraction == 1)
	{
		VectorCopy(dest, start);
		start[2] += movevars.stepheight + 1;
		tr = PMSrc_TraceHull(start, dest);
		if (!tr.startsolid && !tr.allsolid)
			VectorCopy(tr.endpos, pmove.origin);
		else
			PMSrc_TryPlayerMove(NULL, NULL);
	}
	else if (pmove.onground)
		PMSrc_StepMove(dest, &tr);
	else
		PMSrc_TryPlayerMove(NULL, NULL);
	VectorSubtract(pmove.velocity, pmove.basevelocity, pmove.velocity);
}

/* P916: Source water-lip assist. These are speculative hull probes, not
   movement: no portal traversal or mutation until all three tests succeed. */
static void PMSrc_CheckWaterJump (void)
{
	vec3_t forward, flatvel, start, end;
	vec2_t push;
	trace_t tr;

	if (pmove.waterjumpremaining > 0 || pmove.velocity[2] < -180)
		return;
	VectorSet(forward, pms_forward[0], pms_forward[1], 0);
	if (!VectorNormalize(forward))
		return;
	VectorSet(flatvel, pmove.velocity[0], pmove.velocity[1], 0);
	if (DotProduct(flatvel, forward) < 0)
		return;
	VectorCopy(pmove.origin, start);
	start[2] += (pmove.player_mins[2] + pmove.player_maxs[2]) * 0.5f;
	VectorMA(start, 24, forward, end);
	tr = PMSrc_TraceHull(start, end);
	if (tr.fraction == 1 || tr.startsolid || tr.allsolid)
		return;
	push[0] = -50 * tr.plane.normal[0];
	push[1] = -50 * tr.plane.normal[1];
	start[2] = pmove.origin[2] + pmove.viewheight + 8;
	VectorMA(start, 24, forward, end);
	tr = PMSrc_TraceHull(start, end);
	if (tr.fraction != 1 || tr.startsolid || tr.allsolid)
		return;
	VectorCopy(end, start);
	end[2] -= 1024;
	tr = PMSrc_TraceHull(start, end);
	if (tr.fraction == 1 || tr.startsolid || tr.allsolid || tr.plane.normal[2] < 0.7f)
		return;
	pmove.velocity[2] = 256;
	pmove.oldbuttons |= BUTTON_JUMP;
	pmove.waterjumpremaining = 2;
	Vector2Copy(push, pmove.waterjumpdir);
}

static void PMSrc_WaterJump (qboolean *firstclear, vec3_t velocity, vec3_t accepted)
{
	pmove.waterjumpremaining = max(0, min(pmove.waterjumpremaining, 10) - pms_frametime);
	if (!pmove.waterlevel)
		pmove.waterjumpremaining = 0;
	pmove.velocity[0] = pmove.waterjumpdir[0];
	pmove.velocity[1] = pmove.waterjumpdir[1];
	if (velocity) VectorCopy(pmove.velocity, velocity);
	PMSrc_TryPlayerMoveCore(NULL, NULL, firstclear, false);
	if (accepted) VectorCopy(pmove.origin, accepted);
	PMSrc_CategorizePosition();
}

/*
==================
PMSrc_FullWalkMove   (cpp:2036)

The order here IS the physics.  Do not reorder.
==================
*/
// P1131: a bounded default-only start, not evidence that its result was used.
static qboolean PMSrc_BankGravityDefaultStart(vec3_t normal, qboolean groundjump, qboolean waterjump)
{
	int i;
	if (!pms_bankgravity_observe || pms_bankgravity_used ||
		movevars.sourceversion < 11 || pmove.pm_type != PM_NORMAL ||
		(pmove.onground && !groundjump) ||
		(pmove.waterlevel != 0 && pmove.waterlevel != 1) || pmove.waterjumptime ||
		(pmove.waterjumpremaining && !waterjump) ||
		pms_haveportals || pms_anyslide || pms_slidetick || pms_momslide ||
		!movevars.entgravity || movevars.entgravity == 1 ||
		!isfinite(pms_frametime) || pms_frametime <= 0)
		return false;
	for (i = 0; i < 3; ++i)
		if (!isfinite(pmove.basevelocity[i]) || !isfinite(pmove.origin[i]) || !isfinite(pmove.velocity[i]))
			return false;
	PMSrc_NextTickVelocity(pmove.velocity, pms_frametime, movevars.gravity, 1, normal);
	normal[2] += pmove.basevelocity[2] * pms_frametime;
	PMSrc_BankGravitySanitize(normal);
	return true;
}

// Airborne input cannot enter the genuine-jump branch; retain that contract.
static qboolean PMSrc_BankGravityStartDefault(vec3_t normal)
{
	return PMSrc_BankGravityDefaultStart(normal, false, false);
}

/* P1514: WaterJump retains StartGravity's Z but replaces XY before moving.
   Only finite, airborne shallow/no-water assists join the existing clear-path
   proof. Expiry during this tick still moves; admission alone is never use. */
static qboolean PMSrc_BankGravityWaterJumpStartDefault(vec3_t normal)
{
	if (movevars.sourceversion < 11 || !isfinite(pmove.waterjumpremaining) ||
		pmove.waterjumpremaining <= 0 || !isfinite(pmove.waterjumpdir[0]) ||
		!isfinite(pmove.waterjumpdir[1]) || !isfinite(movevars.entgravity) ||
		!isfinite(movevars.gravity) || !isfinite(movevars.maxvelocity)) return false;
	return PMSrc_BankGravityDefaultStart(normal, false, true);
}

static qboolean PMSrc_BankGravityGroundStartCommon(vec3_t normal)
{
	if (!pmove.onground || !(pmove.cmd.buttons & BUTTON_JUMP) ||
		!isfinite(movevars.ktjump) ||
		!isfinite(movevars.entgravity) || !isfinite(movevars.gravity) ||
		!isfinite(movevars.jumpvelocity) || !isfinite(movevars.maxvelocity))
		return false;
	return PMSrc_BankGravityDefaultStart(normal, true, false);
}

// Patch 3034: with odd settings or an odd pool the model abstains.
static qboolean PMSrc_BankGravityJumpStaminaDefault(void)
{
	return PMStamina_Usable(movevars.stamina, movevars.staminarecovery, movevars.staminajumpcost,
		pmove.stamina, movevars.jumpvelocity);
}

static qboolean PMSrc_BankGravityGroundStartDefault(vec3_t normal)
{
	// Stock ignores these options; nonfinite settings stay conservatively excluded.
	if (movevars.normalizejump || !isfinite(movevars.jumpaddrise) || !isfinite(movevars.jumpzoffset) ||
		!PMSrc_BankGravityJumpStaminaDefault())
		return false;
	return PMSrc_BankGravityGroundStartCommon(normal);
}

static qboolean PMSrc_BankGravityGroundStartNormalized(vec3_t normal)
{
	if (!isfinite(movevars.normalizejump) || !movevars.normalizejump ||
		!isfinite(movevars.jumpaddrise) ||
		!isfinite(movevars.jumpzoffset)) return false;
	if (!PMSrc_BankGravityJumpStaminaDefault()) return false;
	// P1299: native relocation is gravity-independent; observe its actual origin.
	return PMSrc_BankGravityGroundStartCommon(normal);
}

static qboolean PMSrc_BankGravityJumpDefault(vec3_t normal)
{
	float impulse = movevars.jumpvelocity;
	if (impulse <= 0) impulse = 268.3281572999747f;
	// P241: only normalized non-additive mode undoes positive inbound.
	// This only reads the pool, so it has to run before CheckJumpButton sets a new one.
	if (movevars.normalizejump && !movevars.jumpaddrise)
	{
		float inbound = normal[2] + (1.0f * movevars.gravity * 0.5f * pms_frametime);
		if (inbound > 0) normal[2] -= inbound;
	}
	// P1306: stock crouch/transition assigns; normalized jumps always add.
	if (!movevars.normalizejump && (pmove.ducked || pmove.ducking))
		normal[2] = impulse;
	else
		normal[2] += impulse;
	normal[2] = PMStamina_JumpVelocity(movevars.stamina, movevars.staminarecovery, pmove.stamina, normal[2]);
	if (!movevars.normalizejump)
		normal[2] -= (1.0f * movevars.gravity * pms_frametime * 0.5f);
	PMSrc_BankGravitySanitize(normal);
	return isfinite(normal[2]);
}

static qboolean PMSrc_BankGravityTraceClear(const trace_t *tr, const vec3_t end)
{
	return tr->fraction == 1 && !tr->startsolid && !tr->allsolid && VectorCompare(tr->endpos, end);
}

// Require every ground query clear, not a guessed alternative landing/snap.
static qboolean PMSrc_BankGravityGroundClear(vec3_t origin)
{
	vec3_t point, mins, maxs;
	trace_t tr;
	float halfx, halfy;
	qboolean clear = true;
	int q, i;
	VectorCopy(origin, point);
	point[2] -= PMSrc_GroundTraceDist();
	if (!isfinite(point[2])) return false;
	tr = PMSrc_TraceHull(origin, point);
	if (!PMSrc_BankGravityTraceClear(&tr, point)) return false;
	if (!movevars.groundquadrants) return true;
	VectorCopy(pmove.player_mins, mins);
	VectorCopy(pmove.player_maxs, maxs);
	halfx = (maxs[0] - mins[0]) * 0.5f;
	halfy = (maxs[1] - mins[1]) * 0.5f;
	for (q = 0; q < 4; ++q)
	{
		VectorCopy(mins, pmove.player_mins);
		VectorCopy(maxs, pmove.player_maxs);
		if (q & 1) pmove.player_mins[0] += halfx; else pmove.player_maxs[0] -= halfx;
		if (q & 2) pmove.player_mins[1] += halfy; else pmove.player_maxs[1] -= halfy;
		for (i = 0; i < 3; ++i)
			if (!isfinite(pmove.player_mins[i]) || !isfinite(pmove.player_maxs[i])) clear = false;
		if (!clear) break;
		tr = PMSrc_TraceHull(origin, point);
		if (!PMSrc_BankGravityTraceClear(&tr, point))
		{
			clear = false;
			break;
		}
	}
	VectorCopy(mins, pmove.player_mins);
	VectorCopy(maxs, pmove.player_maxs);
	return clear;
}

static qboolean PMSrc_BankGravityAirChanged(const vec3_t origin, const vec3_t accepted,
	const vec3_t velocity, float normalz)
{
	vec3_t from, linear, normalvel, normalend;
	trace_t tr;
	int i;
	if (!isfinite(normalz)) return false;
	for (i = 0; i < 3; ++i)
		if (!isfinite(origin[i]) || !isfinite(accepted[i]) || !isfinite(velocity[i]) ||
			!isfinite(pmove.player_mins[i]) || !isfinite(pmove.player_maxs[i]) ||
			pmove.player_mins[i] > pmove.player_maxs[i]) return false;
	VectorMA(origin, pms_frametime, velocity, linear);
	if (!VectorCompare(linear, accepted)) return false;
	VectorCopy(velocity, normalvel);
	normalvel[2] = normalz;
	VectorMA(origin, pms_frametime, normalvel, normalend);
	for (i = 0; i < 3; ++i)
		if (!isfinite(normalend[i])) return false;
	if (VectorCompare(normalend, accepted)) return false;
	// No portal transforms or gameplay replay. Match the real endpoint retest too.
	VectorCopy(origin, from);
	tr = PMSrc_TraceHull(from, normalend);
	if (!PMSrc_BankGravityTraceClear(&tr, normalend)) return false;
	tr = PMSrc_TraceHull(normalend, normalend);
	if (!PMSrc_BankGravityTraceClear(&tr, normalend)) return false;
	if (normalz <= PMSRC_NON_JUMP_VELOCITY && !PMSrc_BankGravityGroundClear(normalend)) return false;
	return true;
}

static void PMSrc_FullWalkMove (void)
{
	qboolean wasonground = pmove.onground, bankfinish_projected = false, bankairclear = false;
	qboolean bankgroundjump = false;
	qboolean banklandingfinite = isfinite(movevars.entgravity) &&
		isfinite(movevars.gravity) && isfinite(movevars.maxvelocity);
	vec3_t bankfinish_before, bankfinish_plane;
	vec3_t bankstart_default, bankstart_origin, bankstart_airend, bankstart_airvel;
	qboolean bankstart = pmove.waterjumpremaining > 0 ?
		PMSrc_BankGravityWaterJumpStartDefault(bankstart_default) : wasonground ?
		(movevars.normalizejump ? PMSrc_BankGravityGroundStartNormalized(bankstart_default) :
		PMSrc_BankGravityGroundStartDefault(bankstart_default)) :
		PMSrc_BankGravityStartDefault(bankstart_default);

	if (pmove.waterlevel < 2)
		PMSrc_StartGravity ();
	if (bankstart && !wasonground && VectorCompare(bankstart_default, pmove.velocity)) bankstart = false;

	if (movevars.sourceversion >= 11)
	{
		if (pmove.waterjumpremaining > 0)
		{
			if (bankstart) VectorCopy(pmove.origin, bankstart_origin);
			PMSrc_WaterJump(bankstart ? &bankairclear : NULL,
				bankstart ? bankstart_airvel : NULL, bankstart ? bankstart_airend : NULL);
			// P1529: new landing is use only if the default endpoint remains airborne.
			if (bankstart && bankairclear && !pms_slidetick && !pms_portalcrossed &&
				((!pmove.onground && VectorCompare(bankstart_airend, pmove.origin)) ||
				 (!wasonground && pmove.onground)))
				if (PMSrc_BankGravityAirChanged(bankstart_origin, bankstart_airend,
					bankstart_airvel, bankstart_default[2])) pms_bankgravity_used = true;
			return;
		}
		if (pmove.waterlevel == 2)
			PMSrc_CheckWaterJump();
	}

	if (pmove.waterlevel >= 2)
	{
		//Patch 538: actual swimming for live v3; old recordings keep their drift.
		if (pmove.cmd.buttons & BUTTON_JUMP)
			PMSrc_CheckJumpButton ();
		else
			pmove.oldbuttons &= ~BUTTON_JUMP;

		if (movevars.sourceversion >= 3)
			PMSrc_WaterMove();
		else
			PMSrc_TryPlayerMove (NULL, NULL);
		PMSrc_CategorizePosition ();
		if (pmove.onground)
			pmove.velocity[2] = 0;
		return;
	}

	if (pmove.cmd.buttons & BUTTON_JUMP)
	{
		/* FTESurf Patch 280, cpp:1971-1976: on a slide that allows jumping,
		   re-categorize first so the jump test sees the ground the slide
		   otherwise hides.  PMSrc_SlideAllowsJumpNow inside CategorizePosition
		   is what lets it ground on this call and not on the others. */
		qboolean jumped;
		if ((pms_slidetick & PMSLIDE_ALLOWJUMP) && !(pms_slidetick & PMSLIDE_STAYON))
			PMSrc_CategorizePosition ();
		if (bankstart && wasonground)
			bankgroundjump = PMSrc_BankGravityJumpDefault(bankstart_default);
		jumped = PMSrc_CheckJumpButton ();
		if (!jumped)
			bankgroundjump = false;
	}
	else
		pmove.oldbuttons &= ~BUTTON_JUMP;

	/* Friction runs before base velocity is added, so standing still on a
	   conveyor doesn't bleed the conveyor's speed. */
	if (pmove.onground)
	{
		pmove.velocity[2] = 0.0;
		PMSrc_Friction ();
		PMSrc_TiredGround ();
	}

	PMSrc_CheckVelocity ();
	if (bankstart && wasonground && (!bankgroundjump || VectorCompare(bankstart_default, pmove.velocity)))
		bankstart = false;

	if (pmove.onground)
	{
		bankstart = false;
		PMSrc_WalkMove ();
	}
	else
	{
		if (bankstart) VectorCopy(pmove.origin, bankstart_origin);
		PMSrc_AirMove (bankstart ? &bankairclear : NULL, bankstart ? bankstart_airvel : NULL);
		if (bankstart) VectorCopy(pmove.origin, bankstart_airend);
	}

	PMSrc_CategorizePosition ();
	PMSrc_CheckVelocity ();

	VectorCopy(pmove.velocity, bankfinish_before);
	if (pmove.waterlevel < 2)
		PMSrc_FinishGravity ();

	if (pmove.onground)
		pmove.velocity[2] = 0;

	/* FTESurf Patch 280, DEVIATION, not ported: cpp:2050-2068, the reference's
	   correction for sliding uphill.  After WalkMove /
	   AirMove, while sliding, it traces old origin -> new origin, calls StepMove
	   from the NEW origin (a second full velocity*frametime move in the same
	   tick), restores the velocity, and keeps the StepMove result only when that
	   straight trace was blocked (a clipped path around a corner).  It is a hack
	   for the trigger slide's own inaccuracies, it double-moves the player in
	   exactly the corner cases where a func_slide brush IS the geometry, and the
	   shipped func_slide's C++ is not public; so a slide moves once per tick like
	   everything else.  If a slider ever hangs going up a slope, this is the
	   block to revisit. */

	/* FTESurf Patch 280, cpp:2125-2129: stayonslide.  Not after a portal, for
	   the reason StayOnGround is not (Patch 203). */
	if ((pms_slidetick & PMSLIDE_STAYON) && !pms_portalcrossed)
		bankfinish_projected = PMSrc_StuckGround (bankfinish_plane);
	if (pmove.waterlevel < 2 && PMSrc_BankGravityFinishChanged(bankfinish_before, pmove.velocity,
		bankfinish_projected ? bankfinish_plane : NULL))
		pms_bankgravity_used = true;
	// Lazy: the usual late use needs no alternative geometry queries.
	// P1310: shallow water still takes full-walk gravity, unlike swimming.
	// P1529: keep the same default clear-path/ground witnesses for new landings.
	if (bankstart && bankairclear && !pms_bankgravity_used &&
		(pmove.waterlevel == 0 || pmove.waterlevel == 1) && !pms_slidetick && !pms_portalcrossed &&
		((!pmove.onground && VectorCompare(pmove.origin, bankstart_airend)) ||
		 (!wasonground && pmove.onground && banklandingfinite)) &&
		PMSrc_BankGravityAirChanged(bankstart_origin, bankstart_airend, bankstart_airvel, bankstart_default[2]))
		pms_bankgravity_used = true;
}

/* ------------------------------------------------------------ stuck check */

/*
  A compact stand-in for Source's CheckStuck offset table: probe outward in
  the six axial directions plus up, at increasing distances, and take the
  first free spot.  Deliberately NOT PM_NudgePosition -- that snaps the
  origin to 1/8 unit, and Source runs on unquantized float origins.
*/
static qboolean PMSrc_CheckStuck (void)
{
	static const float dists[] = { 0.25f, 0.5f, 1, 2, 4, 8, 16 };
	static const vec3_t dirs[] =
	{
		{ 0, 0, 1}, { 0, 0,-1},
		{ 1, 0, 0}, {-1, 0, 0},
		{ 0, 1, 0}, { 0,-1, 0},
	};
	vec3_t base, test;
	size_t d, i;

	if (PM_TestPlayerPosition (pmove.origin, false))
		return false;	/* not stuck */

	if (pms_tas_contact_observe) pms_tas_contact.kind = 3;
	VectorCopy (pmove.origin, base);

	for (d = 0; d < countof(dists); d++)
	{
		for (i = 0; i < countof(dirs); i++)
		{
			VectorMA (base, dists[d], dirs[i], test);
			if (PM_TestPlayerPosition (test, false))
			{
				VectorCopy (test, pmove.origin);
				return false;
			}
		}
	}

	VectorCopy (base, pmove.origin);
	return true;	/* hopelessly stuck */
}

/* ------------------------------------------------------------- noclip/spec */

/*
  Noclip / spectator flight.

  The DIRECTION comes from the move values; the SPEED does not.  That matters
  because CS:S's walk key is `cl_movespeedkey 0.52` -- Quake's run key inverted
  -- so a magnitude-driven noclip would get *slower* when you asked it to go
  faster.  Normalising and applying our own speed makes noclip independent of
  cl_forwardspeed, cl_movespeedkey and cl_run entirely.

  pm_noclipspeed * sv_maxspeed by default (4 * 250 = 1000 u/s), doubled while
  +speed is held (2000 u/s).  BUTTON_SPEED only exists when the client's
  in_speedbutton is set, so on a client that has not opted in this degrades to
  the plain 4x and nothing else changes.
*/
static void PMSrc_NoClipMove (void)
{
	vec3_t wishvel;
	float factor;
	int i;

	for (i = 0; i < 3; i++)
		wishvel[i] = pms_forward[i] * pms_forwardmove + pms_right[i] * pms_sidemove;

	/*
	  FTESurf Patch 154: +jump does not fly you upward in noclip.

	  The client synthesises `upmove = 200` from a held jump key whenever no
	  explicit +moveup is active (cl_input.c:2667) -- Quake's swimming rule,
	  which predates noclip having its own controls.  In noclip it means the
	  key you hold constantly while playing quietly climbs you out of the room
	  you were trying to look at.

	  Dropped only here, in the noclip mover: swimming, and the jump itself,
	  are untouched.  With the button doing nothing for movement it is free to
	  mean something else, and the gamecode uses it to fly through
	  trigger_teleports (SV_TeleportBypassed).

	  FTESurf Patch 162: this was inert until now, and the reason was upstream.
	  cl_smartjump diverts +jump to in_up whenever pmovetype is PM_SPECTATOR --
	  which is what noclip is -- so BUTTON_JUMP was never set and this test
	  could never be true.  IN_JumpDown now presses in_jump as well, so the bit
	  arrives and the check below does what it always said it did.

	  An explicit +moveup on its OWN key still works, and that is the point of
	  testing the button rather than the sign of upmove: +moveup presses in_up
	  without in_jump, so it carries no BUTTON_JUMP and is not swallowed here.
	*/
	if ((pmove.cmd.buttons & BUTTON_JUMP) && pms_upmove > 0)
		pms_upmove = 0;

	wishvel[2] += pms_upmove;

	factor = movevars.noclipspeed > 0 ? movevars.noclipspeed : PMSRC_NOCLIP_SPEED;
	if (pmove.cmd.buttons & BUTTON_SPEED)
		factor *= 2;

	/* FTESurf Patch 171: scale off the BASE maxspeed, not pms_maxspeed.
	   pms_maxspeed carries the walk-key modifier, and the speed button is the
	   same button that is supposed to make noclip go FASTER here.  Reading it would have made
	   +speed multiply by 0.52 and by 2 at once, which is a 4% speedup dressed
	   up as a sprint.  This is the same independence the comment above claims. */
	PM_NoclipStep(wishvel, (movevars.maxspeed > 0 ? movevars.maxspeed : 250) * factor, pms_frametime);

	pmove.onground = false;
	VectorClear (pmove.groundnormal);
}

/* ----------------------------------------------------------------- a tick */

/*
==================
PMSrc_Tick   (cpp:4515 PlayerMove + ProcessMovement)

One 0.015s Source tick.
==================
*/
/*
==================
PMSrc_LadderMove   (mom_gamemovement.cpp:494-681, LadderMove)

Returns true when the player is ON a ladder and this function has already set
their velocity for the tick; the caller then runs the ladder's own move instead
of the walk move.  False means "not on a ladder", and the walk move runs as
before -- including on the tick you jump OFF, which is what Source does (its
LadderMove sets MOVETYPE_WALK and PlayerMove's switch then routes to
FullWalkMove).

WHY THE CONTENTS TEST IS SAFE HERE, WHICH IS NOT OBVIOUS.
MASK_PLAYERSOLID is SOLID|PLAYERCLIP|WINDOW|BODY and does NOT contain
FTECONTENTS_LADDER (bspfile.h).  A solidmask in this engine does not filter what
a trace REPORTS, it decides which brushes the trace is allowed to visit at all
(com_bih.c:990, `if (node->data.contents & tr->hitcontents)`); a brush that IS
visited reports its whole contents word unfiltered (com_bih.c:783,
`tr->trace.contents = brush->contents;`).  So a ladder-only brush would be
invisible to this trace -- and the reason this works anyway is map data, not
code: a census of all 1310 library maps found 1750 ladder brushes and ZERO
ladder-only ones (73.0% also GRATE, 13.6% WINDOW, 12.9% SOLID), so every one of
them is eligible for some other reason and the ladder bit rides along.  Measured
in-engine before this was written (pm_ladderprobe): at a real ladder face the
unmodified mask returns 0x10034000 LADDER|PLAYERCLIP|MONSTERCLIP, and across 359
probe samples the widened masks never once saw a ladder this one missed.

If a map ever ships a ladder-only brush, it will silently not work, and the fix
is to widen the mask HERE -- not to port Momentum's LadderMask().  That is the
player's usual mask less the player clips, which is safe in Source only because
Source's own MASK_PLAYERSOLID carries CONTENTS_GRATE as a separate bit.  FTE has
no GRATE bit at all: mod_vbsp.c remaps Source GRATE to PLAYERCLIP|MONSTERCLIP,
and MONSTERCLIP is not in MASK_BOXSOLID -- so PLAYERCLIP is the ONLY thing making
73% of the library's ladder brushes eligible, and masking it out would blind
1281 of 1750 of them.

KNOWN GAP, stated because it will otherwise be hunted in this file.  About 9.6%
of library ladder brushes (164 of 1702 that a model-ownership census could
validate) are owned by a brush-entity submodel rather than the world.  Those on
SOLID brush entities are still found -- pmove does trace brush entities, unlike
CSQC's traceline.  Those the QC forces SOLID_NOT (func_illusionary,
func_simpleladder, func_brush with Solidity "Never Solid") are in no BIH this
trace walks and in no physent, so no change in this file can reach them; that is
a QC fix.  Eight maps have no world-reachable ladder brush at all, among them
surf_fungus and bhop_collective.
==================
*/
static qboolean PMSrc_LadderMove (trace_t *out)
{
	trace_t	pm;
	vec3_t	wishdir, end, floorpt;
	vec3_t	velocity, perp, cross, lateral, tmp, anglevec;
	float	dist, climbspeed, forwardspeed, rightspeed;
	float	normal, tmpdist, perpdist, angledot, dampen, anglecos;
	qboolean onfloor;
	int		i;

	if (!movevars.ladders)
		return false;

	/*In Source, too, a player in noclip never takes hold of a ladder.
	  PMSrc_Tick has already returned for the flying pm_types before reaching us,
	  so this is belt and braces rather than the live gate. */
	if (pmove.pm_type == PM_SPECTATOR || pmove.pm_type == PM_OLD_SPECTATOR ||
		pmove.pm_type == PM_FLY || pmove.pm_type == PM_6DOF || pmove.pm_type == PM_DEAD)
	{
		pmove.srcladder = false;
		return false;
	}

	/*Which way to look for rungs.  Already attached: back along the remembered
	  normal, so letting go of the keys does not let go of the ladder.  Not
	  attached: along the direction you are asking to move, and if you are asking
	  for nothing then there is no ladder behaviour at all -- you cannot be
	  captured by a ladder you merely walked past. */
	if (pmove.srcladder)
		VectorNegate (pmove.srcladdernormal, wishdir);
	else if (pms_forwardmove || pms_sidemove)
	{
		/*m_vecForward, not a flattened copy: Source probes along the full 3D view
		  vector here, so looking up at the rungs tilts the probe upward. */
		for (i = 0; i < 3; i++)
			wishdir[i] = pms_forward[i]*pms_forwardmove + pms_right[i]*pms_sidemove;
		if (VectorNormalize (wishdir) < 0.001)
			return false;
	}
	else
		return false;

	/*LadderDistance(): 10 while attached, 2 while not (mom_gamemovement.cpp:71).
	  Valve's base is a flat 2; the 10 is Momentum's, and it is what stops a
	  climb from dropping you every time the hull drifts a unit off the wall. */
	dist = pmove.srcladder ? 10.0f : 2.0f;
	VectorMA (pmove.origin, dist, wishdir, end);

	pm = PMSrc_TraceHull (pmove.origin, end);
	if (out)
		*out = pm;

	/*The three rejects, in Momentum's order.  The normal.z == 1 test is a
	  Momentum addition (Valve has only the other two) and is an exact float
	  compare there, so it is an exact compare here: a dead-flat floor is not a
	  ladder, but a floor off by one ulp still is.  Reproducing that faithfully
	  matters more than tidying it, because the whole point of this mover is to
	  behave like the game it is imitating. */
	if (pm.fraction == 1.0f || pm.plane.normal[2] == 1.0f ||
		!(pm.contents & FTECONTENTS_LADDER))
	{
		/*One exception, and it is a real hazard rather than a hypothetical.
		  PM_PlayerTrace merges per-physent traces with
		      if (trace.fraction < total.fraction || (trace.startsolid && !total.startsolid))
		  (pmovetst.c) -- so a LATER physent the player is stuck inside replaces
		  the whole trace_t, contents included, and BIH_ClipBoxToBrush's startsolid
		  path returns BEFORE assigning contents (com_bih.c:763-769), leaving zero.
		  A correct ladder read on the world can therefore be erased by clipping a
		  door frame.  Dropping the player mid-climb for that would read as "the
		  ladder works except when I hug the corner", so while already attached a
		  startsolid trace holds the state rather than clearing it. */
		if (pmove.srcladder && pm.startsolid)
			return true;
		pmove.srcladder = false;
		return false;
	}

	pmove.srcladder = true;
	VectorCopy (pm.plane.normal, pmove.srcladdernormal);

	/*Are we standing at the foot of it?  Source asks
	      GetPointContents(floor) == CONTENTS_SOLID
	  and an EQUALITY test is wrong in this engine: FTE's remapped words carry
	  DETAIL and TRANSLUCENT alongside SOLID (the probe read 0x08000001
	  SOLID|DETAIL off ordinary brushwork), so `== FTECONTENTS_SOLID` would answer
	  "not floor" on most real floors.  Bit test. */
	VectorCopy (pmove.origin, floorpt);
	floorpt[2] += pmove.player_mins[2] - 1;
	onfloor = ((PM_PointContents (floorpt) & FTECONTENTS_SOLID) != 0) || pmove.onground;

	/*Jump off.  Velocity is REPLACED by normal*270, not added to -- Momentum and
	  Valve agree on both the operation and the number.  Returning false hands the
	  tick to the walk move, which is Source's own control flow. */
	if (pmove.cmd.buttons & BUTTON_JUMP)
	{
		pmove.srcladder = false;
		VectorScale (pm.plane.normal, 270, pmove.velocity);
		return false;
	}

	/*ClimbSpeed(): MAX_CLIMB_SPEED 200, times DUCK_SPEED_MULTIPLIER 0.34 while
	  the duck BUTTON is held -- the raw button bit, not the ducked state. */
	climbspeed = (pmove.cmd.buttons & BUTTON_DUCK) ? 200.0f*0.34f : 200.0f;

	/*Momentum reads four discrete button bits here (IN_FORWARD/IN_BACK/
	  IN_MOVELEFT/IN_MOVERIGHT) even though the wishdir above came from the analog
	  values.  FTE's usercmd has no such bits -- QuakeWorld sends analog
	  forwardmove/sidemove and nothing else -- so the faithful equivalent is the
	  SIGN of the analog value.  This is a deliberate adaptation, not a
	  transcription: it matches on keyboard (the only way Source could produce
	  those bits) and it degrades sensibly on a stick instead of ignoring it. */
	forwardspeed = (pms_forwardmove > 0) ? climbspeed : (pms_forwardmove < 0 ? -climbspeed : 0);
	rightspeed   = (pms_sidemove    > 0) ? climbspeed : (pms_sidemove    < 0 ? -climbspeed : 0);

	if (forwardspeed == 0 && rightspeed == 0)
	{	/*No input: you hang. Velocity is zeroed outright, not decayed -- there is
		  no friction or acceleration anywhere in this path. */
		VectorClear (pmove.velocity);
		return true;
	}

	VectorScale (pms_forward, forwardspeed, velocity);
	VectorMA (velocity, rightspeed, pms_right, velocity);

	/*perp = up x laddernormal: the horizontal axis lying in the ladder's plane. */
	VectorClear (tmp);
	tmp[2] = 1;
	CrossProduct (tmp, pm.plane.normal, perp);
	VectorNormalize (perp);

	normal = DotProduct (velocity, pm.plane.normal);	/*into the rungs*/
	VectorScale (pm.plane.normal, normal, cross);
	VectorSubtract (velocity, cross, lateral);			/*along the rungs*/

	CrossProduct (pm.plane.normal, perp, tmp);			/*up the ladder*/

	tmpdist  = DotProduct (tmp, lateral);
	perpdist = DotProduct (perp, lateral);

	VectorScale (perp, perpdist, anglevec);
	VectorAdd (anglevec, cross, anglevec);
	VectorNormalize (anglevec);
	angledot = DotProduct (anglevec, pm.plane.normal);

	anglecos = movevars.ladderangle ? movevars.ladderangle : -0.707f;
	dampen   = movevars.ladderdampen > 0 ? movevars.ladderdampen : 0.2f;
	if (angledot < anglecos)
	{	/*Approaching the rungs edge-on: damp the sideways component so you climb
		  rather than skating along the ladder's face. */
		VectorScale (tmp, tmpdist, lateral);
		VectorMA (lateral, dampen*perpdist, perp, lateral);
	}

	VectorMA (lateral, -normal, tmp, pmove.velocity);

	if (onfloor && normal > 0)
	{	/*Standing on the ground and pushing away from the ladder: shove off it.
		  Always the full 200, never the ducked value -- Momentum uses the literal
		  MAX_CLIMB_SPEED here, not ClimbSpeed(). */
		VectorMA (pmove.velocity, 200.0f, pm.plane.normal, pmove.velocity);
	}

	return true;
}

/*
==================
PMSrc_FullLadderMove   (gamemovement.cpp:2558, FullLadderMove)

Momentum does not override this, so Valve's runs.  What matters is what is NOT
here: no StartGravity/FinishGravity and no Friction/Accelerate.  Gravity does not
act on a ladder for that structural reason rather than by being zeroed -- and the
distinction is not academic.  Momentum sets the gravity MULTIPLIER to 1.0 on
attach, so the instant you leave the ladder normal gravity resumes; a port that
zeroed gravity instead would have to remember to restore it, and would strand
anyone a trigger_gravity had modified.
==================
*/
static void PMSrc_FullLadderMove (void)
{
	PMSrc_CheckVelocity ();
	PMSrc_TryPlayerMove (NULL, NULL);
	PMSrc_CategorizePosition ();
}

/* ---- FTESurf Patch 260: the ladder precondition, measured ------------------

   Build 3 is a mover port ONLY IF the ladder is visible to the mover's traces.
   The QC's ladder essay (sv_entities.qc, "Ladders -- and why there is no spawn
   function here any more") states the case for that: VBSP consumes func_ladder
   at compile time and bakes its brushes into the WORLD with Source's
   CONTENTS_LADDER set, the hl2 plugin maps that bit straight to
   FTECONTENTS_LADDER, and therefore "those brushes already report
   FTECONTENTS_LADDER to every trace ... the contents are already in the trace
   results waiting to be read".

   Two of those three steps are verifiable by reading and both hold.  The third
   does not follow, and the reason is one line in bspfile.h:

       MASK_PLAYERSOLID == MASK_BOXSOLID
                        == SOLID | PLAYERCLIP | WINDOW | BODY

   FTECONTENTS_LADDER is 0x4000 and is not in that set.  A solidmask does not
   merely filter what a trace REPORTS, it decides which brushes are solid to it
   at all -- so a brush whose only contents is LADDER is not hit, returns
   fraction 1, and reports nothing.  That is exactly why WPhys_CheckWater
   (sv_phys.c) has to set hitcontentsmaski to ~0 around its ladder trace and
   put it back afterwards.

   So whether the bit reaches a Source-mode trace depends on what ELSE the
   mapper put on the brush -- if it is also GRATE (which FTE remaps to
   PLAYERCLIP|MONSTERCLIP) the trace hits it for that reason and the LADDER bit
   may ride along in trace.contents; if the brush is ladder-only it is
   invisible.  That is map data, not code, and it differs per map.  Reading
   cannot settle it.  This probe does.

   It runs where the real hook will run -- after Duck, before the walk move --
   and fires the same trace three ways so the three failure modes separate
   cleanly in one line each:

     mask=PLAYERSOLID    what the mover sees today, unmodified.
     mask=PLAYERSOLID|LADDER  whether simply widening the mask is the whole fix.
     mask=~0             whether the bit is in the map at all.

   plus PM_ExtraBoxContents, which is how the QuakeWorld mover finds ladders --
   note it only walks NONSOLID physents carrying a forcecontentsmask and never
   looks at world brush contents, so on a Source map baked into the world it is
   expected to read 0.  If it does not, the ladder is an entity after all and
   the QC census was wrong.

   Deliberately prints on a negative too.  "Nothing here" and "the probe never
   ran" are different answers and must not look alike. */
static void PMSrc_ContentsName (int c, char *out, size_t outsize)
{
	static const struct { int bit; const char *name; } bits[] = {
		{FTECONTENTS_SOLID,			"SOLID"},
		{FTECONTENTS_WINDOW,		"WINDOW"},
		{FTECONTENTS_LAVA,			"LAVA"},
		{FTECONTENTS_SLIME,			"SLIME"},
		{FTECONTENTS_WATER,			"WATER"},
		{FTECONTENTS_LADDER,		"LADDER"},
		{FTECONTENTS_PLAYERCLIP,	"PLAYERCLIP"},
		{FTECONTENTS_MONSTERCLIP,	"MONSTERCLIP"},
		{FTECONTENTS_BODY,			"BODY"},
		{FTECONTENTS_CORPSE,		"CORPSE"},
		{FTECONTENTS_DETAIL,		"DETAIL"},
		{FTECONTENTS_SKY,			"SKY"},
	};
	size_t i;
	*out = 0;
	if (!c)
	{
		Q_strncpyz (out, "empty", outsize);
		return;
	}
	for (i = 0; i < countof(bits); i++)
		if (c & bits[i].bit)
		{
			if (*out)
				Q_strncatz (out, "|", outsize);
			Q_strncatz (out, bits[i].name, outsize);
		}
	if (!*out)
		Q_strncpyz (out, "(none named)", outsize);
}

static void PMSrc_LadderProbeLine (const char *what, vec3_t start, vec3_t end, unsigned int mask)
{
	trace_t t;
	char names[128];

	t = PM_PlayerTrace (start, end, mask);
	PMSrc_ContentsName (t.contents, names, sizeof(names));
	Con_Printf ("[ladderprobe]   %-22s frac %.4f ss %i  contents 0x%08x %s  norm %.3f %.3f %.3f\n",
	            what, t.fraction, t.startsolid?1:0, (unsigned int)t.contents, names,
	            t.plane.normal[0], t.plane.normal[1], t.plane.normal[2]);
}

static void PMSrc_LadderProbe (void)
{
	static float acc;
	vec3_t flatforward, fwd;
	char names[128];
	float len;
	if (!Sys_IsMainThread())
		return;		/* Patch 1467: its accumulator is the main thread's */
	int extra;

	acc += pms_frametime;
	if (acc < 0.25)
		return;
	acc = 0;

	flatforward[0] = pms_forward[0];
	flatforward[1] = pms_forward[1];
	flatforward[2] = 0;
	len = VectorNormalize (flatforward);
	if (len < 0.001)
	{	/*looking straight up or down: there is no forward to trace along, and a
		  zero-length forward trace would silently read as "nothing there". */
		Con_Printf ("[ladderprobe] view is vertical, no flat forward -- look at the ladder\n");
		return;
	}
	VectorMA (pmove.origin, 24, flatforward, fwd);

	extra = PM_ExtraBoxContents (pmove.origin);
	PMSrc_ContentsName (extra, names, sizeof(names));
	Con_Printf ("[ladderprobe] org %.1f %.1f %.1f  yaw %.1f  onground %i  extrabox 0x%08x %s\n",
	            pmove.origin[0], pmove.origin[1], pmove.origin[2], pmove.angles[1],
	            pmove.onground?1:0, (unsigned int)extra, names);

	/*Standing IN the volume, which is how a ladder region is usually authored. */
	PMSrc_LadderProbeLine ("box@org PLAYERSOLID",  pmove.origin, pmove.origin, MASK_PLAYERSOLID);
	PMSrc_LadderProbeLine ("box@org +LADDER",      pmove.origin, pmove.origin, MASK_PLAYERSOLID|FTECONTENTS_LADDER);
	PMSrc_LadderProbeLine ("box@org allbits",      pmove.origin, pmove.origin, ~0u);

	/*Facing the rungs, which is how Source confirms it. */
	PMSrc_LadderProbeLine ("fwd24 PLAYERSOLID",    pmove.origin, fwd, MASK_PLAYERSOLID);
	PMSrc_LadderProbeLine ("fwd24 +LADDER",        pmove.origin, fwd, MASK_PLAYERSOLID|FTECONTENTS_LADDER);
	PMSrc_LadderProbeLine ("fwd24 allbits",        pmove.origin, fwd, ~0u);
}

static void PMSrc_Tick (void)
{
	float carriedfriction = pmove.surfacefriction;
	qboolean cropair;

	/* Board telemetry, per tick (Patch 131).  rampcontact is re-derived by
	   TryPlayerMove below, so clear it first; rampoff accumulates here and is
	   zeroed there, which makes it "seconds since we last touched a ramp"
	   without needing a timestamp anywhere. */
	pmove.rampcontact = 0;
	VectorClear (pmove.rampnormal);	/* Patch 137: re-derived below, like rampcontact */
	if (pms_tas_contact_observe)
		memset(&pms_tas_contact, 0, sizeof(pms_tas_contact));
	pmove.rampoff += pms_frametime;
	if (pmove.landticks < PMLIM_LANDMAX)
		pmove.landticks++;	/* Patch 882: tickcount - m_iLandTick */

	/* --- CheckParameters (cpp:965): clamp the move values to maxspeed --- */
	pms_forwardmove = pmove.cmd.forwardmove;
	pms_sidemove    = pmove.cmd.sidemove;
	pms_upmove      = pmove.cmd.upmove;

	pms_maxspeed = PMSrc_EffectiveMaxSpeed ();

	if (pmove.pm_type != PM_SPECTATOR && pmove.pm_type != PM_OLD_SPECTATOR)
	{
		float spd = (pms_forwardmove * pms_forwardmove) + (pms_sidemove * pms_sidemove);
		if (spd != 0.0 && spd > pms_maxspeed * pms_maxspeed)
		{
			float ratio = pms_maxspeed / sqrt (spd);
			pms_forwardmove *= ratio;
			pms_sidemove    *= ratio;
			pms_upmove      *= ratio;
		}
	}

	if (pmove.pm_type == PM_DEAD || pmove.pm_type == PM_FREEZE || pmove.pm_type == PM_NONE)
	{
		pms_forwardmove = pms_sidemove = pms_upmove = 0;
	}

	/* --- ReduceTimers (cpp:1071) --- */
	if (pmove.ducktime > 0)
	{
		pmove.ducktime -= 1000.0f * pms_frametime;
		if (pmove.ducktime < 0)
			pmove.ducktime = 0;
	}
	/* A player rests in every kind of move, and also while pm_stamina is 0. */
	if (pmove.stamina > 0)
		pmove.stamina = PMStamina_Fall (pmove.stamina, pms_frametime);

	if (movevars.sourceversion >= 4)
		VectorScale(pmove.portaloffset, max(0, 1 - 10 * pms_frametime), pmove.portaloffset);
	AngleVectors (pmove.angles, pms_forward, pms_right, pms_up);

	/* P203: PMSrc_TryPlayerMove clears this on entry too, but not every tick
	   reaches it -- PMSrc_WalkMove returns early when the flat trace is clean.
	   Cleared here as well so nothing can read last tick's answer. */
	pms_portalcrossed = false;

	/* P206: once per tick, not once per trace.  Every plain trace site in this
	   file consults it, and the physent set does not change inside a move. */
	pms_haveportals = PM_AnyPortals ();

	/* Patch 280: cleared here so a noclip or frozen tick, which never reaches
	   the latch below, cannot inherit the previous tick's slide. */
	pms_slidetick = 0;
	pms_interacted = false;	/* P1709 */

	if (pmove.pm_type == PM_SPECTATOR || pmove.pm_type == PM_OLD_SPECTATOR ||
		pmove.pm_type == PM_FLY || pmove.pm_type == PM_6DOF)
	{
		PMSrc_NoClipMove ();
		return;
	}

	if (pmove.pm_type == PM_NONE || pmove.pm_type == PM_FREEZE)
	{
		PMSrc_CategorizePosition ();
		return;
	}

	PMSrc_CheckStuck ();
	pms_topcat = true;
	PMSrc_CategorizePosition ();
	pms_topcat = false;

	/* FTESurf Patch 280: latch the slide state for this tick.  Everything
	   downstream (gravity, the jump gate, the duck hull rules, StuckGround)
	   reads pms_slidetick, so a mid-tick re-categorize cannot change the rules
	   half way through -- Momentum's trigger state is likewise fixed for a tick. */
	pms_slidetick = pms_slidecontact;

	// P2676: the preceding tick classified the surface BEFORE FinishGravity.
	// Keep the top probe for ground, water and slide detection, but don't
	// shift the friction band by classifying dry flight again after gravity.
	// A real posture change may reclassify below (FinishDuck/FinishUnDuck).
	if (movevars.sourceversion >= 24 && pmove.pm_type == PM_NORMAL && !pmove.onground &&
		pmove.waterlevel < 2 && !pmove.srcladder && !pms_slidetick)
		pmove.surfacefriction = carriedfriction;

	cropair = PMSrc_CropAirDuck ();
	PMSrc_Duck ();
	// Portal movement consumes this output during the tick. Derive it from
	// this player's current posture, never a previous player's scratch value.
	if (movevars.sourceversion >= 4)
		PMSrc_SetDuckedEyeOffset(PMSrc_DuckFraction());

	/*Patch 260, temporary.  Deliberately HERE: Source calls Duck() then its
	  ladder block (gamemovement.cpp:4577 then :4591), so this is the line the
	  real hook will occupy and the probe measures the trace the mover would
	  actually make, not an approximation of it from somewhere else. */
	if (pm_ladderprobe.ival)
		PMSrc_LadderProbe ();

	/*Patch 260.  Source calls Duck() at gamemovement.cpp:4577 and the ladder
	  block at :4591, in that order, on every movetype -- so the hook goes AFTER
	  the duck, never before.  A true return means the ladder move owns the tick.
	  pmove.onladder is written unconditionally rather than only on the true path,
	  so the frame you step off is reported as off; it is an OUTPUT for QC/CSQC
	  (PMF_LADDER) and is not what carries the state -- see pmove.srcladder. */
	if (PMSrc_LadderMove (NULL))
	{
		pmove.onladder = true;
		PMSrc_FullLadderMove ();
		return;
	}
	pmove.onladder = false;

	if (cropair && !pmove.onground && pmove.waterlevel < 2)
		PMSrc_CropDuckMove ();
	PMSrc_FullWalkMove ();
}

/* --------------------------------------------------------------- entry pt */

/*
==================
PMSrc_PlayerMove

Runs whole fixed ticks and carries the remainder.

WHY A FIXED TICK AT ALL
-----------------------
FTE drives player physics per usercmd with frametime = cmd.msec/1000
(sv_user.c:7512), so the simulation step is whatever the client's framerate
happened to produce.  Source instead runs exactly one CGameMovement pass per
tick interval.  That difference is not cosmetic for surfing: air acceleration
adds `airaccel * wishspeed * dt` per step against a fixed 30 u/s budget, so
the speed you gain from a ramp depends on the step size.  A trainer that
rewards a particular framerate is worse than useless.

66.666... Hz is 15 ms EXACTLY, which is the reason it works cleanly here:
usercmd_t.msec is an integer number of milliseconds, so a 15 ms command
survives the round trip losslessly.  64-tick's 15.625 ms would not.

The carry (pmove.msec_carry) is part of the predicted state and is propagated
through the client's replay, so a dropped or doubled packet cannot desync the
client from the server.
==================
*/
/* Patch 882: the triggers the last command touched.  Momentum strips the
   buttons (player_command.cpp:423) and leaves forwardmove/sidemove, which
   would make bhop_offstyles' one-key sections do nothing; the FGD says
   "prevent moving", so the move itself is cut.  Walking players only. */
static void PMSrc_ApplyLimits (void)
{
	int lim = pmove.momlimit;

	pms_momslide = 0;
	if (movevars.sourceversion < 10)
		return;
	if (pmove.pm_type != PM_NORMAL)
		return;
	if (pmove.momslide & PMSLIDE_ACTIVE)
		pms_momslide = pmove.momslide & (PMSLIDE_ACTIVE|PMSLIDE_STAYON|PMSLIDE_ALLOWJUMP|PMSLIDE_NOGRAVITY);
	if (pms_momslide)
		pms_anyslide = true;
	if (!lim)
		return;
	if (((lim & PMLIM_FORWARD) && pmove.cmd.forwardmove > 0) || ((lim & PMLIM_BACK) && pmove.cmd.forwardmove < 0))
		pmove.cmd.forwardmove = 0;
	if (((lim & PMLIM_RIGHT) && pmove.cmd.sidemove > 0) || ((lim & PMLIM_LEFT) && pmove.cmd.sidemove < 0))
		pmove.cmd.sidemove = 0;
	if (lim & PMLIM_JUMP)
		pmove.cmd.buttons &= ~BUTTON_JUMP;
	if (lim & PMLIM_CROUCH)
		pmove.cmd.buttons &= ~BUTTON_DUCK;
	if (lim & PMLIM_SPRINT)		/* IN_SPEED, CS's shift-walk (mom_triggers.cpp:1316); WALK is AHOP's IN_WALK */
		pmove.cmd.buttons &= ~BUTTON_SPEED;
}

void PMSrc_PlayerMove (float gamespeed)
{
	float tick = movevars.ticrate;
	float avail;
	int iters = 0;
	int i;

	if (tick < 0.001f)
		tick = 0.015f;

	/* Source has no arbitrary gravity direction. */
	pmove.gravitydir[0] = 0;
	pmove.gravitydir[1] = 0;
	pmove.gravitydir[2] = -1;

	pms_frametime = tick;
	pms_surfed = false;
	bih_sourceclip = (movevars.fixrampbugs >= 2);	//Patch 492: cleared at the end
	bih_phybrushes = (movevars.sourceversion >= 7);	//Patch 764: likewise
	bih_phyfix = (movevars.sourceversion >= 9);	//Patch 888: likewise
	bih_phypick = (movevars.sourceversion >= 12);	//Patch 1248: likewise
	bih_oldwind = (movevars.sourceversion < 13);	//Patch 1630: likewise (render winding is everyone else's default)
	bih_vphys = (movevars.sourceversion >= 15);	//Patch 1713: likewise (VPHYSICS brush entities through their vcollide)
	bih_oldbevel = (movevars.sourceversion < 16);	//Patch 1748: likewise (far brushes keep the bevels built about the origin)
	bih_vphysmdl = (movevars.sourceversion >= 17);	//Patch 1812: likewise (prop models' .phy pieces as brushes)
	bih_vbspgeopick = (movevars.sourceversion >= 18);
	bih_oldscale = (movevars.sourceversion < 19);	//Patch 2150: likewise (scaled static props keep their scale-1 hull)

	/* FTESurf Patch 280: once per command -- the physent set does not change
	   inside a move.  With pm_slide 0, or on a map with no func_slide, this is
	   a byte scan and nothing in the slide path is reachable. */
	pms_anyslide = false;
	if (movevars.slide)
	{
		for (i = 1; i < pmove.numphysent; i++)
		{
			if (pmove.physents[i].slideflags)
			{
				pms_anyslide = true;
				break;
			}
		}
	}
	pms_slidecontact = 0;
	pms_slidetick = 0;
	pms_physslide = pms_anyslide;

	PMSrc_ApplyLimits ();

	if (pmove.surfacefriction <= 0)
		pmove.surfacefriction = 1.0f;

	/* Width from the entity, height from movevars -- see PMSrc_ApplyHull for
	   why the height cannot come from the entity. */
	VectorCopy (pmove.player_mins, pms_standmins);
	VectorCopy (pmove.player_maxs, pms_standmaxs);

	/*
	  ...and the FLOOR from neither: in Source the origin IS the feet, so the
	  box bottom is 0 by definition.  Momentum never derives this at all -- it
	  passes the literal VEC_HULL_MIN/VEC_HULL_MAX to UTIL_TraceHull
	  (mom_gamemovement.cpp:736).  Taking it from the entity is what turned one
	  bad setmodel into a movement bug:

	  FTESurf's PutClientInServer used to setsize() the CS:S hull and THEN
	  setmodel(self, "").  An empty model string does not load, so PF_setmodel
	  took its "nq pretended that its models were all +/- 16" fallback
	  (pr_cmds.c:3181-3186, reachable because the game sets
	  sv_gameplayfix_setmodelsize_qw 1 for prop bounds) and stamped mins.z=-16
	  over the hull.  This function then read it, ApplyHull derived the top from
	  it, and the box became -16..46 -- the correct height, 62, in the wrong
	  place.  The feet rested on the floor with the ORIGIN 16 units above it, so
	  the eye sat at 80 rather than 64, while every diagnostic that measured the
	  eye against the ORIGIN kept reporting a perfectly correct 64.  sv_user.c
	  writes the hull back to the entity each move, so it never healed.

	  Pinning it here fixes the movement for any mod that gets this wrong, and
	  the warning makes sure it cannot hide silently a second time.
	*/
	if (pms_standmins[2] != 0)
	{
		if (!pms_warned_hullfloor)
		{
			pms_warned_hullfloor = true;
			Con_Printf (CON_WARNING "Source physics: player mins[2] is %g, not 0. "
						"The origin must be at the feet; using 0. "
						"Check that the mod's setsize runs AFTER its setmodel.\n",
						pms_standmins[2]);
		}
		pms_standmins[2] = 0;
	}

	PMSrc_ApplyHull ();

	pmove.numtouch = 0;

	avail = pmove.msec_carry + (pmove.cmd.msec * 0.001f * gamespeed);

	while (avail + PMSRC_TICK_EPSILON >= tick)
	{
		if (iters >= PMSRC_MAX_TICKS)
		{
			/* Config is wrong (cl_netfps far below the tick rate, or a huge
			   stall).  Drop the excess rather than hitching. */
			avail = 0;
			break;
		}
		PMSrc_Tick ();
		if (movevars.sourceversion >= 11)
		{
			PMSrc_SetDuckedEyeOffset(PMSrc_DuckFraction());
			PMSrc_ClipEye();
		}
		avail -= tick;
		iters++;
	}

	if (avail < 0)
		avail = 0;
	pmove.msec_carry = avail;

	/*FTESurf Patch 325: publish the tick count for this command.

	  `iters` is the only place in the tree this number has ever existed, and it
	  was discarded at function exit.  It is the honest unit of a run: the run
	  clock has always been SAMPLED off sv.time, which advances once per SERVER
	  FRAME, so every usercmd inside one frame reads the same clock and a run time
	  cannot be reproduced by re-simulating the inputs that produced it.  This
	  number can be.

	  COUNTED UNCONDITIONALLY, including for spectators, dead, noclipping and
	  frozen players.  The pm_type dispatch lives INSIDE PMSrc_Tick, so by the
	  time a noclip or a MOVETYPE_NONE pin is recognised the tick has already been
	  spent -- and that is the right meaning to publish: "ticks of simulation this
	  command ran", a fact about the mover, with no policy in it.  Whether a
	  frozen tick should count towards a RUN is a question about runs, and it is
	  answered in QC beside the existing freeze, which is the only side that knows
	  a run is happening.  Stated because the next reader will assume the opposite.

	  Note the count scales with gamespeed exactly as sv.time does (see `avail`
	  above), so this closes no part of the sv_gamespeed hole -- pms_lockedmovevars
	  stays load-bearing.  What it IS invariant to is a client under-reporting
	  cmd.msec: fewer ticks is both a slower player and a slower clock, where a
	  wall clock would keep running. */
	pmove.ticksrun = (unsigned int)iters;
	pmove.tickused = tick;	/*the rate travels with the count -- see pmove.h*/

	pmove.surfing = pms_surfed;

	/* Hand the mod the hull we settled on, so the server can resize the
	   edict and the client can predict with the same box. */
	PMSrc_ApplyHull ();

	/* ...and the eye height that goes with it.  Derived from the carried duck
	   state rather than written during the ticks -- see PMSrc_DuckFraction. */
	PMSrc_SetDuckedEyeOffset (PMSrc_DuckFraction ());
	PMSrc_ClipEye();
	bih_sourceclip = 0;
	bih_phybrushes = 0;
	bih_phyfix = 0;
	bih_phypick = 0;
	bih_oldwind = 0;
	bih_vphys = 0;
	bih_oldbevel = 0;
	bih_vphysmdl = 0;
	bih_vbspgeopick = 0;
	bih_oldscale = 0;
}

/*
================================================================================
  pm_selftest -- numeric verification.

  Drives the REAL functions above (not a reimplementation) with known inputs
  and checks them against values derived from the reference sources, so a
  regression shows up as a number rather than as "surfing feels off".

  Expected values come from movementmath's test suite, re-derived for
  dt = 0.015 instead of its 1/128, plus the CS:S tunings from
  gamemovement_momentummod.cpp. P916 also traces synthetic box physents, so
  this still runs with no map loaded.
================================================================================
*/
static int pms_test_fails;

static void PMSrc_Check (const char *what, float got, float expect, float tol)
{
	float d = got - expect;
	if (d < 0) d = -d;
	if (d <= tol)
		Con_Printf ("  ^2ok^7   %-34s %12.5f\n", what, got);
	else
	{
		Con_Printf ("  ^1FAIL^7 %-34s %12.5f  (expected %.5f)\n", what, got, expect);
		pms_test_fails++;
	}
}

static void PMSrc_TASContactTests(void)
{
	trace_t trace, recovered;
	vec3_t normal, point;
	float distance;
	int count = pmove.numphysent, world = pmove.physents[0].info;
	int other = pmove.physents[1].info;
	qboolean enabled = pms_tas_contact_observe;
	pms_tas_contact_t saved = pms_tas_contact;

	memset(&trace, 0, sizeof(trace));
	trace.plane.normal[0] = 0.8660254f;
	trace.plane.normal[2] = 0.5f;
	trace.plane.dist = 32;
	trace.endpos[0] = 12;
	pmove.numphysent = 2;
	pmove.physents[0].info = 0;
	pmove.physents[1].info = 17;
	PMSrc_TASContactBegin(false);
	PMSrc_TASContactHit(&trace);
	PMSrc_Check("P1344 disabled contact observer", PMSrc_TASContactEnd(normal, &distance, point), 0, 0);
	PMSrc_TASContactBegin(true);
	PMSrc_Check("P1344 no contact is not a ramp", PMSrc_TASContactEnd(normal, &distance, point), 0, 0);
	PMSrc_TASContactBegin(true);
	PMSrc_TASContactHit(&trace);
	PMSrc_Check("P1344 actual world index0", PMSrc_TASContactEnd(normal, &distance, point), 1, 0);
	PMSrc_Check("P1344 actual normal retained", normal[2], 0.5f, 0);
	PMSrc_Check("P1344 actual plane retained", distance, 32, 0);
	PMSrc_Check("P1344 actual trace point retained", point[0], 12, 0);
	PMSrc_Check("P1344 end closes observation", PMSrc_TASContactEnd(normal, &distance, point), 0, 0);
	PMSrc_Check("P1344 unarmed normal cleared", DotProduct(normal, normal), 0, 0);
	PMSrc_Check("P1344 unarmed point cleared", DotProduct(point, point), 0, 0);
	PMSrc_Check("P1344 unarmed plane cleared", distance, 0, 0);
	trace.entnum = 1;
	PMSrc_TASContactBegin(true);
	PMSrc_TASContactHit(&trace);
	PMSrc_Check("P1344 nonworld does not qualify", PMSrc_TASContactEnd(normal, &distance, point), 2, 0);
	trace.entnum = 2;
	PMSrc_TASContactBegin(true);
	PMSrc_TASContactHit(&trace);
	PMSrc_Check("P1344 invalid positive entity", PMSrc_TASContactEnd(normal, &distance, point), 3, 0);
	trace.entnum = -1;
	PMSrc_TASContactBegin(true);
	PMSrc_TASContactHit(&trace);
	PMSrc_Check("P1344 invalid negative entity", PMSrc_TASContactEnd(normal, &distance, point), 3, 0);
	trace.entnum = 0;
	PMSrc_TASContactBegin(true);
	PMSrc_TASContactHit(&trace);
	PMSrc_TASContactHit(&trace);
	PMSrc_Check("P1344 same plane is stable", PMSrc_TASContactEnd(normal, &distance, point), 1, 0);
	PMSrc_TASContactBegin(true);
	PMSrc_TASContactHit(&trace);
	trace.plane.dist = 33;
	PMSrc_TASContactHit(&trace);
	PMSrc_Check("P1344 two planes are ambiguous", PMSrc_TASContactEnd(normal, &distance, point), 3, 0);
	trace.plane.dist = HUGE_VALF;
	PMSrc_TASContactBegin(true);
	PMSrc_TASContactHit(&trace);
	PMSrc_Check("P1344 infinite plane refused", PMSrc_TASContactEnd(normal, &distance, point), 3, 0);
	trace.plane.dist = 32;
	VectorClear(trace.plane.normal);
	PMSrc_TASContactBegin(true);
	PMSrc_TASContactHit(&trace);
	PMSrc_Check("P1344 invalid normal refused", PMSrc_TASContactEnd(normal, &distance, point), 3, 0);
	// The old normal-only recovery trace looks valid without a witness.
	// Exercise the production substitution/abstention, leaving trace bytes
	// identical to the old mover's normal substitution.
	VectorSet(trace.plane.normal, 0.8660254f, 0, 0.5f);
	memcpy(&recovered, &trace, sizeof(trace));
	VectorSet(normal, 0, 0.8660254f, 0.5f);
	VectorCopy(normal, trace.plane.normal);
	PMSrc_TASContactBegin(true);
	PMSrc_TASContactHit(&trace);
	PMSrc_Check("P1344 recovery normal-only control qualifies", PMSrc_TASContactEnd(normal, &distance, point), 1, 0);
	PMSrc_TASContactBegin(true);
	PMSrc_TASContactRecovery(&recovered, normal);
	PMSrc_TASContactHit(&recovered);
	PMSrc_Check("P1344 recovery witness refuses synthetic plane", PMSrc_TASContactEnd(normal, &distance, point), 3, 0);
	PMSrc_Check("P1344 recovery movement trace unchanged", memcmp(&trace, &recovered, sizeof(trace)) == 0, 1, 0);
	{
		playermove_t *held = BZ_Malloc(sizeof(*held));
		vec3_t control;
		physent_t *floor;
		qboolean stuck;
		*held = pmove;
		memset(&pmove, 0, sizeof(pmove));
		pmove.skipent = -1;
		pmove.pm_type = PM_NORMAL;
		pmove.numphysent = 1;
		VectorSet(pmove.player_mins, -16, -16, 0);
		VectorSet(pmove.player_maxs, 16, 16, 62);
		floor = &pmove.physents[0];
		VectorSet(floor->mins, -128, -128, -100);
		VectorSet(floor->maxs, 128, 128, -0.25f);
		PMSrc_TASContactBegin(true);
		PMSrc_CheckStuck();
		PMSrc_TASContactHit(&trace);
		PMSrc_Check("P1350 clear origin keeps world contact", PMSrc_TASContactEnd(normal, &distance, point), 1, 0);
		VectorSet(pmove.origin, 0, 0, -0.5f);
		PMSrc_Check("P1350 initial solid actually acts", PM_TestPlayerPosition(pmove.origin, false), 0, 0);
		PMSrc_TASContactBegin(true);
		// Compiled-out-witness control: the SAME real recovery still runs.
		pms_tas_contact_observe = false;
		stuck = PMSrc_CheckStuck();
		pms_tas_contact_observe = true;
		VectorCopy(pmove.origin, control);
		PMSrc_Check("P1350 old unstuck physically acts", !stuck && control[2] > -0.5f && PM_TestPlayerPosition(control, false), 1, 0);
		PMSrc_TASContactHit(&trace);
		PMSrc_Check("P1350 old unstuck witness omission", PMSrc_TASContactEnd(normal, &distance, point), 1, 0);
		VectorSet(pmove.origin, 0, 0, -0.5f);
		PMSrc_TASContactBegin(true);
		stuck = PMSrc_CheckStuck();
		PMSrc_Check("P1350 observed unstuck physically acts", !stuck && PM_TestPlayerPosition(pmove.origin, false), 1, 0);
		PMSrc_TASContactHit(&trace);
		PMSrc_Check("P1350 unstuck cannot become world ramp", PMSrc_TASContactEnd(normal, &distance, point), 3, 0);
		PMSrc_Check("P1350 unstuck body matches old path", VectorCompare(pmove.origin, control), 1, 0);
		VectorSet(floor->mins, -1024, -1024, -1024);
		VectorSet(floor->maxs, 1024, 1024, 1024);
		VectorClear(pmove.origin);
		PMSrc_TASContactBegin(true);
		PMSrc_Check("P1350 unresolved stuck actually acts", PMSrc_CheckStuck(), 1, 0);
		PMSrc_Check("P1350 unresolved stuck is unsupported", PMSrc_TASContactEnd(normal, &distance, point), 3, 0);
		PMSrc_Check("P1350 unresolved stuck body unchanged", VectorCompare(pmove.origin, vec3_origin), 1, 0);
		pmove = *held;
		BZ_Free(held);
	}
	pmove.numphysent = count;
	pmove.physents[0].info = world;
	pmove.physents[1].info = other;
	pms_tas_contact_observe = enabled;
	pms_tas_contact = saved;
}

/* What a jump has left with the present pool: 1 when rested. */
static float PMSrc_TestStrength (void)
{
	return PMStamina_JumpVelocity (movevars.stamina, movevars.staminarecovery, pmove.stamina, 1);
}

/*
  Drive one jump tick exactly as FullWalkMove sequences it, and return the
  velocity the MOVE is performed with -- the value AirMove would multiply by
  frametime.  velocity[2] is left holding the end-of-tick value, so a caller
  can check both.

  Every case starts rested (pmove.stamina 0): the case before it has jumped, and
  a tired player would come out lower.
*/
static float PMSrc_TestJumpDrift (float vz0, qboolean ducking)
{
	float drift;

	VectorClear (pmove.velocity);
	pmove.velocity[2] = vz0;
	pmove.onground    = true;
	pmove.ducked      = false;
	pmove.ducking     = ducking;
	pmove.oldbuttons  = 0;
	pmove.cmd.buttons = BUTTON_JUMP;
	pmove.waterlevel  = 0;
	pmove.stamina     = 0;

	PMSrc_StartGravity ();
	PMSrc_CheckJumpButton ();
	drift = pmove.velocity[2];
	PMSrc_FinishGravity ();

	pmove.ducking = false;
	return drift;
}

/* The apex a leapfrog integrator reaches from a given drift velocity.  The
   half-step is what Build 14's numbers were missing. */
static float PMSrc_TestJumpHeight (float drift)
{
	float v = drift + movevars.gravity * 0.5f * pms_frametime;
	return (v * v) / (2 * movevars.gravity);
}

static void PMSrc_TestBankGravity(void)
{
	static const struct
	{
		const char *name;
		float profile, gravity, dt, before;
		int gate;
		qboolean changed;
	} cases[] = {
		{"P1129 half finish used", .5f, 800, .015f, 0, 0, true},
		{"P1129 zero means default", 0, 800, .015f, 0, 0, false},
		{"P1129 one is default", 1, 800, .015f, 0, 0, false},
		{"P1129 zero base has no property work", .5f, 0, .015f, 17, 0, false},
		{"P1129 zero dt has no work", .5f, 800, 0, 17, 0, false},
		{"P1129 rounded away", 1.00000011920928955f, 800, .015f, 3000, 0, false},
		{"P1129 velocity clamp discards work", .5f, 800, .015f, -3500, 0, false},
		{"P1129 grounded overwrite discards work", .5f, 800, .015f, 0, 1, false},
		{"P1129 disabled gravity", .5f, 800, .015f, 0, 2, false},
		{"P1129 waterjump skip", .5f, 800, .015f, 0, 4, false},
		{"P1129 unarmed observer", .5f, 800, .015f, 0, 8, false},
		{"P1129 double finish used", 2, 800, .015f, 0, 0, true}
	};
	static const struct
	{
		const char *name;
		float profile, gravity, before, result;
		qboolean changed;
	} exceptional[] = {
		{"NaN surviving finish", NAN, 800, 0, 0, true},
		{"positive infinity surviving finish", INFINITY, 800, 0, -3500, true},
		{"negative infinity surviving finish", -INFINITY, 800, 0, 3500, true},
		{"NaN identical sanitized finish", NAN, 800, 6, 0, false},
		{"infinity identical saturation", INFINITY, 800, -3500, -3500, false},
		{"zero world NaN surviving finish", NAN, 0, 5, 0, true},
		{"zero world infinity surviving finish", INFINITY, 0, 5, 0, true},
		{"zero world infinity identical finish", INFINITY, 0, 0, 0, false},
		{"NaN world identical finish", .5f, NAN, 5, 0, false},
		{"infinite world identical saturation", .5f, INFINITY, 0, -3500, false},
		{"opposite infinite world finish", -.5f, INFINITY, 0, 3500, true}
	};
	vec3_t velocity, origin, probe, bankbefore;
	movevars_t mv = movevars;
	float ft = pms_frametime, wjt = pmove.waterjumptime;
	int slide = pms_slidetick, i;
	qboolean ground = pmove.onground;
	qboolean observe = pms_bankgravity_observe, used = pms_bankgravity_used;
	VectorCopy(pmove.velocity, velocity);
	VectorCopy(pmove.origin, origin);
	for (i = 0; i < countof(cases); ++i)
	{
		movevars.entgravity = cases[i].profile;
		movevars.gravity = cases[i].gravity;
		movevars.maxvelocity = 3500;
		pms_frametime = cases[i].dt;
		pmove.onground = !!(cases[i].gate & 1);
		pms_slidetick = (cases[i].gate & 2) ? PMSLIDE_NOGRAVITY : 0;
		pmove.waterjumptime = (cases[i].gate & 4) ? 1 : 0;
		VectorSet(pmove.velocity, 0, 0, cases[i].before);
		VectorCopy(pmove.velocity, bankbefore);
		PMSrc_BankGravityBegin(!(cases[i].gate & 8));
		PMSrc_FinishGravity();
		if (pmove.onground) pmove.velocity[2] = 0;
		if (PMSrc_BankGravityFinishChanged(bankbefore, pmove.velocity, NULL))
			pms_bankgravity_used = true;
		PMSrc_Check(cases[i].name, PMSrc_BankGravityEnd(), cases[i].changed, 0);
		PMSrc_Check("P1129 end clears command observation", PMSrc_BankGravityEnd(), 0, 0);
	}
	PMSrc_BankGravityBegin(true);
	PMSrc_Check("P1129 no actual tick", PMSrc_BankGravityEnd(), 0, 0);
	PMSrc_BankGravityBegin(true);
	VectorSet(probe, 0, 0, 0);
	PMSrc_NextTickVelocity(probe, .015f, 800, .5f, probe);
	PMSrc_Check("P1129 probe actually computes gravity", probe[2], -3, .0001f);
	PMSrc_Check("P1129 probe is not real use", PMSrc_BankGravityEnd(), 0, 0);
	for (i = 0; i < countof(exceptional); ++i)
	{
		char name[128];
		movevars.entgravity = exceptional[i].profile;
		movevars.gravity = exceptional[i].gravity;
		movevars.maxvelocity = 3500;
		pms_frametime = .015f;
		pmove.onground = false;
		pmove.waterjumptime = 0;
		pms_slidetick = 0;
		VectorSet(pmove.velocity, 0, 0, exceptional[i].before);
		VectorCopy(pmove.velocity, bankbefore);
		PMSrc_BankGravityBegin(true);
		PMSrc_FinishGravity();
		Q_snprintfz(name, sizeof(name), "P1129 %s output", exceptional[i].name);
		PMSrc_Check(name, pmove.velocity[2], exceptional[i].result, 0);
		if (PMSrc_BankGravityFinishChanged(bankbefore, pmove.velocity, NULL))
			pms_bankgravity_used = true;
		Q_snprintfz(name, sizeof(name), "P1129 %s used", exceptional[i].name);
		PMSrc_Check(name, PMSrc_BankGravityEnd(), exceptional[i].changed, 0);
	}
	{
		float source = -3e38f, selected;
		movevars.gravity = 800;
		selected = source * movevars.gravity;
		PMSrc_Check("P1129 finite property overflows selection", isfinite(source) && !isfinite(selected), 1, 0);
		movevars.entgravity = selected / movevars.gravity;
		VectorSet(pmove.velocity, 0, 0, 0);
		VectorCopy(pmove.velocity, bankbefore);
		PMSrc_BankGravityBegin(true);
		PMSrc_FinishGravity();
		PMSrc_Check("P1129 overflowed selection actual output", pmove.velocity[2], 3500, 0);
		if (PMSrc_BankGravityFinishChanged(bankbefore, pmove.velocity, NULL))
			pms_bankgravity_used = true;
		PMSrc_Check("P1129 overflowed selection surviving finish", PMSrc_BankGravityEnd(), 1, 0);
	}
	// Numeric tail seam: real finish plus the existing accepted projection.
	// No world/trace is supplied by this selftest.
	for (i = 0; i < 3; ++i)
	{
		float d;
		movevars.entgravity = .5f;
		movevars.gravity = 800;
		movevars.maxvelocity = 3500;
		if (i == 2) movevars.gravity = movevars.maxvelocity = INFINITY;
		pms_frametime = .015f;
		pmove.onground = false;
		pmove.waterjumptime = 0;
		pms_slidetick = 0;
		VectorSet(probe, i == 1 ? .6f : 0, 0, i == 1 ? .8f : 1);
		VectorSet(pmove.velocity, 100, 0, 0);
		VectorCopy(pmove.velocity, bankbefore);
		PMSrc_BankGravityBegin(true);
		PMSrc_FinishGravity();
		d = DotProduct(pmove.velocity, probe);
		VectorMA(pmove.velocity, -d, probe, pmove.velocity);
		if (i == 2)
			PMSrc_Check("P1129 exceptional projection actually acted",
				isnan(pmove.velocity[0]) && isnan(pmove.velocity[1]) && isnan(pmove.velocity[2]), 1, 0);
		else PMSrc_Check(i ? "P1129 slope projection actually acted" : "P1129 flat projection actually acted",
			pmove.velocity[2], i ? -49.0800018f : 0, .0001f);
		if (PMSrc_BankGravityFinishChanged(bankbefore, pmove.velocity, probe))
			pms_bankgravity_used = true;
		PMSrc_Check(i == 2 ? "P1129 identical exceptional projection discarded" :
			(i ? "P1129 projected tangent finish retained" : "P1129 projected flat finish discarded"),
			PMSrc_BankGravityEnd(), i == 1 ? 1 : 0, 0);
	}
	movevars = mv;
	VectorCopy(velocity, pmove.velocity);
	VectorCopy(origin, pmove.origin);
	pms_frametime = ft;
	pmove.waterjumptime = wjt;
	pmove.onground = ground;
	pms_slidetick = slide;
	pms_bankgravity_observe = observe;
	pms_bankgravity_used = used;
}

/* Full production water-jump path, not a numeric-only gravity witness. */
static void PMSrc_TestBankWaterJumpGravity(void)
{
	static const struct
	{
		const char *name;
		int level, gate;
		float gravity, remaining, vz;
		qboolean used;
	} cases[] = {
		{"shallow", 1, 0, .5f, 1, 256, true},
		{"shallow expires", 1, 0, .5f, .005f, 256, true},
		{"dry expires", 0, 0, .5f, 1, 256, true},
		{"finite Z carrier", 1, 1, .5f, 1, 256, true},
		{"zero default", 1, 0, 0, 1, 256, false},
		{"one default", 1, 0, 1, 1, 256, false},
		{"clamp discards difference", 1, 0, .5f, 1, -3500, false},
		{"deep unsupported", 2, 0, .5f, 1, 256, false},
		{"grounded unsupported", 1, 2, .5f, 1, 256, false},
		{"collision unsupported", 1, 4, .5f, 1, 256, false},
		{"landing unsupported", 1, 8, .5f, 1, 0, false},
		{"legacy unsupported", 1, 16, .5f, 1, 256, false},
		{"nonfinite property unsupported", 1, 0, INFINITY, 1, 256, false},
		{"nonfinite timer unsupported", 1, 0, .5f, INFINITY, 256, false},
		{"cf-air dry landing", 0, 8|32, 2, 1, 0, true},
		{"cf-air shallow landing", 1, 8|32, 2, 1, 0, true},
		{"cf-air ordinary landing", 0, 8|32|64, 2, 0, 0, true},
		{"cf-air shallow ordinary landing", 1, 8|32|64, 2, 0, 0, true},
		{"cf-air default stays air", 0, 8|32|64, 1, 0, 0, false},
		{"cf-air zero stays air", 1, 8|32, 0, 1, 0, false},
		{"both land foreign", 1, 8, 2, 1, 0, false},
		{"both land ordinary", 0, 8|64, 2, 0, 0, false},
		{"ordinary surviving air", 0, 64, 2, 0, 0, true},
		{"ordinary infinite property landing", 0, 8|32|64|128, INFINITY, 0, 0, false},
		{"ordinary infinite cap landing", 0, 8|32|64|256, 2, 0, 0, false},
		{"ordinary NaN cap landing", 0, 8|32|64|512, 2, 0, 0, false},
		{"ordinary infinite world shared landing", 0, 8|64|128|1024, 2, 0, 0, false}
	};
	playermove_t *saved = BZ_Malloc(sizeof(pmove));
	playermove_t *initial = BZ_Malloc(sizeof(pmove));
	playermove_t *unobserved = BZ_Malloc(sizeof(pmove));
	movevars_t mv = movevars, trial;
	float ft = pms_frametime;
	int slide = pms_slidetick, momslide = pms_momslide, i, pass;
	qboolean portals = pms_haveportals, anyslide = pms_anyslide;
	qboolean crossed = pms_portalcrossed, surfed = pms_surfed;
	qboolean observe = pms_bankgravity_observe, used = pms_bankgravity_used;
	vec3_t default_origin;
	qboolean default_ground = false;
	char name[128];
	memcpy(saved, &pmove, sizeof(pmove));
	movevars.sourceversion = 13;
	movevars.gravity = 800;
	movevars.maxvelocity = 3500;
	movevars.groundtracedist = 2;
	movevars.groundquadrants = 1;
	movevars.fixrampbugs = 0;
	movevars.bumpcount = 4;
	movevars.fixedges = movevars.fixslopes = 0;
	pms_frametime = .015f;
	for (i = 0; i < countof(cases); ++i)
	{
		memset(initial, 0, sizeof(*initial));
		initial->pm_type = PM_NORMAL;
		initial->skipent = -1;
		VectorSet(initial->player_mins, -16, -16, 0);
		VectorSet(initial->player_maxs, 16, 16, 72);
		VectorSet(initial->origin, 0, 0, 128);
		initial->velocity[2] = cases[i].vz;
		if (cases[i].gate & 64) VectorSet(initial->velocity, 50, 25, cases[i].vz);
		initial->surfacefriction = 1;
		initial->waterlevel = cases[i].level;
		initial->waterjumpremaining = cases[i].remaining;
		initial->waterjumpdir[0] = 50;
		initial->waterjumpdir[1] = 25;
		if (cases[i].gate & 1) initial->basevelocity[2] = 100;
		if (cases[i].gate & 2) initial->onground = true;
		if (cases[i].gate & 16) initial->waterjumptime = 1;
		if (cases[i].gate & (4 | 8))
		{
			initial->numphysent = 1;
			initial->physents[0].info = 1;
			initial->physents[0].scale = 1;
			if (cases[i].gate & 4)
			{
				VectorSet(initial->physents[0].mins, 16.3f, -256, 0);
				VectorSet(initial->physents[0].maxs, 32, 256, 512);
			}
			else
			{
				VectorSet(initial->physents[0].mins, -256, -256, -16);
				VectorSet(initial->physents[0].maxs, 256, 256, 0);
				initial->physents[0].origin[2] = (cases[i].gate & 32) ? 125.87f : 126.5f;
			}
		}
		for (pass = 0; pass < 3; ++pass)
		{
			memcpy(&pmove, initial, sizeof(pmove));
			pms_slidetick = pms_momslide = 0;
			pms_anyslide = pms_haveportals = pms_portalcrossed = pms_surfed = false;
			movevars.entgravity = pass ? cases[i].gravity : 1;
			movevars.gravity = (cases[i].gate & 1024) ? INFINITY : 800;
			movevars.maxvelocity = (cases[i].gate & 128) ? 12 :
				(cases[i].gate & 256) ? INFINITY : (cases[i].gate & 512) ? NAN : 3500;
			trial = movevars;
			PMSrc_BankGravityBegin(pass == 2);
			PMSrc_FullWalkMove();
			Q_snprintfz(name, sizeof(name), "P1514 %s pass%i use", cases[i].name, pass);
			PMSrc_Check(name, PMSrc_BankGravityEnd(), pass == 2 && cases[i].used, 0);
			if (!pass)
			{
				VectorCopy(pmove.origin, default_origin);
				default_ground = pmove.onground;
			}
			if (pass == 1) memcpy(unobserved, &pmove, sizeof(pmove));
			if (pass != 2) continue;
			Q_snprintfz(name, sizeof(name), "P1514 %s entire body preserved", cases[i].name);
			PMSrc_Check(name, memcmp(unobserved, &pmove, sizeof(pmove)) == 0, 1, 0);
			if (cases[i].used || ((cases[i].gate & 32) && (cases[i].gate & (128|256|512))))
			{
				Q_snprintfz(name, sizeof(name), "P1514 %s actual gravity body difference", cases[i].name);
				PMSrc_Check(name, !VectorCompare(pmove.origin, default_origin), 1, 0);
				Q_snprintfz(name, sizeof(name), "P1514 %s forced XY acted", cases[i].name);
				PMSrc_Check(name, pmove.origin[0] > 0 && pmove.origin[1] > 0, 1, 0);
			}
			if (cases[i].gate & 4)
				PMSrc_Check("P1514 collision actually clipped", pmove.origin[0] < .75f, 1, 0);
			if (cases[i].gate & 32)
			{
				PMSrc_Check("landing default canonical body stays airborne", default_ground, 0, 0);
				PMSrc_Check("landing selected canonical ground witness", pmove.onground, cases[i].used || (cases[i].gate & (128|256|512)), 0);
			}
			else if (cases[i].gate & 8)
				PMSrc_Check("P1514 landing actually acted", pmove.onground, 1, 0);
			if (cases[i].gate & (32|64))
				PMSrc_Check("landing entire movevars preserved", memcmp(&movevars, &trial, sizeof(movevars)) == 0, 1, 0);
			if (!cases[i].level || cases[i].remaining < pms_frametime)
				PMSrc_Check("P1514 assist actually expired", pmove.waterjumpremaining, 0, 0);
			PMSrc_Check("P1514 command use reset", PMSrc_BankGravityEnd(), 0, 0);
		}
	}
	movevars = mv;
	memcpy(&pmove, saved, sizeof(pmove));
	BZ_Free(unobserved);
	BZ_Free(initial);
	BZ_Free(saved);
	pms_frametime = ft;
	pms_slidetick = slide;
	pms_momslide = momslide;
	pms_haveportals = portals;
	pms_anyslide = anyslide;
	pms_portalcrossed = crossed;
	pms_surfed = surfed;
	pms_bankgravity_observe = observe;
	pms_bankgravity_used = used;
}

static void PMSrc_TestBankStartGravity(void)
{
	playermove_t *saved = BZ_Malloc(sizeof(pmove));
	movevars_t mv = movevars;
	float ft = pms_frametime;
	int slide = pms_slidetick, momslide = pms_momslide;
	qboolean portals = pms_haveportals, anyslide = pms_anyslide;
	qboolean crossed = pms_portalcrossed, surfed = pms_surfed;
	qboolean observe = pms_bankgravity_observe, used = pms_bankgravity_used;
	qboolean clear, changed;
	vec3_t normal, begin, accepted, velocity, relative, mins, maxs, dest;
	vec3_t savedforward, savedright;
	float maxspeed = pms_maxspeed;
	int axis;
	char name[96];
	trace_t hit;
	VectorCopy(pms_forward, savedforward);
	VectorCopy(pms_right, savedright);
	memcpy(saved, &pmove, sizeof(pmove));
	memset(&pmove, 0, sizeof(pmove));
	pmove.pm_type = PM_NORMAL;
	pmove.skipent = -1;
	VectorSet(pmove.player_mins, -16, -16, 0);
	VectorSet(pmove.player_maxs, 16, 16, 72);
	VectorCopy(pmove.player_mins, mins);
	VectorCopy(pmove.player_maxs, maxs);
	movevars.sourceversion = 13;
	movevars.entgravity = INFINITY;
	movevars.gravity = 800;
	movevars.maxvelocity = 3500;
	movevars.groundtracedist = 2;
	movevars.groundquadrants = 1;
	movevars.fixrampbugs = 0;
	movevars.bumpcount = 4;
	pms_frametime = .015f;
	pms_slidetick = pms_momslide = 0;
	pms_anyslide = pms_haveportals = false;
	VectorSet(pmove.origin, 0, 0, 128);
	PMSrc_BankGravityBegin(true);
	PMSrc_Check("P1131 default start admitted", PMSrc_BankGravityStartDefault(normal), 1, 0);
	PMSrc_Check("P1131 default start half", normal[2], -6, 0);
	PMSrc_StartGravity();
	PMSrc_Check("P1131 actual start saturated", pmove.velocity[2], -3500, 0);
	VectorCopy(pmove.origin, begin);
	PMSrc_TryPlayerMoveCore(NULL, NULL, &clear, false);
	PMSrc_Check("P1131 actual first clear trace", clear, 1, 0);
	PMSrc_Check("P1131 actual displacement acted", pmove.origin[2], 75.5f, 0);
	VectorCopy(pmove.origin, accepted);
	VectorCopy(pmove.velocity, velocity);
	PMSrc_FinishGravity();
	PMSrc_Check("P1131 local same finish remains no-use",
		PMSrc_BankGravityFinishChanged(velocity, pmove.velocity, NULL), 0, 0);
	changed = PMSrc_BankGravityAirChanged(begin, accepted, velocity, normal[2]);
	PMSrc_Check("P1131 earlier accepted displacement used", changed, 1, 0);
	PMSrc_Check("P1131 shadow preserves body origin", VectorCompare(pmove.origin, accepted), 1, 0);
	PMSrc_Check("P1131 shadow preserves velocity", VectorCompare(pmove.velocity, velocity), 1, 0);
	PMSrc_Check("P1131 quadrants restore mins", VectorCompare(pmove.player_mins, mins), 1, 0);
	PMSrc_Check("P1131 quadrants restore maxs", VectorCompare(pmove.player_maxs, maxs), 1, 0);
	if (changed) pms_bankgravity_used = true;
	PMSrc_Check("P1131 existing command use delivery", PMSrc_BankGravityEnd(), 1, 0);
	PMSrc_Check("P1131 command use reset", PMSrc_BankGravityEnd(), 0, 0);
	PMSrc_BankGravityBegin(true);
	movevars.entgravity = 0;
	PMSrc_Check("P1131 zero default excluded", PMSrc_BankGravityStartDefault(normal), 0, 0);
	movevars.entgravity = 1;
	PMSrc_Check("P1131 one default excluded", PMSrc_BankGravityStartDefault(normal), 0, 0);
	movevars.entgravity = INFINITY;
	pmove.onground = true;
	PMSrc_Check("P1131 grounded overwrite excluded", PMSrc_BankGravityStartDefault(normal), 0, 0);
	pmove.onground = false;
	pms_haveportals = true;
	PMSrc_Check("P1131 portal map excluded", PMSrc_BankGravityStartDefault(normal), 0, 0);
	pms_haveportals = false;
	pmove.basevelocity[2] = INFINITY;
	PMSrc_Check("P1131 nonfinite Z carrier excluded", PMSrc_BankGravityStartDefault(normal), 0, 0);
	pmove.basevelocity[2] = 0;
	pmove.waterjumpremaining = 1;
	PMSrc_Check("P1131 waterjump excluded", PMSrc_BankGravityStartDefault(normal), 0, 0);
	pmove.waterjumpremaining = 0;
	/* P1310: only the native dry/shallow full-walk domain; admission is not use. */
	{
		int level;
		for (level = -1; level <= 4; ++level)
		{
			pmove.waterlevel = level;
			PMSrc_BankGravityBegin(true);
			Q_snprintfz(name, sizeof(name), "P1310 water domain %i admitted", level);
			PMSrc_Check(name, PMSrc_BankGravityStartDefault(normal), level == 0 || level == 1, 0);
			Q_snprintfz(name, sizeof(name), "P1310 water domain %i alone not use", level);
			PMSrc_Check(name, PMSrc_BankGravityEnd(), 0, 0);
		}
		pmove.waterlevel = 1;
		PMSrc_BankGravityBegin(true);
		pmove.waterjumptime = 1;
		PMSrc_Check("P1310 shallow legacy waterjump excluded", PMSrc_BankGravityStartDefault(normal), 0, 0);
		pmove.waterjumptime = 0;
		pmove.waterjumpremaining = 1;
		PMSrc_Check("P1310 shallow waterjump excluded", PMSrc_BankGravityStartDefault(normal), 0, 0);
		pmove.waterjumpremaining = 0;
		pmove.waterlevel = 0;
	}
	pmove.cmd.buttons = BUTTON_JUMP;
	VectorClear(pmove.velocity);
	VectorCopy(pmove.velocity, velocity);
	PMSrc_Check("P1133 airborne button admitted", PMSrc_BankGravityStartDefault(normal), 1, 0);
	PMSrc_Check("P1133 airborne jump refused", PMSrc_CheckJumpButton(), 0, 0);
	PMSrc_Check("P1133 air refusal latches input", (pmove.oldbuttons & BUTTON_JUMP) != 0, 1, 0);
	PMSrc_Check("P1133 air refusal preserves velocity", VectorCompare(pmove.velocity, velocity), 1, 0);
	pmove.oldbuttons = BUTTON_JUMP;
	PMSrc_Check("P1133 held airborne button admitted", PMSrc_BankGravityStartDefault(normal), 1, 0);
	PMSrc_Check("P1133 held airborne jump refused", PMSrc_CheckJumpButton(), 0, 0);
	movevars.entgravity = 1;
	PMSrc_Check("P1133 held default input excluded", PMSrc_BankGravityStartDefault(normal), 0, 0);
	movevars.entgravity = INFINITY;
	pmove.onground = true;
	PMSrc_Check("P1131 grounded jump context excluded", PMSrc_BankGravityStartDefault(normal), 0, 0);
	pmove.oldbuttons = 0;
	pmove.velocity[2] = -6;
	movevars.entgravity = 1;
	movevars.normalizejump = 0;
	movevars.jumpvelocity = 268.3281572999747f;
	PMSrc_Check("P1133 actual grounded jump acts", PMSrc_CheckJumpButton(), 1, 0);
	PMSrc_Check("P1133 grounded jump rises finitely", isfinite(pmove.velocity[2]) && pmove.velocity[2] > 0, 1, 0);
	/* Patch 1589: HL2 jump boost at maxspeed 190 facing +x (cap 285 in post). */
	{
		static const struct { int kind; float vx, fmove, want; const char *name; } hl2[] = {
			{PMPROFILE_HL2PRE,	300,	190,	395,	"P1589 pre forward boost unclamped"},
			{PMPROFILE_HL2POST,	200,	190,	285,	"P1589 post boost stops at 1.5x maxspeed"},
			{PMPROFILE_HL2POST,	300,	190,	285,	"P1589 post forward over the cap is cut back"},
			{PMPROFILE_HL2POST,	-400,	0,		-515,	"P1589 post facing away, no input: ABH gain"},
			{PMPROFILE_HL2POST,	-400,	-190,	-285,	"P1589 post holding back clamps"},
			{PMPROFILE_HL2PRE,	-400,	0,		-400,	"P1589 pre facing away, no input: no change"},
			{PMPROFILE_NONE,	300,	190,	300,	"P1589 default profile has no boost"},
		};
		size_t h;
		for (h = 0; h < countof(hl2); h++)
		{
			movevars.profilekind = hl2[h].kind;
			pmove.onground = true; pmove.ducked = pmove.ducking = false;
			pmove.oldbuttons = 0; pmove.cmd.buttons = BUTTON_JUMP;
			VectorSet(pmove.velocity, hl2[h].vx, 0, 0);
			VectorSet(pms_forward, 1, 0, 0);
			pms_forwardmove = hl2[h].fmove; pms_maxspeed = 190;
			PMSrc_CheckJumpButton();
			PMSrc_Check(hl2[h].name, pmove.velocity[0], hl2[h].want, 0.001f);
		}
		{	/* P1589: HL2 sprint is 320/190 of maxspeed on +speed, refused fully ducked */
			float savems = movevars.maxspeed, savewalk = movevars.walkspeed, savestamon = movevars.stamina, savestam = pmove.stamina;
			int savebuttons = pmove.cmd.buttons;
			movevars.walkspeed = movevars.stamina = pmove.stamina = 0;	//as the profile sets them
			movevars.profilekind = PMPROFILE_HL2POST; movevars.maxspeed = 190;
			pmove.cmd.buttons = BUTTON_SPEED; pmove.pm_type = PM_NORMAL; pmove.ducked = false;
			PMSrc_Check("P1589 HL2 sprint maxspeed", PMSrc_EffectiveMaxSpeed(), 320, 0.001f);
			pmove.ducked = true;
			PMSrc_Check("P1589 HL2 no sprint fully ducked", PMSrc_EffectiveMaxSpeed(), 190, 0.001f);
			movevars.profilekind = PMPROFILE_NONE;
			PMSrc_Check("P1589 default +speed without walkspeed unchanged", PMSrc_EffectiveMaxSpeed(), 190, 0.001f);
			pmove.ducked = false; movevars.maxspeed = savems; pmove.cmd.buttons = savebuttons;
			movevars.walkspeed = savewalk; movevars.stamina = savestamon; pmove.stamina = savestam;
		}
		movevars.profilekind = PMPROFILE_NONE;
		pms_forwardmove = 0;
	}
	pmove.onground = false;
	pmove.oldbuttons = pmove.cmd.buttons = 0;
	movevars.entgravity = INFINITY;
	VectorSet(pms_forward, 1, 0, 0);
	VectorSet(pms_right, 0, 1, 0);
	pms_maxspeed = 320;
	for (axis = 0; axis < 2; ++axis)
	{
		VectorSet(pmove.origin, 0, 0, 128);
		VectorClear(pmove.velocity);
		VectorClear(pmove.basevelocity);
		pmove.basevelocity[axis] = 100;
		PMSrc_BankGravityBegin(true);
		Q_snprintfz(name, sizeof(name), "P1135 carrier %c admitted", axis ? 'Y' : 'X');
		PMSrc_Check(name, PMSrc_BankGravityStartDefault(normal), 1, 0);
		PMSrc_StartGravity();
		VectorCopy(pmove.origin, begin);
		PMSrc_AirMove(&clear, velocity);
		Q_snprintfz(name, sizeof(name), "P1135 carrier %c first clear", axis ? 'Y' : 'X');
		PMSrc_Check(name, clear, 1, 0);
		Q_snprintfz(name, sizeof(name), "P1135 carrier %c path acts", axis ? 'Y' : 'X');
		PMSrc_Check(name, velocity[axis] == 100 && pmove.velocity[axis] == 0 && pmove.origin[axis] == 1.5f, 1, 0);
		VectorCopy(pmove.origin, accepted);
		VectorCopy(pmove.velocity, relative);
		changed = PMSrc_BankGravityAirChanged(begin, accepted, velocity, normal[2]);
		Q_snprintfz(name, sizeof(name), "P1135 carrier %c total path used", axis ? 'Y' : 'X');
		PMSrc_Check(name, changed, 1, 0);
		Q_snprintfz(name, sizeof(name), "P1135 carrier %c relative path refused", axis ? 'Y' : 'X');
		PMSrc_Check(name, PMSrc_BankGravityAirChanged(begin, accepted, relative, normal[2]), 0, 0);
		Q_snprintfz(name, sizeof(name), "P1135 carrier %c observer preserves origin", axis ? 'Y' : 'X');
		PMSrc_Check(name, VectorCompare(pmove.origin, accepted), 1, 0);
		Q_snprintfz(name, sizeof(name), "P1135 carrier %c observer preserves relative velocity", axis ? 'Y' : 'X');
		PMSrc_Check(name, VectorCompare(pmove.velocity, relative), 1, 0);
		if (changed) pms_bankgravity_used = true;
		Q_snprintfz(name, sizeof(name), "P1135 carrier %c command use delivered", axis ? 'Y' : 'X');
		PMSrc_Check(name, PMSrc_BankGravityEnd(), 1, 0);
	}
	PMSrc_BankGravityBegin(true);
	VectorClear(pmove.basevelocity);
	{
		int i;
		float forwardmove = pms_forwardmove, sidemove = pms_sidemove;
		vec3_t finishbefore, linear;
		qboolean admitted, firstclear;
		pms_forwardmove = pms_sidemove = 0;
		for (i = 0; i < 4; ++i)
		{
			memset(&pmove, 0, sizeof(pmove));
			pmove.pm_type = PM_NORMAL;
			pmove.skipent = -1;
			VectorCopy(mins, pmove.player_mins);
			VectorCopy(maxs, pmove.player_maxs);
			pmove.surfacefriction = 1;
			pmove.velocity[0] = 80;
			pmove.velocity[2] = -3490;
			pmove.basevelocity[2] = (i & 1) ? -100 : 100;
			if (i >= 2) pmove.basevelocity[i - 2] = 100;
			movevars.entgravity = 16;
			pms_bankgravity_used = false;
			VectorCopy(pmove.origin, begin);
			VectorClear(normal);
			admitted = PMSrc_BankGravityStartDefault(normal);
			Q_snprintfz(name, sizeof(name), "P1136 carrier %i finite Z admitted", i);
			PMSrc_Check(name, admitted, 1, 0);
			Q_snprintfz(name, sizeof(name), "P1136 carrier %i default Z includes carry", i);
			PMSrc_Check(name, normal[2], (i & 1) ? -3497.5f : -3494.5f, 0);
			PMSrc_StartGravity();
			Q_snprintfz(name, sizeof(name), "P1136 carrier %i Z consumed once", i);
			PMSrc_Check(name, pmove.basevelocity[2], 0, 0);
			firstclear = false;
			PMSrc_AirMove(&firstclear, velocity);
			VectorCopy(pmove.origin, accepted);
			Q_snprintfz(name, sizeof(name), "P1136 carrier %i first clear acts", i);
			PMSrc_Check(name, firstclear, 1, 0);
			VectorMA(begin, pms_frametime, velocity, linear);
			Q_snprintfz(name, sizeof(name), "P1136 carrier %i total accepted path", i);
			PMSrc_Check(name, VectorCompare(linear, accepted), 1, 0);
			VectorCopy(pmove.velocity, finishbefore);
			PMSrc_FinishGravity();
			Q_snprintfz(name, sizeof(name), "P1136 carrier %i late clamp converges", i);
			PMSrc_Check(name, PMSrc_BankGravityFinishChanged(finishbefore, pmove.velocity, NULL), 0, 0);
			changed = admitted && firstclear && PMSrc_BankGravityAirChanged(begin, accepted, velocity, normal[2]);
			Q_snprintfz(name, sizeof(name), "P1136 carrier %i earlier path used", i);
			PMSrc_Check(name, changed, 1, 0);
			Q_snprintfz(name, sizeof(name), "P1136 carrier %i relative X retained", i);
			PMSrc_Check(name, pmove.velocity[0], 80, 0);
			Q_snprintfz(name, sizeof(name), "P1136 carrier %i relative Y retained", i);
			PMSrc_Check(name, pmove.velocity[1], 0, 0);
		}
		pms_forwardmove = forwardmove;
		pms_sidemove = sidemove;
	}
	pmove.basevelocity[0] = NAN;
	PMSrc_Check("P1135 NaN horizontal carrier refused", PMSrc_BankGravityStartDefault(normal), 0, 0);
	pmove.basevelocity[0] = INFINITY;
	PMSrc_Check("P1135 infinite X carrier refused", PMSrc_BankGravityStartDefault(normal), 0, 0);
	pmove.basevelocity[0] = 0;
	pmove.basevelocity[1] = -INFINITY;
	PMSrc_Check("P1135 infinite Y carrier refused", PMSrc_BankGravityStartDefault(normal), 0, 0);
	pmove.basevelocity[1] = 0;
	pmove.basevelocity[0] = 100;
	movevars.entgravity = 1;
	PMSrc_Check("P1135 default gravity carrier excluded", PMSrc_BankGravityStartDefault(normal), 0, 0);
	VectorClear(pmove.basevelocity);
	movevars.entgravity = INFINITY;
	PMSrc_BankGravityBegin(false);
	PMSrc_Check("P1131 unarmed excluded", PMSrc_BankGravityStartDefault(normal), 0, 0);
	VectorClear(pmove.velocity);
	PMSrc_TryPlayerMoveCore(NULL, NULL, &clear, false);
	PMSrc_Check("P1131 no trace is not first clear", clear, 0, 0);
	VectorSet(pmove.origin, 0, 0, 128);
	VectorSet(pmove.velocity, 0, 0, -1);
	VectorMA(pmove.origin, pms_frametime, pmove.velocity, dest);
	memset(&hit, 0, sizeof(hit));
	hit.entnum = -1;
	hit.plane.normal[2] = 1;
	VectorCopy(pmove.origin, hit.endpos);
	PMSrc_TryPlayerMoveCore(dest, &hit, &clear, false);
	PMSrc_Check("P1131 clipped trace is not first clear", clear, 0, 0);
	PMSrc_Check("P1131 clipped trace actually stopped body", pmove.velocity[2], 0, 0);
	pmove.numphysent = 1;
	pmove.physents[0].info = 1;
	pmove.physents[0].scale = 1;
	VectorSet(pmove.physents[0].mins, -256, -256, -16);
	VectorSet(pmove.physents[0].maxs, 256, 256, 0);
	VectorSet(pmove.physents[0].origin, 0, 0, 127);
	PMSrc_Check("P1131 default ground hit excluded", PMSrc_BankGravityGroundClear(pmove.origin), 0, 0);
	PMSrc_Check("P1131 ground refusal restores mins", VectorCompare(pmove.player_mins, mins), 1, 0);
	PMSrc_Check("P1131 ground refusal restores maxs", VectorCompare(pmove.player_maxs, maxs), 1, 0);
	memset(&hit, 0, sizeof(hit));
	hit.fraction = 1;
	VectorCopy(accepted, hit.endpos);
	PMSrc_Check("P1131 exact clear trace accepted", PMSrc_BankGravityTraceClear(&hit, accepted), 1, 0);
	hit.fraction = NAN;
	PMSrc_Check("P1131 NaN trace fraction refused", PMSrc_BankGravityTraceClear(&hit, accepted), 0, 0);
	hit.fraction = INFINITY;
	PMSrc_Check("P1131 infinite trace fraction refused", PMSrc_BankGravityTraceClear(&hit, accepted), 0, 0);
	hit.fraction = 1.01f;
	PMSrc_Check("P1131 over-one trace fraction refused", PMSrc_BankGravityTraceClear(&hit, accepted), 0, 0);
	hit.fraction = 1;
	hit.startsolid = true;
	PMSrc_Check("P1131 startsolid trace refused", PMSrc_BankGravityTraceClear(&hit, accepted), 0, 0);
	hit.startsolid = false;
	hit.endpos[2] += 1;
	PMSrc_Check("P1131 wrong trace endpoint refused", PMSrc_BankGravityTraceClear(&hit, accepted), 0, 0);
	{
		int i;
		float forwardmove = pms_forwardmove, sidemove = pms_sidemove;
		vec3_t unobserved_origin, unobserved_velocity;
		pms_forwardmove = pms_sidemove = 0;
		pms_maxspeed = 260;
		movevars.normalizejump = movevars.jumpaddrise = movevars.ktjump = 0;
		movevars.stamina = movevars.jumpzoffset = movevars.autobunny = 0;
		movevars.gravity = 1048576;
		movevars.jumpvelocity = 16000;
		pms_frametime = 1.0f / 64;
		for (i = 0; i < 6; ++i)
		{
			memset(&pmove, 0, sizeof(pmove));
			pmove.pm_type = PM_NORMAL;
			pmove.skipent = -1;
			VectorCopy(mins, pmove.player_mins);
			VectorCopy(maxs, pmove.player_maxs);
			VectorSet(pmove.origin, 0, 0, 128);
			pmove.surfacefriction = 1;
			pmove.numphysent = 1;
			pmove.physents[0].info = 1;
			pmove.physents[0].scale = 1;
			VectorSet(pmove.physents[0].mins, -256, -256, -16);
			VectorSet(pmove.physents[0].maxs, 256, 256, 0);
			pmove.physents[0].origin[2] = 128;
			if (i == 3)
			{
				pmove.numphysent = 2;
				pmove.physents[1].info = 2;
				pmove.physents[1].scale = 1;
				VectorSet(pmove.physents[1].mins, -256, -256, 0);
				VectorSet(pmove.physents[1].maxs, 256, 256, 16);
				pmove.physents[1].origin[2] = 220;
			}
			movevars.entgravity = (i == 0 || i == 4) ? 1 : 1.5f;
			PMSrc_CategorizePosition();
			Q_snprintfz(name, sizeof(name), "P1139 groundjump %i actual contact", i);
			PMSrc_Check(name, pmove.onground, 1, 0);
			pmove.cmd.buttons = BUTTON_JUMP;
			if (i == 5)
			{
				pmove.jump_held = true;
				pmove.oldbuttons = BUTTON_JUMP;
			}
			PMSrc_BankGravityBegin(i >= 2);
			if (i == 2)
			{
				PMSrc_Check("P1139 ground default admitted", PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
				PMSrc_Check("P1139 ground default first clamp", normal[2], -3500, 0);
				movevars.normalizejump = 1;
				PMSrc_Check("P1139 normalized jump excluded", PMSrc_BankGravityGroundStartDefault(normal), 0, 0);
				movevars.normalizejump = 0;
				movevars.jumpaddrise = 1;
				PMSrc_Check("P1305 ignored stock rise admitted", PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
				movevars.jumpaddrise = 0;
				// Source ignores the generic KTeams blend; finite context is enough.
				movevars.ktjump = 1;
				PMSrc_Check("bank gravity ignored KT setting admitted", PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
				{
					const float finitekt[] = {-.5f, .25f, 2, 3500};
					int k;
					for (k = 0; k < 4; ++k)
					{
						movevars.ktjump = finitekt[k];
						Q_snprintfz(name, sizeof(name), "bank gravity ignored finite KT %i admitted", k);
						PMSrc_Check(name, PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
					}
				}
				movevars.ktjump = NAN;
				PMSrc_Check("bank gravity NaN KT refused", PMSrc_BankGravityGroundStartDefault(normal), 0, 0);
				movevars.ktjump = INFINITY;
				PMSrc_Check("bank gravity infinite KT refused", PMSrc_BankGravityGroundStartDefault(normal), 0, 0);
				movevars.ktjump = -INFINITY;
				PMSrc_Check("bank gravity negative infinite KT refused", PMSrc_BankGravityGroundStartDefault(normal), 0, 0);
				movevars.ktjump = 0;
				movevars.stamina = 1;
				pmove.stamina = 40;
				PMSrc_Check("P1139 finite fatigued stamina jump admitted", PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
				pmove.stamina = 0;
				movevars.stamina = 0;
				movevars.jumpzoffset = 1;
				PMSrc_Check("P1305 ignored stock offset admitted", PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
				movevars.jumpzoffset = 0;
				pmove.ducked = true;
				PMSrc_Check("P1306 stock ducked jump admitted", PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
				pmove.ducked = false;
				pmove.ducking = true;
				PMSrc_Check("P1306 stock ducking jump admitted", PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
				pmove.ducking = false;
				pmove.basevelocity[2] = INFINITY;
				PMSrc_Check("P1139 nonfinite ground carrier excluded", PMSrc_BankGravityGroundStartDefault(normal), 0, 0);
				pmove.basevelocity[2] = 0;
				pmove.cmd.buttons = 0;
				PMSrc_Check("P1139 missing jump excluded", PMSrc_BankGravityGroundStartDefault(normal), 0, 0);
				pmove.cmd.buttons = BUTTON_JUMP;
				movevars.entgravity = INFINITY;
				PMSrc_Check("P1139 nonfinite ground property excluded", PMSrc_BankGravityGroundStartDefault(normal), 0, 0);
				movevars.entgravity = 1.5f;
				movevars.jumpvelocity = NAN;
				PMSrc_Check("P1139 nonfinite impulse excluded", PMSrc_BankGravityGroundStartDefault(normal), 0, 0);
				movevars.jumpvelocity = 16000;
				movevars.gravity = INFINITY;
				PMSrc_Check("P1139 nonfinite world gravity excluded", PMSrc_BankGravityGroundStartDefault(normal), 0, 0);
				movevars.gravity = 1048576;
				movevars.maxvelocity = INFINITY;
				PMSrc_Check("P1139 nonfinite maximum excluded", PMSrc_BankGravityGroundStartDefault(normal), 0, 0);
				movevars.maxvelocity = 3500;
				movevars.gravity = 800;
				movevars.jumpvelocity = 0;
				VectorClear(normal);
				PMSrc_Check("P1139 zero impulse default acts", PMSrc_BankGravityJumpDefault(normal), 1, 0);
				PMSrc_Check("P1139 zero impulse stock fallback", normal[2], 268.3281572999747f - 6.25f, 0);
				movevars.jumpvelocity = -1;
				VectorClear(normal);
				PMSrc_Check("P1139 negative impulse default acts", PMSrc_BankGravityJumpDefault(normal), 1, 0);
				PMSrc_Check("P1139 negative impulse stock fallback", normal[2], 268.3281572999747f - 6.25f, 0);
				movevars.gravity = 1048576;
				movevars.jumpvelocity = 16000;
			}
			PMSrc_FullWalkMove();
			Q_snprintfz(name, sizeof(name), "P1139 groundjump %i jump phase acted", i);
			PMSrc_Check(name, i == 5 ? pmove.onground :
				(pmove.jump_held && (pmove.oldbuttons & BUTTON_JUMP) && !pmove.onground), 1, 0);
			Q_snprintfz(name, sizeof(name), "P1139 groundjump %i accepted rise", i);
			PMSrc_Check(name, pmove.origin[2], i == 5 ? 128 :
				((i == 0 || i == 4) ? 182.6875f : 131.3125f), 0);
			Q_snprintfz(name, sizeof(name), "P1139 groundjump %i accepted tail", i);
			PMSrc_Check(name, pmove.velocity[2], i == 5 ? 0 : -3500, 0);
			if (i == 1)
			{
				VectorCopy(pmove.origin, unobserved_origin);
				VectorCopy(pmove.velocity, unobserved_velocity);
			}
			if (i == 2 || i == 3)
			{
				PMSrc_Check("P1139 groundjump observer preserves origin", VectorCompare(pmove.origin, unobserved_origin), 1, 0);
				PMSrc_Check("P1139 groundjump observer preserves velocity", VectorCompare(pmove.velocity, unobserved_velocity), 1, 0);
			}
			Q_snprintfz(name, sizeof(name), "P1139 groundjump %i accepted use", i);
			PMSrc_Check(name, PMSrc_BankGravityEnd(), i == 2, 0);
		}
		movevars.normalizejump = 1;
		movevars.jumpvelocity = 14000;
		for (i = 0; i < 6; ++i)
		{
			memset(&pmove, 0, sizeof(pmove));
			pmove.pm_type = PM_NORMAL;
			pmove.skipent = -1;
			VectorCopy(mins, pmove.player_mins);
			VectorCopy(maxs, pmove.player_maxs);
			VectorSet(pmove.origin, 0, 0, 128);
			pmove.surfacefriction = 1;
			pmove.numphysent = 1;
			pmove.physents[0].info = 1;
			pmove.physents[0].scale = 1;
			VectorSet(pmove.physents[0].mins, -256, -256, -16);
			VectorSet(pmove.physents[0].maxs, 256, 256, 0);
			pmove.physents[0].origin[2] = 128;
			if (i == 3)
			{
				pmove.numphysent = 2;
				pmove.physents[1].info = 2;
				pmove.physents[1].scale = 1;
				VectorSet(pmove.physents[1].mins, -256, -256, 0);
				VectorSet(pmove.physents[1].maxs, 256, 256, 16);
				pmove.physents[1].origin[2] = 240;
			}
			movevars.entgravity = (i == 0 || i == 4) ? 1 : 1.5f;
			PMSrc_CategorizePosition();
			Q_snprintfz(name, sizeof(name), "P1141 normalized %i actual contact", i);
			PMSrc_Check(name, pmove.onground, 1, 0);
			pmove.cmd.buttons = BUTTON_JUMP;
			if (i == 5)
			{
				pmove.jump_held = true;
				pmove.oldbuttons = BUTTON_JUMP;
			}
			PMSrc_BankGravityBegin(i >= 2);
			if (i == 2)
			{
				PMSrc_Check("P1141 normalized ground admitted", PMSrc_BankGravityGroundStartNormalized(normal), 1, 0);
				PMSrc_Check("P1141 normalized neutral first clamp", normal[2], -3500, 0);
				movevars.normalizejump = 0;
				PMSrc_Check("P1141 stock mode excluded", PMSrc_BankGravityGroundStartNormalized(normal), 0, 0);
				movevars.normalizejump = NAN;
				PMSrc_Check("P1141 nonfinite mode excluded", PMSrc_BankGravityGroundStartNormalized(normal), 0, 0);
				movevars.normalizejump = INFINITY;
				PMSrc_Check("P1141 infinite mode excluded", PMSrc_BankGravityGroundStartNormalized(normal), 0, 0);
				movevars.normalizejump = -1;
				PMSrc_Check("P1141 finite boolean mode admitted", PMSrc_BankGravityGroundStartNormalized(normal), 1, 0);
				movevars.normalizejump = 1;
				movevars.gravity = 800;
				movevars.jumpvelocity = 0;
				VectorSet(normal, 0, 0, -6.25f);
				PMSrc_Check("P1141 zero impulse counter acts", PMSrc_BankGravityJumpDefault(normal), 1, 0);
				PMSrc_Check("P1141 zero impulse stock fallback", normal[2], 262.0781572999747f, 0);
				movevars.jumpvelocity = -1;
				VectorSet(normal, 0, 0, -6.25f);
				PMSrc_Check("P1141 negative impulse counter acts", PMSrc_BankGravityJumpDefault(normal), 1, 0);
				PMSrc_Check("P1141 negative impulse stock fallback", normal[2], 262.0781572999747f, 0);
				movevars.jumpvelocity = 268.3281572999747f;
				VectorSet(normal, 0, 0, -3);
				PMSrc_Check("P1141 positive inbound counter acts", PMSrc_BankGravityJumpDefault(normal), 1, 0);
				PMSrc_Check("P1141 positive inbound undo", normal[2], 262.0781572999747f, 0);
				VectorSet(normal, 0, 0, -7.25f);
				PMSrc_Check("P1141 negative inbound counter acts", PMSrc_BankGravityJumpDefault(normal), 1, 0);
				PMSrc_Check("P1141 negative inbound retained", normal[2], 261.0781572999747f, 0);
				movevars.gravity = 1048576;
				movevars.jumpvelocity = 14000;
			}
			PMSrc_FullWalkMove();
			Q_snprintfz(name, sizeof(name), "P1141 normalized %i jump phase acted", i);
			PMSrc_Check(name, i == 5 ? pmove.onground :
				(pmove.jump_held && (pmove.oldbuttons & BUTTON_JUMP) && !pmove.onground), 1, 0);
			Q_snprintfz(name, sizeof(name), "P1141 normalized %i accepted rise", i);
			PMSrc_Check(name, pmove.origin[2], i == 5 ? 128 :
				((i == 0 || i == 4) ? 182.6875f : 154.75f), 0);
			Q_snprintfz(name, sizeof(name), "P1141 normalized %i accepted tail", i);
			PMSrc_Check(name, pmove.velocity[2], i == 5 ? 0 : -3500, 0);
			if (i == 1)
			{
				VectorCopy(pmove.origin, unobserved_origin);
				VectorCopy(pmove.velocity, unobserved_velocity);
			}
			if (i == 2 || i == 3)
			{
				PMSrc_Check("P1141 normalized observer preserves origin", VectorCompare(pmove.origin, unobserved_origin), 1, 0);
				PMSrc_Check("P1141 normalized observer preserves velocity", VectorCompare(pmove.velocity, unobserved_velocity), 1, 0);
			}
			Q_snprintfz(name, sizeof(name), "P1141 normalized %i accepted use", i);
			PMSrc_Check(name, PMSrc_BankGravityEnd(), i == 2, 0);
		}
		/* P1143: actual normalized additive-rise takeoff, not a shadow-only call. */
		movevars.normalizejump = movevars.jumpaddrise = 1;
		movevars.ktjump = movevars.stamina = movevars.jumpzoffset = movevars.autobunny = 0;
		movevars.jumpvelocity = 1000;
		for (i = 0; i < 6; ++i)
		{
			memset(&pmove, 0, sizeof(pmove));
			pmove.pm_type = PM_NORMAL;
			pmove.skipent = -1;
			VectorCopy(mins, pmove.player_mins);
			VectorCopy(maxs, pmove.player_maxs);
			VectorSet(pmove.origin, 0, 0, 128);
			pmove.surfacefriction = 1;
			pmove.numphysent = 1;
			pmove.physents[0].info = 1;
			pmove.physents[0].scale = 1;
			VectorSet(pmove.physents[0].mins, -256, -256, -16);
			VectorSet(pmove.physents[0].maxs, 256, 256, 0);
			pmove.physents[0].origin[2] = 128;
			if (i == 3)
			{
				pmove.numphysent = 2;
				pmove.physents[1].info = 2;
				pmove.physents[1].scale = 1;
				VectorSet(pmove.physents[1].mins, -256, -256, 0);
				VectorSet(pmove.physents[1].maxs, 256, 256, 16);
				pmove.physents[1].origin[2] = 240;
			}
			movevars.entgravity = (i == 0 || i == 4) ? 1 : 1.5f;
			PMSrc_CategorizePosition();
			Q_snprintfz(name, sizeof(name), "P1143 additive rise %i actual contact", i);
			PMSrc_Check(name, pmove.onground, 1, 0);
			pmove.basevelocity[2] = 768000;
			pmove.cmd.buttons = BUTTON_JUMP;
			if (i == 5)
			{
				pmove.jump_held = true;
				pmove.oldbuttons = BUTTON_JUMP;
			}
			PMSrc_BankGravityBegin(i >= 2);
			if (i == 2)
			{
				VectorClear(normal);
				PMSrc_Check("P1143 additive rise ground admitted", PMSrc_BankGravityGroundStartNormalized(normal), 1, 0);
				PMSrc_Check("P1143 additive rise neutral first clamp", normal[2], 3500, 0);
				movevars.jumpaddrise = -1;
				PMSrc_Check("P1143 negative finite rise admitted", PMSrc_BankGravityGroundStartNormalized(normal), 1, 0);
				movevars.jumpaddrise = .5f;
				PMSrc_Check("P1143 fractional finite rise admitted", PMSrc_BankGravityGroundStartNormalized(normal), 1, 0);
				movevars.jumpaddrise = NAN;
				PMSrc_Check("P1143 nonfinite rise excluded", PMSrc_BankGravityGroundStartNormalized(normal), 0, 0);
				movevars.jumpaddrise = INFINITY;
				PMSrc_Check("P1143 infinite rise excluded", PMSrc_BankGravityGroundStartNormalized(normal), 0, 0);
				movevars.jumpaddrise = 1;
				movevars.normalizejump = 0;
				PMSrc_Check("P1143 stock normalized entry excluded", PMSrc_BankGravityGroundStartNormalized(normal), 0, 0);
				PMSrc_Check("P1305 stock ignored rise entry admitted", PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
				movevars.normalizejump = 1;
				movevars.gravity = 800;
				movevars.jumpvelocity = 268.3281572999747f;
				VectorSet(normal, 0, 0, 3);
				PMSrc_Check("P1143 positive inbound counter acts", PMSrc_BankGravityJumpDefault(normal), 1, 0);
				PMSrc_Check("P1143 positive inbound retained", normal[2], 271.3281572999747f, 0);
				VectorSet(normal, 0, 0, -7.25f);
				PMSrc_Check("P1143 negative inbound counter acts", PMSrc_BankGravityJumpDefault(normal), 1, 0);
				PMSrc_Check("P1143 negative inbound retained", normal[2], 261.0781572999747f, 0);
				movevars.jumpvelocity = 0;
				VectorSet(normal, 0, 0, -6.25f);
				PMSrc_Check("P1143 zero impulse counter acts", PMSrc_BankGravityJumpDefault(normal), 1, 0);
				PMSrc_Check("P1143 zero impulse stock fallback", normal[2], 262.0781572999747f, 0);
				movevars.jumpvelocity = -1;
				VectorSet(normal, 0, 0, -6.25f);
				PMSrc_Check("P1143 negative impulse counter acts", PMSrc_BankGravityJumpDefault(normal), 1, 0);
				PMSrc_Check("P1143 negative impulse stock fallback", normal[2], 262.0781572999747f, 0);
				movevars.gravity = 1048576;
				movevars.jumpvelocity = 1000;
				VectorSet(normal, 0, 0, 3500);
				PMSrc_Check("P1143 high rise counter acts", PMSrc_BankGravityJumpDefault(normal), 1, 0);
				PMSrc_Check("P1143 high rise neutral second clamp", normal[2], 3500, 0);
			}
			PMSrc_FullWalkMove();
			Q_snprintfz(name, sizeof(name), "P1143 additive rise %i jump phase acted", i);
			PMSrc_Check(name, i == 5 ? pmove.onground :
				(pmove.jump_held && (pmove.oldbuttons & BUTTON_JUMP) && !pmove.onground), 1, 0);
			Q_snprintfz(name, sizeof(name), "P1143 additive rise %i accepted rise", i);
			PMSrc_Check(name, pmove.origin[2], i == 5 ? 128 :
				((i == 0 || i == 4) ? 182.6875f : 139.125f), 0);
			Q_snprintfz(name, sizeof(name), "P1143 additive rise %i accepted tail", i);
			PMSrc_Check(name, pmove.velocity[2], i == 5 ? 0 : -3500, 0);
			Q_snprintfz(name, sizeof(name), "P1143 additive rise %i carrier consumed", i);
			PMSrc_Check(name, pmove.basevelocity[2], 0, 0);
			if (i == 1)
			{
				VectorCopy(pmove.origin, unobserved_origin);
				VectorCopy(pmove.velocity, unobserved_velocity);
			}
			if (i == 2 || i == 3)
			{
				PMSrc_Check("P1143 additive rise observer preserves origin", VectorCompare(pmove.origin, unobserved_origin), 1, 0);
				PMSrc_Check("P1143 additive rise observer preserves velocity", VectorCompare(pmove.velocity, unobserved_velocity), 1, 0);
			}
			Q_snprintfz(name, sizeof(name), "P1143 additive rise %i accepted use", i);
			PMSrc_Check(name, PMSrc_BankGravityEnd(), i == 2, 0);
		}
		/* P1145: normalized duck postures with their real hull and blocked alternative. */
		{
			int mode, posture;
			float height;
			movevars.normalizejump = 1;
			movevars.standheight = 62;
			movevars.duckheight = 45;
			for (mode = 0; mode < 2; ++mode)
			for (posture = 0; posture < 2; ++posture)
			{
				movevars.jumpaddrise = mode;
				movevars.jumpvelocity = mode ? 1000 : 14000;
				height = posture ? PMSrc_StandHeight() : PMSrc_DuckHeight();
				for (i = 0; i < 6; ++i)
				{
					memset(&pmove, 0, sizeof(pmove));
					pmove.pm_type = PM_NORMAL;
					pmove.skipent = -1;
					pmove.ducked = !posture;
					pmove.ducking = !!posture;
					VectorSet(pmove.player_mins, -16, -16, 0);
					VectorSet(pmove.player_maxs, 16, 16, height);
					VectorSet(pmove.origin, 0, 0, 128);
					pmove.surfacefriction = 1;
					pmove.basevelocity[2] = mode ? 768000 : 0;
					pmove.numphysent = 1;
					pmove.physents[0].info = 1;
					pmove.physents[0].scale = 1;
					VectorSet(pmove.physents[0].mins, -256, -256, -16);
					VectorSet(pmove.physents[0].maxs, 256, 256, 0);
					pmove.physents[0].origin[2] = 128;
					if (i == 3)
					{
						pmove.numphysent = 2;
						pmove.physents[1].info = 2;
						pmove.physents[1].scale = 1;
						VectorSet(pmove.physents[1].mins, -256, -256, 0);
						VectorSet(pmove.physents[1].maxs, 256, 256, 16);
						pmove.physents[1].origin[2] = 176 + height;
					}
					movevars.entgravity = (i == 0 || i == 4) ? 1 : 1.5f;
					PMSrc_CategorizePosition();
					Q_snprintfz(name, sizeof(name), "P1145 normalized duck %i/%i/%i actual contact", mode, posture, i);
					PMSrc_Check(name, pmove.onground, 1, 0);
					if (i == 0)
					{
						Q_snprintfz(name, sizeof(name), "P1145 normalized duck %i/%i actual hull", mode, posture);
						PMSrc_Check(name, pmove.player_maxs[2] - pmove.player_mins[2], posture ? 62 : 45, 0);
					}
					pmove.cmd.buttons = BUTTON_JUMP | BUTTON_DUCK;
					if (i == 5)
					{
						pmove.jump_held = true;
						pmove.oldbuttons = BUTTON_JUMP | BUTTON_DUCK;
					}
					PMSrc_BankGravityBegin(i >= 2);
					if (i == 2)
					{
						Q_snprintfz(name, sizeof(name), "P1145 normalized duck %i/%i normalized admitted", mode, posture);
						PMSrc_Check(name, PMSrc_BankGravityGroundStartNormalized(normal), 1, 0);
					}
					PMSrc_FullWalkMove();
					Q_snprintfz(name, sizeof(name), "P1145 normalized duck %i/%i/%i jump phase acted", mode, posture, i);
					PMSrc_Check(name, i == 5 ? pmove.onground :
						(pmove.jump_held && (pmove.oldbuttons & BUTTON_JUMP) && !pmove.onground), 1, 0);
					Q_snprintfz(name, sizeof(name), "P1145 normalized duck %i/%i/%i accepted rise", mode, posture, i);
					PMSrc_Check(name, pmove.origin[2], i == 5 ? 128 :
						((i == 0 || i == 4) ? 182.6875f : (mode ? 139.125f : 154.75f)), 0);
					Q_snprintfz(name, sizeof(name), "P1145 normalized duck %i/%i/%i accepted tail", mode, posture, i);
					PMSrc_Check(name, pmove.velocity[2], i == 5 ? 0 : -3500, 0);
					if (i == 1)
					{
						VectorCopy(pmove.origin, unobserved_origin);
						VectorCopy(pmove.velocity, unobserved_velocity);
					}
					if (i == 2 || i == 3)
					{
						Q_snprintfz(name, sizeof(name), "P1145 normalized duck %i/%i/%i observer preserves origin", mode, posture, i);
						PMSrc_Check(name, VectorCompare(pmove.origin, unobserved_origin), 1, 0);
						Q_snprintfz(name, sizeof(name), "P1145 normalized duck %i/%i/%i observer preserves velocity", mode, posture, i);
						PMSrc_Check(name, VectorCompare(pmove.velocity, unobserved_velocity), 1, 0);
					}
					Q_snprintfz(name, sizeof(name), "P1145 normalized duck %i/%i/%i accepted use", mode, posture, i);
					PMSrc_Check(name, PMSrc_BankGravityEnd(), i == 2, 0);
				}
			}
		}
		/* P1148: with pm_stamina on, the jump of a rested player is modelled at its full speed (normalized jumps). */
		{
			int mode, posture;
			float height;
			movevars.normalizejump = movevars.stamina = 1;
			movevars.staminarecovery = 19;
			movevars.staminajumpcost = 25;
			movevars.standheight = 62;
			movevars.duckheight = 45;
			for (mode = 0; mode < 2; ++mode)
			for (posture = 0; posture < 3; ++posture)
			{
				movevars.jumpaddrise = mode;
				movevars.jumpvelocity = mode ? 1000 : 14000;
				height = posture == 1 ? PMSrc_DuckHeight() : PMSrc_StandHeight();
				for (i = 0; i < 6; ++i)
				{
					memset(&pmove, 0, sizeof(pmove));
					pmove.pm_type = PM_NORMAL;
					pmove.skipent = -1;
					pmove.ducked = posture == 1;
					pmove.ducking = posture == 2;
					VectorSet(pmove.player_mins, -16, -16, 0);
					VectorSet(pmove.player_maxs, 16, 16, height);
					VectorSet(pmove.origin, 0, 0, 128);
					pmove.surfacefriction = 1;
					pmove.basevelocity[2] = mode ? 768000 : 0;
					pmove.numphysent = 1;
					pmove.physents[0].info = 1;
					pmove.physents[0].scale = 1;
					VectorSet(pmove.physents[0].mins, -256, -256, -16);
					VectorSet(pmove.physents[0].maxs, 256, 256, 0);
					pmove.physents[0].origin[2] = 128;
					if (i == 3)
					{
						pmove.numphysent = 2;
						pmove.physents[1].info = 2;
						pmove.physents[1].scale = 1;
						VectorSet(pmove.physents[1].mins, -256, -256, 0);
						VectorSet(pmove.physents[1].maxs, 256, 256, 16);
						pmove.physents[1].origin[2] = 176 + height;
					}
					movevars.entgravity = (i == 0 || i == 4) ? 1 : 1.5f;
					PMSrc_CategorizePosition();
					Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i/%i actual contact", mode, posture, i);
					PMSrc_Check(name, pmove.onground, 1, 0);
					Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i/%i rested before the jump", mode, posture, i);
					PMSrc_Check(name, PMSrc_TestStrength(), 1, 0);
					if (i == 0)
					{
						Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i actual hull", mode, posture);
						PMSrc_Check(name, pmove.player_maxs[2] - pmove.player_mins[2], posture == 1 ? 45 : 62, 0);
					}
					pmove.cmd.buttons = BUTTON_JUMP | (posture ? BUTTON_DUCK : 0);
					if (i == 5)
					{
						pmove.jump_held = true;
						pmove.oldbuttons = pmove.cmd.buttons;
					}
					PMSrc_BankGravityBegin(i >= 2);
					if (i == 2)
					{
						Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i normalized admitted", mode, posture);
						PMSrc_Check(name, PMSrc_BankGravityGroundStartNormalized(normal), 1, 0);
						movevars.normalizejump = movevars.jumpaddrise = 0;
						Q_snprintfz(name, sizeof(name), "P1306 recovered stamina %i/%i stock posture admitted", mode, posture);
						PMSrc_Check(name, PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
						movevars.normalizejump = 1;
						movevars.jumpaddrise = mode;
						pmove.stamina = 40;
						Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i finite fatigue admitted", mode, posture);
						PMSrc_Check(name, PMSrc_BankGravityGroundStartNormalized(normal), 1, 0);
						pmove.stamina = NAN;
						Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i NaN pool excluded", mode, posture);
						PMSrc_Check(name, PMSrc_BankGravityGroundStartNormalized(normal), 0, 0);
						pmove.stamina = 0;
						movevars.stamina = NAN;
						Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i NaN mode excluded", mode, posture);
						PMSrc_Check(name, PMSrc_BankGravityGroundStartNormalized(normal), 0, 0);
						movevars.stamina = 1;
						movevars.staminarecovery = NAN;
						Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i NaN recovery excluded", mode, posture);
						PMSrc_Check(name, PMSrc_BankGravityGroundStartNormalized(normal), 0, 0);
						movevars.staminarecovery = 19;
						movevars.staminajumpcost = NAN;
						Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i NaN cost excluded", mode, posture);
						PMSrc_Check(name, PMSrc_BankGravityGroundStartNormalized(normal), 0, 0);
						movevars.staminajumpcost = 25;
					}
					PMSrc_FullWalkMove();
					Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i/%i jump phase acted", mode, posture, i);
					PMSrc_Check(name, i == 5 ? pmove.onground :
						(pmove.jump_held && (pmove.oldbuttons & BUTTON_JUMP) && !pmove.onground), 1, 0);
					Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i/%i the jump tires", mode, posture, i);
					PMSrc_Check(name, pmove.stamina > 0, i != 5, 0);
					Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i/%i the next jump is weaker", mode, posture, i);
					PMSrc_Check(name, PMSrc_TestStrength() < 1, i != 5, 0);
					Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i/%i accepted rise", mode, posture, i);
					PMSrc_Check(name, pmove.origin[2], i == 5 ? 128 :
						((i == 0 || i == 4) ? 182.6875f : (mode ? 139.125f : 154.75f)), 0);
					Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i/%i accepted tail", mode, posture, i);
					PMSrc_Check(name, pmove.velocity[2], i == 5 ? 0 : -3500, 0);
					if (i == 1)
					{
						VectorCopy(pmove.origin, unobserved_origin);
						VectorCopy(pmove.velocity, unobserved_velocity);
					}
					if (i == 2 || i == 3)
					{
						Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i/%i observer preserves origin", mode, posture, i);
						PMSrc_Check(name, VectorCompare(pmove.origin, unobserved_origin), 1, 0);
						Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i/%i observer preserves velocity", mode, posture, i);
						PMSrc_Check(name, VectorCompare(pmove.velocity, unobserved_velocity), 1, 0);
					}
					Q_snprintfz(name, sizeof(name), "P1148 recovered stamina %i/%i/%i accepted use", mode, posture, i);
					PMSrc_Check(name, PMSrc_BankGravityEnd(), i == 2, 0);
				}
			}
		}
		/* P1152: the same for the stock jump; the second case has a negative mode and pool, and a cost of 0 that does not tire. */
		{
			int poolcase, bad;
			float saved_bad;
			float *finite_values[] = {&pmove.stamina, &movevars.stamina,
				&movevars.staminarecovery, &movevars.staminajumpcost};
			movevars.normalizejump = movevars.jumpaddrise = 0;
			movevars.jumpvelocity = 16000;
			movevars.standheight = 62;
			movevars.duckheight = 45;
			for (poolcase = 0; poolcase < 2; ++poolcase)
			{
				movevars.stamina = poolcase ? -1 : 1;
				movevars.staminarecovery = poolcase ? 0 : 19;
				movevars.staminajumpcost = poolcase ? 0 : 25;
				for (i = 0; i < 6; ++i)
				{
					memset(&pmove, 0, sizeof(pmove));
					pmove.pm_type = PM_NORMAL;
					pmove.skipent = -1;
					pmove.stamina = poolcase ? -64 : 0;
					VectorSet(pmove.player_mins, -16, -16, 0);
					VectorSet(pmove.player_maxs, 16, 16, PMSrc_StandHeight());
					VectorSet(pmove.origin, 0, 0, 128);
					pmove.surfacefriction = 1;
					pmove.numphysent = 1;
					pmove.physents[0].info = 1;
					pmove.physents[0].scale = 1;
					VectorSet(pmove.physents[0].mins, -256, -256, -16);
					VectorSet(pmove.physents[0].maxs, 256, 256, 0);
					pmove.physents[0].origin[2] = 128;
					if (i == 3)
					{
						pmove.numphysent = 2;
						pmove.physents[1].info = 2;
						pmove.physents[1].scale = 1;
						VectorSet(pmove.physents[1].mins, -256, -256, 0);
						VectorSet(pmove.physents[1].maxs, 256, 256, 16);
						pmove.physents[1].origin[2] = 238;
					}
					movevars.entgravity = (i == 0 || i == 4) ? 1 : 1.5f;
					PMSrc_CategorizePosition();
					Q_snprintfz(name, sizeof(name), "P1152 stock stamina %i/%i actual contact", poolcase, i);
					PMSrc_Check(name, pmove.onground, 1, 0);
					Q_snprintfz(name, sizeof(name), "P1152 stock stamina %i/%i rested before the jump", poolcase, i);
					PMSrc_Check(name, PMSrc_TestStrength(), 1, 0);
					pmove.cmd.buttons = BUTTON_JUMP;
					if (i == 5)
					{
						pmove.jump_held = true;
						pmove.oldbuttons = BUTTON_JUMP;
					}
					PMSrc_BankGravityBegin(i >= 2);
					if (i == 2)
					{
						Q_snprintfz(name, sizeof(name), "P1152 stock stamina %i admitted", poolcase);
						PMSrc_Check(name, PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
						pmove.stamina = 40;
						Q_snprintfz(name, sizeof(name), "P1152 stock stamina %i finite fatigue admitted", poolcase);
						PMSrc_Check(name, PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
						pmove.stamina = poolcase ? -64 : 0;
						for (bad = 0; bad < 8; ++bad)
						{
							saved_bad = *finite_values[bad / 2];
							*finite_values[bad / 2] = (bad & 1) ? NAN : INFINITY;
							Q_snprintfz(name, sizeof(name), "P1152 stock stamina %i nonfinite %i excluded", poolcase, bad);
							PMSrc_Check(name, PMSrc_BankGravityGroundStartDefault(normal), 0, 0);
							*finite_values[bad / 2] = saved_bad;
						}
						pmove.ducked = true;
						Q_snprintfz(name, sizeof(name), "P1306 stock stamina %i ducked admitted", poolcase);
						PMSrc_Check(name, PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
						pmove.ducked = false;
						pmove.ducking = true;
						Q_snprintfz(name, sizeof(name), "P1306 stock stamina %i ducking admitted", poolcase);
						PMSrc_Check(name, PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
						pmove.ducking = false;
					}
					PMSrc_FullWalkMove();
					Q_snprintfz(name, sizeof(name), "P1152 stock stamina %i/%i jump phase acted", poolcase, i);
					PMSrc_Check(name, i == 5 ? pmove.onground :
						(pmove.jump_held && (pmove.oldbuttons & BUTTON_JUMP) && !pmove.onground), 1, 0);
					Q_snprintfz(name, sizeof(name), "P1152 stock stamina %i/%i the jump tires", poolcase, i);
					PMSrc_Check(name, pmove.stamina > 0, i != 5 && !poolcase, 0);
					Q_snprintfz(name, sizeof(name), "P1152 stock stamina %i/%i the next jump is weaker", poolcase, i);
					PMSrc_Check(name, PMSrc_TestStrength() < 1, i != 5 && !poolcase, 0);
					Q_snprintfz(name, sizeof(name), "P1152 stock stamina %i/%i accepted rise", poolcase, i);
					PMSrc_Check(name, pmove.origin[2], i == 5 ? 128 :
						((i == 0 || i == 4) ? 182.6875f : 131.3125f), 0);
					Q_snprintfz(name, sizeof(name), "P1152 stock stamina %i/%i accepted tail", poolcase, i);
					PMSrc_Check(name, pmove.velocity[2], i == 5 ? 0 : -3500, 0);
					if (i == 1)
					{
						VectorCopy(pmove.origin, unobserved_origin);
						VectorCopy(pmove.velocity, unobserved_velocity);
					}
					if (i == 2 || i == 3)
					{
						Q_snprintfz(name, sizeof(name), "P1152 stock stamina %i/%i preserves origin", poolcase, i);
						PMSrc_Check(name, VectorCompare(pmove.origin, unobserved_origin), 1, 0);
						Q_snprintfz(name, sizeof(name), "P1152 stock stamina %i/%i preserves velocity", poolcase, i);
						PMSrc_Check(name, VectorCompare(pmove.velocity, unobserved_velocity), 1, 0);
					}
					Q_snprintfz(name, sizeof(name), "P1152 stock stamina %i/%i accepted use", poolcase, i);
					PMSrc_Check(name, PMSrc_BankGravityEnd(), i == 2, 0);
				}
			}
		}
		/* P1158: a tired jump is modelled with the pool from before it. */
		{
			int mode, pool_case, model_case, posture, arm;
			float strength, height, expected_z;
			unsigned char oraclevars[sizeof(movevars)];
			void *oraclebody = BZ_Malloc(sizeof(pmove));
			vec3_t expected, unobserved_origin, unobserved_velocity;
			qboolean jumped;
			for (model_case = 0; model_case < 6; ++model_case)
			{
				mode = model_case / 3;
				pool_case = model_case % 3;
				memset(&pmove, 0, sizeof(pmove));
				pmove.pm_type = PM_NORMAL;
				pmove.skipent = -1;
				VectorSet(pmove.player_mins, -16, -16, 0);
				VectorSet(pmove.player_maxs, 16, 16, 62);
				VectorSet(pmove.origin, 0, 0, 128);
				pmove.surfacefriction = 1;
				pmove.numphysent = 1;
				pmove.physents[0].info = 1;
				pmove.physents[0].scale = 1;
				VectorSet(pmove.physents[0].mins, -256, -256, -16);
				VectorSet(pmove.physents[0].maxs, 256, 256, 0);
				pmove.physents[0].origin[2] = 128;
				movevars.gravity = 800;
				movevars.entgravity = 1.5f;
				movevars.maxvelocity = 3500;
				movevars.normalizejump = mode;
				movevars.jumpaddrise = movevars.jumpzoffset = movevars.ktjump = 0;
				movevars.jumpvelocity = 268.3281572999747f;
				movevars.stamina = pool_case == 2 ? -1 : 1;
				movevars.staminarecovery = pool_case == 0 ? 20 : (pool_case == 1 ? 40 : 0);
				movevars.staminajumpcost = pool_case == 0 ? 25 : (pool_case == 1 ? 50 : 0);
				pmove.stamina = pool_case == 0 ? 2500 : (pool_case == 1 ? 625 : 100000);
				strength = pool_case == 0 ? .5f : (pool_case == 1 ? .75f : 0);
				pms_frametime = .015625f;
				PMSrc_CategorizePosition();
				Q_snprintfz(name, sizeof(name), "P1158 model %i/%i actual contact", mode, pool_case);
				PMSrc_Check(name, pmove.onground, 1, 0);
				pmove.cmd.buttons = BUTTON_JUMP;
				PMSrc_BankGravityBegin(true);
				Q_snprintfz(name, sizeof(name), "P1158 model %i/%i strength before the jump", mode, pool_case);
				PMSrc_Check(name, PMSrc_TestStrength(), strength, 0);
				Q_snprintfz(name, sizeof(name), "P1158 model %i/%i neutral start acts", mode, pool_case);
				PMSrc_Check(name, PMSrc_BankGravityGroundStartCommon(normal), 1, 0);
				memcpy(oraclebody, &pmove, sizeof(pmove));
				memcpy(oraclevars, &movevars, sizeof(movevars));
				VectorCopy(normal, pmove.velocity);
				movevars.entgravity = 1;
				jumped = PMSrc_CheckJumpButton();
				PMSrc_CheckVelocity();
				VectorCopy(pmove.velocity, expected);
				Q_snprintfz(name, sizeof(name), "P1158 model %i/%i native neutral jump acts", mode, pool_case);
				PMSrc_Check(name, jumped && pmove.jump_held && !pmove.onground, 1, 0);
				Q_snprintfz(name, sizeof(name), "P1158 model %i/%i native jump tires, but not for a cost of 0", mode, pool_case);
				PMSrc_Check(name, PMSrc_TestStrength() != strength, pool_case != 2, 0);
				memcpy(&pmove, oraclebody, sizeof(pmove));
				memcpy(&movevars, oraclevars, sizeof(movevars));
				Q_snprintfz(name, sizeof(name), "P1158 model %i/%i default jump acts", mode, pool_case);
				PMSrc_Check(name, PMSrc_BankGravityJumpDefault(normal), 1, 0);
				Q_snprintfz(name, sizeof(name), "P1158 model %i/%i matches the native jump", mode, pool_case);
				PMSrc_Check(name, VectorCompare(normal, expected), 1, 0);
				Q_snprintfz(name, sizeof(name), "P1158 model %i/%i preserves whole body", mode, pool_case);
				PMSrc_Check(name, memcmp(&pmove, oraclebody, sizeof(pmove)) == 0, 1, 0);
				Q_snprintfz(name, sizeof(name), "P1158 model %i/%i preserves all movevars", mode, pool_case);
				PMSrc_Check(name, memcmp(&movevars, oraclevars, sizeof(movevars)) == 0, 1, 0);
				Q_snprintfz(name, sizeof(name), "P1158 model %i/%i speculative model is not use", mode, pool_case);
				PMSrc_Check(name, PMSrc_BankGravityEnd(), 0, 0);
			}
			BZ_Free(oraclebody);
			movevars.gravity = 1048576;
			movevars.stamina = 1;
			movevars.staminarecovery = 20;
			movevars.staminajumpcost = 25;
			movevars.standheight = 62;
			movevars.duckheight = 45;
			for (mode = 0; mode < 3; ++mode)
			for (posture = 0; posture < (mode ? 3 : 1); ++posture)
			{
				movevars.normalizejump = mode != 0;
				movevars.jumpaddrise = mode == 2;
				movevars.jumpvelocity = mode == 0 ? 28500 : (mode == 1 ? 13712 : 1712);
				height = posture == 1 ? PMSrc_DuckHeight() : PMSrc_StandHeight();
				for (arm = 0; arm < 3; ++arm)
				{
					memset(&pmove, 0, sizeof(pmove));
					pmove.pm_type = PM_NORMAL;
					pmove.skipent = -1;
					pmove.ducked = posture == 1;
					pmove.ducking = posture == 2;
					pmove.stamina = 2500;
					VectorSet(pmove.player_mins, -16, -16, 0);
					VectorSet(pmove.player_maxs, 16, 16, height);
					VectorSet(pmove.origin, 0, 0, 128);
					pmove.surfacefriction = 1;
					pmove.basevelocity[2] = mode == 2 ? 768000 : 0;
					pmove.numphysent = 1;
					pmove.physents[0].info = 1;
					pmove.physents[0].scale = 1;
					VectorSet(pmove.physents[0].mins, -256, -256, -16);
					VectorSet(pmove.physents[0].maxs, 256, 256, 0);
					pmove.physents[0].origin[2] = 128;
					movevars.entgravity = arm == 2 ? 1 : 1.5f;
					PMSrc_CategorizePosition();
					Q_snprintfz(name, sizeof(name), "P1158 fatigue %i/%i/%i actual contact", mode, posture, arm);
					PMSrc_Check(name, pmove.onground, 1, 0);
					Q_snprintfz(name, sizeof(name), "P1158 fatigue %i/%i/%i strength before the jump", mode, posture, arm);
					PMSrc_Check(name, PMSrc_TestStrength(), .5f, 0);
					pmove.cmd.buttons = BUTTON_JUMP | (posture ? BUTTON_DUCK : 0);
					PMSrc_BankGravityBegin(arm != 0);
					if (arm == 1)
					{
						Q_snprintfz(name, sizeof(name), "P1158 fatigue %i/%i earlier source admitted", mode, posture);
						PMSrc_Check(name, mode ? PMSrc_BankGravityGroundStartNormalized(normal) :
							PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
					}
					PMSrc_FullWalkMove();
					Q_snprintfz(name, sizeof(name), "P1158 fatigue %i/%i/%i actual jump acts", mode, posture, arm);
					PMSrc_Check(name, pmove.jump_held && (pmove.oldbuttons & BUTTON_JUMP) && !pmove.onground, 1, 0);
					Q_snprintfz(name, sizeof(name), "P1158 fatigue %i/%i/%i strength after the jump", mode, posture, arm);
					PMSrc_Check(name, PMSrc_TestStrength(), .75f, 0);
					expected_z = arm == 2 ? (mode == 0 ? 182.6875f : (mode == 1 ? 171.125f : 168.71875f)) :
						(mode == 0 ? 131.3125f : 139.125f);
					Q_snprintfz(name, sizeof(name), "P1158 fatigue %i/%i/%i accepted origin", mode, posture, arm);
					PMSrc_Check(name, pmove.origin[2], expected_z, 0);
					Q_snprintfz(name, sizeof(name), "P1158 fatigue %i/%i/%i accepted tail", mode, posture, arm);
					PMSrc_Check(name, pmove.velocity[2], -3500, 0);
					VectorSet(normal, 0, 0, (pmove.origin[2] - 128) / pms_frametime);
					Q_snprintfz(name, sizeof(name), "P1158 fatigue %i/%i/%i late-only effect converges", mode, posture, arm);
					PMSrc_Check(name, PMSrc_BankGravityFinishChanged(normal, pmove.velocity, NULL), 0, 0);
					if (arm == 0)
					{
						VectorCopy(pmove.origin, unobserved_origin);
						VectorCopy(pmove.velocity, unobserved_velocity);
					}
					if (arm == 1)
					{
						Q_snprintfz(name, sizeof(name), "P1158 fatigue %i/%i observer preserves origin", mode, posture);
						PMSrc_Check(name, VectorCompare(pmove.origin, unobserved_origin), 1, 0);
						Q_snprintfz(name, sizeof(name), "P1158 fatigue %i/%i observer preserves velocity", mode, posture);
						PMSrc_Check(name, VectorCompare(pmove.velocity, unobserved_velocity), 1, 0);
					}
					Q_snprintfz(name, sizeof(name), "P1158 fatigue %i/%i/%i actual use only", mode, posture, arm);
					PMSrc_Check(name, PMSrc_BankGravityEnd(), arm == 1, 0);
				}
			}
		}
		/* P1299: offset admission stays separate from actual accepted use. */
		memset(&pmove, 0, sizeof(pmove));
		pmove.pm_type = PM_NORMAL;
		pmove.onground = true;
		pmove.cmd.buttons = BUTTON_JUMP;
		movevars.entgravity = 1.5f;
		movevars.gravity = 800;
		movevars.jumpvelocity = 301.993f;
		movevars.maxvelocity = 3500;
		movevars.stamina = movevars.jumpaddrise = 0;
		movevars.ktjump = 0;
		for (i = 0; i < 8; ++i)
		{
			movevars.normalizejump = 1;
			movevars.jumpzoffset = i == 0 ? 0 : i == 1 ? 1.5f : i == 2 ? 5000 :
				i == 3 ? -.125f : i == 4 ? NAN : i == 5 ? INFINITY : i == 6 ? -INFINITY : 1.5f;
			if (i == 7) movevars.normalizejump = 0;
			PMSrc_BankGravityBegin(true);
			Q_snprintfz(name, sizeof(name), "P1305 offset %i normalized admission", i);
			PMSrc_Check(name, PMSrc_BankGravityGroundStartNormalized(normal), i < 4, 0);
			Q_snprintfz(name, sizeof(name), "P1305 offset %i stock admission", i);
			PMSrc_Check(name, PMSrc_BankGravityGroundStartDefault(normal), i == 7, 0);
			Q_snprintfz(name, sizeof(name), "P1299 offset %i admission alone is not use", i);
			PMSrc_Check(name, PMSrc_BankGravityEnd(), 0, 0);
		}
		/* P1305: ignored finite controls do not defeat an otherwise valid model. */
		{
			static const float settings[] = {-5000, -.125f, 0, 1.5f, NAN, INFINITY, -INFINITY};
			int option;
			movevars.normalizejump = 0;
			for (option = 0; option < 2; ++option)
			{
				for (i = 0; i < countof(settings); ++i)
				{
					movevars.jumpaddrise = option ? settings[i] : 0;
					movevars.jumpzoffset = option ? 0 : settings[i];
					PMSrc_BankGravityBegin(true);
					Q_snprintfz(name, sizeof(name), "P1305 stock ignored option %i/%i", option, i);
					PMSrc_Check(name, PMSrc_BankGravityGroundStartDefault(normal), i < 4, 0);
					Q_snprintfz(name, sizeof(name), "P1305 stock option %i/%i is not use", option, i);
					PMSrc_Check(name, PMSrc_BankGravityEnd(), 0, 0);
				}
			}
			movevars.jumpaddrise = movevars.jumpzoffset = 1.5f;
			pmove.ducked = true;
			PMSrc_BankGravityBegin(true);
			PMSrc_Check("P1306 ignored stock duck admitted", PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
			pmove.ducked = false;
			pmove.ducking = true;
			PMSrc_Check("P1306 ignored stock transition admitted", PMSrc_BankGravityGroundStartDefault(normal), 1, 0);
			PMSrc_Check("P1306 posture admission is not use", PMSrc_BankGravityEnd(), 0, 0);
		}
		/* P1306: pin stock assignment separately from both normalized add modes. */
		{
			int mode, posture, fatigue;
			float scaled, wanted;
			movevars.gravity = 800;
			movevars.jumpvelocity = 280;
			movevars.maxvelocity = 3500;
			movevars.staminarecovery = 20;
			pms_frametime = .015625f;
			for (mode = 0; mode < 3; ++mode)
			{
				movevars.normalizejump = mode != 0;
				movevars.jumpaddrise = mode == 2;
				for (posture = 0; posture < 3; ++posture)
				{
					pmove.ducked = posture == 1;
					pmove.ducking = posture == 2;
					for (fatigue = 0; fatigue < 2; ++fatigue)
					{
						movevars.stamina = fatigue;
						pmove.stamina = 2500;
						scaled = fatigue ? .5f : 1;
						wanted = mode == 1 ? 273.75f * scaled :
							(mode == 2 ? 380 * scaled : (posture ? 280 : 380) * scaled - 6.25f);
						VectorSet(normal, 0, 0, 100);
						PMSrc_BankGravityBegin(true);
						Q_snprintfz(name, sizeof(name), "P1306 jump model %i/%i/%i acts", mode, posture, fatigue);
						PMSrc_Check(name, PMSrc_BankGravityJumpDefault(normal), 1, 0);
						Q_snprintfz(name, sizeof(name), "P1306 jump model %i/%i/%i result", mode, posture, fatigue);
						PMSrc_Check(name, normal[2], wanted, 0);
						Q_snprintfz(name, sizeof(name), "P1306 model %i/%i/%i is not use", mode, posture, fatigue);
						PMSrc_Check(name, PMSrc_BankGravityEnd(), 0, 0);
					}
				}
			}
		}
		pms_forwardmove = forwardmove;
		pms_sidemove = sidemove;
	}
	memcpy(&pmove, saved, sizeof(pmove));
	BZ_Free(saved);
	movevars = mv;
	pms_frametime = ft;
	pms_slidetick = slide;
	pms_momslide = momslide;
	pms_anyslide = anyslide;
	pms_haveportals = portals;
	pms_portalcrossed = crossed;
	pms_surfed = surfed;
	pms_bankgravity_observe = observe;
	pms_bankgravity_used = used;
	VectorCopy(savedforward, pms_forward);
	VectorCopy(savedright, pms_right);
	pms_maxspeed = maxspeed;
}

/*
  Patch 3034: tiredness from jumping, whole commands through PMSrc_PlayerMove.

  The speeds are measured in CS:S (de_dust2, gravity 800, friction 4, stopspeed
  75), not taken from this code.  They have nine digits and every tick starts from
  the last one's result, so rounding adds up: they are compared to 0.001.
*/
static void PMSrc_TestTiredBody (float pool, float speed)
{	/* on a flat floor, moving along x, no key held */
	memset (&pmove, 0, sizeof(pmove));
	pmove.pm_type = PM_NORMAL;
	pmove.skipent = -1;
	VectorSet (pmove.player_mins, -16, -16, 0);
	VectorSet (pmove.player_maxs, 16, 16, 62);
	pmove.surfacefriction = 1;
	pmove.stamina = pool;
	pmove.velocity[0] = speed;
	pmove.cmd.msec = 15;
	pmove.numphysent = 1;
	pmove.physents[0].info = 1;
	pmove.physents[0].scale = 1;
	VectorSet (pmove.physents[0].mins, -4096, -4096, -16);
	VectorSet (pmove.physents[0].maxs, 4096, 4096, 0);
}

static qboolean PMSrc_TestTiredSame (const vec3_t origin, const vec3_t velocity)
{
	return !memcmp (origin, pmove.origin, sizeof(vec3_t)) && !memcmp (velocity, pmove.velocity, sizeof(vec3_t));
}

static void PMSrc_TestTired (void)
{
	static const float slide1300[] = {175.156097, 123.204544, 87.003746, 61.68116, 43.2948952,
		29.4882545, 19.0675507, 11.1589622, 5.12054205};
	static const float duck600[] = {207.652771, 173.059448, 144.713165};
	static const float slide600_100hz[] = {220.834061, 195.362854, 173.087769, 153.581116, 136.475586,
		121.455292, 108.248245, 96.6199722, 86.3680725, 77.3176193, 69.3172455, 62.0232201, 55.2822418,
		49.0400047, 43.2477951, 37.8618355, 32.8427429, 28.1550503, 23.7667503, 19.6489315};
	static const float slide600_133hz[] = {207.676605, 173.099625, 144.764114, 121.472343, 102.268288,
		86.386734, 73.2134857, 61.9913025, 52.0239983, 43.1314125};	/* two ticks to a command */
	static const struct
	{
		const char *name;
		float pool, tick;
		int msec, count;
		qboolean ducked;
		const float *speed;
	} slides[] = {
		{"pool 1300", 1300, 0.015f, 15, countof(slide1300), false, slide1300},
		{"pool 600 ducked", 600, 0.015f, 15, countof(duck600), true, duck600},
		{"pool 600 tick 0.01", 600, 0.01f, 10, countof(slide600_100hz), false, slide600_100hz},
		{"pool 600 tick 0.0075", 600, 0.0075f, 15, countof(slide600_133hz), false, slide600_133hz},
	};
	/* upward speed of a take-off before gravity; a duck begins in the same tick */
	static const float jumps[][2] = {{0, 301.993378}, {300, 285.640442}, {700, 262.688934},
		{1000, 245.475311}, {1300, 228.261703}, {1800, 199.572327}};
	static const float bad[] = {0, -19, NAN, INFINITY, -INFINITY};
	static const float pools[] = {0, 300, 600, 700, 1300, 6000};
	playermove_t *held = BZ_Malloc (sizeof(*held));
	pms_state_t heldstate = *pms_ctx;
	movevars_t mv = movevars;
	vec3_t org, vel, model;
	float coast;
	int i, k, mode, posture;

	memcpy (held, &pmove, sizeof(*held));
	pms_bankgravity_observe = false;
	movevars.physicsmode = PHYSMODE_SOURCE;
	movevars.sourceversion = PMSRC_VERSION;
	movevars.ticrate = 0.015f;
	movevars.maxspeed = 250;
	movevars.stepheight = 18;
	movevars.edgefriction = 1;
	movevars.watersinkspeed = 60;
	movevars.autobunny = true;
	movevars.normalizejump = movevars.ktjump = movevars.ladders = movevars.slide = 0;

	for (i = 0; i < countof(slides); i++)
	{
		movevars.ticrate = slides[i].tick;
		PMSrc_TestTiredBody (slides[i].pool, 250);
		pmove.cmd.msec = slides[i].msec;
		pmove.ducked = slides[i].ducked;
		pmove.cmd.buttons = pmove.oldbuttons = slides[i].ducked ? BUTTON_DUCK : 0;
		for (k = 1; k <= slides[i].count; k++)
		{
			PMSrc_PlayerMove (1);
			PMSrc_Check (va("P3034 slide, %s, command %i", slides[i].name, k), pmove.velocity[0], slides[i].speed[k-1], 0.001f);
		}
		PMSrc_Check (va("P3034 slide, %s, pool left", slides[i].name), pmove.stamina, slides[i].pool - slides[i].msec * slides[i].count, 0);
	}
	movevars.ticrate = 0.015f;
	PMSrc_TestTiredBody (6000, 250);
	PMSrc_PlayerMove (1);
	PMSrc_Check ("P3034 slide, pool 6000 stops at once", pmove.velocity[0], 0, 0);

	for (i = 0; i < countof(jumps); i++)
	{
		PMSrc_TestTiredBody (jumps[i][0], 250);
		pmove.cmd.buttons = BUTTON_JUMP | BUTTON_DUCK;
		PMSrc_PlayerMove (1);
		PMSrc_Check (va("P3034 take-off, pool %g, up", jumps[i][0]), pmove.velocity[2], jumps[i][1] - 800*0.015f, 0.001f);
		PMSrc_Check (va("P3034 take-off, pool %g, flat speed", jumps[i][0]), pmove.velocity[0], 250, 0);
		PMSrc_Check (va("P3034 take-off, pool %g, pool after", jumps[i][0]), pmove.stamina, 1315.78943, 0.001f);
	}
	/* Our own rule: CS:S pushes this one down into the floor. */
	PMSrc_TestTiredBody (6000, 0);
	pmove.cmd.buttons = BUTTON_JUMP | BUTTON_DUCK;
	PMSrc_PlayerMove (1);
	PMSrc_Check ("P3034 take-off, pool 6000 stays down", pmove.velocity[2], 0, 0);

	for (i = 0; i < 3; i++)
	{	/* pm_staminalandcost must not matter */
		movevars.staminalandcost = i * 20;
		PMSrc_TestTiredBody (300, 250);
		pmove.origin[2] = 3;
		pmove.velocity[2] = -400;
		PMSrc_PlayerMove (1);
		PMSrc_Check ("P3034 landing, on the ground", pmove.onground, 1, 0);
		PMSrc_Check ("P3034 landing, flat speed", pmove.velocity[0], 250, 0);
		PMSrc_Check ("P3034 landing, pool", pmove.stamina, 285, 0);
	}

	for (i = 0; i < countof(pools) - 1; i++)
	{
		PMSrc_TestTiredBody (pools[i], 100);
		PMSrc_PlayerMove (1);
		coast = pmove.velocity[0];
		PMSrc_TestTiredBody (pools[i], 100);
		pmove.cmd.forwardmove = 400;
		PMSrc_PlayerMove (1);
		PMSrc_Check (va("P3034 pool %g, push of a held key", pools[i]), pmove.velocity[0] - coast, 18.75f, 0.001f);
		PMSrc_Check (va("P3034 pool %g, speed limit", pools[i]), PMSrc_EffectiveMaxSpeed (), 250, 0);
	}
	PMSrc_TestTiredBody (30, 250);
	pmove.cmd.forwardmove = 400;
	PMSrc_PlayerMove (1);
	PMSrc_Check ("P3034 pool 30, top speed with a held key", pmove.velocity[0], 250, 0.001f);

	/* In the air, swimming and on a slide without ground: the same bits with every pool. */
	for (mode = 0; mode < 3; mode++)
	{
		static const char *const names[] = {"air", "swimming", "slide without ground"};
		for (i = 0; i < countof(pools); i++)
		{
			PMSrc_TestTiredBody (pools[i], 250);
			pmove.cmd.sidemove = 400;
			if (mode == 0)
				VectorSet (pmove.origin, 0, 0, 512);
			else if (mode == 2)
				pmove.momslide = PMSLIDE_ACTIVE;
			if (mode != 1)
				PMSrc_PlayerMove (1);
			else
			{	/* no map, so no water to find: swim by hand, slow enough for the key to push, feet on the floor */
				pmove.velocity[0] = 50;
				pmove.onground = true;
				pmove.waterlevel = 3;
				pmove.watertype = FTECONTENTS_WATER;
				pms_sidemove = 400;
				PMSrc_FullWalkMove ();
			}
			if (!i)
			{
				VectorCopy (pmove.origin, org);
				VectorCopy (pmove.velocity, vel);
				PMSrc_Check (va("P3034 %s, the key acts", names[mode]), pmove.velocity[1] != 0, 1, 0);
				if (mode != 1)
					PMSrc_Check (va("P3034 %s, no ground", names[mode]), pmove.onground, 0, 0);
			}
			else
				PMSrc_Check (va("P3034 %s, pool %g changes nothing", names[mode], pools[i]), PMSrc_TestTiredSame (org, vel), 1, 0);
		}
	}

	/* pm_stamina 0: a pool that is left over moves nobody, and still runs out. */
	for (mode = 0; mode < 3; mode++)
	{
		static const char *const names[] = {"slide", "held key", "take-off"};
		for (i = 0; i < 3; i++)
		{	/* rested and on, rested and off, tired and off */
			movevars.stamina = !i;
			PMSrc_TestTiredBody (i == 2 ? 1300 : 0, 250);
			pmove.cmd.sidemove = mode == 1 ? 400 : 0;
			pmove.cmd.buttons = mode == 2 ? BUTTON_JUMP : 0;
			PMSrc_PlayerMove (1);
			if (!i)
			{
				VectorCopy (pmove.origin, org);
				VectorCopy (pmove.velocity, vel);
				continue;
			}
			PMSrc_Check (va("P3034 off, %s, %s: same bits", names[mode], i == 1 ? "rested" : "pool 1300"), PMSrc_TestTiredSame (org, vel), 1, 0);
			PMSrc_Check (va("P3034 off, %s, pool after", names[mode]), pmove.stamina, i == 1 ? 0 : 1285, 0);
		}
	}
	movevars.stamina = 1;

	for (i = 0; i < countof(bad); i++)
	{
		movevars.staminarecovery = bad[i];
		PMSrc_TestTiredBody (900, 250);
		PMSrc_PlayerMove (1);
		PMSrc_Check (va("P3034 recovery %g counts as 19", bad[i]), pmove.velocity[0], 193.693542, 0.001f);
		movevars.staminarecovery = 19;

		movevars.staminajumpcost = bad[i];
		PMSrc_TestTiredBody (300, 250);
		pmove.cmd.buttons = BUTTON_JUMP | BUTTON_DUCK;
		PMSrc_PlayerMove (1);
		PMSrc_Check (va("P3034 cost %g, still tired from before", bad[i]), pmove.velocity[2], 285.640442 - 800*0.015f, 0.001f);
		PMSrc_Check (va("P3034 cost %g, a jump does not tire", bad[i]), pmove.stamina, 285, 0);
		movevars.staminajumpcost = 25;

		PMSrc_TestTiredBody (bad[i], 250);
		PMSrc_PlayerMove (1);
		PMSrc_Check (va("P3034 pool %g is rested", bad[i]), pmove.velocity[0], 235, 0.001f);
	}

	/* The gravity observer's model of a jump against the jump itself. */
	for (mode = 0; mode < 3; mode++)
	for (posture = 0; posture < 3; posture++)
	for (i = 0; i < countof(pools); i++)
	{
		movevars.normalizejump = mode != 0;
		movevars.jumpaddrise = mode == 2;
		PMSrc_TestTiredBody (pools[i], 250);
		pmove.onground = true;
		pmove.ducked = posture == 1;
		pmove.ducking = posture == 2;
		pmove.cmd.buttons = BUTTON_JUMP;
		VectorSet (pmove.velocity, 250, 0, -6);
		VectorCopy (pmove.velocity, model);
		k = PMSrc_BankGravityJumpStaminaDefault () && PMSrc_BankGravityJumpDefault (model);
		PMSrc_Check (va("P3034 observer %i/%i, pool %g: jumps", mode, posture, pools[i]), k && PMSrc_CheckJumpButton (), 1, 0);
		PMSrc_CheckVelocity ();
		PMSrc_Check (va("P3034 observer %i/%i, pool %g: same bits", mode, posture, pools[i]), !memcmp (model, pmove.velocity, sizeof(model)), 1, 0);
	}

	movevars = mv;
	*pms_ctx = heldstate;
	memcpy (&pmove, held, sizeof(*held));
	BZ_Free (held);
}

static void PMSrc_SelfTest_f (void)
{
	vec3_t save_vel, save_org, wishdir, out, normal;
	float dt = 0.015f;
	float saved_ft = pms_frametime;
	float sf = pmove.surfacefriction;
	int savetype = pmove.pm_type;
	float savewjt = pmove.waterjumptime;
	float savestam = pmove.stamina;
	movevars_t savemv = movevars;
	playermove_t *pm = &pmove;

	VectorCopy (pmove.velocity, save_vel);
	VectorCopy (pmove.origin, save_org);
	movevars.profilekind = PMPROFILE_NONE;	//Patch 1589: the live server's profile is not under test

	pms_test_fails = 0;
	pms_frametime = dt;
	pmove.surfacefriction = 1.0f;
	pmove.pm_type = PM_NORMAL;
	pmove.waterjumptime = 0;
	(void)pm;

	/* Report what the RUNNING config is, then test against a fixed CS:S
	   parameter set rather than against it.  movevars are only populated
	   once a server is running or a connection is made, so a config-driven
	   test would silently pass against all-zero parameters when run from
	   the menu -- which is exactly the false pass this avoids.  Compare the
	   two lines below to see whether your config matches CS:S. */
	Con_Printf ("^5pm_selftest^7  dt=%g (%.4f Hz)\n", dt, 1.0/dt);
	Con_Printf ("^7running config: mode=%i accel=%g airaccel=%g fric=%g stop=%g grav=%g jump=%g aircap=%g\n",
		movevars.physicsmode, movevars.accelerate, movevars.airaccelerate,
		movevars.friction, movevars.stopspeed, movevars.gravity,
		movevars.jumpvelocity, movevars.maxairspeed);

	PMSrc_TASContactTests();
	{
		vec3_t entry = {1600, 0, 0}, ramp = {700, 0, 1400}, launch = {0, 45, 730}, wall = {0, 70, -35};
		PMSrc_Check("Quake crash: ramp redirect preserves speed", PMSrc_QuakeCrashStopped(entry, ramp), 0, 0);
		PMSrc_Check("Quake crash: steep launch still moving fast", PMSrc_QuakeCrashStopped(entry, launch), 0, 0);
		PMSrc_Check("Quake crash: wall removes real speed", PMSrc_QuakeCrashStopped(entry, wall), 1, 0);
	}

	/* The Momentum-surf reference set the checks below are written against.
	   Deliberately NOT the running config: movevars are zero until a server
	   starts, so a config-driven test passes against all-zero parameters when
	   run from the menu.  Build 41 moved these off CS:S's numbers and onto
	   Momentum's -- see CGameModeBase::SetGameModeVars / g_ViewVectorsMom. */
	movevars.gravity			= 800;
	movevars.friction			= 4;
	movevars.stopspeed			= 75;
	movevars.accelerate			= 5;
	movevars.airaccelerate		= 150;
	movevars.maxairspeed		= 30;
	movevars.jumpvelocity		= 301.9933774;
	movevars.maxvelocity		= 3500;
	movevars.standheight		= 62;
	movevars.duckheight			= 45;
	movevars.viewscale			= 0.5;
	movevars.standablenormal	= 0.7;
	movevars.duckspeed			= 0.34;
	movevars.entgravity			= 1;
	movevars.bounce				= 0;
	movevars.viewheight			= 64;
	movevars.duckviewheight		= 47;
	movevars.noclipspeed		= 4;
	movevars.stamina			= 1;
	movevars.staminajumpcost	= 25;
	movevars.staminarecovery	= 19;
	/* The jump block below drives BOTH modes and sets this itself; seed it to
	   stock so anything before it reads the Source behaviour. */
	movevars.normalizejump		= 0;
	movevars.jumpaddrise		= 0;	/*Patch 241; the jump block drives both sides of this too*/
	movevars.jumpzoffset		= 0;
	movevars.walkspeed			= 0.52;
	movevars.groundtracedist	= 2;
	movevars.bumpcount			= 8;
	movevars.snaptoground		= 1;
	movevars.groundquadrants	= 1;
	movevars.fixslopes			= 1;
	movevars.fixedges			= 1;
	movevars.fixrampbugs		= 1;
	movevars.rampretrace		= 0.2;
	pmove.stamina				= 0;
	Con_Printf ("^7testing against:  accel=5 airaccel=150 fric=4 stop=75 grav=800 jump=301.993 aircap=30\n");
	Con_Printf ("^7                  stamina jump=25 recovery=19, hull 62/45, view 64/47,\n");
	Con_Printf ("^7                  viewscale 0.5 (air duck shift 8.5), noclip 4x\n");

	/* --- Patch 172: the parameters that used to be constants -------------

	   Both accessors CLAMP rather than merely default, because these arrive
	   over serverinfo and "whatever the other end sent" includes 0 and
	   1000000.  A zero trace distance means never finding ground, and an
	   unbounded bump count means an unbounded number of traces inside one
	   usercmd -- neither is a setting, both are a hang. */
	{
		float savegtd = movevars.groundtracedist;
		float savebc  = movevars.bumpcount;

		movevars.bumpcount = 8;
		PMSrc_Check ("bumpcount: Momentum's 8 passes through", PMSrc_BumpCount(), 8, 0.5f);
		movevars.bumpcount = 0;
		PMSrc_Check ("bumpcount: 0 clamps up to Source's 4", PMSrc_BumpCount(), 4, 0.5f);
		movevars.bumpcount = 2;
		PMSrc_Check ("bumpcount: below 4 clamps up", PMSrc_BumpCount(), 4, 0.5f);
		movevars.bumpcount = 99999;
		PMSrc_Check ("bumpcount: clamps down to 16", PMSrc_BumpCount(), 16, 0.5f);

		movevars.groundtracedist = 2;
		PMSrc_Check ("groundtracedist: 2 passes through", PMSrc_GroundTraceDist(), 2, 0.0001f);
		movevars.groundtracedist = 0;
		PMSrc_Check ("groundtracedist: 0 falls back to 2", PMSrc_GroundTraceDist(), 2, 0.0001f);

		movevars.groundtracedist = savegtd;
		movevars.bumpcount = savebc;
	}

	/* ClipVelocity's wall bit is an epsilon test now, not `!normal[2]`.  The
	   near-vertical case is the one exact-float equality gets wrong. */
	{
		vec3_t n, in, out;
		int b;

		VectorSet (in, 100, 0, 0);
		VectorSet (n, 1, 0, 1e-9f);
		b = PMSrc_ClipVelocity (in, n, out, 1);
		PMSrc_Check ("ClipVelocity: 1e-9 off vertical is a wall", (b & 2) ? 1 : 0, 1, 0.5f);

		VectorSet (n, 0.5f, 0, 0.5f);
		b = PMSrc_ClipVelocity (in, n, out, 1);
		PMSrc_Check ("ClipVelocity: a real slope is not a wall", (b & 2) ? 1 : 0, 0, 0.5f);
	}

	/* --- Patch 176: the landing decision ---------------------------------

	   PMSrc_CategorizePosition itself cannot run here -- it traces, and
	   pm_selftest runs with no map.  So the rule was factored into two pure
	   functions and it is those that get pinned; what is left in
	   CategorizePosition is three trace calls and an if.

	   The numbers below are hand-derived rather than recorded from a run, so
	   a change in ClipVelocity shows up here as a failure rather than as a
	   quietly updated expectation. */
	{
		vec3_t	n, v, nv, out;
		trace_t	tr;
		qboolean gains;

		/* The half step of gravity the next tick will apply: 800*0.5*0.015. */
		VectorSet (v, 100, 0, 0);
		PMSrc_NextTickVelocity (v, dt, 800, 1, nv);
		PMSrc_Check ("NextTickVelocity: half a tick of gravity", nv[2], -6.0f, 0.0001f);
		PMSrc_Check ("NextTickVelocity: leaves x alone", nv[0], 100.0f, 0.0001f);
		PMSrc_NextTickVelocity (v, dt, 800, 0, nv);
		PMSrc_Check ("NextTickVelocity: entgravity 0 means 1", nv[2], -6.0f, 0.0001f);
		PMSrc_NextTickVelocity (v, dt, 800, 0.5f, nv);
		PMSrc_Check ("NextTickVelocity: entgravity scales", nv[2], -3.0f, 0.0001f);

		/* DOWNHILL.  Dropping straight onto a slope that falls away in +x
		   (normal tilts the same way).  The collision converts fall into
		   forward speed -- 0 u/s of 2d becomes 240 -- so it is worth having,
		   and at -180 it is not throwing us up, so we land.  This is
		   mom_mv_fix_downhill_slopes. */
		VectorSet (n, 0.6f, 0, 0.8f);
		VectorSet (v, 0, 0, -500);
		gains = PMSrc_SlopeLandingGains (v, v, n, out);
		PMSrc_Check ("Slope downhill: gains 2d speed", gains ? 1 : 0, 1, 0.5f);
		PMSrc_Check ("Slope downhill: converts fall to forward", out[0], 240.0f, 0.001f);
		PMSrc_Check ("Slope downhill: lands (z <= 140)", out[2], -180.0f, 0.001f);

		/* UPHILL, at speed.  The mirrored normal.  The collision costs 408
		   u/s of the 1000 we had, and it would throw us up at 444 -- over the
		   140 cut, so we decline the landing entirely and keep riding.  Both
		   halves of the rule fire on the same vector, which is the point:
		   the collision you would lose speed to is the one that was never a
		   landing.  This is mom_mv_fix_uphill_slopes. */
		VectorSet (n, -0.6f, 0, 0.8f);
		VectorSet (v, 1000, 0, -100);
		gains = PMSrc_SlopeLandingGains (v, v, n, out);
		PMSrc_Check ("Slope uphill: loses 2d speed", gains ? 1 : 0, 0, 0.5f);
		PMSrc_Check ("Slope uphill: would be robbed of", 1000.0f - out[0], 408.0f, 0.001f);
		PMSrc_Check ("Slope uphill: declines (z > 140)",
			(out[2] > PMSRC_NON_JUMP_VELOCITY) ? 1 : 0, 1, 0.5f);

		/* FLAT GROUND.  The non-regression that matters more than either of
		   the above: an ordinary landing must be exactly what it was.  The
		   clip removes the fall and nothing else, 2d speed is unchanged --
		   NOT greater -- so nothing is adopted and no free speed exists. */
		VectorSet (n, 0, 0, 1);
		VectorSet (v, 300, 0, -200);
		gains = PMSrc_SlopeLandingGains (v, v, n, out);
		PMSrc_Check ("Slope flat: no gain, so nothing adopted", gains ? 1 : 0, 0, 0.5f);
		PMSrc_Check ("Slope flat: keeps its 2d speed", out[0], 300.0f, 0.0001f);
		PMSrc_Check ("Slope flat: lands", out[2], 0.0f, 0.0001f);

		/* DidHit is not `fraction < 1`.  A trace that starts inside a brush
		   reports fraction 1 and has certainly hit; the edge fix reads this
		   to decide whether the next tick finds ground at all. */
		memset (&tr, 0, sizeof(tr));
		tr.fraction = 1.0f;
		PMSrc_Check ("DidHit: clean miss", PMSrc_TraceDidHit(&tr) ? 1 : 0, 0, 0.5f);
		tr.startsolid = true;
		PMSrc_Check ("DidHit: startsolid at fraction 1", PMSrc_TraceDidHit(&tr) ? 1 : 0, 1, 0.5f);
		memset (&tr, 0, sizeof(tr));
		tr.fraction = 0.5f;
		PMSrc_Check ("DidHit: an ordinary impact", PMSrc_TraceDidHit(&tr) ? 1 : 0, 1, 0.5f);
	}

	/* --- Patch 177: the ramp fix's pure parts ---------------------------

	   The move loop itself traces, so it cannot run here -- pm_selftest has no
	   world.  What CAN be pinned is every decision the loop makes ABOUT a
	   trace, and that is where the bugs live: a plane sanity test that lets a
	   deformed normal through is how a surfer gets launched sideways, and a
	   same-plane test that is too loose is how the recovery loop nudges along
	   one face forever.

	   PMSrc_IsValidMovementTrace's last check traces, so only its four
	   early refusals are reachable here.  They are also the four that matter:
	   each one is a distinct way a ramp trace comes back useless. */
	{
		trace_t	tr;
		vec3_t	a, b;
		float	saveret = movevars.rampretrace;

		movevars.rampretrace = 0.2f;
		PMSrc_Check ("rampretrace: Momentum's 0.2 passes through", PMSrc_RampRetrace(), 0.2f, 0.0001f);
		movevars.rampretrace = 0;
		PMSrc_Check ("rampretrace: 0 falls back to 0.2", PMSrc_RampRetrace(), 0.2f, 0.0001f);
		movevars.rampretrace = -1;
		PMSrc_Check ("rampretrace: negative falls back too", PMSrc_RampRetrace(), 0.2f, 0.0001f);
		movevars.rampretrace = 99999;
		PMSrc_Check ("rampretrace: clamps down to 4", PMSrc_RampRetrace(), 4.0f, 0.0001f);
		movevars.rampretrace = saveret;

		VectorSet (a, 0, 0, 1);
		PMSrc_Check ("PlaneIsSane: a floor", PMSrc_PlaneIsSane(a) ? 1 : 0, 1, 0.5f);
		VectorSet (a, 0.6f, 0, 0.8f);
		PMSrc_Check ("PlaneIsSane: a ramp", PMSrc_PlaneIsSane(a) ? 1 : 0, 1, 0.5f);
		VectorSet (a, 0, 0, 0);
		PMSrc_Check ("PlaneIsSane: empty is SANE (zero is not deformed)",
			PMSrc_PlaneIsSane(a) ? 1 : 0, 1, 0.5f);
		VectorSet (a, 1.5f, 0, 0);
		PMSrc_Check ("PlaneIsSane: past 1 is deformed", PMSrc_PlaneIsSane(a) ? 1 : 0, 0, 0.5f);
		VectorSet (a, 0, -1.0001f, 0);
		PMSrc_Check ("PlaneIsSane: past -1 too", PMSrc_PlaneIsSane(a) ? 1 : 0, 0, 0.5f);

		VectorSet (a, 0.6f, 0, 0.8f);
		VectorCopy (a, b);
		PMSrc_Check ("VecCloseEnough: identical", PMSrc_VecCloseEnough(a, b) ? 1 : 0, 1, 0.5f);
		b[1] += 1e-9f;
		PMSrc_Check ("VecCloseEnough: 1e-9 is the same plane",
			PMSrc_VecCloseEnough(a, b) ? 1 : 0, 1, 0.5f);
		b[1] += 0.001f;
		PMSrc_Check ("VecCloseEnough: 0.001 is a different plane",
			PMSrc_VecCloseEnough(a, b) ? 1 : 0, 0, 0.5f);
		VectorClear (b);
		PMSrc_Check ("VecCloseEnough: a cleared plane IS empty",
			PMSrc_VecCloseEnough(b, vec3_origin) ? 1 : 0, 1, 0.5f);
		PMSrc_Check ("VecCloseEnough: a real plane is not",
			PMSrc_VecCloseEnough(a, vec3_origin) ? 1 : 0, 0, 0.5f);

		/* allsolid and startsolid come first because a stuck trace can have no
		   plane at all -- testing the normal first would read uninitialised
		   memory and call it a floor. */
		memset (&tr, 0, sizeof(tr));
		tr.fraction = 0.5f;
		tr.plane.normal[2] = 1;
		tr.allsolid = true;
		PMSrc_Check ("ValidTrace: allsolid is not valid",
			PMSrc_IsValidMovementTrace(&tr) ? 1 : 0, 0, 0.5f);
		tr.allsolid = false;
		tr.startsolid = true;
		PMSrc_Check ("ValidTrace: startsolid is not valid",
			PMSrc_IsValidMovementTrace(&tr) ? 1 : 0, 0, 0.5f);
		tr.startsolid = false;
		tr.fraction = 0.0f;
		PMSrc_Check ("ValidTrace: fraction 0 moved nowhere",
			PMSrc_IsValidMovementTrace(&tr) ? 1 : 0, 0, 0.5f);
		tr.fraction = 0.5f;
		tr.plane.normal[0] = 2.5f;
		PMSrc_Check ("ValidTrace: a deformed plane is not valid",
			PMSrc_IsValidMovementTrace(&tr) ? 1 : 0, 0, 0.5f);
	}

	/* --- Accelerate: from rest, accelspeed = accel*dt*wishspeed --------- */
	VectorSet (wishdir, 1, 0, 0);
	VectorClear (pmove.velocity);
	PMSrc_Accelerate (wishdir, 250, 5);
	PMSrc_Check ("Accelerate 250@5 from rest", pmove.velocity[0], 5 * dt * 250, 0.0001f);

	/* Clamped by addspeed once we are near wishspeed. */
	VectorSet (pmove.velocity, 249, 0, 0);
	PMSrc_Accelerate (wishdir, 250, 5);
	PMSrc_Check ("Accelerate clamps at wishspeed", pmove.velocity[0], 250, 0.0001f);

	/* --- Friction: drop = max(speed,stopspeed) * friction * dt ---------- */
	VectorSet (pmove.velocity, 250, 0, 0);
	pmove.onground = true;
	PMSrc_Friction ();
	PMSrc_Check ("Friction from 250", pmove.velocity[0],
		250 - (250 * movevars.friction * dt), 0.001f);

	/* Below stopspeed the drop uses stopspeed, not speed. */
	VectorSet (pmove.velocity, 50, 0, 0);
	PMSrc_Friction ();
	PMSrc_Check ("Friction from 50 (uses stopspeed)", pmove.velocity[0],
		50 - (movevars.stopspeed * movevars.friction * dt), 0.001f);

	/* --- AirAccelerate: the 30 u/s budget ------------------------------- */
	/* accelspeed = 150*250*0.015 = 562.5, way over addspeed, so we get
	   exactly the air cap and not one unit more. */
	VectorClear (pmove.velocity);
	PMSrc_AirAccelerate (wishdir, 250, 150);
	PMSrc_Check ("AirAccel from rest -> air cap", pmove.velocity[0],
		movevars.maxairspeed, 0.0001f);

	/* Already at the cap along wishdir: addspeed <= 0, nothing added.
	   This is why you must keep turning to keep gaining. */
	PMSrc_AirAccelerate (wishdir, 250, 150);
	PMSrc_Check ("AirAccel at cap adds nothing", pmove.velocity[0],
		movevars.maxairspeed, 0.0001f);

	/* Moving fast PERPENDICULAR to wishdir: the projection onto wishdir is
	   0, so the full cap is available no matter how fast you already are.
	   That is the whole trick -- speed is unbounded. */
	VectorSet (pmove.velocity, 0, 2000, 0);
	PMSrc_AirAccelerate (wishdir, 250, 150);
	PMSrc_Check ("AirAccel gains at 2000 u/s", pmove.velocity[0],
		movevars.maxairspeed, 0.0001f);

	/* Low airaccelerate is rate-limited instead: 10*250*0.015 = 37.5,
	   still over the 30 cap, so drop to something that is not. */
	VectorClear (pmove.velocity);
	PMSrc_AirAccelerate (wishdir, 250, 5);
	PMSrc_Check ("AirAccel rate-limited (accel 5)", pmove.velocity[0],
		5 * 250 * dt, 0.0001f);

	/* --- ClipVelocity: a 45 degree ramp loses no speed ------------------ */
	VectorSet (normal, 0.70710678f, 0, 0.70710678f);
	VectorSet (out, 0, 0, -500);
	PMSrc_ClipVelocity (out, normal, out, 1.0f);
	PMSrc_Check ("Clip 500 down onto 45deg: x", out[0], 250, 0.01f);
	PMSrc_Check ("Clip 500 down onto 45deg: z", out[2], -250, 0.01f);
	PMSrc_Check ("Clip 500 down onto 45deg: |v|", VectorLength(out),
		500 * 0.70710678f, 0.01f);

	/* The adjust pass must leave nothing pointing into the plane. */
	PMSrc_Check ("Clip leaves no into-plane part", DotProduct(out, normal), 0, 0.0005f);

	/* --- Jump ------------------------------------------------------------

	   Both modes, both duck states, and the HEIGHT rather than a velocity,
	   because the height is the thing a player runs into.

	   Build 14 and earlier pinned "standing jump apex 39.165", derived as
	   v_end^2 / 2g from the velocity left at the END of the jump tick.  That
	   is a reproducible number and it is 3.8 units wrong: leapfrog integration
	   performs the move with the MID-step velocity, so the apex is
	   (v_drift + g*dt/2)^2 / 2g and the jump tick's own travel counts.  The
	   real figures are 43.01 standing and 45.00 crouching.  The physics was
	   always right; the test named the wrong quantity, which is exactly how a
	   later "fix" gets talked into breaking it.

	   jumpzoffset stays 0 throughout -- it is the one path in CheckJumpButton
	   that traces, and this whole file is supposed to run with no map loaded. */
	{
		float halfg = movevars.gravity * 0.5f * dt;
		float drift, stand, duck, ideal, savedft;

		ideal = (movevars.jumpvelocity * movevars.jumpvelocity) / (2 * movevars.gravity);
		Con_Printf ("  ^7info^7 %-34s %12.5f\n", "ideal apex from impulse", ideal);
		PMSrc_Check ("ideal apex is Momentum's 57 units", ideal, 57, 0.01f);

		/* ---- stock Source, pm_normalizejump 0 ---------------------------
		   Three half-steps of gravity on a jump tick -- StartGravity,
		   CheckJumpButton's own FinishGravity, and FullWalkMove's.  The
		   duplicate is real Source behaviour and is why the standing jump
		   lands 2 units under its own impulse. */
		movevars.normalizejump = 0;

		drift = PMSrc_TestJumpDrift (0, false);
		PMSrc_Check ("stock: standing takeoff velocity", pmove.velocity[2],
			movevars.jumpvelocity - 3 * halfg, 0.001f);
		stand = PMSrc_TestJumpHeight (drift);
		PMSrc_Check ("stock: standing jump height", stand, 54.758f, 0.01f);

		/* Source assigns rather than adds whenever you are ducked OR mid-duck,
		   which discards StartGravity's half-step and buys back the duplicate.
		   This case fails on the code before Patch 149, which tested
		   pmove.ducked alone. */
		drift = PMSrc_TestJumpDrift (0, true);
		PMSrc_Check ("stock: crouch-jump takeoff velocity", pmove.velocity[2],
			movevars.jumpvelocity - 2 * halfg, 0.001f);
		duck = PMSrc_TestJumpHeight (drift);
		PMSrc_Check ("stock: crouch-jump height", duck, 57.000f, 0.01f);
		PMSrc_Check ("stock: crouch-jump gains 2.24 units", duck - stand, 2.242f, 0.01f);

		/* ---- Patch 168, pm_normalizejump 1 ------------------------------
		   Add unconditionally, drop the duplicate FinishGravity: the height
		   collapses to (v0 + impulse)^2 / 2g in every case. */
		movevars.normalizejump = 1;

		drift = PMSrc_TestJumpDrift (0, false);
		PMSrc_Check ("normalized: takeoff velocity", pmove.velocity[2],
			movevars.jumpvelocity - 2 * halfg, 0.001f);
		stand = PMSrc_TestJumpHeight (drift);
		PMSrc_Check ("normalized: standing jump height", stand, 57.000f, 0.01f);

		drift = PMSrc_TestJumpDrift (0, true);
		duck = PMSrc_TestJumpHeight (drift);
		PMSrc_Check ("normalized: crouch-jump height", duck, 57.000f, 0.01f);
		PMSrc_Check ("normalized: duck state is worth nothing", duck - stand, 0, 0.0005f);

		/* Free of the tick rate, which is half the reason to do it this way
		   rather than with a constant.  100Hz is a 4.0 half-step against 6.0,
		   and the height must not notice. */
		savedft = pms_frametime;
		pms_frametime = 0.01f;
		drift = PMSrc_TestJumpDrift (0, false);
		PMSrc_Check ("normalized: same height at 100Hz",
			PMSrc_TestJumpHeight (drift), 57.000f, 0.01f);
		pms_frametime = savedft;

		/* ---- Patch 241, pm_jumpaddrise ----------------------------------
		   THIS BLOCK USED TO PIN THE OPPOSITE ANSWER, deliberately, and the
		   change is the patch.  The old case was:

		       "normalized: adds to inbound rise"  ->  (100 + I)^2 / 2g

		   with a comment saying an unconditional assign would have destroyed
		   rise you brought with you.  That is still true of an ASSIGN, and it
		   is why Patch 241 does not use one -- but "additive over ANY inbound
		   rise" was never the property worth keeping.  CategorizePosition hands
		   this function up to NON_JUMP_VELOCITY of rise and still calls it
		   grounded, and a trigger_teleport or a save-loc restore can produce
		   that rise out of nothing.  See the essay in PMSrc_CheckJumpButton.

		   So the default is now that the rise is discarded and the height is
		   the SAME 57 whatever you arrived with, and the old behaviour lives on
		   under pm_jumpaddrise 1, pinned below so both sides stay honest.
		   (57, not 45, since Patch 245 moved the impulse onto Momentum's.) */
		drift = PMSrc_TestJumpDrift (100, false);
		PMSrc_Check ("clamped: inbound 100 still reaches 57",
			PMSrc_TestJumpHeight (drift), 57.000f, 0.01f);

		/* The ceiling CategorizePosition permits.  If this one ever fails the
		   double-bounce is back. */
		drift = PMSrc_TestJumpDrift (140, false);
		PMSrc_Check ("clamped: inbound 140 still reaches 57",
			PMSrc_TestJumpHeight (drift), 57.000f, 0.01f);

		/* Nothing about the from-rest jump moved: the term subtracted is
		   exactly StartGravity's half-step, which is what a from-rest jump
		   arrives holding, so the subtraction is zero there. */
		drift = PMSrc_TestJumpDrift (0, false);
		PMSrc_Check ("clamped: from rest is unchanged",
			PMSrc_TestJumpHeight (drift), 57.000f, 0.01f);

		/* A downward inbound is deliberately NOT discarded -- see the essay.
		   FullWalkMove zeroes it on landing (and from mover 15 CategorizePosition
		   does, P1713) so this cannot normally occur, and the number is here to
		   say which way it falls if it ever does. */
		drift = PMSrc_TestJumpDrift (-100, false);
		PMSrc_Check ("clamped: a FALL is left alone",
			PMSrc_TestJumpHeight (drift),
			((movevars.jumpvelocity - 100) * (movevars.jumpvelocity - 100))
				/ (2 * movevars.gravity), 0.01f);

		/* ...and build 38 comes back whole under the cvar. */
		movevars.jumpaddrise = 1;
		drift = PMSrc_TestJumpDrift (100, false);
		PMSrc_Check ("addrise 1: build 38 adds to the rise",
			PMSrc_TestJumpHeight (drift),
			((100 + movevars.jumpvelocity) * (100 + movevars.jumpvelocity))
				/ (2 * movevars.gravity), 0.01f);
		drift = PMSrc_TestJumpDrift (0, false);
		PMSrc_Check ("addrise 1: from rest is still 57",
			PMSrc_TestJumpHeight (drift), 57.000f, 0.01f);
		movevars.jumpaddrise = 0;

		movevars.normalizejump = 0;
	}

	/* --- Hulls and eyes (Patch 241, CORRECTED in build 41) ----------------
	   Reported as "ensure the player is crouching correctly like in source, I
	   believe when you're in the air and duck, you lose hull from the top and
	   bottom".  Patch 241 answered NO, citing
	   gamemovement_momentummod.cpp:4174-4203, which takes the hulls' height
	   difference whole -- "the FULL delta, not half".

	   THAT ANSWER WAS WRONG AND THE REPORT WAS RIGHT.  That file is Momentum's
	   BASE class, CGameMovement.  CMomentumGameMovement::FinishDuck overrides it
	   (mom_gamemovement.cpp:1109-1132) and multiplies by GetViewScale(), which is
	   0.5 for every CS-based mode (mom_system_gamemode.h:57; CGameMode_Surf does
	   not override it).  So at 62/45 the origin rises 8.5 and the crown drops
	   8.5: the box loses hull from the top AND the bottom, exactly as reported.

	   The lesson, recorded because it cost two wrong answers: check for a
	   CMomentumGameMovement:: override before quoting gamemovement.cpp.

	   The origin STEP itself is not pinned here: PMSrc_FinishDuck calls
	   CategorizePosition, which traces, and this whole function is supposed to
	   run with no map loaded -- the same reason jumpzoffset is held at 0 in the
	   block above.  It is an in-game check against pmove_org instead. */
	{
		float delta = PMSrc_HullDelta ();
		float shift = PMSrc_AirDuckShift ();

		PMSrc_Check ("hull: standing height", PMSrc_StandHeight(), 62.0f, 0.0001f);
		PMSrc_Check ("hull: ducked height", PMSrc_DuckHeight(), 45.0f, 0.0001f);
		PMSrc_Check ("hull: shrink when ducking", delta, 17.0f, 0.0001f);

		/* The origin only moves by the view-scaled HALF of that.  This is the
		   number the crouch-jump is made of, and the one build 40 had wrong. */
		PMSrc_Check ("hull: mid-air origin shift", shift, 8.5f, 0.0001f);
		PMSrc_Check ("hull: crown drops by the other half", delta - shift, 8.5f, 0.0001f);

		/* Reach above the takeoff SURFACE, with the shipped jump: apex 57 from
		   pm_normalizejump, + pm_jumpzoffset 1.5, + the mid-air shift.  Both
		   addends are config, so this asserts the arithmetic, not the cfg. */
		PMSrc_Check ("hull: crouch-jump reach", 57.0f + 1.5f + shift, 67.0f, 0.0001f);

		PMSrc_Check ("eye: standing", PMSrc_ViewHeight(), 64.0f, 0.0001f);
		PMSrc_Check ("eye: ducked", PMSrc_DuckViewHeight(), 47.0f, 0.0001f);

		/* The eye tracks the CROWN, not the feet: it drops by the whole hull
		   delta while the origin rises by half of it, so a mid-air crouch moves
		   the absolute eye DOWN by exactly the shift.  Build 40 asserted the eye
		   did not move at all, which was the same error in a different place. */
		PMSrc_Check ("eye: drops by exactly the hull delta",
			(PMSrc_ViewHeight() - PMSrc_DuckViewHeight()) - delta, 0.0f, 0.0001f);
		PMSrc_Check ("eye: mid-air crouch lowers the eye by the shift",
			(PMSrc_ViewHeight() - PMSrc_DuckViewHeight()) - shift, 8.5f, 0.0001f);

		/* The ends of the eye slide, which SetDuckedEyeOffset interpolates
		   between.  Pure arithmetic, no trace. */
		PMSrc_SetDuckedEyeOffset (0.0f);
		PMSrc_Check ("eye: fraction 0 is standing", pmove.viewheight, 64.0f, 0.0001f);
		PMSrc_SetDuckedEyeOffset (1.0f);
		PMSrc_Check ("eye: fraction 1 is ducked", pmove.viewheight, 47.0f, 0.0001f);
		PMSrc_SetDuckedEyeOffset (0.5f);
		PMSrc_Check ("eye: half way is half way", pmove.viewheight, 55.5f, 0.0001f);
	}

	/* --- CanUnduck (build 41) ---------------------------------------------
	   The coverage gap that let the stand-into-the-ceiling bug ship.  There was
	   no case here at all, so nothing noticed that PMSrc_CanUnduck was tracing
	   pms_standmaxs -- which carries the DUCKED height for the whole time the
	   function is worth calling, because the entity was resized by the previous
	   move's writeback (sv_user.c:8134).

	   No map is loaded, so this cannot assert on a real trace.  What it CAN do,
	   and what would have caught it, is assert that the hull the test installs is
	   the standing one even when pmove is ducked and pms_standmaxs disagrees. */
	{
		vec3_t savemins, savemaxs, savestandmins, savestandmaxs;
		qboolean saveducked = pmove.ducked;

		VectorCopy (pmove.player_mins, savemins);
		VectorCopy (pmove.player_maxs, savemaxs);
		VectorCopy (pms_standmins, savestandmins);
		VectorCopy (pms_standmaxs, savestandmaxs);

		/* Stand: pms_* are consistent, so both paths agree. */
		VectorSet (pms_standmins, -16, -16, 0);
		VectorSet (pms_standmaxs, 16, 16, 62);
		pmove.ducked = false;
		PMSrc_ApplyHull ();
		PMSrc_Check ("canunduck: standing hull is the standing height",
			pmove.player_maxs[2] - pmove.player_mins[2], 62.0f, 0.0001f);

		/* Duck, then poison pms_standmaxs exactly the way the writeback does. */
		pmove.ducked = true;
		PMSrc_ApplyHull ();
		PMSrc_Check ("canunduck: ducked hull is the ducked height",
			pmove.player_maxs[2] - pmove.player_mins[2], 45.0f, 0.0001f);
		VectorCopy (pmove.player_maxs, pms_standmaxs);	/*the entity now reports 45*/

		PMSrc_ApplyStandHull ();
		PMSrc_Check ("canunduck: stand test ignores the stale entity hull",
			pmove.player_maxs[2] - pmove.player_mins[2], 62.0f, 0.0001f);

		/*
		  And the floor, which is the bug the eye-height report actually was.

		  Poison mins[2] with -16 exactly as PF_setmodel's +/-16 fallback did
		  (pr_cmds.c:3181-3186, reached because FTESurf sets
		  sv_gameplayfix_setmodelsize_qw 1 for prop bounds and the player's
		  setmodel(self,"") ran AFTER its setsize).  Before the fix the box came
		  out -16..46: the right HEIGHT, 62, in the wrong PLACE, which put the
		  feet on the floor and the origin -- and so the eye -- 16 units above
		  it.  Height alone cannot catch that, so check both ends.
		*/
		VectorSet (pms_standmins, -16, -16, -16);
		VectorSet (pms_standmaxs, 16, 16, 16);
		pmove.ducked = false;
		PMSrc_ApplyHull ();
		PMSrc_Check ("hull floor: poisoned mins[2] is pinned to the feet",
			pmove.player_mins[2], 0.0f, 0.0001f);
		PMSrc_Check ("hull floor: standing top is 62 above the FEET",
			pmove.player_maxs[2], 62.0f, 0.0001f);
		PMSrc_Check ("hull floor: width still comes from the mod",
			pmove.player_mins[0], -16.0f, 0.0001f);

		pmove.ducked = true;
		PMSrc_ApplyHull ();
		PMSrc_Check ("hull floor: ducked top is 45 above the FEET",
			pmove.player_maxs[2], 45.0f, 0.0001f);
		PMSrc_Check ("hull floor: ducked bottom is still the feet",
			pmove.player_mins[2], 0.0f, 0.0001f);

		VectorCopy (savestandmins, pms_standmins);
		VectorCopy (savestandmaxs, pms_standmaxs);
		VectorCopy (savemins, pmove.player_mins);
		VectorCopy (savemaxs, pmove.player_maxs);
		pmove.ducked = saveducked;
	}

	/* --- Tiredness from jumping (Patch 3034) ------------------------------ */
	PMSrc_TestTired ();
	pmove.stamina = 0;

	/* --- Duck eye height ------------------------------------------------ */
	/* SimpleSpline is smoothstep: flat at both ends, exactly half way at the
	   midpoint.  That flatness is what makes the crouch read as smooth
	   rather than as a linear slide with two corners in it. */
	PMSrc_Check ("SimpleSpline(0)", PMSrc_SimpleSpline(0), 0, 0.0001f);
	PMSrc_Check ("SimpleSpline(0.5)", PMSrc_SimpleSpline(0.5f), 0.5f, 0.0001f);
	PMSrc_Check ("SimpleSpline(1)", PMSrc_SimpleSpline(1), 1, 0.0001f);
	PMSrc_Check ("SimpleSpline(0.25) eases in", PMSrc_SimpleSpline(0.25f), 0.15625f, 0.0001f);

	{
		float saveducktime = pmove.ducktime;
		qboolean saveducking = pmove.ducking, saveducked = pmove.ducked;
		int saveold = pmove.oldbuttons;

		pmove.ducking = false;	pmove.ducked = false;
		PMSrc_SetDuckedEyeOffset (PMSrc_DuckFraction());
		PMSrc_Check ("Eye standing", pmove.viewheight, 64, 0.001f);

		pmove.ducked = true;
		PMSrc_SetDuckedEyeOffset (PMSrc_DuckFraction());
		PMSrc_Check ("Eye ducked", pmove.viewheight, 47, 0.001f);

		/* Half way through a 0.4 s duck: ducktime has counted 200 ms down
		   from 1000, the spline is at 0.5, so the eye is midway. */
		pmove.ducking = true; pmove.ducked = false;
		pmove.oldbuttons = BUTTON_DUCK;
		pmove.ducktime = PMSRC_DUCK_TIMER - 200;
		PMSrc_SetDuckedEyeOffset (PMSrc_DuckFraction());
		PMSrc_Check ("Eye mid-duck (0.2s of 0.4s)", pmove.viewheight, 55.5f, 0.001f);

		/* Half way through a 0.2 s unduck, from fully ducked. */
		pmove.ducked = true;
		pmove.oldbuttons = 0;
		pmove.ducktime = PMSRC_DUCK_TIMER - 100;
		PMSrc_SetDuckedEyeOffset (PMSrc_DuckFraction());
		PMSrc_Check ("Eye mid-unduck (0.1s of 0.2s)", pmove.viewheight, 55.5f, 0.001f);

		pmove.ducktime = saveducktime;
		pmove.ducking = saveducking;
		pmove.ducked = saveducked;
		pmove.oldbuttons = saveold;
	}

	/* --- pmsourcestate_t round trip (guards Patch 132) -------------------

	   None of this struct is networked.  The client has to re-seed it from
	   its own propagation copy at the head of every prediction replay, and
	   for a long time only ONE of the two paths that needed to do so did --
	   which is what made the camera shake when you ducked in mid-air, because
	   a replay seeded with ducked==false runs FinishDuck a second time and
	   adds the +18 origin bump twice (see cl_pred.c Patch 132).

	   A save/load round trip cannot catch a missing CALL, but it does pin the
	   two halves together: if a field is ever added to the struct and to only
	   one of Save/Load, this fails immediately instead of becoming another
	   silent prediction divergence. */
	{
		pmsourcestate_t st;
		float saveducktime = pmove.ducktime;
		qboolean saveducking = pmove.ducking, saveducked = pmove.ducked;
		int saveold = pmove.oldbuttons;
		float savecarry = pmove.msec_carry;

		pmove.ducktime   = 812.5f;
		pmove.ducking    = true;
		pmove.ducked     = true;
		pmove.oldbuttons = BUTTON_DUCK;
		pmove.msec_carry = 0.004f;
		PMSrc_SaveState (&st);

		/* Scribble over every one of them, the way a replay's stale ring slot
		   does, then restore and check nothing was lost on the way. */
		pmove.ducktime   = 0;
		pmove.ducking    = false;
		pmove.ducked     = false;
		pmove.oldbuttons = 0;
		pmove.msec_carry = 0;
		PMSrc_LoadState (&st);

		PMSrc_Check ("State round trip: ducktime", pmove.ducktime, 812.5f, 0.0001f);
		PMSrc_Check ("State round trip: ducking", pmove.ducking ? 1 : 0, 1, 0.0001f);
		PMSrc_Check ("State round trip: ducked", pmove.ducked ? 1 : 0, 1, 0.0001f);
		PMSrc_Check ("State round trip: oldbuttons", (float)(pmove.oldbuttons & BUTTON_DUCK),
			(float)BUTTON_DUCK, 0.0001f);
		PMSrc_Check ("State round trip: msec_carry", pmove.msec_carry, 0.004f, 0.000001f);

		pmove.ducktime   = saveducktime;
		pmove.ducking    = saveducking;
		pmove.ducked     = saveducked;
		pmove.oldbuttons = saveold;
		pmove.msec_carry = savecarry;
	}

	/* --- The GROUND strafe optimum ---------------------------------------

	   The HUD's strafe bar needs a target turn rate on the ground as well as
	   in the air, and the two are NOT the same formula.  In the air,
	   AirAccelerate measures addspeed against a wishspeed CLAMPED to the
	   30 u/s cap, so a = 30 - dot(v,w) and d|v|^2 = 900 - dot^2, maximised at
	   dot = 0: wishdir exactly perpendicular.  On the ground there is no such
	   cap -- Accelerate applies a = min(A, wishspeed - dot) with A a CONSTANT
	   (accel * dt * wishspeed * surfacefriction, 18.75 here) -- so

	       d|v|^2 = 2*A*dot + A^2     while dot < wishspeed - A   (rising)
	              = wishspeed^2 - dot^2   beyond it               (falling)

	   and the maximum sits on the boundary, at dot = wishspeed - A, i.e.

	       cos(theta) = (wishspeed - A) / |v_after_friction|

	   Below wishspeed - A that angle does not exist and the answer is simply
	   "run forwards".  The numbers below come from a brute-force search over
	   this exact code path at 0.001-degree resolution, and are checked here
	   rather than in QuakeC because it is THIS Friction/Accelerate pair that
	   defines them.

	   The perpendicular rows are the point of the whole block: reusing the
	   air answer on the ground is not a small inaccuracy.  At 250 u/s it
	   turns a gain of +3.47 into a loss of -14.25. */
	{
		float A = movevars.accelerate * dt * 250.0f;
		float sp, spf, ct, th, gain, turn;
		int i;
		static const float speeds[3] = {150, 250, 400};
		static const float expgain[3] = {9.7500f, 3.4728f, -12.1863f};
		static const float expturn[3] = {0.0f, 50.277f, 145.653f};

		PMSrc_Check ("Ground accelspeed A", A, 18.75f, 0.0001f);

		for (i = 0; i < 3; i++)
		{
			sp = speeds[i];
			VectorSet (pmove.velocity, sp, 0, 0);
			pmove.onground = true;
			PMSrc_Friction ();
			spf = pmove.velocity[0];

			ct = (250.0f - A) / spf;
			if (ct > 1)			/* too slow for a perpendicular component to pay */
				ct = 1;
			th = acos (ct);

			VectorSet (wishdir, cos(th), sin(th), 0);
			PMSrc_Accelerate (wishdir, 250, movevars.accelerate);

			gain = sqrt(pmove.velocity[0]*pmove.velocity[0] +
			            pmove.velocity[1]*pmove.velocity[1]) - sp;
			turn = (atan2(pmove.velocity[1], pmove.velocity[0]) * 57.29577951308232f) / dt;

			PMSrc_Check (va("Ground optimum gain @%g", sp), gain, expgain[i], 0.002f);
			PMSrc_Check (va("Ground ideal turn @%g", sp), turn, expturn[i], 0.02f);
		}

		/* And the air answer, applied on the ground, at the speed where it
		   hurts most. */
		VectorSet (pmove.velocity, 250, 0, 0);
		pmove.onground = true;
		PMSrc_Friction ();
		VectorSet (wishdir, 0, 1, 0);
		PMSrc_Accelerate (wishdir, 250, movevars.accelerate);
		gain = sqrt(pmove.velocity[0]*pmove.velocity[0] +
		            pmove.velocity[1]*pmove.velocity[1]) - 250;
		PMSrc_Check ("Ground perpendicular is WORSE @250", gain, -14.2532f, 0.002f);
	}

	/* --- Prestrafe: the ground fixed point at cl_yawspeed 120 -------------
	   Hold one strafe key and turn at a constant rate and the ground move
	   settles at a speed above maxspeed, because Accelerate limits the
	   PROJECTION along wishdir while the magnitude is free to grow.

	   Two things worth pinning.  The first is the number itself: Momentum
	   reads 289 here and we used to read 278, and the entire difference is
	   that its ground speed is 260 where CS:S's knife is 250 -- 1.112862x
	   either side.  The second is that sv_accelerate DOES NOT ENTER IT.  At
	   this turn rate the tick needs 11.5 u/s and even accel 5 offers 18.75,
	   so accelspeed saturates at addspeed every tick, every tick ends with
	   exactly maxspeed along wishdir, and the whole fixed point is the
	   perpendicular remainder f*M*sin(t)/(1 - f*cos(t)).  Checking 5, 150 and
	   10000 all land on the same value is what makes that an elimination
	   rather than an assertion -- it is the reason an air-accel setting could
	   never have explained the gap.
	   --------------------------------------------------------------------- */
	{
		static const float pms[2]   = {250, 260};
		static const float pexp[2]  = {278.2156f, 289.3443f};
		static const float paccel[3]= {5, 150, 10000};
		const float dyaw = 120.0f * 0.017453292519943295f * dt;
		float yaw, spd;
		int i, k, n;

		for (i = 0; i < 2; i++)
		for (k = 0; k < 3; k++)
		{
			VectorSet (pmove.velocity, pms[i], 0, 0);
			yaw = 0;
			for (n = 0; n < 4000; n++)
			{
				pmove.onground = true;
				PMSrc_Friction ();
				VectorSet (wishdir, cos(yaw), sin(yaw), 0);
				PMSrc_Accelerate (wishdir, pms[i], paccel[k]);
				yaw += dyaw;
			}
			spd = sqrt(pmove.velocity[0]*pmove.velocity[0] +
			           pmove.velocity[1]*pmove.velocity[1]);
			PMSrc_Check (va("Prestrafe @maxspeed %g, accel %g", pms[i], paccel[k]),
						 spd, pexp[i], 0.01f);
		}
	}

	/* --- Board telemetry (Patch 131) -------------------------------------

	   The HUD's board panel does its arithmetic in QuakeC, but it rests
	   entirely on one property of the function below: at overbounce 1,
	   ClipVelocity is an ORTHOGONAL PROJECTION, so it removes exactly
	   (v.n)n and leaves |v| * sin(approach).  That identity is what lets
	   the panel report a cost without measuring a difference -- and
	   measuring the difference is what does not work, because a surfer's
	   per-tick background motion is larger than the cost being measured.

	   So test the identity, in the real function, rather than the QC. */
	{
		vec3_t bn, bv, bout;
		float s2 = 0.7071067811865476f;   /* sin/cos 45 */

		/* Straight down into a 45-degree ramp.  Approach is 45 degrees off
		   the normal, so sinA = cos45 and exactly that share survives. */
		VectorSet (bn, s2, 0, s2);
		VectorSet (bv, 0, 0, -1000);
		PMSrc_ClipVelocity (bv, bn, bout, 1);
		PMSrc_Check ("Board 45deg head-on keeps", VectorLength(bout), 707.10678f, 0.01f);

		/* The same ramp, ridden exactly along its face: v.n is zero, the
		   projection removes nothing, and a perfect board costs nothing.
		   This is the 100%-kept end of the scale. */
		VectorSet (bv, 1000 * s2, 0, -1000 * s2);
		PMSrc_ClipVelocity (bv, bn, bout, 1);
		PMSrc_Check ("Board parallel keeps all", VectorLength(bout), 1000, 0.01f);

		/* Dead-on into a wall-steep face: everything into the plane goes. */
		VectorSet (bn, 1, 0, 0);
		VectorSet (bv, -1000, 0, 0);
		PMSrc_ClipVelocity (bv, bn, bout, 1);
		PMSrc_Check ("Board head-on keeps none", VectorLength(bout), 0, 0.01f);

		/* The ramp band the telemetry fires in.  0.7 is Source's own
		   standable cut and is INCLUDED (TryPlayerMove's test is a strict
		   >), 0.1 is the wall cut. */
		PMSrc_Check ("Board ramp band top", PMSrc_Standable(), 0.7f, 0.0001f);
		PMSrc_Check ("Board ramp band bottom", PMSRC_MIN_RAMP_NZ, 0.1f, 0.0001f);
		PMSrc_Check ("Board air gate (s)", PMSRC_BOARD_AIRGATE, 0.08f, 0.0001f);
	}

	/* --- What a perfect turn is worth: air, and on a ramp (Build 7) ------

	   The HUD's `best` line used to be drawn only while standing, which is the
	   one place a surfer never is.  Two more forms back it now (sh_strafe.qc);
	   this pins both to the real functions rather than to a second reading of
	   them, which is the only thing this file can do that the QC cannot.

	   AIR is exact and closed-form.  With dot(v, wishdir) = 0 the whole air cap
	   is applied perpendicular to the velocity, so the new speed is just the
	   hypotenuse and Strafe_AirBest is sqrt(v^2 + cap^2) - v. */
	{
		vec3_t pn, pv, pw, pu, pz, pin, pout;
		float a, c, wn, G, rate, model, real, span, mid, lo, s2, best2;
		int i, k;

		VectorSet (pmove.velocity, 1000, 0, 0);
		VectorSet (wishdir, 0, 1, 0);
		PMSrc_AirAccelerate (wishdir, 250, movevars.airaccelerate);
		PMSrc_Check ("Air best @1000 perpendicular",
			sqrt(pmove.velocity[0]*pmove.velocity[0] +
			     pmove.velocity[1]*pmove.velocity[1]) - 1000,
			sqrt(1000.0f*1000.0f + 30.0f*30.0f) - 1000.0f, 0.0001f);

		/* RAMP has no closed form, because wishdir is HORIZONTAL: the wn = 0
		   heading that free air optimises to is generally not reachable, so
		   Strafe_PlaneBest searches the heading instead.  I had the closed form
		   in first and it overstates by up to 44% across the slope -- it
		   evaluates the objective somewhere the player cannot point.

		   What can be pinned here is the identity the search evaluates:

		       |clip(v + a*w - G*z)|^2 == |u|^2 + 2a(u.w) + a^2(1 - wn^2)

		   with u = v - G*P(z).  That single step is everything between the real
		   tick and the objective function, and it is checked against the real
		   ClipVelocity below on an nz = 0.6 face at 1000 u/s across the slope. */
		G    = movevars.gravity * dt;
		rate = movevars.airaccelerate * 250.0f * dt;

		VectorSet (pn, 0.8f, 0, 0.6f);
		VectorSet (pv, 0, 1000, 0);            /* in the plane: dot(pv,pn) == 0 */
		VectorSet (pw, 1, 0, 0);               /* horizontal, as AirMove builds it */

		c = DotProduct (pv, pw);
		a = movevars.maxairspeed - c;          /* AirAccelerate's addspeed */
		if (a > rate)
			a = rate;
		wn = DotProduct (pw, pn);

		/* P(z) = z - nz*n */
		pz[0] = -pn[0]*pn[2];
		pz[1] = -pn[1]*pn[2];
		pz[2] = 1.0f - pn[2]*pn[2];
		VectorMA (pv, -G, pz, pu);

		model = DotProduct(pu,pu) + 2*a*DotProduct(pu,pw) + a*a*(1 - wn*wn);

		VectorMA (pv, a, pw, pin);
		pin[2] -= G;
		PMSrc_ClipVelocity (pin, pn, pout, 1);
		real = DotProduct (pout, pout);

		/* Compared as SPEEDS, not as the squares.  |v|^2 here is 1.0e6, and
		   vec3_t is float32, so DotProduct rounding alone moves the square by
		   ~0.06 -- 6e-8 relative, and nothing at all in the quantity anyone
		   cares about.  Checking the squares needed a tolerance so loose it
		   would not have caught a real error; checking the speeds is both
		   tighter in the units that matter and immune to that. */
		PMSrc_Check ("Plane objective == real clip", sqrt(model), sqrt(real), 0.001f);
		PMSrc_Check ("Plane gain @nz0.6 cross, heading 0",
			sqrt(model) - 1000.0f, 0.380807f, 0.0005f);

		/* And the SEARCH SCHEDULE itself, which is the part most likely to be
		   quietly wrong: 72 coarse steps then two refinement rounds of 12 must
		   land within a rounding error of the true maximum.  Brute force here
		   at 0.01 degrees; the true answer on this face is +0.435862 u/s at a
		   heading of 0.4696 degrees, which is nowhere near the wn = 0 direction
		   the closed form assumed. */
		best2 = DotProduct (pu, pu);
		for (i = 0; i < 36000; i++)
		{
			float ph = (2*M_PI) * i / 36000.0f;
			pw[0] = cos(ph); pw[1] = sin(ph); pw[2] = 0;
			c = DotProduct(pv, pw);
			a = movevars.maxairspeed - c;
			if (a > rate) a = rate;
			if (a <= 0) continue;
			wn = DotProduct(pw, pn);
			s2 = DotProduct(pu,pu) + 2*a*DotProduct(pu,pw) + a*a*(1 - wn*wn);
			if (s2 > best2) best2 = s2;
		}
		PMSrc_Check ("Plane best @nz0.6 cross 1000 (brute)",
			sqrt(best2) - 1000.0f, 0.435862f, 0.0005f);

		/* The QC's schedule, replicated exactly, against that. */
		{
			float qbest = DotProduct (pu, pu);
			mid = 0;
			span = (2*M_PI) / 72.0f;
			for (i = 0; i < 72; i++)
			{
				float ph = i * span;
				pw[0] = cos(ph); pw[1] = sin(ph); pw[2] = 0;
				c = DotProduct(pv, pw);
				a = movevars.maxairspeed - c;
				if (a > rate) a = rate;
				if (a <= 0) continue;
				wn = DotProduct(pw, pn);
				s2 = DotProduct(pu,pu) + 2*a*DotProduct(pu,pw) + a*a*(1 - wn*wn);
				if (s2 > qbest) { qbest = s2; mid = ph; }
			}
			for (k = 0; k < 2; k++)
			{
				lo = mid - span;
				span = (2*span) / 12.0f;
				for (i = 0; i <= 12; i++)
				{
					float ph = lo + i * span;
					pw[0] = cos(ph); pw[1] = sin(ph); pw[2] = 0;
					c = DotProduct(pv, pw);
					a = movevars.maxairspeed - c;
					if (a > rate) a = rate;
					if (a <= 0) continue;
					wn = DotProduct(pw, pn);
					s2 = DotProduct(pu,pu) + 2*a*DotProduct(pu,pw) + a*a*(1 - wn*wn);
					if (s2 > qbest) { qbest = s2; mid = ph; }
				}
			}
			/* 0.002 u/s is the worst shortfall this schedule showed anywhere in
			   a sweep over nz 0.15-0.69, both tangent directions, 300-3000 u/s.
			   If this ever trips, the schedule was "improved" without redoing
			   that sweep -- see the comment on PLANEBEST_COARSE. */
			PMSrc_Check ("Plane search schedule finds the max",
				sqrt(best2) - sqrt(qbest), 0, 0.002f);
		}
	}

	/*
	  --- surfacefriction, and the duck crop -------------------------------

	  FTESurf Build 8.  The HUD's strafe model had surfacefriction HARDCODED to
	  1 and applied the duck speed crop unconditionally.  Both are wrong in the
	  air, and the air is where surfing happens:

	    * CategorizePosition quarters surfacefriction while airborne AND rising,
	      but only below NON_JUMP_VELOCITY -- above 140 it takes the first
	      branch, never traces for ground, and friction stays 1.  So the
	      quartered band is strictly 0 < vz <= 140.  It multiplies straight into
	      AirAccelerate's accelspeed, so the gain there is a QUARTER.

	    * Through mover 23, only ground moves are cropped. Surf 24 also
	      crops the airborne input, including press and release.

	  These drive the real functions with the real state rather than restating
	  the rule, which is the only way this file can check the QC's copy of it.
	  All three regimes, because the two boundaries are the whole point.
	*/
	{
		float g1, gq, edge;
		qboolean saveduck = pmove.ducked, saveground = pmove.onground;
		float savefwd = pms_forwardmove, savesid = pms_sidemove, saveup = pms_upmove;

		/* Reference: perpendicular AirAccelerate at friction 1. */
		pmove.surfacefriction = 1.0f;
		VectorSet (pmove.velocity, 1000, 0, 0);
		VectorSet (wishdir, 0, 1, 0);
		PMSrc_AirAccelerate (wishdir, 250, movevars.airaccelerate);
		g1 = pmove.velocity[1];
		PMSrc_Check ("air gain, friction 1", g1, 30, 0.0001f);

		/* Perpendicular input needs only 30. Against the velocity the
		   projection is negative, so addspeed can be much larger. */
		pmove.surfacefriction = 0.25f;
		VectorSet (pmove.velocity, 1000, 0, 0);
		PMSrc_AirAccelerate (wishdir, 250, movevars.airaccelerate);
		gq = pmove.velocity[1];
		PMSrc_Check ("deadstrafe: perpendicular at aa=150", gq, g1, 0.0001f);

		/* ...and that it DOES bind once the rate is the binding constraint,
		   which is what makes carrying surfacefriction in the model worth
		   anything at all.  At sv_airaccelerate 10: 10*250*0.015 = 37.5 at
		   friction 1 (still capped to 30), 9.375 at 0.25 (below the cap, so
		   the rate wins).  Crossover is airaccelerate 32. */
		pmove.surfacefriction = 1.0f;
		VectorSet (pmove.velocity, 1000, 0, 0);
		PMSrc_AirAccelerate (wishdir, 250, 10);
		PMSrc_Check ("deadstrafe: aa=10 friction 1", pmove.velocity[1], 30, 0.0001f);

		pmove.surfacefriction = 0.25f;
		VectorSet (pmove.velocity, 1000, 0, 0);
		PMSrc_AirAccelerate (wishdir, 250, 10);
		PMSrc_Check ("deadstrafe: aa=10 friction 0.25", pmove.velocity[1], 9.375f, 0.0001f);

		/* The vz boundary the HUD reads off.  Stated as the predicate rather
		   than traced, because a real CategorizePosition needs a map -- but the
		   predicate IS what cl_hud.qc evaluates, so pinning it here is what
		   keeps the two copies of the rule from drifting. */
		edge = (140.0f > 0 && 140.0f <= PMSRC_NON_JUMP_VELOCITY) ? 0.25f : 1.0f;
		PMSrc_Check ("friction rule at vz=140", edge, 0.25f, 0.0001f);
		edge = (141.0f > 0 && 141.0f <= PMSRC_NON_JUMP_VELOCITY) ? 0.25f : 1.0f;
		PMSrc_Check ("friction rule at vz=141", edge, 1.0f, 0.0001f);
		edge = (-1.0f > 0 && -1.0f <= PMSRC_NON_JUMP_VELOCITY) ? 0.25f : 1.0f;
		PMSrc_Check ("friction rule while falling", edge, 1.0f, 0.0001f);

		/* Ground crop, legacy air and the Surf counter-steer budget. */
		pmove.surfacefriction = 1.0f;
		pmove.ducked = true;
		pmove.onground = true;
		pms_forwardmove = 250; pms_sidemove = 0; pms_upmove = 0;
		PMSrc_HandleDuckingSpeedCrop ();
		PMSrc_Check ("duck crop on the ground", pms_forwardmove, 250*0.34f, 0.001f);

		pmove.onground = false;
		pms_forwardmove = 250; pms_sidemove = 0; pms_upmove = 0;
		PMSrc_HandleDuckingSpeedCrop ();
		PMSrc_Check ("ground crop leaves air alone", pms_forwardmove, 250, 0.001f);
		{
			int version = movevars.sourceversion, buttons = pmove.cmd.buttons;
			movevars.sourceversion = 23;
			pmove.cmd.buttons = BUTTON_DUCK;
			PMSrc_Check ("old air duck keeps full input", PMSrc_CropAirDuck(), 0, 0);
			movevars.sourceversion = 24;
			PMSrc_Check ("surf air duck held", PMSrc_CropAirDuck(), 1, 0);
			pms_forwardmove = 260;
			PMSrc_CropDuckMove ();
			PMSrc_Check ("surf duck wish", pms_forwardmove, 88.4f, 0.001f);
			VectorSet (pmove.velocity, 0, -100, 0);
			pmove.surfacefriction = 0.25f;
			PMSrc_AirAccelerate (wishdir, pms_forwardmove, 150);
			PMSrc_Check ("surf duck opposing input", pmove.velocity[1], -50.275f, 0.001f);
			pmove.cmd.buttons = 0;
			PMSrc_Check ("surf air duck release", PMSrc_CropAirDuck(), 1, 0);
			pmove.ducked = false;
			PMSrc_Check ("surf standing", PMSrc_CropAirDuck(), 0, 0);
			pmove.cmd.buttons = BUTTON_DUCK;
			PMSrc_Check ("surf air duck press", PMSrc_CropAirDuck(), 1, 0);
			pmove.ducked = pmove.onground = true;
			PMSrc_Check ("surf ground not double cropped", PMSrc_CropAirDuck(), 0, 0);
			pmove.surfacefriction = 1;
			movevars.sourceversion = version;
			pmove.cmd.buttons = buttons;
		}

		pmove.ducked = saveduck;
		pmove.onground = saveground;
		pms_forwardmove = savefwd; pms_sidemove = savesid; pms_upmove = saveup;
	}

	/* --- The walk key, and the move-value cap it used to be tangled with --
	   The second block is the one that explains "I set sv_maxspeed 260 and
	   nothing moved": the client sends forwardmove in UNITS, and a move value
	   BELOW maxspeed is the binding cap, silently.  Prestrafe is
	   min(cl_sidespeed, sv_maxspeed) * 1.112862, not sv_maxspeed * 1.112862.
	   ---------------------------------------------------------------------- */
	{
		float savems = movevars.maxspeed, savews = movevars.walkspeed;
		float savefwd = pms_forwardmove, savesid = pms_sidemove;
		float saveburt = pmove.cmd.buttons;
		vec3_t savefw, saversg;
		float ws;

		VectorCopy (pms_forward, savefw);
		VectorCopy (pms_right, saversg);

		movevars.maxspeed = 260;
		movevars.walkspeed = 0.52;

		pmove.cmd.buttons = 0;
		PMSrc_Check ("maxspeed, running", PMSrc_EffectiveMaxSpeed(), 260, 0.001f);
		pmove.cmd.buttons = BUTTON_SPEED;
		PMSrc_Check ("maxspeed, walking", PMSrc_EffectiveMaxSpeed(), 135.2f, 0.001f);
		movevars.walkspeed = 0;
		PMSrc_Check ("maxspeed, walk disabled", PMSrc_EffectiveMaxSpeed(), 260, 0.001f);
		movevars.walkspeed = 0.52;
		pmove.pm_type = PM_SPECTATOR;
		PMSrc_Check ("maxspeed, walk ignored in noclip", PMSrc_EffectiveMaxSpeed(), 260, 0.001f);
		pmove.pm_type = PM_NORMAL;
		pmove.cmd.buttons = 0;

		/* wishspeed straight out of the move values, at maxspeed 260 */
		pms_maxspeed = 260;
		VectorSet (pms_forward, 1, 0, 0);
		VectorSet (pms_right, 0, -1, 0);
		pms_sidemove = 0;

		pms_forwardmove = 250;
		ws = PMSrc_WishDir (wishdir);
		PMSrc_Check ("cl_forwardspeed 250 CAPS wishspeed", ws, 250, 0.001f);

		pms_forwardmove = 450;
		ws = PMSrc_WishDir (wishdir);
		PMSrc_Check ("cl_forwardspeed 450 reaches maxspeed", ws, 260, 0.001f);

		movevars.maxspeed = savems;
		movevars.walkspeed = savews;
		pms_forwardmove = savefwd;
		pms_sidemove = savesid;
		pmove.cmd.buttons = saveburt;
		VectorCopy (savefw, pms_forward);
		VectorCopy (saversg, pms_right);
	}

	/* --- Hulls ---------------------------------------------------------- */
	PMSrc_Check ("stand height", PMSrc_StandHeight(), 62, 0.001f);
	PMSrc_Check ("duck height", PMSrc_DuckHeight(), 45, 0.001f);
	PMSrc_Check ("hull shrink when ducking", PMSrc_HullDelta(), 17, 0.001f);
	PMSrc_Check ("crouch-jump feet lift", PMSrc_AirDuckShift(), 8.5f, 0.001f);
	PMSrc_Check ("standable normal", PMSrc_Standable(), 0.7f, 0.0001f);
	PMSrc_Check ("crouch-jump reach", 57 + 1.5f + PMSrc_AirDuckShift(), 67, 0.001f);

	/* --- Patch 280: the func_slide skin tag -------------------------------- */
	PMSrc_Check ("slide skin -32 (no keys)", PMSLIDE_FLAGS_FROM_SKIN(-32), PMSLIDE_ACTIVE, 0);
	PMSrc_Check ("slide skin -31 (stayonslide)", PMSLIDE_FLAGS_FROM_SKIN(-31), PMSLIDE_ACTIVE|PMSLIDE_STAYON, 0);
	PMSrc_Check ("slide skin -30 (allowjump)", PMSLIDE_FLAGS_FROM_SKIN(-30), PMSLIDE_ACTIVE|PMSLIDE_ALLOWJUMP, 0);
	PMSrc_Check ("slide skin -28 (disablegravity)", PMSLIDE_FLAGS_FROM_SKIN(-28), PMSLIDE_ACTIVE|PMSLIDE_NOGRAVITY, 0);
	PMSrc_Check ("slide skin -25 (all three)", PMSLIDE_FLAGS_FROM_SKIN(-25), PMSLIDE_ACTIVE|7, 0);
	PMSrc_Check ("skin -24 is not a slide", PMSLIDE_FLAGS_FROM_SKIN(-24), 0, 0);
	PMSrc_Check ("skin -33 is not a slide", PMSLIDE_FLAGS_FROM_SKIN(-33), 0, 0);
	PMSrc_Check ("ladder skin -16 is not a slide", PMSLIDE_FLAGS_FROM_SKIN(-16), 0, 0);
	PMSrc_Check ("skin 0 is not a slide", PMSLIDE_FLAGS_FROM_SKIN(0), 0, 0);

	/* --- Patch 538: swimming input and 3D drag --------------------------- */
	{
		vec3_t oldf, oldr;
		float oldfm = pms_forwardmove, oldsm = pms_sidemove, oldum = pms_upmove, oldmax = pms_maxspeed;
		VectorCopy(pms_forward, oldf);
		VectorCopy(pms_right, oldr);
		VectorSet(pms_forward, 1, 0, 0);
		VectorSet(pms_right, 0, -1, 0);
		pms_maxspeed = movevars.maxspeed = 260;
		movevars.watersinkspeed = 60;
		movevars.friction = 4;
		movevars.accelerate = 5;
		pmove.surfacefriction = 1;
		pmove.cmd.buttons = 0;
		pms_forwardmove = pms_sidemove = pms_upmove = 0;
		VectorSet(pmove.velocity, 100, 0, 0);
		PMSrc_WaterVelocity();
		PMSrc_Check("water drag (100 -> 94)", pmove.velocity[0], 94, 0.0001f);
		VectorClear(pmove.velocity);
		PMSrc_WaterVelocity();
		PMSrc_Check("water idle sinks", pmove.velocity[2], -3.6f, 0.0001f);
		VectorClear(pmove.velocity);
		pms_forwardmove = 400;
		PMSrc_WaterVelocity();
		PMSrc_Check("water forward from rest", pmove.velocity[0], 15.6f, 0.0001f);
		VectorClear(pmove.velocity);
		pms_forwardmove = 0;
		pms_sidemove = 400;
		PMSrc_WaterVelocity();
		PMSrc_Check("water strafe from rest", pmove.velocity[1], -15.6f, 0.0001f);
		VectorClear(pmove.velocity);
		pms_sidemove = 0;
		pms_upmove = -400;
		PMSrc_WaterVelocity();
		PMSrc_Check("water dive from rest", pmove.velocity[2], -15.6f, 0.0001f);
		VectorClear(pmove.velocity);
		pms_upmove = 0;
		pmove.cmd.buttons = BUTTON_JUMP;
		PMSrc_WaterVelocity();
		PMSrc_Check("water jump adds lift", pmove.velocity[2], 15.6f, 0.0001f);
		VectorClear(pmove.velocity);
		pmove.cmd.buttons = 0;
		pms_forwardmove = 400;
		VectorSet(pms_forward, 0, 0, -1);
		PMSrc_WaterVelocity();
		PMSrc_Check("water look-down swims down", pmove.velocity[2], -15.6f, 0.0001f);
		VectorCopy(oldf, pms_forward);
		VectorCopy(oldr, pms_right);
		pms_forwardmove = oldfm; pms_sidemove = oldsm; pms_upmove = oldum; pms_maxspeed = oldmax;
	}

	/* --- Patch 882: limitmovement's bhop cooldown ------------------------ */
	{
		int savelim = pmove.momlimit, savelt = pmove.landticks, saveob = pmove.oldbuttons, savewl = pmove.waterlevel;
		float savecool = pmove.momcool;
		qboolean saveog = pmove.onground, savejh = pmove.jump_held;
		vec3_t v0;
		VectorCopy (pmove.velocity, v0);

		pms_frametime = 0.015f;	pmove.momcool = 0.2f;
		PMSrc_Check ("bhop cooldown: 0.2 s at 0.015 is 14 ticks", PMSrc_BhopCooldownTicks (), 14, 0.5f);
		pms_frametime = 0.01f;	pmove.momcool = 0.15f;
		PMSrc_Check ("bhop cooldown: 0.15 s at 0.01 is Momentum's 15", PMSrc_BhopCooldownTicks (), 15, 0.5f);
		pmove.momcool = 0;
		PMSrc_Check ("bhop cooldown: 0 is none", PMSrc_BhopCooldownTicks (), 0, 0.5f);

		pms_frametime = 0.015f;	pmove.momcool = 0.2f;	pmove.momlimit = PMLIM_BHOP;
		movevars.autobunny = 1;	pmove.waterlevel = 0;	pmove.waterjumptime = 0;
		movevars.sourceversion = 10;
		pmove.onground = true;	pmove.landticks = 13;	pmove.cmd.buttons = BUTTON_JUMP;	pmove.oldbuttons = 0;
		PMSrc_Check ("bhop limit: refused 13 ticks after landing", PMSrc_CheckJumpButton (), 0, 0.5f);
		PMSrc_Check ("bhop limit: refusal leaves jump unheld", (pmove.oldbuttons & BUTTON_JUMP) != 0, 0, 0.5f);
		pmove.onground = true;	pmove.landticks = 14;	pmove.oldbuttons = 0;
		PMSrc_Check ("bhop limit: jumps at 14", PMSrc_CheckJumpButton (), 1, 0.5f);
		movevars.sourceversion = 9;
		pmove.onground = true;	pmove.landticks = 0;	pmove.oldbuttons = 0;
		PMSrc_Check ("bhop limit: mover 9 ignores it", PMSrc_CheckJumpButton (), 1, 0.5f);

		/* the key cut: only the limited direction of each axis, and the limited buttons */
		movevars.sourceversion = 10;
		pmove.pm_type = PM_NORMAL;
		pmove.momlimit = PMLIM_LEFT | PMLIM_BACK | PMLIM_JUMP;
		pmove.cmd.forwardmove = 400;	pmove.cmd.sidemove = -400;	pmove.cmd.buttons = BUTTON_JUMP | BUTTON_DUCK;
		PMSrc_ApplyLimits ();
		PMSrc_Check ("key limit: forward kept", pmove.cmd.forwardmove, 400, 0.5f);
		PMSrc_Check ("key limit: left cut", pmove.cmd.sidemove, 0, 0.5f);
		PMSrc_Check ("key limit: jump stripped, duck kept", pmove.cmd.buttons, BUTTON_DUCK, 0.5f);
		pmove.cmd.forwardmove = -400;	pmove.cmd.sidemove = 400;
		PMSrc_ApplyLimits ();
		PMSrc_Check ("key limit: back cut", pmove.cmd.forwardmove, 0, 0.5f);
		PMSrc_Check ("key limit: right kept", pmove.cmd.sidemove, 400, 0.5f);
		movevars.sourceversion = 9;
		pmove.cmd.forwardmove = -400;	pmove.cmd.sidemove = -400;	pmove.cmd.buttons = BUTTON_JUMP;
		PMSrc_ApplyLimits ();
		PMSrc_Check ("key limit: mover 9 keeps back", pmove.cmd.forwardmove, -400, 0.5f);
		PMSrc_Check ("key limit: mover 9 keeps left", pmove.cmd.sidemove, -400, 0.5f);
		PMSrc_Check ("key limit: mover 9 keeps jump", pmove.cmd.buttons, BUTTON_JUMP, 0.5f);
		pmove.cmd.forwardmove = pmove.cmd.sidemove = 0;	pmove.cmd.buttons = 0;

		pmove.momlimit = savelim;	pmove.landticks = savelt;	pmove.oldbuttons = saveob;	pmove.waterlevel = savewl;
		pmove.momcool = savecool;	pmove.onground = saveog;	pmove.jump_held = savejh;
		VectorCopy (v0, pmove.velocity);
		pms_frametime = dt;
	}

	/* P916: real hull traces against owned synthetic physents, no map needed. */
	{
		playermove_t *saved = BZ_Malloc(sizeof(*saved));
		pmsourcestate_t state;
		physent_t *box;
		vec3_t oldforward;
		qboolean oldportals = pms_haveportals;
		*saved = pmove;
		VectorCopy(pms_forward, oldforward);
		memset(&pmove, 0, sizeof(pmove));
		pmove.skipent = -1;
		pmove.pm_type = PM_NORMAL;
		VectorSet(pmove.player_mins, -16, -16, 0);
		VectorSet(pmove.player_maxs, 16, 16, 62);
		movevars.viewheight = 64;
		movevars.duckviewheight = 47;
		movevars.sourceversion = 11;
		pms_haveportals = false;
		pmove.numphysent = 1;
		box = &pmove.physents[0];
		VectorSet(box->mins, -128, -128, 68);
		VectorSet(box->maxs, 128, 128, 100);
		{
			vec3_t up = {0, 0, 16};
			int mode = movevars.physicsmode;
			movevars.physicsmode = PHYSMODE_SOURCE;
			pmove.physents[1] = *box;
			pmove.numphysent = 2;
			movevars.sourceversion = 18;
			PMSrc_Check("ordinary tie: old world", PM_PlayerTrace(pmove.origin, up, MASK_PLAYERSOLID).entnum, 0, 0);
			movevars.sourceversion = 23;
			PMSrc_Check("legacy door tie: packet", PM_PlayerTrace(pmove.origin, up, MASK_PLAYERSOLID).entnum, 1, 0);
			movevars.sourceversion = 24;
			PMSrc_Check("ordinary Surf tie: world", PM_PlayerTrace(pmove.origin, up, MASK_PLAYERSOLID).entnum, 0, 0);
			pmove.numphysent = 3;
			pmove.physents[2].nonsolid = true;
			pmove.physents[2].isportal = 1;
			PMSrc_Check("linked Surf tie: packet", PM_PlayerTrace(pmove.origin, up, MASK_PLAYERSOLID).entnum, 1, 0);
			pmove.numphysent = 1;
			movevars.physicsmode = mode;
			movevars.sourceversion = 11;
		}
		pmove.viewheight = 64;
		PMSrc_ClipEye();
		PMSrc_Check("P916 airborne roof: 12 clearance", pmove.viewheight, 56, 0.04f);
		PMSrc_Check("P916 roof: hull unchanged", pmove.player_maxs[2], 62, 0);
		PMSrc_Check("P916 roof: body unchanged", pmove.origin[2], 0, 0);
		{
			float raw = PMSrc_UnclippedViewHeight();
			float limit = pmove.origin[2] + pmove.viewheight;
			float feet;
			int sample;
			PMSrc_Check("P917 raw posture stays 64", raw, 64, 0);
			PMSrc_Check("P917 old endpoint eye demonstrably drifts", limit - (-2.5f + pmove.viewheight), 2.5f, 0);
			for (sample = 0; sample < 16; sample++)
			{
				feet = -3.75f + sample * 0.25f;
				PMSrc_Check("P917 roof world eye stays fixed", feet + PMSrc_ClipRenderEye(raw, limit, feet), limit, 0.00001f);
			}
			PMSrc_Check("P917 stair-smoothed feet share limit", 1.5f + PMSrc_ClipRenderEye(raw, limit, 1.5f), limit, 0.00001f);
			PMSrc_Check("P917 below roof: no premature lowering", PMSrc_ClipRenderEye(raw, limit, -16), 64, 0);
			PMSrc_Check("P917 no negative eye through discontinuity", PMSrc_ClipRenderEye(raw, limit, 256), 0, 0);
		}
		/* P919: the exact goldsrc2 *93 sheet bounds, translated as authored.
		   The client decode test supplies nonsolid; exercise the real trace seam. */
		{
			physent_t savedbox = *box;
			vec3_t savedorg;
			float savedeye = pmove.viewheight;
			trace_t sheet;
			VectorCopy(pmove.origin, savedorg);
			VectorSet(box->origin, 3638, -6200, 10047);
			VectorSet(box->mins, -136, -2, -18);
			VectorSet(box->maxs, 136, 2, 18);
			VectorSet(pmove.origin, 3709.8f, -6198.3f, 10030);
			sheet = PMSrc_TraceHull(pmove.origin, pmove.origin);
			PMSrc_Check("P919 old solid sheet acts on body", sheet.startsolid || sheet.allsolid, 1, 0);
			box->nonsolid = true;
			sheet = PMSrc_TraceHull(pmove.origin, pmove.origin);
			PMSrc_Check("P919 empty sheet no stuck body", sheet.startsolid || sheet.allsolid, 0, 0);
			PMSrc_Check("P919 empty sheet trace is clear", sheet.fraction, 1, 0);
			pmove.viewheight = 64;
			PMSrc_ClipEye();
			PMSrc_Check("P919 empty sheet no false head duck", pmove.viewheight, 64, 0);
			PMSrc_Check("P919 trace does not move body", pmove.origin[2], 10030, 0);
			VectorCopy(savedorg, pmove.origin);
			*box = savedbox;
			pmove.viewheight = savedeye;
		}
		pmove.onground = true;
		pmove.viewheight = 64;
		PMSrc_ClipEye();
		PMSrc_Check("P916 grounded roof", pmove.viewheight, 56, 0.04f);
		box->mins[2] = 63;
		pmove.viewheight = 64;
		PMSrc_ClipEye();
		PMSrc_Check("P916 roof between body and eye", pmove.viewheight, 51, 0.04f);
		movevars.sourceversion = 10;
		pmove.viewheight = 64;
		PMSrc_ClipEye();
		PMSrc_Check("P916 old mover: no eye clamp", pmove.viewheight, 64, 0);
		movevars.sourceversion = 11;
		pmove.pm_type = PM_SPECTATOR;
		PMSrc_ClipEye();
		PMSrc_Check("P916 noclip: no eye clamp", pmove.viewheight, 64, 0);
		pmove.pm_type = PM_NORMAL;
		pmove.viewheight = 45;
		PMSrc_ClipEye();
		PMSrc_Check("P916 transitioning eye never raised", pmove.viewheight, 45, 0);
		pmove.numphysent = 0;
		pmove.viewheight = 64;
		PMSrc_ClipEye();
		PMSrc_Check("P916 open space: normal eye", pmove.viewheight, 64, 0);

		pmove.numphysent = 1;
		VectorSet(box->mins, 32, -128, -128);
		VectorSet(box->maxs, 200, 128, 64);
		VectorSet(pms_forward, 1, 0, 0);
		VectorClear(pmove.velocity);
		pmove.cmd.buttons = 0;
		PMSrc_CheckWaterJump();
		PMSrc_Check("P916 ledge: assist without jump", pmove.waterjumpremaining, 2, 0);
		PMSrc_Check("P916 ledge: Z impulse", pmove.velocity[2], 256, 0);
		PMSrc_Check("P916 ledge: forward push", pmove.waterjumpdir[0], 50, 0);
		PMSrc_SaveState(&state);
		pmove.waterjumpremaining = 0;
		pmove.waterjumpdir[0] = 0;
		PMSrc_LoadState(&state);
#ifdef HAVE_SERVER
		{
			char text[1024];
			pmsourcestate_t parsed;
			const char *base = "surfacefriction=1 ducktime=0 ducking=0 ducked=0 msec_carry=0 oldbuttons=0 stamina=0 rampoff=0 boardcount=0 rampcontact=0 srcladder=0 ladnx=0 ladny=0 ladnz=0 landticks=7";
			PMSrc_Check("P916 assist text: write", SV_PMStateText(&state, text, sizeof(text)) > 0, 1, 0);
			PMSrc_Check("P916 assist text: parse", SV_PMStateParse(text, &parsed), 1, 0);
			PMSrc_Check("P916 assist text: has all state", SV_PMStateHasWater(text), 1, 0);
			PMSrc_Check("P916 assist text: timer roundtrip", parsed.waterjumpremaining, 2, 0);
			PMSrc_Check("P916 assist text: push roundtrip", parsed.waterjumpdir[0], 50, 0);
			PMSrc_Check("P916 old state remains readable", SV_PMStateParse(base, &parsed), 1, 0);
			PMSrc_Check("P916 old state has no assist", parsed.waterjumpremaining, 0, 0);
			PMSrc_Check("P916 old state not exact at v11", SV_PMStateHasWater(base), 0, 0);
			PMSrc_Check("P916 partial assist refused", SV_PMStateParse(va("%s wjtime=1", base), &parsed), 0, 0);
			PMSrc_Check("P916 bad timer refused", SV_PMStateParse(va("%s wjtime=3 wjx=0 wjy=0", base), &parsed), 0, 0);
			PMSrc_Check("P916 nonnumeric push refused", SV_PMStateParse(va("%s wjtime=1 wjx=bad wjy=0", base), &parsed), 0, 0);
			PMSrc_Check("P916 infinite push refused", SV_PMStateParse(va("%s wjtime=1 wjx=inf wjy=0", base), &parsed), 0, 0);
			PMSrc_Check("P916 NaN timer refused", SV_PMStateParse(va("%s wjtime=nan wjx=0 wjy=0", base), &parsed), 0, 0);
			{
				char source[1024], ag[1024];
				state.waterjumpremaining = 0; state.agwaterjump = false;
				SV_PMStateText(&state, source, sizeof(source));
				state.agwaterjump = true;
				SV_PMStateTextForModel(&state, PHYSMODE_SOURCE, ag, sizeof(ag));
				PMSrc_Check("AG state: Source bytes unchanged", !strcmp(source, ag), 1, 0);
				PMSrc_Check("AG state: Source wrapper accepts Source", SV_PMStateParseForModel(source, PHYSMODE_SOURCE, &parsed), 1, 0);
				PMSrc_Check("AG state: Source lookalike not marker", SV_PMStateParseForModel(va("%s xagwaterjump=1", source), PHYSMODE_SOURCE, &parsed), 1, 0);
				SV_PMStateTextForModel(&state, PHYSMODE_AG, ag, sizeof(ag));
				PMSrc_Check("AG state: Source wrapper refuses AG", SV_PMStateParseForModel(ag, PHYSMODE_SOURCE, &parsed), 0, 0);
				PMSrc_Check("AG state: Source finds marker after lookalike", SV_PMStateParseForModel(va("xagwaterjump=1 %s", ag), PHYSMODE_SOURCE, &parsed), 0, 0);
				PMSrc_Check("AG state: legacy parser unchanged", SV_PMStateParse(ag, &parsed), 1, 0);
				PMSrc_Check("AG state: legacy Source no water still accepted", SV_PMStateParseForModel(base, PHYSMODE_SOURCE, &parsed), 1, 0);
				PMSrc_Check("AG state: missing complete water refused", SV_PMStateParseForModel(va("%s agwaterjump=1", base), PHYSMODE_AG, &parsed), 0, 0);
				PMSrc_Check("AG state: partial water refused", SV_PMStateParseForModel(va("%s wjtime=0 agwaterjump=1", base), PHYSMODE_AG, &parsed), 0, 0);
				PMSrc_Check("AG state: malformed water refused", SV_PMStateParseForModel(va("%s wjtime=bad wjx=0 wjy=0 agwaterjump=1", base), PHYSMODE_AG, &parsed), 0, 0);
				PMSrc_Check("AG state: active zero parse", SV_PMStateParseForModel(ag, PHYSMODE_AG, &parsed), 1, 0);
				PMSrc_Check("AG state: active zero retained", parsed.agwaterjump && parsed.waterjumpremaining == 0, 1, 0);
				state.agwaterjump = false;
				SV_PMStateTextForModel(&state, PHYSMODE_AG, ag, sizeof(ag));
				PMSrc_Check("AG state: inactive zero parse", SV_PMStateParseForModel(ag, PHYSMODE_AG, &parsed) && !parsed.agwaterjump, 1, 0);
				state.agwaterjump = true; state.waterjumpremaining = 1.5f;
				SV_PMStateTextForModel(&state, PHYSMODE_AG, ag, sizeof(ag));
				PMSrc_Check("AG state: positive timer retained", SV_PMStateParseForModel(ag, PHYSMODE_AG, &parsed) && parsed.agwaterjump && parsed.waterjumpremaining == 1.5f, 1, 0);
				PMSrc_Check("AG state: missing bit refused", SV_PMStateParseForModel(source, PHYSMODE_AG, &parsed), 0, 0);
				PMSrc_Check("AG state: wrong model refused", SV_PMStateParseForModel(ag, 999, &parsed), 0, 0);
				PMSrc_Check("AG state: malformed bit refused", SV_PMStateParseForModel(va("%s agwaterjump=2", source), PHYSMODE_AG, &parsed), 0, 0);
			}

		}
#endif
		PMSrc_Check("P916 assist state: timer", pmove.waterjumpremaining, 2, 0);
		PMSrc_Check("P916 assist state: direction", pmove.waterjumpdir[0], 50, 0);
		pmove.waterlevel = 2;
		PMSrc_CheckJumpButton();
		PMSrc_Check("P916 held jump cannot overwrite impulse", pmove.velocity[2], 256, 0);
		pms_frametime = 0.015f;
		PMSrc_WaterJump(NULL, NULL, NULL);
		PMSrc_Check("P916 assist tick: timer decrements", pmove.waterjumpremaining, 1.985f, 0.0001f);
		PMSrc_Check("P916 assist tick: actually moves up", pmove.origin[2], 3.84f, 0.001f);
		PMSrc_Check("P916 assist tick: actually moves forward", pmove.origin[0], 0.75f, 0.001f);
		VectorClear(pmove.origin);
		pmove.waterjumpremaining = 0;
		pmove.velocity[2] = -181;
		PMSrc_CheckWaterJump();
		PMSrc_Check("P916 fast descent: no assist", pmove.waterjumpremaining, 0, 0);
		VectorSet(pmove.velocity, -10, 0, 0);
		PMSrc_CheckWaterJump();
		PMSrc_Check("P916 backwards: no assist", pmove.waterjumpremaining, 0, 0);
		VectorClear(pmove.velocity);
		VectorSet(pms_forward, -1, 0, 0);
		PMSrc_CheckWaterJump();
		PMSrc_Check("P916 facing away: no assist", pmove.waterjumpremaining, 0, 0);
		VectorSet(pms_forward, 1, 0, 0);
		box->maxs[2] = 90;
		PMSrc_CheckWaterJump();
		PMSrc_Check("P916 tall wall/headroom blocked: no assist", pmove.waterjumpremaining, 0, 0);
		pmove.numphysent = 0;
		PMSrc_CheckWaterJump();
		PMSrc_Check("P916 no ledge: no assist", pmove.waterjumpremaining, 0, 0);
		pmove = *saved;
		BZ_Free(saved);
		VectorCopy(oldforward, pms_forward);
		pms_haveportals = oldportals;
	}

	PMSrc_TestBankGravity();
	PMSrc_TestBankStartGravity();
	PMSrc_TestBankWaterJumpGravity();

	/* --- restore -------------------------------------------------------- */
	movevars = savemv;
	VectorCopy (save_vel, pmove.velocity);
	VectorCopy (save_org, pmove.origin);
	pmove.surfacefriction = sf;
	pmove.pm_type = savetype;
	pmove.waterjumptime = savewjt;
	pmove.stamina = savestam;
	pms_frametime = saved_ft;
	pmove.cmd.buttons = 0;

	if (pms_test_fails)
		Con_Printf ("^1%i check(s) FAILED^7\n", pms_test_fails);
	else
		Con_Printf ("^2all checks passed^7\n");
}

void PMSrc_Init (void)
{
	Cvar_Register (&pm_jumpzdebug, "Movement debugging");
	Cmd_AddCommandD ("pm_selftest", PMSrc_SelfTest_f, "Testing: check the Counter-Strike: Source movement maths. Works without a map.");
}
