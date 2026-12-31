/*
Copyright (C) 1996-1997 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/

// refresh.h -- public interface to refresh functions

// default soldier colors
#define TOP_DEFAULT		1
#define BOTTOM_DEFAULT	6

#define	TOP_RANGE		(TOP_DEFAULT<<4)
#define	BOTTOM_RANGE	(BOTTOM_DEFAULT<<4)

struct msurface_s;
struct batch_s;
struct model_s;
struct texnums_s;
struct texture_s;

static const texid_t r_nulltex = NULL;

//GLES2 requires GL_UNSIGNED_SHORT (gles3 or GL_OES_element_index_uint relax this requirement)
//geforce4 only does shorts. gffx can do ints, but with a performance hit (like most things on that gpu)
//ati is generally more capable, but generally also has a smaller market share
//desktop-gl will generally cope with ints, but expect a performance hit from that with old gpus (so we don't bother)
//vulkan+dx10 can cope with ints, but might be 24bit
//either way, all renderers in the same build need to use the same thing.
#ifndef sizeof_index_t
	#ifdef VERTEXINDEXBYTES	//maybe set in config_*.h
		#define sizeof_index_t VERTEXINDEXBYTES
	#elif (defined(GLQUAKE) && defined(HAVE_LEGACY)) || defined(MINIMAL) || defined(D3D8QUAKE) || defined(D3D9QUAKE) || defined(ANDROID) || defined(FTE_TARGET_WEB)
		#define sizeof_index_t 2
	#endif
#endif
#if sizeof_index_t == 2
	#define GL_INDEX_TYPE GL_UNSIGNED_SHORT
	#define D3DFMT_QINDEX D3DFMT_INDEX16
	#define DXGI_FORMAT_INDEX_UINT DXGI_FORMAT_R16_UINT
	#define VK_INDEX_TYPE VK_INDEX_TYPE_UINT16
	typedef unsigned short index_t;
	#define MAX_INDICIES 0xffffu
#else
	#undef sizeof_index_t
	#define sizeof_index_t 4
	#define GL_INDEX_TYPE GL_UNSIGNED_INT
	#define D3DFMT_QINDEX D3DFMT_INDEX32
	#define DXGI_FORMAT_INDEX_UINT DXGI_FORMAT_R32_UINT
	#define VK_INDEX_TYPE VK_INDEX_TYPE_UINT32
	typedef unsigned int index_t;
	#define MAX_INDICIES 0x00ffffffu
#endif

//=============================================================================

//the eye doesn't see different colours in the same proportion.
//must add to slightly less than 1
#define NTSC_RED 0.299
#define NTSC_GREEN 0.587
#define NTSC_BLUE 0.114
#define NTSC_SUM (NTSC_RED + NTSC_GREEN + NTSC_BLUE)

typedef enum {
	RT_MODEL,
	RT_POLY,
	RT_SPRITE,
	RT_BEAM,
	RT_RAIL_CORE,
	RT_RAIL_RINGS,
	RT_LIGHTNING,
	RT_PORTALSURFACE,		// doesn't draw anything, just info for portals
	//q3 ones stop here.

	//fte ones start here
	RT_PORTALCAMERA,		// an alternative to RT_PORTALSURFACE.

	RT_MAX_REF_ENTITY_TYPE
} refEntityType_t;

typedef unsigned int skinid_t;	//skin 0 is 'unused'

//Only CSQC lighting-point submissions use this pending state; 0/1/2 retain their meanings.
#define MODEL_LIGHT_PENDING_POINT 4

struct dlight_s;
#define SRCLIGHT_MAX	4						//FTESurf Patch 1919: the lamps a model's shader works out itself (plugins/hl2/vbsp_model_lamps.h)
#define SRCLIGHT_VEC4S	(6 + 4*SRCLIGHT_MAX)	//entity_t.srclight
typedef struct entity_s
{
	//FIXME: instancing somehow. separate visentity+visinstance. only viable with full glsl though.
	//will need to generate a vbo somehow for the instances.

	int						keynum;			// for matching entities in different frames
	vec3_t					origin;
	vec3_t					angles;			// fixme: should be redundant.
	vec3_t					axis[3];

	vec4_t					shaderRGBAf; /*colormod+alpha, available for shaders to mix*/
	float					shaderTime;  /*timestamp, for syncing shader times to spawns*/
	vec3_t					glowmod;     /*meant to be a multiplier for the fullbrights*/

	int						light_known; /*0 unknown, 1 lit, 2 fullbright, MODEL_LIGHT_PENDING_POINT deferred*/
	vec3_t					light_avg;   /*midpoint level*/
	vec3_t					light_range; /*avg + this = max, avg - this = min*/
	vec3_t					light_dir;

	vec3_t					oldorigin;	/*for q2/q3 beams*/

	struct model_s			*model;			// NULL = no model
	int						skinnum;		// for Alias models
	//nettest Patch 131: Half-Life bodygroup selector.  GoldSrc packs every
	//bodypart's choice into one integer (index = sum(choice_i * base_i)) and
	//gl_hlmdl.c divides it back out per bodypart.  It read a hardcoded 0 until
	//now, so every studiomodel wore its default parts - Barney's holstered
	//pistol, the hgrunt's plain head, a corpse still gripping the gun it dropped.
	int						body;
	skinid_t				customskin;		// quake3 style skins

	int						playerindex;	//for qw skins
	int						topcolour;		//colourmapping
	int						bottomcolour;	//colourmapping
#ifdef HEXEN2
	int						h2playerclass;	//hexen2's quirky colourmapping
#endif

//	struct efrag_s			*efrag;			// linked list of efrags (FIXME)
//	int						visframe;		// last frame this entity was
											// found in an active leaf
											// only used for static objects
											
//	int						dlightframe;	// dynamic lighting
//	dlightbitmask_t			dlightbits;
	
// FIXME: could turn these into a union
//	int						trivial_accept;
//	struct mnode_s			*topnode;		// for bmodels, first world node
											//  that splits bmodel, or NULL if
											//  not split

	framestate_t			framestate;

	int flags;

	refEntityType_t rtype;
	float rotation;

	struct shader_s *forcedshader;

	pvscache_t pvscache; //for culling of csqc ents.

#ifdef PEXT_SCALE
	float scale;
#endif
#ifdef PEXT_FATNESS
	float fatness;
#endif
#ifdef HEXEN2
	int drawflags;
	int abslight;
#endif
	//nettest: APPEND-ONLY (prebuilt plugin ABI). baked static-prop per-vertex colours (RGBPROPLIGHT),
	//resolved per frame in R_CalcModelLighting; NULL = none. vertlightverts is their length (global vtx order).
	vec4_t					*vertlightcolors;
	int						vertlightverts;
	//FTESurf Patch 259: the same thing in RGBA BYTES, 4 bytes per vertex instead of 16.
	//Two forms rather than one because the two producers store different things: the Quake-side
	//RGBPROPLIGHT loader keeps a multiplier that deliberately exceeds 1 (r_propvertexlight_max
	//defaults to 3), which a normalised ubyte attribute cannot represent, while the HL2 .vhv path
	//normalises its multiplier to peak exactly 1 and folds the gain into the entity's base light --
	//so bytes are lossless there, and 4x smaller both in RAM and in what the driver reads per draw.
	//Whichever is set is bound to VATTR_COLOUR by R_GAlias_DrawBatch; vertlightverts is the length
	//of either, in the model's GLOBAL vertex order. Never both.
	qbyte					*vertlightbytes;
	//FTESurf Patch 268 C: Source's six-face ambient cube for this entity -- LINEAR light, WORLD axes,
	//+x -x +y -y +z -z.  Filled by the hl2 plugin for its static props (HL2_CalcModelLighting) and read
	//only by vertexlit.glsl's #BUMPCUBE, as a ratio, so its scale is irrelevant and all zeros means
	//"no cube", which the shader turns into exactly 1.0.  R_CalcModelLighting clears it, like
	//vertlightbytes above and for the same recycled-slot reason.  APPEND-ONLY as above; being a header
	//change, every plugin has to be rebuilt against it.
	vec3_t					light_cube[6];
	//Read only while light_known == MODEL_LIGHT_PENDING_POINT; all plugins must rebuild.
	vec3_t					light_samplepoint;
	//FTESurf Patch 1919: Source's lighting state (model_t.LightPointSource), uploaded as vertexlit.glsl's e_srclight:
	//[0..5] the ambient cube's faces (+x -x +y -y +z -z), [0][3] = 1 + the light count (0 = none: the light fold draws),
	//[1][3] = 1 when the sun is left to the live cascades;
	//lamp i at 6+4i, four vec4: colour and kind (0 point, 1 cone, 2 sun), place and power of the cone, the way it shines and
	//the cosine of the cone's outer edge, the three distance numbers and 1 / the width of the cone's edge.  Linear light, world
	//axes; written by ModelLamp_Pack, read by sys/model_lamps.h (FTESurf Patch 3040).  R_CalcModelLighting clears [0][3].
	//APPEND-ONLY as above.
	vec4_t					srclight[SRCLIGHT_VEC4S];
	vec4_t					portalplane; // P2439: posed model-space plane, RF_PORTALSLICE only. Rebuild plugins.
} entity_t;

