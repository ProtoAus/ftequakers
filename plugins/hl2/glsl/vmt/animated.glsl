!!ver 130-450
!!permu FOG
!!permu LIGHTSTYLED
!!permu NOFOG
!!permu VC			// FTESurf Patch 1218: MODELLIT's VRAD bake, as vertexlit.glsl's
!!cvardf hl2_lt_fold=1
!!cvarf r_autoexposure_sky
!!cvardf r_lightmap_bicubic_world=0
!!samps anim:2DArray=0

!!samps !UNLIT lightmap
!!samps !UNLIT =LIGHTSTYLED lightmap1 lightmap2 lightmap3
!!samps !UNLIT sunvis
!!cvar3f r_shadows_sunlm=0 0 0
!!cvarf gl_overbright

// ftesurf (P195): the AnimatedTexture proxy -- a flipbook whose frames all live
// in ONE VTF.  3,342 materials across 741 maps drive one, and every one of them
// has always rendered as frame 0, because img_vtf.c read
// `frames = 1;//vtf->numframes;`.
//
// WHY THIS IS ITS OWN SHADER rather than a permutation of vmt/lightmapped.
// Sampling a flipbook needs sampler2DArray, and that needs GLSL 130; the four
// vmt shaders are `!!ver 110` and raising them would move every permutation of
// every Source material onto a newer context to serve one feature.  A separate
// file is selected per material by mat_vmt.c, exactly the way vmt/transition is,
// so a map with no animated materials compiles none of this.
//
// THE FRAME COUNT is read from the texture with textureSize rather than passed
// in as a define, so no permutation is spent per frame count and the plugin does
// not have to open the VTF to write the shader.  Same idiom as the engine's own
// default2danim.glsl, which is the shipped precedent for an array sampler here.
//
// The frames of one mip level are contiguous in a VTF, which is exactly the
// PTI_2D_ARRAY layout, so the loader change is a reinterpretation and not a
// decode.  It is opt-in on IF_TEXTYPE_2D_ARRAY, which the shader script spells
// `map "$2darray:name"` -- so this shader asking is what makes the frames appear.
//
// Deliberately NARROW: no cubemaps, no bumpmapping, no fake shadows.  A flipbook
// is smoke, fire, a screen or water, and none of those want an envmap.  Keeping
// the permutation set small is also what keeps this from being a second copy of
// vmt/lightmapped that has to be maintained beside it.
//
// #UNLIT, and why this shader cannot just always sample the lightmap.
// UnlitGeneric is 456 of the 927 materials a `hl2_animated 1` actually reroutes
// -- 49% of them -- and mat_vmt.c's own UnlitGeneric arm (:1979) emits a plain
// PASS with no program and no lightmap, because unlit means unlit.  Sampling one
// here would not merely be wasted work: `!!samps lightmap` sets
// prog->defaulttextures |= S_LIGHTMAP0, Shader_Finish then sets
// SHADER_HASLIGHTMAP, and Mod_LightmapAllocSurf gates on exactly that -- so the
// surface is GIVEN a real lightmap page with the map's real lighting in it, and
// every animated sign, screen and light panel in the library would be multiplied
// by the room's shadows and go dark.  It would have looked like the flipbook was
// "too dim" rather than like a lighting bug.
//
// So the lightmap is permutation-gated at the DECLARATION with `!UNLIT`
// (gl_shader.c:2137-2143 -- a leading '!' means "only when this permutation is
// not set"), not merely skipped in the fragment: that is what keeps
// SHADER_HASLIGHTMAP off and stops the page being allocated at all.

#include "sys/defs.h"

#ifndef ANIMRATE
#define ANIMRATE 10.0
#endif

#ifndef ALPHA
#define ALPHA 1.0
#endif

#ifndef SCROLL
#define SCROLL 0.0,0.0
#endif

#ifndef COLOR
#define COLOR 1.0,1.0,1.0
#endif

varying vec2 tex_c;
#if defined(VERTEXCOL) || defined(VERTEXALPHA)
varying vec4 vex_color;
#endif
// FTESurf Patch 1218: MODELLIT, a VertexLitGeneric model's flipbook, lit as vertexlit.glsl lights
// one without its ambient cube: half-lambert under hl2_lt_fold, the VRAD bake (VC). No $vertexcolor.
#ifdef MODELLIT
varying vec3 mlight;
#endif

#ifndef UNLIT
varying vec2 lm0;
#ifdef LIGHTSTYLED
varying vec2 lm1, lm2, lm3;
#endif
#endif

