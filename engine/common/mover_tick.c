/* mover_tick.c: one whole tick of the player mover, step after step.
 *
 * This file only calls the other functions of the mover in the right order and hands things on from one to the next.
 * What each of them does is said in mover.h.
 *
 * Written from a description (clean room, 29 Dec 2026).
 *
 * This program is free software; you can redistribute it and/or modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either version 2 of the License, or (at your option) any later
 * version. It is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied
 * warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 */

#ifdef MOVER_STANDALONE
#include <math.h>
#include <stddef.h>
#include <string.h>
#else
#include "quakedef.h"
#endif
#include "mover.h"
#include "pm_stamina.h"


/* ----- small helpers ----- */

static void Tick_Copy (const float from[3], float to[3])
{
	to[0] = from[0];
	to[1] = from[1];
	to[2] = from[2];
}

/* The flags of the slide brush below the feet, without those of a slide area. */
static int Tick_BrushFlags (const mover_floor_t *f)
{
	return (f->kind == MOVER_FLOOR_SLIDE) ? f->hit.slide : 0;
}

/* The box may have changed since the last question, so it is always taken anew. */
static void Tick_FindDepth (const mover_state_t *s, const mover_rules_t *r, const mover_world_t *w, mover_report_t *rep)
{
	mover_box_t	box;

	Mover_Box (s, r, &box);
	rep->depth = Mover_Depth (s, &box, w, &rep->liquid);
}

/* The view comes from the report, not from the input: a door passed earlier in this tick has turned it already. */
static void Tick_BodyFromState (const mover_state_t *s, const mover_rules_t *r, const mover_report_t *rep, mover_body_t *b)
{
	Tick_Copy (s->origin, b->origin);
	Tick_Copy (s->velocity, b->velocity);
	Tick_Copy (rep->view, b->view);
	b->carry[0] = 0.0f;
	b->carry[1] = 0.0f;
	b->carry[2] = 0.0f;
	Mover_Box (s, r, &b->box);
}

/* The carry taken off is that of the body, not that of the input: a door may have turned it together with the speed. */
static void Tick_BodyToState (const mover_body_t *b, mover_state_t *s)
{
	Tick_Copy (b->origin, s->origin);
	s->velocity[0] = b->velocity[0] - b->carry[0];
	s->velocity[1] = b->velocity[1] - b->carry[1];
	s->velocity[2] = b->velocity[2] - b->carry[2];
}


/* ----- the look at the floor ----- */

/* Second half of a look: decides whether the player stands on what was found, and reports a change at once. */
static void Tick_JudgeFloor (mover_state_t *s, const mover_floor_t *f, const mover_input_t *in, const mover_rules_t *r,
	const mover_world_t *w, int when, mover_report_t *rep)
{
	vec3_t	speed;
	int		stood, landed;

	stood = s->on_floor;
	landed = Mover_Land (s, f, in, r, when, speed);
	/* Check both looks. Deferring only at tick end would still apply friction at the next start. */
	if (landed && r->check_lip && Mover_PassesLip (s, f, in, r, w, when, rep))
	{
		landed = 0;
		Tick_Copy (s->velocity, speed);
	}
	Mover_SetFloor (s, f, landed, speed, r);

	if (!stood && s->on_floor)
	{
		rep->landed = 1;
	}
	if (stood && !s->on_floor)
	{
		rep->left_floor = 1;
	}
}

/* A whole look. s->slide is left alone: only the first look of a tick may add to it, see Tick_FirstLook, and only the last
 * one is judged with less in it, see Tick_LastLook. */
static void Tick_Look (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w,
	int when, mover_report_t *rep, mover_floor_t *f)
{
	Mover_LookDown (s, r, w, f);
	Tick_JudgeFloor (s, f, in, r, w, when, rep);
}

/* The look that says how the tick began. Returns the flags of the slide brush below, which Mover_Settle wants to know
 * apart from those of the slide area. */
