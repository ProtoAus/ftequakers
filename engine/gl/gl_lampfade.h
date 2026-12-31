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

/*
How bright a map's lamp is at a distance.

A map maker gives a lamp a half distance and a zero distance. From them we
make three numbers c, l, q, and the lamp is then drawn at the distance d with
the brightness 1 / P(d), where P(d) = c + l*d + q*d*d.

P is first the parabola with P(0) = 1, P(half) = M and P(zero) = 256. The
middle value M is 2 if the lamp then does not get brighter as one walks away
from it, that is, if P does not fall at d = 1. If it does fall there, M is
moved in twentieths from 2 towards the value of the straight line through
(0, 1) and (zero, 256), and the first M with which P no longer falls at d = 1
is taken. The last step is the straight line itself, which always rises.
At the end P is scaled so that it is exactly 2 at the half distance.

The answer 0 0 0 means "no usable curve"; the caller then uses its plain fade.
*/

#ifndef GL_LAMPFADE_H
#define GL_LAMPFADE_H

#include <math.h>

/*
True for a number that is finite and stays finite as a float. The limit is
just below the largest float. A NaN fails the comparison, so it gives false.
*/
static int LampFade_Fits (double x)
{
	return fabs(x) <= 3.4e38;
}

/*
Rounds to float. The volatile makes sure that the rounding really happens,
also on machines that calculate with more digits than were asked for.
*/
static float LampFade_Round (double x)
{
	volatile float rounded;

	rounded = (float)x;
	return rounded;
}

/*
True if c + l*d + q*d*d is above 0 for every d from 0 to radius. The lowest
point is one of the two ends, or the turning point d = -l / (2*q) if the curve
bends up and the turning point lies between the ends.
*/
static int LampFade_AboveZero (double c, double l, double q, double radius)
{
	if (!(c > 0.0))
		return 0;
	if (!(c + radius * (l + q * radius) > 0.0))
		return 0;
	if (q > 0.0 && l < 0.0 && -l < 2.0 * q * radius)
		return c - l * l / (4.0 * q) > 0.0;
	return 1;
}

static void LampFade_Curve (float half_distance, float zero_distance, float radius, float curve[3])
{
	double	h = half_distance;
	double	z = zero_distance;
	double	r = radius;
	double	below, bent_l, bent_q, line_l;
	double	share, try_l, try_q;
	double	c, l, q, scale;
	float	out_c, out_l, out_q;
	int		m;

	curve[0] = 0.0f;
	curve[1] = 0.0f;
	curve[2] = 0.0f;

	if (!LampFade_Fits(h) || !LampFade_Fits(z) || !LampFade_Fits(r))
		return;
	if (h <= 0.0 || r < 0.0)
		return;

	if (z < h)
		z = 2.0 * h;
	if (z == h)
		return;

	/*
	The parabola through (0, 1), (h, 2) and (z, 256), which is M = 2:
	the two equations
		l*h + q*h*h = 1
		l*z + q*z*z = 255
	solved for l and q.
	*/
	below = h * z * (z - h);
	bent_l = (z * z - 255.0 * h * h) / below;
	bent_q = (255.0 * h - z) / below;

	/* the straight line through (0, 1) and (z, 256) */
	line_l = 255.0 / z;

	if (!LampFade_Fits(bent_l) || !LampFade_Fits(bent_q) || !LampFade_Fits(line_l))
		return;

	/*
	Moving M by m twentieths from the parabola's value to the line's value
	mixes the two curves in the same proportion, because all of them agree
	at 0 and at z. Take the first mix whose slope at d = 1, l + 2*q, is not
	negative. If none of 0 to 19 will do, it stays with m = 20, the line.
	*/
	c = 1.0;
	l = line_l;
	q = 0.0;
	for (m = 0; m < 20; m++)
	{
		share = (20 - m) / 20.0;
		try_l = share * bent_l + (1.0 - share) * line_l;
		try_q = share * bent_q;
		if (try_l + 2.0 * try_q >= 0.0)
		{
			l = try_l;
			q = try_q;
			break;
		}
	}

	if (!LampFade_AboveZero(c, l, q, r))
		return;

	/* scale last: exactly 2 at the half distance */
	scale = 2.0 / (c + h * (l + q * h));
	c *= scale;
	l *= scale;
	q *= scale;
	if (!LampFade_Fits(c) || !LampFade_Fits(l) || !LampFade_Fits(q))
		return;

	/* rounding can push a very low curve down to 0, so look at the floats too */
	out_c = LampFade_Round(c);
	out_l = LampFade_Round(l);
	out_q = LampFade_Round(q);
	if (!LampFade_AboveZero(out_c, out_l, out_q, r))
		return;

	curve[0] = out_c;
	curve[1] = out_l;
	curve[2] = out_q;
}

#endif /* GL_LAMPFADE_H */
