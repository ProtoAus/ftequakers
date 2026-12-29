
//a note about dedicated servers:
//In the server-side gamecode, a couple of q1 extensions require knowing something about models.
//So we load models serverside, if required.

//things we need:
//tag/bone names and indexes so we can have reasonable modding with tags. :)
//tag/bone positions so we can shoot from the actual gun or other funky stuff
//vertex positions so we can trace against the mesh rather than the bbox.

//we use the gl renderer's model code because it supports more sorts of models than the sw renderer. Sad but true.




#include "quakedef.h"
#include "glquake.h"
#ifndef SERVERONLY

#include "com_mesh.h"
#include <float.h>

#if defined(RTLIGHTS)
static int numProjectedShadowVerts;
static vec3_t *ProjectedShadowVerts;
static int numFacing;
static qbyte *triangleFacing;
#endif

//FIXME
typedef struct
{
	float		scale[3];	// multiply qbyte verts by this
	float		translate[3];	// then add this
	char		name[16];	// frame name from grabbing
	dtrivertx_t	verts[1];	// variable sized
} dmd2aliasframe_t;



/*FTESurf Patch 2765: where on the screen an unposed alias surface can put pixels, for a Refract pane's screen copy. From
  the vertices its indices use: a .mdl header's own bounds can leave geometry out.*/
#define ALIASBOXES 256u
static struct
{
	const vecV_t *xyz;
	const index_t *indexes;
	int numverts, numindexes;
	vec3_t mins, maxs;
} r_aliasboxes[ALIASBOXES];
void R_AliasBoxesForget(void)
{	//a mesh goes away: its arrays' addresses can come back with another's vertices
	memset(r_aliasboxes, 0, sizeof(r_aliasboxes));
}
//rect: left, top, right, bottom in the view's framebuffer pixels, inside r_refdef.pxrect. False when it can't be told.
qboolean R_AliasScreenRect(const batch_t *batch, const float *mvp, int *rect)
{
#ifdef SKELETALMODELS
	const entity_t *e = batch->ent;
	const galiasinfo_t *inf;
	unsigned int n = batch->user.alias.surfrefs[0], i, j, slot;
	float lo[2] = {FLT_MAX, FLT_MAX}, hi[2] = {-FLT_MAX, -FLT_MAX};
	vec3_t mins, maxs;

	if (batch->buildmeshes != R_GAlias_DrawBatch || !e || !e->model || e->model->type != mod_alias ||
		(e->flags & (RF_PORTALSLICE | RF_DEPTHHACK | RF_WEAPONMODEL | RF_VIEWFOV)) || e->fatness)
		return false;
	for (inf = Mod_Extradata(e->model); inf && n--; )
		inf = inf->nextsurf;
	if (!inf || !inf->ofs_skel_xyz || inf->ofs_skel_weight || inf->nummorphs || inf->numverts <= 0 || inf->numindexes <= 0)
		return false;	//only what Alias_GAliasBuildMesh hands on as it is
	slot = (unsigned int)((quintptr_t)inf->ofs_indexes >> 4) * 2654435761u >> 24;	//0 to 255
	if (r_aliasboxes[slot].xyz != inf->ofs_skel_xyz || r_aliasboxes[slot].indexes != inf->ofs_indexes ||
		r_aliasboxes[slot].numverts != inf->numverts || r_aliasboxes[slot].numindexes != inf->numindexes)
	{
		r_aliasboxes[slot].xyz = NULL;
		ClearBounds(mins, maxs);
		for (i = 0; i < inf->numindexes; i++)
		{
			const float *v = inf->ofs_skel_xyz[inf->ofs_indexes[i]];
			for (j = 0; j < 3; j++)
			{
				if (!(v[j] > -1e6f && v[j] < 1e6f))
					return false;
				mins[j] = min(mins[j], v[j]);
				maxs[j] = max(maxs[j], v[j]);
			}
		}
		VectorCopy(mins, r_aliasboxes[slot].mins);
		VectorCopy(maxs, r_aliasboxes[slot].maxs);
		r_aliasboxes[slot].xyz = inf->ofs_skel_xyz;
		r_aliasboxes[slot].indexes = inf->ofs_indexes;
		r_aliasboxes[slot].numverts = inf->numverts;
		r_aliasboxes[slot].numindexes = inf->numindexes;
	}
	for (i = 0; i < 8; i++)
	{
		vec4_t v, c;
		v[0] = (i&1) ? r_aliasboxes[slot].maxs[0] : r_aliasboxes[slot].mins[0];
		v[1] = (i&2) ? r_aliasboxes[slot].maxs[1] : r_aliasboxes[slot].mins[1];
		v[2] = (i&4) ? r_aliasboxes[slot].maxs[2] : r_aliasboxes[slot].mins[2];
		v[3] = 1;
		Matrix4x4_CM_Transform4(mvp, v, c);
		if (!(c[3] >= 1))
			return false;	//at or behind the eye
		for (j = 0; j < 2; j++)
		{
			float f = c[j] / c[3];
			f = bound(-2, f, 2);
			lo[j] = min(lo[j], f);
			hi[j] = max(hi[j], f);
		}
	}
	//3 pixels to spare: rounding, a multisampled edge, a camera shifted within its pixel
	rect[0] = r_refdef.pxrect.x + (int)floor((lo[0] + 1) * 0.5f * r_refdef.pxrect.width) - 3;
	rect[1] = r_refdef.pxrect.y + (int)floor((1 - hi[1]) * 0.5f * r_refdef.pxrect.height) - 3;
	rect[2] = r_refdef.pxrect.x + (int)ceil((hi[0] + 1) * 0.5f * r_refdef.pxrect.width) + 3;
	rect[3] = r_refdef.pxrect.y + (int)ceil((1 - lo[1]) * 0.5f * r_refdef.pxrect.height) + 3;
	rect[0] = bound(r_refdef.pxrect.x, rect[0], r_refdef.pxrect.x + r_refdef.pxrect.width);
	rect[1] = bound(r_refdef.pxrect.y, rect[1], r_refdef.pxrect.y + r_refdef.pxrect.height);
	rect[2] = bound(rect[0], rect[2], r_refdef.pxrect.x + r_refdef.pxrect.width);
	rect[3] = bound(rect[1], rect[3], r_refdef.pxrect.y + r_refdef.pxrect.height);
	return true;
#else
	return false;
#endif
}

extern cvar_t gl_part_flame, r_fullbrightSkins, r_fb_models, ruleset_allow_fbmodels, gl_overbright_models, r_viewmodel_maxlight, r_modellight_fallback, r_modellight_cache;
extern cvar_t r_viewmodel_lightrate, r_modellight_moverate, r_srclight;
extern cvar_t r_propvertexlight, r_propvertexlight_minlight, r_prop_minlight;	//nettest: baked static-prop per-vertex lighting + world-model minlight floor
extern cvar_t r_showhitboxes;	//nettest: per-bone hitbox overlay for GoldSrc studio models
extern cvar_t r_noaliasshadows;
extern cvar_t r_lodscale, r_lodbias;
extern cvar_t r_model_mincoverage;	//nettest Patch 100: screen-coverage entity cull
extern cvar_t r_batchsort;	//FTESurf Patch 831
extern cvar_t mod_quake_nearest;	//FTESurf Patch 2294
extern unsigned int Mod_PlayerSkinFilter(const model_t *mod);
#if defined(VKQUAKE) && defined(RTLIGHTS)
extern qboolean VKBE_SourceAliasBatches(unsigned int entindex, entity_t *ent, batch_t **batches);
#endif

extern cvar_t gl_ati_truform;
extern cvar_t r_vertexdlights;
extern cvar_t mod_md3flags;
//extern cvar_t r_skin_overlays;
extern cvar_t r_globalskin_first, r_globalskin_count;

#ifndef SERVERONLY
static hashtable_t skincolourmapped;

//q3 .skin support
static skinfile_t **registeredskins;
static skinid_t numregisteredskins;
struct cctx_s
{
	texid_t diffuse;
	int width;
	int height;
};
void Mod_FlushSkin(skinid_t id)
{
#ifdef QWSKINS
	skinfile_t *sk;
	id--;
	if (id >= numregisteredskins)
		return;	//invalid!
	sk = registeredskins[id];
	if (!sk)
		return;
	sk->qwskin = NULL;
#endif
}
void Mod_WipeSkin(skinid_t id, qboolean force)
{
	//FIXME: skin objects should persist for a frame.
	skinfile_t *sk;
	int i;
	id--;
	if (id >= numregisteredskins)
		return;	//invalid!
	sk = registeredskins[id];
	if (!sk)
		return;
	if (!force && --sk->refcount > 0)
		return; //still in use.
	registeredskins[id] = NULL;

	for (i = 0; i < sk->nummappings; i++)
	{
		if (sk->mappings[i].needsfree)
		{
			Image_UnloadTexture(sk->mappings[i].texnums.base);
			sk->mappings[i].texnums.base = r_nulltex;
		}
		R_UnloadShader(sk->mappings[i].shader);
	}
	Z_Free(sk);
}
static void Mod_WipeAllSkins(qboolean final)
{
	skinid_t id;
	if (final)
	{
		for (id = 0; id < numregisteredskins; )
			Mod_WipeSkin(++id, true);
		Z_Free(registeredskins);
		registeredskins = NULL;
		numregisteredskins = 0;
	}
	else
	{
		for (id = 0; id < numregisteredskins; )
			Mod_FlushSkin(++id);
	}
}
skinfile_t *Mod_LookupSkin(skinid_t id)
{
	id--;
	if (id < numregisteredskins)
		return registeredskins[id];
	return NULL;
}
struct composeline_s
{
	shader_t *sourceimg;

	vec2_t pos, size;
	vec4_t tc;
	vec4_t rgba;
};
static void Mod_ParseComposeLine(char *texture, struct composeline_s *line)
{
	int l;
	char *s, tname[MAX_QPATH];
	for (s = texture; *s; s++)
	{
		if (*s == '@' || *s == ':' || *s == '?' || *s == '*')
			break;
	}

	l = s - texture;
	if (l > MAX_QPATH-1)
		l = MAX_QPATH-1;
	memcpy(tname, texture, l);
	tname[l] = 0;

	//load the image and set some default sizes, etc.
	if (*tname)
		line->sourceimg = R2D_SafeCachePic(tname);
	else
		line->sourceimg = NULL;

	Vector2Set(line->pos, 0, 0);
	Vector2Set(line->size, -1, -1);
	Vector4Set(line->tc, 0, 0, 1, 1);
	Vector4Set(line->rgba, 1, 1, 1, 1);

	while(*s)
	{
		switch(*s)
		{
		case '@':
			line->pos[0] = strtod(s+1, &s); 
			if (*s == ',')
				s++;
			line->pos[1] = strtod(s, &s); 
			break;
		case ':':
			line->size[0] = strtod(s+1, &s); 
			if (*s == ',')
				s++;
			line->size[1] = strtod(s, &s); 
			break;
		case '$':
			line->tc[0] = strtod(s+1, &s); 
			if (*s == ',')
				s++;
			line->tc[1] = strtod(s, &s);
			if (*s == ',')
				s++;
			line->tc[2] = strtod(s, &s); 
			if (*s == ',')
				s++;
			line->tc[3] = strtod(s, &s); 
			break;
		case '?':
			line->rgba[0] = strtod(s+1, &s); 
			if (*s == ',')
				s++;
			line->rgba[1] = strtod(s, &s); 
			if (*s == ',')
				s++;
			line->rgba[2] = strtod(s, &s); 
			if (*s == ',')
				s++;
			line->rgba[3] = strtod(s, &s);
			break;
//		case '*':
//			break;
		default:
			s+=strlen(s);	//some sort of error or other thing we don't support
			break;
		}
	}
}
static void Mod_ComposeSkin(char *texture, struct cctx_s *cctx, struct composeline_s *line)
{
	int iw=0, ih=0;

	if (!line->sourceimg || R_GetShaderSizes(line->sourceimg, &iw, &ih, false) != 1)	//no shader? no point in doing anything.
	{
		iw = ih = 0;
		line->sourceimg = NULL;
	}
	if (line->size[0] < 0)
		line->size[0] = iw;
	if (line->size[1] < 0)
		line->size[1] = ih;

	if (line->size[0]>0 && line->size[1]>0)
	{
		//create a render target if one is not already selected
		if (!TEXVALID(cctx->diffuse))
		{
			if (R2D_Flush)
				R2D_Flush();

			strcpy(r_refdef.rt_destcolour[0].texname, "-");
			cctx->width = line->pos[0]+line->size[0];
			cctx->height = line->pos[1]+line->size[1];
			cctx->diffuse = R2D_RT_Configure(r_refdef.rt_destcolour[0].texname, cctx->width, cctx->height, TF_RGBA32, RT_IMAGEFLAGS);
			BE_RenderToTextureUpdate2d(true);
		}

		if (line->sourceimg)
		{
			R2D_ImageColours(line->rgba[0],line->rgba[1],line->rgba[2],line->rgba[3]);
			R2D_Image(line->pos[0], line->pos[1], line->size[0], line->size[1], line->tc[0], line->tc[1], line->tc[2], line->tc[3], line->sourceimg);
		}
	}

	if (R2D_Flush)
		R2D_Flush();
	R_UnloadShader(line->sourceimg);	//we're done with it now
}
//create a new skin with explicit name and text. even if its already loaded. this means you can free it safely.
skinid_t Mod_ReadSkinFile(const char *skinname, const char *skintext)
{
	skinid_t id;
	char *nl;
	skinfile_t *skin;
	char shadername[MAX_QPATH];

	for (id = 0; id < numregisteredskins; id++)
	{
		if (!registeredskins[id])
			break;
	}
	if (id == numregisteredskins)
	{	
		int newn = numregisteredskins + 64;
		registeredskins = BZ_Realloc(registeredskins, sizeof(*registeredskins) * newn);
		memset(registeredskins + numregisteredskins, 0, (newn-numregisteredskins)*sizeof(*registeredskins));
		numregisteredskins = newn;
	}

	skin = Z_Malloc(sizeof(*skin) - sizeof(skin->mappings) + sizeof(skin->mappings[0])*4);
	skin->refcount++;
	skin->maxmappings = 4;
	Q_strncpyz(skin->skinname, skinname, sizeof(skin->skinname));
#ifdef QWSKINS
	skin->q1lower = Q1UNSPECIFIED;
	skin->q1upper = Q1UNSPECIFIED;
#ifdef HEXEN2
	skin->h2class = Q1UNSPECIFIED;
#endif
#endif


	while(skintext)
	{
		if (skin->nummappings == skin->maxmappings)
		{
			skin->maxmappings += 4;
			skin = BZ_Realloc(skin, sizeof(*skin) - sizeof(skin->mappings) + sizeof(skin->mappings[0])*skin->maxmappings);
		}

		skintext = COM_ParseToken(skintext, ",");
		if (!skintext)
			break;
		if (!strcmp(com_token, "replace"))
		{
			skintext = COM_ParseToken(skintext, NULL);

			if (com_tokentype != TTP_LINEENDING)
			{
				Q_strncpyz(skin->mappings[skin->nummappings].surface, com_token, sizeof(skin->mappings[skin->nummappings].surface));
				skintext = COM_ParseToken(skintext, NULL);
				Q_strncpyz(shadername, com_token, sizeof(shadername));
				skin->mappings[skin->nummappings].shader = R_RegisterSkin(NULL, shadername);
				R_BuildDefaultTexnums(NULL, skin->mappings[skin->nummappings].shader, 0);
				skin->mappings[skin->nummappings].texnums = *skin->mappings[skin->nummappings].shader->defaulttextures;
				skin->mappings[skin->nummappings].needsfree = false;
				skin->nummappings++;
			}
		}
		else if (!strcmp(com_token, "compose"))
		{
			skintext = COM_ParseToken(skintext, NULL);
			//body
			if (com_tokentype != TTP_LINEENDING)
			{
				size_t l,lines;
				struct composeline_s line[64];
				//fixme: this blocks waiting for the textures to load.
				struct cctx_s cctx;
				memset(&cctx, 0, sizeof(cctx));

				Q_strncpyz(skin->mappings[skin->nummappings].surface, com_token, sizeof(skin->mappings[skin->nummappings].surface));
				skintext = COM_ParseToken(skintext, NULL);
				Q_strncpyz(shadername, com_token, sizeof(shadername));
				skin->mappings[skin->nummappings].shader = R_RegisterSkin(NULL, shadername);
				R_BuildDefaultTexnums(NULL, skin->mappings[skin->nummappings].shader, 0);
				skin->mappings[skin->nummappings].texnums = *skin->mappings[skin->nummappings].shader->defaulttextures;

				//parse the lines, and start to load the various shaders.
				for(lines = 0;lines<countof(line);)
				{
					while(*skintext == ' ' || *skintext == '\t')
						skintext++;
					if (*skintext == '+')
						skintext++;
					else
						break;
					skintext = COM_Parse(skintext);
					Mod_ParseComposeLine(com_token, &line[lines++]);
				}
				//all the textures should be loading now... block while waiting for them (sucks)
				for (l = 0; l < lines; l++)
					R_GetShaderSizes(line[l].sourceimg, NULL, NULL, true);
				//okay, they're loaded, do the compose now.
				for (l = 0; l < lines; l++)
					Mod_ComposeSkin(com_token, &cctx, &line[l]);
				*r_refdef.rt_destcolour[0].texname = 0;
				BE_RenderToTextureUpdate2d(true);

				skin->mappings[skin->nummappings].needsfree = 1;
				skin->mappings[skin->nummappings].texnums.base = cctx.diffuse;
				skin->nummappings++;
			}
		}
		else if (!strcmp(com_token, "geomset") || !strcmp(com_token, "meshgroup"))
		{
			unsigned int set;
			skintext = COM_ParseToken(skintext, NULL);
			set = atoi(com_token);

			if (com_tokentype != TTP_LINEENDING)
			{
				skintext = COM_ParseToken(skintext, NULL);
				if (set < MAX_GEOMSETS)
					skin->geomset[set] = atoi(com_token);
			}
		}
		else if (!strncmp(com_token, "tag_", 4))
		{
			//ignore it. matches q3.
		}
#ifdef QWSKINS
		else if (!strcmp(com_token, "qwskin"))
		{
			skintext = COM_ParseToken(skintext, NULL);
			Q_strncpyz(skin->qwskinname, com_token, sizeof(skin->qwskinname));
		}
		else if (!strcmp(com_token, "q1lower"))
		{
			skintext = COM_ParseToken(skintext, NULL);
			if (!strncmp(com_token, "0x", 2))
				skin->q1lower = 0xff000000|strtoul(com_token+2, NULL, 16);
			else
				skin->q1lower = atoi(com_token);
		}
		else if (!strcmp(com_token, "q1upper"))
		{
			skintext = COM_ParseToken(skintext, NULL);
			if (!strncmp(com_token, "0x", 2))
				skin->q1upper = 0xff000000|strtoul(com_token+2, NULL, 16);
			else
				skin->q1upper = atoi(com_token);
		}
#ifdef HEXEN2
		else if (!strcmp(com_token, "h2class"))
		{
			skintext = COM_ParseToken(skintext, NULL);
			skin->h2class = atoi(com_token);
		}
#endif
#endif
		else
		{
			while(*skintext == ' ' || *skintext == '\t')
				skintext++;
			if (*skintext == ',')
			{
				Q_strncpyz(skin->mappings[skin->nummappings].surface, com_token, sizeof(skin->mappings[skin->nummappings].surface));
				skintext = COM_ParseToken(skintext+1, NULL);
				Q_strncpyz(shadername, com_token, sizeof(shadername));
				skin->mappings[skin->nummappings].shader = R_RegisterCustom (NULL, shadername, 0, Shader_DefaultSkin, NULL);
				R_BuildDefaultTexnums(NULL, skin->mappings[skin->nummappings].shader, 0);
				skin->mappings[skin->nummappings].texnums = *skin->mappings[skin->nummappings].shader->defaulttextures;
				skin->mappings[skin->nummappings].needsfree = false;
				skin->nummappings++;
			}
		}

		if (com_tokentype == TTP_LINEENDING || !skintext)
			continue;
		nl = strchr(skintext, '\n');
		if (!nl)
			skintext = skintext+strlen(skintext);
		else
			skintext = nl+1;
		if (!*skintext)
			break;
	}

	registeredskins[id] = skin;

#ifdef QWSKINS
	//warm it up, hopefully before its stictly necessary.
	if (*skin->qwskinname)
		Skin_Lookup (skin->qwskinname);
#endif

	return id+1;
}
//registers a skin. loads it if there's not one with that name already registered.
//returns 0 if it failed.
skinid_t Mod_RegisterSkinFile(const char *skinname)
{
	char *f;
	skinid_t id;
	//block duplicates
	for (id = 0; id < numregisteredskins; id++)
	{
		if (!registeredskins[id])
			continue;
		if (!strcmp(skinname, registeredskins[id]->skinname))
		{
			registeredskins[id]->refcount++;
			return id+1;
		}
	}
	f = FS_LoadMallocFile(skinname, NULL);
	if (!f)
		return 0;
	id = Mod_ReadSkinFile(skinname, f);
	Z_Free(f);
	return id;
}


//changes vertex lighting values
#if 0
static void R_GAliasApplyLighting(mesh_t *mesh, vec3_t org, vec3_t angles, float *colormod)
{
	int l, v;
	vec3_t rel;
	vec3_t dir;
	float dot, d, a;

	if (mesh->colors4f_array)
	{
		float l;
		int temp;
		int i;
		avec4_t *colours = mesh->colors4f_array;
		vec3_t *normals = mesh->normals_array;
		vec3_t ambient, shade;
		qbyte alphab = bound(0, colormod[3], 1);
		if (!mesh->normals_array)
		{
			mesh->colors4f_array = NULL;
			return;
		}

		VectorCopy(ambientlight, ambient);
		VectorCopy(shadelight, shade);

		for (i = 0; i < 3; i++)
		{
			ambient[i] *= colormod[i];
			shade[i] *= colormod[i];
		}


		for (i = mesh->numvertexes-1; i >= 0; i--)
		{
			l = DotProduct(normals[i], shadevector);

			temp = l*ambient[0]+shade[0];
			colours[i][0] = temp;

			temp = l*ambient[1]+shade[1];
			colours[i][1] = temp;

			temp = l*ambient[2]+shade[2];
			colours[i][2] = temp;

			colours[i][3] = alphab;
		}
	}

	if (r_vertexdlights.value && mesh->colors4f_array)
	{
		//don't include world lights
		for (l=rtlights_first ; l<RTL_FIRST; l++)
		{
			if (cl_dlights[l].radius)
			{
				VectorSubtract (cl_dlights[l].origin,
								org,
								dir);
				if (Length(dir)>cl_dlights[l].radius+mesh->radius)	//far out man!
					continue;

				rel[0] = -DotProduct(dir, currententity->axis[0]);
				rel[1] = -DotProduct(dir, currententity->axis[1]);	//quake's crazy.
				rel[2] = -DotProduct(dir, currententity->axis[2]);
	/*
				glBegin(GL_LINES);
				glVertex3f(0,0,0);
				glVertex3f(rel[0],rel[1],rel[2]);
				glEnd();
	*/
				for (v = 0; v < mesh->numvertexes; v++)
				{
					VectorSubtract(mesh->xyz_array[v], rel, dir);
					dot = DotProduct(dir, mesh->normals_array[v]);
					if (dot>0)
					{
						d = DotProduct(dir, dir);
						a = 1/d;
						if (a>0)
						{
							a *= 10000000*dot/sqrt(d);
							mesh->colors4f_array[v][0] += a*cl_dlights[l].color[0];
							mesh->colors4f_array[v][1] += a*cl_dlights[l].color[1];
							mesh->colors4f_array[v][2] += a*cl_dlights[l].color[2];
						}
	//					else
	//						mesh->colors4f_array[v][1] = 1;
					}
	//				else
	//					mesh->colors4f_array[v][2] = 1;
				}
			}
		}
	}
}
#endif
/*
void GL_GAliasFlushOneSkin(char *skinname)
{
	int i;
	bucket_t **l;
	galiascolourmapped_t *cm;
	for (i = 0; i < skincolourmapped.numbuckets; i++)
	{
		for(l = &skincolourmapped.bucket[i]; *l; )
		{
			cm = (*l)->data;
			if (strstr(cm->name, skinname))
			{
				*l = cm->bucket.next;
				BZ_Free(cm);
				continue;
			}
			l = &(*l)->next;
		}
	}
}*/

// Shared by consecutive immediate alias draws, like the alias mesh cache.
static mesh_t portalslice;
static int sliceverts, sliceindexes;

//final is set when the renderer is going down.
//if not set, this is mid-map, and everything should be regeneratable.
void R_GAliasFlushSkinCache(qboolean final)
{
	int i;
	bucket_t *b;
	if (final && sliceverts)
	{
		BZ_Free(portalslice.xyz_array);
		BZ_Free(portalslice.normals_array);
		BZ_Free(portalslice.snormals_array);
		BZ_Free(portalslice.tnormals_array);
		BZ_Free(portalslice.st_array);
		BZ_Free(portalslice.indexes);
		memset(&portalslice, 0, sizeof(portalslice));
		sliceverts = sliceindexes = 0;
	}
	for (i = 0; i < skincolourmapped.numbuckets; i++)
	{
		while((b = skincolourmapped.bucket[i]))
		{
			skincolourmapped.bucket[i] = b->next;
			BZ_Free(b->data);
		}
	}
	if (skincolourmapped.bucket)
		BZ_Free(skincolourmapped.bucket);
	skincolourmapped.bucket = NULL;
	skincolourmapped.numbuckets = 0;

#ifdef RTLIGHTS
	BZ_Free(ProjectedShadowVerts);
	ProjectedShadowVerts = NULL;
	numProjectedShadowVerts = 0;
	
	BZ_Free(triangleFacing);
	triangleFacing = NULL;
	numFacing = 0;
#endif

	Mod_WipeAllSkins(final);
}

//FTESurf Patch 1440: model_t's bodypart arrays (gl_model.h) are sized by hand
typedef char p1440_geomsets_match[(countof(((model_t*)0)->geomcount) == MAX_GEOMSETS) ? 1 : -1];

