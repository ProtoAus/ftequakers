!!samps img=0
#include "sys/defs.h"

// cl_emit.qc Emit_PrecipDefine: native func_precipitation type 3 sprites,
// not the Christmas event's separate ftesurf_snow flake model.
layout(location=0) varying vec2 tc;
layout(location=1) varying vec4 vc;
layout(location=2) varying float depth;
#ifdef VERTEX_SHADER
void main()
{
	tc = v_texcoord;
	vc = v_colour;
	gl_Position = ftetransform();
	// In a perspective view clip w is -view.z. Vulkan's y/z conversion
	// leaves it unchanged. Keep the fade per fragment, as on OpenGL.
	depth = gl_Position.w;
}
#endif
#ifdef FRAGMENT_SHADER
void main()
{
	vec4 t = texture2D(s_img, tc);
	float a = clamp(vc.a * t.a, 0.0, 1.0) * clamp((depth - 16.0) / 48.0, 0.0, 1.0);
	vec3 c = pow(vc.rgb * t.rgb, vec3(2.2)) * a;
	vec3 s = pow(c, vec3(0.4545));
	vec3 kk = pow(c + 1.0 - a, vec3(0.4545)) - s;
	float k = 0.5 * (max(kk.r, max(kk.g, kk.b)) + min(kk.r, min(kk.g, kk.b)));
	gl_FragColor = vec4(s, 1.0 - k);
}
#endif
