/* mover_ladder.c: finding a ladder, climbing it and jumping off it.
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
#else
#include "quakedef.h"
#endif
#include "mover.h"

/* A normal with no more than this in the flat counts as pointing straight up or down. Not exactly 0, because the faces of
 * turned entities carry small rounding errors, and the directions along the face are found by dividing by this length. */
#define LADDER_LEVEL_LIMIT		0.001f

/* How far below the feet something solid still makes this the foot of the ladder, units. */
#define LADDER_FOOT_REACH		1.0f


/* Every product and every sum here goes through this function. Server and players must agree to the last bit, but some
 * compilers join a product and a sum into one step with one rounding, even across two statements, and others reckon with
 * more digits than a float has. A volatile variable is the one kind that no compiler may skip. */
static float Ladder_Round (float value)
{
	volatile float	rounded;

	rounded = value;
	return rounded;
}


static float Ladder_Dot (const vec3_t a, const vec3_t b)
{
	float	sum;

	sum = Ladder_Round (a[0] * b[0]);
	sum = Ladder_Round (sum + Ladder_Round (a[1] * b[1]));
	sum = Ladder_Round (sum + Ladder_Round (a[2] * b[2]));

	return sum;
}


static float Ladder_Length (float x, float y, float z)
{
	vec3_t	v;

	v[0] = x;
	v[1] = y;
	v[2] = z;

	/* The square root is safe to take from the C library: unlike sine and cosine it is rounded the same way everywhere. */
	return Ladder_Round ((float) sqrt (Ladder_Dot (v, v)));
}


/* out = x * a + y * b. out may be the same array as a or b. */
static void Ladder_Combine (float x, const vec3_t a, float y, const vec3_t b, vec3_t out)
{
	int		i;

	for (i = 0; i < 3; i++)
	{
		out[i] = Ladder_Round (Ladder_Round (x * a[i]) + Ladder_Round (y * b[i]));
	}
}


static void Ladder_Scale (vec3_t v, float factor)
{
	int		i;

	for (i = 0; i < 3; i++)
	{
		v[i] = Ladder_Round (v[i] * factor);
	}
}


static float Ladder_Sign (float value)
{
	if (value > 0.0f)
	{
		return 1.0f;
	}
	if (value < 0.0f)
	{
		return -1.0f;
	}
	return 0.0f;
}


/* The adapter leaves forbidden directions in the input, so they have to be taken out here. */
static void Ladder_Keys (const mover_input_t *in, float *forward, float *side)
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
	if (*side > 0.0f && (in->forbid & MOVER_KEY_RIGHT))
	{
		*side = 0.0f;
	}
	if (*side < 0.0f && (in->forbid & MOVER_KEY_LEFT))
	{
		*side = 0.0f;
	}
}


/* Where the search for a ladder ends. Returns 0 if there is nothing to search for. */
static int Ladder_SearchEnd (const mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, vec3_t end)
{
	vec3_t	ahead;
	vec3_t	right;
	vec3_t	wish;
	float	forward;
	float	side;
	float	length;

	/* Who hangs on a ladder is looked after without any key, otherwise letting go of the keys would mean falling. */
	if (s->on_ladder)
	{
		Ladder_Combine (1.0f, s->origin, -r->ladder_hold_reach, s->ladder_normal, end);
		return 1;
	}

	/* The amounts count here, not only the signs: they turn the direction of the search. */
	Ladder_Keys (in, &forward, &side);
	Mover_ViewDirs (in->view, ahead, right, NULL);
	Ladder_Combine (forward, ahead, side, right, wish);

	length = Ladder_Length (wish[0], wish[1], wish[2]);
	if (!(length > 0.0f))
	{
		return 0;
	}

	Ladder_Scale (wish, Ladder_Round (1.0f / length));
	Ladder_Combine (1.0f, s->origin, r->ladder_catch_reach, wish, end);
	return 1;
}


