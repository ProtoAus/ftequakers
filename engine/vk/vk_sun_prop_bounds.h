// Local bounds for immutable rigid alias draws. Authored Source model
// bounds can omit render geometry; use exactly the indexed vertices instead.
// No entity, pose, visibility or clip test result survives a submission.
#include <float.h>
#include "com_mesh.h"

struct vk_sun_prop_box
{
	VkBuffer index, vertex;
	VkDeviceSize offset;
	const vecV_t *xyz;
	const index_t *indices;
	int numvertices, numindices;
	vec3_t mins, maxs;
};

// FTESurf Patch 2940: four places for each: with one, props took each other's, and their boxes were measured again from every corner,
// for each cell of every frame.
#define VK_SUN_PROP_WAYS 4
static struct vk_sun_prop_box vk_sun_props[1024 * VK_SUN_PROP_WAYS];

static struct vk_sun_prop_box *VKBE_SunPropFind(VkBuffer index, qboolean make)
{
	static unsigned int turn;
	uint64_t key = (uint64_t)(uintptr_t)index;
	struct vk_sun_prop_box *set = &vk_sun_props[(((key ^ (key >> 17)) * UINT64_C(11400714819323198485)) >> 54) * VK_SUN_PROP_WAYS];
	unsigned int i;
	for (i = 0; i < VK_SUN_PROP_WAYS; ++i)
		if (set[i].index == index)
			return &set[i];
	if (!make)
		return NULL;
	for (i = 0; i < VK_SUN_PROP_WAYS; ++i)
		if (set[i].index == VK_NULL_HANDLE)
			return &set[i];
	return &set[turn++ % VK_SUN_PROP_WAYS];
}

static void VKBE_ForgetSunProp(VkBuffer buffer)
{
	struct vk_sun_prop_box *p = buffer ? VKBE_SunPropFind(buffer, false) : NULL;
	if (p)
		p->index = VK_NULL_HANDLE;
}

static qboolean VKBE_SunPropBox(struct vk_sun_prop_box *box, const mesh_t *m)
{
	int i, j;
	if (m->numvertexes <= 0 || m->numindexes <= 0)
		return false;
	for (j = 0; j < 3; ++j)
	{
		box->mins[j] = FLT_MAX;
		box->maxs[j] = -FLT_MAX;
	}
	for (i = 0; i < m->numindexes; ++i)
	{
		unsigned int v = m->indexes[i];
		if (v >= (unsigned int)m->numvertexes)
			return false;
		for (j = 0; j < 3; ++j)
		{
			float f = m->xyz_array[v][j];
			if (!(f >= -1e7f && f <= 1e7f))
				return false;
			if (f < box->mins[j]) box->mins[j] = f;
			if (f > box->maxs[j]) box->maxs[j] = f;
		}
	}
	return true;
}

// Use the very same rounded MVP as the vertex shader; w must be one.
// Depth clamp can turn distant geometry into a blocker, so never reject
// on Z. Keep one world unit plus generous floating point dot-product error.
static qboolean VKBE_SunPropClipped(const struct vk_sun_prop_box *box, const float *mvp, float radius)
{
	unsigned int row, i;
	if (!(radius > 0) || mvp[3] || mvp[7] || mvp[11] || mvp[15] != 1)
		return false;
	for (row = 0; row < 2; ++row)
	{
		double lo = mvp[12+row], hi = lo, size = fabs(lo), limit;
		for (i = 0; i < 3; ++i)
		{
			double a = mvp[4*i+row], x = a*box->mins[i], y = a*box->maxs[i];
			lo += a < 0 ? y : x;
			hi += a < 0 ? x : y;
			size += fabs(x) + fabs(y);
		}
		if (!(size < 1e12))
			return false;
		limit = 1.0 + 1.0/radius + 32.0*FLT_EPSILON*(1.0 + size);
		if (lo > limit || hi < -limit)
			return true;
	}
	return false;
}