static shader_t *GL_ChooseSkin(galiasinfo_t *inf, model_t *model, int surfnum, entity_t *e, texnums_t **forcedtex)
{
	galiasskin_t *skins;
#ifdef QWSKINS
	shader_t *shader;
	qwskin_t *plskin = NULL;
	unsigned int subframe;
	unsigned int tc = e->topcolour, bc = e->bottomcolour;
#ifdef HEXEN2
	unsigned int pc = e->h2playerclass;
#else
	unsigned int pc = 0;
#endif
	qboolean generateupperlower = false;
	qboolean forced;
	extern int cl_playerindex;	//so I don't have to strcmp
#endif
	int frame;

	*forcedtex = NULL;
	/*q3 .skin files*/
	if (e->customskin)
	{
		skinfile_t *sk = Mod_LookupSkin(e->customskin);
		if (sk)
		{
			int i, fallback=-1;
			if (inf->geomset < MAX_GEOMSETS && sk->geomset[inf->geomset] != inf->geomid)
				return NULL;	//don't allow this surface to be drawn.
			for (i = 0; i < sk->nummappings; i++)
			{
				if (!strcmp(sk->mappings[i].surface, inf->surfacename))
				{
					*forcedtex = &sk->mappings[i].texnums;
					return sk->mappings[i].shader;
				}
				if (!*sk->mappings[i].surface)
					fallback = i;
			}
			if (fallback >= 0)
			{
				*forcedtex = &sk->mappings[fallback].texnums;
				return sk->mappings[fallback].shader;
			}
#ifdef QWSKINS
			if (sk->q1lower != Q1UNSPECIFIED)
				bc = e->bottomcolour = sk->q1lower;
			if (sk->q1upper != Q1UNSPECIFIED)
				tc = e->topcolour = sk->q1upper;
#ifdef HEXEN2
			if (sk->h2class != Q1UNSPECIFIED)
				pc = sk->h2class;
#endif
			if (!sk->qwskin && *sk->qwskinname)
				sk->qwskin = Skin_Lookup(sk->qwskinname);
			plskin = sk->qwskin;
#endif
		}
	}
	else if (inf->geomset < MAX_GEOMSETS)
	{	//FTESurf Patch 1440: a Source bodypart draws the model the entity's body picks; other formats keep id 0
		unsigned int want = 0, n = model->geomcount[inf->geomset];
		if (n)
			want = ((unsigned int)e->body / max(1u, model->geombase[inf->geomset])) % n;
		if (inf->geomid != want)
			return NULL;
	}


	/*hexen2 feature: global skins */
	if (inf->numskins < e->skinnum && e->skinnum >= r_globalskin_first.ival && e->skinnum < r_globalskin_first.ival+r_globalskin_count.ival)
	{
		shader_t *s;
		s = R_RegisterSkin(NULL, va("gfx/skin%d.lmp", e->skinnum));
		if (s)
		{
			if (!TEXVALID(s->defaulttextures->base))
				R_BuildDefaultTexnums(NULL, s, 0);
			return s;
		}
	}

#ifdef QWSKINS
	if ((e->model->engineflags & MDLF_NOTREPLACEMENTS) && !ruleset_allow_sensitive_texture_replacements.ival)
		forced = true;
	else
		forced = false;

	if (!gl_nocolors.ival || forced)
	{
		if (plskin && plskin->loadstate == SKIN_LOADING)
			plskin = NULL;
		else if (!plskin || plskin->loadstate != SKIN_LOADED)
		{
			if (e->playerindex >= 0 && e->playerindex <= MAX_CLIENTS)
			{
				//heads don't get skinned, only players (and weaponless players), they do still get recoloured.
				if (model==cl.model_precache[cl_playerindex]
#ifdef HAVE_LEGACY
					|| model==cl.model_precache_vwep[0]
#endif
				)
				{
					if (!cl.players[e->playerindex].qwskin)
						Skin_Find(&cl.players[e->playerindex]);
					plskin = cl.players[e->playerindex].qwskin;
				}
				else
					plskin = NULL;

				if (plskin && plskin->loadstate < SKIN_LOADED)
				{
					Skin_TryCache8(plskin);	//we're not going to use it, but make sure its status is updated when it is finally loaded..
					if (plskin->loadstate < SKIN_LOADED)
					{
						plskin = cl.players[e->playerindex].lastskin;
						if (!plskin || plskin->loadstate < SKIN_LOADED)
							return NULL;	//just wait for it to finish loading so we don't generate pointless skins.
					}
				}
				else
					cl.players[e->playerindex].lastskin = plskin;
			}
			else
				plskin = NULL;
		}

		if (forced || tc != TOP_DEFAULT || bc != BOTTOM_DEFAULT || plskin)
		{
			int			inwidth, inheight;
			int			tinwidth, tinheight;
			char *skinname;
			qbyte	*original;
			galiascolourmapped_t *cm;
			char hashname[512];

			if (!skincolourmapped.numbuckets)
			{
				int bucketcount = 256;
				void *buckets = BZ_Malloc(Hash_BytesForBuckets(bucketcount));
				memset(buckets, 0, Hash_BytesForBuckets(bucketcount));
				Hash_InitTable(&skincolourmapped, bucketcount, buckets);
			}

			if (!inf->numskins)
			{
				/*model has no skins*/
				skins = NULL;
				subframe = 0;
				shader = NULL;
			}
			else
			{
				skins = inf->ofsskins;
				if (e->skinnum >= 0 && e->skinnum < inf->numskins)
					skins += e->skinnum;

				if (!skins->numframes)
				{
					/*model has a skin, but has no framegroups*/
					skins = NULL;
					subframe = 0;
					shader = NULL;
				}
				else
				{
					subframe = cl.time*skins->skinspeed;
					subframe = subframe%skins->numframes;

					shader = skins->frame[subframe].shader;
				}
			}
			if (shader)
			{
				if (!plskin)
				{
					texnums_t *tex = shader->defaulttextures;
					//do this for the loading case too, in the hope that it'll avoid generating a per-player skin at all
					if ((tex->base && (tex->base->status == TEX_LOADING)) ||
						(tex->loweroverlay && (tex->loweroverlay->status == TEX_LOADING || tex->loweroverlay->status == TEX_LOADED)) ||
						(tex->upperoverlay && (tex->upperoverlay->status == TEX_LOADING || tex->upperoverlay->status == TEX_LOADED)))
						return shader;
					//if we've got a replacement texture (read: its size differs from the proper skin size) then don't use the base texels for colourmapping.
					if (tex->base && skins &&
						(tex->base->width!=skins->skinwidth || tex->base->height!=skins->skinheight))
						return shader;
				}
				if ((shader->flags & SHADER_HASTOPBOTTOM) && !h2playertranslations)
				{	//this shader will try to do top+bottom colours. this means we can generate only a black image, with separate top+bottom textures.
					tc = 0xfe000000;
					bc = 0xfe000000;
					generateupperlower = true;
				}
				if (!skins || !skins->numframes || !skins->frame[subframe].texels)
				{	//no top/bottom colourmapping possible here. don't cache a million different values.
					tc = 0xfe000000;
					bc = 0xfe000000;
					generateupperlower = true;
				}
			}

			if (plskin)
			{
				snprintf(hashname, sizeof(hashname), "%s$%s$%i", model->name, plskin->name, surfnum);
				skinname = hashname;
			}
			else if (surfnum)
			{
				snprintf(hashname, sizeof(hashname), "%s$%i", model->name, surfnum);
				skinname = hashname;
			}
			else
				skinname = model->name;

			for (cm = Hash_Get(&skincolourmapped, skinname); cm; cm = Hash_GetNext(&skincolourmapped, skinname, cm))
			{
				if (cm->tcolour == tc && cm->bcolour == bc && cm->skinnum == e->skinnum && cm->subframe == subframe && cm->pclass == pc)
				{
					*forcedtex = &cm->texnum;
					if (!shader)
						shader = R_RegisterSkin(model, skinname);
					return shader;
				}
			}

			if (plskin)
			{
				original = Skin_TryCache8(plskin);	//will start it loading if not already loaded.
				if (plskin->loadstate == SKIN_LOADING)
					return shader;
				inwidth = plskin->width;
				inheight = plskin->height;
			}
			else
			{
				original = NULL;
				inwidth = 0;
				inheight = 0;
			}

			//colourmap isn't present yet.
			cm = Z_Malloc(sizeof(*cm));
			*forcedtex = &cm->texnum;
			Q_strncpyz(cm->name, skinname, sizeof(cm->name));
			Hash_Add(&skincolourmapped, cm->name, cm, &cm->bucket);
			cm->tcolour = tc;
			cm->bcolour = bc;
			cm->pclass = pc;	//is this needed? surely it'll be baked as part of the modelname?
			cm->skinnum = e->skinnum;
			cm->subframe = subframe;

			//q2 has no surfaces in its player models, so don't crash from that
			//note that q2 should also always have a custom skin set. its not our problem (here) if it doesn't.
			if (!shader)
				shader = R_RegisterSkin(model, skinname);

			cm->texnum.bump = shader->defaulttextures->bump;	//can't colour bumpmapping
			if (plskin)
			{
				if (TEXLOADED(plskin->textures.base))
				{
					cm->texnum.loweroverlay = plskin->textures.loweroverlay;
					cm->texnum.upperoverlay = plskin->textures.upperoverlay;
					cm->texnum.base = plskin->textures.base;
					cm->texnum.fullbright = plskin->textures.fullbright;
					cm->texnum.specular = plskin->textures.specular;
					cm->texnum.paletted = r_nulltex;
					cm->texnum.reflectcube = r_nulltex;
					cm->texnum.reflectmask = r_nulltex;
					cm->texnum.displacement = r_nulltex;
					return shader;
				}
			}
			if (!original)
			{
				if (skins && skins->numframes && skins->frame[subframe].texels)
				{
					original = skins->frame[subframe].texels;
					inwidth = skins->skinwidth;
					inheight = skins->skinheight;
				}
				else
				{
					original = NULL;
					inwidth = 0;
					inheight = 0;
				}
			}
			if (skins)
			{
				tinwidth = skins->skinwidth;
				tinheight = skins->skinheight;
			}
			else
			{
				tinwidth = inwidth;
				tinheight = inheight;
			}
			if (original)
			{
				int i, j;
				unsigned translate32[256];
				unsigned	*pixels;
				unsigned	*out;
				unsigned	frac, fracstep;

				unsigned	scaled_width, scaled_height;
				//FTESurf Patch 2273: ready on the frame first drawn (a worker upload drew one frame with blank layers)
				unsigned int cmnow = Sys_IsMainThread()?IF_NOWORKER:0;
				// P2376: colour-mapped player images need a mip chain too.
				unsigned int cmflags = Mod_PlayerSkinFilter(model);
				qbyte		*inrow;
				if ((model->engineflags & MDLF_QUAKELMPSKIN) && mod_quake_nearest.ival)
					cmnow |= IF_NEAREST;
				cmflags = cmnow | (cmflags ? cmflags : IF_NOMIPMAP);

				cm->texnum.base = r_nulltex;
				cm->texnum.fullbright = r_nulltex;

				scaled_width = gl_max_size.value < 512 ? gl_max_size.value : 512;
				scaled_height = gl_max_size.value < 512 ? gl_max_size.value : 512;

				//handle the case of an external skin being smaller than the texture that its meant to replace
				//(to support the evil hackage of the padding on the outside of common qw skins)
				if (tinwidth > inwidth)
					tinwidth = inwidth;
				if (tinheight > inheight)
					tinheight = inheight;

				//don't make scaled width any larger than it needs to be
				if (sh_config.texture_non_power_of_two)
				{
					scaled_width = tinwidth;
					scaled_height = tinheight;
				}
				else
				{
					for (i = 0; i < 10; i++)
					{
						scaled_width = (1<<i);
						if (scaled_width >= tinwidth)
							break;	//its covered
					}
					for (i = 0; i < 10; i++)
					{
						scaled_height = (1<<i);
						if (scaled_height >= tinheight)
							break;	//its covered
					}
				}

				if (scaled_width > gl_max_size.value)
					scaled_width = gl_max_size.value;	//whoops, we made it too big
				if (scaled_height > gl_max_size.value)
					scaled_height = gl_max_size.value;	//whoops, we made it too big

				if (scaled_width < 4)
					scaled_width = 4;
				if (scaled_height < 4)
					scaled_height = 4;

#ifdef HEXEN2
				if (h2playertranslations && pc && pc >= 1 && pc < 6)
				{
					unsigned int color_offsets[5] = {2*14*256,0,1*14*256,2*14*256,2*14*256};
					unsigned char *colorA, *colorB, *sourceA, *sourceB;
					colorA = h2playertranslations + 256 + color_offsets[pc-1];
					colorB = colorA + 256;
					sourceA = colorB + ((tc>10)?0:(tc * 256)); //hexen2 allows only colours 0..10 inclusive.
					sourceB = colorB + ((bc>10)?0:(bc * 256));
					for(i=0;i<256;i++)
					{
						translate32[i] = d_8to24rgbtable[i];
						if (tc > 0 && (colorA[i] != 255))
						{
							if (tc >= 16)
							{
								unsigned int v = d_8to24rgbtable[colorA[i]];
								v = max(max((v>>0)&0xff, (v>>8)&0xff), (v>>16)&0xff);
								*((unsigned char*)&translate32[i]+0) = (((tc&0xff0000)>>16)*v)>>8;
								*((unsigned char*)&translate32[i]+1) = (((tc&0x00ff00)>> 8)*v)>>8;
								*((unsigned char*)&translate32[i]+2) = (((tc&0x0000ff)>> 0)*v)>>8;
								*((unsigned char*)&translate32[i]+3) = 0xff;
							}
							else
								translate32[i] = d_8to24rgbtable[sourceA[i]];
						}
						if (bc > 0 && (colorB[i] != 255))
						{
							if (bc >= 16)
							{
								unsigned int v = d_8to24rgbtable[colorB[i]];
								v = max(max((v>>0)&0xff, (v>>8)&0xff), (v>>16)&0xff);
								*((unsigned char*)&translate32[i]+0) = (((bc&0xff0000)>>16)*v)>>8;
								*((unsigned char*)&translate32[i]+1) = (((bc&0x00ff00)>> 8)*v)>>8;
								*((unsigned char*)&translate32[i]+2) = (((bc&0x0000ff)>> 0)*v)>>8;
								*((unsigned char*)&translate32[i]+3) = 0xff;
							}
							else
								translate32[i] = d_8to24rgbtable[sourceB[i]];
						}
					}
					translate32[0] = 0;
				}
				else
#endif
				{
					for (i=0 ; i<256 ; i++)
						translate32[i] = d_8to24rgbtable[i];

					for (i = 0; i < 16; i++)
					{
						if (tc >= 16)
						{
							//assumption: row 0 is pure white.
							*((unsigned char*)&translate32[TOP_RANGE+i]+0) = (((tc&0xff0000)>>16)**((unsigned char*)&d_8to24rgbtable[i]+0))>>8;
							*((unsigned char*)&translate32[TOP_RANGE+i]+1) = (((tc&0x00ff00)>> 8)**((unsigned char*)&d_8to24rgbtable[i]+1))>>8;
							*((unsigned char*)&translate32[TOP_RANGE+i]+2) = (((tc&0x0000ff)>> 0)**((unsigned char*)&d_8to24rgbtable[i]+2))>>8;
							*((unsigned char*)&translate32[TOP_RANGE+i]+3) = 0xff;
						}
						else
						{
							if (tc < 8)
								translate32[TOP_RANGE+i] = d_8to24rgbtable[(tc<<4)+i];
							else
								translate32[TOP_RANGE+i] = d_8to24rgbtable[(tc<<4)+15-i];
						}
						if (bc >= 16)
						{
							*((unsigned char*)&translate32[BOTTOM_RANGE+i]+0) = (((bc&0xff0000)>>16)**((unsigned char*)&d_8to24rgbtable[i]+0))>>8;
							*((unsigned char*)&translate32[BOTTOM_RANGE+i]+1) = (((bc&0x00ff00)>> 8)**((unsigned char*)&d_8to24rgbtable[i]+1))>>8;
							*((unsigned char*)&translate32[BOTTOM_RANGE+i]+2) = (((bc&0x0000ff)>> 0)**((unsigned char*)&d_8to24rgbtable[i]+2))>>8;
							*((unsigned char*)&translate32[BOTTOM_RANGE+i]+3) = 0xff;
						}
						else
						{
							if (bc < 8)
								translate32[BOTTOM_RANGE+i] = d_8to24rgbtable[(bc<<4)+i];
							else
								translate32[BOTTOM_RANGE+i] = d_8to24rgbtable[(bc<<4)+15-i];
						}
					}
				}

				pixels = malloc(sizeof(*pixels) * scaled_height*scaled_width);
				out = pixels;
				fracstep = tinwidth*0x10000/scaled_width;
				for (i=0 ; i<scaled_height ; i++, out += scaled_width)
				{
					inrow = original + inwidth*(i*inheight/scaled_height);
					frac = fracstep >> 1;
					for (j=0 ; j<scaled_width ; j+=4)
					{
						out[j] = translate32[inrow[frac>>16]];
						frac += fracstep;
						out[j+1] = translate32[inrow[frac>>16]];
						frac += fracstep;
						out[j+2] = translate32[inrow[frac>>16]];
						frac += fracstep;
						out[j+3] = translate32[inrow[frac>>16]];
						frac += fracstep;
					}
				}
				cm->texnum.base = R_LoadTexture(va("base$%x$%x$%i$%i$%i$%s", tc, bc, cm->skinnum, subframe, pc, cm->name),
								scaled_width, scaled_height, h2playertranslations?TF_RGBA32:TF_RGBX32, pixels, cmflags);

				cm->texnum.bump = shader->defaulttextures->bump;
				cm->texnum.fullbright = shader->defaulttextures->fullbright;
				cm->texnum.specular = shader->defaulttextures->specular;
				cm->texnum.reflectcube = shader->defaulttextures->reflectcube;
				cm->texnum.reflectmask = shader->defaulttextures->reflectmask;
				cm->texnum.paletted = shader->defaulttextures->paletted;
				cm->texnum.displacement = shader->defaulttextures->displacement;

#ifdef HEXEN2	//too lazy to do this
				if (h2playertranslations && pc)
					;
				else
#endif
				if (r_softwarebanding)
				{
					qbyte *pixels8 = (void*)pixels;
					qbyte *out8;
					for (i=0 ; i<256 ; i++)
						translate32[i] = i;

					//fancy colours are not supported here. try to aproximate them.
					if (tc >= 16)
						tc = GetPaletteIndexNoFB((tc>>16)&0xff, (tc>>8)&0xff, (tc>>0)&0xff)/16;
					if (bc >= 16)
						bc = GetPaletteIndexNoFB((bc>>16)&0xff, (bc>>8)&0xff, (bc>>0)&0xff)/16;

					for (i = 0; i < 16; i++)
					{
						if (tc < 8)
							translate32[TOP_RANGE+i] = (tc<<4)+i;
						else
							translate32[TOP_RANGE+i] = (tc<<4)+15-i;

						if (bc < 8)
							translate32[BOTTOM_RANGE+i] = (bc<<4)+i;
						else
							translate32[BOTTOM_RANGE+i] = (bc<<4)+15-i;
					}

					fracstep = tinwidth*0x10000/scaled_width;
					for (i=0, out8=pixels8 ; i<scaled_height ; i++, out8 += scaled_width)
					{
						inrow = original + inwidth*(i*inheight/scaled_height);
						frac = fracstep >> 1;
						for (j=0 ; j<scaled_width ; j+=4)
						{
							out8[j] = translate32[inrow[frac>>16]];
							frac += fracstep;
							out8[j+1] = translate32[inrow[frac>>16]];
							frac += fracstep;
							out8[j+2] = translate32[inrow[frac>>16]];
							frac += fracstep;
							out8[j+3] = translate32[inrow[frac>>16]];
							frac += fracstep;
						}
					}


					cm->texnum.paletted = R_LoadTexture(va("paletted$%x$%x$%i$%i$%i$%s", tc, bc, cm->skinnum, subframe, pc, cm->name),
								scaled_width, scaled_height, PTI_P8, pixels8, IF_PALETTIZE|IF_NEAREST|IF_NOMIPMAP|cmnow);

				}

				/*if (!h2playertranslations)
				{
					qboolean valid = false;
					//now do the fullbrights.
					out = pixels;
					fracstep = tinwidth*0x10000/scaled_width;
					for (i=0 ; i<scaled_height ; i++, out += scaled_width)
					{
						inrow = original + inwidth*(i*inheight/scaled_height);
						frac = fracstep >> 1;
						for (j=0 ; j<scaled_width ; j+=1)
						{
							if (inrow[frac>>16] < 255-vid.fullbright)
								((char *) (&out[j]))[3] = 0;	//alpha 0
							else
								valid = true;
							frac += fracstep;
						}
					}
					if (valid)
						cm->texnum.fullbright = R_LoadTexture(va("fb$%x$%x$%i$%i$%i$%s", tc, bc, cm->skinnum, subframe, pc, cm->name),
										scaled_width, scaled_height, TF_RGBA32, pixels, IF_NOMIPMAP);
				}*/

				if (generateupperlower)
				{
					for (i=0 ; i<256 ; i++)
						translate32[i] = 0xff000000;
					for (i = 0; i < 16; i++)
						translate32[TOP_RANGE+i] = d_8to24rgbtable[i];
					out = pixels;
					fracstep = tinwidth*0x10000/scaled_width;
					for (i=0 ; i<scaled_height ; i++, out += scaled_width)
					{
						inrow = original + inwidth*(i*inheight/scaled_height);
						frac = fracstep >> 1;
						for (j=0 ; j<scaled_width ; j+=4)
						{
							out[j] = translate32[inrow[frac>>16]];
							frac += fracstep;
							out[j+1] = translate32[inrow[frac>>16]];
							frac += fracstep;
							out[j+2] = translate32[inrow[frac>>16]];
							frac += fracstep;
							out[j+3] = translate32[inrow[frac>>16]];
							frac += fracstep;
						}
					}
					cm->texnum.upperoverlay = R_LoadTexture(va("up$%i$%i$%i$%s", cm->skinnum, subframe, pc, cm->name),
									scaled_width, scaled_height, TF_RGBA32, pixels, cmflags);

					for (i=0 ; i<256 ; i++)
						translate32[i] = 0xff000000;
					for (i = 0; i < 16; i++)
						translate32[BOTTOM_RANGE+i] = d_8to24rgbtable[i];
					out = pixels;
					fracstep = tinwidth*0x10000/scaled_width;
					for (i=0 ; i<scaled_height ; i++, out += scaled_width)
					{
						inrow = original + inwidth*(i*inheight/scaled_height);
						frac = fracstep >> 1;
						for (j=0 ; j<scaled_width ; j+=4)
						{
							out[j] = translate32[inrow[frac>>16]];
							frac += fracstep;
							out[j+1] = translate32[inrow[frac>>16]];
							frac += fracstep;
							out[j+2] = translate32[inrow[frac>>16]];
							frac += fracstep;
							out[j+3] = translate32[inrow[frac>>16]];
							frac += fracstep;
						}
					}
					cm->texnum.loweroverlay = R_LoadTexture(va("lo$%i$%i$%i$%s", cm->skinnum, subframe, pc, cm->name),
									scaled_width, scaled_height, TF_RGBA32, pixels, cmflags);

				}
				free(pixels);
			}
			else
			{
				/*model has no original skin info and thus cannot be reskinned, copy over the default textures so that the skincache doesn't break things when it gets reused*/
				cm->texnum = *shader->defaulttextures;
			}
			return shader;
		}
	}
#endif
	if (!inf->numskins)
		return NULL;

	skins = inf->ofsskins;
	if (e->skinnum >= 0 && e->skinnum < inf->numskins)
		skins += e->skinnum;
	else
	{
		static float timer;
		Con_ThrottlePrintf(&timer, 2, "Skin number out of range (%u >= %u - %s)\n", e->skinnum, inf->numskins, model->name);	//nettest: developer 2 — a 1-skin Source .mdl asked for skin index 1 is cosmetic (falls through to a valid skin), not worth flooding developer 1
		if (!inf->numskins)
			return NULL;
	}

	if (!skins->numframes)
		return NULL;

	frame = cl.time*skins->skinspeed;
	frame = frame%skins->numframes;
	return skins->frame[frame].shader;
}

#if defined(RTLIGHTS)
static void R_CalcFacing(mesh_t *mesh, vec3_t lightpos)
{
	float *v1, *v2, *v3;
	vec3_t d1, d2, norm;

	int i;

	index_t *indexes = mesh->indexes;
	int numtris = mesh->numindexes/3;


	if (numFacing < numtris)
	{
		if (triangleFacing)
			BZ_Free(triangleFacing);
		triangleFacing = BZ_Malloc(sizeof(*triangleFacing)*numtris);
		numFacing = numtris;
	}

	for (i = 0; i < numtris; i++, indexes+=3)
	{
		v1 = (float *)(mesh->xyz_array + indexes[0]);
		v2 = (float *)(mesh->xyz_array + indexes[1]);
		v3 = (float *)(mesh->xyz_array + indexes[2]);

		VectorSubtract(v1, v2, d1);
		VectorSubtract(v3, v2, d2);
		CrossProduct(d1, d2, norm);

		triangleFacing[i] = (( lightpos[0] - v1[0] ) * norm[0] + ( lightpos[1] - v1[1] ) * norm[1] + ( lightpos[2] - v1[2] ) * norm[2]) > 0;
	}
}

#define PROJECTION_DISTANCE 30000
static void R_ProjectShadowVolume(mesh_t *mesh, vec3_t lightpos)
{
	int numverts = mesh->numvertexes;
	int i;
	vecV_t *input = mesh->xyz_array;
	vec3_t *projected;
	if (numProjectedShadowVerts < numverts)
	{
		if (ProjectedShadowVerts)
			BZ_Free(ProjectedShadowVerts);
		ProjectedShadowVerts = BZ_Malloc(sizeof(*ProjectedShadowVerts)*numverts);
		numProjectedShadowVerts = numverts;
	}
	projected = ProjectedShadowVerts;
	for (i = 0; i < numverts; i++)
	{
		projected[i][0] = input[i][0] + (input[i][0]-lightpos[0])*PROJECTION_DISTANCE;
		projected[i][1] = input[i][1] + (input[i][1]-lightpos[1])*PROJECTION_DISTANCE;
		projected[i][2] = input[i][2] + (input[i][2]-lightpos[2])*PROJECTION_DISTANCE;
	}
}

static void R_DrawShadowVolume(mesh_t *mesh)
{
#ifdef GLQUAKE
	int t;
	vec3_t *proj = ProjectedShadowVerts;
	vecV_t *verts = mesh->xyz_array;
	index_t *indexes = mesh->indexes;
	int *neighbours = mesh->trneighbors;
	int numtris = mesh->numindexes/3;

	qglBegin(GL_TRIANGLES);
	for (t = 0; t < numtris; t++)
	{
		if (triangleFacing[t])
		{
			//draw front
			qglVertex3fv(verts[indexes[t*3+0]]);
			qglVertex3fv(verts[indexes[t*3+1]]);
			qglVertex3fv(verts[indexes[t*3+2]]);

			//draw back
			qglVertex3fv(proj[indexes[t*3+1]]);
			qglVertex3fv(proj[indexes[t*3+0]]);
			qglVertex3fv(proj[indexes[t*3+2]]);

			//draw side caps
			if (neighbours[t*3+0] < 0 || !triangleFacing[neighbours[t*3+0]])
			{
				qglVertex3fv(verts[indexes[t*3+1]]);
				qglVertex3fv(verts[indexes[t*3+0]]);
				qglVertex3fv(proj [indexes[t*3+0]]);
				qglVertex3fv(verts[indexes[t*3+1]]);
				qglVertex3fv(proj [indexes[t*3+0]]);
				qglVertex3fv(proj [indexes[t*3+1]]);
			}

			if (neighbours[t*3+1] < 0 || !triangleFacing[neighbours[t*3+1]])
			{
				qglVertex3fv(verts[indexes[t*3+2]]);
				qglVertex3fv(verts[indexes[t*3+1]]);
				qglVertex3fv(proj [indexes[t*3+1]]);
				qglVertex3fv(verts[indexes[t*3+2]]);
				qglVertex3fv(proj [indexes[t*3+1]]);
				qglVertex3fv(proj [indexes[t*3+2]]);
			}

			if (neighbours[t*3+2] < 0 || !triangleFacing[neighbours[t*3+2]])
			{
				qglVertex3fv(verts[indexes[t*3+0]]);
				qglVertex3fv(verts[indexes[t*3+2]]);
				qglVertex3fv(proj [indexes[t*3+2]]);
				qglVertex3fv(verts[indexes[t*3+0]]);
				qglVertex3fv(proj [indexes[t*3+2]]);
				qglVertex3fv(proj [indexes[t*3+0]]);
			}
		}
	}
	qglEnd();
#endif
}
#endif

