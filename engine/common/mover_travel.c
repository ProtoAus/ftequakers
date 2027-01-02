/* mover_travel.c: moves the body of a player along what it touches, and frees a player who is inside something.
 * Written from a description (clean room, 29 Dec 2026).
 *
 * This program is free software; you can redistribute it and/or modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either version 2 of the License, or (at your option) any later
 * version. It is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied
 * warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 *
 * About the arithmetic: some compilers join a product and a sum into one operation that rounds only once, others do not.
 * The product of two floats fits into a double without any rounding, so all products that are summed here are made as
 * doubles and the result goes back to a float. Joined or not, the answer is then the same.
 */

#ifdef MOVER_STANDALONE
#include <math.h>
#include <stddef.h>
#else
#include "quakedef.h"
#endif
#include "mover.h"


/* A speed leads into a face if its part along the normal is below minus this, u/s. */
#define TRAVEL_INTO					0.001f

/* Two normals that differ by no more than this on each axis are the same face, held double by a brush. */
#define TRAVEL_SAME_FACE			0.00002f

/* Two faces whose cross product is shorter than this have no usable line in common. */
#define TRAVEL_PARALLEL				0.00001f

/* The way out of a seam: first distance, shifts in one call, questions for one shift, room for directions. */
#define TRAVEL_SHIFT_FIRST			0.015625f
#define TRAVEL_SHIFTS_MAX			2
#define TRAVEL_SHIFT_QUESTIONS		60
#define TRAVEL_SHIFT_DIRS			(MOVER_MAX_CONTACTS + 8)

/* Directions in space that are searched: the six axes and the twelve halfway between two of them. */
#define TRAVEL_DIRECTIONS			18
#define TRAVEL_HALF_ROOT			0.70710678f

/* Mover_Free: most questions, how exact a distance is found, and which distances count as equally near. */
#define TRAVEL_FREE_QUESTIONS		300
#define TRAVEL_FREE_EXACT			0.03125f
#define TRAVEL_FREE_EQUAL			0.0625f

/* Mover_Free: beyond this distance the slanting directions are asked at every second step only. */
#define TRAVEL_FREE_COARSE			6.0f


/* The faces touched at one spot, and the speed with which the body got there. A spot lasts only as long as the body does not
 * move at all. While there are no faces, arrival is the present speed of the body. */
typedef struct
{
	vec3_t	arrival;							/* speed on getting to this spot, u/s; except on the floor the first face turns it */
	float	face[MOVER_MAX_CONTACTS][3];		/* normals in the order of touch */
	int		count;								/* number of faces */
} travel_spot_t;

/* What the search for a free place needs all the time. */
typedef struct
{
	const mover_world_t	*w;
	const mover_box_t	*box;
	const float			*from;					/* place of the feet from which all distances count */
	float				reach;					/* farthest distance allowed, units */
	int					asked;					/* questions so far */
} travel_search_t;


/* ------------------------------------------------------------------------------------------------------------
 * Small helpers
 * ------------------------------------------------------------------------------------------------------------ */

static void Travel_Copy (const vec3_t in, vec3_t out)
{
	out[0] = in[0];
	out[1] = in[1];
	out[2] = in[2];
}

static void Travel_Zero (vec3_t out)
{
	out[0] = 0.0f;
	out[1] = 0.0f;
	out[2] = 0.0f;
}

static int Travel_IsZero (const vec3_t v)
{
	return v[0] == 0.0f && v[1] == 0.0f && v[2] == 0.0f;
}

static float Travel_Dot (const vec3_t a, const vec3_t b)
{
	double	sum;

	sum = (double)a[0] * b[0];
	sum += (double)a[1] * b[1];
	sum += (double)a[2] * b[2];
	return (float)sum;
}

static float Travel_Length (const vec3_t v)
{
	float	square;

	square = Travel_Dot (v, v);
	return (float)sqrt (square);
}

/* The place reached from "from" by going "way" this many times. */
static void Travel_Ahead (const vec3_t from, const vec3_t way, float times, vec3_t out)
{
	int	i;

	for (i = 0; i < 3; i++)
	{
		out[i] = (float)((double)from[i] + (double)way[i] * times);
	}
}

static float Travel_TimeLeft (float left, float share)
{
	return (float)((double)left - (double)left * share);
}

