!!samps img=0
!!argf APOW=1
!!argf CORE=0.25
#include "sys/defs.h"

//FTESurf Patch 2283: glsl/ftesurf_streak.glsl (cl_emit.qc's Emit_StreakShader) on Vulkan, which cannot compile the
//csprogs' inline glslprogram. The same math; APOW and CORE are specialisation constants (#APOW=0.8#CORE=0.25).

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
	float u = (tc.y - 0.5) / arg_CORE;
	float pw = arg_CORE / max(length(vec2(dFdx(tc.y), dFdy(tc.y))), 0.000001);
	float d = u * pw;
	float cov = clamp(min(d + 0.5, 0.5 * pw) - max(d - 0.5, -0.5 * pw), 0.0, 1.0);
	vec4 t = mix(texture2D(s_img, vec2(0.5, tc.x), 8.0), texture2D(s_img, vec2(clamp(u + 0.5, 0.0, 1.0), tc.x)), clamp(pw - 1.0, 0.0, 1.0));
	float m = min(pw, 1.0);
	float a = pow(clamp(vc.a * m, 0.0, 1.0), arg_APOW) / max(m, 0.0001) * t.a * cov;
	vec3 c = pow(vc.rgb * t.rgb, vec3(2.2)) * a;
	vec3 s = pow(c, vec3(0.4545));
	vec3 kk = pow(c + 1.0 - a, vec3(0.4545)) - s;
	float k = 0.5 * (max(kk.r, max(kk.g, kk.b)) + min(kk.r, min(kk.g, kk.b)));
	gl_FragColor = vec4(s, 1.0 - k);
}
#endif
