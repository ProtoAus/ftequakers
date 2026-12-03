!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps diffuse
!!argb masklt=false
!!argf mask=0.5
!!argb halflambert=false
!!argf alpha=1.0

// Basic Source model path: diffuse, static instance bake, directional light,
// half-Lambert and alpha cutout. Advanced VMT effects are not ported here.
#include "sys/defs.h"
#include "sys/fog.h"

layout(location=0) varying vec2 basetc;
layout(location=1) varying vec3 lighting;
#ifdef VMT_SOURCE_SHADOW
#include "sys/sourceshadow.h"
layout(location=2) varying vec3 shadowpos;
layout(location=3) varying vec3 directional;
#endif

#ifdef VERTEX_SHADER
void main()
{
	gl_Position = ftetransform();
	basetc = v_texcoord;
	float d = dot(v_normal, e_light_dir);
	float lambert = max(d, 0.0);
	if (arg_halflambert)
	{
		float h = clamp(d * 0.5 + 0.5, 0.0, 1.0);
		lambert = h * h;
	}
	vec3 directed = lambert * e_light_mul;
	lighting = max(vec3(0.0), e_light_ambient + directed) * v_colour.rgb;
#ifdef VMT_SOURCE_SHADOW
	shadowpos = SourceShadowPosition(v_position);
	directional = min(lighting, max(directed, vec3(0.0)) * v_colour.rgb);
#endif
}
#endif

#ifdef FRAGMENT_SHADER
void main()
{
	vec4 base = texture2D(s_diffuse, basetc);
	if (arg_masklt && base.a < arg_mask)
		discard;
	vec3 shaded = lighting;
#ifdef VMT_SOURCE_SHADOW
	if (w_source_shadow.x > 0.0)
	{
		float lit = SourceShadowVisibility(shadowpos);
		if (w_source_shadow.w != 0.0)
		{
			gl_FragColor = vec4(vec3(lit), base.a * e_colourident.a * arg_alpha);
			return;
		}
		// The currently folded directional term is not a dedicated sun
		// channel. Preserve the ambient floor; don't darken the full bake.
		shaded -= directional * (1.0 - lit);
	}
#endif
	gl_FragColor = fog4(vec4(base.rgb * shaded * e_colourident.rgb, base.a * e_colourident.a * arg_alpha));
}
#endif