static int Travel_LeadsInto (const vec3_t speed, const vec3_t normal)
{
	float	part;

	part = Travel_Dot (speed, normal);
	return part < -TRAVEL_INTO;
}

/* The directions in the order in which Mover_Free prefers them: straight up, slanting up, sideways, slanting down, straight
 * down. Returns 1 for a direction along an axis, 0 for one halfway between two axes. */
static int Travel_Direction (int number, vec3_t dir)
{
	const int	way[TRAVEL_DIRECTIONS][3] =
	{
		{ 0, 0, 1 },
		{ 1, 0, 1 }, { -1, 0, 1 }, { 0, 1, 1 }, { 0, -1, 1 },
		{ 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 },
		{ 1, 1, 0 }, { -1, -1, 0 }, { 1, -1, 0 }, { -1, 1, 0 },
		{ 1, 0, -1 }, { -1, 0, -1 }, { 0, 1, -1 }, { 0, -1, -1 },
		{ 0, 0, -1 }
	};
	float	size;
	int		i, axes;

	axes = 0;
	for (i = 0; i < 3; i++)
	{
		if (way[number][i] != 0)
		{
			axes++;
		}
	}
	size = (axes == 1) ? 1.0f : TRAVEL_HALF_ROOT;
	for (i = 0; i < 3; i++)
	{
		dir[i] = (float)way[number][i] * size;
	}
	return axes == 1;
}


/* ------------------------------------------------------------------------------------------------------------
 * The report
 * ------------------------------------------------------------------------------------------------------------ */

static void Travel_NoteTouched (mover_report_t *rep, int ent)
{
	int	i;

	if (ent == MOVER_NO_ENT)
	{
		return;
	}
	for (i = 0; i < rep->touched_count; i++)
	{
		if (rep->touched[i] == ent)
		{
			return;
		}
	}
	if (rep->touched_count >= MOVER_MAX_TOUCHED)
	{
		rep->touched_lost++;
		return;
	}
	rep->touched[rep->touched_count] = ent;
	rep->touched_count++;
}

static void Travel_NoteContact (mover_report_t *rep, const mover_hit_t *hit, const vec3_t before, const vec3_t after, int shifts)
{
	mover_contact_t	*c;

	if (rep->contact_count >= MOVER_MAX_CONTACTS)
	{
		rep->contacts_lost++;
		return;
	}
	c = &rep->contact[rep->contact_count];
	c->hit = *hit;
	Travel_Copy (before, c->before);
	Travel_Copy (after, c->after);
	c->from = (shifts > 0) ? MOVER_FROM_WAY_OUT : MOVER_FROM_MOVE;
	rep->contact_count++;
}


/* ------------------------------------------------------------------------------------------------------------
 * One spot and its faces
 * ------------------------------------------------------------------------------------------------------------ */

static void Travel_NewSpot (travel_spot_t *spot, const vec3_t speed)
{
	Travel_Copy (speed, spot->arrival);
	spot->count = 0;
}

/* Number of the face of this spot whose normal differs by no more than tolerance on each axis, or -1. */
static int Travel_FindFace (const travel_spot_t *spot, const vec3_t normal, float tolerance)
{
	float	apart;
	int		i, j;

	for (i = 0; i < spot->count; i++)
	{
		for (j = 0; j < 3; j++)
		{
			apart = spot->face[i][j] - normal[j];
			if (apart > tolerance || apart < -tolerance)
			{
				break;
			}
		}
		if (j == 3)
		{
			return i;
		}
	}
	return -1;
}

/* A face that a brush holds double must not count as two: in a groove that would make three faces, and three faces stop the
 * body. The newer normal takes the place of the older one, because the speed made from the older one led into it. */
static void Travel_AddFace (travel_spot_t *spot, const vec3_t normal)
{
	int	at;

	at = Travel_FindFace (spot, normal, TRAVEL_SAME_FACE);
	if (at < 0)
	{
		at = spot->count;
		spot->count++;
	}
	Travel_Copy (normal, spot->face[at]);
}

