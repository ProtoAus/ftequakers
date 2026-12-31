!!samps 2
// P2403: one glow image, before colour correction and display controls.
varying vec2 uv;
#ifdef VERTEX_SHADER
attribute vec2 v_texcoord;
void main()
{
	uv = vec2(v_texcoord.x, 1.0 - v_texcoord.y);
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
