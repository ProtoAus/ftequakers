/* FTESurf Patch 2589: local movie reflections. Included by gl_rmain.c.
 * Build from the render meshes, not collision brushes or the current PVS.
 * A flat, threaded BVH fits in an ordinary float texture. Only the header
 * updates each frame. Two atlases snapshot loaded materials and the first
 * baked light style and its direction; no readback or material binds per ray. */
extern cvar_t r_raytrace, r_raytrace_strength, r_raytrace_bump, r_raytrace_contact;
extern cvar_t r_raytrace_lamps, r_raytrace_grade, gl_overbright;
extern cvar_t r_raytrace_gi, r_raytrace_volume, r_raytrace_samples;
extern cvar_t r_fog_linear, r_fog_source, r_fog_exp2, r_fog_radial;

#define RAY_WIDTH 2048
#define RAY_LIMIT 524288
#define RAY_HEADER 197 // 28 camera/surface + 3 transport/sun + 32x5 volume lights + 6 temporal
#define RAY_FIRST 198 // align the two-texel boxes, leaving one pad after the header
#define RAY_GEOMETRY 3
#define RAY_STRIDE 8
#define RAY_FLAGS ((RT_IMAGEFLAGS & ~IF_LINEAR) | IF_NEAREST | IF_NOSRGB)

typedef struct
{
	vec3_t centre;
	vec4_t data[RAY_STRIDE]; // position and edges (w: base, light, polish), UV pairs, material tiles
} raytri_t;

typedef struct
{
	texid_t images[1024];
	int count, side;
} rayatlas_t;

static struct
{
	fbostate_t fbo;
	shader_t *shader, *transport, *compose;
	texid_t tree, base, light, view, lighting;
	qboolean lightingwarned, materialunits;
	const char *library;
	quint64_t serial, frame;
	const model_t *world;
	qboolean capture, captured, ready, uploaded;
	vec4_t camera[RAY_HEADER], lastcamera[RAY_HEADER];
} rays;

#include "gl_rayhistory.h"

static int Ray_Tile(rayatlas_t *atlas, texid_t image)
{
	int i;
	if (!TEXLOADED(image) || !image->num || (image->flags & (IF_TEXTYPEMASK | IF_RENDERTARGET)) != IF_TEXTYPE_2D)
		return -1;
	for (i = 0; i < atlas->count; i++)
		if (atlas->images[i] == image)
			return i;
	if (i == countof(atlas->images))
		return -1;
	atlas->images[atlas->count++] = image;
	return i;
}

static qboolean Ray_Atlas(rayatlas_t *atlas, const char *name, int tile, texid_t *target)
{
	int i, oldfbo, size;
	texid_t dest;
	atlas->side = 1;
	while (atlas->side * atlas->side < atlas->count)
		atlas->side++;
	tile = min(tile, 4096 / atlas->side);
	size = atlas->side * tile;
	*target = dest = R2D_RT_Configure(name, size, size, PTI_RGBA8, RT_IMAGEFLAGS | IF_NOSRGB);
	if (!TEXLOADED(dest))
		return false;
	oldfbo = GLBE_FBO_Update(&rays.fbo, 0, &dest, 1, r_nulltex, size, size, 0);
	if (qglCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) != GL_FRAMEBUFFER_COMPLETE_EXT)
	{
		GLBE_FBO_Pop(oldfbo);
		return false;
	}
	for (i = 0; i < atlas->count; i++)
	{
		GLBE_FBO_Sources(atlas->images[i], r_nulltex);
		qglViewport(i % atlas->side * tile, i / atlas->side * tile, tile, tile);
		R2D_Image(0, 0, vid.fbvwidth, vid.fbvheight, 0, 1, 1, 0, scenepp_rescaled);
		if (R2D_Flush)
			R2D_Flush();
	}
	GLBE_FBO_Pop(oldfbo);
	GL_ViewportUpdate();
	return true;
}

