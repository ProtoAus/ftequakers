/* Copyright (C) 2026 FTESurf contributors. SPDX-License-Identifier: GPL-2.0-or-later */
/*
pm_mover.c - Patch 3042: joins the player mover (mover.h) to the engine.

The mover knows no pmove, no physents and no settings. This file turns the settings of the map into its rules, a
command and the triggers into its input, the stored player into its state and back, and the collision of pmovetst.c into
the four questions it may ask. Afterwards it tells the observers what the report says: boards, touches, the crash sound,
the TAS notes and the prints. It decides nothing about movement itself.

PMPlayer_Command runs the ticks and calls PMMover_Tick once for each when movevars.sourceversion is a number of the new
mover (pmove.h, PMSRC_IS_NEW).

The player is read from pmove at the start of every tick and written back at its end, so the stored form is all that
passes from one tick to the next: a command of three ticks and three commands of one tick give the same bits.
*/

#include "quakedef.h"
#include "pm_mover.h"
#include "pm_player.h"
#include <stddef.h>
#include "pm_ag.h"
#include "com_bih_ts.h"
#include "pm_thread.h"

extern cvar_t pm_dispprobe, pm_ladderprobe;	/* common.c */
void BIH_ProbeReport (const trace_t *t, const char *tag);	/* com_bih.c */
void PM_AddTouchedEnt (int num);

/* How the stored player counts a change of posture: ducktime starts at 1000 ms and runs down, whatever the change takes. */
#define PMM_CLOCK_MS			1000.0f

/* "Surfing" to the HUD begins on faces a little steeper still than what counts as a ramp to it (PMPLAYER_RAMP_LOW). */
#define PMM_SURF_LOW			0.05f


/* ------------------------------------------------------------------------------------------------- the rules */

static float PMMover_Or (float value, float otherwise)
{
	return value > 0 ? value : otherwise;
}

qboolean PMMover_Flies (int pm_type)
{
	return pm_type == PM_SPECTATOR || pm_type == PM_OLD_SPECTATOR || pm_type == PM_FLY || pm_type == PM_6DOF;
}

/* pm_fixslopes: 0 none (HL2), 2 standard, 2.5 Trick, 3 ahop */
static qboolean PMMover_Ahop (void)
{
	return !PM_ProfileHL2(movevars.profilekind) && movevars.fixslopes >= 3;
}

/* The settings of this kind of play. Settings that are 0 for "the usual" are translated here. */
static void PMMover_Rules (mover_rules_t *r, float tick, float width)
{
	const qboolean hl2 = PM_ProfileHL2(movevars.profilekind);
	const qboolean ahop = PMMover_Ahop();
	const qboolean surf = PMSRC_PLAY(movevars.sourceversion) >= 24;
	float scale = movevars.viewscale;

	memset(r, 0, sizeof(*r));
	r->tick_s = tick;
	r->gravity = movevars.gravity;
	r->gravity_factor = movevars.entgravity ? movevars.entgravity : 1;
	r->gravity_parts = 2;

	r->top_speed = PMMover_Or(movevars.maxspeed, 250);
	r->axis_speed_max = PMMover_Or(movevars.maxvelocity, 3500);
	r->ground_accel = movevars.accelerate;
	r->air_accel = movevars.airaccelerate;
	r->air_wish_limit = movevars.maxairspeed;
	r->friction = movevars.friction;
	r->stop_speed = movevars.stopspeed;
	r->walk_min_speed = 1;
	r->crouch_speed_share = PMMover_Or(movevars.duckspeed, 0.34f);
	r->speed_key_factor = PMMover_Or(movevars.walkspeed, 1);
	if (hl2)
	{
		r->speed_key = MOVER_SPEED_KEY_FASTER_UPRIGHT;
		r->speed_key_factor *= 320.0f / 190.0f;
	}
	else
		r->speed_key = r->speed_key_factor > 1 ? MOVER_SPEED_KEY_FASTER : MOVER_SPEED_KEY_SLOWER;

	r->rising_grip = 0.25f;
	r->keep_air_grip = surf || ahop;
	r->crouch_weakens_air_keys = surf;
	r->crouch_sees_props = movevars.crouchroom > 0;

	r->box_width = width;
	r->height_stand = PMMover_Or(movevars.standheight, 62);
	r->height_crouch = min(PMMover_Or(movevars.duckheight, 45), r->height_stand);
	r->eye_stand = PMMover_Or(movevars.viewheight, 64);
	r->eye_crouch = PMMover_Or(movevars.duckviewheight, 47);
	r->eye_head_room = 12;
	if (!(scale > 0 && scale <= 1))
		scale = 0.5f;
	r->crouch_feet_up = scale * (r->height_stand - r->height_crouch);
	r->crouch_down_ms = 400;
	r->crouch_up_ms = 200;

	r->jump_speed = movevars.jumpvelocity;
	r->even_jumps = movevars.normalizejump != 0;
	if (hl2)
		r->jump_push = movevars.profilekind == PMPROFILE_HL2PRE ? MOVER_JUMP_PUSH_UNLIMITED : MOVER_JUMP_PUSH_LIMITED;
	else
		r->jump_push = ahop ? MOVER_JUMP_PUSH_LIMITED : MOVER_JUMP_PUSH_NONE;
	r->jump_push_small = 0.1f;
	r->jump_push_large = 0.5f;
	r->no_jump_getting_up = ahop;
	r->hold_to_jump = !!movevars.autobunny;
	r->tired_mode = (int)movevars.stamina;
	r->tired_jump_cost = movevars.staminajumpcost;
	r->tired_recovery = movevars.staminarecovery;

	if (ahop)
		r->landing = MOVER_LANDING_AHOP;
	else if (movevars.fixslopes > 2)
		r->landing = MOVER_LANDING_TRICK;
	else if (movevars.fixslopes >= 2)
		r->landing = surf ? MOVER_LANDING_SURF : MOVER_LANDING_STANDARD;
	else
		r->landing = MOVER_LANDING_PLAIN;
	r->floor_steepness = PMMover_Or(movevars.standablenormal, 0.7f);
	r->floor_gap = PMMover_Or(movevars.groundtracedist, 2);
	r->leave_speed = 140;
	r->step_height = movevars.stepheight;
	r->ledge_help = movevars.snaptoground || movevars.groundquadrants;
	/* The numbers up to 30 keep the old decision, except the trial that had it first. */
	r->check_lip = (movevars.sourceversion == PMSRC_TRIAL_LIP || PMSRC_IS_EXACT(movevars.sourceversion)) && r->landing == MOVER_LANDING_SURF;
	r->exact = PMSRC_IS_EXACT(movevars.sourceversion);

	r->slides = movevars.slide || (pmove.momslide & PMSLIDE_ACTIVE);	/* the setting is about brushes; an area always acts */
	r->slide_hold_reach = 64;

	r->max_contacts = bound(4, (int)movevars.bumpcount, MOVER_MAX_CONTACTS);
	r->ramp_recovery = movevars.fixrampbugs != 0;
	r->free_step = 1;
	r->free_reach = 16;

	r->sink_speed = movevars.watersinkspeed;
	r->water_speed_share = 0.8f;
	r->water_rise_speed = r->slime_rise_speed = r->lava_rise_speed = 50;
	r->climb_out_reach = 24;
	r->climb_out_max_fall = 180;
	r->climb_out_speed = 256;
	r->climb_out_flat_speed = 50;
	r->climb_out_time_s = 2;

	r->ladder_speed = 200;
	r->ladder_catch_reach = movevars.ladders ? 2 : 0;
	r->ladder_hold_reach = movevars.ladders ? 10 : 0;
	r->ladder_dampen = movevars.ladderdampen;
	r->ladder_angle = movevars.ladderangle;
	r->ladder_jump_speed = 270;
	r->ladder_crouch_share = 0.34f;

	/* Free flight goes by the top speed of the player, never by the walk key's setting. Only noclip and watching can be soft. */
	r->fly_speed = PMMover_Or(movevars.noclipspeed, 4) * r->top_speed;
	r->fly_fast_factor = 2;
	if ((pmove.pm_type == PM_SPECTATOR || pmove.pm_type == PM_OLD_SPECTATOR) && movevars.noclipsmooth &&
		(pmove.cmd.buttons & BUTTON_NOCLIP_SMOOTH))
		r->fly_smooth_s = PMMover_Or(movevars.noclipsmoothtau, 0.055f);

	if (ahop)	/* what a jump does to the keys and the legs; for everybody else these are 0 */
	{
		r->jump_drops_keys = 1;
		r->jump_drops_from_speed = 50;
		r->back_key_memory = 2;
		r->jump_lifts_legs_ms = 510;
		r->speed_key_new_press = 1;
	}
}

