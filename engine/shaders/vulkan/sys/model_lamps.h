// model_lamps.h: the light of a few lamps and of six-sided ambient light on a model.
// GLSL text with functions only; the OpenGL and the Vulkan renderer both include it.
//
// Written from a description (clean room, 29 Dec 2026).
//
// This program is free software; you can redistribute it and/or modify it under the terms of the
// GNU General Public License as published by the Free Software Foundation; either version 2 of the
// License, or (at your option) any later version. It comes WITHOUT ANY WARRANTY; see the license.
//
// Units: map units, world space, linear light with 1.0 = full white and no upper limit.
//
// A lamp is four vec4, made by the caller:
//   a: rgb colour; w kind: 0 = all directions, 1 = cone, 2 = sun
//   b: xyz place; w cone power
//   c: xyz the way the lamp shines, unit length; w cosine of the outer cone edge
//   d: xyz the distance numbers k0 k1 k2; w 1 / (cosine of inner edge - cosine of outer edge)
// All 16 numbers 0 means no lamp.
//
// Many tests below are written as !(x > 0.0) and not as x <= 0.0: a broken number (NaN) fails
// every comparison, so this form sends it to the safe answer too.

#ifndef MODEL_LAMPS_H
#define MODEL_LAMPS_H

// Unit vector along v, or 0 0 0 if v has no length.
// The largest part is divided out first, because the square of a long distance does not fit into
// the small floats that some phones use in pixel shaders.
vec3 ModelLight_Direction (vec3 v)
{
	float big = max(max(abs(v.x), abs(v.y)), abs(v.z));

	if (!(big > 1.0e-30))
		return vec3(0.0);
	v /= big;
	return v / length(v);
}

// One colour from linear light to its display value.
float ModelLight_DisplayOne (float l)
{
	if (!(l > 0.0))
		return 0.0;
	if (l <= 0.0031308)
		return 12.92 * l;
	return 1.055 * pow(l, 1.0 / 2.4) - 0.055;
}

// Ambient light from six sides. The squares of a unit normal add up to 1, so the result is a true
// blend of the three sides the normal looks at and never brighter than the brightest of them.
vec3 ModelLight_Ambient (vec3 px, vec3 nx, vec3 py, vec3 ny, vec3 pz, vec3 nz, vec3 n)
{
	vec3 part = n * n;
	vec3 light = part.x * ((n.x >= 0.0) ? px : nx);

	light += part.y * ((n.y >= 0.0) ? py : ny);
	light += part.z * ((n.z >= 0.0) ? pz : nz);
	return max(light, vec3(0.0));
}

// How much of the lamp arrives at p, without the facing of the surface.
// Meant for the corners of the triangles, also when the model has a normal map.
float ModelLight_Reach (vec4 a, vec4 b, vec4 c, vec4 d, vec3 p)
{
	vec3 way = p - b.xyz;
	float dist;
	float sum;
	float base;
	float x;

	// The sun comes first: it has no place, so its distance numbers must not be able to switch it off.
	if (a.w > 1.5)
		return 1.0;

	// Nested form of k0 + k1 * D + k2 * D * D. It never squares D alone, so a far lamp with k2 = 0
	// does not run out of the number range.
	dist = length(way);
	sum = d.x + dist * (d.y + dist * d.z);

	// This is also where an empty lamp (all numbers 0) ends.
	if (!(sum > 0.0))
		return 0.0;

	// Very close to a lamp with k0 = 0 the sum can be so small that 1 / sum is no longer a number.
	base = 1.0 / max(sum, 1.0e-20);

	if (a.w < 0.5)
		return base;

	x = (dot(c.xyz, ModelLight_Direction(way)) - c.w) * d.w;
	if (!(x > 0.0))
		return 0.0;
	x = min(x, 1.0);

	// x is above 0 here, so the power is always defined.
	return base * min(pow(x, max(b.w, 0.0)), 1.0);
}

// How the surface looks at the lamp.
// Meant for the corners without a normal map and for every pixel with one.
float ModelLight_Facing (vec4 a, vec4 b, vec4 c, vec3 p, vec3 n, bool soft)
{
	vec3 t;
	float x;

	if (a.w > 1.5)
		t = -c.xyz;
	else
		t = ModelLight_Direction(b.xyz - p);

	// t is either a unit vector or nothing. Without a direction the soft curve would still give a
	// quarter of the light, so this case has to leave early.
	if (dot(t, t) < 0.5)
		return 0.0;

	x = dot(n, t);
	if (soft)
		x = x * 0.5 + 0.5;

	// Cut before squaring: a value below 0 would come back as light on the far side.
	if (!(x > 0.0))
		return 0.0;
	x = min(x, 1.0);
	return soft ? x * x : x;
}

// The whole light of one lamp, for models without a normal map. The caller adds up all lamps and
// the ambient light and blends the sum over the triangle.
vec3 ModelLight_Lamp (vec4 a, vec4 b, vec4 c, vec4 d, vec3 p, vec3 n, bool soft)
{
	// The upper end is far above any real lamp. It only makes sure that the colour times the largest
	// possible reach, added up over four lamps, still fits into a float.
	vec3 colour = clamp(a.rgb, 0.0, 1.0e15);

	return colour * (ModelLight_Reach(a, b, c, d, p) * ModelLight_Facing(a, b, c, p, n, soft));
}

// Linear light to display values, sRGB standard curve. Light above 1 stays on the curve, so the
// caller decides what to do with it.
vec3 ModelLight_Display (vec3 l)
{
	return vec3(ModelLight_DisplayOne(l.r), ModelLight_DisplayOne(l.g), ModelLight_DisplayOne(l.b));
}

#endif // MODEL_LAMPS_H
