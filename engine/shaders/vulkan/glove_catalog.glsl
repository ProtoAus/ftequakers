!!permu FOG
!!permu SKELETAL
!!argi NORMAL=0
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps t0=0 t1=1 t2=2 t3=3 t4=4 t5=5 t6=6
#define KIT_SETTINGS
#include "sys/defs.h"
#include "sys/fog.h"

// Workshop gloves (P2702): WOS ftesurf/glsl/glove_catalog.glsl is the original and has the notes; change both.
// The block as in weapon_catalog.glsl.
layout(std140, binding=1) uniform kitblock
{
	vec4 kit_state;		// cl_gkit_state: wear, seed
	vec4 kit_opts[5];	// cl_gkit_opts3 to opts7
	vec4 kit_place;
	vec4 kit_col[8];
};

layout(location=0) varying vec2 glove_uv;
layout(location=1) varying vec3 glove_normal;
layout(location=2) varying vec3 glove_s;
layout(location=3) varying vec3 glove_t;
#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main()
{
	vec3 w, n, s, t;
	gl_Position = skeletaltransform_wnst(w, n, s, t);
	glove_uv = v_texcoord;
	glove_normal = n;
	glove_s = s;
	glove_t = t;
}
#endif
#ifdef FRAGMENT_SHADER

vec3 glove_palette(float i)
{
	return kit_col[int(clamp(ceil(i), 1.0, 8.0)) - 1].rgb;
}
vec3 pattern_palette(float index, vec3 fallback)
{
	return index > 0.0 ? glove_palette(index) : fallback;
}
void main()
{
	vec4 mask = texture2D(s_t0, glove_uv);
	vec3 ao = texture2D(s_t1, glove_uv).rgb;
	// In the inspected VTFs alpha contains eight separated palette values;
	// R/G/B are separate material area masks for texture scale and wear.
	float palette = min(8.0, floor(mask.a * 8.0) + 1.0);
	float detail_scale = mix(kit_opts[4].x, kit_opts[3].x, mask.r);
	detail_scale = mix(mix(detail_scale, kit_opts[3].y, mask.g), kit_opts[3].z, mask.b);
	vec2 detail_uv = glove_uv * detail_scale;
	vec3 grunge = texture2D(s_t2, glove_uv * kit_opts[2].y).rgb;
	float detail = texture2D(s_t3, detail_uv).r;
	vec3 paint = glove_palette(palette);
	if (kit_opts[2].z > 0.0 && palette == kit_opts[2].x)
	{
		// Seeded placement as for weapons (cl_paintkit.qc PK_Place).
		float angle = radians(kit_place.z);
		mat2 rot = mat2(cos(angle), sin(angle), -sin(angle), cos(angle));
		vec2 shift = kit_place.xy;
		vec3 p = texture2D(s_t4, rot * (glove_uv - 0.5) * kit_opts[0].z + 0.5 + shift).rgb;
		paint = mix(pattern_palette(kit_opts[1].x, paint), pattern_palette(kit_opts[1].y, paint), p.r);
		paint = mix(mix(paint, pattern_palette(kit_opts[1].z, paint), p.g), pattern_palette(kit_opts[4].y, paint), p.b);
	}
	float wear = clamp(kit_state.x, 0.0, 1.0);
	float worn = smoothstep(0.58, 0.94, 0.50 * grunge.r + 0.26 * ao.g + 0.65 * wear);
	vec3 n = normalize(glove_normal);
	vec3 tangent_detail = texture2D(s_t5, detail_uv).xyz * 2.0 - 1.0;
	if (arg_NORMAL == 1)
		tangent_detail += (texture2D(s_t6, glove_uv).xyz * 2.0 - 1.0) * 1.5;
	n = normalize(n + 0.2 * (tangent_detail.x * glove_s + tangent_detail.y * glove_t));
	// Lit like defaultskin (the bare hands beside it): ambient plus directional, shade side softened.
	float d = dot(n, e_light_dir);
	if (d < 0.0)
		d *= 13.0 / 44.0;
	vec3 light = (e_light_ambient + d * e_light_mul) * e_colourident.rgb;
	vec3 colour = mix(paint / 255.0, paint * (0.62 / 255.0) + vec3(0.08, 0.055, 0.033), worn);
	gl_FragColor = fog4(vec4(colour * mix(0.64, 1.25, detail) * mix(0.42, 1.0, ao.r) * light, 1.0));
}
#endif
