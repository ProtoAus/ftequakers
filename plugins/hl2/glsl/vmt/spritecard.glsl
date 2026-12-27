!!ver 110
!!samps img=0
//Source's SpriteCard with $addself (FTESurf Patch 2912): the texture premultiplied by its alpha and the
//particle's, times $overbrightfactor, then added to itself (spritecard_ps2x's ADDSELF), drawn ONE /
//ONE_MINUS_SRC_ALPHA with no fog. Source sums that in linear light; this writes the sum's own encoding and
//the destination factor that is exact on black and on a 0.6 grey, as ftesurf_flame does (cl_emit.qc).
#ifndef OB
#define OB 1.0
#endif
#ifndef ADDSELF
#define ADDSELF 1.0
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
	vec4 t = texture2D(s_img, tc);
	float a = clamp(vc.a, 0.0, 1.0);
	float pa = t.a * a;
	vec3 c = pow(clamp(t.rgb * vc.rgb, 0.0, 1.0), vec3(2.2)) * (float(OB) * pa * (1.0 + float(OB) * float(ADDSELF) * a));
	float m = dot(c, vec3(0.3, 0.59, 0.11));
	float k = (pow(0.325 * (1.0 - pa) + m, 0.4545) - pow(m, 0.4545)) / 0.6;
	gl_FragColor = vec4(pow(c, vec3(0.4545)), 1.0 - k);
}
#endif