//true if no shading is to be used.
/*Patch 105 -- persistent model-light cache.

  THE COST: R_CalcModelLighting runs per model entity per pass, and its LightPointValues call
  is a RECURSIVE BSP WALK down to the floor (GLRecursiveLightPoint3C, gl_rlight.c) that then
  bilinearly taps up to 4 luxels x 4 lightstyle maps, each with a pow(). cl_visedicts is a
  per-frame array and CL_LinkPacketEntities clears light_known every frame, so there was no
  cross-frame reuse at all: 651 static props re-derived identical numbers 60 times a second.
  Measured on a prop-dense map: 9.7ms/frame, of which r_fullbright (which skips exactly this
  sample) proved ~6.3ms was the lighting and only ~1.8ms was the actual drawing.

  WHY THIS IS EXACT, NOT AN APPROXIMATION: the sample is a pure function of
      (sample point, lightstyle state, world lightdata, a few sampler cvars)
  and the sample point is itself a pure function of e->origin (origin +24z, or the Patch 94
  ladder's origin+0/-24/-48). So an entry is reusable iff the origin and r_modellight_seq
  both match. Everything in the "lightstyle state / lightdata / cvars" half is folded into
  r_modellight_seq by R_AnimateLight + Surf_NewMap (see gl_rlight.c).

  WHAT IS DELIBERATELY *NOT* CACHED: only the sampler is wrapped. The dlight loop further
  down this function reads cl_dlights fresh every frame and adds into ambientlight/
  shadelight AFTER the cached value lands -- caching the function's final result instead
  would freeze muzzle flashes and explosions onto every prop. MLS handling, the lightmap-
  format clamps and the player/fbskin rules likewise still run per frame. The cut is exactly
  the LightPointValues block and nothing else.

  KEY: e->keynum is only a HASH BUCKET, never a correctness input -- it is reused for
  tag-parents so it can collide. Validation is on origin + seq, which means a collision
  degrades to a recompute, and two entities that genuinely share an origin sharing an entry
  is CORRECT (same point => same sample, by definition). Origin validation also gives
  move-invalidation for free: a prop that moves simply misses.
  Not cached for RF_WEAPONMODEL: it samples the eye position, so it moves constantly (and
  its post-sample clamps live inside that branch).
  FTESurf Patch 1398 is the one inexact hit: on a Source map a model that moved keeps the entry IT wrote
  (same keynum and model, keynum not 0) for a moment while within 32 units -- see R_CalcModelLighting.*/
#define MODELLIGHTCACHE_BUCKETS 4096	//power of 2. ~651 props on the stress map; direct-mapped
typedef struct
{
	unsigned int seq;		//0 = empty; must match r_modellight_seq
	double time;			//FTESurf Patch 1283: when sampled (R_ModelLightSettles)
	qboolean alternate;		//explicit lighting-only point; never shares ordinary/moverate entries
	vec3_t samplepoint;		//effective first sample when alternate is true
	vec3_t origin;			//the ENTITY origin the sample was taken for (not the sample point)
	vec3_t shadelight;
	vec3_t ambientlight;
	vec3_t lightdir;
	int keynum;				//FTESurf Patch 1398: the entity and model that wrote it (the moved rule's owner check)
	model_t *model;
	qboolean fold;			//FTESurf Patch 1717: sampled by LightPointFold (R_ModelLightFold); part of the key
	qboolean nosun;			//FTESurf Patch 1917: folded without the sun (R_ModelFoldNoSun); part of the key
	int src;				//FTESurf Patch 1919: modelsrclight[] of this bucket is this sample's: 1, or 2 without the sun; 0 none
	vec3_t shade0, ambient0, dir0;	//FTESurf Patch 1398: what was shown when the sample above landed,
	float blend;					//blended to it over this many seconds (0: shown as sampled)
} modellightcache_t;
static modellightcache_t modellightcache[MODELLIGHTCACHE_BUCKETS];
static vec4_t (*modelsrclight)[SRCLIGHT_VEC4S];	//FTESurf Patch 1919: per bucket, allocated on first use
//FTESurf Patch 1398: an entry's light as shown now
static void R_ModelLightShown(const modellightcache_t *c, vec3_t s, vec3_t a, vec3_t d)
{
	float f = (c->blend > 0 && realtime >= c->time) ? (realtime - c->time) / c->blend : 1;
	int i;
	if (f >= 1)
	{	//the sample itself, bit for bit (a + (b-a)*1 need not be b): r_modellight_cache 2 compares it
		VectorCopy(c->shadelight, s);
		VectorCopy(c->ambientlight, a);
		VectorCopy(c->lightdir, d);
		return;
	}
	for (i = 0; i < 3; i++)
	{
		s[i] = c->shade0[i] + (c->shadelight[i] - c->shade0[i]) * f;
		a[i] = c->ambient0[i] + (c->ambientlight[i] - c->ambient0[i]) * f;
		d[i] = c->dir0[i] + (c->lightdir[i] - c->dir0[i]) * f;
	}
}

//FTESurf Patch 1283: the hl2 plugin's light cache (hl2_lt_vcache, not 0) answers a repeated sample partly from
//memory, refining it call by call, so a kept sample is no longer exact: a still model re-samples once a second,
//the still eye 4 times a second, and r_modellight_cache 2's exactness check stands aside.
static qboolean R_ModelLightSettles(void)
{
	cvar_t *vc;
	if (!cl.worldmodel || !(cl.worldmodel->engineflags & MDLF_SOURCEBSP))
		return false;	//review 2: a Quake map's sample is exact whatever the plugin is set to
	vc = Cvar_FindVar("hl2_lt_vcache");	//by name, as Patch 894's hash does: the plugin owns it
	return vc && vc->ival;
}

//FTESurf Patch 2817: the time this frame's model light samples took so far. A room of props coming back into view asks
//for all their once-a-second re-samples in one frame (37 props, 344 rays, 2.5 ms on bhop_canals): past
//MODELLIGHT_FRAMETIME the ones that still have a usable sample keep it, and are asked in one of the next frames.
#define MODELLIGHT_FRAMETIME 0.0002
//FTESurf Patch 3035: a moving model that nobody saw for a while is too far from its last sample to use it, so a swarm
//coming into view at once was sampled in one frame (surf_centipedes, 45 flying skulls: 5.9 ms). Past this much time the
//rest show their old light until their turn comes, a few frames later.
#define MODELLIGHT_FARTIME 0.001
static double modellightframe, modellightspent;	//realtime (one value a frame), seconds
static qboolean R_ModelLightFrameSpent(void)
{
	return modellightframe == realtime && modellightspent >= MODELLIGHT_FRAMETIME;
}
static qboolean R_ModelLightFrameFull(void)
{
	return modellightframe == realtime && modellightspent >= MODELLIGHT_FARTIME;
}
static void R_ModelLightFrameSpend(double start)
{
	if (modellightframe != realtime)
	{
		modellightframe = realtime;
		modellightspent = 0;
	}
	modellightspent += Sys_DoubleTime() - start;
}

//FTESurf Patch 1280: every RF_WEAPONMODEL entity (knife, CS:GO arms, sleeve) samples r_refdef.vieworg, and on a
//Source map each sample traces to every world light in range. One sample serves them all, kept while the eye is
//still (re-sampled 4 times a second: the plugin's remembered light, Patch 1283, settles) and for up to
//1/r_viewmodel_lightrate s while it moves (under 256qu). Per-entity clamps and dlights still run.
static struct
{
	qboolean valid;
	unsigned int seq;
	vec3_t origin, shadelight, ambientlight, lightdir;
	double time;
	qboolean fold;	//FTESurf Patch 1717: sampled by LightPointFold (R_ModelLightFold); part of the key
	qboolean nosun;	//FTESurf Patch 1917
} vmlightcache;

//FTESurf Patch 1717: a Source MDL draws through the hl2 plugin's VMT shaders, whose ramp needs the world's other split
static qboolean R_ModelLightFold(const model_t *clmodel)
{
	return clmodel && cl.worldmodel && (clmodel->engineflags & MDLF_SOURCEPITCH) && cl.worldmodel->LightPointFold;
}
//FTESurf Patch 1917: will vertexlit.glsl light this model with the live cascade sun (gl_shadow.c Sh_LiveSunExpected, and
//gl_backend.c BE_NoShadowRecv's rule for which models take the cascades)?  Then its light is folded without the sun.
static qboolean R_ModelFoldNoSun(const entity_t *e, const model_t *clmodel)
{
	extern qboolean Sh_LiveSunExpected(void);
	extern cvar_t r_shadows_viewmodel;
	if (!R_ModelLightFold(clmodel) || (e->flags & (RF_NOSHADOW|RF_NOSHADOWRECV)))
		return false;
	if ((e->flags & RF_WEAPONMODEL) && !r_shadows_viewmodel.ival)
		return false;
	return Sh_LiveSunExpected();
}

/*The world-lightmap sample, factored out so the cache-fill path and the r_modellight_cache 2
  self-check can run byte-identical code. Pure function of the optional point or e->origin (+ the world/styles/cvars
  tracked by r_modellight_seq) -- that purity is the whole basis of the cache being exact.*/
static void R_SampleModelLightEx(entity_t *e, model_t *clmodel, const float *samplepoint, vec3_t shadelight, vec3_t ambientlight, vec3_t lightdir, qboolean nosun)
{
	vec3_t center;
	float fallbackz = e->origin[2];
	void (*lightpoint)(struct model_s *model, const vec3_t point, vec3_t res_diffuse, vec3_t res_ambient, vec3_t res_dir) =
		R_ModelLightFold(clmodel) ? cl.worldmodel->LightPointFold : cl.worldmodel->funcs.LightPointValues;
	VectorCopy(e->origin, center);
	center[2] += 24;
	if (samplepoint)
	{
		//Exact identity keeps legacy fallback rounding: (originZ+24)-24 need not be originZ.
		if (!VectorEquals(samplepoint, center))
			fallbackz = samplepoint[2] - 24;
		VectorCopy(samplepoint, center);
	}
	cl.worldmodel->lightfoldnosun = nosun;	//FTESurf Patch 1917: the plugin leaves the sun out of the fold
	lightpoint(cl.worldmodel, center, shadelight, ambientlight, lightdir);
	if (r_modellight_fallback.ival)
	{	/*the +24 sample point lands inside the ceiling for roof-mounted
		  models, and a lightpoint trace that starts in solid returns
		  pure black. step the sample point back down and retry so such
		  models take the light of the open space they hang in; only a
		  black first sample pays for the extra traces.*/
		static const float drop[] = {0, -24, -48};
		int attempt;
		for (attempt = 0; attempt < countof(drop); attempt++)
		{
			if (ambientlight[0] || ambientlight[1] || ambientlight[2] || shadelight[0] || shadelight[1] || shadelight[2])
				break;
			center[2] = fallbackz + drop[attempt];
			lightpoint(cl.worldmodel, center, shadelight, ambientlight, lightdir);
		}
	}
	cl.worldmodel->lightfoldnosun = false;
}

//FTESurf Patch 1919: Source's lighting state for a model (model_t.LightPointSource), taken where Source lights it: the
//model's $illumposition through the entity (as the hl2 plugin's static props, VBSP_PropSamplePoint), else the fold's
//point stepped down as R_SampleModelLightEx steps a black sample; false = none (the fold draws).  nosun: vertexlit.glsl
//adds the live cascade sun to this model (R_ModelSrcLight).
static qboolean R_SampleModelSrcLight(entity_t *e, model_t *clmodel, const float *samplepoint, qboolean nosun, vec4_t *out)
{
	static const float drop[] = {-24, -48};
	const galiasinfo_t *g = (!samplepoint && clmodel->type == mod_alias && clmodel->loadstate == MLS_LOADED) ? (const galiasinfo_t*)clmodel->meshinfo : NULL;
	vec3_t center;
	float fallbackz = e->origin[2];
	int attempt;
	if (g && g->hasillum && fabs(g->illumposition[0]) < 65536 && fabs(g->illumposition[1]) < 65536 && fabs(g->illumposition[2]) < 65536)
	{
		float s = e->scale ? e->scale : 1;
		VectorMA(e->origin, g->illumposition[0]*s, e->axis[0], center);
		VectorMA(center, g->illumposition[1]*s, e->axis[1], center);
		VectorMA(center, g->illumposition[2]*s, e->axis[2], center);
		if (cl.worldmodel->LightPointSource(cl.worldmodel, center, nosun, (float*)out))
			return true;
	}
	VectorCopy(e->origin, center);
	center[2] += 24;
	if (samplepoint)
	{
		if (!VectorEquals(samplepoint, center))
			fallbackz = samplepoint[2] - 24;
		VectorCopy(samplepoint, center);
	}
	if (cl.worldmodel->LightPointSource(cl.worldmodel, center, nosun, (float*)out))
		return true;
	for (attempt = 0; r_modellight_fallback.ival && attempt <= countof(drop); attempt++)
	{
		center[2] = fallbackz + (attempt ? drop[attempt-1] : 0);
		if (cl.worldmodel->LightPointSource(cl.worldmodel, center, nosun, (float*)out))
			return true;
	}
	return false;
}

// P2669: decor sent as normal entities is not in the BSP's static prop warm.
// Use already received baselines only as hints for the plugin's exact cache.
// Never assign entity lighting, wait on a model or touch the approximate fold.
void R_WarmSourceModelLights(void)
{
	extern cvar_t r_srclight_warm;
	extern qboolean Sh_LiveSunPredicted(void);
	cvar_t *memo, *walls, *occlusion, *lights, *blend;
	entity_t hint;
	qboolean nosun;
	int i, attempts = 0, solved = 0, folds = 0;
	double begin, foldtime = 0;
	if (r_srclight_warm.value != 1 || !r_srclight.ival || !cl_baselines || !cl.worldmodel ||
		cl.worldmodel->loadstate != MLS_LOADED || !(cl.worldmodel->engineflags & MDLF_SOURCEBSP) ||
		!(cl.worldmodel->engineflags & MDLF_SOURCEWIDEMEMO) || !cl.worldmodel->LightPointSource || !cl.worldmodel->LightPointFold ||
		(qrenderer != QR_OPENGL && qrenderer != QR_VULKAN))
		return;
	memo = Cvar_FindVar("hl2_lt_srcmemo");
	walls = Cvar_FindVar("hl2_lt_lightwalls");
	occlusion = Cvar_FindVar("hl2_lt_occlusion");
	lights = Cvar_FindVar("hl2_lt_worldlight");
	// Never send speculative points through the legacy integer leaf-grid path.
	blend = Cvar_FindVar("hl2_lt_blend");
	if (!blend || !blend->ival || !memo || (memo->ival != 1 && memo->ival != 2) || !walls || walls->ival != 1 ||
		!occlusion || !occlusion->ival || !lights || !lights->ival)
		return;
	SCR_LoadTimesStage("Source model lights");
	begin = Sys_DoubleTime();
	// Predict the live sun. Don't build the sun mesh here. A different decision at draw is a cache miss.
	// FTESurf Patch 2928: this was OpenGL's rule on Vulkan too, which kept 1000 samples nobody asked for again.
	nosun = Sh_LiveSunPredicted();
	memset(&hint, 0, sizeof(hint));
	R_AnimateLight();	//FTESurf Patch 2817: r_modellight_seq as the first frame will have it
	for (i = 1; i < cl_baselines_count && attempts < 1536; ++i)
	{
		const entity_state_t *state = &cl_baselines[i];
		unsigned int idx = state->modelindex;
		model_t *model;
		int a;
		if (!idx || idx >= countof(cl.model_precache) || (unsigned int)i <= cl.allocated_client_slots)
			continue;
		model = cl.model_precache[idx];
		if (!model || model->loadstate != MLS_LOADED || model->type != mod_alias || !R_ModelLightFold(model))
			continue;
		for (a = 0; a < 3; a++)
			if (!(fabs(state->origin[a]) <= 1048576 && fabs(state->angles[a]) <= 360))
				break;
		if (a != 3)
			continue;
		if (Sys_DoubleTime() - begin - foldtime >= .150)
			break;
		VectorCopy(state->origin, hint.origin);
		hint.scale = state->scale / 16.0f;
		AngleVectors(state->angles, hint.axis[0], hint.axis[1], hint.axis[2]);
		VectorInverse(hint.axis[1]);
		attempts++;
		if (R_SampleModelSrcLight(&hint, model, NULL, nosun, hint.srclight))
			solved++;
		if (r_modellight_cache.ival && foldtime < .100)
		{	//FTESurf Patch 2817: and the model light beside it, which the first sight of a room of props sampled in one
			//frame. Kept as the entity's own cache entry, whose checks (place, sun, light state) decide if it is used.
			modellightcache_t *cache = &modellightcache[i & (MODELLIGHTCACHE_BUCKETS-1)];
			double start = Sys_DoubleTime();
			if (cache->seq != r_modellight_seq)
			{
				R_SampleModelLightEx(&hint, model, NULL, cache->shadelight, cache->ambientlight, cache->lightdir, nosun);
				VectorCopy(cache->shadelight, cache->shade0);
				VectorCopy(cache->ambientlight, cache->ambient0);
				VectorCopy(cache->lightdir, cache->dir0);
				cache->blend = 0;
				cache->alternate = false;
				VectorCopy(hint.origin, cache->origin);
				cache->keynum = i;
				cache->model = model;
				cache->fold = true;
				cache->nosun = nosun;
				cache->src = 0;	//R_ModelSrcLight finds the sample above in the plugin's cache
				cache->time = realtime;
				cache->seq = r_modellight_seq;
				folds++;
			}
			foldtime += Sys_DoubleTime() - start;
		}
	}
	Con_Printf("r_srclight_warm: %d of %d samples, %.2f ms; %d model lights, %.2f ms\n", solved, attempts,
		(Sys_DoubleTime()-begin-foldtime)*1000, folds, foldtime*1000);
}

//the sample is taken when the fold's is (cache, its bucket: the fold resampled unless cachehit) and kept beside it
//nosun: whether vertexlit.glsl adds the live cascade sun to this model, by gl_backend.c BE_NoShadowRecv's rule for who takes
//the cascades (this runs for world models only, never RF_WEAPONMODEL); then the state leaves the sun out
static void R_ModelSrcLight(entity_t *e, model_t *clmodel, const float *samplepoint, modellightcache_t *cache, qboolean cachehit)
{
	extern qboolean Sh_LiveSunCascades(void);
	vec4_t *slot = NULL;
	qboolean nosun = !(e->flags & RF_NOSHADOWRECV) && Sh_LiveSunCascades();
	int want = nosun ? 2 : 1;
	if (cache)
	{
		if (!modelsrclight)
			modelsrclight = BZ_Malloc(sizeof(*modelsrclight) * MODELLIGHTCACHE_BUCKETS);
		slot = modelsrclight[cache - modellightcache];
		if (cachehit && cache->nosun != nosun && R_ModelLightFrameSpent())
		{	//FTESurf Patch 2928: its turn has not come (see where cachehit is set). A state says itself if it has the sun
			nosun = cache->nosun;
			want = cache->src ? cache->src : nosun ? 2 : 1;
		}
		if (cachehit && cache->src == want)
		{
			memcpy(e->srclight, slot, sizeof(e->srclight));
			return;
		}
	}
	{
		double start = Sys_DoubleTime();
		if (!R_SampleModelSrcLight(e, clmodel, samplepoint, nosun, e->srclight))
			e->srclight[0][3] = 0;
		R_ModelLightFrameSpend(start);	//FTESurf Patch 2817
	}
	if (slot && cache->seq == r_modellight_seq)
	{
		memcpy(slot, e->srclight, sizeof(e->srclight));
		cache->src = want;
	}
}

