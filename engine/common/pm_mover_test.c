/* Copyright (C) 2026 FTESurf contributors. SPDX-License-Identifier: GPL-2.0-or-later */
/*
pm_mover_test.c - Patch 3042: guards the player mover of mover.h against unwanted changes. Part of pm_selftest.

A small world made of blocks, and fixed keys for each kind of movement. What the mover did with them was recorded once; from
then on every tick has to come out the same, to the last bit, on every computer. The recorded results say nothing about right
or wrong: that was judged when they were taken, by the comparisons of Patch 3042. No map and no setting of the server is read.

A wanted change of the movement needs new results: tools/pm_mover_record.py writes them (pm_mover_results.h) from what
`pm_selftest record` prints.
The file also compiles without the engine (MOVER_STANDALONE), together with the mover_*.c files.
*/
#ifdef MOVER_STANDALONE
#include <stdio.h>
#include <string.h>
#include "mover.h"
#define Con_Printf printf
#else
#include "quakedef.h"
#include "mover.h"
#endif

int PMMover_SelfTest (int record);


/* ------------------------------------------------------------------------------------------------- the world */

typedef struct
{
	float	mins[3], maxs[3];
	float	cut[4];			/* one more face: direction and distance; 0 0 0 = none */
	int		contents;
	int		slide;
	int		ent;
} mtblock_t;

#define MT_SOLID	MOVER_CONTENTS_SOLID
#define MT_LADDER	(MOVER_CONTENTS_SOLID|MOVER_CONTENTS_LADDER)
#define MT_GAP		0.03125f	/* the distance a sweep keeps from a face */

static const mtblock_t mt_block[] =
{
	/* floor, stairs of 16, a kerb, a low ceiling, a wall with a corner */
	{{-512, -512,  -64}, {2048,  512,    0}, {0}, MT_SOLID},
	{{ 300, -512,    0}, { 700, -200,   16}, {0}, MT_SOLID},
	{{ 332, -512,   16}, { 700, -200,   32}, {0}, MT_SOLID},
	{{ 364, -512,   32}, { 700, -200,   48}, {0}, MT_SOLID},
	{{ 900, -512,    0}, { 940, -200,   12}, {0}, MT_SOLID, 0, 1},
	{{ 300,  200,   56}, { 700,  512,   80}, {0}, MT_SOLID},
	{{1200, -512,    0}, {1216,  512,  300}, {0}, MT_SOLID},
	{{1000,   60,    0}, {1200,   76,  200}, {0}, MT_SOLID, 0, 2},
	/* a steep ramp of three pieces: the second leans a little differently, the third sticks out with an edge that stops */
	{{   0, 2000,    0}, {1000, 2200,  266}, {0, -0.8f, 0.6f, -1600}, MT_SOLID},
	{{1000, 2000,    0}, {1600, 2200,  290}, {-0.0199960f, -0.7998400f, 0.5998800f, -1619.706f}, MT_SOLID, 0, 3},
	{{1600, 2000,    0}, {2400, 2200,  310}, {-0.0199960f, -0.7998400f, 0.5998800f, -1619.106f}, MT_SOLID},
	{{   0, 1500, -500}, {3000, 2500, -480}, {0}, MT_SOLID},
	/* two steep ramps that face each other */
	{{3000, 1800,    0}, {4400, 2000,  266}, {0.05f, 0.7989993f, 0.5992495f, 1748.0f}, MT_SOLID},
	{{3000, 2000,    0}, {4400, 2200,  266}, {0, -0.8f, 0.6f, -1600}, MT_SOLID},
	/* a gentle hill */
	{{-400, 2600,  -64}, {   0, 3400,    0}, {0}, MT_SOLID},
	{{   0, 2600,  -64}, { 400, 3400,  108}, {-0.2588190f, 0, 0.9659258f, 0}, MT_SOLID},
	{{ 400, 2600,  -64}, { 800, 3400,  108}, { 0.2588190f, 0, 0.9659258f, 207.0552f}, MT_SOLID},
	{{ 800, 2600,  -64}, {1600, 3400,    0}, {0}, MT_SOLID},
	/* a pool: water, slime, a bank to climb */
	{{-400, 3900, -260}, { 400, 4300, -240}, {0}, MT_SOLID},
	{{ 200, 3900, -240}, { 400, 4300,    0}, {0}, MT_SOLID},
	{{-200, 3900, -240}, { 200, 4300,  -10}, {0}, MOVER_CONTENTS_WATER},
	{{-400, 3900, -240}, {-200, 4300,  -10}, {0}, MOVER_CONTENTS_SLIME},
	{{-800, 3900, -260}, {-400, 4300, -240}, {0}, MT_SOLID},
	{{-600, 3900, -240}, {-400, 4300,  -10}, {0}, MOVER_CONTENTS_LAVA},
	/* a ladder on a wall, with a floor at its foot and one at its top */
	{{   0, 4900,  -16}, { 300, 5100,    0}, {0}, MT_SOLID},
	{{ 300, 4984,    0}, { 308, 5016,  200}, {0}, MT_LADDER},
	{{ 308, 4900,    0}, { 600, 5100,  200}, {0}, MT_SOLID},
	/* slide brushes: flat, steep with jumps, flat and holding */
	{{   0, 5400,  -16}, { 600, 6600,    0}, {0}, MT_SOLID, MOVER_SLIDE_ON, 4},
	{{ 600, 5400, -400}, {1200, 6600,    0}, {0.5f, 0, 0.8660254f, 300}, MT_SOLID, MOVER_SLIDE_ON|MOVER_SLIDE_JUMP, 5},
	{{1200, 5400, -420}, {4000, 6600, -346}, {0}, MT_SOLID, MOVER_SLIDE_ON|MOVER_SLIDE_HOLD, 6},
	/* the floors on both sides of a door */
	{{   0, 6900,  -16}, { 440, 7100,    0}, {0}, MT_SOLID},
	{{-300, 7400,  -16}, { 300, 8600,    0}, {0}, MT_SOLID},
	/* a floor that ends at a steep slope */
	{{-400, 9000, -300}, {   0, 9400,    0}, {0}, MT_SOLID},
	{{   0, 9000, -300}, { 240, 9400,    0}, {0.8f, 0, 0.6f, 0}, MT_SOLID, 0, 7},
	/* a hill of 30 degrees: fast enough, its way up throws a player into the air */
	{{-600, 9600,  -64}, {   0, 10400,   0}, {0}, MT_SOLID},
	{{   0, 9600,  -64}, { 400, 10400, 231}, {-0.5f, 0, 0.8660254f, 0}, MT_SOLID},
	{{ 400, 9600,  -64}, { 800, 10400, 231}, { 0.5f, 0, 0.8660254f, 400}, MT_SOLID},
	{{ 800, 9600,  -64}, {1800, 10400,   0}, {0}, MT_SOLID},
};

/* The door: who comes to x = MT_DOORX here goes on at MT_EXIT, turned to the left by a right angle. */
#define MT_DOORX	400.0f
#define MT_DOORY	7000.0f
static const float mt_exit[3] = {0, 7500, 0};

static void MT_Nothing (const float end[3], mover_hit_t *out)
{
	memset(out, 0, sizeof(*out));
	out->share = 1;
	out->end[0] = end[0]; out->end[1] = end[1]; out->end[2] = end[2];
	out->ent = MOVER_NO_ENT;
}

static float MT_Dot (const float a[3], const float b[3])
{
	return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
}

/* Face number i of a block, moved outwards by the size of the box. Returns 0 behind the last one. */
static int MT_Face (const mtblock_t *b, int i, const mover_box_t *box, float n[3], float *dist)
{
	int k;

	n[0] = n[1] = n[2] = 0;
	if (i < 3)
	{
		n[i] = 1;
		*dist = b->maxs[i];
	}
	else if (i < 6)
	{
		n[i-3] = -1;
		*dist = -b->mins[i-3];
	}
	else if (i == 6 && (b->cut[0] || b->cut[1] || b->cut[2]))
	{
		n[0] = b->cut[0]; n[1] = b->cut[1]; n[2] = b->cut[2];
		*dist = b->cut[3];
	}
	else
		return 0;
	for (k = 0; k < 3; k++)
		*dist -= n[k] * (n[k] > 0 ? box->mins[k] : box->maxs[k]);
	return 1;
}

/* On ramps of many pieces the collision of a map sometimes gives a wrong answer to a player who stands correctly right in front
 * of the face: the face again, or "inside". The help at a seam is for these, so the first piece of the ramp has three such spots. */
static int MT_WrongAnswer (const vec3_t from, const mover_box_t *box, int why, mover_hit_t *out)
{
	const mtblock_t *ramp;
	float n[3], dist, away;
	int i, k;

	if ((why != MOVER_WHY_MOVE && why != MOVER_WHY_WAY_OUT) || from[1] < 1900 || from[1] > 2300)
		return 0;
	for (i = 0; i < 3; i++)
		if (from[0] > (float)(300 + 200*i) && from[0] < (float)(320 + 200*i))
			break;
	if (i == 3)
		return 0;
	for (ramp = mt_block; ramp->cut[1] >= 0; ramp++)
		;
	MT_Face(ramp, 6, box, n, &dist);
	away = MT_Dot(n, from) - dist;
	if (!(away > 0 && away < 0.04f))
		return 0;
	MT_Nothing(from, out);
	out->share = 0;
	out->ent = ramp->ent;
	out->contents = ramp->contents;
	if (i == 0)
	{
		for (k = 0; k < 3; k++)
			out->normal[k] = n[k];
		out->plane_dist = dist;
	}
	else
	{
		out->began_inside = 1;
		out->stayed_inside = i == 2;
	}
	return 1;
}