static int Tick_FirstLook (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w,
	mover_report_t *rep, mover_floor_t *f)
{
	mover_box_t	box;
	float		old_grip;
	int			was_on_ladder, brush_slide;

	Mover_Box (s, r, &box);
	s->began_depth = Mover_Depth (s, &box, w, NULL);
	old_grip = s->grip;
	was_on_ladder = s->on_ladder;

	/* Mover_Land must know the slide brush already, so its flags go in between asking and deciding. */
	Mover_LookDown (s, r, w, f);
	brush_slide = Tick_BrushFlags (f);
	s->slide |= brush_slide;
	Tick_JudgeFloor (s, f, in, r, w, MOVER_WHEN_START, rep);
	s->began_on_floor = s->on_floor;

	/* Mover_SetFloor always judges the grip anew. In free flight some kinds of play want the one of the tick before. */
	if (r->keep_air_grip && !s->on_floor && !s->slide && s->began_depth < 2 && !was_on_ladder)
	{
		s->grip = old_grip;
	}

	return brush_slide;
}

/* The look that says where the player ended up. The slide brush that was below at the start does not count any more, so who
 * glides off it onto a floor stands in this very tick. A slide brush found now reaches Mover_Land through f.
 * Afterwards s->slide is put back, because gravity and a slide that holds still go by the start of the tick. */
static void Tick_LastLook (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w,
	int area, mover_report_t *rep, mover_floor_t *f)
{
	int		start_slide;

	start_slide = s->slide;
	s->slide = area;
	Tick_Look (s, in, r, w, MOVER_WHEN_END, rep, f);
	s->slide = start_slide;
}


/* ----- steps before the move ----- */

static void Tick_Begin (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, int area, mover_report_t *rep)
{
	memset (rep, 0, sizeof (*rep));
	Tick_Copy (in->view, rep->view);

	if (s->ticks_since_landing < MOVER_LANDING_TICKS_MAX)
	{
		s->ticks_since_landing += 1;
	}
	else
	{
		s->ticks_since_landing = MOVER_LANDING_TICKS_MAX;
	}

	if (r->tired_mode != 0)
	{
		s->tired_ms = PMStamina_Fall (s->tired_ms, r->tick_s);
	}

	s->slide = area;
	s->began_low_box = s->low_box;
}

/* In the air the feet move when the box changes, so what is below them has to be judged again. The grip of this second
 * look stays, whatever keep_air_grip says. */
static void Tick_Crouch (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w,
	mover_report_t *rep, mover_floor_t *f)
{
	int		old_low_box;

	old_low_box = s->low_box;
	Mover_Crouch (s, in, r, w);

	if (s->low_box != old_low_box && !s->on_floor)
	{
		Tick_Look (s, in, r, w, MOVER_WHEN_START, rep, f);

		/* Who gets up in the air just above a floor runs with full strength at once. began_on_floor stays 0. */
		if (s->on_floor && r->speed_key != MOVER_SPEED_KEY_FASTER_UPRIGHT)
		{
			s->began_low_box = s->low_box;
		}
	}
}


/* ----- the special ticks: ladder, climb out of water, swimming ----- */

/* Mover_Ladder has set the speed already. Neither gravity nor a carry acts on a ladder. */
static void Tick_MoveOnLadder (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w,
	mover_report_t *rep)
{
	mover_body_t	b;

	Tick_BodyFromState (s, r, rep, &b);
	Mover_Travel (&b, r->tick_s, MOVER_WHERE_LADDER, in, r, w, rep);
	Tick_BodyToState (&b, s);
}

/* Gravity pulls a climber only once the body is out of the water, and then with the first share alone. */
static void Tick_ClimbOut (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w,
	mover_report_t *rep)
{
	if (rep->depth < 2)
	{
		Mover_ApplyGravity (s, in, r, 0);
		Mover_LimitSpeed (s, r);
	}
	Mover_ClimbOut (s, in, r, w, rep);
}