/* Is there a ladder that holds the player or can be caught? Fills normal only if the answer is 1. */
static int Ladder_Find (const mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w,
	vec3_t normal)
{
	mover_box_t		box;
	mover_hit_t		hit;
	vec3_t			end;
	const float		*found;
	int				i;

	if (in->kind == MOVER_KIND_DEAD)
	{
		return 0;
	}

	if (!Ladder_SearchEnd (s, in, r, end))
	{
		return 0;
	}

	Mover_Box (s, r, &box);
	w->sweep (w->ctx, s->origin, end, &box, MOVER_WHY_LADDER, &hit);

	if (hit.began_inside)
	{
		/* Such an answer says nothing about the ladder. A climber who is squeezed a little must not fall for it, but nobody
		 * should get onto a ladder out of a wall either. */
		if (!s->on_ladder)
		{
			return 0;
		}
		found = s->ladder_normal;
	}
	else
	{
		if (!(hit.share < 1.0f) || !(hit.contents & MOVER_CONTENTS_LADDER))
		{
			return 0;
		}
		found = hit.normal;
	}

	/* The narrow top of a ladder is a place to stand on. It also has no direction that would be "up along the face". */
	if (!(Ladder_Length (found[0], found[1], 0.0f) > LADDER_LEVEL_LIMIT))
	{
		return 0;
	}

	for (i = 0; i < 3; i++)
	{
		normal[i] = found[i];
	}
	return 1;
}


/* Is the player at the foot of the ladder? on_floor alone does not tell: in a slide area, or when climbing faster than one
 * can stand, a player does not count as standing although a floor is right below. */
static int Ladder_AtFoot (const mover_state_t *s, const mover_rules_t *r, const mover_world_t *w)
{
	mover_box_t		point;
	mover_hit_t		hit;
	vec3_t			below;
	int				i;

	if (s->on_floor)
	{
		return 1;
	}

	/* A point and not the box of the player: a floor that is only under the edge of the box does not count. */
	for (i = 0; i < 3; i++)
	{
		point.mins[i] = 0.0f;
		point.maxs[i] = 0.0f;
		below[i] = s->origin[i];
	}
	below[2] = Ladder_Round (below[2] - LADDER_FOOT_REACH);

	w->sweep (w->ctx, s->origin, below, &point, MOVER_WHY_ROOM, &hit);

	if (hit.began_inside)
	{
		return 1;
	}
	if (!(hit.share < 1.0f))
	{
		return 0;
	}

	/* More of the ladder below is not its foot, and a slide is no floor to walk away on. */
	if (hit.contents & MOVER_CONTENTS_LADDER)
	{
		return 0;
	}
	if (r->slides && hit.slide)
	{
		return 0;
	}
	return 1;
}


