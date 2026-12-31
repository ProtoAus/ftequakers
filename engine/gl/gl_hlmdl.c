#include "quakedef.h"

#ifdef HALFLIFEMODELS

#include "shader.h"
#include "com_mesh.h"
#ifdef GLQUAKE
#include "glquake.h"
#ifndef GL_CONTEXT_PROFILE_MASK
#define GL_CONTEXT_PROFILE_MASK 0x9126
#define GL_CONTEXT_CORE_PROFILE_BIT 0x00000001
#endif
#endif
/*
 +++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++
	Half-Life Model Renderer (Experimental) Copyright (C) 2001 James 'Ender' Brown [ender@quakesrc.org] This program is
	free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as
	published by the Free Software Foundation; either version 2 of the License, or (at your option) any later version.
	This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied
	warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
	details. You should have received a copy of the GNU General Public License along with this program; if not, write
	to the Free Software Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA. fromquake.h -

	render.c - apart from calculations (mostly range checking or value conversion code is a mix of standard Quake 1
	meshing, and vertex deforms. The rendering loop uses standard Quake 1 drawing, after SetupBones deforms the vertex.
 +++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++
 Note: this code has since been greatly modified to fix skin, submodels, hitboxes, attachments, etc.



  Also, please note that it won't do all hl models....
  Nor will it work 100%
 */

qboolean HLMDL_Trace		(struct model_s *model, int hulloverride, const framestate_t *framestate, const vec3_t axis[3], const vec3_t p1, const vec3_t p2, const vec3_t mins, const vec3_t maxs, qboolean capsule, unsigned int against, struct trace_s *trace);
unsigned int HLMDL_Contents	(struct model_s *model, int hulloverride, const framestate_t *framestate, const vec3_t axis[3], const vec3_t p, const vec3_t mins, const vec3_t maxs);

//nettest: defined further down with the other r_hlmdl_* cvars, but read by the
//skin-atlas builder above them.
extern cvar_t r_hlmdl_atlasmips;

void QuaternionGLMatrix(float x, float y, float z, float w, vec4_t *GLM)
{
	GLM[0][0] = 1 - 2 * y * y - 2 * z * z;
	GLM[1][0] = 2 * x * y + 2 * w * z;
	GLM[2][0] = 2 * x * z - 2 * w * y;
	GLM[0][1] = 2 * x * y - 2 * w * z;
	GLM[1][1] = 1 - 2 * x * x - 2 * z * z;
	GLM[2][1] = 2 * y * z + 2 * w * x;
	GLM[0][2] = 2 * x * z + 2 * w * y;
	GLM[1][2] = 2 * y * z - 2 * w * x;
	GLM[2][2] = 1 - 2 * x * x - 2 * y * y;
}

/*
 =======================================================================================================================
	QuaternionGLAngle - Convert a GL angle to a quaternion matrix
 =======================================================================================================================
 */
void QuaternionGLAngle(const vec3_t angles, vec4_t quaternion)
{
	/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/
	float	yaw = angles[2] * 0.5;
	float	pitch = angles[1] * 0.5;
	float	roll = angles[0] * 0.5;
	float	siny = sin(yaw);
	float	cosy = cos(yaw);
	float	sinp = sin(pitch);
	float	cosp = cos(pitch);
	float	sinr = sin(roll);
	float	cosr = cos(roll);
	/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/

	quaternion[0] = sinr * cosp * cosy - cosr * sinp * siny;
	quaternion[1] = cosr * sinp * cosy + sinr * cosp * siny;
	quaternion[2] = cosr * cosp * siny - sinr * sinp * cosy;
	quaternion[3] = cosr * cosp * cosy + sinr * sinp * siny;
}

matrix3x4 transform_matrix[MAX_BONES];	/* Vertex transformation matrix */

#ifndef SERVERONLY
typedef struct hlstaticbatch_s
{
	struct hlstaticbatch_s *next;
	unsigned int numsurfaces;
	unsigned short surfrefs[countof(((batch_t *)0)->user.alias.surfrefs)];
	unsigned int width, height;
	mesh_t mesh, *meshptr;
	vbo_t vbo;
	matrix3x4 pose;
} hlstaticbatch_t;

typedef struct
{
	hlmodel_t model; // first member, also the model's public extradata
	hlstaticbatch_t *staticbatches;
	qboolean boundschecked, hasstaticbounds;
	vec3_t staticmins, staticmaxs;
} hlrendermodel_t;

void GL_Draw_HL_AliasFrame(short *order, vec3_t *transformed, float tex_w, float tex_h);

struct hlvremaps
{
	unsigned short vertidx;
	unsigned short normalidx;
	unsigned short scoord;
	unsigned short tcoord;
};
static index_t HLMDL_DeDupe(unsigned short *order, struct hlvremaps *rem, size_t *count, size_t first, size_t max)
{
	size_t i;
	for (i = *count; i-- > first;)
	{
		if (rem[i].vertidx == order[0] && rem[i].normalidx == order[1] && rem[i].scoord == order[2] && rem[i].tcoord == order[3])
			return i;
	}
	i = *count;
	if (i < max)
	{
		rem[i].vertidx = order[0];
		rem[i].normalidx = order[1];
		rem[i].scoord = order[2];
		rem[i].tcoord = order[3];
	}
	*count += 1;
	return i;
}

//parse the vertex info, pull out what we can
static void HLMDL_PrepareVerticies (model_t *mod, hlmodel_t *model)
{
	struct hlvremaps *uvert;
	size_t uvertcount=0, uvertstart;
	unsigned short count;
	int i;
	size_t idx = 0, m, maxidx=65536*3;
	size_t maxverts = 65536;

	index_t *index;
	mesh_t *mesh, *submesh;

	int body;

	uvert = malloc(sizeof(*uvert)*maxverts);
	index = malloc(sizeof(byte_vec4_t)*maxidx);

	model->numgeomsets = model->header->numbodyparts;
	model->geomset = ZG_Malloc(&mod->memgroup, sizeof(*model->geomset) * model->numgeomsets);
	for (body = 0; body < model->numgeomsets; body++)
	{
		hlmdl_bodypart_t	*bodypart = (hlmdl_bodypart_t *) ((qbyte *) model->header + model->header->bodypartindex) + body;
		int					bodyindex;
		model->geomset[body].numalternatives = bodypart->nummodels;
		model->geomset[body].alternatives = ZG_Malloc(&mod->memgroup, sizeof(*model->geomset[body].alternatives) * bodypart->nummodels);
		for (bodyindex = 0; bodyindex < bodypart->nummodels; bodyindex++)
		{
			hlmdl_submodel_t		*amodel = (hlmdl_submodel_t *) ((qbyte *) model->header + bodypart->modelindex) + bodyindex;
			struct hlalternative_s *submodel;

			model->geomset[body].alternatives[bodyindex].numsubmeshes = amodel->nummesh;
			model->geomset[body].alternatives[bodyindex].submesh = ZG_Malloc(&mod->memgroup, sizeof(*model->geomset[body].alternatives[bodyindex].submesh) * amodel->nummesh);

			submodel = &model->geomset[body].alternatives[bodyindex];

			for(m = 0; m < amodel->nummesh; m++)
			{
				hlmdl_mesh_t	*inmesh = (hlmdl_mesh_t *) ((qbyte *) model->header + amodel->meshindex) + m;
				unsigned short *order = (unsigned short *) ((qbyte *) model->header + inmesh->index);

				uvertstart = uvertcount;
				submodel->submesh[m].vbofirstvert = uvertstart;
				submodel->submesh[m].vbofirstelement = idx;
				submodel->submesh[m].numvertexes = 0;
				submodel->submesh[m].numindexes = 0;

				for(;;)
				{
					count = *order++;	/* get the vertex count and primitive type */
					if(!count) break;	/* done */

					if(count & 0x8000)
					{	//fan
						int first = HLMDL_DeDupe(order+0*4, uvert, &uvertcount, uvertstart, maxverts);
						int prev = HLMDL_DeDupe(order+1*4, uvert, &uvertcount, uvertstart, maxverts);
						count = (unsigned short)-(short)count;
						if (idx + (count-2)*3 > maxidx)
							break;	//would overflow. fixme: extend
						for (i = min(2,count); i < count; i++)
						{
							index[idx++] = first;
							index[idx++] = prev;
							index[idx++] = prev = HLMDL_DeDupe(order+i*4, uvert, &uvertcount, uvertstart, maxverts);
						}
					}
					else
					{
						int v0 = HLMDL_DeDupe(order+0*4, uvert, &uvertcount, uvertstart, maxverts);
						int v1 = HLMDL_DeDupe(order+1*4, uvert, &uvertcount, uvertstart, maxverts);
						//emit (count-2)*3 indicies as a strip
						//012 213, etc
						if (idx + (count-2)*3 > maxidx)
							break;	//would overflow. fixme: extend
						for (i = min(2,count); i < count; i++)
						{
							if (i & 1)
							{
								index[idx++] = v1;
								index[idx++] = v0;
							}
							else
							{
								index[idx++] = v0;
								index[idx++] = v1;
							}
							v0 = v1;
							index[idx++] = v1 = HLMDL_DeDupe(order+i*4, uvert, &uvertcount, uvertstart, maxverts);
						}
					}
					order += i*4;
				}

				if (uvertcount >= maxverts)
				{
					//if we're overflowing our verts, rewind, as we cannot generate this mesh. we'll just end up with a 0-index mesh, with no extra verts either
					uvertcount = uvertstart;
					idx = submodel->submesh[m].vbofirstelement;
				}

				submodel->submesh[m].numindexes = idx - submodel->submesh[m].vbofirstelement;
				submodel->submesh[m].numvertexes = uvertcount - uvertstart;
			}
		}
	}

	mesh = &model->mesh;
	mesh->indexes = ZG_Malloc(model->memgroup, sizeof(*mesh->indexes)*idx);
	memcpy(mesh->indexes, index, sizeof(*index)*idx);

	mesh->colors4b_array = ZG_Malloc(model->memgroup, sizeof(*mesh->colors4b_array)*uvertcount);
	mesh->st_array = ZG_Malloc(model->memgroup, sizeof(*mesh->st_array)*uvertcount);
	mesh->lmst_array[0] = ZG_Malloc(model->memgroup, sizeof(*mesh->lmst_array[0])*uvertcount);
	mesh->xyz_array = ZG_Malloc(model->memgroup, sizeof(*mesh->xyz_array)*uvertcount);
	mesh->normals_array = ZG_Malloc(model->memgroup, sizeof(*mesh->normals_array)*uvertcount);
	mesh->bonenums = ZG_Malloc(model->memgroup, sizeof(*mesh->bonenums)*uvertcount);
	mesh->boneweights = ZG_Malloc(model->memgroup, sizeof(*mesh->boneweights)*uvertcount);
#if defined(RTLIGHTS)
	mesh->snormals_array = ZG_Malloc(model->memgroup, sizeof(*mesh->snormals_array)*uvertcount);
	mesh->tnormals_array = ZG_Malloc(model->memgroup, sizeof(*mesh->tnormals_array)*uvertcount);
#endif

	mesh->numindexes = idx;
	mesh->numvertexes = uvertcount;

	for (body = 0; body < model->numgeomsets; body++)
	{
		hlmdl_bodypart_t	*bodypart = (hlmdl_bodypart_t *) ((qbyte *) model->header + model->header->bodypartindex) + body;
		int					bodyindex;
		for (bodyindex = 0; bodyindex < bodypart->nummodels; bodyindex++)
		{
			hlmdl_submodel_t		*amodel = (hlmdl_submodel_t *) ((qbyte *) model->header + bodypart->modelindex) + bodyindex;

			vec3_t *verts = (vec3_t *) ((qbyte *) model->header + amodel->vertindex);
			qbyte *bone = ((qbyte *) model->header + amodel->vertinfoindex);
			vec3_t *norms = (vec3_t *) ((qbyte *) model->header + amodel->normindex);
			size_t iv, ov;

			struct hlalternative_s *submodel = &model->geomset[body].alternatives[bodyindex];
			for(m = 0; m < amodel->nummesh; m++)
			{
				submesh = &submodel->submesh[m];

				submesh->indexes		= mesh->indexes			+ submesh->vbofirstelement;
				submesh->colors4b_array	= mesh->colors4b_array	+ submesh->vbofirstvert;
				submesh->st_array		= mesh->st_array		+ submesh->vbofirstvert;
				submesh->lmst_array[0]	= mesh->lmst_array[0]	+ submesh->vbofirstvert;
				submesh->xyz_array		= mesh->xyz_array		+ submesh->vbofirstvert;
				submesh->normals_array	= mesh->normals_array	+ submesh->vbofirstvert;
				submesh->bonenums		= mesh->bonenums		+ submesh->vbofirstvert;
				submesh->boneweights	= mesh->boneweights		+ submesh->vbofirstvert;

				//prepare the verticies now that we have the mappings
				for(ov = 0, iv = submesh->vbofirstvert; ov < submesh->numvertexes; ov++, iv++)
				{
					submesh->bonenums[ov][0] = submesh->bonenums[ov][1] = submesh->bonenums[ov][2] = submesh->bonenums[ov][3] = bone[uvert[iv].vertidx];
					Vector4Set(submesh->boneweights[ov], 1, 0, 0, 0);
					Vector4Set(submesh->colors4b_array[ov], 255, 255, 255, 255);	//why bytes? why not?

					submesh->lmst_array[0][ov][0] = uvert[iv].scoord;
					submesh->lmst_array[0][ov][1] = uvert[iv].tcoord;
					VectorCopy(verts[uvert[iv].vertidx], submesh->xyz_array[ov]);

					//Warning: these models use different tables for vertex and normals.
					//this means they might be transformed by different bones. we ignore that and just assume that the normals will want the same bone.
					VectorCopy(norms[uvert[iv].normalidx], submesh->normals_array[ov]);
				}

#if defined(RTLIGHTS)
				//treat this as the base pose, and calculate the sdir+tdir for bumpmaps.
				submesh->snormals_array = mesh->snormals_array + submesh->vbofirstvert;
				submesh->tnormals_array = mesh->tnormals_array + submesh->vbofirstvert;
//				R_Generate_Mesh_ST_Vectors(submesh);
#endif
			}
		}
	}

#if defined(RTLIGHTS) && defined(GLQUAKE)
	//nettest: FILL THE TANGENT ARRAYS.  They are allocated above and were left
	//ALL ZERO - the only thing that would have filled them is the
	//R_Generate_Mesh_ST_Vectors call commented out in the loop above, and
	//R_HL_BuildFrame carries a matching "//FIXME: svector, tvector!".
	//
	//Zero tangents are not merely wrong, they are POISON: rtlight.glsl does
	//`s = normalize(s)`, normalize(vec3(0)) is NaN, lightvector.xy become NaN,
	//and `colorscale = max(1.0 - dot(lightvector,lightvector)/r2, 0.0)` then
	//returns 0.0 because GLSL's max is y<x?x:y and NaN<0 is false.  Every
	//realtime light contributes exactly nothing to every GoldSrc studio model -
	//which is why a flashlight lights .iqm props and never lights an NPC.
	//
	//Done ONCE FOR THE WHOLE MESH here rather than by uncommenting the call in
	//the loop: HLMDL_DeDupe hands back ABSOLUTE indices into the whole-model
	//vertex array while each submesh's arrays are offset by vbofirstvert, so a
	//per-submesh call would index out of bounds and corrupt the heap.  At this
	//point mesh->indexes still holds the real indices (the scratch reallocation
	//is the next statement), numvertexes/numindexes are final, and
	//normals_array is filled - exactly what the generator needs.
	//
	//st_array is not built until R_HL_BuildFrame, which needs the texture-atlas
	//offsets.  lmst_array[0] holds the same UVs before that atlas scale, and
	//scaling s by 1/w and t by 1/h scales sdir by w and tdir by h - both
	//positive and constant within a mesh - so the NORMALISED tangents come out
	//bit-identical either way.  Borrow it.
	{
		vec2_t *savedst = mesh->st_array;
		mesh->st_array = mesh->lmst_array[0];
		R_Generate_Mesh_ST_Vectors(mesh);
		mesh->st_array = savedst;
	}
#endif

	//scratch space...
	mesh->indexes = ZG_Malloc(model->memgroup, sizeof(*mesh->indexes)*idx);

	//don't need that mapping any more
	free(uvert);
	free(index);
}
#endif

