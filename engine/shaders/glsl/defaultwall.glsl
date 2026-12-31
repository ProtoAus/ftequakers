!!ver 100 450
!!permu TESS
!!permu DELUXE
!!permu FULLBRIGHT	//lumas rather than no lightmaps
!!permu FOG
!!permu LIGHTSTYLED
!!permu BUMP
!!permu SPECULAR
!!permu REFLECTCUBEMASK
!!permu FAKESHADOWS
!!cvardf r_glsl_offsetmapping_scale
!!cvardf r_glsl_emissive=1
!!cvardf r_glsl_pcf
!!cvardf r_tessellation_level=5
!!samps diffuse
!!samps !EIGHTBIT =FULLBRIGHT fullbright
!!samps !EIGHTBIT =BUMP normalmap
!!samps !EIGHTBIT =REFLECTCUBEMASK reflectmask reflectcube
//diffuse gives us alpha, and prevents dlight from bugging out when there's no diffuse.
!!samps =EIGHTBIT paletted 1
!!samps =SPECULAR specular
!!samps !VERTEXLIT lightmap
!!samps =LIGHTSTYLED lightmap1 lightmap2 lightmap3
!!samps =DELUXE deluxemap
!!samps =LIGHTSTYLED =DELUXE deluxemap1 deluxemap2 deluxemap3
!!samps =FAKESHADOWS shadowmap
!!samps =DETAIL upper
!!cvarf r_shadows_bias=0.5
!!cvarf r_shadows_worldbias=0
!!cvarf r_snowcover=0
!!cvar3f r_snowcover_slope=0.73 0.78

#if defined(ORM) || defined(SG)
    #define PBR
#endif

#include "sys/defs.h"

#ifndef EIGHTBIT
	#define SNOWCOVER	//FTESurf Patch 2287: floor snow, r_snowcover
#endif

//this is what normally draws all of your walls, even with rtlights disabled
//note that the '286' preset uses drawflat_walls instead.

#include "sys/fog.h"

#if !defined(TESS_CONTROL_SHADER)
	#if defined(OFFSETMAPPING) || defined(SPECULAR) || defined(REFLECTCUBEMASK) || defined(PBR)
		varying vec3 eyevector;
	#endif

	#if defined(REFLECTCUBEMASK) || defined(BUMPMODELSPACE)
		varying mat3 invsurface;
	#endif

	varying vec2 tc;
	#ifdef SNOWCOVER
		varying vec4 snoww;	//world position, world normal's z
	#endif
	#ifdef VERTEXLIT
		varying vec4 vc;
	#else
		#ifdef LIGHTSTYLED
			//we could use an offset, but that would still need to be per-surface which would break batches
			//fixme: merge attributes?
			varying vec2 lm0, lm1, lm2, lm3;
		#else
			varying vec2 lm0;
		#endif
	#endif

	#ifdef FAKESHADOWS	
		varying vec4 vtexprojcoord;
		#ifdef FAKESHADOWS_CASCADE
		varying vec3 shwpos;	//FTESurf Patch 1762: world position for the sun cascades on a Source map (sys/pcf.h CascadeShadowFilter)
		#endif
	#endif
#endif

#if defined(SNOWCOVER) && (defined(VERTEX_SHADER) || defined(TESS_EVALUATION_SHADER))
float snow_upz(vec3 n)
{	//a brush entity's normal through its rotation; decals' scene tris have none (0: no snow)
	vec3 wn = (m_model * vec4(n, 0.0)).xyz;
	float l2 = dot(wn, wn);
	return l2 > 0.0 ? wn.z * inversesqrt(l2) : 0.0;
}
#endif

