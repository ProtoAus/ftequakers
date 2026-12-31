/*
 * mover_jump.c: may the player jump, and the take-off itself. Part of the player mover, see mover.h.
 *
 * Written from a description (clean room, 29 Dec 2026).
 *
 * This program is free software; you can redistribute it and/or modify it under the terms of the GNU General
 * Public License as published by the Free Software Foundation; either version 2 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the
 * implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
 * for more details.
 */

#ifdef MOVER_STANDALONE
#include <math.h>
#include <stddef.h>
#else
#include "quakedef.h"
#endif
#include "mover.h"

/* The pause between jumps may miss this share of a tick and still counts as over. It only has to swallow the rounding of
 * a pause that is an exact number of ticks. */
#define JUMP_PAUSE_TOLERANCE	0.001f


/* Server and players must reckon the same to the last bit. Some compilers join a product with a later sum, even across
 * statements, and then round once instead of twice. A volatile variable forbids that, so every step whose result is used
 * further goes through here. It costs nothing worth mentioning: it runs only when somebody jumps. */
static float MoverJump_Settle (float value)
{
	volatile float kept;

	kept = value;
	return kept;
}

static float MoverJump_FlatLength (float x, float y)
{
	float xx;
	float yy;
	float sum;

	xx = MoverJump_Settle (x * x);
	yy = MoverJump_Settle (y * y);
	sum = MoverJump_Settle (xx + yy);

	return MoverJump_Settle ((float) sqrt ((double) sum));
}

/* The wishes ahead and to the side, without what a trigger forbids. A trigger forbids single directions, so the sign
 * decides which key a wish came from. */
static void MoverJump_AllowedKeys (const mover_input_t *in, float *forward, float *side)
{
	*forward = in->forward;
	*side = in->side;

	if (*forward > 0.0f && (in->forbid & MOVER_KEY_FORWARD))
	{
		*forward = 0.0f;
	}
	if (*forward < 0.0f && (in->forbid & MOVER_KEY_BACK))
	{
		*forward = 0.0f;
	}
	if (*side < 0.0f && (in->forbid & MOVER_KEY_LEFT))
	{
		*side = 0.0f;
	}
	if (*side > 0.0f && (in->forbid & MOVER_KEY_RIGHT))
	{
		*side = 0.0f;
	}
}

/* The highest speed the keys can ask for in this tick. The crouch is not part of it, because it must not lower the limit
 * of the push. */
static float MoverJump_TopSpeed (const mover_state_t *s, const mover_input_t *in, const mover_rules_t *r)
{
	if (!(MOVER_ACTIVE_KEYS (in) & MOVER_KEY_SPEED))
	{
		return r->top_speed;
	}

	/* This kind of speed key is only for those who began the tick upright, whatever the box has become since. */
	if (r->speed_key == MOVER_SPEED_KEY_FASTER_UPRIGHT && s->began_low_box)
	{
		return r->top_speed;
	}

	return MoverJump_Settle (r->top_speed * r->speed_key_factor);
}

/* How much speed the keys want along the view, ahead or back, without a sign. The side key takes its part of the top speed
 * away from it, exactly as it does when walking. */
static float MoverJump_WantedAlongView (const mover_state_t *s, const mover_input_t *in, const mover_rules_t *r,
	float forward, float side, float top)
{
	float ask;
	float wanted;
	float part;

	ask = MoverJump_FlatLength (forward, side);
	if (!(ask > 0.0f))
	{
		return 0.0f;
	}

	wanted = (forward < 0.0f) ? -forward : forward;
	if (ask > top)
	{
		part = MoverJump_Settle (top / ask);
		wanted = MoverJump_Settle (wanted * part);
	}

	return MoverJump_Settle (wanted * Mover_KeyScale (s, MOVER_ACTIVE_KEYS (in), r));
}

/* Lets the jump begin at the floor itself, so that its height does not depend on how far above the floor the player
 * was caught. */
