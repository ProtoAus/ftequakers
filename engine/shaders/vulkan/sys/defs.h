#ifdef VERTEX_SHADER
#define attribute in
#define varying out

// P2931: a surface's passes come from different programs and test for equal depth: a compiler may not round
// their positions apart. OpenGL adds this to every program (gl_vidcommon.c).
out gl_PerVertex
{
  invariant vec4 gl_Position;
};

#else
#define varying in
#endif

layout(std140, binding=0) uniform entityblock
{
	mat4 m_modelviewproj;
	mat4 m_model;
	mat4 m_modelinv;
	vec3 e_eyepos;
	float e_time;
	vec3 e_light_ambient;	float e_unlit_exposure;
	vec3 e_light_dir;	float e_noshadowrecv; // GL's: 1 takes no sun shadow, -1 does and its light has no sun in it
	vec3 e_light_mul;	float epad3;
	vec4 e_lmscales[4];
	vec3 e_uppercolour;	float epad4;
	vec3 e_lowercolour;	float source_lightmap; // 0 normal, 1 smooth, 2 point
	vec3 e_glowmod;		float source_envscale; // #ENVDEFAULT on maps with no baked cubes
	vec4 e_colourident;
	vec4 w_fogcolours;
	float w_fogdensity;	float w_fogdepthbias;	 vec2 epad7;
	vec4 snow_settings[6]; // Existing snow blobs own these offsets.
	vec4 w_source_sunlm; // RGB in linear light; w is the lightmap storage scale
	vec4 w_fogradial; // eye XY / depth = pixel XY * .xy + .zw; zero for depth fog
#ifdef RAMPWEAR_SETTINGS
	vec4 rampwear_settings; // dirt, scratch, distance, shine
	vec4 rampwear_debug; // x: visualise atlas coverage
#else
	vec4 rampwear_pad[2]; // the C struct always has them: keeps w_user at its offset
#endif
	vec4 w_user[16]; // CSQC VF_USERDATA, GL's uniform of the same name
	// Appended: blobs built before these stop at w_user.
	vec4 e_light_ambientcube[6]; // GL's (P268 C): linear, world axes, +x -x +y -y +z -z
	vec4 e_srclight[22]; // GL's (P1919), SRCLIGHT_VEC4S, layout at entity_t::srclight
	vec4 e_vlscale; // GL's: sprite light scale
#ifdef KNIFE_SETTINGS
	vec4 knife_settings[3]; // cl_knife_ seed/scale/rotation/fade, cl_vm_ same, wear (knife, vm)
#else
	vec4 knife_pad[3]; // the C struct always has them: keeps w_fogsource at its offset
#endif
	vec4 w_fogsource; // x: Source fog blend (P2181), y: floor snow, zw: snow slope band
	vec4 w_vhvsun; // P2200: r_shadows_vhvsun, linear sun per unit of a Strata .vhv alpha (GL's P1780); w: P2849, hl2_detail_dist, 0.25 to 8
	mat4 m_taareproj; // P2203: r_taa's pass only (GL's P2183 uniforms of the same names)
	mat4 m_taareprojfar;
	vec4 e_taaparams;
	vec4 e_taasize; // xy: the scene's size in pixels (GL's e_sourcesize there)
#ifdef SNOW_MOTION
	vec4 snow_style; // sparkle, glint, streak time and maximum pixels
	vec4 snow_motion; // eye velocity, pixel size
	vec4 snow_spin; // turn rate, view height in pixels
#else
	vec4 snow_pad[3]; // the C struct always has them
#endif
	vec4 w_mapsettings; // P2929: the map's cheap water start and end, bloom scale: a constant made each such map reload every shader
};
#define W_USER
#define e_lmscale (e_lmscales[0])

#if !defined(SOURCE_RIGID_INSTANCING) && !defined(SOURCE_LIGHT_GROUP) && !defined(SOURCE_SUN_DEBUG) && !defined(KIT_SETTINGS)
layout(std140, binding=1) uniform lightblock
{
	mat4 l_cubematrix;
	vec3 l_lightposition; 	float lpad1;
	vec3 l_lightcolour; 		float lpad2;
	vec3 l_lightcolourscale; 	float l_lightradius;
	vec4 l_shadowmapproj;
	vec2 l_shadowmapscale;	vec2 lpad3;
	vec4 l_sourceattn;	// P2201: GL's P2189 Source falloff c, l, q, 4/r (0: 1-d^2/r^2)
};
#endif


#ifdef VERTEX_SHADER
layout(location=0) attribute vec3 v_position;
layout(location=1) attribute vec2 v_texcoord;
layout(location=2) attribute vec4 v_colour;
layout(location=3) attribute vec2 v_lmcoord;
layout(location=4) attribute vec3 v_normal;
layout(location=5) attribute vec3 v_svector;
layout(location=6) attribute vec3 v_tvector;
#endif
#ifdef FRAGMENT_SHADER
layout(location=0) out vec4 outcolour;
#define gl_FragColor outcolour
#endif

#define texture2D texture
#define textureCube texture

/*defined by front-end, with bindings that suit us
uniform sampler2D s_t0;
uniform sampler2D s_t1;
uniform sampler2D s_t2;
uniform sampler2D s_t3;
uniform sampler2D s_t4;
uniform sampler2D s_t5;
uniform sampler2D s_t6;
uniform sampler2D s_t7;
uniform sampler2D s_diffuse;
uniform sampler2D s_normalmap;
uniform sampler2D s_specular;
uniform sampler2D s_upper;
uniform sampler2D s_lower;
uniform sampler2D s_fullbright;
uniform sampler2D s_paletted;
uniform sampler2D s_shadowmap;
uniform samplerCube s_projectionmap;
uniform samplerCube s_reflectcube;
uniform sampler2D s_reflectmask;
uniform sampler2D s_lightmap;
#define s_lightmap0 s_lightmap
uniform sampler2D s_deluxmap;
#define s_deluxmap0 s_deluxmap
uniform sampler2D s_lightmap1;
uniform sampler2D s_lightmap2;
uniform sampler2D s_lightmap3;
uniform sampler2D s_deluxmap1;
uniform sampler2D s_deluxmap2
uniform sampler2D s_deluxmap3;
*/

#ifdef VERTEX_SHADER
vec4 ftetransform()
{
	vec4 proj = (m_modelviewproj*vec4(v_position,1.0));
	proj.y *= -1;
	proj.z = (proj.z + proj.w) / 2.0;
	return proj;
}
#endif
