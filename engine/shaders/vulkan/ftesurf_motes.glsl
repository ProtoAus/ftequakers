!!argf GAIN=1
#include "sys/defs.h"

// cl_emit.qc Emit_MoteShader (func_dustmotes) on Vulkan, which compiles no inline glslprogram.
// Same maths. No modelview here: eye depth is clip w, and world units per pixel come from the
// eye-relative position's slope (the quad faces the camera, so that is eye x's slope). Relative to
// the eye, not the world origin: float steps far out would make the slope jitter.
layout(location=0) varying vec2 q;
layout(location=1) varying vec3 ev;
layout(location=2) varying vec3 mote;
layout(location=3) varying vec4 look;
layout(location=4) varying vec2 lim;
layout(location=5) varying float depth;
#ifdef VERTEX_SHADER
void main()
{
	vec2 k = floor(v_texcoord * 0.5);
	q = (v_texcoord - 2.0 * k) * 2.0 - 1.0;
	float fz = floor(k.y / 256.0);
	lim = vec2(k.x, fz);
	float cb = floor(v_colour.b / 65536.0);
	float cg = floor((v_colour.b - cb * 65536.0) / 256.0);
	look = vec4(v_colour.b - cb * 65536.0 - cg * 256.0, cg, cb, k.y - fz * 256.0) / 255.0;
	mote = v_colour.rga;
	ev = v_position - e_eyepos;
	gl_Position = ftetransform();
	depth = gl_Position.w;
}
#endif
#ifdef FRAGMENT_SHADER
float tap(vec2 t, float h)
{
	t = abs(t);
	return step(max(t.x, t.y), h) * clamp((1.17 - length(t) / h) / 0.92, 0.0, 1.0);
}
void main()
{
	float f = mote.z / mote.y;
	if (f >= 1.0 || depth >= lim.x || depth <= 0.0)
		discard;
	float a = look.a * mix(0.5 - 0.5 * cos(6.2831853 * f), clamp(min(mote.z, mote.y - mote.z) * 2.0, 0.0, 1.0), lim.y);
	a *= 1.0 - depth / lim.x;
	float wpp = length(dFdx(ev));
	float qpp = length(vec2(dFdx(q.x), dFdy(q.x)));
	float h = mote.x * depth / wpp;
	float he = max(h, 0.6);
	a *= (h * h) / (he * he);
	vec2 d = q / qpp;
	vec2 p = vec2(d.x - d.y, d.x + d.y) * 0.7071;
	a *= 0.25 * (tap(p + vec2(0.125, 0.375), he) + tap(p + vec2(-0.375, 0.125), he)
		+ tap(p + vec2(-0.125, -0.375), he) + tap(p + vec2(0.375, -0.125), he));
	vec3 c = pow(look.rgb, vec3(2.2)) * a * arg_GAIN;
	vec3 s = pow(c, vec3(0.4545));
	vec3 kk = pow(c + 1.0 - a, vec3(0.4545)) - s;
	float k = 0.5 * (max(kk.r, max(kk.g, kk.b)) + min(kk.r, min(kk.g, kk.b)));
	gl_FragColor = vec4(s, 1.0 - k);
}
#endif