static void MoverJump_StartFromFloor (mover_state_t *s, const mover_rules_t *r, const mover_world_t *w)
{
	mover_box_t box;
	mover_hit_t hit;
	vec3_t below;

	Mover_Box (s, r, &box);

	below[0] = s->origin[0];
	below[1] = s->origin[1];
	below[2] = MoverJump_Settle (s->origin[2] - r->floor_gap);

	w->sweep (w->ctx, s->origin, below, &box, MOVER_WHY_FLOOR, &hit);

	/* Inside something solid the end of the sweep means nothing, and without a floor there is no height to start from. */
	if (hit.began_inside || hit.share >= 1.0f)
	{
		return;
	}

	/* A sweep downwards cannot end higher than it began. Should the world say so all the same, a jump must not gain by it. */
	if (hit.end[2] > s->origin[2])
	{
		return;
	}

	s->origin[0] = hit.end[0];
	s->origin[1] = hit.end[1];
	s->origin[2] = hit.end[2];
}

/* The extra speed of the take-off. It acts along the flat view and not along the flight. That is why a player above the limit
 * loses speed when looking ahead, but gains speed when looking backwards or holding the back key. This is wanted. */
static void MoverJump_Push (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r)
{
	float forward;
	float side;
	float top;
	float share;
	float push;
	float speed;
	float sum;
	float factor;
	float limit;
	float step;
	float flat_view[3];
	vec3_t ahead;

	MoverJump_AllowedKeys (in, &forward, &side);
	top = MoverJump_TopSpeed (s, in, r);

	/* The share goes by the box as it is now, while the wish goes by how the tick began. So the two can disagree in the tick
	 * in which the box changes. The speed key counts here even where it does not make the player faster. */
	if (s->low_box || (MOVER_ACTIVE_KEYS (in) & MOVER_KEY_SPEED))
	{
		share = r->jump_push_small;
	}
	else
	{
		share = r->jump_push_large;
	}

	push = MoverJump_WantedAlongView (s, in, r, forward, side, top);
	push = MoverJump_Settle (push * share);

	/* The correction does not ask for a key: who is too fast is corrected without one too, and push may get below 0. */
	if (r->jump_push == MOVER_JUMP_PUSH_LIMITED)
	{
		factor = MoverJump_Settle (1.0f + share);
		limit = MoverJump_Settle (top * factor);
		speed = MoverJump_FlatLength (s->velocity[0], s->velocity[1]);
		sum = MoverJump_Settle (push + speed);
		if (sum > limit)
		{
			push = MoverJump_Settle (limit - speed);
		}
	}

	/* Only now, after the limit: the back key turns a correction round as well. */
	if (forward < 0.0f)
	{
		push = -push;
	}

	/* Looking up or down must not make the push weaker, so only the turn to the left or right is kept. */
	flat_view[0] = 0.0f;
	flat_view[1] = in->view[1];
	flat_view[2] = 0.0f;
	Mover_ViewDirs (flat_view, ahead, NULL, NULL);

	step = MoverJump_Settle (push * ahead[0]);
	s->velocity[0] = MoverJump_Settle (s->velocity[0] + step);
	step = MoverJump_Settle (push * ahead[1]);
	s->velocity[1] = MoverJump_Settle (s->velocity[1] + step);
}

/* Without a floor only a slide can carry a jump, and only from a face just below that one could stand on. A slide that holds
 * the player down never lets go for a jump. */
static int MoverJump_SlideAllows (const mover_state_t *s, const mover_floor_t *f, const mover_rules_t *r)
{
	if (!(s->slide & MOVER_SLIDE_JUMP) || (s->slide & MOVER_SLIDE_HOLD))
	{
		return 0;
	}
	if (f->kind == MOVER_FLOOR_NOTHING || f->too_steep)
	{
		return 0;
	}

	/* Who rises faster than this is leaving the slide already. Exactly this speed still counts as being on it. */
	return s->velocity[2] <= r->leave_speed;
}

/* 1 while the pause after a landing is still running. */
static int MoverJump_PauseRuns (const mover_state_t *s, const mover_input_t *in, const mover_rules_t *r)
{
	float passed;
	float missing;
	float tolerance;

	if (!(in->hop_wait_s > 0.0f))
	{
		return 0;
	}

	passed = MoverJump_Settle ((float) s->ticks_since_landing * r->tick_s);
	missing = MoverJump_Settle (in->hop_wait_s - passed);
	tolerance = MoverJump_Settle (r->tick_s * JUMP_PAUSE_TOLERANCE);

	/* Without the tolerance a pause of exactly ten ticks could last eleven, depending on how the two numbers were rounded. */
	return missing > tolerance;
}

