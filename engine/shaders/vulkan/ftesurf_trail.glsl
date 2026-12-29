!!argb SOFT=false
#include "sys/defs.h"

// cl_ptrail.qc's two ribbons on Vulkan, same maths: PTrail_Shader's (a one-pixel smooth edge) and with #SOFT
// PTrail_BattleShader's (soft across its width). A ribbon thinner than a pixel fades by its width.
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
	float dt = max(fwidth(tc.y), 0.000001);
	float x = 1.0 - abs(tc.y * 2.0 - 1.0);
	float a = arg_SOFT ? smoothstep(0.0, 1.0, x) : clamp(x * 0.5 / dt, 0.0, 1.0);
	a *= min(1.0 / dt, 1.0);
	if (a <= 0.0)
		discard;
	gl_FragColor = vec4(vc.rgb, vc.a * a);
}
#endif
