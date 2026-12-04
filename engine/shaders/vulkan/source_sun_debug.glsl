!!samps 1

#define SOURCE_SUN_DEBUG
#include "sys/defs.h"

// This program alone uses binding 1 for the immutable main-view publication,
// instead of the ordinary realtime-light block.
layout(std140, binding=1) uniform source_sun_view
{
	mat4 sun_clip[4];
	vec4 sun_rect[4]; // top-origin atlas xy, usable square size, normalized depth bias
};

layout(location=0) varying vec3 worldpos;

#ifdef VERTEX_SHADER
void main()
{
	worldpos = (m_model * vec4(v_position, 1.0)).xyz;
	gl_Position = ftetransform();
}
#endif

#ifdef FRAGMENT_SHADER
void main()
{
	const vec3 cells[4] = vec3[4](vec3(1,0.3,0.2), vec3(0.25,1,0.3),
		vec3(0.25,0.45,1), vec3(1,0.8,0.25));
	gl_FragColor = vec4(vec3(0.22), 1.0); // outside all populated boxes
	for (int i = 0; i < 4; ++i)
	{
		if (sun_rect[i].z <= 0.0)
			continue;
		vec4 clip = sun_clip[i] * vec4(worldpos, 1.0);
		// Same Y inversion and Z remap as the depth draw's ftetransform.
		vec3 p = 0.5 + 0.5 * vec3(clip.x, -clip.y, clip.z) / clip.w;
		if (any(lessThanEqual(p, vec3(0.0))) || any(greaterThanEqual(p, vec3(1.0))))
			continue;
		float depth = textureLod(s_t0, sun_rect[i].xy + p.xy * sun_rect[i].z, 0.0).r;
		float lit = step(p.z - sun_rect[i].w, depth);
		gl_FragColor.rgb = cells[i] * mix(0.18, 1.0, lit);
		break;
	}
}
#endif