static void MT_Sweep (void *ctx, const vec3_t from, const vec3_t to, const mover_box_t *box, int why, mover_hit_t *out)
{
	const int count = sizeof(mt_block)/sizeof(mt_block[0]);
	int i, f, k;
	(void)ctx;

	if (MT_WrongAnswer(from, box, why, out))
		return;
	MT_Nothing(to, out);
	for (i = 0; i < count; i++)
	{
		const mtblock_t *b = &mt_block[i];
		float n[3], best[3] = {0, 0, 0}, dist, bestdist = 0, enter = -1, leave = 1;
		int startout = 0, endout = 0, miss = 0;

		if (!(b->contents & MOVER_CONTENTS_SOLID))
			continue;
		for (f = 0; !miss && MT_Face(b, f, box, n, &dist); f++)
		{
			const float d1 = MT_Dot(n, from) - dist, d2 = MT_Dot(n, to) - dist;
			float t;
			if (d1 > 0)
				startout = 1;
			if (d2 > 0)
				endout = 1;
			if (d1 > 0 && (d2 >= MT_GAP || d2 >= d1))
				miss = 1;
			else if (d1 > d2 && d1 > 0)
			{
				t = (d1 - MT_GAP) / (d1 - d2);
				if (t < 0)
					t = 0;
				if (t > enter)
				{
					enter = t;
					bestdist = dist;
					best[0] = n[0]; best[1] = n[1]; best[2] = n[2];
				}
			}
			else if (d1 < d2 && d2 > 0)
			{
				t = (d1 + MT_GAP) / (d1 - d2);
				if (t < leave)
					leave = t;
			}
		}
		if (miss)
			continue;
		if (!startout)
		{
			MT_Nothing(from, out);
			out->share = 0;
			out->ent = b->ent;
			out->contents = b->contents;
			out->began_inside = 1;
			out->stayed_inside = !endout;
			return;
		}
		if (enter >= 0 && enter < leave && enter < out->share)
		{
			out->share = enter;
			out->plane_dist = bestdist;
			for (k = 0; k < 3; k++)
			{
				out->normal[k] = best[k];
				out->end[k] = from[k] + enter * (to[k] - from[k]);
			}
			out->ent = b->ent;
			out->contents = b->contents;
			out->slide = b->slide;
		}
	}
}

static int MT_Through (void *ctx, mover_body_t *body, const vec3_t to, mover_hit_t *out)
{
	const float *from = body->origin;
	float t, y, z, x;

	MT_Sweep(ctx, body->origin, to, &body->box, MOVER_WHY_MOVE, out);
	if (!(from[0] < MT_DOORX && to[0] >= MT_DOORX))
		return 0;
	t = (MT_DOORX - from[0]) / (to[0] - from[0]);
	y = from[1] + t * (to[1] - from[1]) - MT_DOORY;
	z = from[2] + t * (to[2] - from[2]);
	if (t > out->share || y < -60 || y > 60 || z < 0 || z > 100)
		return 0;
	body->origin[0] = mt_exit[0] - y;
	body->origin[1] = mt_exit[1];
	body->origin[2] = mt_exit[2] + z;
	x = body->velocity[0]; body->velocity[0] = -body->velocity[1]; body->velocity[1] = x;
	x = body->carry[0]; body->carry[0] = -body->carry[1]; body->carry[1] = x;
	body->view[1] += 90;
	MT_Nothing(body->origin, out);
	out->share = t;
	return 1;
}

static int MT_Contents (void *ctx, const vec3_t p)
{
	int i, k, all = 0;
	(void)ctx;

	for (i = 0; i < (int)(sizeof(mt_block)/sizeof(mt_block[0])); i++)
	{
		const mtblock_t *b = &mt_block[i];
		for (k = 0; k < 3 && p[k] >= b->mins[k] && p[k] <= b->maxs[k]; k++)
			;
		if (k == 3 && MT_Dot(b->cut, p) <= b->cut[3])
			all |= b->contents;
	}
	return all;
}

static int MT_Fits (void *ctx, const vec3_t at, const mover_box_t *box)
{
	mover_hit_t hit;
	MT_Sweep(ctx, at, at, box, MOVER_WHY_ROOM, &hit);
	return !hit.began_inside;
}


/* ------------------------------------------------------------------------------------------------- the keys */

/* The same keys for a number of ticks of 0.015 s, or for as long in ticks of 0.01 s. The view turns by turn degrees in each tick. */
typedef struct
{
	int				ticks;
	unsigned		keys;
	float			forward, side, up;
	float			yaw, turn, pitch;
	float			carry[3];
	int				area;
	unsigned		forbid;
	mover_kind_t	kind;
	float			tilt, wait;		/* of the view; between landing and the next jump */
	int				fly;			/* 1 free flight, 2 soft */
} mtkeys_t;

enum {MT_SURF, MT_BARE, MT_BHOP, MT_TRICK, MT_AHOP, MT_HL2, MT_HL2PRE, MT_EXACT};	/* kinds of play; BARE: Surf with every help off; EXACT: today's Surf (Patch 3087) */

#define JUMP	MOVER_KEY_JUMP
#define CROUCH	MOVER_KEY_CROUCH
#define SPEED	MOVER_KEY_SPEED

static const mtkeys_t mt_floor[] = {
	{25, 0, 450}, {15}, {70, 0, 450, 0, 0, 0, 0, 10}, {20, SPEED, 450, -450, 0, -10}, {20, 0, 450, 450, 0, 0, 1}, {150, 0, 450}, {60, 0, 450, 0, 0, 60, 0.3f},
	{40, 0, 450, 0, 0, 40}, {30, 0, -450, 100, 0, 40}, {50, 0, 450, -450, 0, 30}, {0}};
static const mtkeys_t mt_hop[] = {
	{20, 0, 450}, {45, JUMP, 0, 450, 0, 0, -1.4f}, {45, JUMP, 0, -450, 0, -60, 1.4f}, {30, JUMP, 450, 450, 0, 0, -2}, {40, JUMP, 0, -450, 0, -60, 2.5f}, {40}, {0}};
static const mtkeys_t mt_ramp[] = {
	{40, 0, 0, -450, 0, 0}, {30, 0, 0, -450, 0, 0, 0.3f}, {30, 0, 0, -450, 0, 12, -0.5f}, {60, 0, 0, 450, 0, 0, -1}, {0}};
static const mtkeys_t mt_seam[] = {
	{40, 0, 0, -450, 0, 0}, {20, CROUCH, 0, -450, 0, 4}, {60, 0, 0, -450, 0, 2}, {40, 0, 0, 450, 0, 0, -1}, {0}};
static const mtkeys_t mt_hill[] = {
	{70, 0, 450}, {40, JUMP, 450}, {60, JUMP, 0, 450, 0, 0, -0.8f}, {40, JUMP|SPEED, 450, 0, 0, -10}, {40, 0, 450, 0, 0, 180}, {0}};
static const mtkeys_t mt_steep[] = {
	{40, 0, 450}, {40, JUMP, 450}, {60, JUMP, 0, 450, 0, 0, -0.5f}, {60, 0, 450, 0, 0, 180}, {40, JUMP, 450, 0, 0, 180}, {0}};
static const mtkeys_t mt_ladder[] = {
	{30, 0, 450}, {60, 0, 450, 0, 0, 0, 0, -40}, {50, 0, -450, 0, 0, 0, 0, -40}, {40, 0, 0, 0, 0, 0}, {60, CROUCH, 450, 0, 0, 0, 0, -60},
	{20, 0, 450, 200, 0, 20, 0, -60}, {40, JUMP, 450, 0, 0, 0, 0, -60}, {90, 0, 450, 0, 0, 5, 0, -70}, {60, 0, 450, 0, 0, 0, 0, -70}, {40, 0, 450, 0, 0, 180, 0, 60}, {0}};
static const mtkeys_t mt_water[] = {
	{60, 0, 0, 0, 0, 0}, {60, 0, 450, 0, 0, 180, 0, 30}, {60, JUMP, 450, 0, 0, 90, 2}, {40, CROUCH, 450, 0, -200, 0, 0, 60}, {120, 0, 450, 450, 0, 0, 0.4f, -20},
	{60, JUMP}, {150, JUMP, 450, 0, 0, 0}, {60, 0, 450}, {0}};
static const mtkeys_t mt_crouch[] = {
	{10, CROUCH, 450}, {8, 0, 450}, {12, CROUCH, 450}, {60, CROUCH, 450, 0, 0, 60}, {60, 0, 450, 0, 0, 60}, {30, JUMP, 450, 0, 0, 0}, {10, 0, -450},
	{120, CROUCH, 450, 450, 0, 45}, {20, 0, 450, 0, 0, -90}, {80, 0, 450, 0, 0, -80}, {40, JUMP|CROUCH, 450, 0, 0, -80}, {20, JUMP, 450, 0, 0, -80}, {6, CROUCH, 450}, {20, JUMP, 450}, {0}};
static const mtkeys_t mt_slidearea[] = {
	{20, 0, 450}, {40, 0, 450, 0, 0, 0, 0, 0, {0}, MOVER_SLIDE_ON}, {40, JUMP, 0, 450, 0, 0, -1, 0, {0}, MOVER_SLIDE_ON|MOVER_SLIDE_JUMP}, {30, CROUCH, 0, -450, 0, 0, 1, 0, {0}, MOVER_SLIDE_ON|MOVER_SLIDE_HOLD},
	{40, JUMP, 450, 0, 0, 0, 0, 0, {0}, MOVER_SLIDE_ON|MOVER_SLIDE_NO_GRAVITY}, {20, 0, 450}, {30, JUMP, 450}, {40, 0, 0, 450, 0, 10, -1, 0, {0}, MOVER_SLIDE_ON|MOVER_SLIDE_HOLD|MOVER_SLIDE_NO_GRAVITY}, {30}, {0}};
static const mtkeys_t mt_slidebrush[] = {
	{60, 0, 450}, {20, JUMP, 450}, {60, 0, 0, 450, 0, 0, -0.5f}, {60, JUMP, 0, -450, 0, 0, 0.5f}, {60, JUMP}, {40, CROUCH, 450}, {60, 0, 450, 0, 0, 180}, {0}};
