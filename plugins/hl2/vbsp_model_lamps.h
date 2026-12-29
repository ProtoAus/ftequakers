/*
vbsp_model_lamps.h

How much light of the lamps of a map arrives at one point of a model, and the stored ambient light at that point.
This file is only the arithmetic: which lamps are asked and what stands in the way is up to the caller.
Which of the offered lamps are kept for the shader is chosen here, by ModelLamp_Offer.

Written from a description (clean room, 29 Dec 2026).

This program is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2 of the License, or (at your option) any later version.
This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty
of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

Units: distances in map units, colours in linear light with 1.0 = full white at exposure 1.
*/

#ifndef VBSP_MODEL_LAMPS_H
#define VBSP_MODEL_LAMPS_H

#include <math.h>

/* A file that includes this header may need only some of the functions, that should not cost it a warning. */
#ifdef __GNUC__
#define MODELLAMP_FUNC static __attribute__((unused))
#else
#define MODELLAMP_FUNC static
#endif

/* A little below the largest float, so that a value kept with more precision is still finite after it is rounded to a float. */
#define MODELLAMP_LARGEST 3.0e38f

/* Square of the smallest distance to a lamp that is divided by. Below it the direction is noise and the light has no bound. */
#define MODELLAMP_NEAREST_SQUARED 1.0e-12f

/* A thousandth of a unit, squared. Coordinates of a large map are not more exact than that, so nearer means "on the sample". */
#define MODELAMBIENT_NEAREST_SQUARED 1.0e-6f

/* Far outside of any map, squared. Distances stop here so that the weights never become zero and their sum can be divided by. */
#define MODELAMBIENT_FARTHEST_SQUARED 1.0e20f

/* How many lamps the shader can take for one model. The light of all others has to go into the six sides. */
#define MODELLAMP_PLACES 4

enum modellampkind
{
	MODELLAMP_SURFACE = 0,	/* a glowing texture */
	MODELLAMP_POINT = 1,
	MODELLAMP_CONE = 2,
	MODELLAMP_SUN = 3
};

/* The shader knows fewer kinds than the map, because a surface lamp can be written as a cone. */
enum modellampshaderkind
{
	MODELLAMP_SHADER_POINT = 0,
	MODELLAMP_SHADER_CONE = 1,
	MODELLAMP_SHADER_SUN = 2
};

struct modellamp
{
	float position[3];
	float colour[3];
	float facing[3];	/* unit vector, the way the lamp shines; means nothing for a point lamp */
	int kind;		/* enum modellampkind */
	float cone_inner;	/* cosine of the angle from the axis to the edge of the full light */
	float cone_outer;	/* cosine of the angle from the axis to the edge of the dark */
	float cone_power;
	float reach;		/* 0 = no limit */
	float falloff_const;
	float falloff_linear;
	float falloff_square;
	int lightbits;		/* for the caller, not read in this file */
};

struct modelambient
{
	float sides[6][3];	/* light that comes from +x, -x, +y, -y, +z, -z */
	unsigned char place[3];	/* place in the box of the leaf, 0 = lower bound, 255 = upper bound */
};

struct modellamppick
{
	const struct modellamp *lamp;	/* not a copy, the lamp has to live as long as the choice */
	float todir[3];		/* unit vector from the point to the lamp */
	float share;		/* what ModelLamp_Share said */
	float strength;		/* the strongest colour channel times the share, only for sorting */
};

/* The caller sets it to zeros before the first offer. */
struct modellampchoice
{
	int count;		/* how many places are taken, always the first ones */
	struct modellamppick place[MODELLAMP_PLACES];	/* the strongest first */
};


/*
The comparisons in this file are written so that not-a-number, for which every comparison is false, ends on the safe side.
That is why some of them look turned around. A compiler that is told to ignore such numbers (-ffast-math) takes this away.
*/
MODELLAMP_FUNC int ModelLamp_Finite (float value)
{
	return fabsf(value) <= MODELLAMP_LARGEST;
}

/* A lamp that should shine one way but has no way to shine is broken, whatever its other numbers say. */
MODELLAMP_FUNC int ModelLamp_DirectionUsable (const float direction[3])
{
	float squared;

	squared = direction[0] * direction[0] + direction[1] * direction[1] + direction[2] * direction[2];
	return squared > 0.0f && ModelLamp_Finite(squared);
}

