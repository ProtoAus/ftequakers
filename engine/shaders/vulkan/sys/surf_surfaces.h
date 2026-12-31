// SPDX-License-Identifier: GPL-2.0-or-later
// Written from a description of the wanted picture (30 Dec 2026).
#ifndef SURF_SURFACES_GLSL
#define SURF_SURFACES_GLSL

// ---- numbers to tune ----

// Frosted glass: one blur step as a part of the screen height.
// The blur reaches two steps to each side, about 0.4 percent in all.
const float SURF_SOFT_STEP = 0.001;

// Water: the view bends fully once the ray is this part of murky long.
const float SURF_SHORE_PART = 0.1;

// Water: share of light mirrored when looking straight down,
// ((1.33 - 1) / (1.33 + 1)) squared.
const float SURF_WATER_F0 = 0.02006;

// Lamp sprites: full brightness up to this distance. A room of 1000 units
// is about 1400 from corner to corner; the loss there is still below
// a tenth.
const float SURF_SPRITE_ROOM = 1200.0;
// Lamp sprites: from this distance on only a faint speck is left.
const float SURF_SPRITE_FAR = 4000.0;
// Lamp sprites: opacity of that speck, for blending on display colours.
const float SURF_SPRITE_LEAST = 0.05;

// ---- fixed numbers ----

// Luminance shares of red, green and blue (BT.709).
const vec3 SURF_LUMA = vec3(0.2126, 0.7152, 0.0722);

// 2 to the power 1/2.4: twice the light, in the form used by surf_root.
const float SURF_TWICE = 1.33483985;
// End of the straight dark part of the sRGB curve, as a display colour
// and in the form used by surf_root.
const float SURF_DARK_END = 0.04045;
const float SURF_DARK_ROOT = 0.0904739;
// SURF_DARK_ROOT squared / SURF_DARK_END, so that both parts meet.
const float SURF_DARK_SCALE = 0.202362;

// Limits that keep odd input from overflowing.
const float SURF_MOST = 65504.0; // brightest colour, largest half float
const float SURF_HUGE = 1.0e9;   // longest distance
const float SURF_TINY = 1.0e-6;  // smallest divisor

// ---- helpers ----

// 0 up to from, 1 beyond to, a straight line in between. Needs from < to.
float surf_ramp(float x, float from, float to)
{
    vec3 v = clamp(vec3(x, from, to), -SURF_HUGE, SURF_HUGE);
    return clamp((v.x - v.y) / max(v.z - v.y, SURF_TINY), 0.0, 1.0);
}

// Display colour to (linear light) ^ (1 / 2.4). In this form the sRGB curve
// is a straight line, and products of light are still plain products,
// so no pow is needed. The very dark part uses a square root instead.
vec3 surf_root(vec3 shown)
{
    vec3 c = clamp(shown, 0.0, SURF_MOST);
    return mix(sqrt(c * SURF_DARK_SCALE),
               (c + 0.055) / 1.055,
               greaterThan(c, vec3(SURF_DARK_END)));
}

// ---- glass ----

vec3 surf_screen_soft(sampler2D screen, vec2 st)
{
    vec2 size = vec2(textureSize(screen, 0));
    vec2 u = SURF_SOFT_STEP * vec2(size.y / size.x, 1.0);

    // A slightly turned square around the middle. The five places lie in five
    // different, evenly spaced columns and rows, so upright and level lines
    // are spread evenly and do not show up twice.
    vec3 around = textureLod(screen, st + u * vec2( 1.0,  2.0), 0.0).rgb
                + textureLod(screen, st + u * vec2(-2.0,  1.0), 0.0).rgb
                + textureLod(screen, st + u * vec2(-1.0, -2.0), 0.0).rgb
                + textureLod(screen, st + u * vec2( 2.0, -1.0), 0.0).rgb;

    // The weights add up to 1.
    return textureLod(screen, st, 0.0).rgb * 0.25 + around * 0.1875;
}

vec3 surf_glass_tint(vec3 seen, vec3 tint, vec3 image)
{
    // Multiply the light; twice, because half the light in image is neutral.
    vec3 r = surf_root(seen) * surf_root(tint) * surf_root(image) * SURF_TWICE;

    // Back to display colour, the reverse of surf_root.
    return mix(r * r / SURF_DARK_SCALE,
               r * 1.055 - 0.055,
               greaterThan(r, vec3(SURF_DARK_ROOT)));
}

// ---- water ----