static const mtkeys_t mt_booster[] = {
	{40, 0, 450, 0, 0, 0, 0, 0, {200, 0, 0}}, {40, 0, 0, 0, 0, 0, 0, 0, {-150, 80, 0}}, {40, JUMP, 450, 0, 0, 0, 0, 0, {0, -120, 0}}, {30, 0, 0, 450, 0, 0, -1, 0, {0, 0, 1500}},
	{60, 0, 0, -450, 0, 0, 1, 0, {60, 0, -400}}, {30}, {20, 0, 0, 0, 0, 0, 0, 0, {300, 0, 0}, 0, 0, MOVER_KIND_DEAD}, {0}};
static const mtkeys_t mt_door[] = {
	{70, 0, 450}, {30, JUMP, 450, 0, 0, 0, 0, 0, {50, 20, 0}}, {40, 0, 450, 450, 0, 90, -1}, {30}, {0}};
static const mtkeys_t mt_tired[] = {
	{10, 0, 450}, {200, JUMP, 450}, {60, 0, 450, 0, 0, 90}, {30}, {50, JUMP}, {100, 0, 0, 450}, {0}};
static const mtkeys_t mt_other[] = {
	{40, JUMP, 450, 450, 0, 0, 0, 0, {0}, 0, JUMP|MOVER_KEY_RIGHT}, {40, CROUCH, 450, -450, 0, 0, 0, 0, {0}, 0, CROUCH|MOVER_KEY_FORWARD}, {30, JUMP, 450}, {20, 0, 450, 0, 0, 0, 0, 0, {0}, 0, 0, MOVER_KIND_FROZEN},
	{60, 0, 450, 0, 0, 0, 0, 0, {0}, 0, 0, MOVER_KIND_DEAD}, {30, 0, 450}, {0}};
static const mtkeys_t mt_inside[] = {{30}, {60, 0, 450, 0, 0, 180}, {0}};
static const mtkeys_t mt_push[] = {
	{40, SPEED, 450}, {40, JUMP|SPEED, 450}, {40, JUMP|CROUCH, 450, 0, 0, 20}, {60, JUMP, 450, 450, 0, 90}, {60, JUMP, -450, 0, 0, 90}, {0}};
static const mtkeys_t mt_corner[] = {
	{25, 0, 450}, {30, 0, 450, 0, 0, 45}, {30, JUMP, 450, 0, 0, 40}, {30, JUMP, 450, -450, 0, 45}, {30, 0, -450, 0, 0, 45}, {0}};
static const mtkeys_t mt_groove[] = {
	{40, 0, 0, 450, 0, 0}, {40, 0, 0, -450, 0, 0}, {40, CROUCH, 450}, {60, 0, 0, 450, 0, 0, -1}, {0}};
static const mtkeys_t mt_fast[] = {{12, 0, 450}, {12, JUMP, 0, 450, 0, 0, -3}, {20, 0, -450}, {0}};
static const mtkeys_t mt_ledge[] = {
	{30, SPEED, 450}, {30}, {10, SPEED, 450}, {30}, {12, SPEED, 450}, {40}, {30, 0, -450}, {20, JUMP|CROUCH, 450}, {60, 0, 0, 450}, {0}};
static const mtkeys_t mt_swim[] = {
	{40, 0, 450, 450, 0, 0, 0, 20, {0}, 0, MOVER_KEY_RIGHT}, {30, 0, -450, -450, 0, 0, 0, 20, {0}, 0, MOVER_KEY_LEFT}, {30, SPEED, -450, 100, 100, 0, 0, -20, {0}, 0, MOVER_KEY_BACK},
	{30, 0, 450, 0, 0, 0, 0, 0, {0}, 0, MOVER_KEY_FORWARD}, {30, 0, 0, 0, 0, 0, 0, 0, {40, 20, 90}}, {30, CROUCH, 450, 450, 450, 180, 1, 30, {0, 0, -60}}, {20, JUMP, 0, 0, 0, 180},
	{40, 0, 450, 0, 0, 200, 0, -40, {0}, 0, 0, MOVER_KIND_WALKING, 35}, {40, JUMP, 450, 0, 0, 180}, {30, 0, 0, 0, 0, 0, 0, 0, {0}, 0, 0, MOVER_KIND_DEAD}, {60, JUMP, 450, 450, 0, 0}, {60, 0, 450, 0, -450, 540, 0, 80}, {0}};
static const mtkeys_t mt_climbing[] = {
	{30, 0, 450}, {30, 0, 450, 0, 0, 0, 0, -80}, {15, 0, -450, 0, 0, 0, 0, -80, {0}, 0, MOVER_KEY_BACK}, {15, 0, 450, 450, 0, 0, 0, -80, {0}, 0, MOVER_KEY_RIGHT}, {15, 0, 450, -450, 0, 0, 0, -80, {0}, 0, MOVER_KEY_LEFT|MOVER_KEY_FORWARD},
	{10, 0, 0, 450, 0, 0}, {10, 0, 0, -450, 0, 0, 1}, {20, SPEED|CROUCH, 450, -450, 0, 10, 0, -30, {0}, 0, CROUCH}, {8, JUMP, 0, 0, 0, 0, 0, 0, {0}, 0, JUMP}, {8, JUMP}, {30, 0, 450, 0, 0, 0, 0, -20}, {20, 0, 450, 0, 0, 30, 0, -20, {0}, 0, 0, MOVER_KIND_DEAD}, {20, 0, -450}, {0}};
static const mtkeys_t mt_wait[] = {
	{60, JUMP, 450, 0, 0, 0, 0, 0, {0}, 0, 0, MOVER_KIND_WALKING, 0, 0.1f}, {120, JUMP, 450, 0, 0, 170, 0, 0, {0}, 0, 0, MOVER_KIND_WALKING, 0, 0.3f}, {60, JUMP, 0, 450, 0, 100000, 0.7f}, {60, JUMP, 0, 450, 0, -99999, -0.7f, 89}, {0}};
/* ahop: a jump takes keys away and draws the legs up, the back key is remembered, sprint needs a new press */
static const mtkeys_t mt_drops[] = {
	{30, SPEED, 450}, {30, JUMP|SPEED, 450}, {4, JUMP|SPEED}, {30, JUMP|SPEED, 450}, {50, 0, 450}, {4, JUMP, -450}, {40, JUMP}, {30, 0, 450}, {1, 0, -450}, {40, JUMP, 0, 450},
	{40, 0, 450}, {30, JUMP, 0, 450, 0, 90}, {40, 0, 450, 0, 0, 90}, {30, JUMP, 450, -450, 0, 0}, {40, 0, -450, 0, 0, 180}, {40, JUMP, -450, 450, 0, 180}, {0}};
static const mtkeys_t mt_legs[] = {
	{20, 0, 450}, {60, JUMP, 450}, {30, 0, 450}, {38, JUMP|CROUCH, 450}, {60, JUMP, 450}, {30, 0, 450}, {20, CROUCH, 450}, {6, 0, 450}, {30, JUMP, 450}, {30, 0, -450, 0, 0, 0}, {12, JUMP|CROUCH, -450}, {60, 0, -450}, {0}};
static const mtkeys_t mt_sprint[] = {
	{20, SPEED, 450}, {20, SPEED|CROUCH, 450}, {30, SPEED, 450}, {4, 0, 450}, {20, CROUCH, 450}, {6, CROUCH|SPEED, 450}, {30, SPEED, 450}, {2, 0, 450}, {20, SPEED, 450}, {10, JUMP|SPEED, 450},
	{4, JUMP, 450}, {40, SPEED, 450}, {30, SPEED, 450, 0, 0, 0, 0, 0, {0}, 0, SPEED}, {20, SPEED, 450}, {0}};
/* flies off out of a jump, a crouch that has begun, a low box, a ladder and water, and goes on from there on foot */
#define FLY(pitch, how)	pitch, {0}, 0, 0, MOVER_KIND_WALKING, 0, 0, how
static const mtkeys_t mt_fly[] = {
	{20, 0, 450}, {12, JUMP, 450}, {20, 0, 450, 0, 0, 30, 1, FLY(-50, 1)}, {60, 0, 450}, {30}, {10, CROUCH, 450}, {8, CROUCH, 0, 450, 200, 0, 0, FLY(0, 1)}, {50, CROUCH, 450}, {10, 0, 0, 0, 0, 0, 0, FLY(0, 1)},
	{8, JUMP|SPEED, -450, 0, 300, 0, 0, FLY(0, 1)}, {30, 0, 450}, {40, CROUCH}, {10, JUMP|CROUCH, 450}, {12, SPEED, 450, -450, -100, 0, 2, FLY(-20, 2)}, {25, CROUCH, 0, 0, 0, 0, 0, FLY(0, 2)}, {90}, {40, JUMP, 450}, {0}};
static const mtkeys_t mt_flyladder[] = {
	{30, 0, 450}, {40, 0, 450, 0, 0, 0, 0, -40}, {8, 0, -450, 0, 0, 0, 0, FLY(0, 2)}, {40, 0, 450}, {6, 0, 0, 0, -100, 0, 0, FLY(0, 1)}, {30, 0, 450, 0, 0, 0, 0, -60}, {4, 0, 0, 0, 0, 0, 0, FLY(0, 1)}, {30, 0, 450, 0, 0, 0, 0, -60}, {0}};
static const mtkeys_t mt_flywater[] = {
	{40, JUMP, 450, 0, 0, 90}, {10, 0, 0, 0, 200, 0, 0, FLY(0, 1)}, {40, JUMP, 450}, {10, 0, 450, 0, -300, 225, 0, FLY(0, 2)}, {60, JUMP, 450}, {0}};
/* falls from a little above the floor and stands there without a key, then crouches and gets up on the spot */
static const mtkeys_t mt_stand[] = {{20}, {40, CROUCH}, {30}, {10, JUMP}, {80}, {0}};


/* ------------------------------------------------------------------------------------------------ the results */

enum {MT_FLOOR, MT_CLIMB, MT_WET, MT_SLIDING, MT_LOW, MT_LANDED, MT_JUMPED, MT_CONTACTS, MT_STEPS, MT_WAYOUTS, MT_FREED, MT_CROSSED, MT_DROPPED, MT_REMEMBERED, MT_SPRINT, MT_LEGS, MT_AIRSTAND, MT_FLYING, MT_COUNTS};