/* The walk key of the new ahop (+walk, BUTTON_WALK). No other kind of play has it, and none is sent or stores its bit. */
qboolean PMMover_WalkKey (void)
{
	return movevars.walkkeyspeed > 0 && PMMover_KeyRules();
}

int PMMover_PackButtons (quint64_t buttons)
{
	return ((buttons & BUTTON_JUMP) ? 1 : 0) | ((buttons & BUTTON_DUCK) ? 2 : 0) | ((buttons & BUTTON_SPEED) ? 4 : 0) |
		((buttons & BUTTON_WALK) && PMMover_WalkKey() ? 8 : 0);
}

int PMMover_UnpackButtons (int packed)
{
	return ((packed & 1) ? BUTTON_JUMP : 0) | ((packed & 2) ? BUTTON_DUCK : 0) | ((packed & 4) ? BUTTON_SPEED : 0) |
		((packed & 8) && PMMover_WalkKey() ? BUTTON_WALK : 0);
}

/* Has this map any of that? The stored form of it (pmove.h, PMKEYS_*) is 0 where it has not. */
qboolean PMMover_KeyRules (void)
{
	return movevars.physicsmode == PHYSMODE_SOURCE && PMSRC_IS_NEW(movevars.sourceversion) && PMMover_Ahop();
}

/* The ticks until the legs come down: the time counts down by a tick, and what is not above 0.01 ms is over. */
static int PMMover_LegTicks (float ms, float tick_ms)
{
	int n = 0;
	while (ms > 0.01f && n < 255)
	{
		ms -= tick_ms;
		n++;
	}
	return n;
}

static float PMMover_TickMs (void)
{
	return (movevars.ticrate < 0.001f ? 0.015f : movevars.ticrate) * 1000;
}

int PMMover_KeysToWire (int keys, float legs)
{
	if (!PMMover_KeyRules())
		return 0;
	return PMKEYS_WIREON | (keys & PMKEYS_ALL) | PMMover_LegTicks(legs, PMMover_TickMs()) << PMKEYS_WIRELEGS;
}

void PMMover_KeysFromWire (int wire, int *keys, float *legs)
{
	const float tick_ms = PMMover_TickMs();
	const int ticks = (wire >> PMKEYS_WIRELEGS) & 255;

	*keys = wire & PMKEYS_ALL;
	if (PMMover_LegTicks(*legs, tick_ms) != ticks)	/* the same number is the same thing: keep the bits */
		*legs = ticks * tick_ms;
}


/* ------------------------------------------------------------------------------------- the player, in and out */

static void PMMover_LoadKeys (mover_state_t *s, const mover_rules_t *r, int keys, float legs)
{
	s->dropped = ((keys & PMKEYS_FORWARD) ? MOVER_KEY_FORWARD : 0) | ((keys & PMKEYS_BACK) ? MOVER_KEY_BACK : 0) |
		((keys & PMKEYS_LEFT) ? MOVER_KEY_LEFT : 0) | ((keys & PMKEYS_RIGHT) ? MOVER_KEY_RIGHT : 0);
	s->back_left = min((keys >> PMKEYS_MEMORY) & 3, r->back_key_memory);
	s->speed_on = (keys & PMKEYS_SPEEDON) != 0;
	if (keys & PMKEYS_SPEEDHELD)
		s->held |= MOVER_KEY_SPEED;
	s->from_jump = (keys & PMKEYS_JUMPED) != 0;
	s->up_from_air = (keys & PMKEYS_AIRSTAND) != 0;
	s->legs_ms = bound(0, legs, r->jump_lifts_legs_ms);
}

/* The posture from its stored form. While it changes, the DUCK bit of oldbuttons says which way. */
static void PMMover_LoadPosture (mover_state_t *s, const mover_rules_t *r, qboolean ducked, qboolean ducking, float ducktime, int oldbuttons)
{
	const float spent = PMM_CLOCK_MS - ducktime;

	s->low_box = !!ducked;
	if (ducking && (oldbuttons & BUTTON_DUCK))
	{
		s->crouch = MOVER_CROUCH_GOING_DOWN;
		s->crouch_ms = max(0, r->crouch_down_ms - spent);
	}
	else if (ducking)
	{
		s->crouch = MOVER_CROUCH_GETTING_UP;
		s->crouch_ms = max(0, r->crouch_up_ms - spent);
	}
	else if (ducked)
	{
		s->crouch = MOVER_CROUCH_DOWN;
		s->crouch_ms = ducktime > 0 ? r->crouch_up_ms : 0;	/* wants up, has no room */
	}
	else
		s->crouch = MOVER_CROUCH_STANDING;
}

/* The walk key of the new ahop, as measured in Momentum. Once a tick, before the mover gets it. While it acts, the top speed is
 * lower and nothing else changes. It acts while it is held, no new press needed, unless the sprint acts, or the player is on a
 * floor and goes down or is crouched. Whoever acts first goes on: a sprint pressed while walking is used up, and a new press
 * alone brings it. Both in one tick: the sprint.
 * walk_on: in, of the tick before; out, of this one. */
