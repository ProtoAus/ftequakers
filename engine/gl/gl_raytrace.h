/* FTESurf Patch 2589: local movie reflections. Included by gl_rmain.c.
 * Build from the render meshes, not collision brushes or the current PVS.
 * A flat, threaded BVH fits in an ordinary float texture. Only its first six
 * texels change with the camera. The two atlases snapshot loaded materials
 * and the first baked light style; no readback or material binds per ray. */
extern cvar_t r_raytrace, r_raytrace_strength, gl_overbright;

#define RAY_WIDTH 2048
#define RAY_LIMIT 524288
#define RAY_HEADER 9 // camera, settings and three pairs of skybox faces
#define RAY_FLAGS ((RT_IMAGEFLAGS & ~IF_LINEAR) | IF_NEAREST | IF_NOSRGB)

typedef struct
{
	vec3_t centre;
	vec4_t data[6]; // position and two edges (w: base tile, light tile, reflective), then three pairs of UVs
} raytri_t;

typedef struct
{
	texid_t images[1024];
	int count, side;
} rayatlas_t;

static struct
{
	fbostate_t fbo;
	shader_t *shader;
	texid_t tree, base, light, view;
	quint64_t serial, frame;
	const model_t *world;
	qboolean capture, captured, ready;
	vec4_t camera[6];
} rays;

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

// Preorder: a box miss jumps over the whole subtree. A leaf fits four triangles.
// Split near the middle of the widest axis. Bound recursion even for coincident centres.
static int Ray_Node(vec4_t *tree, int at, raytri_t *tri, int n)
{
	int i, j, mid = 0, axis = 0, next = at + 2;
	float split;
	float *lo = tree[at], *hi = tree[at+1];
	VectorCopy(tri->data[0], lo);
	VectorCopy(lo, hi);
	for (i = 0; i < n; i++)
		for (j = 0; j < 3; j++)
		{
			float p = tri[i].data[0][j], a = tri[i].data[1][j], b = tri[i].data[2][j];
			lo[j] = min(lo[j], p + min(0, min(a,b)));
			hi[j] = max(hi[j], p + max(0, max(a,b)));
		}
	for (j = 0; j < 3; j++)
	{
		lo[j] -= 0.015625f;
		hi[j] += 0.015625f;
		if (hi[j]-lo[j] > hi[axis]-lo[axis])
			axis = j;
	}
	if (n <= 4)
	{
		hi[3] = n;
		for (i = 0; i < n; i++, next += 6)
			memcpy(tree + next, tri[i].data, sizeof(tri[i].data));
	}
	else
	{
		hi[3] = 0;
		split = (lo[axis]+hi[axis]) * 0.5f;
		for (i = 0; i < n; i++)
			if (tri[i].centre[axis] < split)
			{
				raytri_t t = tri[i];
				tri[i] = tri[mid];
				tri[mid++] = t;
			}
		if (mid < (n+7)/8 || n-mid < (n+7)/8)
			mid = n/2;
		next = Ray_Node(tree, next, tri, mid);
		next = Ray_Node(tree, next, tri + mid, n-mid);
	}
	lo[3] = next;
	return next;
}

static qboolean Ray_Surface(const msurface_t *s)
{
	return s->mesh && s->mesh->numindexes >= 3 && s->mesh->indexes && s->mesh->xyz_array &&
		s->sbatch && s->sbatch->shader && !(s->flags & (SURF_NODRAW | SURF_DRAWTURB | SURF_DRAWALPHA)) &&
		!(s->sbatch->shader->flags & (SHADER_NODRAW | SHADER_BLEND | SHADER_HASREFRACT | SHADER_HASREFLECT));
}