typedef struct
{
	unsigned long long	hash;				/* every tick, every value */
	float				end[3];				/* where it ended, to show how far a wrong one is off */
	short				count[MT_COUNTS];	/* ticks on a floor, on a ladder, in deep water, on a slide, with a low box; then events; then ticks with a key taken away, the back key remembered, sprint, legs up, getting up since the air */
} mtresult_t;

typedef struct
{
	const char		*name;
	int				play;
	float			start[3], speed[3];
	const mtkeys_t	*keys;
	unsigned		needs;					/* counts that must not be 0, or the case does not show what it is for */
} mtcase_t;

#define N(x) (1u << (x))
static const mtcase_t mt_case[] =
{
	{"floor, stairs, wall and corner",	MT_SURF,	{150, -350, 0.03125f},		{0, 0, 0},			mt_floor,		N(MT_FLOOR)|N(MT_STEPS)|N(MT_CONTACTS)|N(MT_LANDED)},
	{"floor, stairs, wall (bhop)",		MT_BHOP,	{150, -350, 0.03125f},		{0, 0, 0},			mt_floor,		N(MT_FLOOR)|N(MT_STEPS)|N(MT_CONTACTS)|N(MT_LANDED)},
	{"jumps in turns",					MT_SURF,	{-400, 100, 0.03125f},		{0, 0, 0},			mt_hop,			N(MT_JUMPED)|N(MT_LANDED)},
	{"jumps with tired legs",			MT_BHOP,	{-400, 0, 0.03125f},		{0, 0, 0},			mt_tired,		N(MT_JUMPED)|N(MT_LANDED)|N(MT_FLOOR)},
	{"ramp",							MT_SURF,	{100, 2080, 125},	{700, 0, -100},		mt_ramp,		N(MT_CONTACTS)},
	{"ramp (bhop)",						MT_BHOP,	{100, 2080, 125},	{600, 0, -100},		mt_ramp,		N(MT_CONTACTS)},
	{"seam between two ramps",			MT_SURF,	{100, 2080, 125},	{900, 0, -100},		mt_seam,		N(MT_CONTACTS)|N(MT_WAYOUTS)|N(MT_FREED)},
	{"seam between two ramps (Trick)",	MT_TRICK,	{200, 2090, 140},	{1500, 0, -300},	mt_seam,		N(MT_CONTACTS)|N(MT_WAYOUTS)|N(MT_FREED)},
	{"landing on a hill",				MT_SURF,	{-300, 3000, 90},	{400, 0, -300},		mt_hill,		N(MT_LANDED)|N(MT_JUMPED)},
	{"landing on a hill (Trick)",		MT_TRICK,	{-300, 3000, 90},	{400, 0, -300},		mt_hill,		N(MT_LANDED)|N(MT_JUMPED)},
	{"landing on a hill (ahop)",		MT_AHOP,	{-300, 3000, 90},	{400, 0, -300},		mt_hill,		N(MT_LANDED)|N(MT_JUMPED)},
	{"landing on a hill (HL2)",			MT_HL2,		{-300, 3000, 90},	{400, 0, -300},		mt_hill,		N(MT_LANDED)|N(MT_JUMPED)},
	{"up a steep hill",					MT_SURF,	{-60, 10000, 80},	{500, 0, 0},		mt_steep,		N(MT_CONTACTS)|N(MT_LANDED)|N(MT_JUMPED)},
	{"up a steep hill (bhop)",			MT_BHOP,	{-60, 10000, 80},	{500, 0, 0},		mt_steep,		N(MT_CONTACTS)|N(MT_LANDED)|N(MT_JUMPED)},
	{"up a steep hill (Trick)",			MT_TRICK,	{-60, 10000, 80},	{500, 0, 0},		mt_steep,		N(MT_CONTACTS)|N(MT_LANDED)|N(MT_JUMPED)},
	{"up a steep hill (ahop)",			MT_AHOP,	{-60, 10000, 80},	{500, 0, 0},		mt_steep,		N(MT_CONTACTS)|N(MT_LANDED)|N(MT_JUMPED)},
	{"down a steep hill",				MT_SURF,	{430, 10000, 300},	{250, 120, -350},	mt_steep,		N(MT_LANDED)|N(MT_JUMPED)},
	{"down a steep hill (bhop)",		MT_BHOP,	{430, 10000, 300},	{250, 120, -350},	mt_steep,		N(MT_LANDED)|N(MT_JUMPED)},
	{"down a steep hill (ahop)",		MT_AHOP,	{430, 10000, 300},	{250, 120, -350},	mt_steep,		N(MT_LANDED)|N(MT_JUMPED)},
	{"down a steep hill (HL2)",			MT_HL2,		{430, 10000, 300},	{250, 120, -350},	mt_steep,		N(MT_LANDED)|N(MT_JUMPED)},
	{"ladder with foot",				MT_SURF,	{230, 5000, 0.03125f},		{0, 0, 0},			mt_ladder,		N(MT_CLIMB)|N(MT_FLOOR)|N(MT_LANDED)},
	{"ladder with foot (HL2)",			MT_HL2,		{230, 5000, 0.03125f},		{0, 0, 0},			mt_ladder,		N(MT_CLIMB)|N(MT_FLOOR)|N(MT_LANDED)},
	{"water, slime and the climb out",	MT_SURF,	{0, 4100, 60},		{100, 0, -200},		mt_water,		N(MT_WET)|N(MT_FLOOR)},
	{"water, slime and the climb out (bhop)", MT_BHOP, {0, 4100, 60},	{100, 0, -200},		mt_water,		N(MT_WET)|N(MT_FLOOR)},
	{"crouch",							MT_SURF,	{0, 0, 0.03125f},			{0, 0, 0},			mt_crouch,		N(MT_LOW)|N(MT_JUMPED)|N(MT_FLOOR)},
	{"crouch (ahop)",					MT_AHOP,	{0, 0, 0.03125f},			{0, 0, 0},			mt_crouch,		N(MT_LOW)|N(MT_JUMPED)|N(MT_FLOOR)},
	{"slide area",						MT_SURF,	{-400, 0, 0.03125f},		{0, 0, 0},			mt_slidearea,	N(MT_SLIDING)|N(MT_JUMPED)|N(MT_FLOOR)},
	{"slide brush",						MT_SURF,	{450, 6000, 0.03125f},	{400, 0, 0},			mt_slidebrush,	N(MT_SLIDING)|N(MT_JUMPED)|N(MT_CONTACTS)},
	{"slide brush (bhop)",				MT_BHOP,	{400, 6000, 0.03125f},	{300, 0, 0},		mt_slidebrush,	N(MT_SLIDING)|N(MT_JUMPED)|N(MT_CONTACTS)},
	{"booster",							MT_SURF,	{-400, 0, 0.03125f},		{0, 0, 0},			mt_booster,		N(MT_FLOOR)|N(MT_JUMPED)|N(MT_LANDED)},
	{"door",							MT_SURF,	{100, 7000, 0.03125f},		{0, 0, 0},			mt_door,		N(MT_CROSSED)|N(MT_JUMPED)|N(MT_LANDED)},
	{"door with a booster",				MT_BHOP,	{330, 7010, 0.03125f},		{0, 0, 0},			mt_booster,		N(MT_CROSSED)|N(MT_JUMPED)},
	{"push at the jump, fast key (HL2)",	MT_HL2,	{-400, 0, 0.03125f},		{0, 0, 0},			mt_push,		N(MT_JUMPED)|N(MT_LANDED)},
	{"push at the jump, fast key (HL2, no limit)", MT_HL2PRE, {-400, 0, 0.03125f}, {0, 0, 0},		mt_push,		N(MT_JUMPED)},
	{"push at the jump, fast key (ahop)",	MT_AHOP, {-400, 0, 0.03125f},		{0, 0, 0},			mt_push,		N(MT_JUMPED)|N(MT_LANDED)},
	{"forbidden keys, frozen, dead",	MT_SURF,	{-400, 0, 0.03125f},		{0, 0, 0},			mt_other,		N(MT_JUMPED)|N(MT_LANDED)},
	{"start inside a wall",				MT_SURF,	{1190, -100, 0.03125f},	{0, 0, 0},			mt_inside,		N(MT_FREED)|N(MT_FLOOR)},
	{"corner of two walls",				MT_SURF,	{1080, -80, 60},			{500, 400, 200},	mt_corner,		N(MT_CONTACTS)|N(MT_LANDED)|N(MT_JUMPED)},
	{"corner of two walls (HL2)",		MT_HL2,		{1080, -80, 60},			{500, 400, 200},	mt_corner,		N(MT_CONTACTS)|N(MT_LANDED)|N(MT_JUMPED)},
	{"groove of two ramps",				MT_SURF,	{3100, 2000, 60},			{300, 100, -200},	mt_groove,		N(MT_CONTACTS)},
	{"groove of two ramps (no help)",	MT_BARE,	{3100, 2000, 60},			{300, -100, -200},	mt_groove,		N(MT_CONTACTS)},
	{"ramp with wrong answers (no help)", MT_BARE,	{100, 2080, 125},			{700, 0, -100},		mt_ramp,		N(MT_CONTACTS)},
	{"too fast",						MT_SURF,	{-400, -100, 40},			{9000, -5000, -4000}, mt_fast,		N(MT_CONTACTS)|N(MT_LANDED)},
	{"too fast (bhop)",					MT_BHOP,	{-400, 100, 0.03125f},		{-200, 4000, 3900},	mt_fast,		0},
	{"ledge at a steep slope",			MT_SURF,	{-60, 9200, 0.03125f},		{0, 0, 0},			mt_ledge,		N(MT_FLOOR)|N(MT_CONTACTS)},
	{"ledge at a steep slope (no help)", MT_BARE,	{-60, 9200, 0.03125f},		{0, 0, 0},			mt_ledge,		N(MT_FLOOR)|N(MT_CONTACTS)},
	{"swimming with forbidden keys",	MT_SURF,	{0, 4100, -100},			{0, 0, 0},			mt_swim,		N(MT_WET)},
	{"swimming with forbidden keys (HL2)", MT_HL2,	{-100, 4100, -200},			{0, 0, 0},			mt_swim,		N(MT_WET)},
	{"ladder with forbidden keys",		MT_SURF,	{230, 5000, 0.03125f},		{0, 0, 0},			mt_climbing,	N(MT_CLIMB)},
	{"ladder with forbidden keys (HL2)", MT_HL2PRE,	{230, 5000, 0.03125f},		{0, 0, 0},			mt_climbing,	N(MT_CLIMB)},
	{"pause between jumps, odd views",	MT_SURF,	{-400, 0, 0.03125f},		{0, 0, 0},			mt_wait,		N(MT_JUMPED)|N(MT_LANDED)},
	{"standing still",					MT_SURF,	{-400, 0, 0.8f},			{0, 0, 0},			mt_stand,		N(MT_FLOOR)|N(MT_LOW)|N(MT_LANDED)|N(MT_JUMPED)},
	{"standing still (bhop)",			MT_BHOP,	{-400, 0, 1.3f},			{0, 0, -20},		mt_stand,		N(MT_FLOOR)|N(MT_LOW)|N(MT_LANDED)|N(MT_JUMPED)},
	{"standing still (ahop)",			MT_AHOP,	{-400, 0, 1.7f},			{0, 0, 0},			mt_stand,		N(MT_FLOOR)|N(MT_LOW)|N(MT_LANDED)|N(MT_JUMPED)},
	{"standing still (HL2)",			MT_HL2,		{-400, 0, 0.8f},			{0, 0, 0},			mt_stand,		N(MT_FLOOR)|N(MT_LOW)|N(MT_LANDED)|N(MT_JUMPED)},
	{"keys at a jump (ahop)",			MT_AHOP,	{-400, 0, 0.03125f},		{0, 0, 0},			mt_drops,		N(MT_JUMPED)|N(MT_LANDED)|N(MT_DROPPED)|N(MT_REMEMBERED)|N(MT_SPRINT)},
	{"legs after a jump (ahop)",		MT_AHOP,	{-100, -350, 0.03125f},		{0, 0, 0},			mt_legs,		N(MT_JUMPED)|N(MT_LANDED)|N(MT_LEGS)|N(MT_AIRSTAND)|N(MT_LOW)},
	{"sprint key (ahop)",				MT_AHOP,	{-400, 0, 0.03125f},		{0, 0, 0},			mt_sprint,		N(MT_JUMPED)|N(MT_SPRINT)|N(MT_LOW)},
	{"pause between jumps, odd views (bhop)", MT_BHOP, {-400, 0, 0.03125f},		{0, 0, 0},			mt_wait,		N(MT_JUMPED)|N(MT_LANDED)},
	{"free flight",						MT_SURF,	{100, 0, 0.03125f},		{0, 0, 0},			mt_fly,			N(MT_FLYING)|N(MT_JUMPED)|N(MT_LANDED)|N(MT_LOW)|N(MT_FLOOR)},
	{"free flight (bhop)",				MT_BHOP,	{100, 0, 0.03125f},		{0, 0, 0},			mt_fly,			N(MT_FLYING)|N(MT_JUMPED)|N(MT_LANDED)|N(MT_LOW)|N(MT_FLOOR)},
	{"free flight (ahop)",				MT_AHOP,	{800, 0, 0.03125f},		{0, 0, 0},			mt_fly,			N(MT_FLYING)|N(MT_JUMPED)|N(MT_LANDED)|N(MT_LOW)|N(MT_LEGS)|N(MT_DROPPED)},
	{"free flight from a ladder",		MT_SURF,	{230, 5000, 0.03125f},		{0, 0, 0},			mt_flyladder,	N(MT_FLYING)|N(MT_CLIMB)},
	{"free flight from the water",		MT_SURF,	{0, 4100, -150},				{100, 0, 0},		mt_flywater,	N(MT_FLYING)|N(MT_WET)},
	{"jumps in turns (exact)",	MT_EXACT,	{-400, 100, 0.03125f},		{0, 0, 0},			mt_hop,			N(MT_JUMPED)|N(MT_LANDED)},
	{"ramp (exact)",	MT_EXACT,	{100, 2080, 125},	{700, 0, -100},		mt_ramp,		N(MT_CONTACTS)},
	{"seam between two ramps (exact)",	MT_EXACT,	{100, 2080, 125},	{900, 0, -100},		mt_seam,		N(MT_CONTACTS)|N(MT_WAYOUTS)|N(MT_FREED)},
	{"landing on a hill (exact)",	MT_EXACT,	{-300, 3000, 90},	{400, 0, -300},		mt_hill,		N(MT_LANDED)|N(MT_JUMPED)},
	{"up a steep hill (exact)",	MT_EXACT,	{-60, 10000, 80},	{500, 0, 0},		mt_steep,		N(MT_CONTACTS)|N(MT_LANDED)|N(MT_JUMPED)},
	{"down a steep hill (exact)",	MT_EXACT,	{430, 10000, 300},	{250, 120, -350},	mt_steep,		N(MT_LANDED)|N(MT_JUMPED)},
	{"ladder with foot (exact)",	MT_EXACT,	{230, 5000, 0.03125f},		{0, 0, 0},			mt_ladder,		N(MT_CLIMB)|N(MT_FLOOR)|N(MT_LANDED)},
	{"water, slime and the climb out (exact)",	MT_EXACT,	{0, 4100, 60},		{100, 0, -200},		mt_water,		N(MT_WET)|N(MT_FLOOR)},
	{"crouch (exact)",	MT_EXACT,	{0, 0, 0.03125f},			{0, 0, 0},			mt_crouch,		N(MT_LOW)|N(MT_JUMPED)|N(MT_FLOOR)},
	{"booster (exact)",	MT_EXACT,	{-400, 0, 0.03125f},		{0, 0, 0},			mt_booster,		N(MT_FLOOR)|N(MT_JUMPED)|N(MT_LANDED)},
	{"door (exact)",	MT_EXACT,	{100, 7000, 0.03125f},		{0, 0, 0},			mt_door,		N(MT_CROSSED)|N(MT_JUMPED)|N(MT_LANDED)},
	{"corner of two walls (exact)",	MT_EXACT,	{1080, -80, 60},			{500, 400, 200},	mt_corner,		N(MT_CONTACTS)|N(MT_LANDED)|N(MT_JUMPED)},
	{"groove of two ramps (exact)",	MT_EXACT,	{3100, 2000, 60},			{300, 100, -200},	mt_groove,		N(MT_CONTACTS)},
	{"ledge at a steep slope (exact)",	MT_EXACT,	{-60, 9200, 0.03125f},		{0, 0, 0},			mt_ledge,		N(MT_FLOOR)|N(MT_CONTACTS)},
	{"pause between jumps, odd views (exact)",	MT_EXACT,	{-400, 0, 0.03125f},		{0, 0, 0},			mt_wait,		N(MT_JUMPED)|N(MT_LANDED)},
	{"standing still (exact)",	MT_EXACT,	{-400, 0, 0.8f},			{0, 0, 0},			mt_stand,		N(MT_FLOOR)|N(MT_LOW)|N(MT_LANDED)|N(MT_JUMPED)},
	{"floor, stairs, wall and corner (exact)",	MT_EXACT,	{150, -350, 0.03125f},		{0, 0, 0},			mt_floor,		N(MT_FLOOR)|N(MT_STEPS)|N(MT_CONTACTS)|N(MT_LANDED)},
};