/* The part of the light that is left at an angle from the axis of the lamp, 0 to 1. */
MODELLAMP_FUNC float ModelLamp_ConeFactor (const float facing[3], const float todir[3], float inner, float outer, float power)
{
	float a, x;

	if (!ModelLamp_DirectionUsable(facing))
	{
		return 0.0f;
	}
	if (!ModelLamp_Finite(inner) || !ModelLamp_Finite(outer) || !ModelLamp_Finite(power))
	{
		return 0.0f;
	}

	/* todir goes to the lamp, the light goes the other way */
	a = -(todir[0] * facing[0] + todir[1] * facing[1] + todir[2] * facing[2]);
	if (!(a > outer))
	{
		return 0.0f;
	}

	/* Without a width between the two edges there is nothing to scale by, the bare difference is then the measured behaviour. */
	x = a - outer;
	if (inner > outer)
	{
		x /= inner - outer;
	}
	if (x > 1.0f)
	{
		x = 1.0f;
	}

	/* A power of 0 acts like 1. Both skip powf, so that the common case is exact with every math library. */
	if (power != 0.0f && power != 1.0f)
	{
		x = powf(x, power);
		/* a negative power would make the edge brighter than the middle */
		if (x > 1.0f)
		{
			x = 1.0f;
		}
	}
	return x;
}

/* The number the light is divided by. Negative numbers occur in maps and are used as they are, the caller checks the sum. */
MODELLAMP_FUNC float ModelLamp_FalloffSum (const struct modellamp *lamp, float dist, float distsquared)
{
	return lamp->falloff_const + lamp->falloff_linear * dist + lamp->falloff_square * distsquared;
}

/*
How much of the colour of the lamp arrives at the point when nothing is in the way. 0 means "leave this lamp out".
The facing of the lit surface is not part of it, because one answer serves the whole model.
todir becomes the unit vector from the point to the lamp, or 0 0 0 if there is no such direction.
*/
MODELLAMP_FUNC float ModelLamp_Share (const struct modellamp *lamp, const float point[3], float todir[3])
{
	float delta[3];
	float distsquared, dist, sum, factor, share;
	int i;

	for (i = 0; i < 3; i++)
	{
		todir[i] = 0.0f;
	}

	/* The sun has no place, so neither distance nor reach means anything for it. */
	if (lamp->kind == MODELLAMP_SUN)
	{
		if (!ModelLamp_DirectionUsable(lamp->facing))
		{
			return 0.0f;
		}
		for (i = 0; i < 3; i++)
		{
			todir[i] = -lamp->facing[i];
		}
		return 1.0f;
	}

	for (i = 0; i < 3; i++)
	{
		delta[i] = lamp->position[i] - point[i];
	}
	distsquared = delta[0] * delta[0] + delta[1] * delta[1] + delta[2] * delta[2];
	if (!(distsquared > MODELLAMP_NEAREST_SQUARED) || !ModelLamp_Finite(distsquared))
	{
		return 0.0f;
	}
	dist = sqrtf(distsquared);

	/* Set before the other checks: the caller may want the direction of a lamp that gives nothing. */
	for (i = 0; i < 3; i++)
	{
		todir[i] = delta[i] / dist;
	}

	/* The end is sharp on purpose, the lamp has its full strength right up to it. */
	if (!(lamp->reach <= 0.0f) && !(dist <= lamp->reach))
	{
		return 0.0f;
	}

	switch (lamp->kind)
	{
	case MODELLAMP_SURFACE:
		/* The same cone from 0 to 90 degrees that ModelLamp_Pack writes, so that both sides agree. */
		sum = distsquared;
		factor = ModelLamp_ConeFactor(lamp->facing, todir, 1.0f, 0.0f, 1.0f);
		break;
	case MODELLAMP_POINT:
		sum = ModelLamp_FalloffSum(lamp, dist, distsquared);
		factor = 1.0f;
		break;
	case MODELLAMP_CONE:
		sum = ModelLamp_FalloffSum(lamp, dist, distsquared);
		factor = ModelLamp_ConeFactor(lamp->facing, todir, lamp->cone_inner, lamp->cone_outer, lamp->cone_power);
		break;
	default:
		return 0.0f;
	}

	if (!(sum > 0.0f))
	{
		return 0.0f;
	}

	/* A very small sum can still take the result out of the range of a float. */
	share = factor / sum;
	if (!(share > 0.0f) || !ModelLamp_Finite(share))
	{
		return 0.0f;
	}
	return share;
}

