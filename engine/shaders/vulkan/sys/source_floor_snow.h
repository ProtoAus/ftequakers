// GL P2287: world-aligned drifts shared by LightmappedGeneric and
// WorldVertexTransition. Keep drift, slope and crystal scales in sync with
// plugins/hl2/glsl/vmt/lightmapped.glsl. No extra texture or sampler.
layout(location=11) varying vec4 snow_surface;

#ifdef VERTEX_SHADER
void SourceSnowVertex()
{
	vec3 n = (m_model * vec4(v_normal, 0.0)).xyz;
	float n2 = dot(n, n);
	snow_surface = vec4((m_model * vec4(v_position, 1.0)).xyz, n2 > 0.0 ? n.z * inversesqrt(n2) : 0.0);
}
#endif

#ifdef FRAGMENT_SHADER
float SnowHash(vec2 p)
{
	vec3 q = fract(vec3(p.xyx) * 0.1031);
	q += dot(q, q.yzx + 33.33);
	return fract((q.x + q.y) * q.z);
}

float SnowNoise(vec2 p)
{
	vec2 i = floor(p), f = fract(p);
	f = f * f * (3.0 - 2.0 * f);
	return mix(mix(SnowHash(i), SnowHash(i + vec2(1.0, 0.0)), f.x),
		mix(SnowHash(i + vec2(0.0, 1.0)), SnowHash(i + vec2(1.0, 1.0)), f.x), f.y);
}

// Called before any cutout discard. Derivatives belong to uniform control flow.
vec4 SourceFloorSnow()
{
	if (arg_nosnow || arg_additive || w_fogsource.y <= 0.0 || e_colourident.a < 1.0)
		return vec4(0.0);
	vec3 wp = snow_surface.xyz;
	vec2 jx = dFdx(wp.xy), jy = dFdy(wp.xy);
	vec2 band = w_fogsource.w > w_fogsource.z ? w_fogsource.zw : vec2(0.73, 0.78);
	if (snow_surface.w < band.x - 0.03)
		return vec4(0.0);

	vec2 p = wp.xy + wp.z * vec2(0.37, 0.23);
	float big = SnowNoise(p * (1.0/384.0));
	float mid = SnowNoise(p * (1.0/96.0));
	float fine = SnowNoise(p * (1.0/20.0));
	float a = min(w_fogsource.y, 1.0);
	float k = smoothstep(band.x, band.y, snow_surface.w + (mid - 0.5) * 0.04 + (fine - 0.5) * 0.02);
	k *= clamp((big * 0.55 + mid * 0.3 + fine * 0.15 + a - 1.0) * 5.0 + a, 0.0, 1.0);
	vec3 eye = (m_model * vec4(e_eyepos, 1.0)).xyz - wp;
	float d = length(eye);
	float grain = (SnowNoise(p * 0.2) - 0.5) * (1.0 - smoothstep(256.0, 768.0, d));
	vec3 albedo = vec3(0.91, 0.93, 0.97) * (0.95 + 0.14 * (big - 0.5) + 0.06 * (fine - 0.5) + 0.08 * grain);

	// Subpixel crystals fade before their projected footprint starts aliasing.
	float det = jx.x * jy.y - jx.y * jy.x;
	float fade = (1.0 - smoothstep(384.0, 896.0, d)) * (1.0 - smoothstep(0.3, 0.6, max(length(jx), length(jy))));
	if (k > 0.0 && fade > 0.0 && abs(det) > 1e-6)
	{
		vec2 grid = floor(wp.xy * (1.0/3.0));
		vec2 cell = grid + floor(wp.z * (1.0/48.0)) * 17.0;
		if (SnowHash(cell) > 0.92)
		{
			vec2 at = (grid + 0.2 + 0.6 * vec2(SnowHash(cell + 7.1), SnowHash(cell + 3.7))) * 3.0 - wp.xy;
			vec2 px = vec2(jy.y * at.x - jy.x * at.y, jx.x * at.y - jx.y * at.x) / det;
			vec3 facet = normalize(vec3(SnowHash(cell + 19.3) - 0.5, SnowHash(cell + 47.9) - 0.5, 0.6));
			float glint = pow(max(dot(facet, normalize(eye / max(d, 1.0) + vec3(0.0, 0.0, 1.0))), 0.0), 48.0);
			albedo += vec3(2.0 * glint * fade * (1.0 - smoothstep(0.6, 1.4, length(px))));
		}
	}
	return vec4(albedo * e_colourident.rgb, k);
}

vec3 SourceSnowAlbedo(vec3 base, vec4 snow, vec3 indirect)
{
	// Take half the baked tint off the snow before the direct sun is added.
	float luma = dot(indirect, vec3(0.299, 0.587, 0.114));
	vec3 light = mix(vec3(1.0), vec3(luma) / max(indirect, vec3(0.25 * luma + 1e-4)), 0.5);
	return mix(base, snow.rgb * light, snow.a);
}
#endif
