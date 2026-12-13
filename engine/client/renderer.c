#include "quakedef.h"
#include "winquake.h"
#include "pr_common.h"
#include "gl_draw.h"
#include "shader.h"
#include "glquake.h"
#include "vr.h"
#include "r_latewarp.h"	//FTESurf Patch 1914
#include <string.h>

#ifdef __GLIBC__
#include <malloc.h>	//for malloc_trim
#endif


#define DEFAULT_WIDTH 640
#define DEFAULT_HEIGHT 480
#define DEFAULT_BPP 32

refdef_t	r_refdef;
vec3_t		r_origin, vpn, vright, vup;
entity_t	r_worldentity;
entity_t	*currententity;	//nnggh
int			r_framecount;
qboolean	r_forceheadless;
struct texture_s	*r_notexture_mip;

int	r_blockvidrestart;	//'block' is a bit of a misnomer. 0=filesystem, configs, cinematics, video are all okay as they are. 1=starting up, waiting for filesystem, will restart after. 2=configs execed, but still need cinematics. 3=video will be restarted without any other init needed
int r_regsequence;

int rspeeds[RSPEED_MAX];
int rquant[RQUANT_MAX];

#ifdef GLQUAKE
void GLBE_BlendTrace_f(void);
#endif

static void R_RegisterBuiltinRenderers(void);
void R_InitParticleTexture (void);
void R_RestartRenderer (rendererstate_t *newr);
static void R_UpdateRendererOpts(void);

qboolean vid_isfullscreen;
//FTESurf Patch 1611: set by a video backend that can change fullscreen state on the live window (Wayland);
//R_SetFullscreenMode tries it before a renderer restart. Returns false to ask for the restart after all.
qboolean (*VID_SetFullscreenLive)(int fullscreen, int width, int height);

#define VIDCOMMANDGROUP "Video config"
#define GRAPHICALNICETIES "Graphical Nicaties"	//or eyecandy, which ever you prefer.
#define SCREENOPTIONS	"Screen Options"

#define GLRENDEREROPTIONS	"GL Renderer Options" //fixme: often used for generic cvars that apply to more than just gl...
#define D3DRENDEREROPTIONS	"D3D Renderer Options"

unsigned int	d_8to24rgbtable[256];
unsigned int	d_8to24srgbtable[256];
unsigned int	d_8to24bgrtable[256];
unsigned int	d_quaketo24srgbtable[256];

extern int gl_anisotropy_factor;

// callbacks used for cvars
void QDECL SCR_Viewsize_Callback (struct cvar_s *var, char *oldvalue);
void QDECL SCR_Fov_Callback (struct cvar_s *var, char *oldvalue);
void QDECL Image_TextureMode_Callback (struct cvar_s *var, char *oldvalue);
static void QDECL R_Lightmap_Format_Changed(struct cvar_s *var, char *oldvalue)
{
	if (qrenderer)
		Surf_BuildLightmaps();
}
static void QDECL R_HDR_FramebufferFormat_Changed(struct cvar_s *var, char *oldvalue)
{
	int i;
	char *e;
	for (i = 0; i < PTI_MAX; i++)
	{
		if (!Q_strcasecmp(var->string, Image_FormatName(i)))
		{
			var->ival = -i;
			return;
		}
	}
	var->ival = strtol(var->string, &e, 0);
	if (*e && e == var->string)
		Con_Printf("%s set to unknown image format\n", var->name);
	if (var->ival < 0)
		var->ival = 0;
}
static void QDECL R_ClearColour_Changed(struct cvar_s *var, char *oldvalue)
{	//just exists to force ival=0 when string=="R G B", so we don't have to do it every frame.
	//don't bother baking the palette. that isn't quite robust when vid_reloading etc.
	char *e;
	strtol(var->string, &e, 0);
	if (*e)
		var->ival = 0;	//junk at the end means its an RGB value instead of a simple palette index.
}

#ifdef FTE_TARGET_WEB	//webgl sucks too much to get a stable framerate without vsync.
cvar_t vid_vsync							= CVARAF  ("vid_vsync", "1",
													   "vid_wait", CVAR_ARCHIVE);
#else
cvar_t vid_vsync							= CVARAF  ("vid_vsync", "0",
													   "vid_wait", CVAR_ARCHIVE);
#endif

cvar_t in_windowed_mouse						= CVARF ("in_windowed_mouse","1",
													 CVAR_ARCHIVE);	//renamed this, because of freecs users complaining that it doesn't work. I don't personally see why you'd want it set to 0, but that's winquake's default so boo hiss to that.

cvar_t con_ocranaleds						= CVAR  ("con_ocranaleds", "2");

cvar_t cl_cursor							= CVAR  ("cl_cursor", "");
cvar_t cl_cursorscale						= CVAR  ("cl_cursor_scale", "1.0");
cvar_t cl_cursorbiasx						= CVAR  ("cl_cursor_bias_x", "0.0");
cvar_t cl_cursorbiasy						= CVAR  ("cl_cursor_bias_y", "0.0");
//nettest: ignore a filesystem gfx/palette.lmp + gfx/colormap.lmp and use the engine's built-in
//Quake palette/fullbright instead.  Set 1 when you MOUNT an external game (e.g. a Steam Half-Life/
//CS dir) for its TEXTURES but don't want its global palette/colormap replacing yours (which corrupts
//colours -> green, and flips fullbright on -> random glowing pixels, across ALL your own content).
cvar_t r_builtinpalette						= CVARFD ("r_builtinpalette", "0", CVAR_ARCHIVE, "Ignore any mounted gfx/palette.lmp + gfx/colormap.lmp and use the engine's built-in Quake palette/fullbright. Use when mounting an external game for its textures only. -- FTE patch (nettest).");

#ifdef QWSKINS
cvar_t gl_nocolors							= CVARFD  ("gl_nocolors", "0", CVAR_ARCHIVE, "Ignores player colours and skins, reducing texture memory usage at the cost of not knowing whether you're killing your team mates.");
#endif
cvar_t gl_part_flame						= CVARFD  ("gl_part_flame", "1", CVAR_ARCHIVE, "Enable particle emitting from models. Mainly used for torch and flame effects.");

//opengl library, blank means try default.
static cvar_t gl_driver						= CVARFD ("gl_driver", "", CVAR_ARCHIVE | CVAR_VIDEOLATCH, "Specifies the graphics driver name to load. This is typically a filename. Blank for default.");
cvar_t vid_devicename						= CVARFD ("vid_devicename", "", CVAR_ARCHIVE | CVAR_VIDEOLATCH, "Specifies which video device to try to use. If blank or invalid then one will be guessed.");
cvar_t gl_shadeq1_name						= CVARD  ("gl_shadeq1_name", "*", "Rename all surfaces from quake1 bsps using this pattern for the purposes of shader names.");
extern cvar_t r_vertexlight;
extern cvar_t r_forceprogramify;
extern cvar_t r_glsl_precache;
extern cvar_t r_glsl_warm;	//FTESurf Patch 1277
extern cvar_t r_mapready_budget, r_mapready_routeprepare, r_mapready_predict;
extern cvar_t r_halfrate;
extern cvar_t dpcompat_nopremulpics;
#ifdef PSKMODELS
cvar_t dpcompat_psa_ungroup					= CVAR  ("dpcompat_psa_ungroup", "0");
#endif

#ifdef HAVE_LEGACY
cvar_t r_ignoreentpvs						= CVARD ("r_ignoreentpvs", "1", "Disables pvs culling of entities that have been submitted to the renderer.");
#else
cvar_t r_ignoreentpvs						= CVARD ("r_ignoreentpvs", "0", "Disables pvs culling of entities that have been submitted to the renderer.");
#endif
//FTESurf Patch 1698: with the sky a hole (gl_warp.c), what is drawn must be what the PVS holds, as Source's client leaf system culls.
cvar_t r_entpvs_source = CVARD("r_entpvs_source", "1", "FTESurf Patch 1698: on a Source map, entities and persistent decals with a leaf record are culled by each view's PVS and areas even under r_ignoreentpvs 1, as Source culls every renderable; one without a record is still drawn. 0: frustum only (before Patch 1698).");
cvar_t r_entpvs_active = CVARFD("r_entpvs_active", "0", CVAR_NOSET|CVAR_NOSAVE|CVAR_NORESET, "Set by the engine: 1 while r_entpvs_source applies to the loaded map (a Source map). CSQC culls its own polygons by the PVS when it reads 1.");
cvar_t r_entpvs_splitcache = CVARD("r_entpvs_splitcache", "1", "FTESurf Patch 1891: remember the parts an overflowed entity box splits into (r_entpvs_exact), by the box, so later views and frames test only the view's PVS against them. Exact. 0 splits the box again for every test (before Patch 1891).");
cvar_t r_watercandcache = CVARD("r_watercandcache", "1", "FTESurf Patch 1905: keep the list of world batches whose shader reflects or refracts, per world batch lists and shader generation, so each view's water setup tests those instead of walking every world batch. Exact. 0 walks every batch every view (before Patch 1905).");
cvar_t r_entpvs_exact = CVARD("r_entpvs_exact", "1", "FTESurf Patch 1823: under r_entpvs_source, an entity too big for its leaf record is drawn only when a leaf its box touches is in the view's PVS (the box is split until each part's record fits). 0: any visible leaf under the node holding the box draws it (before Patch 1823).");
qboolean R_EntPVSSource(void)
{
	model_t *w = cl.worldmodel;
	return r_entpvs_source.ival && w && w->loadstate == MLS_LOADED && (w->engineflags & MDLF_SOURCEBSP) &&
		w->funcs.EdictInFatPVS && w->funcs.FindTouchedLeafs;
}
//FTESurf Patch 1823: a client record that overflowed to its headnode keeps its box in the unused leaf slots, so the
//entity cull (gl_alias.c R_EntPVSSplit) can test the leaves that box touches. Network and CSQC entities only: the
//static entities' boxes ignore rotation and scale (their FIXMEs). Server records never carry it.
#define R_PVSBOX_MAGIC 0x50313832u
void R_FindEntLeafs(model_t *w, pvscache_t *pc, const vec3_t mins, const vec3_t maxs)
{
	w->funcs.FindTouchedLeafs(w, pc, mins, maxs);
	if (pc->num_leafs == -1 && mins && maxs)
	{
		memcpy(&pc->leafnums[0], mins, sizeof(vec3_t));
		memcpy(&pc->leafnums[3], maxs, sizeof(vec3_t));
		pc->leafnums[6] = R_PVSBOX_MAGIC;
	}
}
qboolean R_EntLeafsBox(const pvscache_t *pc, vec3_t mins, vec3_t maxs)
{
	if (pc->num_leafs != -1 || pc->leafnums[6] != R_PVSBOX_MAGIC)
		return false;
	memcpy(mins, &pc->leafnums[0], sizeof(vec3_t));
	memcpy(maxs, &pc->leafnums[3], sizeof(vec3_t));
	return true;
}

cvar_t mod_md3flags							= CVARD  ("mod_md3flags", "1", "The flags field of md3s was never officially defined. If this is set to 1, the flags will be treated identically to mdl files. Otherwise they will be ignored. Naturally, this is required to provide rotating pickups in quake.");

//FTESurf Patch 2297: the purely visual debug cvars below (r_ambient, r_showtris/r_wireframe, r_fullbright,
//r_mirroralpha, r_showbboxes, r_showhull*, r_torch, r_showbrushes*) are no longer CVAR_CHEAT, and r_showfields and
//r_drawentities 2 lost their cls.allow_cheats gates: a speedrun game has nothing to hide behind walls. Collision
//(hl2_*collision, map_noCurves), netcode (net_fake*), input (cl_iDrive...) and audio cheats keep their flags.
cvar_t r_ambient							= CVARF ("r_ambient", "0", 0);
cvar_t r_bloodstains						= CVARF  ("r_bloodstains", "1", CVAR_ARCHIVE);
cvar_t r_bouncysparks						= CVARFD ("r_bouncysparks", "1",
													CVAR_ARCHIVE,
													"Enables particle interaction with world surfaces, allowing for bouncy particles, stains, and decals.");
/*
FTESurf Patch 153: no longer CVAR_CHEAT.

Mode 2 is the only one with any cheat value -- it hides bmodels, which DO
normally occlude, so it is a wallhack.  That mode is already gated at the draw
site, on cls.allow_cheats (gl_alias.c:3353), and that gate is the one that
matters because it cannot be worked around by setting the cvar before
connecting.  Modes 0 and 3 hide MORE than normal, not less; flagging them as
cheats only stopped them being used for what they are, which is finding out
what a frame is actually spending its time on.
*/
cvar_t r_drawentities						= CVARFD  ("r_drawentities", "1", 0, "Controls whether to draw entities or not.\n0: Draw no entities.\n1: Draw everything as normal.\n2: Draw everything but bmodels.\n3: Draw bmodels only.");
cvar_t r_max_gpu_bones						= CVARD  ("r_max_gpu_bones", "", "Specifies the maximum number of bones that can be handled on the GPU. If empty, will guess.");
cvar_t r_drawflat							= CVARAF ("r_drawflat", "0", "gl_textureless",
													CVAR_ARCHIVE | CVAR_SEMICHEAT | CVAR_RENDERERCALLBACK | CVAR_SHADERSYSTEM);
cvar_t r_lightmap							= CVARF ("r_lightmap", "0",
													CVAR_ARCHIVE | CVAR_SEMICHEAT | CVAR_RENDERERCALLBACK | CVAR_SHADERSYSTEM);
cvar_t r_wireframe							= CVARAFD ("r_showtris", "0",
													"r_wireframe", 0, "Wireframe over everything, each part in its own colour (r_wireframe_colour_*). 1 = seen through walls, 2 = only where visible. r_wireframe_brushes, _displacements, _models and _vmodels turn on one part.");
//FTESurf Patch 2303: wireframe by part; R_WireframeMode/R_WireframeColour below, read by the backends per batch.
cvar_t r_wireframe_brushes					= CVARD ("r_wireframe_brushes", "0", "Wireframe over the map's brushes only (walls, floors, flat ramps, doors). 1 = seen through walls, 2 = only where visible.");
cvar_t r_wireframe_displacements			= CVARD ("r_wireframe_displacements", "0", "Wireframe over the map's displacements only (the curved terrain and ramps of Source maps). 1 = seen through walls, 2 = only where visible.");
cvar_t r_wireframe_models					= CVARD ("r_wireframe_models", "0", "Wireframe over models only (players, props, items). 1 = seen through walls, 2 = only where visible.");
cvar_t r_wireframe_vmodels					= CVARD ("r_wireframe_vmodels", "0", "Wireframe over your view model only (the weapon in your hands). 1 = seen through walls, 2 = only where visible.");
cvar_t r_wireframe_colour_brushes			= CVARD ("r_wireframe_colour_brushes", "1 1 1", "Wireframe colour of brushes, \"red green blue\" from 0 to 1.");
cvar_t r_wireframe_colour_displacements		= CVARD ("r_wireframe_colour_displacements", "1 0.6 0.25", "Wireframe colour of displacements, \"red green blue\" from 0 to 1.");
cvar_t r_wireframe_colour_models			= CVARD ("r_wireframe_colour_models", "0.35 1 0.45", "Wireframe colour of models, \"red green blue\" from 0 to 1.");
cvar_t r_wireframe_colour_vmodels			= CVARD ("r_wireframe_colour_vmodels", "0.45 0.75 1", "Wireframe colour of your view model, \"red green blue\" from 0 to 1.");
cvar_t r_wireframe_colour_other				= CVARD ("r_wireframe_colour_other", "0.7 0.7 0.7", "Wireframe colour of everything else r_wireframe draws (particles, decals, sprites), \"red green blue\" from 0 to 1.");
cvar_t r_wireframe_width					= CVARD ("r_wireframe_width", "1", "Wireframe line width in pixels (your graphics driver may cap it).");
cvar_t r_outline							= CVARD ("gl_outline", "0", "Draw some stylised outlines.");
cvar_t r_outline_width						= CVARD ("gl_outline_width", "2", "The width of those outlines.");
cvar_t gl_line_width						= CVARD ("gl_line_width", "1", "Pixel width of CSQC debug wireframe lines (nav graph, hitboxes, impacts, etc.). Driver-clamped to GL_ALIASED_LINE_WIDTH_RANGE; core-profile drivers may cap at 1.");
cvar_t gl_2dline_width						= CVARD ("gl_2dline_width", "2", "Pixel width of 2D drawline strokes (e.g. the hit-marker reticle). Separate from gl_line_width (3D debug wireframe). Driver-clamped.");
cvar_t r_wireframe_smooth					= CVARD ("r_wireframe_smooth", "0", "1 = smooth (anti-aliased) wireframe lines at any r_wireframe_width (OpenGL), 0 = sharp.");

//FTESurf Patch 2303: kind is R_WF_BRUSH, _DISP, _MODEL, _VMODEL or _OTHER (render.h). 0 off, 1 through walls, 2 depth-tested.
int R_WireframeMode(int kind)
{
	cvar_t *c = (kind == R_WF_BRUSH) ? &r_wireframe_brushes : (kind == R_WF_DISP) ? &r_wireframe_displacements :
		(kind == R_WF_MODEL) ? &r_wireframe_models : (kind == R_WF_VMODEL) ? &r_wireframe_vmodels : NULL;
	if (c && c->ival)
		return c->ival;
	return r_wireframe.ival;
}
qboolean R_WireframeAny(void)
{
	return r_wireframe.ival || r_wireframe_brushes.ival || r_wireframe_displacements.ival || r_wireframe_models.ival || r_wireframe_vmodels.ival;
}
void R_WireframeColour(int kind, vec4_t out)
{
	cvar_t *c = (kind == R_WF_BRUSH) ? &r_wireframe_colour_brushes : (kind == R_WF_DISP) ? &r_wireframe_colour_displacements :
		(kind == R_WF_MODEL) ? &r_wireframe_colour_models : (kind == R_WF_VMODEL) ? &r_wireframe_colour_vmodels : &r_wireframe_colour_other;
	Vector4Set(out, bound(0, c->vec4[0], 1), bound(0, c->vec4[1], 1), bound(0, c->vec4[2], 1), 1);
}
float R_WireframeWidth(void)
{
	return bound(1, r_wireframe_width.value, 16);
}
cvar_t r_refract_fbo						= CVARD ("r_refract_fbo", "1", "Use an fbo for refraction. If 0, just renders as a portal and uses a copy of the current framebuffer.");
//FTESurf Patch 850: what a water capture, a portal view and the 3D sky redraw.
//FTESurf Patch 850: the entity list before the top-level view's world walk added its own props and
//statics. A nested view sees those and its own walk's, not the outer views' ones again.
int r_visdynamic;
unsigned int r_vs_capviews, r_vs_caphist[4];
unsigned int r_vs_capwhy[BE_CAPWHY_N];
unsigned int r_vs_frames, r_vs_views[R_MAX_RECURSE], r_vs_skydrawn, r_vs_skyskipped, r_vs_entskipped;
unsigned int r_vs_skycam;	//FTESurf Patch 880: 3D skies drawn from the sky camera's vis (gl_warp.c)
unsigned int r_vs_copies;	//FTESurf Patch 878: $currentrender screen copies in top-level views (gl_backend.c)
double r_vs_copypixels;	//and the pixels they copied
//FTESurf Patch 868: CPU self time (ms) and draw calls by kind of view (R_ViewStatsEnter/Leave keep
//a child's total out of its parent's self time, by depth).
static const char *r_vs_kindname[R_VS_KINDS] = {"main", "reflection", "refraction", "portal", "3D sky"};
static double r_vs_ms[R_VS_KINDS];
static double r_vs_draws[R_VS_KINDS];	//double: an unsigned int wraps within the hour at hundreds of fps
static double r_vs_childms[R_MAX_RECURSE+1];
static int r_vs_childdraws[R_MAX_RECURSE+1];
int R_ViewStatsKind(void)
{
	if (!r_refdef.recurse)
		return 0;
	if (r_refdef.capturekind == 1)
		return 1;
	if (r_refdef.capturekind >= 2)
		return 2;
	return 3;
}
void R_ViewStatsEnter(int depth, double *t0, int *d0)
{
	*t0 = Sys_DoubleTime();
	*d0 = rquant[RQUANT_DRAWS];
	if (depth >= 0 && depth <= R_MAX_RECURSE)
		r_vs_childms[depth] = 0, r_vs_childdraws[depth] = 0;
}
void R_ViewStatsLeave(int depth, double t0, int d0, int kind)
{
	double tot = (Sys_DoubleTime() - t0) * 1000;
	int dr = rquant[RQUANT_DRAWS] - d0;
	if (depth < 0 || depth >= R_MAX_RECURSE || kind < 0 || kind >= R_VS_KINDS)
		return;
	r_vs_ms[kind] += tot - r_vs_childms[depth], r_vs_draws[kind] += dr - r_vs_childdraws[depth];
	r_vs_childms[depth] = 0, r_vs_childdraws[depth] = 0;
	if (depth > 0)
		r_vs_childms[depth-1] += tot, r_vs_childdraws[depth-1] += dr;
}
static void R_ViewStats_f(void)
{
	unsigned int i, f = r_vs_frames ? r_vs_frames : 1;
	Con_Printf("r_viewstats: %u top-level views (a frame's, or each eye/face/renderscene); per one, views by depth:", r_vs_frames);
	for (i = 0; i < R_MAX_RECURSE; i++)
		Con_Printf(" %.2f", r_vs_views[i] / (double)f);
	Con_Printf("; 3D skies drawn %.2f skipped %.2f; nested entities passed over %.1f; 3D skies from the sky camera %.2f; screen copies %.2f (%.2f Mpx)\n",
		r_vs_skydrawn / (double)f, r_vs_skyskipped / (double)f, r_vs_entskipped / (double)f, r_vs_skycam / (double)f, r_vs_copies / (double)f,
		r_vs_copypixels / f / 1e6);
	Con_Printf("r_viewstats: top-level views with 0/1/2/3+ water or glass captures: %u %u %u %u\n",
		r_vs_caphist[0], r_vs_caphist[1], r_vs_caphist[2], r_vs_caphist[3]);
	Con_Printf("r_viewstats: plane keeps rendering both captures, by cause: another plane/view %u, record (gap, 2 views, size) %u, "
		"kinds/targets %u, camera past 1.5x the limits %u, both due %u, shader without m_capturefixrefl %u\n",
		r_vs_capwhy[BE_CAPWHY_PLANE], r_vs_capwhy[BE_CAPWHY_RECORD], r_vs_capwhy[BE_CAPWHY_KINDS], r_vs_capwhy[BE_CAPWHY_CAMERA],
		r_vs_capwhy[BE_CAPWHY_DUE], r_vs_capwhy[BE_CAPWHY_ONECAMERA]);
	Con_Printf("r_viewstats: cpu self ms / draw calls:");
	for (i = 0; i < R_VS_KINDS; i++)
		Con_Printf(" %s %.3f/%.0f", r_vs_kindname[i], r_vs_ms[i] / f, r_vs_draws[i] / (double)f);
	Con_Printf("\n");
	r_vs_frames = r_vs_skydrawn = r_vs_skyskipped = r_vs_entskipped = r_vs_skycam = r_vs_copies = 0;
	r_vs_copypixels = 0;
	memset(r_vs_views, 0, sizeof(r_vs_views));
	memset(r_vs_caphist, 0, sizeof(r_vs_caphist));
	memset(r_vs_capwhy, 0, sizeof(r_vs_capwhy));
	memset(r_vs_ms, 0, sizeof(r_vs_ms));
	memset(r_vs_draws, 0, sizeof(r_vs_draws));
}
cvar_t r_nestedents						= CVARD ("r_nestedents", "1", "1: a nested view (a water reflection or refraction, a portal, the 3D sky) draws the frame's own entities and the props and statics its own world walk found, not again the props its outer views found (each copy of which it drew a second time). 0: every entity in the list, as before Patch 850.");
cvar_t r_skyroomneed						= CVARD ("r_skyroomneed", "2", "Where the 3D sky is drawn only if the view has sky surfaces to show it through.\n1: water reflections and refractions (a refraction looks under the water; a cave's reflection has no sky).\n2: and the main view, which then shows what is behind a crack in the world instead of the 3D sky.\n0: every view of a map with sky draws it, as before Patch 850. Portal views always do: they inherit the near view's areas, so the far side's sky surfaces can be culled while the 3D sky still shows.");
cvar_t r_refractreflect_scale				= CVARD ("r_refractreflect_scale", "0.5", "Use a different scale for refraction and reflection texturemaps. Because $reasons.");
//FTESurf Patch 868: Source's water views (viewrender.cpp CAboveWaterView::CReflectionView::Setup, :5690-5700).
cvar_t r_watertargetsize					= CVARD ("r_watertargetsize", "1024", "FTESurf Patch 1018: the largest a water reflection or refraction capture may be, in pixels per axis (r_refractreflect_scale of the frame, then this cap). Source's targets are 1024x1024 whatever the screen (baseclientrendertargets.h iWaterTextureSize); at r_renderscale 2 on a 1920x1200 screen the uncapped capture is 1920x1200. 0: no cap. Portals keep their full size.");
cvar_t r_waterskyroomcapture				= CVARD ("r_waterskyroomcapture", "0", "FTESurf Patch 1018: whether water inside the 3D sky room renders its own reflection and refraction.\n0: no -- it samples the outer level's last water capture of each kind it reads, whatever its age (Patch 1719), as Source's skybox water samples the main view's targets as they stand (Source renders water targets for the eye's view only); it captures its own only until this seat has captured each kind it reads at the outer level (after a map change or a resize, or a kind only it reads), and always for water with a ripple map or a portal. bhop_ceaseless looking over its start room: two sky-room scene renders a frame, about 1.1 ms of GPU; ahop_coast ~0.3 a frame.\n1: yes, as before Patch 1018.\n2 (or any other value): Patch 1018's rule -- share only a capture from the seat's last two world views, else capture its own.");
cvar_t r_waterskyroom						= CVARD ("r_waterskyroom", "0", "Whether a water reflection or refraction draws the 3D sky.\n0: no -- the reflection shows the 2D skybox through its sky surfaces, as Source's does (viewrender.cpp: \"draw the 2d skybox in the reflection, instead of the 3d skybox\"), and the refraction looks under the water. Two exceptions, as in Source: with the eye under water the refraction (looking up out of it) keeps the 3D sky, and water seen through a portal draws it too.\n1: yes, as before Patch 868 (still subject to r_skyroomneed).");
cvar_t r_waterviews						= CVARD ("r_waterviews", "1", "FTESurf Patch 879: how many water reflection/refraction captures a view renders.\n0: one for every water batch, as before.\n1: one pair, as Source (viewrender.cpp DrawWorldAndEntities: one fog volume per view), for the level water that most fills the screen on the eye's side of it (tops from above, undersides from in the water) and that the eye can see past the world; every level water facing the same way samples it, as every Source water material samples the same _rt_WaterReflection/_rt_WaterRefraction. Other water (facing the other way, not level, on brush entities) follows r_waterwalls.\n2: one pair per plane: a plane's batches share a capture, other planes render their own.");
//FTESurf Patch 1729: the map's water_lod_control distances (Source's view pair, viewrender.cpp m_flCheapWaterStart/
//EndDistance); the hl2 plugin sets them at each load, 0/0 for a map without one
cvar_t r_cheapwaterstart					= CVARFD("r_cheapwaterstart", "0", CVAR_NOSAVE, "FTESurf Patch 1729: the map's water_lod_control start distance, for hl2_water_lod 1 on water with the WaterLOD proxy. Set at map load (0 without one).");
cvar_t r_cheapwaterend						= CVARFD("r_cheapwaterend", "0", CVAR_NOSAVE, "FTESurf Patch 1729: the map's water_lod_control end distance: at hl2_water_lod 1, WaterLOD water at least this far from the eye draws as Source's cheap water and renders no refraction. Set at map load (0 without one: no distance cutoff).");
cvar_t r_waterwalls						= CVARD ("r_waterwalls", "1", "FTESurf Patch 1386: water other than level water seen from its top (a wall or slope of water, an underside seen from below out of the water, Water on a brush entity), under r_waterviews 1.\n1: it samples the pair the view captured for its chosen water, as every Source water material samples the same reflection and refraction; when no level water on screen can be seen past the world, the other water that most fills the screen and can be is the chosen one.\n0: each plane of it captures its own pair every frame, as before (bhop_ceaseless's start, two hidden water walls: 217 against 448 fps; surf_affliction's lava channel: 184 scene renders a frame).");
cvar_t r_capturelog						= CVARD ("r_capturelog", "0", "FTESurf Patch 879: for this many top-level views (a frame's, or each eye/face/renderscene), print each view's water choice (and any plane rejected as hidden) and every water reflection/refraction capture and share (level, kind, shader, plane, the plane that placed it, meshes).");
cvar_t r_nearestsort						= CVARD ("r_nearestsort", "1", "FTESurf Patch 878: how panes that refract the screen (Refract at hl2_refract 1) are ordered.\n1: the world's first, sharing the view's most recent copy of the screen (Patch 895; Source's brushes never copy), then models' back to front, each over a fresh copy, as Source draws its models.\n0: in the order they were submitted, world first, each over its own copy (the engine's order and copies before Patches 878 and 895; not a pre-878 picture, since the plugin's depth rule stays). Either way a model pane that Source draws opaque writes depth, and a world or brush pane does not. GL only.");
cvar_t r_alphacoverage					= CVARFD ("r_alphacoverage", "1", CVAR_ARCHIVE, "FTESurf Patch 1262: under vid_multisample, surfaces cut out by an alpha test (leaves, fences, grates) spread the cut edge over the samples instead of cutting it (alpha-to-coverage), as MSAA smooths a polygon's edge. 0: cut, as without MSAA. Source maps' materials (the hl2 plugin's vmt shaders).");
cvar_t r_reflectmultisample			= CVARFD ("r_reflectmultisample", "-1", CVAR_ARCHIVE, "FTESurf Patch 1276: MSAA samples for the main view's water and glass reflection captures (drawn at r_refractreflect_scale of the view). -1: as vid_multisample. 0: none.");
cvar_t r_capturewarm					= CVARFD ("r_capturewarm", "1", CVAR_ARCHIVE, "FTESurf Patch 1575: while a map loads, make the main view's water reflection and refraction targets (and the reflection's MSAA pair) at the size the first capture will use, so their memory is not allocated in the frame the water first comes into view. 0: made on first sight, as before. See r_mapready_info.");
cvar_t r_capturehalfrate				= CVARD ("r_capturehalfrate", "0", "FTESurf Patch 1245: the main view's water and glass reflection/refraction captures are reused for this many frames after each one rendered, turned with the camera in between (what they show is taken as distant: a turn lines up, a slide shows the frame-old view of nearby things). 0: every frame. 1: every second frame (surf_eternity's glass 201 -> 294 fps). Ignored while r_capturerate is set: both at 0 renders every capture.");
cvar_t r_capturestagger			= CVARD ("r_capturestagger", "1", "FTESurf Patch 1474: when a water or glass plane's reflection and refraction captures are both due on one frame (r_capturerate), the one rendered more recently is reused once more if the camera is still within 128 units and 30 degrees of it, so each frame renders one of them rather than both and the frame that captures costs about half. Needs a shader that reads the reflection through m_capturefixrefl (the hl2 plugin's water and glass since 1474). 0: both together, as before.");
cvar_t r_captureparallax			= CVARD ("r_captureparallax", "1", "FTESurf Patch 1475: a reused water capture (r_capturerate) is moved by how far the eye has travelled since it rendered, each pixel by its own depth (one parallax step), so near things in a reflection or under the surface stay put while you move instead of sliding with the old view. Turns are corrected either way. Costs a depth copy of the reflection and a texture read. 0: turned only, as before.");
cvar_t r_capturerate				= CVARFD ("r_capturerate", "144", CVAR_ARCHIVE, "FTESurf Patch 1281: on Source maps, the main view's water and glass captures are redrawn about this many times a second (at least 10), whatever the frame rate; between, the last one is reused and turned with the camera (as r_capturehalfrate keeps it), and past 128 units or 30 degrees it is redrawn at once. At or below this frame rate every frame captures. 0: r_capturehalfrate's frame count instead.");
cvar_t r_waterforcereflectentities			= CVARD ("r_waterforcereflectentities", "0", "Source's cvar. 0: a water reflection draws entities and props only if its material says $reflectentities, as Source does -- most Source water reflects only the world and the 2D sky. 1: every water reflection draws them, as before Patch 868.");
cvar_t r_drawviewmodel						= CVARF  ("r_drawviewmodel", "1", CVAR_ARCHIVE);
cvar_t r_drawviewmodelinvis					= CVAR  ("r_drawviewmodelinvis", "0");
cvar_t r_dynamic							= CVARFD ("r_dynamic", IFMINIMAL("0","1"),
													  CVAR_ARCHIVE, "0: no standard dlights at all.\n1: coloured dlights will be used, they may show through walls. These are not realtime things.\n2: The dlights will be forced to monochrome (this does not affect coronas/flashblends/rtlights attached to the same light).");
extern cvar_t r_temporalscenecache;
cvar_t r_fastturb							= CVARF ("r_fastturb", "0",
													CVAR_SHADERSYSTEM);
cvar_t r_fb_bmodels							= CVARAFD("r_fb_bmodels", "1",
													"gl_fb_bmodels", CVAR_SEMICHEAT|CVAR_RENDERERLATCH, "Enables loading lumas on the map, as well as any external bsp models.");
cvar_t r_fb_models							= CVARAFD  ("r_fb_models", "1",
													"gl_fb_models", CVAR_SEMICHEAT, "Enables the use of lumas on models. Note that if ruleset_allow_fbmodels is enabled, then all models are unconditionally fullbright in deathmatch, because cheaters would set up their models like that anyway, hurrah for beating them at their own game. QuakeWorld players suck.");