/*
 =======================================================================================================================
	Mod_LoadHLModel - read in the model's constituent parts
 =======================================================================================================================
 */
#ifndef SERVERONLY
//nettest: "r_texdiag_now" - dump every loaded studio model's skins with the numbers that
//decide where it samples, ON DEMAND.  The load-time print (below, in Mod_LoadHLModel) cannot
//show `bound`, because image uploads are asynchronous and have not happened yet when a model
//finishes loading - it reports 0x0 for every skin.  Those bound dimensions are exactly the
//thing worth seeing: R_HL_BuildFrame builds texcoords as (x + s)/bound->width, while the
//studio texcoords `s` are in SOURCE texels, so any difference between bound and source means
//the model samples the wrong part of its own skin and the transparent regions land in the
//wrong place.  Run it in-game, then `condump texdiag.txt`.
void R_TexDiagNow_f(void)
{
	extern model_t *mod_known;
	extern int mod_numknown;
	model_t *mod;
	int m, t, shown = 0, mismatched = 0;

	Con_Printf("^3--- r_texdiag_now: loaded Half-Life studio models ---\n");
	for (m = 0, mod = mod_known; m < mod_numknown; m++, mod++)
	{
		hlmodel_t *hm;
		if (mod->type != mod_halflife || !mod->meshinfo || mod->loadstate != MLS_LOADED)
			continue;
		hm = mod->meshinfo;
		if (!hm->shaders)
			continue;
		for (t = 0; t < hm->numshaders; t++)
		{
			texid_t bound = hm->shaders[t].defaulttex.base;
			int bw = bound?(int)bound->width:0, bh = bound?(int)bound->height:0;
			qboolean masked = !!strstr(hm->shaders[t].name, "masked");
			qboolean bad = (bw && bh && (bw != hm->shaders[t].w || bh != hm->shaders[t].h));
			if (!masked && !bad)
				continue;	//only the masked skins are interesting, plus anything mismatched
			Con_Printf("%s [%d] src=%dx%d uvbase=%d,%d bound=%dx%d%s %s\n",
				mod->name, t,
				hm->shaders[t].w, hm->shaders[t].h,
				hm->shaders[t].x, hm->shaders[t].y,
				bw, bh,
				bad?"  ^1<<< UV MISMATCH^7":"",
				hm->shaders[t].name);
			shown++;
			if (bad)
				mismatched++;
		}
	}
	Con_Printf("^3--- %d masked skin(s), %d with a UV mismatch ---\n", shown, mismatched);
}
#endif

