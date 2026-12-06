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
// gl_warp.c -- sky and water polygons

#include "quakedef.h"
#ifdef HAVE_CLIENT
#include "glquake.h"
#include "shader.h"
#include <ctype.h>

static void R_CalcSkyChainBounds (batch_t *s);
static void GL_DrawSkySphere (batch_t *fa, shader_t *shader);
static void GL_SkyForceDepth(batch_t *fa);
static void GL_DrawSkyBox (texid_t *texnums, const float *tscale, batch_t *s);
static void GL_DrawSkyBoxFull (batch_t *s, texid_t *texnums, const float *tscale, shader_t *shader);

static void GL_DrawSkyGrid (texnums_t *tex);

static void QDECL R_SkyBox_Changed (struct cvar_s *var, char *oldvalue);

cvar_t r_fastsky							= CVARF ("r_fastsky", "0",	CVAR_ARCHIVE);
static cvar_t r_fastskycolour						= CVARF ("r_fastskycolour", "0",	CVAR_RENDERERCALLBACK|CVAR_SHADERSYSTEM);
static cvar_t gl_skyboxdist						= CVARD  ("gl_skyboxdist", "0", "The distance of the skybox. If 0, the engine will determine it based upon the far clip plane distance.");	//0 = guess.
static cvar_t r_skycloudalpha						= CVARFD ("r_skycloudalpha", "1", CVAR_RENDERERLATCH, "Controls how opaque the front layer of legacy scrolling skies should be.");
//FTESurf Patch 1683: no CVAR_SHADERSYSTEM on either sky name: R_SkyBox_Changed reloads the sky itself, and the flag
//re-parsed every shader on each change (the Settings sky switch hitched the menu, a map or not).
cvar_t r_skyboxname							= CVARFC ("r_skybox", "", CVAR_RENDERERCALLBACK, R_SkyBox_Changed);
/*
FTESurf Patch 211: a sky for a map that declares none.

Measured on surf_colin_blaster_69000 (VBSP v25): its worldspawn has NO `skyname`
key at all, its 34 texture names contain exactly one sky string
(TOOLS/TOOLSSKYBOX2D), and the only sky asset in its 80-entry pakfile is its own
materials/tools/toolsskybox2d.{vmt,vtf} -- an UnlitGeneric %compile2Dsky with a
flat 256x256 image and no cubemap.  The faces ARE sky faces (mod_vbsp.c maps
TIHL2_SKYBOX -> TI_SKY -> SURF_DRAWSKY), but with no name R_SetSky leaves
`forcedsky` NULL and R_DrawSkyChain falls through to the surface's own shader --
so one flat picture ends up on all six faces, and the top is where that reads as
obviously wrong.  Reported as "the top uses a side sky texture as the top", which
is the right observation about the wrong cause: every face is the same picture.

Censused over the 1084 installed cstrike maps: 1074 declare a skyname, 10 do not.
So this is inert on 99% of the library, and it fills a HOLE rather than
overriding anything -- r_skybox still wins over both, which is the ordering
below and is the whole design.  Empty by default so nothing outside FTESurf's
own cfg changes.
*/
cvar_t r_skybox_default						= CVARFCD("r_skybox_default", "", CVAR_ARCHIVE | CVAR_RENDERERCALLBACK, R_SkyBox_Changed, "Skybox to use on a map that declares no sky of its own, or whose sky is missing (a Half-Life map tries Half-Life's desert first). Empty (the default) leaves a map that declares none drawing whatever its own sky surfaces carry. r_skybox overrides this, and also overrides a map that DOES declare a sky.");
cvar_t r_skybox_orientation					= CVARFD ("r_glsl_skybox_orientation", "0 0 0 0", CVAR_SHADERSYSTEM, "Defines the axis around which skyboxes will rotate (the first three values). The fourth value defines the speed the skybox rotates at, in degrees per second.");
cvar_t r_skybox_autorotate					= CVARFD ("r_glsl_skybox_autorotate", "1", CVAR_SHADERSYSTEM, "Defines the axis around which skyboxes will rotate (the first three values). The fourth value defines the speed the skybox rotates at, in degrees per second.");
cvar_t r_skyfog								= CVARD  ("r_skyfog", "0.5", "This controls an alpha-blend value for fog on skyboxes, cumulative with regular fog alpha.");
//nettest Patch 126.  Reported on They Hunger: func_ brush entities from elsewhere
//in the map are visible THROUGH the sky.  The comment further down this file
//names that exact symptom - "this can result in rooms behind the sky surfaces
//being visible" - and the guard against it is GL_SkyForceDepth.
//
//But the GLSL sky path never reaches it.  When the sky shader carries a program
//(which is the normal case on a modern build), R_DrawSkyChain returns false to
//mean "draw it as an ordinary batch" and returns from ABOVE the masking call at
//the bottom of the function.  Only the legacy skydome/skybox/skygrid paths get
//masked.  World geometry is still hidden by the BSP's own PVS, which is why the
//leak shows up as entities and never as walls.
//
/*
Default 1, because on a Quake or Half-Life BSP the mask is what the engine
already intends (SKYMUSTBEMASKED is true for both).  Set to 0 to get the old
behaviour back if a map turns out to depend on seeing through its own sky.

FTESurf Patch 296: DEFAULT 1 -> 2, ON A SOURCE MAP'S EVIDENCE.

Reported as "I render a bunch of random crap out the windows, and on CS:S and
Momentum I see nothing there" on surf_fantasy, and confirmed on screen by the
reporter: 2 removes it.  What is showing through is not a 3D skybox -- that map
has NO sky_camera at all, in either the Momentum or the CS:S build, so there is
nothing behind its sky in any engine.  It is main-map geometry drawn over sky
pixels that carry no depth, which is exactly the failure the 1 arm accepts.

THIS IS A SOURCE-ONLY CHANGE BY CONSTRUCTION, not by intent.  The value is
tested in exactly ONE place, the fg_new branch of R_SkyMaskWantedForGame below:
fg_quake3 returns before it and Quake/Quake2/Half-Life return true after it
regardless.  So 1 and 2 are behaviourally identical on every game except
Source/Doom3/CoD, and no Quake-family map can move by a pixel.

Two notes further down this file argue the other way and are the reason 1 was
chosen originally -- masking can slice a prop that intersects a sky brush, and
under RDF_SKIPSKY it can depth-reject the world behind one.  Both are real; both
were weighed against a fault the reporter can see from spawn on a map he plays,
and 1 remains one word away.

FTESurf Patch 1698: DEFAULT 2 -> 1.  Source draws a sky face as a hole (Patch 990), so
anything in the PVS behind it draws, and the mask had become a distance cut: Patch 990's
scale writes it at 2x the face's distance, so it hid more the nearer the face (Lex:
"stuff in the skybox will get culled out the closer I get to it").  What Patch 296 hid
is culled by the PVS now: displacement records (1626), static props (1235), unvised
maps by area (1271).  Quake/Half-Life keep the mask; the 3D sky room keeps its own.
2 no longer masks a Source map (Lex: "a broken implementation of what I wanted").
*/
cvar_t r_sky_forcedepth						= CVARFD ("r_sky_forcedepth", "1", CVAR_ARCHIVE, "Write correct depth for sky surfaces even when the sky is drawn by a GLSL program. Stops entities in other parts of the map showing through the skybox.\n0: never mask (the pre-Patch-126 behaviour).\n1: auto (default) -- mask on Quake/Quake2/Half-Life; on Source/Doom3/CoD the sky is a hole, as their renderers draw it, so whatever the PVS admits behind it is drawn.\n2 masked a Source map's sky at r_sky_forcedepth_scale times the face's distance, hiding more the nearer you were (the default from Patch 296 to 1697); removed by Patch 1698, it now means 1.");
//FTESurf Patch 768: monolith B4's WindowImposter slab sits a few units in front of its sky brush,
//and at some angles that is under one depth step, so the mask won and the real sky showed through.
cvar_t r_sky_forcedepth_push				= CVARFD ("r_sky_forcedepth_push", "4", CVAR_ARCHIVE,"Pushes r_sky_forcedepth's sky mask this many depth steps away from the eye, so a surface just in front of a sky brush still beats it; the level far behind the sky stays masked. GL only, and only where the sky itself writes no depth (e.g. Source/Half-Life maps with a skyname). 0: the mask is written at the brush, as before Patch 768.");

//Patch 990: Source draws a sky face as a hole, so a prop poking through one is still drawn
//(bhop_ceaseless's spawn roof rises 100 units past its sky ceiling). The mask keeps hiding what is
//far behind the sky (Patch 296) but is written this many times farther from the eye than the face.
cvar_t r_sky_forcedepth_scale				= CVARFD ("r_sky_forcedepth_scale", "2", CVAR_ARCHIVE, "Writes r_sky_forcedepth's sky mask this many times farther from the eye than the sky surface, on the same pixels, so a model poking through a sky brush (as Source draws it) is not cut off while the level far behind the sky stays hidden. Source maps only: since Patch 1698 the one mask written there is the 3D sky room's own sky. 1: the mask is written at the sky surface, as before Patch 990.");

static shader_t *forcedsky;
static shader_t *skyboxface;
static shader_t *skygridface;


//=========================================================

//called on video shutdown to reset internal state
void R_SkyShutdown(void)
{
	skyboxface = NULL;
	skygridface = NULL;
	forcedsky = NULL;
}

//lets the backend know which fallback envmap it can use.
texid_t R_GetDefaultEnvmap(void)
{
	if (*r_refdef.nearenvmap.texname)
		return Image_GetTexture(r_refdef.nearenvmap.texname, NULL, IF_TEXTYPE_CUBE, NULL, NULL, 0, 0, TF_INVALID);

	if (forcedsky && TEXLOADED(forcedsky->defaulttextures->reflectcube))
		return forcedsky->defaulttextures->reflectcube;

	return r_nulltex;
}

/*
FTESurf Patch 1548: Shader_TouchTextures marks a shader's pass and default images, not a skyparms
box's faces. A sky shader kept from an earlier map (r_skybox_default, reused when a second map's own
sky was missing too) then had its faces freed by Image_Purge and drew the missing image across the
sky: surf_utopia then bhop_eazy without CS:S, 270k magenta pixels. Only the sky in use, so the faces
of every sky visited this session are not all kept.
*/
void R_TouchForcedSky(void)
{
	int i;
	if (!forcedsky || !forcedsky->skydome)
		return;
	for (i = 0; i < 6; i++)
	{
		if (forcedsky->skydome->farbox_textures[i])
			forcedsky->skydome->farbox_textures[i]->regsequence = r_regsequence;
		if (forcedsky->skydome->nearbox_textures[i])
			forcedsky->skydome->nearbox_textures[i]->regsequence = r_regsequence;
	}
}

static void R_LoadSky(const char *sky);
/*FTESurf Patch 2207: skies went missing a few maps into a session (GL drew the missing image, Vulkan black): a sky shader
  registered for an earlier map is found again by R_RegisterShader, but Image_Purge unloaded its faces when a map in
  between did not use it (P1548 keeps only the sky in use). The faces are still the same image_t, so the "even one face"
  test passed, and nothing loaded them again. Image_GetTexture reloads an unloaded image in place.
  Repro: surf_rampbug (sky_day01_01), surf_sketchy, then surfcatch_collision (its missing GoldSrc sky falls through to
  sky_day01_01).*/
