/* Copyright (C) 2026 FTESurf contributors. SPDX-License-Identifier: GPL-2.0-or-later */
/*
pm_player.c - Patch 3045: one command of a player with Source movement (pm_physicsmode 1), and all that belongs to it but is
no rule of the movement itself.

  - PMPlayer_Command cuts a command into ticks of equal length and gives each to the movement, pm_mover.c.
  - The player's box, and the posture the server says.
  - What a player carries from command to command (pmsourcestate_t). GoldSrc movement (pm_ag.c) is stored here too.
  - What others want to know of a command: the HUD, the TAS tools, the crash sound, gravity that game code changed.
  - A worker thread's own copy of the memory of a command.

The movement with numbers up to PMSRC_OLDMOVER was a file of its own and is gone (Patch 3054). Servers, clients and recordings
that ask for one of those are told so (PMSRC_KNOWN).
*/
#include "quakedef.h"
#include "pm_mover.h"
#include "pm_player.h"
#include "pm_thread.h"
#include "com_bih_ts.h"

#define PMP_MAX_TICKS		8		/* in one command. More means a stall or a wrong setting; the rest of the time is dropped */
#define PMP_TICK_SLACK		1e-5f	/* seconds: a command of 15.0000001 ms is still one tick of 15 */
#define PMP_TALL_EYE		64.0f	/* pm_viewheight's usual value */

static cvar_t pm_jumpzdebug = CVARD("pm_jumpzdebug", "0", "Prints how far a jump put the player up or down before it lifted them (needs developer 1). The movement does not change.");
extern cvar_t pm_ladderprobe;

static pmplayer_t pmp_main;
FTE_TLS pmplayer_t *pmp = &pmp_main;


/* ----------------------------------------------------------------------------------------------- worker threads */

size_t PMPlayer_ThreadStateSize (void)
{
	return (sizeof(pmplayer_t) + 15) & ~(size_t)15;
}

/* As the main thread's is now, so that a warning it gave is not given again. The main thread must be waiting. */
void PMPlayer_ThreadStateCopy (void *state)
{
	memcpy(state, &pmp_main, sizeof(pmp_main));
}

/* From now on this thread uses it. NULL: the main thread's again. */
void PMPlayer_ThreadState (void *state)
{
	pmp = state ? state : &pmp_main;
}


/* ------------------------------------------------------------------------------------ what others want to know */

/* The server asks around a command whether a gravity that game code changed for this player made any difference. */
void PMPlayer_WatchGravity (qboolean on)
{
	pmp->gravity_asked = on;
	pmp->gravity_mattered = false;
}

qboolean PMPlayer_GravityMattered (void)
{
	const qboolean mattered = pmp->gravity_mattered;

	PMPlayer_WatchGravity(false);
	return mattered;
}

qboolean PMPlayer_GravityAsked (void)
{
	return pmp->gravity_asked && !pmp->gravity_mattered;
}

void PMPlayer_NoteGravity (void)
{
	pmp->gravity_mattered = true;
}

/* The TAS tools ask around a command which ramp or wall it met. */
void PMPlayer_WatchContacts (qboolean on)
{
	pmp->contacts_asked = on;
	pmp->wall = false;
	memset(&pmp->contact, 0, sizeof(pmp->contact));
}

/* Ask before PMPlayer_Contact, which ends the watch. */
qboolean PMPlayer_MetWall (void)
{
	return pmp->contacts_asked && pmp->wall;
}

/* Returns PMCONTACT_...; the face is only told for the world and for an entity. */
int PMPlayer_Contact (vec3_t normal, float *distance, vec3_t point)
{
	const pmcontact_t met = pmp->contact;
	const int kind = pmp->contacts_asked ? met.kind : PMCONTACT_NONE;
	const qboolean told = kind == PMCONTACT_WORLD || kind == PMCONTACT_ENTITY;

	VectorCopy(told ? met.normal : vec3_origin, normal);
	VectorCopy(told ? met.point : vec3_origin, point);
	*distance = told ? met.distance : 0;
	PMPlayer_WatchContacts(false);
	return kind;
}