// A few long walls can put the midpoint of the widest axis outside the
// cluster of triangle centres. Splitting by mesh order there gives two
// overlapping boxes that almost every ray has to walk. Spend a little more
// time once at map load to minimise expected triangle tests (binned SAH).
#define RAY_BINS 8
typedef struct
{
	vec3_t lo, hi;
	int count;
} raybox_t;

static void Ray_Include(raybox_t *box, const raybox_t *add)
{
	int j;
	if (!box->count)
		*box = *add;
	else if (add->count)
	{
		for (j = 0; j < 3; j++)
		{
			box->lo[j] = min(box->lo[j], add->lo[j]);
			box->hi[j] = max(box->hi[j], add->hi[j]);
		}
		box->count += add->count;
	}
}

static float Ray_Cost(const raybox_t *box)
{
	float x = box->hi[0]-box->lo[0], y = box->hi[1]-box->lo[1], z = box->hi[2]-box->lo[2];
	return box->count * (x*y + x*z + y*z);
}

static int Ray_Bin(float value, float start, float scale)
{
	float b = (value-start)*scale;
	return b > 0 ? (b < RAY_BINS ? (int)b : RAY_BINS-1) : 0;
}

static int Ray_Partition(raytri_t *tri, int n, float *lo, float *hi)
{
	raybox_t bins[3][RAY_BINS] = {0}, total = {0};
	vec3_t start, stop, scale;
	int i, j, axis = -1, cut = 0, mid = 0;
	float best = 0;
	VectorCopy(tri->centre, start);
	VectorCopy(start, stop);
	for (i = 1; i < n; i++)
		for (j = 0; j < 3; j++)
		{
			start[j] = min(start[j], tri[i].centre[j]);
			stop[j] = max(stop[j], tri[i].centre[j]);
		}
	for (j = 0; j < 3; j++)
		scale[j] = stop[j] > start[j] ? RAY_BINS/(stop[j]-start[j]) : 0;
	for (i = 0; i < n; i++)
	{
		raybox_t t;
		t.count = 1;
		for (j = 0; j < 3; j++)
		{
			float p = tri[i].data[0][j], a = tri[i].data[1][j], b = tri[i].data[2][j];
			t.lo[j] = p + min(0, min(a,b));
			t.hi[j] = p + max(0, max(a,b));
		}
		Ray_Include(&total, &t);
		if (n > 4)
			for (j = 0; j < 3; j++)
				if (scale[j])
					Ray_Include(&bins[j][Ray_Bin(tri[i].centre[j], start[j], scale[j])], &t);
	}
	for (j = 0; j < 3; j++)
	{
		raybox_t left = {0}, right = {0};
		float suffix[RAY_BINS];
		lo[j] = total.lo[j] - 0.015625f;
		hi[j] = total.hi[j] + 0.015625f;
		if (!scale[j] || n <= 4)
			continue;
		for (i = RAY_BINS-1; i > 0; i--)
		{
			Ray_Include(&right, &bins[j][i]);
			suffix[i] = Ray_Cost(&right);
		}
		for (i = 1; i < RAY_BINS; i++)
		{
			float cost;
			Ray_Include(&left, &bins[j][i-1]);
			cost = Ray_Cost(&left) + suffix[i];
			if (axis < 0 || cost < best)
			{
				best = cost;
				axis = j;
				cut = i;
			}
		}
	}
	if (axis >= 0)
		for (i = 0; i < n; i++)
			if (Ray_Bin(tri[i].centre[axis], start[axis], scale[axis]) < cut)
			{
				raytri_t t = tri[i];
				tri[i] = tri[mid];
				tri[mid++] = t;
			}
	// Bound the recursion even with coincident centres or isolated outliers.
	return mid < (n+15)/16 || n-mid < (n+15)/16 ? n/2 : mid;
}

// Keep boxes contiguous: every intersected node advances exactly two
// texels. hi.w is zero for a branch or 4*firstTriangle + count for a
// leaf. At RAY_LIMIT even the last key is exactly representable in float.
static int Ray_Node(vec4_t *tree, int at, raytri_t *tri, int first, int n)
{
	int next = at + 2;
	float *lo = tree[at], *hi = tree[at+1];
	int mid = Ray_Partition(tri+first, n, lo, hi);
	if (n <= 4)
		hi[3] = 4*first + n;
	else
	{
		hi[3] = 0;
		next = Ray_Node(tree, next, tri, first, mid);
		next = Ray_Node(tree, next, tri, first+mid, n-mid);
	}
	lo[3] = next;
	return next;
}