static void R_ReloadSkyFaces(shader_t *s)
{
	int i, j;
	if (!s || !s->skydome)
		return;
	for (i = 0; i < 6; i++)
		for (j = 0; j < 2; j++)
		{
			texid_t t = j ? s->skydome->nearbox_textures[i] : s->skydome->farbox_textures[i];
			if (!t || t->status != TEX_NOTLOADED || !*t->ident)
				continue;
			t = Image_GetTexture(t->ident, t->subpath, t->flags | IF_LOADNOW, NULL, NULL, 0, 0, TF_INVALID);
			if (t && t->status == TEX_LOADING)
				COM_WorkerPartialSync(t, &t->status, TEX_LOADING);
		}
}
//no forced sky, or a six-face one where every face is missing (Shader_ParseSkySides fills
//each with r_blackimage, so the "even one face" test in R_LoadSky keeps it)
static qboolean R_ForcedSkyEmpty(void)
{
	extern texid_t missing_texture, r_blackimage;
	int i;
	if (!forcedsky)
		return true;
	if (!forcedsky->skydome)
		return false;	//an equirect or cubemap image loaded
	for (i = 0; i < 6; i++)
		if (forcedsky->skydome->farbox_textures[i] != missing_texture && forcedsky->skydome->farbox_textures[i] != r_blackimage)
			return false;
	return true;
}
void R_SetSky(const char *sky)
{
	extern cvar_t r_skyboxname;
	qboolean mapsky;
	if (sky)
		Q_strncpyz(cl.skyname, sky, sizeof(cl.skyname));
	else
		sky = cl.skyname;
	if (qrenderer <= QR_NONE)
		return;	//not ready yet...
	mapsky = !*r_skyboxname.string && *sky;
	if (*r_skyboxname.string)	//override it with the user's preference
		sky = r_skyboxname.string;
	else if (!*sky)				//FTESurf Patch 211: the map declared none -- fill the hole
		sky = r_skybox_default.string;

	R_LoadSky(sky);
	//FTESurf Patch 1695: a GoldSrc map's missing custom sky (333 of P1669's 1,308) draws Half-Life's stock sky first.
	if (R_ForcedSkyEmpty() && mapsky && cl.worldmodel && cl.worldmodel->fromgame == fg_halflife && Q_strcasecmp(sky, "desert"))
	{
		Con_DPrintf("sky %s: no face found; drawing desert\n", sky);
		R_LoadSky("desert");
	}
	//FTESurf Patch 1191: a declared sky with not one face found (surf_utopia's TF2 sky
	//without TF2) gets the same fill as a map that declares none.
	if (R_ForcedSkyEmpty() && mapsky && *r_skybox_default.string && Q_strcasecmp(sky, r_skybox_default.string))
	{
		Con_DPrintf("sky %s: no face found; drawing r_skybox_default %s\n", sky, r_skybox_default.string);
		R_LoadSky(r_skybox_default.string);
	}
	//FTESurf Patch 1627: r_skybox_default (sky_cape_hill) is loose files in Momentum's folder only; without them a map
	//naming no sky (surf_colin_blaster_69000) drew six black faces. HL2's stock sky is in every HL2 and Momentum mount.
	if (R_ForcedSkyEmpty() && *sky && Q_strcasecmp(sky, "sky_day01_01") && !*r_skyboxname.string)
	{
		Con_DPrintf("sky %s: no face found; drawing sky_day01_01\n", sky);
		R_LoadSky("sky_day01_01");
	}
	//P1695: the game's own sky (gfx/env/wos_day*.jpg), for an install with none of the above.
	if (R_ForcedSkyEmpty() && *sky && Q_strcasecmp(sky, "wos_day") && !*r_skyboxname.string)
	{
		Con_DPrintf("sky %s: no face found; drawing wos_day\n", sky);
		R_LoadSky("wos_day");
	}
}
static void R_LoadSky(const char *sky)
{
	int i;
	const char *shadername;

	shadername = va("skybox_%s", sky);
	if (!forcedsky || strcmp(shadername, forcedsky->name))
	{
		texnums_t tex;
		forcedsky = NULL;	//fall back to regular skies if forcing fails.

		if (!*sky)
			return; //no need to do anything

		memset(&tex, 0, sizeof(tex));

		tex.base = R_LoadHiResTexture(sky, "env:gfx/env", IF_LOADNOW|IF_NOMIPMAP);
		if (tex.base && tex.base->status == TEX_LOADING)
			COM_WorkerPartialSync(tex.base, &tex.base->status, TEX_LOADING);
		if (tex.base->width && TEXLOADED(tex.base))
		{
			forcedsky = R_RegisterShader(shadername, 0,
				"{\n"
					"sort sky\n"
					"if $vulkan\n"
						"program vmt/skyequi\n"
					"else\n"
						"program defaultsky#EQUI\n"
					"endif\n"
					"{\n"
						"if !$unmaskedsky\n"	/* Q2/HL require the skybox to not draw over geometry, shouldn't we force it? --eukara */
							"depthwrite\n"
						"endif\n"
						"map \"$diffuse\"\n"
						"tcgen skybox\n"
					"}\n"
					"surfaceparm nodlight\n"
				"surfaceparm sky\n"
				"}");
			R_BuildDefaultTexnums(&tex, forcedsky, IF_WORLDTEX);
			return;
		}

		//if we have cubemaps then we can just go and use a cubemap for our skybox
		if (sh_config.havecubemaps)
		{
			memset(&tex, 0, sizeof(tex));
			tex.reflectcube = R_LoadHiResTexture(sky, "env:gfx/env", IF_LOADNOW|IF_TEXTYPE_CUBE|IF_NOMIPMAP|IF_CLAMP);
			if (tex.reflectcube && tex.reflectcube->status == TEX_LOADING)
				COM_WorkerPartialSync(tex.reflectcube, &tex.reflectcube->status, TEX_LOADING);
			if (tex.reflectcube->width && TEXLOADED(tex.reflectcube))
			{
				forcedsky = R_RegisterShader(shadername, 0,
					"{\n"
						"sort sky\n"
						"if $vulkan\n"
						"program vmt/skycube\n"
						"else\n"
							"program defaultskybox\n"
						"endif\n"
						"{\n"
							"if !$unmaskedsky\n"	/* Q2/HL require the skybox to not draw over geometry, shouldn't we force it? --eukara */
								"depthwrite\n"
							"endif\n"
							"map \"$cube:$reflectcube\"\n"
							"tcgen skybox\n"
						"}\n"
						"surfaceparm nodlight\n"
					"surfaceparm sky\n"
					"}");
				R_BuildDefaultTexnums(&tex, forcedsky, IF_WORLDTEX);
				return;
			}
		}

		//crappy old path that I still need to fix up a bit
		//unlike cubemaps, this works on gl1.1/gles1, and also works with the different faces as different sizes.
		forcedsky = R_RegisterShader(shadername, 0, va("{\nsort sky\nskyparms \"%s\" 512 -\nsurfaceparm nodlight\n}", sky));
		R_ReloadSkyFaces(forcedsky);	//FTESurf Patch 2207: an earlier map's, with its faces purged since
		//check that we actually got some textures.
		//we accept the skybox if even 1 face is valid.
		//we ignore the replacement only request if all are invalid.
		for (i = 0; i < 6; i++)
		{
			extern texid_t missing_texture;
			if (forcedsky->skydome && forcedsky->skydome->farbox_textures[i] != missing_texture)
				break;
		}
		if (i == 6)	//couldn't find ANY sky textures.
			forcedsky = NULL;
	}
}

struct skylist_s
{
	const char *prefix;
	const char *partial;
	size_t partiallen;
	struct xcommandargcompletioncb_s *ctx;
};
static int QDECL R_ForceSky_Enumerated (const char *name, qofs_t flags, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	struct skylist_s *ctx = parm;
	char base[MAX_QPATH];
	const char *ext;
	size_t l = strlen(ctx->prefix), pl;
	size_t p;

	static char *skypost[] =
	{
		"rt","lf","bk","ft","up","dn",
		"px","nx","py","ny","pz","nz",
		"posx","negx","posy","negy","posz","negz",
	};

	if (!strncmp(name, ctx->prefix, l))
	{
		ext = COM_GetFileExtension(name+l, NULL);
		COM_StripExtension(name+l, base, sizeof(base));
		l = strlen(base);
		for (p = 0; p < countof(skypost); p++)
		{
			pl = strlen(skypost[p]);
			if (pl > l)
				continue;
			if (!strcmp(base+l-pl, skypost[p]))
			{
				if (p%6)
					return true;
				base[l-pl] = 0;	//strip the postfix too.
				break;
			}
		}
		if (p == countof(skypost) && strcmp(ext, ".tga") && strcmp(ext, ".png"))	//give it its extension back if its not a regular skybox.
			Q_strncatz(base, ext, sizeof(base));
		if (!Q_strncasecmp(base, ctx->partial, ctx->partiallen))
		{
			//non-matches are dds/ktx cubemaps, or equirectangular or something
			if (ctx->ctx)
				ctx->ctx->cb(base, NULL, NULL, ctx->ctx);
			else
				Con_Printf("\t^[%s\\type\\%s %s^]\n", base, r_skyboxname.name, base);
		}
	}
	return true;
}
static void R_ForceSky_c(int argn, const char *partial, struct xcommandargcompletioncb_s *ctx)
{
	static char *skypath[] =
	{
		"env/",
		"gfx/env/",
		"textures/env/",
		"textures/gfx/env/",
	};
	struct skylist_s l;
	size_t pre;
	l.ctx = ctx;
	l.partial = partial;
	l.partiallen = strlen(partial);
	for (pre = 0; pre < countof(skypath); pre++)
	{
		l.prefix = skypath[pre];
		COM_EnumerateFiles(va("%s*.*", l.prefix), R_ForceSky_Enumerated, &l);
	}

	//no skybox is also an option.
	if (ctx && !*partial)
		ctx->cb("", NULL, NULL, ctx);
}
static void R_ListSkyBoxes_f(void)
{
	Con_Printf("Skybox Options:\n");
	R_ForceSky_c(0, "", NULL);
}
static void R_ForceSky_f(void)
{
	if (Cmd_Argc() < 2)
	{
		//FTESurf Patch 211: report what is actually IN FORCE, in the same order
		//R_SetSky resolves it. Without the middle clause a map with no skyname
		//reported "no skybox forced" while drawing r_skybox_default's sky, which
		//is the one state this command exists to make visible.
		if (*r_skyboxname.string)
			Con_Printf("Current user skybox is %s\n", r_skyboxname.string);
		else if (*cl.skyname)
			Con_Printf("Current per-map skybox is %s%s\n", cl.skyname,
				R_ForcedSkyEmpty() ? " (not found, nor any stand-in)" :	//P1695
				Q_strcasecmp(forcedsky->name+7, cl.skyname) ? va(" (not found; drawing %s)", forcedsky->name+7) : "");	//+7: "skybox_"
		else if (*r_skybox_default.string)
			Con_Printf("Map declares no sky; using r_skybox_default %s (loaded: %s)\n", r_skybox_default.string,
				R_ForcedSkyEmpty() ? "no, nor any stand-in" :	//P1695
				Q_strcasecmp(forcedsky->name+7, r_skybox_default.string) ? va("no; drawing %s", forcedsky->name+7) : "yes");	//P1627
		else
			Con_Printf("no skybox forced.\n");
	}
	else
	{
		R_SetSky(Cmd_Argv(1));
	}
}
void QDECL R_SkyBox_Changed (struct cvar_s *var, char *oldvalue)
{
	R_SetSky(NULL);
//	Shader_NeedReload(false);
}