/* Sets the velocity of a player who is held by the ladder with s->ladder_normal. */
static void Ladder_Climb (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w)
{
	const float		*normal;
	vec3_t			ahead;
	vec3_t			right;
	vec3_t			wish;
	vec3_t			level;
	vec3_t			rise;
	float			forward;
	float			side;
	float			flat;
	float			out;
	float			across;
	float			up;
	float			length;
	float			share;

	normal = s->ladder_normal;

	/* Only the signs of the keys count, so that a half pressed stick climbs as fast as a key. Two keys together are
	 * faster than one on purpose. */
	Ladder_Keys (in, &forward, &side);
	Mover_ViewDirs (in->view, ahead, right, NULL);
	Ladder_Combine (Ladder_Sign (forward), ahead, Ladder_Sign (side), right, wish);
	Ladder_Scale (wish, r->ladder_speed);

	/* The two directions along the face: level is (0 0 1) x normal, rise is normal x level, both written out. Many of the
	 * terms are 0, and what is left of the height of rise is just the flat length of the normal.
	 * Ladder_Find has made sure that this length is not 0. */
	flat = Ladder_Length (normal[0], normal[1], 0.0f);
	level[0] = Ladder_Round (-normal[1] / flat);
	level[1] = Ladder_Round (normal[0] / flat);
	level[2] = 0.0f;
	rise[0] = Ladder_Round (-normal[2] * level[1]);
	rise[1] = Ladder_Round (normal[2] * level[0]);
	rise[2] = flat;

	out = Ladder_Dot (wish, normal);
	across = Ladder_Dot (wish, level);
	up = Ladder_Dot (wish, rise);

	/* Who mainly wants to climb looks a little to one side most of the time, and should not slide off the edge by that.
	 * How far the view looks up or down says nothing about it, so up is left out. */
	length = Ladder_Length (out, across, 0.0f);
	if (length > 0.0f)
	{
		share = Ladder_Round (out / length);
		if (share <= r->ladder_angle)
		{
			across = Ladder_Round (across * r->ladder_dampen);
		}
	}

	/* The face stops the part that goes into it, so that part is turned into climbing, and its opposite into going down. */
	Ladder_Combine (across, level, Ladder_Round (up - out), rise, s->velocity);

	/* The key and not the box: the change must be felt at once, however long the crouch takes. */
	if (MOVER_ACTIVE_KEYS (in) & MOVER_KEY_CROUCH)
	{
		Ladder_Scale (s->velocity, r->ladder_crouch_share);
	}

	/* At the foot, going down only presses into the floor. Without this push the back key could not leave the ladder there.
	 * It comes after the crouch, which must not weaken it. out is asked first, because the other question may cost a sweep. */
	if (out > 0.0f && Ladder_AtFoot (s, r, w))
	{
		Ladder_Combine (1.0f, s->velocity, r->ladder_speed, normal, s->velocity);
	}
}


int Mover_Ladder (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w)
{
	vec3_t	normal;
	int		i;

	if (!Ladder_Find (s, in, r, w, normal))
	{
		s->on_ladder = 0;
		return 0;
	}

	/* Taken anew in every tick, so that the player can climb round a corner. */
	for (i = 0; i < 3; i++)
	{
		s->ladder_normal[i] = normal[i];
	}

	/* No question about a new press or a pause here: jumping off is not a jump from a floor. Returning 0 lets the rest of the
	 * tick go on as if there had been no ladder. */
	if (MOVER_ACTIVE_KEYS (in) & MOVER_KEY_JUMP)
	{
		for (i = 0; i < 3; i++)
		{
			s->velocity[i] = Ladder_Round (r->ladder_jump_speed * normal[i]);
		}
		s->on_ladder = 0;
		return 0;
	}

	Ladder_Climb (s, in, r, w);
	s->on_ladder = 1;
	return 1;
}


/* Questions
 *
 * 1. How level is "level"? The description says "straight up or down" and gives no tolerance. Here a normal with no more than
 *    0.001 in the flat counts as level, about 0.06 degrees. See LADDER_LEVEL_LIMIT.
 * 2. A player on a ladder whose sweep begins inside something solid keeps the old normal. If that old normal is itself level
 *    or 0 0 0 (a broken or badly stored state), there is no direction to climb in, so the player is let go.
 * 3. began_inside is asked before everything else about the hit. If the box began inside something and the sweep still
 *    reports a ladder further on, the old normal is kept all the same, and nobody new catches that ladder.
 * 4. At the foot the limit is exactly out > 0, as described. A player there who moves exactly sideways along a turned ladder
 *    has an out that is 0 except for rounding, and the last digit then decides about the full push away from the ladder. It
 *    is the same on every computer, but may differ from today's game. Is a small tolerance wanted?
 * 5. Who catches a ladder and jumps off it in the same tick gets the new ladder_normal, although on_ladder is 0 afterwards.
 *    The header says that the normal is only valid with on_ladder 1, so nobody should read it.
 * 6. A frozen player is treated like a walking one, since the description says that this is not asked. The header (decision 23)
 *    wants the ladder of a frozen player to stay as it is, so the caller must not call this function for one.
 */