/* mt_want: what came out when the results were recorded, one for each case, in the same order */
#define PMMOVER_TEST_RESULTS
#include "pm_mover_results.h"

static void MT_Rules (mover_rules_t *r, int play)
{
	const int surf = play == MT_SURF || play == MT_BARE;

	if (play == MT_EXACT)
	{
		MT_Rules(r, MT_SURF);
		r->exact = r->check_lip = 1;
		return;
	}

	memset(r, 0, sizeof(*r));
	r->tick_s = play == MT_BHOP || play == MT_AHOP ? 0.01f : 0.015f;
	r->gravity = 800;
	r->gravity_factor = 1;
	r->gravity_parts = 2;
	r->top_speed = surf ? 260 : 250;
	r->axis_speed_max = 3500;
	r->ground_accel = play >= MT_HL2 ? 10 : 5;
	r->air_accel = play == MT_BHOP || play == MT_AHOP ? 1000 : 150;
	r->air_wish_limit = 30;
	r->friction = 4;
	r->stop_speed = play >= MT_HL2 ? 100 : 75;
	r->walk_min_speed = 1;
	r->crouch_speed_share = 0.34f;
	r->speed_key = play >= MT_HL2 ? MOVER_SPEED_KEY_FASTER_UPRIGHT : play == MT_AHOP ? MOVER_SPEED_KEY_FASTER : MOVER_SPEED_KEY_SLOWER;
	r->speed_key_factor = play >= MT_AHOP ? 1.68f : 0.52f;
	r->rising_grip = 0.25f;
	r->keep_air_grip = r->crouch_weakens_air_keys = surf || play == MT_TRICK;
	r->box_width = 32;
	r->height_stand = 62;
	r->height_crouch = play >= MT_HL2 ? 36 : 45;
	r->eye_stand = 64;
	r->eye_crouch = 47;
	r->crouch_feet_up = 0.5f * (r->height_stand - r->height_crouch);
	r->crouch_down_ms = 400;
	r->crouch_up_ms = 200;
	r->jump_speed = play >= MT_AHOP ? 160 : 301.9933774f;
	r->even_jumps = play == MT_BHOP;
	r->jump_push = play == MT_HL2PRE ? MOVER_JUMP_PUSH_UNLIMITED : play >= MT_AHOP ? MOVER_JUMP_PUSH_LIMITED : MOVER_JUMP_PUSH_NONE;
	r->jump_push_small = 0.1f;
	r->jump_push_large = 0.5f;
	r->no_jump_getting_up = play == MT_AHOP;
	r->hold_to_jump = play != MT_HL2PRE && play != MT_BARE;
	r->tired_mode = play == MT_BHOP;
	r->tired_jump_cost = 25;
	r->tired_recovery = 19;
	r->landing = play == MT_TRICK ? MOVER_LANDING_TRICK : play == MT_AHOP ? MOVER_LANDING_AHOP : play >= MT_HL2 || play == MT_BARE ? MOVER_LANDING_PLAIN : play == MT_SURF ? MOVER_LANDING_SURF : MOVER_LANDING_STANDARD;
	r->floor_steepness = 0.7f;
	r->floor_gap = 2;
	r->leave_speed = 140;
	r->step_height = 18;
	r->ledge_help = play != MT_BHOP && play != MT_BARE;
	r->slides = play != MT_BARE;
	r->slide_hold_reach = 64;
	r->max_contacts = 8;
	r->ramp_recovery = play != MT_BARE;
	r->free_step = 1;
	r->free_reach = 16;
	r->sink_speed = 60;
	r->water_speed_share = 0.8f;
	r->water_rise_speed = 100;
	r->slime_rise_speed = 80;
	r->lava_rise_speed = 50;
	r->climb_out_reach = 24;
	r->climb_out_max_fall = 180;
	r->climb_out_speed = 256;
	r->climb_out_flat_speed = 50;
	r->climb_out_time_s = 2;
	r->ladder_speed = 200;
	r->ladder_catch_reach = 2;
	r->ladder_hold_reach = 10;
	r->ladder_dampen = 0.2f;
	r->ladder_angle = -0.707f;
	r->ladder_jump_speed = 270;
	r->ladder_crouch_share = 0.34f;
	r->fly_speed = 4 * r->top_speed;
	r->fly_fast_factor = 2;
	if (play == MT_AHOP)
	{	/* as the maps of that kind have it */
		r->tick_s = 0.015f;
		r->gravity = 600;
		r->top_speed = 190;
		r->speed_key_factor = 1.68421053f;
		r->ground_accel = r->air_accel = 10;
		r->stop_speed = 100;
		r->crouch_speed_share = 0.33333333f;
		r->height_stand = 72;
		r->height_crouch = 36;
		r->eye_crouch = 28;
		r->crouch_feet_up = 36;
		r->keep_air_grip = 1;
		r->jump_drops_keys = 1;
		r->jump_drops_from_speed = 50;
		r->back_key_memory = 2;
		r->jump_lifts_legs_ms = 510;
		r->speed_key_new_press = 1;
	}
}


