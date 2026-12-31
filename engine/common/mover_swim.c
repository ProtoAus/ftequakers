/* mover_swim.c: depth in a liquid, swimming, finding an edge, climbing out of the water.
 * Written from a description (clean room, 29 Dec 2026).
 *
 * This program is free software; you can redistribute it and/or modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either version 2 of the License, or (at your option) any later
 * version. It is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied
 * warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 *
 * About the sums in this file: some processors join a product and a sum into one step with one rounding, others round
 * twice. Server and players must agree to the last bit. The product of two floats is always exact in a double, so with
 * such products there is only one rounding either way. That is why they are reckoned as doubles and then stored as floats.
 */

#ifdef MOVER_STANDALONE
#include <math.h>
#include <stddef.h>
#else
#include "quakedef.h"
#endif
#include "mover.h"

/* Lowest and highest point that are asked for a liquid: this far above the feet, and this far below the top of the box. */
#define SWIM_POINT_ABOVE_FEET		1.0f
#define SWIM_POINT_BELOW_TOP		2.0f

/* An edge may be this much higher than the eye. */
#define SWIM_EDGE_ABOVE_EYE			8.0f

/* A climb with less time left than this is over. Without it the rounding could add a whole tick. */
#define SWIM_CLIMB_TIME_LEFT		0.0001f


/* ------------------------------------------------------------------------------------------------------------
 * Helpers
 * ------------------------------------------------------------------------------------------------------------ */

/* base + a * b, the same on every computer, see the top of the file. */
static float Swim_Plus (float base, float a, float b)
{
	double sum;

	sum = (double) base + (double) a * (double) b;
	return (float) sum;
}

static float Swim_Length (const float v[3])
{
	double sum;

	sum = (double) v[0] * (double) v[0] + (double) v[1] * (double) v[1] + (double) v[2] * (double) v[2];
	return (float) sqrt (sum);
}

/* The liquid at a point straight above the feet, 0 if there is none. Where several overlap, the worst one counts. */
static int Swim_LiquidAt (const mover_state_t *s, float above_feet, const mover_world_t *w)
{
	vec3_t point;
	int bits;

	point[0] = s->origin[0];
	point[1] = s->origin[1];
	point[2] = s->origin[2] + above_feet;
	bits = w->contents (w->ctx, point);

	if (bits & MOVER_CONTENTS_LAVA)
	{
		return MOVER_CONTENTS_LAVA;
	}
	if (bits & MOVER_CONTENTS_SLIME)
	{
		return MOVER_CONTENTS_SLIME;
	}
	if (bits & MOVER_CONTENTS_WATER)
	{
		return MOVER_CONTENTS_WATER;
	}
	return 0;
}

/* The keys that act. The dead and the frozen have none. */
static unsigned Swim_Keys (const mover_input_t *in)
{
	if (in->kind != MOVER_KIND_WALKING)
	{
		return 0;
	}
	return MOVER_ACTIVE_KEYS (in);
}

/* What the swimmer wants: writes the direction with length 1 and returns the speed, before water_speed_share.
 * Without any wish both are 0. Mover_Wish cannot be used here: in water, looking up lifts more, the jump key counts as a
 * wish, no keys mean sinking, and a low box weakens the keys on the bottom only. */
