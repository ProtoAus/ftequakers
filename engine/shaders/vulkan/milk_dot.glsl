!!argb BAR=false
!!argb FLAT=false
!!argb CLEAR=false
!!samps 1
#include "sys/defs.h"

// Patch 467 -- soft additive sprites drawn INTO the feedback frame (WOS ftesurf/glsl/milk_dot.glsl;
// MilkDrop's shapes and dot-mode waves).  The warp then smears them, so a mote becomes a
// streak and the menu highlight leaves a ghost when the selection moves.
// Colour arrives per vertex (R_PolygonVertex rgb, alpha); nothing is sampled.
//   default  round falloff over texcoords 0..1
//   #BAR     soft-edged capsule, for the highlight under a menu row
//   #FLAT    vertex colour as-is -- the menu's readability gradient
//   #CLEAR   transparent black, unblended -- wipes a panel's UI target

layout(location=0) varying vec2 tc;
layout(location=1) varying vec4 vc;

#ifdef VERTEX_SHADER
void main(void)
{
	tc = v_texcoord;
	vc = v_colour;
	gl_Position = ftetransform();
}
#endif

#ifdef FRAGMENT_SHADER
void main(void)
{
	vec2 d = tc * 2.0 - 1.0;
	if (arg_CLEAR)
	{
		gl_FragColor = vec4(0.0);
		return;
	}
	if (arg_FLAT)
	{
		// Plain vertex colour and alpha, for gradients (blendfunc blend).
		gl_FragColor = vc;
		return;
	}
	float a;
	if (arg_BAR)
		// texcoord .x runs along the bar, .y across; ends fade over the last 15%.
		a = (1.0 - smoothstep(0.70, 1.0, abs(d.x))) * exp(-d.y * d.y * 3.5);
	else
	{
		float r2 = dot(d, d);
		a = exp(-r2 * 5.0) * (1.0 - smoothstep(0.8, 1.0, r2));
	}
	gl_FragColor = vec4(vc.rgb * vc.a * a, 1.0);
}
#endif
