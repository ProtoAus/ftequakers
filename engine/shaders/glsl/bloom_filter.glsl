!!cvarv r_bloom_filter
!!cvardf r_bloom_luma=1
!!samps 1
//the bloom filter
//filter out any texels which are not to bloom

varying vec2 tc;

#ifdef VERTEX_SHADER
attribute vec2 v_texcoord;
void main ()
{
	tc = v_texcoord;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
uniform vec3 cvar_r_bloom_filter;
void main ()
{
#if r_bloom_luma
	//FTESurf Patch 1912: by brightness, keeping the hue: a per-channel cut kept a warm grey sky's red and green and
	//dropped its blue, so bloom glowed yellow round a white sun (bhop_canals save 49)
	vec3 c = texture2D(s_t0, tc).rgb;
	float t = dot(cvar_r_bloom_filter, vec3(1.0/3.0));
	float l = dot(c, vec3(0.2126, 0.7152, 0.0722));
	gl_FragColor.rgb = c * (max(l - t, 0.0) / ((1.0 - t) * max(l, 0.0001)));
#else
	gl_FragColor.rgb = (texture2D(s_t0, tc).rgb - cvar_r_bloom_filter)/(1.0-cvar_r_bloom_filter);
#endif
}
#endif