// Only fetch position and edges while searching. Keep the five UV and
// material texels for each triangle together in a separate shading block.
static int Ray_Pack(vec4_t *tree, raytri_t *tri, int n)
{
	int i, end = Ray_Node(tree, RAY_FIRST, tri, 0, n);
	vec4_t *geometry = tree + end, *material = geometry + n*RAY_GEOMETRY;
	for (i = 0; i < n; i++)
	{
		memcpy(geometry, tri[i].data, RAY_GEOMETRY*sizeof(vec4_t));
		memcpy(material, tri[i].data+RAY_GEOMETRY, (RAY_STRIDE-RAY_GEOMETRY)*sizeof(vec4_t));
		geometry += RAY_GEOMETRY;
		material += RAY_STRIDE-RAY_GEOMETRY;
	}
	return end;
}

static qboolean Ray_Surface(const msurface_t *s)
{
	return s->mesh && s->mesh->numindexes >= 3 && s->mesh->indexes && s->mesh->xyz_array &&
		s->sbatch && s->sbatch->shader && !(s->flags & (SURF_NODRAW | SURF_DRAWTURB | SURF_DRAWALPHA)) &&
		!(s->sbatch->shader->flags & (SHADER_NODRAW | SHADER_BLEND | SHADER_HASREFRACT | SHADER_HASREFLECT));
}

// P2595: use the same mask conventions as vmt/lightmapped. Tile indices
// are shared with albedo; the negative values select an alpha channel.
static float Ray_Material(const shader_t *shader, rayatlas_t *base, vec4_t material, vec4_t terrain)
{
	const texnums_t *maps = shader->defaulttextures;
	const char *args = shader->prog && shader->prog->name ? shader->prog->name : "";
	const char *tint = strstr(args, "#ENVTINT=");
	const char *seam = strstr(args, "#SEAMLESS=");
	float r, g, b;
	// WorldVertexTransition hits below water can be the second base entirely.
	// The blend map uses ordinary UVs even on triplanar materials.
	if (seam)
		terrain[0] = atof(seam+10);
	if (maps && !strncmp(args, "vmt/transition", 14) && !strstr(args, "#NOBLEND"))
	{
		terrain[1] = Ray_Tile(base, maps->upperoverlay);
		if (strstr(args, "#BLENDMOD"))
			terrain[2] = Ray_Tile(base, maps->loweroverlay);
	}
	material[0] = maps ? Ray_Tile(base, maps->bump) : -1;
	material[2] = -1;
	material[3] = strstr(args, "#SSBUMP") != NULL;
	if (!(shader->flags & SHADER_HASREFLECTCUBE))
		return 0;
	if (strstr(args, "#ENVFROMMASK") && maps)
		material[2] = Ray_Tile(base, maps->reflectmask);
	else if (strstr(args, "#ENVFROMBASE"))
		material[2] = -2;
	else if (strstr(args, "#ENVFROMNORM"))
		material[2] = -3;
	// The artist's cubemap scale is a cue, not a physical roughness value.
	if (tint && sscanf(tint, "#ENVTINT=%f,%f,%f", &r, &g, &b) == 3)
		return bound(0, max(r, max(g,b)), 1);
	return 1;
}