static float Swim_Wish (const mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, vec3_t dir)
{
	unsigned keys;
	float ahead_wish, side_wish, up_wish;
	float top, flat, scale, lift, length;
	double sum[3];
	vec3_t ahead, right;
	int i;

	keys = Swim_Keys (in);
	ahead_wish = 0;
	side_wish = 0;
	up_wish = 0;

	if (in->kind == MOVER_KIND_WALKING)
	{
		ahead_wish = in->forward;
		side_wish = in->side;
		up_wish = in->up;
	}
	if ((ahead_wish > 0 && (in->forbid & MOVER_KEY_FORWARD)) || (ahead_wish < 0 && (in->forbid & MOVER_KEY_BACK)))
	{
		ahead_wish = 0;
	}
	if ((side_wish > 0 && (in->forbid & MOVER_KEY_RIGHT)) || (side_wish < 0 && (in->forbid & MOVER_KEY_LEFT)))
	{
		side_wish = 0;
	}

	top = r->top_speed;
	if ((keys & MOVER_KEY_SPEED) && !(r->speed_key == MOVER_SPEED_KEY_FASTER_UPRIGHT && s->began_low_box))
	{
		top = top * r->speed_key_factor;
	}

	/* Only the flat keys decide whether the wish is too large, but the wish upwards shrinks with them, so that the
	 * direction stays the one the player asked for. */
	flat = (float) sqrt ((double) ahead_wish * (double) ahead_wish + (double) side_wish * (double) side_wish);
	if (flat > top)
	{
		scale = top / flat;
		ahead_wish = ahead_wish * scale;
		side_wish = side_wish * scale;
		up_wish = up_wish * scale;
	}

	/* Crouching makes slow on the bottom only, and there the box as the tick began counts, not the present one and not the
	 * key. It comes before the rest of the wish, because the extra lift shrinks with the keys, but the pull of the jump key
	 * and the sinking do not. */
	if (s->on_floor && s->began_low_box)
	{
		ahead_wish = ahead_wish * r->crouch_speed_share;
		side_wish = side_wish * r->crouch_speed_share;
		up_wish = up_wish * r->crouch_speed_share;
	}

	Mover_ViewDirs (in->view, ahead, right, NULL);
	for (i = 0; i < 3; i++)
	{
		sum[i] = (double) ahead_wish * (double) ahead[i] + (double) side_wish * (double) right[i];
	}

	if (keys & MOVER_KEY_JUMP)
	{
		/* The plain top speed on purpose: the speed key does not change how strongly the jump key pulls upwards. */
		sum[2] += (double) r->top_speed;
	}
	else if (ahead_wish != 0 || side_wish != 0 || up_wish != 0)
	{
		/* Extra help towards the surface, but never extra pull towards the bottom. */
		lift = (float) (2.0 * (double) ahead_wish * (double) ahead[2]);
		if (lift < 0)
		{
			lift = 0;
		}
		if (lift > r->top_speed)
		{
			lift = r->top_speed;
		}
		sum[2] += (double) up_wish;
		sum[2] += (double) lift;
	}
	else
	{
		sum[2] = -(double) r->sink_speed;
	}

	for (i = 0; i < 3; i++)
	{
		dir[i] = (float) sum[i];
	}

	/* Opposite wishes can cancel each other, and then there is no direction to divide out. */
	length = Swim_Length (dir);
	if (!(length > 0))
	{
		dir[0] = 0;
		dir[1] = 0;
		dir[2] = 0;
		return 0;
	}
	for (i = 0; i < 3; i++)
	{
		dir[i] = dir[i] / length;
	}

	if (length > top)
	{
		return top;
	}
	return length;
}

/* Moves the player for one tick with this carry on top of the own speed. */
static void Swim_MoveBox (mover_state_t *s, const float carry[3], int where, const mover_input_t *in, const mover_rules_t *r,
	const mover_world_t *w, mover_report_t *rep)
{
	mover_body_t body;
	int i;

	for (i = 0; i < 3; i++)
	{
		body.origin[i] = s->origin[i];
		body.velocity[i] = s->velocity[i] + carry[i];
		body.carry[i] = carry[i];
		/* The report has the view that is valid now; that of the input is old once a door was passed. */
		body.view[i] = rep->view[i];
	}
	Mover_Box (s, r, &body.box);

	(void) Mover_Travel (&body, r->tick_s, where, in, r, w, rep);

	for (i = 0; i < 3; i++)
	{
		s->origin[i] = body.origin[i];
		/* The carry of the body, not that of the input: a door turns it together with the speed. */
		s->velocity[i] = body.velocity[i] - body.carry[i];
	}
}


/* ------------------------------------------------------------------------------------------------------------
 * Functions of the header
 * ------------------------------------------------------------------------------------------------------------ */

int Mover_Depth (const mover_state_t *s, const mover_box_t *box, const mover_world_t *w, int *liquid)
{
	float height;
	int lowest;

	height = box->maxs[2] - box->mins[2];
	lowest = Swim_LiquidAt (s, SWIM_POINT_ABOVE_FEET, w);

	if (liquid != NULL)
	{
		*liquid = lowest;
	}

	/* Each point counts only if all below it are wet, so water hanging above dry feet is no depth. */
	if (!lowest)
	{
		return 0;
	}
	if (!Swim_LiquidAt (s, height * 0.5f, w))
	{
		return 1;
	}
	if (!Swim_LiquidAt (s, height - SWIM_POINT_BELOW_TOP, w))
	{
		return 2;
	}
	return 3;
}

