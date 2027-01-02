/* mover_floor.c: what is below the player, landing, walking with stairs, following the floor.
 * Written from a description (clean room, 29 Dec 2026).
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
#else
#include "quakedef.h"
#endif
#include "mover.h"

/* Added to the way up and down of a stair attempt, units. Without it a stair of exactly step_height would stop the player. */
#define MOVERFLOOR_STAIR_EXTRA		0.03125f

/* Two speeds count as equal if they differ by less than one millionth. This is the factor for their squares, so twice that. */
#define MOVERFLOOR_SAME_SQUARE		1.000002f


/* ------------------------------------------------------------------------------------------------------------
 * Small helpers
 * ------------------------------------------------------------------------------------------------------------ */

/* Products and sums that decide something go through these two. Some compilers join a product and a sum into one step with
 * other rounding, even across statements, and some keep more digits than a float has. Then server and player could take
 * different branches. The volatile variable forces one rounding to float after each step. */
static float MoverFloor_Mul (float a, float b)
{
	volatile float	product = a * b;

	return product;
}

static float MoverFloor_Add (float a, float b)
{
	volatile float	sum = a + b;

	return sum;
}

static void MoverFloor_Copy (const vec3_t in, vec3_t out)
{
	out[0] = in[0];
	out[1] = in[1];
	out[2] = in[2];
}

/* Squares are enough for every comparison in this file, so no root is needed. */
static float MoverFloor_FlatSquare (float x, float y)
{
	return MoverFloor_Add (MoverFloor_Mul (x, x), MoverFloor_Mul (y, y));
}

static float MoverFloor_FlatWaySquare (const vec3_t from, const vec3_t to)
{
	return MoverFloor_FlatSquare (MoverFloor_Add (to[0], -from[0]), MoverFloor_Add (to[1], -from[1]));
}

/* One share of gravity, reckoned in the order in which the header writes it, so that the limits come out exactly. */
static float MoverFloor_GravityShare (const mover_rules_t *r)
{
	volatile float	share;

	share = MoverFloor_Mul (MoverFloor_Mul (r->gravity, r->gravity_factor), r->tick_s);
	share = share / (float) r->gravity_parts;
	return share;
}

/* A sweep straight up (rise above 0) or straight down (rise below 0). */
static void MoverFloor_SweepUpDown (const mover_world_t *w, const vec3_t from, const mover_box_t *box, float rise, int why,
	mover_hit_t *hit)
{
	vec3_t	to;

	to[0] = from[0];
	to[1] = from[1];
	to[2] = MoverFloor_Add (from[2], rise);
	w->sweep (w->ctx, from, to, box, why, hit);
}

/* A face at the very end of the way may be reported with share 1 and an entity. It counts, since a floor exactly
 * floor_gap away can still be stood on. */
static int MoverFloor_Touched (const mover_hit_t *hit)
{
	return hit->share < 1.0f || hit->ent != MOVER_NO_ENT;
}

static int MoverFloor_Gentle (const mover_hit_t *hit, const mover_rules_t *r)
{
	return hit->normal[2] >= r->floor_steepness;
}

/* With slides switched off a slide brush is an ordinary brush. */
static int MoverFloor_IsSlide (const mover_hit_t *hit, const mover_rules_t *r)
{
	return r->slides && hit->slide != 0;
}


/* ------------------------------------------------------------------------------------------------------------
 * Looking down
 * ------------------------------------------------------------------------------------------------------------ */

/* Also used for a player inside something solid. Whatever the world said about that must not look like a floor. */
static void MoverFloor_SetNothing (const vec3_t feet, float gap, mover_floor_t *out)
{
	out->kind = MOVER_FLOOR_NOTHING;
	out->too_steep = 0;
	out->distance = gap;

	out->hit.share = 1.0f;
	out->hit.end[0] = feet[0];
	out->hit.end[1] = feet[1];
	out->hit.end[2] = MoverFloor_Add (feet[2], -gap);
	out->hit.normal[0] = 0.0f;
	out->hit.normal[1] = 0.0f;
	out->hit.normal[2] = 0.0f;
	out->hit.plane_dist = 0.0f;
	out->hit.ent = MOVER_NO_ENT;
	out->hit.contents = 0;
	out->hit.slide = 0;
	out->hit.began_inside = 0;
	out->hit.stayed_inside = 0;
}