/* ----------------------------------------------------------------------------------------------- the check */

static unsigned long long MT_Hash (unsigned long long h, const void *data, int size)
{	/* FNV-1a */
	const unsigned char *b = data;
	while (size-- > 0)
		h = (h ^ *b++) * 1099511628211ull;
	return h;
}
#define MT_ADD(h, x) ((h) = MT_Hash((h), &(x), sizeof(x)))
static unsigned long long MT_AddInt (unsigned long long h, int value)
{
	return MT_Hash(h, &value, sizeof(value));
}

static int MT_Run (const mtcase_t *c, mtresult_t *got)
{
	static const mover_world_t world = {NULL, MT_Sweep, MT_Through, MT_Contents, MT_Fits};
	mover_rules_t rules;
	mover_state_t s;
	mover_report_t rep;
	const mtkeys_t *k;
	float x, height, turned = 0;	/* by doors */
	int i, j, count, stood, ticks = 0;

	MT_Rules(&rules, c->play);
	memset(got, 0, sizeof(*got));
	got->hash = 14695981039346656037ull;
	memset(&s, 0, sizeof(s));
	s.floor_ent = MOVER_NO_ENT;
	s.floor_normal[2] = 1;
	s.grip = 1;
	for (i = 0; i < 3; i++)
	{
		s.origin[i] = c->start[i];
		s.velocity[i] = c->speed[i];
	}
	for (k = c->keys; k->ticks; k++)
	{
		count = rules.tick_s < 0.0125f ? k->ticks * 3/2 : k->ticks;
		for (i = 0; i < count; i++, ticks++)
		{
			mover_input_t in;
			memset(&in, 0, sizeof(in));
			in.forward = k->forward;
			in.side = k->side;
			in.up = k->up;
			in.keys = k->keys;
			in.view[0] = k->pitch;
			in.view[1] = k->yaw + (float)i * k->turn + turned;
			in.view[2] = k->tilt;
			for (j = 0; j < 3; j++)
				in.carry[j] = k->carry[j];
			in.forbid = k->forbid;
			in.hop_wait_s = k->wait;
			in.slide_area = k->area;
			in.kind = k->kind;
			stood = s.on_floor;
			height = s.origin[2];
			rules.fly_smooth_s = k->fly == 2 ? 0.055f : 0;
			if (k->fly)
				Mover_Fly(&s, &in, &rules, &rep);
			else
				Mover_Tick(&s, &in, &rules, &world, &rep);
			turned += rep.view[1] - in.view[1];

			MT_ADD(got->hash, s.origin);
			MT_ADD(got->hash, s.velocity);
			MT_ADD(got->hash, s.grip);
			MT_ADD(got->hash, s.crouch_ms);
			MT_ADD(got->hash, s.tired_ms);
			MT_ADD(got->hash, s.climb_out_s);
			got->hash = MT_AddInt(got->hash, s.on_floor | s.low_box<<1 | s.on_ladder<<2 | (int)s.crouch<<3 | (int)s.held<<5 | s.ticks_since_landing<<8);
			got->hash = MT_AddInt(got->hash, rep.landed | rep.jumped<<1 | rep.left_floor<<2 | (!!rep.had_to_be_freed)<<3 | rep.crossed<<4 | rep.depth<<8 | rep.liquid<<10 | rep.slide_now<<16);
			got->hash = MT_AddInt(got->hash, rep.contact_count | rep.touched_count<<8 | rep.contacts_lost<<16);
			if (s.on_floor)
			{
				MT_ADD(got->hash, s.floor_normal);
				got->hash = MT_AddInt(got->hash, s.floor_ent);
			}
			if (s.on_ladder)
				MT_ADD(got->hash, s.ladder_normal);
			if (s.climb_out_s > 0)
				MT_ADD(got->hash, s.climb_out_dir);
			if (s.dropped || s.back_left || s.speed_on || s.legs_ms || s.from_jump || s.up_from_air)
			{
				MT_ADD(got->hash, s.legs_ms);
				got->hash = MT_AddInt(got->hash, (int)s.dropped | s.back_left<<16 | s.speed_on<<20 | s.from_jump<<21 | s.up_from_air<<22);
			}
			MT_ADD(got->hash, rep.view);
			x = Mover_CrouchShare(&s, &rules);			/* what the eye, the TAS help and the observers ask */
			MT_ADD(got->hash, x);
			x = Mover_NextAirGrip(&s, &rules);
			MT_ADD(got->hash, x);
			x = Mover_FallNext(s.velocity[2], &rules);
			MT_ADD(got->hash, x);
			for (j = 0; j < rep.contact_count; j++)
			{
				MT_ADD(got->hash, rep.contact[j].hit.normal);
				MT_ADD(got->hash, rep.contact[j].before);
				MT_ADD(got->hash, rep.contact[j].after);
				got->hash = MT_AddInt(got->hash, rep.contact[j].hit.ent<<2 | (int)rep.contact[j].from);
				got->count[MT_WAYOUTS] += rep.contact[j].from == MOVER_FROM_WAY_OUT;
			}
			for (j = 0; j < rep.touched_count; j++)
				got->hash = MT_AddInt(got->hash, rep.touched[j]);

			got->count[MT_FLOOR] += !!s.on_floor;
			got->count[MT_CLIMB] += !!s.on_ladder;
			got->count[MT_WET] += rep.depth >= 2;
			got->count[MT_SLIDING] += !!rep.slide_now;
			got->count[MT_LOW] += !!s.low_box;
			got->count[MT_LANDED] += !!rep.landed;
			got->count[MT_JUMPED] += !!rep.jumped;
			got->count[MT_CONTACTS] += rep.contact_count;
			got->count[MT_STEPS] += stood && s.on_floor && s.origin[2] - height > 8;
			got->count[MT_FREED] += !!rep.had_to_be_freed;
			got->count[MT_CROSSED] += rep.crossed;
			got->count[MT_DROPPED] += !!s.dropped;
			got->count[MT_REMEMBERED] += s.back_left > 0;
			got->count[MT_SPRINT] += !!s.speed_on;
			got->count[MT_LEGS] += s.legs_ms > 0;
			got->count[MT_FLYING] += !!k->fly;
			got->count[MT_AIRSTAND] += s.up_from_air && s.crouch == MOVER_CROUCH_GETTING_UP;
		}
	}
	for (i = 0; i < 3; i++)
		got->end[i] = s.origin[i];
	return ticks;
}

/* ------------------------------------------------------------------------------------------------- hanging, Patch 3064 */

/* Far from the middle of a map a step can round to a gap of exactly 0. Then there is room, but every way begins inside: MT_Sweep
 * does the same, and this answers as the map does. */
static int MT_FitsTouching (void *ctx, const vec3_t at, const mover_box_t *box)
{
	mover_box_t less = *box;
	int i;

	for (i = 0; i < 3; i++)
	{
		less.mins[i] += 1/128.0f;
		less.maxs[i] -= 1/128.0f;
	}
	return MT_Fits(ctx, at, &less);
}

/* The answer for a map whose every wall and floor is a prop made of triangles: there seems to be room everywhere. */
static int MT_FitsBlind (void *ctx, const vec3_t at, const mover_box_t *box)
{
	(void)ctx; (void)at; (void)box;
	return 1;
}