cvar_t gl_overbright_models					= CVARFD("gl_overbright_models", "0", CVAR_SEMICHEAT|CVAR_ARCHIVE, "Doubles the brightness of models, to match QuakeSpasm's misfeature of the same name.");
cvar_t r_srclight						= CVARD ("r_srclight", "1", "FTESurf Patch 1919: light Source models without a VRAD bake as Source's VertexLitGeneric does (SDK 2013 common_vs_fxc.h DoLighting): the leaf ambient cube plus the four brightest lights reaching the model, each with its own direction, distance falloff and spot cone, lambert (half-lambert squared on $halflambert), per vertex, per pixel through a bumpmap, in linear light.\n0: the light fold (one direction and two levels from the same cube and lights).");
cvar_t r_modellight_moverate				= CVARD ("r_modellight_moverate", "1", "FTESurf Patch 1398: on a Source map, how many times a second a moving model (a mover's rider, a swarm, another player) re-samples the world's light while it stays within 64 units of its last sample; each sample traces to every world light in range (surf_centipedes' 105 flying skulls did it every frame). Each new sample is blended in from the light shown, over as long as the last one was kept, so there is no step; a jump of 256 units shows it at once. Momentum does not re-light moving props at all. Still models, and every model on a Quake map, keep Patch 105's exact cache. 0 = every frame it moves.");
cvar_t r_viewmodel_lightrate				= CVARFD("r_viewmodel_lightrate", "60", CVAR_ARCHIVE, "FTESurf Patch 1280: how many times a second the first-person viewmodel re-samples the world's light at your eye. Every viewmodel entity (a knife, its arms, a sleeve) shares the sample; on a Source map each one traces to every world light in range. 0 = every frame.");
cvar_t r_viewmodel_maxlight					= CVARFD("r_viewmodel_maxlight", "0", CVAR_ARCHIVE, "Per-channel ceiling on the ambient/shade light sampled at the player's eye for the first-person viewmodel. 0 = off (engine default — viewmodel takes the full lightmap value, which can blow out the gun on bright floors / lava / white tiles). Try 96..160 to soften the brightening without losing low-light response.");
cvar_t r_modellight_fallback				= CVARFD("r_modellight_fallback", "1", CVAR_ARCHIVE, "Model lighting is sampled 24qu above the entity origin, which lands inside the ceiling for roof-mounted models and makes them render pure black. When the standard sample comes back black, retry at the origin and then 24/48qu below it so ceiling/wall-mounted models pick up the light of the space they hang in. 0 = engine default (single sample).");
cvar_t r_modellight_bilinear				= CVARFD("r_modellight_bilinear", "1", CVAR_ARCHIVE, "Bilinearly filter the world lightmap when sampling light for models/particles, matching how the GPU filters lit surfaces. 0 = nearest-luxel (engine default), which makes models catch isolated black luxels on dense/decoupled lightmaps where the surface beside them is lit.");
cvar_t r_modellight_worlddir				= CVARFD("r_modellight_worlddir", "1", CVAR_ARCHIVE, "Decode the deluxemap light DIRECTION correctly when sampling light for models. The bakers store it in the face's TANGENT basis (s, t, facenormal) pointing TOWARD the light, but the legacy code aliased those onto world x/y/z and negated the third component -- so on a deluxemapped map every model was lit from BELOW, with a scrambled azimuth on rotated/sloped faces. 1 = rotate it into world space with the real face basis (correct). 0 = the legacy decode (use if you have content authored against the old inverted lighting). NOTE: with 1 the model light dir finally points TOWARD the light, so a shader must not negate it before use.");
cvar_t r_modellight_cache					= CVARFD("r_modellight_cache", "1", CVAR_ARCHIVE, "Cache each model entity's world-lightmap sample across frames instead of re-walking the BSP every frame for models that have not moved. The sample is a pure function of the entity origin and the lightstyle state, so the cached value is exact, not an approximation: it is dropped the moment the entity moves, a lightstyle changes, the map reloads, or any r_modellight_*/mod_lightpoint_distance setting changes. Dynamic lights are added AFTER the cache and are unaffected. 0 = re-sample every frame (engine default). 2 = validate: use the cached value but re-sample anyway and print a console error if they ever disagree (slower than 0; for proving a suspected stale-lighting bug; on Source maps only with hl2_lt_vcache 0, whose remembered answers refine). Prop-dense maps are dominated by this sample.");
cvar_t r_propvertexlight						= CVARFD("r_propvertexlight", "1", CVAR_ARCHIVE, "Apply baked static-prop per-vertex lighting from the map's RGBPROPLIGHT BSPX lump (produced by protoanus-tools 'light -propvertexlight'). Each placed prop's baked lighting is multiplied over its live (PBR) lighting per vertex via the VC shader permutation, so a prop's sunlit top stays brighter than its shadowed underside instead of the whole model reading one light sample. 0 = off (no change). Contrast/clamps are r_propvertexlight_contrast/_min/_max (applied at map load).");
cvar_t r_propvertexlight_contrast			= CVARFD("r_propvertexlight_contrast", "1", CVAR_ARCHIVE, "Exponent applied to the baked static-prop per-vertex multiplier (>1 exaggerates the sunlit/shadowed contrast, <1 flattens it). Applied when the map loads; change it then reload the map to re-tune. See r_propvertexlight.");
cvar_t r_propvertexlight_min				= CVARFD("r_propvertexlight_min", "0.3", CVAR_ARCHIVE, "Lower clamp on the baked static-prop per-vertex multiplier, so shadowed vertices cannot go fully black. Applied at map load. See r_propvertexlight.");
cvar_t r_propvertexlight_max				= CVARFD("r_propvertexlight_max", "3", CVAR_ARCHIVE, "Upper clamp on the baked static-prop per-vertex multiplier, so bright vertices cannot blow out. Applied at map load. See r_propvertexlight.");
cvar_t r_propvertexlight_minlight			= CVARFD("r_propvertexlight_minlight", "0.1", CVAR_ARCHIVE, "Minimum base brightness (0..1) for a static prop lit by RGBPROPLIGHT. The prop's overall brightness comes from its own baked mean (not the world lightmap sample, which would read the prop's own cast shadow and go too dark); this floors that so a prop in deep shadow never renders pure black. 0 = no floor. See r_propvertexlight.");
cvar_t r_prop_minlight						= CVARFD("r_prop_minlight", "0", CVAR_ARCHIVE, "Minimum ambient brightness (0..1) for world-placed models that do NOT have baked RGBPROPLIGHT vertex lighting (a non-IQM prop, or any prop when -propvertexlight wasn't baked or r_propvertexlight is 0), so they never sit pure black in shadow. Complements r_propvertexlight_minlight (which floors props that DO have baked lighting). 0 = off (default). Applies to all non-player, non-viewmodel models, not only props.");
//nettest: draw every visible GoldSrc studio model's own per-bone hitboxes.  These
//are the EXACT boxes HLMDL_Trace clips a MOVE_HITMODEL trace against, built from
//the same entity framestate the trace poses from, so the overlay is self-validating:
//if the boxes look wrong, the hit detection IS wrong.  Nothing in QuakeC can draw
//these - addmodelhitbox refuses HL .mdl (com_mesh.c:3786, "HL .mdl has native
//hitboxes") and no builtin exposes the model's own table - so it has to live here.
cvar_t r_showhitboxes						= CVARFD("r_showhitboxes", "0", CVAR_SEMICHEAT, "Draw the per-bone hitboxes of every visible GoldSrc (.mdl) model. These are the boxes bullets are actually tested against, posed from the same framestate the trace uses. 0 = off.");
//cvar_t r_skin_overlays						= CVARF  ("r_skin_overlays", "1",
//													CVAR_SEMICHEAT|CVAR_RENDERERLATCH);
cvar_t r_globalskin_first					= CVARFD  ("r_globalskin_first", "100", CVAR_RENDERERLATCH, "Specifies the first .skin value that is a global skin. Entities within this range will use the shader/image called 'gfx/skinSKIN.lmp' instead of their regular skin. See also: r_globalskin_count.");
cvar_t r_globalskin_count					= CVARFD  ("r_globalskin_count", "10", CVAR_RENDERERLATCH, "Specifies how many globalskins there are.");
cvar_t r_coronas							= CVARFD ("r_coronas", "0",	CVAR_ARCHIVE, "Draw coronas on realtime lights. Overrides glquake-esque flashblends.");
cvar_t r_coronas_intensity					= CVARFD ("r_coronas_intensity", "1",	CVAR_ARCHIVE, "Alternative intensity multiplier for coronas.");
cvar_t r_coronas_occlusion					= CVARFD ("r_coronas_occlusion", "", CVAR_ARCHIVE, "Specifies that coronas should be occluded more carefully.\n0: No occlusion, at all.\n1: BSP occlusion only (simple tracelines).\n2: non-bsp occlusion also (complex tracelines).\n3: Depthbuffer reads (forces synchronisation).\n4: occlusion queries.");
cvar_t r_coronas_mindist					= CVARFD ("r_coronas_mindist", "128", CVAR_ARCHIVE, "Coronas closer than this will be invisible, preventing near clip plane issues.");
cvar_t r_coronas_fadedist					= CVARFD ("r_coronas_fadedist", "256", CVAR_ARCHIVE, "Coronas will fade out over this distance.");

cvar_t r_flashblend							= CVARF ("gl_flashblend", "0",
													CVAR_ARCHIVE);
cvar_t r_flashblendscale					= CVARF ("gl_flashblendscale", "0.35",
													CVAR_ARCHIVE);
cvar_t r_floorcolour						= CVARAF ("r_floorcolour", "64 64 128",
													"r_floorcolor", CVAR_RENDERERCALLBACK|CVAR_SHADERSYSTEM);
//cvar_t r_floortexture						= SCVARF ("r_floortexture", "",
//												CVAR_RENDERERCALLBACK|CVAR_SHADERSYSTEM);
cvar_t r_fullbright							= CVARFD ("r_fullbright", "0",
												CVAR_SHADERSYSTEM, "Ignore world lightmaps, drawing *everything* fully lit.");
cvar_t r_fullbrightSkins					= CVARFD	("r_fullbrightSkins", "0.8", /*don't default to 1, as it looks a little ugly (too bright), but don't default to 0 either because then you're handicapped in the dark*/
												CVAR_SEMICHEAT|CVAR_SHADERSYSTEM, "Force the use of fullbright skins on other players. No more hiding in the dark.");
cvar_t r_lightmap_saturation				= CVAR	("r_lightmap_saturation", "1");
static void QDECL R_LightmapBicubic_Changed(struct cvar_s *var, char *oldvalue)
{	//FTESurf Patch 1275: the shaders read it as a preprocessor define, which must be an integer
	const char *v = var->ival ? "1" : "0";
	if (strcmp(var->string, v))
		Cvar_ForceSet(var, v);
}
cvar_t r_lightmap_bicubic				= CVARFCD ("r_lightmap_bicubic", "1", CVAR_ARCHIVE, R_LightmapBicubic_Changed, "FTESurf Patch 1275: Source maps' lightmaps filtered bicubically (as HL2's 20th-anniversary update does): smoother shadow and light edges than bilinear on coarse lightmaps. Applies when a map's lightmaps are built (the next new map, or vid_restart; a reload of the same map keeps its own). 0: bilinear.");
cvar_t r_lightmap_bicubic_world			= CVARFD ("r_lightmap_bicubic_world", "0", CVAR_NOSAVE|CVAR_NOSET|CVAR_SHADERSYSTEM, "FTESurf Patch 1275: 1 when the active Source world's lightmap blocks were built with the border bicubic sampling needs (set by Surf_NewMap); the vmt shaders read this, not r_lightmap_bicubic.");
cvar_t r_snowcover						= CVARFD ("r_snowcover", "0", CVAR_NOSAVE, "FTESurf Patch 2287: snow on the world's floors, 0 off to 1 every floor (less leaves patches). Faces whose normal points up as far as a walkable floor get it, surf ramps and walls do not (r_snowcover_slope); decals, water, sky and models never. OpenGL only (defaultwall and the Source world programs); WorldofSurf's csprogs sets it in its Christmas season.");
cvar_t r_snowcover_slope				= CVARFD ("r_snowcover_slope", "0.73 0.78", CVAR_NOSAVE, "FTESurf Patch 2287: r_snowcover's band in a face's world-space normal z: no snow at or below the first value, full snow from the second (walkable floors start at 0.7).");
cvar_t r_lightstylesmooth					= CVARF	("r_lightstylesmooth", "0", CVAR_ARCHIVE);
cvar_t r_lightstylesmooth_limit				= CVAR	("r_lightstylesmooth_limit", "2");
cvar_t r_lightstylespeed					= CVAR	("r_lightstylespeed", "10");
cvar_t r_lightstylescale					= CVAR	("r_lightstylescale", "1");
cvar_t r_lightmap_scale						= CVARFD ("r_shadow_realtime_nonworld_lightmaps", "1", 0, "Scaler for lightmaps used when not using realtime world lighting. Probably broken.");
cvar_t r_linearblend						= CVARD("r_linearblend", "1", "FTESurf Patch 1814: Source materials' alpha-blended surfaces (glass, translucent props) blend as in linear light, as Source's HDR does -- exactly over black and over white, within ~0.05 between: a bright pane over a dark room reads milky as in Source rather than see-through. 0: blend in display values.");
cvar_t r_hdr_framebuffer					= CVARFCD("r_hdr_framebuffer", "0", CVAR_ARCHIVE, R_HDR_FramebufferFormat_Changed, "If enabled, the map will be rendered into a high-precision image framebuffer. This avoids issues with shaders that contribute more than 1 in any single pass (like overbrights). Can also be set to the name of an image format, to force rendering to that format first - interesting formats are L8, RGB565, B10G11R11F, and others.");
cvar_t r_hdr_irisadaptation					= CVARF	("r_hdr_irisadaptation", "0", CVAR_ARCHIVE);
cvar_t r_exposure							= CVARD	("r_exposure", "1", "FTESurf Patch 1732 (test): a fixed exposure, Source's linear tonemap scale -- lightmaps, model light, dynamic lights, scripted particles and sprites are multiplied by its 1/2.2 power (as Source's scale reaches them); the sky and classic particles are not. 1 = off. The game sets it from the map's env_tonemap_controller when vbsp_exposure is 1.");
//FTESurf Patch 1764: Source's auto-exposure, measured from the drawn frame.
cvar_t r_autoexposure						= CVARD	("r_autoexposure", "0", "FTESurf Patch 1764: Source's HDR auto-exposure. The brightest pixels of the 3D view (r_autoexposure_bright of them) are brought to r_autoexposure_target of full scale, within r_autoexposure_min..max, easing at r_autoexposure_rate; the result multiplies r_exposure. Applies only on a Source map drawn with its HDR lighting (the game sets it from vbsp_autoexposure); it scales lightmaps, model light, the sky and UnlitGeneric surfaces, as Source does. 0 = off.");
cvar_t r_autoexposure_min					= CVARD	("r_autoexposure_min", "0.5", "FTESurf Patch 1764: the lowest auto-exposure (Source's mat_autoexposure_min; env_tonemap_controller SetAutoExposureMin).");
cvar_t r_autoexposure_max					= CVARD	("r_autoexposure_max", "2", "FTESurf Patch 1764: the highest auto-exposure (mat_autoexposure_max; SetAutoExposureMax).");
cvar_t r_autoexposure_rate					= CVARD	("r_autoexposure_rate", "1", "FTESurf Patch 1764: how fast the exposure eases toward its target, per second (Source's tonemap rate).");
cvar_t r_autoexposure_target				= CVARD	("r_autoexposure_target", "0.75", "FTESurf Patch 1764: the linear level the brightest pixels are brought to (Source's mat_tonemap_percent_target is 60; 0.75 matches Momentum's frame at bhop_canals within a few levels).");
cvar_t r_autoexposure_bright				= CVARD	("r_autoexposure_bright", "0.005", "FTESurf Patch 1764: the share of pixels counted as the brightest (mat_tonemap_percent_bright_pixels 2). Patch 1775: 0.5% -- our clamped frame holds the sky and sun patches at most at full scale where Source's HDR frame lets a small skylight outshine the rest; at 2% a barn with skylights opened to the band's maximum where Momentum's stays near its minimum.");
cvar_t r_autoexposure_minavg				= CVARD	("r_autoexposure_minavg", "0", "FTESurf Patch 1764: the exposure rises until the average pixel reaches at least this linear level (mat_tonemap_min_avglum 3). Patch 1775: 0 (off) -- Momentum's dark barn sits near the band's minimum, not its maximum.");
cvar_t r_autoexposure_hdrsat				= CVARD	("r_autoexposure_hdrsat", "1", "FTESurf Patch 1775: a measured colour channel at full scale (a skylight, a sun patch) counts as at least this linear level on its own: our frame clamps what Source's HDR frame keeps, and without it a bright window read dimmer the further the exposure opened.");
cvar_t r_autoexposure_current				= CVARFD	("r_autoexposure_current", "1", CVAR_NOSET|CVAR_NOSAVE, "FTESurf Patch 1764 (read-only): the auto-exposure in use and its target, updated with each measurement.");
cvar_t r_dither							= CVARFD	("r_dither", "1", CVAR_ARCHIVE, "FTESurf Patch 1785: render the 3D view into a 16-bit float image and write it to the screen through the scene-gamma pass with a fine, still noise of half a step (interleaved gradient noise), so dark gradients and soft glows never band. Blacks stay black (no noise under 2/255). 0: an 8-bit scene unless gamma/contrast or something else needs the float one.");
cvar_t r_autoexposure_sky					= CVARFD	("r_autoexposure_sky", "1", CVAR_NOSET|CVAR_NOSAVE, "FTESurf Patch 1764 (internal): what the skybox is multiplied by -- the exposure's 1/2.2 power.");
float r_autoexposure_value = 1;			//FTESurf Patch 1764: the eased exposure in use (linear)
cvar_t r_autoexposure_prebloom = CVARD("r_autoexposure_prebloom", "1", "Measure the view before bloom is added (as Source does). 0 = measure the finished view, including bloom.");
cvar_t r_autoexposure_trace = CVARD("r_autoexposure_trace", "0", "Log Source exposure samples and their application clocks for renderer comparison.");

qboolean R_SourceExposureSampleDue(double now, double lastread, const vec3_t sampledorg)
{
	vec3_t delta;
	if (now - lastread >= .1)
		return true;
	// After a teleport, the old view no longer represents what's on screen.
	// Meter the first available frame of the new view, without waiting out
	// the steady-state interval or stalling on an outstanding GPU read.
	VectorSubtract(r_refdef.vieworg, sampledorg, delta);
	return DotProduct(delta, delta) >= 256.0f * 256.0f;
}

void R_SourceExposureApply(float *target, float measured, double captured, double integrated)
{
	// The exposure has already eased toward the old target through
	// 'integrated'. Correct only that elapsed interval, so the new sample
	// starts influencing exposure at capture, not at GPU readback.
	double age = bound(0.0, integrated - captured, 0.25);
	r_autoexposure_value += (measured - *target) * (1 - exp(-max(0, r_autoexposure_rate.value) * age));
	*target = measured;
}

void R_SourceExposureTrace(const char *renderer, const char *phase, double sampleclock, float sampledexposure, float target)
{
	if (r_autoexposure_trace.ival)
	{
		extern float demtime;
		Con_Printf("[ae] %s %s f=%d demo=%.6f realtime=%.6f sample=%.6f sampled=%.6f current=%.6f target=%.6f fixed=%.6f view=%.1f %.1f %.1f\n",
			renderer, phase, host_framecount, cls.demoplayback ? demtime : -1.0,
			realtime, sampleclock, sampledexposure, r_autoexposure_value, target, r_exposure.value,
			r_refdef.vieworg[0], r_refdef.vieworg[1], r_refdef.vieworg[2]);
	}
}
static cvar_t r_fog_exposure = CVARD("r_fog_exposure", "1", "Scale fog colour with Source HDR exposure. 0 = leave the map's fog colour unscaled.");

void R_ExposedFogColour(vec3_t out)
{
	float k = (r_fog_exposure.ival && r_autoexposure_sky.value > 0) ? r_autoexposure_sky.value : 1;
	VectorScale(r_refdef.globalfog.colour, k, out);
}

static int R_SourceExposureCmp(const void *a, const void *b)
{
	float x = *(const float *)a, y = *(const float *)b;
	return (x > y) - (x < y);
}

float R_SourceExposureMeasure(const qbyte *rows, int width, qboolean bgra, float readexposure)
{
	static float lin[256];
	float samples[SOURCE_AE_ROWS * SOURCE_AE_COLS];
	const int n = countof(samples), red = bgra ? 2 : 0, blue = bgra ? 0 : 2;
	const float sat = r_autoexposure_hdrsat.value;
	double sum = 0;
	float bright, target, lo;
	int r, c;

	if (!lin[255])
		for (r = 0; r < 256; r++)
			lin[r] = pow(r / 255.0, 2.2);
	for (r = 0; r < SOURCE_AE_ROWS; ++r)
		for (c = 0; c < SOURCE_AE_COLS; ++c)
		{
			const qbyte *p = rows + (r * width + (c*2+1) * width / (SOURCE_AE_COLS*2)) * 4;
			float cr = lin[p[red]] / readexposure, cg = lin[p[1]] / readexposure, cb = lin[p[blue]] / readexposure;
			float l;
			// A clamped channel counts at least hdrsat on its own: a saturated red sign isn't white.
			if (p[red] >= 250 && cr < sat) cr = sat;
			if (p[1] >= 250 && cg < sat) cg = sat;
			if (p[blue] >= 250 && cb < sat) cb = sat;
			l = 0.2126f*cr + 0.7152f*cg + 0.0722f*cb;
			samples[r * SOURCE_AE_COLS + c] = l;
			sum += l;
		}
	qsort(samples, n, sizeof(*samples), R_SourceExposureCmp);
	bright = samples[(int)bound(0, (1 - r_autoexposure_bright.value) * (n-1), n-1)];
	target = r_autoexposure_target.value / max(bright, 1e-4f);
	if ((sum / n) * target < r_autoexposure_minavg.value)
		target = r_autoexposure_minavg.value / max(sum / n, 1e-5);
	lo = max(r_autoexposure_min.value, 0.01f);
	target = bound(lo, target, max(r_autoexposure_max.value, lo));
	Cvar_ForceSet(&r_autoexposure_current, va("%.3f %.3f (bright %.3f, average %.3f)", r_autoexposure_value, target, bright, sum / n));
	return target;
}

cvar_t r_hdr_irisadaptation_multiplier		= CVAR	("r_hdr_irisadaptation_multiplier", "2");
cvar_t r_hdr_irisadaptation_minvalue		= CVAR	("r_hdr_irisadaptation_minvalue", "0.5");
cvar_t r_hdr_irisadaptation_maxvalue		= CVAR	("r_hdr_irisadaptation_maxvalue", "4");
cvar_t r_hdr_irisadaptation_fade_down		= CVAR	("r_hdr_irisadaptation_fade_down", "0.5");
cvar_t r_hdr_irisadaptation_fade_up			= CVAR	("r_hdr_irisadaptation_fade_up", "0.1");
#ifdef RUNTIMELIGHTING
cvar_t r_loadlits							= CVARFD("r_loadlit", "1", CVAR_ARCHIVE, "Whether to load lit files.\n0: Do not load external rgb lightmap data.\n1: Load but don't generate.\n2: Generate ldr lighting (if none found).\n3: Generate hdr lighting (if none found).\nNote that regeneration of lightmap data may be unreliable if the map was made for more advanced lighting tools.\nDeluxemap information will also be generated, as appropriate.");
#else
cvar_t r_loadlits							= CVARFD("r_loadlit", "1", CVAR_ARCHIVE, "Whether to load lit files.");
#endif
cvar_t r_menutint							= CVARF	("r_menutint", "0.68 0.4 0.13",
												CVAR_RENDERERCALLBACK);
cvar_t r_netgraph							= CVARD	("r_netgraph", "0", "Displays a graph of packet latency. A value of 2 will give additional info about what sort of data is being received from the server.");
//FTESurf Patch 1901: the Counter-Strike: Source style overlay (gl_ngraph.c, R_NetGraphOverlay)
cvar_t net_graph							= CVARFD("net_graph", "0", CVAR_ARCHIVE, "FTESurf Patch 1901. A network and framerate overlay in the style of Counter-Strike: Source's, with no backdrop.\n1: two lines: FPS (the last second) with the 1% and 0.1% lows (over r_frametime_window), then ping, jitter (RFC 3550, from the server's packet time stamps), the server tick, packets sent and received a second, and packet loss.\n2: also a dot for every server packet, its round trip time, moving left one step per packet: cyan steady, yellow off by more than a frame or a quarter tick, orange more than a tick early or late, red off the top; red bars are packets that never arrived, yellow ones the server held back (choke).\n3: also a bar per packet for the slowest frame since the previous packet: green, yellow over 1.5x the typical bar, red over 2.5x (a stutter).");
cvar_t r_pipelinehud						= CVARFD("r_pipelinehud", "0", CVAR_ARCHIVE, "FTESurf Patch 2197. A panel at the top left that says how frames reach the screen and where their time goes, to diagnose frame-time and latency problems.\n1: the renderer, GPU and window system; resolution, MSAA, vsync, the frame cap and frame pacing; on Wayland whether the compositor offers explicit sync (without it NVIDIA's driver waits for the GPU at every swap) and asks for tearing; fps with the 1% and 0.1% lows; the CPU's part of a frame, the GPU's, how long the swap waits and how many frames the GPU is behind; and, where the compositor reports when frames are shown (Wayland presentation time), the delay from reading your input to the frame being shown, split into CPU, GPU and display, frames shown and dropped a second, the reported refresh, and how often frames went straight to the display. Adaptive Sync shows confirmed Wayland presentation mode or the display driver's enabled state; otherwise unknown.\n2: also the GL version and vendor and a few extremes.\nr_pipelinehud_dump prints the same lines to the console.");
cvar_t net_graphpos							= CVARFD("net_graphpos", "1", CVAR_ARCHIVE, "FTESurf Patch 1901. Where net_graph sits along the bottom: 1 right, 2 centre, 3 left.");
cvar_t net_graphheight						= CVARFD("net_graphheight", "8", CVAR_ARCHIVE, "FTESurf Patch 1901. How far net_graph's bottom edge is above the bottom of the screen, in virtual pixels.");
extern cvar_t r_lerpmuzzlehack;
extern cvar_t mod_h2holey_bugged, mod_halftexel, mod_nomipmap;
extern cvar_t mod_quake_nearest;	//FTESurf Patch 2294
cvar_t r_nolerp								= CVARF	("r_nolerp", "0", CVAR_ARCHIVE);
cvar_t r_noframegrouplerp					= CVARF	("r_noframegrouplerp", "0", CVAR_ARCHIVE);
cvar_t r_nolightdir							= CVARF	("r_nolightdir", "0", CVAR_ARCHIVE);
cvar_t r_novis								= CVARF	("r_novis", "0", CVAR_ARCHIVE);
/*
FTESurf.  Noclipping in the void: draw the whole world, drop the entities.

Patch 138 does the opposite, on purpose.  When the view leaves the world
r_viewcluster goes to -1, VBSP's PrepareFrame bails and the whole model is drawn
with no PVS test AND no frustum test -- 35,302 faces and 653 props on surf_666
against the 1.6% an average cluster sees -- so it keeps the last cluster that
resolved and you carry on seeing what you could see indoors.

That is right for FALLING into the void and wrong for FLYING out of it, which is
a different gesture with the opposite need: you are out there to look at the map
and pick somewhere to go, and the map is the one thing Patch 138 hides.  So this
reverses it, for noclip only.

BUILD 19 REMOVED THE ENTITY MODES, and it is worth saying why, because they were
the whole of this cvar's original justification.  It shipped as 0/1/2, where 1
"skips models and static props" and 2 "skips every entity", on the reasoning that
the props are per-instance lit models and the world is one batched EBO -- so the
props must be where the cost is.  Reported as "1 and 2 look the same and cost the
same", and the measurement agrees, for a reason neither mode anticipated:

  surf_666, noclipping at z 17000 -- 1,640 units above the spawn, and the probe
  proved that reads cluster -1 -- AIMED AT THE MAP, so the frustum cannot be what
  is doing the rejecting.  Best of five interleaved 512-frame passes:

    looking down-and-east across the map     0: 3355.8   1: 480.5   2: 492.8
    looking straight down over the start     0: 3338.5   1: 328.0   2: 327.3

  and the entity census on every one of those frames, at every mode INCLUDING
  mode 0, where the gates do not run at all:   entities 0 (brush 0)

There are no entities in the void to drop.  The props never become visedicts out
there -- VBSP's own PVS and radius culls reject them before an entity gate could
have an opinion -- so both gates were inert, and the whole difference between 0
and 1 is the world, i.e. Patch 178's forcevis.  Mode 2 reading FASTER than mode 1
at one vantage is the noise floor saying the same thing.

So the gates are gone rather than tuned.  A switch that cannot be shown to do
anything is worse than no switch: it invites exactly the "is this actually doing
anything" question that cost two benchmark runs to answer.  Any nonzero value
still means on, so a config carrying `r_voidvis 2` behaves identically.

0 is exactly Patch 138 as shipped, so this is a one-command A/B.
*/
cvar_t r_voidvis							= CVARFD ("r_voidvis", "1", CVAR_ARCHIVE,
												"What to draw when the view is in the void AND the player is noclipping.\n"
												"0: Patch 138 -- keep the last visible cluster you could see from.\n"
												"1: Draw the whole world, with the frustum and area culls kept.\n"
												"Has no effect anywhere except in the void while noclipping.");
//FTESurf Patch 1627: noclipping through a wall put the eye in solid for 1-3 frames, each a whole-world frame (Lex,
//20 Nov: "a massive fps spike for a frame" on every map). The overview waits until the eye is this far from open space.
cvar_t r_voidvis_margin = CVARFD("r_voidvis_margin", "512", CVAR_ARCHIVE,
	"With r_voidvis, how far (units) the eye must be from where it last saw open space before the void overview starts; nearer, the last visible cluster stays (Patch 138). 0: the overview starts the first frame in solid.");
//FTESurf P1345: independent suppression control keeps identical world visibility for A/B.
cvar_t r_voidscene = CVARFD("r_voidscene", "1", 0,
	"Fast noclip-void overview: world and structural brush models, no props, entities, particles, decals or 3D skyroom. 0 retains the old effects for comparison; does not change r_voidvis or saved quality settings.");
/*
FTESurf Patch 329: no fog while the view is in the void.

r_voidvis draws the WHOLE world for a noclipping player out in the void, and
fog then does the one thing that undoes it.  Source fog is authored for the
playable space -- surf_tensor2 runs a negative fogstart, and the census' p90
fogend is a few thousand units -- so from a vantage thousands of units ABOVE
the map, every surface of it sits past fogend and the player who flew out to
look at the map sees a silhouette in fog colour instead.  The complaint: "if
you noclip into the void with a foggy map, the game leaves the fog on, making
it really hard to see the part of the map you're noclipping to."

The fog is not something the map can be re-authored around, and it is not a
bug in the fog maths either -- cl_fog.qc reproduces Source's min() curve
exactly, and Source itself would draw the same soup from this vantage.  It is
a vantage Source never lets you have.  So the void view, which is already a
deliberate departure from Source (r_voidvis), departs once more: while
r_voidview is true the frame's blended globalfog density is zeroed, which is
not merely transparent fog -- density 0 is what gates PERMUTATION_FOG, so the
fog is not compiled into the shaders at all that frame.

Gated on r_voidview and not on a fresh contents test because every input to
"in the void, noclipping, and being shown the whole world" is already fused
there, once per primary view, in Surf_SetupFrame: a player who merely FELL out
of the map keeps their fog (and their Patch 138 last-good-cluster view), and
recursive views -- skyrooms, mirrors, portals -- never inherit the main view's
answer.  Zeroed per frame AFTER CL_BlendFog rather than by touching cl.fog,
so the player's fog state is never modified: fly back inside and the very
next frame blends and draws the map's own fog again, with no edge to re-emit
and nothing for the QC in cl_fog.qc to know about.

Deliberately NOT declared in render.h: the two readers (gl_rmain.c, vk_init.c)
carry a local extern beside their existing `extern cvar_t r_fog_linear` in the
same block, so this patch changes no engine header and an incremental m-rel
build is trustworthy -- the makefiles do not track header deps, and a cvar
that costs one line per backend is not worth a forced full recompile.
*/
cvar_t r_voidfog							= CVARFD ("r_voidfog", "1", CVAR_ARCHIVE,
												"Whether fog is drawn while the view is in the void and the player is noclipping.\n"
												"0: keep the map's fog -- everything you flew out to see is past fogend, so it is fog colour.\n"
												"1: no fog in the void (default).  Fog returns the frame you are back inside.\n"
												"Has no effect anywhere r_voidvis does not.");
// Center-depth ordering is practical for separated panes, not intersecting polygons/OIT.
cvar_t r_blendcache = CVARD ("r_blendcache", "1", "FTESurf Patch 1409: on Source maps r_blendsort 2 keeps each static blended face's sorting centre (world and brush-entity faces) instead of recomputing it over every triangle each frame; the order and the picture are the same. 0: recompute every frame (surf_bossfight 287 against 495-538 fps).");
cvar_t r_blendsort_boxes = CVARD ("r_blendsort_boxes", "1", "FTESurf Patch 1457: r_blendsort 2's overlap proofs skip face and triangle pairs whose screen boxes are apart, which could only prove 'no overlap'; the verdicts match clipping every pair while the proof budget lasts, except a rounding sliver (area ~1e-18, no pixel) that clip found between apart boxes. 0: clip every pair (surf_fairy's worst view: sort 0.92 against 1.2 ms).");
cvar_t r_blendsort_lazy = CVARD ("r_blendsort_lazy", "1", "FTESurf Patch 1463: r_blendsort 2's second pass asks a strictly ordered pair whether the faces overlap only when the sort needs that edge to choose the next face, not for every pair up front; the order is the same unless the proof budget runs out during that pass. 0: every pair up front.");
cvar_t r_blendsort_clipcull = CVARD ("r_blendsort_clipcull", "1", "FTESurf Patch 1465: r_blendsort 2 leaves out a translucent static-world (or identity brush entity) face whose every vertex is beyond one plane of the clip volume: off screen, or past a water capture's clip plane. It draws nothing; kept, it joins the plane graph. 0: keep them.");
cvar_t r_blendsort_retry = CVARD ("r_blendsort_retry", "4", "FTESurf Patch 1490: when r_blendsort 2's sort fails in a way no certificate can keep (r_blendsort_cert), the view keeps that unsorted order and sorts again only every this many frames while the failure's pass-2 cycle still holds. 1: sort every frame, as before.");
cvar_t r_blendsort_cert = CVARD ("r_blendsort_cert", "1", "FTESurf Patch 1465: when r_blendsort 2's sort fails it keeps why passes 1 and 2 failed (a cycle, or an edge that must cross an unsorted draw); while both still hold in a later view the sort is skipped, as it would end in the same unsorted order. 0: sort every view; 2: sort anyway and report a certified view where a pass did not fail.");
cvar_t r_blendsort = CVARFD ("r_blendsort", "1", CVAR_ARCHIVE,
	"Blended surface ordering.\n"
	"0: emit order.\n"
	"1: BSP walk order, refined across ordinary static world planes (default).\n"
	"2: OpenGL global center-depth sort of plain world/static mesh faces; a brush entity sorts whole at its box centre, as Source, and its panes join the plane proof where it can order them.\n"
	"Models/procedural/cache batches use coarse center-depth commands; weapon/depthhack draws follow them.\n"
	"Capture/portal/sky batches remain immediate and unsorted; other backends use mode 1.");

/*
FTESurf Patch: r_reflectcube -- one switch that every cubemap reflection obeys.

Reported as "with Cubemaps off and Env maps off I have no reflections on the
world textures, except on one map".  Both of those cvars belong to the hl2
plugin and both act while a MATERIAL IS BEING GENERATED, which turns out not to
be enough for either of two independent reasons:

  hl2_cubemaps is CVAR_MAPLATCH and decides what VBSP_LoadCubemaps puts into
  mod->envmaps while the BSP is parsed.  Mod_LoadModel skips that parse entirely
  for a model that is already MLS_LOADED, so a map still resident from earlier in
  the session keeps whatever the FIRST parse produced.

  hl2_envmap clears $envmap before the material is emitted, so the regenerated
  script carries no `reflectcube` line -- but Shader_Reset PRESERVES
  shader->defaulttextures across a regenerate (it detaches the block, memsets the
  shader, and reattaches it intact), so the texid the previous generation loaded
  is still there.  BE_RenderMeshProgram decides the cubemap permutation from
  those texnums, not from the script, so the reflection outlives its own cvar.

Neither is fixable where it happens: the first is inherent to a load-time cvar,
and clearing defaulttextures on a regenerate would also drop the base, bump and
luma the MODEL loader puts there, repainting every Q1BSP wall in the shared game.

So this sits at the point of USE instead -- in the backends, downstream of
generation, loading and caching alike.  It cannot be outrun by a stale shader, a
resident BSP, a literal .shader script that never went through the plugin, or a
Q1BSP dpreflectcube.  Not CVAR_SHADERSYSTEM: needing a reload is the failure it
exists to fix, and it would cost the ~600ms full re-parse to boot.

1 is byte-for-byte the previous build, so this is inert in quakers and a
one-command A/B here.
*/
cvar_t r_reflectcube						= CVARAFD ("r_reflectcube", "1", NULL, CVAR_ARCHIVE,
													"Cubemap and envmap reflections on world and model surfaces.\n"
													"0: off everywhere, whatever the material or the map asks for.\n"
													"1: normal (default).");
