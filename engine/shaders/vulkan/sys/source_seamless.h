// $seamless_scale, a picture laid on from three sides, as the GL VMTs do it (P3044: surf_three_sides).
// Location 3 belongs to the optional prop-sun world position.
layout(location=4) varying vec3 seamless_coord;
layout(location=5) varying vec3 seamless_normal;

#ifdef VERTEX_SHADER
void SourceSeamlessVertex()
{
	if (arg_seamless > 0.0)
	{
		seamless_coord = (m_model * vec4(v_position, 1.0)).xyz * arg_seamless;
		seamless_normal = (m_model * vec4(v_normal, 0.0)).xyz;
	}
}
#endif

#ifdef FRAGMENT_SHADER
#include "sys/surf_surfaces.h"
vec4 SourceBaseSample(sampler2D tex, vec2 uv)
{
	if (arg_seamless > 0.0)
		return surf_three_sides(tex, seamless_coord, seamless_normal);
	return texture2D(tex, uv);
}
#endif