#ifdef VERTEX_SHADER
#ifdef TESS
varying vec3 vertex, normal;
#endif
void main ()
{
#if defined(OFFSETMAPPING) || defined(SPECULAR) || defined(REFLECTCUBEMASK) || defined(PBR)
	vec3 eyeminusvertex = e_eyepos - v_position.xyz;
	eyevector.x = dot(eyeminusvertex, v_svector.xyz);
	eyevector.y = dot(eyeminusvertex, v_tvector.xyz);
	eyevector.z = dot(eyeminusvertex, v_normal.xyz);
#endif
#if defined(REFLECTCUBEMASK) || defined(BUMPMODELSPACE)
	invsurface = mat3(v_svector, v_tvector, v_normal);
#endif
	tc = v_texcoord;
#ifdef FLOWV
	tc.st += e_time * vec2(FLOWV);
#endif
#ifdef FLOW
	tc.s += e_time * -0.5;
#endif
#ifdef VERTEXLIT
	#ifdef LIGHTSTYLED
	//FIXME, only one colour.
	vc = v_colour * e_lmscale[0];
	#else
	vc = v_colour * e_lmscale;
	#endif
#else
	lm0 = v_lmcoord;
#ifdef LIGHTSTYLED
	lm1 = v_lmcoord2;
	lm2 = v_lmcoord3;
	lm3 = v_lmcoord4;
#endif
#endif

#ifdef TESS
	vertex = v_position;
	normal = v_normal;
#endif
#ifdef SNOWCOVER
	snoww = vec4((m_model * vec4(v_position.xyz, 1.0)).xyz, snow_upz(v_normal));
#endif

#ifdef FAKESHADOWS	
	gl_Position = ftetransform();
	vtexprojcoord = (l_cubematrix*vec4(v_position.xyz, 1.0));
	#ifdef FAKESHADOWS_CASCADE
	shwpos = (m_model*vec4(v_position.xyz, 1.0)).xyz;
	#endif
#else
	gl_Position = ftetransform();
#endif
}
#endif


#if defined(TESS_CONTROL_SHADER)
layout(vertices = 3) out;

in vec3 vertex[];
out vec3 t_vertex[];
in vec3 normal[];
out vec3 t_normal[];
#if defined(OFFSETMAPPING) || defined(SPECULAR) || defined(REFLECTCUBEMASK) || defined(PBR)
	in vec3 eyevector[];
	out vec3 t_eyevector[];
#endif
#ifdef REFLECTCUBEMASK
	in mat3 invsurface[];
	out mat3 t_invsurface[];
#endif
in vec2 tc[];
out vec2 t_tc[];
#ifdef VERTEXLIT
	in vec4 vc[];
	out vec4 t_vc[];
#else
	in vec2 lm0[];
	out vec2 t_lm0[];
	#ifdef LIGHTSTYLED
		in vec2 lm1[], lm2[], lm3[];
		out vec2 t_lm1[], t_lm2[], t_lm3[];
	#endif
#endif
void main()
{
	//the control shader needs to pass stuff through
#define id gl_InvocationID
	t_vertex[id] = vertex[id];
	t_normal[id] = normal[id];
	#ifdef REFLECTCUBEMASK
		t_invsurface[id] = invsurface[id];
	#endif
	t_tc[id] = tc[id];
	#ifdef VERTEXLIT
		t_vc[id] = vc[id];
	#else
		t_lm0[id] = lm0[id];
		#ifdef LIGHTSTYLED
			t_lm1[id] = lm1[id];
			t_lm2[id] = lm2[id];
			t_lm3[id] = lm3[id];
		#endif
	#endif

	#if defined(SPECULAR) || defined(OFFSETMAPPING) || defined(REFLECTCUBEMASK) || defined(PBR)
		t_eyevector[id] = eyevector[id];
	#endif

	gl_TessLevelOuter[0] = float(r_tessellation_level);
	gl_TessLevelOuter[1] = float(r_tessellation_level);
	gl_TessLevelOuter[2] = float(r_tessellation_level);
	gl_TessLevelInner[0] = float(r_tessellation_level);
}
#endif









#if defined(TESS_EVALUATION_SHADER)
layout(triangles) in;

in vec3 t_vertex[];
in vec3 t_normal[];
#if defined(OFFSETMAPPING) || defined(SPECULAR) || defined(REFLECTCUBEMASK) || defined(PBR)
	in vec3 t_eyevector[];
