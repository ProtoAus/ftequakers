!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps diffuse
!!argf maxd=1200.0
!!argf fade=400.0
// A negative sentinel distinguishes a translucent atlas with no authored cutout.
!!argf mask=-1.0
!!argb texopacity=false
!!argb cutoutcoverage=1
#include "sys/defs.h"
#include "sys/fog.h"
#include "sys/source_cutout.h"

layout(location=0) varying vec2 tc;
layout(location=1) varying vec4 colour;
#ifdef VERTEX_SHADER
void main()
{
	vec3 pos = v_position;
	vec3 d = e_eyepos - pos;
	if (v_normal.x != 0.0 || v_normal.y != 0.0)
	{
		float h = length(d.xy);
		vec3 right = h > 0.001 ? vec3(-d.y, d.x, 0.0)/h : vec3(0.0, 1.0, 0.0);
		vec3 up = v_normal.z > 0.5 ? normalize(cross(normalize(d), right)) : vec3(0.0, 0.0, 1.0);
		pos += right * v_normal.x + up * v_normal.y;
	}
	float maxd = arg_maxd * w_vhvsun.w; // P2849: hl2_detail_dist, GL's P2308
	float far2 = maxd * maxd;
	float near = max(maxd - arg_fade * w_vhvsun.w, 0.0);
	colour = vec4(v_colour.rgb, clamp((far2-dot(d,d))/max(far2-near*near,1.0),0.0,1.0));
	tc = v_texcoord;
	gl_Position = m_modelviewproj * vec4(pos, 1.0);
	gl_Position.y = -gl_Position.y;
	gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec4 tex = texture2D(s_diffuse, tc);
	float cutout = 1.0;
	if (arg_mask >= 0.0 || !arg_texopacity)
		cutout = SourceCutoutCoverage(tex.a, arg_mask >= 0.0 ? arg_mask : 0.5);
	// Match GL's unsorted, depth-writing detail cells: authored translucency
	// and distance each attenuate coverage: the samples' under MSAA (P2849, GL's P2308), else a single dither test.
	float coverage = colour.a * (arg_texopacity ? tex.a : 1.0);
	if (source_alpha_to_coverage != 0)
	{
		if (coverage <= 0.0)
			discard;
	}
	else if (coverage < 1.0 && coverage <= fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))))
		discard;
	gl_FragColor = vec4(fog3(tex.rgb * colour.rgb), source_alpha_to_coverage != 0 ? cutout * coverage : 1.0);
}
#endif
