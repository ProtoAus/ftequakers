/*
Copyright (C) 2026 World of Surf contributors

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.
*/

/* Makes the quads of one small flat picture (grass, flowers, pebbles) of a map. */

#ifndef MOD_VBSP_GRASS_H
#define MOD_VBSP_GRASS_H

#include <math.h>

typedef struct
{
	float position[3];
	float aside[2];		/* to the viewer's left, up; 0 0 unless it turns to the viewer */
	float texture[2];
} grass_corner_t;

typedef struct
{
	int kind;		/* 1 one picture, 2 a cross, 3 a triangle */
	int turn;		/* kind 1 only: 0 stands still, 1 or 2 turns to the viewer */
	int plain;		/* 1 when the map set nothing special for it */
	const float *place, *forward, *right, *up;
	float left, top, rightside, bottom;	/* edges of the picture, seen from place */
	float u_left, v_top, u_right, v_bottom;	/* texture places of these edges */
	float lean, spread;	/* kind 3 only: degrees, share of the width */
} grass_t;

/*
Makes one quad that stands still. It goes from x_a to x_b along side, and from
the top to the bottom of the picture along rise, both measured from middle.
u_a and u_b are the texture places at x_a and x_b.
The sums are done in double, so that only the result is rounded to float.
*/
static void Grass_StillQuad(const grass_t *g, const float *middle, const float *side, const float *rise,
	double x_a, double x_b, float u_a, float u_b, grass_corner_t *quad)
{
	int n, i;

	/* round the edge: a top, b top, b bottom, a bottom */
	for (n = 0; n < 4; n++)
	{
		const int at_b = (n == 1 || n == 2);
		const int at_top = (n < 2);
		const double x = at_b ? x_b : x_a;
		const double y = at_top ? g->top : g->bottom;

		for (i = 0; i < 3; i++)
			quad[n].position[i] = (float)(middle[i] + x * side[i] + y * rise[i]);
		quad[n].aside[0] = 0.0f;
		quad[n].aside[1] = 0.0f;
		quad[n].texture[0] = at_b ? u_b : u_a;
		quad[n].texture[1] = at_top ? g->v_top : g->v_bottom;
	}
}

/*
Makes the quad of a picture that turns to the viewer. All corners are at the
point it turns about, aside says where they go once the viewer is known.
*/
static void Grass_TurningQuad(const grass_t *g, grass_corner_t *quad)
{
	float centre = 0.0f;
	int n;

	/* this sort turns about the middle of its width, so that it does not swing round */
	if (g->turn == 2 && g->plain)
		centre = (g->left + g->rightside) * 0.5f;

	/* round the edge: left top, right top, right bottom, left bottom */
	for (n = 0; n < 4; n++)
	{
		const int at_right = (n == 1 || n == 2);
		const int at_top = (n < 2);

		/* the shift is along x of the map, whichever way the thing is turned */
		quad[n].position[0] = g->place[0] - centre;
		quad[n].position[1] = g->place[1];
		quad[n].position[2] = g->place[2];
		/* counted to the left, so the sign of the sideways edge is swapped */
		quad[n].aside[0] = centre - (at_right ? g->rightside : g->left);
		quad[n].aside[1] = at_top ? g->top : g->bottom;
		quad[n].texture[0] = at_right ? g->u_right : g->u_left;
		quad[n].texture[1] = at_top ? g->v_top : g->v_bottom;
	}
}

/*
Makes the 4 half pictures of a cross, each from the middle line outwards.
The middle line goes through place, also when the picture is not in the middle.
*/
static void Grass_Cross(const grass_t *g, grass_corner_t quads[4][4])
{
	const double half = ((double)g->rightside - g->left) * 0.5;
	const float u_middle = (g->u_left + g->u_right) * 0.5f;

	/* along forward: the left half of the picture is on the forward side */
	Grass_StillQuad(g, g->place, g->forward, g->up, half, 0.0, g->u_left, u_middle, quads[0]);
	Grass_StillQuad(g, g->place, g->forward, g->up, 0.0, -half, u_middle, g->u_right, quads[1]);

	/* along right: the left half of the picture is on the left */
	Grass_StillQuad(g, g->place, g->right, g->up, -half, 0.0, g->u_left, u_middle, quads[2]);
	Grass_StillQuad(g, g->place, g->right, g->up, 0.0, half, u_middle, g->u_right, quads[3]);
}

/*
Makes the 3 pictures of a triangle. Each leans outwards about the sideways line
through place and is then pushed out the way its face looks after leaning.
*/
static void Grass_Triangle(const grass_t *g, grass_corner_t quads[4][4])
{
	const double sin_120 = 0.86602540378443864676;
	const double angle = g->lean * (3.14159265358979323846 / 180.0);
	const double lean_sin = sin(angle);
	const double lean_cos = cos(angle);
	const double push = g->spread * ((double)g->rightside - g->left);
	int n, i;

	for (n = 0; n < 3; n++)
	{
		/* turned about up by 0, 120 and 240 degrees */
		const double turn_cos = (n == 0) ? 1.0 : -0.5;
		const double turn_sin = (n == 0) ? 0.0 : (n == 1) ? sin_120 : -sin_120;
		float middle[3], side[3], rise[3];

		for (i = 0; i < 3; i++)
		{
			/* level direction away from place for this picture */
			const double outwards = turn_cos * g->forward[i] + turn_sin * g->right[i];

			side[i] = (float)(turn_cos * g->right[i] - turn_sin * g->forward[i]);
			/* the top moves outwards, the face looks down by the same angle */
			rise[i] = (float)(lean_cos * g->up[i] + lean_sin * outwards);
			middle[i] = (float)(g->place[i] + push * (lean_cos * outwards - lean_sin * g->up[i]));
		}

		Grass_StillQuad(g, middle, side, rise, g->left, g->rightside, g->u_left, g->u_right, quads[n]);
	}
}

/* Fills in the quads of one thing and returns how many there are, 0 for an unknown kind. */
static int Grass_Quads(const grass_t *g, grass_corner_t quads[4][4])
{
	switch (g->kind)
	{
	case 1:
		if (g->turn)
			Grass_TurningQuad(g, quads[0]);
		else
			Grass_StillQuad(g, g->place, g->right, g->up, g->left, g->rightside, g->u_left, g->u_right, quads[0]);
		return 1;
	case 2:
		Grass_Cross(g, quads);
		return 4;
	case 3:
		Grass_Triangle(g, quads);
		return 3;
	default:
		return 0;
	}
}

#endif
