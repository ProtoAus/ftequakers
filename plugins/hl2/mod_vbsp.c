/*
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
/*
	TODO:
		Lightmaps - skip ssbump stuff properly. currently extra lightstyles are screwed.
		Ent Lighting - leafs have some list of light 'cubes' that define lighting, allowing for ents to get backlit etc properly.
		Areaportals - the server 'needs' a way to specify areaportals on a per-player basis. for now the gamecode will have to explicitly force-open most of the portals in the game (map_noareas can be used as a workaround).
		Static Props - these are solid, but use the visible mesh for collisions instead of the special/simpler collision mesh. This makes it a bit easier to climb up them, which may be a gameplay issue.
		Detail Props - we don't attempt to handle these. They need manual batching or something (eg clutter-shader stuff). Their loss should not affect gameplay much as they can be disabled in HL2 too.
		Dynamic Lighting - r_dynamic not enabled.
		Realtime Lighting - screwed. Doesn't light all world surfaces for some reason.
		RBE(Bullet) - probably screwed.
		Skyboxes - doesn't handle the whole per-face skies nor weird hdr encoding.
		Fog - no fog here... this results in issues where the pvs provides distance culling.
		Load Times - materials are loaded on a single thread. this gets slow.
		Materials - all kinds of screwed.
		Portal2 Gels - we need to repurpose stainmap code or something.
		Refraction - this stuff is horribly expensive.
*/

#include "../plugin.h"
#include "quakedef.h"

//Source MASK_OPAQUE, before movement's contents remap drops MOVEABLE.
#define VBSP_MASK_LIGHTOPAQUE (0x00000001u|0x00000080u|0x00004000u)
//FTESurf Patch 799: a trace asking for the draw-only occluders too (VBSP_TraceVisual).  Only
//CSQC's glare traces set it (cl_sprites.qc SPR_CONTENTS_VISUAL); Source leaves 0x400 unused.
#define VBSP_CONTENTS_VISUAL 0x00000400u
//FTESurf Patch 879: in Patch 509's occluder tree only, a brush that blocks light but not sight: an
//OPAQUE-only brush with every side nodraw (toolsblocklight; vbsp textures.cpp:217-220). Narrower than
//Source's CONTENTS_IGNORE_NODRAW_OPAQUE (bspflags.h:49,122), which skips one with ANY nodraw side; see
//BACKLOG. World-light traces ask for it, water-visibility traces do not.
#define VBSP_CONTENTS_LIGHTONLY 0x00000800u
#ifdef HAVE_CLIENT
#include "glquake.h"
#endif
#include "prop_screen_fade.h"
#include "com_mesh.h"
#include "com_bih.h"
#include "LzmaDec.h"	//nettest: Strata Source (BSP v25) + newer Valve maps LZMA-compress individual lumps
#include <float.h>
extern qboolean hl2_bodyparts;	//FTESurf Patch 1440 (mod_hl2.c): model_t's bodypart arrays exist

static plugfsfuncs_t		*filefuncs;
static plugmodfuncs_t		*modfuncs;
static plugthreadfuncs_t	*threadfuncs;
static plugparallelfuncs_t	*parallelfuncs;	//FTESurf Patch 2719: NULL on an older exe
static plugasyncfuncs_t	*asyncfuncs;	//FTESurf Patch 2737: likewise
static plugloadingfuncs_t	*loadingfuncs;	//FTESurf Patch 1259: NULL before engine 1259 and on servers
static plugmapmaterials_t	*mapmaterials;	//FTESurf Patch 2341: absent on older engines and servers
static plugmapreadyfuncs_t	*mapreadyfuncs;	//FTESurf Patch 2232: NULL before engine 2232, on servers and off OpenGL
#define VBSP_LoadingPump() do { if (loadingfuncs) loadingfuncs->Pump(); } while (0)

#define Q_strncpyz Q_strlcpy
float VectorNormalize2(const vec3_t in,vec3_t out) {float l = sqrt(DotProduct(in,in)); if (l) l = 1.0/l; VectorScale(in,l,out); return l;}
#define VectorNormalize(v) VectorNormalize2(v,v)
fte_inlinebody float M_LinearToSRGB(float x, float mag);
fte_inlinebody float M_SRGBToLinear(float x, float mag);	//FTESurf Patch 163
vec3_t vec3_origin;
static refdef_t *refdef;

static vec3_t modelorg;
static qbyte *frustumvis;
static int vbsp_nodemask, vbsp_nodesequence; // P2584: current view's field in the node and leaf marks
static int vbsp_surfsequence; //so we don't draw the same surface if its found multiple ways

//FTESurf Build 8: how much of the world walk the AREA test is throwing away.
//Reset per frame in VBSP_PrepareFrame, reported when the camera changes area.
//The leaf-vis and frustum tests have already passed by the time these count,
//so areakill is the geometry that vis WOULD have drawn and areas removed --
//which is the only number that says whether area culling is costing anything.
static int vbsp_leaf_invis, vbsp_leaf_areakill;
/* FTESurf Patch 273: what the marking loop actually touched, so the cluster-bucket
   claim is a measurement and not an assertion.  marks = calls that ran the loop
   (i.e. cache misses); markleaves = leaves visited across them. */
static int vbsp_mark_runs, vbsp_mark_leaves;

r_qrenderer_t qrenderer = QR_OPENGL;

#define	MAX_VBSP_AREAS		MAX_Q2MAP_AREAS
#define SURF_OFFNODE		SURF_DRAWBACKGROUND	//might as well just reuse that.

static cvar_t *hl2_novis;
static cvar_t *hl2_clipflags;	//FTESurf Patch 831
static cvar_t *hl2_unvisedcull;	//FTESurf Patch 2172
static cvar_t *hl2_visdebug;	//Opt-in area/leaf-walk statistics, not visibility behavior.
static cvar_t *hl2_pvscache;	//FTESurf Patch 273: memoise the headnode descent
static cvar_t *hl2_pvsmemo;		//FTESurf Patch 1261: keep each level's prop and displacement PVS verdicts
static cvar_t *hl2_occlusion;	//FTESurf Patch 2819: func_occluder
static cvar_t *hl2_propcand;	//FTESurf Patch 1889: the eye's slack for a view's static-prop candidate list (0 = walk all)
static cvar_t *hl2_displacement_scale;
static cvar_t *hl2_favour_ldr;
static cvar_t *hl2_lumpretire;	//FTESurf Patch 298
static cvar_t *hl2_lightcache;	//FTESurf Patch 2952
static cvar_t *hl2_lightmap_repack;	//FTESurf Patch 281: see VBSP_RepackLighting
static cvar_t *hl2_bumpstride;	//FTESurf Patch 268 D1: tag surfaces with their per-style luxel-set stride, see VBSP_ProbeLightmapStride
static cvar_t *hl2_rnm;	//FTESurf Patch 1264: bumped faces lit by their basis maps, see VBSP_BuildRNM
static cvar_t *hl2_ldrlight;	//P2883: maps with no HDR light lit as Source's LDR path does (#LDRLIGHT, VBSP_RNMJob)
static cvar_t *hl2_sunpage;	//FTESurf Patch 1781: Strata's baked direct-sun page, see VBSP_BuildSunPage
static cvar_t *hl2_dispnormals;	//FTESurf Patch 1781: displacement normals/tangents from the displaced grid, see VBSP_BuildSurfMesh
static cvar_t *map_noareas;
static cvar_t *map_autoopenportals;
static cvar_t *hl2_areaportals;		//FTESurf Build 8
static cvar_t *hl2_3dskyleaf;		//FTESurf Patch 880
static cvar_t *hl2_contents_remap;
cvar_t *hl2_propcollision;	//FTESurf Build 8: shared with mod_hl2.c, which picks the model's collision shape from it
cvar_t *hl2_propcollision_nophy;	//FTESurf Patch 262: likewise -- "no .phy" means non-solid, not "use the render mesh"

//FTESurf Build 8: the .phy collision-hull census, filled in by mod_phy.c as
//models load and reported with the static-prop counts below.
//FTESurf Build 10: mat_vmt.c's counters and the two cvars that drive them.
extern int vmt_stat_water, vmt_stat_refract, vmt_stat_translucent;
extern int vmt_stat_missing;
#define VMT_MISSING_LIST 256	//FTESurf Patch 174/231, must match mat_vmt.c
#define VMT_MISSING_SHOW 10		//FTESurf Patch 231 (24), Patch 1625 (Lex, 20 Nov: ten): how many the warning prints; `hl2_missing` prints the rest
static int vmt_census_atload;	//FTESurf Patch 231: the count as of the load-time warning, see there
static int vmt_unparsed_atload;
//FTESurf Patch 233: what each of those names IS, worked out once while the world model is
//in hand and kept so `hl2_missing` can print it later without one.  See VBSP_MissReason.
static char vmt_miss_reason[VMT_MISSING_LIST][72];
static qboolean vmt_miss_seen[VMT_MISSING_LIST];	//FTESurf Patch 1625: VBSP_MissReason's answer, for the visible-first print order
static int vmt_miss_reasons;
//...and how many of them are on something the player can end up looking at.  Published as
//hl2_unresolved_visible, which is what decides whether the HUD banner is worth drawing.
static int vmt_miss_visible;
static qboolean vmt_miss_quiet;	//FTESurf Patch 1560: every load-time miss is listed in scripts/unshipped.txt
extern char vmt_stat_missing_name[VMT_MISSING_LIST][MAX_QPATH];
extern int vmt_stat_unparsed;	//FTESurf Patch 181, found but would not parse -- a different fault
extern char vmt_stat_unparsed_name[VMT_MISSING_LIST][MAX_QPATH];
extern char vmt_stat_unparsed_include[VMT_MISSING_LIST][MAX_QPATH];
void Mat_VMT_ResetStats (void);
extern qboolean vmt_hdrmap;	//FTESurf Patch 2308, mat_vmt.c
extern qboolean vmt_ldrprobes;	//P2402: baked probes with LDR lighting (not unlit or cubemapdefault)
extern qboolean vmt_ldrlight;	//P2883
int Mat_VMT_ReportUnsupported(void);
extern cvar_t *hl2_water, *hl2_waterlod, *hl2_refract, *hl2_translucent;
cvar_t *vk_source_effects_active;
cvar_t *r_source_fullfx_active;	//FTESurf Patch 2284: NULL on an engine before it
extern cvar_t *hl2_animated;	//FTESurf Patch 195, owned by mat_vmt.c like the rest
extern cvar_t *hl2_vertexcolor;	//FTESurf Patch 232, likewise
extern cvar_t *hl2_decallit;	//FTESurf Patch 236's kill switch, added by 238
extern cvar_t *hl2_vmtkeys;		//FTESurf Patch 250, same ownership
extern cvar_t *hl2_emissive;	//FTESurf Patch 250, the $emissiveblend pass
extern cvar_t *hl2_seamless;	//FTESurf Patch 251, $seamless_scale triplanar projection
extern cvar_t *hl2_bumpmap2;	//FTESurf Patch 251, the second normal map
extern int vmt_stat_seamless, vmt_stat_bumpmap2;	//FTESurf Patch 251
extern int vmt_stat_animated, vmt_stat_animunlit;	//FTESurf Patch 195, 253
extern cvar_t *hl2_imposter;	//FTESurf Patch 263, WindowImposter
extern cvar_t *hl2_twotexture;	//FTESurf, UnlitTwoTexture's second layer
extern cvar_t *hl2_twoframes;	//FTESurf Patch 286, and its flipbook
extern int vmt_stat_twotexture, vmt_stat_proxfade, vmt_stat_proxframe;	//FTESurf
extern int vmt_stat_twoframes, vmt_stat_twoframesdecl;	//FTESurf Patch 286
extern int vmt_stat_imposter;
extern int vmt_stat_hdrenvmap;	//FTESurf Patch 264
extern int vmt_stat_ignorez;	//FTESurf Patch 290
extern int vmt_stat_addprog, vmt_stat_addpass, vmt_stat_unlitprog;	//FTESurf Patch 300, 1213
extern cvar_t *hl2_additivefog;	//FTESurf Patch 300
extern cvar_t *hl2_unlitprogram;	//FTESurf Patch 1213
extern int vmt_stat_unknown;	//FTESurf Patch 263, materials whose shader class is unimplemented
extern char vmt_stat_unknown_name[4][64];
extern char vmt_stat_waterargs[];	//Water program diagnostics (owned by mat_vmt.c)
//FTESurf Patch 254: the water material's own fog, for the engine's FOGTYPE_WATER slot.
extern char  vmt_stat_waterfog[64];
extern float vmt_stat_waterfogstart, vmt_stat_waterfogend;
extern int   vmt_stat_waterfog_set;
void Mat_VMT_KeyCensus_f (void);
void Mat_VMT_SprAnim_f (void);	//FTESurf Patch 1035
/*
FTESurf Patch 233: the $bottommaterial link mat_vmt.c now keeps, and the two operations
this file performs on the census with it.  See VMT_BottomRecord in mat_vmt.c for what the
link is and why a name rule could not have produced it.
*/
const char *Mat_VMT_BottomParent(const char *name);
int Mat_VMT_UnderwaterOverlay(const char *material, char *out, size_t outsize);	//FTESurf Patch 1013
qboolean Mat_VMT_OverlayScript(const char *overlay, char *script, size_t size);
qboolean Mat_VMT_CensusMissing(const char *name);
void Mat_VMT_CensusForget(const char *name);
void Mat_VMT_MapColoursReset(void);	//FTESurf Patch 1548
void Mat_VMT_MapColour(const char *name, const float *refl, qboolean warp);
void Mat_VMT_SetMap(const char *modname);	//FTESurf Patch 1560: scripts/unshipped.txt's map key
qboolean Mat_VMT_UnshippedLoaded(void);
qboolean Mat_VMT_Unshipped(const char *name);
static cvar_t *hl2_bottommaterial;
static cvar_t *hl2_missinggrid;	//FTESurf Patch 780
cvar_t *hl2_missingtint;	//FTESurf Patch 1191; Patch 1548: mat_vmt.c reads it too
cvar_t *hl2_missingpattern, *hl2_missingpattern_size;	//FTESurf Patch 1824, mat_vmt.c reads the first
static cvar_t *hl2_lt_blend, *hl2_lt_illumpos;	//FTESurf Patch 780, read by VBSP_LeafAmbientCube / VBSP_PropSamplePoint
cvar_t *hl2_skinfallback;		//FTESurf Patch 234: read by Mod_LoadHL2Model in mod_hl2.c, registered here with the rest
extern cvar_t *hl2_dither_alpha, *hl2_bumpmap, *hl2_envmap;	//FTESurf Build 13, all owned by mat_vmt.c
extern cvar_t *hl2_envcubemap, *hl2_envmap_source;	//FTESurf Patch 268 B, likewise
extern cvar_t *hl2_cubelight, *hl2_bumpgreenfix;	//FTESurf Patch 268 C, likewise
extern cvar_t *hl2_dither_force;	//FTESurf Patch 174, likewise
cvar_t *hl2_texdiag;	//FTESurf build 11: the engine's r_texdiag, borrowed -- see VBSP_GenerateMaterials.
							//Patch 239 dropped `static`: img_vtf.c reports the per-file image format under it.
static cvar_t *hl2_propdist;	//FTESurf Patch 193: default draw distance for props that declare no fade -- see VBSP_PrepareFrame.
static cvar_t *vbsp_vk_prop_shadows;
static cvar_t *vbsp_r_shadows, *vbsp_r_shadows_distance, *vbsp_r_shadows_cascades, *vbsp_r_shadows_cascade_dist, *vbsp_r_shadows_slots, *vbsp_r_shadows_sunfloor, *vbsp_r_shadows_sunlm, *vbsp_r_shadows_worldcast, *vbsp_r_shadows_active, *vbsp_vk_source_effects_active;	//FTESurf Patch 1760/1762: the engine's
static cvar_t *vbsp_r_shadows_mapsun, *vbsp_r_shadows_cascade_worlddist, *vbsp_r_shadows_sundir;	//FTESurf Patch 2470
static cvar_t *hl2_detail;	//FTESurf Patch 1038: detail props (grass) -- see VBSP_DetailBuild.
static cvar_t *hl2_detail_dist;	//FTESurf Patch 2308: their draw distance as a multiple of Source's (vmt/detail reads it too)
cvar_t *hl2_rigidprops;			//FTESurf Patch 230: read by Mod_LoadHL2Model in mod_hl2.c, registered here with the rest.

extern volatile int phy_stat_hull, phy_stat_nofile, phy_stat_jointed;
extern volatile int phy_stat_rejected, phy_stat_bbox, phy_stat_tris;
extern volatile int phy_stat_tris_outward, phy_stat_tris_inverted;	//FTESurf Patch 317
void Mod_PHY_ResetStats (void);
qboolean Mod_PHY_ConvexPieces (model_t *mod, plugfsfuncs_t *phy_filefuncs,
                               plugmodfuncs_t *phy_modfuncs, vecV_t **xyz,
                               index_t **idx, size_t **ledgestart, size_t *numledges,
                               int fixed, qboolean *wrapped);	//FTESurf Patch 764, 888
qboolean Mod_PHY_ConvexPiecesWound (model_t *mod, plugfsfuncs_t *phy_filefuncs,
                                    plugmodfuncs_t *phy_modfuncs, vecV_t **xyz,
                                    index_t **idx, size_t **ledgestart, size_t *numledges,
                                    int fixed, int winding, qboolean *wrapped);	//FTESurf Patch 2150
qboolean Mod_PHY_SolidPieces (const qbyte *solid, size_t len, vecV_t **xyz, index_t **idx,
                              size_t **ledgestart, size_t *numledges, int **ledgedata);	//FTESurf Patch 1713
extern volatile int phy_stat_unwrapped;	//FTESurf Patch 888
cvar_t *hl2_phywinding;	//FTESurf Patch 317: read by Mod_LoadHL2Model in mod_hl2.c, registered here beside hl2_dispwinding
/*FTESurf Patch 318 -- see the essay above VBSP_AddBrushBevels.  Up here because
  VBSP_LoadBrushes resets the counters and sits well above the generator. */
static cvar_t *hl2_brushbevels;
static volatile int vbsp_stat_bevelbrushes;	//brushes that gained at least one plane
static volatile int vbsp_stat_bevelplanes;	//planes added in total
static volatile int vbsp_stat_bevelfull;	//brushes left alone for want of room
static cvar_t *hl2_dispcollision;
static cvar_t *hl2_dispflags;	//FTESurf Patch 250
static cvar_t *hl2_dispwinding;	//FTESurf Patch 256
cvar_t *hl2_hidetools;	//FTESurf: shared with mat_vmt.c
static cvar_t *hl2_overlays;	//FTESurf: LUMP_OVERLAYS -> info_overlay entity synthesis
static cvar_t *hl2_cubemaps;		//FTESurf Build 13: env_cubemap, see VBSP_LoadCubemaps
static cvar_t *hl2_cubemaps_unbuilt;	//FTESurf Patch 2320: set per map; the vmt shaders read it with hl2_envmap_unbuilt
static cvar_t *hl2_envmap_unbuilt;
static cvar_t *hl2_lt_baked;		//FTESurf Patch 163: sp_N.vhv static prop lighting, see VBSP_LoadPropBakedLight
static cvar_t *hl2_lt_baked_vc;		//FTESurf Patch 259: the live on/off for the per-vertex half of it
static int vbsp_vc_live = -1;		//...as last applied, so a change can invalidate the cached lighting solve
static model_t *vbsp_vc_mod;		//...and which map that was for
static int cube_stat_count, cube_stat_missing, cube_stat_default, cube_stat_hdr;

char *Q_strlwr(char *s)
{
	char *ret=s;
	while(*s)
	{
		if (*s >= 'A' && *s <= 'Z')
			*s=*s-'A'+'a';
		s++;
	}

	return ret;
}

void AddPointToBounds (const vec3_t v, vec3_t mins, vec3_t maxs)
{
	int		i;
	vec_t	val;

	for (i=0 ; i<3 ; i++)
	{
		val = v[i];
		if (val < mins[i])
			mins[i] = val;
		if (val > maxs[i])
			maxs[i] = val;
	}
}

void ClearBounds (vec3_t mins, vec3_t maxs)
{
	mins[0] = mins[1] = mins[2] = FLT_MAX;
	maxs[0] = maxs[1] = maxs[2] = -FLT_MAX;
}


/*
==================
BoxOnPlaneSide

Returns 1, 2, or 1 + 2
==================
*/
int VARGS BoxOnPlaneSide (const vec3_t emins, const vec3_t emaxs, const mplane_t *p)
{
	float	dist1, dist2;
	int		sides;

// general case
	switch (p->signbits)
	{
	default:
	case 0:
dist1 = p->normal[0]*emaxs[0] + p->normal[1]*emaxs[1] + p->normal[2]*emaxs[2];
dist2 = p->normal[0]*emins[0] + p->normal[1]*emins[1] + p->normal[2]*emins[2];
		break;
	case 1:
dist1 = p->normal[0]*emins[0] + p->normal[1]*emaxs[1] + p->normal[2]*emaxs[2];
dist2 = p->normal[0]*emaxs[0] + p->normal[1]*emins[1] + p->normal[2]*emins[2];
		break;
	case 2:
dist1 = p->normal[0]*emaxs[0] + p->normal[1]*emins[1] + p->normal[2]*emaxs[2];
dist2 = p->normal[0]*emins[0] + p->normal[1]*emaxs[1] + p->normal[2]*emins[2];
		break;
	case 3:
dist1 = p->normal[0]*emins[0] + p->normal[1]*emins[1] + p->normal[2]*emaxs[2];
dist2 = p->normal[0]*emaxs[0] + p->normal[1]*emaxs[1] + p->normal[2]*emins[2];
		break;
	case 4:
dist1 = p->normal[0]*emaxs[0] + p->normal[1]*emaxs[1] + p->normal[2]*emins[2];
dist2 = p->normal[0]*emins[0] + p->normal[1]*emins[1] + p->normal[2]*emaxs[2];
		break;
	case 5:
dist1 = p->normal[0]*emins[0] + p->normal[1]*emaxs[1] + p->normal[2]*emins[2];
dist2 = p->normal[0]*emaxs[0] + p->normal[1]*emins[1] + p->normal[2]*emaxs[2];
		break;
	case 6:
dist1 = p->normal[0]*emaxs[0] + p->normal[1]*emins[1] + p->normal[2]*emins[2];
dist2 = p->normal[0]*emins[0] + p->normal[1]*emaxs[1] + p->normal[2]*emaxs[2];
		break;
	case 7:
dist1 = p->normal[0]*emins[0] + p->normal[1]*emins[1] + p->normal[2]*emins[2];
dist2 = p->normal[0]*emaxs[0] + p->normal[1]*emaxs[1] + p->normal[2]*emaxs[2];
		break;
	}

	sides = 0;
	if (dist1 >= p->dist)
		sides = 1;
	if (dist2 < p->dist)
		sides |= 2;

	return sides;
}


#define Host_Error Sys_Errorf

enum hllumps_e
{	//note how this order matches q1 so well...
	//and yet the format is disturbingly similar to q2... huh... :P
	VLUMP_ENTITIES		= LUMP_ENTITIES,
	VLUMP_PLANES		= LUMP_PLANES,
	VLUMP_TEXTURES		= LUMP_TEXTURES,
	VLUMP_VERTEXES		= LUMP_VERTEXES,
	VLUMP_VISIBILITY	= LUMP_VISIBILITY,
	VLUMP_NODES			= LUMP_NODES,
	VLUMP_TEXINFO		= LUMP_TEXINFO,
	VLUMP_FACES_LDR		= LUMP_FACES,
	VLUMP_LIGHTING_LDR	= LUMP_LIGHTING,
	VLUMP_OCCLUSION		= 9,	//FTESurf Patch 2819: func_occluder (vbsp_occluders.h)
	VLUMP_LEAFS			= LUMP_LEAFS,
//	VLUMP_FOO			= 11,//LUMP_MARKSURFACES
	VLUMP_EDGES			= LUMP_EDGES,
	VLUMP_SURFEDGES		= LUMP_SURFEDGES,
	VLUMP_MODELS		= LUMP_MODELS,
	VLUMP_WORLDLIGHTS_LDR = 15,	//FTESurf Patch 302: vlightrec_t[], the direct lights VRAD used. See VBSP_LoadWorldLights.
	VLUMP_LEAFFACES		= 16,
	VLUMP_LEAFBRUSHES	= 17,
	VLUMP_BRUSHES		= 18,
	VLUMP_BRUSHSIDES	= 19,
	VLUMP_AREAS			= 20,
	VLUMP_AREAPORTALS	= 21,
//	VLUMP_FOO			= 22,
//	VLUMP_FOO			= 23,
//	VLUMP_FOO			= 24,
//	VLUMP_FOO			= 25,
	VLUMP_DISP_INFO		= 26,
//	VLUMP_FOO			= 27,
//	VLUMP_FOO			= 28,
	VLUMP_PHYSCOLLIDE	= 29,	//FTESurf Patch 1713: the models' vcollides (VBSP_VPhysSolids)
	VLUMP_VERTNORMALS	= 30,	//FTESurf Patch 1023: VRAD's smoothed vertex normals...
	VLUMP_VERTNORMALINDICES = 31,	//...one index per face vertex, faces in lump order
	VLUMP_DISP_LMALPHA	= 32,
	VLUMP_DISP_VERTS	= 33,
	VLUMP_DISP_LMCOORDS	= 34,
	VLUMP_GAMELUMP		= 35,
	VLUMP_LEAFWATERDATA	= 36,	//FTESurf Patch 1013: dleafwaterdata_t, a water volume's surface texinfo
//	VLUMP_FOO			= 37,
//	VLUMP_FOO			= 38,
//	VLUMP_FOO			= 39,

	VLUMP_ZIPFILE		= 40,
	VLUMP_AREAPORTALVERTS = 41,
	VLUMP_CUBEMAPS		= 42,	//FTESurf Build 13: env_cubemap origins + face size
	VLUMP_STRINGDATA	= 43,
	VLUMP_STRINGOFFSETS	= 44,
	VLUMP_OVERLAYS		= 45,	//FTESurf: baked info_overlay decals. See VBSP_LoadEntities.
//	VLUMP_FOO			= 46,
//	VLUMP_FOO			= 47,
	VLUMP_DISP_TRIFLAGS	= 48,
//	VLUMP_FOO			= 49,
//	VLUMP_FOO			= 50,
	VLUMP_LEAFLIGHTI_HDR= 51,	//indexes into VLUMP_LEAFLIGHTV_HDR, two shorts per leaf.
	VLUMP_LEAFLIGHTI_LDR= 52,
	VLUMP_LIGHTING_HDR	= 53,
	VLUMP_WORLDLIGHTS_HDR = 54,	//FTESurf Patch 302
	VLUMP_LEAFLIGHTV_HDR= 55,
	VLUMP_LEAFLIGHTV_LDR= 56,
//	VLUMP_FOO			= 57,
	VLUMP_FACES_HDR		= 58,
//	VLUMP_FOO			= 59,
//	VLUMP_FOO			= 60,
//	VLUMP_FOO			= 61,
//	VLUMP_FOO			= 62,
//	VLUMP_FOO			= 63,
	HL2_MAXLUMPS 		= 64
};
typedef struct {
	unsigned int fileofs;
	unsigned int filelen;
	unsigned int version;
	unsigned int fourcc;
} vlump_t;
typedef struct {
	unsigned int magic;
	unsigned int version;
	vlump_t lumps[HL2_MAXLUMPS];
} dvbspheader_t;

typedef struct
{
	int		numareaportals;
	int		firstareaportal;
} carea_t;
typedef struct
{
	int		floodnum;			// if two areas have equal floodnums, they are connected
	int		floodvalid;			// flags the area as having been visited (sequence numbers matching prv->floodvalid)
} careaflood_t;
typedef struct cmodel_s
{
	vec3_t		mins, maxs;
	vec3_t		origin;		// for sounds or lights
	mnode_t		*headnode;
	mleaf_t		*headleaf;
	int		numsurfaces;
	int		firstsurface;

	int firstbrush;
	int num_brushes;
} cmodel_t;
typedef struct dispinfo_s
{
    struct msurface_s *surf;
    vec3_t aamin;
    vec3_t aamax;
    pvscache_t pvs; //which pvs clusters this displacement is visible in...
    //FTESurf Patch 1626: when pvs overflowed (num_leafs -1), every cluster and real area its box reaches. NULL otherwise.
    unsigned int *pvsclusters, numpvsclusters;
    int *pvsareas;
    unsigned int numpvsareas;
    unsigned int contents;
    unsigned int collflags;	//FTESurf Patch 250: DISPSURF_* -- the mapper's per-displacement collision opt-out.
    qboolean lightopaque;	//Source MASK_OPAQUE, independent of movement flags/remapping.
    unsigned int width;
    unsigned int height;
    vecV_t *xyz;    //(width+1)*(height+1)
    index_t *idx;   //width*height*6;
    index_t *cidx;  //FTESurf Patch 256: the same triangles for COLLISION, wound outward.
                    //Aliases idx unless the parent face is SURF_PLANEBACK; see the essay
                    //above VBSP_LoadDisplacements' winding block.  Never handed to a mesh.
    size_t numindexes;
    struct dispvert_s
    {
        vec3_t norm;
        vec2_t st;
        float alpha;
    } *verts;
    //unsigned short *flags;
} dispinfo_t;

//FTESurf Patch 1038: one cell of detail props -- a rigid mesh model, the box it can reach, and the
//entity submitted for it (its pvscache holds the leaves that box touches).
typedef struct detailcell_s
{
	vec3_t mins, maxs;
	entity_t ent;
	char tag[32];	//the content tag its entry holds: another map's build into the entry changes it
} detailcell_t;

typedef struct vbspinfo_s
{
	/*
	FTESurf Patch 273 -- ONE VIS CACHE PER RECURSION LEVEL.

	This was a single slot, and on any map with a sky_camera two views want it
	every frame: the player's (recurse 0) and the 3D skybox's (recurse 1).  They
	evicted each other, so NEITHER ever hit and the leaf-marking loop ran twice a
	frame standing still.  Patch 271 had to poison the slot after a recursed view
	precisely because the ONE visbuf was shared -- its own essay says so:
	"prv->vcache.visbuf is one buffer shared by every recursion level, so a
	recursed view necessarily overwrites what the main view computed".

	Giving each level its own buffer removes the hazard at the root instead of
	working around it: the poison is no longer needed, both views cache, and the
	buffers become STABLE and DISTINCT -- which is also what lets the headnode
	memo below tell the two views apart by pointer.
	*/
	struct
	{
		qbyte *vis;
		pvsbuffer_t visbuf;
		int viewcluster[2];
		//FTESurf Patch 1261 (VBSP_PVSMemo): the static props' then the displacements' PVS/area answers against
		//this vis, 0 unknown or 1 + vbsp_pvs_why, while the view's vis, clusters, area, area connections
		//(floodvalid) and map_noareas are the ones they were taken for
		qbyte *memo;
		const qbyte *memovis;
		int memocluster[2], memoarea, memoflood, memonoareas;
		unsigned int memogen;	//FTESurf Patch 1889: counts the memo's resets, so a prop candidate list knows its answers stand
	} vcache[R_MAX_RECURSE];
	struct
	{
		qbyte *row;
		int stamp;
	} marks[4]; // P2584: main, nested, two alternating forced views
	unsigned int lastforced;

	/*
	FTESurf Patch 273 -- leaves bucketed by cluster, so VBSP_MarkLeaves walks the
	VISIBLE clusters instead of every leaf in the map.  See the essay above the
	marking loop.  Built once at the tail of VBSP_LoadLeafs, allocated from
	mod->memgroup so it is freed with the model and needs no teardown.

	clusterfirstleaf == NULL means "not built", and every consumer keeps its
	original whole-map loop as the fallback.  Strictly additive by design: if the
	precompute is ever wrong, the old path is one branch away.
	*/
	struct vbspnodeclusters_s
	{
		int first, last;		//the lowest and highest cluster under the node; last -1: none
		qboolean all;			//every cluster between them is under it too
	} *nodeclusters;			//FTESurf Patch 2735: [numnodes], VBSP_NodeVisible
	unsigned int	*clusterfirstleaf;	//[numclusters+1], prefix offsets into clusterleafs
	unsigned int	*clusterleafs;		//[numclusteredleafs] leaf indices, cluster-major
	unsigned int	numclusteredleafs;

	int				numbrushsides;
	q2cbrushside_t *brushsides;

	q2mapsurface_t	*surfaces;
	dispinfo_t		**surfdisp;
	vec3_t			*vertnormals;		//FTESurf Patch 1023, VBSP_LoadVertNormals
	unsigned int	*vertnormalidx;
	unsigned int	*surfvn;			//[numsurfaces] first vertnormalidx entry; NULL: plane normals
	unsigned short	**surfprimidx;		//Patch 1559: [numsurfprims] vbsp's crack-free triangle list, or NULL: a fan
	int				numsurfprims;

	int				numleafbrushes;
	q2cbrush_t		**leafbrushes;

	int				numcmodels;
	cmodel_t		*cmodels;

	int				numbrushes;
	q2cbrush_t		*brushes;
	q2cbrush_t		**brushfarfix;	//FTESurf Patch 1748: [numbrushes], VBSP_FarBrushFix's; NULL = the exe predates mover 16
	qboolean		*brushlightopaque;
	qboolean		*brushvisopaque;	//FTESurf Patch 879: ...and hides what is behind it (VBSP_CONTENTS_LIGHTONLY)
	model_t			*wl_trace_model;	//unregistered world-only light BIH; map-owned
	struct vbsp_lightwall *lightwalls;
	struct vbsp_lightindex *lightindex;
	int numlightwalls;
	unsigned int lightwall_checks, lightwall_misses;
#ifdef HAVE_CLIENT
	struct vbsp_srcsample *srcsamples;
	qboolean srcwide;
	unsigned int src_hits, src_misses, src_bad;
#endif
	model_t			*vis_trace_model;	//FTESurf Patch 799: draw-only occluders, built on first request
	qboolean		vis_built;
	qboolean		wl_tried;	//FTESurf Patch 879: the occluder tree was built, or asked for once
	qboolean		wl_requested;	//...and the renderer has asked for it (logged once)
	struct bihtransform_s *vis_tr;		//per prop, from its own entity (not staticprops[].transform)
	qboolean		(*vis_basetrace)(struct model_s *model, int hulloverride, const framestate_t *framestate, const vec3_t axis[3], const vec3_t p1, const vec3_t p2, const vec3_t mins, const vec3_t maxs, qboolean capsule, unsigned int against, struct trace_s *trace);

	int				numvisibility;
	q2dvis_t		*vis;
	qbyte			*phscalced;

	struct vbsptexinfo_s
	{
		vec4_t lmvecs[2];
		qboolean bumped;	//FTESurf Patch 268 D1: SURF_BUMPLIGHT -- VRAD wrote NUM_BUMP_VECTS+1 = 4 luxel sets per lightstyle for this face
		float missingtile;	//FTESurf Patch 780: material did not resolve; world units per checker tile (0 = texinfo scale)
		vec3_t reflect;		//FTESurf Patch 1191: dtexdata reflectivity (linear albedo VBSP read from the VTF); -1 = none or 0x0 texdata
		float misspattern;	//FTESurf Patch 1824: the material is a missing texture's relief pattern; world units per tile (0 = texinfo scale)
	} *texinfo;

	qbyte			*leafflags;			//FTESurf Patch 880: dleaf_t's flags (LEAF_FLAGS_SKY 0x01, SKY2D 0x04), [numleafs]
	int				*leafwater;			//FTESurf Patch 1013: dleaf_t's leafwaterid, [numleafs], -1 = no water volume
	char			(*wateroverlay)[MAX_QPATH+16];	//...per volume: "none" or ftesurf/uw/<overlay> (VBSP_LoadLeafWater)
	int				numwater;
	int				numareas;
	qboolean		area0only;			//FTESurf Patch 2179: no leaf is in any area but 0 (VBSP_LoadLeafs)
	int				floodvalid;
	int				lastreportedarea;	//FTESurf Build 8: edge-detects the area print in VBSP_PrepareFrame
	char			*asset_report;		// P2406: immutable load snapshot, owned by this world
	cvar_t			*asset_models;
	int				asset_revision;
	int				areastatframes;		//...and one-shots the area-cull cost report
	int				markstatframes;		//FTESurf Patch 273: REPEATING window for the mark census
	double			nextareareport;		//...and rate-limits it on an area boundary
	careaflood_t	areaflood[MAX_VBSP_AREAS];
	//areas have a list of portals that open into other areas.
	carea_t			*areas;	//indexes into q2areaportals for flooding
	size_t			numareaportals;
	q2dareaportal_t	*areaportals;

	//and this is the state that is actually changed. booleans.
	qbyte			portalopen[MAX_Q2MAP_AREAPORTALS];	//memset will work if it's a qbyte, really it should be a qboolean
	mplane_t		**portalplane;
	qbyte			portalquerying[MAX_Q2MAP_AREAPORTALS];
	mesh_t			*portalpoly;		//[numq2areaportals]
	int				*occlusionqueries; //[numq2areaportals]

	struct mleaflight_s
	{
		struct leaflightpoint_s
		{
			vec3_t rgb[6];
			qbyte x, y, z;
		} *point;
		int count;
	} *leaflight;

	/*
	FTESurf Patch 302 -- THE HALF OF SOURCE'S LIGHT CACHE WE NEVER IMPLEMENTED.

	The leaf ambient cube above is BOUNCE ONLY.  VRAD puts a light into it only
	when the light carries DWL_FLAGS_INAMBIENTCUBE, which IsLeafAmbientSurfaceLight
	(utils/vrad/leaf_ambient_lighting.cpp:183-198) grants only to dim, unstyled
	emit_surface lights -- on surf_tensor2 that is 0 of 603.  Source makes up the
	difference at runtime: a static prop with no .vhv bake is lit by the light
	cache, which is the ambient cube PLUS the direct contribution of every nearby
	worldlight.  We had only the first half, so every .vhv-less prop on every map
	drew at roughly a fifth of its Source brightness.

	Measured, on the prop in Lex's surf_tensor2 save012 screenshot pair
	(models/props/surf/tensor2/stage2_detail02.mdl): the block renders at 0.40x
	the side wall beside it where CS:S renders it at 1.02x, while every other
	surface in the same frame matches CS:S to within 5%.  Summing these lights
	offline predicts a 4.44/4.66/4.77 boost; the screenshots demand 4.53/4.95/5.90.

	Kept per map, filtered at load to the set that can contribute statically.
	*/
	struct vworldlight_s
	{
		vec3_t	origin;
		vec3_t	intensity;
		vec3_t	normal;			//emitting surface's normal, or the spot axis
		int		cluster;
		int		type;			//emittype_t, already filtered to 0/1/2
		float	stopdot;		//start of a spotlight's penumbra
		float	stopdot2;		//end of it
		float	exponent;
		float	radius;			//hard cutoff, 0 = none
		float	constant_attn, linear_attn, quadratic_attn;
	} *worldlights;
	size_t		numworldlights;
	//FTESurf Patch 2162: Strata light_rt with no direct light and dynamic specular only (worldlights v2, mode bits in
	//kind), kept apart from worldlights[]: Strata draws them unshadowed, so no PVS or occlusion test applies.  Baked as a
	//broad fill (VBSP_StrataFill*) instead of drawn as realtime passes.
	struct vstratafill_s
	{
		vec3_t	origin, intensity, normal;
		float	stopdot, stopdot2, constant_attn, linear_attn, quadratic_attn;
		qboolean spot;
	} *strfill;
	size_t		numstrfill;
	qboolean	strbake;	//FTESurf Patch 2171: baked here, as the renderer does not sum them per pixel (r_strata_inpass)
	qboolean	strinpass;	//the renderer sums them per pixel
	qboolean	strblack;	//the map's own lightmap is entirely black (VBSP_StrataFillLightmap): the ambient applies
	//FTESurf Patch 1722: the map's emit_skylight, kept out of worldlights[]: it reaches a point only by a trace that
	//ends on sky (VBSP_SunVisible), Source's light-cache rule for it
	qboolean	sun_have;
	vec3_t		sun_normal, sun_intensity;
	//Suppressed for exactly one population: props whose .vhv bake already
	//contains VRAD's direct light.  Set around the HL2_CalcModelLighting call in
	//the prop loop, never anywhere else.  See the essay there.
	qboolean	wl_suppress;
	int			bspversion;	//FTESurf Patch 1780: the header's (25: Strata, whose .vhv alpha is the direct sun)
	/*
	FTESurf Patch 304: enabled for exactly one population -- static props, which
	are the only models guaranteed to render through plugins/hl2/glsl/vmt/
	vertexlit.glsl and therefore the only ones that get the matching HALF-lambert
	ramp.  Set around the same HL2_CalcModelLighting call wl_suppress is.

	Note the OPPOSITE sense to wl_suppress, and it is not an inconsistency.  Patch
	302's term is consumer-agnostic: it is simply more light in the cube, and a
	player model wants it as much as a prop does.  This one is a
	RE-PARAMETERISATION of the same cube into the shader's two slots, and it is
	only correct against the half-lambert ramp.  A consumer that reads these
	fields with a plain lambert -- anything on engine/shaders/glsl/defaultskin.glsl
	-- must keep the legacy fold or it gets the new base with the old ramp, which
	measured WORSE than either (0.996 stops against today's 0.574 on bounce-only
	cubes).  So the gate is per-consumer, and it is here because here is the only
	place that knows which population the call belongs to.
	*/
	qboolean	fold_prop;
	//A PVS row of our own, because VBSP_ClusterPVS's default buffer is a single
	//file-scope static that the next caller overwrites (:6281).
	pvsbuffer_t	wl_pvs;
	int			wl_pvscluster;	//which cluster wl_pvs currently holds, -2 = none
	struct vlvc_s	*lvc;		//FTESurf Patch 1283: remembered light visibility (VBSP_LightCacheCube)
	double		lvc_framespent;	//FTESurf Patch 1283: seconds of its light traces in this view (VBSP_PrepareFrame zeroes it)
	qboolean	wl_exact;	//FTESurf Patch 1283: set round the static-prop solve and the census; they trace every light
	const struct vbsp_propseen_s *wl_seen;	//FTESurf Patch 2719: this prop's lights, traced on the workers beforehand; or NULL

	size_t numdisplacements;
	dispinfo_t *displacements;

	size_t numstaticprops;
	//FTESurf Patch 152: the prop-lighting census, accumulated as the renderer
	//actually lights each prop (see the r_texdiag block in the draw loop).  It
	//cannot be gathered at load time -- VBSP_PointLeafnum is stubbed until the
	//model reaches MLS_LOADED.
	size_t	lit_n, lit_floor, lit_solid;
	double	lit_r, lit_g, lit_b;
	qboolean lit_reported;
	size_t	lit_baked;	//FTESurf Patch 163: props lit from their own sp_N.vhv
	size_t	lit_vc;		//FTESurf Patch 259: ...of which these kept it PER VERTEX
	size_t	lit_vcverts;	//...totalling this many vertices, i.e. 4 bytes each
	size_t	lit_foreign;	//FTESurf Patch 1096: bakes dropped at first light for another model's checksum
	struct staticprop_s
	{
		vbsp_prop_fade_t fade;
		unsigned int *pvsclusters;	//FTESurf Patch 1235: the lump's own clusters, when they overflow pvscache
		unsigned int numpvsclusters;
		qboolean solid;
		struct bihtransform_s transform;
		vec3_t	authscale;	//FTESurf Patch 2150: the scale the map places it at, per axis (1 1 1 before sprp v11); collision only
		vec3_t	lightorg;
		qboolean authoredlight;	//FTESurf Patch 780: lightorg is the map's own, not the origin fallback
		//FTESurf Patch 163: the mean of VRAD's own baked per-vertex lighting for
		//THIS prop instance, 0..255 in the same gamma space res_ambient uses.
		vec3_t	baked;
		qboolean hasbaked;
		//FTESurf Patch 1096: the bake's own checksum, compared with the model's once it has loaded.
		int		vhvchecksum;
		qboolean vhvchecked;
		qboolean vhvforeign;	//...and found to be another model's: dropped, as Source drops it
		/*
		FTESurf Patch 262: this prop asked to be solid and got no BIH leaf, because
		it wants a hull and its model ships no .phy.  Recorded per prop rather than
		derived from the model, because it is a per-prop decision -- m_Solid 2 keeps
		its collision on the same model -- and because by the time `prop_census`
		asks, the model still has the trace tree every OTHER user of it needs.
		*/
		qboolean nocollide;
		/*
		FTESurf Patch 259: the same bake, kept per vertex instead of collapsed to
		its mean.  A greyscale multiplier in RGBA bytes, normalised so the prop's
		brightest vertex is exactly 255; vcgain is the factor that normalisation
		took out, which goes back into `baked` so the absolute level is unchanged.
		Both NULL unless hl2_lt_baked is 2.

		Two arrays because they are in two different orders and the file arrives
		before the model does.  vcraw is what the .vhv holds, in VRAD's own LOD0
		strip-group order, read at map load; vc is the same colours scattered into
		our vertex order through the model's vhvmap, which cannot happen until the
		model has finished loading.  The first frame that lights the prop does the
		scatter and frees vcraw.
		*/
		qbyte	*vcraw;
		unsigned int vcrawverts;
		qbyte	*vc;
		unsigned int vcverts;
		float	vcgain;
		//FTESurf Patch 257: why this prop did or did not reach the scene on the last frame that drew props is
		//prv->propverdict[] (Patch 1889: out of this record, so a frame does not touch every prop to reset it);
		//when that was PROPV_PVS, which half of the test said no.
		qbyte	lastpvswhy;
		//Distinct real areas its query box spanned, when it went through
		//VBSP_FindTouchedLeafs.  >2 means pvscache's two slots could not hold them.
		qbyte	nareas;
		entity_t ent;
	} *staticprops;

	/*
	FTESurf Patch 281: the lighting lump as the FILE holds it -- Source's linear
	ColorRGBExp32, 4 bytes a luxel -- and its length.  VBSP_LoadLighting converts
	the whole lump into mod->lightdata as 4-byte E5BGR9 words counted from byte 0,
	which is only right when every face's lightofs is a multiple of 4.  Nine maps
	in the Momentum library break that, and VBSP_RepackLighting needs the raw
	bytes back to convert those faces from where they really start.  Points into
	mod_base (the file buffer, or the decompressed lump table on an LZMA map), so
	it lives exactly as long as the load does; NULL when the map has no lighting
	or the server loaded it.
	lightrepacked is set only when VBSP_RepackLighting actually rewrote
	mod->lightdata (not on its early returns, not on the hl2_lightmap_repack 0
	arm), so VBSP_ProbeLightmapStride (Patch 268 D1) knows the layout is already
	one luxel set per style and no stride tag applies.
	*/
	const qbyte		*lightraw;
	size_t			lightrawsize;
	qboolean		lightrepacked;

	//FTESurf Patch 1038: the detail-prop lump kept raw at load and built into cells on the first frame
	//that draws them (VBSP_DetailBuild: creating models wants the main thread).
	qbyte			*detailraw;
	size_t			detailrawsize;
	char			detailmaterial[MAX_QPATH];	//worldspawn "detailmaterial"
	float			detailfadestart, detailfadeend;	//env_detail_controller's; -1 = none
	qboolean		csm;	//FTESurf Patch 1760: the map has a Strata env_cascade_light, so static props cast the sun's shadow
	float			detailmaxd, detailfade;		//as Source sets cl_detaildist / cl_detailfade from them
	qboolean		detailbuilt;
	size_t			numdetailcells, maxdetailcells;
	detailcell_t	*detailcells;

	unsigned int contentsremap[32];
	qboolean	lightwarm_done;		//FTESurf Patch 1364: this load's prop-lighting warm is over
	qbyte		**vpsolid;			//FTESurf Patch 1713: per submodel, a copy of the vcollide solid Source sweeps boxes
	size_t		*vplen;				//against (VBSP_VPhysSolids), for the submodel loop; freed after it

	//FTESurf Patch 1889: per view level, the static props its view can still draw while its PVS memo stands and its
	//eye stays within hl2_propcand of where the list was made (VBSP_PropCandidate); the others are not read at all.
	struct vbsp_propcand_s
	{
		unsigned int	*idx, n;
		qbyte			*verdict;		//per prop: the verdict a prop off the list is reported with; on it, PROPV_UNVISITED
		unsigned int	nverdict[8];	//those verdicts counted (PROPV_MAX)
		vec3_t			org;
		float			margin, reach, propdist;
		unsigned int	memogen;
		qboolean		cascademap, valid;
	} propcand[R_MAX_RECURSE];
	struct vbsp_occluders_s *occluders;	//FTESurf Patch 2819: vbsp_occluders.h; NULL without any
	vec3_t			(*propbox)[2];	//...and each prop's bounds in the world, once its model is there ([0][0] > [1][0]: not yet)
	qbyte			*propverdict;	//FTESurf Patch 1889: each prop's PROPV_* on the last frame that drew props (was staticprop_s.lastverdict)
} vbspinfo_t;

/*
FTESurf Patch 257 -- PROP DRAW ACCOUNTING.

There has never been a "what did the prop loader drop, and what did the frame
cull" diagnostic.  ent_census covers entities with no spawn function and
hl2_missing covers materials; between them a static prop that is solid and not
drawn -- an invisible wall you have to surf around -- had nothing to report it,
and finding one meant flipping r_novis / hl2_propcollision / hl2_propdist by
hand and watching.

The counts are per-frame and the verdict is per-prop, because "241 of 429 drawn"
does not tell you whether the ONE you care about was culled, and on surf_garden
the one that matters is index 170.
*/
#define PROPV_DRAWN			0
#define PROPV_NOTLOADED		1	//model still loading, or failed to load
#define PROPV_FADED			2	//past its own FadeMaxDist
#define PROPV_PROPDIST		3	//past hl2_propdist (declares no fade of its own)
#define PROPV_PVS			4	//its leaves are not in the view PVS
#define PROPV_FRUSTUM		5	//off-screen
#define PROPV_UNVISITED		6	//the loop never reached it this frame
#define PROPV_OCCLUDED		7	//behind a func_occluder (Patch 2819)
#define PROPV_MAX			8
static const char *vbsp_propverdict[PROPV_MAX] =
{
	"drawn", "model not loaded", "faded out", "beyond hl2_propdist",
	"PVS culled", "frustum culled", "not visited", "behind an occluder"
};
static struct
{
	model_t		*mod;
	unsigned int total;
	unsigned int n[PROPV_MAX];
	unsigned int leafoverflow;	//lump leaf list exceeded MAX_ENT_LEAFS at load
	unsigned int headnodetested;//...and ended up on the weaker headnode test
	//FTESurf Patch 259: of the props that DREW, how many drew with their
	//per-vertex bake bound, and how many had one loaded but declined it.
	//The load-time line counts what was READ; only this counts what is USED,
	//and the two legitimately differ -- a prop whose vertex order is not
	//VRAD's keeps its array and never binds it.
	unsigned int vcdrawn, vcdeclined;
} vbsp_propstat;

/*
FTESurf Patch 262: props that ASKED to be solid and got no collision, because
their model ships no .phy and Source would not collide them either.  Per map,
counted while the BIH is built, so it is the number of prop INSTANCES that
stopped being walls -- not the number of models.  Reported by the load-time
collision-shape line and by `prop_census`.
*/
static unsigned int vbsp_prop_nocollide;

/*
FTESurf Patch 262: does this model ship a .phy collision hull at all?

Answered here rather than passed down from the model loader, and probed off the
filesystem rather than inferred from the loaded model, for one reason: the
decision it feeds is per PROP and the loader only knows the MODEL.  m_Solid 2
asks for the model's bounding box, which Source builds with no .phy at all, so a
model shared between a solid-6 prop and a solid-2 prop has two different right
answers and only the prop record can pick between them.

Cached per model pointer for the life of the call.  A map has a few hundred
distinct prop models against a few thousand props, so this is a handful of
filesystem hits per map rather than one per prop -- and it is a load-time cost
either way, never a per-frame one.
*/
struct vbsp_phyprobe_s
{
	model_t *m;
	qboolean has;
};
static qboolean VBSP_ModelHasPhy(struct vbsp_phyprobe_s *cache, size_t *count, model_t *m)
{
	char name[MAX_QPATH];
	void *f;
	size_t flen, j;

	for (j = 0; j < *count; j++)
		if (cache[j].m == m)
			return cache[j].has;

	modfuncs->StripExtension(m->name, name, sizeof(name));
	Q_strncatz(name, ".phy", sizeof(name));
	f = filefuncs->LoadFile(name, &flen);
	if (f)
		plugfuncs->Free(f);

	cache[*count].m = m;
	cache[*count].has = !!f;
	(*count)++;
	return !!f;
}

/*
FTESurf Patch 764: a static prop's .phy hull as world-space convex brushes, one
per IVP ledge, for BIH_RecursiveTrace to sweep at pmsrcver 7 instead of the
model's triangle prisms (ENGINE_PATCHES.md 764).  Sides are the ledge's faces,
the six axial planes and the edge-cross-axis bevels, each at the ledge's own
support so no side can cut it.  World space, so the bevel axes are the box's.
These shapes are what a pin-7 recording replays on: any change to this builder or
to Mod_PHY_ConvexPieces is a new PMSRC_VERSION, with this one kept for pin 7.
Patch 888: a hull whose old indices wrapped also gets `fix`, the pieces read with
each point array once, for mover 9; the old ones stay what pins 7/8 replay.
*/
struct vbsp_phypieceset_s
{
	vecV_t *xyz;
	index_t *idx;
	size_t *ledgestart, numledges;
};
struct vbsp_phypieces_s
{
	model_t *m;
	qboolean ok, wrapped;
	struct vbsp_phypieceset_s old, fix;	//fix: only if wrapped; numledges 0 if unusable
};
static unsigned int vbsp_stat_phyprops, vbsp_stat_phypieces, vbsp_stat_phyrefused, vbsp_stat_phyplanes;
static unsigned int vbsp_stat_phyfixprops, vbsp_stat_phyfixrefused;	//Patch 888
static q2mapsurface_t vbsp_physurface = {{"phy_hull"}};

static struct vbsp_phypieces_s *VBSP_PhyPieces(struct vbsp_phypieces_s *cache, size_t *count, model_t *m)
{
	size_t j;
	for (j = 0; j < *count; j++)
		if (cache[j].m == m)
			return &cache[j];
	memset(&cache[*count], 0, sizeof(cache[*count]));
	cache[*count].m = m;
	cache[*count].ok = Mod_PHY_ConvexPieces(m, filefuncs, modfuncs, &cache[*count].old.xyz,
	                                        &cache[*count].old.idx, &cache[*count].old.ledgestart,
	                                        &cache[*count].old.numledges, 0, &cache[*count].wrapped);
	if (cache[*count].ok && cache[*count].wrapped)
	{
		struct vbsp_phypieceset_s *f = &cache[*count].fix;
		qboolean dummy;
		if (!Mod_PHY_ConvexPieces(m, filefuncs, modfuncs, &f->xyz, &f->idx, &f->ledgestart,
		                          &f->numledges, 1, &dummy))
			memset(f, 0, sizeof(*f));
	}
	return &cache[(*count)++];
}

static float VBSP_PhySupport(const vec3_t normal, const vec3_t *w, int nw)
{
	float s = DotProduct(w[0], normal), d;
	int k;
	for (k = 1; k < nw; k++)
		if ((d = DotProduct(w[k], normal)) > s)
			s = d;
	return s;
}

//Appends (normal, support) unless that plane is already there.  Returns the support.
static float VBSP_PhyPlane(vec4_t *pl, int *n, const vec3_t normal, const vec3_t *w, int nw)
{
	float s = VBSP_PhySupport(normal, w, nw);
	int k;
	for (k = 0; k < *n; k++)
		if (fabs(pl[k][0]-normal[0]) < 1e-4 && fabs(pl[k][1]-normal[1]) < 1e-4 &&
		    fabs(pl[k][2]-normal[2]) < 1e-4 && fabs(pl[k][3]-s) < 0.01)
			return s;
	VectorCopy(normal, pl[*n]);
	pl[*n][3] = s;
	(*n)++;
	return s;
}

//Model-space vector to world space: the inverse of BIH_Trace's p_m[i] = dot(p, axis[i]).
static void VBSP_PhyRotate(const struct bihtransform_s *trn, const float *m, vec3_t out)
{
	int a;
	for (a = 0; a < 3; a++)
		out[a] = m[0]*trn->axis[0][a] + m[1]*trn->axis[1][a] + m[2]*trn->axis[2][a];
}

//False refuses the prop (a ledge not convex or degenerate): it keeps its triangles.
//FTESurf Patch 1713: also a brush entity's vcollide (VBSP_VPhysAlt): `margin` stands every side that much
//proud, and `contents` (per ledge, or NULL for FTECONTENTS_BODY) replaces the prop's.  A prop passes
//0 and NULL, which builds exactly what it always did and counts in the prop statistics.
//FTESurf Patch 2722: `lock` is held around the model's memory group and those counts, NULL when nothing runs beside it.
static qboolean VBSP_PhyBrushesT(model_t *mod, const struct bihtransform_s *trn, const struct vbsp_phypieceset_s *pc,
                                 float margin, const unsigned int *contents, q2cbrush_t **outbrushes, unsigned int *outnum, void *lock)
{
	size_t li, t, nb = 0;
	int k, a, e, n, nw, *map = NULL;
	vec3_t *w = NULL, cen, u, v, nrm, axis;
	vec4_t *pl = NULL;
	q2cbrush_t *brushes;
	qboolean ok = true;
	size_t maxtris = 0, numxyz = 0;
	float len;

	for (li = 0; li < pc->numledges; li++)
		if (maxtris < (pc->ledgestart[li+1] - pc->ledgestart[li]) / 3)
			maxtris = (pc->ledgestart[li+1] - pc->ledgestart[li]) / 3;
	for (t = 0; t < pc->ledgestart[pc->numledges]; t++)
		if (numxyz < (size_t)pc->idx[t]+1)
			numxyz = (size_t)pc->idx[t]+1;
	if (lock)
		threadfuncs->LockMutex(lock);
	brushes = plugfuncs->GMalloc(&mod->memgroup, sizeof(*brushes)*pc->numledges);
	if (lock)
		threadfuncs->UnlockMutex(lock);
	map = plugfuncs->Malloc(sizeof(*map)*numxyz);
	w = plugfuncs->Malloc(sizeof(*w)*maxtris*3);
	pl = plugfuncs->Malloc(sizeof(*pl)*(maxtris*19+6));
	if (!brushes || !map || !w || !pl)
		ok = false;

	for (li = 0; ok && li < pc->numledges; li++)
	{
		const index_t *ix = pc->idx + pc->ledgestart[li];
		size_t ntri = (pc->ledgestart[li+1] - pc->ledgestart[li]) / 3;
		q2cbrush_t *b = &brushes[nb];
		mplane_t *planes;

		//this ledge's own points, into world space
		nw = 0;
		for (t = 0; t < ntri*3; t++)
			map[ix[t]] = -1;
		for (t = 0; t < ntri*3; t++)
			if (map[ix[t]] < 0)
			{
				map[ix[t]] = nw;
				VBSP_PhyRotate(trn, pc->xyz[ix[t]], w[nw]);
				VectorAdd(w[nw], trn->origin, w[nw]);
				nw++;
			}
		if (nw < 4)
		{
			ok = false;	//flat or empty: there is no solid to build
			break;
		}
		VectorClear(cen);
		for (k = 0; k < nw; k++)
			VectorAdd(cen, w[k], cen);
		VectorScale(cen, 1.0f/nw, cen);

		n = 0;
		for (t = 0; t < ntri && ok; t++)
		{	//faces, from the model-space points (smaller numbers), outward from the centroid
			const float *m0 = pc->xyz[ix[t*3+0]], *m1 = pc->xyz[ix[t*3+1]], *m2 = pc->xyz[ix[t*3+2]];
			vec3_t mn;
			VectorSubtract(m1, m0, u);
			VectorSubtract(m2, m0, v);
			CrossProduct(u, v, mn);
			len = VectorLength(mn);
			if (len < 1e-4)
				continue;
			VectorScale(mn, 1/len, mn);
			VBSP_PhyRotate(trn, mn, nrm);
			VectorSubtract(w[map[ix[t*3]]], cen, u);
			if (DotProduct(nrm, u) < 0)
				VectorNegate(nrm, nrm);
			if (VBSP_PhyPlane(pl, &n, nrm, (const vec3_t*)w, nw) - DotProduct(nrm, w[map[ix[t*3]]]) > 0.05)
				ok = false;	//a point stands in front of a face: not convex
			VectorNegate(nrm, v);
			if (DotProduct(nrm, w[map[ix[t*3]]]) + VBSP_PhySupport(v, (const vec3_t*)w, nw) < 0.01)
				ok = false;	//flat across this face: no inside to orient by
		}
		if (!ok || !n)
		{
			ok = false;
			break;
		}
		for (a = 0; a < 3; a++)
		{	//axial
			VectorClear(axis);
			axis[a] = 1;
			VBSP_PhyPlane(pl, &n, axis, (const vec3_t*)w, nw);
			axis[a] = -1;
			VBSP_PhyPlane(pl, &n, axis, (const vec3_t*)w, nw);
		}
		for (t = 0; t < ntri; t++)
		for (e = 0; e < 3; e++)
		{	//edge bevels, kept where the edge is on the hull in that direction
			const float *m0 = pc->xyz[ix[t*3+e]], *m1 = pc->xyz[ix[t*3+(e+1)%3]];
			const float *p0 = w[map[ix[t*3+e]]];
			int dir;
			VectorSubtract(m1, m0, v);
			VBSP_PhyRotate(trn, v, u);
			len = VectorLength(u);
			if (len < 1e-3)
				continue;
			VectorScale(u, 1/len, u);
			for (a = 0; a < 3; a++)
			for (dir = -1; dir <= 1; dir += 2)
			{
				int before = n;
				VectorClear(axis);
				axis[a] = dir;
				CrossProduct(u, axis, nrm);
				len = VectorLength(nrm);
				if (len < 1e-6)
					continue;	//an axial edge: its bevels are the axial planes
				VectorScale(nrm, 1/len, nrm);
				if (VBSP_PhyPlane(pl, &n, nrm, (const vec3_t*)w, nw) - DotProduct(nrm, p0) > 0.01)
					n = before;	//the edge is not on the hull in this direction
			}
		}

		if (lock)
			threadfuncs->LockMutex(lock);
		planes = plugfuncs->GMalloc(&mod->memgroup, sizeof(*planes)*n);
		b->brushside = plugfuncs->GMalloc(&mod->memgroup, sizeof(*b->brushside)*n);
		if (!contents && planes && b->brushside)
			vbsp_stat_phyplanes += n;
		if (lock)
			threadfuncs->UnlockMutex(lock);
		if (!planes || !b->brushside)
		{
			ok = false;
			break;
		}
		for (k = 0; k < n; k++)
		{
			VectorCopy(pl[k], planes[k].normal);
			planes[k].dist = pl[k][3] + margin;
			planes[k].type = (planes[k].normal[0] == 1) ? 0 : (planes[k].normal[1] == 1) ? 1 : (planes[k].normal[2] == 1) ? 2 : 3;
			planes[k].signbits = (planes[k].normal[0] < 0 ? 1 : 0) | (planes[k].normal[1] < 0 ? 2 : 0) | (planes[k].normal[2] < 0 ? 4 : 0);
			b->brushside[k].plane = &planes[k];
			b->brushside[k].surface = &vbsp_physurface;
		}
		b->numsides = n;
		b->contents = contents ? contents[li] : FTECONTENTS_BODY;	//what mod_hl2 gives the hull's triangles
		ClearBounds(b->absmins, b->absmaxs);
		for (k = 0; k < nw; k++)
			AddPointToBounds(w[k], b->absmins, b->absmaxs);
		for (k = 0; k < 3; k++)
		{	//Patch 1713: the margin moves every side out, so the box grows with it
			b->absmins[k] -= margin;
			b->absmaxs[k] += margin;
		}
		nb++;
	}

	plugfuncs->Free(map);
	plugfuncs->Free(w);
	plugfuncs->Free(pl);
	if (!ok || !nb)
		return false;
	*outbrushes = brushes;
	*outnum = nb;
	if (!contents)
	{
		if (lock)
			threadfuncs->LockMutex(lock);
		vbsp_stat_phypieces += nb;
		if (lock)
			threadfuncs->UnlockMutex(lock);
	}
	return true;
}
static qboolean VBSP_PhyBrushes(model_t *mod, struct staticprop_s *sp, const struct vbsp_phypieceset_s *pc,
                                q2cbrush_t **outbrushes, unsigned int *outnum, void *lock)
{
	return VBSP_PhyBrushesT(mod, &sp->transform, pc, 0, NULL, outbrushes, outnum, lock);
}

//FTESurf Patch 2722: each prop's hulls depend on nothing but its place and its model's pieces, so they build side by side
//(0.6 s of bhop_canals' load on one core).
struct vbsp_phyjob_s
{
	model_t *mod;
	struct staticprop_s *sp;
	size_t piece;	//into VBSP_PhyPieces' cache, which `pieces` is
	const struct vbsp_phypieces_s *pieces;
	void *lock;
	qboolean ok, fixok;
};
static void QDECL VBSP_PhyJob(void *ctx, int worker, int idx)
{
	struct vbsp_phyjob_s *job = (struct vbsp_phyjob_s*)ctx + idx;
	const struct vbsp_phypieces_s *pc = &job->pieces[job->piece];
	struct bihtransform_s *trn = &job->sp->transform;
	if (!worker)
		VBSP_LoadingPump();
	job->ok = VBSP_PhyBrushes(job->mod, job->sp, &pc->old, &trn->phybrushes, &trn->numphybrushes, job->lock);
	job->fixok = pc->wrapped && pc->fix.numledges && VBSP_PhyBrushes(job->mod, job->sp, &pc->fix, &trn->phyfixbrushes, &trn->numphyfixbrushes, job->lock);
}
static void VBSP_PhyJobs(struct vbsp_phyjob_s *jobs, size_t count)
{
	size_t i;
	void *lock = (parallelfuncs && threadfuncs && count > 1) ? threadfuncs->CreateMutex() : NULL;
	for (i = 0; i < count; i++)
		jobs[i].lock = lock;
	if (lock)
	{
		parallelfuncs->For(VBSP_PhyJob, jobs, count);
		threadfuncs->DestroyMutex(lock);
	}
	else for (i = 0; i < count; i++)
		VBSP_PhyJob(jobs, 0, i);
	for (i = 0; i < count; i++)
	{
		if (jobs[i].ok)
			vbsp_stat_phyprops++;
		else
			vbsp_stat_phyrefused++;
		if (jobs[i].fixok)
			vbsp_stat_phyfixprops++;
		else if (jobs[i].pieces[jobs[i].piece].wrapped)
			vbsp_stat_phyfixrefused++;	//Patch 888: refused or unusable leaves 0 brushes, and mover 9 traces the model's phyfixed tree
	}
}

/*
FTESurf Patch 2150 (mover 19).  A static prop the map places at a scale -- sprp v11's one
float, Strata v12/v13's three -- has always been DRAWN at it (Patch 228, P2103) and
COLLIDED at 1: bihtransform_s has no scale, and a leaf was bounded by the unscaled
radius.  Source scales a scaled static prop's vcollide (CS:GO), and so does Strata, per
axis.  On bhop_naissancee_act1ab 11,032 of 15,363 props are scaled: the floor you see
was not the floor you stood on, and runs fell through it.  49 of the server's 2,335 maps
have at least one scaled solid prop.

Each such prop becomes a BIH_MODELSCALED leaf that keeps its scale-1 shape for pins
below 19 (bih_oldscale) and adds its scaled one: the convex pieces built by the same
VBSP_PhyBrushesT from points scaled in model space, and a triangle tree of the .phy
scaled, wound as hl2_phywinding winds the model's own (the fallback for refused pieces,
and what traces outside the mover meet).  Shared per (model, scale).  The twins and the
second tree live in that tree model's own memgroup, freed with the world (Mod_PurgeModel).  The scale-1 shape is untouched: its pieces,
model and transform are what they were, and older pins replay on them.
*/
struct vbsp_woundhull_s
{	//one model's .phy triangles in its own trace tree's winding, read once for all its scales
	model_t *m;
	qboolean ok, wrapped;
	struct vbsp_phypieceset_s old, fix;
};
struct vbsp_scaledhull_s
{	//one model at one scale
	model_t *m;
	vec3_t scale;
	struct vbsp_phypieceset_s old, fix;	//xyz scaled and owned here; idx/ledgestart borrowed from the scale-1 pieces
	model_t *twin;						//the scaled triangle tree; NULL: unreadable, and the prop keeps scale 1
	vec3_t mins, maxs;					//the scaled triangles, model space
};

static struct vbsp_woundhull_s *VBSP_WoundHull(struct vbsp_woundhull_s *cache, size_t *count, model_t *m, int winding)
{
	size_t j;
	struct vbsp_woundhull_s *w;
	for (j = 0; j < *count; j++)
		if (cache[j].m == m)
			return &cache[j];
	w = &cache[(*count)++];
	memset(w, 0, sizeof(*w));
	w->m = m;
	w->ok = Mod_PHY_ConvexPiecesWound(m, filefuncs, modfuncs, &w->old.xyz, &w->old.idx, &w->old.ledgestart,
	                                  &w->old.numledges, 0, winding, &w->wrapped);
	if (w->ok && w->wrapped)
	{	//as mod_hl2.c's phyfixed twin: the hull read again with each point array once, for movers from 9
		qboolean dummy;
		if (!Mod_PHY_ConvexPiecesWound(m, filefuncs, modfuncs, &w->fix.xyz, &w->fix.idx, &w->fix.ledgestart,
		                               &w->fix.numledges, 1, winding, &dummy))
			memset(&w->fix, 0, sizeof(w->fix));
	}
	return w;
}

static qboolean VBSP_ScalePieces(struct vbsp_phypieceset_s *out, const struct vbsp_phypieceset_s *in, const vec3_t scale)
{
	size_t i, n = 0;
	memset(out, 0, sizeof(*out));
	if (!in->numledges)
		return true;
	for (i = 0; i < in->ledgestart[in->numledges]; i++)
		n = max(n, (size_t)in->idx[i] + 1);
	out->xyz = plugfuncs->Malloc(sizeof(*out->xyz) * n);
	if (!out->xyz)
		return false;
	for (i = 0; i < n; i++)
	{
		out->xyz[i][0] = in->xyz[i][0] * scale[0];
		out->xyz[i][1] = in->xyz[i][1] * scale[1];
		out->xyz[i][2] = in->xyz[i][2] * scale[2];
	}
	out->idx = in->idx;
	out->ledgestart = in->ledgestart;
	out->numledges = in->numledges;
	return true;
}

//The scaled tree's group (`owner`, known to nothing else) is lent to the twin for its build, so the twin's tree goes
//with it.  BIH_BuildAlias can pump the loading screen, which is why it is not the world's group.
static void VBSP_ScaledTwinTree(model_t *owner, model_t *twin, const struct vbsp_phypieceset_s *pc, const vec3_t scale,
                                vec3_t mins, vec3_t maxs)
{
	galiasinfo_t mesh;
	size_t i, nverts = 0, nidx = pc->ledgestart[pc->numledges];
	for (i = 0; i < nidx; i++)
		nverts = max(nverts, (size_t)pc->idx[i] + 1);
	memset(&mesh, 0, sizeof(mesh));
	twin->memgroup = owner->memgroup;
	mesh.ofs_skel_xyz = plugfuncs->GMalloc(&twin->memgroup, sizeof(*mesh.ofs_skel_xyz) * nverts);
	mesh.ofs_indexes = plugfuncs->GMalloc(&twin->memgroup, sizeof(*mesh.ofs_indexes) * nidx);
	for (i = 0; i < nverts; i++)
	{
		mesh.ofs_skel_xyz[i][0] = pc->xyz[i][0] * scale[0];
		mesh.ofs_skel_xyz[i][1] = pc->xyz[i][1] * scale[1];
		mesh.ofs_skel_xyz[i][2] = pc->xyz[i][2] * scale[2];
	}
	memcpy(mesh.ofs_indexes, pc->idx, sizeof(*mesh.ofs_indexes) * nidx);
	for (i = 0; i < nidx; i++)
		AddPointToBounds(mesh.ofs_skel_xyz[mesh.ofs_indexes[i]], mins, maxs);
	mesh.numverts = nverts;
	mesh.numindexes = nidx;
	Q_strlcpy(mesh.surfacename, "phy_hull", sizeof(mesh.surfacename));	//as PHY_MeshOut
	mesh.contents = FTECONTENTS_BODY;
	mesh.shares_verts = -1;
	mesh.shares_bones = -1;
	modfuncs->BIH_BuildAlias(twin, &mesh);
	owner->memgroup = twin->memgroup;
	memset(&twin->memgroup, 0, sizeof(twin->memgroup));
}

static model_t *VBSP_ScaledTwin(model_t *owner, model_t *m, const struct vbsp_phypieceset_s *pc, const vec3_t scale,
                                vec3_t mins, vec3_t maxs)
{
	int a;
	model_t *twin = plugfuncs->GMalloc(&owner->memgroup, sizeof(*twin));
	memset(twin, 0, sizeof(*twin));
	Q_strlcpy(twin->name, m->name, sizeof(twin->name));
	twin->type = m->type;
	twin->loadstate = MLS_LOADED;
	VBSP_ScaledTwinTree(owner, twin, pc, scale, mins, maxs);
	for (a = 0; a < 3; a++)
	{	//the MDL's own bounds, scaled, and whatever of the hull reaches past them
		twin->mins[a] = min(m->mins[a] * scale[a], mins[a]);
		twin->maxs[a] = max(m->maxs[a] * scale[a], maxs[a]);
	}
	twin->radius = RadiusFromBounds(twin->mins, twin->maxs);
	return twin;
}

static struct vbsp_scaledhull_s *VBSP_ScaledHull(model_t *owner, struct vbsp_scaledhull_s *cache, size_t *count,
                                                 struct vbsp_woundhull_s *wound, size_t *nwound, int winding,
                                                 const struct vbsp_phypieces_s *pc, const vec3_t scale)
{
	size_t j;
	struct vbsp_scaledhull_s *h;
	struct vbsp_woundhull_s *w;
	for (j = 0; j < *count; j++)
		if (cache[j].m == pc->m && VectorEquals(cache[j].scale, scale))
			return &cache[j];
	h = &cache[(*count)++];
	memset(h, 0, sizeof(*h));
	h->m = pc->m;
	VectorCopy(scale, h->scale);
	if (!VBSP_ScalePieces(&h->old, &pc->old, scale) || !VBSP_ScalePieces(&h->fix, &pc->fix, scale))
		return h;	//out of memory: no twin, so the prop keeps scale 1
	w = VBSP_WoundHull(wound, nwound, pc->m, winding);
	if (!w->ok || !w->old.numledges)
		return h;
	ClearBounds(h->mins, h->maxs);
	h->twin = VBSP_ScaledTwin(owner, pc->m, &w->old, scale, h->mins, h->maxs);
	if (w->wrapped && w->fix.numledges)
	{	//mod_hl2.c's phyfixed, scaled (the render mesh it falls back to is not, so a hull with no unwrapped copy has none)
		vec3_t fmins, fmaxs;
		ClearBounds(fmins, fmaxs);
		h->twin->phyfixed = VBSP_ScaledTwin(owner, pc->m, &w->fix, scale, fmins, fmaxs);
		AddPointToBounds(fmins, h->mins, h->maxs);
		AddPointToBounds(fmaxs, h->mins, h->maxs);
	}
	return h;
}

/*
==================
FTESurf Patch 1713: brush entities Source collides through their vcollide

Source's CEngineTrace::ClipRayToVPhysics sweeps a BOX against a SOLID_VPHYSICS
brush entity's vcollide (solid 0) -- only thin rays stay with the usual brush
test -- and the player is a box.  That vcollide is not the
brushes: VBSP (utils/vbsp/ivp.cpp BuildConvexForBrush) skips every bevel side and
pulls each VISIBLE side in VPHYSICS_SHRINK (0.5), leaving nodraw and clip sides
where they are, and vphysics then keeps its 0.25 separation radius on both
shapes alike.  So a visible side ends where the brush is and a clip
or nodraw side stands half a unit proud.  Measured on ahop_coast's func_brush *134
(16 player-clip wedges up the climb at x 11400-12700): Momentum's ten 2026 bhop
demos land on it with our floor 2.2-4.3 units down, and take off (sv_jump_z_offset
0 pins the takeoff to the floor) 0.53-0.57 above its stored hull -- the half unit
plus the trace's 1/32.  Seven of those wedges also carry a compile bevel that cuts
22-34 units off their top: harmless to Source, which never reads bevels there, and
what we were standing on.

So: the stored hull as Patch 764 builds a prop's (faces, axial and edge bevels at
the hull's own support), every side moved out VBSP_VPHYS_MARGIN, each piece keeping
its brush's contents (client_data is the brush number, SetConvexGameData).  Which
entities: Source's Spawn()s (SDK 2013 server/), VBSP_VPhysClass.  The tree is the
submodel's vphysalt, swept only by Source movers from 15 (bih_vphys).

Tried and measured against the same demos, so nobody re-runs them: a half unit
kept only ALONG the sweep (look 0.5 past the end, stop 0.5 short) fixes the two
grazing passes below but loses ten real hits on func_brush *25 that end within
0.11-0.45 of its hull (48 ticks better, 12 worse); the margin on faces and axial
planes but not edge bevels loses two landings (40 better, 3 worse).  This one is
42 better, 3 worse (2 graded): Momentum twice passes within 0.40/0.47 of a *134
wedge's edge mid-sweep without a hit, where the shapes' edges are rounded
(vphysics' radius is a sphere; ours is planes).  VPhysics-Jolt, which Strata can
run instead, rounds both shapes' edges by 0.05 m and adds nothing on faces; the
demos say faces stand 0.5 proud, so Momentum's sweeps are not that one.
==================
*/
#define VBSP_VPHYS_MARGIN	0.5f	/*vphysics' 0.25 separation radius, on the hull and on the box*/
static qboolean vbsp_tail1717;	//FTESurf Patch 1717: the exe answers plugmodeltail1717_name: model_t has LightPointFold
static qboolean vbsp_tail1748;	//FTESurf Patch 1748: ...plugmodeltail1748_name: farfixbrushes/farfixknown, BIH_BRUSHPAIR
static qboolean vbsp_tail1713;	//the exe answers plugmodeltail1713_name: its model_t has vphysalt (com_mesh.h)
static qboolean vbsp_tail1812;	//FTESurf Patch 1812: ...plugmodeltail1812_name: it sweeps a model's vphysalt only from mover 17
static qboolean vbsp_tail1919;	//FTESurf Patch 1919: ...plugmodeltail1919_name: model_t has LightPointSource, entity_t srclight
static qboolean vbsp_tail2150;	//FTESurf Patch 2150: ...plugmodeltail2150_name: model_t has scaledprops/scaledknown, BIH_MODELSCALED
static qboolean vbsp_tail2293;	//FTESurf Patch 2293: ...plugmodeltail2293_name: model_t has LightPointLightmap
static qboolean vbsp_tail2307;	//FTESurf Patch 2307: ...plugmodeltail2307_name: model_t has blendmark/blendlog
static unsigned int vbsp_stat_vphysmodels, vbsp_stat_vphysrefused, vbsp_stat_vphyspieces;

typedef struct
{
	char cls[64], name[64], parent[64];
	int model, solidbsp, spawnflags;
} vbsp_vpent_t;

//Source's solid type for entity i ignoring a door's parent: 1 SOLID_VPHYSICS, 2 SOLID_BSP, 0 anything else.
static int VBSP_VPhysClassOwn(const vbsp_vpent_t *e, int i)
{
	const char *c = e[i].cls;
	if (!Q_strcasecmp(c, "func_brush") || !Q_strcasecmp(c, "func_reflective_glass") || !Q_strcasecmp(c, "func_door_rotating") ||
		!Q_strcasecmp(c, "func_rotating") || !Q_strcasecmp(c, "momentary_rot_button"))
		return e[i].solidbsp ? 2 : 1;	//modelentities.cpp:43/63 (+CFuncReflectiveGlass), doors.cpp:1403/1407, bmodels.cpp:694/752, buttons.cpp:1047/1061
	if (!Q_strcasecmp(c, "func_rot_button") || !Q_strcasecmp(c, "func_movelinear") ||
		!Q_strcasecmp(c, "momentary_door") || !Q_strcasecmp(c, "func_water_analog") ||
		!Q_strcasecmp(c, "func_physbox") || !Q_strcasecmp(c, "func_physbox_multiplayer") ||
		!Q_strcasecmp(c, "simple_physics_brush"))
		return 1;	//buttons.cpp:870, func_movelinear.cpp:96, physobj.cpp:447/1243
	if (!Q_strcasecmp(c, "func_pushable"))
		return (e[i].spawnflags & 128) ? 2 : 1;	//func_break.cpp:1238-1246, SF_PUSH_BREAKABLE -> CBreakable
	if (!Q_strcasecmp(c, "func_tracktrain") || !Q_strcasecmp(c, "func_tanktrain"))
		return (e[i].spawnflags & 0x80) ? 2 : 1;	//trains.cpp:2717, SF_TRACKTRAIN_HL1TRAIN (tanktrain.cpp:40 derives)
	if (!Q_strcasecmp(c, "func_door") || !Q_strcasecmp(c, "func_water"))
		return 1;	//doors.cpp:249-257; VBSP_VPhysClass applies the parent rule
	if (!Q_strcasecmp(c, "func_wall") || !Q_strcasecmp(c, "func_wall_toggle") || !Q_strcasecmp(c, "func_conveyor") ||
		!Q_strcasecmp(c, "func_breakable") || !Q_strcasecmp(c, "func_button") || !Q_strcasecmp(c, "func_plat") ||
		!Q_strcasecmp(c, "func_platrot") || !Q_strcasecmp(c, "func_train") || !Q_strcasecmp(c, "func_lod") ||
		!Q_strcasecmp(c, "func_vehicleclip") || !Q_strcasecmp(c, "trigger_brush"))
		return 2;
	return 0;
}
//...and with it: a func_door/func_water under a SOLID_BSP root move parent is SOLID_BSP (doors.cpp:249-257).
//The parent walk is bounded, so a parentname loop (a map can hold one) ends instead of recursing.
static int VBSP_VPhysClass(const vbsp_vpent_t *e, int n, int i)
{
	int own = VBSP_VPhysClassOwn(e, i), root = i, steps, j;
	if (own != 1 || (Q_strcasecmp(e[i].cls, "func_door") && Q_strcasecmp(e[i].cls, "func_water")))
		return own;
	for (steps = 0; steps < 64 && *e[root].parent; steps++)
	{
		for (j = 0; j < n; j++)
			if (j != root && *e[j].name && !Q_strcasecmp(e[j].name, e[root].parent))
				break;
		if (j == n)
			break;
		root = j;
	}
	if (steps == 64)
		return 1;	//a loop has no root
	if (root == i)
		return 1;
	if (!Q_strncasecmp(e[root].cls, "trigger_", 8))
		return 2;	//an unparented trigger is SOLID_BSP (triggers.cpp CBaseTrigger::InitTrigger)
	return VBSP_VPhysClassOwn(e, root) == 2 ? 2 : 1;
}

//-> per model index (1..nummodels-1), its vcollide's solid 0 when Source sweeps boxes against it, else NULL.
static const qbyte **VBSP_VPhysSolids(qbyte *mod_base, size_t basesize, vlump_t *lumps, int nummodels, size_t **outlen)
{
	vlump_t *el = &lumps[VLUMP_ENTITIES], *pl = &lumps[VLUMP_PHYSCOLLIDE];
	const qbyte *d = mod_base + pl->fileofs;
	const qbyte **solid;
	size_t *len, o = 0, n = pl->filelen;
	char *text, *data, key[128], token[1024];
	vbsp_vpent_t *ents = NULL;
	int numents = 0, maxents = 0, i;
	qbyte *want;

	*outlen = NULL;
	if (nummodels < 2 || n < 16 || !el->filelen ||	//DecompressLumps skips a lump past the file, it does not drop it
		(size_t)pl->fileofs + n > basesize || (size_t)el->fileofs + el->filelen > basesize)
		return NULL;
	want = plugfuncs->Malloc(nummodels);
	text = plugfuncs->Malloc((size_t)el->filelen + 1);
	if (!want || !text)
	{
		plugfuncs->Free(want);
		plugfuncs->Free(text);
		return NULL;
	}
	memset(want, 0, nummodels);
	memcpy(text, mod_base + el->fileofs, el->filelen);
	text[el->filelen] = 0;	//not every map stores the terminator (VBSP_LoadColourCorrection)
	for (data = text;;)
	{
		vbsp_vpent_t e;
		data = cmdfuncs->ParseToken(data, token, sizeof(token), NULL);
		if (!data)
			break;
		if (*token != '{')
			continue;
		memset(&e, 0, sizeof(e));
		e.model = -1;
		for (;;)
		{
			data = cmdfuncs->ParseToken(data, key, sizeof(key), NULL);
			if (!data || *key == '}')
				break;
			data = cmdfuncs->ParseToken(data, token, sizeof(token), NULL);
			if (!data)
				break;
			if (!Q_strcasecmp(key, "classname"))		Q_strlcpy(e.cls, token, sizeof(e.cls));
			else if (!Q_strcasecmp(key, "targetname"))	Q_strlcpy(e.name, token, sizeof(e.name));
			else if (!Q_strcasecmp(key, "parentname"))
			{
				char *comma;
				Q_strlcpy(e.parent, token, sizeof(e.parent));
				if ((comma = strchr(e.parent, ',')))	//"name,attachment"
					*comma = 0;
			}
			else if (!Q_strcasecmp(key, "model") && *token == '*')	e.model = atoi(token+1);
			else if (!Q_strcasecmp(key, "solidbsp"))	e.solidbsp = atoi(token);
			else if (!Q_strcasecmp(key, "spawnflags"))	e.spawnflags = atoi(token);
		}
		if (numents == maxents)
		{
			vbsp_vpent_t *g = plugfuncs->Realloc(ents, sizeof(*ents)*(maxents = maxents ? maxents*2 : 256));
			if (!g)
				break;
			ents = g;
		}
		ents[numents++] = e;
		if (!data)
			break;
	}
	for (i = 0; i < numents; i++)
		if (ents[i].model > 0 && ents[i].model < nummodels && VBSP_VPhysClass(ents, numents, i) == 1)
			want[ents[i].model] = 1;
	plugfuncs->Free(ents);
	plugfuncs->Free(text);

	solid = plugfuncs->Malloc(sizeof(*solid)*nummodels);
	len = plugfuncs->Malloc(sizeof(*len)*nummodels);
	if (!solid || !len)
	{
		plugfuncs->Free(solid);
		plugfuncs->Free(len);
		plugfuncs->Free(want);
		return NULL;
	}
	memset(solid, 0, sizeof(*solid)*nummodels);
	memset(len, 0, sizeof(*len)*nummodels);
	while (o + 16 <= n)
	{	//dphysmodel_t {modelIndex, dataSize, keydataSize, solidCount}, then the solids, then the key text
		int h[4], sz;
		memcpy(h, d + o, sizeof(h));
		for (i = 0; i < 4; i++)
			h[i] = LittleLong(h[i]);
		o += 16;
		if (h[0] == -1 || h[1] < 0 || h[2] < 0 || (size_t)h[1] + (size_t)h[2] > n - o)
			break;
		if (h[0] > 0 && h[0] < nummodels && want[h[0]] && h[3] >= 1 && h[1] >= 4)
		{	//solid 0 only: ClipRayToVPhysics' own BUGBUG ("only works when the vcollide in question is the first solid")
			memcpy(&sz, d + o, 4);
			sz = LittleLong(sz);
			if (sz > 0 && (size_t)sz + 4 <= (size_t)h[1])
			{
				solid[h[0]] = d + o;
				len[h[0]] = (size_t)sz + 4;
			}
		}
		o += (size_t)h[1] + (size_t)h[2];
	}
	plugfuncs->Free(want);
	*outlen = len;
	return solid;
}

//Builds submodel `sub`'s vphysalt from its vcollide solid.  On a refused hull it keeps none (brushes as before).
static void VBSP_VPhysAlt(model_t *sub, const qbyte *solid, size_t len)
{
	vbspinfo_t *prv = (vbspinfo_t*)sub->meshinfo;
	struct vbsp_phypieceset_s pc;
	struct bihtransform_s trn;
	struct bihleaf_s *leafs;
	int *data = NULL;
	unsigned int *cont, nb = 0, i;
	q2cbrush_t *brushes = NULL;
	model_t *twin;

	memset(&pc, 0, sizeof(pc));
	if (!Mod_PHY_SolidPieces(solid, len, &pc.xyz, &pc.idx, &pc.ledgestart, &pc.numledges, &data))
	{
		vbsp_stat_vphysrefused++;
		return;
	}
	memset(&trn, 0, sizeof(trn));
	trn.axis[0][0] = trn.axis[1][1] = trn.axis[2][2] = 1;	//model space, as the submodel's brushes are
	cont = plugfuncs->Malloc(sizeof(*cont)*(pc.numledges+1));
	twin = plugfuncs->GMalloc(&sub->memgroup, sizeof(*twin));
	if (cont && twin)
	{
		for (i = 0; i < pc.numledges; i++)
			cont[i] = (data[i] >= 0 && data[i] < prv->numbrushes) ? prv->brushes[data[i]].contents : FTECONTENTS_SOLID;
		memset(twin, 0, sizeof(*twin));
		Q_strlcpy(twin->name, sub->name, sizeof(twin->name));
		twin->type = sub->type;
		twin->loadstate = MLS_LOADED;
		ClearBounds(twin->mins, twin->maxs);	//sub's are still the world's here (*mod = *wmod)
		if (VBSP_PhyBrushesT(twin, &trn, &pc, VBSP_VPHYS_MARGIN, cont, &brushes, &nb, NULL) &&
			(leafs = plugfuncs->Malloc(sizeof(*leafs)*nb)))
		{
			for (i = 0; i < nb; i++)
			{
				leafs[i].type = BIH_BRUSH;
				leafs[i].data.brush = &brushes[i];
				leafs[i].data.contents = brushes[i].contents;
				VectorCopy(brushes[i].absmins, leafs[i].mins);
				VectorCopy(brushes[i].absmaxs, leafs[i].maxs);
				AddPointToBounds(brushes[i].absmins, twin->mins, twin->maxs);
				AddPointToBounds(brushes[i].absmaxs, twin->mins, twin->maxs);
			}
			modfuncs->BIH_Build(twin, leafs, nb);
			plugfuncs->Free(leafs);
			sub->vphysalt = twin;	//its bounds took the pieces' margin-grown boxes: PM_TransformedHullCheck reads them
			vbsp_stat_vphysmodels++;
			vbsp_stat_vphyspieces += nb;
		}
		else
		{
			plugfuncs->GFreeAll(&twin->memgroup);
			vbsp_stat_vphysrefused++;
		}
	}
	plugfuncs->Free(cont);
	plugfuncs->Free(data);
	plugfuncs->Free(pc.xyz);
	plugfuncs->Free(pc.idx);
	plugfuncs->Free(pc.ledgestart);
}

/*FTESurf Patch 1812: a Source prop model's .phy as brushes for mover 17. Mover 7 sweeps a STATIC prop's hull as its
  convex pieces (Patch 764, world space); an entity prop (prop_dynamic, solid 6) still met the hull's triangle prisms,
  whose 4-unit back slabs a thin hull cannot hold: bhop_canals' metal_panel01a ramp (3 units thick, turned -70 90 -180)
  let the box sink through it (Lex save 5; P1761). These are the same pieces (mover 9's reading), model space, margin 0
  as the static props'; the box is turned into model space by the trace (BIH_TraceUncached's axis path), as for Patch
  1713's turning brush entities. Only on an exe that gates it at mover 17 (vbsp_tail1812).*/
float RadiusFromBounds (const vec3_t mins, const vec3_t maxs);	//mod_hl2.c
void VBSP_MDLVPhysAlt(model_t *mod)
{
	struct vbsp_phypieceset_s pc;
	struct bihtransform_s trn;
	struct bihleaf_s *leafs;
	unsigned int *cont, nb = 0, i;
	q2cbrush_t *brushes = NULL;
	model_t *twin;
	qboolean wrapped;

	if (!vbsp_tail1713 || !vbsp_tail1812 || !modfuncs || mod->vphysalt)
		return;
	memset(&pc, 0, sizeof(pc));
	if (!Mod_PHY_ConvexPieces(mod, filefuncs, modfuncs, &pc.xyz, &pc.idx, &pc.ledgestart, &pc.numledges, 1, &wrapped))
		return;
	memset(&trn, 0, sizeof(trn));
	trn.axis[0][0] = trn.axis[1][1] = trn.axis[2][2] = 1;
	cont = pc.numledges ? plugfuncs->Malloc(sizeof(*cont)*pc.numledges) : NULL;
	twin = (cont && pc.numledges) ? plugfuncs->GMalloc(&mod->memgroup, sizeof(*twin)) : NULL;
	if (twin)
	{
		for (i = 0; i < pc.numledges; i++)
			cont[i] = FTECONTENTS_BODY;	//(an array, so the static-prop piece counts stay theirs)
		memset(twin, 0, sizeof(*twin));
		Q_strlcpy(twin->name, mod->name, sizeof(twin->name));
		twin->type = mod->type;
		twin->loadstate = MLS_LOADED;
		ClearBounds(twin->mins, twin->maxs);
		if (VBSP_PhyBrushesT(twin, &trn, &pc, 0, cont, &brushes, &nb, NULL) &&
			(leafs = plugfuncs->Malloc(sizeof(*leafs)*nb)))
		{
			for (i = 0; i < nb; i++)
			{
				leafs[i].type = BIH_BRUSH;
				leafs[i].data.brush = &brushes[i];
				leafs[i].data.contents = brushes[i].contents;
				VectorCopy(brushes[i].absmins, leafs[i].mins);
				VectorCopy(brushes[i].absmaxs, leafs[i].maxs);
				AddPointToBounds(brushes[i].absmins, twin->mins, twin->maxs);
				AddPointToBounds(brushes[i].absmaxs, twin->mins, twin->maxs);
			}
			modfuncs->BIH_Build(twin, leafs, nb);
			plugfuncs->Free(leafs);
			twin->radius = RadiusFromBounds(twin->mins, twin->maxs);
			mod->vphysalt = twin;
		}
		else
		{	//one rejected piece (flat, not convex) leaves the whole model on its triangles at 17
			plugfuncs->GFreeAll(&twin->memgroup);
			Con_DPrintf("%s: .phy pieces refused as brushes; mover 17 keeps its triangle collision\n", mod->name);
		}
	}
	plugfuncs->Free(cont);
	plugfuncs->Free(pc.xyz);
	plugfuncs->Free(pc.idx);
	plugfuncs->Free(pc.ledgestart);
}

/*
FTESurf Patch 257: WHICH HALF of the visibility test rejected the last entity.

VBSP_EdictInFatPVS has two independent rejection paths -- the area/areaportal
walk, and then either the leaf-cluster list or the headnode descent -- and
"PVS culled" does not say which.  They have completely different fixes, and
reading the code cannot settle it: the area walk's outcome depends on the map's
runtime area numbering and the headnode path's on a topnode computed at
run time.

It is a file-static rather than an out-parameter because the function is
published through mod->funcs.EdictInFatPVS (:7186) and its signature is fixed.
Written on every path out; read immediately after the call that set it.
*/
#define VBSP_PVSWHY_VISIBLE		0
#define VBSP_PVSWHY_AREA		1	//the areaportal walk found no connected area
#define VBSP_PVSWHY_LEAFS		2	//none of its clusters is in the view PVS
#define VBSP_PVSWHY_HEADNODE	3	//VBSP_HeadnodeVisible said no
#define VBSP_PVSWHY_MAX			4
static int vbsp_pvs_why;
static const char *vbsp_pvswhy_name[VBSP_PVSWHY_MAX] =
{
	"visible", "area walk", "cluster list", "headnode test"
};
//FTESurf Patch 257: distinct real areas the last VBSP_FindTouchedLeafs box spanned.
//pvscache_t has only two slots for them; more than two means the record is lossy.
static unsigned int vbsp_lasttouch_nareas;

static q2mapsurface_t	nullsurface;

static int		VBSP_NumInlineModels (model_t *model);
static cmodel_t	*VBSP_InlineModel (model_t *model, char *name);
typedef struct
{
	q2cbrush_t *brushes;
	void *found;	//vbsp_bevels_t[count][2]: the brush's, then VBSP_FarBrushFix's
	int count;
	qboolean want, far;
} vbsp_brushjob_t;
#define BRUSHJOB_COUNT 64	//brushes a job
static void QDECL VBSP_FinalizeBrushes(void *ctx, int worker, int idx);
static void *VBSP_BevelSpace(int count);
static void VBSP_BevelsFound(model_t *mod, q2cbrush_t *brush, void *space, int idx);
static q2cbrush_t *VBSP_FarBrushFixed(model_t *mod, const q2cbrush_t *brush, q2cbrushside_t *sides, int numsides, void *space, int idx);
static void	FloodAreaConnections (vbspinfo_t	*prv);

/*
===============================================================================

					MAP LOADING

===============================================================================
*/

static unsigned int VBSP_TranslateContentBits(vbspinfo_t *prv, unsigned int source)
{
	unsigned int ret = 0;
	if (source & 0x0000ffff)
	{
		if (source & 0x0000000f)
		{
			if (source & 0x00000001)	ret |= prv->contentsremap[ 0];
			if (source & 0x00000002)	ret |= prv->contentsremap[ 1];
			if (source & 0x00000004)	ret |= prv->contentsremap[ 2];
			if (source & 0x00000008)	ret |= prv->contentsremap[ 3];
		}
		if (source & 0x000000f0)
		{
			if (source & 0x00000010)	ret |= prv->contentsremap[ 4];
			if (source & 0x00000020)	ret |= prv->contentsremap[ 5];
			if (source & 0x00000040)	ret |= prv->contentsremap[ 6];
			if (source & 0x00000080)	ret |= prv->contentsremap[ 7];
		}
		if (source & 0x000000f00)
		{
			if (source & 0x00000100)	ret |= prv->contentsremap[ 8];
			if (source & 0x00000200)	ret |= prv->contentsremap[ 9];
			if (source & 0x00000400)	ret |= prv->contentsremap[10];
			if (source & 0x00000800)	ret |= prv->contentsremap[11];
		}
		//FTESurf Patch 250: was 0x000000f00, a copy-paste of the nibble gate above,
		//so bits 12-15 were only translated when an unrelated bit 8-11 happened to
		//be set.  CONTENTS_AREAPORTAL (0x8000) is bit 15 and areaportal brushes
		//carry nothing else, so it was dropped on essentially every one in the
		//library.  Vis only -- Q2CONTENTS_AREAPORTAL is in no solid mask, and a
		//gate can only ever remove bits, so this never made anything solid.
		if (source & 0x0000f000)
		{
			if (source & 0x00001000)	ret |= prv->contentsremap[12];
			if (source & 0x00002000)	ret |= prv->contentsremap[13];
			if (source & 0x00004000)	ret |= prv->contentsremap[14];
			if (source & 0x00008000)	ret |= prv->contentsremap[15];
		}
	}
	if (source & 0xffff0000)
	{
		if (source & 0x000f0000)
		{
			if (source & 0x00010000)	ret |= prv->contentsremap[16];
			if (source & 0x00020000)	ret |= prv->contentsremap[17];
			if (source & 0x00040000)	ret |= prv->contentsremap[18];
			if (source & 0x00080000)	ret |= prv->contentsremap[19];
		}
		if (source & 0x00f00000)
		{
			if (source & 0x00100000)	ret |= prv->contentsremap[20];
			if (source & 0x00200000)	ret |= prv->contentsremap[21];
			if (source & 0x00400000)	ret |= prv->contentsremap[22];
			if (source & 0x00800000)	ret |= prv->contentsremap[23];
		}
		if (source & 0x0f000000)
		{
			if (source & 0x01000000)	ret |= prv->contentsremap[24];
			if (source & 0x02000000)	ret |= prv->contentsremap[25];
			if (source & 0x04000000)	ret |= prv->contentsremap[26];
			if (source & 0x08000000)	ret |= prv->contentsremap[27];
		}
		if (source & 0xf0000000)
		{
			if (source & 0x10000000)	ret |= prv->contentsremap[28];
			if (source & 0x20000000)	ret |= prv->contentsremap[29];
			if (source & 0x40000000)	ret |= prv->contentsremap[30];
			if (source & 0x80000000)	ret |= prv->contentsremap[31];
		}
	}
	return ret;
}
static void VBSP_TranslateContentBits_Setup(vbspinfo_t *prv)
{
	size_t i, j;
	char contname[64];
	const char *contremap = hl2_contents_remap->string;
	static const struct {
		const char *name;
		unsigned int contents;
	} knowncontents[] =
	{
		{"empty", FTECONTENTS_EMPTY},
		{"solid", FTECONTENTS_SOLID},
		{"window", FTECONTENTS_WINDOW},
		{"lava", FTECONTENTS_LAVA},
		{"slime", FTECONTENTS_SLIME},
		{"water", FTECONTENTS_WATER},
		{"ladder", FTECONTENTS_LADDER},
		{"playerclip", FTECONTENTS_PLAYERCLIP},
		{"monsterclip", FTECONTENTS_MONSTERCLIP},
		{"clip", FTECONTENTS_PLAYERCLIP|FTECONTENTS_MONSTERCLIP},
		{"body", FTECONTENTS_BODY},
		{"corpse", FTECONTENTS_CORPSE},
		{"detail", FTECONTENTS_DETAIL},
		{"sky", FTECONTENTS_SKY},
		{"Q2SOLID", Q2CONTENTS_SOLID},
		{"Q2WINDOW", Q2CONTENTS_WINDOW},
		{"Q2AUX", Q2CONTENTS_AUX},
		{"Q2LAVA", Q2CONTENTS_LAVA},
		{"Q2SLIME", Q2CONTENTS_SLIME},
		{"Q2WATER", Q2CONTENTS_WATER},
		{"Q2MIST", Q2CONTENTS_MIST},
		{"Q2AREAPORTAL", Q2CONTENTS_AREAPORTAL},
		{"Q2PLAYERCLIP", Q2CONTENTS_PLAYERCLIP},
		{"Q2MONSTERCLIP", Q2CONTENTS_MONSTERCLIP},
		{"Q2CURRENT_0", Q2CONTENTS_CURRENT_0},
		{"Q2CURRENT_90", Q2CONTENTS_CURRENT_90},
		{"Q2CURRENT_180", Q2CONTENTS_CURRENT_180},
		{"Q2CURRENT_270", Q2CONTENTS_CURRENT_270},
		{"Q2CURRENT_UP", Q2CONTENTS_CURRENT_UP},
		{"Q2CURRENT_DOWN", Q2CONTENTS_CURRENT_DOWN},
		{"Q2ORIGIN", Q2CONTENTS_ORIGIN},
		{"Q2MONSTER", Q2CONTENTS_MONSTER},
		{"Q2DEADMONSTER", Q2CONTENTS_DEADMONSTER},
		{"Q2DETAIL", Q2CONTENTS_DETAIL},
		{"Q2TRANSLUCENT", Q2CONTENTS_TRANSLUCENT},
		{"Q2LADDER", Q2CONTENTS_LADDER},
		{"Q3SOLID", Q3CONTENTS_SOLID},
		{"Q3LAVA", Q3CONTENTS_LAVA},
		{"Q3SLIME", Q3CONTENTS_SLIME},
		{"Q3WATER", Q3CONTENTS_WATER},
		{"Q3NOTTEAM1", Q3CONTENTS_NOTTEAM1},
		{"Q3NOTTEAM2", Q3CONTENTS_NOTTEAM2},
		{"Q3NOBOTCLIP", Q3CONTENTS_NOBOTCLIP},
		{"Q3AREAPORTAL", Q3CONTENTS_AREAPORTAL},
		{"Q3PLAYERCLIP", Q3CONTENTS_PLAYERCLIP},
		{"Q3MONSTERCLIP", Q3CONTENTS_MONSTERCLIP},
		{"Q3TELEPORTER", Q3CONTENTS_TELEPORTER},
		{"Q3JUMPPAD", Q3CONTENTS_JUMPPAD},
		{"Q3CLUSTERPORTAL", Q3CONTENTS_CLUSTERPORTAL},
		{"Q3DONOTENTER", Q3CONTENTS_DONOTENTER},
		{"Q3BOTCLIP", Q3CONTENTS_BOTCLIP},
		{"Q3MOVER", Q3CONTENTS_MOVER},
		{"Q3ORIGIN", Q3CONTENTS_ORIGIN},
		{"Q3BODY", Q3CONTENTS_BODY},
		{"Q3CORSE", Q3CONTENTS_CORPSE},
		{"Q3DETAIL", Q3CONTENTS_DETAIL},
		{"Q3STRUCTURAL", Q3CONTENTS_STRUCTURAL},
		{"Q3TRANSLUCENT", Q3CONTENTS_TRANSLUCENT},
		{"Q3TRIGGER", Q3CONTENTS_TRIGGER},
		{"Q3NODROP", Q3CONTENTS_NODROP},
	};
	if (!*contremap)
		for (i = 0; i < 32; i++)
			prv->contentsremap[i] = 1<<i;
	else for (i = 0; i < 32; i++)
	{
		contremap = cmdfuncs->ParseToken(contremap, contname, sizeof(contname), NULL);
		if (!contremap || !*contname)
			prv->contentsremap[i] = 0;
		else
		{
			char *tmp;
			int bit = strtol(contname, &tmp, 10);
			if (!*tmp)
			{
				if (bit >= 0)
					prv->contentsremap[i] = 1<<bit;
			}
			else
			{
				for (j = 0; j < countof(knowncontents); j++)
				{
					if (!Q_strcasecmp(contname, knowncontents[j].name))
					{
						prv->contentsremap[i] = knowncontents[j].contents;
						break;
					}
				}
				if (j == countof(knowncontents))
					Con_Printf(CON_WARNING"%s: Unknown bit name %s\n", hl2_contents_remap->name, contname);
			}
		}
	}
}

static void VBSP_SetParent (mnode_t *node, mnode_t *parent)
{
	node->parent = parent;
	if (node->contents != -1)
		return;
	VBSP_SetParent (node->children[0], node);
	VBSP_SetParent (node->children[1], node);
}

static void VBSP_FindBrushRange (vbspinfo_t	*prv, mnode_t *node, size_t *firstbrush, size_t *lastbrush)
{
	size_t u, b;
	mleaf_t *leaf;
	while (node->contents == -1)
	{	//walk every node to find every leaf...
		VBSP_FindBrushRange(prv, node->children[0], firstbrush, lastbrush);
		node = node->children[1];
	}

	leaf = (mleaf_t*)node;
	for (u = 0; u < leaf->numleafbrushes; u++)
	{
		b = prv->leafbrushes[leaf->firstleafbrush+u]-prv->brushes;
		if (*firstbrush > b)
			*firstbrush = b;
		if (*lastbrush < b+1)
			*lastbrush = b+1;
	}
}

static qboolean VBSP_LoadVertexes (model_t *loadmodel, qbyte *mod_base, vlump_t *l)
{
	dvertex_t	*in;
	mvertex_t	*out;
	size_t			i, count;

	in = (void *)(mod_base + l->fileofs);
	count = l->filelen / sizeof(*in);
	if (l->filelen % sizeof(*in) || count > SANITY_LIMIT(*out))
	{
		Con_Printf (CON_ERROR "VBSP_LoadVertexes: funny lump size in %s\n", loadmodel->name);
		return false;
	}
	out = plugfuncs->GMalloc(&loadmodel->memgroup, count*sizeof(*out));

	loadmodel->vertexes = out;
	loadmodel->numvertexes = count;

	for ( i=0 ; i<count ; i++, in++, out++)
	{
		out->position[0] = LittleFloat (in->point[0]);
		out->position[1] = LittleFloat (in->point[1]);
		out->position[2] = LittleFloat (in->point[2]);
	}

	return true;
}
static qboolean VBSP_LoadEdges (model_t *loadmodel, qbyte *mod_base, vlump_t *l)
{
	medge_t *out;
	size_t 	i, count;
	//Strata v25 (LUMP_EDGES_VERSION 1) widened the vertex indices from 16-bit to 32-bit.
	size_t elemsz = (l->version >= 1) ? sizeof(dledge_t) : sizeof(dsedge_t);

	count = l->filelen / elemsz;
	if (l->filelen % elemsz || count > SANITY_LIMIT(*out))
	{
		Con_Printf ("VBSP_LoadEdges: funny lump size in %s\n", loadmodel->name);
		return false;
	}
	out = plugfuncs->GMalloc(&loadmodel->memgroup, (count + 1) * sizeof(*out));

	loadmodel->edges = out;
	loadmodel->numedges = count;

	if (l->version >= 1)
	{
		dledge_t *in = (void *)(mod_base + l->fileofs);
		for ( i=0 ; i<count ; i++, in++, out++)
		{
			out->v[0] = LittleLong(in->v[0]);
			out->v[1] = LittleLong(in->v[1]);
		}
	}
	else
	{
		dsedge_t *in = (void *)(mod_base + l->fileofs);
		for ( i=0 ; i<count ; i++, in++, out++)
		{
			out->v[0] = (unsigned short)LittleShort(in->v[0]);
			out->v[1] = (unsigned short)LittleShort(in->v[1]);
		}
	}

	return true;
}
static qboolean VBSP_LoadSurfedges (model_t *loadmodel, qbyte *mod_base, vlump_t *l)
{
	size_t		i, count;
	unsigned int		*in, *out;

	in = (void *)(mod_base + l->fileofs);
	count = l->filelen / sizeof(*in);
	if (l->filelen % sizeof(*in) || count > SANITY_LIMIT(*out))
	{
		Con_Printf (CON_ERROR "VBSP_LoadSurfedges: funny lump size in %s\n",loadmodel->name);
		return false;
	}
	out = plugfuncs->GMalloc(&loadmodel->memgroup, count*sizeof(*out));

	loadmodel->surfedges = out;
	loadmodel->numsurfedges = count;

	for ( i=0 ; i<count ; i++)
		out[i] = LittleLong (in[i]);

	return true;
}
static qboolean VBSP_LoadMarksurfaces (model_t *loadmodel, qbyte *mod_base, vlump_t *l)
{
	size_t		i, j, count;
	msurface_t **out;
	//Strata v25 (LUMP_LEAFFACES_VERSION 1) widened leaffaces from 16-bit to 32-bit.
	qboolean wide = (l->version >= 1);
	size_t elemsz = wide ? sizeof(unsigned int) : sizeof(unsigned short);
	unsigned short *ins = (void *)(mod_base + l->fileofs);
	unsigned int   *inl = (void *)(mod_base + l->fileofs);

	count = l->filelen / elemsz;
	if (l->filelen % elemsz || count > SANITY_LIMIT(*out))
	{
		Con_Printf (CON_ERROR "VBSP_LoadMarksurfaces: funny lump size in %s\n",loadmodel->name);
		return false;
	}
	out = plugfuncs->GMalloc(&loadmodel->memgroup, count*sizeof(*out));

	loadmodel->marksurfaces = out;
	loadmodel->nummarksurfaces = count;

	for ( i=0 ; i<count ; i++)
	{
		j = wide ? LittleLong(inl[i]) : (unsigned short)LittleShort(ins[i]);
		if (j >= loadmodel->numsurfaces)
		{
			Con_Printf (CON_ERROR "VBSP_LoadMarksurfaces: bad surface number\n");
			return false;
		}
		out[i] = loadmodel->surfaces + j;
	}

	return true;
}
//FTESurf: LUMP_OVERLAYS (45) -> synthesised info_overlay entities -------------------------------
//Source bakes its info_overlay decals into lump 45 as GEOMETRY, not entities, and this plugin has
//never read the lump: 230 of the 1310 shipped maps carry one, 9702 overlays in total, and every one
//of them currently renders as nothing.  surf_rise alone has 105.
//
//Rather than append real msurface_t's -- which needs mod->surfaces, nummodelsurfaces, the
//marksurfaces array and every leaf's surface range grown in step, the exact coupling the guard
//comment at VBSP_LoadFaces documents after it produced a multi-GB heap corruption -- decode the lump
//into {"classname" "info_overlay" ...} blocks appended to the entity string, and let the EXISTING
//CSQC decal path place them through adddecal_static.  No new builtin, no new lump loader ordering,
//no new renderer path; the failure mode of a bad record is a missing decal and a census line.
//
//The record layout is chosen by the LUMP's OWN version field (lumps[45].version), NOT by the BSP
//header version -- a distinction that cost a day, because 'Strata v25 uses a bigger stride' is true
//by correlation and wrong as a rule:
//   0 -> 352 bytes, nTexInfo int16, facecount+renderorder packed in a u16   (221 maps, 9397 records)
//   1 -> 356 bytes, the same struct with nTexInfo and the packed facecount widened to int32, so
//        every field after +8 shifts by +4                                  (3 maps, 156 records)
//   2 -> 360 bytes, exactly as version 1 plus a trailing int32 (always -1)  (1 map, 4 records)
//   3 -> Strata, and not an array of fixed records at all:
//            int numOverlays; int numFaceIndices; int aFaces[numFaceIndices];
//        followed by numOverlays 108-byte records whose uv points are 2D and whose basis U is an
//        explicit vec3 instead of being smuggled into the uv z components.  (5 maps, 145 records;
//        3 of those 5 are an 8-byte {0,0} stub, i.e. an EMPTY overlay lump that a stride test
//        would happily misread as garbage.)
//In versions 0/1/2 the basis U vector is packed into the Z components of the four uv points --
//U = (uv[0].z, uv[1].z, uv[2].z) -- and uv[3].z is a spare flag (0 on 8952 records, 1.0 on 445).
typedef struct
{
	int		texinfo;
	int		facecount;
	float	flU[2], flV[2];		//(StartU,EndU),(StartV,EndV) texture range over the quad
	float	uv[4][2];			//quad corners, in (U,V) basis coordinates relative to origin
	vec3_t	basisU;
	vec3_t	origin;
	vec3_t	normal;
} vbspoverlay_t;

static void VBSP_ParseOverlayRec(const qbyte *b, unsigned int lumpver, vbspoverlay_t *out)
{
	int i;
	if (lumpver >= 3)
	{	//Strata: 108-byte record, 2D uv points, explicit basis U, faces held in a shared pool
		out->texinfo   = LittleLong(*(const int*)(b+4));
		out->facecount = LittleLong(*(const int*)(b+16));
		for (i = 0; i < 2; i++)	out->flU[i]    = LittleFloat(((const float*)(b+20))[i]);
		for (i = 0; i < 2; i++)	out->flV[i]    = LittleFloat(((const float*)(b+28))[i]);
		for (i = 0; i < 4; i++)
		{
			out->uv[i][0] = LittleFloat(((const float*)(b+36))[i*2+0]);
			out->uv[i][1] = LittleFloat(((const float*)(b+36))[i*2+1]);
		}
		for (i = 0; i < 3; i++)	out->basisU[i] = LittleFloat(((const float*)(b+68))[i]);
		for (i = 0; i < 3; i++)	out->origin[i] = LittleFloat(((const float*)(b+80))[i]);
		for (i = 0; i < 3; i++)	out->normal[i] = LittleFloat(((const float*)(b+92))[i]);
	}
	else
	{
		const size_t o = lumpver ? 4 : 0;	//versions 1/2 widen the header, shifting everything after it
		if (lumpver)
		{
			out->texinfo   = LittleLong(*(const int*)(b+4));
			out->facecount = LittleLong(*(const int*)(b+8)) & 0x3fff;	//high 2 bits are the render order
		}
		else
		{
			out->texinfo   = (short)LittleShort(*(const short*)(b+4));
			out->facecount = (unsigned short)LittleShort(*(const short*)(b+6)) & 0x3fff;
		}
		for (i = 0; i < 2; i++)	out->flU[i] = LittleFloat(((const float*)(b+264+o))[i]);
		for (i = 0; i < 2; i++)	out->flV[i] = LittleFloat(((const float*)(b+272+o))[i]);
		for (i = 0; i < 4; i++)
		{
			out->uv[i][0] = LittleFloat(((const float*)(b+280+o))[i*3+0]);
			out->uv[i][1] = LittleFloat(((const float*)(b+280+o))[i*3+1]);
			if (i < 3)
				out->basisU[i] = LittleFloat(((const float*)(b+280+o))[i*3+2]);
		}
		for (i = 0; i < 3; i++)	out->origin[i] = LittleFloat(((const float*)(b+328+o))[i]);
		for (i = 0; i < 3; i++)	out->normal[i] = LittleFloat(((const float*)(b+340+o))[i]);
	}
}

//Turn one decoded record into an info_overlay block.  Returns the number of bytes written (0 = the
//record was rejected).  Everything the CSQC arm needs is resolved to world space HERE, because this
//is where the format knowledge lives; what remains in QC is policy (which of these to place).
static size_t VBSP_EmitOverlayEnt(model_t *mod, const vbspoverlay_t *o, char *out, size_t outsize)
{
	vec3_t U, V, N, imageup, centre;
	float du, dv, su, tv, d, W, H, shear, span;
	float lo[2], hi[2], mid[2], srange[2], trange[2];
	int i, sgnV;
	const char *material;

	if (o->texinfo < 0 || o->texinfo >= mod->numtexinfo)
		return 0;
	if (!mod->texinfo[o->texinfo].texture)
		return 0;
	material = mod->texinfo[o->texinfo].texture->name;
	if (!*material)
		return 0;

	VectorCopy(o->normal, N);
	if (VectorNormalize(N) < 0.5)
		return 0;
	//Re-orthogonalise U rather than assert it: what_is_this.bsp ships 5 overlays whose packed U is
	//either not unit (|U| = 0.696) or very nearly PARALLEL to N (|U.N| up to 0.9976), and V = NxU
	//collapses to zero there.  Every other map in the library is within 6e-5 of perfect.
	VectorCopy(o->basisU, U);
	d = DotProduct(U, N);
	VectorMA(U, -d, N, U);
	if (VectorNormalize(U) < 0.5)
		return 0;	//U was parallel to N -- no recoverable tangent frame
	CrossProduct(N, U, V);

	//Bounding rectangle of the quad in basis space, so a sheared or trapezoidal quad degrades to its
	//bounding box instead of being dropped.  `shear` reports how far it actually is from a rectangle
	//so the QC side can decide; 93% of the library is exact to 1e-6 and 97.85% within 10%.
	lo[0] = hi[0] = o->uv[0][0];
	lo[1] = hi[1] = o->uv[0][1];
	for (i = 1; i < 4; i++)
	{
		if (o->uv[i][0] < lo[0]) lo[0] = o->uv[i][0];
		if (o->uv[i][0] > hi[0]) hi[0] = o->uv[i][0];
		if (o->uv[i][1] < lo[1]) lo[1] = o->uv[i][1];
		if (o->uv[i][1] > hi[1]) hi[1] = o->uv[i][1];
	}
	W = hi[0]-lo[0];
	H = hi[1]-lo[1];
	if (W <= 0 || H <= 0)
		return 0;	//degenerate quad
	mid[0] = 0.5*(lo[0]+hi[0]);
	mid[1] = 0.5*(lo[1]+hi[1]);

	span = (W > H) ? W : H;
	shear = fabs(o->uv[1][0]-o->uv[0][0]);
	d = fabs(o->uv[2][0]-o->uv[3][0]);	if (d > shear) shear = d;
	d = fabs(o->uv[3][1]-o->uv[0][1]);	if (d > shear) shear = d;
	d = fabs(o->uv[2][1]-o->uv[1][1]);	if (d > shear) shear = d;
	shear /= span;

	//Source's corner order is c0=(s0,t0) c1=(s0,t1) c2=(s1,t1) c3=(s1,t0), so texture-s runs c0->c3
	//and pairs with flU, texture-t runs c0->c1 and pairs with flV.  su/tv are the basis-space spans
	//those two ranges are laid across.
	du = o->flU[1]-o->flU[0];
	dv = o->flV[1]-o->flV[0];
	su = o->uv[3][0]-o->uv[0][0];
	tv = o->uv[1][1]-o->uv[0][1];
	if (su == 0 || tv == 0)
		return 0;	//a degenerate texture mapping: no direction for one of the axes
	sgnV = (tv*dv > 0) ? 1 : -1;
	VectorScale(V, (float)-sgnV, imageup);	//world-space direction of image-UP

	/*
	  The texture range the ENGINE must map across the footprint, which is not the same thing as
	  flU/flV: the engine's s axis runs one way across the quad and Source's u axis runs the other
	  whenever the overlay is mirrored, and only a range with s1 < s0 can say so.

	  Working it out rather than case-splitting on signs.  With up = N and side = imageup, the frame
	  the engine builds is
	      axis[0] = -N        axis[2] = imageup = -sgnV*V        axis[1] = axis[0] x axis[2] = -sgnV*U
	  and s runs 0..1 along +axis[1], t runs 0..1 along -axis[2].  So in basis coordinates measured
	  from the quad centre, s=0 sits at u = +sgnV*W/2 and s=1 at u = -sgnV*W/2; t=0 sits at
	  v = -sgnV*H/2 and t=1 at v = +sgnV*H/2.  Evaluating Source's own linear texture map at those
	  four points gives the range directly, and it comes out as the identity (0,1),(0,1) for both of
	  the two conventions that cover 99% of the library -- which is the check that this is right.
	*/
	srange[0] = o->flU[0] + (mid[0] + sgnV*0.5*W - o->uv[0][0]) * du/su;
	srange[1] = o->flU[0] + (mid[0] - sgnV*0.5*W - o->uv[0][0]) * du/su;
	trange[0] = o->flV[0] + (mid[1] - sgnV*0.5*H - o->uv[0][1]) * dv/tv;
	trange[1] = o->flV[0] + (mid[1] + sgnV*0.5*H - o->uv[0][1]) * dv/tv;

	//The quad centre, in world space.  Measured centred on vecOrigin for 9397 of 9397 records, but
	//deriving it costs nothing and is correct for the one that is not.
	VectorCopy(o->origin, centre);
	VectorMA(centre, mid[0], U, centre);
	VectorMA(centre, mid[1], V, centre);

	//Q_snprintfz returns TRUE when it truncated; a half-written block would corrupt the entity string
	//(an unterminated brace swallows everything after it), so refuse the record instead.
	if (Q_snprintfz(out, outsize,
		"{\n"
		"\"classname\" \"info_overlay\"\n"
		"\"material\" \"%s\"\n"
		"\"origin\" \"%g %g %g\"\n"
		"\"normal\" \"%g %g %g\"\n"
		"\"imageup\" \"%g %g %g\"\n"
		"\"extent\" \"%g %g\"\n"
		"\"srange\" \"%g %g\"\n"
		"\"trange\" \"%g %g\"\n"
		"\"shear\" \"%g\"\n"
		"\"faces\" \"%i\"\n"
		"}\n",
		material,
		centre[0], centre[1], centre[2],
		N[0], N[1], N[2],
		imageup[0], imageup[1], imageup[2],
		W, H,
		srange[0], srange[1],
		trange[0], trange[1],
		shear,
		o->facecount))
		return 0;
	return strlen(out);
}

/*
================================================================================
FTESurf Patch 288: color_correction -- the whole-screen grade FTE never applied.

Reported as part of the portal-particle message: "they are slightly to small and
wayy to blue.  maybe the hue is actually colourcorrection, maybe they actually
white."

The hunch was right, and it is the reason the particles are not retuned by hand.
surf_tensor2's PCF genuinely is blue and its particle texture is provably neutral
(reflectivity R=G=B exactly), so the particles are correct as authored.  What was
missing is everything AROUND them: the map runs two color_correction entities
over the whole frame, so in Source the entire scene is graded cool and they do
not stand out.  Before this the only mention of the feature anywhere in the
engine was $toolcolorcorrection sitting in mat_vmt.c's ignore list.

WHAT IS IMPLEMENTED, and it is narrow on purpose:

  minfalloff -1 / maxfalloff -1   global, no distance term -- weight is maxweight.
                                  That is both of tensor2's and the common idiom.
  StartDisabled 1 + a logic_auto  OnMapSpawn "<targetname>,Enable" counts as
                                  enabled at load.  That is how tensor2 turns
                                  both of its on and it is what a naive reader
                                  would get wrong: taking StartDisabled at face
                                  value produces a map with a grade that never
                                  applies, and looks exactly like a map with no
                                  grade.

WHAT IS DECLINED, counted rather than ignored:

  a real falloff                  needs a per-pixel distance to the entity, which
                                  nothing has measured a need for.
  color_correction_volume         needs a volume test; 4 maps in the library.
  more than CC_MAX at once        4 is the library maximum; the counter says so
                                  if that is ever wrong.
  fadeInDuration / Disable at
  runtime                         the weights are baked into the shader, so a map
                                  that animates its grade holds the final value.

A DECLINED FEATURE THAT DRAWS NOTHING IS INDISTINGUISHABLE FROM ONE THAT IS NOT
THERE, which is why every one of those has a number in the census line.
================================================================================
*/
#define CC_MAX			4		//the library's maximum simultaneously active
#define CC_ENABLERS		16		//logic_auto Enable targets we will remember
#define CC_KEY			64

static cvar_t *hl2_colourcorrection;	//registered beside hl2_twoframes
static cvar_t *hl2_underwateroverlay;	//FTESurf Patch 1013, registered beside hl2_colourcorrection
static char  cc_shader[MAX_QPATH];		//"" when this map has no grade
static char  cc_script[1024];			//handed to the material loader on demand
static float cc_w[CC_MAX];				//the accepted weights, in pass order
static int   cc_n;						//how many LUTs the shader samples
static int   cc_seen, cc_over, cc_falloff, cc_disabled, cc_volumes;

//The generated shader is handed over by mat_vmt.c's material loader, because a
//plugin has no other way to define a shader by name.  See Shader_LoadVMT.
const char *VBSP_ColourCorrectScript(const char *name)
{
	if (!*cc_shader || strcmp(name, cc_shader))
		return NULL;
	return cc_script;
}

static void VBSP_LoadColourCorrection(model_t *loadmodel, const qbyte *entdata, size_t entlen)
{
	struct
	{
		char file[MAX_QPATH];
		char target[CC_KEY];
		float weight;
		float minfall, maxfall;
		int disabled;
	} cc[CC_MAX*4];		//room to SEE more than we can use, so cc_over is honest
	char enabler[CC_ENABLERS][CC_KEY];
	char passes[768];
	char tmp[MAX_QPATH+64];
	int enablers = 0, found = 0;
	char *text, *data;
	char token[1024];
	char key[CC_KEY];
	unsigned int hash;
	char base[MAX_QPATH];
	float maphue, mapsat;
	int i, j;

	passes[0] = 0;

	cc_shader[0] = 0;
	cc_script[0] = 0;
	cc_n = cc_seen = cc_over = cc_falloff = cc_disabled = cc_volumes = 0;
	cvarfuncs->SetFloat("hl2_colour_luts", 0);
	cvarfuncs->SetFloat("hl2_colour_maphue", 0);

	//Cleared even when the feature is off, and this is not defensive noise: the
	//cvar is machine-set and persists across a map change, so a map with no
	//grade MUST write "" or it inherits the previous map's.
	if (!hl2_colourcorrection || !hl2_colourcorrection->ival)
	{
		cvarfuncs->ForceSetString("r_colourcorrection", "");
		return;
	}

	//A NUL-terminated copy, because 3 of the 1310 shipped maps do not store the
	//terminator inside the lump and ParseToken would run off the end of it.
	text = plugfuncs->Malloc(entlen+1);
	if (!text)
		return;
	memcpy(text, entdata, entlen);
	text[entlen] = 0;

	data = text;
	for (;;)
	{
		char classname[CC_KEY] = "";
		char target[CC_KEY] = "";
		char file[MAX_QPATH] = "";
		char onmapspawn[CC_ENABLERS][CC_KEY];
		int spawns = 0;
		float weight = 1, minfall = -1, maxfall = -1;
		int disabled = 0;

		data = cmdfuncs->ParseToken(data, token, sizeof(token), NULL);
		if (!data)
			break;
		if (*token != '{')
			continue;

		for (;;)
		{
			data = cmdfuncs->ParseToken(data, key, sizeof(key), NULL);
			if (!data || *key == '}')
				break;
			data = cmdfuncs->ParseToken(data, token, sizeof(token), NULL);
			if (!data)
				break;

			if (!Q_strcasecmp(key, "classname"))		Q_strlcpy(classname, token, sizeof(classname));
			else if (!Q_strcasecmp(key, "targetname"))	Q_strlcpy(target, token, sizeof(target));
			else if (!Q_strcasecmp(key, "filename"))	Q_strlcpy(file, token, sizeof(file));
			else if (!Q_strcasecmp(key, "maxweight"))	weight = atof(token);
			else if (!Q_strcasecmp(key, "minfalloff"))	minfall = atof(token);
			else if (!Q_strcasecmp(key, "maxfalloff"))	maxfall = atof(token);
			else if (!Q_strcasecmp(key, "StartDisabled"))	disabled = atoi(token);
			else if (!Q_strcasecmp(key, "OnMapSpawn") && spawns < CC_ENABLERS)
				Q_strlcpy(onmapspawn[spawns++], token, CC_KEY);
		}

		if (!Q_strcasecmp(classname, "logic_auto"))
		{
			/*
			"<target>,<input>,<param>,<delay>,<times>" -- comma separated, and
			the ONLY one that matters here is Enable.  Read rather than assumed:
			tensor2's logic_auto fires four OnMapSpawn outputs and three of them
			go to the env_tonemap_controller.
			*/
			for (i = 0; i < spawns; i++)
			{
				char *c = strchr(onmapspawn[i], ',');
				if (!c)
					continue;
				*c++ = 0;
				if (Q_strncasecmp(c, "Enable", 6) || (c[6] && c[6] != ','))
					continue;
				if (enablers < CC_ENABLERS && *onmapspawn[i])
					Q_strlcpy(enabler[enablers++], onmapspawn[i], CC_KEY);
			}
			continue;
		}
		if (!Q_strcasecmp(classname, "color_correction_volume"))
		{
			cc_volumes++;
			continue;
		}
		if (Q_strcasecmp(classname, "color_correction") || !*file)
			continue;

		cc_seen++;
		if (found < countof(cc))
		{
			const char *part = file, *p;
			for (p = file; *p; p++)
				if (*p == '/' || *p == '\\')
					part = p + 1;
			Q_strlcpy(cc[found].file, file, sizeof(cc[found].file));
			//Source maps can omit .raw; the generic image search must not
			//guess it for unrelated textures. Preserve explicit extensions.
			if (!strchr(part, '.'))
				Q_strlcat(cc[found].file, ".raw", sizeof(cc[found].file));
			Q_strlcpy(cc[found].target, target, sizeof(cc[found].target));
			cc[found].weight = weight;
			cc[found].minfall = minfall;
			cc[found].maxfall = maxfall;
			cc[found].disabled = disabled;
			found++;
		}
	}
	plugfuncs->Free(text);

	//Resolve in a second pass, because a logic_auto may be written either side of
	//the entity it enables and the lump has no ordering guarantee.
	hash = 2166136261u;	//FNV-1a
	for (i = 0; i < found; i++)
	{
		const char *s;

		if (cc[i].minfall != -1 || cc[i].maxfall != -1)
		{
			cc_falloff++;
			continue;
		}
		if (cc[i].disabled)
		{
			for (j = 0; j < enablers; j++)
				if (*cc[i].target && !Q_strcasecmp(enabler[j], cc[i].target))
					break;
			if (j == enablers)
			{
				cc_disabled++;
				continue;
			}
		}
		if (cc[i].weight <= 0)
			continue;	//an explicit zero is off, and not worth a sampler
		if (cc_n >= CC_MAX)
		{
			cc_over++;
			continue;
		}

		//$clamp because a LUT edge must NOT wrap -- a wrapped white would sample
		//black -- and $linear because trilinear interpolation between the 32
		//grid points is the entire reason a 32-cube is enough.
		Q_snprintfz(tmp, sizeof(tmp),
			"\t{\n\t\tmap \"$3d:$clamp:$linear:%s\"\n\t\tnodepthtest\n\t}\n", cc[i].file);
		Q_strlcat(passes, tmp, sizeof(passes));
		for (s = cc[i].file; *s; s++)
			hash = (hash ^ (unsigned char)*s) * 16777619u;
		hash = (hash ^ (unsigned int)(cc[i].weight * 10000)) * 16777619u;
		cc_w[cc_n] = cc[i].weight;
		cc_n++;
	}

	//Patch 538: also generate a screen-only hue program for ungraded maps.
	//The renderer bypasses neutral/no-LUT programs: no gratuitous FBO pass.
	cvarfuncs->SetFloat("hl2_colour_luts", cc_n);

	/*
	THE NAME HAS TO BE CONTENT-DERIVED.  R_LoadShader returns an EXISTING shader
	when one already carries the name and discards the body it was handed, so a
	fixed name would give the second graded map of a session the first one's
	grade -- silently, and only on the second map, which is the worst way to find
	a bug like that.  Map base name for legibility, FNV-1a of the files and their
	weights for correctness.
	*/
	//"maps/surf_tensor2.bsp" -> "surf_tensor2".  COM_FileBase is engine-only --
	//a plugin is a separately linked shared object and sees only the function
	//tables, so calling it links but does not load.  Same open-coded strip
	//VBSP_LoadCubemaps uses and records at :9061.
	{
		char *s = strrchr(loadmodel->name, '/');
		Q_strlcpy(base, s ? s+1 : loadmodel->name, sizeof(base));
		s = strrchr(base, '.');
		if (s)
			*s = 0;
	}
	maphue = !Q_strcasecmp(base, "surf_sidistic") ? 195 : 0;
	mapsat = !Q_strcasecmp(base, "surf_sidistic") ? 0.65f : 1;
	cvarfuncs->SetFloat("hl2_colour_maphue", maphue);
	hash = (hash ^ (unsigned int)(maphue * 100)) * 16777619u;
	hash = (hash ^ (unsigned int)(mapsat * 10000)) * 16777619u;
	Q_snprintfz(cc_shader, sizeof(cc_shader), "ftesurf/cc/%s_%08x", base, hash);

	/*
	The pass list was built above while the weights were being resolved; the
	program line needs the final count, so the script is assembled only now.

	NO `affine` AND NO `nomipmaps`, and the first version had both.  They are
	copied from gl_rmain.c's own scenepp_gamma and scenepp_antialias scripts,
	which is where anyone would look for the shape of a post-process shader --
	and this parser does not know either of them at the top level:

	    Unknown shader directive parsing ftesurf/cc/...: "affine"
	    Unknown shader directive parsing ftesurf/cc/...: "nomipmaps"
	    <code>: unexpected indentation in ftesurf/cc/...

	That third line is the damage.  An unrecognised top-level token leaves the
	parser positioned inside a PASS, so the next `{` is read as a nested brace
	and gl_shader.c:5761 eats the whole block to resynchronise -- which silently
	throws a pass away.  The shader came out `prog 0 passes 3` with no LUT ever
	loaded and no colour change on screen at all.

	Neither was needed: nothing here is affine-mapped, and a PTI_3D arrives with
	mipcount 1 from a loader that cannot be asked for more ("we can't generate
	3d mips" -- merged.h).
	*/
	{
		char args[256];
		int k;
		Q_snprintfz(args, sizeof(args), "#MAPHUE=%g#MAPSAT=%g", maphue, mapsat);
		if (cc_n)
			Q_strlcat(args, "#LUT0", sizeof(args));
		for (k = 0; k < cc_n; k++)
		{
			Q_snprintfz(tmp, sizeof(tmp), "#W%i=%f", k, cc_w[k]);
			Q_strlcat(args, tmp, sizeof(args));
			if (k)
			{
				Q_snprintfz(tmp, sizeof(tmp), "#LUT%i", k);
				Q_strlcat(args, tmp, sizeof(args));
			}
		}
		/*
		NO OPENING BRACE, AND THAT IS THE WHOLE BUG THE FIRST TWO RUNS HAD.

		gl_rmain.c's own post-process scripts are written as complete shaders --
		"{\n program fxaa\n { map $sourcecolour } \n}\n" -- because they go
		through R_RegisterShader.  A material loader's script does NOT: it
		arrives at Shader_LoadMaterialString -> Shader_ReadShader, which begins
		parsing INSIDE the shader body (gl_shader.c:8321-8325).  There, a `{` at
		the top level opens a PASS and a `}` ends the shader.  So the body runs
		from the first directive to a single closing brace, which is exactly the
		shape every mat_vmt.c arm emits and why none of them start with one.

		With the extra brace the whole shader became one pass: `program` is also
		a pass keyword (:4847), so it bound pass->prog and left shader->prog
		NULL; the next `{` was then a brace inside a pass, which :5761 eats to
		resynchronise.  The symptom was exact and completely opaque --

		    <code>: unexpected indentation in ftesurf/cc/surf_tensor2_ef3661e2
		    [shader] ftesurf/cc/surf_tensor2_ef3661e2  sort 5 prog 0 passes 3

		-- three passes, no program, no LUT ever requested, and not one pixel
		different on screen with the grade "on".
		*/
		Q_snprintfz(cc_script, sizeof(cc_script),
			"\tif $vulkan\n"
			"\t\tprogram \"vmt/ccorrect%d%s\"\n"
			"\telse\n"
			"\t\tprogram \"vmt/ccorrect%s\"\n"
			"\tendif\n"
			"\t{\n\t\tmap $sourcecolour\n\t\tnodepthtest\n\t}\n"
			"%s"
			"}\n",
			cc_n, args, args, passes);
	}

	cvarfuncs->ForceSetString("r_colourcorrection", cc_shader);
	Con_DPrintf("[cc] %s generated as %s:\n%s", loadmodel->name, cc_shader, cc_script);
}

#ifdef HAVE_CLIENT
//FTESurf Patch 1729: water_lod_control's distances into r_cheapwaterstart/end (the engine's; vmt/water #CHEAPLODMAP
//and GLBE_WaterLodCheap read them), the last one as Source's C_WaterLODControl writes the view's pair on each. Without
//one 0/0: no cutoff (Source's view keeps 0/0.1 or the previous map's, but this is not its rule anyway; see hl2_water_lod).
static void VBSP_LoadWaterLod(const qbyte *entdata, size_t entlen)
{
	char key[64], token[1024], cls[64];
	float start = 0, end = 0, s, e;
	char *text, *data;
	text = plugfuncs->Malloc(entlen+1);
	if (text)
	{
		memcpy(text, entdata, entlen);
		text[entlen] = 0;
		for (data = text; (data = cmdfuncs->ParseToken(data, token, sizeof(token), NULL)); )
		{
			if (*token != '{')
				continue;
			*cls = 0;
			s = 0;
			e = 0.1f;
			while ((data = cmdfuncs->ParseToken(data, key, sizeof(key), NULL)) && *key != '}')
			{
				if (!(data = cmdfuncs->ParseToken(data, token, sizeof(token), NULL)))
					break;
				if (!Q_strcasecmp(key, "classname"))
					Q_strlcpy(cls, token, sizeof(cls));
				else if (!Q_strcasecmp(key, "cheapwaterstartdistance"))
					s = atof(token);
				else if (!Q_strcasecmp(key, "cheapwaterenddistance"))
					e = atof(token);
			}
			if (!Q_strcasecmp(cls, "water_lod_control"))
			{
				start = s;
				end = e;
			}
			if (!data)
				break;
		}
		plugfuncs->Free(text);
	}
	cvarfuncs->SetFloat("r_cheapwaterstart", start);
	cvarfuncs->SetFloat("r_cheapwaterend", end);
}

//FTESurf Patch 1038: worldspawn's "detailmaterial" and env_detail_controller's fade distances.
static void VBSP_LoadDetailKeys(model_t *mod, const qbyte *entdata, size_t entlen)
{
	vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
	char key[256], token[1024], *text, *data;

	Q_strlcpy(prv->detailmaterial, "detail/detailsprites", sizeof(prv->detailmaterial));
	prv->detailfadestart = prv->detailfadeend = -1;
	text = plugfuncs->Malloc(entlen+1);	//NUL-terminated, as VBSP_LoadColourCorrection's
	if (!text)
		return;
	memcpy(text, entdata, entlen);
	text[entlen] = 0;
	for (data = text; ; )
	{
		char classname[64] = "", mat[MAX_QPATH] = "";
		float fmin = 0, fmax = 0;	//a key the controller lacks is 0 in Source, not the FGD default

		data = cmdfuncs->ParseToken(data, token, sizeof(token), NULL);
		if (!data)
			break;
		if (*token != '{')
			continue;
		for (;;)
		{
			data = cmdfuncs->ParseToken(data, key, sizeof(key), NULL);
			if (!data || *key == '}')
				break;
			data = cmdfuncs->ParseToken(data, token, sizeof(token), NULL);
			if (!data)
				break;
			if (!Q_strcasecmp(key, "classname"))			Q_strlcpy(classname, token, sizeof(classname));
			else if (!Q_strcasecmp(key, "detailmaterial"))	Q_strlcpy(mat, token, sizeof(mat));
			else if (!Q_strcasecmp(key, "fademindist"))		fmin = atof(token);
			else if (!Q_strcasecmp(key, "fademaxdist"))		fmax = atof(token);
		}
		if (!Q_strcasecmp(classname, "worldspawn") && *mat)
			Q_strlcpy(prv->detailmaterial, mat, sizeof(prv->detailmaterial));
		else if (!Q_strcasecmp(classname, "env_cascade_light"))
			prv->csm = true;	//FTESurf Patch 1760
		else if (!Q_strcasecmp(classname, "env_detail_controller"))
		{
			prv->detailfadestart = fmin;
			prv->detailfadeend = fmax;
		}
		if (!data)
			break;
	}
	plugfuncs->Free(text);
}
#endif

static qboolean VBSP_LoadEntities (model_t *loadmodel, qbyte *mod_base, vlump_t *lumps)
{
	vlump_t *l = &lumps[VLUMP_ENTITIES];
	const qbyte *entdata = mod_base + l->fileofs;
	const qbyte *ov;
	size_t entlen, ovlen, recbase, stride, need, used;
	unsigned int ovver;
	int count, i, emitted = 0;
	char *buf;
	qboolean ok;

	/*
	FTESurf Patch 288.  FIRST, and before every one of the four early returns
	below -- the overlay path bails out on maps with no overlay lump, on a lump
	whose layout does not match, and on a lump with zero records, and a map may
	perfectly well have a colour grade and none of those.  Putting this after any
	of them would grade some maps and not others for a reason that has nothing to
	do with colour.
	*/
	VBSP_LoadColourCorrection(loadmodel, entdata, l->filelen);
#ifdef HAVE_CLIENT
	VBSP_LoadDetailKeys(loadmodel, entdata, l->filelen);	//FTESurf Patch 1038
	VBSP_LoadWaterLod(entdata, l->filelen);	//FTESurf Patch 1729
#endif

	if (!hl2_overlays || !hl2_overlays->value)
		return modfuncs->LoadEntities(loadmodel, entdata, l->filelen);

	ovlen = lumps[VLUMP_OVERLAYS].filelen;
	ovver = lumps[VLUMP_OVERLAYS].version;
	ov    = mod_base + lumps[VLUMP_OVERLAYS].fileofs;
	if (!ovlen)
		return modfuncs->LoadEntities(loadmodel, entdata, l->filelen);

	if (ovver >= 3)
	{
		int numfaceidx;
		if (ovlen < 8)
		{
			Con_Printf(CON_WARNING "VBSP: overlay lump (version %u) is %u bytes, too short for its header, in %s\n", ovver, (unsigned)ovlen, loadmodel->name);
			return modfuncs->LoadEntities(loadmodel, entdata, l->filelen);
		}
		count      = LittleLong(((const int*)ov)[0]);
		numfaceidx = LittleLong(((const int*)ov)[1]);
		stride     = 108;
		recbase    = 8 + 4*(size_t)numfaceidx;
		if (count < 0 || numfaceidx < 0 || recbase + (size_t)count*stride != ovlen)
		{
			Con_Printf(CON_WARNING "VBSP: overlay lump version %u does not match the Strata layout (%u overlays, %u face indices, %u bytes) in %s -- overlays skipped\n",
						ovver, (unsigned)count, (unsigned)numfaceidx, (unsigned)ovlen, loadmodel->name);
			return modfuncs->LoadEntities(loadmodel, entdata, l->filelen);
		}
	}
	else
	{
		stride  = (ovver == 0) ? 352 : (ovver == 1) ? 356 : 360;
		recbase = 0;
		if (ovlen % stride)
		{
			Con_Printf(CON_WARNING "VBSP: overlay lump version %u is %u bytes, not a multiple of its %u-byte record, in %s -- overlays skipped\n",
						ovver, (unsigned)ovlen, (unsigned)stride, loadmodel->name);
			return modfuncs->LoadEntities(loadmodel, entdata, l->filelen);
		}
		count = ovlen/stride;
	}
	if (!count)
		return modfuncs->LoadEntities(loadmodel, entdata, l->filelen);

	//1307 of the 1310 shipped maps store a trailing NUL byte INSIDE the entity lump.  Text appended
	//after it is invisible to every parser -- the engine's own COM_ParseOut and the CSQC
	//getentitytoken path (QCC_COM_Parse) both stop dead at the first NUL and report no error -- so
	//the synthesis would silently do nothing.  Trim first.  Only on this path: with the feature off,
	//the original filelen is passed through untouched so the kill switch is exact.
	entlen = l->filelen;
	while (entlen && !entdata[entlen-1])
		entlen--;

	need = entlen + (size_t)count*512 + 2;
	buf = plugfuncs->Malloc(need);
	if (!buf)
		return modfuncs->LoadEntities(loadmodel, entdata, l->filelen);
	memcpy(buf, entdata, entlen);
	used = entlen;
	if (used && buf[used-1] != '\n')
		buf[used++] = '\n';

	for (i = 0; i < count; i++)
	{
		vbspoverlay_t o;
		size_t n;
		VBSP_ParseOverlayRec(ov + recbase + (size_t)i*stride, ovver, &o);
		n = VBSP_EmitOverlayEnt(loadmodel, &o, buf+used, need-used);
		if (n)
		{
			used += n;
			emitted++;
		}
	}

	Con_DPrintf("VBSP: %s: %i of %i baked overlays synthesised as info_overlay (lump 45 version %u)\n",
				loadmodel->name, emitted, count, ovver);

	//LoadEntities (Mod_LoadEntitiesBlob) COPIES the blob into its own Z_Malloc block and
	//NUL-terminates it, so this temporary can go straight back.
	ok = modfuncs->LoadEntities(loadmodel, buf, used);
	plugfuncs->Free(buf);
	return ok;
}

/*
=================
CMod_LoadSubmodels
=================
*/
static qboolean VBSP_LoadSubmodels (model_t *loadmodel, qbyte *mod_base, vlump_t *l)
{
	vbspinfo_t	*prv = (vbspinfo_t*)loadmodel->meshinfo;
	q2dmodel_t	*in;
	cmodel_t	*out;
	int			i, j, count;
	size_t		firstbrush, lastbrush;

	in = (void *)(mod_base + l->fileofs);
	if (l->filelen % sizeof(*in))
	{
		Con_Printf (CON_ERROR "VBSP_LoadSubmodels: funny lump size\n");
		return false;
	}
	count = l->filelen / sizeof(*in);

	if (count < 1)
	{
		Con_Printf (CON_ERROR "Map with no models\n");
		return false;
	}
	if (count > SANITY_MAX_Q2MAP_MODELS)
	{
		Con_Printf (CON_ERROR "Map has too many models\n");
		return false;
	}

	out = prv->cmodels = plugfuncs->GMalloc(&loadmodel->memgroup, count * sizeof(*prv->cmodels));
	prv->numcmodels = count;

	for (i=0 ; i<count ; i++, in++, out++)
	{
		for (j=0 ; j<3 ; j++)
		{	// spread the mins / maxs by a pixel
			out->mins[j] = LittleFloat (in->mins[j]) - 1;
			out->maxs[j] = LittleFloat (in->maxs[j]) + 1;
			out->origin[j] = LittleFloat (in->origin[j]);
		}
		out->headnode = loadmodel->nodes + LittleLong (in->headnode);
		out->firstsurface = LittleLong (in->firstface);
		out->numsurfaces = LittleLong (in->numfaces);


		firstbrush = ~0u;
		lastbrush = 0u;
		VBSP_FindBrushRange(prv, out->headnode, &firstbrush, &lastbrush);
		if (lastbrush > firstbrush)
		{
			out->firstbrush = firstbrush;
			out->num_brushes = lastbrush-firstbrush;
		}
	}

	AddPointToBounds(prv->cmodels[0].mins, loadmodel->mins, loadmodel->maxs);
	AddPointToBounds(prv->cmodels[0].maxs, loadmodel->mins, loadmodel->maxs);

	return true;
}

/*
=================
CMod_LoadBrushes

=================
*/
static qboolean VBSP_LoadBrushes (model_t *mod, qbyte *mod_base, vlump_t *l)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	q2dbrush_t	*in;
	q2cbrush_t	*out;
	int			i, count;
	vbsp_brushjob_t job;

	in = (void *)(mod_base + l->fileofs);
	if (l->filelen % sizeof(*in))
	{
		Con_Printf (CON_ERROR "VBSP_LoadBrushes: funny lump size\n");
		return false;
	}
	count = l->filelen / sizeof(*in);

	if (count > SANITY_LIMIT(*out))
	{
		Con_Printf (CON_ERROR "Map has too many brushes");
		return false;
	}

	prv->brushes = plugfuncs->GMalloc(&mod->memgroup, sizeof(*out) * (count+1));
	prv->brushlightopaque = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->brushlightopaque) * (count+1));
	prv->brushvisopaque = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->brushvisopaque) * (count+1));

	out = prv->brushes;

	prv->numbrushes = count;
	//FTESurf Patch 1748: an exe without tail 1748 has no BIH_BRUSHPAIR and no model_t farfix fields
	prv->brushfarfix = vbsp_tail1748 ? plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->brushfarfix) * (count+1)) : NULL;

	/*Patch 318: reset here rather than at map load, because this is the one
	  place the counters are filled and submodel brushes come out of the same
	  lump -- there is no second pass to double-count. */
	vbsp_stat_bevelbrushes = vbsp_stat_bevelplanes = vbsp_stat_bevelfull = 0;

	job.brushes = out;
	job.count = count;
	job.want = !hl2_brushbevels || hl2_brushbevels->ival;
	job.far = job.want && prv->brushfarfix;
	job.found = VBSP_BevelSpace(count);
	if (!job.found)
		return false;
	for (i=0 ; i<count ; i++)
	{
		//FIXME: missing bounds checks
		out[i].brushside = &prv->brushsides[LittleLong(in[i].firstside)];
		out[i].numsides = LittleLong(in[i].numsides);
	}
	if (parallelfuncs)
		parallelfuncs->For(VBSP_FinalizeBrushes, &job, (count+BRUSHJOB_COUNT-1)/BRUSHJOB_COUNT);
	else for (i = 0; i*BRUSHJOB_COUNT < count; i++)
		VBSP_FinalizeBrushes(&job, 0, i);

	for (i=0 ; i<count ; i++, out++, in++)
	{
		prv->brushlightopaque[i] = !!(LittleLong(in->contents) & VBSP_MASK_LIGHTOPAQUE);
		{	//FTESurf Patch 879: SOLID or MOVEABLE, or CONTENTS_OPAQUE with a side that draws (SURF_NODRAW 0x80)
			unsigned int c = LittleLong(in->contents);
			int k;
			qboolean vis = !!(c & (0x00000001u|0x00004000u));
			if (!vis && (c & 0x00000080u))
				for (k = 0; k < out->numsides && !vis; k++)
					vis = !(out->brushside[k].surface->c.flags & 0x0080);
			prv->brushvisopaque[i] = vis;
		}
		out->contents = VBSP_TranslateContentBits(prv, LittleLong(in->contents));
		VBSP_BevelsFound(mod, out, job.found, i);
		if (prv->brushfarfix)
			prv->brushfarfix[i] = VBSP_FarBrushFixed(mod, out, &prv->brushsides[LittleLong(in->firstside)], LittleLong(in->numsides), job.found, i);
	}
	plugfuncs->Free(job.found);
	if (prv->brushfarfix)
	{	//counted from the table: two maps can load on worker threads at once (review)
		unsigned int nfix = 0;
		for (i = 0; i < count; i++)
			nfix += !!prv->brushfarfix[i];
		mod->farfixbrushes = nfix;
		mod->farfixknown = true;
	}

	return true;
}

/*
=================
CMod_LoadPlanes
=================
*/
static qboolean VBSP_LoadPlanes (model_t *mod, qbyte *mod_base, vlump_t *l)
{
	int			i, j;
	mplane_t	*out;
	dplane_t 	*in;
	int			count;
	int			bits;

	in = (void *)(mod_base + l->fileofs);
	if (l->filelen % sizeof(*in))
	{
		Con_Printf (CON_ERROR "VBSP_LoadPlanes: funny lump size\n");
		return false;
	}
	count = l->filelen / sizeof(*in);

	if (count < 1)
	{
		Con_Printf (CON_ERROR "Map with no planes\n");
		return false;
	}
	// need to save space for box planes
	if (count > SANITY_LIMIT(*out))
	{
		Con_Printf (CON_ERROR "Map has too many planes (%i)\n", count);
		return false;
	}

	mod->planes = out = plugfuncs->GMalloc(&mod->memgroup, sizeof(*out) * count);
	mod->numplanes = count;

	for ( i=0 ; i<count ; i++, in++, out++)
	{
		bits = 0;
		for (j=0 ; j<3 ; j++)
		{
			out->normal[j] = LittleFloat (in->normal[j]);
			if (out->normal[j] < 0)
				bits |= 1<<j;
		}

		out->dist = LittleFloat (in->dist);
		out->type = LittleLong (in->type);
		out->signbits = bits;
	}

	return true;
}

/*
=================
CMod_LoadLeafBrushes
=================
*/
static qboolean VBSP_LoadLeafBrushes (model_t *mod, qbyte *mod_base, vlump_t *l)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	int			i;
	q2cbrush_t	**out;
	int			count;
	//Strata v25 (LUMP_LEAFBRUSHES_VERSION 1) widened leafbrushes from 16-bit to 32-bit.
	qboolean wide = (l->version >= 1);
	size_t elemsz = wide ? sizeof(unsigned int) : sizeof(unsigned short);
	unsigned short *ins = (void *)(mod_base + l->fileofs);
	unsigned int   *inl = (void *)(mod_base + l->fileofs);

	if (l->filelen % elemsz)
	{
		Con_Printf (CON_ERROR "VBSP_LoadLeafBrushes: funny lump size\n");
		return false;
	}
	count = l->filelen / elemsz;

	if (count < 1)
	{
		Con_Printf (CON_ERROR "Map with no planes\n");
		return false;
	}
	// need to save space for box planes
	if (count > SANITY_LIMIT(**out))
	{
		Con_Printf (CON_ERROR "Map has too many leafbrushes\n");
		return false;
	}

	//prv->numbrushes is because of submodels being weird.
	out = prv->leafbrushes = plugfuncs->GMalloc(&mod->memgroup, sizeof(*out) * (count+prv->numbrushes));
	prv->numleafbrushes = count;

	for ( i=0 ; i<count ; i++, out++)
		*out = prv->brushes + (wide ? LittleLong(inl[i]) : (unsigned short)(short)LittleShort(ins[i]));

	return true;
}

/*
=================
CMod_LoadAreas
=================
*/
static qboolean VBSP_LoadAreas (model_t *mod, qbyte *mod_base, vlump_t *l)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	int			i;
	carea_t	*out;
	q2darea_t 	*in;
	int			count;

	in = (void *)(mod_base + l->fileofs);
	if (l->filelen % sizeof(*in))
	{
		Con_Printf (CON_ERROR "VBSP_LoadAreas: funny lump size\n");
		return false;
	}
	count = l->filelen / sizeof(*in);

	if (count > MAX_Q2MAP_AREAS)
	{
		Con_Printf (CON_ERROR "Map has too many areas\n");
		return false;
	}

	out = prv->areas = plugfuncs->GMalloc(&mod->memgroup, sizeof(*out) * count);
	prv->numareas = count;

	for ( i=0 ; i<count ; i++, in++, out++)
	{
		out->numareaportals = LittleLong (in->numareaportals);
		out->firstareaportal = LittleLong (in->firstareaportal);
	}

	return true;
}

/*
=================
CMod_LoadVisibility
=================
*/
static qboolean VBSP_LoadVisibility (model_t *mod, qbyte *mod_base, vlump_t *l)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	int		i;

	prv->numvisibility = l->filelen;
//	if (l->filelen > MAX_Q2MAP_VISIBILITY)
//	{
//		Con_Printf (CON_ERROR "Map has too large visibility lump\n");
//		return false;
//	}

	/*
	FTESurf Patch 209b: a map may ship with NO visibility lump at all, and 49 of the 1310 installed
	maps do -- 46 at BSP v20 plus ahop_rainbow, df_cavernish and df_map at v25 (counted by
	decompressing lump 4 of every map).  Unguarded, that was heap corruption at load time:
	GMalloc(0) returns a NON-NULL pointer to a zero-byte block (zone.c ZG_Malloc always adds
	its header and returns newm+1), so the byte-swap below READ AND WROTE numclusters four
	bytes past the end, and then swapped that garbage count times eight more bytes.

	It also left mod->vis non-NULL, which defeats the `!model->vis` guard in VBSP_MarkLeaves
	and lets VBSP_ClusterPVS index prv->vis->bitofs[cluster] into the same zero-byte block.

	No vis must mean EVERYTHING VISIBLE, never nothing: leaving mod->vis NULL makes
	VBSP_MarkLeaves return NULL, which is the whole-model path, which is correct (slow, but
	these maps are unvised precisely because the compiler was never run).

	The numclusters bound is the second half and is not a formality -- the lump length is the
	only thing that can contradict a corrupt count, and without it a hostile or truncated
	lump walks the same loop off the end.
	*/
	/* NOT sizeof(q2dvis_t): bitofs[8][2] in that struct is a placeholder for a
	   variable-length array, so sizeof is 68 and would reject a perfectly valid lump for a
	   small map.  The real fixed part is the numclusters field alone. */
	if (l->filelen < (int)offsetof(q2dvis_t, bitofs))
	{
		if (l->filelen)
			Con_Printf(CON_WARNING "%s: visibility lump is %i bytes, too short for its own header -- treating the map as unvised\n", mod->name, l->filelen);
		prv->numvisibility = 0;
		prv->vis = NULL;
		mod->vis = NULL;
		mod->numclusters = 0;
		mod->pvsbytes = 0;
		return true;
	}

	prv->vis = plugfuncs->GMalloc(&mod->memgroup, l->filelen);
	memcpy (prv->vis, mod_base + l->fileofs, l->filelen);

	mod->vis = prv->vis;

	prv->vis->numclusters = LittleLong (prv->vis->numclusters);
	if (prv->vis->numclusters == 0)
	{	/* FTESurf Patch 277(b): a header with no rows is an unvised map, not a
		   vised one in which nothing is visible.  Left as a 0-cluster vis,
		   VBSP_LoadLeafs would bound every cluster by 0 and rewrite them all to
		   -1, and the listen server would then send no entity at all.  No
		   library map does this (census: none with numclusters 0). */
		Con_Printf(CON_WARNING "%s: visibility lump has a header but 0 clusters -- treating the map as unvised\n", mod->name);
		prv->numvisibility = 0;
		prv->vis = NULL;
		mod->vis = NULL;
		mod->numclusters = 0;
		mod->pvsbytes = 0;
		return true;
	}
	if (prv->vis->numclusters < 0 ||
		(size_t)prv->vis->numclusters > (l->filelen - offsetof(q2dvis_t, bitofs)) / sizeof(prv->vis->bitofs[0]))
	{
		Con_Printf(CON_ERROR "%s: visibility lump claims %i clusters but is only %i bytes -- treating the map as unvised\n", mod->name, prv->vis->numclusters, l->filelen);
		prv->numvisibility = 0;
		prv->vis = NULL;
		mod->vis = NULL;
		mod->numclusters = 0;
		mod->pvsbytes = 0;
		return true;
	}
	for (i=0 ; i<prv->vis->numclusters ; i++)
	{
		prv->vis->bitofs[i][0] = LittleLong (prv->vis->bitofs[i][0]);
		prv->vis->bitofs[i][1] = LittleLong (prv->vis->bitofs[i][1]);
	}
	mod->numclusters = prv->vis->numclusters;
	mod->pvsbytes = ((mod->numclusters + 31)>>3)&~3;

	return true;
}

/*
static qbyte *CM_LeafnumPVS (model_t *model, int leafnum, qbyte *buffer, unsigned int buffersize)
{
	return CM_ClusterPVS(model, CM_LeafCluster(model, leafnum), buffer, buffersize);
}
*/

#ifdef HAVE_CLIENT

/*extern int	r_dlightframecount;
static void VBSP_MarkLights (dlight_t *light, dlightbitmask_t bit, mnode_t *node)
{
	mplane_t	*splitplane;
	float		dist;
	msurface_t	*surf;
	int			i;

	if (node->contents != -1)
	{
		mleaf_t *leaf = (mleaf_t *)node;
		msurface_t **mark;

		i = leaf->nummarksurfaces;
		mark = leaf->firstmarksurface;
		while(i--!=0)
		{
			surf = *mark++;
			if (surf->dlightframe != r_dlightframecount)
			{
				surf->dlightbits = 0;
				surf->dlightframe = r_dlightframecount;
			}
			surf->dlightbits |= bit;
		}
		return;
	}

	splitplane = node->plane;
	dist = DotProduct (light->origin, splitplane->normal) - splitplane->dist;

	if (dist > light->radius)
	{
		VBSP_MarkLights (light, bit, node->children[0]);
		return;
	}
	if (dist < -light->radius)
	{
		VBSP_MarkLights (light, bit, node->children[1]);
		return;
	}

// mark the polygons
	surf = cl.worldmodel->surfaces + node->firstsurface;
	for (i=0 ; i<node->numsurfaces ; i++, surf++)
	{
		if (surf->dlightframe != r_dlightframecount)
		{
			surf->dlightbits = 0u;
			surf->dlightframe = r_dlightframecount;
		}
		surf->dlightbits |= bit;
	}

	VBSP_MarkLights (light, bit, node->children[0]);
	VBSP_MarkLights (light, bit, node->children[1]);
}

static void VBSP_StainNode (mnode_t *node, float *parms)
{
	mplane_t	*splitplane;
	float		dist;
	msurface_t	*surf;
	int			i;

	if (node->contents != -1)
		return;

	splitplane = node->plane;
	dist = DotProduct ((parms+1), splitplane->normal) - splitplane->dist;

	if (dist > (*parms))
	{
		VBSP_StainNode (node->children[0], parms);
		return;
	}
	if (dist < (-*parms))
	{
		VBSP_StainNode (node->children[1], parms);
		return;
	}

// mark the polygons
	surf = cl.worldmodel->surfaces + node->firstsurface;
	for (i=0 ; i<node->numsurfaces ; i++, surf++)
	{
		if (surf->flags&~(SURF_DONTWARP|SURF_PLANEBACK))
			continue;
		Surf_StainSurf(surf, parms);
	}

	VBSP_StainNode (node->children[0], parms);
	VBSP_StainNode (node->children[1], parms);
}
*/

#endif

typedef struct
{
	float		vecs[2][4];		// [s/t][xyz offset]
	float		lmvecs[2][4];	//well that's awkward
	int			flags;			// miptex flags + overrides
	int			textureindex;
} hltexinfo_t;
static qboolean VBSP_LoadSurfaces (model_t *mod, qbyte *mod_base, vlump_t *l)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	hltexinfo_t	*in;
	q2mapsurface_t	*out;
	int			i, count;

	in = (void *)(mod_base + l->fileofs);
	if (l->filelen % sizeof(*in))
	{
		Con_Printf (CON_ERROR "VBSP_LoadSurfaces: funny lump size\n");
		return false;
	}
	count = l->filelen / sizeof(*in);
	if (count < 1)
	{
		Con_Printf (CON_ERROR "Map with no surfaces\n");
		return false;
	}
//	if (count > MAX_Q2MAP_TEXINFO)
//		Host_Error ("Map has too many surfaces");

	mod->numtexinfo = count;
	out = prv->surfaces = plugfuncs->GMalloc(&mod->memgroup, count * sizeof(*prv->surfaces));

	for ( i=0 ; i<count ; i++, in++, out++)
	{
		Q_strncpyz (out->c.name, "FIXME", sizeof(out->c.name));
		Q_strncpyz (out->rname, "FIXME", sizeof(out->rname));
		out->c.flags = LittleLong (in->flags);
		out->c.value = 0;
	}

	return true;
}

typedef struct
{
	vec3_t reflectivity;		//not very useful to us.
	unsigned int stringindex;
	unsigned int width;
	unsigned int height;
	unsigned int width2;	//no idea why there's two of these.
	unsigned int height2;
} hltexture_t;
#define TIHL2_LIGHT			TI_LIGHT
#define TIHL2_SKYBOX		0x2
#define TIHL2_SKYROOM		0x4
#define TIHL2_WARP			TI_WARP

#define	TIHL2_TRANS			TI_TRANS33
#define TIHL2_NOPORTAL		0x20
#define TIHL2_TRIGGER		0x40
#define TIHL2_NODRAW		TI_NODRAW
#define TIHL2_HINT		0x100
#define TIHL2_SKIP		0x200
#define TIHL2_NOLIGHT		0x400
#define TIHL2_BUMPLIGHT		0x800	//FTESurf Patch 281 (VBSP_RepackLighting reads it from the raw lump) and Patch 268 D1 (VBSP_LoadTexInfo stores it, VBSP_ProbeLightmapStride uses it): VRAD wrote four luxel sets per lightstyle for this face (vrad/lightmap.cpp:3402-3411)
//#define TIHL2_NOSHADOWS	0x1000
//#define TIHL2_NODECALS	0x2000
//#define TIHL2_NOCHOP		0x4000
//#define TIHL2_HITBOX		0x8000

static unsigned int VBSP_TextureHash (const char *name)
{	//a coarser fold than Q_strcasecmp's
	unsigned int h = 2166136261u;
	for (; *name; name++)
		h = (h ^ ((unsigned char)*name|0x20)) * 16777619u;
	return (h ^ (h>>15)) & 1023;
}
static qboolean VBSP_LoadTexInfo (model_t *mod, qbyte *mod_base, vlump_t *lumps, char *mapname)
{	//texinfo->textures->stringoffsets->strings. gah, so many lumps just to find the texture name to use!
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	hltexinfo_t *in;
	mtexinfo_t *out;
	int 	i, j, count;
	char	sname[256];
	int texcount;
	hltexture_t *textures = (void*)(mod_base + lumps[VLUMP_TEXTURES].fileofs);
	unsigned int *stringoffsets = (void*)(mod_base + lumps[VLUMP_STRINGOFFSETS].fileofs);
	char *strings = mod_base + lumps[VLUMP_STRINGDATA].fileofs;
	unsigned int flags;
	int texhash[1024], *texnext;	//FTESurf Patch 2778: index+1 of the first texture of a hash, then of the next

	in = (void *)(mod_base + lumps[VLUMP_TEXINFO].fileofs);
	if (lumps[VLUMP_TEXINFO].filelen % sizeof(*in))
	{
		Con_Printf ("VBSP_LoadTexInfo: funny lump size in %s\n", mod->name);
		return false;
	}
	count = lumps[VLUMP_TEXINFO].filelen / sizeof(*in);
	out = plugfuncs->GMalloc(&mod->memgroup, count*sizeof(*out));
	prv->texinfo = plugfuncs->GMalloc(&mod->memgroup, count*sizeof(*prv->texinfo));

	mod->textures = plugfuncs->GMalloc(&mod->memgroup, sizeof(texture_t *)*count);
	texcount = 0;
	memset(texhash, 0, sizeof(texhash));
	texnext = plugfuncs->Malloc(sizeof(*texnext)*(count+1));
	if (!texnext)
		return false;

	mod->texinfo = out;
	mod->numtexinfo = count;

	for ( i=0 ; i<count ; i++, in++, out++)
	{
		hltexture_t *texture = ((in->textureindex>=0)?textures + in->textureindex:NULL);
		char *texturename = (texture?strings + stringoffsets[texture->stringindex]:"INVALID");
		flags = LittleLong (in->flags);

		for (j=0 ; j<4 ; j++)
			out->vecs[0][j] = LittleFloat (in->vecs[0][j]);
		for (j=0 ; j<4 ; j++)
			out->vecs[1][j] = LittleFloat (in->vecs[1][j]);
		out->vecscale[0] = 1.0/Length (out->vecs[0]);
		out->vecscale[1] = 1.0/Length (out->vecs[1]);

		for (j=0 ; j<4 ; j++)
			prv->texinfo[i].lmvecs[0][j] = LittleFloat (in->lmvecs[0][j]);
		for (j=0 ; j<4 ; j++)
			prv->texinfo[i].lmvecs[1][j] = LittleFloat (in->lmvecs[1][j]);
		prv->texinfo[i].bumped = !!(flags & TIHL2_BUMPLIGHT);	//FTESurf Patch 268 D1
		for (j=0 ; j<3 ; j++)	//0x0: VBSP never found the material, and wrote 0 0 0 (surf_olivia's grassdirt_blend_wvt_patch)
			prv->texinfo[i].reflect[j] = (texture && texture->width && texture->height) ? LittleFloat(texture->reflectivity[j]) : -1;

		if (flags & (TIHL2_SKYBOX|TIHL2_SKYROOM))
			Q_snprintfz(sname, sizeof(sname), "sky/%s", texturename);
		else
			Q_snprintfz(sname, sizeof(sname), "%s", texturename);
		if (flags & (TIHL2_WARP))
			Q_strncatz(sname, "#WARP", sizeof(sname));

		/*
		FTESurf Patch 264: give the COLLISION surface its real name.

		VBSP_LoadSurfaces above fills every prv->surfaces[] entry with the
		literal string "FIXME" and never revisits it, so trace->surface->name is
		useless on every Source map -- and that is the one piece of identity a
		trace carries on its own.  Everything else the debug commands print is
		re-derived from the endpoint by Mod_GetSurfaceNearPoint, which is a
		nearest-distance search that knows nothing about the ray.

		This runs in VBSP_LoadTexInfo rather than VBSP_LoadSurfaces because the
		name does not exist yet up there: the texdata string table is only
		resolved here.  The two loops are the same length over the same lump
		(both take count from VLUMP_TEXINFO), VBSP_LoadSurfaces is called first
		(:7819 before :7821), and com_bih.c binds each brush side to
		prv->surfaces[texinfo], so index i lines up in all three places.

		sname, not texturename, so it matches texinfo->texture->name exactly --
		including the "sky/" prefix and the "#WARP" suffix.  The point is that
		the two can be COMPARED: when the trace's own name and the surface a
		point lookup picked disagree, that disagreement is the finding.

		AND LOWERCASED, which is the whole reason that comparison works.  The
		texture name is passed through Q_strlwr four lines below (:1933) and this
		copy is not, so the first version of this printed
		"side=SURF_MINIGOLF/G nearpoint=surf_minigolf/grid" -- two spellings of
		one surface, disagreeing on every Source material that has a capital in
		it, which is most of them.  A cross-check that reports a difference where
		there is none is worse than no cross-check: it manufactures exactly the
		false lead this command exists to kill.

		c.name is short and will truncate; rname is the longer one.  Neither is
		the answer, both are a cross-check.  c.value is deliberately left at 0 --
		the Q2/Q3/CoD loaders put CONTENTS there and it is not worth the risk of
		a shared path reading a texinfo index as a contents word.
		*/
		Q_strncpyz (prv->surfaces[i].c.name, sname, sizeof(prv->surfaces[i].c.name));
		Q_strncpyz (prv->surfaces[i].rname, sname, sizeof(prv->surfaces[i].rname));
		Q_strlwr (prv->surfaces[i].c.name);
		Q_strlwr (prv->surfaces[i].rname);
		/*
		FTESurf Patch 239: SURF_TRANS DELIBERATELY EMITS NOTHING.  What stood
		here was, verbatim from the Q2 loader it was copied from (gl_q2bsp.c),

			else if (out->flags & TIHL2_TRANS)
				Q_strncatz(sname, "#ALPHA=1", sizeof(sname));

		plus three commented-out siblings.  It has never once executed.  `out`
		comes from GMalloc -> Z_Malloc -> calloc and this loop does not write
		out->flags until eight lines below, so the test was `0 & 0x10` on every
		texinfo of every map ever loaded -- not stale data, deterministically
		zero.  (The Q2 original reads a local it has already assigned.)  The
		`else` also mis-bound: Q2 chains it off an `if (TI_TRANS66)`, and there
		is no TIHL2_TRANS66 here -- Source's 0x20 is NOPORTAL -- so it attached
		to the #WARP append above instead.

		Repairing the condition would still be wrong, which is why this is a
		deletion and not a fix.  VBSP world textures register through
		Shader_DefaultBSPLM, which reads no '#' arguments at all, and R_LoadShader
		truncates the name at the first '#' before the material loaders ever see
		it -- so mat_vmt.c is handed the bare name and a map-side argument can
		never reach it.  #ALPHA=1 is also the shader's own default, and means
		fully opaque.  Measured: correcting the variable would rename 159,651
		texinfos across the library and change zero pixels.

		Nor is there anything left to say.  VBSP sets SURF_TRANS because the
		material is translucent, and mat_vmt.c already reaches that conclusion
		from the VMT itself ($translucent, fractional $alpha, $additive, all of
		which land on st->blendfunc).  Of the SURF_TRANS materials whose VMT is
		packed in the map and resolvable through its include chain, 95.5% say so
		in the VMT; the residue is Refract, translucent by type.  163,360 of
		4,062,783 texinfos (4.0%) in 1203 of 1310 maps carry the flag -- it is
		redundant, not unused.

		If texinfo flags ever do need to reach the program, note that no
		permutation of vmt/lightmapped.glsl means "translucent": blending is a
		blendfunc, not a #define, so that wiring belongs beside st->blendfunc in
		mat_vmt.c and not in a texture name.
		*/

		if (flags & (TIHL2_SKYBOX|TIHL2_SKYROOM))
			out->flags |= TI_SKY;

		if (flags & (TIHL2_WARP))
			out->flags |= TI_WARP;

		if (flags & TIHL2_NOLIGHT)
			out->flags |= TEX_SPECIAL;

		/*
		FTESurf Patch 265: TIHL2_TRIGGER joins TIHL2_NODRAW here.

		VBSP flags a trigger brush's faces SURF_TRIGGER (0x40).  It does NOT
		also set SURF_NODRAW (0x80) -- a TOOLS/TOOLSTRIGGER face carries 0x0440,
		trigger plus nolight -- so the hidetools test further down (which reads
		only TI_NODRAW) never fired on one and every such face was drawn.

		Most of them are invisible anyway because sv_entities.qc drops the model
		for the `trigger_` classes.  What that misses is a brush entity textured
		with a trigger tool material that is NOT named trigger_*: `func_dustmotes`
		is the reported one (903 instances across 77 maps), and on surf_boreas
		its `*29` is a 6144 x 28160 x 4608 slab that fills the screen with an
		opaque blue-grey panel over the snow slope.  Reported as "a brush model
		... it doesn't have transparency or translucency applied to any of the
		faces/textures like it should have".  It should not have transparency;
		it should not be drawn at all.

		Doing it on the FACE FLAG rather than on a classname list is the point.
		The classname list in sv_entities.qc already exists, already contains
		func_dustmotes, and still did not fix this -- because that list makes
		things non-SOLID, and several of its members (func_illusionary,
		func_detail_illusionary, func_static) are decorative geometry that MUST
		stay visible.  Visibility is a property of the material, not the class,
		and Source agrees: `showtriggers_toggle` exists precisely because trigger
		surfaces are never drawn without it.

		Censused over all 1310 installed maps.  SURF_TRIGGER is on 1,914,568 of
		23,735,419 faces (8.1%) in 1194 maps, and NONE of them also carries
		SURF_NODRAW -- so every one of those faces is drawn today and every one
		of them stops being drawn here.  That is a big number and it is stated
		rather than buried: this is the largest single change to what the
		library draws since hidetools itself.

		Why it is nonetheless right, and the evidence is the world model: 724 of
		those faces, across 50 maps, are on model 0.  No entity logic can hide a
		world face -- sv_entities.qc's `trigger_` block only drops brush-entity
		models -- so if Source hid triggers by entity alone, those 724 would be
		visible slabs in Momentum.  They are not.  Source skips them on the
		FACE, which is what this now does too.

		54 distinct materials carry the flag.  53 are tools materials
		(tools/toolstrigger and 30-odd map-local respellings, toolsteleport,
		toolssoundscape, toolstimer, toolsnogrenade, the whole tools/trigger
		subtree).

		THE 54th IS A REAL EXCEPTION AND IS NOT A TOOLS MATERIAL.
		`overlays/no_entry` -- 30 faces on bhop_recharge, rj_doom, surf_nameless
		and what_is_this -- is TF2's respawn-room visualiser: `%compiletrigger 1`
		AND a drawn UnlitGeneric with $translucent, $outline, $softedges and a
		PlayerProximity proxy that fades it in as you approach.  In TF2 it is
		visible on purpose, drawn by func_respawnroomvisualizer, which is a class
		that opts back in to rendering.  We have no such opt-in, so those 30
		faces go dark.  Accepted deliberately: it is a team barrier with no team
		to block on a surf, bhop or rocket-jump map, and 30 faces against
		1.9 million is the right side of the trade.  If it ever needs to come
		back, the discriminator is the entity class, not the flag -- give
		func_respawnroomvisualizer a spawn function that clears SURF_NODRAW on
		its own submodel, the same shape as the func_* spawn functions in
		sv_entities.qc.

		Still gated on hl2_hidetools, so `hl2_hidetools 0` draws them all again
		-- which is exactly Source's own `showtriggers_toggle`, and is how the
		func_dustmotes slab was identified in the first place.
		*/
		if (flags & (TIHL2_NODRAW|TIHL2_TRIGGER))
			out->flags |= TI_NODRAW;

// 		if (flags & TIHL2_HINT)
// 			out->flags |= TI_HINT;

// 		if (flags & TIHL2_SKIP)
// 			out->flags |= TI_SKIP;

		//compact the textures.
		for (j = texhash[VBSP_TextureHash(sname)]; j; j = texnext[j-1])
		{
			if (!Q_strcasecmp(sname, mod->textures[j-1]->name))
			{
				out->texture = mod->textures[j-1];
				break;
			}
		}
		if (!j)	//load a new one
		{
			out->texture = plugfuncs->GMalloc(&mod->memgroup, sizeof(texture_t));
			Q_strncpyz(out->texture->name, sname, sizeof(out->texture->name));
			Q_strlwr(out->texture->name);
			if (texture)
			{
				out->texture->vwidth = texture->width;
				out->texture->vheight = texture->height;
			}
			else
			{
				out->texture->vwidth = out->texture->vheight = 128;
			}

			j = VBSP_TextureHash(out->texture->name);
			texnext[texcount] = texhash[j];
			mod->textures[texcount++] = out->texture;
			texhash[j] = texcount;
		}
	}
	plugfuncs->Free(texnext);

	mod->numtextures = texcount;

	return true;
}

typedef struct
{
	//shared with q2dnode_t
	int			planenum;
	int			children[2];	// negative numbers are -(leafs+1), not nodes
	short		mins[3];		// for frustom culling
	short		maxs[3];
	unsigned short	firstface;
	unsigned short	numfaces;	// counting both sides

	//new for hl2
	unsigned short	area;
	unsigned short pad;
} hl2dnode_t;
typedef struct
{	//Strata v25 (LUMP_NODES_VERSION 1): float bounds + 32-bit face refs
	int			planenum;
	int			children[2];
	float		mins[3];
	float		maxs[3];
	unsigned int	firstface;
	unsigned int	numfaces;
	short		area;
} strata_dnode_t;
/*FTESurf Patch 2735: which clusters lie under each node. vbsp numbers them as it walks the tree, so a node's are one run
  with nothing missing; where that cannot be shown (.all false) VBSP_NodeVisible asks the children.*/
static struct vbspnodeclusters_s VBSP_NodeClusters (model_t *mod, struct vbspnodeclusters_s *out, int nodenum)
{
	struct vbspnodeclusters_s r, a, b;
	if (nodenum < 0)
	{
		r.first = r.last = (-1-nodenum < mod->numleafs)?mod->leafs[-1-nodenum].cluster:-1;
		r.all = true;
		return r;
	}
	if (nodenum >= mod->numnodes || out[nodenum].last != -2)
	{	//a broken map's child, or done already (or being done: a loop in a broken map)
		r.first = r.last = -1;
		r.all = true;
		return nodenum < mod->numnodes?out[nodenum]:r;
	}
	out[nodenum].first = out[nodenum].last = -1;
	a = VBSP_NodeClusters(mod, out, mod->nodes[nodenum].childnum[0]);
	b = VBSP_NodeClusters(mod, out, mod->nodes[nodenum].childnum[1]);
	if (a.last < 0)
		r = b;
	else if (b.last < 0)
		r = a;
	else
	{
		r.first = min(a.first, b.first);
		r.last = max(a.last, b.last);
		r.all = a.all && b.all && a.first <= b.last+1 && b.first <= a.last+1;
	}
	out[nodenum] = r;
	return r;
}
static qboolean VBSP_LoadNodes (model_t *mod, qbyte *mod_base, vlump_t *l)
{
	int			child;
	mnode_t		*out;
	int			i, j, count;
	qboolean	wide = (l->version >= 1);
	size_t		elemsz = wide ? sizeof(strata_dnode_t) : sizeof(hl2dnode_t);
	hl2dnode_t	*ins = (void *)(mod_base + l->fileofs);
	strata_dnode_t *inl = (void *)(mod_base + l->fileofs);

	if (l->filelen % elemsz)
	{
		Con_Printf (CON_ERROR "VBSP_LoadNodes: funny lump size\n");
		return false;
	}
	count = l->filelen / elemsz;

	if (count < 1)
	{
		Con_Printf (CON_ERROR "Map has no nodes\n");
		return false;
	}
	if (count > SANITY_LIMIT(*out))
	{
		Con_Printf (CON_ERROR "Map has too many nodes\n");
		return false;
	}

	out = plugfuncs->GMalloc(&mod->memgroup, sizeof(mnode_t)*count);

	mod->nodes = out;
	mod->numnodes = count;

	for (i=0 ; i<count ; i++, out++)
	{
		int planenum, children[2];
		unsigned int firstface, numfaces;

		memset(out, 0, sizeof(*out));

		if (wide)
		{
			for (j=0 ; j<3 ; j++)
			{
				out->minmaxs[j]   = LittleFloat (inl[i].mins[j]);
				out->minmaxs[3+j] = LittleFloat (inl[i].maxs[j]);
			}
			planenum    = LittleLong(inl[i].planenum);
			firstface   = LittleLong(inl[i].firstface);
			numfaces    = LittleLong(inl[i].numfaces);
			children[0] = LittleLong(inl[i].children[0]);
			children[1] = LittleLong(inl[i].children[1]);
		}
		else
		{
			for (j=0 ; j<3 ; j++)
			{
				out->minmaxs[j]   = LittleShort (ins[i].mins[j]);
				out->minmaxs[3+j] = LittleShort (ins[i].maxs[j]);
			}
			planenum    = LittleLong(ins[i].planenum);
			firstface   = (unsigned short)LittleShort(ins[i].firstface);
			numfaces    = (unsigned short)LittleShort(ins[i].numfaces);
			children[0] = LittleLong(ins[i].children[0]);
			children[1] = LittleLong(ins[i].children[1]);
		}

		out->plane = mod->planes + planenum;
		out->firstsurface = firstface;
		out->numsurfaces = numfaces;
		out->contents = -1;	// differentiate from leafs

		for (j=0 ; j<2 ; j++)
		{
			child = children[j];
			out->childnum[j] = child;
			if (child < 0)
				out->children[j] = (mnode_t *)(mod->leafs + -1-child);
			else
				out->children[j] = mod->nodes + child;
		}
	}

	VBSP_SetParent (mod->nodes, NULL);	// sets nodes and leafs

	{	//FTESurf Patch 2735
		vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
		prv->nodeclusters = plugfuncs->GMalloc(&mod->memgroup, count * sizeof(*prv->nodeclusters));
		for (i = 0; i < count; i++)
			prv->nodeclusters[i].last = -2;
		for (i = 0; i < count; i++)		//each brush model has a tree of its own
			VBSP_NodeClusters(mod, prv->nodeclusters, i);
	}

	return true;
}
typedef struct
{
	//copied from q2dleaf_t
	int				contents;			// OR of all brushes (NOTE: hl2 doesn't seem to have these all set properly, at least for detail brushes)

	short			cluster;
	short			area;

	short			mins[3];			// for frustum culling
	short			maxs[3];

	unsigned short	firstleafface;
	unsigned short	numleaffaces;

	unsigned short	firstleafbrush;
	unsigned short	numleafbrushes;

	//new for hl2
	short leafwaterid;
	struct	//present in v19. gone in v20.
	{
		qbyte rgb[3];
		signed char e;
	} light[6];
	short pad;
} hl2dleaf_t;
typedef struct
{	//Strata v25 (LUMP_LEAFS_VERSION 2): 32-bit cluster + float bounds + 32-bit leafface/leafbrush refs
	int				contents;
	int				cluster;
	int				areaflags;		// area:17, flags:15
	float			mins[3];
	float			maxs[3];
	unsigned int	firstleafface;
	unsigned int	numleaffaces;
	unsigned int	firstleafbrush;
	unsigned int	numleafbrushes;
	int				leafwaterid;
} strata_dleaf_t;

/*
FTESurf Patch 1013: each water volume's underwater overlay, from the leaf water lump's surface
texinfo -- Source finds the eye's volume the same way. Mat_VMT_UnderwaterOverlay follows the
material to its $bottommaterial; an overlay that cannot draw (no $normalmap) reads as "none", a
surface material that cannot be read as "" (the engine's own warp).
*/
typedef struct
{
	float	surfacez, minz;
	short	surfacetexinfo;
	short	pad;
} hl2dleafwater_t;
static char vbsp_uwlast[MAX_QPATH+16];	//what r_underwateroverlay was last set to
static void VBSP_LoadLeafWater (model_t *mod, qbyte *mod_base, vlump_t *l)
{
	vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
	const hl2dleafwater_t *in = (const void*)(mod_base + l->fileofs);
	char mat[MAX_QPATH], ov[MAX_QPATH], *h;
	static char script[4096];
	struct { char mat[MAX_QPATH]; char res[MAX_QPATH+16]; } seen[16];	//volumes repeat a few materials
	int i, j, k, n, nseen = 0, overlays = 0;

	vbsp_uwlast[0] = 0;
	cvarfuncs->ForceSetString("r_underwateroverlay", "");	//machine-set and kept across maps, as r_colourcorrection
	if (!hl2_underwateroverlay || !hl2_underwateroverlay->ival || !l->filelen || l->filelen % sizeof(*in))
		return;
	n = l->filelen / sizeof(*in);
	prv->wateroverlay = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->wateroverlay) * n);
	prv->numwater = n;
	for (i = 0; i < n; i++)
	{
		int ti = LittleShort(in[i].surfacetexinfo);
		Q_strlcpy(prv->wateroverlay[i], "none", sizeof(prv->wateroverlay[i]));
		if (ti < 0 || ti >= mod->numtexinfo)
			continue;
		Q_strlcpy(mat, mod->texinfo[ti].texture->name, sizeof(mat));	//not surfaces[].rname: 32 bytes cut half the library's names
		if ((h = strchr(mat, '#')))
			*h = 0;	//#WARP
		for (j = 0; j < nseen && strcmp(seen[j].mat, mat); j++)
			;
		if (j == nseen)
		{
			Q_strlcpy(seen[j % 16].mat, mat, sizeof(seen[0].mat));
			k = Mat_VMT_UnderwaterOverlay(mat, ov, sizeof(ov));
			Q_strlcpy(seen[j % 16].res, k < 0 ? "" : "none", sizeof(seen[0].res));
			if (k > 0 && strlen(ov) + 11 < MAX_QPATH)	//R_LoadShader keeps MAX_QPATH-1 of a name
			{
				if (Mat_VMT_OverlayScript(ov, script, sizeof(script)))
					Q_snprintfz(seen[j % 16].res, sizeof(seen[0].res), "ftesurf/uw/%s", ov);
			}
			else if (k > 0)
				Q_strlcpy(seen[j % 16].res, "", sizeof(seen[0].res));
			if (nseen < 16)
				nseen++;
		}
		Q_strlcpy(prv->wateroverlay[i], seen[j % 16].res, sizeof(prv->wateroverlay[i]));
		if (*prv->wateroverlay[i] && strcmp(prv->wateroverlay[i], "none"))
			overlays++;
	}
	Con_DPrintf("%s: %i water volumes, %i with an underwater overlay\n", mod->name, n, overlays);
}

static qboolean VBSP_LoadLeafs (model_t *mod, qbyte *mod_base, vlump_t *l, int ver)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	int			i, j;
	mleaf_t		*out;
	qbyte		*inbase = mod_base + l->fileofs;
	int			count;
	qboolean	wide = (l->version >= 2);	//LUMP_LEAFS_VERSION 2 = Strata widened struct
	size_t		insize;
	struct leaflightpoint_s *lightpoint = NULL;
	int			clusterbound;					//FTESurf Patch 277(b): exclusive upper bound on a leaf's cluster, see below
	int			badclusters = 0, badleaf = 0, badvalue = 0;

	if (wide)
		insize = sizeof(strata_dleaf_t);	//56, but a different layout to v19's 56
	else if (ver == 19)
		insize = 56;	//older maps have some lighting info here.
	else
		insize = 32;

	if (l->filelen % insize)
	{
		Con_Printf (CON_ERROR "VBSP_LoadLeafs: funny lump size\n");
		return false;
	}
	count = l->filelen / insize;

	if (count < 1)
	{
		Con_Printf (CON_ERROR "Map with no leafs\n");
		return false;
	}
	// need to save space for box planes
	if (count > SANITY_LIMIT(*out))
	{
		Con_Printf (CON_ERROR "Map has too many leafs\n");
		return false;
	}

	out = plugfuncs->GMalloc(&mod->memgroup, sizeof(*out) * (count+1));
	mod->numclusters = 0;

	mod->leafs = out;
	mod->numleafs = count;
	prv->leafwater = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->leafwater) * count);

	/*
	FTESurf Patch 277(b) (Patch 273's open item b) -- A LEAF'S CLUSTER IS MAP DATA AND WAS NEVER CHECKED.

	The loop below derives mod->numclusters as max(cluster)+1, so it cannot bound the
	value against itself, and VBSP_ClusterPVS/PHS then index prv->vis->bitofs[cluster]
	with that unchecked number.  On the Strata path the read is a raw signed int32
	(a cluster of 0x7fffffff makes the +1 below signed overflow); on the classic path it
	is a uint16 with only 0xffff mapped to -1, so 0..65534 all pass.

	The bound that IS trustworthy here is the vis lump's own count: VBSP_LoadModel calls
	VBSP_LoadVisibility four lines before VBSP_LoadLeafs, and it has already checked
	numclusters against the lump length (and turned a 0-cluster header into "no vis").  When there is no vis lump prv->vis is NULL
	and the clusters are only ever used as indices into arrays sized from their own
	maximum, so the only hard bound is that a map cannot have more clusters than leafs
	(vbsp assigns one cluster per non-solid leaf: prtfile.cpp:185-190, writebsp.cpp:130);
	that keeps the unvised path working and stops a corrupt value from sizing the
	Patch 273 bucket index in the gigabytes.

	MEASURED, not assumed: a census of all 1310 library maps (lumps LZMA-decoded,
	stride from the lump version) found NO leaf this rewrites -- 0 clusters >= the vis
	count, 0 below -1, and on all 1261 vised maps max(cluster)+1 equals the vis count
	exactly.  So on a shipped map this is inert and the output is byte-identical; it
	exists for the map that is not shipped yet.  A rewritten leaf becomes -1 (no
	cluster): it is never marked from a PVS row, and if the view is in it the whole
	model is drawn (VBSP_MarkLeaves' clusters[0] == -1 branch).  If the rewritten leaf
	was its cluster's only member the derived count drops below the vis count; that is
	harmless (every row and bucket walk is sized from mod->numclusters) and it is why
	the bucketed line on a fixture reads one cluster short.  Counted and reported ONCE
	per map after the loop.
	*/
	clusterbound = prv->vis ? prv->vis->numclusters : count;

	prv->leafflags = plugfuncs->GMalloc(&mod->memgroup, count);
	if (!wide && ver == 19)
	{
		prv->leaflight = plugfuncs->GMalloc(&mod->memgroup, sizeof(*out) * count);
		lightpoint = plugfuncs->GMalloc(&mod->memgroup, sizeof(*lightpoint) * count);
	}

	for ( i=0 ; i<count ; i++, out++)
	{
		memset(out, 0, sizeof(*out));

		if (wide)
		{
			strata_dleaf_t *in = (strata_dleaf_t*)(inbase + (size_t)i*insize);
			for (j=0 ; j<3 ; j++)
			{
				out->minmaxs[j]   = LittleFloat (in->mins[j]);
				out->minmaxs[3+j] = LittleFloat (in->maxs[j]);
			}
			out->contents = VBSP_TranslateContentBits(prv, LittleLong(in->contents));
			out->cluster = LittleLong(in->cluster);		//already signed; -1 = no cluster
			out->area = LittleLong(in->areaflags) & 0x1ffff;	//low 17 bits; upper 15 are flags
			prv->leafflags[i] = ((unsigned int)LittleLong(in->areaflags) >> 17) & 0xff;
			out->firstleafbrush = LittleLong(in->firstleafbrush);
			out->numleafbrushes = LittleLong(in->numleafbrushes);
			out->firstmarksurface = mod->marksurfaces + LittleLong(in->firstleafface);
			out->nummarksurfaces = LittleLong(in->numleaffaces);
			prv->leafwater[i] = LittleLong(in->leafwaterid);
		}
		else
		{
			hl2dleaf_t *in = (hl2dleaf_t*)(inbase + (size_t)i*insize);
			for (j=0 ; j<3 ; j++)
			{
				out->minmaxs[j]   = LittleShort (in->mins[j]);
				out->minmaxs[3+j] = LittleShort (in->maxs[j]);
			}
			out->contents = VBSP_TranslateContentBits(prv, LittleLong(in->contents));
			out->cluster = (unsigned short)LittleShort (in->cluster);
			if (out->cluster == 0xffff)
				out->cluster = -1;
			out->area = (unsigned short)LittleShort (in->area) & 0x1ff;	//upper part is flags.
			prv->leafflags[i] = (unsigned short)LittleShort (in->area) >> 9;
			out->firstleafbrush = (unsigned short)LittleShort (in->firstleafbrush);
			out->numleafbrushes = (unsigned short)LittleShort (in->numleafbrushes);
			out->firstmarksurface = mod->marksurfaces + (unsigned short)LittleShort(in->firstleafface);
			out->nummarksurfaces = (unsigned short)LittleShort(in->numleaffaces);
			prv->leafwater[i] = (short)LittleShort(in->leafwaterid);

			if (lightpoint)
			{
				for (j = 0; j < 6; j++)
				{
					float e = pow(2, in->light[j].e);
					lightpoint->rgb[j][0] = e * in->light[j].rgb[0];
					lightpoint->rgb[j][1] = e * in->light[j].rgb[1];
					lightpoint->rgb[j][2] = e * in->light[j].rgb[2];
				}
				prv->leaflight[i].count = 1;
				prv->leaflight[i].point = lightpoint++;
			}
		}

		if (out->cluster < -1 || out->cluster >= clusterbound)
		{	//FTESurf Patch 277(b): see the essay above the loop.  Counted here, reported once below.
			if (!badclusters++)
			{
				badleaf = i;
				badvalue = out->cluster;
			}
			out->cluster = -1;
		}

		if (out->cluster >= mod->numclusters)
			mod->numclusters = out->cluster + 1;
	}
	mod->pvsbytes = ((mod->numclusters + 31)>>3)&~3;

	/*FTESurf Patch 2179: A MAP WHOSE EVERY LEAF IS IN AREA 0 HAS NO AREAS, AND AREA 0 IS WHERE YOU PLAY.

	  vbsp puts solid and outside leaves in area 0 and playable space in areas 1+, so VBSP_EdictInFatPVS reads an
	  entity in area 0 seen from area 0 as "fully outside the world, invisible to all". A map compiled without its
	  areas flooded (bhop_anomalous, an HL1 conversion with no vis: all 7559 leaves in area 0) then sends NO
	  area-tested entity to anyone: its func_walls had to be forced by QC (P2118), and its ladders -- func_brush
	  entities, the only brushes on the map with the ladder contents -- never reached client prediction, so every
	  climb mispredicted every tick (at 300 ms the corrections forced a full replay each frame: 4-5 ms of prediction,
	  under 180 fps). Source never culls area 0 when it draws either (R_CullNode; Patch 1271 here). With no second
	  area there is nothing for an area test to separate, so such a map skips it; the PVS test stays.*/
	{
		int k;
		prv->area0only = true;
		for (k = 0; k < count; k++)
			if (mod->leafs[k].area != 0)
			{
				prv->area0only = false;
				break;
			}
	}
	if (badclusters)	//FTESurf Patch 277(b): one line per map, never per leaf
		Con_Printf(CON_WARNING "%s: %i of %i leafs have a cluster outside 0..%i (first: leaf %i = %i) -- treated as -1 (no cluster)\n",
			mod->name, badclusters, count, clusterbound - 1, badleaf, badvalue);

	/*
	FTESurf Patch 273 -- BUCKET THE LEAVES BY CLUSTER.

	IT HAS TO BE HERE AND NOWHERE EARLIER, and that is not a style preference.
	VBSP_LoadVisibility runs FIRST (see the load order in VBSP_LoadMap) and sets
	mod->numclusters from the vis lump's own header; the loop directly above then
	OVERWRITES it with max(leaf->cluster)+1.  Building the index against the
	earlier value gives an array of the wrong length, and the failure mode is a
	rare out-of-bounds write on some other map -- not a crash on load here.  The
	line above this comment is the first point at which numclusters is final.

	`out` has been walked off the end of the array by the loop, so re-derive from
	mod->leafs rather than reusing it.

	GMalloc is calloc-backed, so first[] starts zeroed and the histogram is a
	straight ++.  Both arrays hang off mod->memgroup and die with the model.
	*/
	if (mod->numclusters > 0 && count > 0)
	{
		unsigned int *first;
		unsigned int n = 0, k;
		mleaf_t *lv = mod->leafs;
		int c;

		first = plugfuncs->GMalloc(&mod->memgroup, sizeof(*first) * (mod->numclusters + 1));

		for (i = 0; i < count; i++)			//pass 1: histogram into first[c+1]
		{
			c = lv[i].cluster;
			if (c >= 0 && c < mod->numclusters)
			{	first[c+1]++;	n++;	}
		}
		for (i = 0; i < mod->numclusters; i++)	//pass 2: prefix sum
			first[i+1] += first[i];

		prv->clusterleafs = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->clusterleafs) * (n?n:1));

		for (i = 0; i < count; i++)			//pass 3: scatter, first[] as cursor
		{
			c = lv[i].cluster;
			if (c >= 0 && c < mod->numclusters)
				prv->clusterleafs[first[c]++] = (unsigned int)i;
		}
		//pass 3 left first[c] == end-of-cluster-c, i.e. shifted one left.
		//slide it back so first[c]..first[c+1] brackets cluster c again.
		for (k = mod->numclusters; k > 0; k--)
			first[k] = first[k-1];
		first[0] = 0;

		prv->clusterfirstleaf = first;
		prv->numclusteredleafs = n;

		Con_DPrintf("%s: %u of %i leafs bucketed into %i clusters (%u KB)\n",
			mod->name, n, count, mod->numclusters,
			(unsigned)((sizeof(*first)*(mod->numclusters+1) + sizeof(*prv->clusterleafs)*n) >> 10));
	}

	return true;
}

typedef struct
{
	unsigned short portalnum;
	unsigned short otherarea;

	unsigned short firstvert;
	unsigned short numverts;
	unsigned int planenum;
} hl2dareaportal_t;
typedef struct
{	//Strata v25 (LUMP_AREAPORTALS_VERSION 1): all 32-bit
	unsigned int	portalnum;
	unsigned int	otherarea;
	unsigned int	firstvert;
	unsigned int	numverts;
	int				planenum;
} strata_dareaportal_t;
static qboolean VBSP_LoadAreaPortals (model_t *mod, qbyte *mod_base, vlump_t *l, vlump_t *lump_verts)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	int			i;
	q2dareaportal_t		*out;
	int			count, vcount;
	vec3_t		*inverts;
	mesh_t		mesh;
	//Strata v25 widened all fields (12->20 bytes).
	qboolean wide = (l->version >= 1);
	size_t elemsz = wide ? sizeof(strata_dareaportal_t) : sizeof(hl2dareaportal_t);
	hl2dareaportal_t    *ins = (void *)(mod_base + l->fileofs);
	strata_dareaportal_t *inl = (void *)(mod_base + l->fileofs);

	if (l->filelen % elemsz)
	{
		Con_Printf (CON_ERROR "VBSP_LoadAreaPortals: funny lump size\n");
		return false;
	}
	count = l->filelen / elemsz;

	inverts = (void *)(mod_base + lump_verts->fileofs);
	if (lump_verts->filelen % sizeof(*inverts))
	{
		Con_Printf (CON_ERROR "VBSP_LoadAreaPortals: funny lump size\n");
		return false;
	}
	vcount = lump_verts->filelen / sizeof(*inverts);

	if (count > MAX_Q2MAP_AREAS)
	{
		Con_Printf (CON_ERROR "Map has too many areas\n");
		return false;
	}

	out = prv->areaportals = plugfuncs->GMalloc(&mod->memgroup, sizeof(*out) * count);
	prv->portalpoly = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->portalpoly)*count);
	prv->portalplane = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->portalplane)*count);
	prv->numareaportals = count;

	mesh.xyz_array = plugfuncs->GMalloc(&mod->memgroup, sizeof(*mesh.xyz_array)*vcount);
	for (i=0 ; i<vcount ; i++)
	{
		mesh.xyz_array[i][0] = LittleFloat(inverts[i][0]);
		mesh.xyz_array[i][1] = LittleFloat(inverts[i][1]);
		mesh.xyz_array[i][2] = LittleFloat(inverts[i][2]);
	}
	mesh.indexes = plugfuncs->GMalloc(&mod->memgroup, sizeof(*mesh.indexes)*64*3);
	mesh.st_array = plugfuncs->GMalloc(&mod->memgroup, sizeof(*mesh.st_array)*64);
	for (i=0 ; i<64 ; i++)
	{
		Vector2Set(mesh.st_array[i], 0,0);
		mesh.indexes[i*3+0] = 0;
		mesh.indexes[i*3+1] = i+1;
		mesh.indexes[i*3+2] = i+2;
	}

	for (i=0 ; i<count ; i++, out++)
	{
		unsigned int portalnum, otherarea, firstvert, numverts;
		int planenum;
		if (wide)
		{
			portalnum = LittleLong(inl[i].portalnum);  otherarea = LittleLong(inl[i].otherarea);
			firstvert = LittleLong(inl[i].firstvert);   numverts  = LittleLong(inl[i].numverts);
			planenum  = LittleLong(inl[i].planenum);
		}
		else
		{
			portalnum = (unsigned short)LittleShort(ins[i].portalnum);  otherarea = (unsigned short)LittleShort(ins[i].otherarea);
			firstvert = (unsigned short)LittleShort(ins[i].firstvert);   numverts  = (unsigned short)LittleShort(ins[i].numverts);
			planenum  = LittleLong(ins[i].planenum);
		}
		out->portalnum = portalnum;
		out->otherarea = otherarea;

		prv->portalplane[i] = mod->planes + planenum;

		prv->portalpoly[i].xyz_array = mesh.xyz_array+firstvert;
		prv->portalpoly[i].st_array = mesh.st_array;
		prv->portalpoly[i].numvertexes = numverts;

		if (prv->portalpoly[i].numvertexes>2)
		{
			prv->portalpoly[i].istrifan = true;
			prv->portalpoly[i].indexes = mesh.indexes;
			prv->portalpoly[i].numindexes = (prv->portalpoly[i].numvertexes-2)*3;
		}
	}

	return true;
}

/*
FTESurf Patch 250: THE DISPLACEMENT THE MAPPER TICKED "NO COLLISION" ON.

Source overloads ddispinfo_t's minTess field.  vbsp writes

	the flags the mapper ticked into it, and marks the word as flags by
	setting its top bit, 0x80000000			(utils/vbsp/disp_vbsp.cpp:326-327)

and every reader tests the magic bit before believing the low bits:

	when it is up, the word holds the displacement's collision opt-outs;
	when it is down, the tessellation number the field
	is named after			(public/builddisp.cpp:758-761)

so the field is a minimum tessellation only when the magic bit is CLEAR.  Every
displacement in a 90-map sample of the library had it set, so in practice this
is a flags word and nothing else -- but the test is cheap and a map compiled by
an older vbsp would otherwise read a tessellation level as a collision opt-out.

WHY IT MATTERS.  The hull sweep that player movement runs is gated on it:

	CDispCollTree::AABBTree_SweepAABB begins by looking for the no-hull
	flag (SURF_NOHULL_COLL).  Where that is set the sweep answers "no hit"
	at once, and not one triangle is
	looked at			(public/dispcoll_common.cpp:892-897)

and that gate is SEPARATE from the caller's contents mask.  Reading contents
alone is not enough and is how this was missed: surf_demise's elly/animated_smoke
carries CONTENTS_WINDOW|CONTENTS_TRANSLUCENT, and CONTENTS_WINDOW *is* in
MASK_PLAYERSOLID, so by the brush rules the smoke should stop you.  It does not,
because all 552 of its displacements also carry minTess 0x80000006 -- the mapper
ticked "no physics collision" and "no hull collision" in Hammer and vbsp wrote it
down.  Across the sample, 2184 of 4719 displacements (46%) are NOHULL, spread
over 7 of the 28 maps that use displacements at all.  Every one of them has been
an invisible wall here.

Source's ray path adds a second gate these do not:
	a ray goes straight through unless the contents overlap MASK_OPAQUE	(dispcoll_common.cpp:573,660)
MASK_OPAQUE is SOLID|MOVEABLE|OPAQUE and excludes WINDOW, so a translucent
displacement is invisible to bullets and line-of-sight as well.  Not implemented
-- see the note at the BIH build for why FTE cannot express hull-vs-ray
separately, and what that costs.
*/
#define DISPSURF_NOPHYSICS_COLL	0x2	//vphysics only -- FTE has no vphysics for world geometry
#define DISPSURF_NOHULL_COLL	0x4	//box/hull sweeps: the player walks through
#define DISPSURF_NORAY_COLL		0x8	//point traces: bullets and line-of-sight
#define DISPSURF_FLAGSVALID		0x80000000u	//"minTess is really a flags word"

typedef struct
{	//the main displacement lump
	vec3_t position;	//not really sure how to use this.
	int firstvert;		//((1<<power)+1) squared verts
	/*
	m_iDispTriStart -- an index into VLUMP_DISP_TRIFLAGS, not flags.  UNREAD, and
	deliberately so: the only bit in that lump we would act on is
	DISPTRI_TAG_REMOVE (bspfile.h:581), which would mean "this triangle is neither
	drawn nor solid", and vbsp cannot emit it.  map.cpp:1223 rebuilds the tag word
	from scratch -- `nTriTags = 0`, then WALKABLE and BUILDABLE and nothing else --
	so REMOVE, SURFACE and the two SURFPROP bits are dropped by the compiler before
	they ever reach a .bsp.  Confirmed against the library rather than inferred:
	across all 1310 maps, 178459 displacements and 20.5M triangles, exactly two tag
	words ever occur, 0x0002 (WALKABLE) and 0x0006 (WALKABLE|BUILDABLE), and 41.8%
	of triangles carry one -- so the lump is populated and the zero is real, not an
	unwritten field.  Both surviving bits are NPC navigation hints, which this
	engine has no use for.  Reading the lump would cost a per-triangle indirection
	on every displacement in the game to act on a bit that is never set.
	*/
	int firsttriflags;
	int power;
	int mintess;	//minTess, OR the DISPSURF_* flags when DISPSURF_FLAGSVALID is set. See above.
	float smoothangle;
	unsigned int contents;
	unsigned short faceidx; //mod->surfaces index
	unsigned int lightmapalphaoffset;	//erk, rgba? that's going to restrict lightmap formats.
	unsigned int lightofs;	//extents? cabbage? oh noes we've gone mad again! or is this some special blend weights in addition to the surface's lighting?
	struct
	{	//erk
		unsigned short peer;
		unsigned char orientation;
		unsigned char span;
		unsigned char peerspan;
	} edgepeers[8];	//two per edge
	struct
	{	//no idea how this works
		unsigned short peer[4];
		unsigned char numpeers;
	} cornerpeers[4];
	unsigned int allowedverts[10];
} hl2ddisplacement_t;
typedef struct
{
	vec3_t norm;
	float dist;
	float alpha;	//vertex alpha.
} hl2displacementvert_t;
static qboolean VBSP_LoadDisplacements (model_t *mod, qbyte *mod_base, vlump_t *lumps)
{
	vbspinfo_t			*prv = (vbspinfo_t*)mod->meshinfo;
	vlump_t 			*l = &lumps[VLUMP_DISP_INFO];
	vlump_t 			*vl = &lumps[VLUMP_DISP_VERTS];
	dispinfo_t			*out;
	int					i, count, x, y;
	hl2displacementvert_t *inv;
	struct dispvert_s	*verts;
	vecV_t				*xyz;
	index_t 			*indexes;
	index_t 			*cindexes;	//FTESurf Patch 256
	size_t				maxverts, maxflipped;
	msurface_t 			*surf;
	float *sverts[4];
	signed int e, idx;
	float fx,fy;
	vec3_t p, base;
	size_t stride;

	int primary;
	float pdist,dist;

	//Strata v25 (LUMP_DISPINFO_VERSION 1): m_iMapFace (faceidx) widened 16->32 bit and the neighbour
	//arrays grew, so the record STRIDE is 232 not 176.  Every field the loader reads (position, firstvert,
	//power, contents, faceidx) sits at the SAME offset in both layouts -- only faceidx's width and the
	//overall stride differ -- so read fields through the classic struct but stride/faceidx per version.
	qbyte  *dispbase = mod_base + l->fileofs;
	qboolean dispwide = (l->version >= 1);
	size_t  dispstride = dispwide ? 232 : sizeof(hl2ddisplacement_t);
	#define DISPAT(idx) ((hl2ddisplacement_t*)(dispbase + (size_t)(idx)*dispstride))
	#define DISPFACE(dp) (dispwide ? (unsigned int)LittleLong(*(unsigned int*)((qbyte*)(dp)+36)) : (dp)->faceidx)

	if (l->filelen % dispstride)
	{
		Con_Printf ("VBSP_LoadDisplacements: funny lump size in %s\n",mod->name);
		return false;
	}
	count = l->filelen / dispstride;
	if (!count)
		return true;	//nothing to worry about.
	out = plugfuncs->GMalloc(&mod->memgroup, count*sizeof(*out));

	for (maxverts = 0, i = 0; i < count; i++)
		maxverts += ((1<<DISPAT(i)->power)) * ((1<<DISPAT(i)->power));
	indexes = plugfuncs->GMalloc(&mod->memgroup, maxverts*sizeof(*indexes)*6);

	/*
	FTESurf Patch 256: THE COLLISION TRIANGLES ARE WOUND BACKWARDS ON A THIRD OF
	ALL DISPLACEMENTS, AND THE PLAYER STANDS FOUR UNITS ABOVE THE TERRAIN.

	com_bih.c:305 builds a collision triangle's face plane as
	cross(p1-p2, p3-p2), and com_bih.c:309 then gives it a hardcoded four units
	of solid BEHIND that plane:  planes[1].dist = -planes[0].dist + 4.  The prism
	is one-sided, so which way that plane points decides whether those four units
	are buried under the terrain (right) or stacked on top of it (wrong).

	Nothing here ever told it.  The winding of the index pattern below is fixed in
	(x,y) grid space, and whether that comes out clockwise or anticlockwise in the
	world depends on the order of the four base verts -- which comes from the face,
	which Source winds around its OUTWARD normal, which is (side ? -plane : +plane).
	So on a dface_t with side set -- SURF_PLANEBACK here, :2495 -- every triangle
	is handed to the BIH inside out.

	MEASURED, reimplementing this whole function over the map library (23 maps with
	displacements, 10288 displacements, 1.1M collision triangles):

		side==0   7183 displacements   741880 tris outward (99.66%)     2536 inverted
		side==1   3105 displacements     1287 tris outward  (0.36%)   354585 INVERTED

	That is not a tendency, it is the discriminator, and side==1 is 30.2% of every
	displacement in the library.  On all of them the player rests 4/|n_z| units up
	-- 4 flat, 5.7 on a 45 degree face -- on an invisible slab, with a perfectly
	standable up normal, so nothing about it reads as a collision bug.  Where such
	a displacement meets a correctly wound neighbour that is a 4-6 unit step with
	no visual cue at all: the seam snag.

	The fix is a separate index array rather than a flip in place, because idx is
	memcpy'd straight into the render mesh at :2761 and the renderer is not part of
	this bug.  Cost is one index_t per index on the flipped third of displacements.
	*/
	for (maxflipped = 0, i = 0; i < count; i++)
	{
		unsigned int fi = DISPFACE(DISPAT(i));
		if (fi < (unsigned int)mod->numsurfaces &&
			(mod->surfaces[fi].flags & SURF_PLANEBACK))
			maxflipped += ((1<<DISPAT(i)->power)) * ((1<<DISPAT(i)->power));
	}
	cindexes = maxflipped ? plugfuncs->GMalloc(&mod->memgroup, maxflipped*sizeof(*cindexes)*6) : NULL;

	for (maxverts = 0, i = 0; i < count; i++)
		maxverts += ((1<<DISPAT(i)->power)+1) * ((1<<DISPAT(i)->power)+1);
	verts = plugfuncs->GMalloc(&mod->memgroup, maxverts*sizeof(*verts));
	xyz = plugfuncs->GMalloc(&mod->memgroup, maxverts*sizeof(*xyz));

	prv->displacements = out;
	prv->numdisplacements = count;
	for (i = 0; i < count; i++, out++)
	{
		hl2ddisplacement_t *in = DISPAT(i);
		unsigned int faceidx = DISPFACE(in);
		surf = mod->surfaces + faceidx;
		if (surf->numedges != 4)
		{
			Con_Printf ("VBSP_LoadDisplacements: displacement surface doesn't have 4 edges in %s\n",mod->name);
			return false;
		}

		//find the 4 verts... messy.
		for (x = 0; x < 4; x++)
		{
			e = mod->surfedges[surf->firstedge+x];
			idx = e < 0;
			if (idx)
				e = -e;
			if (e < 0 || e >= mod->numedges)
				sverts[x] = mod->vertexes[0].position;
			else
				sverts[x] = mod->vertexes[mod->edges[e].v[idx]].position;
		}

		//this is just stupid and pointless.
		//the in->position point tells us which point is the primary one, instead of just rotating the edges.
		primary = 0;
		pdist = FLT_MAX;
		for (x = 0; x < 4; x++)
		{
			VectorSubtract(sverts[x], in->position, p);
			dist = DotProduct(p,p);
			if (dist < pdist)
			{
				pdist = dist;
				primary = x;
			}
		}

		out->surf = surf;
		prv->surfdisp[faceidx] = out;	//the surface needs to be able to get its proper info when building vbos
		surf->flags |= SURF_DISPLACEMENT;	//FTESurf Patch 2303: batched apart for r_wireframe_displacements (faces load first)
		ClearBounds(out->aamin, out->aamax);
		out->lightopaque = !!(in->contents & VBSP_MASK_LIGHTOPAQUE);
		out->contents = VBSP_TranslateContentBits(prv,in->contents);
		//FTESurf Patch 250: only a flags word when the magic bit says so; a bare
		//minTess is a tessellation level and means no opt-out at all.
		out->collflags = (in->mintess & DISPSURF_FLAGSVALID) ? (in->mintess & ~DISPSURF_FLAGSVALID) : 0;
		out->width = (1<<in->power);
		out->height = (1<<in->power);

		out->idx = indexes;
		stride = out->width+1;
		for (y=0 ; y<out->height ; y++)
		for (x=0 ; x<out->width ; x++)
		{
			if ((x+y)&1)
			{	//a diamond pattern - flipping alternately
				*indexes++ = (x+0)+(y+1)*stride;
				*indexes++ = (x+1)+(y+1)*stride;
				*indexes++ = (x+1)+(y+0)*stride;
				*indexes++ = (x+0)+(y+1)*stride;
				*indexes++ = (x+1)+(y+0)*stride;
				*indexes++ = (x+0)+(y+0)*stride;
			}
			else
			{
				*indexes++ = (x+0)+(y+0)*stride;
				*indexes++ = (x+0)+(y+1)*stride;
				*indexes++ = (x+1)+(y+1)*stride;
				*indexes++ = (x+0)+(y+0)*stride;
				*indexes++ = (x+1)+(y+1)*stride;
				*indexes++ = (x+1)+(y+0)*stride;
			}
		}
		out->numindexes = indexes - out->idx;

		//FTESurf Patch 256: the outward-wound copy the BIH gets.  Swapping the
		//last two indices of each triangle is the whole flip; the render mesh
		//keeps out->idx untouched.  hl2_dispwinding 0 aliases them again and
		//reproduces every build before this one exactly.
		if (cindexes && hl2_dispwinding->ival && (surf->flags & SURF_PLANEBACK))
		{
			out->cidx = cindexes;
			for (x = 0; x < (int)out->numindexes; x += 3)
			{
				*cindexes++ = out->idx[x+0];
				*cindexes++ = out->idx[x+2];
				*cindexes++ = out->idx[x+1];
			}
		}
		else
			out->cidx = out->idx;

		inv = (void *)(mod_base + vl->fileofs);
		inv += in->firstvert;
		out->verts = verts;
		out->xyz = xyz;
		for (y = 0; y <= out->height; y++)
			for (x = 0; x <= out->width; x++)
			{
				//I have no idea if this is right. probably not. oh well.
				fx = (float)x/out->width;
				fy = (float)y/out->height;
				VectorClear(base);
				VectorMA(base, (1-fx)*(1-fy), sverts[(primary+0)&3], base);
				VectorMA(base, (1-fx)*(  fy), sverts[(primary+1)&3], base);
				VectorMA(base, (  fx)*(  fy), sverts[(primary+2)&3], base);
				VectorMA(base, (  fx)*(1-fy), sverts[(primary+3)&3], base);
				verts->st[0] = DotProduct(base, surf->texinfo->vecs[0]) + surf->texinfo->vecs[0][3];
				verts->st[1] = DotProduct(base, surf->texinfo->vecs[1]) + surf->texinfo->vecs[1][3];

				VectorScale(inv->norm, inv->dist*hl2_displacement_scale->value, p);
				VectorNormalize2(p, verts->norm);
				VectorAdd(base, p, (*xyz));
				verts->alpha = inv->alpha;
				AddPointToBounds((*xyz), out->aamin, out->aamax);

				inv++;
				verts++;
				xyz++;
			}

		surf->mesh->numindexes = out->numindexes;
		surf->mesh->numvertexes = verts-out->verts;
	}
	return true;
}

typedef struct
{
	short		planenum;
	qbyte		side;
	qbyte		onnode;	//o.O

	int			firstedge;		// we must support > 64k edges
	unsigned short		numedges;
	unsigned short		texinfo;

	unsigned short		dispinfo;
	short		fogvolume;

// lighting info
	qbyte		styles[4];
	int			lightofs;		// start of [numstyles*surfsize] samples
	float		surfacearea;
	int			extents_min[2];
	int			extents_size[2];

	int			origface;
	unsigned short numprims;
	unsigned short firstprim;
	unsigned int smoothinggroup;
} hl2dface_t;
typedef struct
{	//Strata v25 (LUMP_FACES_VERSION 2): 32-bit planenum/numedges/texinfo/dispinfo/fogvolume
	unsigned int	planenum;
	qbyte			side;
	qbyte			onnode;
	int				firstedge;
	int				numedges;
	int				texinfo;
	int				dispinfo;
	int				fogvolume;
	qbyte			styles[4];
	int				lightofs;
	float			surfacearea;
	int				extents_min[2];
	int				extents_size[2];
	int				origface;
	unsigned int	primbits;		// m_EnableShadows:1 | m_NumPrims:31
	unsigned int	firstprim;
	unsigned int	smoothinggroup;
} strata_dface_t;


typedef struct
{
	int			padding[8];
	short		planenum;
	qbyte		side;
	qbyte		onnode;	//o.O

	int			firstedge;		// we must support > 64k edges
	unsigned short		numedges;
	unsigned short		texinfo;

	unsigned short		dispinfo;
	short		fogvolume;

// lighting info
	qbyte		styles[8];
	qbyte		day[8];
	qbyte		night[8];
	int			lightofs;		// start of [numstyles*surfsize] samples
	float		surfacearea;
	int			extents_min[2];
	int			extents_size[2];

	int			origface;
	unsigned int smoothinggroup;
} vampiredface_t;

static qboolean VBSP_LoadFaces_Vampire (model_t *mod, qbyte *mod_base, vlump_t *lumps, int version)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	vlump_t *l = &lumps[VLUMP_FACES_LDR];
	vampiredface_t	*in;
	msurface_t 	*out;
	int			i, count, surfnum;
	int			planenum;
	int			ti, st;
	int			lumpsize = sizeof(*in);

	mesh_t		*meshes;

	in = (void *)(mod_base + l->fileofs);
	if (l->filelen % lumpsize)
	{
		Con_Printf ("VBSP_LoadFaces_Vampire: funny lump size in %s\n",mod->name);
		return false;
	}
	count = l->filelen / lumpsize;
	out = plugfuncs->GMalloc(&mod->memgroup, count*sizeof(*out));
	prv->surfdisp = plugfuncs->GMalloc(&mod->memgroup, count * sizeof(*prv->surfdisp));

	meshes = plugfuncs->GMalloc(&mod->memgroup, count*sizeof(*meshes));

	mod->surfaces = out;
	mod->numsurfaces = count;

	mod->lightmaps.surfstyles = 1;

	for ( surfnum=0 ; surfnum<count ; surfnum++, in = (void*)((qbyte*)in+lumpsize), out++)
	{
		out->firstedge = LittleLong(in->firstedge);
		out->numedges = (unsigned short)LittleShort(in->numedges);
		out->flags = 0;
		out->mesh = meshes+surfnum;
		out->mesh->numvertexes = out->numedges;
		out->mesh->numindexes = (out->mesh->numvertexes-2)*3;

		planenum = (unsigned short)LittleShort(in->planenum);
		if (in->side)
			out->flags |= SURF_PLANEBACK;
		if (!in->onnode)
			out->flags |= SURF_OFFNODE;

		out->plane = mod->planes + planenum;

		ti = (unsigned short)LittleShort (in->texinfo);
		if (ti < 0 || ti >= mod->numtexinfo)
		{
			Con_Printf (CON_ERROR "VBSP_LoadFaces: bad texinfo number\n");
			return false;
		}
		out->texinfo = mod->texinfo + ti;

		if (out->texinfo->flags & TI_SKY)
		{
			out->flags |= SURF_DRAWSKY|SURF_DRAWTILED;
		}
		if (out->texinfo->flags & TI_WARP)
		{
			out->flags |= SURF_DRAWTURB|SURF_DRAWTILED;
		}
		/*
		FTESurf: hide the tool brushes.

		VBSP writes Source's SURF_NODRAW (0x80) into the texinfo lump for every
		clip, playerclip, nodraw, skip, hint and areaportal face, and we have been
		reading it into texinfo->flags since the loader was written (TIHL2_NODRAW
		above) -- and then never looking at it again.  The two lines above are the
		pattern: a texinfo flag only reaches the renderer once it is copied onto
		the SURFACE.  Without this, surf_null draws its ramp clip brushes as solid
		lightmapped walls.

		Mod_Batches_Generate already knows what to do with it (gl_model.c, it swaps
		in a "surfaceparm nodraw" shader), so this is the whole fix.

		COLLISION IS UNAFFECTED.  Brush contents come from the brush/brushside
		lumps, not from faces -- a playerclip still clips, it just stops being
		painted.
		*/
		if ((out->texinfo->flags & TI_NODRAW) && hl2_hidetools->ival)
			out->flags |= SURF_NODRAW;

		out->lmshift = 0;
		out->texturemins[0] = in->extents_min[0];
		out->texturemins[1] = in->extents_min[1];
		out->extents[0] = in->extents_size[0];
		out->extents[1] = in->extents_size[1];

	// lighting info

		for (i=0 ; i<Q1Q2BSP_STYLESPERSURF ; i++)
		{
			st = in->styles[i];
			if (st == 255)
				st = INVALID_LIGHTSTYLE;
			else if (mod->lightmaps.maxstyle < st)
				mod->lightmaps.maxstyle = st;
			out->styles[i] = st;
		}
		for (; i<MAXCPULIGHTMAPS ; i++)
			out->styles[i] = INVALID_LIGHTSTYLE;
		for (i = 0; i<MAXRLIGHTMAPS ; i++)
			out->vlstyles[i] = INVALID_VLIGHTSTYLE;
		i = LittleLong(in->lightofs);
		if (i == -1 || !mod->lightdata)
			out->samples = NULL;
		else
			out->samples = mod->lightdata + i;

	// set the drawing flags

		if (out->texinfo->flags & TI_WARP)
			out->flags |= SURF_DRAWTURB;
	}

	return true;
}

typedef struct vbsp_luxeltable_s vbsp_luxeltable_t;

#ifdef HAVE_CLIENT
/*
FTESurf Patch 281 -- one luxel, from Source's linear ColorRGBExp32 to the sRGB
E5BGR9 the renderer wants.  This is VBSP_LoadLighting's loop body, lifted out
unchanged so VBSP_RepackLighting can run the identical conversion a face at a
time.
*/
struct vbsp_luxeltable_s
{
	float channel[256][256];
	float scale[30];
};

static float VBSP_LuxelChannel(float m, unsigned int channel)
{
	float linear = m * channel;
	return M_LinearToSRGB(linear, 1.0);
}

static vbsp_luxeltable_t *VBSP_LuxelTable(size_t words)
{
	vbsp_luxeltable_t *table;
	int exp, channel;

	// Use the scalar path on small lumps (setup costs more) or targets
	// that can keep intermediates at greater than float precision.
	if (FLT_EVAL_METHOD != 0 || words < 256 * 256 || !(table = malloc(sizeof(*table))))
		return NULL;
	for (exp = 0; exp < 256; exp++)
	{
		float m = pow(2, (signed char)exp)/255.0;
		for (channel = 0; channel < 256; channel++)
			table->channel[exp][channel] = VBSP_LuxelChannel(m, channel);
	}
	for (exp = -14; exp <= 15; exp++)
		table->scale[exp+14] = pow(2, exp-9);
	return table;
}

static unsigned int VBSP_ConvertLuxel(const qbyte *src, const vbsp_luxeltable_t *table)
{
	int e = 0;
	float m;
	float scale;
	unsigned int hdr;
	vec3_t rgb;

	// Very large positive exponents can overflow the legacy packer's
	// float-to-int cast. Keep those inputs on the original scalar path.
	if (table && (src[3] <= 60 || src[3] >= 128))
	{
		const float *row = table->channel[src[3]];
		rgb[0] = row[src[0]];
		rgb[1] = row[src[1]];
		rgb[2] = row[src[2]];
	}
	else
	{
		m = pow(2, (signed char)src[3])/255.0;
		rgb[0] = m * src[0];
		rgb[1] = m * src[1];
		rgb[2] = m * src[2];
		rgb[0] = M_LinearToSRGB(rgb[0], 1.0);
		rgb[1] = M_LinearToSRGB(rgb[1], 1.0);
		rgb[2] = M_LinearToSRGB(rgb[2], 1.0);
	}

	//encode output
	m = max(max(rgb[0], rgb[1]), rgb[2]);
	if (m < 0)
		m = 0;

	if (m >= 0.5)
	{	//positive exponent
		while (m >= (1<<(e)) && e < 30-15)	//don't do nans.
			e++;
	}
	else
	{	//negative exponent...
		while (m < 1/(1<<-e) && e > -14)	//don't do denormals.
			e--;
	}

	scale = table ? table->scale[e+14] : pow(2, e-9);
	hdr = (unsigned int)(e+15) << 27;
	hdr |= bound(0, (int)(rgb[0]/scale + 0.5), 0x1ff)<<0;
	hdr |= bound(0, (int)(rgb[1]/scale + 0.5), 0x1ff)<<9;
	hdr |= bound(0, (int)(rgb[2]/scale + 0.5), 0x1ff)<<18;
	return hdr;
}

/*
FTESurf Patch 281 -- faces whose lightmap does not start on a 4-byte boundary.

THE CONTRACT.  Surf_BuildLightMap reads a face's E5BGR9 samples as
((unsigned int*)src)[i] (engine/client/r_surf.c:1556, :1854) and r_texdiag's
LUX census does the same (:4791), so surf->samples must be 4-byte aligned.
VBSP_LoadFaces hands out mod->lightdata + lightofs with the file's byte
offset unchanged, and VBSP_LoadLighting converted the lump as 4-byte words
counted from byte 0.  Stock VRAD keeps every lightofs on that grid: a face
block is 4 bytes of average colour per style followed by
styles * sets * luxels * 4 bytes of samples (mp/src/utils/vrad/lightmap.cpp:3396,
radial.cpp:739), all multiples of 4.

NINE MAPS DO NOT.  bhop_24, surf_mjk, surf_at_the_limit, surf_windrunner,
surf_swagtoast, surf_borderlands, surf_legends, surf_sup and surf_colours
(1310 censused, 1199 of the 1208 parseable at exactly 0.0% misaligned) store
one undocumented extra byte per luxel after each face's sample sets, so
lightofs drifts off the grid and 69-75% of their lit faces land on residue
1, 2 or 3.  Their lighting lump carries lumpVersion 1 like everyone else's,
so there is no flag to read.  Measured on surf_borderlands: 2264 of 3154 lit
faces misaligned, {0:890, 1:736, 2:809, 3:719}, uniformly across materials
(DEV/VALUESAND40 76% of its area, the six SKYPPY3 metals 73-80%).

WHAT A MISALIGNED FACE LOOKED LIKE.  Two misreads compound.  The whole-lump
conversion, striding 4 from byte 0, takes a colour byte of one luxel as the
exponent of the next, so inside those faces it writes words that are either
saturated (E field 30) or dark; the reader then takes them at a further 1-3
byte shift, so the exponent field it sees is 31 (51% of luxels at residue 1,
12% at residue 2) or 0 (46% / 86% / 93% at residue 1/2/3).  E=31 makes
264 * 2^7 * 2^7 * 511 = 2.2e9 per channel, which passes 2^31 in the unsigned
blocklights accumulator, comes back into int r = *bl++ negative
(r_surf.c:927) and Surf_PackE5BRG9 clamps it to zero; E=0 is 2^-24 and rounds
to zero.  Replaying the exact path over the converted lump -- note that
1/(1<<-e) in both exponent loops (mod_vbsp.c VBSP_ConvertLuxel, r_surf.c:803)
is INTEGER division, so every value below 0.5 takes e = -1 -- gives 91% / 94%
/ 96% of luxels at residue 1/2/3 EXACTLY zero and 8% / 6% / 2% blown to
saturated primaries (the cyan and magenta streaks in the user's screenshot),
against 81% normal and 0% blown for aligned faces; 1718 of the 3154 lit faces,
61% of the lit area, are more than 90% exact zero.  So the map came out as
smooth, exact-zero black on three fifths of its area with a lit face here and
there -- the 28% of faces that happened to be aligned -- which is what was
reported as "the textures are all messed up".

THE FIX IS NOT "ROUND LIGHTOFS DOWN": that shifts every luxel of the face by
up to three quarters of a sample and reads the previous face's tail as the
first one.  Instead, when any lit face is off the grid, rebuild the lightmap
one face at a time from the RAW lump: each face's samples are converted from
where the file really puts them into a fresh buffer at a 4-byte position, and
surf->samples is repointed.  Only set 0 of each style is copied -- the flat,
non-directional set, which is what the reader consumes (radial.cpp:739 packs
it first; r_surf.c:1563 advances one set per style) -- so a bumped face's
block shrinks 4x and the per-style stride the reader assumes becomes true
for it.  Where style k's set 0 sits is the stock formula
lightofs + k*sets*luxels*4: measured on surf_sup's 2629 two-style faces, all
71,229 exponent bytes at that offset are in VRAD's range, versus 43% out of
range if the extra bytes were interleaved per style.  Bounds are checked per
style against the raw lump; a style off the end is written black and counted.
No map in the nine overruns.

Nothing else reads lightdata by offset on this path: sunvisdata is set only by
the Q1 BSPX loader (gl_model.c:2544) and deluxdata is never set for VBSP, so
the byte positions can change freely.  The converted whole-lump buffer stays
in the model's memgroup until the model is freed (there is no group free); on
the nine maps that is 1-28 MB held for the map's lifetime, noted rather than
hidden.

DIAGNOSTIC, not gated: one Con_Printf naming the map, the count and the new
size, on the nine maps only.  Every stock map returns silently at the first
census.  hl2_lightmap_repack 0 is the A/B arm: it prints the same count and
leaves the old read in place, so "bhop_24 is black" can be reproduced on
demand.
*/
/* Luxels of one face, clamped at 0.  msurface_t.extents is a short filled from
   the file's int extents; a lit face whose extents came through as -2 or less
   would otherwise count negative, walk the pass-2 cursor backwards over the
   previous face and hand memset a wrapped size.  VBSP_ProbeLightmapStride
   (Patch 268 D1) guards the same case the same way.  A 0-luxel face keeps a
   non-NULL samples pointer and Mod_LightmapAllocSurf gives it no lightmap. */
static int VBSP_RepackLuxels(const msurface_t *surf)
{
	int smax = (surf->extents[0]>>surf->lmshift)+1;
	int tmax = (surf->extents[1]>>surf->lmshift)+1;
	return (smax > 0 && tmax > 0) ? smax*tmax : 0;
}

static void VBSP_RepackLighting(model_t *mod, qbyte *mod_base, vlump_t *lumps, const vbsp_luxeltable_t *table)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	const hltexinfo_t *tin = (const hltexinfo_t*)(mod_base + lumps[VLUMP_TEXINFO].fileofs);
	msurface_t	*surf;
	unsigned int *newdata, *dst;
	size_t		surfnum, lit = 0, misaligned = 0, truncated = 0, words = 0, cursor = 0;
	int			k, i, nst, sets, luxels;

	if (!mod->lightdata || !prv->lightraw)
		return;

	//pass 1: the census, and the size of the dense one-set-per-style layout.
	for (surfnum = 0; surfnum < mod->numsurfaces; surfnum++)
	{
		surf = mod->surfaces + surfnum;
		if (!surf->samples)
			continue;
		lit++;
		if ((surf->samples - mod->lightdata) & 3)
			misaligned++;
		for (nst = 0; nst < MAXCPULIGHTMAPS && surf->styles[nst] != INVALID_LIGHTSTYLE; nst++)
			;
		words += (size_t)nst * VBSP_RepackLuxels(surf);
	}
	if (!misaligned)
		return;	//every stock VRAD map: nothing to do and nothing to say.

	if (hl2_lightmap_repack && !hl2_lightmap_repack->ival)
	{
		Con_Printf("VBSP: %s: %u of %u lit faces have a lightofs off the 4-byte grid; hl2_lightmap_repack 0, left as-is (they draw black)\n",
			mod->name, (unsigned)misaligned, (unsigned)lit);
		return;
	}

	//pass 2: convert each face from where the file really keeps it.
	newdata = plugfuncs->GMalloc(&mod->memgroup, words * sizeof(*newdata));
	for (surfnum = 0; surfnum < mod->numsurfaces; surfnum++)
	{
		size_t rawofs;
		surf = mod->surfaces + surfnum;
		if (!surf->samples)
			continue;
		rawofs = surf->samples - mod->lightdata;	//== the file's lightofs: VBSP_LoadFaces added it unchanged
		luxels = VBSP_RepackLuxels(surf);
		for (nst = 0; nst < MAXCPULIGHTMAPS && surf->styles[nst] != INVALID_LIGHTSTYLE; nst++)
			;
		sets = (LittleLong(tin[surf->texinfo - mod->texinfo].flags) & TIHL2_BUMPLIGHT) ? 4 : 1;
		dst = newdata + cursor;
		for (k = 0; k < nst; k++, dst += luxels)
		{
			const qbyte *src = prv->lightraw + rawofs + (size_t)k * sets * luxels * 4;
			if (rawofs + ((size_t)k * sets + 1) * luxels * 4 > prv->lightrawsize)
			{	//off the end of the lump: black, which is what an unreadable style was before.
				memset(dst, 0, luxels * sizeof(*dst));
				truncated++;
				continue;
			}
			for (i = 0; i < luxels; i++)
				dst[i] = VBSP_ConvertLuxel(src + 4*i, table);
		}
		surf->samples = (qbyte*)(newdata + cursor);
		cursor += (size_t)nst * luxels;
	}

	Con_Printf("VBSP: %s: %u of %u lit faces had a lightofs off the 4-byte grid -- lightmap repacked per face, %u -> %u bytes%s\n",
		mod->name, (unsigned)misaligned, (unsigned)lit, (unsigned)mod->lightdatasize, (unsigned)(words * sizeof(*newdata)),
		truncated ? " (some styles ran off the lump and were written black)" : "");
	mod->lightdata = (qbyte*)newdata;
	mod->lightdatasize = words * sizeof(*newdata);
	prv->lightrepacked = true;	//tells VBSP_ProbeLightmapStride (Patch 268 D1) the layout is now one set per style
}
#endif

#ifdef HAVE_CLIENT
//FTESurf Patch 1023: see VBSP_VertNormal.  Lumps that do not index every face vertex are left out.
static void VBSP_LoadVertNormals(model_t *mod, qbyte *mod_base, vlump_t *lumps)
{
	vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
	vlump_t *ln = &lumps[VLUMP_VERTNORMALS], *li = &lumps[VLUMP_VERTNORMALINDICES];
	const qbyte *in = mod_base + li->fileofs;
	const float *inn = (const float*)(mod_base + ln->fileofs);
	size_t nn = ln->filelen / sizeof(vec3_t), need = 0, w, i;
	unsigned int first;

	for (i = 0; i < (size_t)mod->numsurfaces; i++)
		need += mod->surfaces[i].numedges;
	if (!nn || !need || !li->filelen || nn > need)	//more normals than face vertices is no VRAD lump
		return;
	if ((size_t)li->filelen == need * 2)
		w = 2;
	else if ((size_t)li->filelen == need * 4)
		w = 4;
	else
	{
		Con_Printf("VBSP: %s keeps plane normals: %u vertex-normal index bytes for %u face vertices\n",
			mod->name, (unsigned)li->filelen, (unsigned)need);
		return;
	}
	prv->vertnormalidx = plugfuncs->GMalloc(&mod->memgroup, need * sizeof(*prv->vertnormalidx));
	for (i = 0; i < need; i++, in += w)
	{
		prv->vertnormalidx[i] = in[0] | (in[1] << 8) | ((w == 4) ? (in[2] << 16) | ((unsigned int)in[3] << 24) : 0);
		if (prv->vertnormalidx[i] >= nn)
		{
			Con_Printf("VBSP: %s keeps plane normals: vertex-normal index %u of %u\n",
				mod->name, prv->vertnormalidx[i], (unsigned)nn);
			return;
		}
	}
	prv->vertnormals = plugfuncs->GMalloc(&mod->memgroup, nn * sizeof(*prv->vertnormals));
	for (i = 0; i < nn; i++)
	{
		prv->vertnormals[i][0] = LittleFloat(inn[i*3+0]);
		prv->vertnormals[i][1] = LittleFloat(inn[i*3+1]);
		prv->vertnormals[i][2] = LittleFloat(inn[i*3+2]);
	}
	prv->surfvn = plugfuncs->GMalloc(&mod->memgroup, mod->numsurfaces * sizeof(*prv->surfvn));
	for (first = 0, i = 0; i < (size_t)mod->numsurfaces; i++)
	{
		prv->surfvn[i] = first;
		first += mod->surfaces[i].numedges;
	}
	Con_DPrintf("VBSP: %s %u vertex normals over %u face vertices\n", mod->name, (unsigned)nn, (unsigned)need);
}
#endif

/*
Patch 1559: where a world face has T-junction vertices and no corner a clean fan can start from,
vbsp writes a triangle list for it (utils/vbsp/faces.cpp, LUMP_PRIMITIVES 37 + LUMP_PRIMINDICES 39;
indices are into the face's own surfedge-ordered vertices).  A fan from vertex 0 runs triangle
edges through those vertices and leaves pixel cracks: surf_ace's "white light at the seams",
456 such faces there.  Kept only for the shape vbsp writes: one TRILIST, no extra verts.
*/
static void VBSP_FacePrims (vbspinfo_t *prv, model_t *mod, qbyte *mod_base, vlump_t *lumps, int surfnum, unsigned int np, unsigned int fp, int numedges)
{
	const qbyte *prim;
	const unsigned short *idx;
	unsigned int first, n, i, nprims, nidx;
	unsigned short *out;

	if (np != 1 || numedges < 4 || lumps[37].version != 0 || (lumps[37].filelen % 10) || (lumps[39].filelen & 1))
		return;
	nprims = lumps[37].filelen / 10;
	nidx = lumps[39].filelen / 2;
	if (fp >= nprims)
		return;
	prim = mod_base + lumps[37].fileofs + fp*10;	//u8 type, pad, u16 firstIndex, indexCount, firstVert, vertCount
	if (prim[0] != 0 || (prim[8] | prim[9]))
		return;
	first = prim[2] | (prim[3]<<8);
	n = prim[4] | (prim[5]<<8);
	if (n != (unsigned int)(numedges-2)*3 || first + n > nidx)
		return;
	idx = (const unsigned short *)(mod_base + lumps[39].fileofs) + first;
	for (i = 0; i < n; i++)
		if ((unsigned short)LittleShort(idx[i]) >= numedges)
			return;
	if (!prv->surfprimidx)
	{
		prv->numsurfprims = mod->numsurfaces;
		prv->surfprimidx = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->surfprimidx) * prv->numsurfprims);
	}
	if (surfnum < 0 || surfnum >= prv->numsurfprims)
		return;
	out = plugfuncs->GMalloc(&mod->memgroup, sizeof(*out) * n);
	for (i = 0; i < n; i++)
		out[i] = (unsigned short)LittleShort(idx[i]);
	prv->surfprimidx[surfnum] = out;
}

static qboolean VBSP_LoadFaces (model_t *mod, qbyte *mod_base, vlump_t *lumps, int version, const vbsp_luxeltable_t *table)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	vlump_t *l = &lumps[VLUMP_FACES_LDR];
	vlump_t *l2 = &lumps[VLUMP_FACES_HDR];
	qbyte		*inbase;
	msurface_t 	*out;
	int			i, count, surfnum;
	int			planenum;
	int			ti, st;
	int			lumpsize = sizeof(hl2dface_t);
	int			prefix = 0;
	int			nodrawn = 0;	//FTESurf: tool faces hidden, reported below
	qboolean	wide;

	mesh_t		*meshes;

	if (version == 17)
	{
		return VBSP_LoadFaces_Vampire(mod, mod_base, lumps, version);
	}

	if (l2->filelen && !(hl2_favour_ldr->ival && lumps[VLUMP_LIGHTING_LDR].filelen))
		l = l2;

	wide = (l->version >= 2);	//Strata v25 LUMP_FACES_VERSION 2 = 32-bit fields
	if (wide)
		lumpsize = sizeof(strata_dface_t);
	else if (version == 18)
	{	//this version seems to have rgbx*4 prefixed
		prefix = 4*4;
		lumpsize += 4*4;
	}
	inbase = (qbyte *)(mod_base + l->fileofs + prefix);
	if (l->filelen % lumpsize)
	{
		Con_Printf ("VBSP_LoadFaces: funny lump size in %s\n",mod->name);
		return false;
	}
	count = l->filelen / lumpsize;
	out = plugfuncs->GMalloc(&mod->memgroup, count*sizeof(*out));
	prv->surfdisp = plugfuncs->GMalloc(&mod->memgroup, count * sizeof(*prv->surfdisp));

	meshes = plugfuncs->GMalloc(&mod->memgroup, count*sizeof(*meshes));

	mod->surfaces = out;
	mod->numsurfaces = count;

	mod->lightmaps.surfstyles = 1;

	for ( surfnum=0 ; surfnum<count ; surfnum++, out++)
	{
		int firstedge, numedges, lightofs, extmin[2], extsize[2];
		qbyte side, onnode, *styles;
		unsigned int numprims = 0, firstprim = 0;	//Patch 1559, narrow faces only

		if (wide)
		{
			strata_dface_t *in = (strata_dface_t*)(inbase + (size_t)surfnum*lumpsize);
			firstedge  = LittleLong(in->firstedge);
			numedges   = LittleLong(in->numedges);
			planenum   = LittleLong(in->planenum);
			side       = in->side;
			onnode     = in->onnode;
			ti         = LittleLong(in->texinfo);
			extmin[0]  = LittleLong(in->extents_min[0]);  extmin[1]  = LittleLong(in->extents_min[1]);
			extsize[0] = LittleLong(in->extents_size[0]); extsize[1] = LittleLong(in->extents_size[1]);
			styles     = in->styles;
			lightofs   = LittleLong(in->lightofs);
		}
		else
		{
			hl2dface_t *in = (hl2dface_t*)(inbase + (size_t)surfnum*lumpsize);
			firstedge  = LittleLong(in->firstedge);
			numedges   = (unsigned short)LittleShort(in->numedges);
			planenum   = (unsigned short)LittleShort(in->planenum);
			side       = in->side;
			onnode     = in->onnode;
			ti         = (unsigned short)LittleShort(in->texinfo);
			extmin[0]  = in->extents_min[0];  extmin[1]  = in->extents_min[1];
			extsize[0] = in->extents_size[0]; extsize[1] = in->extents_size[1];
			styles     = in->styles;
			lightofs   = LittleLong(in->lightofs);
			numprims   = (unsigned short)LittleShort(in->numprims) & 0x7fff;	//top bit: shadows disabled
			firstprim  = (unsigned short)LittleShort(in->firstprim);
		}

		out->firstedge = firstedge;
		out->numedges = numedges;
		out->flags = 0;
		out->mesh = meshes+surfnum;
		out->mesh->numvertexes = out->numedges;
		out->mesh->numindexes = (out->mesh->numvertexes-2)*3;
		if (numprims)
			VBSP_FacePrims(prv, mod, mod_base, lumps, surfnum, numprims, firstprim, numedges);

		if (side)
			out->flags |= SURF_PLANEBACK;
		if (!onnode)
			out->flags |= SURF_OFFNODE;

		out->plane = mod->planes + planenum;

		if (ti < 0 || ti >= mod->numtexinfo)
		{
			Con_Printf (CON_ERROR "VBSP_LoadFaces: bad texinfo number\n");
			return false;
		}
		out->texinfo = mod->texinfo + ti;

		if (out->texinfo->flags & TI_SKY)
		{
			out->flags |= SURF_DRAWSKY|SURF_DRAWTILED;
		}
		if (out->texinfo->flags & TI_WARP)
		{
			out->flags |= SURF_DRAWTURB;	//FTESurf Patch 1250: DRAWTILED only when unlit, below
		}
		if ((out->texinfo->flags & TI_NODRAW) && hl2_hidetools->ival)
		{
			out->flags |= SURF_NODRAW;	//FTESurf: tool brushes -- see the note in the loader above
			nodrawn++;
		}

		out->lmshift = 0;
		out->texturemins[0] = extmin[0];
		out->texturemins[1] = extmin[1];
		out->extents[0] = extsize[0];
		out->extents[1] = extsize[1];

	// lighting info

		for (i=0 ; i<Q1Q2BSP_STYLESPERSURF ; i++)
		{
			st = styles[i];
			if (st == 255)
				st = INVALID_LIGHTSTYLE;
			else if (mod->lightmaps.maxstyle < st)
				mod->lightmaps.maxstyle = st;
			out->styles[i] = st;
		}
		for (; i<MAXCPULIGHTMAPS ; i++)
			out->styles[i] = INVALID_LIGHTSTYLE;
		for (i = 0; i<MAXRLIGHTMAPS ; i++)
			out->vlstyles[i] = INVALID_VLIGHTSTYLE;
		i = lightofs;
		if (i == -1 || !mod->lightdata)
			out->samples = NULL;
		else
			out->samples = mod->lightdata + i;

	// set the drawing flags

		if (out->texinfo->flags & TI_WARP)
		{
			out->flags |= SURF_DRAWTURB;
			//FTESurf Patch 1250: a warp face VRAD lit keeps its lightmap. DRAWTILED denied one to every
			//warp face (the Quake loaders' rule), so a LightmappedGeneric water sheet (surf_bikini_bottom's
			//windows, nature/water_dx70_beneath) sampled white x overbright and clipped to flat white.
			//Water/Refract programs have no lightmap stage; Mod_LightmapAllocSurf still refuses those.
			if (!out->samples)
				out->flags |= SURF_DRAWTILED;
		}
	}

#ifdef HAVE_CLIENT
	VBSP_RepackLighting(mod, mod_base, lumps, table);	//FTESurf Patch 281: after every surf->samples is set, before anything reads one
#endif

	/*
	FTESurf: how many faces the compiler marked invisible.

	Worth a line, because until now the answer was "all of them are drawn
	anyway" and there was no way to see that from inside the game.  On a surf
	map these are the ramp clip brushes and the playerclip shell around the
	route, and they are not a rounding error -- they were being lit, batched
	and rasterised every frame purely to be looked through.
	*/
	if (nodrawn)
		Con_DPrintf("VBSP: %i of %i faces hidden (tool brushes)\n", nodrawn, count);

	return true;
}

#ifdef HAVE_CLIENT
/*
FTESurf Patch 268 D1: how many luxel SETS does each lightstyle occupy in this map's
lighting lump, and tell the engine's style walk.

Source's VRAD writes a face flagged SURF_BUMPLIGHT as NUM_BUMP_VECTS+1 = 4 luxel sets per
style -- the flat map and three radiosity-normal-map basis maps (vrad/lightmap.cpp:3401-3411;
radial.cpp:700 loops k over styles and :739 lays a face out as [style][set][luxel]) -- and
nstyles*4 bytes of per-face average colour BEFORE the block, which lightofs already skips
(lightmap.cpp:3396-3399).  Surf_BuildLightMap (engine/client/r_surf.c) advanced one set per
style, so on a bumped face with two styles it summed basis map 0 in as "style 1" -- at
264/256, because nothing sets a style above 0 on a Source map (gl_rlight.c:187-189;
sv_main.qc:440 sets style 0 only) -- and the REAL second style's map was never read.  Which
way a face moves when that is fixed depends on the map: where the second style is a bright
switchable light (surf_affliction style 37) the face gets about 2x BRIGHTER, where it is a
dim one (bhop_orgrimmar style 32, bhop_floodwaters 32/35/36) the face darkens 30-50%.  Set 0
of style 0 sits exactly at lightofs, so single-style bumped faces were always right; this
is the style walk only.

THE STRIDE IS PROBED, NOT ASSUMED.  Over the 1310-map library (Patch 268 record): 1117 maps
store 1 set unbumped / 4 bumped; 150 (83 BSP v21, 67 Strata v25) store, after every style's
sets, one extra 4-byte-per-luxel record that is not RGBE data (exponent bytes -119..124 on
one face, all-zero or all-exponent-0 on others: bhop_floodwaters faces 1360, 550, 60); 9 v21
maps store 1 / 4 and then append nstyles*luxels bytes (all zero on every face read) AFTER
the last style -- a per-face trailer, which is why it is NOT a per-style extra here (surf_sup
faces 22/31/792/795: style 1 decodes cleanly at lightofs + luxels*4 and reads garbage one
luxel-count of bytes later); 26 are unlit; 8 fit nothing (7 Strata df_ maps whose faces
share lightofs, and one 2/5 map with a single odd face).  Each candidate predicts the whole
lump's size from nothing but the faces, so at most one can equal it; when none does, every
surface is left untagged and the walk is exactly what it was.  That fallback is printed,
never silent, and so is hl2_bumpstride 0, so the log always says which walk a screenshot
came from.

The verdict travels on each surface as SURF_LMSTRIDE (gl_model.h): extra bytes per luxel
per style beyond E5BGR9's own four, i.e. what sits BETWEEN one style's flat map and the
next's.  A face whose block would run past the lump is left untagged and counted; the loader
never bounds-checked style 0 either, but tagging widens the read and must not widen it off
the end.

Those same nine trailer maps are also the ones whose lightofs values sit off the 4-byte
grid, and VBSP_RepackLighting (Patch 281, run at the tail of VBSP_LoadFaces) has by now
rebuilt their lightdata as one luxel set per style, copying only set 0 of each style.  On
such a map the raw layout is gone, no candidate can match the new size, and the walk is
already right -- so the probe says so and returns before it could print UNPROVEN.
*/
static void VBSP_ProbeLightmapStride (model_t *mod)
{
	vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
	//candidate layouts: luxel sets per style unbumped / bumped, and trailer bytes per luxel
	//per style that sit AFTER the last style (size proof only -- never walked, never tagged)
	static const struct { int flat, bump, trailer; const char *name; } cand[3] =
		{ {1,4,0,"1/4"}, {2,5,0,"2/5"}, {1,4,1,"1/4+trailer"} };
	size_t predicted[3] = {0,0,0};
	unsigned lit = 0, bumped = 0, styled = 0, bumpedstyled = 0, tagged = 0, clipped = 0;
	int i, c, chosen = -1, nfit = 0;
	const char *why;

	if (!mod->lightdata || !mod->lightdatasize || !mod->surfaces || !mod->texinfo || !prv->texinfo)
		return;	//unlit map (26 in the library ship a 0-byte lighting lump) or no renderer: no samples, nothing walked, nothing to print

	if (prv->lightrepacked)
	{	//Patch 281 rebuilt lightdata dense: set 0 of every style, nothing between styles, so the one-set walk is exact and there is no raw layout left to prove.
		Con_Printf("VBSP: %s lightmap was repacked per face (Patch 281): one luxel set per lightstyle, no stride tag needed\n", mod->name);
		return;
	}

	for (i = 0; i < mod->numsurfaces; i++)
	{
		msurface_t *surf = mod->surfaces + i;
		int ns, smax, tmax;
		size_t lux, base;
		qboolean b;
		if (!surf->samples)
			continue;
		for (ns = 0; ns < MAXCPULIGHTMAPS && surf->styles[ns] != INVALID_LIGHTSTYLE; ns++)
			;
		smax = (surf->extents[0]>>surf->lmshift)+1;
		tmax = (surf->extents[1]>>surf->lmshift)+1;
		if (!ns || smax <= 0 || tmax <= 0)
			continue;	//gl_model.c:3960 denies these a lightmap anyway (surf_huecomundo has one)
		lux = (size_t)smax*tmax;
		base = (size_t)ns*lux*4;
		b = prv->texinfo[surf->texinfo - mod->texinfo].bumped;
		lit++;
		if (b)
			bumped++;
		if (ns > 1)
		{
			styled++;
			if (b)
				bumpedstyled++;
		}
		for (c = 0; c < 3; c++)
			predicted[c] += (size_t)ns*4 + base*(b?cand[c].bump:cand[c].flat) + (size_t)ns*lux*cand[c].trailer;
	}
	if (!lit)
		return;
	for (c = 0; c < 3; c++)
	{
		if (predicted[c] == (size_t)mod->lightdatasize)
		{
			chosen = c;
			nfit++;
		}
	}

	if (nfit != 1)
	{
		Con_Printf(CON_WARNING "VBSP: %s lightmap stride UNPROVEN -- lighting lump %u bytes; 1/4 predicts %u, 2/5 %u, 1/4+trailer %u (%u lit faces, %u bumped, %u lightstyled, %u bumped+lightstyled): style walk left at one luxel set\n",
			mod->name, (unsigned)mod->lightdatasize, (unsigned)predicted[0], (unsigned)predicted[1], (unsigned)predicted[2],
			lit, bumped, styled, bumpedstyled);
		return;
	}

	if (!hl2_bumpstride->ival)
		why = "hl2_bumpstride 0: style walk left at one luxel set";
	else
	{
		for (i = 0; i < mod->numsurfaces; i++)
		{
			msurface_t *surf = mod->surfaces + i;
			int ns, smax, tmax, extra;
			size_t lux, ofs;
			qboolean b;
			if (!surf->samples)
				continue;
			for (ns = 0; ns < MAXCPULIGHTMAPS && surf->styles[ns] != INVALID_LIGHTSTYLE; ns++)
				;
			smax = (surf->extents[0]>>surf->lmshift)+1;
			tmax = (surf->extents[1]>>surf->lmshift)+1;
			if (!ns || smax <= 0 || tmax <= 0)
				continue;
			lux = (size_t)smax*tmax;
			b = prv->texinfo[surf->texinfo - mod->texinfo].bumped;
			extra = 4*((b?cand[chosen].bump:cand[chosen].flat) - 1);	//bytes between styles only; max 16, fits the 5-bit field.  The trailer is AFTER the last style and is never walked.
			if (!extra)
				continue;	//one set per style: today's walk is already right for this face
			ofs = surf->samples - mod->lightdata;
			if (ofs + (size_t)ns*lux*(4+extra) > (size_t)mod->lightdatasize)
			{
				clipped++;
				continue;
			}
			surf->flags |= extra << SURF_LMSTRIDE_SHIFT;
			tagged++;
		}
		why = tagged ? "style walk advances past the extra sets (hl2_bumpstride 1)" : "no face needs more than one set";
	}
	Con_Printf("VBSP: %s lightmap stride %s: %i luxel set(s) per lightstyle flat, %i bumped%s; %u lit faces, %u bumped, %u lightstyled (%u of those bumped); %u tagged, %u left untagged (block past lump) -- %s\n",
		mod->name, cand[chosen].name, cand[chosen].flat, cand[chosen].bump, cand[chosen].trailer?" plus a per-face trailer of one byte per luxel per style after the last style":"",
		lit, bumped, styled, bumpedstyled, tagged, clipped, why);
}
#endif
#ifdef HAVE_CLIENT
/*
FTESurf Patch 1264: Source's radiosity normal mapping (lightmappedgeneric_ps2_3_x.h:433-466).  A
bumped face lights with its three basis maps, never its flat one: with a flat normal that is their
mean, so the flat set (Patch 268 D1's set 0 of each style) becomes the mean, colour and all -- VRAD's
sum(basis)/flat runs 1.8-3.8 (median 2.2-2.6 on bhop_ceaseless, surf_4am, surf_fantasy, surf_sedona),
so the flat set is 0.6-1.3x what Source shows there.  The deluxemap gets one tangent-space direction a
luxel, sum(lum_i * bumpBasis[i]): the basis is orthonormal, so vmt/lightmapped.glsl gets each map's
share back as dot(dir, bumpBasis[i]) and weights it by the normal map (or the ssbump).  Per-direction
colour is lost; the mean colour is kept.  Every other luxel is the zero vector, which the shader reads
as "no basis data" and leaves alone (an ssbump material on an unbumped face, an unlit luxel).
Read from the raw lump in linear RGBE and converted by VBSP_ConvertLuxel, as the flat set was.
Nothing is built with r_deluxemapping 0 or no bumped face (the deluxe pages double the lightmaps),
and a face off the 4-byte grid (the nine trailer maps under hl2_lightmap_repack 0) is left as it was.
The 2/5 layout's sets are [flat][b0][b1][b2][extra]: over 40 such maps the non-RGBE record sat in the
last set on 5180 single-style bumped faces and elsewhere on under 20.
*/
static const float vbsp_bumpbasis[3][3] = {	//common_fxc.h:36
	{ 0.81649661064147949f, 0.0f, 0.57735025882720947f },
	{ -0.40824833512306213f, 0.70710676908493042f, 0.57735025882720947f },
	{ -0.40824821591377258f, -0.7071068286895752f, 0.57735025882720947f }};

static void VBSP_ParallelFor(void (QDECL *func)(void *ctx, int worker, int idx), void *ctx, int count, qboolean serial);
#define LUXFACE_COUNT 32	//faces a job
typedef struct
{	//FTESurf Patch 2737: a pass over the lit faces, LUXFACE_COUNT to a job
	model_t *mod;
	const vbsp_luxeltable_t *table;
	qbyte *dx;
	size_t *faces, numfaces;
	size_t end;			//of the light data so far
	qboolean shared;	//two faces may share luxels: one thread, in order
} vbsp_luxfaces_t;
static qboolean VBSP_LuxFaceAdd(vbsp_luxfaces_t *p, size_t si, size_t ofs, size_t bytes)
{
	if (!p->faces && !(p->faces = malloc(p->mod->numsurfaces * sizeof(*p->faces))))
		return false;
	p->faces[p->numfaces++] = si;
	if (ofs < p->end)
		p->shared = true;
	p->end = max(p->end, ofs + bytes);
	return true;
}
static void VBSP_LuxFacesRun(vbsp_luxfaces_t *p, void (QDECL *func)(void *ctx, int worker, int idx))
{
	VBSP_ParallelFor(func, p, (p->numfaces + LUXFACE_COUNT-1)/LUXFACE_COUNT, p->shared);
	free(p->faces);
}
static void VBSP_EncodeRGBE(const float *c, qbyte *p)
{
	float m = max(c[0], max(c[1], c[2]));
	int e, k;
	if (!(m > 0))
	{
		p[0] = p[1] = p[2] = 0;
		p[3] = 0;
		return;
	}
	frexp(m / 255.0f, &e);	//m/255 = f*2^e, f in [0.5,1): every channel/2^e fits a byte
	e = bound(-128, e, 127);
	for (k = 0; k < 3; k++)
		p[k] = (qbyte)bound(0, (int)(ldexp(c[k], -e) + 0.5f), 255);
	p[3] = (qbyte)(signed char)e;
}

/*FTESurf Patch 1781: Strata's lighting lump (the 2/5 layout) ends every style with one more luxel set whose red byte is
  VRAD's baked direct sun, its shadowing included, in units of the sun's own intensity: the lightmap is
  indirect + sun * R/255 (bhop_canals: 0 in shade, 32 in a penumbra, 115 on a sunlit floor, linear across the edge;
  full sun about 0.984 * N.L^1.4).  Kept as the SUNVIS page (1 byte a luxel at style 0, r_surf.c builds its texture)
  for lightmapped.glsl/transition.glsl to swap for the sun under the cascades.  Every lit face must carry the set.*/
static void VBSP_BuildSunPage(model_t *mod)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	size_t		si, i, nlux, faces = 0, sunlit = 0;
	qbyte		*sv;

	mod->sunvisdata = NULL;
	if (!hl2_sunpage || !hl2_sunpage->ival || prv->bspversion < 25 || !mod->lightdata || !prv->lightraw ||
		prv->lightrepacked || mod->lightmaps.fmt != LM_E5BGR9 || (mod->lightdatasize & 3))
		return;
	for (si = 0; si < mod->numsurfaces; si++)
	{
		msurface_t *surf = mod->surfaces + si;
		int extra = (surf->flags & SURF_LMSTRIDE_MASK) >> SURF_LMSTRIDE_SHIFT;
		if (surf->samples && extra != (prv->texinfo[surf->texinfo - mod->texinfo].bumped ? 16 : 4))
		{
			Con_DPrintf("VBSP: %s: no Strata sun page (a lit face has %i extra bytes a luxel)\n", mod->name, extra);
			return;
		}
	}
	nlux = mod->lightdatasize / 4;
	sv = plugfuncs->GMalloc(&mod->memgroup, nlux);
	memset(sv, 0, nlux);
	for (si = 0; si < mod->numsurfaces; si++)
	{
		msurface_t *surf = mod->surfaces + si;
		size_t extra = (surf->flags & SURF_LMSTRIDE_MASK) >> SURF_LMSTRIDE_SHIFT;
		size_t ofs, lux;
		const qbyte *src;
		if (!surf->samples)
			continue;
		lux = (size_t)((surf->extents[0]>>surf->lmshift)+1) * ((surf->extents[1]>>surf->lmshift)+1);
		ofs = surf->samples - mod->lightdata;	//== the file's lightofs (VBSP_LoadLighting keeps offsets)
		if ((ofs & 3) || ofs + extra*lux + 4*lux > prv->lightrawsize || ofs/4 + lux > nlux)
			continue;
		src = prv->lightraw + ofs + extra*lux;	//style 0's last set
		for (i = 0; i < lux; i++)
		{
			sv[ofs/4 + i] = src[4*i];
			sunlit += src[4*i] != 0;
		}
		faces++;
	}
	mod->sunvisdata = sv;
	Con_DPrintf("VBSP: %s: Strata sun page on %u faces, %u luxels sunlit\n", mod->name, (unsigned)faces, (unsigned)sunlit);
}

/*FTESurf Patch 1781: once the sun is known (VBSP_LoadWorldLights), style 0 becomes the INDIRECT light -- VRAD's own
  split, per luxel in linear light -- and the page what was taken out (sun * page/255 IS the sun), so the shaders add
  the sun back: the bake, or under the cascades the live sun.  Done here rather than in the shader because the lightmap
  filters in sRGB and the page linearly: a subtraction after filtering overshot across a baked edge (a teal ring round
  every sun patch).  A bumped face's style 0 is its basis maps' mean (VBSP_BuildRNM): its sun share is scaled by
  mean/flat, and the page carries what was removed, so with no cascades the shaders rebuild the bake exactly.*/
static void QDECL VBSP_SunPageJob(void *ctx, int worker, int idx)
{
	const vbsp_luxfaces_t *p = ctx;
	const model_t *mod = p->mod;
	const vbspinfo_t *prv = (const vbspinfo_t*)mod->meshinfo;
	size_t n = (size_t)idx*LUXFACE_COUNT, end = min(n+LUXFACE_COUNT, p->numfaces), i;
	for (; n < end; n++)
	{
		const msurface_t *surf = mod->surfaces + p->faces[n];
		size_t lux = (size_t)((surf->extents[0]>>surf->lmshift)+1) * ((surf->extents[1]>>surf->lmshift)+1);
		size_t ofs = surf->samples - mod->lightdata;
		unsigned int *lm = (unsigned int*)(mod->lightdata + ofs);
		qbyte *sv = mod->sunvisdata + ofs/4;
		const qbyte *raw = prv->lightraw + ofs;
		for (i = 0; i < lux; i++)
		{
			float cur[3], d[3], k = 1, q = 1, lflat, lcur, rs;
			qbyte rgbe[4];
			unsigned int h = lm[i];
			int c;
			if (!sv[i])
				continue;
			rs = ldexp(1.0f, (int)(h>>27) - 15 - 9);
			for (c = 0; c < 3; c++)
				cur[c] = M_SRGBToLinear(((h >> (9*c)) & 0x1ff) * rs, 1.0);
			rs = ldexp(1.0f, (signed char)raw[4*i+3]) / 255.0f;
			lflat = (0.2126f*raw[4*i+0] + 0.7152f*raw[4*i+1] + 0.0722f*raw[4*i+2]) * rs;
			lcur = 0.2126f*cur[0] + 0.7152f*cur[1] + 0.0722f*cur[2];
			if (lflat > 0 && lcur > 0)
				q = lcur / lflat;	//1 on a flat face (style 0 is the file's set); mean/flat on a basis-lit one
			if (sv[i] * q > 255)
				k = 255 / (sv[i] * q);	//what comes out must fit back in the page's byte
			for (c = 0; c < 3; c++)
			{
				d[c] = prv->sun_intensity[c] * sv[i] * (1.0f/255) * q;
				if (d[c] * k > cur[c])
					k = cur[c] / d[c];	//never more than the luxel holds, in the sun's own hue
			}
			for (c = 0; c < 3; c++)
				cur[c] = (cur[c] - d[c]*k) * 255.0f;
			VBSP_EncodeRGBE(cur, rgbe);
			lm[i] = VBSP_ConvertLuxel(rgbe, p->table);
			sv[i] = (qbyte)bound(0, (int)(sv[i] * q * k + 0.5f), 255);	//exactly what came out
		}
	}
}
static void VBSP_SunPageToIndirect(model_t *mod, const vbsp_luxeltable_t *table)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	vbsp_luxfaces_t p;
	size_t		si, faces;
	if (!mod->sunvisdata)
		return;
	if (!prv->sun_have || prv->sun_intensity[0] + prv->sun_intensity[1] + prv->sun_intensity[2] <= 0)
	{
		mod->sunvisdata = NULL;	//no sun to put back: the bake as it is
		return;
	}
	memset(&p, 0, sizeof(p));
	p.mod = mod;
	p.table = table;
	for (si = 0; si < mod->numsurfaces; si++)
	{
		msurface_t *surf = mod->surfaces + si;
		size_t ofs, lux;
		if (!surf->samples)
			continue;
		lux = (size_t)((surf->extents[0]>>surf->lmshift)+1) * ((surf->extents[1]>>surf->lmshift)+1);
		ofs = surf->samples - mod->lightdata;
		if ((ofs & 3) || ofs + 4*lux > prv->lightrawsize || ofs + 4*lux > (size_t)mod->lightdatasize)
			continue;
		if (!VBSP_LuxFaceAdd(&p, si, ofs, 4*lux))
		{
			mod->sunvisdata = NULL;
			return;
		}
	}
	faces = p.numfaces;
	VBSP_LuxFacesRun(&p, VBSP_SunPageJob);
	Con_DPrintf("VBSP: %s: style 0 is the indirect light on %u faces (Strata sun page)\n", mod->name, (unsigned)faces);
}

/*P2883: a luxel's three basis maps as Source keeps them without HDR (LinearToBumpedLightmap): half the light's 1/2.2 power
  in a byte, scaled a channel at a time so that they average to the FLAT map's byte, then read back through the sRGB curve.
  On surf_anubis the flat map is about a fifth over the basis maps' mean, and that is the light Momentum shows.*/
static void VBSP_LDRBasis(const qbyte *flat, float col[3][3])
{
	float sc = ldexp(1.0f, (signed char)flat[3]) / 255.0f, sum, k;
	int b, c;
	for (c = 0; c < 3; c++)
	{
		sum = col[0][c] + col[1][c] + col[2][c];
		k = sum > 0 ? 3 * 0.5f * powf(flat[c] * sc, 1/2.2f) / sum : 0;
		for (b = 0; b < 3; b++)
			col[b][c] = M_SRGBToLinear(min(1, k * col[b][c]), 1.0);
	}
}
static void QDECL VBSP_RNMJob(void *ctx, int worker, int idx)
{
	const vbsp_luxfaces_t *p = ctx;
	const model_t *mod = p->mod;
	const vbspinfo_t *prv = (const vbspinfo_t*)mod->meshinfo;
	size_t n = (size_t)idx*LUXFACE_COUNT, end = min(n+LUXFACE_COUNT, p->numfaces), i;
	int k, b, c;
	for (; n < end; n++)
	{
		const msurface_t *surf = mod->surfaces + p->faces[n];
		int extra = (surf->flags & SURF_LMSTRIDE_MASK) >> SURF_LMSTRIDE_SHIFT;
		size_t lux = (size_t)((surf->extents[0]>>surf->lmshift)+1) * ((surf->extents[1]>>surf->lmshift)+1);
		size_t ofs = surf->samples - mod->lightdata;	//== the file's lightofs (VBSP_LoadLighting keeps offsets)
		int ns;
		for (ns = 0; ns < MAXCPULIGHTMAPS && surf->styles[ns] != INVALID_LIGHTSTYLE; ns++)
			;
		for (k = 0; k < ns; k++)
		{
			size_t blk = ofs + (size_t)k*lux*(4+extra);	//bytes: style k, set 0
			qbyte *q = p->dx + (ofs/4 + (size_t)k*lux)*3;	//the deluxe walk's style k (r_surf.c Surf_BuildDeluxMap)
			if (blk + 4*lux*4 > prv->lightrawsize)
				break;
			for (i = 0; i < lux; i++, q += 3)
			{
				float col[3][3], mean[3], d[3] = {0, 0, 0}, l, len;
				qbyte rgbe[4];
				for (b = 0; b < 3; b++)
				{
					const qbyte *r = prv->lightraw + blk + (size_t)(b+1)*lux*4 + 4*i;
					float sc = ldexp(1.0f, (signed char)r[3]);
					col[b][0] = r[0]*sc;
					col[b][1] = r[1]*sc;
					col[b][2] = r[2]*sc;
				}
				if (vmt_ldrlight)
					VBSP_LDRBasis(prv->lightraw + blk + 4*i, col);
				for (b = 0; b < 3; b++)
				{
					l = 0.2126f*col[b][0] + 0.7152f*col[b][1] + 0.0722f*col[b][2];
					for (c = 0; c < 3; c++)
						d[c] += l * vbsp_bumpbasis[b][c];
				}
				for (c = 0; c < 3; c++)
				{
					mean[c] = (col[0][c] + col[1][c] + col[2][c]) * (1.0f/3);
					if (vmt_ldrlight)	//back to the light whose #LDRLIGHT curve is this mean
						mean[c] = 255 * powf(2 * M_LinearToSRGB(mean[c], 1.0), 2.2f);
				}
				VBSP_EncodeRGBE(mean, rgbe);
				((unsigned int*)(mod->lightdata + blk))[i] = VBSP_ConvertLuxel(rgbe, p->table);
				len = sqrt(d[0]*d[0] + d[1]*d[1] + d[2]*d[2]);
				if (len > 0)
					for (c = 0; c < 3; c++)
						q[c] = (qbyte)bound(0, (int)(127.5f + 127.0f * d[c] / len), 254);
			}
		}
	}
}
static void VBSP_BuildRNM(model_t *mod, const vbsp_luxeltable_t *table)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	size_t		words, si, faces;
	vbsp_luxfaces_t p;

	if (!hl2_rnm || !hl2_rnm->ival || !cvarfuncs->GetFloat("r_deluxemapping") || !mod->lightdata ||
		!prv->lightraw || prv->lightrepacked || mod->lightmaps.fmt != LM_E5BGR9 || (mod->lightdatasize & 3))
		return;
	words = mod->lightdatasize / 4;
	memset(&p, 0, sizeof(p));
	p.mod = mod;
	p.table = table;
	for (si = 0; si < mod->numsurfaces; si++)
	{
		msurface_t *surf = mod->surfaces + si;
		int extra = (surf->flags & SURF_LMSTRIDE_MASK) >> SURF_LMSTRIDE_SHIFT;
		int smax, tmax, ns;
		size_t ofs;

		if (!surf->samples || extra < 12 || !prv->texinfo[surf->texinfo - mod->texinfo].bumped)
			continue;
		smax = (surf->extents[0]>>surf->lmshift)+1;
		tmax = (surf->extents[1]>>surf->lmshift)+1;
		ofs = surf->samples - mod->lightdata;
		if (smax <= 0 || tmax <= 0 || (ofs & 3))
			continue;
		for (ns = 0; ns < MAXCPULIGHTMAPS && surf->styles[ns] != INVALID_LIGHTSTYLE; ns++)
			;
		if (!VBSP_LuxFaceAdd(&p, si, ofs, (size_t)ns*smax*tmax*(4+extra)))
			return;
	}
	if (!p.numfaces)
		return;
	p.dx = plugfuncs->GMalloc(&mod->memgroup, words * 3);
	memset(p.dx, 127, words * 3);	//the zero vector: no basis data
	faces = p.numfaces;
	VBSP_LuxFacesRun(&p, VBSP_RNMJob);
	mod->deluxdata = p.dx;
	Con_DPrintf("VBSP: %s: %u bumped faces lit by their basis maps (hl2_rnm 1)\n", mod->name, (unsigned)faces);
}
#endif
#ifdef HAVE_CLIENT
//FTESurf Patch 780: a texinfo coordinate (dot(p, axis) + offset) as world units along the
//axis, in checker tiles.  The offset is dropped so the squares sit on the world grid.
static float VBSP_MissingTC(float raw, const float *vecs, float tile)
{
	float len = VectorLength(vecs);
	return len ? (raw - vecs[3]) / (len * tile) : 0;
}

//FTESurf Patch 1824: texinfo coordinates (s, t) back to the point of the face's plane they name, as world units along VRAD's
//bump basis there (s projected into the plane; at right angles to it on t's side, VRAD's handedness rule), in tiles: no stretch
//at any slope, the normal map in the deluxemap's frame, the offset dropped so tiles sit on the world grid. A displacement's
//(s, t) are its base face's, so it stretches as its own texture would in Source.
static void VBSP_PatternTC(msurface_t *surf, float s, float t, float tile, vec2_t out)
{
	const float *n = surf->plane->normal, *sv = surf->texinfo->vecs[0], *tv = surf->texinfo->vecs[1];
	float sx, ty, a;
	vec3_t x, y;
	VectorMA(sv, -DotProduct(sv, n), n, x);
	sx = sqrt(DotProduct(x, x));	//not VectorNormalize: this file's returns 1/length
	if (sx > 1e-6)
		VectorScale(x, 1/sx, x);
	CrossProduct(n, x, y);
	if (DotProduct(y, tv) < 0)
		VectorNegate(y, y);
	ty = DotProduct(y, tv);
	if (!(sx > 1e-6 && ty > 1e-6))
	{	//a texinfo axis along the normal, or s along t: nothing to measure with
		out[0] = out[1] = 0;
		return;
	}
	a = (s - sv[3] - surf->plane->dist*DotProduct(n, sv)) / sx;
	out[0] = a / tile;
	out[1] = (t - tv[3] - surf->plane->dist*DotProduct(n, tv) - a*DotProduct(x, tv)) / (ty * tile);
}

//FTESurf Patch 1023: a face vertex's normal is VRAD's (Mod_LoadVertNormalIndices: one index per
//vertex, faces in lump order), so smoothing groups smooth envmap, specular and the bumped
//lightmap basis across faceted brushes as Source draws them (bhop_ceaseless's tube was flat facets).
//Unit length and in front of the face, else the plane's: VRAD writes zero for faces it skips.
//Water and portal surfaces keep the plane's: GLR_PortalPlane takes their reflection and clip
//plane from the first vertex normal, and VRAD smooths a shore corner into it.
static const float *VBSP_VertNormal(vbspinfo_t *prv, model_t *mod, msurface_t *surf, int v)
{
	const float *n;
	float l;
	shader_t *sh;

	if (!prv->surfvn || (surf->flags & SURF_DRAWTURB))
		return surf->plane->normal;
	sh = surf->texinfo->texture ? surf->texinfo->texture->shader : NULL;
	if (sh && (sh->flags & (SHADER_HASREFRACT|SHADER_HASREFLECT|SHADER_HASPORTAL)))
		return surf->plane->normal;
	n = prv->vertnormals[prv->vertnormalidx[prv->surfvn[surf - mod->surfaces] + v]];
	l = DotProduct(n, n);
	if (!(l >= 0.9 && l <= 1.1 && DotProduct(n, surf->plane->normal) > 0))	//NaN fails it too
		return surf->plane->normal;
	return n;
}

static void VBSP_BuildSurfMesh(model_t *mod, msurface_t *surf, builddata_t *bd)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;

	unsigned int vertidx;
	int i, lindex, edgevert;
	mesh_t *mesh = surf->mesh;
	float *vec;
	float s, t, miss;
	int sty;
	struct vbsptexinfo_s *vtexinfo = &prv->texinfo[surf->texinfo-mod->texinfo];

	//displacement surfaces...
	dispinfo_t *d = prv->surfdisp[surf-mod->surfaces];
	if (d)
	{
		struct dispvert_s *dv = d->verts;

		mesh->istrifan = false;

		memcpy(mesh->indexes, d->idx, sizeof(index_t)*d->numindexes);

		//output the renderable verticies
		for (i=0 ; i<mesh->numvertexes ; i++, dv++)
		{
			//xyz
			VectorCopy (d->xyz[i], mesh->xyz_array[i]);

			//st
			if (vtexinfo->misspattern > 0)
				VBSP_PatternTC(surf, dv->st[0], dv->st[1], vtexinfo->misspattern, mesh->st_array[i]);
			else if (vtexinfo->missingtile > 0)
			{
				mesh->st_array[i][0] = VBSP_MissingTC(dv->st[0], surf->texinfo->vecs[0], vtexinfo->missingtile);
				mesh->st_array[i][1] = VBSP_MissingTC(dv->st[1], surf->texinfo->vecs[1], vtexinfo->missingtile);
			}
			else
			{
				mesh->st_array[i][0] = dv->st[0];
				mesh->st_array[i][1] = dv->st[1];
				if (surf->texinfo->texture->vwidth)
					mesh->st_array[i][0] /= surf->texinfo->texture->vwidth;
				if (surf->texinfo->texture->vheight)
					mesh->st_array[i][1] /= surf->texinfo->texture->vheight;
			}

			//lmst
			s = (float)(i%(d->width+1))/d->width;
			t = (float)(i/(d->width+1))/d->height;
			for (sty = 0; sty < 1; sty++)
			{
				mesh->lmst_array[sty][i][0] = (s*surf->extents[0] + surf->light_s[sty] + 0.5) / (mod->lightmaps.width);
				mesh->lmst_array[sty][i][1] = (t*surf->extents[1] + surf->light_t[sty] + 0.5) / (mod->lightmaps.height);
			}

			//normals
			VectorCopy(surf->plane->normal, mesh->normals_array[i]);
			VectorCopy(surf->texinfo->vecs[0], mesh->snormals_array[i]);
			VectorNegate(surf->texinfo->vecs[1], mesh->tnormals_array[i]);

			//rgba
			for (sty = 0; sty < 1; sty++)
			{
				mesh->colors4f_array[sty][i][0] = 1;
				mesh->colors4f_array[sty][i][1] = 1;
				mesh->colors4f_array[sty][i][2] = 1;
				mesh->colors4f_array[sty][i][3] = ((int)dv->alpha&255)/255.0;
			}
		}
		/*FTESurf Patch 1781: the displaced surface's own normal (central differences over the grid, on the face's side)
		  and texture directions projected onto it and normalised, as a brush face's are below: the plane normal and the
		  raw texinfo vectors (their length is texels per unit) put the live sun's N.L off by the texture scale.*/
		if (hl2_dispnormals && hl2_dispnormals->ival && d->width > 0 && d->height > 0 &&
			mesh->numvertexes == (d->width+1)*(d->height+1))
		{
			int w = d->width + 1, x, y, vote = 0, pass;
			float flip;
			//one orientation for the whole displacement, the grid's winding by majority against the face's (outward) plane:
			//a vertex on a real fold or overhang faces away from it and must stay so
			for (pass = 0; pass < 2; pass++)
			for (i = 0; i < mesh->numvertexes; i++)
			{
				vec3_t du, dvv, n;
				x = i % w;
				y = i / w;
				VectorSubtract(mesh->xyz_array[y*w + min(x+1, w-1)], mesh->xyz_array[y*w + max(x-1, 0)], du);
				VectorSubtract(mesh->xyz_array[min(y+1, d->height)*w + x], mesh->xyz_array[max(y-1, 0)*w + x], dvv);
				CrossProduct(du, dvv, n);
				if (pass == 0)
				{
					vote += (DotProduct(n, surf->plane->normal) >= 0) ? 1 : -1;
					continue;
				}
				flip = (vote >= 0) ? 1 : -1;
				if (VectorNormalize(n) <= 0)
					VectorCopy(surf->plane->normal, n);
				else
					VectorScale(n, flip, n);
				VectorCopy(n, mesh->normals_array[i]);
				miss = -DotProduct(n, mesh->snormals_array[i]);
				VectorMA(mesh->snormals_array[i], miss, n, mesh->snormals_array[i]);
				miss = -DotProduct(n, mesh->tnormals_array[i]);
				VectorMA(mesh->tnormals_array[i], miss, n, mesh->tnormals_array[i]);
				VectorNormalize(mesh->snormals_array[i]);
				VectorNormalize(mesh->tnormals_array[i]);
			}
		}
		return;
	}

	//regular surfaces...
	mesh->istrifan = true;	//still one convex polygon for decals/shadows; only the triangulation may be vbsp's

	//output the mesh's indicies
	{
		vbspinfo_t *fprv = (vbspinfo_t*)mod->meshinfo;
		int sn = surf - mod->surfaces;
		if (fprv && fprv->surfprimidx && sn >= 0 && sn < fprv->numsurfprims && fprv->surfprimidx[sn])
		{	//Patch 1559: VBSP_FacePrims
			for (i=0 ; i<mesh->numindexes ; i++)
				mesh->indexes[i] = fprv->surfprimidx[sn][i];
		}
		else for (i=0 ; i<mesh->numvertexes-2 ; i++)
		{
			mesh->indexes[i*3] = 0;
			mesh->indexes[i*3+1] = i+1;
			mesh->indexes[i*3+2] = i+2;
		}
	}
	//output the renderable verticies
	for (i=0 ; i<mesh->numvertexes ; i++)
	{
		lindex = mod->surfedges[surf->firstedge + i];
		edgevert = lindex <= 0;
		if (edgevert)
			lindex = -lindex;
		if (lindex < 0 || lindex >= mod->numedges)
			vertidx = 0;
		else
			vertidx = mod->edges[lindex].v[edgevert];
		vec = mod->vertexes[vertidx].position;

		s = DotProduct (vec, surf->texinfo->vecs[0]) + surf->texinfo->vecs[0][3];
		t = DotProduct (vec, surf->texinfo->vecs[1]) + surf->texinfo->vecs[1][3];

		VectorCopy (vec, mesh->xyz_array[i]);

		if (vtexinfo->misspattern > 0)
			VBSP_PatternTC(surf, s, t, vtexinfo->misspattern, mesh->st_array[i]);
		else if (vtexinfo->missingtile > 0)
		{
			mesh->st_array[i][0] = VBSP_MissingTC(s, surf->texinfo->vecs[0], vtexinfo->missingtile);
			mesh->st_array[i][1] = VBSP_MissingTC(t, surf->texinfo->vecs[1], vtexinfo->missingtile);
		}
		else
		{
			mesh->st_array[i][0] = s;
			mesh->st_array[i][1] = t;
			if (surf->texinfo->texture->vwidth)
				mesh->st_array[i][0] /= surf->texinfo->texture->vwidth;
			if (surf->texinfo->texture->vheight)
				mesh->st_array[i][1] /= surf->texinfo->texture->vheight;
		}

		s = DotProduct (vec, vtexinfo->lmvecs[0]) + vtexinfo->lmvecs[0][3];
		t = DotProduct (vec, vtexinfo->lmvecs[1]) + vtexinfo->lmvecs[1][3];
		for (sty = 0; sty < 1; sty++)
		{
			mesh->lmst_array[sty][i][0] = (s - surf->texturemins[0] + (surf->light_s[sty]<<surf->lmshift) + (1<<surf->lmshift)*0.5) / (mod->lightmaps.width<<surf->lmshift);
			mesh->lmst_array[sty][i][1] = (t - surf->texturemins[1] + (surf->light_t[sty]<<surf->lmshift) + (1<<surf->lmshift)*0.5) / (mod->lightmaps.height<<surf->lmshift);
		}

		//figure out the texture directions, for bumpmapping and stuff
		//A Source face's plane is its own (side only names the node's), so no SURF_PLANEBACK negate.
		VectorCopy(VBSP_VertNormal(prv, mod, surf, i), mesh->normals_array[i]);
		VectorCopy(surf->texinfo->vecs[0], mesh->snormals_array[i]);
		VectorNegate(surf->texinfo->vecs[1], mesh->tnormals_array[i]);
		//the s+t vectors are axis-aligned, so fiddle them so they're normal aligned instead
		miss = -DotProduct(mesh->normals_array[i], mesh->snormals_array[i]);
		VectorMA(mesh->snormals_array[i], miss, mesh->normals_array[i], mesh->snormals_array[i]);
		miss = -DotProduct(mesh->normals_array[i], mesh->tnormals_array[i]);
		VectorMA(mesh->tnormals_array[i], miss, mesh->normals_array[i], mesh->tnormals_array[i]);
		VectorNormalize(mesh->snormals_array[i]);
		VectorNormalize(mesh->tnormals_array[i]);

		//q1bsp has no colour information (fixme: sample from the lightmap?)
		for (sty = 0; sty < 1; sty++)
		{
			mesh->colors4f_array[sty][i][0] = 1;
			mesh->colors4f_array[sty][i][1] = 1;
			mesh->colors4f_array[sty][i][2] = 1;
			mesh->colors4f_array[sty][i][3] = 1;
		}
	}
}


static void VBSP_LoadLighting (model_t *mod, qbyte *mod_base, vlump_t *ldr, vlump_t *hdr)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	qbyte *src;
	if (hdr->filelen && !(hl2_favour_ldr->ival && ldr->filelen))
	{
		mod->lightdatasize = hdr->filelen;
		src = (mod_base + hdr->fileofs);
	}
	else if (ldr->filelen)
	{
		mod->lightdatasize = ldr->filelen;
		src = (mod_base + ldr->fileofs);
	}
	else
		return;

	mod->lightmaps.fmt = LM_E5BGR9;
	mod->lightdata = plugfuncs->GMalloc(&mod->memgroup, mod->lightdatasize);

	//FTESurf Patch 281: keep the raw lump.  This whole-lump pass assumes every
	//face's lightofs is a multiple of 4; VBSP_RepackLighting (called at the end
	//of VBSP_LoadFaces, once the faces say where they really start) redoes the
	//faces of the nine maps for which that is false, from these bytes.
	prv->lightraw = src;	//FTESurf Patch 2737: may still be decoding; VBSP_ConvertLighting is the first to read it
	prv->lightrawsize = mod->lightdatasize;
}

/*FTESurf Patch 2737: the passes over every luxel on all cores (surf_affliction: 1.4 s of its load on one). Each luxel, and
  each face where no two faces share luxels, depends on nothing another job writes, so the result is the same to the bit.*/
#define LUXJOB_COUNT 65536
typedef struct
{
	const qbyte *src;
	unsigned int *out;
	const vbsp_luxeltable_t *table;
	size_t count;
} vbsp_luxjob_t;
static void QDECL VBSP_LuxelJob(void *ctx, int worker, int idx)
{
	const vbsp_luxjob_t *job = ctx;
	size_t i = (size_t)idx*LUXJOB_COUNT, end = min(i+LUXJOB_COUNT, job->count);
	for (; i < end; i++)
		job->out[i] = VBSP_ConvertLuxel(job->src + 4*i, job->table);
}
static void VBSP_ParallelFor(void (QDECL *func)(void *ctx, int worker, int idx), void *ctx, int count, qboolean serial)
{
	int i;
	if (parallelfuncs && !serial)
		parallelfuncs->For(func, ctx, count);
	else for (i = 0; i < count; i++)
		func(ctx, 0, i);
}
static vbsp_luxeltable_t *VBSP_ConvertLighting (model_t *mod)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	vbsp_luxeltable_t *table;
	vbsp_luxjob_t job;
	if (!mod->lightdata || !prv->lightraw)
		return NULL;
	// RGBExp32 has just 256 exponents and 256 channel values. Reuse the
	// exact transfer function results rather than calling pow per channel.
	job.src = prv->lightraw;
	job.out = (unsigned int*)mod->lightdata;
	job.count = prv->lightrawsize/4;
	job.table = table = VBSP_LuxelTable(job.count);
	VBSP_ParallelFor(VBSP_LuxelJob, &job, (job.count+LUXJOB_COUNT-1)/LUXJOB_COUNT, false);
	return table;
}
#endif

typedef struct
{
	unsigned short planenum;
	short texinfo;
	unsigned short dispinfo;
	short bevel;
} hl2dbrushside_t;
typedef struct
{	//Strata v25 (LUMP_BRUSHSIDES_VERSION 1): 32-bit planenum/texinfo + a `thin` byte
	unsigned int	planenum;
	int				texinfo;
	int				dispinfo;
	unsigned char	bevel;
	unsigned char	thin;
} strata_dbrushside_t;
static qboolean VBSP_LoadBrushSides (model_t *mod, qbyte *mod_base, vlump_t *l)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	unsigned int			i, j;
	q2cbrushside_t	*out;
	int			count;
	unsigned int			num;
	//Strata v25 widened planenum (16->32) and texinfo (16->32) and added a `thin` byte.
	qboolean wide = (l->version >= 1);
	size_t elemsz = wide ? sizeof(strata_dbrushside_t) : sizeof(hl2dbrushside_t);
	hl2dbrushside_t     *ins = (void *)(mod_base + l->fileofs);
	strata_dbrushside_t *inl = (void *)(mod_base + l->fileofs);

	if (l->filelen % elemsz)
	{
		Con_Printf (CON_ERROR "VBSP_LoadBrushSides: funny lump size\n");
		return false;
	}
	count = l->filelen / elemsz;

	// need to save space for box planes
	if (count > SANITY_MAX_MAP_BRUSHSIDES)
	{
		Con_Printf (CON_ERROR "Map has too many brushsides (%i)\n", count);
		return false;
	}

	out = prv->brushsides = plugfuncs->GMalloc(&mod->memgroup, sizeof(*out) * count);
	prv->numbrushsides = count;

	for ( i=0 ; i<count ; i++, out++)
	{
		num = wide ? LittleLong(inl[i].planenum) : (unsigned short)LittleShort(ins[i].planenum);
		out->plane = &mod->planes[num];
		j = wide ? (unsigned int)LittleLong(inl[i].texinfo) : (unsigned short)LittleShort(ins[i].texinfo);
		if (j >= mod->numtexinfo)	//also catches texinfo == -1 (wraps huge)
			out->surface = &nullsurface;
		else
			out->surface = &prv->surfaces[j];
	}

	return true;
}

typedef struct {
	unsigned int count;
	struct {
		unsigned int id;
		unsigned short flags;
		unsigned short version;
		unsigned int ofs;
		unsigned int len;
	} sl[1];
} hlgamelumpheader_t;
#ifdef HAVE_CLIENT
/*
=================
VBSP_LoadPropBakedLight						FTESurf Patch 163

VRAD BAKES THE LIGHTING FOR EVERY STATIC PROP AND WE HAVE NEVER READ IT.

Reported as "they still don't have the correct hue, with each of them a slightly
different colour per model", against a Momentum screenshot of the same corridor
where all ten read as one warm brown.

The leaf ambient cube is NOT how Source lights a static prop.  It is the
fallback -- for dynamic models, and for props that set
STATIC_PROP_NO_PER_VERTEX_LIGHTING (12 of surf_666's 653).  For everything else
VRAD runs a full radiosity gather at every vertex of the prop and writes the
result into the map's own pakfile as sp_<index>.vhv, one file per PROP
INSTANCE.  surf_666 ships 633 of them.  That is why our props came out with a
different colour each: we were reading a six-sample-per-leaf average and picking
whichever sample happened to be nearest, and neighbouring props kept landing on
different samples -- and in one leaf, on a sample VRAD had written blue.

What the two data sets say about the ten props in question:

  our leaf ambient cube   left five R/B 0.22-0.66, right five R/B 1.62-1.78
  VRAD's own bake         all ten mean (22, 15, 13), R/B 1.67, peak (58,41,38)

Symmetric geometry, symmetric lighting, and warm -- which is the screenshot.

THE BYTE ORDER IS BGRA, and that was measured rather than recalled.  Over the
551 props that also have a usable ambient cube, the correlation between the
prop's baked hue and its leaf's ambient hue is +0.757 reading the bytes as BGR
and -0.757 reading them as RGB.  Two VRAD outputs for the same point cannot
disagree that consistently; only one ordering can be right, and the sign says
which.  (91% of those leaves are warm and only 7% of the props have byte0 >
byte2, which is the same finding stated the other way.)

We collapse the per-vertex data to one colour, because FTE lights a model with
an ambient + a directional term per ENTITY and the prop's mesh is shared by
every instance of that model -- per-vertex colours would need a per-instance
vertex stream.  The mean is the honest collapse: it is exactly what VRAD says
the prop's lit surface averages to.  What is lost is the gradient WITHIN a
prop, not the difference BETWEEN props, and the report was about the latter.

FTESurf Patch 259 -- AND THE ENGINE TURNS OUT TO HAVE HAD THAT PER-INSTANCE
VERTEX STREAM ALL ALONG.

The paragraph above is right about the constraint and wrong about the
conclusion.  entity_t::vertlightcolors, PropLight_Find and the VC shader
permutation were built for the Quake side's RGBPROPLIGHT lump and do exactly
this: swap ONE surface's colour attribute to a per-instance array while the
positions stay in the model's shared VBO (gl_alias.c, R_GAlias_DrawBatch).
Nothing about it was Quake-specific.  Three things were missing, and none of
them was the hard part:

  - mod_hl2.c never set galiasinfo_t::firstvert, so a surface could not find
    its slice of a global-order colour array;
  - vmt/vertexlit.glsl never declared `!!permu VC`, so `perm &=
    supportedpermutations` stripped the permutation before it could run;
  - and this function threw the distribution away one line after reading it.

WHAT IT COSTS, MEASURED RATHER THAN GUESSED.  Draw calls: nothing.  Props are
already submitted one entity_t per prop per frame (VBSP_DrawProps), FTE has no
hardware instancing and does no cross-prop batching, so there was never a batch
to lose.  Per-frame CPU: two pointer writes per surface, after a lighting solve
that light_known already caches for the life of the map.  RAM: 4 bytes per LOD0
vertex per prop instance, which over the whole 1310-map Momentum library is 312
maps that ship a bake at all, mean 2.2 MiB each, worst surf_chungus_fungus at
25.0 MiB (531 props, 6,390,951 verts).  Storing the multiplier as vec4 floats
the way the Quake path does would be 4x all of those numbers -- 97 MiB on that
one map, re-read by the driver every frame -- which is why this path is bytes.

WHAT INDEX SPACE THE FILE IS IN, WHICH IS NOT THE ONE IT LOOKS LIKE.

It is tempting -- and it is what this patch first assumed -- to read the .vhv as
one colour per .vvd LOD0 vertex.  On surf_garden that is exactly right: prop 170
has 15447 colours against lodverts_count[0] = 15447, and its three LOD0 blocks
[2721, 4082, 8644] are the MDL's own mesh layout.  It is also a coincidence.

surf_demise's tree_douglasfir01d_opt_large says so plainly.  Its .vhv LOD0 block
is 2031 colours; its .vvd says LOD0 has 2787 vertices.  The file is not short or
corrupt -- its LOD3 block is 926, which IS that model's lodverts_count[3], and
its checksum matches the .mdl.  What 2031 is, exactly, is the sum of the .vtx's
LOD0 strip-group vertex counts.  Measured across four models spanning both cases
and every LOD they have, the .vhv block counts equal the .vtx strip-group counts
every time -- 2031/1857/1506/926 against 2031/1857/1506/926, and s3hedge2's
2721/4082/8644 against the same three.

So VRAD writes one colour per VTX STRIP-GROUP VERTEX, which is what Source
actually renders, and each of those names a .vvd vertex through its
origMeshVertID.  We keep the .vvd's own array (Mod_HL2_LoadVVD copies it
straight through) and push that indirection into the INDEXES instead
(Mod_HL2_LoadIndexes).  The two index spaces therefore coincide only when every
.vvd vertex is used exactly once and in order -- common, and not a rule.

It usually does NOT, and testing the counts does not reveal it.  s3hedge2 has
15447 colours for 15447 vertices, so a length check passes -- and the first
build of this patch bound the file directly on that basis and drew the fountain
covered in dark blotches, because a strip group's vertex list is ordered for the
post-transform cache and not by vertex index.

So mod_hl2.c walks LOD0's strip groups at load and keeps what that walk resolves:
vhvmap[k] is our global vertex index for VRAD's colour k (galiasinfo_t, first
surface).  Scattering through it -- out[vhvmap[k]] = colour[k] -- is correct by
construction rather than by a coincidence we could only partly verify, and it
subsumes the .vvd fixup case, which is just another indirection in the same
composition.  Measured: it takes surf_demise from 132 of 464 drawn props to
463 of 463, and conc_school from 1 of 3 to 3 of 3.

The scatter cannot happen at map load, because the .vhv is read while the model
is still a name -- models load on worker threads.  So these colours stay in
VRAD's order in `vcraw` until the first frame that lights the prop, which is
also the frame that already has the model; see the block in VBSP_DrawProps.
Vertices the strip groups never name are prefilled with the byte that reproduces
the plain mean, so an unreferenced vertex lands where mode 1 would put it.

THE NORMALISATION, AND WHY IT IS TO THE PEAK AND NOT THE MEAN.  A normalised
ubyte attribute can only carry 0..1, and a mean-centred multiplier has to
exceed 1 for every vertex brighter than average -- so the Quake path's
"~1.0-centred, clamp to r_propvertexlight_max" cannot be expressed in bytes.
Normalising to the PEAK instead makes the byte range exact: store
m_v = enc(lum_v)/enc(lum_peak) in 0..1, and multiply the gain enc(lum_peak)/
enc(lum_mean) back into `baked`, which is the entity's base light.  The product
is enc(lum_v) either way, so nothing is scaled away -- and the quantisation
error left over is a uniform +-0.5/255 of the prop's BRIGHTEST vertex, i.e.
half a step of the 8-bit gamma-encoded value VRAD itself wrote.  Storing it
mean-centred and clamped would have been the lossy choice, not this.

Greyscale, for the same reason the Quake path is: `baked` already carries this
prop's colour, taken from the mean of this same file.  A per-channel multiplier
here would apply that hue twice.  What varies per vertex is where the light
falls, and that is a luminance.

Format is HardwareVerts (studio/HardwareVerts.h): a 40-byte header -- and it is
40, not 24, because six ints are followed by int m_nUnused[4] -- then one
28-byte MeshHeader_t per mesh, then the colours at each mesh's own offset.  Only
LOD 0 is summed; the lower LODs carry their own copies of the same lighting and
we never draw them.
=================
*/
typedef struct
{
	int				version;
	int				checksum;
	unsigned int	vertexflags;
	unsigned int	vertexsize;
	unsigned int	numverts;
	int				nummeshes;
	int				unused[4];
} vhvheader_t;
typedef struct
{
	unsigned int	lod;
	unsigned int	numverts;
	unsigned int	offset;
	unsigned int	unused[4];
} vhvmesh_t;
//FTESurf Patch 259: the sRGB decode is a pow() per channel per vertex and this loop now runs over
//every LOD0 vertex of every prop in the map (6.4M on the library's worst).  The input is a byte, so
//there are only 256 answers; build them once.
static float vbsp_srgb2lin[256];
/*
FTESurf Patch 296: VRAD'S ACTUAL CURVE, which is not sRGB.

Settled by citation and then confirmed by a single measured number.  A .vhv byte
is written by ConvertLinearToRGBA8888 (utils/vrad/lightmap.cpp:3583-3601) through
LinearToVertexLight (public/mathlib/mathlib.h:1410-1428), which is a lookup into
the table built at mathlib/color_conversion.cpp:233-261:

	entry i is i/1024 to the power 1/gamma, times a factor for the overbright

and VRAD picks gamma and overbright once, when it starts (MathLib_Init at
utils/vrad/vrad.cpp:2356) -- gamma 2.2, overbright 2, so that factor is 0.5.
The whole encode is therefore

	byte = round(255 * min(1, 0.5 * pow(clamp(linear,0,4), 1/2.2)))

THE CONFIRMING MEASUREMENT: the maximum colour byte over every LOD0 vertex of
every prop is exactly 239, in BOTH the CS:S and the Momentum build of
surf_fantasy.  round(255 * 0.5 * 4^(1/2.2)) = 239.  Nothing else produces that
ceiling, so the exponent, the clamp and the 0.5 are all pinned by it -- and so,
incidentally, is hl2_lt_baked_scale's default of 2, which is exactly
1/overbrightFactor.  (The gl_overbright argument at the encode site below reaches
the same number by a different route; both are true, this one is primary.)

The inverse is pow(b/255 * 2, 2.2) = pow(b/127.5, 2.2), so the table runs to
2^2.2 = 4.5948 rather than to 1 -- the 0.5 is undone here rather than clamped
away.  vbsp_srgb2lin inverts sRGB instead (1/2.4 with a linear toe), which is a
few percent out and worst in the shadows.

vbsp_bytelin is the third arm: no decode at all, mean the bytes as written.  It
exists because the level (acc[], decoded) and the per-vertex multiplier
(encsum/encpeak, raw bytes) are derived in DIFFERENT SPACES, and that split is
its own error -- a surf_boreas prop draws a median 1.66x brighter than 2x VRAD's
byte at its own mean vertex, ranging 0.31x to 2.4x per prop.  Arm 2 is 1.000 by
construction and so measures the size of that split directly.

Three tables and a pointer rather than a branch: this loop runs over every LOD0
vertex of every prop in the map, 6.4M on the library's worst.
*/
static float vbsp_vrad2lin[256];
static float vbsp_bytelin[256];
static void VBSP_InitBakeTables(void)
{
	unsigned int i;
	if (vbsp_srgb2lin[255] != 0)
		return;
	for (i = 0; i < 256; i++)
	{
		vbsp_srgb2lin[i] = M_SRGBToLinear(i*(1/255.0f), 1);
		vbsp_vrad2lin[i] = (float)pow(i*(1/127.5), 2.2);
		vbsp_bytelin[i]  = (float)i;
	}
}
static qboolean VBSP_LoadPropBakedLight(model_t *mod, struct staticprop_s *sent, unsigned int lumpidx, qboolean pervertex)
{
	char name[64];
	size_t fsize = 0, m, k, n = 0;
	qbyte *f;
	const vhvheader_t *h;
	const vhvmesh_t *mesh;
	double acc[3] = {0,0,0};
	//Patch 259: the ENCODED luminance of each vertex, which is what the shader multiplies.
	//Deliberately the luminance of the bytes as VRAD wrote them, not the encode of the linear
	//luminance: the ratio between two of these is exactly the ratio Source's own renderer applies,
	//and it costs no pow().  encsum/encpeak below are in the same 0..255 units as the file.
	double encsum = 0;
	float encpeak = 0;
	//FTESurf Patch 296: the file's vertex STRIDE, and how many colours that is.
	unsigned int vsize, ncol;
	static cvar_t *vhv12;
	//FTESurf Patch 296: which decode curve, and the table that implements it.
	static cvar_t *curve;
	const float *dec;
	int curvearm;

	VBSP_InitBakeTables();
	/*
	FTESurf Patch 296: DEFAULT 1.  It was 0, and the note that kept it there said
	"1 is measured DARKER than today on surf_fantasy".  That measurement was real
	and its reading was wrong, for two reasons that have both since been found:

	  - it was a screen-pixel comparison, and turning the bake on ALSO flips the
	    directional fraction from FS_BAKED_DIR to 0.0 at the apply site (:8451),
	    so what it saw was largely props going FLAT, not props going dim; and
	  - every prop-level number it was checked against came out of the PROPLIGHT
	    census, which until this patch reported sent->baked AFTER the per-prop
	    peak gain -- inflated 2.05x on fantasy and 20.98x on boreas.  See the
	    note at the census itself.

	The read was never in doubt; what was in doubt was whether three 4-byte
	colours per vertex is really what a 12-byte .vhv holds.  It is, and this is
	no longer an inference from hue statistics:

	  - on 465 of surf_fantasy's 2345 props the 12 bytes are THREE BIT-IDENTICAL
	    COPIES of one BGRA (17.98% of all 3,563,988 LOD0 vertices).  A 4x BGR
	    reading cannot produce a period-4 repeat.
	  - against the CS:S build of the same map, which ships ordinary 4-byte
	    files for 2343 props, per-vertex Pearson r is 0.764 over 300
	    checksum-matched props; a shuffled control (same prop against a random
	    equal-vertex-count prop) is 0.236.
	  - the MEAN of the three out-correlates every individual slot
	    (0.654 / 0.658 / 0.692), which is the radiosity-normal signature and is
	    the direct justification for averaging them.
	  - the maximum colour byte is 239 in both builds -- the same
	    LinearToVertexLight ceiling -- so the two are the same encode and take
	    the same decode.

	And it cannot regress a map that works today: the 67 maps this admits
	currently get ZERO baked prop lighting, so the comparison is bake against
	nothing, not bake against bake.  4-byte maps take the ncol == 1 branch below
	whatever this says.  0 is still bit-for-bit the old picture.
	*/
	if (!vhv12) vhv12 = cvarfuncs->GetNVFDG("hl2_lt_vhv12", "1", 0, "Reads the newer baked prop lighting some maps use. 0 those props lose it, 1 on.", "");
	//Read at load, like hl2_lt_baked and hl2_bumpstride: an A/B needs a map
	//change or a second process, because `map <the same name>` does not reload.
	if (!curve) curve = cvarfuncs->GetNVFDG("hl2_lt_baked_curve", "1", 0, "Which curve decodes VRAD's baked static prop lighting.\n0: sRGB, the pre-Patch-296 behaviour, bit-for-bit.\n1: VRAD's own pow(b/127.5, 2.2), which is what utils/vrad wrote and the only one that round-trips a byte exactly (default).\n2: no decode -- mean the stored bytes. Diagnostic: the level and the per-vertex multiplier are then derived in the same space, so it measures how far apart 0 and 1 hold them.", "");
	curvearm = curve ? curve->ival : 1;
	if (curvearm < 0 || curvearm > 2)
		curvearm = 1;
	dec = (curvearm == 2) ? vbsp_bytelin : (curvearm == 1) ? vbsp_vrad2lin : vbsp_srgb2lin;

	/*
	FTESurf Patch 257: sp_hdr_N.vhv FIRST.  Patch 163 only ever asked for
	sp_N.vhv, which is the name VRAD writes for an LDR compile -- so on every map
	compiled -hdr this function has returned false for every prop and the whole
	patch has been dead code there.

	Not a guess and not a new census: the line Patch 163 already prints says it.
	ftesurf/logs/ has "props: 0 of 298", "props: 0 of 3126" sitting next to
	"props: 1587 of 1587" and surf_demise's "2350 of 2350".  surf_garden ships
	428 sp_hdr_N.vhv and zero sp_N.vhv; surf_demise ships 2350 sp_N.vhv and no
	HDR set.  That is the entire difference between the two.

	The visible cost is exactly what Patch 163 was written to fix, back again on
	the HDR maps: with no bake every prop falls to the leaf ambient cube and the
	hl2_lt_min floor, which is the flat over-bright foliage in the surf_garden
	report against Momentum's properly shaded reference.

	HDR then LDR is Source's own order (CStaticProp::LoadLighting), and it has to
	be an order rather than a choice: a map may ship both sets, and the HDR one
	is what VRAD lit the world with.  Whichever file answers then goes through
	the same validation below -- the version/vertexsize/offset checks were always
	the thing standing between us and a stale file from another mounted map, and
	they do not care which name found it.
	*/
	Q_snprintfz(name, sizeof(name), "sp_hdr_%u.vhv", lumpidx);
	f = filefuncs->LoadFile(name, &fsize);
	if (!f)
	{
		Q_snprintfz(name, sizeof(name), "sp_%u.vhv", lumpidx);
		f = filefuncs->LoadFile(name, &fsize);
	}
	if (!f)
		return false;		//no bake for this prop: the ambient cube stays its answer

	if (fsize < sizeof(*h))
		goto reject;
	h = (const vhvheader_t*)f;
	//Validated rather than trusted: the map's pakfile is mounted as a plain
	//searchpath and these names carry no map prefix, so a stale sp_N.vhv from
	//another mounted map could in principle answer.  A file that is not
	//version 2 with a KNOWN vertex stride and in-range mesh offsets is not one.
	//(It was "4-byte colours" until Patch 296; that spelling of the test is what
	//discarded every baked prop on 67 maps, so the stride is now a set.)
	/*
	FTESurf Patch 296.  VERTEXSIZE IS A STRIDE, NOT A FORMAT TAG, and rejecting
	everything but 4 threw away every baked prop on surf_fantasy -- 2345 of 2345,
	which is the whole of "props: 0 of 2345 lit from VRAD's baked vertex lighting"
	sitting in the logs next to boreas's "1587 of 1587".

	Measured, from the two maps' own pakfiles:
	    boreas  sp_0.vhv      vertexsize 4   flags 0x4   0c 0b 0a ff
	    fantasy sp_hdr_0.vhv  vertexsize 12  flags 0x2   27 53 63 00 2c 5e 70 00 25 4e 5e 00
	Twelve bytes is THREE BGRA colours -- the three radiosity-normal-map basis
	colours VRAD writes for a bumped prop, the same three the world's bumped
	lightmap carries.

	HOW THAT IS KNOWN, stated carefully because the obvious evidence is wrong.
	In sp_hdr_0.vhv byte slots 3, 7 and 11 are 0 on all 1244 vertices, which looks
	like three alpha bytes -- but ACROSS THE WHOLE MAP THEY ARE NOT: 14.05% of
	surf_fantasy's 3,563,988 LOD0 vertices carry a nonzero one (slot 3 on 12.14%,
	slot 7 on 8.00%, slot 11 on 13.50%, values to 144, smooth histogram, 687 of the
	2345 props).  Do not rest the layout on those zeros.  What does establish it:
	the fourth byte is not an RGBExp32 exponent (an exponent clusters at 0..5 and
	246..255 as a signed char, not a smooth 1..144), it is not a multiplicative
	alpha the engine honours (86% of vertices would be black), and the competing
	4xBGR reading -- 12 = NUM_BUMP_VECTS+1 colours, which is exactly how the world
	bumped lightmap is laid out -- is refuted by hue: the sample splits as
	(39,83,99)(44,94,112)(37,78,94), three colours of ONE hue at relative magnitude
	1.00/1.13/0.95, where 4xBGR would make three of the four carry a zero channel.
	Across the map each colour's luminance against the mean of its three runs
	p01 0.457 / p50 1.000 / p99 1.577, which is the RNM signature.

	Gate on vertexsize and not on vertexflags, deliberately.  hardwareverts.h
	defines no flag enum at all (0x2 vs 0x4 is undecoded here), and Valve's note at
	m_nVertexSize owns up to the gap: two ways to pack a colour can be equally long,
	so the length alone does not tell which one a file holds.  The stride is the
	one field Valve documents as meaning what it says, and it is what the reader
	actually needs.

	Collapsed to one colour by averaging the three, which is what a flat normal
	sees: the basis vectors sit at equal angles to it, so the RNM weights are equal.
	The linear average is taken in LINEAR for the same reason the loop below decodes
	before it accumulates.  Keeping the three separately is what per-pixel bumped
	prop lighting would want and is deliberately NOT done here -- that needs a
	shader and a vertex format, and this is the read.
	*/
	vsize = LittleLong(h->vertexsize);
	if (LittleLong(h->version) != 2)
		goto reject;
	if (vsize == 4)
		ncol = 1;
	else if (vsize == 12 && vhv12 && vhv12->ival)
		ncol = 3;
	else
		goto reject;
	if (h->nummeshes <= 0 || (size_t)LittleLong(h->nummeshes) > 1024)
		goto reject;
	if (sizeof(*h) + (size_t)LittleLong(h->nummeshes)*sizeof(*mesh) > fsize)
		goto reject;

	mesh = (const vhvmesh_t*)(f + sizeof(*h));
	for (m = 0; m < (size_t)LittleLong(h->nummeshes); m++)
	{
		size_t nv = LittleLong(mesh[m].numverts);
		size_t o  = LittleLong(mesh[m].offset);
		const qbyte *c;
		if (LittleLong(mesh[m].lod) != 0)
			continue;
		if (o > fsize || nv > (fsize-o)/vsize)
			goto reject;
		c = f + o;
		for (k = 0; k < nv; k++, c += vsize)
		{	//BGRA, and DECODED before it is averaged.  VRAD writes these
			//gamma-encoded; averaging encoded bytes averages the wrong
			//quantity and biases a prop with any contrast on it upward.
			//Patch 296: ncol of them, averaged -- see the note above.
			float e = 0;
			unsigned int sb = 0, sg = 0, sr = 0;
			unsigned int q;
			for (q = 0; q < ncol; q++)
			{
				const qbyte *p = c + q*4;
				//AVERAGE THE STORED BYTES, NOT THE DECODED VALUES.  Source defines the
				//flat reconstruction as the mean of what is stored: VRAD pre-scales the
				//triple so the arithmetic mean of the three BYTES equals what a
				//non-bumped compile would have written (LinearToBumpedLightmap,
				//utils/vrad/lightmap.cpp), and the live combine divides by sum(dp) to
				//match (lightmappedgeneric_ps2_3_x.h).  Decoding first and averaging
				//after is a mean in the wrong space, and sRGB decode is convex, so it
				//comes out BRIGHTER every time -- measured over all 2345 props of
				//surf_fantasy: p50 +1.4%, p95 +10.0%, max +16.8%, against 4-byte maps
				//that are unaffected.  That is a systematic brightening of exactly the
				//maps this patch newly admits, relative to the ones hl2_lt_baked_scale
				//was tuned on.
				sr += p[2];
				sg += p[1];
				sb += p[0];
				//Patch 259: and the encoded luminance, for the per-vertex multiplier.
				//Already a linear form on the bytes, so it is the byte-mean's luminance
				//and agrees with the collapse above by construction.
				e += p[2]*0.299f + p[1]*0.587f + p[0]*0.114f;
			}
			//Patch 296: `dec` is the curve chosen at the top of this function.
			//At arm 2 it is the identity, so acc[] is a mean of the bytes.
			acc[0] += dec[(sr + ncol/2)/ncol];
			acc[1] += dec[(sg + ncol/2)/ncol];
			acc[2] += dec[(sb + ncol/2)/ncol];
			e /= ncol;
			encsum += e;
			if (e > encpeak)
				encpeak = e;
		}
		n += nv;
	}
	if (!n)
		goto reject;

	/*
	Back into the same space res_ambient lives in, with the same overbright the
	world already gets.

	Surf_LightmapShift gives a VBSP world lightmap `shift = gl_overbright`
	(1 by default, r_surf.c:71-72).  That halves the luxel on the way into the
	texture and has the shader multiply it back, so a world surface is drawn at
	TWICE its raw VRAD value.  Model lighting has never had that factor, from
	the ambient cube or from here, and both read the same VRAD units.  That is
	why props have looked too dark next to the walls, and it is a good part of
	what hl2_lt_min was quietly compensating for.

	APPLIED AFTER THE ENCODE, WHICH IS WHERE THE WORLD APPLIES IT.  The obvious
	place is in linear, before the gamma -- and it is wrong twice over.  The
	world's overbright is a plain multiply of the ALREADY-ENCODED lightmap
	texel, done in the shader; and doing it in linear forces a clamp to 1.0
	before pow(), which on d1_canals_02 blows out a channel on 23.6% of its 356
	props at scale 4 while surf_666, being dark, clips nothing and looks fine.
	A brightness that is correct on one map and destroys a quarter of another is
	not a brightness, it is a coincidence.

	Nothing clamps here at all.  A light value above 1 is not an error -- the
	world's own overbright reaches 2 -- and it is multiplied by an albedo before
	anything reaches the framebuffer, which is where clamping belongs.
	*/
	{
		static cvar_t *obr;
		float s;
		int j;
		if (!obr) obr = cvarfuncs->GetNVFDG("hl2_lt_baked_scale", "2", 0, "Overbright applied to VRAD's baked static prop lighting. 2 is the same factor gl_overbright already gives the world lightmap and which model lighting has never had; 1 is the raw baked value, as VRAD wrote it.", "");
		s = obr->value;
		for (j = 0; j < 3; j++)
		{
			float lin = (float)(acc[j]/n);
			if (lin < 0) lin = 0;
			//FTESurf Patch 296: the re-encode has to be the inverse of whichever
			//decode ran, or the pair does not round-trip and the level moves for
			//a reason that has nothing to do with the light.
			switch (curvearm)
			{
			case 2:
				//No curve at all: acc[] is already a mean of bytes.
				sent->baked[j] = lin * s;
				break;
			case 1:
				//VRAD's own.  A single byte b decodes to (b/127.5)^2.2 and comes
				//back as exactly b, so this arm is lossless on a flat prop.  No
				//clamp: lin tops out at 2^2.2 = 4.5948 and 127.5*4.5948^(1/2.2)
				//is 255 exactly, which is the ceiling of the encode by
				//construction rather than by luck.
				sent->baked[j] = 127.5f * (float)pow(lin, 1.0/2.2) * s;
				break;
			default:
				if (lin > 1) lin = 1;	//only reachable from a corrupt file: the source byte cannot exceed 1
				sent->baked[j] = M_LinearToSRGB(lin, 1) * 255.0f * s;
				break;
			}
		}

		/*
		FTESurf Patch 259: keep the distribution as well as its mean.

		The multiplier is normalised to the prop's PEAK, not its mean, because a
		normalised ubyte carries 0..1 and a mean-centred multiplier has to exceed
		1 for every vertex above average.  The gain that takes out goes straight
		back into `baked`, so the product is unchanged at the mean vertex and this
		mode differs from mode 1 only in where the light sits, never in how much
		of it there is.

		THE ONE CLAMP.  baked*gain is the brightness the PEAK vertex will draw at,
		and there is a physical ceiling on it: VRAD wrote a byte, so no vertex can
		be brighter than white times hl2_lt_baked_scale.  The product can exceed
		that for a strongly saturated prop, because `baked` carries per-channel
		colour while the gain is derived from luminance -- a deep blue prop's blue
		channel encodes far above its own luminance.  Clamping the gain rather
		than the colour caps the peak at exactly what a white vertex would draw
		and leaves the hue alone.  gain is >= 1 by construction (peak >= mean) and
		this can only push it back towards 1.
		*/
		if (pervertex && encpeak > 0 && encsum > 0)
		{
			float encmean = (float)(encsum/n);
			float gainraw = encpeak/encmean;
			float gain = gainraw;
			float peakch = max(max(sent->baked[0], sent->baked[1]), sent->baked[2]);
			float ceiling = 255.0f * s;
			float overshoot;
			if (peakch > 0 && gain*peakch > ceiling)
				gain = ceiling/peakch;
			if (gain < 1)
				gain = 1;

			/*
			FTESurf Patch 296: AND THE CLAMP HAS TO MOVE vcraw WITH IT.

			The clamp above caps the PEAK vertex.  But the per-vertex bytes below are
			normalised to the UNCLAMPED encpeak while `baked` is multiplied by the
			CLAMPED gain, and the draw is baked * vcraw/255 -- so at the mean vertex a
			clamped prop lands on baked_pre * gain_clamped/gainraw.  The ENTIRE prop
			darkens by the overshoot, not just its peak, which is the opposite of what
			the essay above promises ("differs from mode 1 only in where the light sits,
			never in how much of it there is").  The no-vc fallback divides by the
			clamped gain and lands on baked_pre exactly, so the same prop is half a stop
			darker with per-vertex lighting ON than OFF.

			Measured: the clamp fires on 1.8% of surf_boreas's 1587 4-byte props and,
			once Patch 296 admits them, 11.6% of surf_fantasy's 2345 -- the 12-byte maps
			are simply more saturated, and gain is luminance-derived while baked is
			per-channel.  Overshoot where it fires: p50 1.423x (-0.51 stops), p95 2.536x,
			max 3.44x.  That is the darkening this patch was blamed for.

			Scaling inv by the overshoot puts the MEAN back on baked_pre and lets the
			bright vertices saturate their own byte instead, so the peak still draws at
			exactly the ceiling.  When the clamp does not fire, overshoot is exactly
			1.0f and `x * 1.0f` is bit-identical in IEEE -- so 98.2% of every existing
			4-byte prop is untouched, by construction rather than by measurement.
			*/
			overshoot = gainraw/gain;

			//Malloc, not GMalloc: this is VRAD's order, not ours, and it is freed
			//the moment the scatter has moved it into ours.
			sent->vcraw = plugfuncs->Malloc(n*4);
			sent->vcrawverts = (unsigned int)n;
			sent->vcgain = gain;
			for (j = 0; j < 3; j++)
				sent->baked[j] *= gain;

			//Pass 2, in FILE ORDER -- one colour per LOD0 strip-group vertex, which
			//is what the model's vhvmap is indexed by.  Greyscale: `baked` above
			//already carries this prop's colour, from the mean of this same file.
			{
				float inv = 255.0f/encpeak * overshoot;	//Patch 296: see THE CLAMP note above -- 1.0f exactly when unclamped
				qbyte *out = sent->vcraw;
				for (m = 0; m < (size_t)LittleLong(h->nummeshes); m++)
				{
					size_t nv = LittleLong(mesh[m].numverts);
					const qbyte *c = f + LittleLong(mesh[m].offset);
					if (LittleLong(mesh[m].lod) != 0)
						continue;
					for (k = 0; k < nv; k++, c += vsize, out += 4)
					{	//Patch 296: the same ncol-way average as the pass above, so
						//the multiplier and the mean it is normalised against are
						//derived from one quantity and cannot drift apart.
						float e = 0;
						unsigned int q, sa = 0;
						int b;
						for (q = 0; q < ncol; q++)
						{
							const qbyte *p = c + q*4;
							e += p[2]*0.299f + p[1]*0.587f + p[0]*0.114f;
							sa += p[3];
						}
						b = (int)((e/ncol) * inv + 0.5f);
						if (b < 0) b = 0;
						if (b > 255) b = 255;
						out[0] = out[1] = out[2] = (qbyte)b;
						//FTESurf Patch 1780: Strata's bake leaves the sun out of the colour and writes its direct share in
						//the alpha (zero on every vertex turned from the sun), for its cascades to shadow; vertexlit.glsl
						//adds r_shadows_vhvsun x alpha under the cascade shadow (the game sets it only on a v25 cascade map).
						//Other compilers' alpha is not that: 255, as before (unlit/animated $vertexalpha surfaces of a baked prop read it).
						out[3] = (((vbspinfo_t*)mod->meshinfo)->bspversion >= 25) ? (qbyte)((sa + ncol/2) / ncol) : 255;
					}
				}
			}
		}
	}
	sent->vhvchecksum = h->checksum;	//FTESurf Patch 1096
	plugfuncs->Free(f);
	sent->hasbaked = true;
	return true;
reject:
	plugfuncs->Free(f);
	return false;
}
#endif

/*
FTESurf Patch 228 -- THE STRIDE WAS NEVER A PROPERTY OF THE VERSION NUMBER.

VBSP_LoadStaticProps used to pick the per-prop record size from a switch on the
sprp lump version, walk `numprops*propsize` bytes, and bail at `if (size)` --
silently, with no message -- when the arithmetic did not land exactly on the end
of the lump.  A census of all 1310 maps in the Momentum library says that bail
was firing on 82 of them and discarding 32,127 static props:

    bspver sprp stride  code said   maps   props
        21   10     76         72     18    2374   <- bhop_ambience is one of these
        21   11     80         76     45   19994   <- `case 11: 19*4` matches NO map
        25   13     88         88     19    9759   <- right stride, wrong leaf-ref width

The premise was wrong.  CS:GO's "version 10" and Source 2013's "version 10" are
different records that share a version number, so no switch on the version can
ever be right.  What actually varies is a four-byte field VBSP inserts at offset
72 on every `bspver >= 21` lump, measured as zero in all 32,127 records:

     0..67  canonical, through DiffuseModulation   (v5-v8 genuinely differ here,
                                                    and the sequential parse below
                                                    is correct for them)
    68..71  uint  FlagsEx                (v10+)
    72..75  uint  <inserted>             bspver>=21 ONLY -- absent from the 502
                                         canonical v10@72 maps, which must not move
    76..79  float UniformScale           (v11)
    76..87  vec3  Scale                  (v12/v13)

So the stride is MEASURED -- `size / numprops` -- and the version supplies only a
BASE, meaning "canonical bytes through the scale".  `extra = stride - base` is
then the inserted field, and the scale is read at `72 + extra` rather than at a
hardcoded offset.  A record the lump does not divide evenly, or whose extra is
implausible, is now reported instead of dropped in silence.

This also fixes Strata (v13) twice over.  Its leaf-reference array is 32-bit, not
16-bit, which is the whole reason its correctly-sized 88-byte records failed the
old check; and with `base 84` its scale lands at 76..87, where the measurement
finds it (9,538 of 9,759 at exactly 1.0, the rest plausible: 2.0, 13.0, 5.0, and a
genuine non-uniform 0.868/0.672/0.463).  The OLD code read scale.X from offset 72
-- the inserted field -- so every Strata prop in the library loaded at scale ZERO.
*/
#define SPRP_MAXEXTRA	16		//generous: every lump measured inserts exactly 4.

typedef struct
{
	qbyte	*modelref;	size_t nummodels;
	qbyte	*leafref;	size_t numleafrefs;
	qbyte	*prop;		size_t numprops;
	size_t	stride;		//MEASURED, not assumed
} sprphdr_t;

//Walks the sprp header at an assumed leaf-reference width and reports whether the
//prop block then divides evenly into plausible records.  Every advance is bounds
//checked, because a wrong width guess would otherwise read off the end of the lump.
static qboolean VBSP_ParseSprpHeader(qbyte *lump, size_t lumpsize, size_t leafrefsize, size_t basestride, sprphdr_t *out)
{
	qbyte *o = lump;
	size_t avail = lumpsize, n;

	if (avail < 4) return false;
	n = (size_t)(unsigned int)LittleLong(*(int*)o);	o += 4; avail -= 4;
	if (n > avail/128) return false;
	out->nummodels = n;		out->modelref = o;
	o += n*128;				avail -= n*128;

	if (avail < 4) return false;
	n = (size_t)(unsigned int)LittleLong(*(int*)o);	o += 4; avail -= 4;
	if (n > avail/leafrefsize) return false;
	out->numleafrefs = n;	out->leafref = o;
	o += n*leafrefsize;		avail -= n*leafrefsize;

	if (avail < 4) return false;
	n = (size_t)(unsigned int)LittleLong(*(int*)o);	o += 4; avail -= 4;
	out->numprops = n;		out->prop = o;

	if (!n)
	{	//a lump that declares no props is legal, and has no stride to measure.
		out->stride = basestride;
		return !avail;
	}
	if (avail % n) return false;
	out->stride = avail / n;
	if (out->stride < basestride || out->stride - basestride > SPRP_MAXEXTRA)
		return false;
	return true;
}

//Strata (sprp v12+) widened the leaf-reference array from unsigned short to
//unsigned int.  Nothing else about the array changed.
static unsigned int VBSP_SprpLeafRef(const qbyte *base, size_t width, size_t idx)
{
	if (width == 4)
		return (unsigned int)LittleLong(*(const int*)(base + idx*4));
	return (unsigned short)LittleShort(*(const short*)(base + idx*2));
}

static qboolean VBSP_LoadStaticProps(model_t *mod, qbyte *offset, size_t size, int version)	//present on server, because they're potentially solid.
{
	vbspinfo_t *prv = mod->meshinfo;
	struct {
		const char name[128];
	} *modelref;
	size_t nummodels, numleafrefs, numprops, i;
	qbyte *leafref;
	size_t leafrefsize, leafrefidx;
	struct staticprop_s *sent;
	entity_t *ent;

	size_t modelindex;

	qboolean skip = false;
	int dxlevel = 95, cpulevel=0, gpulevel=0;
	unsigned int leafcount, l;
	qbyte propflags;
	unsigned int propflagsex = 0;	//v10+ lump flags. Source domain, NOT entity_t.flags -- see Patch 200 below.
	unsigned int vectorprops = 0;
	size_t nolightorg = 0;	//props lit at their own origin because they carry no lighting origin

	qbyte *prop, *propbase;
	size_t propsize;		//the MEASURED per-record stride
	size_t propbasesize;	//canonical bytes through the scale, for this version
	size_t propextra;		//the field VBSP inserts at offset 72 on bspver>=21
	sprphdr_t hdr;

	//A BASE, not a stride: "canonical bytes up to and including the scale".
	//The real stride is measured below, because it is not a function of version.
	switch(version)
	{
	case 4:
		propbasesize = 14*4;
		break;
	case 5:	//+fadescale
		propbasesize = 15*4;
		break;
	case 6://+dxlevels
		propbasesize = 16*4;
		break;
	case 7:	//+rgba
	case 8: //-dxlevels+[cg]pulevels
		propbasesize = 17*4;
		break;
	case 9:	//+360
	case 10://-360+flags
		propbasesize = 18*4;
		break;
	case 11://+uniform scale
		propbasesize = 19*4;
		break;
	case 12://CS:GO. UNVERIFIED -- no map in the library carries props at v12, so this
	case 13://assumes Strata's layout. v13 itself IS verified: 19 maps, 9759 props.
		propbasesize = 21*4;	//...68 FlagsEx, 72..83 vec3 Scale.
		break;
	default:
		//Used to `return true` with nothing said, so a whole map's props could go
		//missing and look like a map with no props.
		Con_Printf(CON_WARNING "%s: static prop lump version %i is not supported -- its props will not load\n",
			mod->name, version);
		return true;
	}


	/*
	Try the 16-bit leaf-reference array, then the 32-bit one.  Choosing by version
	alone would repeat the mistake the stride switch made -- the width is
	discoverable from whether the prop block then divides evenly, so discover it.
	Strata writes 32-bit refs; everything before it writes 16-bit.
	*/
	leafrefsize = 2;
	if (!VBSP_ParseSprpHeader(offset, size, leafrefsize, propbasesize, &hdr))
	{
		leafrefsize = 4;
		if (!VBSP_ParseSprpHeader(offset, size, leafrefsize, propbasesize, &hdr))
		{
			Con_Printf(CON_WARNING "%s: static prop lump v%i does not divide into records "
				"(%u bytes, expected a stride of at least %u) -- its props will not load\n",
				mod->name, version, (unsigned)size, (unsigned)propbasesize);
			return true;
		}
	}

	nummodels	= hdr.nummodels;
	modelref	= (void*)hdr.modelref;
	numleafrefs	= hdr.numleafrefs;
	leafref		= hdr.leafref;
	numprops	= hdr.numprops;
	propbase	= hdr.prop;
	propsize	= hdr.stride;
	propextra	= propsize - propbasesize;

	//Worth seeing exactly once per map: it is the difference between "this map has
	//no props" and "this map's props were thrown away", which used to look identical.
	if (propextra || leafrefsize != 2)
		Con_DPrintf("%s: sprp v%i -- %u-byte records (%u canonical + %u inserted), %u-bit leaf refs\n",
			mod->name, version, (unsigned)propsize, (unsigned)propbasesize,
			(unsigned)propextra, (unsigned)(leafrefsize*8));

	prv->staticprops = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->staticprops)*numprops);
	for (i = 0, sent = prv->staticprops; i < numprops; i++)
	{
		/*
		Anchor the cursor per record rather than letting the field-by-field parse
		below run on from wherever the last one stopped.  Two things need that: a
		record can be abandoned mid-parse (the dx/cpu/gpu `skip` paths `continue`
		without reading the rest of it), and with an inserted field the fields no
		longer reach the end of the record anyway.  This one line is what actually
		fixes the 18 v10@76 maps.
		*/
		prop = propbase + i*propsize;

		ent = &sent->ent;
		skip = false;
		ent->playerindex = -1;
		ent->topcolour = TOP_DEFAULT;
		ent->bottomcolour = BOTTOM_DEFAULT;
		ent->scale = 1;
		ent->flags = RF_NOSHADOW;
		ent->shaderRGBAf[0] = 1;
		ent->shaderRGBAf[1] = 1;
		ent->shaderRGBAf[2] = 1;
		ent->shaderRGBAf[3] = 1;
		ent->framestate.g[FS_REG].frame[0] = 0;
		ent->framestate.g[FS_REG].lerpweight[0] = 1;


		ent->origin[0] = LittleFloat(*(float*)prop);					prop += sizeof(float);
		ent->origin[1] = LittleFloat(*(float*)prop);					prop += sizeof(float);
		ent->origin[2] = LittleFloat(*(float*)prop);					prop += sizeof(float);
		ent->angles[0] = LittleFloat(*(float*)prop);					prop += sizeof(float);
		ent->angles[1] = LittleFloat(*(float*)prop);					prop += sizeof(float);
		ent->angles[2] = LittleFloat(*(float*)prop);					prop += sizeof(float);
		modelindex = (unsigned short)LittleShort(*(short*)prop);		prop += sizeof(unsigned short);
		leafrefidx = (unsigned short)LittleShort(*(unsigned short*)prop);				prop += sizeof(unsigned short);
		leafcount = LittleShort(*(unsigned short*)prop);				prop += sizeof(unsigned short);
		sent->solid = *prop;											prop += sizeof(qbyte);
		propflags = *prop;												prop += sizeof(qbyte);
		//FTESurf Patch 1249: SDK 2013's v10 72-byte record (gamebspfile.h:208-227) pads byte 31 and keeps
		//m_Flags as the uint at 64; byte 31 is junk there (surf_pantheon: 0x3f/0xbf set USE_LIGHTING_ORIGIN
		//over leftover origins, and four pillars lit warm from the world-origin leaf came out yellow).
		//The 80-byte CS:GO layout does carry its flags in byte 31.
		if (version == 10 && !propextra)
			propflags = (qbyte)LittleLong(*(unsigned int*)(propbase + i*propsize + 64));
		ent->skinnum = LittleLong(*(unsigned int*)prop);				prop += sizeof(unsigned int);
		sent->fade.start = LittleFloat(*(float*)prop);					prop += sizeof(float);
		sent->fade.end = LittleFloat(*(float*)prop);					prop += sizeof(float);
		sent->fade = VBSP_PropFadeLoad(propflags, sent->fade.start, sent->fade.end);
		sent->lightorg[0] = LittleFloat(*(float*)prop);					prop += sizeof(float);
		sent->lightorg[1] = LittleFloat(*(float*)prop);					prop += sizeof(float);
		sent->lightorg[2] = LittleFloat(*(float*)prop);					prop += sizeof(float);

		/*
		FTESurf Patch 152 -- THE PALE PROPS, third and last cause.

		StaticPropLump_t::LightingOrigin is only written when the prop carries
		STATIC_PROP_USE_LIGHTING_ORIGIN (0x02), which is the flag byte above
		that this code was throwing away.  Without the flag the field is unused
		and Source lights the prop at its OWN origin -- so reading it
		unconditionally sampled (0,0,0) for every prop that does not set it.

		Measured on surf_666: 653 props, ZERO with the flag set, 333 with an
		all-zero LightingOrigin.  (0,0,0) is nowhere near this map, so
		VBSP_PointLeafnum returned leaf 0 -- the solid leaf, which carries no
		ambient -- for all 653, and every prop fell back to a flat grey.  The
		[texdiag] PROPLIGHT / LEAFAMB census reports exactly that: "0 off-map,
		653 in a leaf with no ambient" against "11505 of 24951 leaves carry
		ambient".  The data was there the whole time; nothing was asking for it.

		The zero test is kept as well as the flag test: a prop that sets the flag
		and then stores the origin of the coordinate system is asking for the
		same wrong answer, and there is no map where (0,0,0) is a meaningful
		place to sample light from.
		*/
		/*
		FTESurf Patch 257 -- and only if it is a POINT ON THE MAP.

		The zero test above is the shape this field is usually wrong in.
		surf_garden is wrong in a different one: 57 of its 429 props set the
		0x02 flag over a lighting origin that is uninitialised VBSP stack
		memory -- (-1.778, -2.397e34, 2.164), (0, nan, -20.73),
		(nan, nan, nan), denormals around 1e-40, and (-0.0006571, -1.542, 0),
		which is finite and non-zero and still nowhere near a map whose world
		box is x[-16256,-416] y[192,16032].

		The flag byte is uninitialised along WITH it: those records carry
		0x3F/0x7F/0xBA/0xBE/0xBF/0xFF against a sane majority of
		0x00/0x40/0x10, and the garbage flags and the garbage vectors are the
		same 57 records.  So 0x02 is necessary and not sufficient on this
		content, and the sufficient half is cheap: a lighting origin is only
		usable if it is somewhere in the map.

		cmodels[0] is worldspawn's own box and VBSP_LoadSubmodels has already
		filled it in -- it runs at :6965 and the game lump at :6989.  mod->mins
		is NOT set until :7202, after this, which is why the box comes from
		here.  The fallback is VBSP's own coordinate limit, so a map that
		somehow reaches here without submodels still rejects the impossible
		values.

		Written as a containment test rather than an isfinite() call on
		purpose: NaN fails every ordered comparison and both infinities fall
		outside any finite box, so one test rejects all three shapes.
		*/
		{
			qboolean usable = (propflags & 0x02) &&
							  (sent->lightorg[0] || sent->lightorg[1] || sent->lightorg[2]);
			if (usable)
			{
				vec3_t wmin, wmax;
				int a;
				if (prv->cmodels && prv->numcmodels)
				{
					VectorCopy(prv->cmodels[0].mins, wmin);
					VectorCopy(prv->cmodels[0].maxs, wmax);
				}
				else
				{
					VectorSet(wmin, -16384, -16384, -16384);
					VectorSet(wmax,  16384,  16384,  16384);
				}
				for (a = 0; a < 3; a++)
					if (!(sent->lightorg[a] >= wmin[a] && sent->lightorg[a] <= wmax[a]))
					{
						usable = false;
						break;
					}
			}
			if (!usable)
			{
				VectorCopy(ent->origin, sent->lightorg);
				nolightorg++;
			}
			sent->authoredlight = usable;	//FTESurf Patch 780: else VBSP_PropSamplePoint tries the model's $illumposition
		}
		if (version >= 5)
		{
			/*ent->fadescale = LittleFloat(*(float*)prop);*/			prop += sizeof(float);
		}
		/*
		FTESurf Patch 257 -- 0 MEANS UNSET, AND THESE FOUR BYTES ARE NOT ALWAYS
		CPU/GPU LEVELS.

		The old v8+ test was `prop[0] > cpulevel || cpulevel > prop[1]` with
		cpulevel hardcoded 0.  The second half can never fire against an
		unsigned byte, so the whole thing reduced to "drop every prop whose
		MinCPULevel is non-zero" -- with no zero-guard, though the v6 branch
		right below has always had one.  Source's own test is per-bound and
		1-based (`m_nMinCPULevel > 0 && m_nMinCPULevel-1 > nCPULevel`); 0 there
		means the mapper set no bound at all.

		CENSUS, all 1310 maps: only 564 carry a v8+ sprp, and only THREE of
		those write a non-zero byte here at all --

		    what_is_this    256 props (90,0,0,0), 39 (95,0,0,0), 4 (0,0,90,0)
		    surf_shoria       4 props (95,0,0,0)
		    surf_classics3    2 props (0,1,0,1)

		-- so 299 props on what_is_this and 4 on surf_shoria have been dropped
		outright, and that is the whole population.

		90 and 95 ARE NOT CPU LEVELS.  Source's cpu_level runs 0-2 and gpu_level
		0-3; 60/70/80/81/90/95 are dxlevels.  Those two maps carry the v6
		MinDXLevel/MaxDXLevel ushort pair in the slot a v10 header says holds
		four level bytes, and reading them as CPU levels is what dropped the
		props.  surf_classics3's (0,1,0,1) is the genuine CPU/GPU convention.
		Both shapes exist in the same lump version, so the byte magnitude is
		what tells them apart -- nothing below 16 is a dxlevel and nothing at or
		above it is a cpu/gpu level.

		Each bound is then applied only if it was set, which is the fix in both
		branches.  On what_is_this the 295 (90,0,…)/(95,0,…) props come back
		(dxlevel 95 clears a floor of 90 or 95 and there is no ceiling), and the
		4 that ask for a dx9.0 ceiling stay dropped -- Source skips those at
		dx95 too, they are the low-hardware stand-ins.
		*/
		if (version >= 8)
		{
			unsigned int b0 = prop[0], b1 = prop[1], b2 = prop[2], b3 = prop[3];
			prop += sizeof(qbyte)*4;
			if (b0 >= 16 || b1 >= 16 || b2 >= 16 || b3 >= 16)
			{	//really the v6 dxlevel pair, written into the v8+ slot
				unsigned int minlev = b0 | (b1<<8);
				unsigned int maxlev = b2 | (b3<<8);
				skip |= (minlev > 0 && (unsigned)dxlevel < minlev);
				skip |= (maxlev > 0 && (unsigned)dxlevel > maxlev);
			}
			else
			{	//cpu levels then gpu levels, 1-based, 0 = no bound
				skip |= (b0 > 0 && b0-1 > (unsigned)cpulevel);
				skip |= (b1 > 0 && b1-1 < (unsigned)cpulevel);
				skip |= (b2 > 0 && b2-1 > (unsigned)gpulevel);
				skip |= (b3 > 0 && b3-1 < (unsigned)gpulevel);
			}
		}
		else if (version >= 6)
		{
			unsigned short minlev, maxlev;
			minlev = LittleShort(*(unsigned short*)prop);				prop += sizeof(unsigned short);
			maxlev = LittleShort(*(unsigned short*)prop);				prop += sizeof(unsigned short);
			skip |= (minlev > 0 && (unsigned)dxlevel < minlev);
			skip |= (maxlev > 0 && (unsigned)dxlevel > maxlev);
		}
		if (version >= 7)
		{
			/*
			FTESurf Patch 163: only when it was actually written.

			m_DiffuseModulation is a per-prop RGBA tint, and it reads
			(0, 1, 0, 0) on 620 of surf_666's 653 props -- a constant, not a
			modulation, because CS:S's VBSP does not populate this field.
			Applied literally it multiplies the prop by black at zero alpha.
			Nothing downstream currently reads shaderRGBAf for these, which is
			the only reason it has never shown; that is luck, not a design.

			Alpha zero is the tell: a modulation that makes the prop invisible
			is not one the mapper asked for.
			*/
			if (prop[3] && !(version == 10 && !propextra))	//P1249: SDK 2013 v10 holds m_Flags here
				VectorScale(prop, 1/255.0, ent->shaderRGBAf);
			prop += sizeof(qbyte)*4;
		}

		if (version == 9)
		{
			/*disablex360 = LittleLong(*(int*)prop);*/					prop += sizeof(int);
		}
		if (version >= 10)
		{
			/*
			FTESurf Patch 200 -- THE PROPS THAT SWING AROUND THE PLAYER.

			This line used to be `ent->flags = LittleLong(...)`, blitting the
			static-prop lump's flags dword straight into an engine entity_t's
			`flags` -- which is not a Source flag word at all, it is FTE's RF_*
			RENDER flag bitfield (protocol.h:1640-1682).  Two unrelated flag
			domains, no translation, no mask.

			The bit that hurts is 1<<21.  In FTE that is Q2EXRF_FLARE, aliased
			as RF_XFLIP (protocol.h:1670,1682), and GLBE_SelectEntity reacts to
			it (gl_backend.c:4716-4735) by swapping the entity onto
			r_refdef.m_projection_view -- the VIEWMODEL projection, built from
			the gun FOV and depth-crunched into the near third at
			gl_rmain.c:635-640 -- then negating projection X and flipping the
			cull winding.  R_RotateForEntity still places the prop in world
			space (only RF_WEAPONMODEL takes the view-space branch), so the
			result is a prop anchored in the world but drawn through the gun's
			camera with a mirrored X: it floats over everything and appears to
			orbit the player as they turn.  Reported on surf_rise and
			surf_gigapede, and it is the same props every load because the value
			comes out of the BSP.

			surf_gigapede has five props and exactly one with a nonzero flag
			word: gigapederamps/ramp2/ramp2.mdl at 0x200020, which is
			RF_TRANSLUCENT|RF_XFLIP.  That is the ramp.  surf_rise has five at
			0x200020 and 46 trees/rocks at 0x800080 (Q2RF_BEAM|RF_NOSHADOWRECV).
			Library-wide the blit lands a nonzero RF_ word on 759 prop instances
			across 41 maps.

			The second bug on the same line was quieter and hit EVERY prop of
			every v10+ map: it was `=`, not `|=`, so it destroyed the
			RF_NOSHADOW set at the top of this loop.

			Source's flags are not FTE's, and nothing in this word has an RF_
			equivalent worth translating -- STATIC_PROP_FLAG_FADES and friends
			are handled by the fademin/fademax fields above.  So it is read into
			a local and dropped, and the comment records what it is rather than
			the code pretending to use it.
			*/
			propflagsex = LittleLong(*(unsigned int*)prop);				prop += sizeof(unsigned int);
		}
		/*
		FTESurf Patch 228 -- the inserted field, and it belongs HERE: after FlagsEx
		and before the scale.  Measured zero in all 32,127 records across the 82
		maps that carry it, so it is stepped over rather than read.  On the 502
		canonical v10@72 maps propextra is 0 and this line does nothing, which is
		the property that keeps those maps byte-identical to before.
		*/
#ifdef HAVE_CLIENT
		/*FTESurf Patch 1760: on a cascade map Strata draws every static prop into the sun's shadow maps unless
		  FlagsEx says DISABLE_SHADOW_DEPTH (1) or DISABLE_CSM (2) -- its VRAD bakes no prop shadows there (bhop_canals'
		  pipes shadow the ground in Momentum and nowhere in the lightmap).  FlagsEx is the inserted field where there
		  is one (CS:GO's lineage: its dword above is DisableX360), else the canonical v11+ dword; an SDK 2013 v10's
		  dword is LightmapRes, so it never casts.*/
		if (prv->csm && ((version >= 10 && propextra >= 4) || version >= 11) &&
			!((version >= 10 && propextra >= 4 ? LittleLong(*(unsigned int*)prop) : propflagsex) & 3))
			ent->flags &= ~RF_NOSHADOW;
#endif
		prop += propextra;

		if (version >= 12)
		{
			ent->scale = LittleFloat(*(float*)prop);					prop += sizeof(float)*3;
		}
		else if (version >= 11)
		{
			ent->scale = LittleFloat(*(float*)prop);					prop += sizeof(float);
		}

		/*
		Zero is exactly what the pre-228 v13 path produced: it read the scale from
		offset 72 -- the inserted field -- so every Strata prop in the library
		loaded at scale 0.  An unreadable scale is 1, never invisible.

		KNOWN GAP, not introduced here: bihtransform_s (com_bih.h:94-98) carries
		axis and origin but no scale, and VBSP_BuildBIHMain bounds each leaf as
		origin +/- model->radius, also unscaled.  So a scaled static prop now
		RENDERS at its true size and still COLLIDES at 1.0.  That affects ~3.5k of
		the 32k props this patch recovers; the rest are exactly 1.0.  Fixing it
		means threading a scale through BIH_RecursiveTrace, which is its own job.
		*/
		if (!(ent->scale > 0 && ent->scale <= 64))
			ent->scale = 1;
#ifdef HEXEN2
		// Source scales around the MDL's authored origin, not the center of its bounds.
		// Using the legacy default pivots a pitched floor out of its corridor.
		ent->drawflags = (ent->drawflags & ~SCALE_ORIGIN_MASK) | SCALE_ORIGIN_ORIGIN;
#endif

		//okay, we parsed the prop data now...
		skip |= modelindex >= nummodels;
		if (skip)
			continue;	//we're ignoring it for some reason

#ifdef HAVE_CLIENT
		/*
		FTESurf Patch 163.  Keyed on `i`, the LUMP index -- not on the compacted
		index sent-staticprops.  VRAD numbers sp_N.vhv by position in the lump
		and this loop skips props the dx/cpu/gpu levels rule out, so the two
		stop agreeing at the first skipped prop and every prop after it would be
		lit with its neighbour's bake.
		*/
		sent->hasbaked = false;
		sent->vhvchecked = sent->vhvforeign = false;	//FTESurf Patch 1096
		sent->vcraw = NULL;			//FTESurf Patch 259
		sent->vcrawverts = 0;
		sent->vc = NULL;
		sent->vcverts = 0;
		sent->vcgain = 1;
		//The engine's own per-vertex path (RGBPROPLIGHT) never runs for these --
		//R_CalcModelLighting returns early on light_known, which HL2_CalcModelLighting
		//always sets -- so nothing else will ever clear this pointer.  Say so here.
		ent->vertlightcolors = NULL;
		ent->vertlightbytes = NULL;
		ent->vertlightverts = 0;
		if (qrenderer != QR_NONE && hl2_lt_baked && hl2_lt_baked->ival)
		{
			if (VBSP_LoadPropBakedLight(mod, sent, (unsigned int)i, hl2_lt_baked->ival >= 2))
			{
				prv->lit_baked++;
				if (sent->vcraw)
				{
					prv->lit_vc++;			//FTESurf Patch 259
					prv->lit_vcverts += sent->vcrawverts;
				}
			}
		}
#endif

		ent->model = modfuncs->BeginSubmodelLoad(modelref[modelindex].name);
		modfuncs->AngleVectors(ent->angles, ent->axis[0], ent->axis[1], ent->axis[2]);
		VectorNegate(ent->axis[1],ent->axis[1]);

		//transforms, in case we need to recursively walk its bih
		VectorCopy(ent->axis[0], prv->staticprops[i].transform.axis[0]);
		VectorCopy(ent->axis[1], prv->staticprops[i].transform.axis[1]);
		VectorCopy(ent->axis[2], prv->staticprops[i].transform.axis[2]);
		VectorCopy(ent->origin, prv->staticprops[i].transform.origin);
		//FTESurf Patch 2150: what it is drawn at, which mover 19 collides it at; the per-axis case below overrides
		VectorSet(prv->staticprops[i].authscale, ent->scale, ent->scale, ent->scale);

		if (version >= 13)
		{
			vec3_t scale;
			const float *authored = (const float *)(prop - 3 * sizeof(float));
			int j;
			for (j = 0; j < 3; j++)
			{
				float s = LittleFloat(authored[j]);
				scale[j] = (s >= 1.0f/1024 && s <= 64)?s:1;
			}
			if (scale[0] != scale[1] || scale[0] != scale[2])
			{
				// Render matrices accept scaled basis vectors. Keep a conservative
				// scalar radius for the inexpensive distance and shadow culls.
				ent->scale = max(scale[0], max(scale[1], scale[2]));
				for (j = 0; j < 3; j++)
					VectorScale(ent->axis[j], scale[j] / ent->scale, ent->axis[j]);
				VectorCopy(scale, prv->staticprops[i].authscale);	//FTESurf Patch 2150
				vectorprops++;
			}
		}

		//Hack: special value to flag it for linking once we've loaded its model. this needs to go when we make them solid.
		//The second test is new with Patch 228: a record whose leaf range runs past
		//the end of the lump's own array would otherwise read whatever follows it.
		//It degrades to the same -2 path as an overflow, which recomputes the leaf
		//set from the bounding box once the model is up -- a safe answer, not a guess.
		if (leafcount > countof(ent->pvscache.leafnums) && leafrefidx + leafcount <= numleafrefs)
		{	//FTESurf Patch 1235: Source culls a big prop by this list. The radius box's headnode test
			//passed surf_remeanian's windows1 (138 clusters, none in the PVS) through the sky at save 18.
			unsigned int *cl = plugfuncs->GMalloc(&mod->memgroup, sizeof(*cl) * leafcount), n = 0, k;
			for (l = 0; l < leafcount; l++)
			{
				unsigned int lf = VBSP_SprpLeafRef(leafref, leafrefsize, leafrefidx + l);
				int c = (lf < (unsigned int)mod->numleafs) ? mod->leafs[lf].cluster : -1;
				if (c < 0)
					continue;
				for (k = 0; k < n && cl[k] != (unsigned int)c; k++)
					;
				if (k == n)
					cl[n++] = c;
			}
			sent->pvsclusters = cl;	//the packed slot: skipped props put it behind i (bhop_maya, what_is_this)
			sent->numpvsclusters = n;
		}
		if (leafcount > countof(ent->pvscache.leafnums) ||
			leafrefidx + leafcount > numleafrefs)
			ent->pvscache.num_leafs = -2;	//overflow. calculate it later once its loaded.
		else
		{
			ent->pvscache.areanum = -1;	//FIXME
			ent->pvscache.areanum2 = -1;
			ent->pvscache.num_leafs = leafcount;	//overflow. calculate it later once its loaded.
			for (l = 0; l < leafcount; l++)
			{
				mleaf_t *lf = mod->leafs + VBSP_SprpLeafRef(leafref, leafrefsize, leafrefidx++);
				ent->pvscache.leafnums[l]/*actually clusters*/ = lf->cluster;
				//and try to track the areas too. not quite so reliable...
				if (ent->pvscache.areanum == -1)
					ent->pvscache.areanum = lf->area;
				else
					ent->pvscache.areanum2 = lf->area;
			}
		}
		//Hack: lighting is wrong.
//		ent->light_type = ELT_UNKNOWN;
#if 0
		VectorSet(ent->light_dir, 0, 0.707, 0.707);
		VectorSet(ent->light_avg, 0.75, 0.75, 0.75);
		VectorSet(ent->light_range, 0.5, 0.5, 0.5);
#endif

		//not all props will be emitted, according to d3d levels...
		prv->numstaticprops++;
		sent++;
	}

	if (vectorprops)
		Con_DPrintf("%s: %u static props use their authored non-uniform render scale\n", mod->name, vectorprops);
	if (nolightorg)
		Con_DPrintf("%s: %u of %u static props carry no lighting origin -- lit at their own\n",
			mod->name, (unsigned)nolightorg, (unsigned)prv->numstaticprops);
	//FTESurf Patch 163.  A real print, matching the props/water/decals lines:
	//the gap between the two numbers is the only signal that a map's props are
	//falling back to the ambient cube, and that is the case worth seeing.
	if (prv->numstaticprops)
		Con_Printf("props: %u of %u lit from VRAD's baked vertex lighting (read; a bake made for another\n"
				   "       model is dropped at first light -- prop_census counts those)\n",
			(unsigned)prv->lit_baked, (unsigned)prv->numstaticprops);
	//FTESurf Patch 259.  Says the mode rather than leaving it to be inferred, and
	//states the price in the same line: this is the only allocation in the plugin
	//that scales with the map's total prop VERTEX count rather than its prop count.
	//This counts what was READ.  `prop_census` counts what a frame actually DREW
	//with, which is the number that says the feature is on.
	if (prv->lit_vc)
		Con_Printf("props: %u of those kept per-vertex (%.1f KiB, %u verts)\n",
			(unsigned)prv->lit_vc, prv->lit_vcverts*4/1024.0, (unsigned)prv->lit_vcverts);

	return true;
}
//malloc/free ISzAlloc for the LZMA one-call decoder, shared by the game-lump sub-lump decompressor
//(just below) and the top-level lump decompressor (VBSP_DecompressLumps, further down).
static void *VBSP_LzmaAlloc(ISzAllocPtr p, size_t size) { (void)p; return malloc(size); }
static void  VBSP_LzmaFree (ISzAllocPtr p, void *a)     { (void)p; free(a); }
static const ISzAlloc vbsp_lzma_alloc = { VBSP_LzmaAlloc, VBSP_LzmaFree };

//A game-lump SUB-lump can be individually LZMA-compressed (flags bit 0), which Strata (and lzma-packed
//classic maps like surf_angst) do for their static props.  Framing is the same Source 17-byte 'LZMA'
//header VBSP_DecompressLumps handles.  Returns a model-lifetime plain buffer (+ size via *outsize), or
//NULL on failure.  This is separate from VBSP_DecompressLumps, which only touches the 64 TOP-level lumps.
static qbyte *VBSP_DecompressGameSubLump(model_t *mod, qbyte *d, size_t complen, size_t *outsize)
{
	unsigned int actual, lzmasize;
	SizeT destLen, srcLen;
	ELzmaStatus status;
	SRes res;
	qbyte *out;
	if (complen < 17 || !(d[0]=='L' && d[1]=='Z' && d[2]=='M' && d[3]=='A'))
		return NULL;
	actual   = (unsigned)d[4] | ((unsigned)d[5]<<8) | ((unsigned)d[6]<<16) | ((unsigned)d[7]<<24);
	lzmasize = (unsigned)d[8] | ((unsigned)d[9]<<8) | ((unsigned)d[10]<<16) | ((unsigned)d[11]<<24);
	if ((size_t)17 + lzmasize > complen)
		return NULL;
	out = plugfuncs->GMalloc(&mod->memgroup, actual?actual:1);
	destLen = actual;
	srcLen  = lzmasize;
	res = LzmaDecode(out, &destLen, d+17, &srcLen, d+12, 5, LZMA_FINISH_END, &status, &vbsp_lzma_alloc);
	if (res != SZ_OK || destLen != actual)
		return NULL;
	*outsize = actual;
	return out;
}
/*
FTESurf Patch 231: a game-lump id printed as four raw %c's can truncate its own line.

Con_Printf in a plugin formats into a buffer and hands the result to plugfuncs->Print
as a NUL-terminated C string (plugins/plugin.c:221-231).  So a %c whose argument is
zero does not print a zero byte -- it ENDS THE STRING, and everything after it in the
format is lost: the remaining id bytes, the version, and the trailing newline.  The
next console line then continues on the same row, which is why a load reads

    Unsupported gamelump id/version maps/surf_aesthetic.bsp: 1 material(s) did not resolve:

with two unrelated messages welded together.  Four characters, always printable.
*/
static const char *VBSP_GameLumpTag(unsigned int id, char *out5)
{
	int i;
	for (i = 0; i < 4; i++)
	{
		int c = (id >> (24-i*8)) & 0xff;
		out5[i] = (c >= 32 && c < 127) ? (char)c : '.';
	}
	out5[4] = 0;
	return out5;
}

static qboolean VBSP_LoadGameLump(model_t *mod, qbyte *mod_base, vlump_t *l)
{
	size_t i;
	char tag[5];
	hlgamelumpheader_t *blob = (void*)(mod_base + l->fileofs);
	if (!l->filelen)
		return true; //missing
	if (l->filelen < sizeof(*blob) + sizeof(*blob->sl)*(blob->count-1))
		return false;	//not even enough space for the header...
	for (i = 0; i < blob->count; i++)
	{
		qbyte *sub = mod_base+blob->sl[i].ofs/*sigh - absolute file offset*/;
		size_t sublen = blob->sl[i].len;
		//FTESurf Patch 231: the table is terminated by a zero entry, whose only job is
		//to bound the length of the sub-lump before it.  Both surf_aesthetic and
		//surf_demise carry one, and every map I dumped does.  It is not an unsupported
		//game lump and reporting it as one was pure noise -- see VBSP_GameLumpTag.
		if (!blob->sl[i].id && !blob->sl[i].len)
			continue;
		if (blob->sl[i].flags & 1)	//LZMA-compressed sub-lump (Strata / lzma-packed maps)
		{
			if (sublen < 17)
				continue;	//too small for even a Source 'LZMA' header - a degenerate/empty sub-lump (e.g. Strata writes a 12-byte stub for an empty sprp). nothing to load.
			sub = VBSP_DecompressGameSubLump(mod, sub, sublen, &sublen);
			if (!sub)
			{
				Con_Printf(CON_ERROR "VBSP: gamelump %s LZMA decode failed in %s\n", VBSP_GameLumpTag(blob->sl[i].id, tag), mod->name);
				continue;
			}
		}
#define LUMPTYPE(a,b,c,d, minver, maxver) (blob->sl[i].id == (((qbyte)a<<24)|((qbyte)b<<16)|((qbyte)c<<8)|((qbyte)d<<0)) && blob->sl[i].version >= minver && blob->sl[i].version <= maxver)
		if (LUMPTYPE('s','p','r','p', 4,13))	//static props (placed by mapper); v11/v13 = Strata
			VBSP_LoadStaticProps(mod, sub, sublen, blob->sl[i].version);
		else if (LUMPTYPE('d','p','r','p', 4,4))	//detail props: grass and sprites VBSP scattered from materials
		{
#ifdef HAVE_CLIENT
			vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
			if (qrenderer != QR_NONE && sublen > 12 && !prv->detailraw)	//FTESurf Patch 1038: kept for VBSP_DetailBuild
			{
				prv->detailraw = plugfuncs->GMalloc(&mod->memgroup, sublen);
				memcpy(prv->detailraw, sub, sublen);
				prv->detailrawsize = sublen;
			}
#endif
		}
		else if (LUMPTYPE('d','p','l','t', 0,0))	//detail prop ldr lighting
			;
		else if (LUMPTYPE('d','p','l','h', 0,0))	//detail prop hdr lighting
			;
		else
			Con_Printf("Unsupported gamelump id/version %s (0x%08x) v%i in %s\n", VBSP_GameLumpTag(blob->sl[i].id, tag), (unsigned int)blob->sl[i].id, blob->sl[i].version, mod->name);
#undef LUMPTYPE
	}
	return true;
}

#ifdef HAVE_CLIENT
/*
FTESurf Patch 780: will this texture's surfaces draw the missing checker?  Not the material
census: a material can resolve with an image that does not (surf_me's walls ask for
"egypt\flat_wall_03", found only in the TF2 cache), and a missing material can still find an
image by its own name (surf_joutsenlaulu's materials/ceiling/tar).  The image's own file is a
free first answer; anything else gets one synchronous load through the real image search, as
an image of its own so the shader's queued copy is left alone.  A hit leaves that probe image
loaded until the next purge; there are a handful per map at most.
*/
static qboolean VBSP_DiffuseMissing(texture_t *tx)
{
	shader_t *sh = tx ? tx->shader : NULL;
	image_t *b, *probe;
	char name[MAX_QPATH], *c;

	//HASDIFFUSE: something samples T_GEN_DIFFUSE.  Refract/reflect shaders name their own
	//material as a base they never draw, and their normal map reads these coordinates
	//(water is excluded by TI_WARP at the caller, whatever hl2_water picked).
	if (!sh || !(sh->flags & SHADER_HASDIFFUSE) || (sh->flags & (SHADER_HASREFRACT|SHADER_HASREFLECT|SHADER_HASPORTAL)) ||
		!sh->defaulttextures || !(b = sh->defaulttextures->base) || !b->ident)
		return false;
	if (!Q_strncasecmp(tx->name, "tools/", 6) || !Q_strncasecmp(tx->name, "sky/", 4))
		return false;
	//WorldVertexTransition's $basetexture2 and UnlitTwoTexture's $texture2 (uppermap), and
	//$blendmodulatetexture (lowermap), read the same coordinates; a missing first layer
	//must not rescale a second one that draws
	if (b->status == TEX_LOADED || sh->defaulttextures->upperoverlay || sh->defaulttextures->loweroverlay)
		return false;
	//the cheap answer, in the two spellings the loader also tries: VMT bases may carry
	//backslashes ("egypt\flat_wall_03"), and a default-shader ident has no extension
	Q_strlcpy(name, b->ident, sizeof(name));
	for (c = name; *c; c++)
		if (*c == '\\')
			*c = '/';
	if (filefuncs->LocateFile(name, FSLF_IFFOUND, NULL))
		return false;
	if (!*filefuncs->GetExtension(name, NULL) && strlen(name) + 4 < sizeof(name))
	{
		Q_strlcat(name, ".vtf", sizeof(name));
		if (filefuncs->LocateFile(name, FSLF_IFFOUND, NULL))
			return false;
	}
	//Image_FindTexture dedups on IF_CLAMP|IF_PALETTIZE|IF_PREMULTIPLYALPHA and the type;
	//flipping the clamp bit is what makes this a separate image rather than the queued one.
	probe = modfuncs->GetTexture(b->ident, b->subpath,
		IF_NOWORKER|IF_NOMIPMAP|IF_NOPICMIP | (b->flags & IF_TEXTYPEMASK) | ((b->flags & IF_CLAMP) ^ IF_CLAMP),
		NULL, NULL, 0, 0, PTI_INVALID);
	return probe && probe->status == TEX_FAILED;
}

/*
FTESurf Patch 1191: texture t's image will not load; draw it as one colour, the texture's
average that VBSP copied from the VTF header into dtexdata (linear), under its lightmap.
Momentum shows that on a map whose game is not installed: surf_utopia without TF2, 14,564
of 16,966 faces.  A VMT that loaded keeps the checker: tinted solid, a translucent one
would wall off what it shows.
*/
static qboolean VBSP_MissingTint(model_t *mod, size_t t)
{
	vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
	texture_t *tx = mod->textures[t];
	shader_t *sh = tx->shader, *tsh;
	const float *refl = NULL;
	qbyte px[4*4*4], c[3];
	char name[32];
	int i;

	//Only the engine's own wall (no VMT, or one that would not parse): opaque by construction.
	//A VMT's shader is not finished here (sort is still 0), so its blending cannot be read.
	if (!sh || !sh->prog || !sh->prog->name || Q_strncasecmp(sh->prog->name, "defaultwall", 11) || strchr(tx->name, '#'))
		return false;
	for (i = 0; i < mod->numtexinfo && !refl; i++)
		if (mod->texinfo[i].texture == tx)
			refl = prv->texinfo[i].reflect;
	if (!refl)
		return false;
	for (i = 0; i < 3; i++)
	{
		if (!(refl[i] >= 0 && refl[i] <= 1))	//-1 (no texdata) and NaN too
			return false;
		c[i] = (qbyte)(255 * pow(refl[i], 1/2.2) + 0.5);	//back to the sRGB the texture's bytes were
	}
	Q_snprintfz(name, sizeof(name), "hl2tint_%02x%02x%02x", c[0], c[1], c[2]);	//no '/': the VMT census skips it
	for (i = 0; i < 16; i++)
	{
		px[i*4+0] = c[0];
		px[i*4+1] = c[1];
		px[i*4+2] = c[2];
		px[i*4+3] = 255;
	}
	tsh = modfuncs->RegisterBasicShader(mod, name, SUF_LIGHTMAP, NULL, PTI_RGBX8, 4, 4, px, NULL);
	if (!tsh)
		return false;
	Con_DPrintf("%s: %s draws its reflectivity colour %s\n", mod->name, tx->name, name+8);
	tx->shader = tsh;
	return true;
}

static void VBSP_GenerateMaterials(void *ctx, void *data, size_t a, size_t b)
{
	model_t *mod = ctx;
	const char *script;

	if (!a)
	{	//submodels share textures, so only do this if 'a' is 0 (inline index, 0 = world).
		//FTESurf Patch 1548: each world texture's reflectivity, for a VMT whose image is missing (mat_vmt.c)
		vbspinfo_t *cprv = (vbspinfo_t*)mod->meshinfo;
		// Main thread, after mounting the BSP's pakfile but before caching any fallback shaders.
		if (mapmaterials)
			mapmaterials->Mount(mod);
		Mat_VMT_MapColoursReset();
		for (a = 0; a < (size_t)mod->numtexinfo; a++)
			if (mod->texinfo[a].texture)
				Mat_VMT_MapColour(mod->texinfo[a].texture->name, cprv->texinfo[a].reflect, !!(mod->texinfo[a].flags & TI_WARP));
		for(a = 0; a < mod->numtextures; a++)
		{
			VBSP_LoadingPump();	//FTESurf Patch 1259: with Batches_Build below, 0.5 s on surf_eternity
			script = NULL;
			if (!strncmp(mod->textures[a]->name, "sky/", 4))
				script =
					"{\n"
						"sort sky\n"
						"surfaceparm nodlight\n"
						"skyparms - - -\n"
					"}\n";
			mod->textures[a]->shader = modfuncs->RegisterBasicShader(mod, mod->textures[a]->name, SUF_LIGHTMAP, script, PTI_INVALID, 0, 0, NULL, NULL);

			/*
			FTESurf build 11: WHICH MATERIALS ARE NOT LIGHTMAPPED.

			SHADER_HASLIGHTMAP decides whether Mod_LightmapAllocSurf gives this
			material's surfaces a lightmap at all (gl_model.c:3924).  A material
			whose VMT compiled to a shader without one draws at FULL TEXTURE
			BRIGHTNESS -- pale and flat, against a world the lightmap has
			darkened and tinted.  That is indistinguishable from the outside
			from a lightmap that loaded wrong, and the two want opposite fixes.

			Gated on r_texdiag rather than developer, which cfg/default.cfg
			resets to 0 after the command line is applied -- the same reasoning
			as the Q1 texture report this mirrors (gl_model.c:1895-1912).
			*/
			if (hl2_texdiag && hl2_texdiag->ival)
			{
				shader_t *sh = mod->textures[a]->shader;
				if (!sh || !(sh->flags & SHADER_HASLIGHTMAP))
					Con_Printf("[texdiag] VMT NO LIGHTMAP %-34s shader=%s\n",
						mod->textures[a]->name, sh?sh->name:"(none)");
			}
		}

		/*
		FTESurf Patch 233: THE UNDERSIDE OF THE WATER, DRAWN AS THE WATER.

		A water VMT's $bottommaterial is not a property of the water as far as the BSP
		is concerned -- VBSP copies the string into the texdata string table and gives
		the underwater faces a texinfo pointing at it, so it arrives here as an ordinary
		world material and goes missing like any other one the mapper did not ship.
		Two of the three maps reported were exactly this, and both are drawn: 325 faces
		on surf_aesthetic, 7 on surf_demise, all SURF_WARP, none SURF_NODRAW.

		mat_vmt.c kept the link this time (VMT_BottomRecord), so the material that
		DEFINES the underside is available by name.  Registering the parent's name here
		hands this texture the SAME shader object the water surfaces got -- RegisterBasicShader
		dedups on name, and both texinfos carry SURF_WARP so the #WARP argument matches on
		both sides.  No new shader path, and the result is what $bottommaterial means.

		A SECOND PASS rather than doing it inline above, because inline would depend on the
		parent's texdata entry preceding the bottom material's.  It does on both maps -- VBSP
		appends bottom materials last, index 54 of 55 and 25 of 26 -- but nothing guarantees
		it, and this walks a list that is 26 to 55 entries long.

		Gated on the census, not on the table: a map that DOES ship its bottom material has
		a link here too, and must keep the material it shipped.
		*/
		if (!hl2_bottommaterial || hl2_bottommaterial->ival)
		{
			size_t t;
			for (t = 0; t < mod->numtextures; t++)
			{
				char base[MAX_QPATH], stem[MAX_QPATH], want[MAX_QPATH];
				const char *parent, *hash, *miss = NULL;
				shader_t *sh;
				size_t l;

				hash = strchr(mod->textures[t]->name, '#');
				l = hash ? (size_t)(hash - mod->textures[t]->name) : strlen(mod->textures[t]->name);
				if (l >= sizeof(base))
					continue;
				memcpy(base, mod->textures[t]->name, l);
				base[l] = 0;

				parent = Mat_VMT_BottomParent(base);
				if (!parent)
					continue;

				/*
				The census does not necessarily hold the name the texdata table holds.  P231
				stopped counting names that carry a foreign extension, because R_LoadShader
				probes such a name twice and only the stripped probe can succeed -- so
				surf_demise's "...water_tar_beneath.vmf" is recorded as "...water_tar_beneath".
				Ask for both spellings, and forget whichever one is actually there.
				*/
				if (Mat_VMT_CensusMissing(base))
					miss = base;
				else
				{
					char *dot, *sl;
					Q_strlcpy(stem, base, sizeof(stem));
					sl = strrchr(stem, '/');
					dot = strrchr(sl?sl:stem, '.');
					if (dot && Q_strcasecmp(dot, ".vmt"))
					{
						*dot = 0;
						if (Mat_VMT_CensusMissing(stem))
							miss = stem;
					}
				}
				if (!miss)
					continue;	//the map shipped its bottom material after all; keep what it shipped

				Q_snprintfz(want, sizeof(want), "%s%s", parent, hash?hash:"");
				sh = modfuncs->RegisterBasicShader(mod, want, SUF_LIGHTMAP, NULL, PTI_INVALID, 0, 0, NULL, NULL);
				if (!sh)
					continue;	//nothing forgotten: the warning must still name it
				mod->textures[t]->shader = sh;
				Mat_VMT_CensusForget(miss);
				Con_DPrintf("%s: %s is the underside of %s; drawing it as that\n",
					mod->name, base, parent);
			}
		}

		/*
		FTESurf Patch 780: a face whose diffuse image will not load draws the 2x2
		missing checker (T_GEN_DIFFUSE's fallback) through ITS texinfo, which is scaled
		for the absent texture -- a 1024 texture at 0.25 gave 128-unit squares.  Decided
		here because VBSP_BuildSurfMesh runs from Batches_Build below.  See
		VBSP_DiffuseMissing for why the material census cannot decide it.
		Patch 1191: one the engine's default wall draws (no VMT) takes its reflectivity
		colour instead (VBSP_MissingTint); only the rest keep the checker.
		*/
		{
			vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
			float grid = hl2_missinggrid ? hl2_missinggrid->value : 32;
			qboolean tint = !hl2_missingtint || hl2_missingtint->ival;
			qbyte *miss = (grid > 0 || tint) && mod->numtextures ? plugfuncs->Malloc(mod->numtextures) : NULL;
			size_t t, npat = 0;
			for (t = 0; miss && t < (size_t)mod->numtextures; t++)
			{
				miss[t] = VBSP_DiffuseMissing(mod->textures[t]);
				if (miss[t] && tint && VBSP_MissingTint(mod, t))
					miss[t] = 0;
			}
			for (t = 0; t < (size_t)mod->numtexinfo; t++)
			{	//FTESurf Patch 1824: mat_vmt.c drew this missing texture as a relief pattern (VMT_MissPatternImage)
				texture_t *tx = mod->texinfo[t].texture;
				shader_t *psh = tx ? tx->shader : NULL;
				image_t *pb = psh && psh->defaulttextures ? psh->defaulttextures->base : NULL;
				prv->texinfo[t].misspattern = 0;
				if (pb && pb->ident && !Q_strncasecmp(pb->ident, "gfx/misspattern/", 16) && !(mod->texinfo[t].flags & TI_WARP))
				{
					prv->texinfo[t].misspattern = hl2_missingpattern_size ? bound(16, hl2_missingpattern_size->value, 4096) : 256;
					npat++;
				}
			}
			if (npat)
				Con_DPrintf("%s: %u texinfos map a relief pattern in their plane, %g units a tile\n", mod->name, (unsigned)npat,
					hl2_missingpattern_size ? bound(16, hl2_missingpattern_size->value, 4096) : 256);
			for (t = 0; t < (size_t)mod->numtexinfo; t++)
			{
				size_t k;
				prv->texinfo[t].missingtile = 0;
				if (grid <= 0 || (mod->texinfo[t].flags & TI_WARP))
					continue;	//water: its ripple normal map shares these coordinates
				for (k = 0; miss && k < (size_t)mod->numtextures; k++)
					if (mod->textures[k] == mod->texinfo[t].texture)
						break;
				if (!miss || k == (size_t)mod->numtextures || !miss[k])
					continue;
				prv->texinfo[t].missingtile = grid*2;	//the image is two squares across
			}
			if (miss)
			{
				for (t = 0; t < (size_t)mod->numtextures; t++)
					if (miss[t] && grid > 0)
						Con_DPrintf("%s: %s draws the missing checker, %g units a square\n", mod->name, mod->textures[t]->name, grid);
				plugfuncs->Free(miss);
			}
		}
	}
	modfuncs->Batches_Build(mod, data);
	if (data)
		plugfuncs->Free(data);
}
#endif

/*
==================
CM_InlineModel
==================
*/
static cmodel_t	*VBSP_InlineModel (model_t *model, char *name)
{
	vbspinfo_t	*prv = (vbspinfo_t*)model->meshinfo;
	int		num;

	if (!name)
		Host_Error("Bad model\n");
	else if (name[0] != '*')
		Host_Error("Bad model\n");

	num = atoi (name+1);

	if (num < 1 || num >= prv->numcmodels)
		Host_Error ("CM_InlineModel: bad number");

	return &prv->cmodels[num];
}

static int VBSP_NumInlineModels (model_t *model)
{
	vbspinfo_t	*prv = (vbspinfo_t*)model->meshinfo;
	return prv->numcmodels;
}

static int VBSP_LeafContents (model_t *model, int leafnum)
{
	if (leafnum < 0 || leafnum >= model->numleafs)
		Host_Error ("CM_LeafContents: bad number");
	return model->leafs[leafnum].contents;
}

static int VBSP_LeafCluster (model_t *model, int leafnum)
{
	if (leafnum < 0 || leafnum >= model->numleafs)
		Host_Error ("CM_LeafCluster: bad number");
	return model->leafs[leafnum].cluster;
}

static int VBSP_LeafArea (model_t *model, int leafnum)
{
	if (leafnum < 0 || leafnum >= model->numleafs)
		Host_Error ("CM_LeafArea: bad number");
	return model->leafs[leafnum].area;
}

//=======================================================================

/*
==================
CM_PointLeafnum_r

==================
*/
static int VBSP_PointLeafnum_r (model_t *mod, const vec3_t p, int num)
{
	float		d;
	mnode_t		*node;
	mplane_t	*plane;

	while (num >= 0)
	{
		node = mod->nodes + num;
		plane = node->plane;

		if (plane->type < 3)
			d = p[plane->type] - plane->dist;
		else
			d = DotProduct (plane->normal, p) - plane->dist;
		if (d < 0)
			num = node->childnum[1];
		else
			num = node->childnum[0];
	}

	return -1 - num;
}

static int VBSP_PointLeafnum (model_t *mod, const vec3_t p)
{
	if (mod->loadstate != MLS_LOADED)
		return 0;		// sound may call this without map loaded
	return VBSP_PointLeafnum_r (mod, p, 0);
}

/*
FTESurf Patch 152: does this point sit in a leaf that carries an ambient cube.

"Is there lighting data here" is a different question from "is it dark here",
and the prop lighting path needs the first one -- see the note at its call site.
Returns false before the model is loaded, because PointLeafnum answers 0 (the
solid leaf) unconditionally until then and a caller would be told "no ambient"
about the whole map.
*/
static qboolean VBSP_LeafHasAmbient (model_t *mod, const vec3_t p)
{
	vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
	int leafnum;
	if (!prv || !prv->leaflight || mod->loadstate != MLS_LOADED)
		return false;
	leafnum = VBSP_PointLeafnum(mod, p);
	if (leafnum <= 0 || leafnum >= (int)mod->numleafs)
		return false;
	return prv->leaflight[leafnum].count != 0;
}

/*
FTESurf Patch 780: where a static prop is lit from.  Source takes the map's lighting
origin when the prop carries one, else the model's $illumposition through the prop's
transform (R_ComputeLightingOrigin), which studiomdl defaults to the hull centre.  The
origin alone was wrong for any model built off-centre: surf_not_so_sinister's ramp10
has its origin at the bottom corner and its illumposition 1000 units up the ramp.
Each candidate must sit in a leaf with an ambient cube; the origin stays the last word.
*/
static void VBSP_PropSamplePoint(model_t *mod, const struct staticprop_s *sent, vec3_t out)
{
	const entity_t *ent = &sent->ent;
	const galiasinfo_t *g;

	if (sent->authoredlight && VBSP_LeafHasAmbient(mod, sent->lightorg))
	{
		VectorCopy(sent->lightorg, out);
		return;
	}
	g = (hl2_lt_illumpos && hl2_lt_illumpos->ival && ent->model && ent->model->loadstate == MLS_LOADED && ent->model->type == mod_alias) ?
		(const galiasinfo_t*)ent->model->meshinfo : NULL;
	if (g && g->hasillum &&
		fabs(g->illumposition[0]) < 65536 && fabs(g->illumposition[1]) < 65536 && fabs(g->illumposition[2]) < 65536)
	{
		vec3_t p;
		float s = ent->scale ? ent->scale : 1;
		VectorMA(ent->origin, g->illumposition[0]*s, ent->axis[0], p);
		VectorMA(p, g->illumposition[1]*s, ent->axis[1], p);
		VectorMA(p, g->illumposition[2]*s, ent->axis[2], p);
		if (VBSP_LeafHasAmbient(mod, p))
		{
			VectorCopy(p, out);
			return;
		}
	}
	VectorCopy(ent->origin, out);
}

static int VBSP_PointCluster (model_t *mod, const vec3_t p, int *area)
{
	int leaf;
	if (mod->loadstate != MLS_LOADED)
		return 0;		// sound may call this without map loaded

	leaf = VBSP_PointLeafnum_r (mod, p, 0);
	if (area)
		*area = VBSP_LeafArea(mod, leaf);
	return VBSP_LeafCluster(mod, leaf);
}

static unsigned int VBSP_PointContents (model_t *mod, const vec3_t axis[3], const vec3_t p)
{
	vec3_t np;
	if (mod->loadstate != MLS_LOADED)
		return 0;

	if (axis)
	{
		np[0] = DotProduct(p, axis[0]);
		np[1] = DotProduct(p, axis[1]);
		np[2] = DotProduct(p, axis[2]);
		p = np;
	}

	return VBSP_LeafContents(mod, VBSP_PointLeafnum_r (mod, p, 0));
}

/*
=============
CM_BoxLeafnums

Fills in a list of all the leafs touched
=============
*/
static int		leaf_count, leaf_maxcount;
static int		*leaf_list;
static const float	*leaf_mins, *leaf_maxs;
static int		leaf_topnode;

static void VBSP_BoxLeafnums_r (model_t *mod, int nodenum)
{
	mplane_t	*plane;
	mnode_t		*node;
	int		s;

	while (1)
	{
		if (leaf_count >= leaf_maxcount)
			return;	//FTESurf Patch 1698: full; the rest of a map-sized box's walk changed nothing (leaf_topnode is set by now)
		if (nodenum < 0)
		{
			leaf_list[leaf_count++] = -1 - nodenum;
			return;
		}

		node = &mod->nodes[nodenum];
		plane = node->plane;
//		s = BoxOnPlaneSide (leaf_mins, leaf_maxs, plane);
		s = BOX_ON_PLANE_SIDE(leaf_mins, leaf_maxs, plane);
		if (s == 1)
			nodenum = node->childnum[0];
		else if (s == 2)
			nodenum = node->childnum[1];
		else
		{	// go down both
			if (leaf_topnode == -1)
				leaf_topnode = nodenum;
			VBSP_BoxLeafnums_r (mod, node->childnum[0]);
			nodenum = node->childnum[1];
		}

	}
}

static int	VBSP_BoxLeafnums_headnode (model_t *mod, const vec3_t mins, const vec3_t maxs, int *list, int listsize, int headnode, int *topnode)
{
	leaf_list = list;
	leaf_count = 0;
	leaf_maxcount = listsize;
	leaf_mins = mins;
	leaf_maxs = maxs;

	leaf_topnode = -1;

	VBSP_BoxLeafnums_r (mod, headnode);

	if (topnode)
		*topnode = leaf_topnode;

	return leaf_count;
}

static int	VBSP_BoxLeafnums (model_t *mod, const vec3_t mins, const vec3_t maxs, int *list, int listsize, int *topnode)
{
	return VBSP_BoxLeafnums_headnode (mod, mins, maxs, list,
		listsize, mod->hulls[0].firstclipnode, topnode);
}

static void VBSP_FindTouchedLeafs(model_t *model, struct pvscache_s *ent, const float *mins, const float *maxs)
{
#define MAX_TOTAL_ENT_LEAFS		128
	int			leafs[MAX_TOTAL_ENT_LEAFS];
	int			clusters[MAX_TOTAL_ENT_LEAFS];
	int num_leafs;
	int			topnode;
	int i, j;
	int			area;
	unsigned int nareas = 0;	//FTESurf Patch 257: distinct REAL areas this box touched
	/*
	FTESurf Patch 257 -- THE SENTINEL WAS THE WRONG ONE, AND IT ONLY SHOWS ON AN
	ENTITY BIG ENOUGH TO REACH OUTSIDE THE MAP.

	This was `int nullarea = -1;` while VBSP_EdictInFatPVS -- the only consumer of
	what this function writes -- uses `int nullarea = 0;`.  Producer and consumer
	disagreed about which value means "no area", so area 0 was recorded here as a
	real area and then read there as "entity is fully outside the world, invisible
	to all".

	FTE's own Q2 BSP code does not have this bug, and the diff says why: it derives
	the sentinel from the format in BOTH functions --

	    engine/common/gl_q2bsp.c:7232  int nullarea = (mod->fromgame == fg_quake2)?0:-1;
	    engine/common/gl_q2bsp.c:7282  int nullarea = (model->fromgame == fg_quake2)?0:-1;

	-- so the two can never drift apart.  This plugin forked both functions and
	hardcoded each side to a different constant.  VBSP is Quake2-derived (areas,
	areaportals and clusters are all Q2 semantics, and VBSP numbers real areas from
	1 with 0 reserved for solid), so 0 is correct on both sides.

	MEASURED, surf_garden prop 170 (models/surfgarden/s3hedge2.mdl), the missing
	stage-3 hedge, via `prop_census 170`:

	    verdict last frame : PVS culled -- rejected by the area walk
	    area               : areanum 0, areanum2 9, headnode 0

	The query box is origin +/- model->radius = +/-2451 around (-12656, 6640, 2984),
	so it reaches z 533 while the world floor is z 2304.  It therefore touched solid
	leaves OUTSIDE the map, whose area is 0.  That 0 took slot 1, an unrelated
	distant region took slot 2 as area 9, and the area the prop actually occupies
	never got a slot at all -- so the walk found nothing connected to the viewer and
	culled it.  headnode 0 is the tree root, i.e. the headnode test would have
	passed; the area walk killed it first.

	Only two props on that map reach here (leafcount 43 and 68 against
	MAX_ENT_LEAFS 32), which is exactly the reported symptom: the hedge is missing
	on stages 3 and 10 and present on every other stage.

	Skipping area 0 can only REMOVE spurious culls, never add them: an entity that
	touches no real area at all still ends with areanum == areanum2 == 0, and the
	consumer rejects that identically to the old (0, -1) pair.
	*/
	int nullarea = 0;

	//ent->num_leafs == q2's ent->num_clusters
	ent->num_leafs = 0;
	ent->areanum = nullarea;
	ent->areanum2 = nullarea;

	if (!mins || !maxs)
		return;

	//get all leafs, including solids
	num_leafs = VBSP_BoxLeafnums (model, mins, maxs,
		leafs, MAX_TOTAL_ENT_LEAFS, &topnode);

	// set areas
	for (i=0 ; i<num_leafs ; i++)
	{
		clusters[i] = VBSP_LeafCluster (model, leafs[i]);
		area = VBSP_LeafArea (model, leafs[i]);
		if (area != nullarea)
		{	// doors may legally straggle two areas,
			// but nothing should ever need more than that
			if (ent->areanum != nullarea && ent->areanum != area)
			{
				if (ent->areanum2 != area)
					nareas++;		//FTESurf Patch 257, see below
				ent->areanum2 = area;
			}
			else
			{
				if (ent->areanum != area)
					nareas++;
				ent->areanum = area;
			}
		}
	}
	/*
	FTESurf Patch 257: how many distinct real areas this box actually spanned.

	Two slots is Quake2's assumption -- "doors may legally straddle two areas, but
	nothing should ever need more than that" -- and it holds for a door.  It does
	not obviously hold for a static prop queried with an origin +/- radius box,
	which for surf_garden's stage-3 hedge is 4902 units on a side against a model
	that is 1998 x 3308 x 769.  If a box spans three or more areas the record is
	lossy and the entity can still be wrongly culled from the third.

	Published rather than acted on: the sentinel fix above is the measured defect,
	and this is the instrument that says whether it was sufficient.  `prop_census`
	prints it, so a prop that is STILL culled by the area walk will say so with the
	count that explains why.  Nothing is decided on a guess.
	*/
	vbsp_lasttouch_nareas = nareas;

	if (num_leafs >= MAX_TOTAL_ENT_LEAFS)
	{	// assume we missed some leafs, and mark by headnode
		ent->num_leafs = -1;
		ent->headnode = topnode;
	}
	else
	{
		ent->num_leafs = 0;
		for (i=0 ; i<num_leafs ; i++)
		{
			if (clusters[i] == -1)
				continue;		// not a visible leaf
			for (j=0 ; j<i ; j++)
				if (clusters[j] == clusters[i])
					break;
			if (j == i)
			{
				if (ent->num_leafs == MAX_ENT_LEAFS)
				{	// assume we missed some leafs, and mark by headnode
					ent->num_leafs = -1;
					ent->headnode = topnode;
					break;
				}

				ent->leafnums[ent->num_leafs++] = clusters[i];
			}
		}
	}
}

/*
===============================================================================

BOX TRACING

===============================================================================
*/

/*
==================
VBSP_AddBrushBevels			FTESurf Patch 318

The brush edge bevels the map was compiled without, and that BIH_ClipBoxToBrush
has therefore never had.

THE DEFECT.  Sweeping an AABB against a convex brush is a point query against
the Minkowski sum of the two.  That sum's faces are: the brush's own face
planes, the six box face planes, and ONE PLANE PER PAIRING of a brush edge with
a box edge direction.  BIH_ClipBoxToBrush builds the first group (the brush's
sides) and the second (the `if (tr->shape)` axial block against absmins/absmaxs)
and has never had the third.  What is left is a strict SUPERSET of the true sum,
bulging outward along every slanted edge -- the same defect, on the same
argument, that Patch 258 fixed for triangles with BIH_TriangleBevels.  The brush
path was not touched then.

Quake 2 and Source both know this, and both solve it at COMPILE time: qbsp3 and
VBSP's AddBrushBevels (utils/vbsp/map.cpp:501 in the Momentum tree) append the
missing planes to the brush as extra sides, so the runtime clipper needs no
adjacency information.  The runtime is therefore only ever as correct as the
compile was -- and a map can simply not have them.

WHAT IT COST, measured.  surf_boreas brush 170 is a PLAYERCLIP|DETAIL wedge at
the foot of the lock-11 ramp: 7 real faces plus 5 axial bevels, twelve sides,
and NO edge bevels.  It has a 51-degree top face meeting two 45-degree vertical
faces, so the bulge is enormous.  Riding the ramp at 11494.4 -13173.5 2575.9 the
clipper reports the player 0.107 units INSIDE it and stops them dead on side
1509, whose normal is (-0.707 -0.707 0) -- z of zero, so not a surface you slide
along, a wall.  An exact separating-axis test over the brush's 38 hull vertices
puts the player 10.5 units CLEAR of it.  The wall is not there.  It is a phantom
that persists for about 24 units of travel, and the first REAL contact, further
in, is against the top face, whose normal z of 0.625 is a surface you surf.

Running VBSP's own algorithm offline over that brush produces the planes it
should have carried -- chiefly (0 0.870 0.492) and (-0.870 0 0.492) -- and with
them the clipper agrees with the exact test to within 0.004 units at every
sample along the approach.  So this is not a new heuristic; it is the missing
half of a construction Source already specifies, run at load instead of at
compile because we cannot recompile other people's maps.

WHY IT IS SAFE, which is the part that matters.  Every candidate here must pass
the same test VBSP applies: it is kept only if EVERY vertex of the hull is
behind it.  A plane that supports the hull cannot cut solid out of it, so this
can only ever SHRINK the swept volume toward the true Minkowski sum, never below
it.  Falling through the world is the failure mode to fear, and the support test
rules it out by construction rather than by sampling.

Two deliberate departures from VBSP:
  - VBSP walks only sides 6..n (its axial pass swaps the axial planes to the
    front first).  We walk every side.  Extra candidates still have to pass the
    support test, so this can only add planes that were always valid, and it
    does not depend on our side order matching VBSP's.
  - VBSP skips axial EDGES, and so do we: an axial edge's bevels are the axial
    planes, which BIH_ClipBoxToBrush already applies at runtime from
    absmins/absmaxs.  Generating them again would be pure cost.

A brush that runs out of room is left exactly as it was -- correct-as-before
rather than half-beveled, since a partial set is still a superset and the
counters say it happened.  The first caps tried here (512 winding points, 96
bevels) were hit on five of the first six maps swept, which is a cap too tight
and not a map being strange; these are sized so the sweep reports zero.  The
buffers are heap, not stack: 4096 vecV_t is 64K and models can load on worker
threads, which is the crash com_mesh.c:3310 is about.
==================
*/
#define VBSP_MAXBRUSHSIDES	256		/*the existing planes[] cap in FinalizeBrush*/
#define VBSP_MAXWINDVERTS	4096	/*total winding points over one brush*/
#define VBSP_MAXBEVELS		512		/*extra sides one brush may gain*/

static qboolean VBSP_PlaneKnown (const vec4_t *list, int count, const vec3_t normal, float dist)
{
	int i;
	for (i = 0; i < count; i++)
		if (fabs(list[i][0]-normal[0]) < 0.01 && fabs(list[i][1]-normal[1]) < 0.01 &&
		    fabs(list[i][2]-normal[2]) < 0.01 && fabs(list[i][3]-dist)   < 0.01)
			return true;
	return false;
}

/*FTESurf Patch 1748: planes may be given relative to ofs (the windings then come out relative to it too); the
  bevels are stored absolute. stats: count into Patch 318's figures (the origin-frame pass only).*/
/*FTESurf Patch 2778: finding them is most of a map's brush work and reads only the brush, so VBSP_LoadBrushes does it on
  several cores; VBSP_GiveBevels then allocates, on the loading thread and in the brushes' order.*/
typedef struct
{
	vec4_t *planes;		//malloc'd, NULL without any
	int num;
	qboolean full;		//ran out of room: none kept
} vbsp_bevels_t;
typedef struct
{
	vecV_t	wverts[VBSP_MAXWINDVERTS];
	vec4_t	bevels[VBSP_MAXBEVELS];
} vbsp_bevelwork_t;
static void VBSP_FindBevels (const q2cbrush_t *brush, vec4_t *planes, vbsp_bevels_t *out, vbsp_bevelwork_t *work)
{
	vecV_t		   *wverts = work->wverts;
	int				wfirst[VBSP_MAXBRUSHSIDES], wcount[VBSP_MAXBRUSHSIDES];
	vec4_t		   *bevels = work->bevels;
	int				numbevels = 0, nverts = 0;
	int				i, j, k, a, dir, v;
	vec3_t			edge, axis, normal;
	float			dist, len;

	out->planes = NULL;
	out->num = 0;
	out->full = false;

	/*windings first.  The edge walk needs each face's own ring and the support
	  test needs every point on the hull, and both come from the same pass. */
	for (i = 0; i < brush->numsides; i++)
	{
		wfirst[i] = nverts;
		wcount[i] = modfuncs->ClipPlaneToBrush(wverts+nverts, VBSP_MAXWINDVERTS-nverts,
		                                       planes, sizeof(planes[0]), brush->numsides, planes[i]);
		nverts += wcount[i];
		if (nverts >= VBSP_MAXWINDVERTS)
		{	/*no room to be sure the support test sees the whole hull, and a
			  support test that cannot see every point is not a support test. */
			out->full = true;
			return;
		}
	}

	for (i = 0; i < brush->numsides; i++)
	{
		for (j = 0; j < wcount[i]; j++)
		{
			k = (j+1) % wcount[i];
			VectorSubtract (wverts[wfirst[i]+j], wverts[wfirst[i]+k], edge);
			len = VectorLength (edge);
			if (len < 0.5)
				continue;
			VectorScale (edge, 1/len, edge);
			for (a = 0; a < 3; a++)
			{	/*snap, so a hair off axial still reads as axial*/
				if (fabs(edge[a] - 1) < 0.001)	edge[a] =  1;
				if (fabs(edge[a] + 1) < 0.001)	edge[a] = -1;
				if (fabs(edge[a])     < 0.001)	edge[a] =  0;
			}
			if (edge[0] == 1 || edge[0] == -1 ||
			    edge[1] == 1 || edge[1] == -1 ||
			    edge[2] == 1 || edge[2] == -1)
				continue;	/*axial edge -- the runtime axial block already has these*/

			for (a = 0; a < 3; a++)
			for (dir = -1; dir <= 1; dir += 2)
			{
				VectorClear (axis);
				axis[a] = dir;
				CrossProduct (edge, axis, normal);
				if (VectorNormalize (normal) < 0.5)
					continue;	/*edge parallel to this axis; there is no such face*/
				dist = DotProduct (wverts[wfirst[i]+j], normal);

				if (VBSP_PlaneKnown (planes, brush->numsides, normal, dist))
					continue;
				if (VBSP_PlaneKnown (bevels, numbevels, normal, dist))
					continue;

				/*THE SUPPORT TEST.  Every point on the hull must be behind it.*/
				for (v = 0; v < nverts; v++)
					if (DotProduct (wverts[v], normal) - dist > 0.1)
						break;
				if (v != nverts)
					continue;	/*it cuts the brush -- not part of the outer hull*/

				if (numbevels == VBSP_MAXBEVELS)
				{
					out->full = true;
					return;	/*all or nothing; a partial set is still a superset*/
				}
				VectorCopy (normal, bevels[numbevels]);
				bevels[numbevels][3] = dist;
				numbevels++;
			}
		}
	}

	if (!numbevels || !(out->planes = plugfuncs->Malloc(sizeof(*bevels)*numbevels)))
		return;
	memcpy(out->planes, bevels, sizeof(*bevels)*numbevels);
	out->num = numbevels;
}
static void VBSP_GiveBevels (model_t *mod, q2cbrush_t *brush, vbsp_bevels_t *found, const vec3_t ofs, qboolean stats)
{
	vec4_t		   *bevels = found->planes;
	int				numbevels = found->num, i;
	q2cbrushside_t *nside;
	mplane_t	   *nplane;

	if (stats && found->full)
		vbsp_stat_bevelfull++;
	if (!numbevels)
		return;

	/*brushside[] points into the shared lump array, so the brush cannot grow in
	  place -- give this one its own.  Planes likewise: the lump's are shared. */
	nside  = plugfuncs->GMalloc(&mod->memgroup, sizeof(*nside)  * (brush->numsides + numbevels));
	nplane = plugfuncs->GMalloc(&mod->memgroup, sizeof(*nplane) * numbevels);
	if (!nside || !nplane)
		goto done;
	memcpy (nside, brush->brushside, sizeof(*nside) * brush->numsides);

	for (i = 0; i < numbevels; i++)
	{
		VectorCopy (bevels[i], nplane[i].normal);
		nplane[i].dist = bevels[i][3] + DotProduct(bevels[i], ofs);	//Patch 1748: back from the brush's frame
		/*A bevel is non-axial by construction (an axial one would have been the
		  edge's own axis and was skipped), so PLANE_ANYX is right -- and giving
		  it a type < 3 it does not have would make PlaneDiff read one component
		  in place of the dot product.  signbits still has to be honest. */
		nplane[i].type = 3;
		nplane[i].signbits = (nplane[i].normal[0] < 0 ? 1 : 0) |
		                     (nplane[i].normal[1] < 0 ? 2 : 0) |
		                     (nplane[i].normal[2] < 0 ? 4 : 0);

		nside[brush->numsides+i].plane   = &nplane[i];
		/*BIH_ClipBoxToBrush dereferences leadside->surface->c for the trace's
		  surface, so this may not be NULL.  A bevel is not a real face and has
		  no texture of its own; borrowing side 0's is what VBSP does too. */
		nside[brush->numsides+i].surface = brush->brushside[0].surface;
	}

	brush->brushside = nside;
	brush->numsides += numbevels;
	if (stats)
	{
		vbsp_stat_bevelbrushes++;
		vbsp_stat_bevelplanes += numbevels;
	}
done:
	plugfuncs->Free(bevels);
	found->planes = NULL;
}

/*FTESurf Patch 1748: Fragment_ClipPlaneToBrush starts each face from a quad 32767 either side of the plane's point
  nearest the ORIGIN. Strata maps reach 50000+ (bhop_canals), so a far brush's windings come out cut at that quad's
  edge: its hull is wrong, and Patch 318's support test then passes bevel planes that cut the real brush (bhop_canals
  brush 1903 traced as empty; players fell through the canal banks). A brush with all six axial planes (vbsp emits
  them on every brush) is rebuilt with its planes taken about its own centre, so the quad covers it. Kept beside the
  original in a BIH_BRUSHPAIR leaf: a Source mover below 16 still traces the old sides, so recorded runs verify.*/
static qboolean VBSP_FarBrush(const q2cbrushside_t *sides, int numsides, vec4_t *sp, vec3_t mins, vec3_t maxs, vec3_t c, qboolean *bevels)
{	//FTESurf Patch 2778: whether it is one, its planes about its own centre, and whether that frame gives bevels
	vec3_t corner;
	int i, k, axes = 0;
	qboolean far = false;

	if (numsides > VBSP_MAXBRUSHSIDES || (hl2_brushbevels && !hl2_brushbevels->ival))
		return false;
	for (i = 0; i < numsides; i++)
	{
		const mplane_t *pl = sides[i].plane;
		for (k = 0; k < 3; k++)
		{
			if (pl->normal[k] == 1)		{ maxs[k] = pl->dist; axes |= 1<<(k*2); }
			else if (pl->normal[k] == -1)	{ mins[k] = -pl->dist; axes |= 2<<(k*2); }
		}
	}
	if (axes != 63)
		return false;
	for (i = 0; i < 8; i++)
	{	/*a corner within 32000 of the origin keeps every face inside every quad (the in-plane part of a point is no
		  longer than the point), so near brushes -- every brush on a classic Source map -- are left exactly as they were*/
		for (k = 0; k < 3; k++)
			corner[k] = (i & (1<<k)) ? maxs[k] : mins[k];
		if (DotProduct(corner, corner) > 32000.0f*32000.0f)
			far = true;
	}
	if (!far)
		return false;
	VectorAvg(mins, maxs, c);
	for (i = 0; i < numsides; i++)
	{
		VectorCopy(sides[i].plane->normal, sp[i]);
		sp[i][3] = sides[i].plane->dist - DotProduct(sides[i].plane->normal, c);
	}
	VectorSubtract(maxs, c, corner);
	*bevels = DotProduct(corner, corner) <= 32000.0f*32000.0f;	//else even its own frame cuts the windings: no bevels (pre-318)
	return true;
}
static q2cbrush_t *VBSP_FarBrushFix(model_t *mod, const q2cbrush_t *brush, q2cbrushside_t *sides, int numsides, vbsp_bevels_t *found)
{
	vec3_t mins, maxs, c;
	vec4_t sp[VBSP_MAXBRUSHSIDES];
	qboolean bevels;
	q2cbrush_t *fix;

	if (!VBSP_FarBrush(sides, numsides, sp, mins, maxs, c, &bevels))
		return NULL;
	fix = plugfuncs->GMalloc(&mod->memgroup, sizeof(*fix));
	if (!fix)
		return NULL;
	*fix = *brush;
	fix->brushside = sides;
	fix->numsides = numsides;
	VectorCopy(mins, fix->absmins);		/*exact: the axial planes bound a Source brush*/
	VectorCopy(maxs, fix->absmaxs);
	VBSP_GiveBevels(mod, fix, found, c, false);	//none if its own frame gives none
	return fix;
}

//FTESurf Patch 1748: the leaf for prv->brushes[idx], paired with its farfix if it has one
static void VBSP_BrushLeaf(vbspinfo_t *prv, struct bihleaf_s *l, size_t idx)
{
	if (prv->brushfarfix && prv->brushfarfix[idx])
	{
		l->type = BIH_BRUSHPAIR;
		l->data.brushpair.old = &prv->brushes[idx];
		l->data.brushpair.farfix = prv->brushfarfix[idx];
	}
	else
	{
		l->type = BIH_BRUSH;
		l->data.brush = &prv->brushes[idx];
	}
}

static void VBSP_FinalizeBrush(q2cbrush_t *brush, vbsp_bevels_t *found, vbsp_bevelwork_t *work)
{
	vecV_t verts[256];
	vec4_t planes[VBSP_MAXBRUSHSIDES];
	int i, j;
	ClearBounds(brush->absmins, brush->absmaxs);
	if (brush->numsides > VBSP_MAXBRUSHSIDES)
		return;
	for (i = 0; i < brush->numsides; i++)
	{
		VectorCopy(brush->brushside[i].plane->normal, planes[i]);
		planes[i][3] = brush->brushside[i].plane->dist;
	}
	for (i = 0; i < brush->numsides; i++)
	{
		//most brushes are axial, which can save some a little loadtime
		if (planes[i][0] == 1)
			brush->absmaxs[0] = planes[i][3];
		else if (planes[i][1] == 1)
			brush->absmaxs[1] = planes[i][3];
		else if (planes[i][2] == 1)
			brush->absmaxs[2] = planes[i][3];
		else if (planes[i][0] == -1)
			brush->absmins[0] = -planes[i][3];
		else if (planes[i][1] == -1)
			brush->absmins[1] = -planes[i][3];
		else if (planes[i][2] == -1)
			brush->absmins[2] = -planes[i][3];
		else
		{
			j = modfuncs->ClipPlaneToBrush(verts, countof(verts), planes, sizeof(planes[0]), brush->numsides, planes[i]);
			while (j-- > 0)
				AddPointToBounds(verts[j], brush->absmins, brush->absmaxs);
		}
	}

	/*Patch 318.  After the bounds, because the runtime axial block reads
	  absmins/absmaxs and those must describe the brush, not the beveled side
	  list -- the bevels support the same hull, so the bounds do not change. */
	if (work)
		VBSP_FindBevels(brush, planes, found, work);
}
static void QDECL VBSP_FinalizeBrushes(void *ctx, int worker, int idx)
{
	vbsp_brushjob_t *job = ctx;
	vbsp_bevels_t *found = job->found;
	vbsp_bevelwork_t *work = job->want ? plugfuncs->Malloc(sizeof(*work)) : NULL;
	int i = idx*BRUSHJOB_COUNT, end = min(i+BRUSHJOB_COUNT, job->count);
	for (; i < end; i++)
	{
		q2cbrush_t *brush = &job->brushes[i];
		vec4_t sp[VBSP_MAXBRUSHSIDES];
		vec3_t mins, maxs, c;
		qboolean bevels;
		VBSP_FinalizeBrush(brush, &found[i*2], work);
		if (job->far && work && VBSP_FarBrush(brush->brushside, brush->numsides, sp, mins, maxs, c, &bevels) && bevels)
			VBSP_FindBevels(brush, sp, &found[i*2+1], work);
	}
	plugfuncs->Free(work);
}
static void *VBSP_BevelSpace(int count)
{
	vbsp_bevels_t *found = plugfuncs->Malloc(sizeof(*found)*2*(count+1));
	if (found)
		memset(found, 0, sizeof(*found)*2*(count+1));
	return found;
}
static void VBSP_BevelsFound(model_t *mod, q2cbrush_t *brush, void *space, int idx)
{
	VBSP_GiveBevels(mod, brush, (vbsp_bevels_t*)space + idx*2, vec3_origin, true);
}
static q2cbrush_t *VBSP_FarBrushFixed(model_t *mod, const q2cbrush_t *brush, q2cbrushside_t *sides, int numsides, void *space, int idx)
{
	return VBSP_FarBrushFix(mod, brush, sides, numsides, (vbsp_bevels_t*)space + idx*2+1);
}

/*
===============================================================================

AREAPORTALS

===============================================================================
*/

static void FloodArea_r (vbspinfo_t	*prv, size_t areaidx, int floodnum)
{
	size_t		i;

	careaflood_t *flood = &prv->areaflood[areaidx];
	if (flood->floodvalid == prv->floodvalid)
	{
		if (flood->floodnum == floodnum)
			return;
		Con_Printf ("FloodArea_r: reflooded\n");
		return;
	}

	flood->floodnum = floodnum;
	flood->floodvalid = prv->floodvalid;

	{
		carea_t *area = &prv->areas[areaidx];
		q2dareaportal_t	*p = &prv->areaportals[area->firstareaportal];
		for (i=0 ; i<area->numareaportals ; i++, p++)
		{
			if (prv->portalopen[p->portalnum])
				FloodArea_r (prv, p->otherarea, floodnum);
		}
	}
}

/*
====================
FloodAreaConnections


====================
*/
static void	FloodAreaConnections (vbspinfo_t	*prv)
{
	size_t		i;
	int		floodnum;

	// all current floods are now invalid
	prv->floodvalid++;
	floodnum = 0;

	// area 0 is not used
	for (i=0 ; i<prv->numareas ; i++)
	{
		if (prv->areaflood[i].floodvalid == prv->floodvalid)
			continue;		// already flooded into
		floodnum++;
		FloodArea_r (prv, i, floodnum);
	}
}

static void	VBSP_SetAreaPortalState (model_t *mod, unsigned int portalnum, unsigned int area1, unsigned int area2, qboolean open)
{
	vbspinfo_t	*prv;
	prv = (vbspinfo_t*)mod->meshinfo;
	if (portalnum > prv->numareaportals)
		return;
	if (prv->portalopen[portalnum] == open)
		return;
	prv->portalopen[portalnum] = open;
	FloodAreaConnections (prv);
}

static qboolean	VBSP_AreasConnected (model_t *mod, unsigned int area1, unsigned int area2)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;

	if (map_noareas->value)
		return true;

	if (area1 == ~0 || area2 == ~0)
		return area1 == area2;
	if (area1 > prv->numareas || area2 > prv->numareas)
		Host_Error ("area > numareas");

	if (prv->areaflood[area1].floodnum == prv->areaflood[area2].floodnum)
		return true;
	return false;
}


/*
=================
CM_WriteAreaBits

Writes a length qbyte followed by a bit vector of all the areas
that area in the same flood as the area parameter

This is used by the client refreshes to cull visibility
=================
*/
static int VBSP_WriteAreaBits (model_t *mod, qbyte *buffer, int area, qboolean merge)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	int		i;
	int		floodnum;
	int		bytes;
	int		nullarea = 0;

	bytes = (prv->numareas+7)>>3;

	if (map_noareas->value || (area == nullarea && !merge))
	{	// for debugging, send everything
		if (!merge)
			memset (buffer, 255, bytes);
	}
	else
	{
		if (!merge)
			memset (buffer, 0, bytes);

		floodnum = prv->areaflood[area].floodnum;
		for (i=0 ; i<prv->numareas ; i++)
		{
			if (prv->areaflood[i].floodnum == floodnum)
				buffer[i>>3] |= 1<<(i&7);
		}
	}

	return bytes;
}

/*
===================
CM_WritePortalState

Returns a size+pointer to the data that needs to be written into a saved game. 
===================
*/
static size_t VBSP_SaveAreaPortalBlob (model_t *mod, void **data)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;

	*data = prv->portalopen;
	return sizeof(prv->portalopen);
}

/*
===================
CM_ReadPortalState

Reads the portal state from a savegame file
and recalculates the area connections
===================
*/
static size_t VBSP_LoadAreaPortalBlob (model_t *mod, void *ptr, size_t ptrsize)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;

	memcpy(prv->portalopen, ptr, min(ptrsize,sizeof(prv->portalopen)));

	FloodAreaConnections (prv);
	return sizeof(prv->portalopen);
}


/*
===============================================================================

PVS / PHS

===============================================================================
*/

/*
===================
CM_DecompressVis
===================
*/
static void VBSP_DecompressVis (model_t *mod, qbyte *in, qbyte *out, qboolean merge)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	int		c;
	qbyte	*out_p;
	int		row;

	row = (mod->numclusters+7)>>3;
	out_p = out;

	if (!in || !prv->numvisibility)
	{	// no vis info, so make all visible
		while (row)
		{
			*out_p++ = 0xff;
			row--;
		}
		return;
	}

	if (merge)
	{
		do
		{
			if (*in)
			{
				*out_p++ |= *in++;
				continue;
			}

			out_p += in[1];
			in += 2;
		} while (out_p - out < row);
	}
	else
	{
		do
		{
			if (*in)
			{
				*out_p++ = *in++;
				continue;
			}

			c = in[1];
			in += 2;
			if ((out_p - out) + c > row)
			{
				c = row - (out_p - out);
				Con_DPrintf ("warning: Vis decompression overrun\n");
			}
			while (c)
			{
				*out_p++ = 0;
				c--;
			}
		} while (out_p - out < row);
	}
}

static pvsbuffer_t	pvsrow;
static pvsbuffer_t	phsrow;

/*
FTESurf Patch 277(b) (Patch 273's open item b): the query side of the same bound.

Every cluster that reaches VBSP_ClusterPVS/PHS comes from a leaf (VBSP_LeafCluster,
the pvscache leafnums, the refdef view clusters), and VBSP_LoadLeafs now clamps every
leaf's cluster below prv->vis->numclusters -- so this should never fire, and the
counter is how that is checked rather than assumed (vbsp_pvsstat prints it).  If it
does fire the answer is ALL VISIBLE, the same answer an unvised map gets: drawing
more can never cull the player's view against the wrong row, and a merge only ever
widens.  Printed once per map load (reset with the Patch 273 counters), because a
caller that gets this wrong gets it wrong every frame.
*/
static unsigned int vbsp_badclusterqueries;
static void VBSP_BadClusterQuery (model_t *mod, int cluster, const char *what)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	if (!vbsp_badclusterqueries++)
		Con_Printf(CON_WARNING "%s: %s queried for cluster %i but the vis lump has %i -- answered all-visible (printed once per map; vbsp_pvsstat counts)\n",
			mod->name, what, cluster, prv->vis->numclusters);
}



static qbyte	*VBSP_ClusterPVS (model_t *mod, int cluster, pvsbuffer_t *buffer, pvsmerge_t merge)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	if (!buffer)
		buffer = &pvsrow;
	if (buffer->buffersize < mod->pvsbytes)
		buffer->buffer = plugfuncs->Realloc(buffer->buffer, buffer->buffersize=mod->pvsbytes);

	/*
	FTESurf Patch 209c: two guards, and the merge one is the subtle half.

	prv->vis can now legitimately be NULL -- VBSP_LoadVisibility leaves it so for an unvised
	map instead of pointing at a zero-byte block -- and the bitofs[] lookup below
	dereferences it BEFORE VBSP_DecompressVis ever gets to notice.  No vis means everything
	visible, and that is true of a merge as much as of a replace.

	PVM_MERGE must never WIPE.  The `cluster == -1` memset used to be unconditional, so
	merging an invalid cluster destroyed the row the preceding PVM_REPLACE had just built --
	and VBSP_MarkLeaves does exactly that pair for a two-cluster view (the clusters[1] !=
	clusters[0] branch).  The engine's own Q3 branch already guards it this way
	(gl_q2bsp.c:7128-7131); the Q2 branch this was copied from does not.  "No cluster"
	contributes nothing to a merge, so the correct behaviour is to leave the row alone.
	*/
	if (!prv->vis)
		memset (buffer->buffer, 0xff, (mod->numclusters+7)>>3);
	else if (cluster == -1)
	{
		if (merge != PVM_MERGE)
			memset (buffer->buffer, 0, (mod->numclusters+7)>>3);
	}
	else if (cluster < -1 || cluster >= prv->vis->numclusters)
	{	//FTESurf Patch 277(b): bitofs[] is numclusters long; anything else is a wild read.  See VBSP_BadClusterQuery.
		VBSP_BadClusterQuery(mod, cluster, "PVS");
		memset (buffer->buffer, 0xff, (mod->numclusters+7)>>3);
	}
	else
		VBSP_DecompressVis (mod, ((qbyte*)prv->vis) + prv->vis->bitofs[cluster][DVIS_PVS], buffer->buffer, merge==PVM_MERGE);
	return buffer->buffer;
}

static qbyte	*VBSP_ClusterPHS (model_t *mod, int cluster, pvsbuffer_t *buffer)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;

	if (!buffer)
		buffer = &phsrow;
	if (buffer->buffersize < mod->pvsbytes)
		buffer->buffer = plugfuncs->Realloc(buffer->buffer, buffer->buffersize=mod->pvsbytes);

	/*FTESurf Patch 209c, same NULL guard as VBSP_ClusterPVS: an unvised map has no lump to index into, and "no
	  vis" has to mean everything HEARABLE too, or the PHS silences the map.*/
	if (!prv->vis)
		memset (buffer->buffer, 0xff, (mod->numclusters+7)>>3);
	else if (cluster == -1)
		memset (buffer->buffer, 0, (mod->numclusters+7)>>3);
	else if (cluster < -1 || cluster >= prv->vis->numclusters)
	{	//FTESurf Patch 277(b): same bound as VBSP_ClusterPVS; "no vis" means everything hearable too.
		VBSP_BadClusterQuery(mod, cluster, "PHS");
		memset (buffer->buffer, 0xff, (mod->numclusters+7)>>3);
	}
	else
		VBSP_DecompressVis (mod, ((qbyte*)prv->vis) + prv->vis->bitofs[cluster][DVIS_PHS], buffer->buffer, false);
	return buffer->buffer;
}

static unsigned int  VBSP_FatPVS (model_t *mod, const vec3_t org, pvsbuffer_t *result, qboolean merge)
{
	int	leafs[64];
	int		i, j, count;
	vec3_t	mins, maxs;

	for (i=0 ; i<3 ; i++)
	{
		mins[i] = org[i] - 8;
		maxs[i] = org[i] + 8;
	}

	count = VBSP_BoxLeafnums (mod, mins, maxs, leafs, countof(leafs), NULL);
	if (count < 1)
		Sys_Errorf ("SV_Q2FatPVS: count < 1");

	// convert leafs to clusters
	for (i=0 ; i<count ; i++)
		leafs[i] = VBSP_LeafCluster(mod, leafs[i]);

	//grow the buffer if needed
	if (result->buffersize < mod->pvsbytes)
		result->buffer = plugfuncs->Realloc(result->buffer, result->buffersize=mod->pvsbytes);

	if (count == 1 && leafs[0] == -1)
	{	//if the only leaf is the outside then broadcast it.
		memset(result->buffer, 0xff, mod->pvsbytes);
		i = count;
	}
	else
	{
		i = 0;
		if (!merge)
			mod->funcs.ClusterPVS(mod, leafs[i++], result, PVM_REPLACE);
		// or in all the other leaf bits
		for ( ; i<count ; i++)
		{
			for (j=0 ; j<i ; j++)
				if (leafs[i] == leafs[j])
					break;
			if (j != i)
				continue;		// already have the cluster we want
			mod->funcs.ClusterPVS(mod, leafs[i], result, PVM_MERGE);
		}
	}
	return mod->pvsbytes;
}

/*
=============
CM_HeadnodeVisible

Returns true if any leaf under headnode has a cluster that
is potentially visible
=============
*/
/*
FTESurf Patch 273 -- the instrument for the single most expensive thing on this
map.  MEASURED, surf_tensor2 spawn, sv_perfdump, A/B/A/B alternated:

    Snapshot build   sv_nopvs 0 : 1761.01 / 1657.26 us per render frame
                     sv_nopvs 1 :   32.31 /   30.39
    real framerate              :  192.0 / 210.2  ->  398.1 / 411.8

i.e. the per-entity visibility test is 98% of the whole `Server` bucket, and
skipping it DOUBLES the real framerate.  sv_nopvs is a diagnostic, not a fix --
it sends every entity to every client -- so the question these counters answer
is which half of the test is expensive: the ordinary leaf-list compare, or this
function, which descends the WHOLE node tree with no box test and no early-out
for any entity whose leaf list overflowed (num_leafs -1, headnode = topnode,
which is the ROOT for anything straddling it).

`calls` is entries into the test from EdictInFatPVS; `hn` is entries into THIS
function's recursion; `visits` counts every node/leaf it touches.  If visits/frame
is on the order of entities x numleafs, the tree descent is the cost and the fix
belongs in what FindTouchedLeafs records, not in the caller.
*/
static unsigned int vbsp_pvs_calls, vbsp_pvs_hn, vbsp_pvs_visits, vbsp_pvs_overflow;

static qboolean VBSP_HeadnodeVisible (model_t *mod, int nodenum, const qbyte *visbits)
{
	int		leafnum;
	int		cluster;
	mnode_t	*node;

	vbsp_pvs_visits++;

	if (nodenum < 0)
	{
		leafnum = -1-nodenum;
		cluster = mod->leafs[leafnum].cluster;
		if (cluster == -1)
			return false;
		if (visbits[cluster>>3] & (1<<(cluster&7)))
			return true;
		return false;
	}

	node = &mod->nodes[nodenum];
	if (VBSP_HeadnodeVisible(mod, node->childnum[0], visbits))
		return true;
	return VBSP_HeadnodeVisible(mod, node->childnum[1], visbits);
}

/*
FTESurf Patch 2735: the same answer from the clusters under each node (VBSP_NodeClusters), without the descent: no bit of
the run set, nothing under the node is visible; one set and the run has no gap, something is.

Patches 273 and 1910 kept the last answers instead, by node and by the row's bytes. Entities whose leaf list overflowed
mostly carry the root, so a listen server asked one question all frame. A lobby asks for each player in turn from one
buffer: every player dropped the answers of the one before and the tree was walked again (surf_prosurf with nine players:
9% of the server), and each hit compared the whole row.
*/
static qboolean VBSP_NodeVisible (model_t *mod, const struct vbspnodeclusters_s *nc, int nodenum, const qbyte *visbits)
{
	int i, e;
	for (;;)
	{
		vbsp_pvs_visits++;
		if (nodenum < 0)
		{
			i = mod->leafs[-1-nodenum].cluster;
			return i >= 0 && (visbits[i>>3] & (1<<(i&7)));
		}
		if (nc[nodenum].last < 0)
			return false;
		i = nc[nodenum].first>>3;
		e = nc[nodenum].last>>3;
		if (i == e)
		{
			if (!(visbits[i] & (0xff << (nc[nodenum].first&7)) & (0xff >> (7-(nc[nodenum].last&7)))))
				return false;
		}
		else if (!(visbits[i] & (0xff << (nc[nodenum].first&7))) && !(visbits[e] & (0xff >> (7-(nc[nodenum].last&7)))))
		{
			for (i++; i < e && !visbits[i]; i++)
				;
			if (i == e)
				return false;
		}
		if (nc[nodenum].all)
			return true;
		if (VBSP_NodeVisible(mod, nc, mod->nodes[nodenum].childnum[0], visbits))
			return true;
		nodenum = mod->nodes[nodenum].childnum[1];
	}
}
static qboolean VBSP_HeadnodeVisibleFast (model_t *mod, int nodenum, const qbyte *visbits)
{
	const struct vbspnodeclusters_s *nc = ((vbspinfo_t*)mod->meshinfo)->nodeclusters;
	vbsp_pvs_hn++;
	if (!nc || !hl2_pvscache || !hl2_pvscache->ival)	//0: the walk, to compare with
		return VBSP_HeadnodeVisible(mod, nodenum, visbits);
	return VBSP_NodeVisible(mod, nc, nodenum, visbits);
}

static void VBSP_PvsStat_f(void)
{	//FTESurf Patch 273 -- see the essay above VBSP_HeadnodeVisible.
	Con_Printf("vbsp_pvsstat: %u visibility tests, %u overflowed to the headnode test\n",
		vbsp_pvs_calls, vbsp_pvs_overflow);
	Con_Printf("              of those: %u asked of the tree (%u node visits, %.1f each)\n",
		vbsp_pvs_hn, vbsp_pvs_visits,
		vbsp_pvs_hn ? vbsp_pvs_visits/(double)vbsp_pvs_hn : 0.0);
	Con_Printf("              %u out-of-range cluster queries since this map loaded (Patch 277b; must be 0)\n",
		vbsp_badclusterqueries);	//FTESurf Patch 277(b): NOT reset here -- it re-arms the once-per-map warning, so it resets with the map
	vbsp_pvs_calls = vbsp_pvs_hn = vbsp_pvs_visits = vbsp_pvs_overflow = 0;
}

static qboolean VBSP_EdictInFatPVS(model_t *mod, const pvscache_t *ent, const qbyte *pvs, const int *areas)
{
	int i,l;
	int nullarea = 0;
	vbsp_pvs_calls++;						//FTESurf Patch 273
	vbsp_pvs_why = VBSP_PVSWHY_VISIBLE;		//FTESurf Patch 257, see the enum
	/*
	FTESurf Patch 257 -- AN AREA RECORD THAT COULD NOT BE BUILT MUST NOT CULL.

	pvscache_t holds exactly two areas, and Quake2's own comment in
	VBSP_FindTouchedLeafs says why that was thought to be enough: "doors may
	legally straggle two areas, but nothing should ever need more than that".
	True of a door.  Not true of a static prop, whose visibility box here is
	origin +/- model->radius.

	MEASURED, surf_garden prop 170 -- the missing stage-3 hedge -- after the
	sentinel fix below had already corrected areanum from 0 to a real area:

	    verdict last frame : PVS culled -- rejected by the area walk
	    area               : areanum 4, areanum2 9, headnode 0
	    areas box spanned  : 16
	    pvs leaf state     : num_leafs -1 (headnode test -- leaf list overflowed)

	Sixteen areas into two slots.  {4, 9} is an arbitrary two of them, chosen by
	leaf traversal order, and the player was standing in one of the other
	fourteen -- so the walk found nothing connected to the viewer and culled a
	prop that was directly in front of them.  Fixing the sentinel was necessary
	and could never have been sufficient.

	num_leafs == -1 is the existing, precise statement of "this entity's
	traversal overflowed and the record is approximate".  The area pair is built
	by that same truncated walk, so it is unreliable for exactly the same reason
	and at exactly the same times.  Skipping the area test for those entities is
	therefore not a special case -- it is the same admission, applied to the
	other half of what the walk produced.

	FAIL OPEN, NOT CLOSED.  Areas are a culling optimisation: an areaportal lets
	the engine drop a whole room behind a closed door.  Getting it wrong in the
	permissive direction submits a few extra entities; getting it wrong in the
	restrictive direction deletes geometry the player is looking at, and is
	invisible in profiling.  The entities affected are only those big enough to
	overflow 32 clusters, which are the ones visible from most of the map anyway,
	so the over-draw is bounded and small: two props on surf_garden.

	They are still culled by the PVS -- VBSP_HeadnodeVisible below -- and by the
	frustum test in the caller.  This removes one unsound test, not all of them.
	*/
	if (areas && ent->num_leafs != -1 && !((vbspinfo_t*)mod->meshinfo)->area0only)	//FTESurf Patch 2179
	{
		for (i = 1; ; i++)
		{
			if (i > areas[0])
			{
				vbsp_pvs_why = VBSP_PVSWHY_AREA;
				return false;	//none of the camera's areas could see the entity
			}
			if (areas[i] == ent->areanum)
			{
				if (areas[i] != nullarea)
					break;
				//else entity is fully outside the world, invisible to all...
			}
			else if (VBSP_AreasConnected (mod, areas[i], ent->areanum))
				break;
			// doors can legally straddle two areas, so
			// we may need to check another one
			else if (ent->areanum2 != nullarea && VBSP_AreasConnected (mod, areas[i], ent->areanum2))
				break;
		}
	}

	if (ent->num_leafs == -1)
	{	// too many leafs for individual check, go by headnode
		vbsp_pvs_overflow++;	//FTESurf Patch 273
		if (!VBSP_HeadnodeVisibleFast (mod, ent->headnode, pvs))
		{
			vbsp_pvs_why = VBSP_PVSWHY_HEADNODE;
			return false;
		}
	}
	else
	{	// check individual leafs
		for (i=0 ; i < ent->num_leafs ; i++)
		{
			l = ent->leafnums[i];
			if (l < 0)
				continue;	//FTESurf Patch 277(b): a static prop's list keeps -1 clusters verbatim (the game-lump loader stores lf->cluster as is), and pvs[-1] is the byte before the buffer
			if (pvs[l >> 3] & (1 << (l&7) ))
				break;
		}
		if (i == ent->num_leafs)
		{
			vbsp_pvs_why = VBSP_PVSWHY_LEAFS;
			return false;		// not visible
		}
	}
	return true;
}


/*
===============================================================================

Collision Stuff.

===============================================================================
*/

/*
FTESurf Patch 1626: a displacement whose box reaches more than 128 leaves or 32 clusters overflowed pvscache, and an
overflowed record passed the PVS test from nearly every view (P257's fail-open; the box's top node was the map root
for two of ahop_coast's) -- other stages' cliffs drew behind the sky. Source links a displacement to every leaf it
reaches; this keeps every cluster and real area its box reaches instead. An empty cluster list means "never visible".
*/
static void VBSP_DispOwnLists(model_t *mod, dispinfo_t *d, const float *mins, const float *maxs)
{
	int *leafs = plugfuncs->Malloc(sizeof(*leafs) * (mod->numleafs + 1)), n, i, c, a;
	unsigned int k, nc = 0, na = 0;
	n = VBSP_BoxLeafnums(mod, mins, maxs, leafs, mod->numleafs, NULL);
	d->pvsclusters = plugfuncs->GMalloc(&mod->memgroup, sizeof(*d->pvsclusters) * (n + 1));
	d->pvsareas = plugfuncs->GMalloc(&mod->memgroup, sizeof(*d->pvsareas) * (n + 1));
	for (i = 0; i < n; i++)
	{
		c = VBSP_LeafCluster(mod, leafs[i]);
		for (k = 0; c >= 0 && k < nc && d->pvsclusters[k] != (unsigned int)c; k++)
			;
		if (c >= 0 && k == nc)
			d->pvsclusters[nc++] = c;
		a = VBSP_LeafArea(mod, leafs[i]);
		for (k = 0; a > 0 && k < na && d->pvsareas[k] != a; k++)
			;
		if (a > 0 && k == na)
			d->pvsareas[na++] = a;
	}
	d->numpvsclusters = nc;
	d->numpvsareas = na;
	plugfuncs->Free(leafs);
}

//FTESurf Patch 1235: a big prop's own clusters (see the loader) against the view's cluster PVS.
//Patch 1626: and an overflowed displacement's (VBSP_DispOwnLists).
static qboolean VBSP_ClustersVisible(const unsigned int *cl, unsigned int n, const qbyte *pvs)
{
	unsigned int i, c;
	for (i = 0; i < n; i++)
	{
		c = cl[i];
		if (pvs[c >> 3] & (1 << (c & 7)))
		{
			vbsp_pvs_why = VBSP_PVSWHY_VISIBLE;
			return true;
		}
	}
	vbsp_pvs_why = VBSP_PVSWHY_LEAFS;
	return false;
}
static void VBSP_BuildBIHSubmodel(model_t *mod, int submodel)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	cmodel_t	*sub = &prv->cmodels[submodel];

	struct bihleaf_s *bihleaf, *l;
	size_t i;

	bihleaf = l = plugfuncs->Malloc(sizeof(*bihleaf)*sub->num_brushes);
	for (i = 0; i < sub->num_brushes; i++)
	{
		q2cbrush_t *b = &prv->brushes[sub->firstbrush+i];
		VBSP_BrushLeaf(prv, l, sub->firstbrush+i);

		l->data.contents = b->contents;
		VectorCopy(b->absmins, l->mins);
		VectorCopy(b->absmaxs, l->maxs);
		l++;
	}

	modfuncs->BIH_Build(mod, bihleaf, l-bihleaf);
	plugfuncs->Free(bihleaf);
}
static void VBSP_LightPointValues	(struct model_s *model, const vec3_t point, vec3_t res_diffuse, vec3_t res_ambient, vec3_t res_dir);
//FTESurf Patch 268 C: the six faces of that same nearest sample, LINEAR, for #BUMPCUBE; defined beside it.
static void VBSP_LightPointCube		(struct model_s *model, const vec3_t point, vec3_t res_cube[6]);
//FTESurf Patch 268 C2: which way VBSP_LightPointValues points the model light direction it derives
//from that cube.  Registered in VBSP_Init; read there and by the static-prop light cache invalidation.
static cvar_t *hl2_lt_dirsign;
static cvar_t *hl2_lt_baked_dir;	//FTESurf Patch 296
//FTESurf Patch 302: add LUMP_WORLDLIGHTS' direct light to the leaf ambient cube
//for models that have no VRAD bake.  Read in VBSP_LightPointValues and by the
//static-prop light cache invalidation; registered in VBSP_Init.
static cvar_t *hl2_lt_worldlight;
static cvar_t *hl2_lt_strata_fill, *hl2_lt_strata_ambient, *hl2_lt_strata_fillmax, *hl2_lt_strata_fillsat;	//FTESurf Patch 2162
static cvar_t *hl2_lt_strata_ambientpx;	//FTESurf Patch 2171
static cvar_t *hl2_lt_sun;	//FTESurf Patch 1722
static cvar_t *hl2_lt_reusecube;
#ifdef HAVE_CLIENT
static void VBSP_LightPointValuesCube(struct model_s *model, const vec3_t point, vec3_t res_diffuse, vec3_t res_ambient, vec3_t res_dir, vec3_t res_cube[6]);
#endif
//FTESurf Patch 308: the falsifier for the derived v21/Strata worldlight layout.
//Read at LOAD, inside VBSP_LoadWorldLights, so an A/B needs a map change or a
//second process -- there is no live arm and the description says so.
static cvar_t *hl2_lt_wl21;
static cvar_t *hl2_lt_wlv2;	//FTESurf Patch 2168
static cvar_t *hl2_lt_wlv25;	//FTESurf Patch 1777
/*
FTESurf Patch 304: how the cube is folded into the shader's two slots.

THIS CVAR IS READ TWICE, and that is the point of it.  The C below reads it to
choose the fold, and plugins/hl2/glsl/vmt/vertexlit.glsl reads the SAME cvar
through !!cvardf to choose the matching ramp.  gl_shader.c:2291-2294 Cvar_Gets
the name and force-adds CVAR_SHADERSYSTEM, so changing it live recompiles the
program and re-solves the cache in the same frame -- and, more importantly, the
two halves cannot drift apart, because there is only one value.  A base computed
for a half-lambert ramp and rendered with a lambert one is worse than either fold
on its own; making that state unrepresentable is worth more than the cvar costs.

0/1 ONLY.  The define reaches the preprocessor as "#define hl2_lt_fold %g", so a
fractional value would emit a float literal into an #if, which is not legal
there.  The same sharp edge already exists on r_glsl_rtenvsphere (vertexlit.glsl
:283) and is inherited, not introduced.
*/
static cvar_t *hl2_lt_fold;
static cvar_t *hl2_lt_min;
static cvar_t *hl2_lt_occlusion;
static cvar_t *hl2_lt_lightwalls, *hl2_lt_srcmemo;
static cvar_t *hl2_lt_vcache, *hl2_lt_vbudget;	//FTESurf Patch 1283
/*
FTESurf Patch 233: WHAT IS THIS NAME, AND WILL I EVER SEE IT.

"3 material(s) did not resolve" followed by three paths answers neither question a player
actually has, and the report that prompted this said so: *"Idk if they are in the map file?
or something? it's not clearly stated the issue?"*.  The four answers the loader can give
honestly, in the order they are worth knowing:

  a prop skin          a name from an MDL's texture table.  Source convention puts every
                       model material under models/, and nothing else in a Source map is
                       there, so the prefix is exact rather than a guess.
  N world face(s)      a texdata name with faces on it -- the count IS the exposure.
  ...under the water   those faces carry SURF_WARP, so the surface is water or a water
                       underside and is only visible from in or under it.  Taken from the
                       texinfo flag rather than from the "_beneath" spelling, because the
                       spelling is the mapper's and the flag is the compiler's.
  no face uses it      in the texdata string table and on no surface, so it cannot be seen
                       at all.  This is the one that used to make people hunt for a pack.

Counting faces per name is O(surfaces) and runs once per missing name, so a map with 24
missing materials and 27,000 faces does about 650,000 pointer comparisons, once, on a map
that is already in trouble.  Cheap enough not to need an index.
*/
static int VBSP_MissFaces(model_t *mod, const char *name, int *warp)
{
	int i, n = 0;
	size_t l = strlen(name);

	*warp = 0;
	if (!mod->surfaces || !mod->texinfo)
		return 0;
	for (i = 0; i < mod->numsurfaces; i++)
	{
		const mtexinfo_t *ti = mod->surfaces[i].texinfo;
		if (!ti || !ti->texture)
			continue;
		/*
		Two things sit between the census name and the texture name and both have to be
		stepped over.  The texture carries the texinfo's shader arguments ("...#WARP"), and
		the census carries the EXTENSION-STRIPPED spelling of any name with a foreign
		extension (P231, and surf_demise's "...water_tar_beneath.vmf" is exactly that), so
		a bare prefix test reports a material on 7 faces as being on none.
		*/
		if (Q_strncasecmp(ti->texture->name, name, l))
			continue;
		if (ti->texture->name[l] == '.')
		{	//an extension is only an extension while it stays inside the last path component
			const char *e;
			for (e = ti->texture->name + l + 1; *e && *e != '#'; e++)
				if (*e == '/' || *e == '\\')
					break;
			if (*e && *e != '#')
				continue;
		}
		else if (ti->texture->name[l] && ti->texture->name[l] != '#')
			continue;
		if (ti->flags & TI_WARP)
			*warp = 1;
		n++;
	}
	return n;
}

//FTESurf Patch 1625: scripts/assetgames.txt (tools/assetgames.py), "<directory> <game>[,<game>...]" -- which game ships
//a materials/ or models/ directory, so a miss can name what to install. Longest prefix wins; "?" when none lists it
//below the generic top folders.
static char *vbsp_agfile;
static const char **vbsp_agline;
static size_t vbsp_agn;
static qboolean vbsp_agtried;
static const char *VBSP_AssetGame(const char *name, char *out, size_t outsize)
{
	char key[MAX_QPATH+16], *c, *sl;
	size_t i, kl;
	if (!vbsp_agtried)
	{
		size_t sz = 0, n = 1;
		char *p, *e, *nlp;
		vbsp_agtried = true;
		vbsp_agfile = (char*)filefuncs->LoadFile("scripts/assetgames.txt", &sz);
		if (vbsp_agfile)
		{
			for (p = vbsp_agfile, e = vbsp_agfile + sz; p < e; p++)
				n += (*p == '\n');
			vbsp_agline = plugfuncs->Malloc(sizeof(*vbsp_agline) * n);
			for (p = vbsp_agfile; p < e && (nlp = memchr(p, '\n', e - p)); p = nlp + 1)
			{
				*nlp = 0;
				if (nlp > p && nlp[-1] == '\r')
					nlp[-1] = 0;
				if (*p && *p != '/' && strchr(p, ' '))
					vbsp_agline[vbsp_agn++] = p;
			}
		}
	}
	Q_snprintfz(key, sizeof(key), "%s%s", (Q_strncasecmp(name, "materials/", 10) && Q_strncasecmp(name, "models/", 7)) ? "materials/" : "", name);
	for (c = key; *c; c++)
		*c = (*c == '\\') ? '/' : (*c >= 'A' && *c <= 'Z') ? *c + 'a'-'A' : *c;
	Q_strlcpy(out, "?", outsize);
	while ((sl = strrchr(key, '/')))
	{
		*sl = 0;	//the file's directory first, then each parent
		if (!strcmp(key, "materials") || !strcmp(key, "models") || !strcmp(key, "materials/models") || !strcmp(key, "materials/maps"))
			break;	//every game has these: naming them all says nothing (ftesurf/paint, maps/<map> cubemaps)
		kl = strlen(key);
		for (i = 0; i < vbsp_agn; i++)
			if (!strncmp(vbsp_agline[i], key, kl) && vbsp_agline[i][kl] == ' ')
			{
				Q_strlcpy(out, vbsp_agline[i] + kl + 1, outsize);
				for (c = out; *c; c++)
					if (*c == ',')
						*c = '/';
				return out;
			}
	}
	return out;
}

//true if this name is something the player can actually end up looking at.
static qboolean VBSP_MissReason(model_t *mod, const char *name, char *out, size_t outsize)
{
	int faces, warp;

	if (!Q_strncasecmp(name, "models/", 7))
	{
		Q_strlcpy(out, "a prop skin", outsize);
		return true;
	}

	faces = VBSP_MissFaces(mod, name, &warp);
	if (!faces)
	{
		Q_strlcpy(out, "named by the map but drawn by no face", outsize);
		return false;
	}
	if (warp)
		Q_snprintfz(out, outsize, "%i world face(s), water -- only visible from in or under it", faces);
	else
		Q_snprintfz(out, outsize, "%i world face(s)", faces);
	return true;
}

static const char *VBSP_MissStatus(const char *name);

// P2406: material stats keep changing after spawn. Freeze the map's own
// diagnostics while its mounts and the P233 face census still agree. Later
// model failures can then update the same file without adding HUD shaders.
static void VBSP_AssetSnapshot(model_t *mod)
{
	vbspinfo_t *prv = mod->meshinfo;
	char spec[MAX_OSPATH*2], nogame[1024], game[64], stamp[32] = "unknown";
	const char *mount = "not run (disabled or no index)";
	const cvar_t *release = cvarfuncs->GetNVFDG("ui_release_version", NULL, 0, NULL, NULL);
	const cvar_t *libnote = cvarfuncs->GetNVFDG("fs_steamlibs_note", NULL, 0, NULL, NULL);
	time_t now = time(NULL);
	struct tm *utc = gmtime(&now);
	int i, state = (int)cvarfuncs->GetFloat("fs_automount_state");
	int unparsed = min(vmt_unparsed_atload, VMT_MISSING_LIST);
	size_t at, size = sizeof(spec) + sizeof(nogame) + 1024 + vmt_miss_reasons*(MAX_QPATH+256) + unparsed*(2*MAX_QPATH+64);
	char *text = plugfuncs->GMalloc(&mod->memgroup, size);

	prv->asset_models = cvarfuncs->GetNVFDG("mod_unresolved", NULL, 0, NULL, NULL);
	if (utc) strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", utc);
	if (!cvarfuncs->GetString("fs_automount_spec", spec, sizeof(spec))) Q_strlcpy(spec, "unknown", sizeof(spec));
	if (!cvarfuncs->GetString("fs_addons_missing", nogame, sizeof(nogame))) Q_strlcpy(nogame, "unknown", sizeof(nogame));
	switch (state)
	{
	case 0: mount = "no indexed dependency"; break;
	case 1: mount = "mounted"; break;
	case 2: mount = "using cache"; break;
	case 3: mount = "pack not found; check fs_steamlibs"; break;
	}
	// No Steam library paths, console dump or player/server details.
	Q_snprintfz(text, size, "// %s: %i material(s) did not resolve at load, %i on drawn faces or props, %i flagged for HUD, %i failed to parse (P2406)\n"
		"// fs_automount_state %i  spec \"%s\"  addons not mounted \"%s\"\n"
		"// Loaded %s; release %.48s; automount: %s; fs_automount %i; cl_automount %i%s\n"
		"// Folder hints are not requirements. A mounted-path miss does not prove a file was never shipped.\n",
		mod->name, vmt_census_atload, vmt_miss_visible, vmt_miss_quiet ? 0 : vmt_miss_visible, vmt_unparsed_atload,
		state, spec, nogame, stamp, release && *release->string ? release->string : "unknown", mount,
		(int)cvarfuncs->GetFloat("fs_automount"), (int)cvarfuncs->GetFloat("cl_automount"),
		libnote && *libnote->string ? "; Steam library warning: check fs_steamlibs" : "");
	at = strlen(text);
	for (i = 0; i < vmt_miss_reasons; i++)
	{
		const char *name = vmt_stat_missing_name[i];
		Q_snprintfz(text+at, size-at, "%s\t%s; %s; folder hint: %s\n", name, vmt_miss_reason[i],
			VBSP_MissStatus(name), VBSP_AssetGame(name, game, sizeof(game)));
		at += strlen(text+at);
	}
	for (i = 0; i < unparsed; i++)
	{
		if (*vmt_stat_unparsed_include[i])
		{
			char leaf[MAX_QPATH], *c;
			Q_strlcpy(leaf, vmt_stat_unparsed_include[i], sizeof(leaf));
			for (c = leaf; *c; ++c)
				if ((unsigned char)*c < 32 || *c == 127) *c = '?';
			Q_snprintfz(text+at, size-at, "%s\tfound; missing include: %s.vmt\n", vmt_stat_unparsed_name[i], leaf);
		}
		else
			Q_snprintfz(text+at, size-at, "%s\tfound but did not parse; using defaults\n", vmt_stat_unparsed_name[i]);
		at += strlen(text+at);
	}
	if (vmt_census_atload > vmt_miss_reasons || vmt_unparsed_atload > unparsed)
		Q_snprintfz(text+at, size-at, "// Beyond the name limit: %i missing, %i unparsed\n",
			vmt_census_atload - vmt_miss_reasons, vmt_unparsed_atload - unparsed);
	prv->asset_report = text;
}

// P1460/P2406: replace the local report on each affected load, remove on
// clean reload. The bounded model list can grow after the material census.
static void VBSP_MissingFile(model_t *mod, qboolean loading)
{
	vbspinfo_t *prv = mod->meshinfo;
	char mapshort[MAX_QPATH], path[MAX_QPATH+32], *dot;
	const char *sl = strrchr(mod->name, '/'), *models;
	vfsfile_t *f;
	int len;
	qboolean ok;

	if (qrenderer == QR_NONE) return;
	if (loading) VBSP_AssetSnapshot(mod);
	models = prv->asset_models ? prv->asset_models->string : "";
	if (prv->asset_models) prv->asset_revision = prv->asset_models->modifiedcount;
	if (!loading && !*models) return; // list cleared for a different world
	Q_strlcpy(mapshort, sl ? sl+1 : mod->name, sizeof(mapshort));
	dot = strrchr(mapshort, '.');
	if (dot) *dot = 0;
	if (!*mapshort || Q_snprintfz(path, sizeof(path), "data/missing/%s.txt", mapshort)) return;
	if (loading && !vmt_census_atload && !vmt_unparsed_atload && !*models && cvarfuncs->GetFloat("fs_automount_state") != 3)
	{
		if (!filefuncs->Remove(path, FS_GAMEONLY) && (f = filefuncs->OpenVFS(path, "rb", FS_GAMEONLY)))
		{
			VFS_CLOSE(f);
			Con_Printf(CON_WARNING "Could not remove stale asset report %s\n", path);
		}
		return;
	}
	f = filefuncs->OpenVFS(path, "wb", FS_GAMEONLY);
	ok = false;
	if (f)
	{
		len = strlen(prv->asset_report);
		ok = VFS_WRITE(f, prv->asset_report, len) == len;
		if (ok && *models)
		{
			char line[1024+64]; // mod_unresolved is bounded to 1024 bytes in gl_model.c
			Q_snprintfz(line, sizeof(line), "// Models unresolved since load: %.1023s\n", models);
			len = strlen(line);
			ok = VFS_WRITE(f, line, len) == len;
		}
		if (ok) ok = VFS_WRITE(f, "// end\n", 7) == 7;
		VFS_FLUSH(f);
		if (!VFS_CLOSE(f)) ok = false;
	}
	if (!ok)
		Con_Printf(CON_WARNING "Could not save asset report %s\n", path);
	else if (loading && vmt_census_atload && !vmt_miss_quiet)
		Con_Printf(CON_WARNING "  The whole list is saved in %s\n", path);
}

#include "vbsp_lightwalls.h"

/* Patch 509: movement's NativeTrace includes the receiver prop itself, omits
 * NOHULL displacements and obeys movement-only collision switches. Build a
 * separate world-only tree. No prop shadow meshes or inline movers are present;
 * this is world occlusion, not Source's full light cache or VRAD shadow scene.
 */
static void VBSP_BuildOccluderBIH(model_t *mod, const char *why)
{
	vbspinfo_t *prv = mod->meshinfo;
	cmodel_t *sub = &prv->cmodels[0];
	struct bihleaf_s *leafs, *l;
	struct bihnode_s *collisionnodes = mod->cnodes;
	modelfuncs_t funcs = mod->funcs;	//FTESurf Patch 879: may be built late, after VBSP_TraceVisual took over
	size_t i, j, count = sub->num_brushes;
	double t0 = plugfuncs->GetSeconds();	//FTESurf Patch 879: a late build is a stall in the frame that asks

	for (i = 0; i < prv->numdisplacements; i++)
		count += prv->displacements[i].numindexes/3;
	prv->numlightwalls = 0;
	if (prv->numworldlights >= 128 && sub->num_brushes > 0)
	{
		prv->lightwalls = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->lightwalls)*min(sub->num_brushes, VBSP_LIGHTWALL_MAX));
		prv->lightindex = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->lightindex));
		prv->lightindex->boxes = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->lightindex->boxes)*min(sub->num_brushes, VBSP_LIGHTBOX_MAX));
	}
	leafs = l = plugfuncs->Malloc(sizeof(*l)*(count ? count : 1));
	for (i = 0; i < (size_t)sub->num_brushes; i++)
	{
		q2cbrush_t *b = &prv->brushes[sub->firstbrush+i];
		if (!prv->brushlightopaque[sub->firstbrush+i])
			continue;
		VBSP_BrushLeaf(prv, l, sub->firstbrush+i);
		l->data.contents = prv->brushvisopaque[sub->firstbrush+i] ? FTECONTENTS_SOLID : VBSP_CONTENTS_LIGHTONLY;
		if (l->type == BIH_BRUSH && prv->lightwalls)
		{
			struct vbsp_lightwall box;
			if (VBSP_LightWallBox(&box, b, mod))
			{
				if (prv->numlightwalls < VBSP_LIGHTWALL_MAX && VBSP_LightWallLarge(&box))
					prv->lightwalls[prv->numlightwalls++] = box;
				if (prv->lightindex->count < VBSP_LIGHTBOX_MAX)
					VBSP_LightBoxAdd(prv->lightindex, &box);
			}
		}
		VectorCopy(b->absmins, l->mins);
		VectorCopy(b->absmaxs, l->maxs);
		l++;
	}
	// P2605: no large walls means the search never runs on this map.
	if (prv->lightindex && !prv->numlightwalls)
	{
		plugfuncs->GFree(&mod->memgroup, prv->lightindex->boxes);
		plugfuncs->GFree(&mod->memgroup, prv->lightindex);
		prv->lightindex = NULL;
	}
	for (i = 0; i < prv->numdisplacements; i++)
	{
		dispinfo_t *d = &prv->displacements[i];
		if (!d->lightopaque || (d->collflags & DISPSURF_NORAY_COLL))
			continue;
		for (j = 0; j < d->numindexes; j+=3)
		{
			index_t *v = d->cidx+j;
			l->type = BIH_TRIANGLE;
			l->data.tri.xyz = d->xyz;
			l->data.tri.indexes = v;
			l->data.contents = FTECONTENTS_SOLID;
			VectorCopy(d->xyz[v[0]], l->mins);
			VectorCopy(d->xyz[v[0]], l->maxs);
			AddPointToBounds(d->xyz[v[1]], l->mins, l->maxs);
			AddPointToBounds(d->xyz[v[2]], l->mins, l->maxs);
			l++;
		}
	}
	//Build through the real map so all allocations belong to its one memgroup.
	//Retain only trace fields in a zeroed, unregistered model; never free it alone.
	prv->wl_trace_model = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->wl_trace_model));
	memset(prv->wl_trace_model, 0, sizeof(*prv->wl_trace_model));
	modfuncs->BIH_Build(mod, leafs, l-leafs);
	prv->wl_trace_model->cnodes = mod->cnodes;
	prv->wl_trace_model->funcs.NativeTrace = mod->funcs.NativeTrace;
	VectorCopy(mod->mins, prv->wl_trace_model->mins);
	VectorCopy(mod->maxs, prv->wl_trace_model->maxs);
	mod->cnodes = collisionnodes;	//movement tree and its contents are unchanged
	mod->funcs = funcs;
	Con_DPrintf("%s: occluder tree built now, %s: %u brushes/displacement triangles (no props or movers), %.1f ms\n",
		mod->name, why, (unsigned)(l-leafs), (plugfuncs->GetSeconds() - t0) * 1000);
	plugfuncs->Free(leafs);
}
static void VBSP_BuildLightBIH(model_t *mod)
{
	vbspinfo_t *prv = mod->meshinfo;
	if (!prv->numworldlights && !prv->sun_have)	//FTESurf Patch 1722: the sun's trace needs it too
		return;	//FTESurf Patch 879: otherwise the first VBSP_OccluderTrace builds it, client only
	prv->wl_tried = true;
	VBSP_BuildOccluderBIH(mod, "at load for the world lights");
}

/* FTESurf Patch 799: what a glare's depth query sees and the movement tree does not -- static
 * props outside the collision tree (non-solid, or no hull) and NOHULL displacements, opaque ones
 * only, so a translucent prop such as a vol_light cone cannot hide its own lamp's glow.
 * surf_jumble's ramps are non-solid props over player clips, and its wall-light glows drew
 * through them.  Built after the props' light warm (Patch 2812), without one on the first trace that asks: a server never pays.
 */
//0 opaque, else why not: 1 not loaded, 2 not a mesh, 3 no skin, 4 no shader, 5 see-through
static int VBSP_PropModelOpaque(const entity_t *ent)
{
#ifdef HAVE_CLIENT
	const galiasinfo_t *inf;
	const galiasskin_t *sk;
	const shader_t *sh;
	unsigned int bits;
	int n = 0;

	if (!ent->model || ent->model->loadstate != MLS_LOADED)
		return 1;
	if (ent->model->type != mod_alias)
		return 2;
	for (inf = ent->model->meshinfo; inf; inf = inf->nextsurf, n++)
	{
		//FTESurf Patch 1440: a bodypart alternative the prop does not draw does not decide its opacity
		if (hl2_bodyparts && inf->geomset < countof(ent->model->geomcount) && ent->model->geomcount[inf->geomset])
		if (inf->geomid != ((unsigned int)ent->body / max(1u, ent->model->geombase[inf->geomset])) % ent->model->geomcount[inf->geomset])
			continue;
		if (inf->numskins <= 0 || !inf->ofsskins)
			return 3;
		sk = &inf->ofsskins[(ent->skinnum >= 0 && ent->skinnum < inf->numskins) ? ent->skinnum : 0];
		sh = (sk->numframes > 0 && sk->frame) ? sk->frame[0].shader : NULL;
		if (!sh)
			return 4;	//unknown counts as see-through: never a new occluder by guess
		/*
		Not sh->sort: the plugin's shader_t is not the engine's past passes[].  shaderpass_t
		ends in a D3D11/VK-only pointer, 488 bytes here and 496 in the engine, so sort
		reads 128 bytes early (8672 against 8800, measured).  passes[0] starts at the same
		offset, and its blend is what Shader_Finish's opaque test reads.
		*/
		if (sh->numpasses <= 0 || (sh->flags & SHADER_NODRAW))
			return 5;
		bits = sh->passes[0].shaderbits & SBITS_BLEND_BITS;
		if (bits && bits != (SBITS_SRCBLEND_ONE|SBITS_DSTBLEND_ZERO))
			return 5;
		if (sh->passes[0].shaderbits & SBITS_ATEST_BITS)
			return 5;	//alpha-tested foliage: Source's query sees through its gaps
	}
	return n > 0 ? 0 : 3;
#else
	return 4;
#endif
}

static void VBSP_BuildVisualBIH(model_t *mod)
{
	vbspinfo_t *prv = mod->meshinfo;
	struct bihleaf_s *leafs, *l;
	struct bihnode_s *collisionnodes;
	modelfuncs_t funcs;
	size_t i, j, count = prv->numstaticprops, props = 0;
	unsigned int why[6] = {0};
	int w;
	double t0 = plugfuncs->GetSeconds();

	prv->vis_built = true;
	for (i = 0; i < prv->numdisplacements; i++)
		count += prv->displacements[i].numindexes/3;
	if (!count)
		return;
	leafs = l = plugfuncs->Malloc(sizeof(*l)*count);
	prv->vis_tr = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->vis_tr)*(prv->numstaticprops ? prv->numstaticprops : 1));
	for (i = 0; i < prv->numstaticprops; i++)
	{
		entity_t *ent = &prv->staticprops[i].ent;
		if (hl2_propcollision->ival && prv->staticprops[i].solid && !prv->staticprops[i].nocollide)
			continue;	//in the movement tree, which VBSP_TraceVisual traces first
		if (!ent->model)
			continue;
		//non-solid props are not requested by the movement build: P1501's request in VBSP_BuildBIHMain loads them, or
		//(hl2_lt_prewarm 0, no renderer) they load when first drawn
		if (ent->model->loadstate == MLS_NOTLOADED)
			modfuncs->GetModel(ent->model->publicname, MLV_WARN);
		while (ent->model->loadstate == MLS_LOADING)
			threadfuncs->WaitForCompletion(ent->model, &ent->model->loadstate, MLS_LOADING);
		w = ent->model->funcs.NativeTrace ? VBSP_PropModelOpaque(ent) : 2;
		if (w)
		{
			why[w]++;
			continue;
		}
		VectorCopy(ent->axis[0], prv->vis_tr[i].axis[0]);
		VectorCopy(ent->axis[1], prv->vis_tr[i].axis[1]);
		VectorCopy(ent->axis[2], prv->vis_tr[i].axis[2]);
		VectorCopy(ent->origin, prv->vis_tr[i].origin);
		l->type = BIH_MODEL;
		l->data.mesh.model = ent->model;
		l->data.mesh.tr = &prv->vis_tr[i];
		l->data.contents = FTECONTENTS_SOLID;
		for (j = 0; j < 3; j++)
		{
			l->mins[j] = ent->origin[j] - ent->model->radius;
			l->maxs[j] = ent->origin[j] + ent->model->radius;
		}
		l++;
		props++;
	}
	for (i = 0; i < prv->numdisplacements; i++)
	{
		dispinfo_t *d = &prv->displacements[i];
		if (!d->lightopaque)
			continue;
		if (hl2_dispcollision->ival && !(hl2_dispflags->ival && (d->collflags & DISPSURF_NOHULL_COLL)))
			continue;	//solid in the movement tree already
		for (j = 0; j < d->numindexes; j+=3)
		{
			index_t *v = d->cidx+j;
			l->type = BIH_TRIANGLE;
			l->data.tri.xyz = d->xyz;
			l->data.tri.indexes = v;
			l->data.contents = FTECONTENTS_SOLID;
			VectorCopy(d->xyz[v[0]], l->mins);
			VectorCopy(d->xyz[v[0]], l->maxs);
			AddPointToBounds(d->xyz[v[1]], l->mins, l->maxs);
			AddPointToBounds(d->xyz[v[2]], l->mins, l->maxs);
			l++;
		}
	}
	if (l != leafs)
	{	//through the real map, as VBSP_BuildLightBIH does, then put movement's tree and funcs back
		//(taken here, after the waits above: they run main-thread jobs)
		collisionnodes = mod->cnodes;
		funcs = mod->funcs;
		prv->vis_trace_model = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->vis_trace_model));
		memset(prv->vis_trace_model, 0, sizeof(*prv->vis_trace_model));
		modfuncs->BIH_Build(mod, leafs, l-leafs);
		prv->vis_trace_model->cnodes = mod->cnodes;
		prv->vis_trace_model->funcs.NativeTrace = mod->funcs.NativeTrace;
		VectorCopy(mod->mins, prv->vis_trace_model->mins);
		VectorCopy(mod->maxs, prv->vis_trace_model->maxs);
		mod->cnodes = collisionnodes;
		mod->funcs = funcs;
	}
	Con_DPrintf("%s: glare occluders %u draw-only props (declined %u see-through, %u no shader, %u unloaded, %u other), %u displacement triangles, %.1f ms\n",
		mod->name, (unsigned)props, why[5], why[4], why[1], why[2]+why[3], (unsigned)((l-leafs) - props), (plugfuncs->GetSeconds() - t0) * 1000);
	plugfuncs->Free(leafs);
}

//The world's NativeTrace from the movement build on: byte-identical unless VBSP_CONTENTS_VISUAL is
//asked for.  An all-bits mask (WPhys_CheckWater, solidhere) is not asking, and nor is a server.
static qboolean VBSP_TraceVisual(struct model_s *model, int hulloverride, const framestate_t *framestate, const vec3_t axis[3], const vec3_t p1, const vec3_t p2, const vec3_t mins, const vec3_t maxs, qboolean capsule, unsigned int against, struct trace_s *trace)
{
	vbspinfo_t *prv = model->meshinfo;
	trace_t vt;
	qboolean hit;

	if (!(against & VBSP_CONTENTS_VISUAL) || against == ~0u || qrenderer == QR_NONE)
		return prv->vis_basetrace(model, hulloverride, framestate, axis, p1, p2, mins, maxs, capsule, against, trace);
	hit = prv->vis_basetrace(model, hulloverride, framestate, axis, p1, p2, mins, maxs, capsule, against & ~VBSP_CONTENTS_VISUAL, trace);
	if (!prv->vis_built)
		VBSP_BuildVisualBIH(model);
	if (!prv->vis_trace_model)
		return hit;
	//FTESurf Patch 1907: only the stretch before the movement hit can hold a nearer occluder, so the occluder tree traces
	//just that, its fractions scaled back to the whole ray: the same nearest hit for less of the tree.
	if (hit && !trace->startsolid && trace->truefraction > 0 && trace->truefraction < 1)
	{
		vec3_t end;
		float s = trace->truefraction;
		VectorInterpolate(p1, s, p2, end);
		prv->vis_trace_model->funcs.NativeTrace(prv->vis_trace_model, hulloverride, framestate, axis, p1, end, mins, maxs, capsule, against & ~VBSP_CONTENTS_VISUAL, &vt);
		vt.fraction *= s;
		vt.truefraction *= s;	//a miss scales to s, which does not beat the movement hit
		if (vt.truefraction < trace->truefraction)
			*trace = vt;
		return hit;
	}
	prv->vis_trace_model->funcs.NativeTrace(prv->vis_trace_model, hulloverride, framestate, axis, p1, p2, mins, maxs, capsule, against & ~VBSP_CONTENTS_VISUAL, &vt);
	if (vt.truefraction < trace->truefraction)
	{
		*trace = vt;
		hit = true;
	}
	return hit;
}

//FTESurf Patch 1604: a solid static prop whose model FILE this machine lacks collides with nothing here, while Source
//collides with it. Noted once per file, case-insensitively (the model cache is case-sensitive, so ahop_coast's
//Handrail04_long and handrail04_long are two models); a file that exists but would not load is another fault and
//stays out, since the lobby's .rec (`propmiss`) names these as content it lacked.
static void VBSP_NoteStaticMissing(model_t **list, size_t *n, model_t *m)
{
	size_t i;
	if (!list)
		return;
	for (i = 0; i < *n; i++)
		if (!Q_strcasecmp(list[i]->name, m->name))
			return;
	if (!filefuncs->LocateFile(m->name, FSLF_IFFOUND, NULL))
		list[(*n)++] = m;
}

//FTESurf Patch 1604: a token for the QC's tokenize_console: every byte up to space and the quote become '_', and a
//leading '/' too (a token starting "//" or "/*" is a comment there).
static void VBSP_SprpToken(char *s)
{
	char *c;
	for (c = s; *c; c++)
		if ((unsigned char)*c <= ' ' || *c == '"' || (c == s && *c == '/'))
			*c = '_';
}

//FTESurf Patch 1604: hl2_sprpmiss = "<world model> <distinct files> <names...>" for the lobby's QC
//(sv_entities.qc SV_PropStaticMissing), "" when prop collision is off (nothing measured). The world's name leads
//because only a Source map sets it: a value naming another map is the last Source map's.
#define SPRPMISS_NAMES 512
static void VBSP_PublishStaticMissing(model_t *world, model_t **list, size_t n)
{
	size_t i, at, size = (SPRPMISS_NAMES + 1) * (MAX_QPATH + 1) + 16;
	char *buf;
	if (!hl2_propcollision->ival)
	{
		cvarfuncs->ForceSetString("hl2_sprpmiss", "");
		return;
	}
	buf = plugfuncs->Malloc(size);
	Q_snprintfz(buf, size, "%s", world->name);
	VBSP_SprpToken(buf);
	at = strlen(buf);
	Q_snprintfz(buf + at, size - at, " %u", (unsigned)n);
	for (i = 0; i < n && i < SPRPMISS_NAMES; i++)
	{
		at = strlen(buf);
		Q_snprintfz(buf + at, size - at, " %s", list[i]->name);
		VBSP_SprpToken(buf + at + 1);
	}
	cvarfuncs->ForceSetString("hl2_sprpmiss", buf);
	plugfuncs->Free(buf);
	if (n)
		Con_Printf(CON_WARNING "%s: %u solid static prop model file(s) are missing here and those props collide with "
			"nothing (hl2_sprpmiss lists them)\n", world->name, (unsigned)n);
}

static cvar_t *hl2_lt_prewarm;	//Patch 1364's, defined with its warm below; read by Patch 1501 here
#ifdef HAVE_CLIENT
static void VBSP_DetailBuild(model_t *mod);
#endif
static void VBSP_BuildBIHMain(void *ctx, void *unusedp, size_t unuseda, size_t unusedb)
{	//NOTE: must be on main thread because we're waiting for submodels for their size.
	model_t		*mod = ctx;
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	cmodel_t	*sub = &prv->cmodels[0];

	struct bihleaf_s *bihleaf, *l;
	size_t bihleafs, i;
	struct vbsp_phyprobe_s *phyprobe = NULL;	//FTESurf Patch 262
	size_t phyprobes = 0;
	struct vbsp_phypieces_s *phypiece = NULL;	//FTESurf Patch 764
	size_t phypieces = 0;
	struct vbsp_phyjob_s *phyjob = NULL;	//FTESurf Patch 2722
	size_t phyjobs = 0;
	struct vbsp_scaledhull_s *scaledhull = NULL;	//FTESurf Patch 2150, sized as phyprobe is
	struct vbsp_woundhull_s *woundhull = NULL;
	size_t scaledhulls = 0, woundhulls = 0;
	unsigned int scaledprops = 0, scaledkept = 0;
	int scaledwinding = 1;
	struct bihleaf_s *sleaf = NULL;	//FTESurf Patch 2150: the second tree's leaves, one per scaled prop at most
	size_t sleafs = 0;
	model_t *stree = NULL;			//...and its model, whose own memgroup holds the twins and the tree
	model_t **sprpmiss;	//FTESurf Patch 1604, one slot per prop like phyprobe
	size_t sprpmisses = 0;
	qboolean vbsp_dispwindtype = cvarfuncs->GetFloat("pm_sourceversion") >= 13;	//FTESurf Patch 1630: the exe knows BIH_TRIANGLE_REWOUND

#ifdef HAVE_CLIENT
	// P2580: detail cells are alias models too. Queue their ordinary main-thread
	// finalization with the props, before Vulkan predicts the map's pipelines.
	// Leave construction lazy when disabled; DetailDraw still handles purge/reload.
	if (prv->detailraw && !prv->detailbuilt && hl2_detail && hl2_detail->ival &&
		vk_source_effects_active && vk_source_effects_active->ival && cvarfuncs->GetFloat("vk_source_world_warm") > 0 &&
		cvarfuncs->GetFloat("r_glsl_warm") && cvarfuncs->GetFloat("r_mapready_predict") > 0)
		VBSP_DetailBuild(mod);
#endif

	//FTESurf Patch 1501: every prop model, not only the solid ones below, starts loading now, while the map does,
	//so r_mapready waits for them and warms their shaders; before, the rest loaded in the frame that first drew them,
	//where P1364's light warm waits for all of them. Only when that warm is on (hl2_lt_prewarm 0 keeps props lazy);
	//a dedicated server (no image interface: qrenderer QR_NONE) still loads only the solid ones, a headless client all.
	if (qrenderer != QR_NONE && hl2_lt_prewarm && hl2_lt_prewarm->value > 0)
	for (i = 0; i < prv->numstaticprops; i++)
		if (prv->staticprops[i].ent.model && prv->staticprops[i].ent.model->loadstate == MLS_NOTLOADED)
			modfuncs->GetModel(prv->staticprops[i].ent.model->publicname, MLV_WARN);

	/*
	FTESurf Build 7: hl2_propcollision 0 drops every prop out of the collision
	tree, so a route that is blocked by a prop can be told apart from a route
	blocked by world geometry in one map load.  Counted per solidity value at
	developer 1, because "which props are even claiming to be solid" is the
	first thing you want to know when a map has an invisible wall in it --
	0 is Source's SOLID_NONE and 6 its SOLID_VPHYSICS, and anything else is a
	prop asking for a collision shape we approximate with its render mesh.
	*/
	{
		size_t solidity[8], nsolid = 0;
		memset(solidity, 0, sizeof(solidity));
		for (i = 0; i < prv->numstaticprops; i++)
		{
			int s = prv->staticprops[i].solid;
			solidity[(s < 0 || s > 7) ? 7 : s]++;
			if (s)
				nsolid++;
		}
		if (prv->numstaticprops)
			Con_DPrintf("%s: %u static props, %u solid (solidity 0:%u 2:%u 6:%u other:%u)%s\n",
				mod->name, (unsigned)prv->numstaticprops, (unsigned)nsolid,
				(unsigned)solidity[0], (unsigned)solidity[2], (unsigned)solidity[6],
				(unsigned)(prv->numstaticprops - solidity[0] - solidity[2] - solidity[6]),
				hl2_propcollision->ival ? "" : " -- DISABLED by hl2_propcollision 0");

		//(the .phy collision census is printed at the BOTTOM of this function,
		//not here -- see the note there.)

		/*
		FTESurf Patch 152: does this map's leaf ambient cube contain anything.

		THE PROP COLOUR CENSUS IS NOT HERE, and that is not a style choice.
		VBSP_PointLeafnum returns 0 unconditionally while
		`mod->loadstate != MLS_LOADED`, and this function IS the work that
		finishes the load -- so any lighting query made from here reports the
		solid leaf for every point in the map and looks exactly like a map with
		no ambient data.  I chased that artifact for two rebuilds.  The census
		that measures what the RENDERER gets lives in the per-frame prop loop,
		where the model is loaded; see [texdiag] PROPLIGHT.

		What can honestly be answered here is the table itself, because that is
		a read of loaded data rather than a query against the tree.
		*/
		if (hl2_texdiag && hl2_texdiag->ival && prv->numstaticprops && prv->leaflight)
		{
			size_t li, withamb = 0;
			for (li = 0; li < mod->numleafs; li++)
				if (prv->leaflight[li].count)
					withamb++;
			Con_Printf("[texdiag] LEAFAMB %s: %u of %u leaves carry ambient\n",
				mod->name, (unsigned)withamb, (unsigned)mod->numleafs);
		}

		//And the displacements, which are the other candidate for an invisible
		//wall and which are counted in TRIANGLES because that is what each one
		//costs the collision tree.
		if (prv->numdisplacements)
		{
			size_t tris = 0, nohull = 0, noray = 0, nohulltris = 0;
			size_t flipped = 0;	//FTESurf Patch 256
			for (i = 0; i < prv->numdisplacements; i++)
			{
				size_t t = prv->displacements[i].numindexes/3;
				unsigned int f = prv->displacements[i].collflags;
				tris += t;
				//Patch 256: cidx only differs from idx when this one was re-wound.
				if (prv->displacements[i].cidx != prv->displacements[i].idx)
					flipped++;
				//FTESurf Patch 250: NORAY without NOHULL cannot be expressed here
				//(one contents word per BIH leaf), so count it separately rather
				//than let it look handled.  Zero across the sample; if a map ever
				//prints one, that is the case to go and implement.
				if (f & DISPSURF_NOHULL_COLL)	{ nohull++; nohulltris += t; }
				else if (f & DISPSURF_NORAY_COLL) noray++;
			}
			Con_DPrintf("%s: %u displacements, %u collision triangles%s\n",
				mod->name, (unsigned)prv->numdisplacements, (unsigned)tris,
				hl2_dispcollision->ival ? "" : " -- DISABLED by hl2_dispcollision 0");
			if (nohull || noray)
				Con_DPrintf("%s: %u displacements (%u triangles) flagged no-hull-collision%s%s\n",
					mod->name, (unsigned)nohull, (unsigned)nohulltris,
					noray ? " -- plus ray-only opt-outs this cannot express, see Patch 250" : "",
					hl2_dispflags->ival ? "" : " -- IGNORED by hl2_dispflags 0");
			//FTESurf Patch 256.  Printed even at zero when the cvar is off, because
			//"0 re-wound" and "the switch is off" are the two things that look alike.
			if (flipped || !hl2_dispwinding->ival)
				Con_DPrintf("%s: %u of %u displacements re-wound outward for collision (%.1f%%)%s\n",
					mod->name, (unsigned)flipped, (unsigned)prv->numdisplacements,
					100.0*flipped/prv->numdisplacements,
					!hl2_dispwinding->ival ? " -- DISABLED by hl2_dispwinding 0" :
					(cvarfuncs->GetFloat("pm_sourceversion") >= 13) ? "; the player traces them as rendered (mover 13, P1630)" : "");

			/*
			Patch 256: and WHERE.  An offline reimplementation of this loader got
			the Strata strides wrong twice and produced probe points that looked
			plausible and were not, so the engine names its own: the centroid of
			the first few re-wound displacements, which is a coordinate you can
			setpos to and trace against.  Only at developer 1, only three of them.
			*/
			if (prv->numdisplacements && hl2_dispwinding->ival)
			{
				size_t pass, shown;
				//Two passes: re-wound ones, then untouched ones as controls.
				//FLAT ones only -- a steep displacement's centroid is inside the
				//surface, not above it, so a downward trace from there proves
				//nothing.  Print aamax[2], which IS a point you can stand above.
				for (pass = 0; pass < 2; pass++)
				{
					shown = 0;
					for (i = 0; i < prv->numdisplacements && shown < 3; i++)
					{
						dispinfo_t *d = &prv->displacements[i];
						vec3_t c;
						qboolean rewound = (d->cidx != d->idx);
						if (rewound != !pass)
							continue;
						if (d->aamax[2] - d->aamin[2] > 16)
							continue;					//not flat enough to aim at
						if (d->aamax[0]-d->aamin[0] < 128 || d->aamax[1]-d->aamin[1] < 128)
							continue;					//too small to hit reliably
						VectorAvg(d->aamin, d->aamax, c);
						Con_DPrintf("%s:   %s disp %u  setpos %.1f %.1f %.1f  "
							"(top %.2f, z span %.1f)\n", mod->name,
							pass ? "UNTOUCHED" : "re-wound ", (unsigned)i,
							c[0], c[1], d->aamax[2] + 64, d->aamax[2],
							d->aamax[2] - d->aamin[2]);
						shown++;
					}
				}
			}
		}
	}

	vbsp_prop_nocollide = 0;	//FTESurf Patch 262: per map, and this runs once per map
	//FTESurf Patch 262: one slot per prop is the worst case (every prop a distinct
	//model) and costs 16 bytes each for the length of this function.  Sized that way
	//rather than grown, because the alternative is a realloc inside the fill loop.
	phyprobes = 0;
	phyprobe = prv->numstaticprops ? plugfuncs->Malloc(sizeof(*phyprobe)*prv->numstaticprops) : NULL;
	phypieces = 0;	//FTESurf Patch 764, sized as phyprobe is
	phypiece = prv->numstaticprops ? plugfuncs->Malloc(sizeof(*phypiece)*prv->numstaticprops) : NULL;
	phyjob = phypiece ? plugfuncs->Malloc(sizeof(*phyjob)*prv->numstaticprops) : NULL;
	//FTESurf Patch 2150: scaled hulls only on an exe that traces BIH_MODELSCALED, and only for .phy hulls (mode 1;
	//2 and 3 are global overrides that never read the .phy's pieces)
	if (vbsp_tail2150 && hl2_propcollision->ival == 1 && phypiece)
	{
		scaledhull = plugfuncs->Malloc(sizeof(*scaledhull)*prv->numstaticprops);
		woundhull = plugfuncs->Malloc(sizeof(*woundhull)*prv->numstaticprops);
		sleaf = plugfuncs->Malloc(sizeof(*sleaf)*prv->numstaticprops);
		stree = plugfuncs->GMalloc(&mod->memgroup, sizeof(*stree));
		scaledwinding = hl2_phywinding ? hl2_phywinding->ival : 1;	//as mod_hl2.c reads it for the model's own tree
		if (!scaledhull || !woundhull || !sleaf || !stree)
		{
			plugfuncs->Free(scaledhull);
			plugfuncs->Free(woundhull);
			plugfuncs->Free(sleaf);
			scaledhull = NULL;
			woundhull = NULL;
			sleaf = NULL;
			stree = NULL;
		}
		else
		{
			memset(stree, 0, sizeof(*stree));
			Q_snprintfz(stree->name, sizeof(stree->name), "%s:scaledprops", mod->name);
			stree->type = mod->type;
			stree->loadstate = MLS_LOADED;
		}
	}
	sprpmiss = prv->numstaticprops ? plugfuncs->Malloc(sizeof(*sprpmiss)*prv->numstaticprops) : NULL;
	vbsp_stat_phyprops = vbsp_stat_phypieces = vbsp_stat_phyrefused = vbsp_stat_phyplanes = 0;
	vbsp_stat_phyfixprops = vbsp_stat_phyfixrefused = 0;	//Patch 888

	bihleafs = sub->num_brushes;
	if (hl2_dispcollision->ival)
	for (i = 0; i < prv->numdisplacements; i++)
		bihleafs += prv->displacements[i].numindexes/3;
	if (hl2_propcollision->ival)
	for (i = 0; i < prv->numstaticprops; i++)
	{
		if (prv->staticprops[i].solid)
		{
			if (prv->staticprops[i].ent.model && prv->staticprops[i].ent.model->loadstate == MLS_NOTLOADED)
				modfuncs->GetModel(prv->staticprops[i].ent.model->publicname, MLV_WARN);	//we use threads, so these'll load in time.
			bihleafs++;
		}
	}

	bihleaf = l = plugfuncs->Malloc(sizeof(*bihleaf)*bihleafs);

	//now we have enough storage, spit them out providing bounds info.
	for (i = 0; i < sub->num_brushes; i++)
	{
		q2cbrush_t *b = &prv->brushes[sub->firstbrush+i];
		VBSP_BrushLeaf(prv, l, sub->firstbrush+i);

		l->data.contents = b->contents;
		VectorCopy(b->absmins, l->mins);
		VectorCopy(b->absmaxs, l->maxs);
		l++;
	}
	if (hl2_dispcollision->ival)
	for (i = 0; i < prv->numdisplacements; i++)
	{
		dispinfo_t *d = &prv->displacements[i];
		unsigned int contents = d->contents;

		size_t j;
		VBSP_LoadingPump();	//FTESurf Patch 1259: this function is one main-thread job, 1.7 s on surf_eternity

		/*
		FTESurf Patch 250: the mapper's opt-out, applied.

		Source gates the hull sweep and the ray test separately (SURF_NOHULL_COLL
		vs SURF_NORAY_COLL, dispcoll_common.cpp:892 and :569).  A BIH leaf carries
		ONE contents word and BIH_RecursiveTrace does a single
		"node->data.contents & tr->hitcontents" against whatever mask the caller
		passed, so there is no place to put "solid to bullets, not to the player".

		So NOHULL clears every bit any solid mask tests, which also stops point
		traces -- a real divergence, and worth naming rather than burying: 1335 of
		the 2184 NOHULL displacements in the sample are NOHULL *without* NORAY, so
		this is not a theoretical case.  In a surf game nothing shoots, and the
		alternative -- leaving them solid to the player -- is the bug being fixed.

		The bits cleared are MASK_BOXSOLID's (bspfile.h:683) plus MONSTERCLIP and
		CORPSE, i.e. everything world.c:2823-2877 can put in hitcontents.  What is
		left -- TRANSLUCENT, WATER, LADDER, SKY -- is what PointContents reports,
		and a displacement you can walk through should still say what it is.
		*/
		if (hl2_dispflags->ival && (d->collflags & DISPSURF_NOHULL_COLL))
			contents &= ~(FTECONTENTS_SOLID|Q2CONTENTS_WINDOW|FTECONTENTS_PLAYERCLIP|
			              FTECONTENTS_MONSTERCLIP|FTECONTENTS_BODY|FTECONTENTS_CORPSE);

		for (j = 0; j < d->numindexes; j+=3)
		{
			index_t *v = d->cidx+j;	//FTESurf Patch 256: outward-wound, not the render copy
			vec_t *v1 = d->xyz[v[0]], *v2 = d->xyz[v[1]], *v3 = d->xyz[v[2]];

			//FTESurf Patch 1630: re-wound triangles carry their own type, traced as rendered except inside a Source mover
			//below 13; only on an exe that knows the type (pm_sourceversion >= 13), or an older one would collide with nothing.
			l->type = (d->cidx != d->idx && vbsp_dispwindtype) ? BIH_TRIANGLE_REWOUND : BIH_TRIANGLE;
			l->data.tri.xyz = d->xyz;
			l->data.tri.indexes = v;

			l->data.contents = contents;
			VectorCopy(v1, l->mins);
			VectorCopy(v1, l->maxs);
			AddPointToBounds(v2, l->mins, l->maxs);
			AddPointToBounds(v3, l->mins, l->maxs);
			l++;
		}
	}
	if (hl2_propcollision->ival)
	for (i = 0; i < prv->numstaticprops; i++)
	{
		VBSP_LoadingPump();	//Patch 1259: VBSP_PhyBrushes below is most of it
		if (!prv->staticprops[i].solid)
			continue;

		l->type = BIH_MODEL;
		l->data.mesh.model = prv->staticprops[i].ent.model;
		l->data.mesh.tr = &prv->staticprops[i].transform;

		/*
		FTESurf Patch 228: the NULL test has to come BEFORE the wait, not after it.
		The wait dereferences the model, and so did the warning that was supposed to
		catch a missing one -- from inside its own `!model` branch.  Neither had ever
		fired, because on the maps that reach this loop every prop has a model; but
		this patch brings 32k more props here, from 82 maps whose assets nobody has
		exercised, so "had never fired" stops being reassuring.
		*/
		if (!l->data.mesh.model)
		{
			Con_Printf(CON_WARNING "%s: a solid static prop has no model at all\n", mod->name);
			continue;
		}

		//*cry*
		while (l->data.mesh.model->loadstate==MLS_LOADING)
			threadfuncs->WaitForCompletion(l->data.mesh.model, &l->data.mesh.model->loadstate, MLS_LOADING);

		if (!l->data.mesh.model->funcs.NativeTrace || !l->data.mesh.model->funcs.NativeContents)
		{
			Con_Printf("%s has no collision info and must not be used as a solid static prop\n", l->data.mesh.model->name);
			VBSP_NoteStaticMissing(sprpmiss, &sprpmisses, l->data.mesh.model);	//FTESurf Patch 1604
			continue;
		}

		/*
		FTESurf Patch 262.  A prop that asks for a HULL and whose model ships no
		.phy does not collide, because in Source it does not either: no
		$collisionmodel means no vcollide means no entry in the collision list.
		Substituting the render mesh -- which is what mod_hl2.c does, and still
		does for every other use of the model -- is not a coarser hull, it is a
		hull where Source has none, made of exactly the geometry that should let
		you through.  Census over the 1310-map library, counting only props that
		ask for a hull: 34,514 of 110,959 solid props across 380 maps.  On
		surf_garden 383 of 420 -- ivory shrubs, cypresses, azaleas.

		m_Solid 2/3/4 are excluded on purpose.  Those ask for the model's bounding
		box, which Source builds from the studio bounds with no .phy involved, so
		they keep whatever shape hl2_propcollision chose for them.  That exclusion
		is the whole reason this test lives here and not in the model loader: the
		loader sees a model, and two props sharing one model can ask for different
		things.  Ten models across eight maps in the library actually do.

		Only in mode 1.  Modes 2 and 3 are deliberate global overrides and mode 0
		has already skipped every prop, so none of them should be second-guessed.
		*/
		if (hl2_propcollision->ival == 1 &&
			!(hl2_propcollision_nophy && hl2_propcollision_nophy->ival) &&
			prv->staticprops[i].solid != 2 && prv->staticprops[i].solid != 3 &&
			prv->staticprops[i].solid != 4 &&
			!VBSP_ModelHasPhy(phyprobe, &phyprobes, l->data.mesh.model))
		{
			prv->staticprops[i].nocollide = true;
			vbsp_prop_nocollide++;
			continue;
		}
		prv->staticprops[i].nocollide = false;

		//FTESurf Patch 764
		prv->staticprops[i].transform.phybrushes = NULL;
		prv->staticprops[i].transform.numphybrushes = 0;
		prv->staticprops[i].transform.phyfixbrushes = NULL;	//Patch 888
		prv->staticprops[i].transform.numphyfixbrushes = 0;
		prv->staticprops[i].transform.phyfix = false;
		if (hl2_propcollision->ival == 1 && phypiece && phyjob)
		{
			struct vbsp_phypieces_s *pc = VBSP_PhyPieces(phypiece, &phypieces, l->data.mesh.model);
			struct bihtransform_s *trn = &prv->staticprops[i].transform;
			if (pc->ok)
			{	//FTESurf Patch 2722: built together after this loop
				struct vbsp_phyjob_s *job = &phyjob[phyjobs++];
				job->mod = mod;
				job->sp = &prv->staticprops[i];
				job->pieces = phypiece;
				job->piece = pc - phypiece;
				trn->phyfix = pc->wrapped;	//Patch 888
			}
			if (scaledhull)
			{	//FTESurf Patch 2150: a prop placed at a scale also gets that scale's hull (a solid-6 prop asks for its .phy)
				const float *s = prv->staticprops[i].authscale;
				int a;
				qboolean scaled = prv->staticprops[i].solid == 6;
				for (a = 0; a < 3 && scaled; a++)
					scaled = s[a] > 0 && s[a] <= 64;	//what VBSP_LoadStaticProps let the render use
				if (scaled && !(s[0] == 1 && s[1] == 1 && s[2] == 1))
				{
					struct vbsp_scaledhull_s *h = pc->ok ? VBSP_ScaledHull(stree, scaledhull, &scaledhulls, woundhull, &woundhulls,
					                                                      scaledwinding, pc, s) : NULL;
					struct bihtransform_s *st = (h && h->twin) ? plugfuncs->GMalloc(&mod->memgroup, sizeof(*st)) : NULL;
					if (st)
					{	//this leaf keeps its scale-1 shape and box, retagged; the scaled one goes in the second tree
						struct bihleaf_s *sl = &sleaf[sleafs++];
						const vec3_t slab = {4.125f, 4.125f, 4.125f};	//com_bih.c's 4-unit back slab behind a face, and a little
						unsigned int j;
						memset(st, 0, sizeof(*st));
						memcpy(st->axis, trn->axis, sizeof(st->axis));
						VectorCopy(trn->origin, st->origin);
						//the scale-1 pieces' statistics count these too: VBSP_PhyBrushesT adds to vbsp_stat_phypieces either way
						VBSP_PhyBrushesT(mod, st, &h->old, 0, NULL, &st->phybrushes, &st->numphybrushes, NULL);
						if (pc->wrapped)
						{
							st->phyfix = true;
							if (h->fix.numledges)
								VBSP_PhyBrushesT(mod, st, &h->fix, 0, NULL, &st->phyfixbrushes, &st->numphyfixbrushes, NULL);
						}
						l->type = BIH_MODELSCALED;
						sl->type = BIH_MODEL;
						sl->data.mesh.model = h->twin;
						sl->data.mesh.tr = st;
						sl->data.contents = ~0u;	//as the prop leaves below
						//its box: the scaled triangles' box turned into place and grown by the slab, and every scaled piece's
						ClearBounds(sl->mins, sl->maxs);
						for (j = 0; j < 8; j++)
						{
							vec3_t pt, w;
							VectorSet(pt, (j&1) ? h->twin->maxs[0] : h->twin->mins[0],
							              (j&2) ? h->twin->maxs[1] : h->twin->mins[1],
							              (j&4) ? h->twin->maxs[2] : h->twin->mins[2]);
							VBSP_PhyRotate(st, pt, w);
							VectorAdd(w, st->origin, w);
							VectorSubtract(w, slab, pt);
							AddPointToBounds(pt, sl->mins, sl->maxs);
							VectorAdd(w, slab, pt);
							AddPointToBounds(pt, sl->mins, sl->maxs);
						}
						for (j = 0; j < st->numphybrushes; j++)
						{
							AddPointToBounds(st->phybrushes[j].absmins, sl->mins, sl->maxs);
							AddPointToBounds(st->phybrushes[j].absmaxs, sl->mins, sl->maxs);
						}
						for (j = 0; j < st->numphyfixbrushes; j++)
						{
							AddPointToBounds(st->phyfixbrushes[j].absmins, sl->mins, sl->maxs);
							AddPointToBounds(st->phyfixbrushes[j].absmaxs, sl->mins, sl->maxs);
						}
						scaledprops++;
					}
					else
						scaledkept++;	//no readable hull at that scale: it collides at 1, as before
				}
			}
		}

		l->data.contents = ~0u; //yuck!

		//a clever person could probably do a better job.
		l->mins[0] = prv->staticprops[i].ent.origin[0] - l->data.mesh.model->radius;
		l->mins[1] = prv->staticprops[i].ent.origin[1] - l->data.mesh.model->radius;
		l->mins[2] = prv->staticprops[i].ent.origin[2] - l->data.mesh.model->radius;
		l->maxs[0] = prv->staticprops[i].ent.origin[0] + l->data.mesh.model->radius;
		l->maxs[1] = prv->staticprops[i].ent.origin[1] + l->data.mesh.model->radius;
		l->maxs[2] = prv->staticprops[i].ent.origin[2] + l->data.mesh.model->radius;
		l++;
	}
	VBSP_PhyJobs(phyjob, phyjobs);	//FTESurf Patch 2722
	plugfuncs->Free(phyjob);

	modfuncs->BIH_Build(mod, bihleaf, l-bihleaf);
	if (vbsp_tail2150)
	{	//FTESurf Patch 2150: counted here, from this load's own leaves (SV_SourceVersion reads them)
		mod->scaledprops = scaledprops;
		mod->scaledknown = true;
		mod->scaledtree = NULL;
		if (sleafs)
		{	//the scaled hulls as a tree of their own, so the world's tree keeps its old shape for older pins
			ClearBounds(stree->mins, stree->maxs);
			for (i = 0; i < sleafs; i++)
			{
				AddPointToBounds(sleaf[i].mins, stree->mins, stree->maxs);
				AddPointToBounds(sleaf[i].maxs, stree->mins, stree->maxs);
			}
			modfuncs->BIH_Build(stree, sleaf, sleafs);
			mod->scaledtree = stree;
		}
	}
	if (stree && mod->scaledtree != stree)
		plugfuncs->GFreeAll(&stree->memgroup);	//nothing to publish: drop any twins built (stree exists only on a 2150 exe)
	plugfuncs->Free(sleaf);
	if (scaledprops || scaledkept)
		Con_Printf("%s: %u static props placed at a scale collide at it from mover 19 (%u model/scale hulls)%s\n",
			mod->name, scaledprops, (unsigned int)scaledhulls,
			scaledkept ? va("; %u with no readable hull stay at scale 1", scaledkept) : "");
	VBSP_PublishStaticMissing(mod, sprpmiss, sprpmisses);	//FTESurf Patch 1604
	plugfuncs->Free(sprpmiss);
	VBSP_BuildLightBIH(mod);
#ifdef HAVE_CLIENT
	// Only advertise warming to the engine once the world-only tree is ready.
	if (prv->srcsamples && prv->srcwide && prv->wl_trace_model)
		mod->engineflags |= MDLF_SOURCEWIDEMEMO;
#endif
	prv->vis_trace_model = NULL;	//FTESurf Patch 799
	prv->vis_built = false;
	prv->vis_basetrace = mod->funcs.NativeTrace;
	mod->funcs.NativeTrace = VBSP_TraceVisual;
	plugfuncs->Free(bihleaf);
	plugfuncs->Free(phyprobe);	//FTESurf Patch 262
	phyprobe = NULL;
	for (i = 0; i < phypieces; i++)
	{	//FTESurf Patch 764
		plugfuncs->Free(phypiece[i].old.xyz);
		plugfuncs->Free(phypiece[i].old.idx);
		plugfuncs->Free(phypiece[i].old.ledgestart);
		plugfuncs->Free(phypiece[i].fix.xyz);	//Patch 888
		plugfuncs->Free(phypiece[i].fix.idx);
		plugfuncs->Free(phypiece[i].fix.ledgestart);
	}
	plugfuncs->Free(phypiece);
	phypiece = NULL;
	for (i = 0; i < scaledhulls; i++)
	{	//FTESurf Patch 2150: the scaled points (the indices were the scale-1 pieces', freed above); twins stay with the map
		plugfuncs->Free(scaledhull[i].old.xyz);
		plugfuncs->Free(scaledhull[i].fix.xyz);
	}
	for (i = 0; i < woundhulls; i++)
	{
		plugfuncs->Free(woundhull[i].old.xyz);
		plugfuncs->Free(woundhull[i].old.idx);
		plugfuncs->Free(woundhull[i].old.ledgestart);
		plugfuncs->Free(woundhull[i].fix.xyz);
		plugfuncs->Free(woundhull[i].fix.idx);
		plugfuncs->Free(woundhull[i].fix.ledgestart);
	}
	plugfuncs->Free(scaledhull);
	plugfuncs->Free(woundhull);

	/*
	FTESurf Build 8: what the props are actually colliding against.

	DOWN HERE, not with the solidity census at the top of this function, and
	that placement is the whole reason the first version of this printed all
	zeros: the prop models are only REQUESTED by the counting loop above and
	only guaranteed finished by the WaitForCompletion in the fill loop, both of
	which run after the census block.  This is the first point at which the
	totals are final.

	"hull" is the number that matters -- how many models stopped colliding
	against their visible geometry.  See mod_phy.c.
	*/
	if (prv->numstaticprops && hl2_propcollision->ival)
		Con_DPrintf("%s: collision shapes -- %i .phy hull (%i tris), %i bbox, "
			"%i render mesh (%i unusable of which %i jointed), %i models with no .phy, "
			"%i hulls unwrapped for mover 9\n",
			mod->name, phy_stat_hull, phy_stat_tris, phy_stat_bbox,
			phy_stat_rejected, phy_stat_rejected, phy_stat_jointed,
			phy_stat_nofile, phy_stat_unwrapped);	//Patch 888: the last

	/*
	FTESurf Patch 317.  The winding census for this map's .phy hulls, and the
	line that says the hulls just moved.

	A Con_Printf rather than a DPrintf for the same reason Patch 262's is: on a
	map whose route runs over prop ramps this changes where the floor is by
	4/|n_z| units, so every recorded time on it stops being comparable, and this
	is the line the player whose PB just broke needs to find.  Only printed when
	something was actually re-wound.

	`outward` here counts faces that were ANTICLOCKWISE from outside, i.e. the
	ones that were wrong for the BIH and have been flipped.  If that is not
	essentially 100% of the total, the premise of this patch does not hold on
	this map -- say so rather than trusting the default.
	*/
	if (hl2_phywinding->ival && (phy_stat_tris_outward || phy_stat_tris_inverted))
	{
		int tot = phy_stat_tris_outward + phy_stat_tris_inverted;
		Con_Printf("%s: .phy collision hulls re-wound (hl2_phywinding %i) -- %i of %i faces "
			"(%.1f%%) were inside out and their four-unit slab has moved off the visible "
			"surface. Times on this map are not comparable with a build before Patch 317.\n",
			mod->name, hl2_phywinding->ival, phy_stat_tris_outward, tot,
			tot ? (100.0*phy_stat_tris_outward)/tot : 0.0);
	}

	/*
	FTESurf Patch 318, and a Con_Printf for the same reason as the line above:
	this one moves WORLD collision, so it is the line the player whose time just
	changed needs to find.  Only printed when a brush actually gained a plane.

	`bevelfull` is not a warning to ignore: a brush that ran out of room kept the
	superset it had, which is correct-as-before but still capable of the phantom.
	If it is ever non-zero on a real map the caps in VBSP_AddBrushBevels are too
	tight and should be raised rather than explained away.
	*/
	if (vbsp_stat_bevelbrushes || vbsp_stat_bevelfull)
		Con_Printf("%s: brush edge bevels generated (hl2_brushbevels %i) -- %i planes across "
			"%i brushes the map compiled without them%s. Box sweeps against those brushes no "
			"longer bulge along their slanted edges; times on this map are not comparable with "
			"a build before Patch 318.\n",
			mod->name, hl2_brushbevels?hl2_brushbevels->ival:1,
			vbsp_stat_bevelplanes, vbsp_stat_bevelbrushes,
			vbsp_stat_bevelfull ? va(", and %i MORE were left alone for want of room", vbsp_stat_bevelfull) : "");

	if (vbsp_tail1748 && mod->farfixknown && mod->farfixbrushes)	//FTESurf Patch 1748: an older exe's model_t has no such fields
		Con_DPrintf("%s: %u brushes beyond 32000 units given bevels built about themselves (traced from mover 16)\n",
			mod->name, mod->farfixbrushes);

	//FTESurf Patch 764
	if (vbsp_stat_phyprops || vbsp_stat_phyrefused)
		Con_Printf("%s: %u static props trace their .phy hulls as %u convex pieces (%u planes, %u KB) at pm_sourceversion 7%s.\n",
			mod->name, vbsp_stat_phyprops, vbsp_stat_phypieces, vbsp_stat_phyplanes,
			(unsigned)((vbsp_stat_phypieces*sizeof(q2cbrush_t) + vbsp_stat_phyplanes*(sizeof(mplane_t)+sizeof(q2cbrushside_t)))/1024),
			vbsp_stat_phyrefused ? va("; %u kept their triangles (a piece not convex or flat)", vbsp_stat_phyrefused) : "");
	//FTESurf Patch 888
	if (vbsp_stat_phyfixprops || vbsp_stat_phyfixrefused)
		Con_Printf("%s: %u static props' .phy hulls overflowed 16-bit indices; at pm_sourceversion 9 %u trace "
			"their pieces read unwrapped%s.\n",
			mod->name, vbsp_stat_phyfixprops + vbsp_stat_phyfixrefused, vbsp_stat_phyfixprops,
			vbsp_stat_phyfixrefused ? va(", %u their unwrapped triangles", vbsp_stat_phyfixrefused) : "");

	/*
	FTESurf Patch 262, and a real Con_Printf rather than a DPrintf: this is the
	line that says how much of the map you can now walk through, and it is the
	first thing to read when something that used to stop you stops stopping you.
	Printed whenever it is non-zero, and printed as a count of PROP INSTANCES
	because that is what the player meets -- surf_garden reads 420, surf_boreas 0.
	*/
	if (vbsp_prop_nocollide)
		Con_Printf("%s: %u static props are not solid -- their models ship no .phy, "
			"and Source does not collide a prop with no collision hull. "
			"`hl2_propcollision_nophy 1` restores the old render-mesh collision.\n",
			mod->name, vbsp_prop_nocollide);

	/*
	FTESurf Build 10: the materials that cost extra scene renders.

	A non-zero water or refract count is the answer to "why is this map slower
	than that one" -- see hl2_water.  Printed even when both are zero would be
	noise, so it is not.
	*/
	/*
	FTESurf build 11: name the map that needs an asset mount, and the command.

	CS:GO and TF2 used to be mounted permanently so that two maps out of 1308
	had their fallback textures.  That cost 13 seconds of EVERY launch -- boot
	12.0s -> 3.0s and +map 7.0s -> 3.0s with them removed, because their two big
	VPKs are 85% of the 339,103 file entries the engine indexes, and the shader
	rescan walks the whole index four times over.

	So they are unmounted (ftesurf/fs_addons.txt) and this replaces them.  Not a
	warning to be ignored: it is the only thing standing between "this map looks
	wrong" and the one line that fixes it, and it costs nothing on the 1306 maps
	that resolve.  Printed at CON_WARNING so it survives developer 0.
	*/
	/*
	FTESurf Patch 174: list them, and publish the count.

	The console line above was correct and still went unread -- reported as
	"all of surf_utopia's textures are missing, I believe the mount isn't
	working correctly", which is the right symptom and the wrong cause, and
	which the existing message answers in full.  It answers it in a place a
	player is not looking: a map load prints several hundred lines, and this was
	two of them.

	So it now names every material rather than the first (the list is what you
	want once you accept the diagnosis) and sets hl2_unresolved, which the HUD
	reads to put the count on screen where the missing textures are.  A cvar
	rather than a new stat because the plugin has no way to reach the server's
	stat table and this costs nothing on the 1306 maps that resolve.
	*/
	/*
	FTESurf Patch 231: STOP BLAMING THE ASSET PACK.

	The advice above was two hardcoded fs_load lines printed for every miss on every
	map, and it is wrong far more often than it is right.  tools/mapdeps.py --audit
	over the 1411-map library: 335 maps need an addon pack, and 593 reference content
	that NO pack supplies.  Every one of that 593 was being told to mount CS:GO or TF2.

	Both maps this was reported on are in that bucket, and neither has anything to do
	with an unmounted pack:

	  surf_aesthetic  needs CS:GO for 26 files, all 26 of which fs_automount served
	                  correctly from the asset cache.  Its ONE unresolved material is
	                  water/clear_beneath, which is in no pack, no VPK, and not in the
	                  map's own pakfile either.
	  surf_demise     has no data/mapdeps.txt line at all -- because mapdeps.py already
	                  established that no pack resolves it -- and was recommended one
	                  regardless.  Its miss is liquidpack/water/unique/
	                  water_tar_beneath.vmf, which is the $bottommaterial of the water
	                  material in its own pakfile, spelled .vmf for .vmt by the mapper
	                  and never shipped in either spelling.

	Both are the same shape: VBSP writes a water VMT's $bottommaterial into the texdata
	string table as a real texinfo, so the underside of the water is an ordinary world
	surface, and it goes missing when the mapper does not ship the material.  It is only
	visible from under the water, and no command a player can type will fix it.

	fs.c publishes what fs_automount actually did (fs_automount_state, P231), so the
	engine can now say the true thing instead of the same thing.  The ONLY state in
	which fs_load is the right answer is 3.
	*/
	//FTESurf Patch 231: remember what THIS line said.  Materials keep failing after it
	//prints -- props stream in, the HUD loads, and the previous map's cached models get
	//their shaders re-registered -- so by the time anyone types hl2_missing the running
	//total is much larger and carries names from a map they have already left.
	//surf_aesthetic: 1 here, 101 by the time the map is playable, 13 of them `gfx/` and
	//most of the rest surf_demise's props from the load before.  Both numbers are true
	//and they answer different questions, so hl2_missing reports the pair rather than
	//letting the difference look like a fault.
	vmt_census_atload = vmt_stat_missing;
	vmt_unparsed_atload = vmt_stat_unparsed;
	vmt_miss_reasons = vmt_miss_visible = 0;
	vmt_miss_quiet = false;

	if (vmt_stat_missing)
	{
		int i, shown = vmt_stat_missing;
		int state;
		char spec[MAX_QPATH*4], mapshort[MAX_QPATH], *dot;
		char nogame[1024];	//FTESurf Patch 1382
		const char *sl;
		void (*say)(const char *format, ...);	//FTESurf Patch 1560
		int listed;
		qboolean haslist, allshipped;

		//FTESurf Patch 233: classify every name we RECORDED, not just the ones about to be
		//printed -- hl2_missing shows the rest and the visible count has to cover all of them.
		vmt_miss_reasons = (vmt_stat_missing > VMT_MISSING_LIST) ? VMT_MISSING_LIST : vmt_stat_missing;
		for (i = 0; i < vmt_miss_reasons; i++)
			if ((vmt_miss_seen[i] = VBSP_MissReason(mod, vmt_stat_missing_name[i], vmt_miss_reason[i], sizeof(vmt_miss_reason[0]))))
				vmt_miss_visible++;
		//past the cap the names were never stored, so nothing can be proven inert: count them all.
		vmt_miss_visible += vmt_stat_missing - vmt_miss_reasons;

		if (shown > VMT_MISSING_SHOW)
			shown = VMT_MISSING_SHOW;

		//"maps/surf_aesthetic.bsp" -> "surf_aesthetic", which is the argument
		//fs_cache_clear takes and the name mapdeps.txt is keyed on.
		sl = strrchr(mod->name, '/');
		Q_strlcpy(mapshort, sl?sl+1:mod->name, sizeof(mapshort));
		dot = strrchr(mapshort, '.');
		if (dot)
			*dot = 0;

		state = (int)cvarfuncs->GetFloat("fs_automount_state");
		if (!cvarfuncs->GetString("fs_automount_spec", spec, sizeof(spec)))
			*spec = 0;

		//FTESurf Patch 1382: mapdeps.txt was resolved with every fs_addons.txt game mounted. One that did
		//not mount here (Markbeaton54: HL2 and CS:S on another drive) is the likelier cause, so name it and
		//drop the "never shipped" claims of states 0 and 1.
		if (!cvarfuncs->GetString("fs_addons_missing", nogame, sizeof(nogame)))
			*nogame = 0;

		//FTESurf Patch 1560: developer-only when every miss is content scripts/unshipped.txt proves this map never
		//shipped, no pack is wanted or the wanted one is mounted (states 0/1), and every game was found -- nothing
		//a player can do. Anything unlisted (a map newer than the list, a lookup fault) stays loud, and with no
		//list installed everything is as before. hl2_missing and data/missing keep the names either way.
		haslist = Mat_VMT_UnshippedLoaded();
		for (i = 0, listed = 0; i < vmt_miss_reasons; i++)
			listed += !!Mat_VMT_Unshipped(vmt_stat_missing_name[i]);
		allshipped = haslist && listed == vmt_stat_missing;	//names past VMT_MISSING_LIST were never stored, so never listed
		vmt_miss_quiet = allshipped && !*nogame && (state == 0 || state == 1);
		say = vmt_miss_quiet ? Con_DPrintf : Con_Printf;
		// Ten at most, visible ones first. Keep the game a folder hint, not a diagnosis.
		say(CON_WARNING "%s: %i material(s) did not resolve:\n", mod->name, vmt_stat_missing);
		{
			char game[64];
			int pass, printed = 0;
			for (pass = 0; pass < 2; pass++)
				for (i = 0; i < vmt_miss_reasons && printed < shown; i++)
					if (vmt_miss_seen[i] == !pass)
					{
						say(CON_WARNING "    %s  (%s; folder hint: %s)\n", vmt_stat_missing_name[i], vmt_miss_reason[i],
							VBSP_AssetGame(vmt_stat_missing_name[i], game, sizeof(game)));
						printed++;
					}
		}
		if (vmt_stat_missing > shown)
			say(CON_WARNING "    ...%i more: type ^2hl2_missing^7 in the console for the full list\n",
				vmt_stat_missing - shown);

		if (*nogame)
		{
			Con_Printf(CON_WARNING
				"  Not found on this PC: %s.  Maps take textures from these games, so that is\n"
				"  the likely cause.  If they are installed (on another drive?), type fs_steamlibs to\n"
				"  see where it looked, then fs_steamlibs add <that SteamLibrary folder>.\n", nogame);
			if (state == 0 || state == 1)
				state = -1;
		}

		switch (state)
		{
		case -1:	//P1382: said above
			break;
		case 0:	//no pack wanted: mapdeps.txt has no line for this map (censused or not -- P1560)
		case 1:	//its pack is mounted from disk
			if (!haslist)	//P1560: no scripts/unshipped.txt -- the pre-P1560 wording; P1625: developer only, hl2_missing says it
			{
				if (state == 0)
					Con_DPrintf(CON_WARNING
						"  No asset pack supplies these.  data/mapdeps.txt names none for this map,\n"
						"  which is tools/mapdeps.py having already resolved every material against\n"
						"  every pack and the map's own pakfile.  Mounting something will not bring\n"
						"  them back: this map references content that was never shipped with it.\n");
				else
					Con_DPrintf(CON_WARNING
						"  \"%s\" is already mounted for this map, so these are missing from it too.\n"
						"  The map references content that was never shipped with it.\n", spec);
				break;
			}
			if (state == 1)
				say(CON_WARNING "  \"%s\" is already mounted for this map, so these are missing from it too.\n", spec);
			if (allshipped)
				say(CON_WARNING
					"  None of these ever shipped with this map (scripts/unshipped.txt, from tools/mapdeps.py):\n"
					"  nothing to mount and nothing to fix.\n");
			else
				Con_Printf(CON_WARNING
					"  %i of these are not on scripts/unshipped.txt, the list of content this map never shipped,\n"
					"  so why they are missing is not established: the map may be newer than the list, or\n"
					"  they failed to load.  `hl2_missing` lists them.\n", vmt_stat_missing - listed);
			break;
		case 2:	//its pack is being served from <gamedir>_cache
			Con_Printf(CON_WARNING
				"  \"%s\" is being served from the asset cache for this map, so these are\n"
				"  missing from it too.  If you suspect the cache is short rather than the map,\n"
				"    fs_cache_clear %s\n"
				"  and reload -- that makes it re-prove itself against the real pack.\n",
				spec, mapshort);
			break;
		case 3:	//it names a pack that is not installed -- the one case fs_load answers
			Con_Printf(CON_WARNING
				"  This map asks for \"%s\", which is not installed here.  Mount it with:\n"
				"    fs_load %s\n"
				"  then reload the map.  See ftesurf/fs_addons.txt for why it is not mounted\n"
				"  by default.\n", spec, spec);
			break;
		default:	//4, or anything a future fs.c invents: claim nothing
			Con_Printf(CON_WARNING
				"  fs_automount did not run for this map (it is off, or data/mapdeps.txt is\n"
				"  missing), so nothing was mounted on its behalf.  Set fs_automount 1 and\n"
				"  reload, or fs_load the pack by hand.\n");
			break;
		}
	}
	VBSP_MissingFile(mod, true);
	/*
	FTESurf Patch 181: materials that WERE found and would not parse.

	Reported separately and quietly, because the fix is ours and not the
	player's.  Lumping them in with the missing list produced advice that could
	not possibly help: surf_tensor2 reported two "unresolved" materials only
	AFTER fs_automount mounted CS:GO for it, and the message asked the player to
	mount CS:GO.  What actually happens is that CS:GO's copy of the material is
	richer than the stub in the map's own pakfile and VMT_ParseBlock gives up on
	it, so the surface falls back to a default shader rather than going missing.
	*/
	if (vmt_stat_unparsed)
	{
		int i, shown = vmt_stat_unparsed;
		if (shown > VMT_MISSING_SHOW)	//P231: the storage is 256 now; the print stays readable
			shown = VMT_MISSING_SHOW;
		Con_DPrintf("%s: %i material(s) were found but did not parse (using defaults):\n",
			mod->name, vmt_stat_unparsed);
		for (i = 0; i < shown; i++)
			Con_DPrintf("    %s\n", vmt_stat_unparsed_name[i]);
		if (vmt_stat_unparsed > shown)
			Con_DPrintf("    ...and %i more\n", vmt_stat_unparsed - shown);
	}
#ifdef HAVE_CLIENT
	//Set on every load, cleared included: a map that resolves has to be able to
	//take the banner back down, and "the last map that failed" is not a fact
	//about the map you are standing in.
	cvarfuncs->SetFloat("hl2_unresolved", vmt_stat_missing);
	cvarfuncs->SetString("hl2_unresolved_first",
		vmt_stat_missing ? vmt_stat_missing_name[0] : "");
	{	//FTESurf Patch 1625: the visible ones for the banner, ';'-separated, as "<game>: <name>"
		char list[2048], game[64], one[MAX_QPATH+80];
		int i, k = 0;
		*list = 0;
		for (i = 0; i < vmt_miss_reasons && k < VMT_MISSING_SHOW; i++)
			if (vmt_miss_seen[i])
			{
				Q_snprintfz(one, sizeof(one), "%s%s: %s", k ? ";" : "", VBSP_AssetGame(vmt_stat_missing_name[i], game, sizeof(game)), vmt_stat_missing_name[i]);
				Q_strlcat(list, one, sizeof(list));
				k++;
			}
		cvarfuncs->SetString("hl2_unresolved_list", vmt_miss_quiet ? "" : list);
	}
	/*
	FTESurf Patch 233: and how many of them are on something you can look at.

	Every unresolved name used to earn the same red banner in the middle of the screen,
	including names that are in the texdata string table and on no surface at all.  The
	banner is the one a player reads, so it is the one that has to be worth reading; the
	console still lists everything, and hl2_missing still says which is which.
	*/
	//FTESurf Patch 1560: 0 when every miss is proven never shipped, which takes down CSQC's red banner and its
	//lobby report (cl_gfx.qc reads only this); hl2_unresolved keeps the raw count.
	cvarfuncs->SetFloat("hl2_unresolved_visible", vmt_miss_quiet ? 0 : vmt_miss_visible);

	/*
	FTESurf Patch 254: the map's underwater fog, published for the gamecode.

	Source takes the fog you see while submerged from the WATER MATERIAL's
	$fogcolor/$fogstart/$fogend, not from env_fog_controller -- so it is data only
	this plugin ever sees.  mat_vmt.c has parsed $fogcolor and $fogend all along
	and spent them on the hl2_water dither and #FOGTINT; $fogstart was
	recognised-and-discarded until now.

	Cvars are the channel because they are the only plugin->QC channel there is,
	and it is a proven one -- hl2_unresolved above is read straight out of CSQC by
	cl_gfx.qc for the missing-materials banner.  The gamecode hands these to the
	engine's `waterfog` command once at map load and never thinks about
	submersion again: gl_rmain.c swaps to cl.fog[FOGTYPE_WATER] by itself
	whenever RDF_UNDERWATER is set.

	Cleared when a map has no water, for the same reason the unresolved counts
	are: "the last map that had water" is not a fact about this one.
	*/
	cvarfuncs->SetString("hl2_waterfog", vmt_stat_waterfog_set ? vmt_stat_waterfog : "");
	cvarfuncs->SetFloat("hl2_waterfog_start", vmt_stat_waterfog_set ? vmt_stat_waterfogstart : 0);
	cvarfuncs->SetFloat("hl2_waterfog_end",   vmt_stat_waterfog_set ? vmt_stat_waterfogend : 0);
#endif

	/*
	FTESurf Patch 217: the TRANSLUCENT count gets to print on its own.

	This was gated on `vmt_stat_water || vmt_stat_refract`, so the translucency
	census -- which is in the same line -- was invisible on every map with no water
	and no refract material.  surf_kitsune is one: nine grid materials that decide
	whether its whole world is blended or solid, and no way to read the count that
	says which.  Diagnosing $translucent/$alpha there meant inferring the answer
	from screen brightness, which is exactly the kind of proxy that gets a wrong
	conclusion believed.
	*/
	if (vmt_stat_water || vmt_stat_refract || vmt_stat_translucent)
		Con_DPrintf("%s: %i water material(s) at hl2_water %i, %i refract at "
			"hl2_refract %i, %i translucent\n",
			mod->name, vmt_stat_water, hl2_water?hl2_water->ival:1,
			vmt_stat_refract, hl2_refract?hl2_refract->ival:1,
			vmt_stat_translucent);

	//FTESurf Patch 251: and WHICH KEYS reached vmt/water.glsl. See the note beside
	//vmt_stat_waterargs in mat_vmt.c -- a water surface does not stop the
	//shader_here trace, so this is the only place that can honestly answer it.
	//Guarded only on there BEING water: "(not recorded)" is a finding -- it means
	//the material generated somewhere this counter did not see -- and hiding it
	//behind *vmt_stat_waterargs would print nothing in exactly that case.
	if (vmt_stat_water)
		Con_DPrintf("%s: water program args %s\n", mod->name,
			*vmt_stat_waterargs ? vmt_stat_waterargs : "(not recorded)");

	/*
	FTESurf Patch 263: WindowImposter, and the classes still unimplemented.

	Two lines rather than one, because they answer different questions. The
	first says "this map uses the fake-skybox shader and here is the switch";
	the second is the blind spot itself -- a class this file does not implement
	draws as vmt/unlit with whatever texture the default-fill guessed, and until
	this patch nothing anywhere said so. The names matter more than the count:
	a number tells you something is wrong, a name tells you what to go and read.
	*/
	if (vmt_stat_imposter)
		Con_DPrintf("%s: %i WindowImposter material(s) at hl2_imposter %i\n",
			mod->name, vmt_stat_imposter, hl2_imposter?hl2_imposter->ival:1);

	/*
	FTESurf Patch 264: how many $envmap cubemaps only exist as .hdr.vtf.

	GENERATIONS, not materials, and the word is load-bearing.  This counts calls
	to Shader_GenerateFromVMT that took the fallback, and a material is generated
	again for every model skin family that names it -- so surf_agony reports 102
	against an offline census of 45 distinct references, because
	proxychains/decay_props/ramp_02.vmt and its siblings are regenerated a dozen
	times each for the props that use them.  Neither number is wrong; they count
	different things, and saying "material(s)" here would have quietly invited the
	same packed-versus-drawn conflation this build has now made twice.

	surf_bikini_bottom prints 1, which is the whole of its census entry, and
	surf_era prints nothing at all -- that silence is the control.  13,291 baked
	cubemaps in the library ship both cX_Y_Z.vtf and cX_Y_Z.hdr.vtf; if the
	fallback ever became an override, this line would appear on every HDR-compiled
	map in the library instead of on thirteen.
	*/
	if (vmt_stat_hdrenvmap)
		Con_DPrintf("%s: %i $envmap generation(s) resolved only as .hdr.vtf\n",
			mod->name, vmt_stat_hdrenvmap);

	//Patch 290.  Declined rather than emitted, because `nodepth` is a pass keyword
	//and the generic tail has no pass to put it in -- see the essay at mat_vmt.c.
	if (vmt_stat_ignorez)
		Con_DPrintf("%s: %i material(s) ask for $ignorez -- declined, no top-level depth key\n",
			mod->name, vmt_stat_ignorez);

	/*
	Patch 300.  Both numbers, not just the first: "moved" alone cannot tell a map
	with no additive materials apart from a gate that declined every one of them.

	"so far" is load-bearing and is not hedging.  This census runs at MAP LOAD and
	therefore sees only the materials the BSP itself names.  A material the CSQC
	asks for later -- every env_sprite and env_lightglow goes through
	R_BeginPolygon, which resolves by name at DRAW time -- is translated after
	this line has already printed, so it is counted in neither number.

	surf_tensor2 is the case that matters and it prints NOTHING here: its 429
	glow sprites are all CSQC-loaded and no world face references a sprite
	material, so both counters are still 0 when this runs.  The three shaders do
	move -- `[shader] sprites/light_glow03 ... prog 1` at developer 1 says so --
	but this line cannot see them.  Anyone using this number to decide whether the
	patch is active on a map will get the wrong answer on exactly the map it was
	written for; read the per-material [shader] lines instead.
	*/
	if (vmt_stat_addprog || vmt_stat_addpass || vmt_stat_unlitprog)
		Con_DPrintf("%s: %i additive material(s) on vmt/unlit so they fog to black, %i left on a pass, %i other UnlitGeneric on vmt/unlit (world materials only, so far)\n",
			mod->name, vmt_stat_addprog, vmt_stat_addpass, vmt_stat_unlitprog);

	if (vmt_stat_unknown)
	{
		int u;
		Con_DPrintf("%s: %i material(s) name a shader class this build does not implement:",
			mod->name, vmt_stat_unknown);
		for (u = 0; u < 4 && *vmt_stat_unknown_name[u]; u++)
			Con_DPrintf(" %s", vmt_stat_unknown_name[u]);
		Con_DPrintf("%s\n", (vmt_stat_unknown > u) ? " ..." : "");
	}

	/*
	FTESurf Patch 251.  Its own line rather than more columns on the one above,
	because these two answer a different question: not "what did this cost" but
	"did the map have anything for the feature to act on".  Both are rare enough
	(26 and 42 materials in a 200-map sample) that a silent zero is the expected
	case and a non-zero is the interesting one.
	*/
	if (vmt_stat_seamless || vmt_stat_bumpmap2)
		Con_DPrintf("%s: %i $seamless_scale material(s) at hl2_seamless %i, "
			"%i $bumpmap2 at hl2_bumpmap2 %i\n",
			mod->name, vmt_stat_seamless, hl2_seamless?hl2_seamless->ival:1,
			vmt_stat_bumpmap2, hl2_bumpmap2?hl2_bumpmap2->ival:1);

	/*
	FTESurf Patch 253.  The flipbook count, and how many of them are unlit.

	The split is the point, not the total: an UnlitGeneric flipbook takes a
	DIFFERENT program permutation (#UNLIT) from a lightmapped one, and getting that
	wrong is silent -- the material still animates, it is just multiplied by a
	lightmap it should never have had.  Printing the two numbers is what makes
	"49% of them are unlit" checkable per map instead of only in a static census.
	*/
	if (vmt_stat_animated)
		Con_DPrintf("%s: %i AnimatedTexture flipbook(s) at hl2_animated %i, "
			"%i of them unlit (#UNLIT, no lightmap page)\n",
			mod->name, vmt_stat_animated, hl2_animated?hl2_animated->ival:0,
			vmt_stat_animunlit);

	/*
	FTESurf.  UnlitTwoTexture, and how many of them got their proxy chain.

	The second number is the one that can go wrong quietly.  A two-layer
	material draws whether or not its PlayerProximity chain resolved, so a
	shield with a broken graph walk looks like a shield -- just one that is
	visible from across the map, which is what it looked like BEFORE any of
	this.  "4 twotexture, 0 with a distance fade" is the shape of that failure
	and it is not visible in a screenshot.
	*/
	if (vmt_stat_twotexture)
		Con_DPrintf("%s: %i UnlitTwoTexture material(s) at hl2_twotexture %i, "
			"%i with a distance fade, %i with a distance-driven frame "
			"(%i sampling the flipbook at hl2_twoframes %i, %i declined)\n",
			mod->name, vmt_stat_twotexture, hl2_twotexture?hl2_twotexture->ival:1,
			vmt_stat_proxfade, vmt_stat_proxframe,
			vmt_stat_twoframes, hl2_twoframes?hl2_twoframes->ival:1,
			vmt_stat_twoframesdecl);

	/*
	FTESurf Patch 288.  Printed whenever the map mentions colour correction AT
	ALL, including when nothing survives, because "0 active" and "no line" are
	different states and only one of them is a bug.  A grade that silently fails
	to load looks exactly like a map that was never graded.
	*/
	if (cc_seen || cc_volumes)
		Con_DPrintf("%s: %i color_correction (%i active at hl2_colourcorrection %i, "
			"%i declined for falloff, %i still disabled, %i over the %i cap), "
			"%i color_correction_volume declined\n",
			mod->name, cc_seen, cc_n, hl2_colourcorrection?hl2_colourcorrection->ival:1,
			cc_falloff, cc_disabled, cc_over, CC_MAX, cc_volumes);

#ifdef HAVE_CLIENT
	/*
	FTESurf Build 13.  Worth a line at CON_WARNING rather than DPrintf when a
	map has none: "0 cubemaps" is the state in which every env_cubemap surface
	used to reflect the SKY, and it is not obvious from looking at the map that
	the author never ran buildcubemaps.
	*/
	if (cube_stat_default)
		Con_DPrintf("%s: no env_cubemaps built -- using the map's cubemapdefault%s\n",
			mod->name, cube_stat_missing?", WHICH IS ALSO MISSING":"");
	else if (cube_stat_count)
		Con_DPrintf("%s: %i env_cubemap(s), %i whose baked VTF is missing, %i black LDR read from .hdr.vtf\n",
			mod->name, cube_stat_count, cube_stat_missing, cube_stat_hdr);
#endif

	mod->funcs.PointContents		= VBSP_PointContents;
}

/*
FTESurf Patch 780: the leaf's ambient cube at a point, as Source rebuilds it -- an
inverse-square-distance average of every sample in the leaf, 1/(d^2+1) in world units.
VRAD stores only what that blend cannot predict: CompressAmbientSampleList drops each
sample the others reproduce within 3 gamma steps (utils/vrad/leaf_ambient_lighting.cpp,
Mod_LeafAmbientColorAtPos, the engine's name for the same sum), so the nearest sample
alone is a value VRAD never meant to stand for its neighbourhood.  hl2_lt_blend 0 is
the nearest sample, exactly as before.
*/
static void VBSP_LeafAmbientCube(const mleaf_t *leaf, const struct mleaflight_s *leaflight, const vec3_t point, vec3_t out[6])
{
	const struct leaflightpoint_s *lp, *best;
	size_t i, j;
	float total = 0;

	memset(out, 0, sizeof(vec3_t)*6);
	if (!leaflight->count)
		return;
	if (hl2_lt_blend && !hl2_lt_blend->ival)
	{	//the pre-780 pick: nearest in the 0..255 leaf-fraction grid, strict tie-break
		int xyz[3];
		size_t d, bd = ~0;
		for (i = 0; i < 3; i++)
			xyz[i] = 255*(point[i] - leaf->minmaxs[i]) / (leaf->minmaxs[3+i]-leaf->minmaxs[i]);
		for (i = 0, best = lp = leaflight->point; i < (size_t)leaflight->count; i++, lp++)
		{
			int m[3];
			m[0] = xyz[0] - lp->x;
			m[1] = xyz[1] - lp->y;
			m[2] = xyz[2] - lp->z;
			d = DotProduct(m,m);
			if (bd > d)
			{
				bd = d;
				best = lp;
			}
		}
		for (j = 0; j < 6; j++)
			VectorCopy(best->rgb[j], out[j]);
		return;
	}
	for (i = 0, lp = leaflight->point; i < (size_t)leaflight->count; i++, lp++)
	{
		vec3_t pos;
		float f;
		pos[0] = leaf->minmaxs[0] + (leaf->minmaxs[3]-leaf->minmaxs[0]) * lp->x * (1.0f/255);
		pos[1] = leaf->minmaxs[1] + (leaf->minmaxs[4]-leaf->minmaxs[1]) * lp->y * (1.0f/255);
		pos[2] = leaf->minmaxs[2] + (leaf->minmaxs[5]-leaf->minmaxs[2]) * lp->z * (1.0f/255);
		VectorSubtract(pos, point, pos);
		f = 1.0f / (DotProduct(pos, pos) + 1.0f);
		total += f;
		for (j = 0; j < 6; j++)
			VectorMA(out[j], f, lp->rgb[j], out[j]);
	}
	for (j = 0; j < 6; j++)
		VectorScale(out[j], 1.0f/total, out[j]);
}

/*
===============================================================================

Rendering stuff

===============================================================================
*/

#ifdef HAVE_CLIENT
static qboolean VBSP_CullBox (vec3_t mins, vec3_t maxs)
{
	//this isn't very precise.
	//checking each plane individually can be problematic
	//if you have a large object behind the view, it can cross multiple planes, and be infront of each one at some point, yet should still be outside the view.
	//this is quite noticable with terrain where the potential height of a section is essentually infinite.
	//note that this is not a concern for spheres, just boxes.
	int		i;

	for (i = 0; i < refdef->frustum_numplanes; i++)
		if (BOX_ON_PLANE_SIDE (mins, maxs, &refdef->frustum[i]) == 2)
			return true;
	return false;
}

#include "vbsp_occluders.h"

//FTESurf Patch 2819: prop i's own box, its model's bounds turned and scaled into the world. NULL until the model is there.
static vec3_t *VBSP_PropBox(model_t *mod, vbspinfo_t *prv, size_t i, const entity_t *src)
{
	vec3_t *box;
	int a, b;
	const float scale = src->scale > 0 ? src->scale : 1;
	if (!prv->propbox)
	{
		size_t n;
		prv->propbox = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->propbox) * prv->numstaticprops);
		for (n = 0; n < prv->numstaticprops; n++)
			prv->propbox[n][0][0] = 1;
	}
	box = prv->propbox[i];
	if (box[0][0] > box[1][0])
	{
		if (!src->model || src->model->loadstate != MLS_LOADED || src->model->mins[0] > src->model->maxs[0])
			return NULL;
		VectorCopy(src->origin, box[0]);
		VectorCopy(src->origin, box[1]);
		for (a = 0; a < 3; a++)
			for (b = 0; b < 3; b++)
			{
				float v0 = src->axis[a][b] * src->model->mins[a] * scale, v1 = src->axis[a][b] * src->model->maxs[a] * scale;
				box[0][b] += min(v0, v1);
				box[1][b] += max(v0, v1);
			}
	}
	return box;
}

//FTESurf Patch 1760: an off-screen static caster within r_shadows 2's reach still throws its shadow on screen,
//so it is submitted (the main pass culls it again, gl_alias.c R_CullEntityBox).  The sun map is a cube of half-side
//r_shadows_distance centred a third of it ahead of the eye (Sh_OrthoAlignToFrustum); with its edge fade and the throw
//fade, 4/3 of it about the eye holds every caster whose shadow shows.  Patch 1762: with cascades (camera-centred,
//the outermost r_shadows_cascade_dist) that reach instead.
//FTESurf Patch 1766: a Strata cascade map (the game sets r_shadows_sunfloor from its env_cascade_light), where a caster
//out of the view's PVS still shadows what is in it -- elsewhere the lightmap holds the world's shadows and such a
//caster would shadow through floors and ceilings.  Valid after VBSP_ShadowCasterInReach has looked the cvars up.
static qboolean VBSP_CascadeMap (void)
{	//FTESurf Patch 2230: or a sun-page map (r_shadows_sunlm) whose world casts (gl_shadow.c Sh_SunBakedMap, r_shadows_worldcast)
	return (vbsp_r_shadows_sunfloor && vbsp_r_shadows_sunfloor->vec4[0] + vbsp_r_shadows_sunfloor->vec4[1] + vbsp_r_shadows_sunfloor->vec4[2] > 0) ||
		(vbsp_r_shadows_sunlm && vbsp_r_shadows_sunlm->vec4[0] + vbsp_r_shadows_sunlm->vec4[1] + vbsp_r_shadows_sunlm->vec4[2] > 0 &&
		 vbsp_r_shadows_worldcast && vbsp_r_shadows_worldcast->ival);
}
//FTESurf Patch 1889: the reach before a caster's own radius is added; false when no caster is in reach at all
static qboolean VBSP_ShadowReachBase (float *base)
{
	if (!vbsp_r_shadows)
	{	//the engine's own (renderer.c, gl_shadow.c): a NULL default only finds
		vbsp_r_shadows = cvarfuncs->GetNVFDG("r_shadows", NULL, 0, NULL, NULL);
		vbsp_r_shadows_distance = cvarfuncs->GetNVFDG("r_shadows_distance", NULL, 0, NULL, NULL);
		vbsp_r_shadows_cascades = cvarfuncs->GetNVFDG("r_shadows_cascades", NULL, 0, NULL, NULL);
		vbsp_r_shadows_cascade_dist = cvarfuncs->GetNVFDG("r_shadows_cascade_dist", NULL, 0, NULL, NULL);
		vbsp_r_shadows_slots = cvarfuncs->GetNVFDG("r_shadows_slots", NULL, 0, NULL, NULL);
		vbsp_r_shadows_sunfloor = cvarfuncs->GetNVFDG("r_shadows_sunfloor", NULL, 0, NULL, NULL);
		vbsp_r_shadows_sunlm = cvarfuncs->GetNVFDG("r_shadows_sunlm", NULL, 0, NULL, NULL);
		vbsp_r_shadows_worldcast = cvarfuncs->GetNVFDG("r_shadows_worldcast", NULL, 0, NULL, NULL);
		vbsp_r_shadows_active = cvarfuncs->GetNVFDG("r_shadows_active", NULL, 0, NULL, NULL);
		vbsp_vk_source_effects_active = cvarfuncs->GetNVFDG("vk_source_effects_active", NULL, 0, NULL, NULL);
		vbsp_r_shadows_mapsun = cvarfuncs->GetNVFDG("r_shadows_mapsun", NULL, 0, NULL, NULL);
		vbsp_r_shadows_cascade_worlddist = cvarfuncs->GetNVFDG("r_shadows_cascade_worlddist", NULL, 0, NULL, NULL);
		vbsp_r_shadows_sundir = cvarfuncs->GetNVFDG("r_shadows_sundir", NULL, 0, NULL, NULL);
	}
	if (!vbsp_r_shadows || !vbsp_r_shadows_distance || !(vbsp_r_shadows->ival == 2 || (vbsp_r_shadows->ival == -1 &&
		vbsp_r_shadows_active && vbsp_r_shadows_active->ival)))
		return false;
	if (vbsp_r_shadows->ival == -1 && vbsp_vk_source_effects_active && vbsp_vk_source_effects_active->ival)
	{
		if (!vbsp_vk_prop_shadows)
			vbsp_vk_prop_shadows = cvarfuncs->GetNVFDG("vk_source_prop_shadows", NULL, 0, NULL, NULL);
		if (!vbsp_vk_prop_shadows || !vbsp_vk_prop_shadows->ival || !refdef || refdef->recurse || refdef->capturekind)
			return false;
	}
	if (vbsp_r_shadows_cascades && vbsp_r_shadows_cascades->ival > 1 && vbsp_r_shadows_cascade_dist && !(vbsp_r_shadows_slots && vbsp_r_shadows_slots->ival > 1))
	{
		*base = vbsp_r_shadows_cascade_dist->value;
		//FTESurf Patch 2470: a sun-page map's reach (gl_shadow.c Sh_SunCascadeOuter)
		if (vbsp_r_shadows_mapsun && vbsp_r_shadows_mapsun->ival && vbsp_r_shadows_cascade_worlddist && vbsp_r_shadows_sundir &&
			vbsp_r_shadows_sundir->vec4[2] < 0 && VBSP_CascadeMap() &&
			!(vbsp_r_shadows_sunfloor && vbsp_r_shadows_sunfloor->vec4[0] + vbsp_r_shadows_sunfloor->vec4[1] + vbsp_r_shadows_sunfloor->vec4[2] > 0))
			*base = min(max(*base, vbsp_r_shadows_cascade_worlddist->value), 16384);
	}
	else
		*base = vbsp_r_shadows_distance->value * (4.0f/3);
	return true;
}
// Vulkan recovers off-camera prop shadows without lighting the rejected prop
// (the shadow-only entity skips VBSP_PropSolveLight there). Only inspect the
// common shader prefix, not shader->sort (the plugin and engine have
// different shaderpass_t layouts): vk_backend.c VKBE_SourceSunCards keeps the
// opaque surfaces and the masked cards. FTESurf Patch 2496: solid props too,
// as GL lists every prop in reach (bridge railings, rocks behind the camera).
static qboolean VBSP_ShadowCard(const entity_t *e)
{
	const galiasinfo_t *s;
	if (!e->model || e->model->type != mod_alias || e->model->loadstate != MLS_LOADED ||
		!(e->model->engineflags & MDLF_SOURCEPITCH) || (e->model->engineflags & (MDLF_NOSHADOWS|MDLF_FLAME)))
		return false;
	for (s = e->model->meshinfo; s; s = s->nextsurf)
	{
		const galiasskin_t *skin;
		const shader_t *sh;
		if (!s->ofsskins || !s->numskins || !s->numindexes)
			continue;
		skin = &s->ofsskins[(e->skinnum >= 0 && e->skinnum < s->numskins) ? e->skinnum : 0];
		if (skin->numframes != 1 || !skin->frame)
			continue;
		sh = skin->frame[0].shader;
		if (sh && !(sh->flags & (SHADER_NODRAW | SHADER_NOSHADOWS)))
			return true;
	}
	return false;
}
static qboolean VBSP_ShadowCasterInReach (const entity_t *e, float radius)
{
	vec3_t d;
	float reach;
	if (e->flags & RF_NOSHADOW)
		return false;
	if (!VBSP_ShadowReachBase(&reach))
		return false;
	reach += radius;
	VectorSubtract(e->origin, refdef->vieworg, d);
	if (!(DotProduct(d, d) < reach * reach))
		return false;
	return !(vbsp_vk_source_effects_active && vbsp_vk_source_effects_active->ival) || VBSP_ShadowCard(e);
}
// nettest: SAFE world-surface emit. A VBSP/Source world face reached by the leaf/node
// walk can have NO valid render batch: mod->nummodelsurfaces is narrowed to
// cmodels[0].numsurfaces (see ~"nummodelsurfaces = prv->cmodels[0].numsurfaces"), so
// Mod_Batches only assigns surf->sbatch + counts maxmeshes over THAT range — yet the
// walk emits any leaf-marked surface (validated only vs the LARGER loadmodel->numsurfaces).
// Blindly doing surf->sbatch->mesh[meshes++] then either deref's a NULL sbatch or overruns
// the batch's mesh[] block (sized maxmeshes*R_MAX_RECURSE), smashing an adjacent heap
// allocation header — a later malloc reads the corrupted size and tries a multi-GB request
// (the observed ~1GB->10GB-in-1s ramp, then crash, on the d1_canals team-select camera).
// Guard the write: drop the surface instead of corrupting the heap. Warns a few times at
// developer 1 so the path can be confirmed/quantified.
static int vbsp_emit_dropped = 0;
//FTESurf Patch 1911: the world being walked when the engine keeps its batch list (Surf_ChainNote), else NULL. A batch's
//first mesh of a view (meshes == firstmesh) lists it, so the engine's push/pop reset only those.
static model_t *vbsp_chainmod;
//FTESurf Patch 2307: the world being walked when the engine logs its blended faces (Surf_BlendNote), else NULL.
static model_t *vbsp_blendmod;
#define VBSP_EMIT_SURF(s) do { \
		if ((s)->sbatch && (s)->sbatch->meshes < (s)->sbatch->maxmeshes*R_MAX_RECURSE) { \
			if (vbsp_chainmod && (s)->sbatch->meshes == (s)->sbatch->firstmesh) \
				Surf_ChainNote(vbsp_chainmod, (s)->sbatch); \
			if (vbsp_blendmod) \
				Surf_BlendNote(vbsp_blendmod, (s)->sbatch); \
			(s)->sbatch->mesh[(s)->sbatch->meshes++] = (s)->mesh; } \
		else if (vbsp_emit_dropped++ < 8) \
			Con_DPrintf("[vbsp] surf-emit guard tripped: sbatch=%p meshes=%i cap=%i — surface dropped (heap overrun averted)\n", \
				(void*)(s)->sbatch, (s)->sbatch?(int)(s)->sbatch->meshes:-1, (s)->sbatch?(int)((s)->sbatch->maxmeshes*R_MAX_RECURSE):0); \
	} while(0)

// P2590: most boxes have already cleared most of the frustum at their
// ancestors. Visit only the remaining planes, in the original order. The
// mask passed to children changes only for planes wholly in front.
static inline qboolean VBSP_ClipNode(const mnode_t *node, unsigned int *clipflags)
{
	unsigned int pending = *clipflags, i = 0;
	while (pending)
	{
#if defined(__GNUC__) || defined(__clang__)
		i = __builtin_ctz(pending);
#else
		while (!(pending & (1u << i)))
			i++;
#endif
		switch (BOX_ON_PLANE_SIDE(node->minmaxs, node->minmaxs+3, &refdef->frustum[i]))
		{
		case 2:
			return false;
		case 1:
			if (hl2_clipflags->ival)
				*clipflags &= ~(1u << i);
			break;
		}
		pending &= pending - 1;
	}
	return true;
}

//FTESurf Patch 831: clipflags, one bit a frustum plane still to test. A node's box wholly in front
//of a plane holds its children's, so they skip it (BoxOnPlaneSide was 4.7% of a surf_demise frame).
static void VBSP_RecursiveWorldNode (model_t *model, mnode_t *node, unsigned int clipflags)
{
	int			c, side;
	mplane_t	*plane;
	msurface_t	*surf, **mark;
	mleaf_t		*pleaf;
	double		dot;

	int sidebit;

	if (node->contents == FTECONTENTS_SOLID)
		return;		// solid

	if ((node->visframe & vbsp_nodemask) != vbsp_nodesequence)
		return;
	if (clipflags && !VBSP_ClipNode(node, &clipflags))
		return;

// if a leaf node, draw stuff
	if (node->contents != -1)
	{
		pleaf = (mleaf_t *)node;

		// check for door connected areas
		vbsp_leaf_invis++;		//FTESurf: counted before the test, see below
		if (! (refdef->areabits[pleaf->area>>3] & (1<<(pleaf->area&7)) ) )
		{
			vbsp_leaf_areakill++;
			return;		// not visible
		}

		c = pleaf->cluster;
		if (c >= 0)
			frustumvis[c>>3] |= 1<<(c&7);

		mark = pleaf->firstmarksurface;
		c = pleaf->nummarksurfaces;

		if (c)
		{
			do
			{
				surf = *mark++;
				if (surf->flags & SURF_OFFNODE)
				{
					if (surf->visframe != vbsp_surfsequence)
					{	//only add once, it might be in multiple leafs.
						surf->visframe = vbsp_surfsequence;
						modfuncs->RenderDynamicLightmaps (surf);
						VBSP_EMIT_SURF(surf);
					}
				}
				else
					surf->visframe = vbsp_surfsequence;
			} while (--c);
		}
		return;
	}

// node is just a decision point, so go down the apropriate sides

// find which side of the node we are on
	plane = node->plane;

	switch (plane->type)
	{
	case PLANE_X:
		dot = modelorg[0] - plane->dist;
		break;
	case PLANE_Y:
		dot = modelorg[1] - plane->dist;
		break;
	case PLANE_Z:
		dot = modelorg[2] - plane->dist;
		break;
	default:
		dot = DotProduct (modelorg, plane->normal) - plane->dist;
		break;
	}

	if (dot >= 0)
	{
		side = 0;
		sidebit = 0;
	}
	else
	{
		side = 1;
		sidebit = SURF_PLANEBACK;
	}

// recurse down the children, front side first
	VBSP_RecursiveWorldNode (model, node->children[side], clipflags);

	// draw stuff
	for ( c = node->numsurfaces, surf = model->surfaces + node->firstsurface; c ; c--, surf++)
	{
		if (surf->visframe != vbsp_surfsequence)
			continue;

		if ( (surf->flags & SURF_PLANEBACK) != sidebit )
			continue;		// wrong side

		surf->visframe = 0;//vbsp_surfsequence;//-1;

		modfuncs->RenderDynamicLightmaps (surf);

		VBSP_EMIT_SURF(surf);
	}


// recurse down the back side
	VBSP_RecursiveWorldNode (model, node->children[!side], clipflags);
}

// P2584: the main view, sky room and two water views used to evict each
// other's marks every frame. Divide the existing zero-initialized visframe
// into four independent generations, leaving the sign bit unused. The tree
// and cluster membership are immutable; compare the actual PVS bytes, not
// the mutable forcedvis pointer. Frustum and area tests still run every view.
static qboolean VBSP_SelectMarks(model_t *model, const qbyte *vis, int lane)
{
	static const int masks[4] = {0xff, 0x7f00, 0x7f8000, 0x7f800000};
	static const int steps[4] = {1, 1<<8, 1<<15, 1<<23};
	vbspinfo_t *prv = model->meshinfo;
	size_t n = ((size_t)model->numclusters + 7) >> 3;
	int mask, stamp;
	qboolean match;
	if (lane == 2)
	{
		// Reflections and refractions usually alternate. Try the older
		// forced slot first. If neither matches, that's the one to replace.
		int recent = lane + prv->lastforced;
		lane = recent ^ 1;
		match = prv->marks[lane].stamp && (!n || !memcmp(prv->marks[lane].row, vis, n));
		if (!match && prv->marks[recent].stamp && (!n || !memcmp(prv->marks[recent].row, vis, n)))
		{
			lane = recent;
			match = true;
		}
		prv->lastforced = lane - 2;
	}
	else
		match = prv->marks[lane].stamp && (!n || !memcmp(prv->marks[lane].row, vis, n));
	vbsp_nodemask = mask = masks[lane];
	stamp = prv->marks[lane].stamp;
	if (match)
	{
		vbsp_nodesequence = stamp;
		return true;
	}
	if (n)
	{
		if (!prv->marks[lane].row)
			prv->marks[lane].row = plugfuncs->GMalloc(&model->memgroup, n);
		memcpy(prv->marks[lane].row, vis, n);
	}
	if (stamp == mask)
	{
		// Before reusing stamp 1, invalidate even the branches we haven't
		// reached in a long time. Other views' generations are still live.
		size_t i;
		for (i = 0; i < (size_t)model->numnodes; i++)
			model->nodes[i].visframe &= ~mask;
		for (i = 0; i < (size_t)model->numleafs; i++)
			model->leafs[i].visframe &= ~mask;
		stamp = 0;
	}
	vbsp_nodesequence = prv->marks[lane].stamp = stamp + steps[lane];
	return false;
}

static qbyte *VBSP_MarkLeaves (model_t *model, int clusters[2])
{
	vbspinfo_t	*prv = (vbspinfo_t*)model->meshinfo;
	mnode_t	*node;
	int		i;

	int cluster;
	mleaf_t	*leaf;
	qbyte *vis;

	int portal = refdef->recurse;
	//FTESurf Patch 273: each recursion level owns a cache slot. Clamped because
	//gl_backend.c stops recursing AT R_MAX_RECURSE, not below it.
	int lvl = (portal < 0) ? 0 : (portal >= R_MAX_RECURSE ? R_MAX_RECURSE-1 : portal);

	if (refdef->forcevis)
	{
		vis = refdef->forcedvis;
		prv->vcache[lvl].vis = NULL;
		if (!vis)	//nettest: forcedvis can be NULL (a degenerate portal/water mesh, or ClusterPVS returning NULL, leaves forcevis set but forcedvis NULL) — the vis[] deref below would SIGSEGV. Fall through to the whole-model "all surfaces" path (VBSP_PrepareFrame handles surfvis==NULL). This is the d1_canals spawn-in water-reflection crash.
			return NULL;
	}
	else if (hl2_novis->ival || clusters[0] == -1 || !model->vis)
		return NULL;	//use some blind whole-model thing
	else
	{
		/*
		FTESurf Patch 271 -- `portal ||` USED TO BE THE FIRST TERM ABOVE, and it
		made the 3D skybox draw the entire map.

		refdef->recurse is non-zero for every recursed view.  Mirrors, portals and
		water all hand one down together with a real PVS in refdef->forcedvis, so
		they take the branch above and are unaffected.  R_DrawSkyroom does NOT:
		gl_warp.c:361,364 clear forcevis and forcedvis before recursing, so the
		skyroom arrived here with recurse=1 and nothing else, hit `portal ||`,
		and returned NULL -- which VBSP_PrepareFrame answers by emitting EVERY
		surface in the world model (:6595-6601 below) with no PVS, no frustum and
		no area test.

		MEASURED on surf_tensor2, whose sky_camera sits in cluster 1534:

		    what the PVS at cluster 1534 admits .......      30 world faces
		    what the skyroom pass emitted .............  24,762
		    the worldspawn model's face count .........  24,762   <- exactly
		    what the MAIN view emitted, same frame ....     506

		824x what it should draw, and 49x the real view, on every frame.  The
		engine's own [world] census (r_surf.c:3994) prints `vis yes` for that pass
		and is NOT the tell -- VBSP_PrepareFrame reports *surfvis_out = frustumvis
		(:6627), which is never NULL.  The mesh COUNT is the tell, and it matched
		nummodelsurfaces to the face.

		    spawn      236 -> 545 fps    draw indices 304,787 -> 12,605
		    stage 5    320 -> 1061 fps
		    surf_tensor (no sky_camera, 61% of the geometry)   1337 fps

		THE FIX IS Q1BSP'S, VERBATIM IN SHAPE.  Q1BSP_MarkLeaves does not bail on
		a recursed view: it skips the cache, POISONS it, and computes a real PVS
		anyway (q1bsp.c:2225-2242).  That is all this does.  The poison is the
		load-bearing half -- prv->vcache.visbuf is one buffer shared by every
		recursion level, so a recursed view necessarily overwrites what the main
		view computed, and leaving vcache.vis pointing at it would serve the sky
		camera's PVS to the player's own view on the next frame.

		Why overwriting it mid-frame is nonetheless safe: the main view finishes
		consuming its own PVS before the skyroom can run.  entvis is read at
		r_surf.c:4005 (CL_LinkStaticEntities), and BE_DrawWorld -- which is what
		reaches gl_backend.c:7413 and calls R_DrawSkyroom -- is not until :4020.
		surfvis is already per-recursion (surf_frustumvis[r_refdef.recurse],
		r_surf.c:3957) and was never the problem.

		Costs one extra PVS decompression per frame on a map with a skyroom,
		against 24,762 surfaces.  A sky_camera in solid still gives cluster -1 and
		still takes the whole-model path above, so the degenerate case is exactly
		what shipped before.
		*/
		/*
		PATCH 273 REPLACES THE POISON ABOVE WITH SOMETHING THAT CACHES BOTH VIEWS.

		271's poison existed for one reason, which its own text states: the ONE
		visbuf was shared by every recursion level, so leaving vcache.vis pointing
		at it after a recursed view would serve the sky camera's PVS to the
		player's view on the next frame.  vcache is now per level, so that hazard
		is gone and both views can keep their decompressed PVS.

		Historical constraint before P2584 (VBSP_SelectMarks):
		BUT NOT THEIR NODE MARKS, and this is the trap.  node->visframe is one int
		and vbsp_nodesequence is one global, so the tree can only hold ONE view's
		marks at a time -- whichever marked last.  Simply returning early on a vis
		hit would let the main view draw against the sky camera's marks, which is
		the exact regression the poison prevented and would look like chunks of the
		map missing.  q1bsp.c:2211-2213 documents the same constraint.

		So the two halves are cached separately, which is what they always should
		have been:

		  the PVS decompression   per level, hit whenever that level's cluster
		                          pair is unchanged
		  the node marking        redone whenever the tree's marks belong to a
		                          different level than the one asking

		On a sky_camera map that still re-marks twice a frame -- but a re-mark is
		now ~82 leaf visits instead of 19,846, because of the cluster buckets
		below, so it no longer matters.  Making the marking cheap is what makes
		keeping the marks unnecessary.
		*/
		vis = prv->vcache[lvl].vis;
		if (vis &&
			prv->vcache[lvl].viewcluster[0] == clusters[0] &&
			prv->vcache[lvl].viewcluster[1] == clusters[1])
			goto remark;

		if (clusters[1] != clusters[0])	// may have to combine two clusters because of solid water boundaries
		{
			vis = VBSP_ClusterPVS (model, clusters[0], &prv->vcache[lvl].visbuf, PVM_REPLACE);
			vis = VBSP_ClusterPVS (model, clusters[1], &prv->vcache[lvl].visbuf, PVM_MERGE);
		}
		else
			vis = VBSP_ClusterPVS (model, clusters[0], &prv->vcache[lvl].visbuf, PVM_FAST);

		prv->vcache[lvl].vis = vis;
		prv->vcache[lvl].viewcluster[0] = clusters[0];
		prv->vcache[lvl].viewcluster[1] = clusters[1];
	}
remark:
	if (VBSP_SelectMarks(model, vis, refdef->forcevis ? 2 : !!lvl))
		return vis;
	vbsp_mark_runs++;

	/*
	FTESurf Patch 273 -- THIS LOOP WAS O(WHOLE MAP) TO LIGHT UP 3.6% OF IT.

	Marking is proportional to what the PVS ADMITS, not to how big the map is, so
	walk the visible clusters instead of every leaf.  The cluster->leaf buckets
	are built once at the tail of VBSP_LoadLeafs.

	WHY IT MATTERS SO MUCH MORE ON SOURCE MAPS THAN IT LOOKS.  The cache above
	returns before this loop, so a stationary camera normally pays nothing --
	surf_tensor measures 9.93us of `World walking`.  But a map with a sky_camera
	renders TWO world views per frame, and the recursed one skips the cache and
	poisons it (:6465-6470, Patch 271, and correct):

	    [world] recurse 0: area 22 cluster 6000 vis yes -> 506 meshes
	    [world] recurse 1: area  8 cluster 1534 vis yes ->  20 meshes

	so on surf_tensor2 NEITHER view can ever hit, and this loop ran twice a frame,
	standing perfectly still, for 39,692 leaf visits over 2.06MB of mleaf_t --
	each hit then chasing node->parent through a separate 1.75MB array.  `visframe`
	is at offset 4 and `cluster` at offset 72, different cache lines, so a hit
	dirties a line the scan has already passed.

	What it becomes at that same spawn: 762 byte tests (most zero, rejecting eight
	clusters each), ~219 bucket lookups and ~714 leaf visits.  The PVS row itself
	is 12 cache lines.

	THE MARKED SET IS IDENTICAL, which is the whole point -- this is arithmetic,
	not a policy change.  Every leaf with a set cluster bit is in exactly one
	bucket; leaves with cluster -1 were skipped by the old loop and are never put
	in a bucket by the precompute.  If the two ever disagree, this is a bug and
	not a tuning question.

	Historical P273 trade-off (P2584 uses four packed fields instead):
	NOT DONE, deliberately: giving each recursion level its own cache slot.  That
	needs node->visframe to become per-recursion, and R_MAX_RECURSE is 6
	(render.h:272) on a field shared with Q1/Q2/Doom -- +20 bytes on both mnode_t
	and mleaf_t, ~790KB here, an engine<->plugin ABI break, and it WIDENS the hot
	field, making the cache behaviour above worse.  q1bsp.c:2211-2213 explains the
	same trap ("we only have one 'visframe' field in nodes"), and gl_q2bsp.c has
	the multi-slot cache already (:7831-7832) and is still wrong for this reason.
	With the buckets, the double-marking simply stops being expensive.
	*/
	if (prv->clusterfirstleaf)
	{
		int nc = model->numclusters;
		int nb = (nc + 7) >> 3;		//exactly the bytes the old loop could reach
		int b, bit;
		unsigned int k, e;

		for (b = 0; b < nb; b++)
		{
			int bits = vis[b];
			if (!bits)
				continue;			//eight clusters rejected by one test
			for (bit = 0; bit < 8; bit++)
			{
				if (!(bits & (1<<bit)))
					continue;
				cluster = (b<<3) + bit;
				if (cluster >= nc)
					break;			//padding bits in the final byte
				k = prv->clusterfirstleaf[cluster];
				e = prv->clusterfirstleaf[cluster+1];
				vbsp_mark_leaves += e - k;
				for ( ; k < e; k++)
				{
					node = (mnode_t *)&model->leafs[prv->clusterleafs[k]];
					do
					{
						if ((node->visframe & vbsp_nodemask) == vbsp_nodesequence)
							break;
						node->visframe = (node->visframe & ~vbsp_nodemask) | vbsp_nodesequence;
						node = node->parent;
					} while (node);
				}
			}
		}
	}
	else
	for (i=0,leaf=model->leafs ; i<model->numleafs ; i++, leaf++)
	{
		cluster = leaf->cluster;
		if (cluster == -1)
			continue;
		vbsp_mark_leaves++;
		if (vis[cluster>>3] & (1<<(cluster&7)))
		{
			node = (mnode_t *)leaf;
			do
			{
				if ((node->visframe & vbsp_nodemask) == vbsp_nodesequence)
					break;
				node->visframe = (node->visframe & ~vbsp_nodemask) | vbsp_nodesequence;
				node = node->parent;
			} while (node);
		}
	}
	return vis;
}

/*
=================
HL2_RetintFromBaked							FTESurf Patch 163

The prop's own bake decides the colour and the level.  The leaf ambient cube
keeps only one job: which way the light comes from.

FTE lights a model as `ambient + max(dot(n,dir),0) * mul` (defaultskin.glsl:75-96
-- e_light_ambient is light_avg and e_light_mul is light_range, and yes those two
are the opposite way round from the names in VBSP_LightPointValues' own
signature).  Averaged over every possible normal that expression comes to
ambient + 0.1761*mul: a quarter from the lit hemisphere, minus a quarter of the
13/44 defaultskin applies to the unlit one.  So the split below is chosen to put
that average exactly on the baked mean.

WHY THE SPLIT IS FIXED AND MOSTLY AMBIENT, rather than borrowed from the cube.
VRAD's per-vertex bake has ALREADY integrated the directional lighting -- each
vertex colour is the finished answer for that vertex, cosine and all, and Source
applies no further N.L to it.  Reproducing our single mean as a strongly
directional term would therefore apply the shading twice: bright where the
cube's dominant direction happens to point and near-black on the other side of
the same prop, neither of which VRAD said.  Most of it has to come back as a
constant.

FS_BAKED_DIR is a presentation choice and is named as one.  At 0 the prop is
exactly its baked mean from every angle -- most faithful to the data, and flat
enough that a cylinder reads as a silhouette.  0.30 keeps enough form for the
geometry to be legible while leaving 70% of the light where the bake put it.

A consequence worth stating: this OVERRIDES hl2_lt_min for props that have a
bake, because it sets the absolute level rather than scaling it.  That is
correct -- the floor exists to rescue props whose lighting we could not
determine, and for these we now can.

FTESurf Patch 259 MAKES THE SPLIT AN ARGUMENT, AND PASSES 0 FOR PER-VERTEX
PROPS.  Every word of the paragraph above about applying the shading twice is
true; the split survives only because a single mean gives the geometry no other
way to read as solid.  When the prop carries its own per-vertex bake it has
that form already -- VRAD's, cosine and occlusion and all -- so the honest
directional fraction there is exactly zero, and any non-zero value would be
FTE's N.L multiplied on top of VRAD's.
=================
*/
#define FS_BAKED_DIR 0.30f
static void HL2_RetintFromBaked(entity_t *e, const vec3_t baked, float dirfrac)
{
	const float dmean = 0.1761f;
	vec3_t m;
	VectorScale(baked, 1/255.0f, m);
	VectorScale(m, 1.0f - dirfrac,          e->light_avg);
	VectorScale(m, dirfrac / dmean,         e->light_range);
}

qboolean HL2_CalcModelLighting(entity_t *e, model_t *clmodel, refdef_t *r_refdef, model_t *mod)
{
	vec3_t lightdir;
	vec3_t shadelight, ambientlight;
	vbspinfo_t *prv = mod->meshinfo;
	//Only the exact, unsuppressed static-prop solve gives both consumers one cube.
	qboolean combined = (mod->funcs.LightPointValues == VBSP_LightPointValues && prv &&
		prv->wl_exact && !prv->wl_suppress && hl2_lt_reusecube && hl2_lt_reusecube->ival);

	e->light_dir[0] = 0; e->light_dir[1] = 1; e->light_dir[2] = 0;
	if (combined)
		VBSP_LightPointValuesCube(mod, e->origin, shadelight, ambientlight, lightdir, e->light_cube);
	else
		mod->funcs.LightPointValues(mod, e->origin, shadelight, ambientlight, lightdir);

	e->light_dir[0] = DotProduct(lightdir, e->axis[0]);
	e->light_dir[1] = DotProduct(lightdir, e->axis[1]);
	e->light_dir[2] = DotProduct(lightdir, e->axis[2]);

	VectorNormalize(e->light_dir);

	shadelight[0] *= 1/255.0f;
	shadelight[1] *= 1/255.0f;
	shadelight[2] *= 1/255.0f;
	ambientlight[0] *= 1/255.0f;
	ambientlight[1] *= 1/255.0f;
	ambientlight[2] *= 1/255.0f;

	//calculate average and range, to allow for negative lighting dotproducts
	VectorCopy(shadelight, e->light_avg);
	VectorCopy(ambientlight, e->light_range);

	//FTESurf Patch 268 C: and the six faces themselves, for #BUMPCUBE.  Filled whatever
	//hl2_cubelight says -- that cvar decides what is compiled, and this runs once per prop
	//for the life of the map inside the light_known cache, so skipping it saves nothing.
	//Sampled at the same point as the lines above, which for a static prop is its lighting
	//origin (the caller swaps it into e->origin for exactly this call).
	if (!combined)
	{
		if (mod->funcs.LightPointValues == VBSP_LightPointValues)
			VBSP_LightPointCube(mod, e->origin, e->light_cube);
		else
			memset(e->light_cube, 0, sizeof(e->light_cube));
	}

	e->light_known = 1;
	return e->light_known-1;
}

/*
FTESurf Patch 1038: Source's detail props (client/detailobjectsystem.cpp), built into cells the first
frame that draws them.

The dprp lump (v4) is a model dictionary, a sprite dictionary (a quad and its rectangle in the map's
detail material, 32 bytes each) and 52-byte objects sorted by leaf.  66 library maps carry them, 1.25 M
objects in all (surf_castle 279 k); 97% are sprites, nearly all turning about the vertical to face the
viewer.  Source rebuilds a dynamic mesh of the near ones every frame; here every DETAIL_CELL-unit cell is
one rigid mesh made once, and vmt/detail turns and fades the sprites on the GPU, so a frame costs a draw
per visible cell and no per-object work.  Detail MODELS (type 0: 5,367 objects on 10 maps) are not
drawn; lightstyles are not applied; sway and player avoidance are off as Source's cvars default them.
*/
#define DETAIL_CELL		1024	//cells are model-table entries (gl_model.c MAX_MOD_KNOWN 8192, shared)
#define DETAIL_MAXVERTS	16000	//index_t may be 16 bits

typedef struct
{
	vec3_t	origin, angles;
	unsigned short model, leaf;
	qbyte	light[4];		//ColorRGBExp32
	unsigned int lightstyles;
	qbyte	lightstylecount, sway, shapeangle, shapesize, orientation, pad2[3], type, pad3[3];
	float	scale;
} detailobjlump_t;

typedef struct
{
	vecV_t		*xyz;
	vec3_t		*norm;
	vec2_t		*st;
	byte_vec4_t	*rgba;
	index_t		*idx;
	unsigned int nv, ni;
	vec3_t		mins, maxs;
} detailmesh_t;

static unsigned int VBSP_DetailVerts(const detailobjlump_t *o)
{
	switch (o->type)
	{
	case 1:	return 4;	//sprite
	case 2:	return 16;	//cross: four half quads
	case 3:	return 12;	//tri: three quads
	default: return 0;	//a model: not drawn
	}
}

//One quad: corners p[4] (or one anchor when off != NULL, which then holds the billboard offsets).
static void VBSP_DetailQuad(detailmesh_t *m, vec3_t p[4], vec3_t off[4], vec2_t st[4], const qbyte rgba[4])
{
	unsigned int i, b = m->nv;
	for (i = 0; i < 4; i++, m->nv++)
	{
		VectorCopy(p[i], m->xyz[m->nv]);
		if (off)
		{
			float r = fabs(off[i][0]) + fabs(off[i][1]);
			VectorCopy(off[i], m->norm[m->nv]);
			m->mins[0] = min(m->mins[0], p[i][0]-r); m->maxs[0] = max(m->maxs[0], p[i][0]+r);
			m->mins[1] = min(m->mins[1], p[i][1]-r); m->maxs[1] = max(m->maxs[1], p[i][1]+r);
			m->mins[2] = min(m->mins[2], p[i][2]-r); m->maxs[2] = max(m->maxs[2], p[i][2]+r);
		}
		else
		{
			VectorClear(m->norm[m->nv]);
			AddPointToBounds(p[i], m->mins, m->maxs);
		}
		Vector2Copy(st[i], m->st[m->nv]);
		memcpy(m->rgba[m->nv], rgba, 4);
	}
	m->idx[m->ni++] = b;	m->idx[m->ni++] = b+1;	m->idx[m->ni++] = b+2;
	m->idx[m->ni++] = b;	m->idx[m->ni++] = b+2;	m->idx[m->ni++] = b+3;
}

//DrawSwayingQuad, with no sway: o is the first corner, texture a there and b diagonally across.
static void VBSP_DetailSwayQuad(detailmesh_t *m, const vec3_t o, const vec2_t a, const vec2_t b, const vec3_t width, const vec3_t height, const qbyte rgba[4])
{
	vec3_t p[4];
	vec2_t st[4];
	VectorCopy(o, p[0]);					Vector2Set(st[0], a[0], a[1]);
	VectorAdd(o, height, p[1]);				Vector2Set(st[1], a[0], b[1]);
	VectorAdd(p[1], width, p[2]);			Vector2Set(st[2], b[0], b[1]);
	VectorAdd(o, width, p[3]);				Vector2Set(st[3], b[0], a[1]);
	VBSP_DetailQuad(m, p, NULL, st, rgba);
}

static void VBSP_DetailObject(detailmesh_t *m, const detailobjlump_t *o, const float *spr, qboolean flipped)
{
	qbyte rgba[4];
	vec2_t ul, lr, tul, tlr;
	vec3_t f, r, u, p[4], off[4], w, h;
	vec2_t st[4];
	int i;

	//GetColorModulation: TexLightToLinear, LightStyleValue(0) 1, LinearToGamma.
	for (i = 0; i < 3; i++)
	{
		float lin = o->light[i] * ldexp(1, (signed char)o->light[3]) / 255;
		rgba[i] = bound(0, pow(bound(0, lin, 1), 1/2.2) * 255 + 0.5, 255);
	}
	rgba[3] = 255;
	Vector2Set(ul, spr[0]*o->scale, spr[1]*o->scale);
	Vector2Set(lr, spr[2]*o->scale, spr[3]*o->scale);
	Vector2Set(tul, spr[4], spr[5]);
	Vector2Set(tlr, spr[6], spr[7]);

	if (o->type == 1)
	{
		if (!flipped)	//UnserializeDetailSprites/DrawTypeSprite: unflipped swaps the rectangle's x
		{
			tul[0] = spr[6];
			tlr[0] = spr[4];
		}
		Vector2Set(st[0], tul[0], tul[1]);
		Vector2Set(st[1], tul[0], tlr[1]);
		Vector2Set(st[2], tlr[0], tlr[1]);
		Vector2Set(st[3], tlr[0], tul[1]);
		if (o->orientation == 0)
		{	//fixed: the corners DrawTypeSprite walks, dx = right, dy = up of the map's angles
			modfuncs->AngleVectors(o->angles, f, r, u);
			VectorMA(o->origin, ul[0], r, p[0]);
			VectorMA(p[0], ul[1], u, p[0]);
			VectorMA(p[0], lr[1]-ul[1], u, p[1]);
			VectorMA(p[1], lr[0]-ul[0], r, p[2]);
			VectorMA(p[0], lr[0]-ul[0], r, p[3]);
			VBSP_DetailQuad(m, p, NULL, st, rgba);
		}
		else
		{	//facing the viewer: Source's dx is the viewer's LEFT, so x offsets are negated.  A sprite
			//Source sends down its fast path (DetailObjectIsFastSprite) is a symmetric quad round a fixed
			//point instead (GetSpriteMiddleBottomPosition: (ul.x+lr.x)/2 along -x), so an off-centre
			//rectangle does not swing round its origin as the view turns.
			float x0 = -ul[0], x1 = -lr[0];
			vec3_t a;
			VectorCopy(o->origin, a);
			if (o->orientation == 2 && !o->lightstylecount && !o->shapeangle && !o->shapesize && !o->sway)
			{
				a[0] -= (ul[0] + lr[0]) / 2;
				x0 = (lr[0] - ul[0]) / 2;
				x1 = -x0;
			}
			for (i = 0; i < 4; i++)
				VectorCopy(a, p[i]);
			VectorSet(off[0], x0, ul[1], o->orientation == 1);
			VectorSet(off[1], x0, lr[1], o->orientation == 1);
			VectorSet(off[2], x1, lr[1], o->orientation == 1);
			VectorSet(off[3], x1, ul[1], o->orientation == 1);
			VBSP_DetailQuad(m, p, off, st, rgba);
		}
	}
	else if (o->type == 2)
	{	//DrawTypeShapeCross: four half-width quads out from the centre line
		vec2_t mid, ll;
		float sx = (lr[0]-ul[0])/2, sy = lr[1]-ul[1];
		vec3_t top, nf, nr;
		modfuncs->AngleVectors(o->angles, f, r, u);
		VectorMA(o->origin, ul[1], u, top);
		Vector2Set(mid, (tul[0]+tlr[0])/2, tul[1]);
		Vector2Set(ll, tul[0], tlr[1]);
		VectorScale(u, sy, h);
		VectorScale(f, -sx, nf);	VBSP_DetailSwayQuad(m, top, mid, tlr, nf, h, rgba);
		VectorScale(r, -sx, nr);	VBSP_DetailSwayQuad(m, top, mid, ll, nr, h, rgba);
		VectorScale(f, sx, w);		VBSP_DetailSwayQuad(m, top, mid, ll, w, h, rgba);
		VectorScale(r, sx, w);		VBSP_DetailSwayQuad(m, top, mid, tlr, w, h, rgba);
	}
	else if (o->type == 3)
	{	//InitShapeTri + DrawTypeShapeTri: three quads at 120 degrees, tilted by shapeangle and pushed
		//out by shapesize/255 of the width; AngleMatrix's columns are forward, left, up
		float fw = lr[0]-ul[0], fh = lr[1]-ul[1];
		modfuncs->AngleVectors(o->angles, f, r, u);
		for (i = 0; i < 3; i++)
		{
			vec3_t ta, tf, tr, tu, bf, br, bu, org;	//not rf: an engine macro
			VectorSet(ta, o->shapeangle, i*120, 0);
			modfuncs->AngleVectors(ta, tf, tr, tu);
			#define DETAIL_ROT(v,out) VectorSet(out, v[0]*f[0] - v[1]*r[0] + v[2]*u[0], v[0]*f[1] - v[1]*r[1] + v[2]*u[1], v[0]*f[2] - v[1]*r[2] + v[2]*u[2])
			DETAIL_ROT(tf, bf);
			DETAIL_ROT(tr, br);
			DETAIL_ROT(tu, bu);
			#undef DETAIL_ROT
			VectorMA(o->origin, ul[0], br, org);
			VectorMA(org, ul[1], bu, org);
			VectorMA(org, o->shapesize/255.0*fw, bf, org);
			VectorScale(br, fw, w);
			VectorScale(bu, fh, h);
			VBSP_DetailSwayQuad(m, org, tul, tlr, w, h, rgba);
		}
	}
}

typedef struct { unsigned int key, idx; } detailkey_t;
static int QDECL VBSP_DetailKeyCmp(const void *a, const void *b)
{
	const detailkey_t *x = a, *y = b;
	if (x->key != y->key)
		return (x->key < y->key) ? -1 : 1;
	return (x->idx < y->idx) ? -1 : (x->idx > y->idx);
}

static void VBSP_DetailCell(model_t *world, vbspinfo_t *prv, const char *shader, unsigned int hash,
							const detailobjlump_t *objs, const float *sprdict, unsigned int numspr,
							const detailkey_t *keys, size_t first, size_t count, unsigned int nverts)
{
	detailcell_t *c = &prv->detailcells[prv->numdetailcells];
	//Named by index, so every map shares the same few model-table entries (an entry is never freed
	//before vid_restart); the surface name says whose cell it holds.
	model_t *m = modfuncs->BeginSubmodelLoad(va("*detail/%u", (unsigned)prv->numdetailcells));
	galiasinfo_t *held;
	entity_t *ent = &c->ent;
	char tag[64];
	size_t k;

	Q_snprintfz(tag, sizeof(tag), "detail %08x %u", hash, (unsigned)first);
	held = (m && (m->loadstate == MLS_LOADED || m->loadstate == MLS_LOADING)) ? (galiasinfo_t*)m->meshinfo : NULL;
	if (held && (m->type != mod_alias || strcmp(held->surfacename, tag)))
	{	//another map's cell, still loaded (a load in flight at the map change): building into it would
		//leak its VBOs and queue a second Mod_ModelLoaded, so this map takes a name of its own
		m = modfuncs->BeginSubmodelLoad(va("*detail/%u/%08x", (unsigned)prv->numdetailcells, hash));
		held = (m && (m->loadstate == MLS_LOADED || m->loadstate == MLS_LOADING)) ? (galiasinfo_t*)m->meshinfo : NULL;
		if (held && (m->type != mod_alias || strcmp(held->surfacename, tag)))
			m = NULL;
	}
	if (!m)
	{	//nothing to build under: the index still advances, or every later cell would retry these names
		memset(c, 0, sizeof(*c));
		prv->numdetailcells++;
		return;
	}
	if (!held)
	{
		galiasinfo_t *g = plugfuncs->GMalloc(&m->memgroup, sizeof(*g));
		galiasskin_t *skin = plugfuncs->GMalloc(&m->memgroup, sizeof(*skin));
		skinframe_t *frame = plugfuncs->GMalloc(&m->memgroup, sizeof(*frame));
		detailmesh_t dm;

		memset(&dm, 0, sizeof(dm));
		dm.xyz = plugfuncs->GMalloc(&m->memgroup, sizeof(*dm.xyz)*nverts);
		dm.norm = plugfuncs->GMalloc(&m->memgroup, sizeof(*dm.norm)*nverts);
		dm.st = plugfuncs->GMalloc(&m->memgroup, sizeof(*dm.st)*nverts);
		dm.rgba = plugfuncs->GMalloc(&m->memgroup, sizeof(*dm.rgba)*nverts);
		dm.idx = plugfuncs->GMalloc(&m->memgroup, sizeof(*dm.idx)*nverts*6/4);
		ClearBounds(dm.mins, dm.maxs);
		for (k = first; k < first+count; k++)
		{
			const detailobjlump_t *o = &objs[keys[k].idx];
			if (o->model < numspr)
				VBSP_DetailObject(&dm, o, sprdict + o->model*8, keys[k].idx & 1);
		}

		Q_strlcpy(g->surfacename, tag, sizeof(g->surfacename));
		g->numverts = dm.nv;
		g->ofs_skel_xyz = dm.xyz;
		g->ofs_skel_norm = dm.norm;
		g->ofs_st_array = dm.st;
		g->ofs_rgbaub = dm.rgba;
		g->ofs_indexes = dm.idx;
		g->numindexes = dm.ni;
		g->numskins = 1;
		g->ofsskins = skin;
		skin->numframes = 1;
		skin->skinspeed = 10;
		skin->frame = frame;
		Q_strlcpy(frame->shadername, shader, sizeof(frame->shadername));

		m->type = mod_alias;
		m->fromgame = fg_new;	//0 is fg_quake, and gl_shader.c consults no material loader for those
		m->meshinfo = g;
		m->numframes = 1;
		VectorCopy(dm.mins, m->mins);
		VectorCopy(dm.maxs, m->maxs);
		m->radius = RadiusFromBounds(m->mins, m->maxs);
		m->loadstate = MLS_LOADING;
		modfuncs->EndSubmodelLoad(m, MLS_LOADED);	//Mod_ModelLoaded, on the main thread: skins, VBOs
	}
	VectorCopy(m->mins, c->mins);
	VectorCopy(m->maxs, c->maxs);

	memset(ent, 0, sizeof(*ent));
	ent->model = m;
	ent->playerindex = -1;
	ent->topcolour = TOP_DEFAULT;
	ent->bottomcolour = BOTTOM_DEFAULT;
	ent->scale = 1;
	ent->flags = RF_NOSHADOW;
	Vector4Set(ent->shaderRGBAf, 1, 1, 1, 1);
	ent->framestate.g[FS_REG].lerpweight[0] = 1;
	VectorSet(ent->axis[0], 1, 0, 0);
	VectorSet(ent->axis[1], 0, 1, 0);
	VectorSet(ent->axis[2], 0, 0, 1);
	ent->light_known = 1;	//vmt/detail carries the map's baked light per vertex
	VectorSet(ent->light_avg, 1, 1, 1);
	VBSP_FindTouchedLeafs(world, &ent->pvscache, c->mins, c->maxs);
	Q_strlcpy(c->tag, tag, sizeof(c->tag));
	prv->numdetailcells++;
}

//the cell's entry still holds this cell (another map may have rebuilt it since)
static qboolean VBSP_DetailOwn(const detailcell_t *c)
{
	const model_t *m = c->ent.model;
	return m->type == mod_alias && m->meshinfo && !strcmp(((const galiasinfo_t*)m->meshinfo)->surfacename, c->tag);
}

static void VBSP_DetailBuild(model_t *mod)
{
	vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
	const qbyte *d = prv->detailraw, *end = d + prv->detailrawsize;
	int nmodels, nspr, nobj;
	float *sprdict;
	detailobjlump_t *objs;
	detailkey_t *keys;
	char shader[MAX_QPATH], mat[MAX_QPATH];
	unsigned int hash = 2166136261u, nverts, v;
	size_t i, first, maxcells;
	double t0 = plugfuncs->GetSeconds();	//a stall in the first frame that draws them

	prv->detailbuilt = true;
	prv->numdetailcells = 0;
	if (d + 4 > end)
		return;
	nmodels = LittleLong(*(const int*)d);			d += 4 + 128*(size_t)max(0, nmodels);
	if (d + 4 > end)
		return;
	nspr = LittleLong(*(const int*)d);				d += 4;
	if (nspr < 0 || d + 32*(size_t)nspr + 4 > end)
		return;
	sprdict = plugfuncs->Malloc(sizeof(float)*8*(nspr+1));
	for (i = 0; i < (size_t)nspr*8; i++)
		sprdict[i] = LittleFloat(((const float*)d)[i]);
	d += 32*(size_t)nspr;
	nobj = LittleLong(*(const int*)d);				d += 4;
	if (nobj <= 0 || d + sizeof(detailobjlump_t)*(size_t)nobj > end)
	{
		plugfuncs->Free(sprdict);
		return;
	}
	objs = plugfuncs->Malloc(sizeof(*objs)*nobj);
	memcpy(objs, d, sizeof(*objs)*nobj);			//the lump need not be aligned
	//Source: cl_detailfade 400 and cl_detaildist 1200, each lowered to the controller's (detailobjectsystem.cpp:1520)
	prv->detailfade = 400;
	prv->detailmaxd = 1200;
	if (prv->detailfadeend >= 0)
	{
		prv->detailfade = min(prv->detailfade, prv->detailfadestart);
		prv->detailmaxd = min(prv->detailmaxd, prv->detailfadeend);
	}
	if (prv->detailmaxd <= 0)
	{
		plugfuncs->Free(objs);
		plugfuncs->Free(sprdict);
		return;
	}
	Q_strlcpy(mat, prv->detailmaterial, sizeof(mat));
	if (!Q_strncasecmp(mat, "materials/", 10))
		memmove(mat, mat+10, strlen(mat+10)+1);
	modfuncs->StripExtension(mat, mat, sizeof(mat));
	Q_snprintfz(shader, sizeof(shader), "ftesurf/detail/%g/%g/%s", prv->detailmaxd, prv->detailfade, mat);
	for (i = 0; i < prv->detailrawsize; i++)
		hash = (hash ^ prv->detailraw[i]) * 16777619u;
	for (i = 0; shader[i]; i++)
		hash = (hash ^ (qbyte)shader[i]) * 16777619u;

	//cells: DETAIL_CELL cubes, objects in lump order inside each (bFlipped alternates by lump index)
	keys = plugfuncs->Malloc(sizeof(*keys)*nobj);
	for (i = 0; i < (size_t)nobj; i++)
	{
		int gx = (int)floor(LittleFloat(objs[i].origin[0]) / DETAIL_CELL) & 1023;
		int gy = (int)floor(LittleFloat(objs[i].origin[1]) / DETAIL_CELL) & 1023;
		int gz = (int)floor(LittleFloat(objs[i].origin[2]) / DETAIL_CELL) & 1023;
		keys[i].key = gx | (gy<<10) | (gz<<20);
		keys[i].idx = i;
	}
	qsort(keys, nobj, sizeof(*keys), VBSP_DetailKeyCmp);

	maxcells = 1;
	for (i = 1, v = VBSP_DetailVerts(&objs[keys[0].idx]); i < (size_t)nobj; i++)
	{
		unsigned int ov = VBSP_DetailVerts(&objs[keys[i].idx]);
		if (keys[i].key != keys[i-1].key || v + ov > DETAIL_MAXVERTS)
		{
			maxcells++;
			v = 0;
		}
		v += ov;
	}
	if (maxcells > prv->maxdetailcells)
	{
		prv->detailcells = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->detailcells)*maxcells);
		prv->maxdetailcells = maxcells;
	}

	for (first = 0, nverts = 0, i = 0; i <= (size_t)nobj; i++)
	{
		unsigned int ov = (i < (size_t)nobj) ? VBSP_DetailVerts(&objs[keys[i].idx]) : 0;
		if (i == (size_t)nobj || (i > first && (keys[i].key != keys[first].key || nverts + ov > DETAIL_MAXVERTS)))
		{
			if (nverts)
				VBSP_DetailCell(mod, prv, shader, hash, objs, sprdict, nspr, keys, first, i-first, nverts);
			first = i;
			nverts = 0;
		}
		nverts += ov;
	}
	Con_DPrintf("detail: %i objects, %i sprite shapes, %u cells in %.1f ms (%s)\n", nobj, nspr, (unsigned)prv->numdetailcells, (plugfuncs->GetSeconds() - t0) * 1000, shader);
	plugfuncs->Free(keys);
	plugfuncs->Free(objs);
	plugfuncs->Free(sprdict);
}

//What the last frame did with the cells, for detail_census.
static struct { model_t *mod; unsigned int notloaded, distant, pvs, frustum, drawn; vec3_t eye; float nearest; } vbsp_detailstat;

static void VBSP_DetailCensus_f(void)
{
	model_t *mod = vbsp_detailstat.mod;
	vbspinfo_t *prv = mod ? (vbspinfo_t*)mod->meshinfo : NULL;
	model_t *c0;

	if (!prv || !prv->detailbuilt)
	{
		Con_Printf("detail_census: no detail props built -- load a map that has them and render a frame (hl2_detail 1).\n");
		return;
	}
	c0 = prv->numdetailcells ? prv->detailcells[0].ent.model : NULL;
	Con_Printf("%s: %u cells (%s), draw distance %g fading over %g (x%g, hl2_detail_dist); last frame: %u drawn, %u beyond it, %u outside the PVS, %u off screen, %u not loaded\n",
		mod->name, (unsigned)prv->numdetailcells, prv->detailmaterial, prv->detailmaxd, prv->detailfade,
		bound(0.25, hl2_detail_dist ? hl2_detail_dist->value : 1, 8.0),
		vbsp_detailstat.drawn, vbsp_detailstat.distant, vbsp_detailstat.pvs, vbsp_detailstat.frustum, vbsp_detailstat.notloaded);
	Con_Printf("  eye %g %g %g, nearest cell %g units\n", vbsp_detailstat.eye[0], vbsp_detailstat.eye[1], vbsp_detailstat.eye[2], vbsp_detailstat.nearest < 0 ? -1 : sqrt(vbsp_detailstat.nearest));
	if (c0)
		Con_Printf("  cell 0: %s state %i, box %g %g %g .. %g %g %g\n", c0->name, c0->loadstate,
			prv->detailcells[0].mins[0], prv->detailcells[0].mins[1], prv->detailcells[0].mins[2],
			prv->detailcells[0].maxs[0], prv->detailcells[0].maxs[1], prv->detailcells[0].maxs[2]);
}

static void VBSP_DetailDraw(model_t *mod, const qbyte *surfvis, int area)
{
	vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
	int areas[2] = {1, area};
	float maxd2;
	size_t i;

	if (!prv->detailbuilt)
		VBSP_DetailBuild(mod);
	if (!refdef->recurse)	//the census is the main view's; a skyroom or water pass recurses
	{
		memset(&vbsp_detailstat, 0, sizeof(vbsp_detailstat));
		vbsp_detailstat.mod = mod;
		VectorCopy(refdef->vieworg, vbsp_detailstat.eye);
		vbsp_detailstat.nearest = -1;
	}
	maxd2 = prv->detailmaxd * bound(0.25, hl2_detail_dist ? hl2_detail_dist->value : 1, 8.0);	//P2308: vmt/detail fades at the same distance
	maxd2 *= maxd2;
	for (i = 0; i < prv->numdetailcells; i++)
	{
		detailcell_t *c = &prv->detailcells[i];
		entity_t *ent;
		vec3_t n;
		int a;

		for (a = 0; a < 3; a++)		//the nearest point of the box
			n[a] = bound(c->mins[a], refdef->vieworg[a], c->maxs[a]) - refdef->vieworg[a];
		if (!refdef->recurse && (vbsp_detailstat.nearest < 0 || DotProduct(n, n) < vbsp_detailstat.nearest))
			vbsp_detailstat.nearest = DotProduct(n, n);
		if (DotProduct(n, n) > maxd2 && i)	//the first cell is always asked for its model: a purge takes them all
		{
			vbsp_detailstat.distant += !refdef->recurse;
			continue;
		}
		if (!c->ent.model || c->ent.model->loadstate != MLS_LOADED || !VBSP_DetailOwn(c))
		{
			if (c->ent.model && (c->ent.model->loadstate == MLS_NOTLOADED ||
				(c->ent.model->loadstate == MLS_LOADED && !VBSP_DetailOwn(c))))
				prv->detailbuilt = false;	//purged (vid_restart) or rebuilt by another map: rebuilt next frame
			vbsp_detailstat.notloaded += !refdef->recurse;
			continue;
		}
		if (DotProduct(n, n) > maxd2)
		{
			vbsp_detailstat.distant += !refdef->recurse;
			continue;
		}
		if (surfvis && !VBSP_EdictInFatPVS(mod, &c->ent.pvscache, surfvis, areas))
		{
			vbsp_detailstat.pvs += !refdef->recurse;
			continue;
		}
		if (VBSP_CullBox(c->mins, c->maxs))
		{
			vbsp_detailstat.frustum += !refdef->recurse;
			continue;
		}
		ent = modfuncs->NewSceneEntity();
		if (!ent)
			break;
		*ent = c->ent;
		vbsp_detailstat.drawn += !refdef->recurse;
	}
}

//FTESurf Patch 1261: a level's PVS verdicts, NULL where there are none to keep (a forced vis: captures and portals)
static qbyte *VBSP_PVSMemo(model_t *mod, int area, const int clusters[2], const qbyte *surfvis)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	int lvl = (refdef->recurse < 0) ? 0 : (refdef->recurse >= R_MAX_RECURSE ? R_MAX_RECURSE-1 : refdef->recurse);
	size_t n = prv->numstaticprops + prv->numdisplacements;
	if (!surfvis || refdef->forcevis || !n || (hl2_pvsmemo && !hl2_pvsmemo->ival))
		return NULL;
	if (!prv->vcache[lvl].memo)
		prv->vcache[lvl].memo = plugfuncs->GMalloc(&mod->memgroup, n);
	if (prv->vcache[lvl].memovis != surfvis || prv->vcache[lvl].memocluster[0] != clusters[0] ||
		prv->vcache[lvl].memocluster[1] != clusters[1] || prv->vcache[lvl].memoarea != area ||
		prv->vcache[lvl].memoflood != prv->floodvalid || prv->vcache[lvl].memonoareas != !!map_noareas->value)
	{
		memset(prv->vcache[lvl].memo, 0, n);
		prv->vcache[lvl].memogen++;	//FTESurf Patch 1889
		prv->vcache[lvl].memovis = surfvis;
		prv->vcache[lvl].memocluster[0] = clusters[0];
		prv->vcache[lvl].memocluster[1] = clusters[1];
		prv->vcache[lvl].memoarea = area;
		prv->vcache[lvl].memoflood = prv->floodvalid;
		prv->vcache[lvl].memonoareas = !!map_noareas->value;	//VBSP_AreasConnected's override
	}
	return prv->vcache[lvl].memo;
}
//Patch 1271: an area's verdict on an unvised map. Area 0 is never culled (Source's R_CullNode); nor is one
//past numareas, which areabits does not cover.
static qboolean VBSP_UnvisedAreaVisible(const vbspinfo_t *prv, const qbyte *areabits, int a)
{
	return a <= 0 || a >= (int)prv->numareas || (areabits[a>>3] & (1<<(a&7)));
}
//An object's pair: hidden only when every area it names is (num_leafs < 0: an overflowed record, drawn).
//`none` is the record's "no second area": 0 from VBSP_FindTouchedLeafs, -1 from the static prop loader.
static qboolean VBSP_UnvisedPairVisible(const vbspinfo_t *prv, const qbyte *areabits, const pvscache_t *pc, int none)
{
	return pc->num_leafs < 0 || VBSP_UnvisedAreaVisible(prv, areabits, pc->areanum) ||
		(pc->areanum2 != none && VBSP_UnvisedAreaVisible(prv, areabits, pc->areanum2));
}
/*FTESurf Patch 2172: AN UNVISED MAP DREW EVERY FACE IN THE WORLD, EVERY FRAME.

  With no visibility lump (49 of the library's maps; bhop_anomalous is an HL1 map converted without vvis) VBSP_MarkLeaves
  returns NULL and Patch 1271's loop above marked the faces of every leaf in a visible area -- and nothing else culls
  them: no frustum test, so the whole map behind the camera was drawn too (bhop_anomalous: 9,661 world faces a frame
  whichever way you look; every leaf is in area 0, which is never culled). Source does the same walk with its frustum
  (R_RecursiveWorldNode culls by node box whatever the PVS says), and so does VBSP_RecursiveWorldNode for a vised map.

  So this is that walk: the same per-node box test against the view's frustum planes, at the leaves Patch 1271's area
  rule (area 0 and areas past numareas never culled), and the faces only MARKED, so the caller still emits them in
  surface order (Patch 1271's batching note). No vis test: there is no vis. hl2_unvisedcull 0 is the old loop.*/
static void VBSP_UnvisedWorldNode(const vbspinfo_t *prv, mnode_t *node, unsigned int clipflags)
{
	for (;;)
	{
		if (node->contents == FTECONTENTS_SOLID)
			return;
		if (clipflags && !VBSP_ClipNode(node, &clipflags))
			return;
		if (node->contents != -1)
		{	//a leaf
			mleaf_t *leaf = (mleaf_t *)node;
			msurface_t **mark;
			int k;
			if (!VBSP_UnvisedAreaVisible(prv, refdef->areabits, leaf->area))
				return;
			for (mark = leaf->firstmarksurface, k = leaf->nummarksurfaces; k > 0; k--)
				(*mark++)->visframe = vbsp_surfsequence;
			return;
		}
		VBSP_UnvisedWorldNode(prv, node->children[0], clipflags);
		node = node->children[1];
	}
}
static qboolean VBSP_UnvisedBoxInFrustum(vec3_t mins, vec3_t maxs)
{
	int i;
	for (i = 0; i < refdef->frustum_numplanes; i++)
		if (BOX_ON_PLANE_SIDE (mins, maxs, &refdef->frustum[i]) == 2)
			return false;
	return true;
}

//its verdict for one object, or the test's (kept); vbsp_pvs_why as the test leaves it
//cl: the object's own cluster list (P1235 props, P1626 displacements), or NULL for the pvscache test
static qboolean VBSP_PVSMemoTest(qbyte *memo, size_t idx, model_t *mod, const unsigned int *cl, unsigned int ncl, const pvscache_t *pvs, const qbyte *surfvis, const int *areas)
{
	qboolean vis;
	if (memo && memo[idx])
	{
		vbsp_pvs_why = memo[idx] - 1;
		return memo[idx] == 1 + VBSP_PVSWHY_VISIBLE;
	}
	vis = cl ? VBSP_ClustersVisible(cl, ncl, surfvis) : VBSP_EdictInFatPVS(mod, pvs, surfvis, areas);
	if (memo)
		memo[idx] = 1 + vbsp_pvs_why;
	return vis;
}

/*
FTESurf Patch 1889: may prop i be drawn (or cast) from some eye within `margin` of `org`, under this view's PVS memo?
False only when the prop loop would reject it for every such eye -- past its fade distance (or hl2_propdist), or loaded,
out of the view's PVS and out of the sun shadow's reach -- so a list of the trues, kept while the memo and the cvars
behind these tests stand, draws exactly what the whole walk draws. Asks the memo, as the loop does after it (same
answer). A prop whose model is not up, or whose leaves are not yet derived, stays on the list: the loop requests its
model and derives them. Distances get a unit of slack against float rounding.
*/
static qboolean VBSP_PropCandidate(model_t *mod, struct staticprop_s *sent, size_t i, qbyte *memo, const qbyte *surfvis,
	const int *areas, const vec3_t org, float margin, qboolean reachon, float reachbase, float propdist)
{
	entity_t *src = &sent->ent;
	vec3_t disp;
	float dist, r, limit = VBSP_PropFadeWorldLimit(sent->fade, propdist);
	VectorSubtract(org, src->origin, disp);
	dist = VectorLength(disp);
	//Projected size can change at the same eye (e.g. FOV); only cache world-distance exclusions.
	if (limit > 0 && dist > limit + margin + 1)
		return false;
	if (!src->model || src->model->loadstate != MLS_LOADED || src->pvscache.num_leafs == -2)
		return true;
	if (VBSP_PVSMemoTest(memo, i, mod, sent->numpvsclusters ? sent->pvsclusters : NULL, sent->numpvsclusters, &src->pvscache, surfvis, areas))
		return true;
	if (!reachon || (src->flags & RF_NOSHADOW))
		return false;	//out of its PVS, and no shadow pass would take it
	r = reachbase + src->model->radius * (src->scale > 0 ? src->scale : 1);
	return !(dist > fabs(r) + margin + 1);
}

//Patch 1096, below; also before the workers ask whether a prop has a bake (Patch 2719)
static void VBSP_PropCheckBake(vbspinfo_t *prv, struct staticprop_s *sent, entity_t *src)
{
	if (sent->hasbaked && !sent->vhvchecked && src->model &&
		src->model->loadstate == MLS_LOADED && src->model->meshinfo &&
		(src->model->engineflags & MDLF_SOURCEPITCH))	//Mod_LoadHL2Model's: its galiasinfo_t has the fields
	{
		const galiasinfo_t *g = (const galiasinfo_t*)src->model->meshinfo;
		sent->vhvchecked = true;
		if (g->haschecksum && g->mdlchecksum != sent->vhvchecksum)
		{
			sent->hasbaked = false;
			sent->vhvforeign = true;
			if (sent->vcraw)
				plugfuncs->Free(sent->vcraw);
			sent->vcraw = NULL;
			sent->vcrawverts = 0;
			sent->vcgain = 1;
			prv->lit_foreign++;
		}
	}
}

//FTESurf Patch 1364: one static prop's exact lighting solve (was inline in VBSP_PrepareFrame's prop loop).
static void VBSP_PropSolveLight(model_t *mod, vbspinfo_t *prv, struct staticprop_s *sent, entity_t *src, refdef_t *r_refdef)
{
	/*
	FTESurf Patch 152: choose the sample point BEFORE sampling, on
	whether it has anything to sample.

	This used to sample the lighting origin and then re-sample at
	the prop's own origin "if it's dark":

	    if (VectorLength(src->light_range) < 0.25)
	        HL2_CalcModelLighting(...);

	-- the right idea, which could never fire.  A miss does not come
	back dark: VBSP_LightPointValues answers a flat 192 when the leaf
	carries no ambient cube, and 192/255 = 0.75 is three times that
	threshold.  So the fallback was dead code and every prop whose
	lighting origin landed in solid stayed grey.

	Asking the leaf directly is both correct and cheaper -- one tree
	walk instead of a second full lighting solve -- and it separates
	"no data here" from "genuinely dark", which a brightness test
	cannot do.  A prop deep inside geometry can still miss both
	points; that is a real property of the map's leaf partition and
	it falls back to hl2_lt_min, which is what that is for.
	*/
	vec3_t tmp, sample;

	/*
	FTESurf Patch 1096: a bake VRAD made for ANOTHER model is not this
	prop's lighting.  VRAD stamps each sp_N.vhv with its model's
	studiohdr checksum; a map whose prop list or models changed after
	VRAD ran keeps the old files.  surf_pantheon: 791 of its 820 bakes
	carry another checksum, and painting them gave identical pillars
	different colours and stripes.  Dropped here, once, the first frame
	the model is loaded -- the prop then lights like an unbaked one.
	*/
	VBSP_PropCheckBake(prv, sent, src);

	VBSP_PropSamplePoint(mod, sent, sample);

	VectorCopy(src->origin, tmp);
	VectorCopy(sample, src->origin);
	/*
	FTESurf Patch 302 -- THE CONTROL ARM, ENFORCED BY CONSTRUCTION.

	A prop with a .vhv already carries VRAD's direct light inside the
	bake, so adding the worldlight term to it would count the same
	lights twice.  It is tempting to argue the point is moot --
	HL2_RetintFromBaked OVERWRITES light_avg and light_range rather
	than accumulating (:8026-8027), so the inflated values would be
	discarded a few lines below -- but two things survive that
	overwrite: light_dir, which the bake path deliberately keeps from
	the cube solve, and light_cube[6], which #AMBIENTCUBE and
	#BUMPCUBE read.  On surf_boreas that is 1587 of 1587 props whose
	lighting is already correct.

	So the suppression is real and it is set here rather than tested
	downstream, because here is the only place that knows which
	population this call belongs to.  Cleared immediately after: every
	OTHER caller of LightPointValues -- players, viewmodels, any
	non-prop model -- SHOULD get the direct term, exactly as Source's
	light cache gives it to them.
	*/
	prv->wl_suppress = sent->hasbaked;
	//FTESurf Patch 304: and the split fold, on the same two conditions
	//and for the same two reasons.  A static prop is the only model
	//guaranteed to render through vertexlit.glsl, which is the only
	//shader carrying the matching half-lambert ramp; and a prop with a
	//.vhv already has VRAD's own shading per vertex, so re-splitting
	//the cube under it would shade it twice.
	prv->fold_prop = !sent->hasbaked;
	prv->wl_exact = true;	//FTESurf Patch 1283: solved once for the map, so every light is traced
	HL2_CalcModelLighting(src, src->model, r_refdef, mod);
	prv->wl_exact = false;
	prv->wl_suppress = false;
	prv->fold_prop = false;
	VectorCopy(tmp, src->origin);

	//FTESurf Patch 163: VRAD already answered this question for this
	//exact prop.  Applied after, because it replaces the cube's
	//colour and level while keeping its direction and its split.
	if (sent->hasbaked)
	{
		/*
		FTESurf Patch 259.  Both halves of the per-vertex mode are
		decided here, in the block light_known already caches, so the
		per-frame cost of the whole feature is the two pointer stores
		below and nothing else.

		vc_live is the live switch: hl2_lt_baked chooses what gets
		LOADED and is latched to the map, but once the array is in
		memory turning the multiply off is free, and being able to
		A/B it against mode 1 without reloading the map is the point.
		The lighting solve is cached, so flipping it has to invalidate
		that -- see the vc_lastlive block above the prop loop.

		The directional fraction goes to 0 when the per-vertex data is
		actually bound, because VRAD's bake already contains the
		shading; see the essay on HL2_RetintFromBaked.  When it is not
		bound we are back to a single mean and the 0.30 split is what
		keeps the geometry legible.
		*/
		/*
		THE SCATTER, which happens here because here is the first
		point at which both halves exist.

		The .vhv is read at map load, when the model is still a name;
		models load on worker threads and are only guaranteed up at
		MLS_LOADED, which the loop has already checked above.  So the
		colours sit in VRAD's order until the first frame that lights
		the prop, and this moves them into ours -- once per prop for
		the life of the map, inside the same light_known cache that
		makes the rest of this free.

		Every vertex the strip groups never name is prefilled with the
		byte that reproduces the plain mean, 255/gain, so an
		unreferenced vertex draws at exactly what hl2_lt_baked 1 would
		give it rather than at the peak-normalised level.  Without
		that prefill an uncovered vertex would come out about 1/gain
		too bright, which on these models is most of a stop.
		*/
		if (sent->vcraw && !sent->vc && src->model->meshinfo)
		{
			const galiasinfo_t *first = (const galiasinfo_t*)src->model->meshinfo;
			if (first->vhvmap && first->vhvmodelverts > 0 && first->firstvert >= 0)
			{
				unsigned int nv = (unsigned int)first->vhvmodelverts;
				unsigned int nm = (unsigned int)first->vhvmapcount;
				int meanb = (int)(255.0f/sent->vcgain + 0.5f);
				qbyte *out;
				unsigned int k;
				if (meanb < 0) meanb = 0;
				if (meanb > 255) meanb = 255;
				out = plugfuncs->GMalloc(&mod->memgroup, nv*4);
				for (k = 0; k < nv; k++)
				{
					out[k*4+0] = out[k*4+1] = out[k*4+2] = (qbyte)meanb;
					out[k*4+3] = (((vbspinfo_t*)mod->meshinfo)->bspversion >= 25) ? 0 : 255;	//FTESurf Patch 1780: no baked sun on a vertex the file does not cover
				}
				if (nm > sent->vcrawverts)
					nm = sent->vcrawverts;	//a shorter file colours what it can
				for (k = 0; k < nm; k++)
				{
					unsigned int d = (unsigned int)first->vhvmap[k];
					if (d >= nv)
						continue;			//already rejected at build time; belt
					out[d*4+0] = sent->vcraw[k*4+0];
					out[d*4+1] = sent->vcraw[k*4+1];
					out[d*4+2] = sent->vcraw[k*4+2];
					out[d*4+3] = sent->vcraw[k*4+3];	//FTESurf Patch 1780
				}
				sent->vc = out;
				sent->vcverts = nv;
			}
			plugfuncs->Free(sent->vcraw);	//either scattered, or this model will never take it
			sent->vcraw = NULL;
		}

		if (sent->vc && vbsp_vc_live)
		{
			//FTESurf Patch 296: the 0.0f is now a cvar, still
			//defaulting to 0.0f.  It is here rather than hard-coded
			//because this is the one arm the bumped-rock report
			//lands on, and being able to move it live at a fixed
			//vantage is worth more than the literal.  It cannot fix
			//that report -- the term is per-VERTEX against the
			//geometric normal (vertexlit.glsl:109-123), so no value
			//of it reaches a normal map -- but it does decide
			//whether a baked prop has any silhouette at all.
			float bd = hl2_lt_baked_dir ? hl2_lt_baked_dir->value : 0.0f;
			if (bd < 0) bd = 0;
			if (bd > 1) bd = 1;	//above 1 makes light_avg negative
			src->vertlightbytes = sent->vc;
			src->vertlightverts = (int)sent->vcverts;
			HL2_RetintFromBaked(src, sent->baked, bd);
		}
		else
		{
			/*
			Falling back to the mean, which means undoing the peak gain:
			sent->baked has carried it since the .vhv loaded, whether or
			not the scatter ever succeeded.  Keyed on the gain and not on
			sent->vc, because a prop whose model turned out to have no
			scatter table has the gain and no array -- and reading that as
			mode 1 without dividing would draw it most of a stop too
			bright, which is the one thing the fallback must not do.
			vcgain is 1 whenever no gain was applied, so this is safe to
			do unconditionally.
			*/
			vec3_t mean;
			src->vertlightbytes = NULL;
			src->vertlightverts = 0;
			VectorScale(sent->baked, 1.0f/sent->vcgain, mean);
			HL2_RetintFromBaked(src, mean, FS_BAKED_DIR);
		}
	}
}

/*
FTESurf Patch 1364: solve every static prop's lighting before it is first seen.  The lazy solve in the
prop loop traced every worldlight for each newly visible prop inside the frame that saw it: bhop_ceaseless
spent 231 ms of one frame on 22 of them (P1358 halved the work, ~67 ms stayed).  The solve does not read the
view, so its answer is the same whenever it runs.  Once per map load (prv->lightwarm_done), in its first
frame: every prop model is requested and waited for (as VBSP_BuildVisualBIH does, at most 10 s), then
every prop is solved, within hl2_lt_prewarm ms.  A later lighting change re-solves lazily, as before.
*/
static cvar_t *hl2_lt_prewarm;
static struct {int solved, left, waiting, props, unlit; double ms, waitms, tracems; unsigned int lazy; double lazyms;} vbsp_lightwarm;
/*FTESurf Patch 2232: once the props are lit, name each distinct way they will be drawn to the engine (FTESurfMapReady/1):
  model, skin and body, with and without baked per-vertex light, and as an instanced run where the model is placed more
  than once, so those shader permutations compile now and not at first sight mid-run.*/
static const struct staticprop_s *vbsp_predict_props;
static int QDECL VBSP_PropPredictOrder(const void *a, const void *b)
{
	const entity_t *x = &vbsp_predict_props[*(const int*)a].ent, *y = &vbsp_predict_props[*(const int*)b].ent;
	int vx = !!x->vertlightbytes, vy = !!y->vertlightbytes;
	if (x->model != y->model)
		return (x->model < y->model) ? -1 : 1;
	if (x->skinnum != y->skinnum)
		return x->skinnum - y->skinnum;
	if (x->body != y->body)
		return x->body - y->body;
	return vx - vy;
}
static void VBSP_PropPredict(vbspinfo_t *prv)
{
	int *order, i, j, k, f, n = 0, sent = 0;
	qboolean instancing = cvarfuncs->GetFloat("r_instancing") != 0;
	if (!mapreadyfuncs || !prv->numstaticprops)
		return;
	order = plugfuncs->Malloc(sizeof(*order) * prv->numstaticprops);
	for (i = 0; i < (int)prv->numstaticprops; i++)
		if ((prv->staticprops[i].ent.light_known == 1 || prv->staticprops[i].ent.light_known == 2) && prv->staticprops[i].ent.model &&
			prv->staticprops[i].ent.model->loadstate == MLS_LOADED)
			order[n++] = i;
	vbsp_predict_props = prv->staticprops;
	qsort(order, n, sizeof(*order), VBSP_PropPredictOrder);
	for (i = 0; i < n; i = j)
	{	//one model/skin/body: its copies, those with baked light last
		const entity_t *e = &prv->staticprops[order[i]].ent;
		for (j = i + 1; j < n; j++)
		{
			const entity_t *o = &prv->staticprops[order[j]].ent;
			if (o->model != e->model || o->skinnum != e->skinnum || o->body != e->body)
				break;
		}
		for (k = i; k < j; k = f)
		{	//one call per lighting form; an instanced run never mixes forms (GLBE_InstanceSame)
			entity_t *c = &prv->staticprops[order[k]].ent;
			for (f = k + 1; f < j && !!prv->staticprops[order[f]].ent.vertlightbytes == !!c->vertlightbytes; f++)
				;
			mapreadyfuncs->PredictEntity(c, PLUGMAPREADY_MORE | (c->vertlightbytes ? PLUGMAPREADY_VC : 0));
			if (instancing && f - k > 1)
				mapreadyfuncs->PredictEntity(c, PLUGMAPREADY_MORE | PLUGMAPREADY_INSTANCED | (c->vertlightbytes ? PLUGMAPREADY_VC : 0));
			sent++;
		}
	}
	mapreadyfuncs->PredictEntity(NULL, 0);	//Patch 2821: that was the last one
	plugfuncs->Free(order);
	Con_DPrintf("hl2_lt_prewarm: %i prop forms named for shader warm-up\n", sent);
}

/*FTESurf Patch 2719: which world lights reach each prop, traced on every core before the solve above it adds them up on
  this thread, light by light in the lump's order: the sums are the same bits. NULL: one core, nothing to trace, or
  hl2_lt_workers 0. A prop not reached by `until` is traced by its own solve, as before.*/
static cvar_t *hl2_lt_workers;
struct vbsp_propseen_s
{
	qboolean want, done;
	vec3_t point;
	unsigned int count, *light;	//indices into prv->worldlights, ascending
};
static float VBSP_WorldLightRatio(const struct vworldlight_s *wl, const vec3_t point, vec3_t dir);
static qboolean VBSP_WorldLightVisible(model_t *mod, const vec3_t point, const struct vworldlight_s *wl);
typedef struct
{
	model_t *mod;
	vbspinfo_t *prv;
	struct vbsp_propseen_s *seen;
	double until;
	pvsbuffer_t pvs[PARALLEL_MAX];
	int pvscluster[PARALLEL_MAX];
	unsigned int *list[PARALLEL_MAX];
} vbsp_proptrace_t;
static void QDECL VBSP_PropTraceJob(void *arg, int worker, int idx)
{
	vbsp_proptrace_t *t = arg;
	model_t *mod = t->mod;
	vbspinfo_t *prv = t->prv;
	const struct staticprop_s *sent = &prv->staticprops[idx];
	struct vbsp_propseen_s *seen = &t->seen[idx];
	int leafnum, cluster;
	unsigned int i, n = 0;
	const qbyte *vis;
	if (!seen->want || plugfuncs->GetSeconds() >= t->until)
		return;
	VBSP_PropSamplePoint(mod, sent, seen->point);
	leafnum = VBSP_PointLeafnum(mod, seen->point);
	if (leafnum < 0 || leafnum >= mod->numleafs)
		return;
	cluster = mod->leafs[leafnum].cluster;
	if (cluster < 0 || cluster >= mod->numclusters)
		return;
	if (!t->list[worker])
	{
		t->list[worker] = malloc(sizeof(*t->list[worker]) * prv->numworldlights);
		t->pvs[worker].buffer = malloc(mod->pvsbytes);	//its own, so VBSP_ClusterPVS has nothing to grow
		t->pvs[worker].buffersize = mod->pvsbytes;
		t->pvscluster[worker] = -2;
	}
	if (!t->list[worker] || !t->pvs[worker].buffer)
		return;
	if (t->pvscluster[worker] != cluster)
	{
		VBSP_ClusterPVS(mod, cluster, &t->pvs[worker], PVM_REPLACE);
		t->pvscluster[worker] = cluster;
	}
	vis = t->pvs[worker].buffer;
	for (i = 0; i < prv->numworldlights; i++)
	{	//the loop of VBSP_AddWorldLightCube
		const struct vworldlight_s *wl = &prv->worldlights[i];
		vec3_t dir;
		int c = wl->cluster;
		if (c >= mod->numclusters || !(vis[c>>3] & (1<<(c&7))))
			continue;
		if (VBSP_WorldLightRatio(wl, seen->point, dir) <= 0)
			continue;
		if (VBSP_WorldLightVisible(mod, seen->point, wl))
			t->list[worker][n++] = i;
	}
	seen->light = malloc(sizeof(*seen->light) * (n ? n : 1));
	if (!seen->light)
		return;
	memcpy(seen->light, t->list[worker], sizeof(*seen->light) * n);
	seen->count = n;
	seen->done = true;
}
static struct vbsp_propseen_s *VBSP_PropTraceLights(model_t *mod, vbspinfo_t *prv, double until)
{
	vbsp_proptrace_t t;
	int i, wanted = 0;
	if (!parallelfuncs || !hl2_lt_workers->ival || !prv->numstaticprops || !prv->numworldlights || !prv->worldlights || !prv->leaflight ||
		!hl2_lt_worldlight || !hl2_lt_worldlight->ival || !hl2_lt_occlusion || !hl2_lt_occlusion->ival ||
		!prv->wl_trace_model || mod->loadstate != MLS_LOADED)
		return NULL;
	memset(&t, 0, sizeof(t));
	t.mod = mod;
	t.prv = prv;
	t.until = until;
	t.seen = calloc(prv->numstaticprops, sizeof(*t.seen));
	if (!t.seen)
		return NULL;
	for (i = 0; i < prv->numstaticprops; i++)
	{
		struct staticprop_s *sent = &prv->staticprops[i];
		entity_t *src = &sent->ent;
		if (src->light_known || !src->model || src->model->loadstate != MLS_LOADED)
			continue;
		VBSP_PropCheckBake(prv, sent, src);
		//a prop with VRAD's own bake only takes these into its cube under hl2_cubelight (VBSP_LightPointCube)
		if (sent->hasbaked && !(hl2_cubelight && hl2_cubelight->ival))
			continue;
		t.seen[i].want = true;
		wanted++;
	}
	if (wanted)
		parallelfuncs->For(VBSP_PropTraceJob, &t, prv->numstaticprops);
	for (i = 0; i < PARALLEL_MAX; i++)
	{
		free(t.list[i]);
		free(t.pvs[i].buffer);
	}
	return t.seen;
}

static void VBSP_PropLightWarm(model_t *mod, vbspinfo_t *prv, refdef_t *r_refdef)
{
	double t0, tw = plugfuncs->GetSeconds(), limit = hl2_lt_prewarm->value / 1000.0;
	int i, unlit = 0;
	unsigned int sum = 2166136261u;
	struct vbsp_propseen_s *seen;
	vbsp_lightwarm.solved = vbsp_lightwarm.left = vbsp_lightwarm.waiting = 0;
	//request every model first so they load in parallel, then wait: props are solved in this one frame,
	//not in whichever later frame each model arrives (where every copy would be solved at once)
	for (i = 0; i < prv->numstaticprops; i++)
	{
		entity_t *src = &prv->staticprops[i].ent;
		if (!src->light_known && src->model && src->model->loadstate == MLS_NOTLOADED)
			modfuncs->GetModel(src->model->publicname, MLV_WARN);
	}
	for (i = 0; i < prv->numstaticprops && plugfuncs->GetSeconds() - tw < 10; i++)
	{	//at most 10 s; a prop whose model is still loading after that lights lazily
		entity_t *src = &prv->staticprops[i].ent;
		if (!src->light_known && src->model)
			while (src->model->loadstate == MLS_LOADING)
				threadfuncs->WaitForCompletion(src->model, &src->model->loadstate, MLS_LOADING);
	}
	t0 = plugfuncs->GetSeconds();	//the budget is for solving, not for the wait
	vbsp_lightwarm.waitms = (t0 - tw) * 1000;
	seen = VBSP_PropTraceLights(mod, prv, t0 + limit*0.75);	//time left for the props it does not reach
	vbsp_lightwarm.tracems = (plugfuncs->GetSeconds() - t0) * 1000;
	for (i = 0; i < prv->numstaticprops; i++)
	{
		struct staticprop_s *sent = &prv->staticprops[i];
		entity_t *src = &sent->ent;
		if (src->light_known)
			continue;
		if (!src->model || src->model->loadstate == MLS_FAILED)
			continue;	//the lazy path never lights it either
		unlit++;
		if (src->model->loadstate != MLS_LOADED)
		{
			vbsp_lightwarm.waiting++;
			continue;
		}
		if (!(seen && seen[i].done) && plugfuncs->GetSeconds() - t0 >= limit)
		{	//what has its rays costs next to nothing more
			vbsp_lightwarm.left++;
			continue;
		}
		prv->wl_seen = seen && seen[i].done ? &seen[i] : NULL;
		VBSP_PropSolveLight(mod, prv, sent, src, r_refdef);
		prv->wl_seen = NULL;
		vbsp_lightwarm.solved++;
		unlit--;
	}
	if (seen)
	{
		for (i = 0; i < prv->numstaticprops; i++)
			free(seen[i].light);
		free(seen);
	}
	vbsp_lightwarm.ms = (plugfuncs->GetSeconds() - t0) * 1000;
	vbsp_lightwarm.props = (int)prv->numstaticprops;
	vbsp_lightwarm.unlit = unlit;
	prv->lightwarm_done = true;	//once per load; what is left (over budget, never loaded) lights lazily
	VBSP_PropPredict(prv);
	for (i = 0; i < prv->numstaticprops; i++)
	{	//FNV-1a of every prop's light, to compare hl2_lt_workers 0 and 1 by
		const entity_t *e = &prv->staticprops[i].ent;
		const float *f[4] = {e->light_avg, e->light_range, e->light_dir, e->light_cube[0]};
		int k, j;
		for (k = 0; k < 4; k++)
			for (j = 0; j < (k == 3 ? 18 : 3); j++)
			{
				unsigned int bits;
				memcpy(&bits, &f[k][j], sizeof(bits));
				sum = (sum ^ bits) * 16777619u;
			}
	}
	Con_DPrintf("hl2_lt_prewarm: %i props solved in %.1f ms (light rays %.1f, sum %08x), %i over budget, %i waiting for their model\n",
			vbsp_lightwarm.solved, vbsp_lightwarm.ms, vbsp_lightwarm.tracems, sum, vbsp_lightwarm.left, vbsp_lightwarm.waiting);
}
static void VBSP_PropLightWarmInfo_f(void)
{
	Con_Printf("hl2_lt_prewarm %g: last pass waited %.1f ms for models, solved %i props in %.1f ms, %i over budget, %i still waiting for their model; %i of %i props still unlit after it\n",
		hl2_lt_prewarm ? hl2_lt_prewarm->value : 0, vbsp_lightwarm.waitms, vbsp_lightwarm.solved, vbsp_lightwarm.ms, vbsp_lightwarm.left, vbsp_lightwarm.waiting,
		vbsp_lightwarm.unlit, vbsp_lightwarm.props);
	Con_Printf("  solved in the frame that first drew them, since the last info: %u props, %.1f ms\n", vbsp_lightwarm.lazy, vbsp_lightwarm.lazyms);
	vbsp_lightwarm.lazy = 0;
	vbsp_lightwarm.lazyms = 0;
}

static void VBSP_PrepareFrame(model_t *mod, refdef_t *r_refdef, int area, int clusters[2], pvsbuffer_t *vis, qbyte **entvis_out, qbyte **surfvis_out)
{
	qbyte *memo;	//FTESurf Patch 1261
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	qbyte *surfvis, *entvis;
	qboolean unvisedareas;	//Patch 1271: an unvised map, culled by area

	// No filesystem work per frame: only when P1625 publishes new models.
	if (prv->asset_models && prv->asset_revision != prv->asset_models->modifiedcount && !r_refdef->recurse && !r_refdef->capturekind)
		VBSP_MissingFile(mod, false);
	refdef = r_refdef;
	prv->lvc_framespent = 0;	//FTESurf Patch 1283: each view's light traces start a fresh VLVC_FRAMEMS

	//FTESurf Patch 880: Source draws the 3D sky only where the eye's leaf has 3D sky in its PVS
	//(viewrender.cpp:4595); a toolsskybox2d leaf shows the 2D skybox. The main view tests its eye, a
	//portal view its exit (IsSkyboxVisibleFromExitPortal, :4840-4843); a water view keeps its outer
	//view's answer, as Source's bDrawSkybox. Surf_SetupFrame clears it. surf_tendies: every spawn SKY2D.
	if (r_refdef->capturekind < 1)
	{
		r_refdef->skyroom_noleafsky = false;	//per view: a second stereo eye shares the main view's refdef
		if (hl2_3dskyleaf->ival && prv->leafflags)
		{
			int eyeleaf = VBSP_PointLeafnum(mod, r_refdef->recurse ? r_refdef->pvsorigin : r_refdef->vieworg);
			if (eyeleaf >= 0 && eyeleaf < mod->numleafs && !(prv->leafflags[eyeleaf] & 0x01))
				r_refdef->skyroom_noleafsky = true;
		}
		if (!r_refdef->recurse)
		{	//FTESurf Patch 1013: the main view's water volume names the engine's underwater post-process
			const char *uw = "";
			int leaf = VBSP_PointLeafnum(mod, r_refdef->vieworg);
			if (prv->wateroverlay && leaf >= 0 && leaf < mod->numleafs &&
				prv->leafwater[leaf] >= 0 && prv->leafwater[leaf] < prv->numwater)
				uw = prv->wateroverlay[prv->leafwater[leaf]];
			if (strcmp(uw, vbsp_uwlast))
			{
				Q_strlcpy(vbsp_uwlast, uw, sizeof(vbsp_uwlast));
				cvarfuncs->ForceSetString("r_underwateroverlay", uw);
			}
		}
	}

	if (vis->buffersize < mod->pvsbytes)
		vis->buffer = plugfuncs->Realloc(vis->buffer, vis->buffersize=mod->pvsbytes);
	frustumvis = vis->buffer;
	memset(frustumvis, 0, mod->pvsbytes);

	if (!r_refdef->areabitsknown)
	{	//generate the info each frame, as the gamecode didn't tell us what to use.
		/*A portal's virtual eye can be inside a different, disconnected room
		  behind the exit. Cull areas from the same exit sample as the PVS.
		  Water captures nested inside a portal keep their own area rules.*/
		int leafnum = VBSP_PointLeafnum(mod, r_refdef->insideportal && !r_refdef->capturekind ?
			r_refdef->pvsorigin : r_refdef->vieworg);
		int clientarea = VBSP_LeafArea (mod, leafnum);
		VBSP_WriteAreaBits(mod, r_refdef->areabits, clientarea, false);
		r_refdef->areabitsknown = true;

		/*
		FTESurf Build 8.  AREA CULLING IS NOT A THEORY, so print what it is
		doing the moment it changes.

		VBSP_RecursiveWorldNode refuses any leaf whose area bit is clear, and
		the areaportals that connect areas start CLOSED (map_autoopenportals
		defaults to 0) and are opened only by a func_areaportal spawn function.
		A map with real areas and no such entity therefore draws ONE AREA AND
		NOTHING ELSE -- surf_666 has fourteen.

		Area 0 is the exception and is why this is not always catastrophic:
		VBSP_WriteAreaBits sends everything when the camera is in the null area.

		Printed on a change rather than per frame, so walking a map traces out
		which areas exist and how much each one can see. Requires hl2_visdebug
		and developer; ordinary developer output must not repeat these statistics.
		*/
		/* Rate-limited, not just edge-detected.  Standing on an area boundary
		   flips the camera's leaf every frame, and an edge-detect alone then
		   prints twice per frame forever -- which is the same mistake as the
		   `waits without server frames` latch this build also fixes. */
		if (hl2_visdebug->ival && clientarea != prv->lastreportedarea &&
		    r_refdef->time >= prv->nextareareport)	//Con_DPrintf gates on developer itself
		{
			int i, n = 0;
			for (i = 0; i < (int)prv->numareas; i++)
				if (r_refdef->areabits[i>>3] & (1<<(i&7)))
					n++;
			prv->lastreportedarea = clientarea;
			prv->nextareareport = r_refdef->time + 2;
			Con_DPrintf("area %i of %u: %i area(s) reachable%s\n",
				clientarea, (unsigned)prv->numareas,
				(clientarea == 0) ? (int)prv->numareas : n,
				(clientarea == 0) ? " (null area -- everything sent)" : "");
		}

		/* And the number that decides whether any of that COSTS anything:
		   leafs the vis and frustum tests already accepted, which the area test
		   then threw away.  Accumulated rather than sampled -- the per-frame
		   figure is noise, and the question is whether it is ever non-zero.
		   Reported once, a few seconds in, so it lands after the map has
		   settled and does not repeat. */
		/* FTESurf Patch 273.  runs = how many times the vis cache MISSED and had to
		   re-mark (2 per frame on a sky_camera map, ~0 on a map without one while
		   standing still); leaves = how many leaves those runs touched.  Before the
		   cluster buckets this was runs*numleafs by construction.

		   REPEATING, unlike the area census beside it, and that is the point: the
		   number is a property of the VANTAGE, not of the map.  A one-shot report at
		   frame 300 would only ever describe wherever the player happened to spawn,
		   and the vantage this patch most needs to check is the widest view on the
		   map -- where most clusters are visible and the bucket walk could in
		   principle be SLOWER than the loop it replaces.  Counters reset with each
		   report so every window stands alone. */
		if (++prv->markstatframes >= 300)
		{
			if (hl2_visdebug->ival)
				Con_DPrintf("mark/300f: %i runs, %i leaf visits (%.1f per run, of %i leafs; index %s)\n",
					vbsp_mark_runs, vbsp_mark_leaves,
					vbsp_mark_runs ? vbsp_mark_leaves/(float)vbsp_mark_runs : 0.0f,
					(int)mod->numleafs, prv->clusterfirstleaf?"ON":"off (fallback loop)");
			prv->markstatframes = 0;
			vbsp_mark_runs = vbsp_mark_leaves = 0;
		}
		if (hl2_visdebug->ival && ++prv->areastatframes == 300)
			Con_DPrintf("area cull over 300 frames: dropped %i of %i vis-passing leafs (%.1f%%)\n",
				vbsp_leaf_areakill, vbsp_leaf_invis,
				vbsp_leaf_invis ? (100.0*vbsp_leaf_areakill)/vbsp_leaf_invis : 0.0);
	}


	entvis = surfvis = VBSP_MarkLeaves(mod, clusters);
	memo = VBSP_PVSMemo(mod, area, clusters, surfvis);
	VectorCopy (r_refdef->vieworg, modelorg);
	unvisedareas = !surfvis && !mod->vis && !hl2_novis->ival && !r_refdef->forcevis;
	//FTESurf Patch 1911: every batch this view fills goes through VBSP_EMIT_SURF below, which lists it for the engine
	vbsp_chainmod = mod->chainbatches ? mod : NULL;
	if (vbsp_chainmod)
		mod->chainnoted = true;
	vbsp_blendmod = (vbsp_tail2307 && mod->blendmark) ? mod : NULL;	//FTESurf Patch 2307
	if (unvisedareas)
	{	//Patch 1271: an unvised map is still culled by area in Source (R_CullNode: a node whose area > 0 draws
		//only if R_IsAreaVisible; area 0 never), so surf_voyager's stations, alone in area 3, are hidden from
		//area 1 rather than drawn and cut at r_sky_forcedepth_scale's distance. Displacements and static props
		//by their area pair (review 3). Marked by leaf, emitted in surface order: leaf order split sunset's
		//batches, 77 -> 796 draws.
		size_t i;
		int k;
		msurface_t *surf, **mark;
		qboolean cull = hl2_unvisedcull->ival != 0;	//FTESurf Patch 2172
		vbsp_surfsequence++;
		if (cull)
			VBSP_UnvisedWorldNode(prv, mod->nodes, (1u<<refdef->frustum_numplanes)-1);
		else for (i = 0; i < (size_t)mod->numleafs; i++)
		{
			mleaf_t *leaf = &mod->leafs[i];
			if (leaf->contents == FTECONTENTS_SOLID)
				continue;
			if (!VBSP_UnvisedAreaVisible(prv, r_refdef->areabits, leaf->area))
				continue;
			for (mark = leaf->firstmarksurface, k = leaf->nummarksurfaces; k > 0; k--)
				(*mark++)->visframe = vbsp_surfsequence;
		}
		for (i = 0; i < prv->numdisplacements; i++)
		{
			dispinfo_t *d = &prv->displacements[i];
			qboolean vis;
			if (cull && !VBSP_UnvisedBoxInFrustum(d->aamin, d->aamax))
				continue;	//Patch 2172: off screen
			vis = !d->pvsclusters && VBSP_UnvisedPairVisible(prv, r_refdef->areabits, &d->pvs, 0);
			unsigned int a;
			for (a = 0; !vis && d->pvsclusters && a < d->numpvsareas; a++)	//FTESurf Patch 1626: its own areas, not "overflowed, draw"
				vis = VBSP_UnvisedAreaVisible(prv, r_refdef->areabits, d->pvsareas[a]);
			if (vis || (d->pvsclusters && !d->numpvsareas))
				d->surf->visframe = vbsp_surfsequence;
		}
		for (i = 0; i < mod->nummodelsurfaces; i++)
		{
			surf = &mod->surfaces[i];
			if (surf->visframe != vbsp_surfsequence)
				continue;
			modfuncs->RenderDynamicLightmaps (surf);
			VBSP_EMIT_SURF(surf);
		}
	}
	else if (!surfvis)
	{
		size_t i;
		msurface_t *surf;
		for (i = 0; i < mod->nummodelsurfaces; i++)
		{
			surf = &mod->surfaces[i];
			modfuncs->RenderDynamicLightmaps (surf);
			VBSP_EMIT_SURF(surf);
		}
	}
	else
	{
		size_t i;
		dispinfo_t *disp;
		msurface_t *surf;
		int areas[2];
		areas[0] = 1;
		areas[1] = area;
		vbsp_surfsequence++;
		VBSP_RecursiveWorldNode (mod, mod->nodes, (1u<<refdef->frustum_numplanes)-1);
		for (i = 0; i < prv->numdisplacements; i++)
		{
			if (memo && memo[prv->numstaticprops + i] && memo[prv->numstaticprops + i] != 1 + VBSP_PVSWHY_VISIBLE)
				continue;	//known out of the PVS: don't fetch its record to be told so
			disp = &prv->displacements[i];
			if (VBSP_PVSMemoTest(memo, prv->numstaticprops + i, mod, disp->pvsclusters, disp->numpvsclusters, &disp->pvs, surfvis, areas))
			{
				surf = disp->surf;
				if (surf->visframe == vbsp_surfsequence)
					continue;	//nettest: already emitted by the leaf walk this frame — re-adding would overrun surf->sbatch->mesh[] (sized once per surface) and corrupt the heap. Dedup like the leaf walk.
				surf->visframe = vbsp_surfsequence;
				modfuncs->RenderDynamicLightmaps (surf);
				VBSP_EMIT_SURF(surf);
			}
		}
	}
	vbsp_chainmod = NULL;	//FTESurf Patch 1911
	vbsp_blendmod = NULL;	//FTESurf Patch 2307

	*surfvis_out = frustumvis;
	*entvis_out = entvis;



	//FTESurf Patch 868: a water reflection without $reflectentities draws only the world, as Source's.
	if (prv->numstaticprops && !(r_refdef->flags & (RDF_NOENTS|RDF_WORLDONLY)))
	{
		struct staticprop_s *sent;
		entity_t *src, *ent;
		float d;
		qboolean shadowonly;	//FTESurf Patch 1766
		size_t i;
		vec3_t disp;
		struct vbsp_propcand_s *cand;	//FTESurf Patch 1889
		qboolean candbuild, reachon;
		size_t candn, ci;
		float reachbase, propdist;

		/*
		FTESurf Patch 152 -- the prop-lighting census, and WHY IT IS HERE.

		Not at load time.  VBSP_PointLeafnum returns 0 unconditionally while
		`mod->loadstate != MLS_LOADED`, and the load worker that would be the
		obvious home for this runs before that -- so a census taken there
		reports the solid leaf for every prop and is indistinguishable from a
		map with no ambient data at all.  I chased that artifact for two
		rebuilds before noticing the guard.

		And not inside the per-prop lighting block below either, because that
		only ever sees props the PVS and frustum let through -- on a camera
		looking at a wall it reports four props and tells you nothing.  One
		explicit pass over ALL of them, once, the first frame the model is up.

		  solid  = props whose leaf carries no ambient cube
		  floor  = props the hl2_lt_min lift had to touch
		  R/B    = mean red over mean blue, which is what a HUE bug moves and
		           what a brightness bug cannot
		*/
		if (hl2_texdiag && hl2_texdiag->ival && !prv->lit_reported &&
			mod->loadstate == MLS_LOADED)
		{
			float mn = 0;
			//FTESurf Patch 296: the second column, which is what this line
			//printed BEFORE 296.  Kept so the first run after the change is
			//self-checking -- it has to reproduce the old numbers exactly while
			//the first column drops to the level that is actually drawn.
			double pk_r = 0, pk_g = 0, pk_b = 0;
			//Default MUST match the one in VBSP_LightPointValues: GetNVFDG
			//creates the cvar on first call, and whichever of the two runs
			//first decides its default for the session.
			cvar_t *minamb = cvarfuncs->GetNVFDG("hl2_lt_min", "16", 0, "", "");
			if (minamb) mn = minamb->value;
			prv->lit_reported = true;

			for (i = 0; i < prv->numstaticprops; i++)
			{
				vec3_t dif, amb, dir, sample;
				vec3_t lev, old;
				float lum;

				// The SAME choice the draw path makes, or the census measures
				// something nobody looks at.  FTESurf Patch 780: except a non-solid
				// prop whose model is still loading -- no illumposition yet, so the
				// origin; the draw path solves only once the model is up.
				VBSP_PropSamplePoint(mod, &prv->staticprops[i], sample);
				if (!VBSP_LeafHasAmbient(mod, sample))
					prv->lit_solid++;

				prv->wl_exact = true;	//FTESurf Patch 1283
				VBSP_LightPointValues(mod, sample, dif, amb, dir);
				prv->wl_exact = false;

				//FTESurf Patch 163: report the colour that is DRAWN, not the one
				//the cube proposed.  A census of a value the renderer overrides
				//is exactly the kind of measurement that sent Build 13 chasing
				//the wrong thing for a build.
				//
				//FTESurf Patch 296: ...and 163 then reported a value nothing
				//draws either, in TWO independent ways, for four months.
				//
				//  1. sent->baked has already been multiplied by the per-prop
				//     peak gain at :4670, so it is the value of the prop's
				//     BRIGHTEST vertex, not its level.  The draw divides it
				//     straight back out (:8469, and the v_colour multiply in
				//     vertexlit.glsl), so the census was inflated by a factor
				//     that varies per prop -- mean 20.98 on surf_boreas, 2.05
				//     on surf_fantasy.  That is why boreas' props "measured"
				//     3.2x fantasy's while storing 4.6x DARKER bytes.
				//  2. for a prop with no bake it accumulated res_ambient, the
				//     cube's six-face mean -- but HL2_CalcModelLighting puts
				//     res_DIFFUSE into light_avg (:7906), which is the shader's
				//     base, and res_ambient into light_range.  res_diffuse is
				//     res_ambient plus the dominant-face deviation, so the
				//     no-bake population was under-reported by exactly the
				//     directional boost at the same time as the baked one was
				//     over-reported by the gain.
				//
				//The two errors point opposite ways, which is precisely why
				//comparing a baked map against an unbaked one through this line
				//could not be corrected by scaling either side.
				if (prv->staticprops[i].hasbaked)
				{
					//vcgain is seeded to 1 at :5225 and only ever written at
					//:4668, so the divide is safe on every prop including every
					//4-byte one at hl2_lt_baked 1.
					float g = prv->staticprops[i].vcgain;
					if (g <= 0) g = 1;
					VectorCopy(prv->staticprops[i].baked, old);
					VectorScale(prv->staticprops[i].baked, 1.0f/g, lev);
				}
				else
				{
					VectorCopy(amb, old);
					VectorCopy(dif, lev);
				}

				prv->lit_r += lev[0];
				prv->lit_g += lev[1];
				prv->lit_b += lev[2];
				prv->lit_n++;
				pk_r += old[0];
				pk_g += old[1];
				pk_b += old[2];

				lum = 0.3f*amb[0] + 0.59f*amb[1] + 0.11f*amb[2];
				if (mn > 0 && lum <= mn*1.001f && !prv->staticprops[i].hasbaked)
					prv->lit_floor++;
			}

			if (prv->lit_n)
				Con_Printf("[texdiag] PROPLIGHT %s: %u props,"
					" %u lit from their own VRAD bake,"
					" %u in a leaf with no ambient, %u at the hl2_lt_min floor"
					" -- mean %.1f %.1f %.1f, R/B %.2f"
					" (pre-296 column %.1f %.1f %.1f)\n",
					mod->name, (unsigned)prv->lit_n, (unsigned)prv->lit_baked,
					(unsigned)prv->lit_solid, (unsigned)prv->lit_floor,
					prv->lit_r/prv->lit_n, prv->lit_g/prv->lit_n, prv->lit_b/prv->lit_n,
					(prv->lit_b > 0.001) ? (prv->lit_r/prv->lit_b) : 0.0,
					pk_r/prv->lit_n, pk_g/prv->lit_n, pk_b/prv->lit_n);
		}
		int areas[2];	//nettest: same area set the displacement cull uses, but areas[] is scoped inside the else above, so rebuild it here.
		areas[0] = 1;
		areas[1] = area;

		/*
		FTESurf Patch 259: the live half of the per-vertex switch.

		hl2_lt_baked is CVAR_MAPLATCH because it decides what is READ off disk,
		and that cannot change without reloading the map.  Whether the loaded
		array is USED costs nothing to change, and being able to flip it at the
		same vantage is the difference between an A/B and two screenshots taken
		minutes apart -- so hl2_lt_baked_vc is an ordinary cvar.

		It has to invalidate light_known, because the retint that goes with it is
		computed exactly once per prop for the life of the map (that is the whole
		reason this feature is free per frame) and would otherwise keep the split
		and the gain belonging to the other mode.  One pass over the array on the
		frame the cvar changes, and never again.
		*/
		{
			int want = (hl2_lt_baked_vc && hl2_lt_baked_vc->ival) ? 1 : 0;
			//FTESurf Patch 268 C2: hl2_lt_dirsign changes light_dir inside the same once-per-prop
			//cache, so flipping it has to invalidate that cache exactly as this switch does.  Its
			//own static rather than a bit in vbsp_vc_live, which is read as a plain boolean below.
			static int dirsign_live = -1;
			int wantsign = (hl2_lt_dirsign && hl2_lt_dirsign->ival) ? 1 : 0;
			//FTESurf Patch 296: hl2_lt_baked_dir lands in the same once-per-prop
			//cache, so it needs the same treatment.  Float equality is right --
			//an unchanged cvar yields a bit-identical value -- and the -1 seed
			//is a value the clamp below can never produce, so frame 1
			//invalidates exactly once and never again.
			static float bakeddir_live = -1;
			float wantdir = hl2_lt_baked_dir ? hl2_lt_baked_dir->value : 0.0f;
			if (wantdir < 0) wantdir = 0;
			if (wantdir > 1) wantdir = 1;
			//FTESurf Patch 302: hl2_lt_worldlight lands in this same once-per-prop
			//cache, so it needs the same treatment.  The -1 seed is a value the
			//boolean below can never produce, so frame 1 invalidates exactly once.
			//Without this the cvar would appear to do nothing until a map change,
			//and the A/B would have to be two processes -- which is precisely the
			//shape of test that cannot separate a real change from run-to-run drift.
			static int worldlight_live = -1, reusecube_live = -1;
			int wantreusecube = (hl2_lt_reusecube && hl2_lt_reusecube->ival) ? 1 : 0;
			int wantwl = (hl2_lt_worldlight && hl2_lt_worldlight->ival) ? 1 : 0;
			//FTESurf Patch 304: same cache, same treatment.  The shader half of
			//this cvar reloads itself (CVAR_SHADERSYSTEM, added by gl_shader.c
			//:2294), so without this line a live toggle would swap the RAMP while
			//every prop kept the base and amp the old ramp was solved for -- the
			//one state the single-cvar design exists to make unreachable.
			static int fold_live = -1;
			int wantfold = (hl2_lt_fold && hl2_lt_fold->ival) ? 1 : 0;
			//FTESurf Patch 308: hl2_cubelight now decides whether the worldlight
			//term goes into the cube of a BAKED prop, so it changes solved data and
			//not merely which shader is compiled.  It already regenerates materials
			//(CVAR_SHADERSYSTEM), and without this line the new shader would be
			//handed the cube the old one was solved for -- the same disagreeing-pair
			//failure hl2_lt_fold is written to make unreachable.  r_cubelight, which
			//gates the UPLOAD rather than the solve, needs nothing here and is still
			//the right knob for a live A/B within one arm.
			static int cubelight_live = -1;
			int wantcube = (hl2_cubelight && hl2_cubelight->ival) ? 1 : 0;
			static int sun_live = -1;	//FTESurf Patch 1722: changes solved data
			int wantsun = (hl2_lt_sun && hl2_lt_sun->ival) ? 1 : 0;
			static float min_live = -1;
			static int occlusion_live = -1;
			float wantmin = hl2_lt_min ? hl2_lt_min->value : 16.0f;
			int wantocclusion = (hl2_lt_occlusion && hl2_lt_occlusion->ival) ? 1 : 0;
			static int blend_live = -1, illumpos_live = -1;	//FTESurf Patch 780: both change solved data
			int wantblend = (hl2_lt_blend && hl2_lt_blend->ival) ? 1 : 0;
			int wantillumpos = (hl2_lt_illumpos && hl2_lt_illumpos->ival) ? 1 : 0;
			//FTESurf Patch 894: the encode's two hud_gfx rows land in the same cache.  Looked
			//up per frame, not cached: a gamedir change frees plugin-created cvars.
			cvar_t *ltscale = cvarfuncs->GetNVFDG("hl2_lt_scale", "255", 0, "", "");
			cvar_t *ltsrgb = cvarfuncs->GetNVFDG("hl2_lt_srgb_mag", "1", 0, "", "");
			static float scale_live = -1, srgb_live = -1;
			float wantscale, wantsrgb;
			wantscale = ltscale ? ltscale->value : 255;
			wantsrgb = ltsrgb ? ltsrgb->value : 1;
			if (want != vbsp_vc_live || vbsp_vc_mod != mod || wantsign != dirsign_live || wantdir != bakeddir_live || wantwl != worldlight_live || wantreusecube != reusecube_live || wantfold != fold_live || wantcube != cubelight_live || wantmin != min_live || wantocclusion != occlusion_live || wantblend != blend_live || wantillumpos != illumpos_live || wantscale != scale_live || wantsrgb != srgb_live || wantsun != sun_live)
			{
				sun_live = wantsun;
				scale_live = wantscale;
				srgb_live = wantsrgb;
				blend_live = wantblend;
				illumpos_live = wantillumpos;
				occlusion_live = wantocclusion;
				min_live = wantmin;
				cubelight_live = wantcube;
				fold_live = wantfold;
				worldlight_live = wantwl;
				reusecube_live = wantreusecube;
				bakeddir_live = wantdir;
				dirsign_live = wantsign;
				vbsp_vc_live = want;
				vbsp_vc_mod = mod;
				for (i = 0; i < prv->numstaticprops; i++)
					prv->staticprops[i].ent.light_known = 0;
			}
		}
		//Patch 1364: before the prop loop, so no prop is first solved in the frame that sees it
		if (!prv->lightwarm_done && hl2_lt_prewarm && hl2_lt_prewarm->value > 0)
		{
			VBSP_PropLightWarm(mod, prv, r_refdef);
			if (!prv->vis_built)	//FTESurf Patch 2812: the first glow in view built it, 4 to 14 ms into the first steps
				VBSP_BuildVisualBIH(mod);
		}

		/*
		FTESurf Patch 1889: walk this level's candidate list instead of every prop while the list stands -- the
		same PVS memo (its reset count), the eye within hl2_propcand of where it was made, and the same fade and
		shadow-reach settings. Otherwise walk them all, and when the memo is usable make the list on the way.
		bhop_canals: 3126 props; its 3D sky view draws <= 15 and the main view <= 257.
		*/
		cand = NULL;
		candbuild = false;
		candn = prv->numstaticprops;
		{
			int lvl = (refdef->recurse < 0) ? 0 : (refdef->recurse >= R_MAX_RECURSE ? R_MAX_RECURSE-1 : refdef->recurse);
			float margin = hl2_propcand ? hl2_propcand->value : 0;
			if (!prv->propverdict)
				prv->propverdict = plugfuncs->GMalloc(&mod->memgroup, prv->numstaticprops);
			reachon = VBSP_ShadowReachBase(&reachbase) && VBSP_CascadeMap();
			if (!reachon)
				reachbase = 0;
			propdist = (hl2_propdist && hl2_propdist->value > 0) ? hl2_propdist->value : 0;
			if (margin > 0 && memo && surfvis && !unvisedareas)
			{
				cand = &prv->propcand[lvl];
				VectorSubtract(refdef->vieworg, cand->org, disp);
				if (cand->valid && cand->memogen == prv->vcache[lvl].memogen && cand->margin == margin &&
					cand->cascademap == reachon && cand->reach == reachbase && cand->propdist == propdist &&
					DotProduct(disp, disp) < margin*margin)
					candn = cand->n;
				else
				{
					if (!cand->idx)
					{
						cand->idx = plugfuncs->GMalloc(&mod->memgroup, sizeof(*cand->idx) * prv->numstaticprops);
						cand->verdict = plugfuncs->GMalloc(&mod->memgroup, prv->numstaticprops);
					}
					candbuild = true;
					cand->valid = false;
					cand->n = 0;
					cand->memogen = prv->vcache[lvl].memogen;
					cand->margin = margin;
					cand->cascademap = reachon;
					cand->reach = reachbase;
					cand->propdist = propdist;
					VectorCopy(refdef->vieworg, cand->org);
				}
			}
		}

		//FTESurf Patch 257: reset the per-frame accounting.  Every prop starts
		//"not visited" so that an early return out of this loop is visible as
		//itself rather than silently reading as culled.
		{
			unsigned int v;
			if (vbsp_propstat.mod != mod)
			{	//new map: the two leaf-overflow counters below are per-map, not
				//per-frame, because the branch that feeds them runs once per prop.
				vbsp_propstat.leafoverflow = 0;
				vbsp_propstat.headnodetested = 0;
			}
			vbsp_propstat.mod = mod;
			vbsp_propstat.total = prv->numstaticprops;
			vbsp_propstat.vcdrawn = vbsp_propstat.vcdeclined = 0;	//FTESurf Patch 259
			if (cand && !candbuild)
			{	//Patch 1889: the props off the list keep the verdict they had when it was made
				for (v = 0; v < PROPV_MAX; v++)
					vbsp_propstat.n[v] = cand->nverdict[v];
				vbsp_propstat.n[PROPV_UNVISITED] = cand->n;
				memcpy(prv->propverdict, cand->verdict, prv->numstaticprops);
			}
			else
			{
				for (v = 0; v < PROPV_MAX; v++)
					vbsp_propstat.n[v] = 0;
				vbsp_propstat.n[PROPV_UNVISITED] = prv->numstaticprops;
				memset(prv->propverdict, PROPV_UNVISITED, prv->numstaticprops);
			}
		}
		VBSP_OccludersView(prv, r_refdef);	//FTESurf Patch 2819
#define PROP_VERDICT(v) do { \
			vbsp_propstat.n[PROPV_UNVISITED]--; \
			vbsp_propstat.n[v]++; \
			prv->propverdict[i] = (v); \
		} while(0)

		for (ci = 0; ci < candn; ci++)
		{
			i = (cand && !candbuild) ? cand->idx[ci] : ci;
			sent = &prv->staticprops[i];
			src = &sent->ent;
			if (candbuild && VBSP_PropCandidate(mod, sent, i, memo, surfvis, areas, cand->org, cand->margin, reachon, reachbase, propdist))
				cand->idx[cand->n++] = i;

			{
				qboolean loaded = src->model && src->model->loadstate == MLS_LOADED;
				enum vbsp_prop_fade_cull cull = VBSP_PropFadeEvaluate(sent->fade,
					src->origin, src->axis, src->scale,
					loaded ? src->model->mins : NULL, loaded ? src->model->maxs : NULL,
					r_refdef->vieworg, r_refdef->m_view, r_refdef->m_projection_std,
					r_refdef->pxrect.width, r_refdef->useperspective, propdist, &d);
				if (cull != VBSP_PROP_KEEP)
				{
					PROP_VERDICT(cull == VBSP_PROP_FADED ? PROPV_FADED : PROPV_PROPDIST);
					continue;
				}
			}
			/*
			FTESurf Patch 193: a default draw distance for props that declare none.

			Measured on surf_demise, standing at its own info_player_start with
			r_speeds 2: 23.2 fps, of which Opaque Batches is 26.9ms of a 43.0ms
			frame, 5,230,080 draw indices, 1453 Ent Batches against 59 World
			Batches.  r_drawentities 3 (skip mod_alias, i.e. exactly the static
			props -- mod_hl2.c:1021) gives 271.4 fps, 1,119,782 indices, 57 Ent
			Batches.  So the props are 4.11M of the 5.2M indices and 25.6ms of the
			26.9ms, and everything else on the map together is a 3.7ms frame.
			r_drawentities 2 (skip brush entities instead) gives 22.9 fps -- no
			change -- so brush entities cost nothing here and batching them, the
			originally proposed fix, would have bought nothing.

			Why they are all drawn: 2350 of surf_demise's props, which is ALL of
			them, carry FadeMaxDist 0. With no opt-in global limit, a visible prop
			24,000 units away is submitted at full detail --
			and the median prop distance from that viewpoint is 24,185 units.
			Source would not draw them either: a prop with no fade distance of its
			own falls back to the engine's r_propsmaxdist, so having no limit at
			all is our divergence, not the map author's intent.  (FTE also has no
			MDL LOD support -- mod_hl2.c:11 "FIXME: no lod stuff", :381 "must
			remain at 1 until fixups are handled" -- so every one of those distant
			props is drawn at LOD0.  Fixing that is the better answer and a much
			bigger one; this is the cheap half.)

			Default 0 = OFF, i.e. exactly the behaviour that shipped before, because
			this trades draw distance for framerate and which side of that trade a
			player wants is theirs to pick -- on a surf map the far scenery is often
			the view.  Props that set their own fade distance are untouched either
			way; this only supplies a limit where the map supplied none.
			*/
			if (!src->model || src->model->loadstate != MLS_LOADED)
			{
				if (src->model && src->model->loadstate == MLS_NOTLOADED)
					modfuncs->GetModel(src->model->publicname, MLV_WARN);	//we use threads, so these'll load in time.
				PROP_VERDICT(PROPV_NOTLOADED);
				continue;
			}

			//nettest: cull invisible props. Must run BEFORE NewSceneEntity (and before the lighting calc, which is pointless for culled props).
			//pvscache must be valid first: props whose leaf set overflowed at load were flagged num_leafs==-2 and need VBSP_FindTouchedLeafs to fill it in.
			//Moved this populate up from below the lighting block so the PVS test sees real leaf/area data.
			if (src->pvscache.num_leafs==-2)
			{
				vec3_t absmin, absmax;
				float r = src->model->radius * (src->scale > 0 ? src->scale : 1);	//Patch 1559: scaled props
				VectorSet(absmin, -r,-r,-r);
				VectorSet(absmax, r,r,r);
				VectorAdd(absmin, src->origin, absmin);
				VectorAdd(absmax, src->origin, absmax);
				VBSP_FindTouchedLeafs(mod, &src->pvscache, absmin, absmax);
				sent->nareas = (vbsp_lasttouch_nareas > 255) ? 255 : (qbyte)vbsp_lasttouch_nareas;
				//FTESurf Patch 257: count it.  This branch runs once per prop for
				//the life of the map (num_leafs stops being -2 here), so the two
				//counters below are a per-MAP property, not a per-frame one.
				vbsp_propstat.leafoverflow++;
				if (src->pvscache.num_leafs == -1)
					vbsp_propstat.headnodetested++;
			}

			//PVS/area cull, exactly like the displacement loop above (VBSP_EdictInFatPVS at ~3587).
			//Only valid when we actually have view PVS: surfvis==NULL means portal-recursion / novis / no model vis, where everything must draw.
			//src->pvscache.leafnums hold CLUSTERS, and surfvis is the cluster-PVS from VBSP_MarkLeaves, so this is index-consistent (same as displacements).
			//FTESurf Patch 1766: a caster the view cannot see (out of its PVS, or off screen) still throws its shadow into
			//view: it goes in as a shadow-only entity (RF_SHADOWONLY -- drawn by the shadow passes and no view).  The PVS used to drop it first, so a prop round a corner lost its
			//shadow and the shadow blinked in and out as the view's leaves changed.
			shadowonly = false;
			if (surfvis && !VBSP_PVSMemoTest(memo, i, mod, sent->numpvsclusters ? sent->pvsclusters : NULL, sent->numpvsclusters, &src->pvscache, surfvis, areas))
			{
				sent->lastpvswhy = vbsp_pvs_why;	//FTESurf Patch 257: set by the call above
				if (!VBSP_ShadowCasterInReach(src, src->model->radius * (src->scale > 0 ? src->scale : 1)) || !VBSP_CascadeMap())
				{
					PROP_VERDICT(PROPV_PVS);
					continue;	//prop's leaves aren't in the view PVS and its area can't be reached: not visible.
				}
				shadowonly = true;
			}
			if (!shadowonly && unvisedareas && !VBSP_UnvisedPairVisible(prv, r_refdef->areabits, &src->pvscache, -1))
			{
				sent->lastpvswhy = VBSP_PVSWHY_AREA;	//Patch 1271
				if (!VBSP_ShadowCasterInReach(src, src->model->radius * (src->scale > 0 ? src->scale : 1)) || !VBSP_CascadeMap())
				{
					PROP_VERDICT(PROPV_PVS);
					continue;
				}
				shadowonly = true;
			}

			if (!shadowonly)
			{
				vec3_t cmin, cmax;
				float r = src->model->radius * (src->scale > 0 ? src->scale : 1);	//Patch 1559: a scale-10 logo was culled at a tenth of its size
				VectorSet(cmin, src->origin[0]-r, src->origin[1]-r, src->origin[2]-r);
				VectorSet(cmax, src->origin[0]+r, src->origin[1]+r, src->origin[2]+r);
				if (VBSP_CullBox(cmin, cmax))
				{
					if (!VBSP_ShadowCasterInReach(src, r))
					{
						PROP_VERDICT(PROPV_FRUSTUM);
						continue;
					}
					shadowonly = true;	//Patch 1766: off screen, in reach -- the shadow passes only
				}
				else if (vbsp_occview.num)
				{	//FTESurf Patch 2819
					vec3_t *box = VBSP_PropBox(mod, prv, i, src);
					if (box && VBSP_Occluded(r_refdef->vieworg, box[0], box[1]))
					{
						if (!VBSP_ShadowCasterInReach(src, r))
						{
							PROP_VERDICT(PROPV_OCCLUDED);
							continue;
						}
						shadowonly = true;
					}
				}
			}

			if (!src->light_known && !(shadowonly && vbsp_vk_source_effects_active && vbsp_vk_source_effects_active->ival))
			{	//solved in the frame that sees it: what hl2_lt_prewarm exists to prevent
				double t0 = plugfuncs->GetSeconds();
				VBSP_PropSolveLight(mod, prv, sent, src, r_refdef);
				vbsp_lightwarm.lazy++;
				vbsp_lightwarm.lazyms += (plugfuncs->GetSeconds() - t0) * 1000;
			}

			ent = modfuncs->NewSceneEntity();
			if (!ent)
				return;		//scene entity budget spent; the rest stay PROPV_UNVISITED, which is what happened
			*ent = *src;
			if (shadowonly)
				ent->flags |= RF_SHADOWONLY;	//Patch 1766: the shadow passes alone
			ent->framestate.g[FS_REG].frametime[0] = refdef->time;
			ent->framestate.g[FS_REG].frametime[1] = refdef->time;
			if (d && !shadowonly)	//(a shadow-only prop stays opaque: the depth passes skip translucent ones)
			{
				ent->flags = VBSP_PropFadeApply(d, shadowonly, &ent->shaderRGBAf[3], ent->flags, RF_TRANSLUCENT);
				//FTESurf Patch 1766: a translucent entity casts nothing (the depth passes skip it), so a prop that began
				//to fade lost its shadow at a line in front of the player; an opaque shadow-only twin keeps it until
				//the prop is gone
				if (!shadowonly && !(src->flags & RF_NOSHADOW) && VBSP_ShadowCasterInReach(src, src->model->radius * (src->scale > 0 ? src->scale : 1)))
				{
					entity_t *twin = modfuncs->NewSceneEntity();
					if (twin)
					{
						*twin = *src;
						twin->flags |= RF_SHADOWONLY;
						twin->framestate.g[FS_REG].frametime[0] = refdef->time;
						twin->framestate.g[FS_REG].frametime[1] = refdef->time;
					}
				}
			}
			//FTESurf Patch 259: counted at the point of submission, so it is what
			//the frame actually did rather than what the map loaded.
			if (sent->vc || sent->vcraw)
			{
				if (ent->vertlightbytes)
					vbsp_propstat.vcdrawn++;
				else
					vbsp_propstat.vcdeclined++;
			}
			PROP_VERDICT(PROPV_DRAWN);
		}
#undef PROP_VERDICT
		if (candbuild)
		{	//Patch 1889: the whole walk finished (an early return leaves the list unmade), so it stands
			unsigned int v;
			memcpy(cand->verdict, prv->propverdict, prv->numstaticprops);
			for (ci = 0; ci < cand->n; ci++)
				cand->verdict[cand->idx[ci]] = PROPV_UNVISITED;
			for (v = 0; v < PROPV_MAX; v++)
				cand->nverdict[v] = 0;
			for (i = 0; i < prv->numstaticprops; i++)
				if (cand->verdict[i] < PROPV_MAX && cand->verdict[i] != PROPV_UNVISITED)
					cand->nverdict[cand->verdict[i]]++;
			cand->valid = true;
		}
	}

	//FTESurf Patch 1038: detail props, under the props' RDF_NOENTS rule.
	if (prv->detailraw && hl2_detail && hl2_detail->ival && !(r_refdef->flags & (RDF_NOENTS|RDF_WORLDONLY)))
		VBSP_DetailDraw(mod, surfvis, area);
}
static void VBSP_InfoForPoint (struct model_s *mod, vec3_t pos, int *area, int *cluster, unsigned int *contentbits)
{
	int leaf = VBSP_PointLeafnum_r (mod, pos, 0);
	*area = VBSP_LeafArea(mod, leaf);
	*cluster = VBSP_LeafCluster(mod, leaf);
	*contentbits = VBSP_LeafContents(mod, leaf);
}


#ifdef RTLIGHTS
static int vbsp_shadowsequence;
static qbyte *shadowedpvs;
static model_t *shadowmodel;
static void VBSP_WalkShadows (dlight_t *dl, void (*callback)(msurface_t *surf), mnode_t *node)
{
	int			c, side;
	mplane_t	*plane;
	msurface_t	*surf, **mark;
	mleaf_t		*pleaf;
	double		dot;

	float		l, maxdist;
	int			j, s, t;
	vec3_t		impact;
	struct vbsptexinfo_s *vtexinfo;
	vbspinfo_t *prv;

	if (node->shadowframe != vbsp_shadowsequence)
		return;

	//if light areabox is outside node, ignore node + children
	for (c = 0; c < 3; c++)
	{
		if (dl->origin[c] + dl->radius < node->minmaxs[c])
			return;
		if (dl->origin[c] - dl->radius > node->minmaxs[3+c])
			return;
	}

// if a leaf node, draw stuff
	if (node->contents != -1)
	{
		pleaf = (mleaf_t *)node;

		if (pleaf->cluster >= 0)
			shadowedpvs[pleaf->cluster>>3] |= 1<<(pleaf->cluster&7);

		mark = pleaf->firstmarksurface;
		c = pleaf->nummarksurfaces;

		if (c)
		{
			do
			{
				surf = *mark++;
				if (surf->flags & SURF_OFFNODE)
				{
					if (surf->shadowframe != vbsp_shadowsequence)
					{	//if its not on a node then its probably not a nice flat surface, so don't bother trying to cull it in fancy ways that depend on its plane.
						surf->shadowframe = vbsp_shadowsequence;
						callback(surf);
					}
				}
				else
					surf->shadowframe = vbsp_shadowsequence;
			} while (--c);
		}
		return;
	}

// node is just a decision point, so go down the apropriate sides

// find which side of the node we are on
	plane = node->plane;

	switch (plane->type)
	{
	case PLANE_X:
		dot = dl->origin[0] - plane->dist;
		break;
	case PLANE_Y:
		dot = dl->origin[1] - plane->dist;
		break;
	case PLANE_Z:
		dot = dl->origin[2] - plane->dist;
		break;
	default:
		dot = DotProduct (dl->origin, plane->normal) - plane->dist;
		break;
	}

	if (dot >= 0)
		side = 0;
	else
		side = 1;

// recurse down the children, front side first
	VBSP_WalkShadows (dl, callback, node->children[side]);

// draw stuff
  	c = node->numsurfaces;
	if (c)
	{
		prv = shadowmodel->meshinfo;
		surf = shadowmodel->surfaces + node->firstsurface;
		maxdist = dl->radius*dl->radius;
		for ( ; c ; c--, surf++)
		{
			if (surf->shadowframe != vbsp_shadowsequence)
				continue;

			if ((dot < 0) ^ !!(surf->flags & SURF_PLANEBACK))
				continue;		// wrong side

			/*if (surf->flags & (SURF_DRAWALPHA | SURF_DRAWTILED))
			{	// no shadows
				continue;
			}*/

			//is the light on the right side?
			if (surf->flags & SURF_PLANEBACK)
			{//inverted normal.
				if (-DotProduct(surf->plane->normal, dl->origin)+surf->plane->dist >= dl->radius)
					continue;
			}
			else
			{
				if (DotProduct(surf->plane->normal, dl->origin)-surf->plane->dist >= dl->radius)
					continue;
			}

			//Yeah, you can blame LordHavoc for this alternate code here.
			for (j=0 ; j<3 ; j++)
				impact[j] = dl->origin[j] - surf->plane->normal[j]*dot;

			vtexinfo = &prv->texinfo[surf->texinfo-shadowmodel->texinfo];
			// clamp center of light to corner and check brightness
			l = DotProduct (impact, vtexinfo->lmvecs[0]) + vtexinfo->lmvecs[0][3] - surf->texturemins[0];
			s = l;if (s < 0) s = 0;else if (s > surf->extents[0]) s = surf->extents[0];
			s = (l - s)*surf->texinfo->vecscale[0];
			l = DotProduct (impact, vtexinfo->lmvecs[1]) + vtexinfo->lmvecs[1][3] - surf->texturemins[1];
			t = l;if (t < 0) t = 0;else if (t > surf->extents[1]) t = surf->extents[1];
			t = (l - t)*surf->texinfo->vecscale[1];
			// compare to minimum light
			if ((s*s+t*t+dot*dot) < maxdist)
				callback(surf);
		}
	}

// recurse down the back side
	VBSP_WalkShadows (dl, callback, node->children[!side]);
}

static void VBSP_MarkShadows(model_t *model, dlight_t *dl, const qbyte *lvis)
{
	mnode_t *node;
	int i;
	mleaf_t *leaf;
	int cluster;

//	if (!dl->die)
	{
		//static
		//variation on mark leaves
		//FTESurf Patch 273: same cluster-bucket walk as VBSP_MarkLeaves (see the
		//essay there), on shadowframe instead of visframe.  This one runs once per
		//realtime light per frame, so on a map with several it multiplies.
		vbspinfo_t *prv = (vbspinfo_t*)model->meshinfo;
		if (prv->clusterfirstleaf)
		{
			int nc = model->numclusters;
			int nb = (nc + 7) >> 3;
			int b, bit;
			unsigned int k, e;

			for (b = 0; b < nb; b++)
			{
				int bits = lvis[b];
				if (!bits)
					continue;
				for (bit = 0; bit < 8; bit++)
				{
					if (!(bits & (1<<bit)))
						continue;
					cluster = (b<<3) + bit;
					if (cluster >= nc)
						break;
					for (k = prv->clusterfirstleaf[cluster], e = prv->clusterfirstleaf[cluster+1]; k < e; k++)
					{
						node = (mnode_t *)&model->leafs[prv->clusterleafs[k]];
						do
						{
							if (node->shadowframe == vbsp_shadowsequence)
								break;
							node->shadowframe = vbsp_shadowsequence;
							node = node->parent;
						} while (node);
					}
				}
			}
		}
		else
		for (i=0,leaf=model->leafs ; i<model->numleafs ; i++, leaf++)
		{
			cluster = leaf->cluster;
			if (cluster == -1)
				continue;
			if (lvis[cluster>>3] & (1<<(cluster&7)))
			{
				node = (mnode_t *)leaf;
				do
				{
					if (node->shadowframe == vbsp_shadowsequence)
						break;
					node->shadowframe = vbsp_shadowsequence;
					node = node->parent;
				} while (node);
			}
		}
	}
/*	else
	{
		//dynamic lights will be discarded after this frame anyway, so only include leafs that are visible
		//variation on mark leaves
		for (i=0,leaf=model->leafs ; i<model->numleafs ; i++, leaf++)
		{
			cluster = leaf->cluster;
			if (cluster == -1)
				continue;
			if (lvis[cluster>>3] & (1<<(cluster&7)))
			{
				node = (mnode_t *)leaf;
				do
				{
					if (node->shadowframe == vbsp_shadowsequence)
						break;
					node->shadowframe = vbsp_shadowsequence;
					node = node->parent;
				} while (node);
			}
		}
	}*/
}
static void VBSP_GenerateShadowMesh(model_t *model, dlight_t *dl, const qbyte *lightvis, qbyte *litvis, void (*callback)(msurface_t *surf))
{
	vbspinfo_t *prv = model->meshinfo;
	dispinfo_t *disp;
	int i;
	//globals are evil
	shadowmodel = model;
	shadowedpvs = litvis;	//this is an output
	vbsp_shadowsequence++;

	VBSP_MarkShadows(model, dl, lightvis);

	VBSP_WalkShadows(dl, callback, model->nodes);

	for (i = 0; i < prv->numdisplacements; i++)
	{
		disp = &prv->displacements[i];
		if (disp->pvsclusters ? VBSP_ClustersVisible(disp->pvsclusters, disp->numpvsclusters, litvis) : VBSP_EdictInFatPVS(model, &disp->pvs, litvis, NULL))
		{
			callback(disp->surf);
		}
	}
}
#endif




static void VBSP_LoadLeafLight (model_t *mod, qbyte *mod_base, vlump_t *hdridx, vlump_t *ldridx, vlump_t *hdrvals, vlump_t *ldrvals, int version, qboolean usehdr)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	vlump_t *lump_idx, *lump_vals;
	struct leaflightpoint_s *point;
	size_t i, j;
	unsigned short *in;
	qbyte *inpoint;
	qboolean wide;	//FTESurf Patch 1717

	if (version == 17 || version == 19)
		return; //nope. this info is in the leafs.

	/*
	FTESurf Patch 152 -- THE PALE PROPS, and this is the actual cause.

	This used to read:

	    if (hdridx && hdrvals)  lump_idx = hdridx, lump_vals = hdrvals;

	which tests the POINTERS.  They are addresses of entries in the lump
	directory array and are never null, so the HDR ambient cube won exactly
	always -- on maps that have no HDR lighting at all.

	VRAD writes a full-size HDR ambient lump on an LDR-only compile and fills it
	with ZEROS.  Measured on surf_666 (VBSP v20, LIGHTING_HDR lump is 0 bytes):

	    LEAF_AMBIENT_LIGHTING_HDR   24951 entries, 4159 sampled, ALL ZERO
	    LEAF_AMBIENT_LIGHTING       132972 entries, 1 zero, mean R/B 1.80

	So every static prop and every model on the map was lit by nothing, then
	lifted to a flat grey by the hl2_lt_min floor below -- pale, neutral and
	brighter than the warm world around it, which is exactly what was reported.
	The LDR cube's R/B of 1.80 is the map's real tone; the world lightmap
	measures 1.88 independently.

	Choose by CONTENT, and by the same question the face loader asks
	(VBSP_LoadFaces): is this map being drawn in HDR at all.  Mixing an HDR
	ambient cube with LDR lightmaps would be wrong even if both were populated,
	so the two decisions must agree.  A stub is caught by the extra test that
	the HDR *lighting* lump exists -- an ambient cube without a lightmap to go
	with it is a placeholder, whatever its size.
	*/
	if (hdridx && hdrvals && hdridx->filelen && hdrvals->filelen && usehdr)
		lump_idx = hdridx, lump_vals = hdrvals;
	else if (ldridx && ldrvals && ldridx->filelen && ldrvals->filelen)
		lump_idx = ldridx, lump_vals = ldrvals;
	else if (hdridx && hdrvals && hdridx->filelen && hdrvals->filelen)
		lump_idx = hdridx, lump_vals = hdrvals;	//no LDR at all: HDR is all there is
	else
		return;	//unsupported.

	if (lump_vals->filelen%(7*4))
		return;

	//FTESurf Patch 1717: Strata (v25) widens the index to two uint32 per leaf -- count, then first (bhop_canals: the
	//10276 counts sum to its 54901 samples, every first in order); v20's is two ushort.
	wide = lump_idx->filelen == mod->numleafs*sizeof(int)*2 && lump_idx->filelen != mod->numleafs*sizeof(short)*2;
	if (!wide && lump_idx->filelen != mod->numleafs*sizeof(short)*2)
		return;	//erk?

	//easy enough to load some of the data...
	point = plugfuncs->GMalloc(&mod->memgroup, sizeof(*point)*(lump_vals->filelen/(7*4)));
	inpoint = mod_base + lump_vals->fileofs;
	for (i = 0; i < lump_vals->filelen/(7*4); i++)
	{
		for (j = 0; j < 6; j++, inpoint+=4)
		{
			float e = pow(2, (signed char)inpoint[3]);
			point[i].rgb[j][0] = e * inpoint[0];
			point[i].rgb[j][1] = e * inpoint[1];
			point[i].rgb[j][2] = e * inpoint[2];
		}
		point[i].x = *inpoint++;
		point[i].y = *inpoint++;
		point[i].z = *inpoint++;
		inpoint++;
	}

	//Which cube got used, and whether it has anything in it.  One line, because
	//"every prop on this map is grey" was invisible from inside the game for
	//three builds and this is the line that would have said it.
	{
		size_t n = lump_vals->filelen/(7*4), k, nz = 0;
		for (k = 0; k < n; k++)
			if (point[k].rgb[0][0] + point[k].rgb[0][1] + point[k].rgb[0][2] > 0.0001)
				nz++;
		Con_DPrintf("%s: leaf ambient %s, %u points, %u non-zero%s\n",
			mod->name, (lump_vals == hdrvals) ? "HDR" : "LDR",
			(unsigned)n, (unsigned)nz,
			nz ? "" : CON_WARNING" -- every model on this map will fall back to hl2_lt_min");
	}

	/*
	FTESurf Patch 780: firstAmbientSample is an unsigned short and VRAD assigns it the
	running sample count (leaf_ambient_lighting.cpp:672), so past 65535 samples it
	wraps and every later leaf reads another leaf's cubes.  VRAD appends in leaf
	order, so the true start is the running total of the counts; a stored value that
	agrees with it mod 65536 is that total.  Only on a lump that can wrap (over 65536
	points) and whose counts sum to its size -- written in leaf order; ab_baume's
	shares one sample between 12089 leaves.  Library (1926 maps): 457 lumps wrap,
	1.58M leaves rebuilt, none disagreeing.  surf_me 3308 of 7893 lit leaves, surf_devil
	8580 of 13982, surf_666 6446 of 11505: the colonnade pillars drew orange, black and
	lavender off strangers' cubes.
	*/
	prv->leaflight = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->leaflight)*mod->numleafs);
	if (wide)
	{	//Patch 1717: 32-bit firsts cannot wrap
		const unsigned int *in32 = (const unsigned int*)(mod_base + lump_idx->fileofs);
		size_t npoints = lump_vals->filelen/(7*4);
		for (i = 0; i < mod->numleafs; i++)
		{
			unsigned int count = LittleLong(in32[i*2]), first = LittleLong(in32[i*2+1]);
			if (count && ((size_t)first + count > npoints || first + count < first))
				count = 0;	//names cubes the lump does not hold
			prv->leaflight[i].count = count;
			prv->leaflight[i].point = point + (count ? first : 0);
		}
		return;
	}
	in = (unsigned short*)(mod_base + lump_idx->fileofs);
	{
		size_t npoints = lump_vals->filelen/(7*4), run = 0, first, wrapped = 0, disagree = 0, sum = 0;
		qboolean rebuild;
		for (i = 0; i < mod->numleafs; i++)
			sum += (unsigned short)LittleShort(in[i*2]);
		rebuild = npoints > 0x10000 && sum == npoints;
		for (i = 0; i < mod->numleafs; i++)
		{
			unsigned int stored = (unsigned short)LittleShort(*in++), count = stored;
			first = (unsigned short)LittleShort(*in++);
			if (rebuild && count && run != first)
			{
				if ((run & 0xffff) == first)
				{
					first = run;
					wrapped++;
				}
				else
					disagree++;
			}
			if (count && first + count > npoints)
				count = 0;	//names cubes the lump does not hold; was read past the end
			prv->leaflight[i].count = count;
			prv->leaflight[i].point = point + (count ? first : 0);
			run += stored;
		}
		if (wrapped || disagree)
			Con_DPrintf("%s: %u leaves' ambient sample index wrapped past 65535 -- rebuilt from the running count; %u disagree and are left as stored\n",
				mod->name, (unsigned)wrapped, (unsigned)disagree);
	}
}

/*
FTESurf Patch 302 -- LUMP_WORLDLIGHTS, and why the leaf ambient cube was never
going to be enough on its own.

VRAD writes the lights it used into LUMP_WORLDLIGHTS (15, LDR) and
LUMP_WORLDLIGHTS_HDR (54).  Source's light cache lights a static prop that has
no .vhv bake from the ambient cube PLUS these; we had only the cube, which
VRAD fills with bounce alone -- IsLeafAmbientSurfaceLight
(utils/vrad/leaf_ambient_lighting.cpp:183-198) admits a light to the cube only
if it is an unstyled emit_surface dim enough to pass a 1/512^2 test, and on
surf_tensor2 that is 0 of 603 lights.  The other 603 simply never reached any
model.

WHAT IS KEPT, and each exclusion is a decision, not an oversight:

  emit_surface/point/spotlight  KEPT.  These have real distance falloff, so a
    light in another room contributes almost nothing even before the PVS test.

  emit_skylight/emit_skyambient  DROPPED.  Both return 1.0 from
    Engine_WorldLightDistanceFalloff -- no falloff at ANY distance -- so they
    apply everywhere unless you can answer "does this point see sky".  Source
    answers it with a trace that must end on a SURF_SKY face.  We have no such
    trace yet, and the map's own LEAF_FLAGS_SKY cannot stand in for one: it
    means "3D sky is somewhere in this leaf's PVS" (bspfile.h:741) and is set
    on 52.8% of surf_tensor2's leaves including the sealed concrete room the
    prop in the bug report stands in.  Measured, these two are 0.054 0.112
    0.263 against 0.029 0.042 0.054 for every local light combined -- roughly
    3x everything else, and blue.  Applying them wrongly indoors would be a
    worse bug than the one being fixed.  See hl2_lt_worldlight's description.

  style != 0  DROPPED.  A switchable or animated light's contribution is a
    function of the lightstyle, and this term is solved once per prop.

  DWL_FLAGS_INAMBIENTCUBE  DROPPED.  VRAD already put that light in the cube
    we are adding to; counting it again would double it.

  cluster < 0  DROPPED.  A light with no cluster cannot be PVS-tested, and
    pvs[-1] reads the byte before the buffer (see :6702).

THE LUMP VERSION -- and FTESurf Patch 308, which is where the 100-byte variant
stopped being a guess.

Patch 302 refused lump version 1 (a 100-byte stride, measured on surf_fantasy)
because the extra 12 bytes are undocumented: public/bspfile.h caps at
BSPVERSION 20 and worldlights is absent from its versioned-lumps enum, and
Momentum's own client rejects such a lump outright
(game/client/momentum/worldlight.cpp:161).  Refusing beat guessing.  It also
claimed the refusal "costs nothing today, because v21 maps ship full .vhv
bakes and take the baked path".  THAT PART WAS WRONG, and it is the reason
this is a patch rather than a cleanup: the bake path suppresses this term for
PROPS only (VBSP_AddWorldLightCube's prv->wl_suppress), while players,
viewmodels and every unbaked prop on those maps were left on bounce-only
lighting.  Measured over the installed library: 1314 maps, 123 of them
lumpversion 1, 39,641 worldlights refused.  Patch 302 and Patch 304 were both
inert on all 123.

THE LAYOUT IS NOW DERIVED RATHER THAN GUESSED, and the key is that
surf_fantasy ships TWICE -- CS:S (bsp v20, lump version 0, stride 88) and
Momentum (bsp v21, lump version 1, stride 100) -- with the SAME 777 lights.
Pairing the two builds by origin matches 777 of 777, which turns the v20 build
into a Rosetta stone: for every v20 field, scan the v21 record for the offset
that reproduces it across all 777 lights.  The answer is a single 12-byte
insertion immediately after `facing`, everything below shifted by 12:

    position 0, colour 12, facing 24, <12 NEW BYTES at 36>, viscluster 48,
    kind 52, lightstyle 56, cone_inner 60, cone_outer 64, cone_power 68, reach 72,
    falloff_const 76, falloff_linear 80, falloff_square 84, lightbits 88,
    surf_texref 92, attached_ent 96

Element-wise agreement with the CS:S build, 777 paired lights:
    position, lightstyle, cone_inner, cone_outer, cone_power, reach, the
    falloff triple, surf_texref, attached_ent ... 100.00%
    colour, facing, kind ......... 99.74%  (2 lights; the map was RECOMPILED)
    viscluster .................... 52.12%  (a function of the vis tree, which
                                             must differ between two compiles)
    lightbits ..................... 0.26%   (the v21 compile sets Strata's new
                                             CASTENTITYSHADOWS bit, 0x2)
Every field that has to survive a recompile does; the three that do not, do
not for reasons that are themselves checkable.  The inserted 12 bytes read as
three floats and are ALL ZERO on all 777 -- consistent with the shadow offset
Strata added there (`shadow_shift` below), which is also what its name in the engine
that writes them would predict, and which we have no use for either way.

Validated beyond the one map it was derived from: across all 123 v21 maps in
the library, the derived offsets give a kind in 0..5 and a lightstyle in 0..63 for
every light and a unit-length `facing` for every light, with ZERO maps
failing.  That is 39,641 independent chances to disagree.

hl2_lt_wl21 0 restores the refusal exactly, for a map where this is suspected.
*/
#define DWL_FLAGS_INAMBIENTCUBE	0x0001	//public/bspfile.h:910-911
enum
{	//public/bspfile.h:899-907
	VWL_SURFACE = 0,
	VWL_POINT = 1,
	VWL_SPOTLIGHT = 2,
	VWL_SKYLIGHT = 3,
	VWL_QUAKELIGHT = 4,
	VWL_SKYAMBIENT = 5
};
typedef struct
{	//public/bspfile.h:914-935.  All members are 4 bytes, so this is 88 with no
	//padding on any target we build for; the static assert below says so.
	float	position[3];
	float	colour[3];
	float	facing[3];
	int		viscluster;
	int		kind;
	int		lightstyle;
	float	cone_inner;
	float	cone_outer;
	float	cone_power;
	float	reach;
	float	falloff_const;
	float	falloff_linear;
	float	falloff_square;
	int		lightbits;
	int		surf_texref;
	int		attached_ent;
} vlightrec_t;
/*
FTESurf Patch 308: the v21/Strata record.  Spelled out as its own struct rather
than as a stride plus offset arithmetic, because the ONE thing that can go wrong
here is a field landing in the wrong slot, and a struct makes that a compile-time
statement the reader can check against the table in the essay above.  The field
names and order are identical to vlightrec_t apart from shadow_shift;
VBSP_WorldLight21 copies one into the other so there is a single parsing loop and
no second copy of the filtering rules to drift.
*/
typedef struct
{
	float	position[3];
	float	colour[3];
	float	facing[3];
	float	shadow_shift[3];	//the 12 new bytes; zero on all 39,641 measured
	int		viscluster;
	int		kind;
	int		lightstyle;
	float	cone_inner;
	float	cone_outer;
	float	cone_power;
	float	reach;
	float	falloff_const;
	float	falloff_linear;
	float	falloff_square;
	int		lightbits;
	int		surf_texref;
	int		attached_ent;
} vlightrec21_t;
static void VBSP_WorldLight21 (const vlightrec21_t *in, vlightrec_t *out)
{	//shadow_shift is READ AND DROPPED: it offsets the shadow-casting origin
	//for Strata's entity shadows, which this engine does not do, and it is zero on
	//every light in the library anyway.
	memcpy(out->position, in->position, sizeof(out->position));
	memcpy(out->colour,   in->colour,   sizeof(out->colour));
	memcpy(out->facing,   in->facing,   sizeof(out->facing));
	out->viscluster		= in->viscluster;
	out->kind			= in->kind;
	out->lightstyle		= in->lightstyle;
	out->cone_inner		= in->cone_inner;
	out->cone_outer		= in->cone_outer;
	out->cone_power		= in->cone_power;
	out->reach			= in->reach;
	out->falloff_const	= in->falloff_const;
	out->falloff_linear	= in->falloff_linear;
	out->falloff_square	= in->falloff_square;
	out->lightbits		= in->lightbits;
	out->surf_texref	= in->surf_texref;
	out->attached_ent	= in->attached_ent;
}
//Source's cube face order, +x -x +y -y +z -z -- utils/vrad/leaf_ambient_lighting.cpp:20-28.
static const vec3_t vbsp_boxdirections[6] =
{
	{ 1, 0, 0}, {-1, 0, 0},
	{ 0, 1, 0}, { 0,-1, 0},
	{ 0, 0, 1}, { 0, 0,-1}
};
/*FTESurf Patch 2162.  Strata's worldlights v2 is v1's 100-byte record with the light's modes packed above the emit type:
  kind = emit | specular<<8 | direct<<16 | indirect<<24 (momentum.fgd BaseClusteredLight: specular 0 none 2 dynamic,
  direct 0 none 1 static 2 dynamic, indirect 0 none 1 static).  NaissanceE's 722 lamps are 0x01020201; its 187 huge
  lights (50% falloff 30000 units) are 0x201, specular only.  Those are kept here as the fill.*/
static void VBSP_LoadStrataFill(model_t *mod, qbyte *mod_base, vlump_t *l)
{
	vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
	size_t i, n;
	float scale = hl2_lt_strata_fill ? hl2_lt_strata_fill->value : 0;
	if (sizeof(vlightrec21_t) != 100 || l->filelen % 100)
		return;
	//FTESurf Patch 2171: kept for the ambient either way, and baked only where the renderer does not sum them per pixel
	//(OpenGL 3.3 with r_gl_rt_fill).  r_source_rtlights is not read: the map's render_set arrives after this load.
	prv->strinpass = cvarfuncs->GetFloat("r_strata_inpass") > 0;
	prv->strbake = scale > 0 && !prv->strinpass;
	n = l->filelen / 100;
	prv->strfill = n ? plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->strfill) * n) : NULL;
	for (i = 0; prv->strfill && i < n; i++)
	{
		vlightrec_t rec;
		struct vstratafill_s *f;
		unsigned int type;
		int j, emit;
		VBSP_WorldLight21((const vlightrec21_t*)(mod_base + l->fileofs + i*100), &rec);
		type = (unsigned int)LittleLong(rec.kind);
		emit = type & 0xff;
		if ((emit != VWL_POINT && emit != VWL_SPOTLIGHT) || ((type >> 8) & 0xff) != 2 || ((type >> 16) & 0xff) != 0)
			continue;
		f = &prv->strfill[prv->numstrfill++];
		for (j = 0; j < 3; j++)
		{
			f->origin[j] = LittleFloat(rec.position[j]);
			f->intensity[j] = LittleFloat(rec.colour[j]) * scale;
			f->normal[j] = LittleFloat(rec.facing[j]);
		}
		f->stopdot = LittleFloat(rec.cone_inner);
		f->stopdot2 = LittleFloat(rec.cone_outer);
		f->constant_attn = LittleFloat(rec.falloff_const);
		f->linear_attn = LittleFloat(rec.falloff_linear);
		f->quadratic_attn = LittleFloat(rec.falloff_square);
		f->spot = emit == VWL_SPOTLIGHT;
	}
	if (prv->numstrfill && prv->strbake)
		Con_Printf("%s: %u Strata specular-only lights baked as fill (hl2_lt_strata_fill %g)\n", mod->name,
			(unsigned int)prv->numstrfill, scale);
	else if (prv->numstrfill)
		Con_Printf("%s: %u Strata specular-only lights left to the renderer, which sums them per pixel (r_strata_inpass)\n",
			mod->name, (unsigned int)prv->numstrfill);
}

//FTESurf Patch 2162: one fill light's colour at a point, and the unit direction to it; false = none reaches.
static qboolean VBSP_StrataFillAt(const struct vstratafill_s *f, const vec3_t point, vec3_t colour, vec3_t dir)
{
	float d, den, atten;
	VectorSubtract(f->origin, point, dir);
	d = VectorNormalize(dir);
	den = f->constant_attn + f->linear_attn*d + f->quadratic_attn*d*d;
	if (!(den > 0))
		return false;
	atten = 1 / den;
	if (f->spot)
	{
		float dot = -DotProduct(dir, f->normal);
		if (dot <= f->stopdot2)
			return false;
		if (dot < f->stopdot && f->stopdot > f->stopdot2)
			atten *= (dot - f->stopdot2) / (f->stopdot - f->stopdot2);
	}
	VectorScale(f->intensity, atten, colour);
	return true;
}

//FTESurf Patch 2162: the summed fill, levelled off toward hl2_lt_strata_fillmax.
static void VBSP_StrataFillCompress(vec3_t v)
{
	float cap = hl2_lt_strata_fillmax ? hl2_lt_strata_fillmax->value : 0;
	float sat = hl2_lt_strata_fillsat ? bound(0, hl2_lt_strata_fillsat->value, 1) : 1;
	float lum = 0.2126f*v[0] + 0.7152f*v[1] + 0.0722f*v[2];
	int c;
	for (c = 0; c < 3; c++)
		v[c] = lum + (v[c] - lum) * sat;
	if (cap > 0)
		for (c = 0; c < 3; c++)
			v[c] = cap * v[c] / (cap + v[c]);
}

//FTESurf Patch 2171: the neutral ambient beside the bake, or beside the renderer's per-pixel lights (fitted apart); neither
//with neither (hl2_lt_strata_fill 0 where the renderer cannot)
static float VBSP_StrataAmbient(const vbspinfo_t *prv)
{
	cvar_t *c = prv->strbake ? hl2_lt_strata_ambient : prv->strinpass ? hl2_lt_strata_ambientpx : NULL;
	return c ? max(0, c->value) : 0;
}

//FTESurf Patch 2162: the fill and ambient into a model's ambient cube (Source's six axes, VBSP_CubeAlongDir).
static void VBSP_StrataFillCube(const vbspinfo_t *prv, const vec3_t point, vec3_t cube[6])
{
	static const vec3_t axes[6] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
	size_t i;
	int k;
	vec3_t fill[6] = {{0}};
	if (!prv->numstrfill)
		return;
	for (i = 0; prv->strbake && i < prv->numstrfill; i++)
	{
		vec3_t colour, dir;
		if (!VBSP_StrataFillAt(&prv->strfill[i], point, colour, dir))
			continue;
		for (k = 0; k < 6; k++)
		{
			float w = DotProduct(dir, axes[k]);
			if (w > 0)
				VectorMA(fill[k], w, colour, fill[k]);
		}
	}
	for (k = 0; prv->strbake && k < 6; k++)
	{
		VBSP_StrataFillCompress(fill[k]);
		VectorAdd(cube[k], fill[k], cube[k]);
	}
	if (prv->strblack)
	{
		float amb = VBSP_StrataAmbient(prv);
		for (k = 0; amb > 0 && k < 6; k++)
		{
			cube[k][0] += amb;
			cube[k][1] += amb;
			cube[k][2] += amb;
		}
	}
}

#ifdef HAVE_CLIENT
//FTESurf Patch 2162: linear RGB as Source's ColorRGBExp32 (value = c * 2^e / 255), for VBSP_ConvertLuxel.
static void VBSP_LinearToRGBExp(const vec3_t rgb, qbyte out[4])
{
	float m = max(rgb[0], max(rgb[1], rgb[2]));
	int e, c;
	if (!(m > 0))
	{
		memset(out, 0, 4);
		return;
	}
	e = bound(-128, (int)ceil(log2(m)), 127);
	for (c = 0; c < 3; c++)
		out[c] = (qbyte)bound(0, (int)(rgb[c] * 255 / ldexp(1, e) + 0.5f), 255);
	out[3] = (qbyte)(signed char)e;
}

/*FTESurf Patch 2162: the fill (and the ambient, where the map's own lightmap is black) into world faces' first-style
  luxels, added to what the lump holds.  Evaluated every 4 luxels across a face and interpolated: it changes slowly.
  Bumped faces (four luxel sets) are left alone.*/
static void VBSP_StrataFillLightmap(model_t *mod, const vbsp_luxeltable_t *table)
{
	vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
	size_t i, k;
	int si;
	float amb;
	unsigned int faces = 0;
	if (!prv->numstrfill || !mod->lightdata || !prv->lightraw)
		return;
	prv->strblack = true;
	for (k = 0; k + 4 <= prv->lightrawsize && prv->strblack; k += 4)
		if (prv->lightraw[k] | prv->lightraw[k+1] | prv->lightraw[k+2])
			prv->strblack = false;
	amb = prv->strblack ? VBSP_StrataAmbient(prv) : 0;
	if (!prv->strbake && !(amb > 0))
		return;
	for (si = 0; si < mod->numsurfaces; si++)
	{
		msurface_t *surf = mod->surfaces + si;
		const struct vbsptexinfo_s *ti;
		const float *pn;
		float m[3][3], inv[3][3], det, sgn;
		int w, h, gw, gh, x, y, gx, gy;
		vec3_t *grid, nrm;
		size_t ofs;
		if (!surf->samples || !surf->plane || !surf->texinfo || surf->styles[0] == INVALID_LIGHTSTYLE)
			continue;
		ti = &prv->texinfo[surf->texinfo - mod->texinfo];
		if (ti->bumped)
			continue;
		w = surf->extents[0] + 1;
		h = surf->extents[1] + 1;
		ofs = surf->samples - mod->lightdata;
		if (w <= 0 || h <= 0 || ofs + (size_t)w*h*4 > prv->lightrawsize)
			continue;
		pn = surf->plane->normal;
		sgn = (surf->flags & SURF_PLANEBACK) ? -1 : 1;
		VectorScale(pn, sgn, nrm);
		//luxel (s, t) -> world: lmvecs . P + w = s, t;  plane . P = dist
		for (k = 0; k < 3; k++)
		{
			m[0][k] = ti->lmvecs[0][k];
			m[1][k] = ti->lmvecs[1][k];
			m[2][k] = pn[k];
		}
		det = m[0][0]*(m[1][1]*m[2][2]-m[1][2]*m[2][1]) - m[0][1]*(m[1][0]*m[2][2]-m[1][2]*m[2][0]) + m[0][2]*(m[1][0]*m[2][1]-m[1][1]*m[2][0]);
		if (!(fabs(det) > 1e-8))
			continue;
		inv[0][0] = (m[1][1]*m[2][2]-m[1][2]*m[2][1])/det; inv[0][1] = (m[0][2]*m[2][1]-m[0][1]*m[2][2])/det; inv[0][2] = (m[0][1]*m[1][2]-m[0][2]*m[1][1])/det;
		inv[1][0] = (m[1][2]*m[2][0]-m[1][0]*m[2][2])/det; inv[1][1] = (m[0][0]*m[2][2]-m[0][2]*m[2][0])/det; inv[1][2] = (m[0][2]*m[1][0]-m[0][0]*m[1][2])/det;
		inv[2][0] = (m[1][0]*m[2][1]-m[1][1]*m[2][0])/det; inv[2][1] = (m[0][1]*m[2][0]-m[0][0]*m[2][1])/det; inv[2][2] = (m[0][0]*m[1][1]-m[0][1]*m[1][0])/det;
		gw = (w - 1 + 3) / 4 + 1;
		gh = (h - 1 + 3) / 4 + 1;
		grid = plugfuncs->Malloc(sizeof(*grid) * gw * gh);
		if (!grid)
			continue;
		for (gy = 0; gy < gh; gy++)
			for (gx = 0; gx < gw; gx++)
			{
				float rhs[3];
				vec3_t p, c, dir, acc = {0, 0, 0};
				rhs[0] = surf->texturemins[0] + min(gx*4, w-1) + 0.5f - ti->lmvecs[0][3];
				rhs[1] = surf->texturemins[1] + min(gy*4, h-1) + 0.5f - ti->lmvecs[1][3];
				rhs[2] = surf->plane->dist;
				for (k = 0; k < 3; k++)
					p[k] = inv[k][0]*rhs[0] + inv[k][1]*rhs[1] + inv[k][2]*rhs[2];
				VectorMA(p, 1, nrm, p);	//a unit off the face, as VRAD samples
				for (i = 0; prv->strbake && i < prv->numstrfill; i++)
				{
					float d;
					if (VBSP_StrataFillAt(&prv->strfill[i], p, c, dir) && (d = DotProduct(dir, nrm)) > 0)
						VectorMA(acc, d, c, acc);
				}
				VBSP_StrataFillCompress(acc);
				acc[0] += amb; acc[1] += amb; acc[2] += amb;
				VectorCopy(acc, grid[gy*gw + gx]);
			}
		for (y = 0; y < h; y++)
			for (x = 0; x < w; x++)
			{
				int x0 = x/4, y0 = y/4, x1 = min(x0+1, gw-1), y1 = min(y0+1, gh-1);
				float fx = (x0 == x1) ? 0 : (x - x0*4) / (float)(min(x1*4, w-1) - x0*4);
				float fy = (y0 == y1) ? 0 : (y - y0*4) / (float)(min(y1*4, h-1) - y0*4);
				const qbyte *src = prv->lightraw + ofs + 4*(y*w + x);
				vec3_t v;
				qbyte enc[4];
				float scale = ldexp(1, (signed char)src[3]) / 255;
				for (k = 0; k < 3; k++)
				{
					float a = grid[y0*gw+x0][k] + (grid[y0*gw+x1][k] - grid[y0*gw+x0][k]) * fx;
					float b = grid[y1*gw+x0][k] + (grid[y1*gw+x1][k] - grid[y1*gw+x0][k]) * fx;
					v[k] = src[k] * scale + a + (b - a) * fy;
				}
				VBSP_LinearToRGBExp(v, enc);
				((unsigned int*)surf->samples)[y*w + x] = VBSP_ConvertLuxel(enc, table);
			}
		plugfuncs->Free(grid);
		faces++;
	}
	Con_DPrintf("%s: Strata fill baked into %u faces' lightmaps%s\n", mod->name, faces, prv->strblack ? " (black lightmap: ambient added)" : "");
}
#endif

static void VBSP_LoadWorldLights (model_t *mod, qbyte *mod_base, vlump_t *hdr, vlump_t *ldr, qboolean usehdr, int bspversion)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	vlump_t		*l;
	vlightrec_t *in;
	size_t		i, count, kept = 0, stride;
	size_t		drop_sky = 0, drop_style = 0, drop_cube = 0, drop_cluster = 0, drop_v25 = 0, drop_rt = 0;
	qboolean	v21, v2;
	//FTESurf Patch 1777: Strata (BSP v25) keeps a map's local lights off unbaked models -- see hl2_lt_wlv25
	qboolean	v25drop = bspversion >= 25 && hl2_lt_wlv25 && hl2_lt_wlv25->ival;

	prv->wl_pvscluster = -2;	//GMalloc zeroes prv, and 0 is a real cluster number.

	/*
	The same three-way the ambient cube makes (:9014-9021) and for the same
	reason: VRAD writes a full-size HDR lump of zeros on an LDR-only compile, so
	the choice is by CONTENT and must agree with the lightmap's.  Note that this
	FALLS BACK, which is exactly why neither half may be put on Patch 298's
	retirement list while a renderer exists -- see the census at :9522.
	*/
	if (hdr && hdr->filelen && usehdr)
		l = hdr;
	else if (ldr && ldr->filelen)
		l = ldr;
	else if (hdr && hdr->filelen)
		l = hdr;
	else
		return;

	//FTESurf Patch 308: version 1 is Strata's 100-byte record, derived above.
	//Anything else is still refused -- this accepts the two layouts it can name,
	//it does not accept "whatever stride divides the lump", which is how a wrong
	//guess would look from here.
	if (l->version == 2)
		VBSP_LoadStrataFill(mod, mod_base, l);	//FTESurf Patch 2162: its fill lights
	//FTESurf Patch 2168: version 2 is version 1's record with the light's modes packed above the emit type
	//(VBSP_LoadStrataFill); its static lights are read as version 1's are
	v2 = (l->version == 2) && hl2_lt_wlv2 && hl2_lt_wlv2->ival;
	v21 = ((l->version == 1) && hl2_lt_wl21 && hl2_lt_wl21->ival) || v2;
	if (l->version != 0 && !v21)
	{	//Two different reasons land here and they want different words: a version
		//nobody has a layout for, versus Strata's version 1 turned off by hand.
		//Reading "unknown layout" in a log while holding hl2_lt_wl21 0 would send
		//the next reader looking for a parser bug that is not there.
		if (l->version == 1)
			Con_DPrintf("%s: worldlights lump is Strata's version 1 -- skipped by hl2_lt_wl21 0"
				CON_WARNING " (models fall back to bounce-only lighting)\n", mod->name);
		else if (l->version == 2)
			Con_DPrintf("%s: worldlights lump is Strata's version 2 -- skipped by hl2_lt_wlv2 0"
				CON_WARNING " (models fall back to bounce-only lighting, and no sun)\n", mod->name);
		else
			Con_DPrintf("%s: worldlights lump is version %i -- skipped" CON_WARNING
				" (only 0 and Strata's 1 have a known layout; models keep bounce-only lighting)\n",
				mod->name, l->version);
		return;
	}
	stride = v21 ? sizeof(vlightrec21_t) : sizeof(vlightrec_t);
	if (sizeof(vlightrec_t) != 88 || sizeof(vlightrec21_t) != 100 || l->filelen % stride)
	{
		Con_Printf(CON_ERROR "VBSP_LoadWorldLights: funny lump size\n");
		return;
	}
	count = l->filelen / stride;
	if (!count)
		return;	//GMalloc(0) returns a non-NULL zero-byte block (:1955), so guard first.

	in = (vlightrec_t*)(mod_base + l->fileofs);
	prv->worldlights = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->worldlights)*count);
	for (i = 0; i < count; i++)
	{
		vlightrec_t rec;
		int type, style, flags, cluster;
		struct vworldlight_s *out;
		int j;

		//FTESurf Patch 308: one parsing loop for both layouts.  The v21 record is
		//widened into the v20 one FIRST, so every filter, every field read and the
		//census below are written once and cannot diverge between the two strides.
		if (v21)
			VBSP_WorldLight21((const vlightrec21_t*)((qbyte*)in + i*stride), &rec);
		else
			rec = in[i];

		type = LittleLong(rec.kind);
		style = LittleLong(rec.lightstyle);
		flags = LittleLong(rec.lightbits);
		cluster = LittleLong(rec.viscluster);
		if (v2)
		{	//FTESurf Patch 2168: emit | specular<<8 | direct<<16 | indirect<<24.  A static light (direct 1), or one with
			//no modes at all (an older Strata compile: 48,000 of the library's records), is VRAD's light as in version 1.
			//Direct 2 is drawn in realtime (the light_rt import) and direct 0 with a mode is specular-only (P2162's
			//fill): adding either to models' light would count it twice or light what Strata does not.
			unsigned int t = (unsigned int)type;
			unsigned int spec = (t >> 8) & 0xff, direct = (t >> 16) & 0xff, indirect = (t >> 24) & 0xff;
			if (!(direct == 1 || (!spec && !direct && !indirect)))
				{ drop_rt++; continue; }
			type = t & 0xff;
		}

		if (type == VWL_SKYLIGHT && style == 0 && !(flags & DWL_FLAGS_INAMBIENTCUBE) && !prv->sun_have)
		{	//FTESurf Patch 1722
			prv->sun_have = true;
			for (j = 0; j < 3; j++)
			{
				prv->sun_normal[j]		= LittleFloat(rec.facing[j]);
				prv->sun_intensity[j]	= LittleFloat(rec.colour[j]);
			}
		}
		if (type != VWL_SURFACE && type != VWL_POINT && type != VWL_SPOTLIGHT)
			{ drop_sky++; continue; }
		if (style != 0)
			{ drop_style++; continue; }
		if (flags & DWL_FLAGS_INAMBIENTCUBE)
			{ drop_cube++; continue; }
		if (cluster < 0)
			{ drop_cluster++; continue; }
		if (v25drop)
			{ drop_v25++; continue; }

		out = &prv->worldlights[kept++];
		for (j = 0; j < 3; j++)
		{
			out->origin[j]		= LittleFloat(rec.position[j]);
			out->intensity[j]	= LittleFloat(rec.colour[j]);
			out->normal[j]		= LittleFloat(rec.facing[j]);
		}
		out->cluster		= cluster;
		out->type			= type;
		out->stopdot		= LittleFloat(rec.cone_inner);
		out->stopdot2		= LittleFloat(rec.cone_outer);
		out->exponent		= LittleFloat(rec.cone_power);
		out->radius			= LittleFloat(rec.reach);
		out->constant_attn	= LittleFloat(rec.falloff_const);
		out->linear_attn	= LittleFloat(rec.falloff_linear);
		out->quadratic_attn	= LittleFloat(rec.falloff_square);
	}
	prv->numworldlights = kept;

	//One line per map.  The drop counts are here because "the props are still
	//dark" and "every light was filtered out" look identical from inside the
	//game, and that is the distinction this line exists to make.
	//FTESurf Patch 308 adds the layout to it, because "v21 accepted" and "v21
	//still refused" were previously distinguishable only by the ABSENCE of this
	//line, and an absent line reads as "the map has no worldlights".
	Con_DPrintf("%s: worldlights %s v%i (%u-byte%s), %u of %u usable (%u sky, %u styled, %u already in cube, %u clusterless, %u Strata v25 hl2_lt_wlv25, %u realtime or specular-only)%s\n",
		mod->name, (l == hdr) ? "HDR" : "LDR", l->version,
		(unsigned)stride, v21 ? ", Strata" : "",
		(unsigned)kept, (unsigned)count, (unsigned)drop_sky, (unsigned)drop_style,
		(unsigned)drop_cube, (unsigned)drop_cluster, (unsigned)drop_v25, (unsigned)drop_rt,
		(kept || drop_v25) ? "" : CON_WARNING" -- hl2_lt_worldlight can do nothing on this map");
}

/*
FTESurf Patch 302 -- the direct term, added into a six-face cube.

This generalises AddEmitSurfaceLights (utils/vrad/leaf_ambient_lighting.cpp:92-136)
from emit_surface to the three local types. Patch 302 originally replaced VRAD's
TestLine with only a PVS test. That removed most unrelated lights, but a visible
cluster does not mean an unobstructed light ray: it still leaked around walls.
Patch 509 keeps PVS as a broadphase, then traces each contributing local light
against opaque world brushes and ray-collidable displacements. Prop/mover
shadows and skylight tracing remain outside this world-only approximation.
*/
/*
FTESurf Patch 308, the second half: `ignoresuppress`.

prv->wl_suppress means "this prop has a .vhv bake, so its direct light is already
counted -- do not add it again".  That is right for VBSP_LightPointValues, whose
output IS the prop's level.  It is WRONG for VBSP_LightPointCube, whose output is
read by exactly one thing: vertexlit.glsl's #BUMPCUBE, which uses it as a RATIO,

    light *= clamp(pow((cube(n_bumped)+eps) / (cube(n_geom)+eps), 1/2.2), 0, 4)

A ratio of a cube against itself carries no level.  It is exactly 1.0 whenever the
bumped normal equals the geometric one -- a flat normal map, an unbumped material,
or an empty cube -- and it is invariant under scaling the cube, so it cannot
double-count a bake no matter how bright the bake is.  What it CAN carry is the
cube's anisotropy, and that is precisely what the suppression was starving it of.

Measured, over 200 real leaf ambient cubes and the normal-tilt distribution of
fan/moss_n.vtf (mean 6.8 deg), as a change in 0..255 levels on a mid-grey pixel:

    bounce-only cube (what a baked prop gets today)   mean 1.72   above 3 levels on  11 of 200
    with the direct term added                        mean 4.41   above 3 levels on 193 of 200

i.e. the ratio sits BELOW the ~3-level threshold at which anything is visible on
screen, and adding the light it was already allowed to see for unbaked props puts
it above.  This is the same fact that made Patch 268 C measure nothing, read from
the other end -- and note that 268 C's headline "mean ratio 0.9941" never was
evidence for its conclusion: the mean of a ratio over a symmetric tilt
distribution is ~1 by construction.  On a hard top-lit cube the mean is 1.6001
while the MEDIAN pixel moves 0.22 levels.  Mean and spread are independent here;
only the spread is visible.

Gated on hl2_cubelight rather than on a cvar of its own, deliberately: that cvar
is exactly "compile the shader that reads this cube", the cube has no other
consumer that is ever injected, and one value driving both halves is the Patch 304
lesson.  hl2_cubelight 0 is therefore bit-for-bit today, including this.
*/
static qboolean VBSP_WorldLightTrace(model_t *mod, const vec3_t point, const struct vworldlight_s *wl, struct vbsp_lightindex *learn)
{
	vbspinfo_t *prv = mod->meshinfo;
	vec3_t end, zero = {0, 0, 0};
	trace_t tr;
	if (!hl2_lt_occlusion || !hl2_lt_occlusion->ival)
		return true;
	if (!prv->wl_trace_model || !prv->wl_trace_model->funcs.NativeTrace)
		return false;	//a requested trace must not silently become PVS-only
	VectorCopy(wl->origin, end);
	//Surface emitters sit ON their brush: finish outside that face, rather than
	//blocking on the emitter itself. Do not move the receiving point.
	if (wl->type == VWL_SURFACE)
		VectorMA(end, 0.125f, wl->normal, end);
	prv->wl_trace_model->funcs.NativeTrace(prv->wl_trace_model, 0, NULLFRAMESTATE,
		NULL, point, end, zero, zero, false, FTECONTENTS_SOLID|VBSP_CONTENTS_LIGHTONLY, &tr);
	if (learn && !tr.startsolid && !tr.allsolid && tr.fraction < 1)
		VBSP_LightBoxLearn(learn, wl - prv->worldlights, point, end, tr.plane.normal, tr.plane.dist);
	return !tr.startsolid && !tr.allsolid && tr.fraction == 1;
}

static qboolean VBSP_WorldLightVisible(model_t *mod, const vec3_t point, const struct vworldlight_s *wl)
{
	return VBSP_WorldLightTrace(mod, point, wl, NULL);
}

/*FTESurf Patch 1722: Source's light cache admits emit_skylight to a model only when a trace from it toward the sun
  ends on a sky face (SURF_SKY 0x4 / SURF_SKY2D 0x2; the plugin keeps Source's surface flags).  Through the same
  world-only tree as the local lights: brushes and displacements, no props.  A miss is not sky (review 1: a ray
  through a seam would light an indoor model at full sun).*/
static qboolean VBSP_SunVisible(model_t *mod, const vec3_t point)
{
	vbspinfo_t *prv = mod->meshinfo;
	vec3_t end, zero = {0, 0, 0};
	trace_t tr;
	if (!prv->wl_trace_model || !prv->wl_trace_model->funcs.NativeTrace)
		return false;
	VectorMA(point, -65536, prv->sun_normal, end);
	memset(&tr, 0, sizeof(tr));
	prv->wl_trace_model->funcs.NativeTrace(prv->wl_trace_model, 0, NULLFRAMESTATE,
		NULL, point, end, zero, zero, false, FTECONTENTS_SOLID|VBSP_CONTENTS_LIGHTONLY, &tr);
	if (tr.startsolid || tr.allsolid)
		return false;
	return tr.fraction < 1 && tr.surface && (tr.surface->flags & (0x0004|0x0002));
}
static void VBSP_AddLightToCube(vec3_t cube[6], const struct vworldlight_s *wl, const vec3_t dir, float ratio);
//FTESurf Patch 1722: the sun into a cube, under hl2_lt_worldlight (its pre-302 control) and hl2_lt_sun
static void VBSP_AddSunCube(model_t *mod, const vec3_t point, vec3_t cube[6], qboolean ignoresuppress)
{
	vbspinfo_t *prv = mod->meshinfo;
	struct vworldlight_s sun;
	vec3_t todir;
	if (!prv || !prv->sun_have || !hl2_lt_sun || !hl2_lt_sun->ival || !hl2_lt_worldlight || !hl2_lt_worldlight->ival)
		return;
	if (prv->wl_suppress && !ignoresuppress)
		return;
	if (mod->lightfoldnosun)
		return;	//FTESurf Patch 1917: the engine's model takes the live cascade sun per pixel instead (gl_alias.c)
	if (!VBSP_SunVisible(mod, point))
		return;
	memset(&sun, 0, sizeof(sun));
	VectorCopy(prv->sun_intensity, sun.intensity);
	VectorNegate(prv->sun_normal, todir);	//from where it shines
	VBSP_AddLightToCube(cube, &sun, todir, 1);
}

/* FTESurf Patch 879: the renderer's water-occlusion test (gl_backend.c GLBE_WaterSeen) through Patch 509's
 * world-only tree: brushes and displacements, no props (a chain-link fence prop must not hide a pool), no
 * movers (the engine traces brush entities itself) and not the all-nodraw light-only brushes (SOLID, not
 * VBSP_CONTENTS_LIGHTONLY; narrower than Source's rule, see its #define). 1 blocked, 0 clear, -1 not one of
 * our maps or no tree.
 */
static int QDECL VBSP_OccluderTrace(model_t *mod, const vec3_t start, const vec3_t end)
{
	vbspinfo_t *prv;
	vec3_t zero = {0, 0, 0};
	trace_t tr;
	if (!mod || mod->loadstate != MLS_LOADED || mod->funcs.NativeTrace != VBSP_TraceVisual)
		return -1;
	prv = mod->meshinfo;
	if (!prv)
		return -1;
	if (!prv->wl_tried && qrenderer != QR_NONE)
	{	//built on the first trace that asks, on the main thread as the glare tree is (vis_built): a map
		//with no capture water, and every renderer-less server, never pays (bhop_matches: 420,675 leaves,
		//~26 MB kept)
		prv->wl_tried = true;
		prv->wl_requested = true;
		VBSP_BuildOccluderBIH(mod, "on the first occlusion request");
	}
	else if (!prv->wl_requested)
	{
		prv->wl_requested = true;
		Con_DPrintf("%s: occluder tree first requested: %s\n", mod->name,
			prv->wl_trace_model ? "already built (at load for the world lights)" : "none (no renderer)");
	}
	if (!prv->wl_trace_model || !prv->wl_trace_model->funcs.NativeTrace)
		return -1;
	memset(&tr, 0, sizeof(tr));
	prv->wl_trace_model->funcs.NativeTrace(prv->wl_trace_model, 0, NULLFRAMESTATE,
		NULL, start, end, zero, zero, false, FTECONTENTS_SOLID, &tr);
	if (tr.startsolid || tr.allsolid)
		return 0;	//an eye in solid cannot tell
	return tr.fraction < 1;
}

//FTESurf Patch 1283: one world light's unoccluded share at point (0 = none) and the direction to it, split out of
//VBSP_AddWorldLightCube unchanged so the remembered path computes exactly what the traced path does.
static float VBSP_WorldLightRatio(const struct vworldlight_s *wl, const vec3_t point, vec3_t dir)
{
	vec3_t	delta;
	float	d2, dist, falloff, angle, ratio;

	VectorSubtract(wl->origin, point, delta);
	d2 = DotProduct(delta, delta);

	//Engine_WorldLightDistanceFalloff, worldlight.cpp:36-87.
	if (wl->type == VWL_SURFACE)
	{
		if (wl->radius != 0 && d2 > wl->radius*wl->radius)
			return 0;
		//InvRSquared (public/mathlib/vector.h:2176-2190) clamps the
		//DENOMINATOR to a minimum of 1, so a light inside 1 unit saturates
		//at 1.0 rather than exploding.  That clamp is load-bearing.
		falloff = 1.0f / ((d2 > 1.0f) ? d2 : 1.0f);
	}
	else
	{
		dist = sqrt(d2);
		if (wl->radius != 0 && dist > wl->radius)
			return 0;
		falloff = wl->constant_attn + wl->linear_attn*dist + wl->quadratic_attn*d2;
		if (falloff < 1e-6f)
			falloff = 1e-6f;
		falloff = 1.0f / falloff;
	}
	if (falloff <= 0)
		return 0;

	if (d2 < 1e-8f)
		return 0;	//coincident with the light; no direction to give it.
	dist = sqrt(d2);
	VectorScale(delta, 1.0f/dist, dir);

	/*
	Engine_WorldLightAngle (leaf_ambient_lighting.cpp:57-73), emitter side
	only.  VRAD calls it with the NORMALISED DELTA in the snormal slot for
	cube work, which makes its first dot exactly 1 -- the receiving surface's
	own cosine is applied per cube face below instead, which is the only way
	a six-face cube can be built from a single call.
	*/
	if (wl->type == VWL_SURFACE)
	{
		angle = -DotProduct(dir, wl->normal);
		if (angle <= 0.01f)		//ON_EPSILON/10; behind the emitting surface
			return 0;
	}
	else if (wl->type == VWL_SPOTLIGHT)
	{
		float dot2 = -DotProduct(dir, wl->normal);
		if (dot2 <= wl->stopdot2)
			return 0;			//outside the penumbra entirely
		if (dot2 >= wl->stopdot)
			angle = 1.0f;		//inside the hot spot
		else
		{
			float span = wl->stopdot - wl->stopdot2;
			float e = (wl->exponent < 1.0f) ? 1.0f : wl->exponent;
			if (span < 1e-6f)
				span = 1e-6f;
			angle = pow((dot2 - wl->stopdot2) / span, e);
		}
	}
	else
		angle = 1.0f;			//a point light emits equally in every direction

	ratio = falloff * angle;
	return ratio > 0 ? ratio : 0;
}

static void VBSP_AddLightToCube(vec3_t cube[6], const struct vworldlight_s *wl, const vec3_t dir, float ratio)
{
	int f, j;
	for (f = 0; f < 6; f++)
	{
		float t = DotProduct(vbsp_boxdirections[f], dir);
		if (t > 0)
			for (j = 0; j < 3; j++)
				cube[f][j] += wl->intensity[j] * (t * ratio);
	}
}

/*FTESurf Patch 1283 (ENGINE_PATCHES.md): a caller sampling near its last point keeps a slot of per-light answers and
  re-traces hl2_lt_vbudget a call, never-traced brightest first, then brightness x age; bursts when untraced light is
  a large share. Untraced lights count at the share an even spread of them lets through (not the brightest: they are
  nearer, less often blocked). Static props, the census and hl2_lightprobe trace every light. False = trace normally.*/
#define VLVC_SLOTS	64
#define VLVC_NEAR	64.0f		//within this of a slot's last point is that caller again (callers this close share answers)
#define VLVC_SEED	1024.0f		//a new slot within this of another in the same cluster starts from its answers, all stale
#define VLVC_PICK	256			//hl2_lt_vbudget's ceiling
#define VLVC_FIRST	128			//a first sample's budget
#define VLVC_BURST	64			//a call whose untraced lights carry over VLVC_BURSTSHARE of the light
#define VLVC_BURSTSHARE	0.1f
#define VLVC_FRAMEMS	0.4		//(P2817; was 1.0) light traces a view may spend before later samples in it are held to VLVC_LATE
#define VLVC_CALLMS		0.25	//(P2817; was 0.5) and one sample: a burst where traces are long stops here, the rest estimated
#define VLVC_LATE		4
struct vlvcslot_s
{
	vec3_t			org;
	int				cluster;	//of org: a seed must be in the caller's, not through a wall
	unsigned int	used;		//vlvc clock at last use; 0 = free
	unsigned int	calls;		//this slot's own clock, which its stamps are read against
	unsigned int	stillfrom;	//the call its caller last stood still from: answers traced since are final
	qbyte			*vis;		//per world light: 0 not traced here, 1 visible, 2 blocked
	unsigned int	*when;		//calls when last traced
};
struct vlvccand_s
{
	unsigned int	light;
	float			ratio, w;	//share at the point, and that share of the light's brightest channel
	vec3_t			dir;
};
struct vlvc_s
{
	struct vlvcslot_s	slot[VLVC_SLOTS];
	unsigned int		clock;
	int					occl, wl;	//hl2_lt_occlusion/hl2_lt_worldlight the answers were traced under
	struct vlvccand_s	*cand;		//numworldlights of scratch
	float				heappri[VLVC_PICK];
	qbyte				heapnew[VLVC_PICK];	//never traced here: outranks every re-trace
	unsigned int		heapidx[VLVC_PICK];
	double				chk_t0, chk_err, chk_errmax, chk_trc, chk_tre;	//hl2_lt_vcache 2
	unsigned int		chk_n;
	unsigned int		last_nc, last_unk, last_how;	//the call just made: candidates, still untraced, 0 kept 1 fresh 2 seeded
	float				last_est, last_unkw, last_w;
	vec3_t				chk_worg;
	unsigned int		chk_wnc, chk_wunk, chk_whow;
	float				chk_west, chk_wden, chk_wnum, chk_wunkw, chk_ww;
};

#define VLVC_LESS(v,a,b) ((v)->heapnew[a] != (v)->heapnew[b] ? (v)->heapnew[a] < (v)->heapnew[b] : (v)->heappri[a] < (v)->heappri[b])
static void VBSP_LightCacheHeapDown(struct vlvc_s *v, unsigned int n, unsigned int k)
{	//min-heap on (never traced, priority): the cheapest pick sits at the root, ready to be replaced
	for (;;)
	{
		unsigned int l = 2*k+1, r = l+1, m = k;
		if (l < n && VLVC_LESS(v, l, m)) m = l;
		if (r < n && VLVC_LESS(v, r, m)) m = r;
		if (m == k)
			return;
		{
			float tp = v->heappri[k]; qbyte tn = v->heapnew[k]; unsigned int ti = v->heapidx[k];
			v->heappri[k] = v->heappri[m]; v->heapnew[k] = v->heapnew[m]; v->heapidx[k] = v->heapidx[m];
			v->heappri[m] = tp; v->heapnew[m] = tn; v->heapidx[m] = ti;
		}
		k = m;
	}
}

static qboolean VBSP_LightCacheCube(model_t *mod, const vec3_t point, int cluster, const qbyte *visbits, vec3_t cube[6], unsigned int *traced)
{
	vbspinfo_t			*prv = (vbspinfo_t*)mod->meshinfo;
	struct vlvc_s		*v = prv->lvc;
	struct vlvcslot_s	*s = NULL, *seed = NULL, *lru = NULL;
	size_t				i, n = prv->numworldlights, nc = 0;
	unsigned int		k, budget, npick = 0;
	float				best = VLVC_NEAR*VLVC_NEAR, bestseed = VLVC_SEED*VLVC_SEED, kw = 0, vw = 0, est;
	float				tw = 0, uw = 0, nw = 0, nvw = 0;	//all, untraced, and the guide sample (all / visible) light
	unsigned int		un = 0, spread, hbudget, unsettled = 0, nn = 0, done = 0;
	float				sw = 0, svw = 0;
	double				t0;
	int					occl = hl2_lt_occlusion ? hl2_lt_occlusion->ival : 0, wlv = hl2_lt_worldlight ? hl2_lt_worldlight->ival : 0;
	qboolean			fresh = false, claimed = false;

	*traced = 0;
	if (!n)
		return false;
	if (!v)
	{
		v = prv->lvc = plugfuncs->GMalloc(&mod->memgroup, sizeof(*v));
		v->cand = plugfuncs->GMalloc(&mod->memgroup, sizeof(*v->cand)*n);
		v->occl = occl;
		v->wl = wlv;
	}
	if (v->occl != occl || v->wl != wlv)
	{	//answers traced under other settings are not answers
		for (k = 0; k < VLVC_SLOTS; k++)
			v->slot[k].used = 0;
		v->occl = occl;
		v->wl = wlv;
	}
	budget = (hl2_lt_vbudget && hl2_lt_vbudget->ival > 0) ? hl2_lt_vbudget->ival : 1;
	if (budget > VLVC_PICK)
		budget = VLVC_PICK;

	if (!++v->clock)
	{	//wrapped: start the slots over rather than mis-order them
		for (k = 0; k < VLVC_SLOTS; k++)
			v->slot[k].used = 0;
		v->clock = 1;
	}
	for (k = 0; k < VLVC_SLOTS; k++)
	{
		struct vlvcslot_s *t = &v->slot[k];
		if (t->used)
		{
			vec3_t d;
			float d2;
			VectorSubtract(t->org, point, d);
			d2 = DotProduct(d, d);
			if (d2 < best) { best = d2; s = t; }
			if (d2 < bestseed && t->cluster == cluster) { bestseed = d2; seed = t; }
		}
		if (!lru || t->used < lru->used)
			lru = t;	//a free slot (used 0) is always the least recent
	}
	if (!s)
	{
		s = lru;
		claimed = true;
		if (!s->vis)
		{
			s->vis = plugfuncs->GMalloc(&mod->memgroup, n);
			s->when = plugfuncs->GMalloc(&mod->memgroup, sizeof(*s->when)*n);
		}
		if (seed && seed != s)
		{	//every answer stale: the brightest are re-traced first
			memcpy(s->vis, seed->vis, n);
			memset(s->when, 0, sizeof(*s->when)*n);
			s->calls = 1u<<20;
		}
		else if (!seed)
		{
			memset(s->vis, 0, n);
			s->calls = 0;
			fresh = true;
		}
		else
		{	//seed == s: the least recent slot is itself the near one; its own answers, all stale
			memset(s->when, 0, sizeof(*s->when)*n);
			s->calls = 1u<<20;
		}
	}
	if (!VectorEquals(s->org, point) || claimed)
		s->stillfrom = s->calls + 1;	//moved (or claimed): nothing traced before this call is final here
	s->used = v->clock;
	s->calls++;
	s->cluster = cluster;
	VectorCopy(point, s->org);
	v->last_how = fresh ? 1 : (seed && seed != s && s->calls == (1u<<20) + 1) ? 2 : 0;

	for (i = 0; i < n; i++)
	{
		const struct vworldlight_s *wl = &prv->worldlights[i];
		struct vlvccand_s *cd;
		vec3_t dir;
		float ratio;
		int c = wl->cluster;

		if (c >= mod->numclusters || !(visbits[c>>3] & (1<<(c&7))))
			continue;
		ratio = VBSP_WorldLightRatio(wl, point, dir);
		if (ratio <= 0)
			continue;
		cd = &v->cand[nc++];
		cd->light = i;
		cd->ratio = ratio;
		cd->w = ratio * max(wl->intensity[0], max(wl->intensity[1], wl->intensity[2]));
		VectorCopy(dir, cd->dir);
		tw += cd->w;
		if (!s->vis[i])
		{
			uw += cd->w;
			un++;
		}
		if (!s->vis[i] || s->when[i] < s->stillfrom)
			unsettled++;
	}
	if (!unsettled)
		budget = 0;		//still, and every light traced since: the answers are final
	if (fresh && budget < VLVC_FIRST)
		budget = VLVC_FIRST;
	else if (uw > VLVC_BURSTSHARE * tw && budget < VLVC_BURST)
		budget = VLVC_BURST;
	if (budget && prv->lvc_framespent * 1000 > VLVC_FRAMEMS && budget > VLVC_LATE)
		budget = VLVC_LATE;	//this view has spent its traces: estimate, and settle on later calls
	spread = (un > budget) ? budget / 4 : 0;	//more new lights than the budget: keep a quarter for an even spread
	hbudget = budget - spread;
	if (!hbudget && budget)
		hbudget = 1;
	t0 = plugfuncs->GetSeconds();

	for (i = 0; hbudget && i < nc; i++)
	{
		const struct vlvccand_s *cd = &v->cand[i];
		qbyte isnew = !s->vis[cd->light];
		float pri;
		if (!isnew && s->when[cd->light] >= s->stillfrom)
			continue;	//traced since the caller stood still: final
		pri = isnew ? cd->w : cd->w * (float)(s->calls - s->when[cd->light] + 1);
		if (npick < hbudget)
		{
			v->heappri[npick] = pri;
			v->heapnew[npick] = isnew;
			v->heapidx[npick] = i;
			npick++;
			if (npick == hbudget)
				for (k = hbudget/2 + 1; k-- > 0;)
					VBSP_LightCacheHeapDown(v, npick, k);
		}
		else if (isnew > v->heapnew[0] || (isnew == v->heapnew[0] && pri > v->heappri[0]))
		{
			v->heappri[0] = pri;
			v->heapnew[0] = isnew;
			v->heapidx[0] = i;
			VBSP_LightCacheHeapDown(v, npick, 0);
		}
	}
	for (k = npick/2 + 1; k-- > 0;)
		VBSP_LightCacheHeapDown(v, npick, k);	//a heap even when the candidates were fewer than the budget
	for (k = npick; k > 1; k--)
		{	//heapsort on the min-heap: the root goes to the end, so index 0 ends as the highest priority
			float tp = v->heappri[0]; qbyte tn = v->heapnew[0]; unsigned int ti = v->heapidx[0];
			v->heappri[0] = v->heappri[k-1]; v->heapnew[0] = v->heapnew[k-1]; v->heapidx[0] = v->heapidx[k-1];
			v->heappri[k-1] = tp; v->heapnew[k-1] = tn; v->heapidx[k-1] = ti;
			VBSP_LightCacheHeapDown(v, k-1, 0);
		}
	for (k = 0; k < npick; k++)
	{
		const struct vlvccand_s *cd = &v->cand[v->heapidx[k]];
		qbyte a;
		if ((k & 7) == 7 && (plugfuncs->GetSeconds() - t0) * 1000 > VLVC_CALLMS)
		{
			spread = 0;	//out of time: what is left stays untraced, estimated from what was traced
			break;
		}
		a = VBSP_WorldLightVisible(mod, point, &prv->worldlights[cd->light]) ? 1 : 2;
		if (!s->vis[cd->light])
		{	//only a guide when there is no spread: these are the brightest, not a fair sample
			nw += cd->w;
			nn++;
			if (a == 1)
				nvw += cd->w;
		}
		s->vis[cd->light] = a;
		s->when[cd->light] = s->calls;
		(*traced)++;
	}
	if (spread)
	{	//every step-th light still untraced, in light order: a fair sample of what is left
		unsigned int left = 0, step, seen = 0;
		for (i = 0; i < nc; i++)
			if (!s->vis[v->cand[i].light])
				left++;
		step = left / spread;
		if (step < 1)
			step = 1;
		sw = svw = 0;
		for (i = 0; i < nc && done < spread; i++)
		{
			const struct vlvccand_s *cd = &v->cand[i];
			qbyte a;
			if (s->vis[cd->light] || (seen++ % step))
				continue;
			if ((done & 7) == 7 && (plugfuncs->GetSeconds() - t0) * 1000 > VLVC_CALLMS)
				break;
			a = VBSP_WorldLightVisible(mod, point, &prv->worldlights[cd->light]) ? 1 : 2;
			sw += cd->w;
			if (a == 1)
				svw += cd->w;
			s->vis[cd->light] = a;
			s->when[cd->light] = s->calls;
			(*traced)++;
			done++;
		}
	}
	prv->lvc_framespent += plugfuncs->GetSeconds() - t0;

	for (i = 0; i < nc; i++)
		if (s->vis[v->cand[i].light])
		{
			kw += v->cand[i].w;
			if (s->vis[v->cand[i].light] == 1)
				vw += v->cand[i].w;
		}
	//the share untraced lights get: a fair spread sample, else the newly traced brightest, else what this slot
	//knows -- each only from 4 or more traces (one late trace is an all-or-nothing guess)
	if (done >= 4 && sw > 0)
		est = svw / sw;
	else if (nn >= 4 && nw > 0)
		est = nvw / nw;
	else
		est = (kw > 0) ? vw / kw : 1;
	v->last_nc = nc;
	v->last_est = est;
	v->last_unk = 0;
	v->last_unkw = v->last_w = 0;
	for (i = 0; hl2_lt_vcache->ival == 2 && i < nc; i++)
	{
		v->last_w += v->cand[i].w;
		if (!s->vis[v->cand[i].light])
		{
			v->last_unk++;
			v->last_unkw += v->cand[i].w;
		}
	}
	for (i = 0; i < nc; i++)
	{
		const struct vlvccand_s *cd = &v->cand[i];
		qbyte a = s->vis[cd->light];
		if (a == 1)
			VBSP_AddLightToCube(cube, &prv->worldlights[cd->light], cd->dir, cd->ratio);
		else if (!a && est > 0)
			VBSP_AddLightToCube(cube, &prv->worldlights[cd->light], cd->dir, cd->ratio * est);
	}
	return true;
}

static void VBSP_AddWorldLightCube (model_t *mod, const vec3_t point, vec3_t cube[6], qboolean ignoresuppress, qboolean report)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	qbyte		*visbits;
	int			leafnum, cluster;
	size_t		i;
	int			j, f;

	if (!prv || !prv->worldlights || !prv->numworldlights)
		return;
	if (!hl2_lt_worldlight || !hl2_lt_worldlight->ival)
		return;
	if (prv->wl_suppress && !ignoresuppress)
		return;
	if (prv->wl_seen && prv->wl_exact && !report && VectorEquals(point, prv->wl_seen->point))
	{	//FTESurf Patch 2719: traced already
		for (i = 0; i < prv->wl_seen->count; i++)
		{
			const struct vworldlight_s *wl = &prv->worldlights[prv->wl_seen->light[i]];
			vec3_t dir;
			float ratio = VBSP_WorldLightRatio(wl, point, dir);
			VBSP_AddLightToCube(cube, wl, dir, ratio);
		}
		return;
	}

	leafnum = VBSP_PointLeafnum(mod, point);
	if (leafnum < 0 || leafnum >= mod->numleafs)
		return;		//NOT leafnum=0 as :9073 does: leaf 0 is solid, and answering
					//a lighting question from the solid leaf would invent light.
	cluster = mod->leafs[leafnum].cluster;
	if (cluster < 0 || cluster >= mod->numclusters)
		return;

	//PVM_REPLACE guarantees the return is our own buffer (gl_model.h:262-272),
	//so the row survives whatever else calls VBSP_ClusterPVS this frame.
	if (prv->wl_pvscluster != cluster)
	{
		VBSP_ClusterPVS(mod, cluster, &prv->wl_pvs, PVM_REPLACE);
		prv->wl_pvscluster = cluster;
	}
	visbits = prv->wl_pvs.buffer;
	if (!visbits)
		return;

	if (!report && !prv->wl_exact && hl2_lt_vcache && hl2_lt_vcache->ival && hl2_lt_occlusion && hl2_lt_occlusion->ival)
	{
		vec3_t got[6], want[6];
		unsigned int trc, tre = 0;
		if (hl2_lt_vcache->ival != 2)
		{
			if (VBSP_LightCacheCube(mod, point, cluster, visbits, cube, &trc))
				return;
		}
		else
		{	//check: the remembered answer against tracing every light, measured on the whole cube it lands in
			struct vlvc_s *v;
			double num = 0, den = 0, now;
			memcpy(got, cube, sizeof(got));
			memcpy(want, cube, sizeof(want));
			if (VBSP_LightCacheCube(mod, point, cluster, visbits, got, &trc))
			{
				for (i = 0; i < prv->numworldlights; i++)
				{
					const struct vworldlight_s *wl = &prv->worldlights[i];
					vec3_t dir;
					float ratio;
					int c = wl->cluster;
					if (c >= mod->numclusters || !(visbits[c>>3] & (1<<(c&7))))
						continue;
					ratio = VBSP_WorldLightRatio(wl, point, dir);
					if (ratio <= 0)
						continue;
					tre++;
					if (VBSP_WorldLightVisible(mod, point, wl))
						VBSP_AddLightToCube(want, wl, dir, ratio);
				}
				for (f = 0; f < 6; f++)
					for (j = 0; j < 3; j++)
					{
						num += fabs(got[f][j] - want[f][j]);
						den += fabs(want[f][j]);
					}
				v = prv->lvc;
				v->chk_n++;
				v->chk_trc += trc;
				v->chk_tre += tre;
				if (den > 0)
				{
					v->chk_err += num / den;
					if (num / den > v->chk_errmax)
					{
						v->chk_errmax = num / den;
						VectorCopy(point, v->chk_worg);
						v->chk_wnc = v->last_nc; v->chk_wunk = v->last_unk; v->chk_whow = v->last_how;
						v->chk_west = v->last_est; v->chk_wden = den; v->chk_wnum = num;
						v->chk_wunkw = v->last_unkw; v->chk_ww = v->last_w;
					}
				}
				now = plugfuncs->GetSeconds();
				if (now - v->chk_t0 >= 5)
				{
					if (v->chk_n)
						Con_Printf("[vcache] %u samples: traces %.1f a sample (every light: %.1f); cube error mean %.4f, max %.4f\n",
							v->chk_n, v->chk_trc / v->chk_n, v->chk_tre / v->chk_n, v->chk_err / v->chk_n, v->chk_errmax);
					if (v->chk_n && v->chk_errmax > 0)
						Con_Printf("[vcache] worst at %.0f %.0f %.0f: |err| %.4f of %.4f; %u lights, %u untraced (%.4f of %.4f weight, est %.3f), %s\n",
							v->chk_worg[0], v->chk_worg[1], v->chk_worg[2], v->chk_wnum, v->chk_wden, v->chk_wnc, v->chk_wunk,
							v->chk_wunkw, v->chk_ww, v->chk_west, v->chk_whow == 1 ? "fresh" : v->chk_whow == 2 ? "seeded" : "kept");
					v->chk_t0 = now;
					v->chk_n = 0;
					v->chk_trc = v->chk_tre = v->chk_err = v->chk_errmax = 0;
				}
				memcpy(cube, got, sizeof(got));
				return;
			}
		}
	}

	for (i = 0; i < prv->numworldlights; i++)
	{
		const struct vworldlight_s *wl = &prv->worldlights[i];
		vec3_t	dir;
		float	ratio;
		int		c = wl->cluster;

		if (c >= mod->numclusters || !(visbits[c>>3] & (1<<(c&7))))
			continue;
		ratio = VBSP_WorldLightRatio(wl, point, dir);
		if (ratio <= 0)
			continue;
		{
			qboolean visible = VBSP_WorldLightVisible(mod, point, wl);
			if (report)
				Con_Printf("[lightprobe] light %u %s incident %.6f %.6f %.6f dir %.6f %.6f %.6f (type %i at %.0f %.0f %.0f, cluster %i, normal %.3f %.3f %.3f, stopdot %.3f %.3f, exp %g, attn %g %g %g)\n",
					(unsigned)i, visible ? "visible" : "blocked",
					wl->intensity[0]*ratio, wl->intensity[1]*ratio, wl->intensity[2]*ratio,
					dir[0], dir[1], dir[2], wl->type, wl->origin[0], wl->origin[1], wl->origin[2], wl->cluster,
					wl->normal[0], wl->normal[1], wl->normal[2], wl->stopdot, wl->stopdot2, wl->exponent,
					wl->constant_attn, wl->linear_attn, wl->quadratic_attn);
			if (!visible)
				continue;
		}
		VBSP_AddLightToCube(cube, wl, dir, ratio);
	}
}

/*
FTESurf Patch 304: read the cube the way Source reads it -- the n^2 convex
combination of the three faces a normal actually sees.

    out = sum_i  dir[i]^2 * cube[ the face light arrives from on axis i ]

Source's face order is +x -x +y -y +z -z, rgb[0] being light arriving FROM +x, so
a normal with a positive component on an axis takes the even face of that pair.
For a unit dir the three weights sum to 1, which makes this an interpolation and
not a gain: it can never return more than the brightest face it touches.

This is the same reconstruction the #AMBIENTCUBE path already performs in the
vertex shader (vertexlit.glsl:113-116) and the one VRAD itself would have used to
bake a .vhv for this prop, which is exactly why it is the right function to
define "the level on the lit side" and "the level on the unlit side" with.
*/
static void VBSP_CubeAlongDir (vec3_t cube[6], const vec3_t dir, vec3_t out)
{
	int i;
	VectorClear(out);
	for (i = 0; i < 3; i++)
	{
		float w = dir[i]*dir[i];
		if (w > 0)
			VectorMA(out, w, cube[i*2 + ((dir[i] >= 0)?0:1)], out);
	}
}
static qboolean VBSP_LightPointSourceEx(struct model_s *model, const vec3_t point, qboolean nosun, float *out, qboolean report);
static void VBSP_LightProbe_f(void)
{
	model_t *mod = vbsp_propstat.mod;
	vec3_t point, cube[6] = {{0}};
	char arg[64];
	int i;
	if (!mod || cmdfuncs->Argc() != 4)
	{
		Con_Printf("hl2_lightprobe x y z -- load a Source map and render a frame first\n");
		return;
	}
	for (i = 0; i < 3; i++)
	{
		cmdfuncs->Argv(i+1, arg, sizeof(arg));
		point[i] = atof(arg);
	}
	Con_Printf("[lightprobe] point %.3f %.3f %.3f occlusion %i\n",
		point[0], point[1], point[2], hl2_lt_occlusion ? hl2_lt_occlusion->ival : 0);
	VBSP_AddWorldLightCube(mod, point, cube, true, true);
	for (i = 0; i < 6; i++)
		Con_Printf("[lightprobe] face %i %.6f %.6f %.6f\n", i, cube[i][0], cube[i][1], cube[i][2]);
	{	//FTESurf Patch 1919: and Source's lighting state there (r_srclight), with the sun
		float st[4*SRCLIGHT_VEC4S];
		if (!VBSP_LightPointSourceEx(mod, point, false, st, true))
			Con_Printf("[srclight] no leaf cube here\n");
	}
}

//The former scale + desaturate of the base simplifies to a neutral additive lift.
//res_diffuse is the shader's ambient BASE; res_ambient is its directional range.
static void VBSP_FloorModelAmbient(vec3_t base, float minimum)
{
	float lum = 0.3f*base[0] + 0.59f*base[1] + 0.11f*base[2];
	int c;
	if (minimum <= 0 || lum >= minimum)
		return;
	if (lum <= 0.001f)
		VectorSet(base, minimum, minimum, minimum);
	else
		for (c = 0; c < 3; c++)
			base[c] += minimum - lum;
}

//fold: Patch 304's split whatever prv->fold_prop says -- LightPointFold's (Patch 1717)
static void VBSP_LightPointCubeEx(struct model_s *model, const vec3_t point, vec3_t res_diffuse, vec3_t res_ambient, vec3_t res_dir, vec3_t res_cube[6], qboolean fold)
{
	vbspinfo_t	*prv = (vbspinfo_t*)model->meshinfo;
	int leafnum = VBSP_PointLeafnum(model,point);
	if (leafnum < 0 || leafnum >= model->numleafs)	//nettest: a point outside the loaded leafs (a prop near the void / map edge) gives an out-of-range leaf -> OOB read of leafs[]/leaflight[count]; clamp it
		leafnum = 0;
	mleaf_t *leaf = model->leafs+leafnum;
	struct mleaflight_s *leaflight = prv->leaflight+leafnum;
	size_t j;
	vec3_t diff[6];
	float sig[6];

	if (res_cube)
		memset(res_cube, 0, sizeof(vec3_t)*6);

	/*
	FTESurf Patch 152 -- the gamma, which is why props needed a floor at all.

	Source's ambient cube is stored as ColorRGBExp32 and decodes to LINEAR light
	(c * 2^exponent).  Putting a linear value on screen needs a gamma encode; a
	multiply is not one.  surf_666's typical leaf decodes to about 0.034 linear:

	    linear * 160          ->    5.4 / 255   -- black
	    sRGB encode * 255     ->   55.6 / 255   -- what Source shows

	That factor of ten is the whole reason hl2_lt_min had to sit at 64 and do
	the lighting itself, which is what made every prop the same flat colour.

	The sRGB encode WAS the default and was turned off with the note "was 1,
	which pushed unbounded HDR leaf-ambient over 255 = white blow-out".  That
	diagnosis is right and the remedy was too broad: HDR ambient is unbounded so
	pow() runs away, but LDR ambient is bounded and the encode is exactly
	correct for it.  So the value is CLAMPED to 1.0 first -- crude tone mapping,
	but bounded -- and then encoded, which is right for LDR and safe for HDR.
	*/
	static cvar_t *srgbmag, *scale, *forceface;
	qboolean foldlevels = false;	//FTESurf Patch 1717: res_ambient holds lit-unlit (linear), see the encode
	if (!srgbmag)	srgbmag		= cvarfuncs->GetNVFDG("hl2_lt_srgb_mag","1",	0, "sRGB-encode model lighting (0 = plain linear scale by hl2_lt_scale). Source's ambient cube is LINEAR light and needs a gamma encode to be displayed; a multiply is not one. Values are clamped to 1.0 first so an HDR cube cannot run away through pow().", "");
	if (!scale)		scale		= cvarfuncs->GetNVFDG("hl2_lt_scale",	"255",	0, "Model-lighting brightness scale, applied after the encode. 255 maps a fully-lit luxel to white. The old default of 160 belonged to the linear path, where it was compensating for a missing gamma encode rather than setting a brightness.", "");
	if (!forceface)	forceface	= cvarfuncs->GetNVFDG("hl2_lt_face",	"-1",	0, "TEST", "TEST");

	if (prv->leaflight && leaflight->count)
	{
		vec3_t leafcube[6];
		VBSP_LeafAmbientCube(leaf, leaflight, point, leafcube);	//FTESurf Patch 780


		/*
		FTESurf Patch 302 -- the direct light goes in HERE, into the cube, and
		not into the entity fields further downstream.

		Everything below this point -- the dominant-direction solve, the diffuse
		split, hl2_lt_dirsign's two arms, the sRGB encode, hl2_lt_scale and
		hl2_lt_min's colour-preserving floor -- is a decomposition OF THIS CUBE.
		Adding the term here means all of it applies to the corrected cube
		exactly as it would have if VRAD had written the light into the cube in
		the first place, with no second copy of that arithmetic to drift.

		It also puts the term on the correct side of a naming trap.  The two
		fields this eventually feeds are transposed with respect to their names:
		res_diffuse becomes light_avg -> e_light_ambient, the shader's FLAT base,
		while res_ambient becomes light_range -> e_light_mul, the DIRECTIONAL
		amplitude gated by max(0,dot(n,e_light_dir)) (gl_alias.c:1602-1605).  A
		term written into one of those by hand lifts either only the lit faces or
		only the flat base; written into the cube it correctly does both.

		leafcube is a plain local: the six faces are small, this runs once per
		prop inside the light_known cache, and the loaded lump stays read-only so
		a second model sampling the same leaf is not looking at someone else's
		accumulation.
		*/
		vec3_t *rgb = leafcube;
		if (prv->numworldlights && hl2_lt_worldlight && hl2_lt_worldlight->ival && !prv->wl_suppress)
			VBSP_AddWorldLightCube(model, point, leafcube, false, false);	//the LEVEL: suppression stands
		VBSP_AddSunCube(model, point, leafcube, false);	//FTESurf Patch 1722
		VBSP_StrataFillCube(prv, point, leafcube);	//FTESurf Patch 2162
		//Share the raw cube, never its encoded/folded/floored output.
		if (res_cube)
			memcpy(res_cube, leafcube, sizeof(leafcube));

		VectorClear(res_ambient);
		for (j = 0; j < 6; j++)
			VectorAdd(res_ambient, rgb[j], res_ambient);
		VectorScale(res_ambient, 1.0/6, res_ambient);

		//try and figure out an average dir for the brightest direction
		for (j = 0; j < 6; j++)
		{
			VectorSubtract(rgb[j], res_ambient, diff[j]);
			sig[j] = VectorLength(diff[j]);
		}
		if (hl2_lt_fold && hl2_lt_fold->ival && (prv->fold_prop || fold))
		{
			/*
			FTESurf Patch 304 -- WHICH END OF THE RAMP THE FLAT BASE IS.

			The shader renders  base + w(n) * amp,  where base is e_light_ambient
			and is applied to EVERY vertex regardless of which way it faces.  The
			legacy fold below sets base = mean + the deviation toward the light --
			that is, roughly the value of the BRIGHTEST face -- and amp = the plain
			mean.  So a face turned away from every light in the map receives the
			bright-side level, and a face turned toward the light receives the
			bright side plus the mean on top of it.  Measured on tensor2's
			stage2_detail02 against what VRAD would have baked: the lit faces ran
			1.3-1.9x hot and the face pointing away from the light ran 13.6x hot.
			That single prop spanned 0.99 to 13.6, which is why no global scale
			could ever have fixed it.

			The fix is to put the base at the OTHER end of the ramp.  base is the
			level on the face turned away from the dominant direction, amp is the
			difference to the face turned toward it, and w(n) carries the model
			from one to the other.  Both levels are read with the same n^2 convex
			combination VRAD and #AMBIENTCUBE use, so the two ends are answers to
			the same question the rest of the engine asks, not new constants.

			AND THE RAMP HAS TO CHANGE WITH IT.  w(n) is a HALF-lambert in this
			mode -- 0.5+0.5*dot, which Source uses on models for exactly this
			reason -- because a plain lambert clamps flat at the base over the
			whole shadow hemisphere, and the true irradiance there keeps falling.
			vertexlit.glsl reads this same cvar through !!cvardf to pick the ramp,
			so the two halves cannot disagree.  Measured over a uniform sphere of
			normals rather than the handful the camera sees:

			            today      this fold     (mean |log2(rendered/truth)|)
			  tensor2   1.037        0.283
			  bounce    0.463        0.230       over 200 real leaf cubes
			            and it beat the legacy fold on 200 of those 200.

			The direction is taken from the SIGNED luminance difference of each
			opposing pair unconditionally -- it is not hl2_lt_dirsign's choice
			here.  This fold is a statement about which end of the ramp is which,
			so a direction that points the wrong way does not merely shade the
			wrong side, it swaps base and amp and inverts the model.  On the
			unsigned direction the same measurement gives 0.825 instead of 0.283.
			hl2_lt_dirsign still governs the legacy fold below, where it is a
			preference; here it would be a correctness bug and is not offered.
			*/
			static const vec3_t lumw = {0.299f, 0.587f, 0.114f};
			vec3_t lit, unlit, away;
			float len;

			for (j = 0; j < 3; j++)
				res_dir[j] = DotProduct(rgb[j*2], lumw) - DotProduct(rgb[j*2+1], lumw);
			len = VectorLength(res_dir);
			if (len < 1e-9)
			{
				/*
				A cube with no direction in it at all -- every face equal.  There
				is no lit end and no unlit end, so the honest answer is the flat
				level with NO directional half, which is also exactly what the n^2
				reconstruction returns for such a cube from every normal.  res_dir
				still has to be a unit vector because the consumer normalises it
				and would otherwise divide by zero.
				*/
				VectorSet(res_dir, 0, 0, 1);
				VectorCopy(res_ambient, res_diffuse);	//still the six-face mean at this point
				VectorClear(res_ambient);
			}
			else
			{
				VectorScale(res_dir, 1.0f/len, res_dir);
				VectorNegate(res_dir, away);
				VBSP_CubeAlongDir(rgb, res_dir, lit);
				VBSP_CubeAlongDir(rgb, away, unlit);
				VectorCopy(unlit, res_diffuse);
				//clamped at zero per channel: the direction is chosen on luminance,
				//so a strongly tinted cube can have one channel darker on the lit
				//side, and a negative amp would subtract light from the lit face.
				for (j = 0; j < 3; j++)
					res_ambient[j] = (lit[j] > unlit[j]) ? lit[j]-unlit[j] : 0;
				foldlevels = true;
			}
		}
		else if (hl2_lt_dirsign && hl2_lt_dirsign->ival)
		{
			/*
			FTESurf Patch 268 C2: point the direction TOWARD the light, which is what every
			consumer assumes -- vertexlit.glsl and defaultskin.glsl add
			max(0, dot(n, e_light_dir)) * e_light_mul, and gl_alias.c's inverse describes
			light_dir as "pointing TOWARD the light".

			The unsigned form in the else arm gets it backwards.  sig[] is the LENGTH of
			each face's deviation from the mean, so for a cube lit from above (+z 1.0, the
			other five 0.2, mean 0.333) sig[+z] is 0.667 and sig[-z] 0.133, and
			sig[-z] - sig[+z] points DOWN.  A length also has no sign at all: a cube bright
			on +x and dark on -x by the same amount gives equal lengths and no x component.
			Source's cube order is +x -x +y -y +z -z, rgb[0] being light arriving FROM +x.

			The signed luminance difference of each opposing pair fixes both, and the
			diffuse level then takes the face the direction now points at.  Off by default:
			on a map without per-vertex bakes this changes which side of every prop -- and
			of the player model -- is the lit one.
			*/
			static const vec3_t lumw = {0.299f, 0.587f, 0.114f};
			for (j = 0; j < 3; j++)
				res_dir[j] = DotProduct(rgb[j*2], lumw) - DotProduct(rgb[j*2+1], lumw);
			VectorNormalize(res_dir);

			VectorCopy(res_ambient, res_diffuse);
			for (j = 0; j < 3; j++)
			{
				if (res_dir[j]>=0)
					VectorMA(res_diffuse, res_dir[j], diff[j*2+0], res_diffuse);
				else
					VectorMA(res_diffuse, -res_dir[j], diff[j*2+1], res_diffuse);
			}
		}
		else
		{
			for (j = 0; j < 3; j++)
				res_dir[j] = sig[j*2+1] - sig[j*2];
			VectorNormalize(res_dir);

			//figure out how much light there should be in that direction.
			VectorCopy(res_ambient, res_diffuse);
			for (j = 0; j < 3; j++)
			{
				if (res_dir[j]>=0)	//nettest: was res_dir[0] on all 3 axes — leaned every prop's shading toward the X faces; index per-axis
					VectorMA(res_diffuse, res_dir[j], diff[j*2+1], res_diffuse);
				else
					VectorMA(res_diffuse, -res_dir[j], diff[j*2+0], res_diffuse);
			}
		}

		if (forceface->ival >= 0)
		{
			foldlevels = false;	//Patch 1717: both slots now hold the face itself
			VectorCopy(rgb[forceface->ival], res_diffuse);
			VectorCopy(rgb[forceface->ival], res_ambient);
			VectorClear(res_dir);
			res_dir[forceface->ival/3] = (forceface->ival&1)?-1:1;
		}

		if (srgbmag->value)
		{
			for (j = 0; j < 3; j++)
			{
				//Clamp BEFORE the encode.  pow() on an unbounded HDR luxel is
				//what blew this out last time; 1.0 is "fully lit" and anything
				//above it has nowhere brighter to go on an 8-bit screen anyway.
				float a = res_ambient[j], d = res_diffuse[j];
				if (foldlevels)
					a += d;	//Patch 1717: encode the lit LEVEL; sRGB(unlit)+sRGB(lit-unlit) drew lit faces up to 1.4x hot
				if (a > srgbmag->value) a = srgbmag->value;
				if (d > srgbmag->value) d = srgbmag->value;
				if (a < 0) a = 0;
				if (d < 0) d = 0;
				res_diffuse[j] = M_LinearToSRGB(d, srgbmag->value)*scale->value;
				res_ambient[j] = M_LinearToSRGB(a, srgbmag->value)*scale->value;
				if (foldlevels)
					res_ambient[j] = max(0, res_ambient[j] - res_diffuse[j]);
			}

			/*for (j = 0; j < 6; j++)
			{
				res_cube[j][0] = M_LinearToSRGB(best->rgb[j][0], srgbmag->value)*scale->value;
				res_cube[j][1] = M_LinearToSRGB(best->rgb[j][1], srgbmag->value)*scale->value;
				res_cube[j][2] = M_LinearToSRGB(best->rgb[j][2], srgbmag->value)*scale->value;
			}*/
		}
		else
		{
			VectorScale(res_diffuse, scale->value, res_diffuse);
			VectorScale(res_ambient, scale->value, res_ambient);

			/*for (j = 0; j < 6; j++)
				VectorScale(best->rgb[j], scale->value, res_cube[j]);*/
		}

	}
	else
	{
		VectorSet(res_dir, 0,0.707,0.707);
		VectorSet(res_diffuse, 64,64,64);
		VectorSet(res_ambient, 192,192,192);
	}

	/*
	Minimum ambient, so models and viewmodels are never pure black on a Source
	map whose leaf ambient cube is missing or computes ~0.

	FTESurf Patch 148 -- THIS IS THE PALE PROPS, and it was a hue bug.

	It used to floor EACH CHANNEL INDEPENDENTLY:

	    for (k = 0; k < 3; k++)
	        if (res_ambient[k] < m) res_ambient[k] = m;

	A per-channel floor is a desaturation operator.  A warm leaf ambient of
	(90,55,35) -- R/B 2.57 -- comes out (90,64,64), R/B 1.41.  A dimmer warm one,
	(60,38,24), comes out (64,64,64): PERFECTLY NEUTRAL, and brighter than it
	should be.  That is exactly what was reported and measured -- surf_666's
	stage-1 ramp (which is models/props/666/s1_ramp1b.mdl, a static prop, not the
	brush entity three builds of this looked for) rendered at 0.73x its own
	texture with R/B 1.01 while the warm world floor beside it read 0.29x and
	R/B 1.59.  Every prop in a dim-to-moderate leaf went grey, which is why it
	read as "the entities in general look pale".

	Scale instead of clamp.  Lifting the whole colour by m/luminance guarantees
	the same thing the floor was for -- nothing renders black -- and cannot
	change the hue, because it is a multiply.  A leaf that is genuinely zero has
	no hue to preserve and gets the neutral floor, which is the only case where
	the old behaviour was right.

	FTESurf Patch 158 -- AND THE LIFT HAS TO DESATURATE AS IT LIFTS.  Patch 148
	turned pale props into BLUE ones, and this is where.

	Reported as "bright blue brushwork on the left of surf_666's !s 2, and it is
	a warm map".  Measured: they are four models/props/s2_d_1.mdl static props,
	mirrored by four identical ones on the right that look correct, so it is not
	the material (same model, same skin, same angles) and not the world lightmap
	(the faces around both sets measure R/B 2.51).  It is the leaf ambient cube,
	and the cube is real:

	  left  props, leaf 16884, nearest sample: every face R/B 0.22 - 0.66,
	                                           magnitudes 0.0010 - 0.0059
	  right props, leaf 16919, nearest sample: every face R/B 1.62 - 1.78,
	                                           magnitudes 0.0101 - 0.0557

	VRAD really did write a blue cube there.  It is also ten times darker than
	the one next to it and sits at ONE OR TWO UNITS of an 8-bit mantissa, which
	is the quantisation floor: at that level the hue is noise, not information.
	Source draws it as near-black and you never see the colour.

	We drew it as electric blue, because the floor multiplies.  sRGB-encoding
	(0.0016, 0.0003, 0.0059) gives about (4.4, 1.0, 17.6); its luminance is 3.85,
	so `m/lum` is 4.16 and the result is (18, 4, 73).  The lift is not adding a
	tint -- it is AMPLIFYING one that was always there and was always below the
	threshold of visibility.  Patch 148's per-channel floor accidentally hid it,
	by desaturating everything, which is why this arrived as a regression the
	moment the hue was preserved honestly.

	So the lift keeps the hue only to the extent that the sample earned it.
	t = lum/m is the fraction of the floor the data actually reached; the colour
	is blended toward its own luminance-grey by (1-t).  At t=1 -- a sample that
	needs no lift -- this is exactly Patch 148 and the warm props stay warm.  As
	t goes to 0 it becomes the neutral floor, which is the zero-luminance branch
	below, so the two cases are now one continuous rule rather than a cliff.

	`hl2_lt_min 0` turns the floor off entirely and is the exactly-like-Source
	setting: near-black leaf ambient renders near-black.  That is only a sensible
	option now because Patch 152 made the cube itself arrive correct.
	*/
	//Patch 508: floor only the shader base, in both folds. Never scale the range.
	VBSP_FloorModelAmbient(res_diffuse, hl2_lt_min ? hl2_lt_min->value : 16.0f);
}
static void VBSP_LightPointValuesCube(struct model_s *model, const vec3_t point, vec3_t res_diffuse, vec3_t res_ambient, vec3_t res_dir, vec3_t res_cube[6])
{
	VBSP_LightPointCubeEx(model, point, res_diffuse, res_ambient, res_dir, res_cube, false);
}
static void VBSP_LightPointValues(struct model_s *model, const vec3_t point, vec3_t res_diffuse, vec3_t res_ambient, vec3_t res_dir)
{
	VBSP_LightPointCubeEx(model, point, res_diffuse, res_ambient, res_dir, NULL, false);
}
//FTESurf Patch 1717: model_t.LightPointFold -- a Source MDL entity draws through vertexlit/animated.glsl, whose
//half-lambert ramp (hl2_lt_fold) wants Patch 304's split as much as a static prop's does.  The engine skips Quake's
//255/200 for these (gl_alias.c R_CalcModelLighting), as HL2_CalcModelLighting's static props never had it.
static void VBSP_LightPointFold(struct model_s *model, const vec3_t point, vec3_t res_diffuse, vec3_t res_ambient, vec3_t res_dir)
{
	VBSP_LightPointCubeEx(model, point, res_diffuse, res_ambient, res_dir, NULL, true);
}

//FTESurf Patch 2293: model_t.LightPointLightmap -- the lightmap of the nearest lit face crossed going from start toward end
//(downward: its front to its back), found in the leaves the segment passes as well as on the node planes: a func_detail
//floor (most surf platforms) splits nothing, so it is only in its leaves' face lists. Style 0's first set (the flat one on
//a bumped face, in both layouts VBSP_RepackLighting leaves), bilinear, scaled as LightPoint3C_AccumLuxel scales E5BGR9
//(2^(exp-17): the surface build's texel bytes, getlight's 0..255). On a Strata sun-page map (VBSP_SunPageToIndirect)
//style 0 is the indirect light: the baked sun goes back on as lightmapped.glsl puts it, in linear light.
static qboolean VBSP_LightmapFace(model_t *mod, msurface_t *surf, const vec3_t p, vec3_t res)
{
	vbspinfo_t *prv = (vbspinfo_t*)mod->meshinfo;
	const vec4_t *lmv;
	const unsigned int *lm;
	float fs, ft, w[4];
	int k, ch, s0, t0, s1, t1, smax, tmax, at[4];

	lmv = prv->texinfo[surf->texinfo - mod->texinfo].lmvecs;
	fs = DotProduct(p, lmv[0]) + lmv[0][3] - surf->texturemins[0];
	ft = DotProduct(p, lmv[1]) + lmv[1][3] - surf->texturemins[1];
	if (fs < 0 || ft < 0 || fs > surf->extents[0] || ft > surf->extents[1])
		return false;
	smax = surf->extents[0] + 1;	//lmshift is 0 on every VBSP face
	tmax = surf->extents[1] + 1;
	s0 = (int)fs; t0 = (int)ft;
	s1 = min(s0 + 1, smax - 1); t1 = min(t0 + 1, tmax - 1);
	s0 = min(s0, smax - 1); t0 = min(t0, tmax - 1);
	fs -= (int)fs; ft -= (int)ft;
	at[0] = t0*smax + s0;	w[0] = (1-fs)*(1-ft);
	at[1] = t0*smax + s1;	w[1] = fs*(1-ft);
	at[2] = t1*smax + s0;	w[2] = (1-fs)*ft;
	at[3] = t1*smax + s1;	w[3] = fs*ft;
	lm = (const unsigned int*)surf->samples;
	VectorClear(res);
	for (k = 0; k < 4; k++)
	{
		unsigned int l = lm[at[k]];
		float v[3], sc = pow(2, (int)(l>>27) - 24);	//the luxel as the shaders read it, sRGB, 1 = full
		for (ch = 0; ch < 3; ch++)
			v[ch] = ((l >> (9*ch)) & 0x1ff) * sc;
		if (mod->sunvisdata && prv->sun_have)
		{
			float page = mod->sunvisdata[(surf->samples - mod->lightdata)/4 + at[k]] * (1.0f/255);
			for (ch = 0; ch < 3; ch++)
				v[ch] = M_LinearToSRGB(M_SRGBToLinear(v[ch], 1) + prv->sun_intensity[ch] * page, 1);
		}
		for (ch = 0; ch < 3; ch++)
			res[ch] += w[k] * v[ch] * 128;
	}
	return true;
}
//the nearest crossing of start..end (fraction *best, below 1 = found) over surfaces[0..num)
static void VBSP_LightmapFaces(model_t *mod, msurface_t **list, msurface_t *first, int num, const vec3_t start, const vec3_t end, float *best, vec3_t res)
{
	int i;
	for (i = 0; i < num; i++)
	{
		msurface_t *surf = list ? list[i] : first + i;
		float d0, d1, t;
		vec3_t p, got;
		if ((surf->flags & (SURF_DRAWTILED|SURF_NODRAW)) || !surf->samples || !surf->texinfo || !surf->plane)
			continue;
		d0 = DotProduct(start, surf->plane->normal) - surf->plane->dist;
		d1 = DotProduct(end, surf->plane->normal) - surf->plane->dist;
		if (surf->flags & SURF_PLANEBACK)
			d0 = -d0, d1 = -d1;
		if (d0 < 0 || d1 >= 0)
			continue;	//not from its front to its back
		t = d0 / (d0 - d1);
		if (t >= *best)
			continue;
		VectorInterpolate(start, t, end, p);
		if (VBSP_LightmapFace(mod, surf, p, got))
		{
			*best = t;
			VectorCopy(got, res);
		}
	}
}
static void VBSP_LightmapNode(model_t *mod, mnode_t *node, const vec3_t start, const vec3_t end, const vec3_t s0, const vec3_t s1, float *best, vec3_t res)
{
	float front, back, frac;
	int side;
	vec3_t mid;
	if (node->contents != -1)
	{
		mleaf_t *leaf = (mleaf_t*)node;
		VBSP_LightmapFaces(mod, leaf->firstmarksurface, NULL, leaf->nummarksurfaces, s0, s1, best, res);
		return;
	}
	front = DotProduct(start, node->plane->normal) - node->plane->dist;
	back = DotProduct(end, node->plane->normal) - node->plane->dist;
	side = front < 0;
	if ((back < 0) == side)
	{
		VBSP_LightmapNode(mod, node->children[side], start, end, s0, s1, best, res);
		return;
	}
	frac = front / (front - back);
	VectorInterpolate(start, frac, end, mid);
	VBSP_LightmapNode(mod, node->children[side], start, mid, s0, s1, best, res);
	VBSP_LightmapFaces(mod, NULL, mod->surfaces + node->firstsurface, node->numsurfaces, s0, s1, best, res);
	VBSP_LightmapNode(mod, node->children[!side], mid, end, s0, s1, best, res);
}
static qboolean VBSP_LightPointLightmap(struct model_s *model, const vec3_t start, const vec3_t end, vec3_t res)
{
	float best = 1.0001f;
	if (!model->lightdata || model->lightmaps.fmt != LM_E5BGR9 || !model->rootnode || !model->meshinfo)
		return false;
	VBSP_LightmapNode(model, model->rootnode, start, end, start, end, &best, res);
	return best <= 1;
}

/*FTESurf Patch 1919: one light as VertexLitGeneric's shader takes it (SDK 2013 common_vs_fxc.h), its parameters in
  vertexlit.glsl's e_srclight layout: type 0 point, 1 spot, 2 directional; spot = (exponent, stopdot2, 1/(stopdot-stopdot2))
  as LightDesc_t::RecalculateDerivedValues derives them.  An emit_surface light is the spot VRAD's own surface falloff
  is (cosine from its face, 1/d^2): stopdot 1, stopdot2 0, exponent 1, quadratic 1.  Exponent 0 is 1, as VRAD
  (lightmap.cpp: pow only when not 0 or 1) and LightDesc_t::ComputeLightAtPoints apply it.*/
struct vsrclight_s
{
	vec3_t	colour, origin, dir;	//dir: the way it shines
	int		type;
	float	exponent, stopdot2, oospan, attn[3];
	float	atten, w;				//at the sample point; w = atten * brightest channel, the rank
	vec3_t	todir;					//unit, toward the light from the sample point
};
static void VBSP_SrcLightFromWorld(const struct vworldlight_s *wl, struct vsrclight_s *l)
{
	float span;
	memset(l, 0, sizeof(*l));
	VectorCopy(wl->intensity, l->colour);
	VectorCopy(wl->origin, l->origin);
	VectorCopy(wl->normal, l->dir);
	if (wl->type == VWL_SURFACE)
	{
		l->type = 1;
		l->exponent = 1;
		l->stopdot2 = 0;
		l->oospan = 1;
		l->attn[2] = 1;
		return;
	}
	l->attn[0] = wl->constant_attn;
	l->attn[1] = wl->linear_attn;
	l->attn[2] = wl->quadratic_attn;
	if (wl->type != VWL_SPOTLIGHT)
		return;
	l->type = 1;
	l->exponent = (wl->exponent == 0) ? 1 : wl->exponent;
	l->stopdot2 = wl->stopdot2;
	span = wl->stopdot - wl->stopdot2;
	l->oospan = (span > 1e-10f) ? 1.0f/span : 1.0f;
}
//VertexAttenInternal (common_vs_fxc.h), the same arithmetic vertexlit.glsl's SrcAtten does; sets todir
static float VBSP_SrcLightAtten(struct vsrclight_s *l, const vec3_t point)
{
	vec3_t d;
	float d2, dist, den, att;
	if (l->type == 2)
	{
		VectorNegate(l->dir, l->todir);
		return 1;
	}
	VectorSubtract(l->origin, point, d);
	d2 = DotProduct(d, d);
	if (d2 < 1e-8f)
		return 0;
	dist = sqrt(d2);
	VectorScale(d, 1.0f/dist, l->todir);
	den = l->attn[0] + l->attn[1]*dist + l->attn[2]*d2;
	att = 1.0f / ((den > 1e-6f) ? den : 1e-6f);	//the floor VBSP_WorldLightRatio keeps
	if (l->type == 1)
	{
		float spot = (-DotProduct(l->dir, l->todir) - l->stopdot2) * l->oospan;
		spot = pow((spot > 0.0001f) ? spot : 0.0001f, l->exponent);
		att *= (spot < 1) ? spot : 1;
	}
	return att;
}
//keep the brightest SRCLIGHT_MAX in keep[] (by w, brightest first); a light that does not make it, or is pushed out,
//goes into the cube as Source folds the lights past its local ones (Patch 302's VBSP_AddLightToCube)
static void VBSP_SrcLightRank(struct vsrclight_s *keep, int *numkeep, struct vsrclight_s *l, vec3_t cube[6])
{
	struct vworldlight_s fold;
	int i;
	if (*numkeep == SRCLIGHT_MAX && l->w <= keep[SRCLIGHT_MAX-1].w)
		;	//fold l
	else
	{
		struct vsrclight_s out;
		qboolean evict = (*numkeep == SRCLIGHT_MAX);
		if (evict)
			out = keep[SRCLIGHT_MAX-1];
		else
			(*numkeep)++;
		for (i = *numkeep-1; i > 0 && keep[i-1].w < l->w; i--)
			keep[i] = keep[i-1];
		keep[i] = *l;
		if (!evict)
			return;
		*l = out;
	}
	memset(&fold, 0, sizeof(fold));
	VectorCopy(l->colour, fold.intensity);
	VBSP_AddLightToCube(cube, &fold, l->todir, l->atten);
}
/*FTESurf Patch 1919: model_t.LightPointSource -- Source's lighting state for a model at a point, as VertexLitGeneric
  lights it (SDK 2013 common_vs_fxc.h DoLighting, common_vertexlitgeneric_dx9.h PixelShaderDoLightingLinear): the leaf
  ambient cube, plus the SRCLIGHT_MAX brightest lights reaching the point, which vertexlit.glsl evaluates per vertex (per
  pixel through a bumpmap); the rest go into the cube.  The candidates are the fold's (VBSP_AddWorldLightCube: the
  cluster's PVS, VBSP_WorldLightRatio's radius and cone, a clear trace; the sun by VBSP_SunVisible), every one traced.
  Ranked by attenuation x brightest channel: Source's engine-side choice is not in the SDK, so the rank is ours.*/
static qboolean VBSP_LightPointSourceEx(struct model_s *model, const vec3_t point, qboolean nosun, float *out, qboolean report)
{
	vbspinfo_t *prv = (vbspinfo_t*)model->meshinfo;
	int leafnum = VBSP_PointLeafnum(model, point);
	struct mleaflight_s *leaflight;
	struct vsrclight_s keep[SRCLIGHT_MAX], l;
	int numkeep = 0, i, j;
	vec3_t cube[6], dir;

	if (!prv || !prv->leaflight || leafnum < 0 || leafnum >= model->numleafs)
		return false;
	leaflight = prv->leaflight + leafnum;
	if (!leaflight->count)
		return false;
	VBSP_LeafAmbientCube(model->leafs + leafnum, leaflight, point, cube);
	VBSP_StrataFillCube(prv, point, cube);	//FTESurf Patch 2162
	if (report)
	{
		const float *mm = model->leafs[leafnum].minmaxs;
		Con_Printf("[srclight] leaf %i cluster %i bounds %.0f %.0f %.0f .. %.0f %.0f %.0f ambient samples %i\n", leafnum,
			model->leafs[leafnum].cluster, mm[0], mm[1], mm[2], mm[3], mm[4], mm[5], (int)leaflight->count);
	}

	if (prv->numworldlights && hl2_lt_worldlight && hl2_lt_worldlight->ival && !prv->wl_suppress)
	{
		int cluster = model->leafs[leafnum].cluster;
		qbyte *visbits = NULL;
		if (cluster >= 0 && cluster < model->numclusters)
		{
			if (prv->wl_pvscluster != cluster)
			{
				VBSP_ClusterPVS(model, cluster, &prv->wl_pvs, PVM_REPLACE);
				prv->wl_pvscluster = cluster;
			}
			visbits = prv->wl_pvs.buffer;
		}
		struct vbsp_lightwall_search walls = {0};
		const int mode = !report && visbits && prv->numlightwalls && hl2_lt_occlusion && hl2_lt_occlusion->ival &&
			hl2_lt_lightwalls ? hl2_lt_lightwalls->ival : 0;
		int rays = 0;
		for (i = 0; visbits && i < (int)prv->numworldlights; i++)
		{
			const struct vworldlight_s *wl = &prv->worldlights[i];
			int c = wl->cluster;
			if (c >= model->numclusters || !(visbits[c>>3] & (1<<(c&7))))
				continue;
			if (VBSP_WorldLightRatio(wl, point, dir) <= 0)
				continue;
			// Don't scan the walls for sparse light sets. Surface emitters use
			// an offset endpoint; test only the original point/spot segment.
			if (mode && wl->type != VWL_SURFACE && ++rays == 8)
				VBSP_LightWallPick(prv->lightwalls, prv->numlightwalls, point, walls.nearby);
			if (rays >= 8 && wl->type != VWL_SURFACE &&
				VBSP_LightWallBlocked(&walls, point, wl->origin, prv->lightwalls, prv->numlightwalls, prv->lightindex, i))
			{
				qboolean visible;
				if (mode == 1)
					continue;
				visible = VBSP_WorldLightVisible(model, point, wl);
				if (visible)
					prv->lightwall_misses++;
				if (!(++prv->lightwall_checks % 10000) || (visible && prv->lightwall_misses <= 8))
					Con_Printf("hl2_lt_lightwalls: %u checked, %u differed\n", prv->lightwall_checks, prv->lightwall_misses);
				if (!visible)
					continue;
			}
			else if (!VBSP_WorldLightTrace(model, point, wl, rays >= 8 && wl->type != VWL_SURFACE ? prv->lightindex : NULL))
				continue;
			VBSP_SrcLightFromWorld(wl, &l);
			l.atten = VBSP_SrcLightAtten(&l, point);
			l.w = l.atten * max(l.colour[0], max(l.colour[1], l.colour[2]));
			if (report)
				Con_Printf("[srclight] candidate light %i type %i at %.0f %.0f %.0f atten %g rank %g\n", i, l.type,
					l.origin[0], l.origin[1], l.origin[2], l.atten, l.w);
			if (l.w > 0)
				VBSP_SrcLightRank(keep, &numkeep, &l, cube);
		}
	}
	if (!nosun && prv->sun_have && hl2_lt_sun && hl2_lt_sun->ival && hl2_lt_worldlight && hl2_lt_worldlight->ival &&
		!prv->wl_suppress && VBSP_SunVisible(model, point))
	{
		memset(&l, 0, sizeof(l));
		l.type = 2;
		VectorCopy(prv->sun_intensity, l.colour);
		VectorCopy(prv->sun_normal, l.dir);
		l.attn[0] = 1;
		l.atten = VBSP_SrcLightAtten(&l, point);
		l.w = max(l.colour[0], max(l.colour[1], l.colour[2]));
		if (l.w > 0)
			VBSP_SrcLightRank(keep, &numkeep, &l, cube);
	}

	memset(out, 0, sizeof(float)*4*SRCLIGHT_VEC4S);
	for (i = 0; i < 6; i++)
		for (j = 0; j < 3; j++)
			out[i*4+j] = cube[i][j];
	out[3] = 1 + numkeep;
	out[7] = nosun;	//[1][3]: the live cascade sun adds on (vertexlit.glsl srcsun)
	for (i = 0; i < numkeep; i++)
	{
		float *o = out + (6 + 4*i)*4;
		VectorCopy(keep[i].colour, o);		o[3] = keep[i].type;
		VectorCopy(keep[i].origin, o+4);	o[7] = keep[i].exponent;
		VectorCopy(keep[i].dir, o+8);		o[11] = keep[i].stopdot2;
		VectorCopy(keep[i].attn, o+12);		o[15] = keep[i].oospan;
		if (report)
			Con_Printf("[srclight] local %i type %i rgb %g %g %g at %.0f %.0f %.0f atten %g toward %.3f %.3f %.3f\n", i, keep[i].type,
				keep[i].colour[0], keep[i].colour[1], keep[i].colour[2], keep[i].origin[0], keep[i].origin[1], keep[i].origin[2],
				keep[i].atten, keep[i].todir[0], keep[i].todir[1], keep[i].todir[2]);
	}
	if (report)
		for (i = 0; i < 6; i++)
			Con_Printf("[srclight] cube %i %g %g %g\n", i, out[i*4], out[i*4+1], out[i*4+2]);
	return true;
}

// P2602: the fold can refine its estimates each second. The Source shader
// sample alongside it is exact: it traces only the map's immutable world
// tree, not props or movers. Share it across refreshes and entity slots.
#define VBSP_SRC_SAMPLES 128
#define VBSP_SRC_WIDE 2048
struct vbsp_srcsample
{
	vec3_t point;
	unsigned int flags;	// zero = empty
	float state[4*SRCLIGHT_VEC4S];
};

static qboolean VBSP_LightPointSource(struct model_s *model, const vec3_t point, qboolean nosun, float *out)
{
	vbspinfo_t *prv = model->meshinfo;
	struct vbsp_srcsample *slot;
	unsigned int h = 0, flags;
	int i, mode = hl2_lt_srcmemo ? hl2_lt_srcmemo->ival : 0;
	qboolean hit, ok;

	// Only ordinary world lighting. Strata's additional fill is adjustable;
	// keep wall comparison and disabled-occlusion modes on the original path.
	if ((mode != 1 && mode != 2) || !prv || !prv->srcsamples || model->submodelof ||
		!prv->wl_trace_model || prv->wl_suppress || !hl2_lt_worldlight || !hl2_lt_worldlight->ival ||
		!hl2_lt_occlusion || !hl2_lt_occlusion->ival || !hl2_lt_lightwalls || hl2_lt_lightwalls->ival != 1)
		return VBSP_LightPointSourceEx(model, point, nosun, out, false);

	flags = 1u | (nosun ? 2u : 0) | (hl2_lt_sun && hl2_lt_sun->ival ? 4u : 0) |
		(!hl2_lt_blend || hl2_lt_blend->ival ? 8u : 0);
	for (i = 0; i < 3; i++)
	{
		unsigned int bits;
		memcpy(&bits, point+i, sizeof(bits));
		h = (h ^ bits) * 16777619u;
	}
	h ^= h >> 16;
	slot = &prv->srcsamples[h & (prv->srcwide ? VBSP_SRC_WIDE-1 : VBSP_SRC_SAMPLES-1)];
	hit = slot->flags == flags && !memcmp(point, slot->point, sizeof(slot->point));
	// A map's worth of stationary props at activation, not just a view. Search
	// past holes (a verification miss can invalidate an entry). Replace home
	// if all probes are occupied. Neither a collision nor movement is a hit.
	if (prv->srcwide && !hit)
	{
		struct vbsp_srcsample *empty = slot->flags ? NULL : slot;
		for (i = 1; i < 8; i++)
		{
			struct vbsp_srcsample *p = &prv->srcsamples[(h+i) & (VBSP_SRC_WIDE-1)];
			if (p->flags == flags && !memcmp(point, p->point, sizeof(p->point)))
			{
				slot = p;
				hit = true;
				break;
			}
			if (!p->flags && !empty)
				empty = p;
		}
		if (!hit && empty)
			slot = empty;
	}
	if (hit && mode == 1)
	{
		memcpy(out, slot->state, sizeof(slot->state));
		return true;
	}
	ok = VBSP_LightPointSourceEx(model, point, nosun, out, false);
	if (mode == 2)
	{
		qboolean bad = hit && (!ok || memcmp(out, slot->state, sizeof(slot->state)));
		if (hit)
			prv->src_hits++;
		else
			prv->src_misses++;
		if (bad)
			prv->src_bad++;
		if (!((prv->src_hits + prv->src_misses) % 32) || (bad && prv->src_bad <= 8))
			Con_Printf("hl2_lt_srcmemo: %u checked, %u misses, %u differed\n", prv->src_hits, prv->src_misses, prv->src_bad);
	}
	if (ok)
	{
		memcpy(slot->point, point, sizeof(slot->point));
		memcpy(slot->state, out, sizeof(slot->state));
		slot->flags = flags;
	}
	else if (hit)
		slot->flags = 0;
	return ok;
}
#else
static void VBSP_LightPointValues	(struct model_s *model, const vec3_t point, vec3_t res_diffuse, vec3_t res_ambient, vec3_t res_dir)
{
	VectorSet(res_diffuse, 64,64,64);
	VectorSet(res_ambient, 192,192,192);
	VectorSet(res_dir, 0,0.707,0.707);
}
static void VBSP_LoadLeafLight (model_t *mod, qbyte *mod_base, vlump_t *hdridx, vlump_t *ldridx, vlump_t *hdrvals, vlump_t *ldrvals, int version, qboolean usehdr)
{
}
#endif

/*
FTESurf Patch 268 C: the ambient cube itself, for vertexlit.glsl's #BUMPCUBE.

The same cube VBSP_LightPointValues reads -- same leaf, same clamp, and since
Patch 780 the same VBSP_LeafAmbientCube.  Outside the #if above on purpose: with no leaf lighting loaded,
prv->leaflight is NULL and this answers zeros, which the shader turns into exactly 1.

The six faces go out LINEAR, as the lump decoded them.  The shader takes the ratio
of two evaluations of this one cube, which no scale could change, and applies the
display gamma to the ratio.  No hl2_lt_min floor either: a floor is about the level,
and the level still comes from VBSP_LightPointValues.
*/
static void VBSP_LightPointCube(struct model_s *model, const vec3_t point, vec3_t res_cube[6])
{
	vbspinfo_t *prv = (vbspinfo_t*)model->meshinfo;
	struct mleaflight_s *leaflight;
	mleaf_t *leaf;
	int leafnum;

	memset(res_cube, 0, sizeof(vec3_t)*6);
	if (!prv || !prv->leaflight || model->numleafs <= 0)
		return;
	leafnum = VBSP_PointLeafnum(model, point);
	if (leafnum < 0 || leafnum >= model->numleafs)
		leafnum = 0;
	leaf = model->leafs + leafnum;
	leaflight = prv->leaflight + leafnum;
	if (!leaflight->count)
		return;

	VBSP_LeafAmbientCube(leaf, leaflight, point, res_cube);	//FTESurf Patch 780: the same cube the flat path reads
	//FTESurf Patch 302: the same term VBSP_LightPointValues adds, so #AMBIENTCUBE
	//(which REPLACES light.rgb outright, vertexlit.glsl:113-116) and #BUMPCUBE's
	//ratio see the same light the flat path does.  Both are off by default; if
	//they were fed the bounce-only cube while the flat path got the corrected
	//one, turning either on would silently darken every prop back again.
	//
	//FTESurf Patch 308: and on a BAKED prop the term is added anyway when
	//hl2_cubelight is on, because this cube feeds only a ratio and a ratio carries
	//no level -- see the essay on VBSP_AddWorldLightCube.  Without this, every prop
	//on a map that ships .vhv bakes (surf_fantasy: 2345 of 2345) gets a bounce-only
	//cube, whose anisotropy is too small to see -- which is the whole reason
	//"the rocks have no bumpmap relief" survived Patch 268 C and Patch 302 both.
	VBSP_AddWorldLightCube(model, point, res_cube,
		(hl2_cubelight && hl2_cubelight->ival) ? true : false, false);
	VBSP_AddSunCube(model, point, res_cube, (hl2_cubelight && hl2_cubelight->ival) ? true : false);	//FTESurf Patch 1722
}







static void VBSP_ComputeChecksum(model_t *mod, void *data, size_t length)
{
	unsigned int checksum = LittleLong (filefuncs->BlockChecksum(data, length));
	mod->checksum = mod->checksum2 = checksum;
}
//FTESurf Patch 2778: on a core of its own beside the load (50 ms of a trick map's). Nothing below writes to the file's bytes.
typedef struct
{
	void *data, *async;
	size_t length;
	unsigned int checksum;
} vbsp_filesum_t;
static void QDECL VBSP_ChecksumJob(void *ctx)
{
	vbsp_filesum_t *sum = ctx;
	sum->checksum = LittleLong (filefuncs->BlockChecksum(sum->data, sum->length));
}

//nettest: LZMA lump decompression (Source lump-compression, used by Strata BSP v25 and repacked classic
//maps).  A compressed lump begins with a 17-byte Source header -- magic 'LZMA', u32 uncompressed size,
//u32 lzma size, 5 LZMA property bytes -- then a raw LZMA1 stream.  Without this, a compressed lump's byte
//count doesn't divide by its struct size and every Load* rejects it as "funny lump size".
//(the malloc/free ISzAlloc vbsp_lzma_alloc is defined earlier, before VBSP_LoadGameLump, so the
//game-lump sub-lump decompressor can share it with this top-level lump decompressor.)

/*
FTESurf Patch 298 -- what a lump's length will be AFTER decompression, computed BEFORE it.

A compressed lump's filelen is its COMPRESSED size and its fourcc carries the uncompressed size;
an uncompressed lump has fourcc 0 and a filelen that is already the real length.  Every "does this
lump have any contents" test in VBSP_LoadModel used to run after the decompressor, where filelen
is always the real length.  Patch 298 hoists those tests ABOVE the decompressor (it has to -- the
answers decide what is worth decompressing), so they have to keep giving the same answer.  Reading
the fourcc is what makes the hoist provably equivalent rather than merely usually right: a lump
whose LZMA stream expands to zero bytes would otherwise flip a choice simply by being compressed.
*/
static unsigned int VBSP_LumpRealLen(qbyte *mod_base, size_t filelen, vlump_t *l)
{
	qbyte *d;
	if (l->filelen <= 0 || (size_t)l->fileofs + l->filelen > filelen)
		return 0;
	if (l->filelen < 17)
		return l->filelen;	//too short to carry the 17-byte Source LZMA header
	d = mod_base + l->fileofs;
	if (d[0]=='L' && d[1]=='Z' && d[2]=='M' && d[3]=='A')
		return (unsigned)d[4] | ((unsigned)d[5]<<8) | ((unsigned)d[6]<<16) | ((unsigned)d[7]<<24);
	return l->filelen;
}

//Decompress every compressed TOP-LEVEL lump into one model-lifetime buffer and rewrite its fileofs/filelen,
//so every Load* (which reads mod_base+fileofs) transparently sees plain data.  The whole file is copied
//first, so uncompressed lumps AND the game lump's ABSOLUTE sub-offsets stay valid.  Returns the new base,
//the original base if nothing was compressed (classic maps pay nothing), or NULL on a decode failure.
//
/*
FTESurf Patch 298 -- skiplump: DO NOT DECOMPRESS WHAT NOTHING IS GOING TO READ.

Measured on a NanoPi R6C (rk3588, aarch64) running the dedicated server, gdb sampling a map load
fourteen times:  every single sample was inside

    VBSP_LoadMap -> VBSP_LoadModel -> VBSP_DecompressLumps -> LzmaDecode -> LzmaDec_DecodeReal_3

with the four worker threads parked in futex_wait.  Map load on this engine is single-threaded LZMA
and essentially nothing else.  Load time tracks LZMA OUTPUT BYTES at roughly 17 MB/s, which fits
four maps spanning two orders of magnitude:

    map               on-disk   decompressed   LZMA out   load
    surf_affliction    200 MB       478 MB      ~350 MB   19.7 s
    surf_reverie       187 MB       326 MB      ~189 MB   13.7 s
    kz_bhop_badg3s     495 MB       495 MB         none    2.4 s   <-- biggest file, fastest load
    surf_kitsune         4 MB        12 MB        ~9 MB    0.5 s

kz_bhop_badg3s is the control: the largest map in the library loads in a tenth of surf_affliction's
time because VBSP wrote none of its lumps compressed.  Static props were the original suspect and
are innocent -- `hl2_propcollision 0`, which loads no prop model at all, moved surf_affliction from
19450ms to 19507ms.

WHAT IS BEING DECOMPRESSED.  On surf_affliction, LIGHTING and LIGHTING_HDR are 35 MB each on disk
and 167 MB each expanded: 334 MB, 71% of the whole decompression bill, for a map whose collision
and entities are a few MB.  A dedicated server has no renderer and cannot use a lightmap at all,
and VBSP_LoadModel already knows that -- VBSP_LoadLighting sits behind `if (noerrors && haverenderer)`.
The guard was simply applied twelve lines too late to save the expensive part.

AND HALF OF IT IS WASTED ON THE CLIENT TOO.  VBSP_LoadLighting is an if/else-if: it reads exactly
ONE of the LDR/HDR pair.  The other 167 MB was decompressed and never looked at on every machine
that has ever loaded the map.  Same for the leaf ambient pair.

WHAT MAY BE SKIPPED IS DECIDED BY THE CALLER, not here, and the rule it must obey is that a lump is
only listed when the branch that would read it provably cannot be taken in THIS configuration --
never merely "is probably unused".  VBSP_LoadLeafLight is the reason that distinction is written
down: it falls back from HDR to LDR and then back to HDR again, so "the map is HDR" is NOT on its
own sufficient to retire the LDR half.  See the skip table in VBSP_LoadModel.

Only COMPRESSED lumps are ever retired.  An uncompressed one costs no decode time and no extra
memory (it is already in the file buffer that was copied wholesale), so skipping it would buy
nothing and would change behaviour on classic maps for no reason.

A RETIRED LUMP'S DIRECTORY ENTRY IS LEFT EXACTLY AS THE FILE HAS IT -- not zeroed.  The first
draft of this patch zeroed filelen, on the reasoning that a lump left pointing at an LZMA header
would be read as struct data.  That is wrong here and the counter-example is load-bearing:
VBSP_LoadFaces:3671 chooses between the LDR and HDR FACE lumps by probing

    l2->filelen && !(hl2_favour_ldr->ival && lumps[VLUMP_LIGHTING_LDR].filelen)

-- it reads LIGHTING_LDR's LENGTH as an existence flag, and it is NOT behind `haverenderer`,
because faces are needed for surfaces and collision on a dedicated server too.  Zeroing
LIGHTING_LDR would therefore have silently moved the SERVER onto the HDR face set while every
client stayed on the LDR one: different geometry on the two sides of prediction, from a patch
whose entire purpose is to not change what gets loaded.  Note also that this predicate is NOT the
same question as usehdr below -- its first term is FACES_HDR, not LIGHTING_HDR -- so the hoisted
value cannot simply be substituted into it either.

Leaving the entry alone makes every existence probe in the file see precisely what it saw before
the patch, which is the property that has to hold.  What makes it safe to leave a retired lump
pointing at undecompressed bytes is the caller's invariant: a lump is only ever listed when no
branch that reads its CONTENTS can be taken in this configuration.  The readers, all verified:
LIGHTING_{LDR,HDR} -> VBSP_LoadLighting (behind haverenderer, and an if/else-if that takes one);
LEAFLIGHT{I,V}_{HDR,LDR} -> VBSP_LoadLeafLight (behind haverenderer, three-way choice);
CUBEMAPS -> VBSP_LoadCubemaps (behind haverenderer); DISP_LMALPHA and DISP_LMCOORDS -> nothing in
this plugin reads them at all.  Anything added to the skip table later owes the same census.

FTESurf Patch 302 paying that: WORLDLIGHTS_{LDR,HDR} -> VBSP_LoadWorldLights, behind haverenderer,
sole reader, and no one reads their LENGTH either.  Retired on the !haverenderer arm ONLY.  They are
deliberately NOT retired when drawing, even though the loader picks one: it picks by content and
FALLS BACK LDR->HDR the way VBSP_LoadLeafLight does, which is the exact three-way this rule was
written around, so "the map is HDR" does not make the LDR half dead.
*/
typedef struct
{
	size_t lump, insize, outsize;
	const qbyte *in;	//Source's 17-byte header, then the stream
	qbyte *out;
	int res;
	qboolean failed;
	void *async;		//FTESurf Patch 2737: asyncfuncs' handle while it decodes on its own
	quint64_t key;		//FTESurf Patch 2952: of the packed bytes, when a copy may be kept
	double limit;		//bytes all copies may take; <0: no copies
	qboolean kept, save;	//read from a copy; make one
} vbsp_lzmajob_t;
static int QDECL VBSP_LzmaJobOrder(const void *a, const void *b)
{
	const vbsp_lzmajob_t *x = a, *y = b;
	return (x->insize < y->insize) - (x->insize > y->insize);
}
static void QDECL VBSP_LzmaJob(void *ctx, int worker, int idx)
{
	vbsp_lzmajob_t *job = (vbsp_lzmajob_t*)ctx + idx;
	SizeT destLen = job->outsize, srcLen = job->insize;
	ELzmaStatus status;
	job->res = LzmaDecode(job->out, &destLen, job->in + 17, &srcLen, job->in + 12, 5, LZMA_FINISH_END, &status, &vbsp_lzma_alloc);
	job->failed = job->res != SZ_OK || destLen != job->outsize;
}
/*FTESurf Patch 2952: a big lighting lump is kept on disk as it is unpacked (lightcache/ beside the game). It is one LZMA
  stream, so a second and more of one core, and of the load, for the largest maps; reading it back is a tenth of that. Only
  ever lighting: nothing of how a map plays comes from these files, and a damaged or foreign one is unpacked again.*/
#define LIGHTCACHE_DIR "lightcache/"
#define LIGHTCACHE_MIN (12*1024*1024)	//smaller ones unpack in a tenth of a second
typedef struct
{
	char magic[8];
	quint64_t key, sum, insize, outsize;
} vbsp_lightcache_t;
static quint64_t VBSP_LightSum(const qbyte *d, size_t n)	//four lanes of XXH64's round: 10 GB/s, so no more than the read
{
#define LROT(v,r) (((v)<<(r))|((v)>>(64-(r))))
	const quint64_t p1 = 0x9E3779B185EBCA87ull, p2 = 0xC2B2AE3D27D4EB4Full, p3 = 0x165667B19E3779F9ull;
	quint64_t l[4] = {p1+p2, p2, 0, 0-p1}, w[4], h;
	size_t i, k;
	for (i = 0; i + 32 <= n; i += 32)
	{
		memcpy(w, d+i, 32);
		for (k = 0; k < 4; k++)
			l[k] = LROT(l[k] + w[k]*p2, 31)*p1;
	}
	h = LROT(l[0], 1) + LROT(l[1], 7) + LROT(l[2], 12) + LROT(l[3], 18) + n;
	for (k = 0; k < 4; k++)
		h = (h ^ LROT(l[k]*p2, 31)*p1)*p1 + p3;
	for (; i < n; i++)
		h = LROT(h ^ d[i]*p3, 11)*p1;
	h = (h ^ (h>>33))*p2;
	h = (h ^ (h>>29))*p3;
	return h ^ (h>>32);
#undef LROT
}
static void VBSP_LightCacheName(const vbsp_lzmajob_t *job, char *name, size_t size, const char *ext)
{
	Q_snprintfz(name, size, LIGHTCACHE_DIR"%08x%08x.%s", (unsigned int)(job->key>>32), (unsigned int)job->key, ext);
}
static qboolean VBSP_LightCacheRead(vbsp_lzmajob_t *job)
{
	char name[MAX_QPATH];
	vbsp_lightcache_t h;
	vfsfile_t *f;
	qboolean ok;
	VBSP_LightCacheName(job, name, sizeof(name), "lux");
	f = filefuncs->OpenVFS(name, "rb", FS_ROOT);
	if (!f)
		return false;
	ok = VFS_GETLEN(f) == sizeof(h) + job->outsize && VFS_READ(f, &h, sizeof(h)) == sizeof(h) &&
		!memcmp(h.magic, "WOSLUX1", 8) && h.key == job->key && h.insize == job->insize && h.outsize == job->outsize &&
		VFS_READ(f, job->out, job->outsize) == (int)job->outsize && VBSP_LightSum(job->out, job->outsize) == h.sum;
	VFS_CLOSE(f);
	return ok;
}
typedef struct
{
	double total, room;
	time_t oldest;
	char name[MAX_QPATH];
} vbsp_lightcachelist_t;
static int QDECL VBSP_LightCacheFile(const char *fname, qofs_t fsize, time_t mtime, void *ctx, struct searchpathfuncs_s *package)
{
	vbsp_lightcachelist_t *l = ctx;
	l->total += fsize;
	if (strlen(fname) < sizeof(l->name) && (!*l->name || mtime < l->oldest))
	{
		l->oldest = mtime;
		Q_strncpyz(l->name, fname, sizeof(l->name));
	}
	return true;
}
//deletes the oldest until this many bytes are left. Only names this file makes
static void VBSP_LightCacheTrim(double room)
{
	vbsp_lightcachelist_t l;
	int i;
	for (i = 0; i < 1024; i++)
	{
		memset(&l, 0, sizeof(l));
		filefuncs->EnumerateFiles(FS_ROOT, LIGHTCACHE_DIR"*.lu?", VBSP_LightCacheFile, &l);
		if (l.total <= max(0, room) || !*l.name || !filefuncs->Remove(l.name, FS_ROOT))
			break;
	}
}
static void QDECL VBSP_LightCacheWrite(void *ctx)
{
	vbsp_lzmajob_t *job = ctx;
	char tmp[MAX_QPATH], name[MAX_QPATH];
	vbsp_lightcache_t h;
	vfsfile_t *f;
	qboolean ok;
	VBSP_LightCacheTrim(job->limit - (sizeof(h) + job->outsize));
	if (sizeof(h) + job->outsize > job->limit)
		return;
	memset(&h, 0, sizeof(h));
	memcpy(h.magic, "WOSLUX1", 8);
	h.key = job->key;
	h.insize = job->insize;
	h.outsize = job->outsize;
	h.sum = VBSP_LightSum(job->out, job->outsize);
	VBSP_LightCacheName(job, tmp, sizeof(tmp), "lut");
	VBSP_LightCacheName(job, name, sizeof(name), "lux");
	f = filefuncs->OpenVFS(tmp, "wb", FS_ROOT);
	if (!f)
		return;
	ok = VFS_WRITE(f, &h, sizeof(h)) == sizeof(h) && VFS_WRITE(f, job->out, job->outsize) == (int)job->outsize;
	ok = VFS_CLOSE(f) && ok;
	if (ok)
		filefuncs->Remove(name, FS_ROOT);	//Windows renames onto nothing only
	if (!ok || !filefuncs->Rename(tmp, name, FS_ROOT))
		filefuncs->Remove(tmp, FS_ROOT);
}
static void QDECL VBSP_LzmaLate(void *ctx)
{
	vbsp_lzmajob_t *job = ctx;
	if (job->limit >= 0)
	{
		job->key = VBSP_LightSum(job->in, 17 + job->insize);
		if (job->limit > 0 && VBSP_LightCacheRead(job))
		{
			job->kept = true;
			job->res = SZ_OK;
			job->failed = false;
			return;
		}
	}
	VBSP_LzmaJob(ctx, 0, 0);
	job->save = !job->failed && job->limit >= 0;
}
static qboolean VBSP_FinishLump(model_t *mod, vbsp_lzmajob_t *late)
{
	if (!late->async)
		return true;
	asyncfuncs->Finish(late->async);
	late->async = NULL;
	if (late->failed)
		Con_Printf(CON_ERROR "VBSP: lump %i LZMA decode failed (%i) in %s\n", (int)late->lump, late->res, mod->name);
	return !late->failed;
}
/*FTESurf Patch 2737: with `late`, a big lighting lump is left decoding when this returns, for VBSP_FinishLump. It is one
  stream, so one core's work (surf_affliction: 1.9 s for 175 MB), and the map's materials and textures, which come next in
  VBSP_LoadModel and keep the other cores busy, do not read it.
  FTESurf Patch 2778: the brush entities' hulls likewise. Only VBSP_VPhysSolids reads them, last of all, and they are the longest
  lump a server unpacks (200 of a trick map's 500 ms).*/
static qbyte *VBSP_DecompressLumps(model_t *mod, qbyte *mod_base, size_t filelen, dvbspheader_t *header, const qboolean *skiplump, size_t *outsize, vbsp_lzmajob_t *late)
{
	size_t i, extra = 0, tail, saved = 0;
	int anycompressed = 0, numskipped = 0, numjobs, j, first;
	qbyte *newbase;
	vbsp_lzmajob_t jobs[HL2_MAXLUMPS];

	for (i = 0; i < HL2_MAXLUMPS; i++)
	{
		vlump_t *l = &header->lumps[i];
		qbyte *d;
		unsigned int actual;
		if (l->filelen < 17 || (size_t)l->fileofs + l->filelen > filelen)
			continue;
		d = mod_base + l->fileofs;
		if (d[0]=='L' && d[1]=='Z' && d[2]=='M' && d[3]=='A')
		{
			actual = (unsigned)d[4] | ((unsigned)d[5]<<8) | ((unsigned)d[6]<<16) | ((unsigned)d[7]<<24);
			if (skiplump && skiplump[i])
			{	//Patch 298: retired -- costs no decode and no tail space.  The directory entry is
				//deliberately left untouched; see the essay above for why zeroing it is wrong.
				saved += actual;
				numskipped++;
				continue;
			}
			extra += actual;
			anycompressed = 1;
		}
	}
	if (numskipped)
		Con_DPrintf("%s: %i compressed lump%s retired unread, %.1f MB not decompressed\n",
					mod->name, numskipped, numskipped==1?"":"s", saved/(1024*1024.0));
	*outsize = filelen;	//FTESurf Patch 1713: the buffer every lump offset must fit in
	if (!anycompressed)
		return mod_base;	//uncompressed classic map: leave it exactly as-is

	newbase = plugfuncs->GMalloc(&mod->memgroup, filelen + extra);
	memcpy(newbase, mod_base, filelen);
	tail = filelen;
	numjobs = 0;
	for (i = 0; i < HL2_MAXLUMPS; i++)
	{
		vlump_t *l = &header->lumps[i];
		qbyte *d;
		unsigned int actual, lzmasize;
		if (l->filelen < 17 || (size_t)l->fileofs + l->filelen > filelen)
			continue;
		if (skiplump && skiplump[i])
			continue;	//Patch 298: retired above.  Its entry still describes the compressed bytes,
						//which is what every existence probe in this file expects to see.
		d = mod_base + l->fileofs;	//read the (compressed) source from the ORIGINAL file (never overwritten)
		if (!(d[0]=='L' && d[1]=='Z' && d[2]=='M' && d[3]=='A'))
			continue;
		actual   = (unsigned)d[4] | ((unsigned)d[5]<<8) | ((unsigned)d[6]<<16) | ((unsigned)d[7]<<24);
		lzmasize = (unsigned)d[8] | ((unsigned)d[9]<<8) | ((unsigned)d[10]<<16) | ((unsigned)d[11]<<24);
		if ((size_t)17 + lzmasize > l->filelen)
		{
			Con_Printf(CON_ERROR "VBSP: lump %i LZMA stream overruns lump in %s\n", (int)i, mod->name);
			return NULL;
		}
		jobs[numjobs].lump = i;
		jobs[numjobs].in = d;
		jobs[numjobs].insize = lzmasize;
		jobs[numjobs].out = newbase + tail;
		jobs[numjobs].outsize = actual;
		numjobs++;
		l->fileofs = tail;	//point this lump at its decompressed copy in the tail
		l->filelen = actual;
		tail += actual;
	}
	//FTESurf Patch 2719: each lump is a stream of its own, so they decode side by side, the longest first
	qsort(jobs, numjobs, sizeof(*jobs), VBSP_LzmaJobOrder);
	j = 0;
	if (late && asyncfuncs && numjobs && (jobs[0].lump == VLUMP_PHYSCOLLIDE ? jobs[0].insize > 128*1024 :	//FTESurf Patch 2778
		(jobs[0].insize > 512*1024 && (jobs[0].lump == VLUMP_LIGHTING_LDR || jobs[0].lump == VLUMP_LIGHTING_HDR))))
	{
		*late = jobs[0];
		late->limit = -1;
		late->kept = late->save = false;
		if (jobs[0].lump != VLUMP_PHYSCOLLIDE && jobs[0].outsize >= LIGHTCACHE_MIN && jobs[0].outsize < 0x7fffff00 && hl2_lightcache)	//FTESurf Patch 2952
			late->limit = bound(0, hl2_lightcache->value, 1024*1024)*1024*1024;
		late->async = asyncfuncs->Start(VBSP_LzmaLate, late);
		if (late->async)
			j = 1;
	}
	first = j;
	if (parallelfuncs)
		parallelfuncs->For(VBSP_LzmaJob, jobs+first, numjobs-first);
	else for (; j < numjobs; j++)
		VBSP_LzmaJob(jobs, 0, j);
	for (j = first; j < numjobs; j++)
	{
		if (!jobs[j].failed)
			continue;
		Con_Printf(CON_ERROR "VBSP: lump %i LZMA decode failed (%i) in %s\n", (int)jobs[j].lump, jobs[j].res, mod->name);
		if (first)
			VBSP_FinishLump(mod, late);
		return NULL;
	}
	*outsize = filelen + extra;
	return newbase;
}

#ifdef HAVE_CLIENT
/*
=================
VBSP_LoadCubemaps							FTESurf Build 13

env_cubemap, which we did not implement AT ALL, and which is why some of
surf_666's brushes render bright saturated blue on a map with no blue in it.

$envmap env_cubemap is the standard Source idiom -- it means "reflect the baked
cubemap from the nearest env_cubemap entity".  20 of surf_666's 149 packed VMTs
say exactly that, on its tile floors and its glass.  mat_vmt.c saw the name,
picked a vmt/lightmapped#ENVFROM* permutation so the shader samples
s_reflectcube, and then deliberately emitted no `reflectcube` line for it
(there was no per-surface cubemap to name).  So the backend fell through:

    curtexnums->reflectcube   unset, because we never wrote one
    curbatch->envmap          never set, because nothing filled surf->envmap
    tex_reflectcube           = R_GetDefaultEnvmap() = THE SKYBOX

Every env_cubemap surface in the game was reflecting the sky.  Measured on
surf_666, whose sky is sky45, straight out of the six VTF headers' own
reflectivity field:

    sky45up  0.0000 0.1528 0.1286      sky45rt  0.0000 0.0514 0.0406
    sky45dn  0.0000 0.0001 0.0001      sky45ft  0.0000 0.0497 0.0398
    sky45lf  0.0000 0.0514 0.0407      sky45bk  0.0000 0.0631 0.0475

RED IS EXACTLY ZERO ON ALL SIX FACES.  A pure cyan sky, mirrored onto the tile
and glass of a map whose world lightmap measures R/B 1.88.  That is the report.

The engine already has the whole mechanism and it was simply never fed:
menvmap_t/mod->envmaps, msurface_t::envmap, the batch key in gl_model.c:3617
and the bind in gl_backend.c:1408.  It is driven by BSPX ENVMAP+SURFENVMAP for
Q1BSP (q1bsp.c:3230).  LUMP_CUBEMAPS is the same data -- origin plus face size
-- so this fills the same fields from it, and nearest-by-centroid is what
Source does too.

WHEN A MAP HAS NO CUBEMAPS AT ALL, and surf_666 has none (LUMP_CUBEMAPS is 0
bytes, zero env_cubemap entities -- the mapper never ran buildcubemaps), Source
falls back to the map's own materials/maps/<map>/cubemapdefault.vtf, a neutral
grey.  It does NOT fall back to the sky.  So a synthetic default entry is
created for that case, which is what keeps the skybox out of the reflection
even on a map that never built any.
=================
*/
//Patch 1559: Momentum builds ship LDR cubemaps that are black (every DXT colour endpoint 0x0000 or
//0x0001 on surf_beyond2) beside good .hdr.vtf copies -- 38 of 151 sampled maps; beyond2's floor lost
//its reflection.  Judges DXT1/DXT5 only, over the whole high-res image block, any endpoint more than
//one 565 step above black is "not black"; any other format is "not black".
qboolean VBSP_CubeIsBlack (const char *name)	//FTESurf Patch 1771: mat_vmt.c reads it too
{
	qbyte *f;
	size_t len = 0, ofs, p, bs;
	unsigned int hs, ver, fmt, i, nres;
	qboolean black = false;

	f = filefuncs->LoadFile(name, &len);
	if (!f)
		return false;
	if (len < 80 || memcmp(f, "VTF\0", 4))
		goto done;
	ver = f[8] | (f[9]<<8);
	hs = f[12] | (f[13]<<8) | (f[14]<<16) | ((unsigned int)f[15]<<24);
	fmt = f[52] | (f[53]<<8) | (f[54]<<16) | ((unsigned int)f[55]<<24);
	if (fmt == 13)	//DXT1: colour endpoints are bytes 0-3 of an 8-byte block
		bs = 8;
	else if (fmt == 15)	//DXT5: bytes 8-11 of a 16-byte block
		bs = 16;
	else
		goto done;
	ofs = 0;
	if (ver >= 3)
	{	//7.3+: the resource directory names the high-res block (tag 0x30)
		nres = f[68] | (f[69]<<8) | (f[70]<<16) | ((unsigned int)f[71]<<24);
		for (i = 0; i < nres && 80 + i*8 + 8 <= len; i++)
			if (f[80+i*8] == 0x30 && !f[80+i*8+1] && !f[80+i*8+2])
				ofs = f[84+i*8] | (f[85+i*8]<<8) | (f[86+i*8]<<16) | ((size_t)f[87+i*8]<<24);
	}
	else
	{	//older: the DXT1 thumbnail follows the header
		unsigned int lw = f[61], lh = f[62];
		ofs = hs + (((lw+3)/4) * ((lh+3)/4) * 8);
	}
	if (!ofs || ofs >= len)
		goto done;
	black = true;
	for (p = ofs; p + bs <= len && black; p += bs)
	{
		qbyte *c = f + p + (bs == 16 ? 8 : 0);
		for (i = 0; i < 2; i++)
		{
			unsigned int e = c[i*2] | (c[i*2+1]<<8);
			if ((e >> 11) > 1 || ((e >> 5) & 63) > 2 || (e & 31) > 1)
				black = false;
		}
	}
done:
	plugfuncs->Free(f);
	return black;
}

//Patch 1559: only a float cube (RGBA16161616F, Patch 887 encodes it) replaces a black LDR one; an
//integer or packed HDR cube would load as 0..1 data from a wider range.
qboolean VBSP_CubeIsFloat (const char *name)
{	//FTESurf Patch 1771: the header only (a float cube is megabytes; the format sits at byte 52)
	qbyte f[56];
	vfsfile_t *vf = filefuncs->OpenVFS(name, "rb", FS_GAME);
	qboolean yes = false;
	if (!vf)
		return false;
	if (VFS_READ(vf, f, sizeof(f)) == sizeof(f))
		yes = !memcmp(f, "VTF\0", 4) && (f[52] | (f[53]<<8) | (f[54]<<16) | ((unsigned int)f[55]<<24)) == 24;
	VFS_CLOSE(vf);
	return yes;
}

static void VBSP_LoadCubemaps (model_t *mod, qbyte *mod_base, vlump_t *l)
{
	vbspinfo_t	*prv = (vbspinfo_t*)mod->meshinfo;
	menvmap_t	*out;
	size_t		count, i, n;
	unsigned	best;
	char		base[MAX_QPATH], imagename[MAX_QPATH], *s;
	struct { int origin[3]; int size; } *in = (void*)(mod_base + l->fileofs);

	mod->envmaps = NULL;
	mod->numenvmaps = 0;
	cube_stat_count = cube_stat_missing = cube_stat_default = cube_stat_hdr = 0;

	if (hl2_cubemaps_unbuilt)
		cvarfuncs->ForceSetString(hl2_cubemaps_unbuilt->name, "0");
	if (hl2_cubemaps && !hl2_cubemaps->ival)
		return;

	count = (l->filelen % sizeof(*in)) ? 0 : l->filelen / sizeof(*in);
	if (!count && hl2_cubemaps_unbuilt)	//FTESurf Patch 2320: this map never built its cubemaps (see VMT_EnvmapBuildDependent)
		cvarfuncs->ForceSetString(hl2_cubemaps_unbuilt->name, "1");

	//"maps/surf_666.bsp" -> "surf_666".  COM_FileBase is engine-only; plugins
	//are separately linked shared objects and see only the function tables.
	s = strrchr(mod->name, '/');
	Q_strlcpy(base, s ? s+1 : mod->name, sizeof(base));
	s = strrchr(base, '.');
	if (s)
		*s = 0;

	if (!count)
	{	//no cubemaps built.  Source shows cubemapdefault here; anything is
		//better than the sky, which is what we were showing.
		out = plugfuncs->GMalloc(&mod->memgroup, sizeof(*out));
		VectorClear(out->origin);
		out->cubesize = 32;
		Q_snprintfz(imagename, sizeof(imagename), "materials/maps/%s/cubemapdefault.vtf", base);
		if (!filefuncs->LocateFile(imagename, FSLF_IFFOUND, NULL))
			cube_stat_missing++;
		out->image = modfuncs->GetTexture(imagename, NULL, IF_TEXTYPE_CUBE|IF_LINEAR|IF_NOREPLACE, NULL, NULL, 0, 0, PTI_INVALID);
		mod->envmaps = out;
		mod->numenvmaps = 1;
		cube_stat_default = 1;
	}
	else
	{
		out = plugfuncs->GMalloc(&mod->memgroup, sizeof(*out)*count);
		for (i = 0; i < count; i++)
		{
			unsigned int flags = IF_TEXTYPE_CUBE|IF_LINEAR|IF_NOREPLACE;
			out[i].origin[0] = LittleLong(in[i].origin[0]);
			out[i].origin[1] = LittleLong(in[i].origin[1]);
			out[i].origin[2] = LittleLong(in[i].origin[2]);
			out[i].cubesize  = LittleLong(in[i].size);

			//VBSP names the baked face by the entity's INTEGER origin.  A
			//cubesize of 0 means "use the map default", which vtex writes at
			//the same path, so the name is the same either way.
			Q_snprintfz(imagename, sizeof(imagename), "materials/maps/%s/c%i_%i_%i.vtf", base,
						(int)out[i].origin[0], (int)out[i].origin[1], (int)out[i].origin[2]);
			if (VBSP_CubeIsBlack(imagename))
			{
				char hdrname[MAX_QPATH];
				Q_snprintfz(hdrname, sizeof(hdrname), "materials/maps/%s/c%i_%i_%i.hdr.vtf", base,
							(int)out[i].origin[0], (int)out[i].origin[1], (int)out[i].origin[2]);
				if (VBSP_CubeIsFloat(hdrname))
				{
					Q_strlcpy(imagename, hdrname, sizeof(imagename));
					if (vmt_ldrprobes)
						flags |= IF_LDRCUBEFALLBACK;
					cube_stat_hdr++;
				}
			}
			else if (!filefuncs->LocateFile(imagename, FSLF_IFFOUND, NULL))
				cube_stat_missing++;
			out[i].image = modfuncs->GetTexture(imagename, NULL, flags, NULL, NULL, 0, 0, PTI_INVALID);
		}
		mod->envmaps = out;
		mod->numenvmaps = count;
		cube_stat_count = count;
	}

	/*
	Nearest cubemap per surface, by face centroid -- Source's rule.

	The centroid is walked out of surfedges/edges/vertexes here rather than
	read from surf->mesh, because at load time the mesh is ALLOCATED but not
	yet FILLED: VBSP_BuildSurfMesh runs later, from the batch builder's
	buildfunc, and gl_model.c reads surf->envmap to KEY those batches.  Reading
	xyz_array here would give every surface the centroid of the origin, which
	is the same class of mistake as build 12's lighting origin.
	*/
	for (i = 0; i < mod->numsurfaces; i++)
	{
		msurface_t *surf = mod->surfaces + i;
		dispinfo_t *d = prv->surfdisp ? prv->surfdisp[i] : NULL;
		vec3_t mins, maxs, mid;
		float bestdist = FLT_MAX, dist;
		int e;

		if (d)
		{	//a displacement already carries its own axis-aligned bounds, built
			//when its verts were.  Cheaper and exactly as good as re-walking them.
			VectorCopy(d->aamin, mins);
			VectorCopy(d->aamax, maxs);
		}
		else if (surf->numedges > 0)
		{
			qboolean first = true;
			for (e = 0; e < surf->numedges; e++)
			{
				int lindex = mod->surfedges[surf->firstedge + e];
				int edgevert = lindex <= 0;
				unsigned vertidx;
				if (edgevert)
					lindex = -lindex;
				if (lindex < 0 || lindex >= mod->numedges)
					continue;
				vertidx = mod->edges[lindex].v[edgevert];
				if (first)
				{
					VectorCopy(mod->vertexes[vertidx].position, mins);
					VectorCopy(mod->vertexes[vertidx].position, maxs);
					first = false;
				}
				else
					AddPointToBounds(mod->vertexes[vertidx].position, mins, maxs);
			}
			if (first)
				continue;
		}
		else
			continue;

		VectorAvg(mins, maxs, mid);

		best = 0;
		for (n = 0; n < mod->numenvmaps; n++)
		{
			vec3_t diff;
			VectorSubtract(mod->envmaps[n].origin, mid, diff);
			dist = DotProduct(diff, diff);
			if (bestdist > dist)
			{
				bestdist = dist;
				best = n;
			}
		}
		surf->envmap = mod->envmaps[best].image;
	}

	//Patch 1559: the file, not TEXLOADED -- images load on worker threads, and the HDR cubes were
	//still in flight here (15 of 15 "missing" on surf_beyond2 while the floor reflected them).
}
#endif

static qboolean VBSP_LoadModel(model_t *mod, qbyte *mod_base, size_t filelen, char *loadname)
{
	dvbspheader_t *srcheader = (void*)mod_base;
	dvbspheader_t header;
	vbspinfo_t *prv = mod->meshinfo;
	size_t i;
	qboolean noerrors = true;
	size_t basesize = filelen;	//FTESurf Patch 1713: VBSP_DecompressLumps' buffer
#ifdef HAVE_CLIENT
	qboolean haverenderer = qrenderer != QR_NONE;
#else
	const qboolean haverenderer = false;	//Patch 298: a SERVERONLY build has no renderer by construction
#endif
	qboolean usehdr;						//Patch 298: hoisted above VBSP_DecompressLumps, see below
	qboolean lumpskip[HL2_MAXLUMPS];
	vbsp_luxeltable_t *luxtable = NULL;
	vbsp_lzmajob_t latelump;	//FTESurf Patch 2737
	void *keeplight = NULL;		//FTESurf Patch 2952

	latelump.async = NULL;
	latelump.kept = latelump.save = false;
	latelump.lump = 0;
	VBSP_TranslateContentBits_Setup(prv);

	mod->lightmaps.width = LMBLOCK_SIZE_MAX;
	mod->lightmaps.height = LMBLOCK_SIZE_MAX;

	mod->fromgame = fg_new;
	mod->engineflags |= MDLF_NEEDOVERBRIGHT | MDLF_SOURCEBSP;
	Mat_VMT_SetMap(mod->name);	//FTESurf Patch 1560: before any prop skin's shader loads
	header.version = LittleLong(srcheader->version);
	for (i=0 ; i<HL2_MAXLUMPS ; i++)
	{
		header.lumps[i].filelen = LittleLong (srcheader->lumps[i].filelen);
		header.lumps[i].fileofs = LittleLong (srcheader->lumps[i].fileofs);
		header.lumps[i].version = LittleLong (srcheader->lumps[i].version);	//nettest: per-lump version drives 32-bit struct choice (v25)
		header.lumps[i].fourcc  = LittleLong (srcheader->lumps[i].fourcc);	//(LZMA uncompressed-size hint)
		//fixme: truncate lumps if they go off the end
	}

	/*
	FTESurf Patch 298 -- the retirement list, built before anything is decompressed.

	The rule for putting a lump on this list is not "it looks unused".  It is: NO BRANCH THAT READS
	THIS LUMP'S CONTENTS CAN BE TAKEN IN THIS CONFIGURATION.  VBSP_LoadLeafLight is why that has to
	be stated so carefully -- it chooses HDR, then falls back to LDR, then falls back to HDR again,
	so "the map is being drawn in HDR" is NOT on its own enough to retire the LDR half: a map whose
	HDR ambient lumps are VRAD's all-zero stubs (see Patch 152) reaches the LDR branch anyway.

	The lengths come from VBSP_LumpRealLen rather than from filelen directly, because filelen is
	still the COMPRESSED size at this point; that is what makes hoisting these tests above the
	decompressor equivalent to leaving them below it.
	*/
	{
		unsigned int lit_ldr = VBSP_LumpRealLen(mod_base, filelen, &header.lumps[VLUMP_LIGHTING_LDR]);
		unsigned int lit_hdr = VBSP_LumpRealLen(mod_base, filelen, &header.lumps[VLUMP_LIGHTING_HDR]);
		unsigned int ami_hdr = VBSP_LumpRealLen(mod_base, filelen, &header.lumps[VLUMP_LEAFLIGHTI_HDR]);
		unsigned int amv_hdr = VBSP_LumpRealLen(mod_base, filelen, &header.lumps[VLUMP_LEAFLIGHTV_HDR]);
		unsigned int ami_ldr = VBSP_LumpRealLen(mod_base, filelen, &header.lumps[VLUMP_LEAFLIGHTI_LDR]);
		unsigned int amv_ldr = VBSP_LumpRealLen(mod_base, filelen, &header.lumps[VLUMP_LEAFLIGHTV_LDR]);
		qboolean ambhdr;

		//VBSP_LoadLighting's own choice, verbatim, and the one the leaf ambient cube must agree with.
		if (lit_hdr)
			mod->engineflags |= MDLF_SOURCEHASHDR;	// Patch 2403: bloom checks the map, not the user's lighting preference
		usehdr = lit_hdr && !(hl2_favour_ldr->ival && lit_ldr);
		vmt_hdrmap = usehdr;	//FTESurf Patch 2308: the materials' hdr?/ldr? keys and _hdr_dx9 blocks follow it
		vmt_ldrlight = !usehdr && lit_ldr && hl2_ldrlight && hl2_ldrlight->ival;
		vmt_ldrprobes = !usehdr && lit_ldr && VBSP_LumpRealLen(mod_base, filelen, &header.lumps[VLUMP_CUBEMAPS]);
		if (usehdr)
			mod->engineflags |= MDLF_SOURCEHDR;	//FTESurf Patch 1764: Source runs its auto-exposure on this lighting
		//VBSP_LoadLeafLight's FIRST branch, verbatim.  Only when this is true is the LDR half dead.
		ambhdr = usehdr && ami_hdr && amv_hdr;

		memset(lumpskip, 0, sizeof(lumpskip));
		if (hl2_lumpretire && !hl2_lumpretire->ival)
			;	//Patch 298 falsifier: retire nothing, i.e. exactly the pre-patch behaviour.
				//`usehdr` above is still the value the load below uses either way.
		else if (!haverenderer)
		{	//A dedicated server draws nothing.  VBSP_LoadLighting, VBSP_LoadLeafLight and
			//VBSP_LoadCubemaps are all behind `haverenderer` below, and the two displacement
			//lightmap lumps have no reader anywhere in this plugin.  On surf_affliction this is
			//334 MB of lightmap that was being expanded and held for a process that has no GL
			//context to upload it to -- 71% of the map's entire decompression cost.
			lumpskip[VLUMP_LIGHTING_LDR]	= true;
			lumpskip[VLUMP_LIGHTING_HDR]	= true;
			lumpskip[VLUMP_LEAFLIGHTI_HDR]	= true;
			lumpskip[VLUMP_LEAFLIGHTI_LDR]	= true;
			lumpskip[VLUMP_LEAFLIGHTV_HDR]	= true;
			lumpskip[VLUMP_LEAFLIGHTV_LDR]	= true;
			lumpskip[VLUMP_CUBEMAPS]		= true;
			lumpskip[VLUMP_DISP_LMALPHA]	= true;
			lumpskip[VLUMP_DISP_LMCOORDS]	= true;
			//FTESurf Patch 302, and it owes this table the same census the rule
			//demands: VLUMP_WORLDLIGHTS_{LDR,HDR} have exactly one reader,
			//VBSP_LoadWorldLights, and it is inside the `if (noerrors &&
			//haverenderer)` block below.  Nothing else in this plugin touches
			//either lump -- not by contents and not by length, which is the
			//distinction VBSP_LoadFaces:3671 makes load-bearing for LIGHTING_LDR.
			//So on a dedicated server no branch that reads them can be taken.
			//53 KB decompressed on surf_tensor2 for data a server cannot draw.
			lumpskip[VLUMP_WORLDLIGHTS_LDR]	= true;
			lumpskip[VLUMP_WORLDLIGHTS_HDR]	= true;
		}
		else
		{	//Drawing: retire the half of each pair whose branch cannot be reached.  This is the
			//half of the win that lands on the PLAYER's machine -- a map ships both lightmaps and
			//the renderer has only ever used one of them.
			lumpskip[usehdr ? VLUMP_LIGHTING_LDR : VLUMP_LIGHTING_HDR] = true;
			if (ambhdr)
				lumpskip[VLUMP_LEAFLIGHTI_LDR] = lumpskip[VLUMP_LEAFLIGHTV_LDR] = true;
			else if (ami_ldr && amv_ldr)	//the LDR branch is the one that will be taken
				lumpskip[VLUMP_LEAFLIGHTI_HDR] = lumpskip[VLUMP_LEAFLIGHTV_HDR] = true;
		}
	}

	//nettest: transparently decompress any LZMA-compressed lumps (repoints mod_base + rewrites the lump
	//table, so every Load* below sees plain data).  Must run before LoadMapArchive / the Load* calls.
	mod_base = VBSP_DecompressLumps(mod, mod_base, filelen, &header, lumpskip, &basesize, &latelump);
	if (!mod_base)
		return false;

	if (header.lumps[VLUMP_ZIPFILE].filelen)
		modfuncs->LoadMapArchive(mod, mod_base+header.lumps[VLUMP_ZIPFILE].fileofs, header.lumps[VLUMP_ZIPFILE].filelen);

	// load into heap
	noerrors = noerrors && VBSP_LoadVertexes		(mod, mod_base, &header.lumps[VLUMP_VERTEXES]);
	noerrors = noerrors && VBSP_LoadEdges			(mod, mod_base, &header.lumps[VLUMP_EDGES]);
	noerrors = noerrors && VBSP_LoadSurfedges		(mod, mod_base, &header.lumps[VLUMP_SURFEDGES]);
#ifdef HAVE_CLIENT
	if (noerrors && haverenderer)
		VBSP_LoadLighting						(mod, mod_base, &header.lumps[VLUMP_LIGHTING_LDR], &header.lumps[VLUMP_LIGHTING_HDR]);
#endif
	noerrors = noerrors && VBSP_LoadSurfaces		(mod, mod_base, &header.lumps[VLUMP_TEXINFO]);
	noerrors = noerrors && VBSP_LoadPlanes			(mod, mod_base, &header.lumps[VLUMP_PLANES]);
	noerrors = noerrors && VBSP_LoadTexInfo			(mod, mod_base, header.lumps, loadname);
	if (noerrors)	//takes the whole lump table: it also reads VLUMP_OVERLAYS, and it must run after
		VBSP_LoadEntities							(mod, mod_base, header.lumps);	//VBSP_LoadTexInfo so nTexInfo resolves to a material name
	if (latelump.lump != VLUMP_PHYSCOLLIDE && !VBSP_FinishLump(mod, &latelump))	//FTESurf Patch 2737: always, also after an error: it writes into mod_base
		noerrors = false;
	else if (latelump.save)	//FTESurf Patch 2952: beside the rest of the map; nothing below writes to it
		keeplight = asyncfuncs->Start(VBSP_LightCacheWrite, &latelump);
	if (latelump.kept)
		Con_DPrintf("%s: %.0f MB of lighting read from "LIGHTCACHE_DIR"\n", mod->name, latelump.outsize/(1024*1024.0));
#ifdef HAVE_CLIENT
	if (noerrors && haverenderer)
		luxtable = VBSP_ConvertLighting			(mod);
#endif
	noerrors = noerrors && VBSP_LoadFaces			(mod, mod_base, header.lumps, header.version, luxtable);
#ifdef HAVE_CLIENT
	if (noerrors && haverenderer && header.version != 17)	//Patch 1023; v17 faces are another layout
		VBSP_LoadVertNormals					(mod, mod_base, header.lumps);
	if (noerrors && haverenderer)	//FTESurf Patch 268 D1: needs texinfo, faces and the lighting lump; before displacements only because nothing later moves samples or extents
		VBSP_ProbeLightmapStride				(mod);
	if (noerrors && haverenderer)	//FTESurf Patch 1264: after the stride tags it reads, before anything allocates lightmaps
		VBSP_BuildRNM							(mod, luxtable);
	if (noerrors && haverenderer)	//FTESurf Patch 1781: likewise
		VBSP_BuildSunPage						(mod);
#endif
	noerrors = noerrors && VBSP_LoadDisplacements	(mod, mod_base, header.lumps);
	noerrors = noerrors && VBSP_LoadMarksurfaces	(mod, mod_base, &header.lumps[VLUMP_LEAFFACES]);
	noerrors = noerrors && VBSP_LoadVisibility		(mod, mod_base, &header.lumps[VLUMP_VISIBILITY]);
	noerrors = noerrors && VBSP_LoadBrushSides		(mod, mod_base, &header.lumps[VLUMP_BRUSHSIDES]);
	noerrors = noerrors && VBSP_LoadBrushes			(mod, mod_base, &header.lumps[VLUMP_BRUSHES]);
	noerrors = noerrors && VBSP_LoadLeafBrushes		(mod, mod_base, &header.lumps[VLUMP_LEAFBRUSHES]);
	noerrors = noerrors && VBSP_LoadLeafs			(mod, mod_base, &header.lumps[VLUMP_LEAFS], header.version);
	if (noerrors && haverenderer)
		VBSP_LoadLeafWater							(mod, mod_base, &header.lumps[VLUMP_LEAFWATERDATA]);	//FTESurf Patch 1013
	noerrors = noerrors && VBSP_LoadNodes			(mod, mod_base, &header.lumps[VLUMP_NODES]);
	noerrors = noerrors && VBSP_LoadSubmodels		(mod, mod_base, &header.lumps[VLUMP_MODELS]);
	if (!VBSP_FinishLump(mod, &latelump))	//FTESurf Patch 2778
		noerrors = false;
	prv->vpsolid = NULL;	//FTESurf Patch 1713: copied out (the decompressed lumps die with this function), into
	prv->vplen = NULL;		//the model's group so a later failed load frees them too
	if (noerrors && vbsp_tail1713)
	{
		size_t *len = NULL;
		const qbyte **sol = VBSP_VPhysSolids(mod_base, basesize, header.lumps, prv->numcmodels, &len);
		if (sol && len && (prv->vpsolid = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->vpsolid)*prv->numcmodels)) &&
			(prv->vplen = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv->vplen)*prv->numcmodels)))
			for (i = 0; i < (size_t)prv->numcmodels; i++)
			{
				prv->vplen[i] = len[i];
				if ((prv->vpsolid[i] = sol[i] ? plugfuncs->GMalloc(&mod->memgroup, len[i]) : NULL))
					memcpy(prv->vpsolid[i], sol[i], len[i]);
			}
		plugfuncs->Free((void*)sol);
		plugfuncs->Free(len);
	}
	noerrors = noerrors && VBSP_LoadAreas			(mod, mod_base, &header.lumps[VLUMP_AREAS]);
	noerrors = noerrors && VBSP_LoadAreaPortals		(mod, mod_base, &header.lumps[VLUMP_AREAPORTALS], &header.lumps[VLUMP_AREAPORTALVERTS]);
#ifdef HAVE_CLIENT
	if (noerrors && haverenderer)
	{
		/*
		The SAME question VBSP_LoadFaces asks, asked once and handed to both:
		is this map being drawn in HDR.  An HDR ambient cube belongs with HDR
		lightmaps and an LDR one with LDR lightmaps -- and a map compiled LDR
		still ships a full-size, all-zero HDR ambient lump, which is what used
		to win here.  See VBSP_LoadLeafLight.
		*/
		//Patch 298: `usehdr` is now computed once, above VBSP_DecompressLumps, because the
		//retirement list needs the answer before it can know which lumps are worth expanding.
		//It is the same expression, off VBSP_LumpRealLen instead of raw filelen.

		VBSP_LoadLeafLight						(mod, mod_base, &header.lumps[VLUMP_LEAFLIGHTI_HDR], &header.lumps[VLUMP_LEAFLIGHTI_LDR],
																	&header.lumps[VLUMP_LEAFLIGHTV_HDR], &header.lumps[VLUMP_LEAFLIGHTV_LDR], header.version, usehdr);

		//FTESurf Patch 302: after VBSP_LoadLeafLight because it answers the same
		//HDR-or-LDR question and augments the very cube that loads, and before
		//VBSP_LoadGameLump below, which is what parses the static props.  Called
		//bare, like its two neighbours: a missing or malformed optional lighting
		//lump must leave props on bounce-only light, never fail the map load.
		VBSP_LoadWorldLights						(mod, mod_base, &header.lumps[VLUMP_WORLDLIGHTS_HDR], &header.lumps[VLUMP_WORLDLIGHTS_LDR], usehdr, header.version);
		//FTESurf Patch 2162: the engine's light_rt import leaves out the lights baked here (gl_rlight.c)
		cvarfuncs->ForceSetString("hl2_lt_strata_baked", va("%u", prv->strbake ? (unsigned int)prv->numstrfill : 0u));
		{	//FTESurf Patch 1781: the sun the sun page is in units of (lightmapped.glsl); 0 = the shaders keep the bake
			char sunlm[96] = "0 0 0", sundir[96] = "0 0 -1";
#ifdef HAVE_CLIENT
			VBSP_SunPageToIndirect(mod, luxtable);
			VBSP_StrataFillLightmap(mod, luxtable);	//FTESurf Patch 2162
#endif
			if (mod->sunvisdata && prv->sun_have)
			{
				Q_snprintfz(sunlm, sizeof(sunlm), "%g %g %g", prv->sun_intensity[0], prv->sun_intensity[1], prv->sun_intensity[2]);
				Q_snprintfz(sundir, sizeof(sundir), "%g %g %g", prv->sun_normal[0], prv->sun_normal[1], prv->sun_normal[2]);
			}
			cvarfuncs->ForceSetString("r_shadows_sunlm", sunlm);
			cvarfuncs->ForceSetString("r_shadows_sundir", sundir);	//the direction the light travels, as VRAD baked it
		}

		//after LoadFaces (needs surfaces + surfedges) and LoadDisplacements
		//(needs surfdisp), before the batch builder reads surf->envmap.
		VBSP_LoadCubemaps							(mod, mod_base, &header.lumps[VLUMP_CUBEMAPS]);
		VBSP_LoadOccluders							(mod, mod_base, basesize, header.lumps);	//FTESurf Patch 2819
	}
	free(luxtable);
#endif
	noerrors = noerrors && VBSP_LoadGameLump		(mod, mod_base, &header.lumps[VLUMP_GAMELUMP]);

	if (keeplight)
		asyncfuncs->Finish(keeplight);	//FTESurf Patch 2952: it reads mod_base
	if (!noerrors)
		return false;
#ifdef HAVE_SERVER
	mod->funcs.FatPVS				= VBSP_FatPVS;
	mod->funcs.EdictInFatPVS		= VBSP_EdictInFatPVS;
	mod->funcs.FindTouchedLeafs		= VBSP_FindTouchedLeafs;
#endif
#ifdef HAVE_CLIENT
	mod->funcs.LightPointValues		= VBSP_LightPointValues;
	if (vbsp_tail1717)
		mod->LightPointFold			= VBSP_LightPointFold;	//FTESurf Patch 1717
	if (vbsp_tail1919)
	{
		mod->LightPointSource		= VBSP_LightPointSource;	//FTESurf Patch 1919
		if (prv->numworldlights && !prv->numstrfill && qrenderer != QR_NONE)
		{
			float warm = cvarfuncs->GetFloat("r_srclight_warm");
			prv->srcwide = (warm == 1 || warm == 2) && prv->numworldlights >= 128;
			prv->srcsamples = plugfuncs->GMalloc(&mod->memgroup, (prv->srcwide ? VBSP_SRC_WIDE : VBSP_SRC_SAMPLES)*sizeof(*prv->srcsamples));
		}
	}
	if (vbsp_tail2293)
		mod->LightPointLightmap		= VBSP_LightPointLightmap;	//FTESurf Patch 2293
//	mod->funcs.StainNode			= VBSP_StainNode;
//	mod->funcs.MarkLights			= VBSP_MarkLights;
	mod->funcs.GenerateShadowMesh	= VBSP_GenerateShadowMesh;
#endif
	mod->funcs.ClusterPVS			= VBSP_ClusterPVS;
	mod->funcs.ClusterPHS			= VBSP_ClusterPHS;
	mod->funcs.ClusterForPoint		= VBSP_PointCluster;

	mod->funcs.SetAreaPortalState	= VBSP_SetAreaPortalState;
	mod->funcs.AreasConnected		= VBSP_AreasConnected;
	mod->funcs.LoadAreaPortalBlob	= VBSP_LoadAreaPortalBlob;
	mod->funcs.SaveAreaPortalBlob	= VBSP_SaveAreaPortalBlob;

	mod->funcs.PrepareFrame			= VBSP_PrepareFrame;
	mod->funcs.InfoForPoint			= VBSP_InfoForPoint;

	//displacements suck
	{
		unsigned int own = 0;
		for (i = 0; i < prv->numdisplacements; i++)
		{
			dispinfo_t *d = &prv->displacements[i];
			vec3_t mins, maxs;
			int j;
			//FTESurf Patch 2642: a unit wider than the mesh, as entities link. A flat displacement's box has no thickness and
			//lies ON a node plane, where BOX_ON_PLANE_SIDE answers one side only: into the solid under it, so never drawn.
			for (j = 0; j < 3; j++)
			{
				mins[j] = d->aamin[j] - 1;
				maxs[j] = d->aamax[j] + 1;
			}
			VBSP_FindTouchedLeafs(mod, &d->pvs, mins, maxs);
			if (d->pvs.num_leafs == -1)
				VBSP_DispOwnLists(mod, d, mins, maxs), own++;
		}
		if (own)
			Con_DPrintf("%s: %u of %u displacements reach past pvscache's 32 clusters and carry their own lists (P1626)\n",
				mod->name, own, (unsigned int)prv->numdisplacements);
	}
//	if (noerrors)
//		CM_CreatePatchesForLeafs (mod, prv);

	return true;
}

/*
==================
CM_LoadMap

Loads in the map and all submodels
==================
*/
static qboolean VBSP_LoadMap (model_t *mod, void *filein, size_t filelen)
{
	unsigned		*buf;
	int				i;
	dvbspheader_t	header;
	model_t			*wmod = mod;
	char			loadname[32];

#ifdef HAVE_CLIENT
	qbyte *facedata = NULL;
	unsigned int facesize = 0;
#endif
	vbspinfo_t	*prv;
	vbsp_filesum_t	sum;	//FTESurf Patch 2778

	filefuncs->FileBase (mod->name, loadname, sizeof(loadname));

	// free old stuff, just in case.
	mod->meshinfo = prv = plugfuncs->GMalloc(&mod->memgroup, sizeof(*prv));

	mod->type = mod_brush;

	//
	// load the file
	//
	buf = (unsigned	*)filein;
	if (!buf)
	{
		Con_Printf (CON_ERROR "Couldn't load %s\n", mod->name);
		return false;
	}

	header = *(dvbspheader_t *)(buf);
	header.magic = LittleLong(header.magic);
	header.version = LittleLong(header.version);
	prv->bspversion = header.version;	//FTESurf Patch 1780
	cvarfuncs->SetFloat("hl2_bspversion", header.version);	//and for the game: r_shadows_vhvsun only on a v25 map

	ClearBounds(mod->mins, mod->maxs);

	switch(header.version)
	{
	case 17:	//vampire
	case 18:	//beta
	case 19:	//hl2,cs:s,hl2dm
	case 20:	//portal, l4d, hl2ep2
	case 21:	//cs:go, portal 2, l4d2
	//case 22:	//dota 2
	//case 23:	//dota 2
	case 25:	//nettest: Strata Source (Momentum/P2CE/etc). Widened 32-bit lumps + LZMA lump compression -- gated per lump.version below.
	//case 27:	//'contagion'
	//case 29:	//'titanfall'
		sum.data = filein;
		sum.length = filelen;
		sum.async = asyncfuncs ? asyncfuncs->Start(VBSP_ChecksumJob, &sum) : NULL;
		if (!VBSP_LoadModel(mod, filein, filelen, loadname))
		{
			if (sum.async)
				asyncfuncs->Finish(sum.async);
			return false;
		}
		break;
	default:
		Con_Printf (CON_ERROR "VBSP with unknown version (%s: %i should be 18, 19, 20, 21, or 25)\n"
			, mod->name, header.version);
		return false;
	}

	/*
	FTESurf Build 8.  AREAPORTALS NOW START OPEN, WHICH IS WHAT SOURCE DOES.

	This used to start every portal CLOSED unless map_autoopenportals was set,
	on the Quake 2 model where the gamecode opens each one as its door moves.
	Applied to a Source map that is simply wrong, and it is not a small wrong:

	  * A leaf whose area bit is clear is not drawn at all
	    (VBSP_RecursiveWorldNode), and the prop and displacement loops apply the
	    same test.
	  * Source initialises its portal state OPEN and closes portals on demand --
	    a func_areaportal follows the door it is tied to, and an untied one just
	    stays open forever.
	  * And a Source map does not need a func_areaportal per area.  surf_666 has
	    FOURTEEN areas, ONE (dummy) areaportal entry and NO func_areaportal
	    entities at all, so there was never anything that could have opened
	    them.  Measured with the area print in VBSP_PrepareFrame: standing at
	    the spawn reported `area 10 of 14: 1 area(s) visible <- SEALED IN`.
	    Thirteen fourteenths of the map could not be drawn from where you stand.

	map_autoopenportals is left alone -- it is the engine's shared cvar and only
	ever forces open, which is now the default anyway.  hl2_areaportals 0 is the
	switch that goes the other way, so the old behaviour is one cvar away and
	the A/B stays possible.

	NOT DONE, deliberately, and it is a performance opportunity rather than a
	bug: honouring a func_areaportal's StartOpen 0 would let a sealed section
	stay culled.  We freeze doors shut (see SV_SpawnDoor), so a portal closed at
	spawn would stay closed forever -- and hiding a route the player can walk
	down is a far worse failure than drawing a room they cannot see into.
	*/
	if (hl2_areaportals->ival)
		memset (prv->portalopen, 1, sizeof(prv->portalopen));	//Source's initial state
	else
		memset (prv->portalopen, 0, sizeof(prv->portalopen));	//Quake 2's, for the A/B
	FloodAreaConnections (prv);
	prv->lastreportedarea = -1;	//FTESurf: -1 so area 0 still counts as a change
	prv->areastatframes = 0;
	prv->nextareareport = 0;
	vbsp_leaf_invis = vbsp_leaf_areakill = 0;
	vbsp_mark_runs = vbsp_mark_leaves = 0;	//FTESurf Patch 273
	prv->markstatframes = 0;
	vbsp_pvs_calls = vbsp_pvs_hn = vbsp_pvs_visits = vbsp_pvs_overflow = 0;
	vbsp_badclusterqueries = 0;	//FTESurf Patch 277(b): the once-per-map cluster-query warning re-arms with the map

	//FTESurf Build 8: the prop models load after this point (lazily, on worker
	//threads, driven from VBSP_BuildBIHMain), so this is where their collision
	//census starts.  Mod_ClearAll has already dropped the last map's models.
	Mod_PHY_ResetStats();
	Mat_VMT_ResetStats();

	mod->nummodelsurfaces = mod->numsurfaces;
	memset(&mod->batches, 0, sizeof(mod->batches));
	mod->vbos = NULL;

	mod->numsubmodels = VBSP_NumInlineModels(mod);

	//in case anyone wants to know the typical player size...
	VectorSet(mod->hulls[1].clip_mins, -16,-16,-36);
	VectorSet(mod->hulls[1].clip_maxs, 16,16,36);
	mod->hulls[0].firstclipnode = prv->cmodels[0].headnode-mod->nodes;
	mod->rootnode = prv->cmodels[0].headnode;
	mod->nummodelsurfaces = prv->cmodels[0].numsurfaces;

#ifdef HAVE_CLIENT
	if (qrenderer != QR_NONE)
	{
		builddata_t *bd = plugfuncs->Malloc(sizeof(*bd) + facesize*mod->nummodelsurfaces);
		bd->buildfunc = VBSP_BuildSurfMesh;
		bd->paintlightmaps = true;
		memcpy(bd+1, facedata + mod->firstmodelsurface*facesize, facesize*mod->nummodelsurfaces);
		threadfuncs->AddWork(WG_MAIN, VBSP_GenerateMaterials, mod, bd, 0, 0);
	}
#endif

	//FTESurf Patch 1713: which submodels Source sweeps boxes against through their vcollide, and that solid
	vbsp_stat_vphysmodels = vbsp_stat_vphysrefused = vbsp_stat_vphyspieces = 0;

	for (i=1 ; i< mod->numsubmodels ; i++)
	{
		cmodel_t	*bm;

		char	name[MAX_QPATH];

		Q_snprintfz (name, sizeof(name), "*%i:%s", i, wmod->publicname);
		mod = modfuncs->BeginSubmodelLoad(name);
		//FTESurf Patch 1717: only as much of model_t as the exe has (its tails, com_mesh.h); a whole-struct copy
		//on an older exe ran past this slot into the next model's name
		memcpy(mod, wmod, vbsp_tail2293 ? sizeof(*mod) : vbsp_tail2150 ? offsetof(model_t, LightPointLightmap) :
			vbsp_tail1919 ? offsetof(model_t, scaledprops) :
			vbsp_tail1748 ? offsetof(model_t, LightPointSource) :
			vbsp_tail1717 ? offsetof(model_t, farfixbrushes) :
			vbsp_tail1713 ? offsetof(model_t, LightPointFold) :
			hl2_bodyparts ? offsetof(model_t, vphysalt) : offsetof(model_t, geombase));
		mod->archive = NULL;
		mod->entities_raw = NULL;
		if (vbsp_tail2150)
		{	//FTESurf Patch 2150: the world's, not this submodel's (they are filled in later, but not by this copy)
			mod->scaledtree = NULL;
			mod->scaledprops = 0;
			mod->scaledknown = false;
		}
		mod->submodelof = wmod;
		Q_strncpyz(mod->publicname, name, sizeof(mod->publicname));
		Q_snprintfz (mod->name, sizeof(mod->name), "*%i:%s", i, wmod->name);
		memset(&mod->memgroup, 0, sizeof(mod->memgroup));

		bm = VBSP_InlineModel (wmod, name);

		mod->hulls[0].firstclipnode = -1;	//no nodes,
		if (bm->headleaf)
		{
			mod->leafs = bm->headleaf;
			mod->nodes = NULL;
			mod->hulls[0].firstclipnode = -1;	//make it refer directly to the first leaf, for things that still use numbers.
			mod->rootnode = (mnode_t*)bm->headleaf;
		}
		else
		{
			mod->leafs = wmod->leafs;
			mod->nodes = wmod->nodes;
			mod->hulls[0].firstclipnode = bm->headnode - mod->nodes;	//determine the correct node index
			mod->rootnode = bm->headnode;
		}
		mod->nummodelsurfaces = bm->numsurfaces;
		mod->firstmodelsurface = bm->firstsurface;

		VBSP_BuildBIHSubmodel(mod, i);
		if (vbsp_tail1713)
		{	//FTESurf Patch 1713: only an exe whose model_t has the field
			mod->vphysalt = NULL;	//*mod = *wmod copied the world's
			if (prv->vpsolid && i < prv->numcmodels && prv->vpsolid[i])
				VBSP_VPhysAlt(mod, prv->vpsolid[i], prv->vplen[i]);
		}

		memset(&mod->batches, 0, sizeof(mod->batches));
		mod->vbos = NULL;

		VectorCopy (bm->maxs, mod->maxs);
		VectorCopy (bm->mins, mod->mins);
#ifdef HAVE_CLIENT
		mod->radius = RadiusFromBounds (mod->mins, mod->maxs);

		if (qrenderer != QR_NONE)
		{
			builddata_t *bd = plugfuncs->Malloc(sizeof(*bd) + facesize*mod->nummodelsurfaces);
			bd->buildfunc = VBSP_BuildSurfMesh;
			bd->paintlightmaps = true;
			memcpy(bd+1, facedata + mod->firstmodelsurface*facesize, facesize*mod->nummodelsurfaces);
			threadfuncs->AddWork(WG_MAIN, VBSP_GenerateMaterials, mod, bd, i, 0);
		}
#endif
		modfuncs->EndSubmodelLoad(mod, MLS_LOADED);
	}
	//FTESurf Patch 1713: the copies stay in wmod's group until the model goes (no GFree here: the main thread
	//may already be allocating into that group for VBSP_GenerateMaterials, and ZG_* takes no lock)
	prv->vpsolid = NULL;
	prv->vplen = NULL;
	if (vbsp_stat_vphysmodels || vbsp_stat_vphysrefused)
		Con_DPrintf("%s: %u brush entities collide through their vcollide (%u pieces), %u refused\n",
			wmod->name, vbsp_stat_vphysmodels, vbsp_stat_vphyspieces, vbsp_stat_vphysrefused);

	//urgh, we need to wait for models to load in order to get their sizes. that requires being on the main thread and the caller will think we're loaded on completion so we can't safely pingpong it back before generating the bih tree
	threadfuncs->AddWork(WG_MAIN, VBSP_BuildBIHMain, wmod, NULL, 0, 0);

	//main thread should have a load of work to do now. worker thread should now be free to compute the hash before its finally marked as loaded and the temp file memory goes away.
	/*
	  ftesurf Patch 321: WMOD, NOT MOD.  `mod` is the loop variable -- the submodel
	  loop above reassigns it on every iteration (:11216) -- so on any map with brush
	  entities this wrote the map's hash onto the LAST submodel, "*1398:surf_x", and
	  the world model kept the zero Mod_FindName's memset left it.

	  Nothing read a submodel's checksum, and everything that matters reads the world
	  model's: sv_mapcheck compares sv.world.worldmodel->checksum against what the
	  client sends, and the client sends cl.worldmodel->checksum2.  Both were zero, on
	  both machines, so the comparison passed for every client and every map -- the
	  check did not fail, it was INERT, which is why five years of servers never
	  noticed.  sv_mapcheck defaults 1, so it looked switched on the whole time.

	  Measured before fixing: of the 1312 maps in the library, 1287 have more than one
	  submodel and took the broken path; the 25 with exactly one never entered the loop
	  and had been hashing correctly all along.  That is also why it cannot be caught by
	  spot-checking -- pick df_map and it works.
	*/
	if (sum.async)
	{
		asyncfuncs->Finish(sum.async);
		wmod->checksum = wmod->checksum2 = sum.checksum;
	}
	else
		VBSP_ComputeChecksum(wmod, filein, filelen);
	return true;
}


/*
FTESurf Patch 231: the whole unresolved list, on demand.

The warning prints 24 and counts the rest, which is right for a warning and useless
for an audit.  surf_demise is the case that needed this: the HUD says 41 unresolved,
tools/mapdeps.py --map surf_demise resolves everything except one bottom material,
and settling which of those is true requires the other forty to be NAMED.  A capped
line cannot do it, and neither can a count.

Prints the P181 "found but would not parse" list too, because the pair of them is the
whole picture and the second one is otherwise developer-1 only.
*/
/*
FTESurf Patch 257 -- `prop_census`, the diagnostic that did not exist.

`ent_census` reports entities with no spawn function and `hl2_missing` reports
materials that would not resolve.  A static prop that is solid and not drawn --
which is an invisible wall you have to surf around -- fell between them, and
finding one meant flipping r_novis / hl2_propdist / hl2_propcollision by hand
and watching the screen.

Bare: what the last frame that drew props did with all of them.
With an argument: one prop, by lump index or by a substring of its model name,
with the verdict AND the facts that decide it -- which is the form you need,
because "241 of 429 drawn" cannot tell you about the one you are standing in
front of.
*/
static void VBSP_PropCensus_f(void)
{
	model_t *mod = vbsp_propstat.mod;
	vbspinfo_t *prv;
	char arg[256];
	unsigned int v, i, shown = 0;
	qboolean byindex;
	size_t alen;

	if (!mod || !(prv = (vbspinfo_t*)mod->meshinfo) || !prv->numstaticprops)
	{
		Con_Printf("prop_census: no static props have been drawn yet -- load a map and render a frame first.\n");
		return;
	}

	cmdfuncs->Argv(1, arg, sizeof(arg));
	if (!*arg)
	{
		Con_Printf("%s: %u static props, last frame --\n", mod->name, vbsp_propstat.total);
		for (v = 0; v < PROPV_MAX; v++)
			if (vbsp_propstat.n[v])
				Con_Printf("  %6u  %s\n", vbsp_propstat.n[v], vbsp_propverdict[v]);
		if (vbsp_propstat.leafoverflow)
			Con_Printf("  %6u prop(s) had a lump leaf list longer than MAX_ENT_LEAFS and were re-derived\n"
					   "         from a bounding box at first draw; %u of those ended up on the weaker\n"
					   "         headnode test there.  Their PVS cull uses the lump's own clusters (P1235).\n",
					   vbsp_propstat.leafoverflow, vbsp_propstat.headnodetested);
		for (v = 0; v < R_MAX_RECURSE; v++)	//FTESurf Patch 1889
			if (prv->propcand[v].valid)
				Con_Printf("  %6u on view level %u's candidate list (hl2_propcand %g; made at %.0f %.0f %.0f; props off it keep the verdict they had then)\n",
					prv->propcand[v].n, v, prv->propcand[v].margin,
					prv->propcand[v].org[0], prv->propcand[v].org[1], prv->propcand[v].org[2]);
		if (prv->lit_foreign)	//FTESurf Patch 1096
			Con_Printf("  %6u bake(s) dropped at first light: made for another model (checksum)\n",
					   (unsigned)prv->lit_foreign);
		//FTESurf Patch 259.  Of the props that DREW, how many drew from VRAD's
		//per-vertex bake.  This is the line that says the feature is on: the
		//load-time count says only that the files were read.
		if (vbsp_propstat.vcdrawn || vbsp_propstat.vcdeclined)
		{
			Con_Printf("  %6u of the drawn props used VRAD's per-vertex bake\n", vbsp_propstat.vcdrawn);
			if (vbsp_propstat.vcdeclined)
				Con_Printf("  %6u had one loaded and declined it -- hl2_lt_baked_vc is 0, or\n"
						   "         the model has no scatter table so the colours cannot be placed.\n",
						   vbsp_propstat.vcdeclined);
		}
		/*
		FTESurf Patch 262: solidity, which this never reported and which is the
		other half of "something is stopping me".  The per-verdict list above is
		about DRAWING; a prop can be perfectly visible and still be the wrong
		shape to run into, or -- since this patch -- no shape at all.
		*/
		{
			unsigned int sol = 0, sbox = 0, sother = 0;
			for (v = 0; v < prv->numstaticprops; v++)
			{
				int s = prv->staticprops[v].solid;
				if (!s)
					continue;
				sol++;
				if (s == 2)
					sbox++;
				else if (s != 6)
					sother++;
			}
			Con_Printf("  %6u ask to be solid (%u SOLID_VPHYSICS, %u SOLID_BBOX, %u other)\n",
				sol, sol-sbox-sother, sbox, sother);
			if (vbsp_prop_nocollide)
				Con_Printf("  %6u of those collide against nothing -- their model ships no .phy.\n"
						   "         `hl2_propcollision_nophy 1` gives them the visible mesh back.\n",
						   vbsp_prop_nocollide);
		}
		Con_Printf("`prop_census <index>` or `prop_census <part of a model name>` for one prop.\n");
		return;
	}

	alen = strlen(arg);
	byindex = (arg[0] >= '0' && arg[0] <= '9');
	for (i = 0; i < prv->numstaticprops; i++)
	{
		struct staticprop_s *sent = &prv->staticprops[i];
		entity_t *src = &sent->ent;
		const char *nm = src->model ? src->model->name : "(no model)";
		qboolean hit;
		qbyte verdict = prv->propverdict ? prv->propverdict[i] : PROPV_UNVISITED;	//FTESurf Patch 1889

		if (byindex)
			hit = (i == (unsigned int)atoi(arg));
		else
		{
			const char *s;
			hit = false;
			for (s = nm; *s; s++)
				if (!Q_strncasecmp(s, arg, alen)) { hit = true; break; }
		}
		if (!hit)
			continue;

		shown++;
		Con_Printf("prop %u: %s\n", i, nm);
		Con_Printf("    verdict last frame : %s%s%s\n",
			(verdict < PROPV_MAX) ? vbsp_propverdict[verdict] : "?",
			(verdict == PROPV_PVS) ? " -- rejected by the " : "",
			(verdict == PROPV_PVS && sent->lastpvswhy < VBSP_PVSWHY_MAX)
				? vbsp_pvswhy_name[sent->lastpvswhy] : "");
		Con_Printf("    origin             : %.1f %.1f %.1f\n",
			src->origin[0], src->origin[1], src->origin[2]);
		//FTESurf Patch 262: the RAW m_Solid, not a boolean.  0 and 6 are the map's
		//own answer to "should this stop the player", and printing them as the same
		//"yes" hid the fact that 1..6 were all being treated as SOLID_VPHYSICS.
		Con_Printf("    m_Solid            : %i (%s)%s\n", (int)sent->solid,
			(sent->solid == 0) ? "SOLID_NONE" :
			(sent->solid == 2) ? "SOLID_BBOX" :
			(sent->solid == 6) ? "SOLID_VPHYSICS" : "other -- approximated",
			sent->nocollide ? "  <-- NOT SOLID: the model ships no .phy" : "");
		Con_Printf("    fade               : min %g max %g%s\n",
			sent->fade.start, sent->fade.end,
			sent->fade.end > 0 ? (sent->fade.screen ? " (screen-space pixels)" : " (world units)") : " (none; hl2_propdist applies)");
		Con_Printf("    area               : areanum %i, areanum2 %i, headnode %i%s\n",
			src->pvscache.areanum, src->pvscache.areanum2, src->pvscache.headnode,
			(sent->nareas > 2) ? "  <-- box spans more areas than the 2 slots hold" : "");
		if (sent->nareas)
			Con_Printf("    areas box spanned  : %u\n", sent->nareas);
		Con_Printf("    pvs leaf state     : num_leafs %i%s\n", src->pvscache.num_leafs,
			(src->pvscache.num_leafs == -1) ? " (headnode test -- leaf list overflowed)" :
			(src->pvscache.num_leafs == -2) ? " (not yet re-derived; prop has never been reached)" :
			(src->pvscache.num_leafs ==  0) ? " (NO VISIBLE LEAVES -- this prop can never pass the PVS test)" : "");
		if (sent->numpvsclusters)	//FTESurf Patch 1235
			Con_Printf("    own clusters       : %u (the PVS test uses these, not the leaf state above)\n", sent->numpvsclusters);
		{
			vec3_t sp;
			VBSP_PropSamplePoint(mod, sent, sp);
			Con_Printf("    lighting           : %s, sampled at %.1f %.1f %.1f (%s)\n",
				sent->hasbaked ? "VRAD baked (.vhv)" :
				sent->vhvforeign ? "leaf ambient cube -- its .vhv is another model's (checksum), dropped" :
				"leaf ambient cube",
				sp[0], sp[1], sp[2],
				(sent->authoredlight && !memcmp(sp, sent->lightorg, sizeof(vec3_t))) ? "map's lighting origin" :
				memcmp(sp, src->origin, sizeof(vec3_t)) ? "model illumposition" :
				(src->model && src->model->loadstate == MLS_LOADED) ? "prop origin" :
				"prop origin -- model not loaded yet");	//FTESurf Patch 780
		}
		//FTESurf Patch 296: the LEVEL, which nothing printed until now.  The old
		//line said only which SOURCE the prop was lit from, so "these two pines
		//are different brightnesses" could not be checked except by eye against a
		//screenshot.  mean is what the prop draws at its average vertex (baked
		//divided by the peak gain); peak is the stored sent->baked, which is what
		//shader_here's `light avg` prints and is gain times larger.
		if (sent->hasbaked)
		{
			float g = sent->vcgain;
			if (g <= 0) g = 1;
			Con_Printf("    baked level        : mean %.1f %.1f %.1f   peak %.1f %.1f %.1f (gain %.2f)\n",
				sent->baked[0]/g, sent->baked[1]/g, sent->baked[2]/g,
				sent->baked[0], sent->baked[1], sent->baked[2], g);
		}
		/*
		FTESurf Patch 304: the SOLVED pair, for a prop with no bake -- which until
		now printed which source it was lit from and not one number from it.

		This is the instrument the fold change is judged with, and it exists
		because the alternative is a screenshot.  A screenshot can only show the
		faces pointing at the camera, and that is the population where this
		error is smallest by a factor of ten: on tensor2's stage2_detail02 the
		camera-facing faces ran 1.3x hot while the face turned away ran 13.6x.
		Reading base and amp directly tests BOTH ends of the ramp at once,
		because the unlit end IS base and the lit end IS base+amp -- no vantage
		can hide half of it.

		Printed in the 0-255 screen units VBSP_LightPointValues produced;
		HL2_CalcModelLighting stores them scaled by 1/255, so this undoes that.
		The direction is the entity's, i.e. already projected onto its axes.
		*/
		else
			Con_Printf("    solved level       : base %.1f %.1f %.1f  directional %.1f %.1f %.1f\n"
					   "                         lit end %.1f %.1f %.1f  dir %.2f %.2f %.2f  (fold %i)%s\n",
				src->light_avg[0]*255, src->light_avg[1]*255, src->light_avg[2]*255,
				src->light_range[0]*255, src->light_range[1]*255, src->light_range[2]*255,
				(src->light_avg[0]+src->light_range[0])*255,
				(src->light_avg[1]+src->light_range[1])*255,
				(src->light_avg[2]+src->light_range[2])*255,
				src->light_dir[0], src->light_dir[1], src->light_dir[2],
				(hl2_lt_fold && hl2_lt_fold->ival) ? 1 : 0,
				src->light_known ? "" : "  <-- STALE: this prop has not been solved since the last invalidation");
		//FTESurf Patch 259.  Says whether the per-vertex array is there AND whether
		//it is being drawn, because hl2_lt_baked_vc can turn the second off with the
		//first still loaded, and "mine looks like mode 1" is exactly that case.
		if (sent->vc || sent->vcraw)
			Con_Printf("    per-vertex bake    : %u verts (%.1f KiB), peak gain %.2f -- %s\n",
				sent->vc ? sent->vcverts : sent->vcrawverts,
				(sent->vc ? sent->vcverts : sent->vcrawverts)*4/1024.0, sent->vcgain,
				src->vertlightbytes ? "APPLIED" :
				sent->vcraw ? "read, not yet scattered (prop has never been drawn)" :
				!vbsp_vc_live ? "loaded but off (hl2_lt_baked_vc 0)" :
				"REJECTED -- this model has no scatter table, so the colours cannot"
					" be placed; drawn from the mean instead");
		else if (sent->hasbaked)
			Con_Printf("    per-vertex bake    : not kept (hl2_lt_baked is %i, needs 2)\n",
				hl2_lt_baked ? hl2_lt_baked->ival : 0);
		if (src->model)
			Con_Printf("    model              : radius %g, mins %.0f %.0f %.0f, maxs %.0f %.0f %.0f\n",
				src->model->radius,
				src->model->mins[0], src->model->mins[1], src->model->mins[2],
				src->model->maxs[0], src->model->maxs[1], src->model->maxs[2]);
	}
	if (!shown)
		Con_Printf("prop_census: no prop matched \"%s\".\n", arg);
}

// P2400: check mounted paths NOW without harvesting files into the map
// cache. A hit isn't proof the file was mounted or readable at load time.
static const char *VBSP_MissStatus(const char *name)
{
	char path[MAX_QPATH+16], *p;
	unsigned int flags = FSLF_UNCACHED|FSLF_DONTREFERENCE|FSLF_QUIET;
	const char *ext = Q_strcasecmp(filefuncs->GetExtension(name, NULL), ".vmt") ? ".vmt" : "";
	qboolean prefixed = !Q_strncasecmp(name, "materials/", 10) || !Q_strncasecmp(name, "materials\\", 10);

	Q_snprintfz(path, sizeof(path), "materials/%s%s", name, ext);
	for (p = path; *p; p++)
		if (*p == '\\')
			*p = '/';
	if (filefuncs->LocateFile(path, flags, NULL) || (prefixed && filefuncs->LocateFile(path+10, flags, NULL)))
		return "file visible now; check load order or read errors";
	if (Mat_VMT_Unshipped(name))
		return "listed as unshipped for this map";
	return "not found on mounted paths";
}

static void VBSP_Missing_f(void)
{
	int i, n, missing = vmt_stat_missing, unparsed = vmt_stat_unparsed, unsupported = 0;
	char game[64], arg[32];
	qboolean maponly;

	// `assets report` is about this map, not later HUD shaders or cached models.
	cmdfuncs->Argv(1, arg, sizeof(arg));
	maponly = !strcmp(arg, "map");
	if (maponly)
	{
		if (missing > vmt_census_atload) missing = vmt_census_atload;
		if (unparsed > vmt_unparsed_atload) unparsed = vmt_unparsed_atload;
		if (!missing && !unparsed)
		{
			Con_Printf("No missing or unparseable materials recorded at map load. For later requests use hl2_missing.\n");
			return;
		}
	}
	else
		unsupported = Mat_VMT_ReportUnsupported();

	if (!missing && !unparsed)
	{
		Con_Printf("hl2_missing: requested VMT files resolved and parsed%s.\n",
			unsupported ? ", but unsupported shader fallbacks were observed" : "");
		Con_Printf("This is not a complete sampled-image check; r_imagelist lists image load failures.\n");
		return;
	}

	if (missing)
	{
		n = (missing > VMT_MISSING_LIST) ? VMT_MISSING_LIST : missing;
		if (maponly)
			Con_Printf("Material files missing at map load (folder hint, name, use and current status):\n");
		else
			Con_Printf("%i material(s) did not resolve (%i of them by the end of the map load;\n"
				"the rest failed afterwards -- streamed props, the HUD, and the previous map's\n"
				"cached models being re-registered, so names from a map you have left can appear):\n",
				missing, vmt_census_atload);
		//FTESurf Patch 233: the reason column was worked out at load time, while the world
		//model was in hand.  Names that arrived AFTER it have no measurement behind them and
		//must not be given one -- a prop skin is still identifiable by its path, and anything
		//else gets nothing rather than a guess.
		for (i = 0; i < n; i++)
			Con_Printf("    %-10s %-42s -- %s%s%s\n", VBSP_AssetGame(vmt_stat_missing_name[i], game, sizeof(game)), vmt_stat_missing_name[i],
				(i < vmt_miss_reasons) ? vmt_miss_reason[i] :
				!Q_strncasecmp(vmt_stat_missing_name[i], "models/", 7) ? "a prop skin, loaded after the map" :
				"loaded after the map; not measured",
				i < vmt_miss_reasons ? "; " : "", i < vmt_miss_reasons ? VBSP_MissStatus(vmt_stat_missing_name[i]) : "");
		if (missing > n)
			Con_Printf("    ...and %i more, beyond the %i this build records.\n",
				missing - n, VMT_MISSING_LIST);
		//FTESurf Patch 233: the number the banner uses, and why it may be smaller.
		Con_Printf("%i of the load-time %i are on faces or props; the others are unused names.\n",
			vmt_miss_visible, vmt_census_atload);
		if (vmt_miss_quiet)	//FTESurf Patch 1560
			Con_Printf("Every one is on scripts/unshipped.txt as never shipped with this map, so the banner's\n"
				"count (hl2_unresolved_visible) is published as 0 and the load-time list was developer-only.\n");
		//FTESurf Patch 1625: the game column is scripts/assetgames.txt -- a game with a file in that folder, not proof it has this one
		Con_Printf("The first column is a folder hint, not proof a game ships this file (? = unknown). If installed,\n"
			"type fs_steamlibs to see where it was found; a game folder with missing archive parts says so at launch.\n");
	}
	if (unparsed)
	{
		n = (unparsed > VMT_MISSING_LIST) ? VMT_MISSING_LIST : unparsed;
		Con_Printf("%i material(s) were found but did not parse (drawn with defaults):\n", unparsed);
		for (i = 0; i < n; i++)
			Con_Printf("    %s\n", vmt_stat_unparsed_name[i]);
		if (unparsed > n)
			Con_Printf("    ...and %i more, beyond the %i this build records.\n",
				unparsed - n, VMT_MISSING_LIST);
	}
}

qboolean VBSP_Init(void)
{
	filefuncs = plugfuncs->GetEngineInterface(plugfsfuncs_name, sizeof(*filefuncs));
	modfuncs = plugfuncs->GetEngineInterface(plugmodfuncs_name, sizeof(*modfuncs));
	if (modfuncs && modfuncs->version != MODPLUGFUNCS_VERSION)
		modfuncs = NULL;
	threadfuncs = plugfuncs->GetEngineInterface(plugthreadfuncs_name, sizeof(*threadfuncs));
	parallelfuncs = plugfuncs->GetEngineInterface(plugparallelfuncs_name, sizeof(*parallelfuncs));
	asyncfuncs = plugfuncs->GetEngineInterface(plugasyncfuncs_name, sizeof(*asyncfuncs));
	loadingfuncs = plugfuncs->GetEngineInterface(plugloadingfuncs_name, sizeof(*loadingfuncs));
	mapmaterials = plugfuncs->GetEngineInterface(plugmapmaterials_name, sizeof(*mapmaterials));
	mapreadyfuncs = plugfuncs->GetEngineInterface(plugmapreadyfuncs_name, sizeof(*mapreadyfuncs));
	vbsp_tail1713 = plugfuncs->GetEngineInterface(plugmodeltail1713_name, sizeof(int)) != NULL;	//FTESurf Patch 1713
	vbsp_tail1717 = plugfuncs->GetEngineInterface(plugmodeltail1717_name, sizeof(int)) != NULL;	//FTESurf Patch 1717
	vbsp_tail1748 = plugfuncs->GetEngineInterface(plugmodeltail1748_name, sizeof(int)) != NULL;	//FTESurf Patch 1748
	vbsp_tail1812 = plugfuncs->GetEngineInterface(plugmodeltail1812_name, sizeof(int)) != NULL;	//FTESurf Patch 1812
	vbsp_tail1919 = plugfuncs->GetEngineInterface(plugmodeltail1919_name, sizeof(int)) != NULL;	//FTESurf Patch 1919
	vbsp_tail2150 = plugfuncs->GetEngineInterface(plugmodeltail2150_name, sizeof(int)) != NULL;	//FTESurf Patch 2150
	vbsp_tail2293 = plugfuncs->GetEngineInterface(plugmodeltail2293_name, sizeof(int)) != NULL;	//FTESurf Patch 2293
	vbsp_tail2307 = plugfuncs->GetEngineInterface(plugmodeltail2307_name, sizeof(int)) != NULL;	//FTESurf Patch 2307

	//nettest: a dedicated/headless server has no client Image/renderer interface (the same condition the
	//"hl2: VTF/VMT/TTH support unavailable" banners report).  Mark qrenderer QR_NONE so the renderer-only
	//material + lightmap passes are skipped on load — they call modfuncs->RegisterBasicShader / Batches_Build,
	//which a SERVERONLY engine leaves NULL (engine/common/plugin.c) => call-through-NULL crash on any VBSP map.
	//(Mirrors VTF_Init's interface probe in img_vtf.c; non-NULL on the client so it keeps QR_OPENGL there.)
	if (!plugfuncs->GetEngineInterface(plugimagefuncs_name, sizeof(plugimagefuncs_t)))
		qrenderer = QR_NONE;

	if (modfuncs && filefuncs && threadfuncs)
	{
		vk_source_effects_active = cvarfuncs->GetNVFDG("vk_source_effects_active", NULL, 0, NULL, NULL);
		r_source_fullfx_active = cvarfuncs->GetNVFDG("r_source_fullfx_active", NULL, 0, NULL, NULL);	//FTESurf Patch 2284
		modfuncs->RegisterModelFormatMagic("Source (V)BSP", "VBSP",4, VBSP_LoadMap);
		plugfuncs->ExportFunction("Mod_OccluderTrace", (funcptr_t)VBSP_OccluderTrace);	//FTESurf Patch 879; older engines decline it

#define MAPOPTIONS "Map Cvar Options"

		/*
		FTESurf Build 11: CVAR_MAPLATCH, not CVAR_RENDERERLATCH.

		Every cvar below is read exactly once, while a map loads.  They were
		registered CVAR_RENDERERLATCH, and the comments beside them said "so it
		needs a map reload" -- but that is not what that flag means.  Only
		renderer.c ever calls Cvar_ApplyLatches(CVAR_RENDERERLATCH), so the new
		value sat in latched_string until a vid_reload and `hl2_water 0` followed
		by `map <the same map>` genuinely did nothing.  The engine says so, in a
		line easily lost in a map load's output:

		    variable hl2_water will be changed after a vid_reload

		CVAR_MAPLATCH is applied by SV_SpawnServer immediately before the world
		model is loaded (sv_init.c:968) and by the client on connect
		(cl_main.c:2309), which is exactly when these are read.  So set, reload
		the map, and it applies -- which is what the descriptions promise.

		Only one latch flag is allowed per cvar (CVAR_LATCHMASK, cvar.h:148), so
		this is a swap rather than an addition.
		*/
		/*
		FTESurf Patch 223.  This is the engine's OWN r_novis -- GetNVFDG hands
		back the existing cvar rather than minting a second one, exactly as the
		r_texdiag line further down says of itself.  It was registered with the
		description belonging to hl2_displacement_scale on the line below,
		copy-pasted, so `cvarlist r_novis` described the wrong cvar entirely.
		*/
		hl2_visdebug = cvarfuncs->GetNVFDG("hl2_visdebug", "0", 0, "Print Source area visibility and 300-frame leaf-walk statistics (also requires developer). Does not change visibility.", MAPOPTIONS);
		hl2_novis = cvarfuncs->GetNVFDG("r_novis", "0", 0, "Draw every leaf, ignoring the PVS. Diagnostic: makes a vis problem visible by removing vis.", MAPOPTIONS);
		hl2_clipflags = cvarfuncs->GetNVFDG("hl2_clipflags", "1", 0, "Debug: faster culling of off-screen map parts. 0 turns the shortcut off to compare.", MAPOPTIONS);
		hl2_unvisedcull = cvarfuncs->GetNVFDG("hl2_unvisedcull", "1", 0, "Hides off-screen parts of maps that have no visibility data. 0 draws them all, which is slower.", MAPOPTIONS);
		hl2_occlusion = cvarfuncs->GetNVFDG("hl2_occlusion", "1", 0, "Props wholly behind a map's own occluders (func_occluder) are not drawn, as in Source. 0 draws them.", MAPOPTIONS);
		hl2_propcand = cvarfuncs->GetNVFDG("hl2_propcand", "256", 0, "Debug: how far you can move in units before the map's prop list is rebuilt. 0 rebuilds every frame.", MAPOPTIONS);
		hl2_pvsmemo = cvarfuncs->GetNVFDG("hl2_pvsmemo", "1", 0, "Debug: reuses visibility results between frames to save frames. 0 recomputes every frame.", MAPOPTIONS);
		hl2_pvscache = cvarfuncs->GetNVFDG("hl2_pvscache", "1", 0, "Debug: reuses visibility results to speed up the server. 0 turns it off to check for culling bugs.", MAPOPTIONS);
		hl2_lightcache = cvarfuncs->GetNVFDG("hl2_lightcache", "1000", CVAR_ARCHIVE, "Unpacked lighting of big maps is kept on disk so they load faster the next time: how many MB it may take. 0 keeps none.", MAPOPTIONS);
		hl2_lumpretire = cvarfuncs->GetNVFDG("hl2_lumpretire", "1", CVAR_MAPLATCH, "Faster map loading by skipping map data that is not needed. 0 loads everything.", MAPOPTIONS);
		/*
		FTESurf Patch 223.  Was CVAR_RENDERERLATCH|CVAR_CHEAT -- two latch bits
		at once, which is the very bug the essay below diagnoses and fixes for
		hl2_favour_ldr, left standing on the line above it.  cvar.h:148 puts
		BOTH inside CVAR_LATCHMASK ("you're only allowed one of these"), so this
		was never merely untidy.

		Resolved to CVAR_CHEAT rather than to CVAR_MAPLATCH, which is the other
		way it could have gone.  The read is at BSP load (:1926), so MAPLATCH is
		what the *reload* semantics want -- but this cvar multiplies how far
		displacement geometry moves, in a game that records timed runs, and the
		cheat bit is the property somebody deliberately asked for here.  Keeping
		it costs a developer one `map` command; dropping it would quietly retire
		a protection.  It is console-only -- not a gfx_menu row -- so nothing
		user-facing depended on the latch behaviour.
		*/
		hl2_displacement_scale = cvarfuncs->GetNVFDG("hl2_displacement_scale", "1", CVAR_CHEAT, "Multiplier for how far displacements can move.", MAPOPTIONS);
		/*
		FTESurf build 11.  Was CVAR_RENDERERLATCH|CVAR_CHEAT -- two latch bits at
		once, which cvar.h:148 says is not allowed ("you're only allowed one of
		these") and which resolved to RENDERERLATCH, so it needed a vid_reload.
		It selects which lighting lump is READ, so a map reload is the moment
		that matters and MAPLATCH is the flag that means it.
		*/
		hl2_favour_ldr = cvarfuncs->GetNVFDG("hl2_favour_ldr", "0", CVAR_MAPLATCH, "Which of a Source map's two lightmaps to load, when it ships both.\n0: HDR (default). Source pairs its HDR lightmaps with a tonemap and an autoexposure pass that we do not have, so a brightly-lit surface can come out washed out.\n1: LDR -- the same map lit for a fixed exposure, which is what a Source engine with HDR off would show.", MAPOPTIONS);
		/*
		FTESurf Patch 268 D1.  Default 1 because it is a correctness fix and nothing else:
		the old walk read a bumped face's basis maps as if they were the next lightstyle's
		flat map, and the per-map size proof in VBSP_ProbeLightmapStride refuses to tag any
		map whose layout it cannot equate to its lighting lump, on which the walk stays
		exactly as it was.  0 is the falsifier for an A/B, and the per-map print names
		which walk was used either way.  MAPLATCH: the tags are written while the BSP is
		read, so a map reload is when a change takes effect.
		*/
		hl2_dispnormals = cvarfuncs->GetNVFDG("hl2_dispnormals", "1", CVAR_MAPLATCH, "Smoother lighting on map terrain surfaces. 0 off, 1 on. Needs a map reload.", MAPOPTIONS);
		hl2_sunpage = cvarfuncs->GetNVFDG("hl2_sunpage", "1", CVAR_MAPLATCH, "Sharper live sun shadows on newer maps. 0 off, 1 on. Needs a map reload.", MAPOPTIONS);
		cvarfuncs->GetNVFDG("hl2_sungate", "8", 0, "Stops stray sun light strips on newer maps with live sun shadows. Higher keeps more soft edges; 0 off.", MAPOPTIONS);
		hl2_rnm = cvarfuncs->GetNVFDG("hl2_rnm", "1", CVAR_MAPLATCH, "Light bumped Source brush faces as Source does (radiosity normal mapping): the three basis lightmaps VRAD stores for a $bumpmap face, weighted by the normal map or $ssbump; needs r_deluxemapping. 0 shows the flat lightmap and no bump lighting (an $ssbump material still reflects off its own normal). Takes effect on a map reload.", MAPOPTIONS);
		hl2_ldrlight = cvarfuncs->GetNVFDG("hl2_ldrlight", "1", CVAR_MAPLATCH, "Light maps that have no HDR lighting the way Source games do: dark places come out brighter. 0 is the old, darker look. A change shows once another map has been loaded in between.", MAPOPTIONS);
		hl2_bumpstride = cvarfuncs->GetNVFDG("hl2_bumpstride", "1", CVAR_MAPLATCH, "Walk a Source map's lightstyles at the stride VRAD wrote them: a $bumpmap face stores four luxel sets per style (flat plus three radiosity-normal-map basis maps), and 150 library maps add a non-lightmap record after every style's sets.\n0: the old walk, which summed a basis map in as the next lightstyle at full brightness and never read the real one, on ~67,000 faces across 153 library maps.\n1: probe the layout per map and skip the extra sets (default). Faces then show their real second style -- brighter where it is a bright switchable light, darker where it is dim. Maps whose layout cannot be proven from the lighting lump size fall back to 0 and say so in the console.", MAPOPTIONS);
		/*
		FTESurf: hide the brushes Source hides.

		Clip, playerclip, nodraw, skip, hint and areaportal faces were all being
		drawn -- lit, batched and rasterised every frame purely to be looked
		through.  Three separate things mark such a face and none of them were
		acted on: the compiler's own SURF_NODRAW in the texinfo lump, the
		%compile* keys in a tool VMT, and a material with $alpha 0.

		A cvar rather than a hard-coded behaviour because it is the only way to
		see a clip brush when you need to (working out WHY a route blocks), and
		because it makes the change A/B-able against a map that looks wrong.
		MAPLATCH: all three are decided at load, so it needs a map reload.
		*/
		hl2_hidetools = cvarfuncs->GetNVFDG("hl2_hidetools", "1", CVAR_MAPLATCH, "Hide clip/nodraw/skip/hint tool brushes, as Source does. 0 draws them, which is occasionally useful for working out why a route is blocked.", MAPOPTIONS);
		/*
		FTESurf Patch 281: see VBSP_RepackLighting.  1 is the fix; 0 is the
		pre-281 read, kept as the A/B arm so "bhop_24 draws black" can be
		reproduced on demand.  MAPLATCH because the repack happens inside the
		map load; a pure correctness fix, so it defaults ON.
		*/
		hl2_lightmap_repack = cvarfuncs->GetNVFDG("hl2_lightmap_repack", "1", CVAR_MAPLATCH, "Fixes black surfaces on some maps with unusual lighting data. 0 off, 1 on.", MAPOPTIONS);
		/*
		This one is CONSOLE-ONLY, and not for want of a menu row -- fs_overlays is
		the row (gfx_menu page 3), because it is the only one of the two that a
		menu CAN drive.

		The synthesis happens inside the BSP loader, and the menu's reload key is
		`retry` -> `map_restart`, which respawns the server and re-initialises CSQC
		but does NOT re-run the loader: Mod_ForName hands back the cached world
		model unless the .bsp's mtime moved (sv_init.c, the Mod_PurgeModel guard).
		So this cvar cannot change anything on a restart, only on a genuine load of
		a different map. Measured: with developer 1 the "baked overlays synthesised"
		line below prints exactly once per real load, however many restarts follow.

		fs_overlays keeps the synthesis and skips the PLACING, which is read on
		CSQC's per-map entity walk and therefore does respond to a restart. That is
		the switch a user wants; this one is for proving what the entity string
		looks like without it.
		*/
		hl2_overlays = cvarfuncs->GetNVFDG("hl2_overlays", "1", CVAR_MAPLATCH, "Read a Source map's baked decals (LUMP_OVERLAYS, lump 45) and synthesise them onto the entity string as info_overlay, for the CSQC decal layer to place. 230 of the 1310 shipped maps carry one -- 9702 decals that have never been drawn at all, 105 of them on surf_rise. 0 leaves the entity string exactly as the map wrote it.\nTakes effect only on a genuine map LOAD, not on a map_restart/retry: the world model is cached, so the loader does not re-run. Use fs_overlays to turn overlays off without a reload.", MAPOPTIONS);

		/*
		FTESurf Build 7 asked the question; Build 8 answers it.

		Static props used to collide against their VISIBLE MESH -- VBSP_BuildBIH
		puts a BIH_MODEL leaf per solid prop straight off the render model, and
		mod_hl2.c built that model's trace tree from the render triangles.  Source
		does not: every solid model ships a sibling .phy holding a VPhysics hull,
		and props_c17/fence01a is 12 collision triangles against a render mesh
		with every rail, post and wire in it.  Colliding against the render mesh
		made us STRICTER than Source wherever a prop has foliage, a railing, a
		grate or a skirt -- the exact shape of "an invisible block stopped me".

		mod_phy.c reads the hull now, so mode 1 is the real thing.  The other
		three modes exist so the question stays falsifiable in one map load:

		    0  props do not collide at all
		    1  the .phy VPhysics hull, falling back to the render mesh when a
		       model ships none or ships a jointed one            (DEFAULT)
		    2  the model's bounding box -- what Source's "solid" 2 asks for
		    3  the render mesh, i.e. exactly what build 7 shipped

		Modes 1/2/3 are decided in the MODEL loader (Mod_PHY_CollisionMesh), so
		they apply to every Source model rather than only to static props; mode 0
		is this file's, and drops the prop leaves entirely.

		MAPLATCH because both the model trees and the world BIH are built once at
		load -- changing it needs a map reload to mean anything.
		*/
		/*
		FTESurf Patch 193.  NOT latched: it is read per prop per frame in
		VBSP_PrepareFrame, so it applies the instant it is set and can be dialled
		against the framerate without a map reload.  See the essay at that read.
		*/
		/*
		FTESurf Patch 195.  CVAR_SHADERSYSTEM, because it changes which shader a
		material is generated with -- so a change re-reads the VMTs and rebuilds
		them, which is exactly what has to happen and what hl2_translucent beside
		it already relies on.
		*/
		hl2_animated = cvarfuncs->GetNVFDG("hl2_animated", "0", CVAR_SHADERSYSTEM, "Source's AnimatedTexture proxy -- materials whose frames all live in one VTF (smoke, fire, screens, water).\n0: draw frame 0, which is what shipped before and what every one of these materials has always done (default).\n1: cycle them at the rate the material asks for. 3,342 materials across 741 maps carry the proxy, so this moves a large part of the library onto a separate GLSL 130 shader (vmt/animated) that nothing has exercised before -- which is why it is not on by default.", MAPOPTIONS);

		/*
		FTESurf Patch 1035: hl2_spranim EXISTING is how cl_sprites.qc knows it may ask for
		"ftesurf/spranim/<rate>/<material>" (mat_vmt.c Shader_LoadVMT); an older plugin cannot resolve
		that and the sprite vanishes.  Not a cvar: a cfg_save dump writes every cvar with its description
		as a `//` comment and `set` reads both back, so a dump replayed on an older plugin faked a cvar
		test (review, 26 Oct).  checkcommand() reads 1 only for a real command; a config makes aliases.
		*/
		cvarfuncs->GetNVFDG("hl2_sprite_framerate", "1", 0, "env_sprite flipbooks (several frames in one VTF, no AnimatedTexture proxy) cycle at the env_sprite's own framerate keyvalue, and framerate 0 shows a still frame, as Source.\n1: each at its own rate (default).\n0: all at Source's default 10.\nNeeds hl2_animated 1; takes effect on the next map load.", MAPOPTIONS);
		cmdfuncs->AddCommand("hl2_spranim", Mat_VMT_SprAnim_f, "Lists the env_sprite flipbooks drawn at their own framerate (hl2_sprite_framerate) since the plugin loaded.");

		hl2_detail = cvarfuncs->GetNVFDG("hl2_detail", "1", CVAR_ARCHIVE, "Draws the grass and small plants some maps scatter on the ground. 0 off, 1 on.", MAPOPTIONS);
		hl2_detail_dist = cvarfuncs->GetNVFDG("hl2_detail_dist", "1", CVAR_ARCHIVE, "How far the grass and small plants draw, as a multiple of the map's own distance (1 = as in Source, usually 1200 units; up to 8). Higher costs frame rate on grassy maps. Live.", MAPOPTIONS);

		hl2_propdist = cvarfuncs->GetNVFDG("hl2_propdist", "0", CVAR_ARCHIVE, "Maximum draw distance, in units, for static props that declare NO fade distance of their own -- which on some maps is all of them (surf_demise: 2350 of 2350, median distance from the start 24,185 units, and drawing them costs 4.11M of the frame's 5.2M draw indices).\n0: no limit -- draw every prop at any distance (default, and what shipped before).\n>0: skip props further away than this. Source applies its own r_propsmaxdist in the same situation, so a limit here is closer to the map author's intent than none; the trade is that distant scenery disappears, which on a wide-open map is part of the view. Props that set their own fade distance are unaffected either way.", MAPOPTIONS);

		hl2_rigidprops = cvarfuncs->GetNVFDG("hl2_rigidprops", "1", CVAR_MAPLATCH, "Load models compiled $staticprop as rigid geometry instead of as one-bone skeletal models.\n0: what shipped before -- every Source model carries bone weights, so com_mesh.c's rigid static-VBO path is unreachable and any prop surface whose material is not VertexLitGeneric is re-skinned on the CPU and re-uploaded every frame.\n1: emit no skinning data for a model studiomdl has already flattened (default). Measured: 73 of 73 prop models on surf_demise, 54 of 54 on surf_garden and 220 of 238 on ahop_coast are one-bone $staticprop with no animations, so the skinning they pay for is an identity transform. Models with a real rig -- ragdolls, NPCs, viewmodels -- are unaffected either way.", MAPOPTIONS);

		hl2_propcollision = cvarfuncs->GetNVFDG("hl2_propcollision", "1", CVAR_CHEAT, "How props collide.  CHEAT-LATCHED (FTESurf): a surf map needs its prop collision, and a client that turns it off predicts a world the server is not running, so this snaps back to 1 while connected unless sv_cheats is on.\n0: props are non-solid -- use this to find out whether a prop is what is blocking a route.\n1: against their .phy VPhysics hull, as Source does, falling back to the visible mesh when there is no usable hull (default).\n2: against the model's bounding box (Source's \"solid\" 2).\n3: against the visible mesh -- stricter than Source, and what shipped before build 8.", MAPOPTIONS);

		hl2_phywinding = cvarfuncs->GetNVFDG("hl2_phywinding", "1", CVAR_MAPLATCH, "Fixes you standing slightly above some model surfaces. 0 off, 1 on, 2 checks each model itself.", MAPOPTIONS);

		hl2_brushbevels = cvarfuncs->GetNVFDG("hl2_brushbevels", "1", CVAR_MAPLATCH, "Fixes sticking on slanted map edges, mostly ramps. 0 off, 1 on. Changes collision, so run times differ.", MAPOPTIONS);

		/*
		FTESurf Patch 262.  Mode 1's "falling back to the visible mesh when there is
		no usable hull" covered two different situations, and only one of them was a
		fallback.

		A model that ships a .phy we cannot read -- jointed, or a hull whose solids
		are bone-relative and escape the model bounds -- does collide in Source, and
		the render mesh is the honest approximation.  A model that ships no .phy at
		all does NOT collide in Source: no $collisionmodel means no vcollide means no
		entry in the collision list.  Substituting the render mesh there is not a
		coarser hull, it is a hull where Source has none, made of exactly the geometry
		that should let you through.

		Census over the 1310-map library: of 110,959 props with a non-zero m_Solid,
		34,514 (31.1%) across 380 maps ask for a hull and ship no .phy.  On
		surf_garden 383 of 420 -- ivory shrubs, cypresses, azaleas.  surf_demise
		1525, surf_nuclear 2657, surf_drift 1926.  surf_boreas, surf_nyx and
		bhop_canals have none and must not move.

		Those figures are the SECOND census.  The first said 60,650 across 604 maps
		and put bhop_canals at 2065 of 2065; the engine's own load-time count said 0,
		because the census had probed only the map's pakfile and the Momentum tree
		while canals is built out of props_wasteland and props_c17, whose .phy files
		live in the CS:S and HL2 VPKs.  Re-probed across every mounted pack the two
		routes agree per map exactly, which is worth having because they share
		nothing: one parses the sprp lump and walks VPK directories, the other loads
		the models.

		Kept as a cvar and not just as a fix because it changes collision on 380 maps,
		and collision parity with Momentum is the whole point of a timing game: if a
		surface is solid here and not there, a run that uses it is not comparable.
		This is the switch that says which of the two you are running.

		MAPLATCH, and it decides what the MODEL loader builds, so a model already
		cached from an earlier map keeps the tree it was built with -- the same
		caveat hl2_propcollision has always carried.
		*/
		hl2_propcollision_nophy = cvarfuncs->GetNVFDG("hl2_propcollision_nophy", "0", CVAR_CHEAT, "Props with no collision data: 0 you pass through them, 1 they collide with their visible shape.", MAPOPTIONS);

		/*
		The other half of the same question, and on current evidence the more
		likely one.  Displacements go into the collision tree as ONE BIH LEAF PER
		TRIANGLE (VBSP_BuildBIH), and surf_666 -- the map that gets you stuck --
		has 100 displacements and 11,076 displacement vertices, while surf_null
		and surf_utopia, which do not get you stuck, have exactly zero.

		Turning this off makes displacement surfaces non-solid, so you WILL fall
		through terrain and through any ramp built as a displacement.  It is a
		diagnostic, not a play setting: if a spot stops trapping you with this at
		0, the displacement collision is what is trapping you.
		*/
		hl2_dispcollision = cvarfuncs->GetNVFDG("hl2_dispcollision", "1", CVAR_CHEAT, "Whether displacement surfaces collide.  CHEAT-LATCHED (FTESurf): falling through terrain is a diagnostic, not a setting.\n0: displacements are non-solid -- you will fall through terrain, but it identifies a displacement as the thing trapping you.\n1: normal (default).", MAPOPTIONS);
		hl2_dispwinding = cvarfuncs->GetNVFDG("hl2_dispwinding", "1", CVAR_MAPLATCH, "Fixes you standing slightly above map terrain. 0 off, 1 on.", MAPOPTIONS);
		hl2_dispflags = cvarfuncs->GetNVFDG("hl2_dispflags", "1", CVAR_MAPLATCH, "Lets you walk through terrain the map marks as non-solid. 0 everything is solid, 1 as the map says.", MAPOPTIONS);
		/*
		FTESurf Build 13.  0 turns env_cubemap reflections off entirely, which
		is ALSO the pre-build-13 behaviour minus the bug: with no per-surface
		cubemap the backend used to substitute the SKYBOX, which is why
		surf_666's tile and glass came out cyan on a warm map.  See
		VBSP_LoadCubemaps.  Worth having as a toggle because a cubemap fetch is
		a dependent texture read on every env-mapped pixel.
		*/
		hl2_cubemaps_unbuilt = cvarfuncs->GetNVFDG("hl2_cubemaps_unbuilt", "0", CVAR_NOSET|CVAR_NOSAVE, "Set by the game; leave it alone. 1 while the loaded Source map has no built cubemaps (FTESurf Patch 2320).", MAPOPTIONS);
		hl2_envmap_unbuilt = cvarfuncs->GetNVFDG("hl2_envmap_unbuilt", "0.25", CVAR_ARCHIVE, "Reflection strength on a Source map that never built its cubemaps, where every env_cubemap surface mirrors the map compiler's stand-in sky picture. 0 none, 1 full strength as Source draws it. Changes live.", MAPOPTIONS);
		hl2_cubemaps = cvarfuncs->GetNVFDG("hl2_cubemaps", "1", CVAR_MAPLATCH, "Load a Source map's baked env_cubemap reflections and pick the nearest per surface, as Source does.\n0: no cubemap reflections at all (cheaper; env-mapped surfaces go flat).\n1: normal (default).", MAPOPTIONS);
		/*
		FTESurf Patch 163.  VRAD's own per-vertex lighting for each static prop,
		shipped inside the map as sp_<index>.vhv -- which is what Source lights a
		static prop with.  The leaf ambient cube is the fallback, not the rule,
		and using it for everything is what gave neighbouring copies of the same
		prop visibly different colours.  See VBSP_LoadPropBakedLight.
		*/
		/*
		FTESurf Patch 259 adds mode 2 and keeps 0 and 1 exactly as they were, so
		falling back is instant and needs no other cvar to be found.  The cost of
		2 is RAM at map load -- 4 bytes per prop VERTEX, mean 2.2 MiB and worst
		25.0 MiB across the 312 maps in the library that ship a bake -- and
		nothing per frame: props are already one entity each, FTE does not
		instance them, and the lighting solve is cached for the life of the map.
		*/
		hl2_lt_baked = cvarfuncs->GetNVFDG("hl2_lt_baked", "2", CVAR_MAPLATCH, "Light static props from VRAD's own baked per-vertex lighting (the map's sp_N.vhv files), which is what Source does.\n0: use the leaf ambient cube for every prop -- coarser, and neighbouring props can land on different samples.\n1: cheap -- one colour per prop, the mean of its bake. Correct level and hue, no shading within the prop.\n2: keep the bake per vertex, as VRAD wrote it and as Source draws it (default). Costs 4 bytes per prop vertex at map load; see hl2_lt_baked_vc to A/B it against 1 without reloading.", MAPOPTIONS);
		hl2_lt_baked_vc = cvarfuncs->GetNVFDG("hl2_lt_baked_vc", "1", 0, "Whether the per-vertex bake loaded by hl2_lt_baked 2 is actually applied. Live -- no map reload -- so this is the switch to A/B with; hl2_lt_baked itself is latched because it decides what gets read off disk. `prop_census` reports how many of the props drawn last frame used it.\n0: draw those props from the mean instead, i.e. exactly hl2_lt_baked 1.\n1: normal (default). No effect at all when hl2_lt_baked is 0 or 1.", MAPOPTIONS);
		/*
		FTESurf Build 8.  See the memset in Mod_LoadVBSP for the whole story.
		1 is Source's own initial state and restores the thirteen fourteenths of
		surf_666 that could not be drawn; 0 is the Quake 2 behaviour this used to
		have, kept so the difference can be seen rather than argued about.
		*/
		hl2_areaportals = cvarfuncs->GetNVFDG("hl2_areaportals", "1", CVAR_MAPLATCH, "Initial state of a Source map's areaportals.\n0: closed, and opened only by gamecode -- the Quake 2 rule, which seals off every area a Source map has because nothing closes or opens them.\n1: open, which is what Source itself initialises them to (default).", MAPOPTIONS);
		hl2_3dskyleaf = cvarfuncs->GetNVFDG("hl2_3dskyleaf", "1", 0, "Shows the 3D sky only where the map allows it, otherwise the flat sky. 0 shows it everywhere.", MAPOPTIONS);
		/*
		FTESurf Build 10 -- the price of Source water and Source glass.

		Both are RENDER TARGETS in the shader the VMT compiles to, and the
		backend fills a render target by rendering the world into it again
		(gl_backend.c:5732/5781).  See the block at the top of mat_vmt.c for
		what each setting drops.

		FTESurf Patch 161 -- CVAR_SHADERSYSTEM, NOT CVAR_MAPLATCH.  Asked as
		"is it possible for these to swap without a vid_restart?"  Yes, and
		without a map reload either: the flag for "changing this invalidates
		every shader" already exists and is exactly these cvars' semantics.
		cvar.c:992-1001 calls Shader_NeedReload the moment the value changes,
		and the next frame re-parses -- which for a generated shader means
		re-running Shader_GenerateFromVMT with the new value.  It is not in
		CVAR_LATCHMASK (cvar.h:148), so it is not a latch at all: the cvar takes
		its new value immediately and the flush is a side effect.

		Build 11 found MAPLATCH by ruling out RENDERERLATCH, and MAPLATCH was
		correct -- it made these work.  It was just a bigger hammer than the job
		needs, and it made comparing two settings cost a map load each.

		hl2_cubemaps stays MAPLATCH: it decides what VBSP_LoadCubemaps puts in
		mod->envmaps while the BSP is being read, which no shader flush revisits.
		*/
		hl2_water = cvarfuncs->GetNVFDG("hl2_water", "0", CVAR_SHADERSYSTEM, "Water look. 0 flat, 1 refraction, 2 refraction and reflection, 3 dithered, 4 animated cheap, 5 screen-space. Higher costs frames.", MAPOPTIONS);
		hl2_waterlod = cvarfuncs->GetNVFDG("hl2_water_lod", "0", CVAR_SHADERSYSTEM, "With hl2_water 1, far water switches to cheap water. 0 full water at all distances, 1 on.", MAPOPTIONS);
		hl2_refract = cvarfuncs->GetNVFDG("hl2_refract", "0", CVAR_SHADERSYSTEM, "Glass and window look. 0 see-through tint, 1 full refraction (slower), 2 dithered flat.", MAPOPTIONS);
		hl2_vertexcolor = cvarfuncs->GetNVFDG("hl2_vertexcolor", "1", CVAR_SHADERSYSTEM, "Shows color and see-through painted onto map terrain. 0 ignore it, 1 show it.", MAPOPTIONS);
		hl2_bottommaterial = cvarfuncs->GetNVFDG("hl2_bottommaterial", "1", CVAR_SHADERSYSTEM, "Draws the underside of water for maps that leave it out. 0 off, 1 on.", MAPOPTIONS);
		hl2_missingtint = cvarfuncs->GetNVFDG("hl2_missingtint", "1", 0, "Faces with a missing texture. 1 flat average color, 0 checkered pattern. Applies on next map load.", MAPOPTIONS);
		hl2_missinggrid = cvarfuncs->GetNVFDG("hl2_missinggrid", "32", 0, "Size in map units of each square of the missing-texture checker. 0 scales with the texture. Next map load.", MAPOPTIONS);
		hl2_missingpattern = cvarfuncs->GetNVFDG("hl2_missingpattern", "1", 0, "Adds bricks, wood or similar texture detail to flat missing-texture colors. 0 off, 1 on. Next map load.", MAPOPTIONS);
		hl2_missingpattern_size = cvarfuncs->GetNVFDG("hl2_missingpattern_size", "256", 0, "Size in map units of one tile of the missing-texture detail pattern. Applies on next map load.", MAPOPTIONS);
		hl2_skinfallback = cvarfuncs->GetNVFDG("hl2_skinfallback", "1", CVAR_SHADERSYSTEM, "A model skin with missing textures uses another skin instead. 0 off, 1 on.", MAPOPTIONS);
		hl2_translucent = cvarfuncs->GetNVFDG("hl2_translucent", "1", CVAR_SHADERSYSTEM, "$translucent world materials (windows, grates, railings).\n0: draw them OPAQUE -- they keep their texture and lightmap but stop being sorted, which is what they actually cost on a map with a lot of glazing.\n1: as the material author wrote them (default).", MAPOPTIONS);
		hl2_decallit = cvarfuncs->GetNVFDG("hl2_decallit", "1", CVAR_SHADERSYSTEM, "Lights decals painted on walls like the wall. 0 draws them as flat rectangles, 1 lit correctly.", MAPOPTIONS);
		hl2_vmtkeys = cvarfuncs->GetNVFDG("hl2_vmtkeys", "0", 0, "Debug: how many unsupported material settings get printed. 0 none, 1 once each, 2 every time.", MAPOPTIONS);
		cmdfuncs->AddCommand("vmt_keys", Mat_VMT_KeyCensus_f, "Lists the .vmt keys the current map used that this build does not implement, split into real Source shader parameters and names Source does not declare either (material-proxy variables, engine-branch extensions, typos). See hl2_vmtkeys.");
		hl2_emissive = cvarfuncs->GetNVFDG("hl2_emissive", "1", CVAR_SHADERSYSTEM, "Draws glowing animated surfaces some maps use. 0 off, 1 on.", MAPOPTIONS);
		hl2_seamless = cvarfuncs->GetNVFDG("hl2_seamless", "1", CVAR_SHADERSYSTEM, "Textures that wrap over terrain without stretching or seams. 0 off, 1 on.", MAPOPTIONS);
		hl2_bumpmap2 = cvarfuncs->GetNVFDG("hl2_bumpmap2", "1", CVAR_SHADERSYSTEM, "Blends the second bump map on blended terrain. 0 off, 1 on. Only reflective surfaces look different.", MAPOPTIONS);

		/*
		FTESurf Build 13: the on/off switches, so a feature's cost can be
		measured instead of argued about.  CVAR_SHADERSYSTEM as of Patch 161 --
		they change the generated shader text, and that flag means "changing
		this invalidates every shader", so they now apply on the next frame
		rather than on the next map load.  See the note above hl2_water.
		*/
		/*
		FTESurf Patch 174: default 0.55 -> 1.

		0.55 was chosen against water, where the $fogend curve lands high (0.35
		to 0.90) and needed pulling back.  Glass shares the multiplier and starts
		from a 0.25 fallback, so the same number took panes down to 0.14 -- an
		empty frame rather than a window.  1 is "whatever the material asked
		for", which is the only default that does not silently second-guess every
		VMT in the map; hl2_dither_force is the knob for overriding them all
		deliberately, and it does it by replacement rather than by scaling.
		*/
		hl2_dither_alpha = cvarfuncs->GetNVFDG("hl2_dither_alpha", "1", CVAR_SHADERSYSTEM, "Coverage MULTIPLIER for the dithered water/glass modes (hl2_water 3, hl2_refract 2), applied to each material's own derived coverage. Lower = more see-through. 1 (default) is the material's own value untouched. Because it scales, the faintest surfaces stay the faintest -- see hl2_dither_force to give every dithered surface the same coverage instead.", MAPOPTIONS);
		hl2_dither_force = cvarfuncs->GetNVFDG("hl2_dither_force", "0", CVAR_SHADERSYSTEM, "One coverage for EVERY dithered surface (hl2_water 3, hl2_refract 2), replacing the per-material derivation rather than scaling it.\n0: off -- each material keeps its own coverage, scaled by hl2_dither_alpha (default).\n0.03 to 1: that coverage, on all of them. Use this when a map's own $alpha values leave panes too faint to see.", MAPOPTIONS);
		hl2_bumpmap = cvarfuncs->GetNVFDG("hl2_bumpmap", "1", CVAR_SHADERSYSTEM, "Load $bumpmap/$normalmap from Source materials.\n0: no normal maps -- flat lighting, and it also drops the per-pixel work that reads them.\n1: normal (default).", MAPOPTIONS);
		hl2_envmap = cvarfuncs->GetNVFDG("hl2_envmap", "1", CVAR_SHADERSYSTEM, "Source $envmap reflections on world and model materials, INCLUDING named skybox cubemaps.\n0: no reflections at all; env-mapped surfaces draw as plain diffuse+lightmap.\n1: normal (default). See also hl2_cubemaps, which leaves the shader path alone and only controls the map's own baked env_cubemaps.", MAPOPTIONS);
		//FTESurf Patch 268 B: the literal env_cubemap sentinel, and the Source-parity
		//bits for the envmap term.  Both owned by mat_vmt.c, registered here with the
		//rest.  SHADERSYSTEM because both decide what gets COMPILED into the material.
		hl2_envcubemap = cvarfuncs->GetNVFDG("hl2_envcubemap", "0", CVAR_SHADERSYSTEM, "$envmap env_cubemap on models and unpatched brush faces reflects the map's nearest baked cubemap.\n0: today -- such a material reflects nothing UNLESS it also carries $envmapmask, which is the one spelling that already worked.\n1: on. Regenerates materials, so use r_envcubemap for a live A/B on a loaded map.", MAPOPTIONS);
		hl2_envmap_source = cvarfuncs->GetNVFDG("hl2_envmap_source", "0", CVAR_SHADERSYSTEM, "Source parity for the envmap term, a bitmask; 0 = today's arithmetic.\n1: Source's mask rules -- no mask key means FULL strength rather than 1-alpha, only $basealphaenvmapmask is inverted, and both it and $envmapmask are ignored on a bumped VertexLitGeneric as Source's own helper does.\n2: $envmapcontrast (parsed and discarded before now) plus Source's tint->contrast->saturation order; this also hands WorldVertexTransition its $envmaptint/$envmapsaturation, which that shader has never applied at all.\n4: VertexLitGeneric adds the reflection AFTER lighting, so a dark prop no longer dims its own reflection.", MAPOPTIONS);
		//FTESurf Patch 268 C: per-pixel ambient-cube relief on bumped props, and its two
		//companions.  hl2_cubelight and hl2_bumpgreenfix are mat_vmt.c's and SHADERSYSTEM,
		//because they decide what is compiled; hl2_lt_dirsign is this file's, and a plain
		//cvar, because it only changes a cached light direction (see VBSP_PrepareFrame).
		hl2_cubelight = cvarfuncs->GetNVFDG("hl2_cubelight", "1", CVAR_SHADERSYSTEM, "Bumpy relief lighting on Source props. 0 flat, 1 on. Reloads materials; use r_cubelight to test live.", MAPOPTIONS);
		hl2_bumpgreenfix = cvarfuncs->GetNVFDG("hl2_bumpgreenfix", "0", CVAR_SHADERSYSTEM, "Debug: flips bump map relief direction on props. 0 as before, 1 as Source does.", MAPOPTIONS);
		hl2_lt_dirsign = cvarfuncs->GetNVFDG("hl2_lt_dirsign", "0", 0, "Direction of the model light derived from the leaf ambient cube.\n0: today -- from unsigned face deviations, which points AWAY from a single bright face and drops the sign of a symmetric pair.\n1: the signed luminance difference of each opposing face pair, pointing toward the light. Visible only on props with no .vhv bake, and on models that are not static props.", MAPOPTIONS);
		//FTESurf Patch 296.  REGISTERED HERE AS WELL AS LAZILY IN THE LOADER, for the
		//reason the essay below (:10261-10281) gives for the other four: the loader's
		//own GetNVFDG does not run until the first prop of the first map is read, so
		//until then the name does not exist, the menu's cvar() reads 0, and cvarlist
		//cannot show it.  hl2_lt_face is the standing example of getting this wrong.
		//GetNVFDG returns an existing cvar rather than minting a duplicate, so the two
		//registrations are the same cvar and the defaults must agree -- so if you change
		//one of the three below, change the copy in VBSP_LoadPropBakedLight with it.
		cvarfuncs->GetNVFDG("hl2_lt_vhv12", "1", 0, "Reads the newer baked prop lighting some maps use. 0 those props lose it, 1 on.", MAPOPTIONS);
		//FTESurf Patch 296: the decode curve, and the directional fraction for a
		//baked prop.  Same two-site rule as above.
		cvarfuncs->GetNVFDG("hl2_lt_baked_curve", "1", 0, "Which curve decodes VRAD's baked static prop lighting.\n0: sRGB -- the pre-Patch-296 behaviour, bit-for-bit.\n1: VRAD's own, pow(b/127.5, 2.2) (default). This is what utils/vrad actually wrote: LinearToVertexLight (public/mathlib/mathlib.h:1410-1428) over a pow(x, 1/2.2) table scaled by overbrightFactor 0.5 (mathlib/color_conversion.cpp:233-261, MathLib_Init at utils/vrad/vrad.cpp:2356). The stored-byte ceiling of 239, measured over every prop of two separate builds of surf_fantasy, is round(255*0.5*4^(1/2.2)) and pins all three terms.\n2: no decode -- mean the stored bytes. Diagnostic only: it puts the level in the same space as the per-vertex multiplier and so measures how far apart the other two hold them.\nRead at load; `map <the same name>` does not reload, so an A/B needs a different map in between or a second process.", MAPOPTIONS);
		hl2_lt_baked_dir = cvarfuncs->GetNVFDG("hl2_lt_baked_dir", "0", 0, "Directional fraction given to a prop lit from its own VRAD .vhv bake, 0 to 1.\n0: today -- the bake is used flat, because VRAD already baked the light's direction into each vertex and re-applying a direction over it would shade it twice (default).\n1 (or any fraction): split that much of the level into a max(0,N.L) term along the leaf ambient cube's dominant direction, which gives a nearly-uniform bake some silhouette.\nNOTE: this is per-VERTEX against the geometric normal, so it can never produce relief on a bumpmapped prop -- hl2_cubelight is the knob for that. And at any non-zero value hl2_lt_dirsign 1 becomes a prerequisite, or it lights the wrong side.", MAPOPTIONS);

		//FTESurf Patch 263: WindowImposter, Source's fake-second-skybox shader. See the arm in mat_vmt.c.
		hl2_imposter = cvarfuncs->GetNVFDG("hl2_imposter", "1", CVAR_SHADERSYSTEM, "Source's WindowImposter shader -- a brush that draws a cubemap by VIEW DIRECTION, used to fake a second skybox in one room (155 materials across 59 maps).\n0: draw them nodraw, so whatever is behind shows through -- on a fake-sky slab that is the map's real sky.\n1: opaque, writing depth (default): a fading func_lod reaching past bhop_ceaseless's fake sky is cut by it.\n2: as Source, blended with no depth writes and drawn ahead of other blended surfaces, so that cut goes, but particles and blended faces behind an imposter show through it.", MAPOPTIONS);
		//FTESurf: UnlitTwoTexture's second layer and its material proxies. See the arm in mat_vmt.c.
		cvarfuncs->GetNVFDG("hl2_fog_alphamul", "0", CVAR_SHADERSYSTEM, "Debug: fog and see-through blending. 0 as Source does, 1 old look with dark buildings in fog.", MAPOPTIONS);

		hl2_twotexture = cvarfuncs->GetNVFDG("hl2_twotexture", "1", CVAR_SHADERSYSTEM, "Source's UnlitTwoTexture shader, which MULTIPLIES two texture layers -- combine shields and force fields, HL2 monitors and displays, fog cards, and five of Momentum's own powerup props (48 materials in the mounted packs).\n0: draw $basetexture alone, which is what this did before the second layer existed -- a still image of one of the two layers.\n1: both layers, with the second one's TextureScroll proxy and the PlayerProximity distance fade and frame ramp compiled into the shader (default).", MAPOPTIONS);

		//FTESurf Patch 286: the flipbook half of the above, switchable on its own
		//so "denser as you approach" can be A/B'd without also losing the second
		//layer -- hl2_twotexture 0 changes three things at once and is the wrong
		//control for this one.
		/*
		FTESurf Patch 288.  READ IN TWO PLACES, on purpose.

		At MAP LOAD it gates generation, so 0 at launch costs nothing at all --
		no LUT textures, no post-process pass, no FBO round trip.  And it is a
		LIVE uniform inside the shader (`!!cvarf hl2_colourcorrection`), so on a
		map that was loaded with it on, 0 / 1 / 0 at a fixed vantage is a
		three-picture A/B with nothing else changing between the frames.  That
		matters here more than usual: `map x` twice does not reload, so an A/B
		that needed a map change would be the kind of measurement this project
		has already recorded getting wrong.

		Fractional values work and are useful -- .5 is "half the grade", which is
		how a wrong LUT is told apart from a right LUT applied too strongly.
		*/
		hl2_colourcorrection = cvarfuncs->GetNVFDG("hl2_colourcorrection", "1", CVAR_SHADERSYSTEM, "Source's color_correction entities -- a 32x32x32 lookup table applied to the whole frame, which is how a Source map's author set its colour.  FTE has never applied any of them, so every graded map in the library has been rendering ungraded.\nOnly the global form is implemented (minfalloff/maxfalloff -1, which is the common idiom); a correction with a real distance falloff, and color_correction_volume entirely, are counted and declined in the map's census line.\n0: no grade, the way every build before this one looked.  Live -- it takes effect on the current frame, and 0 is bit-for-bit the ungraded scene.\n1: apply the map's own grade (default).  Going from 0 to 1 needs a map load if the map was loaded with it off, because the shader is generated then.\nFractional values scale the grade: .5 is half of it.", MAPOPTIONS);
		hl2_underwateroverlay = cvarfuncs->GetNVFDG("hl2_underwateroverlay", "1", 0, "Uses the map's own underwater screen effect. 0 uses the engine's r_waterwarp. Read at map load.", MAPOPTIONS);	//FTESurf Patch 1013

		cvarfuncs->GetNVFDG("hl2_colour_hue", "-999", CVAR_ARCHIVE, "Source scene hue rotation in degrees, after the map's LUT. -999 = map default (light blue on surf_sidistic, original elsewhere); 0 = original hue and saturation. Live; HUD is not graded. Set hl2_colour_hue_strength 0 to disable the hue change.", MAPOPTIONS);
		cvarfuncs->GetNVFDG("hl2_colour_hue_strength", "1", CVAR_ARCHIVE, "Blend strength of the Source hue rotation, clamped 0..1. 0 leaves the authored scene unchanged; 1 applies the full shift.", MAPOPTIONS);
		cvarfuncs->GetNVFDG("hl2_colour_luts", "0", CVAR_NOSAVE, "Active global Source LUT count for the current map (loader output).", MAPOPTIONS);
		cvarfuncs->GetNVFDG("hl2_colour_maphue", "0", CVAR_NOSAVE, "Default hue rotation for the current Source map (loader output).", MAPOPTIONS);
		hl2_additivefog = cvarfuncs->GetNVFDG("hl2_additivefog", "1", CVAR_SHADERSYSTEM, "Fixes glow sprites turning into boxes in fog. 0 off, 1 on.", MAPOPTIONS);
		hl2_unlitprogram = cvarfuncs->GetNVFDG("hl2_unlitprogram", "1", CVAR_SHADERSYSTEM, "Fixes fog on unlit surfaces so it fades by distance. 0 off, 1 on.", MAPOPTIONS);	//FTESurf Patch 1213

		hl2_twoframes = cvarfuncs->GetNVFDG("hl2_twoframes", "1", CVAR_SHADERSYSTEM, "The DISTANCE-DRIVEN FLIPBOOK on an UnlitTwoTexture material.  comshieldwall.vtf is 31 frames and its proxy chain picks one by how far away you are -- frame 0 inside 120 units, frame 30 beyond 270 -- so a combine shield gets DENSER as you approach and not merely brighter.\nOnly materials that point $basetexture and $texture2 at the SAME file can take it (7 of the 48 in the mounted packs), because a 2DArray sampler has to be filled by a pass and only a one-sampler shader has ever worked here; the rest are counted as declined in the map's census line.\n0: draw frame 0, which is the close-up frame and the right one to be stuck on.\n1: sample the frame the distance asks for (default).", MAPOPTIONS);

		/*
		FTESurf Patch 174: the four model-lighting cvars, registered HERE as well
		as where they are read.

		Each of them is created lazily, inside the function that first needs it
		(VBSP_LoadPropBakedLight, VBSP_LeafAmbient, VBSP_ModelLighting), which
		means that until a Source map has been loaded once they do not exist at
		all.  That is invisible from a console -- you would just type the name and
		get a value -- but it is not invisible from a menu: the gfx menu reads
		these with cvar(), and an unregistered name reads 0, so every one of them
		would have shown "Off" on a fresh start and cycled from the wrong place.

		Registering them up front costs four cvars and makes the menu's reading
		of them true at all times.  The lazy calls still stand: GetNVFDG hands
		back the cvar that already exists rather than making a second one, so
		this is one cvar with two registration sites, not a duplicate.

		They carry NO latch flag, and that is correct -- they are read while a map
		loads, so the value changes immediately and the next load is what applies
		it.  The menu marks them * for exactly that reason.
		*/
		cvarfuncs->GetNVFDG("hl2_lt_baked_scale", "2", 0, "Overbright applied to VRAD's baked static prop lighting. 2 is the same factor gl_overbright already gives the world lightmap and which model lighting has never had; 1 is the raw baked value, as VRAD wrote it.", MAPOPTIONS);
		hl2_lt_occlusion = cvarfuncs->GetNVFDG("hl2_lt_occlusion", "1", 0, "Trace local worldlights against opaque world brushes and ray-collidable displacements before lighting models. Independent of movement collision. No prop/mover shadows or sky tracing. Live; 0 restores PVS-only lighting for comparison.", MAPOPTIONS);
		hl2_lt_srcmemo = cvarfuncs->GetNVFDG("hl2_lt_srcmemo", "1", 0, "Reuse exact Source model lighting at identical sample points. 0 off, 1 on, 2 recompute and compare.", MAPOPTIONS);
		hl2_lt_lightwalls = cvarfuncs->GetNVFDG("hl2_lt_lightwalls", "1", 0, "Reject model-light rays through solid world boxes. 0 original traces, 1 on, 2 compare against the original traces.", MAPOPTIONS);
		hl2_lt_vcache = cvarfuncs->GetNVFDG("hl2_lt_vcache", "1", 0, "Saves frames on lighting of moving models. 0 full lighting each time, 1 on, 2 checks accuracy (slow).", MAPOPTIONS);
		hl2_lt_vbudget = cvarfuncs->GetNVFDG("hl2_lt_vbudget", "32", 0, "Debug: lights checked per moving model each time. From 1 to 256. Higher is more accurate but slower.", MAPOPTIONS);
		hl2_lt_blend = cvarfuncs->GetNVFDG("hl2_lt_blend", "1", 0, "Prop lighting from the surrounding area. 1 blends nearby samples like Source, 0 uses the nearest one.", MAPOPTIONS);
		hl2_lt_illumpos = cvarfuncs->GetNVFDG("hl2_lt_illumpos", "1", 0, "Where props with no lighting point are lit from. 1 the model's own light point, 0 its origin.", MAPOPTIONS);
		hl2_lt_min = cvarfuncs->GetNVFDG("hl2_lt_min", "16", 0, "Minimum model ambient base on Source/HL2 maps (0-255). Lift only the base toward neutral grey; never amplify the directional light. Live on unbaked props. 0 = off.", MAPOPTIONS);
		cvarfuncs->GetNVFDG("hl2_lt_scale", "255", 0, "Model-lighting brightness scale, applied after the encode. 255 maps a fully-lit luxel to white.", MAPOPTIONS);
		cvarfuncs->GetNVFDG("hl2_lt_srgb_mag", "1", 0, "sRGB-encode model lighting (0 = plain linear scale by hl2_lt_scale). Source's ambient cube is LINEAR light and needs a gamma encode to be displayed; a multiply is not one.", MAPOPTIONS);
		//FTESurf Patch 302.  A plain cvar, not CVAR_MAPLATCH: the lump is loaded
		//either way and this only decides whether the loaded data is used, which
		//is the same distinction hl2_lt_baked (latched, decides what is READ) and
		//hl2_lt_baked_vc (plain, decides whether it is USED) already draw.  Read
		//in VBSP_LightPointValues and invalidated in VBSP_PrepareFrame, so it is
		//live and A/B-able inside one process.
		//FTESurf Patch 304.  Registered HERE, in VBSP_Init, which runs at plugin
		//load and therefore before any material compiles a program -- so this
		//default is the one vertexlit.glsl's !!cvardf finds already present
		//(gl_shader.c:2291 Cvar_Gets the name and keeps an existing value).  The
		//"=1" on the cvardf line is only the fallback for a build where this
		//plugin never loaded, which is a build with no vertexlit.glsl either.
		hl2_lt_fold = cvarfuncs->GetNVFDG("hl2_lt_fold", "1", 0, "How the leaf ambient cube is folded into the shader's two lighting slots, for static props with no .vhv bake.\n0: the legacy fold -- the flat base is the mean PLUS the deviation toward the light, so a face turned away from every light still receives the bright-side level. Measured 13.6x too bright on tensor2's worst face. This is the falsifier and is bit-for-bit the pre-304 behaviour.\n1: default. The flat base is the level on the face turned AWAY from the dominant direction, the directional half is the difference to the face turned toward it, and vertexlit.glsl ramps between them with a HALF-lambert, as Source does on models. Mean error over a uniform sphere of normals falls from 1.037 to 0.283 stops on tensor2, and from 0.463 to 0.230 over 200 real leaf cubes.\n0/1 ONLY -- the value is compiled into the shader as a preprocessor constant, and a fraction would emit a float literal into an #if.", MAPOPTIONS);
		hl2_lt_workers = cvarfuncs->GetNVFDG("hl2_lt_workers", "1", 0, "Trace the map's lights to its props on every core at map start. 0: on one.", "");
		hl2_lt_prewarm = cvarfuncs->GetNVFDG("hl2_lt_prewarm", "3000", 0, "Milliseconds spent on prop lighting at map start so props do not hitch later. 0 off.", "");
		cmdfuncs->AddCommand("hl2_lt_prewarm_info", VBSP_PropLightWarmInfo_f, "FTESurf Patch 1364: what the last hl2_lt_prewarm pass solved.");
		hl2_lt_reusecube = cvarfuncs->GetNVFDG("hl2_lt_reusecube", "1", 0, "Reuse the exact unbaked static-prop lighting cube instead of tracing it twice. 0 keeps the original two queries. Dynamic/approximate, baked and other lighting functions retain their original paths.", "");
		hl2_lt_sun = cvarfuncs->GetNVFDG("hl2_lt_sun", "1", 0, "Models with no baked lighting get sun light where open to sky. 0 off, 1 on.", MAPOPTIONS);
		hl2_lt_strata_fill = cvarfuncs->GetNVFDG("hl2_lt_strata_fill", "0.0001", CVAR_MAPLATCH, "Brightness of big fill lights baked into newer maps instead of drawn live. 0 never baked.", MAPOPTIONS);
		hl2_lt_strata_fillsat = cvarfuncs->GetNVFDG("hl2_lt_strata_fillsat", "0.3", CVAR_MAPLATCH, "Color strength of baked fill light. From 0 (grey) to 1 (full color).", MAPOPTIONS);
		hl2_lt_strata_fillmax = cvarfuncs->GetNVFDG("hl2_lt_strata_fillmax", "0.25", CVAR_MAPLATCH, "Limits how bright baked fill light can get. Lower is softer.", MAPOPTIONS);
		cvarfuncs->GetNVFDG("hl2_lt_strata_baked", "0", 0, "Set by the game; leave it alone. Counts fill lights baked on this map.", MAPOPTIONS);
		hl2_lt_strata_ambient = cvarfuncs->GetNVFDG("hl2_lt_strata_ambient", "0.02", CVAR_MAPLATCH, "Extra even light on newer maps whose baked lighting is black. Higher is brighter.", MAPOPTIONS);
		hl2_lt_strata_ambientpx = cvarfuncs->GetNVFDG("hl2_lt_strata_ambientpx", "0.08", CVAR_MAPLATCH, "Same as hl2_lt_strata_ambient, but when fill lights are drawn live. Higher is brighter.", MAPOPTIONS);
		hl2_lt_worldlight = cvarfuncs->GetNVFDG("hl2_lt_worldlight", "1", 0, "Models with no baked lighting also get light from map lights. 0 ambient only (dim), 1 on.", MAPOPTIONS);
		//FTESurf Patch 308.  Registered here, beside the term it feeds, and NOT
		//latched: VBSP_LoadWorldLights reads it once per map load, so changing it
		//needs a map change to take effect and the description has to say so.
		cvarfuncs->GetNVFDG("hl2_bspversion", "0", 0, "Set by the game; leave it alone. Remembers the loaded map's file version.", MAPOPTIONS);
		hl2_lt_wlv25 = cvarfuncs->GetNVFDG("hl2_lt_wlv25", "0", 0, "Newer maps: 1 lights models only by ambient and sun, 0 also by map lights. Read at map load.", MAPOPTIONS);
		hl2_lt_wlv2 = cvarfuncs->GetNVFDG("hl2_lt_wlv2", "1", 0, "Lets models on some newer maps get light from fixed map lights and the sun. 0 off, 1 on. Map load.", MAPOPTIONS);
		hl2_lt_wl21 = cvarfuncs->GetNVFDG("hl2_lt_wl21", "1", 0, "Lets models on some newer maps get light from map lights. 0 off, 1 on. Read at map load.", MAPOPTIONS);

		/*
		FTESurf Patch 174: the load result, published for the HUD.

		Written by Mod_LoadVBSP at the end of every map load and read by CSQC.
		NOSAVE because it is an observation about the map you are in, not a
		setting -- writing it into ftesurf.cfg would put a stale banner on screen
		on the next launch before any map had loaded.
		*/
		cvarfuncs->GetNVFDG("hl2_unresolved", "0", CVAR_NOSAVE, "How many materials the map that is loaded failed to resolve. Set by the loader; see the console for the list and the fs_load line that fixes it.", MAPOPTIONS);
		cvarfuncs->GetNVFDG("hl2_unresolved_list", "", CVAR_NOSAVE, "Set by the game; leave it alone. Lists up to ten missing visible materials for the missing-content note.", MAPOPTIONS);
		cvarfuncs->GetNVFDG("hl2_unresolved_first", "", CVAR_NOSAVE, "The first material the loaded map failed to resolve, as a hint at which asset pack it wants.", MAPOPTIONS);
		//FTESurf Patch 233: ...and how many of them are on a face or a prop rather than only
		//in the texdata string table.  The HUD banner draws on THIS, not on the raw count.
		cvarfuncs->GetNVFDG("hl2_sprpmiss", "", CVAR_NOSAVE|CVAR_NOSET, "Set by the game; leave it alone. Lists solid props whose model files you are missing.", MAPOPTIONS);
		cvarfuncs->GetNVFDG("hl2_unresolved_visible", "0", CVAR_NOSAVE, "Set by the game; leave it alone. Counts missing materials you can actually see on this map.", MAPOPTIONS);

		/*
		FTESurf Patch 254: the loaded map's underwater fog, read out of the first
		Water material's $fogcolor/$fogstart/$fogend.  Outputs, not settings --
		the gamecode reads them at map load and emits `waterfog`.  Empty/0 means
		the map has no water material that declares fog, and the gamecode then
		leaves FOGTYPE_WATER alone.
		*/
		cvarfuncs->GetNVFDG("hl2_waterfog", "", CVAR_NOSAVE, "The loaded map's underwater fog colour as \"r g b\" in 0..1, taken from the first Water material's $fogcolor. Empty if no water material declares one. Set by the loader; read by the gamecode, which turns it into the engine's `waterfog`.", MAPOPTIONS);
		cvarfuncs->GetNVFDG("hl2_waterfog_start", "0", CVAR_NOSAVE, "The loaded map's underwater fog start distance ($fogstart on the same Water material as hl2_waterfog).", MAPOPTIONS);
		cvarfuncs->GetNVFDG("hl2_waterfog_end", "0", CVAR_NOSAVE, "The loaded map's underwater fog end distance ($fogend on the same Water material as hl2_waterfog) -- how far you can see while submerged.", MAPOPTIONS);

		//FTESurf Patch 231: and the list the warning is too short to print.
		if (cmdfuncs)
		{
			cmdfuncs->AddCommand("hl2_missing", VBSP_Missing_f, "Use hl2_missing map for load-time materials only, or hl2_missing for all missing or unparseable VMT files, plus unsupported shader fallbacks observed since world load, including streamed props. Unsupported classes need renderer support, not asset-pack mounts. This is not a complete sampled-image census; r_imagelist lists image load failures.");
			cmdfuncs->AddCommand("detail_census", VBSP_DetailCensus_f, "ftesurf (P1038): the map's detail-prop cells and what the last frame did with them -- drawn, or dropped by distance, PVS or frustum, or not loaded yet.");
			cmdfuncs->AddCommand("prop_census", VBSP_PropCensus_f, "ftesurf (P257): what the last frame did with the map's static props -- how many drew, and how many each cull dropped. `prop_census <index>` or `prop_census <part of a model name>` reports one prop's verdict together with the fade, PVS and lighting state behind it. Use it when something is solid but not drawn.");
			cmdfuncs->AddCommand("hl2_lightprobe", VBSP_LightProbe_f, "Report local direct lights, world occlusion and the six-face direct cube at x y z (linear RGB). No player data or scene changes.");
			cmdfuncs->AddCommand("vbsp_pvsstat", VBSP_PvsStat_f, "ftesurf (P273): how many entity visibility tests ran since the last call, how many of those fell back to the whole-tree headnode descent, and how many nodes that descent touched. sv_perfdump says the visibility test is ~98% of the server's cost on a big Source map; this says whether the tree descent is why.");
		}

		//The engine already owns r_texdiag; GetNVFDG hands back the existing cvar
		//rather than making a second one, so this is a pointer to it and not a copy.
		hl2_texdiag = cvarfuncs->GetNVFDG("r_texdiag", "0", 0, "Per-texture load diagnostic.", MAPOPTIONS);
		map_noareas = cvarfuncs->GetNVFDG("map_noareas", "0", 0, "Ignore areaportals.", MAPOPTIONS);
		map_autoopenportals = cvarfuncs->GetNVFDG("map_autoopenportals", "0", CVAR_RENDERERLATCH, "When set to 1, force-opens all area portals. Normally these start closed and are opened by doors when they move, but this requires the gamecode to signal this.", MAPOPTIONS);
		hl2_contents_remap = cvarfuncs->GetNVFDG("hl2_contents_remap",
			"/*solid*/SOLID "
			"/*window*/WINDOW "
			"/*aux*/Q2AUX "
			"/*grate*/CLIP "		//would otherwise be LAVA
			"/*slime*/SLIME "
			"/*water*/WATER "
			"/*mist*/Q2MIST "
			"/*opaque*/7 "
			"/*testfogvolume*/8 "
			"/*??*/9 "
			"/*??*/10 "
			"/*team1*/11 "
			"/*team2*/12 "
			"/*ignorenodrawopaque*/13 "
			"/*movable*/-1 "	//would otherwise be LADDER
			"/*areaportal*/Q2AREAPORTAL "
			"/*playerclip*/PLAYERCLIP "
			"/*monsterclip*/MONSTERCLIP "
			"/*current_0*/Q2CURRENT_0 "
			"/*current_90*/Q2CURRENT_90 "
			"/*current_180*/Q2CURRENT_180 "
			"/*current_270*/Q2CURRENT_270 "
			"/*current_up*/Q2CURRENT_UP "
			"/*current_down*/Q2CURRENT_DOWN "
			"/*origin*/Q2ORIGIN "
			"/*monster*/BODY "
			"/*deadmonster*/CORPSE "
			"/*detail*/DETAIL "
			"/*translucent*/Q2TRANSLUCENT "
			"/*ladder*/LADDER "	//would otherwise be Q2LADDER
			"/*hitbox*/30 "
			"/*??*/SKY"
			/*
			FTESurf Patch 223: CVAR_RENDERERLATCH -> CVAR_MAPLATCH.  Its only
			read is at BSP load (:506), so it was demanding a vid_reload for
			something a map reload settles -- the same mismatch between flag and
			read site that hl2_favour_ldr and hl2_displacement_scale had.  No
			cheat bit on this one, so there is no trade-off to weigh.
			*/
			,CVAR_MAPLATCH, "Specifies a table for hl2->internal contentbits (one entry for each source bit).", MAPOPTIONS);

		return true;
	}
	return false;
}
