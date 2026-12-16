!!samps 1
// P2403: separable quarter-size glow. Both axes use inverse WIDTH, as
// in Source's PC blur; apply the map's scale only in the vertical pass.
varying vec2 uv;
#ifdef VERTEX_SHADER
attribute vec2 v_texcoord;
void main()
{
	uv = v_texcoord;
	gl_Position = ftetransform();
}
#endif
#ifdef FRAGMENT_SHADER
uniform vec3 e_glowmod;
vec3 neighbours(float radius)
{
	vec2 delta = e_glowmod.xy * radius;
	return texture2D(s_t0, uv + delta).rgb + texture2D(s_t0, uv - delta).rgb;
}
void main()
{
	vec3 glow = texture2D(s_t0, uv).rgb * 0.2013;
	glow += neighbours(1.3366) * 0.2185 + neighbours(3.4295) * 0.0821;
	glow += neighbours(5.4264) * 0.0461 + neighbours(7.4359) * 0.0262;
	glow += neighbours(9.4436) * 0.0162 + neighbours(11.4401) * 0.0102;
	gl_FragColor = vec4(glow * e_glowmod.z, 1.0);
}
#endif