void R_DrawFastSky(batch_t *batch)
{
	batch_t b = *batch;
	b.shader = R_RegisterShader("fastsky", 0, "{\n"
					"sort sky\n"
					"{\n"
						"map $whiteimage\n"
						"rgbgen const $r_fastskycolour\n"
					"}\n"
					"surfaceparm nodlight\n"
				"}\n");
	b.skin = NULL;
	b.texture = NULL;
	BE_SubmitBatch(&b);
}

//annoyingly sky does not always write depth values.
//this can allow entities to appear beyond it.
//this can include (massive) entities outside of the skyroom.
//so, we can only draw entities in skyrooms if:
//1) either the ents have robust pvs info and we can draw ONLY the ones actually inside the skyroom
//2) or if r_ignoreentpvs==1 we must mask depth and waste a whole load of batches drawing invisible ents in the sky
extern cvar_t r_ignoreentpvs;

extern unsigned int r_vs_skycam;	//renderer.c, printed by r_viewstats

//FTESurf Patch 880: the first sky_camera's origin as the lump spells it -- the one CSQC takes (cl_decals.qc).
static qboolean R_SkyCameraOrigin(vec3_t out)
{
	static model_t *mod;
	static char name[MAX_QPATH];
	static qboolean have;
	static vec3_t org;
	if (mod != cl.worldmodel || strcmp(name, cl.worldmodel->name))
	{
		const char *data = Mod_GetEntitiesString(cl.worldmodel);
		char key[256], value[1024];
		mod = cl.worldmodel;
		Q_strncpyz(name, cl.worldmodel->name, sizeof(name));
		have = false;
		while (data && (data = COM_ParseOut(data, key, sizeof(key))) && key[0] == '{')
		{
			qboolean cam = false, hasorg = false;
			vec3_t o = {0, 0, 0};
			while ((data = COM_ParseOut(data, key, sizeof(key))) && key[0] != '}')
			{
				if (!(data = COM_ParseOut(data, value, sizeof(value))))
					break;
				if (!strcmp(key, "classname"))
					cam = !strcmp(value, "sky_camera");
				else if (!strcmp(key, "origin"))
					hasorg = sscanf(value, "%f %f %f", &o[0], &o[1], &o[2]) == 3;
			}
			if (cam)
			{
				have = hasorg;
				VectorCopy(o, org);
				break;
			}
		}
	}
	if (have)
		VectorCopy(org, out);
	return have;
}

int r_skyroomlevel = -1;	//FTESurf Patch 1018: the recursion level the 3D sky room is drawing at, else -1
/*
FTESurf Patch 1192: Source draws its whole 2D box behind the 3D sky (R_DrawSkyBox), not only
where the sky room's own sky faces drew.  surf_olivia's sky camera stands in an area holding
the lower box; the sky ceiling is another area of the same cluster, which the sky pass never
enables, so the hub showed the clear colour where the sky should be.
*/
cvar_t r_skyroom_fullbox = CVARD("r_skyroom_fullbox", "1", "FTESurf Patch 1192: inside a Source map's 3D sky, draw the whole 2D skybox behind the sky room, as Source does. 0: only where the sky room's own sky faces drew (surf_olivia's hub then shows no sky).");
static qboolean r_skyroom_boxdrawn;	//this sky room view has drawn the whole box
//FTESurf Patch 1237: the main view's 3D sky drawn smaller and stretched (gl_backend.c GLBE_DrawSkyroomScaled)
//FTESurf Patch 1237: a Source map's 2D sky as Source's R_DrawSkyBox draws it, all six faces whole.
//R_CalcSkyChainBounds clips every sky triangle on the CPU, in every view, to save a little sky fill
//(surf_eternity save 4 with its glass reflection: ClipSkyPolygon and the bounds walk, 6% of the frame).
cvar_t r_skybox_full = CVARD("r_skybox_full", "1", "FTESurf Patch 1237 (OpenGL and Vulkan): on Source maps, draw the 2D skybox's six faces whole, as Source does, instead of clipping every sky polygon on the CPU to find the visible part of each. 0: clip, as before.");
static qboolean r_skybox_fulldrawn;	//this submit's SKY sort has drawn the whole box
void R_SkyboxSortBegin(void)	//GLBE_SubmitMeshes: at each submit and at its SKY sort, after any portal view
{
	r_skybox_fulldrawn = false;
}
cvar_t r_skyroom_scale = CVARFD("r_skyroom_scale", "1", CVAR_ARCHIVE, "FTESurf Patch 1237 (OpenGL renderer): draw the 3D sky (a Source map's sky room) at this fraction of the view's resolution, then stretch it behind the world. 1: full resolution. 0.5 at r_renderscale 2 draws the sky at your screen's own resolution, slightly softer: surf_demise 304 -> 342 fps. A sky that is cheap to draw gains nothing and the stretch costs a little (surf_garden about 3%).");
static qboolean R_SkyroomFullBox(void)
{
	return r_skyroom_fullbox.ival && r_skyroomlevel >= 0 && r_refdef.recurse == r_skyroomlevel &&
		r_worldentity.model && r_worldentity.model->fromgame == fg_new;
}
qboolean R_DrawSkyroom(shader_t *skyshader)
{
	float vmat[16];
	int oldskyroomlevel;
	refdef_t oldrefdef;
	int oldarea = r_viewarea, oldcluster[2] = {r_viewcluster,r_viewcluster2};
//	extern cvar_t r_ignoreentpvs; //legacy value is 1...

	if (r_viewcluster == -1)
		return false;	//don't draw the skyroom if the camera is outside.

	if (r_fastsky.value)
		return false;	//skyrooms can be expensive.
	if (!r_refdef.skyroom_enabled || r_refdef.recurse >= R_MAX_RECURSE-1)
		return false;

	oldrefdef = r_refdef;
	r_refdef.recurse+=1;
	oldskyroomlevel = r_skyroomlevel;
	r_skyroomlevel = r_refdef.recurse;	//FTESurf Patch 1018: its water samples the outer view's targets
	{	//FTESurf Patch 850: the sky room's own props, not again the outer views' (R_RenderScene_Internal)
		extern cvar_t r_nestedents;
		extern int r_visdynamic;
		if (r_nestedents.ival && r_visdynamic < cl_numvisedicts)
		{
			r_refdef.visskipfrom = r_visdynamic;
			r_refdef.visskipto = cl_numvisedicts;
		}
	}

//	if (r_ignoreentpvs.ival)	//if we're ignoring ent pvs then we're probably drawing lots of ents in the skybox that shouldn't be there
//		r_refdef.firstvisedict = cl_numvisedicts;
	r_refdef.externalview = true;	//an out-of-body experience...
	r_refdef.skyroom_enabled = false;
	r_refdef.forcevis = false;
	r_refdef.flags |= RDF_DISABLEPARTICLES;
	r_refdef.flags &= ~RDF_SKIPSKY;
	if (r_refdef.flags & RDF_NOENTS)
	{	//FTESurf Patch 868: a world-only water reflection's 3D sky (r_waterskyroom 1) keeps its props
		extern int r_noentsfirstvisedict;
		r_refdef.flags &= ~RDF_NOENTS;
		r_refdef.firstvisedict = r_noentsfirstvisedict;
	}
	r_refdef.forcedvis = NULL;
	r_refdef.areabitsknown = false;	//recalculate areas clientside.
	r_refdef.sceneareas = NULL;

	if (cl.fog[FOGTYPE_SKYROOM].density)
	{
		extern cvar_t r_fog_linear;	//FTESurf Patch 254
		CL_BlendFog(&r_refdef.globalfog, &cl.oldfog[FOGTYPE_SKYROOM], realtime, &cl.fog[FOGTYPE_SKYROOM]);

		/*
		  FTESurf Patch 254: this /64 was unconditional, unlike the main-scene
		  twin in gl_rmain.c which skips it under r_fog_linear.  In linear mode
		  density is the fog END DISTANCE, so dividing it by 64 turned a
		  skyroomfog end of 8000 into 125 -- and with a start (depthbias) of 2000
		  the shader's (density-depthbias) denominator goes to -1875, giving fog
		  that gets THINNER with distance and inverts.  Source maps set exactly
		  these numbers on sky_camera, so this had to be guarded before any of
		  them could work.

		  The constant was standing in for a real quantity: Source divides 3D
		  skybox fog distances by the sky_camera scale (viewrender.cpp
		  Enable3dSkyboxFog -- scale = 1/m_skybox3d.scale, then
		  FogStart(GetSkyboxFogStart()*scale)).  FTE's skyroom renders the small
		  geometry at true size and only moves the camera, so the same division
		  is needed -- but the gamecode is what knows the scale, so the gamecode
		  does it when it emits `skyroomfog` and the engine stops guessing 64.
		*/
		if (!r_fog_linear.ival)
			r_refdef.globalfog.density/=64;
	}

	/*work out where the camera should be (use the same angles)*/
	{	/* FTESurf Patch 758: from THIS view's eye. CSQC placed skyroom_pos for the
		   player's eye; a portal view (or a crossing eye, CSQC_PortalView) has its
		   own, and the sky camera moves by the difference over the scale. */
		vec3_t sky;
		VectorCopy(r_refdef.skyroom_pos, sky);
		if (r_refdef.skyroom_scale > 0 && !IS_NAN(r_refdef.skyroom_scale))
		{
			vec3_t d;
			VectorSubtract(r_refdef.vieworg, r_refdef.skyroom_eye, d);
			VectorMA(sky, 1 / r_refdef.skyroom_scale, d, sky);
		}
		VectorCopy(sky, r_refdef.vieworg);
		VectorCopy(sky, r_refdef.pvsorigin);

		/* FTESurf Patch 880: Source draws the 3D sky with the sky camera's own vis and area alone,
		   wherever the scaled eye lands (viewrender.cpp:4627-4630, 4675). From the eye, a view
		   past the room's walls was in solid -- cluster -1, area 0, the whole map from the sky
		   (surf_tendies save 5: no sky, 426 draws, 4.5 ms; save 6, 36 units lower, 46). */
		if (cl.worldmodel && (cl.worldmodel->engineflags & MDLF_SOURCEBSP) && cl.worldmodel->funcs.InfoForPoint)
		{
			vec3_t cam, lump, d;
			int area, cluster;
			unsigned int contents;
			VectorCopy(r_refdef.skyroom_pos, cam);
			if (r_refdef.skyroom_scale > 0 && !IS_NAN(r_refdef.skyroom_scale))
				VectorMA(cam, -1 / r_refdef.skyroom_scale, r_refdef.skyroom_eye, cam);
			//CSQC's camera + eye/scale is float-rounded (~1e-4): surf_santorini's camera sits on its
			//floor plane and the rebuilt one fell into the floor in 15-26% of eye positions.
			if (R_SkyCameraOrigin(lump))
			{
				VectorSubtract(cam, lump, d);
				if (DotProduct(d, d) <= 1)
					VectorCopy(lump, cam);
			}
			cl.worldmodel->funcs.InfoForPoint(cl.worldmodel, cam, &area, &cluster, &contents);
			if (cluster >= 0)
			{
				VectorCopy(cam, r_refdef.pvsorigin);
				if (area > 0 && area < MAX_MAP_AREA_BYTES*8)
				{
					memset(r_refdef.areabits, 0, sizeof(r_refdef.areabits));
					r_refdef.areabits[area>>3] |= 1<<(area&7);
				}
				else	//the null area sees every area (VBSP_WriteAreaBits)
					memset(r_refdef.areabits, 0xff, sizeof(r_refdef.areabits));
				r_refdef.areabitsknown = true;
				r_vs_skycam++;
			}
		}
	}

	/*
	FTESurf Patch 209a: this used to run the PointContents trace and print EVERY FRAME for as long as
	the skyroom camera sat in solid.  That is one line per frame -- ~300/s uncapped -- and
	Con_DPrintf writes to the log whenever log_developer is set REGARDLESS of developer
	(console.c:1258), so each one hits the disk too.  It is a measurable framerate sink in
	exactly the configuration we develop in, and it cost a whole verification run: the G3
	sweep died after two maps with 168 lines of it in the tail.

	Momentum/Strata maps hit this routinely -- surf_kitsune's sky_camera is inside brushwork,
	so the message is permanently true there rather than being a rare warning.

	Gate on BOTH a movement threshold and a minimum interval, ANDed.  lastpos is only updated
	when we actually print, so a camera that moves 4 units and then stops still gets reported
	on a later frame rather than being swallowed by the time gate.  A static skyroom in solid
	-- the normal case -- now prints exactly once instead of once per frame, and the trace is
	skipped with it: that was pure diagnostic cost paid on every frame of every skyroom.
	*/
	if (developer.ival)
	{
		static vec3_t	lastskyroomreport = {-999999, -999999, -999999};
		static double	lastskyroomtime;
		vec3_t			skyroomdelta;
		VectorSubtract(r_refdef.skyroom_pos, lastskyroomreport, skyroomdelta);
		if (DotProduct(skyroomdelta, skyroomdelta) >= 16.0 && realtime - lastskyroomtime >= 0.25)
		{
			VectorCopy(r_refdef.skyroom_pos, lastskyroomreport);
			lastskyroomtime = realtime;
			if (r_worldentity.model->funcs.PointContents(r_worldentity.model, NULL, r_refdef.skyroom_pos) & FTECONTENTS_SOLID)
				Con_DPrintf("Skyroom position %.1f %.1f %.1f in solid\n", r_refdef.skyroom_pos[0], r_refdef.skyroom_pos[1], r_refdef.skyroom_pos[2]);
		}
	}

	if (r_refdef.skyroom_spin[3])
	{
		vec3_t axis[3];
		float ang = r_refdef.skyroom_spin[3];
		if (!r_refdef.skyroom_spin[0]&&!r_refdef.skyroom_spin[1]&&!r_refdef.skyroom_spin[2])
			VectorSet(r_refdef.skyroom_spin, 0,0,1);
		VectorNormalize(r_refdef.skyroom_spin);
		RotatePointAroundVector(axis[0], r_refdef.skyroom_spin, vpn, ang);
		RotatePointAroundVector(axis[1], r_refdef.skyroom_spin, vright, ang);
		RotatePointAroundVector(axis[2], r_refdef.skyroom_spin, vup, ang);
		Matrix4x4_CM_ModelViewMatrixFromAxis(vmat, axis[0], axis[1], axis[2], r_refdef.vieworg);
	}
	else
		Matrix4x4_CM_ModelViewMatrixFromAxis(vmat, vpn, vright, vup, r_refdef.vieworg);
	/* FTESurf Patch 771: inside a portal view m_projection_std carries the door's oblique near
	   plane (R_ObliqueNearClip). From the sky camera that cut away everything in the sky room
	   nearer than the eye's distance to the door: on surf_kitsune the sky through the stage 2
	   door was gone from more than ~220 units back. The sky is behind everything, so it takes
	   the unclipped projection; GLBE_DrawWorld reloads the backend's cached copy on entry and
	   exit. Unset (all zero, cl_main.c's memset) keeps the old behaviour. */
	if (oldrefdef.recurse && (r_refdef.m_projection_noclip[11] || r_refdef.m_projection_noclip[15]))
		memcpy(r_refdef.m_projection_std, r_refdef.m_projection_noclip, sizeof(r_refdef.m_projection_std));
	R_SetFrustum (r_refdef.m_projection_std, vmat);

	//now determine the stuff the backend will use.
	memcpy(r_refdef.m_view, vmat, sizeof(float)*16);
	VectorAngles(vpn, vup, r_refdef.viewangles, false);
	VectorCopy(r_refdef.vieworg, r_origin);

	Surf_SetupFrame();
	{
		double vst0;
		int vsd0;
		R_ViewStatsEnter(r_refdef.recurse, &vst0, &vsd0);	//FTESurf Patch 868
		r_skyroom_boxdrawn = false;
		Surf_DrawWorld ();
		R_ViewStatsLeave(r_refdef.recurse, vst0, vsd0, 4);
		{
			extern cvar_t r_capturelog;
			if (r_capturelog.ival && (qrenderer == QR_OPENGL || qrenderer == QR_VULKAN))
				Con_Printf("[capture] %s skyroom parent=%i kind=%i %ix%i cluster=%i area=%i fog=%s density=%g start=%g alpha=%g rgb=%g,%g,%g\n",
					qrenderer == QR_VULKAN ? "VK" : "GL", oldrefdef.recurse, oldrefdef.capturekind,
					(int)r_refdef.pxrect.width, (int)r_refdef.pxrect.height, r_viewcluster, r_viewarea,
					cl.fog[FOGTYPE_SKYROOM].density ? "authored" : "inherited",
					r_refdef.globalfog.density, r_refdef.globalfog.depthbias, r_refdef.globalfog.alpha,
					r_refdef.globalfog.colour[0], r_refdef.globalfog.colour[1], r_refdef.globalfog.colour[2]);
		}
	}

	r_viewarea = oldarea;
	r_viewcluster = oldcluster[0];
	r_viewcluster2 = oldcluster[1];
	r_refdef = oldrefdef;
	r_skyroomlevel = oldskyroomlevel;

	/*broken stuff*/
	AngleVectors (r_refdef.viewangles, vpn, vright, vup);
	VectorCopy (r_refdef.vieworg, r_origin);

	return true;
}