/*
Turns a lamp into the four vectors of four numbers that the shader reads:
 0-2 colour, 3 kind for the shader
 4-6 position, 7 power of the cone
 8-10 facing, 11 cosine of the outer edge
 12-14 falloff: constant, linear, square, 15 one divided by the width of the edge
The reach is not in it: the caller has already left out a lamp that is too far away.
*/
MODELLAMP_FUNC void ModelLamp_Pack (const struct modellamp *lamp, float out[16])
{
	int i;

	/* Most kinds leave some numbers out, and the shader must never see what was in the memory before. */
	for (i = 0; i < 16; i++)
	{
		out[i] = 0.0f;
	}

	switch (lamp->kind)
	{
	case MODELLAMP_SURFACE:
		/* From 0 to 90 degrees with power 1 the factor of a cone is exactly the cosine. */
		out[3] = (float)MODELLAMP_SHADER_CONE;
		out[7] = 1.0f;
		out[14] = 1.0f;
		out[15] = 1.0f;
		break;
	case MODELLAMP_POINT:
		out[3] = (float)MODELLAMP_SHADER_POINT;
		out[12] = lamp->falloff_const;
		out[13] = lamp->falloff_linear;
		out[14] = lamp->falloff_square;
		break;
	case MODELLAMP_CONE:
		out[3] = (float)MODELLAMP_SHADER_CONE;
		/* The special meaning of 0 is settled here, the shader does not have to know it. */
		out[7] = (lamp->cone_power == 0.0f) ? 1.0f : lamp->cone_power;
		out[11] = lamp->cone_outer;
		out[12] = lamp->falloff_const;
		out[13] = lamp->falloff_linear;
		out[14] = lamp->falloff_square;
		out[15] = (lamp->cone_inner > lamp->cone_outer) ? 1.0f / (lamp->cone_inner - lamp->cone_outer) : 1.0f;
		break;
	case MODELLAMP_SUN:
		/* The constant 1 lets the shader use the same division for the sun as for the others. */
		out[3] = (float)MODELLAMP_SHADER_SUN;
		out[12] = 1.0f;
		break;
	default:
		/* An unknown kind becomes a black lamp, with a falloff that does not divide by zero. */
		out[12] = 1.0f;
		return;
	}

	for (i = 0; i < 3; i++)
	{
		out[i] = lamp->colour[i];
		if (lamp->kind != MODELLAMP_SUN)
		{
			out[4 + i] = lamp->position[i];
		}
		if (lamp->kind != MODELLAMP_POINT)
		{
			out[8 + i] = lamp->facing[i];
		}
	}
}

/*
Offers one lamp for the places in the shader, with what ModelLamp_Share said about it. The strongest lamps get the places.
Returns 1 if a lamp is left over, which can be the new one. It is then in *left, and the caller adds it to the six sides
with ModelLamp_AddToSides, so that its light is not lost. Returns 0 if nobody is left over, *left is then not touched.
*/
MODELLAMP_FUNC int ModelLamp_Offer (struct modellampchoice *choice, const struct modellamp *lamp, const float todir[3], float share,
	struct modellamppick *left)
{
	struct modellamppick added;
	/* Volatile makes it a real float. With the extra digits of a register a lamp could look stronger than its equal in a place. */
	volatile float strength;
	float strongest;
	int at, i, leftover;

	if (!(share > 0.0f) || !ModelLamp_Finite(share))
	{
		return 0;
	}

	strongest = 0.0f;
	for (i = 0; i < 3; i++)
	{
		/* Each channel is checked, because a comparison would silently pass over not-a-number and the shader would get it. */
		if (!ModelLamp_Finite(lamp->colour[i]))
		{
			return 0;
		}
		if (lamp->colour[i] > strongest)
		{
			strongest = lamp->colour[i];
		}
	}

	/* Checked after the product, which can leave the range of a float at both ends. */
	strength = strongest * share;
	if (!(strength > 0.0f) || !ModelLamp_Finite(strength))
	{
		return 0;
	}

	added.lamp = lamp;
	for (i = 0; i < 3; i++)
	{
		added.todir[i] = todir[i];
	}
	added.share = share;
	added.strength = strength;

	/* Goes up from the end and only past weaker lamps, so that of equally strong ones the earlier one stays in front. */
	at = choice->count;
	while (at > 0 && added.strength > choice->place[at - 1].strength)
	{
		at--;
	}

	if (choice->count < MODELLAMP_PLACES)
	{
		choice->count++;
		leftover = 0;
	}
	else if (at >= MODELLAMP_PLACES)
	{
		*left = added;
		return 1;
	}
	else
	{
		/* Saved before the others move down, that overwrites it. */
		*left = choice->place[MODELLAMP_PLACES - 1];
		leftover = 1;
	}