float surf_water_murk(float way, float murky)
{
    if (murky <= 0.0)
        return 0.0;

    // Part of the view that is still clear, squared: 3/4 covered half way,
    // and level where it reaches 1.
    float clear = 1.0 - surf_ramp(way, 0.0, murky);
    return 1.0 - clear * clear;
}

float surf_water_shore(float way, float murky)
{
    if (murky <= 0.0)
        return 1.0;

    // Soft start and soft end.
    float t = surf_ramp(way, 0.0, murky * SURF_SHORE_PART);
    return t * t * (3.0 - 2.0 * t);
}

float surf_water_mirror(vec3 to_surface, vec3 n)
{
    // abs: the normal may point to either side.
    float x = 1.0 - min(abs(dot(to_surface, n)), 1.0);
    float x2 = x * x;
    return SURF_WATER_F0 + (1.0 - SURF_WATER_F0) * x2 * x2 * x;
}

// ---- reflected environment ----

vec3 surf_cube_colour(vec3 cube, vec3 tint, float contrast, float saturation)
{
    // The order matters: tint, contrast, saturation.
    vec3 c = clamp(cube * tint, 0.0, SURF_MOST);
    c = mix(c, c * c, clamp(contrast, 0.0, 1.0));

    // Saturation may lie outside 0 to 1; the limit only stops overflow.
    float s = clamp(saturation, -SURF_MOST, SURF_MOST);
    return mix(vec3(dot(c, SURF_LUMA)), c, s);
}

// ---- glow ----

vec3 surf_sign_glow(sampler2D shape, sampler2D guide, sampler2D pattern,
                    vec2 uv, vec2 drift, float time, vec3 tint)
{
    // Only the part after the point counts, as the pattern repeats.
    // This keeps the position exact after a long time.
    vec2 moved = fract(clamp(drift * time, -SURF_HUGE, SURF_HUGE));

    // Minus: the light itself then moves towards +drift.
    vec2 place = texture(guide, uv).rg - moved;

    // A plain product, so black in any of the three stays black.
    return texture(shape, uv).rgb * texture(pattern, place).rgb
         * clamp(tint, 0.0, SURF_MOST);
}

// ---- lamp sprites and halos ----

float surf_sprite_dim(float d)
{
    // Level at both ends, so neither the start nor the end of the fall shows.
    float left = 1.0 - smoothstep(SURF_SPRITE_ROOM, SURF_SPRITE_FAR, d);

    // The fifth power pulls the fall towards the near side: most of the
    // light is gone well before the far end.
    float left2 = left * left;
    return mix(SURF_SPRITE_LEAST, 1.0, left2 * left2 * left);
}

float surf_halo_dim(float d, float near, float full, float far)
{
    float rise = full > near ? surf_ramp(d, near, full) : 1.0;
    float fall = far > full ? 1.0 - surf_ramp(d, full, far) : 1.0;
    return min(rise, fall);
}

// ---- pictures without coordinates ----

vec4 surf_three_sides(sampler2D image, vec3 p, vec3 n)
{
    // Squares have no kink at 0, unlike abs, so no crease can be seen.
    // The tiny extra keeps the sum above 0 even for an empty normal.
    vec3 share = min(n * n, 1.0) + SURF_TINY;
    share /= share.x + share.y + share.z;

    return texture(image, p.zy) * share.x
         + texture(image, p.xz) * share.y
         + texture(image, p.xy) * share.z;
}

/*
Open questions and doubts:
- surf_sprite_dim: worked out, not yet seen in a map: 1.0 up to 1200,
  0.93 at 1400, 0.66 at 1700, 0.36 at 2000, 0.13 at 2400, and 0.05 from
  about 3000 on. In rooms much larger than 1000 units the lamps at the far
  end are therefore clearly weaker than the near ones. If the glow at 2400
  is still too strong, lower SURF_SPRITE_FAR; if lamps in the far corner of
  a room look too weak, raise SURF_SPRITE_ROOM a little; the speck itself
  is set by SURF_SPRITE_LEAST.
- surf_sign_glow: pattern needs a repeating sampler, and guide must be bound
  without sRGB decoding. Where guide jumps from one position to another,
  a thin blurred line may show, because the jump picks a small mip level.
- surf_glass_tint: exact sRGB, except where a colour going in or coming out is
  below 0.04045. There the result can be off by about one step of 8 bits.
- surf_cube_colour: saturation above 1 can push a channel below 0. It is not
  cut off, as the text asks for the same straight line. Contrast is held
  between 0 and 1, since nothing is said about other values.
- surf_water_mirror: seen from below, real water mirrors everything at flat
  angles. Schlick's formula with this index does not show that.
*/

#endif