void PMPlayer_NoteTick (void)
{
	if (pmp->contacts_asked)
		memset(&pmp->contact, 0, sizeof(pmp->contact));
}

void PMPlayer_NoteUnclear (void)
{
	if (pmp->contacts_asked)
		pmp->contact.kind = PMCONTACT_UNCLEAR;
}

void PMPlayer_NoteWall (void)
{
	pmp->wall = true;
}

void PMPlayer_NoteSurfing (void)
{
	pmp->surfed = true;
}

static qboolean PMPlayer_SaneFace (const trace_t *tr)
{
	int i;

	for (i = 0; i < 3; i++)
		if (!isfinite(tr->plane.normal[i]) || !isfinite(tr->endpos[i]))
			return false;
	return isfinite(tr->plane.dist) && fabs(DotProduct(tr->plane.normal, tr->plane.normal) - 1) <= 0.01f;
}

void PMPlayer_NoteContact (const trace_t *tr)
{
	pmcontact_t *met = &pmp->contact;
	int kind = PMCONTACT_UNCLEAR;

	if (!pmp->contacts_asked || met->kind == PMCONTACT_UNCLEAR)
		return;
	if (!PMPlayer_SaneFace(tr))
	{
		met->kind = PMCONTACT_UNCLEAR;
		return;
	}
	if (tr->entnum >= 0 && tr->entnum < pmove.numphysent && pmove.numphysent <= MAX_PHYSENTS)
		kind = pmove.physents[tr->entnum].info ? PMCONTACT_ENTITY : PMCONTACT_WORLD;
	/* the second face of this tick has to be the first one again */
	if (met->kind && (kind != met->kind || DotProduct(met->normal, tr->plane.normal) < 0.99999f ||
		fabs(met->distance - tr->plane.dist) > 0.1f))
		kind = PMCONTACT_UNCLEAR;
	met->kind = kind;
	met->distance = tr->plane.dist;
	VectorCopy(tr->plane.normal, met->normal);
	VectorCopy(tr->endpos, met->point);
}

/* The HUD shows every ramp the player boards and how well. Riding on is no new board, though each tick meets the face again. */
void PMPlayer_NoteRamp (const trace_t *tr, const vec3_t before)
{
	PMPlayer_NoteContact(tr);
	pmove.rampcontact = 1;
	VectorCopy(tr->plane.normal, pmove.rampnormal);
	if (pmove.rampoff >= PMPLAYER_BOARD_PAUSE)
	{
		pmove.boardcount++;
		VectorCopy(tr->plane.normal, pmove.boardnormal);
		VectorCopy(before, pmove.boardvelocity);
	}
	pmove.rampoff = 0;
}

/* The hardest run into an upright wall of this command. The game code shows and sounds it as a crash (sv_pose.qc). */
void PMPlayer_NoteKnock (const trace_t *tr, const vec3_t before, const vec3_t after)
{
	const float *n = tr->plane.normal;
	float speed, into, lost;

	if (!pmove.qp_crash_track || pmove.ducked || pmove.waterlevel > 1)
		return;
	if (tr->entnum < 0 || tr->entnum >= pmove.numphysent)
		return;
	if (tr->entnum && (!pmove.physents[tr->entnum].model || pmove.physents[tr->entnum].isportal))
		return;
	if (tr->fraction >= 1 || tr->startsolid || tr->allsolid || fabsf(n[2]) > 0.22f)
		return;
	speed = sqrtf(before[0]*before[0] + before[1]*before[1]);
	into = -(before[0]*n[0] + before[1]*n[1]);
	lost = into - max(0, -(after[0]*n[0] + after[1]*n[1]));
	if (speed < 170 || lost < max(85, speed * 0.30f) || lost <= pmove.qp_crash_loss)
		return;
	pmove.qp_crash_loss = lost;
	VectorCopy(tr->endpos, pmove.qp_crash_org);
	VectorCopy(n, pmove.qp_crash_normal);
	VectorCopy(before, pmove.qp_crash_vel);
}

