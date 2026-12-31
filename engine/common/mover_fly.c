/* mover_fly.c: one tick of free flight through everything, for practice flight and for flying watchers.
 * Written from a description (clean room, 30 Dec 2026).
 *
 * This program is free software; you can redistribute it and/or modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either version 2 of the License, or (at your option) any
 * later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied
 * warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 *
 * How the numbers stay the same on every computer: some compilers join a multiplication and an addition into one
 * step that rounds once instead of twice. The product of two floats always fits into a double without rounding, so
 * there it makes no difference whether they are joined. That is why values are brought to float before they are
 * multiplied and added up, although double would be at hand.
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

/* A wish shorter than this is only what rounding leaves over when keys cancel out. Real keys are far stronger. */
#define FLY_WISH_MIN		0.000001

/* Without a wish the speed would get smaller for ever and never reach 0. Below this, u/s, nobody sees the difference. */
#define FLY_STOP_SPEED		0.125

/* From this many smoothing times in one tick, what is left of the old speed is too small even for a double. */
#define FLY_RATIO_MAX		40.0

/* Terms of the series for e to the power of x. For x up to 0.5 the first one left out is below the last digit of a double. */
#define FLY_TERMS			14

/* Above every finite float and below infinity. */
#define FLY_FLOAT_END		3.5e38


static double Fly_Length (const vec3_t v)
{
	return sqrt ((double)v[0] * v[0] + (double)v[1] * v[1] + (double)v[2] * v[2]);
}

/* One broken number in the old velocity would otherwise stay in it for good and spoil the place too. */
static float Fly_FiniteOrZero (float value)
{
	/* Written so that "not a number" fails the comparison as well. */
	if (fabs (value) < FLY_FLOAT_END)
		return value;
	return 0.0f;
}

/* e to the power of x, less 1, for x from 0 to FLY_RATIO_MAX.
 * The 1 is left out because for a tiny x it would swallow the digits that matter. */
static double Fly_ExpLessOne (double x)
{
	double	term, sum;
	int		halvings, i;

	if (!(x > 0.0))
		return 0.0;

	/* The series is short and exact only for a small x, so x is halved first and the result squared up again below. */
	halvings = 0;
	while (x > 0.5)
	{
		x *= 0.5;
		halvings++;
	}

	/* Always the same number of terms: a test for "small enough" would be one more branch that hangs on rounding.
	 * The division between product and sum also keeps the compiler from joining the two. */
	sum = 0.0;
	term = 1.0;
	for (i = 1; i <= FLY_TERMS; i++)
	{
		term = term * x / i;
		sum += term;
	}

	/* (1 + sum) squared, less 1, without ever adding the 1. */
	while (halvings > 0)
	{
		sum = sum * (sum + 2.0);
		halvings--;
	}
	return sum;
}

/* Which share of the change to the target is done after one tick, and which share is left.
 * ratio is the length of the tick, counted in smoothing times. */
static void Fly_Shares (double ratio, double *done, double *left)
{
	double	growth;

	if (ratio > FLY_RATIO_MAX)
	{
		*done = 1.0;
		*left = 0.0;
		return;
	}

	/* Both come from the growth and not from each other: 1 less a number close to 1 would lose digits. */
	growth = Fly_ExpLessOne (ratio);
	*done = growth / (growth + 1.0);
	*left = 1.0 / (growth + 1.0);
}

/* The velocity the keys ask for. */
static void Fly_Target (const mover_input_t *in, const mover_rules_t *r, vec3_t target)
{
	vec3_t	ahead, right, dir;
	double	sum, length, speed;
	float	up;
	int		i;

	Mover_ViewDirs (in->view, ahead, right, NULL);

	/* The keys are read as they were sent: what a trigger forbids does not count in free flight. */

	/* The jump key lifts nobody in free flight, not even together with a wish upwards. Going down still works with it. */
	up = in->up;
	if ((in->keys & MOVER_KEY_JUMP) && up > 0.0f)
		up = 0.0f;

	for (i = 0; i < 3; i++)
	{
		sum = (double)in->forward * ahead[i] + (double)in->side * right[i];

		/* Up is up in the world, wherever the player looks. */
		if (i == 2)
			sum += up;
		dir[i] = (float)sum;
	}

	/* Written so that a length that is not a number means "no wish" too. */
	length = Fly_Length (dir);
	if (!(length > FLY_WISH_MIN))
	{
		target[0] = target[1] = target[2] = 0.0f;
		return;
	}

	speed = r->fly_speed;
	if (in->keys & MOVER_KEY_SPEED)
		speed *= r->fly_fast_factor;

	for (i = 0; i < 3; i++)
		target[i] = (float)(dir[i] / length * speed);
}

