#include "sys/defs.h"

// Match the OpenGL paint material in cl_paint.qc: keep the projected shape
// fixed while moving it 0.125 units toward the eye, then antialias the rim.
layout(location=0) varying vec2 tc;
layout(location=1) varying vec4 vc;

#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	vc = v_colour;
	vec3 d = e_eyepos - v_position;
	float l = max(length(d), 0.001);
	vec4 proj = m_modelviewproj * vec4(v_position + d * (min(0.125, l * 0.25) / l), 1.0);
	proj.y *= -1.0;
	proj.z = (proj.z + proj.w) * 0.5;
	gl_Position = proj;
}
#endif

#ifdef FRAGMENT_SHADER
void main()
{
	float r = length(tc - vec2(0.5)) * 2.0;
	float a = clamp((1.0 - r) / max(fwidth(r), 0.000001), 0.0, 1.0);
	if (a <= 0.0) discard;
	gl_FragColor = vec4(vc.rgb, vc.a * a);
}
#endif
