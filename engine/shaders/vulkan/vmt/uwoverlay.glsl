!!samps screen=0 bump=1
!!arg3f refrtint=1.0 1.0 1.0
!!argf reframount=2.0
!!arg3f refrsine=0.0 0.0 0.0
!!arg2f scroll=0.0 0.0
!!argb blur=false
#include "sys/defs.h"
#include "sys/surf_water.h"
layout(location=0) varying vec2 tc;
#ifdef VERTEX_SHADER
void main()
{
	gl_Position = ftetransform();
	tc = v_texcoord;
}
#endif
#ifdef FRAGMENT_SHADER
// The GL reference addresses its scene FBO bottom-up, but leaves the
// material normal map in image order. Flip the final scene sample, not
// just the base UV: distortion also changes Y.
vec3 sampleScene(vec2 gluv)
{
	return texture2D(s_screen, vec2(gluv.x, 1.0 - gluv.y)).rgb;
}

void main()
{
	vec4 nrm = texture2D(s_bump, tc + e_time * arg_scroll);
	vec2 tn = vec2(nrm.r, 1.0 - nrm.g) * 2.0 - 1.0;
	float amount = arg_reframount;
	if (arg_refrsine.z > 0.0)
		amount = mix(arg_refrsine.x, arg_refrsine.y, sin(6.2831853 * e_time / arg_refrsine.z) * 0.5 + 0.5);
	vec2 uv = vec2(tc.x, 1.0 - tc.y) + tn * (nrm.a * amount);
	vec3 rgb;
	if (arg_blur)
		rgb = surf_screen_soft_in(s_screen, vec2(uv.x, 1.0 - uv.y), vec4(0.0, 0.0, 1.0, 1.0));	// P3044
	else
		rgb = sampleScene(uv);
	gl_FragColor = vec4(rgb * arg_refrtint, 1.0);
}
#endif