static qboolean R_CalcModelLightingAtPoint(entity_t *e, model_t *clmodel, const float *samplepoint)
{
	vec3_t lightdir;
	int i;
	vec3_t dist;
	float add, m;
	vec3_t shadelight, ambientlight;
	vec3_t bakedmean = {0,0,0};	//nettest: this prop's mean baked colour (0-1), if it has an RGBPROPLIGHT record
	modellightcache_t *cache = NULL;	//Patch 105: non-NULL = this entity is cacheable
	qboolean foldlit = false;	//FTESurf Patch 1717: the sample is LightPointFold's (Source's scale and split)

	//The alternate sampling API is for world models, not eye-sampled weapons.
	if (e->flags & RF_WEAPONMODEL)
		samplepoint = NULL;

	if (e->light_known)
		return e->light_known-1;

	//nettest: resolve this prop instance's baked per-vertex colours once per frame (the light_known
	//guard above makes this run on the first call each frame, not per render pass). PropLight_Find is
	//a cheap hash probe; NULL when the master toggle is off, the map has no RGBPROPLIGHT lump, or this
	//placement has no record -- in which case the VC permutation stays inactive and drawing is unchanged.
	e->vertlightcolors = NULL;
	e->vertlightbytes = NULL;	//FTESurf Patch 259: the byte form, set by the hl2 plugin's static props
	e->vertlightverts = 0;
	//FTESurf Patch 268 C: and the ambient cube, for the same recycled-slot reason.  Only the
	//hl2 plugin's static props fill it, inside their own light_known cache; a copy of one
	//arrives here with light_known already set and has returned above with its cube intact.
	memset(e->light_cube, 0, sizeof(e->light_cube));
	e->srclight[0][3] = 0;	//FTESurf Patch 1919: no Source lighting state unless R_ModelSrcLight gives one
	if (r_propvertexlight.ival && clmodel && clmodel->type == mod_alias && cl.worldmodel && cl.worldmodel->proplights)
		e->vertlightcolors = (vec4_t*)PropLight_Find(cl.worldmodel, clmodel->name, e->origin, e->angles, &e->vertlightverts, bakedmean);

	e->light_dir[0] = 0; e->light_dir[1] = 1; e->light_dir[2] = 0;
#ifdef HEXEN2
	if ((e->drawflags & MLS_MASK) == MLS_ABSLIGHT)
	{	//per-entity fixed lighting
		e->light_range[0] = e->light_range[1] = e->light_range[2] =
		e->light_avg[0] = e->light_avg[1] = e->light_avg[2] = e->abslight/255.f;
		e->light_known = 2;
		return e->light_known-1;
	}
	if ((e->drawflags & MLS_MASK) && (e->drawflags & MLS_MASK) != MLS_ADDLIGHT)
	{	//these use some qc-defined lightstyles.
		i = 24 + (e->drawflags & MLS_MASK); //saves knowing the proper patterns at least.
		VectorScale(cl_lightstyle[i].colours, d_lightstylevalue[i]/255.f, e->light_range);
		VectorScale(cl_lightstyle[i].colours, d_lightstylevalue[i]/255.f, e->light_avg);
		e->light_known = 2;
		return e->light_known-1;
	}
#endif
	if ((clmodel->engineflags & MDLF_FLAME) ||	//stuff on fire should generally have enough light...
		r_fullbright.ival ||	//vanila cheat
		(e->flags & RF_FULLBRIGHT) ||	//DP feature
		(r_fb_models.ival == 1 && ruleset_allow_fbmodels.ival && (clmodel->engineflags & MDLF_EZQUAKEFBCHEAT) && cls.protocol == CP_QUAKEWORLD && cl.deathmatch && cls.allow_fbskins>0))	//ezquake cheat
	{
		e->light_avg[0] = e->light_avg[1] = e->light_avg[2] = 1;
		e->light_range[0] = e->light_range[1] = e->light_range[2] = 0;
		e->light_known = 2;
		return e->light_known-1;
	}

	if (!(r_refdef.flags & RDF_NOWORLDMODEL) && cl.worldmodel)
	{
		qboolean nosun = R_ModelFoldNoSun(e, clmodel);	//FTESurf Patch 1917: both caches key on it too
		if (nosun)
			e->flags |= RF_LIGHTNOSUN;
		foldlit = R_ModelLightFold(clmodel);	//both caches key on it, so a hit is the same split
		if (e->flags & RF_WEAPONMODEL)
		{
			float rate = r_viewmodel_lightrate.value;
			vec3_t moved;
			VectorSubtract(r_refdef.vieworg, vmlightcache.origin, moved);
			if (r_modellight_cache.ival && vmlightcache.valid && vmlightcache.seq == r_modellight_seq &&
				vmlightcache.fold == R_ModelLightFold(clmodel) && vmlightcache.nosun == nosun &&
				((VectorEquals(vmlightcache.origin, r_refdef.vieworg) && (!R_ModelLightSettles() ||
				  (realtime >= vmlightcache.time && realtime - vmlightcache.time < 0.25))) ||	//Patch 1283
				 (rate > 0 && realtime >= vmlightcache.time && realtime - vmlightcache.time < 1.0 / rate &&
				  DotProduct(moved, moved) < 256*256)))	//a teleport or respawn samples at once
			{
				VectorCopy(vmlightcache.shadelight, shadelight);
				VectorCopy(vmlightcache.ambientlight, ambientlight);
				VectorCopy(vmlightcache.lightdir, lightdir);
			}
			else
			{
				if (R_ModelLightFold(clmodel))	//FTESurf Patch 1717: a Source viewmodel draws through the VMT shaders too
				{
					cl.worldmodel->lightfoldnosun = nosun;	//FTESurf Patch 1917
					cl.worldmodel->LightPointFold(cl.worldmodel, r_refdef.vieworg, shadelight, ambientlight, lightdir);
					cl.worldmodel->lightfoldnosun = false;
				}
				else
					cl.worldmodel->funcs.LightPointValues(cl.worldmodel, r_refdef.vieworg, shadelight, ambientlight, lightdir);
				vmlightcache.valid = true;
				vmlightcache.fold = R_ModelLightFold(clmodel);
				vmlightcache.nosun = nosun;
				vmlightcache.seq = r_modellight_seq;
				vmlightcache.time = realtime;
				VectorCopy(r_refdef.vieworg, vmlightcache.origin);
				VectorCopy(shadelight, vmlightcache.shadelight);
				VectorCopy(ambientlight, vmlightcache.ambientlight);
				VectorCopy(lightdir, vmlightcache.lightdir);
			}
			for (i = 0; i < 3; i++)
			{	/*viewmodels may not be pure black*/
				if (foldlit)
				{	//Patch 1717: the fold's range is lit-unlit, ~0 in even light; floor its base instead
					if (shadelight[i] < 24)
						shadelight[i] = 24;
				}
				else if (ambientlight[i] < 24)
					ambientlight[i] = 24;
				/*r_viewmodel_maxlight: optional ceiling so a bright floor
				  (lava, white tile, sky-lit area) doesn't blow the gun out.
				  0 disables the cap = engine-default behaviour. Caps both
				  ambient and shade so directional brightening from below
				  is also bounded.*/
				if (r_viewmodel_maxlight.value > 0)
				{
					if (ambientlight[i] > r_viewmodel_maxlight.value)
						ambientlight[i] = r_viewmodel_maxlight.value;
					if (shadelight[i] > r_viewmodel_maxlight.value)
						shadelight[i] = r_viewmodel_maxlight.value;
				}
			}
		}
		else
		{
			qboolean cachehit = false;
			qboolean own = false;		//FTESurf Patch 1398: the entry is this moving model's own, on a Source map
			float rate = r_modellight_moverate.value;
			vec3_t moved;

			/*Patch 105: reuse this entity's sample if it has not moved and nothing feeding
			  the sampler has changed. Bucket by keynum; VALIDATE on origin + seq.*/
			if (r_modellight_cache.ival)
			{
				qboolean exact;
				qboolean spent = R_ModelLightFrameSpent();	//FTESurf Patch 2817
				qboolean sunkept;
				double age;
				cache = &modellightcache[(unsigned int)e->keynum & (MODELLIGHTCACHE_BUCKETS-1)];
				VectorSubtract(e->origin, cache->origin, moved);
				age = realtime - cache->time;
				//FTESurf Patch 2928: the live sun came or went. Every prop in view was sampled again in that one frame;
				//now as many as a frame has time for, and the others keep their light, sun and all, until their turn.
				sunkept = cache->nosun != nosun && spent;
				//Identity fallback also depends on physical placement (fractional +24/-24 rounding).
				exact = cache->alternate == (samplepoint != NULL) &&
					VectorEquals(cache->origin, e->origin) &&
					(!samplepoint || VectorEquals(cache->samplepoint, samplepoint)) && cache->fold == R_ModelLightFold(clmodel) &&
					(cache->nosun == nosun || sunkept) &&	//FTESurf Patch 1917
					(!R_ModelLightSettles() || (age >= 0 &&
					 (spent || age < 1 + (e->keynum & 63) * (1/64.0))));	//Patch 1283; spread, not all in one frame
				//FTESurf Patch 1398: on a Source map (where a sample traces world lights) a model that moved keeps the
				//sample it wrote up to 1/rate s while within 64 units of where it was taken (P1280's rule for the view
				//model), the interval spread by keynum so a swarm does not re-sample in one frame: surf_centipedes'
				//105 flying skulls traced every frame. Another entity of the bucket with another keynum or model never
				//borrows it (two still ones would swap samples); keynum 0 temp entities never use it. Entities sharing
				//keynum and model (same-model tag children of one parent; FTESurf's QC attaches none) still can.
				own = !samplepoint && !cache->alternate && rate > 0 && e->keynum && cache->seq == r_modellight_seq && cache->keynum == e->keynum &&
					cache->model == clmodel && (cache->nosun == nosun || sunkept) && (cl.worldmodel->engineflags & MDLF_SOURCEBSP) && realtime >= cache->time;
				if (cache->seq == r_modellight_seq && (exact ||
					(own && ((DotProduct(moved, moved) < 64*64 &&
					 age < (0.75 + (e->keynum & 15) * (1/32.0)) * (spent ? 2 : 1) / rate) ||
					 R_ModelLightFrameFull()))))	//FTESurf Patch 3035
				{
					R_ModelLightShown(cache, shadelight, ambientlight, lightdir);
					cachehit = true;	//fall through to the per-frame dlight/clamp tail
					if (sunkept)
						e->flags = (e->flags & ~RF_LIGHTNOSUN) | (cache->nosun ? RF_LIGHTNOSUN : 0);

					if (r_modellight_cache.ival == 2 && exact && !sunkept && !R_ModelLightSettles() &&
						(cache->blend <= 0 || realtime - cache->time >= cache->blend))
					{	/*self-check: re-sample and prove the cached value is EXACT. Any
						  hit here is a real cache bug (a missed invalidation), not a
						  rounding difference -- both sides run the same code on the same
						  inputs, so the only correct outcome is bit-identical.*/
						vec3_t s2, a2, d2;
						R_SampleModelLightEx(e, clmodel, samplepoint, s2, a2, d2, nosun);
						if (!VectorEquals(s2, shadelight) || !VectorEquals(a2, ambientlight) || !VectorEquals(d2, lightdir))
							Con_Printf(CON_ERROR "r_modellight_cache: STALE for %s at %.1f %.1f %.1f\n",
										clmodel?clmodel->name:"?", e->origin[0], e->origin[1], e->origin[2]);
					}
				}
			}

			if (!cachehit)
			{
				double start = Sys_DoubleTime();
				R_SampleModelLightEx(e, clmodel, samplepoint, shadelight, ambientlight, lightdir, nosun);
				R_ModelLightFrameSpend(start);
				/*r_speeds "ModelLight Samples": props that actually re-walked the world
				  lightmap this frame. ~0 in the good steady state; ~= visible-prop count
				  with the cache off or when a flickering style defeats it globally; ticks
				  up by the props in motion (on Source maps, r_modellight_moverate of them a second). Counted here (the genuine
				  resample), NOT inside R_SampleModelLight, so the r_modellight_cache 2
				  self-check's parallel resample does not double-count.*/
				RQuantAdd(RQUANT_MODELLIGHTSAMPLE, 1);

				/*store the LADDER'S RESULT, so a ceiling prop's retries happen once rather
				  than every frame -- the cache must kill the repetition, not the outcome.*/
				if (cache)
				{	//FTESurf Patch 1398: a moving model's new sample is blended in from what it showed, over as long
					//as its last one was kept (1/rate at most), so one sample a second does not step; a jump of
					//256 units or more (a teleport) shows the new light at once
					if (own && DotProduct(moved, moved) < 256*256)
					{
						R_ModelLightShown(cache, cache->shade0, cache->ambient0, cache->dir0);
						cache->blend = min(realtime - cache->time, 1.0 / rate);
					}
					else
					{
						VectorCopy(shadelight, cache->shade0);
						VectorCopy(ambientlight, cache->ambient0);
						VectorCopy(lightdir, cache->dir0);
						cache->blend = 0;
					}
					cache->alternate = (samplepoint != NULL);
					if (samplepoint)
						VectorCopy(samplepoint, cache->samplepoint);
					VectorCopy(e->origin, cache->origin);
					VectorCopy(shadelight, cache->shadelight);
					VectorCopy(ambientlight, cache->ambientlight);
					VectorCopy(lightdir, cache->lightdir);
					cache->keynum = e->keynum;
					cache->model = clmodel;
					cache->fold = R_ModelLightFold(clmodel);
					cache->nosun = nosun;
					cache->src = 0;	//FTESurf Patch 1919: R_ModelSrcLight fills it for this sample
					cache->time = realtime;
					cache->seq = r_modellight_seq;	//publish last: the entry is only valid once filled
					if (cache->blend > 0)
						R_ModelLightShown(cache, shadelight, ambientlight, lightdir);	//this frame shows the blend's start
				}
			}
			if (r_srclight.ival && foldlit && !e->vertlightcolors && cl.worldmodel->LightPointSource)
				R_ModelSrcLight(e, clmodel, samplepoint, cache, cachehit);	//FTESurf Patch 1919
		}
	}
	else
	{
		ambientlight[0] = ambientlight[1] = ambientlight[2] = shadelight[0] = shadelight[1] = shadelight[2] = 128;
		lightdir[0] = 0;
		lightdir[1] = 1;
		lightdir[2] = 1;
	}

	if (e->vertlightcolors)
	{	//nettest: baked static-prop lighting. Take the prop's absolute brightness from its OWN baked mean
		//(correctly self-shadowed, includes bounce colour) instead of the world lightmap sample, which reads
		//the prop's OWN baked floor shadow -> too dark, and the relative VC multiply cannot rescue a dark base.
		//Keep lightdir (the sun dir) for normalmaps; the VC permutation still multiplies the per-vertex
		//top/underside variation on top. r_propvertexlight_minlight floors it so nothing goes pure black.
		float minl = r_propvertexlight_minlight.value * 255.0f;
		for (i = 0; i < 3; i++)
		{
			float mc = bakedmean[i] * 255.0f;
			if (mc < minl)
				mc = minl;
			ambientlight[i] = mc;
			shadelight[i] = mc;
		}
	}
	else if (r_prop_minlight.value > 0.0f && e->playerindex < 0 && !(e->flags & RF_WEAPONMODEL))
	{	//nettest: minimum brightness for world-placed models that DON'T have baked vertex lighting (a
		//non-IQM prop, or any prop when -propvertexlight wasn't baked / r_propvertexlight is 0), so they
		//never sit pure black in shadow. Opt-in (default 0). Applies to all non-player world models.
		//NB: shadelight -> e->light_avg -> SP_E_L_AMBIENT is the shader's FLAT base (the term that fills
		//faces pointing away from the light); ambientlight -> light_range -> SP_E_L_MUL is the directional
		//multiplier (x dot(n,dir), so it can't lift a face that faces away). Floor BOTH, so the darkest
		//faces are actually lifted -- flooring only the directional term keeps the contrast (parts x0).
		float minl = r_prop_minlight.value * 255.0f;
		for (i = 0; i < 3; i++)
		{
			if (shadelight[i] < minl)
				shadelight[i] = minl;
			if (ambientlight[i] < minl)
				ambientlight[i] = minl;
		}
	}

#ifdef HEXEN2
	if ((e->drawflags & MLS_MASK) == MLS_ADDLIGHT)
	{
		ambientlight[0] += e->abslight;
		ambientlight[1] += e->abslight;
		ambientlight[2] += e->abslight;
		shadelight[0] += e->abslight;
		shadelight[1] += e->abslight;
		shadelight[2] += e->abslight;
	}
#endif

	if (r_softwarebanding)
	{
		//mimic software rendering as closely as possible
		lightdir[2] = 0;	//horizontal light only.

//		VectorMA(vec3_origin, 0.5, shadelight, ambientlight);
//		VectorCopy(ambientlight, shadelight);

		if (!r_vertexdlights.ival && r_dlightlightmaps)
		{
			float *org = e->origin;
			if (e->flags & RF_WEAPONMODEL)
				org = r_refdef.vieworg;
			//don't do world lights, although that might be funny
			for (i=rtlights_first; i<RTL_FIRST; i++)
			{
				if (!(*cl_dlights[i].cubemapname) && cl_dlights[i].radius)
				{
					VectorSubtract (org,
									cl_dlights[i].origin,
									dist);
					add = cl_dlights[i].radius - Length(dist);
#ifdef RTLIGHTS
					if (r_shadow_realtime_world.ival)	//if world lighting is on, there may be no lightmap influence even if r_dynamic is on.
						add *= r_shadow_realtime_world_lightmaps.value;
#endif
					if (add > 0)
					{
						if (r_dynamic.ival == 2)
						{
							ambientlight[0] += add * 2;
							ambientlight[1] += add * 2;
							ambientlight[2] += add * 2;
						}
						else
						{
							ambientlight[0] += add * cl_dlights[i].color[0];
							ambientlight[1] += add * cl_dlights[i].color[1];
							ambientlight[2] += add * cl_dlights[i].color[2];
						}
					}
				}
			}
		}

		for (i = 0; i < 3; i++)
		{
			if (ambientlight[i] > 128)
				ambientlight[i] = 128;
			if (ambientlight[i] + shadelight[i] > 192)
				shadelight[i] = 192 - ambientlight[i];
		}
	}
	else
	{
		if (!r_vertexdlights.ival && r_dlightlightmaps)
		{
			float *org = e->origin;
			if (e->flags & RF_WEAPONMODEL)
				org = r_refdef.vieworg;

			//don't do world lights, although that might be funny
			for (i=rtlights_first; i<RTL_FIRST; i++)
			{
				if (!(*cl_dlights[i].cubemapname) && cl_dlights[i].radius)
				{
					VectorSubtract (org,
									cl_dlights[i].origin,
									dist);
					add = cl_dlights[i].radius - Length(dist);
#ifdef RTLIGHTS
					if (r_shadow_realtime_world.ival)	//if world lighting is on, there may be no lightmap influence even if r_dynamic is on.
						add *= r_shadow_realtime_world_lightmaps.value;
#endif

					if (add > 0)
					{
						if (r_dynamic.ival == 2)
						{
							ambientlight[0] += add * 2;
							ambientlight[1] += add * 2;
							ambientlight[2] += add * 2;
							//ZOID models should be affected by dlights as well
							shadelight[0] += add * 2;
							shadelight[1] += add * 2;
							shadelight[2] += add * 2;
						}
						else
						{
							ambientlight[0] += add * cl_dlights[i].color[0];
							ambientlight[1] += add * cl_dlights[i].color[1];
							ambientlight[2] += add * cl_dlights[i].color[2];
							//ZOID models should be affected by dlights as well
							shadelight[0] += add * cl_dlights[i].color[0];
							shadelight[1] += add * cl_dlights[i].color[1];
							shadelight[2] += add * cl_dlights[i].color[2];
						}
					}
				}
			}
		}

		switch(PTI_E5BGR9)//lightmap_fmt)
		{
		//don't clamp model lighting if we're not clamping world lighting either.
		case PTI_E5BGR9:
		case PTI_RGBA16F:
		case PTI_RGBA32F:
			break;
		default:	//non-hdr lightmap format. clamp model lighting to match the lightmap's clamps.
			m = max(max(ambientlight[0], ambientlight[1]), ambientlight[2]);
			if (m > 255)
			{
				ambientlight[0] *= 255.0/m;
				ambientlight[1] *= 255.0/m;
				ambientlight[2] *= 255.0/m;
			}
			m = max(max(shadelight[0], shadelight[1]), shadelight[2]);
			if (m > 128)
			{
				shadelight[0] *= 128.0/m;
				shadelight[1] *= 128.0/m;
				shadelight[2] *= 128.0/m;
			}
			break;
		}

		//MORE HUGE HACKS! WHEN WILL THEY CEASE!
		// clamp lighting so it doesn't overbright as much
		// ZOID: never allow players to go totally black
		if (e->playerindex >= 0 && !(e->flags & (RF_WEAPONMODEL|RF_WEAPONMODELNOBOB|RF_DEPTHHACK)))
		{
			float fb = r_fullbrightSkins.value;
			if (fb > cls.allow_fbskins)
				fb = cls.allow_fbskins;
			if (fb < 0)
				fb = 0;
			if (fb)
			{
				extern cvar_t r_fb_models;

				if (fb >= 1 && r_fb_models.value)
				{
					ambientlight[0] = ambientlight[1] = ambientlight[2] = 1;
					shadelight[0] = shadelight[1] = shadelight[2] = 1;

					VectorSet(e->light_dir, 1, 0, 0);
					VectorClear(e->light_range);
					VectorScale(shadelight, fb, e->light_avg);

					e->light_known = 2;
					return e->light_known-1;
				}
				else
				{
					for (i = 0; i < 3; i++)
					{
						ambientlight[i] = max(ambientlight[i], 8 + fb * 120);
						shadelight[i] = max(shadelight[i], 8 + fb * 120);
					}
				}
			}
			for (i = 0; i < 3; i++)
			{
				if (ambientlight[i] < 8)
					ambientlight[i] = 8;
			}
		}


#if 1	//match quakespasm here.
		if (gl_overbright_models.value > 0.f && ruleset_allow_fbmodels.ival)
		{
			m = (96*6) / (shadelight[0]+shadelight[1]+shadelight[2]+ambientlight[0]+ambientlight[1]+ambientlight[2]);
			if (m > 1.0)
				m = 1;	//we only want to let it darken here.
			m *= 1 + min(1,gl_overbright_models.value);
		}
		else
			m = 1;
		if (!foldlit)	//FTESurf Patch 1717: the plugin's cube is at Source's scale, as its static props draw it
			m /= 200.0/255;	//a legacy quake fudge-factor.
		VectorScale(shadelight, m, shadelight);
		VectorScale(ambientlight, m, ambientlight);
#else
		for (i = 0; i < 3; i++)
		{
			if (ambientlight[i] > 128)
				ambientlight[i] = 128;

			shadelight[i] /= 200.0/255;
			ambientlight[i] /= 200.0/255;
		}
#endif

		if ((e->model->flags & MF_ROTATE) && cl.hexen2pickups)
		{
			shadelight[0] = shadelight[1] = shadelight[2] =
			ambientlight[0] = ambientlight[1] = ambientlight[2] = 128+sin(cl.servertime*4)*64;
		}
	}

	if (e->flags & RF_WEAPONMODEL)
	{
		vec3_t temp;
		temp[0] = DotProduct(lightdir, vpn);
		temp[1] = -DotProduct(lightdir, vright);
		temp[2] = DotProduct(lightdir, vup);

		e->light_dir[0] = DotProduct(temp, e->axis[0]);
		e->light_dir[1] = DotProduct(temp, e->axis[1]);
		e->light_dir[2] = DotProduct(temp, e->axis[2]);
	}
	else
	{
		e->light_dir[0] = DotProduct(lightdir, e->axis[0]);
		e->light_dir[1] = DotProduct(lightdir, e->axis[1]);
		e->light_dir[2] = DotProduct(lightdir, e->axis[2]);
	}
	VectorNormalize(e->light_dir);

	shadelight[0] *= 1/255.0f;
	shadelight[1] *= 1/255.0f;
	shadelight[2] *= 1/255.0f;
	ambientlight[0] *= 1/255.0f;
	ambientlight[1] *= 1/255.0f;
	ambientlight[2] *= 1/255.0f;

	if (e->flags & Q2RF_GLOW)
	{
		float scale = 1 + 0.2 * sin(cl.time*7);
		VectorScale(ambientlight, scale, ambientlight);
		VectorScale(shadelight, scale, shadelight);
	}

	if (r_softwarebanding)
	{	//overbright the models.
		VectorScale(ambientlight, 2, e->light_avg);
		VectorScale(shadelight, 2, e->light_range);
	}
	else if (1)
	{	//calculate average and range, to allow for negative lighting dotproducts
		VectorCopy(shadelight, e->light_avg);
		VectorCopy(ambientlight, e->light_range);
	}
	else
	{	//calculate average and range, to allow for negative lighting dotproducts
		VectorMA(ambientlight, 0.5, shadelight, e->light_avg);
		VectorSubtract(shadelight, ambientlight, e->light_range);
	}

	e->light_known = 1;
	return e->light_known-1;
}

qboolean R_CalcModelLighting(entity_t *e, model_t *clmodel)
{
	//Only the pending state owns a valid point. Ordinary constructors need not initialize it.
	if (e->light_known == MODEL_LIGHT_PENDING_POINT)
	{
		e->light_known = 0;
		return R_CalcModelLightingAtPoint(e, clmodel, e->light_samplepoint);
	}
	return R_CalcModelLightingAtPoint(e, clmodel, NULL);
}

//nettest (Patch 108/110): reconstruct an entity's dominant light direction in WORLD space, pointing TOWARD
//the light.  R_CalcModelLighting above stores e->light_dir PROJECTED onto the entity's orthonormal axes
//(the DotProduct block at the end of it), so the inverse is simply the axis-weighted sum.  Reconstructing
//rather than storing keeps entity_t's layout frozen -- the prebuilt hl2/cod plugins build entity_t arrays
//using their own compiled sizeof, so appending a field to it is an ABI break.
//
//SINGLE SOURCE OF TRUTH: both the SP_E_SUNDIR shader uniform (the per-prop sun form-shade, Patch 108) and
//the Patch 110 fake-shadow direction bucketer call this, so the direction a prop is SHADED by and the
//direction it CASTS its shadow along can never drift apart.
//
//Returns false when there is no per-entity direction to be had -- the caller must fall back to r_sun_dir:
//  - no deluxemap (.lux/LIGHTINGDIR): LightPointValues returns a CONSTANT direction, which would look
//    worse than the sun, so un-relit maps keep exactly their current appearance (zero regression).
//  - RF_WEAPONMODEL: that branch projects through the VIEW basis first, so the plain inverse is wrong.
//  - non-alias models: light_dir is only ever written by R_CalcModelLighting.
//  - "nolightdir" (fullbright/abslight/lightstyle paths return early leaving light_dir at the {0,1,0}
//    placeholder set on entry), or a degenerate zero-length sample.
//Takes a CONST entity because the backend's shaderstate.curentity is const.  The R_CalcModelLighting call
//below does mutate the entity, but only to fill its per-frame light memo -- the renderer performs that exact
//same fill moments later in R_GAlias_DrawBatch, so the resulting state is identical either way.  Hence the
//cast: logically const, physically a cache warm-up.
qboolean R_EntityDominantLightDir(const entity_t *ce, vec3_t out)
{
	entity_t *e = (entity_t*)ce;

	if (!cl.worldmodel || !cl.worldmodel->deluxdata)
		return false;
	if (!e->model || e->model->type != mod_alias)
		return false;
	if (e->flags & RF_WEAPONMODEL)
		return false;

	//CRITICAL: light_dir is filled at DRAW time (R_GAlias_DrawBatch below), and CL_LinkPacketEntities
	//clears light_known every frame -- so a caller running EARLIER in the frame (the Patch 110 bucketer
	//fires at the top of GLBE_DrawWorld, before any model is drawn) would otherwise read LAST frame's
	//value, left in this cl_visedicts slot by whatever entity happened to occupy it.  This call is
	//idempotent (the light_known guard) and Patch-105 origin-cached, so it moves existing work earlier
	//in the frame rather than adding any.  Safe to hoist: every view-state dependency inside
	//R_CalcModelLighting (r_refdef.vieworg, vpn/vright/vup) lives in the RF_WEAPONMODEL branch, which
	//is rejected above.
	if (R_CalcModelLighting(e, e->model))
		return false;	//returns "nolightdir"

	VectorScale(e->axis[0], e->light_dir[0], out);
	VectorMA(out, e->light_dir[1], e->axis[1], out);
	VectorMA(out, e->light_dir[2], e->axis[2], out);
	return VectorNormalize(out) != 0;
}

/*
FTESurf Patch 262 -- the per-instance prop colours have to live in a GPU buffer.

Patch 259 bound entity_t::vertlightbytes straight onto the colour attribute as CLIENT
MEMORY (colours[0].gl.vbo = 0 plus a raw heap pointer).  That is correct, and it is slow,
and the cost is not where I said it was ("two pointer stores per surface").  Measured at
surf_boreas's start zone:

    3D skybox off, hl2_lt_baked 1   1000fps    1.00ms
    3D skybox off, hl2_lt_baked 2    300fps    3.33ms
    3D skybox on,  hl2_lt_baked 1    440fps    2.27ms
    3D skybox on,  hl2_lt_baked 2     35fps   28.57ms

The skybox-on control is what makes that readable: the skyroom is a second scene render
costing 1.27ms of its own, and 24.0ms of the remaining 26.3ms is this same per-prop cost
paid again over the ~900 props the 3D skybox sees.  One bug, charged twice.

It is a PER-VERTEX cost, not a per-draw one, and that is what says where it lives:
surf_garden's 28 drawn props cost 141us each against surf_boreas's 91 at 26us.  Draw-call
overhead cannot rise 5.5x while the draw count falls 3.3x.  What differs is vertices --
garden draws the giant stage hedges (s3hedge2 is 15447 verts, its biggest props 30811)
against boreas's median 1684.

With one attribute in client memory the driver cannot issue the draw from server-side
state alone.  GL_SelectVBO(0) unbinds GL_ARRAY_BUFFER in the middle of BE_ApplyAttributes'
walk -- colour sits between vertex and texcoord (shader.h:404), so the currentvbo
redundancy filter stops collapsing anything -- the referenced vertex range is copied out
of our heap, and the whole vertex-array state is revalidated because the "every attribute
is in buffer N" fast path no longer holds.  So: upload it once, bind an offset.

What makes that fiddly is ownership.  The entity_t the renderer sees is a COPY --
mod_vbsp.c does `ent = NewSceneEntity(); *ent = *src;` -- so a buffer handle cached on it
is thrown away every frame.  The CPU pointer is stable for the life of the map, so that is
the key, and this is a table rather than a field.

Two things checked before blaming the driver, because either would have meant a different
fix entirely:
  - NOT lost VAO caching.  Alias models already re-specify every attribute on every batch:
    com_mesh.c:2371 and gl_backend.c:5836 both stomp vaodynamic = ~0, vaoenabled = 0.
    There was no cache here to lose.
  - NOT shared-VBO corruption.  batch->vbo is one process-wide scratch vbo_t
    (com_mesh.c:719, handed out at :2365) refilled from the model's immutable buffers on
    every call, so Patch 259 writing into it was safe.
*/
#ifdef GLQUAKE
typedef struct
{
	const qbyte	*src;		//key: the entity's vertlightbytes.  NULL marks an empty slot.
	unsigned int verts;
	vboarray_t	vbo;		//what the colour attribute gets pointed at
	vboarray_t	ebo;		//BE_VBO_Finish insists on index data; this holds the stub
	void		*vbomem;
	void		*ebomem;
	unsigned int pooltexel1;	//FTESurf Patch 831: 1 + its first texel in the instancing pool, 0 = not pooled
} vertlightbuf_t;
static vertlightbuf_t	*vertlightbufs;			//open addressed, power of two, kept under half full
static unsigned int		vertlightbufs_mask;
static unsigned int		vertlightbufs_used;
static const qbyte		*vertlightbuf_memosrc;	//an entity's surfaces all share one array, so the
static vertlightbuf_t	*vertlightbuf_memo;		//per-surface lookups collapse to a pointer compare