static qboolean Ray_Build(const model_t *world)
{
	rayatlas_t base = {0}, lm = {0};
	const msurface_t *surfs = world->surfaces + world->firstmodelsurface;
	const skydome_t *sky = R_StaticSkybox();
	int i, j, k, count = 0, n = 0, end, height, bumped = 0, directional = 0, glossy = 0, masked = 0;
	raytri_t *tris;
	vec4_t *tree;
	for (i = 0; i < world->nummodelsurfaces; i++)
		if (Ray_Surface(&surfs[i]))
		{
			int add = surfs[i].mesh->numindexes / 3;
			if (add > RAY_LIMIT-count)
			{
				Con_Printf("r_raytrace: map exceeds %i static triangles\n", RAY_LIMIT);
				return false;
			}
			count += add;
		}
	if (!count || !scenepp_rescaled || !scenepp_rescaled->prog)
		return false;
	tris = calloc(count, sizeof(*tris));
	if (!tris)
		return false;
	for (i = 0; i < world->nummodelsurfaces; i++)
	{
		const msurface_t *s = &surfs[i];
		const mesh_t *m = s->mesh;
		int tex, light, page;
		vec4_t material = {-1,-1,-1,0}, terrain = {0,-1,-1,0};
		float polish = 0;
		if (!Ray_Surface(s))
			continue;
		// On Source maps SURF_DRAWBACKGROUND means OFFNODE, including ramp faces, not sky.
		if ((s->flags & SURF_DRAWSKY) || (s->sbatch->shader->flags & SHADER_SKY))
			tex = -2; // stop rays rather than reflecting a neighbouring room through the sky
		else
			tex = m->st_array && s->sbatch->shader->defaulttextures ? Ray_Tile(&base, s->sbatch->shader->defaulttextures->base) : -1;
		page = s->sbatch->lightmap[0];
		light = m->lmst_array[0] && page >= 0 && page < numlightmaps && lightmap[page] ? Ray_Tile(&lm, lightmap[page]->lightmap_texture) : -1;
		if (tex >= 0)
		{
			polish = Ray_Material(s->sbatch->shader, &base, material, terrain);
			if (light >= 0 && material[0] >= 0 && lightmap[page]->hasdeluxe && page+1 < numlightmaps && lightmap[page+1])
				material[1] = Ray_Tile(&lm, lightmap[page+1]->lightmap_texture);
			bumped += material[0] >= 0;
			directional += material[1] >= 0;
			glossy += polish > 0;
			masked += material[2] != -1;
		}
		for (j = 0; j <= m->numindexes-3; j += 3)
		{
			raytri_t *t = &tris[n];
			unsigned int blend = 0;
			for (k = 0; k < 3; k++)
			{
				int v = m->indexes[j+k];
				if (v < 0 || v >= m->numvertexes)
					break;
				VectorCopy(m->xyz_array[v], t->data[k]);
				// Three Source alpha bytes fit exactly in one float mantissa.
				if (terrain[1] >= 0)
				{
					float alpha = m->colors4f_array[0] ? m->colors4f_array[0][v][3] : 1;
					blend |= (unsigned int)(bound(0, alpha, 1)*255+0.5f) << (8*k);
				}
				if (tex >= 0)
					memcpy(t->data[3+k], m->st_array[v], sizeof(vec2_t));
				if (light >= 0)
					memcpy(t->data[3+k]+2, m->lmst_array[0][v], sizeof(vec2_t));
			}
			if (k != 3)
				continue;
			for (k = 0; k < 3; k++)
			{
				t->centre[k] = (t->data[0][k]+t->data[1][k]+t->data[2][k])/3;
				t->data[1][k] -= t->data[0][k];
				t->data[2][k] -= t->data[0][k];
			}
			t->data[0][3] = tex;
			t->data[1][3] = light;
			t->data[2][3] = polish;
			memcpy(t->data[6], material, sizeof(material));
			terrain[3] = blend;
			memcpy(t->data[7], terrain, sizeof(terrain));
			n++;
		}
	}
	// At most 2*n-1 nodes of two texels each, plus the packed triangles.
	height = (RAY_FIRST + (4+RAY_STRIDE)*n + RAY_WIDTH-1)/RAY_WIDTH;
	tree = n ? calloc(height * RAY_WIDTH, sizeof(*tree)) : NULL;
	if (!tree)
	{
		free(tris);
		return false;
	}
	for (i = 0; i < 6; i++)
	{
		float *face = rays.camera[6+i/2] + 2*(i%2);
		face[0] = sky ? Ray_Tile(&base, sky->farbox_textures[i]) : -1;
		face[1] = sky && sky->farbox_tscale[i] > 0 ? sky->farbox_tscale[i] : 1;
	}
	end = Ray_Pack(tree, tris, n);
	free(tris);
	rays.uploaded = false;
	height = (end + RAY_STRIDE*n + RAY_WIDTH-1)/RAY_WIDTH;
	rays.tree = R2D_RT_Configure("rt/$raytree", RAY_WIDTH, height, PTI_RGBA32F, RAY_FLAGS);
	if (!TEXLOADED(rays.tree) || rays.tree->format != PTI_RGBA32F)
	{
		free(tree);
		return false;
	}
	GL_MTBind(0, GL_TEXTURE_2D, rays.tree);
	qglTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, RAY_WIDTH, height, GL_RGBA, GL_FLOAT, tree);
	free(tree);
	if (!Ray_Atlas(&base, "rt/$raybase", 512, &rays.base) || !Ray_Atlas(&lm, "rt/$raylight", 2048, &rays.light))
		return false;
	rays.camera[5][0] = base.side;
	rays.camera[5][1] = lm.side;
	rays.camera[5][2] = end;
	rays.camera[30][3] = end + RAY_GEOMETRY*n; // xyz is the sun direction
	Con_Printf("r_raytrace: %i static triangles, %i texture tiles, %i lightmap pages\n", n, base.count, lm.count);
	Con_Printf("r_raytrace: %i bumped, %i directional, %i reflective, %i masked faces, %i local lights\n", bumped, directional, glossy, masked, (int)rays.camera[11][3]);
	return true;
}

