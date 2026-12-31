/* mover_crouch.c: going down, getting up, room to stand, the box of the player, and how much crouching weakens the keys.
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


/* ----- time ----- */

/* Some compilers keep more digits than a float has, or join a multiplication and a subtraction into one step with a single
 * rounding. A change of posture could then last one tick longer on one computer than on another. A trip through memory
 * forces the same rounding everywhere. */
static float Crouch_Rounded (float value)
{
	volatile float	stored;

	stored = value;
	return stored;
}

/* The time left after one more tick. It may come out below 0: that is the sign that the change is over, so it is not cut. */
static float Crouch_OneTickLess (const mover_state_t *s, const mover_rules_t *r)
{
	float	tick_ms;

	tick_ms = Crouch_Rounded (r->tick_s * 1000.0f);
	return Crouch_Rounded (s->crouch_ms - tick_ms);
}

/* The time left after turning round, so that the player goes on from the same height. The part of the old way that is done
 * is the part of the new way that is still to go, in both directions.
 * It multiplies before it divides. The share itself is seldom an exact float, and a tiny error would push a time that should
 * reach exactly 0 below it, which costs a whole tick. */
static float Crouch_TurnedTime (float left_ms, float old_way_ms, float new_way_ms)
{
	float	done_ms;
	float	product;

	/* A way that takes no time counts as finished, so all of the new way lies ahead. */
	if (old_way_ms <= 0.0f)
	{
		return new_way_ms;
	}

	done_ms = Crouch_Rounded (old_way_ms - left_ms);
	product = Crouch_Rounded (done_ms * new_way_ms);
	return Crouch_Rounded (product / old_way_ms);
}


/* ----- changes of posture ----- */

static void Crouch_SetDown (mover_state_t *s)
{
	s->crouch = MOVER_CROUCH_DOWN;
	s->crouch_ms = 0.0f;
	s->low_box = 1;
}

/* Down only for want of room. The time does not run here. It is a mark that tells this player from one who is down because of
 * the key, since the way up begins one tick further on for the one who has been waiting. */
static void Crouch_SetWaiting (mover_state_t *s, const mover_rules_t *r)
{
	s->crouch = MOVER_CROUCH_DOWN;
	s->crouch_ms = r->crouch_up_ms;
	s->low_box = 1;
}

/* The caller has made sure that there is room. */
static void Crouch_SetStanding (mover_state_t *s)
{
	s->crouch = MOVER_CROUCH_STANDING;
	s->crouch_ms = 0.0f;
	s->low_box = 0;
}

/* The box keeps its height here: it changes only at the end of the way. */
static void Crouch_StartDown (mover_state_t *s, float left_ms, const mover_rules_t *r)
{
	if (r->crouch_down_ms <= 0.0f)
	{
		Crouch_SetDown (s);
		return;
	}

	s->crouch = MOVER_CROUCH_GOING_DOWN;
	s->crouch_ms = left_ms;
}

/* As above, for the other direction. With a low box the caller has made sure that there is room. */
static void Crouch_StartUp (mover_state_t *s, float left_ms, const mover_rules_t *r)
{
	if (r->crouch_up_ms <= 0.0f)
	{
		Crouch_SetStanding (s);
		return;
	}

	s->crouch = MOVER_CROUCH_GETTING_UP;
	s->crouch_ms = left_ms;
}

/* In the air nothing takes time. The feet move only if the box changes, so a change that began on the floor and ends here
 * with the box it already had leaves them alone. */
static void Crouch_InAir (mover_state_t *s, int key_held, const mover_rules_t *r, const mover_world_t *w)
{
	vec3_t	where;

	if (key_held)
	{
		if (!s->low_box)
		{
			s->origin[2] += r->crouch_feet_up;
		}
		Crouch_SetDown (s);
		return;
	}

	if (s->low_box)
	{
		/* No second try at the present height: close above a floor the player stays low until standing on it. */
		if (!Mover_RoomToStand (s, r, w, where))
		{
			Crouch_SetWaiting (s, r);
			return;
		}
		s->origin[2] = where[2];
	}
	Crouch_SetStanding (s);
}