static unsigned int VertLightBuf_Hash(const qbyte *p)
{	//heap pointers are aligned and handed out in runs, so the low bits carry nothing.
	quint64_t v = (quint64_t)(size_t)p >> 4;
	v *= 0x9E3779B97F4A7C15ull;
	return (unsigned int)(v >> 40);
}
static vertlightbuf_t *VertLightBuf_Find(const qbyte *src)
{
	unsigned int i;
	if (!vertlightbufs)
		return NULL;
	for (i = VertLightBuf_Hash(src); ; i++)
	{	//never allowed past half full, so an empty slot always terminates this
		vertlightbuf_t *e = &vertlightbufs[i & vertlightbufs_mask];
		if (!e->src)
			return NULL;
		if (e->src == src)
			return e;
	}
}
static void VertLightBuf_Insert(const vertlightbuf_t *n)
{
	unsigned int i;
	for (i = VertLightBuf_Hash(n->src); ; i++)
	{
		vertlightbuf_t *e = &vertlightbufs[i & vertlightbufs_mask];
		if (!e->src)
		{
			*e = *n;
			return;
		}
	}
}
static qboolean VertLightBuf_Grow(void)
{
	vertlightbuf_t *old = vertlightbufs;
	unsigned int oldcount = old?vertlightbufs_mask+1:0, newcount = oldcount?oldcount*2:256, i;

	vertlightbufs = Z_Malloc(sizeof(*vertlightbufs)*newcount);	//Z_Malloc is calloc, so every slot starts empty
	if (!vertlightbufs)
	{
		vertlightbufs = old;
		return false;
	}
	vertlightbufs_mask = newcount-1;
	//the memo holds a pointer INTO the old table, which is about to be freed
	vertlightbuf_memosrc = NULL;
	vertlightbuf_memo = NULL;
	for (i = 0; i < oldcount; i++)
		if (old[i].src)
			VertLightBuf_Insert(&old[i]);
	Z_Free(old);
	return true;
}
static const vboarray_t *VertLightBuf_Lookup(const qbyte *src)
{	//pure lookup -- never allocates, so it is safe to call mid-batch
	vertlightbuf_t *e;
	if (!src)
		return NULL;
	if (src == vertlightbuf_memosrc)
		return vertlightbuf_memo?&vertlightbuf_memo->vbo:NULL;
	e = VertLightBuf_Find(src);
	vertlightbuf_memosrc = src;
	vertlightbuf_memo = e;
	return e?&e->vbo:NULL;
}
/*
The upload, and the only place one happens.

It has to be called from R_GAlias_DrawBatch and NOT from R_GAlias_GenerateBatches, and
the first attempt had it the other way round because generating batches looked like the
calmer place to create a buffer object.  It crashed surf_boreas a second after the map
finished loading, and it deserved to: entity_t::vertlightbytes is only cleared inside
R_CalcModelLighting (:1459), which sits BELOW that function's light_known early-out and
runs from DrawBatch.  So before DrawBatch has touched an entity the field holds whatever
the recycled cl_visedicts slot held last -- for a player or a viewmodel, a dead prop's
array from an earlier frame or an earlier map.  Uploading verts*4 bytes from that is an
access violation with a stack that points at the wrong module entirely.

Read after R_CalcModelLighting, the field means what it says.  And creating buffers
mid-batch turns out to cost nothing in safety: every binding this moves -- ARRAY, ELEMENT
and the VAO -- goes through GL_SelectVBO / GL_SelectEBO / the VAO cache, all of which the
submission path re-establishes per draw (gl_backend.c:3466, :3517, BE_ApplyAttributes).
*/
static const vboarray_t *VertLightBuf_Acquire(const qbyte *src, unsigned int verts)
{
	const vboarray_t *have;
	vertlightbuf_t n;
	vbobctx_t ctx;
	index_t stub = 0;

	if (!src || !verts || qrenderer != QR_OPENGL)
		return NULL;
	have = VertLightBuf_Lookup(src);
	if (have)
		return have;
	if (!vertlightbufs || (vertlightbufs_used+1)*2 > vertlightbufs_mask+1)
		if (!VertLightBuf_Grow())
			return NULL;

	//BE_VBO_* rather than raw qglGenBuffers because it is the one allocation path every
	//backend implements, and because Mod_GenerateMeshVBO already uploads byte colours
	//through it (com_mesh.c:4630).  Its no-buffer-object fallback hands back gl.vbo == 0
	//and a heap pointer, which is exactly Patch 259's arrangement -- so that case is not a
	//failure, it simply does not speed anything up.  BE_VBO_Finish always wants an index
	//buffer, hence the stub; a couple of bytes per prop is cheaper than a private
	//allocation path.
	GL_DeselectVAO();	//as r_surf.c:2979 does -- the binds below would otherwise land in a VAO
	memset(&n, 0, sizeof(n));
	n.src = src;
	n.verts = verts;
	BE_VBO_Begin(&ctx, (size_t)verts*4);
	BE_VBO_Data(&ctx, (void*)src, (size_t)verts*4, &n.vbo);
	BE_VBO_Finish(&ctx, &stub, sizeof(stub), &n.ebo, &n.vbomem, &n.ebomem);
	VertLightBuf_Insert(&n);
	vertlightbufs_used++;

	vertlightbuf_memosrc = NULL;	//re-find it through the normal path rather than guess the slot
	vertlightbuf_memo = NULL;
	return VertLightBuf_Lookup(src);
}

/*
FTESurf Patch 831: the same colours, pooled in ONE buffer that the instanced prop draw reads
as a texture buffer (RGBA8, a texel per vertex): a run of props is one draw, and a vertex
attribute can only point into one buffer. A prop joins on its first instanced draw. Its CPU
array lives as long as the map, so growing the pool re-uploads every member from it.
Uploads go through GL_TEXTURE_BUFFER, a binding the backend's VBO cache does not track.
*/
static GLuint vlpool_buf, vlpool_tex;
static size_t vlpool_size, vlpool_used;	//bytes
static qboolean vlpool_failed;
GLuint VertLightPool_Texture(void)
{
	return vlpool_tex;
}
int VertLightPool_Texel(const qbyte *src, unsigned int verts)
{
	vertlightbuf_t *e;
	size_t need, nsize, i;
	GLint maxtexels = 0;
	GLuint nb;
	if (vlpool_failed || !qglTexBuffer || !src || !verts)
		return -1;
	e = VertLightBuf_Find(src);
	if (!e || e->verts != verts)
		return -1;
	if (e->pooltexel1)
		return e->pooltexel1 - 1;
	need = vlpool_used + (size_t)verts*4;
	if (need > vlpool_size)
	{
		nsize = max(max(vlpool_size*2, need), (size_t)1<<20);
		qglGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE_FTE, &maxtexels);
		maxtexels = min(maxtexels, 1<<24);	//the shader gets the index as a float, exact to 2^24
		if (need > (size_t)maxtexels*4)
		{
			vlpool_failed = true;
			return -1;
		}
		nsize = min(nsize, (size_t)maxtexels*4);
		qglGenBuffersARB(1, &nb);
		qglBindBufferARB(GL_TEXTURE_BUFFER_FTE, nb);
		qglBufferDataARB(GL_TEXTURE_BUFFER_FTE, nsize, NULL, GL_STATIC_DRAW_ARB);
		for (i = 0; vertlightbufs && i <= vertlightbufs_mask; i++)
			if (vertlightbufs[i].src && vertlightbufs[i].pooltexel1)
				qglBufferSubDataARB(GL_TEXTURE_BUFFER_FTE, (size_t)(vertlightbufs[i].pooltexel1-1)*4,
					(size_t)vertlightbufs[i].verts*4, (void*)vertlightbufs[i].src);
		if (vlpool_buf)
			qglDeleteBuffersARB(1, &vlpool_buf);
		vlpool_buf = nb;
		vlpool_size = nsize;
		if (!vlpool_tex)
			qglGenTextures(1, &vlpool_tex);
		qglBindTexture(GL_TEXTURE_BUFFER_FTE, vlpool_tex);	//the active unit's buffer target, which nothing else binds
		qglTexBuffer(GL_TEXTURE_BUFFER_FTE, GL_RGBA8, vlpool_buf);
		qglBindTexture(GL_TEXTURE_BUFFER_FTE, 0);
	}
	else
		qglBindBufferARB(GL_TEXTURE_BUFFER_FTE, vlpool_buf);
	qglBufferSubDataARB(GL_TEXTURE_BUFFER_FTE, vlpool_used, (size_t)verts*4, (void*)src);
	qglBindBufferARB(GL_TEXTURE_BUFFER_FTE, 0);
	e->pooltexel1 = (unsigned int)(vlpool_used/4) + 1;
	vlpool_used = need;
	return e->pooltexel1 - 1;
}
static void VertLightPool_Flush(void)
{
	if (rf && qrenderer == QR_OPENGL)
	{
		if (vlpool_buf)
			qglDeleteBuffersARB(1, &vlpool_buf);
		if (vlpool_tex)
			qglDeleteTextures(1, &vlpool_tex);
	}
	vlpool_buf = vlpool_tex = 0;
	vlpool_size = vlpool_used = 0;
	vlpool_failed = false;
}
#endif

//Everything those buffers own, released.  Called from Surf_DeInit, which runs BOTH on
//vid_restart and -- via Surf_NewMap -- on every map load.  The map load is the one that
//matters: the CPU arrays this is keyed on are GMalloc'd against the world model's memgroup
//and freed with it, so a recycled malloc address would otherwise find a stale entry and
//draw some other prop's light.  BE_ClearVBO cannot do this for us; GLBE_ClearVBO's delete
//loop runs i < 7 over a list that does not include colours at all (gl_rsurf.c:31-71).
void R_VertLightBuffers_Flush(void)
{
#ifdef GLQUAKE
	unsigned int i;
	if (vertlightbufs)
	{
		//`rf` and not `rf->BE_VBO_Destroy`: BE_VBO_Destroy is itself a macro for
		//rf->BE_VBO_Destroy, so spelling the member out expands recursively.
		if (rf)
			for (i = 0; i <= vertlightbufs_mask; i++)
			{
				if (!vertlightbufs[i].src)
					continue;
				BE_VBO_Destroy(&vertlightbufs[i].vbo, vertlightbufs[i].vbomem);
				BE_VBO_Destroy(&vertlightbufs[i].ebo, vertlightbufs[i].ebomem);
			}
		Z_Free(vertlightbufs);
		vertlightbufs = NULL;
	}
	vertlightbufs_mask = 0;
	vertlightbufs_used = 0;
	vertlightbuf_memosrc = NULL;
	vertlightbuf_memo = NULL;
	VertLightPool_Flush();
#endif
}

//FTESurf Patch 831: the first instancing-pool texel of batch b's surface colours, or -1 when
//there are none there (no bake, the guard R_GAlias_DrawBatch applies, or no pool). Call it
//after the batch's buildmeshes, which is what makes vertlightbytes mean anything.
int R_GAlias_InstanceColours(batch_t *b)
{
#ifdef GLQUAKE
	entity_t *e = b->ent;
	galiasinfo_t *inf;
	unsigned int surfnum;
	int t;
	if (qrenderer != QR_OPENGL)
		return -1;
	if (!e->vertlightbytes)
	{	//FTESurf Patch 1047: no bake at all (a prop_dynamic) draws without VC and never reads the pool,
		//so any texel serves; GLBE_SubmitInstancedRun keeps such props out of baked runs
		//VC needs vertlight (gl_backend.c, the VC permutation); no VBO is a CPU-skinned pose of its own
		return (e->vertlightcolors || !b->vbo) ? -1 : 0;
	}
	for (inf = Mod_Extradata(e->model), surfnum = 0; inf; inf = inf->nextsurf, surfnum++)
		if (surfnum == b->user.alias.surfrefs[0])
			break;
	if (!inf || inf->firstvert < 0 || inf->firstvert + inf->numverts > e->vertlightverts)
		return -1;
	t = VertLightPool_Texel(e->vertlightbytes, (unsigned int)e->vertlightverts);
	return (t < 0) ? -1 : t + inf->firstvert;
#else
	return -1;
#endif
}

//FTESurf Patch 1047: skin on the GPU when every program the shader draws with has SKELETAL.  The hl2
//plugin's VertexLitGeneric puts its program in a pass, and a test of the shader-level program alone
//skinned every skeletal Source model on the CPU each frame, with no VBO.
#ifdef VKQUAKE
extern cvar_t vk_gpu_skinning;	//FTESurf Patch 2487
#endif
static qboolean R_GAlias_ShaderSkeletal(const shader_t *s)
{
	int p;
	extern cvar_t r_gpuskin_unlit;	//FTESurf Patch 2941
#ifdef VKQUAKE
	if (qrenderer == QR_VULKAN && !vk_gpu_skinning.ival)
		return false;	// pose on the CPU, as Vulkan did before P2487
#endif
	if (s->remapto)
		s = s->remapto;
	if (!r_gpuskin_unlit.ival)
	{
		const program_t *u = s->prog ? s->prog : s->numpasses ? s->passes[0].prog : NULL;
		if (u && u->name && !strncmp(u->name, "vmt/unlit", 9) && (!u->name[9] || u->name[9] == '#'))
			return false;
	}
	if (s->prog)
		return !!(s->prog->supportedpermutations & PERMUTATION_SKELETAL);
	if (!s->numpasses)
		return false;
	for (p = 0; p < s->numpasses; p += max(1, s->passes[p].numMergedPasses))
		if (!s->passes[p].prog || !(s->passes[p].prog->supportedpermutations & PERMUTATION_SKELETAL))
			return false;
	return true;
}
static qboolean R_GAlias_ShaderDetail(const shader_t *s)	//FTESurf Patch 2849
{
	const program_t *p = s->prog ? s->prog : s->numpasses ? s->passes[0].prog : NULL;
	return p && p->name && !strncmp(p->name, "vmt/detail", 10);
}

// P2439: clip the animated skin, not the bind pose or the bounding box.
// A triangle cut by one plane becomes at most a quad. Reuse its original
// indices for the retained corners and add only the two edge crossings.
static void R_AliasPortalSlice(mesh_t *m, const vec4_t plane)
{
	mesh_t *out = &portalslice;
	int i, k, nv = m->numvertexes, ni = m->numindexes;
	// Bound the persistent scratch for player meshes, independent of
	// index_t width. Never read past a malformed model surface.
	if (!m->indexes || !m->xyz_array || !m->st_array || !m->normals_array || !m->snormals_array || !m->tnormals_array ||
		ni <= 0 || ni%3 || nv < 1 || nv > 65535 || ni > 393216)
	{
		m->numindexes = 0;
		return;
	}
	out->numvertexes = nv;
	out->numindexes = 0;
	if (sliceverts < nv + 2*(ni/3))
	{
		sliceverts = nv + 2*(ni/3);
#define SLICE_GROW(a) out->a = BZ_Realloc(out->a, sliceverts * sizeof(*out->a))
		SLICE_GROW(xyz_array);
		SLICE_GROW(st_array);
		SLICE_GROW(normals_array);
		SLICE_GROW(snormals_array);
		SLICE_GROW(tnormals_array);
#undef SLICE_GROW
	}
	if (sliceindexes < ni * 2)
	{
		sliceindexes = ni * 2;
		out->indexes = BZ_Realloc(out->indexes, sliceindexes * sizeof(index_t));
	}
	memcpy(out->xyz_array, m->xyz_array, nv * sizeof(vecV_t));
	if (m->xyz2_array)
		for (i = 0; i < nv; i++)
			VectorInterpolate(m->xyz_array[i], m->xyz_blendw[1], m->xyz2_array[i], out->xyz_array[i]);
	memcpy(out->st_array, m->st_array, nv * sizeof(vec2_t));
	memcpy(out->normals_array, m->normals_array, nv * sizeof(vec3_t));
	memcpy(out->snormals_array, m->snormals_array, nv * sizeof(vec3_t));
	memcpy(out->tnormals_array, m->tnormals_array, nv * sizeof(vec3_t));
	for (i = 0; i < ni; i += 3)
	{
		index_t poly[4], a = m->indexes[i+2];
		int count = 0;
		float da;
		if (a >= nv || m->indexes[i] >= nv || m->indexes[i+1] >= nv) { m->numindexes = 0; return; }
		da = DotProduct(out->xyz_array[a], plane) + plane[3];
		for (k = 0; k < 3; k++)
		{
			index_t b = m->indexes[i+k];
			float db = DotProduct(out->xyz_array[b], plane) + plane[3];
			if ((da < 0 && db > 0) || (da > 0 && db < 0))
			{
				float t = da / (da - db);
				int j = out->numvertexes++;
				if (j >= MAX_INDICIES) { m->numindexes = 0; return; }
				poly[count++] = j;
				memcpy(out->xyz_array[j], out->xyz_array[a], sizeof(vecV_t));
				VectorInterpolate(out->xyz_array[a], t, out->xyz_array[b], out->xyz_array[j]);
				VectorInterpolate(m->normals_array[a], t, m->normals_array[b], out->normals_array[j]);
				VectorInterpolate(m->snormals_array[a], t, m->snormals_array[b], out->snormals_array[j]);
				VectorInterpolate(m->tnormals_array[a], t, m->tnormals_array[b], out->tnormals_array[j]);
				out->st_array[j][0] = (1-t)*m->st_array[a][0] + t*m->st_array[b][0];
				out->st_array[j][1] = (1-t)*m->st_array[a][1] + t*m->st_array[b][1];
			}
			if (db >= 0) poly[count++] = b;
			a = b;
			da = db;
		}
		for (k = 2; k < count; k++)
		{
			out->indexes[out->numindexes++] = poly[0];
			out->indexes[out->numindexes++] = poly[k-1];
			out->indexes[out->numindexes++] = poly[k];
		}
	}
	*m = *out;
}

void R_GAlias_DrawBatch(batch_t *batch)
{
	entity_t *e;

	galiasinfo_t *inf;
	model_t *clmodel;
	unsigned int surfnum;

	static mesh_t mesh;
	static mesh_t *meshl = &mesh;

//	qboolean needrecolour;
//	qboolean nolightdir;

	e = batch->ent;
	clmodel = e->model;

	currententity = e;
	/*nolightdir =*/ R_CalcModelLighting(e, clmodel);

	inf = Mod_Extradata (clmodel);
	if (inf)
	{
		memset(&mesh, 0, sizeof(mesh));
		for(surfnum=0; inf; inf=inf->nextsurf, surfnum++)
		{
			if (batch->user.alias.surfrefs[0] == surfnum)
			{
				if (e->flags & RF_PORTALSLICE)
				{
					Alias_GAliasBuildMesh(&mesh, &batch->vbo, inf, surfnum, e, false);
					batch->vbo = NULL; // the cut always uses CPU vertices
					R_AliasPortalSlice(&mesh, e->portalplane);
				}
				else
					Alias_GAliasBuildMesh(&mesh, &batch->vbo, inf, surfnum, e, R_GAlias_ShaderSkeletal(batch->shader));
				//nettest: override this surface's colour attribute with the prop instance's baked
				//per-vertex multiplier. Colours are in GLOBAL vertex order, so slice by the surface's
				//firstvert; the mesh's (local, 0-based) indices then address it correctly. The VC
				//permutation (BE_RenderMeshProgram) does light *= v_colour, preserving PBR. This runs
				//AFTER Alias_GAliasBuildMesh, which rewrites colours[0] every call, so it never leaks
				//between entities. Skipped on a vertex-count mismatch (wrong LOD/model) to stay in-bounds.
				//FTESurf Patch 259: the byte form takes priority, and is what the hl2 static props use.
				//Same slice, same guard, 4 bytes per vertex instead of 16 -- the attribute is declared
				//GL_UNSIGNED_BYTE + normalized, which gl_backend.c already spells for every colour array
				//(:801, and colourarraytype from colours_bytes at :5410).
				//firstvert < 0 is the hl2 loader's "no external per-vertex array addresses
				//this surface" marker, set when it could not build a scatter table for the
				//model (mod_hl2.c, Mod_HL2_BuildVhvMap).  Tested rather than left to the
				//arithmetic: -1 would otherwise pass the bound below and read four bytes
				//off the front of the array.
				if (qrenderer == QR_VULKAN && inf->firstvert >= 0 && inf->numverts <= e->vertlightverts &&
					inf->firstvert <= e->vertlightverts - inf->numverts && mesh.numvertexes == inf->numverts)
				{
					// Keep the model's shared VBO immutable. Vulkan streams just the
					// colour attribute for this instance and its local vertex indices.
					if (e->vertlightbytes)
					{
						mesh.colors4f_array[0] = NULL;
						mesh.colors4b_array = (void *)(e->vertlightbytes + (size_t)inf->firstvert * 4);
					}
					else if (e->vertlightcolors)
						mesh.colors4f_array[0] = e->vertlightcolors + inf->firstvert;
				}
				if (qrenderer == QR_OPENGL && batch->vbo)
				{
					//FTESurf Patch 262: clear FIRST, bind second.  Alias_GAliasBuildMesh's
					//early return (com_mesh.c:2015) hands back the scratch vbo_t without
					//rewriting colours[0] at all, and NEITHER of its paths ever clears
					//colours_bytes (:2346 memsets colours[0] only).  So a surface that
					//declined below used to inherit the PREVIOUS surface's slice pointer --
					//same entity, larger firstvert -- and read past the end of the array.
					//Patch 259's comment claimed this could not happen; that was true of the
					//path it looked at and not of the early return.
					batch->vbo->colours[0].gl.vbo = 0;
					batch->vbo->colours[0].gl.addr = NULL;
					batch->vbo->colours_bytes = false;

					// The local leg mesh carries its own bind-pose opacity. Rebind
					// from this surface, never a previous mesh's scratch slice.
					if ((e->flags & RF_FPFADE) && inf->ofs_rgbaf && mesh.numvertexes == inf->numverts)
						batch->vbo->colours[0] = inf->vborgba;
					else if (inf->ofs_rgbaub && !e->vertlightverts && mesh.numvertexes == inf->numverts && R_GAlias_ShaderDetail(batch->shader))
					{	//FTESurf Patch 2849: grass has the map's light in its own colours: it was drawn unlit
						batch->vbo->colours[0] = inf->vborgba;
						batch->vbo->colours_bytes = true;
					}
					else if (inf->firstvert >= 0 && inf->firstvert + inf->numverts <= e->vertlightverts)
					{
						if (e->vertlightbytes)
						{
#ifdef GLQUAKE
							//FTESurf Patch 262: prefer the GPU copy, creating it on the first
							//surface that asks.  Its .gl.addr is a byte offset into the buffer
							//where Patch 259's was a heap pointer, and offset+n is the same
							//expression as pointer+n, so one slice serves both and the fallback
							//needs no second branch.  Safe to read e->vertlightbytes here and
							//nowhere earlier: R_CalcModelLighting at the top of this function is
							//what clears it on an entity that does not own one.
							const vboarray_t *gpu = VertLightBuf_Acquire(e->vertlightbytes, (unsigned int)e->vertlightverts);
							if (gpu)
							{
								batch->vbo->colours[0].gl.vbo = gpu->gl.vbo;
								batch->vbo->colours[0].gl.addr = (qbyte*)gpu->gl.addr + (size_t)inf->firstvert*4;
							}
							else
#endif
							{
								batch->vbo->colours[0].gl.vbo = 0;
								batch->vbo->colours[0].gl.addr = e->vertlightbytes + (size_t)inf->firstvert*4;
							}
							batch->vbo->colours_bytes = true;
						}
						else if (e->vertlightcolors)
						{
							batch->vbo->colours[0].gl.vbo = 0;
							batch->vbo->colours[0].gl.addr = e->vertlightcolors + inf->firstvert;
							batch->vbo->colours_bytes = false;
						}
					}
				}
				batch->mesh = &meshl;
				if (!mesh.numindexes)
				{
					batch->meshes = 0;	//something went screwy
					batch->mesh = NULL;
				}
				return;
			}
		}
	}
	batch->meshes = 0;
	Con_Printf("Broken model surfaces mid-frame\n");
	return;
}

/*FTESurf Patch 1810: Source's LOD metric for a model at view depth z: 100 / the pixel width of a unit-diameter sphere
  (studio.h LODMetric, ComputePixelWidthOfSphere(origin, 0.5)), from the camera's fov and the view's own pixel width --
  which a shadow pass keeps (it swaps only pxrect and the projection). 0 (level 0) nearer than the camera.*/
float R_SourceLODMetric(float z)
{
	float t = (r_refdef.fov_x > 0 && r_refdef.fov_x < 179) ? tan(r_refdef.fov_x * (M_PI / 360)) : 1;
	float w = (vid.width > 0) ? r_refdef.vrect.width * (float)vid.pixelwidth / vid.width : vid.pixelwidth;
	float px = (z > 0) ? w * 0.5f / (t * z) : 0;
	return (px > 0) ? 100 / px : 0;
}
static qboolean r_galias_depthpass;	//FTESurf Patch 1911: BE_GenModelBatches is making a depth (or stencil) pass's batches
//FTESurf Patch 2232: each drawn surface's shader and skin for e, every LOD (GLSLWarm_PredictEntity)
void R_GAlias_EntityShaders(entity_t *e, void (*cb)(void *ctx, shader_t *s, texnums_t *skin), void *ctx)
{
	galiasinfo_t *inf;
	texnums_t *skin;
	shader_t *s;
	int surfnum;
	if (!e->model || e->model->type != mod_alias || e->model->loadstate != MLS_LOADED)
		return;
	for (inf = Mod_Extradata(e->model), surfnum = 0; inf; inf = inf->nextsurf, surfnum++)
	{
		if (!inf->numindexes)
			continue;
		skin = NULL;
		s = GL_ChooseSkin(inf, e->model, surfnum, e, &skin);
		if (s && e->forcedshader)
			s = e->forcedshader;
		if (s && !(s->flags & SHADER_NODRAW))
			cb(ctx, s, skin);
	}
}

//FTESurf Patch 2821: every skin's shader of each surface of a loaded model, and whether it will be drawn with its bones on
//the graphics card, as Alias_GAliasBuildMesh decides (MapReady_PredictModels)
void R_GAlias_ModelShaders(model_t *mod, void (*cb)(void *ctx, shader_t *s, qboolean skeletal), void *ctx)
{
	galiasinfo_t *inf;
	shader_t *s;
	int i, j;
	if (!mod || mod->type != mod_alias || mod->loadstate != MLS_LOADED)
		return;
	for (inf = Mod_Extradata(mod); inf; inf = inf->nextsurf)
	{
		qboolean bones = false;
		if (!inf->numindexes)
			continue;
#ifdef SKELETALMODELS
		bones = inf->numbones && inf->ofs_skel_idx && (!inf->ofs_skel_xyz || inf->ofs_skel_weight) && !inf->nummorphs &&
			(inf->mappedbones || inf->numbones <= sh_config.max_gpu_bones);
#endif
		for (i = 0; i < inf->numskins; i++)
			for (j = 0; j < inf->ofsskins[i].numframes; j++)
			{
				s = inf->ofsskins[i].frame[j].shader;
				if (s && !(s->flags & SHADER_NODRAW))
					cb(ctx, s, bones && R_GAlias_ShaderSkeletal(s));
			}
	}
}

//FTESurf Patch 2463: one surface's drawn shader (forcedshader wins) and skin, for a pass that builds its own batches
shader_t *R_GAlias_SurfaceShader(entity_t *e, galiasinfo_t *inf, int surfnum, texnums_t **skin)
{
	shader_t *s;
	*skin = NULL;
	s = GL_ChooseSkin(inf, e->model, surfnum, e, skin);
	if (s && e->forcedshader)
		s = e->forcedshader;
	return (s && !(s->flags & SHADER_NODRAW)) ? s : NULL;
}

