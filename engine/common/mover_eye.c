/* mover_eye.c: how high the player's eye is above the feet, by the posture and under a low ceiling.
 * Written from a description (clean room, 30 Dec 2026).
 *
 * This program is free software; you can redistribute it and/or modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either version 2 of the License, or (at your option) any
 * later version. It comes WITHOUT ANY WARRANTY. See the GNU General Public License for more details.
 */

#ifdef MOVER_STANDALONE
#include <math.h>
#include <stddef.h>
#include <string.h>
#else
#include "quakedef.h"
#endif
#include "mover.h"


/* A compiler may join a product and a sum into one step, or keep more digits in between than a float has. Both change the
 * last bit of the result, and not on every computer alike. So every sum and every product here goes through one of these two
 * helpers: the volatile variable forces the result into a plain float before anything else is done with it. */
static float Eye_Add (float a, float b)
{
	volatile float	sum = a + b;

	return sum;
}

static float Eye_Times (float a, float b)
{
	volatile float	product = a * b;

	return product;
}

/* The eye as the posture alone wants it, without a look at the ceiling. */
static float Eye_ByPosture (const mover_state_t *s, const mover_rules_t *r)
{
	float	share, soft, way;

	share = Mover_CrouchShare (s, r);

	/* The two ends are answered straight from the rules, because the sum below could miss them by a last bit. */
	if (share <= 0.0f)
		return r->eye_stand;
	if (share >= 1.0f)
		return r->eye_crouch;

	/* The share runs evenly in time. Bent like this, the eye starts and stops without a jerk. */
	soft = Eye_Times (Eye_Times (share, share), Eye_Add (3.0f, -Eye_Times (2.0f, share)));
	way = Eye_Add (r->eye_crouch, -r->eye_stand);

	return Eye_Add (r->eye_stand, Eye_Times (way, soft));
}

float Mover_Eye (const mover_state_t *s, const mover_rules_t *r, const mover_world_t *w)
{
	float		eye, low, rise;
	mover_box_t	box;
	mover_hit_t	hit;
	vec3_t		to;

	eye = Eye_ByPosture (s, r);

	if (w == NULL || !(r->eye_head_room > 0.0f))
		return eye;

	Mover_Box (s, r, &box);

	/* The search has to begin where the head is surely free. The player fits into the present box, so a head that ends at the
	 * top of that box touches nothing, even if the eye of this posture would be higher than the box. */
	low = Eye_Add ((eye < box.maxs[2]) ? eye : box.maxs[2], -r->eye_head_room);
	if (low < 0.0f)
		low = 0.0f;

	if (!(eye > low))
		return eye;

	rise = Eye_Add (eye, -low);

	/* The full width of the player is kept, so that a ceiling which only covers a shoulder counts as well. The top is where the
	 * room for the head ends, so the way this box can rise is the way the eye can rise. */
	box.maxs[2] = Eye_Add (low, r->eye_head_room);

	to[0] = s->origin[0];
	to[1] = s->origin[1];
	to[2] = Eye_Add (s->origin[2], rise);

	w->sweep (w->ctx, s->origin, to, &box, MOVER_WHY_EYE, &hit);

	/* Asked first, because the share says nothing useful about a box that was stuck from the start. */
	if (hit.began_inside || hit.stayed_inside)
		return low;

	/* A free way gives the eye of the posture itself, not a sum that may miss it by a last bit. */
	if (hit.share >= 1.0f)
		return eye;

	return Eye_Add (low, Eye_Times (hit.share, rise));
}


/* Questions
 *
 * 1. "Nothing met" is read as a share of 1 from a box that did not begin inside something. If the world reports began_inside
 *    together with a share of 1 (the box began inside and came free), the answer is low, not eye.
 * 2. If eye_head_room is larger than the present box or than the eye, low is 0 and the box of the sweep is eye_head_room high,
 *    which is higher than the player. It can then begin inside a ceiling under which the player fits, and the eye is at the
 *    feet. The description gives no other rule for this, so it is left like that.
 * 3. The header says the head has eye_head_room above the eye under a low ceiling. If the box begins inside something, the
 *    answer low cannot promise that. The description counts here.
 * 4. An eye_head_room below 0 is treated like 0: the ceiling does not count.
 */