#define MAX_GEOMSETS 32u
#define Q1UNSPECIFIED 0x00ffffff	//0xffRRGGBB or 0x0000000V are both valid values. so this is an otherwise-illegal value to say its not been set.
typedef struct
{
	int refcount;
	char skinname[MAX_QPATH];
	int nummappings;
	int maxmappings;
	qbyte geomset[MAX_GEOMSETS];	//allows selecting a single set of geometry from alternatives. this might be a can of worms.
#ifdef QWSKINS
	char qwskinname[MAX_QPATH];
	struct qwskin_s *qwskin;
	unsigned int q1upper;	//Q1UNSPECIFIED
	unsigned int q1lower;	//Q1UNSPECIFIED
	unsigned int h2class;	//Q1UNSPECIFIED. urgh.
#endif
	struct
	{
		char surface[MAX_QPATH];
		shader_t *shader;
		texnums_t texnums;
		int needsfree;	//which textures need to be freed.
	} mappings[1];
} skinfile_t;

// plane_t structure
typedef struct mplane_s
{
	vec3_t	normal;
	float	dist;
	qbyte	type;			// for texture axis selection and fast side tests
	qbyte	signbits;		// signx + signy<<1 + signz<<1
	qbyte	pad[2];
} mplane_t;
#define MAXFRUSTUMPLANES 7	//4 side, 1 near, 1 far (fog), 1 water plane.

typedef struct
{
	//note: uniforms expect specific padding/ordering. be really careful with reordering this
	vec3_t colour;		//w_fog[0].xyz
	float alpha;		//w_fog[0].w scales clamped fog value
	float density;		//w_fog[1].x egads, everyone has a different opinion.
	float depthbias;	//w_fog[1].y distance until the fog actually starts
	float glslpad1;		//w_fog[1].z
	float glslpad2;		//w_fog[1].w

//	float start;
//	float end;
//	float height;
//	float fadedepth;

	float time;	//timestamp for when its current.
} fogstate_t;
void CL_BlendFog(fogstate_t *result, fogstate_t *oldf, float time, fogstate_t *newf);
void CL_ResetFog(int fogtype);

typedef enum {
	STEREO_OFF,
	STEREO_QUAD,
	STEREO_RED_CYAN,
	STEREO_RED_BLUE,
	STEREO_RED_GREEN,
	STEREO_CROSSEYED,

	//these are internal methods and do not form part of any public API
	STEREO_LEFTONLY,
	STEREO_RIGHTONLY
} stereomethod_t;

typedef enum
{
	PROJ_STANDARD			= 0,
	PROJ_STEREOGRAPHIC		= 1,
	PROJ_FISHEYE			= 2,	//standard fisheye
	PROJ_PANORAMA			= 3,	//for nice panoramas
	PROJ_LAEA				= 4,	//lambert azimuthal equal-area 
	PROJ_EQUIRECTANGULAR	= 5,	//projects a sphere into 2d. used by vr screenshots.
	PROJ_PANINI       = 6		//like stereographic, but vertical lines stay straight.
} qprojection_t;

typedef struct {
	char texname[MAX_QPATH];
} rtname_t;
#define R_MAX_RENDERTARGETS 8

#ifndef R_MAX_RECURSE
#define R_MAX_RECURSE	6
#endif
extern int r_visdynamic;	/*FTESurf Patch 850, renderer.c*/
#define R_VS_KINDS 5	/*FTESurf Patch 868, renderer.c: r_viewstats' per-view times -- main, reflection, refraction, portal, 3D sky*/
int R_ViewStatsKind(void);
void R_ViewStatsEnter(int depth, double *t0, int *d0);
void R_ViewStatsLeave(int depth, double t0, int d0, int kind);
extern unsigned int r_vs_frames, r_vs_views[R_MAX_RECURSE], r_vs_skydrawn, r_vs_skyskipped, r_vs_entskipped;
extern unsigned int r_vs_capviews, r_vs_caphist[4];	//FTESurf Patch 1474: water/glass captures in this top-level view; views with 0..3+
enum {BE_CAPWHY_PLANE, BE_CAPWHY_RECORD, BE_CAPWHY_KINDS, BE_CAPWHY_CAMERA, BE_CAPWHY_DUE, BE_CAPWHY_ONECAMERA, BE_CAPWHY_N};
extern unsigned int r_vs_capwhy[BE_CAPWHY_N];	//FTESurf Patch 1477: a plane's keep that rendered both groups, by cause
#define RDFD_FOV 1
typedef struct refdef_s
{
	vrect_t		grect;				// game rectangle. fullscreen except for csqc/splitscreen/hud.
	vrect_t		vrect;				// subwindow in grect for 3d view. equal to grect if no hud.

	vec3_t		pvsorigin;			/*render the view using this point for pvs (useful for mirror views)*/
	vec3_t		vieworg;			/*logical view center*/
	vec3_t		viewangles;
	vec3_t		viewaxis[3];		/*forward, left, up (NOT RIGHT)*/
	vec3_t		eyeoffset;			/*world space, for vr screenies*/
	vec2_t		projectionoffset;	/*for off-centre rendering*/

	qboolean	base_known;			/*otherwise we do some fallback behaviour (ie: viewangles.0y0 and forcing input_angles)*/
	vec3_t		base_angles, base_origin; /*for vr output, overrides per-eye viewangles according to that eye's matrix.*/

	vec3_t		weaponmatrix[4];		/*forward/left/up/origin*/
	vec3_t		weaponmatrix_bob[4];	/*forward/left/up/origin*/

	float		fov_x, fov_y, afov;
	float		fovv_x, fovv_y;	//viewmodel fovs
	float		viewmodel_afov;	//P970: scene-only override: 0=default, -1=world, >0=weapon AFOV
	vec3_t		motionvel;		//FTESurf Patch 2276: VF_MOTIONVEL, the camera's velocity for r_speedblur (world units/s)
	qboolean	motionvel_known;	//set this frame by CSQC; otherwise the renderer estimates it from the camera
	float		mindist, maxdist;	//maxdist may be 0, for 'infinite', in which case mindist probably isn't valid either.

	qboolean	drawsbar;
	qboolean	drawcrosshair;
	int			flags;	//(Q2)RDF_ flags
	int			dirty;

	playerview_t *playerview;
//	int			currentplayernum;

	float		time;
//	float		waterheight;	//updated by the renderer. stuff sitting at this height generate ripple effects

	float		m_projection_std[16];	//projection matrix for normal stuff
	float		m_projection_view[16];	//projection matrix for the viewmodel. because people are weird.
	float		m_view[16];
	qbyte		*scenevis;			/*this is the vis that's currently being draw*/
	int			*sceneareas;		/*this is the area info for the camera (should normally be count+one area, but could be two areas near an opaque water plane)*/

	mplane_t	frustum[MAXFRUSTUMPLANES];
	int			frustum_numworldplanes;	//all but far, which isn't culled because this wouldn't cover the entire screen.
	int			frustum_numplanes;	//includes far plane (which is reduced with fog).

	fogstate_t	globalfog;
	float		hdr_value;

	vec3_t		skyroom_pos;		/*the camera position for sky rooms*/
	vec4_t		skyroom_spin;		/*the camera spin for sky rooms*/
	qboolean	skyroom_enabled;	/*whether a skyroom position is defined*/
	int			firstvisedict;		/*so we can skip visedicts in skies*/

	pxrect_t	pxrect;				/*vrect, but in pixels rather than virtual coords*/
	qboolean	externalview;		/*draw external models and not viewmodels*/
	int			recurse;			/*in a mirror/portal/half way through drawing something else*/

	/* FTESurf Patch 208: the aperture this view is confined to, if any.

	   FTE renders a portal's far scene over the WHOLE SCREEN and relies on the
	   ordinary world being drawn afterwards to paint back over everything except
	   the hole (SHADER_SORT_PORTAL is 3, SHADER_SORT_OPAQUE is 5).  On surf_kitsune
	   that repaint does not happen, and the far room covers the entire wall the
	   doorway is set into -- measured: r_portaldebug 1, which skips only the
	   recursed R_RenderScene, brings the wall straight back.

	   So the recursed frame is confined to the aperture's projected rectangle and
	   the leak stops being possible rather than stopping by luck.  This lives in
	   refdef_t because refdef_t is copied by value across the recursion
	   (gl_rmain.c GLR_DrawPortal), which makes save/restore and nested-aperture
	   intersection free.

	   portalclippx is the render TARGET identity -- pxrect.{x,y,width,maxheight}
	   as they were when the rectangle was measured.  An FBO path that retargets
	   pxrect no longer matches, and the clip drops itself for the duration; see
	   GLBE_ApplyScissor.  Read only by the GL backend: srect_t fractions mean
	   "of pxrect" there but "of the whole framebuffer" in D3D9/Vulkan.

	   Four floats rather than an srect_t so this header need not include merged.h. */
	qboolean	portalclip;			/*this view is clipped to a portal aperture*/
	float		portalcliprect[4];	/*x, y, width, height -- srect_t fractions, y from the BOTTOM*/
	int			portalclippx[4];	/*pxrect x, y, width, maxheight when measured*/

	qboolean	forcevis;			/*if true, vis comes from the forcedvis field instead of recalculated*/
	unsigned int	flipcull;		/*reflected/flipped view, requires inverted culling (should be set to SHADER_CULL_FLIPPED or 0 - its implemented as a xor)*/
	unsigned int	colourmask;		/*shaderbits mask. anything not here will be forced to 0. this is for red/green type stereo*/
	qboolean	useperspective;		/*not orthographic*/

	stereomethod_t stereomethod;
	rtname_t	rt_destcolour[R_MAX_RENDERTARGETS];	/*used for 2d. written by 3d*/
	rtname_t	rt_sourcecolour;	/*read by 2d. not used for 3d. */
	rtname_t	rt_depth;			/*read by 2d. used by 3d (renderbuffer used if not set)*/
	rtname_t	rt_ripplemap;		/*read by 2d. used by 3d (internal ripplemap buffer used if not set)*/
	rtname_t	nearenvmap;			/*provides a fallback endmap cubemap to render with*/

	qbyte		*forcedvis;			/*set if forcevis is set*/
	qboolean	areabitsknown;
	qbyte		areabits[MAX_MAP_AREA_BYTES];

	vec4_t		userdata[16];		/*for custom glsl*/

	qboolean	warndraw;			/*buggy gamecode likes drawing outside of te drawing logic*/

	qboolean	fixedview;			/*if true, use a fixed camera setup for out-of-body screenshots (usually to build cubemaps)*/
	vec3_t		fixedvieworg;
	vec3_t		fixedviewangles;

	vec3_t		skyroom_eye;		/*FTESurf Patch 758: vieworg when skyroom_pos was set*/
	float		skyroom_scale;		/*...and its parallax divisor, 0 for none (a fixed camera)*/
	float		m_projection_noclip[16];	/*FTESurf Patch 771: the root view's m_projection_std, which no portal's oblique near plane touches; the skyroom draws with it*/

	//FTESurf Patch 850. Added at the end: the hl2 plugin reads this struct by offset.
	int			visskipfrom, visskipto;	/*in a nested view, the outer views' own entities*/
	int			capturekind;		/*GLR_DrawPortal's type, 0 for a portal or the main view*/
	qboolean	insideportal;		/*a portal's view or one nested inside it*/
	qboolean	skyroom_noleafsky;	/*FTESurf Patch 880: the hl2 plugin found this view's eye leaf without 3D sky in its PVS*/
	qbyte		*sceneentvis;		/*FTESurf Patch 1698: this view's unclipped cluster PVS (PrepareFrame's entvis) for r_entpvs_source; NULL: none*/
	qboolean	sourcewaterfog;		/*GL chose authored Source water fog for this view, not a CSQC override*/
} refdef_t;