void Mover_Swim (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w, mover_report_t *rep)
{
	vec3_t dir;
	float lost, now, wanted, missing, speed, pull;
	int i;

	/* In the tick in which a climb starts, the upward speed belongs to the climb. */
	if ((Swim_Keys (in) & MOVER_KEY_JUMP) && !(s->climb_out_s > 0))
	{
		if (rep->liquid == MOVER_CONTENTS_LAVA)
		{
			s->velocity[2] = r->lava_rise_speed;
		}
		else if (rep->liquid == MOVER_CONTENTS_SLIME)
		{
			s->velocity[2] = r->slime_rise_speed;
		}
		else
		{
			s->velocity[2] = r->water_rise_speed;
		}
	}

	/* Water brakes in all directions, and strong friction may stop the player but never turn the speed round. */
	lost = r->tick_s * r->friction * s->grip;
	if (lost > 1)
	{
		lost = 1;
	}
	for (i = 0; i < 3; i++)
	{
		s->velocity[i] = Swim_Plus (s->velocity[i], -lost, s->velocity[i]);
	}
	now = Swim_Length (s->velocity);

	/* The whole speed is compared, not the part along the wish: who is fast cannot turn before having slowed down. */
	wanted = Swim_Wish (s, in, r, dir);
	missing = Swim_Plus (-now, wanted, r->water_speed_share);
	if (missing > 0)
	{
		speed = wanted * r->water_speed_share;
		pull = r->ground_accel * r->tick_s * speed * s->grip;
		if (pull > missing)
		{
			pull = missing;
		}
		for (i = 0; i < 3; i++)
		{
			s->velocity[i] = Swim_Plus (s->velocity[i], pull, dir[i]);
		}
	}

	if (s->on_floor)
	{
		/* Walking makes stairs under water work, and it adds and takes off the carry itself. The up or down speed is left
		 * in: under water it lets a player sink onto the bottom while standing, and rise from it by looking up. */
		Mover_Walk (s, in, r, w, rep);
	}
	else
	{
		Swim_MoveBox (s, in->carry, MOVER_WHERE_WATER, in, r, w, rep);
	}
}

int Mover_FindEdge (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w)
{
	mover_box_t box, upper_half;
	mover_hit_t wall, way, ledge;
	float turn_only[3];
	vec3_t ahead, from, to, into_wall;
	float along, half, lift, length;

	Mover_Box (s, r, &box);
	if (Mover_Depth (s, &box, w, NULL) != 2)
	{
		return 0;
	}
	if (s->velocity[2] < -r->climb_out_max_fall)
	{
		return 0;
	}

	/* Who looks down at the water or up at the sky while swimming to the rim still wants to get out there. */
	turn_only[0] = 0;
	turn_only[1] = in->view[1];
	turn_only[2] = 0;
	Mover_ViewDirs (turn_only, ahead, NULL, NULL);

	along = (float) ((double) s->velocity[0] * (double) ahead[0] + (double) s->velocity[1] * (double) ahead[1]);
	if (along < 0)
	{
		return 0;
	}

	/* Is there a wall or a slope, however gentle, in front of the upper half? A box always begins at its feet, so the half
	 * box is a lower box that starts higher up. */
	half = (box.maxs[2] - box.mins[2]) * 0.5f;
	upper_half = box;
	upper_half.maxs[2] = box.maxs[2] - half;

	from[0] = s->origin[0];
	from[1] = s->origin[1];
	from[2] = s->origin[2] + half;
	to[0] = Swim_Plus (from[0], r->climb_out_reach, ahead[0]);
	to[1] = Swim_Plus (from[1], r->climb_out_reach, ahead[1]);
	to[2] = from[2];
	w->sweep (w->ctx, from, to, &upper_half, MOVER_WHY_ROOM, &wall);
	if (wall.began_inside || !(wall.share < 1))
	{
		return 0;
	}

	/* Is there room for the whole player above the edge? */
	lift = (s->low_box ? r->eye_crouch : r->eye_stand) + SWIM_EDGE_ABOVE_EYE;
	from[2] = s->origin[2] + lift;
	to[2] = from[2];
	w->sweep (w->ctx, from, to, &box, MOVER_WHY_ROOM, &way);
	if (way.began_inside || way.share < 1)
	{
		return 0;
	}

	/* Is there something to stand on behind the edge? Otherwise the climb would end in a fall on the other side. */
	to[0] = way.end[0];
	to[1] = way.end[1];
	to[2] = way.end[2] - lift;
	w->sweep (w->ctx, way.end, to, &box, MOVER_WHY_ROOM, &ledge);
	if (ledge.began_inside || !(ledge.share < 1) || ledge.normal[2] < r->floor_steepness)
	{
		return 0;
	}

	/* Straight at the wall, so that a player who looks at it from the side does not slide along the rim. */
	into_wall[0] = -wall.normal[0];
	into_wall[1] = -wall.normal[1];
	into_wall[2] = 0;
	length = Swim_Length (into_wall);
	if (!(length > 0))
	{
		return 0;
	}

	s->climb_out_dir[0] = into_wall[0] / length;
	s->climb_out_dir[1] = into_wall[1] / length;
	s->climb_out_s = r->climb_out_time_s;
	s->velocity[2] = r->climb_out_speed;
	return 1;
}

