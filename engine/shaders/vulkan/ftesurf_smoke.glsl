!!samps img=0
!!argf FOUT=0.5
!!argf SFS=0.5
!!argf EFS=0.6
!!argf CELL=0.165
!!argf CF0=0
!!argf CF1=1
!!argf C1R=1
!!argf C1G=1
!!argf C1B=1
!!argf C2R=1
!!argf C2G=1
!!argf C2B=1
!!argf CER=1
!!argf CEG=1
!!argf CEB=1
!!argf VISTA=0
#include "sys/defs.h"

// cl_emit.qc Emit_SmokeShader (env_fire's smoke) on Vulkan. Same maths; the per-class #defines are
// specialisation constants (#FOUT=..#VISTA=1). ev is the eye-relative position (model space; GL's
// eye-space ev has the same length, and the same slope across a camera-facing quad).
layout(location=0) varying vec2 tc;
layout(location=1) varying vec4 vc;
layout(location=2) varying vec3 ev;
#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	vc = v_colour;
	ev = v_position - e_eyepos;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	float f = vc.a / vc.r;
	if (f >= 1.0)
		discard;
	vec4 t = texture2D(s_img, tc);
	float a = vc.b * smoothstep(0.0, 0.15, f) * (1.0 - smoothstep(arg_FOUT, 1.0, f)) * t.a;
	float l = length(ev);
	float rad = 0.5 * arg_CELL / max(length(vec2(dFdx(tc.x), dFdy(tc.x))), 0.000001) * length(dFdx(ev));
	float sf = 1.0 - clamp((rad - arg_SFS * l) / ((arg_EFS - arg_SFS) * l), 0.0, 1.0);
	a *= sf;
	vec3 texrgb = arg_VISTA > 0.5 ? vec3(0.321, 0.334, 0.349) : t.rgb;	// cl_smokesheet.qc SMV_GREY
	vec3 c1 = vec3(arg_C1R, arg_C1G, arg_C1B), c2 = vec3(arg_C2R, arg_C2G, arg_C2B), ce = vec3(arg_CER, arg_CEG, arg_CEB);
	vec3 c = pow(mix(mix(c1, c2, vc.g), ce, clamp((f - arg_CF0) / (arg_CF1 - arg_CF0), 0.0, 1.0)) * texrgb * sf, vec3(2.2)) * a;
	float ml = dot(c, vec3(0.3, 0.59, 0.11));
	float g = (1.0 - a) * 0.0474;
	float k = (pow(ml + 1.0 - a, 0.4545) - pow(ml + g, 0.4545)) / 0.75;
	gl_FragColor = vec4(max(pow(c + g, vec3(0.4545)) - 0.25 * k, 0.0), 1.0 - k);
}
#endif
