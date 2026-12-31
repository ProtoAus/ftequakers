// Cached shadow atlas for eligible primary-view Source world receivers.
// Legacy shadow_control modulates display RGB; Strata recomposes its split
// direct sun in linear light and must not use that multiplier.
layout(std140, binding=1) uniform source_sun_view
{
	mat4 sun_clip[4];
	vec4 sun_rect[4];
	vec4 sun_colour; // w: ordinary=0, live split sun=1, floor-only=2 (rgb is the raw floor), baked sun only=3
	vec4 sun_reach; // r_shadows_throwfade scaled to each cascade's depth range
	vec4 sun_direct; // xyz: light direction toward sun; w: authored-sun gate
	vec4 sun_props; // P2845, vmt/vertexlit: r_shadows_sunlm; w: 1 = the world casts too, so the sun itself is added
	vec4 sun_floor; // P2845, vmt/vertexlit: r_shadows_sunfloor
	vec4 sun_shade; // P2845, vmt/vertexlit: r_shadows_color; w: r_shadows_bias, what a model's own surface gets over r_shadows_worldbias, in units
};
#ifndef SOURCE_SUN_LOCATION
#define SOURCE_SUN_LOCATION 3
#define SOURCE_SUN_LOCATION_T 6
#endif
layout(location=SOURCE_SUN_LOCATION) varying vec3 prop_sun_worldpos;
layout(location=SOURCE_SUN_LOCATION_T) varying vec3 prop_sun_t; // toward the sun in the surface's (s, t, n)

#ifdef VERTEX_SHADER
void SourceSunVertexAt(vec3 p, vec3 n)
{
	prop_sun_worldpos = (m_model * vec4(p, 1.0)).xyz;
	prop_sun_t = vec3(dot((m_model * vec4(v_svector, 0.0)).xyz, sun_direct.xyz), dot((m_model * vec4(v_tvector, 0.0)).xyz, sun_direct.xyz),
		dot(normalize((m_model * vec4(n, 0.0)).xyz), sun_direct.xyz));
}
void SourceSunVertex()
{
	SourceSunVertexAt(v_position, v_normal);
}
#endif

#ifdef FRAGMENT_SHADER
// P2846, GL's P1781: the live sun lights the bumped normal. Left alone it lights the surface's own.
vec3 source_sun_normal = vec3(0.0, 0.0, 1.0);
float SourceSunNdL()
{
	if (source_sun_normal.z == 1.0)
		return max(prop_sun_t.z, 0.0); // no tangent in it: those are degenerate on a cliff
	return max(dot(source_sun_normal, prop_sun_t) * inversesqrt(max(dot(prop_sun_t, prop_sun_t), 1e-8)), 0.0);
}

float PropSunCompare(ivec2 p, float z)
{
	return step(z, texelFetch(s_t0, p, 0).r);
}

// P2947: the four texels whose shared corner is c, compared: x (0,1), y (1,1), z (1,0), w (0,0). One fetch for
// four: the 3x3 filter took 16 (bhop_canals 0.98 to 0.62 ms), the ring in SourceSunNear 64.
vec4 PropSunGather(vec2 c, float z)
{
	return step(vec4(z), textureGather(s_t0, c / vec2(textureSize(s_t0, 0))));
}

float PropSunBilinearCompare(vec2 pixel, float z)
{
	vec2 base = floor(pixel);
	vec2 f = pixel - base;
	vec4 g = PropSunGather(base + 1.0, z);
	return mix(mix(g.w, g.z, f.x), mix(g.x, g.y, f.x), f.y);
}

float PropSunCell(int i, vec3 p, float edge)
{
	vec2 tc = sun_rect[i].xy + p.xy * sun_rect[i].z;
	vec2 pixel = tc * vec2(textureSize(s_t0, 0)) - vec2(0.5);
	vec2 base = floor(pixel);
	vec2 f = pixel - base;
	float z = p.z - sun_rect[i].w;
#ifdef SOURCE_SUN_MODEL
	z -= sun_shade.w * 0.5 * length(vec3(sun_clip[i][0].z, sun_clip[i][1].z, sun_clip[i][2].z));
#endif

	// GL CascadeShadowFilter uses a 3x3 grid of bilinear depth comparisons.
	// Collapse the overlapping comparisons into a separable 4x4 kernel;
	// compare each texel *before* filtering (not a filter on raw depth).
	// The atlas reserves a 16-texel inset, so these taps stay in this cell.
	vec2 a = 1.0 - f;
	vec4 g00 = PropSunGather(base, z), g10 = PropSunGather(base + vec2(2.0, 0.0), z);
	vec4 g01 = PropSunGather(base + vec2(0.0, 2.0), z), g11 = PropSunGather(base + vec2(2.0), z);
	float lit = a.y * (a.x * g00.w + g00.z + g10.w + f.x * g10.z)
		+ a.x * g00.x + g00.y + g10.x + f.x * g10.y
		+ a.x * g01.w + g01.z + g11.w + f.x * g11.z
		+ f.y * (a.x * g01.x + g01.y + g11.x + f.x * g11.y);
	lit /= 9.0;
	if (i == 3 && edge > 0.35)
		lit = mix(lit, 1.0, min(1.0, (edge - 0.35) / 0.15));
	if (sun_reach[i] > 0.0)
	{
		// Suppress shadows cast far above/behind a receiver, like GL's
		// center compare with a shorter throw. Filter the compare result.
		lit = mix(1.0, lit, PropSunBilinearCompare(pixel, z - sun_reach[i]));
	}
	return lit;
}