static void PMMover_Walk (mover_state_t *s, const mover_input_t *in, mover_rules_t *r, qboolean key, int *walk_on)
{
	mover_state_t ask;
	mover_input_t asked = *in;

	if (!PMMover_WalkKey())
	{
		*walk_on = false;
		return;
	}
	if (*walk_on && (in->keys & MOVER_KEY_SPEED))
		s->held |= MOVER_KEY_SPEED;
	ask = *s;
	Mover_KeysBegin(&ask, &asked, r);	/* whether the sprint will act is for the mover to say */
	*walk_on = key && !(MOVER_ACTIVE_KEYS(&asked) & MOVER_KEY_SPEED) &&
		(!s->on_floor || s->crouch == MOVER_CROUCH_STANDING || s->crouch == MOVER_CROUCH_GETTING_UP);
	r->top_speed = PMMover_Or(movevars.maxspeed, 250) * (*walk_on ? movevars.walkkeyspeed : 1);
}

float PMMover_TopSpeed (int keys)
{
	mover_rules_t r;

	if (!PMMover_KeyRules())
		return 0;
	PMMover_Rules(&r, PMMover_TickMs() * 0.001f, 32);
	return r.top_speed * ((keys & PMKEYS_SPEEDON) ? r.speed_key_factor : (keys & PMKEYS_WALKON) ? movevars.walkkeyspeed : 1);
}

/* For the TAS help, which reckons a tick before it runs (mover.h, 41): takes out of this input what the player's next tick will
   not act on after a jump, and says whether the crouch counts as held because the legs are drawn up. Nothing on other maps. */
qboolean PMMover_KeysThatAct (const pmsourcestate_t *state, qboolean onground, float *forward, float *side, int *buttons)
{
	mover_rules_t r;
	mover_state_t s;
	mover_input_t in;
	int walk_on = (state->movekeys & PMKEYS_WALKON) != 0;

	if (!PMMover_KeyRules())
		return false;
	PMMover_Rules(&r, movevars.ticrate > 0 ? movevars.ticrate : 0.015f, 32);
	memset(&s, 0, sizeof(s));
	s.on_floor = s.began_on_floor = !!onground;
	PMMover_LoadPosture(&s, &r, state->ducked, state->ducking, state->ducktime, state->oldbuttons);
	s.began_low_box = s.low_box;
	PMMover_LoadKeys(&s, &r, state->movekeys, state->movelegs);
	memset(&in, 0, sizeof(in));
	in.forward = *forward;
	in.side = *side;
	in.keys = ((*buttons & BUTTON_JUMP) ? MOVER_KEY_JUMP : 0) | ((*buttons & BUTTON_DUCK) ? MOVER_KEY_CROUCH : 0) | ((*buttons & BUTTON_SPEED) ? MOVER_KEY_SPEED : 0);
	PMMover_Walk(&s, &in, &r, (*buttons & BUTTON_WALK) != 0, &walk_on);
	Mover_KeysBegin(&s, &in, &r);
	if ((in.forbid & MOVER_KEY_FORWARD) && *forward > 0)
		*forward = 0;
	if ((in.forbid & MOVER_KEY_BACK) && *forward < 0)
		*forward = 0;
	if ((in.forbid & MOVER_KEY_LEFT) && *side < 0)
		*side = 0;
	if ((in.forbid & MOVER_KEY_RIGHT) && *side > 0)
		*side = 0;
	if (in.forbid & MOVER_KEY_SPEED)
		*buttons &= ~BUTTON_SPEED;
	if (!walk_on)
		*buttons &= ~BUTTON_WALK;
	return !onground && s.legs_ms > 0;
}

static void PMMover_Load (pmmover_t *m)
{
	mover_state_t *s = &m->state;
	const mover_rules_t *r = &m->rules;
	int i;

	memset(s, 0, sizeof(*s));
	for (i = 0; i < 3; i++)
	{	/* a broken place is ours to mend; the mover sees to the speed */
		if (IS_NAN(pmove.origin[i]))
			pmove.origin[i] = 0;
	}
	VectorCopy(pmove.origin, s->origin);
	VectorCopy(pmove.velocity, s->velocity);
	s->on_floor = !!pmove.onground;
	s->floor_ent = s->on_floor ? pmove.groundent : MOVER_NO_ENT;
	s->grip = pmove.surfacefriction;

	PMMover_LoadPosture(s, r, pmove.ducked, pmove.ducking, pmove.ducktime, pmove.oldbuttons);
	if (pmove.oldbuttons & BUTTON_JUMP)
		s->held |= MOVER_KEY_JUMP;
	if (pmove.oldbuttons & BUTTON_DUCK)
		s->held |= MOVER_KEY_CROUCH;
	s->tired_ms = pmove.stamina;

	s->on_ladder = pmove.srcladder && movevars.ladders;
	VectorCopy(pmove.srcladdernormal, s->ladder_normal);
	s->ticks_since_landing = bound(0, pmove.landticks, MOVER_LANDING_TICKS_MAX);

	if (r->jump_drops_keys)
		PMMover_LoadKeys(s, r, pmove.movekeys, pmove.movelegs);
	m->walk_on = (pmove.movekeys & PMKEYS_WALKON) != 0;

	/* The stored form of a climb is the push itself. */
	s->climb_out_s = max(0, pmove.waterjumpremaining);
	for (i = 0; i < 2; i++)
		s->climb_out_dir[i] = pmove.waterjumpdir[i] / r->climb_out_flat_speed;
}

static void PMMover_Store (const pmmover_t *m, const vec2_t olddir)
{
	const mover_state_t *s = &m->state;
	const mover_rules_t *r = &m->rules;
	int i;

	VectorCopy(s->origin, pmove.origin);
	VectorCopy(s->velocity, pmove.velocity);
	pmove.onground = !!s->on_floor;
	if (s->on_floor)
		pmove.groundent = bound(0, s->floor_ent, max(0, pmove.numphysent - 1));
	VectorCopy(s->floor_normal, pmove.groundnormal);
	pmove.surfacefriction = s->grip;

	pmove.oldbuttons &= ~(BUTTON_JUMP | BUTTON_DUCK);
	if (s->held & MOVER_KEY_JUMP)
		pmove.oldbuttons |= BUTTON_JUMP;
	if (s->held & MOVER_KEY_CROUCH)
		pmove.oldbuttons |= BUTTON_DUCK;

	pmove.ducked = !!s->low_box;
	pmove.ducking = false;
	pmove.ducktime = 0;
	switch (s->crouch)
	{
	case MOVER_CROUCH_GOING_DOWN:
		pmove.ducking = true;
		pmove.ducktime = PMM_CLOCK_MS - (r->crouch_down_ms - s->crouch_ms);
		pmove.oldbuttons |= BUTTON_DUCK;
		break;
	case MOVER_CROUCH_GETTING_UP:
		pmove.ducking = true;
		pmove.ducktime = PMM_CLOCK_MS - (r->crouch_up_ms - s->crouch_ms);
		pmove.oldbuttons &= ~BUTTON_DUCK;
		break;
	case MOVER_CROUCH_DOWN:
		if (s->crouch_ms > 0)
			pmove.ducktime = PMM_CLOCK_MS;
		break;
	case MOVER_CROUCH_STANDING:
		break;
	}
	pmove.stamina = s->tired_ms;

	pmove.srcladder = !!s->on_ladder;
	VectorCopy(s->ladder_normal, pmove.srcladdernormal);
	/* The mover counts no further than its own limit; the stored count goes on to today's (a cleared state starts there). */
	if (s->ticks_since_landing < MOVER_LANDING_TICKS_MAX || pmove.landticks < MOVER_LANDING_TICKS_MAX)
		pmove.landticks = s->ticks_since_landing;
	else if (pmove.landticks < PMLIM_LANDMAX)
		pmove.landticks++;

	pmove.movekeys = 0;
	pmove.movelegs = 0;
	if (r->jump_drops_keys)
	{
		pmove.movekeys = ((s->dropped & MOVER_KEY_FORWARD) ? PMKEYS_FORWARD : 0) | ((s->dropped & MOVER_KEY_BACK) ? PMKEYS_BACK : 0) |
			((s->dropped & MOVER_KEY_LEFT) ? PMKEYS_LEFT : 0) | ((s->dropped & MOVER_KEY_RIGHT) ? PMKEYS_RIGHT : 0) |
			bound(0, s->back_left, 3) << PMKEYS_MEMORY |
			(s->speed_on ? PMKEYS_SPEEDON : 0) | ((s->held & MOVER_KEY_SPEED) ? PMKEYS_SPEEDHELD : 0) |
			(s->from_jump ? PMKEYS_JUMPED : 0) | (s->up_from_air ? PMKEYS_AIRSTAND : 0) |
			(m->walk_on ? PMKEYS_WALKON : 0);
		pmove.movelegs = s->legs_ms;
	}

	pmove.waterjumpremaining = s->climb_out_s;
	for (i = 0; i < 2; i++)
		if (s->climb_out_dir[i] != olddir[i])	/* a climb that goes on keeps its bits */
			pmove.waterjumpdir[i] = s->climb_out_dir[i] * r->climb_out_flat_speed;
}