qboolean QDECL Mod_LoadHLModel (model_t *mod, void *buffer, size_t fsize)
{
#ifndef SERVERONLY
	int i, j;
	struct hlmodelshaders_s *shaders;
	hlmdl_tex_t	*tex;

	lmalloc_t atlas;
	char texname[MAX_QPATH];
#endif

	hlmodel_t *model;
	hlmdl_header_t *header;
	hlmdl_header_t *texheader;
	hlmdl_bone_t	*bones;
	hlmdl_bonecontroller_t	*bonectls;
	void *texmem = NULL;


	//load the model into hunk
#ifdef SERVERONLY
	model = ZG_Malloc(&mod->memgroup, sizeof(*model));
#else
	{
		hlrendermodel_t *render = ZG_Malloc(&mod->memgroup, sizeof(*render));
		model = &render->model;
	}
#endif
	model->memgroup = &mod->memgroup;

	header = ZG_Malloc(&mod->memgroup, fsize);
	memcpy(header, buffer, fsize);

#if defined(HLSERVER) && (defined(__powerpc__) || defined(__ppc__))
//this is to let anyone who tries porting it know that there is a serious issue. And I'm lazy.
#ifdef warningmsg
#pragma warningmsg("-----------------------------------------")
#pragma warningmsg("FIXME: No byteswapping on halflife models")	//hah, yeah, good luck with that, you'll need it.
#pragma warningmsg("-----------------------------------------")
#endif
#endif

	if (header->version != 10)
	{
		Con_Printf(CON_ERROR "Cannot load halflife model %s - unknown version %i\n", mod->name, header->version);
		return false;
	}

	if (header->numcontrollers > MAX_BONE_CONTROLLERS)
	{
		Con_Printf(CON_ERROR "Cannot load model %s - too many controllers %i\n", mod->name, header->numcontrollers);
		return false;
	}
	if (header->numbones > MAX_BONES)
	{
		Con_Printf(CON_ERROR "Cannot load model %s - too many bones %i\n", mod->name, header->numbones);
		return false;
	}

	texheader = NULL;
	if (!header->numtextures)
	{
		size_t fz;
		char texmodelname[MAX_QPATH];
		COM_StripExtension(mod->name, texmodelname, sizeof(texmodelname));
		Q_strncatz(texmodelname, "t.mdl", sizeof(texmodelname));
		//no textures? eesh. They must be stored externally.
		texheader = texmem = (hlmdl_header_t*)FS_LoadMallocFile(texmodelname, &fz);
		if (texheader)
		{
			if (texheader->version != 10)
				texheader = NULL;
		}
	}

	if (!texheader)
		texheader = header;
	else
		header->numtextures = texheader->numtextures;

	bones = (hlmdl_bone_t *) ((qbyte *) header + header->boneindex);
	bonectls = (hlmdl_bonecontroller_t *) ((qbyte *) header + header->controllerindex);

	model->header = header;
	model->bones = bones;
	model->bonectls = bonectls;

	//nettest Patch 60: GoldSrc .mdl loaders never set mod->mins/maxs, so a prop spawned on a
	//.mdl (server/sv_props.qc) hit the +-16 fallback cube -> wrong-size collision. Compute the
	//real bounds from the BIND-POSE verts. Server-safe: the file + bones live in the loaded
	//header on both sides (the global transform_matrix is only filled client-side), so we build
	//a local bind-pose matrix set here. Falls back to the header's bbox if there are no verts.
	{
		hlmdl_bodypart_t *bodyparts = (hlmdl_bodypart_t *)((qbyte *)header + header->bodypartindex);
		matrix3x4 *bonemat = NULL;
		int bp, sm, vi, bi, added = 0;
		//nettest Patch 103: collect the SAME bind-pose verts this block already computes for the
		//bounds, so we can build a real collision hull from them (see the hull build after the loop).
		vecV_t *hullverts = NULL;
		int hullvertcount = 0, hullvertmax = 0;
		//*** DISABLED — this CRASHED THE GAME ON LAUNCH (STATUS_HEAP_CORRUPTION 0xC0000374). ***
		//Bisected to this half specifically. The collected verts themselves look right (the bind-pose
		//transform is Patch 60's own, already shipping for bounds) and hullvertcount is bounds-guarded
		//against hullvertmax, so the overrun is inside what Mod_BuildConvHull does with this input,
		//not in the collection. See the note on the disabled Q1 half in com_mesh.c.
		//Left in place rather than deleted: the research is sound and worth finishing (75 dropped
		//weapons currently share ONE hardcoded 12x5x3 box). Finish it with a heap-checked build.
		qboolean wanthull = false && !Mod_SkipCollisionHulls(mod);

		if (wanthull)
		{	//count first: numverts is per-submodel, so total up the bodypart/submodel tree.
			for (bp = 0; bp < header->numbodyparts; bp++)
			{
				hlmdl_submodel_t *subs = (hlmdl_submodel_t *)((qbyte *)header + bodyparts[bp].modelindex);
				for (sm = 0; sm < bodyparts[bp].nummodels; sm++)
					hullvertmax += subs[sm].numverts;
			}
			if (hullvertmax > 0)
				hullverts = BZ_Malloc(sizeof(vecV_t) * hullvertmax);
		}

		if (header->numbones > 0 && header->numbones <= MAX_BONES)
		{
			bonemat = BZ_Malloc(sizeof(matrix3x4) * header->numbones);
			for (bi = 0; bi < header->numbones; bi++)
			{
				float m[12]; vec4_t quat; vec3_t one; one[0]=one[1]=one[2]=1;
				QuaternionGLAngle(bones[bi].value+3, quat);
				GenMatrixPosQuat4Scale(bones[bi].value, quat, one, m);
				if (bones[bi].parent >= 0 && bones[bi].parent < bi)
					R_ConcatTransforms((void*)bonemat[bones[bi].parent], (void*)m, (void*)bonemat[bi]);
				else
					memcpy(bonemat[bi], m, sizeof(m));
			}
		}

		ClearBounds(mod->mins, mod->maxs);
		for (bp = 0; bp < header->numbodyparts; bp++)
		{
			hlmdl_submodel_t *subs = (hlmdl_submodel_t *)((qbyte *)header + bodyparts[bp].modelindex);
			for (sm = 0; sm < bodyparts[bp].nummodels; sm++)
			{
				vec3_t *verts = (vec3_t *)((qbyte *)header + subs[sm].vertindex);
				qbyte  *vinfo = (qbyte  *)header + subs[sm].vertinfoindex;
				for (vi = 0; vi < subs[sm].numverts; vi++)
				{
					vec3_t world;
					bi = vinfo[vi];
					if (bonemat && bi >= 0 && bi < header->numbones)
					{
						float *t = (float *)bonemat[bi];
						world[0] = t[0]*verts[vi][0] + t[1]*verts[vi][1] + t[2] *verts[vi][2] + t[3];
						world[1] = t[4]*verts[vi][0] + t[5]*verts[vi][1] + t[6] *verts[vi][2] + t[7];
						world[2] = t[8]*verts[vi][0] + t[9]*verts[vi][1] + t[10]*verts[vi][2] + t[11];
					}
					else
						VectorCopy(verts[vi], world);
					AddPointToBounds(world, mod->mins, mod->maxs);
					//nettest Patch 103: keep it. `world` is the bind-posed, MODEL-SPACE vertex --
					//exactly the space the renderer draws in (gl_hlmdl.c's draw path transforms the
					//bone-local xyz_array by the same bones), and exactly the space the hull trace
					//rotates in. The raw studio verts are BONE-LOCAL: on w_awp the single bone's bind
					//pose rotates the barrel axis Z->X and shifts the centroid 13.5qu, so a hull from
					//raw verts would be a rifle standing vertically, offset from its own model.
					if (hullverts && hullvertcount < hullvertmax)
						VectorCopy(world, hullverts[hullvertcount++]);
					added++;
				}
			}
		}
		if (bonemat)
			BZ_Free(bonemat);

		//nettest Patch 103: build the collision hull for GoldSrc .mdl.
		//
		//The IQM loader has done this since Patch 56 (com_mesh.c, Mod_LoadIQMFile); gl_hlmdl.c never
		//did, so EVERY .mdl had numhullplanes==0 and numhulls==0. That silently disabled the whole
		//hull path for them: the gate in pmovetst.c / world.c is
		//    solid == SOLID_PHYSICS_TRIMESH && (numhullplanes >= 4 || numhulls > 0)
		//so a .mdl asked to collide as a trimesh just fell back to its bbox. That is why all 75
		//dropped weapon world models shared one hardcoded 12x5x3 box (sv_weapons.qc) -- a knife and
		//an AWP had identical collision -- and why sv_physprop_weapon_geom 1 appeared to do nothing.
		//
		//No asset work is needed for this: the verts were always here, the loader just never used
		//them. No .acd sidecar either -- a sidecar only describes a multi-piece DECOMPOSITION, and
		//this is the single convex hull (mod->hullplanes), which is what sv_prop_collision 2 traces.
		//
		//Mins/maxs are already correct and in the same space at this point (Patch 60 just computed
		//them from these very verts), so they can be passed straight through. Cap 256 matches the
		//IQM caller.
		if (hullverts)
		{
			if (hullvertcount >= 4)
			{
				convhull_t single;
				Mod_BuildConvHull(mod, &single, hullverts, hullvertcount, mod->mins, mod->maxs, 256);
				mod->numhullplanes = single.numplanes;
				mod->hullplanes    = single.planes;
				mod->numhulltris   = single.numtris;
				mod->hulltris      = single.tris;
			}
			BZ_Free(hullverts);
		}

		if (!added)
		{	//no mesh verts -> use the header's ideal-hull (unknown3[1/2]) or clip (3/4) bbox,
			//accepting a pair if it has nonzero extent on ANY axis (a flat prop may be valid
			//on Y/Z but degenerate on X); else a degenerate box (the QC ±16 guard handles it).
			vec3_t *idl = &header->unknown3[1];	//[0]=min, [1]=max
			vec3_t *clp = &header->unknown3[3];
			if (idl[1][0]>idl[0][0] || idl[1][1]>idl[0][1] || idl[1][2]>idl[0][2])
				{ VectorCopy(idl[0], mod->mins); VectorCopy(idl[1], mod->maxs); }
			else if (clp[1][0]>clp[0][0] || clp[1][1]>clp[0][1] || clp[1][2]>clp[0][2])
				{ VectorCopy(clp[0], mod->mins); VectorCopy(clp[1], mod->maxs); }
			else
				{ VectorClear(mod->mins); VectorClear(mod->maxs); }
		}
		Con_DPrintf("HLMDL collision %s: bounds %.1f %.1f %.1f .. %.1f %.1f %.1f (%i verts)\n",
			mod->name, mod->mins[0], mod->mins[1], mod->mins[2], mod->maxs[0], mod->maxs[1], mod->maxs[2], added);
	}

#ifndef SERVERONLY
	model->compatbones = ZG_Malloc(&mod->memgroup, header->numbones * sizeof(*model->compatbones));
	for (i = 0; i < header->numbones; i++)
	{
		float matrix[12];
		Q_strncpyz(model->compatbones[i].name, model->bones[i].name, sizeof(model->bones[i].name));
		model->compatbones[i].parent = model->bones[i].parent;
		model->compatbones[i].ref.org[0] = model->bones[i].value[0];
		model->compatbones[i].ref.org[1] = model->bones[i].value[1];
		model->compatbones[i].ref.org[2] = model->bones[i].value[2];
		QuaternionGLAngle(model->bones[i].value+3, model->compatbones[i].ref.quat);
		model->compatbones[i].ref.scale[0] = 1.0f;
		model->compatbones[i].ref.scale[1] = 1.0f;
		model->compatbones[i].ref.scale[2] = 1.0f;

		//compute rel matrix
		GenMatrixPosQuat4Scale(model->compatbones[i].ref.org, model->compatbones[i].ref.quat, model->compatbones[i].ref.scale, matrix);
		//compute abs matrix.
		if(model->bones[i].parent>=0)
			R_ConcatTransforms((void*)transform_matrix[model->bones[i].parent], (void*)matrix, transform_matrix[i]);
		else
			memcpy(transform_matrix[i], matrix, 12 * sizeof(float));
		//keep the ragdoll code happy with its insistance on using inverses.
		Matrix3x4_Invert_Simple((const float*)transform_matrix[i], model->compatbones[i].inverse);
	}

	tex = (hlmdl_tex_t *) ((qbyte *) texheader + texheader->textures);

	shaders = ZG_Malloc(&mod->memgroup, texheader->numtextures*sizeof(shader_t));
	model->shaders = shaders;
	model->numshaders = texheader->numtextures;

	for(i = 0; i < texheader->numtextures; i++)
	{
		Q_snprintfz(shaders[i].name, sizeof(shaders[i].name), "%s/%s", mod->name, COM_SkipPath(tex[i].name));

		/* handle the special textures - eukara */
		if (tex[i].flags)
		{
			char *shader;
			//MASKED is orthogonal to FULLBRIGHT and CHROME - see the corpus counts beside
			//HLSHADER_FULLBRIGHTMASKED in model_hl.h.  It has to be folded into the branch
			//rather than sitting in the same else-if chain, or a texture that sets it
			//alongside either of the others silently loses its alpha test and draws the
			//zeroed transparent texels as solid black.
			qboolean masked = !!(tex[i].flags & (HLMDLFL_MASKED | HLMDLFL_ALPHASOLID));
			if ((tex[i].flags & HLMDLFL_ADDITIVE) && !masked)
			{	//FTESurf Patch 2229: blended GL_SRC_ALPHA, GL_ONE as GoldSrc does (model_hl.h); fullbright and chrome kept.
				//MASKED wins over it, as in Xash3D's R_StudioDrawPoints: alpha-tested and opaque
				qboolean fb = !!(tex[i].flags & HLMDLFL_FULLBRIGHT), chrome = !!(tex[i].flags & HLMDLFL_CHROME);
				shader = chrome ? (fb ? HLSHADER_FULLBRIGHTCHROMEADDITIVE : HLSHADER_CHROMEADDITIVE) : (fb ? HLSHADER_FULLBRIGHTADDITIVE : HLSHADER_ADDITIVE);
				Q_snprintfz(shaders[i].name, sizeof(shaders[i].name), "common/hlmodel_%s%sadditive", fb ? "fullbright" : "", chrome ? "chrome" : "");
			}
			else if (tex[i].flags & HLMDLFL_FULLBRIGHT)
			{
				if (tex[i].flags & HLMDLFL_CHROME)
				{
					shader = masked?HLSHADER_FULLBRIGHTCHROMEMASKED:HLSHADER_FULLBRIGHTCHROME;
					Q_snprintfz(shaders[i].name, sizeof(shaders[i].name), masked?"common/hlmodel_fullbrightchromemasked":"common/hlmodel_fullbrightchrome");
				}
				else
				{
					shader = masked?HLSHADER_FULLBRIGHTMASKED:HLSHADER_FULLBRIGHT;
					Q_snprintfz(shaders[i].name, sizeof(shaders[i].name), masked?"common/hlmodel_fullbrightmasked":"common/hlmodel_fullbright");
				}
			}
			else if (masked)
			{
				//CHROME+MASKED keeps the chrome tcgen instead of dropping it, which the old
				//chain did by reaching the masked case first.  Only 2 textures in the corpus,
				//but the two flags cost nothing to honour together.
				shader = (tex[i].flags & HLMDLFL_CHROME)?HLSHADER_CHROMEMASKED:HLSHADER_MASKED;
				Q_snprintfz(shaders[i].name, sizeof(shaders[i].name), (tex[i].flags & HLMDLFL_CHROME)?"common/hlmodel_chromemasked":"common/hlmodel_masked");
			}
			else if (tex[i].flags & HLMDLFL_CHROME)
			{
				shader = HLSHADER_CHROME;
				Q_snprintfz(shaders[i].name, sizeof(shaders[i].name), "common/hlmodel_chrome");
			}
			else
			{
				shader = "";
				Q_snprintfz(shaders[i].name, sizeof(shaders[i].name), "common/hlmodel_other");
			}
			shaders[i].defaultshadertext = shader;
		}
		else
		{
			shaders[i].defaultshadertext = NULL;
			Q_snprintfz(shaders[i].name, sizeof(shaders[i].name), "common/hlmodel");
		}
		memset(&shaders[i].defaulttex, 0, sizeof(shaders[i].defaulttex));
	}


	//nettest: EVERY SLOT GETS A ONE-TEXEL GUTTER OF ITS OWN EDGE TEXELS.
	//
	//This atlas used to pack skins flush against each other, which makes a
	//sample anywhere on a slot's outer boundary a blend with whatever skin was
	//packed next to it.  R_HL_BuildFrame clamps the VERTEX texcoords inwards
	//(see the note there) and that fixed the reported case, but a clamp cannot
	//help a filter that reaches outside the slot on its own account - which is
	//exactly what mip levels do.  The gutter is the half of the fix that lives
	//on the data side, and it is what r_2d.c's pic atlas has always done
	//(r_2d.c:523 allocates width+2/height+2 and replicates the border).
	//
	//Skipped when the model has a single texture: that path sizes the atlas to
	//be exactly the one skin, there is no neighbour to bleed from, and padding
	//it would simply fail to fit.
	int pad = (texheader->numtextures == 1)?0:1;

	//figure out the preferred atlas size. hopefully it'll fit well enough...
	if (texheader->numtextures == 1)
		Mod_LightmapAllocInit(&atlas, false, tex[0].w, tex[0].h, 0);
	else
	{
		int sz = 1;
		for(i = 0; i < texheader->numtextures; i++)
			while (sz < tex[i].w+pad*2 || sz < tex[i].h+pad*2)
				sz <<= 1;
		for (; sz < sh_config.texture2d_maxsize && sz <= LMBLOCK_SIZE_MAX; sz<<=1)
		{
			unsigned short x,y;
			int atlasid;
			Mod_LightmapAllocInit(&atlas, false, sz, sz, 0);
			for(i = 0; i < texheader->numtextures; i++)
			{
				if ((tex[i].flags & HLMDLFL_CHROME) || !Q_strncasecmp(tex[i].name, "DM_Base", 7))
					continue;
				Mod_LightmapAllocBlock(&atlas, tex[i].w+pad*2, tex[i].h+pad*2, &x, &y, &atlasid);
			}
			if (i == texheader->numtextures && atlas.lmnum <= 0)
				break;	//okay, just go with it.
		}
		Mod_LightmapAllocInit(&atlas, false, sz, sz, 0);
	}
	for(i = 0; i < texheader->numtextures; i++)
	{
		if ((tex[i].flags & HLMDLFL_CHROME) || !Q_strncasecmp(tex[i].name, "DM_Base", 7))
		{
			shaders[i].x =
			shaders[i].y = 0;
			shaders[i].w = tex[i].w;
			shaders[i].h = tex[i].h;
			shaders[i].atlasid = -1;
			continue;
		}
		shaders[i].w = tex[i].w;
		shaders[i].h = tex[i].h;
		//allocate the slot WITH its gutter, then step x/y in to the first real
		//texel - so shaders[].x/y keep meaning "where the skin starts", which is
		//what every texcoord calculation downstream already assumes.
		Mod_LightmapAllocBlock(&atlas, shaders[i].w+pad*2, shaders[i].h+pad*2, &shaders[i].x, &shaders[i].y, &shaders[i].atlasid);
		shaders[i].x += pad;
		shaders[i].y += pad;
	}
	if (atlas.allocated[0])
		atlas.lmnum++;
	//now we know where the various textures will be, generate the atlas images.
	for (j = 0; j < atlas.lmnum; j++)
	{
		texid_t basetex;
		int y, x;
		unsigned int *basepix = Z_Malloc(atlas.width * atlas.height * sizeof(*basepix));
		for(i = 0; i < texheader->numtextures; i++)
		{
			if (shaders[i].atlasid == j)
			{
				int aw = atlas.width, sw = tex[i].w, sh = tex[i].h, p;
				unsigned *slot = basepix + aw*shaders[i].y + shaders[i].x;
				unsigned *out = slot;
				qbyte *in = (qbyte *) texheader + tex[i].offset;
				qbyte *pal = (qbyte *) texheader + tex[i].w * tex[i].h + tex[i].offset;
				qbyte *rgb;
				for(y = 0; y < sh; y++, out += aw-sw)
					for(x = 0; x < sw; x++, in++)
					{
						rgb = pal + *in*3;
						*out++ = 0xff000000 | (rgb[0]<<0) | (rgb[1]<<8) | (rgb[2]<<16);
					}

				//nettest: fill the gutter with a copy of the slot's own edge, so
				//any filter tap that strays outside the skin lands on the skin's
				//own colour instead of the neighbouring one.  Sides first, then
				//top/bottom over the full padded width - that order lets the
				//vertical pass pick the corners up for free from the columns the
				//horizontal pass just wrote.
				for (p = 1; p <= pad; p++)
				{
					for (y = 0; y < sh; y++)
					{
						unsigned *row = slot + aw*y;
						row[-p]       = row[0];
						row[sw-1+p]   = row[sw-1];
					}
					for (x = -p; x < sw+p; x++)
					{
						slot[-aw*p + x]         = slot[x];
						slot[aw*(sh-1+p) + x]   = slot[aw*(sh-1) + x];
					}
				}
			}
		}
		Q_snprintfz(texname, sizeof(texname), "%s*%i", mod->name, j);
		//nettest: NO MIPMAPS ON A SHARED ATLAS, unless asked for.
		//
		//The gutter above makes mip 0 and mip 1 correct, but every level after
		//that averages a box wider than one texel and so reaches through the
		//gutter into the neighbouring skin regardless of texcoords.  It gets
		//worse the smaller the slot: a 68x29 skin in a 1024 atlas is 4x1 texels
		//by mip 4 and gone entirely by mip 5, at which point its colour is
		//ENTIRELY its neighbours' - which is what a small skin on a distant
		//model reads as, "that face is stretched/smeared".  Correct mipping
		//would need the chain built per-slot rather than over the whole page.
		//
		//Cost of turning them off is aliasing on distant models.  Set
		//r_hlmdl_atlasmips 1 to get them (and the bleed) back - which is also
		//the A/B test for whether a given artefact is this at all.
		basetex = Image_GetTexture(texname, "", IF_NOALPHA|IF_NOREPLACE|((pad && !r_hlmdl_atlasmips.ival)?IF_NOMIPMAP:0), basepix, NULL, atlas.width, atlas.height, PTI_RGBX8);
		Z_Free(basepix);
		for(i = 0; i < texheader->numtextures; i++)
		{
			if (shaders[i].atlasid == j)
				shaders[i].defaulttex.base = basetex;
		}
	}
	//and chrome textures need to preserve their texture coords to avoid weirdness.
	for(i = 0; i < texheader->numtextures; i++)
	{
		if (!Q_strncasecmp(tex[i].name, "DM_Base", 7))
		{
			int y, x;
			unsigned int *basepix = Z_Malloc(tex[i].w*tex[i].h*sizeof(*basepix) + tex[i].w*tex[i].h*2);
			unsigned int *out = basepix;
			qbyte *upper = (qbyte*)(basepix + tex[i].w * tex[i].h);	//we use an L8 texture, because we can.
			qbyte *lower = upper + tex[i].w * tex[i].h;
			qbyte *in = (qbyte *) texheader + tex[i].offset;
			qbyte *pal = (qbyte *) texheader + tex[i].w * tex[i].h + tex[i].offset;
			qbyte *rgb;
			for(y = 0; y < tex[i].h; y++)
				for(x = 0; x < tex[i].w; x++, in++)
				{
					if (*in >= 256-96 && *in < 256-64)
					{	//rows 11 and 12 are the player's upper colour (in the lower range)
						*out++ = 0xff000000;
						*upper++ = 255-(7+(*in-(256-96))*(256/32));
						*lower++ = 0;
					}
					else if (*in >= 256-64 && *in < 256-32)
					{	//rows 13 and 14 are the player's lower colour
						*out++ = 0xff000000;
						*upper++ = 0;
						*lower++ = 255-(7+(*in-(256-64))*(256/32));
					}
					else
					{	//regular and fullbright ranges... not that there is fullbrights on hlmdl
						rgb = pal + *in*3;
						*out++ = 0xff000000 | (rgb[0]<<0) | (rgb[1]<<8) | (rgb[2]<<16);
						*upper++ = 0;
						*lower++ = 0;
					}
				}

			out = basepix;
			upper = (qbyte*)(basepix + tex[i].w * tex[i].h);	//we use an L8 texture, because we can.
			lower = upper + tex[i].w * tex[i].h;

			Q_snprintfz(texname, sizeof(texname), "%s*%s", mod->name, tex[i].name);
			shaders[i].defaulttex.base         = Image_GetTexture(texname, "", IF_NOALPHA|IF_NOREPLACE, out, NULL, tex[i].w, tex[i].h, PTI_RGBX8);
			Q_snprintfz(texname, sizeof(texname), "%s*%s*upper", mod->name, tex[i].name);
			shaders[i].defaulttex.upperoverlay = Image_GetTexture(texname, "", IF_NOALPHA|IF_NOREPLACE, upper, NULL, tex[i].w, tex[i].h, PTI_L8);
			Q_snprintfz(texname, sizeof(texname), "%s*%s*lower", mod->name, tex[i].name);
			shaders[i].defaulttex.loweroverlay = Image_GetTexture(texname, "", IF_NOALPHA|IF_NOREPLACE, lower, NULL, tex[i].w, tex[i].h, PTI_L8);
			Z_Free(basepix);
		}
		//MASKED is tested BEFORE chrome here, to match the shader selector above: a
		//CHROME|MASKED texture that took the chrome branch was uploaded TF_8PAL24, which has
		//no alpha channel at all, so its alpha test could never fire whatever shader it got.
		else if (tex[i].flags & (HLMDLFL_MASKED | HLMDLFL_ALPHASOLID))
		{
			int k = 0;
			qbyte *in = (qbyte *) texheader + tex[i].offset;
			qbyte *pal = (qbyte *) texheader + tex[i].w * tex[i].h + tex[i].offset;
			qbyte alphaPal[1024]; /* 256 color 32-bit palette */

			for (k = 0; k < 255; k+= 1) {
				int p = k * 4;
				int x = k * 3;
				alphaPal[p + 0] = pal[x + 0];
				alphaPal[p + 1] = pal[x + 1];
				alphaPal[p + 2] = pal[x + 2];
				alphaPal[p + 3] = 255;
			}

			/* pal index 255 = always transparent ~eukara */
			alphaPal[255*4+0] = 0;
			alphaPal[255*4+1] = 0;
			alphaPal[255*4+2] = 0;
			alphaPal[255*4+3] = 0;

			//This texture is about to be bound as a STANDALONE image, but the atlas pass
			//above already handed it an (x,y) slot inside the shared atlas and R_HL_BuildFrame
			//builds texcoords as (texinfo->x + s) / boundtexture->width.  Left alone, the mesh
			//samples the standalone texture at an offset of x/w - correct only when the atlas
			//happened to place it at an exact multiple of its own size, which is why this has
			//gone unnoticed on power-of-two foliage.  Reset it the way the DM_Base/chrome
			//branch does, so the UVs describe the image that is actually bound.
			shaders[i].x = shaders[i].y = 0;
			shaders[i].w = tex[i].w;
			shaders[i].h = tex[i].h;

			shaders[i].atlasid = j++;
			Q_snprintfz(texname, sizeof(texname), "%s*%i", mod->name, shaders[i].atlasid);
			shaders[i].defaulttex.base = Image_GetTexture(texname, "", IF_NOREPLACE, in, alphaPal, tex[i].w, tex[i].h, TF_8PAL32);
		}
		else if (tex[i].flags & HLMDLFL_CHROME)
		{
			qbyte *in = (qbyte *) texheader + tex[i].offset;
			qbyte *pal = (qbyte *) texheader + tex[i].w * tex[i].h + tex[i].offset;

			shaders[i].x = shaders[i].y = 0;	//standalone, same reasoning as the masked branch
			shaders[i].w = tex[i].w;
			shaders[i].h = tex[i].h;

			shaders[i].atlasid = j++;
			Q_snprintfz(texname, sizeof(texname), "%s*%i", mod->name, shaders[i].atlasid);
			shaders[i].defaulttex.base = Image_GetTexture(texname, "", IF_NOALPHA|IF_NOREPLACE, in, pal, tex[i].w, tex[i].h, TF_8PAL24);
		}
	}

	// FTE patch: whole-model normalmap support for HL .mdl.
	// Looks for <modelname-without-ext>_norm.<tga|png|...> next to the
	// .mdl and binds it as the .bump slot on every shader entry.  The
	// existing defaultskin GLSL program automatically picks up the bump
	// slot via its #BUMP permutation when a per-pixel light direction is
	// available (realtime dlights, deluxemaps, etc.).
	//
	// The normalmap should be authored at the same dimensions and atlas
	// layout as the engine-built diffuse atlas (typically 1024x1024 for
	// player models) so that per-mesh UVs sample matching pixels in
	// both diffuse and bump.  Authors can dump the diffuse atlas via
	// "r_imageexport models/<name>.mdl#0" to use as a paint reference.
	{
		char stripped[MAX_QPATH], normname[MAX_QPATH];
		COM_StripExtension(mod->name, stripped, sizeof(stripped));
		Q_snprintfz(normname, sizeof(normname), "%s_norm", stripped);
		texid_t normtex = R_LoadHiResTexture(normname, NULL, 0);
		if (normtex != r_nulltex)
		{
			for (i = 0; i < texheader->numtextures; i++)
				shaders[i].defaulttex.bump = normtex;
		}
	}

	model->numskinrefs = texheader->skinrefs;
	model->numskingroups = texheader->skingroups;
	model->skinref = ZG_Malloc(&mod->memgroup, model->numskinrefs*model->numskingroups*sizeof(*model->skinref));
	memcpy(model->skinref, (short *) ((qbyte *) texheader + texheader->skins), model->numskinrefs*model->numskingroups*sizeof(*model->skinref));
#endif

	if (texmem)
		Z_Free(texmem);

	//nettest: r_texdiag also covers studio skins, because the world-texture half of it could
	//not see the thing that actually goes wrong on models.  R_HL_BuildFrame builds texcoords
	//as (x + s)/bound->width and (y + t)/bound->height, so a model draws at the WRONG PART of
	//its own skin whenever the bound image's dimensions are not the source dimensions the
	//studio texcoords were authored against, or whenever x/y still describe an atlas slot the
	//image is no longer inside.  Both are invisible from the outside - they look like
	//"the transparent bits are in the wrong place" - so print the four numbers that decide it.
	//...but only on a build that HAS a renderer.  tex[], model->shaders and
	//r_texdiag itself all live inside the #ifndef SERVERONLY above, so this
	//block broke the dedicated-server link outright ("'tex' undeclared") - it
	//just was not noticed, because nothing had rebuilt the sv target since.
#ifndef SERVERONLY
	if (r_texdiag.ival)
	{
		int t;
		for (t = 0; t < texheader->numtextures; t++)
		{
			texid_t bound = model->shaders[t].defaulttex.base;
			int bw = bound?(int)bound->width:0, bh = bound?(int)bound->height:0;
			//bw==0 just means the upload has not finished yet, which is not a mismatch.
			qboolean bad = (bw && bh && (bw != model->shaders[t].w || bh != model->shaders[t].h));
			Con_Printf("[texdiag] %s : %-20s flags=0x%04x src=%dx%d uvbase=%d,%d uvsize=%dx%d bound=%dx%d%s shader=%s\n",
				mod->name, tex[t].name, tex[t].flags,
				tex[t].w, tex[t].h,
				model->shaders[t].x, model->shaders[t].y,
				model->shaders[t].w, model->shaders[t].h,
				bw, bh,
				bad?"  <<< UV MISMATCH":"",
				model->shaders[t].name);
		}
	}
#endif

	mod->funcs.NativeContents = HLMDL_Contents;
	mod->funcs.NativeTrace = HLMDL_Trace;
	mod->type = mod_halflife;
	mod->numframes = model->header->numseq;
	mod->meshinfo = model;

#ifndef SERVERONLY
	model->numgeomsets = model->header->numbodyparts;
	model->geomset = ZG_Malloc(&mod->memgroup, sizeof(*model->geomset) * model->numgeomsets);
	HLMDL_PrepareVerticies(mod, model);
	//FIXME: No VBOs used.
#endif
	return true;
}

