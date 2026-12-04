!!permu FOG
!!samps 1
!!cvarf r_skyfog=0.5
#include "sys/defs.h"

// GL defaultsky#EQUI maps the view direction into a single panorama,
// not the pair of scrolling textures used by the Quake sky shader.
layout(location=0) varying vec3 pos;
#ifdef VERTEX_SHADER
void main()
{
	pos = v_position.xyz - e_eyepos;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	const float pi = 3.14159265358979323846;
	vec3 dir = normalize(pos);
	vec2 uv = vec2(atan(dir.y, -dir.x) / (2.0 * pi), acos(clamp(dir.z, -1.0, 1.0)) / pi);
	vec3 sky = texture2D(s_t0, uv).rgb;
	if (FOG)
		sky = mix(sky, w_fogcolours.rgb, cvar_r_skyfog * w_fogcolours.a);
	gl_FragColor = vec4(sky, 1.0);
}
#endif