/* ------------------------------------------------------------------------------------------------- the input */

static unsigned PMMover_Forbidden (int limits)
{
	unsigned keys = 0;
	if (limits & PMLIM_FORWARD)	keys |= MOVER_KEY_FORWARD;
	if (limits & PMLIM_BACK)	keys |= MOVER_KEY_BACK;
	if (limits & PMLIM_LEFT)	keys |= MOVER_KEY_LEFT;
	if (limits & PMLIM_RIGHT)	keys |= MOVER_KEY_RIGHT;
	if (limits & PMLIM_JUMP)	keys |= MOVER_KEY_JUMP;
	if (limits & PMLIM_CROUCH)	keys |= MOVER_KEY_CROUCH;
	if (limits & PMLIM_SPRINT)	keys |= MOVER_KEY_SPEED;
	return keys;
}

static int PMMover_SlideFlags (int flags)
{
	if (!(flags & PMSLIDE_ACTIVE))
		return 0;
	return MOVER_SLIDE_ON |
		((flags & PMSLIDE_STAYON) ? MOVER_SLIDE_HOLD : 0) |
		((flags & PMSLIDE_ALLOWJUMP) ? MOVER_SLIDE_JUMP : 0) |
		((flags & PMSLIDE_NOGRAVITY) ? MOVER_SLIDE_NO_GRAVITY : 0);
}

static void PMMover_Input (mover_input_t *in)
{
	memset(in, 0, sizeof(*in));
	in->forward = pmove.cmd.forwardmove;
	in->side = pmove.cmd.sidemove;
	in->up = pmove.cmd.upmove;
	if (pmove.cmd.buttons & BUTTON_JUMP)
		in->keys |= MOVER_KEY_JUMP;
	if (pmove.cmd.buttons & BUTTON_DUCK)
		in->keys |= MOVER_KEY_CROUCH;
	if (pmove.cmd.buttons & BUTTON_SPEED)
		in->keys |= MOVER_KEY_SPEED;
	VectorCopy(pmove.angles, in->view);
	VectorCopy(pmove.basevelocity, in->carry);

	switch (pmove.pm_type)
	{
	case PM_DEAD:
		in->kind = MOVER_KIND_DEAD;
		break;
	case PM_NONE:
	case PM_FREEZE:
		in->kind = MOVER_KIND_FROZEN;
		break;
	default:
		in->kind = MOVER_KIND_WALKING;
		break;
	}
	if (pmove.pm_type == PM_NORMAL)
	{	/* the triggers of the last command's touches hold a walking player only */
		in->forbid = PMMover_Forbidden(pmove.momlimit);
		if (pmove.momlimit & PMLIM_BHOP)
			in->hop_wait_s = pmove.momcool;
		in->slide_area = PMMover_SlideFlags(pmove.momslide);
	}
}


/* ------------------------------------------------------------------------------------------------- the world */

static void PMMover_SetBox (const mover_box_t *box)
{
	VectorCopy(box->mins, pmove.player_mins);
	VectorCopy(box->maxs, pmove.player_maxs);
}

static int PMMover_Contents (unsigned int c)
{
	int out = 0;
	if (c & FTECONTENTS_WATER)
		out |= MOVER_CONTENTS_WATER;
	if (c & FTECONTENTS_SLIME)
		out |= MOVER_CONTENTS_SLIME;
	if (c & FTECONTENTS_LAVA)
		out |= MOVER_CONTENTS_LAVA;
	if (c & FTECONTENTS_LADDER)
		out |= MOVER_CONTENTS_LADDER;
	if (c & MASK_PLAYERSOLID)
		out |= MOVER_CONTENTS_SOLID;
	return out;
}

static void PMMover_Nothing (const vec3_t end, mover_hit_t *out)
{
	memset(out, 0, sizeof(*out));
	out->share = 1;
	VectorCopy(end, out->end);
	out->ent = MOVER_NO_ENT;
}

static void PMMover_Inside (const vec3_t from, int ent, qboolean allthrough, mover_hit_t *out)
{
	memset(out, 0, sizeof(*out));
	VectorCopy(from, out->end);
	out->ent = ent >= 0 ? ent : 0;
	out->contents = MOVER_CONTENTS_SOLID;
	out->began_inside = 1;
	out->stayed_inside = allthrough;
}

static void PMMover_Answer (const trace_t *tr, const vec3_t from, const vec3_t to, mover_hit_t *out)
{
	float length;

	if (tr->startsolid || tr->allsolid)
	{	/* the plane of such a trace means nothing */
		PMMover_Inside(from, tr->entnum, tr->allsolid, out);
		return;
	}
	if (!(tr->fraction < 1))
	{
		PMMover_Nothing(to, out);
		return;
	}
	length = DotProduct(tr->plane.normal, tr->plane.normal);
	if (!(fabs(length - 1) < 0.01f) || !isfinite(tr->endpos[0] + tr->endpos[1] + tr->endpos[2]))
	{	/* no face: nothing the mover could go by */
		PMMover_Inside(from, tr->entnum, false, out);
		return;
	}
	memset(out, 0, sizeof(*out));
	out->share = bound(0, tr->fraction, 1);
	VectorCopy(tr->endpos, out->end);
	VectorCopy(tr->plane.normal, out->normal);
	out->plane_dist = tr->plane.dist;
	out->ent = tr->entnum >= 0 ? tr->entnum : 0;
	out->contents = PMMover_Contents(tr->contents);
	if (movevars.slide && out->ent > 0 && out->ent < pmove.numphysent)
		out->slide = PMMover_SlideFlags(pmove.physents[out->ent].slideflags);
}