#endif
#ifdef REFLECTCUBEMASK
	in mat3 t_invsurface[];
#endif
in vec2 t_tc[];
#ifdef VERTEXLIT
	in vec4 t_vc[];
#else
	#ifdef LIGHTSTYLED
		//we could use an offset, but that would still need to be per-surface which would break batches
		//fixme: merge attributes?
		in vec2 t_lm0[], t_lm1[], t_lm2[], t_lm3[];
	#else
		in vec2 t_lm0[];
	#endif
#endif

#define LERP(a) (gl_TessCoord.x*a[0] + gl_TessCoord.y*a[1] + gl_TessCoord.z*a[2])
void main()
{
#define factor 1.0
	tc = LERP(t_tc);
	#ifdef VERTEXLIT
		vc = LERP(t_vc);
	#else
		lm0 = LERP(t_lm0);
		#ifdef LIGHTSTYLED
			lm1 = LERP(t_lm1);
			lm2 = LERP(t_lm2);
			lm3 = LERP(t_lm3);
		#endif
	#endif
	vec3 w = LERP(t_vertex);

	vec3 t0 = w - dot(w-t_vertex[0],t_normal[0])*t_normal[0];
	vec3 t1 = w - dot(w-t_vertex[1],t_normal[1])*t_normal[1];
	vec3 t2 = w - dot(w-t_vertex[2],t_normal[2])*t_normal[2];
	w = w*(1.0-factor) + factor*(gl_TessCoord.x*t0+gl_TessCoord.y*t1+gl_TessCoord.z*t2);

#if defined(PCF) || defined(SPOT) || defined(CUBE)
	//for texture projections/shadowmapping on dlights
	vtexprojcoord = (l_cubematrix*vec4(w.xyz, 1.0));
#endif

	//FIXME: we should be recalcing these here, instead of just lerping them
#ifdef REFLECTCUBEMASK
	invsurface = LERP(t_invsurface);
#endif
#if defined(SPECULAR) || defined(OFFSETMAPPING) || defined(REFLECTCUBEMASK) || defined(PBR)
	eyevector = LERP(t_eyevector);
#endif

#ifdef SNOWCOVER
	snoww = vec4((m_model * vec4(w, 1.0)).xyz, snow_upz(LERP(t_normal)));
#endif

	gl_Position = m_modelviewprojection * vec4(w,1.0);
}
#endif






#ifdef FRAGMENT_SHADER
#define s_colourmap	s_t0

#include "sys/pbr.h"
//FTESurf Patch 1918: a world face takes r_shadows_worldbias, not the models' r_shadows_bias (sys/pcf.h)
uniform float cvar_r_shadows_bias;
uniform float cvar_r_shadows_worldbias;
#define CASCADE_ZUNBIAS (cvar_r_shadows_bias - cvar_r_shadows_worldbias)
#include "sys/pcf.h"

