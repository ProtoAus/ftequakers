!!argf ZBASE=0
!!argf ZRANGE=1
!!argb GRASS=false
!!samps roof=0 snow=1
#include "sys/defs.h"

// P1327 snow cover (WOS ftesurf/glsl/ftesurf_snowcover_v3.glsl); cl_winter.qc names it
// ftesurf_snowcover_v3#usemods#ZBASE=..#ZRANGE=..[#GRASS=1]. #usemods is not needed: VK
// program passes always generate rgbgen exactvertex colours. VK has no e_colour; the QC
// colormod sets RF_FORCECOLOURMOD (pr_csqc.c), so e_colourident carries it.

layout(location=0) varying vec2 roofuv;
layout(location=1) varying vec2 snowuv;
layout(location=2) varying float height;
layout(location=3) varying vec3 maplight;
#ifdef VERTEX_SHADER
void main()
{
	roofuv = v_texcoord;
	snowuv = v_position.xy * (1.0 / 128.0);
	if (abs(v_normal.z) < 0.5)
		snowuv = abs(v_normal.x) > abs(v_normal.y) ? v_position.yz * (1.0 / 128.0) : v_position.xz * (1.0 / 128.0);
	height = v_position.z;
	maplight = v_colour.rgb;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	if (!arg_GRASS)
	{
		vec2 roofdata = texture2D(s_roof, roofuv).rg;
		float roof = arg_ZBASE + dot(roofdata, vec2(65280.0, 255.0)) * (arg_ZRANGE / 65535.0);
		if (height + 3.0 < roof) discard;
	}
	vec3 albedo = texture2D(s_snow, snowuv).rgb;
	gl_FragColor = vec4(albedo * maplight * e_colourident.rgb, 1.0);
}
#endif