//FTESurf Patch 268 B: the same runtime-gate argument, one level down.  These two
//sit beside r_reflectcube because they are read in the same two places it is
//(the permutation gate and T_GEN_REFLECTCUBE in the backends).
cvar_t r_envcubemap							= CVARAFD ("r_envcubemap", "1", NULL, CVAR_ARCHIVE,
													"$envmap env_cubemap materials reflect the map's nearest baked cubemap when the hl2 plugin asks for it. 0 = compile the reflection out, as before Patch 268 B.");
cvar_t r_reflectcube_nosky					= CVARAFD ("r_reflectcube_nosky", "0", NULL, CVAR_ARCHIVE,
													"1 = when a surface's nearest baked cubemap is missing or not yet loaded, reflect neutral grey instead of the sky/black.");
//FTESurf Patch 268 C: the same runtime-gate argument again.  hl2_cubelight decides what
//the plugin COMPILES (#BUMPCUBE); this decides, at the uniform upload, whether the cube
//the shader reads is the entity's or all zeros.  An all-zero cube makes the shader's
//ratio e/e -- exactly 1.0 -- so 0 is the pre-268-C picture to the bit, on a loaded map,
//with no regenerate and no reload.
cvar_t r_cubelight							= CVARAFD ("r_cubelight", "1", NULL, CVAR_ARCHIVE,
													"Per-pixel ambient-cube relief on bumped Source props, where the hl2 plugin compiles it in (hl2_cubelight). 0 = upload an empty cube, which makes the shader's ratio exactly 1 -- the picture before Patch 268 C. 2 = a synthetic cube lit hard from above, to check the bumped-normal path works at all where the map's own cube is nearly uniform (a diagnostic, not a look).");
cvar_t r_part_rain							= CVARFD ("r_part_rain", "0",
												CVAR_ARCHIVE,
												"Enable particle effects to emit off of surfaces. Mainly used for weather or lava/slime effects.");
cvar_t r_softwarebanding_cvar				= CVARFD ("r_softwarebanding", "0", CVAR_SHADERSYSTEM|CVAR_RENDERERLATCH|CVAR_ARCHIVE, "Utilise the Quake colormap in order to emulate 8bit software rendering. This results in banding as well as other artifacts that some believe adds character. Also forces nearest sampling on affected surfaces (palette indicies do not interpolate well).");
qboolean r_softwarebanding;
cvar_t r_speeds								= CVAR ("r_speeds", "0");
cvar_t r_stainfadeammount					= CVAR  ("r_stainfadeammount", "1");
cvar_t r_stainfadetime						= CVAR  ("r_stainfadetime", "1");
cvar_t r_stains								= CVARFC("r_stains", IFMINIMAL("0","0"),
												CVAR_ARCHIVE,
												Cvar_Limiter_ZeroToOne_Callback);
cvar_t r_renderscale						= CVARFD("r_renderscale", "1", CVAR_ARCHIVE, "Provides a way to enable subsampling or super-sampling");
cvar_t r_fxaa								= CVARFD("r_fxaa", "0", CVAR_ARCHIVE, "Runs a post-procesing pass to strip the jaggies.");
//FTESurf Patch 2183: temporal anti-aliasing (OpenGL)
cvar_t r_taa								= CVARFD("r_taa", "0", CVAR_ARCHIVE, "FTESurf Patch 2183: temporal anti-aliasing (OpenGL). The camera moves by a fraction of a pixel each frame and the frames are blended, found again by depth as you move, so edges, thin lines and shimmering textures smooth out over a few frames. Works with or without vid_multisample (with it, it is like NVIDIA's TXAA). Replaces r_fxaa while on.");
cvar_t r_taa_blend							= CVARFD("r_taa_blend", "0.1", CVAR_ARCHIVE, "FTESurf Patch 2183: r_taa's weight of the newest frame (0.02-1). Lower is smoother and slower to react; 1 is no blending.");
cvar_t r_taa_sharpen						= CVARFD("r_taa_sharpen", "0", CVAR_ARCHIVE, "FTESurf Patch 2183: r_taa gives back this much of the newest frame's detail (0-1).");
cvar_t r_taa_clip							= CVARFD("r_taa_clip", "1.25", CVAR_ARCHIVE, "FTESurf Patch 2183: how far (in standard deviations of the colours around a pixel) the blended history may stray from this frame. Lower ghosts less and flickers more.");
cvar_t r_taa_jitter							= CVARFD("r_taa_jitter", "1", CVAR_ARCHIVE, "FTESurf Patch 2183: r_taa's camera offset per frame, in pixels of a one-pixel pattern (0 = no offset: only blending).");
cvar_t r_taa_reset							= CVARFD("r_taa_reset", "64", CVAR_ARCHIVE, "FTESurf Patch 2183: a camera that moves further than this in one frame (a teleport) starts r_taa's blend again.");
cvar_t r_taa_motion							= CVARFD("r_taa_motion", "8", CVAR_ARCHIVE, "FTESurf Patch 2183: r_taa keeps less history where the picture moves fast: full blending up to 1 pixel of motion a frame, none at this many (fast surfing is mostly motion). 0 blends whatever the motion.");
//FTESurf Patch 2276: speed blur (OpenGL)
cvar_t r_speedblur							= CVARFD("r_speedblur", "0", CVAR_ARCHIVE, "FTESurf Patch 2276: motion blur from your own speed (OpenGL). Only the camera's movement blurs, never turning: near walls and ramps streak, the point you are heading for and the distance stay sharp. No pass below r_speedblur_minspeed; while on, the scene keeps a depth target at any speed (a little GPU time).");
cvar_t r_speedblur_shutter					= CVARFD("r_speedblur_shutter", "0.012", CVAR_ARCHIVE, "FTESurf Patch 2276: seconds of movement each streak shows (the strength). The same at any frame rate.");
cvar_t r_speedblur_minspeed					= CVARFD("r_speedblur_minspeed", "900", CVAR_ARCHIVE, "FTESurf Patch 2276: speed (units a second) below which there is no blur and no pass.");
cvar_t r_speedblur_fullspeed				= CVARFD("r_speedblur_fullspeed", "1600", CVAR_ARCHIVE, "FTESurf Patch 2276: speed at which the blur reaches full strength; it fades in from r_speedblur_minspeed.");
cvar_t r_speedblur_max						= CVARFD("r_speedblur_max", "0.05", CVAR_ARCHIVE, "FTESurf Patch 2276: the longest streak, as a fraction of the screen's height.");
cvar_t r_speedblur_samples					= CVARFD("r_speedblur_samples", "16", CVAR_ARCHIVE, "FTESurf Patch 2276: most samples a pixel takes (4-32); short streaks take fewer (one per 3 pixels).");
cvar_t r_speedblur_debug					= CVARFD("r_speedblur_debug", "0", CVAR_NOSAVE, "FTESurf Patch 2276: 1 shows each pixel's streak (red/green = length across/down, blue = capped); 2 prints the velocity, its source and the strength once a second; 3 keeps a paused replay's speed (World of Surf), to compare blur on a still frame.");
cvar_t r_graphics							= CVARFD("r_graphics", "1", CVAR_ARCHIVE, "Turning this off will result in ascii-style rendering.");
cvar_t r_postprocshader						= CVARD("r_postprocshader", "", "Specifies a custom shader to use as a post-processing shader");
//FTESurf Patch 1230: machine-set by CSQC while a pass tests against the scene (the aura glow).
cvar_t r_scenedepth							= CVARD("r_scenedepth", "0", "1 keeps the 3D view's depth as the texture rt/$lastgameviewdepth, rendering through a texture if nothing else does, so CSQC passes can test against the scene. Set by the game while it needs it.");
cvar_t r_scenedepth_drawn					= CVARFD("r_scenedepth_drawn", "0", CVAR_NOSAVE|CVAR_NOTFROMSERVER, "Set by the engine at every screen view: 1 when that view wrote rt/$lastgameviewdepth. A pass that tests against it must not trust an older frame's depth.");
/*
FTESurf Patch 288: the colour-correction stage's shader name.

MACHINE-SET, not a setting.  A Source map's colour_correction entities name one
or more 32x32x32 LUTs and a weight for each, so the shader that applies them is
per-map and content-derived; the hl2 plugin generates it at map load and writes
its name here, and clears this back to "" for a map that has none.  It is a cvar
rather than an internal pointer because the renderer and the plugin have no other
channel, and it is SEPARATE from r_postprocshader for the reason recorded beside
RDF_COLOURCORRECT: a user who has set a post-process shader must not lose it the
moment they load a graded map.

Not CVAR_ARCHIVE: saving a per-map generated shader name into config.cfg would
apply one map's grade to the next one loaded.
*/
cvar_t r_underwateroverlay					= CVARFD("r_underwateroverlay", "", 0, "Names the post-process drawn in place of the underwater warp while the eye is in a Source water volume.  Set by the hl2 plugin each frame from the volume's $underwateroverlay. On Source maps OpenGL draws a valid overlay; an empty, missing or invalid overlay means no warp.");	//FTESurf Patch 1013
cvar_t r_colourcorrection					= CVARAD("r_colourcorrection", "", "r_colorcorrection", "Names the shader used by the colour-correction post-process stage.  Set by the hl2 plugin from a Source map's color_correction entities; setting it by hand is supported but it is overwritten at the next map load.  Switch the feature off with hl2_colourcorrection 0, which is what leaves this empty.");
cvar_t r_postprocess					= CVARFD("r_postprocess", "1", CVAR_ARCHIVE, "FTESurf Patch 1459: 0 draws the scene as rendered -- no bloom, map colour grade, FXAA, r_postprocshader or underwater warp. Gamma and brightness still apply. The gfx menu's Post-process row.");
cvar_t r_wallcolour							= CVARAF ("r_wallcolour", "128 128 128",
													  "r_wallcolor", CVAR_RENDERERCALLBACK|CVAR_SHADERSYSTEM);//FIXME: broken
//cvar_t r_walltexture						= CVARF ("r_walltexture", "",
//												CVAR_RENDERERCALLBACK|CVAR_SHADERSYSTEM);	//FIXME: broken
cvar_t r_wateralpha							= CVARF  ("r_wateralpha", "1",
												CVAR_ARCHIVE | CVAR_SHADERSYSTEM);
cvar_t r_lavaalpha							= CVARF  ("r_lavaalpha", "",
												CVAR_ARCHIVE | CVAR_SHADERSYSTEM);
cvar_t r_slimealpha							= CVARF  ("r_slimealpha", "",
												CVAR_ARCHIVE | CVAR_SHADERSYSTEM);
cvar_t r_telealpha							= CVARF  ("r_telealpha", "",
												CVAR_ARCHIVE | CVAR_SHADERSYSTEM);
cvar_t r_hlwater_hidesides					= CVARFD ("r_hlwater_hidesides", "1",
												CVAR_ARCHIVE,
												"Half-Life BSPs only. Hides the vertical and downward-facing faces of a water volume, keeping only the surface you can actually swim through - GoldSrc never showed the sides, and with the sky writing no depth on a HL map they are visible straight through the skybox.\nFTE has always done this for water built as a brush ENTITY (func_water etc); this extends it to water built into worldspawn, which is where 338 such faces live across the Sven Co-op map set (58 in th_ep1_00 alone).\nTurn this off if a map builds a WATERFALL out of vertical water faces, which this would hide.\nTakes effect on the next map load.");
cvar_t r_hlwater_entalpha					= CVARFD ("r_hlwater_entalpha", "0",
												CVAR_ARCHIVE,
												"Whether a liquid brush ENTITY (func_water and friends) multiplies its own entity alpha into the water shader on top of r_wateralpha.\n0 (default): it does not. A pool draws at exactly r_wateralpha, identical to water built into worldspawn.\n1: legacy. The GoldSrc \"renderamt\" key becomes an entity alpha, and defaultwarp.glsl multiplies it by r_wateralpha - so a func_water with renderamt 128 renders at HALF the alpha of worldspawn water beside it, and needs r_wateralpha 2 to look as solid. renderamt values from 65 to 255 are common across the Sven Co-op map set, so how transparent a pool looked depended on which map it was in.\nTurn this on if you want a mapper's per-pool renderamt back.");
cvar_t r_wateralpha_extendpvs				= CVARFD ("r_wateralpha_extendpvs", "0",
												CVAR_ARCHIVE,
												"When 1 and r_wateralpha < 1, the renderer ORs the PVS of every fluid leaf THE CAMERA CAN SEE into the visible set, so transparent water shows the geometry on the other side. ONLY needed for legacy maps compiled without transparent-water vis support (vanilla GoldSrc maps, q1bsp compiled with classic vis). Modern maps compiled with ericw-tools vis or any vis tool that handles transparent water at compile time already have correct PVS — leave this 0 for those.\n2: as 1, plus a console readout of how many fluid leafs are being merged.\nWhile this is on and r_wateralpha < 1, the temporal scene cache is forced OFF on q1/hl maps (see r_temporalscenecache): the cache returns a PVS built without the fluid merge, which made this cvar inert and left translucent water blending over unpainted framebuffer. Set this to 0 to get the cache, and its performance, back.");
cvar_t r_waterwarp							= CVARFD ("r_waterwarp", "1",
												CVAR_ARCHIVE, "Enables fullscreen warp, preferably via glsl. -1 specifies to force the fov warp fallback instead which can give a smidge more performance.");
cvar_t r_waterripple						= CVARFD ("r_waterripple", "3",
												CVAR_ARCHIVE | CVAR_SHADERSYSTEM, "Makes liquid (water/slime/lava/teleport) surfaces ripple as a real subdivided mesh: the value is the wave height in world units, 0 disables. Turning it on from 0, or changing r_waterripple_tess, requires a map reload (the tessellation is baked into the world at load); changing the height or r_waterripple_speed updates live.");
cvar_t r_waterripple_tess					= CVARFD ("r_waterripple_tess", "64",
												CVAR_ARCHIVE, "Grid cell size, in world units, for r_waterripple tessellation. Smaller = smoother ripples but more vertices. Read at map load.");
cvar_t r_waterripple_speed					= CVARFD ("r_waterripple_speed", "1",
												CVAR_ARCHIVE | CVAR_SHADERSYSTEM, "Speed multiplier for the r_waterripple wave motion.");
cvar_t r_waterripple_react					= CVARFD ("r_waterripple_react", "1",
												CVAR_ARCHIVE | CVAR_SHADERSYSTEM, "Makes liquid surfaces REACT to gameplay: players jumping in / wading, and bullets and props hitting the water spawn expanding ripple rings on the mesh. The value scales the strength of those rings; 0 disables the reaction (the ambient r_waterripple wave is separate). Like the wave this needs the water tessellated, so turning it on from 0 needs a map reload; the strength updates live. Sources are spawned from QC via the addwaterripple builtin.");

//interactive water ripples fed by R_AddWaterRipple (see render.h).  A fixed ring buffer: new
//sources overwrite the oldest slot, and the renderer's DEFORMV_RIPPLE pass skips any whose
//lifetime has elapsed, so nothing has to be explicitly pruned.
waterripple_t r_waterripples[MAX_WATERRIPPLES];
static int r_waterripples_next;
void R_AddWaterRipple(const vec3_t org, float amp, float size, float speed, float lifetime)
{
	waterripple_t *r;
	if (r_waterripple_react.value <= 0)
		return;	//reaction disabled (the ambient wave is a separate cvar); drop it
	if (amp <= 0 || lifetime <= 0)
		return;
	r = &r_waterripples[r_waterripples_next];
	r_waterripples_next = (r_waterripples_next + 1) % MAX_WATERRIPPLES;
	VectorCopy(org, r->origin);
	r->starttime = r_refdef.time;
	r->amp = amp;
	r->size = (size > 1)? size : 16;
	r->speed = (speed > 0)? speed : 60;
	r->lifetime = lifetime;
}

cvar_t r_replacemodels						= CVARFD ("r_replacemodels", IFMINIMAL("","md3 md2 md5mesh"),
												CVAR_ARCHIVE, "A list of filename extensions to attempt to use instead of mdl.");

cvar_t r_lightmap_nearest					= CVARFD ("gl_lightmap_nearest", "0", CVAR_ARCHIVE, "Use nearest sampling for lightmaps. This will give a more blocky look. Meaningless when gl_lightmap_average is enabled.");
cvar_t r_lightmap_average					= CVARFD ("gl_lightmap_average", "0", CVAR_ARCHIVE, "Determine lightmap values based upon the center of the polygon. This will give a more buggy look, quite probably.");
cvar_t r_lightmap_format					= CVARFCD ("r_lightmap_format", "", CVAR_ARCHIVE, R_Lightmap_Format_Changed, "Overrides the default texture format used for lightmaps. rgb9e5 is a good choice for HDR.");

//otherwise it would defeat the point.
cvar_t scr_allowsnap						= CVARFD ("scr_allowsnap", "0",
												CVAR_NOTFROMSERVER, "Whether to allow server-requested screenshot requests to check for gpu driver hacks.");
cvar_t scr_centersbar						= CVAR  ("scr_centersbar", "2");
cvar_t scr_centertime						= CVARD  ("scr_centertime", "2", "Centerprint messages will be displayed for this long before disappearing.");
cvar_t scr_logcenterprint					= CVARD  ("con_logcenterprint", "1", "Specifies whether to print centerprints on the console.\n0: never\n1: single-player or coop only.\n2: always.");
cvar_t scr_conalpha							= CVARCD ("scr_conalpha", "0.7",
												Cvar_Limiter_ZeroToOne_Callback, "How opaque the console should be when there's still stuff going on behind.");
cvar_t scr_consize							= CVARD  ("scr_consize", "0.5", "Proportion of the screen to be covered by the console when its focused. Valid range is 0ish to 1.");
cvar_t scr_conspeed							= CVARD  ("scr_conspeed", "2000", "How fast the console careers onto the screen.");
cvar_t scr_fov_mode							= CVARFD  ("scr_fov_mode", "4", CVAR_ARCHIVE, "Controls what the fov cvar actually controls:\n0: largest axis (ultra-wide monitors means less height will be visible).\n1: smallest axis (ultra-wide monitors will distort at the edges).\n2: horizontal axis.\n3: vertical axis.\n4: 4:3 horizontal axis, padded for wider resolutions (for a more classic fov)");
cvar_t scr_fov								= CVARFCD("fov", "90", CVAR_ARCHIVE, SCR_Fov_Callback,
												"field of vision, 1-170 degrees, standard fov is 90, nquake defaults to 108.");
cvar_t scr_fov_viewmodel					= CVARFD("r_viewmodel_fov", "", CVAR_ARCHIVE,
												"field of vision, 1-170 degrees, standard fov is 90, nquake defaults to 108.");
cvar_t scr_printspeed						= CVARD  ("scr_printspeed", "16", "How rapidly each character is displayed during outro messages.");
cvar_t scr_showpause						= CVAR  ("showpause", "1");
cvar_t scr_showturtle						= CVARD  ("showturtle", "0", "Enables a low-framerate indicator.");
cvar_t scr_turtlefps						= CVAR  ("scr_turtlefps", "10");
cvar_t scr_sshot_compression				= CVARD  ("scr_sshot_compression", "75", "Requsted compression ratio as a percentage. For jpeg this is the quantisation quality and has a direct impact on image quality vs size. For png this ranges between 0 for best and 100 for worst with final image quality being unchanged because png is loseless.");
cvar_t scr_sshot_type						= CVARD  ("scr_sshot_type", "png", "This specifies the default extension(and thus file format) for screenshots.\nKnown extensions are: png, jpg/jpeg, bmp, pcx, tga, ktx, dds.");
cvar_t scr_sshot_prefix						= CVARF  ("scr_sshot_prefix", "screenshots/fte-", CVAR_NOTFROMSERVER);
//FTESurf Patch 211
cvar_t scr_sshot_mapname					= CVARFD ("scr_sshot_mapname", "1", CVAR_NOTFROMSERVER, "Names an unnamed screenshot after the current map, counting up per map.\n0: <scr_sshot_prefix><date>-<n> (the stock name).\n1: <directory of scr_sshot_prefix><mapname>_000, then _001, and so on. `menu` is used when no map is loaded.");
cvar_t scr_viewsize							= CVARFC("viewsize", "100", CVAR_ARCHIVE, SCR_Viewsize_Callback);

#ifdef ANDROID
cvar_t vid_conautoscale						= CVARAF ("vid_conautoscale", "2",
												"scr_conscale"/*qs*/ /*"vid_conscale"ez*/, CVAR_ARCHIVE | CVAR_RENDERERCALLBACK);
#else
cvar_t vid_conautoscale						= CVARAFD ("vid_conautoscale", "0",
												"scr_conscale"/*qs*/ /*"vid_conscale"ez*/, CVAR_ARCHIVE | CVAR_RENDERERCALLBACK, "Changes the 2d scale, including hud, console, and fonts. To specify an explicit font size, divide the desired 'point' size by 8 to get the scale. High values will be clamped to maintain at least a 320*200 virtual size.");
#endif
cvar_t vid_baseheight						= CVARD ("vid_baseheight", "", "Specifies a mod's target height and used only when the 2d scale is not otherwise forced. Unlike vid_conheight the size is not fixed and will be padded to avoid inconsistent filtering.");
cvar_t vid_minsize							= CVARFD ("vid_minsize", "320 200",
												0, "Specifies a mod's minimum virtual size (to be set inside the mod's default.cfg file). The virtual size will always be at least this big. Windows may not be resized below this value either (which may reduce video mode options), but might require a vid_restart to take effect when switching between mods.");
cvar_t vid_conheight						= CVARFD ("vid_conheight", "0",
												CVAR_ARCHIVE, "Specifies the virtual height of the screen. If 0, will be inferred by vid_conwidth or other settings, according to aspect etc.");
cvar_t vid_conwidth							= CVARFD ("vid_conwidth", "0",
												CVAR_ARCHIVE | CVAR_RENDERERCALLBACK, "Specifies the virtual width of the screen. Should generally be left as 0 to allow the correct aspect to be used despite video mode changes.");
//see R_RestartRenderer_f for the effective default 'if (newr.renderer == -1)'.
//Patch 494: NOTFROMSERVER -- an archived value is loaded at RESTRICT_LOCAL on the
//next launch, so a server-written "gl <dll>" here outlived Patch 488's gate.
cvar_t vid_renderer							= CVARFD ("vid_renderer", "",
													 CVAR_ARCHIVE | CVAR_VIDEOLATCH | CVAR_NOTFROMSERVER, "Specifies which backend is used. Values that might work are: sv (dedicated server), headless (null renderer), vk (vulkan), gl (opengl), egl (opengl es), d3d9 (direct3d 9), d3d11 (direct3d 11, with default hardware rendering), d3d11 warp (direct3d 11, with software rendering).");
cvar_t vid_renderer_opts					= CVARFD ("_vid_renderer_opts", NULL, CVAR_NOSET|CVAR_NOSAVE, "The possible video renderer apis, in \"value\" \"description\" pairs, for gamecode to read.");

cvar_t vid_bpp								= CVARFD ("vid_bpp", "0",
												CVAR_ARCHIVE | CVAR_VIDEOLATCH, "The number of colour bits to request from the renedering context");
cvar_t vid_depthbits						= CVARFD ("vid_depthbits", "0",
												CVAR_ARCHIVE | CVAR_VIDEOLATCH, "The number of depth bits to request from the renedering context. Try 24.");
cvar_t vid_desktopsettings					= CVARFD ("vid_desktopsettings", "0",
												CVAR_ARCHIVE | CVAR_VIDEOLATCH, "Ignore the values of vid_width and vid_height, and just use the same settings that are used for the desktop.");
#ifdef FTE_TARGET_WEB
cvar_t vid_fullscreen						= CVARF ("vid_fullscreen", "0",	CVAR_ARCHIVE|CVAR_VIDEOLATCH);
#else
//FTESurf Patch 268: the numbering is borderless-before-exclusive now.  See
//VID_InternalFullscreenMode below for why the value is translated rather than
//the engine renumbered, and vid_fullscreen_order for how to get the old order.
cvar_t vid_fullscreen						= CVARFD ("vid_fullscreen", "1",	CVAR_ARCHIVE|CVAR_VIDEOLATCH, "Specifies whether the game should be fullscreen or not (requires vid_restart).\n0: Windowed. Maximized to the desktop work area unless a vid_width/vid_height was asked for - see vid_winmaximize.\n1: Borderless fullscreen. Fills the screen without changing the display mode or interfering with anything else.\n2: Traditional fullscreen-exclusive video mode, with a real mode switch.\nSet vid_fullscreen_order 0 to get FTE's upstream numbering instead, where 1 and 2 are the other way round.");
#endif
//FTESurf Patch 268
cvar_t vid_fullscreen_order					= CVARFD ("vid_fullscreen_order", "1", CVAR_ARCHIVE, "Which numbering vid_fullscreen uses.\n0: FTE upstream - 0 windowed, 1 exclusive, 2 borderless.\n1: FTESurf - 0 windowed, 1 borderless, 2 exclusive.\nOnly the cvar's meaning changes; the engine's internal modes are the same either way.");
cvar_t vid_winmaximize						= CVARFD ("vid_winmaximize", "2", CVAR_ARCHIVE, "Whether a windowed session (vid_fullscreen 0, and anything that toggles back to windowed) is maximized.\n2: Always maximize - a normal window with a title bar, filling the desktop, with the taskbar still visible. vid_width/vid_height are ignored for this mode only; they still control borderless and exclusive fullscreen.\n1: Maximize when no size was asked for, or when the requested size plus its border and caption will not fit on the usable desktop. A size that does fit is used exactly.\n0: Never. A window whose client area is exactly vid_width*vid_height, even if that is larger than the screen and puts its title bar out of reach.\nUse 1 or 0 if you need a windowed capture at a specific resolution.");
cvar_t vid_minonfocusloss					= CVARFD ("vid_minonfocusloss", "1", CVAR_ARCHIVE, "Minimize the window when it loses focus.\n0: Never - alt-tabbing out of a borderless window leaves it where it is.\n1: Minimize whenever the window is not a plain window, which includes borderless.\n2: Minimize only for a real exclusive-fullscreen mode switch, which is the only mode that has to give the display back.");
//FTESurf Patch 766
cvar_t vid_borderless_capture				= CVARFD ("vid_borderless_capture", "1", CVAR_ARCHIVE|CVAR_VIDEOLATCH, "Whether screen capture can see borderless fullscreen (Windows, OpenGL; requires vid_restart; not with vid_srgb 2 or more).\n1: The window hangs one pixel past an edge of the screen that has no other monitor (the one below if every side has one), so it stays on the desktop compositor and OBS display capture sees the game. It is then presented as a window is, so G-SYNC needs its windowed mode and vid_vsync 0 does not tear.\n0: Exactly the screen's size. NVIDIA's OpenGL driver then presents the active window directly, as in exclusive fullscreen, and display capture gets no frames.");
cvar_t vid_exclusive_desktopres				= CVARFD ("vid_exclusive_desktopres", "1", CVAR_ARCHIVE|CVAR_VIDEOLATCH, "What resolution exclusive fullscreen uses.\n0: Whatever vid_width/vid_height say, which will mode-switch the monitor if that is not what it is already running.\n1: Detect the display's current resolution and refresh rate and use that, so going exclusive does not change your mode. vid_width/vid_height still apply to the other modes.");
cvar_t vid_height							= CVARFD ("vid_height", "0",
												CVAR_ARCHIVE | CVAR_VIDEOLATCH, "The screen height to attempt to use, in physical pixels. 0 means use desktop resolution.");
cvar_t vid_multisample						= CVARAFD ("vid_multisample", "0", "vid_samples",
													CVAR_ARCHIVE, "The number of samples to use for Multisample AntiAliasing (aka: msaa). A value of 1 explicitly disables it.");
cvar_t vid_refreshrate						= CVARF ("vid_displayfrequency", "0",
												CVAR_ARCHIVE | CVAR_VIDEOLATCH);
cvar_t vid_srgb								= CVARFD ("vid_srgb", "0",
													  CVAR_ARCHIVE, "-1: Only the framebuffer should use sRGB colourspace, textures and colours will be assumed to be linear. This has the effect of just brightening the screen according to a gamma ramp of about 2.2 (or .45 in quake's backwards gamma terms).\n0: Off. Colour blending will be wrong, you're likely to see obvious banding.\n1: Use sRGB extensions/support to ensure that the lighting aproximately matches real-world lighting (required for PBR).\n2: Attempt to use a linear floating-point framebuffer, which should enable monitor support for HDR.\nNote that driver behaviour varies by a disturbing amount, and much of the documentation conflicts with itself (the term 'linear' is awkward when the eye's perception of linear is non-linear).");
cvar_t vid_wndalpha							= CVARD ("vid_wndalpha", "1", "When running windowed, specifies the window's transparency level.");
#if defined(_WIN32) && defined(MULTITHREAD)
cvar_t vid_winthread						= CVARFD ("vid_winthread", "", CVAR_ARCHIVE|CVAR_VIDEOLATCH, "When enabled, window messages will be handled by a separate thread. This allows the game to continue rendering when Microsoft Windows blocks while resizing, etc.");
#endif
//more readable defaults to match conwidth/conheight.
cvar_t vid_width							= CVARFD ("vid_width", "0",
												CVAR_ARCHIVE | CVAR_VIDEOLATCH, "The screen width to attempt to use, in physical pixels. 0 means use desktop resolution.");
cvar_t vid_dpi_x							= CVARFD ("vid_dpi_x", "0", CVAR_NOSET, "For mods that need to determine the physical screen size (like with touchscreens). 0 means unknown");
cvar_t vid_dpi_y							= CVARFD ("vid_dpi_y", "0", CVAR_NOSET, "For mods that need to determine the physical screen size (like with touchscreens). 0 means unknown");

cvar_t	r_stereo_separation					= CVARD("r_stereo_separation", "4", "How far apart your eyes are, in quake units. A non-zero value will enable stereoscoping rendering. You might need some of them retro 3d glasses. Hardware support is recommended, see r_stereo_context.");
cvar_t	r_stereo_convergence				= CVARD("r_stereo_convergence", "0", "Nudges the angle of each eye inwards when using stereoscopic rendering.");
cvar_t	r_stereo_method						= CVARFD("r_stereo_method", "0", CVAR_ARCHIVE, "Value 0 = Off.\nValue 1 = Attempt hardware acceleration. Requires vid_restart.\nValue 2 = red/cyan.\nValue 3 = red/blue.\nValue 4=red/green.\nValue 5=eye strain.");

cvar_t	r_xflip = CVARAF("leftisright", "0", "r_mirrorworld", 0);	//Patch 982: Source's name too

extern cvar_t r_dodgytgafiles;
extern cvar_t r_dodgypcxfiles;
extern cvar_t r_keepimages;
extern cvar_t r_ignoremapprefixes;
extern cvar_t r_dodgymiptex;
extern char *r_defaultimageextensions;
extern cvar_t r_imageextensions;
extern cvar_t r_image_downloadsizelimit;
extern cvar_t r_drawentities;
extern cvar_t r_drawviewmodel;
extern cvar_t r_drawworld;
extern cvar_t r_fullbright;
cvar_t	r_mirroralpha = CVARFD("r_mirroralpha","1", CVAR_SHADERSYSTEM|CVAR_RENDERERLATCH, "Specifies how the default shader is generated for the 'window02_1' texture. Values less than 1 will turn it into a mirror.");
extern cvar_t r_netgraph;
cvar_t	r_norefresh = CVAR("r_norefresh","0");
extern cvar_t r_novis;
extern cvar_t r_speeds;
extern cvar_t r_waterwarp;

#ifdef BEF_PUSHDEPTH
cvar_t	r_polygonoffset_submodel_factor = CVARD("r_polygonoffset_submodel_factor", "0", "z-fighting avoidance. Pushes submodel depth values slightly towards the camera depending on the slope of the surface.");
cvar_t	r_polygonoffset_submodel_offset = CVARD("r_polygonoffset_submodel_offset", "0", "z-fighting avoidance. Pushes submodel depth values slightly towards the camera by a consistent distance.");
cvar_t	r_polygonoffset_submodel_maps = CVARD("r_polygonoffset_submodel_map", "e?m? r?m? hip?m?", "List of maps on which z-fighting reduction should be used. wildcards accepted.");
#endif
cvar_t	r_polygonoffset_shadowmap_offset = CVAR("r_polygonoffset_shadowmap_factor", "0.05");
cvar_t	r_polygonoffset_shadowmap_factor = CVAR("r_polygonoffset_shadowmap_offset", "0");

cvar_t	r_polygonoffset_stencil_factor = CVAR("r_polygonoffset_stencil_factor", "0.01");
cvar_t	r_polygonoffset_stencil_offset = CVAR("r_polygonoffset_stencil_offset", "1");

rendererstate_t currentrendererstate;

#if defined(GLQUAKE)
cvar_t	gl_workaround_ati_shadersource		= CVARD	 ("gl_workaround_ati_shadersource", "1", "Work around ATI driver bugs in the glShaderSource function. Can safely be enabled with other drivers too.");
cvar_t	vid_gl_context_version				= CVARD  ("vid_gl_context_version", "", "Specifies the version of OpenGL to try to create.");
cvar_t	vid_gl_context_forwardcompatible	= CVARD  ("vid_gl_context_forwardcompatible", "0", "Requests an opengl context with no depricated features enabled.");
cvar_t	vid_gl_context_compatibility		= CVARD  ("vid_gl_context_compatibility", "1", "Requests an OpenGL context with fixed-function backwards compat.");
cvar_t	vid_gl_context_debug				= CVARD  ("vid_gl_context_debug", "0", "Requests a debug opengl context. This provides better error oreporting.");	//for my ati drivers, debug 1 only works if version >= 3
cvar_t	vid_gl_context_es					= CVARD  ("vid_gl_context_es", "0", "Requests an OpenGLES context. Be sure to set vid_gl_context_version to 2 or so."); //requires version set correctly, no debug, no compat
cvar_t	vid_gl_context_robustness			= CVARD	("vid_gl_context_robustness", "1", "Attempt to enforce extra buffer protection in the gl driver, but can be slower with pre-gl3 hardware.");
cvar_t	vid_gl_context_selfreset			= CVARD	("vid_gl_context_selfreset", "1", "Upon hardware failure, have the engine create a new context instead of depending on the drivers to restore everything. This can help to avoid graphics drivers randomly killing your game, and can help reduce memory requirements.");
cvar_t	vid_gl_context_noerror				= CVARD	("vid_gl_context_noerror", "", "Disables OpenGL's error checks for a small performance speedup. May cause segfaults if stuff wasn't properly implemented/tested.");