#ifdef OFFSETMAPPING
#include "sys/offsetmapping.h"
#endif
#ifdef SNOWCOVER
//FTESurf Patch 2287: procedural floor snow (ENGINE_PATCHES.md). The same block is in plugins/hl2/glsl/vmt/
//lightmapped.glsl and transition.glsl; change all three together.
uniform float cvar_r_snowcover;
uniform vec3 cvar_r_snowcover_slope;
float snow_hash(vec2 p)
{
	vec3 q = fract(vec3(p.xyx) * 0.1031);
	q += dot(q, q.yzx + 33.33);
	return fract((q.x + q.y) * q.z);
}
float snow_noise(vec2 p)
{
	vec2 i = floor(p);
	vec2 f = fract(p);
	f = f * f * (3.0 - 2.0 * f);
	return mix(mix(snow_hash(i), snow_hash(i + vec2(1.0, 0.0)), f.x),
		mix(snow_hash(i + vec2(0.0, 1.0)), snow_hash(i + vec2(1.0, 1.0)), f.x), f.y);
}
//FTESurf Patch 2531: snow_noise and its slope (x, then d/dx d/dy) from one set of corners
vec3 snow_noise_d(vec2 p)
{
	vec2 i = floor(p);
	vec2 f = fract(p);
	vec2 u = f * f * (3.0 - 2.0 * f), du = 6.0 * f * (1.0 - f);
	float a = snow_hash(i), b = snow_hash(i + vec2(1.0, 0.0)), c = snow_hash(i + vec2(0.0, 1.0)), k = a - b - c + snow_hash(i + vec2(1.0, 1.0));
	return vec3(a + (b - a) * u.x + (c - a) * u.y + k * u.x * u.y, du * vec2(b - a + k * u.y, c - a + k * u.x));
}
// P2678: powder value and analytic slope. Mix the four lattice corners together
// in one vector. Binary fractions keep shared corner coordinates identical;
// no extra texture, per-frame seed or view-dependent phase.
vec3 snow_powder(vec2 p)
{
	vec2 i = floor(p), f = fract(p);
	vec4 v = fract(vec4(i, i + 1.0) * (vec4(191.0, 281.0, 191.0, 281.0) / 1024.0));
	vec4 x = v.xzxz, y = v.yyww;
	vec4 h = fract((x * x + y) * (y * y + x) * 251.0);
	vec2 u = f * f * (3.0 - 2.0 * f), du = 6.0 * f * (1.0 - f);
	vec2 b = h.yz - h.x;
	float k = (h.w - h.z) - b.x;
	return vec3((h.x - 0.5) + dot(b, u) + k * u.x * u.y, du * (b + k * u.yx));
}
// P2678: procedural mip rolloff. Foot is the RMS projected pixel width on
// the snow, not distance to the camera. Slope needs a wider filter than
// value noise. Each band reaches zero smoothly before we skip its work.
vec3 snow_detail(vec2 xy, vec2 p, float big, float mid, float fine, float foot)
{
	float grain = snow_powder(p * 0.2).x * (1.0 - smoothstep(0.0, 5.0 * 0.65, foot));
	vec3 c = vec3(0.91, 0.93, 0.97) * (0.95 + 0.14 * (big - 0.5) + 0.06 * (fine - 0.5) + 0.08 * grain);
	float r9 = 1.0 - smoothstep(0.0, 9.0 * 0.42, foot);
	if (r9 > 0.0)
	{
		// P2531/P2633: keep the original broad drifts, relief and wind.
		vec2 q = xy * (1.0/9.0);
		vec3 hd = snow_noise_d(q);
		float r2 = 1.0 - smoothstep(0.0, 2.25 * 0.42, foot);
		if (r2 > 0.0)
		{
			mat2 turn = mat2(0.8, 0.6, -0.6, 0.8);
			vec3 h4 = snow_powder(turn * q * 4.0 + 7.31);
			hd += vec3(h4.x, 4.0 * (h4.yz * turn)) * (0.14 * r2);
		}
		// One more quarter-cell octave. Rotate its slope back into world space.
		vec2 scatter = vec2(0.0);
		float r16 = 1.0 - smoothstep(0.0, 0.5625 * 0.42, foot);
		if (r16 > 0.0)
		{
			mat2 turn = mat2(12.0, -5.0, 5.0, 12.0) * (1.0/13.0);
			vec3 h16 = snow_powder(turn * xy * (16.0/9.0) + 17.3);
			hd.yz += (h16.yz * turn) * (0.52 * r16);
			scatter = h16.yz * 0.26;	// unfiltered: the crystal positions must not move with the eye
		}
		float relief = dot(hd.yz, vec2(0.14, 0.1));
		float wind = sin(fract(dot(xy, vec2(0.6, 0.8)) * (1.0/14.0)) * 6.2831853 + mid * 9.0 + big * 4.0);
		float g = snow_powder(xy * (1.0/3.0)).x * 0.07 * (1.0 - smoothstep(0.0, 3.0 * 0.65, foot));
		float r1 = 1.0 - smoothstep(0.0, 0.75 * 0.65, foot);
		if (r1 > 0.0)
			// P2680: stronger where the crystals below have faded: no soft band between near and far.
			g += snow_powder(mat2(0.6, -0.8, 0.8, 0.6) * xy * (4.0/3.0) + 3.17).x * ((0.065 + 0.05 * smoothstep(0.05, 0.2, foot)) * r1);
		float dust = 1.0 - smoothstep(0.0, 0.1875 * 0.70, foot);
		if (dust > 0.0)
		{
			float ice = snow_powder(mat2(0.28, 0.96, -0.96, 0.28) * xy * (16.0/3.0) + 5.76 + scatter).x;
			// Bright tips, softer troughs; compensate the mean of the squared noise.
			g += (ice * (0.24 + 0.22 * ice) - 0.010) * dust;
		}
		c *= 1.0 + (relief * 0.6 + wind * 0.025 + (hd.x - 0.5) * 0.05) * r9 + g;
		c *= vec3(1.0) - vec3(0.03, 0.015, 0.0) * clamp(-relief * 6.0, 0.0, 1.0) * r9;
	}
	return c;
}
//the light's own tint taken half off the snow, so it reads as snow under coloured light; dark stays dark
vec3 snow_light(vec3 light)
{
	float l = dot(light, vec3(0.299, 0.587, 0.114));
	return mix(vec3(1.0), vec3(l) / max(light, vec3(0.25 * l + 1e-4)), 0.5);
}
//rgb: the snow's albedo (a glint goes above 1), a: how much of the pixel it covers. Call in uniform control flow
//(the glints' derivatives).
vec4 snow_cover(vec3 wp, float nz)
{
#ifndef GL_ES
	vec2 jx = dFdx(wp.xy), jy = dFdy(wp.xy);	//before any early return
#endif
	//walkable floors (z >= 0.7) covered, surf ramps clear: the band's edge broken by the noise (+-0.03)
	vec2 band = cvar_r_snowcover_slope.y > cvar_r_snowcover_slope.x ? cvar_r_snowcover_slope.xy : vec2(0.73, 0.78);
	if (nz < band.x - 0.03)
		return vec4(0.0);	//walls, ramps and ceilings pay for nothing more
	vec2 p = wp.xy + wp.z * vec2(0.37, 0.23);	//floors at other heights get other drifts
	float big = snow_noise(p * (1.0/384.0));
	float mid = snow_noise(p * (1.0/96.0));
	float fine = snow_noise(p * (1.0/20.0));
	vec3 e = v_eyepos - wp;
	float d = length(e);
	float k = smoothstep(band.x, band.y, nz + (mid - 0.5) * 0.04 + (fine - 0.5) * 0.02);
	//below 1 the drifts thin out where the noise is low
	float a = min(cvar_r_snowcover, 1.0);
	k *= clamp((big * 0.55 + mid * 0.3 + fine * 0.15 + a - 1.0) * 5.0 + a, 0.0, 1.0);
#ifndef GL_ES
	float foot = sqrt(0.5 * (dot(jx, jx) + dot(jy, jy)));
#else
	float foot = d * 0.002;
#endif
	vec3 c = snow_detail(wp.xy, p, big, mid, fine, foot);
#ifndef GL_ES
	//glints: one 3-unit cell in twelve holds a crystal, drawn as a dot about two pixels wide (the floor's
	//world units per pixel from the derivatives), lit when the eye lines up with its facet (light from above)
	float det = jx.x * jy.y - jx.y * jy.x;
	float gfade = (1.0 - smoothstep(384.0, 896.0, d)) * (1.0 - smoothstep(0.12, 0.6, foot));
	if (k > 0.0 && gfade > 0.0 && abs(det) > 1e-6)
	{
		vec2 cell = floor(wp.xy * (1.0/3.0)) + floor(wp.z * (1.0/48.0)) * 17.0;
		if (snow_hash(cell) > 0.92)
		{
			vec2 at = (floor(wp.xy * (1.0/3.0)) + 0.2 + 0.6 * vec2(snow_hash(cell + 7.1), snow_hash(cell + 3.7))) * 3.0 - wp.xy;
			vec2 px = vec2(jy.y * at.x - jy.x * at.y, jx.x * at.y - jx.y * at.x) / det;
			vec3 fn = normalize(vec3(snow_hash(cell + 19.3) - 0.5, snow_hash(cell + 47.9) - 0.5, 0.6));
			float g = pow(max(dot(fn, normalize(e / max(d, 1.0) + vec3(0.0, 0.0, 1.0))), 0.0), 48.0);
			c += vec3(2.0 * g * gfade * (1.0 - smoothstep(0.6, 1.4, length(px))));
		}
	}
#endif
	return vec4(c, k);
}
#endif
void main ()
{
//adjust texture coords for offsetmapping
#ifdef OFFSETMAPPING
	vec2 tcoffsetmap = offsetmap(s_normalmap, tc, eyevector);
#define tc tcoffsetmap
#endif

#if defined(EIGHTBIT) && !defined(LIGHTSTYLED)
	//optional: round the lightmap coords to ensure all pixels within a texel have different lighting values either. it just looks wrong otherwise.
	//don't bother if its lightstyled, such cases will have unpredictable correlations anyway.
	//FIXME: this rounding is likely not correct with respect to software rendering. oh well.
#if __VERSION__ >= 130 && !defined(VERTEXLIT)
	vec2 lmsize = vec2(textureSize(s_lightmap0, 0));
#else
	#define lmsize vec2(128.0,2048.0)
#endif
#define texelstolightmap (16.0)
	vec2 lmcoord0 = floor(lm0 * lmsize*texelstolightmap)/(lmsize*texelstolightmap);
#define lm0 lmcoord0
#endif


//Read the base texture (with EIGHTBIT only alpha is needed)
	vec4 col = texture2D(s_diffuse, tc);
#ifdef DETAIL
	vec3 detail = texture2D(s_upper, tc * vec2(DETAIL)).rgb;	//FTESurf Patch 2231: a GoldSrc detail texture
	if (detail.r + detail.g + detail.b > 0.0)	//black = not loaded (r_nulltex): leave the wall as it was
		col.rgb *= detail * 2.0;
#endif

	float snowk = 0.0;
#ifdef SNOWCOVER
	vec3 snowc = vec3(0.0);
	if (cvar_r_snowcover > 0.0 && e_colourident.a >= 1.0)	//a see-through brush entity keeps its look
	{
		vec4 snow = snow_cover(snoww.xyz, snoww.w);
		snowc = snow.rgb;
		snowk = snow.a;
	}
#endif

#if defined(BUMP) && (defined(DELUXE) || defined(SPECULAR) || defined(REFLECTCUBEMASK))
	vec3 norm = normalize(texture2D(s_normalmap, tc).rgb - 0.5);
	if (snowk > 0.0)
		norm = normalize(mix(norm, vec3(0.0, 0.0, 1.0), snowk));	//snow hides the bumps
#elif defined(PBR) || defined(SPECULAR) || defined(DELUXE) || defined(REFLECTCUBEMASK)
	vec3 norm = vec3(0, 0, 1);	//specular lighting expects this to exist.
#endif

//modulate that by the lightmap(s) including deluxemap(s)
#ifdef VERTEXLIT
	#ifdef LIGHTSTYLED
	vec3 lightmaps = vc.rgb;
	#else
	vec3 lightmaps = vc.rgb;
	#endif
	#define deluxe vec3(0.0,0.0,1.0)
#else
	#ifdef LIGHTSTYLED
		#define deluxe vec3(0.0,0.0,1.0)
		vec3 lightmaps;
		#ifdef DELUXE
			lightmaps  = texture2D(s_lightmap0, lm0).rgb * e_lmscale[0].rgb * dot(norm, 2.0*texture2D(s_deluxemap0, lm0).rgb-0.5);
			lightmaps += texture2D(s_lightmap1, lm1).rgb * e_lmscale[1].rgb * dot(norm, 2.0*texture2D(s_deluxemap1, lm1).rgb-0.5);
			lightmaps += texture2D(s_lightmap2, lm2).rgb * e_lmscale[2].rgb * dot(norm, 2.0*texture2D(s_deluxemap2, lm2).rgb-0.5);
			lightmaps += texture2D(s_lightmap3, lm3).rgb * e_lmscale[3].rgb * dot(norm, 2.0*texture2D(s_deluxemap3, lm3).rgb-0.5);
		#else
			lightmaps  = texture2D(s_lightmap0, lm0).rgb * e_lmscale[0].rgb;
			lightmaps += texture2D(s_lightmap1, lm1).rgb * e_lmscale[1].rgb;
			lightmaps += texture2D(s_lightmap2, lm2).rgb * e_lmscale[2].rgb;
			lightmaps += texture2D(s_lightmap3, lm3).rgb * e_lmscale[3].rgb;
		#endif
	#else
		vec3 lightmaps = (texture2D(s_lightmap, lm0) * e_lmscale).rgb;
		//modulate by the  bumpmap dot light
		#ifdef DELUXE
			vec3 deluxe = (texture2D(s_deluxemap, lm0).rgb-0.5);
			#ifdef BUMPMODELSPACE
				deluxe = normalize(deluxe*invsurface);
			#else
				deluxe = normalize(deluxe);
				lightmaps *= 2.0 / max(0.25, deluxe.z);	//counter the darkening from deluxemaps
			#endif
			lightmaps *= dot(norm, deluxe);
		#else
			#define deluxe vec3(0.0,0.0,1.0)
		#endif
	#endif
#endif

#ifdef SNOWCOVER
	if (snowk > 0.0)
		col.rgb = mix(col.rgb, snowc * snow_light(lightmaps), snowk);
#endif

//	col *= factor_base;
	#ifndef IOR
		#define IOR 1.5	//Index Of Reflection.
	#endif
	#define dielectricSpecular pow(((IOR - 1.0)/(IOR + 1.0)),2.0)
	#ifdef SPECULAR
		vec4 specs = texture2D(s_specular, tc);//*factor_spec;
		#ifdef ORM
			#define occlusion specs.r
			#define roughness specs.g
			#define metalness specs.b
			#define gloss (1.0-roughness)
			#define ambientrgb (specrgb+col.rgb)
			vec3 specrgb = mix(vec3(dielectricSpecular), col.rgb, metalness);
			vec3 albedorgb = col.rgb * (1.0 - dielectricSpecular) * (1.0-metalness);
		#elif defined(SG) //pbr-style specular+glossiness
			//occlusion needs to be baked in. :(
			#define roughness (1.0-specs.a)
			#define gloss specs.a
			#define specrgb specs.rgb
			#define ambientrgb (specs.rgb+col.rgb)
			#define albedorgb col.rgb
		#elif defined(PBR)	//PBR using legacy texturemaps
			#define gloss specs.a
			#define roughness (1.0-gloss)
			//metalness not relevant

			//our pbr stuff doesn't much like our inputs.
			vec3 specrgb, albedorgb;
			//if (1==0)
			//{	//metal
			//	specrgb = col.rgb;//+specs.rgb;
			//	albedorgb = vec3(0.0);
			//}
			//else
			//{	//non-metal
				specrgb = vec3(dielectricSpecular);
				albedorgb = col.rgb;//+specs.rgb;
			//}
			#define ambientrgb col.rgb
		#else   //blinn-phong
			#define gloss specs.a
			//occlusion not defined
			#define specrgb specs.rgb
		#endif
	#else
		//no specular map specified. doesn't mean we shouldn't have any though, at least with pbr enabled.
		#define roughness 0.3
		#define specrgb 1.0 //vec3(dielectricSpecular)
		#define albedorgb col.rgb
	#endif

	//add in specular, if applicable.
	#ifdef PBR
		col.rgb = DoPBR(norm, normalize(eyevector), deluxe, roughness, albedorgb, specrgb, vec3(0.0,1.0,1.0));//*e_light_mul + e_light_ambient*.25*ambientrgb;
	#elif defined(gloss)
		vec3 halfdir = normalize(normalize(eyevector) + deluxe);	//this norm should be the deluxemap info instead
		float spec = pow(max(dot(halfdir, norm), 0.0), FTE_SPECULAR_EXPONENT * gloss);
		spec *= FTE_SPECULAR_MULTIPLIER * (1.0 - snowk);	//snow is matte
	//NOTE: rtlights tend to have a *4 scaler here to over-emphasise the effect because it looks cool.
	//As not all maps will have deluxemapping, and the double-cos from the light util makes everything far too dark anyway,
	//we default to something that is not garish when the light value is directly infront of every single pixel.
	//we can justify this difference due to the rtlight editor etc showing the *4.
		col.rgb += spec * specrgb;
	#endif

#ifdef REFLECTCUBEMASK
	vec3 rtc = reflect(normalize(-eyevector), norm);
	//todo: parallax correction: https://seblagarde.wordpress.com/2012/09/29/image-based-lighting-approaches-and-parallax-corrected-cubemap/
	//norm (and also eyevector) are in tangentspace but our cubemap wants worldspace, so convert.
	rtc = rtc.x*invsurface[0] + rtc.y*invsurface[1] + rtc.z*invsurface[2];
	rtc = (m_model * vec4(rtc.xyz,0.0)).xyz;
	col.rgb += texture2D(s_reflectmask, tc).rgb * (1.0 - snowk) * textureCube(s_reflectcube, rtc).rgb;
#endif

#ifdef EIGHTBIT //FIXME: with this extra flag, half the permutations are redundant.
	lightmaps *= 0.5;	//counter the fact that the colourmap contains overbright values and logically ranges from 0 to 2 intead of to 1.
	float pal = texture2D(s_paletted, tc).r;	//the palette index. hopefully not interpolated.
	lightmaps -= 1.0 / 128.0;	//software rendering appears to round down, so make sure we favour the lower values instead of rounding to the nearest
	col.r = texture2D(s_colourmap, vec2(pal, 1.0-lightmaps.r)).r;	//do 3 lookups. this is to cope with lit files, would be a waste to not support those.
	col.g = texture2D(s_colourmap, vec2(pal, 1.0-lightmaps.g)).g;	//its not very softwarey, but re-palettizing is ugly.
	col.b = texture2D(s_colourmap, vec2(pal, 1.0-lightmaps.b)).b;	//without lits, it should be identical.
#else
	//now we have our diffuse+specular terms, modulate by lightmap values.
	#if defined(FULLBRIGHT)
		vec4 fb = texture2D(s_fullbright, tc);
		fb.a *= 1.0 - snowk;	//snow covers the lumas
		#if r_glsl_emissive==0	//q2e-like mask that gets darker when lights get overbright.
			col.rgb *= mix(lightmaps.rgb, vec3(1.0), fb.rgb*fb.a);
		#else	//actually emissive layer
			col.rgb = col.rgb * lightmaps.rgb + fb.rgb*fb.a;
		#endif
	#else
		col.rgb *= lightmaps.rgb;
	#endif
#endif

//entity modifiers
	col *= e_colourident;

#ifdef FAKESHADOWS
	/*filter the light by the shadowmap. logically a boolean, but we allow fractions for softer shadows*/
	col.rgb *= CascadeShadowFilter(s_shadowmap, vtexprojcoord, shwpos);	//FTESurf Patch 1762: the single map unless cascades are live
	//col.g = ShadowmapFilter(s_shadowmap, vtexprojcoord);
#endif

#if defined(MASK)
#if defined(MASKLT)
	if (col.a < MASK)
		discard;
#else
	if (col.a >= MASK)
		discard;
#endif
	col.a = 1.0;	//alpha blending AND alpha testing usually looks stupid, plus it screws up our fog.
#endif

//and finally hide it all if we're fogged.
	gl_FragColor = fog4(col);
}
#endif

