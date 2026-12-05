#include "sys/defs.h"

// FTESurf Patch 331: ordered-dither fill for debug geometry (WOS ftesurf/glsl/ftesurf_ditherfill.glsl).
// Colour and coverage are v_colour. GL needs `!!fixed` for that; VK program passes always run
// BE_GenerateColourMods (vk_backend.c, per-pass program path). gl_FragCoord is top-origin here,
// which only shifts the screen-locked Bayer pattern. No fog, no light.

layout(location=0) varying vec4 vc;

#ifdef VERTEX_SHADER
void main ()
{
	vc = v_colour;
	gl_Position = ftetransform();
}
#endif

#ifdef FRAGMENT_SHADER
// The 2x2 Bayer cell [[0,2],[3,1]] and the 4x4 from M2n = [[4Mn, 4Mn+2],[4Mn+3, 4Mn+1]].
float b2 (float x, float y)
{
	return mod(2.0*x + 3.0*y, 4.0);
}

float bayer4 (vec2 p)
{
	float lo = b2(mod(p.x, 2.0), mod(p.y, 2.0));
	float hi = b2(mod(floor(p.x*0.5), 2.0), mod(floor(p.y*0.5), 2.0));
	return (4.0*lo + hi + 0.5) * (1.0/16.0);
}

void main ()
{
	if (vc.a < bayer4(gl_FragCoord.xy))
		discard;

	gl_FragColor = vec4(vc.rgb, 1.0);
}
#endif