static void Ray_Release(void)
{
	Ray_HistoryRelease();
	GLBE_FBO_Destroy(&rays.fbo);
	if (rays.tree) Image_UnloadTexture(rays.tree);
	if (rays.base) Image_UnloadTexture(rays.base);
	if (rays.light) Image_UnloadTexture(rays.light);
	if (rays.view) Image_UnloadTexture(rays.view);
	if (rays.lighting) Image_UnloadTexture(rays.lighting);
	rays.tree = rays.base = rays.light = rays.view = rays.lighting = NULL;
	rays.world = NULL;
	rays.ready = false;
}

static qboolean Ray_Enabled(void)
{
	return r_raytrace.ival > 0 && (r_raytrace_strength.value > 0 || r_raytrace_gi.value > 0 || r_raytrace_volume.value > 0);
}

// The first view populates the static atlases after the world's lightmaps
// have been uploaded. Until then, and on a failed build, use ordinary VMTs.
const char *GLR_MaterialRayLibrary(void)
{
	return rays.capture && rays.captured ? rays.library : NULL;
}

// Updating a texture still being sampled by the world pass can serialise
// the GPU. Usually the material draw and the postprocess have exactly the
// same header. Compare the data, not just frame numbers: HDR can change
// between the two, and building a new tree overwrites its header.
static void Ray_UploadCamera(void)
{
	if (rays.uploaded && !memcmp(rays.lastcamera, rays.camera, sizeof(rays.camera)))
		return;
	GL_MTBind(0, GL_TEXTURE_2D, rays.tree);
	qglTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, countof(rays.camera), 1, GL_RGBA, GL_FLOAT, rays.camera);
	memcpy(rays.lastcamera, rays.camera, sizeof(rays.camera));
	rays.uploaded = true;
}