/* On a floor or a slide, with the key held. */
static void Crouch_WayDown (mover_state_t *s, const mover_rules_t *r)
{
	float	left_ms;

	if (s->crouch == MOVER_CROUCH_GOING_DOWN)
	{
		left_ms = Crouch_OneTickLess (s, r);
		if (r->crouch_down_ms <= 0.0f || left_ms < 0.0f)
		{
			Crouch_SetDown (s);
		}
		else
		{
			s->crouch_ms = left_ms;
		}
	}
	else if (!s->low_box)
	{
		/* Also for a player who was getting up with a tall box: nothing of the earlier way down is kept, so quick taps make
		 * nobody low sooner. */
		Crouch_StartDown (s, r->crouch_down_ms, r);
	}
	else if (s->crouch == MOVER_CROUCH_GETTING_UP)
	{
		/* The box is low already, so only the eye is on its way. It goes on from exactly where it is, without a jump. */
		Crouch_StartDown (s, Crouch_TurnedTime (s->crouch_ms, r->crouch_up_ms, r->crouch_down_ms), r);
	}
	else
	{
		/* This also wipes out the mark of a player who was waiting for room. */
		Crouch_SetDown (s);
	}
}

/* On a floor or a slide, with the key not held. */
static void Crouch_WayUp (mover_state_t *s, const mover_rules_t *r, const mover_world_t *w)
{
	vec3_t	where;
	float	left_ms;

	if (s->low_box)
	{
		/* Asked in every tick, because something may move over the player during the way up. */
		if (!Mover_RoomToStand (s, r, w, where))
		{
			Crouch_SetWaiting (s, r);
			return;
		}

		if (s->crouch == MOVER_CROUCH_DOWN && s->crouch_ms > 0.0f)
		{
			/* The key was let go in an earlier tick and only the room was missing. The way up counts as running already, so
			 * this tick is taken off below. */
			s->crouch = MOVER_CROUCH_GETTING_UP;
		}
		else if (s->crouch != MOVER_CROUCH_GETTING_UP)
		{
			/* Always the full time, wherever the eye is: quick taps must not make anybody tall sooner. */
			Crouch_StartUp (s, r->crouch_up_ms, r);
			return;
		}
	}
	else if (s->crouch == MOVER_CROUCH_GOING_DOWN)
	{
		/* The way down still counts for this tick, but it can no longer make the box low, even if its time runs out now. */
		left_ms = Crouch_OneTickLess (s, r);
		Crouch_StartUp (s, Crouch_TurnedTime (left_ms, r->crouch_down_ms, r->crouch_up_ms), r);
		return;
	}
	else if (s->crouch != MOVER_CROUCH_GETTING_UP)
	{
		Crouch_SetStanding (s);
		return;
	}

	left_ms = Crouch_OneTickLess (s, r);
	if (r->crouch_up_ms <= 0.0f || left_ms < 0.0f)
	{
		Crouch_SetStanding (s);
	}
	else
	{
		s->crouch_ms = left_ms;
	}
}


/* ----- legs drawn up after a jump ----- */

/* Would the tall box put somebody who is free now into something? fits does not see props made of triangles, but every sweep
 * does, and whoever is in one hangs there. Whoever is in something already gets the old answer. */
static int Crouch_IntoSomething (const mover_state_t *s, const vec3_t where, const mover_box_t *tall, const mover_rules_t *r,
	const mover_world_t *w)
{
	mover_box_t	now;
	mover_hit_t	hit;

	if (!r->crouch_sees_props)
	{
		return 0;
	}
	w->sweep (w->ctx, where, where, tall, MOVER_WHY_ROOM, &hit);
	if (!hit.began_inside && !hit.stayed_inside)
	{
		return 0;
	}
	Mover_Box (s, r, &now);
	w->sweep (w->ctx, s->origin, s->origin, &now, MOVER_WHY_ROOM, &hit);
	return !hit.began_inside && !hit.stayed_inside;
}

