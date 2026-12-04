!!samps screen=0 bump=1
!!arg3f refrtint=1.0 1.0 1.0
!!argf reframount=2.0
!!arg3f refrsine=0.0 0.0 0.0
!!arg2f scroll=0.0 0.0
!!argb blur=false
#include "sys/defs.h"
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
// just the base UV: distortion and the asymmetric blur taps also change Y.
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
	{
		const float b = 1.0 / 512.0, h = 0.5 / 512.0;
		rgb = sampleScene(uv - vec2(h)) * (4.0 / 9.0)
		    + (sampleScene(uv + vec2(b, -h)) + sampleScene(uv + vec2(-h, b))) * (2.0 / 9.0)
		    + sampleScene(uv + vec2(b)) * (1.0 / 9.0);
	}
	else
		rgb = sampleScene(uv);
	gl_FragColor = vec4(rgb * arg_refrtint, 1.0);
}
#endif