static void Ray_BindMaterials(void)
{
	program_t *prog = rays.shader ? rays.shader->prog : NULL;
	rays.library = NULL;
	if (!rays.ready || !rays.materialunits || rays.world != cl.worldmodel || rays.serial != r_map_serial ||
		!TEXLOADED(rays.tree) || !TEXLOADED(rays.base) || !TEXLOADED(rays.light) ||
		!prog || !prog->shadertext || rays.camera[4][1] <= 0)
		return;
	rays.library = strstr(prog->shadertext, "#ifdef FTE_MATERIAL_RAYS");
	if (!rays.library)
		return;
	// The VMT environment path applies this exposure itself. Keep it
	// alongside the last completed HDR scale for the material hit decoder.
	rays.camera[29][3] = r_autoexposure_sky.value > 0 ? r_autoexposure_sky.value : 1;
	Ray_HistoryBegin();
	Ray_UploadCamera();
	// These combined units aren't material pass indices. Do not index the
	// lazy-bind cache with them.
	GL_SelectTexture(SHADER_TMU_MAX);
	qglBindTexture(GL_TEXTURE_2D, rays.tree->num);
	GL_SelectTexture(SHADER_TMU_MAX+1);
	qglBindTexture(GL_TEXTURE_2D, rays.base->num);
	GL_SelectTexture(SHADER_TMU_MAX+2);
	qglBindTexture(GL_TEXTURE_2D, rays.light->num);
	GL_SelectTexture(0);
}

// The strongest spots at a moving point can change discontinuously.
// For scattering, blend the spots of fixed probes on a tetrahedral grid
// instead. Shared vertices agree at cell boundaries, without frame history.
static int Ray_VolumeLights(const vec3_t origin, int count)
{
	vec3_t corner, fraction;
	int order[3] = {0,1,2};
	int i, j, vertex;
	for (i = 0; i < 3; i++)
	{
		corner[i] = floor(origin[i]/192.0)*192.0;
		fraction[i] = (origin[i]-corner[i])/192.0;
		for (j = i; j > 0 && fraction[order[j]] > fraction[order[j-1]]; j--)
		{
			int swap = order[j];
			order[j] = order[j-1];
			order[j-1] = swap;
		}
	}
	for (vertex = 0; vertex <= 3; vertex++)
	{
		vec4_t lights[SRCLIGHT_VEC4S];
		float weight = (vertex ? fraction[order[vertex-1]] : 1) - (vertex < 3 ? fraction[order[vertex]] : 0);
		int n;
		if (vertex)
			corner[order[vertex-1]] += 192;
		if (weight <= 0 || !cl.worldmodel->LightPointSource(cl.worldmodel, corner, true, (float *)lights))
			continue;
		n = bound(0, (int)lights[0][3]-1, min(4,SRCLIGHT_MAX));
		for (i = 0; i < n; i++)
		{
			const void *src = lights+6+4*i;
			// Bare point lights are invisible bake helpers on many Source maps.
			// Their diffuse contribution comes through the lit world, not halos.
			if (lights[6+4*i][3] != 1)
				continue;
			for (j = 0; j < count; j++)
				if (!memcmp(src, rays.camera+31+5*j, 4*sizeof(vec4_t)))
					break;
			if (j == count)
			{
				if (count == 32)
					continue;
				memcpy(rays.camera+31+5*j, src, 4*sizeof(vec4_t));
				rays.camera[35+5*j][0] = 0;
				count++;
			}
			rays.camera[35+5*j][0] += weight;
		}
	}
	return count;
}