#ifdef VERTEX_SHADER
	void main ()
	{
	#ifndef UNLIT
		lm0 = v_lmcoord;
	#ifdef LIGHTSTYLED
		lm1 = v_lmcoord2;
		lm2 = v_lmcoord3;
		lm3 = v_lmcoord4;
	#endif
	#endif
		tex_c = v_texcoord + e_time * vec2(SCROLL);
	#ifdef MODELLIT
		#if hl2_lt_fold
		mlight = e_light_ambient + max(0.0, dot(v_normal, e_light_dir) * 0.5 + 0.5) * e_light_mul;
		#else
		mlight = e_light_ambient + max(dot(v_normal, e_light_dir), 0.0) * e_light_mul;
		#endif
		#ifdef VC
		mlight *= v_colour.rgb;
		#endif
	#endif
	#if defined(VERTEXCOL) || defined(VERTEXALPHA)
		vex_color = v_colour;
	#endif
		gl_Position = ftetransform();
	}
#endif

#ifdef FRAGMENT_SHADER
uniform float cvar_r_autoexposure_sky;	//FTESurf Patch 1784: an unlit one (a sprite) takes the exposure as unlit.glsl does
uniform vec3 cvar_r_shadows_sunlm;		//FTESurf Patch 1781
uniform float cvar_gl_overbright;
	#include "sys/fog.h"

	#ifndef UNLIT
	//FTESurf Patch 1275: a cubic B-spline over the lightmap in four bilinear taps, as HL2's 20th-anniversary
	//update filters it. Each face's block has a one-texel copy of its edge around it (r_surf.c SURF_LMPAD).
	#if r_lightmap_bicubic_world
	vec3 lm_bicubic(sampler2D s, vec2 c)
	{
		vec2 p = c * e_lmsize.xy - 0.5;
		vec2 f = fract(p);
		vec2 f2 = f * f, f3 = f2 * f;
		vec2 w0 = (1.0 - 3.0*f + 3.0*f2 - f3) / 6.0;
		vec2 w1 = (4.0 - 6.0*f2 + 3.0*f3) / 6.0;
		vec2 w3 = f3 / 6.0;
		vec2 g0 = w0 + w1, g1 = 1.0 - g0;
		vec2 b = p - f + 0.5;
		vec2 h0 = (b - 1.0 + w1 / g0) * e_lmsize.zw, h1 = (b + 1.0 + w3 / g1) * e_lmsize.zw;
		return g0.y * (g0.x * texture2D(s, h0).rgb + g1.x * texture2D(s, vec2(h1.x, h0.y)).rgb) +
		       g1.y * (g0.x * texture2D(s, vec2(h0.x, h1.y)).rgb + g1.x * texture2D(s, h1).rgb);
	}
	#define LMSAMPLE(s,c) lm_bicubic(s, c)
	#else
	#define LMSAMPLE(s,c) texture2D(s, c).rgb
	#endif
	#ifdef LIGHTSTYLED
		#define LIGHTMAP0 LMSAMPLE(s_lightmap0, lm0)
		#define LIGHTMAP1 LMSAMPLE(s_lightmap1, lm1)
		#define LIGHTMAP2 LMSAMPLE(s_lightmap2, lm2)
		#define LIGHTMAP3 LMSAMPLE(s_lightmap3, lm3)
	#else
		#define LIGHTMAP LMSAMPLE(s_lightmap, lm0)
	#endif

	vec3 lightmap_fragment()
	{
		vec3 lightmaps;
#ifdef LIGHTSTYLED
		lightmaps  = LIGHTMAP0 * e_lmscale[0].rgb;
		lightmaps += LIGHTMAP1 * e_lmscale[1].rgb;
		lightmaps += LIGHTMAP2 * e_lmscale[2].rgb;
		lightmaps += LIGHTMAP3 * e_lmscale[3].rgb;
#else
		lightmaps  = LIGHTMAP * e_lmscale.rgb;
#endif
		return lightmaps;
	}
#ifdef LDRLIGHT
	//FTESurf Patch 2883 (Lex: surf_anubis "a bit dark compared to momentum mod"): a map with no HDR light, lit as Source
	//lights it. The light is kept as half its 1/2.2 power in a byte, read back through the sRGB curve, scaled by 2^2.2
	//and multiplied in linear light: about a tenth more light in the dark, none in the bright. k: the light's display scale.
	vec3 ldr_lit(vec3 tex, vec3 lmv, vec3 k, float bump)
	{
		vec3 l = max(lmv, vec3(0.0)) / k, t = max(tex, vec3(0.0));
		l = mix(l / 12.92, pow((l + 0.055) / 1.055, vec3(2.4)), step(0.04045, l));
		l = min(0.5 * pow(l, vec3(1.0/2.2)), vec3(1.0));
		l = mix(l / 12.92, pow((l + 0.055) / 1.055, vec3(2.4)), step(0.04045, l)) * (4.5947934 * bump);
		l *= mix(t / 12.92, pow((t + 0.055) / 1.055, vec3(2.4)), step(0.04045, t));
		return k * mix(l * 12.92, 1.055 * pow(l, vec3(1.0/2.4)) - 0.055, step(0.0031308, l));
	}