/* No gravity here: Mover_Swim has its own sinking, and uses the vertical carry itself. */
static void Tick_Swim (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w,
	mover_report_t *rep)
{
	if (in->kind == MOVER_KIND_WALKING)
	{
		/* The answer is not needed: Mover_Swim sees from climb_out_s that a climb has started. */
		(void) Mover_FindEdge (s, in, r, w);
	}
	Mover_Swim (s, in, r, w, rep);
}


/* ----- the ordinary tick: take-off, move on the floor, move in the air ----- */

/* Tired legs jump lower. The jump is weakened by the tiredness from before it, and only then makes the legs more tired. */
static void Tick_TiredJump (mover_state_t *s, const mover_rules_t *r)
{
	float	mode;

	if (r->tired_mode == 0)
	{
		return;
	}

	mode = (float) r->tired_mode;
	s->velocity[2] = PMStamina_JumpVelocity (mode, r->tired_recovery, s->tired_ms, s->velocity[2]);
	s->tired_ms = PMStamina_AfterJump (mode, r->tired_recovery, r->tired_jump_cost, s->tired_ms);
}

/* The jump, with one more share of gravity than other ticks have. It is a later share (part 1), because the vertical
 * booster belongs to part 0 and must not act twice.
 * With even jumps the take-off sets the speed, and the first share of the tick is lost: the extra share comes before the
 * tired legs. Without them the first share is still in the speed: the extra share comes after the tired legs. */
static void Tick_TakeOff (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w,
	mover_report_t *rep)
{
	int		stood;

	stood = s->on_floor;
	Tick_Copy (s->origin, rep->takeoff_from);
	Mover_TakeOff (s, in, r, w);
	Tick_Copy (s->origin, rep->takeoff_to);

	rep->jumped = 1;
	if (stood)
	{
		rep->left_floor = 1;
	}

	if (r->even_jumps)
	{
		/* Also on a slide without gravity, so that the jump is as high as everywhere else. */
		Mover_ApplyGravity (s, in, r, 1);
		Tick_TiredJump (s, r);
	}
	else
	{
		Tick_TiredJump (s, r);
		if (!(s->slide & MOVER_SLIDE_NO_GRAVITY))
		{
			Mover_ApplyGravity (s, in, r, 1);
		}
	}
	Mover_LimitSpeed (s, r);
}

static void Tick_MoveOnFloor (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w,
	int brush_slide, int area, mover_report_t *rep)
{
	vec3_t	dir;
	float	speed, factor;
	int		crossed_before;

	/* The floor holds the player: what the first share of gravity did is of no use here. */
	s->velocity[2] = 0.0f;

	Mover_Slow (s, r);
	if (r->tired_mode != 0)
	{
		factor = PMStamina_GroundFactor ((float) r->tired_mode, r->tired_recovery, s->tired_ms, r->tick_s);
		s->velocity[0] *= factor;
		s->velocity[1] *= factor;
	}
	Mover_LimitSpeed (s, r);

	speed = Mover_Wish (s, in, r, 1, dir);
	Mover_PushFloor (s, dir, speed, r);

	crossed_before = rep->crossed;
	Mover_Walk (s, in, r, w, rep);

	/* Follow a floor that drops. Behind a door the old floor means nothing. Who was too slow to be moved is settled too: who
	 * lands straight down and stands still is then exactly on the floor one tick later, not a little above it. */
	if (rep->crossed == crossed_before)
	{
		Mover_Settle (s, r, w, brush_slide, area);
	}
}

/* Flying, falling and gliding on a slide, also right after a take-off. pull is the input for the pull of the keys alone: a
 * back key that is remembered at a jump may act there. */
static void Tick_MoveInAir (mover_state_t *s, const mover_input_t *in, const mover_input_t *pull, const mover_rules_t *r,
	const mover_world_t *w, mover_report_t *rep)
{
	mover_body_t	b;
	vec3_t			dir;
	float			speed;
	int				where;

	speed = Mover_Wish (s, pull, r, 1, dir);
	Mover_PushAir (s, dir, speed, r);

	Tick_BodyFromState (s, r, rep, &b);
	b.carry[0] = in->carry[0];
	b.carry[1] = in->carry[1];
	if (s->slide & MOVER_SLIDE_NO_GRAVITY)
	{
		/* With gravity the vertical booster has acted in the first share already. Here there was none. */
		b.carry[2] = in->carry[2];
	}
	b.velocity[0] += b.carry[0];
	b.velocity[1] += b.carry[1];
	b.velocity[2] += b.carry[2];

	where = s->slide ? MOVER_WHERE_SLIDE : MOVER_WHERE_AIR;
	Mover_Travel (&b, r->tick_s, where, in, r, w, rep);
	Tick_BodyToState (&b, s);
}