#ifdef HLSERVER
void *Mod_GetHalfLifeModelData(model_t *mod)
{
	hlmodelcache_t *mc;
	if (!mod || mod->type != mod_halflife)
		return NULL;	//halflife models only, please

	mc = Mod_Extradata(mod);
	return (void*)mc->header;
}
#endif

int HLMDL_FrameForName(model_t *mod, const char *name)
{
	int i;
	hlmdl_header_t *h;
	hlmdl_sequencelist_t *seqs;
	hlmodel_t *mc;
	if (!mod || mod->type != mod_halflife)
		return -1;	//halflife models only, please

	mc = Mod_Extradata(mod);

	h = mc->header;
	seqs = (hlmdl_sequencelist_t*)((char*)h+h->seqindex);

	for (i = 0; i < h->numseq; i++)
	{
		if (!strcmp(seqs[i].name, name))
			return i;
	}
	return -1;
}

int HLMDL_FrameForAction(model_t *mod, int actionid)
{
	int i;
	hlmdl_header_t *h;
	hlmdl_sequencelist_t *seqs;
	hlmodel_t *mc;
	int weight = 0;
	if (!mod || mod->type != mod_halflife)
		return -1;	//halflife models only, please

	mc = Mod_Extradata(mod);

	h = mc->header;
	seqs = (hlmdl_sequencelist_t*)((char*)h+h->seqindex);

	//figure out the total weight.
	for (i = 0; i < h->numseq; i++)
		if (seqs[i].action == actionid)
			weight += seqs[i].actionweight;
	//pick a random number between 0 and the total weight...
	weight *= frandom();
	//now figure out which sequence that gives us.
	for (i = 0; i < h->numseq; i++)
		if (seqs[i].action == actionid)
		{
			if (weight <= seqs[i].actionweight)
				return i;
			weight -= seqs[i].actionweight;
		}
	return -1;	//failed...
}

qboolean HLMDL_GetModelEvent(model_t *model, int animation, int eventidx, float *timestamp, int *eventcode, char **eventdata)
{
	hlmodel_t *mc = Mod_Extradata(model);
	hlmdl_header_t *h = mc->header;
	hlmdl_event_t *ev;
	hlmdl_sequencelist_t *seq = animation + (hlmdl_sequencelist_t*)((char*)h+h->seqindex);
	if (animation < 0 || animation >= h->numseq || eventidx < 0 || eventidx >= seq->num_events)
		return false;
	ev = eventidx + (hlmdl_event_t*)((char*)h+seq->ofs_events);
	*timestamp = ev->pose / seq->timing;
	*eventcode = ev->code;
	*eventdata = ev->data;
	return true;
}

int HLMDL_BoneForName(model_t *mod, const char *name)
{
	int i;
	hlmdl_header_t *h;
	hlmdl_bone_t *bones;
	hlmodel_t *mc;
	if (!mod || mod->type != mod_halflife)
		return -1;	//halflife models only, please

	mc = Mod_Extradata(mod);

	h = mc->header;
	bones = (hlmdl_bone_t*)((char*)h+h->boneindex);

	for (i = 0; i < h->numbones; i++)
	{
		if (!strcmp(bones[i].name, name))
			return i+1;
	}

	//FIXME: hlmdl has tags as well as bones.
	return 0;
}

/*
 =======================================================================================================================
	HL_CalculateBones - calculate bone positions - quaternion+vector in one function
 =======================================================================================================================
 */
void HL_CalculateBones
(
	int				frame,
	vec4_t			adjust,
	hlmdl_bone_t	*bone,
	hlmdl_anim_t	*animation,
	float			*organg
)
{
	int		i;

	/* For each vector */
	for(i = 0; i < 6; i++)
	{
		organg[i] = bone->value[i];	/* Take the bone value */

		if(animation->offset[i] != 0)
		{
			/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/
			int					tempframe;
			hlmdl_animvalue_t	*animvalue = (hlmdl_animvalue_t *) ((qbyte *) animation + animation->offset[i]);
			/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/

			/* find values including the required frame */
			tempframe = frame;
			while(animvalue->num.total <= tempframe)
			{
				tempframe -= animvalue->num.total;
				animvalue += animvalue->num.valid + 1;
			}
			if (tempframe >= animvalue->num.valid)
				tempframe = animvalue->num.valid;
			else
				tempframe += 1;

			organg[i] += animvalue[tempframe].value * bone->scale[i];
		}

		if(bone->bonecontroller[i] != -1)
		{	/* Add the programmable offset. */
			organg[i] += adjust[bone->bonecontroller[i]];
		}
	}
}

/*
 =======================================================================================================================
	HL_CalcBoneAdj - Calculate the adjustment values for the programmable controllers
 =======================================================================================================================
 */
void HL_CalcBoneAdj(hlmodel_t *model)
{
	/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/
	int						i;
	float					value;
	hlmdl_bonecontroller_t	*control = (hlmdl_bonecontroller_t *)
									  ((qbyte *) model->header + model->header->controllerindex);
	/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/

	for(i = 0; i < model->header->numcontrollers; i++)
	{
		/*~~~~~~~~~~~~~~~~~~~~~*/
		int j = control[i].index;
		/*~~~~~~~~~~~~~~~~~~~~~*/

		if(control[i].type & 0x8000)
		{	//wraps normally
			//NOT blended, and this is the case Patch 125's "never interpolate"
			//note was really about: a wrapping controller stepping 179 -> -179
			//has moved two degrees, and lerping the numbers would sweep it the
			//long way round through zero.  Take the newest and be done.
			value = model->controller[j];// + control[i].start;
		}
		else
		{
//			value = (model->controller[j]+1)*0.5;	//shifted to give a valid range between -1 and 1, with 0 being mid-range.
//			if(value < 0)
//				value = 0;
//			else if(value > 1.0)
//				value = 1.0;
//			value = (1.0 - value) * control[i].start + value * control[i].end;

			//nettest Patch 126: BOUNDED controllers blend.  These are clamped to
			//the model's own start..end a few lines down, so there is no wrap to
			//go the wrong way round - every one this mod drives (head yaw
			//-60..60, jaw 0..45) lives here.  Without the blend a server-driven
			//head moved in discrete steps at the AI think rate while the body
			//carrying it interpolated smoothly, which is what "their head
			//movement isn't smooth" describes.
			value = model->controller_old[j]
			      + (model->controller[j] - model->controller_old[j]) * model->controllerfrac;

			//THE JAW, index 4 by GoldSrc convention, driven by how loud the
			//sample being spoken is at its current playback offset rather than by
			//anything the game code decides.  That is the whole point: HL's mouth
			//is a property of the AUDIO, which is why no QC-side wobble ever
			//matched it.  Scaled into this model's own range so a scientist
			//(0..20) and a barney (0..45) both open by the right amount.
			if (j == 4 && model->mouthopen > 0)
				value = control[i].start
				      + (control[i].end - control[i].start) * model->mouthopen;

			if (value < control[i].start)
				value = control[i].start;
			if (value > control[i].end)
				value = control[i].end;
		}

		/* Rotational controllers need their values converted */
		if(control[i].type >= 0x0008 && control[i].type <= 0x0020)
			model->adjust[i] = M_PI * value / 180;
		else
			model->adjust[i] = value;
	}
}

/*
 =======================================================================================================================
	HL_SetupBones - determine where vertex should be using bone movements
 =======================================================================================================================
 */
