/* mover_keys.c: which of the pressed keys act in a tick, and which keys a jump takes away.
 * Written from a description (clean room, 30 Dec 2026).
 *
 * This program is free software; you can redistribute it and/or modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either version 2 of the License, or (at your option) any
 * later version. It is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the
 * implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 */

#ifdef MOVER_STANDALONE
#include <math.h>
#include <stddef.h>
#include <string.h>
#else
#include "quakedef.h"
#endif
#include "mover.h"


/* Tangent of 22.5 degrees: with less than this share of the speed along the view, the flight is more than 67.5 degrees off it. */
#define SIDEWAYS_SHARE			0.41421356f

/* So little speed across the view still counts as flying exactly backward. It only covers rounding. */
#define EXACT_SHARE				0.00001f

/* Tolerance for "not faster than running", u/s, so that rounding does not decide for a player at just that speed. */
#define RUNNING_TOLERANCE		0.01f

/* Share of the back key that is left for the pull in the air when a side key acts too. */
#define PULL_BACK_SHARE			0.70710678f

/* Whoever landed fewer ticks ago than this has not stood yet and keeps all keys. */
#define STANDING_TICKS			2


/* How the player flies, as seen along the flat view. Taken once, so that all steps judge by the same numbers. */
typedef struct
{
	float	ahead;			/* flat speed along the view, u/s; negative = backward */
	float	across;			/* flat speed to the right of the view, u/s; negative = to the left */
	float	speed;			/* flat speed, u/s */
	int		sideways;		/* 1 = the flight goes more to the side than along the view */
} keys_flight_t;


/* ----- reckoning that is the same everywhere ----- */

/* A product that is rounded to a float at once. Without the volatile variable some compilers join it with the next sum, or
 * keep more digits, and a player just at a limit would keep a key on one computer and lose it on another. */
static float RoundedProduct (float a, float b)
{
	volatile float	product;

	product = a * b;
	return product;
}

/* The same for a sum. */
static float RoundedSum (float a, float b)
{
	volatile float	sum;

	sum = a + b;
	return sum;
}

static float FlatDot (const vec3_t a, const vec3_t b)
{
	return RoundedSum (RoundedProduct (a[0], b[0]), RoundedProduct (a[1], b[1]));
}

static float FlatLength (const vec3_t v)
{
	volatile float	length;

	length = sqrtf (FlatDot (v, v));
	return length;
}


/* ----- keys ----- */

/* The movement keys that are held down, whether they have an effect or not. */
static unsigned PressedMoves (const mover_input_t *in)
{
	unsigned	pressed;

	pressed = 0;
	if (in->forward > 0.0f)
		pressed |= MOVER_KEY_FORWARD;
	if (in->forward < 0.0f)
		pressed |= MOVER_KEY_BACK;
	if (in->side < 0.0f)
		pressed |= MOVER_KEY_LEFT;
	if (in->side > 0.0f)
		pressed |= MOVER_KEY_RIGHT;
	return pressed;
}

/* The movement keys that have an effect: held down and not forbidden. */
static unsigned ActingMoves (const mover_input_t *in)
{
	return PressedMoves (in) & ~in->forbid;
}

/* The speed of running with the keys as they act now. */
static float RunningSpeed (const mover_input_t *in, const mover_rules_t *r)
{
	if (MOVER_ACTIVE_KEYS (in) & MOVER_KEY_SPEED)
		return RoundedProduct (r->top_speed, r->speed_key_factor);
	return r->top_speed;
}


/* ----- the start of the tick ----- */

/* A key that a jump took away comes back only with a new press. So it is forgotten as soon as it is up, and has no effect
 * for as long as it stays down. */
static void HoldBackDroppedKeys (mover_state_t *s, mover_input_t *in)
{
	s->dropped &= PressedMoves (in);
	in->forbid |= s->dropped;
}

/* The speed key has to be pressed anew with a tall box. s->held still tells what was down in the last tick, so a press with a
 * low box is an old one by the time the box is tall, and never counts. */