void R_GAlias_GenerateBatches(entity_t *e, batch_t **batches)
{
	galiasinfo_t *inf;
	model_t *clmodel;
	shader_t *shader, *regshader;
	batch_t *b;
	int surfnum, j;
	shadersort_t sort;
	float lod;
	qboolean sizecullable;	//nettest Patch 100
	image_t *envmap = NULL;	//FTESurf Patch 1884: one nearest-cubemap search per entity, not one per surface
	qboolean envmapknown = false;

	texnums_t *skin;

	if ((r_refdef.externalview || r_refdef.recurse) && (e->flags & (RF_WEAPONMODEL|RF_FIRSTPERSON)))
		return;

	clmodel = e->model;
#ifdef QWSKINS
	/*switch model if we're the player model, and the player skin says a new model*/
	{
		extern int cl_playerindex;
		if (e->playerindex >= 0 && e->model == cl.model_precache[cl_playerindex])
		{
			clmodel = cl.players[e->playerindex].model;
			if (!clmodel || clmodel->type != mod_alias)
				clmodel = e->model;	//oops, never mind
		}
	}
#endif

	//nettest Patch 100: may this entity be culled purely for being small on screen?
	//Starts from the same exemptions the frustum cull below uses (a viewmodel has no meaningful
	//world size; a skeletal-object entity is posed by QC and may be drawn anywhere), then adds the
	//ones that only matter when culling by SIZE rather than by visibility:
	//  playerindex >= 0  -- a QW player (set from state->colormap-1 in cl_ents.c, else -1)
	//  RF_EXTERNALMODEL  -- the local player's own body in third person
	//  RF_FIRSTPERSON    -- eyes-only models
	//A distant enemy must never blink out, so players are exempt regardless of how small they get.
	//In this game the player proxies are CSQC skeletal objects and so are already covered by the
	//bonestate test, but the explicit checks keep this correct for plain packet-entity players too.
	sizecullable = !(e->flags & (RF_WEAPONMODEL|RF_EXTERNALMODEL|RF_FIRSTPERSON))
#ifdef SKELETALMODELS
				&& !e->framestate.bonestate
#endif
				&& e->playerindex < 0;

	if (!(e->flags & RF_WEAPONMODEL)
#ifdef SKELETALMODELS
		&& !e->framestate.bonestate
#endif
		)
	{
		if (R_CullEntityBox (e, clmodel->mins, clmodel->maxs))
			return;
#ifdef RTLIGHTS
		if (BE_LightCullModel(e->origin, clmodel))
			return;
	}
	else
	{
		if (BE_LightCullModel(r_origin, clmodel))
			return;
#endif
	}

	if (clmodel->tainted)
	{
		if (!ruleset_allow_modified_eyes.ival && !strcmp(clmodel->name, "progs/eyes.mdl"))
			return;
	}

	inf = Mod_Extradata (clmodel);

	//nettest Patch 100: the projected screen-coverage of the model's bounding sphere drives BOTH the
	//stock per-surface LOD selection AND the entity cull below, so it is computed once here.  It used
	//to be gated behind `if (clmodel->maxlod)`, i.e. it never ran at all for a model without authored
	//LOD data -- which is every asset in this game.  That left model entities frustum-culled ONLY: a
	//prop 3000qu away still generated batches, rebuilt its skeleton, sampled the lightmap, uploaded
	//its uniforms and issued draws in every pass, while covering almost no pixels.
	//
	//PERSPECTIVE PASSES ONLY (Patch 100a -- fixes "r_model_mincoverage kills self-shadowing").
	//The maths below is a PERSPECTIVE projected-sphere size, but Sh_GenShadowMap OVERWRITES
	//r_refdef.m_projection_std with the light's ORTHOGRAPHIC matrix (gl_shadow.c ->
	//Matrix4x4_CM_Orthographic) before generating the shadow faces.  Fed an ortho matrix the formula
	//is meaningless -- the perspective divide term (m[7]*r + m[11]*-z + m[15]) collapses to the
	//constant 1 -- so it fell under the threshold for everything and culled every caster out of the
	//depth map: models stopped shadowing themselves and each other the moment the cvar went nonzero.
	//(vpn/vieworg stay the CAMERA's through the shadow pass -- ONLY the projection is swapped -- which
	//is exactly what made this look correct right up until it wasn't.)
	//Testing the matrix directly, rather than plumbing bemode down through 4 call sites, keeps the
	//guard next to the assumption it protects and can never go stale:
	//  perspective (Matrix4x4_CM_Projection_Far): m[11] = -1, m[15] = 0
	//  orthographic (Matrix4x4_CM_Orthographic):  m[11] =  0, m[15] = 1
	//Costs us nothing: the fake-sun pass is already limited to the r_shadows_distance ortho box, so
	//the far props this cull targets were never drawn into it to begin with.
	//This also guards the STOCK LOD path, which shares the same latent flaw and would have selected
	//nonsense LOD levels in the shadow pass the moment any asset carried lodrange data.
	if (r_refdef.m_projection_std[11] != 0
	    && (clmodel->maxlod || r_model_mincoverage.value > 0))
	{
		vec3_t v;
		float z;

		float radius = clmodel->radius * ((e->scale > 0) ? e->scale : 1);	//Patch 1559: a scale-2 prop's sphere
		VectorSubtract(e->origin, r_refdef.vieworg, v);
		z = DotProduct(v, vpn);
		//nettest Patch 100b: `sizecullable` gates this return too, not just the coverage cull below.
		//e->origin is only a WORLD position for ordinary entities.  For RF_WEAPONMODEL it is
		//CAMERA-RELATIVE -- a few qu of bob/sway offset -- and is not composed with
		//r_refdef.weaponmatrix until R_RotateForEntity (gl_rmain.c), long after this point.  Feeding
		//that into a world-space near-plane test degenerates to
		//    cull  <=>  dot(vieworg, vpn) > clmodel->radius
		//i.e. the viewmodel vanishes based on where the player STANDS and which way they LOOK --
		//roughly half of all yaw directions once you are further than `radius` from the map origin.
		//(Reported as "the AK47 disappears at certain angles"; v_ak47.mdl has radius 58.)  Upstream
		//never hit this because the whole block was gated behind `clmodel->maxlod`, which is 0 for
		//every asset in this game; Patch 100 opened it via r_model_mincoverage.
		//Skeletal-object entities are excluded for the same class of reason: QC poses them by bone
		//and their geometry need not be anywhere near e->origin.
		//When exempt we fall through to the `z < 0` branch and take lod 0, which is what a
		//viewmodel wants anyway -- it is never a LOD candidate.
		if (sizecullable && z < -radius)
			return;		//furthest extent of bounding sphere is nearer than the near clip plane, and thus completely invisible
		else if (z < 0)
			lod = 0;	//nearer than the camera, use the highest lod (and never size-cull)
		else
		{
			//if the ent is in the middle of the screen, then the right edge of its sphere is at what percentage of the width of the screen...?

			//simplified Matrix4x4_CM_Transform4
			float coverage = (r_refdef.m_projection_std[5]*radius + r_refdef.m_projection_std[ 9]*-z + r_refdef.m_projection_std[13]) /
							 (r_refdef.m_projection_std[7]*radius + r_refdef.m_projection_std[11]*-z + r_refdef.m_projection_std[15]);

			//nettest Patch 100: size cull.  Culling HERE (before Mod_Extradata's surface walk below)
			//drops the whole per-entity cost -- batch-gen, Alias_GAliasBuildMesh's bone build,
			//R_CalcModelLighting's recursive lightmap sample, the uniform upload and the draw -- not
			//just triangles.  Both the main pass and the r_shadows 2 depth pass funnel through this
			//one function via BE_GenModelBatches, so one test culls both.
			//Coverage is a fraction of the screen, so this is size-aware: a large prop stays visible
			//much further out than a small one at the same distance -- which is what you want, and
			//what a raw distance cull cannot do.
			//`sizecullable` deliberately excludes players/viewmodels/skeletal-object entities: an
			//enemy going invisible at range is a gameplay bug, not an optimisation.
			if (r_model_mincoverage.value > 0 && coverage < r_model_mincoverage.value && sizecullable)
				return;

			if (clmodel->engineflags & MDLF_SOURCELOD)
			{	//FTESurf Patch 1810: Source's metric, 100 / the pixel width of a unit-diameter sphere at the model
				//(studio.h LODMetric, ComputePixelWidthOfSphere(origin, 0.5)), against the VTX switch points -- from the
				//camera's fov and the window's width, which a perspective shadow face keeps (it swaps only pxrect and the
				//projection), so a caster casts the level it draws; a viewmodel always takes level 0
				lod = (e->flags & RF_WEAPONMODEL) ? 0 : R_SourceLODMetric(z);
			}
			else if (clmodel->maxlod)
			{
				lod = 1-(coverage*r_lodscale.value);
				lod = bound(0, lod, 1);	//so lodbias is a little more reliable.
				lod *= clmodel->maxlod;
				lod += r_lodbias.value;
				lod = max(0, lod);	//never nearer than 0, the min value check wouldn't cope.
			}
			else
				lod = 0;
		}
	}
	else if ((clmodel->engineflags & MDLF_SOURCELOD) && !(e->flags & RF_WEAPONMODEL))
	{	//FTESurf Patch 1810: an orthographic pass (the sun cascades) keeps the camera's vieworg/vpn, so a caster casts the
		//level it is drawn at here too
		vec3_t v;
		VectorSubtract(e->origin, r_refdef.vieworg, v);
		lod = R_SourceLODMetric(DotProduct(v, vpn));
	}
	else
		lod = 0;

	for(surfnum=0; inf; inf=inf->nextsurf, surfnum++)
	{
		if (!inf->numindexes)
			continue;
		if (lod < inf->mindist || (inf->maxdist && lod >= inf->maxdist))
			continue;

		regshader = GL_ChooseSkin(inf, clmodel, surfnum, e, &skin);
		if (!regshader)
			continue;
		// The first-person leg pass supplies blending, not a replacement
		// paint job. Keep IQM skin and player-colour texture bindings.
		if (!skin && e->forcedshader && (e->flags & RF_FPFADE))
			skin = regshader->defaulttextures;
		shader = e->forcedshader?e->forcedshader:regshader;
		if (shader && !(shader->flags & SHADER_NODRAW))
		{
			b = BE_GetTempBatch();
			if (!b)
				break;

			b->buildmeshes = R_GAlias_DrawBatch;
			b->ent = e;
			// Viewmodel origin is camera-local (usually zero), not a map position.
			//FTESurf Patch 1884: Mod_CubemapForOrigin walks every env_cubemap in the map, and it ran for each surface of
			//each entity in every pass (the views, the 3D sky, each sun cascade); its answer depends on the origin alone
			if (!envmapknown)
			{	//FTESurf Patch 1911: a depth pass's programs take no reflection cube (and identical props then sort together)
				envmap = r_galias_depthpass ? NULL : Mod_CubemapForOrigin(cl.worldmodel, (e->flags & RF_WEAPONMODEL)?r_refdef.vieworg:e->origin);
				envmapknown = true;
			}
			b->envmap = envmap;
#if defined(Q3BSPS) || defined(RFBSPS)
			b->fog = Mod_FogForOrigin(cl.worldmodel, (e->flags & RF_WEAPONMODEL)?r_refdef.vieworg:e->origin);
#endif
			b->mesh = NULL;
			b->firstmesh = 0;
			b->meshes = 1;
			b->skin = skin;
			b->texture = NULL;
			b->shader = shader;
			for (j = 0; j < MAXRLIGHTMAPS; j++)
			{
				b->lightmap[j] = -1;
				b->lmlightstyle[j] = INVALID_LIGHTSTYLE;
			}
			b->user.alias.surfrefs[0] = surfnum;
			b->flags = 0;
			sort = shader->sort;
			if (e->flags & RF_FORCECOLOURMOD)
				b->flags |= BEF_FORCECOLOURMOD;
			if (e->flags & RF_ADDITIVE)
			{
				b->flags |= BEF_FORCEADDITIVE;
				if (sort < SHADER_SORT_ADDITIVE)
					sort = SHADER_SORT_ADDITIVE;
			}
			if (e->flags & RF_TRANSLUCENT)
			{
				b->flags |= BEF_FORCETRANSPARENT;
				if (SHADER_SORT_PORTAL < sort && sort < SHADER_SORT_BLEND)
					sort = SHADER_SORT_BLEND;
			}
#ifdef HEXEN2
			else if (e->drawflags & DRF_TRANSLUCENT)
			{
				b->flags |= BEF_FORCETRANSPARENT;
				if (SHADER_SORT_PORTAL < sort && sort < SHADER_SORT_BLEND)
					sort = SHADER_SORT_BLEND;
				e->shaderRGBAf[3] = r_wateralpha.value;
			}
#endif
			if (e->flags & RF_NODEPTHTEST)
			{
				b->flags |= BEF_FORCENODEPTH;
				if (sort < SHADER_SORT_NEAREST)
					sort = SHADER_SORT_NEAREST;
			}
			if ((e->flags & RF_NOSHADOW) || (clmodel->engineflags & MDLF_NOSHADOWS))
				b->flags |= BEF_NOSHADOWS;
			b->vbo = NULL;
			if (e->flags & RF_WEAPONMODEL)
			{
				batch_t **tail = &batches[SHADER_SORT_NEAREST];
				// World glows may intentionally ignore depth. Draw held meshes LAST,
				// not just with compressed depth, so those glows cannot cover the gun.
				while (*tail)
					tail = &(*tail)->next;
				b->next = NULL;
				*tail = b;
			}
			else
			{
				b->next = batches[sort];
				batches[sort] = b;
			}
		}
	}
}

#if 0
void R_Sprite_GenerateBatches(entity_t *e, batch_t **batches)
{
	galiasinfo_t *inf;
	model_t *clmodel;
	shader_t *shader;
	batch_t *b;
	int surfnum;

	texnums_t *skin;

	if (r_refdef.externalview && e->flags & Q2RF_WEAPONMODEL)
		return;

	clmodel = e->model;

	if (!(e->flags & Q2RF_WEAPONMODEL))
	{
		if (R_CullEntityBox (e, clmodel->mins, clmodel->maxs))
			return;
#ifdef RTLIGHTS
		if (BE_LightCullModel(e->origin, clmodel))
			return;
	}
	else
	{
		if (BE_LightCullModel(r_origin, clmodel))
			return;
#endif
	}

	if (clmodel->tainted)
	{
		if (!ruleset_allow_modified_eyes.ival && !strcmp(clmodel->name, "progs/eyes.mdl"))
			return;
	}

	inf = RMod_Extradata (clmodel);

	if (!e->model || e->forcedshader)
	{
		//fixme
		return;
	}
	else
	{
		frame = R_GetSpriteFrame (e);
		psprite = e->model->cache.data;
		sprtype = psprite->type;
		shader = frame->shader;
	}

	if (shader)
	{
		b = BE_GetTempBatch();
		if (!b)
			break;

		b->buildmeshes = R_Sprite_DrawBatch;
		b->ent = e;
		b->mesh = NULL;
		b->firstmesh = 0;
		b->meshes = 1;
		b->skin = frame-;
		b->texture = NULL;
		b->shader = frame->shader;
		for (j = 0; j < MAXRLIGHTMAPS; j++)
			b->lightmap[j] = -1;
		b->surf_first = surfnum;
		b->flags = 0;
		b->vbo = NULL;
		b->next = batches[shader->sort];
		batches[shader->sort] = b;
	}
}
#endif

//returns the rotated offset of the two points in result
void RotateLightVector(const vec3_t *axis, const vec3_t origin, const vec3_t lightpoint, vec3_t result)
{
	vec3_t offs;

	offs[0] = lightpoint[0] - origin[0];
	offs[1] = lightpoint[1] - origin[1];
	offs[2] = lightpoint[2] - origin[2];

	result[0] = DotProduct (offs, axis[0]);
	result[1] = DotProduct (offs, axis[1]);
	result[2] = DotProduct (offs, axis[2]);
}

#if defined(RTLIGHTS)
/*
static void GL_LightMesh (mesh_t *mesh, vec3_t lightpos, vec3_t colours, float radius)
{
	vec3_t dir;
	int i;
	float dot, d, f, a;

	vecV_t *xyz = mesh->xyz_array;
	vec3_t *normals = mesh->normals_array;
	vec4_t *out = mesh->colors4f_array;

	if (!out)
		return;	//urm..

	if (normals)
	{
		for (i = 0; i < mesh->numvertexes; i++)
		{
			VectorSubtract(lightpos, xyz[i], dir);
			dot = DotProduct(dir, normals[i]);
			if (dot > 0)
			{
				d = DotProduct(dir, dir)/radius;
				a = 1/d;
				if (a>0)
				{
					a *= dot/sqrt(d);
					f = a*colours[0];
					out[i][0] = f;

					f = a*colours[1];
					out[i][1] = f;

					f = a*colours[2];
					out[i][2] = f;
				}
				else
				{
					out[i][0] = 0;
					out[i][1] = 0;
					out[i][2] = 0;
				}
			}
			else
			{
				out[i][0] = 0;
				out[i][1] = 0;
				out[i][2] = 0;
			}
			out[i][3] = 1;
		}
	}
	else
	{
		for (i = 0; i < mesh->numvertexes; i++)
		{
			VectorSubtract(lightpos, xyz[i], dir);
			out[i][0] = colours[0];
			out[i][1] = colours[1];
			out[i][2] = colours[2];
			out[i][3] = 1;
		}
	}
}
*/

//courtesy of DP
static void R_BuildBumpVectors(const float *v0, const float *v1, const float *v2, const float *tc0, const float *tc1, const float *tc2, float *fte_restrict svector3f, float *fte_restrict tvector3f, float *fte_restrict normal3f)
{
	float f, tangentcross[3], v10[3], v20[3], tc10[2], tc20[2];
	// 79 add/sub/negate/multiply (1 cycle), 1 compare (3 cycle?), total cycles not counting load/store/exchange roughly 82 cycles
	// 6 add, 28 subtract, 39 multiply, 1 compare, 50% chance of 6 negates

	// 6 multiply, 9 subtract
	VectorSubtract(v1, v0, v10);
	VectorSubtract(v2, v0, v20);
	normal3f[0] = v10[1] * v20[2] - v10[2] * v20[1];
	normal3f[1] = v10[2] * v20[0] - v10[0] * v20[2];
	normal3f[2] = v10[0] * v20[1] - v10[1] * v20[0];
	// 12 multiply, 10 subtract
	tc10[1] = tc1[1] - tc0[1];
	tc20[1] = tc2[1] - tc0[1];
	svector3f[0] = tc10[1] * v20[0] - tc20[1] * v10[0];
	svector3f[1] = tc10[1] * v20[1] - tc20[1] * v10[1];
	svector3f[2] = tc10[1] * v20[2] - tc20[1] * v10[2];
	tc10[0] = tc1[0] - tc0[0];
	tc20[0] = tc2[0] - tc0[0];
	tvector3f[0] = tc10[0] * v20[0] - tc20[0] * v10[0];
	tvector3f[1] = tc10[0] * v20[1] - tc20[0] * v10[1];
	tvector3f[2] = tc10[0] * v20[2] - tc20[0] * v10[2];
	// 12 multiply, 4 add, 6 subtract
	f = DotProduct(svector3f, normal3f);
	svector3f[0] -= f * normal3f[0];
	svector3f[1] -= f * normal3f[1];
	svector3f[2] -= f * normal3f[2];
	f = DotProduct(tvector3f, normal3f);
	tvector3f[0] -= f * normal3f[0];
	tvector3f[1] -= f * normal3f[1];
	tvector3f[2] -= f * normal3f[2];
	// if texture is mapped the wrong way (counterclockwise), the tangents
	// have to be flipped, this is detected by calculating a normal from the
	// two tangents, and seeing if it is opposite the surface normal
	// 9 multiply, 2 add, 3 subtract, 1 compare, 50% chance of: 6 negates
	CrossProduct(tvector3f, svector3f, tangentcross);
	if (DotProduct(tangentcross, normal3f) < 0)
	{
		VectorNegate(svector3f, svector3f);
		VectorNegate(tvector3f, tvector3f);
	}
}

#if 0
//courtesy of DP
void R_AliasGenerateTextureVectors(mesh_t *mesh, float *fte_restrict normal3f, float *fte_restrict svector3f, float *fte_restrict tvector3f)
{
	int i;
	float sdir[3], tdir[3], normal[3], *v;
	index_t *e;
	float *vertex3f = (float*)mesh->xyz_array;
	float *texcoord2f = (float*)mesh->st_array;
	// clear the vectors
//	if (svector3f)
		memset(svector3f, 0, mesh->numvertexes * sizeof(float[3]));
//	if (tvector3f)
		memset(tvector3f, 0, mesh->numvertexes * sizeof(float[3]));
//	if (normal3f)
		memset(normal3f, 0, mesh->numvertexes * sizeof(float[3]));
	// process each vertex of each triangle and accumulate the results
	for (e = mesh->indexes; e < mesh->indexes+mesh->numindexes; e += 3)
	{
		R_BuildBumpVectors(vertex3f + e[0] * 3, vertex3f + e[1] * 3, vertex3f + e[2] * 3, texcoord2f + e[0] * 2, texcoord2f + e[1] * 2, texcoord2f + e[2] * 2, sdir, tdir, normal);
//		if (!areaweighting)
//		{
//			VectorNormalize(sdir);
//			VectorNormalize(tdir);
//			VectorNormalize(normal);
//		}
//		if (svector3f)
			for (i = 0;i < 3;i++)
				VectorAdd(svector3f + e[i]*3, sdir, svector3f + e[i]*3);
//		if (tvector3f)
			for (i = 0;i < 3;i++)
				VectorAdd(tvector3f + e[i]*3, tdir, tvector3f + e[i]*3);
//		if (normal3f)
			for (i = 0;i < 3;i++)
				VectorAdd(normal3f + e[i]*3, normal, normal3f + e[i]*3);
	}
	// now we could divide the vectors by the number of averaged values on
	// each vertex...  but instead normalize them
	// 4 assignments, 1 divide, 1 sqrt, 2 adds, 6 multiplies
	if (svector3f)
		for (i = 0, v = svector3f;i < mesh->numvertexes;i++, v += 3)
			VectorNormalize(v);
	// 4 assignments, 1 divide, 1 sqrt, 2 adds, 6 multiplies
	if (tvector3f)
		for (i = 0, v = tvector3f;i < mesh->numvertexes;i++, v += 3)
			VectorNormalize(v);
	// 4 assignments, 1 divide, 1 sqrt, 2 adds, 6 multiplies
	if (normal3f)
		for (i = 0, v = normal3f;i < mesh->numvertexes;i++, v += 3)
			VectorNormalize(v);
}
#endif

//calculate S+T vectors without also breaking the normals
void R_Generate_Mesh_ST_Vectors(mesh_t *mesh)
{
	int i;
	vec3_t sdir, tdir, normal, *s, *t, *n;
	index_t *e;
	vecV_t *vertex3f = mesh->xyz_array;
	vec2_t *texcoord2f = mesh->st_array;
	vec3_t *normal3f = mesh->normals_array;
	vec3_t *fte_restrict svector3f = mesh->snormals_array;
	vec3_t *fte_restrict tvector3f = mesh->tnormals_array;
	float frac;
	// clear the vectors
	memset(svector3f, 0, mesh->numvertexes * sizeof(float[3]));
	memset(tvector3f, 0, mesh->numvertexes * sizeof(float[3]));
	// process each vertex of each triangle and accumulate the results
	for (e = mesh->indexes; e < mesh->indexes+mesh->numindexes; e += 3)
	{
		R_BuildBumpVectors(vertex3f[e[0]], vertex3f[e[1]], vertex3f[e[2]], texcoord2f[e[0]], texcoord2f[e[1]], texcoord2f[e[2]], sdir, tdir, normal);
//		if (!areaweighting)
//		{
//			VectorNormalize(sdir);
//			VectorNormalize(tdir);
//		}
		for (i = 0;i < 3;i++)
			VectorAdd(svector3f[e[i]], sdir, svector3f[e[i]]);
		for (i = 0;i < 3;i++)
			VectorAdd(tvector3f[e[i]], tdir, tvector3f[e[i]]);
	}
	for (i = 0, s = svector3f, t = tvector3f, n = normal3f;i < mesh->numvertexes;i++, s++, t++, n++)
	{
		frac = -DotProduct(*s, *n);
		VectorMA(*s, frac, *n, *s);
		VectorNormalize(*s);

		frac = -DotProduct(*t, *n);
		VectorMA(*t, frac, *n, *t);
		VectorNormalize(*t);
	}
}

//FIXME: Be less agressive.
//This function will have to be called twice (for geforce cards), with the same data, so do the building once and rendering twice.
void R_DrawGAliasShadowVolume(entity_t *e, vec3_t lightpos, float radius)
{
	model_t *clmodel = e->model;
	galiasinfo_t *inf;
	mesh_t mesh;
	vec3_t lightorg;
	int surfnum = 0;

	if (qrenderer != QR_OPENGL)
		return;

	if (clmodel->engineflags & MDLF_NOSHADOWS)
		return;
	if (r_noaliasshadows.ival)
		return;

//	if (e->shaderRGBAf[3] < 0.5)
//		return;

	RotateLightVector((void *)e->axis, e->origin, lightpos, lightorg);

	if (Length(lightorg) > radius + clmodel->radius)
		return;

	BE_SelectEntity(e);

	inf = Mod_Extradata (clmodel);
	while(inf)
	{
		if (inf->ofs_trineighbours)
		{
			Alias_GAliasBuildMesh(&mesh, NULL, inf, surfnum, e, false);
			R_CalcFacing(&mesh, lightorg);
			R_ProjectShadowVolume(&mesh, lightorg);
			R_DrawShadowVolume(&mesh);
		}

		inf = inf->nextsurf;

		surfnum++;
	}
}
#endif





#if 0
static int R_FindTriangleWithEdge ( index_t *indexes, int numtris, index_t start, index_t end, int ignore)
{
	int i;
	int match, count;

	count = 0;
	match = -1;

	for (i = 0; i < numtris; i++, indexes += 3)
	{
		if ( (indexes[0] == start && indexes[1] == end)
			|| (indexes[1] == start && indexes[2] == end)
			|| (indexes[2] == start && indexes[0] == end) ) {
			if (i != ignore)
				match = i;
			count++;
		} else if ( (indexes[1] == start && indexes[0] == end)
			|| (indexes[2] == start && indexes[1] == end)
			|| (indexes[0] == start && indexes[2] == end) ) {
			count++;
		}
	}

	// detect edges shared by three triangles and make them seams
	if (count > 2)
		match = -1;

	return match;
}
#endif

#if 0
static void R_BuildTriangleNeighbours ( int *neighbours, index_t *indexes, int numtris )
{
	int i, *n;
	index_t *index;

	for (i = 0, index = indexes, n = neighbours; i < numtris; i++, index += 3, n += 3)
	{
		n[0] = R_FindTriangleWithEdge (indexes, numtris, index[1], index[0], i);
		n[1] = R_FindTriangleWithEdge (indexes, numtris, index[2], index[1], i);
		n[2] = R_FindTriangleWithEdge (indexes, numtris, index[0], index[2], i);
	}
}
#endif