cvar_t	gl_immutable_textures				= CVARFD ("gl_immutable_textures", "1", CVAR_VIDEOLATCH, "Controls whether to use immutable GPU memory allocations for OpenGL textures. This potentially means less work for the drivers and thus higher framerates.");
cvar_t	gl_immutable_buffers				= CVARFD ("gl_immutable_buffers", "1", CVAR_VIDEOLATCH, "Controls whether to use immutable GPU memory allocations for static OpenGL vertex buffers. This potentially means less work for the drivers and thus higher framerates.");
cvar_t	gl_pbolightmaps						= CVARFD ("gl_pbolightmaps", "1", CVAR_RENDERERLATCH, "Controls whether to use PBOs for streaming lightmap updates. This prevents CPU stalls while the driver reads out the lightmap data (lightmap updates are still not free though).");
#endif

#if 1
cvar_t r_tessellation						= CVARAFD  ("r_tessellation", "0", "gl_ati_truform", CVAR_SHADERSYSTEM, "Enables+controls the use of blinn tessellation on the fallback shader for meshes, equivelent to a shader with 'program defaultskin#TESS'. This will look stupid unless the meshes were actually designed for it and have suitable vertex normals.");
cvar_t gl_ati_truform_type					= CVAR  ("gl_ati_truform_type", "1");
cvar_t r_tessellation_level					= CVAR  ("r_tessellation_level", "5");
cvar_t gl_blend2d							= CVAR  ("gl_blend2d", "1");
cvar_t gl_blendsprites						= CVARFD  ("gl_blendsprites", "0", CVAR_SHADERSYSTEM, "Specifies how sprites are blended.\n0: Alpha tested.\n1: Premultiplied blend.\n2: Additive blend.");
cvar_t r_deluxemapping_cvar					= CVARAFD ("r_deluxemapping", "1", "r_glsl_deluxemapping",
												CVAR_ARCHIVE|CVAR_RENDERERLATCH, "Enables bumpmapping based upon precomputed light directions.\n0=off\n1=use if available\n2=auto-generate (if possible)");
cvar_t mod_loadsurfenvmaps					= CVARD ("r_loadsurfenvmaps", "1", "Load local reflection environment-maps, where available. These are normally defined via env_cubemap entities dotted around the place.");
qboolean r_deluxemapping;
cvar_t r_shaderblobs						= CVARD ("r_shaderblobs", "0", "If enabled, can massively accelerate vid restarts / loading (especially with the d3d renderer). Can cause issues when upgrading engine versions, so this is disabled by default.");
cvar_t gl_compress							= CVARAFD ("gl_compress", "0", "r_ext_compressed_textures"/*q3*/, CVAR_ARCHIVE, "Enable automatic texture compression even for textures which are not pre-compressed.");
cvar_t gl_conback							= CVARFCD ("gl_conback", "",
												CVAR_RENDERERCALLBACK, R2D_Conback_Callback, "Specifies which conback shader/image to use. The Quake fallback is gfx/conback.lmp");
//cvar_t gl_detail							= CVARF ("gl_detail", "0",
//												CVAR_ARCHIVE);
//cvar_t gl_detailscale						= CVAR  ("gl_detailscale", "5");
cvar_t gl_font								= CVARFD ("gl_font", "",
													  CVAR_RENDERERCALLBACK|CVAR_ARCHIVE, "Specifies the font file to use. a value such as FONT:ALTFONT specifies an alternative font to be used when ^^a is used.\n"
													  "When using TTF fonts, you will likely need to scale text to at least 150% - vid_conautoscale 1.5 will do this.\n"
													  "TTF fonts may be loaded from your windows directory. \'gl_font cour?col=1,1,1:couri?col=0,1,0\' loads eg: c:\\windows\\fonts\\cour.ttf, and uses the italic version of courier for alternative text, with specific colour tints."
													  );
cvar_t con_textfont							= CVARAFD ("con_textfont", "", "gl_consolefont",
													  CVAR_RENDERERCALLBACK|CVAR_ARCHIVE, "Specifies the font file to use. a value such as FONT:ALTFONT specifies an alternative font to be used when ^^a is used.\n"
													  "When using TTF fonts, you will likely need to scale text to at least 150% - vid_conautoscale 1.5 will do this.\n"
													  "TTF fonts may be loaded from your windows directory. \'gl_font cour?col=1,1,1:couri?col=0,1,0\' loads eg: c:\\windows\\fonts\\cour.ttf, and uses the italic version of courier for alternative text, with specific colour tints."
													  );
cvar_t gl_lateswap							= CVAR  ("gl_lateswap", "0");
cvar_t gl_lerpimages						= CVARFD  ("gl_lerpimages", "1", CVAR_ARCHIVE, "Enables smoother resampling for images which are not power-of-two, when the drivers do not support non-power-of-two textures.");
//cvar_t gl_lightmapmode						= SCVARF("gl_lightmapmode", "",
//												CVAR_ARCHIVE);
cvar_t gl_load24bit							= CVARF ("gl_load24bit", "1",
												CVAR_ARCHIVE|CVAR_RENDERERLATCH);

cvar_t	r_clear								= CVARAF("r_clear","0",
													 "gl_clear", 0);
cvar_t	r_clearcolour						= CVARAFC("r_clearcolour", "0.12 0.12 0.12", "r_clearcolor"/*american spelling*/, 0, R_ClearColour_Changed);
cvar_t gl_max_size							= CVARFD  ("gl_max_size", "8192", CVAR_RENDERERLATCH, "Specifies the maximum texture size that the engine may use. Textures larger than this will be downsized. Clamped by the value the driver supports.");
cvar_t gl_menutint_shader					= CVARD  ("gl_menutint_shader", "1", "Controls the use of GLSL to desaturate the background when drawing the menu, like quake's dos software renderer used to do before the ugly dithering of winquake.");

//by setting to 64 or something, you can use this as a wallhack
//FTESurf Patch 1257: 2, twice the depth precision of 1 and Source's 3D-sky value (main view: 7); review 1:
//4 put the rewind chase camera's and replay eyes' near walls and ceilings through the near plane
cvar_t gl_mindist							= CVARAD ("gl_mindist", "2", "r_nearclip",
												"Distance to the near clip plane. Smaller values may damage depth precision, high values can potentialy be used to see through walls...");

cvar_t gl_motionblur						= CVARF ("gl_motionblur", "0",
												CVAR_ARCHIVE);
cvar_t gl_motionblurscale					= CVAR  ("gl_motionblurscale", "1");
cvar_t gl_overbright						= CVARFC ("gl_overbright", "1",
												CVAR_ARCHIVE,
												Surf_RebuildLightmap_Callback);
cvar_t gl_overbright_all					= CVARF ("gl_overbright_all", "0",
												CVAR_ARCHIVE);
cvar_t gl_picmip							= CVARFD  ("gl_picmip", "0", CVAR_ARCHIVE, "Reduce world/model texture sizes by some exponential factor.");
cvar_t gl_picmip2d							= CVARFD  ("gl_picmip2d", "0", CVAR_ARCHIVE, "Reduce hud/menu texture sizes by some exponential factor.");
cvar_t gl_picmip_world						= CVARFD  ("gl_picmip_world", "0", CVAR_ARCHIVE, "Effectively added to gl_picmip for the purposes of world textures.");
cvar_t gl_picmip_sprites					= CVARFD  ("gl_picmip_sprites", "0", CVAR_ARCHIVE, "Effectively added to gl_picmip for the purposes of sprite textures.");
cvar_t gl_picmip_other						= CVARFD  ("gl_picmip_other", "0", CVAR_ARCHIVE, "Effectively added to gl_picmip for the purposes of model textures.");
cvar_t gl_nohwblend							= CVARD  ("gl_nohwblend","1", "If 1, don't use hardware gamma ramps for transient effects that change each frame (does not affect long-term effects like holding quad or underwater tints).");
//cvar_t gl_schematics						= CVARD  ("gl_schematics", "0", "Gimmick rendering mode that draws the length of various world edges.");
cvar_t gl_smoothcrosshair					= CVAR  ("gl_smoothcrosshair", "1");
cvar_t	gl_maxdist							= CVARAD	("gl_maxdist", "0", "gl_farclip", "The distance of the far clip plane. If set to 0, some fancy maths will be used to place it at an infinite distance.");

#ifdef SPECULAR
cvar_t gl_specular							= CVARFD  ("gl_specular", "0.3", CVAR_ARCHIVE|CVAR_SHADERSYSTEM, "Multiplier for specular effects.");
cvar_t gl_specular_power					= CVARF  ("gl_specular_power", "32", CVAR_ARCHIVE|CVAR_SHADERSYSTEM);
cvar_t gl_specular_fallback					= CVARF  ("gl_specular_fallback", "0.05", CVAR_ARCHIVE|CVAR_RENDERERLATCH);
cvar_t gl_specular_fallbackexp				= CVARF  ("gl_specular_fallbackexp", "1", CVAR_ARCHIVE|CVAR_RENDERERLATCH);
#endif

// The callbacks are not in D3D yet (also ugly way of seperating this)
cvar_t gl_texture_anisotropic_filtering		= CVARAFCD("gl_texture_anisotropy", "4",
												"gl_texture_anisotropic_filtering"/*old*/, CVAR_ARCHIVE | CVAR_RENDERERCALLBACK,
												Image_TextureMode_Callback, "Allows for higher quality textures on surfaces that slope away from the camera (like the floor). Set to 16 or something. Only supported with trilinear filtering.");
cvar_t gl_texturemode						= CVARAFCD("gl_texturemode", "GL_LINEAR_MIPMAP_LINEAR", "r_texturemode"/*q3*/,
												CVAR_ARCHIVE | CVAR_RENDERERCALLBACK | CVAR_SAVE, Image_TextureMode_Callback,
												"Specifies how world/model textures appear. Typically 3 letters eg "S_COLOR_GREEN"nll"S_COLOR_WHITE" or "S_COLOR_GREEN"lll"S_COLOR_WHITE".\nFirst letter can be l(inear) or n(earest) and says how to upscale low-res textures (n for the classic look - often favoured for embedded textures, l for blurry - best for high-res textures).\nThe middle letter can be set to '.' to disable mipmaps, or n for ugly banding with distance, or l for smooth mipmap transitions.\nThe third letter says what to do when the texture is too high resolution, and should generally be set to 'l' to reduce sparkles including when aiming for the classic lego look.");
cvar_t gl_texture_lodbias					= CVARAFCD("d_lodbias", "0", "gl_texture_lodbias",
												CVAR_ARCHIVE | CVAR_RENDERERCALLBACK,
												Image_TextureMode_Callback, "Biases choice of mipmap levels. Positive values will give more blury textures, while negative values will give crisper images (but will also give some mid-surface aliasing artifacts).");
cvar_t gl_mipcap							= CVARAFCD("d_mipcap", "0 1000", "gl_miptexLevel",
												CVAR_ARCHIVE | CVAR_RENDERERCALLBACK,
												Image_TextureMode_Callback, "Specifies the range of mipmap levels to use.");
cvar_t gl_texturemode2d						= CVARFCD("gl_texturemode2d", "GL_LINEAR",
												CVAR_ARCHIVE | CVAR_RENDERERCALLBACK, Image_TextureMode_Callback,
												"Specifies how 2d images are sampled. format is a 3-tupple ");
cvar_t r_font_linear						= CVARF("r_font_linear", "1", CVAR_ARCHIVE);
//FTESurf Patch 1236: coverage curve for antialiased glyphs, applied when a glyph is baked (vid_reload to see a change).
cvar_t r_font_gamma						= CVARFD("r_font_gamma", "1.4", CVAR_ARCHIVE, "Exponent for antialiased glyph coverage: 1 leaves it as rasterised, above 1 fills edges in (light text on dark then reads as if blended in linear light; dark text on light gets heavier too). Not applied while vid_srgb 1 or 2 has the renderer blend in linear light. Applies to glyphs baked after a change; vid_reload re-bakes.");
cvar_t r_font_kerning						= CVARFD("r_font_kerning", "1", CVAR_ARCHIVE, "Pair kerning from the font's GPOS kern feature (U+0020 to U+00FF) for QC drawstring and stringwidth. Takes effect at once.");	//FTESurf Patch 1236
cvar_t r_font_postprocess_outline			= CVARFD("r_font_postprocess_outline", "0", 0, "Controls the number of pixels of dark borders to use around fonts.");
cvar_t r_font_postprocess_mono				= CVARFD("r_font_postprocess_mono", "0", 0, "Disables anti-aliasing on fonts.");

#if defined(HAVE_LEGACY) && defined(AVAIL_FREETYPE)
cvar_t dpcompat_smallerfonts				= CVARFD("dpcompat_smallerfonts", "0", 0, "Mimics DP's behaviour of using a smaller font size than was actually requested.");
#endif

cvar_t vid_triplebuffer						= CVARAFD ("vid_triplebuffer", "1", "gl_triplebuffer", CVAR_ARCHIVE, "Specifies whether the hardware is forcing tripplebuffering on us, this is the number of extra page swaps required before old data has been completely overwritten.");

cvar_t r_portalrecursion					= CVARFD ("r_portalrecursion", "1", CVAR_ARCHIVE, "How many rooms deep you see through portals: 1 is the room behind a portal, 2 also shows the portal in that room open, and so on. Each level renders the scene again. 0 draws every portal closed.");
cvar_t r_portaldrawplanes					= CVARD  ("r_portaldrawplanes", "0", "Draw front and back planes in portals. Debug feature.");
cvar_t r_portalonly							= CVARD  ("r_portalonly", "0", "Don't draw things which are not portals. Debug feature.");
/* FTESurf Patch 206.  r_portalrecursion bounds the DEPTH of the portal tree and
   nothing has ever bounded its WIDTH, so the cost is portals-visible ^ depth: on
   surf_kitsune's eighteen doors at recursion 2 that is roughly 342 complete
   R_RenderScene calls per frame, each re-running the world walk, batch
   generation and lighting from scratch.  It is not a slow frame, it is an
   unplayable one, and it is why the feature reads as "laggy" rather than as
   "expensive".

   Bounding the width is also what gives the intended LOOK.  A portal that is
   not recursed into is not a hole: GLBE_SubmitMeshesPortals is skipped for it
   entirely, so neither a scene nor a depth mask is emitted, the batch falls
   through to the ordinary sort list, and a zero-pass portal shader draws
   nothing -- leaving the wall behind it intact.  Closed, in other words, which
   is exactly what a portal too far down the chain should look like. */
cvar_t r_portalmaxviews						= CVARFD ("r_portalmaxviews", "2", CVAR_ARCHIVE, "How many portals may be rendered as portals in any one view, largest-on-screen first. The rest render closed. 0 removes the limit, which is the pre-Patch-206 behaviour and is quadratic in the number of visible portals.");
/* FTESurf Patch 206.  A release mingw build has no symbols and there is no
   debugger here, so the way to find out which of three interleaved stages is
   responsible for a wrong PICTURE is the same as for a crash: remove one stage
   at a time and look.  This found the answer in one launch after four spent
   reading the code, and it is kept for the next time a backend disagrees. */
cvar_t r_portal_aperturecull				= CVARD  ("r_portal_aperturecull", "8", "FTESurf Patch 2151: a portal door's far view culls to the door's rectangle on screen, grown by this many pixels: only that part of its image is ever seen. 0 = the whole screen, as before Patch 2151.");
cvar_t r_portaldebug						= CVARD  ("r_portaldebug", "0", "Portal rendering bisect. 0 normal. 1 skip the recursed scene (aperture drawn but empty). 2 skip the depth mask that protects a portal's contents. 3 skip the inner mask that hides other portals from this one's scene. 4 skip Patch 220's rebuild-after-recursion, restoring the pre-220 submit.");
/* FTESurf Patch 208.  FTE paints a portal's far scene over the whole screen and
   trusts the world to repaint everywhere but the hole; where that repaint fails,
   the far room covers the entire wall.  Confining the recursed frame to the
   aperture's projected rectangle makes that impossible instead of unlikely.
   Kept as a switch because it CONTAINS a bug rather than curing it -- 0 is how
   you get the raw symptom back to look at. */
cvar_t r_portalscissor						= CVARFD ("r_portalscissor", "1", CVAR_ARCHIVE, "Clip a portal's recursed view to the aperture's projected rectangle, so the far side cannot paint outside the doorway. 0 renders it over the whole screen, which is the pre-Patch-208 behaviour. Has no effect on a portal material that uses `portalfbo` -- see r_portalfbo.");
/* FTESurf Patch 210.  Patches 206-208 all worked on the same design: paint the
   far room over the whole screen, then try to confine it.  This one changes the
   design -- the far room goes into a texture and the aperture polygon paints
   itself with it, so "outside the doorway" is not a place the far room can
   reach.  Read at SHADER PARSE time, so a change needs r_restart (or a map
   deliberate, and CVAR_RENDERERLATCH is what keeps it honest: the value cannot
   change without the vid_reload that reparses the shaders, so what the cvar says
   and what the materials were built for can never disagree. */
cvar_t r_portalfbo							= CVARFD ("r_portalfbo", "1", CVAR_ARCHIVE|CVAR_RENDERERLATCH, "Portal materials declaring `portalfbo` render their far view to a texture and paint it on the aperture polygon, exactly filling the doorway. 0 falls back to the Patch 206-208 design: the far view is painted over the whole screen and masked back off, bounded by r_portalscissor. Read when materials are parsed, so a change applies on vid_reload.");
/* FTESurf Patch 287 -- a portal's far view was culled by the NEAR view's areas.
   Source BSPs partition the world into areas joined by areaportals, and
   r_refdef.areabits says which are reachable from the camera.  It is computed
   once per view, from r_refdef.vieworg, and latched by areabitsknown
   (r_surf.c:3676 for the engine loaders, mod_vbsp.c:7409 for Source).
   GLR_DrawPortal moves vieworg to the far side of the link but never cleared
   that latch, so the recursed view inherited the areabits belonging to the room
   the player is standing in -- and every leaf on the far side whose area is not
   reachable from HERE was refused, leaving the doorway black.
   R_DrawSkyroom has always cleared it (gl_warp.c:365, "recalculate areas
   clientside"), which is why the 3D skybox never had this and portals did.
   0 is the old behaviour exactly.  Not RENDERERLATCH: it is read per frame. */
cvar_t r_portalareas						= CVARFD ("r_portalareas", "0", CVAR_ARCHIVE, "Recompute Source areaportal visibility from a portal's own far-side viewpoint. 0 inherits the near view's areabits, which culls any far-side area that is not reachable from where the player stands (a black doorway). Has no effect on maps without areas.");
cvar_t r_noaliasshadows						= CVARF ("r_noaliasshadows", "0", CVAR_ARCHIVE);
cvar_t r_lodscale							= CVARFD ("r_lodscale", "5", CVAR_ARCHIVE, "Scales the level-of-detail reduction on models (for those that have lod).");
cvar_t r_lodbias							= CVARFD ("r_lodbias", "0", CVAR_ARCHIVE, "Biases the level-of-detail on models (for those that have lod).");
//nettest Patch 100: model entities are otherwise frustum-culled ONLY, so a prop 3000qu away still
//pays a full batch-gen, skeletal build, lightmap sample, uniform upload and draw call in every pass
//while covering almost no pixels.  This culls a model entity once its projected on-screen size drops
//below the threshold.  Size-aware for free (it is screen coverage, not raw distance), so a van stays
//visible far out while a grass tuft drops early.  0 = off (the stock behaviour).
cvar_t r_model_mincoverage					= CVARFD ("r_model_mincoverage", "0", CVAR_ARCHIVE, "Cull model entities whose projected on-screen size (fraction of screen height, as used by the LOD selector) falls below this. Players, viewmodels and skeletal-object entities are exempt from this AND from the near-plane reject it enables (their e->origin is not a world position). 0 = off. Try 0.002-0.01 on prop-dense maps.");
cvar_t r_batchsort						= CVARD ("r_batchsort", "1", "FTESurf Patch 831: sort opaque model batches by shader, model and surface, so consecutive draws share their state. 0 draws them in entity order (the A/B).");
cvar_t r_multidraw						= CVARD ("r_multidraw", "1", "FTESurf Patch 831: draw a batch of several meshes straight from its index buffer with one glMultiDrawElements, where the compatibility profile copied every index into a fresh list per draw. 0 = the copy (the A/B).");
cvar_t r_instancing						= CVARD ("r_instancing", "1", "FTESurf Patch 831: draw a run of identical props (same model, surface and material, after r_batchsort) as one instanced draw. 0 draws each prop alone (the A/B); 2 prints one frame's runs.");
static void R_ShadowsChanged(cvar_t *var, char *oldvalue)
{
#ifdef RTLIGHTS
	Sh_ShadowModeChanged(var);
#endif
}
// GL retains both receiver permutations; Vulkan selects an atlas/program at draw time.
cvar_t r_shadows							= CVARFCD ("r_shadows", "-1", CVAR_ARCHIVE, R_ShadowsChanged, "-1: renderer default (off on OpenGL, eligible Source shadows with Vulkan beta effects). 0: off. 0 to 1: OpenGL blob opacity. 2: shadow maps where supported. Baked shadows are unchanged.");
//nettest: whether BRUSH entities (the inline "*N" submodels a map's func_ classes are made of)
//cast shadows at all.  DEFAULT 0 = models only: doors, lifts, crates, buttons and invisible
//clip/trigger brushwork stop casting, while the world itself and every model entity keep doing
//so.  Consumed in Surf_GenBrushBatches (r_surf.c), which every brush-model entity passes through
//regardless of whether it was drawn by CSQC or by engine entity replication.
cvar_t r_shadows_bmodels					= CVARFD ("r_shadows_bmodels", "0", CVAR_ARCHIVE, "Whether brush entities (func_door, func_wall, func_train, func_pushable ... - the map's inline *N submodels) cast shadows. 0 = models only (default): only model entities and the world itself cast. 1 = brush entities cast too, the stock behaviour.");
cvar_t r_showbboxes							= CVARFD("r_showbboxes", "0", 0, "Debugging. Shows bounding boxes. 1=ssqc, 2=csqc. Red=solid, Green=stepping/toss/bounce, Blue=onground.");
cvar_t r_showhull							= CVARFD("r_showhull", "0", 0, "Debugging. Draws the convex-hull collision geometry of SOLID_PHYSICS_TRIMESH props as green lines. 1=ssqc, 2=csqc.");
cvar_t r_showhull_maxdist					= CVARFD("r_showhull_maxdist", "1024", 0, "r_showhull: only draw the hulls of props within this many units of the view, so a prop-dense scene doesn't overflow the line buffer (distant hulls would stop drawing). 0 = unlimited.");
cvar_t r_showfields							= CVARD("r_showfields", "0", "Debugging. Shows entity fields boxes (entity closest to crosshair). 1=ssqc, 2=csqc, 3=snapshots.");
cvar_t r_showshaders						= CVARD("r_showshaders", "0", "Debugging. Shows the name of the (worldmodel) shader being pointed to.");
cvar_t r_lightprepass_cvar					= CVARFD("r_lightprepass", "0", CVAR_ARCHIVE, "Experimental. Attempt to use a different lighting mechanism (aka: deferred lighting). Requires vid_reload to take effect.");
int r_lightprepass;

cvar_t r_shadow_bumpscale_basetexture		= CVARD  ("r_shadow_bumpscale_basetexture", "0", "bumpyness scaler for generation of fallback normalmap textures from models");
cvar_t r_shadow_bumpscale_bumpmap			= CVARD  ("r_shadow_bumpscale_bumpmap", "4", "bumpyness scaler for _bump textures");

cvar_t r_shadow_heightscale_basetexture		= CVARD  ("r_shadow_heightscale_basetexture", "0", "scaler for generation of height maps from legacy paletted content.");
cvar_t r_shadow_heightscale_bumpmap			= CVARD  ("r_shadow_heightscale_bumpmap", "1", "height scaler for 8bit _bump textures");

cvar_t r_glsl_pbr							= CVARFD  ("r_glsl_pbr", "0", CVAR_ARCHIVE|CVAR_SHADERSYSTEM, "Force PBR shading.");
cvar_t r_glsl_offsetmapping					= CVARFD  ("r_glsl_offsetmapping", "0", CVAR_ARCHIVE|CVAR_SHADERSYSTEM, "Enables the use of paralax mapping, adding fake depth to textures.");
cvar_t r_glsl_offsetmapping_scale			= CVAR  ("r_glsl_offsetmapping_scale", "0.04");
cvar_t r_glsl_offsetmapping_reliefmapping	= CVARFD("r_glsl_offsetmapping_reliefmapping", "0", CVAR_ARCHIVE|CVAR_SHADERSYSTEM, "Changes the paralax sampling mode to be a bit nicer, but noticably more expensive at high resolutions. r_glsl_offsetmapping must be set.");
cvar_t r_glsl_turbscale_reflect				= CVARFD  ("r_glsl_turbscale_reflect", "1", CVAR_ARCHIVE, "Controls the strength of the water reflection ripples (used by the altwater glsl code).");
cvar_t r_glsl_turbscale_refract				= CVARFD  ("r_glsl_turbscale_refract", "1", CVAR_ARCHIVE, "Controls the strength of the underwater ripples (used by the altwater glsl code).");
cvar_t r_glsl_emissive						= CVARFD  ("r_glsl_emissive", "1", CVAR_SHADERSYSTEM, "When set, specifies that the _luma or _glow textures are emissive... When 0 they are taken as a mask for the proportion of the lightmap that will apply (for q2e compat, has issues with overbrights).");

cvar_t r_fastturbcolour						= CVARFD ("r_fastturbcolour", "0.1 0.2 0.3", CVAR_ARCHIVE, "The colour to use for water surfaces draw with r_waterstyle 0.");
// Use the selected renderer, not the requested vid_renderer string (the driver can fall back).
cvar_t vk_source_effects_active = CVARFD("vk_source_effects_active", "0", CVAR_NOSET|CVAR_NOSAVE|CVAR_NOTFROMSERVER,
	"Read-only: whether Vulkan beta effect defaults are active on the running renderer.");
/*FTESurf Patch 2284: whether hl2_water -1 / hl2_refract -1 draw full Source water and glass (live reflection and
  refraction). OpenGL always does now (Lex, 12 Dec: its captures are cheap, r_capturerate); Vulkan with its beta effects
  on (Patch 2249). The bloom and sun-shadow defaults stay vk_source_effects_active's (Vulkan only).*/
cvar_t r_source_fullfx_active = CVARFD("r_source_fullfx_active", "0", CVAR_NOSET|CVAR_NOSAVE|CVAR_NOTFROMSERVER,
	"Read-only (FTESurf Patch 2284): whether hl2_water -1 and hl2_refract -1 draw full Source water and glass on the running renderer: OpenGL always, Vulkan unless vk_source_effects 0.");
static void R_VulkanBetaEffectsChanged(cvar_t *var, char *oldvalue)
{
	Cvar_ForceSet(&vk_source_effects_active, qrenderer == QR_VULKAN && var->ival ? "1" : "0");
	Cvar_ForceSet(&r_source_fullfx_active, (qrenderer == QR_OPENGL || (qrenderer == QR_VULKAN && var->ival)) ? "1" : "0");
}
static cvar_t vk_source_effects = CVARFCD("vk_source_effects", "1", CVAR_ARCHIVE|CVAR_SHADERSYSTEM|CVAR_NOTFROMSERVER,
	R_VulkanBetaEffectsChanged, "Vulkan beta: use full Source water/glass and enable supported sun shadow paths and bloom by default. 0: use the conservative defaults (flat water, translucent glass). OpenGL always defaults to full Source water and glass (Patch 2284) and is not affected.");
// The plugin API masks CVAR_SHADERSYSTEM, so register material modes here first.
static cvar_t hl2_water_shaderpolicy = CVARFD("hl2_water", "-1", CVAR_SHADERSYSTEM,
	"Source water mode. -1: renderer default (full reflection/refraction; flat on Vulkan with vk_source_effects 0). "
	"0: flat translucent, no captures (Patch 1587). 1: live refraction with baked reflection. "
	"2: live refraction/reflection. 3: depth-writing dither. "
	"4: budget animated, translucent fog colour/normals/approximate baked reflection, no captures or screen copy. "
	"5: screen-space (Patch 1020): refraction from a copy of the view, reflection marched through its depth; no extra scene render, reflects only what is on screen. "
	"Budget water is not depth-correct or Source-exact. Changes rebuild materials without restarting the map.");
static cvar_t hl2_dither_alpha_shaderpolicy = CVARFD("hl2_dither_alpha", "1", CVAR_SHADERSYSTEM,
	"Coverage multiplier for dithered Source surfaces. Water keeps a readable minimum unless force is set.");
static cvar_t hl2_dither_force_shaderpolicy = CVARFD("hl2_dither_force", "0", CVAR_SHADERSYSTEM,
	"Explicit coverage for dithered Source surfaces; 0 uses each material's derived coverage.");
// Patch 894: the rest of the hud_gfx material rows, read only while a .vmt is turned into a shader,
// so a change rebuilds materials without restarting the map. Default, help and group as the plugin's.
static cvar_t hl2_refract_shaderpolicy = CVARFD("hl2_refract", "-1", CVAR_SHADERSYSTEM,
	"How Source's Refract materials (glass, windows) are drawn.\n-1: renderer default (refracting; translucent on Vulkan with vk_source_effects 0).\n0: translucent (Patch 1587), no framebuffer copy.\n1: Source's live refraction.\n2: dithered flat if the pane has its own texture, otherwise translucent.");
static cvar_t hl2_translucent_shaderpolicy = CVARFD("hl2_translucent", "1", CVAR_SHADERSYSTEM,
	"$translucent world materials (windows, grates, railings).\n0: draw them OPAQUE -- they keep their texture and lightmap but stop being sorted, which is what they actually cost on a map with a lot of glazing.\n1: as the material author wrote them (default).");
static cvar_t hl2_animated_shaderpolicy = CVARFD("hl2_animated", "0", CVAR_SHADERSYSTEM,
	"Source's AnimatedTexture proxy -- materials whose frames all live in one VTF (smoke, fire, screens, water).\n0: draw frame 0, which is what shipped before and what every one of these materials has always done (default).\n1: cycle them at the rate the material asks for. 3,342 materials across 741 maps carry the proxy, so this moves a large part of the library onto a separate GLSL 130 shader (vmt/animated) that nothing has exercised before -- which is why it is not on by default.");
static cvar_t hl2_envmap_shaderpolicy = CVARFD("hl2_envmap", "1", CVAR_SHADERSYSTEM,
	"Source $envmap reflections on world and model materials, INCLUDING named skybox cubemaps.\n0: no reflections at all; env-mapped surfaces draw as plain diffuse+lightmap.\n1: normal (default). See also hl2_cubemaps, which leaves the shader path alone and only controls the map's own baked env_cubemaps.");
static cvar_t hl2_bumpmap_shaderpolicy = CVARFD("hl2_bumpmap", "1", CVAR_SHADERSYSTEM,
	"Load $bumpmap/$normalmap from Source materials.\n0: no normal maps -- flat lighting, and it also drops the per-pixel work that reads them.\n1: normal (default).");
cvar_t r_waterstyle							= CVARFD ("r_waterstyle", "1", CVAR_ARCHIVE|CVAR_SHADERSYSTEM, "Changes how water, and teleporters are drawn. Possible values are:\n0: fastturb-style block colour.\n1: regular q1-style water.\n2: refraction(ripply and transparent)\n3: refraction with reflection at an angle\n4: ripplemapped without reflections (requires particle effects)\n5: ripples+reflections");
cvar_t r_slimestyle							= CVARFD ("r_slimestyle", "", CVAR_ARCHIVE|CVAR_SHADERSYSTEM, "See r_waterstyle, but affects only slime. If empty, defers to r_waterstyle.");
cvar_t r_lavastyle							= CVARFD ("r_lavastyle", "1", CVAR_ARCHIVE|CVAR_SHADERSYSTEM, "See r_waterstyle, but affects only lava. If empty, defers to r_waterstyle.");
cvar_t r_telestyle							= CVARFD ("r_telestyle", "1", CVAR_ARCHIVE|CVAR_SHADERSYSTEM, "See r_waterstyle, but affects only teleporters. If empty, defers to r_waterstyle.");

cvar_t r_vertexdlights						= CVARD	("r_vertexdlights", "0", "Determine model lighting with respect to nearby dlights. Poor-man's rtlights.");

cvar_t vid_preservegamma					= CVARD ("vid_preservegamma", "0", "Restore initial hardware gamma ramps when quitting.");
cvar_t vid_hardwaregamma					= CVARFD ("vid_hardwaregamma", "1",
												CVAR_ARCHIVE | CVAR_RENDERERLATCH, "Use hardware gamma ramps. 0=ugly texture-based gamma, 1=glsl(windowed) or hardware(fullscreen), 2=always glsl, 3=always hardware gamma (disabled if hardware doesn't support), 4=scene-only gamma.");
cvar_t vid_desktopgamma						= CVARFD ("vid_desktopgamma", "0",
												CVAR_ARCHIVE | CVAR_RENDERERLATCH, "Apply gamma ramps upon the desktop rather than the window.");

cvar_t r_fog_cullentities					= CVARD ("r_fog_cullentities", "1", "0: Never cull entities by fog...\n1: Automatically cull entities according to fog.\n2: Force fog culling regardless ");
cvar_t r_fog_linear							= CVARD ("r_fog_linear", "0", "0: Use Exp/Exp2 fog. 1: Use linear fog.");
cvar_t r_sourcewater = CVARFD("r_sourcewater", "1", CVAR_ARCHIVE, "Source BSPs: replace Quake's orange water overlay with material distance fog, independent of water warp. Use a subtle blue-green fallback if no material declares fog. 0 restores legacy rendering.");
cvar_t r_fog_exp2							= CVARD ("r_fog_exp2", "1", "Expresses how fog fades with distance. 0 (matching DarkPlaces's default) is typically more realistic, while 1 (matching FitzQuake and others) is more common.");
cvar_t r_fog_permutation					= CVARFD ("r_fog_permutation", "1", CVAR_SHADERSYSTEM, "Renders fog using a material permutation. 0 plays nicer with q3 shaders, but 1 is otherwise a better choice.");
//FTESurf Patch 266: r_fog_permutation only reaches shaders that HAVE a program.
//This covers the ones that do not, which until now were never fogged at all.
cvar_t r_fog_progless						= CVARFD ("r_fog_progless", "1", CVAR_ARCHIVE, "Fog surfaces whose material has no GLSL program (Source UnlitGeneric, q3 shaders, anything drawn through the fixed-function path) using fixed-function fog. 0 restores the pre-Patch-266 behaviour, in which those surfaces took no distance fog.");
//FTESurf Patch 1213: Source fogs by distance from the eye (common_fxc.h CalcRangeFogFactorNonFixedFunction:
//distance(eyePos, worldPos)), FTE by view depth; they part toward the screen edges.
//FTESurf Patch 2171 (OpenGL), Patch 2184: here so every renderer registers it
cvar_t r_source_specularonly = CVARFD("r_source_specularonly", "1", CVAR_NOTFROMSERVER,
	"FTESurf Patch 2171: the strength of a Strata specular-only light. Strata gives a material with no specular map a rough "
	"dielectric response (GGX at roughness 1, F0 0.04); 1 fits Lex's Momentum screenshots of bhop_naissancee_act1ab with "
	"hl2_lt_strata_ambient 0.08. Other lights keep gl_specular.");
//FTESurf Patch 2171 (OpenGL), Patch 2184: here so every renderer registers it (r_strata_inpass); Vulkan draws them in its light passes
cvar_t r_strata_inpass = CVARFD("r_strata_inpass", "0", CVAR_NOSET,
	"FTESurf Patch 2171: set by the renderer: 1 when it sums Strata's specular-only lights per pixel (r_gl_rt_fill, realtime "
	"lights on; on Vulkan, realtime lights on: its light passes draw them), so the hl2 plugin does not bake them and the light_rt import keeps them at any r_source_rtlights. Read at map load.");
