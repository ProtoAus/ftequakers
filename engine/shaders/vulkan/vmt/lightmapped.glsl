!!permu FOG
!!cvarb r_fog_exp2=1
!!cvarb r_fog_linear=0
!!samps diffuse lightmap sunvis
!!argb nofog=false
!!argb masklt=false
!!argf mask=0.5
!!argf alpha=1.0
!!arg3f color=1.0 1.0 1.0
!!argb vertexalpha=false
!!argb vertexcol=false

#include "sys/defs.h"
#define SOURCE_RADIAL_FOG
#include "sys/fog.h"

layout(location=0) varying vec2 basetc;
layout(location=1) varying vec2 lmtc;
layout(location=2) varying vec4 vertex;

#ifdef VERTEX_SHADER
void main()
{
	gl_Position = ftetransform();
	basetc = v_texcoord;
	lmtc = v_lmcoord;
	vertex = v_colour;
}
#endif

#ifdef FRAGMENT_SHADER
void main()
{
	vec4 base = texture2D(s_diffuse, basetc);
	if (arg_masklt && base.a < arg_mask)
		discard;
	if (arg_vertexcol)
		base.rgb *= vertex.rgb;
	if (arg_vertexalpha)
		base.a *= vertex.a;
	vec3 baked = texture2D(s_lightmap, lmtc).rgb * e_lmscale.rgb;
	if (dot(w_source_sunlm.rgb, vec3(1.0)) > 0.0)
	{
		// The Strata lightmap holds indirect light; the companion page
		// stores occlusion of the baked sun (white/no page adds nothing).
		// Match the GL lightmap's conversion before adding the direct term.
		vec3 k = max(e_lmscale.rgb / w_source_sunlm.w, vec3(1e-4));
		vec3 s = max(baked, vec3(0.0)) / k;
		vec3 linearLM = mix(s / 12.92, pow((s + 0.055) / 1.055, vec3(2.4)), step(0.04045, s));
		linearLM += w_source_sunlm.rgb * (1.0 - texture2D(s_sunvis, lmtc).r);
		baked = k * mix(12.92 * linearLM, 1.055 * pow(linearLM, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, linearLM));
	}
	vec3 rgb = base.rgb * baked * e_colourident.rgb * pow(max(arg_color, vec3(0.0)), vec3(1.0 / 2.2));
	gl_FragColor = vec4(arg_nofog ? rgb : fog3(rgb), base.a * e_colourident.a * arg_alpha);
}
#endif
