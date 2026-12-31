// SPDX-License-Identifier: GPL-2.0-or-later
// Written from a description of the wanted picture (30 Dec 2026).
#ifndef SURFW_INCLUDED
#define SURFW_INCLUDED

// Soft pane: one blur step as a part of the area height.
// The farthest read is about 0.2 percent of the height away.
const float surfw_soft_step = 0.0009;

// Soft pane: distance kept from the area edge, in pixels.
// Half a pixel stops the filter, the rest is for rounding.
const float surfw_soft_edge = 0.51;

// Extra ripple layers: turn and size in one pair (size * cos, size * sin).
// Broad waves are 3.2 times as long as those at uv, turned by -28 degrees.
const vec2 surfw_broad_turn = vec2(0.2739, -0.1433);
// Middle waves are 1.7 times as long, turned by 36 degrees.
const vec2 surfw_middle_turn = vec2(0.4706, 0.3397);

// Stream: the parts of the picture shown repeat after this many lives.
// Keep it a power of two, so that the wrap is exact.
const float surfw_lives = 64.0;

// Stream: way from the part shown by one copy to that of the next copy.
const vec2 surfw_part_step = vec2(0.7549, 0.5698);

// Water: smallest way that is used as a divisor, in map units.
const float surfw_least_way = 0.001;

// One read that stays inside the given limits.
vec3 surfw_screen_at(sampler2D screen, vec2 p, vec2 lowest, vec2 highest)
{
    return textureLod(screen, clamp(p, lowest, highest), 0.0).rgb;
}

vec3 surf_screen_soft_in(sampler2D screen, vec2 st, vec4 area)
{
    vec2 size = max(vec2(textureSize(screen, 0)), vec2(1.0));
    vec2 inset = surfw_soft_edge / size;

    // In an area thinner than a pixel both limits meet in the centre.
    vec2 centre = 0.5 * (area.xy + area.zw);
    vec2 lowest = min(area.xy + inset, centre);
    vec2 highest = max(area.zw - inset, centre);

    // The same number of pixels sideways and up-down.
    vec2 s = surfw_soft_step * (area.w - area.y) * size.y / size;
    vec2 p = clamp(st, area.xy, area.zw);

    // A tilted square and its centre. Seen from the side or from above
    // the five reads are evenly spaced, so a thin line turns into one
    // soft band and not into separate copies.
    vec3 sum = surfw_screen_at(screen, p, lowest, highest);
    sum += surfw_screen_at(screen, p + s * vec2(1.0, 2.0), lowest, highest);
    sum += surfw_screen_at(screen, p + s * vec2(2.0, -1.0), lowest, highest);
    sum += surfw_screen_at(screen, p + s * vec2(-1.0, -2.0), lowest, highest);
    sum += surfw_screen_at(screen, p + s * vec2(-2.0, 1.0), lowest, highest);
    return sum * 0.2;
}

// Turns and sizes p in one go.
vec2 surfw_turn(vec2 p, vec2 t)
{
    return vec2(t.x * p.x - t.y * p.y, t.y * p.x + t.x * p.y);
}

void surf_ripple_places(vec2 uv, vec2 move1, vec2 move2, out vec2 broad, out vec2 middle)
{
    // The grids of the three layers lie about 30 degrees apart, and the
    // sizes are chosen so that they do not meet again nearby.
    // The movement comes after the turn: a move by 1 is a whole picture.
    // A layer that has moved forward is read further back, hence the minus.
    broad = surfw_turn(uv, surfw_broad_turn) - move1;
    middle = surfw_turn(uv, surfw_middle_turn) - move2;
}

// Start place in the picture for the copy with this number.
vec2 surfw_new_part(float number)
{
    return fract(mod(number, 2.0 * surfw_lives) * surfw_part_step);
}

void surf_stream_places(vec2 uv, vec2 push, float beat, out vec2 a, out vec2 b, out float share)
{
    float life = floor(beat);
    float age_a = beat - life;

    // Copy b starts again when copy a is in the middle of its life.
    float later = step(0.5, age_a);
    float age_b = age_a + 0.5 - later;

    // Copies are numbered in the order of their start: a even, b odd.
    float number = 2.0 * mod(life, surfw_lives);
    a = uv + push * age_a + surfw_new_part(number);
    b = uv + push * age_b + surfw_new_part(number + 2.0 * later - 1.0);

    // 1 when a starts again, 0 when b starts again, straight in between.
    share = abs(2.0 * age_a - 1.0);
}

float surf_water_bend(float way, float murky)
{
    // Not set: full strength everywhere.
    if (murky <= 0.0)
        return 1.0;
    return clamp(way / max(murky, surfw_least_way), 0.0, 1.0);
}

#endif

// Open questions and doubts:
// - Not compiled or seen on screen yet; the numbers at the top are
//   worked out on paper and may need tuning by eye.
// - move1 and move2 are taken as the movement of the layer itself. If old
//   materials mean the movement of the place that is read, change the two
//   minus signs in surf_ripple_places to plus.
// - The two extra layers are turned. If the picture holds slopes or
//   normals, their sideways part should be turned back before averaging.
// - The corners of area are taken to lie on pixel edges. A pixel that is
//   only partly inside would still be read.
// - A very large beat has few digits left for the age of a copy, and the
//   movement gets jerky. The caller can wrap beat at a multiple of 64
//   without a visible jump.
// - With murky at 0 the bend is at full strength at the shore too, as
//   the description says. An edge may show there.
