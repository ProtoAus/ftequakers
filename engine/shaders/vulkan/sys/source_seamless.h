// Match Source's $seamless_scale projection already used by the GL VMTs.
// Location 3 belongs to the optional prop-sun world position.
layout(location=4) varying vec3 seamless_coord;
layout(location=5) varying vec3 seamless_weight;

#ifdef VERTEX_SHADER
void SourceSeamlessVertex()
{
	if (arg_seamless > 0.0)
	{
		seamless_coord = (m_model * vec4(v_position, 1.0)).xyz * arg_seamless;
		vec3 normal = (m_model * vec4(v_normal, 0.0)).xyz;
		seamless_weight = normal * normal;
	}
}
#endif

#ifdef FRAGMENT_SHADER
vec4 SourceBaseSample(sampler2D tex, vec2 uv)
{
	if (arg_seamless > 0.0)
		return seamless_weight.x * texture2D(tex, seamless_coord.zy) +
			seamless_weight.y * texture2D(tex, seamless_coord.xz) +
			seamless_weight.z * texture2D(tex, seamless_coord.xy);
	return texture2D(tex, uv);
}
#endif