void QuaternionSlerp( const vec4_t p, vec4_t q, float t, vec4_t qt );
void HL_SetupBones(hlmodel_t *model, int seqnum, int firstbone, int lastbone, float subblendfrac1, float subblendfrac2, float frametime, float *matrix)
{
	/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/
	int						i, j;
	vec3_t					organg1[2];
	vec3_t					organg2[2];
	vec3_t					organgb[2];
	vec4_t					quat1, quat2;

	int frame1, frame2;

	hlmdl_sequencelist_t	*sequence = (hlmdl_sequencelist_t *) ((qbyte *) model->header + model->header->seqindex) +
										 ((unsigned int)seqnum>=model->header->numseq?0:seqnum);
	hlmdl_sequencedata_t	*sequencedata = (hlmdl_sequencedata_t *)
										 ((qbyte *) model->header + model->header->seqgroups) +
										 sequence->seqindex;
	hlmdl_anim_t			*animation;
	/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/

	matrix += firstbone*12;

	if (sequencedata->name[32])
	{
		size_t fz;
		if (sequence->seqindex >= MAX_ANIM_GROUPS)
		{
			Sys_Error("Too many animation sequence cache groups\n");
			return;
		}
		if (!model->animcache[sequence->seqindex])
			model->animcache[sequence->seqindex] = FS_LoadMallocGroupFile(model->memgroup, sequencedata->name+32, &fz, true);
		if (!model->animcache[sequence->seqindex] || model->animcache[sequence->seqindex]->magic != (('I'<<0)|('D'<<8)|('S'<<16)|('Q'<<24)) || model->animcache[sequence->seqindex]->version != 10)
		{
			Sys_Error("Unable to load %s\n", sequencedata->name+32);
			return;
		}
		animation = (hlmdl_anim_t *)((qbyte*)model->animcache[sequence->seqindex] + sequence->index);
	}
	else
		animation = (hlmdl_anim_t *) ((qbyte *) model->header + sequencedata->data + sequence->index);

	frametime *= sequence->timing;
	if (frametime < 0)
		frametime = 0;

	frame1 = (int)frametime;
	frametime -= frame1;
	frame2 = frame1+1;

	if (!sequence->numframes)
		return;
	//halflife seems to dupe the last frame in looping animations, so don't use it.
	if(frame1 >= sequence->numframes)
	{
		if (sequence->loop)
			frame1 %= sequence->numframes;
		else
			frame1 = sequence->numframes-1;
	}
	if(frame2 >= sequence->numframes)
	{
		if (sequence->loop)
			frame2 %= sequence->numframes;
		else
			frame2 = sequence->numframes-1;
	}

	if (frame2 < frame1)
	{
		i = frame2;
		frame2 = frame1;
		frame1 = i;
		frametime = 1-frametime;
	}

	if (lastbone > model->header->numbones)
		lastbone = model->header->numbones;



	HL_CalcBoneAdj(model);	/* Deal with programmable controllers */

	/*FIXME:this is useless*/
	/*
	if(sequence->motiontype & 0x0001)
		positions[sequence->motionbone][0] = 0.0;
	if(sequence->motiontype & 0x0002)
		positions[sequence->motionbone][1] = 0.0;
	if(sequence->motiontype & 0x0004)
		positions[sequence->motionbone][2] = 0.0;
		*/

	/*
	this is hellish.
	a hl model blends:
		4 controllers (on a player, it seems each one of them twists a separate bone in the chest)
		a mouth (not used on players)
		its a sequence (to be smooth we need to blend between two frames in the sequence)
		up to four source animations (ironically used to pitch up/down)
		alternate sequence (walking+firing)
		frame2 (quake expectations.)

		this is madness, quite frankly.

		luckily...
		controllers and mouth control the entire thing. they should be interpolated outside, and have no affect on blending here
		alternate sequences replace. we can just call this function twice (so long as bone ranges are incremental).
		autoanimating sequence is handled inside HL_CalculateBones (sequences are weird and it has to be handled there anyway)

		this means we only have sources and alternate frames left to cope with.

		FIXME: we don't handle frame2.
	*/

	if (sequence->hasblendseq>1)
	{
		int bf0, bf1;
		unsigned int bweights;
		struct
		{
			int frame;
			float weight;
			hlmdl_anim_t *anim;
		} blend[8];
		//right, so, this stuff is annoying.
		//we have two different blend factors.
		//we have up to 9 blend weights. figure out which frames are what
		switch(sequence->hasblendseq)
		{
		case 0:	//erk?
			return;
		case 1: //no blending.
			bf0 = bf1 = 1;
			break;
		default:
		case 2: //mix(0, 1, weight0)
		case 3: //mix(0, 1, 2, weight0);
		case 8: //weight0 only...
			bf0 = sequence->hasblendseq;
			bf1 = 1;
			break;
		case 4: //mix(mix(0, 1, weight0), mix(2, 3, weight0), weight1)
			bf0 = bf1 = 2;
			break;
		//case 6: //???
		//	bf[0] = 3; bf[1] = 2;
		//	break;
		case 9: //mix(mix(0, 1, 2, weight0), mix(2, 3, 4, weight0), mix(5, 6, 7, weight0), weight1)
			bf0 = bf1 = 3;
			break;
		}

		subblendfrac1 = (subblendfrac1+1)/2;
		subblendfrac2 = (subblendfrac2+1)/2;
		bweights = 0;
		if (bf0 > 1)
		{
			float frac = (bf0-1) * bound(0, subblendfrac1, 1);
			int f1 = bound(0, frac, bf0-1);
			int f2 = bound(0, f1+1, bf0-1);
			frac = (frac-f1);
			frac = bound(0, frac, 1);
			if (bf1 > 1)
			{
				float frac2 = (bf1-1) * bound(0, subblendfrac2, 1);
				int a1 = bound(0, frac2, bf1-1);
				int a2 = bound(0, a1+1, bf1-1);
				frac2 = (frac2-a1);
				frac2 = bound(0, frac2, 1);

				if (frac2)
				{
					if (frac)
					{
						blend[bweights].frame = frame1;
						blend[bweights].anim = animation + model->header->numbones * (f2 + a2*bf0);
						blend[bweights++].weight = frac*frac2;
					}
					if (1-frac)
					{
						blend[bweights].frame = frame1;
						blend[bweights].anim = animation + model->header->numbones * (f1 + a2*bf0);
						blend[bweights++].weight = (1-frac)*frac2;
					}
				}

				if (1-frac2)
				{
					if (frac)
					{
						blend[bweights].frame = frame1;
						blend[bweights].anim = animation + model->header->numbones * (f2 + a1*bf0);
						blend[bweights++].weight = frac*(1-frac2);
					}
					if (1-frac)
					{
						blend[bweights].frame = frame1;
						blend[bweights].anim = animation + model->header->numbones * (f1 + a1*bf0);
						blend[bweights++].weight = (1-frac)*(1-frac2);
					}
				}
			}
			else
			{
				if (frac)
				{
					blend[bweights].frame = frame1;
					blend[bweights].anim = animation + model->header->numbones * f1;
					blend[bweights++].weight = frac;
				}
				if (1-frac)
				{
					blend[bweights].frame = frame1;
					blend[bweights].anim = animation + model->header->numbones * f2;
					blend[bweights++].weight = 1-frac;
				}
			}
		}
		else
		{
			blend[bweights].frame = frame1;
			blend[bweights].anim = animation;
			blend[bweights++].weight = 1;
		}
		if (frame1 != frame2)
		{
			//bweights can be 0-4 here..
			for (i = 0; i < bweights; i++)
			{
				blend[bweights+i].frame = frame2;
				blend[bweights+i].anim = blend[i].anim;
				blend[bweights+i].weight = blend[i].weight;

				blend[i].weight *= 1-frametime;
				blend[bweights+i].weight *= frametime;
			}
			bweights *= 2;
		}

		for(i = firstbone; i < lastbone; i++, matrix+=12)
		{
			vec3_t t;
			float len;

			HL_CalculateBones(blend[0].frame, model->adjust, model->bones + i, blend[0].anim + i, organgb[0]);
			QuaternionGLAngle(organgb[1], quat2);
			Vector4Scale(quat2, blend[0].weight, quat1);
			VectorScale(organgb[0], blend[0].weight, t);

			for (j = 1; j < bweights; j++)
			{
				HL_CalculateBones(blend[j].frame, model->adjust, model->bones + i, blend[j].anim + i, organgb[0]);
				QuaternionGLAngle(organgb[1], quat2);
				if (DotProduct4(quat2, quat1) < 0)	//negative quats are annoying
					Vector4MA(quat1, -blend[j].weight, quat2, quat1);
				else
					Vector4MA(quat1, blend[j].weight, quat2, quat1);
				VectorMA(t, blend[j].weight, organgb[0], t);
			}

			//we were lame and didn't use slerp. boo hiss. now we need to normalise the things and hope we didn't hit any singularities
			len = sqrt(DotProduct4(quat1,quat1));
			if (len && len != 1)
			{
				len = 1/len;
				quat1[0] *= len;
				quat1[1] *= len;
				quat1[2] *= len;
				quat1[3] *= len;
			}

			QuaternionGLMatrix(quat1[0], quat1[1], quat1[2], quat1[3], (vec4_t*)matrix);
			matrix[0*4+3] = t[0];
			matrix[1*4+3] = t[1];
			matrix[2*4+3] = t[2];
		}
	}
	else
	{
		for(i = firstbone; i < lastbone; i++, matrix+=12)
		{
			HL_CalculateBones(frame1, model->adjust, model->bones + i, animation + i, organg1[0]);
			QuaternionGLAngle(organg1[1], quat1);	/* A quaternion */
			if (frame1 != frame2)
			{
				HL_CalculateBones(frame2, model->adjust, model->bones + i, animation + i, organg2[0]);
				QuaternionGLAngle(organg2[1], quat2);	/* A quaternion */

				//lerp the quats properly rather than poorly lerping eular angles.
				QuaternionSlerp(quat1, quat2, frametime, quat1);
				VectorInterpolate(organg1[0], frametime, organg2[0], organg1[0]);
			}

			//figure out the relative bone matrix.
			//we probably ought to keep them as quats or something.
			QuaternionGLMatrix(quat1[0], quat1[1], quat1[2], quat1[3], (vec4_t*)matrix);
			matrix[0*4+3] = organg1[0][0];
			matrix[1*4+3] = organg1[0][1];
			matrix[2*4+3] = organg1[0][2];
		}
	}
}

int HLMDL_GetNumBones(model_t *mod, qboolean tags)
{
	hlmodel_t *mc;
	if (!mod || mod->type != mod_halflife)
		return -1;	//halflife models only, please

	mc = Mod_Extradata(mod);
	if (tags)
		return mc->header->numbones + mc->header->num_attachments;
	return mc->header->numbones;
}

int HLMDL_GetBoneParent(model_t *mod, int bonenum)
{
	hlmodel_t *model = Mod_Extradata(mod);

	if (bonenum >= 0 && bonenum < model->header->numbones)
		return model->bones[bonenum].parent;
	bonenum -= model->header->numbones;
	if (bonenum >= 0 && bonenum < model->header->num_attachments)
	{
		hlmdl_attachment_t *attachments = bonenum+(hlmdl_attachment_t*)((char*)model->header + model->header->ofs_attachments);
		return attachments->bone;
	}
	return -1;
}

const char *HLMDL_GetBoneName(model_t *mod, int bonenum)
{
	hlmodel_t *model = Mod_Extradata(mod);

	if (bonenum >= 0 && bonenum < model->header->numbones)
		return model->bones[bonenum].name;
	bonenum -= model->header->numbones;
	if (bonenum >= 0 && bonenum < model->header->num_attachments)
	{
		hlmdl_attachment_t *attachments = bonenum+(hlmdl_attachment_t*)((char*)model->header + model->header->ofs_attachments);
		if (*attachments->name)
			return attachments->name;
		return "Unnamed Attachment";
	}
	return NULL;
}

int HLMDL_GetAttachment(model_t *mod, int tagnum, float *resultmatrix)
{
	hlmodel_t *model = Mod_Extradata(mod);
	if (tagnum >= 0 && tagnum < model->header->num_attachments)
	{
		hlmdl_attachment_t *attachments = tagnum+(hlmdl_attachment_t*)((char*)model->header + model->header->ofs_attachments);
		resultmatrix[3] = attachments->org[0];
		resultmatrix[7] = attachments->org[1];
		resultmatrix[11] = attachments->org[2];
		return attachments->bone;
	}
	return -1;
}

//nettest Patch 126: cross-fade between two SEQUENCES.
//
//gl_hlmdl.c has carried "FIXME: we don't handle frame2" since forever, and the
//consequence is the reported one: Half-Life models never blend between
//animations.  HL_SetupBones interpolates beautifully between two FRAMES inside a
//sequence, and between the sub-animations of a blended sequence, but a change of
//sequence - idle to walk, walk to attack - snaps the whole skeleton in one tick.
//
//Everything needed was already being computed and thrown away: cl_ents.c fills
//frame[1] with the previous sequence and lerpweight[0] with how far we are into
//the new one (over at most cl_lerp_maxinterval, which is exactly the right
//duration for a cross-fade), and HLMDL_GetBoneData_Internal read frame[0] only.
//
//The blend is elementwise on the bone matrices, then re-orthonormalised.  That is
//not slerp, and for a 0.1s cross-fade between two poses the difference is not
//visible - it is also precisely what the weighted-blend path in HL_SetupBones
//already does ("we were lame and didn't use slerp. boo hiss. now we need to
//normalise the things"), so it is the house style here rather than a shortcut
//invented for this.
//
//nettest Patch 130: DEFAULT ON.  This landed defaulted off because it could not
//be verified without eyes on it; it has now been played, and "can the animations
//be smoothed between?" is the report that turns it on.
cvar_t r_hlmdl_seqblend = CVARFD("r_hlmdl_seqblend", "1", CVAR_ARCHIVE,
	"Cross-fade between animation sequences on Half-Life models instead of snapping. 0 = off (stock GoldSrc behaviour).");

//nettest: see the long note at the Image_GetTexture call in the skin-atlas
//builder.  A Half-Life model's skins share one atlas page, and a mip level
//averages across the slot boundaries no matter what the texcoords say, so small
//skins take on their neighbours' colour at distance.
cvar_t r_hlmdl_atlasmips = CVARFD("r_hlmdl_atlasmips", "0", CVAR_ARCHIVE|CVAR_RENDERERLATCH,
	"Generate mipmaps for the shared Half-Life model skin atlas. 0 (default) trades aliasing on distant models for an end to skins bleeding into each other - a mip level averages a box wider than the one-texel gutter between slots, so a small skin picks up its neighbours' colour and reads as a stretched or smeared face. 1 restores mipmapping, which is also the A/B test for whether an artefact is this. Requires a map reload / vid_restart.");

//nettest Patch 130: the fade gets its OWN clock.
//
//It used to reuse lerpweight[0], which is frametime[0]/framelerpdeltatime - and
//framelerpdeltatime is "how long the PREVIOUS sequence happened to be playing
//for", clamped to cl_lerp_maxinterval (cl_ents.c:4362-4364).  That is the right
//number for positional interpolation and the wrong one here, twice over: a
//monster that has been idling for ten seconds fades over the full 0.3s clamp,
//while one whose schedule churned two frames ago fades over 0.03s and still
//snaps.  The fade duration should depend on nothing but the fade.
//
//frametime[0] is already exactly "seconds since this sequence started"
//(cl_ents.c:4252), so the weight is that over a fixed time and needs no new
//plumbing.  0.12s is GoldSrc-ish: long enough to kill the snap on idle->walk,
//short enough that the first frames of an attack are still readable, which
//matters because the attack animation IS the tell the player reacts to.
cvar_t r_hlmdl_seqblend_time = CVARFD("r_hlmdl_seqblend_time", "0.12", CVAR_ARCHIVE,
	"Seconds to cross-fade over when a Half-Life model changes animation sequence.");