// Picks the cascades first and takes the taps outside the loop: drivers unroll it, and with the taps in
// it four times over one of these programs took up to a second to compile (P2845).
float PropSunVisibility()
{
	int cell = -1, next = -1;
	vec3 pcell = vec3(0.0), pnext = vec3(0.0);
	float ecell = 0.0, enext = 0.0;
	for (int i = 0; i < 4; ++i)
	{
		if (sun_rect[i].z <= 0.0)
			continue;
		vec4 clip = sun_clip[i] * vec4(prop_sun_worldpos, 1.0);
		vec3 p = 0.5 + 0.5 * vec3(clip.x, -clip.y, clip.z) / clip.w;
		vec3 edge = abs(p - 0.5);
		float distance = max(edge.x, max(edge.y, edge.z));
		if (distance >= (i == 3 ? 0.5 : 0.47))
			continue;
		if (cell >= 0)
		{
			next = i;
			pnext = p;
			enext = distance;
			break;
		}
		cell = i;
		pcell = p;
		ecell = distance;
		if (i == 3 || distance <= 0.40)
			break;
	}
	if (cell < 0)
		return 1.0;
	float lit = PropSunCell(cell, pcell, ecell);
	if (next >= 0)
		lit = mix(lit, PropSunCell(next, pnext, enext), (ecell - 0.40) / 0.07);
	return lit;
}

vec3 PropSunMultiplier()
{
	return sun_colour.w > 0.5 ? vec3(1.0) : mix(sun_colour.rgb, vec3(1.0), PropSunVisibility());
}

float SourceSunNear()
{
	int cell = -1;
	vec3 p = vec3(0.0);
	for (int i = 0; i < 4; ++i)
	{
		if (sun_rect[i].z <= 0.0)
			continue;
		vec4 clip = sun_clip[i] * vec4(prop_sun_worldpos, 1.0);
		p = 0.5 + 0.5 * vec3(clip.x, -clip.y, clip.z) / clip.w;
		vec3 edge = abs(p - 0.5);
		if (max(edge.x, max(edge.y, edge.z)) < 0.47)
		{
			cell = i;
			break;
		}
	}
	if (cell < 0)
		return 1.0;
	vec2 pixel = (sun_rect[cell].xy + p.xy * sun_rect[cell].z) * vec2(textureSize(s_t0, 0)) - 0.5;
	// The largest ring is at eight texels, still within the atlas inset.
	float near_lit = 1.0;
	for (int r = 3; r <= 8; r += 5)
		for (int y = -1; y <= 1; ++y)
			for (int x = -1; x <= 1; ++x)
				if (x != 0 || y != 0)
					near_lit = min(near_lit, PropSunBilinearCompare(pixel + vec2(x * r, y * r), p.z));
	return near_lit;
}

// rnm weighs the baked share only: GL multiplies its baked sun by the radiosity
// weight before mixing in the live one, and gates by the unweighted bake.
float SourceSunBakedWeight(float baked, float rnm)
{
	if (sun_colour.w != 1.0 && sun_colour.w != 3.0)
		return baked * rnm;
	if (sun_colour.w == 3.0 && baked <= 0.0)
		return 0.0;	// nothing to shade
	float lit = PropSunVisibility();
	if (sun_colour.w == 3.0)
		return baked * rnm * lit; // Occlude direct light, never replace it.
	vec4 clip = sun_clip[3] * vec4(prop_sun_worldpos, 1.0);
	vec3 edge = abs(clip.xyz / (2.0 * clip.w));
	float live = 1.0 - clamp((max(edge.x, max(edge.y, edge.z)) - 0.30) / 0.05, 0.0, 1.0);
	if (live <= 0.0 || lit <= 0.0)
		return baked * rnm * lit;
	float fullsun = 0.984 * pow(SourceSunNdL(), 1.4);
	float gate = sun_direct.w > 0.0 ? clamp(baked * sun_direct.w / max(fullsun, 0.05), 0.0, 1.0) : 1.0;
	if (gate < 1.0)
		gate = mix(gate, 1.0, SourceSunNear());
	return mix(baked * rnm * lit, fullsun * lit * gate, live);
}

float SourceSunBakedWeight(float baked)
{
	return SourceSunBakedWeight(baked, 1.0);
}
#endif
