// SPDX-License-Identifier: GPL-2.0-or-later
// Written from a description of the wanted picture (30 Dec 2026).

#ifndef SURF_LAYERS_GLSL
#define SURF_LAYERS_GLSL

// Upper limit for inputs, so that products of them stay finite.
const float surfl_BIG = 1e15;
// Sums of squares or products below this count as zero.
const float surfl_TINY = 1e-30;
// Narrowest border between two layers. A power of two, so 1 - step is exact.
const float surfl_STEP = 1.0 / 4096.0;

// The three light directions in wall space, one per column.
// They are unit length and at right angles, each with z = 1/sqrt(3).
const mat3 surfl_DIRS = mat3(
    vec3( 0.81649658,  0.0,        0.57735027),
    vec3(-0.40824829,  0.70710678, 0.57735027),
    vec3(-0.40824829, -0.70710678, 0.57735027));

float surfl_sum(vec3 v)
{
    return v.x + v.y + v.z;
}

// Puts a fine detail picture on a surface, directly on display values.
vec3 surf_detail(vec3 base, vec4 image, float strength, int mode)
{
    base = clamp(base, 0.0, surfl_BIG);
    image = clamp(image, 0.0, 1.0);
    strength = clamp(strength, 0.0, 1.0);

    if (mode == 1) // added light
        return base + image.rgb * strength;
    if (mode == 2) // sticker
        return mix(base, image.rgb, image.a * strength);

    // Darken and brighten: grey 0.5 is a factor of 1.
    return base * mix(vec3(1.0), 2.0 * image.rgb, strength);
}

// Share of the second ground layer.
float surf_layer_edge(float amount, vec2 guide)
{
    // The soft zone is cut off at 0 and 1, so the end values of amount
    // always give one pure layer. It never gets narrower than one step.
    float lo = clamp(guide.y - guide.x, 0.0, 1.0 - surfl_STEP);
    float hi = min(max(guide.y + guide.x, lo + surfl_STEP), 1.0);

    float t = clamp((amount - lo) / (hi - lo), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t); // flat at both ends, so no crease
}

// How much a point with normal n takes from each of the three lights.
vec3 surf_three_parts(vec3 n)
{
    // Vector times matrix: one dot product per light direction.
    vec3 c = clamp(n * surfl_DIRS, 0.0, 1.0);
    return c * c;
}

// Direction in which a point with these parts looks.
vec3 surf_three_normal(vec3 parts)
{
    vec3 p = clamp(parts, 0.0, surfl_BIG);
    // The directions are at right angles, so the sum is as long as p.
    float len2 = dot(p, p);
    return len2 > surfl_TINY ? (surfl_DIRS * p) * inversesqrt(len2)
                             : vec3(0.0, 0.0, 1.0);
}

// Factor from the average of the three stored lights to the light here.
float surf_three_light(vec3 parts, vec3 stored, bool even)
{
    vec3 p = clamp(parts, 0.0, surfl_BIG);
    vec3 s = clamp(stored, 0.0, surfl_BIG);
    float psum = surfl_sum(p);

    // Light here = dot(p, s), divided by the sum of the parts if even.
    // Average    = sum(s) / 3.
    float below = surfl_sum(s) * (even ? psum : 1.0);
    if (below > surfl_TINY)
        return 3.0 * dot(p, s) / below;

    // Nothing to compare: act as if the three lights (or parts) were equal.
    return even ? 1.0 : psum;
}

/*
Open questions or doubts:
- surf_detail: the detail picture must be read without sRGB decoding,
  because the calculation expects display values. The caller has to see to
  that, and to turning the result into linear light afterwards.
- surf_layer_edge: if the soft zone would reach past 0 or 1, it is cut off
  there. The halfway point then moves a little away from the green value.
  Making the zone narrower on both sides would keep the halfway point, but
  would give a sharper border than the red value asks for.
- surf_three_normal: the parts are used as they are, as described. Parts from
  surf_three_parts are squares, so sending them through this function does not
  give back exactly the same normal.
- surf_three_light: stored is taken as linear brightness. If old maps keep it
  in display values, it must be converted first.
- surf_three_light: the value for "nothing stored" and "all parts 0" was left
  open. Here it is the same as for equal lights or equal parts.
- None of this has been compiled or compared with pictures of existing maps.
*/

#endif