/* Room for the present box? pmove.safeorigin, where a player goes back to when a portal closes on them, is written by
 * the engine's test and is meant for the place where the tick began: other questions leave it alone. */
static qboolean PMMover_Room (const vec3_t at)
{
	vec3_t place, safe;
	const qboolean known = pmove.safeorigin_known, start = VectorCompare(at, pmove.origin);
	qboolean room;

	VectorCopy(at, place);
	VectorCopy(pmove.safeorigin, safe);
	room = PM_TestPlayerPosition(place, false);
	if (!start)
	{
		VectorCopy(safe, pmove.safeorigin);
		pmove.safeorigin_known = known;
	}
	return room;
}

/* The end of a sweep through triangles can lie inside one of them although the way was free. */
static void PMMover_CheckEnd (const vec3_t from, mover_hit_t *out)
{
	if (!out->began_inside && out->share > 0 && !PMMover_Room(out->end))
		PMMover_Inside(from, out->ent, false, out);
}

/* Debug: what stops the player. 1 on a floor only, 2 anywhere and only what is new, 3 everything, 4 hard stops only. */
static void PMMover_ShowStop (const pmmover_t *m, const trace_t *tr, const vec3_t from)
{
	static vec3_t lastnormal;	/* the main thread's */
	static int lastplane, lastkind, held;
	static const void *lastmodel;
	const int mode = pm_dispprobe.ival;
	vec3_t turned;

	if (!mode || m->silent || !Sys_IsMainThread() || !(tr->fraction < 1 || tr->startsolid))
		return;
	if (mode < 2 && !m->state.on_floor)
		return;
	if (mode == 4 && tr->fraction >= 0.05f && !tr->startsolid)
		return;
	if (mode == 2 || mode == 4)
	{
		VectorSubtract(tr->plane.normal, lastnormal, turned);
		if (lastplane == bih_probe_plane && lastkind == bih_probe_kind && lastmodel == (const void*)bih_probe_model &&
			fabs(turned[0]) <= 0.001f && fabs(turned[1]) <= 0.001f && fabs(turned[2]) <= 0.001f)
		{
			held++;
			return;
		}
		if (held)
			Con_Printf("[dispprobe]   (the previous contact held %i more ticks)\n", held);
	}
	held = 0;
	lastplane = bih_probe_plane;
	lastkind = bih_probe_kind;
	lastmodel = (const void*)bih_probe_model;
	VectorCopy(tr->plane.normal, lastnormal);
	Con_Printf("[dispprobe] frac %.4f norm %.3f %.3f %.3f  ss %i as %i  onground %i  org %.1f %.1f %.1f -> %.1f %.1f %.1f\n",
		tr->fraction, tr->plane.normal[0], tr->plane.normal[1], tr->plane.normal[2], tr->startsolid, tr->allsolid,
		m->state.on_floor, from[0], from[1], from[2], tr->endpos[0], tr->endpos[1], tr->endpos[2]);
	BIH_ProbeReport(tr, "[dispprobe]");
}

/* The door code of pmove.c works on the global player. Lends it this one; the caller puts pmove.origin back. */
static void PMMover_Lend (const pmmover_t *m, const vec3_t origin, const vec3_t velocity, const float *view)
{
	VectorCopy(origin, pmove.origin);
	VectorCopy(velocity, pmove.velocity);
	VectorCopy(view, pmove.angles);
	pmove.onground = !!m->state.on_floor;
	pmove.viewheight = Mover_Eye(&m->state, &m->rules, NULL);
}

static trace_t PMMover_Trace (const vec3_t from, const vec3_t to)
{
	vec3_t a, b;
	VectorCopy(from, a);
	VectorCopy(to, b);
	return PM_PlayerTrace(a, b, MASK_PLAYERSOLID);
}

/* Would the way down lead through this door? Then it is no floor. A door that lets nobody pass now is one. */
static qboolean PMMover_WayDownOpen (const pmmover_t *m, physent_t *door, const vec3_t from, const vec3_t to)
{
	vec3_t origin, velocity, angles, eye, safe, a, b;
	const qboolean known = pmove.safeorigin_known;
	float took = 0;
	qboolean open;

	VectorCopy(pmove.origin, origin);
	VectorCopy(pmove.velocity, velocity);
	VectorCopy(pmove.angles, angles);
	VectorCopy(pmove.portaloffset, eye);
	VectorCopy(pmove.safeorigin, safe);
	PMMover_Lend(m, from, m->state.velocity, m->report.view);
	if (door->isportal == PM_PORTAL_CONTACT)
		open = PM_ContactPortalOpen(door);
	else
	{
		VectorCopy(from, a);
		VectorCopy(to, b);
		PM_PlayerTracePortals(a, b, MASK_PLAYERSOLID, &took);
		open = took > 0;
	}
	VectorCopy(origin, pmove.origin);
	VectorCopy(velocity, pmove.velocity);
	VectorCopy(angles, pmove.angles);
	VectorCopy(eye, pmove.portaloffset);
	VectorCopy(safe, pmove.safeorigin);
	pmove.safeorigin_known = known;
	return open;
}

static void PMMover_Sweep (void *ctx, const vec3_t from, const vec3_t to, const mover_box_t *box, int why, mover_hit_t *out)
{
	pmmover_t *m = ctx;
	/* down: a floor is looked for. An open door is no floor. A gun portal is the wall it is on to every other question. */
	const qboolean down = why == MOVER_WHY_FLOOR || (why == MOVER_WHY_STAIR && to[2] < from[2]);
	const qboolean whole = box->maxs[0] - box->mins[0] >= m->rules.box_width;
	trace_t tr;

	PMMover_SetBox(box);
	if (m->haveportals && why == MOVER_WHY_FLOOR)
	{
		if (whole)
			m->overdoor = false;
		else if (m->overdoor && VectorCompare(from, m->doorplace))
		{	/* a corner of the box that reaches past the opening must not find a floor there */
			PMMover_Nothing(to, out);
			return;
		}
	}

	tr = PMMover_Trace(from, to);
	if (m->haveportals && tr.fraction < 1 && !tr.startsolid && tr.entnum >= 0 && tr.entnum < pmove.numphysent &&
		pmove.physents[tr.entnum].isportal)
	{
		physent_t *pe = &pmove.physents[tr.entnum];
		if (down && PMMover_WayDownOpen(m, pe, from, to))
		{
			if (why == MOVER_WHY_FLOOR && whole)
			{
				m->overdoor = true;
				VectorCopy(from, m->doorplace);
			}
			PMMover_Nothing(to, out);
			return;
		}
		if (pe->isportal == PM_PORTAL_CONTACT)
		{
			pe->nonsolid = true;
			tr = PMMover_Trace(from, to);
			pe->nonsolid = false;
		}
	}
	PMMover_Answer(&tr, from, to, out);
	if (why == MOVER_WHY_MOVE)
	{
		PMMover_ShowStop(m, &tr, from);
		PMMover_CheckEnd(from, out);
	}
	else if (why == MOVER_WHY_WAY_OUT)
		PMMover_CheckEnd(from, out);
}

