!!ver 100-450
!!samps diffuse fullbright

//FTESurf Patch 1914: r_latewarp's composite (client/r_latewarp.c). s_diffuse is the finished scene, s_fullbright its
//depth (white when there is none). tc is where this pixel's view direction was drawn before the camera turned, tc0
//the pixel itself. The viewmodel turns with the camera, so it stays where it was drawn; where the turn would pull its
//pixels over scenery, the scenery comes from one step further along the turn (or, Patch 2278, where that is the weapon
//too, from this pixel as drawn). Patch 2278: the viewmodel is what lies
//nearer than e_latewarp.x (R_ViewmodelDepthLimit, ~0.667 on GL; 0 holds nothing) -- a fixed 1/3 held almost none of it,
//so the weapon was turned with the world and jumped back each frame.

varying vec2 numerator;
varying vec2 tc0;

#ifdef VERTEX_SHADER
attribute vec2 v_texcoord;
attribute vec2 v_lmcoord;
void main ()
{
	numerator = v_texcoord;
	tc0 = v_lmcoord;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
uniform vec4 e_latewarp;
void main ()
{
	// P2368: both terms are affine across the quad, their ratio is not. Divide here, not at mesh corners.
	float z = dot(e_latewarp.yzw, vec3(tc0, 1.0));
	// A ray behind the old camera has no source. Keep the last scene there instead of flipping a corner across the screen.
	vec2 tc = z > 0.001 ? clamp(numerator / z, 0.0, 1.0) : tc0;
	vec2 c = tc;
	if (texture2D(s_fullbright, tc0).r < e_latewarp.x)
		c = tc0;
	else if (texture2D(s_fullbright, tc).r < e_latewarp.x)
	{	//Patch 2278: one step further, unless that is the viewmodel too (a weapon wider than the turn): then the scenery as
		//drawn at this pixel, never a copy of the weapon
		vec2 f = tc + (tc - tc0);
		c = (texture2D(s_fullbright, f).r < e_latewarp.x) ? tc0 : f;
	}
	gl_FragColor = vec4(texture2D(s_diffuse, c).rgb, 1.0);
}
#endif