//FTESurf Patch 2189 (OpenGL), Patch 2201: here so every renderer registers it (Vulkan applies it in its light passes)
cvar_t r_source_falloff = CVARFD("r_source_falloff", "1", CVAR_NOTFROMSERVER,
	"FTESurf Patch 2189: imported Strata lights with a 50% distance fall off as Source's engine computes it: "
	"1/(c + l*d + q*d^2) from the 50% and 0% distances (half the light's brightness at the first, many times it close in), "
	"faded out over the last quarter of the 0% distance. 1: lights with direct light (lamps). 2: specular-only lights too. "
	"0: FTE's 1-d^2/r^2 for all. OpenGL and Vulkan (Patch 2201).");
//FTESurf Patch 2173 (OpenGL), Patch 2181: moved here from gl_backend.c so every renderer registers it
cvar_t r_fog_source = CVARFD("r_fog_source", "1", CVAR_ARCHIVE,
	"FTESurf Patch 2173: on a Source map with linear fog (r_fog_linear 1), blend the fog as Source does: by the fog factor "
	"squared, in linear light (common_ps_fxc.h BlendPixelFog). Mid-range fog is lighter: half way to the fog end it is 25%, "
	"not 50% of display value. 0: the factor itself in display values, the pre-2173 blend. OpenGL and Vulkan (Patch 2181).");
cvar_t r_fog_radial						= CVARFD ("r_fog_radial", "1", CVAR_ARCHIVE, "Fog distance. 0: view depth (FTE). 1: distance from the eye, as Source, on Source maps only. 2: distance from the eye everywhere. Applies to GL shaders and supported Vulkan material programs.");

extern cvar_t gl_dither;
cvar_t	gl_screenangle = CVAR("gl_screenangle", "0");
#endif

#ifdef D3D9QUAKE
cvar_t d3d9_hlsl							= CVAR("d3d_hlsl", "1");
#endif

#if defined(D3DQUAKE)
void GLD3DRenderer_Init(void)
{
#ifdef D3D9QUAKE
	Cvar_Register (&d3d9_hlsl, D3DRENDEREROPTIONS);
#endif
}
#endif

#if defined(GLQUAKE)
extern cvar_t gl_blacklist_texture_compression;
extern cvar_t gl_blacklist_generatemipmap;
void GLRenderer_Init(void)
{
	//gl-specific video vars
	Cvar_Register (&gl_workaround_ati_shadersource, GLRENDEREROPTIONS);
	Cvar_Register (&vid_gl_context_version, GLRENDEREROPTIONS);
	Cvar_Register (&vid_gl_context_debug, GLRENDEREROPTIONS);
	Cvar_Register (&vid_gl_context_forwardcompatible, GLRENDEREROPTIONS);
	Cvar_Register (&vid_gl_context_compatibility, GLRENDEREROPTIONS);
	Cvar_Register (&vid_gl_context_es, GLRENDEREROPTIONS);
	Cvar_Register (&vid_gl_context_robustness, GLRENDEREROPTIONS);
	Cvar_Register (&vid_gl_context_selfreset, GLRENDEREROPTIONS);
	Cvar_Register (&vid_gl_context_noerror, GLRENDEREROPTIONS);

	Cvar_Register (&gl_immutable_textures, GLRENDEREROPTIONS);
	Cvar_Register (&gl_immutable_buffers, GLRENDEREROPTIONS);
	Cvar_Register (&gl_pbolightmaps, GLRENDEREROPTIONS);
//renderer

	Cvar_Register (&gl_affinemodels, GLRENDEREROPTIONS);
	Cvar_Register (&gl_nohwblend, GLRENDEREROPTIONS);
#ifdef QWSKINS
	Cvar_Register (&gl_nocolors, GLRENDEREROPTIONS);
#endif
	Cvar_Register (&gl_finish, GLRENDEREROPTIONS);
	Cvar_Register (&gl_lateswap, GLRENDEREROPTIONS);
	Cvar_Register (&gl_lerpimages, GLRENDEREROPTIONS);

#ifdef PSKMODELS
	Cvar_Register (&dpcompat_psa_ungroup, GLRENDEREROPTIONS);
#endif
#ifdef MD1MODELS
	Cvar_Register (&mod_h2holey_bugged, GLRENDEREROPTIONS);
	Cvar_Register (&mod_halftexel, GLRENDEREROPTIONS);
	Cvar_Register (&mod_nomipmap, GLRENDEREROPTIONS);
#endif
	Cvar_Register (&mod_quake_nearest, GLRENDEREROPTIONS);	//FTESurf Patch 2294
	Cvar_Register (&r_lerpmuzzlehack, GLRENDEREROPTIONS);
	Cvar_Register (&r_noframegrouplerp, GLRENDEREROPTIONS);
	Cvar_Register (&r_portalrecursion, GLRENDEREROPTIONS);
	Cvar_Register (&r_portaldrawplanes, GLRENDEREROPTIONS);
	Cvar_Register (&r_portalonly, GLRENDEREROPTIONS);
	Cvar_Register (&r_portalmaxviews, GLRENDEREROPTIONS);
	Cvar_Register (&r_portaldebug, GLRENDEREROPTIONS);
	Cvar_Register (&r_portal_aperturecull, GLRENDEREROPTIONS);	//FTESurf Patch 2151
#ifdef GLQUAKE
	{
		extern void R_PortalApertureStats_f(void);
		Cmd_AddCommand ("r_portal_aperturestats", R_PortalApertureStats_f);
	}
#endif
	Cvar_Register (&r_portalscissor, GLRENDEREROPTIONS);
	Cvar_Register (&r_portalfbo, GLRENDEREROPTIONS);	//FTESurf Patch 210
	Cvar_Register (&r_portalareas, GLRENDEREROPTIONS);	//FTESurf Patch 287
	Cvar_Register (&r_noaliasshadows, GLRENDEREROPTIONS);

	Cvar_Register (&r_lodscale, GRAPHICALNICETIES);
	Cvar_Register (&r_lodbias, GRAPHICALNICETIES);
	Cvar_Register (&r_model_mincoverage, GRAPHICALNICETIES);	//nettest Patch 100
	Cvar_Register (&r_batchsort, GRAPHICALNICETIES);	//FTESurf Patch 831
	Cvar_Register (&r_multidraw, GRAPHICALNICETIES);	//FTESurf Patch 831
	Cvar_Register (&r_instancing, GRAPHICALNICETIES);	//FTESurf Patch 831

	Cvar_Register (&gl_motionblur, GLRENDEREROPTIONS);
	Cvar_Register (&gl_motionblurscale, GLRENDEREROPTIONS);

	Cvar_Register (&gl_smoothcrosshair, GRAPHICALNICETIES);

//	Cvar_Register (&gl_lightmapmode, GLRENDEREROPTIONS);

	Cvar_Register (&gl_picmip, GLRENDEREROPTIONS);
	Cvar_Register (&gl_picmip2d, GLRENDEREROPTIONS);
	Cvar_Register (&gl_picmip_world, GLRENDEREROPTIONS);
	Cvar_Register (&gl_picmip_sprites, GLRENDEREROPTIONS);
	Cvar_Register (&gl_picmip_other, GLRENDEREROPTIONS);

	Cvar_Register (&r_shaderblobs, GLRENDEREROPTIONS);
	Cvar_Register (&gl_compress, GLRENDEREROPTIONS);
	Cvar_Register (&gl_blacklist_texture_compression, "gl blacklists");
	Cvar_Register (&gl_blacklist_generatemipmap,		"gl blacklists");
//	Cvar_Register (&gl_detail, GRAPHICALNICETIES);
//	Cvar_Register (&gl_detailscale, GRAPHICALNICETIES);
	Cvar_Register (&gl_overbright, GRAPHICALNICETIES);
	Cvar_Register (&gl_overbright_all, GRAPHICALNICETIES);
	Cvar_Register (&gl_dither, GRAPHICALNICETIES);
	Cvar_Register (&r_fog_cullentities, GRAPHICALNICETIES);
	Cvar_Register (&r_fog_linear, GLRENDEREROPTIONS);
	Cvar_Register (&r_sourcewater, GLRENDEREROPTIONS);
	Cvar_Register (&r_fog_exp2, GLRENDEREROPTIONS);
	Cvar_Register (&r_fog_permutation, GLRENDEREROPTIONS);
	Cvar_Register (&r_fog_progless, GLRENDEREROPTIONS);	//FTESurf Patch 266

	Cvar_Register (&r_tessellation, GRAPHICALNICETIES);
	Cvar_Register (&gl_ati_truform_type, GRAPHICALNICETIES);
	Cvar_Register (&r_tessellation_level, GRAPHICALNICETIES);

	Cvar_Register (&gl_screenangle, GLRENDEREROPTIONS);

	Cvar_Register (&r_wallcolour, GLRENDEREROPTIONS);
	Cvar_Register (&r_floorcolour, GLRENDEREROPTIONS);
//	Cvar_Register (&r_walltexture, GLRENDEREROPTIONS);
//	Cvar_Register (&r_floortexture, GLRENDEREROPTIONS);

	Cvar_Register (&r_vertexdlights, GLRENDEREROPTIONS);

//	Cvar_Register (&gl_schematics, GLRENDEREROPTIONS);

	Cvar_Register (&r_vertexlight, GLRENDEREROPTIONS);

	Cvar_Register (&gl_blend2d, GLRENDEREROPTIONS);

	Cvar_Register (&gl_menutint_shader, GLRENDEREROPTIONS);

	Cvar_Register (&r_lightmap_nearest, GLRENDEREROPTIONS);
	Cvar_Register (&r_lightmap_average, GLRENDEREROPTIONS);
	Cvar_Register (&mod_loadsurfenvmaps, GLRENDEREROPTIONS);
}
#endif

void	R_InitTextures (void)
{
	int		x,y, m;
	qbyte	*dest;
	static FTE_ALIGN(4) char r_notexture_mip_mem[(sizeof(texture_t) + 16*16)];

// create a simple checkerboard texture for the default
	r_notexture_mip = (texture_t*)r_notexture_mip_mem;

	r_notexture_mip->vwidth = r_notexture_mip->vheight = 16;
	r_notexture_mip->srcwidth = r_notexture_mip->srcheight = 16;
	r_notexture_mip->srcfmt = TF_SOLID8;

	for (m=0 ; m<1 ; m++)
	{
		dest = (qbyte *)(r_notexture_mip+1);
		for (y=0 ; y< (16>>m) ; y++)
			for (x=0 ; x< (16>>m) ; x++)
			{
				if (  (y< (8>>m) ) ^ (x< (8>>m) ) )
					*dest++ = 0;
				else
					*dest++ = 0xff;
			}
	}
}

static int QDECL ShowFileList (const char *name, qofs_t flags, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	//ignore non-diffuse texture filenames, because they're annoying as heck.
	if (!strstr(name, "_pants.") && !strstr(name, "_shirt.") && !strstr(name, "_upper.") && !strstr(name, "_lower.") && !strstr(name, "_bump.") && !strstr(name, "_norm.") && !strstr(name, "_gloss.") && !strstr(name, "_luma."))
	{
		Con_Printf("%s\n", name);
	}
	return true;
}
void R_ListConfigs_f(void)
{
	COM_EnumerateFiles("*.cfg", ShowFileList, NULL);
	COM_EnumerateFiles("configs/*.cfg", ShowFileList, NULL);
}
void R_ListFonts_f(void)
{
	COM_EnumerateFiles("charsets/*.*", ShowFileList, NULL);
	COM_EnumerateFiles("textures/charsets/*.*", ShowFileList, NULL);
}
void R_ListSkins_f(void)
{
	COM_EnumerateFiles("skins/*.*", ShowFileList, NULL);
}


void R_SetRenderer_f (void);
void R_ReloadRenderer_f (void);

#ifdef _DEBUG
static void R_ShowBatches_f(void)
{
	sh_config.showbatches = true;
}
#endif

/*
FTESurf Patch 268: vid_fullscreen's numbering, translated at the boundary.

The user-facing order is 0=windowed, 1=borderless, 2=exclusive -- borderless
ahead of exclusive, because borderless is what you want almost always and
exclusive is the one you reach for deliberately.  FTE upstream numbers the last
two the other way round.

The translation happens HERE and at the two other places that read the CVAR, and
nowhere else.  rendererstate_t::fullscreen keeps upstream's numbering all the way
down, so every backend, the fallback ladder in R_ApplyRenderer (which hardcodes
1->2->1->0), and D3D9's `d3dpp.Windowed = !info->fullscreen` -- which treats the
field as a boolean -- keep meaning exactly what they meant.  Renumbering the
internals instead would have touched five files and would have silently handed
D3D9 an exclusive mode whenever borderless was asked for.

vid_fullscreen_order 0 restores upstream's numbering.  That is what makes the
change falsifiable: with it off, the same cvar value must produce the old mode.
*/
int VID_InternalFullscreenMode(int userval)
{
	if (!vid_fullscreen_order.ival)
		return userval;		//upstream numbering, untouched
	switch(userval)
	{
	case 1:		return 2;	//user "borderless" is upstream's 2
	case 2:		return 1;	//user "exclusive"  is upstream's 1
	default:	return userval;	//0 is windowed either way
	}
}

/*
FTESurf Patch 268: does a windowed session want to start maximized?

vid_fullscreen 0 used to build a window whose CLIENT area was vid_width by
vid_height, then grow it by the border and caption with AdjustWindowRectEx and
centre it.  At 1920x1200 on a 1920x1200 desktop that is a 1936x1239 window at
(-8,-19): the title bar is off the top of the screen and it covers everything,
which is why "windowed" looked like a broken fullscreen.

Mode 1 was first written as "maximize only when no explicit size was asked for",
to keep the screenshot harness exact.  That was too weak, and it shipped the bug
back: ftesurf.cfg archives vid_width 1920 / vid_height 1200, so BOTH a windowed
startup and `fullscreen_toggle` on the way out of borderless asked for a
1920x1200 client, never maximized, and produced the off-screen-bordered window
described above.  The report was "fullscreen_toggle goes windowed but it's at
full res, so it's borderless to borderless".

Mode 1 was then rewritten as "honour the requested size only if the DECORATED
window fits on the usable desktop", and that failed the SAME user a second time,
from the other direction: something had left vid_width at 640x480 in their
session, 640x480 fits comfortably, so the rule dutifully honoured it and F11
produced a postage stamp.  Report: "it windows at like 640x480, can't you make it
windowed but full screen, but not boarderless? like with the top menu bar, but
maximized?"

Both failures are the same mistake -- inferring intent from vid_width, which is a
stale archived number, not a statement about the window the player wants right
now.  So the DEFAULT is now 2, maximize outright, which is what was asked for both
times and what "windowed" means for a game rather than a tool.  vid_width and
vid_height still fully control the exclusive and borderless modes; they are only
ignored for the windowed one, and only at the default setting.

Mode 1 is kept because the fit rule is genuinely the right answer for a capture
harness that wants an exact window when it can have one, and mode 0 is kept as the
never-touch-it escape hatch.  The fit test is necessarily platform code; this
function only says which of the three answers to use.

	0 = never maximize (exact size, wherever it lands -- upstream's behaviour)
	1 = the caller must run the fit test and decide
	2 = maximize outright
*/
int VID_WindowMaximizePolicy(void)
{
	if (vid_winmaximize.ival >= 2)
		return 2;
	if (vid_winmaximize.ival <= 0)
		return 0;
	if (!(vid_width.ival > 0 && vid_height.ival > 0))
		return 2;	//no size asked for at all -- nothing to honour
	return 1;		//a size was asked for: honour it if it fits, maximize if it cannot
}

/*
FTESurf Patch 268: vid_toggle and fullscreen_toggle stop being the same thing.

Patch 211 gave R_ToggleFullscreen_f a second name because `bind f11 fullscreen`
had been a silent no-op for six builds.  One behaviour under two names was right
then and is wrong now: upstream's toggle goes to whatever vid_fullscreen says, so
with the cvar at 2 a user pressing F11 gets a real exclusive mode switch out of a
key they pressed expecting the window to grow.

	vid_toggle			windowed <-> your configured vid_fullscreen mode
	fullscreen_toggle	windowed <-> BORDERLESS, always

Borderless is the mode worth a keybind: nothing is mode-switched, there is no
display to hand back, alt-tab stays instant, and it is what "make this fill the
screen" means to anyone not thinking about video modes.
*/
static void R_SetFullscreenMode(int targetinternal)
{
	double time;
	rendererstate_t newr;
	int latched;

	if (currentrendererstate.renderer == NULL)
	{
		Con_Printf("vid_toggle: no renderer currently set\n");
		return;
	}
	//vid toggle makes no sense with these two...
	if (currentrendererstate.renderer->rtype == QR_HEADLESS || currentrendererstate.renderer->rtype == QR_NONE)
		return;

	latched = Cvar_ApplyLatches(CVAR_VIDEOLATCH|CVAR_RENDERERLATCH, false);

	newr = currentrendererstate;
	newr.fullscreen = targetinternal;
	if (newr.fullscreen)
	{
		int dbpp, dheight, dwidth, drate;
		if (!Sys_GetDesktopParameters(&dwidth, &dheight, &dbpp, &drate))
		{
			dwidth = DEFAULT_WIDTH;
			dheight = DEFAULT_HEIGHT;
			dbpp = DEFAULT_BPP;
			drate = 0;
		}

		//FTESurf Patch 268: vid_exclusive_desktopres makes exclusive match the display
		//here too, or vid_toggle would mode-switch where a vid_restart would not.
		if (newr.fullscreen == 1 && vid_width.ival>0 && !vid_exclusive_desktopres.ival)
			newr.width = vid_width.ival;
		else
			newr.width = dwidth;
		if (newr.fullscreen == 1 && vid_height.ival>0 && !vid_exclusive_desktopres.ival)
			newr.height = vid_height.ival;
		else
			newr.height = dheight;
	}
	else
	{
		//FTESurf Patch 268: honour the configured window size instead of dropping to
		//640x480 every time you toggle out of fullscreen.  VID_WantMaximizedWindow
		//still decides whether it opens maximized.
		newr.width = (vid_width.ival > 0)?vid_width.ival:DEFAULT_WIDTH;
		newr.height = (vid_height.ival > 0)?vid_height.ival:DEFAULT_HEIGHT;
	}

	//FTESurf Patch 1611: on a backend that can (Wayland + OpenGL) the window changes state in place: no window
	//rebuild, no texture reload, no lost shader warm-up. Only when no latched video/renderer cvar was just applied
	//above, since those need the restart to mean anything.
	if (!latched && VID_SetFullscreenLive && VID_SetFullscreenLive(newr.fullscreen, newr.width, newr.height))
	{
		currentrendererstate.fullscreen = newr.fullscreen;
		currentrendererstate.width = newr.width;
		currentrendererstate.height = newr.height;
		Con_DPrintf("%s: %s, live (no video restart)\n", currentrendererstate.renderer->description, newr.fullscreen?"fullscreen":"windowed");
		return;
	}

	time = Sys_DoubleTime();
	R_RestartRenderer(&newr);
	Con_DPrintf("main thread video restart took %f secs\n", Sys_DoubleTime() - time);
//	COM_WorkerFullSync();
//	Con_Printf("full video restart took %f secs\n", Sys_DoubleTime() - time);
}

//vid_toggle: upstream's behaviour, windowed <-> whatever vid_fullscreen names.
void R_ToggleFullscreen_f(void)
{
	int target;
	if (currentrendererstate.fullscreen)
		target = 0;					//any sort of fullscreen -> windowed
	else if (vid_fullscreen.ival)
		target = VID_InternalFullscreenMode(vid_fullscreen.ival);	//the SECOND cvar boundary, easily missed
	else
		target = 2;					//internal 2 is borderless
	R_SetFullscreenMode(target);
}

//fullscreen_toggle (F11): windowed <-> borderless, regardless of vid_fullscreen.
void R_ToggleBorderless_f(void)
{
	R_SetFullscreenMode(currentrendererstate.fullscreen?0:2);
}

//nettest: a real "flushshaders" command.  Drops the shader cache + rescans the filesystem so freshly-written
//shader files (the mod's custom sprays) are re-parsed AND any shader that wasn't built yet gets rebuilt.  This
//is exactly what the CVAR_SHADERSYSTEM cvars (r_wateralpha etc.) do on change -- which is why nudging
//r_wateralpha "fixed" the see-through CoD water on a dedicated-server connect (the water shaders were stale).
//The mod's CSQC already runs "flushshaders" on map load (client/cl_sprays.qc); it was a silent no-op
//("Unknown command flushshaders") until now, so the water stayed stale on a connect until a manual cvar nudge.
void Shader_NeedReload(qboolean rescanfs);	//nettest: declared in gl/shader.h, not always pulled into this TU
static void R_FlushShaders_f(void)
{
	Shader_NeedReload(true);
	Shader_NeedReload(false);	//FTESurf Patch 1267: every shader, as the command always meant
}

