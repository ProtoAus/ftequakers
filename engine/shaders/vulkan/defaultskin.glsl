!!permu FULLBRIGHT
!!permu UPPERLOWER
//!!permu FRAMEBLEND
!!permu SKELETAL
!!permu FOG
!!permu BUMP
!!permu REFLECTCUBEMASK
!!cvarf r_glsl_offsetmapping=0
!!cvarf r_glsl_offsetmapping_scale=0.04
!!cvarf gl_specular=0
!!cvarf gl_affinemodels=0
!!cvarb r_fog_exp2=true
!!cvarb r_fog_linear=false
!!samps diffuse normalmap upper lower specular fullbright reflectcube reflectmask
!!argf mask=-1.0		//GL's MASK; negative = absent
!!argb masklt=false
!!argb vc=false			//light *= vertex colour
!!argb nonormals=false	//no vertex normals: ambient only, no bump/specular/offsetmapping/reflection

#include "sys/defs.h"

//standard shader used for models.
//must support skeletal and 2-way vertex blending or Bad Things Will Happen.
//the vertex shader is responsible for calculating lighting values.

#define USE_BUMP (BUMP && !arg_nonormals)
#define USE_SPECULAR (SPECULAR && !arg_nonormals)
#define USE_OFFSETMAPPING (OFFSETMAPPING && !arg_nonormals)
#define USE_REFLECTCUBEMASK (REFLECTCUBEMASK && !arg_nonormals)

layout(location=0) varying vec2 tcbase;
layout(location=1) varying vec4 light;
layout(location=2) varying vec3 eyevector;
layout(location=3) varying mat3 invsurface;
layout(location=6) noperspective varying vec2 tcaffine;	//gl_affinemodels 1




#ifdef VERTEX_SHADER
#include "sys/skeletal.h"
void main ()
{
	light = vec4(e_light_ambient, 1.0);
	if (arg_nonormals)
		gl_Position = skeletaltransform();
	else
	{
		vec3 n, s, t, w;
		gl_Position = skeletaltransform_wnst(w,n,s,t);
		n = normalize(n);
		s = normalize(s);
		t = normalize(t);

		//_DOES_ get darker in the shade, despite the light not lighting it at all....
		float d = dot(n,e_light_dir);
		if (d < 0.0)
			d *= 13.0/44.0;	//a wtfery factor to approximate glquake's anorm_dots.h
		light.rgb += d * e_light_mul;

		if (USE_SPECULAR || USE_OFFSETMAPPING || USE_REFLECTCUBEMASK)
		{
			vec3 eyeminusvertex = e_eyepos - w.xyz;
			eyevector.x = dot(eyeminusvertex, s.xyz);
			eyevector.y = dot(eyeminusvertex, t.xyz);
			eyevector.z = dot(eyeminusvertex, n.xyz);
		}
		if (USE_REFLECTCUBEMASK)
			invsurface = mat3(s, t, n);
	}
	if (arg_vc)
		light *= v_colour;
	tcbase = v_texcoord;
	tcaffine = v_texcoord;
}
#endif
#ifdef FRAGMENT_SHADER
#include "sys/fog.h"

#include "sys/offsetmapping.h"

void main ()
{
	vec4 col;

	vec2 tc = (cvar_gl_affinemodels == 1.0) ? tcaffine : tcbase;
	if (USE_OFFSETMAPPING)
		tc = offsetmap(s_normalmap, tc, eyevector);

	col = texture2D(s_diffuse, tc);

	if (UPPERLOWER)
	{
		vec4 uc = texture2D(s_upper, tc);
		col.rgb += uc.rgb*e_uppercolour*uc.a;

		vec4 lc = texture2D(s_lower, tc);
		col.rgb += lc.rgb*e_lowercolour*lc.a;
	}

	vec3 bumps = vec3(0.0, 0.0, 1.0);
	if (USE_BUMP)
		bumps = normalize(vec3(texture2D(s_normalmap, tc)) - 0.5);

	if (USE_SPECULAR)
	{
		vec4 specs = texture2D(s_specular, tc);
		vec3 halfdir = normalize(normalize(eyevector) - e_light_dir);
		float spec = pow(max(dot(halfdir, bumps), 0.0), 32.0 * specs.a);
		col.rgb += cvar_gl_specular * spec * specs.rgb;
	}

	if (USE_REFLECTCUBEMASK)
	{
		vec3 rtc = reflect(-eyevector, bumps);
		rtc = rtc.x*invsurface[0] + rtc.y*invsurface[1] + rtc.z*invsurface[2];
		rtc = (m_model * vec4(rtc.xyz,0.0)).xyz;
		col.rgb += texture2D(s_reflectmask, tc).rgb * textureCube(s_reflectcube, rtc).rgb;
	}

	col *= light * e_colourident;

	if (FULLBRIGHT)
	{
		vec4 fb = texture2D(s_fullbright, tc);
		col.rgb += fb.rgb * fb.a * e_glowmod.rgb;
	}

	if (arg_mask >= 0.0)
	{
		if (arg_masklt ? col.a < arg_mask : col.a >= arg_mask)
			discard;
		col.a = 1.0;	//alpha blending AND alpha testing usually looks stupid, plus it screws up our fog.
	}

	// P2915: fog4 scales the colour by its alpha, and a blend then did it again: see-through models came out dark on foggy maps.
	gl_FragColor = vec4(fog3(col.rgb), col.a);
}
#endif
