// Client-only static prop collision. A prop returning to visibility needs a
// new body and shape, not a fresh bake of the same immutable triangle tree.
// Owned by the physics world: no eviction while any shape could refer to it.
#ifndef FTE_BOX3D_PROPMESH_H
#define FTE_BOX3D_PROPMESH_H

#include <string.h>
#include "box3d/box3d.h"

// Retain the map-start bakes as well as the later live misses. Two common
// 12k-triangle props can exceed the previous 8 MiB pool after the first PVS.
#define BOX3D_PROP_BYTES (16u * 1024u * 1024u)
#define BOX3D_WARM_TRIANGLES 65536u
#define BOX3D_WARM_MIN 4096u
#define BOX3D_WARM_MODELS 8u
typedef struct
{
	b3MeshData *mesh;
	int modelindex, triangles;
	float units;
	int32_t *indices;
} box3dprop_t;

typedef struct
{
	box3dprop_t props[32];
	unsigned int count;
	size_t bytes;
} box3dprops_t;

static b3MeshData *Box3D_PropMesh(box3dprops_t *cache, int modelindex, const b3MeshDef *md, qboolean *shared)
{
	unsigned int i;
	size_t indexbytes;
	float units = b3GetLengthUnitsPerMeter();
	box3dprop_t *p;
	b3MeshData *mesh;
	*shared = false;
	// Only the default static mesh recipe. Don't retain small or oversized props.
	if (md->triangleCount < 512 || md->triangleCount > 65536 || md->vertexCount < 3 || md->vertexCount > 196608 ||
		md->weldVertices || md->materialIndices || md->useMedianSplit || !md->identifyEdges || !md->vertices || !md->indices)
		return b3CreateMesh(md, NULL, 0);
	indexbytes = md->triangleCount * 3 * sizeof(*md->indices);
	for (i = 0; i < cache->count; i++)
	{
		p = &cache->props[i];
		// Model index alone misses poses, scales and reloads. Without welding
		// b3CreateMesh preserves every vertex, but sorts triangles and drops
		// degenerates. Compare the original index stream, not that sorted copy.
		if (p->modelindex == modelindex && p->units == units && p->triangles == md->triangleCount &&
			p->mesh->vertexCount == md->vertexCount && !memcmp(p->indices, md->indices, indexbytes) &&
			!memcmp(b3GetMeshVertices(p->mesh), md->vertices, md->vertexCount * sizeof(*md->vertices)))
		{
			*shared = true;
			return p->mesh;
		}
	}

	// A miss always gets the normal build. Overflow or bookkeeping allocation
	// failure just leaves ownership with the entity as before.
	mesh = b3CreateMesh(md, NULL, 0);
	if (mesh && cache->count < countof(cache->props) && mesh->byteCount > 0 &&
		indexbytes + mesh->byteCount <= BOX3D_PROP_BYTES - cache->bytes)
	{
		p = &cache->props[cache->count];
		p->indices = BZF_Malloc(indexbytes);
		if (p->indices)
		{
			memcpy(p->indices, md->indices, indexbytes);
			p->mesh = mesh;
			p->modelindex = modelindex;
			p->units = units;
			p->triangles = md->triangleCount;
			cache->bytes += indexbytes + mesh->byteCount;
			cache->count++;
			*shared = true;
		}
	}
	return mesh;
}

// The pinned mesh builder allocates scratch *before* rejecting an empty
// or out-of-range AABB. Do not speculatively enter that path. The engine's
// own cleanup only eliminates exactly zero area; Box3D also drops slivers.
static qboolean Box3D_CanWarmProp(const b3MeshDef *md)
{
	const float slop = B3_LINEAR_SLOP;
	const float minarea = 0.01f * slop * slop;
	qboolean solid = false;
	int i;
	for (i = 0; i < md->triangleCount; ++i)
	{
		const int *t = md->indices + 3*i;
		const b3Vec3 *v = md->vertices;
		int j;
		for (j = 0; j < 3; ++j)
			if ((unsigned int)t[j] >= (unsigned int)md->vertexCount ||
				!b3IsSaneAABB((b3AABB){v[t[j]], v[t[j]]}))
				return false;
		if (!solid && 0.5f * b3Length(b3Cross(b3Sub(v[t[1]], v[t[0]]), b3Sub(v[t[2]], v[t[0]]))) >= minarea)
			solid = true;
	}
	return solid;
}

static void Box3D_FreePropMeshes(box3dprops_t *cache)
{
	while (cache->count)
	{
		box3dprop_t *p = &cache->props[--cache->count];
		b3DestroyMesh(p->mesh);
		BZ_Free(p->indices);
	}
	cache->bytes = 0;
}
#endif