extern	refdef_t	r_refdef;
extern vec3_t	r_origin, vpn, vright, vup;

extern	struct texture_s	*r_notexture_mip;

extern	entity_t	r_worldentity;

void BE_GenModelBatches(struct batch_s **batches, const struct dlight_s *dl, unsigned int bemode, const qbyte *worldpvs, const int *worldareas);	//if dl, filters based upon the dlight.

//gl_alias.c
void R_GAliasFlushSkinCache(qboolean final);
float R_SourceLODMetric(float z);
void R_GAlias_DrawBatch(struct batch_s *batch);
qboolean R_AliasScreenRect(const struct batch_s *batch, const float *mvp, int *rect);	//FTESurf Patch 2765
void R_AliasBoxesForget(void);
void R_FindEntLeafs(struct model_s *w, pvscache_t *pc, const vec3_t mins, const vec3_t maxs);	//FTESurf Patch 1823 (renderer.c)
qboolean R_EntLeafsBox(const pvscache_t *pc, vec3_t mins, vec3_t maxs);
qboolean R_EntPVSSplit(struct model_s *wm, const vec3_t mins, const vec3_t maxs, const qbyte *pvs, int depth);	//gl_alias.c
void R_GAlias_GenerateBatches(entity_t *e, struct batch_s **batches);
struct galiasinfo_s;
struct shader_s *R_GAlias_SurfaceShader(entity_t *e, struct galiasinfo_s *inf, int surfnum, struct texnums_s **skin);	//FTESurf Patch 2463
void R_LightArraysByte_BGR(const entity_t *entity, vecV_t *coords, byte_vec4_t *colours, int vertcount, vec3_t *normals, qboolean colormod);
void R_LightArrays(const entity_t *entity, vecV_t *coords, avec4_t *colours, int vertcount, vec3_t *normals, float scale, qboolean colormod);

qboolean R_DrawSkyChain (struct batch_s *batch); /*called from the backend, and calls back into it*/
void R_InitSky (shader_t *shader, const char *skyname, uploadfmt_t fmt, qbyte *src, unsigned int width, unsigned int height);	/*generate q1 sky texnums*/

void R_Clutter_Emit(struct batch_s **batches);
void R_Clutter_Purge(void);

/*FTESurf Patch 2278: the OpenGL window depth the viewmodel never reaches, from m_projection_view as R_SetupGL left it: its
  point at infinity. R_SetupGL squeezes the viewmodel's depth with a constant shift in clip space, not in NDC, so the
  viewmodel lands in [0, this) -- about 0.667 -- and not in the [0, 1/3] its comment gives (a weapon part 20 units away is at
  ~0.63). The world reaches this depth about 3 x gl_mindist away; nearer, it reads as viewmodel too (closer than the player's
  hull lets the eye come to a wall). Orthographic (p[11] 0): the shift is exact, 1/3. Vulkan (no shift; its ftetransform
  maps z as (z+w)/2) puts the viewmodel in [0.33, this) and this limit holds there too.*/
static inline float R_ViewmodelDepthLimit(const float *projview)
{
	if (!projview[11])
		return 0.3333f;
	return bound(0, 0.5f + 0.5f * projview[10] / projview[11], 1);
}
/*FTESurf Patch 2471: a first-person scene polygon's projection (DRAWFLAG_VIEWMODEL, entity flag RF_VIEWFOV): the view's own
  x and y rows (its field of view, offsets and r_taa jitter: the polygon stays where the CSQC put it in the world) over the
  viewmodel's z and w rows (m_projection_view's squeezed depth: in front of the world, and viewmodel to R_ViewmodelDepthLimit).
  Column-major: row 2 is elements 2, 6, 10, 14; row 3 is 3, 7, 11, 15.*/
static inline void R_ViewFovDepthProjection(float *out)
{
	int i;
	memcpy(out, r_refdef.m_projection_std, sizeof(r_refdef.m_projection_std));
	for (i = 0; i < 16; i += 4)
	{
		out[i+2] = r_refdef.m_projection_view[i+2];
		out[i+3] = r_refdef.m_projection_view[i+3];
	}
}

/*FTESurf Patch 2701: the projection the GPU's vertices go through. Matrix4x4_CM_Projection_Offset's infinite far plane keeps
  its z row 2^-22 off the w row, so the GPU rounds z and w separately: at x 44000 a vertex's depth jittered by hundreds of
  D24 steps as the view turned and beat every lift and polygon offset (ramp wear, portals). With the rows equal the errors
  cancel in z/w. Every pass of a surface must use it (EQUAL depth tests). Not for anything that inverts the matrix or reads
  a depth back: the 2^-22 keeps a cleared depth finite there.*/
static inline void R_ExactDepthRow(float *proj)
{
	if (proj[11] == -1 && !proj[15] && !proj[2] && !proj[6] && proj[10] == (float)(1.0/(1<<22) - 1))
		proj[10] = -1;
}
/*the same matrix for a reader that inverts it*/
static inline void R_InvertibleDepthRow(float *out, const float *proj)
{
	memcpy(out, proj, sizeof(float)*16);
	if (out[11] == -1 && !out[15] && !out[2] && !out[6] && out[10] == -1)
		out[10] = (float)(1.0/(1<<22) - 1);
}

