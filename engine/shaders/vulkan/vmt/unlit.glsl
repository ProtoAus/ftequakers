!!samps diffuse
!!permu FOG
!!permu SKELETAL
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!argb masklt=false
!!argb cutoutcoverage=1
!!argf mask=0.5
!!argb additive=false
!!argb vertexalpha=false
!!argb vertexcol=false
!!argb nofog=false
!!argf alpha=1.0
!!arg3f color=1.0 1.0 1.0
!!arg2f scroll=0.0 0.0
!!argi tints=0
#define SOURCE_TINTS
#include "sys/defs.h"
#include "sys/source_tints.h"
#include "sys/source_cutout.h"
#include "sys/fog.h"
layout(location=0) varying vec2 tc;
layout(location=1) varying vec4 vertex;
#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main()
{
	tc = v_texcoord + e_time * arg_scroll;
	vertex = v_colour;
	gl_Position = skeletaltransform();	// P2941: the unlit parts of a moving model
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec4 c = texture2D(s_diffuse, tc);
	float coverage = arg_masklt ? SourceCutoutCoverage(c.a, arg_mask) : -1.0;
	// Source scales unlit RGB by the exposure before applying fog or blending.
	c.rgb *= TINT_COLOR * e_colourident.rgb * e_unlit_exposure;
	c.a *= arg_alpha * e_colourident.a;
	if (arg_vertexcol) c.rgb *= vertex.rgb;
	if (arg_vertexalpha) c.a *= vertex.a;
	if (arg_nofog)
		gl_FragColor = c;
	else if (arg_additive)
		gl_FragColor = fog4additive(c);
	else
		gl_FragColor = vec4(fog3(c.rgb), c.a);
	if (coverage >= 0.0)
		gl_FragColor.a = coverage;
}
#endif