/* Did it really stop the player? Who is turned aside, or up a ramp, and keeps the speed did not crash. */
qboolean PMPlayer_Crashed (const vec3_t before, const vec3_t after)
{
	const float was = VectorLength(before), is = VectorLength(after);

	return is <= 480 && was - is >= max(70, was * 0.32f);
}

void PMPlayer_NoteJump (const vec3_t from, const vec3_t to)
{
	const float up = to[2] - from[2];

	if (pm_jumpzdebug.ival && up)
		Con_DPrintf("jump z: moving player %s %.4f (%.4f => %.4f)\n", up > 0 ? "up" : "down", fabs(up), from[2], to[2]);
}


/* ------------------------------------------------------------------------------------------------ pm_ladderprobe */

static const char *PMPlayer_ContentsNames (int contents, char *out, size_t size)
{
	static const struct {int bit; const char *name;} known[] = {
		{FTECONTENTS_SOLID, "SOLID"}, {FTECONTENTS_WINDOW, "WINDOW"}, {FTECONTENTS_LAVA, "LAVA"}, {FTECONTENTS_SLIME, "SLIME"},
		{FTECONTENTS_WATER, "WATER"}, {FTECONTENTS_LADDER, "LADDER"}, {FTECONTENTS_PLAYERCLIP, "PLAYERCLIP"},
		{FTECONTENTS_MONSTERCLIP, "MONSTERCLIP"}, {FTECONTENTS_BODY, "BODY"}, {FTECONTENTS_CORPSE, "CORPSE"},
		{FTECONTENTS_DETAIL, "DETAIL"}, {FTECONTENTS_SKY, "SKY"}};
	size_t i;

	*out = 0;
	for (i = 0; i < countof(known); i++)
		if (contents & known[i].bit)
		{
			if (*out)
				Q_strncatz(out, "|", size);
			Q_strncatz(out, known[i].name, size);
		}
	if (!*out)
		Q_strncpyz(out, contents ? "(none named)" : "empty", size);
	return out;
}

/* Four times a second: what a look for a ladder finds, at the player's place and 24 units ahead. "Nothing" is printed too,
 * so that it cannot be mistaken for a probe that did not run. */
void PMPlayer_ShowLadder (const vec3_t forward)
{
	static float waited;
	static const struct {const char *name; unsigned int mask;} look[] = {
		{"PLAYERSOLID", MASK_PLAYERSOLID}, {"+LADDER", MASK_PLAYERSOLID|FTECONTENTS_LADDER}, {"allbits", ~0u}};
	vec3_t flat, ahead;
	char names[128];
	trace_t tr;
	int i, there;

	if (!Sys_IsMainThread())
		return;		/* "waited" is the main thread's */
	waited += pmp->tick;
	if (waited < 0.25f)
		return;
	waited = 0;

	VectorSet(flat, forward[0], forward[1], 0);
	if (VectorNormalize(flat) < 0.001f)
	{
		Con_Printf("[ladderprobe] view is vertical, no flat forward -- look at the ladder\n");
		return;
	}
	VectorMA(pmove.origin, 24, flat, ahead);
	there = PM_ExtraBoxContents(pmove.origin);
	Con_Printf("[ladderprobe] org %.1f %.1f %.1f  yaw %.1f  onground %i  extrabox 0x%08x %s\n", pmove.origin[0], pmove.origin[1], pmove.origin[2],
		pmove.angles[1], pmove.onground ? 1 : 0, (unsigned int)there, PMPlayer_ContentsNames(there, names, sizeof(names)));
	for (i = 0; i < 2*countof(look); i++)
	{
		tr = PM_PlayerTrace(pmove.origin, i < countof(look) ? pmove.origin : ahead, look[i % countof(look)].mask);
		Con_Printf("[ladderprobe]   %-22s frac %.4f ss %i  contents 0x%08x %s  norm %.3f %.3f %.3f\n",
			va("%s %s", i < countof(look) ? "box@org" : "fwd24", look[i % countof(look)].name), tr.fraction, tr.startsolid ? 1 : 0,
			(unsigned int)tr.contents, PMPlayer_ContentsNames(tr.contents, names, sizeof(names)), tr.plane.normal[0], tr.plane.normal[1], tr.plane.normal[2]);
	}
}