//r_surf.c
extern quint64_t r_map_serial;
void Surf_NewMap (struct model_s *worldmodel);
void Surf_PreNewMap(void);
void Surf_SetupFrame(void);	//determine pvs+viewcontents
void Surf_DrawWorld(void);
void Surf_GenBrushBatches(struct batch_s **batches, entity_t *ent);
void Surf_StainSurf(struct model_s *mod, struct msurface_s *surf, float *parms);
void Surf_AddStain(vec3_t org, float red, float green, float blue, float radius);
void Surf_LessenStains(void);
void Surf_WipeStains(void);
void Surf_DeInit(void);
void Surf_Clear(struct model_s *mod);
void Surf_BuildLightmaps(void);				//enables Surf_BuildModelLightmaps, calls it for each bsp.
void Surf_ClearSceneCache(void);			//stops Surf_BuildModelLightmaps from working.
void Surf_BuildModelLightmaps (struct model_s *m);	//rebuild lightmaps for a single bsp. beware of submodels.
qboolean Surf_NewMapPaints(void);			//true while a map loads: Surf_NewMap will build them all.
void Surf_RenderDynamicLightmaps (struct msurface_s *fa);
void Surf_RenderAmbientLightmaps (struct msurface_s *fa, int ambient);
int Surf_LightmapShift (struct model_s *model);
#define LMBLOCK_SIZE_MAX 2048	//single axis
typedef struct glRect_s {
	unsigned short l,t,r,b;
} glRect_t;
typedef unsigned char stmap;
struct mesh_s;
typedef struct {
	texid_t lightmap_texture;
	qboolean	modified;	//data was changed. consult rectchange to see the bounds.
	qboolean	external;	//the data was loaded from a file (q3bsp feature where we shouldn't be blending lightmaps at all)
	qboolean	hasdeluxe;	//says that the next lightmap index contains deluxemap info
	uploadfmt_t	fmt;		//texture format that we're using
	qbyte		pixbytes;	//yes, this means no compressed formats.
	int			width;
	int			height;
	glRect_t	rectchange;
	qbyte		*lightmaps;	//[pixbytes*LMBLOCK_WIDTH*LMBLOCK_HEIGHT];
	stmap		*stainmaps;	//[3*LMBLOCK_WIDTH*LMBLOCK_HEIGHT];	//rgb no a. added to lightmap for added (hopefully) speed.
#ifdef GLQUAKE
	int			pbo_handle;	//when set, lightmaps is a persistently mapped write-only pbo for us to scribble data into, ready to be copied to the actual texture without waiting for glTexSubImage to complete.
#endif
	//nettest (SUNVIS): baked per-luxel sun visibility for THIS page, at the SAME atlas coords as
	//the lightmap above — so the existing lmst texcoords sample it with no new varying and no
	//extra packing work.  Kept ON the page rather than interleaved like the deluxemap (which
	//lives at lmnum*2+1): a third interleave stride would mean auditing every *2 / +1 / &1 /
	//hasdeluxe site in the allocator, the page builder and the batch splitter.
	//Separately allocated, NOT inline after the struct, because the PBO path maps `lightmaps`
	//straight out of GPU memory.  NULL when the map has no SUNVIS lump — the shader then falls
	//back to a white texture and dynamic sun shadows behave exactly as they did before.
	//APPEND-ONLY (this struct is shared with prebuilt plugins).
	qbyte		*sunvis_pixels;		//width*height, 1 byte per luxel
	texid_t		sunvis_texture;
	qboolean	sunvis_modified;
} lightmapinfo_t;
extern lightmapinfo_t **lightmap;
extern int numlightmaps;

void QDECL Surf_RebuildLightmap_Callback (struct cvar_s *var, char *oldvalue);


void R_Sky_Register(void);
void R_SkyShutdown(void);
void R_SetSky(const char *skyname);
texid_t R_GetDefaultEnvmap(void);

#if defined(GLQUAKE)
void GLR_Init (void);
void GLR_InitTextures (void);
void GLR_InitEfrags (void);
void GLR_RenderView (void);		// must set r_refdef first
								// called whenever r_refdef or vid change
qboolean GLR_DrawPortal(struct batch_s *batch, struct batch_s **blist, struct batch_s *depthmasklist[2], int portaltype);	//FTESurf Patch 206: false when it refused to draw, so the caller does not mask an aperture with nothing behind it
void R_PortalApertureFrustum(struct batch_s *batch, const refdef_t *outer, float *vmat);
qboolean GLR_PortalWouldDraw(struct batch_s *batch);	//FTESurf Patch 206: the same verdict, without rendering -- for the two depth-mask loops
qboolean GLR_PortalWouldDrawAt(struct batch_s *batch, int level);	//...and at an explicit recursion level, for the loop that runs after the increment
void GLR_PortalBudgetBegin(struct batch_s **worldlist, struct batch_s *dynamiclist);	//FTESurf Patch 206: pick this view's r_portalmaxviews portals, largest first

void GLR_PushDlights (void);
void GLR_DrawWaterSurfaces (void);

void GLVID_DeInit (void);
void GLR_DeInit (void);
void GLSCR_DeInit (void);
void GLVID_Console_Resize(void);
#endif
int R_LightPoint (vec3_t p);
void R_RenderDlights (void);

typedef struct
{
	int allocated[LMBLOCK_SIZE_MAX];
	int firstlm;
	int lmnum;
	unsigned int width;
	unsigned int height;
	qboolean deluxe;
} lmalloc_t;
void Mod_LightmapAllocInit(lmalloc_t *lmallocator, qboolean hasdeluxe, unsigned int width, unsigned int height, int firstlm);	//firstlm is for debugging stray lightmap indexes
//void Mod_LightmapAllocDone(lmalloc_t *lmallocator, model_t *mod);
void Mod_LightmapAllocBlock(lmalloc_t *lmallocator, int w, int h, unsigned short *x, unsigned short *y, int *tnum);

enum imageflags
{
	/*warning: many of these flags only apply the first time it is requested*/
	IF_CLAMP			= 1<<0,		//disable texture coord wrapping.
	IF_NOMIPMAP			= 1<<1,		//disable mipmaps.
	IF_NEAREST			= 1<<2,		//force nearest
	IF_LINEAR			= 1<<3,		//force linear
	IF_UIPIC			= 1<<4,		//subject to texturemode2d
	IF_LDRCUBEFALLBACK	= 1<<5,		//Source: float replacement for a black baked cube under LDR lighting (distinct image cache entry)
	IF_SRGB				= 1<<6,		//texture data is srgb (read-as-linear)
	/*WARNING: If the above are changed, be sure to change shader pass flags*/

	IF_NOPICMIP			= 1<<7,
	IF_NOALPHA			= 1<<8,		/*hint rather than requirement*/
	IF_NOGAMMA			= 1<<9,		/*do not apply texture-based gamma*/
	IF_TEXTYPEMASK			= (1<<10) | (1<<11) | (1<<12), /*0=2d, 1=3d, 2=cubeface, 3=2d array texture*/
#define IF_TEXTYPESHIFT		10
#define IF_TEXTYPE_2D (PTI_2D<<IF_TEXTYPESHIFT)
#define IF_TEXTYPE_3D (PTI_3D<<IF_TEXTYPESHIFT)
#define IF_TEXTYPE_CUBE (PTI_CUBE<<IF_TEXTYPESHIFT)
#define IF_TEXTYPE_2D_ARRAY (PTI_2D_ARRAY<<IF_TEXTYPESHIFT)
#define IF_TEXTYPE_CUBE_ARRAY (PTI_CUBE_ARRAY<<IF_TEXTYPESHIFT)
#define IF_TEXTYPE_ANY (PTI_ANY<<IF_TEXTYPESHIFT)
	IF_MIPCAP			= 1<<13,	//allow the use of d_mipcap
	IF_PREMULTIPLYALPHA	= 1<<14,	//rgb *= alpha

	IF_HDRDECOMPRESS	= 1<<15,	//nettest: Source compressed-HDR (RGBS) face stored in a BGRA8 VTF — decode rgb*alpha*8 (linear read, Patch 1758) to float, sRGB-encoded under vid_srgb 0. Set via the $hdr: shader name prefix.
	IF_POINTMIP			= 1<<16,	//authored point sampling with filtered minification
	IF_INEXACT			= 1<<17,	//subdir info isn't to be used for matching

	IF_WORLDTEX			= 1<<18,	//gl_picmip_world
	IF_SPRITETEX		= 1<<19,	//gl_picmip_sprites
	IF_NOSRGB			= 1<<20,	//ignore srgb when loading. this is guarenteed to be linear, for normalmaps etc.