/* The whole box reports only the first face it meets. If that is steep, one corner may still have a floor under it, so
 * each quarter of the box is asked by itself. A gentle face of a slide brush counts as well. Changes hit only if a floor
 * is found. */
static int MoverFloor_FindCorner (const vec3_t feet, const mover_box_t *box, const mover_rules_t *r, const mover_world_t *w,
	mover_hit_t *hit)
{
	mover_box_t	quarter;
	mover_hit_t	answer;
	float		middle_x, middle_y;
	int			i;

	middle_x = 0.5f * MoverFloor_Add (box->mins[0], box->maxs[0]);
	middle_y = 0.5f * MoverFloor_Add (box->mins[1], box->maxs[1]);

	/* The order decides which floor is taken if two corners find different ones:
	 * low x low y, high x high y, low x high y, high x low y. */
	for (i = 0; i < 4; i++)
	{
		quarter = *box;
		if (i == 1 || i == 3)
			quarter.mins[0] = middle_x;
		else
			quarter.maxs[0] = middle_x;
		if (i == 1 || i == 2)
			quarter.mins[1] = middle_y;
		else
			quarter.maxs[1] = middle_y;

		MoverFloor_SweepUpDown (w, feet, &quarter, -r->floor_gap, MOVER_WHY_FLOOR, &answer);
		if (answer.began_inside || !MoverFloor_Touched (&answer))
			continue;
		if (!MoverFloor_Gentle (&answer, r))
			continue;

		*hit = answer;
		return 1;
	}

	return 0;
}

void Mover_LookDown (const mover_state_t *s, const mover_rules_t *r, const mover_world_t *w, mover_floor_t *out)
{
	mover_box_t	box;

	Mover_Box (s, r, &box);
	MoverFloor_SweepUpDown (w, s->origin, &box, -r->floor_gap, MOVER_WHY_FLOOR, &out->hit);

	if (out->hit.began_inside || !MoverFloor_Touched (&out->hit))
	{
		MoverFloor_SetNothing (s->origin, r->floor_gap, out);
		return;
	}

	out->too_steep = !MoverFloor_Gentle (&out->hit, r);

	/* Before the kind is judged, because the face of the corner decides it then. A steep slide brush under the middle of the
	 * box does not keep the player from standing beside it either. Who rises too fast to stand needs no such help. */
	if (out->too_steep
		&& r->ledge_help
		&& s->velocity[2] <= r->leave_speed
		&& MoverFloor_FindCorner (s->origin, &box, r, w, &out->hit))
	{
		out->too_steep = 0;
	}

	if (MoverFloor_IsSlide (&out->hit, r))
	{
		out->kind = MOVER_FLOOR_SLIDE;
	}
	else if (!out->too_steep)
	{
		out->kind = MOVER_FLOOR_STAND;
	}
	else
	{
		out->kind = MOVER_FLOOR_STEEP;
	}

	/* Last, because a corner may have put its own answer in place of that of the whole box. */
	out->distance = MoverFloor_Add (s->origin[2], -out->hit.end[2]);
}


/* ------------------------------------------------------------------------------------------------------------
 * Landing
 * ------------------------------------------------------------------------------------------------------------ */

/* A slide keeps the player from standing. The one exception: who presses the jump key on a slide that allows jumps stands
 * there like on a floor, to jump from it in this tick or to wait until the pause between jumps is over. */
static int MoverFloor_SlideForbids (const mover_state_t *s, const mover_floor_t *f, const mover_input_t *in,
	const mover_rules_t *r, int when)
{
	int		flags, key_counts;

	if (f->kind != MOVER_FLOOR_SLIDE && (!r->slides || s->slide == 0))
		return 0;

	/* s->slide may be from before the move and not know the brush that is below now, so the flags of that brush count too. */
	flags = s->slide;
	if (f->kind == MOVER_FLOOR_SLIDE)
		flags |= f->hit.slide;

	/* Where holding is not enough, only a fresh press counts, and only at the start: a player who lands at the end could not
	 * jump in the next tick, because the key is no fresh press any more by then. */
	key_counts = r->hold_to_jump || (when == MOVER_WHEN_START && (s->held & MOVER_KEY_JUMP) == 0);

	if (key_counts
		&& in->kind == MOVER_KIND_WALKING
		&& r->slides
		&& (flags & MOVER_SLIDE_JUMP) != 0
		&& (flags & MOVER_SLIDE_HOLD) == 0
		&& (MOVER_ACTIVE_KEYS (in) & MOVER_KEY_JUMP) != 0)
	{
		return 0;
	}

	return 1;
}

