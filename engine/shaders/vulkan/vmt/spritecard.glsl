!!samps 1
!!argf OB=1.0
!!argf ADDSELF=1.0
//GL twin: plugins/hl2/glsl/vmt/spritecard.glsl (FTESurf Patch 2912)
#include "sys/defs.h"
layout(location=0) varying vec2 tc;
layout(location=1) varying vec4 vc;
#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	vc = v_colour;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec4 t = texture2D(s_t0, tc);
	float a = clamp(vc.a, 0.0, 1.0);
	float pa = t.a * a;
	vec3 c = pow(clamp(t.rgb * vc.rgb, 0.0, 1.0), vec3(2.2)) * (arg_OB * pa * (1.0 + arg_OB * arg_ADDSELF * a));
	float m = dot(c, vec3(0.3, 0.59, 0.11));
	float k = (pow(0.325 * (1.0 - pa) + m, 0.4545) - pow(m, 0.4545)) / 0.6;
	gl_FragColor = vec4(pow(c, vec3(0.4545)), 1.0 - k);
}
#endif
