/* mover_forces.c: gravity, speed limit, friction, speeding up, wanted direction and the directions of a view.
 *
 * Written from a description (clean room, 29 Dec 2026).
 *
 * These functions are based on id Software's original QuakeWorld file QW/client/pmove.c, adapted to mover.h:
 * - Mover_Slow		(PM_Friction)
 * - Mover_PushFloor	(PM_Accelerate)
 * - Mover_PushAir	(PM_AirAccelerate)
 * - Mover_Wish		(first half of PM_AirMove and of PM_WaterMove)
 * All other functions were written from the description alone.
 *
 * Copyright (C) 1996-1997 Id Software, Inc.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.
 */

#ifdef MOVER_STANDALONE
#include <math.h>
#else
#include "quakedef.h"
#endif
#include "mover.h"


/* Below this speed, u/s, friction leaves the player alone. Dividing by such a small speed would be inexact, and
 * Mover_Walk stops so slow a player anyway. */
#define FORCES_TOO_SLOW_FOR_FRICTION	0.1f


/* ------------------------------------------------------------------------------------------------------------
 * Gravity and speed limit
 * ------------------------------------------------------------------------------------------------------------ */

/* One share of gravity, u/s. It stands in one place only, so that the forecast of Mover_FallNext and the real fall agree
 * to the last bit. */
static float Forces_GravityShare (const mover_rules_t *r)
{
	return r->gravity * r->gravity_factor * r->tick_s / (float)r->gravity_parts;
}


void Mover_ApplyGravity (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, int part)
{
	s->velocity[2] -= Forces_GravityShare (r);

	/* The booster is not split into shares: all of it has to act before the move. */
	if (part == 0)
		s->velocity[2] += in->carry[2] * r->tick_s;
}


float Mover_FallNext (float up_speed, const mover_rules_t *r)
{
	float	share;
	int		part;

	share = Forces_GravityShare (r);

	/* Share by share instead of one multiplication, because the tick rounds after each share too. */
	for (part = 1; part < r->gravity_parts; part++)
		up_speed -= share;

	return up_speed;
}


void Mover_LimitSpeed (mover_state_t *s, const mover_rules_t *r)
{
	int		i;

	for (i = 0; i < 3; i++)
	{
		/* Only a value that is not a number differs from itself. It would spread to the origin with the next move. */
		if (s->velocity[i] != s->velocity[i])
			s->velocity[i] = 0;
		else if (s->velocity[i] > r->axis_speed_max)
			s->velocity[i] = r->axis_speed_max;
		else if (s->velocity[i] < -r->axis_speed_max)
			s->velocity[i] = -r->axis_speed_max;
	}
}


/* ------------------------------------------------------------------------------------------------------------
 * Friction and speeding up
 * ------------------------------------------------------------------------------------------------------------ */

/* Based on PM_Friction of id Software. */
void Mover_Slow (mover_state_t *s, const mover_rules_t *r)
{
	float	speed, acts_as, left;
	int		i;

	if (!s->on_floor)
		return;

	speed = sqrtf (s->velocity[0] * s->velocity[0] + s->velocity[1] * s->velocity[1] + s->velocity[2] * s->velocity[2]);
	if (speed < FORCES_TOO_SLOW_FOR_FRICTION)
		return;

	/* A loss that is only a share of the speed would never bring anyone to a stop. So a slow player loses as much as one
	 * with stop_speed does. */
	acts_as = speed < r->stop_speed ? r->stop_speed : speed;

	left = speed - acts_as * r->friction * s->grip * r->tick_s;

	/* More loss than speed means standing still, not going backwards. */
	if (left < 0)
		left = 0;
	left /= speed;

	for (i = 0; i < 3; i++)
		s->velocity[i] *= left;
}


/* 1 if there is nothing to speed up towards. */
static int Forces_NoWish (const vec3_t dir, float speed)
{
	if (!(speed > 0))
		return 1;

	return dir[0] == 0 && dir[1] == 0 && dir[2] == 0;
}


/* The part that floor and air have in common: adds gain (u/s) along dir, but fills the speed in that direction only up to
 * fill_up_to (u/s). Who is faster than that already keeps the speed. */
static void Forces_Push (mover_state_t *s, const vec3_t dir, float fill_up_to, float gain)
{
	float	missing;
	int		i;

	missing = fill_up_to - (s->velocity[0] * dir[0] + s->velocity[1] * dir[1] + s->velocity[2] * dir[2]);
	if (missing <= 0 || gain <= 0)
		return;

	if (gain > missing)
		gain = missing;

	for (i = 0; i < 3; i++)
		s->velocity[i] += gain * dir[i];
}


/* Based on PM_Accelerate of id Software. */
void Mover_PushFloor (mover_state_t *s, const vec3_t dir, float speed, const mover_rules_t *r)
{
	if (Forces_NoWish (dir, speed))
		return;

	Forces_Push (s, dir, speed, r->ground_accel * r->tick_s * speed * s->grip);
}