//q3 mustn't mask sky (breaks q3map2's invisible skyportals), whereas q1 must (or its a cheat). halflife doesn't normally expect masking.
//we also MUST mask any sky inside skyrooms, or you'll see all the entities outside of the skyroom through the room's own sky (q3map2 skyportals are hopefully irrelevant in this case).

/*
  nettest Patch 140.  WHICH GAMES WANT THE MASK, and why this became a per-game
  question rather than a global one.

  Patch 126/126b added the mask because a Half-Life BSP was showing rooms and
  water through its own sky, and on a Quake or HL BSP masking is what the engine
  already intends -- Q1 sky IS opaque geometry and seeing past it is a cheat.

  A SOURCE map is the opposite case.  Source draws sky as a distant environment
  and never writes sky depth at the brush, so a prop that pokes through, sits
  behind, or merely intersects a sky brush is whole there and was being SLICED
  here.  On a surf map that is most of the decoration near the map edges.

  So r_sky_forcedepth is now three-state rather than a boolean:
      0  never mask   (the pre-Patch-126 behaviour)
      1  auto         (default: mask Quake/HL/Q2, do not mask Source)
      2  always mask  (the Patch 126 behaviour on every game)
  The default keeps quakers -- which is Quake and Half-Life BSPs, sharing this
  engine tree -- byte-for-byte identical, and only changes VBSP.

  fg_new IS SHARED, and it is worth being straight about it: VBSP, Doom 3 and
  CoD all report fg_new, so this turns the mask off for those two as well.
  Neither is mounted in either install here, and both draw sky the modern way
  (a distant environment, not depth-writing geometry), so the semantics are
  right for them too -- but if that ever turns out to be wrong, r_sky_forcedepth 2
  is the switch and this is the note.
*/
static qboolean R_SkyMaskWantedForGame(void)
{
	if (!r_worldentity.model)
		return true;
	if (r_worldentity.model->fromgame == fg_quake3)
		return false;	//q3map2's invisible skyportals, as before
	if (r_worldentity.model->fromgame == fg_new)
		return false;	//Source et al: the sky is a hole (Patch 1698 removed 2's mask here)
	return true;
}

#define SKYMUSTBEMASKED (R_SkyMaskWantedForGame() || ((r_refdef.flags & RDF_DISABLEPARTICLES) && r_ignoreentpvs.ival) || !cls.allow_unmaskedskyboxes)

