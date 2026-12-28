#!/usr/bin/env python3
"""P2463: which models the Vulkan Source sun takes as animated/player casters, and the per-cell draw.

Compiles the real VKBE_SourceSunMoverRadius, VKBE_SourceSunMovers and VKBE_SourceSunDrawMovers from
engine/vk/vk_backend.c with the real engine types. Fakes only the skin chooser, mesh builder and GPU submit.
Run: CPATH=<Vulkan SDK include> python3 tools/test_vk_sun_animated_casters.py
"""
import os
from pathlib import Path
import shlex
import subprocess
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]
ENGINE = ROOT / 'engine'
VK = (ENGINE / 'vk/vk_backend.c').read_text()
CC = shlex.split(os.environ.get('CC', 'cc'))
START = "// FTESurf Patch 2463: GL's sun casts every alias model"
END = '/*FTESurf Patch 2502: GL\'s r_shadows_staticworld'	# the kept world map (P2502) comes before VKBE_RecordSourceSun

FIXTURE = r'''
#define _GNU_SOURCE
#include "quakedef.h"
#include "vkrenderer.h"
#include "shader.h"
#include "com_mesh.h"
#include <assert.h>
int rquant[RQUANT_MAX];
static struct { batch_t *curbatch; shader_t *depthonly; } shaderstate;
client_state_t cl;
cvar_t vk_gpu_skinning, vk_source_sun_reuse;	// P2940: off in the tests of old
#define VK_MAX_GPU_BONES 256
static const VkDescriptorBufferInfo *vk_bonessent;
static qboolean cardposes = true;
static qboolean VKBE_ShaderPoses(const shader_t *s) { return s == shaderstate.depthonly && cardposes; }
static VkDeviceSize VKBE_UniformSpan(size_t size) { return size; }
#undef BZ_Malloc
#define BZ_Malloc malloc
#undef BZ_Free
#define BZ_Free free
refdef_t r_refdef;
cvar_t r_drawentities = {.ival = 1}, vk_source_sun_animated = {.ival = 1};
static cvar_t own = {.ival = 1}, casters = {.ival = 2};
cvar_t *Cvar_FindVar(const char *name)
{
	if (!strcmp(name, "r_shadow_playershadows")) return &own;
	if (!strcmp(name, "r_shadows_casters")) return &casters;
	return NULL;
}
entity_t *cl_visedicts;
int cl_numvisedicts;
vec3_t r_origin, vpn;
float R_SourceLODMetric(float z) { return z; }
float Sh_SunCascadeOuter(void) { return 2048; }	// P2470's reach (gl_shadow.c); the extracted VKBE_SourceSunReach calls it
void *Mod_Extradata(model_t *m) { return m->meshinfo; }

// Skin chooser: one shader per surface, by table.
static galiasinfo_t *skin_inf[16];
static shader_t *skin_sh[16];
static int nskins;
static texnums_t skinnums;
shader_t *R_GAlias_SurfaceShader(entity_t *e, galiasinfo_t *inf, int surfnum, texnums_t **skin)
{
	int i;
	(void)e; (void)surfnum;
	*skin = &skinnums;
	for (i = 0; i < nskins; ++i)
		if (skin_inf[i] == inf)
			return skin_sh[i];
	return NULL;
}
// The mesh builder: CPU-posed scratch (no vbo) by default, frame-blended, resident or GPU-boned on request.
static vecV_t scratchxyz[3], scratchxyz2[3];
static vec2_t scratchst[3];
static index_t scratchidx[3] = {0, 1, 2};
static mesh_t buildmesh;
static mesh_t *buildlist = &buildmesh;
static vbo_t residentvbo;
static entity_t *broken, *lerped, *resident, *boned;
static int builds;
void R_GAlias_DrawBatch(batch_t *b)
{
	int i;
	++builds;
	assert(b->meshes == 1 && !b->buildmeshes && b->ent && b->shader);
	memset(&buildmesh, 0, sizeof(buildmesh));
	b->vbo = NULL;
	if (b->ent == broken) { b->meshes = 0; b->mesh = NULL; return; }
	for (i = 0; i < 3; ++i)	// scratch: what the last build left there
	{
		VectorSet(scratchxyz[i], builds * 10 + i, b->user.alias.surfrefs[0], 1);
		VectorSet(scratchxyz2[i], 0, 0, 9);
		scratchst[i][0] = i, scratchst[i][1] = builds;
	}
	buildmesh.numvertexes = buildmesh.numindexes = 3;
	buildmesh.xyz_array = scratchxyz;
	buildmesh.st_array = scratchst;
	buildmesh.indexes = scratchidx;
	if (b->ent == lerped)
	{
		buildmesh.xyz2_array = scratchxyz2;
		buildmesh.xyz_blendw[0] = 0.25f, buildmesh.xyz_blendw[1] = 0.75f;
	}
	if (b->ent == resident)
	{
		residentvbo.coord.vk.buff = (VkBuffer)(uintptr_t)0x11;
		residentvbo.texcoord.vk.buff = (VkBuffer)(uintptr_t)0x12;
		residentvbo.indicies.vk.buff = (VkBuffer)(uintptr_t)0x13;
		residentvbo.vertcount = 3;
		b->vbo = &residentvbo;
	}
	if (b->ent == boned)
	{	// P2487: a GPU-boned build: bind-pose positions, the pose in bones (translations 100, 200, 300, 400 along x)
		static float bonepose[4 * 12];
		static bone_vec4_t bonenums[3] = {{0, 0, 0, 0}, {1, 2, 0, 0}, {3, 0, 0, 0}};
		static vec4_t boneweights[3] = {{1, 0, 0, 0}, {0.5f, 0.5f, 0, 0}, {1, 0, 0, 0}};
		for (i = 0; i < 4; ++i)
		{
			memset(bonepose + 12 * i, 0, sizeof(float) * 12);
			bonepose[12 * i + 0] = bonepose[12 * i + 5] = bonepose[12 * i + 10] = 1;
			bonepose[12 * i + 3] = 100 * (i + 1);
		}
		buildmesh.numbones = 4;
		buildmesh.bones = bonepose;
		buildmesh.bonenums = bonenums;
		buildmesh.boneweights = boneweights;
	}
	b->mesh = &buildlist;
}
// Streaming space: per-frame uploads, counted by type.
static unsigned char pool[4096];
static size_t poolused;
static int uploads[DB_MAX];
static void *VKBE_AllocateStreamingSpace(enum dynbuf_e type, size_t size, VkBuffer *buf, VkDeviceSize *offs)
{
	void *r = pool + poolused;
	assert(poolused + size <= sizeof(pool));
	++uploads[type];
	*buf = (VkBuffer)(uintptr_t)(0x100 + type);
	*offs = poolused;
	poolused += (size + 15) & ~(size_t)15;
	return r;
}
static struct { entity_t *e; int surf; shader_t *sh; texnums_t *skin; vbo_t *vbo; mesh_t *mesh; } sub[64];
static int nsub;
static const float *bonesat;	// P2940: the bones the last draw was given
static unsigned int viewflip;	// the cull state the caller had; casters draw flipped from it (GL's fake-sun casters)
void VKBE_SubmitBatch(batch_t *b)
{
	assert(r_refdef.flipcull == (viewflip ^ SHADER_CULL_FLIP));
	assert(nsub < 64 && b->mesh && b->mesh[0] && b->meshes == 1 && !b->firstmesh && !b->buildmeshes && b->vbo);
	assert(b->lightmap[0] == -1 && b->lmlightstyle[0] == INVALID_LIGHTSTYLE);
	// Every cell draws from a buffer; never from the builder's scratch.
	assert(b->vbo->coord.vk.buff && b->vbo->texcoord.vk.buff && b->vbo->indicies.vk.buff && b->vbo != &residentvbo);
	// A streamed pose keeps only its own uploaded arrays; a resident frame draws from its copied vbo.
	assert(b->vbo->coord.vk.buff == (VkBuffer)(uintptr_t)0x11 || (b->mesh[0]->xyz_array != scratchxyz &&
		b->mesh[0]->st_array != scratchst && b->mesh[0]->indexes != scratchidx));
	assert(!b->mesh[0]->xyz2_array && !b->mesh[0]->numbones == !vk_bonessent && !b->vbo->bones == !vk_bonessent);
	bonesat = vk_bonessent ? (const float *)(pool + vk_bonessent->offset) : NULL;
	sub[nsub].e = b->ent; sub[nsub].surf = b->user.alias.surfrefs[0]; sub[nsub].sh = b->shader; sub[nsub].skin = b->skin;
	sub[nsub].vbo = b->vbo; sub[nsub].mesh = b->mesh[0];
	++nsub;
	++rquant[RQUANT_DRAWS];
	shaderstate.curbatch = b;
}
'''