/* The carry turns with the view behind a door: the same turn that took the old view to the new one. */
static void PMMover_TurnCarry (float carry[3], const float oldview[3], const float newview[3])
{
	vec3_t oldaxis[3], newaxis[3], angles;
	float part[3];
	int i;

	if (!carry[0] && !carry[1] && !carry[2])
		return;
	VectorCopy(oldview, angles);
	AngleVectors(angles, oldaxis[0], oldaxis[1], oldaxis[2]);
	VectorCopy(newview, angles);
	AngleVectors(angles, newaxis[0], newaxis[1], newaxis[2]);
	for (i = 0; i < 3; i++)
		part[i] = DotProduct(carry, oldaxis[i]);
	for (i = 0; i < 3; i++)
		carry[i] = part[0] * newaxis[0][i] + part[1] * newaxis[1][i] + part[2] * newaxis[2][i];
}

static int PMMover_Through (void *ctx, mover_body_t *body, const vec3_t to, mover_hit_t *out)
{
	pmmover_t *m = ctx;
	vec3_t origin, from, end;
	float took = 0;
	trace_t tr;

	if (!m->haveportals)
	{
		PMMover_Sweep(ctx, body->origin, to, &body->box, MOVER_WHY_MOVE, out);
		return 0;
	}

	PMMover_SetBox(&body->box);
	VectorCopy(pmove.origin, origin);
	PMMover_Lend(m, body->origin, body->velocity, body->view);
	VectorCopy(body->origin, from);
	VectorCopy(to, end);
	tr = PM_PlayerTracePortals(from, end, MASK_PLAYERSOLID, &took);
	VectorCopy(origin, pmove.origin);
	if (took > 0)
	{	/* The engine has gone on behind the door with what was left of the way, up to the first thing there. That part is
		 * used up too; if something was hit, the mover meets it again with its next question. */
		VectorCopy(tr.endpos, body->origin);
		VectorCopy(pmove.velocity, body->velocity);
		PMMover_TurnCarry(body->carry, body->view, pmove.angles);
		VectorCopy(pmove.angles, body->view);
		PMMover_Nothing(body->origin, out);
		out->share = bound(0, took + (1 - took) * tr.fraction, 1);
		pmove.portalcrossings++;
		return 1;
	}
	PMMover_Answer(&tr, body->origin, to, out);
	PMMover_ShowStop(m, &tr, body->origin);
	PMMover_CheckEnd(body->origin, out);
	return 0;
}

static int PMMover_PointContents (void *ctx, const vec3_t point)
{
	vec3_t p;
	(void)ctx;
	VectorCopy(point, p);
	return PMMover_Contents(PM_PointContents(p));
}

static int PMMover_Fits (void *ctx, const vec3_t at, const mover_box_t *box)
{
	(void)ctx;
	PMMover_SetBox(box);
	return PMMover_Room(at);
}

void PMMover_Begin (pmmover_t *m, float tick, const vec3_t mins, const vec3_t maxs)
{
	memset(m, 0, sizeof(*m));
	PMMover_Rules(&m->rules, tick, maxs[0] - mins[0]);
	m->world.ctx = m;
	m->world.sweep = PMMover_Sweep;
	m->world.through = PMMover_Through;
	m->world.contents = PMMover_PointContents;
	m->world.fits = PMMover_Fits;
	m->haveportals = PM_AnyPortals();
}


/* --------------------------------------------------------------------------------------------- the observers */

/* The speed the player had on touching this thing, which the game lets it react to; NULL if no contact tells it. */
static const float *PMMover_TouchSpeed (const mover_report_t *rep, int ent)
{
	int i;
	for (i = 0; i < rep->contact_count; i++)
		if (rep->contact[i].hit.ent == ent)
			return rep->contact[i].before;
	return NULL;
}

static void PMMover_Tell (const pmmover_t *m)
{
	const mover_report_t *rep = &m->report;
	const mover_contact_t *c;
	const float steep = m->rules.floor_steepness;
	trace_t tr;
	vec3_t kept;
	float up;
	const float *speed;
	int i;

	for (i = 0; i < rep->contact_count; i++)
	{
		c = &rep->contact[i];
		if (!c->hit.normal[0] && !c->hit.normal[1] && !c->hit.normal[2])
			continue;	/* held inside something: no face */
		memset(&tr, 0, sizeof(tr));
		tr.fraction = c->hit.share;
		VectorCopy(c->hit.end, tr.endpos);
		VectorCopy(c->hit.normal, tr.plane.normal);
		tr.plane.dist = c->hit.plane_dist;
		tr.entnum = c->hit.ent;
		tr.startsolid = c->hit.began_inside;
		tr.allsolid = c->hit.stayed_inside;

		up = c->hit.normal[2];
		if (up > PMM_SURF_LOW && up < steep)
			PMPlayer_NoteSurfing();
		if (fabs(up) < PMPLAYER_RAMP_LOW || up < -steep)
			PMPlayer_NoteWall();
		if (fabs(up) >= PMPLAYER_RAMP_LOW && fabs(up) <= steep)
			PMPlayer_NoteRamp(&tr, c->before);
		if (!pmove.srcladder)
			PMPlayer_NoteKnock(&tr, c->before, c->after);
	}
	if (rep->had_to_be_freed)
		PMPlayer_NoteUnclear();
	if (rep->jumped)
		PMPlayer_NoteJump(rep->takeoff_from, rep->takeoff_to);

	/* The game lets touched things react to the speed the player had on touching them. */
	VectorCopy(pmove.velocity, kept);
	for (i = 0; i < rep->touched_count; i++)
	{
		if (rep->touched[i] <= 0)
			continue;
		speed = PMMover_TouchSpeed(rep, rep->touched[i]);
		if (!speed)
			speed = kept;
		VectorCopy(speed, pmove.velocity);
		PM_AddTouchedEnt(rep->touched[i]);
	}
	VectorCopy(kept, pmove.velocity);
	if (m->state.on_floor && m->state.floor_ent > 0)
		PM_AddTouchedEnt(m->state.floor_ent);
}


/* -------------------------------------------------------------------------------------------------- the tick */

/* A vertical carry pulls once in a command and is then used up; where it is a plain speed (swimming, a slide without
 * gravity) it stays. Asked before the tick, and only if there is one. */
static qboolean PMMover_LiftIsSpeed (const pmmover_t *m)
{
	const mover_state_t *s = &m->state;
	mover_state_t look = *s;
	mover_floor_t floor;
	mover_box_t box;
	int slide = m->rules.slides ? m->input.slide_area : 0;

	Mover_Box(s, &m->rules, &box);
	if (s->climb_out_s <= 0 && Mover_Depth(s, &box, &m->world, NULL) >= 2)
		return true;
	if (m->rules.slides)
	{
		Mover_LookDown(&look, &m->rules, &m->world, &floor);
		slide |= floor.hit.slide;
	}
	return (slide & MOVER_SLIDE_NO_GRAVITY) != 0;
}

/* A tick, and once more if it led nowhere because the jamb of a door's exit held him (Patch 3064): he may only touch it, to the
 * last bit. So he gets the usual gap of 1/32 beside it, and that counts if he then comes further out of the door. A tick that
 * gets him anywhere is never made again. */
