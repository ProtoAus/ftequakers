!!samps 2
#include "sys/defs.h"
// P2403: one glow image, before colour correction and display controls.
layout(location=0) varying vec2 uv;
#ifdef VERTEX_SHADER
void main()
{
	uv = v_texcoord;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec4 scene = texture2D(s_t0, uv);
	scene.rgb += texture2D(s_t1, uv).rgb;
	gl_FragColor = scene;
}
#endif
