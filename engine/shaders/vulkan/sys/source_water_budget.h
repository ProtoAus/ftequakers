// Body of vmt/waterbudget and vmt/waterbudgetanim (plugins/hl2/glsl/vmt/waterbudget.glsl): capture-free water.
// hl2_water 4's top-level program, and $forcecheap's opaque pass (#CHEAPOPAQUE).
// The includer declares the header lines; WATER_BUDGET_ANIM adds s_bumpanim (P867 AnimatedTexture frames).
layout(location=0) varying vec2 tc;
layout(location=1) varying vec3 eye;
layout(location=2) varying vec3 geometricnormal;
layout(location=3) varying mat3 tangenttoworld;

#ifdef VERTEX_SHADER
void main()
{
	gl_Position = ftetransform();
	tc = v_texcoord;
	eye = (m_model * vec4(e_eyepos - v_position, 0.0)).xyz;
	geometricnormal = normalize((m_model * vec4(v_normal, 0.0)).xyz);
	// FTE stores the opposite Source T direction; preserve normal-map handedness.
	tangenttoworld = mat3(
		normalize((m_model * vec4(v_svector, 0.0)).xyz),
		-normalize((m_model * vec4(v_tvector, 0.0)).xyz),
		geometricnormal);
}
#endif

#ifdef FRAGMENT_SHADER
#include "sys/surf_surfaces.h"
#include "sys/surf_water.h"
void main()
{
#ifdef WATER_BUDGET_ANIM
	// A frame array that did not load (0 layers) falls back to the normal map, as GL.
	int bumplayers = textureSize(s_bumpanim, 0).z;
	float bumplayer = bumplayers > 0 ? floor(mod(e_time * arg_cheapanim, float(bumplayers))) : 0.0;
#define CHEAPBUMP(uv) (bumplayers > 0 ? texture(s_bumpanim, vec3(uv, bumplayer)) : texture2D(s_normalmap, uv))
#else
#define CHEAPBUMP(uv) texture2D(s_normalmap, uv)
#endif
	vec3 normal = normalize(geometricnormal);
	if (BUMP)
	{
		// No $bumptransform scroll here: only the expensive water moves by that.
		vec2 ntc = tc * arg_txscale1;
		vec3 n = CHEAPBUMP(ntc).xyz * 2.0 - 1.0;
		if (arg_multitexture)
		{
			vec2 broad, middle;	// P3044; the material's scroll moves the place that is read
			surf_ripple_places(ntc, -e_time * arg_scroll1, -e_time * arg_scroll2, broad, middle);
			vec3 n1 = CHEAPBUMP(broad).xyz * 2.0 - 1.0;
			vec3 n2 = CHEAPBUMP(middle).xyz * 2.0 - 1.0;
			n = (n + n1 + n2) / 3.0;
		}
		normal = normalize(tangenttoworld * normalize(n));
	}
	vec3 viewdir = normalize(eye);
	if (dot(normal, viewdir) < 0.0)
		normal = -normal;
	if (arg_cheapopaque)
	{
		// Opaque, from the fog colour to the cubemap by the angle, or by $reflectblendfactor under $nofresnel.
		vec3 cheap = arg_fogtint;
		if (REFLECTCUBEMASK)
		{
			float f = arg_nofresnel ? arg_reflectblend : surf_water_mirror(-viewdir, normal);
			cheap = mix(cheap, textureCube(s_reflectcube, reflect(-viewdir, normal)).rgb * arg_tint_refl, f);
		}
		gl_FragColor = vec4(fog3(cheap), 1.0);
		return;
	}
	float fresnel = 0.05 + 0.95 * pow(1.0 - clamp(dot(normal, viewdir), 0.0, 1.0), 5.0);
	// Mild surface shading keeps normals visible even without a loaded cubemap.
	float shade = 0.9 + 0.1 * max(dot(normal, normalize(vec3(0.3, -0.4, 0.85))), 0.0);
	vec3 colour = arg_fogtint * shade;
	float alpha = arg_alpha;
	if (REFLECTCUBEMASK)
	{
		vec3 reflected = textureCube(s_reflectcube, reflect(-viewdir, normal)).rgb * arg_tint_refl;
		// A baked cube can have dark faces unrelated to the live sky: keep the body colour at grazing angles.
		colour = mix(colour, reflected, 0.65 * fresnel);
		alpha = mix(alpha, 0.90, fresnel);
	}
	// Scene fog affects colour, not the authored/translucent coverage.
	gl_FragColor = vec4(fog3(colour), alpha);
}
#endif