/* Exactly leave_speed still lands. A player in the air is judged more strictly at the start of a tick: there the share of
 * gravity that is due counts as if it were still to be added to the rise. */
static int MoverFloor_RisesTooFast (const mover_state_t *s, const mover_rules_t *r, int when, float share)
{
	float	rise;

	rise = s->velocity[2];
	if (when == MOVER_WHEN_START && !s->on_floor && r->landing != MOVER_LANDING_PLAIN)
		rise = MoverFloor_Add (rise, share);

	return rise > r->leave_speed;
}

/* A slope can turn a fast player upwards so strongly that standing on it makes no sense. In two kinds of play such a player
 * stays in the air, touches the slope in the next tick and slides up along it. In the others the player lands and keeps the
 * flat speed, however steep the way up. The share of gravity counts at the start as in MoverFloor_RisesTooFast, and exactly
 * leave_speed still lands here too. */
static int MoverFloor_ThrownUp (const mover_state_t *s, const mover_floor_t *f, const mover_rules_t *r, int when, float share)
{
	vec3_t	rising, along;

	if (s->on_floor || (r->landing != MOVER_LANDING_SURF && r->landing != MOVER_LANDING_AHOP))
		return 0;

	MoverFloor_Copy (s->velocity, rising);
	if (when == MOVER_WHEN_START)
		rising[2] = MoverFloor_Add (rising[2], share);
	Mover_Deflect (rising, f->hit.normal, along, r);

	return along[2] > r->leave_speed;
}

int Mover_Land (const mover_state_t *s, const mover_floor_t *f, const mover_input_t *in, const mover_rules_t *r, int when,
	vec3_t speed)
{
	vec3_t	along;
	float	share, kept_square, along_square, limit;

	share = MoverFloor_GravityShare (r);
	MoverFloor_Copy (s->velocity, speed);

	if ((f->kind != MOVER_FLOOR_STAND && (f->kind != MOVER_FLOOR_SLIDE || f->too_steep))
		|| MoverFloor_SlideForbids (s, f, in, r, when)
		|| MoverFloor_RisesTooFast (s, r, when, share)
		|| MoverFloor_ThrownUp (s, f, r, when, share))
	{
		return 0;
	}

	speed[2] = 0.0f;

	/* Only a real landing can turn a fall into flat speed. Who walks down a slope must not gain from it in every tick. */
	if (s->on_floor || r->landing == MOVER_LANDING_PLAIN)
		return 1;

	/* The velocity counts exactly as it is at this moment. Gravity that is still to come is no part of the fall that ends
	 * here; the share is only for the limits above. */
	Mover_Deflect (s->velocity, f->hit.normal, along, r);

	/* Downhill the deflected speed is the longer one and the player gains. Uphill it is the shorter one, and the player keeps
	 * the old speed. A difference that is only rounding must not change the speed. */
	kept_square = MoverFloor_FlatSquare (s->velocity[0], s->velocity[1]);
	along_square = MoverFloor_FlatSquare (along[0], along[1]);
	limit = MoverFloor_Mul (kept_square, MOVERFLOOR_SAME_SQUARE);
	if (along_square > limit)
	{
		speed[0] = along[0];
		speed[1] = along[1];
	}

	return 1;
}

/* The box has to clear the lip entirely. Don't mistake a descending stair for a drop: walking would
 * follow a floor as far down as step_height. A steep face below that is not a stair. */