/* Counts how often the way out of a hanging is asked for. */
static int mt_waysout;
static void MT_SweepCounted (void *ctx, const vec3_t from, const vec3_t to, const mover_box_t *box, int why, mover_hit_t *out)
{
	mt_waysout += why == MOVER_WHY_WAY_OUT;
	MT_Sweep(ctx, from, to, box, why, out);
}

/* A place where a player gets nowhere. 0: every way begins inside, from every place. 1: only from that place, and not the way up. */
static int mt_openway;
static const float mt_closedplace[3] = {600, 0, MT_GAP};
static void MT_SweepClosed (void *ctx, const vec3_t from, const vec3_t to, const mover_box_t *box, int why, mover_hit_t *out)
{
	(void)ctx; (void)box; (void)why;
	MT_Nothing(to, out);
	if (mt_openway && (memcmp(from, mt_closedplace, sizeof(mt_closedplace)) || to[2] > from[2]))
		return;
	MT_Nothing(from, out);
	out->share = 0;
	out->ent = 0;
	out->contents = MT_SOLID;
	out->began_inside = 1;
}
static int MT_ThroughClosed (void *ctx, mover_body_t *body, const vec3_t to, mover_hit_t *out)
{
	MT_SweepClosed(ctx, body->origin, to, &body->box, MOVER_WHY_MOVE, out);
	return 0;
}

/* Walks for some ticks from a place where he stands still. Returns how often he was freed, and what the first tick did. */
static int MT_Walk (int play, const mover_world_t *w, const float *place, const float *shift, float forward, float yaw, int count, mover_state_t *first, mover_state_t *last)
{
	mover_rules_t rules;
	mover_report_t rep;
	mover_input_t in;
	int i, freed = 0;

	MT_Rules(&rules, play);
	memset(last, 0, sizeof(*last));
	last->floor_ent = MOVER_NO_ENT;
	last->floor_normal[2] = 1;
	last->grip = 1;
	for (i = 0; i < 3; i++)
		last->origin[i] = place[i] + shift[i];
	memset(&in, 0, sizeof(in));
	in.forward = forward;
	in.view[1] = yaw;
	for (i = 0; i < count; i++)
	{
		Mover_Tick(last, &in, &rules, w, &rep);
		freed += !!rep.had_to_be_freed;
		if (!i)
			*first = *last;
	}
	return freed;
}

static int MT_Hanging (void)
{
	static const mover_world_t exact = {NULL, MT_Sweep, MT_Through, MT_Contents, MT_Fits};
	static const mover_world_t touching = {NULL, MT_Sweep, MT_Through, MT_Contents, MT_FitsTouching};
	static const mover_world_t closed = {NULL, MT_SweepClosed, MT_ThroughClosed, MT_Contents, MT_FitsTouching};
	static const struct {const char *name; float place[3], shift[3], forward, yaw;} hang[] =
	{
		{"at a wall, walks along it", {1184, 300, MT_GAP}, {-MT_GAP, 0, 0}, 450, 90},
		{"at a wall, walks away", {1184, 300, MT_GAP}, {-MT_GAP, 0, 0}, 450, 180},
		{"at a wall, no key", {1184, 300, MT_GAP}, {-MT_GAP, 0, 0}, 0, 0},
		{"in a corner", {1184, 44, MT_GAP}, {-MT_GAP, -MT_GAP, 0}, 450, 180},
	};
	static const mover_world_t counted = {NULL, MT_SweepCounted, MT_Through, MT_Contents, MT_FitsBlind};
	static const float deep[][3] = {{1600, 0, -30}, {1000, 100, -63}};
	static const float none[3] = {0, 0, 0}, gaps[] = {1/1024.0f, 1/128.0f, 1/64.0f, 1/32.0f, 0.5f};
	mover_state_t a, b, enda, endb;
	int i, k, play, freed, fails = 0, ok;

	for (i = 0; i < (int)(sizeof(hang)/sizeof(hang[0])); i++)
	{	/* the first tick is the one he would have made with the usual gap, and he never hangs again */
		for (play = MT_SURF, ok = 1, freed = 0; play <= MT_HL2PRE; play++)
		{
			const int once = MT_Walk(play, &touching, hang[i].place, none, hang[i].forward, hang[i].yaw, 30, &a, &enda);
			const int never = MT_Walk(play, &touching, hang[i].place, hang[i].shift, hang[i].forward, hang[i].yaw, 30, &b, &endb);
			const float x = enda.origin[0] - hang[i].place[0], y = enda.origin[1] - hang[i].place[1];
			ok &= once == 1 && !never && !memcmp(a.origin, b.origin, sizeof(a.origin)) && !memcmp(a.velocity, b.velocity, sizeof(a.velocity)) &&
				a.on_floor && b.on_floor && !memcmp(enda.origin, endb.origin, sizeof(enda.origin)) && (!hang[i].forward || x*x + y*y > 30*30);
			freed += once;
		}
		Con_Printf(ok ? "  ^2ok^7   P3064 hangs %s: freed once in each kind of play\n" : "  ^1FAIL^7 P3064 hangs %s: freed %i times in %i kinds of play, or goes on wrongly\n", hang[i].name, freed, MT_HL2PRE + 1);
		fails += !ok;
	}
	for (play = MT_SURF, ok = 1; play <= MT_HL2PRE; play++)
		for (i = 0; i < (int)(sizeof(gaps)/sizeof(gaps[0])); i++)
			for (k = 0; k < 8; k++)
			{	/* who has a gap is left alone, whatever he pushes against */
				const float place[3] = {1184 - gaps[i], 44 - gaps[i], MT_GAP};
				ok &= !MT_Walk(play, &touching, place, none, 450, k*45.0f, 30, &a, &enda);
				ok &= !MT_Walk(play, &exact, place, none, 450, k*45.0f, 30, &b, &endb);
				ok &= !memcmp(enda.origin, endb.origin, sizeof(enda.origin)) && !memcmp(enda.velocity, endb.velocity, sizeof(enda.velocity));
			}
	Con_Printf(ok ? "  ^2ok^7   P3064 pushes against a wall and a corner: left alone\n" : "  ^1FAIL^7 P3064 pushes against a wall and a corner: not left alone\n");
	fails += !ok;
	for (mt_openway = 0; mt_openway < 2; mt_openway++)
	{	/* no better place near, or a way is open after all. Without the help at a seam, which would move him by itself */
		ok = !MT_Walk(MT_BARE, &closed, mt_closedplace, none, 450, 0, 5, &a, &enda) && !memcmp(enda.origin, mt_closedplace, sizeof(mt_closedplace));
		Con_Printf(ok ? "  ^2ok^7   P3064 %s: stays\n" : "  ^1FAIL^7 P3064 %s: was moved\n", mt_openway ? "a way is open" : "no better place near");
		fails += !ok;
	}
	for (i = 0, ok = 1, freed = 0; i < (int)(sizeof(deep)/sizeof(deep[0])); i++)
	{	/* deep inside a prop nobody is near a way out: one question in each tick, not all 26 places */
		mt_waysout = 0;
		ok &= !MT_Walk(MT_BARE, &counted, deep[i], none, 450, 0, 10, &a, &enda) && mt_waysout <= 10 && !memcmp(enda.origin, deep[i], sizeof(deep[i]));
		freed += mt_waysout;
	}
	Con_Printf(ok ? "  ^2ok^7   P3064 deep inside a prop: %i questions in 20 ticks\n" : "  ^1FAIL^7 P3064 deep inside a prop: %i questions in 20 ticks, or was moved\n", freed);
	fails += !ok;
	return fails;
}

/* ------------------------------------------------------------------------------------- letting go of duck, Patch 3065 */

typedef struct
{
	const char	*name;
	float		place[3], velocity[3];
	int			low, jump;		/* starts in the low box; presses jump in the first tick */
	int			ends;			/* 1 on the floor in the tall box, 2 still low, 3 no matter */
} mtletgo_t;

/* Holds duck for some ticks and lets go. Returns in how many ticks he was inside something after it, though free before it. */
static int MT_LetGo (int play, const mover_world_t *w, int sees, const mtletgo_t *c, int hold, mover_state_t *s, unsigned long long *hash)
{
	mover_rules_t rules;
	mover_report_t rep;
	mover_input_t in;
	mover_box_t box;
	mover_hit_t hit;
	int i, inside = 0, was = 0;

	MT_Rules(&rules, play);
	rules.crouch_sees_props = sees;
	memset(s, 0, sizeof(*s));
	s->floor_ent = MOVER_NO_ENT;
	s->floor_normal[2] = 1;
	s->grip = 1;
	s->low_box = c->low;
	s->crouch = c->low ? MOVER_CROUCH_DOWN : MOVER_CROUCH_STANDING;
	for (i = 0; i < 3; i++)
	{
		s->origin[i] = c->place[i];
		s->velocity[i] = c->velocity[i];
	}
	*hash = 14695981039346656037ull;
	for (i = 0; i < 200; i++)
	{
		memset(&in, 0, sizeof(in));
		in.keys = (i < hold ? CROUCH : 0) | (c->jump && !i ? JUMP : 0);
		Mover_Tick(s, &in, &rules, w, &rep);
		*hash = MT_Hash(*hash, s->origin, sizeof(s->origin));
		*hash = MT_Hash(*hash, s->velocity, sizeof(s->velocity));
		*hash = MT_AddInt(*hash, s->low_box);
		Mover_Box(s, &rules, &box);
		MT_Sweep(NULL, s->origin, s->origin, &box, MOVER_WHY_ROOM, &hit);
		if (hit.began_inside && !was)
			inside++;
		was = hit.began_inside;
	}
	return inside;
}