int Mover_MayJump (const mover_state_t *s, const mover_floor_t *f, const mover_input_t *in, const mover_rules_t *r)
{
	if (in->kind != MOVER_KIND_WALKING)
	{
		return MOVER_JUMP_NOT_WALKING;
	}

	/* This looks at the key as pressed, so that a forbidden key can be told apart from no key at all. */
	if (!(in->keys & MOVER_KEY_JUMP))
	{
		return MOVER_JUMP_NO_KEY;
	}
	if (in->forbid & MOVER_KEY_JUMP)
	{
		return MOVER_JUMP_FORBIDDEN;
	}

	if (!s->on_floor && !MoverJump_SlideAllows (s, f, r))
	{
		return MOVER_JUMP_NO_FLOOR;
	}

	/* held keeps what was really pressed, so holding the key through a forbidding trigger or a pause is no new press. */
	if (!r->hold_to_jump && (s->held & MOVER_KEY_JUMP))
	{
		return MOVER_JUMP_KEY_STILL_HELD;
	}

	if (MoverJump_PauseRuns (s, in, r))
	{
		return MOVER_JUMP_PAUSE;
	}

	/* The crouch of this tick is done already: a box that has just become tall no longer stands in the way of a jump. The
	 * exception is a player who got up in the air onto a floor close below: that box is tall from the start, so its height
	 * does not tell that the player is still getting up, and up_from_air has to. */
	if (r->no_jump_getting_up && s->crouch == MOVER_CROUCH_GETTING_UP && (s->low_box || s->up_from_air))
	{
		return MOVER_JUMP_GETTING_UP;
	}

	return MOVER_JUMP_YES;
}

void Mover_TakeOff (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w)
{
	if (r->even_jumps)
	{
		MoverJump_StartFromFloor (s, r, w);
	}

	/* With uneven jumps a standing player keeps the share of gravity that has already acted in this tick, and so jumps a
	 * little lower. Everybody else gets the full speed, also a player on a slide: who holds the jump key there has landed on
	 * it, so on_floor alone does not tell a slide from a plain floor. The slide flags mean nothing where the rules switch
	 * slides off. This is no mistake, those kinds of play are known for it. */
	if (!r->even_jumps && s->on_floor && s->crouch == MOVER_CROUCH_STANDING && !(r->slides && s->slide))
	{
		s->velocity[2] = MoverJump_Settle (s->velocity[2] + r->jump_speed);
	}
	else
	{
		s->velocity[2] = r->jump_speed;
	}

	if (r->jump_push != MOVER_JUMP_PUSH_NONE)
	{
		MoverJump_Push (s, in, r);
	}

	/* Last, because the upward speed above still had to know whether the player stood on a floor. */
	s->on_floor = 0;
	s->floor_ent = MOVER_NO_ENT;

	/* Only a note for Mover_Crouch, which draws the legs up from the next tick on. The box and the posture must not change
	 * here. Where the rules do not lift the legs, both fields stay as they are, so that nothing differs for those kinds of
	 * play. */
	if (r->jump_lifts_legs_ms > 0.0f)
	{
		s->legs_ms = r->jump_lifts_legs_ms;
		s->from_jump = 1;
	}
}


/* ------------------------------------------------------------------------------------------------------------
 * Questions
 *
 * 1. Mover_ViewDirs is not in the list of functions this file may call, but mover.h says that every file has to use it
 *    instead of sine and cosine, and point 35 there names the push at the jump. It is used here, with a copy of the view
 *    in which [0] and [2] are 0. This is also what makes the direction agree with Mover_Wish.
 * 2. "Hit nothing" is judged by share being 1, as mover.h defines it. A floor touched exactly at the end of the sweep, if
 *    the adapter reports it with share 1, therefore counts as nothing, and the feet stay.
 * 3. Mover_Wish has no wish for a player who is dead or frozen. Mover_TakeOff does not look at in->kind, since the
 *    description says that it does not check whether the jump was allowed.
 * 4. The rule for equal results asks for a float variable. gcc may join a product and a sum even across a plain float
 *    variable, so the variable in MoverJump_Settle is volatile. If all builds switch the joining off, plain ones will do.
 * 5. Mover_MayJump looks at up_from_air whatever jump_lifts_legs_ms is, as the description has it. So with
 *    jump_lifts_legs_ms 0 the answers are the same as before only if up_from_air is 0 there. Mover_Crouch and the adapter
 *    have to see to that, for example when the rules change while a player is getting up.
 * ------------------------------------------------------------------------------------------------------------ */