void Renderer_Init(void)
{
	currentrendererstate.renderer = NULL;
	qrenderer = QR_NONE;

	//nettest Patch 120d: set up the renderer-INDEPENDENT image state here, because Image_Init only
	//ever runs from R_ApplyRenderer's graphics branch and a dedicated client never takes it -- yet
	//the model and wad loaders still run.  Host_Init calls Renderer_Init in both modes.
	Image_InitCore();

	r_blockvidrestart = true;
	Cmd_AddCommand("setrenderer", R_SetRenderer_f);
	Cmd_AddCommand("vid_restart", R_RestartRenderer_f);
	Cmd_AddCommand("vid_reload", R_ReloadRenderer_f);
	Cmd_AddCommand("flushshaders", R_FlushShaders_f);	//nettest: real shader-cache flush (fixes connect-water + spray refresh; see R_FlushShaders_f above)
#if defined(HALFLIFEMODELS) && !defined(SERVERONLY)
	{	//nettest: on-demand studio-skin dump.  Must be a command, not the r_texdiag cvar:
		//image uploads are async, so at model-load time `bound` is still 0x0 and the one
		//number worth reading does not exist yet.  See R_TexDiagNow_f in gl_hlmdl.c.
		extern void R_TexDiagNow_f(void);
		Cmd_AddCommand("r_texdiag_now", R_TexDiagNow_f);
	}
#endif
	{	//nettest: live lightstyle values.  A GoldSrc face lit only by a switchable
		//style (32+) is EXACTLY black when that style was never announced, because
		//Surf_BuildLightMap skips a zero-scale style outright (r_surf.c:1571) - and
		//"never announced" is invisible from the map, the texture and the shader
		//alike.  See R_LightStyles_f in gl_rlight.c.
		extern void R_LightStyles_f(void);
		Cmd_AddCommand("r_lightstyles", R_LightStyles_f);
	}
	Cmd_AddCommand("vid_toggle", R_ToggleFullscreen_f);
	//FTESurf Patch 211: a findable name for it.  cfg/default.cfg has carried
	//`bind f11 fullscreen` since build 21 and `fullscreen` is not a command in this
	//engine -- the only hit anywhere in the tree is sys_plugfte.c's browser-plugin
	//parameter table, which maps the WORD "fullscreen" onto the vid_fullscreen
	//cvar and has nothing to do with the console.  So F11 has been a silent no-op.
	//FTESurf Patch 268: no longer the same function as vid_toggle.  This one is
	//windowed <-> BORDERLESS specifically -- see R_SetFullscreenMode.
	Cmd_AddCommandD("fullscreen_toggle", R_ToggleBorderless_f, "Switches between windowed and borderless fullscreen immediately, without needing a vid_restart. Unlike vid_toggle this never enters an exclusive video mode, so it will not mode-switch your display.");

#ifdef RTLIGHTS
	R_EditLights_RegisterCommands();
#endif

	Cmd_AddCommand("r_dumpshaders", Shader_WriteOutGenerics_f);
	Cmd_AddCommand("r_remapshader", Shader_RemapShader_f);
	Cmd_AddCommand("r_showshader", Shader_ShowShader_f);
	Cmd_AddCommandD("r_shaderlist", Shader_ShaderList_f, "Prints out a list of the currently-loaded shaders.");
	{
		extern void Shader_ProgramList_f(void);
		Cmd_AddCommandD("r_programlist", Shader_ProgramList_f, "Lists shader programs this renderer could not load (\"all\": every program), with a count.");
	}
	{	//nettest: the RESOLVED passes (texgen/tcgen) of a shader, for diffing a masked
		//'{' bsp shader against the ordinary wall beside it.  See Shader_ShaderPasses_f.
		extern void Shader_ShaderPasses_f(void);
		Cmd_AddCommandD("r_shaderpasses", Shader_ShaderPasses_f, "Prints the resolved passes of matching shaders.");
	}
	{	//nettest: every independent off-switch for translucent GoldSrc water, in one
		//readout.  See the long note above R_WaterInfo_f in r_surf.c.
		extern void R_WaterInfo_f(void);
		Cmd_AddCommandD("r_waterinfo", R_WaterInfo_f, "Reports why transparent water is or is not working: effective alpha, the server's watervis permission, the temporal scene cache, whether the PVS extension is running, and how much of the map's water is worldspawn versus brush-entity.");
	}

#ifdef _DEBUG
	Cmd_AddCommand("r_showbatches", R_ShowBatches_f);
#endif

#ifdef SWQUAKE
	{
	extern cvar_t sw_interlace;
	extern cvar_t sw_vthread;
	extern cvar_t sw_fthreads;
	Cvar_Register(&sw_interlace, "Software Rendering Options");
	Cvar_Register(&sw_vthread, "Software Rendering Options");
	Cvar_Register(&sw_fthreads, "Software Rendering Options");
	}
#endif

	Cvar_Register (&gl_conback, GRAPHICALNICETIES);
	Cvar_Register (&r_builtinpalette, GRAPHICALNICETIES);	//nettest

	Cvar_Register (&r_novis, GLRENDEREROPTIONS);
	Cvar_Register (&r_voidvis, GLRENDEREROPTIONS);
	Cvar_Register (&r_voidscene, GLRENDEREROPTIONS);
	Cvar_Register (&r_voidfog, GLRENDEREROPTIONS);	//FTESurf Patch 329
	Cvar_Register (&r_voidvis_margin, GLRENDEREROPTIONS);	//FTESurf Patch 1627
	Cvar_Register (&r_blendsort, GLRENDEREROPTIONS);
	Cvar_Register (&r_blendcache, GLRENDEREROPTIONS);	//FTESurf Patch 1409
	Cvar_Register (&r_blendsort_boxes, GLRENDEREROPTIONS);	//FTESurf Patch 1457
	Cvar_Register (&r_blendsort_lazy, GLRENDEREROPTIONS);	//FTESurf Patch 1463
	Cvar_Register (&r_blendsort_clipcull, GLRENDEREROPTIONS);	//FTESurf Patch 1465
	Cvar_Register (&r_blendsort_cert, GLRENDEREROPTIONS);	//FTESurf Patch 1465
	Cvar_Register (&r_blendsort_retry, GLRENDEREROPTIONS);	//FTESurf Patch 1490
#ifdef GLQUAKE
	Cmd_AddCommandD("r_blendtrace", GLBE_BlendTrace_f, "Prints anonymous view/command/plane diagnostics for the next main-view r_blendsort 2 pass. One-shot; does not change rendering.");
#endif
	Cvar_Register (&r_reflectcube, GLRENDEREROPTIONS);
	Cvar_Register (&r_envcubemap, GLRENDEREROPTIONS);			//FTESurf Patch 268 B
	Cvar_Register (&r_reflectcube_nosky, GLRENDEREROPTIONS);	//FTESurf Patch 268 B
	Cvar_Register (&r_cubelight, GLRENDEREROPTIONS);			//FTESurf Patch 268 C

	//but register ALL vid_ commands.
	Cvar_Register (&gl_driver, VIDCOMMANDGROUP);
	Cvar_Register (&vid_devicename, VIDCOMMANDGROUP);
	Cvar_Register (&vid_vsync, VIDCOMMANDGROUP);
	Cvar_Register (&vid_wndalpha, VIDCOMMANDGROUP);
#if defined(_WIN32) && defined(MULTITHREAD)
	Cvar_Register (&vid_winthread, VIDCOMMANDGROUP);
#endif
	Cvar_Register (&in_windowed_mouse, VIDCOMMANDGROUP);
	Cvar_Register (&vid_renderer, VIDCOMMANDGROUP);

	R_UpdateRendererOpts();

	Cvar_Register (&vid_renderer_opts, VIDCOMMANDGROUP);

	Cvar_Register (&vid_fullscreen, VIDCOMMANDGROUP);
	Cvar_Register (&vid_fullscreen_order, VIDCOMMANDGROUP);	//FTESurf Patch 268
	Cvar_Register (&vid_winmaximize, VIDCOMMANDGROUP);		//FTESurf Patch 268
	Cvar_Register (&vid_minonfocusloss, VIDCOMMANDGROUP);	//FTESurf Patch 268
	Cvar_Register (&vid_borderless_capture, VIDCOMMANDGROUP);	//FTESurf Patch 766
	Cvar_Register (&vid_exclusive_desktopres, VIDCOMMANDGROUP);	//FTESurf Patch 268
	Cvar_Register (&vid_bpp, VIDCOMMANDGROUP);
	Cvar_Register (&vid_depthbits, VIDCOMMANDGROUP);

	Cvar_Register (&vid_baseheight, VIDCOMMANDGROUP);
	Cvar_Register (&vid_conwidth, VIDCOMMANDGROUP);
	Cvar_Register (&vid_conheight, VIDCOMMANDGROUP);
	Cvar_Register (&vid_conautoscale, VIDCOMMANDGROUP);
	Cvar_Register (&vid_minsize, VIDCOMMANDGROUP);

	Cvar_Register (&vid_triplebuffer, VIDCOMMANDGROUP);
	Cvar_Register (&vid_width, VIDCOMMANDGROUP);
	Cvar_Register (&vid_height, VIDCOMMANDGROUP);
	Cvar_Register (&vid_refreshrate, VIDCOMMANDGROUP);
	Cvar_Register (&vid_multisample, GLRENDEREROPTIONS);
	Cvar_Register (&vid_srgb, GLRENDEREROPTIONS);
	Cvar_Register (&vid_dpi_x, GLRENDEREROPTIONS);
	Cvar_Register (&vid_dpi_y, GLRENDEREROPTIONS);

	Cvar_Register (&vid_desktopsettings, VIDCOMMANDGROUP);
	Cvar_Register (&vid_preservegamma, GLRENDEREROPTIONS);
	Cvar_Register (&vid_hardwaregamma, GLRENDEREROPTIONS);
	Cvar_Register (&vid_desktopgamma, GLRENDEREROPTIONS);


	Cvar_Register (&r_norefresh, GLRENDEREROPTIONS);
	Cvar_Register (&r_mirroralpha, GLRENDEREROPTIONS);
	Cvar_Register (&r_softwarebanding_cvar, GRAPHICALNICETIES);

	Cvar_Register(&r_keepimages, GRAPHICALNICETIES);
	Cvar_Register(&r_ignoremapprefixes, GRAPHICALNICETIES);
	Cvar_ForceCallback(&r_keepimages);
	Cvar_ForceCallback(&r_ignoremapprefixes);
#ifdef IMAGEFMT_TGA
	Cvar_Register(&r_dodgytgafiles, "Hacky bug workarounds");
#endif
#ifdef IMAGEFMT_PCX
	Cvar_Register(&r_dodgypcxfiles, "Hacky bug workarounds");
#endif
	Cvar_Register(&r_dodgymiptex, "Hacky bug workarounds");
	r_imageextensions.enginevalue = r_defaultimageextensions;
	Cvar_Register(&r_imageextensions, GRAPHICALNICETIES);
	r_imageextensions.callback(&r_imageextensions, NULL);
	Cvar_Register(&r_image_downloadsizelimit, GRAPHICALNICETIES);
	Cvar_Register(&r_loadlits, GRAPHICALNICETIES);
	Cvar_Register(&r_lightstylesmooth, GRAPHICALNICETIES);
	Cvar_Register(&r_lightstylesmooth_limit, GRAPHICALNICETIES);
	Cvar_Register(&r_lightstylespeed, GRAPHICALNICETIES);
	Cvar_Register(&r_lightstylescale, GRAPHICALNICETIES);
	Cvar_Register(&r_lightmap_scale, GRAPHICALNICETIES);
	Cvar_Register(&r_lightmap_format, GRAPHICALNICETIES);

	Cvar_Register(&r_hdr_framebuffer, GRAPHICALNICETIES);
	Cvar_Register(&r_linearblend, GRAPHICALNICETIES);
	Cvar_Register(&r_hdr_irisadaptation, GRAPHICALNICETIES);
	Cvar_Register(&r_exposure, GRAPHICALNICETIES);	//FTESurf Patch 1732
	Cvar_Register(&r_autoexposure, GRAPHICALNICETIES);	//FTESurf Patch 1764
	Cvar_Register(&r_autoexposure_min, GRAPHICALNICETIES);
	Cvar_Register(&r_autoexposure_max, GRAPHICALNICETIES);
	Cvar_Register(&r_autoexposure_rate, GRAPHICALNICETIES);
	Cvar_Register(&r_autoexposure_target, GRAPHICALNICETIES);
	Cvar_Register(&r_autoexposure_bright, GRAPHICALNICETIES);
	Cvar_Register(&r_autoexposure_minavg, GRAPHICALNICETIES);
	Cvar_Register(&r_autoexposure_hdrsat, GRAPHICALNICETIES);	//FTESurf Patch 1775
	Cvar_Register(&r_autoexposure_prebloom, GRAPHICALNICETIES);
	Cvar_Register(&r_autoexposure_trace, GRAPHICALNICETIES);
	Cvar_Register(&r_fog_exposure, GRAPHICALNICETIES);
	Cvar_Register(&r_fog_radial, GRAPHICALNICETIES);
	Cvar_Register(&r_fog_source, GRAPHICALNICETIES);	//FTESurf Patch 2173/2181
	Cvar_Register(&r_strata_inpass, "Realtime Lighting");	//FTESurf Patch 2171/2184
	Cvar_Register(&r_source_falloff, "Realtime Lighting");	//FTESurf Patch 2189/2201
	Cvar_Register(&r_source_specularonly, "Realtime Lighting");	//FTESurf Patch 2171/2184
	Cvar_Register(&r_autoexposure_current, GRAPHICALNICETIES);
	Cvar_Register(&r_autoexposure_sky, GRAPHICALNICETIES);
	Cvar_Register(&r_dither, GRAPHICALNICETIES);	//FTESurf Patch 1785
	Cvar_Register(&r_hdr_irisadaptation_multiplier, GRAPHICALNICETIES);
	Cvar_Register(&r_hdr_irisadaptation_minvalue, GRAPHICALNICETIES);
	Cvar_Register(&r_hdr_irisadaptation_maxvalue, GRAPHICALNICETIES);
	Cvar_Register(&r_hdr_irisadaptation_fade_down, GRAPHICALNICETIES);
	Cvar_Register(&r_hdr_irisadaptation_fade_up, GRAPHICALNICETIES);

	Cvar_Register(&r_stains, GRAPHICALNICETIES);
	Cvar_Register(&r_stainfadetime, GRAPHICALNICETIES);
	Cvar_Register(&r_stainfadeammount, GRAPHICALNICETIES);
	Cvar_Register(&r_lightprepass_cvar, GLRENDEREROPTIONS);
	Cvar_Register (&r_coronas, GRAPHICALNICETIES);
	Cvar_Register (&r_coronas_intensity, GRAPHICALNICETIES);
	Cvar_Register (&r_coronas_occlusion, GRAPHICALNICETIES);
	Cvar_Register (&r_coronas_mindist, GRAPHICALNICETIES);
	Cvar_Register (&r_coronas_fadedist, GRAPHICALNICETIES);
	Cvar_Register (&r_flashblend, GRAPHICALNICETIES);
	Cvar_Register (&r_flashblendscale, GRAPHICALNICETIES);
	Cvar_Register (&r_glsl_pbr, GRAPHICALNICETIES);
	Cvar_Register (&gl_specular, GRAPHICALNICETIES);
	Cvar_Register (&gl_specular_power, GRAPHICALNICETIES);
	Cvar_Register (&gl_specular_fallback, GRAPHICALNICETIES);
	Cvar_Register (&gl_specular_fallbackexp, GRAPHICALNICETIES);

	Sh_RegisterCvars();

	Cvar_Register (&r_fastturbcolour, GRAPHICALNICETIES);
	Cvar_Register (&r_waterstyle, GRAPHICALNICETIES);
	Cvar_Register (&vk_source_effects_active, GRAPHICALNICETIES);
	Cvar_Register (&r_source_fullfx_active, GRAPHICALNICETIES);	//FTESurf Patch 2284
	Cvar_Register (&vk_source_effects, GRAPHICALNICETIES);
	Cvar_Register (&hl2_water_shaderpolicy, GRAPHICALNICETIES);
	Cvar_Register (&hl2_dither_alpha_shaderpolicy, GRAPHICALNICETIES);
	Cvar_Register (&hl2_dither_force_shaderpolicy, GRAPHICALNICETIES);
	Cvar_Register (&hl2_refract_shaderpolicy, "Map Cvar Options");
	Cvar_Register (&hl2_translucent_shaderpolicy, "Map Cvar Options");
	Cvar_Register (&hl2_animated_shaderpolicy, "Map Cvar Options");
	Cvar_Register (&hl2_envmap_shaderpolicy, "Map Cvar Options");
	Cvar_Register (&hl2_bumpmap_shaderpolicy, "Map Cvar Options");
	Cvar_Register (&r_lavastyle, GRAPHICALNICETIES);
	Cvar_Register (&r_slimestyle, GRAPHICALNICETIES);
	Cvar_Register (&r_telestyle, GRAPHICALNICETIES);
	Cvar_Register (&r_wireframe, GRAPHICALNICETIES);
	Cvar_Register (&r_wireframe_smooth, GRAPHICALNICETIES);
	Cvar_Register (&r_wireframe_brushes, GRAPHICALNICETIES);
	Cvar_Register (&r_wireframe_displacements, GRAPHICALNICETIES);
	Cvar_Register (&r_wireframe_models, GRAPHICALNICETIES);
	Cvar_Register (&r_wireframe_vmodels, GRAPHICALNICETIES);
	Cvar_Register (&r_wireframe_colour_brushes, GRAPHICALNICETIES);
	Cvar_Register (&r_wireframe_colour_displacements, GRAPHICALNICETIES);
	Cvar_Register (&r_wireframe_colour_models, GRAPHICALNICETIES);
	Cvar_Register (&r_wireframe_colour_vmodels, GRAPHICALNICETIES);
	Cvar_Register (&r_wireframe_colour_other, GRAPHICALNICETIES);
	Cvar_Register (&r_wireframe_width, GRAPHICALNICETIES);
	Cvar_Register (&r_outline, GRAPHICALNICETIES);
	Cvar_Register (&r_outline_width, GRAPHICALNICETIES);
	Cvar_Register (&gl_line_width, GRAPHICALNICETIES);
	Cvar_Register (&gl_2dline_width, GRAPHICALNICETIES);
	Cvar_Register (&r_refract_fbo, GRAPHICALNICETIES);
	Cvar_Register (&r_nestedents, GRAPHICALNICETIES);	//FTESurf Patch 850
	Cvar_Register (&r_skyroomneed, GRAPHICALNICETIES);
	Cvar_Register (&r_waterskyroom, GRAPHICALNICETIES);	//FTESurf Patch 868
	Cvar_Register (&r_waterskyroomcapture, GRAPHICALNICETIES);	//FTESurf Patch 1018
	Cvar_Register (&r_watertargetsize, GRAPHICALNICETIES);
	Cvar_Register (&r_waterforcereflectentities, GRAPHICALNICETIES);
	Cvar_Register (&r_capturehalfrate, GRAPHICALNICETIES);	//FTESurf Patch 1245
	Cvar_Register (&r_capturerate, GRAPHICALNICETIES);	//FTESurf Patch 1281
	Cvar_Register (&r_capturestagger, GRAPHICALNICETIES);	//FTESurf Patch 1474
	Cvar_Register (&r_captureparallax, GRAPHICALNICETIES);	//FTESurf Patch 1475
	Cvar_Register (&r_reflectmultisample, GRAPHICALNICETIES);	//FTESurf Patch 1276
	Cvar_Register (&r_capturewarm, GRAPHICALNICETIES);	//FTESurf Patch 1575
	Cvar_Register (&r_alphacoverage, GRAPHICALNICETIES);	//FTESurf Patch 1262
	Cvar_Register (&r_capturelog, GRAPHICALNICETIES);	//FTESurf Patch 879
	Cvar_Register (&r_waterviews, GRAPHICALNICETIES);
	Cvar_Register (&r_waterwalls, GRAPHICALNICETIES);	//FTESurf Patch 1386
	Cvar_Register (&r_cheapwaterstart, GRAPHICALNICETIES);	//FTESurf Patch 1729
	Cvar_Register (&r_cheapwaterend, GRAPHICALNICETIES);
	Cvar_Register (&r_nearestsort, GRAPHICALNICETIES);
	Cmd_AddCommandD("r_viewstats", R_ViewStats_f, "FTESurf Patch 850: per top-level view since the last call -- views by depth, 3D skies drawn and skipped, entities a nested view passed over, 3D skies from the sky camera, screen copies and their megapixels.");
	{
		extern void R_VoidSceneInfo_f(void);
		extern void R_MapReadyInfo_f(void);
		Cmd_AddCommandD("r_mapready_info", R_MapReadyInfo_f, "Bounded activation closure and late GLSL compile diagnostics. Not universal residency or timer admission.");
		Cmd_AddCommandD("r_voidscene_info", R_VoidSceneInfo_f, "P1345: untimed current-view gate, exact camera and world mesh-shape counts; developer 1 enables the last primary offered-model census, before culling. Not a frame-time sampler.");
	}
	Cvar_Register (&r_refractreflect_scale, GRAPHICALNICETIES);
	Cvar_Register (&r_postprocshader, GRAPHICALNICETIES);
	Cvar_Register (&r_scenedepth, GRAPHICALNICETIES);	//FTESurf Patch 1230
	Cvar_Register (&r_scenedepth_drawn, GRAPHICALNICETIES);
	Cvar_Register (&r_colourcorrection, GRAPHICALNICETIES);	//FTESurf Patch 288
	Cvar_Register (&r_postprocess, GRAPHICALNICETIES);	//FTESurf Patch 1459
	LateWarp_Init();	//FTESurf Patch 1914: r_latewarp
	Cvar_Register (&r_underwateroverlay, GRAPHICALNICETIES);	//FTESurf Patch 1013
	Cvar_Register (&r_fxaa, GRAPHICALNICETIES);
	Cvar_Register (&r_taa, GRAPHICALNICETIES);	//FTESurf Patch 2183
	Cvar_Register (&r_taa_blend, GRAPHICALNICETIES);
	Cvar_Register (&r_taa_sharpen, GRAPHICALNICETIES);
	Cvar_Register (&r_taa_clip, GRAPHICALNICETIES);
	Cvar_Register (&r_taa_jitter, GRAPHICALNICETIES);
	Cvar_Register (&r_taa_reset, GRAPHICALNICETIES);
	Cvar_Register (&r_taa_motion, GRAPHICALNICETIES);
#ifdef GLQUAKE
	{
		void R_TAA_Init(void);	//gl_rmain.c, FTESurf Patch 2278: r_taa_stats
		R_TAA_Init();
	}
#endif
	Cvar_Register (&r_speedblur, GRAPHICALNICETIES);	//FTESurf Patch 2276
	Cvar_Register (&r_speedblur_shutter, GRAPHICALNICETIES);
	Cvar_Register (&r_speedblur_minspeed, GRAPHICALNICETIES);
	Cvar_Register (&r_speedblur_fullspeed, GRAPHICALNICETIES);
	Cvar_Register (&r_speedblur_max, GRAPHICALNICETIES);
	Cvar_Register (&r_speedblur_samples, GRAPHICALNICETIES);
	Cvar_Register (&r_speedblur_debug, GRAPHICALNICETIES);
	Cvar_Register (&r_graphics, GRAPHICALNICETIES);
	Cvar_Register (&r_renderscale, GRAPHICALNICETIES);
	Cvar_Register (&r_stereo_separation, GRAPHICALNICETIES);
	Cvar_Register (&r_stereo_convergence, GRAPHICALNICETIES);
	Cvar_Register (&r_stereo_method, GRAPHICALNICETIES);

	Cvar_Register (&r_shadow_bumpscale_basetexture, GRAPHICALNICETIES);
	Cvar_Register (&r_shadow_bumpscale_bumpmap, GRAPHICALNICETIES);
	Cvar_Register (&r_shadow_heightscale_basetexture, GRAPHICALNICETIES);
	Cvar_Register (&r_shadow_heightscale_bumpmap, GRAPHICALNICETIES);

	Cvar_Register (&r_glsl_offsetmapping, GRAPHICALNICETIES);
	Cvar_Register (&r_glsl_offsetmapping_scale, GRAPHICALNICETIES);
	Cvar_Register (&r_glsl_offsetmapping_reliefmapping, GRAPHICALNICETIES);
	Cvar_Register (&r_glsl_turbscale_reflect, GRAPHICALNICETIES);
	Cvar_Register (&r_glsl_turbscale_refract, GRAPHICALNICETIES);
	Cvar_Register (&r_glsl_emissive, GRAPHICALNICETIES);

	Cvar_Register(&scr_viewsize, SCREENOPTIONS);
	Cvar_Register(&scr_fov, SCREENOPTIONS);
	Cvar_Register(&scr_fov_viewmodel, SCREENOPTIONS);
	Cvar_Register(&scr_fov_mode, SCREENOPTIONS);

	Cvar_Register (&scr_sshot_type, SCREENOPTIONS);
	Cvar_Register (&scr_sshot_compression, SCREENOPTIONS);
	Cvar_Register (&scr_sshot_prefix, SCREENOPTIONS);
	Cvar_Register (&scr_sshot_mapname, SCREENOPTIONS);	//FTESurf Patch 211

	Cvar_Register(&cl_cursor,	SCREENOPTIONS);
	Cvar_Register(&cl_cursorscale,	SCREENOPTIONS);
	Cvar_Register(&cl_cursorbiasx,	SCREENOPTIONS);
	Cvar_Register(&cl_cursorbiasy,	SCREENOPTIONS);


//screen
	Cvar_Register (&con_textfont, GRAPHICALNICETIES);
	Cvar_Register (&gl_font, GRAPHICALNICETIES);
	Cvar_Register (&scr_conspeed, SCREENOPTIONS);
	Cvar_Register (&scr_conalpha, SCREENOPTIONS);
	Cvar_Register (&scr_showturtle, SCREENOPTIONS);
	Cvar_Register (&scr_turtlefps, SCREENOPTIONS);
	Cvar_Register (&scr_showpause, SCREENOPTIONS);
	Cvar_Register (&scr_centertime, SCREENOPTIONS);
	Cvar_Register (&scr_logcenterprint, SCREENOPTIONS);
	Cvar_Register (&scr_printspeed, SCREENOPTIONS);
	Cvar_Register (&scr_allowsnap, SCREENOPTIONS);
	Cvar_Register (&scr_consize, SCREENOPTIONS);
	Cvar_Register (&scr_centersbar, SCREENOPTIONS);
	Cvar_Register (&r_xflip, GLRENDEREROPTIONS);

	Cvar_Register(&r_bloodstains, GRAPHICALNICETIES);

	Cvar_Register(&r_fullbrightSkins, GRAPHICALNICETIES);

	Cvar_Register (&mod_md3flags, GRAPHICALNICETIES);


//renderer
	Cvar_Register (&r_ignoreentpvs, "Hacky bug workarounds");
	Cvar_Register (&r_entpvs_source, GRAPHICALNICETIES);	//FTESurf Patch 1698
	Cvar_Register (&r_entpvs_active, GRAPHICALNICETIES);
	Cvar_Register (&r_entpvs_exact, GRAPHICALNICETIES);
	Cvar_Register (&r_entpvs_splitcache, GRAPHICALNICETIES);
	Cvar_Register (&r_watercandcache, GRAPHICALNICETIES);
	Cvar_Register (&r_fullbright, SCREENOPTIONS);
	Cvar_Register (&r_drawentities, GRAPHICALNICETIES);
	Cvar_Register (&r_drawviewmodel, GRAPHICALNICETIES);
	Cvar_Register (&r_drawviewmodelinvis, GRAPHICALNICETIES);
	Cvar_Register (&r_waterwarp, GRAPHICALNICETIES);
	Cvar_Register (&r_speeds, SCREENOPTIONS);
	Cvar_Register (&r_netgraph, SCREENOPTIONS);
	Cvar_Register (&net_graph, SCREENOPTIONS);	//FTESurf Patch 1901
	Cvar_Register (&net_graphpos, SCREENOPTIONS);
	Cvar_Register (&r_pipelinehud, SCREENOPTIONS);	//FTESurf Patch 2197
	Cvar_Register (&net_graphheight, SCREENOPTIONS);

	Cvar_Register (&r_temporalscenecache, GRAPHICALNICETIES);
	{ extern cvar_t r_chainlist; Cvar_Register (&r_chainlist, GRAPHICALNICETIES); }	//FTESurf Patch 1911
	{ extern void Surf_ChainRegister(void); Surf_ChainRegister(); }	//FTESurf Patch 2146
	Cvar_Register (&r_dynamic, GRAPHICALNICETIES);
	Cvar_Register (&r_lightmap_saturation, GRAPHICALNICETIES);

	Cvar_Register (&r_nolerp, GRAPHICALNICETIES);
	Cvar_Register (&r_nolightdir, GRAPHICALNICETIES);

	Cvar_Register (&r_fastturb, GRAPHICALNICETIES);
	Cvar_Register (&r_wateralpha, GRAPHICALNICETIES);
	Cvar_Register (&r_waterripple, GRAPHICALNICETIES);
	Cvar_Register (&r_waterripple_tess, GRAPHICALNICETIES);
	Cvar_Register (&r_waterripple_speed, GRAPHICALNICETIES);
	Cvar_Register (&r_waterripple_react, GRAPHICALNICETIES);
	Cvar_Register (&r_lavaalpha, GRAPHICALNICETIES);
	Cvar_Register (&r_slimealpha, GRAPHICALNICETIES);
	Cvar_Register (&r_telealpha, GRAPHICALNICETIES);
	Cvar_Register (&r_wateralpha_extendpvs, GRAPHICALNICETIES);
	Cvar_Register (&r_hlwater_hidesides, GRAPHICALNICETIES);
	Cvar_Register (&r_hlwater_entalpha, GRAPHICALNICETIES);
	Cvar_Register (&gl_shadeq1_name, GLRENDEREROPTIONS);
	Cvar_Register (&r_hidetextures, GLRENDEREROPTIONS);	//nettest: BSP texture names to draw as nothing
	Cvar_Register (&r_goldsrc_worldmask, GLRENDEREROPTIONS);	//nettest: '{' textures are opaque on GoldSrc world faces
	Cvar_Register (&r_texdiag, GLRENDEREROPTIONS);	//nettest: per-texture load diagnostic
	Cvar_Register (&r_hldetail, GLRENDEREROPTIONS);	//FTESurf Patch 2231

	Cvar_Register (&gl_mindist, GLRENDEREROPTIONS);
	Cvar_Register (&gl_load24bit, GRAPHICALNICETIES);
	Cvar_Register (&gl_blendsprites, GLRENDEREROPTIONS);

	Cvar_Register (&r_clear, GLRENDEREROPTIONS);
	Cvar_Register (&r_clearcolour, GLRENDEREROPTIONS);
	Cvar_Register (&gl_max_size, GLRENDEREROPTIONS);
	Cvar_Register (&gl_maxdist, GLRENDEREROPTIONS);
	Cvar_Register (&gl_texturemode, GLRENDEREROPTIONS);
	Cvar_Register (&gl_texturemode2d, GLRENDEREROPTIONS);
	Cvar_Register (&r_font_linear, GLRENDEREROPTIONS);
	Cvar_Register (&r_font_gamma, GLRENDEREROPTIONS);	//FTESurf Patch 1236
	Cvar_Register (&r_font_kerning, GLRENDEREROPTIONS);	//FTESurf Patch 1236
	Cmd_AddCommandD("r_font_kerndump", Font_KernDump_f, "Lists each loaded face's baked kerning pairs (codepoint, codepoint, font units), optionally only faces whose name contains the argument.");	//FTESurf Patch 1236
	Cvar_Register (&r_font_postprocess_outline, GLRENDEREROPTIONS);
	Cvar_Register (&r_font_postprocess_mono, GLRENDEREROPTIONS);
#if defined(HAVE_LEGACY) && defined(AVAIL_FREETYPE)
	Cvar_Register (&dpcompat_smallerfonts, GLRENDEREROPTIONS);
#endif
	Cvar_Register (&gl_mipcap, GLRENDEREROPTIONS);
	Cvar_Register (&gl_texture_lodbias, GLRENDEREROPTIONS);
	Cvar_Register (&gl_texture_anisotropic_filtering, GLRENDEREROPTIONS);
	Cvar_Register (&r_deluxemapping_cvar, GRAPHICALNICETIES);
	Cvar_Register (&r_lightmap_bicubic, GRAPHICALNICETIES);	//FTESurf Patch 1275
	Cvar_Register (&r_lightmap_bicubic_world, GRAPHICALNICETIES);
	Cvar_Register (&r_snowcover, GRAPHICALNICETIES);	//FTESurf Patch 2287
	Cvar_Register (&r_snowcover_slope, GRAPHICALNICETIES);
	Cvar_Register (&r_max_gpu_bones, GRAPHICALNICETIES);
	Cvar_Register (&r_drawflat, GRAPHICALNICETIES);
	Cvar_Register (&r_lightmap, GRAPHICALNICETIES);
	Cvar_Register (&r_menutint, GRAPHICALNICETIES);

	Cvar_Register (&r_fb_bmodels, GRAPHICALNICETIES);
	Cvar_Register (&r_fb_models, GRAPHICALNICETIES);
	Cvar_Register (&gl_overbright_models, GRAPHICALNICETIES);
	Cvar_Register (&r_viewmodel_maxlight, GRAPHICALNICETIES);
	Cvar_Register (&r_viewmodel_lightrate, GRAPHICALNICETIES);	//FTESurf Patch 1280
	Cvar_Register (&r_modellight_moverate, GRAPHICALNICETIES);	//FTESurf Patch 1398
	Cvar_Register (&r_srclight, GRAPHICALNICETIES);	//FTESurf Patch 1919
	Cvar_Register (&r_modellight_fallback, GRAPHICALNICETIES);
	Cvar_Register (&r_modellight_bilinear, GRAPHICALNICETIES);
	Cvar_Register (&r_modellight_cache, GRAPHICALNICETIES);
	Cvar_Register (&r_modellight_worlddir, GRAPHICALNICETIES);
	Cvar_Register (&r_propvertexlight, GRAPHICALNICETIES);
	Cvar_Register (&r_propvertexlight_contrast, GRAPHICALNICETIES);
	Cvar_Register (&r_propvertexlight_min, GRAPHICALNICETIES);
	Cvar_Register (&r_propvertexlight_max, GRAPHICALNICETIES);
	Cvar_Register (&r_propvertexlight_minlight, GRAPHICALNICETIES);
	Cvar_Register (&r_prop_minlight, GRAPHICALNICETIES);
	Cvar_Register (&r_showhitboxes, GRAPHICALNICETIES);
//	Cvar_Register (&r_fullbrights, GRAPHICALNICETIES);	//dpcompat: 1 if r_fb_bmodels&&r_fb_models
//	Cvar_Register (&r_skin_overlays, GRAPHICALNICETIES);
	Cvar_Register (&r_globalskin_first, GRAPHICALNICETIES);
	Cvar_Register (&r_globalskin_count, GRAPHICALNICETIES);
	Cvar_Register (&r_shadows, GRAPHICALNICETIES);
	Cvar_Register (&r_shadows_bmodels, GRAPHICALNICETIES);

	Cvar_Register (&r_replacemodels, GRAPHICALNICETIES);

	Cvar_Register (&r_showbboxes, GLRENDEREROPTIONS);
	Cvar_Register (&r_showhull, GLRENDEREROPTIONS);
	Cvar_Register (&r_showhull_maxdist, GLRENDEREROPTIONS);
	{	//FTESurf Patch 319. Defined in cl_ents.c next to the BIH walk they drive,
		//because the essay explaining why a nodraw clip brush cannot be drawn any
		//other way belongs with the code, not with the registration.
		extern cvar_t r_showbrushes, r_showbrushes_dist, r_showbrushes_mask, r_showbrushes_fill;
		Cvar_Register (&r_showbrushes, GLRENDEREROPTIONS);
		Cvar_Register (&r_showbrushes_dist, GLRENDEREROPTIONS);
		Cvar_Register (&r_showbrushes_mask, GLRENDEREROPTIONS);
		Cvar_Register (&r_showbrushes_fill, GLRENDEREROPTIONS);	//FTESurf Patch 331
	}
	{
		extern void CLQ1_SurfViewInit(void);
		CLQ1_SurfViewInit();	//FTESurf Patch 776: surf_view and its cvars
	}
	Cvar_Register (&r_showfields, GLRENDEREROPTIONS);
	Cvar_Register (&r_showshaders, GLRENDEREROPTIONS);
#ifdef BEF_PUSHDEPTH
	Cvar_Register (&r_polygonoffset_submodel_factor, GLRENDEREROPTIONS);
	Cvar_Register (&r_polygonoffset_submodel_offset, GLRENDEREROPTIONS);
	Cvar_Register (&r_polygonoffset_submodel_maps, GLRENDEREROPTIONS);
#endif
	Cvar_Register (&r_polygonoffset_shadowmap_factor, GLRENDEREROPTIONS);
	Cvar_Register (&r_polygonoffset_shadowmap_offset, GLRENDEREROPTIONS);
	Cvar_Register (&r_polygonoffset_stencil_factor, GLRENDEREROPTIONS);
	Cvar_Register (&r_polygonoffset_stencil_offset, GLRENDEREROPTIONS);

	Cvar_Register (&r_forceprogramify, GLRENDEREROPTIONS);
	Cvar_Register (&r_glsl_precache, GLRENDEREROPTIONS);
	Cvar_Register (&r_glsl_warm, GLRENDEREROPTIONS);
	Cvar_Register (&r_mapready_budget, GLRENDEREROPTIONS);
	Cvar_Register (&r_mapready_predict, GLRENDEREROPTIONS);	//FTESurf Patch 2220
	Cvar_Register (&r_mapready_routeprepare, GLRENDEREROPTIONS);
	Cvar_Register (&r_halfrate, GRAPHICALNICETIES);
#ifdef HAVE_LEGACY
	Cvar_Register (&dpcompat_nopremulpics, GLRENDEREROPTIONS);
#endif
#ifdef VKQUAKE
	VK_RegisterVulkanCvars();
#endif

// misc
	Cvar_Register(&con_ocranaleds, "Console controls");

	Cmd_AddCommandD ("listfonts", R_ListFonts_f, "Displays a list of every installed font.");
	Cmd_AddCommandD ("listskins", R_ListSkins_f, "Displays a list of every installed or downloaded QuakeWorld player skin.");
	Cmd_AddCommandD ("listconfigs", R_ListConfigs_f, "Displays a list of every installed config file.");

	R_Sky_Register();

#if defined(D3DQUAKE)
	GLD3DRenderer_Init();
#endif
#if defined(GLQUAKE)
	GLRenderer_Init();
#endif

#if defined(GLQUAKE) || defined(VKQUAKE)
	R_BloomRegister();
#endif

	P_InitParticleSystem();
	R_InitTextures();


	R_RegisterBuiltinRenderers();
}

qboolean Renderer_Started(void)
{
	return !r_blockvidrestart && !!currentrendererstate.renderer;
}

void Renderer_Start(void)
{
	r_blockvidrestart = false;
	Cvar_ApplyLatches(CVAR_VIDEOLATCH|CVAR_RENDERERLATCH, false);

	//renderer = none && currentrendererstate.bpp == -1 means we've never applied any mode at all
	//if we currently have none, we do actually need to apply it still
	if (qrenderer == QR_NONE && *vid_renderer.string)
	{
		Cmd_ExecuteString("vid_restart\n", RESTRICT_LOCAL);
	}
	if (!currentrendererstate.renderer)
	{	//we still failed. Try again, but use the default renderer.
		Cvar_Set(&vid_renderer, "");
		Cmd_ExecuteString("vid_restart\n", RESTRICT_LOCAL);
	}
	if (!currentrendererstate.renderer)
		Sys_Error("No renderer was set!\n");

	if (qrenderer == QR_NONE)
		Con_Printf("Use the setrenderer command to use a gui\n");
}


void	(*Draw_Init)				(void);
void	(*Draw_Shutdown)			(void);

void	(*R_Init)					(void);
void	(*R_DeInit)					(void);
void	(*R_RenderView)				(void);		// must set r_refdef first

qboolean (*VID_Init)				(rendererstate_t *info, unsigned char *palette);
void	 (*VID_DeInit)				(void);
char	*(*VID_GetRGBInfo)			(int *stride, int *truevidwidth, int *truevidheight, enum uploadfmt *fmt);
void	(*VID_SetWindowCaption)		(const char *msg);

qboolean (*SCR_UpdateScreen)			(void);

r_qrenderer_t qrenderer;
char *q_renderername = "Non-Selected renderer";

static struct
{
	void *module;
	rendererinfo_t *ri;
} rendererinfo[16];

qboolean R_RegisterRenderer(void *module, rendererinfo_t *ri)
{
	size_t i;
	for (i = 0; i < countof(rendererinfo); i++)
	{	//already registered
		if (rendererinfo[i].ri == ri)
			return true;
	}
	for (i = 0; i < countof(rendererinfo); i++)
	{	//register it in the first empty slot
		if (!rendererinfo[i].ri)
		{
			rendererinfo[i].module = module;
			rendererinfo[i].ri = ri;
			R_UpdateRendererOpts();
			return true;
		}
	}
	Sys_Printf("unable to register renderer %s\n", ri->description);
	return false;
}

static plugvrfuncs_t *vrfuncs;
static void *vrmodule;
qboolean R_RegisterVRDriver(void *module, plugvrfuncs_t *vr)
{
	if (!vr)
	{
		if (vrmodule == module)
		{
			vrfuncs = NULL;
			vrmodule = NULL;
		}
		return false;
	}

	if (vrfuncs && vrfuncs!=vr)
	{
		Con_Printf("unable to register renderer %s (%s already registered)\n", vr->description, vrfuncs->description);
		return false;
	}
	vrfuncs = vr;
	vrmodule = module;
	return true;
}



static rendererinfo_t dedicatedrendererinfo = {
	//ALL builds need a 'none' renderer, as 0.
	"No renderer",
	{
		"none",
		"dedicated",
		"terminal",
		"sv"
	},
	QR_NONE,

	NULL,	//Draw_Init;
	NULL,	//Draw_Shutdown;

	NULL,	//IMG_UpdateFiltering
	NULL,	//IMG_LoadTextureMips
	NULL,	//IMG_DestroyTexture

	NULL,	//R_Init;
	NULL,	//R_DeInit;
	NULL,	//R_RenderView;

	NULL, //VID_Init,
	NULL, //VID_DeInit,
	NULL, //VID_SwapBuffers
	NULL, //VID_ApplyGammaRamps,
	NULL,
	NULL,
	NULL,
	NULL,	//set caption
	NULL, //VID_GetRGBInfo,

	NULL,	//SCR_UpdateScreen;

	/*backend*/
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL,

	NULL,

	""
};
static void R_RegisterBuiltinRenderers(void)
{
	#ifdef GLQUAKE
	{
		extern rendererinfo_t openglrendererinfo;
		#ifdef FTE_RPI
		{
			extern rendererinfo_t rpirendererinfo;
			R_RegisterRenderer(NULL, &rpirendererinfo);
		}
		#endif
		R_RegisterRenderer(NULL, &openglrendererinfo);
		#ifdef USE_EGL
		{
			extern rendererinfo_t eglrendererinfo;
			R_RegisterRenderer(NULL, &eglrendererinfo);
		}
		#endif
	}
	#endif


	#ifdef D3D9QUAKE
	{
		extern rendererinfo_t d3d9rendererinfo;
		R_RegisterRenderer(NULL, &d3d9rendererinfo);
	}
	#endif
	#ifdef VKQUAKE
	{
		extern rendererinfo_t vkrendererinfo;
		R_RegisterRenderer(NULL, &vkrendererinfo);
		#if defined(_WIN32) && defined(GLQUAKE) && !defined(FTE_SDL)
		{
			extern rendererinfo_t nvvkrendererinfo;
			R_RegisterRenderer(NULL, &nvvkrendererinfo);
		}
		#endif
	}
	#endif
	#ifdef D3D11QUAKE
	{
		extern rendererinfo_t d3d11rendererinfo;
		R_RegisterRenderer(NULL, &d3d11rendererinfo);
	}
	#endif
	#ifdef SWQUAKE
	{
		extern rendererinfo_t swrendererinfo;
		R_RegisterRenderer(NULL, &swrendererinfo);
	}
	#endif
	#ifdef D3D8QUAKE
	{
		extern rendererinfo_t d3d8rendererinfo;
		R_RegisterRenderer(NULL, &d3d8rendererinfo);
	}
	#endif
	#ifdef WAYLANDQUAKE
		#ifdef GLQUAKE
		{
			extern rendererinfo_t rendererinfo_wayland_gl;
			R_RegisterRenderer(NULL, &rendererinfo_wayland_gl);
		}
		#endif
		#ifdef VKQUAKE
		{
			extern rendererinfo_t rendererinfo_wayland_vk;
			R_RegisterRenderer(NULL, &rendererinfo_wayland_vk);
		}
		#endif
	#endif
	#if defined(GLQUAKE) && defined(USE_FBDEV)
	{
		extern rendererinfo_t fbdevrendererinfo;
		R_RegisterRenderer(NULL, &fbdevrendererinfo);	//direct stuff that doesn't interact well with the system should always be low priority
	}
	#endif
		R_RegisterRenderer(NULL, &dedicatedrendererinfo);
	#ifdef HEADLESSQUAKE
	{
		extern rendererinfo_t headlessrenderer;
		R_RegisterRenderer(NULL, &headlessrenderer);
		#ifdef VKQUAKE
			//R_RegisterRenderer(NULL, &headlessvkrendererinfo);
		#endif
	}
	#endif
	#if defined(GLQUAKE) && defined(USE_EGL)
	{
		extern rendererinfo_t rendererinfo_headless_egl;
		R_RegisterRenderer(NULL, &rendererinfo_headless_egl);
	}
	#endif
}


void R_SetRenderer(rendererinfo_t *ri)
{
	currentrendererstate.renderer = ri;
	if (!ri)
		ri = &dedicatedrendererinfo;

	qrenderer = ri->rtype;
	q_renderername = ri->name[0];
	if (vk_source_effects.string)
		R_VulkanBetaEffectsChanged(&vk_source_effects, NULL);

	Draw_Init				= ri->Draw_Init;
	Draw_Shutdown			= ri->Draw_Shutdown;

	R_Init					= ri->R_Init;
	R_DeInit				= ri->R_DeInit;
	R_RenderView			= ri->R_RenderView;

	VID_Init				= ri->VID_Init;
	VID_DeInit				= ri->VID_DeInit;
	VID_GetRGBInfo			= ri->VID_GetRGBInfo;
	VID_SetWindowCaption	= ri->VID_SetWindowCaption;

	SCR_UpdateScreen		= ri->SCR_UpdateScreen;
}

qbyte default_quakepal[768] =
{
0,0,0,15,15,15,31,31,31,47,47,47,63,63,63,75,75,75,91,91,91,107,107,107,123,123,123,139,139,139,155,155,155,171,171,171,187,187,187,203,203,203,219,219,219,235,235,235,15,11,7,23,15,11,31,23,11,39,27,15,47,35,19,55,43,23,63,47,23,75,55,27,83,59,27,91,67,31,99,75,31,107,83,31,115,87,31,123,95,35,131,103,35,143,111,35,11,11,15,19,19,27,27,27,39,39,39,51,47,47,63,55,55,75,63,63,87,71,71,103,79,79,115,91,91,127,99,99,
139,107,107,151,115,115,163,123,123,175,131,131,187,139,139,203,0,0,0,7,7,0,11,11,0,19,19,0,27,27,0,35,35,0,43,43,7,47,47,7,55,55,7,63,63,7,71,71,7,75,75,11,83,83,11,91,91,11,99,99,11,107,107,15,7,0,0,15,0,0,23,0,0,31,0,0,39,0,0,47,0,0,55,0,0,63,0,0,71,0,0,79,0,0,87,0,0,95,0,0,103,0,0,111,0,0,119,0,0,127,0,0,19,19,0,27,27,0,35,35,0,47,43,0,55,47,0,67,
55,0,75,59,7,87,67,7,95,71,7,107,75,11,119,83,15,131,87,19,139,91,19,151,95,27,163,99,31,175,103,35,35,19,7,47,23,11,59,31,15,75,35,19,87,43,23,99,47,31,115,55,35,127,59,43,143,67,51,159,79,51,175,99,47,191,119,47,207,143,43,223,171,39,239,203,31,255,243,27,11,7,0,27,19,0,43,35,15,55,43,19,71,51,27,83,55,35,99,63,43,111,71,51,127,83,63,139,95,71,155,107,83,167,123,95,183,135,107,195,147,123,211,163,139,227,179,151,
171,139,163,159,127,151,147,115,135,139,103,123,127,91,111,119,83,99,107,75,87,95,63,75,87,55,67,75,47,55,67,39,47,55,31,35,43,23,27,35,19,19,23,11,11,15,7,7,187,115,159,175,107,143,163,95,131,151,87,119,139,79,107,127,75,95,115,67,83,107,59,75,95,51,63,83,43,55,71,35,43,59,31,35,47,23,27,35,19,19,23,11,11,15,7,7,219,195,187,203,179,167,191,163,155,175,151,139,163,135,123,151,123,111,135,111,95,123,99,83,107,87,71,95,75,59,83,63,
51,67,51,39,55,43,31,39,31,23,27,19,15,15,11,7,111,131,123,103,123,111,95,115,103,87,107,95,79,99,87,71,91,79,63,83,71,55,75,63,47,67,55,43,59,47,35,51,39,31,43,31,23,35,23,15,27,19,11,19,11,7,11,7,255,243,27,239,223,23,219,203,19,203,183,15,187,167,15,171,151,11,155,131,7,139,115,7,123,99,7,107,83,0,91,71,0,75,55,0,59,43,0,43,31,0,27,15,0,11,7,0,0,0,255,11,11,239,19,19,223,27,27,207,35,35,191,43,
43,175,47,47,159,47,47,143,47,47,127,47,47,111,47,47,95,43,43,79,35,35,63,27,27,47,19,19,31,11,11,15,43,0,0,59,0,0,75,7,0,95,7,0,111,15,0,127,23,7,147,31,7,163,39,11,183,51,15,195,75,27,207,99,43,219,127,59,227,151,79,231,171,95,239,191,119,247,211,139,167,123,59,183,155,55,199,195,55,231,227,87,127,191,255,171,231,255,215,255,255,103,0,0,139,0,0,179,0,0,215,0,0,255,0,0,255,243,147,255,247,199,255,255,255,159,91,83
};