static qboolean Ray_Build(const model_t *world)
{
	rayatlas_t base = {0}, lm = {0};
	const msurface_t *surfs = world->surfaces + world->firstmodelsurface;
	const skydome_t *sky = R_StaticSkybox();
	int i, j, k, count = 0, n = 0, end, height;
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
		if (!Ray_Surface(s))
			continue;
		// On Source maps SURF_DRAWBACKGROUND means OFFNODE, including ramp faces, not sky.
		if ((s->flags & SURF_DRAWSKY) || (s->sbatch->shader->flags & SHADER_SKY))
			tex = -2; // stop rays rather than reflecting a neighbouring room through the sky
		else
			tex = m->st_array && s->sbatch->shader->defaulttextures ? Ray_Tile(&base, s->sbatch->shader->defaulttextures->base) : -1;
		page = s->sbatch->lightmap[0];
		light = m->lmst_array[0] && page >= 0 && page < numlightmaps && lightmap[page] ? Ray_Tile(&lm, lightmap[page]->lightmap_texture) : -1;
		for (j = 0; j <= m->numindexes-3; j += 3)
		{
			raytri_t *t = &tris[n];
			for (k = 0; k < 3; k++)
			{
				int v = m->indexes[j+k];
				if (v < 0 || v >= m->numvertexes)
					break;
				VectorCopy(m->xyz_array[v], t->data[k]);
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
			t->data[2][3] = (s->sbatch->shader->flags & SHADER_HASREFLECTCUBE) ? 1 : 0;
			n++;
		}
	}
	// At most 2*n-1 nodes of two texels each, plus six texels per triangle.
	height = (RAY_HEADER + 10*n + RAY_WIDTH-1)/RAY_WIDTH;
	tree = n ? calloc(height * RAY_WIDTH, sizeof(*tree)) : NULL;
	if (!tree)
	{
		free(tris);
		return false;
	}
	for (i = 0; i < 6; i++)
	{
		float *face = tree[6+i/2] + 2*(i%2);
		face[0] = sky ? Ray_Tile(&base, sky->farbox_textures[i]) : -1;
		face[1] = sky && sky->farbox_tscale[i] > 0 ? sky->farbox_tscale[i] : 1;
	}
	end = Ray_Node(tree, RAY_HEADER, tris, n);
	free(tris);
	height = (end + RAY_WIDTH-1)/RAY_WIDTH;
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
	Con_Printf("r_raytrace: %i static triangles, %i texture tiles, %i lightmap pages\n", n, base.count, lm.count);
	return true;
}

static void Ray_Release(void)
{
	GLBE_FBO_Destroy(&rays.fbo);
	if (rays.tree) Image_UnloadTexture(rays.tree);
	if (rays.base) Image_UnloadTexture(rays.base);
	if (rays.light) Image_UnloadTexture(rays.light);
	if (rays.view) Image_UnloadTexture(rays.view);
	rays.tree = rays.base = rays.light = rays.view = NULL;
	rays.world = NULL;
	rays.ready = false;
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
	rays.captured = true;
}

static texid_t Ray_Pass(texid_t scene, texid_t depth, unsigned int flags)
{
	texid_t out;
	int oldfbo;
	if (!rays.captured || !TEXVALID(scene) || !TEXVALID(depth))
		return scene;
	if (R2D_Flush)
		R2D_Flush();
	if (rays.world != cl.worldmodel || rays.serial != r_map_serial ||
		(rays.ready && (!TEXLOADED(rays.tree) || !TEXLOADED(rays.base) || !TEXLOADED(rays.light))))
	{
		rays.world = cl.worldmodel;
		rays.serial = r_map_serial;
		rays.ready = Ray_Build(cl.worldmodel);
		if (!rays.ready)
			Con_Printf(CON_WARNING "r_raytrace: no reflection scene; keeping the normal view\n");
	}
	if (!rays.ready)
		return scene;
	if (!rays.shader)
		rays.shader = R_RegisterShader("fte_raytrace", SUF_NONE,
			"{\nprogram ftesurf_raytrace\naffine\n"
			"{\nmap $sourcecolour\nnodepthtest\n}\n"
			"{\nmap $sourcedepth\n}\n"
			"{\nmap $rt:rt/$raytree\n}\n"
			"{\nmap $rt:rt/$raybase\n}\n"
			"{\nmap $rt:rt/$raylight\n}\n}\n");
	if (!rays.shader || !rays.shader->prog || rays.shader->numpasses != 5)
		return scene;
	// R_UpdateHDR runs during the world draw, after the camera was set up.
	rays.camera[4][3] = (cl.worldmodel->engineflags & MDLF_NEEDOVERBRIGHT) ? 1 << bound(0, gl_overbright.ival, 2) : 1;
	if (r_refdef.hdr_value > 0)
		rays.camera[4][3] *= r_refdef.hdr_value;
	GL_MTBind(0, GL_TEXTURE_2D, rays.tree);
	qglTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, countof(rays.camera), 1, GL_RGBA, GL_FLOAT, rays.camera);
	rays.view = out = R2D_RT_Configure("rt/$rayview", scene->width, scene->height, scene->format, flags);
	if (!TEXLOADED(out))
		return scene;
	GLBE_FBO_Sources(scene, depth);
	oldfbo = GLBE_FBO_Update(&rays.fbo, 0, &out, 1, r_nulltex, scene->width, scene->height, 0);
	if (qglCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT)
	{
		qglViewport(0, 0, scene->width, scene->height);
		R2D_ScalePic(0, 0, vid.fbvwidth, vid.fbvheight, rays.shader);
		if (R2D_Flush)
			R2D_Flush();
	}
	else
		out = scene;
	GLBE_FBO_Pop(oldfbo);
	GL_ViewportUpdate();
	return out;
}