/* The tick of a player whom neither a ladder nor deep water nor a climb owns. keys is the tick's own copy of the input, and
 * a jump may change it. */
static void Tick_Ordinary (mover_state_t *s, mover_input_t *keys, const mover_rules_t *r, const mover_world_t *w,
	mover_floor_t *f, int brush_slide, int area, mover_report_t *rep)
{
	mover_input_t	pull;
	int				may;

	if (!(s->slide & MOVER_SLIDE_NO_GRAVITY))
	{
		Mover_ApplyGravity (s, keys, r, 0);
	}
	Mover_LimitSpeed (s, r);

	/* On a slide that allows jumps, the jump key asks for the floor once more, because there the jump and the grip belong to
	 * the speed after the first share of gravity. Whether the player stands makes no difference. What this look finds counts
	 * from here on, the grip too, whatever keep_air_grip says. began_on_floor still tells how the tick began. */
	if ((s->slide & MOVER_SLIDE_JUMP) && !(s->slide & MOVER_SLIDE_HOLD) && (MOVER_ACTIVE_KEYS (keys) & MOVER_KEY_JUMP))
	{
		Tick_Look (s, keys, r, w, MOVER_WHEN_START, rep, f);
	}

	/* A jump may take movement keys away, and that counts for the take-off already. Without a jump the function is called all
	 * the same, because it also fills the input for the pull in the air. */
	may = Mover_MayJump (s, f, keys, r);
	Mover_KeysAtJump (s, may, keys, &pull, r);
	if (may == MOVER_JUMP_YES)
	{
		Tick_TakeOff (s, keys, r, w, rep);
	}

	/* The take-off has cleared on_floor, so who has just jumped moves in the air and feels no friction. */
	if (s->on_floor)
	{
		Tick_MoveOnFloor (s, keys, r, w, brush_slide, area, rep);
	}
	else
	{
		Tick_MoveInAir (s, keys, &pull, r, w, rep);
	}
}


/* ----- steps after the move ----- */

/* What still acts on a player in the air after an ordinary tick. The slide flags are those of the start of the tick, also if
 * the slide was left during the move. */
static void Tick_AfterMove (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w,
	int brush_slide, int area, const mover_report_t *rep)
{
	int		part;

	if (s->on_floor)
	{
		return;
	}

	if (rep->depth < 2 && !(s->slide & MOVER_SLIDE_NO_GRAVITY))
	{
		for (part = 1; part < r->gravity_parts; part++)
		{
			Mover_ApplyGravity (s, in, r, part);
			Mover_LimitSpeed (s, r);
		}
	}

	/* After gravity, so that a slide that holds also takes away what gravity pressed into its face. */
	if ((s->slide & MOVER_SLIDE_HOLD) && !rep->jumped && rep->crossed == 0)
	{
		Mover_Settle (s, r, w, brush_slide, area);
	}
}

/* in is the input as the caller gave it, not the tick's own copy: held tells what was really pressed.
 * The fields that are valid only inside a tick go back to 0, so that two finished states can be compared. */
static void Tick_End (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_floor_t *f, int area,
	mover_report_t *rep)
{
	unsigned	stored;

	rep->slide_now = r->slides ? (area | Tick_BrushFlags (f)) : 0;

	/* Forbidden keys too: a key held through a forbidding trigger is no new press behind it. */
	stored = MOVER_KEY_JUMP | MOVER_KEY_CROUCH;
	if (r->speed_key_new_press)
	{
		stored |= MOVER_KEY_SPEED;
	}
	s->held = in->keys & stored;

	s->slide = 0;
	s->began_low_box = 0;
	s->began_on_floor = 0;
	s->began_depth = 0;
}