/* Between two faces only the way along their common line is open. */
static void Travel_AlongLine (const travel_spot_t *spot, vec3_t out, const mover_rules_t *r)
{
	const float	*a = spot->face[0];
	const float	*b = spot->face[1];
	vec3_t		line;
	float		length, amount;
	int			i;

	line[0] = (float)((double)a[1] * b[2] - (double)a[2] * b[1]);
	line[1] = (float)((double)a[2] * b[0] - (double)a[0] * b[2]);
	line[2] = (float)((double)a[0] * b[1] - (double)a[1] * b[0]);
	length = Travel_Length (line);
	if (length < TRAVEL_PARALLEL)
	{
		/* Parallel faces get here by rounding only. What is open along one of them is open along the other. */
		Mover_Deflect (spot->arrival, a, out, r);
		return;
	}
	for (i = 0; i < 3; i++)
	{
		line[i] /= length;
	}
	amount = Travel_Dot (spot->arrival, line);
	for (i = 0; i < 3; i++)
	{
		out[i] = line[i] * amount;
	}
}

/* The speed after the newest contact, made from the arrival speed of the spot. start is the speed at the start of the call, or
 * right behind the last door. Returns 0 if the move is over; out is 0 0 0 then. */
static int Travel_NewSpeed (travel_spot_t *spot, int where, const vec3_t start, vec3_t out, const mover_rules_t *r)
{
	float	along;
	int		i, j;

	for (i = 0; i < spot->count; i++)
	{
		Mover_Deflect (spot->arrival, spot->face[i], out, r);
		for (j = 0; j < spot->count; j++)
		{
			if (j != i && Travel_LeadsInto (out, spot->face[j]))
			{
				break;
			}
		}
		if (j == spot->count)
		{
			break;
		}
	}
	if (i == spot->count)
	{
		if (spot->count == 2)
		{
			Travel_AlongLine (spot, out, r);
		}
		else
		{
			Travel_Zero (out);
		}
	}

	/* A second face at this spot has to turn the speed that the first one has turned already. Only a walker starts again from
	 * the speed on getting here, and only a walker is stopped by a single face that leaves no way ahead. */
	if (spot->count == 1 && where != MOVER_WHERE_FLOOR)
	{
		Travel_Copy (out, spot->arrival);
		return !Travel_IsZero (out);
	}

	/* A body that would have to turn back, or straight aside, stops. It is the start speed that tells where ahead is: the arrival
	 * speed may have been turned by earlier contacts. This also ends the move for a speed of 0 0 0. */
	along = Travel_Dot (out, start);
	if (along <= 0.0f)
	{
		Travel_Zero (out);
		return 0;
	}
	return 1;
}

/* Does the move end here so that the whole speed is kept for the landing at the end of the tick? The falling speed is part of
 * it, because the landing decides with it between the present flat speed and the turned one. Only a gentle uphill slope
 * met in flight does that. The caller has made sure that there was a free way in this call, unless the kind of landing needs
 * none, and that the speed as a whole leads into the face; otherwise rounding alone could make the flat speed look smaller. */
static int Travel_KeepForLanding (const vec3_t velocity, const mover_hit_t *hit, int where, const mover_input_t *in,
	const mover_rules_t *r)
{
	vec3_t	flat, turned;
	float	now, then;

	if (where != MOVER_WHERE_AIR)
	{
		return 0;
	}
	if (r->landing == MOVER_LANDING_TRICK)
	{
		/* Here the help is only for a player who holds the jump key where holding it is enough to jump. Whether the key is
		 * fresh, or a pause between jumps is still running, does not matter. */
		if (!r->hold_to_jump || !(MOVER_ACTIVE_KEYS (in) & MOVER_KEY_JUMP))
		{
			return 0;
		}
	}
	else if (r->landing != MOVER_LANDING_STANDARD && r->landing != MOVER_LANDING_AHOP)
	{
		return 0;
	}
	if (hit->normal[2] < r->floor_steepness || velocity[2] > r->leave_speed)
	{
		return 0;
	}

	Travel_Copy (velocity, flat);
	flat[2] = 0.0f;
	if (!Travel_LeadsInto (flat, hit->normal))
	{
		return 0;
	}
	Mover_Deflect (velocity, hit->normal, turned, r);
	if (r->landing == MOVER_LANDING_AHOP && turned[2] > r->leave_speed)
	{
		/* In this kind of play a slope that throws the player up fast is meant to do so, like any other face. */
		return 0;
	}
	turned[2] = 0.0f;
	now = Travel_Dot (flat, flat);
	then = Travel_Dot (turned, turned);
	return then < now;
}


/* ------------------------------------------------------------------------------------------------------------
 * The way out of a seam
 * ------------------------------------------------------------------------------------------------------------ */

