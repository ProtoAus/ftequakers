!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps 1
// #WATER=1 (hl2_water 3): whole-pixel Bayer cells, so alpha 1 keeps every sample; glass keeps GL's
// half-pixel-centre pattern.
!!argb water=false
#include "sys/defs.h"
#define SOURCE_RADIAL_FOG
#include "sys/fog.h"
layout(location=0) varying vec2 tc;
layout(location=1) varying vec4 colour;
#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	colour = v_colour;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
float cell(vec2 p) { return mod(2.0 * p.x + 3.0 * p.y, 4.0); }
void main()
{
	vec4 col = texture2D(s_t0, tc) * colour;
	vec2 p = arg_water ? floor(gl_FragCoord.xy) : gl_FragCoord.xy;
	float threshold = (4.0*cell(mod(p,2.0)) + cell(mod(floor(p/2.0),2.0)) + 0.5) / 16.0;
	if (col.a < threshold)
		discard;
	gl_FragColor = fog4(vec4(col.rgb, 1.0));
}
#endif