	IF_PALETTIZE		= 1<<21,	//convert+load it as an RTI_P8 texture for the current palette/colourmap
	IF_NOPURGE			= 1<<22,	//texture is not flushed when no more shaders refer to it (for C code that holds a permanant reference to it - still purged on vid_reloads though)
	IF_HIGHPRIORITY		= 1<<23,	//pushed to start of worker queue instead of end...
	IF_LOWPRIORITY		= 1<<24,	//
	IF_LOADNOW			= 1<<25,	/*hit the disk now, and delay the gl load until its actually needed. this is used only so that the width+height are known in advance. valid on worker threads.*/
	IF_NOPCX			= 1<<26,	/*block pcx format. meaning qw skins can use team colours and cropping*/
	IF_TRYBUMP			= 1<<27,	/*attempt to load _bump if the specified _norm texture wasn't found*/
	IF_RENDERTARGET		= 1<<28,	/*never loaded from disk, loading can't fail*/
	IF_EXACTEXTENSION	= 1<<29,	/*don't mangle extensions, use what is specified and ONLY that*/
	IF_NOREPLACE		= 1<<30,	/*don't load a replacement, for some reason*/
	IF_NOWORKER			= 1u<<31	/*don't pass the work to a loader thread. this gives fully synchronous loading. only valid from the main thread.*/
};

#define R_LoadTexture8(id,w,h,d,f,t)		Image_GetTexture(id, NULL, f, d, NULL, w, h, t?TF_TRANS8:TF_SOLID8)
#define R_LoadTexture32(id,w,h,d,f)			Image_GetTexture(id, NULL, f, d, NULL, w, h, TF_RGBA32)
#define R_LoadTextureFB(id,w,h,d,f)			Image_GetTexture(id, NULL, f, d, NULL, w, h, TF_TRANS8_FULLBRIGHT)
#define R_LoadTexture(id,w,h,fmt,d,fl)		Image_GetTexture(id, NULL, fl, d, NULL, w, h, fmt)

//nettest: dilate opaque RGB into fully-transparent texels of an RGBA8 image, so that
//mipmapping (ours or the driver's, neither of which weights colour by alpha) cannot bleed
//the keyed-out black back into the texels that survive an alpha test.
void Image_BleedTransparentRGB(qbyte *rgba, int width, int height);

image_t *Image_TextureIsValid(qintptr_t address);
image_t *Image_FindTexture	(const char *identifier, const char *subpath, unsigned int flags);
image_t *Image_CreateTexture(const char *identifier, const char *subpath, unsigned int flags);
image_t *QDECL Image_GetTexture	(const char *identifier, const char *subpath, unsigned int flags, void *fallbackdata, void *fallbackpalette, int fallbackwidth, int fallbackheight, uploadfmt_t fallbackfmt);
qboolean Image_UnloadTexture(image_t *tex);	//true if it did something.
void Image_DestroyTexture	(image_t *tex);
qboolean Image_LoadTextureFromMemory(texid_t tex, int flags, const char *iname, const char *fname, qbyte *filedata, int filesize);	//intended really for worker threads, but should be fine from the main thread too
qboolean Image_LocateHighResTexture(image_t *tex, flocation_t *bestloc, char *bestname, size_t bestnamesize, unsigned int *bestflags);
void Image_Upload			(texid_t tex, uploadfmt_t fmt, void *data, void *palette, int width, int height, int depth, unsigned int flags);
void Image_Purge(void);	//purge any textures which are not needed any more (releases memory, but doesn't give null pointers).
void Image_Readiness(int *total, int *pending, int *failed, int *unrequested);
double R_MapReadyImageStart(void);
void R_MapReadyImageDone(const char *name, double start, qboolean failed);
void Image_Init(void);
void Image_InitCore(void);	//nettest Patch 120d: renderer-independent half; safe (and required) with no renderer
void Image_Shutdown(void);
void Image_PrintInputFormatVersions(void); //for version info
qboolean Image_WriteKTXFile(const char *filename, enum fs_relative fsroot, struct pendingtextureinfo *mips);
qboolean Image_WriteDDSFile(const char *filename, enum fs_relative fsroot, struct pendingtextureinfo *mips);
void Image_BlockSizeForEncoding(uploadfmt_t encoding, unsigned int *blockbytes, unsigned int *blockwidth, unsigned int *blockheight, unsigned int *blockdepth);
const char *Image_FormatName(uploadfmt_t encoding);
qboolean Image_FormatHasAlpha(uploadfmt_t encoding);
image_t *Image_LoadTexture	(const char *identifier, int width, int height, uploadfmt_t fmt, void *data, unsigned int flags);
struct pendingtextureinfo *Image_LoadMipsFromMemory(int flags, const char *iname, const char *fname, qbyte *filedata, int filesize);
void Image_ChangeFormat(struct pendingtextureinfo *mips, qboolean *allowedformats, uploadfmt_t origfmt, const char *imagename);
void Image_Premultiply(struct pendingtextureinfo *mips);
void *Image_FlipImage(const void *inbuffer, void *outbuffer, int *inoutwidth, int *inoutheight, int pixelbytes, qboolean flipx, qboolean flipy, qboolean flipd);

typedef struct
{
	const char *loadername;
	size_t pendingtextureinfosize;
	qboolean canloadcubemaps;
	struct pendingtextureinfo *(*ReadImageFile)(unsigned int imgflags, const char *fname, qbyte *filedata, size_t filesize);
#define plugimageloaderfuncs_name "ImageLoader"
} plugimageloaderfuncs_t;
qboolean Image_RegisterLoader(void *module, plugimageloaderfuncs_t *loader);

//FTESurf Patch 3055: the particle effects a map brings in its own pak, made by the plugin that reads such maps.
typedef struct
{
	const char *looks;			//"r_part <name>" blocks and nothing else, or NULL
	size_t lookslen;
	const char *const *row;		//for the game code, see plugins/hl2/mapfx.c
	unsigned int numrows;
} mapeffects_t;
typedef struct
{
	const mapeffects_t *(QDECL *Load)(struct model_s *world);	//NULL: it has none. Good until the next Load.
#define plugmapeffectsfuncs_name "FTESurfMapEffects/1"
} plugmapeffectsfuncs_t;
qboolean CSQC_RegisterMapEffects(void *module, plugmapeffectsfuncs_t *funcs);	//NULL: forget what that module gave
qboolean CSQC_HasMapEffects(void);

#ifdef D3D8QUAKE
void		D3D8_Set2D (void);
void		D3D8_UpdateFiltering	(image_t *imagelist, int filtermip[3], int filterpic[3], int mipcap[2], float anis);
qboolean	D3D8_LoadTextureMips	(texid_t tex, const struct pendingtextureinfo *mips);
void		D3D8_DestroyTexture		(texid_t tex);
#endif
#ifdef D3D9QUAKE
void		D3D9_Set2D (void);
void		D3D9_UpdateFiltering	(image_t *imagelist, int filtermip[3], int filterpic[3], int mipcap[2], float lodbias, float anis);
qboolean	D3D9_LoadTextureMips	(texid_t tex, const struct pendingtextureinfo *mips);
void		D3D9_DestroyTexture		(texid_t tex);
#endif
#ifdef D3D11QUAKE
void		D3D11_UpdateFiltering	(image_t *imagelist, int filtermip[3], int filterpic[3], int mipcap[2], float lodbias, float anis);
qboolean	D3D11_LoadTextureMips	(texid_t tex, const struct pendingtextureinfo *mips);
void		D3D11_DestroyTexture	(texid_t tex);
#endif

//extern int image_width, image_height;
texid_t R_LoadReplacementTexture(const char *name, const char *subpath, unsigned int flags, void *lowres, int lowreswidth, int lowresheight, uploadfmt_t fmt);
texid_tf R_LoadHiResTexture(const char *name, const char *subpath, unsigned int flags);
texid_tf R_LoadBumpmapTexture(const char *name, const char *subpath);
void R_LoadNumberedLightTexture(struct dlight_s *dl, int cubetexnum);

extern	texid_t	particletexture;
extern	texid_t particlecqtexture;
extern	texid_t explosiontexture;
extern	texid_t balltexture;
extern	texid_t beamtexture;
extern	texid_t ptritexture;

skinid_t Mod_RegisterSkinFile(const char *skinname);
skinid_t Mod_ReadSkinFile(const char *skinname, const char *skintext);
void Mod_WipeSkin(skinid_t id, qboolean force);
skinfile_t *Mod_LookupSkin(skinid_t id);

void	Mod_Init (qboolean initial);
void Mod_Shutdown (qboolean final);
int Mod_TagNumForName(struct model_s *model, const char *name, int firsttag);
int Mod_SkinNumForName(struct model_s *model, int surfaceidx, const char *name);
int Mod_FrameNumForName(struct model_s *model, int surfaceidx, const char *name);
int Mod_FrameNumForAction(struct model_s *model, int surfaceidx, int actionid);
float Mod_GetFrameDuration(struct model_s *model, int surfaceidx, int frameno);

void Mod_ResortShaders(void);
void	Mod_ClearAll (void);
struct model_s *Mod_FindName (const char *name);
void	*Mod_Extradata (struct model_s *mod);	// handles caching
void	Mod_TouchModel (const char *name);
void Mod_RebuildLightmaps (void);