/* Full speed at once, and a full stop at once. */
static void Fly_MoveAtOnce (mover_state_t *s, const vec3_t target, const mover_rules_t *r)
{
	int		i;

	for (i = 0; i < 3; i++)
	{
		s->velocity[i] = target[i];
		s->origin[i] = (float)(s->origin[i] + (double)target[i] * r->tick_s);
	}
}

/* The velocity comes closer to the target evenly in time. The way is the exact sum of all the speeds during the tick, not
 * the speed at its end times its length, so that many short ticks lead to the same place as a few long ones. */
static void Fly_MoveSoftly (mover_state_t *s, const vec3_t target, const mover_rules_t *r)
{
	double	done, left, way;
	float	keep, reach, gap;
	int		i;

	Fly_Shares ((double)r->tick_s / r->fly_smooth_s, &done, &left);
	keep = (float)left;
	reach = (float)(r->fly_smooth_s * done);

	for (i = 0; i < 3; i++)
	{
		gap = (float)((double)Fly_FiniteOrZero (s->velocity[i]) - target[i]);
		way = (double)target[i] * r->tick_s + (double)gap * reach;
		s->origin[i] = (float)(s->origin[i] + way);
		s->velocity[i] = (float)(target[i] + (double)gap * keep);
	}

	/* Only the speed is cut off here. The way of this tick has really been flown and stays. */
	if (target[0] == 0.0f && target[1] == 0.0f && target[2] == 0.0f && Fly_Length (s->velocity) < FLY_STOP_SPEED)
		s->velocity[0] = s->velocity[1] = s->velocity[2] = 0.0f;
}

/* The eye goes on moving during the flight, so the time of a change of posture runs down. The change itself is not finished
 * here, even with no time left: the posture and the box stay, and the next tick on foot does the rest. */
static void Fly_CrouchTime (mover_state_t *s, const mover_rules_t *r)
{
	float	rest;

	/* In the other postures no change is going on. There crouch_ms may say that the player wants to get up but has no room,
	 * and that must not run out. */
	if (s->crouch != MOVER_CROUCH_GOING_DOWN && s->crouch != MOVER_CROUCH_GETTING_UP)
		return;

	rest = (float)(s->crouch_ms - (double)r->tick_s * 1000.0);
	if (rest > 0.0f)
		s->crouch_ms = rest;
	else
		s->crouch_ms = 0.0f;
}

/* What becomes of the rest of the player. Posture, box, held keys, grip, speed_on and floor_normal stay on purpose, so that
 * the player goes on with them when the flight ends. */
static void Fly_Leave (mover_state_t *s, const mover_rules_t *r)
{
	s->on_floor = 0;
	s->floor_ent = MOVER_NO_ENT;

	/* Time goes on during the flight: the pause between jumps runs, and tired legs rest. */
	if (s->ticks_since_landing < MOVER_LANDING_TICKS_MAX)
		s->ticks_since_landing++;
	else
		s->ticks_since_landing = MOVER_LANDING_TICKS_MAX;
	if (r->tired_mode != 0)
		s->tired_ms = PMStamina_Fall (s->tired_ms, r->tick_s);
	Fly_CrouchTime (s, r);

	/* Who flies away has let go of the ladder and the water edge, and the last jump is over. Left as they were, these
	 * would go on acting at the place where the flight ends. */
	s->on_ladder = 0;
	s->climb_out_s = 0.0f;
	s->legs_ms = 0.0f;
	s->from_jump = 0;
	s->up_from_air = 0;
	s->dropped = 0;
	s->back_left = 0;

	/* These mean something inside Mover_Tick only. 0 lets two states be compared. */
	s->slide = 0;
	s->began_low_box = 0;
	s->began_on_floor = 0;
	s->began_depth = 0;
}

void Mover_Fly (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, mover_report_t *rep)
{
	vec3_t	target;
	int		i;

	/* This takes the place of Mover_Tick, so nobody else has prepared the report. */
	memset (rep, 0, sizeof (*rep));
	for (i = 0; i < 3; i++)
		rep->view[i] = in->view[i];

	Fly_Target (in, r, target);

	if (r->fly_smooth_s > 0.0f)
		Fly_MoveSoftly (s, target, r);
	else
		Fly_MoveAtOnce (s, target, r);

	Fly_Leave (s, r);
}

/* Questions (all decided as done here)
 *
 * 1. rep->left_floor stays 0, also in the tick in which a standing player starts to fly.
 * 2. rep->depth, liquid and slide_now stay 0, also in water or in a slide area: there is no world to ask.
 * 3. in->kind is not looked at: whether a dead or frozen player may fly is up to the caller.
 * 4. A wish of 0.000001 or less counts as 0; that covers what rounding leaves over when keys cancel out.
 * 5. A target of 0 because fly_speed or fly_fast_factor is 0 stops the player below 0.125 u/s, as without keys.
 */