//Gram-Schmidt the 3x3 part back into a rotation.  A per-element blend of two
//rotations is a valid rotation only after this; skipping it makes limbs stretch
//during the fade, which is much more obvious than any slerp-vs-nlerp difference.
static void HL_ReOrthonormalise(float *m)
{
	vec3_t x, y, z;
	float len;

	VectorSet(x, m[0], m[4], m[8]);
	VectorSet(y, m[1], m[5], m[9]);

	len = VectorLength(x);
	if (len < 0.0001)
		return;			//degenerate; leave it rather than produce NaNs
	VectorScale(x, 1/len, x);

	//y perpendicular to x
	VectorMA(y, -DotProduct(y, x), x, y);
	len = VectorLength(y);
	if (len < 0.0001)
		return;
	VectorScale(y, 1/len, y);

	CrossProduct(x, y, z);

	m[0] = x[0]; m[4] = x[1]; m[8]  = x[2];
	m[1] = y[0]; m[5] = y[1]; m[9]  = y[2];
	m[2] = z[0]; m[6] = z[1]; m[10] = z[2];
}

static int HLMDL_GetBoneData_Internal(hlmodel_t *model, int firstbone, int lastbone, const framestate_t *fstate, float *result)
{
	int b, cbone, bgroup;

	for (b = 0; b < MAX_BONE_CONTROLLERS; b++)
	{
		model->controller[b] = fstate->bonecontrols[b];
		model->controller_old[b] = fstate->bonecontrols_old[b];
	}
	model->controllerfrac = fstate->bonecontrol_lerpfrac;
	model->mouthopen = fstate->mouthopen;
	for (cbone = 0, bgroup = 0; bgroup < FS_COUNT; bgroup++)
	{
		lastbone = fstate->g[bgroup].endbone;
		if (bgroup == FS_COUNT-1)
			lastbone = model->header->numbones;
		if (cbone >= lastbone)
			continue;
		HL_SetupBones(model, fstate->g[bgroup].frame[0] & ~0x8000, cbone, lastbone, fstate->g[bgroup].subblendfrac, fstate->g[bgroup].subblend2frac, fstate->g[bgroup].frametime[0], result);	/* Setup the bones */

		if (r_hlmdl_seqblend.ival)
		{
			int newseq = fstate->g[bgroup].frame[0] & ~0x8000;
			int oldseq = fstate->g[bgroup].frame[1] & ~0x8000;
			//0 = old pose, 1 = new.  Its own clock - see the cvar comment.
			float bt = r_hlmdl_seqblend_time.value;
			//nettest Patch 155: seqtime, not frametime[0].  These were the same
			//number until the playback rate became networkable; they are not any
			//more.  A sequence played at 2x would fade in half the intended time,
			//and a REVERSED one starts with frametime[0] == the sequence duration,
			//so w would already exceed 1 on the very first frame and every
			//reversed transition would snap - the precise artefact that reverse
			//playback exists to remove.  seqtime is wall-clock since the sequence
			//changed, which is what a cross-fade actually wants.
			float w = (bt > 0) ? (fstate->g[bgroup].seqtime / bt) : 1;
			if (w < 0)
				w = 0;
			else if (w > 1)
				w = 1;

			//Only while the two genuinely differ AND the fade is in progress.  The
			//steady state - same sequence, or w already 1 - costs one comparison
			//and never touches the second pose, which is what keeps this off the
			//bill for the overwhelming majority of frames.
			if (oldseq != newseq && w > 0.001 && w < 0.999)
			{
				float scratch[MAX_BONES*12];
				int nb = lastbone;
				if (nb > MAX_BONES)
					nb = MAX_BONES;
				if (cbone < nb)
				{
					int i, k;
					float iw = 1 - w;
					HL_SetupBones(model, oldseq, cbone, nb, fstate->g[bgroup].subblendfrac, fstate->g[bgroup].subblend2frac, fstate->g[bgroup].frametime[1], scratch);
					for (i = cbone; i < nb; i++)
					{
						float *dst = result  + i*12;
						float *src = scratch + i*12;
						for (k = 0; k < 12; k++)
							dst[k] = src[k]*iw + dst[k]*w;
						HL_ReOrthonormalise(dst);
					}
				}
			}
		}

		cbone = lastbone;
	}
	return cbone;
}
int HLMDL_GetBoneData(model_t *mod, int firstbone, int lastbone, const framestate_t *fstate, float *result)
{
	return HLMDL_GetBoneData_Internal(Mod_Extradata(mod), firstbone, lastbone, fstate, result);
}

const char *HLMDL_FrameNameForNum(model_t *mod, int surfaceidx, int seqnum)
{
	hlmodel_t *model = Mod_Extradata(mod);
	hlmdl_sequencelist_t	*sequence = (hlmdl_sequencelist_t *) ((qbyte *) model->header + model->header->seqindex) +
										 ((unsigned int)seqnum>=model->header->numseq?0:seqnum);
	return sequence->name;
}
qboolean HLMDL_FrameInfoForNum(model_t *mod, int surfaceidx, int seqnum, char **name, int *numframes, float *duration, qboolean *loop, int *act)
{
	hlmodel_t *model = Mod_Extradata(mod);
	hlmdl_sequencelist_t	*sequence = (hlmdl_sequencelist_t *) ((qbyte *) model->header + model->header->seqindex) +
										 ((unsigned int)seqnum>=model->header->numseq?0:seqnum);

	*name = sequence->name;
	*numframes = sequence->numframes;
	*duration = (sequence->numframes-1)/sequence->timing;
	*loop = sequence->loop;
	*act = sequence->action;
	return true;
}



qboolean HLMDL_Trace		(model_t *model, int hulloverride, const framestate_t *framestate, const vec3_t axis[3], const vec3_t p1, const vec3_t p2, const vec3_t mins, const vec3_t maxs, qboolean capsule, unsigned int against, struct trace_s *trace)
{
	hlmodel_t *hm = Mod_Extradata(model);
	float *relbones;
	float calcrelbones[MAX_BONES*12];
	int bonecount;
	int b, i;
	vec3_t norm, p1l, p2l;
	float inverse[12];
	hlmdl_hitbox_t *hitbox = (hlmdl_hitbox_t*)((char*)hm->header+hm->header->ofs_hitboxes);
	float dist, d1, d2, f, enterfrac, enterdist, exitfrac;
	qboolean startout, endout;
	int enterplane;

	memset (trace, 0, sizeof(trace_t));
	trace->fraction = trace->truefraction = 1;
	if (!(against & FTECONTENTS_BODY) || !framestate)
		return false;

	if (framestate->bonestate && framestate->skeltype == SKEL_ABSOLUTE)
	{
		relbones = framestate->bonestate;
		bonecount = framestate->bonecount;
		if (axis)
		{
			for (b = 0; b < bonecount; b++)
				R_ConcatTransformsAxis(axis, (void*)(relbones+b*12), transform_matrix[b]);
		}
		else
			memcpy(transform_matrix, relbones, bonecount * 12 * sizeof(float));
	}
	else
	{
		//get relative bones from th emodel.
		if (framestate->bonestate)
		{
			relbones = framestate->bonestate;
			bonecount = framestate->bonecount;
		}
		else
		{
			relbones = calcrelbones;
			bonecount = HLMDL_GetBoneData(model, 0, MAX_BONES, framestate, calcrelbones);
		}

		//convert relative to absolutes
		for (b = 0; b < bonecount; b++)
		{
			/* If we have a parent, take the addition. Otherwise just copy the values */
			if(hm->bones[b].parent>=0)
				R_ConcatTransforms((void*)transform_matrix[hm->bones[b].parent], (void*)(relbones+b*12), transform_matrix[b]);
			else if (axis)
				R_ConcatTransformsAxis(axis, (void*)(relbones+b*12), transform_matrix[b]);
			else
				memcpy(transform_matrix[b], relbones+b*12, 12 * sizeof(float));
		}
	}

	for (b = 0; b < hm->header->num_hitboxes; b++, hitbox++)
	{
		startout = false;
		endout = false;
		enterplane = 0;
		enterfrac = -1;
		exitfrac = 10;
		enterdist = 0;

		//fixme: would be nice to check if there's a possible collision a bit faster, without needing to do lots of excess maths.

		//transform start+end into the bbox, so everything is axial and simple.
		Matrix3x4_Invert_Simple((void*)transform_matrix[hitbox->bone], inverse);
		Matrix3x4_RM_Transform3(inverse, p1, p1l);
		Matrix3x4_RM_Transform3(inverse, p2, p2l);
		//fixme: would it be faster to just generate the plane and transform that, colliding non-axially? would probably be better for sized impactors.

		//clip against the 6 axial faces
		for (i = 0; i < 6; i++)
		{
			if (i < 3)
			{	//normal>0
				dist = hitbox->maxs[i] - mins[i];
				d1 = p1l[i] - dist;
				d2 = p2l[i] - dist;
			}
			else
			{//normal<0
				dist = maxs[i-3] - hitbox->mins[i-3];
				d1 = -p1l[i-3] - dist;
				d2 = -p2l[i-3] - dist;
			}
			//FIXME: if the trace has size, we should insert 6 extra planes for the shape of the impactor
			//FIXME: capsules

			if (d1 >= 0)
				startout = true;
			if (d2 > 0)
				endout = true;

			//if we're fully outside any plane, then we cannot possibly enter the brush, skip to the next one
			if (d1 > 0 && d2 >= 0)
				goto nextbrush;

			//if we're fully inside the plane, then whatever is happening is not relevent for this plane
			if (d1 < 0 && d2 <= 0)
				continue;

			f = d1 / (d1-d2);
			if (d1 > d2)
			{
				//entered the brush. favour the furthest fraction to avoid extended edges (yay for convex shapes)
				if (enterfrac < f)
				{
					enterfrac = f;
					enterplane = i;
					enterdist = dist;
				}
			}
			else
			{
				//left the brush, favour the nearest plane (smallest frac)
				if (exitfrac > f)
				{
					exitfrac = f;
				}
			}
		}

		if (!startout)
		{
			trace->startsolid = true;
			if (!endout)
				trace->allsolid = true;
			trace->contents = FTECONTENTS_BODY;

			trace->brush_face = 0;
			trace->bone_id = hitbox->bone+1;
			trace->brush_id = b+1;
			trace->surface_id = hitbox->body;
			break;
		}
		if (enterfrac != -1 && enterfrac < exitfrac)
		{
			//impact!
			if (enterfrac < trace->fraction)
			{
				trace->fraction = trace->truefraction = enterfrac;
				trace->plane.dist = enterdist;
				trace->contents = FTECONTENTS_BODY;

				trace->brush_face = enterplane+1;
				trace->bone_id = hitbox->bone+1;
				trace->brush_id = b+1;
				trace->surface_id = hitbox->body;
			}
		}
nextbrush:
		;
	}

	if (trace->brush_face)
	{
		VectorClear(norm);
		if (trace->brush_face < 4)
			norm[trace->brush_face-1] = 1;
		else
			norm[trace->brush_face-4] = -1;
		Matrix3x4_RM_Transform3x3((void*)transform_matrix[trace->bone_id-1], norm, trace->plane.normal);
	}
	else
		VectorClear(trace->plane.normal);
	VectorInterpolate(p1, trace->fraction, p2, trace->endpos);

	return trace->truefraction != 1;
}
unsigned int HLMDL_Contents	(model_t *model, int hulloverride, const framestate_t *framestate, const vec3_t axis[3], const vec3_t p, const vec3_t mins, const vec3_t maxs)
{
	trace_t tr;
	HLMDL_Trace(model, hulloverride, framestate, axis, p, p, mins, maxs, false, ~0, &tr);
	return tr.contents;
}


#ifndef SERVERONLY
static void R_HL_CacheStaticBounds(hlrendermodel_t *render)
{
	hlmodel_t *model = &render->model;
	hlmdl_header_t *header = model->header;
	hlmdl_sequencelist_t *seq = (void *)((qbyte *)header + header->seqindex);
	hlmdl_sequencedata_t *group = (void *)((qbyte *)header + header->seqgroups);
	matrix3x4 pose;
	int i, j;

	render->boundschecked = true;
	if (header->numbones != 1 || model->bones[0].parent != -1 || header->numcontrollers ||
		header->numseq != 1 || seq->numframes != 1 || seq->hasblendseq != 1 ||
		seq->seqindex != 0 || !header->unknown6 || group->name[32] || !model->mesh.numvertexes)
		return;
	for (i = 0; i < 6; i++)
		if (model->bones[0].bonecontroller[i] != -1)
			return;

	// Use the draw pose, not the Studio header/sequence box (or the unposed vertices).
	// The prepared vertex array includes every bodygroup alternative and skin UV split.
	HL_SetupBones(model, 0, 0, 1, 0, 0, 0, pose[0]);
	for (i = 0; i < model->mesh.numvertexes; i++)
	{
		const vec_t *v = model->mesh.xyz_array[i];
		vec3_t p;
		if (model->mesh.bonenums[i][0] != 0)
			return;
		VectorTransform(v, pose, p);
		for (j = 0; j < 3; j++)
		{
			// Allow for CPU/GPU differences in multiply/add ordering at the edge.
			const float *r = pose[j];
			float pad = 1e-5f * (fabsf(r[0]*v[0]) + fabsf(r[1]*v[1]) + fabsf(r[2]*v[2]) + fabsf(r[3]));
			if (!isfinite(p[j]) || !isfinite(pad))
				return;
			if (!i || p[j] - pad < render->staticmins[j])
				render->staticmins[j] = p[j] - pad;
			if (!i || p[j] + pad > render->staticmaxs[j])
				render->staticmaxs[j] = p[j] + pad;
		}
	}
	render->hasstaticbounds = true;
}

static qboolean R_HL_StaticBoundsMatchShader(const shader_t *shader)
{
	int i;
	if (!shader || shader->remapto != shader || shader->numdeforms || shader->sort == SHADER_SORT_PORTAL ||
		shader->bemoverrides[bemoverride_depthdark] || shader->bemoverrides[bemoverride_crepuscular] ||
		shader->bemoverrides[bemoverride_gbuffer] || shader->bemoverrides[bemoverride_fog] ||
		(shader->flags & (SHADER_HASPORTAL | SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASRIPPLEMAP |
		                 SHADER_SKY | SHADER_FLARE | SHADER_HASDISPLACEMENT)))
		return false;
	if (shader->prog && (!shader->prog->name || strncmp(shader->prog->name, "defaultskin", 11) ||
		(shader->prog->name[11] && shader->prog->name[11] != '#') || shader->prog->tess || shader->prog->geom))
		return false;
	for (i = 0; i < shader->numpasses; i++)
		if (shader->passes[i].prog)
			return false;
	return true;
}