/*
=================
GL_DrawSkyChain
=================
*/
qboolean R_DrawSkyChain (batch_t *batch)
{
	shader_t *skyshader;
	texid_t *skyboxtex;
	const float *skyboxscale = NULL;	//ftesurf (P181): per-face T scale from $basetexturetransform

	if (r_fastsky.value)
	{
		R_DrawFastSky(batch);
		return true;	//depth will always be drawn with this pathway.
	}

	if (forcedsky)
	{
		skyshader = forcedsky;

		if (r_refdef.flags & RDF_SKIPSKY)
		{
			/*
			FTESurf Patch 265: this was the one RDF_SKIPSKY site Patch 140 missed.

			Patch 140 turned "does this game want its sky depth-masked" from a
			hard-coded `!= fg_quake3` into SKYMUSTBEMASKED, which additionally
			exempts Source (fg_new) -- and rewrote the other three tests in
			this function to use it (the SKIPSKY return in the `else` branch
			below, the cubemap-sky return above it, and the one at the bottom
			of the function).  This one kept the old literal, so a Source map
			took the mask here and nowhere else.

			The two branches that differ are this one, taken when worldspawn
			names a skyname so `forcedsky` is set, and the `else` below, taken
			when it does not so the surface's own GLSL sky shader is used.
			Nothing about a map's sky NAME should decide whether its sky
			occludes, and that was the entire difference:
			surf_boreas declares `skyname "tendies_sky"` and therefore masked,
			while a Source map with no skyname did not.

			What the mask does here: under RDF_SKIPSKY the skyroom has already
			been drawn into the colour buffer and depth cleared, so writing sky
			depth at the sky brush depth-rejects the world BEHIND that brush and
			leaves the skyroom showing through it.  On surf_boreas a sky brush at
			y=6144 stands ~880 units in front of the mountain at the stage edge,
			so the mountain was rejected and the skyroom's cloud planes were
			drawn over solid rock -- reported as "turning on the 3d skybox
			presents some sort of skybox onto the stage making me see through
			the stage itself".  169,193 pixels of that vantage.

			SAFE FOR THE SKYROOM RECURSION, which is what the note in
			GL_SkyForceDepth warns about: R_DrawSkyroom clears RDF_SKIPSKY
			before recursing (`r_refdef.flags &= ~RDF_SKIPSKY`, just after it
			sets RDF_DISABLEPARTICLES), so this branch cannot be entered from
			inside a skyroom at all.  It is main-pass only.  That is the whole
			safety argument and it does not depend on anything below.

			A first draft of this comment went further and said the skyroom's
			own sky is still masked "for any game" because R_DrawSkyroom sets
			RDF_DISABLEPARTICLES, which is the macro's second clause.  That is
			wrong and the review caught it: the second clause is a conjunction,
			`(RDF_DISABLEPARTICLES && r_ignoreentpvs.ival)`, so it also needs
			the cvar.  r_ignoreentpvs defaults to 1 only under HAVE_LEGACY
			(renderer.c registers it twice, "1" with and "0" without, and
			NOLEGACY is commented out in config_fteqw.h), so the claim is true
			as we ship and false as a general statement -- and r_ignoreentpvs 0
			is exactly what v_skyroom's own cvar description tells a skyroom
			user to set.  At that setting all three disjuncts go false on a
			Source map and the skyroom's sky is not masked.  That is
			pre-existing, is not caused by this patch, and is recorded here
			rather than fixed because it wants its own test.
			*/
			if (SKYMUSTBEMASKED)
				GL_SkyForceDepth(batch);
			return true;
		}

		if (forcedsky->numpasses && !forcedsky->skydome && batch->mesh[0]->xyz_array)
		{	//cubemap skies!
			//this is just a simple pass. we use glsl/texgen for any actual work
			batch_t b = *batch;
			if (R_SkyroomFullBox())
			{	//Patch 1192: the six whole faces, once per sky room view
				if (!r_skyroom_boxdrawn)
					GL_DrawSkyBoxFull(batch, NULL, NULL, forcedsky);
				r_skyroom_boxdrawn = true;
			}
			else
			{
				b.shader = forcedsky;
				b.skin = NULL;
				b.texture = NULL;
				BE_SubmitBatch(&b);
			}
			//nettest Patch 126b: mask here too.  This branch returns above BOTH
			//of the function's existing GL_SkyForceDepth calls, so a map that
			//sets worldspawn `skyname` -- which is every They Hunger and most
			//Half-Life maps, and which is what populates `forcedsky` -- escaped
			//the masking entirely however r_sky_forcedepth was set.
			//`batch`, not `b`: b.texture was just cleared, and GL_SkyForceDepth
			//tests batch->texture.
			if (r_sky_forcedepth.ival && SKYMUSTBEMASKED)
				GL_SkyForceDepth(batch);
			return true;
		}
	}
	else
	{
		skyshader = batch->shader;
		if (skyshader->prog)	//glsl is expected to do the whole skybox/warpsky thing itself, with no assistance from this legacy code.
		{
			if (r_refdef.flags & RDF_SKIPSKY)
			{
				if (SKYMUSTBEMASKED)
					GL_SkyForceDepth(batch);
				return true;
			}
			//nettest Patch 126: mask the sky BEFORE handing it to the normal draw
			//path.  Without this the whole GLSL sky branch escapes the
			//GL_SkyForceDepth call at the bottom of this function, and anything
			//the BSP's PVS does not cull - which means every entity, everywhere -
			//draws in front of the sky at its own depth.
			if (r_sky_forcedepth.ival && SKYMUSTBEMASKED)
				GL_SkyForceDepth(batch);
			//if the first pass is transparent in some form, then be prepared to give it a skyroom behind.
			return false;	//draw as normal...
		}
	}

	if (skyshader->skydome)
		skyboxtex = skyshader->skydome->farbox_textures, skyboxscale = skyshader->skydome->farbox_tscale;	//ftesurf (P181)
	else
		skyboxtex = NULL;

	if (r_refdef.flags & RDF_SKIPSKY)
	{	//don't obscure the skyroom if the sky shader is opaque.
		qboolean opaque = false;
		if (skyshader->numpasses)
		{
			shaderpass_t *pass = skyshader->passes;
			if (pass->shaderbits & SBITS_ATEST_BITS)	//alphatests
				;
			else if (pass->shaderbits & SBITS_MASK_BITS)	//colormasks
				;
			else if ((pass->shaderbits & SBITS_BLEND_BITS) != 0 && (pass->shaderbits & SBITS_BLEND_BITS) != (SBITS_SRCBLEND_ONE|SBITS_DSTBLEND_ZERO))	//blendfunc
				;
			else
				opaque = true;	//that shader looks like its opaque.
		}
		if (!opaque)
			GL_DrawSkySphere(batch, skyshader);
	}
	else if (skyboxtex && TEXVALID(*skyboxtex))
	{	//draw a skybox if we were given the textures
		if (R_SkyroomFullBox())
		{	//Patch 1192
			if (!r_skyroom_boxdrawn)
				GL_DrawSkyBoxFull(batch, skyboxtex, skyboxscale, NULL);
			r_skyroom_boxdrawn = true;
		}
		else if (r_skybox_full.ival && (qrenderer == QR_OPENGL || qrenderer == QR_VULKAN) && r_worldentity.model && r_worldentity.model->fromgame == fg_new &&
			!cl.skyrotate && !(r_skyroomlevel >= 0 && r_refdef.recurse == r_skyroomlevel))
		//The sky room keeps r_skyroom_fullbox's choice.
		{	//Patch 1237: once a view, however many sky batches it has
			if (!r_skybox_fulldrawn)
				GL_DrawSkyBoxFull(batch, skyboxtex, skyboxscale, NULL);
			r_skybox_fulldrawn = true;
		}
		else
		{
			R_CalcSkyChainBounds(batch);
			GL_DrawSkyBox (skyboxtex, skyboxscale, batch);
		}

		if (skyshader->numpasses)
			GL_DrawSkySphere(batch, skyshader);
	}
	else if (skyshader->numpasses)
	{	//if we have passes, then they're normally projected.
		if (*r_fastsky.string && skyshader->numpasses == 2 && TEXVALID(batch->shader->defaulttextures->base) && TEXVALID(batch->shader->defaulttextures->fullbright))
		{	//we have a small perf trick to accelerate q1 skies, also helps avoids distortions, but doesn't work too well for any other type of sky.
			R_CalcSkyChainBounds(batch);
			GL_DrawSkyGrid(skyshader->defaulttextures);
		}
		else
			GL_DrawSkySphere(batch, skyshader);
	}
	else if (batch->meshes)
	{	//skys are weird.
		//they're the one type of surface with implicit nodraw when there's no passes.
		if ((skyboxtex&&*skyboxtex) || batch->shader->numpasses)
			R_DrawFastSky(batch);
		return true;	//depth will always be drawn with this pathway... or we were not drawing anything anyway...
	}

	//neither skydomes nor skyboxes nor skygrids will have been drawn with the correct depth values for the sky.
	//this can result in rooms behind the sky surfaces being visible.
	//so make sure they're correct where they're expected to be.
	//don't do it on q3 bsp, because q3map2 can't do skyrooms without being weird about it. or something. anyway, we get different (buggy) behaviour from q3 if we don't skip this.
	//See: The Edge Of Forever (motef, by sock) for an example of where this needs to be skipped.
	//See dm3 for an example of where the depth needs to be correct (OMG THERE'S PLAYERS IN MY SKYBOX! WALLHAXX!).
	//you can't please them all.
	if (SKYMUSTBEMASKED)
		GL_SkyForceDepth(batch);

	return true;
}

/*
=================================================================

  Quake 2 environment sky

=================================================================
*/

static vec3_t	skyclip[6] = {
	{1,1,0},
	{1,-1,0},
	{0,-1,1},
	{0,1,1},
	{1,0,1},
	{-1,0,1}
};

// 1 = s, 2 = t, 3 = 2048
static int	st_to_vec[6][3] =
{
	{3,-1,2},
	{-3,1,2},

	{1,3,2},
	{-1,-3,2},

	{-2,-1,3},		// 0 degrees yaw, look straight up
	{2,-1,-3}		// look straight down

//	{-1,2,3},
//	{1,2,-3}
};

// s = [0]/[2], t = [1]/[2]
static int	vec_to_st[6][3] =
{
	{-2,3,1},
	{2,3,-1},

	{1,3,2},
	{-1,3,-2},

	{-2,-1,3},
	{-2,1,-3}

//	{-1,2,3},
//	{1,2,-3}
};

static float	skymins[2][6], skymaxs[2][6];

static void DrawSkyPolygon (int nump, vec3_t vecs)
{
	int		i,j;
	vec3_t	v, av;
	float	s, t, dv;
	int		axis;
	float	*vp;

	// decide which face it maps to
	VectorClear (v);
	for (i=0, vp=vecs ; i<nump ; i++, vp+=3)
	{
		VectorAdd (vp, v, v);
	}
	av[0] = fabs(v[0]);
	av[1] = fabs(v[1]);
	av[2] = fabs(v[2]);
	if (av[0] > av[1] && av[0] > av[2])
	{
		if (v[0] < 0)
			axis = 1;
		else
			axis = 0;
	}
	else if (av[1] > av[2] && av[1] > av[0])
	{
		if (v[1] < 0)
			axis = 3;
		else
			axis = 2;
	}
	else
	{
		if (v[2] < 0)
			axis = 5;
		else
			axis = 4;
	}

	// project new texture coords
	for (i=0 ; i<nump ; i++, vecs+=3)
	{
		j = vec_to_st[axis][2];
		if (j > 0)
			dv = vecs[j - 1];
		else
			dv = -vecs[-j - 1];

		if (dv < 0.001)
			continue;	// don't divide by zero

		j = vec_to_st[axis][0];
		if (j < 0)
			s = -vecs[-j -1] / dv;
		else
			s = vecs[j-1] / dv;
		j = vec_to_st[axis][1];
		if (j < 0)
			t = -vecs[-j -1] / dv;
		else
			t = vecs[j-1] / dv;

		if (skymins[0][axis] > s)
			skymins[0][axis] = s;
		if (skymins[1][axis] > t)
			skymins[1][axis] = t;
		if (skymaxs[0][axis] < s)
			skymaxs[0][axis] = s;
		if (skymaxs[1][axis] < t)
			skymaxs[1][axis] = t;
	}
}