/* ------------------------------------------------------------------------- what is kept from command to command */

/* The client goes back to an older player and runs the commands since then again, a recording and a TAS begin in the middle.
 * A field that is missing in one of the two makes a movement that differs from the first run. */
void PMPlayer_Store (pmsourcestate_t *to)
{
	to->surfacefriction = pmove.surfacefriction;
	to->ducktime = pmove.ducktime;
	to->ducking = pmove.ducking;
	to->ducked = pmove.ducked;
	to->msec_carry = pmove.msec_carry;
	to->oldbuttons = pmove.oldbuttons;
	to->stamina = pmove.stamina;
	to->rampoff = pmove.rampoff;
	to->rampcontact = pmove.rampcontact;
	to->boardcount = pmove.boardcount;
	to->srcladder = pmove.srcladder;
	VectorCopy(pmove.srcladdernormal, to->srcladdernormal);
	VectorCopy(pmove.portaloffset, to->portaloffset);
	to->landticks = pmove.landticks;
	to->waterjumpremaining = pmove.waterjumpremaining;
	Vector2Copy(pmove.waterjumpdir, to->waterjumpdir);
	to->agwaterjump = pmove.agwaterjump;
	to->movekeys = pmove.movekeys;
	to->movelegs = pmove.movelegs;
}

void PMPlayer_Restore (const pmsourcestate_t *from)
{
	pmove.surfacefriction = from->surfacefriction;
	pmove.ducktime = from->ducktime;
	pmove.ducking = from->ducking;
	pmove.ducked = from->ducked;
	pmove.msec_carry = from->msec_carry;
	pmove.oldbuttons = from->oldbuttons;
	pmove.stamina = from->stamina;
	pmove.rampoff = from->rampoff;
	pmove.rampcontact = from->rampcontact;
	pmove.boardcount = from->boardcount;
	pmove.srcladder = from->srcladder;
	VectorCopy(from->srcladdernormal, pmove.srcladdernormal);
	VectorCopy(from->portaloffset, pmove.portaloffset);
	pmove.landticks = from->landticks;
	pmove.waterjumpremaining = from->waterjumpremaining;
	Vector2Copy(from->waterjumpdir, pmove.waterjumpdir);
	pmove.agwaterjump = from->agwaterjump;
	pmove.movekeys = from->movekeys;
	pmove.movelegs = from->movelegs;
}


/* --------------------------------------------------------------------------------------------- the player's box */

float PMPlayer_TallBox (void)
{
	return movevars.standheight > 0 ? movevars.standheight : 62;
}

float PMPlayer_LowBox (void)
{
	return movevars.duckheight > 0 ? movevars.duckheight : 45;
}

/* The width is the game's, the height the settings'. It cannot be read off the entity, which keeps the box of the last
 * command: for a crouched player that is the low one. The place of a player is where the feet are, so the box begins at 0. */
static void PMPlayer_SetBox (float height)
{
	VectorCopy(pmp->mins, pmove.player_mins);
	VectorCopy(pmp->maxs, pmove.player_maxs);
	pmove.player_mins[2] = 0;
	pmove.player_maxs[2] = height;
}

void PMPlayer_PutTallBox (void)
{
	PMPlayer_SetBox(PMPlayer_TallBox());
}

void PMPlayer_PutBox (void)
{
	PMPlayer_SetBox(pmove.ducked ? PMPlayer_LowBox() : PMPlayer_TallBox());
}