#endif
	#endif

	void main (void)
	{
		vec4 diffuse_f;

		// which frame.  sz.z is the layer count, so the modulo keeps the index
		// inside [0, frames) and the flipbook wraps on its own without the CPU
		// having to know how long the loop is.
		ivec3 sz = textureSize(s_anim, 0);
		float layer = mod(e_time * float(ANIMRATE), float(sz.z));

		diffuse_f = texture2D(s_anim, vec3(tex_c, layer));
	#if defined(UNLIT) || defined(MODELLIT)
		diffuse_f.rgb *= e_colourident.rgb * vec3(COLOR);
	#else	//FTESurf Patch 1288: a lightmapped brush takes $color in linear light (lightmapped.glsl)
		diffuse_f.rgb *= e_colourident.rgb * pow(vec3(COLOR), vec3(1.0/2.2));
	#endif
	#ifdef MODELLIT
		diffuse_f.rgb *= mlight;
	#elif defined(VERTEXCOL)
		diffuse_f.rgb *= vex_color.rgb;
	#endif
	#ifdef VERTEXALPHA
		float coverage = vex_color.a;
		diffuse_f.a *= coverage;
		// ONE/ONE blending ignores output alpha; painted fades must mask RGB.
		#ifdef ADDITIVE
			diffuse_f.rgb *= coverage;
		#endif
	#endif

#ifdef MASKLT
	#ifdef FTE_ALPHACOVERAGE	// FTESurf Patch 1262: under MSAA the test's edge is a pixel of coverage, not a cut
		float a2c = (diffuse_f.a - float(MASK)) / max(fwidth(diffuse_f.a), 0.0001) + 0.5;
		if (e_alphacoverage > 0.0 ? a2c <= 0.0 : diffuse_f.a < float(MASK))
			discard;
	#else
		if (diffuse_f.a < float(MASK))
			discard;
	#endif
#endif

	#ifndef UNLIT
		{
			vec3 alm = lightmap_fragment();
			if (cvar_r_shadows_sunlm.r + cvar_r_shadows_sunlm.g + cvar_r_shadows_sunlm.b > 0.0)
			{	//FTESurf Patch 1781: style 0 is the indirect light on a Strata page map: the baked sun goes back on, as
				//lightmapped.glsl does with no cascades (an animated face is not drawn with them)
			#ifdef LIGHTSTYLED
				vec3 ak = max(e_lmscale[0].rgb / exp2(clamp(floor(cvar_gl_overbright), 0.0, 2.0)), vec3(1e-4));
			#else
				vec3 ak = max(e_lmscale.rgb / exp2(clamp(floor(cvar_gl_overbright), 0.0, 2.0)), vec3(1e-4));
			#endif
				vec3 al = max(alm, vec3(0.0)) / ak;
				al = mix(al / 12.92, pow((al + 0.055) / 1.055, vec3(2.4)), step(0.04045, al));
				al += cvar_r_shadows_sunlm * (1.0 - LMSAMPLE(s_sunvis, lm0).r);
				alm = ak * mix(al * 12.92, 1.055 * pow(al, vec3(1.0/2.4)) - 0.055, step(0.0031308, al));
			}
	#ifdef LDRLIGHT
	#ifdef LIGHTSTYLED
		vec3 ldrk = max(e_lmscale[0].rgb / exp2(clamp(floor(cvar_gl_overbright), 0.0, 2.0)), vec3(1e-4));
	#else
		vec3 ldrk = max(e_lmscale.rgb / exp2(clamp(floor(cvar_gl_overbright), 0.0, 2.0)), vec3(1e-4));
	#endif
			diffuse_f.rgb = ldr_lit(diffuse_f.rgb, alm, ldrk, 1.0);
	#else
			diffuse_f.rgb *= alm;
	#endif
		}
	#endif
		diffuse_f.a *= float(ALPHA) * e_colourident.a;	//FTESurf Patch 1218: a fading prop or brush entity, as unlit.glsl
	#if defined(UNLIT) && !defined(MODELLIT)
		diffuse_f.rgb *= cvar_r_autoexposure_sky;	//FTESurf Patch 1784 (MODELLIT's light already carries it: BE_ModelExposure)
	#endif

	#ifdef NOFOG
		gl_FragColor = diffuse_f;
	#elif defined(ADDITIVE)
		gl_FragColor = fog4additive(diffuse_f);
	#else
		//FTESurf Patch 299: fog the colour, leave the alpha to the blender.
		//fog4() multiplies by regularcolour.a, which on a Source material is a
		//MASK ($basealphaenvmapmask and friends), not opacity.  Reasoning and
		//measurements in vertexlit.glsl.  hl2_fog_alphamul 1 restores fog4().
		#if #include "cvar/hl2_fog_alphamul"
			gl_FragColor = fog4(diffuse_f);
		#else
			gl_FragColor = vec4(fog3(diffuse_f.rgb), diffuse_f.a);
		#endif
	#endif
#if defined(MASKLT) && defined(FTE_ALPHACOVERAGE)
	if (e_alphacoverage > 0.0)
		gl_FragColor.a = min(a2c, 1.0);
#endif
	}
#endif