static void Ray_Camera(void)
{
	const float *p = r_refdef.m_projection_std;
	if (!p[0] || !p[5] || p[11] != -1)
		return;
	VectorCopy(r_origin, rays.camera[0]);
	rays.camera[0][3] = R_ViewmodelDepthLimit(r_refdef.m_projection_view);
	VectorScale(vright, 1/p[0], rays.camera[1]);
	VectorScale(vup, 1/p[5], rays.camera[2]);
	VectorCopy(vpn, rays.camera[3]);
	rays.camera[1][3] = p[8];
	rays.camera[2][3] = p[9];
	rays.camera[3][3] = p[10];
	rays.camera[4][0] = p[14];
	rays.camera[4][1] = bound(0, r_raytrace_strength.value, 1);
	rays.camera[4][2] = bound(1, r_raytrace.ival, 2);
	// Capture the actual blended world fog, not the map's startup entity or
	// the 2D view. Modes: 0 off, 1/2 exponential, 3 linear, 4 Source linear.
	R_ExposedFogColour(rays.camera[9]);
	rays.camera[9][3] = r_refdef.globalfog.alpha;
	rays.camera[10][0] = r_refdef.globalfog.depthbias;
	rays.camera[10][1] = r_refdef.globalfog.density;
	rays.camera[10][2] = !r_refdef.globalfog.density ? 0 : r_fog_linear.ival ? (r_fog_source.ival ? 4 : 3) : (r_fog_exp2.ival ? 2 : 1);
	rays.camera[10][3] = r_fog_radial.ival > 0;
	rays.camera[5][3] = bound(0, r_raytrace_grade.value, 1);
	rays.camera[11][0] = r_raytrace_bump.ival != 0;
	rays.camera[11][1] = bound(0, r_raytrace_contact.value, 1);
	rays.camera[11][2] = bound(0, r_raytrace_lamps.value, 2);
	rays.camera[28][0] = bound(0, r_raytrace_gi.value, 2);
	rays.camera[28][1] = bound(0, r_raytrace_volume.value, 2);
	rays.camera[28][2] = bound(4, r_raytrace_samples.ival, 32);
	rays.camera[11][3] = 0;
	if (rays.camera[11][2] > 0 && cl.worldmodel->LightPointSource)
	{
		vec4_t lights[SRCLIGHT_VEC4S];
		if (cl.worldmodel->LightPointSource(cl.worldmodel, r_origin, true, (float*)lights))
		{
			int count = bound(0, (int)lights[0][3]-1, min(4,SRCLIGHT_MAX));
			rays.camera[11][3] = count;
			memcpy(rays.camera+12, lights+6, count*4*sizeof(vec4_t));
		}
	}
	rays.camera[28][3] = 0;
	if (rays.camera[28][1] > 0)
	{
		if (cl.worldmodel->LightPointSource)
		{
			vec3_t sample;
			int count;
			VectorMA(r_origin, 96, vpn, sample);
			count = Ray_VolumeLights(sample, 0);
			VectorMA(r_origin, 640, vpn, sample);
			rays.camera[28][3] = Ray_VolumeLights(sample, count);
		}
#ifdef RTLIGHTS
		{
			extern cvar_t r_shadows_sunlm, r_shadows_sundir;
			VectorCopy(r_shadows_sunlm.vec4, rays.camera[29]);
			VectorNegate(r_shadows_sundir.vec4, rays.camera[30]);
		}
#endif
	}
	Ray_BindMaterials();
	rays.captured = true;
}

// Same camera and depth for both passes. No current render target is also
// sampled; restore FBO and viewport on failure before trying the old pass.
static qboolean Ray_Draw(shader_t *shader, texid_t out, texid_t scene, texid_t depth)
{
	int oldfbo;
	qboolean ok;
	GLBE_FBO_Sources(scene, depth);
	oldfbo = GLBE_FBO_Update(&rays.fbo, 0, &out, 1, r_nulltex, out->width, out->height, 0);
	ok = qglCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT;
	if (ok)
	{
		qglViewport(0, 0, out->width, out->height);
		R2D_ScalePic(0, 0, vid.fbvwidth, vid.fbvheight, shader);
		if (R2D_Flush)
			R2D_Flush();
	}
	GLBE_FBO_Pop(oldfbo);
	GL_ViewportUpdate();
	return ok;
}

static shader_t *Ray_Shader(const char *name, const char *variant, qboolean lighting)
{
	return R_RegisterShader(name, SUF_NONE, va(
		"{\nprogram ftesurf_raytrace%s\naffine\n"
		"{\nmap $sourcecolour\nnodepthtest\n}\n"
		"{\nmap $sourcedepth\n}\n"
		"{\nmap $rt:rt/$raytree\n}\n"
		"{\nmap $rt:rt/$raybase\n}\n"
		"{\nmap $rt:rt/$raylight\n}\n%s}\n", variant,
		lighting ? "{\nmap $rt:rt/$raytransport\n}\n" : ""));
}