void Mod_NowLoadExternal(struct model_s *loadmodel);
void GLR_LoadSkys (void);
void R_BloomRegister(void);

int Mod_RegisterModelFormatText(void *module, const char *formatname, char *magictext, qboolean (QDECL *load) (struct model_s *mod, void *buffer, size_t fsize));
int Mod_RegisterModelFormatMagic(void *module, const char *formatname, qbyte *magic, size_t magicsize, qboolean (QDECL *load) (struct model_s *mod, void *buffer, size_t fsize));
void Mod_UnRegisterModelFormat(void *module, int idx);
void Mod_UnRegisterAllModelFormats(void *module);
void Mod_ModelLoaded(void *ctx, void *data, size_t a, size_t b);
void Mod_SubmodelLoaded(struct model_s *mod, int state);

#ifdef RUNTIMELIGHTING
struct relight_ctx_s;
struct llightinfo_s;
void LightPlane (struct relight_ctx_s *ctx, struct llightinfo_s *threadctx, lightstyleindex_t surf_styles[MAXCPULIGHTMAPS], unsigned int *surf_expsamples, qbyte *surf_rgbsamples, qbyte *surf_deluxesamples, vec4_t surf_plane, vec4_t surf_texplanes[2], vec2_t exactmins, vec2_t exactmaxs, int texmins[2], int texsize[2], float lmscale);	//special version that doesn't know what a face is or anything.
struct relight_ctx_s *LightStartup(struct relight_ctx_s *ctx, struct model_s *model, qboolean shadows, qboolean skiplit);
void LightReloadEntities(struct relight_ctx_s *ctx, const char *entstring, qboolean ignorestyles);
void LightShutdown(struct relight_ctx_s *ctx, struct model_s *model);
extern const size_t lightthreadctxsize;

qboolean RelightSetup (struct model_s *model, size_t lightsamples, qboolean generatelit);
void RelightThink (void);
const char *RelightGetProgress(float *progress);	//reports filename and progress
void RelightTerminate(struct model_s *mod);	//NULL acts as a wildcard
#endif

struct builddata_s
{
	void (*buildfunc)(struct model_s *mod, struct msurface_s *surf, struct builddata_s *bd);
	qboolean paintlightmaps;
	void *facedata;
};
void Mod_Batches_Build(struct model_s *mod, struct builddata_s *bd);
//FTESurf Patch 2303: the parts r_wireframe_* turn on (renderer.c)
#define R_WF_BRUSH	0
#define R_WF_DISP	1
#define R_WF_MODEL	2
#define R_WF_VMODEL	3
#define R_WF_OTHER	4
#define R_WF_SPRITE	5	//FTESurf Patch 2325
#define R_WF_PARTICLE	6
#define R_WF_CLIP	7	//cl_ents.c CLQ1_AddWireframeTools: player clip brushes
#define R_WF_TRIGGER	8	//... and trigger_* brush entities
int R_WireframeMode(int kind);
qboolean R_WireframeAny(void);
void R_WireframeColour(int kind, vec4_t out);
float R_WireframeToolsDist(void);	//FTESurf Patch 2325
float R_WireframeWidth(void);
shader_t *Mod_RegisterBasicShader(struct model_s *mod, const char *texname, unsigned int usageflags, const char *shadertext, uploadfmt_t pixelfmt, unsigned int width, unsigned int height, void *pixeldata, void *palettedata);

extern struct model_s		*currentmodel;

void Media_CaptureDemoEnd(void);
void Media_RecordFrame (void);
qboolean Media_PausedDemo (qboolean fortiming);
int Media_Capturing (void);
qboolean Media_CaptureHideHud(void);
double Media_TweekCaptureFrameTime(double oldtime, double time);
void Media_WriteCurrentTrack(sizebuf_t *buf);
void Media_VideoRestarting(void);
void Media_VideoRestarted(void);

void MYgluPerspective(double fovx, double fovy, double zNear, double zFar);

void	R_PushDlights				(void);
void R_SetFrustum (float projmat[16], float viewmat[16]);
void R_SetRenderer(rendererinfo_t *ri);
int R_MenuRenderer(float action, qboolean local);
int VK_FSR4_Install(qboolean start);	//FTESurf Patch 2703: vk_fsr.inc, only with VKQUAKE
qboolean R_RegisterRenderer(void *module, rendererinfo_t *ri);
struct plugvrfuncs_s;
qboolean R_RegisterVRDriver(void *module, struct plugvrfuncs_s *vrfuncs);
qboolean R_UnRegisterModule(void *module);
void R_AnimateLight (void);
void R_UpdateHDR(vec3_t org);
#define SOURCE_AE_ROWS 32
#define SOURCE_AE_COLS 64
extern cvar_t r_exposure, r_autoexposure, r_autoexposure_rate, r_autoexposure_current, r_autoexposure_sky, r_autoexposure_prebloom;
extern float r_autoexposure_value;
float R_MapBrightness(void);	//FTESurf Patch 2880: r_mapbrightness, in range
float R_FixedExposure(void);	//r_exposure times that, linear
double R_SourceExposureClock(void);	//FTESurf Patch 2318: the clock automatic exposure eases and samples on
qboolean R_SourceExposureSampleDue(double now, double lastread, const vec3_t sampledorg);
void R_SourceExposureApply(float *target, float measured, double captured, double integrated);
void R_SourceExposureTrace(const char *renderer, const char *phase, double sampleclock, float sampledexposure, float target);
void R_ExposedFogColour(vec3_t out);
float R_SourceExposureMeasure(const qbyte *rows, int width, qboolean bgra, float readexposure);
void R_UpdateLightStyle(unsigned int style, const char *stylestring, float r, float g, float b);
void R_BumpLightstyles(unsigned int maxstyle);	//bumps the cl_max_lightstyles array size, if needed.
qboolean R_CalcModelLighting(entity_t *e, struct model_s *clmodel);

//interactive water ripples: transient expanding-ring disturbances summed on top of the
//r_waterripple ambient wave by the DEFORMV_RIPPLE shader deform.  Sources are spawned by
//gameplay (a splash, a bullet hitting water, a prop dropping in, a player wading) via
//R_AddWaterRipple / the addwaterripple CSQC builtin, stamped with r_refdef.time, and aged out
//by lifetime.  Held in a fixed ring buffer read by the renderer's deform pass (main thread only).
typedef struct
{
	vec3_t	origin;		//world-space centre (only xy is used by the deform)
	float	starttime;	//r_refdef.time when spawned
	float	amp;		//peak height in world units
	float	size;		//ring band spatial scale in world units (also sets the ripple wavelength)
	float	speed;		//how fast the ring radius expands, world units/sec
	float	lifetime;	//seconds until the ring has fully faded
} waterripple_t;
#define MAX_WATERRIPPLES 64
extern waterripple_t r_waterripples[MAX_WATERRIPPLES];
void R_AddWaterRipple(const vec3_t org, float amp, float size, float speed, float lifetime);
qboolean R_EntityDominantLightDir(const entity_t *ce, vec3_t out);	//nettest P108/P110: per-entity WORLD-space dominant light dir (toward the light). false = no per-entity info, caller falls back to r_sun_dir.
float R_PointSunVis(struct model_s *world, const vec3_t org);	//nettest: baked sun visibility 0..1 (1=fully sunlit) at org; -1 = no SUNVIS lump / sample miss.
void Sh_DrawFakeShadowAtlasOverlay(void);	//nettest: r_shadows_propshadows_showatlas 2d debug view of the fake-shadow atlas (no-op unless set).
struct texture_s *R_TextureAnimation (int frame, struct texture_s *base);	//mostly deprecated, only lingers for rtlights so world only.
struct texture_s *R_TextureAnimation_Q2 (struct texture_s *base);	//mostly deprecated, only lingers for rtlights so world only.
void RQ_Init(void);
void RQ_Shutdown(void);

qboolean WritePCXfile (const char *filename, enum fs_relative fsroot, qbyte *data, int width, int height, int rowbytes, qbyte *palette, qboolean upload); //data is 8bit.
qbyte *ReadPCXFile(qbyte *buf, int length, int *width, int *height);
void *ReadTargaFile(qbyte *buf, int length, int *width, int *height, uploadfmt_t *format, qboolean greyonly, uploadfmt_t forceformat);
qbyte *ReadPNGFile(const char *fname, qbyte *buf, int length, int *width, int *height, uploadfmt_t *format, qboolean force_rgb32);
qbyte *ReadPCXPalette(qbyte *buf, int len, qbyte *out);
#ifdef IMAGEFMT_PVR
qbyte *ReadPVRFile(qbyte *buf, int len, int *width, int *height, uploadfmt_t *format, qboolean force_rgba8);
#endif