#define	MAX_CLIP_VERTS	64
static void ClipSkyPolygon (int nump, vec3_t vecs, int stage)
{
	float	*norm;
	float	*v;
	qboolean	front, back;
	float	d, e;
	float	dists[MAX_CLIP_VERTS];
	int		sides[MAX_CLIP_VERTS];
	vec3_t	newv[2][MAX_CLIP_VERTS];
	int		newc[2];
	int		i, j;

	if (nump > MAX_CLIP_VERTS-2)
		Sys_Error ("ClipSkyPolygon: MAX_CLIP_VERTS");
	if (stage == 6)
	{	// fully clipped, so draw it
		DrawSkyPolygon (nump, vecs);
		return;
	}

	front = back = false;
	norm = skyclip[stage];
	for (i=0, v = vecs ; i<nump ; i++, v+=3)
	{
		d = DotProduct (v, norm);
		if (d > ON_EPSILON)
		{
			front = true;
			sides[i] = SIDE_FRONT;
		}
		else if (d < -ON_EPSILON)
		{
			back = true;
			sides[i] = SIDE_BACK;
		}
		else
			sides[i] = SIDE_ON;
		dists[i] = d;
	}

	if (!front || !back)
	{	// not clipped
		ClipSkyPolygon (nump, vecs, stage+1);
		return;
	}

	// clip it
	sides[i] = sides[0];
	dists[i] = dists[0];
	VectorCopy (vecs, (vecs+(i*3)) );
	newc[0] = newc[1] = 0;

	for (i=0, v = vecs ; i<nump ; i++, v+=3)
	{
		switch (sides[i])
		{
		case SIDE_FRONT:
			VectorCopy (v, newv[0][newc[0]]);
			newc[0]++;
			break;
		case SIDE_BACK:
			VectorCopy (v, newv[1][newc[1]]);
			newc[1]++;
			break;
		case SIDE_ON:
			VectorCopy (v, newv[0][newc[0]]);
			newc[0]++;
			VectorCopy (v, newv[1][newc[1]]);
			newc[1]++;
			break;
		}

		if (sides[i] == SIDE_ON || sides[i+1] == SIDE_ON || sides[i+1] == sides[i])
			continue;

		d = dists[i] / (dists[i] - dists[i+1]);
		for (j=0 ; j<3 ; j++)
		{
			e = v[j] + d*(v[j+3] - v[j]);
			newv[0][newc[0]][j] = e;
			newv[1][newc[1]][j] = e;
		}
		newc[0]++;
		newc[1]++;
	}

	// continue
	ClipSkyPolygon (newc[0], newv[0][0], stage+1);
	ClipSkyPolygon (newc[1], newv[1][0], stage+1);
}

/*
=================
R_DrawSkyBoxChain
=================
*/
static void R_CalcSkyChainBounds (batch_t *batch)
{
	mesh_t *mesh;

	int		i, m;
	vec3_t	verts[MAX_CLIP_VERTS];

	if (batch->meshes == 1 && !batch->mesh[batch->firstmesh]->numindexes)
	{	//deal with geometryless skies, like terrain/raw maps
		for (i=0 ; i<6 ; i++)
		{
			skymins[0][i] = skymins[1][i] = -1;
			skymaxs[0][i] = skymaxs[1][i] = 1;
		}
		return;
	}
	for (i=0 ; i<6 ; i++)
	{
		skymins[0][i] = skymins[1][i] = 1;//9999;
		skymaxs[0][i] = skymaxs[1][i] = -1;//-9999;
	}

	// calculate vertex values for sky box
	for (m = batch->firstmesh; m < batch->meshes; m++)
	{
		mesh = batch->mesh[m];
		if (!mesh->xyz_array || !mesh->indexes)
			continue;
		//triangulate
		for (i = 0; i < mesh->numindexes; i+=3)
		{
			VectorSubtract (mesh->xyz_array[mesh->indexes[i+0]], r_origin, verts[0]);
			VectorSubtract (mesh->xyz_array[mesh->indexes[i+1]], r_origin, verts[1]);
			VectorSubtract (mesh->xyz_array[mesh->indexes[i+2]], r_origin, verts[2]);
			ClipSkyPolygon (3, verts[0], 0);
		}
	}
}

#define skygridx 16
#define skygridx1 (skygridx + 1)
#define skygridxrecip (1.0f / (skygridx))
#define skygridy 16
#define skygridy1 (skygridy + 1)
#define skygridyrecip (1.0f / (skygridy))
#define skysphere_numverts (skygridx1 * skygridy1)
#define skysphere_numtriangles (skygridx * skygridy * 2)

static int skymade;
static index_t skysphere_element3i[skysphere_numtriangles * 3];
static float skysphere_texcoord2f[skysphere_numverts * 2];

static vecV_t skysphere_vertex3f[skysphere_numverts];
static mesh_t skymesh;


static void gl_skyspherecalc(int skytype)
{	//yes, this is basically stolen from DarkPlaces
	int i, j;
	index_t *e;
	float a, b, x, ax, ay, v[3], length, *texcoord2f;
	vecV_t* vertex;
	float dx, dy, dz;

	float texscale;

	if (skymade == skytype)
		return;

	skymade = skytype;

	if (skymade == 2)
		texscale = 1/16.0f;
	else
		texscale = 1/1.5f;

	texscale*=3;

	skymesh.indexes = skysphere_element3i;
	skymesh.st_array = (void*)skysphere_texcoord2f;
	skymesh.lmst_array[0] = (void*)skysphere_texcoord2f;
	skymesh.xyz_array = (void*)skysphere_vertex3f;

	skymesh.numindexes = skysphere_numtriangles * 3;
	skymesh.numvertexes = skysphere_numverts;

	dx = 1;
	dy = 1;
	dz = 1 / 3.0;
	vertex = skysphere_vertex3f;
	texcoord2f = skysphere_texcoord2f;
	for (j = 0;j <= skygridy;j++)
	{
		a = j * skygridyrecip;
		ax = cos(a * M_PI * 2);
		ay = -sin(a * M_PI * 2);
		for (i = 0;i <= skygridx;i++)
		{
			b = i * skygridxrecip;
			x = cos((b + 0.5) * M_PI);
			v[0] = ax*x * dx;
			v[1] = ay*x * dy;
			v[2] = -sin((b + 0.5) * M_PI) * dz;
			length = texscale / sqrt(v[0]*v[0]+v[1]*v[1]+(v[2]*v[2]*9));
			*texcoord2f++ = v[0] * length;
			*texcoord2f++ = v[1] * length;
			(*vertex)[0] = v[0];
			(*vertex)[1] = v[1];
			(*vertex)[2] = v[2];
			vertex++;
		}
	}
	e = skysphere_element3i;
	for (j = 0;j < skygridy;j++)
	{
		for (i = 0;i < skygridx;i++)
		{
			*e++ =  j      * skygridx1 + i;
			*e++ =  j      * skygridx1 + i + 1;
			*e++ = (j + 1) * skygridx1 + i;

			*e++ =  j      * skygridx1 + i + 1;
			*e++ = (j + 1) * skygridx1 + i + 1;
			*e++ = (j + 1) * skygridx1 + i;
		}
	}
}

static void GL_SkyForceDepth(batch_t *batch)
{
	//nettest Patch 126b: r_sky_forcedepth now overrides the allow_unmaskedskyboxes
	//veto.  That flag is set true for ANY non-Quake game (cl_main.c:3141-3145,
	//`fromgame != fg_quake`), so on a Half-Life BSP this function was a no-op no
	//matter which caller reached it -- and separately it strips the `depthwrite`
	//line out of the forced-skybox shader via `if !$unmaskedsky` (see R_SetSky
	//below).  Between the two, HL maps left the depth buffer at the far plane
	//wherever the sky was, and every fluid surface the PVS did not cull drew over
	//it.  That is the "water renders through the skybox" report.
	//
	//Every caller already decides whether masking is appropriate for this map
	//(they gate on SKYMUSTBEMASKED); this internal test was a second, stricter
	//gate that only ever vetoed.
	//Patch 140 note: deliberately NOT given the per-game test.  Every caller
	//already applies SKYMUSTBEMASKED, and the one path that still reaches here
	//on a Source map is the skyroom recursion -- where masking is mandatory
	//whatever the game, or the outer world shows through the sky room's own sky.
	if ((r_sky_forcedepth.ival || !cls.allow_unmaskedskyboxes) && batch->texture)	//allow a little extra fps.
	{
		BE_SelectMode(BEM_DEPTHONLY);
		if (r_sky_forcedepth_scale.value > 1 && batch->ent == &r_worldentity &&
		    r_worldentity.model && (r_worldentity.model->engineflags & MDLF_SOURCEBSP))	//other maps clip at the sky
		{	//Patch 990: scaled about the eye, each point stays on its own ray (R_DrawSkyMesh's trick)
			static entity_t pushent;
			batch_t b = *batch;
			float k = r_sky_forcedepth_scale.value;
			pushent = r_worldentity;
			VectorScale(r_worldentity.axis[0], k, pushent.axis[0]);
			VectorScale(r_worldentity.axis[1], k, pushent.axis[1]);
			VectorScale(r_worldentity.axis[2], k, pushent.axis[2]);
			VectorScale(r_refdef.vieworg, 1-k, pushent.origin);
			VectorMA(pushent.origin, k, r_worldentity.origin, pushent.origin);
			pushent.scale = 1;
			b.ent = &pushent;
			b.flags |= BEF_SKYDEPTH;
			BE_SelectEntity(&pushent);	//the submit reselects only a different pointer, and this one is reused
			BE_SubmitBatch(&b);
		}
		else
			BE_DrawMesh_List(batch->shader, batch->meshes-batch->firstmesh, batch->mesh+batch->firstmesh, batch->vbo, NULL, batch->flags|BEF_SKYDEPTH);
		BE_SelectMode(BEM_STANDARD);	/*skys only render in standard mode anyway, so this is safe*/
	}
}

static void R_DrawSkyMesh(batch_t *batch, mesh_t *m, shader_t *shader)
{
	static entity_t skyent;
	batch_t b;

	float skydist = gl_skyboxdist.value;
	if (skydist<1)
		skydist=r_refdef.maxdist * 0.577;
	if (skydist<1)
		skydist = 10000000;

	VectorCopy(r_refdef.vieworg, skyent.origin);
	skyent.axis[0][0] = skydist;
	skyent.axis[0][1] = 0;
	skyent.axis[0][2] = 0;
	skyent.axis[1][0] = 0;
	skyent.axis[1][1] = skydist;
	skyent.axis[1][2] = 0;
	skyent.axis[2][0] = 0;
	skyent.axis[2][1] = 0;
	skyent.axis[2][2] = skydist;
	skyent.scale = 1;

//FIXME: We should use the skybox clipping code and split the sphere into 6 sides.
	b = *batch;
	b.meshes = 1;
	b.firstmesh = 0;
	b.mesh = &m;
	b.ent = &skyent;
	b.shader = shader;
	b.skin = NULL;
	b.texture = NULL;
	b.vbo = NULL;
	Vector4Set(skyent.shaderRGBAf, 1, 1, 1, 1);
	BE_SubmitBatch(&b);
}