static int MoverFloor_ClearAhead (const mover_state_t *s, const mover_box_t *box, const mover_rules_t *r,
	const mover_world_t *w, float seconds)
{
	mover_hit_t	hit;
	vec3_t		ahead;
	int			i;

	for (i = 0; i < 2; i++)
		ahead[i] = MoverFloor_Add (s->origin[i], MoverFloor_Mul (s->velocity[i], seconds));
	ahead[2] = s->origin[2];
	w->sweep (w->ctx, s->origin, ahead, box, MOVER_WHY_ROOM, &hit);
	if (hit.began_inside || hit.stayed_inside || MoverFloor_Touched (&hit))
		return 0;

	MoverFloor_SweepUpDown (w, ahead, box, -r->floor_gap, MOVER_WHY_FLOOR, &hit);
	if (hit.began_inside || hit.stayed_inside || MoverFloor_Touched (&hit))
		return 0;
	if (r->ledge_help && r->step_height > r->floor_gap)
	{
		MoverFloor_SweepUpDown (w, ahead, box, -r->step_height, MOVER_WHY_FLOOR, &hit);
		if (hit.began_inside || hit.stayed_inside || (MoverFloor_Touched (&hit) && MoverFloor_Gentle (&hit, r)))
			return 0;
	}
	return 1;
}

/* Let the real sweep decide whether the falling player touches the top. It can remove vertical speed
 * without a tick of floor friction. A jump can use the lip to take off, so leave it alone. */
int Mover_PassesLip (const mover_state_t *s, const mover_floor_t *f, const mover_input_t *in,
	const mover_rules_t *r, const mover_world_t *w, int when, const mover_report_t *rep)
{
	mover_box_t	box;
	mover_state_t	steered;
	vec3_t		dir;
	float		speed, ahead = r->tick_s;

	if (s->on_floor || s->velocity[2] > 0 || f->distance < 0 || f->kind != MOVER_FLOOR_STAND ||
		f->hit.ent != 0 || f->hit.normal[2] != 1 || s->slide || s->on_ladder || s->began_depth ||
		in->kind != MOVER_KIND_WALKING || (in->keys & MOVER_KEY_JUMP) || in->hop_wait_s > 0 ||
		in->carry[0] || in->carry[1] || in->carry[2])
		return 0;
	if (s->velocity[2] == 0)
	{
		/* When the sweep already hit the top, measure one tick from that touch, not one tick
		 * from here. The rest of the move has already spent part of that time on the floor. */
		const mover_contact_t *c = &rep->contact[0];
		if (when != MOVER_WHEN_END || f->distance != 0 || rep->contact_count != 1 || rep->crossed ||
			c->from != MOVER_FROM_MOVE || c->hit.ent != 0 || c->hit.normal[2] != 1 || c->before[2] >= 0)
			return 0;
		ahead = MoverFloor_Mul (r->tick_s, c->hit.share);
	}

	Mover_Box (s, r, &box);
	if (when == MOVER_WHEN_END && Mover_Depth (s, &box, w, NULL))
		return 0;
	if (!MoverFloor_ClearAhead (s, &box, r, w, ahead))
		return 0;
	if (when == MOVER_WHEN_END)
		return 1;

	/* The start look knows this tick's steering. A player braking back onto the ledge must land. */
	steered = *s;
	Mover_LimitSpeed (&steered, r);
	speed = Mover_Wish (&steered, in, r, 1, dir);
	Mover_PushAir (&steered, dir, speed, r);
	return MoverFloor_ClearAhead (&steered, &box, r, w, r->tick_s);
}

void Mover_SetFloor (mover_state_t *s, const mover_floor_t *f, int landed, const vec3_t speed, const mover_rules_t *r)
{
	MoverFloor_Copy (speed, s->velocity);
	if (f->kind != MOVER_FLOOR_NOTHING)
		MoverFloor_Copy (f->hit.normal, s->floor_normal);

	if (landed)
	{
		/* Staying on a floor is no landing, so the count goes on. */
		if (!s->on_floor)
			s->ticks_since_landing = 0;
		s->on_floor = 1;
		s->floor_ent = f->hit.ent;
		s->grip = 1.0f;
		return;
	}

	s->on_floor = 0;
	s->floor_ent = MOVER_NO_ENT;

	/* Weak keys are only for a slow rise with nothing to stand on just below. */
	if (s->velocity[2] > 0.0f && s->velocity[2] <= r->leave_speed && (f->kind == MOVER_FLOOR_NOTHING || f->too_steep))
		s->grip = r->rising_grip;
	else
		s->grip = 1.0f;
}


/* ------------------------------------------------------------------------------------------------------------
 * Walking
 * ------------------------------------------------------------------------------------------------------------ */

/* An attempt gets its own report, so that a losing one leaves no contacts behind. What Mover_Travel may need to know or goes
 * on counting is copied from the main report. The two lists stay unfilled: they are valid only below their counts. */