qbyte *ReadRawImageFile(qbyte *buf, int len, int *width, int *height, uploadfmt_t *format, qboolean force_rgba8, const char *fname);
void *Image_ResampleTexture (uploadfmt_t format, const void *in, int inwidth, int inheight, void *out,  int outwidth, int outheight);
void Image_ReadExternalAlpha(qbyte *rgbadata, size_t imgwidth, size_t imgheight, const char *fname, uploadfmt_t *format);
void BoostGamma(qbyte *rgba, int width, int height, uploadfmt_t fmt);
void SaturateR8G8B8(qbyte *data, int size, float sat);
void AddOcranaLEDsIndexed (qbyte *image, int h, int w);

void Renderer_Init(void);
qboolean R_HL2WaterBudgetSupported(void);
qboolean R_HL2WaterScreenSupported(void);	//FTESurf Patch 1020
void Renderer_Start(void);
qboolean Renderer_Started(void);
void R_ShutdownRenderer(qboolean videotoo);
void R_RestartRenderer_f (void);//this goes here so we can save some stack when first initing the sw renderer.

//used to live in glquake.h
qbyte GetPaletteIndexRange(int first, int stop, int red, int green, int blue);
qbyte GetPaletteIndex(int red, int green, int blue);
extern	cvar_t	r_norefresh;
extern	cvar_t	r_drawentities;
extern	cvar_t	r_drawworld;
extern	cvar_t	r_drawviewmodel;
extern	cvar_t	r_drawviewmodelinvis;
extern	cvar_t	r_speeds;
extern	cvar_t	r_waterwarp;
extern	cvar_t	r_fullbright;
extern	cvar_t	r_lightmap;
extern	cvar_t	r_glsl_offsetmapping;
extern	cvar_t	r_skyfog;	//additional fog alpha on sky
extern	cvar_t	r_shadow_playershadows;
extern	cvar_t	r_shadow_realtime_dlight, r_shadow_realtime_dlight_shadows;
extern	cvar_t	r_shadows_bmodels;	//nettest: 0 = only models + the world cast shadows, not func_ brush entities. Read in Surf_GenBrushBatches.
extern	cvar_t	r_hidetextures;		//nettest: comma-separated BSP texture names to draw as nothing. Read in Mod_FinishTexture (gl_model.c).
extern	cvar_t	r_goldsrc_worldmask;//nettest: GoldSrc '{' textures draw opaque on world faces. Read in Mod_MaskedTextureIsWorldOnly (gl_model.c).
extern	cvar_t	r_texdiag;		//nettest: per-texture load diagnostic (gl_model.c).
extern	cvar_t	r_hldetail;		//FTESurf Patch 2231: GoldSrc detail textures (gl_model.c).
extern	cvar_t	r_shadow_realtime_dlight_ambient;
extern	cvar_t	r_shadow_realtime_dlight_diffuse;
extern	cvar_t	r_shadow_realtime_dlight_specular;
extern	cvar_t	r_shadow_realtime_world, r_shadow_realtime_world_shadows, r_shadow_realtime_world_lightmaps, r_shadow_realtime_world_importlightentitiesfrommap;
extern	float r_shadow_realtime_world_lightmaps_force;
extern	cvar_t	r_shadow_raytrace;
extern	cvar_t	r_shadow_shadowmapping;
extern	cvar_t	r_halfrate;
extern	cvar_t	r_mirroralpha;
extern	cvar_t	r_wateralpha;
extern	cvar_t	r_lavaalpha;
extern	cvar_t	r_slimealpha;
extern	cvar_t	r_telealpha;
extern	cvar_t	r_wateralpha_extendpvs;
extern	cvar_t	r_hlwater_entalpha;
extern	cvar_t	r_waterripple;
extern	cvar_t	r_waterripple_tess;
extern	cvar_t	r_waterripple_speed;
extern	cvar_t	r_waterripple_react;	//interactive ripples: splashes/impacts spawn expanding rings on the water mesh
extern	cvar_t	r_waterstyle;
extern	cvar_t	r_lavastyle;
extern	cvar_t	r_slimestyle;
extern	cvar_t	r_telestyle;
extern	cvar_t	r_dynamic;
extern qboolean r_dlightlightmaps;
extern	cvar_t	r_temporalscenecache;
extern	cvar_t	r_novis;
/*
FTESurf build 17.  r_voidvis is the cvar; r_voidview is "this primary view is in
the void with a noclipping player, and r_voidvis agrees" -- written once per view
in Surf_SetupFrame and read by the entity gates in CL_LinkStaticEntities and
BE_GenModelBatches.  Declared here because those three live in three files.
*/
extern	cvar_t	r_voidvis;
extern	cvar_t	r_voidscene;
qboolean Surf_WorldOnlyView(playerview_t *pv);
extern	cvar_t	r_blendsort;	//FTESurf Patch 218 -- see the essay in renderer.c
extern	cvar_t	r_blendcache;	//FTESurf Patch 1409
extern	cvar_t	r_blendsort_boxes;	//FTESurf Patch 1457
extern	cvar_t	r_blendsort_lazy;	//FTESurf Patch 1463
extern	cvar_t	r_blendsort_clipcull;	//FTESurf Patch 1465
extern	cvar_t	r_blendsort_cert;	//FTESurf Patch 1465
extern	cvar_t	r_blendsort_retry;	//FTESurf Patch 1490
void GLBE_BlendCentresFlush(void);	//FTESurf Patch 1409
extern	qboolean r_voidview;
/*
FTESurf build 19.  The entity census behind that decision, written by
BE_GenModelBatches and printed by Surf_VoidVisReport -- see the block above them
in r_surf.c for why the count is taken where the entities are CONSUMED.
*/
extern	int	r_voidvis_edicts;
extern	int	r_voidvis_brush;
extern	int	r_voidvis_dropped;
extern	cvar_t	r_netgraph;
extern	cvar_t	net_graph, net_graphpos, net_graphheight;	//FTESurf Patch 1901
extern	cvar_t	r_pipelinehud;	//FTESurf Patch 2197

typedef enum
{
	PIPELINE_VRR_UNKNOWN,
	PIPELINE_VRR_ACTIVE,
	PIPELINE_VRR_FIXED,
	PIPELINE_VRR_ENABLED,
	PIPELINE_VRR_DISABLED
} pipelinevrr_t;

/*FTESurf Patch 2197: r_pipelinehud's readings. The window system fills the present path, the renderer the frame
  timings; cl_screen.c averages and draws them. Times are Sys_DoubleTime seconds; -1 = not known on this path.*/
typedef struct
{
	const char *winsys;		//"Wayland", "X11", "Windows", ...
	int syncobj;			//Wayland: the compositor offers explicit sync (wp_linux_drm_syncobj_manager_v1); -1 n/a
	int tearing;			//Wayland: -1 n/a, 0 no tearing-control protocol, 1 asked for vsync, 2 asked to tear
	int presentation;		//1: the compositor reports when frames are shown (wp_presentation)
	int fullscreen;
	float outputhz;			//the output's current mode, 0 unknown
	const char *vkpresent;	//Vulkan: the swapchain's present mode
	const char *vkdevice;	//FTESurf Patch 2204: Vulkan: the GPU
	const char *vkdriver;	//and its driver and version
	pipelinevrr_t vrr;
	char vrroutput[32];		//connector name, when the driver supplied the state
} pipelineinfo_t;
extern pipelineinfo_t pipelineinfo;
extern cvar_t vid_gpu_kind;	//FTESurf Patch 2726: set by whichever renderer starts
qboolean R_PipelineHud_Active(void);
void R_PipelineHud_FrameInput(void);	//the frame reads its input (cl_main.c)
void R_PipelineHud_Swap(double swapstart, double swapend, float gpubehind);	//the frame's swap (gl_screen.c)
void R_PipelineHud_GPUDone(unsigned int frame, double cpudone, double gpuspan);	//its GPU work finished (cpudone: CPU clock)
void R_PipelineHud_Presented(unsigned int frame, double shown, double refresh, unsigned int flags);	//Wayland feedback
void R_PipelineHud_Discarded(unsigned int frame);
unsigned int R_PipelineHud_Frame(void);	//the frame being built, for tagging GPU queries and feedback
extern	cvar_t	r_deluxemapping_cvar;
extern	qboolean r_deluxemapping;
#ifdef RTLIGHTS
extern	qboolean r_fakeshadows; //enables the use of ortho model-only shadows
#endif
extern	float	r_blobshadows;
extern	cvar_t r_softwarebanding_cvar;
extern	qboolean r_softwarebanding;
extern	cvar_t r_lightprepass_cvar;
extern	int r_lightprepass;	//0=off,1=16bit,2=32bit

extern cvar_t	r_xflip;