static void GL_DrawSkySphere (batch_t *batch, shader_t *shader)
{
	//FIXME: We should use the skybox clipping code and split the sphere into 6 sides.
	gl_skyspherecalc(2);
	R_DrawSkyMesh(batch, &skymesh, shader);
}

static void GL_MakeSkyVec (float s, float t, int axis, float *vc, float *tc)
{
	vec3_t		b;
	int			j, k;

	b[0] = s;
	b[1] = t;
	b[2] = 1;

	for (j=0 ; j<3 ; j++)
	{
		k = st_to_vec[axis][j];
		if (k < 0)
			vc[j] = -b[-k - 1];
		else
			vc[j] = b[k - 1];
	}

	// avoid bilerp seam
	s = (s+1)*0.5;
	t = (t+1)*0.5;

	if (s < 1.0/512)
		s = 1.0/512;
	else if (s > 511.0/512)
		s = 511.0/512;
	if (t < 1.0/512)
		t = 1.0/512;
	else if (t > 511.0/512)
		t = 511.0/512;

	tc[0] = s;
	tc[1] = 1.0 - t;
}


static float	speedscale1;	// for top sky
static float	speedscale2;	// for bottom sky
static void EmitSkyGridVert (vec3_t v, vec2_t tc1, vec2_t tc2)
{
	vec3_t dir;
	float	length;

	VectorSubtract (v, r_origin, dir);
	dir[2] *= 3;	// flatten the sphere

	length = VectorLength (dir);
	length = 6*63/length;

	dir[0] *= length;
	dir[1] *= length;

	tc1[0] = (speedscale1 + dir[0]) * (1.0/128);
	tc1[1] = (speedscale1 + dir[1]) * (1.0/128);

	tc2[0] = (speedscale2 + dir[0]) * (1.0/128);
	tc2[1] = (speedscale2 + dir[1]) * (1.0/128);
}

// s and t range from -1 to 1
static void MakeSkyGridVec2 (float s, float t, int axis, vec3_t v, vec2_t tc1, vec2_t tc2)
{
	vec3_t		b;
	int			j, k;

	float skydist = gl_skyboxdist.value;
	if (skydist<1)
		skydist=r_refdef.maxdist * 0.577;
	if (skydist<1)
		skydist = 10000000;

	b[0] = s*skydist;
	b[1] = t*skydist;
	b[2] = skydist;

	for (j=0 ; j<3 ; j++)
	{
		k = st_to_vec[axis][j];
		if (k < 0)
			v[j] = -b[-k - 1];
		else
			v[j] = b[k - 1];
		v[j] += r_origin[j];
	}

	EmitSkyGridVert(v, tc1, tc2);
}

#define SUBDIVISIONS	10

static void GL_DrawSkyGridFace (int axis, mesh_t *fte_restrict mesh)
{
	int i, j;
	float s, t;

	float fstep = 2.0 / SUBDIVISIONS;

	for (i = 0; i < SUBDIVISIONS; i++)
	{
		s = (float)(i*2 - SUBDIVISIONS) / SUBDIVISIONS;

		if (s + fstep < skymins[0][axis] || s > skymaxs[0][axis])
			continue;

		for (j = 0; j < SUBDIVISIONS; j++)
		{
			t = (float)(j*2 - SUBDIVISIONS) / SUBDIVISIONS;

			if (t + fstep < skymins[1][axis] || t > skymaxs[1][axis])
				continue;

			mesh->indexes[mesh->numindexes++] = mesh->numvertexes+0;
			mesh->indexes[mesh->numindexes++] = mesh->numvertexes+1;
			mesh->indexes[mesh->numindexes++] = mesh->numvertexes+2;
			mesh->indexes[mesh->numindexes++] = mesh->numvertexes+0;
			mesh->indexes[mesh->numindexes++] = mesh->numvertexes+2;
			mesh->indexes[mesh->numindexes++] = mesh->numvertexes+3;

			MakeSkyGridVec2 (s,			t,			axis, mesh->xyz_array[mesh->numvertexes], mesh->st_array[mesh->numvertexes], mesh->lmst_array[0][mesh->numvertexes]); mesh->numvertexes++;
			MakeSkyGridVec2 (s,			t + fstep,	axis, mesh->xyz_array[mesh->numvertexes], mesh->st_array[mesh->numvertexes], mesh->lmst_array[0][mesh->numvertexes]); mesh->numvertexes++;
			MakeSkyGridVec2 (s + fstep, t + fstep,	axis, mesh->xyz_array[mesh->numvertexes], mesh->st_array[mesh->numvertexes], mesh->lmst_array[0][mesh->numvertexes]); mesh->numvertexes++;
			MakeSkyGridVec2 (s + fstep, t,			axis, mesh->xyz_array[mesh->numvertexes], mesh->st_array[mesh->numvertexes], mesh->lmst_array[0][mesh->numvertexes]); mesh->numvertexes++;
		}
	}
}

static void GL_DrawSkyGrid (texnums_t *tex)
{
	static entity_t skyent;
	static batch_t b;
	static mesh_t skymesh, *meshptr=&skymesh;

	vecV_t coords[SUBDIVISIONS*SUBDIVISIONS*4*6];
	vec2_t texcoords1[SUBDIVISIONS*SUBDIVISIONS*4*6];
	vec2_t texcoords2[SUBDIVISIONS*SUBDIVISIONS*4*6];
	index_t indexes[SUBDIVISIONS*SUBDIVISIONS*6*6];

	int i;
	float time = cl.gametime+realtime-cl.gametimemark;

	speedscale1 = time*8;
	speedscale1 -= (int)speedscale1 & ~127;
	speedscale2 = time*16;
	speedscale2 -= (int)speedscale2 & ~127;

	skymesh.indexes = indexes;
	skymesh.st_array = texcoords1;
	skymesh.lmst_array[0] = texcoords2;
	skymesh.xyz_array = coords;
	skymesh.numindexes = 0;
	skymesh.numvertexes = 0;

	for (i = 0; i < 6; i++)
	{
		if ((skymins[0][i] >= skymaxs[0][i]	|| skymins[1][i] >= skymaxs[1][i]))
			continue;
		GL_DrawSkyGridFace (i, &skymesh);
	}

	VectorCopy(r_refdef.vieworg, skyent.origin);
	skyent.axis[0][0] = 1;
	skyent.axis[0][1] = 0;
	skyent.axis[0][2] = 0;
	skyent.axis[1][0] = 0;
	skyent.axis[1][1] = 1;
	skyent.axis[1][2] = 0;
	skyent.axis[2][0] = 0;
	skyent.axis[2][1] = 0;
	skyent.axis[2][2] = 1;
	skyent.scale = 1;

	if (!skygridface)
		skygridface = R_RegisterShader("skygridface", SUF_NONE,
				"{\n"
					"program default2d\n"
					"{\n"
						"map $diffuse\n"
						"nodepth\n"	//don't write depth. this stuff is meant to be an infiniteish distance away.
					"}\n"
					"{\n"
						"map $fullbright\n"
						"blendfunc blend\n"
						"nodepth\n"	//don't write depth. this stuff is meant to be an infiniteish distance away.
					"}\n"
				"}\n"
			);

//FIXME: We should use the skybox clipping code and split the sphere into 6 sides.
	b.meshes = 1;
	b.firstmesh = 0;
	b.mesh = &meshptr;
	b.ent = &skyent;
	b.shader = skygridface;
	b.skin = tex;
	b.texture = NULL;
	b.vbo = NULL;
	BE_SubmitBatch(&b);
}

/*
==============
R_DrawSkyBox
==============
*/
static int	skytexorder[6] = {0,2,1,3,4,5};
static void GL_DrawSkyBox (texid_t *texnums, const float *tscale, batch_t *s)
{
	int i;

	vecV_t skyface_vertex[4];
	vec2_t skyface_texcoord[4];
	index_t skyface_index[6] = {0, 1, 2, 0, 2, 3};
	extern cvar_t r_autoexposure_sky;	//FTESurf Patch 1764: the exposure, as Source scales its sky
	float ex = r_autoexposure_sky.value;
	vec4_t skyface_colours[4] = {{ex,ex,ex,1},{ex,ex,ex,1},{ex,ex,ex,1},{ex,ex,ex,1}};
	mesh_t skyfacemesh = {0};

	if (cl.skyrotate)
	{
		for (i=0 ; i<6 ; i++)
		{
			if (skymins[0][i] < skymaxs[0][i]
				&& skymins[1][i] < skymaxs[1][i])
					break;

			skymins[0][i] = -1;	//fully visible
			skymins[1][i] = -1;
			skymaxs[0][i] = 1;
			skymaxs[1][i] = 1;
		}
		if (i == 6)
			return;	//can't see anything
		for ( ; i<6 ; i++)
		{
			skymins[0][i] = -1;
			skymins[1][i] = -1;
			skymaxs[0][i] = 1;
			skymaxs[1][i] = 1;
		}
	}

	skyfacemesh.indexes = skyface_index;
	skyfacemesh.st_array = skyface_texcoord;
	skyfacemesh.xyz_array = skyface_vertex;
	skyfacemesh.colors4f_array[0] = skyface_colours;
	skyfacemesh.numindexes = 6;
	skyfacemesh.numvertexes = 4;

	//FTESurf Patch 2180: tested but not written, as GL's nodepth skybox: written at the program's 0.9999 (about 20,000
	//units with the infinite projection) it hid farther depth-tested draws, bhop_eazy's sun glow sprite at 59,000.
	if (!skyboxface && qrenderer == QR_VULKAN)
		skyboxface = R_RegisterShader("skyboxface_vk", SUF_NONE,
			"{\n cull disable\n program vmt/skyface\n {\n map $diffuse\n depthfunc lequal\n nodepth\n }\n }\n");
	if (!skyboxface)
		skyboxface = R_RegisterShader("skyboxface", SUF_NONE,
				"{\n"
					"program default2d\n"
					"{\n"
						"map $diffuse\n"
						"nodepth\n"	//don't write depth. this stuff is meant to be an infiniteish distance away.
					"}\n"
				"}\n"
			);

	for (i=0 ; i<6 ; i++)
	{
		if (skymins[0][i] >= skymaxs[0][i]
		|| skymins[1][i] >= skymaxs[1][i])
			continue;

		GL_MakeSkyVec (skymins[0][i], skymins[1][i], i, skyface_vertex[0], skyface_texcoord[0]);
		GL_MakeSkyVec (skymins[0][i], skymaxs[1][i], i, skyface_vertex[1], skyface_texcoord[1]);
		GL_MakeSkyVec (skymaxs[0][i], skymaxs[1][i], i, skyface_vertex[2], skyface_texcoord[2]);
		GL_MakeSkyVec (skymaxs[0][i], skymins[1][i], i, skyface_vertex[3], skyface_texcoord[3]);

		/*
		ftesurf (P181): Source's "$basetexturetransform ... scale 1 2" on a
		half-height side face.  GL_MakeSkyVec emits tc[1] = 1-t, so 0 is the TOP
		of the face -- the same origin the transform assumes (its center is 0 0)
		-- and scaling T by 2 therefore puts the 2:1 image in the top half and
		leaves CLAMPT to smear its last row over the bottom, which is exactly
		what Source draws.  The faces are already loaded IF_CLAMP in
		Shader_ParseSkySides, so sampling past 1.0 needs nothing else.
		*/
		if (tscale && tscale[skytexorder[i]] != 1 && tscale[skytexorder[i]] > 0)
		{
			float sc = tscale[skytexorder[i]];
			skyface_texcoord[0][1] *= sc;
			skyface_texcoord[1][1] *= sc;
			skyface_texcoord[2][1] *= sc;
			skyface_texcoord[3][1] *= sc;
		}

		skyboxface->defaulttextures->base = texnums[skytexorder[i]];
		R_DrawSkyMesh(s, &skyfacemesh, skyboxface);
	}
}

