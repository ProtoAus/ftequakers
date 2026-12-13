!!ver 110
!!permu FOG
!!samps diffuse
!!cvarf hl2_detail_dist

#include "sys/defs.h"

//FTESurf Patch 1038: Source detail props (detailobjectsystem.cpp), one rigid mesh per cell built by
//mod_vbsp.c VBSP_DetailBuild.  v_normal carries the billboard: x along the viewer's horizontal right,
//y up, z 1 when fully screen-aligned (orientation 1); 0,0,0 for a sprite or shape the map fixed in
//place, whose corner is already in v_position.
//MAXD/FADE are cl_detaildist/cl_detailfade after env_detail_controller, both times hl2_detail_dist (P2308,
//live): alpha falls off in squared distance from (MAXD-FADE)^2 to MAXD^2. Coverage, so cells need no
//back-to-front sort: alpha-to-coverage under MSAA, else a screen-space dither (P2308: the dither drew
//every soft grass edge as a stipple at full resolution). An explicitly translucent atlas contributes
//sampled opacity; authored cutouts still test at MASK.
#ifndef MAXD
#define MAXD 1200.0
#endif
#ifndef FADE
#define FADE 400.0
#endif
#if !defined(TEXOPACITY) || defined(MASK)
#define DETAIL_MASKED
#ifndef MASK
#define MASK 0.5
#endif
#endif

#include "sys/fog.h"

varying vec2 tex_c;
varying vec4 vex_color;
uniform float cvar_hl2_detail_dist;

#ifdef VERTEX_SHADER
void main ()
{
	vec3 pos = v_position.xyz;
	vec3 d = e_eyepos - pos;	//the cell entity sits at the origin, so model space is world space
	if (v_normal.x != 0.0 || v_normal.y != 0.0)
	{
		float hl = length(d.xy);
		vec3 right = (hl > 0.001) ? vec3(-d.y, d.x, 0.0) / hl : vec3(0.0, 1.0, 0.0);
		vec3 up = vec3(0.0, 0.0, 1.0);
		if (v_normal.z > 0.5)
			up = normalize(cross(normalize(d), right));
		pos += right * v_normal.x + up * v_normal.y;
	}
	float k = clamp(cvar_hl2_detail_dist, 0.25, 8.0);	//mod_vbsp.c VBSP_DetailDraw culls with the same clamp
	float far2 = float(MAXD) * k * float(MAXD) * k;
	float near = max(float(MAXD) - float(FADE), 0.0) * k;
	vex_color = v_colour;
	vex_color.a = clamp((far2 - dot(d, d)) / max(far2 - near * near, 1.0), 0.0, 1.0);
	tex_c = v_texcoord;
	gl_Position = m_modelviewprojection * vec4(pos, 1.0);
}
#endif

#ifdef FRAGMENT_SHADER
void main ()
{
	vec4 c = texture2D(s_diffuse, tex_c);
#ifdef DETAIL_MASKED
#ifdef FTE_ALPHACOVERAGE	// FTESurf Patch 1262, as vmt/lightmapped
	float a2c = (c.a - float(MASK)) / max(fwidth(c.a), 0.0001) + 0.5;
	if (e_alphacoverage > 0.0 ? a2c <= 0.0 : c.a < float(MASK))
		discard;
#else
	if (c.a < float(MASK))
		discard;
#endif
#endif
	float coverage = vex_color.a;
#ifdef TEXOPACITY
	coverage *= c.a;
#endif
#ifdef FTE_ALPHACOVERAGE
	if (e_alphacoverage > 0.0)
	{
		if (coverage <= 0.0)
			discard;
	}
	else
#endif
	//One threshold for opacity and distance so both attenuate coverage independently.
	if (coverage < 1.0 && coverage <= fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))))
		discard;
	gl_FragColor = fog4(vec4(c.rgb * vex_color.rgb, 1.0));
#ifdef FTE_ALPHACOVERAGE
	if (e_alphacoverage > 0.0)
#ifdef DETAIL_MASKED
		gl_FragColor.a = min(a2c, 1.0) * coverage;
#else
		gl_FragColor.a = coverage;
#endif
#endif
}
#endif