static void PMMover_MakeTick (pmmover_t *m)
{
	const mover_state_t before = m->state;
	mover_state_t stays;
	mover_report_t told;
	mover_box_t box;
	vec3_t out, side, way;
	int i, axes;

	PM_JambHeld(out);
	Mover_Tick(&m->state, &m->input, &m->rules, &m->world, &m->report);
	if (!m->report.went_nowhere || !VectorCompare(m->state.origin, before.origin) || !PM_JambHeld(out))
		return;
	stays = m->state;
	told = m->report;
	Mover_Box(&before, &m->rules, &box);
	for (axes = 1; axes <= 2; axes++)
		for (i = 0; i < 27; i++)
		{
			VectorSet(side, i % 3 - 1, i / 3 % 3 - 1, i / 9 - 1);
			if (DotProduct(side, side) != axes || fabs(DotProduct(side, out)) > 0.5)
				continue;
			m->state = before;
			VectorMA(before.origin, 1/32.0f, side, m->state.origin);
			if (!Mover_Clear(m->state.origin, &box, &m->rules, &m->world))
				continue;
			m->overdoor = false;
			Mover_Tick(&m->state, &m->input, &m->rules, &m->world, &m->report);
			VectorSubtract(m->state.origin, before.origin, way);
			if (m->report.crossed || DotProduct(way, out) > 1/128.0f)
			{
				m->report.had_to_be_freed = 1;
				return;
			}
		}
	m->state = stays;
	m->report = told;
}

/* Did a changed gravity really alter this tick? The same tick again on a copy with the usual gravity, before the real one
 * runs; pmove comes back as it was, except for places in its list of touched things past the end. The answer is no only if
 * both ticks end the same: place, speed, view, floor, what was touched and how fast. A door in the copy counts as yes. */
static void PMMover_UsualGravity (const pmmover_t *m, pmmover_t *usual, qboolean *door)
{
	enum {from = offsetof(playermove_t, cmd), upto = offsetof(playermove_t, touchindex), on = offsetof(playermove_t, onground)};
	qbyte head[offsetof(playermove_t, physents)], input[upto - from], rest[sizeof(playermove_t) - on];
	const int crossings = pmove.portalcrossings;

	memcpy(head, &pmove, sizeof(head));
	memcpy(input, (qbyte*)&pmove + from, sizeof(input));
	memcpy(rest, (qbyte*)&pmove + on, sizeof(rest));
	*usual = *m;
	usual->world.ctx = usual;
	usual->rules.gravity_factor = 1;
	usual->silent = true;
	PMMover_MakeTick(usual);
	*door = pmove.portalcrossings != crossings;
	memcpy(&pmove, head, sizeof(head));
	memcpy((qbyte*)&pmove + from, input, sizeof(input));
	memcpy((qbyte*)&pmove + on, rest, sizeof(rest));
}

static qboolean PMMover_Same (const float *a, const float *b, int count)
{
	while (count-- > 0)
		if (!(a[count] == b[count]))	/* a NaN is never the same */
			return false;
	return true;
}

static qboolean PMMover_EndsAlike (const pmmover_t *a, const pmmover_t *b)
{
	const mover_state_t *s = &a->state, *t = &b->state;
	const mover_report_t *r = &a->report, *q = &b->report;
	const float *fast, *fast2;
	int i;

	if (!PMMover_Same(s->origin, t->origin, 3) || !PMMover_Same(s->velocity, t->velocity, 3) || !PMMover_Same(r->view, q->view, 3))
		return false;
	if (s->on_floor != t->on_floor || s->on_ladder != t->on_ladder || s->low_box != t->low_box || s->crouch != t->crouch || s->crouch_ms != t->crouch_ms ||
		s->ticks_since_landing != t->ticks_since_landing || s->grip != t->grip || s->tired_ms != t->tired_ms || s->climb_out_s != t->climb_out_s)
		return false;
	if (s->dropped != t->dropped || s->back_left != t->back_left || s->speed_on != t->speed_on || s->legs_ms != t->legs_ms ||
		s->from_jump != t->from_jump || s->up_from_air != t->up_from_air)
		return false;
	if (s->on_floor && s->floor_ent != t->floor_ent)
		return false;
	if (r->jumped != q->jumped || r->touched_count != q->touched_count)
		return false;
	for (i = 0; i < r->touched_count; i++)
	{
		if (r->touched[i] != q->touched[i])
			return false;
		if (r->touched[i] <= 0)
			continue;	/* the world reacts to nothing */
		fast = PMMover_TouchSpeed(r, r->touched[i]);
		fast2 = PMMover_TouchSpeed(q, r->touched[i]);
		if (!fast != !fast2 || (fast && !PMMover_Same(fast, fast2, 3)))
			return false;
	}
	return true;
}

/* One tick of noclip or of a flying watcher. Water, floor and ladder are not asked about, so those outputs stay as they are. */
static void PMMover_FlyTick (pmmover_t *m)
{
	const vec2_t olddir = {m->state.climb_out_dir[0], m->state.climb_out_dir[1]};

	Mover_Fly(&m->state, &m->input, &m->rules, &m->report);
	PMMover_Store(m, olddir);
	pmove.onladder = false;
}

void PMMover_Tick (pmmover_t *m)
{
	static const int liquids[][2] = {{MOVER_CONTENTS_LAVA, FTECONTENTS_LAVA}, {MOVER_CONTENTS_SLIME, FTECONTENTS_SLIME},
		{MOVER_CONTENTS_WATER, FTECONTENTS_WATER}};
	const mover_report_t *rep = &m->report;
	const qboolean lift = pmove.basevelocity[2] != 0;
	qboolean liftstays = false, gravity, door = false;
	pmmover_t usual;
	mover_box_t box;
	vec2_t olddir;
	vec3_t portaloffset, feet, forward;
	size_t i;
	int depth, liquid;

	PMPlayer_NoteTick();
	pmove.rampcontact = 0;
	VectorClear(pmove.rampnormal);
	pmove.rampoff += m->rules.tick_s;
	VectorCopy(pmove.portaloffset, portaloffset);
	VectorScale(portaloffset, max(0, 1 - 10 * m->rules.tick_s), pmove.portaloffset);
	if (pm_ladderprobe.ival && !PMMover_Flies(pmove.pm_type))
	{
		AngleVectors(pmove.angles, forward, NULL, NULL);
		PMPlayer_ShowLadder(forward);
	}

	PMMover_Load(m);
	olddir[0] = m->state.climb_out_dir[0];
	olddir[1] = m->state.climb_out_dir[1];
	PMMover_Input(&m->input);
	VectorCopy(m->input.view, m->report.view);
	m->overdoor = false;
	if (PMMover_Flies(pmove.pm_type))
	{
		PMMover_FlyTick(m);
		return;
	}
	PMMover_Walk(&m->state, &m->input, &m->rules, (pmove.cmd.buttons & BUTTON_WALK) &&
		!(pmove.pm_type == PM_NORMAL && (pmove.momlimit & PMLIM_WALK)), &m->walk_on);
	if (lift)
		liftstays = PMMover_LiftIsSpeed(m);

	gravity = m->rules.gravity_factor != 1 && PMPlayer_GravityAsked();
	if (gravity)
		PMMover_UsualGravity(m, &usual, &door);

	PMMover_MakeTick(m);

	if (gravity && (door || !PMMover_EndsAlike(m, &usual)))
		PMPlayer_NoteGravity();

	PMMover_Store(m, olddir);
	VectorCopy(rep->view, pmove.angles);
	if (lift && !liftstays && m->input.kind != MOVER_KIND_FROZEN && !m->state.on_ladder)
		pmove.basevelocity[2] = 0;
	if (rep->jumped)
		pmove.jump_held = true;
	if (m->state.on_floor)
		pmove.waterjumptime = 0;

	Mover_Box(&m->state, &m->rules, &box);
	PMMover_SetBox(&box);
	depth = rep->depth;
	liquid = rep->liquid;
	if (m->input.kind == MOVER_KIND_FROZEN)
		depth = Mover_Depth(&m->state, &box, &m->world, &liquid);	/* the mover only looks at the floor then */
	else
		pmove.onladder = !!m->state.on_ladder;
	pmove.waterlevel = depth;
	pmove.watertype = FTECONTENTS_EMPTY;
	for (i = 0; i < countof(liquids); i++)
		if (depth && (liquid & liquids[i][0]))
			pmove.watertype = liquids[i][1];
	if (depth)
	{	/* with whatever else the map says of that place, as today's movement stores it */
		VectorCopy(m->state.origin, feet);
		feet[2] += box.mins[2] + 1;
		i = PM_PointContents(feet);
		if (i & pmove.watertype)
			pmove.watertype = i;
	}

	PMMover_Tell(m);
}