static qboolean VKBE_SunPropOutside(const batch_t *b, const mesh_t *m, const float *mvp, float radius)
{
#ifdef SKELETALMODELS
	const entity_t *e = b->ent;
	const vbo_t *v = b->vbo;
	struct vk_sun_prop_box *slot;
	if (!(e->model->engineflags & MDLF_SOURCEPITCH) || e->model->type != mod_alias ||
		(e->flags & (RF_PORTALSLICE | RF_DEPTHHACK | RF_WEAPONMODEL)) || e->fatness ||
		b->firstmesh || b->meshes != 1 || m->vbofirstvert || m->vbofirstelement ||
		!m->xyz_array || !m->indexes || m->numindexes <= 0 || m->numindexes > 196608 || m->numvertexes <= 0 ||
		v->indexcount != (unsigned int)m->numindexes || v->vertcount != (unsigned int)m->numvertexes || v->indicies.vk.offs)
		return false;
	// Every surface owns its index buffer, even when its vertices are
	// shared. Mod_DestroyMesh retires it via VKBE_VBO_Destroy below.
	slot = VKBE_SunPropFind(v->indicies.vk.buff, true);
	if (slot->index != v->indicies.vk.buff || slot->vertex != v->coord.vk.buff ||
		slot->offset != v->coord.vk.offs || slot->xyz != m->xyz_array || slot->indices != m->indexes ||
		slot->numvertices != m->numvertexes || slot->numindices != m->numindexes)
	{
		const galiasinfo_t *s = e->model->meshinfo;
		unsigned int n = b->user.alias.surfrefs[0];
		struct vk_sun_prop_box box;
		while (n-- && s)
			s = s->nextsurf;
		if (!s || s->ofs_skel_weight || s->nummorphs || s->ofs_skel_xyz != m->xyz_array ||
			s->ofs_indexes != m->indexes || s->numverts != m->numvertexes || s->numindexes != m->numindexes ||
			s->vbo_skel_verts.vk.buff != v->coord.vk.buff || s->vbo_skel_verts.vk.offs != v->coord.vk.offs ||
			s->vboindicies.vk.buff != v->indicies.vk.buff || !VKBE_SunPropBox(&box, m))
			return false;
		box.index = v->indicies.vk.buff;
		box.vertex = v->coord.vk.buff;
		box.offset = v->coord.vk.offs;
		box.xyz = m->xyz_array;
		box.indices = m->indexes;
		box.numvertices = m->numvertexes;
		box.numindices = m->numindexes;
		*slot = box;
	}
	return VKBE_SunPropClipped(slot, mvp, radius);
#else
	return false;
#endif
}

// FTESurf Patch 2940: the same answer before the surface's mesh is made ready, once its box is known. False: ask the above.
static void VKBE_EntityMatrices(const entity_t *e, const model_t *mod, float *m, float *mvp);
static qboolean VKBE_SunPropKnownOutside(const batch_t *b, float radius)
{
#ifdef SKELETALMODELS
	const entity_t *e = b->ent;
	const galiasinfo_t *s;
	const struct vk_sun_prop_box *box;
	unsigned int n = b->user.alias.surfrefs[0];
	float m[16], mvp[16];
	if (!e->model || e->model->type != mod_alias || !(e->model->engineflags & MDLF_SOURCEPITCH) ||
		(e->flags & (RF_PORTALSLICE | RF_DEPTHHACK | RF_WEAPONMODEL)) || e->fatness)
		return false;
	for (s = e->model->meshinfo; s && n; --n)
		s = s->nextsurf;
	if (!s || !s->vboindicies.vk.buff || !(box = VKBE_SunPropFind(s->vboindicies.vk.buff, false)) ||
		s->ofs_skel_weight || s->nummorphs || box->vertex != s->vbo_skel_verts.vk.buff || box->offset != s->vbo_skel_verts.vk.offs ||
		box->xyz != s->ofs_skel_xyz || box->indices != s->ofs_indexes ||
		box->numvertices != s->numverts || box->numindices != s->numindexes)
		return false;
	VKBE_EntityMatrices(e, e->model, m, mvp);
	return VKBE_SunPropClipped(box, mvp, radius);
#else
	return false;
#endif
}