/* Fills dirs with the directions of a shift, best first, and returns their number. met is the normal of the doubtful answer,
 * or 0 0 0. It helps to find the way although it is not in the list of the spot. */
static int Travel_ShiftDirs (const travel_spot_t *spot, const vec3_t met, float dirs[][3])
{
	vec3_t	sum;
	float	length;
	int		i, j, count, met_is_new;

	met_is_new = !Travel_IsZero (met) && Travel_FindFace (spot, met, TRAVEL_SAME_FACE) < 0;

	Travel_Zero (sum);
	for (i = 0; i < spot->count; i++)
	{
		for (j = 0; j < 3; j++)
		{
			sum[j] += spot->face[i][j];
		}
	}
	if (met_is_new)
	{
		for (j = 0; j < 3; j++)
		{
			sum[j] += met[j];
		}
	}

	/* With one face the sum is that face, and faces that look at each other have no useful sum. */
	count = 0;
	length = Travel_Length (sum);
	if (spot->count + met_is_new > 1 && length > 0.01f)
	{
		for (j = 0; j < 3; j++)
		{
			dirs[count][j] = sum[j] / length;
		}
		count++;
	}
	for (i = 0; i < spot->count; i++)
	{
		Travel_Copy (spot->face[i], dirs[count]);
		count++;
	}
	if (met_is_new)
	{
		Travel_Copy (met, dirs[count]);
		count++;
	}

	/* A slanting direction is written too, but the next one takes its place. The last of all is straight. */
	for (i = 0; i < TRAVEL_DIRECTIONS; i++)
	{
		if (Travel_Direction (i, dirs[count]))
		{
			count++;
		}
	}
	return count;
}

/* Would the body get on from a place this far in this direction? place is always filled. */
static int Travel_TryShift (const mover_body_t *b, const vec3_t dir, float distance, float left, const mover_world_t *w,
	int *asked, vec3_t place)
{
	mover_hit_t	probe;
	vec3_t		to;

	Travel_Ahead (b->origin, dir, distance, place);
	(*asked)++;
	if (!w->fits (w->ctx, place, &b->box))
	{
		return 0;
	}
	Travel_Ahead (place, b->velocity, left, to);
	(*asked)++;
	w->sweep (w->ctx, place, to, &b->box, MOVER_WHY_WAY_OUT, &probe);
	return !probe.began_inside && !probe.stayed_inside && probe.share > 0.0f;
}

/* Moves the body a tiny bit beside a place where the sweep gives a wrong answer. Returns 1 if it did. The speed stays.
 * The distance grows by four, so that the whole of free_step is covered with few questions. Half of the distance found is
 * asked as well, which makes the shift as small as if the distance had grown by two. */
static int Travel_Shift (mover_body_t *b, const travel_spot_t *spot, const vec3_t met, float left, const mover_rules_t *r,
	const mover_world_t *w)
{
	float	dirs[TRAVEL_SHIFT_DIRS][3];
	vec3_t	place, closer;
	float	distance;
	int		i, count, asked;

	if (!(r->free_step > 0.0f))
	{
		return 0;
	}
	count = Travel_ShiftDirs (spot, met, dirs);
	asked = 0;
	distance = TRAVEL_SHIFT_FIRST;
	for (;;)
	{
		if (distance > r->free_step)
		{
			distance = r->free_step;
		}
		for (i = 0; i < count; i++)
		{
			/* Two questions for this try, and two for half of its distance. */
			if (asked + 4 > TRAVEL_SHIFT_QUESTIONS)
			{
				return 0;
			}
			if (!Travel_TryShift (b, dirs[i], distance, left, w, &asked, place))
			{
				continue;
			}
			if (distance > TRAVEL_SHIFT_FIRST && Travel_TryShift (b, dirs[i], distance * 0.5f, left, w, &asked, closer))
			{
				Travel_Copy (closer, b->origin);
			}
			else
			{
				Travel_Copy (place, b->origin);
			}
			return 1;
		}
		if (distance >= r->free_step)
		{
			return 0;
		}
		distance *= 4.0f;
	}
}


/* ------------------------------------------------------------------------------------------------------------
 * Mover_Deflect and Mover_Travel
 * ------------------------------------------------------------------------------------------------------------ */