void Mover_ClimbOut (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w, mover_report_t *rep)
{
	static const float no_carry[3] = { 0, 0, 0 };
	mover_box_t box;
	float left;
	int depth;

	if (!(s->climb_out_s > 0))
	{
		return;
	}

	/* Asked before the move: the tick after the player has left the water still belongs to the climb, and its push
	 * carries the player over the edge. */
	Mover_Box (s, r, &box);
	depth = Mover_Depth (s, &box, w, NULL);

	/* Anew in every tick, because the wall below the edge stops the player until the feet are high enough. */
	s->velocity[0] = r->climb_out_flat_speed * s->climb_out_dir[0];
	s->velocity[1] = r->climb_out_flat_speed * s->climb_out_dir[1];

	Swim_MoveBox (s, no_carry, MOVER_WHERE_AIR, in, r, w, rep);

	left = s->climb_out_s - r->tick_s;
	if (depth == 0 || left < SWIM_CLIMB_TIME_LEFT)
	{
		left = 0;
	}
	s->climb_out_s = left;
}


/* ------------------------------------------------------------------------------------------------------------
 * Questions
 *
 *  1. The description does not mention dead and frozen players. The header says that no keys act for them, so in Mover_Swim
 *     they count as players without keys: a dead swimmer sinks with sink_speed. Is that right?
 *  2. Mover_FindEdge does not look at in->kind, since keys play no part in it. So a dead player who drifts towards an edge
 *     would climb out. If that is not wanted, the caller should not ask for the dead.
 *  3. In the tick in which a climb starts, a pressed jump key does not set velocity[2], but its wish upwards (step 3 of the
 *     description) still acts, because only step 1 names the exception.
 *  4. The header says that a low box weakens the keys on the bottom, but not whether the present box counts or the one at the
 *     start of the tick. The description says the one at the start (began_low_box), and was followed. The header should say
 *     so too, at Mover_Swim and at Mover_KeyScale.
 *  5. "Flat enough to stand on" is taken as normal[2] of at least rules.floor_steepness, so a ledge exactly at the limit
 *     counts. For the upper half of the box any face counts, so an overhang in front of it can start a climb as well.
 *  6. The header says that mins[2] of a box is 0. So the upper half of the box is passed as a box of half the height that
 *     starts half the height above the feet. The space it covers is the same.
 *  7. The ledge is judged by its steepness only, so a gentle slide brush counts as a place to stand. The way straight up from
 *     the present place to the lifted one is not tested, only the lifted place itself.
 *  8. A door passed during a climb turns the speed, but climb_out_dir stays, as the description says. The next tick of the
 *     climb then pushes in the old direction. Should it be turned?
 *  9. The header wants Mover_LimitSpeed after friction. Inside Mover_Swim that is not possible for the caller, and this file
 *     may not call it, so the speed is not limited between slowing down and the move.
 * ------------------------------------------------------------------------------------------------------------ */
