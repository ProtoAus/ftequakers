!!permu FOG
!!permu SKELETAL
!!argi STYLE=0
!!argi EDIT=0
!!argf UVS=1.0
!!argf WEARS=1.0
!!argf ENV=0.2
!!argi NORMAL=0
!!argb NOPAINT=false
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps t0=0 t1=1 t2=2 t3=3 t4=4 t5=5 t6=6 t7=7 t8=8 t9=9 envcube:Cube=10
#define KIT_SETTINGS
#include "sys/defs.h"
#include "sys/fog.h"

// Workshop weapon and knife finishes (P2702). WOS ftesurf/glsl/weapon_catalog.glsl is the original and has the notes;
// change both. cl_paintkit.qc PK_Shader names the arguments and the 11 maps. The live cvars are this block, at the light
// block's binding (vk_backend.c VKBE_KitUniforms fills it, in this order).
layout(std140, binding=1) uniform kitblock
{
	vec4 kit_state;		// cl_wkit_state: wear, seed
	vec4 kit_opts3;
	vec4 kit_opts4;
	vec4 kit_place;
	vec4 kit_col[4];
	vec4 kit_editor;	// cl_wshop_x, _y, _rotation, _scale
	vec4 kit_tint;		// cl_wshop_tint
};

layout(location=0) varying vec2 kit_uv;
layout(location=1) varying vec3 kit_normal;
layout(location=2) varying vec3 kit_s;
layout(location=3) varying vec3 kit_t;
layout(location=4) varying vec3 kit_eye;
#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main()
{
	vec3 w, n, s, t;
	gl_Position = skeletaltransform_wnst(w, n, s, t);
	kit_uv = v_texcoord;
	kit_normal = n;
	kit_s = s;
	kit_t = t;
	kit_eye = e_eyepos - w;
}
#endif
#ifdef FRAGMENT_SHADER

