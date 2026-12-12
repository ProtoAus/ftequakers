!!ver 110
!!samps img=0

//FTESurf Patch 2283: cl_emit.qc's streak -- a particle system's trail or a map's rain tracer -- as Emit_StreakShader's
//inline glslprogram writes it, for a renderer that cannot compile inline GLSL (Vulkan refuses the block, and the pass
//then drew each streak's whole quad, unpremultiplied, as wide bright bars). Keep the two in step.
//APOW: the alpha power (1 for a trail, r_rainalphapow's 0.8 for a tracer); CORE: the streak's share of its quad's width
//(cl_emit.qc TRAIL_CORE, 1 / TRAIL_QUAD).
#ifndef APOW
#define APOW 1.0
#endif
#ifndef CORE
#define CORE 0.25
#endif

varying vec2 tc;
varying vec4 vc;
#ifdef VERTEX_SHADER
attribute vec2 v_texcoord;
attribute vec4 v_colour;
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
	//pw: the streak's width in pixels; d: this pixel's distance from its middle
	float u = (tc.y - 0.5) / float(CORE);
	float pw = float(CORE) / max(length(vec2(dFdx(tc.y), dFdy(tc.y))), 0.000001);
	float d = u * pw;
	float cov = clamp(min(d + 0.5, 0.5 * pw) - max(d - 0.5, -0.5 * pw), 0.0, 1.0);
	//narrower than two pixels, a pixel's middle is mostly outside the streak and the texture's edge is empty: take the
	//whole texture's mean (its 1x1 mip) instead
	vec4 t = mix(texture2D(s_img, vec2(0.5, tc.x), 8.0), texture2D(s_img, vec2(clamp(u + 0.5, 0.0, 1.0), tc.x)), clamp(pw - 1.0, 0.0, 1.0));
	//APOW: c_effects.cpp:430-436 scales a tracer's alpha by its width in pixels where that is under one, then raises it
	//to r_rainalphapow
	float m = min(pw, 1.0);
	float a = pow(clamp(vc.a * m, 0.0, 1.0), float(APOW)) / max(m, 0.0001) * t.a * cov;
	vec3 c = pow(vc.rgb * t.rgb, vec3(2.2)) * a;
	vec3 s = pow(c, vec3(0.4545));
	vec3 kk = pow(c + 1.0 - a, vec3(0.4545)) - s;
	float k = 0.5 * (max(kk.r, max(kk.g, kk.b)) + min(kk.r, min(kk.g, kk.b)));
	gl_FragColor = vec4(s, 1.0 - k);
}
#endif