static qboolean R_HL_StaticEntityPose(const entity_t *rent)
{
	int i;

	if (rent->framestate.bonestate || rent->framestate.bonecount || rent->fatness || rent->customskin || rent->forcedshader ||
		(rent->flags & (RF_WEAPONMODEL | RF_DEPTHHACK | RF_XFLIP | RF_NODEPTHTEST)) ||
		(rent->scale != 0 && rent->scale != 1) || !strcmp(rent->model->name, "progs/eyes.mdl") ||
		(qrenderer == QR_VULKAN && !ruleset_allow_larger_models.ival && rent->model->clampscale != 1))
		return false;
	for (i = 0; i < FS_COUNT; i++)
		if ((rent->framestate.g[i].frame[0] & ~0x8000) || (rent->framestate.g[i].frame[1] & ~0x8000))
			return false;

	return true;
}

qboolean R_HalfLife_CullStaticModel(const entity_t *rent)
{
	hlmodel_t *model;
	hlrendermodel_t *render;
	int i, j;

	if (!R_HL_StaticEntityPose(rent))
		return false;
	model = Mod_Extradata(rent->model);
	render = (hlrendermodel_t *)model;
	if (!render->boundschecked)
		R_HL_CacheStaticBounds(render);
	if (!render->hasstaticbounds)
		return false;

	// Use the submitted basis, including any pitch/roll convention already applied
	// by the entity producer. Test only the geometric side planes, never fog or Z.
	for (i = 0; i < min(4, r_refdef.frustum_numplanes); i++)
	{
		const mplane_t *p = &r_refdef.frustum[i];
		float front = DotProduct(rent->origin, p->normal) - p->dist;
		float magnitude = fabsf(p->dist) + fabsf(rent->origin[0]*p->normal[0]) +
			fabsf(rent->origin[1]*p->normal[1]) + fabsf(rent->origin[2]*p->normal[2]);
		for (j = 0; j < 3; j++)
		{
			float d = DotProduct(rent->axis[j], p->normal);
			front += d * (d < 0 ? render->staticmins[j] : render->staticmaxs[j]);
			magnitude += max(fabsf(render->staticmins[j]), fabsf(render->staticmaxs[j])) *
				(fabsf(rent->axis[j][0]*p->normal[0]) + fabsf(rent->axis[j][1]*p->normal[1]) +
				 fabsf(rent->axis[j][2]*p->normal[2]));
		}
		if (front < -(0.125f + 1e-5f * magnitude))
		{
			// The first draw registers the shaders; unknown or vertex-displacing
			// shaders keep the old path rather than relying on Studio mesh bounds.
			for (j = 0; j < model->numshaders; j++)
				if (!R_HL_StaticBoundsMatchShader(model->shaders[j].shader))
					return false;
			return true;
		}
	}
	return false;
}

static void R_HL_BuildFrame(hlmodel_t *model, int bodypart, int bodyidx, int meshidx, struct hlmodelshaders_s *texinfo, mesh_t *outmesh, float fatness)
{
	int v;
	int w = texinfo->defaulttex.base->width;
	int h = texinfo->defaulttex.base->height;
	vec2_t texscale = {1.0/w, 1.0/h};
	//nettest: when this skin is one slot of the SHARED atlas, its texcoords must never reach
	//the slot's outer boundary.  The old form was texbase + s*texscale == (x + s)/W, which
	//samples texel CORNERS, so s=0 lands EXACTLY on the seam - and the atlas built above packs
	//slots with NO padding between them, so the bilinear tap there is a 50/50 blend with the
	//neighbouring skin.  Severity scales with how few source texels a mesh's UVs span, which is
	//why this is per-MESH and not per-model, and why it reads as "some faces are stretched".
	//
	//Measured: pizza_ya_san1's owner_shin.mdl paints both legs and both arms from black.bmp, a
	//4x8 swatch, using only s=0..1 - packed immediately right of main.bmp (248x253).  Half of
	//every limb pixel was therefore the neighbour.  th_ep1_01's scientist.mdl has the same thing
	//on its 68x29 Sci3(Shoe) slot, where the sole's verts sit at t=0 and t=1.
	//
	//r_2d.c's pic atlas has always done this correctly - it pads each entry by a texel and uses
	//(x+0.5)/width (r_2d.c:523, 528-529, 618).  Clamping at the VERTICES is enough here: a
	//triangle's interpolated st is a convex combination of its three vertex values, so it cannot
	//leave the range they span.
	//
	//A standalone upload (chrome / DM_Base / masked, and the single-texture case) IS the whole
	//image, so leave its wrap behaviour alone or models that deliberately tile lose their tiling.
	qboolean atlased = (w != texinfo->w || h != texinfo->h);
	float smin = atlased?texinfo->x + 0.5f : -1e30f, smax = atlased?texinfo->x + texinfo->w - 0.5f : 1e30f;
	float tmin = atlased?texinfo->y + 0.5f : -1e30f, tmax = atlased?texinfo->y + texinfo->h - 0.5f : 1e30f;

	mesh_t *srcmesh = &model->geomset[bodypart].alternatives[bodyidx].submesh[meshidx];

	//copy out the indexes into the final mesh.
	memcpy(outmesh->indexes+outmesh->numindexes, srcmesh->indexes, sizeof(index_t)*srcmesh->numindexes);
	outmesh->numindexes += srcmesh->numindexes;

	if (outmesh == &model->mesh)
	{	//get the backend to do the skeletal stuff (read: glsl)
		for(v = 0; v < srcmesh->numvertexes; v++)
		{	//clamp into the slot - see the note beside texscale at the top of this function.
			float s = texinfo->x + srcmesh->lmst_array[0][v][0];
			float t = texinfo->y + srcmesh->lmst_array[0][v][1];
			srcmesh->st_array[v][0] = bound(smin, s, smax) * texscale[0];
			srcmesh->st_array[v][1] = bound(tmin, t, tmax) * texscale[1];
		}
	}
	else
	{	//backend can't handle it, apparently. do it in software.
		int fvert = srcmesh->vbofirstvert;
		vecV_t *nxyz = outmesh->xyz_array+fvert;
		vec3_t *nnorm = outmesh->normals_array+fvert;

		for(v = 0; v < srcmesh->numvertexes; v++)
		{	//clamp into the slot - see the note beside texscale at the top of this function.
			float s = texinfo->x + srcmesh->lmst_array[0][v][0];
			float t = texinfo->y + srcmesh->lmst_array[0][v][1];
			srcmesh->st_array[v][0] = bound(smin, s, smax) * texscale[0];
			srcmesh->st_array[v][1] = bound(tmin, t, tmax) * texscale[1];

			//transform to nxyz (a separate buffer from the srcmesh data)
			VectorTransform(srcmesh->xyz_array[v], (void *)transform_matrix[srcmesh->bonenums[v][0]], nxyz[v]);

			//transform to nnorm (a separate buffer from the srcmesh data)
			nnorm[v][0] = DotProduct(srcmesh->normals_array[v], transform_matrix[srcmesh->bonenums[v][0]][0]);
			nnorm[v][1] = DotProduct(srcmesh->normals_array[v], transform_matrix[srcmesh->bonenums[v][0]][1]);
			nnorm[v][2] = DotProduct(srcmesh->normals_array[v], transform_matrix[srcmesh->bonenums[v][0]][2]);

			//FIXME: svector, tvector!
		}

		if (fatness)
			for(v = 0; v < srcmesh->numvertexes; v++)
				VectorMA(nxyz[v], fatness, nnorm[v], nxyz[v]);
	}
}

#ifdef VKQUAKE
extern cvar_t vk_gpu_skinning;	//FTESurf Patch 2487
#endif
static qboolean R_HL_UseGPUBones(const batch_t *b, const hlmodel_t *model)
{
#ifdef VKQUAKE
	if (qrenderer == QR_VULKAN && !vk_gpu_skinning.ival)
		return false;
#endif
	return b->shader->prog && (b->shader->prog->supportedpermutations & PERMUTATION_SKELETAL) &&
		model->header->numbones < sh_config.max_gpu_bones && !b->ent->fatness;
}

static void R_HL_BuildMeshes(batch_t *b)
{
	entity_t *rent = b->ent;
	hlmodel_t *model = Mod_Extradata(rent->model);
	int						body, m;
	static mesh_t *mptr[1], softbonemesh;
	skinfile_t *sk = rent->customskin?Mod_LookupSkin(rent->customskin):NULL;

	//nettest Patch 131: the bodygroup, live at last.  This read a hardcoded 0
	//since the HL loader was written, so every studiomodel in the game drew its
	//DEFAULT parts regardless of what the game code asked for.  entity_t.body is
	//now filled from entity_state_t.bodygroup (networked under PEXT2_BODYGROUP)
	//and from the CSQC .body field.  The divisor arithmetic below was always
	//correct - it just had nothing to divide.
	const unsigned int entity_body = rent->body;
	int surf;

	float *bones;
	int numbones;

	if (R_HL_UseGPUBones(b, model))
	{	//okay, we can use gpu gones. yay.
		b->mesh = mptr;
		*b->mesh = &model->mesh;
	}
	else
	{
		static vecV_t nxyz_buffer[65536];
		static vec3_t nnorm_buffer[65536];
		//no gpu bone support. :(
		softbonemesh = model->mesh;
		b->mesh = mptr;
		*b->mesh = &softbonemesh;

		//this stuff will get recalculated
		softbonemesh.xyz_array = nxyz_buffer;
		softbonemesh.normals_array = nnorm_buffer;

		//don't get confused.
		softbonemesh.bonenums = NULL;
		softbonemesh.boneweights = NULL;
		softbonemesh.bones = NULL;
		softbonemesh.numbones = 0;
	}
	(*b->mesh)->numindexes = 0;

	//FIXME: cache this!
	if (rent->framestate.bonecount >= model->header->numbones)
	{	//skeletal object...
		int b;
		if (rent->framestate.skeltype == SKEL_RELATIVE)
		{
			numbones = model->header->numbones;
			for (b = 0; b < numbones; b++)
			{
				/* If we have a parent, take the addition. Otherwise just copy the values */
				if(model->bones[b].parent>=0)
				{
					R_ConcatTransforms((void*)transform_matrix[model->bones[b].parent], (void*)(rent->framestate.bonestate+b*12), transform_matrix[b]);
				}
				else
				{
					memcpy(transform_matrix[b], rent->framestate.bonestate+b*12, 12 * sizeof(float));
				}
			}
			bones = transform_matrix[0][0];
		}
		else
		{
			bones = rent->framestate.bonestate;
			numbones = rent->framestate.bonecount;
		}
	}
	else
	{	//lerp the bone data ourselves.
		float relatives[12*MAX_BONES];
		int cbone, b;
		bones = transform_matrix[0][0];
		numbones = model->header->numbones;

		cbone = HLMDL_GetBoneData_Internal(model, 0, model->header->numbones, &rent->framestate, relatives);

		//convert relative to absolutes
		for (b = 0; b < cbone; b++)
		{
			/* If we have a parent, take the addition. Otherwise just copy the values */
			if(model->bones[b].parent>=0)
			{
				R_ConcatTransforms((void*)transform_matrix[model->bones[b].parent], (void*)(relatives+b*12), transform_matrix[b]);
			}
			else
			{
				memcpy(transform_matrix[b], relatives+b*12, 12 * sizeof(float));
			}
		}
	}

	model->mesh.bones = bones;
	model->mesh.numbones = numbones;

	for (surf = 0; surf < b->meshes; surf++)
	{
		body = b->user.alias.surfrefs[surf] >> 8;
		{
			/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/
			hlmdl_bodypart_t	*bodypart = (hlmdl_bodypart_t *) ((qbyte *) model->header + model->header->bodypartindex) + body;
			int					bodyindex = ((sk && body < MAX_GEOMSETS && sk->geomset[body] >= 1)?sk->geomset[body]-1:(entity_body / bodypart->base)) % bodypart->nummodels;
			hlmdl_submodel_t	*amodel = (hlmdl_submodel_t *) ((qbyte *) model->header + bodypart->modelindex) + bodyindex;
			/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/

			/* Draw each mesh */
			m = b->user.alias.surfrefs[surf] & 0xff;
			{
				/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/
				hlmdl_mesh_t	*mesh = (hlmdl_mesh_t *) ((qbyte *) model->header + amodel->meshindex) + m;
				struct hlmodelshaders_s *texinfo;
				int skinidx = mesh->skinindex;
				/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/

				if (rent->skinnum < model->numskingroups)
					skinidx += rent->skinnum * model->numskinrefs;
				texinfo = &model->shaders[model->skinref[skinidx]];

				R_HL_BuildFrame(model, body, bodyindex, m, texinfo, *b->mesh, b->ent->fatness);
			}
		}
	}
	b->meshes = 1;
}
static void R_HL_UploadStaticBatch(hlstaticbatch_t *cached)
{
	mesh_t *mesh = &cached->mesh;
	vbo_t *vbo = &cached->vbo;
	vbobctx_t ctx;
	size_t bytes = 0;
	unsigned int i;
	struct {
		void *data;
		size_t stride;
		vboarray_t *array;
	} streams[] = {
		{mesh->xyz_array, sizeof(*mesh->xyz_array), &vbo->coord},
		{mesh->st_array, sizeof(*mesh->st_array), &vbo->texcoord},
		{mesh->lmst_array[0], sizeof(*mesh->lmst_array[0]), &vbo->lmcoord[0]},
		{mesh->normals_array, sizeof(*mesh->normals_array), &vbo->normals},
		{mesh->snormals_array, sizeof(*mesh->snormals_array), &vbo->svector},
		{mesh->tnormals_array, sizeof(*mesh->tnormals_array), &vbo->tvector},
		{mesh->bonenums, sizeof(*mesh->bonenums), &vbo->bonenums},
		{mesh->boneweights, sizeof(*mesh->boneweights), &vbo->boneweights},
		// Vulkan's static path supplies its own float white stream for an absent colour buffer.
		{qrenderer == QR_OPENGL ? mesh->colors4b_array : NULL, sizeof(*mesh->colors4b_array), &vbo->colours[0]},
	};

#ifdef GLQUAKE
	if (qrenderer == QR_OPENGL)
		GL_DeselectVAO();
#endif
	for (i = 0; i < countof(streams); i++)
		if (streams[i].data)
			bytes += streams[i].stride * mesh->numvertexes;
	BE_VBO_Begin(&ctx, bytes);
	for (i = 0; i < countof(streams); i++)
		if (streams[i].data)
			BE_VBO_Data(&ctx, streams[i].data, streams[i].stride * mesh->numvertexes, streams[i].array);
#ifdef VKQUAKE
	if (qrenderer == QR_VULKAN)
	{
		extern void VKBE_VBO_FinishForDraw(vbobctx_t *ctx, void *edata, size_t esize, vboarray_t *earray, void **vbomem, void **ebomem);
		VKBE_VBO_FinishForDraw(&ctx, mesh->indexes, sizeof(*mesh->indexes) * mesh->numindexes,
			&vbo->indicies, &vbo->vbomem, &vbo->ebomem);
	}
	else
#endif
		BE_VBO_Finish(&ctx, mesh->indexes, sizeof(*mesh->indexes) * mesh->numindexes,
			&vbo->indicies, &vbo->vbomem, &vbo->ebomem);
	vbo->colours_bytes = qrenderer == QR_OPENGL;
	vbo->vertcount = mesh->numvertexes;
	vbo->indexcount = mesh->numindexes;
	vbo->bones = mesh->bones;
	vbo->numbones = mesh->numbones;
}