static void MoverFloor_StartReport (const mover_report_t *main_rep, mover_report_t *own)
{
	int		i;

	own->contact_count = 0;
	own->contacts_lost = 0;
	own->touched_count = 0;
	own->touched_lost = 0;
	own->crossed = main_rep->crossed;
	own->landed = main_rep->landed;
	own->jumped = main_rep->jumped;
	own->left_floor = main_rep->left_floor;
	own->went_nowhere = 0;
	own->had_to_be_freed = 0;
	own->depth = main_rep->depth;
	own->liquid = main_rep->liquid;
	own->slide_now = 0;
	for (i = 0; i < 3; i++)
	{
		own->takeoff_from[i] = 0.0f;
		own->takeoff_to[i] = 0.0f;
		own->view[i] = main_rep->view[i];
	}
}

/* Done for every attempt, also a losing one: the game lets everything react that the player ran into. */
static void MoverFloor_JoinTouched (const mover_report_t *own, mover_report_t *main_rep)
{
	int		i, k;

	for (i = 0; i < own->touched_count; i++)
	{
		for (k = 0; k < main_rep->touched_count; k++)
		{
			if (main_rep->touched[k] == own->touched[i])
				break;
		}
		if (k < main_rep->touched_count)
			continue;

		if (main_rep->touched_count < MOVER_MAX_TOUCHED)
			main_rep->touched[main_rep->touched_count++] = own->touched[i];
		else
			main_rep->touched_lost++;
	}
	main_rep->touched_lost += own->touched_lost;
}

/* Done for the winner only. Mover_Travel cannot know that it worked for a stair, so its plain contacts get their origin here. */
static void MoverFloor_JoinWinner (const mover_report_t *own, mover_from_t plain_from, mover_report_t *main_rep)
{
	mover_contact_t	*place;
	int				i;

	for (i = 0; i < own->contact_count; i++)
	{
		if (main_rep->contact_count >= MOVER_MAX_CONTACTS)
		{
			main_rep->contacts_lost++;
			continue;
		}
		place = &main_rep->contact[main_rep->contact_count++];
		*place = own->contact[i];
		if (place->from == MOVER_FROM_MOVE)
			place->from = plain_from;
	}
	main_rep->contacts_lost += own->contacts_lost;

	/* These two went on from the values of the main report, so they replace them. */
	main_rep->crossed = own->crossed;
	MoverFloor_Copy (own->view, main_rep->view);

	main_rep->landed |= own->landed;
	main_rep->jumped |= own->jumped;
	main_rep->left_floor |= own->left_floor;
	main_rep->went_nowhere |= own->went_nowhere;
	main_rep->had_to_be_freed |= own->had_to_be_freed;
}

/* Puts the body back into the state. The carry of the body is taken off, not that of the input, since a door turns it. For the
 * same reason all three axes count, although only the flat part was added if the player is not under water. */
static void MoverFloor_TakeOver (const mover_body_t *b, mover_state_t *s)
{
	int		i;

	for (i = 0; i < 3; i++)
	{
		s->origin[i] = b->origin[i];
		s->velocity[i] = MoverFloor_Add (b->velocity[i], -b->carry[i]);
	}
}

/* Exactly walk_min_speed still walks. */
static int MoverFloor_TooSlow (const vec3_t velocity, const mover_rules_t *r)
{
	float	square, limit;

	square = MoverFloor_FlatSquare (velocity[0], velocity[1]);
	square = MoverFloor_Add (square, MoverFloor_Mul (velocity[2], velocity[2]));
	limit = MoverFloor_Mul (r->walk_min_speed, r->walk_min_speed);
	return square < limit;
}

/* The way over a stair: up, ahead, down. b comes in as the body before the move. Returns 1 if this attempt beats the direct one;
 * then b is the result. Otherwise b is of no use. */