/* Based on PM_AirAccelerate of id Software. */
void Mover_PushAir (mover_state_t *s, const vec3_t dir, float speed, const mover_rules_t *r)
{
	float	fill_up_to;

	if (Forces_NoWish (dir, speed))
		return;

	/* Only the goal is lowered. The gain below still follows the full wish: this difference is what makes it possible to
	 * gain speed by turning in the air. */
	fill_up_to = speed > r->air_wish_limit ? r->air_wish_limit : speed;

	Forces_Push (s, dir, fill_up_to, r->air_accel * speed * r->tick_s * s->grip);
}


float Mover_NextAirGrip (const mover_state_t *s, const mover_rules_t *r)
{
	if (s->on_floor)
		return 1;

	if (r->keep_air_grip)
		return s->grip;

	/* After a finished tick the velocity is already the one the next tick starts with. */
	if (s->velocity[2] > 0 && s->velocity[2] <= r->leave_speed)
		return r->rising_grip;

	return 1;
}


/* ------------------------------------------------------------------------------------------------------------
 * Directions of a view
 * ------------------------------------------------------------------------------------------------------------ */

/* Sine and cosine of an angle in degrees, without the C library, so that every computer gets the same bits. */
static void Forces_SinCos (float degrees, double *sine, double *cosine)
{
	double	angle, step, x, xx, s, c;
	int		negative, quarter;

	angle = degrees;

	/* Every finite float lies between these two numbers. Infinity would keep the first loop below busy for ever. */
	if (!(angle > -1e39 && angle < 1e39))
		angle = 0;

	negative = angle < 0;
	if (negative)
		angle = -angle;

	/* Take away whole turns, the largest doubled turn first, so that a huge angle needs few steps too. Each subtraction
	 * is exact, because the angle is then never more than twice what is taken away. */
	step = 360.0;
	while (step * 2.0 <= angle)
		step *= 2.0;
	while (step >= 360.0)
	{
		if (angle >= step)
			angle -= step;
		step /= 2.0;
	}

	/* Take away quarter turns while still in degrees: this is exact as well, and a multiple of 90 leaves exactly 0.
	 * In radians there would always be a rest. */
	quarter = 0;
	while (angle > 45.0)
	{
		angle -= 90.0;
		quarter++;
	}

	x = angle * 3.14159265358979323846 / 180.0;
	xx = x * x;

	/* The usual series for sine and cosine, nested. The divisors are 2*3, 4*5, 6*7 and so on for the sine, and 1*2, 3*4, 5*6
	 * and so on for the cosine. Up to 45 degrees the first term left out is below 1e-13, far less than a float can show. */
	s = x * (1.0 - xx / 6.0 * (1.0 - xx / 20.0 * (1.0 - xx / 42.0 * (1.0 - xx / 72.0 * (1.0 - xx / 110.0
		* (1.0 - xx / 156.0))))));
	c = 1.0 - xx / 2.0 * (1.0 - xx / 12.0 * (1.0 - xx / 30.0 * (1.0 - xx / 56.0 * (1.0 - xx / 90.0 * (1.0 - xx / 132.0
		* (1.0 - xx / 182.0))))));

	/* Put the quarter turns back. Four of them are a whole turn, the same as none. */
	switch (quarter)
	{
	case 1:
		*sine = c;
		*cosine = -s;
		break;
	case 2:
		*sine = -s;
		*cosine = -c;
		break;
	case 3:
		*sine = -c;
		*cosine = s;
		break;
	default:
		*sine = s;
		*cosine = c;
		break;
	}

	/* Turning the other way changes the sign of the sine only. */
	if (negative)
		*sine = -*sine;
}


/* The formulas come from turning the three directions of the view 0 0 0 (ahead +x, right -y, above +z) one after the other:
 * tilt around x, then up/down around y, then left/right around z. */
void Mover_ViewDirs (const float view[3], vec3_t ahead, vec3_t right, vec3_t above)
{
	double	sin_down, cos_down, sin_turn, cos_turn, sin_tilt, cos_tilt;

	Forces_SinCos (view[0], &sin_down, &cos_down);
	Forces_SinCos (view[1], &sin_turn, &cos_turn);
	Forces_SinCos (view[2], &sin_tilt, &cos_tilt);

	if (ahead)
	{
		ahead[0] = (float)(cos_down * cos_turn);
		ahead[1] = (float)(cos_down * sin_turn);
		ahead[2] = (float)(-sin_down);
	}

	if (right)
	{
		right[0] = (float)(cos_tilt * sin_turn - sin_tilt * sin_down * cos_turn);
		right[1] = (float)(-(cos_tilt * cos_turn) - sin_tilt * sin_down * sin_turn);
		right[2] = (float)(-(sin_tilt * cos_down));
	}

	if (above)
	{
		above[0] = (float)(cos_tilt * sin_down * cos_turn + sin_tilt * sin_turn);
		above[1] = (float)(cos_tilt * sin_down * sin_turn - sin_tilt * cos_turn);
		above[2] = (float)(cos_tilt * cos_down);
	}
}