static void R_HL_UseStaticBatch(hlrendermodel_t *render, batch_t *b)
{
	hlstaticbatch_t *cached;
	texid_t base = b->skin->base;
	qboolean gpubones;

	if (!R_HL_StaticBoundsMatchShader(b->shader) || !b->shader->prog || b->shader->prog->calcgens ||
		(b->shader->flags & (SHADER_NEEDSARRAYS | SHADER_HASCURRENTRENDER | SHADER_NODRAW)) ||
		b->shader->sort < SHADER_SORT_OPAQUE || b->shader->sort > SHADER_SORT_SEETHROUGH ||
		(b->flags & (BEF_FORCETRANSPARENT | BEF_FORCEADDITIVE)) ||
		!TEXLOADED(base) || !base->width || !base->height)
		return;

	gpubones = R_HL_UseGPUBones(b, &render->model);
	// For default body/skin the walker visits a fixed sequence of surfaces; a
	// batch is a consecutive run in that sequence, grouped exactly as before.
	for (cached = render->staticbatches; cached; cached = cached->next)
		if (cached->numsurfaces == b->meshes && !!cached->mesh.numbones == gpubones &&
			!memcmp(cached->surfrefs, b->user.alias.surfrefs, b->meshes * sizeof(*cached->surfrefs)))
			break;

	if (!cached)
	{
		batch_t build = *b;
		const mesh_t *src;
		mesh_t *mesh;
		unsigned int first, last;
		int i;
		zonegroup_t *group = render->model.memgroup;

#ifdef GLQUAKE
		// The GL upload API binds the element buffer on VAO 0. Desktop core does
		// not allow that; use the original streaming draw there.
		if (qrenderer == QR_OPENGL && !gl_config.gles && gl_config.glversion >= 3.2)
		{
			GLint profile = 0;
			qglGetIntegerv(GL_CONTEXT_PROFILE_MASK, &profile);
			if (profile & GL_CONTEXT_CORE_PROFILE_BIT)
				return;
		}
#endif
		// Snapshot the legacy builder rather than recomputing its pose, alpha-mask
		// UV clamping, or shader-specific CPU/GPU choice in a second implementation.
		R_HL_BuildMeshes(&build);
		src = build.mesh[0];
		if (!src->numindexes)
			return;
		first = last = src->indexes[0];
		for (i = 1; i < src->numindexes; i++)
		{
			first = min(first, src->indexes[i]);
			last = max(last, src->indexes[i]);
		}
		if (last >= (unsigned int)src->numvertexes)
			return;

		cached = ZG_Malloc(group, sizeof(*cached));
		cached->numsurfaces = b->meshes;
		memcpy(cached->surfrefs, b->user.alias.surfrefs, b->meshes * sizeof(*cached->surfrefs));
		cached->width = base->width;
		cached->height = base->height;
		mesh = &cached->mesh;
		*mesh = *src;
		mesh->numvertexes = last - first + 1;
		mesh->indexes = ZG_Malloc(group, sizeof(*mesh->indexes) * mesh->numindexes);
		for (i = 0; i < mesh->numindexes; i++)
			mesh->indexes[i] = src->indexes[i] - first;
		mesh->st_array = ZG_Malloc(group, sizeof(*mesh->st_array) * mesh->numvertexes);
		memcpy(mesh->st_array, src->st_array + first, sizeof(*mesh->st_array) * mesh->numvertexes);
		mesh->xyz_array += first;
		mesh->normals_array += first;
		mesh->lmst_array[0] += first;
		mesh->colors4b_array += first;
		if (mesh->snormals_array)
			mesh->snormals_array += first;
		if (mesh->tnormals_array)
			mesh->tnormals_array += first;
		if (gpubones)
		{
			memcpy(cached->pose, src->bones, sizeof(cached->pose));
			mesh->bones = cached->pose[0];
			mesh->bonenums += first;
			mesh->boneweights += first;
		}
		else
		{
			mesh->xyz_array = ZG_Malloc(group, sizeof(*mesh->xyz_array) * mesh->numvertexes);
			mesh->normals_array = ZG_Malloc(group, sizeof(*mesh->normals_array) * mesh->numvertexes);
			memcpy(mesh->xyz_array, src->xyz_array + first, sizeof(*mesh->xyz_array) * mesh->numvertexes);
			memcpy(mesh->normals_array, src->normals_array + first, sizeof(*mesh->normals_array) * mesh->numvertexes);
		}
		cached->meshptr = mesh;
		R_HL_UploadStaticBatch(cached);
		cached->next = render->staticbatches;
		render->staticbatches = cached;
		Con_DLPrintf(2, "Studio VBO: %s %s (%d vertices, %d indices)\n",
			b->ent->model->name, b->shader->name, mesh->numvertexes, mesh->numindexes);
	}
	else if (cached->width != base->width || cached->height != base->height)
		return; // Keep the live UV builder if the atlas image changed dimensions.

	b->mesh = &cached->meshptr;
	b->meshes = 1;
	b->vbo = &cached->vbo;
	b->buildmeshes = NULL;
}

void R_HalfLife_DestroyStaticVBOs(void *extradata)
{
	hlrendermodel_t *render = extradata;
	hlstaticbatch_t *cached = render->staticbatches;

	if (!cached || !rf || !BE_VBO_Destroy)
		return;
#ifdef GLQUAKE
	if (qrenderer == QR_OPENGL)
	{
		GL_DeselectVAO();
		GL_SelectEBO(0);
		GL_SelectVBO(0);
	}
#endif
	for (; cached; cached = cached->next)
	{
		BE_VBO_Destroy(&cached->vbo.coord, cached->vbo.vbomem);
		BE_VBO_Destroy(&cached->vbo.indicies, cached->vbo.ebomem);
	}
	render->staticbatches = NULL;
}

qboolean R_CalcModelLighting(entity_t *e, model_t *clmodel);

void R_HalfLife_TouchTextures(model_t *mod)
{
	hlmodel_t *model = Mod_Extradata(mod);
	unsigned int t;
	for (t = 0; t < model->header->numtextures; t++)
		Shader_TouchTexnums(&model->shaders[t].defaulttex);
}
static void R_HL_GenerateBatches(entity_t *rent, batch_t **batches, qboolean staticmain)
{
	hlmodel_t *model = Mod_Extradata(rent->model);
	int						body, m;
	skinfile_t *sk = rent->customskin?Mod_LookupSkin(rent->customskin):NULL;

	//nettest Patch 131: the bodygroup, live at last.  This read a hardcoded 0
	//since the HL loader was written, so every studiomodel in the game drew its
	//DEFAULT parts regardless of what the game code asked for.  entity_t.body is
	//now filled from entity_state_t.bodygroup (networked under PEXT2_BODYGROUP)
	//and from the CSQC .body field.  The divisor arithmetic below was always
	//correct - it just had nothing to divide.
	const unsigned int entity_body = rent->body;
	batch_t *b = NULL;

	hlrendermodel_t *render = (hlrendermodel_t *)model;

	R_CalcModelLighting(rent, rent->model);

	staticmain = staticmain && !entity_body && !rent->skinnum && R_HL_StaticEntityPose(rent) &&
		rf && BE_VBO_Begin && BE_VBO_Data && BE_VBO_Finish && BE_VBO_Destroy;
#ifdef GLQUAKE
	if (qrenderer == QR_OPENGL && (!qglGenBuffersARB || !qglBufferDataARB))
		staticmain = false;
#endif
	if (staticmain && !render->boundschecked)
		R_HL_CacheStaticBounds(render);
	staticmain = staticmain && render->hasstaticbounds;

	for (body = 0; body < model->numgeomsets; body++)
	{
		/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/
		hlmdl_bodypart_t	*bodypart = (hlmdl_bodypart_t *) ((qbyte *) model->header + model->header->bodypartindex) + body;
		int					bodyindex = ((sk && body < MAX_GEOMSETS && sk->geomset[body] >= 1)?sk->geomset[body]-1:(entity_body / bodypart->base)) % bodypart->nummodels;
		hlmdl_submodel_t	*amodel = (hlmdl_submodel_t *) ((qbyte *) model->header + bodypart->modelindex) + bodyindex;
		/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/


		/* Draw each mesh */
		for(m = 0; m < amodel->nummesh; m++)
		{
			/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/
			hlmdl_mesh_t	*mesh = (hlmdl_mesh_t *) ((qbyte *) model->header + amodel->meshindex) + m;
			struct hlmodelshaders_s *s;
			int skinidx = mesh->skinindex;
			texnums_t *skin;
			shader_t *shader;
			int sort, j;
			/*~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~*/

			if (skinidx >= model->numskinrefs)
				continue;	//can happen from bad mesh/skin mixing
			if (rent->skinnum < model->numskingroups)
				skinidx += rent->skinnum * model->numskinrefs;
			s = &model->shaders[model->skinref[skinidx]];


			if (!s->shader)
			{
				if (s->defaultshadertext)
					s->shader = R_RegisterShader(s->name, SUF_NONE, s->defaultshadertext);
				else
					s->shader = R_RegisterSkin(rent->model, s->name);
//				R_BuildDefaultTexnums(&s->defaulttex, s->shader, 0);
			}

			skin = &s->defaulttex;
			shader = s->shader;
			if (sk)
			{
				int i;
				for (i = 0; i < sk->nummappings; i++)
				{
					if (!strcmp(sk->mappings[i].surface, s->name))
					{
						skin = &sk->mappings[i].texnums;
						shader = sk->mappings[i].shader;
						break;
					}
				}
			}

			if ( rent->forcedshader ) {
				shader = rent->forcedshader;
			}

			if (b && b->skin->base == skin->base && b->shader == shader && b->meshes < countof(b->user.alias.surfrefs))
				;	//merging it.
			else
			{
				if (staticmain && b)
					R_HL_UseStaticBatch(render, b);
				b = BE_GetTempBatch();
				if (!b)
					return;
				b->skin = skin;
				b->shader = shader;

				b->buildmeshes = R_HL_BuildMeshes;
				b->ent = rent;
				b->mesh = NULL;
				b->firstmesh = 0;
				b->meshes = 0;
				b->texture = NULL;
				for (j = 0; j < MAXRLIGHTMAPS; j++)
				{
					b->lightmap[j] = -1;
					b->lmlightstyle[j] = INVALID_LIGHTSTYLE;
				}
				b->flags = 0;
				sort = shader->sort;
				//fixme: we probably need to force some blend modes based on the surface flags.
				if (rent->flags & RF_FORCECOLOURMOD)
					b->flags |= BEF_FORCECOLOURMOD;
				if (rent->flags & RF_ADDITIVE)
				{
					b->flags |= BEF_FORCEADDITIVE;
					if (sort < SHADER_SORT_ADDITIVE)
						sort = SHADER_SORT_ADDITIVE;
				}
				if (rent->flags & RF_TRANSLUCENT)
				{
					b->flags |= BEF_FORCETRANSPARENT;
					if (SHADER_SORT_PORTAL < sort && sort < SHADER_SORT_BLEND)
						sort = SHADER_SORT_BLEND;
				}
				if (rent->flags & RF_NODEPTHTEST)
				{
					b->flags |= BEF_FORCENODEPTH;
					if (sort < SHADER_SORT_NEAREST)
						sort = SHADER_SORT_NEAREST;
				}
				if (rent->flags & RF_NOSHADOW)
					b->flags |= BEF_NOSHADOWS;
				b->vbo = NULL;
				b->next = batches[sort];
				batches[sort] = b;
			}

			b->user.alias.surfrefs[b->meshes++] = (body<<8)|(m&0xff);
		}
	}
	if (staticmain && b)
		R_HL_UseStaticBatch(render, b);
}

void R_HalfLife_GenerateBatches(entity_t *rent, batch_t **batches)
{
	R_HL_GenerateBatches(rent, batches, false);
}

void R_HalfLife_GenerateMainBatches(entity_t *rent, batch_t **batches)
{
	R_HL_GenerateBatches(rent, batches, true);
}

void HLMDL_DrawHitBoxes(entity_t *rent)
{
	hlmodel_t *model = Mod_Extradata(rent->model);
	hlmdl_hitbox_t *hitbox = (hlmdl_hitbox_t*)((char*)model->header+model->header->ofs_hitboxes);
	matrix3x4 entitymatrix;

	shader_t *shader = R_RegisterShader("hitbox_nodepth", SUF_NONE,
			"{\n"
				"polygonoffset\n"
				"{\n"
					"map $whiteimage\n"
					"blendfunc gl_src_alpha gl_one\n"
					"rgbgen vertex\n"
					"alphagen vertex\n"
					"nodepthtest\n"
				"}\n"
			"}\n");

	float relbones[MAX_BONES*12];
	int bonecount = HLMDL_GetBoneData(rent->model, 0, MAX_BONES, &rent->framestate, relbones);
	int b;

	entitymatrix[0][0] = rent->axis[0][0];
	entitymatrix[0][1] = rent->axis[1][0];
	entitymatrix[0][2] = rent->axis[2][0];
	entitymatrix[1][0] = rent->axis[0][1];
	entitymatrix[1][1] = rent->axis[1][1];
	entitymatrix[1][2] = rent->axis[2][1];
	entitymatrix[2][0] = rent->axis[0][2];
	entitymatrix[2][1] = rent->axis[1][2];
	entitymatrix[2][2] = rent->axis[2][2];
	entitymatrix[0][3] = rent->origin[0];
	entitymatrix[1][3] = rent->origin[1];
	entitymatrix[2][3] = rent->origin[2];

	//convert relative to absolutes
	for (b = 0; b < bonecount; b++)
	{
		//If we have a parent, take the addition. Otherwise just copy the values
		if(model->bones[b].parent>=0)
			R_ConcatTransforms((void*)transform_matrix[model->bones[b].parent], (void*)(relbones+b*12), transform_matrix[b]);
		else
			R_ConcatTransforms((void*)entitymatrix, (void*)(relbones+b*12), transform_matrix[b]);
	}

	for (b = 0; b < model->header->num_hitboxes; b++, hitbox++)
		CLQ1_AddOrientedCube(shader, hitbox->mins, hitbox->maxs, transform_matrix[hitbox->bone][0], 1, 1, 1, 0.2);
}
#endif

#endif