TESTS = r'''
// P2940: the pose of a body's skeleton alone. Bones move along x by what the skeleton says.
static int posed;
static float bodybones[4 * 12];
qboolean Alias_GAliasBuildMesh(mesh_t *m, vbo_t **vbop, galiasinfo_t *inf, int surfnum, entity_t *e, qboolean usebones)
{
	int i;
	(void)surfnum;
	assert(usebones && inf->numbones == 4);
	++posed;
	*vbop = NULL;
	memset(m, 0, sizeof(*m));
	m->numvertexes = inf->numverts; m->xyz_array = inf->ofs_skel_xyz; m->indexes = inf->ofs_indexes; m->numindexes = inf->numindexes;
	m->st_array = inf->ofs_st_array; m->numbones = 4; m->bones = bodybones; m->bonenums = inf->ofs_skel_idx; m->boneweights = inf->ofs_skel_weight;
	memset(bodybones, 0, sizeof(bodybones));
	for (i = 0; i < 4; ++i)
		bodybones[12 * i + 0] = bodybones[12 * i + 5] = bodybones[12 * i + 10] = 1, bodybones[12 * i + 3] = e->framestate.bonestate[12 * i + 3];
	return true;
}
static shader_t solid, masked, blended, noshadow;
static galiasinfo_t quake1, src_static, src_skinned, iqm1, mask1;
static model_t quake, source, iqm, maskmodel, flame;
static entity_t ents[12];
static struct vk_sun_mover out[32];

static void setshader(shader_t *s, int sort, unsigned int bits, unsigned int flags)
{
	memset(s, 0, sizeof(*s));
	s->remapto = s;
	s->numpasses = 1;
	s->sort = sort;
	s->flags = flags;
	s->passes[0].shaderbits = bits;
}
static void surface(galiasinfo_t *inf, shader_t *s, galiasinfo_t *next)
{
	memset(inf, 0, sizeof(*inf));
	inf->numindexes = 3;
	inf->nextsurf = next;
	skin_inf[nskins] = inf;
	skin_sh[nskins++] = s;
}
static void model(model_t *m, galiasinfo_t *inf, int engineflags)
{
	memset(m, 0, sizeof(*m));
	m->type = mod_alias;
	m->loadstate = MLS_LOADED;
	m->engineflags = engineflags;
	m->radius = 32;
	m->meshinfo = inf;
}
static entity_t *ent(int i, model_t *m, int flags, float x)
{
	entity_t *e = &ents[i];
	memset(e, 0, sizeof(*e));
	e->rtype = RT_MODEL;
	e->model = m;
	e->flags = flags;
	e->playerindex = -1;
	e->origin[0] = x;
	return e;
}
static int listed(unsigned int n, const entity_t *e, int surf)
{
	unsigned int i;
	int k = 0;
	for (i = 0; i < n; ++i)
		k += out[i].ent == e && out[i].surf == surf;
	return k;
}

int main(void)
{
	static float bones[12];
	const vec3_t origin = {0, 0, 0}, axes[3] = {{0, 0, -1}, {1, 0, 0}, {0, 1, 0}};
	unsigned int n;
	int d;

	setvbuf(stdout, NULL, _IONBF, 0);
	setshader(&solid, SHADER_SORT_OPAQUE, SBITS_MISC_DEPTHWRITE, 0);
	setshader(&masked, SHADER_SORT_OPAQUE, SBITS_MISC_DEPTHWRITE | SBITS_ATEST_GE128, 0);
	setshader(&blended, SHADER_SORT_BLEND, SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA, SHADER_BLEND);
	setshader(&noshadow, SHADER_SORT_OPAQUE, SBITS_MISC_DEPTHWRITE, SHADER_NOSHADOWS);
	surface(&quake1, &solid, NULL);
	surface(&src_skinned, &solid, NULL);
	surface(&src_static, &solid, &src_skinned);	// surf 0 static, surf 1 skinned
	src_skinned.numbones = 4;
	src_skinned.ofs_skel_weight = (vec4_t *)bones;
	src_static.numbones = 4;	// static prop: skeleton xyz without weights
	surface(&iqm1, &blended, NULL);
	surface(&mask1, &masked, NULL);
	model(&quake, &quake1, 0);
	model(&source, &src_static, MDLF_SOURCEPITCH);
	model(&iqm, &iqm1, 0);
	model(&maskmodel, &mask1, 0);
	model(&flame, &quake1, MDLF_FLAME);

	cl_visedicts = ents;
	ent(0, &quake, RF_EXTERNALMODEL, 0);			// own body
	ent(1, &quake, 0, 100)->playerindex = 3;		// another player
	ent(2, &source, 0, 200);				// visible Source prop: only its skinned surface
	ent(3, &source, RF_EXTERNALMODEL, 0);			// own body as a Source model: every surface
	ent(4, &iqm, 0, 0);					// blended surface: never a solid caster
	ent(5, &maskmodel, 0, 0);				// alpha-tested: not without its mask
	ent(6, &quake, RF_NOSHADOW, 0);
	ent(7, &quake, RF_WEAPONMODEL, 0);
	ent(8, &quake, RF_TRANSLUCENT, 0);
	ent(9, &flame, 0, 0);
	ent(10, &quake, RF_SHADOWONLY, 0);			// VBSP shadow-only props are the cards' job
	ent(11, &quake, 0, 9000);				// beyond the reach
	cl_numvisedicts = 12;

	n = VKBE_SourceSunMovers(out, 32, 4096);
	assert(listed(n, &ents[0], 0) == 1 && listed(n, &ents[1], 0) == 1);
	assert(!listed(n, &ents[2], 0) && listed(n, &ents[2], 1) == 1);
	assert(listed(n, &ents[3], 0) == 1 && listed(n, &ents[3], 1) == 1);
	assert(n == 5);
	assert(out[0].shader == &solid && out[0].skin == &skinnums);
	puts("PASS: own body, players, skinned Source surfaces; static Source, blended, masked, no-shadow, weapon, translucent, flame, shadow-only and far models refused");

	ents[11].framestate.bonestate = bones;	// a QC-posed skeleton may be anywhere: no reach test
	assert(VKBE_SourceSunMovers(out, 32, 4096) == 6);
	ents[11].framestate.bonestate = NULL;
	own.ival = 0;
	n = VKBE_SourceSunMovers(out, 32, 4096);
	assert(n == 2 && listed(n, &ents[1], 0) && listed(n, &ents[2], 1));
	own.ival = 1;
	casters.ival = 1;
	n = VKBE_SourceSunMovers(out, 32, 4096);
	assert(n == 1 && listed(n, &ents[1], 0));
	casters.ival = 2;
	vk_source_sun_animated.ival = 0;
	assert(!VKBE_SourceSunMovers(out, 32, 4096));
	vk_source_sun_animated.ival = 1;
	r_refdef.flags = RDF_NOENTS;
	assert(!VKBE_SourceSunMovers(out, 32, 4096));
	r_refdef.flags = 0;
	assert(VKBE_SourceSunMovers(out, 3, 4096) == 3);
	ents[1].model = NULL;
	ents[2].model = &source; source.loadstate = MLS_LOADING;
	assert(VKBE_SourceSunMovers(out, 32, 4096) == 1);
	source.loadstate = MLS_LOADED;
	ents[1].model = &quake;
	puts("PASS: own-body switch, players-only, cvar off, no-entity views, capacity, unloaded models and posed skeletons");

	// Cell footprint is axes[1] x axes[2]; axes[0] (the sun) is depth and never culls.
	n = VKBE_SourceSunMovers(out, 32, 4096);
	assert(n == 5);
	ents[0].origin[2] = -5000;	// far up-sun, straight above: still inside the footprint
	ents[1].origin[0] = 90;	// inside 64 + 32
	ents[2].origin[0] = 200;	// outside 64 + 32 on axes[1]
	ents[3].origin[1] = -97;	// just outside on axes[2]
	nsub = 0; builds = 0;
	d = VKBE_SourceSunDrawMovers(out, n, origin, axes, 64);
	assert(d == 2 && nsub == 2 && builds == 2);
	assert(sub[0].e == &ents[0] && sub[1].e == &ents[1] && sub[0].sh == &solid && sub[0].skin == &skinnums);
	assert(uploads[DB_VBO] == 4 && uploads[DB_EBO] == 2);	// positions + texcoords, indices: once per posed surface
	// A later cell reuses the first cell's pose and upload: no rebuild, no upload, same buffer.
	nsub = 0;
	d = VKBE_SourceSunDrawMovers(out, n, origin, axes, 64);
	assert(d == 2 && builds == 2 && uploads[DB_VBO] == 4 && sub[0].vbo == &out[0].vbo);
	assert(sub[0].mesh->xyz_array[2][0] == 12 && sub[1].mesh->xyz_array[2][0] == 22);	// each its own pose, not the last scratch
	ents[3].origin[1] = -96;
	ents[2].framestate.bonestate = bones;	// posed skeleton: drawn in every cell
	broken = &ents[1];			// already posed this frame: a later failure cannot reach it
	nsub = 0;
	d = VKBE_SourceSunDrawMovers(out, n, origin, axes, 64);
	assert(d == 5 && nsub == 5 && builds == 5);	// ents 2 and 3 (two surfaces) posed now
	assert(sub[2].e == &ents[2] && sub[2].surf == 1 && sub[3].e == &ents[3] && sub[4].e == &ents[3] && sub[4].surf == 1);
	assert(!VKBE_SourceSunDrawMovers(out, 0, origin, axes, 64));
	assert(!r_refdef.flipcull);
	viewflip = r_refdef.flipcull = SHADER_CULL_FLIP;	// a mirrored caller: flipped back, then restored
	nsub = 0;
	assert(VKBE_SourceSunDrawMovers(out, n, origin, axes, 64) == 5 && r_refdef.flipcull == SHADER_CULL_FLIP);
	viewflip = r_refdef.flipcull = 0;
	puts("PASS: per-cell footprint (sun depth ignored), one pose and upload a frame reused by every cell, posed skeletons, flipped faces restored");

	// Next frame (the gather resets): failed builds, frame blends, resident frames, GPU bones.
	ents[0].origin[2] = 0;
	n = VKBE_SourceSunMovers(out, 32, 4096);
	assert(n == 5);
	nsub = 0; builds = 0; memset(uploads, 0, sizeof(uploads)); poolused = 0;
	lerped = &ents[0]; resident = &ents[3]; boned = &ents[2];
	d = VKBE_SourceSunDrawMovers(out, n, origin, axes, 64);
	assert(builds == 5 && d == 4);	// ent 1 broken: refused, never drawn; ent 2 GPU-boned: posed here; ent 3's two surfaces resident
	assert(sub[0].e == &ents[0] && fabsf(sub[0].mesh->xyz_array[1][0] - 0.25f * 11) < 1e-5f &&
		fabsf(sub[0].mesh->xyz_array[1][2] - (0.25f + 0.75f * 9)) < 1e-5f);
	// P2487: the bind pose (builds 3: x = 30 + vertex) posed by its bones, never drawn as the bind pose
	assert(sub[1].e == &ents[2] && sub[1].vbo == &out[2].vbo && sub[1].mesh->xyz_array != scratchxyz && !sub[1].mesh->numbones);
	assert(fabsf(sub[1].mesh->xyz_array[0][0] - (30 + 100)) < 1e-4f && fabsf(sub[1].mesh->xyz_array[1][0] - (31 + 250)) < 1e-4f &&
		fabsf(sub[1].mesh->xyz_array[2][0] - (32 + 400)) < 1e-4f && sub[1].mesh->xyz_array[2][2] == 1);
	assert(sub[2].e == &ents[3] && sub[2].vbo->coord.vk.buff == (VkBuffer)(uintptr_t)0x11 && sub[2].vbo == &out[3].vbo &&
		sub[3].e == &ents[3] && sub[3].vbo == &out[4].vbo);
	assert(uploads[DB_VBO] == 4 && uploads[DB_EBO] == 2);	// the blended and the posed surfaces upload
	d = VKBE_SourceSunDrawMovers(out, n, origin, axes, 64);
	assert(builds == 5 && d == 4);	// one pose a frame; refusals are remembered for the frame too
	puts("PASS: frame blend uploaded blended, resident frame copied, GPU bones posed once, failed builds refused for the frame");
	{	// P2940: worked out when the skeleton changes, sent once a frame, drawn in every cell; the same corners either way
		static float skeleton[48], other[48];
		static vecV_t xyz[3] = {{1, 0, 0}, {2, 0, 0}, {3, 0, 0}};
		static vec2_t st[3];
		static index_t idx[3] = {0, 1, 2};
		static bone_vec4_t nums[3] = {{0, 0, 0, 0}, {1, 2, 0, 0}, {3, 0, 0, 0}};
		static vec4_t weights[3] = {{1, 0, 0, 0}, {0.5f, 0.5f, 0, 0}, {1, 0, 0, 0}};
		static shader_t depth;
		static model_t world, world2;
		galiasinfo_t *body = &quake1;
		int card, i, frame;
		shaderstate.depthonly = &depth;
		cl.worldmodel = &world;
		body->numbones = 4; body->numverts = 3; body->ofs_skel_xyz = xyz; body->ofs_skel_idx = nums; body->ofs_skel_weight = weights;
		body->ofs_st_array = st; body->ofs_indexes = idx;
		body->vboindicies.vk.buff = (VkBuffer)(uintptr_t)0x21; body->vbotexcoords.vk.buff = (VkBuffer)(uintptr_t)0x22;
		body->vbo_skel_verts.vk.buff = (VkBuffer)(uintptr_t)0x23; body->vbo_skel_bonenum.vk.buff = (VkBuffer)(uintptr_t)0x24; body->vbo_skel_bweight.vk.buff = (VkBuffer)(uintptr_t)0x25;
		cl_numvisedicts = 1; lerped = resident = boned = broken = NULL;
		ents[0].framestate.bonestate = skeleton; ents[0].framestate.bonecount = 4; ents[0].framestate.skeltype = SKEL_ABSOLUTE;
		vk_source_sun_reuse.ival = 2; vk_gpu_skinning.ival = 1;
		for (card = 1; card >= 0; --card)
		{
			cardposes = card;	// 0: a depth shader without bones
			for (i = 0; i < 4; ++i) skeleton[12 * i + 3] = 100 * (i + 1);
			posed = builds = 0;
			for (frame = 0; frame < 5; ++frame)
			{
				if (frame == 2) skeleton[12 * 3 + 3] = 1000;	// the skeleton moves
				if (frame == 3) ents[0].framestate.bonestate = memcpy(other, skeleton, sizeof(other));	// another's bones, in another place
				if (frame == 4) cl.worldmodel = &world2;	// another map
				poolused = 0; memset(uploads, 0, sizeof(uploads));
				assert(VKBE_SourceSunMovers(out, 32, 4096) == 1);
				for (i = 0; i < 4; ++i)
				{
					nsub = 0;
					assert(VKBE_SourceSunDrawMovers(out, 1, origin, axes, 64) == 1 && sub[0].vbo == &out[0].vbo && !vk_bonessent);
					if (card)
						assert(bonesat && bonesat[3] == 100 && bonesat[12 * 3 + 3] == (frame < 2 ? 400 : 1000) && sub[0].mesh->numbones == 4 &&
							sub[0].vbo->coord.vk.buff == (VkBuffer)(uintptr_t)0x23);
					else
						assert(!bonesat && sub[0].mesh->xyz_array[0][0] == 101 && fabsf(sub[0].mesh->xyz_array[1][0] - 252) < 1e-4f &&
							sub[0].mesh->xyz_array[2][0] == (frame < 2 ? 403 : 1003));
				}
				assert(uploads[card ? DB_UBO : DB_VBO] == 1 && !uploads[card ? DB_VBO : DB_UBO] && !uploads[DB_EBO]);
				assert(posed == (frame < 2 ? 1 : frame) && !builds);
			}
			ents[0].framestate.bonestate = skeleton;
			cl.worldmodel = &world;
			VKBE_ForgetSunPoses();
		}
		body->nummorphs = 1; posed = builds = 0; nsub = 0;	// what it cannot do goes the old way
		assert(VKBE_SourceSunMovers(out, 32, 4096) == 1);
		assert(VKBE_SourceSunDrawMovers(out, 1, origin, axes, 64) == 1 && builds == 1 && !posed);
		body->nummorphs = 0;
		puts("PASS: a skeleton's pose kept until it changes, by the card and by the processor, sent once a frame; another map forgets it");
	}
	return 0;
}
'''


POSE_START = 'static void VKBE_PoseVertices('	# P2487: the CPU pose a GPU-boned caster takes
POSE_END = '// vk_skinstats:'


def main():
    assert VK.count(START) == 1 and VK.count(END) == 1
    assert VK.count(POSE_START) == 1 and VK.count(POSE_END) == 1
    code = (POSE_START + VK.split(POSE_START, 1)[1].split(POSE_END, 1)[0] +
            START + VK.split(START, 1)[1].split(END, 1)[0])
    with TemporaryDirectory(prefix='vk-sun-animated-') as tmp:
        src = Path(tmp) / 'test.c'
        src.write_text(FIXTURE + code + TESTS)
        subprocess.run([*CC, '-std=gnu11', '-DVKQUAKE', '-DMULTITHREAD', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-function', '-DCONFIG_FILE_NAME=config_fteqw.h',
                        *(f'-I{ENGINE / sub}' for sub in ('client', 'common', 'gl', 'server', 'vk', 'qclib', 'd3d')),
                        str(src), '-o', str(Path(tmp) / 'test'), '-lm'], check=True)
        subprocess.run([str(Path(tmp) / 'test')], check=True)


if __name__ == '__main__':
    main()
