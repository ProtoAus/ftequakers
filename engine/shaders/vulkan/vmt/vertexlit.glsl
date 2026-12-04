!!permu FOG
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!cvarb hl2_fog_alphamul=false
!!cvarb hl2_lt_fold=1
!!samps diffuse
!!argb nofog=false
!!argb masklt=false
!!argb cutoutcoverage=1
!!argb linearblend=0
!!argf mask=0.5
!!argb halflambert=false
!!argf alpha=1.0
!!arg3f color=1.0 1.0 1.0

// Basic Source model path: diffuse, static instance bake, directional light,
// half-Lambert and alpha cutout. Advanced VMT effects are not ported here.
#include "sys/defs.h"
#include "sys/source_cutout.h"
#include "sys/source_linearblend.h"
#define SOURCE_RADIAL_FOG
#include "sys/fog.h"

layout(location=0) varying vec2 basetc;
layout(location=1) varying vec3 lighting;
#ifdef SOURCE_RIGID_INSTANCING
layout(location=4) flat varying vec4 instance_colour;
#ifdef VERTEX_SHADER
struct RigidProp
{
	mat4 mvp;
	vec4 ambient;
	vec4 direction;
	vec4 direct;
	vec4 colour;
	uvec4 bake; // x: RGBA8 element offset in the resident slab
};
layout(std140, binding=1) uniform rigid_props { RigidProp props[32]; };
layout(std430, binding=3) readonly buffer rigid_bake { uint baked_rgba[]; };
#endif
#else
#define instance_colour e_colourident
#endif
#ifdef VMT_SOURCE_SHADOW
#include "sys/sourceshadow.h"
layout(location=2) varying vec3 shadowpos;
layout(location=3) varying vec3 directional;
#endif

#ifdef VERTEX_SHADER
void main()
{
#ifdef SOURCE_RIGID_INSTANCING
	RigidProp prop = props[gl_InstanceIndex];
	vec4 clip = prop.mvp * vec4(v_position, 1.0);
	clip.y *= -1.0;
	clip.z = (clip.z + clip.w) * 0.5;
	gl_Position = clip;
	instance_colour = prop.colour;
	vec3 vertex_light = unpackUnorm4x8(baked_rgba[prop.bake.x + gl_VertexIndex]).rgb;
	vec3 ambient = prop.ambient.rgb, direction = prop.direction.rgb, direct = prop.direct.rgb;
#else
	gl_Position = ftetransform();
	vec3 vertex_light = v_colour.rgb;
	vec3 ambient = e_light_ambient, direction = e_light_dir, direct = e_light_mul;
#endif
	basetc = v_texcoord;
	float d = dot(normalize(v_normal), direction);
	float lambert = max(d, 0.0);
	// The Source ambient-cube fold solves the unlit and lit endpoints for
	// this ramp. Keep the material override for the legacy fold as on GL.
	if (arg_halflambert || cvar_hl2_lt_fold)
		lambert = max(d * 0.5 + 0.5, 0.0);
	vec3 directed = lambert * direct;
	lighting = max(vec3(0.0), ambient + directed) * vertex_light;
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
	float coverage = arg_masklt ? SourceCutoutCoverage(base.a, arg_mask) : -1.0;
	vec3 shaded = lighting;
#ifdef VMT_SOURCE_SHADOW
	if (w_source_shadow.x > 0.0)
	{
		float lit = SourceShadowVisibility(shadowpos);
		if (w_source_shadow.w != 0.0)
		{
			gl_FragColor = vec4(vec3(lit), coverage >= 0.0 ? coverage : base.a * e_colourident.a * arg_alpha);
			return;
		}
		// The currently folded directional term is not a dedicated sun
		// channel. Preserve the ambient floor; don't darken the full bake.
		shaded -= directional * (1.0 - lit);
	}
#endif
	// VertexLitGeneric authors its diffuse tint as a display-space multiplier.
	// Unlike LightmappedGeneric, this tint must not get another gamma conversion.
	vec4 col = vec4(base.rgb * arg_color * shaded * instance_colour.rgb, base.a * instance_colour.a * arg_alpha);
	// VertexLitGeneric blends with straight alpha. On opaque props the
	// base alpha can instead be a mask; it must not multiply the fogged RGB.
	if (!arg_nofog && cvar_hl2_fog_alphamul)
		col = fog4(col);
	if (coverage >= 0.0)
		col.a = coverage;
	col = SourceLinearBlend(col);
	if (!arg_nofog && !cvar_hl2_fog_alphamul)
		col.rgb = fog3(col.rgb);
	gl_FragColor = col;
}
#endif
