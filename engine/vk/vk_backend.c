#include "quakedef.h"
#ifdef VKQUAKE
#include "vkrenderer.h"
#include "glquake.h"
#include "gl_draw.h"
#include "shader.h"
#include "renderque.h"
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif
#ifdef RTLIGHTS
#include "r_suncascade.h"
#include "vk_sun_prop_bounds.h"
#endif

//FIXME: instead of switching rendertargets and back, we should be using an alternative queue.

#define PERMUTATION_BEM_VR (1u<<11)
#define PERMUTATION_BEM_FP16 (1u<<12)
#define PERMUTATION_BEM_MULTISAMPLE (1u<<13)
#define PERMUTATION_BEM_DEPTHONLY (1u<<14)
#define PERMUTATION_BEM_WIREFRAME (1u<<15)
#define PERMUTATION_VERTEX_COLOUR_UNORM8 (1u<<16)
#define PERMUTATION_SOURCE_CUTOUT_COVERAGE (1u<<17)
#define PERMUTATION_SOURCE_LINEAR_BLEND (1u<<18)
#define PERMUTATION_BEM_RGBA8 (1u<<19)	// RP_RGBA8 render pass
#define PERMUTATION_BEM_COVERAGE (1u<<20)	// FTESurf Patch 871's coverage blends (VF_RT_COVERAGE)
#define PERMUTATION_MATERIAL_LINES (1u<<21)	// `fte_wireframe` material: triangles as lines, depth test kept (GL Patch 780)
#define PERMUTATION_SUN_DEPTH_CLAMP (1u<<22)
#define PERMUTATION_BEM_R32F (1u<<23)	// FTESurf Patch 2489: RP_R32F render pass
#define PERMUTATION_BEM_RGB10 (1u<<24)	// FTESurf Patch 2946: RP_RGB10 render pass

#undef BE_Init
#undef BE_SelectMode
#undef BE_GenBrushModelVBO
#undef BE_ClearVBO
#undef BE_UploadAllLightmaps
#undef BE_LightCullModel
#undef BE_SelectEntity
#undef BE_SelectDLight
#undef BE_GetTempBatch
#undef BE_SubmitBatch
#undef BE_DrawMesh_List
#undef BE_DrawMesh_Single
#undef BE_SubmitMeshes
#undef BE_DrawWorld
#undef BE_VBO_Begin
#undef BE_VBO_Data
#undef BE_VBO_Finish
#undef BE_VBO_Destroy
#undef BE_Scissor

#undef BE_RenderToTextureUpdate2d

extern cvar_t r_shadow_realtime_world_lightmaps;
extern cvar_t gl_overbright;
extern cvar_t r_portalrecursion;
extern int R_PortalDepth(void);
extern cvar_t r_portalareas;

extern cvar_t r_polygonoffset_shadowmap_offset, r_polygonoffset_shadowmap_factor;
extern cvar_t r_wireframe;
extern cvar_t vk_stagingbuffers;
extern cvar_t r_reflectcube;	//FTESurf Patch: see gl_backend.c for why it is not in render.h

static unsigned int vk_usedynamicstaging;
cvar_t vk_prop_cache = CVARD("vk_prop_cache", "1", "Cache immutable Source baked prop colours in coherent GPU-local vertex buffers when supported. Set 0 to stream them each draw.");
cvar_t vk_rigid_props = CVARD("vk_rigid_props", "0", "Experimental: instance adjacent opaque Source props with resident RGBA8 light. Off by default.");
//FTESurf Patch 2184: on, as GL, which draws every Source light with rtlight#SOURCERT; it also carries P2171's Strata term
cvar_t vk_source_rt_basis = CVARFD("vk_source_rt_basis", "1", CVAR_NOTFROMSERVER, "Vulkan only: match OpenGL lighting for Source realtime lights. 0 uses the older look.");
#define VK_RIGID_PROGRAM "vmt/vertexlit_inst"
#define VK_RIGID_BATCH 32 // std140 array count in vertexlit.glsl
static float vk_rigid_mvp[16];
static VkDescriptorBufferInfo vk_rigid_bake;
static unsigned int vk_rigid_draws, vk_rigid_instances;
static qboolean vk_rigid_replaying;

static void VKBE_ForgetBound(void);
static qboolean VKBE_IsRigidProgram(const char *name)
{
	const size_t n = sizeof(VK_RIGID_PROGRAM) - 1;
	return name && !strncmp(name, VK_RIGID_PROGRAM, n) && (name[n] == 0 || name[n] == '#');
}
static qboolean VKBE_IsLampProgram(const char *name)
{	//FTESurf Patch 2762: vk_rt_lamps.h
	return name && !strcmp(name, "rtlight_lamps");
}
static qboolean VKBE_IsAnimatedProgram(const char *name)
{
	static const char family[] = "vmt/animated";
	const size_t n = sizeof(family) - 1;
	return name && !strncmp(name, family, n) && (!name[n] || name[n] == '#');
}

static qboolean VKBE_IsRefractProgram(const char *name)
{
	if (!name || strncmp(name, "vmt/refract", 11))
		return false;
	name += 11;
	if (!strncmp(name, "anim", 4))
		name += 4;
	return !*name || *name == '#';
}

cvar_t vk_gpu_skinning = CVARFD("vk_gpu_skinning", "1", CVAR_ARCHIVE | CVAR_NOTFROMSERVER,
	"FTESurf Patch 2487: pose skeletal models (players, ragdolls, doors, viewmodels) on the GPU, as OpenGL does. 0 poses them "
	"on the CPU and streams every vertex in every pass, as Vulkan did before.");
//FTESurf Patch 2951: on. Only neighbours with one program share a layout, and there were few before draws were grouped by pipeline
cvar_t vk_partial_push = CVARD("vk_partial_push", "1", "Vulkan only: 1 tells the graphics card only which of a draw's textures and values changed. 0 sends them all for each draw; -1 also counts them (vk_partial_push_stats).");
cvar_t vk_world_index_cache = CVARD("vk_world_index_cache", "0", "Cache exact nonconsecutive Source world index lists in coherent GPU-local buffers (experimental).");
cvar_t vk_draw_census = CVARD("vk_draw_census", "0", "Count Vulkan draws and indices by view and geometry kind. Read and reset with vk_draw_census_dump and r_viewstats.");
cvar_t vk_compact_ubo = CVARD("vk_compact_ubo", "1", "Pack streaming uniform blocks at the device's alignment instead of padding every block to 256 bytes. Takes effect on the next frame.");
static size_t vk_uniform_align;
static struct { double draws, indices; } vk_draw_counts[3][3];
static unsigned int vk_census_views, vk_nested_refract, vk_nested_black;
static const model_t *vk_refract_world;
static unsigned int vk_refract_frame, vk_refract_server, vk_refract_epoch;
static VkCommandBuffer vk_refract_writer;
extern qboolean vk_scene_census;

// Diagnostic only: test order-preserving runs, not a claim that all draws can instance.
// This intentionally ignores per-instance transforms, lighting and baked colour addresses.
typedef struct
{
	const void *list, *model, *skin, *envmap, *fog;
	VkPipeline pipeline;
	VkBuffer coord, indices, texcoord, normals;
	VkDeviceSize coordoffset, indexoffset, texcoordoffset, normaloffset;
	unsigned int firstvertex, firstindex, indexcount, colourformat, flags;
} vk_prop_run_key_t;
static struct
{
	vk_prop_run_key_t last;
	unsigned int serial;
	double rigid, depthwrite, blended, streamed, eligible, repeat, baked;
} vk_prop_runs[3];
static unsigned int vk_prop_run_serial;
static const batch_t *vk_census_list;

void VKBE_DrawCensus_f(void)
{
	static const char *const names[] = {"main", "3D sky", "other nested"};
	extern void VK_UploadCensus(void);
	const double n = vk_census_views ? vk_census_views : 1;
	unsigned int v;
	Con_Printf("vk_draw_census: %u main views; means per main view (draws / indices); streaming UBO alignment %u bytes\n", vk_census_views, (unsigned int)vk_uniform_align);
	for (v = 0; v < countof(vk_draw_counts); ++v)
	{
		Con_Printf("  %s: world %.1f/%.0f alias %.1f/%.0f other %.1f/%.0f\n", names[v],
			vk_draw_counts[v][0].draws/n, vk_draw_counts[v][0].indices/n,
			vk_draw_counts[v][1].draws/n, vk_draw_counts[v][1].indices/n,
			vk_draw_counts[v][2].draws/n, vk_draw_counts[v][2].indices/n);
		Con_Printf("    Source models: rigid %.1f, blended %.1f, depth-writing %.1f, streamed %.1f; instancing candidates %.1f (baked %.1f), adjacent savings %.1f\n",
			vk_prop_runs[v].rigid/n, vk_prop_runs[v].blended/n, vk_prop_runs[v].depthwrite/n, vk_prop_runs[v].streamed/n,
			vk_prop_runs[v].eligible/n, vk_prop_runs[v].baked/n, vk_prop_runs[v].repeat/n);
	}
	Con_Printf("  rigid props: %u draws for %u instances\n", vk_rigid_draws, vk_rigid_instances);
	Con_Printf("  nested refract attempts: %u primary, %u black fallback\n", vk_nested_refract, vk_nested_black);
	vk_nested_refract = vk_nested_black = 0;
	VK_UploadCensus();
	vk_rigid_draws = vk_rigid_instances = 0;
	memset(vk_draw_counts, 0, sizeof(vk_draw_counts));
	memset(vk_prop_runs, 0, sizeof(vk_prop_runs));
	vk_census_views = 0;
}

static void VKBE_ClearWorldIndices(void);
#ifdef RTLIGHTS
static void VKBE_ClearSourceSunWorld(void);
static void VKBE_InvalidateSourceSunWorldVBO(const vbo_t *vbo);
#endif

// Small, append-only slabs: never overwrite bytes the GPU might still read.
// Cache by whole prop instance, so surfaces/LODs share their exact RGBA8 data.
#define VK_PROP_SLOTS 8192u
#define VK_PROP_SLAB (1u << 20)
#define VK_PROP_BUDGET (24u * VK_PROP_SLAB)
struct vk_prop_slab
{
	struct vk_prop_slab *next;
	VkDeviceMemory memory;
	VkBuffer buffer;
	qbyte *mapped;
	size_t used, size;
};
struct vk_prop_colour
{
	const qbyte *src;
	size_t bytes;
	VkBuffer buffer;
	VkDeviceSize offset;
};
static struct vk_prop_slab *vk_propslabs;
static struct vk_prop_colour *vk_propcolours;
static unsigned int vk_propentries;
static size_t vk_propmemory;
static uint64_t vk_prophits, vk_propmisses, vk_propstreambytes, vk_propcopiedbytes;
static qboolean vk_propnoslabs;

static void VKBE_DestroyPropSlab(void *ptr)
{
	struct vk_prop_slab *s = ptr;
	if (s->mapped)
		vkUnmapMemory(vk.device, s->memory);
	if (s->buffer)
		vkDestroyBuffer(vk.device, s->buffer, vkallocationcb);
	if (s->memory)
		vkFreeMemory(vk.device, s->memory, vkallocationcb);
}

void VKBE_ClearPropColours(void)
{
	while (vk_propslabs)
	{
		struct vk_prop_slab *s = vk_propslabs;
		vk_propslabs = s->next;
		VK_AtFrameEnd(VKBE_DestroyPropSlab, s, sizeof(*s));
		Z_Free(s);
	}
	Z_Free(vk_propcolours);
	vk_propcolours = NULL;
	vk_propentries = 0;
	vk_propmemory = 0;
	vk_prophits = vk_propmisses = vk_propstreambytes = vk_propcopiedbytes = 0;
	vk_propnoslabs = false;
	vk_refract_world = NULL;
	VKBE_ClearWorldIndices();
#ifdef RTLIGHTS
	VKBE_ClearSourceSunWorld(); // Surf_DeInit on new map and renderer restart.
#endif
}

void VKBE_PropCacheStats_f(void)
{
	Con_Printf("vk_prop_cache: %u props, %zu allocated bytes, %llu hits, %llu misses, %llu uploaded bytes, %llu streamed prop bytes\n",
		vk_propentries, vk_propmemory, (unsigned long long)vk_prophits, (unsigned long long)vk_propmisses,
		(unsigned long long)vk_propcopiedbytes, (unsigned long long)vk_propstreambytes);
}

static struct vk_prop_slab *VKBE_AllocResidentSlab(size_t bytes, VkBufferUsageFlags usage,
	struct vk_prop_slab **list, size_t *allocatedbytes, size_t budget, qboolean *unavailable)
{
	VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	VkMemoryRequirements req;
	struct vk_prop_slab s = {0}, *allocated;
	void *mapped;
	bi.size = max(VK_PROP_SLAB, bytes);
	bi.usage = usage;
	bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (*unavailable || bi.size > budget - *allocatedbytes ||
		vkCreateBuffer(vk.device, &bi, vkallocationcb, &s.buffer) != VK_SUCCESS)
		return NULL;
	vkGetBufferMemoryRequirements(vk.device, s.buffer, &req);
	ai.memoryTypeIndex = vk_find_memory_try(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	ai.allocationSize = req.size;
	if (ai.memoryTypeIndex == ~0u || req.size > budget - *allocatedbytes ||
		vkAllocateMemory(vk.device, &ai, vkallocationcb, &s.memory) != VK_SUCCESS ||
		vkBindBufferMemory(vk.device, s.buffer, s.memory, 0) != VK_SUCCESS ||
		vkMapMemory(vk.device, s.memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS)
	{
		VKBE_DestroyPropSlab(&s);
		*unavailable = true;
		return NULL;
	}
	s.mapped = mapped;
	s.size = bi.size;
	allocated = Z_Malloc(sizeof(*allocated));
	*allocated = s;
	allocated->next = *list;
	*list = allocated;
	*allocatedbytes += req.size;
	return allocated;
}

static qboolean VKBE_BindPropColours(const entity_t *e, const mesh_t *m, VkBuffer *buffer, VkDeviceSize *offset)
{
	const qbyte *src;
	uintptr_t base, slice;
	size_t bytes, drawbytes, first;
	unsigned int i;
	struct vk_prop_colour *entry;
	struct vk_prop_slab *slab;
	if (!e || !e->vertlightbytes || e->vertlightverts <= 0 || !m->numvertexes ||
		(size_t)e->vertlightverts > VK_PROP_BUDGET / sizeof(*m->colors4b_array) ||
		m->numvertexes > e->vertlightverts)
		return false;
	// The alias draw installed the baked-light slice only after it checked
	// this entity's lighting and LOD. Never cache unrelated mesh colours.
	src = e->vertlightbytes;
	base = (uintptr_t)src;
	slice = (uintptr_t)m->colors4b_array;
	bytes = (size_t)e->vertlightverts * sizeof(*m->colors4b_array);
	drawbytes = (size_t)m->numvertexes * sizeof(*m->colors4b_array);
	if (slice < base || slice - base > bytes - drawbytes || (slice - base) % sizeof(*m->colors4b_array))
		return false;
	first = slice - base;
	if (!vk_prop_cache.ival)
		goto stream;
	if (!vk_propcolours)
		vk_propcolours = Z_Malloc(VK_PROP_SLOTS * sizeof(*vk_propcolours));
	i = (unsigned int)((((uint64_t)base >> 4) * UINT64_C(0x9e3779b97f4a7c15)) >> 40);
	for (;; ++i)
	{
		entry = &vk_propcolours[i & (VK_PROP_SLOTS - 1)];
		if (entry->src == src && entry->bytes == bytes)
		{
			++vk_prophits;
			break;
		}
		if (entry->src)
			continue;
		++vk_propmisses;
		if (vk_propentries >= VK_PROP_SLOTS / 2)
			goto stream;
		slab = vk_propslabs;
		if (!slab || bytes > slab->size - slab->used)
			slab = VKBE_AllocResidentSlab(bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &vk_propslabs,
				&vk_propmemory, VK_PROP_BUDGET, &vk_propnoslabs);
		if (!slab)
			goto stream;
		// Coherent host writes precede the draw's queue submission; prior
		// draws only access the separate, already occupied ranges.
		memcpy(slab->mapped + slab->used, src, bytes);
		entry->src = src;
		entry->bytes = bytes;
		entry->buffer = slab->buffer;
		entry->offset = slab->used;
		slab->used += bytes;
		++vk_propentries;
		vk_propcopiedbytes += bytes;
		break;
	}
	*buffer = entry->buffer;
	*offset = entry->offset + first;
	return true;
stream:
	vk_propstreambytes += drawbytes;
	return false;
}

// Source BSP system meshes and their VBO-relative indices are immutable until
// Surf_DeInit. Both the main view and captures must match the complete key:
// a hash collision, PVS change, or translucent reordering must never reuse it.
#define VK_WORLD_INDEX_SLOTS 4096u
#define VK_WORLD_INDEX_BUDGET (8u * VK_PROP_SLAB)
struct vk_world_index
{
	const batch_t *batch;
	const vbo_t *vbo;
	mesh_t **mesh;
	unsigned int n, count;
	VkBuffer buffer;
	VkDeviceSize offset;
};
static struct vk_world_index *vk_worldindices;
static struct vk_prop_slab *vk_worldslabs;
static qboolean vk_worldnoslabs;
static unsigned int vk_worldentries;
static size_t vk_worldmemory;
static uint64_t vk_worldhits, vk_worldmisses, vk_worldwritten, vk_worldstreamed;

static void VKBE_ClearWorldIndices(void)
{
	unsigned int i;
	while (vk_worldslabs)
	{
		struct vk_prop_slab *s = vk_worldslabs;
		vk_worldslabs = s->next;
		VK_AtFrameEnd(VKBE_DestroyPropSlab, s, sizeof(*s));
		Z_Free(s);
	}
	if (vk_worldindices)
	{
		for (i = 0; i < VK_WORLD_INDEX_SLOTS; ++i)
			Z_Free(vk_worldindices[i].mesh);
		Z_Free(vk_worldindices);
		vk_worldindices = NULL;
	}
	vk_worldnoslabs = false;
	vk_worldentries = vk_worldmemory = 0;
	vk_worldhits = vk_worldmisses = vk_worldwritten = vk_worldstreamed = 0;
}

void VKBE_WorldIndexStats_f(void)
{
	Con_Printf("vk_world_index_cache: %u lists, %zu allocated bytes, %llu hits, %llu misses, %llu uploaded bytes, %llu streamed world bytes\n",
		vk_worldentries, vk_worldmemory, (unsigned long long)vk_worldhits, (unsigned long long)vk_worldmisses,
		(unsigned long long)vk_worldwritten, (unsigned long long)vk_worldstreamed);
}

static void BE_PackWorldIndices(index_t *dst, mesh_t **meshes, unsigned int n)
{
	unsigned int i;
	for (i = 0; i < n; ++i)
	{
		const mesh_t *m = meshes[i];
		const index_t *src = m->indexes;
		const unsigned int base = m->vbofirstvert, count = m->numindexes;
		unsigned int j = 0;
		// P2586: six is the most common count. Keep the actual winding
		// and indices, including when the mesh isn't a quad.
		if (count == 6)
		{
			for (; j < 6; ++j)
				dst[j] = src[j] + base;
			dst += 6;
			continue;
		}
		// Larger meshes dominate the bytes on terrain-heavy maps. Neither
		// end needs alignment beyond index_t. Don't read across the tail.
#if (defined(__SSE2__) || defined(_M_X64)) && sizeof_index_t == 2
		if (count >= 8)
		{
			const __m128i bias = _mm_set1_epi16((short)base);
			for (; j <= count - 8; j += 8)
			{
				__m128i v = _mm_loadu_si128((const __m128i *)(src + j));
				_mm_storeu_si128((__m128i *)(dst + j), _mm_add_epi16(v, bias));
			}
		}
#endif
		for (; j < count; ++j)
			dst[j] = src[j] + base;
		dst += count;
	}
}

static qboolean BE_ReuseWorldIndices(const batch_t *batch, const vbo_t *vbo, mesh_t **meshes,
	unsigned int n, unsigned int count, VkBuffer *buffer, VkDeviceSize *offset)
{
	const size_t bytes = (size_t)count * sizeof(index_t), keybytes = (size_t)n * sizeof(*meshes);
	uintptr_t key = (uintptr_t)batch >> 4;
	unsigned int i;
	struct vk_world_index *e;
	struct vk_prop_slab *slab;
	if (!vk_world_index_cache.ival || vk_worldnoslabs || !count || bytes > VK_WORLD_INDEX_BUDGET || n > 4096)
		goto stream;
	if (!vk_worldindices)
		vk_worldindices = Z_Malloc(VK_WORLD_INDEX_SLOTS * sizeof(*vk_worldindices));
	for (i = 0; i < n; ++i)
		key = (key ^ ((uintptr_t)meshes[i] >> 4)) * 16777619u;
	for (i = (unsigned int)(key ^ (key >> 16));; ++i)
	{
		e = &vk_worldindices[i & (VK_WORLD_INDEX_SLOTS-1)];
		if (!e->batch)
			break;
		if (e->batch == batch && e->vbo == vbo && e->n == n && e->count == count && !memcmp(e->mesh, meshes, keybytes))
		{
			++vk_worldhits;
			*buffer = e->buffer;
			*offset = e->offset;
			return true;
		}
	}
	++vk_worldmisses;
	if (vk_worldentries >= VK_WORLD_INDEX_SLOTS / 2)
		goto stream;
	slab = vk_worldslabs;
	if (!slab || bytes > slab->size - slab->used)
		slab = VKBE_AllocResidentSlab(bytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &vk_worldslabs,
			&vk_worldmemory, VK_WORLD_INDEX_BUDGET, &vk_worldnoslabs);
	if (!slab)
		goto stream;
	BE_PackWorldIndices((index_t *)(slab->mapped + slab->used), meshes, n);
	e->batch = batch;
	e->vbo = vbo;
	e->mesh = Z_Malloc(keybytes);
	memcpy(e->mesh, meshes, keybytes);
	e->n = n;
	e->count = count;
	*buffer = e->buffer = slab->buffer;
	*offset = e->offset = slab->used;
	slab->used += bytes;
	++vk_worldentries;
	vk_worldwritten += bytes;
	return true;
stream:
	vk_worldstreamed += bytes;
	return false;
}

#ifdef RTLIGHTS
static void VK_TerminateShadowMap(void);
#endif
void VKBE_BeginShadowmapFace(void);

static void R_DrawPortal(batch_t *batch, batch_t **blist, batch_t *depthmasklist[2], int portaltype, qboolean reflectnoents, qbyte *waterpvs, qboolean sourcewater, qboolean sharedwater);

// Only the latest contents of each shared water target can be reused.
#ifdef GLQUAKE
void R_SourceWaterViewBegin(batch_t **worldbatches, batch_t **entbatches);
void R_SourceWaterViewEnd(void);
qboolean R_SourceRefractIntoAir(const refdef_t *outer, const batch_t *batch, int portaltype, const plane_t *clip);
qboolean R_SourceWaterViewBatch(batch_t *batch, batch_t **capture, shader_t **shader, unsigned int *need);
qboolean R_SourceWaterLodCheap(const batch_t *batch);
qboolean R_SourceWaterViewMulti(void);	//P2505
qboolean GLR_BatchPlane(batch_t *batch, plane_t *out);
static qboolean sourcewaterview;
static unsigned int sourcewaterheld;

// The shared Source world plane owns a single pair of main-view targets.
// Each image keeps its own eye and rotation: staggered updates need not agree.
extern cvar_t r_captureparallax;
struct vk_water_history_key
{
	model_t *world;
	shader_t *shader;
	// P2571: an inline brush owns its mesh in local space. The entity slot itself
	// is recycled every frame. Changing either the transform or the clip mode
	// invalidates old captures even when the plane and mesh pointers match.
	const model_t *owner;
	int ownerkey;
	vec3_t origin, axis[3];
	float scale;
	qboolean multiplane;
	int server, viewentity, area, cluster, cluster2, flags, samples, mode, novis;
	unsigned int meshes, shadergen, batchgen, need, fbwidth, fbheight, rw, rh, tw, th;
	unsigned int msaa, depthformat, colourformat, sceneflags;
	qboolean noents, areabitsknown;
	qbyte areabits[MAX_MAP_AREA_BYTES];
	float plane[4];
	float projection[16];
	qboolean parallax;
};
struct vk_water_group
{
	double rendered;
	unsigned int reused;
	float eye[3], view[16], turn[16];
	float inverseW[4];
	qboolean depthvalid, shifted;
};
static struct
{
	struct vk_water_history_key key;
	// World meshes are immutable within a batch generation. Compare the entire
	// gathered list (both PVS unions), not just its first plane and length.
	mesh_t *members[1024];
	unsigned int frame, viewframe, views, turns, reused;
	struct vk_water_group refract, reflect;
} vk_water_history;

// A worldless CSQC view can still draw reflective entities. Count every
// top-level recording, not just those that supplied world batches. An earlier
// direct command buffer may submit after a later offscreen capture.
static void VKBE_WaterBeginView(unsigned int frame)
{
	if (vk_water_history.viewframe != frame)
	{
		vk_water_history.viewframe = frame;
		vk_water_history.views = 0;
	}
	if (++vk_water_history.views != 1)
		vk_water_history.key.world = NULL;
	vk_water_history.turns = vk_water_history.reused = sourcewaterheld = 0;
}
#endif
#define VK_WATER_PVS_BYTES 8192
struct vk_water_key
{
	plane_t plane;
	int width, height, type, mode, area, cluster, cluster2;
	unsigned int contents;
	qboolean noents;
};
static struct
{
	struct vk_water_key reflect, refract;
	qboolean reflectvalid, refractvalid;
	qbyte pvs[VK_WATER_PVS_BYTES], scratch[VK_WATER_PVS_BYTES];
} waterreuse;

#define MAX_TMUS 32

extern texid_t r_whiteimage, missing_texture_gloss, missing_texture_normal;
extern texid_t r_blackimage, r_blackcubeimage, r_whitecubeimage;
extern cvar_t r_envcubemap;
extern texid_t r_envcubemap_tex;	//FTESurf Patch 268 B: the $envcubemap sentinel cube (gl_shader.c)

static void BE_RotateForEntity (const entity_t *fte_restrict e, const model_t *fte_restrict mod);
static void VKBE_SetupLightCBuffer(dlight_t *l, vec3_t colour, vec3_t axis[3]);

#ifdef VK_EXT_debug_utils
static void DebugSetName(VkObjectType objtype, uint64_t handle, const char *name)
{
	if (vkSetDebugUtilsObjectNameEXT)
	{
		VkDebugUtilsObjectNameInfoEXT info =
		{
			VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT,
			NULL,
			objtype,
			handle,
			name?name:"UNNAMED"
		};
		vkSetDebugUtilsObjectNameEXT(vk.device, &info);
	}
}
#else
#define DebugSetName(t,h,n)
#endif

/*========================================== tables for deforms =====================================*/
#define frand() (rand()*(1.0/RAND_MAX))
#define FTABLE_SIZE		1024
#define FTABLE_CLAMP(x)	(((int)((x)*FTABLE_SIZE) & (FTABLE_SIZE-1)))
#define FTABLE_EVALUATE(table,x) (table ? table[FTABLE_CLAMP(x)] : frand()*((x)-floor(x)))
#define R_FastSin(x) r_sintable[FTABLE_CLAMP(x)]

static	float	r_sintable[FTABLE_SIZE];
static	float	r_triangletable[FTABLE_SIZE];
static	float	r_squaretable[FTABLE_SIZE];
static	float	r_sawtoothtable[FTABLE_SIZE];
static	float	r_inversesawtoothtable[FTABLE_SIZE];

static float *FTableForFunc ( unsigned int func )
{
	switch (func)
	{
		case SHADER_FUNC_SIN:
			return r_sintable;

		case SHADER_FUNC_TRIANGLE:
			return r_triangletable;

		case SHADER_FUNC_SQUARE:
			return r_squaretable;

		case SHADER_FUNC_SAWTOOTH:
			return r_sawtoothtable;

		case SHADER_FUNC_INVERSESAWTOOTH:
			return r_inversesawtoothtable;
	}

	//bad values allow us to crash (so I can debug em)
	return NULL;
}

static void FTable_Init(void)
{
	unsigned int i;
	double t;
	for (i = 0; i < FTABLE_SIZE; i++)
	{
		t = (double)i / (double)FTABLE_SIZE;

		r_sintable[i] = sin(t * 2*M_PI);

		if (t < 0.25)
			r_triangletable[i] = t * 4.0;
		else if (t < 0.75)
			r_triangletable[i] = 2 - 4.0 * t;
		else
			r_triangletable[i] = (t - 0.75) * 4.0 - 1.0;

		if (t < 0.5)
			r_squaretable[i] = 1.0f;
		else
			r_squaretable[i] = -1.0f;

		r_sawtoothtable[i] = t;
		r_inversesawtoothtable[i] = 1.0 - t;
	}
}

typedef vec3_t mat3_t[3];
static mat3_t axisDefault={{1, 0, 0},
					{0, 1, 0},
					{0, 0, 1}};

static void Matrix3_Transpose (mat3_t in, mat3_t out)
{
	out[0][0] = in[0][0];
	out[1][1] = in[1][1];
	out[2][2] = in[2][2];

	out[0][1] = in[1][0];
	out[0][2] = in[2][0];
	out[1][0] = in[0][1];
	out[1][2] = in[2][1];
	out[2][0] = in[0][2];
	out[2][1] = in[1][2];
}
static void Matrix3_Multiply_Vec3 (const mat3_t a, const vec3_t b, vec3_t product)
{
	product[0] = a[0][0]*b[0] + a[0][1]*b[1] + a[0][2]*b[2];
	product[1] = a[1][0]*b[0] + a[1][1]*b[1] + a[1][2]*b[2];
	product[2] = a[2][0]*b[0] + a[2][1]*b[1] + a[2][2]*b[2];
}

static int Matrix3_Compare(const mat3_t in, const mat3_t out)
{
	return !memcmp(in, out, sizeof(mat3_t));
}

/*================================================*/

//dlight-specific constant-buffer
typedef struct
{
	float l_cubematrix[16];
	vec3_t l_lightposition; float padl1;
	vec3_t l_colour; float pad2;
	vec3_t l_lightcolourscale; float l_lightradius;
	vec4_t l_shadowmapproj;
	vec2_t l_shadowmapscale; vec2_t pad3;
	vec4_t l_sourceattn;	// FTESurf Patch 2201: GL's P2189 Source falloff c, l, q, 4/r (0: 1-d^2/r^2)
} vkcbuf_light_t;

//entity-specific constant-buffer
typedef struct
{
	float m_modelviewproj[16];
	float m_model[16];
	float m_modelinv[16];
	vec3_t e_eyepos;
	float e_time;
	vec3_t e_light_ambient; float e_unlit_exposure; // shares the previously unused std140 padding slot
	vec3_t e_light_dir;		float e_noshadowrecv;	// FTESurf Patch 2845: VKBE_NoShadowRecv
	vec3_t e_light_mul;		float pad3;
	vec4_t e_lmscale[4];
	vec3_t e_uppercolour;	float pad4;
	vec3_t e_lowercolour;	float source_lightmap;
	vec3_t e_glowmod;		float source_envscale;
	vec4_t e_colourident;
	vec4_t w_fogcolours;
	float w_fogdensity;		float w_fogdepthbias;	vec2_t w_depthprojection;
	// Extra live uniforms for ftesurf_snow; the shipped blob prefix is unchanged.
	vec4_t snow_settings[6];
	vec4_t w_source_sunlm; // linear direct sun RGB; w is the lightmap storage scale
	vec4_t w_fogradial;
	vec4_t rampwear_settings;
	vec4_t rampwear_debug;
	vec4_t w_user[16];	// r_refdef.userdata (CSQC VF_USERDATA)
	vec4_t e_light_ambientcube[6];	// shaders/vulkan/sys/defs.h: append only
	vec4_t e_srclight[SRCLIGHT_VEC4S];
	vec4_t e_vlscale;
	vec4_t knife_settings[3];	// knife_finish's live cvars (VKBE_KnifeUniforms)
	vec4_t w_fogsource;	// FTESurf Patch 2181: x 1 = Source's fog blend (GL's w_fog[1].z, P2173)
	vec4_t w_vhvsun;	// FTESurf Patch 2200: r_shadows_vhvsun (GL's P1780 Strata .vhv sun), w: hl2_detail_dist
	float m_taareproj[16];	// TAA post pass; also water's per-group turns on scene draws
	float m_taareprojfar[16];
	vec4_t e_taaparams;
	vec4_t e_taasize;	// xy: the scene's size in pixels (GL's e_sourcesize)
	vec4_t snow_style, snow_motion, snow_spin;	// Appended so older shader offsets stay fixed.
	vec4_t w_mapsettings;	// FTESurf Patch 2929: r_cheapwaterstart, r_cheapwaterend, r_bloom_mapscale
} vkcbuf_entity_t;

/*FTESurf Patch 2203: r_taa's uniforms (vk_init.c VK_TAA_Pass), copied into the entity block only while its pass draws;
  other programs never read them.*/
static struct
{
	qboolean active;
	float reproj[16], reprojfar[16];
	vec4_t params, size;
} vkbe_taa;

#define VK_FALLBACK_VERTICES 65536u

enum
{
	VK_BUFF_POS,
	VK_BUFF_TC,
	VK_BUFF_COL,
	VK_BUFF_LMTC,
	VK_BUFF_NORM,
	VK_BUFF_SDIR,
	VK_BUFF_TDIR,
	VK_BUFF_MAX,	// the bindings every draw fills
	// FTESurf Patch 2487: bone indices and weights, read only by a program with SKELETAL (VKBE_BindBones)
	VK_BUFF_BONENUMS = VK_BUFF_MAX,
	VK_BUFF_BONEWEIGHTS,
	VK_BUFF_ALL
};
#if MAX_BONES > 65536
#define VK_BONE_INDEX_FORMAT VK_FORMAT_R32G32B32A32_UINT
#elif MAX_BONES > 256
#define VK_BONE_INDEX_FORMAT VK_FORMAT_R16G16B16A16_UINT
#else
#define VK_BONE_INDEX_FORMAT VK_FORMAT_R8G8B8A8_UINT
#endif
#define VK_MAX_GPU_BONES 256	// makevulkanblob's MAX_GPU_BONES: 256 bones of 48 bytes fit any device's uniform range

typedef struct
{	//there should be only one copy of this struct for each thread that renders anything in vulkan.

	//descriptor sets are: 0) entity+light 1) batch textures + pass textures
	VkDescriptorSet descriptorsets[1];

	//commandbuffer state, to avoid redundant state changes.
	VkPipeline activepipeline;
	float depthbias[2];	//FTESurf Patch 2701: units, slope; set since activepipeline was bound
	float linewidth;	//FTESurf Patch 2842: likewise, 0 for not yet

	float depthrange;

} vkrendercontext_t;

typedef struct
{
	unsigned int inited;

	backendmode_t mode;
	unsigned int modepermutation;
	qboolean shadowpass;	// active render pass has only a depth attachment
	unsigned int flags;
	unsigned int forcebeflags;

	float	identitylighting;
	float	identitylightmap;
	float		curtime;
	const entity_t	*curentity;
	const dlight_t	*curdlight;
	shader_t	*curshader;
	shader_t	*depthonly;
	texnums_t	*curtexnums;
	vbo_t *batchvbo;
	batch_t *curbatch;
	batch_t dummybatch;
	vec4_t lightshadowmapproj;
	vec2_t lightshadowmapscale;

	unsigned int curlmode;
	shader_t	*shader_rtlight[LSHADER_MODES];
	shader_t	*shader_rtlight_group[2];
	shader_t	*shader_rtlight_lamps;	//FTESurf Patch 2762
	shader_t	*shader_rtlight_source[LSHADER_MODES], *active_rtlight;

	program_t			*programfixedemu[2];

	mesh_t		**meshlist;
	unsigned int nummeshes;

	unsigned int wbatch;
	unsigned int maxwbatches;
	batch_t *wbatches;

	VkDescriptorBufferInfo ubo_entity;
	VkDescriptorBufferInfo ubo_light;
	VkDescriptorBufferInfo ubo_bones;	//FTESurf Patch 2487: this draw's bone block (VKBE_BindBones)
	vec4_t lightinfo;	//org+radius

	VkBuffer staticbuf;	//holds fallback vertex info so we don't crash from it
	vk_poolmem_t staticbufmem;

	// The swapchain command buffer submits after the offscreen scene buffers.
	// Keep their destinations distinct, even for identical formats and sizes.
	texid_t tex_currentrender, tex_directrender;

	struct vk_water_targets
	{
		struct vk_rendertarg reflection, refraction;
	} water[R_MAX_RECURSE];	// indexed by the view that samples the captures, not by the child view
	qboolean watercapture;	// also set through portals traversed from a water capture
	struct vk_rendertarg rt_portal[R_MAX_RECURSE];	//the view through a `portalfbo` portal, per level of the view holding it
	struct vk_rendertarg rt_crepuscular;	// sun-ray mask (VKBE_DrawCrepuscularLight)
	shader_t *crepopaque, *crepsky, *crepscreen;
	texid_t tex_refraction;	// the current batch's water, portal, or screen-copy colour
	texid_t tex_ripplemap;

	vkrendercontext_t rc;

	struct shadowmaps_s
	{
		uint32_t width;
		uint32_t height;
		VkImage image;	//array. multiple allows for things to happen out of order, which should help to avoid barrier stalls.
		VkDeviceMemory memory;

		uint32_t seq;
		struct
		{
			VkFramebuffer framebuffer;
			image_t qimage;		//this is silly, but whatever.
			vk_image_t vimage;
		} buf[8];
	} shadow[2]; //omni, spot
	texid_t currentshadowmap;

	VkDescriptorSetLayout textureLayout;

#ifdef VK_KHR_acceleration_structure
	qboolean needtlas;	//frame delay, urgh...
	VkAccelerationStructureKHR tlas;
#endif
} vkbackend_t;

#define VERTEXSTREAMSIZE (1024*1024*2)	//2mb = 1 PAE jumbo page

#define DYNVBUFFSIZE 65536
#define DYNIBUFFSIZE 65536

static vecV_t tmpbuf[65536];	//max verts per mesh

static vkbackend_t shaderstate;

#ifdef RTLIGHTS
cvar_t vk_source_sun_volume = CVARFD("vk_source_sun_volume", "2", CVAR_NOTFROMSERVER, "Extended sun geometry selection: 0 full scan, 1 identical volumes, 2 also filter nearby volumes while moving. Materials and depth still update every frame.");
cvar_t vk_source_sun_batch = CVARFD("vk_source_sun_batch", "1", CVAR_NOTFROMSERVER, "Group compatible opaque world casters in the extended Source sun cascades. 0 draws each chunk separately.");
cvar_t vk_source_sun_debug = CVARD("vk_source_sun_debug", "0", "Vulkan Source sun mask, main view only: 0 off, 1 visible BSP casters (opaque and eligible cutouts), 2 also static-VBO opaque Source props. Diagnostic colours only.");
extern cvar_t vk_source_effects_active;
cvar_t vk_source_sun_world_chunks = CVARFD("vk_source_sun_world_chunks", "-1", CVAR_NOTFROMSERVER,
	"Light-culled Source BSP shadows: -1 automatic (all cascades for Vulkan full effects); 0 camera only; 1 old near cell; 2 all cascades without clamp; 3 all, depth clamp if supported.");
cvar_t vk_source_prop_shadows = CVARD("vk_source_prop_shadows", "-1", "Source shadow_control: visible rigid props cast on lightmapped world surfaces. -1: with vk_source_effects; 0: off; 1: on with r_shadows 2.");
cvar_t vk_source_live_sun = CVARD("vk_source_live_sun", "-1", "Strata sun cascades (split lightmaps or sky floor) on eligible opaque world surfaces. -1: with vk_source_effects; 0: off; 1: on with r_shadows 2.");
cvar_t vk_source_sun_doorways = CVARD("vk_source_sun_doorways", "1", "How many of the doorways and portals in view have live sun shadows of their own behind them, 1 to 3. The others are lit as the player's surroundings are, which is right for one that leads close by. Each more costs frame time.");	//FTESurf Patch 2934

static qboolean VKBE_SourceEffectEnabled(const cvar_t *mode)
{
	return mode->ival == -1 ? vk_source_effects_active.ival != 0 : mode->ival != 0;
}
cvar_t vk_source_sun_skipempty = CVARD("vk_source_sun_skipempty", "1", "A sun shadow map with nothing in it is not cleared. 0: cleared every frame.");	//FTESurf Patch 2949
cvar_t vk_source_sun_flipcull = CVARD("vk_source_sun_flipcull", "0", "Compare OpenGL's flipped material face selection in the prototype Source prop shadow pass.");
cvar_t vk_source_sun_animated = CVARFD("vk_source_sun_animated", "1", CVAR_NOTFROMSERVER, "Sun shadows from players (your own body too, with r_shadow_playershadows), animated props and other models, as OpenGL draws them. 0 static Source props only.");

struct vk_source_sun_atlas
{
	unsigned int size;
	VkFramebuffer framebuffer;
	VkDeviceMemory memory;
	vk_image_t image;
	image_t texture;
	double used;	//FTESurf Patch 2934
	VkDeviceSize bytes;	//FTESurf Patch 2927
};
static VkDeviceSize vk_sun_bytes;	//FTESurf Patch 2927: the video memory of every sun map there is

struct vk_source_sun_view
{
	program_t *program;
	texid_t atlas;
	VkDescriptorBufferInfo uniform;
	vec3_t eye;	//FTESurf Patch 2934
};

static struct vk_source_sun_view *vk_source_sun_view;
static qboolean vk_livesun_view;	// VKBE_LiveSunView

/*FTESurf Patch 2845: gl_backend.c BE_NoShadowRecv. 1 = takes no sun shadow; -1 = does, and its light was folded without
  the sun. Only programs drawn with the cascades read it, so there is no "are they live" here.*/
static float VKBE_NoShadowRecv(const entity_t *e)
{
	extern cvar_t r_shadows_viewmodel, r_shadows_sunfloor, r_shadows_propselfshadow;
	if ((e->flags & RF_NOSHADOWRECV) || ((e->flags & RF_WEAPONMODEL) && !r_shadows_viewmodel.ival))
		return 1;
	if (e->model && (e->model->engineflags & MDLF_SOURCEPITCH) && !(e->flags & RF_NOSHADOW))
	{
		if (r_shadows_propselfshadow.ival && r_shadows_sunfloor.vec4[0] + r_shadows_sunfloor.vec4[1] + r_shadows_sunfloor.vec4[2] > 0)
			return (e->flags & RF_LIGHTNOSUN) ? -1 : 0;
		return 1;
	}
	return 0;
}

static void VKBE_DestroySourceSunAtlas(struct vk_source_sun_atlas *atlas);
#endif

extern int be_maxpasses;

struct blobheader
{
	unsigned char blobmagic[4];
	unsigned int blobversion;
	unsigned int defaulttextures;	//s_diffuse etc flags
	unsigned int numtextures;		//s_t0 count
	unsigned int permutations;		//

	unsigned int cvarsoffset;
	unsigned int cvarslength;

	unsigned int vertoffset;
	unsigned int vertlength;
	unsigned int fragoffset;
	unsigned int fraglength;
};

static float VK_ShaderReadArgument(const char *arglist, const char *arg, char type, qbyte size, void *out)
{
	qbyte i;
	const char *var;
	int arglen = strlen(arg);

	//grab an argument instead, otherwise 0
	var = arglist;
	while((var = strchr(var, '#')))
	{
		if (!Q_strncasecmp(var+1, arg, arglen))
		{
			qboolean value = var[1+arglen] == '=';
			if (value || var[1+arglen] == '#' || !var[1+arglen])
			{
				// Blob values immediately follow variable-length names. Even a
				// single #TWICE or #GAIN argument may start at an odd address.
				if (value)
					var += arglen+2;
				if (value && !strncmp(var, "MP_", 3))
					return 0;	//P2760: the draw brings it (Shader_ShareTints); the program keeps its default
				for (i = 0; i < size; i++)
				{
					char *end;
					if (value)
						while (*var == ' ' || *var == '\t' || *var == ',')
							var++;
					if (type == 'F')
					{
						float f = value ? strtod(var, &end) : 1;
						f = BigFloat(f);
						memcpy((qbyte *)out + i*sizeof(f), &f, sizeof(f));
					}
					else
					{
						int n = value ? strtol(var, &end, 0) : 1;
						n = BigLong(n);
						memcpy((qbyte *)out + i*sizeof(n), &n, sizeof(n));
					}
					if (value)
						var = end;
				}
				return 1;
			}
		}
		var++;
	}
	return 0;	//not present.
}

#if 0
//this should use shader pass flags, but those are specific to the shader, not the program, which makes this awkward.
static VkSampler VK_GetSampler(unsigned int flags)
{
	static VkSampler ret;
	qboolean clamptoedge = flags & IF_CLAMP;
	VkSamplerCreateInfo lmsampinfo = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
	if (ret)
		return ret;

	if (flags & IF_LINEAR)
	{
		lmsampinfo.minFilter = lmsampinfo.magFilter = VK_FILTER_LINEAR;
		lmsampinfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
	}
	else if (flags & IF_NEAREST)
	{
		lmsampinfo.minFilter = lmsampinfo.magFilter = VK_FILTER_NEAREST;
		lmsampinfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	}
	else
	{
		int *filter = (flags & IF_UIPIC)?vk.filterpic:vk.filtermip;
		if (filter[0])
			lmsampinfo.minFilter = VK_FILTER_LINEAR;
		else
			lmsampinfo.minFilter = VK_FILTER_NEAREST;
		if (filter[1])
			lmsampinfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
		else
			lmsampinfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		if (filter[2])
			lmsampinfo.magFilter = VK_FILTER_LINEAR;
		else
			lmsampinfo.magFilter = VK_FILTER_NEAREST;
	}

	lmsampinfo.addressModeU = clamptoedge?VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:VK_SAMPLER_ADDRESS_MODE_REPEAT;
	lmsampinfo.addressModeV = clamptoedge?VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:VK_SAMPLER_ADDRESS_MODE_REPEAT;
	lmsampinfo.addressModeW = clamptoedge?VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:VK_SAMPLER_ADDRESS_MODE_REPEAT;
	lmsampinfo.mipLodBias = 0.0;
	lmsampinfo.anisotropyEnable = (flags & IF_NEAREST)?false:(vk.max_anistophy > 1);
	lmsampinfo.maxAnisotropy = vk.max_anistophy;
	lmsampinfo.compareEnable = VK_FALSE;
	lmsampinfo.compareOp = VK_COMPARE_OP_NEVER;
	lmsampinfo.minLod = vk.mipcap[0];	//this isn't quite right
	lmsampinfo.maxLod = vk.mipcap[1];
	lmsampinfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
	lmsampinfo.unnormalizedCoordinates = VK_FALSE;
	VkAssert(vkCreateSampler(vk.device, &lmsampinfo, NULL, &ret));

	return ret;
}
#endif

//creates the layout stuff for the prog.
static void VK_FinishProg(program_t *prog, const char *name)
{
	{
		VkDescriptorSetLayout desclayout;
		VkDescriptorSetLayoutCreateInfo descSetLayoutCreateInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
		VkDescriptorSetLayoutBinding dbs[5+MAX_TMUS], *db = dbs;
		VkShaderStageFlags samplerstages = VK_SHADER_STAGE_FRAGMENT_BIT;
		uint32_t i;
		// Falling snow reads roof heights, deep snow reads pressure and light.
		if (!strcmp(name, "ftesurf_snow") || !strcmp(name, "ftesurf_snowpatch2"))
			samplerstages |= VK_SHADER_STAGE_VERTEX_BIT;
		//VkSampler samp = VK_GetSampler(0);

		db->binding = db-dbs;
		db->descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		db->descriptorCount = 1;
		db->stageFlags = VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT;
		db->pImmutableSamplers = NULL;
		db++;

		db->binding = db-dbs;
		db->descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		db->descriptorCount = 1;
		db->stageFlags = VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT;
		db->pImmutableSamplers = NULL;
		db++;

#ifdef VK_KHR_acceleration_structure
		if (prog->rayquery)
		{
			db->binding = db-dbs;
			db->descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
			db->descriptorCount = 1;
			db->stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
			db->pImmutableSamplers = NULL;
			db++;
		}
#endif

		for (i = 0; i < 32; i++)
		{
			if (!(prog->defaulttextures & (1u<<i)))
				continue;
			db->binding = db-dbs;
			db->descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			db->descriptorCount = 1;
			db->stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
			db->pImmutableSamplers = NULL;//&samp;
			db++;
		}

		for (i = 0; i < prog->numsamplers; i++)
		{
			db->binding = db-dbs;
			db->descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			db->descriptorCount = 1;
			db->stageFlags = samplerstages;
			db->pImmutableSamplers = NULL;//&samp;
			db++;
		}

		if (VKBE_IsRigidProgram(name))
		{
			db->binding = db-dbs;
			db->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			db->descriptorCount = 1;
			db->stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
			db->pImmutableSamplers = NULL;
			db++;
		}
#ifdef SKELETALMODELS
		else if (prog->supportedpermutations & PERMUTATION_SKELETAL)
		{	//FTESurf Patch 2487: makevulkanblob's boneblock, numbered after the samplers
			db->binding = db-dbs;
			db->descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			db->descriptorCount = 1;
			db->stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
			db->pImmutableSamplers = NULL;
			db++;
		}
#endif
		descSetLayoutCreateInfo.bindingCount = db-dbs;
		descSetLayoutCreateInfo.pBindings = dbs;
		if (vk.khr_push_descriptor)
			descSetLayoutCreateInfo.flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
		VkAssert(vkCreateDescriptorSetLayout(vk.device, &descSetLayoutCreateInfo, NULL, &desclayout));
		prog->desclayout = desclayout;
	}

	{
		VkDescriptorSetLayout sets[2] = {prog->desclayout, VK_NULL_HANDLE};
#ifdef VK_KHR_ray_query
		sets[1] = vk.raysetlayout;
#endif
		VkPipelineLayout layout;
		VkPushConstantRange push[1];
		VkPipelineLayoutCreateInfo pipeLayoutCreateInfo = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
		push[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		push[0].offset = 0;
		push[0].size = prog->vktints ? sizeof(vec4_t) * (1 + MATERIAL_TINT_COUNT) : sizeof(vec4_t);	//P2760: sys/source_tints.h
		if (VKBE_IsLampProgram(name))
			push[0].size = 128;	//FTESurf Patch 2762: vk_rt_lamps.h, all that Vulkan promises

		pipeLayoutCreateInfo.flags = 0;
		pipeLayoutCreateInfo.setLayoutCount = prog->materialquery ? 2 : 1;
		pipeLayoutCreateInfo.pSetLayouts = sets;
		pipeLayoutCreateInfo.pushConstantRangeCount = prog->materialquery || prog->vktints || !strcmp(name, "fixedemu_flat") || VKBE_IsRefractProgram(name) || VKBE_IsLampProgram(name);
		pipeLayoutCreateInfo.pPushConstantRanges = push;
		VkAssert(vkCreatePipelineLayout(vk.device, &pipeLayoutCreateInfo, vkallocationcb, &layout));
		prog->layout = layout;
	}
}

qboolean VK_LoadBlob(program_t *prog, void *blobdata, const char *name)
{
	//fixme: should validate that the offset+lengths are within the blobdata.
	struct blobheader *blob = blobdata;
	VkShaderModuleCreateInfo info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	VkShaderModule vert, frag;
	unsigned char *cvardata;

	if (blob->blobmagic[0] != 0xff || blob->blobmagic[1] != 'S' || blob->blobmagic[2] != 'P' || blob->blobmagic[3] != 'V')
	{
		Con_Printf(CON_ERROR"Blob %s is outdated\n", name);
		return false;	//bad magic.
	}
	if (blob->blobversion != 1)
	{
		Con_Printf(CON_ERROR"Blob %s is outdated\n", name);
		return false;
	}

	prog->supportedpermutations = blob->permutations;
#define VKPERMUTATION_RAYQUERY			(1u<<31)
#define VKPERMUTATION_MATERIALQUERY		(1u<<30)
	prog->materialquery = false;
	if ((blob->permutations&VKPERMUTATION_MATERIALQUERY) && !(blob->permutations&VKPERMUTATION_RAYQUERY))
		return false;
	if (blob->permutations&~((PERMUTATIONS-1)|VKPERMUTATION_RAYQUERY|VKPERMUTATION_MATERIALQUERY))
	{
		Con_Printf("Blob %s has unknown permutations\n", name);
		return false;
	}
	if (prog->supportedpermutations&VKPERMUTATION_RAYQUERY)
	{	//not really a permutation.
#ifndef VK_KHR_ray_query
		Con_Printf(CON_ERROR"Blob %s requires vk_khr_ray_query\n", name);
		return false;
#else
		if (!vk.khr_ray_query)
		{	//the actual spv extension. let compiling catch it?
			Con_Printf(CON_ERROR"Blob %s requires vk_khr_ray_query\n", name);
			return false;
		}
		if (!vk.khr_acceleration_structure)
		{	//what we're meant to be using to feed it... *sigh*
			Con_Printf(CON_ERROR"Blob %s requires vk_khr_acceleration_structure\n", name);
			return false;
		}
		if (blob->permutations&VKPERMUTATION_MATERIALQUERY)
		{
			if (!vk.raysetlayout) return false;
			prog->materialquery = true;
		}
		prog->supportedpermutations&=~(VKPERMUTATION_RAYQUERY|VKPERMUTATION_MATERIALQUERY);
		prog->rayquery = true;
#endif
	}
	else
		prog->rayquery = false;

	info.flags = 0;
	info.codeSize = blob->vertlength;
	info.pCode = (uint32_t*)((char*)blob+blob->vertoffset);
	VkAssert(vkCreateShaderModule(vk.device, &info, vkallocationcb, &vert));
	DebugSetName(VK_OBJECT_TYPE_SHADER_MODULE, (uint64_t)vert, name);

	info.flags = 0;
	info.codeSize = blob->fraglength;
	info.pCode = (uint32_t*)((char*)blob+blob->fragoffset);
	VkAssert(vkCreateShaderModule(vk.device, &info, vkallocationcb, &frag));
	DebugSetName(VK_OBJECT_TYPE_SHADER_MODULE, (uint64_t)frag, name);

	prog->vert = vert;
	prog->frag = frag;
	prog->numsamplers = blob->numtextures;
	prog->defaulttextures = blob->defaulttextures;

	if (blob->cvarslength)
	{
		prog->cvardata = BZ_Malloc(blob->cvarslength);
		prog->cvardatasize = blob->cvarslength;
		memcpy(prog->cvardata, (char*)blob+blob->cvarsoffset, blob->cvarslength);
	}
	else
	{
		prog->cvardata = NULL;
		prog->cvardatasize = 0;
	}

	//go through the cvars and a) validate them. b) create them with the right defaults.
	//FIXME: validate
	prog->sourcecutoutcoverage = false;
	prog->sourcelinearblend = false;
	prog->vktints = false;
	for (cvardata = prog->cvardata; cvardata < prog->cvardata + prog->cvardatasize; )
	{
		unsigned char type = cvardata[2], size = cvardata[3]-'0';
		const char *cvarname;
		cvar_t *var;

		cvardata += 4;
		cvarname = cvardata;
		cvardata += strlen(cvarname)+1;

		if (type >= 'A' && type <= 'Z')
		{	//args will be handled by the blob loader.
			//the blob contains default values, overwrite them with the user's preferences...
			VK_ShaderReadArgument(name, cvarname, type, size, cvardata);
			if (type == 'B' && size == 1 && !strcmp(cvarname, "linearblend"))
				prog->sourcelinearblend = true;
			if (type == 'I' && size == 1 && !strcmp(cvarname, "tints"))
			{	//P2760: which of its tints come with the draw
				int bits = (strstr(name, "#COLOR=MP_") ? 1 : 0) | (strstr(name, "#ENVCONTRAST=MP_") ? 2 : 0) |
					(strstr(name, "#ENVTINT=MP_") ? 4 : 0) | (strstr(name, "#ENVSAT=MP_") ? 8 : 0);
				prog->vktints = true;	//even for none of them: the block is in the module, so in the layout, and is to be set
				bits = BigLong(bits);
				memcpy(cvardata, &bits, sizeof(bits));
			}
			if (type == 'B' && size == 1 && !strcmp(cvarname, "cutoutcoverage") &&
				(cvardata[0] || cvardata[1] || cvardata[2] || cvardata[3]))
			{
				const size_t detailnamelen = sizeof("vmt/detail") - 1;
				if (strcspn(name, "#") == detailnamelen && !strncmp(name, "vmt/detail", detailnamelen))
					prog->sourcecutoutcoverage = true;	// P2849: a see-through atlas too (detail.glsl)
				else
				{
					int masklt = 0;
					VK_ShaderReadArgument(name, "masklt", 'B', 1, &masklt);
					prog->sourcecutoutcoverage = masklt != 0;
				}
			}
		}
		else
		{
			var = Cvar_FindVar(cvarname);
			if (var)
				var->flags |= CVAR_SHADERSYSTEM;	//just in case
			else
			{
				union
				{
					int i;
					float f;
				} u;
				char value[128];
				uint32_t i;
				*value = 0;
				for (i = 0; i < size; i++)
				{
					u.i = ((unsigned int)cvardata[i*4+0]<<24)|(cvardata[i*4+1]<<16)|(cvardata[i*4+2]<<8)|(cvardata[i*4+3]<<0);
					if (i)
						Q_strncatz(value, " ", sizeof(value));
					if (type == 'i' || type == 'b')
						Q_strncatz(value, va("%i", u.i), sizeof(value));
					else
						Q_strncatz(value, va("%f", u.f), sizeof(value));
				}
				Cvar_Get(cvarname, value, CVAR_SHADERSYSTEM, "GLSL Settings");
			}
		}
		cvardata += 4*size;
	}

	VK_FinishProg(prog, name);
	prog->name = Z_StrDup(name);
	prog->pipelines = NULL;	//generated as needed, depending on blend states etc.
	return true;
}
static void VKBE_ReallyDeleteProg(void *vprog)
{	//nothing else is refering to this data any more, its safe to obliterate it.
	program_t *prog = vprog;
	struct pipeline_s *pipe;
	while(prog->pipelines)
	{
		pipe = prog->pipelines;
		prog->pipelines = pipe->next;

		if (pipe->pipeline)
			vkDestroyPipeline(vk.device, pipe->pipeline, vkallocationcb);
		Z_Free(pipe);
	}
	if (prog->layout)
		vkDestroyPipelineLayout(vk.device, prog->layout, vkallocationcb);
	if (prog->desclayout)
		vkDestroyDescriptorSetLayout(vk.device, prog->desclayout, vkallocationcb);
	if (prog->vert)
		vkDestroyShaderModule(vk.device, prog->vert, vkallocationcb);
	if (prog->frag)
		vkDestroyShaderModule(vk.device, prog->frag, vkallocationcb);
}

void VKBE_DeleteProg(program_t *prog)
{
	//FTESurf Patch 2479: no helper may still be compiling for it, and what they built for it goes with it
	VKBE_WarmForget(prog);

	//schedule the deletes when its safe to do so.
	VK_AtFrameEnd(VKBE_ReallyDeleteProg, prog, sizeof(*prog));

	//clear stuff out so that the caller doesn't get confused.
	Z_Free(prog->cvardata);
	prog->cvardata = NULL;
	prog->pipelines = NULL;
	prog->layout = VK_NULL_HANDLE;
	prog->desclayout = VK_NULL_HANDLE;
	prog->vert = VK_NULL_HANDLE;
	prog->frag = VK_NULL_HANDLE;
}

static unsigned int VKBE_ApplyShaderBits(unsigned int bits)
{
	if (shaderstate.flags & (BEF_FORCEADDITIVE|BEF_FORCETRANSPARENT|BEF_FORCENODEPTH|BEF_FORCEDEPTHTEST|BEF_FORCEDEPTHWRITE|BEF_LINES))
	{
		if (shaderstate.flags & BEF_FORCEADDITIVE)
			bits = (bits & ~(SBITS_MISC_DEPTHWRITE|SBITS_BLEND_BITS|SBITS_ATEST_BITS))
						| (SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE);
		else if (shaderstate.flags & BEF_FORCETRANSPARENT)
		{
			if ((bits & SBITS_BLEND_BITS) == (SBITS_SRCBLEND_ONE|SBITS_DSTBLEND_ZERO) || !(bits & SBITS_BLEND_BITS) || (bits&SBITS_ATEST_GE128)) 	/*if transparency is forced, clear alpha test bits*/
				bits = (bits & ~(SBITS_MISC_DEPTHWRITE|SBITS_BLEND_BITS|SBITS_ATEST_BITS))
							| (SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA);
		}

		if (shaderstate.flags & BEF_FORCENODEPTH) 	/*EF_NODEPTHTEST dp extension*/
			bits |= SBITS_MISC_NODEPTHTEST;
		else
		{
			if (shaderstate.flags & BEF_FORCEDEPTHTEST)
				bits &= ~SBITS_MISC_NODEPTHTEST;
			if (shaderstate.flags & BEF_FORCEDEPTHWRITE)
				bits |= SBITS_MISC_DEPTHWRITE;
		}

		if (shaderstate.flags & BEF_LINES)
			bits |= SBITS_LINES;
	}
	return bits;
}

// As gl_backend.c's Shader_LightPass: r_lightmap and r_drawflat light flat white. args = the program.
static void VKBE_LightPassShader(struct shaderparsestate_s *ps, const char *shortname, const void *args)
{
	extern cvar_t r_drawflat;
	char script[256];
	Q_snprintfz(script, sizeof(script), "{\nprogram %s%s\n{\nnodepth\nblendfunc add\n}\n}",
		(const char *)args, (r_lightmap.ival || r_drawflat.ival) ? "#FLAT=1.0" : "");
	Shader_DefaultScript(ps, shortname, script);
}

#ifdef RTLIGHTS
/*FTESurf Patch 2184: GL sets r_strata_inpass where it sums those lights per pixel; Vulkan draws them in its light passes
  with GL's term (rtlight.glsl STRATASPEC), so it is 1 here too whenever lights are drawn. The hl2 plugin reads it at map
  load: 1 leaves them to the renderer, 0 bakes them as before.*/
static int vk_strata_inpass = -1;
//FTESurf Patch 2184: GL's GLBE_SpecScale (P2171): a Strata specular-only light has its own strength; other lights keep gl_specular
static float VKBE_SpecScale(const dlight_t *dl)
{
	extern cvar_t gl_specular, r_source_specularonly;
	return (dl && (dl->flags & LFLAG_SOURCE_RT) && !dl->lightcolourscales[0] && !dl->lightcolourscales[1]) ?
		r_source_specularonly.value : gl_specular.value;
}
static void VKBE_StrataInpass(int on)
{
	extern cvar_t r_strata_inpass;
	if (on != vk_strata_inpass)
	{
		vk_strata_inpass = on;
		Cvar_ForceSet(&r_strata_inpass, on ? "1" : "0");
	}
}
#endif

static void VKBE_ScreenWaterReset(void);
#ifdef VK_KHR_ray_query
static void VMR_Init(void);
#endif
void VKBE_Init(void)
{
	int i;
	char *c;

	sh_config.pDeleteProg = VKBE_DeleteProg;

	be_maxpasses = 1;
	memset(&shaderstate, 0, sizeof(shaderstate));
	VKBE_ScreenWaterReset();	//FTESurf Patch 2490: its textures went with the last renderer
#ifdef VK_KHR_ray_query
	VMR_Init();
#endif
	shaderstate.inited = true;
	for (i = 0; i < MAXRLIGHTMAPS; i++)
		shaderstate.dummybatch.lightmap[i] = -1;

	shaderstate.identitylighting = 1;
	shaderstate.identitylightmap = 1;
#ifdef RTLIGHTS
	{	//FTESurf Patch 2184: before the first map loads, as GL's (P2171), so the hl2 plugin knows not to bake the fill lights
		unsigned int Sh_LightIgnoreFlags(void);
		vk_strata_inpass = -1;
		VKBE_StrataInpass(!!(Sh_LightIgnoreFlags() & (LFLAG_REALTIMEMODE|LFLAG_NORMALMODE)));
	}
	{	//FTESurf Patch 3002: the config was read before the renderer was known, which left the blob under the real shadow
		extern cvar_t r_shadows;
		Sh_ShadowModeChanged(&r_shadows);
	}
#endif

	//make sure the world draws correctly
	r_worldentity.shaderRGBAf[0] = 1;
	r_worldentity.shaderRGBAf[1] = 1;
	r_worldentity.shaderRGBAf[2] = 1;
	r_worldentity.shaderRGBAf[3] = 1;
	r_worldentity.axis[0][0] = 1;
	r_worldentity.axis[1][1] = 1;
	r_worldentity.axis[2][2] = 1;
	r_worldentity.light_avg[0] = 1;
	r_worldentity.light_avg[1] = 1;
	r_worldentity.light_avg[2] = 1;

	FTable_Init();

	shaderstate.depthonly = R_RegisterShader("depthonly", SUF_NONE, 
				"{\n"
					"program depthonly\n"
					"{\n"
						"depthwrite\n"
						"maskcolor\n"
					"}\n"
				"}\n");


	shaderstate.programfixedemu[0] = Shader_FindGeneric("fixedemu", QR_VULKAN);
	shaderstate.programfixedemu[1] = Shader_FindGeneric("fixedemu_flat", QR_VULKAN);

	R_InitFlashblends();

/*
	{
		VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
		VkDescriptorPoolSize dpisz[2];
		dpi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
		dpi.maxSets = 512;
		dpi.poolSizeCount = countof(dpisz);
		dpi.pPoolSizes = dpisz;

		dpisz[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		dpisz[0].descriptorCount = 2;

		dpisz[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		dpisz[1].descriptorCount = MAX_TMUS;

		VkAssert(vkCreateDescriptorPool(vk.device, &dpi, NULL, &shaderstate.texturedescpool));
	}
*/
	{
		struct stagingbuf lazybuf;
		void *buffer = VKBE_CreateStagingBuffer(&lazybuf, (sizeof(vec4_t) + 3*sizeof(vec3_t))*VK_FALLBACK_VERTICES, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
		vec4_t *col = buffer;
		vec3_t *norm = (vec3_t*)(col + VK_FALLBACK_VERTICES);
		vec3_t *sdir = norm + VK_FALLBACK_VERTICES;
		vec3_t *tdir = sdir + VK_FALLBACK_VERTICES;
		for (i = 0; i < VK_FALLBACK_VERTICES; i++)
		{
			Vector4Set(col[i], 1, 1, 1, 1);
			VectorSet(norm[i], 1, 0, 0);
			VectorSet(sdir[i], 0, 1, 0);
			VectorSet(tdir[i], 0, 0, 1);
		}
		shaderstate.staticbuf = VKBE_FinishStaging(&lazybuf, &shaderstate.staticbufmem);
	}


	c = vk_stagingbuffers.string;
	if (*c)
	{
		vk_usedynamicstaging = 0;
		while (*c)
		{
			if (*c == 'u')
				vk_usedynamicstaging |= 1u<<DB_UBO;
			else if (*c == 'e' || *c == 'i')
				vk_usedynamicstaging |= 1u<<DB_EBO;
			else if (*c == 'v')
				vk_usedynamicstaging |= 1u<<DB_VBO;
			else if (*c == '0')
				vk_usedynamicstaging |= 0;	//for explicly none.
			else
				Con_Printf("%s: unknown char %c\n", vk_stagingbuffers.string, *c);
			c++;
		}
	}
	else
		vk_usedynamicstaging = 0u;
}

static struct descpool *VKBE_CreateDescriptorPool(void)
{
	struct descpool *np = Z_Malloc(sizeof(*np));
	
	VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
	VkDescriptorPoolSize dpisz[4];
	dpi.flags = 0;
	dpi.maxSets = np->totalsets = 512;
	dpi.poolSizeCount = 0;
	dpi.pPoolSizes = dpisz;

	dpisz[dpi.poolSizeCount].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	dpisz[dpi.poolSizeCount].descriptorCount = 3*dpi.maxSets;	// entity, light and (P2487) bones
	dpi.poolSizeCount++;

	dpisz[dpi.poolSizeCount].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	dpisz[dpi.poolSizeCount].descriptorCount = MAX_TMUS*dpi.maxSets;
	dpi.poolSizeCount++;

	dpisz[dpi.poolSizeCount].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	dpisz[dpi.poolSizeCount].descriptorCount = dpi.maxSets;
	dpi.poolSizeCount++;

#ifdef VK_KHR_acceleration_structure
	if (vk.khr_acceleration_structure)
	{
		dpisz[dpi.poolSizeCount].type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
		dpisz[dpi.poolSizeCount].descriptorCount = dpi.maxSets;
		dpi.poolSizeCount++;
	}
#endif

	VkAssert(vkCreateDescriptorPool(vk.device, &dpi, NULL, &np->pool));

	return np;
}
static VkDescriptorSet VKBE_TempDescriptorSet(VkDescriptorSetLayout layout)
{
	VkDescriptorSet ret = VK_NULL_HANDLE;
	VkDescriptorSetAllocateInfo setinfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};

	if (vk.descpool->availsets == 0)
	{
		if (vk.descpool->next)
			vk.descpool = vk.descpool->next;
		else
			vk.descpool = vk.descpool->next = VKBE_CreateDescriptorPool();
		vkResetDescriptorPool(vk.device, vk.descpool->pool, 0);
		vk.descpool->availsets = vk.descpool->totalsets;
	}
	vk.descpool->availsets--;

	setinfo.descriptorPool = vk.descpool->pool;
	setinfo.descriptorSetCount = 1;
	setinfo.pSetLayouts = &layout;
	if (vkAllocateDescriptorSets(vk.device, &setinfo, &ret) != VK_SUCCESS)
		return VK_NULL_HANDLE;

	return ret;
}

static const struct
{
	const char *name;
	VkBufferUsageFlags usage;
	qboolean nomap;
	VkDeviceSize align;
} dynbuf_info[DB_MAX] =
{	//FIXME: set alignment properly.
	{"DB_VBO",	VK_BUFFER_USAGE_VERTEX_BUFFER_BIT},
	{"DB_EBO",	VK_BUFFER_USAGE_INDEX_BUFFER_BIT},
	{"DB_UBO",	VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT},
	{"DB_STAGING",	VK_BUFFER_USAGE_TRANSFER_SRC_BIT},
#ifdef VK_KHR_acceleration_structure
	{"DB_ACCELERATIONSTRUCT",	VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR|VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true, 256},
	{"DB_ACCELERATIONSCRATCH",	VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true},
	{"DB_ACCELERATIONMESHDATA",	VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT},
	{"DB_ACCELERATIONINSTANCE",	VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT},
#endif
};
// Streaming memory can exhaust the small host-visible device-local heap on
// discrete GPUs. If it does, keep direct streaming with ordinary host memory.
static void VKBE_CheckStreamingResult(VkResult result, const char *operation, enum dynbuf_e type, VkDeviceSize size)
{
	if (result != VK_SUCCESS)
		Sys_Error("Vulkan streaming %s for %s (%llu bytes): %s", operation, dynbuf_info[type].name,
			(unsigned long long)size, VK_VKErrorToString(result));
}

#define VK_STREAM_BLOCK (1u<<20)
// FTESurf Patch 2816: blocks made behind the loading card, for the first view that needs more than the frames' chains hold.
// The driver takes 0.4 to 3 ms for one, and each frame in flight asked for its own, of up to three kinds, in the same frames.
static struct dynbuffer *vk_streamspare[DB_MAX];
static struct dynbuffer *VKBE_AllocNewStreamingBuffer(struct dynbuffer **link, enum dynbuf_e type, VkDeviceSize minsize)
{
	VkBufferCreateInfo bufinf = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryRequirements mem_reqs;
	VkMemoryAllocateInfo memAllocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	VkMemoryAllocateFlagsInfo memAllocFlagsInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
	struct dynbuffer *n = Z_Malloc(sizeof(*n));
	VkResult result;
	qboolean usestaging = (vk_usedynamicstaging & (1u<<type))!=0;
	extern cvar_t r_spikes;
	const double start = r_spikes.ival ? Sys_DoubleTime() : 0;

	if (vk_streamspare[type] && link != &vk_streamspare[type] && minsize <= VK_STREAM_BLOCK)
	{
		Z_Free(n);
		n = vk_streamspare[type];
		vk_streamspare[type] = n->next;
		n->offset = n->flushed = 0;
		n->next = *link;
		*link = n;
		return n;
	}

	while(1)
	{
		bufinf.flags = 0;
		bufinf.size = n->size = VK_STREAM_BLOCK;
		bufinf.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		bufinf.queueFamilyIndexCount = 0;
		bufinf.pQueueFamilyIndices = NULL;

		while (bufinf.size < minsize)
			bufinf.size *= 2;

		n->size = bufinf.size;

		bufinf.usage = dynbuf_info[type].usage;
		if (type != DB_STAGING && usestaging)
		{
			//create two buffers, one staging/host buffer and one device buffer
			bufinf.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT;
			VKBE_CheckStreamingResult(vkCreateBuffer(vk.device, &bufinf, vkallocationcb, &n->devicebuf),
				"create device buffer", type, bufinf.size);
			DebugSetName(VK_OBJECT_TYPE_BUFFER, (uint64_t)n->devicebuf, dynbuf_info[type].name);
			bufinf.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
			VKBE_CheckStreamingResult(vkCreateBuffer(vk.device, &bufinf, vkallocationcb, &n->stagingbuf),
				"create staging buffer", type, bufinf.size);
			DebugSetName(VK_OBJECT_TYPE_BUFFER, (uint64_t)n->stagingbuf, "DB_AUTOSTAGING");

			vkGetBufferMemoryRequirements(vk.device, n->devicebuf, &mem_reqs);
			n->align = mem_reqs.alignment-1;
			memAllocInfo.allocationSize = mem_reqs.size;
			VKBE_CheckStreamingResult(VK_AllocateGpuMemory(mem_reqs.memoryTypeBits, &memAllocInfo, &n->devicememory),	//P2927
				"allocate device memory", type, memAllocInfo.allocationSize);
			DebugSetName(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)n->devicememory, "DB_AUTOSTAGING");
			VKBE_CheckStreamingResult(vkBindBufferMemory(vk.device, n->devicebuf, n->devicememory, 0),
				"bind device memory", type, memAllocInfo.allocationSize);

			n->renderbuf = n->devicebuf;
		}
		else
		{	//single buffer. we'll write directly to the buffer.
			VKBE_CheckStreamingResult(vkCreateBuffer(vk.device, &bufinf, vkallocationcb, &n->stagingbuf),
				"create streaming buffer", type, bufinf.size);
			DebugSetName(VK_OBJECT_TYPE_BUFFER, (uint64_t)n->stagingbuf, dynbuf_info[type].name);

			n->renderbuf = n->stagingbuf;
		}

		//now allocate some host-visible memory for the buffer that we're going to map.
		vkGetBufferMemoryRequirements(vk.device, n->stagingbuf, &mem_reqs);
		n->align = mem_reqs.alignment-1;
		memAllocInfo.allocationSize = mem_reqs.size;
		memAllocInfo.memoryTypeIndex = ~0;
		if (memAllocInfo.memoryTypeIndex == ~0 && dynbuf_info[type].nomap)
			memAllocInfo.memoryTypeIndex = vk_find_memory_try(mem_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
#ifdef __linux__
		// These three direct streams are CPU writes. On discrete NVIDIA,
		// scattered uniform fields and many short packed index runs can stall
		// on a mapped BAR, just like large dynamic vertex fills. Prefer cached
		// coherent memory; keep resident geometry and explicit staging untouched.
		if ((type == DB_VBO || type == DB_EBO || type == DB_UBO) &&
			n->renderbuf == n->stagingbuf && !*vk_stagingbuffers.string)
		{
			VkPhysicalDeviceProperties props;
			vkGetPhysicalDeviceProperties(vk.gpu, &props);
			if (props.vendorID == 0x10DE && props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
				memAllocInfo.memoryTypeIndex = vk_find_memory_try(mem_reqs.memoryTypeBits,
					VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
		}
#endif
		if (memAllocInfo.memoryTypeIndex == ~0 && n->renderbuf == n->stagingbuf)	//probably won't get anything, but whatever.
			memAllocInfo.memoryTypeIndex = vk_find_memory_try(mem_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		if (memAllocInfo.memoryTypeIndex == ~0)
			memAllocInfo.memoryTypeIndex = vk_find_memory_try(mem_reqs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
		if (memAllocInfo.memoryTypeIndex == ~0)
		{	//if we can't find any usable memory, force staging instead.
			vkDestroyBuffer(vk.device, n->stagingbuf, vkallocationcb);
			if (usestaging)
				Sys_Error("Unable to allocate buffer memory");
			usestaging = true;
			continue;
		}
		memAllocFlagsInfo.flags = 0;
		if (bufinf.usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT)
			memAllocFlagsInfo.flags |= VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
		if (memAllocFlagsInfo.flags)
			memAllocInfo.pNext = &memAllocFlagsInfo;
		result = vkAllocateMemory(vk.device, &memAllocInfo, vkallocationcb, &n->stagingmemory);
		if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY && !dynbuf_info[type].nomap)
		{
			// The first host-visible type can also be the preferred type. Exclude
			// any failed type explicitly and try the other host-visible choices.
			uint32_t types = mem_reqs.memoryTypeBits;
			while (result == VK_ERROR_OUT_OF_DEVICE_MEMORY)
			{
				uint32_t next;
				types &= ~(1u << memAllocInfo.memoryTypeIndex);
				next = vk_find_memory_try(types, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
				if (next == ~0u)
					break;
				memAllocInfo.memoryTypeIndex = next;
				result = vkAllocateMemory(vk.device, &memAllocInfo, vkallocationcb, &n->stagingmemory);
			}
		}
		if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY && dynbuf_info[type].nomap)
			result = VK_AllocateGpuMemory(mem_reqs.memoryTypeBits, &memAllocInfo, &n->stagingmemory);	//P2927
		VKBE_CheckStreamingResult(result, "allocate streaming memory", type, memAllocInfo.allocationSize);
		DebugSetName(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)n->stagingmemory, dynbuf_info[type].name);
		VKBE_CheckStreamingResult(vkBindBufferMemory(vk.device, n->stagingbuf, n->stagingmemory, 0),
			"bind streaming memory", type, memAllocInfo.allocationSize);

		if (dynbuf_info[type].nomap)
		{
			n->ptr = NULL;	//don't want to map this.
			n->stagingcoherent = true;
		}
		else
		{
			VKBE_CheckStreamingResult(vkMapMemory(vk.device, n->stagingmemory, 0, n->size, 0, &n->ptr),
				"map streaming memory", type, n->size);

			n->stagingcoherent = !!(vk.memory_properties.memoryTypes[memAllocInfo.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
		}
		n->next = *link;
		*link = n;
		if (start && link != &vk_streamspare[type])
			Con_Printf("Vulkan streaming block: %.2f ms %s %u KiB\n", (Sys_DoubleTime() - start) * 1000, dynbuf_info[type].name, (unsigned int)(n->size >> 10));
		return n;
	}
}
// Behind the loading card. What the frames took from it stays theirs, so later maps have little or nothing to add.
static void VKBE_StreamSpares(void)
{
	static const struct {enum dynbuf_e type; unsigned int count;} want[] = {{DB_VBO, 6}, {DB_EBO, 3}, {DB_UBO, 6}};
	unsigned int i, n;
	for (i = 0; i < countof(want); i++)
	{
		const struct dynbuffer *b;
		for (n = 0, b = vk_streamspare[want[i].type]; b; b = b->next)
			n++;
		for (; n < want[i].count; n++)
		{	// written once here: the first touch of fresh graphics memory is slow too
			struct dynbuffer *n2 = VKBE_AllocNewStreamingBuffer(&vk_streamspare[want[i].type], want[i].type, 0);
			if (n2->ptr)
				memset(n2->ptr, 0, n2->size);
		}
	}
}
static size_t VKBE_UniformSpan(size_t bytes)
{
	return (bytes + vk_uniform_align - 1) & ~(vk_uniform_align - 1);
}

static void *fte_restrict VKBE_AllocateStreamingSpace(enum dynbuf_e type, size_t datasize, VkBuffer *buf, VkDeviceSize *offset)
{	//FIXME: ubos need alignment
	struct dynbuffer *b = vk.dynbuf[type];
	void *ret;
	if (!b)
	{
		if (!vk.frame->dynbufs[type])
			VKBE_AllocNewStreamingBuffer(&vk.frame->dynbufs[type], type, datasize);
		b = vk.dynbuf[type] = vk.frame->dynbufs[type];
		b->offset = b->flushed = 0;
	}

	if (offset?	//urgh...
		b->offset + datasize > b->size:		//regular offsetable buffer...
		(b->offset || datasize > b->size))	//stoopid buffer space that must have the whole buffer to itself for some reason.
	{
		//flush the old one, just in case.
		if (!b->stagingcoherent)
		{
			VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
			range.offset = b->flushed;
			range.size = b->offset-b->flushed;
			range.memory = b->stagingmemory;
			vkFlushMappedMemoryRanges(vk.device, 1, &range);
		}

		if (b->devicebuf != VK_NULL_HANDLE)
		{
			struct vk_fencework *fence = VK_FencedBegin(NULL, 0);
			VkBufferCopy bcr = {0};
			bcr.srcOffset = b->flushed;
			bcr.dstOffset = b->flushed;
			bcr.size = b->offset-b->flushed;
			vkCmdCopyBuffer(fence->cbuf, b->stagingbuf, b->devicebuf, 1, &bcr);
			VK_FencedSubmit(fence);
		}

		if (!b->next)
			VKBE_AllocNewStreamingBuffer(&b->next, type, datasize);
		b = vk.dynbuf[type] = b->next;
		b->offset = 0;
		b->flushed = 0;
	}

	*buf = b->renderbuf;
	if (offset)
		*offset = b->offset;

	ret = (qbyte*)b->ptr + b->offset;
	b->offset += datasize;	//FIXME: alignment
	if (dynbuf_info[type].align)
	{
		b->offset += dynbuf_info[type].align;
		b->offset &= ~(dynbuf_info[type].align-1);
	}
	return ret;
}

//called when a new swapchain has been created.
//makes sure there's no nulls or anything.
void VKBE_InitFramePools(struct vkframe *frame)
{
	uint32_t i;
	for (i = 0; i < DB_MAX; i++)
		frame->dynbufs[i] = NULL;
	frame->descpools = vk.khr_push_descriptor?NULL:VKBE_CreateDescriptorPool();
	frame->raypool = VK_NULL_HANDLE;
	frame->rayset = VK_NULL_HANDLE;


	frame->numcbufs = 0;
	frame->maxcbufs = 0;
	frame->cbufs = NULL;
	/*{
		VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		cbai.commandPool = vk.cmdpool;
		cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cbai.commandBufferCount = frame->maxcbufs;
		VkAssert(vkAllocateCommandBuffers(vk.device, &cbai, frame->cbufs));
	}*/

	{
		VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
		VkAssert(vkCreateFence(vk.device,&fci,vkallocationcb,&frame->finishedfence));
	}
}

//called just before submits
//makes sure that our persistent-mapped memory writes can actually be seen by the hardware.
void VKBE_FlushDynamicBuffers(void)
{
	struct vk_fencework *fence = NULL;
	uint32_t i;
	struct dynbuffer *d;
	VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};

	for (i = 0; i < DB_MAX; i++)
	{
		d = vk.dynbuf[i];
		if (!d || d->flushed == d->offset)
			continue;

		if (!d->stagingcoherent)
		{
			range.offset = d->flushed;
			range.size = d->offset - d->flushed;
			range.memory = d->stagingmemory;
			vkFlushMappedMemoryRanges(vk.device, 1, &range);
		}

		if (d->devicebuf != VK_NULL_HANDLE)
		{	
			VkBufferCopy bcr = {0};
			bcr.srcOffset = d->flushed;
			bcr.dstOffset = d->flushed;
			bcr.size = d->offset - d->flushed;
			if (!fence)
				fence = VK_FencedBegin(NULL, 0);
			vkCmdCopyBuffer(fence->cbuf, d->stagingbuf, d->devicebuf, 1, &bcr);
		}
		d->flushed = d->offset;
	}

	if (fence)
		VK_FencedSubmit(fence);
}

void VKBE_Set2D(qboolean twodee)
{
	if (twodee)
		shaderstate.forcebeflags = BEF_FORCENODEPTH;
	else
		shaderstate.forcebeflags = 0;
	shaderstate.curtime = realtime;
}

#ifdef VK_KHR_acceleration_structure
static VkDeviceAddress VKBE_GetBufferDeviceAddress(VkBuffer buf)
{
	VkBufferDeviceAddressInfo info = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, buf};
	return vkGetBufferDeviceAddress(vk.device, &info);
}

#ifdef VK_KHR_ray_query
#include "vk_material_rays.h"
#endif

#ifdef VK_KHR_ray_query
/*FTESurf Patch 2935: r_shadow_raytrace's world. It was built again every frame, in the screen's commands, which are
  submitted after the scene's that ask it, and its barrier did not name the fragment shader. Built once a map now, and
  asked from the next frame on, as vk_material_rays.h.*/
static struct
{
	vmrscene_t scene;
	model_t *world;
	quint64_t serial;
	unsigned int batchgen;
} vk_shadowworld;

//The world's triangles, three points each. Without points only counts.
static size_t VKBE_ShadowWorldTriangles(const model_t *mod, vec3_t *out)
{
	size_t n = 0;
	int sno, i, k;
	for (sno = 0; sno < mod->nummodelsurfaces; sno++)
	{
		const msurface_t *surf = &mod->surfaces[sno+mod->firstmodelsurface];
		if (surf->flags & (SURF_DRAWSKY|SURF_DRAWTURB))
			continue;
		if (surf->mesh)
		{
			const mesh_t *mesh = surf->mesh;
			if (!mesh->xyz_array || !mesh->indexes)
				continue;
			for (i = 0; i+2 < mesh->numindexes; i+=3, n++)
				for (k = 0; out && k < 3; k++)
					VectorCopy(mesh->xyz_array[mesh->indexes[i+k]], out[n*3+k]);
		}
		else if (mod->surfedges && mod->edges)
			for (i = 2; i < surf->numedges; i++, n++)
				for (k = 0; out && k < 3; k++)
				{
					const int lindex = mod->surfedges[surf->firstedge + (k ? i-2+k : 0)];
					VectorCopy(mod->vertexes[mod->edges[abs(lindex)].v[lindex <= 0]].position, out[n*3+k]);
				}
	}
	return n;
}

static qboolean VKBE_BuildShadowWorld(const model_t *mod)
{
	VkCommandBuffer cmd = vk.rendertarg->cbuf;
	vmrscene_t *s = &vk_shadowworld.scene;
	vmrbuild_t bottom = {0}, top = {0};
	VkAccelerationStructureDeviceAddressInfoKHR address = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
	VkAccelerationStructureInstanceKHR *instance;
	VkAccelerationStructureGeometryTrianglesDataKHR *tri = &bottom.geom.geometry.triangles;
	VkAccelerationStructureGeometryInstancesDataKHR *instances = &top.geom.geometry.instances;
	vmrbuffer_t upload = {0}, scratch = {0};
	const VkDeviceSize mask = max(vk.rayscratchalign, 1)-1;
	VkDeviceSize bytes;
	void *mapped;
	int i;
	const size_t n = VKBE_ShadowWorldTriangles(mod, NULL);
	if (!n || n > (256u<<20)/(3*sizeof(vec3_t)))
		return false;
	bytes = sizeof(*instance) + n*3*sizeof(vec3_t);
	if (!VMR_Buffer(&upload, bytes, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT|VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, true) ||
		(upload.address & 15) || vkMapMemory(vk.device, upload.memory, 0, bytes, 0, &mapped) != VK_SUCCESS)
		goto fail;
	instance = mapped;
	memset(instance, 0, sizeof(*instance));
	VKBE_ShadowWorldTriangles(mod, (vec3_t*)(instance+1));

	bottom.geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
	tri->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
	tri->vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
	tri->vertexData.deviceAddress = upload.address+sizeof(*instance);
	tri->vertexStride = sizeof(vec3_t);
	tri->maxVertex = n*3-1;
	tri->indexType = VK_INDEX_TYPE_NONE_KHR;
	if (!VMR_Prepare(&bottom, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, n, &s->bottom, &s->blas))
		goto fail;
	address.accelerationStructure = s->blas;
	instance->accelerationStructureReference = vkGetAccelerationStructureDeviceAddressKHR(vk.device, &address);
	instance->mask = 0x01;
	instance->flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
	for (i = 0; i < 3; i++)
		instance->transform.matrix[i][i] = 1;
	top.geom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
	instances->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
	instances->data.deviceAddress = upload.address;
	if (!VMR_Prepare(&top, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, 1, &s->top, &s->tlas) ||
		!VMR_Buffer(&scratch, max(bottom.sizes.buildScratchSize,top.sizes.buildScratchSize)+mask, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false))
		goto fail;
	vkUnmapMemory(vk.device, upload.memory);
	VMR_Record(cmd, &bottom, (scratch.address+mask)&~mask, false);
	VMR_Record(cmd, &top, (scratch.address+mask)&~mask, true);
	VK_AtFrameEnd(VMR_FreeBuffer, &scratch, sizeof(scratch));
	VK_AtFrameEnd(VMR_FreeBuffer, &upload, sizeof(upload));
	Con_DPrintf("Vulkan ray traced shadows: built %u triangles, %.1f MiB\n", (unsigned int)n,
		(top.sizes.accelerationStructureSize+bottom.sizes.accelerationStructureSize)/1048576.0);
	return true;
fail:
	VMR_FreeBuffer(&scratch);
	VMR_FreeBuffer(&upload);
	VMR_Destroy(s);
	memset(s, 0, sizeof(*s));
	return false;
}

//Before the frame's first render pass.
static void VKBE_ShadowWorldFrame(void)
{
	extern cvar_t r_shadow_raytrace;
	model_t *world = vk.khr_ray_query && r_shadow_raytrace.ival ? r_worldentity.model : NULL;
	shaderstate.tlas = VK_NULL_HANDLE;
	if (vk_shadowworld.world && (vk_shadowworld.world != world || vk_shadowworld.serial != r_map_serial || vk_shadowworld.batchgen != r_batchgeneration))
	{
		if (vk_shadowworld.scene.tlas)
			VK_AtFrameEnd(VMR_Destroy, &vk_shadowworld.scene, sizeof(vk_shadowworld.scene));
		memset(&vk_shadowworld, 0, sizeof(vk_shadowworld));
	}
	if (vk_shadowworld.world)
		shaderstate.tlas = vk_shadowworld.scene.tlas;	//none: it could not be built
	else if (world && shaderstate.needtlas && world->loadstate == MLS_LOADED && world->surfaces && world->nummodelsurfaces)
	{
		vk_shadowworld.world = world;
		vk_shadowworld.serial = r_map_serial;
		vk_shadowworld.batchgen = r_batchgeneration;
		if (!VKBE_BuildShadowWorld(world))
			Con_Printf(CON_WARNING "Vulkan ray traced shadows: no usable world\n");
	}
	shaderstate.needtlas = false;
}
#endif
#endif

//called at the start of each frame
//resets the working dynamic buffers to this frame's storage, to avoid stepping on frames owned by the gpu
void VKBE_RestartFrame(void)
{
	uint32_t i;
	++vk_refract_epoch;
	vk_refract_writer = VK_NULL_HANDLE;
#ifdef RTLIGHTS
	vk.frame->source_sun_recorded = 0;
#endif
	for (i = 0; i < DB_MAX; i++)
		vk.dynbuf[i] = NULL;

	// Both uniform offsets and noncoherent flush boundaries must align.
	// Sample the cvar only when starting with empty storage for this frame.
	vk_uniform_align = max(vk_compact_ubo.ival ? 16 : 256,
		max(vk.limits.minUniformBufferOffsetAlignment, vk.limits.nonCoherentAtomSize));

	VKBE_ForgetBound();
	vk.descpool = vk.frame->descpools;
	if (vk.descpool)
	{
		vkResetDescriptorPool(vk.device, vk.descpool->pool, 0);
		vk.descpool->availsets = vk.descpool->totalsets;
	}
#ifdef RTLIGHTS
	for (i = 2; i < countof(vk.frame->source_sun_atlas); i++)	//FTESurf Patch 2934: the second doorway is long gone
		if (vk.frame->source_sun_atlas[i] && Sys_DoubleTime() - vk.frame->source_sun_atlas[i]->used > 30)
		{
			VKBE_DestroySourceSunAtlas(vk.frame->source_sun_atlas[i]);
			Z_Free(vk.frame->source_sun_atlas[i]);
			vk.frame->source_sun_atlas[i] = NULL;
		}
#endif

#ifdef VK_KHR_acceleration_structure
#ifdef VK_KHR_ray_query
	VMR_Frame();
	VKBE_ShadowWorldFrame();	//FTESurf Patch 2935
#endif
#endif
}

void VKBE_ShutdownFramePools(struct vkframe *frame)
{
	struct dynbuffer *db;
	struct descpool *dp;
	uint32_t i;

	if (frame->raypool)
		vkDestroyDescriptorPool(vk.device,frame->raypool,NULL);
	frame->raypool = VK_NULL_HANDLE;
	frame->rayset = VK_NULL_HANDLE;
	vk_refract_world = NULL;
#ifdef GLQUAKE
	vk_water_history.key.world = NULL;	// swapchain rebuild without full shutdown
#endif
#ifdef RTLIGHTS
	for (i = 0; i < countof(frame->source_sun_atlas); i++)
	{
		VKBE_DestroySourceSunAtlas(frame->source_sun_atlas[i]);
		Z_Free(frame->source_sun_atlas[i]);
	}
#endif
	for (i = 0; i < DB_MAX; i++)
	{
		while(vk_streamspare[i])
		{	//FTESurf Patch 2816: the spares go with the first frame
			db = vk_streamspare[i];
			vk_streamspare[i] = db->next;
			db->next = frame->dynbufs[i];
			frame->dynbufs[i] = db;
		}
		while(frame->dynbufs[i])
		{
			db = frame->dynbufs[i];
			vkDestroyBuffer(vk.device, db->stagingbuf, vkallocationcb);
			vkFreeMemory(vk.device, db->stagingmemory, vkallocationcb);
			if (db->devicebuf != VK_NULL_HANDLE)
			{
				vkDestroyBuffer(vk.device, db->devicebuf, vkallocationcb);
				vkFreeMemory(vk.device, db->devicememory, vkallocationcb);
			}
			frame->dynbufs[i] = db->next;
			Z_Free(db);
		}
	}

	while(frame->descpools)
	{
		dp = frame->descpools;
		vkDestroyDescriptorPool(vk.device, dp->pool, vkallocationcb);
		frame->descpools = dp->next;
		Z_Free(dp);
	}
}

#ifdef RTLIGHTS
static void VKBE_ClearSourceBatchCache(void);
static void VKBE_ShutdownSunKept(void);	//FTESurf Patch 2502
#endif

static void VKBE_RT2D_Shutdown(void);
void VKBE_Shutdown(void)
{
	VKBE_WarmFinish(true);	//FTESurf Patch 2479
#ifdef GLQUAKE
	memset(&vk_water_history, 0, sizeof(vk_water_history));
#endif
	VKBE_RT2D_Shutdown();
#ifdef RTLIGHTS
	if (vk_strata_inpass != -1)
		VKBE_StrataInpass(0);	//FTESurf Patch 2184: another renderer may follow
#endif
	if (!shaderstate.inited)
		return;

#ifdef RTLIGHTS
	VKBE_ClearSourceBatchCache();
	VKBE_ClearSourceSunWorld();
	VKBE_ShutdownSunKept();	//FTESurf Patch 2502
	memset(vk_sun_props, 0, sizeof(vk_sun_props));
	Sh_Shutdown();
#endif

	Shader_ReleaseGeneric(shaderstate.programfixedemu[0]);
	Shader_ReleaseGeneric(shaderstate.programfixedemu[1]);

	shaderstate.inited = false;
#ifdef VK_KHR_ray_query
	VMR_Shutdown();
	VMR_Destroy(&vk_shadowworld.scene);	//FTESurf Patch 2935
	memset(&vk_shadowworld, 0, sizeof(vk_shadowworld));
#endif
#ifdef RTLIGHTS
	VK_TerminateShadowMap();
#endif
	Z_Free(shaderstate.wbatches);
	shaderstate.wbatches = NULL;

	vkDestroyBuffer(vk.device, shaderstate.staticbuf, vkallocationcb);
	VK_ReleasePoolMemory(&shaderstate.staticbufmem);

	// The caller drained the swapchain and the GPU. A restart/reload must
	// not leave these targets for the next VKBE_Init memset to forget.
	{
		int i;
		for (i = 0; i < R_MAX_RECURSE; i++)
		{
			VKBE_RT_Destroy(&shaderstate.water[i].reflection);
			VKBE_RT_Destroy(&shaderstate.water[i].refraction);
			VKBE_RT_Destroy(&shaderstate.rt_portal[i]);
		}
	}
	VKBE_RT_Destroy(&shaderstate.rt_crepuscular);
}

/*FTESurf Patch 2855: water in the 3D sky samples the main view's water pictures, whatever their age, as Source's does (GL's
  BE_SkyroomSharesWater). Before this map's first ones it draws its own.*/
extern int r_skyroomlevel;
static const model_t *vk_skymask_glass;	//FTESurf Patch 3022: the map whose 3D sky holds glass or water that samples the picture around it: always drawn whole
static struct
{
	const model_t *world;	// whose pictures shaderstate.water[0] holds
	int server;
	unsigned int kinds;		// SHADER_HASREFLECT, SHADER_HASREFRACTDEPTH
	qboolean shared;		// the sky's current batch samples them
} vk_skywater;
static void VKBE_SkyWaterDrawn(unsigned int kinds)
{
	if (vk_skywater.world != cl.worldmodel || vk_skywater.server != cl.servercount)
		vk_skywater.kinds = 0;
	vk_skywater.world = cl.worldmodel;
	vk_skywater.server = cl.servercount;
	vk_skywater.kinds |= kinds;
}
static qboolean VKBE_SkyWaterShares(unsigned int need)
{
	extern cvar_t r_waterskyroomcapture;
	const struct vk_water_targets *w = &shaderstate.water[0];
	if (r_waterskyroomcapture.ival == 1 || vk_skywater.world != cl.worldmodel || vk_skywater.server != cl.servercount)
		return false;
	if ((need & SHADER_HASREFLECT) && (!(vk_skywater.kinds & SHADER_HASREFLECT) || !w->reflection.framebuffer ||
		w->reflection.colour.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL))
		return false;
	return !(need & (SHADER_HASREFRACT | SHADER_HASREFRACTDEPTH)) || ((vk_skywater.kinds & SHADER_HASREFRACTDEPTH) &&
		w->refraction.framebuffer && w->refraction.colour.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
		w->refraction.depth.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
}

static qboolean BE_InPortalTarget(void)
{
	const int level = r_refdef.recurse;
	return level > 0 && level < R_MAX_RECURSE && !r_refdef.capturekind && r_refdef.insideportal &&
		vk.rendertarg == &shaderstate.rt_portal[level-1];
}

// GL's T_Gen_CurrentRender (Patch 866) does not interrupt a child pass:
// bind the last primary copy, black before the first one. Never share a
// cropped image, another player's view, or stale map/target data.
static texid_t *VKBE_CurrentRenderSlot(void)
{
	if (vk.frame && vk.frame->backbuf && vk.rendertarg && vk.rendertarg->cbuf == vk.window->cbuf)
		return &shaderstate.tex_directrender;
	return &shaderstate.tex_currentrender;
}

static qboolean VKBE_RefractPrimaryView(void)
{
	return vk.frame && vk.frame->backbuf && vk.rendertarg && vk.rendertarg->cbuf &&
		VKBE_CurrentRenderSlot() == &shaderstate.tex_currentrender && !vk.rendertarg->cubeface &&
		cl.worldmodel && cl.splitclients == 1 && r_refdef.playerview == &cl.playerview[0] &&
		r_refdef.stereomethod == STEREO_OFF && !r_secondaryview && !vid.vr &&
		!r_refdef.rt_destcolour[0].texname[0] && !r_refdef.rt_depth.texname[0];
}

static texid_t VKBE_NestedRefractTexture(void)
{
	texid_t tex = shaderstate.tex_currentrender;
	if (vk_refract_world && vk_refract_world == cl.worldmodel && vk_refract_server == (unsigned int)cl.servercount &&
		vk_refract_epoch - vk_refract_frame <= 1 && VKBE_RefractPrimaryView() &&
		(!vk_refract_writer || vk_refract_writer == vk.rendertarg->cbuf) &&
		TEXLOADED(tex) && tex->vkimage && tex->vkimage->view && tex->vkimage->sampler &&
		tex->vkimage->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
		return tex;
	return r_blackimage;
}

/*FTESurf Patch 2490: hl2_water 5 on Vulkan, GL's screen water (P1020, T_Gen_ScreenWater). A view's first screen-water
  batch (the plugin sorts it seethrough: after the opaque world) copies the colour ($currentrender) and the depth
  ($currentdepth) in one pass break; the view's later screen water reads the same pair. The depth copy keeps the
  scene's samples: a multisampled one is read by vmt/water_ms / vmt/wateranim_ms (sample 0). Anything else that
  copies the colour (a Refract pane) ends the pair, so the next screen water copies again. Top-level views only.*/
static struct
{
	const struct vk_rendertarg *targ;	// the view's target the pair belongs to
	unsigned int view;	// vk_screenview when copied
	qboolean valid, ms;
	qboolean msbound;	// this draw's program is a _ms variant (BE_TrySetupMeshProgram)
	texid_t tex[3];	// single-sampled, multisampled; P2697: the 3D sky's (VKBE_CopySkyDepth)
	VkSampleCountFlagBits samples[3];	// what each image was made with (vid_multisample can change)
} vk_screendepth;
static unsigned int vk_screenview;
static void VKBE_ScreenWaterReset(void)
{
	memset(&vk_screendepth, 0, sizeof(vk_screendepth));
}
void VKBE_ScreenWaterNewView(void)
{	// every view (vk_init.c VK_R_RenderView), as GL's GLBE_DrawWorld resets be_*copied
	++vk_screenview;
}
static qboolean VKBE_ScreenWater(const shader_t *sh)
{
	int i;
	if (!sh || !(sh->flags & SHADER_HASCURRENTRENDER))
		return false;
	for (i = 0; i < sh->numpasses; i++)
		if (sh->passes[i].texgen == T_GEN_CURRENTDEPTH)
			return true;
	return false;
}
static qboolean VKBE_ScreenWaterCopied(void)
{
	return vk_screendepth.valid && vk_screendepth.targ == vk.rendertarg && vk_screendepth.view == vk_screenview && !r_refdef.recurse;
}

//FTESurf Patch 2960: a material can name a flat picture where its cube map belongs (surf_citypop). A cube sampler may not
//read one: no reflection, as OpenGL draws it.
static texid_t BE_CubeOrBlack(texid_t tex)
{
	if (tex->vkimage && tex->vkimage->type != PTI_CUBE)
		return r_blackcubeimage;
	return tex;
}
static texid_t SelectPassTexture(const shaderpass_t *pass)
{
	struct vk_water_targets *water = &shaderstate.water[vk_skywater.shared && r_refdef.recurse == r_skyroomlevel ? 0 : r_refdef.recurse];
	safeswitch(pass->texgen)
	{
	case T_GEN_DIFFUSE:
		return shaderstate.curtexnums->base;
	case T_GEN_NORMALMAP:
		if (TEXLOADED(shaderstate.curtexnums->bump))
			return shaderstate.curtexnums->bump;
		else
			return missing_texture_normal;
	case T_GEN_SPECULAR:
		if (TEXLOADED(shaderstate.curtexnums->specular))
			return shaderstate.curtexnums->specular;
		else
			return missing_texture_gloss;
	case T_GEN_UPPEROVERLAY:
		return shaderstate.curtexnums->upperoverlay;
	case T_GEN_LOWEROVERLAY:
		return shaderstate.curtexnums->loweroverlay;
	case T_GEN_FULLBRIGHT:
		return shaderstate.curtexnums->fullbright;
	case T_GEN_PALETTED:
		return shaderstate.curtexnums->paletted;
	case T_GEN_REFLECTCUBE:
		// FTESurf Patch: r_reflectcube.  The permutation gate above covers every
		// shader that samples a cube through #REFLECTCUBEMASK; this covers the
		// two that do not -- a material with a literal `map $reflectcube` pass,
		// and vmt/water.glsl's #LQWATER, which samples s_reflectcube outright.
		// A black cube is "no reflection" as exactly as a missing one.
		if (!r_reflectcube.ival)
			return r_blackcubeimage;
		// FTESurf Patch 268 B: the $envcubemap sentinel (gl_shader.c) is a REAL
		// loaded mid-grey cube, so without the second term it would bind here and
		// stop -- every sentinel surface reflecting flat grey, which is a WRONG
		// picture rather than a missing feature.  It means "use the batch's baked
		// cubemap", so skip it and fall into the two arms that were already here.
		// Strict no-op otherwise: TEXLOADED implies non-NULL, so when no sentinel
		// was built (r_envcubemap_tex NULL) the added term is always true.
		if (TEXLOADED(shaderstate.curtexnums->reflectcube) && shaderstate.curtexnums->reflectcube != r_envcubemap_tex)
			return BE_CubeOrBlack(shaderstate.curtexnums->reflectcube);
		else if (shaderstate.curbatch->envmap)
			return BE_CubeOrBlack(shaderstate.curbatch->envmap);
		else
			return r_blackcubeimage;	//FIXME
	case T_GEN_REFLECTMASK:
		return shaderstate.curtexnums->reflectmask;
	case T_GEN_DISPLACEMENT:
		return shaderstate.curtexnums->displacement;
	case T_GEN_OCCLUSION:
		return shaderstate.curtexnums->occlusion;
	case T_GEN_TRANSMISSION:
		return shaderstate.curtexnums->transmission;
	case T_GEN_THICKNESS:
		return shaderstate.curtexnums->thickness;

	case T_GEN_ANIMMAP:
		return pass->anim_frames[(int)(pass->anim_fps * shaderstate.curtime) % pass->anim_numframes];
	case T_GEN_SINGLEMAP:
		return pass->anim_frames[0];
	case T_GEN_DELUXMAP:
		{
			int lmi = shaderstate.curbatch->lightmap[0];
			if (lmi < 0 || !lightmap[lmi]->hasdeluxe)
				return r_nulltex;
			else
			{
				lmi+=1;
				return lightmap[lmi]->lightmap_texture;
			}
		}
	case T_GEN_LIGHTMAP:
		{
			int lmi = shaderstate.curbatch->lightmap[0];
			if (lmi < 0)
				return r_whiteimage;
			else
				return lightmap[lmi]->lightmap_texture;
		}

	case T_GEN_CURRENTRENDER:
		return r_refdef.recurse ? VKBE_NestedRefractTexture() : *VKBE_CurrentRenderSlot();
#ifdef HAVE_MEDIA_DECODER
	case T_GEN_VIDEOMAP:
		if (pass->cin)
			return Media_UpdateForShader(pass->cin);
		return r_nulltex;
#endif

	case T_GEN_LIGHTCUBEMAP:	//light's projected cubemap
		if (shaderstate.curdlight)
			return shaderstate.curdlight->cubetexture;
		else
			return r_blackcubeimage;

	case T_GEN_SHADOWMAP:	//light's depth values.
		return shaderstate.currentshadowmap;

	case T_GEN_REFLECTION:	//reflection image (mirror-as-fbo)
		return water->reflection.colour.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ?
			&water->reflection.q_colour : r_nulltex;
	case T_GEN_REFRACTION:	//refraction image (portal-as-fbo)
		return shaderstate.tex_refraction;
	case T_GEN_REFRACTIONDEPTH:
		// Far water can skip refraction entirely. A different view's depth
		// transition may be recorded but not yet submitted. Match the colour.
		return shaderstate.tex_refraction == &water->refraction.q_colour &&
			water->refraction.depth.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ?
			&water->refraction.q_depth : r_whiteimage;
	case T_GEN_REFLECTIONDEPTH:
		// A multisample target resolves colour only; never bind its depth to sampler2D.
		return !r_refdef.recurse && !(water->reflection.rpassflags & RP_MULTISAMPLE) &&
			water->reflection.depth.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ?
			&water->reflection.q_depth : r_whiteimage;
	case T_GEN_RIPPLEMAP:	//ripplemap image (water surface distortions-as-fbo)
		return shaderstate.tex_ripplemap;

	case T_GEN_SOURCECOLOUR: //used for render-to-texture targets
		return vk.sourcecolour;
	case T_GEN_SOURCEDEPTH:	//used for render-to-texture targets
		return vk.sourcedepth;

	case T_GEN_SOURCECUBE:	//used for render-to-texture targets
		return r_blackcubeimage;
	case T_GEN_CURRENTDEPTH:	//FTESurf Patch 2490: the view's depth copy; white (single-sampled) reads as far
		if (VKBE_ScreenWaterCopied() && vk_screendepth.ms == vk_screendepth.msbound && TEXLOADED(vk_screendepth.tex[vk_screendepth.ms]))
			return vk_screendepth.tex[vk_screendepth.ms];
		return r_whiteimage;

	case T_GEN_GBUFFER0:
	case T_GEN_GBUFFER1:
	case T_GEN_GBUFFER2:
	case T_GEN_GBUFFER3:
	case T_GEN_GBUFFER4:
	case T_GEN_GBUFFER5:
	case T_GEN_GBUFFER6:
	case T_GEN_GBUFFER7:
	safedefault:
		return r_nulltex;
	}
	return r_nulltex;
}

// Share only the most recent full scene copy made for a world/brush Refract
// pane in this view. Model panes still copy separately. Their posed vertices
// and normal-map displacement cannot be bounded by the model header AABB.
static const struct vk_rendertarg *vkbe_flatcopytarget;
//FTESurf Patch 2460: each new $currentrender image's number, and the one scene target that trades resolves with it
static unsigned int vk_currentrender_gen;
static struct vk_rendertarg *vk_currentrender_owner;
static void VKBE_RT_DropAlt(struct vk_rendertarg *targ);
extern cvar_t vk_refract_swap;
static qboolean VKBE_FlatRefractPane(const shader_t *sh)
{
	extern cvar_t r_nearestsort;
	const batch_t *b = shaderstate.curbatch;
	const entity_t *ent;
	const program_t *prog;

	if (!r_nearestsort.ival || shaderstate.mode != BEM_STANDARD || (shaderstate.forcebeflags & BEF_FORCENODEPTH) ||
			r_refdef.recurse || !b || b == &shaderstate.dummybatch || !(ent = b->ent))
		return false;
	if (ent != &r_worldentity && (!ent->model || ent->model->type != mod_brush))
		return false;
	// The Source stage binds $currentrender first and has no later draw stage.
	if (!sh->numpasses || sh->passes[0].texgen != T_GEN_CURRENTRENDER ||
			!(prog = sh->prog ? sh->prog : sh->passes[0].prog) ||
			(!sh->prog && sh->passes[0].numMergedPasses != sh->numpasses))
		return false;
	return VKBE_IsRefractProgram(prog->name);
}

/*FTESurf Patch 2460: a Refract copy of the main view's MSAA scene ended the pass, whose resolve wrote the whole
  single-sample image, then copied that image into $currentrender: a second full-screen read and write. surf_boreas'
  ice props ($refractamount 1: not even GL's P2198 rectangle applies) took 15 a frame, 1.1 ms of 2.4. Instead the two
  images trade places: the resolve just written becomes $currentrender, and the resumed pass resolves into the old
  copy, through a second framebuffer made around it. The render pass already orders both hazards (its resolve
  attachment starts UNDEFINED after shader reads, ends SHADER_READ_ONLY before them). Each struct keeps its sampler
  and generation; the images, their memory, views and usage move. Every pixel sampled is the same as the copy's.*/
static void VKBE_AltPurge(void *ptr)
{
	vkDestroyFramebuffer(vk.device, *(VkFramebuffer *)ptr, vkallocationcb);
}
static void VKBE_RT_DropAlt(struct vk_rendertarg *targ)
{
	if (targ->altframebuffer)
		*(VkFramebuffer *)VK_AtFrameEnd(VKBE_AltPurge, NULL, sizeof(VkFramebuffer)) = targ->altframebuffer;
	targ->altframebuffer = VK_NULL_HANDLE;
	targ->altview = VK_NULL_HANDLE;
	targ->altgen = 0;
	if (vk_currentrender_owner == targ)
		vk_currentrender_owner = NULL;
}
static qboolean VKBE_SwapCurrentRender(struct vk_rendertarg *targ, vk_image_t *img, texid_t *slot, qboolean resolved)
{
	vk_image_t t;
	VkFramebuffer fb;
	if (!vk_refract_swap.ival || !resolved || targ->shared || slot != &shaderstate.tex_currentrender || !VKBE_RefractPrimaryView() ||
		targ->cubeface || targ->externalimage || !targ->framebuffer || !targ->restartinfo.renderPass ||
		!(img->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || !(targ->colour.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
		img->vkformat != targ->colour.vkformat || img->width != targ->width || img->height != targ->height ||
		!img->image || !img->view || !targ->colour.view || !targ->depth.view || !targ->mscolour.view)
		return false;
	if (vk_currentrender_owner != targ)
	{	// one scene target trades with the copy; another one only copies
		if (vk_currentrender_owner)
			return false;
		vk_currentrender_owner = targ;
	}
	if (!targ->altframebuffer || targ->altview != img->view || targ->altgen != vk_currentrender_gen)
	{
		VkFramebufferCreateInfo fbinfo = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
		VkImageView attachments[3] = {img->view, targ->depth.view, targ->mscolour.view};
		VKBE_RT_DropAlt(targ);
		vk_currentrender_owner = targ;
		fbinfo.renderPass = targ->restartinfo.renderPass;
		fbinfo.attachmentCount = 3;
		fbinfo.pAttachments = attachments;
		fbinfo.width = targ->width;
		fbinfo.height = targ->height;
		fbinfo.layers = 1;
		if (vkCreateFramebuffer(vk.device, &fbinfo, vkallocationcb, &targ->altframebuffer) != VK_SUCCESS)
		{
			targ->altframebuffer = VK_NULL_HANDLE;
			return false;
		}
		targ->altview = img->view;
		targ->altgen = vk_currentrender_gen;
	}

	t = targ->colour;
	targ->colour.image = img->image, targ->colour.mem = img->mem, targ->colour.view = img->view, targ->colour.usage = img->usage;
	targ->colour.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;	// as before: the resumed pass discards it (UNDEFINED), then resolves into it
	img->image = t.image, img->mem = t.mem, img->view = t.view, img->usage = t.usage;
	img->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;	// the ended pass's final layout for its resolve
	fb = targ->framebuffer;
	targ->framebuffer = targ->altframebuffer;
	targ->altframebuffer = fb;
	targ->altview = img->view;
	targ->restartinfo.framebuffer = targ->framebuffer;
	return true;
}

// P2490: the depth copy's image, the scene depth's format and samples, sampled through a depth view.
static vk_image_t *VKBE_ScreenDepthImage(const struct vk_rendertarg *targ, unsigned int which)
{
	static const char *const names[] = {"***$currentdepth***", "***$currentdepth_ms***", "***$skydepth***"};
	texid_t *slot = &vk_screendepth.tex[which];
	VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	const VkSampleCountFlagBits samples = which == 1 ? vk.multisamplebits : VK_SAMPLE_COUNT_1_BIT;
	vk_image_t *img;
	if (!*slot)
		*slot = Image_CreateTexture(names[which], NULL, IF_NEAREST|IF_CLAMP|IF_NOPURGE);
	img = (*slot)->vkimage;
	if (img && img->width == targ->width && img->height == targ->height && img->vkformat == vk.depthformat &&
		vk_screendepth.samples[which] == samples)
		return img;
	VK_DestroyTexture(*slot);	// the old image may still be in flight: it goes at frame end
	(*slot)->status = TEX_NOTLOADED;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = vk.depthformat;
	ici.extent.width = targ->width;
	ici.extent.height = targ->height;
	ici.extent.depth = 1;
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = samples;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	img = Z_Malloc(sizeof(*img));
	if (vkCreateImage(vk.device, &ici, vkallocationcb, &img->image) != VK_SUCCESS)
	{
		Z_Free(img);
		return NULL;
	}
	DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)img->image, (*slot)->ident);
	if (!VK_AllocateBindImageMemory(img, true))
	{
		VK_DestroyVkTexture(img);
		Z_Free(img);
		return NULL;
	}
	ivci.image = img->image;
	ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	ivci.format = vk.depthformat;
	ivci.components.r = VK_COMPONENT_SWIZZLE_R;
	ivci.components.g = VK_COMPONENT_SWIZZLE_G;
	ivci.components.b = VK_COMPONENT_SWIZZLE_B;
	ivci.components.a = VK_COMPONENT_SWIZZLE_A;
	ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;	// a sampled view names one aspect
	ivci.subresourceRange.levelCount = 1;
	ivci.subresourceRange.layerCount = 1;
	if (vkCreateImageView(vk.device, &ivci, vkallocationcb, &img->view) != VK_SUCCESS)
	{
		img->view = VK_NULL_HANDLE;
		VK_DestroyVkTexture(img);
		Z_Free(img);
		return NULL;
	}
	img->vkformat = vk.depthformat;
	img->usage = ici.usage;
	img->width = targ->width;
	img->height = targ->height;
	img->layers = img->mipcount = 1;
	vk_screendepth.samples[which] = samples;
	img->type = PTI_2D;
	img->layout = VK_IMAGE_LAYOUT_UNDEFINED;
	VK_CreateSampler(IF_NEAREST|IF_CLAMP, img);
	(*slot)->vkimage = img;
	(*slot)->vkdescriptor = VK_NULL_HANDLE;
	(*slot)->width = targ->width;
	(*slot)->height = targ->height;
	(*slot)->status = TEX_LOADED;
	return img;
}
// Between render passes: the ended pass left its depth as an attachment.
static qboolean VKBE_CopyDepth(struct vk_rendertarg *targ, unsigned int which)
{
	const VkPipelineStageFlags depthstages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	const VkAccessFlags depthaccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	const VkImageAspectFlags aspect = VKBE_DepthAspect();
	vk_image_t *dst;
	VkImageCopy region = {{0}};
	if (!(targ->depth.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || !(dst = VKBE_ScreenDepthImage(targ, which)))
		return false;
	set_image_layout(targ->cbuf, targ->depth.image, aspect, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthaccess, depthstages,
		VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	set_image_layout(targ->cbuf, dst->image, aspect, dst->layout, dst->layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	region.srcSubresource.aspectMask = region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	region.srcSubresource.layerCount = region.dstSubresource.layerCount = 1;
	region.extent.width = targ->width;
	region.extent.height = targ->height;
	region.extent.depth = 1;
	vkCmdCopyImage(targ->cbuf, targ->depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	// The copy is only a sampled image, never a depth attachment (VUID 01210).
	set_image_layout(targ->cbuf, dst->image, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
	dst->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	set_image_layout(targ->cbuf, targ->depth.image, aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthaccess, depthstages);	// the resumed pass loads it
	return true;
}
// Inside T_Gen_CurrentRender's pass break.
static void VKBE_CopyScreenDepth(struct vk_rendertarg *targ)
{
	const qboolean ms = (targ->rpassflags & RP_MULTISAMPLE) != 0;
	vk_screendepth.valid = false;
	if (!VKBE_CopyDepth(targ, ms))
		return;
	vk_screendepth.targ = targ;
	vk_screendepth.view = vk_screenview;
	vk_screendepth.ms = ms;
	vk_screendepth.valid = true;
}

/*FTESurf Patch 2697: the view clears the 3D sky's depth before it draws the world, so VK_MotionVectors had none for the
  pixels that show the sky and called them still. Anything that keeps a history (DLSS, FSR 3.1) smeared the sky's trees
  and buildings as soon as you moved. One depth copy in a pass break, only while such a pass runs.*/
static qboolean vk_skydepth_want, vk_skydepth_have;
void VKBE_WantSkyDepth(qboolean want)
{
	vk_skydepth_want = want;
	vk_skydepth_have = false;
}
texid_t VKBE_SkyDepth(void)
{
	return vk_skydepth_have ? vk_screendepth.tex[2] : NULL;
}
static void VKBE_CopySkyDepth(void)
{
	struct vk_rendertarg *targ = vk.rendertarg;
	if (!vk_skydepth_want || r_refdef.recurse || !targ || targ->externalimage || !targ->colour.image || !targ->depth.image ||
		(targ->rpassflags & (RP_MULTISAMPLE|RP_VR|RP_PRESENTABLE)) || (targ->rpassflags & 3) == RP_DEPTHONLY)
		return;
	vk_skydepth_want = false;
	vkCmdEndRenderPass(targ->cbuf);
	set_image_layout(targ->cbuf, targ->colour.image, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
	vk_skydepth_have = VKBE_CopyDepth(targ, 2);
	vkCmdBeginRenderPass(targ->cbuf, &targ->restartinfo, VK_SUBPASS_CONTENTS_INLINE);
}

/*FTESurf Patch 2765: consecutive Refract panes of one list copy only what changed since the last copy: what the pane before
  covered. surf_trick_xmasjungle's 32 icicles each ended the pass, and so resolved the whole multisampled screen. A pane
  that another one follows gets a pass of its own, no larger than itself, so that its end resolves no more than that.
  Every pixel sampled is the same as a whole copy's.*/
extern cvar_t vk_refract_rects;
static struct
{
	qboolean active;	// a pane is being drawn
	qboolean small;	// the pass is only as large as the pane (scissor too)
	qboolean follows;	// the next batch is a pane too
	qboolean known;	// rect holds all this pane can draw
	unsigned int calls;	// the copies this pane asked for
	qboolean whole;	// all of the copy may be out of date, or only:
	int stale[4];	// left, top, right, bottom, empty when right <= left
	int rect[4];
} vk_panerun = {false, false, false, false, 0, true};
static void BE_WaterViewport(pxrect_t rect);
static void VKBE_PaneRunPass(struct vk_rendertarg *targ)
{
	const int *r = vk_panerun.rect;
	if (vk_panerun.active && vk_panerun.follows && vk_panerun.known && vk_panerun.calls == 1 && (targ->rpassflags & RP_MULTISAMPLE) &&
		r[2] > r[0] && r[3] > r[1] && (double)(r[2]-r[0]) * (r[3]-r[1]) < 0.5 * targ->width * targ->height)
	{
		VkRenderPassBeginInfo begin = targ->restartinfo;
		begin.renderArea.offset.x = r[0];
		begin.renderArea.offset.y = r[1];
		begin.renderArea.extent.width = r[2] - r[0];
		begin.renderArea.extent.height = r[3] - r[1];
		vkCmdSetScissor(targ->cbuf, 0, 1, &begin.renderArea);
		vkCmdBeginRenderPass(targ->cbuf, &begin, VK_SUBPASS_CONTENTS_INLINE);
		vk_panerun.small = true;
		return;
	}
	if (vk_panerun.small)
		BE_WaterViewport(r_refdef.pxrect);
	vk_panerun.small = false;
	vkCmdBeginRenderPass(targ->cbuf, &targ->restartinfo, VK_SUBPASS_CONTENTS_INLINE);
}
// Before anything but a pane is drawn.
static void VKBE_PaneRunEnd(void)
{
	vk_panerun.active = false;
	vk_panerun.whole = true;
	if (vk_panerun.small)
	{	// the pass left it in the resumed one's layouts; its writes are ordered as T_Gen_CurrentRender does
		const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
			VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		VkMemoryBarrier resume = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
		resume.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		resume.dstAccessMask = resume.srcAccessMask | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
		vkCmdEndRenderPass(vk.rendertarg->cbuf);
		vkCmdPipelineBarrier(vk.rendertarg->cbuf, stages, stages, 0, 1, &resume, 0, NULL, 0, NULL);
		VKBE_PaneRunPass(vk.rendertarg);
	}
}
static void VKBE_PaneRunDrawn(void)
{
	if (!vk_panerun.active || vk_panerun.calls != 1 || !vk_panerun.known)
		vk_panerun.whole = true;
	else if (vk_panerun.stale[2] <= vk_panerun.stale[0])
		memcpy(vk_panerun.stale, vk_panerun.rect, sizeof(vk_panerun.stale));
	else if (vk_panerun.rect[2] > vk_panerun.rect[0])
	{
		vk_panerun.stale[0] = min(vk_panerun.stale[0], vk_panerun.rect[0]);
		vk_panerun.stale[1] = min(vk_panerun.stale[1], vk_panerun.rect[1]);
		vk_panerun.stale[2] = max(vk_panerun.stale[2], vk_panerun.rect[2]);
		vk_panerun.stale[3] = max(vk_panerun.stale[3], vk_panerun.rect[3]);
	}
	vk_panerun.active = false;
}

static qboolean T_Gen_CurrentRender(qboolean screendepth)
{
	qboolean part = false;	//Patch 2765
	struct vk_rendertarg *targ = vk.rendertarg;
	vk_image_t *img;
	texid_t tex, *slot;
	VkFormat format;
	VkImageLayout colourlayout;
	qboolean resolved;
	VkImageMemoryBarrier depth = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	const VkPipelineStageFlags depthstages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;

	// Only ordinary scene targets: never read from a shadow, portal or VR view.
	if (!targ || r_refdef.recurse || targ->externalimage || !targ->colour.image ||
			!targ->depth.image || !targ->width || !targ->height ||
			(targ->rpassflags & RP_VR) || (targ->rpassflags & 3) == RP_DEPTHONLY)
		return false;
	resolved = !!(targ->rpassflags & RP_MULTISAMPLE);
	// Swapchain resolves are a separate path. An offscreen resolve keeps its
	// source format (VK_GetRenderPass), FP16 included, so it can be copied.
	if (resolved && (!targ->mscolour.image || (targ->rpassflags & RP_PRESENTABLE)))
		return false;
	colourlayout = resolved ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

	vk_refract_world = NULL;
	format = (targ->rpassflags & RP_FP16) ? VK_FORMAT_R16G16B16A16_SFLOAT :
		(targ->rpassflags & RP_RGB10) ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : vk.backbufformat;
	slot = VKBE_CurrentRenderSlot();
	if (!*slot)
		*slot = Image_CreateTexture(slot == &shaderstate.tex_directrender ? "***$currentrender_direct***" : "***$currentrender***",
			NULL, IF_LINEAR|IF_CLAMP|IF_NOPURGE);
	tex = *slot;
	img = tex->vkimage;
	if (!img || img->width != targ->width || img->height != targ->height || img->encoding != (uploadfmt_t)-(int)format)
	{
		VK_DestroyTexture(tex); // The previous image can still be in flight after resize.
		tex->vkimage = img = Z_Malloc(sizeof(*img));
		//P2460: also a resolve attachment and a copy source, as VKBE_RT_Gen's colour, so the two can trade places
		*img = VK_CreateTexture2DArray(targ->width, targ->height, 1, 1, -(int)format, PTI_2D,
			VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, tex->ident);
		vk_currentrender_gen++;
		if (!img->view)
		{
			VK_DestroyTexture(tex);
			return false;
		}
		if (!img->sampler)
			VK_CreateSampler(tex->flags, img);
		tex->width = targ->width;
		tex->height = targ->height;
		tex->status = TEX_LOADED;
		vk_panerun.whole = true;
	}

	if (vk_panerun.active)
	{
		part = !vk_panerun.calls++ && !vk_panerun.whole && !screendepth && img->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
			vk_panerun.stale[2] > vk_panerun.stale[0] && vk_panerun.stale[3] > vk_panerun.stale[1];
		if (vk_panerun.small && !part)
			VKBE_PaneRunEnd();	// ending the small pass resolves only its own part: the whole one first
		vk_panerun.whole = false;
	}

	vkCmdEndRenderPass(targ->cbuf);

	// The resumed render pass LOADs depth; complete the previous depth writes.
	depth.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	depth.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	depth.oldLayout = depth.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	depth.srcQueueFamilyIndex = depth.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	depth.image = targ->depth.image;
	depth.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	if (vk.depthformat == VK_FORMAT_D16_UNORM_S8_UINT || vk.depthformat == VK_FORMAT_D24_UNORM_S8_UINT || vk.depthformat == VK_FORMAT_D32_SFLOAT_S8_UINT)
		depth.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
	depth.subresourceRange.levelCount = depth.subresourceRange.layerCount = 1;
	vkCmdPipelineBarrier(targ->cbuf, depthstages, depthstages, 0, 0, NULL, 0, NULL, 1, &depth);

	if (resolved)
		set_image_layout(targ->cbuf, targ->mscolour.image, VK_IMAGE_ASPECT_COLOR_BIT,
				VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
				VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

	if (!part && VKBE_SwapCurrentRender(targ, img, slot, resolved))
		;	// P2460: the resolve the ended pass just wrote IS the copy
	else
	// Copy the active single-sample colour (the resolve image for MSAA).
	{
		VkImageCopy region;
		region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.srcSubresource.mipLevel = 0;
		region.srcSubresource.baseArrayLayer = 0;
		region.srcSubresource.layerCount = 1;
		region.srcOffset.x = 0;
		region.srcOffset.y = 0;
		region.srcOffset.z = 0;
		region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.dstSubresource.mipLevel = 0;
		region.dstSubresource.baseArrayLayer = 0;
		region.dstSubresource.layerCount = 1;
		region.dstOffset.x = 0;
		region.dstOffset.y = 0;
		region.dstOffset.z = 0;
		region.extent.width = targ->width;
		region.extent.height = targ->height;
		region.extent.depth = 1;
		if (part)
		{
			region.srcOffset.x = region.dstOffset.x = vk_panerun.stale[0];
			region.srcOffset.y = region.dstOffset.y = vk_panerun.stale[1];
			region.extent.width = vk_panerun.stale[2] - vk_panerun.stale[0];
			region.extent.height = vk_panerun.stale[3] - vk_panerun.stale[1];
		}

		set_image_layout(targ->cbuf, targ->colour.image, VK_IMAGE_ASPECT_COLOR_BIT,
				colourlayout, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,		VK_ACCESS_TRANSFER_READ_BIT,		VK_PIPELINE_STAGE_TRANSFER_BIT);
		set_image_layout(vk.rendertarg->cbuf, img->image, VK_IMAGE_ASPECT_COLOR_BIT,
				img->layout, img->layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,		VK_ACCESS_TRANSFER_WRITE_BIT,		VK_PIPELINE_STAGE_TRANSFER_BIT);
		vkCmdCopyImage(targ->cbuf, targ->colour.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
		set_image_layout(vk.rendertarg->cbuf, img->image, VK_IMAGE_ASPECT_COLOR_BIT,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,		VK_ACCESS_TRANSFER_WRITE_BIT,		VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,	VK_ACCESS_SHADER_READ_BIT,		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
		set_image_layout(targ->cbuf, targ->colour.image, VK_IMAGE_ASPECT_COLOR_BIT,
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,		VK_ACCESS_TRANSFER_READ_BIT,		VK_PIPELINE_STAGE_TRANSFER_BIT,
				colourlayout, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

		img->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}


	if (screendepth)
		VKBE_CopyScreenDepth(targ);	// P2490: the depth beside this colour copy
	else
		vk_screendepth.valid = false;	// the colour copy is no longer screen water's
	VKBE_PaneRunPass(targ);
	vkbe_flatcopytarget = NULL;	// the capture image no longer holds the shared pane copy
	if (VKBE_RefractPrimaryView() && !(r_refdef.flags & RDF_NOWORLDMODEL) &&
		!r_refdef.pxrect.x && !r_refdef.pxrect.y && r_refdef.pxrect.width == targ->width && r_refdef.pxrect.height == targ->height)
	{
		vk_refract_world = cl.worldmodel;
		vk_refract_server = cl.servercount;
		vk_refract_frame = vk_refract_epoch;
		vk_refract_writer = targ->cbuf;
	}
	if (vk_scene_census && !(r_refdef.flags & RDF_NOWORLDMODEL))
	{
		extern unsigned int r_vs_copies;
		extern double r_vs_copypixels;
		r_vs_copies++;
		r_vs_copypixels += part ? (double)(vk_panerun.stale[2] - vk_panerun.stale[0]) * (vk_panerun.stale[3] - vk_panerun.stale[1]) :
			(double)targ->width * targ->height;
	}
	vk_panerun.stale[2] = vk_panerun.stale[0];
	return true;
}

static void R_FetchPlayerColour(unsigned int cv, vec3_t rgb)
{
	int i;

	if (cv >= 16)
	{
		rgb[0] = (((cv&0xff0000)>>16)**((unsigned char*)&d_8to24rgbtable[15]+0)) / (256.0*256);
		rgb[1] = (((cv&0x00ff00)>>8)**((unsigned char*)&d_8to24rgbtable[15]+1)) / (256.0*256);
		rgb[2] = (((cv&0x0000ff)>>0)**((unsigned char*)&d_8to24rgbtable[15]+2)) / (256.0*256);
		return;
	}
	i = cv;
	if (i >= 8)
	{
		i<<=4;
	}
	else
	{
		i<<=4;
		i+=15;
	}
	i*=3;
	rgb[0] = host_basepal[i+0] / 255.0;
	rgb[1] = host_basepal[i+1] / 255.0;
	rgb[2] = host_basepal[i+2] / 255.0;
/*	if (!gammaworks)
	{
		*retred = gammatable[*retred];
		*retgreen = gammatable[*retgreen];
		*retblue = gammatable[*retblue];
	}*/
}

//source is always packed
//dest is packed too
static void colourgen(const shaderpass_t *pass, int cnt, byte_vec4_t *srcb, avec4_t *srcf, vec4_t *dst, const mesh_t *mesh)
{
	switch (pass->rgbgen)
	{
	case RGB_GEN_ENTITY:
		while((cnt)--)
		{
			dst[cnt][0] = shaderstate.curentity->shaderRGBAf[0];
			dst[cnt][1] = shaderstate.curentity->shaderRGBAf[1];
			dst[cnt][2] = shaderstate.curentity->shaderRGBAf[2];
		}
		break;
	case RGB_GEN_ONE_MINUS_ENTITY:
		while((cnt)--)
		{
			dst[cnt][0] = 1-shaderstate.curentity->shaderRGBAf[0];
			dst[cnt][1] = 1-shaderstate.curentity->shaderRGBAf[1];
			dst[cnt][2] = 1-shaderstate.curentity->shaderRGBAf[2];
		}
		break;
	case RGB_GEN_VERTEX_LIGHTING:
#if MAXRLIGHTMAPS > 1
		if (mesh->colors4f_array[1])
		{
			float lm[MAXRLIGHTMAPS];
			lm[0] = d_lightstylevalue[shaderstate.curbatch->vtlightstyle[0]]/256.0f*shaderstate.identitylighting;
			lm[1] = d_lightstylevalue[shaderstate.curbatch->vtlightstyle[1]]/256.0f*shaderstate.identitylighting;
			lm[2] = d_lightstylevalue[shaderstate.curbatch->vtlightstyle[2]]/256.0f*shaderstate.identitylighting;
			lm[3] = d_lightstylevalue[shaderstate.curbatch->vtlightstyle[3]]/256.0f*shaderstate.identitylighting;
			while((cnt)--)
			{
				VectorScale(		mesh->colors4f_array[0][cnt], lm[0], dst[cnt]);
				VectorMA(dst[cnt],	lm[1], mesh->colors4f_array[1][cnt], dst[cnt]);
				VectorMA(dst[cnt],	lm[2], mesh->colors4f_array[2][cnt], dst[cnt]);
				VectorMA(dst[cnt],	lm[3], mesh->colors4f_array[3][cnt], dst[cnt]);
			}
			break;
		}
#endif

		if (shaderstate.identitylighting != 1)
		{
			if (srcf)
			{
				while((cnt)--)
				{
					dst[cnt][0] = srcf[cnt][0]*shaderstate.identitylighting;
					dst[cnt][1] = srcf[cnt][1]*shaderstate.identitylighting;
					dst[cnt][2] = srcf[cnt][2]*shaderstate.identitylighting;
				}
			}
			else if (srcb)
			{
				float t = shaderstate.identitylighting * (1/255.0);
				while((cnt)--)
				{
					dst[cnt][0] = srcb[cnt][0]*t;
					dst[cnt][1] = srcb[cnt][1]*t;
					dst[cnt][2] = srcb[cnt][2]*t;
				}
			}
			else
			{
				while((cnt)--)
				{
					dst[cnt][0] = shaderstate.identitylighting;
					dst[cnt][1] = shaderstate.identitylighting;
					dst[cnt][2] = shaderstate.identitylighting;
				}
			}
			break;
		}
	case RGB_GEN_VERTEX_EXACT:
		if (srcf)
		{
			while((cnt)--)
			{
				dst[cnt][0] = srcf[cnt][0];
				dst[cnt][1] = srcf[cnt][1];
				dst[cnt][2] = srcf[cnt][2];
			}
		}
		else if (srcb)
		{
			float t = 1/255.0;
			while((cnt)--)
			{
				dst[cnt][0] = srcb[cnt][0]*t;
				dst[cnt][1] = srcb[cnt][1]*t;
				dst[cnt][2] = srcb[cnt][2]*t;
			}
		}
		else
		{
			while((cnt)--)
			{
				dst[cnt][0] = 1;
				dst[cnt][1] = 1;
				dst[cnt][2] = 1;
			}
			break;
		}
		break;
	case RGB_GEN_ONE_MINUS_VERTEX:
		if (srcf)
		{
			while((cnt)--)
			{
				dst[cnt][0] = 1-srcf[cnt][0];
				dst[cnt][1] = 1-srcf[cnt][1];
				dst[cnt][2] = 1-srcf[cnt][2];
			}
		}
		break;
	case RGB_GEN_IDENTITY_LIGHTING:
		if (shaderstate.curbatch->vtlightstyle[0] != 255 && d_lightstylevalue[shaderstate.curbatch->vtlightstyle[0]] != 256)
		{
			vec_t val = shaderstate.identitylighting * d_lightstylevalue[shaderstate.curbatch->vtlightstyle[0]]/256.0f;
			while((cnt)--)
			{
				dst[cnt][0] = val;
				dst[cnt][1] = val;
				dst[cnt][2] = val;
			}
		}
		else
		{
			//compensate for overbrights
			while((cnt)--)
			{
				dst[cnt][0] = shaderstate.identitylighting;
				dst[cnt][1] = shaderstate.identitylighting;
				dst[cnt][2] = shaderstate.identitylighting;
			}
		}
		break;
	case RGB_GEN_IDENTITY_OVERBRIGHT:
		while((cnt)--)
		{
			dst[cnt][0] = shaderstate.identitylightmap;
			dst[cnt][1] = shaderstate.identitylightmap;
			dst[cnt][2] = shaderstate.identitylightmap;
		}
		break;
	default:
	case RGB_GEN_IDENTITY:
		while((cnt)--)
		{
			dst[cnt][0] = shaderstate.identitylighting;
			dst[cnt][1] = shaderstate.identitylighting;
			dst[cnt][2] = shaderstate.identitylighting;
		}
		break;
	case RGB_GEN_CONST:
		while((cnt)--)
		{
			dst[cnt][0] = pass->rgbgen_func.args[0];
			dst[cnt][1] = pass->rgbgen_func.args[1];
			dst[cnt][2] = pass->rgbgen_func.args[2];
		}
		break;
	case RGB_GEN_ENTITY_LIGHTING_DIFFUSE:
		R_LightArrays(shaderstate.curentity, mesh->xyz_array, dst, cnt, mesh->normals_array, shaderstate.identitylighting, true);
		break;
	case RGB_GEN_LIGHTING_DIFFUSE:
		R_LightArrays(shaderstate.curentity, mesh->xyz_array, dst, cnt, mesh->normals_array, shaderstate.identitylighting, false);
		break;
	case RGB_GEN_WAVE:
		{
			float *table;
			float c;

			table = FTableForFunc(pass->rgbgen_func.type);
			c = pass->rgbgen_func.args[2] + shaderstate.curtime * pass->rgbgen_func.args[3];
			c = FTABLE_EVALUATE(table, c) * pass->rgbgen_func.args[1] + pass->rgbgen_func.args[0];
			c = bound(0.0f, c, 1.0f);

			while((cnt)--)
			{
				dst[cnt][0] = c;
				dst[cnt][1] = c;
				dst[cnt][2] = c;
			}
		}
		break;

	case RGB_GEN_TOPCOLOR:
		if (cnt)
		{
			vec3_t rgb;
			R_FetchPlayerColour(shaderstate.curentity->topcolour, rgb);
			while((cnt)--)
			{
				dst[cnt][0] = rgb[0];
				dst[cnt][1] = rgb[1];
				dst[cnt][2] = rgb[2];
			}
		}
		break;
	case RGB_GEN_BOTTOMCOLOR:
		if (cnt)
		{
			vec3_t rgb;
			R_FetchPlayerColour(shaderstate.curentity->bottomcolour, rgb);
			while((cnt)--)
			{
				dst[cnt][0] = rgb[0];
				dst[cnt][1] = rgb[1];
				dst[cnt][2] = rgb[2];
			}
		}
		break;
	}
}
static void alphagen(const shaderpass_t *pass, int cnt, byte_vec4_t *srcb, avec4_t *srcf, avec4_t *dst, const mesh_t *mesh)
{
	float *table;
	float t;
	float f;
	vec3_t v1, v2;
	int i;

	switch (pass->alphagen)
	{
	default:
	case ALPHA_GEN_IDENTITY:
		if (shaderstate.flags & BEF_FORCETRANSPARENT)
		{
			while(cnt--)
				dst[cnt][3] = shaderstate.curentity->shaderRGBAf[3];
		}
		else
		{
			while(cnt--)
				dst[cnt][3] = 1;
		}
		break;

	case ALPHA_GEN_CONST:
		t = pass->alphagen_func.args[0];
		while(cnt--)
			dst[cnt][3] = t;
		break;

	case ALPHA_GEN_WAVE:
		table = FTableForFunc(pass->alphagen_func.type);
		f = pass->alphagen_func.args[2] + shaderstate.curtime * pass->alphagen_func.args[3];
		f = FTABLE_EVALUATE(table, f) * pass->alphagen_func.args[1] + pass->alphagen_func.args[0];
		t = bound(0.0f, f, 1.0f);
		while(cnt--)
			dst[cnt][3] = t;
		break;

	case ALPHA_GEN_PORTAL:
		//FIXME: should this be per-vert?
		if (r_refdef.recurse)
			f = 1;
		else
		{
			VectorAdd(mesh->xyz_array[0], shaderstate.curentity->origin, v1);
			VectorSubtract(r_origin, v1, v2);
			f = VectorLength(v2) * (1.0 / shaderstate.curshader->portaldist);
			f = bound(0.0f, f, 1.0f);
		}

		while(cnt--)
			dst[cnt][3] = f;
		break;

	case ALPHA_GEN_VERTEX:
		if (srcf)
		{
			while(cnt--)
			{
				dst[cnt][3] = srcf[cnt][3];
			}
		}
		else if (srcb)
		{
			float t = 1/255.0;
			while(cnt--)
			{
				dst[cnt][3] = srcb[cnt][3]*t;
			}
		}
		else
		{
			while(cnt--)
			{
				dst[cnt][3] = 1;
			}
			break;
		}
		break;

	case ALPHA_GEN_ENTITY:
		f = bound(0, shaderstate.curentity->shaderRGBAf[3], 1);
		while(cnt--)
		{
			dst[cnt][3] = f;
		}
		break;


	case ALPHA_GEN_SPECULAR:
		{
			VectorSubtract(r_origin, shaderstate.curentity->origin, v1);

			if (!Matrix3_Compare((const vec3_t*)shaderstate.curentity->axis, (const vec3_t*)axisDefault))
			{
				Matrix3_Multiply_Vec3(shaderstate.curentity->axis, v1, v2);
			}
			else
			{
				VectorCopy(v1, v2);
			}

			for (i = 0; i < cnt; i++)
			{
				VectorSubtract(v2, mesh->xyz_array[i], v1);
				f = DotProduct(v1, mesh->normals_array[i] ) * Q_rsqrt(DotProduct(v1,v1));
				f = f * f * f * f * f;
				dst[i][3] = bound (0.0f, f, 1.0f);
			}
		}
		break;
	}
}

static void BE_BindWhiteColours(unsigned int vertcount, VkBuffer *buffer, VkDeviceSize *offset)
{
	if (vertcount <= VK_FALLBACK_VERTICES)
	{
		*buffer = shaderstate.staticbuf;
		*offset = 0;
	}
	else
	{
		// Keep oversized draws safe on builds that use 32-bit indices.
		vec4_t *map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(*map), buffer, offset);
		unsigned int i;
		for (i = 0; i < vertcount; ++i)
			Vector4Set(map[i], 1, 1, 1, 1);
	}
}

// GL's VC test (gl_backend.c, PERMUTATION_VC): the one mesh's colours are the drawn entity's own per-vertex bake, the
// slice gl_alias.c installs after its bounds checks. 1: RGBA8 (vertlightbytes), 2: float (vertlightcolors), 0: not.
static int VKBE_EntityBake(void)
{
	const entity_t *e = shaderstate.curbatch ? shaderstate.curbatch->ent : NULL;
	const mesh_t *m = shaderstate.meshlist[0];
	uintptr_t p, base;
	if (!e || shaderstate.nummeshes != 1 || e->vertlightverts <= 0 || !m->numvertexes || m->numvertexes > e->vertlightverts)
		return 0;
	if (e->vertlightbytes && m->colors4b_array)
	{
		p = (uintptr_t)m->colors4b_array;
		base = (uintptr_t)e->vertlightbytes;
		return (p >= base && (p - base) % 4 == 0 && (p - base) / 4 <= (size_t)(e->vertlightverts - m->numvertexes)) ? 1 : 0;
	}
	if (e->vertlightcolors && m->colors4f_array[0])
	{
		p = (uintptr_t)m->colors4f_array[0];
		base = (uintptr_t)e->vertlightcolors;
		return (p >= base && (p - base) % sizeof(vec4_t) == 0 &&
			(p - base) / sizeof(vec4_t) <= (size_t)(e->vertlightverts - m->numvertexes)) ? 2 : 0;
	}
	return 0;
}

/*FTESurf Patch 2767: one colour for all of a draw's vertices, into streaming space. An unlit world surface named every
  vertex of the world's shared buffer (surf_undergrowth: 2.7 MB a frame for two beams and a crystal): just its own faces'
  are written, their indices read no others. Props of one colour share what an earlier draw of the frame wrote.*/
static void BE_BindOneColour(unsigned int vertcount, const vec4_t colour, VkBuffer *buffer, VkDeviceSize *offset)
{
	static struct
	{
		vec4_t colour;
		unsigned int epoch, count;
		VkBuffer buffer;
		VkDeviceSize offset;
	} made[4];	// this frame's
	/*FTESurf Patch 3023: those faces' draws of one colour share a sheet of the frame. Each reserved the whole buffer's room
	  for itself (surf_anomaly: ten waterfalls, 3 MB a frame), and the blocks for it were made in play. Writing the same
	  colour again is harmless to a draw already recorded; memory that has to be flushed or copied is not shared.*/
	static struct
	{
		vec4_t colour;
		unsigned int epoch, count;
		VkBuffer buffer;
		VkDeviceSize offset;
		vec4_t *map;
	} sheet[4];
	static unsigned int next, nextsheet, sheetverts;
	static VkBuffer sheetvbo;
	const entity_t *e = shaderstate.curbatch ? shaderstate.curbatch->ent : NULL;
	vec4_t *fte_restrict map = NULL;
	unsigned int i, mno;
	if (shaderstate.batchvbo && e && (e == &r_worldentity || (e->model && e->model->type == mod_brush)))
	{
		for (i = 0; i < countof(sheet) && !map; i++)
			if (sheet[i].epoch == vk_refract_epoch && sheet[i].count >= vertcount && !memcmp(sheet[i].colour, colour, sizeof(vec4_t)))
			{
				map = sheet[i].map;
				*buffer = sheet[i].buffer;
				*offset = sheet[i].offset;
			}
		if (!map)
		{
			if (sheetvbo != shaderstate.batchvbo->coord.vk.buff)
			{
				sheetvbo = shaderstate.batchvbo->coord.vk.buff;
				sheetverts = 0;
			}
			sheetverts = max(sheetverts, vertcount);	// as long as the longest so far, so the frame's others fit
			map = VKBE_AllocateStreamingSpace(DB_VBO, sheetverts * sizeof(vec4_t), buffer, offset);
			if (vk.dynbuf[DB_VBO]->stagingcoherent && vk.dynbuf[DB_VBO]->devicebuf == VK_NULL_HANDLE)
			{
				i = nextsheet++ % countof(sheet);
				Vector4Copy(colour, sheet[i].colour);
				sheet[i].epoch = vk_refract_epoch;
				sheet[i].count = sheetverts;
				sheet[i].buffer = *buffer;
				sheet[i].offset = *offset;
				sheet[i].map = map;
			}
		}
		for (mno = 0; mno < shaderstate.nummeshes; mno++)
		{
			const mesh_t *m = shaderstate.meshlist[mno];
			const unsigned int end = min(vertcount, m->vbofirstvert + m->numvertexes);
			for (i = m->vbofirstvert; i < end; i++)
				Vector4Copy(colour, map[i]);
		}
		return;
	}
	for (i = 0; i < countof(made); i++)
		if (made[i].epoch == vk_refract_epoch && made[i].count >= vertcount && !memcmp(made[i].colour, colour, sizeof(vec4_t)))
		{
			*buffer = made[i].buffer;
			*offset = made[i].offset;
			return;
		}
	map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(vec4_t), buffer, offset);
	for (i = 0; i < vertcount; i++)
		Vector4Copy(colour, map[i]);
	i = next++ % countof(made);
	Vector4Copy(colour, made[i].colour);
	made[i].epoch = vk_refract_epoch;
	made[i].count = vertcount;
	made[i].buffer = *buffer;
	made[i].offset = *offset;
}

static void BE_GenerateColourMods(unsigned int vertcount, const shaderpass_t *pass, VkBuffer *buffer, VkDeviceSize *offset)
{
	const mesh_t *m = shaderstate.meshlist[0];
	// Constant white (not RGB_GEN_IDENTITY, which applies identitylighting).
	// Avoid two strided passes over mapped memory for the same RGBA as the
	// static fallback. The snow field alone has 192k vertices per view.
	if (pass->rgbgen == RGB_GEN_CONST && pass->rgbgen_func.args[0] == 1 &&
		pass->rgbgen_func.args[1] == 1 && pass->rgbgen_func.args[2] == 1 &&
		pass->alphagen == ALPHA_GEN_IDENTITY && !(shaderstate.flags & BEF_FORCETRANSPARENT))
	{
		BE_BindWhiteColours(vertcount, buffer, offset);
		return;
	}
	if (					   ((pass->rgbgen == RGB_GEN_VERTEX_LIGHTING) ||
								(pass->rgbgen == RGB_GEN_VERTEX_EXACT) ||
								(pass->rgbgen == RGB_GEN_ONE_MINUS_VERTEX)) &&
								(pass->alphagen == ALPHA_GEN_VERTEX))
	{
		if (shaderstate.batchvbo)
		{	//just use the colour vbo provided
			*buffer = shaderstate.batchvbo->colours[0].vk.buff;
			*offset = shaderstate.batchvbo->colours[0].vk.offs;
			if (!*buffer)
				BE_BindWhiteColours(vertcount, buffer, offset);
		}
		else if (!m->colors4f_array[0] && !m->colors4b_array)
			BE_BindWhiteColours(vertcount, buffer, offset);
		else
		{	//we can't use the vbo due to gaps that we don't want to have to deal with
			//we can at least ensure that the data is written in one go to aid cpu cache.
			vec4_t *fte_restrict map;
			unsigned int mno;
			map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(vec4_t), buffer, offset);
			if (m->colors4f_array[0])
			{
				for (mno = 0; mno < shaderstate.nummeshes; mno++)
				{
					m = shaderstate.meshlist[mno];
					memcpy(map, m->colors4f_array[0], m->numvertexes * sizeof(vec4_t));
					map += m->numvertexes;
				}
			}
			else
			{
				for (mno = 0; mno < shaderstate.nummeshes; mno++)
				{
					uint32_t v;
					m = shaderstate.meshlist[mno];
					for (v = 0; v < m->numvertexes; v++)
						Vector4Scale(m->colors4b_array[v], 1.0/255, map[v]);
					map += m->numvertexes;
				}
			}
		}
	}
	else if (Shader_PassOneColour(pass))
	{	// FTESurf Patch 2764: worked out once. With a VBO the indices are the VBO's, so every vertex up to vertcount has it.
		static avec4_t white = {1, 1, 1, 1};
		avec4_t colour;
		Vector4Copy(white, colour);
		colourgen(pass, 1, NULL, &white, &colour, m);
		alphagen(pass, 1, NULL, &white, &colour, m);
		if (colour[0] == 1 && colour[1] == 1 && colour[2] == 1 && colour[3] == 1)
			BE_BindWhiteColours(vertcount, buffer, offset);
		else
			BE_BindOneColour(vertcount, colour, buffer, offset);
	}
	else
	{
		vec4_t *fte_restrict map;
		unsigned int mno;
		map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(vec4_t), buffer, offset);
		for (mno = 0; mno < shaderstate.nummeshes; mno++)
		{
			m = shaderstate.meshlist[mno];
			colourgen(pass, m->numvertexes, m->colors4b_array, m->colors4f_array[0], map, m);
			alphagen(pass, m->numvertexes, m->colors4b_array, m->colors4f_array[0], map, m);
			map += m->numvertexes;
		}
	}
}

/*********************************************************************************************************/
/*========================================== texture coord generation =====================================*/
static void tcgen_environment(float *st, unsigned int numverts, float *xyz, float *normal)
{
	int			i;
	vec3_t		viewer, reflected;
	float		d;

	vec3_t		rorg;

	RotateLightVector(shaderstate.curentity->axis, shaderstate.curentity->origin, r_origin, rorg);

	for (i = 0 ; i < numverts ; i++, xyz += sizeof(vecV_t)/sizeof(vec_t), normal += 3, st += 2 )
	{
		VectorSubtract (rorg, xyz, viewer);
		VectorNormalizeFast (viewer);

		d = DotProduct (normal, viewer);

		reflected[0] = normal[0]*2*d - viewer[0];
		reflected[1] = normal[1]*2*d - viewer[1];
		reflected[2] = normal[2]*2*d - viewer[2];

		st[0] = 0.5 + reflected[1] * 0.5;
		st[1] = 0.5 - reflected[2] * 0.5;
	}
}

static float *tcgen(const shaderpass_t *pass, int cnt, float *dst, const mesh_t *mesh)
{
	int i;
	vecV_t *src;
	switch (pass->tcgen)
	{
	default:
	case TC_GEN_BASE:
		return (float*)mesh->st_array;
	case TC_GEN_LIGHTMAP:
		return (float*)mesh->lmst_array[0];
	case TC_GEN_NORMAL:
		return (float*)mesh->normals_array;
	case TC_GEN_SVECTOR:
		return (float*)mesh->snormals_array;
	case TC_GEN_TVECTOR:
		return (float*)mesh->tnormals_array;
	case TC_GEN_ENVIRONMENT:
		if (!mesh->normals_array)
			return (float*)mesh->st_array;
		tcgen_environment(dst, cnt, (float*)mesh->xyz_array, (float*)mesh->normals_array);
		return dst;

	case TC_GEN_DOTPRODUCT:
		return dst;//mesh->st_array[0];
	case TC_GEN_VECTOR:
		src = mesh->xyz_array;
		for (i = 0; i < cnt; i++, dst += 2)
		{
			dst[0] = DotProduct(pass->tcgenvec[0], src[i]);
			dst[1] = DotProduct(pass->tcgenvec[1], src[i]);
		}
		return dst;
	}
}

/*src and dst can be the same address when tcmods are chained*/
static void tcmod(const tcmod_t *tcmod, int cnt, const float *src, float *dst, const mesh_t *mesh)
{
	float *table;
	float t1, t2;
	float cost, sint;
	int j;

	switch (tcmod->type)
	{
		case SHADER_TCMOD_ROTATE:
			cost = tcmod->args[0] * shaderstate.curtime;
			sint = R_FastSin(cost);
			cost = R_FastSin(cost + 0.25);

			for (j = 0; j < cnt; j++, dst+=2,src+=2)
			{
				t1 = cost * (src[0] - 0.5f) - sint * (src[1] - 0.5f) + 0.5f;
				t2 = cost * (src[1] - 0.5f) + sint * (src[0] - 0.5f) + 0.5f;
				dst[0] = t1;
				dst[1] = t2;
			}
			break;

		case SHADER_TCMOD_SCALE:
			t1 = tcmod->args[0];
			t2 = tcmod->args[1];

			for (j = 0; j < cnt; j++, dst+=2,src+=2)
			{
				dst[0] = src[0] * t1;
				dst[1] = src[1] * t2;
			}
			break;

		case SHADER_TCMOD_TURB:
			t1 = tcmod->args[2] + shaderstate.curtime * tcmod->args[3];
			t2 = tcmod->args[1];

			for (j = 0; j < cnt; j++, dst+=2,src+=2)
			{
				dst[0] = src[0] + R_FastSin (src[0]*t2+t1) * t2;
				dst[1] = src[1] + R_FastSin (src[1]*t2+t1) * t2;
			}
			break;

		case SHADER_TCMOD_STRETCH:
			table = FTableForFunc(tcmod->args[0]);
			t2 = tcmod->args[3] + shaderstate.curtime * tcmod->args[4];
			t1 = FTABLE_EVALUATE(table, t2) * tcmod->args[2] + tcmod->args[1];
			t1 = t1 ? 1.0f / t1 : 1.0f;
			t2 = 0.5f - 0.5f * t1;
			for (j = 0; j < cnt; j++, dst+=2,src+=2)
			{
				dst[0] = src[0] * t1 + t2;
				dst[1] = src[1] * t1 + t2;
			}
			break;

		case SHADER_TCMOD_SCROLL:
			t1 = tcmod->args[0] * shaderstate.curtime;
			t2 = tcmod->args[1] * shaderstate.curtime;

			for (j = 0; j < cnt; j++, dst += 2, src+=2)
			{
				dst[0] = src[0] + t1;
				dst[1] = src[1] + t2;
			}
			break;

		case SHADER_TCMOD_TRANSFORM:
			for (j = 0; j < cnt; j++, dst+=2, src+=2)
			{
				t1 = src[0];
				t2 = src[1];
				dst[0] = t1 * tcmod->args[0] + t2 * tcmod->args[2] + tcmod->args[4];
				dst[1] = t1 * tcmod->args[1] + t2 * tcmod->args[3] + tcmod->args[5];
			}
			break;

		case SHADER_TCMOD_PAGE:
		default:
			for (j = 0; j < cnt; j++, dst += 2, src+=2)
			{
				dst[0] = src[0];
				dst[1] = src[1];
			}
			break;
	}
}

static void BE_GenerateTCMods(const shaderpass_t *pass, float *dest)
{
	mesh_t *mesh;
	unsigned int mno;
	int i;
	float *src;
	for (mno = 0; mno < shaderstate.nummeshes; mno++)
	{
		mesh = shaderstate.meshlist[mno];
		src = tcgen(pass, mesh->numvertexes, dest, mesh);
		//tcgen might return unmodified info
		if (pass->numtcmods)
		{
			tcmod(&pass->tcmods[0], mesh->numvertexes, src, dest, mesh);
			for (i = 1; i < pass->numtcmods; i++)
			{
				tcmod(&pass->tcmods[i], mesh->numvertexes, dest, dest, mesh);
			}
		}
		else if (src != dest)
		{
			memcpy(dest, src, sizeof(vec2_t)*mesh->numvertexes);
		}
		dest += mesh->numvertexes*2;
	}
}

//end texture coords
/*******************************************************************************************************************/
static void deformgen(const deformv_t *deformv, int cnt, vecV_t *src, vecV_t *dst, const mesh_t *mesh)
{
	float *table;
	int j, k;
	float args[4];
	float deflect;
	switch (deformv->type)
	{
	default:
	case DEFORMV_NONE:
		if (src != dst)
			memcpy(dst, src, sizeof(*src)*cnt);
		break;

	case DEFORMV_WAVE:
		if (!mesh->normals_array)
		{
			if (src != dst)
				memcpy(dst, src, sizeof(*src)*cnt);
			return;
		}
		args[0] = deformv->func.args[0];
		args[1] = deformv->func.args[1];
		args[3] = deformv->func.args[2] + deformv->func.args[3] * shaderstate.curtime;
		table = FTableForFunc(deformv->func.type);

		for ( j = 0; j < cnt; j++ )
		{
			deflect = deformv->args[0] * (src[j][0]+src[j][1]+src[j][2]) + args[3];
			deflect = FTABLE_EVALUATE(table, deflect) * args[1] + args[0];

			// Deflect vertex along its normal by wave amount
			VectorMA(src[j], deflect, mesh->normals_array[j], dst[j]);
		}
		break;

	case DEFORMV_NORMAL:
		//normal does not actually move the verts, but it does change the normals array
		//we don't currently support that.
		if (src != dst)
			memcpy(dst, src, sizeof(*src)*cnt);
/*
		args[0] = deformv->args[1] * shaderstate.curtime;

		for ( j = 0; j < cnt; j++ )
		{
			args[1] = normalsArray[j][2] * args[0];

			deflect = deformv->args[0] * R_FastSin(args[1]);
			normalsArray[j][0] *= deflect;
			deflect = deformv->args[0] * R_FastSin(args[1] + 0.25);
			normalsArray[j][1] *= deflect;
			VectorNormalizeFast(normalsArray[j]);
		}
*/		break;

	case DEFORMV_MOVE:
		table = FTableForFunc(deformv->func.type);
		deflect = deformv->func.args[2] + shaderstate.curtime * deformv->func.args[3];
		deflect = FTABLE_EVALUATE(table, deflect) * deformv->func.args[1] + deformv->func.args[0];

		for ( j = 0; j < cnt; j++ )
			VectorMA(src[j], deflect, deformv->args, dst[j]);
		break;

	case DEFORMV_BULGE:
		args[0] = deformv->args[0]/(2*M_PI);
		args[1] = deformv->args[1];
		args[2] = shaderstate.curtime * deformv->args[2]/(2*M_PI);

		for (j = 0; j < cnt; j++)
		{
			deflect = R_FastSin(mesh->st_array[j][0]*args[0] + args[2])*args[1];
			dst[j][0] = src[j][0]+deflect*mesh->normals_array[j][0];
			dst[j][1] = src[j][1]+deflect*mesh->normals_array[j][1];
			dst[j][2] = src[j][2]+deflect*mesh->normals_array[j][2];
		}
		break;

	case DEFORMV_AUTOSPRITE:
		if (mesh->numindexes < 6)
			break;

		for (j = 0; j < cnt-3; j+=4, src+=4, dst+=4)
		{
			vec3_t mid, d;
			float radius;
			mid[0] = 0.25*(src[0][0] + src[1][0] + src[2][0] + src[3][0]);
			mid[1] = 0.25*(src[0][1] + src[1][1] + src[2][1] + src[3][1]);
			mid[2] = 0.25*(src[0][2] + src[1][2] + src[2][2] + src[3][2]);
			VectorSubtract(src[0], mid, d);
			radius = 2*VectorLength(d);

			for (k = 0; k < 4; k++)
			{
				dst[k][0] = mid[0] + radius*((mesh->st_array[j+k][0]-0.5)*r_refdef.m_view[0+0]-(mesh->st_array[j+k][1]-0.5)*r_refdef.m_view[0+1]);
				dst[k][1] = mid[1] + radius*((mesh->st_array[j+k][0]-0.5)*r_refdef.m_view[4+0]-(mesh->st_array[j+k][1]-0.5)*r_refdef.m_view[4+1]);
				dst[k][2] = mid[2] + radius*((mesh->st_array[j+k][0]-0.5)*r_refdef.m_view[8+0]-(mesh->st_array[j+k][1]-0.5)*r_refdef.m_view[8+1]);
			}
		}
		break;

	case DEFORMV_AUTOSPRITE2:
		if (mesh->numindexes < 6)
			break;

		for (k = 0; k < mesh->numindexes; k += 6)
		{
			int long_axis, short_axis;
			vec3_t axis;
			float len[3];
			mat3_t m0, m1, m2, result;
			float *quad[4];
			vec3_t rot_centre, tv, tv2;

			quad[0] = (float *)(src + mesh->indexes[k+0]);
			quad[1] = (float *)(src + mesh->indexes[k+1]);
			quad[2] = (float *)(src + mesh->indexes[k+2]);

			for (j = 2; j >= 0; j--)
			{
				quad[3] = (float *)(src + mesh->indexes[k+3+j]);
				if (!VectorEquals (quad[3], quad[0]) &&
					!VectorEquals (quad[3], quad[1]) &&
					!VectorEquals (quad[3], quad[2]))
				{
					break;
				}
			}

			// build a matrix were the longest axis of the billboard is the Y-Axis
			VectorSubtract(quad[1], quad[0], m0[0]);
			VectorSubtract(quad[2], quad[0], m0[1]);
			VectorSubtract(quad[2], quad[1], m0[2]);
			len[0] = DotProduct(m0[0], m0[0]);
			len[1] = DotProduct(m0[1], m0[1]);
			len[2] = DotProduct(m0[2], m0[2]);

			if ((len[2] > len[1]) && (len[2] > len[0]))
			{
				if (len[1] > len[0])
				{
					long_axis = 1;
					short_axis = 0;
				}
				else
				{
					long_axis = 0;
					short_axis = 1;
				}
			}
			else if ((len[1] > len[2]) && (len[1] > len[0]))
			{
				if (len[2] > len[0])
				{
					long_axis = 2;
					short_axis = 0;
				}
				else
				{
					long_axis = 0;
					short_axis = 2;
				}
			}
			else //if ( (len[0] > len[1]) && (len[0] > len[2]) )
			{
				if (len[2] > len[1])
				{
					long_axis = 2;
					short_axis = 1;
				}
				else
				{
					long_axis = 1;
					short_axis = 2;
				}
			}

			if (DotProduct(m0[long_axis], m0[short_axis]))
			{
				VectorNormalize2(m0[long_axis], axis);
				VectorCopy(axis, m0[1]);

				if (axis[0] || axis[1])
				{
					VectorVectors(m0[1], m0[2], m0[0]);
				}
				else
				{
					VectorVectors(m0[1], m0[0], m0[2]);
				}
			}
			else
			{
				VectorNormalize2(m0[long_axis], axis);
				VectorNormalize2(m0[short_axis], m0[0]);
				VectorCopy(axis, m0[1]);
				CrossProduct(m0[0], m0[1], m0[2]);
			}

			for (j = 0; j < 3; j++)
				rot_centre[j] = (quad[0][j] + quad[1][j] + quad[2][j] + quad[3][j]) * 0.25;

			if (shaderstate.curentity)
			{
				VectorAdd(shaderstate.curentity->origin, rot_centre, tv);
			}
			else
			{
				VectorCopy(rot_centre, tv);
			}
			VectorSubtract(r_origin, tv, tv);

			// filter any longest-axis-parts off the camera-direction
			deflect = -DotProduct(tv, axis);

			VectorMA(tv, deflect, axis, m1[2]);
			VectorNormalizeFast(m1[2]);
			VectorCopy(axis, m1[1]);
			CrossProduct(m1[1], m1[2], m1[0]);

			Matrix3_Transpose(m1, m2);
			Matrix3_Multiply(m2, m0, result);

			for (j = 0; j < 4; j++)
			{
				int v = ((vecV_t*)quad[j]-src);
				VectorSubtract(quad[j], rot_centre, tv);
				Matrix3_Multiply_Vec3((void *)result, tv, tv2);
				VectorAdd(rot_centre, tv2, dst[v]);
			}
		}
		break;

//	case DEFORMV_PROJECTION_SHADOW:
//		break;
	}
}

// Map preparation has no draw, command buffer, current material or active pipeline.
static int BE_PipelineRenderPass(unsigned int permu)
{
	int i = (permu&PERMUTATION_BEM_DEPTHONLY)?RP_DEPTHONLY:RP_FULLCLEAR;
	if (permu&PERMUTATION_BEM_MULTISAMPLE)
		i |= RP_MULTISAMPLE;
	if (permu&PERMUTATION_BEM_FP16)
		i |= RP_FP16;
	if (permu&PERMUTATION_BEM_RGB10)
		i |= RP_RGB10;
	if (permu&PERMUTATION_BEM_VR)
		i |= RP_VR;
	if (permu&PERMUTATION_BEM_RGBA8)
		i |= RP_RGBA8;
	if (permu&PERMUTATION_BEM_R32F)
		i |= RP_R32F;
	return i;
}
// quiet: a warm-up worker thread. No console, no debug names, and its render
// pass must already be in the cache (VK_TryGetRenderPass fills it unsynchronized).
// cache: VK_NULL_HANDLE for the shared vk.pipelinecache.
// cvars: VKBE_WarmResolveCvars' results for p (any thread), or NULL to look them up (main thread only).
static VkResult BE_CreatePipeline(program_t *p, unsigned int shaderflags, unsigned int blendflags, unsigned int permu, VkPipeline *result, qboolean quiet, VkPipelineCache cache, cvar_t *const *cvars)
{
	VkDynamicState dynamicStateEnables[4]={0};
	VkPipelineDynamicStateCreateInfo dyn = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	VkVertexInputBindingDescription vbinds[VK_BUFF_ALL] = {{0}};
	VkVertexInputAttributeDescription vattrs[VK_BUFF_ALL] = {{0}};
	VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
	VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	VkPipelineColorBlendAttachmentState att_state[1];
	VkGraphicsPipelineCreateInfo pipeCreateInfo = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	VkPipelineShaderStageCreateInfo shaderStages[2] = {{0}};
	VkPipelineRasterizationStateRasterizationOrderAMD ro = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_RASTERIZATION_ORDER_AMD};	//long enough names for you?
#ifdef VK_KHR_fragment_shading_rate
	VkPipelineFragmentShadingRateStateCreateInfoKHR shadingrate = {VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR};
#endif
	struct specdata_s
	{
		int alphamode;
		int source_cutout_coverage;
		int permu[16];
		union
		{
			float f;
			int i;
		} cvars[64];
	} specdata = {0};	//FTESurf Patch 3011: Mesa's cache key is made of all of it, also of what no map entry names
	VkSpecializationMapEntry specentries[256] = {{0}};
	VkSpecializationInfo specInfo = {0}, *bugsbeware;
	VkResult err;
	uint32_t i, s, k = 0;
	unsigned char *cvardata;

	if (!p->vert || !p->frag)
		Sys_Error("program missing required shader\n");	//PANIC


	if (permu&PERMUTATION_BEM_WIREFRAME)
	{
		blendflags |= SBITS_MISC_NODEPTHTEST;
		blendflags &= ~SBITS_MISC_DEPTHWRITE;

		blendflags &= ~(SHADER_CULL_FRONT|SHADER_CULL_BACK);
	}

	dyn.flags = 0;
	dyn.dynamicStateCount = 0;
	dyn.pDynamicStates = dynamicStateEnables;

	//it wasn't supposed to be like this!
	//this stuff gets messy with tcmods and rgbgen/alphagen stuff
	vbinds[VK_BUFF_POS].binding = VK_BUFF_POS;
	vbinds[VK_BUFF_POS].stride = sizeof(vecV_t);
	vbinds[VK_BUFF_POS].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
	vattrs[VK_BUFF_POS].binding = vbinds[VK_BUFF_POS].binding;
	vattrs[VK_BUFF_POS].location = VK_BUFF_POS;
	vattrs[VK_BUFF_POS].format = VK_FORMAT_R32G32B32_SFLOAT;
	vattrs[VK_BUFF_POS].offset = 0;
	vbinds[VK_BUFF_TC].binding = VK_BUFF_TC;
	vbinds[VK_BUFF_TC].stride = sizeof(vec2_t);
	vbinds[VK_BUFF_TC].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
	vattrs[VK_BUFF_TC].binding = vbinds[VK_BUFF_TC].binding;
	vattrs[VK_BUFF_TC].location = VK_BUFF_TC;
	vattrs[VK_BUFF_TC].format = VK_FORMAT_R32G32_SFLOAT;
	vattrs[VK_BUFF_TC].offset = 0;
	vbinds[VK_BUFF_COL].binding = VK_BUFF_COL;
	vbinds[VK_BUFF_COL].stride = (permu & PERMUTATION_VERTEX_COLOUR_UNORM8) ? 4 : sizeof(vec4_t);
	vbinds[VK_BUFF_COL].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
	vattrs[VK_BUFF_COL].binding = vbinds[VK_BUFF_COL].binding;
	vattrs[VK_BUFF_COL].location = VK_BUFF_COL;
	vattrs[VK_BUFF_COL].format = (permu & PERMUTATION_VERTEX_COLOUR_UNORM8) ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R32G32B32A32_SFLOAT;
	vattrs[VK_BUFF_COL].offset = 0;
	vbinds[VK_BUFF_LMTC].binding = VK_BUFF_LMTC;
	vbinds[VK_BUFF_LMTC].stride = sizeof(vec2_t);
	vbinds[VK_BUFF_LMTC].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
	vattrs[VK_BUFF_LMTC].binding = vbinds[VK_BUFF_LMTC].binding;
	vattrs[VK_BUFF_LMTC].location = VK_BUFF_LMTC;
	vattrs[VK_BUFF_LMTC].format = VK_FORMAT_R32G32_SFLOAT;
	vattrs[VK_BUFF_LMTC].offset = 0;

	//fixme: in all seriousness, why is this not a single buffer?
	vbinds[VK_BUFF_NORM].binding = VK_BUFF_NORM;
	vbinds[VK_BUFF_NORM].stride = sizeof(vec3_t);
	vbinds[VK_BUFF_NORM].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
	vattrs[VK_BUFF_NORM].binding = vbinds[VK_BUFF_NORM].binding;
	vattrs[VK_BUFF_NORM].location = VK_BUFF_NORM;
	vattrs[VK_BUFF_NORM].format = VK_FORMAT_R32G32B32_SFLOAT;
	vattrs[VK_BUFF_NORM].offset = 0;
	vbinds[VK_BUFF_SDIR].binding = VK_BUFF_SDIR;
	vbinds[VK_BUFF_SDIR].stride = sizeof(vec3_t);
	vbinds[VK_BUFF_SDIR].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
	vattrs[VK_BUFF_SDIR].binding = vbinds[VK_BUFF_SDIR].binding;
	vattrs[VK_BUFF_SDIR].location = VK_BUFF_SDIR;
	vattrs[VK_BUFF_SDIR].format = VK_FORMAT_R32G32B32_SFLOAT;
	vattrs[VK_BUFF_SDIR].offset = 0;
	vbinds[VK_BUFF_TDIR].binding = VK_BUFF_TDIR;
	vbinds[VK_BUFF_TDIR].stride = sizeof(vec3_t);
	vbinds[VK_BUFF_TDIR].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
	vattrs[VK_BUFF_TDIR].binding = vbinds[VK_BUFF_TDIR].binding;
	vattrs[VK_BUFF_TDIR].location = VK_BUFF_TDIR;
	vattrs[VK_BUFF_TDIR].format = VK_FORMAT_R32G32B32_SFLOAT;
	vattrs[VK_BUFF_TDIR].offset = 0;

	vi.vertexBindingDescriptionCount = VK_BUFF_MAX;
	vi.vertexAttributeDescriptionCount = VK_BUFF_MAX;
#ifdef SKELETALMODELS
	if (p->supportedpermutations & PERMUTATION_SKELETAL)
	{	//FTESurf Patch 2487: the blob declares v_bone and v_weight. A posed draw reads the model's own per vertex; any
		//other draw of the program reads one constant entry of the stand-in VKBE_BindBones binds (SKELETAL off: unused).
		const qboolean posed = (permu & PERMUTATION_SKELETAL) != 0;
		vbinds[VK_BUFF_BONENUMS].binding = VK_BUFF_BONENUMS;
		vbinds[VK_BUFF_BONENUMS].stride = posed ? sizeof(bone_vec4_t) : 0;
		vbinds[VK_BUFF_BONENUMS].inputRate = posed ? VK_VERTEX_INPUT_RATE_VERTEX : VK_VERTEX_INPUT_RATE_INSTANCE;
		vattrs[VK_BUFF_BONENUMS].binding = VK_BUFF_BONENUMS;
		vattrs[VK_BUFF_BONENUMS].location = VK_BUFF_BONENUMS;
		vattrs[VK_BUFF_BONENUMS].format = VK_BONE_INDEX_FORMAT;
		vattrs[VK_BUFF_BONENUMS].offset = 0;
		vbinds[VK_BUFF_BONEWEIGHTS].binding = VK_BUFF_BONEWEIGHTS;
		vbinds[VK_BUFF_BONEWEIGHTS].stride = posed ? sizeof(vec4_t) : 0;
		vbinds[VK_BUFF_BONEWEIGHTS].inputRate = vbinds[VK_BUFF_BONENUMS].inputRate;
		vattrs[VK_BUFF_BONEWEIGHTS].binding = VK_BUFF_BONEWEIGHTS;
		vattrs[VK_BUFF_BONEWEIGHTS].location = VK_BUFF_BONEWEIGHTS;
		vattrs[VK_BUFF_BONEWEIGHTS].format = VK_FORMAT_R32G32B32A32_SFLOAT;
		vattrs[VK_BUFF_BONEWEIGHTS].offset = 0;
		vi.vertexBindingDescriptionCount = vi.vertexAttributeDescriptionCount = VK_BUFF_ALL;
	}
#endif
	vi.pVertexBindingDescriptions = vbinds;
	vi.pVertexAttributeDescriptions = vattrs;

	ia.topology = (blendflags&SBITS_LINES)?VK_PRIMITIVE_TOPOLOGY_LINE_LIST:VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	vp.viewportCount = 1;
	dynamicStateEnables[dyn.dynamicStateCount++] =	VK_DYNAMIC_STATE_VIEWPORT;
	vp.scissorCount = 1;
	dynamicStateEnables[dyn.dynamicStateCount++] =	VK_DYNAMIC_STATE_SCISSOR;
	rs.polygonMode = ((permu & (PERMUTATION_BEM_WIREFRAME | PERMUTATION_MATERIAL_LINES)) && vk.fillmodenonsolid) ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
	rs.lineWidth = 1;
	if (vk.widelines && ((blendflags & SBITS_LINES) || rs.polygonMode == VK_POLYGON_MODE_LINE))
		dynamicStateEnables[dyn.dynamicStateCount++] = VK_DYNAMIC_STATE_LINE_WIDTH;	//FTESurf Patch 2842: the draw's (VKBE_LineWidth)
	rs.cullMode = ((shaderflags&SHADER_CULL_FRONT)?VK_CULL_MODE_FRONT_BIT:0) | ((shaderflags&SHADER_CULL_BACK)?VK_CULL_MODE_BACK_BIT:0);
	rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	rs.depthClampEnable = (permu & PERMUTATION_SUN_DEPTH_CLAMP) != 0;
	rs.rasterizerDiscardEnable = VK_FALSE;
	if (shaderflags & SHADER_POLYGONOFFSET)
	{
		rs.depthBiasEnable = VK_TRUE;	//FTESurf Patch 2701: the amounts are the draw's (VKBE_DepthBias)
		dynamicStateEnables[dyn.dynamicStateCount++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
	}
	else
		rs.depthBiasEnable = VK_FALSE;

	if (vk.amd_rasterization_order)
	{
		unsigned int b = blendflags & SBITS_BLEND_BITS;
		//we potentially allow a little z-fighting if they're equal. a single batch shouldn't really have such primitives.
		//must be no blending, or additive blending.
		switch(blendflags & SBITS_DEPTHFUNC_BITS)
		{
		case SBITS_DEPTHFUNC_EQUAL:
			break;
		default:
			if ((blendflags&(SBITS_MISC_NODEPTHTEST|SBITS_MISC_DEPTHWRITE)) == SBITS_MISC_DEPTHWRITE &&
				(!b || b == (SBITS_SRCBLEND_ONE|SBITS_DSTBLEND_ZERO) || b == SBITS_DSTBLEND_ONE))
			{
				rs.pNext = &ro;
				ro.rasterizationOrder = VK_RASTERIZATION_ORDER_RELAXED_AMD;
			}
		}
	}

	ms.pSampleMask = NULL;
	ms.alphaToCoverageEnable = (permu & PERMUTATION_SOURCE_CUTOUT_COVERAGE) != 0;
	if (permu & PERMUTATION_BEM_MULTISAMPLE)
		ms.rasterizationSamples = vk.multisamplebits;
	else
		ms.rasterizationSamples = 1;
//	ms.sampleShadingEnable = VK_TRUE;	//call the fragment shader multiple times, instead of just once per final pixel
//	ms.minSampleShading = 0.25;
	ds.depthTestEnable = (blendflags&SBITS_MISC_NODEPTHTEST)?VK_FALSE:VK_TRUE;
	ds.depthWriteEnable = (blendflags&SBITS_MISC_DEPTHWRITE)?VK_TRUE:VK_FALSE;
	switch(blendflags & SBITS_DEPTHFUNC_BITS)
	{
	default:
	case SBITS_DEPTHFUNC_CLOSEREQUAL:	ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;	break;
	case SBITS_DEPTHFUNC_EQUAL:			ds.depthCompareOp = VK_COMPARE_OP_EQUAL;			break;
	case SBITS_DEPTHFUNC_CLOSER:		ds.depthCompareOp = VK_COMPARE_OP_LESS;				break;
	case SBITS_DEPTHFUNC_FURTHER:		ds.depthCompareOp = VK_COMPARE_OP_GREATER;			break;
	}
	ds.depthBoundsTestEnable = VK_FALSE;
	ds.back.failOp = VK_STENCIL_OP_KEEP;
	ds.back.passOp = VK_STENCIL_OP_KEEP;
	ds.back.compareOp = VK_COMPARE_OP_NEVER;//VK_COMPARE_OP_ALWAYS;
	ds.stencilTestEnable = VK_FALSE;
	ds.front = ds.back;
	memset(att_state, 0, sizeof(att_state));
	att_state[0].colorWriteMask =
		((blendflags&SBITS_MASK_RED)?0:VK_COLOR_COMPONENT_R_BIT) |
		((blendflags&SBITS_MASK_GREEN)?0:VK_COLOR_COMPONENT_G_BIT) |
		((blendflags&SBITS_MASK_BLUE)?0:VK_COLOR_COMPONENT_B_BIT) |
		((blendflags&SBITS_MASK_ALPHA)?0:VK_COLOR_COMPONENT_A_BIT);

	if ((blendflags & SBITS_BLEND_BITS) && (blendflags & SBITS_BLEND_BITS)!=(SBITS_SRCBLEND_ONE|SBITS_DSTBLEND_ZERO))
	{
		switch(blendflags & SBITS_SRCBLEND_BITS)
		{
		case SBITS_SRCBLEND_ZERO:					att_state[0].srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;				att_state[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;				break;
		case SBITS_SRCBLEND_ONE:					att_state[0].srcColorBlendFactor = VK_BLEND_FACTOR_ONE;					att_state[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;					break;
		case SBITS_SRCBLEND_DST_COLOR:				att_state[0].srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR;			att_state[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_DST_ALPHA;			break;
		case SBITS_SRCBLEND_ONE_MINUS_DST_COLOR:	att_state[0].srcColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;	att_state[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;	break;
		case SBITS_SRCBLEND_SRC_ALPHA:				att_state[0].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;			att_state[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;			break;
		case SBITS_SRCBLEND_ONE_MINUS_SRC_ALPHA:	att_state[0].srcColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;	att_state[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;	break;
		case SBITS_SRCBLEND_DST_ALPHA:				att_state[0].srcColorBlendFactor = VK_BLEND_FACTOR_DST_ALPHA;			att_state[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_DST_ALPHA;			break;
		case SBITS_SRCBLEND_ONE_MINUS_DST_ALPHA:	att_state[0].srcColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;	att_state[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;	break;
		case SBITS_SRCBLEND_ALPHA_SATURATE:			att_state[0].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;	att_state[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;	break;
		default:	Sys_Error("Bad shader blend src\n"); return VK_ERROR_INITIALIZATION_FAILED;
		}
		switch(blendflags & SBITS_DSTBLEND_BITS)
		{
		case SBITS_DSTBLEND_ZERO:					att_state[0].dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;				att_state[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;				break;
		case SBITS_DSTBLEND_ONE:					att_state[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE;					att_state[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;					break;
		case SBITS_DSTBLEND_SRC_ALPHA:				att_state[0].dstColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;			att_state[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;			break;
		case SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA:	att_state[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;	att_state[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;	break;
		case SBITS_DSTBLEND_DST_ALPHA:				att_state[0].dstColorBlendFactor = VK_BLEND_FACTOR_DST_ALPHA;			att_state[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_DST_ALPHA;			break;
		case SBITS_DSTBLEND_ONE_MINUS_DST_ALPHA:	att_state[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;	att_state[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;	break;
		case SBITS_DSTBLEND_SRC_COLOR:				att_state[0].dstColorBlendFactor = VK_BLEND_FACTOR_SRC_COLOR;			att_state[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;			break;
		case SBITS_DSTBLEND_ONE_MINUS_SRC_COLOR:	att_state[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;	att_state[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;	break;
		default:	Sys_Error("Bad shader blend dst\n"); return VK_ERROR_INITIALIZATION_FAILED;
		}
		att_state[0].colorBlendOp = VK_BLEND_OP_ADD;
		att_state[0].alphaBlendOp = VK_BLEND_OP_ADD;
		att_state[0].blendEnable = VK_TRUE;
		// FTESurf Patch 871 (gl_backend.c BE_SendPassBlendDepthMask): in a coverage target alpha is coverage --
		// a blend over the target adds to it, an additive one leaves it -- so the target composites premultiplied.
		if (permu & PERMUTATION_BEM_COVERAGE)
		{
			if (att_state[0].dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA)
			{
				att_state[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
				att_state[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
			}
			else if (att_state[0].dstColorBlendFactor == VK_BLEND_FACTOR_ONE)
			{
				att_state[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
				att_state[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
			}
		}
	}
	else
	{
		att_state[0].blendEnable = VK_FALSE;
	}
	if (permu&PERMUTATION_BEM_DEPTHONLY)
		cb.attachmentCount = 0;
	else
		cb.attachmentCount = 1;
	cb.pAttachments = att_state;


	s = 0;
	specentries[s].constantID = 0;
	specentries[s].offset = offsetof(struct specdata_s, alphamode);
	specentries[s].size = sizeof(specdata.alphamode);
	s++;
	switch (blendflags & SBITS_ATEST_BITS)
	{
	case SBITS_ATEST_GE128: specdata.alphamode = 3; break;
	case SBITS_ATEST_GT0: specdata.alphamode = 2; break;
	case SBITS_ATEST_LT128: specdata.alphamode = 1; break;
	default: specdata.alphamode = 0; break;
	}

	if (p->sourcecutoutcoverage)
	{
		// Reserved pipeline constant in vulkan/sys/source_cutout.h.
		specentries[s].constantID = 1;
		specentries[s].offset = offsetof(struct specdata_s, source_cutout_coverage);
		specentries[s].size = sizeof(specdata.source_cutout_coverage);
		specdata.source_cutout_coverage = ms.alphaToCoverageEnable;
		s++;
	}

	for (i = 0; i < countof(specdata.permu); i++)
	{
		specentries[s].constantID = 16+i;
		specentries[s].offset = offsetof(struct specdata_s, permu[i]);
		specentries[s].size = sizeof(specdata.permu[i]);
		s++;
		specdata.permu[i] = !!(permu & (1u<<i));
	}

	//cvars
	for (cvardata = p->cvardata, i = 0; cvardata < p->cvardata + p->cvardatasize; )
	{
		unsigned short id = (cvardata[0]<<8)|cvardata[1];
		unsigned char type = cvardata[2], size = cvardata[3]-'0';
		char *name;
		cvar_t *var;
		unsigned int u;

		cvardata += 4;
		name = cvardata;
		cvardata += strlen(name)+1;

		if (i + size > countof(specdata.cvars))
			break;	//error

		if (type >= 'A' && type <= 'Z')
		{	//args will be handled by the blob loader.
			for (u = 0; u < size && u < 4; u++)
			{
				specentries[s].constantID = id;
				specentries[s].offset = offsetof(struct specdata_s, cvars[i]);
				specentries[s].size = sizeof(specdata.cvars[i]);

				if (type == 'B' && size == 1 && !strcmp(name, "linearblend"))
					specdata.cvars[i].i = (permu & PERMUTATION_SOURCE_LINEAR_BLEND) != 0;
				else
					specdata.cvars[i].i = ((unsigned int)cvardata[u*4+0]<<24)|(cvardata[u*4+1]<<16)|(cvardata[u*4+2]<<8)|(cvardata[u*4+3]<<0);
				s++;
				i++;
				id++;
			}
		}
		else
		{
			var = cvars ? cvars[k++] : Shader_FindCvar(name);
			if (var)
			{
				for (u = 0; u < size && u < 4; u++)
				{
					specentries[s].constantID = id;
					specentries[s].offset = offsetof(struct specdata_s, cvars[i]);
					specentries[s].size = sizeof(specdata.cvars[i]);

					if (type == 'i')
						specdata.cvars[i].i = var->ival;
					else
						specdata.cvars[i].f = var->vec4[u];
					s++;
					i++;
					id++;
				}
			}
		}
		cvardata += 4*size;
	}

	specInfo.mapEntryCount = s;
	specInfo.pMapEntries = specentries;
	specInfo.dataSize = sizeof(specdata);
	specInfo.pData = &specdata;

#if 0//def _DEBUG
	//vk_layer_lunarg_drawstate fucks up and pokes invalid bits of stack.
	bugsbeware = Z_Malloc(sizeof(*bugsbeware) + sizeof(*specentries)*s + sizeof(specdata));
	*bugsbeware = specInfo;
	bugsbeware->pData = bugsbeware+1;
	bugsbeware->pMapEntries = (VkSpecializationMapEntry*)((char*)bugsbeware->pData + specInfo.dataSize);
	memcpy((void*)bugsbeware->pData, specInfo.pData, specInfo.dataSize);
	memcpy((void*)bugsbeware->pMapEntries, specInfo.pMapEntries, sizeof(*specInfo.pMapEntries)*specInfo.mapEntryCount);
#else
	bugsbeware = &specInfo;
#endif
	//fixme: add more specialisations for custom cvars (yes, this'll flush+reload pipelines if they're changed)
	//fixme: add specialisations for permutations I guess
	//fixme: add geometry+tesselation support. because we can.

	shaderStages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	shaderStages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	shaderStages[0].module = p->vert;
	shaderStages[0].pName = "main";
	shaderStages[0].pSpecializationInfo = bugsbeware;
	shaderStages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	shaderStages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	shaderStages[1].module = p->frag;
	shaderStages[1].pName = "main";
	shaderStages[1].pSpecializationInfo = bugsbeware;

	pipeCreateInfo.flags				= 0;
	pipeCreateInfo.stageCount			= countof(shaderStages);
	pipeCreateInfo.pStages				= shaderStages;
	pipeCreateInfo.pVertexInputState	= &vi;
	pipeCreateInfo.pInputAssemblyState	= &ia;
	pipeCreateInfo.pTessellationState	= NULL;	//null is okay!
	pipeCreateInfo.pViewportState		= &vp;
	pipeCreateInfo.pRasterizationState	= &rs;
	pipeCreateInfo.pMultisampleState	= &ms;
	pipeCreateInfo.pDepthStencilState	= &ds;
	pipeCreateInfo.pColorBlendState		= &cb;
	pipeCreateInfo.pDynamicState		= &dyn;
	pipeCreateInfo.layout				= p->layout;
	i = BE_PipelineRenderPass(permu);
	err = VK_TryGetRenderPass(i, &pipeCreateInfo.renderPass);
	if (err)
		return err;
	pipeCreateInfo.subpass				= 0;
	pipeCreateInfo.basePipelineHandle	= VK_NULL_HANDLE;
	pipeCreateInfo.basePipelineIndex	= -1;	//used to create derivatives for pipelines created in the same call.

//	pipeCreateInfo.flags = VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT;

#ifdef VK_KHR_fragment_shading_rate
	if (vk.khr_fragment_shading_rate)
	{
		//three ways to specify rates... we need to set which one wins here. we only do pipeline rates.
		shadingrate.combinerOps[0] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR;//pipeline vs primitive
		shadingrate.combinerOps[1] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR;//previous vs attachment
		if (blendflags & SBITS_MISC_FULLRATE)
		{
			shadingrate.fragmentSize.width = 1;
			shadingrate.fragmentSize.height = 1;
		}
		else
		{	//actually this is more quater-rate. oh well.
			shadingrate.fragmentSize.width = 2;
			shadingrate.fragmentSize.height = 2;
		}

		shadingrate.pNext = pipeCreateInfo.pNext;
		pipeCreateInfo.pNext = &shadingrate;
	}
#endif

	{
		extern cvar_t r_spikes;
		double start = r_spikes.ival && !quiet ? Sys_DoubleTime() : 0;
		err = vkCreateGraphicsPipelines(vk.device, cache ? cache : vk.pipelinecache, 1, &pipeCreateInfo, vkallocationcb, result);
		if (start > 0)
			Con_Printf("Vulkan first-use pipeline: %.2f ms %s\n", (Sys_DoubleTime() - start) * 1000, p->name ? p->name : "<unnamed>");
		if (r_spikes.ival > 1 && !quiet)
			Con_Printf("Vulkan pipeline key: %x %x %x\n", shaderflags, blendflags, permu);
	}
	if (!err && !quiet)
	{
		if (ms.alphaToCoverageEnable)
			Con_DPrintf("Vulkan Source cutout coverage: %ux %s\n", (unsigned int)ms.rasterizationSamples, p->name);
		DebugSetName(VK_OBJECT_TYPE_PIPELINE, (uint64_t)*result, p->name);
	}
	return err;
}

// A speculative failure must not poison a later required draw with a cached NULL.
// Actual optional draws retain their negative cache and existing fallback.
//FTESurf Patch 2479: draw-time compiles, for r_spikes' "compiles" (it counted only OpenGL's)
static unsigned int vk_latecompiles;
unsigned int VKBE_LateCompiles(void)
{
	return vk_latecompiles;
}
static struct pipeline_s *BE_AddPipeline(program_t *p, unsigned int shaderflags, unsigned int blendflags, unsigned int permu,
	qboolean optional, qboolean warming)
{
	extern cvar_t r_spikes;
	struct pipeline_s *pipe, **tail;
	VkPipeline handle = VK_NULL_HANDLE;
	VkResult err = BE_CreatePipeline(p, shaderflags, blendflags, permu, &handle, false, VK_NULL_HANDLE, NULL);
	if (!warming)
		vk_latecompiles++;
	if (err)
	{
		//FTESurf Patch 2841: closed the game. Without its pipeline a surface is not drawn.
		if (err == VK_ERROR_DEVICE_LOST)
			VK_DeviceLost("vkCreateGraphicsPipelines", err);
		else if (!optional)
			Con_Printf(CON_ERROR "%s creating pipeline %s for material %s: not drawn\n", VK_VKErrorToString(err), p->name,
				warming ? "<map preparation>" : shaderstate.curshader->name);
		if (warming)
			return NULL;
		handle = VK_NULL_HANDLE;
	}
	pipe = Z_Malloc(sizeof(*pipe));
	pipe->flags = shaderflags;
	pipe->blendbits = blendflags;
	pipe->permu = permu;
	pipe->pipeline = handle;
	pipe->reportwarm = warming && r_spikes.ival > 1;
	for (tail = &p->pipelines; *tail; tail = &(*tail)->next)
		;
	*tail = pipe;
	return pipe;
}

static inline unsigned int BE_PipelineBlend(unsigned int bits)
{
	return bits & (SBITS_SRCBLEND_BITS | SBITS_DSTBLEND_BITS | SBITS_MASK_BITS | SBITS_ATEST_BITS |
		SBITS_MISC_DEPTHWRITE | SBITS_MISC_NODEPTHTEST | SBITS_DEPTHFUNC_BITS | SBITS_LINES | SBITS_MISC_FULLRATE);
}
static inline unsigned int BE_PipelineFlags(unsigned int flags, unsigned int flipcull)
{
	flags &= SHADER_CULL_FRONT | SHADER_CULL_BACK | SHADER_POLYGONOFFSET;
	if (flags & (SHADER_CULL_FRONT | SHADER_CULL_BACK))
		flags ^= flipcull;
	return flags;
}
// FTESurf Patch 2701: a `depthpush` material draws with the polygon offset's pipelines, so it warms them.
static inline unsigned int VKBE_WarmFlags(const shader_t *s, unsigned int flip)
{
	return BE_PipelineFlags(s->flags | (s->depthpush ? SHADER_POLYGONOFFSET : 0), flip);
}
// As GL's BE_PolyOffset: the material's polygonoffset and depthpush, and a static decal's two steps.
static qboolean VKBE_DepthBias(unsigned int shaderflags, float *bias)
{
	const shader_t *s = shaderstate.curshader;
	bias[0] = bias[1] = 0;
	if (shaderflags & SHADER_POLYGONOFFSET)
	{
		const qboolean own = s && (s->flags & SHADER_POLYGONOFFSET);
		bias[0] = own ? s->polyoffset.unit : -25;
		bias[1] = own ? s->polyoffset.factor : -0.05;
	}
	if (s && !shaderstate.shadowpass)
	{
		bias[0] += s->depthpush;
		if ((shaderstate.flags & BEF_DECALDEPTH) && !(s->flags & SHADER_POLYGONOFFSET))
			bias[0] -= 2;
	}
	return bias[0] || bias[1];
}
static inline struct pipeline_s *BE_FindPipeline(program_t *p, unsigned int flags, unsigned int bits, unsigned int permu)
{
	struct pipeline_s *pipe;
	for (pipe = p->pipelines; pipe; pipe = pipe->next)
		if (pipe->flags == flags && pipe->blendbits == bits && pipe->permu == permu)
			return pipe;
	return NULL;
}

//FTESurf Patch 2842: as GL's BE_SubmitMeshChainDraw, BEM_WIREFRAME and wireframe materials. All were one pixel.
static float VKBE_LineWidth(unsigned int blendflags, unsigned int permu)
{
	extern cvar_t gl_line_width, gl_2dline_width;
	extern void R_DB_Poly(batch_t *batch);
	float w = 1;
	if (blendflags & SBITS_LINES)
	{
		if (shaderstate.curbatch && (shaderstate.curbatch->buildmeshes == R_DB_Poly || shaderstate.curbatch->buildmeshes == Surf_BlendKeepMesh))	//the second: Patch 2856's
			w = gl_line_width.value;
		else if (shaderstate.curbatch == &shaderstate.dummybatch)
			w = gl_2dline_width.value;
	}
	else if (permu & PERMUTATION_BEM_WIREFRAME)
		w = R_WireframeWidth();
	return bound(1, w, vk.limits.lineWidthRange[1]);
}

static struct pipeline_s *VKBE_WarmTake(program_t *p, unsigned int flags, unsigned int bits, unsigned int perm);
static qboolean VKBE_LateCan(void);
static qboolean VKBE_LateWanted(unsigned int bits);
static struct pipeline_s *VKBE_LateFind(program_t *p, unsigned int flags, unsigned int bits, unsigned int perm, qboolean *leaveout);
// What a draw's pipeline is found by, from its material's flags and the view being drawn.
static void VKBE_PipelineKey(unsigned int *flags, unsigned int *bits, unsigned int *perm, float *bias)
{
	unsigned int shaderflags = *flags, blendflags = BE_PipelineBlend(*bits), permu = *perm;
	if (VKBE_DepthBias(shaderflags, bias))
		shaderflags |= SHADER_POLYGONOFFSET;
	else
		shaderflags &= ~SHADER_POLYGONOFFSET;
	// FTESurf Patch 2572: match GL's per-draw override. Use the ordinary no-cull
	// key even in a mirrored view; don't modify a shared material or its warm keys.
	if (shaderstate.flags & BEF_FORCETWOSIDED)
		shaderflags &= ~(SHADER_CULL_FRONT | SHADER_CULL_BACK);
	// FTESurf Patch 2838: an RF_XFLIP model is drawn mirrored (VKBE_EntityMatrices), so its other faces are the front ones
	shaderflags = BE_PipelineFlags(shaderflags, (shaderstate.curentity && (shaderstate.curentity->flags & RF_XFLIP)) ?
		r_refdef.flipcull ^ SHADER_CULL_FLIP : r_refdef.flipcull);
	permu |= shaderstate.modepermutation;
	if (!shaderstate.shadowpass && shaderstate.curshader && shaderstate.curshader->wireframe && vk.fillmodenonsolid)
		permu |= PERMUTATION_MATERIAL_LINES;	// GL draws shadow-map casters filled, as here
	if (shaderstate.shadowpass)
	{
		permu &= ~(PERMUTATION_BEM_MULTISAMPLE | PERMUTATION_BEM_FP16 | PERMUTATION_BEM_RGB10 | PERMUTATION_BEM_VR | PERMUTATION_BEM_RGBA8 | PERMUTATION_BEM_R32F);
		permu |= PERMUTATION_BEM_DEPTHONLY;
	}
	else if (shaderstate.mode == BEM_DEPTHONLY)
		blendflags |= SBITS_MASK_BITS;	// depth prepass in a colour-bearing render pass
	else if ((r2d_coverage && (shaderstate.forcebeflags & BEF_FORCENODEPTH)) || vk.rendertarg->coverage)
	{	// FTESurf Patch 871: 2D (VKBE_Set2D) writes a coverage target's alpha whatever the pass masks
		// (Patch 2657: and, as on GL, everything drawn into r_latewarp's HUD layer)
		blendflags &= ~SBITS_MASK_ALPHA;
		permu |= PERMUTATION_BEM_COVERAGE;
	}
	*flags = shaderflags;
	*bits = blendflags;
	*perm = permu;
}

static qboolean VKBE_WarmPending(program_t *p, unsigned int flags, unsigned int bits, unsigned int perm);
extern cvar_t vk_late_pipelines;
/*FTESurf Patch 2845: whether a model's or decal's (or, in a water view or a script's camera, a wall's) sun variant can be drawn now (or is built on the spot, vk_late_pipelines 0). While
  a helper builds it the model draws with its plain program: without the live sun, where it used to be missing.*/
static qboolean VKBE_SunPipelineReady(program_t *p, unsigned int shaderflags, unsigned int blendflags, unsigned int permu)
{
	const struct pipeline_s *pipe;
	qboolean building = false;
	float bias[2];
	VKBE_PipelineKey(&shaderflags, &blendflags, &permu, bias);
	pipe = BE_FindPipeline(p, shaderflags, blendflags, permu);
	if (pipe)
		return pipe->pipeline != VK_NULL_HANDLE;	// one that could not be made: the plain program for good
	if (vk_late_pipelines.ival > 0 && !Media_Capturing() && VKBE_WarmPending(p, shaderflags, blendflags, permu))
		return false;	// also in the map's first moments, before VKBE_LateWanted
	// FTESurf Patch 2999: a wall in a script's camera too (Battle's replay inset). It is not left out, its plain program draws it.
	// FTESurf Patch 3015: so with all that ask here, decals on walls as well.
	if (VKBE_LateCan())
		VKBE_LateFind(p, shaderflags, blendflags, permu, &building);
	return !building;
}

//FTESurf Patch 2951: what every draw asks of its program's name, read once per program.
#define DRAWNAME_READ 1u
#define DRAWNAME_FRAMES 2u	//vmt/twotexture#..#FRAMES, not resolved at parse time
#define DRAWNAME_SCREEN 4u	//#SCREEN water
#define DRAWNAME_ARRAY 8u	//vmt/twotextureframes
#define DRAWNAME_ANIMATED 16u
#define DRAWNAME_REFRACT 32u
#define DRAWNAME_REFRACTANIM 64u
#define DRAWNAME_RIGID 128u
#define DRAWNAME_SUNWORLD 256u
#define DRAWNAME_SUNMODEL 512u
#define DRAWNAME_ADDITIVE 1024u
#define DRAWNAME_MASK 2048u	//has holes (FTESurf Patch 3022)
static qboolean VKBE_SourceSunProgramIs(const char *name, const char *base);
static unsigned int VKBE_ReadDrawFacts(program_t *p)
{
	const char *name = p->name;
	unsigned int f = DRAWNAME_READ;
	if (!name)
		return f;
	if (!strncmp(name, "vmt/twotexture#", 15) && Q_strcasestr(name, "#FRAMES")) f |= DRAWNAME_FRAMES;
	if ((!strncmp(name, "vmt/water#", 10) || !strncmp(name, "vmt/wateranim#", 14)) && Q_strcasestr(name, "#SCREEN")) f |= DRAWNAME_SCREEN;
	if (!strncmp(name, "vmt/twotextureframes", 20) && (!name[20] || name[20] == '#')) f |= DRAWNAME_ARRAY;
	if (VKBE_IsAnimatedProgram(name)) f |= DRAWNAME_ANIMATED;
	if (VKBE_IsRefractProgram(name)) f |= DRAWNAME_REFRACT;
	if (!strncmp(name, "vmt/refractanim", 15)) f |= DRAWNAME_REFRACTANIM;
	if (VKBE_IsRigidProgram(name)) f |= DRAWNAME_RIGID;
	if (VKBE_SourceSunProgramIs(name, "defaultwall") || VKBE_SourceSunProgramIs(name, "vmt/lightmapped") ||
		VKBE_SourceSunProgramIs(name, "vmt/transition")) f |= DRAWNAME_SUNWORLD;
	if (VKBE_SourceSunProgramIs(name, "vmt/vertexlit")) f |= DRAWNAME_SUNMODEL;
	if (strstr(name, "#ADDITIVE")) f |= DRAWNAME_ADDITIVE;
	if (strstr(name, "#MASK")) f |= DRAWNAME_MASK;
	return p->drawfacts = f;
}
static inline qboolean VKBE_DrawFact(const program_t *p, unsigned int fact)
{
	return ((p->drawfacts ? p->drawfacts : VKBE_ReadDrawFacts((program_t *)p)) & fact) != 0;
}

/*FTESurf Patch 2951: the buffers the command buffer already has. They outlive a render pass, not a command buffer:
  forgotten wherever the active pipeline is. An index list's place in its buffer goes into the draw's first index, so
  the lists packed one after another in the streaming space share one bind.*/
cvar_t vk_draw_reuse = CVARFD("vk_draw_reuse", "1", CVAR_NOTFROMSERVER,
	"Vulkan only: don't tell the graphics card again what is already set. 0 sets every buffer again for each draw.");
static struct
{
	qboolean vertexknown, bonesknown, indexknown;
	VkBuffer vertex[VK_BUFF_MAX], bones[2], index;
	VkDeviceSize vertexoffset[VK_BUFF_MAX], bonesoffset[2], indexoffset;
	unsigned int first;	// of the bound list
} vk_bound;
static void VKBE_ForgetBound(void)
{
	shaderstate.rc.activepipeline = VK_NULL_HANDLE;
	vk_bound.vertexknown = vk_bound.bonesknown = vk_bound.indexknown = false;
}
static void VKBE_BindVertex(const VkBuffer *buffers, const VkDeviceSize *offsets)
{
	if (vk_draw_reuse.ival && vk_bound.vertexknown && !memcmp(vk_bound.vertex, buffers, sizeof(vk_bound.vertex)) &&
		!memcmp(vk_bound.vertexoffset, offsets, sizeof(vk_bound.vertexoffset)))
		return;
	memcpy(vk_bound.vertex, buffers, sizeof(vk_bound.vertex));
	memcpy(vk_bound.vertexoffset, offsets, sizeof(vk_bound.vertexoffset));
	vk_bound.vertexknown = true;
	vkCmdBindVertexBuffers(vk.rendertarg->cbuf, 0, VK_BUFF_MAX, buffers, offsets);
}
static void VKBE_BindIndex(VkBuffer buffer, VkDeviceSize offset)
{
	vk_bound.first = 0;
	if (vk_draw_reuse.ival)
	{
		if (!(offset % sizeof(index_t)) && offset / sizeof(index_t) < 0x40000000u)
		{
			vk_bound.first = offset / sizeof(index_t);
			offset = 0;
		}
		if (vk_bound.indexknown && vk_bound.index == buffer && vk_bound.indexoffset == offset)
			return;
	}
	vk_bound.index = buffer;
	vk_bound.indexoffset = offset;
	vk_bound.indexknown = true;
	vkCmdBindIndexBuffer(vk.rendertarg->cbuf, buffer, offset, VK_INDEX_TYPE);
}
static void VKBE_DrawBound(unsigned int count, unsigned int first)
{
	vkCmdDrawIndexed(vk.rendertarg->cbuf, count, 1, vk_bound.first + first, 0, 0);
}

static void BE_BindPipeline(program_t *p, unsigned int shaderflags, unsigned int blendflags, unsigned int permu, qboolean optional)
{
	struct pipeline_s *pipe;
	float bias[2];
	VKBE_PipelineKey(&shaderflags, &blendflags, &permu, bias);

	pipe = BE_FindPipeline(p, shaderflags, blendflags, permu);
	if (!pipe && (permu & PERMUTATION_FOG) && VKBE_LateCan())
	{	//FTESurf Patch 3021: fog came up: the same shader without it draws until the one with it is built beside the game
		struct pipeline_s *clear = BE_FindPipeline(p, shaderflags, blendflags, permu & ~PERMUTATION_FOG);
		if (clear && clear->pipeline)
		{
			qboolean building = false;
			pipe = VKBE_LateFind(p, shaderflags, blendflags, permu, &building);
			if (building)
				pipe = clear;
		}
	}
	if (!pipe && VKBE_LateWanted(blendflags))
	{	//FTESurf Patch 2815: built beside the game; until then this draw is left out
		qboolean leaveout = false;
		pipe = VKBE_LateFind(p, shaderflags, blendflags, permu, &leaveout);
		if (leaveout)
		{
			shaderstate.rc.activepipeline = VK_NULL_HANDLE;	// the next draw binds its own again
			return;
		}
	}
	if (!pipe)
		pipe = VKBE_WarmTake(p, shaderflags, blendflags, permu);	//FTESurf Patch 2479
	if (!pipe)
		pipe = BE_AddPipeline(p, shaderflags, blendflags, permu, optional, false);
	if (pipe->pipeline != shaderstate.rc.activepipeline)
	{
		if (pipe->reportwarm)
		{
			extern cvar_t r_spikes;
			pipe->reportwarm = false;
			if (r_spikes.ival > 1)
				Con_Printf("Vulkan world warm hit: %x %x %x %s\n", shaderflags, blendflags, permu, p->name);
		}
		shaderstate.rc.activepipeline = pipe->pipeline;
		if (shaderstate.rc.activepipeline)
			vkCmdBindPipeline(vk.rendertarg->cbuf, VK_PIPELINE_BIND_POINT_GRAPHICS, shaderstate.rc.activepipeline);
		shaderstate.rc.depthbias[0] = shaderstate.rc.depthbias[1] = 0;	// a pipeline without the dynamic state undefines it
		shaderstate.rc.linewidth = 0;
	}
	if (vk.widelines && shaderstate.rc.activepipeline && ((blendflags & SBITS_LINES) ||
		((permu & (PERMUTATION_BEM_WIREFRAME | PERMUTATION_MATERIAL_LINES)) && vk.fillmodenonsolid)))
	{	//FTESurf Patch 2842
		const float w = VKBE_LineWidth(blendflags, permu);
		if (shaderstate.rc.linewidth != w)
			vkCmdSetLineWidth(vk.rendertarg->cbuf, shaderstate.rc.linewidth = w);
	}
	if ((shaderflags & SHADER_POLYGONOFFSET) && shaderstate.rc.activepipeline &&
		(shaderstate.rc.depthbias[0] != bias[0] || shaderstate.rc.depthbias[1] != bias[1]))
	{
		shaderstate.rc.depthbias[0] = bias[0];
		shaderstate.rc.depthbias[1] = bias[1];
		vkCmdSetDepthBias(vk.rendertarg->cbuf, bias[0], 0, bias[1]);
	}
}

static void BE_SetupTextureDescriptor(texid_t tex, texid_t fallbacktex, VkDescriptorSet set, VkWriteDescriptorSet *firstdesc, VkWriteDescriptorSet *desc, VkDescriptorImageInfo *img)
{
	if (!tex || !tex->vkimage)
		tex = fallbacktex;

	desc->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	desc->pNext = NULL;
	desc->dstSet = set;
	desc->dstBinding = desc-firstdesc;
	desc->dstArrayElement = 0;
	desc->descriptorCount = 1;
	desc->descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	img->imageLayout = tex->vkimage->layout;
	img->imageView = tex->vkimage->view;
	img->sampler = tex->vkimage->sampler;
	desc->pImageInfo = img;
	desc->pBufferInfo = NULL;
	desc->pTexelBufferView = NULL;
}
static void BE_SetupUBODescriptor(VkDescriptorSet set, VkWriteDescriptorSet *firstdesc, VkWriteDescriptorSet *desc, VkDescriptorBufferInfo *info)
{
	desc->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	desc->pNext = NULL;
	desc->dstSet = set;
	desc->dstBinding = desc-firstdesc;
	desc->dstArrayElement = 0;
	desc->descriptorCount = 1;
	desc->descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	desc->pImageInfo = NULL;
	desc->pBufferInfo = info;
	desc->pTexelBufferView = NULL;
}
#ifdef VK_KHR_acceleration_structure
static void BE_SetupAccelerationDescriptor(VkDescriptorSet set, VkWriteDescriptorSet *firstdesc, VkWriteDescriptorSet *desc, VkWriteDescriptorSetAccelerationStructureKHR *descas)
{
	desc->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	descas->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
	desc->pNext = descas;
	descas->pNext = NULL;
	desc->dstSet = set;
	desc->dstBinding = desc-firstdesc;
	desc->dstArrayElement = 0;
	desc->descriptorCount = descas->accelerationStructureCount = 1;
	desc->descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
	desc->pImageInfo = NULL;
	desc->pBufferInfo = NULL;
	desc->pTexelBufferView = NULL;
	descas->pAccelerationStructures = &shaderstate.tlas;
}
#endif

#define VK_DRAW_DESCRIPTORS (MAX_TMUS + 5)
static struct
{
	VkCommandBuffer cmd;
	VkPipelineLayout layout;
	unsigned int count;
	VkDescriptorBufferInfo uniform[2];
	VkDescriptorImageInfo images[MAX_TMUS];
} vk_pushstate;
static uint64_t vk_pushdraws, vk_pushcalls, vk_pushbindings, vk_pushpossible;

void VKBE_ResetPushState(void)
{
	vk_pushstate.cmd = VK_NULL_HANDLE;
}

void VKBE_PushStats_f(void)
{
	Con_Printf("vk_partial_push: %llu calls/%llu draws, %llu/%llu descriptor writes\n",
		(unsigned long long)vk_pushcalls, (unsigned long long)vk_pushdraws,
		(unsigned long long)vk_pushbindings, (unsigned long long)vk_pushpossible);
	vk_pushdraws = vk_pushcalls = vk_pushbindings = vk_pushpossible = 0;
}

static void BE_PushDescriptors(program_t *p, unsigned int n, VkWriteDescriptorSet *writes)
{
	VkCommandBuffer cmd = vk.rendertarg->cbuf;
	unsigned int i, out = 0;
	qboolean changesonly;
	if (!vk_partial_push.ival)
	{
		VKBE_ResetPushState();
		vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, 0, n, writes);
		return;
	}
	++vk_pushdraws;
	vk_pushpossible += n;
	// The diff cache knows only the ordinary uniform and image bindings.
	if (vk_partial_push.ival > 0 && !p->rayquery && !VKBE_DrawFact(p, DRAWNAME_RIGID))
	{
		changesonly = vk_pushstate.cmd == cmd && vk_pushstate.layout == p->layout && vk_pushstate.count == n;
		for (i = 0; i < n; ++i)
		{
			qboolean same;
			if (i < 2)
			{
				const VkDescriptorBufferInfo *value = writes[i].pBufferInfo;
				VkDescriptorBufferInfo *old = &vk_pushstate.uniform[i];
				same = old->buffer == value->buffer && old->offset == value->offset && old->range == value->range;
				*old = *value;
			}
			else if (writes[i].descriptorType != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || i-2 >= MAX_TMUS)
				same = false;	// P2487's bone block: a fresh upload every posed draw
			else
			{
				const VkDescriptorImageInfo *value = writes[i].pImageInfo;
				VkDescriptorImageInfo *old = &vk_pushstate.images[i-2];
				same = old->imageView == value->imageView && old->sampler == value->sampler && old->imageLayout == value->imageLayout;
				*old = *value;
			}
			if (!changesonly || !same)
			{
				if (out != i)
					writes[out] = writes[i]; // dstBinding still addresses the original slot.
				++out;
			}
		}
		vk_pushstate.cmd = cmd;
		vk_pushstate.layout = p->layout;
		vk_pushstate.count = n;
	}
	else
	{
		out = n;
		VKBE_ResetPushState();
	}
	if (out)
	{
		++vk_pushcalls;
		vk_pushbindings += out;
		vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, 0, out, writes);
	}
}

static qboolean VKBE_SourceSunProgramIs(const char *name, const char *base)
{
	size_t len = strlen(base);
	return !Q_strncasecmp(name, base, len) && (name[len] == 0 || name[len] == '#');
}

#ifdef RTLIGHTS
/*FTESurf Patch 2940: what a program's name says to the live sun's shadows, read once and kept with it: each prop and tree card
  had it read again for every cell of every frame.*/
#define SUNNAME_READ 1u
#define SUNNAME_LIGHTMAPPED 2u
#define SUNNAME_TRANSITION 4u
#define SUNNAME_VERTEXLIT 8u
#define SUNNAME_UNLIT 16u
#define SUNNAME_DEPTHONLY 32u
#define SUNNAME_CUT 64u	//#MASK.. or #ALPHA..
#define SUNNAME_CUTANYCASE 128u
#define SUNNAME_MOVES 256u	//more than one sample at the base coordinates
#define SUNNAME_MASK 512u	//sunmask holds its value
#define SUNNAME_MASKLT 1024u
#define SUNNAME_ALPHASHADOW 2048u
extern cvar_t vk_source_sun_reuse;
static float VK_ShaderReadArgument(const char *arglist, const char *arg, char type, qbyte size, void *out);
static unsigned int VKBE_SunNameFacts(const program_t *program)
{
	program_t *p = (program_t *)program;
	const char *name = p->name;
	unsigned int f = SUNNAME_READ;
	int n;
	if (p->sunfacts && (vk_source_sun_reuse.ival & 4))
		return p->sunfacts;
	if (!name)
		return 0;
	if (VKBE_SourceSunProgramIs(name, "vmt/lightmapped")) f |= SUNNAME_LIGHTMAPPED;
	if (VKBE_SourceSunProgramIs(name, "vmt/transition")) f |= SUNNAME_TRANSITION;
	if (VKBE_SourceSunProgramIs(name, "vmt/vertexlit")) f |= SUNNAME_VERTEXLIT;
	if (VKBE_SourceSunProgramIs(name, "vmt/unlit")) f |= SUNNAME_UNLIT;
	if (VKBE_SourceSunProgramIs(name, "depthonly")) f |= SUNNAME_DEPTHONLY;
	if (strstr(name, "#MASK") || strstr(name, "#ALPHA")) f |= SUNNAME_CUT;
	if (Q_strcasestr(name, "#mask") || Q_strcasestr(name, "#alpha")) f |= SUNNAME_CUTANYCASE;
	if (Q_strcasestr(name, "#SCROLL") || Q_strcasestr(name, "#SEAMLESS") || Q_strcasestr(name, "#MIPFADE")) f |= SUNNAME_MOVES;
	// The blob loader uses this same argument parser for the specialization constants.
	if (VK_ShaderReadArgument(name, "mask", 'F', 1, &p->sunmask)) f |= SUNNAME_MASK;
	if (n = 0, VK_ShaderReadArgument(name, "masklt", 'B', 1, &n), n) f |= SUNNAME_MASKLT;
	if (n = 0, VK_ShaderReadArgument(name, "alphashadow", 'B', 1, &n), n) f |= SUNNAME_ALPHASHADOW;
	return p->sunfacts = f;
}
#endif

//FTESurf Patch 3025: r_halfrate reads a texture's next smaller copy, which is why it goes soft. A texture without smaller
//copies (the rocks of surf_boreas_css) went blocky instead, so what wears one stays at the full rate.
static inline void VKBE_FullRateUnmipped(shaderpass_t *pass, const texnums_t *tex)
{
	if (!(pass->shaderbits & SBITS_MISC_FULLRATE) && tex && TEXLOADED(tex->base) && tex->base->vkimage && tex->base->vkimage->mipcount == 1)
		pass->shaderbits |= SBITS_MISC_FULLRATE;
}

// Unlike GL, the Vulkan draw key includes the environment sentinel when loaded.
static inline unsigned int VKBE_TexturePermutations(const texnums_t *tn)
{
	unsigned int perm = 0;
	if (TEXLOADED(tn->bump))
		perm |= PERMUTATION_BUMPMAP;
	if (TEXLOADED(tn->fullbright))
		perm |= PERMUTATION_FULLBRIGHT;
	if (TEXLOADED(tn->upperoverlay) || TEXLOADED(tn->loweroverlay))
		perm |= PERMUTATION_UPPERLOWER;
	//FTESurf Patch 2851: r_envcubemap 0, as gl_backend.c: only what reflects through the $envcubemap sentinel alone
	if (r_reflectcube.ival && (TEXLOADED(tn->reflectcube) || TEXLOADED(tn->reflectmask)) &&
		(r_envcubemap.ival || !r_envcubemap_tex || tn->reflectcube != r_envcubemap_tex || TEXLOADED(tn->reflectmask)))
		perm |= PERMUTATION_REFLECTCUBEMASK;
	return perm;
}

cvar_t vk_source_world_warm = CVARFD("vk_source_world_warm", "1", CVAR_ARCHIVE | CVAR_NOTFROMSERVER,
	"Prepare Source pipelines during loading. 0 off; 1 world, water, sun and loaded prop materials, including fog if the map starts fogged; 2 fog even when it starts clear. Uses r_glsl_warm and the r_mapready_predict time budget.");

// Canals on a 16-thread CPU, cold: 4 threads built 241 of 264 queued pipelines in the 4 s budget, 8 built all 264.
cvar_t vk_source_world_warm_threads = CVARFD("vk_source_world_warm_threads", "8", CVAR_ARCHIVE | CVAR_NOTFROMSERVER,
	"Threads compiling the world warm-up's pipelines, the main thread included (1 to 8). 1 compiles them one at a time.");

// The world warm-up's queue: keys in priority order, compiled by workers, linked
// into the programs' lists by the main thread.
// FTESurf Patch 2479: a cold first visit can queue more than the loading budget builds
// (surf_tendies, 8 threads: 446 queued, 254 built in 4 s), and the rest compiled at first
// sight in the run, 30-210 ms each. With vk_source_world_warm_late the helpers carry on
// after the loading card at low priority; a draw that needs a queued key links it, waits
// for the helper already on it, or takes it and compiles it as before.
// bhop_canals queued the old cap of 768 and still compiled 106 keys in its run; what the budget leaves now
// compiles after the loading card, so the cap only bounds memory and that later work.
#define VK_WARM_JOBS 2048
#define VK_WARM_HASH 4096	// power of two above VK_WARM_JOBS: the queue's duplicate check
#define VK_WARM_CVARS 16	// cvar specialisations resolved on the main thread (stock programs use 0-6)
enum {VKWARM_PENDING, VKWARM_RUNNING, VKWARM_BUILT, VKWARM_DONE};	// DONE: linked, failed, or taken by a draw
struct vk_warmjob
{
	program_t *p;
	unsigned int flags, bits, perm;
	VkPipeline handle;
	VkResult err;
	int state;				// VKWARM_*; under vkwarm.lock while helpers run
	qboolean late;			// started after the loading card
	float ms;
	cvar_t *cv[VK_WARM_CVARS];	// BE_CreatePipeline's Cvar_FindVar results, in its order
};
#ifdef MULTITHREAD
#define VK_WARM_HELPERS 7
#endif
static struct
{
	struct vk_warmjob *job;
	unsigned int count;
	unsigned int next;			// the next job a worker looks at (under lock)
	volatile qboolean stop;
	volatile qboolean loading;	// the main thread is behind the loading card
	qboolean carryon;			// helpers may keep going after the deadline
	qboolean background;		// they are: the queue outlives VKBE_SourceWorldMapActive
	double deadline;
#ifdef MULTITHREAD
	void *lock;
	void *threads[VK_WARM_HELPERS];
	int nthreads;
	int alive;					// helpers still in VKBE_WarmWorker (under lock)
	VkPipelineCache caches[VK_WARM_HELPERS];	// merged behind a loading card, or at shutdown
	int ncaches;
#endif
	double bgstart;
	unsigned int failed, bgwaits, bgtaken;
	double bgwaitms;
} vkwarm;

// Job index + 1. Emptied for each queue: an earlier map's entry is stale only until the count has grown past its
// index, so after 18 maps or so none of the slots was free and the search below never ended (P2782).
static unsigned short vkwarm_hash[VK_WARM_HASH];
static unsigned int VKBE_WarmHash(const program_t *p, unsigned int flags, unsigned int bits, unsigned int perm)
{
	uintptr_t h = (uintptr_t)p;
	unsigned int k = (unsigned int)(h ^ (h >> 32)) * 2654435761u;
	k ^= flags * 40503u + bits * 2246822519u + perm * 3266489917u;
	k ^= k >> 15;
	return k & (VK_WARM_HASH - 1);
}

//FTESurf Patch 2945: what is left when the map starts is built beside it, so the loading card need not wait for all of it: bhop_canals' first
//visit has 1227 to build, 10 s on 8 threads of an i9-9900K. Old settings files hold the wait of the days before that (r_mapready_predict).
cvar_t vk_source_world_warm_wait = CVARFD("vk_source_world_warm_wait", "0.5", CVAR_ARCHIVE | CVAR_NOTFROMSERVER,
	"Vulkan: how many seconds (0 to 10) a map's first load waits for shaders. The rest are built while you play: longer loads show everything from the first moment.");
cvar_t vk_source_world_warm_latethreads = CVARFD("vk_source_world_warm_latethreads", "3", CVAR_ARCHIVE | CVAR_NOTFROMSERVER,
	"Vulkan: how many threads (1 to 7) build the shaders that are left while you play.");
cvar_t vk_source_world_warm_late = CVARFD("vk_source_world_warm_late", "1", CVAR_ARCHIVE | CVAR_NOTFROMSERVER,
	"Vulkan: pipelines the map's loading budget did not reach keep compiling on low-priority threads while you play, so the first sight of them does not stall a frame. 0 stops at the budget.");

static void VKBE_WarmLock(void)
{
#ifdef MULTITHREAD
	if (vkwarm.lock)
		Sys_LockMutex(vkwarm.lock);
#endif
}
static void VKBE_WarmUnlock(void)
{
#ifdef MULTITHREAD
	if (vkwarm.lock)
		Sys_UnlockMutex(vkwarm.lock);
#endif
}

// Helpers working after the loading card give way to the game's own threads.
#ifdef MULTITHREAD
#if defined(__linux__)
#include <errno.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
static void VKBE_WarmLowerPriority(void)
{
#if defined(_WIN32)
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#elif defined(__linux__)
	// Linux nice values belong to each thread.
	id_t tid = (id_t)syscall(SYS_gettid);
	int nice;
	errno = 0;
	nice = getpriority(PRIO_PROCESS, tid);
	if (nice != -1 || !errno)
		setpriority(PRIO_PROCESS, tid, min(nice + 10, 19));
#endif
}
#endif

// The cvars a program's specialisation constants read, resolved here on the main thread:
// a helper running beside the game must not walk the cvar hash while QC or the console adds to it.
static qboolean VKBE_WarmResolveCvars(const program_t *p, cvar_t **out)
{
	const unsigned char *cvardata;
	unsigned int k = 0;
	for (cvardata = p->cvardata; cvardata && cvardata < p->cvardata + p->cvardatasize; )
	{
		unsigned char type = cvardata[2], size = cvardata[3]-'0';
		const char *name = (const char *)cvardata + 4;
		cvardata += 4 + strlen(name) + 1;
		if (!(type >= 'A' && type <= 'Z'))
		{
			if (k >= VK_WARM_CVARS)
				return false;
			out[k++] = Shader_FindCvar(name);
		}
		cvardata += 4*size;
	}
	return true;
}

#ifdef RTLIGHTS
static qboolean VKBE_SourceSunOpaque(const batch_t *batch, const shader_t *shader, const program_t *program, unsigned int bits);
static qboolean VKBE_SourceSunReceiver(const batch_t *batch, const shader_t *shader, const program_t *program, unsigned int bits);
static program_t *VKBE_SourceSunVariant(program_t *p);
static qboolean VKBE_WarmExpectsSun(void);
static int VKBE_WarmSunPair(program_t *p, unsigned int flags, unsigned int bits, unsigned int perm, unsigned int target, qboolean spare);
#endif
/*FTESurf Patch 2487: the materials skeletal models draw posed (GPU bones: VKBE_SkinOnGPU), found once a map from the
  loaded models' skins. While the warm-up visits one of them, each key it queues is queued again with SKELETAL: canals'
  doors, fences and ragdolls first compiled those in the run, about 42 ms each.*/
static const shader_t **vkwarm_posedset;
static unsigned int vkwarm_posedcount, vkwarm_posedmax;
static qboolean vkwarm_posed;
static void VKBE_WarmPosedModel(const model_t *m)
{
#ifdef SKELETALMODELS
	const galiasinfo_t *inf;
	int k, f;
	unsigned int i;
	if (!m || m->loadstate != MLS_LOADED || m->type != mod_alias)
		return;
	for (inf = Mod_Extradata((model_t *)m); inf; inf = inf->nextsurf)
	{	// as Alias_GAliasBuildMesh's usebones
		if (!inf->numbones || !inf->ofs_skel_weight || !inf->ofs_skel_idx || inf->nummorphs ||
			(!inf->mappedbones && inf->numbones > (int)sh_config.max_gpu_bones))
			continue;
		for (k = 0; k < inf->numskins; ++k)
			for (f = 0; f < inf->ofsskins[k].numframes; ++f)
			{
				const shader_t *sh = inf->ofsskins[k].frame[f].shader;
				if (!sh)
					continue;
				sh = sh->remapto ? sh->remapto : sh;
				for (i = 0; i < vkwarm_posedcount && vkwarm_posedset[i] != sh; ++i)
					;
				if (i < vkwarm_posedcount)
					continue;
				if (vkwarm_posedcount == vkwarm_posedmax)
				{
					vkwarm_posedmax = vkwarm_posedmax ? vkwarm_posedmax * 2 : 64;
					vkwarm_posedset = BZ_Realloc((void *)vkwarm_posedset, sizeof(*vkwarm_posedset) * vkwarm_posedmax);
				}
				vkwarm_posedset[vkwarm_posedcount++] = sh;
			}
	}
#endif
}
static void VKBE_WarmFindPosed(void)
{
	extern cvar_t vk_gpu_skinning;
	int i;
	vkwarm_posedcount = 0;
	vkwarm_posed = false;
	if (!vk_gpu_skinning.ival)
		return;
	for (i = 1; i < MAX_PRECACHE_MODELS; ++i)
		VKBE_WarmPosedModel(cl.model_precache[i]);
	for (i = 1; i < MAX_CSMODELS; ++i)
		VKBE_WarmPosedModel(cl.model_csqcprecache[i]);
}
static qboolean VKBE_WarmIsPosed(const shader_t *s)
{
	unsigned int i;
	for (i = 0; i < vkwarm_posedcount; ++i)
		if (vkwarm_posedset[i] == s)
			return true;
	return false;
}

// Whether the queue the loading card left behind still has this key to build. Those helpers get to it: vk_late_pipelines.h's
// few are for what has nothing to stand in for it.
static qboolean VKBE_WarmPending(program_t *p, unsigned int flags, unsigned int bits, unsigned int perm)
{
	unsigned int slot, idx;
	int state;
	if (!vkwarm.background || !vkwarm.job)
		return false;
	for (slot = VKBE_WarmHash(p, flags, bits, perm); ; slot = (slot + 1) & (VK_WARM_HASH - 1))
	{
		const struct vk_warmjob *j;
		idx = vkwarm_hash[slot];
		if (!idx || idx > vkwarm.count)
			return false;
		j = &vkwarm.job[idx - 1];
		if (j->p != p || j->flags != flags || j->bits != bits || j->perm != perm)
			continue;
		VKBE_WarmLock();
		state = j->state;
		VKBE_WarmUnlock();
		return state == VKWARM_PENDING || state == VKWARM_RUNNING;
	}
}

static int VKBE_WarmSourcePipeline(program_t *p, unsigned int flags, unsigned int bits, unsigned int perm, unsigned int target, qboolean forcedfade)
{
	extern cvar_t r_alphacoverage, r_linearblend;
	if (!p || !p->stockvkprogram || !p->vert || !p->frag)
		return 0;
#ifdef SKELETALMODELS
	if (vkwarm_posed && (p->supportedpermutations & PERMUTATION_SKELETAL) && !(perm & PERMUTATION_SKELETAL))
	{	// P2487: the material's posed draws too (VKBE_WarmIsPosed)
		int plain, posed;
		vkwarm_posed = false;
		plain = VKBE_WarmSourcePipeline(p, flags, bits, perm, target, forcedfade);
		posed = VKBE_WarmSourcePipeline(p, flags, bits, perm | PERMUTATION_SKELETAL, target, forcedfade);
		vkwarm_posed = true;
		return (plain < 0 || posed < 0) ? -1 : plain + posed;
	}
#endif
	perm = (perm & p->supportedpermutations) | target;
	if (bits & SBITS_BLEND_BITS)
	{
		// Like BE_TrySetupMeshProgram, test the *authored* blend. A forced
		// distance fade uses identical blend factors but not linear blending.
		if (!forcedfade && p->sourcelinearblend && r_linearblend.ival &&
			(bits & SBITS_BLEND_BITS) == (SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA))
			perm |= PERMUTATION_SOURCE_LINEAR_BLEND;
	}
	else if (p->sourcecutoutcoverage && r_alphacoverage.ival && (target & PERMUTATION_BEM_MULTISAMPLE))
		perm |= PERMUTATION_SOURCE_CUTOUT_COVERAGE;
	if (BE_FindPipeline(p, flags, bits, perm))
		return 0;
	if (vkwarm.job)
	{
		struct vk_warmjob *j;
		unsigned int slot, idx;
		for (slot = VKBE_WarmHash(p, flags, bits, perm); ; slot = (slot + 1) & (VK_WARM_HASH - 1))
		{
			idx = vkwarm_hash[slot];
			if (!idx || idx > vkwarm.count)
				break;
			j = &vkwarm.job[idx - 1];
			if (j->p == p && j->flags == flags && j->bits == bits && j->perm == perm)
				return 0;
		}
		if (vkwarm.count >= VK_WARM_JOBS)
			return 0;
		j = &vkwarm.job[vkwarm.count];
		memset(j, 0, sizeof(*j));
		if (!VKBE_WarmResolveCvars(p, j->cv))
			return 0;	// left to its first draw
		j->p = p;
		j->flags = flags;
		j->bits = bits;
		j->perm = perm;
		j->state = VKWARM_PENDING;
		vkwarm_hash[slot] = ++vkwarm.count;
		return 1;
	}
	return BE_AddPipeline(p, flags, bits, perm, true, true) ? 1 : -1;
}

// Workers take jobs in queue order. The main thread starts none past the deadline;
// helpers do only when they carry on after the loading card.
// ctx: the helper's own pipeline cache, or NULL for the shared one (the main thread).
static int VKBE_WarmWorker(void *ctx)
{
	VkPipelineCache cache = ctx ? *(VkPipelineCache *)ctx : VK_NULL_HANDLE;
#ifdef MULTITHREAD
	qboolean lowered = false;
#endif
	while (!vkwarm.stop)
	{
		struct vk_warmjob *j = NULL;
		double t;
		qboolean loading = vkwarm.loading, left;
		// Two clock reads a job and none for an empty queue, as before the helpers carried on.
		VKBE_WarmLock();
		while (vkwarm.next < vkwarm.count && vkwarm.job[vkwarm.next].state != VKWARM_PENDING)
			vkwarm.next++;	// a draw took it
		left = vkwarm.next < vkwarm.count;
		VKBE_WarmUnlock();
		if (!left)
			break;
		t = Sys_DoubleTime();
		if (t >= vkwarm.deadline && (!ctx || !vkwarm.carryon))
			break;
#ifdef MULTITHREAD
		if (ctx && !loading && (VkPipelineCache *)ctx - vkwarm.caches >= bound(1, vk_source_world_warm_latethreads.ival, VK_WARM_HELPERS))
			break;	//FTESurf Patch 2945: the game wants the cores now
		if (ctx && !loading && !lowered)
		{
			VKBE_WarmLowerPriority();
			lowered = true;
		}
#endif
		VKBE_WarmLock();
		while (vkwarm.next < vkwarm.count && !j)
		{
			struct vk_warmjob *c = &vkwarm.job[vkwarm.next++];
			if (c->state == VKWARM_PENDING)
			{
				c->state = VKWARM_RUNNING;
				c->late = !loading;
				j = c;
			}
		}
		VKBE_WarmUnlock();
		if (!j)
			break;
		j->err = BE_CreatePipeline(j->p, j->flags, j->bits, j->perm, &j->handle, true, cache, j->cv);
		j->ms = (Sys_DoubleTime() - t) * 1000;
		VKBE_WarmLock();
		j->state = VKWARM_BUILT;
		if (j->err == VK_ERROR_DEVICE_LOST)
			vkwarm.stop = true;
		VKBE_WarmUnlock();
	}
#ifdef MULTITHREAD
	if (ctx)
	{
		VKBE_WarmLock();
		vkwarm.alive--;
		VKBE_WarmUnlock();
	}
#endif
	return 0;
}

// Main thread, a job its worker finished (state already DONE): its pipeline joins the program's list.
static struct pipeline_s *VKBE_WarmLink(struct vk_warmjob *j)
{
	extern cvar_t r_spikes;
	struct pipeline_s *pipe, **tail;
	if (j->err || !j->handle)
	{
		vkwarm.failed++;
		return NULL;
	}
	if (BE_FindPipeline(j->p, j->flags, j->bits, j->perm))
	{	// never expected: draws take a queued key instead of compiling it
		vkDestroyPipeline(vk.device, j->handle, vkallocationcb);
		return NULL;
	}
	pipe = Z_Malloc(sizeof(*pipe));
	pipe->flags = j->flags;
	pipe->blendbits = j->bits;
	pipe->permu = j->perm;
	pipe->pipeline = j->handle;
	pipe->reportwarm = r_spikes.ival > 1;
	for (tail = &j->p->pipelines; *tail; tail = &(*tail)->next)
		;
	*tail = pipe;
	DebugSetName(VK_OBJECT_TYPE_PIPELINE, (uint64_t)j->handle, j->p->name);
	if (r_spikes.ival)
		Con_Printf(j->late ? "Vulkan world warm after loading: %.2f ms %s\n" : "Vulkan first-use pipeline: %.2f ms %s\n",
			j->ms, j->p->name ? j->p->name : "<unnamed>");
	if (r_spikes.ival > 1)
		Con_Printf("Vulkan pipeline key: %x %x %x\n", j->flags, j->bits, j->perm);
	return pipe;
}

// Main thread: link every job a worker has finished.
static unsigned int VKBE_WarmLinkBuilt(void)
{
	unsigned short done[VK_WARM_JOBS];
	unsigned int i, n = 0;
	VKBE_WarmLock();
	for (i = 0; i < vkwarm.count; i++)
		if (vkwarm.job[i].state == VKWARM_BUILT)
		{
			vkwarm.job[i].state = VKWARM_DONE;	// only this thread moves a job out of BUILT
			done[n++] = i;
		}
	VKBE_WarmUnlock();
	for (i = 0; i < n; i++)
	{
		struct vk_warmjob *j = &vkwarm.job[done[i]];
		if (j->err == VK_ERROR_DEVICE_LOST)
			VK_DeviceLost("vkCreateGraphicsPipelines", j->err);
		VKBE_WarmLink(j);
	}
	return n;
}

// Main thread. Stops the helpers (one compiling finishes its key first) and links what they built.
// merge: also fold their caches into vk.pipelinecache, which costs milliseconds: only behind a
// loading card, before the swapchain's passes change, or at shutdown.
static void VKBE_LateStop(program_t *prog);
static void VKBE_LatePoll(void);
static void VKBE_WarmFinishQueue(qboolean merge)
{
	extern cvar_t r_spikes;
#ifdef MULTITHREAD
	int i;
#endif
	if (vkwarm.background)
	{
		unsigned int i2, unstarted = 0, late = 0;
		vkwarm.stop = true;
#ifdef MULTITHREAD
		for (i = 0; i < vkwarm.nthreads; i++)
			Sys_WaitOnThread(vkwarm.threads[i]);
		vkwarm.nthreads = 0;
#endif
		VKBE_WarmLinkBuilt();
		for (i2 = 0; i2 < vkwarm.count; i2++)
		{
			unstarted += vkwarm.job[i2].state == VKWARM_PENDING;
			late += vkwarm.job[i2].late;
		}
		if (r_spikes.ival)
			Con_Printf("Vulkan world warm after loading: %u built in %.2f s, %u never started, %u taken by draws, %u draws waited %.1f ms, %u failed\n",
				late, Sys_DoubleTime() - vkwarm.bgstart, unstarted, vkwarm.bgtaken, vkwarm.bgwaits, vkwarm.bgwaitms, vkwarm.failed);
		BZ_Free(vkwarm.job);
		vkwarm.job = NULL;
		vkwarm.count = vkwarm.next = 0;
		vkwarm.background = false;
		vkwarm.stop = false;
	}
#ifdef MULTITHREAD
	if (merge)
	{
		VK_PipelineCacheLock(true);	//FTESurf Patch 2930
		for (i = 0; i < vkwarm.ncaches; i++)
		{
			if (!vkwarm.caches[i])
				continue;
			if (vk.pipelinecache)
				vkMergePipelineCaches(vk.device, vk.pipelinecache, 1, &vkwarm.caches[i]);
			vkDestroyPipelineCache(vk.device, vkwarm.caches[i], vkallocationcb);
			vkwarm.caches[i] = VK_NULL_HANDLE;
		}
		vkwarm.ncaches = 0;
		VK_PipelineCacheLock(false);
	}
#endif
}

void VKBE_WarmFinish(qboolean merge)
{
	VKBE_LateStop(NULL);	//FTESurf Patch 2815
	VKBE_WarmFinishQueue(merge);
}

// Main thread: a program is being deleted (VKBE_DeleteProg). Its keys not started are dropped, one a helper is
// compiling is waited for, and what was built is linked so the deferred delete destroys it with the program.
// Every other key keeps compiling: shaders are released and replaced in ordinary play (on surf_tendies a
// deletion right after the loading card stopped 275 keys when this finished the whole queue).
void VKBE_WarmForget(program_t *prog)
{
	unsigned int i;
	qboolean busy;
	VKBE_LateStop(prog);	//FTESurf Patch 2815
	if (!vkwarm.background)
		return;
	do
	{
		busy = false;
		VKBE_WarmLock();
		for (i = 0; i < vkwarm.count; i++)
		{
			struct vk_warmjob *j = &vkwarm.job[i];
			if (j->p != prog)
				continue;
			if (j->state == VKWARM_PENDING)
				j->state = VKWARM_DONE;
			else if (j->state == VKWARM_RUNNING)
				busy = true;
		}
		VKBE_WarmUnlock();
		if (busy)
			Sys_Sleep(0.0002);
	} while (busy);
	VKBE_WarmLinkBuilt();
}

// Once a frame, before the frame records: link what the helpers built; reap them when they are done.
void VKBE_WarmPoll(void)
{
#ifdef MULTITHREAD
	int alive;
	VKBE_LatePoll();	//FTESurf Patch 2815
	if (!vkwarm.background)
		return;
	VKBE_WarmLock();
	alive = vkwarm.alive;
	VKBE_WarmUnlock();
	VKBE_WarmLinkBuilt();
	if (!alive)
		VKBE_WarmFinishQueue(false);
#endif
}

// A draw needs a key still in the queue after the loading card. Built: link it. A helper is on it:
// wait, which is shorter than compiling it again. Not started: take it (the caller compiles it, as before).
static struct pipeline_s *VKBE_WarmTake(program_t *p, unsigned int flags, unsigned int bits, unsigned int perm)
{
	unsigned int i;
	double start = 0;
	if (!vkwarm.background)
		return NULL;
	for (i = 0; i < vkwarm.count; i++)
	{
		struct vk_warmjob *j = &vkwarm.job[i];
		if (j->p != p || j->flags != flags || j->bits != bits || j->perm != perm)
			continue;
		for (;;)
		{
			int state;
			VKBE_WarmLock();
			state = j->state;
			if (state == VKWARM_PENDING || state == VKWARM_BUILT)
				j->state = VKWARM_DONE;
			VKBE_WarmUnlock();
			if (state == VKWARM_PENDING)
			{
				vkwarm.bgtaken++;
				return NULL;
			}
			if (state == VKWARM_DONE)
				return NULL;	// failed: the caller's compile reports it
			if (state == VKWARM_BUILT)
			{
				if (start)
				{
					vkwarm.bgwaits++;
					vkwarm.bgwaitms += (Sys_DoubleTime() - start) * 1000;
				}
				return VKBE_WarmLink(j);
			}
			if (!start)
				start = Sys_DoubleTime();
			Sys_Sleep(0.0002);
		}
	}
	return NULL;
}

#include "vk_late_pipelines.h"

// NVIDIA compiles Vulkan pipelines in parallel (GL's driver serializes, see P2141);
// a cold _propsun program costs ~190 ms, so one thread ran out of time on Canals.
// job: the caller's BZ_Malloc'd queue, owned here (freed here, or by VKBE_WarmFinish).
static void VKBE_WarmRunJobs(unsigned int *built, unsigned int *failed)
{
	extern cvar_t r_spikes;
	int i;
#ifdef MULTITHREAD
	int n = 0, want = bound(1, vk_source_world_warm_threads.ival, 8);
	size_t seedsize = 0;
	void *seed = NULL;
#endif
	for (i = 0; i < (int)vkwarm.count; i++)
	{
		VkRenderPass pass;
		if (VK_TryGetRenderPass(BE_PipelineRenderPass(vkwarm.job[i].perm), &pass) != VK_SUCCESS)
		{
			vkwarm.count = i;	// keep the queue's prefix whose render passes exist
			break;
		}
	}
	vkwarm.next = 0;
	vkwarm.stop = false;
	vkwarm.loading = true;
	vkwarm.failed = vkwarm.bgwaits = vkwarm.bgtaken = 0;
	vkwarm.bgwaitms = 0;
#ifdef MULTITHREAD
	vkwarm.carryon = vk_source_world_warm_late.ival > 0;
	if (want > 1 && vkwarm.count > 1 && !vkwarm.lock)
		vkwarm.lock = Sys_CreateMutex();
	// Each helper compiles into its own pipeline cache: a shared one is internally synchronized and can
	// hold every other thread's compile behind its lock (Canals: 72 in 4.08 s on four threads, 4.16 s on one).
	// LLVM-based drivers compile on these threads: more than the default 1 MiB of stack.
	// Seed them with the shared cache (vulkan.pcache's entries), or a helper recompiles what it holds.
	if (want > 1 && vkwarm.count > 1 && vkwarm.lock && vk.pipelinecache &&
		vkGetPipelineCacheData(vk.device, vk.pipelinecache, &seedsize, NULL) == VK_SUCCESS && seedsize &&
		(seed = BZF_Malloc(seedsize)) && vkGetPipelineCacheData(vk.device, vk.pipelinecache, &seedsize, seed) != VK_SUCCESS)
		seedsize = 0;
	vkwarm.ncaches = 0;
	vkwarm.alive = 0;
	while (vkwarm.lock && n < want - 1 && n < (int)vkwarm.count - 1 && n < VK_WARM_HELPERS)
	{
		VkPipelineCacheCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
		pci.initialDataSize = seed ? seedsize : 0;
		pci.pInitialData = pci.initialDataSize ? seed : NULL;
		if (vkCreatePipelineCache(vk.device, &pci, vkallocationcb, &vkwarm.caches[n]) != VK_SUCCESS)
			vkwarm.caches[n] = VK_NULL_HANDLE;
		VKBE_WarmLock();
		vkwarm.alive++;
		VKBE_WarmUnlock();
		if (!(vkwarm.threads[n] = Sys_CreateThread("vkwarm", VKBE_WarmWorker, &vkwarm.caches[n], THREADP_NORMAL, 4*1024*1024)))
		{
			VKBE_WarmLock();
			vkwarm.alive--;
			VKBE_WarmUnlock();
			if (vkwarm.caches[n])
				vkDestroyPipelineCache(vk.device, vkwarm.caches[n], vkallocationcb);
			break;
		}
		n++;
	}
	vkwarm.nthreads = n;
	if (seed)
		BZ_Free(seed);
#else
	vkwarm.carryon = false;
#endif
	VKBE_WarmWorker(NULL);
	vkwarm.loading = false;	// helpers lower their priority from their next key
#ifdef MULTITHREAD
	vkwarm.ncaches = n;	// a helper reads its slot when it starts: never move them
	if (vkwarm.carryon && n && vkwarm.next < vkwarm.count && !vkwarm.stop)
	{	// keys left: the helpers carry on while the map plays
		vkwarm.background = true;
		vkwarm.bgstart = Sys_DoubleTime();
		*built = VKBE_WarmLinkBuilt();
		*failed = vkwarm.failed;
		if (r_spikes.ival)
			Con_Printf("Vulkan world warm: %u queued, %i threads, %u left to compile after loading\n", vkwarm.count, n + 1, vkwarm.count - vkwarm.next);
		return;
	}
	vkwarm.stop = true;	// at most one compile per helper left
	for (i = 0; i < n; i++)
		Sys_WaitOnThread(vkwarm.threads[i]);
	vkwarm.nthreads = 0;
	VKBE_WarmFinishQueue(true);	// nothing in the background yet: merges the caches only
#endif
	{
		struct vk_warmjob *job = vkwarm.job;
		unsigned int count = vkwarm.count;
		vkwarm.job = NULL;
		vkwarm.count = vkwarm.next = 0;
		vkwarm.stop = false;
		for (i = 0; i < (int)count; i++)
		{
			struct vk_warmjob *j = &job[i];
			if (j->state != VKWARM_BUILT)
				continue;
			j->state = VKWARM_DONE;
			if (j->err == VK_ERROR_DEVICE_LOST)
				VK_DeviceLost("map preparation", j->err);	//FTESurf Patch 2841: closed the game
			if (VKBE_WarmLink(j))
				(*built)++;
		}
		*failed = vkwarm.failed;
		BZ_Free(job);
		if (r_spikes.ival)
#ifdef MULTITHREAD
			Con_Printf("Vulkan world warm: %u queued, %i threads\n", count, n + 1);
#else
			Con_Printf("Vulkan world warm: %u queued, 1 thread\n", count);
#endif
	}
}

// The Source programs a world or brush entity batch draws with as listed; water never into its own views, but
// a water that reads none (#CHEAPOPAQUE, Patch 2813) is part of another water's: surf_machine5, 16 ms at first sight.
// FTESurf Patch 2479: animated (surf_tendies' credits, surf_hallow), unlitreflect (surf_tendies' signs),
// imposter (WindowImposter, surf_hallow), lmreflect, emissive and the budget water programs were never predicted.
static qboolean VKBE_WarmBatchProgram(const char *name, qboolean capture)
{
	return VKBE_SourceSunProgramIs(name, "vmt/lightmapped") || VKBE_SourceSunProgramIs(name, "vmt/transition") ||
		VKBE_SourceSunProgramIs(name, "defaultwall") || VKBE_SourceSunProgramIs(name, "vmt/unlit") || VKBE_SourceSunProgramIs(name, "vmt/animated") ||
		VKBE_SourceSunProgramIs(name, "vmt/unlitreflect") || VKBE_SourceSunProgramIs(name, "vmt/unlitreflectanim") || VKBE_SourceSunProgramIs(name, "vmt/lmreflect") ||
		VKBE_SourceSunProgramIs(name, "vmt/imposter") || VKBE_SourceSunProgramIs(name, "vmt/emissive") ||
		((!capture || strstr(name, "#CHEAPOPAQUE")) && (VKBE_SourceSunProgramIs(name, "vmt/water") || VKBE_SourceSunProgramIs(name, "vmt/wateranim") ||
			VKBE_SourceSunProgramIs(name, "vmt/waterbudget") || VKBE_SourceSunProgramIs(name, "vmt/waterbudgetanim") ||
			VKBE_SourceSunProgramIs(name, "vmt/watersheet")));
}

// Predict only the ordinary world pass, never manufacture receivers, materials,
// render targets or batches. A wrong prediction costs a cache entry, not a draw.
// sunvariant: instead the _propsun program the sun pass swaps opaque world
// lightmapped/transition to (BE_TrySetupMeshProgram), with the same key.
// submodel: a brush entity's batch (FTESurf Patch 2479), with separate fade prediction.
static int VKBE_WarmSourceBatch(const batch_t *batch, unsigned int target, unsigned int flip, qboolean fog, qboolean sunvariant, qboolean capture, qboolean submodel)
{
	const shader_t *s = batch->shader;
	const shaderpass_t *pass;
	program_t *p;
	unsigned int flags, bits, perm;
	if ((batch->flags & ~(BEF_DISPLACEMENT | BEF_NOSHADOWS)) || batch->skin || !s || s->remapto != s || !s->numpasses || !s->defaulttextures || s->wireframe)
		return 0;
	pass = &s->passes[0];
	p = s->prog ? s->prog : pass->prog;
	if (!p || !p->stockvkprogram || !p->vert || !p->frag || !p->name || !VKBE_WarmBatchProgram(p->name, capture))
		return 0;
	bits = BE_PipelineBlend(pass->shaderbits);
	if ((bits & SBITS_BLEND_BITS) && (bits & SBITS_BLEND_BITS) != (SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA))
		return 0;
	flags = VKBE_WarmFlags(s, flip);
	perm = VKBE_TexturePermutations(s->defaulttextures);
	if (fog && !s->materialnofog)
		perm |= PERMUTATION_FOG;
	if (sunvariant)
	{
#ifdef RTLIGHTS
		// P2568: an inline brush has no live entity yet but uses the world's opaque
		// receiver program. Check its material and flags here; fades stay separate.
		batch_t receiver;
		if (submodel)
		{
			receiver = *batch;
			receiver.ent = &r_worldentity;
			batch = &receiver;
		}
		if (batch->ent == &r_worldentity && VKBE_SourceSunReceiver(batch, s, p, pass->shaderbits))
		{
			program_t *variant = VKBE_SourceSunVariant(p);
			int r;
			if (!variant)
				return 0;
			r = VKBE_WarmSourcePipeline(variant, flags, bits, perm, target, false);
			Shader_ReleaseGeneric(variant);
			return r;
		}
#endif
		return 0;
	}
	// Brush entities can use a shared, normally opaque world material with
	// renderamt. They aren't listed as separate world batches. Predict the
	// forced blend on fogged main views for the plain shared program only,
	// not every material specialization or capture (same job/time limits).
	if (fog && !capture && !submodel && !s->materialnofog && batch->ent == &r_worldentity &&
		!strcmp(p->name, "vmt/lightmapped") && (bits & SBITS_MISC_DEPTHWRITE) &&
		!(bits & (SBITS_BLEND_BITS | SBITS_ATEST_BITS)) && (p->supportedpermutations & PERMUTATION_FOG))
	{
		unsigned int fade = (bits & ~SBITS_MISC_DEPTHWRITE) |
			SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
		int base = VKBE_WarmSourcePipeline(p, flags, bits, perm, target, false);
		if (base < 0)
			return base;
		return base + VKBE_WarmSourcePipeline(p, flags, fade, perm, target, true);
	}
	return VKBE_WarmSourcePipeline(p, flags, bits, perm, target, false);
}

// FTESurf Patch 2479: a material with no program draws each pass with
// the fixed-function stand-in, flat when the pass colour is constant.
static int VKBE_WarmProglessMaterial(const shader_t *s, unsigned int target, unsigned int flip, qboolean fog)
{
	int queued = 0, i;
	if (!s || s->remapto != s || !s->numpasses || s->prog)
		return 0;
	// P2648: material lines are a raster state, not a program permutation.
	// Match BE_BindPipeline, including its filled fallback on limited devices.
	if (s->wireframe && vk.fillmodenonsolid)
		target |= PERMUTATION_MATERIAL_LINES;
	for (i = 0; i < s->numpasses; i++)
	{
		const shaderpass_t *pass = &s->passes[i];
		program_t *p = shaderstate.programfixedemu[(pass->flags & SHADER_PASS_NOCOLORARRAY) ? 1 : 0];
		if (pass->prog || !p)
			return queued;
		queued += VKBE_WarmSourcePipeline(p, VKBE_WarmFlags(s, flip), BE_PipelineBlend(pass->shaderbits),
			(fog && !s->materialnofog) ? PERMUTATION_FOG : 0, target, false);
	}
	return queued;
}

static int VKBE_WarmProglessBatch(const batch_t *batch, unsigned int target, unsigned int flip, qboolean fog)
{
	if ((batch->flags & ~(BEF_DISPLACEMENT | BEF_NOSHADOWS)) || batch->skin)
		return 0;
	return VKBE_WarmProglessMaterial(batch->shader, target, flip, fog);
}

// FTESurf Patch 2479: a brush entity drawn faded (its renderamt, RF_TRANSLUCENT) or additive forces that blend
// on its materials (VKBE_ApplyShaderBits). surf_tendies' faded *71 compiled lightmapped's fade 45 ms into the run.
#define VK_WARM_BMODEL_FADE 1
#define VK_WARM_BMODEL_ADD 2
static void VKBE_WarmBrushMode(qbyte *mode, const entity_state_t *es)
{
	if (es->modelindex <= 0 || es->modelindex >= MAX_PRECACHE_MODELS)
		return;
	if (es->trans < 0xfe)	// cl_ents.c: alpha below 1
		mode[es->modelindex] |= VK_WARM_BMODEL_FADE;
	if (es->effects & NQEF_ADDITIVE)
		mode[es->modelindex] |= VK_WARM_BMODEL_ADD;
}
static int VKBE_WarmBrushVariant(const batch_t *batch, unsigned int target, unsigned int flip, qboolean fog, qboolean capture, int mode)
{
	const shader_t *s = batch->shader;
	program_t *p;
	unsigned int flags, bits, forced, perm;
	int queued = 0;
	if ((batch->flags & ~(BEF_DISPLACEMENT | BEF_NOSHADOWS)) || batch->skin || !s || s->remapto != s || !s->numpasses || !s->defaulttextures || s->wireframe)
		return 0;
	p = s->prog ? s->prog : s->passes[0].prog;
	if (!p || !p->stockvkprogram || !p->vert || !p->frag || !p->name ||
		(!VKBE_WarmBatchProgram(p->name, capture) && !VKBE_SourceSunProgramIs(p->name, "vmt/twotexture")))
		return 0;
	// A fade can also come from QC or a later packet (surf_tendies' *71): the plain shared program is always
	// predicted faded on brush entities, as on the world when fogged; it is a few keys.
	if (!strcmp(p->name, "vmt/lightmapped"))
		mode |= VK_WARM_BMODEL_FADE;
	if (!mode)
		return 0;
	bits = BE_PipelineBlend(s->passes[0].shaderbits);
	flags = VKBE_WarmFlags(s, flip);
	perm = VKBE_TexturePermutations(s->defaulttextures);
	if (fog && !s->materialnofog)
		perm |= PERMUTATION_FOG;
	if ((mode & VK_WARM_BMODEL_FADE) && ((bits & SBITS_BLEND_BITS) == (SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ZERO) ||
		!(bits & SBITS_BLEND_BITS) || (bits & SBITS_ATEST_GE128)))
	{
		forced = (bits & ~(SBITS_MISC_DEPTHWRITE | SBITS_BLEND_BITS | SBITS_ATEST_BITS)) |
			SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
		queued += VKBE_WarmSunPair(p, flags, forced, perm, target, true);
	}
	if (mode & VK_WARM_BMODEL_ADD)
	{
		forced = (bits & ~(SBITS_MISC_DEPTHWRITE | SBITS_BLEND_BITS | SBITS_ATEST_BITS)) |
			SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE;
		queued += VKBE_WarmSourcePipeline(p, flags, forced, perm, target, true);
	}
	return queued;
}

// World batches don't enumerate models. The first water view can otherwise
// compile the same group of prop materials together, with a different target
// format and winding from the main scene. Only speculate on live, stock
// programs; never load a model or touch a batch to predict its colours.
static qboolean VKBE_WarmDetailSkin(const shader_t *s, const model_t *world)
{
	const model_t *cell = s->model;
	const galiasinfo_t *mesh;
	if (!world || !cell || cell->datasequence != world->datasequence || cell->loadstate != MLS_LOADED ||
		cell->type != mod_alias || strncmp(cell->publicname, "*detail/", 8))
		return false;
	mesh = cell->meshinfo;
	return mesh && mesh->numskins && mesh->ofsskins && mesh->ofsskins->numframes &&
		mesh->ofsskins->frame && mesh->ofsskins->frame->shader == s;
}

// FTESurf Patch 2583: GLBE_SubmitNearestSome drops a flat pane's depth write even
// with r_nearestsort 0. This is independent of sharing the primary view's copy:
// nested panes also test against the scene, not against a previous flat pane.
static qboolean VKBE_NearestRefract(const shader_t *s, const program_t *p)
{
	return s && p && p->stockvkprogram && s->sort == SHADER_SORT_NEAREST && (s->flags & SHADER_HASCURRENTRENDER) &&
		!(s->flags & (SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASRIPPLEMAP | SHADER_HASPORTAL | SHADER_SKY)) &&
		s->numpasses && s->passes[0].texgen == T_GEN_CURRENTRENDER &&
		(s->prog == p || (!s->prog && s->passes[0].prog == p && s->passes[0].numMergedPasses == s->numpasses)) &&
		VKBE_IsRefractProgram(p->name);
}

static unsigned int VKBE_PaneBits(const program_t *p, unsigned int bits)
{
	const batch_t *b = shaderstate.curbatch;
	if ((bits & SBITS_MISC_DEPTHWRITE) && shaderstate.mode == BEM_STANDARD && !shaderstate.shadowpass &&
		!(shaderstate.forcebeflags & BEF_FORCENODEPTH) && b && b != &shaderstate.dummybatch && b->ent &&
		!(b->flags & (BEF_UNDERBLEND | BEF_VIEWMODEL)) && // scene polys outside the ordinary pane list
		(b->ent == &r_worldentity || !b->ent->model || b->ent->model->type == mod_brush) &&
		b->shader == shaderstate.curshader && VKBE_NearestRefract(b->shader, p))
		return bits & ~SBITS_MISC_DEPTHWRITE;
	return bits;
}

//FTESurf Patch 2845: with the live sun expected, the variant that reads it too; the sky room and props that take no shadow
//draw with the plain one
/*FTESurf Patch 2845: a model material's plain program, and its sun variant at the end of the queue (VKBE_WarmSunLast). The
  plain one stands in until the other is there, so a cold first visit has its props no later than without the variants.*/
static struct
{
	program_t *p;
	unsigned int flags, bits, perm, target;
	qboolean spare, posed;
} *vkwarm_sunlast;
static unsigned int vkwarm_sunlastcount, vkwarm_sunlastmax;
static void VKBE_WarmSunLast(void)
{
	unsigned int i;
	const qboolean posed = vkwarm_posed;
	for (i = 0; i < vkwarm_sunlastcount; i++)
	{
		vkwarm_posed = vkwarm_sunlast[i].posed;
		VKBE_WarmSourcePipeline(vkwarm_sunlast[i].p, vkwarm_sunlast[i].flags, vkwarm_sunlast[i].bits, vkwarm_sunlast[i].perm,
			vkwarm_sunlast[i].target, vkwarm_sunlast[i].spare);
	}
	vkwarm_posed = posed;
	vkwarm_sunlastcount = 0;
}
static int VKBE_WarmSunPair(program_t *p, unsigned int flags, unsigned int bits, unsigned int perm, unsigned int target, qboolean spare)
{
	int queued = VKBE_WarmSourcePipeline(p, flags, bits, perm, target, spare);
#ifdef RTLIGHTS
	program_t *variant = VKBE_WarmExpectsSun() && (bits & SBITS_DSTBLEND_BITS) != SBITS_DSTBLEND_ONE ? VKBE_SourceSunVariant(p) : NULL;
	if (variant)
	{
		if (vkwarm.job)
		{
			unsigned int i = vkwarm_sunlastcount;
			if (i == vkwarm_sunlastmax)
			{
				vkwarm_sunlastmax = vkwarm_sunlastmax ? vkwarm_sunlastmax * 2 : 256;
				vkwarm_sunlast = BZ_Realloc(vkwarm_sunlast, sizeof(*vkwarm_sunlast) * vkwarm_sunlastmax);
			}
			vkwarm_sunlast[i].p = variant;
			vkwarm_sunlast[i].flags = flags;
			vkwarm_sunlast[i].bits = bits;
			vkwarm_sunlast[i].perm = perm;
			vkwarm_sunlast[i].target = target;
			vkwarm_sunlast[i].spare = spare;
			vkwarm_sunlast[i].posed = vkwarm_posed;
			vkwarm_sunlastcount++;
		}
		else
			queued += VKBE_WarmSourcePipeline(variant, flags, bits, perm, target, spare);
		Shader_ReleaseGeneric(variant);
	}
#endif
	return queued;
}

static int VKBE_WarmSourceMaterial(const shader_t *s, unsigned int target, unsigned int flip, qboolean fog)
{
	extern shader_t *shader_draw_fill_trans;
	program_t *p;
	unsigned int flags, bits, perm;
	int queued;
	qboolean prop, unlit;
	if (!s || !s->uses || s->remapto != s || !s->numpasses || !s->defaulttextures || s->wireframe)
		return 0;
	p = s->prog ? s->prog : s->passes[0].prog;
	if (!p || !p->name || !p->stockvkprogram)
		return 0;
	// P2637: CSQC scene lines use fill_trans too, including in both water views.
	if (s == shader_draw_fill_trans && !strcmp(p->name, "defaultfill"))
		return VKBE_WarmSourcePipeline(p, VKBE_WarmFlags(s, flip),
			BE_PipelineBlend(s->passes[0].shaderbits) | SBITS_LINES, 0, target, false);
	prop = VKBE_SourceSunProgramIs(p->name, "vmt/vertexlit");
	unlit = VKBE_SourceSunProgramIs(p->name, "vmt/unlit");
	// P2576: the world batch scan stops at BLEND, before ADDITIVE. Include
	// lightmapped additive faces in the material walk for both water views.
	// P2610: the same gap leaves additive emissive faces to compile in play.
	if (!prop && !(((s->flags & SHADER_POLYGONOFFSET) || s->sort == SHADER_SORT_ADDITIVE) && VKBE_SourceSunProgramIs(p->name, "vmt/lightmapped")) &&
		!(s->sort == SHADER_SORT_ADDITIVE && (VKBE_SourceSunProgramIs(p->name, "vmt/emissive") ||
			VKBE_SourceSunProgramIs(p->name, "vmt/animated"))) &&
		!unlit && !VKBE_SourceSunProgramIs(p->name, "vmt/refract") &&
		!VKBE_SourceSunProgramIs(p->name, "vmt/refractanim") && // P2573: Fairy's waterfalls in the scene and captures
		// P2580: grass skins can outlive the map. Only predict an active cell's
		// own skin, not a previous use of the same *detail/N model slot.
		!(VKBE_SourceSunProgramIs(p->name, "vmt/detail") && VKBE_WarmDetailSkin(s, cl.worldmodel)) &&
		// P2576: use the registered mote gain and precipitation program, including clear captures.
		!VKBE_SourceSunProgramIs(p->name, "ftesurf_motes") && !VKBE_SourceSunProgramIs(p->name, "ftesurf_psnow") &&
		!VKBE_SourceSunProgramIs(p->name, "vmt/unlitreflect") && !VKBE_SourceSunProgramIs(p->name, "vmt/unlitreflectanim") &&
		!VKBE_SourceSunProgramIs(p->name, "vmt/lmreflect") &&	//FTESurf Patch 2479: model signs
		!VKBE_SourceSunProgramIs(p->name, "vmt/twotexture") && !VKBE_SourceSunProgramIs(p->name, "ftesurf_snow"))
		return 0;
	flags = VKBE_WarmFlags(s, flip);
	bits = BE_PipelineBlend(s->passes[0].shaderbits);
	perm = VKBE_TexturePermutations(s->defaulttextures);
	if (fog && !s->materialnofog)
		perm |= PERMUTATION_FOG;
	// FTESurf Patch 3015: a decal on a wall takes the live sun as well (P2845): 150 ms in the frame that first saw one.
	queued = (prop || VKBE_SourceSunProgramIs(p->name, "vmt/lightmapped")) ? VKBE_WarmSunPair(p, flags, bits, perm, target, false) :
		VKBE_WarmSourcePipeline(p, flags, bits, perm, target, false);
	// The same material can be drawn on both a model and a flat pane.
	if ((bits & SBITS_MISC_DEPTHWRITE) && VKBE_NearestRefract(s, p))
		queued += VKBE_WarmSourcePipeline(p, flags, bits & ~SBITS_MISC_DEPTHWRITE, perm, target, false);
	// FTESurf Patch 2479: light glows (sprites/light_glow02_add_noz on surf_tendies and surf_hallow) draw their
	// additive unlit material with the additive blend forced (BEF_FORCEADDITIVE), in the main view and in water's views.
	if (unlit && (bits & SBITS_DSTBLEND_BITS) == SBITS_DSTBLEND_ONE)
	{
		unsigned int add = (bits & ~(SBITS_MISC_DEPTHWRITE | SBITS_BLEND_BITS | SBITS_ATEST_BITS)) |
			SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE;
		queued += VKBE_WarmSourcePipeline(p, flags, add, perm, target, true);
		// P2637: cl_sprites can also force DRAWFLAG_NODEPTHTEST on vertex-coloured glows.
		if (strstr(p->name, "#VERTEXCOL") && !(add & SBITS_MISC_NODEPTHTEST))
			queued += VKBE_WarmSourcePipeline(p, flags, add | SBITS_MISC_NODEPTHTEST, perm, target, true);
	}
	// P2669: a fogged, unbaked prop can fade in a water capture too. The
	// spare plain-fade pass covers only the main target. As for masked cards,
	// keep fog on the fade without multiplying bump/env texture variants.
	if ((prop || (unlit && p->sourcecutoutcoverage)) && !(perm & ~PERMUTATION_FOG) &&
		(bits & SBITS_MISC_DEPTHWRITE) && !(bits & SBITS_BLEND_BITS))
	{
		unsigned int fade = (bits & ~(SBITS_MISC_DEPTHWRITE | SBITS_ATEST_BITS)) |
			SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
		queued += prop ? VKBE_WarmSunPair(p, flags, fade, perm, target, true) : VKBE_WarmSourcePipeline(p, flags, fade, perm, target, true);
	}
	// VC is a shader permutation. UNORM8 is a vertex format, not masked
	// by supportedpermutations. A wrong guess must not change a draw key.
	if (prop && (p->supportedpermutations & PERMUTATION_VC))
	{
		// The byte-bake fallback streams the same RGBA8 data; residency
		// doesn't select a vertex format.
		unsigned int format = target | PERMUTATION_VERTEX_COLOUR_UNORM8;
		queued += VKBE_WarmSunPair(p, flags, bits, perm | PERMUTATION_VC, format, false);
		if (!(bits & SBITS_BLEND_BITS) && (bits & SBITS_MISC_DEPTHWRITE))
		{
			// VKBE_ApplyShaderBits(BEF_FORCETRANSPARENT), on baked props
			// entering the fade band in a mirror or in the main view.
			unsigned int fade = (bits & ~(SBITS_MISC_DEPTHWRITE | SBITS_ATEST_BITS)) |
				SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
			queued += VKBE_WarmSunPair(p, flags, fade, perm | PERMUTATION_VC, format, true);
		}
	}
	return queued;
}

// Sky faces and weather can be registered *after* map activation. Neither
// comes from a world batch. Their normal draw uses a different target than
// the first reflection/refraction, even when the player already saw both.
static int VKBE_WarmCaptureExtras(unsigned int target, unsigned int flip, qboolean fog, qboolean snow)
{
	const unsigned int full = SBITS_MISC_FULLRATE;
	unsigned int perm = fog ? PERMUTATION_FOG : 0;
	int queued = 0;
	program_t *p = Shader_FindGeneric("vmt/skyface", QR_VULKAN);
	if (p)
	{
		queued += VKBE_WarmSourcePipeline(p, 0, full, 0, target, false);
		Shader_ReleaseGeneric(p); // generic cache retains the program until shutdown
	}
	if (snow && (p = Shader_FindGeneric("ftesurf_snow", QR_VULKAN)) != NULL)
	{
		queued += VKBE_WarmSourcePipeline(p, 0, full | SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA,
			perm, target, false);
		Shader_ReleaseGeneric(p);
	}
	queued += VKBE_WarmSourcePipeline(shaderstate.programfixedemu[1], BE_PipelineFlags(SHADER_CULL_FRONT | SHADER_POLYGONOFFSET, flip),
		full | SBITS_SRCBLEND_DST_COLOR | SBITS_DSTBLEND_SRC_COLOR, perm, target, false);
	return queued;
}

#ifdef RTLIGHTS
// VKBE_RecordSourceSun's settings half (a map's own sun cvars and sky arrive later):
// whether the main view is expected to swap world programs to _propsun.
static qboolean VKBE_WarmExpectsSun(void)
{
	const cvar_t *shadows = Cvar_FindVar("r_shadows");
	return shadows && (shadows->value == 2 || (shadows->value == -1 && vk_source_effects_active.ival)) &&
		(VKBE_SourceEffectEnabled(&vk_source_prop_shadows) || VKBE_SourceEffectEnabled(&vk_source_live_sun));
}
#endif
qboolean VKBE_LiveSunPredicted(void)	//FTESurf Patch 2928: Sh_LiveSunPredicted's
{
#ifdef RTLIGHTS
	return VKBE_WarmExpectsSun();
#else
	return false;
#endif
}

// Like GL prediction, run after shader reload and before leaving the loading card.
// A compile already under way can exceed the deadline; none starts after it.
// A failed key is counted and skipped. Every handle is owned by its program's list.
static qboolean VKBE_CanWarmWorld(const model_t *world)
{
	extern cvar_t r_glsl_warm, r_mapready_predict;
	return vk_source_world_warm.ival > 0 && r_glsl_warm.ival && r_mapready_predict.value > 0 &&
		qrenderer == QR_VULKAN && Sys_IsMainThread() && vk.device && !vk.devicelost && !vk.neednewswapchain &&
		vk.backbuf_count && vk.multisamplebits && world && world->loadstate == MLS_LOADED &&
		((world->engineflags & MDLF_SOURCEBSP) || world->fromgame == fg_halflife) && !world->submodelof;	//FTESurf Patch 2847: GoldSrc too
}
// P2575: the first fast run down a ramp should not pay for this pipeline.
// MSAA changes the depth input, but the output is single-sampled, as in FSR.
static void VKBE_WarmSpeedBlur(unsigned int target)
{
	extern cvar_t r_speedblur, r_taa;
	program_t *p;
	if (!r_speedblur.ival || vkwarm.count >= VK_WARM_JOBS || Sys_DoubleTime() >= vkwarm.deadline)
		return;
	p = Shader_FindGeneric((target & PERMUTATION_BEM_MULTISAMPLE) ? "ftesurf_speedblur_ms" : "ftesurf_speedblur", QR_VULKAN);
	if (p)
	{
		if (r_taa.ival && sh_config.texfmt[PTI_RGBA16F])
			target = (target & ~PERMUTATION_BEM_RGB10) | PERMUTATION_BEM_FP16;
		VKBE_WarmSourcePipeline(p, SHADER_CULL_FRONT, SBITS_MISC_NODEPTHTEST | SBITS_MISC_FULLRATE,
			0, target & (PERMUTATION_BEM_FP16|PERMUTATION_BEM_RGB10), false);
		Shader_ReleaseGeneric(p);
	}
}

// P2570: the weapon flash, impact flecks and projected cuts use the main view's
// render pass even on foggy maps. A single-sample offscreen draw won't warm it.
static void VKBE_WarmWeaponEffects(unsigned int target, unsigned int flip, qboolean fog)
{
	extern cvar_t r_fog_progless;
	const unsigned int full = SBITS_MISC_FULLRATE;
	const unsigned int flags = BE_PipelineFlags(SHADER_CULL_FRONT | SHADER_POLYGONOFFSET, flip);
	const unsigned int decal = full | SBITS_SRCBLEND_DST_COLOR | SBITS_DSTBLEND_SRC_COLOR;
	program_t *p = Shader_FindGeneric("default2d", QR_VULKAN);
	if (p)
	{
		VKBE_WarmSourcePipeline(p, 0, full | SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ONE, 0, target, false);
		Shader_ReleaseGeneric(p);
	}
	VKBE_WarmSourcePipeline(shaderstate.programfixedemu[0], 0,
		full | SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA, 0, target, false);
	VKBE_WarmSourcePipeline(shaderstate.programfixedemu[1], flags, decal, 0, target, false);
	// P2643: this is also the map decal blend. The fogged water views have a
	// different target; a seek can reach the first main-view decal well into play.
	if (fog && r_fog_progless.ival)
		VKBE_WarmSourcePipeline(shaderstate.programfixedemu[1], flags, decal, PERMUTATION_FOG, target, false);
}

// FTESurf Patch 2813: a player's trail, and what else glows without a program, first met the water's views once they walked.
static void VKBE_WarmWaterTrail(qboolean reflects, unsigned int reflecttarget, qboolean refracts)
{
	const unsigned int additive = SBITS_MISC_FULLRATE | SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE;
	if (reflects)
		VKBE_WarmSourcePipeline(shaderstate.programfixedemu[0], 0, additive, 0, reflecttarget, false);
	if (refracts)
		VKBE_WarmSourcePipeline(shaderstate.programfixedemu[0], 0, additive, 0, 0, false);
}

// FTESurf Patch 2744: ramp wear arrives from the server or the disk after loading and is drawn once a ramp that has some is in
// view: 40 to 58 ms on the main thread, on 12 of 40 maps the only pipeline still built in the run.
static void VKBE_WarmRampWear(unsigned int target, unsigned int flip, qboolean fog, qboolean reflects, unsigned int reflecttarget, qboolean refracts)
{
	const cvar_t *on = Cvar_FindVar("r_rampwear");
	const unsigned int bits = SBITS_MISC_FULLRATE | SBITS_SRCBLEND_DST_COLOR | SBITS_DSTBLEND_SRC_COLOR;
	const unsigned int flags = SHADER_CULL_FRONT | SHADER_POLYGONOFFSET, perm = fog ? PERMUTATION_FOG : 0;
	program_t *p;
	if (!on || !on->ival || vkwarm.count >= VK_WARM_JOBS || Sys_DoubleTime() >= vkwarm.deadline)
		return;
	p = Shader_FindGeneric("ftesurf_rampwear_v2", QR_VULKAN);
	if (!p)
		return;
	VKBE_WarmSourcePipeline(p, BE_PipelineFlags(flags, flip), bits, perm, target, false);
	if (refracts)
		VKBE_WarmSourcePipeline(p, BE_PipelineFlags(flags, flip), bits, perm, 0, false);
	if (reflects)
		VKBE_WarmSourcePipeline(p, BE_PipelineFlags(flags, flip ^ SHADER_CULL_FLIP), bits, perm, reflecttarget, false);
	Shader_ReleaseGeneric(p);
}

// P2648: sun and fire glows can register their materials on first sight.
// Water captures use the same blend but different targets and winding.
static void VKBE_WarmSunGlow(unsigned int target, unsigned int flip, qboolean reflects,
	unsigned int reflecttarget, qboolean refracts, const char *entities)
{
	const cvar_t *depth;
	unsigned int flags, bits;
	program_t *p;
	if (!entities || vkwarm.count >= VK_WARM_JOBS || Sys_DoubleTime() >= vkwarm.deadline ||
		(!strstr(entities, "\"env_sun\"") && !strstr(entities, "\"env_fire\"")))
		return;
	p = Shader_FindGeneric("vmt/unlit#ADDITIVE#VERTEXCOL#VERTEXALPHA", QR_VULKAN);
	if (!p)
		return;
	flags = BE_PipelineFlags(SHADER_CULL_FRONT, flip);
	bits = SBITS_MISC_FULLRATE | SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE;
	depth = Cvar_FindVar("vbsp_sun_depth");
	if (depth && !depth->ival && strstr(entities, "\"env_sun\""))
		VKBE_WarmSourcePipeline(p, flags, bits | SBITS_MISC_NODEPTHTEST, 0, target, true);
	VKBE_WarmSourcePipeline(p, flags, bits, 0, target, true);
	if (refracts)
		VKBE_WarmSourcePipeline(p, flags, bits, 0, 0, true);
	if (reflects)
		VKBE_WarmSourcePipeline(p, BE_PipelineFlags(SHADER_CULL_FRONT, flip ^ SHADER_CULL_FLIP), bits, 0, reflecttarget, true);
	Shader_ReleaseGeneric(p);
}

// P2573: env_fire can first appear well into the route. Its main-view flame and
// sprites can draw without fog even when the loading view had fog (Pantheon).
static void VKBE_WarmSprites(unsigned int target, unsigned int flip, unsigned int perm)
{
	const unsigned int full = SBITS_MISC_FULLRATE;
	const unsigned int flags = BE_PipelineFlags(SHADER_CULL_FRONT | SHADER_POLYGONOFFSET, flip);
	unsigned int i;
	for (i = 0; i < 2; ++i)
	{
		program_t *p;
		if (vkwarm.count >= VK_WARM_JOBS || Sys_DoubleTime() >= vkwarm.deadline)
			return;
		p = Shader_FindGeneric(i ? "defaultsprite#TWICE" : "defaultsprite", QR_VULKAN);
		if (p)
		{
			VKBE_WarmSourcePipeline(p, flags, full | SBITS_SRCBLEND_SRC_ALPHA |
				(i ? SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA : SBITS_DSTBLEND_ONE), perm, target, false);
			Shader_ReleaseGeneric(p);
		}
	}
}

// Patch 2813: reflecttarget: the reflection's own target when it is neither the main view's nor the refraction's, else 0.
static void VKBE_WarmFire(unsigned int target, unsigned int flip, qboolean capture, unsigned int reflecttarget, const char *entities)
{
	program_t *p;
	if (!entities || vkwarm.count >= VK_WARM_JOBS || !strstr(entities, "\"env_fire\"") || Sys_DoubleTime() >= vkwarm.deadline)
		return;
	p = Shader_FindGeneric("ftesurf_flame", QR_VULKAN);
	if (p)
	{
		const unsigned int bits = SBITS_MISC_FULLRATE |
			SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
		VKBE_WarmSourcePipeline(p, SHADER_POLYGONOFFSET, bits, 0, target, false);
		if (capture)
			VKBE_WarmSourcePipeline(p, SHADER_POLYGONOFFSET, bits, 0, 0, false);
		if (reflecttarget)
			VKBE_WarmSourcePipeline(p, SHADER_POLYGONOFFSET, bits, 0, reflecttarget, false);
		Shader_ReleaseGeneric(p);
	}
	VKBE_WarmSprites(target, flip, 0);
	if (reflecttarget)
		VKBE_WarmSprites(reflecttarget, flip ^ SHADER_CULL_FLIP, 0);
	if (capture)
	{
		VKBE_WarmSprites(0, flip, 0);
		VKBE_WarmSprites(0, flip ^ SHADER_CULL_FLIP, 0);
	}
}

// Emitters and progless geometry can first appear in a water view. Predict
// only their common stock keys; no new shader_t or texture registrations.
static void VKBE_WarmEffectView(unsigned int target, unsigned int flip, qboolean capture)
{
	const unsigned int full = SBITS_MISC_FULLRATE;
	const unsigned int opaque = full | SBITS_MISC_DEPTHWRITE | SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ZERO;
	const unsigned int additive = full | SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE;
	const unsigned int front = BE_PipelineFlags(SHADER_CULL_FRONT, flip);
	program_t *p;
	extern cvar_t r_fog_progless;
	if (r_fog_progless.ival)
	{
		VKBE_WarmSourcePipeline(shaderstate.programfixedemu[1], front, opaque, PERMUTATION_FOG, target, false);
		VKBE_WarmSourcePipeline(shaderstate.programfixedemu[0], 0, additive, PERMUTATION_FOG, target, false);
		if (!capture)
			VKBE_WarmSourcePipeline(shaderstate.programfixedemu[0], front, opaque, PERMUTATION_FOG, target, false);
	}
	VKBE_WarmSprites(target, flip, PERMUTATION_FOG);
	if (capture && vkwarm.count < VK_WARM_JOBS && Sys_DoubleTime() < vkwarm.deadline)
	{
		p = Shader_FindGeneric("ftesurf_motes#GAIN=1", QR_VULKAN);
		if (p)
		{
			VKBE_WarmSourcePipeline(p, SHADER_POLYGONOFFSET, full | SBITS_SRCBLEND_ONE |
				SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA, 0, target, false);
			Shader_ReleaseGeneric(p);
		}
	}
}

// The existing fade prediction covers the baked VC + RGBA8 path. Props
// without a bake use the ordinary vertex layout, even with the same shader.
// Use spare slots for specialized variants. The most shared, ordinary
// layouts are also predicted with the material below, before queue saturation.
static void VKBE_WarmPlainFades(unsigned int target, unsigned int flip, unsigned int *scanned)
{
	unsigned int i;
	for (i = 0; i < r_numshaders && *scanned < 65536 && vkwarm.count < VK_WARM_JOBS; ++i)
	{
		const shader_t *s = r_shaders[i];
		program_t *p;
		unsigned int perm, bits;
		if (Sys_DoubleTime() >= vkwarm.deadline)
			return;
		(*scanned)++;
		if (!s || !s->uses || s->remapto != s || !s->numpasses || !s->defaulttextures || s->wireframe || s->materialnofog)
			continue;
		p = s->prog ? s->prog : s->passes[0].prog;
		if (!p || !p->name || !p->stockvkprogram || !VKBE_SourceSunProgramIs(p->name, "vmt/vertexlit"))
			continue;
		bits = BE_PipelineBlend(s->passes[0].shaderbits);
		if ((bits & SBITS_BLEND_BITS) || !(bits & SBITS_MISC_DEPTHWRITE))
			continue;
		bits = (bits & ~(SBITS_MISC_DEPTHWRITE | SBITS_ATEST_BITS)) |
			SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
		perm = VKBE_TexturePermutations(s->defaulttextures) | PERMUTATION_FOG;
		VKBE_WarmSourcePipeline(p, VKBE_WarmFlags(s, flip), bits, perm, target, true);
	}
}

// Group main, mirror and refraction jobs by material. Otherwise a cold
// driver may spend the entire deadline on one view. Visit shared materials
// first: a generic program holds one cache reference in addition to users.
static void VKBE_WarmVisibleMaterials(unsigned int target, unsigned int flip, qboolean fogged,
	qboolean reflects, unsigned int reflecttarget, qboolean refracts, unsigned int *scanned)
{
	unsigned int group, material, scrollkeys = 0;
#ifdef RTLIGHTS
	const qboolean sunprops = vk.depthclamp && VKBE_WarmExpectsSun();	// P2503
	unsigned int maskkeys = 0;
	if (sunprops && shaderstate.depthonly && shaderstate.depthonly->numpasses)
	{
		// FTESurf Patch 2574: the fallback caster masks RGB, not alpha like the sky mask.
		VKBE_WarmSourcePipeline(shaderstate.depthonly->prog, 0, BE_PipelineBlend(shaderstate.depthonly->passes[0].shaderbits),
			0, PERMUTATION_BEM_DEPTHONLY | PERMUTATION_SUN_DEPTH_CLAMP, false);
#ifdef SKELETALMODELS
		// FTESurf Patch 2940: and bodies, posed on the card, their faces the other way round (VKBE_SourceSunDrawMovers)
		if (vk_gpu_skinning.ival && (vk_source_sun_reuse.ival & 2) && shaderstate.depthonly->prog)
			VKBE_WarmSourcePipeline(shaderstate.depthonly->prog, BE_PipelineFlags(SHADER_CULL_FRONT, SHADER_CULL_FLIP),
				BE_PipelineBlend(shaderstate.depthonly->passes[0].shaderbits), PERMUTATION_SKELETAL, PERMUTATION_BEM_DEPTHONLY | PERMUTATION_SUN_DEPTH_CLAMP, false);
#endif
	}
#endif
	if (vkwarm.count < VK_WARM_JOBS)
	{	// FTESurf Patch 2479: the main view's sky faces too, not only the captures' (first sight of the sky: 6.5 ms)
		program_t *sky = Shader_FindGeneric("vmt/skyface", QR_VULKAN);
		if (sky)
		{
			VKBE_WarmSourcePipeline(sky, 0, SBITS_MISC_FULLRATE, 0, target, false);
			Shader_ReleaseGeneric(sky);
		}
		// ...and the sky's depth mask, which views behind portals and water draw depth-only (7 ms on surf_tendies)
		if ((sky = Shader_FindGeneric("depthonly", QR_VULKAN)) != NULL)
		{
			VKBE_WarmSourcePipeline(sky, BE_PipelineFlags(SHADER_CULL_FRONT, flip),
				SBITS_MISC_FULLRATE | SBITS_MISC_DEPTHWRITE | SBITS_MASK_BITS, 0, target, false);
			Shader_ReleaseGeneric(sky);
		}
	}
	if ((reflects || refracts) && vkwarm.count < VK_WARM_JOBS && Sys_DoubleTime() < vkwarm.deadline)
	{
		const cvar_t *snow = Cvar_FindVar("r_snow");
		if (reflects)
			VKBE_WarmCaptureExtras(reflecttarget, flip ^ SHADER_CULL_FLIP, fogged, !snow || snow->ival);
		if (refracts && vkwarm.count < VK_WARM_JOBS && Sys_DoubleTime() < vkwarm.deadline)
			VKBE_WarmCaptureExtras(0, flip, fogged, !snow || snow->ival);
	}
	for (group = 0; group < 2; group++)
	{
		for (material = 0; material < r_numshaders; material++)
		{
			const shader_t *s = r_shaders[material];
			program_t *p;
			vkwarm_posed = false;
			if (*scanned >= 65536 || vkwarm.count >= VK_WARM_JOBS || Sys_DoubleTime() >= vkwarm.deadline)
				return;
			(*scanned)++;
			if (!s || !s->uses || !s->numpasses)
				continue;
			p = s->prog ? s->prog : s->passes[0].prog;
			if (!p)
			{
				// P2648: prop materials aren't in the world or brush batch lists.
				if (!group && s->wireframe)
					VKBE_WarmProglessMaterial(s, target, flip, fogged);
				continue;
			}
			if ((s->uses > 1 || p->refs > 2) != (group == 0))
				continue;
			// FTESurf Patch 2564: a loaded linked portal draws its face in the scene only.
			// Its view also needs the single-sample sky depth mask, even on a 4x scene.
			if (p && p->stockvkprogram && p->name && !strcmp(p->name, "ftesurf_portal") && s->remapto == s)
			{
				program_t *depth;
				VKBE_WarmSourcePipeline(p, VKBE_WarmFlags(s, flip), BE_PipelineBlend(s->passes[0].shaderbits), 0, target, false);
				if (target && (depth = Shader_FindGeneric("depthonly", QR_VULKAN)) != NULL)
				{
					VKBE_WarmSourcePipeline(depth, BE_PipelineFlags(SHADER_CULL_FRONT, flip),
						SBITS_MISC_FULLRATE | SBITS_MISC_DEPTHWRITE | SBITS_MASK_BITS, 0, 0, false);
					Shader_ReleaseGeneric(depth);
				}
				continue;
			}
			// P2648: use the smoke programs registered by Emit_LoadForMap,
			// not a second copy of the per-class shader parameters.
			if (p->stockvkprogram && p->name && VKBE_SourceSunProgramIs(p->name, "ftesurf_smoke") && s->remapto == s)
			{
				unsigned int bits = SBITS_MISC_FULLRATE |
					SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
				VKBE_WarmSourcePipeline(p, SHADER_POLYGONOFFSET, bits, 0, target, false);
				if (reflects || refracts)
					VKBE_WarmSourcePipeline(p, SHADER_POLYGONOFFSET, bits, 0, 0, false);
				if (reflects && reflecttarget)	// Patch 2813
					VKBE_WarmSourcePipeline(p, SHADER_POLYGONOFFSET, bits, 0, reflecttarget, false);
			}
			// The plain skin at the end of a run uses a different target to the menu.
			if (p->stockvkprogram && p->name && !strcmp(p->name, "defaultskin") &&
				s->remapto == s && !s->wireframe && (s->passes[0].shaderbits & SBITS_MISC_DEPTHWRITE))
			{
				unsigned int bits = SBITS_MISC_FULLRATE |
					SBITS_MISC_DEPTHWRITE | SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ZERO;
				VKBE_WarmSourcePipeline(p, VKBE_WarmFlags(s, flip), bits,
					fogged && !s->materialnofog ? PERMUTATION_FOG : 0, target, false);
			}
			// P2702: the workshop skins, posed as the viewmodel draws them (a map change keeps the one in hand).
			if (p->stockvkprogram && p->name && s->remapto == s && (VKBE_SourceSunProgramIs(p->name, "weapon_catalog") ||
				VKBE_SourceSunProgramIs(p->name, "glove_catalog") || VKBE_SourceSunProgramIs(p->name, "knife_skin")))
			{
				extern cvar_t vk_gpu_skinning;
				VKBE_WarmSourcePipeline(p, VKBE_WarmFlags(s, flip), BE_PipelineBlend(s->passes[0].shaderbits),
					(fogged && !s->materialnofog ? PERMUTATION_FOG : 0) | (vk_gpu_skinning.ival ? PERMUTATION_SKELETAL : 0), target, false);
			}
			// P2574: a scrolling two-layer material can fade without a networked brush.
			// Predict just the main-view key, even when its target bits are zero.
			if (scrollkeys < 4 && p->stockvkprogram && p->name && VKBE_SourceSunProgramIs(p->name, "vmt/twotexture") &&
				(strstr(p->name, "#SCROLL=") || strstr(p->name, "#SCROLL2=")) && !strstr(p->name, "#FRAMES") &&
				s->remapto == s && !s->wireframe && s->defaulttextures)
			{
				unsigned int bits = BE_PipelineBlend(s->passes[0].shaderbits);
				if ((bits & (SBITS_BLEND_BITS | SBITS_MISC_DEPTHWRITE)) == SBITS_MISC_DEPTHWRITE)
				{
					unsigned int fade = (bits & ~(SBITS_MISC_DEPTHWRITE | SBITS_ATEST_BITS)) |
						SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
					// P2637: a fade changes blend/depth state, not the material's fog or textures.
					unsigned int perm = VKBE_TexturePermutations(s->defaulttextures);
					if (fogged && !s->materialnofog)
						perm |= PERMUTATION_FOG;
					if (VKBE_WarmSourcePipeline(p, VKBE_WarmFlags(s, flip), fade, perm, target, true) > 0)
						scrollkeys++;
				}
			}
			vkwarm_posed = vkwarm_posedcount && VKBE_WarmIsPosed(s);
			VKBE_WarmSourceMaterial(s, target, flip, fogged);
#ifdef RTLIGHTS
			// FTESurf Patch 2503: a masked prop's sun caster -- its depth override, depth-clamped, in the sun atlas
			// (canals compiled these in the run, 8 ms each). As VKBE_PassShaderFlags: the material's culling.
			if (sunprops && s->bemoverrides[bemoverride_depthonly] && s->bemoverrides[bemoverride_depthonly]->prog &&
				s->bemoverrides[bemoverride_depthonly]->numpasses)
			{
				const shader_t *o = s->bemoverrides[bemoverride_depthonly];
				const unsigned int keep = SHADER_CULL_FRONT | SHADER_CULL_BACK | SHADER_POLYGONOFFSET;
				const unsigned int flags = (o->flags & ~keep) | (s->flags & keep);
				const unsigned int bits = BE_PipelineBlend(o->passes[0].shaderbits);
				const unsigned int depth = PERMUTATION_BEM_DEPTHONLY | PERMUTATION_SUN_DEPTH_CLAMP;
				VKBE_WarmSourcePipeline(o->prog, BE_PipelineFlags(flags, 0), bits, 0, depth, false);
				// P2574: the back face of a masked sheet can be the first caster seen at sunset.
				if (maskkeys < 4 && (flags & SHADER_CULL_FRONT) && o->prog->name &&
					VKBE_SourceSunProgramIs(o->prog->name, "depthonly") && strstr(o->prog->name, "#ALPHASHADOW") &&
					VKBE_WarmSourcePipeline(o->prog, BE_PipelineFlags(flags, SHADER_CULL_FLIP), bits, 0, depth, false) > 0)
					maskkeys++;
			}
#endif
			// Plain non-baked props can first fade minutes into the run. The
			// spare pass never reaches them when water views fill the queue.
			if (!group && fogged && !s->materialnofog && s->remapto == s && !s->wireframe &&
				s->defaulttextures && p->stockvkprogram && p->name &&
				(!strcmp(p->name, "vmt/vertexlit") || !strcmp(p->name, "vmt/vertexlit#HALFLAMBERT")))
			{
				unsigned int bits = BE_PipelineBlend(s->passes[0].shaderbits);
				if ((bits & (SBITS_BLEND_BITS | SBITS_MISC_DEPTHWRITE)) == SBITS_MISC_DEPTHWRITE)
				{
					unsigned int fade = (bits & ~(SBITS_MISC_DEPTHWRITE | SBITS_ATEST_BITS)) |
						SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA;
					VKBE_WarmSourcePipeline(s->prog ? s->prog : s->passes[0].prog, VKBE_WarmFlags(s, flip),
						fade, VKBE_TexturePermutations(s->defaulttextures) | PERMUTATION_FOG, target, true);
				}
			}
			if (reflects)
				VKBE_WarmSourceMaterial(s, reflecttarget, flip ^ SHADER_CULL_FLIP, fogged);
			if (refracts)
				VKBE_WarmSourceMaterial(s, 0, flip, fogged);
			vkwarm_posed = false;
		}
	}
}

void VKBE_SourceWorldMapActive(void)
{
	extern cvar_t r_mapready_predict, r_dither;
	const model_t *world;
	unsigned int phase, phases = 0, target = 0, flip, scanned = 0, queued = 0, built = 0, failed = 0;
	double start, deadline;
	qboolean gamma, fogged, sun = false, reflects = false, refracts = false;
	qbyte *bmode;
	int mi;
	qboolean fogalt = false;
	unsigned int reflecttarget;
	struct { qboolean fog, sun; unsigned int target, flip; qboolean capture; } order[12];
	unsigned int active;
	int sort;
	const batch_t *b;
	// FTESurf Patch 2479: the last map's helpers stop here, behind the loading card, and their caches merge.
	VKBE_WarmFinish(true);
	VK_PipelineCacheSave();	//FTESurf Patch 2930
	VKBE_LateMapActive();	//FTESurf Patch 2815
	VKBE_StreamSpares();	//FTESurf Patch 2816
	if (!VKBE_CanWarmWorld(cl.worldmodel))
		return;
	// A loading redraw may recreate the swapchain. Never pump inside the batch walk.
	SCR_ShaderPrep("vulkan", 0, 0);
	world = cl.worldmodel;
	if (!VKBE_CanWarmWorld(world))
	{
		SCR_ShaderPrepDone(0);
		return;
	}
	start = Sys_DoubleTime();
	deadline = start + min(r_mapready_predict.value, 10);
#ifdef MULTITHREAD
	if (vk_source_world_warm_late.ival > 0 && vk_source_world_warm_threads.ival > 1)	//FTESurf Patch 2945
		deadline = min(deadline, start + max(0.1, vk_source_world_warm_wait.value));
#endif
	VKBE_WarmFindPosed();	//FTESurf Patch 2487
	for (mi = 0; mi < r_numshaders; mi++)	//FTESurf Patch 3025: before their pipelines are asked for
		if (r_shaders[mi] && r_shaders[mi]->uses && r_shaders[mi]->numpasses)
			VKBE_FullRateUnmipped(&r_shaders[mi]->passes[0], r_shaders[mi]->defaulttextures);
	gamma = r_dither.ival || (V_UseSceneGamma() && (v_gamma.value != 1 || v_contrast.value != 1 ||
		v_contrastboost.value != 1 || v_brightness.value != 0 || v_shadows.value > 0));
	{	//FTESurf Patch 2491: r_hdr_framebuffer draws the scene into the float target too (vk_init.c hdrview)
		extern cvar_t r_hdr_framebuffer;
		gamma |= r_hdr_framebuffer.ival != 0;
	}
	switch (VK_SourceSceneFormat(gamma))
	{
	case RP_FP16:	target |= PERMUTATION_BEM_FP16;		break;
	case RP_RGB10:	target |= PERMUTATION_BEM_RGB10;	break;	//FTESurf Patch 2946
	}
	if (vk.multisamplebits != VK_SAMPLE_COUNT_1_BIT)
		target |= PERMUTATION_BEM_MULTISAMPLE;
	flip = r_xflip.ival ? SHADER_CULL_FLIP : 0;
	// Cheapest and most general first. The spawn's fog and sun are not the
	// route's: bhop_canals spawns fogged in the sun, but its start area is
	// clear and sunless, and fog-first warming left that route compiling.
	// The _propsun variants cost ~3x a plain compile, so they take what is left.
	fogged = cl.fog[FOGTYPE_AIR].density != 0;
	// FTESurf Patch 2479: with the player's vbsp_fog 0 the CSQC clears a fogged spawn moments later (cl_fog.qc
	// Fog_Apply's localcmd), so the run is drawn clear: clear keys first, fog keys only as the alternates.
	// surf_olivia compiled its props' clear keys in the run when the spawn's fog led.
	{
		const cvar_t *mapfog = Cvar_FindVar("vbsp_fog");
		if (fogged && mapfog && !mapfog->value)
		{
			fogged = false;
			fogalt = true;
		}
		// FTESurf Patch 3021: a fog controller that starts off may turn on along the way. Every shader is another one
		// with fog, and each wall's stopped the game when it was first drawn (surf_ambiguous, 80 to 130 ms each).
		else if (!fogged && (!mapfog || mapfog->value) && world->entities_raw && strstr(world->entities_raw, "env_fog_controller"))
			fogalt = true;
	}
#ifdef RTLIGHTS
	sun = VKBE_WarmExpectsSun();
#endif
	// Water's reflection and refraction views draw the same world into their own targets: no FP16, MSAA only
	// on a reflection that matches the scene's samples (BE_GenerateRefraction), culling flipped in the mirror.
	// First sight of water compiled them all at once (Canals 693 ms, 22 pipelines).
	// FTESurf Patch 2999: water built as a brush entity asks for the same views (surf_courtyard: 1.9 s of sun shaders
	// in the frame that first saw it).
	for (mi = 0; mi < MAX_PRECACHE_MODELS; mi++)
	{
		const model_t *m = mi ? cl.model_precache[mi] : world;
		if (!m || (mi && (m == world || m->submodelof != world || m->loadstate != MLS_LOADED)))
			continue;
		for (sort = SHADER_SORT_PORTAL; sort <= SHADER_SORT_BLEND; sort++)
			for (b = m->batches[sort]; b; b = b->next)
				if (b->shader && !(b->shader->flags & SHADER_HASPORTAL))
				{
					reflects |= !!(b->shader->flags & SHADER_HASREFLECT);
					refracts |= !!(b->shader->flags & (SHADER_HASREFRACT | SHADER_HASREFRACTDEPTH));
				}
	}
	// FTESurf Patch 3024: the view behind a portal door is drawn into the same kind of picture as water's refraction. Its
	// walls were built when it was first drawn (surf_kitsune: 76 ms as the run began).
	if (world->entities_raw && strstr(world->entities_raw, "\"linked_portal_door\""))
		refracts = true;
	{
		extern cvar_t r_reflectmultisample;
		reflecttarget = (vk.multisamplebits > VK_SAMPLE_COUNT_1_BIT &&
			(r_reflectmultisample.ival < 0 || r_reflectmultisample.ival == (int)vk.multisamplebits)) ? PERMUTATION_BEM_MULTISAMPLE : 0;
	}
#define VK_WARM_PHASE(f, s, t, fl, c) (order[phases].fog = (f), order[phases].sun = (s), order[phases].target = (t), order[phases].flip = (fl), order[phases++].capture = (c))
	VK_WARM_PHASE(false, false, target, flip, false);
	if (fogged || (!fogalt && vk_source_world_warm.ival > 1))
		VK_WARM_PHASE(true, false, target, flip, false);
	if (refracts)
		VK_WARM_PHASE(fogged, false, 0, flip, true);
	if (reflects)
		VK_WARM_PHASE(fogged, false, reflecttarget, flip ^ SHADER_CULL_FLIP, true);
	if (sun)
		VK_WARM_PHASE(fogged, true, target, flip, false);
	active = phases;
	if (sun && refracts)	//FTESurf Patch 2846: water's views take the sun too, after the props: plain walls stand in until then
		VK_WARM_PHASE(fogged, true, 0, flip, true);
	if (sun && reflects)
		VK_WARM_PHASE(fogged, true, reflecttarget, flip ^ SHADER_CULL_FLIP, true);
	if (fogged || fogalt || vk_source_world_warm.ival > 1)
	{
		if (fogalt)
			VK_WARM_PHASE(true, false, target, flip, false);
		if (refracts)
			VK_WARM_PHASE(!fogged, false, 0, flip, true);
		if (reflects)
			VK_WARM_PHASE(!fogged, false, reflecttarget, flip ^ SHADER_CULL_FLIP, true);
		if (sun)
			VK_WARM_PHASE(!fogged, true, target, flip, false);
	}
#undef VK_WARM_PHASE
	Con_DPrintf("Vulkan world warm: target %x flip %x fog %i sun %i refract %i reflect %i (%x)\n", target, flip, fogged, sun, refracts, reflects, reflecttarget);
	vkwarm.job = BZ_Malloc(sizeof(*vkwarm.job) * VK_WARM_JOBS);
	vkwarm.count = 0;
	memset(vkwarm_hash, 0, sizeof(vkwarm_hash));
	// Brush entities faded or additive in their baselines or the packet just read.
	bmode = BZ_Malloc(MAX_PRECACHE_MODELS);
	if (bmode)
	{
		memset(bmode, 0, MAX_PRECACHE_MODELS);
		for (mi = 0; mi < cl_baselines_count; mi++)
			VKBE_WarmBrushMode(bmode, &cl_baselines[mi]);
		if (cl.currentpackentities)
			for (mi = 0; mi < cl.currentpackentities->num_entities; mi++)
				VKBE_WarmBrushMode(bmode, &cl.currentpackentities->entities[mi]);
	}
	vkwarm.deadline = deadline;
	VKBE_WarmSpeedBlur(target);
	for (phase = 0; phase <= phases; phase++)
	{
		// After the active captures but before their alternate fog keys.
		if (phase == active)
		{
			VKBE_WarmVisibleMaterials(target, flip, fogged, reflects, reflecttarget, refracts, &scanned);
			if (shaderstate.programfixedemu[0] && vkwarm.count < VK_WARM_JOBS && Sys_DoubleTime() < deadline)
			{
				VKBE_WarmWeaponEffects(target, flip, fogged);
				VKBE_WarmWaterTrail(reflects, reflecttarget, refracts);
			}
			VKBE_WarmRampWear(target, flip, fogged, reflects, reflecttarget, refracts);
			if (scanned < 65536)
			{
				VKBE_WarmFire(target, flip, reflects || refracts, reflects ? reflecttarget : 0, world->entities_raw);
				VKBE_WarmSunGlow(target, flip, reflects, reflecttarget, refracts, world->entities_raw);
			}
			if (fogged && scanned < 65536 && vkwarm.count < VK_WARM_JOBS && Sys_DoubleTime() < deadline)
			{
				VKBE_WarmEffectView(target, flip, false);
				if (reflects && vkwarm.count < VK_WARM_JOBS && Sys_DoubleTime() < deadline)
					VKBE_WarmEffectView(reflecttarget, flip ^ SHADER_CULL_FLIP, true);
				if (refracts && vkwarm.count < VK_WARM_JOBS && Sys_DoubleTime() < deadline)
					VKBE_WarmEffectView(0, flip, true);
			}
			queued = vkwarm.count;
		}
		if (phase == phases)
		{
			if (fogged)
			{
				VKBE_WarmPlainFades(target, flip, &scanned);
				queued = vkwarm.count;
			}
			break;
		}
		for (sort = SHADER_SORT_PORTAL; sort <= SHADER_SORT_BLEND; sort++)
		{
			const batch_t *batch;
			for (batch = world->batches[sort]; batch; batch = batch->next)
			{
				if (scanned >= 65536 || queued >= VK_WARM_JOBS || Sys_DoubleTime() >= deadline)
					goto done;
				scanned++;
				queued += VKBE_WarmSourceBatch(batch, order[phase].target, order[phase].flip, order[phase].fog, order[phase].sun, order[phase].capture, false);
				if (!order[phase].sun)
					queued += VKBE_WarmProglessBatch(batch, order[phase].target, order[phase].flip, order[phase].fog);
			}
		}
		// FTESurf Patch 2479: brush entities' own batches after the world's (signs, conveyors, faded walls):
		// surf_tendies compiled five of them in the run, 13-62 ms each, with every world key built.
		for (mi = 1; mi < MAX_PRECACHE_MODELS; mi++)
		{
			const model_t *m = cl.model_precache[mi];
			if (!m || m == world || m->submodelof != world || m->loadstate != MLS_LOADED)
				continue;
			for (sort = SHADER_SORT_PORTAL; sort <= SHADER_SORT_BLEND; sort++)
			{
				const batch_t *batch;
				for (batch = m->batches[sort]; batch; batch = batch->next)
				{
					if (scanned >= 65536 || queued >= VK_WARM_JOBS || Sys_DoubleTime() >= deadline)
						goto done;
					scanned++;
					queued += VKBE_WarmSourceBatch(batch, order[phase].target, order[phase].flip, order[phase].fog, order[phase].sun, order[phase].capture, true);
					if (!order[phase].sun)
					{
						queued += VKBE_WarmBrushVariant(batch, order[phase].target, order[phase].flip, order[phase].fog, order[phase].capture, bmode ? bmode[mi] : 0);
						queued += VKBE_WarmProglessBatch(batch, order[phase].target, order[phase].flip, order[phase].fog);
					}
				}
			}
		}
	}
	// FTESurf Patch 2564: CSQC draws func_lod brushes itself. Neither the baseline nor
	// the incoming packet predicts their alpha. Spend only spare slots on brush fades,
	// after known entity, sun and water keys, and only for the scene and its refraction.
	if (world->entities_raw && strstr(world->entities_raw, "func_lod"))
	{
		unsigned int stop = min(VK_WARM_JOBS, vkwarm.count + 32);
		for (mi = 1; mi < MAX_PRECACHE_MODELS && vkwarm.count < stop; mi++)
		{
			const model_t *m = cl.model_precache[mi];
			if (!m || m == world || m->submodelof != world || m->loadstate != MLS_LOADED || (bmode && bmode[mi]))
				continue;
			for (sort = SHADER_SORT_PORTAL; sort <= SHADER_SORT_BLEND; sort++)
				for (b = m->batches[sort]; b; b = b->next)
				{
					if (scanned >= 65536 || vkwarm.count >= stop || Sys_DoubleTime() >= deadline)
						goto done;
					scanned++;
					queued += VKBE_WarmBrushVariant(b, target, flip, fogged, false, VK_WARM_BMODEL_FADE);
					if (refracts && target && vkwarm.count < stop)
						queued += VKBE_WarmBrushVariant(b, 0, flip, fogged, true, VK_WARM_BMODEL_FADE);
				}
		}
	}

done:
	if (bmode)
		BZ_Free(bmode);
	VKBE_WarmSunLast();
	queued = vkwarm.count;
	VKBE_WarmRunJobs(&built, &failed);	// owns and frees the queue, or leaves it to the helpers
	VKBE_LateMapActive();
	start = Sys_DoubleTime() - start;
	// queued > created + failed: the budget ran out first.
	Con_DPrintf("Vulkan world warm: %u scanned, %u queued, %u created, %u failed, %.2f ms\n", scanned, queued, built, failed, start * 1000);
	SCR_ShaderPrepDone(start);
}

#ifdef RTLIGHTS
static qboolean VKBE_SourceSunOpaque(const batch_t *batch, const shader_t *shader, const program_t *program, unsigned int bits)
{
	const entity_t *ent = batch ? batch->ent : NULL;
	const char *name = program ? program->name : NULL;
	unsigned int blend = bits & SBITS_BLEND_BITS, facts;

	if (!ent || !shader || !name || shader->sort != SHADER_SORT_OPAQUE || shader->numdeforms ||
		(shader->flags & (SHADER_NODRAW | SHADER_SKY | SHADER_BLEND | SHADER_POLYGONOFFSET |
			SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASRIPPLEMAP | SHADER_HASCURRENTRENDER)) ||
		shader->bemoverrides[bemoverride_depthonly] ||
		(batch->flags & (BEF_FORCEADDITIVE | BEF_FORCETRANSPARENT | BEF_FORCENODEPTH | BEF_LINES)) ||
		!(bits & SBITS_MISC_DEPTHWRITE) || (bits & (SBITS_ATEST_BITS | SBITS_MISC_NODEPTHTEST | SBITS_MASK_BITS | SBITS_LINES)) ||
		(blend && blend != (SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ZERO)) ||
		((facts = VKBE_SunNameFacts(program)) & SUNNAME_CUT))
		return false;

	if (ent != &r_worldentity && (ent->flags & (RF_ADDITIVE | RF_TRANSLUCENT | RF_NODEPTHTEST | RF_WEAPONMODEL |
		RF_DEPTHHACK | RF_FIRSTPERSON | RF_EXTERNALMODEL | RF_XFLIP | RF_FPFADE)))
		return false;
	// FTESurf Patch 2568: opaque inline brushes have the world's lightmap but
	// their own model transform (e.g. Canals' func_water_analog slime surface).
	if (ent == &r_worldentity || (ent->model && ent->model->type == mod_brush && ent->model->submodelof))
		return (facts & (SUNNAME_LIGHTMAPPED | SUNNAME_TRANSITION)) != 0;

	return ent->model && ent->model->type == mod_alias && (ent->model->engineflags & MDLF_SOURCEPITCH) &&
		(facts & SUNNAME_VERTEXLIT);
}

/*FTESurf Patch 2845: which surfaces take the live sun and its shadows: as on GL all that these programs draw, with holes,
  see-through and faded ones too. VKBE_SourceSunOpaque stays the rule for what can cast as a solid.*/
static qboolean VKBE_SourceSunReceiver(const batch_t *batch, const shader_t *shader, const program_t *program, unsigned int bits)
{
	const entity_t *ent = batch ? batch->ent : NULL;
	const char *name = program && program->stockvkprogram ? program->name : NULL;
	if (!ent || !shader || !name || shader->numdeforms || (ent->flags & (RF_ADDITIVE | RF_NODEPTHTEST)) ||
		(shader->flags & (SHADER_NODRAW | SHADER_SKY | SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASRIPPLEMAP | SHADER_HASCURRENTRENDER)) ||
		(batch->flags & (BEF_FORCEADDITIVE | BEF_FORCENODEPTH | BEF_LINES)) ||
		(bits & SBITS_DSTBLEND_BITS) == SBITS_DSTBLEND_ONE || VKBE_DrawFact(program, DRAWNAME_ADDITIVE))
		return false;
	if (ent == &r_worldentity || (ent->model && ent->model->type == mod_brush && ent->model->submodelof))
		return VKBE_DrawFact(program, DRAWNAME_SUNWORLD);
	return ent->model && ent->model->type == mod_alias && (ent->model->engineflags & MDLF_SOURCEPITCH) &&
		VKBE_DrawFact(program, DRAWNAME_SUNMODEL) && VKBE_NoShadowRecv(ent) < 0.5f;
}

/*FTESurf Patch 2940: what the live sun's shadows would work out again and again. 1: the variant below is kept with its program: it was
  searched by name, among all of the map's, for every draw that takes the sun. 2: a body keeps its posed corners until its bones change
  (VKBE_SourceSunPoseBody). 4: what the materials' names say, which of a view's surfaces can cast at all, and a prop outside a cell is
  left out before its mesh is made ready.*/
cvar_t vk_source_sun_reuse = CVARD("vk_source_sun_reuse", "7", "Speed-up for live sun shadows on Vulkan: what is not worked out again. Add up: 1 shader lookups, 2 the shape of bodies, 4 which surfaces cast a shadow. 7 all, 0 off.");
static program_t *VKBE_SourceSunFindVariant(const program_t *p);
// The variant of such a program that reads the cascades. The caller releases it.
static program_t *VKBE_SourceSunVariant(program_t *p)
{
	if (!(vk_source_sun_reuse.ival & 1))
		return VKBE_SourceSunFindVariant(p);
	if (p->sunvariantepoch != shader_genericepoch)
	{
		p->sunvariant = VKBE_SourceSunFindVariant(p);
		p->sunvariantepoch = shader_genericepoch;
		return p->sunvariant;
	}
	if (p->sunvariant)
		p->sunvariant->refs++;
	return p->sunvariant;
}
static program_t *VKBE_SourceSunFindVariant(const program_t *p)
{
	static const char *const families[] = {"vmt/lightmapped", "vmt/transition", "vmt/vertexlit", "defaultwall"};
	char name[512];
	int i;
	for (i = 0; i < countof(families); i++)
		if (VKBE_SourceSunProgramIs(p->name, families[i]))
		{
			const char *suffix = p->name + strlen(families[i]);
			if (strlen(suffix) >= sizeof(name) - sizeof("vmt/lightmapped_propsun") + 1)
				return NULL;
			Q_snprintfz(name, sizeof(name), "%s_propsun%s", families[i], suffix);
			return Shader_FindGeneric(name, QR_VULKAN);
		}
	return NULL;
}
#endif

// Match the compatibility GL programless Source path. In particular,
// translucent brush passes need fog before blending, without changing alpha.
static qboolean VKBE_ProglessFog(unsigned int shaderflags)
{
	extern cvar_t r_fog_progless, r_fog_linear;
	return shaderstate.mode == BEM_STANDARD && !(shaderstate.forcebeflags & BEF_FORCENODEPTH) &&
		!(r_refdef.flags & RDF_NOWORLDMODEL) && cl.worldmodel &&
		(cl.worldmodel->engineflags & MDLF_SOURCEBSP) && r_fog_progless.ival &&
		!shaderstate.curshader->materialnofog && !(shaderflags & SHADER_SKY) &&
		r_refdef.globalfog.alpha >= 1 && (r_fog_linear.ival || !r_refdef.globalfog.depthbias);
}

static qboolean VKBE_ArrayTextureReady(texid_t tex)
{
	return TEXLOADED(tex) && tex->vkimage && tex->vkimage->type == PTI_2D_ARRAY &&
		tex->vkimage->view != VK_NULL_HANDLE && tex->vkimage->sampler != VK_NULL_HANDLE;
}

static qboolean VKBE_RefractArrayReady(texid_t tex)
{
	return VKBE_ArrayTextureReady(tex) && tex->vkimage->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

static qboolean VKBE_RefractCaptureRect(const shaderpass_t *pass, vec4_t rect)
{
	const struct vk_rendertarg *targ = vk.rendertarg;
	const pxrect_t *px = &r_refdef.pxrect;
	texid_t tex = *VKBE_CurrentRenderSlot();

	// Zero extent keeps the original UVs for an authored base map and a full-target view.
	Vector4Set(rect, 0, 0, 0, 0);
	if (pass->texgen != T_GEN_CURRENTRENDER || r_refdef.recurse)
		return true;	// nested panes sample the full primary copy in normalized UVs
	// The copy/share path runs before program setup. Don't remap a placeholder.
	if (!targ || !TEXLOADED(tex) || !tex->vkimage || !tex->vkimage->view ||
			tex->vkimage->width != targ->width || tex->vkimage->height != targ->height ||
			px->x < 0 || px->y < 0 || px->width <= 0 || px->height <= 0 ||
			(unsigned int)px->x > targ->width || (unsigned int)px->width > targ->width - px->x ||
			(unsigned int)px->y > targ->height || (unsigned int)px->height > targ->height - px->y)
		return false;
	if (px->x || px->y || (unsigned int)px->width != targ->width || (unsigned int)px->height != targ->height)
		Vector4Set(rect, px->x, px->y, px->width, px->height);
	return true;
}

#ifdef SKELETALMODELS
/*FTESurf Patch 2487: GPU skinning (GL's P1047 on Vulkan). A program whose blob lists SKELETAL reads v_bone, v_weight and a
  bone block whatever it draws: a posed draw binds the model's own bone streams and this draw's pose; anything else binds a
  stand-in the SKELETAL-off pipeline reads one constant entry of (instance rate, stride 0) and never uses.*/
static const VkDescriptorBufferInfo *vk_bonessent;	//FTESurf Patch 2940: the next draw's bones, there already
static void VKBE_BindBones(qboolean posed)
{
	VkBuffer buffers[2];
	VkDeviceSize offsets[2];
	const vbo_t *vbo = shaderstate.batchvbo;
	if (posed && vbo && vbo->bones && vbo->numbones && vbo->numbones <= VK_MAX_GPU_BONES &&
		vbo->bonenums.vk.buff && vbo->boneweights.vk.buff)
	{
		const size_t bytes = vbo->numbones * sizeof(float) * 12;
		buffers[0] = vbo->bonenums.vk.buff;
		offsets[0] = vbo->bonenums.vk.offs;
		buffers[1] = vbo->boneweights.vk.buff;
		offsets[1] = vbo->boneweights.vk.offs;
		if (vk_bonessent)
			shaderstate.ubo_bones = *vk_bonessent;
		else
		{
			memcpy(VKBE_AllocateStreamingSpace(DB_UBO, VKBE_UniformSpan(bytes), &shaderstate.ubo_bones.buffer, &shaderstate.ubo_bones.offset),
				vbo->bones, bytes);
			shaderstate.ubo_bones.range = bytes;
		}
	}
	else
	{
		buffers[0] = buffers[1] = shaderstate.staticbuf;
		offsets[0] = offsets[1] = 0;
		shaderstate.ubo_bones = shaderstate.ubo_entity;	// any live uniform: SKELETAL off never reads it
	}
	if (vk_draw_reuse.ival && vk_bound.bonesknown && vk_bound.bones[0] == buffers[0] && vk_bound.bones[1] == buffers[1] &&
		vk_bound.bonesoffset[0] == offsets[0] && vk_bound.bonesoffset[1] == offsets[1])
		return;	//FTESurf Patch 2951
	memcpy(vk_bound.bones, buffers, sizeof(vk_bound.bones));
	memcpy(vk_bound.bonesoffset, offsets, sizeof(vk_bound.bonesoffset));
	vk_bound.bonesknown = true;
	vkCmdBindVertexBuffers(vk.rendertarg->cbuf, VK_BUFF_BONENUMS, 2, buffers, offsets);
}
#endif

/*FTESurf Patch 2702: the workshop skins' live cvars (GL reads them as uniforms; as pipeline constants every kit change would
  rebuild pipelines). They replace the light block, which a lit-by-entity program never reads, so no other draw pays for them.
  Read per draw, as GL does: the CSQC sets them between a menu preview and the viewmodel. Order: kitblock in
  shaders/vulkan/weapon_catalog.glsl and glove_catalog.glsl.*/
static qboolean VKBE_KitUniforms(const program_t *p, VkDescriptorBufferInfo *info)
{
	static const char *const weapon[] = {"cl_wkit_state", "cl_wkit_opts3", "cl_wkit_opts4", "cl_wkit_place",
		"cl_wkit_col0", "cl_wkit_col1", "cl_wkit_col2", "cl_wkit_col3"};
	static const char *const editor[] = {"cl_wshop_x", "cl_wshop_y", "cl_wshop_rotation", "cl_wshop_scale", "cl_wshop_tint"};
	static const char *const glove[] = {"cl_gkit_state", "cl_gkit_opts3", "cl_gkit_opts4", "cl_gkit_opts5", "cl_gkit_opts6",
		"cl_gkit_opts7", "cl_gkit_place", "cl_gkit_col0", "cl_gkit_col1", "cl_gkit_col2", "cl_gkit_col3", "cl_gkit_col4",
		"cl_gkit_col5", "cl_gkit_col6", "cl_gkit_col7"};
	const char *const *names;
	vec4_t block[15];
	unsigned int i, count;
	size_t bytes;
	const cvar_t *var;
	if (!p->stockvkprogram || !p->name || (p->name[0] != 'w' && p->name[0] != 'g'))
		return false;
	if (VKBE_SourceSunProgramIs(p->name, "weapon_catalog"))
		names = weapon, count = countof(weapon);
	else if (VKBE_SourceSunProgramIs(p->name, "glove_catalog"))
		names = glove, count = countof(glove);
	else
		return false;
	memset(block, 0, sizeof(block));
	for (i = 0; i < count; i++)
		if ((var = Cvar_FindVar(names[i])) != NULL)
			VectorCopy(var->vec4, block[i]);
	if (names == weapon)
	{
		for (i = 0; i < countof(editor); i++)
			block[count + i/4][i&3] = (var = Cvar_FindVar(editor[i])) ? var->value : (i == 3);
		count += 2;
	}
	bytes = count * sizeof(block[0]);
	memcpy(VKBE_AllocateStreamingSpace(DB_UBO, VKBE_UniformSpan(bytes), &info->buffer, &info->offset), block, bytes);
	info->range = bytes;
	return true;
}

//tints: the material whose numbers a shared program takes (P2760)
#if defined(RTLIGHTS) && defined(GLQUAKE)
static qboolean VKBE_LampFalloff(const dlight_t *dl, float *o);	//FTESurf Patch 2201
static batch_t **vk_crep_world;	// (set round Sh_DrawLights, below)
#include "vk_rt_lamps.h"	//FTESurf Patch 2762
#endif

static qboolean BE_TrySetupMeshProgram(program_t *p, const shader_t *tints, shaderpass_t *pass, unsigned int shaderbits, unsigned int idxcount, unsigned int vertexpermu, qboolean optional)
{
	int perm = 0;
	unsigned int bits;
	qboolean refract;
	vec4_t refractrect;
	texid_t animatedtex = NULL, animatednormal = NULL;
#ifdef RTLIGHTS
	struct vk_source_sun_view *sun = vk_source_sun_view;
	program_t *unlitsun = NULL;	// P2845: what a model or decal draws with while its sun variant is being built
#endif
	if (!p)
		return false;

	// Legacy path for a program not resolved at parse-time. Only a usable array
	// can select this sampler variant; otherwise the base shader discards.
	if (VKBE_DrawFact(p, DRAWNAME_FRAMES))
	{
		texid_t frames = SelectPassTexture(pass);
		char name[512];
		program_t *variant = NULL;
		if (VKBE_ArrayTextureReady(frames) && strlen(p->name) < sizeof(name) - 6)
		{
			Q_snprintfz(name, sizeof(name), "vmt/twotextureframes%s", p->name + 14);
			variant = Shader_FindGeneric(name, QR_VULKAN);
		}
		if (variant)
		{
			p = variant;
			Shader_ReleaseGeneric(variant);
		}
	}

	// FTESurf Patch 2490: #SCREEN water over a multisampled view's depth copy reads it with the _ms variant (depth:2DMS).
	vk_screendepth.msbound = false;
	if (VKBE_DrawFact(p, DRAWNAME_SCREEN) && VKBE_ScreenWaterCopied() && vk_screendepth.ms)
	{
		const char *args = strchr(p->name, '#');
		char name[512];
		program_t *variant = NULL;
		if (strlen(p->name) < sizeof(name) - 4)
		{
			Q_snprintfz(name, sizeof(name), "%.*s_ms%s", (int)(args - p->name), p->name, args);
			variant = Shader_FindGeneric(name, QR_VULKAN);
		}
		if (variant)
		{
			p = variant;
			vk_screendepth.msbound = true;
			Shader_ReleaseGeneric(variant);
		}
	}

	// Both alias paths must avoid writing a missing descriptor or a 2D fallback.
	if (VKBE_DrawFact(p, DRAWNAME_ARRAY) && !VKBE_ArrayTextureReady(SelectPassTexture(pass)))
		return false;

#ifdef RTLIGHTS
	if (sun && shaderstate.mode == BEM_STANDARD && !shaderstate.shadowpass && p->name && shaderstate.curbatch &&
		shaderstate.curbatch->ent == shaderstate.curentity && !(shaderstate.curentity->flags & RF_NOSHADOWRECV))
	{
		bits = VKBE_ApplyShaderBits(pass->shaderbits);
		if (sun->program)
		{
			if (!r_refdef.recurse && VKBE_SourceSunOpaque(shaderstate.curbatch, shaderstate.curshader, p, bits))
				p = sun->program;
			else
				sun = NULL;
		}
		else
		{
			program_t *variant = VKBE_SourceSunReceiver(shaderstate.curbatch, shaderstate.curshader, p, bits) ? VKBE_SourceSunVariant(p) : NULL;
			if (variant)
			{
				if (variant->supportedpermutations == p->supportedpermutations && (shaderstate.watercapture ||
					r_refdef.rt_destcolour[0].texname[0] ||	// P2999: the first knockout's replay stopped the game 0.8 s
					(shaderstate.curshader->flags & SHADER_POLYGONOFFSET) || (shaderstate.flags & BEF_DECALDEPTH) ||	// P3015: a decal, 0.15 s
					(shaderstate.curentity->model && shaderstate.curentity->model->type == mod_alias)))
					unlitsun = p;
				p = variant;
				Shader_ReleaseGeneric(variant);
			}
			else
				sun = NULL;
		}
	}
	else
		sun = NULL;
#endif

	// The stock flipbook always samples explicit slot 0 as a 2D array, even for
	// unlit/additive variants. The ordinary black fallback has a 2D view.
	if (p->stockvkprogram && VKBE_DrawFact(p, DRAWNAME_ANIMATED))
	{
		animatedtex = SelectPassTexture(pass);
		if (!VKBE_ArrayTextureReady(animatedtex) || animatedtex->vkimage->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
			return false;
	}

	refract = VKBE_DrawFact(p, DRAWNAME_REFRACT);
	if (refract && !VKBE_RefractCaptureRect(pass, refractrect))
		return false;
	// RefractAnim's second sampler is a 2D array, never the 2D black fallback.
	if (refract && p->stockvkprogram && VKBE_DrawFact(p, DRAWNAME_REFRACTANIM))
	{
		if (p->numsamplers < 2 || pass->numMergedPasses < 2)
			return false;
		animatednormal = SelectPassTexture(pass+1);
		if (!VKBE_RefractArrayReady(animatednormal))
			return false;
	}

	perm |= VKBE_TexturePermutations(shaderstate.curtexnums);
	// P2211: Source $nofog sets materialnofog even when the program has FOG.
	if (r_refdef.globalfog.density && !shaderstate.curshader->materialnofog &&
		((p != shaderstate.programfixedemu[0] && p != shaderstate.programfixedemu[1]) || VKBE_ProglessFog(shaderbits)))
		perm |= PERMUTATION_FOG;
//	if (r_glsl_offsetmapping.ival && TEXLOADED(shaderstate.curtexnums->bump))
//		perm |= PERMUTATION_OFFSET;
	// GL's VC: the draw bound the entity's own bake as the colours (VKBE_EntityBake). Rides in vertexpermu so a
	// deferred replay keeps it, but it selects the program's permutation, not the vertex format.
	perm |= vertexpermu & PERMUTATION_VC;
	vertexpermu &= ~PERMUTATION_VC;
	perm &= p->supportedpermutations;

	{
		extern cvar_t r_alphacoverage, r_linearblend;
		VKBE_FullRateUnmipped(pass, shaderstate.curtexnums);
		bits = VKBE_ApplyShaderBits(pass->shaderbits);
		if (refract)
			bits = VKBE_PaneBits(p, bits);
		//FTESurf Patch 2191: the material pass's own blend, as GLBE_LinearBlend reads pass->shaderbits: an entity
		//faded by renderamt (BEF_FORCETRANSPARENT, bhop_eazy's glass walls) blends in display values on GL.
		if (p->sourcelinearblend && r_linearblend.ival && shaderstate.mode == BEM_STANDARD &&
			!shaderstate.shadowpass && !(shaderstate.forcebeflags & BEF_FORCENODEPTH) &&
			(pass->shaderbits & SBITS_BLEND_BITS) == (SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA))
			perm |= PERMUTATION_SOURCE_LINEAR_BLEND;
		if (p->sourcecutoutcoverage && r_alphacoverage.ival && shaderstate.mode == BEM_STANDARD &&
			!shaderstate.shadowpass && !(shaderstate.flags & BEF_FORCENODEPTH) &&
			(shaderstate.modepermutation & PERMUTATION_BEM_MULTISAMPLE) && !(bits & SBITS_BLEND_BITS))
			perm |= PERMUTATION_SOURCE_CUTOUT_COVERAGE;
#ifdef RTLIGHTS
		if (unlitsun && !VKBE_SunPipelineReady(p, shaderbits, bits, perm | vertexpermu))
		{
			p = unlitsun;
			sun = NULL;
		}
#endif
#ifdef VK_KHR_ray_query
		// Preserve the original pass, its MS depth sampler and Source sun variant.
		if (p->materialquery) return false; // private siblings are never standalone materials
		if (vmr.ready && p->stockvkprogram && shaderstate.mode == BEM_STANDARD && !shaderstate.shadowpass &&
			shaderstate.curentity == &r_worldentity && !r_refdef.recurse && !r_secondaryview && !vid.vr &&
			!(r_refdef.flags & RDF_NOWORLDMODEL) && !r_refdef.insideportal && !r_refdef.capturekind && VMR_Current() &&
			r_raytrace.ival > 0 && r_raytrace_strength.value > 0 && p->name)
		{
			static const char *families[] = {"vmt/water","vmt/water_ms","vmt/wateranim","vmt/wateranim_ms",
				"vmt/unlitreflect","vmt/lmreflect","vmt/lightmapped","vmt/transition","vmt/lightmapped_propsun","vmt/transition_propsun"};
			int f;
			for (f=0; f<countof(families); ++f)
			{
				char name[1024];
				program_t *variant;
				if (!VKBE_SourceSunProgramIs(p->name,families[f])) continue;
				if (f>=6 && !(perm & PERMUTATION_REFLECTCUBEMASK)) break;
				if (strlen(p->name)+sizeof("_mrq") > sizeof(name)) break;
				Q_snprintfz(name,sizeof(name),"%s_mrq%s",families[f],p->name+strlen(families[f]));
				variant = Shader_FindGeneric(name, QR_VULKAN);
				if (!variant) break;
				if (variant->stockvkprogram && variant->materialquery && variant->defaulttextures == p->defaulttextures &&
					variant->numsamplers == p->numsamplers && variant->supportedpermutations == p->supportedpermutations)
				{
					BE_BindPipeline(variant,shaderbits,bits,perm|vertexpermu,true);
					if (shaderstate.rc.activepipeline)
					{
						p = variant;
						if (!(vmr.logged & (1u<<f)))
						{
							vmr.logged |= 1u<<f;
							Con_DPrintf("Vulkan material rays: bound %s_mrq\n",families[f]);
						}
					}
				}
				Shader_ReleaseGeneric(variant);
				break;
			}
		}
#endif
		if (!p->materialquery)
			BE_BindPipeline(p, shaderbits, bits, perm | vertexpermu, optional);
	}
	if (!shaderstate.rc.activepipeline)
		return false;	//err, something bad happened.
#ifdef SKELETALMODELS
	if (p->supportedpermutations & PERMUTATION_SKELETAL)
		VKBE_BindBones((vertexpermu & PERMUTATION_SKELETAL) != 0);
#endif

	//most gpus will have a fairly low descriptor set limit of 4 (this is the minimum required)
	//that isn't enough for all our textures, so we need to make stuff up as required.
	{
		VkDescriptorSet set = shaderstate.rc.descriptorsets[0] = vk.khr_push_descriptor?VK_NULL_HANDLE:VKBE_TempDescriptorSet(p->desclayout);
		VkWriteDescriptorSet descs[VK_DRAW_DESCRIPTORS], *desc = descs;
#ifdef VK_KHR_acceleration_structure
		VkWriteDescriptorSetAccelerationStructureKHR descas;
#endif
		VkDescriptorImageInfo imgs[MAX_TMUS], *img = imgs;
		VkDescriptorBufferInfo kit;	//FTESurf Patch 2702
		unsigned int i;
		texid_t t;
		if (!vk.khr_push_descriptor && !set)
			return false;
		//why do I keep wanting to write 'desk'? its quite annoying.

		//light / scene
		BE_SetupUBODescriptor(set, descs, desc++, &shaderstate.ubo_entity);
#ifdef RTLIGHTS
		BE_SetupUBODescriptor(set, descs, desc++, sun ? &sun->uniform : VKBE_KitUniforms(p, &kit) ? &kit : &shaderstate.ubo_light);
#else
		BE_SetupUBODescriptor(set, descs, desc++, VKBE_KitUniforms(p, &kit) ? &kit : &shaderstate.ubo_light);
#endif
#ifdef VK_KHR_acceleration_structure
#ifdef VK_KHR_ray_query
		if (p->materialquery)
		{
			if (!vmr.ready || !vmr.scene.tlas) return false;
			BE_SetupAccelerationDescriptor(set, descs, desc++, &descas);
			descas.pAccelerationStructures = &vmr.scene.tlas;
		}
#endif
		if (p->rayquery && !p->materialquery)	//an alternative to shadowmaps...
		{
			shaderstate.needtlas = true;
			if (!shaderstate.tlas)
				return false;	//nope... maybe next frame
			BE_SetupAccelerationDescriptor(set, descs, desc++, &descas);
		}
#endif
		if (p->defaulttextures & (1u<<S_SHADOWMAP))
			BE_SetupTextureDescriptor(shaderstate.currentshadowmap, r_whiteimage, set, descs, desc++, img++);
		if (p->defaulttextures & (1u<<S_PROJECTIONMAP))
			BE_SetupTextureDescriptor(shaderstate.curdlight?shaderstate.curdlight->cubetexture:r_nulltex, r_whitecubeimage, set, descs, desc++, img++);

		//material
		if (p->defaulttextures & (1u<<S_DIFFUSE))
			BE_SetupTextureDescriptor(shaderstate.curtexnums->base, r_blackimage, set, descs, desc++, img++);
		if (p->defaulttextures & (1u<<S_NORMALMAP))
			BE_SetupTextureDescriptor(shaderstate.curtexnums->bump, missing_texture_normal, set, descs, desc++, img++);
		if (p->defaulttextures & (1u<<S_SPECULAR))
			BE_SetupTextureDescriptor(shaderstate.curtexnums->specular, missing_texture_gloss, set, descs, desc++, img++);
		if (p->defaulttextures & (1u<<S_UPPERMAP))
			BE_SetupTextureDescriptor(shaderstate.curtexnums->upperoverlay, r_blackimage, set, descs, desc++, img++);
		if (p->defaulttextures & (1u<<S_LOWERMAP))
			BE_SetupTextureDescriptor(shaderstate.curtexnums->loweroverlay, r_blackimage, set, descs, desc++, img++);
		if (p->defaulttextures & (1u<<S_FULLBRIGHT))
			BE_SetupTextureDescriptor(shaderstate.curtexnums->fullbright, r_blackimage, set, descs, desc++, img++);
		if (p->defaulttextures & (1u<<S_PALETTED))
			BE_SetupTextureDescriptor(shaderstate.curtexnums->paletted, r_blackimage, set, descs, desc++, img++);
		if (p->defaulttextures & (1u<<S_REFLECTCUBE))
		{
			//FTESurf Patch 268 B: same sentinel skip as SelectPassTexture above, and
			//this is the site that matters -- a GLSL program samples s_reflectcube
			//through this descriptor, not through the fixed-function pass path.  The
			//two arms below already prefer the batch's baked cubemap, so excluding
			//the sentinel here is the whole fix.  No sentinel (or r_envcubemap_tex
			//NULL, which TEXLOADED already excludes) leaves this line as it was.
			if (shaderstate.curtexnums && TEXLOADED(shaderstate.curtexnums->reflectcube) && shaderstate.curtexnums->reflectcube != r_envcubemap_tex)
				t = shaderstate.curtexnums->reflectcube;
			else if (shaderstate.curbatch->envmap)
				t = shaderstate.curbatch->envmap;
			else
				t = r_blackcubeimage;	//FIXME
			BE_SetupTextureDescriptor(BE_CubeOrBlack(t), r_blackcubeimage, set, descs, desc++, img++);
		}
		if (p->defaulttextures & (1u<<S_REFLECTMASK))
			BE_SetupTextureDescriptor(shaderstate.curtexnums->reflectmask, r_whiteimage, set, descs, desc++, img++);
		if (p->defaulttextures & (1u<<S_DISPLACEMENT))
			BE_SetupTextureDescriptor(shaderstate.curtexnums->displacement, r_whiteimage, set, descs, desc++, img++);
		if (p->defaulttextures & (1u<<S_OCCLUSION))
			BE_SetupTextureDescriptor(shaderstate.curtexnums->occlusion, r_whiteimage, set, descs, desc++, img++);
		if (p->defaulttextures & (1u<<S_TRANSMISSION))
			BE_SetupTextureDescriptor(shaderstate.curtexnums->transmission, r_whiteimage, set, descs, desc++, img++);
		if (p->defaulttextures & (1u<<S_THICKNESS))
			BE_SetupTextureDescriptor(shaderstate.curtexnums->thickness, r_whiteimage, set, descs, desc++, img++);

		//batch
		if (p->defaulttextures & (1u<<S_LIGHTMAP0))
		{
			unsigned int lmi = shaderstate.curbatch->lightmap[0];
			BE_SetupTextureDescriptor((lmi<numlightmaps)?lightmap[lmi]->lightmap_texture:NULL, r_whiteimage, set, descs, desc++, img++);
		}
		if (p->defaulttextures & (1u<<S_DELUXEMAP0))
		{
			texid_t delux = NULL;
			unsigned int lmi = shaderstate.curbatch->lightmap[0];
			if (lmi<numlightmaps && lightmap[lmi]->hasdeluxe)
				delux = lightmap[lmi+1]->lightmap_texture;
			BE_SetupTextureDescriptor(delux, r_whiteimage, set, descs, desc++, img++);
		}
#if MAXRLIGHTMAPS > 1
		if (p->defaulttextures & ((1u<<S_LIGHTMAP1)|(1u<<S_LIGHTMAP2)|(1u<<S_LIGHTMAP3)))
		{
			int lmi = shaderstate.curbatch->lightmap[1];
			BE_SetupTextureDescriptor((lmi<numlightmaps)?lightmap[lmi]->lightmap_texture:NULL, r_whiteimage, set, descs, desc++, img++);
			lmi = shaderstate.curbatch->lightmap[2];
			BE_SetupTextureDescriptor((lmi<numlightmaps)?lightmap[lmi]->lightmap_texture:NULL, r_whiteimage, set, descs, desc++, img++);
			lmi = shaderstate.curbatch->lightmap[3];
			BE_SetupTextureDescriptor((lmi<numlightmaps)?lightmap[lmi]->lightmap_texture:NULL, r_whiteimage, set, descs, desc++, img++);
		}
		if (p->defaulttextures & ((1u<<S_DELUXEMAP1)|(1u<<S_DELUXEMAP2)|(1u<<S_DELUXEMAP3)))
		{
			int lmi = shaderstate.curbatch->lightmap[1];
			if (lmi<numlightmaps && lightmap[lmi]->hasdeluxe)
			{
				BE_SetupTextureDescriptor((lmi+1<numlightmaps)?lightmap[lmi+1]->lightmap_texture:NULL, r_whiteimage, set, descs, desc++, img++);
				lmi = shaderstate.curbatch->lightmap[2];
				BE_SetupTextureDescriptor((lmi+1<numlightmaps)?lightmap[lmi+1]->lightmap_texture:NULL, r_whiteimage, set, descs, desc++, img++);
				lmi = shaderstate.curbatch->lightmap[3];
				BE_SetupTextureDescriptor((lmi+1<numlightmaps)?lightmap[lmi+1]->lightmap_texture:NULL, r_whiteimage, set, descs, desc++, img++);
			}
			else
			{
				BE_SetupTextureDescriptor(NULL, r_whiteimage, set, descs, desc++, img++);
				BE_SetupTextureDescriptor(NULL, r_whiteimage, set, descs, desc++, img++);
				BE_SetupTextureDescriptor(NULL, r_whiteimage, set, descs, desc++, img++);
			}
		}
#endif
		if (p->defaulttextures & (1u<<S_SUNVIS))
		{
			unsigned int page = shaderstate.curbatch ? shaderstate.curbatch->lightmap[0] : -1u;
			texid_t tex = page < numlightmaps && lightmap[page] ? lightmap[page]->sunvis_texture : NULL;
			// The shader adds (1 - page). No page must add no sun.
			BE_SetupTextureDescriptor(tex, r_whiteimage, set, descs, desc++, img++);
		}

		//shader / pass
#ifdef RTLIGHTS
		if (sun)
			BE_SetupTextureDescriptor(sun->atlas, NULL, set, descs, desc++, img++);
		else
#endif
			for (i = 0; i < p->numsamplers; i++)
				BE_SetupTextureDescriptor(i == 0 && animatedtex ? animatedtex :
					i == 1 && animatednormal ? animatednormal : SelectPassTexture(pass+i),
					r_blackimage, set, descs, desc++, img++);

		if (VKBE_DrawFact(p, DRAWNAME_RIGID))
		{
			BE_SetupUBODescriptor(set, descs, desc, &vk_rigid_bake);
			(desc++)->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		}
#ifdef SKELETALMODELS
		else if (p->supportedpermutations & PERMUTATION_SKELETAL)
			BE_SetupUBODescriptor(set, descs, desc++, &shaderstate.ubo_bones);	//FTESurf Patch 2487 (VKBE_BindBones)
#endif
		if (!set)
			BE_PushDescriptors(p, desc-descs, descs);
		else
			vkUpdateDescriptorSets(vk.device, desc-descs, descs, 0, NULL);
	}
	if (!vk.khr_push_descriptor)
		vkCmdBindDescriptorSets(vk.rendertarg->cbuf, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, 0, countof(shaderstate.rc.descriptorsets), shaderstate.rc.descriptorsets, 0, NULL);

#ifdef VK_KHR_ray_query
	if (p->materialquery)
	{
		vec4_t settings = {bound(0,r_raytrace_strength.value,2), r_raytrace.ival,
			(1<<bound(0,gl_overbright.ival,2))*shaderstate.identitylighting, r_raytrace_vk_debug.ival > 0};
		vkCmdBindDescriptorSets(vk.rendertarg->cbuf,VK_PIPELINE_BIND_POINT_GRAPHICS,p->layout,1,1,&vk.frame->rayset,0,NULL);
		vkCmdPushConstants(vk.rendertarg->cbuf,p->layout,VK_SHADER_STAGE_FRAGMENT_BIT,0,sizeof(settings),settings);
	}
#endif
	if (refract)
		vkCmdPushConstants(vk.rendertarg->cbuf, p->layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(refractrect), refractrect);
#if defined(RTLIGHTS) && defined(GLQUAKE)
	if (p == vk_lamps.prog)
		vkCmdPushConstants(vk.rendertarg->cbuf, p->layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(vk_lamps.push), &vk_lamps.push);	//FTESurf Patch 2762
#endif
	if (p->vktints)
		vkCmdPushConstants(vk.rendertarg->cbuf, p->layout, VK_SHADER_STAGE_FRAGMENT_BIT, sizeof(vec4_t), sizeof(tints->tints), tints->tints);

	RQuantAdd(RQUANT_PRIMITIVEINDICIES, idxcount);
	RQuantAdd(RQUANT_DRAWS, 1);
	if (vk_scene_census && shaderstate.mode == BEM_STANDARD && shaderstate.curbatch &&
		!(r_refdef.flags & RDF_NOWORLDMODEL) && !(shaderstate.forcebeflags & BEF_FORCENODEPTH))
	{
		extern int r_skyroomlevel;
		unsigned int view = !r_refdef.recurse ? 0 : r_refdef.recurse == r_skyroomlevel ? 1 : 2;
		unsigned int group = shaderstate.curbatch->ent == &r_worldentity ? 0 :
			shaderstate.curbatch->buildmeshes == R_GAlias_DrawBatch ? 1 : 2;
		const batch_t *batch = shaderstate.curbatch;
		const vbo_t *vbo = shaderstate.batchvbo;
		const unsigned int serial = ++vk_prop_run_serial;
		vk_draw_counts[view][group].draws++;
		vk_draw_counts[view][group].indices += idxcount;
		if (!vk_rigid_replaying && group == 1 && batch->ent->model && (batch->ent->model->engineflags & MDLF_SOURCEPITCH))
		{
			const qboolean blended = (bits & SBITS_BLEND_BITS) &&
				(bits & SBITS_BLEND_BITS) != (SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ZERO);
			const qboolean depthwrite = !blended && (bits & SBITS_MISC_DEPTHWRITE) && !(bits & SBITS_MISC_NODEPTHTEST);
			const mesh_t *m = shaderstate.meshlist[0];
			const qboolean rigid = vbo && !vbo->numbones && shaderstate.nummeshes == 1 && !m->numbones;
			vk_prop_runs[view].rigid += rigid;
			vk_prop_runs[view].blended += blended;
			vk_prop_runs[view].depthwrite += depthwrite;
			vk_prop_runs[view].streamed += vbo == NULL;
			if (rigid && depthwrite && p->name && !strncmp(p->name, "vmt/vertexlit", 13) &&
				!p->numsamplers && !p->rayquery && !(bits & SBITS_MASK_BITS) &&
				!(shaderbits & (SHADER_HASCURRENTRENDER | SHADER_HASREFLECT | SHADER_HASREFRACT)) &&
				batch->ent == shaderstate.curentity && vk_census_list)
			{
				vk_prop_run_key_t key;
				memset(&key, 0, sizeof(key));
				key.pipeline = shaderstate.rc.activepipeline;
				key.list = vk_census_list;
				key.model = batch->ent->model;
				key.skin = shaderstate.curtexnums;
				key.envmap = batch->envmap;
				key.fog = batch->fog;
				key.coord = vbo->coord.vk.buff;
				key.coordoffset = vbo->coord.vk.offs;
				key.indices = vbo->indicies.vk.buff;
				key.indexoffset = vbo->indicies.vk.offs;
				key.texcoord = vbo->texcoord.vk.buff;
				key.texcoordoffset = vbo->texcoord.vk.offs;
				key.normals = vbo->normals.vk.buff;
				key.normaloffset = vbo->normals.vk.offs;
				key.firstvertex = m->vbofirstvert;
				key.firstindex = m->vbofirstelement;
				key.indexcount = idxcount;
				key.colourformat = vertexpermu | (m->colors4f_array[0] ? 1u : 0u);
				key.flags = bits;
				vk_prop_runs[view].eligible++;
				vk_prop_runs[view].baked += !!m->colors4b_array || !!m->colors4f_array[0];
				if (vk_prop_runs[view].serial == serial - 1 && !memcmp(&key, &vk_prop_runs[view].last, sizeof(key)))
					vk_prop_runs[view].repeat++;
				memcpy(&vk_prop_runs[view].last, &key, sizeof(key));
				vk_prop_runs[view].serial = serial;
			}
		}
	}

	return true;
}

// The pipeline declares each basis input even if a material does not need
// tangents. Some VBOs (e.g. unlit Coast props) have no tangent streams.
static void BE_BindFallbackBasis(unsigned int attr, unsigned int vertcount, VkBuffer *buffer, VkDeviceSize *offset)
{
	const unsigned int axis = attr - VK_BUFF_NORM;
	if (vertcount <= VK_FALLBACK_VERTICES)
	{
		*buffer = shaderstate.staticbuf;
		*offset = (sizeof(vec4_t) + axis * sizeof(vec3_t)) * VK_FALLBACK_VERTICES;
	}
	else
	{
		vec3_t *dst = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(*dst), buffer, offset);
		unsigned int i;
		for (i = 0; i < vertcount; ++i)
			VectorSet(dst[i], axis == 0, axis == 1, axis == 2);
	}
}

// Source Water puts its program on a pass, where the generic fallback streams
// are not its tangent frame. A merged dynamic pass can have multiple meshes.
static void BE_BindWaterBasis(unsigned int vertcount, VkBuffer *buffers, VkDeviceSize *offsets)
{
	unsigned int attr;
	for (attr = VK_BUFF_NORM; attr <= VK_BUFF_TDIR; ++attr)
	{
		const unsigned int basis = attr - VK_BUFF_NORM;
		if (shaderstate.batchvbo)
		{
			const vboarray_t *stream = basis == 0 ? &shaderstate.batchvbo->normals :
				basis == 1 ? &shaderstate.batchvbo->svector : &shaderstate.batchvbo->tvector;
			if (stream->vk.buff)
			{
				buffers[attr] = stream->vk.buff;
				offsets[attr] = stream->vk.offs;
			}
		}
		else
		{
			unsigned int i;
			vec3_t *dst = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(*dst), &buffers[attr], &offsets[attr]);
			for (i = 0; i < shaderstate.nummeshes; ++i)
			{
				const mesh_t *m = shaderstate.meshlist[i];
				const vec3_t *src = basis == 0 ? m->normals_array :
					basis == 1 ? m->snormals_array : m->tnormals_array;
				if (src)
					memcpy(dst, src, m->numvertexes * sizeof(*dst));
				else
				{
					unsigned int v;
					for (v = 0; v < m->numvertexes; ++v)
						VectorSet(dst[v], basis == 0, basis == 1, basis == 2);
				}
				dst += m->numvertexes;
			}
		}
	}
}

static qboolean BE_SetupMeshProgram(program_t *p, const shader_t *tints, shaderpass_t *pass, unsigned int shaderbits, unsigned int idxcount, unsigned int vertexpermu)
{
	return BE_TrySetupMeshProgram(p, tints, pass, shaderbits, idxcount, vertexpermu, false);
}

// As GL (GL_CullFace, BE_PolyOffset): light and depth passes keep the material's culling and polygon offset.
static unsigned int VKBE_PassShaderFlags(const shader_t *pass, const shader_t *material)
{
	const unsigned int keep = SHADER_CULL_FRONT | SHADER_CULL_BACK | SHADER_POLYGONOFFSET;
	return (pass->flags & ~keep) | (material->flags & keep);
}

#ifdef RTLIGHTS
static qboolean VKBE_LampFalloff(const dlight_t *dl, float *o);	//FTESurf Patch 2201
#include "vk_source_light_groups.h"
#endif

#ifdef RTLIGHTS
/*FTESurf Patch 2184: GL's GLBE_FillUnlit (P2171). A Strata specular-only light (LFLAG_SOURCE_RT, no ambient or diffuse) never
  lights a material drawn with no GLSL program (vmt UnlitGeneric's flat colours, for one).*/
static qboolean VKBE_FillUnlit(const shader_t *sh, const dlight_t *dl)
{
	int i;
	if (!sh || !dl || !(dl->flags & LFLAG_SOURCE_RT) || dl->lightcolourscales[0] || dl->lightcolourscales[1])
		return false;
	if (sh->remapto)
		sh = sh->remapto;
	if (sh->prog)
		return false;
	for (i = 0; i < sh->numpasses; i++)
		if (sh->passes[i].prog)
			return false;
	return sh->numpasses > 0;
}

#endif

#ifdef SKELETALMODELS
/*FTESurf Patch 2487: a mesh handed GPU bones (its builder saw a SKELETAL material) drawn by a pass whose program cannot
  pose it -- no program, a per-pass program, an override such as sourcealphadepth, an old disk override -- or as arrays
  (deforms, SHADER_NEEDSARRAYS): pose a copy here, as com_mesh.c's Alias_TransformVerticies_VNST, and stream it.*/
static struct
{
	mesh_t *meshes, **list;
	unsigned int maxmeshes, maxverts;
	vecV_t *xyz;
	vec3_t *basis;	// normals, s and t: three runs of maxverts
} vkcpuskin;

#include "../common/pose_rigid.h"
static void VKBE_PoseVertices(const mesh_t *m, vecV_t *xyz, vec3_t *norm, vec3_t *sdir, vec3_t *tdir)
{
	int i, j, k;
	float mat[12];
#ifdef FTE_POSE_SIMD
	if (r_pose_simd.ival && m->numvertexes > 0 && sizeof(vecV_t) == 4*sizeof(float) &&
		((!norm && !sdir && !tdir) || (norm && sdir && tdir)))
	{
		Pose_Transform(m->bones, m->numvertexes, m->bonenums[0], m->boneweights[0], m->xyz_array[0], xyz[0],
			norm ? m->normals_array[0] : NULL, (float *)norm,
			sdir ? m->snormals_array[0] : NULL, (float *)sdir,
			tdir ? m->tnormals_array[0] : NULL, (float *)tdir);
		return;
	}
#endif
	for (i = 0; i < m->numvertexes; ++i)
	{
		const boneidx_t *b = m->bonenums[i];
		const float *w = m->boneweights[i];
		const float *matrix = m->bones + 12*b[0];
		const float *v = m->xyz_array[i];
		if (w[1])
		{
			for (j = 0; j < 12; ++j)
				mat[j] = w[0] * matrix[j];
			for (k = 1; k < 4 && w[k]; ++k)
			{
				const float *other = m->bones + 12*b[k];
				for (j = 0; j < 12; ++j)
					mat[j] += w[k] * other[j];
			}
			matrix = mat;
		}
		xyz[i][0] = v[0] * matrix[0] + v[1] * matrix[1] + v[2] * matrix[ 2] + matrix[ 3];
		xyz[i][1] = v[0] * matrix[4] + v[1] * matrix[5] + v[2] * matrix[ 6] + matrix[ 7];
		xyz[i][2] = v[0] * matrix[8] + v[1] * matrix[9] + v[2] * matrix[10] + matrix[11];
#define VKBE_POSE_DIR(out, in) if (out) { const float *d = in[i]; \
			out[i][0] = d[0] * matrix[0] + d[1] * matrix[1] + d[2] * matrix[ 2]; \
			out[i][1] = d[0] * matrix[4] + d[1] * matrix[5] + d[2] * matrix[ 6]; \
			out[i][2] = d[0] * matrix[8] + d[1] * matrix[9] + d[2] * matrix[10]; }
		VKBE_POSE_DIR(norm, m->normals_array)
		VKBE_POSE_DIR(sdir, m->snormals_array)
		VKBE_POSE_DIR(tdir, m->tnormals_array)
#undef VKBE_POSE_DIR
	}
}

// vk_skinstats: posed draws on each path since the last call, and what sent draws to the CPU.
static unsigned int vk_skin_gpu, vk_skin_cpu;
static struct {const char *name; unsigned int draws;} vk_skin_why[8];
void VKBE_SkinStats_f(void)
{
	unsigned int i;
	Con_Printf("vk_skinstats: %u posed on the GPU, %u on the CPU (vk_gpu_skinning %i)\n", vk_skin_gpu, vk_skin_cpu, vk_gpu_skinning.ival);
	for (i = 0; i < countof(vk_skin_why) && vk_skin_why[i].name; ++i)
		Con_Printf("  cpu: %u draws by %s\n", vk_skin_why[i].draws, vk_skin_why[i].name);
	vk_skin_gpu = vk_skin_cpu = 0;
	memset(vk_skin_why, 0, sizeof(vk_skin_why));
}
static void VKBE_SkinWhy(const shader_t *altshader)
{
	const char *name = altshader->prog ? altshader->prog->name :
		(altshader->numpasses && altshader->passes[0].prog) ? altshader->passes[0].prog->name : altshader->name;
	unsigned int i;
	++vk_skin_cpu;
	for (i = 0; i < countof(vk_skin_why); ++i)
	{
		if (!vk_skin_why[i].name)
			vk_skin_why[i].name = name;
		if (vk_skin_why[i].name == name)
		{
			++vk_skin_why[i].draws;
			return;
		}
	}
}

static void VKBE_SkinOnCPU(void)
{
	unsigned int mno, total = 0, at = 0;
	for (mno = 0; mno < shaderstate.nummeshes; ++mno)
		total += shaderstate.meshlist[mno]->numvertexes;
	if (shaderstate.nummeshes > vkcpuskin.maxmeshes)
	{
		vkcpuskin.maxmeshes = shaderstate.nummeshes;
		vkcpuskin.meshes = BZ_Realloc(vkcpuskin.meshes, sizeof(*vkcpuskin.meshes) * vkcpuskin.maxmeshes);
		vkcpuskin.list = BZ_Realloc(vkcpuskin.list, sizeof(*vkcpuskin.list) * vkcpuskin.maxmeshes);
	}
	if (total > vkcpuskin.maxverts)
	{
		vkcpuskin.maxverts = total + 1024;
		vkcpuskin.xyz = BZ_Realloc(vkcpuskin.xyz, sizeof(*vkcpuskin.xyz) * vkcpuskin.maxverts);
		vkcpuskin.basis = BZ_Realloc(vkcpuskin.basis, sizeof(*vkcpuskin.basis) * vkcpuskin.maxverts * 3);
	}
	for (mno = 0; mno < shaderstate.nummeshes; ++mno)
	{
		const mesh_t *m = shaderstate.meshlist[mno];
		mesh_t *o = &vkcpuskin.meshes[mno];
		*o = *m;
		vkcpuskin.list[mno] = o;
		if (m->numbones && m->bones && m->bonenums && m->boneweights && m->xyz_array)
		{
			vec3_t *n = vkcpuskin.basis + at, *sd = n + vkcpuskin.maxverts, *td = sd + vkcpuskin.maxverts;
			VKBE_PoseVertices(m, vkcpuskin.xyz + at, m->normals_array ? n : NULL, m->snormals_array ? sd : NULL,
				m->tnormals_array ? td : NULL);
			o->xyz_array = vkcpuskin.xyz + at;
			o->xyz2_array = NULL;
			o->normals_array = m->normals_array ? n : NULL;
			o->snormals_array = m->snormals_array ? sd : NULL;
			o->tnormals_array = m->tnormals_array ? td : NULL;
			o->bones = NULL;
			o->numbones = 0;
			o->bonenums = NULL;
			o->boneweights = NULL;
		}
		at += m->numvertexes;
	}
	shaderstate.meshlist = vkcpuskin.list;
	shaderstate.batchvbo = NULL;
}

// As gl_alias.c R_GAlias_ShaderSkeletal: the shader's program, else every pass's (a Source material's are per pass).
static qboolean VKBE_ShaderPoses(const shader_t *s)
{
	int i;
	if (s->prog)
		return (s->prog->supportedpermutations & PERMUTATION_SKELETAL) != 0;
	if (!s->numpasses)
		return false;
	for (i = 0; i < s->numpasses; i += max(1, s->passes[i].numMergedPasses))
		if (!s->passes[i].prog || !(s->passes[i].prog->supportedpermutations & PERMUTATION_SKELETAL))
			return false;
	return true;
}

// The model's own buffers and this pass's program pose the mesh: one mesh, its bone streams resident, no CPU arrays.
static qboolean VKBE_SkinOnGPU(const shader_t *altshader)
{
	const mesh_t *m = shaderstate.meshlist[0];
	const vbo_t *vbo = shaderstate.batchvbo;
	return shaderstate.nummeshes == 1 && m->numbones && !m->xyz2_array && vbo && vbo->bones && vbo->numbones &&
		vbo->numbones <= VK_MAX_GPU_BONES && vbo->coord.vk.buff && vbo->bonenums.vk.buff && vbo->boneweights.vk.buff &&
		VKBE_ShaderPoses(altshader) && !(altshader->flags & SHADER_NEEDSARRAYS) && !shaderstate.curshader->numdeforms;
}
#endif

static void BE_DrawMeshChain_Body(void);
static void BE_DrawMeshChain_Internal(void)
{	//FTESurf Patch 2487: the body may swap in CPU-posed copies (VKBE_SkinOnCPU); every caller's batch comes back as it was
	mesh_t **meshlist = shaderstate.meshlist;
	vbo_t *vbo = shaderstate.batchvbo;
	unsigned int nummeshes = shaderstate.nummeshes;
	BE_DrawMeshChain_Body();
	shaderstate.meshlist = meshlist;
	shaderstate.batchvbo = vbo;
	shaderstate.nummeshes = nummeshes;
}

static void BE_DrawMeshChain_Body(void)
{
	shader_t *altshader;
	unsigned int shaderflags;
	unsigned int vertcount, idxcount, idxfirst;
	mesh_t *m;
	qboolean vblends;	//software
	qboolean vkskin = false;	//FTESurf Patch 2487: posed on the GPU
//	void *map;
//	int i;
	unsigned int mno;
	unsigned int passno;
	//extern cvar_t r_polygonoffset_submodel_factor;
//	float pushdepth;
//	float pushfactor;

	//I wasn't going to do this... but gah.
	VkBuffer vertexbuffers[VK_BUFF_MAX];
	VkDeviceSize vertexoffsets[VK_BUFF_MAX];

	altshader = shaderstate.curshader;
	switch (shaderstate.mode)
	{
	case BEM_LIGHT:
#ifdef RTLIGHTS
		if (VKBE_FillUnlit(shaderstate.curshader, shaderstate.curdlight))
			return;	//FTESurf Patch 2184
#endif
		// As GL: the surface's own light program first (lit sprites' NOBUMP, rtsmoke's VERTEXCOLOURS, MASK, TESS).
		// Ray query has no per-surface variants; a programless override falls back to the stock light.
		altshader = (shaderstate.curlmode & LSHADER_RAYQUERY) ? NULL : shaderstate.curshader->bemoverrides[shaderstate.curlmode];
		if (!altshader || !altshader->prog)
			altshader = shaderstate.active_rtlight ? shaderstate.active_rtlight : shaderstate.shader_rtlight[shaderstate.curlmode];
		break;
	case BEM_DEPTHONLY:
		altshader = shaderstate.curshader->bemoverrides[bemoverride_depthonly];
		if (!altshader)
			altshader = shaderstate.depthonly;
		break;
	case BEM_CREPUSCULAR:	// as gl_backend.c: sky through crepuscular_sky, everything else black
		// A depth-hacked viewmodel would land at the wrong place in the mask.
		if (shaderstate.curentity && (shaderstate.curentity->flags & RF_DEPTHHACK))
			return;
		altshader = shaderstate.curshader->bemoverrides[bemoverride_crepuscular];
		if (!altshader && (shaderstate.curshader->flags & SHADER_SKY))
			altshader = shaderstate.crepsky;
		if (!altshader)
			altshader = shaderstate.crepopaque;
		break;
	case BEM_WIREFRAME:
		altshader = R_RegisterShader("wireframe", SUF_NONE,	//as gl_backend.c's BEM_WIREFRAME
			"{\n"
				"program wireframe\n"
				"{\n"
					"nodepthtest\n"
				"}\n"
			"}\n"
			);
		break;
	default:
	case BEM_STANDARD:
		altshader = shaderstate.curshader;
		break;
	}
	if (!altshader)
		return;
	shaderflags = (shaderstate.mode == BEM_LIGHT || shaderstate.mode == BEM_DEPTHONLY) ?
		VKBE_PassShaderFlags(altshader, shaderstate.curshader) : altshader->flags;

#ifdef RTLIGHTS
	if (vk_source_groups.receivers && ((altshader->flags & SHADER_HASCURRENTRENDER) ||
		!altshader->prog || (VKBE_ApplyShaderBits(altshader->passes[0].shaderbits) &
		(SBITS_BLEND_BITS | SBITS_MISC_DEPTHWRITE)) != (SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ONE)))
		VKBE_SourceLightBarrier();
#endif
	if (shaderstate.forcebeflags & BEF_FORCENODEPTH)
	{
		RQuantAdd(RQUANT_2DBATCHES, 1);
	}
	else if (shaderstate.curentity == &r_worldentity)
	{
		RQuantAdd(RQUANT_WORLDBATCHES, 1);
	}
	else
	{
		RQuantAdd(RQUANT_ENTBATCHES, 1);
	}

	if (r_refdef.recurse && r_refdef.recurse == r_skyroomlevel && ((altshader->flags & SHADER_HASCURRENTRENDER) || VKBE_ScreenWater(altshader)))
		vk_skymask_glass = cl.worldmodel;
	if (r_refdef.recurse && (altshader->flags & SHADER_HASCURRENTRENDER))
	{
		// Only the known VMT pane ABI can safely consume a full image or black.
		const program_t *p;
		if (!altshader->numpasses || altshader->passes[0].texgen != T_GEN_CURRENTRENDER)
			return;
		p = altshader->prog ? altshader->prog : altshader->passes[0].prog;
		if (shaderstate.mode != BEM_STANDARD || shaderstate.shadowpass || !p || !p->stockvkprogram ||
			!VKBE_IsRefractProgram(p->name) || (!altshader->prog && altshader->passes[0].numMergedPasses != altshader->numpasses))
			return;
		if (vk_scene_census)
		{
			if (VKBE_NestedRefractTexture() == r_blackimage)
				vk_nested_black++;
			else
				vk_nested_refract++;
		}
	}
	else if (VKBE_ScreenWater(altshader))
	{	// FTESurf Patch 2490: one colour and depth copy per view, taken by its first screen-water batch
		if (!VKBE_ScreenWaterCopied() && !T_Gen_CurrentRender(true))
			return;
	}
	else if (altshader->flags & SHADER_HASCURRENTRENDER)
	{
		qboolean flat = VKBE_FlatRefractPane(altshader);
		if (!(flat && vk.rendertarg == vkbe_flatcopytarget && TEXLOADED(*VKBE_CurrentRenderSlot()) && !(shaderstate.curbatch->flags & BEF_FRESHCOPY)))	//Patch 2856
		{
			if (!T_Gen_CurrentRender(false))
				return; // Don't sample a stale copy from another view.
			if (flat)
				vkbe_flatcopytarget = vk.rendertarg;
		}
	}

#ifdef SKELETALMODELS
	vkskin = VKBE_SkinOnGPU(altshader);
	if (vkskin)
		++vk_skin_gpu;
	else if (shaderstate.meshlist[0]->numbones)
	{
		VKBE_SkinWhy(altshader);
		VKBE_SkinOnCPU();
	}
#endif
	//if this flag is set, then we have to generate our own arrays. to avoid processing extra verticies this may require that we re-pack the verts
	if (shaderstate.meshlist[0]->xyz2_array)// && !altshader->prog)
	{
		vblends = true;
		shaderstate.batchvbo = NULL;
	}
	else
	{
		vblends = false;
		if (altshader->flags & SHADER_NEEDSARRAYS)
			shaderstate.batchvbo = NULL;
		else if (shaderstate.curshader->numdeforms)
			shaderstate.batchvbo = NULL;
	}

	/*index buffers are common to all passes*/
	if (shaderstate.batchvbo)
	{
		/*however, we still want to try to avoid discontinuities, because that would otherwise be more draw calls. we can have gaps in verts though*/
		if (shaderstate.nummeshes == 1)
		{
			m = shaderstate.meshlist[0];

			VKBE_BindIndex(shaderstate.batchvbo->indicies.vk.buff, shaderstate.batchvbo->indicies.vk.offs);
			idxfirst = m->vbofirstelement;

			vertcount = m->vbofirstvert + m->numvertexes;
			idxcount = m->numindexes;
		}
		else
		{
			VkBuffer buf = shaderstate.batchvbo->indicies.vk.buff;
			VkDeviceSize offset = shaderstate.batchvbo->indicies.vk.offs;
			qboolean contiguous = shaderstate.curbatch && shaderstate.curbatch->ent == &r_worldentity;
			vertcount = shaderstate.batchvbo->vertcount;
			idxfirst = shaderstate.meshlist[0]->vbofirstelement;
			for (mno = 0, idxcount = 0; mno < shaderstate.nummeshes; mno++)
			{
				m = shaderstate.meshlist[mno];
				if (m->vbofirstelement != idxfirst + idxcount)
					contiguous = false;
				idxcount += m->numindexes;
			}
			// Native world VBO indices already include the same base vertex.
			// PVS gaps or reordered ranges must still use the packed list.
			if (!contiguous || idxfirst > shaderstate.batchvbo->indexcount ||
				idxcount > shaderstate.batchvbo->indexcount - idxfirst)
			{
				const batch_t *batch = shaderstate.curbatch;
				if (!cl.worldmodel || cl.worldmodel->fromgame != fg_new || !batch || batch->ent != &r_worldentity ||
					batch->buildmeshes || !batch->user.bmodel.sortsequence || batch->vbo != shaderstate.batchvbo ||
					!BE_ReuseWorldIndices(batch, shaderstate.batchvbo, shaderstate.meshlist, shaderstate.nummeshes, idxcount, &buf, &offset))
				{
					index_t *map = VKBE_AllocateStreamingSpace(DB_EBO, idxcount * sizeof(*map), &buf, &offset);
					BE_PackWorldIndices(map, shaderstate.meshlist, shaderstate.nummeshes);
				}
				idxfirst = 0;
			}
			VKBE_BindIndex(buf, offset);
		}
	}
	else
	{	/*we're going to be using dynamic array stuff here, so generate an index array list that has no vertex gaps*/
		index_t *fte_restrict map;
		VkBuffer buf;
		unsigned int i;
		VkDeviceSize offset;
		for (mno = 0, vertcount = 0, idxcount = 0; mno < shaderstate.nummeshes; mno++)
		{
			m = shaderstate.meshlist[mno];
			vertcount += m->numvertexes;
			idxcount += m->numindexes;
		}

		map = VKBE_AllocateStreamingSpace(DB_EBO, idxcount * sizeof(*map), &buf, &offset);
		for (mno = 0, vertcount = 0; mno < shaderstate.nummeshes; mno++)
		{
			m = shaderstate.meshlist[mno];
			if (!vertcount)
				memcpy(map, m->indexes, sizeof(index_t)*m->numindexes);
			else
			{
				for (i = 0; i < m->numindexes; i++)
					map[i] = m->indexes[i]+vertcount;
			}
			map += m->numindexes;
			vertcount += m->numvertexes;
		}
		VKBE_BindIndex(buf, offset);
		idxfirst = 0;
	}

	/*vertex buffers are common to all passes*/
	if (shaderstate.batchvbo && !vblends)
	{
		vertexbuffers[VK_BUFF_POS] = shaderstate.batchvbo->coord.vk.buff;
		vertexoffsets[VK_BUFF_POS] = shaderstate.batchvbo->coord.vk.offs;
	}
	else
	{
		vecV_t *fte_restrict map;
		const mesh_t *m;
		unsigned int mno;
		unsigned int i;

		map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(vecV_t), &vertexbuffers[VK_BUFF_POS], &vertexoffsets[VK_BUFF_POS]);
		
		if (vblends)
		{
			for (mno = 0; mno < shaderstate.nummeshes; mno++)
			{
				const mesh_t *m = shaderstate.meshlist[mno];
				vecV_t *ov = shaderstate.curshader->numdeforms?tmpbuf:map;
				vecV_t *iv1 = m->xyz_array;
				vecV_t *iv2 = m->xyz2_array;
				float w1 = m->xyz_blendw[0];
				float w2 = m->xyz_blendw[1];
				for (i = 0; i < m->numvertexes; i++)
				{
					ov[i][0] = iv1[i][0]*w1 + iv2[i][0]*w2;
					ov[i][1] = iv1[i][1]*w1 + iv2[i][1]*w2;
					ov[i][2] = iv1[i][2]*w1 + iv2[i][2]*w2;
				}
				if (shaderstate.curshader->numdeforms)
				{
					for (i = 0; i < shaderstate.curshader->numdeforms-1; i++)
						deformgen(&shaderstate.curshader->deforms[i], m->numvertexes, tmpbuf, tmpbuf, m);
					deformgen(&shaderstate.curshader->deforms[i], m->numvertexes, tmpbuf, map, m);
				}
				map += m->numvertexes;
			}
		}
		else if (shaderstate.curshader->numdeforms > 1)
		{	//horrible code, because multiple deforms would otherwise READ from the gpu memory
			for (mno = 0; mno < shaderstate.nummeshes; mno++)
			{
				m = shaderstate.meshlist[mno];
				deformgen(&shaderstate.curshader->deforms[0], m->numvertexes, m->xyz_array, tmpbuf, m);
				for (i = 1; i < shaderstate.curshader->numdeforms-1; i++)
					deformgen(&shaderstate.curshader->deforms[i], m->numvertexes, tmpbuf, tmpbuf, m);
				deformgen(&shaderstate.curshader->deforms[i], m->numvertexes, tmpbuf, map, m);
				map += m->numvertexes;
			}
		}
		else
		{
			for (mno = 0; mno < shaderstate.nummeshes; mno++)
			{
				m = shaderstate.meshlist[mno];
				deformgen(&shaderstate.curshader->deforms[0], m->numvertexes, m->xyz_array, map, m);
				map += m->numvertexes;
			}
		}
	}

	if (altshader->prog)
	{
		unsigned int vertexpermu = 0;
		if (shaderstate.batchvbo)
		{
			vertexbuffers[VK_BUFF_COL] = shaderstate.batchvbo->colours[0].vk.buff;
			vertexoffsets[VK_BUFF_COL] = shaderstate.batchvbo->colours[0].vk.offs;
			vertexbuffers[VK_BUFF_TC]  = shaderstate.batchvbo->texcoord.vk.buff;
			vertexoffsets[VK_BUFF_TC]  = shaderstate.batchvbo->texcoord.vk.offs;
			vertexbuffers[VK_BUFF_LMTC]= shaderstate.batchvbo->lmcoord[0].vk.buff;
			vertexoffsets[VK_BUFF_LMTC]= shaderstate.batchvbo->lmcoord[0].vk.offs;

			vertexbuffers[VK_BUFF_NORM]= shaderstate.batchvbo->normals.vk.buff;
			vertexoffsets[VK_BUFF_NORM]= shaderstate.batchvbo->normals.vk.offs;
			vertexbuffers[VK_BUFF_SDIR]= shaderstate.batchvbo->svector.vk.buff;
			vertexoffsets[VK_BUFF_SDIR]= shaderstate.batchvbo->svector.vk.offs;
			vertexbuffers[VK_BUFF_TDIR]= shaderstate.batchvbo->tvector.vk.buff;
			vertexoffsets[VK_BUFF_TDIR]= shaderstate.batchvbo->tvector.vk.offs;
			for (mno = VK_BUFF_NORM; mno <= VK_BUFF_TDIR; ++mno)
				if (!vertexbuffers[mno])
					BE_BindFallbackBasis(mno, vertcount, &vertexbuffers[mno], &vertexoffsets[mno]);

			if (!vertexbuffers[VK_BUFF_COL])
				BE_BindWhiteColours(vertcount, &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]);
			if (!vertexbuffers[VK_BUFF_LMTC])
			{
				vertexbuffers[VK_BUFF_LMTC] = vertexbuffers[VK_BUFF_TC];
				vertexoffsets[VK_BUFF_LMTC] = vertexoffsets[VK_BUFF_TC];
			}
		}
		else
		{
			const mesh_t *m;
			unsigned int mno;

			if (shaderstate.meshlist[0]->normals_array[0])
			{
				vec3_t *fte_restrict map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(vec3_t), &vertexbuffers[VK_BUFF_NORM], &vertexoffsets[VK_BUFF_NORM]);
				for (mno = 0; mno < shaderstate.nummeshes; mno++)
				{
					m = shaderstate.meshlist[mno];
					memcpy(map, m->normals_array[0], sizeof(vec3_t)*m->numvertexes);
					map += m->numvertexes;
				}
			}
			else
			{
				BE_BindFallbackBasis(VK_BUFF_NORM, vertcount, &vertexbuffers[VK_BUFF_NORM], &vertexoffsets[VK_BUFF_NORM]);
			}

			if (shaderstate.meshlist[0]->snormals_array[0])
			{
				vec3_t *fte_restrict map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(vec3_t), &vertexbuffers[VK_BUFF_SDIR], &vertexoffsets[VK_BUFF_SDIR]);
				for (mno = 0; mno < shaderstate.nummeshes; mno++)
				{
					m = shaderstate.meshlist[mno];
					memcpy(map, m->snormals_array[0], sizeof(vec3_t)*m->numvertexes);
					map += m->numvertexes;
				}
			}
			else
			{
				BE_BindFallbackBasis(VK_BUFF_SDIR, vertcount, &vertexbuffers[VK_BUFF_SDIR], &vertexoffsets[VK_BUFF_SDIR]);
			}

			if (shaderstate.meshlist[0]->tnormals_array[0])
			{
				vec3_t *fte_restrict map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(vec3_t), &vertexbuffers[VK_BUFF_TDIR], &vertexoffsets[VK_BUFF_TDIR]);
				for (mno = 0; mno < shaderstate.nummeshes; mno++)
				{
					m = shaderstate.meshlist[mno];
					memcpy(map, m->tnormals_array[0], sizeof(vec3_t)*m->numvertexes);
					map += m->numvertexes;
				}
			}
			else
			{
				BE_BindFallbackBasis(VK_BUFF_TDIR, vertcount, &vertexbuffers[VK_BUFF_TDIR], &vertexoffsets[VK_BUFF_TDIR]);
			}

			if (shaderstate.meshlist[0]->colors4f_array[0])
			{
				vec4_t *fte_restrict map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(vec4_t), &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]);
				for (mno = 0; mno < shaderstate.nummeshes; mno++)
				{
					m = shaderstate.meshlist[mno];
					memcpy(map, m->colors4f_array[0], sizeof(vec4_t)*m->numvertexes);
					map += m->numvertexes;
				}
			}
			else if (shaderstate.meshlist[0]->colors4b_array)
			{
				// Preserve the original RGBA8 values. Vertex fetch performs the
				// same normalization without four CPU conversions per vertex.
				byte_vec4_t *fte_restrict map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(*map), &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]);
				for (mno = 0; mno < shaderstate.nummeshes; mno++)
				{
					m = shaderstate.meshlist[mno];
					memcpy(map, m->colors4b_array, m->numvertexes * sizeof(*map));
					map += m->numvertexes;
				}
				vertexpermu = PERMUTATION_VERTEX_COLOUR_UNORM8;
			}
			else
				BE_BindWhiteColours(vertcount, &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]);

			if (shaderstate.meshlist[0]->lmst_array[0])
			{
				vec2_t *fte_restrict map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(vec2_t), &vertexbuffers[VK_BUFF_TC], &vertexoffsets[VK_BUFF_TC]);
				vec2_t *fte_restrict lmmap = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(vec2_t), &vertexbuffers[VK_BUFF_LMTC], &vertexoffsets[VK_BUFF_LMTC]);
				for (mno = 0; mno < shaderstate.nummeshes; mno++)
				{
					m = shaderstate.meshlist[mno];
					memcpy(map, m->st_array, sizeof(vec2_t)*m->numvertexes);
					memcpy(lmmap, m->lmst_array[0], sizeof(vec2_t)*m->numvertexes);
					map += m->numvertexes;
					lmmap += m->numvertexes;
				}
			}
			else
			{
				vec2_t *fte_restrict map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(vec2_t), &vertexbuffers[VK_BUFF_TC], &vertexoffsets[VK_BUFF_TC]);
				for (mno = 0; mno < shaderstate.nummeshes; mno++)
				{
					m = shaderstate.meshlist[mno];
					memcpy(map, m->st_array, sizeof(*m->st_array)*m->numvertexes);
					map += m->numvertexes;
				}
				
				vertexbuffers[VK_BUFF_LMTC] = vertexbuffers[VK_BUFF_TC];
				vertexoffsets[VK_BUFF_LMTC] = vertexoffsets[VK_BUFF_TC];
			}
		}
		// The entity's bake as the colours, for a program that reads it (vertexlit's VC). A VBO's own colours are not
		// it, so bind it for a zero-based draw of the one mesh; the streamed arrays above already are it.
		if (altshader->prog->supportedpermutations & PERMUTATION_VC)
		{
			const mesh_t *bm = shaderstate.meshlist[0];
			int bake = VKBE_EntityBake();
			if (bake && shaderstate.batchvbo && !bm->vbofirstvert)
			{
				if (bake == 1)
				{
					if (!VKBE_BindPropColours(shaderstate.curbatch->ent, bm, &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]))
						memcpy(VKBE_AllocateStreamingSpace(DB_VBO, bm->numvertexes * sizeof(*bm->colors4b_array), &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]),
							bm->colors4b_array, bm->numvertexes * sizeof(*bm->colors4b_array));
					vertexpermu |= PERMUTATION_VERTEX_COLOUR_UNORM8;
				}
				else
					memcpy(VKBE_AllocateStreamingSpace(DB_VBO, bm->numvertexes * sizeof(vec4_t), &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]),
						bm->colors4f_array[0], bm->numvertexes * sizeof(vec4_t));
				vertexpermu |= PERMUTATION_VC;
			}
			else if (bake && !shaderstate.batchvbo)
				vertexpermu |= PERMUTATION_VC;
		}

#ifdef RTLIGHTS
		const qboolean source_receiver = vk_source_groups.entitylight && vk_source_groups.eligible &&
			VKBE_SourceLightReceiver(altshader);
		// P2487: a posed draw is not deferred: its pose is uploaded at bind time from the builder's scratch.
		if (source_receiver && !vkskin && VKBE_DeferSourceLight(altshader, idxcount, idxfirst, vertcount, vertexpermu, vertexbuffers, vertexoffsets))
			return;
#endif
		if (vkskin)
			vertexpermu |= PERMUTATION_SKELETAL;
		VKBE_BindVertex(vertexbuffers, vertexoffsets);
		if (BE_SetupMeshProgram(altshader->prog, altshader, altshader->passes, shaderflags, idxcount, vertexpermu))
		{
//			vkCmdPushConstants(vk.rendertarg->cbuf, altshader->prog->layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(shaderstate.curtexnums->factors), shaderstate.curtexnums->factors);
			VKBE_DrawBound(idxcount, idxfirst);
#ifdef RTLIGHTS
			VKBE_CountOrdinarySourceLight(idxcount, source_receiver);
#endif
		}
	}
	else if (1)
	{
		shaderpass_t *p;

		//Vulkan has no fixed function pipeline. we emulate it if we were given no spir-v to run.

		for (passno = 0; passno < altshader->numpasses; passno += p->numMergedPasses)
		{
			p = &altshader->passes[passno];

			if (p->texgen == T_GEN_UPPEROVERLAY && !TEXLOADED(shaderstate.curtexnums->upperoverlay))
				continue;
			if (p->texgen == T_GEN_LOWEROVERLAY && !TEXLOADED(shaderstate.curtexnums->loweroverlay))
				continue;
			if (p->texgen == T_GEN_FULLBRIGHT && !TEXLOADED(shaderstate.curtexnums->fullbright))
				continue;

			if (p->prog)
			{
				unsigned int vertexpermu = 0;
				if (shaderstate.batchvbo)
				{
					vertexbuffers[VK_BUFF_TC] = shaderstate.batchvbo->texcoord.vk.buff;
					vertexoffsets[VK_BUFF_TC] = shaderstate.batchvbo->texcoord.vk.offs;
					vertexbuffers[VK_BUFF_LMTC] = shaderstate.batchvbo->lmcoord[0].vk.buff;
					vertexoffsets[VK_BUFF_LMTC] = shaderstate.batchvbo->lmcoord[0].vk.offs;
					if (!vertexbuffers[VK_BUFF_LMTC])
					{
						vertexbuffers[VK_BUFF_LMTC] = vertexbuffers[VK_BUFF_TC];
						vertexoffsets[VK_BUFF_LMTC] = vertexoffsets[VK_BUFF_TC];
					}
				}
				else
				{
					float *map;
					map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(vec2_t), &vertexbuffers[VK_BUFF_TC], &vertexoffsets[VK_BUFF_TC]);
					BE_GenerateTCMods(p, map);

					vertexbuffers[VK_BUFF_LMTC] = vertexbuffers[VK_BUFF_TC];
					vertexoffsets[VK_BUFF_LMTC] = vertexoffsets[VK_BUFF_TC];
				}

				m = shaderstate.meshlist[0];
				if (p->prog->name && !strncmp(p->prog->name, "vmt/vertexlit", 13) &&
					shaderstate.nummeshes == 1 && (!shaderstate.batchvbo || !m->vbofirstvert))
				{
					// The VBO can contain more meshes, but this zero-based draw
					// indexes only the one mesh and its own colour array.
					if (m->colors4b_array)
					{
						if (!VKBE_BindPropColours(shaderstate.curentity, m, &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]))
						{
							size_t bytes = m->numvertexes * sizeof(*m->colors4b_array);
							void *colours = VKBE_AllocateStreamingSpace(DB_VBO, bytes, &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]);
							memcpy(colours, m->colors4b_array, bytes);
						}
						vertexpermu = PERMUTATION_VERTEX_COLOUR_UNORM8;
					}
					else if (m->colors4f_array[0])
					{
						size_t bytes = m->numvertexes * sizeof(*m->colors4f_array[0]);
						void *colours = VKBE_AllocateStreamingSpace(DB_VBO, bytes, &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]);
						memcpy(colours, m->colors4f_array[0], bytes);
					}
					else
						BE_BindWhiteColours(m->numvertexes, &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]);
					if (VKBE_EntityBake())
						vertexpermu |= PERMUTATION_VC;
				}
				else if (VKBE_IsAnimatedProgram(p->prog->name))
				{
					// Like GLSL, the flipbook shader applies painted vertex RGB and
					// alpha itself. With a VBO the original indices also address the
					// original colours, not the packed legacy rgbgen/alphagen array.
					static const shaderpass_t vertex_rgba = {.rgbgen = RGB_GEN_VERTEX_EXACT, .alphagen = ALPHA_GEN_VERTEX};
					BE_GenerateColourMods(vertcount, &vertex_rgba, &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]);
				}
				else
					BE_GenerateColourMods(vertcount, p, &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]);

				vertexbuffers[VK_BUFF_NORM] = shaderstate.staticbuf;
				vertexoffsets[VK_BUFF_NORM] = sizeof(vec4_t)*VK_FALLBACK_VERTICES;
				vertexbuffers[VK_BUFF_SDIR] = shaderstate.staticbuf;
				vertexoffsets[VK_BUFF_SDIR] = vertexoffsets[VK_BUFF_NORM] + sizeof(vec3_t)*VK_FALLBACK_VERTICES;
				vertexbuffers[VK_BUFF_TDIR] = shaderstate.staticbuf;
				vertexoffsets[VK_BUFF_TDIR] = vertexoffsets[VK_BUFF_SDIR] + sizeof(vec3_t)*VK_FALLBACK_VERTICES;
				// Programs that bend or reflect through a normal map need the real tangent basis.
				if (p->prog->name && (!strncmp(p->prog->name, "vmt/water", 9) || !strncmp(p->prog->name, "vmt/refract", 11) ||
					!strncmp(p->prog->name, "vmt/lmreflect", 13)))
					BE_BindWaterBasis(vertcount, vertexbuffers, vertexoffsets);
				else if (shaderstate.batchvbo && shaderstate.batchvbo->normals.vk.buff)
				{
					vertexbuffers[VK_BUFF_NORM] = shaderstate.batchvbo->normals.vk.buff;
					vertexoffsets[VK_BUFF_NORM] = shaderstate.batchvbo->normals.vk.offs;
				}
				else if (!shaderstate.batchvbo && m->normals_array && shaderstate.nummeshes == 1)
				{
					vec3_t *normals = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(*normals), &vertexbuffers[VK_BUFF_NORM], &vertexoffsets[VK_BUFF_NORM]);
					memcpy(normals, m->normals_array, vertcount * sizeof(*normals));
				}
				// vertexlit bump-maps and reflects in tangent space: the model's s/t directions, not the fallback.
				if (p->prog->name && !strncmp(p->prog->name, "vmt/vertexlit", 13))
				{
					if (shaderstate.batchvbo && shaderstate.batchvbo->svector.vk.buff && shaderstate.batchvbo->tvector.vk.buff)
					{
						vertexbuffers[VK_BUFF_SDIR] = shaderstate.batchvbo->svector.vk.buff;
						vertexoffsets[VK_BUFF_SDIR] = shaderstate.batchvbo->svector.vk.offs;
						vertexbuffers[VK_BUFF_TDIR] = shaderstate.batchvbo->tvector.vk.buff;
						vertexoffsets[VK_BUFF_TDIR] = shaderstate.batchvbo->tvector.vk.offs;
					}
					else if (!shaderstate.batchvbo && shaderstate.nummeshes == 1 && m->snormals_array && m->tnormals_array)
					{
						vec3_t *sdir = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(*sdir), &vertexbuffers[VK_BUFF_SDIR], &vertexoffsets[VK_BUFF_SDIR]);
						vec3_t *tdir = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(*tdir), &vertexbuffers[VK_BUFF_TDIR], &vertexoffsets[VK_BUFF_TDIR]);
						memcpy(sdir, m->snormals_array, vertcount * sizeof(*sdir));
						memcpy(tdir, m->tnormals_array, vertcount * sizeof(*tdir));
					}
				}

				if (vkskin)	//FTESurf Patch 2487: every pass's program poses (VKBE_ShaderPoses)
					vertexpermu |= PERMUTATION_SKELETAL;
				VKBE_BindVertex(vertexbuffers, vertexoffsets);
				if (BE_SetupMeshProgram(p->prog, altshader, p, shaderflags, idxcount, vertexpermu))
					VKBE_DrawBound(idxcount, idxfirst);
				continue;
			}

			if (shaderstate.batchvbo)
			{	//texcoords are all compatible with static arrays, supposedly
				if (p->tcgen == TC_GEN_LIGHTMAP)
				{
					vertexbuffers[VK_BUFF_TC] = shaderstate.batchvbo->lmcoord[0].vk.buff;
					vertexoffsets[VK_BUFF_TC] = shaderstate.batchvbo->lmcoord[0].vk.offs;
				}
				else if (p->tcgen == TC_GEN_BASE)
				{
					vertexbuffers[VK_BUFF_TC] = shaderstate.batchvbo->texcoord.vk.buff;
					vertexoffsets[VK_BUFF_TC] = shaderstate.batchvbo->texcoord.vk.offs;
				}
				else
					Sys_Error("tcgen %u not supported\n", p->tcgen);
			}
			else
			{
				float *map;
				map = VKBE_AllocateStreamingSpace(DB_VBO, vertcount * sizeof(vec2_t), &vertexbuffers[VK_BUFF_TC], &vertexoffsets[VK_BUFF_TC]);
				BE_GenerateTCMods(p, map);
			}

			vertexbuffers[VK_BUFF_LMTC] = vertexbuffers[VK_BUFF_TC];
			vertexoffsets[VK_BUFF_LMTC] = vertexoffsets[VK_BUFF_TC];

			vertexbuffers[VK_BUFF_NORM] = shaderstate.staticbuf;
			vertexoffsets[VK_BUFF_NORM] = sizeof(vec4_t)*65536;
			vertexbuffers[VK_BUFF_SDIR] = shaderstate.staticbuf;
			vertexoffsets[VK_BUFF_SDIR] = vertexoffsets[VK_BUFF_NORM] + sizeof(vec3_t)*65536;
			vertexbuffers[VK_BUFF_TDIR] = shaderstate.staticbuf;
			vertexoffsets[VK_BUFF_TDIR] = vertexoffsets[VK_BUFF_SDIR] + sizeof(vec3_t)*65536;

			if (p->flags & SHADER_PASS_NOCOLORARRAY)
			{
				avec4_t passcolour;
				static avec4_t fakesource = {1,1,1,1};
				m = shaderstate.meshlist[0];
				colourgen(p, 1, NULL, &fakesource, &passcolour, m);
				alphagen(p, 1, NULL, &fakesource, &passcolour, m);

				//make sure nothing bugs out... this should be pure white.
				vertexbuffers[VK_BUFF_COL] = shaderstate.staticbuf;
				vertexoffsets[VK_BUFF_COL] = 0;

				VKBE_BindVertex(vertexbuffers, vertexoffsets);
				if (BE_SetupMeshProgram(shaderstate.programfixedemu[1], altshader, p, shaderflags, idxcount, 0))
				{
					vkCmdPushConstants(vk.rendertarg->cbuf, shaderstate.programfixedemu[1]->layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(passcolour), passcolour);
					VKBE_DrawBound(idxcount, idxfirst);
				}
			}
			else
			{
				BE_GenerateColourMods(vertcount, p, &vertexbuffers[VK_BUFF_COL], &vertexoffsets[VK_BUFF_COL]);
				VKBE_BindVertex(vertexbuffers, vertexoffsets);
				if (BE_SetupMeshProgram(shaderstate.programfixedemu[0], altshader, p, shaderflags, idxcount, 0))
					VKBE_DrawBound(idxcount, idxfirst);
			}
		}
	}
}

void VKBE_SelectMode(backendmode_t mode)
{
#ifdef RTLIGHTS
	if (shaderstate.mode == BEM_LIGHT && mode != BEM_LIGHT)
		VKBE_SourceLightBarrier();
#endif
	shaderstate.mode = mode;
	shaderstate.modepermutation = 0;

	if (vk.rendertarg->rpassflags & RP_MULTISAMPLE)
		shaderstate.modepermutation |= PERMUTATION_BEM_MULTISAMPLE;
	if (vk.rendertarg->rpassflags & RP_FP16)
		shaderstate.modepermutation |= PERMUTATION_BEM_FP16;
	if (vk.rendertarg->rpassflags & RP_RGB10)
		shaderstate.modepermutation |= PERMUTATION_BEM_RGB10;
	if (vk.rendertarg->rpassflags & RP_VR)
		shaderstate.modepermutation |= PERMUTATION_BEM_VR;
	if (vk.rendertarg->rpassflags & RP_RGBA8)
		shaderstate.modepermutation |= PERMUTATION_BEM_RGBA8;
	if (vk.rendertarg->rpassflags & RP_R32F)
		shaderstate.modepermutation |= PERMUTATION_BEM_R32F;

	switch(mode)
	{
	default:
		break;

	case BEM_WIREFRAME:
		shaderstate.modepermutation |= PERMUTATION_BEM_WIREFRAME;
		break;

	case BEM_LIGHT:
		//fixme: is this actually needed, or just a waste of time?
		VKBE_SelectEntity(&r_worldentity);
		break;
	}
}
// source: GL's rtlight#SOURCERT (world-space basis for authored Source lights).
static shader_t *VKBE_RegisterLightShader(unsigned int lmode, qboolean source)
{
	const char *prog = (lmode & LSHADER_SMAP) ? "rtlight" : source ? "rtlight_source" : "rtlight_unshadowed";
	char name[64];
#ifdef VK_KHR_acceleration_structure
	if (lmode & LSHADER_RAYQUERY)
		prog = "rq_rtlight";
#endif
	Q_snprintfz(name, sizeof(name), "%s%s#SPOT=%i#CUBE=%i%s", prog, (lmode & LSHADER_SMAP) ? "#PCF=1" : "",
		!!(lmode & LSHADER_SPOT), !!(lmode & LSHADER_CUBE), (source && (lmode & LSHADER_SMAP)) ? "#SOURCERT=1" : "");
	return R_RegisterCustom(NULL, name, SUF_NONE, VKBE_LightPassShader, prog);
}
qboolean VKBE_GenerateRTLightShader(unsigned int lmode)
{
	if (!shaderstate.shader_rtlight[lmode])
		shaderstate.shader_rtlight[lmode] = VKBE_RegisterLightShader(lmode, false);
	if (!shaderstate.shader_rtlight[lmode] || (shaderstate.shader_rtlight[lmode]->flags & SHADER_NODRAW))
		return false;
	return true;
}
qboolean VKBE_SelectDLight(dlight_t *dl, vec3_t colour, vec3_t axis[3], unsigned int lmode)
{
	shaderstate.active_rtlight = NULL;
	// As GL: a cube filter only on point lights.
	if (dl && TEXLOADED(dl->cubetexture) && !(lmode & (LSHADER_SPOT|LSHADER_ORTHO)))
		lmode |= LSHADER_CUBE;

	if (!VKBE_GenerateRTLightShader(lmode))
	{
		lmode &= ~(LSHADER_SMAP|LSHADER_CUBE);
		if (!VKBE_GenerateRTLightShader(lmode))
		{
			VKBE_SetupLightCBuffer(NULL, colour, NULL);
			return false;
		}
	}
	shaderstate.curdlight = dl;
	shaderstate.curlmode = lmode;
	// GL uses rtlight#SOURCERT for Source lights in every mode (shadowed, spot, cube) too.
	if (vk_source_rt_basis.ival && dl && (dl->flags & LFLAG_SOURCE_RT) && !(lmode & LSHADER_RAYQUERY) &&
		cl.worldmodel && (cl.worldmodel->engineflags & MDLF_SOURCEBSP))
	{
		shader_t **s = &shaderstate.shader_rtlight_source[lmode];
		if (!*s)
			*s = VKBE_RegisterLightShader(lmode, true);
		if (*s && (*s)->prog && !((*s)->flags & SHADER_NODRAW))
			shaderstate.active_rtlight = *s;
	}

	VKBE_SetupLightCBuffer(dl, colour, axis);
	return true;
}

void VKBE_SelectEntity(entity_t *ent)
{
	BE_RotateForEntity(ent, ent->model);
}

// These uploads must not continue with a null or unbound buffer in release
// builds (VkAssert only checks the result in debug builds).
static void VKBE_CheckUpload(VkResult result, const char *operation)
{
	if (result != VK_SUCCESS)
		Sys_Error("Vulkan buffer upload (%s): %s", operation, VK_VKErrorToString(result));
}

// A memory type may be compatible but its whole heap too small for this buffer.
// Filter it out before picking either the preferred type or the fallback.
static uint32_t VKBE_UploadMemoryTypes(const VkMemoryRequirements *req)
{
	const VkPhysicalDeviceMemoryProperties *props = &vk.memory_properties;
	uint32_t mask = req->memoryTypeBits;
	unsigned int i;
	for (i = 0; i < props->memoryTypeCount; ++i)
		if (props->memoryHeaps[props->memoryTypes[i].heapIndex].size < req->size)
			mask &= ~(1u << i);
	return mask;
}

//fixme: create allocations within larger ring buffers, use separate staging.
void *VKBE_CreateStagingBuffer(struct stagingbuf *n, size_t size, VkBufferUsageFlags usage)
{
	void *ptr;
	VkBufferCreateInfo bufinf = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryRequirements mem_reqs;
	VkMemoryAllocateInfo memAllocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};

	memset(&n->mem, 0, sizeof(n->mem));

	n->retbuf = VK_NULL_HANDLE;
	n->usage = usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	bufinf.flags = 0;
	bufinf.size = n->size = size;
	bufinf.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	bufinf.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	bufinf.queueFamilyIndexCount = 0;
	bufinf.pQueueFamilyIndices = NULL;
	VKBE_CheckUpload(vkCreateBuffer(vk.device, &bufinf, vkallocationcb, &n->buf), "create staging");

	vkGetBufferMemoryRequirements(vk.device, n->buf, &mem_reqs);
	memAllocInfo.allocationSize = mem_reqs.size;
	// Staging is a dedicated allocation written once, then unmapped without
	// an explicit flush. Require coherent writes, not just host visibility.
	memAllocInfo.memoryTypeIndex = vk_find_memory_require(VKBE_UploadMemoryTypes(&mem_reqs),
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	if (VK_BlockAlloc(VKBLOCK_STAGING, memAllocInfo.memoryTypeIndex, &mem_reqs, &n->mem))	//FTESurf Patch 2742
	{
		VKBE_CheckUpload(vkBindBufferMemory(vk.device, n->buf, n->mem.memory, n->mem.offset), "bind staging");
		return (char*)n->mem.pool->mapped + n->mem.offset;
	}

	VKBE_CheckUpload(vkAllocateMemory(vk.device, &memAllocInfo, vkallocationcb, &n->mem.memory), "allocate staging");
	DebugSetName(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)n->mem.memory, "VKBE_CreateStagingBuffer");
	VKBE_CheckUpload(vkBindBufferMemory(vk.device, n->buf, n->mem.memory, n->mem.offset), "bind staging");
	VKBE_CheckUpload(vkMapMemory(vk.device, n->mem.memory, 0, n->size, 0, &ptr), "map staging");

	return ptr;
}

struct fencedbufferwork
{
	struct vk_fencework fw;

	VkBuffer buf;
	vk_poolmem_t mem;
};
static void VKBE_DoneBufferStaging(void *staging)
{
	struct fencedbufferwork *n = staging;
	vkDestroyBuffer(vk.device, n->buf, vkallocationcb);
	VK_ReleasePoolMemory(&n->mem);
}
VkBuffer VKBE_FinishStaging(struct stagingbuf *n, vk_poolmem_t *mem)
{
	struct fencedbufferwork *fence;
	VkBuffer retbuf;
	VkAccessFlags readaccess = 0;
	
	//caller filled the staging buffer, and now wants to copy stuff to the gpu.
	if (!n->mem.pool)
		vkUnmapMemory(vk.device, n->mem.memory);

	//create the hardware buffer
	if (n->retbuf)
		retbuf = n->retbuf;
	else
	{
		VkBufferCreateInfo bufinf = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};

		bufinf.flags = 0;
		bufinf.size = n->size;
		bufinf.usage = n->usage;
		bufinf.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		bufinf.queueFamilyIndexCount = 0;
		bufinf.pQueueFamilyIndices = NULL;
		VKBE_CheckUpload(vkCreateBuffer(vk.device, &bufinf, vkallocationcb, &retbuf), "create destination");
	}

	//sort out its memory
	{
		VkMemoryRequirements mem_reqs;
		uint32_t types, t;
		VkResult result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
		vkGetBufferMemoryRequirements(vk.device, retbuf, &mem_reqs);
		mem_reqs.memoryTypeBits = VKBE_UploadMemoryTypes(&mem_reqs);
		mem_reqs.size = max(1,mem_reqs.size);
		// The upload source is host-visible; this destination is read by the
		// GPU every draw. On discrete GPUs the first type may be system RAM.
		// FTESurf Patch 2927: every type it may live in, in blocks each time (a refusal used to leave one of all the types).
		for (types = mem_reqs.memoryTypeBits; result != VK_SUCCESS && (t = VK_NextGpuMemory(&types)) != ~0u; )
		{
			if (VK_BlockAlloc(VKBLOCK_BUFFER, t, &mem_reqs, mem) || VK_AllocatePoolMemory(t, mem_reqs.size, mem_reqs.alignment, mem))
				result = VK_SUCCESS;
			else
			{
				VkMemoryAllocateInfo memAllocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
				VkMemoryDedicatedAllocateInfoKHR khr_mdai = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO_KHR};
				memAllocInfo.allocationSize = mem_reqs.size;
				if (vk.khr_dedicated_allocation)
				{
					khr_mdai.buffer = retbuf;
					khr_mdai.pNext = memAllocInfo.pNext;
					memAllocInfo.pNext = &khr_mdai;
				}
				mem->pool = NULL;
				mem->offset = 0;
				mem->size = mem_reqs.size;
				mem->target = false;
				result = VK_AllocateGpuMemory(1u<<t, &memAllocInfo, &mem->memory);
				if (result == VK_SUCCESS)
					DebugSetName(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)mem->memory, "VKBE_FinishStaging");
				else if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY && result != VK_ERROR_OUT_OF_HOST_MEMORY)
					break;
			}
		}
		VKBE_CheckUpload(result, "allocate destination");
		VKBE_CheckUpload(vkBindBufferMemory(vk.device, retbuf, mem->memory, mem->offset), "bind destination");
	}
	

	fence = VK_FencedBegin(VKBE_DoneBufferStaging, sizeof(*fence));
	fence->buf = n->buf;
	fence->mem = n->mem;
	VK_UploadSize(n->size);

	//add the copy command
	{
		VkBufferCopy bcr = {0};
		bcr.srcOffset = 0;
		bcr.dstOffset = 0;
		bcr.size = n->size;
		vkCmdCopyBuffer(fence->fw.cbuf, n->buf, retbuf, 1, &bcr);
	}

	// Both new and persistent buffers are consumed by vertex input. Publish
	// transfer writes on the render queue even if the draw is in a later frame.
	if (n->usage & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)
		readaccess |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
	if (n->usage & VK_BUFFER_USAGE_INDEX_BUFFER_BIT)
		readaccess |= VK_ACCESS_INDEX_READ_BIT;
	if (readaccess)
	{
		VkBufferMemoryBarrier barrier = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
		barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.dstAccessMask = readaccess;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.buffer = retbuf;
		barrier.size = VK_WHOLE_SIZE;
		vkCmdPipelineBarrier(fence->fw.cbuf, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
			0, 0, NULL, 1, &barrier, 0, NULL);
	}

	VK_FencedSubmit(fence);

	return retbuf;
}

void VKBE_GenBatchVBOs(vbo_t **vbochain, batch_t *firstbatch, batch_t *stopbatch)
{
	int maxvboelements;
	int maxvboverts;
	int vert = 0, idx = 0;
	batch_t *batch;
	vbo_t *vbo;
	int i, j;
	mesh_t *m;
	index_t *vboedata;
	qbyte *vbovdatastart, *vbovdata;
	struct stagingbuf vbuf, ebuf;
	vk_poolmem_t *poolmem;

	vbo = Z_Malloc(sizeof(*vbo));

	maxvboverts = 0;
	maxvboelements = 0;
	for(batch = firstbatch; batch != stopbatch; batch = batch->next)
	{
		for (i=0 ; i<batch->maxmeshes ; i++)
		{
			m = batch->mesh[i];
			maxvboelements += m->numindexes;
			maxvboverts += m->numvertexes;
		}
	}

	if (!maxvboverts || !maxvboelements)
		return;

	//determine array offsets.
	vbovdatastart = vbovdata = NULL;
	vbo->coord.vk.offs = vbovdata-vbovdatastart;		vbovdata += sizeof(vecV_t)*maxvboverts;
	vbo->texcoord.vk.offs = vbovdata-vbovdatastart;		vbovdata += sizeof(vec2_t)*maxvboverts;
	vbo->lmcoord[0].vk.offs = vbovdata-vbovdatastart;	vbovdata += sizeof(vec2_t)*maxvboverts;
	vbo->normals.vk.offs = vbovdata-vbovdatastart;		vbovdata += sizeof(vec3_t)*maxvboverts;
	vbo->svector.vk.offs = vbovdata-vbovdatastart;		vbovdata += sizeof(vec3_t)*maxvboverts;
	vbo->tvector.vk.offs = vbovdata-vbovdatastart;		vbovdata += sizeof(vec3_t)*maxvboverts;
	vbo->colours[0].vk.offs = vbovdata-vbovdatastart;	vbovdata += sizeof(vec4_t)*maxvboverts;

	vbovdatastart = vbovdata = VKBE_CreateStagingBuffer(&vbuf, vbovdata-vbovdatastart, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
	vboedata = VKBE_CreateStagingBuffer(&ebuf, sizeof(*vboedata) * maxvboelements, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);

	vbo->indicies.vk.offs = 0;

	for(batch = firstbatch; batch != stopbatch; batch = batch->next)
	{
		batch->vbo = vbo;
		for (j=0 ; j<batch->maxmeshes ; j++)
		{
			m = batch->mesh[j];
			m->vbofirstvert = vert;

			if (m->xyz_array)
				memcpy(vbovdata + vbo->coord.vk.offs		+ vert*sizeof(vecV_t), m->xyz_array,		sizeof(vecV_t)*m->numvertexes);
			if (m->st_array)
				memcpy(vbovdata + vbo->texcoord.vk.offs		+ vert*sizeof(vec2_t), m->st_array,			sizeof(vec2_t)*m->numvertexes);
			if (m->lmst_array[0])
				memcpy(vbovdata + vbo->lmcoord[0].vk.offs	+ vert*sizeof(vec2_t), m->lmst_array[0],	sizeof(vec2_t)*m->numvertexes);
			if (m->normals_array)
				memcpy(vbovdata + vbo->normals.vk.offs		+ vert*sizeof(vec3_t), m->normals_array,	sizeof(vec3_t)*m->numvertexes);
			if (m->snormals_array)
				memcpy(vbovdata + vbo->svector.vk.offs		+ vert*sizeof(vec3_t), m->snormals_array,	sizeof(vec3_t)*m->numvertexes);
			if (m->tnormals_array)
				memcpy(vbovdata + vbo->tvector.vk.offs		+ vert*sizeof(vec3_t), m->tnormals_array,	sizeof(vec3_t)*m->numvertexes);
			if (m->colors4f_array[0])
				memcpy(vbovdata + vbo->colours[0].vk.offs	+ vert*sizeof(vec4_t), m->colors4f_array[0],sizeof(vec4_t)*m->numvertexes);

			m->vbofirstelement = idx;
			for (i = 0; i < m->numindexes; i++)
			{
				*vboedata++ = vert + m->indexes[i];
			}
			idx += m->numindexes;
			vert += m->numvertexes;
		}
	}

	vbo->vbomem = poolmem = Z_Malloc(sizeof(*poolmem));
	vbo->coord.vk.buff = 
	vbo->texcoord.vk.buff = 
	vbo->lmcoord[0].vk.buff = 
	vbo->normals.vk.buff = 
	vbo->svector.vk.buff = 
	vbo->tvector.vk.buff = 
	vbo->colours[0].vk.buff = VKBE_FinishStaging(&vbuf, poolmem);

	vbo->ebomem = poolmem = Z_Malloc(sizeof(*poolmem));
	vbo->indicies.vk.buff = VKBE_FinishStaging(&ebuf, poolmem);
	vbo->indicies.vk.offs = 0;

	vbo->indexcount = maxvboelements;
	vbo->vertcount = maxvboverts;

	vbo->next = *vbochain;
	*vbochain = vbo;
}

void VKBE_GenBrushModelVBO(model_t *mod)
{
	unsigned int vcount, cvcount;

	batch_t *batch, *fbatch;
	int sortid;
	int i;

	fbatch = NULL;
	vcount = 0;
	for (sortid = 0; sortid < SHADER_SORT_COUNT; sortid++)
	{
		if (!mod->batches[sortid])
			continue;

		for (fbatch = batch = mod->batches[sortid]; batch != NULL; batch = batch->next)
		{
			for (i = 0, cvcount = 0; i < batch->maxmeshes; i++)
				cvcount += batch->mesh[i]->numvertexes;

			if (vcount + cvcount > MAX_INDICIES)
			{
				VKBE_GenBatchVBOs(&mod->vbos, fbatch, batch);
				fbatch = batch;
				vcount = 0;
			}

			vcount += cvcount;
		}

		VKBE_GenBatchVBOs(&mod->vbos, fbatch, batch);
	}
}

struct vkbe_clearvbo
{
	struct vk_frameend fe;
	vbo_t *vbo;
};
static void VKBE_SafeClearVBO(void *vboptr)
{
	vbo_t *vbo = *(vbo_t**)vboptr;

	if (vbo->indicies.vk.buff)
	{
		vkDestroyBuffer(vk.device, vbo->indicies.vk.buff, vkallocationcb);
		VK_ReleasePoolMemory(vbo->ebomem);
		BZ_Free(vbo->ebomem);
	}

	if (vbo->coord.vk.buff)
	{
		vkDestroyBuffer(vk.device, vbo->coord.vk.buff, vkallocationcb);
		VK_ReleasePoolMemory(vbo->vbomem);
		BZ_Free(vbo->vbomem);
	}

	BZ_Free(vbo);
}
/*Wipes a vbo*/
void VKBE_ClearVBO(vbo_t *vbo, qboolean dataonly)
{
#ifdef RTLIGHTS
	// Brush-model purges may happen independently of Surf_DeInit.
	VKBE_InvalidateSourceSunWorldVBO(vbo);
#endif
	if (dataonly)
	{
		//create one for the safe callback to clear.
		vbo_t *nvbo = BZ_Malloc(sizeof(*vbo));
		nvbo->indicies = vbo->indicies;
		nvbo->coord = vbo->coord;

		//scrub it now
		memset(&vbo->indicies, 0, sizeof(vbo->indicies));
		memset(&vbo->coord, 0, sizeof(vbo->coord));
		vbo = nvbo;
	}
	VK_AtFrameEnd(VKBE_SafeClearVBO, &vbo, sizeof(vbo));
}

void VK_UploadLightmap(lightmapinfo_t *lm)
{
	extern cvar_t r_lightmap_nearest;
	struct pendingtextureinfo mips;
	image_t *tex;

	lm->modified = false;
	if (!TEXVALID(lm->lightmap_texture))
	{
		lm->lightmap_texture = Image_CreateTexture("***lightmap***", NULL, (r_lightmap_nearest.ival?IF_NEAREST:IF_LINEAR));
		if (!lm->lightmap_texture)
			return;
	}
	tex = lm->lightmap_texture;

	//FTESurf Patch 2852: as GL, only the rows that changed. A page can be 2048x2048, and one flickering lamp sent all of it every frame
	if (lm->rectchange.t < lm->rectchange.b && VK_UpdateTextureRows(tex, lm->fmt == PTI_BGRA8 ? PTI_BGRX8 : lm->fmt, lm->width, lm->height,
			lm->lightmaps, lm->rectchange.t, lm->rectchange.b - lm->rectchange.t))
		;
	else
	{	//the slow out-of-frame generic path.
		mips.extrafree = NULL;
		mips.type = PTI_2D;
		mips.mip[0].data = lm->lightmaps;
		mips.mip[0].needfree = false;
		mips.mip[0].width = lm->width;
		mips.mip[0].height = lm->height;
		mips.mip[0].depth = 1;
		switch(lm->fmt)
		{
		default:
		case PTI_A2BGR10:
		case PTI_E5BGR9:
		case PTI_RGBA16F:
		case PTI_RGBA32F:
		case PTI_L8:
			mips.encoding = lm->fmt;
			break;
		case PTI_BGRA8:
			mips.encoding = PTI_BGRX8;
			break;
		case TF_BGR24:	//shouldn't happen
			mips.encoding = PTI_R8;
			break;
		}
		mips.mipcount = 1;
		VK_LoadTextureMips(tex, &mips);
		tex->status = TEX_LOADED;
		tex->width = lm->width;
		tex->height = lm->height;
	}

	//invert the size so we're not always updating the entire thing.
	lm->rectchange.l = lm->width;
	lm->rectchange.t = lm->height;
	lm->rectchange.r = 0;
	lm->rectchange.b = 0;
	lm->modified = false;
}
static void BE_UploadSunPage(lightmapinfo_t *lm, unsigned int page)
{
	struct pendingtextureinfo mips;	//2.3 KB: cleared below, not for every page of every frame
	if (!lm->sunvis_pixels || !sh_config.texfmt[PTI_R8] ||
		(!lm->sunvis_modified && TEXLOADED(lm->sunvis_texture)))
		return;
	if (!TEXVALID(lm->sunvis_texture))
		lm->sunvis_texture = Image_CreateTexture(va("***sunvis %u***", page), NULL, IF_LINEAR | IF_CLAMP | IF_NOMIPMAP);
	if (!lm->sunvis_texture)
		return;
	memset(&mips, 0, sizeof(mips));
	mips.type = PTI_2D;
	mips.encoding = PTI_R8;
	mips.mipcount = 1;
	mips.mip[0].data = lm->sunvis_pixels;
	mips.mip[0].width = lm->width;
	mips.mip[0].height = lm->height;
	mips.mip[0].depth = 1;
	if (VK_LoadTextureMips(lm->sunvis_texture, &mips))
	{
		lm->sunvis_texture->status = TEX_LOADED;
		lm->sunvis_texture->width = lm->width;
		lm->sunvis_texture->height = lm->height;
		lm->sunvis_texture->depth = 1;
		lm->sunvis_texture->format = PTI_R8;
		lm->sunvis_modified = false;
	}
}

/*upload all lightmaps at the start to reduce lags*/
static void BE_UploadLightmaps(qboolean force)
{
	int i;

	for (i = 0; i < numlightmaps; i++)
	{
		if (!lightmap[i])
			continue;

		BE_UploadSunPage(lightmap[i], i);
		if (force && !lightmap[i]->external)
		{
			lightmap[i]->rectchange.l = 0;
			lightmap[i]->rectchange.t = 0;
			lightmap[i]->rectchange.r = lightmap[i]->width;
			lightmap[i]->rectchange.b = lightmap[i]->height;
			lightmap[i]->modified = true;
		}

		if (lightmap[i]->modified)
		{
			VK_UploadLightmap(lightmap[i]);
		}
	}
}

void VKBE_UploadAllLightmaps(void)
{
	BE_UploadLightmaps(true);
}

qboolean VKBE_LightCullModel(vec3_t org, model_t *model)
{
#ifdef RTLIGHTS
#ifdef GLQUAKE
	if (vk_lamps.uncull)
		return false;	//FTESurf Patch 2762: one walk for every lamp
#endif
	if ((shaderstate.mode == BEM_LIGHT || shaderstate.mode == BEM_STENCIL || shaderstate.mode == BEM_DEPTHONLY))
	{
		float dist;
		vec3_t disp;
		if (model->type == mod_alias)
		{
			if (vk_source_batchwalk.uncull)
				return false;
			VectorSubtract(org, shaderstate.lightinfo, disp);
			dist = DotProduct(disp, disp);
			if (dist > model->radius*model->radius + shaderstate.lightinfo[3]*shaderstate.lightinfo[3])
				return true;
		}
		else
		{
			int i;

			for (i = 0; i < 3; i++)
			{
				if (shaderstate.lightinfo[i]-shaderstate.lightinfo[3] > org[i] + model->maxs[i])
					return true;
				if (shaderstate.lightinfo[i]+shaderstate.lightinfo[3] < org[i] + model->mins[i])
					return true;
			}
		}
	}
#endif
	return false;
}

batch_t *VKBE_GetTempBatch(void)
{
	if (shaderstate.wbatch >= shaderstate.maxwbatches)
	{
		shaderstate.wbatch++;
		return NULL;
	}
	return &shaderstate.wbatches[shaderstate.wbatch++];
}


#ifdef RTLIGHTS
/*FTESurf Patch 2201: GL's GLBE_LampFalloff (Patch 2189), for rtlight's l_sourceattn: an imported Strata light's Source falloff,
  c + l*d + q*d^2 with the fade over the last quarter of the radius (4/r), when r_source_falloff covers it and the curve stays
  positive out to the radius it has now; otherwise zero, FTE's 1-d^2/r^2.*/
static qboolean VKBE_LampFalloff(const dlight_t *dl, float *o)
{
	extern cvar_t r_source_falloff;
	float c = dl->sourceattn[0], l = dl->sourceattn[1], q = dl->sourceattn[2], r = dl->radius;
	if (c > 0 && r > 0 && (r_source_falloff.ival >= 2 || (r_source_falloff.ival == 1 && dl->lightcolourscales[1])) &&
		c + r * (l + r * q) > 0 && !(q > 0 && l < 0 && -l < 2 * q * r && c - l * l / (4 * q) <= 0))
	{
		Vector4Set(o, c, l, q, 4 / r);
		return true;
	}
	Vector4Set(o, 0, 0, 0, 0);
	return false;
}
#endif

static void VKBE_SetupLightCBuffer(dlight_t *dl, vec3_t colour, vec3_t axis[3])
{
#ifdef RTLIGHTS
	extern cvar_t gl_specular;
#endif
	vkcbuf_light_t *cbl = VKBE_AllocateStreamingSpace(DB_UBO, VKBE_UniformSpan(sizeof(*cbl)), &shaderstate.ubo_light.buffer, &shaderstate.ubo_light.offset);
	shaderstate.ubo_light.range = sizeof(*cbl);

	if (!dl)
	{
		memset(cbl, 0, sizeof(*cbl));

		Vector4Set(shaderstate.lightinfo, 0, 0, 0, 0);
		return;
	}


	cbl->l_lightradius = dl->radius;

#ifdef RTLIGHTS
	if (shaderstate.curlmode & LSHADER_ORTHO)
	{
		float view[16];
		float proj[16];
		float xmin = -dl->radius;
		float ymin = -dl->radius;
		float znear = -dl->radius;
		float xmax = dl->radius;
		float ymax = dl->radius;
		float zfar = dl->radius;
		Matrix4x4_CM_Orthographic(proj, xmin, xmax, ymax, ymin, znear, zfar);
		Matrix4x4_CM_ModelViewMatrixFromAxis(view, axis[0], axis[2], axis[1], dl->origin);
		Matrix4_Multiply(proj, view, cbl->l_cubematrix);
//		Matrix4x4_CM_LightMatrixFromAxis(cbl->l_cubematrix, axis[0], axis[1], axis[2], dl->origin);
	}
	else if (shaderstate.curlmode & LSHADER_SPOT)
	{
		float view[16];
		float proj[16];
		extern cvar_t r_shadow_shadowmapping_nearclip;
		Matrix4x4_CM_Projection_Far(proj, dl->fov, dl->fov, dl->nearclip?dl->nearclip:r_shadow_shadowmapping_nearclip.value, dl->radius, false);
		Matrix4x4_CM_ModelViewMatrixFromAxis(view, axis[0], axis[1], axis[2], dl->origin);
		Matrix4_Multiply(proj, view, cbl->l_cubematrix);
	}
	else
#endif
		Matrix4x4_CM_LightMatrixFromAxis(cbl->l_cubematrix, axis[0], axis[1], axis[2], dl->origin);
	VectorCopy(dl->origin, cbl->l_lightposition);
	cbl->padl1 = 0;
	VectorCopy(colour, cbl->l_colour);
#ifdef RTLIGHTS
	VectorCopy(dl->lightcolourscales, cbl->l_lightcolourscale);
	cbl->l_lightcolourscale[0] = dl->lightcolourscales[0];
	cbl->l_lightcolourscale[1] = dl->lightcolourscales[1];
	cbl->l_lightcolourscale[2] = dl->lightcolourscales[2] * VKBE_SpecScale(dl);	//FTESurf Patch 2184: GL's GLBE_SpecScale
	VKBE_LampFalloff(dl, cbl->l_sourceattn);	//FTESurf Patch 2201
#else
	Vector4Set(cbl->l_sourceattn, 0, 0, 0, 0);
#endif
	cbl->l_lightradius = dl->radius;
	Vector4Copy(shaderstate.lightshadowmapproj, cbl->l_shadowmapproj);
	Vector2Copy(shaderstate.lightshadowmapscale, cbl->l_shadowmapscale);

	VectorCopy(dl->origin, shaderstate.lightinfo);
	shaderstate.lightinfo[3] = dl->radius;
}


// A shader can be shared by maps with and without baked cubemaps. Neither
// the map flag nor the player's scale belongs in a cached pipeline key.
static float VKBE_SourceEnvScale(void)
{
	static unsigned int frame = ~0u;
	static const model_t *world;
	static float scale = 1;
	if (frame != (unsigned int)host_framecount || world != r_worldentity.model)
	{
		cvar_t *missing, *strength;
		frame = host_framecount;
		world = r_worldentity.model;
		scale = 1;
		if (world && (world->engineflags & MDLF_SOURCEBSP))
		{
			missing = Cvar_FindVar("hl2_cubemaps_unbuilt");
			strength = Cvar_FindVar("hl2_envmap_unbuilt");
			if (missing && missing->value > 0.5f && strength)
				scale = bound(0, strength->value, 1);
		}
	}
	return scale;
}

static void VKBE_SnowUniforms(vkcbuf_entity_t *cbe)
{
	vec4_t *settings = cbe->snow_settings;
	// Look up the same live controls that the GL program receives, not pipeline constants.
	// This runs on the procedural seed entity only, never on individual flakes.
	static const char *names[] = {"r_snow_range", "r_snow_speed", "r_snow_size", "r_snow_density",
		"r_snow_alpha", "r_snow_sway", "r_snow_debug", "r_snow_wind", "r_snow_colour", "r_snow_maskxy", "r_snow_maskz"};
	static const float defaults[] = {1024, 70, 3, 1, .85f, 18, 0};
	unsigned int i;
	for (i = 0; i < countof(names); i++)
	{
		cvar_t *var = Cvar_FindVar(names[i]);
		if (i < countof(defaults))
			settings[i >> 2][i & 3] = var ? var->value : defaults[i];
		else if (var)
			VectorCopy(var->vec4, settings[i - countof(defaults) + 2]);
		else if (i == 8)
			VectorSet(settings[3], 1, 1, 1);
	}
	Vector4Set(cbe->snow_style, Cvar_VariableValue("r_snow_sparkle"), Cvar_VariableValue("r_snow_glint"),
		Cvar_VariableValue("r_snow_streaks") > 0 && !Cvar_VariableValue("capture_snow_streaks_off")
			? Cvar_VariableValue("r_snow_streak") : 0, Cvar_VariableValue("r_snow_streakmax"));
	{
		cvar_t *motion = Cvar_FindVar("r_snow_motion"), *spin = Cvar_FindVar("r_snow_spin");
		VectorCopy((motion ? motion->vec4 : vec3_origin), cbe->snow_motion);
		VectorCopy((spin ? spin->vec4 : vec3_origin), cbe->snow_spin);
		cbe->snow_motion[3] = Cvar_VariableValue("r_snow_px");
		cbe->snow_spin[3] = Cvar_VariableValue("r_snow_vh");
	}
}

// QC owns these cvars and can register them again after a VM reload. Resolve
// by name once per frame, not in each draw and not when compiling a pipeline.
static void VKBE_RampwearUniforms(vkcbuf_entity_t *cbe)
{
	static unsigned int frame = ~0u;
	static vec4_t settings, debug;
	if (frame != (unsigned int)host_framecount)
	{
		static const char *const names[] = {
			"r_rampwear_dirt", "r_rampwear_scratch", "r_rampwear_distance", "r_rampwear_shine"
		};
		static const float defaults[] = {0, 1.5f, 12000, 0.15f};
		unsigned int i;
		cvar_t *var;
		frame = host_framecount;
		for (i = 0; i < countof(names); ++i)
		{
			var = Cvar_FindVar(names[i]);
			settings[i] = var ? var->value : defaults[i];
		}
		var = Cvar_FindVar("r_rampwear_debug");
		debug[0] = var ? var->value : 0;
	}
	Vector4Copy(settings, cbe->rampwear_settings);
	Vector4Copy(debug, cbe->rampwear_debug);
}

// knife_finish's cvars as live uniforms: as pipeline constants every knife-menu slider step or
// spectated finish would reload all shaders. Layout as defs.h knife_settings; values cached per
// frame like rampwear's, since QC owns these cvars.
static void VKBE_KnifeUniforms(vkcbuf_entity_t *cbe)
{
	static unsigned int frame = ~0u;
	static float settings[12];
	if (frame != (unsigned int)host_framecount)
	{
		static const char *const names[] = {
			"cl_knife_seed", "cl_knife_scale", "cl_knife_rotation", "cl_knife_fade",
			"cl_vm_seed", "cl_vm_scale", "cl_vm_rotation", "cl_vm_fade",
			"cl_knife_wear", "cl_vm_wear"
		};
		static const float defaults[] = {0, 1, 0, 1, 0, 1, 0, 1, 0, 0};
		unsigned int i;
		cvar_t *var;
		frame = host_framecount;
		for (i = 0; i < countof(names); ++i)
		{
			var = Cvar_FindVar(names[i]);
			settings[i] = var ? var->value : defaults[i];
		}
	}
	memcpy(cbe->knife_settings, settings, sizeof(cbe->knife_settings));
}

// Recover perspective eye XY / depth from Vulkan's framebuffer coordinates.
// Like GL the horizontal viewport axis is unchanged, but ftetransform flips Y.
static void VKBE_FogRadial(vec4_t out)
{
	extern cvar_t r_fog_radial;
	const float *p = r_refdef.m_projection_std;
	const pxrect_t *v = &r_refdef.pxrect;
	Vector4Set(out, 0, 0, 0, 0);
	if (!r_refdef.globalfog.density || !r_fog_radial.ival ||
		(r_fog_radial.ival == 1 && (!cl.worldmodel || !(cl.worldmodel->engineflags & MDLF_SOURCEBSP))) ||
		v->width <= 0 || v->height <= 0 || !p[0] || !p[5] || p[11] != -1 || p[15] != 0)
		return;
	out[0] = 2.0f / (v->width * p[0]);
	out[1] = -2.0f / (v->height * p[5]);
	out[2] = (p[8] - 1.0f - 2.0f * v->x / v->width) / p[0];
	out[3] = (p[9] + 1.0f + 2.0f * v->y / v->height) / p[5];
}

// gl_backend.c BE_ModelExposureLinear/BE_ModelExposure: r_exposure reaches model light as R_UpdateHDR puts it on the lightmap.
static float VKBE_ModelExposureLinear(void)
{
	return R_FixedExposure() * ((r_refdef.flags & RDF_NOWORLDMODEL) ? 1 : r_autoexposure_value);
}
static float VKBE_ModelExposure(void)
{
	static float last = 1, result = 1;	//FTESurf Patch 2768: every prop of a frame has the same
	float e = VKBE_ModelExposureLinear();
	if (e != last)
	{
		result = (e != 1) ? pow(e, 1/2.2) : 1;
		last = e;
	}
	return result;
}

// GL's SP_E_L_AMBIENT, SP_E_L_MUL, SP_E_L_AMBIENTCUBE, SP_E_SRCLIGHT and SP_E_VLSCALE (gl_backend.c). Write-only: the
// streaming UBO may be uncached.
static void VKBE_EntityLightUniforms(vkcbuf_entity_t *fte_restrict cbe, const entity_t *fte_restrict e)
{
	extern cvar_t r_cubelight;
	static const float zerocube[6*3];
	static const float testcube[6*3] = {	// r_cubelight 2, as BE_EntityAmbientCube
		0.30f,0.30f,0.30f,	0.30f,0.30f,0.30f,
		0.30f,0.30f,0.30f,	0.30f,0.30f,0.30f,
		1.00f,1.00f,1.00f,	0.02f,0.02f,0.02f};
	const float *cube = (const float*)e->light_cube;
	float xl = VKBE_ModelExposureLinear(), x = VKBE_ModelExposure(), s;
	int k;

	VectorScale(e->light_avg, x, cbe->e_light_ambient);
	VectorScale(e->light_range, x, cbe->e_light_mul);

	// An all-zero cube is "none" (ratio 1). r_cubelight 0 sends zeros for a real one.
	for (k = 0; k < 6*3 && !cube[k]; k++)
		;
	if (k < 6*3 && !r_cubelight.ival)
		cube = zerocube;
	else if (k < 6*3 && r_cubelight.ival == 2)
		cube = testcube;
	for (k = 0; k < 6; k++)
		Vector4Set(cbe->e_light_ambientcube[k], cube[k*3+0], cube[k*3+1], cube[k*3+2], 0);

	// The cube and light colours take the exposure linear, as Source's tonemap scale.
	if (e->srclight[0][3] > 0.5)
	{
		for (k = 0; k < SRCLIGHT_VEC4S; k++)
		{
			s = (k < 6 || !((k - 6) & 3)) ? xl : 1;
			Vector4Set(cbe->e_srclight[k], e->srclight[k][0]*s, e->srclight[k][1]*s, e->srclight[k][2]*s, e->srclight[k][3]);
		}
	}
	else
		memset(cbe->e_srclight, 0, sizeof(cbe->e_srclight));

	s = (shaderstate.flags & BEF_NODLIGHT) ? 1 : shaderstate.identitylighting;
	Vector4Set(cbe->e_vlscale, s, s, s, 1);
}

static void VKBE_EntityMatrices(const entity_t *e, const model_t *mod, float *m, float *mvp)
{
	float proj[16], modelview[16];

	if (e->flags & RF_VIEWFOV)
		R_ViewFovDepthProjection(proj);	//FTESurf Patch 2471: a DRAWFLAG_VIEWMODEL poly
	else
		memcpy(proj, (e->flags & RF_DEPTHHACK) ? r_refdef.m_projection_view : r_refdef.m_projection_std, sizeof(proj));
	R_ExactDepthRow(proj);	//FTESurf Patch 2701
	if (e->flags & RF_XFLIP)
	{	//FTESurf Patch 2838: GL's (GLBE_SelectEntity): CS:S guns are authored for the left hand
		proj[0] *= -1;
		proj[4] *= -1;
		proj[8] *= -1;
		proj[12] *= -1;
	}

	if ((e->flags & RF_WEAPONMODEL) && r_refdef.playerview->viewentity > 0)
	{
		float em[16];
		float vm[16];

		if (e->flags & RF_WEAPONMODELNOBOB)
		{
			vm[0] = r_refdef.weaponmatrix[0][0];
			vm[1] = r_refdef.weaponmatrix[0][1];
			vm[2] = r_refdef.weaponmatrix[0][2];
			vm[3] = 0;

			vm[4] = r_refdef.weaponmatrix[1][0];
			vm[5] = r_refdef.weaponmatrix[1][1];
			vm[6] = r_refdef.weaponmatrix[1][2];
			vm[7] = 0;

			vm[8]  = r_refdef.weaponmatrix[2][0];
			vm[9]  = r_refdef.weaponmatrix[2][1];
			vm[10] = r_refdef.weaponmatrix[2][2];
			vm[11] = 0;

			vm[12] = r_refdef.weaponmatrix[3][0];
			vm[13] = r_refdef.weaponmatrix[3][1];
			vm[14] = r_refdef.weaponmatrix[3][2];
			vm[15] = 1;
		}
		else
		{
			vm[0] = r_refdef.weaponmatrix_bob[0][0];
			vm[1] = r_refdef.weaponmatrix_bob[0][1];
			vm[2] = r_refdef.weaponmatrix_bob[0][2];
			vm[3] = 0;

			vm[4] = r_refdef.weaponmatrix_bob[1][0];
			vm[5] = r_refdef.weaponmatrix_bob[1][1];
			vm[6] = r_refdef.weaponmatrix_bob[1][2];
			vm[7] = 0;

			vm[8] = r_refdef.weaponmatrix_bob[2][0];
			vm[9] = r_refdef.weaponmatrix_bob[2][1];
			vm[10] = r_refdef.weaponmatrix_bob[2][2];
			vm[11] = 0;

			vm[12] = r_refdef.weaponmatrix_bob[3][0];
			vm[13] = r_refdef.weaponmatrix_bob[3][1];
			vm[14] = r_refdef.weaponmatrix_bob[3][2];
			vm[15] = 1;
		}

		em[0] = e->axis[0][0];
		em[1] = e->axis[0][1];
		em[2] = e->axis[0][2];
		em[3] = 0;

		em[4] = e->axis[1][0];
		em[5] = e->axis[1][1];
		em[6] = e->axis[1][2];
		em[7] = 0;

		em[8] = e->axis[2][0];
		em[9] = e->axis[2][1];
		em[10] = e->axis[2][2];
		em[11] = 0;

		em[12] = e->origin[0];
		em[13] = e->origin[1];
		em[14] = e->origin[2];
		em[15] = 1;

		Matrix4_Multiply(vm, em, m);
	}
	else
	{
		m[0] = e->axis[0][0];
		m[1] = e->axis[0][1];
		m[2] = e->axis[0][2];
		m[3] = 0;

		m[4] = e->axis[1][0];
		m[5] = e->axis[1][1];
		m[6] = e->axis[1][2];
		m[7] = 0;

		m[8] = e->axis[2][0];
		m[9] = e->axis[2][1];
		m[10] = e->axis[2][2];
		m[11] = 0;

		m[12] = e->origin[0];
		m[13] = e->origin[1];
		m[14] = e->origin[2];
		m[15] = 1;
	}

	if (e->scale != 1 && e->scale != 0)	//hexen 2 stuff
	{
#ifdef HEXEN2
		float z;
		float escale;
		escale = e->scale;
		switch(e->drawflags&SCALE_TYPE_MASK)
		{
		default:
		case SCALE_TYPE_UNIFORM:
			VectorScale((m+0), escale, (m+0));
			VectorScale((m+4), escale, (m+4));
			VectorScale((m+8), escale, (m+8));
			break;
		case SCALE_TYPE_XYONLY:
			VectorScale((m+0), escale, (m+0));
			VectorScale((m+4), escale, (m+4));
			break;
		case SCALE_TYPE_ZONLY:
			VectorScale((m+8), escale, (m+8));
			break;
		}
		if (mod && (e->drawflags&SCALE_TYPE_MASK) != SCALE_TYPE_XYONLY)
		{
			switch(e->drawflags&SCALE_ORIGIN_MASK)
			{
			case SCALE_ORIGIN_CENTER:
				z = ((mod->maxs[2] + mod->mins[2]) * (1-escale))/2;
				VectorMA((m+12), z, e->axis[2], (m+12));
				break;
			case SCALE_ORIGIN_BOTTOM:
				VectorMA((m+12), mod->mins[2]*(1-escale), e->axis[2], (m+12));
				break;
			case SCALE_ORIGIN_TOP:
				VectorMA((m+12), -mod->maxs[2], e->axis[2], (m+12));
				break;
			}
		}
#else
		VectorScale((m+0), e->scale, (m+0));
		VectorScale((m+4), e->scale, (m+4));
		VectorScale((m+8), e->scale, (m+8));
#endif
	}
	else if (mod && !strcmp(mod->name, "progs/eyes.mdl"))
	{
		/*resize eyes, to make them easier to see*/
		m[14] -= (22 + 8);
		VectorScale((m+0), 2, (m+0));
		VectorScale((m+4), 2, (m+4));
		VectorScale((m+8), 2, (m+8));
	}
	if (mod && !ruleset_allow_larger_models.ival && mod->clampscale != 1)
	{	//possibly this should be on a per-frame basis, but that's a real pain to do
		Con_DPrintf("Rescaling %s by %f\n", mod->name, mod->clampscale);
		VectorScale((m+0), mod->clampscale, (m+0));
		VectorScale((m+4), mod->clampscale, (m+4));
		VectorScale((m+8), mod->clampscale, (m+8));
	}

	Matrix4_Multiply(r_refdef.m_view, m, modelview);
	Matrix4_Multiply(proj, modelview, mvp);
}

/*FTESurf Patch 2768: a light's pass draws its props with the blocks the view's own pass wrote for them: the same entity,
  model, flags, camera and frame. bhop_naissancee_act1ab wrote 1,900 twice.*/
#define VK_ENTBLOCK_BITS 12
static struct vk_entblock
{
	const entity_t *ent;
	const model_t *mod;
	unsigned int flags, view;
	VkBuffer buffer;
	VkDeviceSize offset;
} vk_entblocks[1u << VK_ENTBLOCK_BITS];
static unsigned int vk_entview, vk_entviews;	// the view whose opaque and light passes run, or 0; the last one's number

// Matrix4_Invert for a matrix without a perspective row, as every entity's is.
static qboolean VKBE_InvertEntity(const float *m, float *out)
{
	float det, c0, c1, c2;
	if (m[3] || m[7] || m[11] || m[15] != 1)
		return Matrix4_Invert(m, out);
	c0 = m[5]*m[10] - m[9]*m[6];
	c1 = m[9]*m[2] - m[1]*m[10];
	c2 = m[1]*m[6] - m[5]*m[2];
	det = m[0]*c0 + m[4]*c1 + m[8]*c2;
	if (!det)
		return false;
	det = 1 / det;
	out[0] = c0 * det;
	out[1] = c1 * det;
	out[2] = c2 * det;
	out[3] = 0;
	out[4] = (m[8]*m[6] - m[4]*m[10]) * det;
	out[5] = (m[0]*m[10] - m[8]*m[2]) * det;
	out[6] = (m[4]*m[2] - m[0]*m[6]) * det;
	out[7] = 0;
	out[8] = (m[4]*m[9] - m[8]*m[5]) * det;
	out[9] = (m[8]*m[1] - m[0]*m[9]) * det;
	out[10] = (m[0]*m[5] - m[4]*m[1]) * det;
	out[11] = 0;
	out[12] = -(out[0]*m[12] + out[4]*m[13] + out[8]*m[14]);
	out[13] = -(out[1]*m[12] + out[5]*m[13] + out[9]*m[14]);
	out[14] = -(out[2]*m[12] + out[6]*m[13] + out[10]*m[14]);
	out[15] = 1;
	return true;
}

static void VKBE_WriteEntity(const entity_t *e, const model_t *mod, const float *depthmvp)
{
	int i;
	float m[16];
	struct vk_entblock *kept = NULL;
	vkcbuf_entity_t *fte_restrict cbe;
	if (vk_entview && !depthmvp && (shaderstate.mode == BEM_STANDARD || shaderstate.mode == BEM_LIGHT))
	{
		kept = &vk_entblocks[(unsigned int)((uintptr_t)e >> 4) * 2654435761u >> (32 - VK_ENTBLOCK_BITS)];
		if (kept->view == vk_entview && kept->ent == e && kept->mod == mod && kept->flags == shaderstate.flags && shaderstate.mode == BEM_LIGHT)
		{
			shaderstate.ubo_entity.buffer = kept->buffer;
			shaderstate.ubo_entity.offset = kept->offset;
			shaderstate.ubo_entity.range = sizeof(*cbe);
			shaderstate.curentity = e;
			shaderstate.curtime = r_refdef.time - e->shaderTime;
			return;
		}
	}
	cbe = VKBE_AllocateStreamingSpace(DB_UBO, VKBE_UniformSpan(sizeof(*cbe)), &shaderstate.ubo_entity.buffer, &shaderstate.ubo_entity.offset);
	shaderstate.ubo_entity.range = sizeof(*cbe);
	shaderstate.curentity = e;
	if (kept)
	{
		kept->view = vk_entview;
		kept->ent = e;
		kept->mod = mod;
		kept->flags = shaderstate.flags;
		kept->buffer = shaderstate.ubo_entity.buffer;
		kept->offset = shaderstate.ubo_entity.offset;
	}
	// Stock rigid depthonly reads just the first mat4.
	if (depthmvp)
	{
		memcpy(cbe->m_modelviewproj, depthmvp, sizeof(cbe->m_modelviewproj));
		shaderstate.curtime = r_refdef.time - e->shaderTime;
		return;
	}
	{
		float modelinverse[16];
		if (vk_rigid_props.ival)
		{
			VKBE_EntityMatrices(e, mod, m, vk_rigid_mvp);
			memcpy(cbe->m_modelviewproj, vk_rigid_mvp, sizeof(vk_rigid_mvp));
		}
		else
			VKBE_EntityMatrices(e, mod, m, cbe->m_modelviewproj);
		memcpy(cbe->m_model, m, sizeof(cbe->m_model));

		// Streaming UBO memory may be uncached on the CPU. Compute the eye
		// position from the local inverse rather than reading the UBO back.
		if (!VKBE_InvertEntity(m, modelinverse))
			Matrix4x4_Identity(modelinverse);
		Matrix4x4_CM_Transform3(modelinverse, r_origin, cbe->e_eyepos);
		memcpy(cbe->m_modelinv, modelinverse, sizeof(modelinverse));
	}

	cbe->e_time = shaderstate.curtime = r_refdef.time - shaderstate.curentity->shaderTime;

	cbe->e_unlit_exposure = (r_refdef.flags & RDF_NOWORLDMODEL) ? 1 : r_autoexposure_sky.value;
	VectorCopy(e->light_dir, cbe->e_light_dir);		cbe->e_noshadowrecv = VKBE_NoShadowRecv(e);
	cbe->pad3 = 0;
	VKBE_EntityLightUniforms(cbe, e);

	for (i = 0; i < MAXRLIGHTMAPS ; i++)
	{
		//FIXME: this is fucked, the batch isn't known yet.
		#if 0
		extern cvar_t gl_overbright;
		unsigned char s = shaderstate.curbatch?shaderstate.curbatch->lmlightstyle[i]:0;
		float sc;
		if (s == 255)
		{
			if (i == 0)
			{
				if (shaderstate.curentity->model && shaderstate.curentity->model->engineflags & MDLF_NEEDOVERBRIGHT)
					sc = (1<<bound(0, gl_overbright.ival, 2)) * shaderstate.identitylighting;
				else
					sc = shaderstate.identitylighting;
				cbe->e_lmscale[i][0] = sc;
				cbe->e_lmscale[i][1] = sc;
				cbe->e_lmscale[i][2] = sc;
				cbe->e_lmscale[i][3] = 1;
				i++;
			}
			for (; i < MAXRLIGHTMAPS ; i++)
			{
				cbe->e_lmscale[i][0] = 0;
				cbe->e_lmscale[i][1] = 0;
				cbe->e_lmscale[i][2] = 0;
				cbe->e_lmscale[i][3] = 1;
			}
			break;
		}
		#else
		float sc = 1;
		#endif
		if (shaderstate.curentity->model && shaderstate.curentity->model->engineflags & MDLF_NEEDOVERBRIGHT)
			sc = (1<<bound(0, gl_overbright.ival, 2)) * shaderstate.identitylighting;
		else
			sc = shaderstate.identitylighting;
//		sc *= d_lightstylevalue[s]/256.0f;

		Vector4Set(cbe->e_lmscale[i], sc, sc, sc, 1);
	}

	{
		static unsigned int top = ~0u, bottom = ~0u, frame;
		static vec3_t topc, bottomc;	//FTESurf Patch 2768: nearly always the last prop's
		if (e->topcolour != top || frame != host_framecount)
			R_FetchPlayerColour(top = e->topcolour, topc);
		if (e->bottomcolour != bottom || frame != host_framecount)
			R_FetchPlayerColour(bottom = e->bottomcolour, bottomc);
		frame = host_framecount;
		VectorCopy(topc, cbe->e_uppercolour);		cbe->pad4 = 0;
		VectorCopy(bottomc, cbe->e_lowercolour);
	}
	VectorCopy(e->glowmod, cbe->e_glowmod);
	cbe->source_lightmap = r_lightmap.value;
	cbe->source_envscale = VKBE_SourceEnvScale();
	if (shaderstate.flags & BEF_FORCECOLOURMOD)
		Vector4Copy(e->shaderRGBAf, cbe->e_colourident);
	else
		Vector4Set(cbe->e_colourident, 1, 1, 1, e->shaderRGBAf[3]);

	R_ExposedFogColour(cbe->w_fogcolours);
	cbe->w_fogcolours[3] = r_refdef.globalfog.alpha;

	cbe->w_fogdensity = r_refdef.globalfog.density;
	cbe->w_fogdepthbias = r_refdef.globalfog.depthbias;
	VKBE_FogRadial(cbe->w_fogradial);
	{	//FTESurf Patch 2181: GL's GLBE_FogSource (P2173)
		extern cvar_t r_fog_source, r_fog_linear, r_snowcover, r_snowcover_slope;
		const qboolean source = r_worldentity.model && (r_worldentity.model->engineflags & MDLF_SOURCEBSP);
		// Seasonal coverage changes at runtime. Don't specialize a new world
		// pipeline for every value or change the layout of existing blobs.
		Vector4Set(cbe->w_fogsource, (source && r_fog_source.ival && r_fog_linear.ival) ? 1 : 0,
			r_snowcover.value, r_snowcover_slope.vec4[0], r_snowcover_slope.vec4[1]);
	}
	VKBE_RampwearUniforms(cbe);
	VKBE_KnifeUniforms(cbe);
	memcpy(cbe->w_user, r_refdef.userdata, sizeof(cbe->w_user));
	// ftetransform maps GL-style clip depth into Vulkan's [0, 1]. For a
	// non-oblique perspective view, device Z = x + y / forward distance.
	// Water in a portal decodes the child's depth, not the portal's oblique depth.
	{
		const float *depthproj = BE_InPortalTarget() ? r_refdef.m_projection_noclip : r_refdef.m_projection_std;
		cbe->w_depthprojection[0] = (1.0f - depthproj[10]) * 0.5f;
		cbe->w_depthprojection[1] = depthproj[14] * 0.5f;
	}
	{	//FTESurf Patch 2200: GL vertexlit reads the cvar as a uniform, the game sets it per map
		extern cvar_t r_shadows_vhvsun;
		static const cvar_t *detaildist;	//FTESurf Patch 2849: the hl2 plugin's, mod_vbsp.c VBSP_DetailDraw culls by the same number
		if (!detaildist)
			detaildist = Cvar_FindVar("hl2_detail_dist");
		Vector4Set(cbe->w_vhvsun, r_shadows_vhvsun.vec4[0], r_shadows_vhvsun.vec4[1], r_shadows_vhvsun.vec4[2],
			detaildist ? bound(0.25f, detaildist->value, 8) : 1);
	}
	if (vkbe_taa.active)
	{	//FTESurf Patch 2203
		memcpy(cbe->m_taareproj, vkbe_taa.reproj, sizeof(cbe->m_taareproj));
		memcpy(cbe->m_taareprojfar, vkbe_taa.reprojfar, sizeof(cbe->m_taareprojfar));
		Vector4Copy(vkbe_taa.params, cbe->e_taaparams);
		Vector4Copy(vkbe_taa.size, cbe->e_taasize);
	}
#ifdef GLQUAKE
	else if (!r_refdef.recurse && sourcewaterview && vk_water_history.turns)
	{
		// The water and temporal post programs never share a draw. No UBO ABI change.
		unsigned int turns = vk_water_history.turns;
		if (turns & SHADER_HASREFRACTDEPTH)
			memcpy(cbe->m_taareproj, vk_water_history.refract.turn, sizeof(cbe->m_taareproj));
		if (turns & SHADER_HASREFLECT)
			memcpy(cbe->m_taareprojfar, vk_water_history.reflect.turn, sizeof(cbe->m_taareprojfar));
		Vector4Set(cbe->e_taaparams, !!(turns & SHADER_HASREFRACTDEPTH), !!(turns & SHADER_HASREFLECT),
			(turns & SHADER_HASREFRACTDEPTH) && vk_water_history.refract.shifted,
			(turns & SHADER_HASREFLECT) && vk_water_history.reflect.shifted);
	}
#endif
	else
		Vector4Set(cbe->e_taaparams, 0, 0, 0, 0);
	{	//FTESurf Patch 2929
		extern cvar_t r_cheapwaterstart, r_cheapwaterend, r_bloom_mapscale;
		Vector4Set(cbe->w_mapsettings, r_cheapwaterstart.value, r_cheapwaterend.value, r_bloom_mapscale.value, 0);
	}
	Vector4Set(cbe->w_source_sunlm, 0, 0, 0, 1);
#ifdef RTLIGHTS
	if (cl.worldmodel && cl.worldmodel->fromgame == fg_new)
	{
		extern cvar_t r_shadows_sunlm;
		VectorCopy(r_shadows_sunlm.vec4, cbe->w_source_sunlm);
		cbe->w_source_sunlm[3] = 1 << bound(0, gl_overbright.ival, 2);
	}
#endif
	memset(cbe->snow_settings, 0, sizeof(cbe->snow_settings));
	if (mod && (!strcmp(mod->name, "models/christmas/flakes16.iqm") ||
	            !strcmp(mod->name, "models/christmas/flakes.iqm") || !strcmp(mod->name, "models/snow/flakes.iqm")))
		VKBE_SnowUniforms(cbe);

	/*ndr = (e->flags & RF_DEPTHHACK)?0.333:1;
	if (ndr != shaderstate.rc.depthrange)
	{
		VkViewport viewport;
		shaderstate.rc.depthrange = ndr;

		viewport.x = r_refdef.pxrect.x;
		viewport.y = r_refdef.pxrect.y;
		viewport.width = r_refdef.pxrect.width;
		viewport.height = r_refdef.pxrect.height;
		viewport.minDepth = 0;
		viewport.maxDepth = ndr;
		vkCmdSetViewport(vk.rendertarg->cbuf, 0, 1, &viewport);
	}*/
}

static void BE_RotateForEntity (const entity_t *fte_restrict e, const model_t *fte_restrict mod)
{
	VKBE_WriteEntity(e, mod, NULL);
}

static void VKBE_PrepareBatch(batch_t *batch)
{
	shader_t *shader = batch->shader;
	unsigned int bf;
	shaderstate.nummeshes = batch->meshes - batch->firstmesh;
	if (!shaderstate.nummeshes)
		return;
	shaderstate.curbatch = batch;
	shaderstate.batchvbo = batch->vbo;
	shaderstate.meshlist = batch->mesh + batch->firstmesh;
	shaderstate.curshader = shader->remapto;
	bf = batch->flags | shaderstate.forcebeflags;
	if (shaderstate.curentity != batch->ent || shaderstate.flags != bf)
	{
		shaderstate.flags = bf;
		BE_RotateForEntity(batch->ent, batch->ent->model);
		shaderstate.curtime = r_refdef.time - shaderstate.curentity->shaderTime;
	}
	if (batch->skin)
		shaderstate.curtexnums = batch->skin;
	else if (shader->numdefaulttextures)
		shaderstate.curtexnums = shader->defaulttextures + ((int)(shader->defaulttextures_fps * shaderstate.curtime) % shader->numdefaulttextures);
	else
		shaderstate.curtexnums = shader->defaulttextures;
}

//FTESurf Patch 2303: gl_backend.c's GLBE_WireKind. Vulkan draws only the parts turned on, in the wireframe
//program's own colour (the per-part colours, width and smoothing are OpenGL's).
static int VKBE_WireKind(const batch_t *b)
{
	const entity_t *e = b ? b->ent : NULL;
	if (b && (b->flags & BEF_PARTICLE))	//FTESurf Patch 2325
		return R_WF_PARTICLE;
	if (e && (e->flags & RF_WEAPONMODEL))
		return R_WF_VMODEL;
	if (b && (b->flags & BEF_DISPLACEMENT))
		return R_WF_DISP;
	if (e && e->model && e->model->type == mod_brush)
		return (b && b->texture) ? R_WF_BRUSH : R_WF_OTHER;
	if (e && e->model && e->model->type != mod_sprite)
		return R_WF_MODEL;
	if (e && e->model)	//FTESurf Patch 2325: a sprite
		return R_WF_SPRITE;
	return R_WF_OTHER;
}

void VKBE_SubmitBatch(batch_t *batch)
{
	if (shaderstate.mode == BEM_WIREFRAME && !R_WireframeMode(VKBE_WireKind(batch)))
		return;
	VKBE_PrepareBatch(batch);
	if (!shaderstate.nummeshes)
		return; // Empty batches did not replace the previous shader or mesh state.
	BE_DrawMeshChain_Internal();
}

void VKBE_DrawMesh_List(shader_t *shader, int nummeshes, mesh_t **meshlist, vbo_t *vbo, texnums_t *texnums, unsigned int beflags)
{
	shaderstate.curbatch = &shaderstate.dummybatch;
	shaderstate.batchvbo = vbo;
	shaderstate.curshader = shader->remapto;
	if (texnums)
		shaderstate.curtexnums = texnums;
	else if (shader->numdefaulttextures)
		shaderstate.curtexnums = shader->defaulttextures + ((int)(shader->defaulttextures_fps * shaderstate.curtime) % shader->numdefaulttextures);
	else
		shaderstate.curtexnums = shader->defaulttextures;
	shaderstate.meshlist = meshlist;
	shaderstate.nummeshes = nummeshes;
	shaderstate.flags = beflags | shaderstate.forcebeflags;

	BE_DrawMeshChain_Internal();
}

void VKBE_DrawMesh_Single(shader_t *shader, mesh_t *meshchain, vbo_t *vbo, unsigned int beflags)
{
	shaderstate.curbatch = &shaderstate.dummybatch;
	shaderstate.batchvbo = vbo;
	shaderstate.curtime = realtime;
	shaderstate.curshader = shader->remapto;
	if (shader->numdefaulttextures)
		shaderstate.curtexnums = shader->defaulttextures + ((int)(shader->defaulttextures_fps * shaderstate.curtime) % shader->numdefaulttextures);
	else
		shaderstate.curtexnums = shader->defaulttextures;
	shaderstate.meshlist = &meshchain;
	shaderstate.nummeshes = 1;
	shaderstate.flags = beflags | shaderstate.forcebeflags;

	BE_DrawMeshChain_Internal();
}

void VKBE_RT_Destroy(struct vk_rendertarg *targ)
{
	if (targ->altframebuffer)	//FTESurf Patch 2460
		vkDestroyFramebuffer(vk.device, targ->altframebuffer, vkallocationcb);
	if (vk_currentrender_owner == targ)
		vk_currentrender_owner = NULL;
	if (targ->framebuffer)
	{
		vkDestroyFramebuffer(vk.device, targ->framebuffer, vkallocationcb);
		VK_DestroyVkTexture(&targ->depth);
		VK_DestroyVkTexture(&targ->mscolour);
		if (targ->externalimage)
			targ->colour.image = VK_NULL_HANDLE; // own the view, not the imported image
		VK_DestroyVkTexture(&targ->colour);
	}
	memset(targ, 0, sizeof(*targ));
}


struct vkbe_rtpurge
{
	VkFramebuffer framebuffer;
	vk_image_t colour;
	vk_image_t mscolour;
	vk_image_t depth;
};
static void VKBE_RT_Purge(void *ptr)
{
	struct vkbe_rtpurge *ctx = ptr;
	vkDestroyFramebuffer(vk.device, ctx->framebuffer, vkallocationcb);
	VK_DestroyVkTexture(&ctx->depth);
	VK_DestroyVkTexture(&ctx->mscolour);
	VK_DestroyVkTexture(&ctx->colour);
}
#define VKBE_RT_COLOUR_USAGE (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)
#define VKBE_RT_INTERNAL_COLOUR_USAGE (VKBE_RT_COLOUR_USAGE | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)	//P2460: TRANSFER_DST, a traded image may take a copy later

// Limits for a single-sample, linearly sampled RGBA8 target allocated by VKBE_RT_Gen.
VkExtent2D VKBE_RT_RGBA8Extent(void)
{
	const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
		VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
	VkFormatProperties features;
	VkImageFormatProperties image;

	vkGetPhysicalDeviceFormatProperties(vk.gpu, VK_FORMAT_R8G8B8A8_UNORM, &features);
	if ((features.optimalTilingFeatures & needed) != needed ||
		vkGetPhysicalDeviceImageFormatProperties(vk.gpu, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D,
			VK_IMAGE_TILING_OPTIMAL, VKBE_RT_INTERNAL_COLOUR_USAGE, 0, &image) != VK_SUCCESS ||
		!(image.sampleCounts & VK_SAMPLE_COUNT_1_BIT))
		return (VkExtent2D){0, 0};
	return (VkExtent2D){image.maxExtent.width, image.maxExtent.height};
}

//VKBE_RT2D_Bound's targets, below. The depth is also the one of every full-screen pass's target (rt.flat, FTESurf Patch 3018):
//nothing tests or writes it there, a render pass only has to have one.
struct vk_rt2d_s;
static struct
{
	struct vk_rt2d_s *list;
	struct vk_rt2d_s *active;
	vk_image_t depth;
	unsigned int depthgen;	//bumped when the shared depth is replaced; older framebuffers are rebuilt
} vk_rt2d;
static qboolean VKBE_RT2D_Depth(uint32_t width, uint32_t height);

void VKBE_RT_Gen(struct vk_rendertarg *targ, vk_image_t *colour, uint32_t width, uint32_t height, qboolean clear, unsigned int flags)
{
	//sooooo much work...
	VkImageCreateInfo colour_imginfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkImageCreateInfo mscolour_imginfo;
	VkImageCreateInfo depth_imginfo;
	struct vkbe_rtpurge *purge;
	static VkClearValue clearvalues[3];
	const VkSampleCountFlagBits mscolour_samples = (targ->rpassflags & RP_MULTISAMPLE) ? vk.multisamplebits : 0;
	qboolean flat = false;	//FTESurf Patch 3018
	const VkFormat colourformat = colour ? colour->vkformat :
		(targ->rpassflags & RP_FP16) ? VK_FORMAT_R16G16B16A16_SFLOAT :
		(targ->rpassflags & RP_RGB10) ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 :
		(targ->rpassflags & RP_RGBA8) ? VK_FORMAT_R8G8B8A8_UNORM : vk.backbufformat;

	if (colour)
	{	//override the width+height if we already have an image to draw to.
		width = colour->width;
		height = colour->height;
	}

	targ->restartinfo.clearValueCount = 3;
	targ->depthcleared = true;	//will be once its activated.
	if (targ->flat && !colour && !(targ->rpassflags & RP_MULTISAMPLE) && width && height)
		flat = VKBE_RT2D_Depth(width, height);

	if (targ->width == width && targ->height == height && targ->q_colour.flags == flags &&
		targ->colour.vkformat == colourformat && targ->mscolour_samples == mscolour_samples &&
		(flat ? targ->flatgen == vk_rt2d.depthgen : !targ->flatgen) &&
		(!mscolour_samples) == (targ->mscolour.image == VK_NULL_HANDLE))
	{
		if ((colour && colour->image == targ->colour.image) || (!colour && !targ->externalimage))
		{
			if (width == 0 || height == 0)
				targ->restartinfo.renderPass = VK_NULL_HANDLE;	//illegal combination used for destruction.
			else if (clear || targ->firstuse)
				targ->restartinfo.renderPass = VK_GetRenderPass(RP_FULLCLEAR|targ->rpassflags);
			else
				targ->restartinfo.renderPass = VK_GetRenderPass(RP_DEPTHCLEAR|targ->rpassflags);	//don't care
			return;	//no work to do.
		}
	}

	VKBE_RT_DropAlt(targ);	//FTESurf Patch 2460: its views are going
	if (targ->framebuffer || targ->externalimage)
	{	//schedule the old one to be destroyed at the end of the current frame. DIE OLD ONE, DIE!
		purge = VK_AtFrameEnd(VKBE_RT_Purge, NULL, sizeof(*purge));
		purge->framebuffer = targ->framebuffer; 
		purge->colour = targ->colour;
		if (targ->externalimage)
			purge->colour.image = VK_NULL_HANDLE;
		purge->mscolour = targ->mscolour;
		purge->depth = targ->depth;
		memset(&targ->colour, 0, sizeof(targ->colour));
		memset(&targ->mscolour, 0, sizeof(targ->mscolour));
		memset(&targ->depth, 0, sizeof(targ->depth));
		targ->framebuffer = VK_NULL_HANDLE;
	}

	targ->externalimage = !!colour;
	targ->q_colour.vkimage = &targ->colour;
	targ->q_depth.vkimage = &targ->depth;
	targ->q_colour.status = TEX_LOADED;
	targ->q_colour.width = width;
	targ->q_colour.height = height;
	targ->q_colour.flags = flags;

	targ->width = width;
	targ->height = height;

	targ->flatgen = flat ? vk_rt2d.depthgen : 0;
	if (width == 0 && height == 0)
	{
		targ->mscolour_samples = 0;
		targ->restartinfo.renderPass = VK_NULL_HANDLE;
		return;	//destroyed
	}
	if (targ->externalimage)
	{
		VkFormat old = vk.backbufformat;
		colour_imginfo.format = vk.backbufformat = colour->vkformat;
		targ->rpassflags |= RP_VR;
		targ->restartinfo.renderPass = VK_GetRenderPass(RP_FULLCLEAR|targ->rpassflags);

		vk.backbufformat = old;
	}
	else
	{
		targ->rpassflags &= ~RP_VR;
		targ->restartinfo.renderPass = VK_GetRenderPass(RP_FULLCLEAR|targ->rpassflags);

		colour_imginfo.format = colourformat;
	}
	targ->colour.vkformat = colour_imginfo.format;
	colour_imginfo.flags = 0;
	colour_imginfo.imageType = VK_IMAGE_TYPE_2D;
	colour_imginfo.extent.width = width;
	colour_imginfo.extent.height = height;
	colour_imginfo.extent.depth = 1;
	colour_imginfo.mipLevels = 1;
	colour_imginfo.arrayLayers = 1;
	//colour buffer is always 1 sample. if multisampling then we have a hidden 'mscolour' image that is paired with the depth, resolving to the 'colour' image.
	colour_imginfo.samples = VK_SAMPLE_COUNT_1_BIT;
	colour_imginfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	colour_imginfo.usage = targ->externalimage ? VKBE_RT_COLOUR_USAGE : VKBE_RT_INTERNAL_COLOUR_USAGE;
	colour_imginfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	colour_imginfo.queueFamilyIndexCount = 0;
	colour_imginfo.pQueueFamilyIndices = NULL;
	colour_imginfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (targ->shared && !targ->externalimage)
		VK_LateWarp2_Share(&colour_imginfo);	//FTESurf Patch 2700
	if (targ->externalimage)
	{
		targ->colour.image = colour->image;
	}
	else
	{
		VkAssert(vkCreateImage(vk.device, &colour_imginfo, vkallocationcb, &targ->colour.image));
		targ->colour.usage = colour_imginfo.usage;	//FTESurf Patch 2460: VKBE_SwapCurrentRender checks it
		DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)targ->colour.image,
			targ == &shaderstate.water[r_refdef.recurse].reflection ? "Water Reflection Colour" :
			targ == &shaderstate.water[r_refdef.recurse].refraction ? "Water Refraction Colour" : "RT Colour");
	}

	depth_imginfo = colour_imginfo;
	depth_imginfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	depth_imginfo.queueFamilyIndexCount = 0;
	depth_imginfo.pQueueFamilyIndices = NULL;
	depth_imginfo.format = vk.depthformat;
	depth_imginfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
	if (targ->rpassflags&RP_MULTISAMPLE)
	{
		mscolour_imginfo = colour_imginfo;
		depth_imginfo.samples = mscolour_imginfo.samples = mscolour_samples;
		VkAssert(vkCreateImage(vk.device, &mscolour_imginfo, vkallocationcb, &targ->mscolour.image));
		DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)targ->mscolour.image, "RT MS Colour");
		VK_AllocateTargetMemory(&targ->mscolour);
	}
	depth_imginfo.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;	//vk_init.c VK_SceneDepthKeep copies the scene's, P2490 screen water any
	if (!flat)
	{
		VkAssert(vkCreateImage(vk.device, &depth_imginfo, vkallocationcb, &targ->depth.image));
		targ->depth.usage = depth_imginfo.usage;	//P2490: VKBE_CopyScreenDepth checks it
		DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)targ->depth.image,
			targ == &shaderstate.water[r_refdef.recurse].reflection ? "Water Reflection Depth" :
			targ == &shaderstate.water[r_refdef.recurse].refraction ? "Water Refraction Depth" : "RT Depth");
	}

	if (targ->externalimage)	//an external image is assumed to already have memory bound. don't allocate it elsewhere.
		memset(&targ->colour.mem, 0, sizeof(targ->colour.mem));
	else
		VK_AllocateTargetMemory(&targ->colour);
	if (!flat)
		VK_AllocateTargetMemory(&targ->depth);

	{
		VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
		ivci.components.r = VK_COMPONENT_SWIZZLE_R;
		ivci.components.g = VK_COMPONENT_SWIZZLE_G;
		ivci.components.b = VK_COMPONENT_SWIZZLE_B;
		ivci.components.a = VK_COMPONENT_SWIZZLE_A;
		ivci.subresourceRange.baseMipLevel = 0;
		ivci.subresourceRange.levelCount = 1;
		ivci.subresourceRange.baseArrayLayer = 0;
		ivci.subresourceRange.layerCount = 1;
		ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
		ivci.flags = 0;

		ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		ivci.format = colour_imginfo.format;
		ivci.image = targ->colour.image;
		VkAssert(vkCreateImageView(vk.device, &ivci, vkallocationcb, &targ->colour.view));

		if (targ->rpassflags&RP_MULTISAMPLE)
		{
			ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			ivci.format = mscolour_imginfo.format;
			ivci.image = targ->mscolour.image;
			VkAssert(vkCreateImageView(vk.device, &ivci, vkallocationcb, &targ->mscolour.view));
		}

		ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		ivci.format = depth_imginfo.format;
		ivci.image = targ->depth.image;
		if (!flat)
			VkAssert(vkCreateImageView(vk.device, &ivci, vkallocationcb, &targ->depth.view));
	}

	{
		VkSamplerCreateInfo lmsampinfo = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
		lmsampinfo.minFilter = lmsampinfo.magFilter = (flags&IF_NEAREST)?VK_FILTER_NEAREST:VK_FILTER_LINEAR;
		lmsampinfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
		lmsampinfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		lmsampinfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		lmsampinfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		lmsampinfo.mipLodBias = 0.0;
		lmsampinfo.anisotropyEnable = VK_FALSE;
		lmsampinfo.maxAnisotropy = 1.0;
		lmsampinfo.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
		lmsampinfo.minLod = 0;
		lmsampinfo.maxLod = 0;
		lmsampinfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
		lmsampinfo.unnormalizedCoordinates = VK_FALSE;

		lmsampinfo.compareEnable = VK_FALSE;
		VK_CreateSamplerInfo(&lmsampinfo, &targ->colour);

		// Water and r_taa (FTESurf Patch 2203, the scene target's) read raw depth, not a shadow comparison; no
		// VKBE_RT_Gen target's depth feeds a sampler2DShadow (shadow maps make their own). Depth formats are not
		// required to support linear filtering.
		lmsampinfo.minFilter = lmsampinfo.magFilter = VK_FILTER_NEAREST;
		lmsampinfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		if (!flat)
			VK_CreateSamplerInfo(&lmsampinfo, &targ->depth);
	}

	targ->colour.layout = VK_IMAGE_LAYOUT_UNDEFINED;
	targ->mscolour.layout = VK_IMAGE_LAYOUT_UNDEFINED;
	targ->depth.layout = VK_IMAGE_LAYOUT_UNDEFINED;

	{
		VkFramebufferCreateInfo fbinfo = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
		VkImageView attachments[3] = {targ->colour.view, flat ? vk_rt2d.depth.view : targ->depth.view, targ->mscolour.view};	//the shared one may be larger
		fbinfo.flags = 0;
		fbinfo.renderPass = targ->restartinfo.renderPass;
		fbinfo.attachmentCount = (targ->rpassflags&RP_MULTISAMPLE)?3:2;
		fbinfo.pAttachments = attachments;
		fbinfo.width = width;
		fbinfo.height = height;
		fbinfo.layers = 1;
		VkAssert(vkCreateFramebuffer(vk.device, &fbinfo, vkallocationcb, &targ->framebuffer));
	}

	targ->mscolour_samples = mscolour_samples;
	targ->restartinfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	targ->restartinfo.pNext = NULL;
	targ->restartinfo.framebuffer = targ->framebuffer;
	targ->restartinfo.renderArea.offset.x = 0;
	targ->restartinfo.renderArea.offset.y = 0;
	targ->restartinfo.renderArea.extent.width = width;
	targ->restartinfo.renderArea.extent.height = height;
	targ->restartinfo.pClearValues = clearvalues;
	clearvalues[1].depthStencil.depth = 1;
}

struct vkbe_rtpurge_cube
{
	vk_image_t colour;
	vk_image_t depth;
	struct
	{
		VkFramebuffer framebuffer;
		VkImageView iv[2];
	} face[6];
};
static void VKBE_RT_Purge_Cube(void *ptr)
{
	uint32_t f;
	struct vkbe_rtpurge_cube *ctx = ptr;
	for (f = 0; f < 6; f++)
	{
		vkDestroyFramebuffer(vk.device, ctx->face[f].framebuffer, vkallocationcb);
		vkDestroyImageView(vk.device, ctx->face[f].iv[0], vkallocationcb);
		vkDestroyImageView(vk.device, ctx->face[f].iv[1], vkallocationcb);
	}
	// The cube creates these samplers itself, not from the shared image sampler cache.
	vkDestroySampler(vk.device, ctx->depth.sampler, NULL);
	vkDestroySampler(vk.device, ctx->colour.sampler, NULL);
	VK_DestroyVkTexture(&ctx->depth);
	VK_DestroyVkTexture(&ctx->colour);
}
//generate a cubemap-compatible 2d array, set up 6 render targets that render to their own views
void VKBE_RT_Gen_Cube(struct vk_rendertarg_cube *targ, uint32_t size)
{
	VkImageCreateInfo colour_imginfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkImageCreateInfo depth_imginfo;
	struct vkbe_rtpurge_cube *purge;
	uint32_t f;
	static VkClearValue clearvalues[2];

	if (targ->size == size)
		return;

	if (targ->size)
	{	//schedule the old one to be destroyed at the end of the current frame. DIE OLD ONE, DIE!
		purge = VK_AtFrameEnd(VKBE_RT_Purge_Cube, NULL, sizeof(*purge));
		for (f = 0; f < 6; f++)
		{
			purge->face[f].framebuffer = targ->face[f].framebuffer;
			targ->face[f].framebuffer = VK_NULL_HANDLE;
			purge->face[f].iv[0] = targ->face[f].colour.view;
			purge->face[f].iv[1] = targ->face[f].depth.view;
			targ->face[f].colour.view = VK_NULL_HANDLE;
			targ->face[f].depth.view = VK_NULL_HANDLE;
		}
		purge->colour = targ->colour;
		purge->depth = targ->depth;
		memset(&targ->colour, 0, sizeof(targ->colour));
		memset(&targ->depth, 0, sizeof(targ->depth));
	}

	targ->size = size;
	targ->q_colour.status = size ? TEX_LOADED : TEX_NOTLOADED;
	if (!size)
		return;

	targ->q_colour.vkimage = &targ->colour;
	targ->q_depth.vkimage = &targ->depth;

	colour_imginfo.format = VK_FORMAT_R8G8B8A8_UNORM;
	colour_imginfo.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
	colour_imginfo.imageType = VK_IMAGE_TYPE_2D;
	colour_imginfo.extent.width = size;
	colour_imginfo.extent.height = size;
	colour_imginfo.extent.depth = 1;
	colour_imginfo.mipLevels = 1;
	colour_imginfo.arrayLayers = 6;
	colour_imginfo.samples = VK_SAMPLE_COUNT_1_BIT;
	colour_imginfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	colour_imginfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
	colour_imginfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	colour_imginfo.queueFamilyIndexCount = 0;
	colour_imginfo.pQueueFamilyIndices = NULL;
	colour_imginfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VkAssert(vkCreateImage(vk.device, &colour_imginfo, vkallocationcb, &targ->colour.image));
	DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)targ->colour.image, "RT Cube Colour");

	depth_imginfo = colour_imginfo;
	depth_imginfo.format = vk.depthformat;
	depth_imginfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
	VkAssert(vkCreateImage(vk.device, &depth_imginfo, vkallocationcb, &targ->depth.image));
	DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)targ->depth.image, "RT Cube Depth");

	VK_AllocateTargetMemory(&targ->colour);
	VK_AllocateTargetMemory(&targ->depth);

//		set_image_layout(vk.frame->cbuf, targ->colour.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
//		set_image_layout(vk.frame->cbuf, targ->depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

	//public sampler
	{
		VkSamplerCreateInfo lmsampinfo = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
		lmsampinfo.minFilter = lmsampinfo.magFilter = VK_FILTER_LINEAR;
		lmsampinfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
		lmsampinfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		lmsampinfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		lmsampinfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		lmsampinfo.mipLodBias = 0.0;
		lmsampinfo.anisotropyEnable = VK_FALSE;
		lmsampinfo.maxAnisotropy = 1.0;
		lmsampinfo.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
		lmsampinfo.minLod = 0;
		lmsampinfo.maxLod = 0;
		lmsampinfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
		lmsampinfo.unnormalizedCoordinates = VK_FALSE;

		lmsampinfo.compareEnable = VK_FALSE;
		VkAssert(vkCreateSampler(vk.device, &lmsampinfo, NULL, &targ->colour.sampler));

		lmsampinfo.compareEnable = VK_TRUE;
		VkAssert(vkCreateSampler(vk.device, &lmsampinfo, NULL, &targ->depth.sampler));
	}

	//public cubemap views
	{
		VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
		ivci.components.r = VK_COMPONENT_SWIZZLE_R;
		ivci.components.g = VK_COMPONENT_SWIZZLE_G;
		ivci.components.b = VK_COMPONENT_SWIZZLE_B;
		ivci.components.a = VK_COMPONENT_SWIZZLE_A;
		ivci.subresourceRange.baseMipLevel = 0;
		ivci.subresourceRange.levelCount = 1;
		ivci.subresourceRange.baseArrayLayer = 0;
		ivci.subresourceRange.layerCount = 6;
		ivci.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
		ivci.flags = 0;

		ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		ivci.format = colour_imginfo.format;
		ivci.image = targ->colour.image;
		VkAssert(vkCreateImageView(vk.device, &ivci, vkallocationcb, &targ->colour.view));
		targ->colour.type = PTI_CUBE;

		ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		ivci.format = depth_imginfo.format;
		ivci.image = targ->depth.image;
		VkAssert(vkCreateImageView(vk.device, &ivci, vkallocationcb, &targ->depth.view));
		targ->depth.type = PTI_CUBE;
	}

	for (f = 0; f < 6; f++)
	{
		targ->face[f].width = targ->face[f].height = size;
		targ->face[f].rpassflags = RP_RGBA8;
		targ->face[f].cubeface = f + 1;
		targ->face[f].colour.image = targ->colour.image;	//borrowed layer of the cube image

		//per-face view for the framebuffer
		{
			VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
			ivci.components.r = VK_COMPONENT_SWIZZLE_R;
			ivci.components.g = VK_COMPONENT_SWIZZLE_G;
			ivci.components.b = VK_COMPONENT_SWIZZLE_B;
			ivci.components.a = VK_COMPONENT_SWIZZLE_A;
			ivci.subresourceRange.baseMipLevel = 0;
			ivci.subresourceRange.levelCount = 1;
			ivci.subresourceRange.baseArrayLayer = f;
			ivci.subresourceRange.layerCount = 1;
			ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
			ivci.flags = 0;

			ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			ivci.format = colour_imginfo.format;
			ivci.image = targ->colour.image;
			VkAssert(vkCreateImageView(vk.device, &ivci, vkallocationcb, &targ->face[f].colour.view));

			ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
			ivci.format = depth_imginfo.format;
			ivci.image = targ->depth.image;
			VkAssert(vkCreateImageView(vk.device, &ivci, vkallocationcb, &targ->face[f].depth.view));
		}

		targ->colour.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		targ->depth.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;

		{
			VkFramebufferCreateInfo fbinfo = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
			VkImageView attachments[2] = {targ->face[f].colour.view, targ->face[f].depth.view};
			fbinfo.flags = 0;
			fbinfo.renderPass = VK_GetRenderPass(RP_FULLCLEAR|targ->face[f].rpassflags);
			fbinfo.attachmentCount = countof(attachments);
			fbinfo.pAttachments = attachments;
			fbinfo.width = size;
			fbinfo.height = size;
			fbinfo.layers = 1;
			VkAssert(vkCreateFramebuffer(vk.device, &fbinfo, vkallocationcb, &targ->face[f].framebuffer));
		}

		targ->face[f].restartinfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		targ->face[f].restartinfo.pNext = NULL;
		targ->face[f].restartinfo.framebuffer = targ->face[f].framebuffer;
		targ->face[f].restartinfo.renderArea.offset.x = 0;
		targ->face[f].restartinfo.renderArea.offset.y = 0;
		targ->face[f].restartinfo.renderArea.extent.width = size;
		targ->face[f].restartinfo.renderArea.extent.height = size;
		targ->face[f].restartinfo.pClearValues = clearvalues;
	}
	clearvalues[1].depthStencil.depth = 1;
}

VkImageAspectFlags VKBE_DepthAspect(void)
{	//layout barriers on a combined depth/stencil image name both aspects
	if (vk.depthformat == VK_FORMAT_D16_UNORM_S8_UINT || vk.depthformat == VK_FORMAT_D24_UNORM_S8_UINT || vk.depthformat == VK_FORMAT_D32_SFLOAT_S8_UINT)
		return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	return VK_IMAGE_ASPECT_DEPTH_BIT;
}

// Ordinary offscreen targets own the colour texture later passes sample.
// Cube faces, imported VR images and the swapchain are tracked separately.
static qboolean BE_RTSampledColour(const struct vk_rendertarg *targ)
{
	return targ->q_colour.vkimage == &targ->colour &&
		!(targ->rpassflags & (RP_PRESENTABLE | RP_VR));
}

void VKBE_RT_Begin(struct vk_rendertarg *targ)
{
	VkRenderPassBeginInfo begin;
	if (vk.rendertarg == targ)
		return;

	r_refdef.pxrect.x = 0;
	r_refdef.pxrect.y = 0;
	r_refdef.pxrect.width = targ->width;
	r_refdef.pxrect.height = targ->height;
	r_refdef.pxrect.maxheight = targ->height;

	vid.fbpwidth = targ->width;
	vid.fbpheight = targ->height;

#if 0
	targ->cbuf = vk.rendertarg->cbuf;
	if (vk.rendertarg)
		vkCmdEndRenderPass(vk.rendertarg->cbuf);
#else
	VKBE_ForgetBound();
	targ->cbuf = VK_AllocFrameCBuf();

	{
		VkCommandBufferBeginInfo begininf = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
		VkCommandBufferInheritanceInfo inh = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
		begininf.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		begininf.pInheritanceInfo = &inh;
		inh.renderPass = VK_NULL_HANDLE;	//unused
		inh.subpass = 0;					//unused
		inh.framebuffer = VK_NULL_HANDLE;	//unused
		inh.occlusionQueryEnable = VK_FALSE;
		inh.queryFlags = 0;
		inh.pipelineStatistics = 0;
		VkAssert(vkBeginCommandBuffer(targ->cbuf, &begininf));
		VKBE_ResetPushState();
		VK_CardMark(targ->cbuf, targ->name ? targ->name : "a picture");	//FTESurf Patch 3017
	}
#endif

	targ->prevtarg = vk.rendertarg;
	vk.rendertarg = targ;

	VKBE_SelectMode(shaderstate.mode);

	if (vk.frame && vk.frame->profiletarget == targ)
	{
		vkCmdResetQueryPool(targ->cbuf, vk.frame->profilepool, 2, 2);
		vkCmdResetQueryPool(targ->cbuf, vk.frame->profilepool, VK_PROFILE_SCENE_FIRST, 2 * VK_PROFILE_SCENE_STAGES);
		vkCmdWriteTimestamp(targ->cbuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, vk.frame->profilepool, 2);
	}
	begin = targ->restartinfo;
	if (targ->cubeface)
	{
		// Each capture replaces the whole layer. Wait for earlier sampling and
		// attachment writes before the clear pass discards the old contents.
		const VkPipelineStageFlags attachments = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
			VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		vkCmdPipelineBarrier(targ->cbuf, attachments | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			attachments, 0, 0, NULL, 0, NULL, 0, NULL);
		begin.renderPass = VK_GetRenderPass(RP_FULLCLEAR | targ->rpassflags);
		begin.clearValueCount = 2;
		//FTESurf Patch 2839: water or a portal in the face pauses the view, and it went on with no render pass: a crash
		targ->restartinfo.renderPass = VK_GetRenderPass(RP_RESUME | targ->rpassflags);
	}
	if (BE_RTSampledColour(targ) && !(targ->rpassflags & RP_MULTISAMPLE))
	{
		const VkPipelineStageFlags attachment = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		const VkPipelineStageFlags shaders = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		const VkAccessFlags colouraccess = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		const VkPipelineStageFlags depthstages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		const VkAccessFlags depthaccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		set_image_layout(targ->cbuf, targ->colour.image, VK_IMAGE_ASPECT_COLOR_BIT, targ->colour.layout,
			targ->colour.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT,
			shaders, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, colouraccess, attachment);
		targ->colour.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		if (begin.renderPass == VK_GetRenderPass(RP_FULLCLEAR | targ->rpassflags) && targ->depth.image)
		{
			VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
			if (vk.depthformat == VK_FORMAT_D16_UNORM_S8_UINT || vk.depthformat == VK_FORMAT_D24_UNORM_S8_UINT || vk.depthformat == VK_FORMAT_D32_SFLOAT_S8_UINT)
				aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
			set_image_layout(targ->cbuf, targ->depth.image, aspect, targ->depth.layout,
				targ->depth.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : depthaccess, depthstages,
				VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthaccess, depthstages);
			begin.renderPass = VK_GetRenderPass(RP_FULLCLEAR | RP_ATTACHMENTS_READY | targ->rpassflags);
		}
		else if (targ->sampleddepth && targ->depth.layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
			set_image_layout(targ->cbuf, targ->depth.image, VKBE_DepthAspect(), targ->depth.layout,
				targ->depth.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT, shaders | depthstages,
				VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthaccess, depthstages);	//the resumed pass loads it there
		targ->depth.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	}
	vkCmdBeginRenderPass(targ->cbuf, &begin, VK_SUBPASS_CONTENTS_INLINE);
	//future reuse shouldn't clear stuff
	if (targ->restartinfo.clearValueCount)
	{
		targ->depthcleared = true;
		targ->restartinfo.renderPass = VK_GetRenderPass(RP_RESUME|targ->rpassflags);
		targ->restartinfo.clearValueCount = 0;
	}

	{
		VkRect2D wrekt;
		VkViewport viewport;
		viewport.x = r_refdef.pxrect.x;
		viewport.y = r_refdef.pxrect.y;
		viewport.width = r_refdef.pxrect.width;
		viewport.height = r_refdef.pxrect.height;
		viewport.minDepth = 0;
		viewport.maxDepth = 1;
		vkCmdSetViewport(vk.rendertarg->cbuf, 0, 1, &viewport);
		wrekt.offset.x = viewport.x;
		wrekt.offset.y = viewport.y;
		wrekt.extent.width = viewport.width;
		wrekt.extent.height = viewport.height;
		vkCmdSetScissor(vk.rendertarg->cbuf, 0, 1, &wrekt);
	}
}

void VKBE_RT_End(struct vk_rendertarg *targ)
{
	if (R2D_Flush)
		R2D_Flush();

	vk.rendertarg = vk.rendertarg->prevtarg;

	vid.fbpwidth = vk.rendertarg->width;
	vid.fbpheight = vk.rendertarg->height;

#if 0
#else
	VKBE_ForgetBound();
	vkCmdEndRenderPass(targ->cbuf);
	if (targ->cubeface)
	{
		VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = targ->colour.image;
		barrier.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, targ->cubeface - 1, 1};
		vkCmdPipelineBarrier(targ->cbuf, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
	}
	if (BE_RTSampledColour(targ))
	{
		// MSAA's resolve attachment already has this final layout in the
		// render pass; track it for the descriptor without transitioning twice.
		if (!(targ->rpassflags & RP_MULTISAMPLE))
			set_image_layout(targ->cbuf, targ->colour.image, VK_IMAGE_ASPECT_COLOR_BIT,
				VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
				VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
		targ->colour.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}
	if (targ->sampleddepth)
	{
		set_image_layout(targ->cbuf, targ->depth.image, VKBE_DepthAspect(),
			VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
			VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
			VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
			VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
		targ->depth.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
	}
	if (vk.frame && vk.frame->profiletarget == targ)
	{
		vkCmdWriteTimestamp(targ->cbuf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk.frame->profilepool, 3);
		vk.frame->profilescenerecorded = true;
		vk.frame->profiletarget = NULL;
	}
	VkAssert(vkEndCommandBuffer(targ->cbuf));

	VK_Submit_Work(targ->cbuf, VK_NULL_HANDLE, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, NULL);
	
//		VK_Submit_Work(VkCommandBuffer cmdbuf, VkSemaphore semwait, VkPipelineStageFlags semwaitstagemask, VkSemaphore semsignal, VkFence fencesignal, struct vkframe *presentframe, struct vk_fencework *fencedwork)
#endif

	VKBE_SelectMode(shaderstate.mode);
}

/*CSQC 2D render targets (GLBE_RenderToTextureUpdate2d in gl_backend.c). After setproperty(VF_RT_DESTCOLOUR, name)
  the 2D goes into texture `name` (R2D_RT_Configure). Each such texture gets a cached framebuffer around its own
  image, loaded and never cleared (feedback effects keep what they drew). All share one depth image as large as the
  largest; 2D never tests or writes depth. Like the post-process targets, a target records into its own command
  buffer, submitted when it ends: ahead of the frame's main buffer, so a chain may read its own earlier targets,
  finished textures and what earlier-submitted buffers drew (this frame's scene target and rt/$lastgameviewdepth),
  never what the main buffer recorded.
  A 3D view into a target (VKBE_RT3D_Bind, GLR_RenderView's dofbo) draws into the same kind of entry, keyed also by
  its VF_RT_DEPTH texture, which then is the framebuffer's depth (rt.sampleddepth); 2D carries on into that entry.*/
struct vk_rt2d_s
{
	struct vk_rt2d_s *next;
	texid_t tex;		//NULL: free. Cleared by VKBE_RT2D_Forget before the texture's image goes, so never stale
	texid_t depthtex;	//NULL: the shared depth. Forgotten like tex
	VkImage image;		//the tex->vkimage->image the framebuffer wraps
	VkImage depthimage;	//and depthtex's
	unsigned int depthgen;
	struct vk_rendertarg rt;	//rt.depth: depthtex's image through a view of its own, else empty
};
struct vk_rendertarg *VKBE_RT2D_Bound(void)
{
	return (vk_rt2d.active && vk.rendertarg == &vk_rt2d.active->rt) ? &vk_rt2d.active->rt : NULL;
}

static void VKBE_RT2D_Purge(struct vk_rt2d_s *e)
{
	struct vkbe_rtpurge *purge;
	if (e->rt.framebuffer || e->rt.colour.view || e->rt.depth.view)
	{	//a command buffer of this frame may still use them
		purge = VK_AtFrameEnd(VKBE_RT_Purge, NULL, sizeof(*purge));
		memset(purge, 0, sizeof(*purge));
		purge->framebuffer = e->rt.framebuffer;
		purge->colour.view = e->rt.colour.view;	//the images are the textures'
		purge->depth.view = e->rt.depth.view;
	}
	e->rt.framebuffer = VK_NULL_HANDLE;
	e->rt.colour.view = VK_NULL_HANDLE;
	e->rt.depth.view = VK_NULL_HANDLE;
	e->image = e->depthimage = VK_NULL_HANDLE;
}

static void VKBE_RT2D_End(void)
{
	struct vk_rt2d_s *e = vk_rt2d.active;
	if (!e)
		return;
	vk_rt2d.active = NULL;	//first: a texture forgotten during the flush must not end it twice
	if (R2D_Flush)
		R2D_Flush();
	VKBE_FlushDynamicBuffers();	//VKBE_RT_End submits now, ahead of the frame-end flush of this 2D's vertices
	VKBE_RT_End(&e->rt);
	if (e->tex && e->tex->vkimage && e->tex->vkimage->image == e->image)
		e->tex->vkimage->layout = e->rt.colour.layout;	//SHADER_READ_ONLY_OPTIMAL, for the descriptors
	if (e->depthtex && e->depthtex->vkimage && e->depthtex->vkimage->image == e->depthimage)
		e->depthtex->vkimage->layout = e->rt.depth.layout;	//DEPTH_STENCIL_READ_ONLY_OPTIMAL
}

static void VKBE_RT2D_Begin(struct vk_rt2d_s *e)
{
	VKBE_RT2D_End();
	e->rt.colour.layout = e->tex->vkimage->layout;
	if (e->depthtex)
		e->rt.depth.layout = e->depthtex->vkimage->layout;
	e->rt.restartinfo.renderPass = VK_GetRenderPass(RP_RESUME | e->rt.rpassflags);	//looked up each time: passes are rebuilt with the swapchain
	VKBE_RT_Begin(&e->rt);
	e->tex->vkimage->layout = e->rt.colour.layout;	//COLOR_ATTACHMENT_OPTIMAL until the target ends
	if (e->depthtex)
		e->depthtex->vkimage->layout = e->rt.depth.layout;
	vk_rt2d.active = e;
}

static qboolean VKBE_RT2D_Depth(uint32_t width, uint32_t height)
{
	vk_image_t *d = &vk_rt2d.depth;
	VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
	struct vkbe_rtpurge *purge;
	struct vk_fencework *fw;

	if (d->image && d->vkformat == vk.depthformat && d->width >= width && d->height >= height)
		return true;
	if (d->image)
	{
		if (d->vkformat == vk.depthformat)
		{
			width = max(width, d->width);
			height = max(height, d->height);
		}
		purge = VK_AtFrameEnd(VKBE_RT_Purge, NULL, sizeof(*purge));
		memset(purge, 0, sizeof(*purge));
		purge->depth = *d;
		memset(d, 0, sizeof(*d));
	}
	vk_rt2d.depthgen++;

	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = vk.depthformat;
	ici.extent.width = width;
	ici.extent.height = height;
	ici.extent.depth = 1;
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(vk.device, &ici, vkallocationcb, &d->image) != VK_SUCCESS)
	{
		d->image = VK_NULL_HANDLE;
		return false;
	}
	DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)d->image, "CSQC RT Depth");
	if (!VK_AllocateBindImageMemory(d, true))
	{
		VK_DestroyVkTexture(d);
		memset(d, 0, sizeof(*d));
		return false;
	}
	d->vkformat = vk.depthformat;
	d->usage = ici.usage;
	d->width = width;
	d->height = height;
	d->layers = d->mipcount = 1;
	d->type = PTI_2D;

	ivci.image = d->image;
	ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	ivci.format = vk.depthformat;
	ivci.components.r = VK_COMPONENT_SWIZZLE_R;
	ivci.components.g = VK_COMPONENT_SWIZZLE_G;
	ivci.components.b = VK_COMPONENT_SWIZZLE_B;
	ivci.components.a = VK_COMPONENT_SWIZZLE_A;
	ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;	//as VKBE_RT_Gen's depth views
	ivci.subresourceRange.levelCount = 1;
	ivci.subresourceRange.layerCount = 1;
	if (vkCreateImageView(vk.device, &ivci, vkallocationcb, &d->view) != VK_SUCCESS)
	{
		d->view = VK_NULL_HANDLE;
		VK_DestroyVkTexture(d);
		memset(d, 0, sizeof(*d));
		return false;
	}

	//RP_RESUME passes load depth in attachment layout. Submitted now, so ahead of every target's command buffer.
	if (vk.depthformat == VK_FORMAT_D16_UNORM_S8_UINT || vk.depthformat == VK_FORMAT_D24_UNORM_S8_UINT || vk.depthformat == VK_FORMAT_D32_SFLOAT_S8_UINT)
		aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
	fw = VK_FencedBegin(NULL, 0);
	set_image_layout(fw->cbuf, d->image, aspect, VK_IMAGE_LAYOUT_UNDEFINED, 0, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
		VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
		VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
	VK_FencedSubmit(fw);
	d->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	return true;
}

//NULL refuses the switch: no texture or image yet, not made renderable (VK_LoadTextureMips), or no render pass for it.
//depthtex, a depth target (vk_init.c VK_LoadDepthTarget) of tex's size, becomes the depth; else the shared one.
static struct vk_rt2d_s *VKBE_RT2D_Prepare(texid_t tex, texid_t depthtex)
{
	vk_image_t *img = tex ? tex->vkimage : NULL;
	vk_image_t *dimg = depthtex ? depthtex->vkimage : NULL;
	struct vk_rt2d_s *e, *spare = NULL;
	uint32_t flags;
	VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	VkFramebufferCreateInfo fbinfo = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
	VkImageView attachments[2];

	if (!img || !img->image || !(img->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ||
		img->type != PTI_2D || img->layers != 1 || img->mipcount != 1 || !img->width || !img->height)
		return NULL;
	if (img->vkformat == VK_FORMAT_R8G8B8A8_UNORM)
		flags = RP_RGBA8;
	else if (img->vkformat == VK_FORMAT_R16G16B16A16_SFLOAT)
		flags = RP_FP16;
	else if (img->vkformat == VK_FORMAT_R32_SFLOAT)
		flags = RP_R32F;	//FTESurf Patch 2489: VK_SceneDepthResolve
	else
		return NULL;
	if (dimg && (!dimg->image || !(dimg->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) ||
		dimg->vkformat != vk.depthformat || dimg->width != img->width || dimg->height != img->height))
		depthtex = NULL, dimg = NULL;	//as GL's depth renderbuffer fallback
	if (!dimg && !VKBE_RT2D_Depth(img->width, img->height))
		return NULL;

	for (e = vk_rt2d.list; e; e = e->next)
	{
		if (e->tex == tex && e->depthtex == depthtex)
			break;
		if (!e->tex && !spare)
			spare = e;
	}
	if (e && e->rt.framebuffer && e->image == img->image && e->rt.rpassflags == flags &&
		e->rt.width == img->width && e->rt.height == img->height &&
		(dimg ? e->depthimage == dimg->image : e->depthgen == vk_rt2d.depthgen))
		return e;
	if (!e)
	{
		e = spare;
		if (!e)
		{
			e = Z_Malloc(sizeof(*e));
			e->next = vk_rt2d.list;
			vk_rt2d.list = e;
		}
	}
	else if (e == vk_rt2d.active)
		VKBE_RT2D_End();	//rebuilt below (its depth was replaced): the caller begins it again
	VKBE_RT2D_Purge(e);
	e->tex = e->depthtex = NULL;
	memset(&e->rt, 0, sizeof(e->rt));

	ivci.image = img->image;
	ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	ivci.format = img->vkformat;
	ivci.components.r = VK_COMPONENT_SWIZZLE_R;
	ivci.components.g = VK_COMPONENT_SWIZZLE_G;
	ivci.components.b = VK_COMPONENT_SWIZZLE_B;
	ivci.components.a = VK_COMPONENT_SWIZZLE_A;
	ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	ivci.subresourceRange.levelCount = 1;
	ivci.subresourceRange.layerCount = 1;
	if (vkCreateImageView(vk.device, &ivci, vkallocationcb, &e->rt.colour.view) != VK_SUCCESS)
	{
		e->rt.colour.view = VK_NULL_HANDLE;
		return NULL;
	}
	if (dimg)
	{
		ivci.image = dimg->image;
		ivci.format = dimg->vkformat;
		ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;	//as VKBE_RT_Gen's depth views
		if (vkCreateImageView(vk.device, &ivci, vkallocationcb, &e->rt.depth.view) != VK_SUCCESS)
		{
			e->rt.depth.view = VK_NULL_HANDLE;
			VKBE_RT2D_Purge(e);
			return NULL;
		}
	}

	attachments[0] = e->rt.colour.view;
	attachments[1] = dimg ? e->rt.depth.view : vk_rt2d.depth.view;	//the shared one may be larger, which framebuffers allow
	fbinfo.renderPass = VK_GetRenderPass(RP_RESUME | flags);
	fbinfo.attachmentCount = countof(attachments);
	fbinfo.pAttachments = attachments;
	fbinfo.width = img->width;
	fbinfo.height = img->height;
	fbinfo.layers = 1;
	if (vkCreateFramebuffer(vk.device, &fbinfo, vkallocationcb, &e->rt.framebuffer) != VK_SUCCESS)
	{
		e->rt.framebuffer = VK_NULL_HANDLE;
		VKBE_RT2D_Purge(e);
		return NULL;
	}

	e->tex = tex;
	e->image = img->image;
	e->depthgen = vk_rt2d.depthgen;
	if (dimg)
	{
		e->depthtex = depthtex;
		e->depthimage = dimg->image;
		e->rt.sampleddepth = true;	//VKBE_RT_Begin/End do its layouts
		e->rt.depth.image = dimg->image;
		e->rt.depth.vkformat = dimg->vkformat;
		e->rt.depth.width = dimg->width;
		e->rt.depth.height = dimg->height;
		e->rt.depth.layers = e->rt.depth.mipcount = 1;
		e->rt.depth.type = PTI_2D;
	}
	e->rt.width = img->width;
	e->rt.height = img->height;
	e->rt.rpassflags = flags;
	e->rt.externalimage = true;	//T_Gen_CurrentRender: never copied as $currentrender
	e->rt.colour.image = img->image;
	e->rt.colour.vkformat = img->vkformat;
	e->rt.colour.width = img->width;
	e->rt.colour.height = img->height;
	e->rt.colour.layers = e->rt.colour.mipcount = 1;
	e->rt.colour.type = PTI_2D;
	e->rt.q_colour.vkimage = &e->rt.colour;	//BE_RTSampledColour: VKBE_RT_Begin/End do the colour layouts
	e->rt.restartinfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	e->rt.restartinfo.framebuffer = e->rt.framebuffer;
	e->rt.restartinfo.renderArea.extent.width = img->width;
	e->rt.restartinfo.renderArea.extent.height = img->height;
	return e;
}

void VKBE_RenderToTextureUpdate2d(qboolean destchanged)
{
	const char *name = r_refdef.rt_destcolour[0].texname;
	unsigned int width, height;
	struct vk_rt2d_s *e, *was = vk_rt2d.active;
	texid_t tex;

	if (!destchanged)
	{	//GL also points its reflectcube at the default envmap here; this backend has no such state
		if (vk.frame && shaderstate.curentity)	//VF_USERDATA: w_user lives in the entity block, so re-upload it
			BE_RotateForEntity(shaderstate.curentity, shaderstate.curentity->model);
		vk.sourcecolour = *r_refdef.rt_sourcecolour.texname ? R2D_RT_GetTexture(r_refdef.rt_sourcecolour.texname, &width, &height) : r_nulltex;
		vk.sourcedepth = *r_refdef.rt_depth.texname ? R2D_RT_GetTexture(r_refdef.rt_depth.texname, &width, &height) : r_nulltex;
		return;
	}
	if (!strcmp(name, "megascreeny"))
		return;	//SCR_ScreenShot_Capture's; it never uses one on Vulkan
	if (!*name)
	{
		VKBE_RT2D_Release();
		return;
	}
	//only from the frame's own 2D, where VKBE_RT_Begin may pause the backbuffer's pass (not outside a frame,
	//e.g. CSQC_RendererRestarted). A refused switch leaves the draws where they were going.
	if (!vk.frame || (vk.rendertarg != vk.window && !VKBE_RT2D_Bound()))
		return;
	tex = R2D_RT_GetTexture(name, &width, &height);
	//2D ignores depth, so it stays in the entry a 3D view into the same texture left bound
	e = VKBE_RT2D_Prepare(tex, (was && was->tex == tex) ? was->depthtex : NULL);
	if (!e)
	{
		static qboolean warned;
		if (was && !vk_rt2d.active)
			VK_Set2D();	//Prepare ended it for a rebuild that failed
		if (!warned)
		{
			warned = true;
			Con_Printf(CON_WARNING "Vulkan: cannot draw into render target \"%s\" (only configured RGBA8 and RGBA16F targets)\n", name);
		}
		return;
	}
	if (e != vk_rt2d.active)
		VKBE_RT2D_Begin(e);
	else if (VKBE_RT2D_Bound() == &e->rt && (shaderstate.forcebeflags & BEF_FORCENODEPTH))
	{
		VK_Set2D_Rebind();
		return;
	}
	VK_Set2D();
}

qboolean VKBE_RT3D_Bind(void)
{
	const char *name = r_refdef.rt_destcolour[0].texname;
	unsigned int cw, ch, dw, dh;
	texid_t col, depth = NULL;
	struct vk_rt2d_s *e;
	static qboolean warned;

	if (!vk.frame || (vk.rendertarg != vk.window && !VKBE_RT2D_Bound()))
		return false;
	col = *name ? R2D_RT_GetTexture(name, &cw, &ch) : NULL;
	if (col && *r_refdef.rt_depth.texname)
	{
		depth = R2D_RT_GetTexture(r_refdef.rt_depth.texname, &dw, &dh);
		if (depth && (dw != cw || dh != ch))
		{
			Con_Printf("RT: destcolour and depth render targets are of different sizes\n");	//GLR_RenderView's
			depth = NULL;
		}
	}
	e = col ? VKBE_RT2D_Prepare(col, depth) : NULL;
	if (!e)
	{
		if (!warned)
		{
			warned = true;
			Con_Printf(CON_WARNING "Vulkan: cannot draw a 3D view into render target \"%s\" (only configured RGBA8 and RGBA16F targets, not depth alone)\n",
				*name ? name : r_refdef.rt_depth.texname);
		}
		return false;
	}
	if (e != vk_rt2d.active)
		VKBE_RT2D_Begin(e);
	return true;
}

void VKBE_RT2D_Release(void)
{
	if (!vk_rt2d.active)
		return;
	VKBE_RT2D_End();
	VK_Set2D();
}

/*FTESurf Patch 2203: r_taa (vk_init.c) draws its pass into a texture of R2D_RT_Configure's, as GL does into an FBO
  around it, the same way a CSQC VF_RT_DESTCOLOUR target is drawn into. Only from the frame's own 2D (the backbuffer
  bound); VKBE_RT2D_Release ends it.*/
qboolean VKBE_RT2D_BindTexture(texid_t tex)
{
	struct vk_rt2d_s *e;
	if (!vk.frame || (vk.rendertarg != vk.window && !VKBE_RT2D_Bound()))
		return false;
	e = VKBE_RT2D_Prepare(tex, NULL);
	if (!e)
		return false;
	if (e != vk_rt2d.active)
		VKBE_RT2D_Begin(e);
	VK_Set2D();
	return true;
}
//NULL: off (after the pass's draws are flushed). On: the current entity block is rebuilt with them at once, since 2D
//draws (VKBE_DrawMesh_Single) use whichever block was built last, as VKBE_RenderToTextureUpdate2d does for w_user
void VKBE_TAAUniforms(const float *reproj, const float *reprojfar, const float *params, const float *size)
{
	vkbe_taa.active = reproj != NULL;
	if (reproj)
	{
		const entity_t *e = shaderstate.curentity ? shaderstate.curentity : &r_worldentity;
		memcpy(vkbe_taa.reproj, reproj, sizeof(vkbe_taa.reproj));
		memcpy(vkbe_taa.reprojfar, reprojfar, sizeof(vkbe_taa.reprojfar));
		Vector4Copy(params, vkbe_taa.params);
		Vector4Copy(size, vkbe_taa.size);
		if (vk.frame)
			BE_RotateForEntity(e, e->model);
	}
}

void VKBE_RT2D_Forget(texid_t tex)
{
	struct vk_rt2d_s *e;
	for (e = vk_rt2d.list; e; e = e->next)
	{
		if (e->tex != tex && e->depthtex != tex)
			continue;
		if (e == vk_rt2d.active)
			VKBE_RT2D_Release();
		VKBE_RT2D_Purge(e);
		e->tex = e->depthtex = NULL;
	}
}

//the caller drained the GPU
static void VKBE_RT2D_Shutdown(void)
{
	struct vk_rt2d_s *e;
	vk_rt2d.active = NULL;
	while ((e = vk_rt2d.list))
	{
		vk_rt2d.list = e->next;
		if (e->rt.framebuffer)
			vkDestroyFramebuffer(vk.device, e->rt.framebuffer, vkallocationcb);
		if (e->rt.colour.view)
			vkDestroyImageView(vk.device, e->rt.colour.view, vkallocationcb);
		if (e->rt.depth.view)
			vkDestroyImageView(vk.device, e->rt.depth.view, vkallocationcb);
		Z_Free(e);
	}
	VK_DestroyVkTexture(&vk_rt2d.depth);
	memset(&vk_rt2d.depth, 0, sizeof(vk_rt2d.depth));
}

static void BE_WaterViewport(pxrect_t rect)
{
	VkViewport viewport = {rect.x, rect.y, rect.width, rect.height, 0, 1};
	VkRect2D scissor = {{rect.x, rect.y}, {rect.width, rect.height}};
	vkCmdSetViewport(vk.rendertarg->cbuf, 0, 1, &viewport);
	vkCmdSetScissor(vk.rendertarg->cbuf, 0, 1, &scissor);
}

// The scene is paused exactly once around the sampled offscreen targets.
// Record into its command buffer so draw A reads capture A before B can
// overwrite it. Leave independent RTT, bloom and cube passes on their own path.
// Type 0 is a portal's view (BE_GeneratePortalView), which may nest inside another capture.
static void BE_WaterCapture(struct vk_rendertarg *targ, batch_t *batch, int type, qboolean reflectnoents, qbyte *waterpvs, qboolean sourcewater, qboolean sharedwater)
{
	struct vk_rendertarg *scene = vk.rendertarg;
	VkCommandBuffer cmd = scene->cbuf;
	const VkPipelineStageFlags colourstage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	const VkPipelineStageFlags depthstages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	const VkPipelineStageFlags shaderstages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	VkImageAspectFlags depthaspect = VK_IMAGE_ASPECT_DEPTH_BIT;
	vrect_t viewrect = r_refdef.vrect;
	pxrect_t pixels = r_refdef.pxrect;
	const int fbwidth = vid.fbpwidth, fbheight = vid.fbpheight;
	VkRenderPassBeginInfo begin = targ->restartinfo;
	const VkAccessFlags colouraccess = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	const VkAccessFlags depthaccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	extern cvar_t r_capturelog;
	const qboolean msaa = (targ->rpassflags & RP_MULTISAMPLE) != 0;
	qboolean readdepth = type == 2 || type == 3;
	const unsigned int kind = type != 1;
	const unsigned int query = 4 + kind*2;
	const qboolean profile = type && !r_refdef.recurse && vk.frame && vk.frame->profileactive && !(vk.frame->profilewatermask & (1u << kind));
	double start = 0;

	if (profile)
	{
		start = Sys_DoubleTime();
		vkCmdResetQueryPool(cmd, vk.frame->profilepool, query, 2);
		vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, vk.frame->profilepool, query);
	}
#ifdef GLQUAKE
	if (type == 1 && !r_refdef.recurse)
	{
		vk_water_history.reflect.depthvalid = false;
		readdepth = sharedwater && sourcewater && r_captureparallax.ival && !msaa;
	}
#endif
	if (r_capturelog.ival && !r_refdef.recurse)
		Con_Printf("[capture] VK %s target %ux%u, %u samples, depth=%u\n",
			!type ? "portal" : kind ? "refract" : "reflect", targ->width, targ->height,
			msaa ? (unsigned int)vk.multisamplebits : 1, readdepth);
	else if (r_capturelog.ival && type)
		Con_Printf("[capture] VK portal water %s target %ux%u, parent level %i, type %i\n",
			kind ? "refract" : "reflect", targ->width, targ->height, r_refdef.recurse, type);
	// Wait for prior draws sampling the targets, even when clearing both.
	if (vk.depthformat == VK_FORMAT_D16_UNORM_S8_UINT || vk.depthformat == VK_FORMAT_D24_UNORM_S8_UINT || vk.depthformat == VK_FORMAT_D32_SFLOAT_S8_UINT)
		depthaspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
	// A later-recorded RTT may submit before the backbuffer. Glass and water
	// can share this image but leave its depth in different layouts. FULLCLEAR
	// discards the contents, so never depend on recording order for oldLayout.
	// Still synchronize all prior accesses, even on the first recorded use.
	// MSAA colour and its resolve have implicit render-pass transitions.
	if (!msaa)
		set_image_layout(cmd, targ->colour.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
			VK_ACCESS_SHADER_READ_BIT | colouraccess, shaderstages | colourstage,
			VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, colouraccess, colourstage);
	set_image_layout(cmd, targ->depth.image, depthaspect, VK_IMAGE_LAYOUT_UNDEFINED,
		VK_ACCESS_SHADER_READ_BIT | depthaccess, shaderstages | depthstages,
		VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthaccess, depthstages);
	targ->depth.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	begin.renderPass = VK_GetRenderPass(RP_FULLCLEAR | (msaa ? 0 : RP_ATTACHMENTS_READY) | targ->rpassflags);

	targ->cbuf = cmd;
	vk.rendertarg = targ;
	vid.fbpwidth = targ->width;
	vid.fbpheight = targ->height;
	r_refdef.vrect = (vrect_t){.width = targ->width, .height = targ->height};
	r_refdef.pxrect = (pxrect_t){.width = targ->width, .height = targ->height, .maxheight = targ->height};
	VKBE_ForgetBound();
	VKBE_SelectMode(shaderstate.mode);
	vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
	// A child capture pauses this view and resumes with restartinfo, which VKBE_RT_Gen left clearing.
	targ->restartinfo.renderPass = VK_GetRenderPass(RP_RESUME | targ->rpassflags);
	targ->restartinfo.clearValueCount = 0;
	BE_WaterViewport(r_refdef.pxrect);
	R_DrawPortal(batch, cl.worldmodel->batches, NULL, type, reflectnoents, waterpvs, sourcewater, sharedwater);
	if (R2D_Flush)
		R2D_Flush();
	vkCmdEndRenderPass(cmd);

	if (!msaa)
		set_image_layout(cmd, targ->colour.image, VK_IMAGE_ASPECT_COLOR_BIT,
			VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, colourstage,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, shaderstages);
	targ->colour.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	if (readdepth)
	{
		set_image_layout(cmd, targ->depth.image, depthaspect,
			VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, depthstages,
			VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, shaderstages);
		targ->depth.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
	}
	if (profile)
	{
		vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk.frame->profilepool, query+1);
		vk.frame->profilewatercpu[kind] = (Sys_DoubleTime() - start) * 1000.0;
		vk.frame->profilewatermask |= 1u << kind;
	}

	vk.rendertarg = scene;
	vid.fbpwidth = fbwidth;
	vid.fbpheight = fbheight;
	r_refdef.vrect = viewrect;
	r_refdef.pxrect = pixels;
}

//FTESurf Patch 2306: in world space. A brush entity's mesh is in the entity's own frame (Source's
//func_reflective_glass), and its raw centre lay outside the map: no PVS for its reflection.
static void BE_WaterMeshCentre(const entity_t *e, const mesh_t *mesh, vec3_t point)
{
	int j;
	vec3_t c;
	float scale;
	VectorClear(c);
	for (j = 0; j < mesh->numvertexes; j++)
		VectorAdd(c, mesh->xyz_array[j], c);
	VectorScale(c, 1.0f/mesh->numvertexes, c);
	if (!e || e == &r_worldentity)
	{
		VectorCopy(c, point);
		return;
	}
	scale = (e->scale > 0) ? e->scale : 1;
	for (j = 0; j < 3; j++)
		point[j] = e->origin[j] + scale * (c[0]*e->axis[0][j] + c[1]*e->axis[1][j] + c[2]*e->axis[2][j]);
}

static qbyte *BE_WaterPVS(batch_t *batch, const plane_t *plane, pvsbuffer_t *vis, qboolean sourcemesh, qboolean reflect)
{
	model_t *world = cl.worldmodel;
	qbyte *row = NULL;
	int i;
	// Source's combined batches can span heights. Offset from each mesh's
	// own plane and merge each cluster at most once, as the GL view does.
	qbyte clusters[VK_WATER_PVS_BYTES];
	const size_t clusterbytes = world->numclusters > 0 ? ((size_t)world->numclusters+7)/8 : 0;
	const qboolean dedup = sourcemesh && clusterbytes && clusterbytes <= sizeof(clusters);
	if (dedup)
		memset(clusters, 0, clusterbytes);
	for (i = batch->firstmesh; i < batch->meshes; i++)
	{
		const mesh_t *mesh = batch->mesh[i];
		vec3_t point;
		int cluster;
		if (!mesh || !mesh->xyz_array || !mesh->numvertexes || (reflect && !mesh->normals_array))
			continue;
		BE_WaterMeshCentre(batch->ent, mesh, point);
		if (sourcemesh && mesh->normals_array && (!batch->ent || batch->ent == &r_worldentity))
			VectorMA(point, reflect ? 0.1f : -0.1f, mesh->normals_array[0], point);
		else
		{
			float push = DotProduct(point, plane->normal) - plane->dist;
			push += 0.1;
			VectorMA(point, push, plane->normal, point);
		}
		cluster = world->funcs.ClusterForPoint(world, point, NULL);
		if (dedup && cluster >= 0 && cluster < world->numclusters)
		{
			const int idx = cluster >> 3;
			const int bit = 1 << (cluster & 7);
			if (clusters[idx] & bit)
				continue;
			clusters[idx] |= bit;
		}
		row = world->funcs.ClusterPVS(world, cluster, vis, row ? PVM_MERGE : PVM_REPLACE);
	}
	return row;
}

static qboolean BE_WaterSameKey(const struct vk_water_key *a, const struct vk_water_key *b)
{
	return VectorCompare(a->plane.normal, b->plane.normal) && a->plane.dist == b->plane.dist &&
		a->width == b->width && a->height == b->height && a->type == b->type && a->mode == b->mode &&
		a->area == b->area && a->cluster == b->cluster && a->cluster2 == b->cluster2 &&
		a->contents == b->contents && a->noents == b->noents;
}

static qboolean BE_WaterKey(batch_t *batch, struct vk_water_key *key, qboolean shared)
{
	extern cvar_t r_waterviews;
	model_t *world = cl.worldmodel;
	const mesh_t *mesh = batch->mesh[batch->firstmesh];
	if (!r_waterviews.ival || !world || world->fromgame != fg_new || !world->funcs.InfoForPoint ||
		batch->buildmeshes || (batch->shader->flags & (SHADER_AGEN_PORTAL | SHADER_HASPORTAL)) ||
		r_refdef.forcevis || r_voidview || !mesh || !mesh->xyz_array || !mesh->numvertexes)
		return false;
	if (batch->ent != &r_worldentity)
	{
#ifdef GLQUAKE
		// Only the shared first writer has a history key including its owner.
		// Match the world-space plane used both for selection and for clipping.
		const entity_t *e = batch->ent;
		if (!shared || !e || !e->model || e->model->type != mod_brush || e->model->submodelof != world ||
			(e->scale > 0 && e->scale != 1) || !GLR_BatchPlane(batch, &key->plane))
			return false;
		return DotProduct(r_refdef.vieworg, key->plane.normal) - key->plane.dist >= -r_refdef.mindist;
#else
		return false;
#endif
	}
	if (mesh->normals_array)
		VectorCopy(mesh->normals_array[0], key->plane.normal);
	else
		VectorSet(key->plane.normal, 0, 0, 1);
	key->plane.dist = DotProduct(mesh->xyz_array[0], key->plane.normal);
	return DotProduct(r_refdef.vieworg, key->plane.normal) - key->plane.dist >= -r_refdef.mindist;
}

/* GLBE_GenerateBatchTextures' SHADER_HASPORTAL branch: $refraction is the view through the link, rendered into
   this level's own target, recorded into the current command buffer, which may be another capture's. False skips
   the batch, as GL does for a portal over the recursion limit or outside the budget (it renders closed). */
static qboolean BE_GeneratePortalView(batch_t *batch, shader_t *bs)
{
	struct vk_rendertarg *scene = vk.rendertarg;
	struct vk_rendertarg *targ;
	const int level = r_refdef.recurse;
	const float scale = min(1, bs->portalfboscale);
	VkMemoryBarrier resume = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
	const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
		VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	float oldil, oldilm;
	int oldbem;

	if (level >= R_PortalDepth() || level >= R_MAX_RECURSE-1 || !cl.worldmodel)
		return false;
	if (shaderstate.mode != BEM_STANDARD && shaderstate.mode != BEM_DEPTHDARK)
		return false;
#ifdef GLQUAKE	//the budget (gl_rmain.c) also refuses a portal behind the eye, past its fade or outside the PVS
	if (!GLR_PortalWouldDraw(batch))
		return false;
#endif
	if (!batch->mesh || batch->meshes == batch->firstmesh || !batch->mesh[batch->firstmesh])
		return false;
	oldbem = shaderstate.mode;
	oldil = shaderstate.identitylighting;
	oldilm = shaderstate.identitylightmap;
	targ = &shaderstate.rt_portal[level];

	if (R2D_Flush)
		R2D_Flush();
	vkCmdEndRenderPass(scene->cbuf);
	VKBE_RT_Gen(targ, NULL, max(1, (int)(vid.fbpwidth * scale)), max(1, (int)(vid.fbpheight * scale)), true, RT_IMAGEFLAGS);
	BE_WaterCapture(targ, batch, 0, false, NULL, false, false);
	resume.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	resume.dstAccessMask = resume.srcAccessMask | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
	vkCmdPipelineBarrier(scene->cbuf, stages, stages, 0, 1, &resume, 0, NULL, 0, NULL);
	VKBE_ForgetBound();
	vkCmdBeginRenderPass(scene->cbuf, &scene->restartinfo, VK_SUBPASS_CONTENTS_INLINE);
	BE_WaterViewport(r_refdef.pxrect);

	shaderstate.tex_refraction = &targ->q_colour;
	VKBE_SelectMode(oldbem);
	shaderstate.identitylighting = oldil;
	//FTESurf Patch 2190: the nested view ended on BE_RotateForEntity(&r_worldentity) at identity lighting 1, and the
	//next world batch has the same entity, so VKBE_PrepareBatch kept that block: every world surface drawn after a
	//water/refract/portal capture lost exposure (GL reads identitylighting at each draw). Rebuild it with the outer view's.
	shaderstate.identitylightmap = oldilm;
	shaderstate.curentity = NULL;
	return true;
}

#ifdef GLQUAKE
// As in ftetransform, convert clip Y and Z once. The fixed mirror cancels
// between old and new view bases. Reject non-perspective and large turns.
static void VKBE_WaterVP(const float *projection, const float *view, float *out)
{
	int col;
	if (view)
		Matrix4_Multiply(projection, view, out);
	else
		memcpy(out, projection, 16 * sizeof(float));
	for (col = 0; col < 16; col += 4)
	{
		out[col+1] = -out[col+1];
		out[col+2] = (out[col+2] + out[col+3]) * 0.5f;
	}
}

// Oblique clipping replaces projection row Z. With P[11] = -1, inverse
// projection row W alone recovers 1/forwardDistance from Vulkan NDC.
static qboolean VKBE_WaterDepth(const float *projection, float *inverseW)
{
	float p[16], inv[16];
	int i;
	if (projection[3] || projection[7] || projection[11] != -1 || projection[15])
		return false;
	VKBE_WaterVP(projection, NULL, p);
	if (!Matrix4_Invert(p, inv))
		return false;
	for (i = 0; i < 4; i++)
	{
		inverseW[i] = inv[4*i+3];
		if (!isfinite(inverseW[i]))
			return false;
	}
	return true;
}

static qboolean VKBE_WaterTurn(struct vk_water_group *group, const float *projection, const float *view, const float *delta)
{
	float old[16], now[16], inv[16];
	int i;
	if (projection[3] || projection[7] || projection[11] != -1 || projection[15])
		return false;
	for (i = 0; i < 3; i++)
	{
		float dot = group->view[i]*view[i] + group->view[i+4]*view[i+4] + group->view[i+8]*view[i+8];
		if (!(dot >= 0.99985f && dot <= 1.00001f)) // ~1 degree, relative to the captured view
			return false;
	}
	VKBE_WaterVP(projection, group->view, old);
	VKBE_WaterVP(projection, view, now);
	if (!Matrix4_Invert(now, inv))
		return false;
	Matrix4_Multiply(old, inv, group->turn);
	// captureRay uses only XYW rows/columns. Column Z holds old clip-space
	// travel (same sign for both images); row Z holds the reflection decoder.
	for (i = 0; i < 4; i++)
		if (i != 2)
			group->turn[8+i] = old[i]*delta[0] + old[4+i]*delta[1] + old[8+i]*delta[2];
	for (i = 0; i < 4; i++)
		group->turn[4*i+2] = group->depthvalid ? group->inverseW[i] : 0;
	for (i = 0; i < 16; i++)
		if (!isfinite(group->turn[i]))
			return false;
	return true;
}

static void VKBE_WaterFrame(struct vk_water_group *group, const float *view, const float *eye)
{
	memcpy(group->eye, eye, sizeof(group->eye));
	memcpy(group->view, view, sizeof(group->view));
	group->rendered = realtime;
	group->reused = 0;
}

// Limit the one-step approximation by absolute distance and by distance to
// the water. Never reuse through the plane, a teleport or unresolvable depth.
static qboolean VKBE_WaterMotion(struct vk_water_group *group, const struct vk_water_history_key *key,
	const float *view, const float *eye, unsigned int kind, unsigned int *turns)
{
	float delta[3];
	int i;
	for (i = 0; i < 3; i++)
		delta[i] = eye[i] - group->eye[i];
	group->shifted = delta[0] != 0 || delta[1] != 0 || delta[2] != 0;
	if (group->shifted)
	{
		const float *n = key->plane;
		float before = DotProduct(n, group->eye) - n[3], after = DotProduct(n, eye) - n[3];
		float limit = min(16.0f, 0.08f * min(before, after));
		if (!key->parallax || !(before > 16 && after > 16) || !(DotProduct(delta, delta) <= limit*limit) ||
			(kind == SHADER_HASREFLECT && !group->depthvalid))
			return false;
	}
	else if (!memcmp(group->view, view, sizeof(group->view)))
		return true;
	if (!VKBE_WaterTurn(group, key->projection, view, delta))
		return false;
	*turns |= kind;
	return true;
}

// P1281 elapsed time, or the frame-count fallback. When both become due
// together, let reflection wait one frame only while still inside the budget.
static unsigned int VKBE_KeepWater(const struct vk_water_history_key *key, const struct vk_water_targets *water, mesh_t *const *members, const float *view, const float *eye)
{
	extern cvar_t r_capturerate, r_capturehalfrate, r_capturestagger, r_capturelog;
	struct vk_water_group *t = &vk_water_history.refract, *r = &vk_water_history.reflect;
	const double ta = realtime - t->rendered, ra = realtime - r->rendered;
	const double rate = r_capturerate.value > 0 ? max(r_capturerate.value, 10) : 0;
	const qboolean pair = !!(key->need & SHADER_HASREFLECT);
	unsigned int held = 0, turns = 0;
	if (vk_water_history.frame + 1 != (unsigned int)host_framecount ||
		!(ta >= 0 && ta <= 0.1) || (pair && !(ra >= 0 && ra <= 0.1)) ||
		memcmp(&vk_water_history.key, key, sizeof(*key)) ||
		memcmp(vk_water_history.members, members, key->meshes * sizeof(*members)))
		return 0;
	if ((key->need & SHADER_HASREFLECT) && (!water->reflection.framebuffer || water->reflection.width != key->rw ||
		water->reflection.height != key->rh || water->reflection.colour.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL))
		return false;
	if (!water->refraction.framebuffer || water->refraction.width != key->tw || water->refraction.height != key->th ||
		water->refraction.colour.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
		water->refraction.depth.layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL)
		return false;
	if (rate ? ta * rate < 0.75 : r_capturehalfrate.ival > 0 && t->reused < (unsigned)r_capturehalfrate.ival)
		held |= SHADER_HASREFRACTDEPTH;
	if (pair)
	{
		if (rate ? ra * rate < 0.75 : r_capturehalfrate.ival > 0 && r->reused < (unsigned)r_capturehalfrate.ival)
			held |= SHADER_HASREFLECT;
		if (!r_capturestagger.ival && held != (SHADER_HASREFRACTDEPTH|SHADER_HASREFLECT))
			return 0;
		if (!held && r_capturestagger.ival && rate && r->rendered == t->rendered &&
			host_frametime > 0 && (ra + host_frametime) * rate < 1.25)
			held = SHADER_HASREFLECT;
	}
	if ((held & SHADER_HASREFRACTDEPTH) && !VKBE_WaterMotion(t, key, view, eye, SHADER_HASREFRACTDEPTH, &turns))
		return 0;
	if (held & SHADER_HASREFLECT)
	{
		if (!VKBE_WaterMotion(r, key, view, eye, SHADER_HASREFLECT, &turns))
			return 0;
		if (r->shifted && ((water->reflection.rpassflags & RP_MULTISAMPLE) ||
			water->reflection.depth.layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL))
			return 0;
	}
	if (!held)
		return 0;
	if (held & SHADER_HASREFRACTDEPTH)
		t->reused++;
	if (held & SHADER_HASREFLECT)
		r->reused++;
	vk_water_history.turns = turns;
	vk_water_history.reused = held;
	vk_water_history.frame = host_framecount;
	if (r_capturelog.ival)
		Con_Printf("[capture] VK kept %s %s frame %u refract %u reflect %u age %.2f/%.2f ms\n",
			((held & SHADER_HASREFRACTDEPTH) && t->shifted) || ((held & SHADER_HASREFLECT) && r->shifted) ?
			"shift" : turns ? "turn" : "still", key->shader->name, vk_water_history.frame,
			!!(held & SHADER_HASREFRACTDEPTH), !!(held & SHADER_HASREFLECT), ta*1000, ra*1000);
	return held;
}

// Only VMT's depth-reading water permutations provide the required bindings.
// Match a whole boolean, never a longer flag, e.g. #DEPTHBIAS or #DEPTH=0.
static qboolean VKBE_WaterFlag(const char *name, const char *flag)
{
	const char *p = Q_strcasestr(name, flag);
	if (!p)
		return false;
	p += strlen(flag);
	return !*p || *p == '#';
}

static qboolean VKBE_WaterConsumer(const shader_t *shader)
{
	const shaderpass_t *pass = shader->passes;
	const program_t *p = pass->prog;
	// VKBE_PrepareBatch draws the remapped material. A custom, remapped or
	// multipass shader must never see a capture from another camera.
	if (shader->remapto != shader || shader->prog || !p || !p->stockvkprogram || !p->name || p->numsamplers != 5 ||
		shader->numpasses < 5 || pass->numMergedPasses != shader->numpasses ||
		(strncmp(p->name, "vmt/water#", 10) && strncmp(p->name, "vmt/wateranim#", 14)) ||
		Q_strcasestr(p->name, "#SCREEN") || !VKBE_WaterFlag(p->name, "#DEPTH") ||
		pass[0].texgen != T_GEN_REFRACTION || pass[2].texgen != T_GEN_REFRACTIONDEPTH)
		return false;
	return !(shader->flags & SHADER_HASREFLECT) || (pass[1].texgen == T_GEN_REFLECTION &&
		pass[4].texgen == T_GEN_REFLECTIONDEPTH && VKBE_WaterFlag(p->name, "#PARALLAX"));
}

static qboolean VKBE_WaterCanShare(const shader_t *owner, const shader_t *consumer)
{
	if (VKBE_WaterConsumer(owner) && (owner == consumer || VKBE_WaterConsumer(consumer)))
		return true;
	// The owner and consumer can differ (including undersides and entity water).
	// Discard ONLY cross-frame results, not other fresh shared views. Recording
	// the replacement here keeps earlier compatible draws ordered before it.
	sourcewaterheld &= ~vk_water_history.reused;
	vk_water_history.turns = vk_water_history.reused = 0;
	vk_water_history.key.world = NULL;
	return false;
}
#endif

static qboolean BE_GenerateRefraction(batch_t *batch, shader_t *bs)
{
#ifdef GLQUAKE
	struct vk_water_history_key key;
	float view[16], eye[3];
	qboolean remember = false;
	const shader_t *consumer = bs;
#endif
	extern cvar_t r_refract_fbo, r_waterforcereflectentities, r_reflectmultisample, r_watertargetsize;
	unsigned int reflectwidth, reflectheight, refractwidth, refractheight;
	struct vk_rendertarg *scene = vk.rendertarg;
	unsigned int need = bs->flags;
	const int level = r_refdef.recurse;
	struct vk_water_targets *water;
	qboolean reflection, refraction, texcapture, drawreflect, drawrefract, eligible, noents, sourcewater, skywater;
	struct vk_water_key reflect = {0}, refract = {0};
	qbyte *waterpvs = NULL;
	batch_t *shared = NULL;
	float oldil, oldilm;
	int oldbem;
	if (bs->flags & SHADER_HASPORTAL)
		return BE_GeneratePortalView(batch, bs);
	if (level >= r_portalrecursion.ival || level >= R_MAX_RECURSE-1 || !cl.worldmodel)
		return false;
	if (shaderstate.mode != BEM_STANDARD && shaderstate.mode != BEM_DEPTHDARK)
		return false;
#ifdef GLQUAKE
	if (!level && sourcewaterview)
	{
		// Respect the void overview and visibility veto before any cheap draw.
		// Test the surface being drawn, not the selected shared capture owner.
		if (!R_SourceWaterViewBatch(batch, &shared, &bs, &need))
			return false;
		if (consumer->waterlodend && !(consumer->flags & (SHADER_HASREFLECT|SHADER_HASRIPPLEMAP)) &&
			VKBE_WaterConsumer(consumer) && VKBE_WaterFlag(consumer->passes->prog->name, "#CHEAPLOD") && R_SourceWaterLodCheap(batch))
		{
			// Past the end distance #CHEAPLOD replaces every pixel. Supply
			// neutral colour and depth, never the previous capture.
			extern cvar_t r_capturelog;
			shaderstate.tex_refraction = r_whiteimage;
			if (r_capturelog.ival)
				Con_Printf("[capture] VK waterlod %s frame %u\n", consumer->name, (unsigned int)host_framecount);
			return true;
		}
	}
#endif
	if (shared)
		batch = shared;
	sourcewater = cl.worldmodel->fromgame == fg_new &&
		(need & SHADER_HASREFRACTDEPTH) && !(need & (SHADER_HASPORTAL | SHADER_HASRIPPLEMAP));
	skywater = level && level == r_skyroomlevel && !shaderstate.watercapture && !(need & SHADER_HASRIPPLEMAP);	//FTESurf Patch 2855
	if (skywater)
	{
		vk_skywater.shared = VKBE_SkyWaterShares(need);
		if (vk_skywater.shared)
		{
			extern cvar_t r_capturelog;
			if (r_capturelog.ival)
				Con_Printf("[capture] VK skyshare %s frame %u\n", bs->name, (unsigned int)host_framecount);
			shaderstate.tex_refraction = (need & (SHADER_HASREFRACT | SHADER_HASREFRACTDEPTH)) ? &shaderstate.water[0].refraction.q_colour : r_nulltex;
			return true;
		}
		skywater = level == 1;	// its own: the main view's 3D sky only
	}
	// Only depth-bearing Source water gains a recursive capture. A portal's skyroom,
	// legacy paint-over portal, or portal inside a water capture does not.
	if (level && !(skywater && sourcewater) && (!sourcewater || !(cl.worldmodel->engineflags & MDLF_SOURCEBSP) ||
		shaderstate.watercapture || !vk_source_effects_active.ival || !BE_InPortalTarget()))
		return false;
	water = &shaderstate.water[level];
	oldbem = shaderstate.mode;
	oldil = shaderstate.identitylighting;
	oldilm = shaderstate.identitylightmap;
	reflection = !!(need & SHADER_HASREFLECT);
	refraction = !!(need & (SHADER_HASREFRACT | SHADER_HASREFRACTDEPTH));
	texcapture = refraction && (r_refract_fbo.ival || (need & SHADER_HASREFRACTDEPTH));
	drawreflect = reflection;
	drawrefract = texcapture;
	noents = bs->reflectnoents && !r_waterforcereflectentities.ival;
	// Use actual pixels, not the possibly scaled console dimensions. GL
	// clamps refraction's material scale to one and caps water per axis.
	reflectwidth = max(1, (int)(vid.fbpwidth * bs->portalfboscale));
	reflectheight = max(1, (int)(vid.fbpheight * bs->portalfboscale));
	refractwidth = max(1, (int)(vid.fbpwidth * min(1, bs->portalfboscale)));
	refractheight = max(1, (int)(vid.fbpheight * min(1, bs->portalfboscale)));
	if (r_watertargetsize.ival > 0 && !(need & SHADER_HASPORTAL))
	{
		const unsigned int cap = r_watertargetsize.ival;
		reflectwidth = min(reflectwidth, cap);
		reflectheight = min(reflectheight, cap);
		refractwidth = min(refractwidth, cap);
		refractheight = min(refractheight, cap);
	}
#ifdef GLQUAKE
	if (shared)
	{
		const qboolean compatible = VKBE_WaterCanShare(bs, consumer);
		drawreflect = reflection && !(sourcewaterheld & SHADER_HASREFLECT);
		drawrefract = texcapture && !(sourcewaterheld & SHADER_HASREFRACTDEPTH);
		// The backbuffer submits AFTER separately recorded RTTs: a later view could
		// overwrite a pending read, or an earlier direct writer clobber a new seed.
		// Only the first top-level view, on its own offscreen command buffer, can hold.
		remember = compatible && !sourcewaterheld && sourcewater && (cl.worldmodel->engineflags & MDLF_SOURCEBSP) &&
			vk.frame && vk.frame->backbuf && scene->cbuf != vk.window->cbuf && vk_water_history.views == 1 &&
			!level && !r_secondaryview && !r_refdef.insideportal && !r_refdef.capturekind &&
			r_refdef.stereomethod == STEREO_OFF && !(r_refdef.flags & (RDF_FISHEYE|RDF_NOWORLDMODEL|RDF_WORLDONLY)) &&
			!scene->cubeface && !vid.vr && cl.splitclients == 1 &&
			r_refdef.playerview == &cl.playerview[0] && !r_refdef.rt_destcolour[0].texname[0] &&
			!r_refdef.rt_depth.texname[0] && !(bs->flags & SHADER_AGEN_PORTAL) &&
			!batch->firstmesh && batch->meshes && batch->meshes <= countof(vk_water_history.members) &&
			drawrefract && BE_WaterKey(batch, &refract, true);
		if (remember)
		{
			extern unsigned int r_shadergeneration, r_batchgeneration;
			memset(&key, 0, sizeof(key));
			key.world = cl.worldmodel;
			key.multiplane = R_SourceWaterViewMulti();
			if (batch->ent != &r_worldentity)
			{
				const entity_t *e = batch->ent;
				key.owner = e->model;
				key.ownerkey = e->keynum;
				VectorCopy(e->origin, key.origin);
				memcpy(key.axis, e->axis, sizeof(key.axis));
				key.scale = e->scale;
			}
			key.server = cl.servercount;
			key.viewentity = r_refdef.playerview->viewentity;
			key.shader = bs;
			key.shadergen = r_shadergeneration;
			key.batchgen = r_batchgeneration;
			key.meshes = batch->meshes;
			VectorCopy(refract.plane.normal, key.plane);
			key.plane[3] = refract.plane.dist;
			key.mode = oldbem;
			key.novis = r_novis.ival;
			key.areabitsknown = r_refdef.areabitsknown;
			if (key.areabitsknown)
				memcpy(key.areabits, r_refdef.areabits, sizeof(key.areabits));
			key.msaa = vk.multisamplebits;
			key.depthformat = vk.depthformat;
			key.colourformat = vk.backbufformat;
			key.sceneflags = scene->rpassflags;
			key.need = need;
			key.noents = noents;
			key.samples = r_reflectmultisample.ival;
			key.area = r_viewarea;
			key.cluster = r_viewcluster;
			key.cluster2 = r_viewcluster2;
			key.flags = r_refdef.flags;
			key.fbwidth = vid.fbpwidth;
			key.fbheight = vid.fbpheight;
			key.rw = reflectwidth;
			key.rh = reflectheight;
			key.tw = refractwidth;
			key.th = refractheight;
			key.parallax = r_captureparallax.ival != 0;
			VectorCopy(r_refdef.vieworg, eye);
			memcpy(view, r_refdef.m_view, sizeof(view));
			view[12] = view[13] = view[14] = 0;
			memcpy(key.projection, r_refdef.m_projection_std, sizeof(key.projection));
			sourcewaterheld = VKBE_KeepWater(&key, water, batch->mesh, view, eye);
			drawreflect = reflection && !(sourcewaterheld & SHADER_HASREFLECT);
			drawrefract = !(sourcewaterheld & SHADER_HASREFRACTDEPTH);
			if (vk_water_history.turns)
				shaderstate.curentity = NULL; // rebuild even for consecutive world batches
		}
	}
#endif
	eligible = !level && !shared && (reflection || texcapture) && BE_WaterKey(batch, &reflect, false);
	if (eligible)
	{
		model_t *world = cl.worldmodel;
		refract.plane = reflect.plane;
		if (reflection)
		{
			vec3_t point;
			unsigned int contents2;
			int area2;
			BE_WaterMeshCentre(batch->ent, batch->mesh[batch->firstmesh], point);
			world->funcs.InfoForPoint(world, point, &reflect.area, &reflect.cluster, &reflect.contents);
			point[2] += reflect.contents ? 16 : -16;
			world->funcs.InfoForPoint(world, point, &area2, &reflect.cluster2, &contents2);
			if (contents2 & FTECONTENTS_SOLID)
				reflect.cluster2 = reflect.cluster;
			reflect.width = reflectwidth;
			reflect.height = reflectheight;
			reflect.mode = oldbem;
			reflect.noents = noents;
			drawreflect = !waterreuse.reflectvalid || !BE_WaterSameKey(&reflect, &waterreuse.reflect);
		}
		if (texcapture && world->pvsbytes && world->pvsbytes <= sizeof(waterreuse.scratch) &&
			world->funcs.ClusterPVS && world->funcs.ClusterForPoint && !r_novis.ival)
		{
			plane_t flipped;
			pvsbuffer_t vis;
			VectorNegate(refract.plane.normal, flipped.normal);
			flipped.dist = -refract.plane.dist;
			memset(waterreuse.scratch, 0, world->pvsbytes);
			vis.buffer = waterreuse.scratch;
			vis.buffersize = sizeof(waterreuse.scratch);
			waterpvs = BE_WaterPVS(batch, &flipped, &vis, sourcewater && batch->ent == &r_worldentity, false);
			refract.width = refractwidth;
			refract.height = refractheight;
			refract.type = (bs->flags & SHADER_HASREFRACTDEPTH) ? 3 : 2;
			refract.mode = oldbem;
			if (waterpvs)
				drawrefract = !waterreuse.refractvalid || !BE_WaterSameKey(&refract, &waterreuse.refract) ||
					memcmp(waterpvs, waterreuse.pvs, world->pvsbytes);
		}
	}
	if (developer.ival > 1 && !(host_framecount % 60) && ((reflection && !drawreflect) || (texcapture && !drawrefract)))
		Con_Printf("[vk water reuse] frame %i reflection %u refraction %u\n", host_framecount, reflection && !drawreflect, texcapture && !drawrefract);

	if (drawreflect || drawrefract)
	{
		VkMemoryBarrier resume = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
		const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
			VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		if (R2D_Flush)
			R2D_Flush();
#ifdef GLQUAKE
		if (!level)
		{
			vk_water_history.key.world = NULL;	// a non-shared writer also replaces these images
			if (drawreflect)
				vk_water_history.reused &= ~SHADER_HASREFLECT;
			if (drawrefract)
				vk_water_history.reused &= ~SHADER_HASREFRACTDEPTH;
			vk_water_history.turns &= vk_water_history.reused;
		}
#endif
		vkCmdEndRenderPass(scene->cbuf);
		if (drawreflect)
		{
			// The render-pass cache uses scene samples. Honor inherited or
			// equal explicit counts; independent sample counts need separate
			// render-pass keys. Refraction keeps its sampleable single depth.
#ifdef GLQUAKE
			if (!level)
				vk_water_history.reflect.depthvalid = false;
#endif
			water->reflection.rpassflags &= ~RP_MULTISAMPLE;
			if (!level && vk.multisamplebits > VK_SAMPLE_COUNT_1_BIT &&
				(r_reflectmultisample.ival < 0 || r_reflectmultisample.ival == (int)vk.multisamplebits))
				water->reflection.rpassflags |= RP_MULTISAMPLE;
			VKBE_RT_Gen(&water->reflection, NULL, reflectwidth, reflectheight, true, RT_IMAGEFLAGS);
			BE_WaterCapture(&water->reflection, batch, 1, noents, NULL, sourcewater, shared != NULL);
#ifdef GLQUAKE
			if (!level)
			{
				sourcewaterheld &= ~SHADER_HASREFLECT;
				if (shared)
					sourcewaterheld |= SHADER_HASREFLECT;
			}
#endif
			if (!level)
			{
				waterreuse.reflectvalid = eligible;
				waterreuse.reflect = reflect;
			}
		}
		if (!level)
			VKBE_SkyWaterDrawn((drawreflect ? SHADER_HASREFLECT : 0) | (drawrefract ? SHADER_HASREFRACTDEPTH : 0));
		if (drawrefract)
		{
			VKBE_RT_Gen(&water->refraction, NULL, refractwidth, refractheight, true, RT_IMAGEFLAGS);
			BE_WaterCapture(&water->refraction, batch, (need & SHADER_HASREFRACTDEPTH) ? 3 : 2, false, waterpvs, sourcewater, shared != NULL);
#ifdef GLQUAKE
			if (!level)
			{
				sourcewaterheld &= ~SHADER_HASREFRACTDEPTH;
				if (shared)
					sourcewaterheld |= SHADER_HASREFRACTDEPTH;
			}
#endif
			if (!level)
			{
				waterreuse.refractvalid = waterpvs != NULL;
				waterreuse.refract = refract;
				if (waterpvs)
					memcpy(waterreuse.pvs, waterpvs, cl.worldmodel->pvsbytes);
			}
		}
#ifdef GLQUAKE
		if (remember)
		{
			memcpy(vk_water_history.members, batch->mesh, key.meshes * sizeof(*batch->mesh));
			memcpy(&vk_water_history.key, &key, sizeof(key));
			vk_water_history.frame = host_framecount;
			if (drawrefract)
				VKBE_WaterFrame(&vk_water_history.refract, view, eye);
			if (drawreflect)
				VKBE_WaterFrame(&vk_water_history.reflect, view, eye);
		}
#endif
		// The resumed scene loads its colour and depth, including MSAA attachments.
		resume.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		resume.dstAccessMask = resume.srcAccessMask | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
		vkCmdPipelineBarrier(scene->cbuf, stages, stages, 0, 1, &resume, 0, NULL, 0, NULL);
		VKBE_ForgetBound();
		vkCmdBeginRenderPass(scene->cbuf, &scene->restartinfo, VK_SUBPASS_CONTENTS_INLINE);
		BE_WaterViewport(r_refdef.pxrect);
	}
	if (texcapture)
		shaderstate.tex_refraction = &water->refraction.q_colour;
	else if (refraction)
	{
		R_DrawPortal(batch, cl.worldmodel->batches, NULL, 3, false, NULL, false, false);
		shaderstate.tex_refraction = T_Gen_CurrentRender(false) ? *VKBE_CurrentRenderSlot() : r_nulltex;
	}
	/*
	if (bs->flags & SHADER_HASRIPPLEMAP)
	{
		vrect_t orect = r_refdef.vrect;
		pxrect_t oprect = r_refdef.pxrect;
		r_refdef.vrect.x = 0;
		r_refdef.vrect.y = 0;
		r_refdef.vrect.width = vid.fbvwidth/2;
		r_refdef.vrect.height = vid.fbvheight/2;
		r_refdef.pxrect.x = 0;
		r_refdef.pxrect.y = 0;
		r_refdef.pxrect.width = vid.fbpwidth/2;
		r_refdef.pxrect.height = vid.fbpheight/2;

		if (!shaderstate.tex_ripplemap)
		{
			//FIXME: can we use RGB8 instead?
			shaderstate.tex_ripplemap = Image_CreateTexture("***tex_ripplemap***", NULL, 0);
			if (!shaderstate.tex_ripplemap->num)
				qglGenTextures(1, &shaderstate.tex_ripplemap->num);
		}
		if (shaderstate.tex_ripplemap->width != r_refdef.pxrect.width || shaderstate.tex_ripplemap->height != r_refdef.pxrect.height)
		{
			shaderstate.tex_ripplemap->width = r_refdef.pxrect.width;
			shaderstate.tex_ripplemap->height = r_refdef.pxrect.height;
			GL_MTBind(0, GL_TEXTURE_2D, shaderstate.tex_ripplemap);
			qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F_ARB, r_refdef.pxrect.width, r_refdef.pxrect.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		}
		oldfbo = GLBE_FBO_Update(&shaderstate.fbo_reflectrefrac, 0, &shaderstate.tex_ripplemap, 1, r_nulltex, r_refdef.pxrect.width, r_refdef.pxrect.height, 0);
		r_refdef.pxrect.maxheight = shaderstate.fbo_reflectrefrac.rb_size[1];
		GL_ViewportUpdate();

		qglClearColor(0, 0, 0, 1);
		qglClear(GL_COLOR_BUFFER_BIT);

		r_refdef.vrect.x = 0;
		r_refdef.vrect.y = 0;
		r_refdef.vrect.width = vid.fbvwidth;
		r_refdef.vrect.height = vid.fbvheight;
		BE_RT_Begin(&water->refraction, vid.fbpwidth, vid.fbpheight);

		r_refdef.recurse+=1; //paranoid, should stop potential infinite loops
		GLBE_SubmitMeshes(cl.worldmodel->batches, SHADER_SORT_RIPPLE, SHADER_SORT_RIPPLE);
		r_refdef.recurse-=1;

		r_refdef.vrect = orect;
		r_refdef.pxrect = oprect;
		BE_RT_End();
	}
	*/
	VKBE_SelectMode(oldbem);
	shaderstate.identitylighting = oldil;
	//FTESurf Patch 2190: the nested view ended on BE_RotateForEntity(&r_worldentity) at identity lighting 1, and the
	//next world batch has the same entity, so VKBE_PrepareBatch kept that block: every world surface drawn after a
	//water/refract/portal capture lost exposure (GL reads identitylighting at each draw). Rebuild it with the outer view's.
	shaderstate.identitylightmap = oldilm;
	shaderstate.curentity = NULL;

	return true;
}

// The primary overview clears its own viewport. Nested captures still draw
// their normal sky and cannot reset the parent's overview decision.
static qboolean vk_voidoverview;

#include "vk_rigid_props.h"

cvar_t vk_refract_swap = CVARFD("vk_refract_swap", "1", CVAR_NOTFROMSERVER,
	"Faster glass and water refraction: the main view's own screen resolve becomes the screen copy, with no extra copy. 1 on, 0 off.");	//FTESurf Patch 2460
cvar_t vk_refract_rects = CVARFD("vk_refract_rects", "1", CVAR_NOTFROMSERVER,
	"Faster glass and ice: of several refracting props, each after the first copies only the part of the screen the last one covered. 1 on, 0 off.");	//FTESurf Patch 2765
static qboolean VKBE_ModelPane(const batch_t *b);
static qboolean VKBE_PaneRunBatch(const batch_t *b)
{
	const shader_t *s;
	const program_t *p;
	if (!b || !VKBE_ModelPane(b) || b->buildmeshes != R_GAlias_DrawBatch)
		return false;
	s = b->shader->remapto;
	p = s->prog ? s->prog : s->passes[0].prog;
	return p && VKBE_IsRefractProgram(p->name) && !s->numdeforms;
}
cvar_t vk_opaquelist = CVARFD("vk_opaquelist", "1", CVAR_NOTFROMSERVER,
	"Skip empty Source world batches. 0 full walk, 1 sparse, 2 check order against the full walk.");
cvar_t vk_opaque_sort = CVARFD("vk_opaque_sort", "1", CVAR_NOTFROMSERVER,	//FTESurf Patch 2951
	"Vulkan only: draw a map's solid surfaces grouped by how they are drawn, for less processor work. 0 draws them in the map file's order.");
#include "vk_opaque_list.h"

/*FTESurf Patch 2700: the card gets what this view has so far, and the view goes on in a new command buffer. Between two
  jobs r_latewarp 2's presenter, and the desktop, get their turn on it.*/
static struct vk_rendertarg *vk_splitview;	//the main view's target while it may be cut
static void VKBE_SplitView(void)
{
	const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
		VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	struct vk_rendertarg *targ = vk.rendertarg;
	VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	VkMemoryBarrier resume = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};

	vkCmdEndRenderPass(targ->cbuf);
	VkAssert(vkEndCommandBuffer(targ->cbuf));
	VKBE_FlushDynamicBuffers();
	VK_Submit_Work(targ->cbuf, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, NULL);

	targ->cbuf = VK_AllocFrameCBuf();
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	VkAssert(vkBeginCommandBuffer(targ->cbuf, &begin));
	VKBE_ResetPushState();
	VKBE_ForgetBound();
	resume.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	resume.dstAccessMask = resume.srcAccessMask | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
	vkCmdPipelineBarrier(targ->cbuf, stages, stages, 0, 1, &resume, 0, NULL, 0, NULL);
	vkCmdBeginRenderPass(targ->cbuf, &targ->restartinfo, VK_SUBPASS_CONTENTS_INLINE);
	BE_WaterViewport(r_refdef.pxrect);
}

//blend: ordered is its list (FTESurf Patch 2856)
static void BE_SubmitMeshesSortList(batch_t *sortlist, batch_t **ordered, const blendorder_t *blend)
{
	extern int r_skyroomlevel;
	batch_t *batch;
	vk_rigid_run_t run;
	const qboolean rigid = vk_rigid_props.ival && vk_prop_cache.ival && LittleLong(1) == 1 &&
		shaderstate.mode == BEM_STANDARD && (!r_refdef.recurse || r_refdef.recurse == r_skyroomlevel) &&
		cl.worldmodel && cl.worldmodel->fromgame == fg_new && !(r_refdef.flags & RDF_NOWORLDMODEL);
	const qboolean panes = vk_refract_rects.ival && shaderstate.mode == BEM_STANDARD && !r_refdef.recurse && vk.rendertarg && !vk_splitview;	//Patch 2765
	qboolean pane;
	int known = 0;	//Patch 2856: the draws up to the blend order's next copy are 1: anywhere, 2: inside its rect
	const unsigned char *copy = (blend && panes) ? blend->copy : NULL;
	size_t at;
	run.count = 0;
	for (batch = ordered ? *ordered++ : sortlist; batch; batch = ordered ? *ordered++ : batch->next)
	{
		if (batch->meshes == batch->firstmesh)
			continue;
		if (copy)
		{	//Patch 2765's panes with all that is drawn before the next one
			at = ordered - 1 - blend->list;
			if (known && !vk_panerun.calls)
				VKBE_PaneRunEnd();	//it did not draw after all
			else if (known == 1 || (known && copy[at]))
				VKBE_PaneRunDrawn();
			if (known == 1 || !vk_panerun.active)
				known = 0;
			if (copy[at])
			{
				known = copy[at];
				vk_panerun.known = vk_panerun.follows = known == 2;
				memcpy(vk_panerun.rect, blend->rect[at], sizeof(vk_panerun.rect));
				vk_panerun.calls = 0;
				vk_panerun.active = true;
			}
		}
		pane = panes && !known && VKBE_PaneRunBatch(batch);
		if (!pane && !known)
			VKBE_PaneRunEnd();
#ifdef RTLIGHTS
		if (VKBE_TryReuseSourceReceiver(batch))
		{
			RQuantAdd(RQUANT_ENTBATCHES, 1);
			continue;
		}
#endif

		// Ordinary alias building only updates CPU scratch state. All other
		// builders and all sky/RTT branches are order barriers.
		if (run.count && (batch->buildmeshes != R_GAlias_DrawBatch ||
			(batch->shader->flags & (SHADER_SKY | SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASRIPPLEMAP))))
			VKBE_DrawRigidRun(&run);
		if (batch->buildmeshes)
			batch->buildmeshes(batch);
		if (batch->meshes == batch->firstmesh)
			continue; // A builder can drop an alias batch; don't start captures for it.

		if (batch->shader->flags & SHADER_NODLIGHT)
			if (shaderstate.mode == BEM_LIGHT)
				continue;
#if defined(RTLIGHTS) && defined(GLQUAKE)
		if (vk_lamps.walk && VKBE_LampDrew(batch))
			continue;	//FTESurf Patch 2762
#endif

		if (batch->shader->flags & SHADER_SKY)
		{
			if (vk_voidoverview && !r_refdef.recurse)
				continue;
			if (shaderstate.mode == BEM_STANDARD || shaderstate.mode == BEM_DEPTHDARK)
			{
				if (R_DrawSkyChain (batch))
					continue;
			}
			else if (shaderstate.mode != BEM_FOG && shaderstate.mode != BEM_CREPUSCULAR && shaderstate.mode != BEM_WIREFRAME)
				continue;
		}

		if ((batch->shader->flags & (SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASRIPPLEMAP)) && shaderstate.mode != BEM_WIREFRAME)
		{
			if (!BE_GenerateRefraction(batch, batch->shader))
				continue;
			//GL Patch 220: a capture's scene refilled the mesh alias batches share (a portal door is one)
			if (batch->buildmeshes)
			{
				batch->buildmeshes(batch);
				if (!batch->mesh || batch->meshes == batch->firstmesh)
					continue;
			}
		}

		if (rigid && batch->buildmeshes == R_GAlias_DrawBatch && batch->meshes - batch->firstmesh == 1 &&
			batch->ent && batch->ent->model && (batch->ent->model->engineflags & MDLF_SOURCEPITCH) &&
			!(batch->ent->flags & (RF_DEPTHHACK | RF_WEAPONMODEL)) &&
			(batch->shader->sort == SHADER_SORT_OPAQUE || batch->shader->sort == SHADER_SORT_SEETHROUGH))
		{
			VKBE_PrepareBatch(batch);
			if (VKBE_QueueRigidProp(&run, batch))
				continue;
		}
		if (run.count)
			VKBE_PaneRunEnd();
		VKBE_DrawRigidRun(&run);
		if (pane)
		{
			float m[16], mvp[16];
			VKBE_EntityMatrices(batch->ent, batch->ent->model, m, mvp);
			vk_panerun.known = R_AliasScreenRect(batch, mvp, vk_panerun.rect);
			vk_panerun.follows = VKBE_PaneRunBatch(ordered ? *ordered : batch->next);
			vk_panerun.calls = 0;
			vk_panerun.active = true;
		}

		if (vk_scene_census)
		{
			vk_census_list = sortlist;
			VKBE_SubmitBatch(batch);
			vk_census_list = NULL;
		}
		else
			VKBE_SubmitBatch(batch);
		if (pane)
			VKBE_PaneRunDrawn();
		if (vk_splitview && vk_splitview == vk.rendertarg && !r_refdef.recurse && shaderstate.mode == BEM_STANDARD && VK_LateWarp2_Cut())
			VKBE_SplitView();
	}
	VKBE_PaneRunEnd();
	VKBE_DrawRigidRun(&run);
}


/*generates a new modelview matrix, as well as vpn vectors*/
static void R_MirrorMatrix(plane_t *plane)
{
	float mirror[16];
	float view[16];
	float result[16];

	vec3_t pnorm;
	VectorNegate(plane->normal, pnorm);

	mirror[0] = 1-2*pnorm[0]*pnorm[0];
	mirror[1] = -2*pnorm[0]*pnorm[1];
	mirror[2] = -2*pnorm[0]*pnorm[2];
	mirror[3] = 0;

	mirror[4] = -2*pnorm[1]*pnorm[0];
	mirror[5] = 1-2*pnorm[1]*pnorm[1];
	mirror[6] = -2*pnorm[1]*pnorm[2] ;
	mirror[7] = 0;

	mirror[8]  = -2*pnorm[2]*pnorm[0];
	mirror[9]  = -2*pnorm[2]*pnorm[1];
	mirror[10] = 1-2*pnorm[2]*pnorm[2];
	mirror[11] = 0;

	mirror[12] = -2*pnorm[0]*plane->dist;
	mirror[13] = -2*pnorm[1]*plane->dist;
	mirror[14] = -2*pnorm[2]*plane->dist;
	mirror[15] = 1;

	view[0] = vpn[0];
	view[1] = vpn[1];
	view[2] = vpn[2];
	view[3] = 0;

	view[4] = -vright[0];
	view[5] = -vright[1];
	view[6] = -vright[2];
	view[7] = 0;

	view[8]  = vup[0];
	view[9]  = vup[1];
	view[10] = vup[2];
	view[11] = 0;

	view[12] = r_refdef.vieworg[0];
	view[13] = r_refdef.vieworg[1];
	view[14] = r_refdef.vieworg[2];
	view[15] = 1;

	VectorMA(r_refdef.vieworg, 0.25, plane->normal, r_refdef.pvsorigin);

	Matrix4_Multiply(mirror, view, result);

	vpn[0] = result[0];
	vpn[1] = result[1];
	vpn[2] = result[2];

	vright[0] = -result[4];
	vright[1] = -result[5];
	vright[2] = -result[6];

	vup[0] = result[8];
	vup[1] = result[9];
	vup[2] = result[10];

	r_refdef.vieworg[0] = result[12];
	r_refdef.vieworg[1] = result[13];
	r_refdef.vieworg[2] = result[14];
}
static entity_t *R_NearestPortal(plane_t *plane)
{
	int i;
	entity_t *best = NULL;
	float dist, bestd = 0;
	//for q3-compat, portals on world scan for a visedict to use for their view.
	for (i = 0; i < cl_numvisedicts; i++)
	{
		if (cl_visedicts[i].rtype == RT_PORTALSURFACE)
		{
			dist = DotProduct(cl_visedicts[i].origin, plane->normal)-plane->dist;
			dist = fabs(dist);
			if (dist < 64 && (!best || dist < bestd))
				best = &cl_visedicts[i];
		}
	}
	return best;
}

static void TransformCoord(vec3_t in, vec3_t planea[3], vec3_t planeo, vec3_t viewa[3], vec3_t viewo, vec3_t result)
{
	int		i;
	vec3_t	local;
	vec3_t	transformed;
	float	d;

	local[0] = in[0] - planeo[0];
	local[1] = in[1] - planeo[1];
	local[2] = in[2] - planeo[2];

	VectorClear(transformed);
	for ( i = 0 ; i < 3 ; i++ )
	{
		d = DotProduct(local, planea[i]);
		VectorMA(transformed, d, viewa[i], transformed);
	}

	result[0] = transformed[0] + viewo[0];
	result[1] = transformed[1] + viewo[1];
	result[2] = transformed[2] + viewo[2];
}
static void TransformDir(vec3_t in, vec3_t planea[3], vec3_t viewa[3], vec3_t result)
{
	int		i;
	float	d;
	vec3_t tmp;

	VectorCopy(in, tmp);

	VectorClear(result);
	for ( i = 0 ; i < 3 ; i++ )
	{
		d = DotProduct(tmp, planea[i]);
		VectorMA(result, d, viewa[i], result);
	}
}

void R_ObliqueNearClip(float *viewmat, mplane_t *wplane);
void CL_DrawDebugPlane(float *normal, float dist, float r, float g, float b, qboolean enqueue);
// As in GLR_RenderScene, dynamic entities belong to each camera. Props
// appended by earlier world walks do not. Don't truncate the parent's
// list: its queued batches still point into it until submission completes.
static void VKBE_DrawChildScene(void)
{
	extern cvar_t r_nestedents;
	const int count = cl_numvisedicts, depth = r_refdef.recurse;
	const qboolean census = vk_scene_census && depth > 0 && depth < R_MAX_RECURSE;
	double start;
	int draws;
	if (r_nestedents.ival && r_visdynamic < count)
	{
		r_refdef.visskipfrom = r_visdynamic;
		r_refdef.visskipto = count;
	}
	if (census)
	{
		r_vs_views[depth]++;
		if (r_refdef.capturekind)
			r_vs_capviews++;
		R_ViewStatsEnter(depth, &start, &draws);
	}
	Surf_DrawWorld();
	if (census)
		R_ViewStatsLeave(depth, start, draws, R_ViewStatsKind());
	cl_numvisedicts = count;
	// The caller restores the entire parent refdef, including skip bounds.
}

#if defined(GLQUAKE) && defined(CSQC_DAT)
// Only the stock linked door samples the far view at the fragment's screen
// position. The portal gun warps UVs; animated vertices can leave xyz_array's bounds.
static qboolean VKBE_DoorAperture(const batch_t *batch)
{
	const shader_t *s = batch->shader;
	const program_t *p;
	unsigned int i;
	if (!s || s->remapto != s || s->numpasses != 1 || s->numdeforms || s->portalfboscale != 1 ||
		!batch->mesh || batch->firstmesh >= batch->meshes || !batch->ent ||
		(batch->ent->flags & (RF_DEPTHHACK | RF_WEAPONMODEL | RF_XFLIP)) || batch->ent->scale < 0)
		return false;
	p = s->prog ? s->prog : s->passes[0].prog;
	if (!p || !p->stockvkprogram || !p->name || strcmp(p->name, "ftesurf_portal"))
		return false;
	for (i = batch->firstmesh; i < batch->meshes; i++)
	{
		const mesh_t *m = batch->mesh[i];
		if (!m || m->numbones || m->xyz2_array)
			return false;
	}
	return true;
}
#endif

static void R_DrawPortal(batch_t *batch, batch_t **blist, batch_t *depthmasklist[2], int portaltype, qboolean reflectnoents, qbyte *waterpvs, qboolean sourcewater, qboolean sharedwater)
{
	entity_t *view;
	plane_t plane, oplane;
#ifdef CSQC_DAT
	plane_t exitclip;
#endif
	float vmat[16];
	refdef_t oldrefdef;
	vec3_t r;
	mesh_t *mesh = batch->mesh ? batch->mesh[batch->firstmesh] : NULL;	//an alias batch that built nothing has none
	pvsbuffer_t newvis;
	float ivmat[16], trmat[16];
	const qboolean portal = !portaltype;
	const qboolean oldwatercapture = shaderstate.watercapture, oldvoidview = r_voidview;
	const texid_t oldrefraction = shaderstate.tex_refraction;
	const int oldarea = r_viewarea, oldcluster = r_viewcluster, oldcluster2 = r_viewcluster2;
	vec3_t oldvpn, oldright, oldup, oldorigin;
	qboolean portalview, waterinportal;
#if defined(GLQUAKE) && defined(CSQC_DAT)
	qboolean door = false;
#endif

	if (r_refdef.recurse >= R_MAX_RECURSE-1)
		return;
	//BE_GeneratePortalView's own target, not the legacy loop's paint-over into the scene
	portalview = portal && vk.rendertarg == &shaderstate.rt_portal[r_refdef.recurse];
	waterinportal = sourcewater && r_refdef.recurse;

	if (!mesh || !mesh->xyz_array || !mesh->numvertexes)
		return;

	if (!mesh->normals_array)
	{
		VectorSet(plane.normal, 0, 0, 1);
	}
	else
	{
		VectorCopy(mesh->normals_array[0], plane.normal);
	}

	if (batch->ent == &r_worldentity)
	{
		plane.dist = DotProduct(mesh->xyz_array[0], plane.normal);
	}
	else
	{
		vec3_t point;
		VectorCopy(plane.normal, oplane.normal);
		//rotate the surface normal around its entity's matrix
		plane.normal[0] = oplane.normal[0]*batch->ent->axis[0][0] + oplane.normal[1]*batch->ent->axis[1][0] + oplane.normal[2]*batch->ent->axis[2][0];
		plane.normal[1] = oplane.normal[0]*batch->ent->axis[0][1] + oplane.normal[1]*batch->ent->axis[1][1] + oplane.normal[2]*batch->ent->axis[2][1];
		plane.normal[2] = oplane.normal[0]*batch->ent->axis[0][2] + oplane.normal[1]*batch->ent->axis[1][2] + oplane.normal[2]*batch->ent->axis[2][2];

		//rotate some point on the mesh around its entity's matrix
		point[0] = mesh->xyz_array[0][0]*batch->ent->axis[0][0] + mesh->xyz_array[0][1]*batch->ent->axis[1][0] + mesh->xyz_array[0][2]*batch->ent->axis[2][0] + batch->ent->origin[0];
		point[1] = mesh->xyz_array[0][0]*batch->ent->axis[0][1] + mesh->xyz_array[0][1]*batch->ent->axis[1][1] + mesh->xyz_array[0][2]*batch->ent->axis[2][1] + batch->ent->origin[1];
		point[2] = mesh->xyz_array[0][0]*batch->ent->axis[0][2] + mesh->xyz_array[0][1]*batch->ent->axis[1][2] + mesh->xyz_array[0][2]*batch->ent->axis[2][2] + batch->ent->origin[2];

		//now we can figure out the plane dist
		plane.dist = DotProduct(point, plane.normal);
	}

	//if we're too far away from the surface, don't draw anything
	if (batch->shader->flags & SHADER_AGEN_PORTAL)
	{
		/*there's a portal alpha blend on that surface, that fades out after this distance*/
		if (DotProduct(r_refdef.vieworg, plane.normal)-plane.dist > batch->shader->portaldist)
			return;
	}
	//if we're behind it, then also don't draw anything. for our purposes, behind is when the entire near clipplane is behind.
	if (DotProduct(r_refdef.vieworg, plane.normal)-plane.dist < -r_refdef.mindist)
		return;

	TRACE(("R_DrawPortal: portal type %i\n", portaltype));
	if (developer.ival > 1 && !(host_framecount % 60) &&
		(vk.rendertarg == &shaderstate.water[r_refdef.recurse].reflection ||
		 vk.rendertarg == &shaderstate.water[r_refdef.recurse].refraction))
		Con_Printf("[vk water capture] frame %i type %i plane %.3f %.3f %.3f %.3f\n",
			host_framecount, portaltype, plane.normal[0], plane.normal[1], plane.normal[2], plane.dist);

	oldrefdef = r_refdef;
	VectorCopy(vpn, oldvpn);
	VectorCopy(vright, oldright);
	VectorCopy(vup, oldup);
	VectorCopy(r_origin, oldorigin);
	shaderstate.watercapture = oldwatercapture || !portal;
	shaderstate.tex_refraction = r_nulltex;
	r_refdef.recurse+=1;
	// Do not apply the portal's oblique Z row to a different camera or to
	// type 3's sampleable depth. XY and W remain aligned with the parent.
	if (waterinportal)
		memcpy(r_refdef.m_projection_std, r_refdef.m_projection_noclip, sizeof(r_refdef.m_projection_std));

	// Capture targets are independent of the primary view's 3D-sky result;
	// a portal's view draws its own 3D sky (VKBE_DrawWorld), as on GL.
	if (sourcewater || portaltype == 1 || portalview)
		r_refdef.flags &= ~RDF_SKIPSKY;
	r_refdef.capturekind = portaltype;
	if (portalview)
		r_refdef.insideportal = true;
	if (portaltype == 1)
	{
		// Source water without $reflectentities draws only world geometry in
		// the reflection. The VBSP walk skips props, and batching skips the
		// already-visible entities; the caller's refdef is restored below.
		if (reflectnoents)
		{
			r_refdef.flags |= RDF_NOENTS;
			r_refdef.firstvisedict = cl_numvisedicts;
		}
	}

	r_refdef.externalview = true;

	switch(portaltype)
	{
	case 1: /*fbo explicit mirror (fucked depth, working clip plane)*/
		//fixme: pvs is surely wrong?
//		r_refdef.flipcull ^= SHADER_CULL_FLIP;
		R_MirrorMatrix(&plane);
		Matrix4x4_CM_ModelViewMatrixFromAxis(vmat, vpn, vright, vup, r_refdef.vieworg);

		BE_WaterMeshCentre(batch->ent, mesh, r_refdef.pvsorigin);
		if (batch->ent && batch->ent != &r_worldentity)
			VectorMA(r_refdef.pvsorigin, 0.1, plane.normal, r_refdef.pvsorigin);	//off the glass, as GL's
		if (sharedwater && cl.worldmodel && cl.worldmodel->pvsbytes &&
			cl.worldmodel->funcs.ClusterPVS && cl.worldmodel->funcs.ClusterForPoint && !r_novis.ival)
		{
			newvis.buffer = alloca(newvis.buffersize = cl.worldmodel->pvsbytes);
			r_refdef.forcedvis = BE_WaterPVS(batch, &plane, &newvis, true, true);
			r_refdef.forcevis = r_refdef.forcedvis != NULL;
		}
		break;
	
	case 2:	/*fbo refraction (fucked depth, working clip plane)*/
	case 3:	/*screen copy refraction (screen depth, fucked clip planes)*/
		/*refraction image (same view, just with things culled*/
		r_refdef.externalview = oldrefdef.externalview;
		VectorNegate(plane.normal, plane.normal);
		plane.dist = -plane.dist;

		//use the player's origin for r_viewleaf, because there's not much we can do anyway*/
		VectorCopy(r_origin, r_refdef.pvsorigin);

		if (cl.worldmodel && cl.worldmodel->pvsbytes && cl.worldmodel->funcs.ClusterPVS && cl.worldmodel->funcs.ClusterForPoint && !r_novis.ival)
		{
			if (waterpvs)
				r_refdef.forcedvis = waterpvs;
			else
			{
				newvis.buffer = alloca(newvis.buffersize=cl.worldmodel->pvsbytes);
				r_refdef.forcedvis = BE_WaterPVS(batch, &plane, &newvis, sourcewater && batch->ent == &r_worldentity, false);
			}
			r_refdef.forcevis = r_refdef.forcedvis != NULL;
		}
		Matrix4x4_CM_ModelViewMatrixFromAxis(vmat, vpn, vright, vup, r_refdef.vieworg);
#ifdef GLQUAKE
		if (sourcewater && R_SourceRefractIntoAir(&oldrefdef, batch, portaltype, &plane))
		{
			CL_BlendFog(&r_refdef.globalfog, &cl.oldfog[FOGTYPE_AIR], realtime, &cl.fog[FOGTYPE_AIR]);
			r_refdef.sourcewaterfog = false;
		}
#endif
		break;

	case 0:		/*q3 portal*/
	default:
#ifdef CSQC_DAT
		if (CSQC_SetupToRenderPortal(batch->ent->keynum, &exitclip))
		{
#ifdef GLQUAKE
			door = portalview && VKBE_DoorAperture(batch);
#endif
			Matrix4x4_CM_ModelViewMatrixFromAxis(vmat, vpn, vright, vup, r_refdef.vieworg);
			if (DotProduct(exitclip.normal, exitclip.normal) > 0.99f)
				plane = exitclip;
			else
			{
				oplane = plane;
				// Transform the old surface plane into the new view matrix.
				Matrix4_Invert(r_refdef.m_view, ivmat);
				Matrix4_Multiply(ivmat, vmat, trmat);
				plane.normal[0] = -(oplane.normal[0] * trmat[0] + oplane.normal[1] * trmat[1] + oplane.normal[2] * trmat[2]);
				plane.normal[1] = -(oplane.normal[0] * trmat[4] + oplane.normal[1] * trmat[5] + oplane.normal[2] * trmat[6]);
				plane.normal[2] = -(oplane.normal[0] * trmat[8] + oplane.normal[1] * trmat[9] + oplane.normal[2] * trmat[10]);
				plane.dist = -oplane.dist + trmat[12]*oplane.normal[0] + trmat[13]*oplane.normal[1] + trmat[14]*oplane.normal[2];
			}

			if (Cvar_Get("temp_useplaneclip", "1", 0, "temp")->ival)
				portaltype = 1;	//make sure the near clipplane is used.
		}
		else
#endif
			if (!(view = R_NearestPortal(&plane)) || VectorCompare(view->origin, view->oldorigin))
		{
			//a portal with no portal entity, or a portal rentity with an origin equal to its oldorigin, is a mirror.
//			r_refdef.flipcull ^= SHADER_CULL_FLIP;
			R_MirrorMatrix(&plane);
			Matrix4x4_CM_ModelViewMatrixFromAxis(vmat, vpn, vright, vup, r_refdef.vieworg);

			BE_WaterMeshCentre(batch->ent, mesh, r_refdef.pvsorigin);

			portaltype = 1;
		}
		else
		{
			float d;
			vec3_t paxis[3], porigin, vaxis[3], vorg;
			void PerpendicularVector( vec3_t dst, const vec3_t src );

			oplane = plane;

			/*calculate where the surface is meant to be*/
			VectorCopy(mesh->normals_array[0], paxis[0]);
			PerpendicularVector(paxis[1], paxis[0]);
			CrossProduct(paxis[0], paxis[1], paxis[2]);
			d = DotProduct(view->origin, plane.normal) - plane.dist;
			VectorMA(view->origin, -d, paxis[0], porigin);

			/*grab the camera origin*/
			VectorNegate(view->axis[0], vaxis[0]);
			VectorNegate(view->axis[1], vaxis[1]);
			VectorCopy(view->axis[2], vaxis[2]);
			VectorCopy(view->oldorigin, vorg);

			VectorCopy(vorg, r_refdef.pvsorigin);

			/*rotate it a bit*/
			if (view->framestate.g[FS_REG].frame[1])	//oldframe
			{
				if (view->framestate.g[FS_REG].frame[0])	//newframe
					d = realtime * view->framestate.g[FS_REG].frame[0];	//newframe
				else
					d = view->skinnum + sin(realtime)*4;
			}
			else
				d = view->skinnum;

			if (d)
			{
				vec3_t rdir;
				VectorCopy(vaxis[1], rdir);
				RotatePointAroundVector(vaxis[1], vaxis[0], rdir, d);
				CrossProduct(vaxis[0], vaxis[1], vaxis[2]);
			}

			TransformCoord(oldrefdef.vieworg, paxis, porigin, vaxis, vorg, r_refdef.vieworg);
			TransformDir(vpn, paxis, vaxis, vpn);
			TransformDir(vright, paxis, vaxis, vright);
			TransformDir(vup, paxis, vaxis, vup);
			Matrix4x4_CM_ModelViewMatrixFromAxis(vmat, vpn, vright, vup, r_refdef.vieworg);

			//transform the old surface plane into the new view matrix
			if (Matrix4_Invert(r_refdef.m_view, ivmat))
			{
				Matrix4_Multiply(ivmat, vmat, trmat);
				plane.normal[0] = -(oplane.normal[0] * trmat[0] + oplane.normal[1] * trmat[1] + oplane.normal[2] * trmat[2]);
				plane.normal[1] = -(oplane.normal[0] * trmat[4] + oplane.normal[1] * trmat[5] + oplane.normal[2] * trmat[6]);
				plane.normal[2] = -(oplane.normal[0] * trmat[8] + oplane.normal[1] * trmat[9] + oplane.normal[2] * trmat[10]);
				plane.dist = -oplane.dist + trmat[12]*oplane.normal[0] + trmat[13]*oplane.normal[1] + trmat[14]*oplane.normal[2];
				portaltype = 1;
			}
		}
		break;
	}

	/*FIXME: can we get away with stenciling the screen?*/
	/*Add to frustum culling instead of clip planes?*/
/*	if (qglClipPlane && portaltype)
	{
		GLdouble glplane[4];
		glplane[0] = plane.normal[0];
		glplane[1] = plane.normal[1];
		glplane[2] = plane.normal[2];
		glplane[3] = plane.dist;
		qglClipPlane(GL_CLIP_PLANE0, glplane);
		qglEnable(GL_CLIP_PLANE0);
	}
*/
	R_SetFrustum (r_refdef.m_projection_std, vmat);
#ifdef GLQUAKE
	// A linked door samples the far view only through its aperture. Keep the
	// full target and projection; restrict only the CPU walk, before oblique Z.
#ifdef CSQC_DAT
	if (door)
		R_PortalApertureFrustum(batch, &oldrefdef, vmat);
#endif
	//FTESurf Patch 2505: a shared refraction serving water on several planes is not cut at its own (gl_backend.c wv->multi)
	if (r_refdef.frustum_numplanes < MAXFRUSTUMPLANES && !(sharedwater && (portaltype == 2 || portaltype == 3) && R_SourceWaterViewMulti()))
#else
	if (r_refdef.frustum_numplanes < MAXFRUSTUMPLANES)
#endif
	{
		extern int SignbitsForPlane (mplane_t *out);
		mplane_t fp;
		VectorCopy(plane.normal, fp.normal);
		fp.dist = plane.dist;

//		if (DotProduct(fp.normal, vpn) < 0)
//		{
//			VectorNegate(fp.normal, fp.normal);
//			fp.dist *= -1;
//		}

		fp.type = PLANE_ANYZ;
		fp.signbits = SignbitsForPlane (&fp);

		if (portaltype == 1 || portaltype == 2)
			R_ObliqueNearClip(vmat, &fp);

		//our own culling should be an epsilon forwards so we don't still draw things behind the line due to precision issues.
		fp.dist += 0.01;
		r_refdef.frustum[r_refdef.frustum_numplanes++] = fp;
	}

#ifdef GLQUAKE
	if (portaltype == 1 && sharedwater && sourcewater && !oldrefdef.recurse && r_captureparallax.ival &&
		!(vk.rendertarg->rpassflags & RP_MULTISAMPLE))
		vk_water_history.reflect.depthvalid = VKBE_WaterDepth(r_refdef.m_projection_std, vk_water_history.reflect.inverseW);
#endif

	//force culling to update to match the new front face.
//	memcpy(r_refdef.m_view, vmat, sizeof(float)*16);
#if 0
	if (depthmasklist)
	{
		/*draw already-drawn portals as depth-only, to ensure that their contents are not harmed*/
		/*we can only do this AFTER the oblique perspective matrix is calculated, to avoid depth inconsistancies, while we still have the old view matrix*/
		int i;
		batch_t *dmask = NULL;
		//portals to mask are relative to the old view still.
		GLBE_SelectEntity(&r_worldentity);
		currententity = NULL;
		if (gl_config.arb_depth_clamp)
			qglEnable(GL_DEPTH_CLAMP_ARB);	//ignore the near clip plane(ish), this means nearer portals can still mask further ones.
		GL_ForceDepthWritable();
		GLBE_SelectMode(BEM_DEPTHONLY);
		for (i = 0; i < 2; i++)
		{
			for (dmask = depthmasklist[i]; dmask; dmask = dmask->next)
			{
				if (dmask == batch)
					continue;
				if (dmask->meshes == dmask->firstmesh)
					continue;
				GLBE_SubmitBatch(dmask);
			}
		}
		GLBE_SelectMode(BEM_STANDARD);
		if (gl_config.arb_depth_clamp)
			qglDisable(GL_DEPTH_CLAMP_ARB);

		currententity = NULL;
	}
#endif

	currententity = NULL;

	//now determine the stuff the backend will use.
	memcpy(r_refdef.m_view, vmat, sizeof(float)*16);
	VectorAngles(vpn, vup, r_refdef.viewangles, false);
	VectorCopy(r_refdef.vieworg, r_origin);

	//determine r_refdef.flipcull & SHADER_CULL_FLIP based upon whether right is right or not.
	CrossProduct(vpn, vup, r);
	if (DotProduct(r, vright) < 0)
		r_refdef.flipcull |= SHADER_CULL_FLIP;
	else
		r_refdef.flipcull &= ~SHADER_CULL_FLIP;
	if (r_refdef.m_projection_std[5]<0)
		r_refdef.flipcull ^= SHADER_CULL_FLIP;

	VKBE_SelectEntity(&r_worldentity);

	//GL Patch 287: the far side's areas, not the near view's latched ones (restored with oldrefdef)
	if (portal && r_portalareas.ival)
		r_refdef.areabitsknown = false;
	Surf_SetupFrame();
	VKBE_DrawChildScene();

#if 0
	if (r_portaldrawplanes.ival)
	{
		//the front of the plane should generally point away from the camera, and will be drawn in bright green. woo
		CL_DrawDebugPlane(plane.normal, plane.dist+0.01, 0.0, 0.5, 0.0, false);
		CL_DrawDebugPlane(plane.normal, plane.dist-0.01, 0.0, 0.5, 0.0, false);
		//the back of the plane points towards the camera, and will be drawn in blue, for the luls
		VectorNegate(plane.normal, plane.normal);
		plane.dist *= -1;
		CL_DrawDebugPlane(plane.normal, plane.dist+0.01, 0.0, 0.0, 0.2, false);
		CL_DrawDebugPlane(plane.normal, plane.dist-0.01, 0.0, 0.0, 0.2, false);
	}
#endif


	r_refdef = oldrefdef;
	shaderstate.watercapture = oldwatercapture;
	shaderstate.tex_refraction = oldrefraction;
	r_voidview = oldvoidview;
	r_viewarea = oldarea;
	r_viewcluster = oldcluster;
	r_viewcluster2 = oldcluster2;

	// AngleVectors would lose the handedness of a reflected parent basis.
	VectorCopy(oldvpn, vpn);
	VectorCopy(oldright, vright);
	VectorCopy(oldup, vup);
	VectorCopy(oldorigin, r_origin);

	VKBE_SelectEntity(&r_worldentity);

	TRACE(("GLR_DrawPortal: portal drawn\n"));

	currententity = NULL;
}

static void BE_SubmitMeshesPortals(batch_t **worldlist, batch_t *dynamiclist)
{
	batch_t *batch, *old;
	int i;
	/*attempt to draw portal shaders*/
	if (shaderstate.mode == BEM_STANDARD)
	{
		for (i = 0; i < 2; i++)
		{
			for (batch = i?dynamiclist:worldlist[SHADER_SORT_PORTAL]; batch; batch = batch->next)
			{
				if (batch->meshes == batch->firstmesh)
					continue;
				//paints itself from the sort list (BE_GeneratePortalView), as GL Patch 210
				if (batch->shader && (batch->shader->flags & SHADER_HASPORTAL))
					continue;

				if (batch->buildmeshes)
					batch->buildmeshes(batch);

				/*draw already-drawn portals as depth-only, to ensure that their contents are not harmed*/
				VKBE_SelectMode(BEM_DEPTHONLY);
				for (old = worldlist[SHADER_SORT_PORTAL]; old && old != batch; old = old->next)
				{
					if (old->meshes == old->firstmesh)
						continue;
					VKBE_SubmitBatch(old);
				}
				if (!old)
				{
					for (old = dynamiclist; old != batch; old = old->next)
					{
						if (old->meshes == old->firstmesh)
							continue;
						VKBE_SubmitBatch(old);
					}
				}
				VKBE_SelectMode(BEM_STANDARD);

				R_DrawPortal(batch, worldlist, NULL, 0, false, NULL, false, false);

				{
					VkClearAttachment clr;
					VkClearRect rect;
					clr.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
					clr.clearValue.depthStencil.depth = 1;
					clr.clearValue.depthStencil.stencil = 0;
					clr.colorAttachment = 1;
					rect.rect.offset.x = r_refdef.pxrect.x;
					rect.rect.offset.y = r_refdef.pxrect.y;
					rect.rect.extent.width = r_refdef.pxrect.width;
					rect.rect.extent.height = r_refdef.pxrect.height;
					rect.layerCount = 1;
					rect.baseArrayLayer = 0;
					vkCmdClearAttachments(vk.rendertarg->cbuf, 1, &clr, 1, &rect);
				}
				VKBE_SelectMode(BEM_DEPTHONLY);
				VKBE_SubmitBatch(batch);
				VKBE_SelectMode(BEM_STANDARD);
			}
		}
	}
}

#include "vk_pane_order.h"

#include "vk_sky_mask.h"	//FTESurf Patch 3022

batch_t *Surf_ViewBlendRuns(batch_t **worldbatches);	//r_surf.c, FTESurf Patch 2307
void VKBE_SubmitMeshes (batch_t **worldbatches, batch_t **blist, int first, int stop)
{
	extern void R_SkyboxSortBegin(void);
	extern void R_SkyroomBoxBackstop(void);	//FTESurf Patch 2306
	batch_t **orderedlists[SHADER_SORT_COUNT] = {0};
	batch_t **paneorder = VKBE_PaneOrder(blist, first, stop, orderedlists);
	blendorder_t *blend;
	int i;

	for (i = first; i < stop; i++)
	{
		if (i == SHADER_SORT_SKY)
			R_SkyboxSortBegin();
		if (i == SHADER_SORT_BLEND && first > SHADER_SORT_SEETHROUGH && stop > SHADER_SORT_NEAREST && shaderstate.mode == BEM_STANDARD &&
			(blend = Surf_BlendOrder(worldbatches, blist, orderedlists)))
		{	//FTESurf Patch 2856: ADDITIVE and NEAREST with it
			BE_SubmitMeshesSortList(NULL, blend->list, blend);
			Surf_BlendOrderFree(blend);
			break;
		}
		if (worldbatches)
		{
#ifdef GLQUAKE
			//GLBE_SubmitMeshes: this level's portal budget, before its sort lists ask GLR_PortalWouldDraw
			if (i == SHADER_SORT_PORTAL && shaderstate.mode == BEM_STANDARD && r_refdef.recurse < R_PortalDepth() &&
				(worldbatches[i] || blist[i]))
				GLR_PortalBudgetBegin(worldbatches, blist[i]);
#endif
			if (i == SHADER_SORT_PORTAL  && !r_refdef.recurse)
				BE_SubmitMeshesPortals(worldbatches, blist[i]);

			if (i == SHADER_SORT_OPAQUE && shaderstate.mode == BEM_STANDARD)
			{
				unsigned int count;
				batch_t **ordered = VKBE_OpaqueList(worldbatches, &count);
				BE_SubmitMeshesSortList(worldbatches[i], ordered, NULL);
			}
			else
				BE_SubmitMeshesSortList(i == SHADER_SORT_BLEND ? Surf_ViewBlendRuns(worldbatches) : worldbatches[i], NULL, NULL);	//Patch 2307
		}
		BE_SubmitMeshesSortList(blist[i], orderedlists[i], NULL);
		if (i == SHADER_SORT_SKY && shaderstate.mode == BEM_STANDARD)
			R_SkyroomBoxBackstop();	//a sky room view with no sky face in front still gets its box
	}
	if (paneorder)
		BZ_Free(paneorder);
}

#ifdef RTLIGHTS
static batch_t **vk_crep_world, **vk_crep_ents;	// this view's lists, while Sh_DrawLights runs

/*Crepuscular rays, GL's Sh_DrawCrepuscularLight: the view's sky drawn with crepuscular_sky and all else black into a
  single-sample mask of the view's size, recorded into the scene's command buffer around a paused scene pass (as
  BE_WaterCapture); then crepuscular_rays smears it additively over the view, depth-tested at r_sun_occludedepth so
  the viewmodel blocks it. Top-level views only: a nested target has no resumable pass.*/
void VKBE_DrawCrepuscularLight(dlight_t *dl, float *colour)
{
	extern cvar_t r_sun_occludedepth;
	static vecV_t xyz[4] = {{-1,-1,0}, {-1,1,0}, {1,1,0}, {1,-1,0}};
	static vec2_t tc[4] = {{0,0}, {0,1}, {1,1}, {1,0}};
	// GL's quad wound the other way: its clip-space corners skip ftetransform's Y flip, so GL's order is culled here.
	static index_t idx[6] = {0,2,1, 0,3,2};
	static mesh_t mesh;
	struct vk_rendertarg *scene = vk.rendertarg, *targ = &shaderstate.rt_crepuscular;
	VkCommandBuffer cmd = scene->cbuf;
	const VkPipelineStageFlags colourstage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	const VkPipelineStageFlags depthstages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	const VkPipelineStageFlags shaderstages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	const VkAccessFlags colouraccess = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	const VkAccessFlags depthaccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	VkImageAspectFlags depthaspect = VK_IMAGE_ASPECT_DEPTH_BIT;
	VkMemoryBarrier resume = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
	VkRenderPassBeginInfo begin;
	const pxrect_t pixels = r_refdef.pxrect;
	const int fbpwidth = vid.fbpwidth, fbpheight = vid.fbpheight;
	texid_t oldsource;
	float z;

	if (r_refdef.recurse || !vk_crep_ents || shaderstate.shadowpass || (scene->rpassflags & RP_VR) ||
		!scene->restartinfo.renderPass || scene->restartinfo.clearValueCount || pixels.width <= 0 || pixels.height <= 0 ||
		((*r_refdef.rt_destcolour[0].texname || *r_refdef.rt_depth.texname) && strcmp(r_refdef.rt_destcolour[0].texname, "megascreeny")))
		return;
	if (!shaderstate.crepscreen)
	{	// the same shaders as gl_backend.c and gl_shadow.c
		shaderstate.crepopaque = R_RegisterShader("crepuscular_opaque", SUF_NONE,
			"{\n"
				"program crepuscular_opaque\n"
			"}\n");
		shaderstate.crepsky = R_RegisterShader("crepuscular_sky", SUF_NONE,
			"{\n"
				"program crepuscular_sky\n"
				"{\n"
					"map $diffuse\n"
				"}\n"
				"{\n"
					"map $fullbright\n"
				"}\n"
			"}\n");
		shaderstate.crepscreen = R_RegisterShader("crepuscular_screen", SUF_NONE,
			"{\n"
				"program crepuscular_rays\n"
				"{\n"
					"map $sourcecolour\n"
					"blend add\n"
				"}\n"
			"}\n");
	}
	if (!shaderstate.crepscreen || !shaderstate.crepscreen->prog)
		return;

	VKBE_SourceLightBarrier();	// pending grouped light draws belong to the scene pass
	if (R2D_Flush)
		R2D_Flush();
	VKBE_SelectDLight(dl, colour, dl->axis, LSHADER_STANDARD);	// the rays read l_lightposition/l_lightcolour

	targ->rpassflags = 0;	// single sample, backbuffer format, as GL's RGBA8 mask
	VKBE_RT_Gen(targ, NULL, pixels.width, pixels.height, true, RT_IMAGEFLAGS);
	if (vk.depthformat == VK_FORMAT_D16_UNORM_S8_UINT || vk.depthformat == VK_FORMAT_D24_UNORM_S8_UINT || vk.depthformat == VK_FORMAT_D32_SFLOAT_S8_UINT)
		depthaspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
	vkCmdEndRenderPass(cmd);
	// The previous composite sampled the mask.
	set_image_layout(cmd, targ->colour.image, VK_IMAGE_ASPECT_COLOR_BIT, targ->colour.layout,
		targ->colour.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT | colouraccess,
		shaderstages | colourstage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, colouraccess, colourstage);
	targ->colour.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	set_image_layout(cmd, targ->depth.image, depthaspect, targ->depth.layout,
		targ->depth.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : depthaccess,
		depthstages, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthaccess, depthstages);
	targ->depth.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	begin = targ->restartinfo;
	begin.renderPass = VK_GetRenderPass(RP_FULLCLEAR | RP_ATTACHMENTS_READY | targ->rpassflags);

	targ->cbuf = cmd;
	vk.rendertarg = targ;
	vid.fbpwidth = targ->width;
	vid.fbpheight = targ->height;
	r_refdef.pxrect = (pxrect_t){.width = targ->width, .height = targ->height, .maxheight = targ->height};
	VKBE_ForgetBound();
	VKBE_SelectMode(BEM_CREPUSCULAR);
	vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
	BE_WaterViewport(r_refdef.pxrect);
	VKBE_SubmitMeshes(vk_crep_world, vk_crep_ents, SHADER_SORT_PORTAL, SHADER_SORT_BLEND+1);
	vkCmdEndRenderPass(cmd);
	set_image_layout(cmd, targ->colour.image, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, colourstage,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, shaderstages);
	targ->colour.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	vk.rendertarg = scene;
	vid.fbpwidth = fbpwidth;
	vid.fbpheight = fbpheight;
	r_refdef.pxrect = pixels;
	// The resumed scene loads its colour and depth, including MSAA attachments.
	resume.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	resume.dstAccessMask = resume.srcAccessMask | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
	vkCmdPipelineBarrier(cmd, colourstage | depthstages, colourstage | depthstages, 0, 1, &resume, 0, NULL, 0, NULL);
	VKBE_ForgetBound();
	vkCmdBeginRenderPass(cmd, &scene->restartinfo, VK_SUBPASS_CONTENTS_INLINE);
	BE_WaterViewport(pixels);

	VKBE_SelectMode(BEM_STANDARD);
	VKBE_SelectEntity(&r_worldentity);	// the rays project l_lightposition with the world's m_modelviewproj
	z = r_sun_occludedepth.value * 2 - 1;	// GL's clip z; the shader maps it to Vulkan's 0..1
	xyz[0][2] = xyz[1][2] = xyz[2][2] = xyz[3][2] = z;
	mesh.numindexes = 6;
	mesh.numvertexes = 4;
	mesh.xyz_array = xyz;
	mesh.st_array = tc;
	mesh.indexes = idx;
	oldsource = vk.sourcecolour;
	vk.sourcecolour = &targ->q_colour;
	VKBE_DrawMesh_Single(shaderstate.crepscreen, &mesh, NULL, BEF_FORCEDEPTHTEST);
	vk.sourcecolour = oldsource;
	shaderstate.curdlight = NULL;	// the sun is Sh_DrawLights' stack copy
}

static qboolean VKBE_SourceBatchWalkScene(void)
{
	unsigned int i;
	if (r_drawentities.ival != 1 || !cl.worldmodel || cl.worldmodel->terrain ||
		(r_refdef.flags & (RDF_WORLDONLY | RDF_NOWORLDMODEL)))
		return false;
	// A first-light probe alone cannot rule out brush entities that would
	// be culled by that light but reached by a later one. Also keep sprite
	// and other generators with side effects out of the probe entirely.
	for (i = r_refdef.firstvisedict; i < cl_numvisedicts; ++i)
	{
		const entity_t *e = &cl_visedicts[i];
		if (e->flags & RF_SHADOWONLY)
			continue;
		if (e->rtype != RT_MODEL || (e->model &&
			(e->model->loadstate != MLS_LOADED || e->model->type != mod_alias ||
			 !(e->model->engineflags & MDLF_SOURCEPITCH) || e->playerindex >= 0)))
			return false;
	}
	return true;
}

static void VKBE_BuildSourceBatchWalk(const qbyte *scenepvs, const int *sceneareas)
{
	batch_t *batches[SHADER_SORT_COUNT], *b;
	batch_t *oldpool = shaderstate.wbatches;
	unsigned int start = shaderstate.wbatch, oldmax = shaderstate.maxwbatches, i, n = 0, allocated;

	vk_source_batchwalk.tried = true;
	if (!VKBE_SourceBatchWalkScene())
		return;
	vk_source_batchwalk.pvs = scenepvs;
	vk_source_batchwalk.areas = sceneareas;
	if (!vk_source_batchwalk.pool)
	{
		const size_t bytes = VK_SOURCE_BATCH_TEMPLATES * sizeof(*vk_source_batchwalk.pool);
		vk_source_batchwalk.pool = BZF_Malloc(bytes);
		if (!vk_source_batchwalk.pool)
			return;
		memset(vk_source_batchwalk.pool, 0, bytes);
	}
	shaderstate.wbatches = vk_source_batchwalk.pool;
	shaderstate.wbatch = 0;
	shaderstate.maxwbatches = VK_SOURCE_BATCH_TEMPLATES;
	// Ignore the first light's radius for alias generation ONLY. Model LOD,
	// frustum, scene exclusions and material ordering are still the stock walk.
	vk_source_batchwalk.uncull = true;
	BE_GenModelBatches(batches, shaderstate.curdlight, BEM_LIGHT, scenepvs, sceneareas);
	vk_source_batchwalk.uncull = false;
	allocated = shaderstate.wbatch;
	shaderstate.wbatches = oldpool;
	shaderstate.wbatch = start;
	shaderstate.maxwbatches = oldmax;
	if (allocated > VK_SOURCE_BATCH_TEMPLATES)
		return;

	// Don't cross a portal, material override or a special/ordered mesh. If
	// any exist in this view, keep the normal per-light path for all lists.
	for (i = 0; i < SHADER_SORT_COUNT; ++i)
	for (b = batches[i]; b; b = b->next)
	{
		const entity_t *e = b->ent;
		const shader_t *s = b->shader;
		if (i != SHADER_SORT_OPAQUE || !e || e->rtype != RT_MODEL || !e->model ||
			e->model->type != mod_alias || !(e->model->engineflags & MDLF_SOURCEPITCH) ||
			e->playerindex >= 0 || (e->flags & ~RF_NOSHADOW) || e->forcedshader || e->shaderRGBAf[3] != 1 ||
#ifdef HEXEN2
			(e->drawflags & DRF_TRANSLUCENT) ||
#endif
#ifdef SKELETALMODELS
			e->framestate.bonestate ||
#endif
			b->buildmeshes != R_GAlias_DrawBatch || !s || s->remapto != s ||
			s->bemoverrides[LSHADER_STANDARD] ||
			(s->flags & (SHADER_NODRAW | SHADER_NODLIGHT | SHADER_SKY | SHADER_BLEND |
				SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASREFRACTDEPTH |
				SHADER_HASPORTAL | SHADER_HASRIPPLEMAP | SHADER_HASCURRENTRENDER)) ||
			++n > VK_SOURCE_BATCH_TEMPLATES)
			return;
	}
	// Retain a one-to-one correspondence between cached entries and stock
	// pool allocations, including any lists the light pass would not submit.
	if (n != allocated)
		return;
	for (b = batches[SHADER_SORT_OPAQUE]; b; b = b->next)
		vk_source_batchwalk.sorted[vk_source_batchwalk.count++] = b;
	vk_source_batchwalk.ready = true;
}

static void VKBE_SubmitSourceWalkBatch(const batch_t *b, batch_t *scratch)
{
	if (VKBE_TryReuseSourceReceiver(b))
		RQuantAdd(RQUANT_ENTBATCHES, 1);
	else
	{
		*scratch = VKBE_CopySourceAliasTemplate(b);
		R_GAlias_DrawBatch(scratch);
		VKBE_SubmitBatch(scratch);
	}
}

static qboolean VKBE_SelectSourceBatchWalk(unsigned int *count)
{
	unsigned int i, n = 0;
	for (i = 0; i < vk_source_batchwalk.count; ++i)
	{
		const batch_t *b = vk_source_batchwalk.sorted[i];
		if (!VKBE_LightCullModel(b->ent->origin, b->ent->model))
			vk_source_batchwalk.visible[n++] = b;
	}
	// Keep the stock pool high-water mark and let the stock generator
	// handle overflow/truncation, including recording the extra attempts.
	if (shaderstate.wbatch > shaderstate.maxwbatches || n > shaderstate.maxwbatches - shaderstate.wbatch)
		return false;
	shaderstate.wbatch += n;
	*count = n;
	return true;
}

static void VKBE_SubmitSourceBatchWalk(unsigned int count)
{
	extern void R_SkyboxSortBegin(void);
	batch_t scratch;
	const batch_t **visible = vk_source_batchwalk.visible;
	unsigned int i;
	R_SkyboxSortBegin();
	// R_SortModelBatches does not sort lists smaller than three. Alias
	// generation prepends, so their original order was reverse pool order.
	if (count == 2 && visible[0] < visible[1])
	{
		VKBE_SubmitSourceWalkBatch(visible[1], &scratch);
		VKBE_SubmitSourceWalkBatch(visible[0], &scratch);
	}
	else for (i = 0; i < count; ++i)
		VKBE_SubmitSourceWalkBatch(visible[i], &scratch);
	if (shaderstate.curbatch == &scratch)
		shaderstate.curbatch = &shaderstate.dummybatch;
}

//FIXME: needs context for threading
void VKBE_BaseEntTextures(const qbyte *scenepvs, const int *sceneareas)
{
	batch_t *batches[SHADER_SORT_COUNT];
	const qboolean profile = vk_source_light_group_stats.ival && VKBE_SourceLightView() && shaderstate.mode == BEM_LIGHT;
	double begin = profile ? Sys_DoubleTime() : 0;
	extern cvar_t r_ignoreentpvs, r_clutter_density;
	const qboolean eligible = vk_source_groups.lightindex >= 0 && vk_source_groups.entitylight &&
		r_ignoreentpvs.ival && VKBE_SourceLightView() && shaderstate.mode == BEM_LIGHT;
	qboolean usewalk = false;
	unsigned int walkcount = 0;
	if (eligible && vk_source_light_batch_walk.ival && !shaderstate.forcebeflags &&
		!vk_draw_census.ival && r_clutter_density.value <= 0)
	{
		if (!vk_source_batchwalk.tried)
			VKBE_BuildSourceBatchWalk(scenepvs, sceneareas);
		usewalk = vk_source_batchwalk.ready && vk_source_batchwalk.pvs == scenepvs &&
			vk_source_batchwalk.areas == sceneareas && VKBE_SelectSourceBatchWalk(&walkcount);
	}
	if (!usewalk)
	{
		vk_source_batchcache.building = vk_source_light_batch_cache.ival && eligible;
		BE_GenModelBatches(batches, shaderstate.curdlight, shaderstate.mode, scenepvs, sceneareas);
		vk_source_batchcache.building = false;
	}
	if (profile)
	{
		double built = Sys_DoubleTime();
		vk_source_groups.stats.modelgen += built - begin;
		begin = built;
	}
	if (usewalk)
		VKBE_SubmitSourceBatchWalk(walkcount);
	else
		VKBE_SubmitMeshes(NULL, batches, SHADER_SORT_PORTAL, SHADER_SORT_SEETHROUGH+1);
	VKBE_SelectEntity(&r_worldentity);
	if (profile)
		vk_source_groups.stats.collect += Sys_DoubleTime() - begin;
}

struct vk_shadowbuffer
{
	qboolean isstatic;

	VkBuffer vbuffer;
	VkDeviceSize voffset;
	vk_poolmem_t vmemory;
	unsigned int numverts;

	VkBuffer ibuffer;
	VkDeviceSize ioffset;
	vk_poolmem_t imemory;
	unsigned int numindicies;
};
//FIXME: needs context for threading
struct vk_shadowbuffer *VKBE_GenerateShadowBuffer(vecV_t *verts, int numverts, index_t *indicies, int numindicies, qboolean istemp)
{
	static struct vk_shadowbuffer tempbuf;
	if (!numverts || !numindicies)
		return NULL;
	if (istemp)
	{
		struct vk_shadowbuffer *buf = &tempbuf;
		void *fte_restrict map;

		map = VKBE_AllocateStreamingSpace(DB_VBO, sizeof(*verts)*numverts, &buf->vbuffer, &buf->voffset);
		memcpy(map, verts, sizeof(*verts)*numverts);
		buf->numverts = numverts;

		map = VKBE_AllocateStreamingSpace(DB_EBO, sizeof(*indicies)*numindicies, &buf->ibuffer, &buf->ioffset);
		memcpy(map, indicies, sizeof(*indicies)*numindicies);
		buf->numindicies = numindicies;
		return buf;
	}
	else
	{
		//FIXME: these buffers should really be some subsection of a larger buffer
		struct vk_shadowbuffer *buf = BZ_Malloc(sizeof(*buf));
		struct stagingbuf vbuf;
		void *fte_restrict map;
		buf->isstatic = true;

		map = VKBE_CreateStagingBuffer(&vbuf, sizeof(*verts) * numverts, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
		memcpy(map, verts, sizeof(*verts) * numverts);
		buf->vbuffer = VKBE_FinishStaging(&vbuf, &buf->vmemory);
		buf->voffset = 0;
		buf->numverts = numverts;

		map = VKBE_CreateStagingBuffer(&vbuf, sizeof(*indicies) * numindicies, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
		memcpy(map, indicies, sizeof(*indicies) * numindicies);
		buf->ibuffer = VKBE_FinishStaging(&vbuf, &buf->imemory);
		buf->ioffset = 0;
		buf->numindicies = numindicies;
		return buf;
	}
}
static void VKBE_DestroyShadowBuffer_Delayed(void *ctx)
{
	struct vk_shadowbuffer *buf = ctx;
	vkDestroyBuffer(vk.device, buf->vbuffer, vkallocationcb);
	vkDestroyBuffer(vk.device, buf->ibuffer, vkallocationcb);
	VK_ReleasePoolMemory(&buf->vmemory);
	VK_ReleasePoolMemory(&buf->imemory);
}
void VKBE_DestroyShadowBuffer(struct vk_shadowbuffer *buf)
{
	if (buf && buf->isstatic)
	{
		VK_AtFrameEnd(VKBE_DestroyShadowBuffer_Delayed, buf, sizeof(*buf));
		Z_Free(buf);
	}
}

//draws all depth-only surfaces from the perspective of the light.
//FIXME: needs context for threading
void VKBE_RenderShadowBuffer(struct vk_shadowbuffer *buf)
{
	shader_t *depthonlyshader;
	if (!buf)
		return;

	depthonlyshader = R_RegisterShader("depthonly", SUF_NONE,
				"{\n"
					"program depthonly\n"
					"{\n"
						"depthwrite\n"
						"maskcolor\n"
					"}\n"
				"}\n"
			);

	vk_bound.vertexknown = vk_bound.indexknown = false;
	vkCmdBindVertexBuffers(vk.rendertarg->cbuf, 0, 1, &buf->vbuffer, &buf->voffset);
	vkCmdBindIndexBuffer(vk.rendertarg->cbuf, buf->ibuffer, buf->ioffset, VK_INDEX_TYPE);
	//depthonly binds s_diffuse from curtexnums, which may still point at a freed shader's textures here.
	shaderstate.curtexnums = depthonlyshader->defaulttextures;
	if (BE_SetupMeshProgram(depthonlyshader->prog, depthonlyshader, depthonlyshader->passes, 0, buf->numindicies, 0))
		vkCmdDrawIndexed(vk.rendertarg->cbuf, buf->numindicies, 1, 0, 0, 0);
}


static void VK_TerminateShadowMap(void)
{
	struct shadowmaps_s *shad;
	unsigned int sbuf, i;

	for (sbuf = 0; sbuf < countof(shaderstate.shadow); sbuf++)
	{
		shad = &shaderstate.shadow[sbuf];
		if (!shad->image)
			continue;

		for (i = 0; i < countof(shad->buf); i++)
		{
			vkDestroyImageView(vk.device, shad->buf[i].vimage.view, vkallocationcb);
			vkDestroySampler(vk.device, shad->buf[i].vimage.sampler, vkallocationcb);
			vkDestroyFramebuffer(vk.device, shad->buf[i].framebuffer, vkallocationcb);
		}
		vkDestroyImage(vk.device, shad->image, vkallocationcb);
		vkFreeMemory(vk.device, shad->memory, vkallocationcb);

		shad->width = 0;
		shad->height = 0;
	}
}

qboolean VKBE_BeginShadowmap(qboolean isspot, uint32_t width, uint32_t height)
{
	struct shadowmaps_s *shad = &shaderstate.shadow[isspot];
	unsigned int sbuf;

//	const qboolean altqueue = false;

//	if (!altqueue)
		vkCmdEndRenderPass(vk.rendertarg->cbuf);

	if (shad->width != width || shad->height != height)
	{
		//actually, this will really only happen once per.
		//so we can be lazy and not free here... check out validation/leak warnings if this changes...

		unsigned int i;
		VkFramebufferCreateInfo fbinfo = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
		VkImageCreateInfo imginfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
		imginfo.format = vk.depthformat;
		imginfo.flags = 0;
		imginfo.imageType = VK_IMAGE_TYPE_2D;
		imginfo.extent.width = width;
		imginfo.extent.height = height;
		imginfo.extent.depth = 1;
		imginfo.mipLevels = 1;
		imginfo.arrayLayers = countof(shad->buf);
		imginfo.samples = VK_SAMPLE_COUNT_1_BIT;
		imginfo.tiling = VK_IMAGE_TILING_OPTIMAL;
		imginfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
		imginfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		imginfo.queueFamilyIndexCount = 0;
		imginfo.pQueueFamilyIndices = NULL;
		imginfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VkAssert(vkCreateImage(vk.device, &imginfo, vkallocationcb, &shad->image));
		DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)shad->image, "Shadowmap");

		{
			VkMemoryRequirements mem_reqs;
			VkMemoryAllocateInfo memAllocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
			vkGetImageMemoryRequirements(vk.device, shad->image, &mem_reqs);
			memAllocInfo.allocationSize = mem_reqs.size;
			if (VK_AllocateGpuMemory(mem_reqs.memoryTypeBits, &memAllocInfo, &shad->memory) != VK_SUCCESS)	//P2927
				Sys_Error("Out of memory: no room for a shadow map");
			DebugSetName(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)shad->memory, "VKBE_BeginShadowmap");
			VkAssert(vkBindImageMemory(vk.device, shad->image, shad->memory, 0));
		}

		fbinfo.flags = 0;
		fbinfo.renderPass = VK_GetRenderPass(RP_DEPTHONLY);
		fbinfo.attachmentCount = 1;
		fbinfo.width = width;
		fbinfo.height = height;
		fbinfo.layers = 1;
		for (i = 0; i < countof(shad->buf); i++)
		{
			VkImageViewCreateInfo ivci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
			ivci.format = imginfo.format;
			ivci.components.r = VK_COMPONENT_SWIZZLE_R;
			ivci.components.g = VK_COMPONENT_SWIZZLE_G;
			ivci.components.b = VK_COMPONENT_SWIZZLE_B;
			ivci.components.a = VK_COMPONENT_SWIZZLE_A;
			ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
			ivci.subresourceRange.baseMipLevel = 0;
			ivci.subresourceRange.levelCount = 1;
			ivci.subresourceRange.baseArrayLayer = i;
			ivci.subresourceRange.layerCount = 1;
			ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
			ivci.flags = 0;
			ivci.image = shad->image;
			shad->buf[i].vimage.image = shad->image;
			VkAssert(vkCreateImageView(vk.device, &ivci, vkallocationcb, &shad->buf[i].vimage.view));

			{
				VkSamplerCreateInfo lmsampinfo = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
				lmsampinfo.minFilter = lmsampinfo.magFilter = VK_FILTER_LINEAR;
				lmsampinfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
				lmsampinfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
				lmsampinfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
				lmsampinfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
				lmsampinfo.mipLodBias = 0.0;
				lmsampinfo.anisotropyEnable = VK_FALSE;
				lmsampinfo.maxAnisotropy = 1.0;
				lmsampinfo.compareEnable = VK_TRUE;
				lmsampinfo.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
				lmsampinfo.minLod = 0;
				lmsampinfo.maxLod = 0;
				lmsampinfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
				lmsampinfo.unnormalizedCoordinates = VK_FALSE;
				VkAssert(vkCreateSampler(vk.device, &lmsampinfo, NULL, &shad->buf[i].vimage.sampler));
			}

			shad->buf[i].qimage.vkimage = &shad->buf[i].vimage;
			shad->buf[i].vimage.layout = VK_IMAGE_LAYOUT_UNDEFINED;

			fbinfo.pAttachments = &shad->buf[i].vimage.view;
			VkAssert(vkCreateFramebuffer(vk.device, &fbinfo, vkallocationcb, &shad->buf[i].framebuffer));
		}

		shad->width = width;
		shad->height = height;
	}

	sbuf = shad->seq++%countof(shad->buf);
	shaderstate.currentshadowmap = &shad->buf[sbuf].qimage;

/*	set_image_layout(vk.rendertarg->cbuf, shaderstate.currentshadowmap->vkimage->image, VK_IMAGE_ASPECT_DEPTH_BIT,
		shaderstate.currentshadowmap->vkimage->layout,		VK_ACCESS_SHADER_READ_BIT,						VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,	VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,	VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
	shaderstate.currentshadowmap->vkimage->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
*/
	{
		VkClearValue clearval;
		VkRenderPassBeginInfo rpass = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
		clearval.depthStencil.depth = 1;
		clearval.depthStencil.stencil = 0;
		rpass.renderPass = VK_GetRenderPass(RP_DEPTHONLY);
		rpass.framebuffer = shad->buf[sbuf].framebuffer;
		rpass.renderArea.offset.x = 0;
		rpass.renderArea.offset.y = 0;
		rpass.renderArea.extent.width = width;
		rpass.renderArea.extent.height = height;
		rpass.clearValueCount = 1;
		rpass.pClearValues = &clearval;
		vkCmdBeginRenderPass(vk.rendertarg->cbuf, &rpass, VK_SUBPASS_CONTENTS_INLINE);
	}
	shaderstate.shadowpass = true;
	shaderstate.currentshadowmap->vkimage->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;	//renderpass should transition it for us.

	//viewport+scissor will be done elsewhere
	//that wasn't too painful, was it?...
	return true;
}

void VKBE_DoneShadows(void)
{
//	struct shadowmaps_s *shad = &shaderstate.shadow[isspot];
	VkViewport viewport;

//	const qboolean altqueue = false;

	//we've rendered the shadowmap, but now we need to blit it to the screen
	//so set stuff back to the main view. FIXME: do these in batches to ease the load on tilers.
	vkCmdEndRenderPass(vk.rendertarg->cbuf);
	shaderstate.shadowpass = false;

	/*if (altqueue)
	{
		vkCmdSetEvent(alt, shadowcompleteevent);
		VKBE_FlushDynamicBuffers();
		VK_Submit_Work();
		vkCmdWaitEvents(main, 1, &shadowcompleteevent, barrierstuff);
		vkCmdResetEvent(main, shadowcompleteevent);
	}
	else*/
	{
		set_image_layout(vk.rendertarg->cbuf, shaderstate.currentshadowmap->vkimage->image, VK_IMAGE_ASPECT_DEPTH_BIT,
			shaderstate.currentshadowmap->vkimage->layout, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
		shaderstate.currentshadowmap->vkimage->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

		vkCmdBeginRenderPass(vk.rendertarg->cbuf, &vk.rendertarg->restartinfo, VK_SUBPASS_CONTENTS_INLINE);

		viewport.x = r_refdef.pxrect.x;
		viewport.y = r_refdef.pxrect.y;//r_refdef.pxrect.maxheight - (r_refdef.pxrect.y+r_refdef.pxrect.height);	//silly GL...
		viewport.width = r_refdef.pxrect.width;
		viewport.height = r_refdef.pxrect.height;
		viewport.minDepth = 0;
		viewport.maxDepth = 1;
		vkCmdSetViewport(vk.rendertarg->cbuf, 0, 1, &viewport);
	}

	VKBE_SelectEntity(&r_worldentity);
}

void VKBE_SetupForShadowMap(dlight_t *dl, int texwidth, int texheight, float shadowscale)
{
	extern cvar_t r_shadow_shadowmapping_nearclip, r_shadow_shadowmapping_bias;
	float nc = dl->nearclip?dl->nearclip:r_shadow_shadowmapping_nearclip.value;
	float bias = r_shadow_shadowmapping_bias.value;

	//much of the projection matrix cancels out due to symmetry and stuff
	//we need to scale between -0.5,0.5 within the sub-image. the fragment shader will center on the subimage based upon the major axis.
	//in d3d, the depth value is scaled between 0 and 1 (gl is -1 to 1).
	//d3d's framebuffer is upside down or something annoying like that.
	shaderstate.lightshadowmapproj[0] = shadowscale * (1.0-(1.0/texwidth)) * 0.5/3.0;	//pinch x inwards
	shaderstate.lightshadowmapproj[1] = -shadowscale * (1.0-(1.0/texheight)) * 0.5/2.0;	//pinch y inwards
	shaderstate.lightshadowmapproj[2] = 0.5*(dl->radius+nc)/(nc-dl->radius);	//proj matrix 10
	shaderstate.lightshadowmapproj[3] = (dl->radius*nc)/(nc-dl->radius) - bias*nc*(1024/texheight);	//proj matrix 14	

	// PCF taps as GL: one texel at the size this light renders (cube faces scale with distance).
	shaderstate.lightshadowmapscale[0] = 1.0/texwidth;
	shaderstate.lightshadowmapscale[1] = -1.0/texheight;
}

//FIXME: needs context for threading
void VKBE_BeginShadowmapFace(void)
{
	VkRect2D wrekt;
	VkViewport viewport;

	viewport.x = r_refdef.pxrect.x;
	viewport.y = r_refdef.pxrect.maxheight - (r_refdef.pxrect.y+r_refdef.pxrect.height);	//silly GL...
	viewport.width = r_refdef.pxrect.width;
	viewport.height = r_refdef.pxrect.height;
	viewport.minDepth = 0;
	viewport.maxDepth = 1;
	vkCmdSetViewport(vk.rendertarg->cbuf, 0, 1, &viewport);

	wrekt.offset.x = viewport.x;
	wrekt.offset.y = viewport.y;
	wrekt.extent.width = viewport.width;
	wrekt.extent.height = viewport.height;
	vkCmdSetScissor(vk.rendertarg->cbuf, 0, 1, &wrekt);
}

#define VK_SOURCE_SUN_DEBUG_SIZE 2048
#define VK_SOURCE_SUN_INSET 16

// Per-frame, not per swapchain image or shadow call. A frame is only recycled
// through VK_Presented after its finishedfence signals.
static void VKBE_DestroySourceSunAtlas(struct vk_source_sun_atlas *atlas)
{
	if (!atlas)
		return;
	vkDestroyFramebuffer(vk.device, atlas->framebuffer, vkallocationcb);
	vkDestroySampler(vk.device, atlas->image.sampler, vkallocationcb);
	vkDestroyImageView(vk.device, atlas->image.view, vkallocationcb);
	vkDestroyImage(vk.device, atlas->image.image, vkallocationcb);
	vkFreeMemory(vk.device, atlas->memory, vkallocationcb);
	vk_sun_bytes -= atlas->bytes;
	memset(atlas, 0, sizeof(*atlas));
}

static struct vk_source_sun_atlas *VKBE_GetSourceSunAtlas(unsigned int size, int slot)
{
	struct vk_source_sun_atlas *atlas = vk.frame->source_sun_atlas[slot];
	VkImageCreateInfo image = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkImageViewCreateInfo view = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	VkSamplerCreateInfo sampler = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
	VkFramebufferCreateInfo framebuffer = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
	VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	VkImageFormatProperties format;
	VkMemoryRequirements req;

	if (atlas && atlas->size == size)
		return atlas->framebuffer ? atlas : NULL; // Do not retry a failed size every frame.
	if (atlas)
		VKBE_DestroySourceSunAtlas(atlas); // The previous use of this frame slot has completed.
	else
		atlas = vk.frame->source_sun_atlas[slot] = Z_Malloc(sizeof(*atlas));
	atlas->size = size;
	image.imageType = VK_IMAGE_TYPE_2D;
	image.format = vk.depthformat;
	image.extent = (VkExtent3D){size, size, 1};
	image.mipLevels = image.arrayLayers = 1;
	image.samples = VK_SAMPLE_COUNT_1_BIT;
	image.tiling = VK_IMAGE_TILING_OPTIMAL;
	// P2502: a transfer target too: cleared and given kept world windows by copy
	image.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkGetPhysicalDeviceImageFormatProperties(vk.gpu, image.format, image.imageType, image.tiling,
			image.usage, 0, &format) != VK_SUCCESS || !(format.sampleCounts & image.samples) ||
			format.maxExtent.width < size || format.maxExtent.height < size ||
			vk.limits.maxFramebufferWidth < size || vk.limits.maxFramebufferHeight < size ||
			vkCreateImage(vk.device, &image, vkallocationcb, &atlas->image.image) != VK_SUCCESS)
		goto fail;
	vkGetImageMemoryRequirements(vk.device, atlas->image.image, &req);
	alloc.allocationSize = req.size;
	if (VK_AllocateGpuMemory(req.memoryTypeBits, &alloc, &atlas->memory) != VK_SUCCESS ||	//P2927
			vkBindImageMemory(vk.device, atlas->image.image, atlas->memory, 0) != VK_SUCCESS)
		goto fail;
	vk_sun_bytes += atlas->bytes = req.size;

	view.image = atlas->image.image;
	view.viewType = VK_IMAGE_VIEW_TYPE_2D;
	view.format = image.format;
	view.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
	sampler.minFilter = sampler.magFilter = VK_FILTER_NEAREST;
	sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	if (vkCreateImageView(vk.device, &view, vkallocationcb, &atlas->image.view) != VK_SUCCESS ||
			vkCreateSampler(vk.device, &sampler, vkallocationcb, &atlas->image.sampler) != VK_SUCCESS)
		goto fail;

	framebuffer.renderPass = VK_GetRenderPass(RP_DEPTHONLY | RP_ATTACHMENTS_READY);
	framebuffer.attachmentCount = framebuffer.layers = 1;
	framebuffer.pAttachments = &atlas->image.view;
	framebuffer.width = framebuffer.height = size;
	if (!framebuffer.renderPass || vkCreateFramebuffer(vk.device, &framebuffer, vkallocationcb, &atlas->framebuffer) != VK_SUCCESS)
		goto fail;
	atlas->texture.vkimage = &atlas->image;
	atlas->image.usage = image.usage;	// P2502: the kept world path checks for TRANSFER_DST
	if (slot)
		Con_DPrintf("Vulkan sun maps: %ux%u for doorway or second view %i\n", size, size, slot);
	DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)atlas->image.image, "Source sun diagnostic atlas");
	return atlas;

fail:
	VKBE_DestroySourceSunAtlas(atlas);
	atlas->size = size;
	Con_Printf("Vulkan Source sun: %ux%u sampled depth atlas unavailable for this frame slot; using normal materials\n", size, size);
	return NULL;
}

struct vk_sun_world_chunk;
static qboolean VKBE_SourceSunWorldCovers(const struct vk_sun_world_chunk **selected, int count, const unsigned int *marks, const batch_t *batch);

static qboolean VKBE_SourceSunWorldOutside(const batch_t *batch, const vec3_t origin, const vec3_t axes[3], float radius);

// World lists contain even empty PVS batches. Walking them twice per
// cascade (and reading each cold shader) can cost more than the atlas GPU
// time. Snapshot only the nonempty prefix, in order, once per atlas. No
// view rebuild inside this depth pass. Never touch next links, materials
// or the resident caster selection; overflow continues on the real chain.
struct vk_sun_walk
{
	batch_t **ptr;
	unsigned int left;
	batch_t *tail;
	qboolean sure;	// FTESurf Patch 2940: only casters (VKBE_SourceSunCasters)
};

static struct vk_sun_walk VKBE_SourceSunVisible(batch_t *head, batch_t **space, unsigned int capacity)
{
	struct vk_sun_walk walk = {space, 0, head, false};
	while (walk.tail && walk.left < capacity)
	{
		batch_t *batch = walk.tail;
		if (batch->meshes > batch->firstmesh)
			space[walk.left++] = batch;
		walk.tail = batch->next;
	}
	return walk;
}

static inline batch_t *VKBE_SourceSunNext(struct vk_sun_walk *walk)
{
	batch_t *batch;
	if (walk->left)
	{
		--walk->left;
		return *walk->ptr++;
	}
	batch = walk->tail;
	if (batch)
		walk->tail = batch->next;
	return batch;
}

// While a cascade draws its masked and off-camera props: skip a prop whose box
// misses the cell once the cell already has a draw (a cell with draws publishes
// its receiver rect; see VKBE_SourceSunDrawCasters). radius 0: no culling.
static struct
{
	float radius;
	int cellfirst;
	unsigned int clipped;
} vk_sun_cellcull;

static qboolean VKBE_SourceSunCasts(const batch_t *list, qboolean props)
{
	const shader_t *shader = list->shader ? list->shader->remapto : NULL;
	const entity_t *ent = list->ent;
	if (!shader || !ent || !shader->numpasses || list->meshes <= list->firstmesh ||
		(props ? ent == &r_worldentity : ent != &r_worldentity) ||
		(list->flags & BEF_NOSHADOWS) || (shader->flags & SHADER_NOSHADOWS) ||
		// P2568: inline brushes can receive, not join the rigid prop caster pass.
		(props && (!ent->model || ent->model->type != mod_alias || (ent->flags & RF_NOSHADOW) || (ent->model->engineflags & (MDLF_NOSHADOWS | MDLF_FLAME)))))
		return false;
	return VKBE_SourceSunOpaque(list, shader, shader->prog ? shader->prog : shader->passes[0].prog, shader->passes[0].shaderbits);
}

static int VKBE_SourceSunDrawCasters(struct vk_sun_walk walk, qboolean props, const struct vk_sun_world_chunk **selected, int count, const unsigned int *marks,
	const vec3_t origin, const vec3_t axes[3], float radius, unsigned int *culled, unsigned int *brief, unsigned int *clipped)
{
	batch_t *list;
	int firstdraw = rquant[RQUANT_DRAWS];
	while ((list = VKBE_SourceSunNext(&walk)) != NULL)
	{
		batch_t alias, *draw = list;
		const shader_t *shader = list->shader ? list->shader->remapto : NULL;
		const entity_t *ent = list->ent;
		const mesh_t *mesh;
		if ((count && VKBE_SourceSunWorldCovers(selected, count, marks, list)) ||
			(!walk.sure && !VKBE_SourceSunCasts(list, props)))
			continue;

		if (count && shaderstate.depthonly->prog->stockvkprogram && VKBE_SourceSunWorldOutside(list, origin, axes, radius))
		{
			++*culled;
			continue;
		}

		// Keep the main world batch identity for the resident index cache.
		// Lazy props fill a scratch mesh, so rebuild on a copy and submit it immediately.
		if (list->buildmeshes)
		{
			if (!props || list->buildmeshes != R_GAlias_DrawBatch)
				continue;
			// FTESurf Patch 2940: the test below, before the mesh is made ready
			if (walk.sure && (rquant[RQUANT_DRAWS] > firstdraw ||
					(vk_sun_cellcull.radius > 0 && rquant[RQUANT_DRAWS] > vk_sun_cellcull.cellfirst)) &&
				shaderstate.mode == BEM_DEPTHONLY && shaderstate.depthonly->prog->stockvkprogram &&
				shaderstate.depthonly->prog->name && !strcmp(shaderstate.depthonly->prog->name, "depthonly") &&
				list->shader->remapto == shader && VKBE_SunPropKnownOutside(list, radius))
			{
				++*clipped;
				continue;
			}
			alias = *list;
			alias.buildmeshes(&alias);
			draw = &alias;
		}
		if (!draw->mesh || draw->meshes <= draw->firstmesh || !draw->vbo ||
			!draw->vbo->coord.vk.buff || !draw->vbo->indicies.vk.buff || draw->vbo->numbones)
			continue;
		mesh = draw->mesh[draw->firstmesh];
		if (mesh->numbones || mesh->xyz2_array)
			continue;
		// VKBE_SourceSunOpaque above excludes per-material depth programs
		// and deforms. Only shorten the update for this one synchronous
		// submission. PrepareBatch still selects animated textures normally.
		if (props && shaderstate.mode == BEM_DEPTHONLY && shaderstate.depthonly->prog->stockvkprogram &&
			shaderstate.depthonly->prog->name && !strcmp(shaderstate.depthonly->prog->name, "depthonly") &&
			draw->ent == ent && draw->shader && draw->shader->remapto == shader &&
			!shader->bemoverrides[bemoverride_depthonly] && !shaderstate.depthonly->prog->geom &&
			!shaderstate.depthonly->prog->tess && !shaderstate.depthonly->prog->rayquery)
		{
			float modelmatrix[16], mvp[16];
			VKBE_EntityMatrices(ent, ent->model, modelmatrix, mvp);
			// Never suppress the first actual prop draw: whether a cell
			// had draws also controls its receiver rect and reach.
			if (draw == &alias && (rquant[RQUANT_DRAWS] > firstdraw ||
					(vk_sun_cellcull.radius > 0 && rquant[RQUANT_DRAWS] > vk_sun_cellcull.cellfirst)) &&
				VKBE_SunPropOutside(draw, mesh, mvp, radius))
			{
				++*clipped;
				continue;
			}
			shaderstate.flags = draw->flags | shaderstate.forcebeflags;
			++*brief;
			VKBE_WriteEntity(ent, ent->model, mvp);
			VKBE_SubmitBatch(draw);
			shaderstate.curentity = NULL; // never reuse a depth block for a shaded batch
		}
		else
			VKBE_SubmitBatch(draw);
		shaderstate.curbatch = NULL;
	}
	return rquant[RQUANT_DRAWS] - firstdraw;
}

static texid_t VKBE_SourceSunMaskedTexture(const batch_t *batch, qboolean card)
{
	static char suffix[16];
	const shader_t *shader = batch->shader;
	const shader_t *depth;
	const program_t *base, *program;
	unsigned int bits, facts, depthfacts;
	size_t namelen;
	qboolean masklt;
	float mask;
	texid_t tex;

	if (!shader || shader->remapto != shader || !shader->numpasses ||
		shader->numdeforms || (shader->flags & (SHADER_NODRAW | SHADER_SKY | SHADER_NOSHADOWS |
			SHADER_POLYGONOFFSET | SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASRIPPLEMAP | SHADER_HASCURRENTRENDER)) ||
		(batch->flags & (BEF_NOSHADOWS | BEF_FORCEADDITIVE | BEF_FORCETRANSPARENT | BEF_FORCENODEPTH | BEF_LINES)))
		return NULL;
	bits = shader->passes[0].shaderbits;
	if (bits & (SBITS_MISC_NODEPTHTEST | SBITS_MASK_BITS | SBITS_LINES))
		return NULL;
	if (card)
	{
		const entity_t *e = batch->ent;
		if (!e || e == &r_worldentity || !e->model || e->model->type != mod_alias ||
			(e->flags & (RF_NOSHADOW | RF_WEAPONMODEL | RF_DEPTHHACK)) || (e->model->engineflags & (MDLF_NOSHADOWS | MDLF_FLAME)))
			return NULL;
		if (shader->sort == SHADER_SORT_BLEND)
		{
			if ((bits & SBITS_BLEND_BITS) != (SBITS_SRCBLEND_SRC_ALPHA | SBITS_DSTBLEND_ONE_MINUS_SRC_ALPHA))
				return NULL;
		}
		else if (shader->sort != SHADER_SORT_OPAQUE || !(bits & SBITS_MISC_DEPTHWRITE) ||
			((bits & SBITS_BLEND_BITS) && (bits & SBITS_BLEND_BITS) != (SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ZERO)))
			return NULL;
	}
	else if (batch->ent != &r_worldentity || batch->buildmeshes || (shader->flags & SHADER_BLEND) ||
		(shader->sort != SHADER_SORT_OPAQUE && shader->sort != SHADER_SORT_SEETHROUGH) || !(bits & SBITS_MISC_DEPTHWRITE) ||
		((bits & SBITS_BLEND_BITS) && (bits & SBITS_BLEND_BITS) != (SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ZERO)))
		return NULL;

	depth = shader->bemoverrides[bemoverride_depthonly];
	if (!depth)
		return NULL;
	if (!*suffix)
		Q_snprintfz(suffix, sizeof(suffix), "_mode%i", bemoverride_depthonly);
	namelen = strlen(shader->name);
	if (depth->numpasses != 1 || depth->numdeforms ||
		(depth->flags & (SHADER_NODRAW | SHADER_NEEDSARRAYS | SHADER_HASCURRENTRENDER)) ||
		!(depth->usageflags & SUR_FORCEFALLBACK) ||
		strncmp(depth->name, shader->name, namelen) || strcmp(depth->name + namelen, suffix) ||
		(depth->passes[0].shaderbits & ~SBITS_MISC_FULLRATE) != SBITS_MISC_DEPTHWRITE)
		return NULL;
	program = depth->prog;
	if (!program || !program->stockvkprogram || !program->name || !((depthfacts = VKBE_SunNameFacts(program)) & SUNNAME_DEPTHONLY) ||
		!program->vert || !program->frag ||
		program->defaulttextures != (1u<<S_DIFFUSE) || program->numsamplers)
		return NULL;

	// Only VMT programs whose mask is a single sample at the base UVs.
	base = shader->prog ? shader->prog : (card ? shader->passes[0].prog : NULL);
	if (!base || !base->stockvkprogram || !base->name || !(base->defaulttextures & (1u<<S_DIFFUSE)) ||
		!((facts = VKBE_SunNameFacts(base)) & (SUNNAME_LIGHTMAPPED | SUNNAME_UNLIT | (card ? SUNNAME_VERTEXLIT : 0))) || (facts & SUNNAME_MOVES))
		return NULL;

	if (!(depthfacts & SUNNAME_MASK))
		return NULL;
	if (facts & SUNNAME_MASK)
		mask = base->sunmask, masklt = !!(facts & SUNNAME_MASKLT);
	else if (card && shader->sort == SHADER_SORT_BLEND && (facts & (SUNNAME_UNLIT | SUNNAME_VERTEXLIT)))
	{
		// P1768: translucent cards blend in colour and use an authored
		// half-opacity test only in depth. Never substitute a solid quad.
		mask = BigFloat(0.5f);
		masklt = true;
	}
	else
		return NULL;
	mask = BigFloat(mask);
	if (!masklt || !(depthfacts & SUNNAME_MASKLT) || !(depthfacts & SUNNAME_ALPHASHADOW) || !(mask >= 0.01f && mask <= 0.99f) || mask != BigFloat(program->sunmask))
		return NULL;

	tex = depth->defaulttextures ? depth->defaulttextures->base : NULL;
	if (!TEXLOADED(tex) || tex == r_blackimage || tex == r_whiteimage ||
		!Image_FormatHasAlpha(tex->format) || !tex->vkimage || tex->vkimage->type != PTI_2D ||
		!tex->vkimage->view || !tex->vkimage->sampler || tex->vkimage->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
		return NULL;
	return tex;
}

static int VKBE_SourceSunDrawMasked(struct vk_sun_walk walk, qboolean card)
{
	batch_t *list;
	int firstdraw = rquant[RQUANT_DRAWS];
	while ((list = VKBE_SourceSunNext(&walk)) != NULL)
	{
		batch_t alias;
		texid_t mask;
		if (walk.sure && list->buildmeshes == R_GAlias_DrawBatch && vk_sun_cellcull.radius > 0 && rquant[RQUANT_DRAWS] > vk_sun_cellcull.cellfirst &&
			VKBE_SunPropKnownOutside(list, vk_sun_cellcull.radius))
		{	// FTESurf Patch 2940: as below, before the mesh is made ready
			++vk_sun_cellcull.clipped;
			continue;
		}
		if (list->meshes <= list->firstmesh || !list->shader || !list->shader->bemoverrides[bemoverride_depthonly] ||
			!(mask = VKBE_SourceSunMaskedTexture(list, card)))
			continue;
		if (list->buildmeshes)
		{
			if (!card || list->buildmeshes != R_GAlias_DrawBatch)
				continue;
			alias = *list;
			alias.buildmeshes(&alias);
			if (alias.ent != list->ent || alias.shader != list->shader || alias.flags != list->flags || alias.meshes <= alias.firstmesh)
				continue;
			list = &alias;
		}
		if (!list->mesh || !list->vbo || !list->vbo->coord.vk.buff ||
			!list->vbo->indicies.vk.buff || !list->vbo->texcoord.vk.buff || list->vbo->numbones ||
			!list->mesh[list->firstmesh] || list->mesh[list->firstmesh]->numbones || list->mesh[list->firstmesh]->xyz2_array)
			continue;
		if (card && vk_sun_cellcull.radius > 0 && rquant[RQUANT_DRAWS] > vk_sun_cellcull.cellfirst)
		{
			float modelmatrix[16], mvp[16];
			VKBE_EntityMatrices(list->ent, list->ent->model, modelmatrix, mvp);
			if (VKBE_SunPropOutside(list, list->mesh[list->firstmesh], mvp, vk_sun_cellcull.radius))
			{
				++vk_sun_cellcull.clipped;
				shaderstate.curbatch = NULL;
				continue;
			}
		}
		// BEM_DEPTHONLY takes the program from the override, but S_DIFFUSE from
		// the batch. Verify it actually binds the authored mask, not a fallback.
		VKBE_PrepareBatch(list);
		if (shaderstate.curtexnums && shaderstate.curtexnums->base == mask)
			BE_DrawMeshChain_Internal();
		shaderstate.curbatch = NULL;
	}
	return rquant[RQUANT_DRAWS] - firstdraw;
}

/*FTESurf Patch 2940: the solid casters of a view's list, or its cutouts, found once: each cell went past all the others, and
  most of what is in view casts nothing or is in the world's own chunks. A list too long for the space stays as it was.*/
static struct vk_sun_walk VKBE_SourceSunCasters(struct vk_sun_walk walk, qboolean props, qboolean masked, batch_t **space, unsigned int capacity)
{
	struct vk_sun_walk all = walk, casters = {space, 0, NULL, true};
	batch_t *b;
	while ((b = VKBE_SourceSunNext(&walk)) != NULL)
	{
		if (masked ? (b->meshes <= b->firstmesh || !b->shader || !b->shader->bemoverrides[bemoverride_depthonly] || !VKBE_SourceSunMaskedTexture(b, props)) :
				!VKBE_SourceSunCasts(b, props))
			continue;
		if (casters.left == capacity)
			return all;
		space[casters.left++] = b;
	}
	return casters;
}

#include "vk_source_sun_world.h"

// A shadow-only Source prop was rejected by the camera, not the sun.
// Retain only the static surface identity across cells. R_GAlias_DrawBatch
// uses shared scratch vertices, so the existing masked path builds a fresh
// mesh and submits it immediately. Never allocate from the colour batch pool.
struct vk_sun_card
{
	entity_t *ent;
	shader_t *shader;
	unsigned short surf;
};

static unsigned int VKBE_SourceSunCards(struct vk_sun_card *out, unsigned int maxcards)
{
	int i;
	unsigned int n = 0;
	if (!r_drawentities.ival || (r_refdef.flags & (RDF_NOENTS | RDF_WORLDONLY)))
		return 0;
	for (i = r_refdef.firstvisedict; i < cl_numvisedicts && n < maxcards; ++i)
	{
		entity_t *e = &cl_visedicts[i];
		const model_t *m = e->model;
		const galiasinfo_t *s;
		unsigned int j;
		float lod = 0;
		if (!(e->flags & RF_SHADOWONLY) || (e->flags & (RF_NOSHADOW | RF_WEAPONMODEL | RF_ADDITIVE | RF_DEPTHHACK | RF_PORTALSLICE)) ||
			e->rtype != RT_MODEL || e->forcedshader || e->customskin || !m || m->type != mod_alias ||
			m->loadstate != MLS_LOADED || !(m->engineflags & MDLF_SOURCEPITCH) || (m->engineflags & (MDLF_NOSHADOWS | MDLF_FLAME)))
			continue;
		if (m->engineflags & MDLF_SOURCELOD)
		{
			vec3_t delta;
			VectorSubtract(e->origin, r_refdef.vieworg, delta);
			lod = R_SourceLODMetric(DotProduct(delta, vpn));
		}
		for (s = m->meshinfo, j = 0; s && n < maxcards && j <= 65535; s = s->nextsurf, ++j)
		{
			const galiasskin_t *skin;
			shader_t *sh;
			if (!s->numindexes || !s->numskins || !s->ofsskins || lod < s->mindist || (s->maxdist && lod >= s->maxdist))
				continue;
			skin = &s->ofsskins[(e->skinnum >= 0 && e->skinnum < s->numskins) ? e->skinnum : 0];
			if (skin->numframes != 1 || !skin->frame)
				continue;
			sh = skin->frame[0].shader;
			if (!sh || (sh->sort != SHADER_SORT_OPAQUE &&
				(sh->sort != SHADER_SORT_BLEND || !sh->bemoverrides[bemoverride_depthonly])))
				continue;
			out[n++] = (struct vk_sun_card){e, sh, j};
		}
	}
	return n;
}

static void VKBE_SourceSunCardBatch(batch_t *b)
{
	unsigned int i;
	memset(b, 0, sizeof(*b));
	for (i = 0; i < MAXRLIGHTMAPS; ++i)
	{
		b->lightmap[i] = -1;
		b->lmlightstyle[i] = INVALID_LIGHTSTYLE;
	}
	b->buildmeshes = R_GAlias_DrawBatch;
	b->meshes = 1;
}

// FTESurf Patch 2940: as VKBE_SourceSunCasters: those of them that cast
static unsigned int VKBE_SourceSunCastingCards(struct vk_sun_card *cards, unsigned int count)
{
	batch_t b;
	unsigned int i, n = 0;
	VKBE_SourceSunCardBatch(&b);
	for (i = 0; i < count; ++i)
	{
		b.ent = cards[i].ent;
		b.shader = cards[i].shader;
		b.user.alias.surfrefs[0] = cards[i].surf;
		if (b.shader->bemoverrides[bemoverride_depthonly] ? VKBE_SourceSunMaskedTexture(&b, true) != NULL : VKBE_SourceSunCasts(&b, true))
			cards[n++] = cards[i];
	}
	return n;
}

static int VKBE_SourceSunDrawCards(const struct vk_sun_card *cards, unsigned int count, qboolean sure,
	const vec3_t origin, const vec3_t axes[3], float radius, unsigned int *culled, unsigned int *brief, unsigned int *clipped)
{
	batch_t b;
	unsigned int i;
	int draws = 0;
	if (!count)
		return 0;
	VKBE_SourceSunCardBatch(&b);
	for (i = 0; i < count; ++i)
	{
		b.ent = cards[i].ent;
		b.shader = cards[i].shader;
		b.user.alias.surfrefs[0] = cards[i].surf;
		if (b.shader->bemoverrides[bemoverride_depthonly])
			draws += VKBE_SourceSunDrawMasked((struct vk_sun_walk){.tail = &b, .sure = sure}, true);
		else
			draws += VKBE_SourceSunDrawCasters((struct vk_sun_walk){.tail = &b, .sure = sure}, true, NULL, 0, NULL,
				origin, axes, radius, culled, brief, clipped);
	}
	return draws;
}

static float VKBE_SourceSunSetting(const char *name, float fallback, float lo, float hi)
{
	const cvar_t *var = Cvar_FindVar(name);
	return var && isfinite(var->value) ? bound(lo, var->value, hi) : fallback;
}

// FTESurf Patch 2463: GL's sun casts every alias model (gl_alias.c BEM_DEPTHONLY; the own body with
// r_shadow_playershadows). The prop path takes only static Source props from the colour lists, so here: the own
// body (RF_EXTERNALMODEL, in no colour list), Quake/IQM players and other non-Source models, skinned Source surfaces.
struct vk_sun_mover
{
	entity_t *ent;
	shader_t *shader;
	texnums_t *skin;
	galiasinfo_t *inf;	//surface surf of its model
	unsigned short surf;
	unsigned char built;	// per frame: 0 not yet posed, 1 vbo/mesh ready for every cell, 2 failed
	VkDescriptorBufferInfo bones;	// FTESurf Patch 2940: sent already, for the card to pose it (range 0: not so)
	vbo_t vbo;
	mesh_t mesh, *meshlist;
};

static qboolean VKBE_SunPlayersOnly(void)	// gl_shadow.c Sh_CastersPlayersOnly
{
	const cvar_t *casters = Cvar_FindVar("r_shadows_casters");
	return casters && (casters->ival == 1 || (casters->ival == 2 && cl.worldmodel && cl.worldmodel->fromgame == fg_halflife));
}

static float VKBE_SourceSunMoverRadius(const entity_t *e)
{
	return e->model->radius * (e->scale > 0 ? e->scale : 1);
}

static unsigned int VKBE_SourceSunMovers(struct vk_sun_mover *out, unsigned int maxmovers, float reach)
{
	const cvar_t *own = Cvar_FindVar("r_shadow_playershadows");
	const qboolean playersonly = VKBE_SunPlayersOnly();
	unsigned int n = 0;
	int i;
	if (!vk_source_sun_animated.ival || !r_drawentities.ival || (r_refdef.flags & (RDF_NOENTS | RDF_WORLDONLY)))
		return 0;
	for (i = r_refdef.firstvisedict; i < cl_numvisedicts && n < maxmovers; ++i)
	{
		entity_t *e = &cl_visedicts[i];
		model_t *m = e->model;
		galiasinfo_t *inf;
		qboolean source;
		vec3_t delta;
		float lod = 0, r;
		int surf;
		if (e->rtype != RT_MODEL || !m || m->type != mod_alias || m->loadstate != MLS_LOADED ||
			(e->flags & (RF_NOSHADOW | RF_ADDITIVE | RF_TRANSLUCENT | RF_NODEPTHTEST | RF_WEAPONMODEL | RF_DEPTHHACK |
				RF_FIRSTPERSON | RF_SHADOWONLY | RF_PORTALSLICE | RF_FPFADE | RF_XFLIP)) ||
			(m->engineflags & (MDLF_NOSHADOWS | MDLF_FLAME)) || (playersonly && e->playerindex < 0) ||
			((e->flags & RF_EXTERNALMODEL) && (!own || !own->ival)))
			continue;
		source = (m->engineflags & MDLF_SOURCEPITCH) && !(e->flags & RF_EXTERNALMODEL);
		VectorSubtract(e->origin, r_origin, delta);
		r = VKBE_SourceSunMoverRadius(e);
		// A QC-posed skeleton may sit anywhere relative to its origin (GL skips its box cull too).
		if (!e->framestate.bonestate && DotProduct(delta, delta) > (reach + r) * (reach + r))
			continue;
		if (m->engineflags & MDLF_SOURCELOD)
			lod = R_SourceLODMetric(DotProduct(delta, vpn));
		for (inf = Mod_Extradata(m), surf = 0; inf && n < maxmovers && surf <= 65535; inf = inf->nextsurf, ++surf)
		{
			texnums_t *skin;
			shader_t *sh;
			const shader_t *rs;
			unsigned int bits;
			if (!inf->numindexes || lod < inf->mindist || (inf->maxdist && lod >= inf->maxdist))
				continue;
			// A visible static Source surface already casts from the colour list.
			if (source && !(inf->numbones && inf->ofs_skel_weight))
				continue;
			sh = R_GAlias_SurfaceShader(e, inf, surf, &skin);
			rs = sh ? sh->remapto : NULL;
			if (!rs || !rs->numpasses || rs->sort != SHADER_SORT_OPAQUE || rs->numdeforms ||
				(rs->flags & (SHADER_NODRAW | SHADER_SKY | SHADER_BLEND | SHADER_NOSHADOWS | SHADER_POLYGONOFFSET |
					SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASRIPPLEMAP | SHADER_HASCURRENTRENDER)))
				continue;
			bits = rs->passes[0].shaderbits;
			if (!(bits & SBITS_MISC_DEPTHWRITE) || (bits & (SBITS_ATEST_BITS | SBITS_MISC_NODEPTHTEST | SBITS_MASK_BITS | SBITS_LINES)) ||
				((bits & SBITS_BLEND_BITS) && (bits & SBITS_BLEND_BITS) != (SBITS_SRCBLEND_ONE | SBITS_DSTBLEND_ZERO)))
				continue;
			out[n].ent = e, out[n].shader = sh, out[n].skin = skin, out[n].surf = surf, out[n].inf = inf, out[n].built = 0, out[n].bones.range = 0;
			++n;
		}
	}
	return n;
}

/*FTESurf Patch 2940: a skinned surface. The card poses it: its bones are sent once a frame, for every cell, and the rest are the
  model's own buffers. Where it cannot (vk_gpu_skinning 0, a depth shader without bones) its corners are posed here and nothing else is
  worked out (a material without bones of its own had its normals and tangents turned as well). Both stay until the skeleton changes: the
  pose of your own body is new 100 times a second, that of others less often.*/
static struct vk_sun_pose
{
	const float *bonestate;	//whose: a QC skeleton's bones, and what they were
	const galiasinfo_t *inf;
	int bonecount, verts;	//verts 0: made holds the bones as the card takes them
	skeltype_t type;
	float *bones;	//one block with
	void *made;
} vk_sun_poses[256];
static const model_t *vk_sun_poses_world;
static void VKBE_ForgetSunPoses(void)
{
	unsigned int i;
	for (i = 0; i < countof(vk_sun_poses); ++i)
		if (vk_sun_poses[i].bones)
			BZ_Free(vk_sun_poses[i].bones);
	memset(vk_sun_poses, 0, sizeof(vk_sun_poses));
}
static qboolean VKBE_SourceSunPoseBody(struct vk_sun_mover *mv)
{
	entity_t *e = mv->ent;
	galiasinfo_t *inf = mv->inf;
	const framestate_t *fs = &e->framestate;
	struct vk_sun_pose *k = NULL;
	const size_t bytes = fs->bonestate && fs->bonecount > 0 ? fs->bonecount * 12 * sizeof(float) : 0;
	const shader_t *depth = mv->shader->bemoverrides[bemoverride_depthonly] ? mv->shader->bemoverrides[bemoverride_depthonly] : shaderstate.depthonly;
	const qboolean card = vk_gpu_skinning.ival && inf->numbones <= VK_MAX_GPU_BONES && !inf->mappedbones && inf->vbo_skel_verts.vk.buff &&
		inf->vbo_skel_bonenum.vk.buff && inf->vbo_skel_bweight.vk.buff && VKBE_ShaderPoses(depth) && !(depth->flags & SHADER_NEEDSARRAYS) && !mv->shader->numdeforms;
	const int verts = card ? 0 : inf->numverts;
	const size_t size = card ? inf->numbones * 12 * sizeof(float) : inf->numverts * sizeof(vecV_t);
	const void *made;
	VkBuffer buf;
	VkDeviceSize offs;
	void *to;
	if (!inf->numbones || !inf->ofs_skel_weight || !inf->ofs_skel_idx || !inf->ofs_skel_xyz || inf->nummorphs || e->fatness || (e->flags & RF_PORTALSLICE) ||
		inf->numverts <= 0 || !inf->vboindicies.vk.buff || !inf->vbotexcoords.vk.buff)
		return false;
	if (vk_sun_poses_world != cl.worldmodel)
	{	//its models may be gone, others in their place
		VKBE_ForgetSunPoses();
		vk_sun_poses_world = cl.worldmodel;
	}
	if (bytes)
		k = &vk_sun_poses[((size_t)fs->bonestate / 64 + (size_t)inf / sizeof(*inf) * 31) % countof(vk_sun_poses)];
	if (!k || !k->bones || k->bonestate != fs->bonestate || k->inf != inf || k->bonecount != fs->bonecount || k->verts != verts ||
		k->type != fs->skeltype || memcmp(k->bones, fs->bonestate, bytes))
	{
		mesh_t m = {0};
		vbo_t *vbo = NULL;
		Alias_GAliasBuildMesh(&m, &vbo, inf, mv->surf, e, true);
		if (m.numbones != inf->numbones || !m.bones || !m.bonenums || !m.boneweights || !m.xyz_array || m.numvertexes != inf->numverts)
			return false;
		if (k)
		{
			if (!k->bones || k->inf != inf || k->bonecount != fs->bonecount || k->verts != verts)
			{
				if (k->bones)
					BZ_Free(k->bones);
				k->bones = BZ_Malloc(bytes + size);
				k->made = (qbyte *)k->bones + bytes;
			}
			k->bonestate = fs->bonestate;
			k->inf = inf;
			k->bonecount = fs->bonecount;
			k->verts = verts;
			k->type = fs->skeltype;
			memcpy(k->bones, fs->bonestate, bytes);
			if (card)
				memcpy(k->made, m.bones, size);
			else
				VKBE_PoseVertices(&m, k->made, NULL, NULL, NULL);
		}
		made = m.bones;
		to = VKBE_AllocateStreamingSpace(card ? DB_UBO : DB_VBO, card ? VKBE_UniformSpan(size) : size, &buf, &offs);
		if (!k && !card)
			VKBE_PoseVertices(&m, to, NULL, NULL, NULL);
	}
	else
	{
		made = NULL;
		to = VKBE_AllocateStreamingSpace(card ? DB_UBO : DB_VBO, card ? VKBE_UniformSpan(size) : size, &buf, &offs);
	}
	if (k)
		made = k->made;
	if (k || card)
		memcpy(to, made, size);
	memset(&mv->vbo, 0, sizeof(mv->vbo));
	memset(&mv->mesh, 0, sizeof(mv->mesh));
	if (card)
	{
		mv->bones = (VkDescriptorBufferInfo){buf, offs, size};
		mv->vbo.coord = inf->vbo_skel_verts;
		mv->vbo.bonenums = inf->vbo_skel_bonenum;
		mv->vbo.boneweights = inf->vbo_skel_bweight;
		mv->vbo.numbones = mv->mesh.numbones = inf->numbones;
		mv->vbo.bones = to;	//only asked whether it has any: DrawMovers binds the above
		mv->mesh.xyz_array = inf->ofs_skel_xyz;
	}
	else
	{
		mv->vbo.coord.vk.buff = buf, mv->vbo.coord.vk.offs = offs;
		mv->mesh.xyz_array = to;
	}
	mv->vbo.texcoord = inf->vbotexcoords;
	mv->vbo.indicies = inf->vboindicies;
	mv->vbo.vertcount = inf->numverts;
	mv->vbo.indexcount = inf->numindexes;
	mv->mesh.numvertexes = inf->numverts;
	mv->mesh.numindexes = inf->numindexes;
	mv->mesh.st_array = inf->ofs_st_array;
	mv->mesh.indexes = inf->ofs_indexes;
	mv->meshlist = &mv->mesh;
	mv->built = 1;
	return true;
}

// Vulkan skins skeletal models on the CPU and its streaming draw re-sends every attribute (about 21 us a draw; with
// a rebuild per cell, a Canals replay spent up to 2.4 ms a frame). Pose each surface once a frame, upload just its
// positions, texture coordinates and indices once, and draw that buffer in every cell.
static qboolean VKBE_SourceSunPoseMover(struct vk_sun_mover *mv)
{
	batch_t b = {0};
	const mesh_t *m;
	unsigned int i;
	qboolean posed;
	if ((vk_source_sun_reuse.ival & 2) && VKBE_SourceSunPoseBody(mv))
		return true;
	mv->built = 2;
	b.ent = mv->ent;
	b.shader = mv->shader;
	b.skin = mv->skin;
	b.user.alias.surfrefs[0] = mv->surf;
	b.meshes = 1;
	R_GAlias_DrawBatch(&b);
	// P2487: a mesh handed GPU bones (a SKELETAL material) is posed here on the CPU, once for every cell: the casters
	// draw positions only, and the pose in the builder's scratch is gone by the time a later cell draws.
	if (b.meshes < 1 || !b.mesh || !(m = b.mesh[0]) || !m->numvertexes || !m->numindexes ||
		(m->numbones && (!m->bones || !m->bonenums || !m->boneweights || !m->xyz_array)))
		return false;
	posed = m->numbones != 0;
	mv->mesh = *m;
	mv->meshlist = &mv->mesh;
	if (!posed && b.vbo && !m->xyz2_array && b.vbo->coord.vk.buff && b.vbo->texcoord.vk.buff && b.vbo->indicies.vk.buff)
		mv->vbo = *b.vbo;	// resident (a still frame): copy, the builder's vbo is scratch
	else
	{
		VkBuffer buf;
		VkDeviceSize offs;
		vecV_t *xyz;
		vec2_t *st;
		index_t *idx;
		if (!m->xyz_array || !m->st_array || !m->indexes)
			return false;
		memset(&mv->vbo, 0, sizeof(mv->vbo));
		xyz = VKBE_AllocateStreamingSpace(DB_VBO, m->numvertexes * sizeof(*xyz), &buf, &offs);
		mv->vbo.coord.vk.buff = buf, mv->vbo.coord.vk.offs = offs;
		if (posed)
			VKBE_PoseVertices(m, xyz, NULL, NULL, NULL);
		else if (m->xyz2_array)	// the streaming draw's blend (BE_DrawMeshChain_Internal vblends)
			for (i = 0; i < (unsigned int)m->numvertexes; ++i)
			{
				xyz[i][0] = m->xyz_array[i][0]*m->xyz_blendw[0] + m->xyz2_array[i][0]*m->xyz_blendw[1];
				xyz[i][1] = m->xyz_array[i][1]*m->xyz_blendw[0] + m->xyz2_array[i][1]*m->xyz_blendw[1];
				xyz[i][2] = m->xyz_array[i][2]*m->xyz_blendw[0] + m->xyz2_array[i][2]*m->xyz_blendw[1];
			}
		else
			memcpy(xyz, m->xyz_array, m->numvertexes * sizeof(*xyz));
		st = VKBE_AllocateStreamingSpace(DB_VBO, m->numvertexes * sizeof(*st), &buf, &offs);
		mv->vbo.texcoord.vk.buff = buf, mv->vbo.texcoord.vk.offs = offs;
		memcpy(st, m->st_array, m->numvertexes * sizeof(*st));
		idx = VKBE_AllocateStreamingSpace(DB_EBO, m->numindexes * sizeof(*idx), &buf, &offs);
		mv->vbo.indicies.vk.buff = buf, mv->vbo.indicies.vk.offs = offs;
		memcpy(idx, m->indexes, m->numindexes * sizeof(*idx));
		mv->vbo.vertcount = m->numvertexes;
		mv->vbo.indexcount = m->numindexes;
		// The builder's arrays are scratch the next build overwrites: keep only this frame's uploaded copies.
		memset(&mv->mesh, 0, sizeof(mv->mesh));
		mv->mesh.numvertexes = m->numvertexes;
		mv->mesh.numindexes = m->numindexes;
		mv->mesh.xyz_array = xyz;
		mv->mesh.st_array = st;
		mv->mesh.indexes = idx;
	}
	mv->built = 1;
	return true;
}

static int VKBE_SourceSunDrawMovers(struct vk_sun_mover *movers, unsigned int count,
	const vec3_t origin, const vec3_t axes[3], float radius)
{
	batch_t b = {0};
	unsigned int i, flip = r_refdef.flipcull;
	int firstdraw = rquant[RQUANT_DRAWS];
	if (!count)
		return 0;
	for (i = 0; i < MAXRLIGHTMAPS; ++i)
	{
		b.lightmap[i] = -1;
		b.lmlightstyle[i] = INVALID_LIGHTSTYLE;
	}
	// GL flips the face selection for every fake-sun caster (gl_shadow.c LSHADER_FAKESHADOWS). Unflipped, a standing
	// body stored its soles, flat on the floor: speckled contact shadow under the feet where GL's is solid.
	r_refdef.flipcull = flip ^ SHADER_CULL_FLIP;
	for (i = 0; i < count; ++i)
	{
		struct vk_sun_mover *mv = &movers[i];
		vec3_t delta;
		float r = VKBE_SourceSunMoverRadius(mv->ent);
		VectorSubtract(mv->ent->origin, origin, delta);
		if (!mv->ent->framestate.bonestate &&
			(fabsf(DotProduct(delta, axes[1])) > radius + r || fabsf(DotProduct(delta, axes[2])) > radius + r))
			continue;
		if (mv->built == 2 || (!mv->built && !VKBE_SourceSunPoseMover(mv)))
			continue;
		b.ent = mv->ent;
		b.shader = mv->shader;
		b.skin = mv->skin;
		b.user.alias.surfrefs[0] = mv->surf;
		b.vbo = &mv->vbo;
		b.mesh = &mv->meshlist;
		b.firstmesh = 0;
		b.meshes = 1;
		vk_bonessent = mv->bones.range ? &mv->bones : NULL;
		VKBE_SubmitBatch(&b);
		vk_bonessent = NULL;
		shaderstate.curbatch = NULL;
	}
	r_refdef.flipcull = flip;
	return rquant[RQUANT_DRAWS] - firstdraw;
}

// FTESurf Patch 2470: a sun-page map's longer reach (gl_shadow.c Sh_SunCascadeOuter)
static float VKBE_SourceSunReach(void)
{
#ifdef RTLIGHTS
	return bound(64, Sh_SunCascadeOuter(), 8192);
#else
	return VKBE_SourceSunSetting("r_shadows_cascade_dist", 2048, 64, 8192);
#endif
}
/*FTESurf Patch 2502: GL's r_shadows_staticworld (P1885) on Vulkan. The world's sun chunks are static and a cascade's box
  only moves by whole texels (R_SnapShadowOrigin snaps its centre to the cell's texel lattice), so this frame's world depth
  in a cell is a window of a larger map drawn earlier. Each cascade from r_shadows_staticworld_first keeps one,
  r_shadows_staticworld texels wider on every side, drawn from an anchor; each frame the window under this frame's box is
  copied into the atlas cell and only what is not static world -- props, players, movers, cutouts, world the chunks do not
  cover -- is drawn over it. The cell keeps the anchor's depth centre along the sun, so the copied depths are exact, and
  its lookup matrix is built from that same centre. Drawn again when the window would leave the kept map, the eye has
  moved r_shadows_staticworld_drift of the depth range along the sun, the sun, size or world changed, or
  r_shadows_staticworld_age seconds passed; at most one a frame (the others draw their world as before that frame).*/
cvar_t vk_source_sun_kept = CVARD("vk_source_sun_kept", "1", "Speed-up that reuses the map's sun shadows between frames on Vulkan, as OpenGL's r_shadows_staticworld. 0 off.");
struct vk_sun_kept
{
	qboolean valid;
	unsigned int generation;	// vk_sun_world.generation drawn from
	unsigned int side, margin, imagesize;
	float radius, halfdepth;
	qboolean clampdepth;
	vec3_t sundir, anchor;
	double time;
	int count;
	const struct vk_sun_world_chunk *selected[VK_SUN_WORLD_MAX_DRAWS];
	unsigned int marks[VK_SUN_WORLD_MAX_FACES / 32];	//FTESurf Patch 2940
	vk_image_t image;
	VkDeviceMemory memory;
	VkFramebuffer framebuffer;
	VkDeviceSize bytes;	//FTESurf Patch 2927
};
static struct vk_sun_kept vk_sun_kept[R_SUN_MAX_CASCADES];
//FTESurf Patch 2927: what the live sun's maps have still to get: the same at any resolution, and most of it comes after the
//map's textures. A main view's map for each of three frames, and the four kept ones.
VkDeviceSize VKBE_SunMemoryWanted(void)
{
	VkDeviceSize want = 0;
	if (VKBE_WarmExpectsSun())
	{
		const VkDeviceSize size = max(VKBE_SourceSunSetting("r_shadows_res", 2048, 256, 8192), VKBE_SourceSunSetting("r_shadows_cascade_res", 4096, 256, 8192));
		want = size*size*4*3;
		if (vk_source_sun_kept.ival)
			want += (size/2+384)*(size/2+384)*4*R_SUN_MAX_CASCADES;
		want = want > vk_sun_bytes ? want - vk_sun_bytes : 0;
	}
	return want;
}

static void VKBE_DestroySunKept(struct vk_sun_kept *k)
{
	if (k->framebuffer)
		vkDestroyFramebuffer(vk.device, k->framebuffer, vkallocationcb);
	if (k->image.view)
		vkDestroyImageView(vk.device, k->image.view, vkallocationcb);
	if (k->image.image)
		vkDestroyImage(vk.device, k->image.image, vkallocationcb);
	if (k->memory)
		vkFreeMemory(vk.device, k->memory, vkallocationcb);
	vk_sun_bytes -= k->bytes;
	memset(k, 0, sizeof(*k));
}
static void VKBE_ForgetSunPoses(void);	//FTESurf Patch 2940
static void VKBE_ShutdownSunKept(void)
{
	unsigned int i;
	VKBE_ForgetSunPoses();
	if (!vk.device)
		return;
	for (i = 0; i < countof(vk_sun_kept); ++i)
		if (vk_sun_kept[i].image.image)
		{
			VK_WaitIdle();
			break;
		}
	for (i = 0; i < countof(vk_sun_kept); ++i)
		VKBE_DestroySunKept(&vk_sun_kept[i]);
}

// A depth image the size of the kept map, its framebuffer for the depth-only pass, and a copy source.
static qboolean VKBE_SunKeptImage(struct vk_sun_kept *k, unsigned int size)
{
	VkImageCreateInfo image = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkImageViewCreateInfo view = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	VkFramebufferCreateInfo framebuffer = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
	VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	VkMemoryRequirements req;
	if (k->image.image && k->imagesize == size)
		return k->framebuffer != VK_NULL_HANDLE;
	if (k->image.image)
		VK_WaitIdle();	// a settings change: an earlier frame may still copy from it
	VKBE_DestroySunKept(k);
	k->imagesize = size;
	if (size > vk.limits.maxImageDimension2D || size > vk.limits.maxFramebufferWidth || size > vk.limits.maxFramebufferHeight)
		return false;
	image.imageType = VK_IMAGE_TYPE_2D;
	image.format = vk.depthformat;
	image.extent = (VkExtent3D){size, size, 1};
	image.mipLevels = image.arrayLayers = 1;
	image.samples = VK_SAMPLE_COUNT_1_BIT;
	image.tiling = VK_IMAGE_TILING_OPTIMAL;
	image.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(vk.device, &image, vkallocationcb, &k->image.image) != VK_SUCCESS)
	{
		k->image.image = VK_NULL_HANDLE;
		return false;
	}
	vkGetImageMemoryRequirements(vk.device, k->image.image, &req);
	alloc.allocationSize = req.size;
	if (VK_AllocateGpuMemory(req.memoryTypeBits, &alloc, &k->memory) != VK_SUCCESS ||	//P2927
		vkBindImageMemory(vk.device, k->image.image, k->memory, 0) != VK_SUCCESS)
		return false;
	vk_sun_bytes += k->bytes = req.size;
	view.image = k->image.image;
	view.viewType = VK_IMAGE_VIEW_TYPE_2D;
	view.format = image.format;
	view.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
	if (vkCreateImageView(vk.device, &view, vkallocationcb, &k->image.view) != VK_SUCCESS)
	{
		k->image.view = VK_NULL_HANDLE;
		return false;
	}
	framebuffer.renderPass = VK_GetRenderPass(RP_DEPTHONLY | RP_ATTACHMENTS_READY);
	framebuffer.attachmentCount = framebuffer.layers = 1;
	framebuffer.pAttachments = &k->image.view;
	framebuffer.width = framebuffer.height = size;
	if (!framebuffer.renderPass || vkCreateFramebuffer(vk.device, &framebuffer, vkallocationcb, &k->framebuffer) != VK_SUCCESS)
	{
		k->framebuffer = VK_NULL_HANDLE;
		return false;
	}
	k->image.layout = VK_IMAGE_LAYOUT_UNDEFINED;
	DebugSetName(VK_OBJECT_TYPE_IMAGE, (uint64_t)k->image.image, "Source sun kept world");
	return true;
}

// This frame's window in the kept map: whole texels from the anchor across the sun, little drift along it.
static qboolean VKBE_SunKeptWindow(const struct vk_sun_kept *k, const vec3_t origin, const vec3_t axes[3], float radius,
	float halfdepth, int side, int margin, qboolean clampdepth, int *offx, int *offy)
{
	const float age = VKBE_SourceSunSetting("r_shadows_staticworld_age", 5, 0, 3600);
	const float drift = VKBE_SourceSunSetting("r_shadows_staticworld_drift", 0.0625f, 0, 0.25f);
	const double scale = 2.0 * radius / side;
	vec3_t d;
	long dx, dy;
	if (!k->valid || k->generation != vk_sun_world.generation || k->side != (unsigned int)side ||
		k->margin != (unsigned int)margin || k->radius != radius || k->halfdepth != halfdepth || k->clampdepth != clampdepth ||
		!VectorCompare(k->sundir, axes[0]))
		return false;
	if (age > 0 && (realtime < k->time || realtime - k->time >= age))
		return false;
	VectorSubtract(origin, k->anchor, d);
	if (fabs(DotProduct(d, axes[0])) > halfdepth * drift)
		return false;
	// Viewport x follows axes[2]; y follows axes[1]: R_SunCascadeProjection flips it once, Vulkan's clip again (P2887).
	dx = lround(DotProduct(d, axes[2]) / scale);
	dy = lround(DotProduct(d, axes[1]) / scale);
	if (labs(dx) > margin || labs(dy) > margin)
		return false;
	*offx = margin + dx;
	*offy = margin + dy;
	return true;
}

// Draws the world's chunks for the box (origin, radius x size/side) into the kept map, between render passes.
static qboolean VKBE_SunKeptDraw(struct vk_sun_kept *k, VkCommandBuffer cmd, const vec3_t origin, const vec3_t axes[3],
	const vec3_t toward, float radius, float halfdepth, int side, int margin, qboolean clampdepth)
{
	const VkPipelineStageFlags depthstages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	const VkAccessFlags depthaccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	const unsigned int size = side + 2 * margin;
	const float keptradius = radius * size / side;
	VkRenderPassBeginInfo begin = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
	VkClearValue clear = {.depthStencil = {1, 0}};
	struct vk_sun_query query = {0};
	unsigned int indices = 0, saved;
	qboolean complete = false;
	int count;
	k->valid = false;
	if (!VKBE_SunKeptImage(k, size))
		return false;
	set_image_layout(cmd, k->image.image, VKBE_DepthAspect(), k->image.layout,
		k->image.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_TRANSFER_READ_BIT,
		k->image.layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthaccess, depthstages);
	begin.renderPass = VK_GetRenderPass(RP_DEPTHONLY | RP_ATTACHMENTS_READY);
	begin.framebuffer = k->framebuffer;
	begin.renderArea.extent = (VkExtent2D){size, size};
	begin.clearValueCount = 1;
	begin.pClearValues = &clear;
	vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
	shaderstate.shadowpass = true;
	VKBE_SelectMode(BEM_DEPTHONLY);
	r_refdef.flipcull = 0;
	Matrix4x4_CM_LightMatrixFromAxis(r_refdef.m_view, axes[2], axes[1], toward, origin);
	R_SunCascadeProjection(r_refdef.m_projection_std, keptradius, halfdepth);
	vkCmdSetViewport(cmd, 0, 1, &(VkViewport){0, 0, size, size, 0, 1});
	vkCmdSetScissor(cmd, 0, 1, &(VkRect2D){{0, 0}, {size, size}});
	shaderstate.curentity = NULL;
	saved = shaderstate.modepermutation;
	if (clampdepth)
		shaderstate.modepermutation |= PERMUTATION_SUN_DEPTH_CLAMP;
	count = VKBE_SourceSunWorldSelect(origin, axes, keptradius, halfdepth, clampdepth, k->selected, &indices, NULL, NULL, &query);
	if (count > 0)
		VKBE_DrawSourceSunWorld(k->selected, count, vk_source_sun_batch.ival && shaderstate.depthonly->prog->stockvkprogram &&
			VKBE_SourceSunCanStream(indices), &complete);
	shaderstate.modepermutation = saved;
	vkCmdEndRenderPass(cmd);
	set_image_layout(cmd, k->image.image, VKBE_DepthAspect(), VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, depthstages,
		VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	k->image.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	// Only a map that holds every chunk the larger box overlaps stands in for the cell's world.
	if (count <= 0 || !complete || query.pending || count >= (int)VK_SUN_WORLD_MAX_DRAWS)
		return false;
	k->valid = true;
	k->generation = vk_sun_world.generation;
	k->side = side;
	k->margin = margin;
	k->radius = radius;
	k->halfdepth = halfdepth;
	k->clampdepth = clampdepth;
	VectorCopy(axes[0], k->sundir);
	VectorCopy(origin, k->anchor);
	k->time = realtime;
	k->count = count;
	VKBE_SourceSunWorldMark(k->marks, k->selected, count);
	return true;
}

//FTESurf Patch 2846: a second player's view, or one QC draws to a texture: it must not take the main view's cascades
static qboolean VKBE_SecondSunView(void)
{
	return r_secondaryview || cl.splitclients > 1 || *r_refdef.rt_destcolour[0].texname || *r_refdef.rt_depth.texname;
}
/*FTESurf Patch 2934: the maps the view about to be drawn records its sun into, -1 when they are all taken: 0 is the main
  view's. All the others share one: of two doorways in view the second is lit with the main view's, right near the player and
  without shadows far away. vk_source_sun_doorways gives more of them their own, while the card has room.*/
static int VKBE_SunSlot(void)
{
	vec3_t away;
	int i;
	if (!r_refdef.recurse && !VKBE_SecondSunView())
		return (vk.frame->source_sun_recorded & 1) ? -1 : 0;
	for (i = 1; i < countof(vk.frame->source_sun_atlas) && i <= max(1, vk_source_sun_doorways.ival); i++)
	{
		if (vk.frame->source_sun_recorded & (1u << i))
			continue;
		if (i > 1 && r_refdef.recurse && vk_source_sun_view)
		{	//each costs a drawing of all that casts a shadow: not for two portals side by side
			VectorSubtract(r_origin, vk_source_sun_view->eye, away);
			if (VectorLength(away) < VKBE_SourceSunReach() * 0.5)
				return -1;
		}
		return i == 1 || vk.frame->source_sun_atlas[i] || VK_MemoryPlenty() ? i : -1;
	}
	return -1;
}
/*FTESurf Patch 2845: gl_shadow.c Sh_LiveSunCascades for the view about to be drawn: props that take the cascades get the sun
  from them, so their own light must be folded without it. The settings half of VKBE_RecordSourceSun.*/
static qboolean VKBE_LiveSunView(void)
{
	const cvar_t *worldcast = Cvar_FindVar("r_shadows_worldcast"), *worldcull = Cvar_FindVar("r_shadows_worldcull");
	const cvar_t *slots = Cvar_FindVar("r_shadows_slots"), *cascades = Cvar_FindVar("r_shadows_cascades");
	const cvar_t *shadows = Cvar_FindVar("r_shadows");
	if (!r_refdef.recurse && vk.frame && VKBE_SunSlot() < 0)
		return false;
	if (vkwarm.background && !Media_Capturing())
		return false;	// the sun variants are the last of the queue: until they are there props keep the sun in their own light
	return shadows && (shadows->value == 2 || (shadows->value == -1 && vk_source_effects_active.ival)) &&
		VKBE_SourceEffectEnabled(&vk_source_live_sun) && vk_source_sun_debug.ival <= 0 &&
		worldcast && worldcast->ival && (!worldcull || worldcull->ival == 1) &&
		!(slots && slots->ival > 1) && !(cascades && cascades->ival <= 1) &&
		cl.worldmodel && (cl.worldmodel->engineflags & MDLF_SOURCEBSP) && !(r_refdef.flags & (RDF_NOWORLDMODEL | RDF_WORLDONLY | RDF_FISHEYE)) &&
		!r_voidview && r_refdef.stereomethod == STEREO_OFF && !(vk.rendertarg->rpassflags & RP_VR) &&
		VKBE_SourceSunWorldHasSky(cl.worldmodel) &&
		!(vk.frame && vk.frame->source_sun_atlas[0] && !vk.frame->source_sun_atlas[0]->framebuffer);	// could not be made
}
qboolean VKBE_LiveSunNow(void)
{
	return vk_livesun_view;
}

static qboolean VKBE_RecordSourceSun(batch_t **worldbatches, batch_t *props, batch_t *blends, struct vk_source_sun_view *sun)
{
	batch_t *world = worldbatches[SHADER_SORT_OPAQUE], *world_cutouts = worldbatches[SHADER_SORT_SEETHROUGH];
	struct vk_source_sun_atlas *atlas;
	program_t *program;
	struct {
		float clip[R_SUN_MAX_CASCADES][16];
		vec4_t rect[R_SUN_MAX_CASCADES];
		vec4_t colour;
		vec4_t reach;
		vec4_t direct;
		vec4_t props, floor, shade;	//FTESurf Patch 2845: vmt/vertexlit's
	} uniform = {0};
	const cvar_t *floor = Cvar_FindVar("r_shadows_sunfloor");
	const cvar_t *cascade = Cvar_FindVar("r_shadows_cascade_authored");
	const cvar_t *sunlm = Cvar_FindVar("r_shadows_sunlm");
	const cvar_t *shadows = Cvar_FindVar("r_shadows");
	const cvar_t *shadowcolour = Cvar_FindVar("r_shadows_color");
	const cvar_t *worldcast = Cvar_FindVar("r_shadows_worldcast");
	const cvar_t *worldcull = Cvar_FindVar("r_shadows_worldcull");
	const qboolean debug = vk_source_sun_debug.ival > 0;
	const qboolean has_direct = sunlm && sunlm->vec4[0] + sunlm->vec4[1] + sunlm->vec4[2] > 0;
	const qboolean shadow_maps = shadows && (shadows->value == 2 ||
		(shadows->value == -1 && vk_source_effects_active.ival));
	const qboolean has_floor = floor && floor->vec4[0] + floor->vec4[1] + floor->vec4[2] > 0;
	// A nonzero floor also covers older QuakeC that lacks the authored flag.
	const qboolean authored = (cascade && cascade->ival) || has_floor;
	const qboolean baked_sun = has_direct || authored;
	const qboolean prop_shadows = shadow_maps && VKBE_SourceEffectEnabled(&vk_source_prop_shadows);
	const qboolean world_shadows = shadow_maps && baked_sun && VKBE_SourceEffectEnabled(&vk_source_live_sun);
	qboolean bsp, live, floor_only, allcells, clampdepth;
	int worldmode;
	unsigned int incomplete = 0;
	int worldchunks[R_SUN_MAX_CASCADES] = {0}, chunkdraws[R_SUN_MAX_CASCADES] = {0};
	unsigned int chunkindices[R_SUN_MAX_CASCADES] = {0};
	struct vk_sun_query query[R_SUN_MAX_CASCADES] = {{0}};
	const int inset = VK_SOURCE_SUN_INSET;
	unsigned int size = VK_SOURCE_SUN_DEBUG_SIZE;
	const VkPipelineStageFlags depthstages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
	const VkAccessFlags depthaccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
	VkRenderPassBeginInfo begin = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
	VkClearValue clear = {.depthStencil = {1, 0}};
	VkCommandBuffer cmd;
	vec3_t axes[3], toward;
	float outer, ratio, depth, bias, reach;
	float view[16], projection[16];
	unsigned int flipcull, flags, permutation, meshes;
	backendmode_t mode;
	const entity_t *entity;
	entity_t *builderentity;
	shader_t *shader;
	texnums_t *textures;
	batch_t *batch;
	vbo_t *vbo;
	mesh_t **meshlist;
	float time;
	VkDescriptorBufferInfo entityubo, lightubo;
	struct vk_sun_card offscreen[512];
	unsigned int noffscreen;
	static struct vk_sun_mover movers[256];	// not reentrant: source_sun_recorded once a frame
	unsigned int nmovers;
	int i, worlddraws = 0, maskdraws = 0, propdraws = 0, cards = 0, recovered = 0, moverdraws = 0, cells = 0;
	unsigned int culled = 0, brief = 0, clipped = 0;
	batch_t *visible[1024], *cutouts[128];
	struct vk_sun_walk solid, maskedworld, solidmasked, solidprops = {.tail = props}, maskedprops = {.tail = props}, blendprops = {.tail = blends};
	static batch_t *casterspace[6][2048];	//FTESurf Patch 2940
	const qboolean reuse = (vk_source_sun_reuse.ival & 4) && !debug;
	unsigned int casting;
	static double nextlog;
	unsigned int keptuse = 0, keptredraws = 0;	// FTESurf Patch 2502
	static unsigned int keptlog;
	int keptoff[R_SUN_MAX_CASCADES][2];
	qboolean unused, keptdrawn = false;	//FTESurf Patch 2949
	//FTESurf Patch 2846: a portal's view and a second one get cascades round their own eye
	const qboolean outer_view = !r_refdef.recurse && !VKBE_SecondSunView();
	const int slot = vk.frame ? VKBE_SunSlot() : -1;	//FTESurf Patch 2934
	struct vk_rendertarg *target = vk.rendertarg, pass_target = {0};

	if ((!debug && !prop_shadows && !world_shadows) || slot < 0 ||
			!cl.worldmodel || cl.worldmodel->type != mod_brush || vk_voidoverview ||
			r_refdef.stereomethod != STEREO_OFF || r_refdef.m_projection_std[11] != -1 ||
			r_refdef.m_projection_std[15] != 0 || (r_refdef.flags & (RDF_NOWORLDMODEL | RDF_WORLDONLY | RDF_FISHEYE)) ||
			shaderstate.shadowpass || (vk.rendertarg->rpassflags & RP_VR) ||
			!shaderstate.depthonly || !shaderstate.depthonly->prog)
		return false;

	if (!debug && Sh_SunSealed())	//FTESurf Patch 3037
		return false;

	// Keep entity shadows even when static world casting is unavailable or off.
	// Debug is an independent probe; the player-facing caster switch gates both
	// the cached chunks and the visible world fallback in the normal pass.
	bsp = !debug && world_shadows && worldcast && worldcast->ival && (!worldcull || worldcull->ival == 1) &&
		VKBE_SourceSunWorldHasSky(cl.worldmodel);
	if (VKBE_SunPlayersOnly())	//FTESurf Patch 2847: as gl_shadow.c Sh_CasterDropped; the movers drop theirs below
		props = blends = NULL;
	noffscreen = prop_shadows && (cl.worldmodel->engineflags & MDLF_SOURCEBSP) ? VKBE_SourceSunCards(offscreen, countof(offscreen)) : 0;
	// A caster far up-sun still lands in a cell; each cell tests its own footprint.
	nmovers = prop_shadows && !debug ? VKBE_SourceSunMovers(movers, countof(movers), 4 * VKBE_SourceSunReach()) : 0;
	if (!debug && !bsp && (!prop_shadows || (!props && !blends && !noffscreen && !nmovers)))
		return false;
	// A solid wall behind the camera can be the only blocker in any
	// cascade. Don't let moving into the next cell drop it from the atlas.
	worldmode = VKBE_SourceSunWorldMode(vk_source_sun_world_chunks.ival, vk_source_effects_active.ival, debug, bsp, vk.depthclamp);
	allcells = worldmode >= 2;
	clampdepth = worldmode == 3;
	if (!world && !worldmode && !((debug || bsp) && world_cutouts))
		return false;
	live = bsp && authored && has_direct;
	floor_only = authored && floor && !has_direct;

	// Same throw convention as GL, no dependency on enabling r_shadows or
	// on extracting a baked sun page. Invalid directions fail closed.
#ifdef RTLIGHTS
	Sh_SunThrowDirection(axes[0]);	// FTESurf Patch 2470: a sun-page map's shadows follow its baked sun
#else
	{
		extern cvar_t r_sun_dir;
		const cvar_t *direction = Cvar_FindVar("r_shadows_throwdirection");
		if (direction && *direction->string)
			VectorCopy(direction->vec4, axes[0]);
		else
			VectorNegate(r_sun_dir.vec4, axes[0]);
	}
#endif
	if (!isfinite(DotProduct(axes[0], axes[0])) || !VectorNormalize(axes[0]))
		return false;
	VectorVectors(axes[0], axes[1], axes[2]);
	VectorNegate(axes[1], axes[1]);
	VectorNegate(axes[0], toward);
	outer = VKBE_SourceSunReach();
	ratio = VKBE_SourceSunSetting("r_shadows_cascade_ratio", 3, 1.5f, 8);
	depth = VKBE_SourceSunSetting("r_shadows_distance", 1024, 64, 8192);
	bias = debug ? VKBE_SourceSunSetting("r_shadows_bias", 0.5f, 0, 16) :
		VKBE_SourceSunSetting("r_shadows_worldbias", 0, -16, 16);
	reach = VKBE_SourceSunSetting("r_shadows_throwfade", 0.06f, 0, 1);
	if (!debug)
	{
		const cvar_t *slots = Cvar_FindVar("r_shadows_slots");
		const cvar_t *cascades = Cvar_FindVar("r_shadows_cascades");
		// This path always draws four sun cascades (r_shadows_cascades 2 and 3 are fewer on GL). Lamp and
		// per-prop perspective shadows are not implemented here.
		if ((slots && slots->ival > 1) || (cascades && cascades->ival <= 1))
			return false;
		size = max(VKBE_SourceSunSetting("r_shadows_res", 2048, 256, 8192),
			VKBE_SourceSunSetting("r_shadows_cascade_res", 4096, 256, 8192));
		if (slot)
			size /= 2;
		size = min(size, vk.limits.maxImageDimension2D);
		size = min(size, min(vk.limits.maxFramebufferWidth, vk.limits.maxFramebufferHeight));
		if (size / 2 < 64 + 2 * inset)
			return false;
	}

	Vector4Set(uniform.colour, 0.5f, 0.5f, 0.5f, 0);
	if (shadowcolour && *shadowcolour->string)
		VectorCopy(shadowcolour->vec4, uniform.colour);
	VectorCopy(uniform.colour, uniform.shade);
	uniform.shade[3] = VKBE_SourceSunSetting("r_shadows_bias", 0.5f, 0, 16) - bias;
	if (has_floor)
		VectorCopy(floor->vec4, uniform.floor);
	if (has_direct)
		VectorCopy(sunlm->vec4, uniform.props);
	uniform.props[3] = bsp && has_direct;
	if (live || uniform.props[3])
	{
		const cvar_t *bakedir = Cvar_FindVar("r_shadows_sundir");
		if (bakedir)
			VectorNegate(bakedir->vec4, uniform.direct);
		if (!isfinite(DotProduct(uniform.direct, uniform.direct)) || !VectorNormalize(uniform.direct))
			live = uniform.props[3] = false;
		uniform.direct[3] = VKBE_SourceSunSetting("hl2_sungate", 0, 0, 32);
	}
	program = debug ? Shader_FindGeneric("source_sun_debug", QR_VULKAN) : NULL;
	if (debug && (!program || program->defaulttextures || program->numsamplers != 1 || program->rayquery))
	{
		Shader_ReleaseGeneric(program);
		return false;
	}
	atlas = VKBE_GetSourceSunAtlas(size, slot);
	if (!atlas)
	{
		Shader_ReleaseGeneric(program);
		return false;
	}
	atlas->used = Sys_DoubleTime();
	VectorCopy(r_origin, sun->eye);	//what the cascades lie round
	vk.frame->source_sun_recorded |= 1u << slot; // Do not overwrite an atlas recorded earlier in this frame.

	memcpy(view, r_refdef.m_view, sizeof(view));
	memcpy(projection, r_refdef.m_projection_std, sizeof(projection));
	flipcull = r_refdef.flipcull;
	mode = shaderstate.mode;
	permutation = shaderstate.modepermutation;
	flags = shaderstate.flags;
	entity = shaderstate.curentity;
	entityubo = shaderstate.ubo_entity;
	lightubo = shaderstate.ubo_light;
	builderentity = currententity;
	shader = shaderstate.curshader;
	textures = shaderstate.curtexnums;
	batch = shaderstate.curbatch;
	vbo = shaderstate.batchvbo;
	meshlist = shaderstate.meshlist;
	meshes = shaderstate.nummeshes;
	time = shaderstate.curtime;

	// The stock depth shader does not read binding 1, but the generic
	// descriptor writer still needs a valid frame-local buffer for it.
	shaderstate.ubo_light.range = sizeof(vkcbuf_light_t);
	memset(VKBE_AllocateStreamingSpace(DB_UBO, VKBE_UniformSpan(sizeof(vkcbuf_light_t)),
		&shaderstate.ubo_light.buffer, &shaderstate.ubo_light.offset), 0, sizeof(vkcbuf_light_t));

	//FTESurf Patch 2846: a command buffer of its own, submitted first: water's views are submitted before their parent's
	{
		VkCommandBufferBeginInfo begincmd = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
		begincmd.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		pass_target.rpassflags = target->rpassflags;
		pass_target.cbuf = cmd = VK_AllocFrameCBuf();
		VkAssert(vkBeginCommandBuffer(cmd, &begincmd));
		VK_CardMark(cmd, "sun shadows");
		vk.rendertarg = &pass_target;
		VKBE_ForgetBound();
		VKBE_ResetPushState();
	}
	if (vk.depthformat == VK_FORMAT_D16_UNORM_S8_UINT || vk.depthformat == VK_FORMAT_D24_UNORM_S8_UINT ||
			vk.depthformat == VK_FORMAT_D32_SFLOAT_S8_UINT)
		aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
	// FTESurf Patch 2502: which cells copy their world from a kept map this frame; at most one map drawn again.
	{
		const int margin = (int)VKBE_SourceSunSetting("r_shadows_staticworld", 192, 0, 1024) & ~3;
		const int first = (int)VKBE_SourceSunSetting("r_shadows_staticworld_first", 1, 0, R_SUN_MAX_CASCADES);
		qboolean redrawn = false;
		if (outer_view && vk_source_sun_kept.ival && margin >= 16 && bsp && allcells && worldmode && !debug && !shaderstate.forcebeflags &&
			(atlas->image.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
			VKBE_SourceSunWorldDepthShader(shaderstate.depthonly) && VKBE_PrepareSourceSunWorld(cl.worldmodel))
		{
			for (i = first; i < R_SUN_MAX_CASCADES; ++i)
			{
				struct vk_sun_kept *k = &vk_sun_kept[i];
				int x, y, side;
				float radius = R_SunCascadeRadius(outer, ratio, R_SUN_MAX_CASCADES, i);
				float halfdepth = max(radius, depth);
				vec3_t origin;
				R_SunCascadeCellRect(i, R_SUN_MAX_CASCADES, size, &x, &y, &side);
				side -= 2 * inset;
				R_SnapShadowOrigin(origin, r_origin, axes, radius, side);
				if (!VKBE_SunKeptWindow(k, origin, axes, radius, halfdepth, side, margin, clampdepth, &keptoff[i][0], &keptoff[i][1]))
				{
					if (redrawn)
						continue;
					redrawn = keptdrawn = true;
					if (!VKBE_SunKeptDraw(k, cmd, origin, axes, toward, radius, halfdepth, side, margin, clampdepth))
						continue;
					keptoff[i][0] = keptoff[i][1] = margin;
					keptredraws++;
				}
				keptuse |= 1u << i;
			}
		}
	}
	if (keptuse)
	{	// cleared by transfer, the kept windows copied in, then a pass that loads it
		VkImageSubresourceRange range = {aspect, 0, 1, 0, 1};
		VkMemoryBarrier cleared = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
		set_image_layout(cmd, atlas->image.image, aspect, atlas->image.layout,
			atlas->image.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT,
			atlas->image.layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
		vkCmdClearDepthStencilImage(cmd, atlas->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear.depthStencil, 1, &range);
		cleared.srcAccessMask = cleared.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &cleared, 0, NULL, 0, NULL);
		for (i = 0; i < R_SUN_MAX_CASCADES; ++i)
		{
			VkImageCopy region = {{0}};
			int x, y, side;
			if (!(keptuse & (1u << i)))
				continue;
			R_SunCascadeCellRect(i, R_SUN_MAX_CASCADES, size, &x, &y, &side);
			region.srcSubresource.aspectMask = region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
			region.srcSubresource.layerCount = region.dstSubresource.layerCount = 1;
			region.srcOffset = (VkOffset3D){keptoff[i][0], keptoff[i][1], 0};
			region.dstOffset = (VkOffset3D){x + inset, y + inset, 0};
			region.extent = (VkExtent3D){side - 2 * inset, side - 2 * inset, 1};
			vkCmdCopyImage(cmd, vk_sun_kept[i].image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				atlas->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
		}
		set_image_layout(cmd, atlas->image.image, aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthaccess, depthstages);
		begin.renderPass = VK_GetRenderPass(RP_DEPTHONLY | RP_ATTACHMENTS_READY | RP_LOADDEPTH);
	}
	else
	{
	set_image_layout(cmd, atlas->image.image, aspect, atlas->image.layout,
		atlas->image.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT,
		atlas->image.layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthaccess, depthstages);
	begin.renderPass = VK_GetRenderPass(RP_DEPTHONLY | RP_ATTACHMENTS_READY);
	}
	begin.framebuffer = atlas->framebuffer;
	begin.renderArea.extent = (VkExtent2D){size, size};
	begin.clearValueCount = 1;
	begin.pClearValues = &clear;
	vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
	shaderstate.shadowpass = true;
	VKBE_SelectMode(BEM_DEPTHONLY);
	r_refdef.flipcull = !bsp && !debug && vk_source_sun_flipcull.ival ? SHADER_CULL_FLIP : 0;
	if (debug || bsp)
	{
		solid.ptr = VKBE_OpaqueList(worldbatches, &solid.left);
		solid.tail = NULL;
		if (!solid.ptr)
			solid = VKBE_SourceSunVisible(world, visible, countof(visible));
		maskedworld = VKBE_SourceSunVisible(world_cutouts, cutouts, countof(cutouts));
		solidmasked = solid;
		if (reuse)
		{
			solidmasked = VKBE_SourceSunCasters(solid, false, true, casterspace[0], countof(casterspace[0]));
			maskedworld = VKBE_SourceSunCasters(maskedworld, false, true, casterspace[1], countof(casterspace[1]));
			solid = VKBE_SourceSunCasters(solid, false, false, casterspace[2], countof(casterspace[2]));
		}
	}
	casting = noffscreen;
	if (reuse && prop_shadows)
	{
		solidprops = VKBE_SourceSunCasters(solidprops, true, false, casterspace[3], countof(casterspace[3]));
		maskedprops = VKBE_SourceSunCasters(maskedprops, true, true, casterspace[4], countof(casterspace[4]));
		blendprops = VKBE_SourceSunCasters(blendprops, true, true, casterspace[5], countof(casterspace[5]));
		casting = VKBE_SourceSunCastingCards(offscreen, noffscreen);
	}

	for (i = 0; i < R_SUN_MAX_CASCADES; ++i)
	{
		int x, y, side, wd = 0, pd = 0, cellfirst = rquant[RQUANT_DRAWS];
		float radius = R_SunCascadeRadius(outer, ratio, R_SUN_MAX_CASCADES, i);
		float halfdepth = max(radius, depth);
		vec3_t origin;
		R_SunCascadeCellRect(i, R_SUN_MAX_CASCADES, size, &x, &y, &side);
		x += inset;
		y += inset;
		side -= 2 * inset;
		R_SnapShadowOrigin(origin, r_origin, axes, radius, side);
		if (keptuse & (1u << i))	// P2502: the kept map's depth centre along the sun, so its depths are exact here
		{
			vec3_t d;
			VectorSubtract(vk_sun_kept[i].anchor, origin, d);
			VectorMA(origin, DotProduct(d, axes[0]), axes[0], origin);
		}
		Matrix4x4_CM_LightMatrixFromAxis(r_refdef.m_view, axes[2], axes[1], toward, origin);
		R_SunCascadeProjection(r_refdef.m_projection_std, radius, halfdepth);
		Matrix4_Multiply(r_refdef.m_projection_std, r_refdef.m_view, uniform.clip[i]);
		// Vulkan's positive viewport uses the helper's top-origin cell directly.
		// The shader mirrors the single ftetransform Y flip, not GL's atlas Y.
		vkCmdSetViewport(cmd, 0, 1, &(VkViewport){x, y, side, side, 0, 1});
		vkCmdSetScissor(cmd, 0, 1, &(VkRect2D){{x, y}, {side, side}});
		shaderstate.curentity = NULL; // New projection, even for the same entity.
		if (debug || bsp)
		{
			const struct vk_sun_world_chunk *selected[VK_SUN_WORLD_MAX_DRAWS], **sel = selected;
			unsigned int saved = shaderstate.modepermutation;
			static unsigned int cellmarks[VK_SUN_WORLD_MAX_FACES / 32];	//FTESurf Patch 2940
			const unsigned int *marks = NULL;
			qboolean complete = false;
			int masked;
			// Clamp only world depth in this orthographic atlas. This is part of
			// the pipeline key; props and ordinary shadow maps stay clipped.
			if (clampdepth)
				shaderstate.modepermutation |= PERMUTATION_SUN_DEPTH_CLAMP;
			worldchunks[i] = -2; // not prepared, distinct from a valid empty selection
			if (keptuse & (1u << i))
			{	// P2502: its world is already in the cell
				sel = vk_sun_kept[i].selected;
				worldchunks[i] = vk_sun_kept[i].count;
				complete = true;
				if (reuse)
					marks = vk_sun_kept[i].marks;
			}
			else if ((!i || allcells) && worldmode && !shaderstate.forcebeflags &&
					VKBE_SourceSunWorldDepthShader(shaderstate.depthonly) && VKBE_PrepareSourceSunWorld(cl.worldmodel))
			{
				worldchunks[i] = VKBE_SourceSunWorldSelect(origin, axes, radius, halfdepth, clampdepth, selected,
					&chunkindices[i], allcells && vk_source_sun_volume.ival ? &vk_sun_world.volume[i] : NULL,
					allcells && vk_source_sun_volume.ival == 2 ? &vk_sun_world.nearby[i] : NULL, &query[i]);
				if (worldchunks[i] > 0)
					chunkdraws[i] = VKBE_DrawSourceSunWorld(selected, worldchunks[i],
						allcells && vk_source_sun_batch.ival && shaderstate.depthonly->prog->stockvkprogram &&
						VKBE_SourceSunCanStream(chunkindices[i]), &complete);
				if (reuse && complete)
				{
					VKBE_SourceSunWorldMark(cellmarks, selected, worldchunks[i]);
					marks = cellmarks;
				}
			}
			// A blocker that could not be drawn yet (texture still loading) leaves
			// the cell no more trustworthy than a budget failure.
			if (allcells && (VKBE_SourceSunCellIncomplete(worldchunks[i], complete) || query[i].pending))
				incomplete |= 1u << i;
			wd = chunkdraws[i] + !!(keptuse & (1u << i));
			if (!complete || allcells)
				wd += VKBE_SourceSunDrawCasters(solid, false, sel, complete ? worldchunks[i] : 0, marks,
					origin, axes, radius, &culled, &brief, &clipped);
			// Resident chunks cover opaque surfaces only; add visible authored cutouts too.
			masked = VKBE_SourceSunDrawMasked(solidmasked, false);
			masked += VKBE_SourceSunDrawMasked(maskedworld, false);
			wd += masked;
			maskdraws += masked;
			shaderstate.modepermutation = saved;
		}
		if ((!debug && prop_shadows) || (debug && (world || wd) && vk_source_sun_debug.ival >= 2))
		{
			int masked;
			unsigned int savedperm = shaderstate.modepermutation;
			// GL clamps depth for every caster in an orthographic sun map
			// (gl_shadow.c GL_DEPTH_CLAMP_ARB). Without it a tree further
			// up-sun than the cascade's depth range is clipped away.
			if (vk.depthclamp)
				shaderstate.modepermutation |= PERMUTATION_SUN_DEPTH_CLAMP;
			pd = VKBE_SourceSunDrawCasters(solidprops, true, NULL, 0, NULL, origin, axes, radius, &culled, &brief, &clipped);
			// Branches on an opaque-sorted tree are alpha-tested, unlike
			// translucent tree cards. Neither can cast a solid rectangle.
			vk_sun_cellcull.radius = radius;
			vk_sun_cellcull.cellfirst = cellfirst;
			masked = VKBE_SourceSunDrawMasked(maskedprops, true);
			masked += VKBE_SourceSunDrawMasked(blendprops, true);
			cards += masked;
			pd += masked;
			masked = VKBE_SourceSunDrawCards(offscreen, casting, reuse, origin, axes, radius, &culled, &brief, &clipped);
			pd += masked;
			recovered += masked;
			masked = VKBE_SourceSunDrawMovers(movers, nmovers, origin, axes, radius);
			pd += masked;
			moverdraws += masked;
			vk_sun_cellcull.radius = 0;
			clipped += vk_sun_cellcull.clipped;
			vk_sun_cellcull.clipped = 0;
			shaderstate.modepermutation = savedperm;
		}
		if (wd || pd)
		{
			Vector4Set(uniform.rect[i], (float)x/size, (float)y/size, (float)side/size, bias/(2 * halfdepth));
			uniform.reach[i] = reach * depth / halfdepth;
			// Match GL P2230: measure prop-only shadow reach by height, with at most 4x throw.
			if (!debug)
				uniform.reach[i] /= max(fabsf(axes[0][2]), 0.25f);
			cells++;
			worlddraws += wd;
			propdraws += pd;
		}
	}

	vkCmdEndRenderPass(cmd);
	/*FTESurf Patch 2949: nothing cast a shadow, so no receiver looks at this map (every sun_rect stays 0): the card need not
	  clear it. A receiver with the live sun still binds it, so it must have been readable once.*/
	unused = !cells && !keptuse && !keptdrawn && !debug && vk_source_sun_skipempty.ival &&
		(!uniform.props[3] || atlas->image.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	if (!unused)
	{
		set_image_layout(cmd, atlas->image.image, aspect, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
			VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, depthstages,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
		atlas->image.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	memcpy(r_refdef.m_view, view, sizeof(view));
	memcpy(r_refdef.m_projection_std, projection, sizeof(projection));
	r_refdef.flipcull = flipcull;
	shaderstate.shadowpass = false;
	shaderstate.mode = mode;
	shaderstate.modepermutation = permutation;
	shaderstate.curentity = entity;
	shaderstate.ubo_entity = entityubo;
	shaderstate.ubo_light = lightubo;
	shaderstate.flags = flags;
	shaderstate.curshader = shader;
	shaderstate.curtexnums = textures;
	shaderstate.curbatch = batch;
	shaderstate.batchvbo = vbo;
	shaderstate.meshlist = meshlist;
	shaderstate.nummeshes = meshes;
	shaderstate.curtime = time;
	currententity = builderentity;
	VKBE_ForgetBound();
	VKBE_ResetPushState();
	VkAssert(vkEndCommandBuffer(cmd));
	if (!unused)
	{
		VKBE_FlushDynamicBuffers();
		VK_Submit_Work(cmd, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL, NULL);
	}
	vk.rendertarg = target;

	keptlog += keptredraws;	// P2502
	if (developer.ival > 1 && realtime >= nextlog)
	{
		nextlog = realtime + 1;
		Con_Printf("Vulkan Source sun: %i/%i cells, %i BSP + %i prop depth draws, %ux%u, outer %.0f, ratio %.2f; %i masked BSP draws\n",
			cells, R_SUN_MAX_CASCADES, worlddraws, propdraws, size, size, outer, ratio, maskdraws);
		Con_Printf("Vulkan Source sun: %i masked prop draws, %u offscreen cards (%i draws), %u animated/player surfaces (%i draws)\n",
			cards, noffscreen, recovered, nmovers, moverdraws);
		if (culled || brief)
			Con_Printf("Vulkan Source sun: %u visible BSP batches outside cells, %u prop MVP updates, %u props outside cells\n", culled, brief, clipped);
		if (incomplete)
			Con_Printf("Vulkan Source sun: incomplete world cells %#x, using baked light (-1 budget, -2 unavailable)\n", incomplete);
		Con_Printf("Vulkan Source sun: kept world cells %#x this frame, %u kept maps drawn since the last report\n",
			keptuse, keptlog);	// P2502
		keptlog = 0;
		if (worldmode)
			for (i = 0; i < (allcells ? R_SUN_MAX_CASCADES : 1); i++)
				Con_Printf("Vulkan Source sun world cell %i: generation %u, %u chunks cached, %i selected, %u indices, %i draws (%s), clamp %i, volume hit %i, nearby %i, exact candidates %u, pending %u\n",
					i, vk_sun_world.generation, vk_sun_world.nchunks, worldchunks[i], chunkindices[i], chunkdraws[i],
					chunkdraws[i] ? "resident" : "stock", clampdepth, query[i].exact, query[i].nearby, query[i].tested, query[i].pending);
	}
	if (!cells && !uniform.props[3])
	{
		Shader_ReleaseGeneric(program);
		return false;
	}
	if (!debug)
	{
		extern cvar_t r_capturelog;
		// Publish the receiver mode from the depth that was actually drawn.
		// A direct-sun page by itself never authorizes brighter live lighting.
		// Retain visible draws as occluders, but never brighten past the
		// baked page on a budget failure or a partially submitted cascade.
		live = live && worlddraws && !incomplete;
		if (worlddraws)
			Vector4Set(uniform.reach, 0, 0, 0, 0);
		if (floor_only)
			VectorCopy(floor->vec4, uniform.colour);
		uniform.colour[3] = live ? 1 : floor_only ? 2 : has_direct ? 3 : 0;
		if (r_capturelog.ival)
			Con_Printf("[capture] VK %s cascades=%i atlas=%u world-draws=%i prop-draws=%i masked-world-draws=%i\n",
				live ? "live-sun" : floor_only ? "sunfloor" : has_direct ? "baked-sun" : "prop-sun",
				cells, size, worlddraws, propdraws, maskdraws);
	}

	sun->program = program;
	sun->atlas = &atlas->texture;
	// Allocate after the depth draws: a streaming-buffer rollover can flush
	// or copy earlier allocations, so do not reserve this block up front.
	sun->uniform.range = sizeof(uniform);
	memcpy(VKBE_AllocateStreamingSpace(DB_UBO, VKBE_UniformSpan(sizeof(uniform)),
		&sun->uniform.buffer, &sun->uniform.offset), &uniform, sizeof(uniform));
	return true;
}
#endif

static void BE_ClearView(qboolean colour)
{
	VkClearAttachment clear[2] = {{0}};
	VkClearRect rect = {0};
	clear[0].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	clear[0].clearValue.depthStencil.depth = 1;
	clear[1].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	clear[1].clearValue.color.float32[3] = 1;
	rect.rect.offset.x = r_refdef.pxrect.x;
	rect.rect.offset.y = r_refdef.pxrect.y;
	rect.rect.extent.width = r_refdef.pxrect.width;
	rect.rect.extent.height = r_refdef.pxrect.height;
	rect.layerCount = 1;
	vkCmdClearAttachments(vk.rendertarg->cbuf, colour ? 2 : 1, clear, 1, &rect);
}

static void VKBE_ProfileWorldStage(unsigned int stage, qboolean end)
{
	static const char *const names[VK_PROFILE_SCENE_STAGES] = {"the sky", "the world", "see-through surfaces", "lamps", "the draw queue"};
	if (!end)
		VK_CardMark(vk.rendertarg->cbuf, names[stage]);	//FTESurf Patch 3017
	if (!vk.frame || !vk.frame->profileactive || vk.frame->profiletarget != vk.rendertarg ||
		(vk.frame->profilestagemask & (1u << stage)))
		return;
	// Completion-to-completion intervals, never blocking query waits. These
	// spans may include idle gaps or overlap with work from other queues.
	vkCmdWriteTimestamp(vk.rendertarg->cbuf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk.frame->profilepool,
		VK_PROFILE_SCENE_FIRST + stage * 2 + !!end);
	if (end)
		vk.frame->profilestagemask |= 1u << stage;
}

#include "vk_object_motion.h"	//FTESurf Patch 3014
void VKBE_DrawWorld (batch_t **worldbatches)
{
	batch_t *batches[SHADER_SORT_COUNT];
	const qboolean profilestages = vk.frame && vk.frame->profileactive && !r_refdef.recurse &&
		worldbatches && !(r_refdef.flags & RDF_NOWORLDMODEL) && vk.frame->profiletarget == vk.rendertarg;
#ifdef RTLIGHTS
	struct vk_source_sun_view sun, *parentsun = vk_source_sun_view;
	const qboolean parentlive = vk_livesun_view;
	const qboolean ownsun = !r_refdef.recurse || (r_refdef.recurse == 1 && r_refdef.insideportal && !r_refdef.capturekind);
#endif
	RSpeedLocals();
#ifdef RTLIGHTS
	if (r_refdef.scenevis)
		vk_livesun_view = r_refdef.recurse && !parentsun ? false : VKBE_LiveSunView();	//before the models are lit below
	{
		unsigned int Sh_LightIgnoreFlags(void);
		if (!r_refdef.recurse)
			VKBE_StrataInpass(!!(Sh_LightIgnoreFlags() & (LFLAG_REALTIMEMODE|LFLAG_NORMALMODE)));	//FTESurf Patch 2184
	}
#endif

	shaderstate.curentity = NULL;

	{
		VkViewport viewport;

		viewport.x = r_refdef.pxrect.x;
		viewport.y = r_refdef.pxrect.y;
		viewport.width = r_refdef.pxrect.width;
		viewport.height = r_refdef.pxrect.height;
		viewport.minDepth = 0;
		viewport.maxDepth = 1;
		vkCmdSetViewport(vk.rendertarg->cbuf, 0, 1, &viewport);
	}

	if (!r_refdef.recurse)
	{
		vkbe_flatcopytarget = NULL;
		if (vk_scene_census && worldbatches && !(r_refdef.flags & RDF_NOWORLDMODEL))
		{
			vk_census_views++;
			vk_prop_run_serial++;
		}
		vk_voidoverview = r_voidview && worldbatches && !r_secondaryview && cl.splitclients <= 1 &&
			r_refdef.stereomethod == STEREO_OFF && !(r_refdef.flags & RDF_NOWORLDMODEL) &&
			(!*r_refdef.rt_destcolour[0].texname || !strcmp(r_refdef.rt_destcolour[0].texname, "megascreeny"));
		if (vk_voidoverview)
			BE_ClearView(true);
		waterreuse.reflectvalid = waterreuse.refractvalid = false;
#ifdef GLQUAKE
		sourcewaterview = false;
		VKBE_WaterBeginView(host_framecount);
#endif
		if (shaderstate.wbatch > shaderstate.maxwbatches)
		{
			int newm = shaderstate.wbatch;
			Z_Free(shaderstate.wbatches);
			shaderstate.wbatches = Z_Malloc(newm * sizeof(*shaderstate.wbatches));
			memset(shaderstate.wbatches + shaderstate.maxwbatches, 0, (newm - shaderstate.maxwbatches) * sizeof(*shaderstate.wbatches));
			shaderstate.maxwbatches = newm;
		}
		shaderstate.wbatch = 0;
	}

	RSpeedRemark();

	shaderstate.curdlight = NULL;
	//fixme: figure out some way to safely orphan this data so that we can throw the rest to a worker.
	BE_GenModelBatches(batches, shaderstate.curdlight, BEM_STANDARD, r_refdef.scenevis, r_refdef.sceneareas);

	BE_UploadLightmaps(false);
	if (profilestages)
		VKBE_ProfileWorldStage(0, false);
	//a portal's view draws the 3D sky from its own eye too (GL draws it in every view but water captures)
	if ((!r_refdef.recurse || (r_refdef.insideportal && !r_refdef.capturekind)) && !vk_voidoverview && worldbatches &&
		!(r_refdef.flags & RDF_WORLDONLY) && r_refdef.skyroom_enabled && !r_refdef.skyroom_noleafsky)
	{
		extern qboolean R_DrawSkyroom(shader_t *skyshader);
		batch_t *sky;
		vec3_t oldvpn, oldright, oldup;
		qboolean masked;
		VectorCopy(vpn, oldvpn);
		VectorCopy(vright, oldright);
		VectorCopy(vup, oldup);
		for (sky = worldbatches[SHADER_SORT_SKY]; sky && sky->meshes <= sky->firstmesh; sky = sky->next)
			;
		masked = sky && VKBE_SkyMask(worldbatches);	//FTESurf Patch 3022
		for (; sky; sky = sky->next)
		{
			const int count = cl_numvisedicts;
			if (sky->meshes > sky->firstmesh && R_DrawSkyroom(sky->shader))
			{
				// The shared sky walker restores the refdef, not its appended props.
				cl_numvisedicts = count;
				if (vk_scene_census)
					r_vs_skydrawn++;
				// R_DrawSkyroom rebuilds these from angles, losing a mirror portal's
				// handedness before its water builds the next child view matrix.
				VectorCopy(oldvpn, vpn);
				VectorCopy(oldright, vright);
				VectorCopy(oldup, vup);
				VKBE_CopySkyDepth();	//FTESurf Patch 2697
				BE_ClearView(false);
				if (developer.ival > 1)
					Con_Printf("Vulkan: rendered Source sky camera\n");
				// The nested view left a different entity UBO bound. Let the first
				// outer batch build its UBO after restoring outer lighting below.
				shaderstate.curentity = NULL;
				r_refdef.flags |= RDF_SKIPSKY;
				break;
			}
		}
		if (masked && !sky)
			BE_ClearView(false);
	}
	if (profilestages)
		VKBE_ProfileWorldStage(0, true);
	if (!r_refdef.recurse)	//FTESurf Patch 2700
		vk_splitview = worldbatches && r_refdef.scenevis && !(r_refdef.flags & RDF_NOWORLDMODEL) && VK_LateWarp2_ViewBegin() ? vk.rendertarg : NULL;
	if (r_refdef.scenevis)
	{
#ifdef GLQUAKE
		if (!r_refdef.recurse && worldbatches && cl.worldmodel && cl.worldmodel->fromgame == fg_new)
		{
			R_SourceWaterViewBegin(worldbatches, batches);	//P2505: entity water joins the choice
			sourcewaterview = true;
		}
#endif
		//make sure the world draws correctly
		r_worldentity.shaderRGBAf[0] = 1;
		r_worldentity.shaderRGBAf[1] = 1;
		r_worldentity.shaderRGBAf[2] = 1;
		r_worldentity.shaderRGBAf[3] = 1;
		r_worldentity.axis[0][0] = 1;
		r_worldentity.axis[1][1] = 1;
		r_worldentity.axis[2][2] = 1;

#ifdef RTLIGHTS
		if (r_refdef.scenevis && r_shadow_realtime_world.ival)
			shaderstate.identitylighting = r_shadow_realtime_world_lightmaps.value;
		else
#endif
			shaderstate.identitylighting = r_lightmap_scale.value;
		shaderstate.identitylighting *= r_refdef.hdr_value;
		shaderstate.identitylightmap = shaderstate.identitylighting / (1<<gl_overbright.ival);

		if (r_lightprepass)
		{
			//set up render target for gbuffer
			//draw opaque gbuffers
			//switch render targets to lighting (renderpasses?)
			//draw lpp lights
			//revert to screen
			//draw opaques again.
		}
		else
		{
			const unsigned int outerview = vk_entview;	//FTESurf Patch 2768
			VKBE_SelectMode(BEM_STANDARD);
			if (vk_movers.want && !r_refdef.recurse && worldbatches)
				VKBE_CollectMovers(batches);
			if (profilestages)
				VKBE_ProfileWorldStage(1, false);
			if (!++vk_entviews)
				vk_entviews = 1;
			vk_entview = vk_entviews;
#ifdef RTLIGHTS
			{
				/*FTESurf Patch 2846: as Sh_GenerateFakeShadows, water's views are lit by their view's cascades and a
				  portal's by its own; a view without either keeps its parent's. The sky room has none.*/
				if (r_refdef.flags & RDF_NOWORLDMODEL)
					vk_source_sun_view = NULL;
				if (ownsun && (vk_source_sun_debug.ival > 0 || VKBE_SourceEffectEnabled(&vk_source_prop_shadows) ||
						VKBE_SourceEffectEnabled(&vk_source_live_sun)) && worldbatches &&
						VKBE_RecordSourceSun(worldbatches, batches[SHADER_SORT_OPAQUE], batches[SHADER_SORT_BLEND], &sun))
					vk_source_sun_view = &sun;
				else if (!r_refdef.recurse)
					vk_source_sun_view = NULL;
				VKBE_SubmitMeshes(worldbatches, batches, SHADER_SORT_PORTAL, SHADER_SORT_SEETHROUGH+1);
			}
#else
			VKBE_SubmitMeshes(worldbatches, batches, SHADER_SORT_PORTAL, SHADER_SORT_SEETHROUGH+1);
#endif
			if (profilestages)
				VKBE_ProfileWorldStage(1, true);
			RSpeedEnd(RSPEED_OPAQUE);

#ifdef RTLIGHTS
			RSpeedRemark();
			if (profilestages)
				VKBE_ProfileWorldStage(3, false);
			VKBE_SelectEntity(&r_worldentity);
			VKBE_BeginSourceLightGroups();
			{
				batch_t **oldworld = vk_crep_world, **oldents = vk_crep_ents;
				vk_crep_world = worldbatches;
				vk_crep_ents = batches;
				Sh_DrawLights(r_refdef.scenevis);
				vk_crep_world = oldworld;
				vk_crep_ents = oldents;
			}
			VKBE_EndSourceLightGroups();
			if (profilestages)
				VKBE_ProfileWorldStage(3, true);
			RSpeedEnd(RSPEED_RTLIGHTS);
#endif
			vk_entview = outerview;
		}

		RSpeedRemark();
		if (profilestages)
			VKBE_ProfileWorldStage(2, false);
		VKBE_SubmitMeshes(worldbatches, batches, SHADER_SORT_SEETHROUGH+1, SHADER_SORT_COUNT);
#ifdef RTLIGHTS
		if (vk_source_sun_view == &sun)
			Shader_ReleaseGeneric(sun.program);
		vk_source_sun_view = parentsun;
		vk_livesun_view = parentlive;
#endif
		if (profilestages)
			VKBE_ProfileWorldStage(2, true);
		RSpeedEnd(RSPEED_TRANSPARENTS);

		if (R_WireframeAny())	//FTESurf Patch 2303: any part (VKBE_SubmitBatch skips the rest)
		{
			VKBE_SelectMode(BEM_WIREFRAME);
			VKBE_SubmitMeshes(worldbatches, batches, SHADER_SORT_PORTAL, SHADER_SORT_NEAREST);
			VKBE_SelectMode(BEM_STANDARD);
		}
	}
	else
	{
		shaderstate.identitylighting = 1;
		shaderstate.identitylightmap = 1;
		VKBE_SubmitMeshes(NULL, batches, SHADER_SORT_PORTAL, SHADER_SORT_COUNT);
		RSpeedEnd(RSPEED_TRANSPARENTS);
	}
	if (!r_refdef.recurse && vk_splitview)
	{
		VK_LateWarp2_ViewEnd();
		vk_splitview = NULL;
	}

#ifdef GLQUAKE
	if (!r_refdef.recurse && sourcewaterview)
	{
		R_SourceWaterViewEnd();
		sourcewaterview = false;
	}
#endif
	R_RenderDlights ();

	shaderstate.identitylighting = 1;
	BE_RotateForEntity(&r_worldentity, NULL);

	// P2585: sorted particles (notably steam) run after the transparent lists.
	if (profilestages)
		VKBE_ProfileWorldStage(4, false);
	if (r_refdef.recurse)
		RQ_RenderBatch();
	else
		RQ_RenderBatchClear();
	if (profilestages)
		VKBE_ProfileWorldStage(4, true);
}

void VKBE_VBO_Begin(vbobctx_t *ctx, size_t maxsize)
{
	struct stagingbuf *n = Z_Malloc(sizeof(*n));
	ctx->vboptr[0] = n;
	ctx->maxsize = maxsize;
	ctx->pos = 0;

	ctx->fallback = VKBE_CreateStagingBuffer(n, maxsize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);

	//preallocate the target buffer, so we can prematurely refer to it.
	{
		VkBufferCreateInfo bufinf = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};

		bufinf.flags = 0;
		bufinf.size = n->size;
		bufinf.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		bufinf.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		bufinf.queueFamilyIndexCount = 0;
		bufinf.pQueueFamilyIndices = NULL;
		VKBE_CheckUpload(vkCreateBuffer(vk.device, &bufinf, vkallocationcb, &n->retbuf), "create vertex buffer");
	}
}
void VKBE_VBO_Data(vbobctx_t *ctx, void *data, size_t size, vboarray_t *varray)
{
	struct stagingbuf *n = ctx->vboptr[0];
	varray->vk.offs = ctx->pos;
	varray->vk.buff = n->retbuf;
	ctx->pos += size;

	memcpy((char*)ctx->fallback + varray->vk.offs, data, size);
}
void VKBE_VBO_Finish(vbobctx_t *ctx, void *edata, size_t esize, vboarray_t *earray, void **vbomem, void **ebomem)
{
	struct stagingbuf *n;
	struct stagingbuf ebo;
	vk_poolmem_t *poolmem;
	// A Source model can have a vertex array but no triangles in this surface/LOD.
	// Vulkan does not allow a zero-byte buffer or copy. Still finish the vertex
	// upload: another, indexed surface can share these vertices.
	if (esize)
	{
		index_t *map = VKBE_CreateStagingBuffer(&ebo, esize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
		memcpy(map, edata, esize);
		*ebomem = poolmem = Z_Malloc(sizeof(*poolmem));
		earray->vk.buff = VKBE_FinishStaging(&ebo, poolmem);
	}
	else
	{
		*ebomem = NULL;
		earray->vk.buff = VK_NULL_HANDLE;
	}
	earray->vk.offs = 0;

	if (ctx)
	{
		n = ctx->vboptr[0];
		*vbomem = poolmem = Z_Malloc(sizeof(*poolmem));
		/*buffer was pre-created*/VKBE_FinishStaging(n, poolmem);
		Z_Free(n);
	}
}

void VKBE_VBO_FinishForDraw(vbobctx_t *ctx, void *edata, size_t esize, vboarray_t *earray, void **vbomem, void **ebomem)
{
	VKBE_VBO_Finish(ctx, edata, esize, earray, vbomem, ebomem);
}

void VKBE_VBO_Destroy(vboarray_t *vearray, void *mem)
{
	vk_poolmem_t *poolmem = mem;
	struct fencedbufferwork *fence;
	if (!vearray->vk.buff)
		return;	//not actually allocated...

#ifdef RTLIGHTS
	VKBE_ForgetSunProp(vearray->vk.buff);
	vk_sun_poses_world = NULL;	//FTESurf Patch 2940: maybe a body's model, and another could take its place
#endif
	fence = VK_AtFrameEnd(VKBE_DoneBufferStaging, NULL, sizeof(*fence));
	fence->buf = vearray->vk.buff;
	fence->mem = *poolmem;

	Z_Free(poolmem);
}

void VKBE_Scissor(srect_t *rect)
{
	VkRect2D wrekt;
	if (rect)
	{
		int x2, y2;	//FTESurf Patch 2851: signed, or a rectangle that is all above or left of the target covered it whole
		wrekt.offset.x = rect->x * vid.fbpwidth;
		if (VKBE_RT2D_Bound())	// as GL's scissor in its target: QC's top row is the target's row 0 (pr_menu.c drawsetcliparea)
			wrekt.offset.y = rect->y * vid.fbpheight;
		else
			wrekt.offset.y = (1 - (rect->height + rect->y))*vid.fbpheight;  //our api was made for gl. :(
		x2 = min(wrekt.offset.x + (int)(rect->width * vid.fbpwidth), (int)vid.fbpwidth);
		y2 = min(wrekt.offset.y + (int)(rect->height * vid.fbpheight), (int)vid.fbpheight);
		wrekt.offset.x = max(0, wrekt.offset.x);
		wrekt.offset.y = max(0, wrekt.offset.y);
		wrekt.extent.width = max(0, x2 - wrekt.offset.x);
		wrekt.extent.height = max(0, y2 - wrekt.offset.y);
	}
	else
	{
		wrekt.offset.x = 0;
		wrekt.offset.y = 0;
		wrekt.extent.width = vid.fbpwidth;
		wrekt.extent.height = vid.fbpheight;
	}

	vkCmdSetScissor(vk.rendertarg->cbuf, 0, 1, &wrekt);
}

#endif