/* For a player in the air after a jump, with a low box and the key let go. If the legs would reach a floor when stretched, the
 * player is put on it in the tall box. Without this the low box would have to stay until the landing, since getting up in the
 * air needs the whole crouch_feet_up below the feet.
 * Returns 1 if it did that, 0 if there is no such floor; then nothing has changed. */
static int Crouch_StandOnFloorBelow (mover_state_t *s, const mover_rules_t *r, const mover_world_t *w)
{
	mover_box_t	box;
	mover_hit_t	hit;
	vec3_t		to;
	float		came_down;
	float		still_lifted;
	float		product;

	/* Legs that are not lifted cannot be stretched, and the share below would be a division by 0. */
	if (r->crouch_feet_up <= 0.0f)
	{
		return 0;
	}

	to[0] = s->origin[0];
	to[1] = s->origin[1];
	to[2] = s->origin[2] - r->crouch_feet_up;

	Mover_Box (s, r, &box);
	w->sweep (w->ctx, s->origin, to, &box, MOVER_WHY_FLOOR, &hit);
	if (hit.share >= 1.0f || hit.began_inside || hit.normal[2] < r->floor_steepness)
	{
		return 0;
	}

	/* The way down was free for the low box only. The tall one has the same width, so its height is all that is new. */
	box.maxs[2] = r->height_stand;
	if (!w->fits (w->ctx, hit.end, &box) || Crouch_IntoSomething (s, hit.end, &box, r, w))
	{
		return 0;
	}

	/* The eye goes on from where the legs are: the part of the lift that the floor leaves over is the part of the way up that
	 * is still to go. Multiplied before it is divided, for the same reason as in Crouch_TurnedTime. */
	came_down = Crouch_Rounded (s->origin[2] - hit.end[2]);
	still_lifted = Crouch_Rounded (r->crouch_feet_up - came_down);
	product = Crouch_Rounded (still_lifted * r->crouch_up_ms);

	s->origin[2] = hit.end[2];
	s->low_box = 0;
	Crouch_StartUp (s, Crouch_Rounded (product / r->crouch_feet_up), r);

	/* The box is tall already, so only this mark can tell the jump that the way up is not over. */
	s->up_from_air = (s->crouch == MOVER_CROUCH_GETTING_UP);

	/* The jump ends here, even if the floor is only judged later in the tick. */
	s->legs_ms = 0.0f;
	s->from_jump = 0;
	return 1;
}

/* What a jump leaves behind for the crouch: legs that stay drawn up for a while, and the help with a floor close below.
 * key_held is the crouch key as it really acts. It becomes 1 as long as the legs are drawn up, so that the rest of the crouch
 * needs to know nothing about them.
 * Returns 1 if the player was put on a floor and the crouch is done for this tick, otherwise 0. */
static int Crouch_LegsAfterJump (mover_state_t *s, int *key_held, const mover_rules_t *r, const mover_world_t *w)
{
	float	tick_ms;

	/* The mark belongs to one way up. It must not live on into the next one, which may begin on the floor. */
	if (s->crouch != MOVER_CROUCH_GETTING_UP)
	{
		s->up_from_air = 0;
	}

	/* Whatever holds or carries the player ends the jump. With the rule off there is nothing to remember either. */
	if (r->jump_lifts_legs_ms <= 0.0f || s->on_floor || s->slide || s->on_ladder || s->began_depth >= 2)
	{
		s->legs_ms = 0.0f;
		s->from_jump = 0;
		return 0;
	}

	if (s->legs_ms > 0.0f)
	{
		tick_ms = Crouch_Rounded (r->tick_s * 1000.0f);
		s->legs_ms = Crouch_Rounded (s->legs_ms - tick_ms);

		/* A crumb left over by rounding must not keep the legs up for one more tick. */
		if (s->legs_ms <= 0.01f)
		{
			s->legs_ms = 0.0f;
		}
	}

	/* Asked with the real key, before the time of the legs passes for a held one: a floor within reach ends that time early. */
	if (s->from_jump && s->low_box && !*key_held && Crouch_StandOnFloorBelow (s, r, w))
	{
		return 1;
	}

	if (s->legs_ms > 0.0f)
	{
		*key_held = 1;
	}
	return 0;
}