float kit_sample(float seed, float stream)
{
	return mod(seed * (313.0 + 112.0 * stream) + 233.0 * stream, 1009.0) / 1009.0;
}
vec3 kit_palette(vec3 w)
{
	return mix(mix(mix(kit_col[0].rgb, kit_col[1].rgb, w.r), kit_col[2].rgb, w.g), kit_col[3].rgb, w.b) / 255.0;
}
void main()
{
	vec4 basetex = texture2D(s_t0, kit_uv);   // alpha: stock phong mask ($basemapalphaphongmask)
	vec4 mask = texture2D(s_t2, kit_uv);
	vec4 ao = texture2D(s_t3, kit_uv);
	vec3 posmap = texture2D(s_t4, kit_uv).rgb;
	vec3 surface = texture2D(s_t5, kit_uv).rgb;
	float seed = floor(clamp(kit_state.y, 0.0, 1000.0));
	// Seeded offset/rotation from CS:GO's random stream (cl_paintkit.qc PK_Place).
	vec2 shift = kit_place.xy;
	float angle = kit_place.z;
	float scale = kit_opts3.z * arg_UVS;
	float wear = clamp(kit_state.x, 0.0, 1.0);
	vec2 uv = kit_uv;
	if (arg_STYLE == 3 || arg_STYLE == 6)	// Use authored model positions for projected spray and airbrush styles.
		uv = mix(kit_uv, posmap.xz, 0.70);
	if (arg_EDIT == 1)
	{
		shift += clamp(kit_editor.xy, -1.0, 1.0);
		angle += clamp(kit_editor.z, -180.0, 180.0);
		scale *= clamp(kit_editor.w, 0.25, 4.0);
	}
	angle = radians(angle);
	// Source texture transform: uv' = R(angle) * scale * (uv - 0.5) + 0.5 + offset.
	mat2 rotation = mat2(cos(angle), sin(angle), -sin(angle), cos(angle));
	vec2 patternuv = rotation * (uv - 0.5) * scale + 0.5 + shift;
	vec3 pattern = texture2D(s_t1, patternuv).rgb;
	vec3 paint;
	if (arg_STYLE == 1 || arg_STYLE == 4)
		paint = kit_palette(mask.gba);
	else if (arg_STYLE == 8)
	{
		// Patina: the metal tints under a neutral pattern, a coloured one's own hues (GL's note).
		float sat = max(pattern.r, max(pattern.g, pattern.b)) - min(pattern.r, min(pattern.g, pattern.b));
		paint = mix(kit_palette(pattern), pattern, smoothstep(0.08, 0.25, sat));
	}
	else if (arg_STYLE == 7 || arg_STYLE == 9)
		paint = pattern;
	else
		paint = kit_palette(pattern);
	if (arg_EDIT == 1)
	{
		float tint = clamp(kit_tint.x, -1.0, 1.0);
		paint *= vec3(1.0 + 0.55 * tint, 1.0, 1.0 - 0.55 * tint);
	}
	vec2 wearuv = kit_uv * arg_WEARS + vec2(kit_sample(seed, 4.0), kit_sample(seed, 5.0));
	float weartex = texture2D(s_t6, wearuv).r;
	float grunge = texture2D(s_t7, kit_uv * arg_WEARS + shift).r;
	float edge = clamp(max(surface.r, ao.g * 0.75), 0.0, 1.0);
	float abrasion = smoothstep(0.70, 0.84, weartex * 0.43 + edge * 0.30 + grunge * 0.11 + wear * 0.82);
	float coverage = 1.0 - abrasion;
	if (arg_NOPAINT)
		coverage = 0.0;   // the stock material (Original), lit and reflected like a painted one
	else if (arg_STYLE != 7 && arg_STYLE != 9)
		coverage *= mask.r;
	vec3 albedo = mix(basetex.rgb, paint * mix(0.65, 1.18, ao.r) * mix(0.78, 1.08, grunge), coverage);

	vec3 n = normalize(kit_normal);
	if (arg_NORMAL == 1)
	{
		vec3 tn = texture2D(s_t9, patternuv).xyz * 2.0 - 1.0;
		tn = normalize(mix(vec3(0.0, 0.0, 1.0), tn, coverage));   // worn-through metal is flat
		if (dot(kit_s, kit_s) > 1e-8 && dot(kit_t, kit_t) > 1e-8)   // no tangents: keep the vertex normal
			n = normalize(tn.x * normalize(kit_s) + tn.y * normalize(kit_t) + tn.z * n);
	}
	// Lit like defaultskin (the hands): ambient plus the directional term, the shade side softened.
	float d = dot(n, e_light_dir);
	if (d < 0.0)
		d *= 13.0 / 44.0;
	vec3 light = e_light_ambient + d * e_light_mul;
	vec3 v = normalize(kit_eye);
	// A viewmodel's light_dir can be zero: normalizing it gave NaN (black). No direction, no highlight.
	float ll = dot(e_light_dir, e_light_dir);
	vec3 h = normalize((ll > 1e-8 ? e_light_dir * inversesqrt(ll) : n) + v);
	// Bare metal: the stock exponent map (Source 1 + 149 * r) and base alpha mask; paint: the kit's phong.
	float exponent = mix(1.0 + 149.0 * texture2D(s_t8, kit_uv).r, kit_opts4.y, coverage);
	float specmask = mix(basetex.a, kit_opts4.z / 255.0, coverage);
	vec3 spec = pow(max(dot(n, h), 0.0), max(exponent, 1.0)) * specmask * max(e_light_mul, vec3(0.0)) * step(1e-8, ll);
	// The batch's nearest env_cubemap ($reflectcube); stock $envmaptint with $envmapfresnel, more on anodized metal.
	float fresnel = 0.2 + 0.8 * pow(1.0 - clamp(dot(n, v), 0.0, 1.0), 3.0);
	vec3 r = (m_model * vec4(reflect(-v, n), 0.0)).xyz;
	vec3 env = textureCube(s_envcube, r).rgb * fresnel;
	vec3 envtint;
	if (arg_STYLE == 4 || arg_STYLE == 5 || arg_STYLE == 6)
		envtint = mix(vec3(arg_ENV), sqrt(max(paint, vec3(0.0))) * 0.6, coverage);
	else
		envtint = vec3(arg_ENV) * (1.0 - coverage * 0.8);
	vec3 col = albedo * light * e_colourident.rgb + spec + env * envtint;
	gl_FragColor = fog4(vec4(col, 1.0));
}
#endif
