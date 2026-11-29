!!ver 100-450
!!samps diffuse fullbright

//FTESurf Patch 1914: r_latewarp's composite (client/r_latewarp.c). s_diffuse is the finished scene, s_fullbright its
//depth (white when there is none). tc is where this pixel's view direction was drawn before the camera turned, tc0
//the pixel itself. The viewmodel was drawn into depth [0, 1/3] (gl_rmain.c's m_projection_view) and turns with the
//camera, so it stays where it was drawn; where the turn would pull its pixels over scenery, the scenery comes from
//one step further along the turn.

varying vec2 tc;
varying vec2 tc0;

#ifdef VERTEX_SHADER
attribute vec2 v_texcoord;
attribute vec2 v_lmcoord;
void main ()
{
	tc = v_texcoord;
	tc0 = v_lmcoord;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
#define VIEWMODEL_DEPTH 0.3333
void main ()
{
	vec2 c = tc;
	if (texture2D(s_fullbright, tc0).r < VIEWMODEL_DEPTH)
		c = tc0;
	else if (texture2D(s_fullbright, tc).r < VIEWMODEL_DEPTH)
		c = tc + (tc - tc0);
	gl_FragColor = vec4(texture2D(s_diffuse, c).rgb, 1.0);
}
#endif