void Mover_Deflect (const vec3_t in, const vec3_t normal, vec3_t out, const mover_rules_t *r)
{
	float	part;
	int		i;

	if (r->exact)
	{
		/* Round each product before subtraction. If rounding left a
		 * component into the plane, remove it before the next sweep. */
		part = in[0]*normal[0] + in[1]*normal[1] + in[2]*normal[2];
		for (i = 0; i < 3; i++)
			out[i] = in[i] - normal[i] * part;
		part = out[0]*normal[0] + out[1]*normal[1] + out[2]*normal[2];
		if (part < 0)
			for (i = 0; i < 3; i++)
				out[i] -= normal[i] * part;
		return;
	}
	part = Travel_Dot (in, normal);
	for (i = 0; i < 3; i++)
	{
		out[i] = (float)((double)in[i] - (double)normal[i] * part);
	}
}

int Mover_Travel (mover_body_t *b, float seconds, int where, const mover_input_t *in, const mover_rules_t *r,
	const mover_world_t *w, mover_report_t *rep)
{
	travel_spot_t	spot;
	mover_hit_t		hit;
	vec3_t			to, before, start;
	float			left;
	int				tries, most, shifts, doors, progress, kept;
	int				has_face, into, again, goes_on;

	if (!(seconds > 0.0f) || Travel_IsZero (b->velocity))
	{
		return 0;
	}

	/* The list of faces has room for this many and no more. */
	most = r->max_contacts;
	if (most < 1)
	{
		most = 1;
	}
	if (most > MOVER_MAX_CONTACTS)
	{
		most = MOVER_MAX_CONTACTS;
	}

	Travel_Copy (b->velocity, start);
	Travel_NewSpot (&spot, b->velocity);
	left = seconds;
	tries = 0;
	shifts = 0;
	doors = 0;
	progress = 0;
	kept = 0;

	/* Every round uses up a try or a shift, or ends the move, so this cannot go on for ever. */
	while (tries < most && left > 0.0f)
	{
		Travel_Ahead (b->origin, b->velocity, left, to);
		if (w->through (w->ctx, b, to, &hit))
		{
			tries++;
			doors++;
			rep->crossed++;
			Travel_Copy (b->view, rep->view);
			left = Travel_TimeLeft (left, hit.share);
			if (hit.share > 0.0f)
			{
				/* Who has flown up to the door also flies into a gentle slope that lies right behind it. */
				progress = 1;
			}

			/* The speed before the door may point elsewhere behind it, so it is of no use for comparing any more. */
			Travel_Copy (b->velocity, start);
			Travel_NewSpot (&spot, b->velocity);
			continue;
		}
		if (hit.share >= 1.0f)
		{
			Travel_Copy (hit.end, b->origin);
			progress = 1;
			break;
		}

		Travel_NoteTouched (rep, hit.ent);
		if (hit.share > 0.0f)
		{
			/* However short the way was, the faces before it do not count any more. At a slight bend they would cost speed. */
			progress = 1;
			Travel_Copy (hit.end, b->origin);
			left = Travel_TimeLeft (left, hit.share);
			Travel_NewSpot (&spot, b->velocity);
		}

		/* "again" is a face about which the rules have nothing new to say. A double face that the speed still leads into is
		 * not meant by it, but the very same normal always is: there only rounding can make the speed lead into it. */
		has_face = !Travel_IsZero (hit.normal);
		into = has_face && Travel_LeadsInto (b->velocity, hit.normal);
		again = has_face && Travel_FindFace (&spot, hit.normal, TRAVEL_SAME_FACE) >= 0
			&& (!into || Travel_FindFace (&spot, hit.normal, 0.0f) >= 0);

		/* No way at all, and no good reason for it: the body hangs at a seam. The speed comes from the rules and so leads into
		 * none of the faces in the list. Only a new face that it does lead into is a real corner, and that is not meant here. */
		if (hit.share <= 0.0f && (hit.began_inside || hit.stayed_inside || !into || again))
		{
			if (r->ramp_recovery && shifts < TRAVEL_SHIFTS_MAX && Travel_Shift (b, &spot, hit.normal, left, r, w))
			{
				shifts++;
				rep->had_to_be_freed = 1;
				continue;
			}

			/* Without a new face the next sweep would be the same question with the same answer. */
			if (r->ramp_recovery || !has_face || again)
			{
				if (!again)
				{
					Travel_NoteContact (rep, &hit, b->velocity, b->velocity, shifts);
				}
				break;
			}
		}

		tries++;
		if (!has_face || again)
		{
			continue;
		}

		Travel_Copy (b->velocity, before);
		if (into && (progress || r->landing == MOVER_LANDING_TRICK) && Travel_KeepForLanding (b->velocity, &hit, where, in, r))
		{
			/* Only who really flew into the slope gets here. Who touches it before any free way was lying against it already
			 * and slides along it by the usual rules. With MOVER_LANDING_TRICK the way does not matter: who slides up along
			 * a slope with the jump key held is to stand on it as soon as the rising speed allows that. */
			Travel_NoteContact (rep, &hit, before, b->velocity, shifts);
			kept = 1;
			break;
		}
		Travel_AddFace (&spot, hit.normal);
		goes_on = Travel_NewSpeed (&spot, where, start, b->velocity, r);
		Travel_NoteContact (rep, &hit, before, b->velocity, shifts);
		if (!goes_on)
		{
			break;
		}
	}

	/* A body that is held on all sides must not gather speed from tick to tick. A speed kept for the landing is not meant by
	 * this, also if there was no way at all: the landing at the end of the tick still needs it. */
	if (!progress && doors == 0 && !kept)
	{
		Travel_Zero (b->velocity);
		rep->went_nowhere = 1;
	}
	return doors > 0;
}