//FTESurf Patch 1192: all six faces whole, from the sky's own face images (texnums) or with a
//shader that samples by direction (a cubemap or equirect forcedsky).
static void GL_DrawSkyBoxFull (batch_t *s, texid_t *texnums, const float *tscale, shader_t *shader)
{
	int i;
	vecV_t v[4];
	vec2_t tc[4];
	index_t idx[6] = {0, 1, 2, 0, 2, 3};
	extern cvar_t r_autoexposure_sky;	//FTESurf Patch 1764
	float ex = r_autoexposure_sky.value;
	vec4_t col[4] = {{ex,ex,ex,1},{ex,ex,ex,1},{ex,ex,ex,1},{ex,ex,ex,1}};
	mesh_t m = {0};

	for (i = 0; i < 6; i++)
	{
		skymins[0][i] = skymins[1][i] = -1;
		skymaxs[0][i] = skymaxs[1][i] = 1;
	}
	if (texnums)
	{
		GL_DrawSkyBox(texnums, tscale, s);
		return;
	}
	m.indexes = idx;
	m.st_array = tc;
	m.xyz_array = v;
	m.colors4f_array[0] = col;
	m.numindexes = 6;
	m.numvertexes = 4;
	for (i = 0; i < 6; i++)
	{
		GL_MakeSkyVec(-1, -1, i, v[0], tc[0]);
		GL_MakeSkyVec(-1,  1, i, v[1], tc[1]);
		GL_MakeSkyVec( 1,  1, i, v[2], tc[2]);
		GL_MakeSkyVec( 1, -1, i, v[3], tc[3]);
		R_DrawSkyMesh(s, &m, shader);
	}
}

//===============================================================

/*
=============
R_InitSky

A sky image is 256*128 and comprises two logical textures.
the left is the transparent/blended part. the right is the opaque/background part.
==============
*/
void R_InitSky (shader_t *shader, const char *skyname, uploadfmt_t fmt, qbyte *src, unsigned int width, unsigned int height)
{
	int			i, j, p;
	unsigned	*temp;
	unsigned	transpix, alphamask;
	int			r, g, b;
	unsigned	*rgba;
	char name[MAX_QPATH*2];

	unsigned int stride = width;
	width /= 2;

	if (width < 1 || height < 1 || stride != width*2 || !src)
		return;

	//try to load dual-layer-single-image skies.
	//this is always going to be lame special case crap
	if (gl_load24bit.ival)
	{
		size_t filesize = 0;
		qbyte *filedata = NULL;
		if (!filedata)
		{
			Q_snprintfz(name, sizeof(name), "textures/%s.tga", skyname);
			filedata = FS_LoadMallocFile(name, &filesize);
		}
		if (!filedata)
		{
			Q_snprintfz(name, sizeof(name), "textures/%s.png", skyname);
			filedata = FS_LoadMallocFile(name, &filesize);
		}

		if (filedata)
		{
			int imagewidth, imageheight;
			uploadfmt_t format;	//fixme, if this has no alpha, is it worth all this code?
			unsigned int *imagedata = (unsigned int*)ReadRawImageFile(filedata, filesize, &imagewidth, &imageheight, &format, true, name);
			Z_Free(filedata);

			if (imagedata && !(imagewidth&1))
			{
				imagewidth>>=1;

				temp = BZF_Malloc(imagewidth*imageheight*sizeof(*temp));
				if (temp)
				{
					for (i=0 ; i<imageheight ; i++)
						for (j=0 ; j<imagewidth ; j++)
						{
							temp[i*imagewidth+j] = imagedata[i*(imagewidth<<1)+j+imagewidth];
						}
					Q_snprintfz(name, sizeof(name), "%s_solid", skyname);
					Q_strlwr(name);
					shader->defaulttextures->base = R_LoadReplacementTexture(name, NULL, IF_NOALPHA, temp, imagewidth, imageheight, TF_RGBX32);

					for (i=0 ; i<imageheight ; i++)
						for (j=0 ; j<imagewidth ; j++)
						{
							temp[i*imagewidth+j] = imagedata[i*(imagewidth<<1)+j];
						}
					BZ_Free(imagedata);
					Q_snprintfz(name, sizeof(name), "%s_alpha:%s_trans", skyname, skyname);
					Q_strlwr(name);
					shader->defaulttextures->fullbright = R_LoadReplacementTexture(name, NULL, 0, temp, imagewidth, imageheight, TF_RGBA32);
					BZ_Free(temp);
					return;
				}
			}
			BZ_Free(imagedata);
		}
	}

	if (fmt & PTI_FULLMIPCHAIN)
	{	//input is expected to make sense...
		qbyte *front, *back;
		unsigned int bb, bw, bh, bd;
		unsigned int w, h, y;
		fmt = fmt&~PTI_FULLMIPCHAIN;
		Image_BlockSizeForEncoding(fmt, &bb, &bw, &bh, &bd);

		w = (width+bw-1)/bw;
		h = (height+bh-1)/bh;
		//d = (depth+bd-1)/bd;

		back = BZ_Malloc(bb*w*2*h);
		front = back + bb*w*h;
		for (y = 0; y < h; y++)
		{
			memcpy(back + bb*y*w, src + bb*(y*w*2+w), w*bb);
			memcpy(front + bb*y*w, src + bb*(y*w*2), w*bb);
		}
		if (!shader->defaulttextures->base)
		{
			Q_snprintfz(name, sizeof(name), "%s_solid", skyname);
			Q_strlwr(name);
			shader->defaulttextures->base = R_LoadReplacementTexture(name, NULL, IF_NOALPHA, back, width, height, fmt);
		}
		if (!shader->defaulttextures->fullbright)
		{	//FIXME: support _trans
			Q_snprintfz(name, sizeof(name), "%s_alpha:%s_trans", skyname, skyname);
			Q_strlwr(name);
			shader->defaulttextures->fullbright = R_LoadReplacementTexture(name, NULL, 0, front, width, height, fmt);
		}
		BZ_Free(back);
	}
	else
	{
		temp = BZ_Malloc(width*height*sizeof(*temp));

		// make an average value for the back to avoid
		// a fringe on the top level

		r = g = b = 0;
		for (i=0 ; i<height ; i++)
			for (j=0 ; j<width ; j++)
			{
				p = src[i*stride + j + width];
				rgba = &d_8to24rgbtable[p];
				temp[(i*width) + j] = *rgba;
				r += ((qbyte *)rgba)[0];
				g += ((qbyte *)rgba)[1];
				b += ((qbyte *)rgba)[2];
			}

		if (!shader->defaulttextures->base)
		{
			Q_snprintfz(name, sizeof(name), "%s_solid", skyname);
			Q_strlwr(name);
			shader->defaulttextures->base = R_LoadReplacementTexture(name, NULL, IF_NOALPHA, temp, width, height, TF_RGBX32);
		}

		if (!shader->defaulttextures->fullbright)
		{
			//fixme: use premultiplied alpha here.
			((qbyte *)&transpix)[0] = r/(width*height);
			((qbyte *)&transpix)[1] = g/(width*height);
			((qbyte *)&transpix)[2] = b/(width*height);
			((qbyte *)&transpix)[3] = 0;
			alphamask = r_skycloudalpha.value*255;
			alphamask = ((bound(0, alphamask, 0xff)<<24) | 0x00ffffff);
			alphamask = LittleLong(alphamask);
			for (i=0 ; i<height ; i++)
				for (j=0 ; j<width ; j++)
				{
					p = src[i*stride + j];
					if (p == 0)
						temp[(i*width) + j] = transpix;
					else
						temp[(i*width) + j] = d_8to24rgbtable[p] & alphamask;
				}

			//FIXME: support _trans
			Q_snprintfz(name, sizeof(name), "%s_alpha:%s_trans", skyname, skyname);
			Q_strlwr(name);
			shader->defaulttextures->fullbright = R_LoadReplacementTexture(name, NULL, 0, temp, width, height, TF_RGBA32);
		}
		BZ_Free(temp);
	}
}

void R_Sky_Register(void)
{
	const char *groupname = "Skies";
	Cvar_Register (&r_skycloudalpha,		groupname);
	Cvar_Register (&r_fastsky,				groupname);
	Cvar_Register (&r_fastskycolour,		groupname);
	Cvar_Register (&r_skyfog,				groupname);
	Cvar_Register (&r_sky_forcedepth,	groupname);
	Cvar_Register (&r_sky_forcedepth_push,	groupname);	//FTESurf Patch 768
	Cvar_Register (&r_sky_forcedepth_scale,	groupname);	//Patch 990
	Cvar_Register (&r_skyboxname,			groupname);
	Cvar_Register (&r_skybox_default,		groupname);	//FTESurf Patch 211
	Cvar_Register (&r_skyroom_fullbox,		groupname);	//FTESurf Patch 1192
	Cvar_Register (&r_skyroom_scale,		groupname);	//FTESurf Patch 1237
	Cvar_Register (&r_skybox_full,			groupname);	//FTESurf Patch 1237
	Cvar_Register (&r_skybox_orientation,	groupname);
	Cvar_Register (&r_skybox_autorotate,	groupname);
	Cvar_Register (&gl_skyboxdist,			groupname);

	//nettest Patch 126.  Not a sky cvar, but this is the renderer-cvar
	//registration point that gl_hlmdl.c can reach without adding an init hook of
	//its own, and R_Sky_Register runs unconditionally on every renderer start.
	{
		extern cvar_t r_hlmdl_seqblend;
		extern cvar_t r_hlmdl_seqblend_time;
		extern cvar_t r_hlmdl_atlasmips;
		Cvar_Register (&r_hlmdl_seqblend,	"Half-Life models");
		Cvar_Register (&r_hlmdl_seqblend_time,	"Half-Life models");
		Cvar_Register (&r_hlmdl_atlasmips,	"Half-Life models");
	}

	Cmd_AddCommandAD("sky", R_ForceSky_f, R_ForceSky_c, "For compat with Quakespasm, please use r_skybox.");	//QS compat
	Cmd_AddCommandAD("loadsky", R_ForceSky_f, R_ForceSky_c, "For compat with DarkPlaces, please use r_skybox.");
	Cmd_AddCommandD ("listskyboxes", R_ListSkyBoxes_f, "Displays a list of available custom skyboxes that can be set with r_skybox, type or click an entry.");
}
#endif