#if 0
void GL_GenerateNormals(float *orgs, float *normals, int *indicies, int numtris, int numverts)
{
	vec3_t d1, d2;
	vec3_t norm;
	int t, i, v1, v2, v3;
	int tricounts[MD2MAX_VERTS];
	vec3_t combined[MD2MAX_VERTS];
	int triremap[MD2MAX_VERTS];
	if (numverts > MD2MAX_VERTS)
		return;	//not an issue, you just loose the normals.

	memset(triremap, 0, numverts*sizeof(triremap[0]));

	v2=0;
	for (i = 0; i < numverts; i++)	//weld points
	{
		for (v1 = 0; v1 < v2; v1++)
		{
			if (orgs[i*3+0] == combined[v1][0] &&
				orgs[i*3+1] == combined[v1][1] &&
				orgs[i*3+2] == combined[v1][2])
			{
				triremap[i] = v1;
				break;
			}
		}
		if (v1 == v2)
		{
			combined[v1][0] = orgs[i*3+0];
			combined[v1][1] = orgs[i*3+1];
			combined[v1][2] = orgs[i*3+2];
			v2++;

			triremap[i] = v1;
		}
	}
	memset(tricounts, 0, v2*sizeof(tricounts[0]));
	memset(combined, 0, v2*sizeof(*combined));

	for (t = 0; t < numtris; t++)
	{
		v1 = triremap[indicies[t*3]];
		v2 = triremap[indicies[t*3+1]];
		v3 = triremap[indicies[t*3+2]];

		VectorSubtract((orgs+v2*3), (orgs+v1*3), d1);
		VectorSubtract((orgs+v3*3), (orgs+v1*3), d2);
		CrossProduct(d1, d2, norm);
		VectorNormalize(norm);

		VectorAdd(norm, combined[v1], combined[v1]);
		VectorAdd(norm, combined[v2], combined[v2]);
		VectorAdd(norm, combined[v3], combined[v3]);

		tricounts[v1]++;
		tricounts[v2]++;
		tricounts[v3]++;
	}

	for (i = 0; i < numverts; i++)
	{
		if (tricounts[triremap[i]])
		{
			VectorScale(combined[triremap[i]], 1.0f/tricounts[triremap[i]], normals+i*3);
		}
	}
}
#endif
#endif







#if defined(Q2CLIENT) || defined(Q3CLIENT)
//q3 lightning gun / q3 railgun / q2 beams
static void R_Beam_GenerateTrisoup(entity_t *e, int bemode)
{
	float lightmap;
	unsigned int batchflags = 0;
	vecV_t *xyz;
	vec2_t *st;
	vec4_t *rgba;
	scenetris_t *t;
	shader_t *shader = NULL;
	float scale, length;
	vec3_t dir, v, cr;

	shader = e->forcedshader;
	if (!shader)
		shader = R_RegisterShader("q2beam", SUF_NONE,
			"{\n"
				"{\n"
					"map $whiteimage\n"
					"rgbgen vertex\n"
					"alphagen vertex\n"
					"blendfunc blend\n"
				"}\n"
			"}\n"
			);

	batchflags = 0;
//	if (e->flags & RF_NOSHADOW)
		batchflags |= BEF_NOSHADOWS;
	if (e->flags & RF_ADDITIVE)
		batchflags |= BEF_FORCEADDITIVE;
	if (e->flags & RF_TRANSLUCENT)
		batchflags |= BEF_FORCETRANSPARENT;
	if (e->flags & RF_NODEPTHTEST)
		batchflags |= BEF_FORCENODEPTH;
	if (e->flags & RF_FORCECOLOURMOD)
		batchflags |= BEF_FORCECOLOURMOD;
	if (shader->flags & SHADER_NODLIGHT)
		batchflags |= BEF_NODLIGHT;

	if ((batchflags & BEF_NODLIGHT) || (shader->flags & SHADER_NODLIGHT) || bemode != BEM_STANDARD)
	{
		//unlit sprites are just fullbright
		lightmap = 1;
	}
	else
	{
#ifdef RTLIGHTS
		extern cvar_t r_shadow_realtime_world_lightmaps;
		//lit sprites need to sample the world lighting. with rtlights that generally means they're 0.
		if (r_shadow_realtime_world.ival)
			lightmap = r_shadow_realtime_world_lightmaps.value;
		else
#endif
			lightmap = 1;
	}

	if (cl_numstris && cl_stris[cl_numstris-1].shader == shader && cl_stris[cl_numstris-1].flags == batchflags)
		t = &cl_stris[cl_numstris-1];
	else
	{
		if (cl_numstris == cl_maxstris)
		{
			cl_maxstris += 8;
			cl_stris = BZ_Realloc(cl_stris, sizeof(*cl_stris)*cl_maxstris);
		}
		t = &cl_stris[cl_numstris++];
		t->shader = shader;
		t->numidx = 0;
		t->numvert = 0;
		t->firstidx = cl_numstrisidx;
		t->firstvert = cl_numstrisvert;
		t->flags = batchflags;
	}

	if (cl_numstrisidx+6 > cl_maxstrisidx)
	{
		cl_maxstrisidx=cl_numstrisidx+6 + 64;
		cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
	}
	if (cl_numstrisvert+4 > cl_maxstrisvert)
		cl_stris_ExpandVerts(cl_numstrisvert+64);

	xyz = &cl_strisvertv[cl_numstrisvert];
	st = &cl_strisvertt[cl_numstrisvert];
	rgba = &cl_strisvertc[cl_numstrisvert];

	cl_strisidx[cl_numstrisidx++] = t->numvert+0;
	cl_strisidx[cl_numstrisidx++] = t->numvert+1;
	cl_strisidx[cl_numstrisidx++] = t->numvert+2;
	cl_strisidx[cl_numstrisidx++] = t->numvert+0;
	cl_strisidx[cl_numstrisidx++] = t->numvert+2;
	cl_strisidx[cl_numstrisidx++] = t->numvert+3;
	t->numidx += 6;
	t->numvert += 4;
	cl_numstrisvert += 4;

	scale = e->scale*5;
	if (!scale)
		scale = 5;

	if (shader->flags & SHADER_CULL_FRONT)
		scale *= -1;

	VectorSubtract(e->origin, e->oldorigin, dir);
	length = Length(dir);

	Vector2Set(st[0], 0, 1);
	Vector2Set(st[1], 0, 0);
	Vector2Set(st[2], length/128, 0);
	Vector2Set(st[3], length/128, 1);

	VectorSubtract(r_refdef.vieworg, e->origin, v);
	CrossProduct(v, dir, cr);
	VectorNormalize(cr);

	VectorMA(e->origin, -scale/2, cr, xyz[0]);
	VectorMA(e->origin, scale/2, cr, xyz[1]);

	VectorSubtract(r_refdef.vieworg, e->oldorigin, v);
	CrossProduct(v, dir, cr);
	VectorNormalize(cr);

	VectorMA(e->oldorigin, scale/2, cr, xyz[2]);
	VectorMA(e->oldorigin, -scale/2, cr, xyz[3]);

	if (e->shaderRGBAf[0] != 0 || e->shaderRGBAf[1] != 0 || e->shaderRGBAf[2] != 0 || (batchflags & BEF_FORCECOLOURMOD))
	{
		if (e->shaderRGBAf[0] > 1)
			e->shaderRGBAf[0] = 1;
		if (e->shaderRGBAf[1] > 1)
			e->shaderRGBAf[1] = 1;
		if (e->shaderRGBAf[2] > 1)
			e->shaderRGBAf[2] = 1;
	}
	else
	{
		e->shaderRGBAf[0] = 1;
		e->shaderRGBAf[1] = 1;
		e->shaderRGBAf[2] = 1;
	}

	VectorScale(e->shaderRGBAf, lightmap, rgba[0]);
	rgba[0][3] = e->shaderRGBAf[3];
	Vector4Copy(rgba[0], rgba[1]);
	Vector4Copy(rgba[0], rgba[2]);
	Vector4Copy(rgba[0], rgba[3]);
}
#endif

static void R_Sprite_GenerateTrisoup(entity_t *e, int bemode)
{
	vec3_t	point;
	mspriteframe_t	genframe;
	vec3_t		spraxis[3];
	msprite_t		*psprite;
	vec3_t sprorigin;
	unsigned int sprtype;
	float lightmap;
	unsigned int batchflags = 0;
	vecV_t *xyz;
	vec2_t *st;
	vec4_t *rgba;
	scenetris_t *t;

	shader_t *shader = NULL;
	mspriteframe_t *frame;

	if (!e->model || e->model->type != mod_sprite || e->forcedshader)
	{
		frame = NULL;
		shader = e->forcedshader;
		if (!shader)
			shader = R_RegisterShader("q2beam", SUF_NONE,
				"{\n"
					"{\n"
						"map $whiteimage\n"
						"rgbgen vertex\n"
						"alphagen vertex\n"
						"blendfunc blend\n"
					"}\n"
				"}\n"
				);
	}
	else
	{
		if (!(e->flags & RF_WEAPONMODEL))
		{
			if (R_CullEntityBox (e, e->model->mins, e->model->maxs))
				return;
	#ifdef RTLIGHTS
			if (BE_LightCullModel(e->origin, e->model))
				return;
		}
		else
		{
			if (BE_LightCullModel(r_origin, e->model))
				return;
	#endif
		}

		// don't even bother culling, because it's just a single
		// polygon without a surface cache
		frame = R_GetSpriteFrame(e);
		if (!frame)	//nettest: sprite model failed to load (e.g. a Source .vmt handed to the model loader) — draw nothing rather than NULL-deref frame->shader
			return;
		shader = frame->shader;
	}

	batchflags = 0;
//	if (e->flags & RF_NOSHADOW)
		batchflags |= BEF_NOSHADOWS;
	if (e->flags & RF_ADDITIVE)
		batchflags |= BEF_FORCEADDITIVE;
	if (e->flags & RF_TRANSLUCENT)
		batchflags |= BEF_FORCETRANSPARENT;
	if (e->flags & RF_NODEPTHTEST)
		batchflags |= BEF_FORCENODEPTH;
	if (e->flags & RF_FORCECOLOURMOD)
		batchflags |= BEF_FORCECOLOURMOD;
	if (shader->flags & SHADER_NODLIGHT)
		batchflags |= BEF_NODLIGHT;
//	if (shader->flags & RF_TWOSIDED)
//		batchflags |= BEF_FORCETWOSIDED;

	if ((batchflags & BEF_NODLIGHT) || (shader->flags & SHADER_NODLIGHT) || bemode != BEM_STANDARD)
	{
		//unlit sprites are just fullbright
		lightmap = 1;
	}
	else
	{
#ifdef RTLIGHTS
		extern cvar_t r_shadow_realtime_world_lightmaps;
		//lit sprites need to sample the world lighting. with rtlights that generally means they're 0.
		if (r_shadow_realtime_world.ival)
			lightmap = r_shadow_realtime_world_lightmaps.value;
		else
#endif
			lightmap = 1;
	}

	if (e->flags & RF_WEAPONMODELNOBOB)
	{
		sprorigin[0] = r_refdef.weaponmatrix[3][0];
		sprorigin[1] = r_refdef.weaponmatrix[3][1];
		sprorigin[2] = r_refdef.weaponmatrix[3][2];
		VectorMA(sprorigin, e->origin[0], r_refdef.weaponmatrix[0], sprorigin);
		VectorMA(sprorigin, e->origin[1], r_refdef.weaponmatrix[1], sprorigin);
		VectorMA(sprorigin, e->origin[2], r_refdef.weaponmatrix[2], sprorigin);
//		VectorMA(sprorigin, 12, vpn, sprorigin);

//		batchflags |= BEF_FORCENODEPTH;
	}
	else if (e->flags & RF_WEAPONMODEL)
	{
		sprorigin[0] = r_refdef.weaponmatrix_bob[3][0];
		sprorigin[1] = r_refdef.weaponmatrix_bob[3][1];
		sprorigin[2] = r_refdef.weaponmatrix_bob[3][2];
		VectorMA(sprorigin, e->origin[0], r_refdef.weaponmatrix_bob[0], sprorigin);
		VectorMA(sprorigin, e->origin[1], r_refdef.weaponmatrix_bob[1], sprorigin);
		VectorMA(sprorigin, e->origin[2], r_refdef.weaponmatrix_bob[2], sprorigin);
//		VectorMA(sprorigin, 12, vpn, sprorigin);

//		batchflags |= BEF_FORCENODEPTH;
	}
	else
		VectorCopy(e->origin, sprorigin);


	if (cl_numstris && cl_stris[cl_numstris-1].shader == shader && cl_stris[cl_numstris-1].flags == batchflags)
		t = &cl_stris[cl_numstris-1];
	else
	{
		if (cl_numstris == cl_maxstris)
		{
			cl_maxstris += 8;
			cl_stris = BZ_Realloc(cl_stris, sizeof(*cl_stris)*cl_maxstris);
		}
		t = &cl_stris[cl_numstris++];
		t->shader = shader;
		t->numidx = 0;
		t->numvert = 0;
		t->firstidx = cl_numstrisidx;
		t->firstvert = cl_numstrisvert;
		t->flags = batchflags;
	}

	if (cl_numstrisidx+6 > cl_maxstrisidx)
	{
		cl_maxstrisidx=cl_numstrisidx+6 + 64;
		cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
	}
	if (cl_numstrisvert+4 > cl_maxstrisvert)
		cl_stris_ExpandVerts(cl_numstrisvert+64);

	xyz = &cl_strisvertv[cl_numstrisvert];
	st = &cl_strisvertt[cl_numstrisvert];
	rgba = &cl_strisvertc[cl_numstrisvert];

	cl_strisidx[cl_numstrisidx++] = t->numvert+0;
	cl_strisidx[cl_numstrisidx++] = t->numvert+1;
	cl_strisidx[cl_numstrisidx++] = t->numvert+2;
	cl_strisidx[cl_numstrisidx++] = t->numvert+0;
	cl_strisidx[cl_numstrisidx++] = t->numvert+2;
	cl_strisidx[cl_numstrisidx++] = t->numvert+3;
	t->numidx += 6;
	t->numvert += 4;
	cl_numstrisvert += 4;

	if (!frame)
	{
		genframe.down = genframe.left = -1;
		genframe.up = genframe.right = 1;
		genframe.xmirror = false;
		genframe.lit = false;
		sprtype = SPR_VP_PARALLEL;
		frame = &genframe;
	}
	else
	{
		// don't even bother culling, because it's just a single
		// polygon without a surface cache
		psprite = e->model->meshinfo;
		sprtype = psprite->type;
	}

	safeswitch(sprtype)
	{
	case SPR_ORIENTED:
		// bullet marks on walls
		if (e->flags & RF_WEAPONMODELNOBOB)
			Matrix3_Multiply(e->axis, r_refdef.weaponmatrix, spraxis);
		else if (e->flags & RF_WEAPONMODEL)
			Matrix3_Multiply(e->axis, r_refdef.weaponmatrix_bob, spraxis);
		else
			memcpy(spraxis, e->axis, sizeof(spraxis));
		break;
	case SPR_ORIENTED_BACKFACE:
		// bullet marks on walls, invisible to anyone in the direction that its facing...
		if (e->flags & RF_WEAPONMODELNOBOB)
			Matrix3_Multiply(e->axis, r_refdef.weaponmatrix, spraxis);
		else  if ((e->flags & RF_WEAPONMODEL) && r_refdef.playerview->viewentity > 0)
			Matrix3_Multiply(e->axis, r_refdef.weaponmatrix_bob, spraxis);
		else
			memcpy(spraxis, e->axis, sizeof(spraxis));
		VectorNegate(spraxis[1], spraxis[1]);
		break;

	case SPR_FACING_UPRIGHT:
		//up vector is worldspace up
		//side is crossproduct of (org-vieworg),up
		spraxis[2][0] = 0;spraxis[2][1] = 0;spraxis[2][2]=1;
		spraxis[1][0] = sprorigin[1] - r_origin[1];
		spraxis[1][1] = -(sprorigin[0] - r_origin[0]);
		spraxis[1][2] = 0;
		VectorNormalize (spraxis[1]);
		break;
	case SPR_VP_PARALLEL_UPRIGHT:
		//up vector is worldspace up
		//side vector matches view
		spraxis[2][0] = 0;spraxis[2][1] = 0;spraxis[2][2]=1;
		VectorCopy (vright, spraxis[1]);
		break;

	case SPR_VP_PARALLEL_ORIENTED:
		//normal sprite, except rotating with roll angles
		{
			vec3_t ang;
			int i;
			float cr,sr;
			VectorAngles(e->axis[0], e->axis[2], ang, false);	//bah, slow.
			cr = cos(ang[2] * M_PI/180);
			sr = sin(ang[2]);
			for (i=0 ; i<3 ; i++)
			{
				spraxis[1][i] = vright[i] * cr + vup[i] * sr;
				spraxis[2][i] = vright[i] * -sr + vup[i] * cr;
			}
        }
		break;
	case SPR_VP_PARALLEL:
		//normal sprite
	safedefault:
		VectorCopy(vup, spraxis[2]);
		VectorCopy(vright, spraxis[1]);
		break;
	}
	if (e->scale)
	{
		spraxis[2][0]*=e->scale;
		spraxis[2][1]*=e->scale;
		spraxis[2][2]*=e->scale;
		spraxis[1][0]*=e->scale;
		spraxis[1][1]*=e->scale;
		spraxis[1][2]*=e->scale;
	}

	if (e->shaderRGBAf[0] != 0 || e->shaderRGBAf[1] != 0 || e->shaderRGBAf[2] != 0 || (batchflags & BEF_FORCECOLOURMOD))
	{
//		if (e->shaderRGBAf[0] > 1)
//			e->shaderRGBAf[0] = 1;
//		if (e->shaderRGBAf[1] > 1)
//			e->shaderRGBAf[1] = 1;
//		if (e->shaderRGBAf[2] > 1)
//			e->shaderRGBAf[2] = 1;
	}
	else
	{
		e->shaderRGBAf[0] = 1;
		e->shaderRGBAf[1] = 1;
		e->shaderRGBAf[2] = 1;
	}

	VectorScale(e->shaderRGBAf, lightmap, rgba[0]);
	if (frame && frame->lit && !(r_refdef.flags & RDF_NOWORLDMODEL) && cl.worldmodel && cl.worldmodel->funcs.LightPointValues)
	{
		R_CalcModelLighting(e, e->model);
		VectorMul(rgba[0], e->light_avg, rgba[0]);
		VectorMA(rgba[0], 0.5, e->light_range, rgba[0]);
	}
	rgba[0][3] = e->shaderRGBAf[3];
	Vector4Copy(rgba[0], rgba[1]);
	Vector4Copy(rgba[0], rgba[2]);
	Vector4Copy(rgba[0], rgba[3]);

	if (frame->xmirror)
	{
		Vector2Set(st[0], 1, 1);
		Vector2Set(st[1], 1, 0);
		Vector2Set(st[2], 0, 0);
		Vector2Set(st[3], 0, 1);
	}
	else
	{
		Vector2Set(st[0], 0, 1);
		Vector2Set(st[1], 0, 0);
		Vector2Set(st[2], 1, 0);
		Vector2Set(st[3], 1, 1);
	}

	VectorMA (sprorigin, frame->down, spraxis[2], point);
	VectorMA (point, frame->left, spraxis[1], xyz[0]);

	VectorMA (sprorigin, frame->up, spraxis[2], point);
	VectorMA (point, frame->left, spraxis[1], xyz[1]);

	VectorMA (sprorigin, frame->up, spraxis[2], point);
	VectorMA (point, frame->right, spraxis[1], xyz[2]);

	VectorMA (sprorigin, frame->down, spraxis[2], point);
	VectorMA (point, frame->right, spraxis[1], xyz[3]);
}

void R_DB_Poly(batch_t *batch)	//nettest: non-static so gl_backend.c can tag CSQC debug-line batches for gl_line_width
{
	static mesh_t mesh;
	static mesh_t *meshptr = &mesh;
	unsigned int i = batch->user.poly.surface;

	batch->mesh = &meshptr;

	mesh.xyz_array = cl_strisvertv + cl_stris[i].firstvert;
	mesh.st_array = cl_strisvertt + cl_stris[i].firstvert;
//	mesh.normals_array = cl_strisvertn[0];// + cl_stris[i].firstvert;
//	mesh.snormals_array = cl_strisvertn[1];// + cl_stris[i].firstvert;
//	mesh.tnormals_array = cl_strisvertn[2];// + cl_stris[i].firstvert;
	mesh.colors4f_array[0] = cl_strisvertc + cl_stris[i].firstvert;
	mesh.indexes = cl_strisidx + cl_stris[i].firstidx;
	mesh.numindexes = cl_stris[i].numidx;
	mesh.numvertexes = cl_stris[i].numvert;
	//nettest r_decal_lightmap: per-pixel lightmap st for decal batches whose shader has a
	//$lightmap stage.  Set EVERY call (the mesh is static) so a prior decal's pointer never
	//leaks into a later non-lightmap batch.
	if ((cl_stris[i].lightmap >= 0) && cl_stris[i].shader && (cl_stris[i].shader->flags & SHADER_HASLIGHTMAP))
		mesh.lmst_array[0] = cl_strisvertlm + cl_stris[i].firstvert;
	else
		mesh.lmst_array[0] = NULL;
}
/*FTESurf Patch 2471: a DRAWFLAG_VIEWMODEL poly (the held stick, cl_weapon.qc) is the eye's, as a held model is: after
  every other draw, the held models' tail of the NEAREST list included, with its depth written in the viewmodel's range but
  at the view's own FOV (RF_VIEWFOV), so no blended surface, sprite, zone or particle drawn later covers it. Its own view
  only: in a portal, mirror or water view it stays a world poly.*/
static entity_t r_viewpolyentity;
static void BE_GenPolyBatches(batch_t **batches)
{
	shader_t *shader = NULL;
	batch_t *b, *viewpolys = NULL, **tail;
	unsigned int i = cl_numstris, j;
	unsigned int sort;

	while (i-- > 0)
	{
		if (!cl_stris[i].numidx)
			continue;

		shader = cl_stris[i].shader;
		if (!shader || (unsigned int)shader->sort >= SHADER_SORT_COUNT)
			continue;

		b = BE_GetTempBatch();
		if (!b)
			break;	//Patch 2471: the view polys so far still go on the list

		b->buildmeshes = R_DB_Poly;
		b->ent = &r_worldentity;
		b->mesh = NULL;
		b->firstmesh = 0;
		b->meshes = 1;
		b->skin = NULL;
		b->texture = NULL;
		b->shader = shader;
		for (j = 0; j < MAXRLIGHTMAPS; j++)
			b->lightmap[j] = -1;
		//nettest r_decal_lightmap: a decal batch (shader carries a $lightmap stage) gets the
		//surface's lightmap atlas page so the stage samples the matching lightmap.  Gated on
		//the shader flag so the ~20 other scenetris producers (which don't set .lightmap) are
		//unaffected.
		if (shader->flags & SHADER_HASLIGHTMAP)
			b->lightmap[0] = cl_stris[i].lightmap;
		b->user.poly.surface = i;
		b->flags = cl_stris[i].flags;
		b->vbo = 0;

		sort = shader->sort;
		if ((b->flags & BEF_FORCEADDITIVE) && sort < SHADER_SORT_ADDITIVE)
			sort = SHADER_SORT_ADDITIVE;
		if ((b->flags & BEF_FORCETRANSPARENT) && SHADER_SORT_PORTAL < sort && sort < SHADER_SORT_BLEND)
			sort = SHADER_SORT_BLEND;
		if ((b->flags & BEF_FORCENODEPTH) && sort < SHADER_SORT_BANNER)
			sort = SHADER_SORT_BANNER;
		//FTESurf Patch 847: before the blended surfaces, whatever the shader or the flags above said;
		//the blend itself stays as forced (BEF_FORCEADDITIVE).
		if (b->flags & BEF_UNDERBLEND)
			sort = SHADER_SORT_UNDERWATER;

		if ((b->flags & BEF_VIEWMODEL) && !r_refdef.recurse)
		{
			if (!viewpolys)
			{
				r_viewpolyentity = r_worldentity;
				r_viewpolyentity.flags |= RF_DEPTHHACK|RF_VIEWFOV|RF_NOSHADOW;
			}
			b->ent = &r_viewpolyentity;
			b->flags |= BEF_FORCEDEPTHWRITE;	//r_latewarp, r_taa and r_speedblur read it as viewmodel
			b->next = viewpolys;	//the loop runs backwards: this keeps the order they were drawn in
			viewpolys = b;
			continue;
		}
		b->next = batches[sort];
		batches[sort] = b;
	}
	if (viewpolys)
	{
		for (tail = &batches[SHADER_SORT_NEAREST]; *tail; tail = &(*tail)->next)
			;
		*tail = viewpolys;
	}
}
void PR_Route_Visualise(void);
/*
FTESurf Patch 831: model batches reach the backend in entity order, and a VBSP map's static props
are not sorted (surf_demise changes model 1,794 times across 2,350 props), so nearly every draw
switched program, textures and buffers. Sorted by shader, model and surface, neighbours share them.
Depth-tested draws that do not blend cannot change the picture by their order, bar exactly
coplanar faces, which still resolve the same way every frame. A batch whose first pass blends
(surf_demise's reflective_white_plaster sits in the opaque sort) or is forced transparent goes
after them, in the order it came: a later pass blends onto its own first, so only the first
meets other entities.
*/
typedef struct
{
	unsigned long long key;	//FTESurf Patch 2185: the order, precomputed: the batches are not touched while sorting
	batch_t *b;
} batchsort_t;
//Patch 831's order: blended (late) last as they came; then non-alias as they came; then alias batches by kind, shader, model,
//surface and the rest.  A pointer's 64 bits hashed to a field: the fields only have to group equal values (a collision
//merely splits a group), and comparing the key alone kept the qsort off the batches (13% of NaissanceE's shaft CPU before)
static unsigned long long R_BatchSortHash(unsigned long long x, int bits)
{
	x *= 0x9e3779b97f4a7c15ull;
	return (x ^ (x >> 29)) >> (64 - bits);
}
static unsigned long long R_BatchSortKey(const batch_t *b, qboolean late)
{
	const shader_t *sh = b->shader->remapto ? b->shader->remapto : b->shader;
	const texnums_t *t = b->skin ? b->skin : sh->defaulttextures;
	unsigned long long rest, how;
	if (late)
		return 1ull << 63;
	if (b->buildmeshes != R_GAlias_DrawBatch)
		return 0;
	rest = (unsigned long long)b->user.alias.surfrefs[0];
	rest = rest * 0x100000001b3ull ^ (uintptr_t)b->skin;
	rest = rest * 0x100000001b3ull ^ (uintptr_t)b->envmap;
	rest = rest * 0x100000001b3ull ^ (uintptr_t)b->fog;
	rest = rest * 0x100000001b3ull ^ b->flags;
	//FTESurf Patch 2951: first the materials that draw the same way (program, state, kinds of texture) together: one
	//pipeline on Vulkan, one program on OpenGL
	how = (uintptr_t)(sh->prog ? sh->prog : sh->numpasses ? sh->passes[0].prog : NULL);
	how = how * 0x100000001b3ull ^ (sh->numpasses ? sh->passes[0].shaderbits : 0);
	how = how * 0x100000001b3ull ^ (sh->flags & (SHADER_CULL_FRONT|SHADER_CULL_BACK|SHADER_POLYGONOFFSET)) ^ (sh->materialnofog ? 1 : 0);
	if (t)
		how = how * 0x100000001b3ull ^ ((t->bump ? 1 : 0) | (t->fullbright ? 2 : 0) | ((t->upperoverlay || t->loweroverlay) ? 4 : 0) |
			((t->reflectcube || t->reflectmask) ? 8 : 0));
	return (1ull << 62) | (R_BatchSortHash(how, 12) << 50) | (R_BatchSortHash((uintptr_t)b->shader, 18) << 32) |
		(R_BatchSortHash((uintptr_t)b->ent->model, 16) << 16) | R_BatchSortHash(rest, 16);
}
//FTESurf Patch 2189: a stable radix sort on the key, a byte a pass (passes where every key has the same byte skipped):
//equal keys keep the order they came in, exactly what Patch 2185's qsort did with its sequence tie-break.  glibc's qsort
//moved each record with a memcpy call (with its compares, 7% of NaissanceE's shaft CPU)
static batchsort_t *R_BatchRadixSort(batchsort_t *a, batchsort_t *tmp, size_t n)
{
	static size_t count[8][256];
	batchsort_t *src = a, *dst = tmp, *swap;
	size_t i, sum, c;
	int d;
	memset(count, 0, sizeof(count));
	for (i = 0; i < n; i++)
		for (d = 0; d < 8; d++)
			count[d][(a[i].key >> (d*8)) & 255]++;
	for (d = 0; d < 8; d++)
	{
		if (count[d][(a[0].key >> (d*8)) & 255] == n)
			continue;
		for (sum = 0, i = 0; i < 256; i++)
		{
			c = count[d][i];
			count[d][i] = sum;
			sum += c;
		}
		for (i = 0; i < n; i++)
			dst[count[d][(src[i].key >> (d*8)) & 255]++] = src[i];
		swap = src, src = dst, dst = swap;
	}
	return src;
}
static int r_batchsort_report = -1;	//host_framecount whose sorts print (r_batchsort 2)
static void R_SortModelBatches(batch_t **list, const char *what)
{
	static batchsort_t *buf, *tmp;
	static size_t bufsize;
	batchsort_t *sorted;
	batch_t *b;
	size_t n = 0, late = 0, i, runs;
	const shader_t *sh;
	unsigned int bits;
	for (b = *list; b; b = b->next)
		n++;
	if (n < 3)
		return;
	if (n > bufsize)
	{
		bufsize = n * 2;
		buf = BZ_Realloc(buf, sizeof(*buf) * bufsize);
		tmp = BZ_Realloc(tmp, sizeof(*tmp) * bufsize);
	}
	for (i = 0, b = *list; b; b = b->next, i++)
	{
		qboolean islate;
		buf[i].b = b;
		sh = b->shader->remapto ? b->shader->remapto : b->shader;
		bits = sh->numpasses ? sh->passes[0].shaderbits : 0;
		islate = (b->flags & (BEF_FORCETRANSPARENT|BEF_FORCEADDITIVE|BEF_FORCENODEPTH)) ||
			(bits & (SBITS_BLEND_BITS|SBITS_MISC_NODEPTHTEST)) || !(bits & SBITS_MISC_DEPTHWRITE) ||
			(bits & SBITS_DEPTHFUNC_BITS) == SBITS_DEPTHFUNC_EQUAL;
		buf[i].key = R_BatchSortKey(b, islate);
		late += islate;
	}
	if (r_batchsort_report == host_framecount)
	{
		for (runs = 1, i = 1; i < n; i++)
			runs += buf[i].b->shader != buf[i-1].b->shader;
		Con_Printf("r_batchsort: %s %u batches (%u blend, kept last), %u shader runs before", what, (unsigned)n, (unsigned)late, (unsigned)runs);
	}
	sorted = R_BatchRadixSort(buf, tmp, n);
	for (i = 0; i < n; i++)
		sorted[i].b->next = (i+1 < n) ? sorted[i+1].b : NULL;
	*list = sorted[0].b;
	if (r_batchsort_report == host_framecount)
	{
		size_t same;
		for (runs = 1, same = 1, i = 1; i < n; i++)
		{
			const batch_t *x = sorted[i].b, *y = sorted[i-1].b;
			runs += x->shader != y->shader;
			same += !(x->shader == y->shader && x->buildmeshes == R_GAlias_DrawBatch && y->buildmeshes == R_GAlias_DrawBatch &&
				x->ent->model == y->ent->model && x->user.alias.surfrefs[0] == y->user.alias.surfrefs[0] &&
				x->skin == y->skin && x->envmap == y->envmap && x->fog == y->fog && x->flags == y->flags);
		}
		Con_Printf(", %u after; %u runs of one shader+model+surface\n", (unsigned)runs, (unsigned)same);
	}
}

