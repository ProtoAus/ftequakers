// Shared projection and filter for the view-local Source sun shadow map.
#ifdef VERTEX_SHADER
vec3 SourceShadowPosition(vec3 pos)
{
	vec3 clip = (w_source_shadow_matrix * m_model * vec4(pos, 1.0)).xyz;
	return 0.5 + vec3(clip.x, -clip.y, clip.z) * 0.5;
}
#endif

#ifdef FRAGMENT_SHADER
float SourceShadowVisibility(vec3 pos)
{
	if (w_source_shadow.x <= 0.0)
		return 1.0;
	float edge = min(min(pos.x, 1.0 - pos.x), min(pos.y, 1.0 - pos.y));
	float margin = 2.0 * w_source_shadow.y;
	if (edge <= margin || pos.z <= 0.0 || pos.z >= 1.0)
		return 1.0;

	float lit = 0.0;
	for (int y = -1; y <= 1; ++y)
	for (int x = -1; x <= 1; ++x)
	{
		float occluder = texture2D(s_sourceshadow, pos.xy + vec2(x,y) * w_source_shadow.y).r;
		lit += step(pos.z - w_source_shadow.z, occluder) / 9.0;
	}
#ifdef VMT_SOURCE_SHADOW_COVERAGE
	float fade = w_source_shadow_colour.a;
	if (fade > 0.0)
		lit = mix(1.0, lit, smoothstep(margin, margin + fade, edge));
#endif
	return lit;
}
#endif