/* --------------------------------------------------------------------------------------------------- the eye */

/* The eye at the end of a command, also of one without a tick: from the stored player, so that both give the same bits.
 * Only a walking player's head needs room. */
void PMMover_PutEye (pmmover_t *m)
{
	vec3_t mins, maxs;

	PMMover_Load(m);
	VectorCopy(pmove.player_mins, mins);
	VectorCopy(pmove.player_maxs, maxs);
	pmove.viewheight = Mover_Eye(&m->state, &m->rules, pmove.pm_type == PM_NORMAL ? &m->world : NULL);
	VectorCopy(mins, pmove.player_mins);
	VectorCopy(maxs, pmove.player_maxs);
}

/* The eye of the player in pmove by the posture alone, for the pictures between two ticks. */
float PMMover_PostureEye (void)
{
	pmmover_t m;

	memset(&m, 0, sizeof(m));
	PMMover_Rules(&m.rules, movevars.ticrate > 0 ? movevars.ticrate : 0.015f, 32);
	PMMover_Load(&m);
	return Mover_Eye(&m.state, &m.rules, NULL);
}


/* -------------------------------------------------------------- questions before the tick, for the TAS help and prediction */

/* The player as the next tick finds them, as far as speeding up and slowing down go by it, and the keys. What does not act
 * (PMMover_KeysThatAct) is out of the keys already. */
static void PMMover_Foresee (pmmover_t *m, const pmsourcestate_t *state, const vec3_t velocity, qboolean onground,
	float forward, float side, int buttons, float yaw)
{
	mover_state_t *s = &m->state;

	memset(m, 0, sizeof(*m));
	PMMover_Rules(&m->rules, movevars.ticrate > 0 ? movevars.ticrate : 0.015f, 32);
	VectorCopy(velocity, s->velocity);
	s->floor_ent = MOVER_NO_ENT;
	s->floor_normal[2] = 1;
	s->on_floor = s->began_on_floor = !!onground;
	s->low_box = s->began_low_box = !!state->ducked;
	s->grip = state->surfacefriction;
	m->input.forward = forward;
	m->input.side = side;
	m->input.keys = ((buttons & BUTTON_DUCK) ? MOVER_KEY_CROUCH : 0) | ((buttons & BUTTON_SPEED) ? MOVER_KEY_SPEED : 0);
	m->input.view[YAW] = yaw;
	if ((buttons & BUTTON_WALK) && PMMover_WalkKey())
		m->rules.top_speed *= movevars.walkkeyspeed;
}

/* The speed these keys ask for in the next tick, u/s. */
float PMMover_KeySpeed (const pmsourcestate_t *state, qboolean onground, float forward, float side, int buttons)
{
	pmmover_t m;
	vec3_t dir;

	PMMover_Foresee(&m, state, vec3_origin, onground, forward, side, buttons, 0);
	return Mover_Wish(&m.state, &m.input, &m.rules, 1, dir);
}

/* The grip of the next tick in the air. 0: it cannot be told, because the posture changes and this kind of play keeps its grip. */
float PMMover_NextAirGrip (const pmsourcestate_t *state, const vec3_t velocity, qboolean crouches)
{
	pmmover_t m;

	PMMover_Foresee(&m, state, velocity, false, 0, 0, 0, 0);
	if (m.rules.keep_air_grip && (state->ducking || !!state->ducked != !!crouches))
		return 0;
	return Mover_NextAirGrip(&m.state, &m.rules);
}

/* The square of the flat speed after a tick with these keys and this view, on a level floor or in the air, if nothing is met. */
double PMMover_SpeedAfter (const pmsourcestate_t *state, const vec3_t velocity, qboolean onground, float forward, float side, int buttons, float yaw)
{
	pmmover_t m;
	vec3_t dir;
	float speed;

	PMMover_Foresee(&m, state, velocity, onground, forward, side, buttons, yaw);
	speed = Mover_Wish(&m.state, &m.input, &m.rules, 1, dir);
	if (onground)
	{
		Mover_Slow(&m.state, &m.rules);
		Mover_PushFloor(&m.state, dir, speed, &m.rules);
	}
	else
	{
		m.state.grip = Mover_NextAirGrip(&m.state, &m.rules);
		Mover_PushAir(&m.state, dir, speed, &m.rules);
	}
	return (double)m.state.velocity[0]*m.state.velocity[0] + (double)m.state.velocity[1]*m.state.velocity[1];
}

/* The physent the player in pmove stands on, -1 for none. */
int PMMover_GroundEnt (void)
{
	pmmover_t m;
	mover_floor_t floor;
	vec3_t mins, maxs;

	PMMover_Begin(&m, movevars.ticrate > 0 ? movevars.ticrate : 0.015f, pmove.player_mins, pmove.player_maxs);
	PMMover_Load(&m);
	VectorCopy(pmove.angles, m.report.view);
	VectorCopy(pmove.player_mins, mins);
	VectorCopy(pmove.player_maxs, maxs);
	Mover_LookDown(&m.state, &m.rules, &m.world, &floor);
	VectorCopy(mins, pmove.player_mins);
	VectorCopy(maxs, pmove.player_maxs);
	if (floor.kind == MOVER_FLOOR_NOTHING || floor.too_steep || floor.hit.ent < 0 || floor.hit.ent >= pmove.numphysent)
		return -1;
	return floor.hit.ent;
}