qboolean R_ApplyRenderer_Load (rendererstate_t *newr);
void D3DSucks(void)
{
	SCR_DeInit();

	if (!R_ApplyRenderer_Load(NULL))//&currentrendererstate))
		Sys_Error("Failed to reload content after mode switch\n");
}

void R_ShutdownRenderer(qboolean devicetoo)
{
#ifdef MENU_NATIVECODE
	if (mn_entry)
		mn_entry->Shutdown(MI_RENDERER);
#endif

	//make sure the worker isn't still loading stuff
	COM_WorkerFullSync();
#ifdef PLUGINS
	Plug_NativeUI_RendererShutdown(); //owners release while shader/image APIs are live
	Plug_Mesh_RendererShutdown();
#endif

	CL_AllowIndependantSendCmd(false);	//FIXME: figure out exactly which parts are going to affect the model loading.

#ifdef QWSKINS
	Skin_FlushAll();
#endif

	P_Shutdown();
	V_WorldFreed(true);	//FTESurf Patch 883: cl.worldmodel dangles from here to the reload
	Mod_Shutdown(false);

	IN_Shutdown();

	Media_VideoRestarting();

	//these functions need to be able to cope with vid_reload, so don't clear them.
	//they also need to be able to cope with being re-execed in the case of failed startup.
	if (R_DeInit)
	{
		TRACE(("dbg: R_ApplyRenderer: R_DeInit\n"));
		R_DeInit();
	}

	if (Draw_Shutdown)
		Draw_Shutdown();

	TRACE(("dbg: R_ApplyRenderer: SCR_DeInit\n"));
	SCR_DeInit();

	if (VID_DeInit && devicetoo)
	{
		if (vid.vr)
			vid.vr->Shutdown();
		vid.vr = NULL;

		TRACE(("dbg: R_ApplyRenderer: VID_DeInit\n"));
		VID_DeInit();
	}

	COM_FlushTempoaryPacks();

	W_Shutdown();
	if (h2playertranslations)
		BZ_Free(h2playertranslations);
	h2playertranslations = NULL;
	if (host_basepal)
		BZ_Free(host_basepal);
	host_basepal = NULL;
	Surf_ClearSceneCache();

	RQ_Shutdown();

	if (devicetoo)
		S_Shutdown(false);
	else
		S_StopAllSounds (true);
}

void R_GenPaletteLookup(void)
{
	extern qbyte default_quakepal[];
	int r,g,b,i;
	unsigned char *pal = host_basepal;
	for (i=0 ; i<256 ; i++)
	{
		r = pal[0];
		g = pal[1];
		b = pal[2];
		pal += 3;

		d_8to24rgbtable[i] = (255<<24) + (r<<0) + (g<<8) + (b<<16);
		d_8to24srgbtable[i] = (255<<24) + (SRGBb(r)<<0) + (SRGBb(g)<<8) + (SRGBb(b)<<16);
		d_8to24bgrtable[i] = (255<<24) + (b<<0) + (g<<8) + (r<<16);
	}
	d_8to24rgbtable[255] &= 0xffffff;	// 255 is transparent
	d_8to24srgbtable[255] &= 0xffffff;	// 255 is transparent
	d_8to24bgrtable[255] &= 0xffffff;	// 255 is transparent

	for (i=0 ; i<256 ; i++)
		d_quaketo24srgbtable[i] = (255<<24) | (SRGBb(default_quakepal[(i)*3+0])<<0) | (SRGBb(default_quakepal[(i)*3+1])<<8) | (SRGBb(default_quakepal[(i)*3+2])<<16);
}
qboolean R_ApplyRenderer (rendererstate_t *newr)
{
	double time;
	if (newr->bpp == -1)
		return false;
	if (!newr->renderer)
		return false;

	COM_WorkerFullSync();

	time = Sys_DoubleTime();

#ifndef NOBUILTINMENUS
//	M_RemoveAllMenus(true);
#endif
	Media_CaptureDemoEnd();
	R_ShutdownRenderer(true);
	Con_DPrintf("video shutdown took %f seconds\n", Sys_DoubleTime() - time);

#ifdef __GLIBC__
	malloc_trim(0);
#endif

	if (qrenderer == QR_NONE)
	{
		if (newr->renderer->rtype == qrenderer && currentrendererstate.renderer)
		{
			R_SetRenderer(newr->renderer);
			return true;	//no point
		}

		Sys_CloseTerminal ();
	}

	time = Sys_DoubleTime();
	R_SetRenderer(newr->renderer);
	Con_DPrintf("video startup took %f seconds\n", Sys_DoubleTime() - time);

	return R_ApplyRenderer_Load(newr);
}
qboolean R_ApplyRenderer_Load (rendererstate_t *newr)
{
	int i, j;
	double start = Sys_DoubleTime();

	COM_WorkerFullSync();

	Cache_Flush();
	COM_FlushFSCache(false, true);	//make sure the fs cache is built if needed. there's lots of loading here.

	TRACE(("dbg: R_ApplyRenderer: old renderer closed\n"));

	pmove.numphysent = 0;
	pmove.physents[0].model = NULL;

	vid.dpi_x = 96;
	vid.dpi_y = 96;

	Cvar_ApplyLatches(CVAR_RENDEREROVERRIDE, true);

#ifndef CLIENTONLY
	sv.world.lastcheckpvs = NULL;
#endif

	if (qrenderer != QR_NONE)	//graphics stuff only when not dedicated
	{
		size_t sz;
		qbyte *data;
#ifndef CLIENTONLY
		isDedicated = false;
#endif
		if (newr)
			if (!r_forceheadless || newr->renderer->rtype != QR_HEADLESS)
			{
				if (newr->fullscreen == 2)
					Con_TPrintf("Setting fullscreen windowed %s%s\n", newr->srgb?"SRGB ":"", newr->renderer->description);
				else if (newr->fullscreen)
				{
					if (newr->rate)
					{
						if (newr->width || newr->height)
							Con_TPrintf("Setting mode %i*%i %ibpp %ihz %s%s\n", newr->width, newr->height, newr->bpp, newr->rate, newr->srgb?"SRGB ":"", newr->renderer->description);
						else
							Con_TPrintf("Setting mode auto %ibpp %ihz %s%s\n", newr->bpp, newr->rate, newr->srgb?"SRGB ":"", newr->renderer->description);
					}
					else
					{
						if (newr->width || newr->height)
							Con_TPrintf("Setting mode %i*%i %ibpp %s%s\n", newr->width, newr->height, newr->bpp, newr->srgb?"SRGB ":"", newr->renderer->description);
						else
							Con_TPrintf("Setting mode auto %ibpp %s%s\n", newr->bpp, newr->srgb?"SRGB ":"", newr->renderer->description);
					}
				}
				else
					Con_TPrintf("Setting windowed mode %i*%i %s%s\n", newr->width, newr->height, newr->srgb?"SRGB ":"", newr->renderer->description);
			}

		vid.fullbright=0;

		if (host_basepal)
			BZ_Free(host_basepal);
		host_basepal = r_builtinpalette.ival ? NULL : (qbyte *)FS_LoadMallocFile ("gfx/palette.lmp", &sz);	//nettest: skip a mounted (e.g. Half-Life) palette so it can't override ours globally -> falls to default_quakepal below
		vid.fullbright = host_basepal?32:0;	//q1-like mods are assumed to have 32 fullbright pixels, even if the colormap is missing.
		if (!host_basepal)
		{
			host_basepal = (qbyte *)FS_LoadMallocFile ("wad/playpal", &sz);
			if (host_basepal && sz > 768)
				sz = 768;
		}
		if (!host_basepal || sz != 768)
		{
#if defined(Q2CLIENT) && defined(IMAGEFMT_PCX)
			qbyte *pcx = COM_LoadTempFile("pics/colormap.pcx", 0, &sz);
#endif
			if (host_basepal)
				Z_Free(host_basepal);
			host_basepal = BZ_Malloc(768);
#if defined(Q2CLIENT) && defined(IMAGEFMT_PCX)
			if (pcx && ReadPCXPalette(pcx, sz, host_basepal))
				goto q2colormap;	//skip the colormap.lmp file as we already read it
			else
#endif
			{
				memcpy(host_basepal, default_quakepal, 768);
			}
		}
		if (!Ruleset_FileLoaded("gfx/palette.lmp", host_basepal, 768))
			memcpy(host_basepal, default_quakepal, 768);

		{
			size_t csize;
			qbyte *colormap = r_builtinpalette.ival ? NULL : (qbyte *)FS_LoadMallocFile ("gfx/colormap.lmp", &csize);	//nettest: see r_builtinpalette (skips a mounted HL/CS colormap that wrongly flips fullbright on)

			if (colormap && csize == VID_GRADES*256+1 && Ruleset_FileLoaded("gfx/colormap.lmp", colormap, csize))
			{
				j = VID_GRADES-1;
				data = colormap + j*256;
				vid.fullbright = 0;
				for (i = 255; i >= 0; i--)
				{
					if (colormap[i] == data[i])
						vid.fullbright++;
					else
						break;
				}
			}
			BZ_Free(colormap);
		}

#ifdef HEXEN2
		if (h2playertranslations)
			BZ_Free(h2playertranslations);
		h2playertranslations = FS_LoadMallocFile ("gfx/player.lmp", NULL);
#endif

		if (vid.fullbright < 2)
			vid.fullbright = 0;	//transparent colour doesn't count.

#if defined(Q2CLIENT) && defined(IMAGEFMT_PCX)
q2colormap:
#endif

TRACE(("dbg: R_ApplyRenderer: Palette loaded\n"));

		if (newr)
		{
			vid.flags = 0;
			vid.gammarampsize = 256;	//make a guess.
			if (!VID_Init(newr, host_basepal))
			{
				return false;
			}
		}
TRACE(("dbg: R_ApplyRenderer: vid applied\n"));

		//update palettes now that we know whether srgb is to be used etc
		R_GenPaletteLookup();

		r_softwarebanding = false;
		r_deluxemapping = false;
		r_lightprepass = false;

		W_LoadWadFile("gfx.wad");
TRACE(("dbg: R_ApplyRenderer: wad loaded\n"));
		Image_Init();
		Draw_Init();
TRACE(("dbg: R_ApplyRenderer: draw inited\n"));
#ifdef MENU_NATIVECODE
		if (mn_entry)
			mn_entry->Init(MI_RENDERER, vid.width, vid.height, vid.rotpixelwidth, vid.rotpixelheight);
#endif
		R_Init();
		RQ_Init();
		R_InitParticleTexture ();
TRACE(("dbg: R_ApplyRenderer: renderer inited\n"));
		SCR_Init();
TRACE(("dbg: R_ApplyRenderer: screen inited\n"));
		Sbar_Flush();

		IN_ReInit();
		Media_VideoRestarted();

		Cvar_ForceCallback(&v_gamma);
	}
	else
	{
#ifdef CLIENTONLY
		Sys_Error("Tried setting dedicated mode\n");
		//we could support this, but there's no real reason to actually do so.

		//fixme: despite the checks in the setrenderer command, we can still get here via a config using vid_renderer.
#else
TRACE(("dbg: R_ApplyRenderer: isDedicated = true\n"));
		isDedicated = true;
		if (cls.state)
		{
			int os = sv.state;
			sv.state = ss_dead;	//prevents server from being killed off too.
			CL_Disconnect("Graphics rendering disabled");
			sv.state = os;
		}
		if (!Sys_InitTerminal())
			return false;
		Con_PrintToSys();
#endif
	}
TRACE(("dbg: R_ApplyRenderer: initing mods\n"));
	Mod_Init(false);

//	host_hunklevel = Hunk_LowMark();

	Cvar_ForceSetValue(&vid_dpi_x, vid.dpi_x);
	Cvar_ForceSetValue(&vid_dpi_y, vid.dpi_y);
#if 0//def HAVE_LEGACY
	{	//if dp's vid_pixelheight cvar exists then lets force it to what we know.
		//that said, some dp mods just end up trying to use a fov of 0('auto') when this is 0, which fixes all our fov woes, so don't break that if its explictly 0 (a bit of a hack, but quite handy).
		//setting this properly seems to fuck over xonotic.
		cvar_t *pixelheight = Cvar_FindVar("vid_pixelheight");
		if (pixelheight && (pixelheight->value || !*pixelheight->string))
		{
			if (vid.dpi_x && vid.dpi_y)
			{
				float ipd_x = 1/vid.dpi_x;
				float ipd_y = 1/vid.dpi_y;
				Cvar_ForceSetValue(pixelheight, ipd_y/ipd_x);
			}
			else
				Cvar_ForceSetValue(pixelheight, 1);
		}
	}
#endif

	TRACE(("dbg: R_ApplyRenderer: R_PreNewMap (how handy)\n"));
	Surf_PreNewMap();

#ifndef CLIENTONLY
	if (sv.world.worldmodel)
	{
TRACE(("dbg: R_ApplyRenderer: reloading server map\n"));
		sv.world.worldmodel = Mod_ForName (sv.modelname, MLV_WARNSYNC);
TRACE(("dbg: R_ApplyRenderer: loaded\n"));
		if (sv.world.worldmodel->loadstate == MLS_LOADING)
			COM_WorkerPartialSync(sv.world.worldmodel, &sv.world.worldmodel->loadstate, MLS_LOADING);
TRACE(("dbg: R_ApplyRenderer: doing that funky phs thang\n"));
		SV_CalcPHS ();

TRACE(("dbg: R_ApplyRenderer: clearing world\n"));

		if (sv.world.worldmodel->loadstate != MLS_LOADED)
			SV_UnspawnServer();
		else if (svs.gametype == GT_PROGS || svs.gametype == GT_Q1QVM)
		{
			for (i = 0; i < MAX_PRECACHE_MODELS; i++)
			{
				if (sv.strings.model_precache[i] && *sv.strings.model_precache[i] && (!strcmp(sv.strings.model_precache[i] + strlen(sv.strings.model_precache[i]) - 4, ".bsp") || i-1 < sv.world.worldmodel->numsubmodels))
					sv.models[i] = Mod_FindName(Mod_FixName(sv.strings.model_precache[i], sv.strings.model_precache[1]));
				else
					sv.models[i] = NULL;
			}

			World_ClearWorld (&sv.world, true);
//			ent = sv.world.edicts;
//			ent->v->model = PR_NewString(svprogfuncs, sv.worldmodel->name);	//FIXME: is this a problem for normal ents?
		}
#ifdef Q2SERVER
		else if (svs.gametype == GT_QUAKE2)
		{
			q2edict_t *q2ent;
			for (i = 0; i < Q2MAX_MODELS; i++)
			{
				if (sv.strings.configstring[Q2CS_MODELS+i] && *sv.strings.configstring[Q2CS_MODELS+i] && (!strcmp(sv.strings.configstring[Q2CS_MODELS+i] + strlen(sv.strings.configstring[Q2CS_MODELS+i]) - 4, ".bsp") || i-1 < sv.world.worldmodel->numsubmodels))
					sv.models[i] = Mod_FindName(Mod_FixName(sv.strings.configstring[Q2CS_MODELS+i], sv.modelname));
				else
					sv.models[i] = NULL;
			}
			for (; i < MAX_PRECACHE_MODELS; i++)
			{
				if (sv.strings.q2_extramodels[i] && *sv.strings.q2_extramodels[i] && (!strcmp(sv.strings.q2_extramodels[i] + strlen(sv.strings.q2_extramodels[i]) - 4, ".bsp") || i-1 < sv.world.worldmodel->numsubmodels))
					sv.models[i] = Mod_FindName(Mod_FixName(sv.strings.q2_extramodels[i], sv.modelname));
				else
					sv.models[i] = NULL;
			}

			World_ClearWorld (&sv.world, false);
			q2ent = ge->edicts;
			for (i=0 ; i<ge->num_edicts ; i++, q2ent = (q2edict_t *)((char *)q2ent + ge->edict_size))
			{
				if (!q2ent)
					continue;
				if (!q2ent->inuse)
					continue;

				if (q2ent->area.prev)
				{
					q2ent->area.prev = q2ent->area.next = NULL;
					WorldQ2_LinkEdict (&sv.world, q2ent);	// relink ents so touch functions continue to work.
				}
			}
		}
#endif
#ifdef Q3SERVER
		else if (svs.gametype == GT_QUAKE3)
		{
			memset(&sv.models, 0, sizeof(sv.models));
			sv.models[1] = Mod_FindName(sv.modelname);
			//traditionally a q3 server can just keep hold of its world cmodel and nothing is harmed.
			//this means we just need to reload the worldmodel and all is fine...
			//there are some edge cases however, like lingering pointers refering to entities.
		}
#endif
		else
			SV_UnspawnServer();
	}
#endif
#ifdef PLUGINS
	Plug_ResChanged(true);
#endif
	Cvar_ForceCallback(&r_particlesystem);
#ifdef MENU_NATIVECODE
	if (mn_entry)
		mn_entry->Init(MI_RENDERER, vid.width, vid.height, vid.rotpixelwidth, vid.rotpixelheight);
#endif

	CL_InitDlights();

TRACE(("dbg: R_ApplyRenderer: starting on client state\n"));

	if (newr)
		memcpy(&currentrendererstate, newr, sizeof(currentrendererstate));

	TRACE(("dbg: R_ApplyRenderer: S_Restart_f\n"));
	if (!isDedicated && newr)
		S_DoRestart(true);

#ifdef VM_UI
	if (q3)
		q3->ui.Reset();
#endif

#ifdef Q3SERVER
	if (svs.gametype == GT_QUAKE3)
	{
		cl.worldmodel = NULL;
		if (q3)
			q3->cg.VideoRestarted();
	}
	else
#endif
	if (cl.worldmodel)
	{
		int wmidx = 0;
		model_t *oldwm = cl.worldmodel;
		cl.worldmodel = NULL;
		CL_ClearEntityLists();	//shouldn't really be needed, but we're paranoid

		//FIXME: this code should not be here. call CL_LoadModels instead? that does csqc loading etc though. :s
TRACE(("dbg: R_ApplyRenderer: reloading ALL models\n"));
		for (i=1 ; i<MAX_PRECACHE_MODELS ; i++)
		{
			if (!cl.model_name[i])
				break;

			TRACE(("dbg: R_ApplyRenderer: reloading model %s\n", cl.model_name[i]));

			if (oldwm == cl.model_precache[i])
				wmidx = i;

#ifdef Q2CLIENT	//skip vweps
			if (cls.protocol == CP_QUAKE2 && *cl.model_name[i] == '#')
				cl.model_precache[i] = NULL;
			else
#endif
				if (i == 1)
					cl.model_precache[i] = Mod_ForName (cl.model_name[i], MLV_SILENT);
				else
					cl.model_precache[i] = Mod_FindName (Mod_FixName(cl.model_name[i], cl.model_name[1]));
		}

#ifdef HAVE_LEGACY
		for (i=0; i < MAX_VWEP_MODELS; i++)
		{
			if (cl.model_name_vwep[i])
				cl.model_precache_vwep[i] = Mod_ForName (cl.model_name_vwep[i], MLV_SILENT);
			else
				cl.model_precache_vwep[i] = NULL;
		}
#endif

#ifdef CSQC_DAT
		for (i=1 ; i<MAX_CSMODELS ; i++)
		{
			if (!cl.model_csqcname[i][0])
				break;

			if (oldwm == cl.model_csqcprecache[i])
				wmidx = -i;

			cl.model_csqcprecache[i] = NULL;
			TRACE(("dbg: R_ApplyRenderer: reloading csqc model %s\n", cl.model_csqcname[i]));
			cl.model_csqcprecache[i] = Mod_ForName (Mod_FixName(cl.model_csqcname[i], cl.model_name[1]), MLV_SILENT);
		}

		if (wmidx < 0)
			cl.worldmodel = cl.model_csqcprecache[-wmidx];
		else
#endif
			cl.worldmodel = cl.model_precache[wmidx];
		V_WorldFreed(false);

		if (cl.worldmodel && cl.worldmodel->loadstate == MLS_LOADING)
			COM_WorkerPartialSync(cl.worldmodel, &cl.worldmodel->loadstate, MLS_LOADING);

TRACE(("dbg: R_ApplyRenderer: done the models\n"));
		if (!cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED)
		{
//			Con_Printf ("\nThe required model file '%s' could not be found.\n\n", cl.model_name[i]);
//			Con_Printf ("You may need to download or purchase a client pack in order to play on this server.\n\n");

			CL_Disconnect ("Worldmodel missing after video reload");

			if (newr)
				memcpy(&currentrendererstate, newr, sizeof(currentrendererstate));
			return true;
		}

TRACE(("dbg: R_ApplyRenderer: checking any wad textures\n"));
		Mod_NowLoadExternal(cl.worldmodel);

		for (i = 0; i < cl.num_statics; i++)	//make the static entities reappear.
			cl_static_entities[i].ent.model = NULL;

TRACE(("dbg: R_ApplyRenderer: Surf_NewMap\n"));
		Surf_NewMap(cl.worldmodel);
TRACE(("dbg: R_ApplyRenderer: efrags\n"));

//		Skin_FlushAll();
		Skin_FlushPlayers();

	}
	V_WorldFreed(false);	//no world, or a Quake 3 one, or reloaded above

#ifdef SKELETALOBJECTS
	skel_reload();
#endif
#ifdef CSQC_DAT
	shader_reload_why = "R_RestartRenderer";
	Shader_DoReload();
	CSQC_RendererRestarted(false);
#endif
	CL_PersistentDecals_Restarted();	//nettest: re-resolve shaders + re-clip persistent decals against the rebuilt atlas
#ifdef MENU_DAT
	MP_RendererRestarted();
#endif

	if (newr && qrenderer != QR_NONE)
	{
		if (!r_forceheadless || newr->renderer->rtype != QR_HEADLESS)
			Con_TPrintf("%s renderer initialized\n", newr->renderer->description);
	}

	TRACE(("dbg: R_ApplyRenderer: done\n"));


	Con_DPrintf("video restart took %f seconds\n", Sys_DoubleTime() - start);
	return true;
}

void R_ReloadRenderer_f (void)
{
#if !defined(CLIENTONLY)
	void *portalblob = NULL;
	size_t portalsize = 0;
#endif

	float time = Sys_DoubleTime();
	if (qrenderer == QR_NONE || qrenderer == QR_HEADLESS)
		return;	//don't bother reloading the renderer if its not actually rendering anything anyway.

#if !defined(CLIENTONLY)
	if (sv.state == ss_active && sv.world.worldmodel && sv.world.worldmodel->loadstate == MLS_LOADED && sv.world.worldmodel->funcs.SaveAreaPortalBlob)
	{
		void *t;
		portalsize = sv.world.worldmodel->funcs.SaveAreaPortalBlob(sv.world.worldmodel, &t);
		if (portalsize && (portalblob = BZ_Malloc(portalsize)))
			memcpy(portalblob, t, portalsize);
	}
#endif

	Cvar_ApplyLatches(CVAR_VIDEOLATCH|CVAR_RENDERERLATCH, false);
	R_ShutdownRenderer(false);
	Con_DPrintf("teardown = %f\n", Sys_DoubleTime() - time);
	//reloads textures without destroying video context.
	R_ApplyRenderer_Load(NULL);
	Cvar_ApplyCallbacks(CVAR_RENDERERCALLBACK);

#if !defined(CLIENTONLY)
	if (portalblob)
	{
		if (sv.world.worldmodel && sv.world.worldmodel->loadstate == MLS_LOADED && sv.world.worldmodel->funcs.LoadAreaPortalBlob)
			sv.world.worldmodel->funcs.LoadAreaPortalBlob(sv.world.worldmodel, portalblob, portalsize);
		BZ_Free(portalblob);
	}
#endif
	Con_DPrintf("vid_reload time: %f\n", Sys_DoubleTime() - time);
}

static int R_PriorityForRenderer(rendererinfo_t *r)
{
	if (r && r->name[0])
	{
		if (r->VID_GetPriority)
			return r->VID_GetPriority();
		else if (r->rtype == QR_HEADLESS)
			return -1;	//headless renderers are a really poor choice, and will make the user think it buggy.
		else if (r->rtype == QR_NONE)
			return 0;	//dedicated servers are possible, but we really don't want to use them unless we have no other choice.
		else
			return 1;	//assume 1 for most renderers.
	}
	return -2;	//invalid renderer
}

//use Cvar_ApplyLatches(CVAR_RENDERERLATCH) beforehand.
qboolean R_BuildRenderstate(rendererstate_t *newr, char *rendererstring)
{
	int i, j;

	memset(newr, 0, sizeof(*newr));

	newr->width = vid_width.value;
	newr->height = vid_height.value;

	newr->triplebuffer = vid_triplebuffer.value;
	newr->multisample = vid_multisample.value;
	newr->bpp = vid_bpp.value;
	newr->depthbits = vid_depthbits.value;
	newr->fullscreen = VID_InternalFullscreenMode(vid_fullscreen.ival);	//FTESurf Patch 268: the main cvar boundary
	newr->rate = vid_refreshrate.value;
	newr->stereo = (r_stereo_method.ival == 1);
	newr->srgb = vid_srgb.ival;
	newr->vr = vrfuncs;

#if defined(_WIN32) && !defined(FTE_SDL)
	if (newr->bpp && newr->bpp < 24)
	{
		extern int qwinvermaj;
		extern int qwinvermin;
		if ((qwinvermaj == 6 && qwinvermin >= 2) || qwinvermaj>6)
		{
			/*
			Note  Apps that you design to target Windows 8 and later can no longer query or set display modes that are less than 32 bits per pixel (bpp);
				these operations will fail. These apps have a compatibility manifest that targets Windows 8.
			Windows 8 still supports 8-bit and 16-bit color modes for desktop apps that were built without a Windows 8 manifest;
				Windows 8 emulates these modes but still runs in 32-bit color mode.
			*/
			Con_Printf("Starting with windows 8, windows no longer supports 16-bit video modes\n");
			newr->bpp = 24;	//we don't count alpha as part of colour depth. windows does, so this'll end up as 32bit regardless.
		}
	}
#endif

	if (com_installer)
	{
		newr->fullscreen = false;
		newr->width = 640;
		newr->height = 480;
	}

	if (!*vid_vsync.string || vid_vsync.value < 0)
		newr->wait = -1;
	else
		newr->wait = vid_vsync.value;

	newr->renderer = NULL;

	rendererstring = COM_Parse(rendererstring);
	if (r_forceheadless)
	{	//special hack so that android doesn't weird out when not focused.
		for (i = 0; i < countof(rendererinfo); i++)
		{
			if (rendererinfo[i].ri && rendererinfo[i].ri->name[0] && rendererinfo[i].ri->rtype == QR_HEADLESS)
			{
				newr->renderer = rendererinfo[i].ri;
				break;
			}
		}
	}
	else if (!*com_token)
	{
		int bestpri = -2;
		int pri;
		newr->renderer = NULL;
		//I'd like to just qsort the renderers, but that isn't stable and might reorder gl+d3d etc.
		for (i = 0; i < countof(rendererinfo); i++)
		{
			pri = R_PriorityForRenderer(rendererinfo[i].ri);
			if (pri > bestpri)
			{
				bestpri = pri;
				newr->renderer = rendererinfo[i].ri;
			}
		}
	}
	else if (!strcmp(com_token, "random"))
	{
		int count;
		for (i = 0, count = 0; i < countof(rendererinfo); i++)
		{
			if (!rendererinfo[i].ri || !rendererinfo[i].ri->description)
				continue;	//not valid in this build. :(
			if (rendererinfo[i].ri->rtype == QR_NONE		||	//dedicated servers are not useful
				rendererinfo[i].ri->rtype == QR_HEADLESS	||	//headless appears buggy
				rendererinfo[i].ri->rtype == QR_SOFTWARE	)	//software is just TOO buggy/limited for us to care.
				continue;
			count++;
		}
		count = rand()%count;
		for (i = 0; i < countof(rendererinfo); i++)
		{
			if (!rendererinfo[i].ri || !rendererinfo[i].ri->description)
				continue;	//not valid in this build. :(
			if (rendererinfo[i].ri->rtype == QR_NONE		||
				rendererinfo[i].ri->rtype == QR_HEADLESS	||
				rendererinfo[i].ri->rtype == QR_SOFTWARE	)
				continue;
			if (!count--)
			{
				newr->renderer = rendererinfo[i].ri;
				Con_Printf("randomly selected renderer: %s\n", rendererinfo[i].ri->description);
				break;
			}
		}
	}
	else
	{
		int bestpri = -2, pri;
		for (i = 0; i < countof(rendererinfo); i++)
		{
			if (!rendererinfo[i].ri || !rendererinfo[i].ri->description)
				continue;	//not valid in this build. :(
			for (j = 4-1; j >= 0; j--)
			{
				if (!rendererinfo[i].ri->name[j])
					continue;
				if (!stricmp(rendererinfo[i].ri->name[j], com_token))
				{
					pri = R_PriorityForRenderer(rendererinfo[i].ri);

					if (pri > bestpri)
					{
						bestpri = pri;
						newr->renderer = rendererinfo[i].ri;
					}
					break; //try the next renderer now.
				}
			}
		}
	}

	rendererstring = COM_Parse(rendererstring);
	if (*com_token)
	{
		//FTESurf Patch 488: THE SUBRENDERER TOKEN IS A DLL NAME, AND A SERVER COULD
		//CHOOSE IT.  GLInitialise passes it to Sys_LoadLibrary (gl_vidnt.c) and the
		//Vulkan path passes it straight to LoadLibrary (`*info->subrenderer ?
		//LoadLibrary(info->subrenderer) : NULL`), so whatever ends up here is native
		//code inside the client process.  The path filter on the gl_driver branch
		//beside this one already says why that matters ("don't allow this to contain
		//paths. that would be too exploitable"), but it never ran on an EXPLICIT
		//token -- and `setrenderer` is registered with no restriction level, so a
		//remote server's stufftext reaches R_SetRenderer_f and hands argv(1) here.
		//Driven: the canary DLL's DllMain ran in the client's pid, and a
		//non-existent path proved the string reaches LoadLibrary verbatim.
		//FILTERING ON A PATH SEPARATOR IS NOT ENOUGH: a bare name is also a DLL
		//name, and LoadLibrary resolves it through the standard search order (which
		//includes the client's own cwd), so the token is refused whole rather than
		//screened for slashes.  The caller keeps every renderer it may legitimately
		//pick -- the renderer NAME above is untouched, and an empty token falls
		//through to gl_driver and then the system opengl32, so the client still
		//comes up.  A local console or cfg caller is RESTRICT_LOCAL and is never
		//insecure, so this costs the user nothing.
		//NOT gated on vid_renderer's CVAR_SERVEROVERRIDE, deliberately: that would
		//refuse a LOCAL user's own explicit `setrenderer gl <path>` for as long as a
		//server held that cvar, and the route it would defend was MEASURED as not
		//reaching the loader (p482b's B1: the cvar took the path, GLInitialise
		//printed `Reusing renderer dll`, the canary did not run).  A gate whose cost
		//is a local false positive, defending a route measured dead, is the wrong
		//trade; it is in BACKLOG with that measurement and a falsifier instead.
		if (Cmd_IsInsecure())
		{
			Con_Printf("Blocking insecure renderer: %s\n", com_token);
			*newr->subrenderer = 0;
		}
		else
			Q_strncpyz(newr->subrenderer, com_token, sizeof(newr->subrenderer));
	}
	else if (newr->renderer && newr->renderer->rtype == QR_OPENGL)
	{
		Q_strncpyz(newr->subrenderer, gl_driver.string, sizeof(newr->subrenderer));
		if (strchr(newr->subrenderer, '/') || strchr(newr->subrenderer, '\\'))
			*newr->subrenderer = 0;	//don't allow this to contain paths. that would be too exploitable - this often takes the form of dll/so names.
	}
	
	Q_strncpyz(newr->devicename, vid_devicename.string, sizeof(newr->devicename));

	// use desktop settings if set to 0 and not dedicated
	if (newr->renderer && newr->renderer->rtype != QR_NONE)
	{
		extern int isPlugin;

		if (vid_desktopsettings.value)
		{
			newr->width = 0;
			newr->height = 0;
			newr->bpp = 0;
			newr->rate = 0;
		}

		/*
		FTESurf Patch 268: exclusive fullscreen matches the display it takes over.

		Exclusive is the one mode that performs a real ChangeDisplaySettings, so a
		width/height that disagrees with the desktop makes the monitor physically
		switch mode and then rescale everything.  Every other mode ignores
		vid_width/vid_height anyway (only the internal exclusive mode reads them),
		which meant a stale archived resolution silently became the mode you got --
		measured: with vid_width 1280 archived, asking for exclusive on a 1920x1200
		desktop switched the display to 1280x800.

		So by default exclusive asks the display what it is currently running and
		takes that, refresh rate included.  vid_exclusive_desktopres 0 restores
		honouring vid_width/vid_height, which is what you want if you are
		deliberately dropping resolution for framerate.

		newr->fullscreen is the INTERNAL mode here -- the cvar was translated at the
		top of this function -- so 1 is exclusive regardless of vid_fullscreen_order.
		*/
		if (newr->fullscreen == 1 && vid_exclusive_desktopres.ival && !isPlugin)
		{
			int dbpp, dheight, dwidth, drate;
			if (Sys_GetDesktopParameters(&dwidth, &dheight, &dbpp, &drate))
			{
				newr->width = dwidth;
				newr->height = dheight;
				if (newr->bpp <= 0)
					newr->bpp = dbpp;
				if (newr->rate <= 0)
					newr->rate = drate;
			}
		}

		if (newr->width <= 0 || newr->height <= 0 || newr->bpp <= 0)
		{
			int dbpp, dheight, dwidth, drate;

			if (!newr->fullscreen || isPlugin || !Sys_GetDesktopParameters(&dwidth, &dheight, &dbpp, &drate))
			{
				dwidth = DEFAULT_WIDTH;
				dheight = DEFAULT_HEIGHT;
				dbpp = DEFAULT_BPP;
				drate = 0;
			}

			if (newr->width <= 0)
				newr->width = dwidth;
			if (newr->height <= 0)
				newr->height = dheight;
			if (newr->bpp <= 0)
				newr->bpp = dbpp;
		}
	}

#ifdef CLIENTONLY
	if (newr->renderer && newr->renderer->rtype == QR_NONE)
	{
		Con_Printf("Client-only builds cannot use dedicated modes.\n");
		return false;
	}
#endif

	return newr->renderer != NULL;
}

struct sortedrenderers_s
{
	int index;	//original index, to try to retain stable sort orders.
	int pri;
	rendererinfo_t *r;
};
static int QDECL R_SortRenderers(const void *av, const void *bv)
{
	const struct sortedrenderers_s *a = av;
	const struct sortedrenderers_s *b = bv;
	if (a->pri == b->pri)
		return (a->index > b->index)?1:-1;
	return (a->pri < b->pri)?1:-1;
}