static void JudgeSpeedKey (mover_state_t *s, mover_input_t *in)
{
	if (!(in->keys & MOVER_KEY_SPEED) || (s->low_box && s->on_floor))
	{
		s->speed_on = 0;
	}
	else if (!(s->held & MOVER_KEY_SPEED) && !s->low_box)
	{
		s->speed_on = 1;
	}

	if (!s->speed_on)
		in->forbid |= MOVER_KEY_SPEED;
}

void Mover_KeysBegin (mover_state_t *s, mover_input_t *in, const mover_rules_t *r)
{
	if (r->jump_drops_keys)
		HoldBackDroppedKeys (s, in);

	if (r->speed_key_new_press)
		JudgeSpeedKey (s, in);
}


/* ----- the jump ----- */

/* Looking up or down must not change which keys a jump takes, so only left and right of the view count. */
static void JudgeFlight (const mover_state_t *s, const mover_input_t *in, keys_flight_t *flight)
{
	float	view[3];
	vec3_t	forward, right;

	view[0] = 0.0f;
	view[1] = in->view[1];
	view[2] = 0.0f;
	Mover_ViewDirs (view, forward, right, NULL);

	flight->ahead = FlatDot (s->velocity, forward);
	flight->across = FlatDot (s->velocity, right);
	flight->speed = FlatLength (s->velocity);
	flight->sideways = fabsf (flight->ahead) < RoundedProduct (SIDEWAYS_SHARE, fabsf (flight->across));
}

/* Is this a jump that takes keys away? Whoever jumps on in the first tick after a landing is spared. Whoever is refused only
 * because of getting up is not: the keys are gone before the jump comes. */
static int IsStandingJump (const mover_state_t *s, int may, const keys_flight_t *flight, const mover_rules_t *r)
{
	if (!s->on_floor || s->ticks_since_landing < STANDING_TICKS)
		return 0;
	if (may != MOVER_JUMP_YES && may != MOVER_JUMP_GETTING_UP)
		return 0;
	return flight->speed >= r->jump_drops_from_speed;
}

/* Plain running backward, straight along the view and no faster than the keys allow. The back key survives a jump from it. */
static int IsBackwardRun (const keys_flight_t *flight, float top)
{
	if (flight->ahead >= 0.0f)
		return 0;
	if (fabsf (flight->across) > RoundedProduct (EXACT_SHARE, fabsf (flight->ahead)))
		return 0;
	return flight->speed <= RoundedSum (top, RUNNING_TOLERANCE);
}

/* The acting keys that a standing jump takes away: those along the line of the flight. The keys across it stay. */
static unsigned KeysToTake (const mover_input_t *in, const keys_flight_t *flight, float top)
{
	unsigned	line;

	if (flight->sideways)
	{
		line = MOVER_KEY_LEFT | MOVER_KEY_RIGHT;
	}
	else
	{
		line = MOVER_KEY_FORWARD | MOVER_KEY_BACK;
		if (IsBackwardRun (flight, top))
			line = MOVER_KEY_FORWARD;
	}
	return ActingMoves (in) & line;
}

/* Takes the keys away. A back key against the flight still acts in this one tick, so it is only noted as taken, and
 * Mover_KeysBegin holds it back from the next tick on. Returns 1 in that case. */
static int TakeKeys (mover_state_t *s, mover_input_t *in, unsigned taken, const keys_flight_t *flight)
{
	int		last_time;

	last_time = (taken & MOVER_KEY_BACK) && flight->ahead > 0.0f;

	s->dropped |= taken;
	if (last_time)
		taken &= ~(unsigned) MOVER_KEY_BACK;
	in->forbid |= taken;
	return last_time;
}

/* Does a back key act that is no longer held, or was taken away a moment ago? A key that acts by itself needs no memory. A key
 * in s->dropped is forbidden by Mover_KeysBegin only, and that does not count here; the word of a trigger does. */
static int RememberedBackActs (const mover_state_t *s, const mover_input_t *in, int may, int back_was_acting,
	int standing_jump, const keys_flight_t *flight)
{
	if (may != MOVER_JUMP_YES || s->back_left <= 0 || back_was_acting)
		return 0;
	if (in->forbid & ~s->dropped & MOVER_KEY_BACK)
		return 0;
	if (standing_jump && (flight->ahead <= 0.0f || flight->sideways))
		return 0;
	return 1;
}

