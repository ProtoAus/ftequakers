!!samps t0=0 t1=1
#include "sys/defs.h"

// Sky surfaces in the crepuscular mask: s_t0 = $diffuse (solid layer), s_t1 = $fullbright
// (alpha clouds), as gl_backend.c registers crepuscular_sky.

layout(location=0) varying vec3 pos;
#ifdef VERTEX_SHADER
void main ()
{
	pos = v_position.xyz;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main ()
{
	vec2 tccoord;
	vec3 dir = pos - e_eyepos;
	dir.z *= 3.0;
	dir.xy /= 0.5*length(dir);
	tccoord = (dir.xy + e_time*0.03125);
	vec3 solid = vec3(texture2D(s_t0, tccoord));
	tccoord = (dir.xy + e_time*0.0625);
	vec4 clouds = texture2D(s_t1, tccoord);
	// GL leaves alpha unwritten.
	gl_FragColor = vec4((solid.rgb*(1.0-clouds.a)) + (clouds.a*clouds.rgb), 1.0);
}
#endif