void Mover_Crouch (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w)
{
	int		key_held;

	/* The dead and the frozen keep their posture, and a change that was going on waits. */
	if (in->kind != MOVER_KIND_WALKING)
	{
		return;
	}

	key_held = (MOVER_ACTIVE_KEYS (in) & MOVER_KEY_CROUCH) != 0;

	/* Who has just been put on a floor is done: on_floor still says "in the air", and that would end the way up at once. */
	if (Crouch_LegsAfterJump (s, &key_held, r, w))
	{
		return;
	}

	if (!s->on_floor && !s->slide)
	{
		Crouch_InAir (s, key_held, r, w);
	}
	else if (key_held)
	{
		Crouch_WayDown (s, r);
	}
	else
	{
		Crouch_WayUp (s, r, w);
	}
}


/* ----- box and room ----- */

/* Shared, because the question about room needs the tall box while the player still has the low one. */
static void Crouch_MakeBox (const mover_rules_t *r, float height, mover_box_t *out)
{
	float	half;

	half = r->box_width * 0.5f;

	out->mins[0] = -half;
	out->mins[1] = -half;
	out->mins[2] = 0.0f;
	out->maxs[0] = half;
	out->maxs[1] = half;
	out->maxs[2] = height;
}

void Mover_Box (const mover_state_t *s, const mover_rules_t *r, mover_box_t *out)
{
	Crouch_MakeBox (r, s->low_box ? r->height_crouch : r->height_stand, out);
}

int Mover_RoomToStand (const mover_state_t *s, const mover_rules_t *r, const mover_world_t *w, vec3_t where)
{
	mover_box_t	tall;

	where[0] = s->origin[0];
	where[1] = s->origin[1];
	where[2] = s->origin[2];

	/* Who is tall already needs no more room than now, so the world is not asked. */
	if (!s->low_box)
	{
		return 1;
	}

	/* In the air the feet went up when the player crouched, so they have to go down again by the same amount. */
	if (!s->on_floor && !s->slide)
	{
		where[2] -= r->crouch_feet_up;
	}

	/* In the air the tall box must fit at the present height too, although the player will not stand there. A ceiling that
	 * the head would touch from here keeps the player low, however much room there is below. */
	Crouch_MakeBox (r, r->height_stand, &tall);
	if (w->fits (w->ctx, where, &tall)
		&& (s->on_floor || s->slide || w->fits (w->ctx, s->origin, &tall))
		&& !Crouch_IntoSomething (s, where, &tall, r, w))
	{
		return 1;
	}

	/* The caller may use the place without looking at the answer, so it must be one where the player can be. */
	where[2] = s->origin[2];
	return 0;
}


/* ----- for the eye and for the keys ----- */

float Mover_CrouchShare (const mover_state_t *s, const mover_rules_t *r)
{
	float	share;

	/* Whatever the time says: with this posture it is only the mark for missing room. */
	if (s->crouch == MOVER_CROUCH_DOWN)
	{
		return 1.0f;
	}

	if (s->crouch == MOVER_CROUCH_GOING_DOWN)
	{
		if (r->crouch_down_ms <= 0.0f)
		{
			return 1.0f;
		}
		share = 1.0f - s->crouch_ms / r->crouch_down_ms;
	}
	else if (s->crouch == MOVER_CROUCH_GETTING_UP)
	{
		if (r->crouch_up_ms <= 0.0f)
		{
			return 0.0f;
		}
		share = s->crouch_ms / r->crouch_up_ms;
	}
	else
	{
		return 0.0f;
	}

	/* Turning round at the very end of a way leaves a time a little outside the range. The eye must not follow that. */
	if (share < 0.0f)
	{
		return 0.0f;
	}
	if (share > 1.0f)
	{
		return 1.0f;
	}
	return share;
}

float Mover_KeyScale (const mover_state_t *s, unsigned keys, const mover_rules_t *r)
{
	/* On a floor the key alone does nothing yet: going down takes time, and until the box is low the player walks normally. */
	if (s->began_on_floor)
	{
		return s->began_low_box ? r->crouch_speed_share : 1.0f;
	}

	/* A swimmer is slow already, crouched or not. */
	if (s->began_depth >= 2)
	{
		return 1.0f;
	}

	/* In the air the box follows the key at once, so the key counts at once too. */
	if (r->crouch_weakens_air_keys && ((keys & MOVER_KEY_CROUCH) || s->began_low_box))
	{
		return r->crouch_speed_share;
	}
	return 1.0f;
}