static int MoverFloor_TryStair (const mover_body_t *direct, const mover_input_t *in, const mover_rules_t *r,
	const mover_world_t *w, mover_body_t *b, mover_report_t *own)
{
	mover_hit_t	hit;
	vec3_t		from;
	float		reach, direct_way, stair_way;
	int			all_from_stair;

	/* In these two kinds of play the up or down speed is that of the stair attempt too, if it wins. */
	all_from_stair = r->landing == MOVER_LANDING_STANDARD || r->landing == MOVER_LANDING_SURF;

	MoverFloor_Copy (b->origin, from);
	reach = MoverFloor_Add (r->step_height, MOVERFLOOR_STAIR_EXTRA);

	/* Under a low ceiling a lower stair can still be climbed, so a way up that ends early is no reason to give up. */
	MoverFloor_SweepUpDown (w, b->origin, &b->box, reach, MOVER_WHY_STAIR, &hit);
	MoverFloor_Copy (hit.end, b->origin);

	/* Behind a door the two attempts cannot be compared any more: distances and directions mean something else there. */
	if (Mover_Travel (b, r->tick_s, MOVER_WHERE_FLOOR, in, r, w, own))
		return 1;

	/* Without a floor to stand on at the end it was no stair, but a rail with a drop behind it, or a wall. */
	MoverFloor_SweepUpDown (w, b->origin, &b->box, -reach, MOVER_WHY_STAIR, &hit);
	if (hit.began_inside || !MoverFloor_Touched (&hit) || !MoverFloor_Gentle (&hit, r))
		return 0;
	MoverFloor_Copy (hit.end, b->origin);

	/* A wedge that throws the player up is meant to do so. A stair attempt would put the player back on the floor. */
	if (all_from_stair && direct->velocity[2] > r->leave_speed)
		return 0;

	direct_way = MoverFloor_FlatWaySquare (from, direct->origin);
	stair_way = MoverFloor_FlatWaySquare (from, b->origin);
	if (stair_way < direct_way)
		return 0;

	/* The other kinds of play keep the boost of running up a wedge, even if the stair attempt gives the better place. */
	if (!all_from_stair)
		b->velocity[2] = direct->velocity[2];

	return 1;
}

void Mover_Walk (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w, mover_report_t *rep)
{
	mover_body_t	start, direct, stair;
	mover_report_t	direct_rep, stair_rep;
	int				under_water, crossed, stair_wins;

	under_water = rep->depth >= 2;

	MoverFloor_Copy (s->origin, start.origin);
	start.carry[0] = in->carry[0];
	start.carry[1] = in->carry[1];
	start.carry[2] = 0.0f;
	start.velocity[0] = MoverFloor_Add (s->velocity[0], start.carry[0]);
	start.velocity[1] = MoverFloor_Add (s->velocity[1], start.carry[1]);
	start.velocity[2] = s->velocity[2];
	/* In water a vertical booster is a plain speed for the move, also for a player who stands on the bottom. */
	if (under_water)
	{
		start.carry[2] = in->carry[2];
		start.velocity[2] = MoverFloor_Add (s->velocity[2], start.carry[2]);
	}
	/* The view of the report, not of the input: a door may have turned it earlier in this tick. */
	MoverFloor_Copy (rep->view, start.view);
	Mover_Box (s, r, &start.box);

	/* Under water there is no lowest speed: a player who only sinks slowly has to be moved as well. */
	if (!under_water && MoverFloor_TooSlow (start.velocity, r))
	{
		/* The carry comes off here too. The player's own speed then just cancels the carry. */
		start.velocity[0] = 0.0f;
		start.velocity[1] = 0.0f;
		start.velocity[2] = 0.0f;
		MoverFloor_TakeOver (&start, s);
		return;
	}

	direct = start;
	MoverFloor_StartReport (rep, &direct_rep);
	crossed = Mover_Travel (&direct, r->tick_s, MOVER_WHERE_FLOOR, in, r, w, &direct_rep);
	MoverFloor_JoinTouched (&direct_rep, rep);

	stair_wins = 0;
	if (!crossed && direct_rep.contact_count > 0)
	{
		stair = start;
		MoverFloor_StartReport (rep, &stair_rep);
		stair_wins = MoverFloor_TryStair (&direct, in, r, w, &stair, &stair_rep);
		MoverFloor_JoinTouched (&stair_rep, rep);

		if (stair_wins)
		{
			MoverFloor_JoinWinner (&stair_rep, MOVER_FROM_STAIR, rep);
			MoverFloor_TakeOver (&stair, s);
		}
	}

	if (!stair_wins)
	{
		MoverFloor_JoinWinner (&direct_rep, MOVER_FROM_MOVE, rep);
		MoverFloor_TakeOver (&direct, s);
	}
}