/* ------------------------------------------------------------------------------------------------------------
 * Wanted direction
 * ------------------------------------------------------------------------------------------------------------ */

/* The highest speed the keys can ask for in this tick, u/s, before the crouch. keys are without the forbidden ones. */
static float Forces_TopSpeedNow (const mover_state_t *s, unsigned keys, const mover_rules_t *r)
{
	if (!(keys & MOVER_KEY_SPEED))
		return r->top_speed;

	/* The box as the tick began decides, not the crouch key: otherwise a player would lose the fast key while still
	 * upright. */
	if (r->speed_key == MOVER_SPEED_KEY_FASTER_UPRIGHT && s->began_low_box)
		return r->top_speed;

	return r->top_speed * r->speed_key_factor;
}


/* Based on the first half of PM_AirMove (flat 1) and of PM_WaterMove (flat 0) of id Software. */
float Mover_Wish (const mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, int flat, vec3_t dir)
{
	unsigned	keys;
	float		forward, side, length, speed, top;
	float		angles[3];
	vec3_t		ahead, right, wish;
	int			i;

	dir[0] = 0;
	dir[1] = 0;
	dir[2] = 0;

	if (in->kind != MOVER_KIND_WALKING)
		return 0;

	keys = MOVER_ACTIVE_KEYS (in);

	forward = in->forward;
	if ((forward > 0 && (in->forbid & MOVER_KEY_FORWARD)) || (forward < 0 && (in->forbid & MOVER_KEY_BACK)))
		forward = 0;

	side = in->side;
	if ((side > 0 && (in->forbid & MOVER_KEY_RIGHT)) || (side < 0 && (in->forbid & MOVER_KEY_LEFT)))
		side = 0;

	/* Straightening the view before the directions are made keeps them at full length. Flattening them afterwards would
	 * make a player slower who looks up or down. */
	angles[0] = flat ? 0 : in->view[0];
	angles[1] = in->view[1];
	angles[2] = flat ? 0 : in->view[2];
	if (flat && r->exact)
	{
		/* Round to radians before taking the sine and cosine. Normalize the
		 * horizontal axes before mixing the keys, not just the result. */
		float yaw = angles[1] * (float)(3.14159265358979323846 / 180.0);
		float x = cosf (yaw), y = sinf (yaw);
		float scale = 1.0f / sqrtf (x*x + y*y);
		ahead[0] = x * scale;
		ahead[1] = right[0] = y * scale;
		right[1] = -ahead[0];
		ahead[2] = right[2] = 0;
	}
	else
		Mover_ViewDirs (angles, ahead, right, NULL);

	for (i = 0; i < 3; i++)
		wish[i] = ahead[i] * forward + right[i] * side;

	/* Up is up in the world, wherever the player looks. */
	if (flat)
		wish[2] = 0;
	else
		wish[2] += in->up;

	length = sqrtf (wish[0] * wish[0] + wish[1] * wish[1] + wish[2] * wish[2]);
	if (!(length > 0))
		return 0;

	/* First the limit, then the crouch: so the crouch works in full even if the keys ask for more than the top speed. */
	speed = length;
	top = Forces_TopSpeedNow (s, keys, r);
	if (speed > top)
		speed = top;
	speed *= Mover_KeyScale (s, keys, r);

	/* Rules that leave no speed at all leave no wish either, so the direction stays 0 0 0. */
	if (!(speed > 0))
		return 0;

	for (i = 0; i < 3; i++)
		dir[i] = wish[i] / length;

	return speed;
}


/* ------------------------------------------------------------------------------------------------------------
 * Questions
 *
 * Points where the description is silent or differs from the header, and what was done here:
 *
 *  1. Mover_Slow: the header says that friction "stops at 0", the description says that a speed below 0.1 u/s is left as it
 *     is. Both hold here: friction can bring a speed down to exactly 0, but does not touch one that is below 0.1 already.
 *  2. Mover_ViewDirs: the header promises finite angles only. An angle that is infinite or not a number counts as 0 here, so
 *     that a broken input cannot stop the program.
 *  3. Mover_ViewDirs: an exact 0 in the result may carry a minus sign. It compares equal to 0, but a comparison byte by byte
 *     sees a difference between the two.
 *  4. Mover_Wish, flat 0: input.up is added along z of the world, as in id's file, not along the direction above the head.
 *  5. Mover_Wish: if the top speed, the factor of the speed key or the factor of the crouch is 0, the answer is the same as
 *     without a wish: speed 0 and direction 0 0 0.
 *  6. Mover_PushFloor and Mover_PushAir: id's file multiplies in a different order on the floor and in the air. Both orders
 *     were kept, with the grip as the last factor. A gain below 0 (from a negative setting) does nothing, because the header
 *     says that these functions never slow down.
 *  7. Mover_ApplyGravity and Mover_FallNext trust the header that gravity_parts is 1 or more. 0 is not caught.
 * ------------------------------------------------------------------------------------------------------------ */