//FTESurf Patch 1823: a record that overflowed (num_leafs -1, more than MAX_ENT_LEAFS clusters or 128 leaves) was tested
//by its headnode: drawn when ANY leaf under the smallest node holding the box was visible -- for a big ramp, half the map
//(surf_thesteve: func_brush *130 through the sky from 10,000 units). Source's client leaf system draws a renderable from
//the visible leaves it touches only, so split the record's box (renderer.c R_FindEntLeafs) until each half fits.
/*
FTESurf Patch 1891: the parts a box splits into, remembered by the box's exact bits and the world. The world does
not change, so a box always splits into the same parts with the same leaf records; only the view's PVS differs
between tests, and the answer is still "any part's record in the PVS" (the order the parts are asked in cannot
change an or). Every view of every frame re-split each overflowed entity box: up to 511 tree walks for one that
is out of sight (bhop_canals, standing still: VBSP_BoxLeafnums_r + FindTouchedLeafs ~5% of the main thread).
*/
extern cvar_t r_entpvs_splitcache;
typedef struct
{
	model_t *wm;
	vec3_t mins, maxs;
	pvscache_t *parts;
	unsigned int nparts, maxparts;
	unsigned int used;		//r_entpvssplit_seq when last asked, to pick which of a pair to replace
	int frame;				//Patch 2729: the frame that first asked; the parts are made when a later frame asks again
	qboolean split;			//Patch 2729: parts holds the answer
} entpvssplit_t;
#define R_ENTPVSSPLIT_SLOTS 128		//a power of two; probed in pairs
static entpvssplit_t r_entpvssplit[R_ENTPVSSPLIT_SLOTS];
static unsigned int r_entpvssplit_seq;
void R_EntPVSSplitFlush(void)
{	//Surf_NewMap: another world's boxes
	int i;
	for (i = 0; i < R_ENTPVSSPLIT_SLOTS; i++)
		r_entpvssplit[i].wm = NULL;
}
static void R_EntPVSSplitParts(entpvssplit_t *e, const vec3_t mins, const vec3_t maxs, int depth)
{	//R_EntPVSSplit's recursion, keeping the parts it would test instead of testing them
	pvscache_t pc;
	vec3_t lo, hi;
	int a = 0, i;
	e->wm->funcs.FindTouchedLeafs(e->wm, &pc, mins, maxs);
	if (pc.num_leafs >= 0 || depth >= 8)
	{
		if (e->nparts == e->maxparts)
		{
			e->maxparts = e->maxparts ? e->maxparts * 2 : 8;
			e->parts = BZ_Realloc(e->parts, sizeof(*e->parts) * e->maxparts);
		}
		e->parts[e->nparts++] = pc;
		return;
	}
	for (i = 1; i < 3; i++)
		if (maxs[i] - mins[i] > maxs[a] - mins[a])
			a = i;
	VectorCopy(maxs, hi);
	VectorCopy(mins, lo);
	hi[a] = lo[a] = (mins[a] + maxs[a]) * 0.5f;
	R_EntPVSSplitParts(e, mins, hi, depth + 1);
	R_EntPVSSplitParts(e, lo, maxs, depth + 1);
}
static entpvssplit_t *R_EntPVSSplitFind(model_t *wm, const vec3_t mins, const vec3_t maxs)
{
	unsigned int h = 2166136261u, k, b[6];
	entpvssplit_t *e, *x;
	memcpy(b, mins, sizeof(vec3_t));
	memcpy(b+3, maxs, sizeof(vec3_t));
	for (k = 0; k < 6; k++)
		h = (h ^ b[k]) * 16777619u;
	h ^= (unsigned int)(size_t)wm;
	h = (h ^ (h >> 15)) & (R_ENTPVSSPLIT_SLOTS - 2);
	r_entpvssplit_seq++;
	for (k = 0; k < 2; k++)
	{
		e = &r_entpvssplit[h + k];
		if (e->wm == wm && !memcmp(e->mins, mins, sizeof(vec3_t)) && !memcmp(e->maxs, maxs, sizeof(vec3_t)))
		{
			e->used = r_entpvssplit_seq;
			return e;
		}
	}
	e = &r_entpvssplit[h];
	x = &r_entpvssplit[h + 1];
	if (e->wm && (!x->wm || x->used < e->used))
		e = x;	//the empty one, else the one asked for least recently
	e->wm = wm;
	VectorCopy(mins, e->mins);
	VectorCopy(maxs, e->maxs);
	e->nparts = 0;
	e->used = r_entpvssplit_seq;
	e->frame = cls.framecount;
	e->split = false;
	return e;
}
/*
FTESurf Patch 2729: whether the box touches a leaf whose cluster is in pvs, by one walk down the tree. That is what the
parts above answer (each part's record lists the clusters of the leaves it touches, and the parts cover the box), without
making them: a brush that moves or turns has a new box every frame, never found its parts in the table, and split anew for
every view (surf_demise: a fifth of the main thread). The walk is exact where a part past depth 8 fell back to its headnode.
*/
static qboolean R_BoxInPVS(const model_t *wm, int num, const float *mins, const float *maxs, const qbyte *pvs)
{
	const mnode_t *node;
	int s;
	for (;;)
	{
		if (num < 0)
		{
			s = wm->leafs[-1 - num].cluster;
			return s >= 0 && s < wm->numclusters && (pvs[s>>3] & (1<<(s&7)));
		}
		node = wm->nodes + num;
		s = BOX_ON_PLANE_SIDE(mins, maxs, node->plane);
		if (s == 1)
			num = node->childnum[0];
		else if (s == 2)
			num = node->childnum[1];
		else
		{
			if (R_BoxInPVS(wm, node->childnum[0], mins, maxs, pvs))
				return true;
			num = node->childnum[1];
		}
	}
}

qboolean R_EntPVSSplit(model_t *wm, const vec3_t mins, const vec3_t maxs, const qbyte *pvs, int depth)
{
	pvscache_t pc;
	vec3_t lo, hi;
	int a = 0, i;
	extern int r_entpvs_splitq;
	if (!depth && r_entpvs_splitcache.ival)
	{	//Patch 1891
		entpvssplit_t *e = R_EntPVSSplitFind(wm, mins, maxs);
		unsigned int p;
		if (!e->split)
		{	//Patch 2729: parts only for a box that stays
			if (e->frame == cls.framecount && (wm->engineflags & MDLF_SOURCEBSP) && wm->nodes && wm->leafs)
			{
				r_entpvs_splitq++;
				return R_BoxInPVS(wm, wm->hulls[0].firstclipnode, mins, maxs, pvs);
			}
			R_EntPVSSplitParts(e, mins, maxs, 0);
			e->split = true;
		}
		for (p = 0; p < e->nparts; p++)
		{
			r_entpvs_splitq++;
			if (wm->funcs.EdictInFatPVS(wm, &e->parts[p], pvs, NULL))
				return true;
		}
		return false;
	}
	r_entpvs_splitq++;
	wm->funcs.FindTouchedLeafs(wm, &pc, mins, maxs);
	if (pc.num_leafs >= 0 || depth >= 8)	//511 queries at most (an unseen entity walks them all); past depth 8 a part keeps the headnode answer
		return wm->funcs.EdictInFatPVS(wm, &pc, pvs, NULL);	//areas: an overflowed record never had them (mod_vbsp.c P257)
	for (i = 1; i < 3; i++)
		if (maxs[i] - mins[i] > maxs[a] - mins[a])
			a = i;
	VectorCopy(maxs, hi);
	VectorCopy(mins, lo);
	hi[a] = lo[a] = (mins[a] + maxs[a]) * 0.5f;
	return R_EntPVSSplit(wm, mins, hi, pvs, depth + 1) || R_EntPVSSplit(wm, lo, maxs, pvs, depth + 1);
}

void BE_GenModelBatches(batch_t **batches, const dlight_t *dl, unsigned int bemode, const qbyte *worldpvs, const int *worldareas)
{
	int		i, skipfrom, skipto;
	entity_t *ent;
	model_t *emodel;
	unsigned int orig_numstris = cl_numstris;
	unsigned int orig_numvisedicts = cl_numvisedicts;
	qboolean countcensus = (bemode == BEM_STANDARD && developer.ival && !r_secondaryview &&
		!r_refdef.recurse && r_refdef.playerview &&
		(!*r_refdef.rt_destcolour[0].texname || !strcmp(r_refdef.rt_destcolour[0].texname, "megascreeny")));
//	unsigned int orig_numstrisidx = cl_numstrisidx;
//	unsigned int orig_numstrisvert = cl_numstrisvert;
	extern cvar_t r_ignoreentpvs; //legacy value is 1...
	extern qboolean R_EntPVSSource(void);
	extern int r_entpvs_culled, r_entpvs_norecord, r_entpvs_split, r_entpvs_splitq;
	extern cvar_t r_entpvs_exact;
	qboolean recordsonly = false;
#ifdef HALFLIFEMODELS
	extern qboolean R_HalfLife_CullStaticModel(const entity_t *rent);
	extern void R_HalfLife_GenerateMainBatches(entity_t *rent, batch_t **batches);
	extern cvar_t r_outline;
	qboolean goldsrcmain = bemode == BEM_STANDARD && !r_refdef.recurse && !r_secondaryview &&
		!(r_refdef.flags & RDF_NOWORLDMODEL) && r_refdef.stereomethod == STEREO_OFF &&
		(qrenderer == QR_OPENGL || qrenderer == QR_VULKAN) && cl.worldmodel &&
		cl.worldmodel->type == mod_brush && (cl.worldmodel->engineflags & MDLF_GOLDSRCBSP);
	qboolean cullstudio = goldsrcmain && !(r_novis.ival & 4);
	qboolean cachestudio = goldsrcmain && !r_lightprepass && !R_WireframeAny() && !r_outline.ival &&
		!r_refdef.globalfog.density && r_lightmap_scale.value && r_refdef.hdr_value;
#ifdef RTLIGHTS
	cachestudio = cachestudio && (!r_shadow_realtime_world.ival || r_shadow_realtime_world_lightmaps.value);
#endif
#endif

	if (r_ignoreentpvs.ival)
	{	//FTESurf Patch 1698: a Source map still culls each entity that has a leaf record (renderer.c r_entpvs_source),
		//by the view's unclipped PVS (surfvis is frustum-clipped, and all zero on an unvised map). An eye in solid
		//(area 0: the noclip margin, the void) is connected to no area, so it keeps the PVS test only.
		worldpvs = NULL;
		if (bemode == BEM_STANDARD && r_refdef.sceneentvis && !(r_refdef.flags & RDF_NOWORLDMODEL) && R_EntPVSSource())
		{
			recordsonly = true;
			worldpvs = r_refdef.sceneentvis;
			if (!worldareas || worldareas[0] < 1 || worldareas[1] <= 0)
				worldareas = NULL;
		}
		else
			worldareas = NULL;
	}

	/*clear the batch list*/
	for (i = 0; i < SHADER_SORT_COUNT; i++)
		batches[i] = NULL;

	if (cl.worldmodel && !(r_refdef.flags & RDF_NOWORLDMODEL))
	{
		if (cl.worldmodel->terrain)
#if defined(TERRAIN)
			Terr_DrawTerrainModel(batches, &r_worldentity);
#endif
		if (cl.worldmodel->type == mod_alias)
		{
			r_worldentity.framestate.g[FS_REG].lerpweight[0] = 1;
			r_worldentity.scale = 1;

			VectorSet(r_worldentity.light_avg,   1.0, 1.0, 1.0);
			VectorSet(r_worldentity.light_range, 0.5, 0.5, 0.5);
			VectorSet(r_worldentity.light_dir,   0.0, 0.196, 0.98);
			r_worldentity.light_known = 1;

			R_GAlias_GenerateBatches(&r_worldentity, batches);
		}
	}

	R_Clutter_Emit(batches);

	if (!r_drawentities.ival)
		return;

	if (bemode == BEM_STANDARD)
	{
#ifndef CLIENTONLY
		SV_AddDebugPolygons();
#endif
#ifdef ENGINE_ROUTING
		PR_Route_Visualise();
#endif

		//the alias cache is a backend thing that provides support for multiple entities using the same skeleton.
		//thus it needs to be cleared so that it won't reuse the cache over multiple frames.
		Alias_FlushCache();
	}

	/*
	  Developer census: PRIMARY screen STANDARD candidates, not drawn models.
	  Nested/offscreen views must not overwrite the observation after BE_DrawWorld.
	  Skip ranges, PVS/frustum and model-specific culls still run below. Historical
	  zero counts on one map did not prove the absence of effects on other maps.
	*/
	if (countcensus)
	{
		r_voidvis_edicts = cl_numvisedicts - r_refdef.firstvisedict;
		r_voidvis_brush = 0;
		r_voidvis_dropped = 0;
		r_entpvs_culled = r_entpvs_norecord = r_entpvs_split = r_entpvs_splitq = 0;
		for (i=r_refdef.firstvisedict ; i<cl_numvisedicts ; i++)
		{
			ent = &cl_visedicts[i];
			if (ent->rtype != RT_MODEL || !ent->model)
				continue;
			if (ent->model->type == mod_brush)
				r_voidvis_brush++;
		}
	}

	//FTESurf Patch 850: a nested view passes over its outer views' own props and statics
	//(R_RenderScene_Internal). Not the shadow-caster passes (fake shadows filter in DEPTHONLY):
	//a prop this view's walk culled can still shadow what it sees. Not when the list is full, as
	//then this view's walk could not add its own copies.
	skipfrom = skipto = 0;
	if (bemode != BEM_DEPTHONLY && bemode != BEM_STENCIL && r_refdef.visskipto > r_refdef.visskipfrom && cl_numvisedicts < cl_maxvisedicts)
	{
		skipfrom = r_refdef.visskipfrom;
		skipto = r_refdef.visskipto;
		if (bemode == BEM_STANDARD)
			r_vs_entskipped += skipto - skipfrom;
	}
	r_galias_depthpass = (bemode == BEM_DEPTHONLY || bemode == BEM_STENCIL);	//FTESurf Patch 1911
	// draw sprites seperately, because of alpha blending
	for (i=r_refdef.firstvisedict ; i<cl_numvisedicts ; i++)
	{
		if (i >= skipfrom && i < skipto)
		{
			i = skipto - 1;
			continue;
		}
		ent = &cl_visedicts[i];
		if (r_refdef.flags & RDF_WORLDONLY)
		{
			if (ent->rtype != RT_MODEL || !ent->model || ent->model->type != mod_brush)
			{
				if (countcensus)
					r_voidvis_dropped++;
				continue;
			}
		}

		if ((r_refdef.externalview || chase_active.ival) && (ent->flags & RF_FIRSTPERSON))
			continue;
		if (!r_refdef.externalview && (ent->flags & RF_EXTERNALMODEL) && !chase_active.ival)
			continue;
		if ((ent->flags & RF_SHADOWONLY) && bemode != BEM_DEPTHONLY && bemode != BEM_STENCIL)
			continue;	//FTESurf Patch 1766: a shadow caster only, in no view, mirror or portal

#ifdef RTLIGHTS
		if (bemode == BEM_STENCIL || bemode == BEM_DEPTHONLY)
		{
			if (ent->flags & (RF_NOSHADOW | RF_ADDITIVE | RF_NODEPTHTEST | RF_TRANSLUCENT))	//noshadow often isn't enough for legacy content.
				continue;
			if (ent->flags & RF_EXTERNALMODEL && !r_shadow_playershadows.ival)	//noshadow often isn't enough for legacy content.
				continue;
			if (ent->keynum == dl->key && ent->keynum)	//shadows are not cast from the entity that owns the light. it is expected to be inside.
				continue;
			if (ent->model && ent->model->engineflags & MDLF_FLAME)
				continue;
			//nettest P110: the multi-direction fake-shadow atlas renders one cell per cast direction,
			//and each caster belongs to exactly ONE of them -- otherwise every prop would be drawn into
			//every cell and pick up all N directions at once.  Placed before the EdictInFatPVS call
			//below so rejected entities don't pay for the PVS walk.  Returns 1 for every other
			//BEM_DEPTHONLY pass (the real rtlight shadow maps), which must stay unfiltered.
			if (bemode == BEM_DEPTHONLY && !Sh_FakeShadowFilter(i))
				continue;
		}
#endif

		if (worldpvs && !(recordsonly && (!ent->pvscache.num_leafs || (ent->flags & (RF_WEAPONMODEL|RF_DEPTHHACK)))) &&
			!cl.worldmodel->funcs.EdictInFatPVS(cl.worldmodel, &ent->pvscache, worldpvs, worldareas))
		{
			if (countcensus && recordsonly)
				r_entpvs_culled++;
			continue;
		}
		if (recordsonly && ent->pvscache.num_leafs == -1 && ent->model && r_entpvs_exact.ival && !(ent->flags & (RF_WEAPONMODEL|RF_DEPTHHACK)))
		{	//FTESurf Patch 1823: passed by its headnode only; the leaves it touches decide
			vec3_t mins, maxs;
			if (R_EntLeafsBox(&ent->pvscache, mins, maxs) && !R_EntPVSSplit(cl.worldmodel, mins, maxs, worldpvs, 0))
			{
				if (countcensus)
					r_entpvs_culled++, r_entpvs_split++;
				continue;
			}
		}
		if (countcensus && recordsonly && (!ent->pvscache.num_leafs || (ent->flags & (RF_WEAPONMODEL|RF_DEPTHHACK))))
			r_entpvs_norecord++;

		switch(ent->rtype)
		{
		case RT_MODEL:
		default:
			emodel = ent->model;
			if (!emodel)
				continue;
			if (emodel->loadstate == MLS_NOTLOADED)
			{
				if (!Mod_LoadModel(emodel, MLV_WARN))
					continue;
			}
			if (emodel->loadstate != MLS_LOADED)
				continue;

			if (cl.lerpents && (cls.allow_anyparticles))	//allowed or static
			{
				if (gl_part_flame.value)
				{
					if (emodel->engineflags & MDLF_EMITREPLACE)
						continue;
				}
			}

			if (emodel->engineflags & MDLF_NOTREPLACEMENTS)
			{
				if (emodel->fromgame != fg_quake || emodel->type != mod_alias)
					if (!ruleset_allow_sensitive_texture_replacements.value)
						continue;
			}

			/*
			  FTESurf build 17's r_voidvis 1 dropped every non-brush model here.
			  Build 19 removed it: measured from outside the map and aimed at it,
			  there are no entities in the void for this to reject -- the census
			  above reads zero at every mode -- so it was a test that never fired.
			  See r_voidvis in renderer.c.
			*/

			safeswitch(emodel->type)
			{
			case mod_brush:
				if (r_drawentities.ival == 2)	//FTESurf Patch 2297: no longer gated on cls.allow_cheats
					continue;
				if (emodel->lightmaps.maxstyle >= cl_max_lightstyles)
					R_BumpLightstyles(emodel->lightmaps.maxstyle);
				Surf_GenBrushBatches(batches, ent);
				break;
			case mod_alias:
				if (r_drawentities.ival == 3)
					continue;
#if defined(VKQUAKE) && defined(RTLIGHTS)
				if (bemode == BEM_LIGHT && qrenderer == QR_VULKAN && VKBE_SourceAliasBatches(i, ent, batches))
					break;
#endif
				R_GAlias_GenerateBatches(ent, batches);
				break;
			case mod_sprite:
				R_Sprite_GenerateTrisoup(ent, bemode);
				break;
			case mod_halflife:
#ifdef HALFLIFEMODELS
				if (cullstudio && !r_showhitboxes.ival && R_HalfLife_CullStaticModel(ent))
					break;
				if (cachestudio)
					R_HalfLife_GenerateMainBatches(ent, batches);
				else
					R_HalfLife_GenerateBatches(ent, batches);
				//nettest: r_showhitboxes - overlay this model's own per-bone
				//hitboxes.  HLMDL_DrawHitBoxes already existed and already did
				//exactly the right thing (it builds the bone matrices from
				//rent->framestate, the same data HLMDL_Trace poses from), but the
				//only caller was the model viewer in m_options.c.  Wiring it into
				//the scene means the overlay cannot disagree with the boxes bullets
				//are tested against, which is the whole point of asking for it.
				if (r_showhitboxes.ival)
					HLMDL_DrawHitBoxes(ent);
#endif
				break;
			case mod_dummy:
			case mod_heightmap:
#if defined(TERRAIN)
				if (emodel->terrain && !(r_refdef.flags & RDF_NOWORLDMODEL))
					Terr_DrawTerrainModel(batches, ent);
#endif
				break;
			safedefault:
				break;
			}
			break;
		case RT_SPRITE:
			R_Sprite_GenerateTrisoup(ent, bemode);
			break;

		case RT_BEAM:
		case RT_RAIL_RINGS:
		case RT_LIGHTNING:
		case RT_RAIL_CORE:
#if defined(Q2CLIENT) || defined(Q3CLIENT)
			R_Beam_GenerateTrisoup(ent, bemode);
#endif
			break;

		case RT_POLY:
			/*not implemented*/
			break;
		case RT_PORTALSURFACE:
			/*nothing*/
			break;
		}
	}

	r_galias_depthpass = false;	//FTESurf Patch 1911
	if (cl_numstris && !(r_refdef.flags & (RDF_DISABLEPARTICLES|RDF_WORLDONLY)))
		BE_GenPolyBatches(batches);
	if (bemode == BEM_STANDARD && !(r_refdef.flags & (RDF_DISABLEPARTICLES|RDF_WORLDONLY|RDF_NOWORLDMODEL)))
		CL_WorldMesh_Emit(batches);	//FTESurf Patch 2717: first in its list, so under them

	if (r_batchsort.ival == 2)
	{	//one frame's report, every pass of it
		r_batchsort_report = host_framecount;
		Cvar_ForceSet(&r_batchsort, "1");
	}
	if (r_batchsort.ival)
	{
		R_SortModelBatches(&batches[SHADER_SORT_OPAQUE], "opaque");
		R_SortModelBatches(&batches[SHADER_SORT_SEETHROUGH], "seethrough");
	}

	while(orig_numstris < cl_numstris)
		cl_stris[orig_numstris++].shader = NULL;
	cl_numstris = orig_numstris;
/*	cl_numstrisidx = orig_numstrisidx;
	cl_numstrisvert = orig_numstrisvert;
	if (cl_numstris)
	{	//fix this up, in case they got merged.
		cl_stris[cl_numstris-1].numvert = cl_numstrisvert - cl_stris[cl_numstris-1].firstvert;
		cl_stris[cl_numstris-1].numidx = cl_numstrisidx - cl_stris[cl_numstris-1].firstidx;
	}
*/	cl_numvisedicts = orig_numvisedicts;
}

#endif	// defined(GLQUAKE)