/* ------------------------------------------------------------------------------------------------------------
 * Mover_Free
 * ------------------------------------------------------------------------------------------------------------ */

/* Is there room this far in this direction? When the questions are used up the answer is no, which ends every search. */
static int Travel_AskFree (travel_search_t *q, const vec3_t dir, float distance)
{
	vec3_t	place;

	if (q->asked >= TRAVEL_FREE_QUESTIONS)
	{
		return 0;
	}
	q->asked++;
	Travel_Ahead (q->from, dir, distance, place);
	return q->w->fits (q->w->ctx, place, q->box) != 0;
}

/* The next distance to ask at. Small steps close by, where most players are freed, and never more than one unit up to 16,
 * because a free place may be narrow. */
static float Travel_NextDistance (float distance)
{
	if (distance < 0.0625f)
	{
		return 0.0625f;
	}
	if (distance < 0.25f)
	{
		return 0.25f;
	}
	if (distance < 1.0f)
	{
		return distance * 2.0f;
	}
	return distance + 1.0f;
}

/* Asks all directions at one distance. Returns the number of the first one with room, or -1. blocked holds for each direction
 * the last distance without room. */
static int Travel_FirstFree (travel_search_t *q, float distance, float *blocked)
{
	vec3_t	dir;
	int		i, straight_only;

	/* Far out the questions do not suffice for all directions at every step. */
	straight_only = distance > TRAVEL_FREE_COARSE && distance < q->reach && ((int)distance & 1) != 0;

	for (i = 0; i < TRAVEL_DIRECTIONS; i++)
	{
		if (!Travel_Direction (i, dir) && straight_only)
		{
			continue;
		}
		if (Travel_AskFree (q, dir, distance))
		{
			return i;
		}
	}

	/* Only now: after a find the distances of the step before are still needed, to look between the two. */
	for (i = 0; i < TRAVEL_DIRECTIONS; i++)
	{
		if (!Travel_Direction (i, dir) && straight_only)
		{
			continue;
		}
		blocked[i] = distance;
	}
	return -1;
}

/* Finds the near end of the room between a distance without room and one with room. The answer always has room. */
static float Travel_Narrow (travel_search_t *q, const vec3_t dir, float closed, float open)
{
	float	gap, middle;

	gap = open - closed;
	while (gap > TRAVEL_FREE_EXACT)
	{
		middle = (open + closed) * 0.5f;
		if (Travel_AskFree (q, dir, middle))
		{
			open = middle;
		}
		else
		{
			closed = middle;
		}
		gap = open - closed;
	}
	return open;
}