/* The game's box, for its width. One that does not begin at the feet comes from a model set after the size; once it is said. */
static void PMPlayer_TakeBox (void)
{
	VectorCopy(pmove.player_mins, pmp->mins);
	VectorCopy(pmove.player_maxs, pmp->maxs);
	if (!pmp->mins[2])
		return;
	if (!pmp->box_warned)
		Con_Printf(CON_WARNING "Source physics: player mins[2] is %g, not 0. The origin must be at the feet; using 0. Check that the mod's setsize runs AFTER its setmodel.\n", pmp->mins[2]);
	pmp->box_warned = true;
	pmp->mins[2] = 0;
}

/* The client: the posture is not sent, only the size of the box after the server's last command. If the server put the player
 * down or up by itself (a loaded place), the client's own stored posture is wrong from then on, so the box decides.
 * While a crouch is on its way both sides have the tall box, and nothing is changed. */
void PMPlayer_FollowServer (pmsourcestate_t *s, const vec3_t mins, const vec3_t maxs, float servereye)
{
	const float height = maxs[2] - mins[2];
	const float talleye = movevars.viewheight > 0 ? movevars.viewheight : PMP_TALL_EYE;
	qboolean low;

	if (movevars.physicsmode == PHYSMODE_AG)
	{	/* GoldSrc: the place is the middle of the box, 72 high or 36 */
		low = mins[2] == -18 && maxs[2] == 18;
		if (!low && !(mins[2] == -36 && maxs[2] == 36))
			return;
	}
	else if (movevars.physicsmode == PHYSMODE_SOURCE && !mins[2])
	{
		low = fabs(height - PMPlayer_LowBox()) < 0.5f;
		if (!low && fabs(height - PMPlayer_TallBox()) >= 0.5f)
			return;
		/* A tall box although this side is down and holds the key: either the server is still on the way down, then its eye
		 * has already sunk, or it put the player up. */
		if (!low && s->ducked && (s->oldbuttons & BUTTON_DUCK) && servereye < talleye - 0.5f)
			return;
	}
	else
		return;
	if (!!s->ducked == low)
		return;
	s->ducked = low;
	s->ducking = false;
	s->ducktime = 0;
}


/* ---------------------------------------------------------------------------- questions between two commands */

/* By the posture alone, without a look at the ceiling: for the pictures between two ticks. */
float PMPlayer_PostureEye (void)
{
	return PMMover_PostureEye();
}

/* What the keys ask for in the next tick, u/s. For the TAS help. */
float PMPlayer_KeySpeed (const pmsourcestate_t *state, qboolean onground, float forward, float side, int buttons)
{
	return PMMover_KeySpeed(state, onground, forward, side, buttons);
}

/* The eye above feet that are drawn smoothly, below a ceiling that stays where it is in the world. */
float PMPlayer_DrawnEye (float eye, float ceiling, float feet)
{
	return max(0, min(eye, ceiling - feet));
}


/* -------------------------------------------------------------------------------------------------- one command */

/* How the player's box meets the map. Recordings hold every step to the last bit, so each number keeps the state of the
 * collision code it was made with; whoever else sweeps a box gets the usual one, hence the switches go back at the end.
 * All new numbers have the newest state of everything, and the player's own brush test as long as pm_fixrampbugs is 2.
 * That setting must not be lost here: without it every run would differ a little, and nothing would say so. */
static void PMPlayer_Sweeps (qboolean on)
{
	const int number = movevars.sourceversion;

	bih_sourceclip = on && movevars.fixrampbugs >= 2;	/* the player's own test against brushes */
	bih_phybrushes = on && number >= 7;		/* a prop's shape is a set of solid pieces */
	bih_phyfix = on && number >= 9;			/* and read right when it has very many points */
	bih_vphys = on && number >= 15;			/* moving entities with such a shape use it */
	bih_vphysmdl = on && number >= 17;		/* prop models too */
	bih_oldwind = on && number < 13;		/* terrain wound the old way */
	bih_oldbevel = on && number < 16;		/* slanted edges of far brushes a little off */
	bih_oldscale = on && number < 19;		/* scaled props as large as without the scale */
	bih_exact = on && PMSRC_IS_EXACT(number);	/* Patch 3087: the edges of ramps */
	if (on)
		pmp->sweeps = (bih_sourceclip ? PMSWEEP_BRUSH : 0) |
			(bih_phybrushes && bih_phyfix && bih_vphys && bih_vphysmdl &&
			!bih_oldwind && !bih_oldbevel && !bih_oldscale ? PMSWEEP_NEWEST : 0);
}