/* ----- the tick ----- */

static void Tick_Once (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w, mover_report_t *rep)
{
	mover_input_t	keys;			/* own copy of the input, with the keys that really act in this tick */
	mover_floor_t	f;				/* always the latest look at the floor */
	int				area;			/* flags of the slide area alone */
	int				brush_slide;	/* flags of the slide brush below at the start, alone */
	int				ordinary;		/* 1 = no ladder, no climb out of water, no swimming */

	area = r->slides ? in->slide_area : 0;
	ordinary = 0;

	Tick_Begin (s, in, r, area, rep);

	/* A frozen player is only looked at. */
	if (in->kind == MOVER_KIND_FROZEN)
	{
		Tick_Look (s, in, r, w, MOVER_WHEN_START, rep, &f);
		Tick_End (s, in, r, &f, area, rep);
		return;
	}

	/* Who could not be freed goes on all the same: the other functions cope with it. */
	(void) Mover_Free (s, r, w, rep);

	brush_slide = Tick_FirstLook (s, in, r, w, rep, &f);
	Tick_Crouch (s, in, r, w, rep, &f);

	/* Which keys act? The answer goes into a copy, because the input itself must stay as it was given. From here on
	 * everything goes by the copy, up to the end of the tick, which stores what was really pressed. */
	keys = *in;
	Mover_KeysBegin (s, &keys, r);

	/* The move. The first that claims the tick gets it: ladder, climb out of water, deep water, and then all the rest.
	 * The ladder is asked for dead players too, because it lets them go. */
	if (Mover_Ladder (s, &keys, r, w))
	{
		Tick_MoveOnLadder (s, &keys, r, w, rep);
	}
	else
	{
		Tick_FindDepth (s, r, w, rep);
		if (s->climb_out_s > 0.0f)
		{
			Tick_ClimbOut (s, &keys, r, w, rep);
		}
		else if (rep->depth >= 2)
		{
			Tick_Swim (s, &keys, r, w, rep);
		}
		else
		{
			ordinary = 1;
			Tick_Ordinary (s, &keys, r, w, &f, brush_slide, area, rep);
		}
	}

	/* Where did the player end up? */
	Mover_LimitSpeed (s, r);
	Tick_LastLook (s, &keys, r, w, area, rep, &f);
	Tick_FindDepth (s, r, w, rep);

	if (ordinary)
	{
		Tick_AfterMove (s, &keys, r, w, brush_slide, area, rep);
	}

	Tick_End (s, in, r, &f, area, rep);
}


/* Rounding can leave the box exactly on the face of something, without the gap that every sweep leaves. There is room, so
 * nobody frees the player, but every way from there begins inside: he hangs, whatever he presses. */
#define TICK_GAP	0.03125f
#define TICK_CRUMB	0.0009765625f	/* more than rounding can take away */

/* Do that many of the six ways along the axes, down first, all begin inside something? */
static int Tick_BeginsInside (const vec3_t at, int ways, const mover_box_t *box, const mover_rules_t *r, const mover_world_t *w)
{
	mover_hit_t	hit;
	vec3_t		to;
	int			i;

	for (i = 0; i < ways; i++)
	{
		Tick_Copy (at, to);
		to[2 - i / 2] += (i & 1) ? r->floor_gap : -r->floor_gap;
		w->sweep (w->ctx, at, to, box, MOVER_WHY_WAY_OUT, &hit);
		if (!hit.began_inside && !hit.stayed_inside)
		{
			return 0;
		}
	}
	return 1;
}

int Mover_Clear (const vec3_t at, const mover_box_t *box, const mover_rules_t *r, const mover_world_t *w)
{
	return w->fits (w->ctx, at, box) && !Tick_BeginsInside (at, 1, box, r, w);
}

/* For a player whose tick led nowhere: gives him the usual gap again, along one axis if that is enough. Only from a place
 * with room to one with room from where the ways are open. The box is much wider than the step, so nothing is stepped over. */
