!!samps glow=0 mask=1
#include "sys/defs.h"

// The inventory aura's composite (WOS cl_inventory.qc aura_comp): the blurred mask, added around the sharp one.
// A shader-level program with two passes: pass 0 (the blur, blendfunc gl_one gl_one) and pass 1 (the mask).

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
	float g = texture2D(s_glow, tc).r;
	float m = texture2D(s_mask, tc).r;
	float a = clamp(g * 2.5, 0.0, 1.0) * (1.0 - m) * vc.a;
	gl_FragColor = vec4(vc.rgb * a, 1.0);
}
#endif