void R_RestartRenderer (rendererstate_t *newr)
{
#if !defined(CLIENTONLY)
	void *portalblob = NULL;
	size_t portalsize = 0;
#endif
	rendererstate_t oldr;
	if (r_blockvidrestart)
	{
		if (r_blockvidrestart != 2)
			Con_TPrintf("Unable to restart renderer at this time\n");
		return;
	}

#ifdef HAVE_SERVER
	if (sv.state == ss_active && sv.world.worldmodel && sv.world.worldmodel->loadstate == MLS_LOADED && sv.world.worldmodel->funcs.SaveAreaPortalBlob)
	{
		void *t;
		portalsize = sv.world.worldmodel->funcs.SaveAreaPortalBlob(sv.world.worldmodel, &t);
		if (portalsize && (portalblob = BZ_Malloc(portalsize)))
			memcpy(portalblob, t, portalsize);
	}
#endif

	TRACE(("dbg: R_RestartRenderer_f renderer %p\n", newr->renderer));

	memcpy(&oldr, &currentrendererstate, sizeof(rendererstate_t));
	if (!R_ApplyRenderer(newr))
	{
		TRACE(("dbg: R_RestartRenderer_f failed\n"));
		if (R_ApplyRenderer(&oldr))
		{
			TRACE(("dbg: R_RestartRenderer_f old restored\n"));
			Con_Printf(CON_ERROR "Video mode switch failed. Old mode restored.\n");	//go back to the old mode, the new one failed.
		}
		else
		{
			int i;
			qboolean failed = true;
			rendererinfo_t *skip = newr->renderer;
			struct sortedrenderers_s sorted[countof(rendererinfo)];
			rendererstate_t asked = *newr;	//P1602: the other renderers below get this mode first, not the 640x480 retry

			if (failed && newr->vr)
			{
				Con_Printf(CON_NOTICE "Trying without vr\n");
				newr->vr = NULL;
				failed = !R_ApplyRenderer(newr);
			}
			if (failed && newr->fullscreen == 1)
			{
				Con_Printf(CON_NOTICE "Trying fullscreen windowed"CON_DEFAULT"\n");
				newr->fullscreen = 2;
				failed = !R_ApplyRenderer(newr);
			}
			if (failed && newr->rate != 0)
			{
				Con_Printf(CON_NOTICE "Trying default refresh rate"CON_DEFAULT"\n");
				newr->rate = 0;
				failed = !R_ApplyRenderer(newr);
			}
			if (failed && newr->width != DEFAULT_WIDTH && newr->height != DEFAULT_HEIGHT)
			{
				Con_Printf(CON_NOTICE "Trying %i*%i"CON_DEFAULT"\n", DEFAULT_WIDTH, DEFAULT_HEIGHT);
				if (newr->fullscreen == 2)
					newr->fullscreen = 1;
				newr->width = DEFAULT_WIDTH;
				newr->height = DEFAULT_HEIGHT;
				failed = !R_ApplyRenderer(newr);
			}
			if (failed && newr->fullscreen)
			{
				Con_Printf(CON_NOTICE "Trying windowed"CON_DEFAULT"\n");
				newr->fullscreen = 0;
				failed = !R_ApplyRenderer(newr);
			}

			for (i = 0; i < countof(sorted); i++)
			{
				sorted[i].index = i;
				sorted[i].r = rendererinfo[i].ri;
				sorted[i].pri = R_PriorityForRenderer(sorted[i].r);
			}
			qsort(sorted, countof(sorted), sizeof(sorted[0]), R_SortRenderers);
			for (i = 0; failed && i < countof(sorted); i++)
			{
				newr->renderer = sorted[i].r;
				if (newr->renderer && newr->renderer != skip && newr->renderer->rtype != QR_HEADLESS)
				{
					newr->width = asked.width;
					newr->height = asked.height;
					newr->fullscreen = asked.fullscreen;
					newr->rate = asked.rate;
					Con_Printf(CON_NOTICE "Trying %s"CON_DEFAULT"\n", newr->renderer->description);
					failed = !R_ApplyRenderer(newr);
					if (failed && (newr->fullscreen || newr->rate || newr->width != DEFAULT_WIDTH || newr->height != DEFAULT_HEIGHT))
					{	//P1602: then its safe mode, before the next renderer
						newr->width = DEFAULT_WIDTH;
						newr->height = DEFAULT_HEIGHT;
						newr->fullscreen = 0;
						newr->rate = 0;
						Con_Printf(CON_NOTICE "Trying %s windowed %i*%i"CON_DEFAULT"\n", newr->renderer->description, DEFAULT_WIDTH, DEFAULT_HEIGHT);
						failed = !R_ApplyRenderer(newr);
					}
				}
			}

			//if we ended up resorting to our last choice (dedicated) then print some informative message about it
			//fixme: on unixy systems, we should make sure we're actually printing to something (ie: that we're not running via some x11 shortcut with our stdout redirected to /dev/nul
			if (!failed && (!newr->renderer || newr->renderer->rtype == QR_NONE))
			{
				Con_Printf(CON_ERROR "Video mode switch failed. Console forced.\n\nPlease change the following vars to something useable, and then use the setrenderer command.\n");
				Con_Printf("%s: %s\n", vid_width.name, vid_width.string);
				Con_Printf("%s: %s\n", vid_height.name, vid_height.string);
				Con_Printf("%s: %s\n", vid_bpp.name, vid_bpp.string);
				Con_Printf("%s: %s\n", vid_depthbits.name, vid_depthbits.string);
				Con_Printf("%s: %s\n", vid_refreshrate.name, vid_refreshrate.string);
				Con_Printf("%s: %s\n", vid_renderer.name, vid_renderer.string);
				Con_Printf("%s: %s\n", gl_driver.name, gl_driver.string);
			}

			if (failed)
				Sys_Error("Unable to initialise any video mode\n");
		}
	}

#ifdef HAVE_SERVER
	if (portalblob)
	{
		if (sv.world.worldmodel && sv.world.worldmodel->loadstate == MLS_LOADED && sv.world.worldmodel->funcs.LoadAreaPortalBlob)
			sv.world.worldmodel->funcs.LoadAreaPortalBlob(sv.world.worldmodel, portalblob, portalsize);
		BZ_Free(portalblob);
	}
#endif

	Cvar_ApplyCallbacks(CVAR_RENDERERCALLBACK);
	SCR_EndLoadingPlaque();

	TRACE(("dbg: R_RestartRenderer_f success\n"));
//	M_Reinit();
}

void R_RestartRenderer_f (void)
{
	double time;
	rendererstate_t newr;
	char *requested;
#if defined(__linux__) && defined(VKQUAKE) && defined(WAYLANDQUAKE)
	const char *wantvulkan;
#endif

	if (r_blockvidrestart)
	{
		if (r_blockvidrestart!=2)
			Con_TPrintf("Ignoring vid_restart from config\n");
		return;
	}

	Cvar_ApplyLatches(CVAR_VIDEOLATCH|CVAR_RENDERERLATCH, false);
	requested = vid_renderer.string;
#if defined(__linux__) && defined(VKQUAKE) && defined(WAYLANDQUAKE)
	// A local launcher opt-in survives vid_restart without archiving a Vulkan setting.
	wantvulkan = getenv("WOS_VULKAN");
	if (wantvulkan && !strcmp(wantvulkan, "1") && !COM_CheckParm("-dedicated"))
		requested = "wlvk";
#endif
	if (!R_BuildRenderstate(&newr, requested))
	{
		Con_Printf("vid_renderer \"%s\" unsupported. Using default.\n", requested);

		//gotta do this after main hunk is saved off.
		Cmd_ExecuteString("setrenderer \"\"\n", RESTRICT_LOCAL);
		return;
	}

	time = Sys_DoubleTime();
	R_RestartRenderer(&newr);
	Con_DPrintf("main thread video restart took %f secs\n", Sys_DoubleTime() - time);
//	COM_WorkerFullSync();
//	Con_Printf("full video restart took %f secs\n", Sys_DoubleTime() - time);
}

static void R_EnumeratedRenderer(void *ctx, const char *devname, const char *outputname, const char *desc)
{
	rendererinfo_t *r = ctx;
	char quoteddesc[1024];

	qboolean iscurrent = (currentrendererstate.renderer == r && (!*devname || !strcmp(devname, currentrendererstate.subrenderer)));

	const char *dev;
	if (*outputname)
		dev = va("%s %s %s", r->name[0], devname, outputname);
	else if (*devname)
		dev = va("%s %s", r->name[0], devname);
	else
		dev = r->name[0];
	dev = COM_QuotedString(dev, quoteddesc,sizeof(quoteddesc), false);

	if (*outputname)
		Con_Printf("^[%s (%s, %s)\\type\\/setrenderer %s^]^7: %s%s\n",
			r->name[0], devname, outputname,	//link text
			dev,	//link itself.
			desc, iscurrent?" ^2(current)":"");
	else if (*devname)
		Con_Printf("^[%s (%s)\\type\\/setrenderer %s^]^7: %s%s\n",
			r->name[0], devname,	//link text
			dev,	//link itself.
			desc, iscurrent?" ^2(current)":"");
	else
		Con_Printf("^[%s\\type\\/setrenderer %s^]^7: %s%s\n", r->name[0], dev, r->description, iscurrent?" ^2(current)":"");
}

void R_SetRenderer_f (void)
{
	int i;
	char *param = Cmd_Argv(1);
	rendererstate_t newr;

	if (Cmd_Argc() == 1 || !stricmp(param, "help"))
	{
		struct sortedrenderers_s sorted[countof(rendererinfo)];
		for (i = 0; i < countof(sorted); i++)
		{
			sorted[i].index = i;
			sorted[i].r = rendererinfo[i].ri;
			sorted[i].pri = R_PriorityForRenderer(sorted[i].r);
		}
		qsort(sorted, countof(sorted), sizeof(sorted[0]), R_SortRenderers);

		Con_Printf ("\nValid setrenderer parameters are:\n");
		for (i = 0; i < countof(rendererinfo); i++)
		{
			rendererinfo_t *r = sorted[i].r;
			if (r && r->description)
			{
				if (!r->VID_EnumerateDevices || !r->VID_EnumerateDevices(r, R_EnumeratedRenderer))
					R_EnumeratedRenderer(r, "", "", r->description);
			}
		}
		return;
	}

	Cvar_ApplyLatches(CVAR_VIDEOLATCH|CVAR_RENDERERLATCH, false);
	if (!R_BuildRenderstate(&newr, param))
	{
		Con_Printf("setrenderer: parameter not supported (%s)\n", param);
		return;
	}
	else
	{
		if (Cmd_Argc() == 3)
			Cvar_Set(&vid_bpp, Cmd_Argv(2));
	}

	//Patch 494: never persisted from an insecure caller -- see vid_renderer.
	if (newr.renderer->rtype != QR_HEADLESS && !strstr(param, "headless") && !Cmd_IsInsecure())	//don't save headless in the vid_renderer cvar via the setrenderer command. 'setrenderer headless;vid_restart' can then do what is most sane.
		Cvar_ForceSet(&vid_renderer, param);

	if (!r_blockvidrestart)
		R_RestartRenderer(&newr);
}

struct videnumctx_s
{
	char *v;
	char *apiname;
};
static void R_DeviceEnumerated(void *context, const char *devicename, const char *outputname, const char *description)
{
	struct videnumctx_s *ctx = context;
	char quotedname[1024];
	char quoteddesc[1024];
	char *name = va("%s %s %s", ctx->apiname,
			COM_QuotedString(devicename, quotedname,sizeof(quotedname), false),
			COM_QuotedString(outputname, quoteddesc,sizeof(quoteddesc), false));
	Z_StrCat(&ctx->v, va("%s %s ", COM_QuotedString(name, quotedname, sizeof(quotedname), false), COM_QuotedString(description, quoteddesc, sizeof(quoteddesc), false)));
}

static qboolean rendereroptsupdated;
static void R_UpdateRendererOptsNow(int iarg, void *data)
{
	struct videnumctx_s e = {NULL};
	size_t i;
	struct sortedrenderers_s sorted[countof(rendererinfo)];
	qboolean safe = COM_CheckParm("-noenumerate") || COM_CheckParm("-safe");
	if (!rendereroptsupdated)
		return;	//multiple got queued...
	rendereroptsupdated = false;

	for (i = 0; i < countof(sorted); i++)
	{
		sorted[i].index = i;
		sorted[i].r = rendererinfo[i].ri;
		sorted[i].pri = R_PriorityForRenderer(sorted[i].r);
	}
	qsort(sorted, countof(sorted), sizeof(sorted[0]), R_SortRenderers);


	e.v = NULL;
	for (i = 0; i < countof(rendererinfo); i++)
	{
		rendererinfo_t *r = sorted[i].r;
		if (r && r->description)
		{
			if (r->rtype == QR_HEADLESS || r->rtype == QR_NONE)
				continue;	//skip these, they're kinda dangerous.
			e.apiname = r->name[0];
			if (safe || !r->VID_EnumerateDevices || !r->VID_EnumerateDevices(&e, R_DeviceEnumerated))
				R_DeviceEnumerated(&e, r->name[0], "", r->description);
		}
	}

	Cvar_SetEngineDefault(&vid_renderer_opts, e.v?e.v:"");
	Cvar_ForceSet(&vid_renderer_opts, e.v?e.v:"");
	Z_Free(e.v);
}
static void R_UpdateRendererOpts(void)
{	//use a timer+flag, so we don't reenumerate everything any time any device gets registered.
	rendereroptsupdated	= true;
	Cmd_AddTimer(0, R_UpdateRendererOptsNow, 0, NULL, 0);
}

















/*
================
R_GetSpriteFrame
================
*/
mspriteframe_t *R_GetSpriteFrame (entity_t *currententity)
{
	msprite_t		*psprite;
	mspritegroup_t	*pspritegroup;
	mspriteframe_t	*pspriteframe;
	int				i, numframes, frame;
	float			*pintervals, fullinterval, targettime, time;

	psprite = currententity->model->meshinfo;
	if (currententity->model->type != mod_sprite || !psprite)
		return NULL;	//nettest: a non-sprite / failed-load model (e.g. a Source sprite .vmt fed to the model loader -> mod_dummy with NULL meshinfo) must never be dereferenced as a sprite. The caller treats a NULL frame as "draw nothing".
	frame = currententity->framestate.g[FS_REG].frame[0];

	if ((frame >= psprite->numframes) || (frame < 0))
	{
		Con_DPrintf ("R_DrawSprite: no such frame %d (%s)\n", frame, currententity->model->name);
		frame = 0;
	}

	if (psprite->frames[frame].type == SPR_SINGLE)
	{
		pspriteframe = psprite->frames[frame].frameptr;
	}
	else if (psprite->frames[frame].type == SPR_ANGLED)
	{
		float f = DotProduct(vpn,currententity->axis[0]);
		float r = DotProduct(vright,currententity->axis[0]);
		float ang;
		pspritegroup = (mspritegroup_t *)psprite->frames[frame].frameptr;
		ang = (atan2(r, f)+M_PI)/(2*M_PI);	//to give 0 - 1 range
		i = (ang*pspritegroup->numframes) + 0.5;

//		pspriteframe = pspritegroup->frames[(int)((r_refdef.viewangles[1]-currententity->angles[1])/360*pspritegroup->numframes + 0.5-4)%pspritegroup->numframes];
		//int dir = (int)((r_refdef.viewangles[1]-currententity->angles[1])/360*8 + 8 + 0.5-4)&7;
		pspriteframe = pspritegroup->frames[i%pspritegroup->numframes];
	}
	else
	{
		pspritegroup = (mspritegroup_t *)psprite->frames[frame].frameptr;
		pintervals = pspritegroup->intervals;
		numframes = pspritegroup->numframes;
		fullinterval = pintervals[numframes-1];

		time = currententity->framestate.g[FS_REG].frametime[0];

	// when loading in Mod_LoadSpriteGroup, we guaranteed all interval values
	// are positive, so we don't have to worry about division by 0
		targettime = time - ((int)(time / fullinterval)) * fullinterval;

		for (i=0 ; i<(numframes-1) ; i++)
		{
			if (pintervals[i] > targettime)
				break;
		}

		pspriteframe = pspritegroup->frames[i];
	}

	return pspriteframe;
}


/*
===============
R_TextureAnimation

Returns the proper texture for a given time and base texture
===============
*/
texture_t *R_TextureAnimation (int frame, texture_t *base)
{
	unsigned int	relative;
	int				count;

	if (frame)
	{
		if (base->alternate_anims)
			base = base->alternate_anims;
	}

	if (!base->anim_total)
		return base;

	relative = (unsigned int)(cl.time*10) % base->anim_total;

	count = 0;
	while (base->anim_min > relative || base->anim_max <= relative)
	{
		base = base->anim_next;
		if (!base)
			Sys_Error ("R_TextureAnimation: broken cycle");
		if (++count > 100)
			Sys_Error ("R_TextureAnimation: infinite cycle");
	}

	return base;
}

texture_t *R_TextureAnimation_Q2 (texture_t *base)
{
	int		reletive;
	int		frame;
	
	if (!base->anim_total)
		return base;

	//this is only ever used on world. everything other than rtlights have proper batches.
	frame = cl.time*2;	//q2 is lame

	reletive = frame % base->anim_total;

	while (reletive --> 0)
	{
		base = base->anim_next;
		if (!base)
			Sys_Error ("R_TextureAnimation: broken cycle");
	}

	return base;
}




unsigned int	r_viewcontents;
//mleaf_t		*r_viewleaf, *r_oldviewleaf;
//mleaf_t		*r_viewleaf2, *r_oldviewleaf2;
int r_viewarea;
int		r_viewcluster, r_viewcluster2;


/*
=================
R_CullBox

Returns true if the box is completely outside the frustom
=================
*/
qboolean R_CullBox (vec3_t mins, vec3_t maxs)
{
	//this isn't very precise.
	//checking each plane individually can be problematic
	//if you have a large object behind the view, it can cross multiple planes, and be infront of each one at some point, yet should still be outside the view.
	//this is quite noticable with terrain where the potential height of a section is essentually infinite.
	//note that this is not a concern for spheres, just boxes.
	int		i;

	for (i = 0; i < r_refdef.frustum_numplanes; i++)
		if (BOX_ON_PLANE_SIDE (mins, maxs, &r_refdef.frustum[i]) == 2)
			return true;
	return false;
}

qboolean R_CullSphere (vec3_t org, float radius)
{
	//four frustrum planes all point inwards in an expanding 'cone'.
	int		i;
	float d;

	for (i = 0; i < r_refdef.frustum_numplanes; i++)
	{
		d = DotProduct(r_refdef.frustum[i].normal, org)-r_refdef.frustum[i].dist;
		if (d <= -radius)
			return true;
	}
	return false;
}

qboolean R_CullEntityBox(entity_t *e, vec3_t modmins, vec3_t modmaxs)
{
	int i;
	vec3_t wmin, wmax;

#if 1
	float mrad = 0, v;

	if (e->axis[0][0]==1 && e->axis[0][1]==0 && e->axis[0][2]==0 &&
		e->axis[1][0]==0 && e->axis[1][1]==1 && e->axis[1][2]==0 &&
		e->axis[2][0]==0 && e->axis[2][1]==0 && e->axis[2][2]==1)
	{
		for (i = 0; i < 3; i++)
		{
			wmin[i] = e->origin[i]+modmins[i]*e->scale;
			wmax[i] = e->origin[i]+modmaxs[i]*e->scale;
		}
	}
	else
	{
		for (i = 0; i < 3; i++)
		{
			v = fabs(modmins[i]);
			if (mrad < v)
				mrad = v;
			v = fabs(modmaxs[i]);
			if (mrad < v)
				mrad = v;
		}
		mrad *= e->scale;

		/* FTESurf Patch 203: the axis rows can carry scale, and this did not know.

		   e->scale is not the only place an entity's size lives.  CSQCRF_USEAXIS
		   copies v_forward/-v_right/v_up straight into axis[] WITHOUT normalising
		   (pr_csqc.c:838-844) and forces scale to 1, so a non-unit axis row IS a
		   per-axis scale -- the only non-uniform scale the renderer offers, and
		   what Patch 205's portal apertures are built from: one unit quad drawn at
		   88x88, or 304x208, or 1000x1000.

		   Culled against the raw model bounds, an 88x88 aperture was a 2-unit cube,
		   so the doorway vanished the moment its CENTRE left the frustum -- which,
		   standing in a doorway looking at its edge, is most of the time it matters.

		   Every ordinary entity gets its axis from AngleVectors, so amaxsq is
		   exactly 1 for them and nothing here changes; the sqrt is skipped in that
		   case, which is the case that runs 2350 times a frame on surf_demise. */
		{
			float amaxsq = 1, d;
			for (i = 0; i < 3; i++)
			{
				d = DotProduct(e->axis[i], e->axis[i]);
				if (d > amaxsq)
					amaxsq = d;
			}
			if (amaxsq > 1)
				mrad *= sqrt(amaxsq);
		}

		for (i = 0; i < 3; i++)
		{
			wmin[i] = e->origin[i]-mrad;
			wmax[i] = e->origin[i]+mrad;
		}
	}
#else
	float fmin, fmax;

	//convert the model's bbox to the expanded maximum size of the entity, as drawn with this model.
	//The result is an axial box, which we pass to R_CullBox

	for (i = 0; i < 3; i++)
	{
		fmin = DotProduct(modmins, e->axis[i]);
		fmax = DotProduct(modmaxs, e->axis[i]);

		if (fmin > -16)
			fmin = -16;
		if (fmax < 16)
			fmax = 16;

		if (fmin < fmax)
		{
			wmin[i] = e->origin[i]+fmin;
			wmax[i] = e->origin[i]+fmax;
		}
		else
		{       //box went inside out
			wmin[i] = e->origin[i]+fmax;
			wmax[i] = e->origin[i]+fmin;
		}
	}
#endif

	return R_CullBox(wmin, wmax);
}




int SignbitsForPlane (mplane_t *out)
{
	int	bits, j;

	// for fast box on planeside test

	bits = 0;
	for (j=0 ; j<3 ; j++)
	{
		if (out->normal[j] < 0)
			bits |= 1<<j;
	}
	return bits;
}
void R_SetFrustum (float projmat[16], float viewmat[16])
{
	float scale;
	int i;
	float mvp[16];
	mplane_t *p;

	if (r_novis.ival & 4)
		return;

	Matrix4_Multiply(projmat, viewmat, mvp);

	r_refdef.frustum_numplanes = 0;

	for (i = 0; i < 4; i++)
	{
		//each of the four side planes
		p = &r_refdef.frustum[r_refdef.frustum_numplanes++];
		if (i & 1)
		{
			p->normal[0] = mvp[3] + mvp[0+i/2];
			p->normal[1] = mvp[7] + mvp[4+i/2];
			p->normal[2] = mvp[11] + mvp[8+i/2];
			p->dist		 = mvp[15] + mvp[12+i/2];
		}
		else
		{
			p->normal[0] = mvp[3] - mvp[0+i/2];
			p->normal[1] = mvp[7] - mvp[4+i/2];
			p->normal[2] = mvp[11] - mvp[8+i/2];
			p->dist		 = mvp[15] - mvp[12+i/2];
		}

		scale = 1/sqrt(DotProduct(p->normal, p->normal));
		p->normal[0] *= scale;
		p->normal[1] *= scale;
		p->normal[2] *= scale;
		p->dist		 *= -scale;

		p->type		 = PLANE_ANYZ;
		p->signbits	 = SignbitsForPlane (p);
	}

	//the near clip plane.
	p = &r_refdef.frustum[r_refdef.frustum_numplanes++];

	p->normal[0] = mvp[3] - mvp[2];
	p->normal[1] = mvp[7] - mvp[6];
	p->normal[2] = mvp[11] - mvp[10];
	p->dist      = mvp[15] - mvp[14];

	scale = 1/sqrt(DotProduct(p->normal, p->normal));
	p->normal[0] *= scale;
	p->normal[1] *= scale;
	p->normal[2] *= scale;
	p->dist *= -scale;

	p->type      = PLANE_ANYZ;
	p->signbits  = SignbitsForPlane (p);

	r_refdef.frustum_numworldplanes = r_refdef.frustum_numplanes;

	//do far plane
	//fog will logically not actually reach 0, though precision issues will force it. we cut off at an exponant of -500
	/*
	  FTESurf Patch 254: `&& !r_fog_linear.ival` added.  Everything below solves
	  the EXP/EXP2 equation for the distance at which fog reaches 2/255, and
	  reads globalfog.density as a rate to do it.  Under r_fog_linear that field
	  is the fog END DISTANCE instead, so the solve returns nonsense: with a
	  Source fogend of 12000 it yields sqrt(log(2/255)/-12000^2) = 0.0004 units
	  and the far plane lands in front of the eye -- the entire world is culled.

	  The existing gate hides it under FTESurf's shipped defaults (it wants
	  r_fog_cullentities 2 or r_skyfog>=1, and neither is set in any cfg), and
	  the !depthbias term hides it again on most maps -- but 22 of the 244 fog
	  controllers in the library have fogstart 0, so a player who raises
	  r_skyfog would reach it.  A latent whole-screen bug is worth one term.
	*/
	if (r_refdef.globalfog.density && !r_fog_linear.ival && r_refdef.globalfog.alpha>=1 && (r_fog_cullentities.ival==2||(r_fog_cullentities.ival&&r_skyfog.value>=1)) && !r_refdef.globalfog.depthbias)
	{
		float culldist;
		float fog;
		extern cvar_t r_fog_exp2;

		/*Documentation: the GLSL/GL will do this maths:
		float dist = 1024;
		if (r_fog_exp2.ival)
			fog = pow(2, -r_refdef.globalfog.density * r_refdef.globalfog.density * dist * dist * 1.442695);
		else
			fog = pow(2, -r_refdef.globalfog.density * dist * 1.442695);
		*/

		//the fog factor cut-off where its pointless to allow it to get closer to 0 (0 is technically infinite)
		fog = 2/255.0f;

		//figure out the eyespace distance required to reach that fog value
		culldist = log(fog);
		if (r_fog_exp2.ival)
			culldist = sqrt(culldist / (-r_refdef.globalfog.density * r_refdef.globalfog.density));
		else
			culldist = culldist / (-r_refdef.globalfog.density);
		//anything drawn beyond this point is fully obscured by fog

		p = &r_refdef.frustum[r_refdef.frustum_numplanes++];
		p->normal[0] = mvp[3] - mvp[2];
		p->normal[1] = mvp[7] - mvp[6];
		p->normal[2] = mvp[11] - mvp[10];
		p->dist      = mvp[15] - mvp[14];

		scale = 1/sqrt(DotProduct(p->normal, p->normal));
		p->normal[0] *= -scale;
		p->normal[1] *= -scale;
		p->normal[2] *= -scale;
//		p->dist *= scale;
		p->dist	= DotProduct(r_refdef.vieworg, p->normal)-culldist;

		p->type      = PLANE_ANYZ;
		p->signbits  = SignbitsForPlane (p);
	}
}




#include "glquake.h"

//we could go for nice smooth round particles... but then we would loose a little bit of the chaotic nature of the particles.
static qbyte	dottexture[8][8] =
{
	{0,0,0,0,0,0,0,0},
	{0,0,0,1,1,0,0,0},
	{0,0,1,1,1,1,0,0},
	{0,1,1,1,1,1,1,0},
	{0,1,1,1,1,1,1,0},
	{0,0,1,1,1,1,0,0},
	{0,0,0,1,1,0,0,0},
	{0,0,0,0,0,0,0,0},
};
static qbyte	exptexture[16][16] =
{
	{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
	{0,0,0,0,1,0,0,0,1,0,0,1,0,0,0,0},
	{0,0,0,1,1,1,1,1,3,1,1,2,1,0,0,0},
	{0,0,0,1,1,1,1,4,4,4,5,4,2,1,1,0},
	{0,0,1,1,6,5,5,8,6,8,3,6,3,2,1,0},
	{0,0,1,5,6,7,5,6,8,8,8,3,3,1,0,0},
	{0,0,0,1,6,8,9,9,9,9,4,6,3,1,0,0},
	{0,0,2,1,7,7,9,9,9,9,5,3,1,0,0,0},
	{0,0,2,4,6,8,9,9,9,9,8,6,1,0,0,0},
	{0,0,2,2,3,5,6,8,9,8,8,4,4,1,0,0},
	{0,0,1,2,4,1,8,7,8,8,6,5,4,1,0,0},
	{0,1,1,1,7,8,1,6,7,5,4,7,1,0,0,0},
	{0,1,2,1,1,5,1,3,4,3,1,1,0,0,0,0},
	{0,0,0,0,0,1,1,1,1,1,0,0,0,0,0,0},
	{0,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0},
	{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
};

texid_t			particletexture;	// little dot for particles
texid_t			particlecqtexture;	// little dot for particles
texid_t			explosiontexture;
texid_t			balltexture;
texid_t			beamtexture;
texid_t			ptritexture;
void R_InitParticleTexture (void)
{
#define PARTICLETEXTURESIZE 64
	int		x,y;
	float dx, dy, d;
	qbyte	data[PARTICLETEXTURESIZE*PARTICLETEXTURESIZE][4];

	//
	// particle texture
	//
	for (x=0 ; x<8 ; x++)
	{
		for (y=0 ; y<8 ; y++)
		{
			data[y*8+x][0] = 255;
			data[y*8+x][1] = 255;
			data[y*8+x][2] = 255;
			data[y*8+x][3] = dottexture[x][y]*255;
		}
	}

	TEXASSIGN(particletexture, R_LoadTexture32("dotparticle", 8, 8, data, IF_NOMIPMAP|IF_NOPICMIP|IF_CLAMP|IF_NOPURGE|IF_INEXACT));


	//
	// particle triangle texture
	//

	// clear to transparent white
	for (x = 0; x < 32 * 32; x++)
	{
			data[x][0] = 255;
			data[x][1] = 255;
			data[x][2] = 255;
			data[x][3] = 0;
	}
	//draw a circle in the top left.
	for (x=0 ; x<16 ; x++)
	{
		for (y=0 ; y<16 ; y++)
		{
			if ((x - 7.5) * (x - 7.5) + (y - 7.5) * (y - 7.5) <= 8 * 8)
				data[y*32+x][3] = 255;
		}
	}
	particlecqtexture = Image_GetTexture("classicparticle", "particles", IF_NOMIPMAP|IF_NOPICMIP|IF_CLAMP|IF_NOPURGE|IF_INEXACT, data, NULL, 32, 32, TF_RGBA32);

	//draw a square in the top left. still a triangle.
	for (x=0 ; x<16 ; x++)
	{
		for (y=0 ; y<16 ; y++)
		{
			data[y*32+x][3] = 255;
		}
	}
	Image_GetTexture("classicparticle_square", "particles", IF_NOMIPMAP|IF_NOPICMIP|IF_CLAMP|IF_NOPURGE|IF_INEXACT, data, NULL, 32, 32, TF_RGBA32);


	for (x=0 ; x<16 ; x++)
	{
		for (y=0 ; y<16 ; y++)
		{
			data[y*16+x][0] = 255;
			data[y*16+x][1] = 255;
			data[y*16+x][2] = 255;
			data[y*16+x][3] = exptexture[x][y]*255/9.0;
		}
	}
	explosiontexture = Image_GetTexture("fte_fuzzyparticle", "particles", IF_NOMIPMAP|IF_NOPICMIP|IF_NOPURGE|IF_INEXACT, data, NULL, 16, 16, TF_RGBA32);

	for (x=0 ; x<16 ; x++)
	{
		for (y=0 ; y<16 ; y++)
		{
			data[y*16+x][0] = exptexture[x][y]*255/9.0;
			data[y*16+x][1] = exptexture[x][y]*255/9.0;
			data[y*16+x][2] = exptexture[x][y]*255/9.0;
			data[y*16+x][3] = exptexture[x][y]*255/9.0;
		}
	}
	Image_GetTexture("fte_bloodparticle", "particles", IF_NOMIPMAP|IF_NOPICMIP|IF_NOPURGE|IF_INEXACT, data, NULL, 16, 16, TF_RGBA32);

	for (x=0 ; x<16 ; x++)
	{
		for (y=0 ; y<16 ; y++)
		{
			data[y*16+x][0] = min(255, exptexture[x][y]*255/9.0);
			data[y*16+x][1] = min(255, exptexture[x][y]*255/5.0);
			data[y*16+x][2] = min(255, exptexture[x][y]*255/5.0);
			data[y*16+x][3] = 255;
		}
	}
	Image_GetTexture("fte_blooddecal", "particles", IF_NOMIPMAP|IF_NOPICMIP|IF_NOPURGE|IF_INEXACT, data, NULL, 16, 16, TF_RGBA32);

	memset(data, 255, sizeof(data));
	for (y = 0;y < PARTICLETEXTURESIZE;y++)
	{
		dy = (y - 0.5f*PARTICLETEXTURESIZE) / (PARTICLETEXTURESIZE*0.5f-1);
		for (x = 0;x < PARTICLETEXTURESIZE;x++)
		{
			dx = (x - 0.5f*PARTICLETEXTURESIZE) / (PARTICLETEXTURESIZE*0.5f-1);
			d = 256 * (1 - (dx*dx+dy*dy));
			d = bound(0, d, 255);
			data[y*PARTICLETEXTURESIZE+x][3] = (qbyte) d;
		}
	}
	balltexture = R_LoadTexture32("balltexture", PARTICLETEXTURESIZE, PARTICLETEXTURESIZE, data, IF_NOMIPMAP|IF_NOPICMIP|IF_NOPURGE|IF_INEXACT);

	memset(data, 255, sizeof(data));
	for (y = 0;y < PARTICLETEXTURESIZE;y++)
	{
		dy = (y - 0.5f*PARTICLETEXTURESIZE) / (PARTICLETEXTURESIZE*0.5f-1);
		d = 256 * (1 - (dy*dy));
		d = bound(0, d, 255);
		for (x = 0;x < PARTICLETEXTURESIZE;x++)
		{
			data[y*PARTICLETEXTURESIZE+x][3] = (qbyte) d;
		}
	}
	beamtexture = R_LoadTexture32("beamparticle", PARTICLETEXTURESIZE, PARTICLETEXTURESIZE, data, IF_NOMIPMAP|IF_NOPICMIP|IF_NOPURGE|IF_INEXACT);

	for (y = 0;y < PARTICLETEXTURESIZE;y++)
	{
		dy = y / (PARTICLETEXTURESIZE*0.5f-1);
		d = 256 * (1 - (dy*dy));
		d = bound(0, d, 255);
		for (x = 0;x < PARTICLETEXTURESIZE;x++)
		{
			dx = x / (PARTICLETEXTURESIZE*0.5f-1);
			d = 256 * (1 - (dx+dy));
			d = bound(0, d, 255);
			data[y*PARTICLETEXTURESIZE+x][0] = (qbyte) d;
			data[y*PARTICLETEXTURESIZE+x][1] = (qbyte) d;
			data[y*PARTICLETEXTURESIZE+x][2] = (qbyte) d;
			data[y*PARTICLETEXTURESIZE+x][3] = (qbyte) d/2;
		}
	}
	ptritexture = R_LoadTexture32("ptritexture", PARTICLETEXTURESIZE, PARTICLETEXTURESIZE, data, IF_NOMIPMAP|IF_NOPICMIP|IF_NOPURGE|IF_INEXACT);
}