	for (i = choice->count - 1; i > at; i--)
	{
		choice->place[i] = choice->place[i - 1];
	}
	choice->place[at] = added;
	return leftover;
}

/* Adds a lamp to six-sided light, for the lamps that did not get one of the places in the shader. */
MODELLAMP_FUNC void ModelLamp_AddToSides (float sides[6][3], const float colour[3], const float todir[3], float share)
{
	float along;
	int axis, side, i;

	if (!(share > 0.0f))
	{
		return;
	}

	for (axis = 0; axis < 3; axis++)
	{
		/* Of two opposite sides at most one can see the lamp, the other one would only get a zero. */
		if (todir[axis] > 0.0f)
		{
			side = axis * 2;
			along = todir[axis];
		}
		else if (todir[axis] < 0.0f)
		{
			side = axis * 2 + 1;
			along = -todir[axis];
		}
		else
		{
			continue;
		}
		for (i = 0; i < 3; i++)
		{
			sides[side][i] += colour[i] * share * along;
		}
	}
}

/*
The ambient light that a surface looking along direction gets from the six sides. direction is a unit vector.
The shader does the same sum in the same way. Whoever changes one of the two has to change the other one too.
*/
MODELLAMP_FUNC void ModelLamp_AmbientAlong (const float sides[6][3], const float direction[3], float out[3])
{
	float squared;
	int axis, side, i;

	for (i = 0; i < 3; i++)
	{
		out[i] = 0.0f;
	}

	for (axis = 0; axis < 3; axis++)
	{
		/* The squares of a unit vector add up to 1, so light that is the same from all sides comes out unchanged. */
		side = (direction[axis] >= 0.0f) ? axis * 2 : axis * 2 + 1;
		squared = direction[axis] * direction[axis];
		for (i = 0; i < 3; i++)
		{
			out[i] += sides[side][i] * squared;
		}
	}

	/* Only the sum is held at 0, not each side: a negative side may still take something away from the other two. */
	for (i = 0; i < 3; i++)
	{
		if (!(out[i] > 0.0f))
		{
			out[i] = 0.0f;
		}
	}
}

/*
Ambient light at a point, from the stored samples of the leaf. Near samples count more, by the square of the distance.
The point may lie outside the box, and the box may be flat: only distances to the samples are used.
*/
MODELLAMP_FUNC void ModelLamp_BlendAmbient (const float mins[3], const float maxs[3], const struct modelambient *samples, int count,
	const float point[3], float out[6][3])
{
	float distsquared, delta, weight, total;
	int n, side, i;

	for (side = 0; side < 6; side++)
	{
		for (i = 0; i < 3; i++)
		{
			out[side][i] = 0.0f;
		}
	}
	if (count <= 0)
	{
		return;
	}

	total = 0.0f;
	for (n = 0; n < count; n++)
	{
		distsquared = 0.0f;
		for (i = 0; i < 3; i++)
		{
			delta = point[i] - (mins[i] + (float)samples[n].place[i] / 255.0f * (maxs[i] - mins[i]));
			distsquared += delta * delta;
		}

		if (distsquared < MODELAMBIENT_NEAREST_SQUARED)
		{
			/* This sample alone: what the samples before it have added is thrown away. */
			for (side = 0; side < 6; side++)
			{
				for (i = 0; i < 3; i++)
				{
					out[side][i] = samples[n].sides[side][i];
				}
			}
			total = 1.0f;
			break;
		}

		/* Also catches not-a-number. If no distance is usable all weights are the same, and the plain average comes out. */
		if (!(distsquared <= MODELAMBIENT_FARTHEST_SQUARED))
		{
			distsquared = MODELAMBIENT_FARTHEST_SQUARED;
		}

		weight = 1.0f / distsquared;
		total += weight;
		for (side = 0; side < 6; side++)
		{
			for (i = 0; i < 3; i++)
			{
				out[side][i] += samples[n].sides[side][i] * weight;
			}
		}
	}

	for (side = 0; side < 6; side++)
	{
		for (i = 0; i < 3; i++)
		{
			out[side][i] /= total;
			/* A broken number in a stored sample should cost one side its light, not spread through the shader. */
			if (!ModelLamp_Finite(out[side][i]))
			{
				out[side][i] = 0.0f;
			}
		}
	}
}

#endif /* VBSP_MODEL_LAMPS_H */