/* Commands are as long as the player's pictures, ticks are as long as pm_ticrate says. So a command runs as many whole ticks
 * as fit into it and what was left before, often none, and the rest waits in pmove.msec_carry for the next. */
void PMPlayer_Command (float gamespeed)
{
	const float tick = movevars.ticrate < 0.001f ? 0.015f : movevars.ticrate;
	float left;
	int ticks = 0;
	pmmover_t mover;

	if (!PMSRC_IS_NEW(movevars.sourceversion))
	{	/* Nobody should come this far with it: servers, clients and recordings are asked before (PMSRC_KNOWN). Any other
		 * movement in its place would be a lie, so the player stands. */
		static qboolean said;
		if (!said && Sys_IsMainThread())
		{
			said = true;
			Con_Printf(CON_WARNING "Movement %i is not in this build, only %i to %i are. Players stand still.\n", movevars.sourceversion, PMSRC_OLDMOVER+1, PMSRC_VERSION);
		}
		pmove.ticksrun = 0;
		pmove.tickused = tick;
		return;
	}

	VectorSet(pmove.gravitydir, 0, 0, -1);		/* down is down */
	pmp->tick = tick;
	pmp->surfed = false;
	PMPlayer_Sweeps(true);
	if (!PMMover_KeyRules())
	{	/* what ahop remembers is nothing to another kind of play, or to the next map */
		pmove.movekeys = 0;
		pmove.movelegs = 0;
	}
	if (pmove.surfacefriction <= 0)
		pmove.surfacefriction = 1;
	PMPlayer_TakeBox();
	PMPlayer_PutBox();
	pmove.numtouch = 0;
	PMMover_Begin(&mover, tick, pmp->mins, pmp->maxs);

	for (left = pmove.msec_carry + pmove.cmd.msec * 0.001f * gamespeed; left + PMP_TICK_SLACK >= tick; left -= tick)
	{
		if (ticks == PMP_MAX_TICKS)
		{
			left = 0;
			break;
		}
		ticks++;
		PMMover_Tick(&mover);
	}
	pmove.msec_carry = max(0, left);

	/* The clock of a run counts these: they do not depend on how often the server or the client draws. Frozen, dead and flying
	 * players use them up as well; what that means for a run is the game code's affair. */
	pmove.ticksrun = ticks;
	pmove.tickused = tick;
	pmove.surfing = pmp->surfed;

	PMPlayer_PutBox();		/* the game code gives the entity this size */
	PMMover_PutEye(&mover);
	PMPlayer_Sweeps(false);
}


/* ---------------------------------------------------------------------------------------------------- start-up */

static void PMPlayer_SelfTest_f (void)
{
	pmtest.failed = 0;
	Con_Printf("^5pm_selftest^7\n");
	Con_Printf("running config: mode=%i number=%i accel=%g airaccel=%g fric=%g stop=%g grav=%g jump=%g aircap=%g\n", movevars.physicsmode, movevars.sourceversion,
		movevars.accelerate, movevars.airaccelerate, movevars.friction, movevars.stopspeed, movevars.gravity, movevars.jumpvelocity, movevars.maxairspeed);
	PMPlayer_SelfTest();
	pmtest.failed += PMMover_SelfTest(!strcmp(Cmd_Argv(1), "record"));	/* Patch 3042: the new movement, against its recorded results */
	if (pmtest.failed)
		Con_Printf("^1%i check(s) FAILED^7\n", pmtest.failed);
	else
		Con_Printf("^2all checks passed^7\n");
}

void PMPlayer_Init (void)
{
	Cvar_Register(&pm_jumpzdebug, "Movement debugging");
	Cmd_AddCommandD("pm_selftest", PMPlayer_SelfTest_f, "Testing: checks the player's movement and what belongs to it. Works without a map.");
}