int Mover_Free (mover_state_t *s, const mover_rules_t *r, const mover_world_t *w, mover_report_t *rep)
{
	travel_search_t	q;
	mover_box_t		box;
	vec3_t			dir, place;
	float			blocked[TRAVEL_DIRECTIONS];
	float			distance, best, ask;
	int				i, found;

	Mover_Box (s, r, &box);
	if (w->fits (w->ctx, s->origin, &box))
	{
		return 1;
	}

	q.w = w;
	q.box = &box;
	q.from = s->origin;
	q.reach = r->free_reach;
	q.asked = 1;
	for (i = 0; i < TRAVEL_DIRECTIONS; i++)
	{
		blocked[i] = 0.0f;
	}

	distance = 0.0f;
	found = -1;
	while (found < 0)
	{
		if (!(distance < q.reach) || q.asked >= TRAVEL_FREE_QUESTIONS)
		{
			return 0;
		}
		distance = Travel_NextDistance (distance);
		if (distance > q.reach)
		{
			distance = q.reach;
		}
		found = Travel_FirstFree (&q, distance, blocked);
	}
	Travel_Direction (found, dir);
	best = Travel_Narrow (&q, dir, blocked[found], distance);

	/* The first find need not be the best. A direction that is liked better wins if it is equally near, one that is liked less
	 * only if it is clearly nearer. */
	for (i = 0; i < TRAVEL_DIRECTIONS; i++)
	{
		if (i == found)
		{
			continue;
		}
		if (i < found)
		{
			ask = best + TRAVEL_FREE_EQUAL;
		}
		else
		{
			ask = best - (TRAVEL_FREE_EQUAL + TRAVEL_FREE_EXACT);
		}
		if (ask > q.reach)
		{
			ask = q.reach;
		}
		if (ask <= 0.0f)
		{
			continue;
		}
		Travel_Direction (i, dir);
		if (Travel_AskFree (&q, dir, ask))
		{
			best = Travel_Narrow (&q, dir, blocked[i], ask);
			found = i;
		}
	}

	Travel_Direction (found, dir);
	Travel_Ahead (s->origin, dir, best, place);
	Travel_Copy (place, s->origin);
	rep->had_to_be_freed = 1;
	return 1;
}


/* ------------------------------------------------------------------------------------------------------------
 * Questions
 *
 * Points that the description leaves open, and what is done here.
 *
 *  2. The rule for gentle faces looks at the present speed, also if other faces were touched at this spot before.
 *  3. An answer "inside" with share 0 and a normal that the speed leads into: with ramp_recovery 1 a shift is tried first,
 *     because such a normal is doubtful. With ramp_recovery 0 it is a usual contact.
 *  4. With ramp_recovery 0, share 0 at a face already dealt with, or without a normal, ends the move at once. The remaining
 *     tries could only repeat the same question.
 *  5. free_step is the limit for each shift, so two shifts in one call may add up to twice that.
 *  6. A body that hangs and cannot be shifted gets one contact in the report, unless the face was entered before. The contact
 *     had an effect, it ended the move, and Mover_Walk tries a stair only if there are contacts.
 *  7. contact.after is the speed right after the touch. The rule "Nowhere" acts at the end of the call and does not change it.
 *  8. A share between 0 and 1 without a normal: the way is used, the speed stays, it counts as a try. The entity is entered
 *     in touched, but there is no contact in the report, since nothing changed.
 *  9. Entities of doubtful answers (a body that hangs) are entered in touched too. Those of mere questions are not.
 * 10. Normals that differ by no more than 0.00002 on each axis count as one face. As two faces they would make three in a
 *     groove, and rule 4 would stop the body there.
 * 11. A shift does not look for doors. A body that hangs within free_step of a door could be shifted past its plane.
 * 12. max_contacts outside 1 to MOVER_MAX_CONTACTS is brought into that range.
 * 13. Mover_Free asks at 1/16, 1/4, 1/2, 1 and then at every whole unit, beyond 6 units in the slanting directions at every
 *     second one, and then looks closer. A free place narrower than these steps can be missed. With free_reach above 16 the
 *     search may end before that distance, when the 300 questions are used up.
 * 14. Mover_Free takes the nearest free place even if it lies on the other side of a thin wall.
 * 15. A single face held double (10) is still one face for rule 1: except on the floor the second touch turns the arrival speed
 *     once more, and rule 5 is not asked.
 * 16. A shift alone does not begin a new spot, although the body has moved. Only a share above 0 or a door does.
 * 17. For the rule for gentle faces the way up to a door is a free way too. A door passed with share 0 is none: a gentle slope
 *     touched with share 0 right behind it is treated like one at the very start of the call. With MOVER_LANDING_TRICK this
 *     makes no difference, because the rule needs no free way there.
 * 18. With MOVER_LANDING_TRICK and ramp_recovery 0 the rule for gentle faces can also end the move at an answer "inside" with
 *     share 0, since that is a usual contact (3). The velocity then stays, although the body is inside something.
 * ------------------------------------------------------------------------------------------------------------ */