extern cvar_t gl_mindist, gl_maxdist;
extern	cvar_t	r_clear;
extern	cvar_t	r_clearcolour;
extern	cvar_t	gl_poly;
extern	cvar_t	gl_affinemodels;
extern	cvar_t r_renderscale;
extern	cvar_t	gl_nohwblend;
extern	cvar_t	r_coronas, r_coronas_intensity, r_coronas_occlusion, r_coronas_mindist, r_coronas_fadedist, r_flashblend, r_flashblendscale;
extern	cvar_t	r_lightstylesmooth;
extern	cvar_t	r_lightstylesmooth_limit;
extern	cvar_t	r_lightstylespeed;
extern	cvar_t	r_lightstylescale;
extern	cvar_t	r_lightmap_scale;
#ifdef QWSKINS
extern	cvar_t	gl_nocolors;
#endif
extern	cvar_t	gl_load24bit;
extern	cvar_t	gl_finish;

extern	cvar_t	gl_max_size;
extern	cvar_t	gl_playermip;

extern  cvar_t	r_lightmap_saturation;

#ifdef FTEPLUGIN	//evil hack... boo hiss.
extern cvar_t *cvar_r_meshpitch;
extern cvar_t *cvar_r_meshroll;
#define r_meshpitch (*cvar_r_meshpitch)
#define r_meshroll (*cvar_r_meshroll)
#else
extern cvar_t r_meshpitch;
extern cvar_t r_meshroll;	//gah!
#endif
extern cvar_t vid_hardwaregamma;

enum {
	RSPEED_TOTALREFRESH,
	RSPEED_CSQCPHYSICS,
	RSPEED_CSQCREDRAW,
	RSPEED_LINKENTITIES,
	RSPEED_WORLDNODE,
	RSPEED_DYNAMIC,
	RSPEED_FAKESHADOWS,	//nettest: Sh_GenerateFakeShadows -- was in NO bucket, see gl_backend.c
	//nettest: split of the 429us FAKESHADOWS bucket, because the two halves want completely
	//different fixes and guessing which dominates has been wrong every time this session.
	//CLASSIFY is Sh_GeneratePropShadowsAtlas's per-caster loop (lamp ownership, sun-vis, LOS
	//traces) -- pure CPU, and it has no distance or frustum rejection at all before the
	//expensive work.  ENTDRAW is GLBE_BaseEntTextures inside Sh_GenShadowFace, which the engine
	//itself flags at gl_shadow.c:2676 as walking the entity list up to 6 times per frame per
	//entity.  Both live faces pass smesh=NULL, so NO world geometry is rendered into the atlas;
	//between them these two should account for essentially all of it.
	RSPEED_SHADOW_CLASSIFY,
	RSPEED_SHADOW_ENTDRAW,
	//nettest: CL_SetSolidEntities + CL_TransitionEntities + CL_PredictMove, which run inside the
	//CSQC Drawing bracket but in no child bucket.  See pr_csqc.c.
	RSPEED_CSQC_PREDICT,
	//nettest: the PR_ExecuteProgram(CSQC_UpdateView) call itself, builtins included. See pr_csqc.c.
	RSPEED_CSQC_QCVIEW,
	RSPEED_POSTPROC,	//nettest: FBO resolve + postproc chain + bloom -- was in NO bucket
	RSPEED_RSPEEDSHOW,	//nettest: the cost of DRAWING this very table -- was in NO bucket
	//nettest: the five gaps in GLSCR_UpdateScreen.  Between them these cover EVERY statement in
	//that function that was not already inside CSQCREDRAW / 2D / PALETTEFLASHES / RSPEEDSHOW /
	//PRESENT, so "Total refresh" is now forced to reconcile with its children instead of leaving
	//a ~1100us residual for us to guess at.
	RSPEED_SCR_SETUP,	//prologue: srgb, Shader_DoReload, console setup, r_clear
	RSPEED_SCR_COMPOSITE,	//GL_Set2D(false) after the 3d view + the noworld fallback
	RSPEED_SCR_BRIGHTEN,	//R2D_BrightenScreen + Media_RecordFrame
	RSPEED_SCR_PACING,	//sys_framepacing GPU drain + paced hold either side of the swap
	RSPEED_SCR_RESET,	//qglGetGraphicsResetStatus -- a driver round-trip run every frame
	RSPEED_OPAQUE,
	RSPEED_RTLIGHTS,
	RSPEED_TRANSPARENTS,
	RSPEED_PROTOCOL,
	RSPEED_PARTICLES,
	RSPEED_PARTICLESDRAW,
	RSPEED_PALETTEFLASHES,
	RSPEED_2D,
	RSPEED_SERVER,
	RSPEED_AUDIO,
	RSPEED_SETUP,
	RSPEED_SUBMIT,
	RSPEED_PRESENT,
	RSPEED_ACQUIRE,
	//FTESurf Patch 782 (r_budget): the host frame's own work from its top to its end, the pieces of
	//it that were in no bucket, the server frames run on the between-frames path, and the world
	//model's PrepareFrame (for a Source map: the hl2 plugin's vis and static props).
	RSPEED_HOSTWORK,
	RSPEED_MAINTHREAD,
	RSPEED_INPUT,
	RSPEED_SERVERIDLE,
	RSPEED_WORLDPREPARE,

	RSPEED_MAX
};
extern int rspeeds[RSPEED_MAX];

//FTESurf Patch 782: what r_budget's GPU half is split into, by GL timestamp queries.
enum {
	GPUB_OTHER,			//clears, view setup, uploads: anything not in a pass below
	GPUB_WAIT,			//stretches where the CPU is busy elsewhere (QC, the world walk) and the GPU may sit idle
	GPUB_WORLD,
	GPUB_MODELS,
	GPUB_SKY,
	GPUB_SKYROOM,		//the 3D sky's own view
	GPUB_PORTALS,		//nested views: portals, mirrors, reflections
	GPUB_SHADOWS,
	GPUB_LIGHTS,
	GPUB_TRANSPARENT,
	GPUB_POSTPROC,
	GPUB_2D,			//the HUD, menus and console, after the 3D view's post-processing
	GPUB_MAX
};
//sums of finished frames since the last call, in milliseconds; returns how many frames (0: none, or no timer queries)
int R_BudgetGPUCollect(double ms[GPUB_MAX], double *total);
extern int r2d_coverage;	//FTESurf Patch 871: CSQC's VF_RT_COVERAGE, set only while its 2D target is bound
#ifdef GLQUAKE
qboolean GLBE_CoverageSupported(void);	//FTESurf Patch 871: FTESURF_2D_COVERAGE
#endif
#ifdef VKQUAKE
qboolean VK_RenderTargets3DSupported(void);	//FTESURF_RENDERTARGETS_3D on Vulkan
#endif
extern int r_speeds_timing;	//Patch 782: r_speeds >= 2 or r_budget, latched once per host frame

enum {
	RQUANT_MSECS,	//old r_speeds
	RQUANT_PRIMITIVEINDICIES,
	RQUANT_DRAWS,
	RQUANT_ENTBATCHES,
	RQUANT_WORLDBATCHES,
	RQUANT_2DBATCHES,

	RQUANT_SHADOWINDICIES,
	RQUANT_SHADOWEDGES,
	RQUANT_SHADOWSIDES,
	RQUANT_LITFACES,

	RQUANT_RTLIGHT_DRAWN,
	RQUANT_RTLIGHT_CULL_FRUSTUM,
	RQUANT_RTLIGHT_CULL_PVS,
	RQUANT_RTLIGHT_CULL_SCISSOR,

	RQUANT_MODELLIGHTSAMPLE,	//Patch 105: props that re-walked the world lightmap this frame (r_modellight_cache misses)

	RQUANT_MAX
};
extern int rquant[RQUANT_MAX];

#define RQuantAdd(type,quant) rquant[type] += quant

#if 0//defined(NDEBUG) || !defined(_WIN32)
#define RSpeedLocals()
#define RSpeedMark()
#define RSpeedRemark()
#define RSpeedEnd(spt)
#else
/*FTESurf Patch 782: a bracket opens at a nesting depth and, closing, hands its time to the bracket
  it sits in, so rspeeds_self[] is each bucket's own time however the brackets happen to nest (a
  portal view's world walk inside "opaque", lightmaps inside the hl2 plugin's PrepareFrame).
  Gated on r_speeds_timing, latched per host frame, not the cvar.  Main thread only.*/
double RSpeed_Begin(int *depth);
void RSpeed_Finish(int spt, double start, int depth);
extern double rspeeds_self[RSPEED_MAX];
extern int rspeed_depth;
#define RSpeedLocals() double rsp; int rspd
#define RSpeedMark() int rspd; double rsp = RSpeed_Begin(&rspd)
#define RSpeedRemark() rsp = RSpeed_Begin(&rspd)
#define RSpeedEnd(spt) RSpeed_Finish(spt, rsp, rspd)
#endif