static int MT_Crouching (void)
{
	static const mover_world_t blocks = {NULL, MT_Sweep, MT_Through, MT_Contents, MT_Fits};
	static const mover_world_t triangles = {NULL, MT_Sweep, MT_Through, MT_Contents, MT_FitsBlind};
	static const mtletgo_t letgo[] =
	{
		{"jumps out of a duck", {100, 0, MT_GAP}, {0, 0, 0}, 1, 1, 1},
		{"falls ducked", {100, 0, 40}, {0, 0, 0}, 1, 0, 1},
		{"flies ducked over a floor", {-300, 0, 12}, {200, 0, -40}, 1, 0, 1},
		{"stands ducked under a ceiling", {500, 350, MT_GAP}, {0, 0, 0}, 1, 0, 2},
	};
	static const mtletgo_t inside = {"is inside already", {100, 0, -4}, {0, 0, 0}, 1, 0, 3};
	mover_state_t a, b, c, d;
	unsigned long long ha, hb, hc, hd;
	int i, hold, play, fails = 0, ok, old, bad, plays;

	for (i = 0; i < (int)(sizeof(letgo)/sizeof(letgo[0])); i++)
	{
		for (play = MT_SURF, ok = 1, old = bad = plays = 0; play <= MT_HL2PRE; play++)
			for (hold = 0; hold < 40; hold++, plays++)
			{
				bad += !!MT_LetGo(play, &triangles, 1, &letgo[i], hold, &a, &ha);
				MT_LetGo(play, &blocks, 1, &letgo[i], hold, &b, &hb);
				MT_LetGo(play, &blocks, 0, &letgo[i], hold, &c, &hc);
				old += !!MT_LetGo(play, &triangles, 0, &letgo[i], hold, &d, &hd);
				ok &= ha == hb && hb == hc;		/* as over blocks, and there nothing has changed */
				ok &= letgo[i].ends == 1 ? a.on_floor && !a.low_box && a.origin[2] >= 0 : a.low_box;
			}
		ok &= !bad && old;
		Con_Printf(ok ? "  ^2ok^7   P3065 %s and lets go: never inside a prop in %i plays, %i without the rule\n" :
			"  ^1FAIL^7 P3065 %s and lets go: of %i plays %i without the rule and %i with it end inside a prop, or not as over blocks\n", letgo[i].name, plays, old, bad);
		fails += !ok;
	}
	for (play = MT_SURF, ok = 1; play <= MT_HL2PRE; play++)
		for (hold = 0; hold < 40; hold++)
		{
			MT_LetGo(play, &triangles, 1, &inside, hold, &a, &ha);
			MT_LetGo(play, &triangles, 0, &inside, hold, &b, &hb);
			ok &= ha == hb;
		}
	Con_Printf(ok ? "  ^2ok^7   P3065 %s: as before\n" : "  ^1FAIL^7 P3065 %s: not as before\n", inside.name);
	return fails + !ok;
}

/* The floor ends at x=2048. At 3000 u/s the feet move 45 units per tick. On the first tick the down
 * probe reaches the floor; on the second the box clips its top and leaves. The trial should lose vertical
 * speed to the real collision, but not horizontal speed to ground friction. Keep the two looks connected. */
static int MT_Lip (void)
{
	static const mover_world_t world = {NULL, MT_Sweep, MT_Through, MT_Contents, MT_Fits};
	mover_rules_t rules;
	mover_input_t in;
	mover_state_t s;
	mover_report_t rep;
	int i, ok = 1;

	MT_Rules(&rules, MT_SURF);
	for (i = 0; i < 7; i++)
	{
		rules.check_lip = i != 0;
		memset(&in, 0, sizeof(in));
		in.kind = MOVER_KIND_WALKING;
		if (i == 2)
			in.keys = MOVER_KEY_JUMP;
		if (i == 4)
			in.carry[0] = 20;
		memset(&s, 0, sizeof(s));
		s.floor_ent = MOVER_NO_ENT;
		s.floor_normal[2] = s.grip = 1;
		s.origin[0] = i == 3 ? 1900 : 1990;
		s.origin[2] = 2.15f;
		s.velocity[0] = 3000;
		s.velocity[2] = -90;
		/* Same end point: a late hit leaves less than one tick of support, an early one more. */
		if (i >= 5)
		{
			s.origin[2] = i == 5 ? 6 : 3;
			s.velocity[2] = -490;
		}
		Mover_Tick(&s, &in, &rules, &world, &rep);
		if (i == 1 || i == 5)
			ok &= !s.on_floor && !rep.landed && (i == 1 ? s.velocity[2] < -90 : s.velocity[2] == -6);
		else
			ok &= s.on_floor && rep.landed;
		Mover_Tick(&s, &in, &rules, &world, &rep);
		if (i == 0 || i == 6)
			ok &= s.velocity[0] < 2900;
		if (i == 1 || i == 5)
			ok &= !s.on_floor && !rep.landed && s.velocity[0] == 3000 && s.velocity[2] == -6;
		if (i == 2)
			ok &= rep.jumped && s.velocity[2] > 0;
	}
	Con_Printf(ok ? "  ^2ok^7   Surf trial: skimming a lip and taking off\n" :
		"  ^1FAIL^7 Surf trial: skimming a lip and taking off\n");
	return !ok;
}

/* On stairs, with a jump delay, when braking back onto the ledge or entering the pool, the trial must
 * give the same answer as the ordinary mover. For a jump check both the landing and the next command. */
static int MT_LipControls (void)
{
	static const mover_world_t world = {NULL, MT_Sweep, MT_Through, MT_Contents, MT_Fits};
	static const struct {
		const char *name;
		vec3_t origin, velocity;
		int brake, jump, wait;
	} cases[] = {
		{"descending stairs", {410, -350, 50.15f}, {-3000, 0, -90}},
		{"jump delay", {1990, 0, 2.15f}, {3000, 0, -90}, 0, 1, 1},
		{"braking at the edge", {2062, 0, 0.71f}, {300, 0, -102}, 1},
		{"entering water", {-605, 4240, -237.85f}, {1000, 3000, -90}},
		{NULL}
	};
	mover_state_t s[2];
	mover_input_t in;
	mover_rules_t rules;
	mover_report_t rep[2];
	int i, j, tick, ok, failed = 0;

	for (i = 0; cases[i].name; i++)
	{
		MT_Rules(&rules, MT_SURF);
		memset(&in, 0, sizeof(in));
		in.kind = MOVER_KIND_WALKING;
		in.forward = cases[i].brake ? -260 : 0;
		in.hop_wait_s = cases[i].wait ? rules.tick_s : 0;
		memset(s, 0, sizeof(s));
		s[0].floor_ent = MOVER_NO_ENT;
		s[0].floor_normal[2] = s[0].grip = 1;
		memcpy(s[0].origin, cases[i].origin, sizeof(vec3_t));
		memcpy(s[0].velocity, cases[i].velocity, sizeof(vec3_t));
		s[1] = s[0];
		ok = 1;
		for (tick = 0; tick < 2; tick++)
		{
			in.keys = tick && cases[i].jump ? MOVER_KEY_JUMP : 0;
			for (j = 0; j < 2; j++)
			{
				rules.check_lip = j;
				Mover_Tick(&s[j], &in, &rules, &world, &rep[j]);
			}
			ok &= rep[0].landed == rep[1].landed && rep[0].jumped == rep[1].jumped && s[0].on_floor == s[1].on_floor
				&& !memcmp(s[0].velocity, s[1].velocity, sizeof(vec3_t)) && !memcmp(s[0].origin, s[1].origin, sizeof(vec3_t));
			if (!tick) ok &= rep[0].landed;
			if (tick && cases[i].jump) ok &= rep[0].jumped;
		}
		Con_Printf("  %s   Surf trial: %s\n", ok ? "^2ok^7" : "^1FAIL^7", cases[i].name);
		failed += !ok;
	}
	return failed;
}

/* Returns the number of failed checks. record: print the results as they are now, in the form of the table. */
int PMMover_SelfTest (int record)
{
	static const char *const what[MT_COUNTS] = {"floor", "ladder", "deep water", "slide", "low box", "landing", "jump", "contact", "step up", "way out", "freed", "door", "key taken away", "back key remembered", "sprint", "legs up", "standing up in the air", "free flight"};
	int i, k, fails = 0;

	for (i = 0; i < (int)(sizeof(mt_case)/sizeof(mt_case[0])); i++)
	{
		const mtcase_t *c = &mt_case[i];
		const mtresult_t *want;
		mtresult_t got;
		const int ticks = MT_Run(c, &got);
		if (record)
		{
			Con_Printf("RESULT %s: 0x%016llx %.9g %.9g %.9g", c->name, got.hash, got.end[0], got.end[1], got.end[2]);
			for (k = 0; k < MT_COUNTS; k++)
				Con_Printf(" %i", got.count[k]);
			Con_Printf("\n");
		}
		for (k = 0; k < MT_COUNTS; k++)
			if ((c->needs & N(k)) && !got.count[k])
			{
				Con_Printf("  ^1FAIL^7 P3042 new movement, %s: no %s in it\n", c->name, what[k]);
				fails++;
			}
		if (record)
			continue;
		if (i >= (int)(sizeof(mt_want)/sizeof(mt_want[0])))
		{
			Con_Printf("  ^1FAIL^7 P3042 new movement, %s: no recorded result\n", c->name);
			fails++;
			continue;
		}
		want = &mt_want[i];
		if (got.hash == want->hash)
			Con_Printf("  ^2ok^7   P3042 new movement, %s, %i ticks\n", c->name, ticks);
		else
		{
			Con_Printf("  ^1FAIL^7 P3042 new movement, %s, %i ticks: %016llx (expected %016llx), ends %.4f %.4f %.4f (expected %.4f %.4f %.4f)", c->name, ticks, got.hash, want->hash,
				got.end[0], got.end[1], got.end[2], want->end[0], want->end[1], want->end[2]);
			for (k = 0; k < MT_COUNTS; k++)
				if (got.count[k] != want->count[k])
					Con_Printf(", %s %i (%i)", what[k], got.count[k], want->count[k]);
			Con_Printf("\n");
			fails++;
		}
	}
	return fails + (record ? 0 : MT_Hanging() + MT_Crouching() + MT_Lip() + MT_LipControls());
}

#ifdef MOVER_STANDALONE
int main (int argc, char **argv)
{
	(void)argv;
	return PMMover_SelfTest(argc > 1) != 0;
}
#endif