static qboolean Ray_Transport(texid_t scene, texid_t depth)
{
	int w = (scene->width+2)/3, h = (scene->height+2)/3;
	if (!sh_config.texfmt[PTI_RGBA16F])
		return false;
	// Two side-by-side fields. Diffuse irradiance needs the full-res receiver
	// albedo; in-scattered light must not be tinted by that surface.
	rays.lighting = R2D_RT_Configure("rt/$raytransport", 2*w, h, PTI_RGBA16F, RAY_FLAGS);
	if (!TEXLOADED(rays.lighting) || rays.lighting->format != PTI_RGBA16F)
		return false;
	if (!rays.transport)
	{
		rays.transport = Ray_Shader("fte_raytransport", "#TRACEGI", false);
		Con_Printf("r_raytrace: lighting %ix%i, GI %.2f, volume %.2f, %i samples, %i spotlights, sun %s\n",
			w, h, rays.camera[28][0], rays.camera[28][1], (int)rays.camera[28][2], (int)rays.camera[28][3],
			DotProduct(rays.camera[29], rays.camera[29]) > 0 ? "on" : "off");
	}
	if (!rays.compose)
		rays.compose = Ray_Shader("fte_raycompose", "#COMPOSITEGI", true);
	if (!rays.transport || !rays.transport->prog || rays.transport->numpasses != 5 ||
		!rays.compose || !rays.compose->prog || rays.compose->numpasses != 6)
		return false;
	return Ray_Draw(rays.transport, rays.lighting, scene, depth);
}

static texid_t Ray_Pass(texid_t scene, texid_t depth, unsigned int flags)
{
	texid_t out;
	shader_t *shader;
	if (!rays.captured || !TEXVALID(scene) || !TEXVALID(depth))
		return scene;
	if (R2D_Flush)
		R2D_Flush();
	if (rays.world != cl.worldmodel || rays.serial != r_map_serial ||
		(rays.ready && (!TEXLOADED(rays.tree) || !TEXLOADED(rays.base) || !TEXLOADED(rays.light))))
	{
		GLint units = 0;
		qglGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS_ARB, &units);
		rays.materialunits = units >= SHADER_TMU_MAX+3;
		if (!rays.materialunits)
			Con_Printf(CON_WARNING "r_raytrace: insufficient texture units, keeping material reflections\n");
		rays.world = cl.worldmodel;
		rays.serial = r_map_serial;
		Ray_HistoryRelease();
		rays.ready = Ray_Build(cl.worldmodel);
		if (!rays.ready)
			Con_Printf(CON_WARNING "r_raytrace: no reflection scene; keeping the normal view\n");
	}
	if (!rays.ready)
		return scene;
	shader = NULL;
	// R_UpdateHDR runs during the world draw, after the camera was set up.
	rays.camera[4][3] = (cl.worldmodel->engineflags & MDLF_NEEDOVERBRIGHT) ? 1 << bound(0, gl_overbright.ival, 2) : 1;
	if (r_refdef.hdr_value > 0)
		rays.camera[4][3] *= r_refdef.hdr_value;
	if (!rays.shader)
		rays.shader = Ray_Shader("fte_raytrace", "", false);
	// No second specular coat on the resolved image. Only lighting and
	// grading still need a postprocess; plain reflections finish in the VMT.
	if (rays.camera[28][0] <= 0 && rays.camera[28][1] <= 0 && rays.camera[5][3] <= 0 &&
		(rays.camera[4][1] <= 0 || (rays.camera[11][1] <= 0 && rays.camera[11][3] <= 0)))
		return scene;
	Ray_UploadCamera();
	if (rays.camera[28][0] > 0 || rays.camera[28][1] > 0)
	{
		if (Ray_Transport(scene, depth))
			shader = rays.compose;
		else if (!rays.lightingwarned)
		{
			rays.lightingwarned = true;
			Con_Printf(CON_WARNING "r_raytrace: transport unavailable; using reflections only\n");
		}
	}
	if (!shader)
	{
		shader = rays.shader;
		if (!shader || !shader->prog || shader->numpasses != 5 || rays.camera[4][1] <= 0)
			return scene;
	}
	rays.view = out = R2D_RT_Configure("rt/$rayview", scene->width, scene->height, scene->format, flags);
	return TEXLOADED(out) && Ray_Draw(shader, out, scene, depth) ? out : scene;
}