/* Puts a full back key into the input. It takes the place of a forward key, which so has no effect in this tick. It is never
 * weaker than the side key, so that the two together point as they would with both keys held. */
static void PressBackKey (mover_input_t *in, float top)
{
	float	strength;

	strength = fabsf (in->side);
	if (strength < top)
		strength = top;
	in->forward = -strength;
	in->forbid &= ~(unsigned) MOVER_KEY_BACK;
}

/* The input for the pull in the air. If a back key acts for just this jump together with a side key, the pull points more to
 * the side than the push of the jump does, so only the copy gets the weaker back key. */
static void FillPull (const mover_input_t *in, int may, int back_for_this_jump, mover_input_t *pull)
{
	*pull = *in;
	if (back_for_this_jump && may == MOVER_JUMP_YES && (ActingMoves (in) & (MOVER_KEY_LEFT | MOVER_KEY_RIGHT)))
		pull->forward = RoundedProduct (PULL_BACK_SHARE, in->forward);
}

/* The memory is full as long as the back key acts and runs out afterwards. A back key that was just taken away does not fill
 * it again, otherwise each jump would give the key a new life. */
static void CountBackMemory (mover_state_t *s, int back_was_acting, unsigned taken, const mover_rules_t *r)
{
	if (back_was_acting && !(taken & MOVER_KEY_BACK))
	{
		s->back_left = r->back_key_memory;
	}
	else if (s->back_left > 0)
	{
		s->back_left--;
	}
}

void Mover_KeysAtJump (mover_state_t *s, int may, mover_input_t *in, mover_input_t *pull, const mover_rules_t *r)
{
	keys_flight_t	flight;
	float			top;
	unsigned		taken;
	int				back_was_acting, standing_jump, last_time, remembered;

	if (!r->jump_drops_keys)
	{
		*pull = *in;
		return;
	}

	/* Asked before anything is taken away, because the memory at the end goes by the key as it was. */
	back_was_acting = (ActingMoves (in) & MOVER_KEY_BACK) != 0;

	JudgeFlight (s, in, &flight);
	standing_jump = IsStandingJump (s, may, &flight, r);
	top = RunningSpeed (in, r);

	taken = 0;
	if (standing_jump)
		taken = KeysToTake (in, &flight, top);
	last_time = TakeKeys (s, in, taken, &flight);

	remembered = RememberedBackActs (s, in, may, back_was_acting, standing_jump, &flight);
	if (remembered)
		PressBackKey (in, top);

	FillPull (in, may, last_time || remembered, pull);
	CountBackMemory (s, back_was_acting, taken, r);
}


/* ------------------------------------------------------------------------------------------------------------
 * Questions
 *
 * 1. A back key that is in s->dropped and forbidden by a trigger at the same time looks the same in in->forbid as one that is
 *    only dropped. As the description words it, the remembered back key then acts in spite of the trigger. Is that wanted? To
 *    tell the two apart, the forbid bits of the adapter would have to be kept from before Mover_KeysBegin.
 * 2. The size of the remembered back key uses |in->side| as sent, even if the side key is forbidden or taken away. The
 *    description names in->side without asking whether the key acts.
 * 3. top goes by MOVER_ACTIVE_KEYS alone, as the description says. With MOVER_SPEED_KEY_FASTER_UPRIGHT the header gives the
 *    speed key no effect in a tick that began with a low box. In a tick in which the box has just become tall, and the speed
 *    key is newly pressed, top is therefore the fast one here, while Mover_Wish uses the normal one.
 * 4. The header says that the back key is remembered for back_key_memory ticks after it was let go or taken away. By step 7 the
 *    tick in which it is taken away already uses up one of them, and a back key that is pressed and taken away in the same tick
 *    is not remembered at all. The description was followed.
 * 5. s->back_left is counted in Mover_KeysAtJump only. In ticks in which Mover_Tick does not call it (deep water, ladder, climb
 *    out), the memory does not run out. If it should, Mover_Tick has to see to that.
 * ------------------------------------------------------------------------------------------------------------ */