/* ------------------------------------------------------------------------------------------------------------
 * Following the floor
 * ------------------------------------------------------------------------------------------------------------ */

void Mover_Settle (mover_state_t *s, const mover_rules_t *r, const mover_world_t *w, int brush_slide, int area_slide)
{
	mover_box_t	box;
	mover_hit_t	hit;

	Mover_Box (s, r, &box);

	if (r->slides && ((brush_slide | area_slide) & MOVER_SLIDE_HOLD) != 0)
	{
		MoverFloor_SweepUpDown (w, s->origin, &box, -r->slide_hold_reach, MOVER_WHY_FLOOR, &hit);

		/* Unlike a floor, a face at the very end of the reach does not hold. So only the share counts here. */
		if (hit.began_inside || hit.share >= 1.0f)
			return;

		/* An area holds on whatever is in it. A brush holds only on itself, not on the floor beside it. */
		if ((area_slide & MOVER_SLIDE_HOLD) == 0 && (hit.slide & MOVER_SLIDE_HOLD) == 0)
			return;

		/* The part that leads away from the face has to go as well, or a fast player would come off at the next bend. */
		MoverFloor_Copy (hit.end, s->origin);
		Mover_Deflect (s->velocity, hit.normal, s->velocity, r);
		return;
	}

	if (!r->ledge_help)
		return;

	/* Without this a player who walks down stairs or over a crest would be in the air for a few ticks at every edge.
	 * The upward speed is not looked at: whether the player stands afterwards is up to Mover_Land. */
	MoverFloor_SweepUpDown (w, s->origin, &box, -r->step_height, MOVER_WHY_FLOOR, &hit);
	if (hit.began_inside || !MoverFloor_Touched (&hit))
		return;
	if (!MoverFloor_Gentle (&hit, r))
		return;
	MoverFloor_Copy (hit.end, s->origin);
}


/* ------------------------------------------------------------------------------------------------------------
 * Questions
 *
 *  1. A face at exactly floor_gap counts, one at exactly slide_hold_reach does not, but the header says that share 1 means
 *     "nothing hit". Here an answer that names an entity counts as a hit even with share 1 (floor, corner, stair, floor that
 *     drops), while a slide that holds needs a share below 1. The sweep of the adapter has to play along: it must name the entity
 *     of a face that is touched just at the end. If it stops a little before each face, a slide at exactly slide_hold_reach
 *     holds, and this file cannot tell.
 *  2. Mover_LookDown for a player inside something: hit is filled as for "nothing hit", and hit.end is the end of the way that
 *     was asked for (floor_gap below the feet), not the place of the feet.
 *  3. floor.distance is start height minus end height, as described. Far from the middle of the map it can be larger than
 *     floor_gap by a rounding error. It is not cut off.
 *  5. Mover_Walk, a stair attempt that passes a door "wins at once": there is no way down afterwards, so the player can be up to
 *     step_height + 1/32 above the floor behind the door. It also wins if the direct attempt was thrown up by a wedge.
 *  6. Mover_Walk, a stair attempt that ends on a gentle slide brush can win. The description only rules out faces that are not
 *     gentle.
 *  7. Mover_Walk, a way up that begins inside something: its end is taken as it is, and the way down decides whether the attempt
 *     is out.
 *  8. Mover_Walk, walk_min_speed is compared with the length over all three axes. It is not asked under water, and elsewhere the
 *     caller has set velocity[2] to 0, so this is the flat length. A player who is stopped in this way does not count as
 *     went_nowhere.
 *  9. Mover_Settle, "if no slide holds" is taken to mean the flags: if one of the two parameters has MOVER_SLIDE_HOLD (and slides
 *     is 1), the part for floors that drop is left out, even if the sweep found no face that can hold.
 * 10. Mover_Settle, a slide that holds, with a sweep that begins inside something: nothing changes, as for floors that drop.
 * 11. "Through a float variable" is done with volatile variables, because gcc may join a product and a sum across plain variables
 *     too. If the whole mover is built with -ffp-contract=off and without x87 arithmetic, plain variables are enough.
 * 12. Mover_Land, the header says that it reckons with the missing shares of gravity itself. By the description this is so only
 *     for the limits at the start of the tick. The speed kept comes from the velocity as it is, and at the end of the tick no
 *     share is reckoned at all. The description counts.
 * ------------------------------------------------------------------------------------------------------------ */