/* ------------------------------------------------------------------------------------------------------------
 * Questions
 *
 * 1. A time of 0 or less in the rules. The header says "at once", but by the way time is counted the change would end one
 *    tick after the key. Done here: it ends in the tick of the key itself. For getting up with a low box, room is still
 *    asked for first. If the rules change to 0 while a change is going on, it ends in the next tick that counts it.
 * 2. Turning round from a way whose time in the rules is 0 or less. This can only happen if the rules change in between.
 *    The old way counts as finished, so the new way gets its full time.
 * 3. Letting go in the tick in which the box would have got low. The share is not cut, as the description asks, so crouch_ms
 *    can be a little above crouch_up_ms for a moment (202.5 of 200 ms with 15 ms ticks). An adapter that stores crouch_ms
 *    needs room for that. Pressing again with a tall box no longer turns round at the share, so it cannot bring crouch_ms
 *    below 0 any more.
 * 4. Pressing again in the tick right after getting up began with a low box. The share is still 1, so crouch_ms is 0 and the
 *    posture is GOING_DOWN for one tick, then DOWN. This follows from "exactly 0 is not over yet".
 * 5. The mark for missing room. Any time above 0 together with DOWN and a low box counts as the mark, and the way up goes on
 *    from the stored time, not from the crouch_up_ms of that moment. The two differ only if the rules change in between. With
 *    a crouch_up_ms of 0 there is no mark, and none is needed: the player is tall in the first tick with room. crouch_ms has
 *    to be stored between ticks for DOWN too, otherwise the way up takes one tick more.
 * 6. Posture and box that do not fit together (STANDING with a low box, DOWN with a tall one). The mover never makes such a
 *    state, but the game might. The box is believed, and the posture is put right by the key.
 * 7. Places in the header that no longer fit the description, which the code follows:
 *    - MOVER_CROUCH_DOWN and the field crouch_ms: "0 when down" is not true while the player waits for room.
 *    - Mover_Crouch, pressing again on the way up, and decision 15: the full crouch_down_ms is right for a tall box only. With
 *      a low box the share goes on from where it is.
 *    - Mover_Crouch, missing room, and decision 14: after waiting for room the way up is one tick shorter than the full one.
 *    - Mover_RoomToStand: in the air the answer is 1 only if there is room at the present height too, not just at where.
 * 8. "The same on every computer": the times go through a volatile local variable, so that neither extra digits nor a joined
 *    multiplication and subtraction can change the number of ticks. Mover_CrouchShare does without it, since it is only for
 *    the eye. If the whole mover is built with settings that rule both out, Crouch_Rounded can go.
 * 9. jump_lifts_legs_ms 0 while legs_ms or from_jump is not 0. The description says that both are always 0 then, but the rules
 *    may change during a jump. Done here: both are set to 0 in the next call, and nothing else of the section acts.
 * 10. The floor close below with a crouch_feet_up of 0. There is no way to sweep, and the share would be a division by 0. Done
 *    here: no floor is looked for, and the player gets up in the air as usual.
 * 11. The floor close below with a crouch_up_ms of 0 or less. As in question 1 the change is over at once: STANDING on the
 *    floor, and up_from_air stays 0, because there is no way up that it could mark.
 * 12. The floor close below while the player rises faster than leave_speed. The description asks for the help here too, but
 *    Mover_Land will then refuse the floor. The player goes on rising from the floor with the tall box, and the next tick in
 *    the air ends the way up: STANDING. The legs are not drawn up again, since the jump counts as over.
 * 13. up_from_air is put back at the start of a call only, as described. So it can still be 1 after the call in which the way
 *    up ended or turned round. That does no harm, because it only means something while the posture is GETTING_UP.
 * ------------------------------------------------------------------------------------------------------------ */