static int Tick_Loosen (mover_state_t *s, const mover_rules_t *r, const mover_world_t *w)
{
	mover_box_t	box, small;
	vec3_t		place;
	int			axes, i, x, y, z;

	Mover_Box (s, r, &box);
	if (!w->fits (w->ctx, s->origin, &box))
	{
		return 0;
	}

	/* What is left of the box when the gap comes off every side is part of the box at each of the places below. If that much is
	 * inside something, none of them is free. So a player who is deeper in costs one sweep a tick, not sixty. */
	small = box;
	for (i = 0; i < 3; i++)
	{
		small.mins[i] += TICK_GAP + TICK_CRUMB;
		small.maxs[i] -= TICK_GAP + TICK_CRUMB;
	}
	if (Tick_BeginsInside (s->origin, 1, &small, r, w) || !Tick_BeginsInside (s->origin, 6, &box, r, w))
	{
		return 0;
	}
	for (axes = 1; axes <= 3; axes++)
	{
		for (i = 0; i < 27; i++)
		{
			x = i % 3 - 1;
			y = i / 3 % 3 - 1;
			z = i / 9 - 1;
			if (x * x + y * y + z * z != axes)
			{
				continue;
			}
			place[0] = s->origin[0] + x * TICK_GAP;
			place[1] = s->origin[1] + y * TICK_GAP;
			place[2] = s->origin[2] + z * TICK_GAP;
			if (Mover_Clear (place, &box, r, w))
			{
				Tick_Copy (place, s->origin);
				return 1;
			}
		}
	}
	return 0;
}

void Mover_Tick (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w, mover_report_t *rep)
{
	mover_state_t	before;

	before = *s;
	Tick_Once (s, in, r, w, rep);
	if (rep->went_nowhere && s->origin[0] == before.origin[0] && s->origin[1] == before.origin[1] && s->origin[2] == before.origin[2]
		&& Tick_Loosen (&before, r, w))
	{
		*s = before;
		Tick_Once (s, in, r, w, rep);
		rep->had_to_be_freed = 1;
	}
}


/* Questions
 *
 * Where the description was silent or did not quite fit the header, this file does the following:
 *
 *  1. Frozen player: the description adds the flags of a slide brush to s->slide in step 4 only. So for the one look of a
 *     frozen player s->slide holds the flags of the slide area alone. rep->slide_now contains the brush all the same.
 *  2. The header says that began_low_box is set after the first look. The description sets it in step 1 and may change it
 *     after the second look of step 5. The description is followed.
 *  3. Climb out of water at depth 0 or 1: the first share acts whatever s->slide says, since the description names only the
 *     depth. Is that wanted in a slide area without gravity?
 *  4. Take-off with even_jumps 0 from a slide without gravity: neither the first nor the extra share acts, so the tired legs
 *     work on a speed that has lost no share at all, not exactly one as the description says in brackets.
 *  5. Dead player: step 5a leaves out only the frozen. So Mover_KeysBegin, and in an ordinary tick Mover_KeysAtJump, are
 *     called for the dead too.
 *  6. There is no limit between speeding up (floor or air) and the move, nor after the carry was added, because the
 *     description names none. The speed of a move may therefore be a little above axis_speed_max.
 *  7. Mover_Settle in step 10 may still move the player. depth, liquid and slide_now in the report are those from before it,
 *     since the description wants no look after that.
 *  8. The header leaves open whether the floor stood on is entered in rep->touched. The description does not mention it, so
 *     it is not entered.
 *  9. The look before a jump in step 8b asks only for the slide flags and the jump key, as the description says. So it is done
 *     for a dead player with the jump key pressed too, although the header says that no keys act for the dead.
 * 10. Frozen player: Mover_KeysBegin is not called, but held is written. So dropped, back_left and speed_on stay as they were,
 *     a taken-away key that is let go and pressed again while frozen stays taken away, and a speed key pressed while frozen
 *     is no new press afterwards. Is that wanted?
 */
