// Included by r_surf.c only.
/*
FTESurf Patch 2856: every see-through thing in one back-to-front order.

The renderers drew see-through things a bucket at a time: the world's BLEND faces, then entities' and script polygons'
BLEND, then ADDITIVE, then Refract glass. Whatever sat in a later bucket covered what was in front of it: surf_gigapede's
far red glass over the near wall, zone lines over glass, the glass over the player's trail. Inside the first bucket
P2307's walk order puts intersecting and leaf-sharing faces in either order, and OpenGL's pairwise repair of it gives up
on a cycle, so surf_kitsune's grids swapped as the camera moved.

Here a map's see-through faces (the world's, and brush entities' that sit where the entity lump put them) go once into a
BSP tree of their own, split where one crosses another's plane. Read far side, node, near side from any eye, a BSP tree is
exactly back to front: no distances, no comparisons between faces, nothing that can fail for one view and not the next. A
view marks the visible faces' nodes and reads only those. Everything that moves (script polygons, models, moving brushes)
is dropped down the marked nodes into the gap it is in, cut where it spans one. Refract glass takes a fresh screen copy
only when something drawn since the last one is behind it on screen, the largest panes first (r_blendtree_copies).
*/
#ifdef __SSE__
#include <xmmintrin.h>
#endif
#define BT_ON		0.1f	//closer to a plane than this is on it
#define BT_NEST		(R_MAX_RECURSE+2)
#define BT_MAXPOLY	64
#define BT_SOUPMAX	4096	//a moving batch with more primitives than this is not cut: it goes last, as it did
#define BT_LOOKBACK	24		//how far back a group may be joined
#define BT_TESTS	60000	//exact overlap tests a view; past them, bounding boxes decide
#define BT_CUTS		6000	//triangles of moving things cut a view; past them, the larger side has all of one

//attributes of a vertex being cut: xyz st lm[] colour[] normal s t
#define BTA_ST		3
#define BTA_LM		(BTA_ST+2)
#define BTA_COL		(BTA_LM+2*MAXRLIGHTMAPS)
#define BTA_NORM	(BTA_COL+4*MAXRLIGHTMAPS)
#define BTA_COUNT	(BTA_NORM+9)

extern unsigned int r_batchgeneration;	//gl_model.c

static cvar_t r_blendtree = CVARFD("r_blendtree", "1", CVAR_ARCHIVE, "Draws glass, see-through walls, zones, trails and effects in one correct back-to-front order, from any angle. 1 on, 0 the old order. Needs r_blendsort 1.");
static cvar_t r_blendtree_merge = CVARD("r_blendtree_merge", "1", "Debug: r_blendtree joins draws of one material when nothing between them overlaps. 0 off, 1 glass and moving things, 2 everything.");
static cvar_t r_blendtree_copies = CVARFD("r_blendtree_copies", "12", CVAR_ARCHIVE, "How many panes of bending glass a view may show other glass behind them, the largest on screen first. The rest bend what the pane before them saw. Each costs a little of the graphics card. 0: all.");
static cvar_t r_blendtree_models = CVARD("r_blendtree_models", "1", "Debug: r_blendtree knows how much of the screen a see-through model covers, so glass before and behind it copies only that part. 0: all of the screen.");
static cvar_t r_blendtree_sheets = CVARD("r_blendtree_sheets", "1", "Debug: r_blendtree knows how much of the screen glass and water that are not flat cover, and parts of one sheet share a screen copy. 0: each takes one of the whole screen.");
static cvar_t r_blendtree_solids = CVARD("r_blendtree_solids", "1", "Debug: r_blendtree knows which faces belong to one piece of glass, and they share a screen copy: glass bends what is behind it once, not again at its far side. 0: a face bends what the one behind it already bent.");
static cvar_t r_blendtree_check = CVARD("r_blendtree_check", "0", "Debug: r_blendtree looks at every pair of flat see-through things that overlap on screen and counts those drawn in the wrong order (r_blendtree_info), except moving ones among themselves. Slow.");
static cvar_t r_blendtree_things = CVARD("r_blendtree_things", "1", "Debug: r_blendtree also places moving things (models, zones, trails). 0 draws them after the map's see-through faces.");

typedef struct
{
	vec3_t	normal;
	float	dist;
	int		child[2];	//front, back; -1: nothing there
	int		parent;
	int		first, count;	//its faces: pieces[first..]
	unsigned int stamp;	//the view it is part of; the rest is that view's
	struct btcell_s *cells;	//moving things, on a side without a marked child
	qbyte	kids;		//1: the front child is marked, 2: the back
	qbyte	own;		//a face of its own is
} btnode_t;
typedef struct
{	//a piece in the view being ordered
	batch_t	*from;	//the batch that shows it
	unsigned int stamp;
	int		node;
} btmark_t;
typedef struct
{
	mesh_t	*mesh;		//in the tree's own buffers
	vec3_t	*world;		//its corners
	int		node, source;
	vec3_t	mid;		//a sphere round it
	float	radius;
	qboolean whole;	//not flat: see btpoly_t
	int		sheet;	//glass that is not flat and shares edges with more of its material: all of it has one number. 0: none
	int		solid, plane;	//flat glass: the piece of glass it is a side of, and the plane it is in with this side out. 0: not known
	qboolean away;	//it faces the back of its node's plane
} btpiece_t;
typedef struct
{
	const vecV_t *key;	//the face's vertices: what a world batch and an entity's batch both point to
	int		source, firstpiece, numpieces;	//in facepieces
	const msurface_t *surf;	//NULL: not one of the map's own
	const mesh_t *mesh;
} btface_t;
typedef struct
{	//one batch of the world or of a brush model
	batch_t	*batch;
	model_t	*model;		//NULL: the world
	vec3_t	origin;
	batch_t	tree;		//what the vertex buffer was made from
	int		firstface, numfaces;
	unsigned int stamp;
} btsource_t;
static struct
{
	model_t	*model;
	quint64_t serial;
	unsigned int gen, clears, signature, stamp;
	double	nextbuild;
	qboolean failed;
	qboolean empty;	//as there is nothing to order
	zonegroup_t mem;
	vbo_t	*vbos;
	btnode_t *nodes; int numnodes, root;
	btpiece_t *pieces; int numpieces;
	btmark_t *marks;	//a piece each
	int		*facepieces;
	btface_t *faces; int numfaces;
	btsource_t *sources; int numsources;
	int		*hash; unsigned int hashmask;
	struct btside_s {int plane; struct btside_s *next;} **solids; int numsolids, numplanes;	//Patch 3032: the planes each piece of glass has a side in
	unsigned int *solidskip, *planeskip, *sideskip, skip;	//BT_JoinStart
	int		splits, depth;
	double	buildtime;
} bt;
static struct
{
	unsigned int views, pieces, things, prims, cutthings, groups, copies, parts, tests, draws, pairs, wrong;
	double time;
	float worst;
} btstats;

static unsigned int BT_Hash(const void *p)
{
	unsigned long long x = (quintptr_t)p >> 4;
	x *= 0x9e3779b97f4a7c15ull;
	return (unsigned int)(x >> 32);
}
static int BT_FindFace(const vecV_t *key)
{
	unsigned int h = BT_Hash(key) & bt.hashmask;
	int f;
	for (; (f = bt.hash[h]) >= 0; h = (h + 1) & bt.hashmask)
		if (bt.faces[f].key == key)
			return f;
	return -1;
}

static void BT_Flush(void)
{
	vbo_t *vbo;
	while ((vbo = bt.vbos))
	{
		bt.vbos = vbo->next;
		if (BE_ClearVBO)
			BE_ClearVBO(vbo, false);
	}
	ZG_FreeGroup(&bt.mem);
	memset(&bt, 0, sizeof(bt));
}

/*
===============
building
===============
*/
typedef struct
{
	int		face, numverts;
	qboolean whole, cut;	//whole: not a flat convex polygon, sorted by its centre and never cut
	float	*v;				//BTA_COUNT each
	vec3_t	normal, mid;
	float	dist, radius;
} btpoly_t;
typedef struct
{
	zonegroup_t mem;
	btpoly_t *polys; int numpolys, maxpolys, limit;
	int		maxnodes, maxpieces;
	int		*piecepoly;		//the polygon each piece came from
	msurface_t **surfs; int numsurfs;	//the world's see-through surfaces, by batch
	int		maxfaces;
	qboolean fail;
} btbuild_t;

static int BT_PolyIndex(btbuild_t *c)
{
	if (c->numpolys == c->maxpolys)
	{
		c->maxpolys = c->maxpolys ? c->maxpolys * 2 : 1024;
		c->polys = BZ_Realloc(c->polys, sizeof(*c->polys) * c->maxpolys);
	}
	memset(&c->polys[c->numpolys], 0, sizeof(*c->polys));
	return c->numpolys++;
}

static void BT_PolyBounds(btpoly_t *p)
{
	vec3_t mins, maxs, d;
	int i;
	ClearBounds(mins, maxs);
	for (i = 0; i < p->numverts; i++)
		AddPointToBounds(p->v + i*BTA_COUNT, mins, maxs);
	VectorInterpolate(mins, 0.5, maxs, p->mid);
	VectorSubtract(maxs, p->mid, d);
	p->radius = VectorLength(d) + 0.01f;
}

//0 front, 1 back, 2 on, 3 both
static int BT_PolySide(const btpoly_t *p, const vec3_t n, float dist)
{
	float d = DotProduct(p->mid, n) - dist, lo, hi;
	int i;
	if (p->whole)
		return d < 0;
	if (d > p->radius)
		return 0;
	if (d < -p->radius)
		return 1;
	lo = hi = 0;
	for (i = 0; i < p->numverts; i++)
	{
		d = DotProduct(p->v + i*BTA_COUNT, n) - dist;
		lo = min(lo, d);
		hi = max(hi, d);
	}
	if (lo >= -BT_ON)
		return (hi <= BT_ON) ? 2 : 0;
	return (hi <= BT_ON) ? 1 : 3;
}

static void BT_PolySplit(btbuild_t *c, int index, const vec3_t n, float dist, int out[2])
{
	btpoly_t *p, *q;
	float *buf[2], *a, *b, *o, da, db, f;
	int count[2] = {0, 0}, i, k, s;
	p = &c->polys[index];
	for (s = 0; s < 2; s++)
		buf[s] = ZG_Malloc(&c->mem, sizeof(float) * BTA_COUNT * (p->numverts + 2));
	for (i = 0; i < p->numverts; i++)
	{
		a = p->v + i*BTA_COUNT;
		b = p->v + ((i+1) % p->numverts)*BTA_COUNT;
		da = DotProduct(a, n) - dist;
		db = DotProduct(b, n) - dist;
		for (s = 0; s < 2; s++)
			if ((s ? -da : da) >= -BT_ON && count[s] < p->numverts + 2)
				memcpy(buf[s] + BTA_COUNT*count[s]++, a, sizeof(float) * BTA_COUNT);
		if ((da > BT_ON && db < -BT_ON) || (da < -BT_ON && db > BT_ON))
		{
			f = da / (da - db);
			for (s = 0; s < 2; s++)
				if (count[s] < p->numverts + 2)
					for (o = buf[s] + BTA_COUNT*count[s]++, k = 0; k < BTA_COUNT; k++)
						o[k] = a[k] + (b[k] - a[k]) * f;
		}
	}
	for (s = 0; s < 2; s++)
	{
		if (count[s] < 3)
		{
			out[s] = -1;
			continue;
		}
		out[s] = BT_PolyIndex(c);
		p = &c->polys[index];
		q = &c->polys[out[s]];
		*q = *p;
		q->v = buf[s];
		q->numverts = count[s];
		q->cut = true;
		BT_PolyBounds(q);
	}
	if (out[0] < 0 && out[1] < 0)
		out[0] = index;
	else if (out[0] < 0 || out[1] < 0)	//a sliver: whole, on the side with the area
		out[out[0] < 0] = index;
}

static int BT_NewNode(btbuild_t *c, int parent)
{
	btnode_t *n;
	if (bt.numnodes == c->maxnodes)
	{
		c->maxnodes = c->maxnodes ? c->maxnodes * 2 : 1024;
		bt.nodes = BZ_Realloc(bt.nodes, sizeof(*bt.nodes) * c->maxnodes);
	}
	n = &bt.nodes[bt.numnodes];
	memset(n, 0, sizeof(*n));
	n->child[0] = n->child[1] = -1;
	n->parent = parent;
	n->normal[0] = 1;
	return bt.numnodes++;
}

typedef struct {float lo, hi;} btspan_t;
static int BT_SpanCompare(const void *a, const void *b)
{
	const btspan_t *x = a, *y = b;
	return (x->lo > y->lo) - (x->lo < y->lo);
}

//what cutting the list with this plane costs: a cut is worth six places of balance. FLT_MAX: it divides nothing
static float BT_PlaneCost(btbuild_t *c, const int *list, int n, const vec3_t normal, float dist, float best)
{
	int side[4] = {0, 0, 0, 0}, i;
	for (i = 0; i < n; i++)
	{
		side[BT_PolySide(&c->polys[list[i]], normal, dist)]++;
		if (side[3]*6.0f > best)
			return FLT_MAX;
	}
	if (!side[2] && (side[0] == n || side[1] == n))
		return FLT_MAX;
	return side[3]*6.0f + abs(side[0] - side[1]);
}

static int BT_Build(btbuild_t *c, int *list, int n, int parent, int depth)
{
	btspan_t *spans;
	vec3_t normal, bestn = {1, 0, 0};
	float best = FLT_MAX, bestd, cost, hi, gap = 0;
	int node, i, j, k, s, a, step, count[2] = {0, 0}, *side[2], out[2], flat = 0;

	if (n <= 0 || c->fail)
		return -1;
	if (depth > 1000 || c->numpolys > c->limit)
	{
		c->fail = true;
		return -1;
	}
	bestd = c->polys[list[0]].mid[0];
	bt.depth = max(bt.depth, depth);
	for (i = 0; i < n; i++)
		flat += !c->polys[list[i]].whole;

	//a gap between groups cuts nothing: the one nearest the middle, on each axis
	spans = BZ_Malloc(sizeof(*spans) * n);
	for (a = 0; a < 3 && n > 1; a++)
	{
		VectorClear(normal);
		normal[a] = 1;
		for (i = 0; i < n; i++)
		{
			btpoly_t *p = &c->polys[list[i]];
			spans[i].lo = spans[i].hi = p->mid[a];
			for (j = 0; j < p->numverts && !p->whole; j++)
			{
				spans[i].lo = min(spans[i].lo, p->v[j*BTA_COUNT + a]);
				spans[i].hi = max(spans[i].hi, p->v[j*BTA_COUNT + a]);
			}
		}
		qsort(spans, n, sizeof(*spans), BT_SpanCompare);
		for (k = -1, hi = spans[0].hi, i = 1; i < n; hi = max(hi, spans[i].hi), i++)
			if (spans[i].lo >= hi - BT_ON*0.5f && (spans[i].lo > hi + 0.01f || spans[i].hi > spans[i].lo + 1) &&
				(k < 0 || abs(i*2 - n) < abs(k*2 - n)))
			{
				k = i;
				gap = (spans[i].lo + hi) * 0.5f;
			}
		if (k > 0)
		{
			cost = BT_PlaneCost(c, list, n, normal, gap, best);
			if (cost < best)
			{
				best = cost;
				bestd = gap;
				VectorCopy(normal, bestn);
			}
		}
	}
	BZ_Free(spans);

	//the faces' own planes, a sample of them in a large list
	step = (n > 32) ? n / 32 : 1;
	for (i = 0; i < n && flat; i += step)
	{
		btpoly_t *p = &c->polys[list[i]];
		if (p->whole)
			continue;
		cost = BT_PlaneCost(c, list, n, p->normal, p->dist, best);
		if (cost < best)
		{
			best = cost;
			bestd = p->dist;
			VectorCopy(p->normal, bestn);
		}
	}
	if (best == FLT_MAX && flat)
	{	//the sample held only whole ones
		for (i = 0; c->polys[list[i]].whole; i++)
			;
		bestd = c->polys[list[i]].dist;
		VectorCopy(c->polys[list[i]].normal, bestn);
		best = 0;
	}

	node = BT_NewNode(c, parent);
	VectorCopy(bestn, bt.nodes[node].normal);
	bt.nodes[node].dist = bestd;
	side[0] = BZ_Malloc(sizeof(int) * n * 2 + sizeof(int));
	side[1] = side[0] + n;
	bt.nodes[node].first = bt.numpieces;
	for (i = 0; i < n; i++)
	{
		s = (best == FLT_MAX) ? 2 : BT_PolySide(&c->polys[list[i]], bestn, bestd);	//only objects at one spot: no telling them apart
		if (s == 3)
		{
			BT_PolySplit(c, list[i], bestn, bestd, out);
			for (j = 0; j < 2; j++)
				if (out[j] >= 0)
					side[j][count[j]++] = out[j];
			bt.splits++;
		}
		else if (s == 2)
		{
			if (bt.numpieces == c->maxpieces)
			{
				c->maxpieces = c->maxpieces ? c->maxpieces * 2 : 1024;
				c->piecepoly = BZ_Realloc(c->piecepoly, sizeof(*c->piecepoly) * c->maxpieces);
			}
			c->piecepoly[bt.numpieces++] = list[i];
			bt.nodes[node].count++;
		}
		else
			side[s][count[s]++] = list[i];
	}
	for (s = 0; s < 2; s++)
	{
		k = BT_Build(c, side[s], count[s], node, depth+1);
		bt.nodes[node].child[s] = k;	//nodes may have moved
	}
	BZ_Free(side[0]);
	return node;
}

static qboolean BT_SourceOk(const batch_t *b)
{	//as Surf_BlendBarrier, but Refract glass is one of us
	const shader_t *s = b->shader;
	if (!s || !s->remapto || b->buildmeshes || !b->mesh)
		return false;
	return !((s->flags | s->remapto->flags) & (SHADER_HASREFLECT | SHADER_HASREFRACT | SHADER_HASRIPPLEMAP | SHADER_HASPORTAL | SHADER_SKY));
}
//glass that samples the screen: 1 the plugin's Refract, -1 something else that does
static int BT_ScreenShader(const shader_t *s)
{
	const program_t *p;
	const shader_t *r = s ? s->remapto : NULL;
	if (!r || !((s->flags | r->flags) & SHADER_HASCURRENTRENDER))
		return 0;
	if (!r->numpasses || r->passes[0].texgen != T_GEN_CURRENTRENDER)
		return -1;
	p = r->prog ? r->prog : r->passes[0].prog;
	return (p && p->name && !strncmp(p->name, "vmt/refract", 11)) ? 1 : -1;
}
static qboolean BT_SortOf(const batch_t *b, qboolean forced)
{
	int sort;
	if (!b->maxmeshes || !BT_SourceOk(b) || BT_ScreenShader(b->shader) < 0 || Surf_ShowsNothing(b->shader))
		return false;
	sort = b->shader->sort;
	return sort == SHADER_SORT_BLEND || sort == SHADER_SORT_ADDITIVE || sort == SHADER_SORT_NEAREST ||
		(forced && sort > SHADER_SORT_SKY);
}

//the map's brush entities, as its entity lump places them. Read once a map
static struct
{
	model_t	*model;
	quint64_t serial;
	struct {model_t *model; vec3_t origin; qboolean forced;} *ents;
	int		count, max;
} btents;
static void BT_ReadEnts(model_t *m)
{
	char key[256], value[1024], model[64], class[64];
	const char *text;
	vec3_t origin, angles;
	qboolean forced;
	model_t *sub;
	if (btents.model == m && btents.serial == r_map_serial)
		return;
	btents.model = m;
	btents.serial = r_map_serial;
	btents.count = 0;
	text = Mod_GetEntitiesString(m);
	while ((text = COM_ParseOut(text, key, sizeof(key))) && !strcmp(key, "{"))
	{
		VectorClear(origin);
		VectorClear(angles);
		*model = *class = 0;
		forced = false;
		while ((text = COM_ParseOut(text, key, sizeof(key))) && strcmp(key, "}"))
		{
			text = COM_ParseOut(text, value, sizeof(value));
			if (!Q_strcasecmp(key, "model"))
				Q_strncpyz(model, value, sizeof(model));
			else if (!Q_strcasecmp(key, "classname"))
				Q_strncpyz(class, value, sizeof(class));
			else if (!Q_strcasecmp(key, "origin"))
				sscanf(value, "%f %f %f", &origin[0], &origin[1], &origin[2]);
			else if (!Q_strcasecmp(key, "angles"))
				sscanf(value, "%f %f %f", &angles[0], &angles[1], &angles[2]);
			else if (!Q_strcasecmp(key, "rendermode"))
				forced = atoi(value) != 0;
		}
		if (*model != '*' || angles[0] || angles[1] || angles[2] || !strncmp(class, "trigger_", 8) || !strcmp(class, "func_rotating"))
			continue;	//turning ones are placed each view
		sub = Mod_FindName(Mod_FixName(model, m->publicname));
		if (!sub || sub->submodelof != m)
			continue;
		if (btents.count == btents.max)
		{
			btents.max = btents.max * 2 + 64;
			btents.ents = BZ_Realloc(btents.ents, sizeof(*btents.ents) * btents.max);
		}
		btents.ents[btents.count].model = sub;
		btents.ents[btents.count].forced = forced;	//see-through by its render mode, whatever its materials
		VectorCopy(origin, btents.ents[btents.count].origin);
		btents.count++;
	}
}
typedef void (*btvisit_t)(void *ctx, batch_t *b, model_t *mod, const vec3_t origin);
static void BT_EachBatch(model_t *m, btvisit_t visit, void *ctx)
{
	model_t *sub;
	batch_t *b;
	int i, e;
	for (i = SHADER_SORT_BLEND; i <= SHADER_SORT_NEAREST; i++)
		for (b = m->batches[i]; b; b = b->next)
			if (BT_SortOf(b, false))
				visit(ctx, b, NULL, vec3_origin);
	BT_ReadEnts(m);
	for (e = 0; e < btents.count; e++)
	{
		sub = btents.ents[e].model;
		if (sub->loadstate != MLS_LOADED || sub->type != mod_brush || sub->submodelof != m)
			continue;
		for (i = 0; i < SHADER_SORT_COUNT; i++)
			for (b = sub->batches[i]; b; b = b->next)
				if (BT_SortOf(b, btents.ents[e].forced))
					visit(ctx, b, sub, btents.ents[e].origin);
	}
}
typedef struct {unsigned int sum; int batches, faces;} btcount_t;
static void BT_CountVisit(void *ctx, batch_t *b, model_t *mod, const vec3_t origin)
{
	btcount_t *c = ctx;
	c->sum = (c->sum ^ BT_Hash(b) ^ b->maxmeshes) * 16777619u + (b->shader->sort == SHADER_SORT_NEAREST);
	c->batches++;
	c->faces += b->maxmeshes;
}

static void BT_LoadPoly(btbuild_t *c, int face, const mesh_t *m, const vec3_t origin)
{
	btpoly_t *p;
	float *v, area = 0, d;
	vec3_t e1, e2, x;
	int i, s = BT_PolyIndex(c);
	p = &c->polys[s];
	p->face = face;
	p->numverts = m->numvertexes;
	p->v = v = ZG_Malloc(&c->mem, sizeof(float) * BTA_COUNT * max(1, m->numvertexes));
	for (i = 0; i < m->numvertexes; i++, v += BTA_COUNT)
	{
		VectorAdd(m->xyz_array[i], origin, v);
		if (m->st_array)
			Vector2Copy(m->st_array[i], v+BTA_ST);
		for (s = 0; s < MAXRLIGHTMAPS; s++)
		{
			if (m->lmst_array[s])
				Vector2Copy(m->lmst_array[s][i], v+BTA_LM+s*2);
			if (m->colors4f_array[s])
				Vector4Copy(m->colors4f_array[s][i], v+BTA_COL+s*4);
		}
		if (m->normals_array)
			VectorCopy(m->normals_array[i], v+BTA_NORM);
		if (m->snormals_array)
			VectorCopy(m->snormals_array[i], v+BTA_NORM+3);
		if (m->tnormals_array)
			VectorCopy(m->tnormals_array[i], v+BTA_NORM+6);
	}
	BT_PolyBounds(p);
	//flat, convex and wholly covered by its triangles, or it is an object
	p->whole = true;
	if (!m->istrifan || m->numvertexes < 3 || m->numvertexes > BT_MAXPOLY || m->colors4b_array)
		return;
	v = p->v;
	VectorClear(p->normal);
	for (i = 2; i < m->numvertexes; i++)
	{
		VectorSubtract(v + (i-1)*BTA_COUNT, v, e1);
		VectorSubtract(v + i*BTA_COUNT, v, e2);
		CrossProduct(e1, e2, x);
		VectorAdd(p->normal, x, p->normal);
	}
	for (i = 0; i+2 < m->numindexes; i += 3)
	{
		VectorSubtract(v + m->indexes[i+1]*BTA_COUNT, v + m->indexes[i]*BTA_COUNT, e1);
		VectorSubtract(v + m->indexes[i+2]*BTA_COUNT, v + m->indexes[i]*BTA_COUNT, e2);
		CrossProduct(e1, e2, x);
		area += VectorLength(x);
	}
	d = VectorNormalize(p->normal);
	if (d < 0.01f || fabs(area - d) > d*0.02f + 0.1f)
		return;
	for (i = 0; i < 3; i++)
		if (fabs(p->normal[i]) > 0.999999f)
		{
			s = p->normal[i] < 0 ? -1 : 1;
			VectorClear(p->normal);
			p->normal[i] = s;
		}
	p->dist = 0;
	for (i = 0; i < m->numvertexes; i++)
		p->dist += DotProduct(v + i*BTA_COUNT, p->normal) / m->numvertexes;
	for (i = 0; i < m->numvertexes; i++)
		if (fabs(DotProduct(v + i*BTA_COUNT, p->normal) - p->dist) > BT_ON*0.5f)
			return;
	p->whole = false;
}
static int BT_SurfCompare(const void *a, const void *b)
{
	const msurface_t *s = *(msurface_t*const*)a, *t = *(msurface_t*const*)b;
	if (s->sbatch != t->sbatch)
		return ((quintptr_t)s->sbatch < (quintptr_t)t->sbatch) ? -1 : 1;
	return (s < t) ? -1 : (s > t);
}
//a world batch's mesh list is what the last view saw of it: its faces are found from the surfaces
static void BT_WorldSurfs(btbuild_t *c, model_t *m)
{
	int i;
	msurface_t *s = m->surfaces + m->firstmodelsurface;
	c->surfs = ZG_Malloc(&c->mem, sizeof(*c->surfs) * (m->nummodelsurfaces + 1));
	for (i = 0; i < m->nummodelsurfaces; i++, s++)
		if (s->sbatch && s->mesh && BT_SortOf(s->sbatch, false))
			c->surfs[c->numsurfs++] = s;
	qsort(c->surfs, c->numsurfs, sizeof(*c->surfs), BT_SurfCompare);
}
static void BT_LoadVisit(void *ctx, batch_t *b, model_t *mod, const vec3_t origin)
{
	btbuild_t *c = ctx;
	btsource_t *src = &bt.sources[bt.numsources];
	unsigned int i, h, n = b->maxmeshes;
	int lo = 0, hi = c->numsurfs, mid;
	const mesh_t *m;
	if (!mod)
	{
		while (lo < hi)
		{
			mid = (lo + hi) / 2;
			if ((quintptr_t)c->surfs[mid]->sbatch < (quintptr_t)b)
				lo = mid + 1;
			else
				hi = mid;
		}
		for (n = 0; lo + n < c->numsurfs && c->surfs[lo + n]->sbatch == b; n++)
			;
	}
	for (i = 0; mod && i < n; i++)	//one brush model on two entities: the first has it
		if (b->mesh[i]->numindexes && b->mesh[i]->xyz_array && BT_FindFace(b->mesh[i]->xyz_array) >= 0)
			return;
	src->batch = b;
	src->model = mod;
	VectorCopy(origin, src->origin);
	src->firstface = bt.numfaces;
	for (i = 0; i < n && bt.numfaces < c->maxfaces; i++)
	{
		m = mod ? b->mesh[i] : c->surfs[lo + i]->mesh;
		if (!m->xyz_array || !m->numindexes || !m->numvertexes)
			continue;
		bt.faces[bt.numfaces].key = m->xyz_array;
		bt.faces[bt.numfaces].source = bt.numsources;
		bt.faces[bt.numfaces].mesh = m;
		bt.faces[bt.numfaces].surf = mod ? NULL : c->surfs[lo + i];
		for (h = BT_Hash(m->xyz_array) & bt.hashmask; bt.hash[h] >= 0; h = (h + 1) & bt.hashmask)
			;
		bt.hash[h] = bt.numfaces;
		BT_LoadPoly(c, bt.numfaces, m, origin);
		bt.numfaces++;
	}
	src->numfaces = bt.numfaces - src->firstface;
	if (src->numfaces)
		bt.numsources++;
}

static mesh_t *BT_CutMesh(const btpoly_t *p, const mesh_t *orig, const vec3_t origin)
{
	mesh_t *m = ZG_Malloc(&bt.mem, sizeof(*m));
	int n = p->numverts, i, s, base = 0;
	float *v = p->v, worst, best = -1;
	vec3_t e1, e2, x;
	*m = *orig;
	m->numvertexes = n;
	m->numindexes = (n-2)*3;
	m->istrifan = true;
	m->xyz_array = ZG_Malloc(&bt.mem, sizeof(vecV_t) * n);
	if (orig->st_array) m->st_array = ZG_Malloc(&bt.mem, sizeof(vec2_t) * n);
	for (s = 0; s < MAXRLIGHTMAPS; s++)
	{
		if (orig->lmst_array[s]) m->lmst_array[s] = ZG_Malloc(&bt.mem, sizeof(vec2_t) * n);
		if (orig->colors4f_array[s]) m->colors4f_array[s] = ZG_Malloc(&bt.mem, sizeof(vec4_t) * n);
	}
	if (orig->normals_array) m->normals_array = ZG_Malloc(&bt.mem, sizeof(vec3_t) * n);
	if (orig->snormals_array) m->snormals_array = ZG_Malloc(&bt.mem, sizeof(vec3_t) * n);
	if (orig->tnormals_array) m->tnormals_array = ZG_Malloc(&bt.mem, sizeof(vec3_t) * n);
	for (i = 0; i < n; i++, v += BTA_COUNT)
	{
		VectorSubtract(v, origin, m->xyz_array[i]);
		if (m->st_array) Vector2Copy(v+BTA_ST, m->st_array[i]);
		for (s = 0; s < MAXRLIGHTMAPS; s++)
		{
			if (m->lmst_array[s]) Vector2Copy(v+BTA_LM+s*2, m->lmst_array[s][i]);
			if (m->colors4f_array[s]) Vector4Copy(v+BTA_COL+s*4, m->colors4f_array[s][i]);
		}
		if (m->normals_array) VectorCopy(v+BTA_NORM, m->normals_array[i]);
		if (m->snormals_array) VectorCopy(v+BTA_NORM+3, m->snormals_array[i]);
		if (m->tnormals_array) VectorCopy(v+BTA_NORM+6, m->tnormals_array[i]);
	}
	//a fan from the corner whose thinnest triangle is fattest: a corner on a straight edge would leave a crack
	for (s = 0; s < n; s++)
	{
		for (worst = FLT_MAX, i = 1; i+1 < n; i++)
		{
			VectorSubtract(m->xyz_array[(s+i)%n], m->xyz_array[s], e1);
			VectorSubtract(m->xyz_array[(s+i+1)%n], m->xyz_array[s], e2);
			CrossProduct(e1, e2, x);
			worst = min(worst, DotProduct(x, x));
		}
		if (worst > best)
			best = worst, base = s;
	}
	m->indexes = ZG_Malloc(&bt.mem, sizeof(index_t) * m->numindexes);
	for (i = 0; i < n-2; i++)
	{
		m->indexes[i*3+0] = base;
		m->indexes[i*3+1] = (base+i+1) % n;
		m->indexes[i*3+2] = (base+i+2) % n;
	}
	return m;
}

//the map's own order: that of the batches changes with the renderer, and faces in one plane keep the order they come in
static const btbuild_t *bt_sortbuild;
static int BT_MapOrder(const void *a, const void *b)
{
	int i = *(const int*)a, j = *(const int*)b;
	const msurface_t *s = bt.faces[bt_sortbuild->polys[i].face].surf, *t = bt.faces[bt_sortbuild->polys[j].face].surf;
	if (s != t)
		return (!t || (s && s < t)) ? -1 : 1;
	return i - j;
}
/*FTESurf Patch 2942: the parts of a curved sheet of glass (a waterfall's displacements) that meet edge to edge. They are
  sorted by their centres, so no order of theirs is right from everywhere, and each took a screen copy to bend the last.*/
static qboolean BT_Meet(const btpiece_t *a, const btpiece_t *b)
{	//two corners in the same places
	const btpiece_t *p[2] = {a, b};
	vec3_t mins[2], maxs[2], met = {0};
	int i, j, k, n[2], found = 0;
	const vec3_t *edge[2][64];
	for (i = 0; i < 2; i++)
	{
		ClearBounds(mins[i], maxs[i]);
		for (j = 0; j < p[i]->mesh->numvertexes; j++)
			AddPointToBounds(p[i]->world[j], mins[i], maxs[i]);
	}
	for (i = 0; i < 2; i++)
		for (j = 0, n[i] = 0; j < p[i]->mesh->numvertexes && n[i] < 64; j++)
		{
			for (k = 0; k < 3; k++)
				if (p[i]->world[j][k] < mins[!i][k] - 0.1f || p[i]->world[j][k] > maxs[!i][k] + 0.1f)
					break;
			if (k == 3)
				edge[i][n[i]++] = (const vec3_t*)&p[i]->world[j];
		}
	for (i = 0; i < n[0]; i++)
		for (j = 0; j < n[1]; j++)
			if (fabs((*edge[0][i])[0] - (*edge[1][j])[0]) < 0.1f && fabs((*edge[0][i])[1] - (*edge[1][j])[1]) < 0.1f && fabs((*edge[0][i])[2] - (*edge[1][j])[2]) < 0.1f)
			{
				if (found && (fabs((*edge[0][i])[0] - met[0]) > 0.2f || fabs((*edge[0][i])[1] - met[1]) > 0.2f || fabs((*edge[0][i])[2] - met[2]) > 0.2f))
					return true;
				if (!found)
					VectorCopy(*edge[0][i], met);
				found = 1;
			}
	return false;
}
static void BT_Sheets(void)
{
	int *glass = BZ_Malloc(sizeof(*glass) * (bt.numpieces + 1)), n = 0, i, j, k, from, to;
	vec3_t d;
	float r;
	for (i = 0; i < bt.numpieces; i++)
		if (bt.pieces[i].whole && BT_ScreenShader(bt.sources[bt.pieces[i].source].batch->shader) > 0)
			glass[n++] = i;
	for (i = 0; i < n && n <= 2048; i++)
		for (j = 0; j < i; j++)
		{
			btpiece_t *a = &bt.pieces[glass[i]], *b = &bt.pieces[glass[j]];
			if ((a->sheet && a->sheet == b->sheet) || bt.sources[a->source].batch->shader != bt.sources[b->source].batch->shader)
				continue;
			VectorSubtract(a->mid, b->mid, d);
			r = a->radius + b->radius + 1;
			if (DotProduct(d, d) > r*r || !BT_Meet(a, b))
				continue;
			to = b->sheet ? b->sheet : a->sheet ? a->sheet : glass[j]+1;
			from = (a->sheet && a->sheet != to) ? a->sheet : 0;
			a->sheet = b->sheet = to;
			for (k = 0; from && k < n; k++)
				if (bt.pieces[glass[k]].sheet == from)
					bt.pieces[glass[k]].sheet = to;
		}
	BZ_Free(glass);
}
/*FTESurf Patch 3032: the sides of one piece of glass. Source's glass is $nocull, so a pane that is a box shows its far side
  too, and with a screen copy of its own the near side bent what the far one had bent: surf_calzone's woven glass (a normal
  map of steep one-texel threads) became noise that jumped with every pixel of turning, tinted twice. Source copies the
  screen once for all of it (Patch 895), and the near side covers the far one. Nothing in a map names the brush a face came
  from, and the sides between are often nodraw: two faces are of one brush when the way from just inside one to just inside
  the other never leaves a solid.*/
typedef struct
{
	btpiece_t *p;
	vec3_t	in, out;	//a point just behind it, and the way it faces
	float	dist, lo, hi;
	int		up;			//of the same solid; itself: the first
} btglass_t;
static int BT_GlassOrder(const void *a, const void *b)
{
	float x = ((const btglass_t*)a)->lo, y = ((const btglass_t*)b)->lo;
	return (x < y) ? -1 : x > y;
}
static int BT_GlassTop(btglass_t *g, int i)
{
	while (g[i].up != i)
		i = g[i].up = g[g[i].up].up;
	return i;
}
static void BT_SolidPlane(int solid, int plane)
{
	struct btside_s *s;
	for (s = bt.solids[solid]; s; s = s->next)
		if (s->plane == plane)
			return;
	s = ZG_Malloc(&bt.mem, sizeof(*s));
	s->plane = plane;
	s->next = bt.solids[solid];
	bt.solids[solid] = s;
}
static void BT_Solids(const btbuild_t *c)
{
	btglass_t *glass = BZ_Malloc(sizeof(*glass) * (bt.numpieces + 1)), *a, *b;
	struct {int a, b;} *bends = NULL;
	int n = 0, i, j, k, pass, numbends = 0, maxbends = 0, traces = 0, heads[256], *chain;
	for (i = 0; i < bt.numpieces; i++)
	{
		btpiece_t *p = &bt.pieces[i];
		if (p->whole || !p->mesh->numvertexes || !bt.faces[c->polys[c->piecepoly[i]].face].surf || BT_ScreenShader(bt.sources[p->source].batch->shader) <= 0)
			continue;
		a = &glass[n++];
		a->p = p;
		VectorScale(bt.nodes[p->node].normal, p->away ? -1 : 1, a->out);
		VectorClear(a->in);
		for (j = 0; j < p->mesh->numvertexes; j++)
			VectorAdd(a->in, p->world[j], a->in);
		VectorScale(a->in, 1.0f / p->mesh->numvertexes, a->in);
		a->dist = DotProduct(a->in, a->out);
		VectorMA(a->in, -0.125f, a->out, a->in);
		a->lo = p->mid[0] - p->radius;
		a->hi = p->mid[0] + p->radius + 1;
	}
	qsort(glass, n, sizeof(*glass), BT_GlassOrder);
	for (i = 0; i < n; i++)
		glass[i].up = i;
	for (i = 0; i < n; i++)
		for (a = &glass[i], j = i+1; j < n && glass[j].lo <= a->hi; j++)
		{
			const btsource_t *src = &bt.sources[a->p->source];
			model_t *m = src->model ? src->model : bt.model;
			vec3_t d, from, to;
			float r = a->p->radius + glass[j].p->radius + 1;
			trace_t tr;
			b = &glass[j];
			if (src->model != bt.sources[b->p->source].model)
				continue;
			VectorSubtract(a->p->mid, b->p->mid, d);
			if (DotProduct(d, d) > r*r)
				continue;
			if (DotProduct(b->in, a->out) < a->dist && DotProduct(a->in, b->out) < b->dist && m->funcs.NativeTrace &&
				BT_GlassTop(glass, i) != BT_GlassTop(glass, j) && ++traces <= 50000)
			{
				VectorSubtract(a->in, src->origin, from);
				VectorSubtract(b->in, src->origin, to);
				memset(&tr, 0, sizeof(tr));
				m->funcs.NativeTrace(m, 0, NULL, NULL, from, to, vec3_origin, vec3_origin, false, ~0u, &tr);
				if (tr.allsolid)
					glass[BT_GlassTop(glass, j)].up = BT_GlassTop(glass, i);
			}
			//a bend in glass made of several brushes: at the joint one's near side is before the other's far side
			if (DotProduct(a->out, b->out) > 0.7f && DotProduct(a->out, b->out) < 0.9999f && BT_Meet(a->p, b->p))
			{
				if (numbends == maxbends)
					bends = BZ_Realloc(bends, sizeof(*bends) * (maxbends = maxbends*2 + 64));
				bends[numbends].a = i;
				bends[numbends++].b = j;
			}
		}
	//number the solids and the planes from 1
	for (i = 0; i < n; i++)
		if (glass[i].up == i)
			glass[i].p->solid = ++bt.numsolids;
	bt.solids = ZG_Malloc(&bt.mem, sizeof(*bt.solids) * (bt.numsolids + 1));
	memset(bt.solids, 0, sizeof(*bt.solids) * (bt.numsolids + 1));
	memset(heads, 0xff, sizeof(heads));
	chain = BZ_Malloc(sizeof(*chain) * (n + 1));
	for (i = 0, a = glass; i < n; i++, a++)
	{
		a->p->solid = glass[BT_GlassTop(glass, i)].p->solid;
		for (pass = -1; pass < 2 && !a->p->plane; pass++)
			for (k = heads[(int)floor(a->dist*0.25f + pass*0.05f) & 255]; k >= 0; k = chain[k])
				if (fabs(glass[k].dist - a->dist) < 0.1f && DotProduct(glass[k].out, a->out) > 0.99999f)
				{
					a->p->plane = glass[k].p->plane;
					break;
				}
		if (!a->p->plane)
		{
			a->p->plane = ++bt.numplanes;
			k = (int)floor(a->dist*0.25f) & 255;
			chain[i] = heads[k];
			heads[k] = i;
		}
		BT_SolidPlane(a->p->solid, a->p->plane);
	}
	for (i = 0; i < numbends; i++)
	{
		a = &glass[bends[i].a];
		b = &glass[bends[i].b];
		BT_SolidPlane(a->p->solid, b->p->plane);
		BT_SolidPlane(b->p->solid, a->p->plane);
	}
	bt.solidskip = ZG_Malloc(&bt.mem, sizeof(int) * (bt.numsolids + 1));
	bt.planeskip = ZG_Malloc(&bt.mem, sizeof(int) * (bt.numplanes + 1));
	bt.sideskip = ZG_Malloc(&bt.mem, sizeof(int) * (bt.numplanes + 1));
	memset(bt.solidskip, 0, sizeof(int) * (bt.numsolids + 1));
	memset(bt.planeskip, 0, sizeof(int) * (bt.numplanes + 1));
	memset(bt.sideskip, 0, sizeof(int) * (bt.numplanes + 1));
	Con_DPrintf("r_blendtree: %i faces of glass are %i solids in %i planes, %i bends, %i traces\n", n, bt.numsolids, bt.numplanes, numbends, traces);
	BZ_Free(chain);
	BZ_Free(bends);
	BZ_Free(glass);
}
static qboolean BT_HasSide(const btpiece_t *of, const btpiece_t *p)
{
	const struct btside_s *s;
	for (s = bt.solids[of->solid]; s; s = s->next)
		if (s->plane == p->plane)
			return true;
	return false;
}
//two pieces of glass that show the same screen copy even where one is in front of the other
static qboolean BT_OneGlass(const btpiece_t *a, const btpiece_t *b)
{
	if (a->sheet && a->sheet == b->sheet)
		return !!r_blendtree_sheets.ival;	//one sheet of glass does not bend what it shows of itself
	if (!a->solid || !b->solid || !r_blendtree_solids.ival)
		return false;
	//panes side by side in one plane: at the joint one's near side is before the other's far side
	return a->solid == b->solid || BT_HasSide(a, b) || BT_HasSide(b, a);
}
/*Such pieces do overlap, so a batch may not take one past another that is drawn later: BT_JoinStart for each batch, then
  BT_JoinSkip for what it leaves and BT_JoinPast before it takes one.*/
static void BT_JoinStart(void)
{
	if (bt.solids && !++bt.skip)
	{
		memset(bt.solidskip, 0, sizeof(int) * (bt.numsolids + 1));
		memset(bt.planeskip, 0, sizeof(int) * (bt.numplanes + 1));
		memset(bt.sideskip, 0, sizeof(int) * (bt.numplanes + 1));
		bt.skip = 1;
	}
}
static void BT_JoinSkip(const btpiece_t *p)
{
	const struct btside_s *s;
	if (!p->solid || bt.solidskip[p->solid] == bt.skip)
	{
		if (p->solid)
			bt.planeskip[p->plane] = bt.skip;
		return;
	}
	bt.solidskip[p->solid] = bt.planeskip[p->plane] = bt.skip;
	for (s = bt.solids[p->solid]; s; s = s->next)
		bt.sideskip[s->plane] = bt.skip;
}
static qboolean BT_JoinPast(const btpiece_t *p)
{
	const struct btside_s *s;
	if (!p->solid)
		return true;
	if (bt.solidskip[p->solid] == bt.skip || bt.sideskip[p->plane] == bt.skip)
		return false;
	for (s = bt.solids[p->solid]; s; s = s->next)
		if (bt.planeskip[s->plane] == bt.skip)
			return false;
	return true;
}

static void BT_Rebuild(model_t *m, const btcount_t *count)
{
	btbuild_t c;
	model_t *fake;
	batch_t *chain = NULL, **link = &chain;
	double start = Sys_DoubleTime();
	int i, j, k, *list;
	unsigned int h, stamp = bt.stamp;

	BT_Flush();
	bt.model = m;
	bt.serial = r_map_serial;
	bt.gen = r_batchgeneration;
	bt.clears = r_allclearimages;
	bt.signature = count->sum;
	bt.stamp = stamp;	//batches outlive nothing, but a stamp must never come round again
	bt.failed = true;
	bt.empty = !count->faces;
	if (!count->faces || !BE_GenBrushModelVBO)
		return;
	memset(&c, 0, sizeof(c));
	c.limit = count->faces*8 + 4096;
	c.maxfaces = count->faces;
	for (h = 256; h < count->faces*2u; h *= 2)
		;
	bt.hashmask = h - 1;
	bt.hash = ZG_Malloc(&bt.mem, sizeof(*bt.hash) * h);
	memset(bt.hash, 0xff, sizeof(*bt.hash) * h);
	bt.faces = ZG_Malloc(&bt.mem, sizeof(*bt.faces) * count->faces);
	bt.sources = ZG_Malloc(&bt.mem, sizeof(*bt.sources) * (count->batches + 1));
	BT_WorldSurfs(&c, m);
	BT_EachBatch(m, BT_LoadVisit, &c);
	bt.empty = !c.numpolys;	//all of them without an area: df_dfwc2021-2

	list = BZ_Malloc(sizeof(*list) * (c.numpolys + 1));
	for (i = 0, k = c.numpolys; i < k; i++)
		list[i] = i;
	for (i = 0; i < m->numsurfaces; i++)
		if (m->surfaces[i].mesh && m->surfaces[i].mesh->xyz_array && (j = BT_FindFace(m->surfaces[i].mesh->xyz_array)) >= 0)
			bt.faces[j].surf = &m->surfaces[i];
	bt_sortbuild = &c;
	qsort(list, k, sizeof(*list), BT_MapOrder);
	bt.root = BT_Build(&c, list, k, -1, 0);
	BZ_Free(list);

	if (!c.fail && bt.numpieces)
	{
		btnode_t *nodes = ZG_Malloc(&bt.mem, sizeof(*nodes) * bt.numnodes);
		memcpy(nodes, bt.nodes, sizeof(*nodes) * bt.numnodes);
		BZ_Free(bt.nodes);
		bt.nodes = nodes;
		bt.pieces = ZG_Malloc(&bt.mem, sizeof(*bt.pieces) * bt.numpieces);
		bt.facepieces = ZG_Malloc(&bt.mem, sizeof(*bt.facepieces) * bt.numpieces);
		bt.marks = ZG_Malloc(&bt.mem, sizeof(*bt.marks) * bt.numpieces);
		for (i = 0; i < bt.numnodes; i++)
			for (j = nodes[i].first; j < nodes[i].first + nodes[i].count; j++)
				bt.pieces[j].node = bt.marks[j].node = i;
		for (i = 0; i < bt.numpieces; i++)
		{
			btpoly_t *p = &c.polys[c.piecepoly[i]];
			btface_t *f = &bt.faces[p->face];
			btsource_t *src = &bt.sources[f->source];
			const mesh_t *orig = f->mesh;
			bt.pieces[i].source = f->source;
			bt.pieces[i].whole = p->whole;
			VectorCopy(p->mid, bt.pieces[i].mid);
			bt.pieces[i].radius = p->radius;
			if (f->surf && f->surf->plane && !p->whole)
				bt.pieces[i].away = (DotProduct(f->surf->plane->normal, nodes[bt.pieces[i].node].normal) < 0) !=
					(!(m->engineflags & MDLF_SOURCEBSP) && (f->surf->flags & SURF_PLANEBACK));	//Patch 3032: a Source face's plane is its own, its side only the node's
			bt.pieces[i].world = ZG_Malloc(&bt.mem, sizeof(vec3_t) * p->numverts);
			for (j = 0; j < p->numverts; j++)
				VectorCopy(p->v + j*BTA_COUNT, bt.pieces[i].world[j]);
			if (p->cut)
				bt.pieces[i].mesh = BT_CutMesh(p, orig, src->origin);
			else
			{
				bt.pieces[i].mesh = ZG_Malloc(&bt.mem, sizeof(mesh_t));
				*bt.pieces[i].mesh = *orig;
			}
			f->numpieces++;
			src->tree.maxmeshes++;
		}
		BT_Sheets();
		BT_Solids(&c);
		for (i = 0, k = 0; i < bt.numfaces; i++)
		{
			bt.faces[i].firstpiece = k;
			k += bt.faces[i].numpieces;
			bt.faces[i].numpieces = 0;
		}
		for (i = 0; i < bt.numpieces; i++)
		{
			btface_t *f = &bt.faces[c.polys[c.piecepoly[i]].face];
			bt.facepieces[f->firstpiece + f->numpieces++] = i;
		}
		for (i = 0; i < bt.numsources; i++)
		{
			btsource_t *src = &bt.sources[i];
			unsigned int n = src->tree.maxmeshes;
			if (!n)
				continue;
			src->tree = *src->batch;
			src->tree.mesh = ZG_Malloc(&bt.mem, sizeof(mesh_t*) * n);
			src->tree.maxmeshes = src->tree.meshes = n;
			src->tree.firstmesh = 0;
			src->tree.vbo = NULL;
			src->tree.next = NULL;
			for (n = 0, j = src->firstface; j < src->firstface + src->numfaces; j++)
				for (k = 0; k < bt.faces[j].numpieces; k++)
					src->tree.mesh[n++] = bt.pieces[bt.facepieces[bt.faces[j].firstpiece + k]].mesh;
			*link = &src->tree;
			link = &src->tree.next;
		}
		//the renderer's own world buffer builder, on a model that has only these
		fake = BZ_Malloc(sizeof(*fake));
		memset(fake, 0, sizeof(*fake));
		fake->batches[SHADER_SORT_BLEND] = chain;
		fake->lightmaps = m->lightmaps;
		BE_GenBrushModelVBO(fake);
		bt.vbos = fake->vbos;
		BZ_Free(fake);
		bt.failed = false;
	}
	else
	{
		BZ_Free(bt.nodes);
		bt.nodes = NULL;
		bt.numnodes = 0;
	}
	BZ_Free(c.polys);
	BZ_Free(c.piecepoly);
	ZG_FreeGroup(&c.mem);
	bt.buildtime = Sys_DoubleTime() - start;
	Con_DPrintf("r_blendtree: %i faces of %i batches, %i pieces after %i cuts, %i nodes, depth %i, %.1f ms%s\n", bt.numfaces, bt.numsources,
		bt.numpieces, bt.splits, bt.numnodes, bt.depth, bt.buildtime * 1000, bt.failed ? ": given up, the old order stays" : "");
}

//is there a tree for this world now?
static qboolean BT_Ready(void)
{
	extern cvar_t r_nearestsort;
	model_t *m = cl.worldmodel;
	btcount_t count = {2166136261u};
	if (!r_blendtree.ival || !r_blendsort.ival || (qrenderer == QR_OPENGL && r_blendsort.ival == 2) || !r_nearestsort.ival ||
		(qrenderer != QR_OPENGL && qrenderer != QR_VULKAN) || !m || m->loadstate != MLS_LOADED || m->type != mod_brush || !m->funcs.PrepareFrame)
		return false;
	if (bt.model != m || bt.serial != r_map_serial || bt.gen != r_batchgeneration || bt.clears != r_allclearimages || r_skipinvisible.modified)
	{
		if (bt.model == m && bt.serial == r_map_serial && realtime < bt.nextbuild)
			return false;	//materials are still arriving
		BT_EachBatch(m, BT_CountVisit, &count);
		if (bt.model == m && bt.serial == r_map_serial && bt.signature == count.sum)
		{
			bt.gen = r_batchgeneration;
			bt.clears = r_allclearimages;
		}
		else
			BT_Rebuild(m, &count);
		r_skipinvisible.modified = false;
		bt.nextbuild = realtime + 0.25;
	}
	return !bt.failed;
}

/*
===============
a view
===============
*/
typedef struct btchunk_s
{
	struct btchunk_s *next;
	size_t size, used;
} btchunk_t;
typedef struct
{	//on screen, in pixels
	int		n;			//corners; 0: nowhere
	qboolean all;		//may be anywhere
	float	rect[4];
	vec2_t	*p;
} btshape_t;
typedef struct
{	//a triangle, a line, or two triangles that share an edge
	vec3_t	mid;
	float	radius;
	float	slack;	//it may reach this far over a plane uncut
	int		num, idx[6];
} btunit_t;
typedef struct btsoup_s
{	//a moving batch's triangles or lines, cut as they fall
	batch_t	*batch;
	const mesh_t *mesh;	//the corners it started with
	int		size;		//corners a primitive
	int		numprims;
	btunit_t **units; int numunits;
	int		culled;		//corners left out, off screen
	qboolean cut;
	int		norig, nnew, maxnew;
	struct btcut_s {int a, b; float f; vec3_t xyz; float *all;} *made;	//all: NULL until asked for (BT_CutVertex)
	float	matrix[16];	//local to clip
	vec3_t	origin, axis[3];	//axis scaled
	int		*remap;
} btsoup_t;
typedef struct btitem_s
{	//what is drawn, in order
	struct btitem_s *next;
	batch_t	*batch;
	int		sort;
	btsoup_t *soup;		//NULL: the batch as it is
	btunit_t **units; int numunits;	//its part of the soup
	vec3_t	mid, mins, maxs;	//round them, in the soup's own space
	int		node;		//whose gap it is in
} btitem_t;
typedef struct btcell_s
{
	btitem_t *first[2], *last[2];
} btcell_t;
typedef enum {BTG_BATCH, BTG_FACES, BTG_GLASS, BTG_SOUP} btkind_t;
typedef struct btmember_s
{
	struct btmember_s *next;
	btshape_t *shape;	//NULL: not asked for yet (BT_MemberShape)
	float	rough[4];	//no smaller than the shape's rectangle (BT_Rough)
	btpiece_t *piece;
	batch_t	*from;
	btitem_t *item;		//or of a soup:
	btunit_t **units; int numunits;
} btmember_t;
typedef struct btgroup_s
{	//one draw, or one screen copy's
	struct btgroup_s *next, *prev;
	btkind_t kind;
	const void *key;
	int		sort;
	btitem_t *item;
	btmember_t *first, *last;
	int		count;
	float	rough[4];	//round its members'
	qboolean roughed;	//rough is known
	qboolean boxed;		//all and rect are known (BT_GroupBox)
	qboolean all;
	float	rect[4];
	int		copy, run[4];	//blendorder_t's copy and rect
} btgroup_t;
typedef struct
{
	btchunk_t *first, *cur;
	float	mvp[16], w, h;
	float	reach[3];	//how far a unit moves a point in clip x, y and w, at most
	vec3_t	eye;
	btgroup_t *groups, *last;
	unsigned int ngroups;
	int		tests, cuts;
	blendorder_t out;
} btview_t;
static btview_t btviews[BT_NEST];
static int bt_nest;
static unsigned int bt_nestframe;

static void *BT_Alloc(btview_t *v, size_t size)
{
	btchunk_t *c, *n;
	void *r;
	size = (size + 15) & ~(size_t)15;
	for (c = v->cur; c && c->used + size > c->size; c = c->next)
		v->cur = c->next ? c->next : c;
	if (!c)
	{
		n = BZ_Malloc(sizeof(*n) + 16 + max(size, (size_t)262144));
		n->size = max(size, (size_t)262144);
		n->used = 0;
		n->next = NULL;
		if (v->cur)
			v->cur->next = n;
		else
			v->first = n;
		v->cur = c = n;
	}
	r = (qbyte*)(((quintptr_t)(c + 1) + 15) & ~(quintptr_t)15) + c->used;
	c->used += size;
	return r;
}
static void BT_Reset(btview_t *v)
{
	btchunk_t *c;
	for (c = v->first; c; c = c->next)
		c->used = 0;
	v->cur = v->first;
	v->groups = v->last = NULL;
	v->ngroups = 0;
	v->tests = v->cuts = 0;
}

static inline const float *BT_SoupPoint(const btsoup_t *s, int i)
{
	return (i < s->norig) ? s->mesh->xyz_array[i] : s->made[i - s->norig].xyz;
}
static void BT_ShapeBox(btshape_t *s)
{
	int i;
	s->rect[0] = s->rect[1] = FLT_MAX;
	s->rect[2] = s->rect[3] = -FLT_MAX;
	for (i = 0; i < s->n; i++)
	{
		s->rect[0] = min(s->rect[0], s->p[i][0]);
		s->rect[1] = min(s->rect[1], s->p[i][1]);
		s->rect[2] = max(s->rect[2], s->p[i][0]);
		s->rect[3] = max(s->rect[3], s->p[i][1]);
	}
}
//a flat convex polygon or a line. Off screen: no corners
static void BT_Shape(btview_t *v, const float *mvp, const vec3_t *xyz, int n, btshape_t *s)
{
	vec4_t c[BT_MAXPOLY+4];
	unsigned int out = ~0u, bits;
	qboolean behind = false;
	int i, j, m;
	float f;
	s->all = false;
	s->n = 0;
	if (n > BT_MAXPOLY+2)
	{
		s->all = true;
		return;
	}
	for (i = 0; i < n; i++)
	{
#ifdef __SSE__
		const __m128 p = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_loadu_ps(mvp), _mm_set1_ps(xyz[i][0])), _mm_mul_ps(_mm_loadu_ps(mvp+4), _mm_set1_ps(xyz[i][1]))),
			_mm_add_ps(_mm_mul_ps(_mm_loadu_ps(mvp+8), _mm_set1_ps(xyz[i][2])), _mm_loadu_ps(mvp+12)));
		const __m128 w = _mm_shuffle_ps(p, p, 0xff), lim = _mm_add_ps(_mm_mul_ps(w, _mm_set1_ps(1.001f)), _mm_set1_ps(0.01f));
		_mm_storeu_ps(c[i], p);
		bits = (_mm_movemask_ps(_mm_cmplt_ps(p, _mm_sub_ps(_mm_setzero_ps(), lim))) & 3) | (_mm_movemask_ps(_mm_cmpgt_ps(p, lim)) & 3)<<2 | (c[i][3] < 0.01f)<<4;
#else
		for (j = 0; j < 4; j++)
			c[i][j] = mvp[j]*xyz[i][0] + mvp[4+j]*xyz[i][1] + mvp[8+j]*xyz[i][2] + mvp[12+j];
		bits = (c[i][0] < -c[i][3]*1.001f - 0.01f) | (c[i][0] > c[i][3]*1.001f + 0.01f)<<1 |
			(c[i][1] < -c[i][3]*1.001f - 0.01f)<<2 | (c[i][1] > c[i][3]*1.001f + 0.01f)<<3 | (c[i][3] < 0.01f)<<4;
#endif
		out &= bits;
		behind |= c[i][3] < 1;
	}
	if (out)
		return;
	s->p = BT_Alloc(v, sizeof(vec2_t) * (n + 2));
	for (i = 0, m = 0; i < n; i++)
	{
		j = (i+1) % n;
		if (!behind || c[i][3] >= 1)
		{
			s->p[m][0] = (c[i][0] / c[i][3]) * v->w;
			s->p[m++][1] = (c[i][1] / c[i][3]) * v->h;
		}
		if (behind && (c[i][3] < 1) != (c[j][3] < 1) && (n > 2 || !i))
		{
			f = (1 - c[i][3]) / (c[j][3] - c[i][3]);
			s->p[m][0] = (c[i][0] + (c[j][0]-c[i][0])*f) * v->w;
			s->p[m++][1] = (c[i][1] + (c[j][1]-c[i][1])*f) * v->h;
		}
		if (m > n)
			break;
	}
	s->n = m;
	if (!m)	//nearer than one unit
		s->all = true;
	BT_ShapeBox(s);
}
static qboolean BT_Apart(const btshape_t *a, const btshape_t *b)
{	//does an edge of a separate them, by all but a quarter of a pixel?
	int i, j;
	float nx, ny, l, d, alo, ahi, blo, bhi;
	for (i = 0; i < a->n; i++)
	{
		j = (i+1) % a->n;
		nx = a->p[i][1] - a->p[j][1];
		ny = a->p[j][0] - a->p[i][0];
		l = nx*nx + ny*ny;
		if (l < 1e-6f)
			continue;
		alo = blo = FLT_MAX;
		ahi = bhi = -FLT_MAX;
		for (j = 0; j < a->n; j++)
			d = a->p[j][0]*nx + a->p[j][1]*ny, alo = min(alo, d), ahi = max(ahi, d);
		for (j = 0; j < b->n; j++)
			d = b->p[j][0]*nx + b->p[j][1]*ny, blo = min(blo, d), bhi = max(bhi, d);
		d = max(alo - bhi, blo - ahi);
		if (d > 0 || d*d < 0.0625f*l)
			return true;
	}
	return false;
}
static qboolean BT_RectsApart(const float *a, const float *b)
{
	return a[0] >= b[2] - 0.25f || b[0] >= a[2] - 0.25f || a[1] >= b[3] - 0.25f || b[1] >= a[3] - 0.25f;
}
/*FTESurf Patch 2948: a rigid model, the rectangle round its box. As "anywhere on screen" one vine between two waterfalls
  made the renderers end the pass, and so resolve and copy, for all of the screen: surf_olivia did six a view.*/
static qboolean BT_ModelShape(btview_t *v, const batch_t *b, btshape_t *s)
{
	const entity_t *e = b->ent;
	float m[16], modelview[16], mvp[16];
	int rect[4], i;
	if (!r_blendtree_models.ival || !e || !e->model || (e->flags & RF_XFLIP) || b->meshes - b->firstmesh != 1 || b->shader->remapto->numdeforms)
		return false;
	R_RotateForEntity(m, modelview, e, e->model);
	Matrix4_Multiply(r_refdef.m_projection_std, modelview, mvp);
	if (!R_AliasScreenRect(b, mvp, rect))
		return false;
	if (rect[2] <= rect[0] || rect[3] <= rect[1])
		return true;	//off screen: no corners
	s->n = 4;
	s->p = BT_Alloc(v, sizeof(vec2_t) * 4);
	for (i = 0; i < 4; i++)
	{
		s->p[i][0] = rect[(i == 1 || i == 2) ? 2 : 0] - r_refdef.pxrect.x - v->w;
		s->p[i][1] = v->h - (rect[(i >= 2) ? 1 : 3] - r_refdef.pxrect.y);
	}
	BT_ShapeBox(s);
	return true;
}
static void BT_RectShape(btview_t *v, const vec2_t lo, const vec2_t hi, btshape_t *s)
{	//off screen: no corners
	int i;
	if (lo[0] > v->w || lo[1] > v->h || hi[0] < -v->w || hi[1] < -v->h)
		return;
	s->n = 4;
	s->p = BT_Alloc(v, sizeof(vec2_t) * 4);
	for (i = 0; i < 4; i++)
	{
		s->p[i][0] = (i == 1 || i == 2) ? hi[0] : lo[0];
		s->p[i][1] = (i >= 2) ? hi[1] : lo[1];
	}
	BT_ShapeBox(s);
}
//FTESurf Patch 2942: a face that is not flat, the rectangle round its corners. surf_rookie's waterfall is seven of them
static void BT_WholeShape(btview_t *v, const btpiece_t *piece, btshape_t *s)
{
	const float *t = v->mvp;
	const vec3_t *c = (const vec3_t*)piece->world;
	vec2_t lo = {FLT_MAX, FLT_MAX}, hi = {-FLT_MAX, -FLT_MAX};
	float w, x, y, e;
	unsigned int out = ~0u;
	qboolean behind = false;
	int i;
	for (i = 0; i < piece->mesh->numvertexes; i++, c++)
	{
		x = t[0]*(*c)[0] + t[4]*(*c)[1] + t[8]*(*c)[2] + t[12];
		y = t[1]*(*c)[0] + t[5]*(*c)[1] + t[9]*(*c)[2] + t[13];
		w = t[3]*(*c)[0] + t[7]*(*c)[1] + t[11]*(*c)[2] + t[15];
		e = w*1.001f + 0.01f;	//BT_Shape's
		out &= (x < -e) | (x > e)<<1 | (y < -e)<<2 | (y > e)<<3 | (w < 0.01f)<<4;
		if (!(w >= 1))
		{
			behind = true;
			continue;
		}
		x = x / w * v->w;
		y = y / w * v->h;
		lo[0] = min(lo[0], x), hi[0] = max(hi[0], x);
		lo[1] = min(lo[1], y), hi[1] = max(hi[1], y);
	}
	if (out)
		return;	//all of it past one side of the screen, or behind the eye
	if (behind)
		s->all = true;	//it reaches the eye
	else
		BT_RectShape(v, lo, hi, s);
}
static const btshape_t *BT_MemberShape(btview_t *v, btmember_t *m)
{
	const btsoup_t *s;
	vec3_t xyz[4], c;
	vec4_t p;
	vec2_t lo, hi;
	int i, j;
	if (m->shape)
		return m->shape;
	m->shape = BT_Alloc(v, sizeof(*m->shape));
	m->shape->n = 0;
	m->shape->all = false;
	if (m->piece)
	{
		if (m->from->shader->remapto->numdeforms || (m->piece->whole && !r_blendtree_sheets.ival))
			m->shape->all = true;
		else if (m->piece->whole)
			BT_WholeShape(v, m->piece, m->shape);
		else
			BT_Shape(v, v->mvp, (const vec3_t*)m->piece->world, m->piece->mesh->numvertexes, m->shape);
		return m->shape;
	}
	if (!m->item || !(s = m->item->soup))
	{	//a sprite may cover any of the screen
		if (!m->item || !BT_ModelShape(v, m->item->batch, m->shape))
			m->shape->all = true;
		return m->shape;
	}
	if (m->numunits == 1)
	{
		for (i = 0, j = 0; j < m->units[0]->num; j++)
			if (j != 3 && j != 4)	//a pair's second triangle: its last corner is the new one
			{
				VectorCopy(BT_SoupPoint(s, m->units[0]->idx[j]), xyz[i]);
				i++;
			}
		BT_Shape(v, s->matrix, (const vec3_t*)xyz, i, m->shape);
		return m->shape;
	}
	//many: the rectangle round the box round them
	lo[0] = lo[1] = FLT_MAX;
	hi[0] = hi[1] = -FLT_MAX;
	for (i = 0; i < 8; i++)
	{
		for (j = 0; j < 3; j++)
			c[j] = (i & (1<<j)) ? m->item->maxs[j] : m->item->mins[j];
		for (j = 0; j < 4; j++)
			p[j] = s->matrix[j]*c[0] + s->matrix[4+j]*c[1] + s->matrix[8+j]*c[2] + s->matrix[12+j];
		if (!(p[3] >= 1))
		{
			m->shape->all = true;
			return m->shape;
		}
		for (j = 0; j < 2; j++)
		{
			c[j] = (p[j] / p[3]) * (j ? v->h : v->w);
			lo[j] = min(lo[j], c[j]);
			hi[j] = max(hi[j], c[j]);
		}
	}
	BT_RectShape(v, lo, hi, m->shape);
	return m->shape;
}
static void BT_GroupGrow(btview_t *v, btgroup_t *g, btmember_t *m)
{
	const btshape_t *s;
	for (; m && !g->all; m = m->next)
	{
		s = BT_MemberShape(v, m);
		if (s->all)
			g->all = true;
		else if (s->n)
		{
			g->rect[0] = min(g->rect[0], s->rect[0]);
			g->rect[1] = min(g->rect[1], s->rect[1]);
			g->rect[2] = max(g->rect[2], s->rect[2]);
			g->rect[3] = max(g->rect[3], s->rect[3]);
		}
	}
}
static void BT_GroupBox(btview_t *v, btgroup_t *g)
{
	if (g->boxed)
		return;
	g->boxed = true;
	g->rect[0] = g->rect[1] = FLT_MAX;
	g->rect[2] = g->rect[3] = -FLT_MAX;
	BT_GroupGrow(v, g, g->first);
}
//a rectangle that holds all of a member, for a few multiplications where it is a piece of the map
static void BT_Rough(btview_t *v, btmember_t *m)
{
	const float *t = v->mvp, *c;
	const btshape_t *s;
	float x, y, w, r, n, f;
	m->rough[0] = m->rough[1] = -FLT_MAX;
	m->rough[2] = m->rough[3] = FLT_MAX;
	if (!m->piece)
	{
		s = BT_MemberShape(v, m);
		if (s->n)
			memcpy(m->rough, s->rect, sizeof(m->rough));
		else if (!s->all)
		{	//off screen: apart from everything
			m->rough[0] = m->rough[1] = FLT_MAX;
			m->rough[2] = m->rough[3] = -FLT_MAX;
		}
		return;
	}
	if (m->from->shader->remapto->numdeforms)
		return;
	c = m->piece->mid;
	r = m->piece->radius;
	w = t[3]*c[0] + t[7]*c[1] + t[11]*c[2] + t[15];
	if (w - r*v->reach[2] < 1)
		return;	//reaches BT_Shape's near plane
	x = t[0]*c[0] + t[4]*c[1] + t[8]*c[2] + t[12];
	y = t[1]*c[0] + t[5]*c[1] + t[9]*c[2] + t[13];
	n = 1 / (w - r*v->reach[2]);
	f = 1 / (w + r*v->reach[2]);
	w = x - r*v->reach[0]; m->rough[0] = w * (w < 0 ? n : f) * v->w;
	w = x + r*v->reach[0]; m->rough[2] = w * (w > 0 ? n : f) * v->w;
	w = y - r*v->reach[1]; m->rough[1] = w * (w < 0 ? n : f) * v->h;
	w = y + r*v->reach[1]; m->rough[3] = w * (w > 0 ? n : f) * v->h;
}
static void BT_RoughGrow(btview_t *v, btgroup_t *g, btmember_t *m)
{
	for (; m; m = m->next)
	{
		BT_Rough(v, m);
		g->rough[0] = min(g->rough[0], m->rough[0]);
		g->rough[1] = min(g->rough[1], m->rough[1]);
		g->rough[2] = max(g->rough[2], m->rough[2]);
		g->rough[3] = max(g->rough[3], m->rough[3]);
	}
}
static qboolean BT_Overlaps(btview_t *v, btgroup_t *g, btmember_t *list)
{	//list's members have their rough rectangles
	btmember_t *a, *b;
	const btshape_t *sa, *sb;
	if (!g->roughed)
	{
		g->roughed = true;
		g->rough[0] = g->rough[1] = FLT_MAX;
		g->rough[2] = g->rough[3] = -FLT_MAX;
		BT_RoughGrow(v, g, g->first);
	}
	for (a = list; a; a = a->next)
	{
		if (BT_RectsApart(g->rough, a->rough))
			continue;
		for (b = g->first; b; b = b->next)
		{
			if (BT_RectsApart(b->rough, a->rough))
				continue;
			if (a->piece && b->piece && BT_OneGlass(a->piece, b->piece))
				continue;
			sa = BT_MemberShape(v, a);
			sb = BT_MemberShape(v, b);
			if (sa->all || sb->all)
				return true;
			if (!sa->n || !sb->n || BT_RectsApart(sb->rect, sa->rect))
				continue;
			if (++v->tests > BT_TESTS || (!BT_Apart(sa, sb) && !BT_Apart(sb, sa)))
				return true;
		}
	}
	return false;
}

//the next thing in the order: into an earlier draw of its own kind when nothing since is in front of or behind it
static void BT_Emit(btview_t *v, btkind_t kind, const void *key, int sort, btitem_t *item, btmember_t *list)
{
	btgroup_t *g, *to = NULL;
	btmember_t *m;
	int look = (r_blendtree_merge.ival > (kind == BTG_FACES)) ? BT_LOOKBACK : 1;
	if (kind != BTG_BATCH)
		for (to = v->last; to && (to->kind != kind || to->key != key); to = to->prev)
			if (!--look)
			{
				to = NULL;
				break;
			}
	if (to)
	{	//panes sharing one copy must not be in front of each other
		if (to != v->last || kind == BTG_GLASS)
			for (m = list; m; m = m->next)
				BT_Rough(v, m);
		for (g = v->last; g != to && !BT_Overlaps(v, g, list); g = g->prev)
			;
		if (g != to || (kind == BTG_GLASS && BT_Overlaps(v, g, list)))
			to = NULL;
	}
	g = to;
	if (!g)
	{
		g = BT_Alloc(v, sizeof(*g));
		memset(g, 0, sizeof(*g));
		g->kind = kind;
		g->key = key;
		g->sort = sort;
		g->item = item;
		g->prev = v->last;
		if (v->last)
			v->last->next = g;
		else
			v->groups = g;
		v->last = g;
		v->ngroups++;
	}
	if (g->boxed)
		BT_GroupGrow(v, g, list);
	if (g->roughed)
		BT_RoughGrow(v, g, list);
	for (m = list; m; m = m->next)
		g->count++;
	if (list)
	{
		if (g->last)
			g->last->next = list;
		else
			g->first = list;
		for (g->last = list; g->last->next; g->last = g->last->next)
			;
	}
}

static void BT_EmitPiece(btview_t *v, btpiece_t *p, batch_t *from)
{
	btmember_t *m = BT_Alloc(v, sizeof(*m));
	const btshape_t *s;
	qboolean glass = BT_ScreenShader(from->shader) > 0;
	memset(m, 0, sizeof(*m));
	m->piece = p;
	m->from = from;
	if (glass)
	{	//no screen copy for what is off it
		s = BT_MemberShape(v, m);
		if (!s->n && !s->all)
			return;
	}
	btstats.pieces++;
	BT_Emit(v, glass ? BTG_GLASS : BTG_FACES, glass ? NULL : from, -1, NULL, m);
}

static void BT_EmitItem(btview_t *v, btitem_t *it)
{
	btmember_t *m, *list = NULL, **link = &list;
	int i, each = (it->numunits <= 32) ? 1 : it->numunits, n = it->soup ? it->numunits / each : 1;
	for (i = 0; i < n; i++)
	{
		m = BT_Alloc(v, sizeof(*m));
		memset(m, 0, sizeof(*m));
		m->item = it;
		if (it->soup)
		{
			m->units = it->units + i;
			m->numunits = each;
		}
		*link = m;
		link = &m->next;
	}
	if (it->soup)
		BT_Emit(v, BTG_SOUP, it->soup, it->sort, it, list);
	else
		BT_Emit(v, BTG_BATCH, NULL, it->sort, it, list);
}

static void BT_Attach(btview_t *v, int node, int side, btitem_t *it)
{
	btnode_t *n = &bt.nodes[node];
	btcell_t *c = n->cells;
	if (!c)
	{
		n->cells = c = BT_Alloc(v, sizeof(*c));
		memset(c, 0, sizeof(*c));
	}
	it->next = NULL;
	it->node = node;
	if (c->last[side])
		c->last[side]->next = it;
	else
		c->first[side] = it;
	c->last[side] = it;
}
static btitem_t *BT_Item(btview_t *v, batch_t *b, int sort, btsoup_t *soup, btunit_t **units, int numunits)
{
	btitem_t *it = BT_Alloc(v, sizeof(*it));
	it->next = NULL;
	it->batch = b;
	it->sort = sort;
	it->soup = soup;
	it->units = units;
	it->numunits = numunits;
	return it;
}

static int BT_SoupCut(btview_t *v, btsoup_t *s, int a, int b, float da, float db)
{
	struct btcut_s *n;
	const float *pa, *pb;
	int i;
	if (s->nnew == s->maxnew)
	{
		n = BT_Alloc(v, sizeof(*n) * (s->maxnew * 2 + 64));
		if (s->nnew)
			memcpy(n, s->made, sizeof(*n) * s->nnew);
		s->maxnew = s->maxnew * 2 + 64;
		s->made = n;
	}
	pa = BT_SoupPoint(s, a);
	pb = BT_SoupPoint(s, b);
	n = &s->made[s->nnew];
	n->a = a;
	n->b = b;
	n->f = da / (da - db);
	n->all = NULL;
	for (i = 0; i < 3; i++)
		n->xyz[i] = pa[i] + (pb[i] - pa[i]) * n->f;
	return s->norig + s->nnew++;
}
static void BT_UnitSphere(const btsoup_t *s, btunit_t *u)
{
	vec3_t mins, maxs, d;
	const float *p;
	float r = 0;
	int i, j;
	VectorCopy(BT_SoupPoint(s, u->idx[0]), mins);
	VectorCopy(mins, maxs);
	for (i = 1; i < u->num; i++)
		for (p = BT_SoupPoint(s, u->idx[i]), j = 0; j < 3; j++)
			mins[j] = min(mins[j], p[j]), maxs[j] = max(maxs[j], p[j]);
	for (j = 0; j < 3; j++)
		u->mid[j] = (mins[j] + maxs[j]) * 0.5f;
	for (i = 0; i < u->num; i++)
	{
		VectorSubtract(BT_SoupPoint(s, u->idx[i]), u->mid, d);
		r = max(r, DotProduct(d, d));
	}
	u->radius = sqrt(r);
}
static void BT_ListBox(btunit_t *const*units, int n, vec3_t mins, vec3_t maxs)
{
	int i, j;
	VectorSet(mins, FLT_MAX, FLT_MAX, FLT_MAX);
	VectorSet(maxs, -FLT_MAX, -FLT_MAX, -FLT_MAX);
	for (i = 0; i < n; i++)
		for (j = 0; j < 3; j++)
		{
			mins[j] = min(mins[j], units[i]->mid[j] - units[i]->radius);
			maxs[j] = max(maxs[j], units[i]->mid[j] + units[i]->radius);
		}
}
//a node with one marked child and no marked face orders nothing: on to the next that does
static inline int BT_Skip(int node)
{
	const btnode_t *n;
	for (n = &bt.nodes[node]; !n->own && (n->kids == 1 || n->kids == 2); n = &bt.nodes[node])
		node = n->child[n->kids - 1];
	return node;
}
//down the view's part of the tree, cutting what lies on both sides
static void BT_DropSoup(btview_t *v, btsoup_t *s, int sort, int node, btunit_t **units, int numunits)
{
	btnode_t *n;
	btitem_t *it;
	btunit_t *u, *w, **out[2];
	vec3_t normal, mins, maxs;
	float dist, d[3], lo, hi, scale;
	int i, j, k, side, count[2], size = s->size, poly[2][4], np[2], a, b, c, nearer;
	BT_ListBox(units, numunits, mins, maxs);
	for (;;)
	{	//all on one side: down a level
		node = BT_Skip(node);
		n = &bt.nodes[node];
		for (i = 0; i < 3; i++)
			normal[i] = DotProduct(n->normal, s->axis[i]);
		dist = n->dist - DotProduct(n->normal, s->origin);
		nearer = DotProduct(v->eye, n->normal) < n->dist;	//for what is in the plane: nearer than its faces
		for (lo = hi = -dist, i = 0; i < 3; i++)
		{
			lo += normal[i] * (normal[i] > 0 ? mins[i] : maxs[i]);
			hi += normal[i] * (normal[i] > 0 ? maxs[i] : mins[i]);
		}
		if (lo >= -BT_ON && hi <= BT_ON)
			side = nearer;
		else if (lo >= -BT_ON)
			side = 0;
		else if (hi <= BT_ON)
			side = 1;
		else
			break;
		if (!(n->kids & (1<<side)))
		{
			it = BT_Item(v, s->batch, sort, s, units, numunits);
			VectorCopy(mins, it->mins);
			VectorCopy(maxs, it->maxs);
			BT_Attach(v, node, side, it);
			return;
		}
		node = n->child[side];
	}
	scale = VectorLength(normal);
	out[0] = BT_Alloc(v, sizeof(*units) * numunits * 4);	//a triangle ends as two, at most
	out[1] = BT_Alloc(v, sizeof(*units) * numunits * 4);
	count[0] = count[1] = 0;
	for (i = 0; i < numunits; i++)
	{
		u = units[i];
		lo = DotProduct(u->mid, normal) - dist;
		if (fabs(lo) >= (u->radius - u->slack) * scale)
		{
			side = lo < 0;
			out[side][count[side]++] = u;
			continue;
		}
		for (a = 0, lo = hi = 0; a < u->num; a++)
		{
			d[0] = DotProduct(BT_SoupPoint(s, u->idx[a]), normal) - dist;
			lo = min(lo, d[0]);
			hi = max(hi, d[0]);
		}
		if (lo >= -BT_ON || hi <= BT_ON)
		{
			side = (lo >= -BT_ON && hi <= BT_ON) ? nearer : lo < -BT_ON;
			out[side][count[side]++] = u;
			continue;
		}
		if (min(-lo, hi) <= u->slack * scale || v->cuts >= BT_CUTS)
		{
			side = hi < -lo;
			out[side][count[side]++] = u;
			continue;
		}
		v->cuts++;
		s->cut = true;
		for (c = 0; c < u->num; c += size)
		{
			const int *idx = u->idx + c;
			np[0] = np[1] = 0;
			for (lo = hi = 0, j = 0; j < size; j++)
			{
				d[j] = DotProduct(BT_SoupPoint(s, idx[j]), normal) - dist;
				lo = min(lo, d[j]);
				hi = max(hi, d[j]);
			}
			if (lo >= -BT_ON || hi <= BT_ON)
			{	//only the other of a pair is cut
				side = (lo >= -BT_ON && hi <= BT_ON) ? nearer : lo < -BT_ON;
				for (j = 0; j < size; j++)
					poly[side][np[side]++] = idx[j];
			}
			else for (j = 0; j < size; j++)
			{
				k = (j+1) % size;
				a = idx[j];
				b = idx[k];
				if (d[j] >= -BT_ON)
					poly[0][np[0]++] = a;
				if (d[j] <= BT_ON)
					poly[1][np[1]++] = a;
				if (((d[j] > BT_ON && d[k] < -BT_ON) || (d[j] < -BT_ON && d[k] > BT_ON)) && (size != 2 || !j))
				{
					a = BT_SoupCut(v, s, a, b, d[j], d[k]);
					poly[0][np[0]++] = a;
					poly[1][np[1]++] = a;
				}
			}
			for (side = 0; side < 2; side++)
			{
				if (np[side] < size)
					continue;
				w = BT_Alloc(v, sizeof(*w));
				w->num = 0;
				w->slack = u->slack;
				for (j = size-1; j < np[side]; j++)
				{
					w->idx[w->num++] = poly[side][0];
					for (k = 1; k < size; k++)
						w->idx[w->num++] = poly[side][j - (size-1) + k];
				}
				BT_UnitSphere(s, w);
				out[side][count[side]++] = w;
			}
		}
	}
	for (side = 0; side < 2; side++)
	{
		if (!count[side])
			continue;
		if (n->kids & (1<<side))
			BT_DropSoup(v, s, sort, n->child[side], out[side], count[side]);
		else
		{
			it = BT_Item(v, s->batch, sort, s, out[side], count[side]);
			BT_ListBox(out[side], count[side], it->mins, it->maxs);
			BT_Attach(v, node, side, it);
		}
	}
}

static qboolean BT_Late(const batch_t *b)
{	//the eye's own things and those without a depth test: after everything
	return (b->flags & BEF_FORCENODEPTH) || (b->ent && (b->ent->flags & (RF_WEAPONMODEL | RF_DEPTHHACK)));
}

static void BT_SoupUnits(btview_t *v, btsoup_t *s, const int *idx)
{
	static const float edge[5][3] = {{1,0,-1.01f}, {-1,0,-1.01f}, {0,1,-1.01f}, {0,-1,-1.01f}, {0,0,-1}};	//of clip x y w: outside is above zero. A wide line may still show
	int i, j, size = s->size, n = s->numprims * size;
	const float *t = s->matrix;
	const qboolean cull = !s->batch->shader->remapto->numdeforms;
	float side[5][4], len[5], wide, w;
	btunit_t *u;
	for (i = 0; i < 5; i++)
	{
		for (j = 0; j < 4; j++)
			side[i][j] = t[j*4]*edge[i][0] + t[j*4+1]*edge[i][1] + t[j*4+3]*edge[i][2];
		len[i] = VectorLength(side[i]);
	}
	wide = sqrt(t[0]*t[0] + t[4]*t[4] + t[8]*t[8]) * v->w;
	s->units = BT_Alloc(v, sizeof(*s->units) * s->numprims);
	for (i = 0; i < n; i += u->num)
	{
		u = BT_Alloc(v, sizeof(*u));
		u->num = (size == 3 && i+6 <= n && idx[i] == idx[i+3] && idx[i+2] == idx[i+4]) ? 6 : size;
		for (j = 0; j < u->num; j++)
			u->idx[j] = idx[i+j];
		BT_UnitSphere(s, u);
		for (j = 0; j < 5 && cull; j++)
			if (DotProduct(side[j], u->mid) + side[j][3] > u->radius*len[j] + 1)
				break;
		if (j < 5 && cull)
		{
			s->culled += u->num;
			continue;
		}
		w = -DotProduct(side[4], u->mid) - side[4][3];
		//a pixel and a half; an eighth of a particle, soft as they are, 32 units at most. Maps stack sheets of fog a unit apart (surf_agony)
		u->slack = max(0, w) * 1.5f / wide;
		if (s->batch->flags & BEF_PARTICLE)
			u->slack = max(u->slack, min(u->radius, 256) * 0.125f);
		s->units[s->numunits++] = u;
	}
}
//a moving batch as triangles, or NULL when it goes by its centre. *oversize: too much to cut
static btsoup_t *BT_Soup(btview_t *v, batch_t *b, qboolean *oversize)
{
	extern void R_DB_Poly(batch_t *batch);
	const entity_t *e = b->ent;
	const mesh_t *m;
	batch_t *ob;
	btsoup_t *s;
	mesh_t *whole;
	unsigned int i, nidx = 0;
	int j, k, off, *o, *idx;
	float scale = 1;
	if (b->buildmeshes == R_DB_Poly)
	{
		b->buildmeshes(b);
		m = b->mesh[0];
		k = (b->flags & BEF_LINES) ? 2 : 3;
		if (!m->numindexes || m->numindexes / k > BT_SOUPMAX)
		{
			*oversize = m->numindexes > 0;
			return NULL;
		}
		s = BT_Alloc(v, sizeof(*s));
		memset(s, 0, sizeof(*s));
		whole = BT_Alloc(v, sizeof(*whole));
		*whole = *m;	//the builder's is shared
		s->mesh = whole;
		s->size = k;
		s->norig = m->numvertexes;
		s->numprims = m->numindexes / k;
		o = BT_Alloc(v, sizeof(int) * m->numindexes);
		for (j = 0; j < s->numprims*k; j++)
			o[j] = m->indexes[j];
		VectorSet(s->axis[0], 1, 0, 0);
		VectorSet(s->axis[1], 0, 1, 0);
		VectorSet(s->axis[2], 0, 0, 1);
		memcpy(s->matrix, v->mvp, sizeof(s->matrix));
		s->batch = b;
		BT_SoupUnits(v, s, o);
		return s;
	}
	if (b->buildmeshes || !e || !e->model || e->model->type != mod_brush || !b->mesh || b->meshes <= b->firstmesh)
		return NULL;
	//Surf_GenBrushBatches makes one mesh of a brush model's batch: find the faces again
	for (ob = NULL, j = 0; j < SHADER_SORT_COUNT && !ob; j++)
		for (ob = e->model->batches[j]; ob; ob = ob->next)
			if (ob->maxmeshes && ob->mesh[0]->xyz_array == b->mesh[b->firstmesh]->xyz_array)
				break;
	if (!ob)
		return NULL;
	m = ob->mesh[0];
	for (i = 0; i < ob->maxmeshes; i++)
	{
		const mesh_t *f = ob->mesh[i];
		off = f->xyz_array - m->xyz_array;
		if (off < 0 || !f->xyz_array || (m->st_array && f->st_array - m->st_array != off) || (m->normals_array && f->normals_array - m->normals_array != off) ||
			(m->lmst_array[0] && f->lmst_array[0] - m->lmst_array[0] != off) || (m->colors4f_array[0] && f->colors4f_array[0] - m->colors4f_array[0] != off))
			return NULL;
		nidx += f->numindexes;
	}
	if (!nidx || nidx/3 > BT_SOUPMAX)
		return NULL;
	s = BT_Alloc(v, sizeof(*s));
	memset(s, 0, sizeof(*s));
	whole = BT_Alloc(v, sizeof(*whole));
	*whole = *m;
	whole->numvertexes = ob->mesh[ob->maxmeshes-1]->xyz_array + ob->mesh[ob->maxmeshes-1]->numvertexes - m->xyz_array;
	s->mesh = whole;
	s->size = 3;
	s->norig = whole->numvertexes;
	s->batch = b;
	idx = o = BT_Alloc(v, sizeof(int) * nidx);
	for (i = 0; i < ob->maxmeshes; i++)
	{
		const mesh_t *f = ob->mesh[i];
		off = f->xyz_array - m->xyz_array;
		for (j = 0; j < f->numindexes; j++)
			*o++ = f->indexes[j] + off;
	}
	s->numprims = nidx / 3;
	if (e->scale > 0)
		scale = e->scale;
	VectorCopy(e->origin, s->origin);
	for (i = 0; i < 3; i++)
		VectorScale(e->axis[i], scale, s->axis[i]);
	for (i = 0; i < 3; i++)
		for (j = 0; j < 4; j++)
			s->matrix[i*4+j] = v->mvp[j]*s->axis[i][0] + v->mvp[4+j]*s->axis[i][1] + v->mvp[8+j]*s->axis[i][2];
	for (j = 0; j < 4; j++)
		s->matrix[12+j] = v->mvp[j]*s->origin[0] + v->mvp[4+j]*s->origin[1] + v->mvp[8+j]*s->origin[2] + v->mvp[12+j];
	BT_SoupUnits(v, s, idx);
	return s;
}

//a batch that is a brush model of the map, where the map has it: its faces are in the tree
static btsource_t *BT_Placed(const batch_t *b)
{
	const entity_t *e = b->ent;
	btsource_t *src;
	int f, i, j;
	if (b->buildmeshes || !e || !e->model || e->model->type != mod_brush || !b->mesh || b->meshes <= b->firstmesh)
		return NULL;
	f = BT_FindFace(b->mesh[b->firstmesh]->xyz_array);
	if (f < 0)
		return NULL;
	src = &bt.sources[bt.faces[f].source];
	if (src->model != e->model || src->firstface != f || src->stamp == bt.stamp || !src->tree.vbo || (e->scale && e->scale != 1))
		return NULL;
	for (i = 0; i < 3; i++)
	{
		if (fabs(e->origin[i] - src->origin[i]) > 0.05f)
			return NULL;
		for (j = 0; j < 3; j++)
			if (fabs(e->axis[i][j] - (i == j)) > 0.0001f)
				return NULL;
	}
	return src;
}

//a world batch whose faces are in the tree. The rest (captures, generated meshes) are drawn whole: a BLEND one first, others last
static qboolean BT_InTree(const batch_t *b)
{
	int f;
	if (!BT_SourceOk(b) || BT_ScreenShader(b->shader) < 0 || (f = BT_FindFace(b->mesh[b->firstmesh]->xyz_array)) < 0)
		return false;
	return !bt.sources[bt.faces[f].source].model && bt.sources[bt.faces[f].source].tree.vbo;
}

static inline qboolean BT_MarkNode(btnode_t *n)
{
	if (n->stamp == bt.stamp)
		return false;
	n->stamp = bt.stamp;
	n->cells = NULL;
	n->kids = n->own = 0;
	return true;
}
static int BT_MarkFace(int face, batch_t *from)
{
	const btface_t *f = &bt.faces[face];
	btmark_t *p;
	btnode_t *n;
	int i, k;
	qboolean first;
	for (i = 0; i < f->numpieces; i++)
	{
		p = &bt.marks[bt.facepieces[f->firstpiece + i]];
		p->stamp = bt.stamp;
		p->from = from;
		k = p->node;
		n = &bt.nodes[k];
		first = BT_MarkNode(n);
		n->own = true;
		for (; first && n->parent >= 0; k = n - bt.nodes)
		{
			n = &bt.nodes[n->parent];
			first = BT_MarkNode(n);
			n->kids |= (n->child[1] == k) ? 2 : 1;
		}
	}
	return f->numpieces;
}

static void BT_EmitCell(btview_t *v, const btnode_t *n, int side)
{
	btitem_t *it, *next;
	for (it = n->cells ? n->cells->first[side] : NULL; it; it = next)
	{
		next = it->next;
		BT_EmitItem(v, it);
	}
}
static void BT_Read(btview_t *v)
{	//far side, node, near side
	int *stack = BT_Alloc(v, sizeof(int) * (bt.depth*2 + 8)), sp = 0, k, side, i;
	btnode_t *n;
	stack[sp++] = BT_Skip(bt.root);
	while (sp)
	{
		k = stack[--sp];
		n = &bt.nodes[k < 0 ? ~k : k];
		side = DotProduct(v->eye, n->normal) >= n->dist;	//the far side: back when the eye is in front
		if (k >= 0)
		{	//first visit: come back for the rest
			stack[sp++] = ~k;
			if (n->kids & (1<<side))
				stack[sp++] = BT_Skip(n->child[side]);
			else
				BT_EmitCell(v, n, side);
			continue;
		}
		if (!n->own)
			;
		else if (n->count == 1)
		{
			if (bt.marks[n->first].stamp == bt.stamp)
				BT_EmitPiece(v, &bt.pieces[n->first], bt.marks[n->first].from);
		}
		else for (k = 0; k < 2; k++)	//in one plane, a face looking away from the eye is on the nearer solid
			for (i = n->first; i < n->first + n->count; i++)
				if (bt.marks[i].stamp == bt.stamp && bt.pieces[i].away == (k ^ !side))
					BT_EmitPiece(v, &bt.pieces[i], bt.marks[i].from);
		side = !side;
		if (n->kids & (1<<side))
			stack[sp++] = BT_Skip(n->child[side]);
		else
			BT_EmitCell(v, n, side);
	}
}

void Surf_BlendKeepMesh(batch_t *batch)
{	//buildmeshes of a cut script polygon: it has its mesh
}
static void BT_SoupVertex(const btsoup_t *s, int i, float *o)
{	//a corner it started with
	const mesh_t *m = s->mesh;
	int k;
	memset(o, 0, sizeof(float) * BTA_COUNT);
	VectorCopy(m->xyz_array[i], o);
	if (m->st_array) Vector2Copy(m->st_array[i], o+BTA_ST);
	for (k = 0; k < MAXRLIGHTMAPS; k++)
	{
		if (m->lmst_array[k]) Vector2Copy(m->lmst_array[k][i], o+BTA_LM+k*2);
		if (m->colors4f_array[k]) Vector4Copy(m->colors4f_array[k][i], o+BTA_COL+k*4);
	}
	if (m->normals_array) VectorCopy(m->normals_array[i], o+BTA_NORM);
	if (m->snormals_array) VectorCopy(m->snormals_array[i], o+BTA_NORM+3);
	if (m->tnormals_array) VectorCopy(m->tnormals_array[i], o+BTA_NORM+6);
}
static const float *BT_CutVertex(btview_t *v, btsoup_t *s, int i)
{	//a corner a cut made, once: the cuts after it start from it
	struct btcut_s *c = &s->made[i - s->norig];
	float other[BTA_COUNT], *o;
	const float *from;
	int k;
	if (c->all)
		return c->all;
	o = BT_Alloc(v, sizeof(float) * BTA_COUNT);
	if (c->a < s->norig)
		BT_SoupVertex(s, c->a, o);
	else
		memcpy(o, BT_CutVertex(v, s, c->a), sizeof(float) * BTA_COUNT);
	if (c->b < s->norig)
		BT_SoupVertex(s, c->b, other);
	from = (c->b < s->norig) ? other : BT_CutVertex(v, s, c->b);
	for (k = 0; k < BTA_COUNT; k++)
		o[k] += (from[k] - o[k]) * c->f;
	return c->all = o;
}
static batch_t *BT_SoupBatch(btview_t *v, const btgroup_t *g)
{
	btsoup_t *s = g->item->soup;
	const btmember_t *mb;
	const btunit_t *u;
	const mesh_t *src = s->mesh;
	batch_t *b;
	mesh_t *m;
	const float *o;
	int n = 0, i, j, k, a, w, nv = 0, total;
	for (mb = g->first; mb; mb = mb->next)
		for (w = 0; w < mb->numunits; w++)
			n += mb->units[w]->num;
	b = BT_Alloc(v, sizeof(*b));
	*b = *s->batch;
	b->next = NULL;
	if (!s->cut && n + s->culled == s->numprims * s->size)
		return b;
	total = s->norig + s->nnew;
	if (!s->remap)
	{
		s->remap = BT_Alloc(v, sizeof(int) * total);
		memset(s->remap, 0xff, sizeof(int) * total);
	}
	m = BT_Alloc(v, sizeof(*m));
	memset(m, 0, sizeof(*m));
	m->indexes = BT_Alloc(v, sizeof(index_t) * n);
	for (mb = g->first; mb; mb = mb->next)
		for (w = 0; w < mb->numunits; w++)
		for (u = mb->units[w], i = 0; i < u->num; i++)
		{
			k = u->idx[i];
			if (s->remap[k] < 0)
				s->remap[k] = nv++;
			m->indexes[m->numindexes++] = s->remap[k];
		}
	m->numvertexes = nv;
	m->xyz_array = BT_Alloc(v, sizeof(vecV_t) * nv);
	if (src->st_array) m->st_array = BT_Alloc(v, sizeof(vec2_t) * nv);
	for (k = 0; k < MAXRLIGHTMAPS; k++)
	{
		if (src->lmst_array[k]) m->lmst_array[k] = BT_Alloc(v, sizeof(vec2_t) * nv);
		if (src->colors4f_array[k]) m->colors4f_array[k] = BT_Alloc(v, sizeof(vec4_t) * nv);
	}
	if (src->normals_array) m->normals_array = BT_Alloc(v, sizeof(vec3_t) * nv);
	if (src->snormals_array) m->snormals_array = BT_Alloc(v, sizeof(vec3_t) * nv);
	if (src->tnormals_array) m->tnormals_array = BT_Alloc(v, sizeof(vec3_t) * nv);
	for (mb = g->first; mb; mb = mb->next)
		for (w = 0; w < mb->numunits; w++)
		for (u = mb->units[w], i = 0; i < u->num; i++)
		{
			k = u->idx[i];
			j = s->remap[k];
			if (j < 0)
				continue;	//done
			s->remap[k] = -1;
			if (k < s->norig)
			{
				VectorCopy(src->xyz_array[k], m->xyz_array[j]);
				if (m->st_array) Vector2Copy(src->st_array[k], m->st_array[j]);
				for (a = 0; a < MAXRLIGHTMAPS; a++)
				{
					if (m->lmst_array[a]) Vector2Copy(src->lmst_array[a][k], m->lmst_array[a][j]);
					if (m->colors4f_array[a]) Vector4Copy(src->colors4f_array[a][k], m->colors4f_array[a][j]);
				}
				if (m->normals_array) VectorCopy(src->normals_array[k], m->normals_array[j]);
				if (m->snormals_array) VectorCopy(src->snormals_array[k], m->snormals_array[j]);
				if (m->tnormals_array) VectorCopy(src->tnormals_array[k], m->tnormals_array[j]);
				continue;
			}
			o = BT_CutVertex(v, s, k);
			VectorCopy(o, m->xyz_array[j]);
			if (m->st_array) Vector2Copy(o+BTA_ST, m->st_array[j]);
			for (k = 0; k < MAXRLIGHTMAPS; k++)
			{
				if (m->lmst_array[k]) Vector2Copy(o+BTA_LM+k*2, m->lmst_array[k][j]);
				if (m->colors4f_array[k]) Vector4Copy(o+BTA_COL+k*4, m->colors4f_array[k][j]);
			}
			if (m->normals_array) VectorCopy(o+BTA_NORM, m->normals_array[j]);
			if (m->snormals_array) VectorCopy(o+BTA_NORM+3, m->snormals_array[j]);
			if (m->tnormals_array) VectorCopy(o+BTA_NORM+6, m->tnormals_array[j]);
		}
	b->mesh = BT_Alloc(v, sizeof(mesh_t*));
	b->mesh[0] = m;
	b->firstmesh = 0;
	b->meshes = b->maxmeshes = 1;
	b->vbo = NULL;
	b->buildmeshes = s->batch->buildmeshes ? Surf_BlendKeepMesh : NULL;
	btstats.cutthings++;
	return b;
}

//r_blendtree_check: of two flat things that share pixels, is the one drawn later the nearer there?
typedef struct
{
	const btshape_t *shape;
	vec3_t	normal;
	float	dist;
	qboolean moving;	//two of these in one gap keep the order they were given
	float	slack;
	int		node;
} btcheck_t;
static qboolean BT_CheckPlane(btcheck_t *c, const btshape_t *shape, const vec3_t a, const vec3_t b, const vec3_t d)
{
	vec3_t e1, e2;
	VectorSubtract(b, a, e1);
	VectorSubtract(d, a, e2);
	CrossProduct(e1, e2, c->normal);
	if (shape->all || shape->n < 3 || VectorNormalize(c->normal) < 0.01f)
		return false;
	c->dist = DotProduct(a, c->normal);
	c->shape = shape;
	return true;
}
static float BT_CheckOverlap(const btshape_t *a, const btshape_t *b, vec2_t mid)
{	//the area of what they share, and its middle. 0: a sliver under half a pixel wide, along an edge they have in common
	vec2_t buf[2][BT_MAXPOLY*2+8];
	int n = a->n, m, i, j, k, cur = 0;
	float turn = 0, da, db, f, area = 0, edge = 0;
	memcpy(buf[0], a->p, sizeof(vec2_t) * n);
	for (i = 0; i < b->n; i++)
		j = (i+1) % b->n, turn += b->p[i][0]*b->p[j][1] - b->p[j][0]*b->p[i][1];
	for (i = 0; i < b->n && n > 2; i++)
	{
		float nx, ny, d;
		j = (i+1) % b->n;
		nx = b->p[i][1] - b->p[j][1];
		ny = b->p[j][0] - b->p[i][0];
		if (turn < 0)
			nx = -nx, ny = -ny;
		d = nx*b->p[i][0] + ny*b->p[i][1];
		for (m = 0, j = 0; j < n && m < BT_MAXPOLY*2+4; j++)
		{
			k = (j+1) % n;
			da = nx*buf[cur][j][0] + ny*buf[cur][j][1] - d;
			db = nx*buf[cur][k][0] + ny*buf[cur][k][1] - d;
			if (da >= 0)
			{
				Vector2Copy(buf[cur][j], buf[!cur][m]);
				m++;
			}
			if ((da >= 0) != (db >= 0))
			{
				f = da / (da - db);
				buf[!cur][m][0] = buf[cur][j][0] + (buf[cur][k][0] - buf[cur][j][0]) * f;
				buf[!cur][m++][1] = buf[cur][j][1] + (buf[cur][k][1] - buf[cur][j][1]) * f;
			}
		}
		cur = !cur;
		n = m;
	}
	if (n < 3)
		return 0;
	mid[0] = mid[1] = 0;
	for (i = 0; i < n; i++)
	{
		j = (i+1) % n;
		area += buf[cur][i][0]*buf[cur][j][1] - buf[cur][j][0]*buf[cur][i][1];
		edge += sqrt((buf[cur][i][0]-buf[cur][j][0])*(buf[cur][i][0]-buf[cur][j][0]) + (buf[cur][i][1]-buf[cur][j][1])*(buf[cur][i][1]-buf[cur][j][1]));
		mid[0] += buf[cur][i][0] / n;
		mid[1] += buf[cur][i][1] / n;
	}
	area = fabs(area) * 0.5f;
	return (area*2 < edge*0.5f) ? 0 : area;
}
//the node that put a and b in order
static const btnode_t *BT_Between(int a, int b)
{
	int i, da = 0, db = 0;
	for (i = a; i >= 0; i = bt.nodes[i].parent) da++;
	for (i = b; i >= 0; i = bt.nodes[i].parent) db++;
	for (; da > db; da--) a = bt.nodes[a].parent;
	for (; db > da; db--) b = bt.nodes[b].parent;
	for (; a != b; b = bt.nodes[b].parent) a = bt.nodes[a].parent;
	return &bt.nodes[a];
}
static void BT_Check(btview_t *v)
{
	btcheck_t *list;
	const btgroup_t *g;
	btmember_t *m;
	const btshape_t *shape;
	vec3_t w[3], dir;
	vec2_t mid;
	const float *view = r_refdef.m_view, *proj = r_refdef.m_projection_std;
	float da, db, ta, tb;
	int n = 0, i, j, k;
	for (g = v->groups; g; g = g->next)
		n += g->count;
	list = BZ_Malloc(sizeof(*list) * (n*2 + 1));
	for (n = 0, g = v->groups; g; g = g->next)
		for (m = g->first; m; m = m->next)
		{
			if (m->piece)
			{
				shape = BT_MemberShape(v, m);
				if (m->piece->whole || shape->all || shape->n < 3)
					continue;
				list[n].shape = shape;
				list[n].moving = false;
				list[n].slack = 0;
				list[n].node = m->piece->node;
				VectorCopy(bt.nodes[m->piece->node].normal, list[n].normal);	//its own plane
				list[n++].dist = bt.nodes[m->piece->node].dist;
			}
			else if (m->item && m->item->soup && m->item->soup->size == 3 && m->numunits == 1)
			{
				const btsoup_t *s = m->item->soup;
				const btunit_t *u = m->units[0];
				for (k = 0; k < u->num; k += 3)
				{
					btshape_t *tri = BT_Alloc(v, sizeof(*tri));
					vec3_t own[3];
					for (i = 0; i < 3; i++)
					{
						const float *l = BT_SoupPoint(s, u->idx[k+i]);
						VectorCopy(l, own[i]);
						for (j = 0; j < 3; j++)
							w[i][j] = s->origin[j] + l[0]*s->axis[0][j] + l[1]*s->axis[1][j] + l[2]*s->axis[2][j];
					}
					BT_Shape(v, s->matrix, (const vec3_t*)own, 3, tri);
					list[n].moving = true;
					list[n].slack = (v->cuts >= BT_CUTS) ? FLT_MAX : u->slack * VectorLength(s->axis[0]);
					list[n].node = m->item->node;
					if (BT_CheckPlane(&list[n], tri, w[0], w[1], w[2]))
						n++;
				}
			}
		}
	for (i = 0; i < n; i++)
		for (j = i+1; j < n; j++)
		{
			if ((list[i].moving && list[j].moving) || BT_RectsApart(list[i].shape->rect, list[j].shape->rect) || BT_CheckOverlap(list[i].shape, list[j].shape, mid) < 2)
				continue;
			if (fabs(mid[0]) > v->w || fabs(mid[1]) > v->h)
				continue;
			for (k = 0; k < 3; k++)	//from the axes: an inverted matrix is a pixel out far away
				dir[k] = view[k*4]*(mid[0]/v->w + proj[8])/proj[0] + view[k*4+1]*(mid[1]/v->h + proj[9])/proj[5] - view[k*4+2];
			VectorNormalize(dir);
			da = DotProduct(dir, list[i].normal);
			db = DotProduct(dir, list[j].normal);
			if (fabs(da) < 0.001f || fabs(db) < 0.001f)
				continue;	//edge on
			ta = fabs((list[i].dist - DotProduct(v->eye, list[i].normal)) / da);
			tb = fabs((list[j].dist - DotProduct(v->eye, list[j].normal)) / db);
			btstats.pairs++;
			if (tb > ta + 0.5f/min(fabs(da), fabs(db)) + ta*0.0001f)
			{	//what was left uncut reaches over the plane between them
				float slack = max(list[i].slack, list[j].slack);
				if (slack > 0 && tb - ta <= (slack + 0.5f) / max(0.001f, fabs(DotProduct(dir, BT_Between(list[i].node, list[j].node)->normal))) + ta*0.0001f)
					continue;
				if (btstats.wrong++ < 4)
					Con_Printf("  wrong: at %.0f and %.0f along the ray, facing %.4f and %.4f, planes %.4f %.4f %.4f %.3f and %.4f %.4f %.4f %.3f, %.1f px\n", ta, tb, da, db,
						list[i].normal[0], list[i].normal[1], list[i].normal[2], list[i].dist, list[j].normal[0], list[j].normal[1], list[j].normal[2], list[j].dist, BT_CheckOverlap(list[i].shape, list[j].shape, mid));
				btstats.worst = max(btstats.worst, tb - ta);
			}
		}
	BZ_Free(list);
}

static void BT_Out(btview_t *v, batch_t *b, int kind)
{
	v->out.copy[v->out.count] = 0;
	v->out.list[v->out.count] = b;
	v->out.kind[v->out.count++] = kind;
}
static void BT_OutCopy(btview_t *v, const btgroup_t *g)
{	//of the draw added last
	v->out.list[v->out.count-1]->flags |= BEF_FRESHCOPY;
	v->out.copy[v->out.count-1] = g->copy;
	memcpy(v->out.rect[v->out.count-1], g->run, sizeof(g->run));
	btstats.copies++;
	btstats.parts += g->copy == 2;
}
//a copy stops the card for some 45 us, and surf_sidelines has 140 panes behind each other: only the largest take one
static void BT_CopyBudget(btview_t *v)
{
	btgroup_t *g, **list;
	const int most = r_blendtree_copies.ival;
	float *area, x, y;
	int n = 0, i, j, best;
	for (g = v->groups; g; g = g->next)
		n += g->kind == BTG_GLASS;
	if (most <= 0 || n <= most)
		return;
	list = BT_Alloc(v, sizeof(*list) * n);
	area = BT_Alloc(v, sizeof(*area) * n);
	for (n = 0, g = v->groups; g; g = g->next)
	{
		if (g->kind != BTG_GLASS)
			continue;
		BT_GroupBox(v, g);
		x = min(g->rect[2], v->w) - max(g->rect[0], -v->w);
		y = min(g->rect[3], v->h) - max(g->rect[1], -v->h);
		area[n] = g->all ? FLT_MAX : (x > 0 && y > 0) ? x*y : 0;
		g->copy = 0;
		list[n++] = g;
	}
	list[0]->copy = 1;	//the others need one to go back to
	area[0] = -1;
	for (i = 1; i < most; i++)
	{
		for (best = 0, j = 1; j < n; j++)
			if (area[j] >= area[best])
				best = j;	//of two alike the nearer
		list[best]->copy = 1;
		area[best] = -1;
	}
}
//which groups take a screen copy, and where all is that is drawn until the next: the renderers copy only what changed
static void BT_Copies(btview_t *v)
{
	btgroup_t *g, *open = NULL, *final = NULL;
	const pxrect_t *px = &r_refdef.pxrect;
	float box[4] = {0};
	qboolean known = false;
	int i;
	for (g = v->groups; g; g = g->next)
		g->copy = g->kind == BTG_GLASS || (g->kind == BTG_SOUP && BT_ScreenShader(g->item->batch->shader) > 0);
	BT_CopyBudget(v);
	for (g = v->groups; g; g = g->next)
		if (g->copy)
			final = g;
	for (g = v->groups; g; g = g->next)
	{
		if (g->copy)
		{
			if (open && known && box[2] > box[0] && r_refdef.mindist >= 1)	//BT_Shape stops at one unit
			{	//with room for a wide line and a multisampled edge
				open->copy = 2;
				open->run[0] = bound(px->x, px->x + (int)floor(v->w + box[0]) - 8, px->x + px->width);
				open->run[1] = bound(px->y, px->y + (int)floor(v->h - box[3]) - 8, px->y + px->height);
				open->run[2] = bound(px->x, px->x + (int)ceil(v->w + box[2]) + 8, px->x + px->width);
				open->run[3] = bound(px->y, px->y + (int)ceil(v->h - box[1]) + 8, px->y + px->height);
			}
			if (g == final)
				return;
			open = g;
			known = true;
			box[0] = box[1] = FLT_MAX;
			box[2] = box[3] = -FLT_MAX;
		}
		if (!open || !known)
			continue;
		BT_GroupBox(v, g);
		if (g->all)
			known = false;
		else
			for (i = 0; i < 2; i++)
				box[i] = min(box[i], g->rect[i]), box[2+i] = max(box[2+i], g->rect[2+i]);
	}
}

/*
The view's BLEND, ADDITIVE and NEAREST draws, back to front, or NULL when the buckets do as they are: no tree, or no
see-through face of the map in sight. things: the entity lists by sort; ordered: the same as arrays where the renderer has
put them in an order of its own. Free with Surf_BlendOrderFree once drawn, last made first.
*/
blendorder_t *Surf_BlendOrder(batch_t **world, batch_t **things, batch_t ***ordered)
{
	static const int sorts[3] = {SHADER_SORT_BLEND, SHADER_SORT_ADDITIVE, SHADER_SORT_NEAREST};
	btview_t *v;
	batch_t *b, **o;
	btitem_t *it, *lates = NULL, **late = &lates, *lasts = NULL, **last = &lasts, *firsts = NULL, *moving = NULL, **mlink = &moving, *next;
	btgroup_t *g;
	btmember_t *m, *n;
	btsource_t *src;
	btsoup_t *soup;
	float inv[16];
	double start;
	qboolean oversize;
	unsigned int marked = 0, i, k;
	int s, f, node, side;

	if (!world || !cl.worldmodel || world != cl.worldmodel->batches || !BT_Ready())
		return NULL;
	if (bt_nestframe != cls.framecount)
	{	//an error unwound past the frees
		bt_nestframe = cls.framecount;
		bt_nest = 0;
	}
	if (bt_nest >= BT_NEST || r_refdef.m_projection_std[15] != 0 || !Matrix4_Invert(r_refdef.m_view, inv))
		return NULL;
	start = Sys_DoubleTime();
	v = &btviews[bt_nest];
	BT_Reset(v);
	VectorCopy(inv+12, v->eye);
	Matrix4_Multiply(r_refdef.m_projection_std, r_refdef.m_view, v->mvp);
	v->w = max(1, r_refdef.pxrect.width) * 0.5f;
	v->h = max(1, r_refdef.pxrect.height) * 0.5f;
	for (i = 0; i < 3; i++)
		v->reach[i] = sqrt(v->mvp[i+(i==2)]*v->mvp[i+(i==2)] + v->mvp[4+i+(i==2)]*v->mvp[4+i+(i==2)] + v->mvp[8+i+(i==2)]*v->mvp[8+i+(i==2)]);
	if (!++bt.stamp)
		bt.stamp++;

	k = 0;
	for (s = 0; s < 3; s++)
		for (b = world[sorts[s]]; b; b = b->next)
		{
			if (b->meshes <= b->firstmesh)
				continue;
			if (!BT_InTree(b))
			{
				k++;
				continue;
			}
			for (i = b->firstmesh; i < b->meshes; i++)
			{
				if ((f = BT_FindFace(b->mesh[i]->xyz_array)) < 0)
				{	//it would not be drawn
					if (!b->mesh[i]->numindexes || !b->mesh[i]->numvertexes)
						continue;
					Con_DPrintf("r_blendtree: a face of %s is missing: the old order stays\n", b->shader->name);
					bt.failed = true;
					return NULL;
				}
				marked += BT_MarkFace(f, b);
			}
		}
	for (s = 0; s < 3; s++)
	{
		o = ordered ? ordered[sorts[s]] : NULL;
		for (b = o ? *o++ : things[sorts[s]]; b; b = o ? *o++ : b->next)
		{
			if (b->meshes == b->firstmesh)
				continue;
			if (BT_Late(b))
			{
				*late = it = BT_Item(v, b, s, NULL, NULL, 0);
				late = &it->next;
			}
			else if ((src = BT_Placed(b)) && BT_SourceOk(b) && BT_ScreenShader(b->shader) >= 0)
			{
				src->stamp = bt.stamp;
				for (f = src->firstface; f < src->firstface + src->numfaces; f++)
					marked += BT_MarkFace(f, b);
			}
			else
			{
				*mlink = it = BT_Item(v, b, s, NULL, NULL, 0);
				mlink = &it->next;
			}
		}
	}
	if (!marked)
		return NULL;
	btstats.views++;

	for (it = moving; it; it = next)
	{
		next = it->next;
		b = it->batch;
		oversize = false;
		soup = r_blendtree_things.ival ? BT_Soup(v, b, &oversize) : (oversize = true, NULL);
		btstats.things++;
		if (soup)
		{
			btstats.prims += soup->numprims;
			if (soup->numunits)
				BT_DropSoup(v, soup, it->sort, bt.root, soup->units, soup->numunits);
			continue;
		}
		if (oversize || !b->ent || b->ent == &r_worldentity)
		{
			it->next = NULL;
			*last = it;
			last = &it->next;
			continue;
		}
		VectorCopy(b->ent->origin, it->mid);
		if (b->ent->model && (b->ent->rtype == RT_MODEL))
		{
			const model_t *model = b->ent->model;
			float scale = b->ent->scale > 0 ? b->ent->scale : 1, half = 0;
			vec3_t away;
			for (i = 0; i < 3; i++)
			{
				VectorMA(it->mid, (model->mins[i] + model->maxs[i]) * 0.5f * scale, b->ent->axis[i], it->mid);
				half = max(half, (model->maxs[i] - model->mins[i]) * 0.5f * scale);
			}
			VectorSubtract(v->eye, it->mid, away);
			if (half > 2048 && DotProduct(away, away) < half*half)
			{	//a sky dome: the eye is inside it, and so is all the rest
				it->next = firsts;
				firsts = it;
				continue;
			}
		}
		for (node = BT_Skip(bt.root); ; node = BT_Skip(bt.nodes[node].child[side]))
		{
			side = DotProduct(it->mid, bt.nodes[node].normal) < bt.nodes[node].dist;
			if (!(bt.nodes[node].kids & (1<<side)))
				break;
		}
		BT_Attach(v, node, side, it);
	}
	BT_Read(v);
	BT_Copies(v);
	if (r_blendtree_check.ival)
		BT_Check(v);

	//the list: at most a draw for every group, every pane of a shared copy, and what stayed outside
	for (i = k + 1, g = v->groups; g; g = g->next)
		i += (g->kind == BTG_GLASS) ? g->count : 1;
	for (it = firsts; it; it = it->next)
		i++;
	for (it = lasts; it; it = it->next)
		i++;
	for (it = lates; it; it = it->next)
		i++;
	v->out.list = BT_Alloc(v, sizeof(*v->out.list) * i);
	v->out.kind = BT_Alloc(v, i);
	v->out.copy = BT_Alloc(v, i);
	v->out.rect = BT_Alloc(v, sizeof(*v->out.rect) * i);
	v->out.count = 0;
	for (it = firsts; it; it = it->next)
		BT_Out(v, it->batch, it->sort);
	for (b = world[SHADER_SORT_BLEND]; b && k; b = b->next)
		if (b->meshes > b->firstmesh && !BT_InTree(b))
			BT_Out(v, b, BLENDORDER_WORLD), k--;
	for (g = v->groups; g; g = g->next)
	{
		if (g->kind == BTG_BATCH)
		{
			BT_Out(v, g->item->batch, g->sort);
			continue;
		}
		if (g->kind == BTG_SOUP)
		{
			b = BT_SoupBatch(v, g);
			BT_Out(v, b, g->copy ? BLENDORDER_GLASS : BLENDORDER_WORLD);
			if (g->copy)
				BT_OutCopy(v, g);
			continue;
		}
		for (m = g->first, i = 0; m; m = m->next)
		{	//a draw for each batch in it, in the order met
			if (!m->piece)
				continue;
			b = BT_Alloc(v, sizeof(*b));
			*b = *m->from;
			b->next = NULL;
			b->vbo = bt.sources[m->piece->source].tree.vbo;
			b->user.bmodel.sortsequence = 0;	//a list of this view only: not for vk_world_index_cache
			b->mesh = BT_Alloc(v, sizeof(mesh_t*) * g->count);
			b->firstmesh = b->meshes = 0;
			BT_JoinStart();
			for (n = m; n; n = n->next)
				if (n->piece && n->from == m->from && (n == m || BT_JoinPast(n->piece)))
				{
					b->mesh[b->meshes++] = n->piece->mesh;
					if (n != m)
						n->piece = NULL;
				}
				else if (n->piece)
					BT_JoinSkip(n->piece);
			b->maxmeshes = b->meshes;
			BT_Out(v, b, g->kind == BTG_GLASS ? BLENDORDER_GLASS : BLENDORDER_WORLD);
			if (g->copy && !i++)
				BT_OutCopy(v, g);
		}
	}
	for (s = 1; s < 3; s++)
		for (b = world[sorts[s]]; b && k; b = b->next)
			if (b->meshes > b->firstmesh && !BT_InTree(b))
				BT_Out(v, b, BLENDORDER_WORLD), k--;
	for (it = lasts; it; it = it->next)
		BT_Out(v, it->batch, it->sort);
	for (it = lates; it; it = it->next)
		BT_Out(v, it->batch, it->sort);
	v->out.list[v->out.count] = NULL;
	btstats.groups += v->ngroups;
	btstats.draws += v->out.count;
	btstats.tests += v->tests;
	btstats.time += Sys_DoubleTime() - start;
	bt_nest++;
	return &v->out;
}
void Surf_BlendOrderFree(blendorder_t *o)
{
	if (o && bt_nest > 0)
		bt_nest--;
}

static void BT_Info_f(void)
{
	unsigned int n = max(1, btstats.views);
	if (!BT_Ready())
		Con_Printf("r_blendtree: %s\n", !(bt.model && bt.failed) ? "not in use" : bt.empty ? "no see-through faces to order on this map" : "it could not be made for this map: the old order");
	else
		Con_Printf("r_blendtree: %i faces of %i batches, %i pieces after %i cuts, %i nodes, depth %i, built in %.1f ms\n",
			bt.numfaces, bt.numsources, bt.numpieces, bt.splits, bt.numnodes, bt.depth, bt.buildtime * 1000);
	Con_Printf("  %u views since the last call; each: %.1f pieces drawn, %.1f moving things (%.0f triangles, %.1f cut), %.1f groups, %.1f draws, %.1f screen copies (%.1f followed by one of a part), %.1f overlap tests, %.1f us\n",
		btstats.views, (double)btstats.pieces/n, (double)btstats.things/n, (double)btstats.prims/n, (double)btstats.cutthings/n, (double)btstats.groups/n,
		(double)btstats.draws/n, (double)btstats.copies/n, (double)btstats.parts/n, (double)btstats.tests/n, btstats.time*1e6/n);
	if (btstats.pairs || r_blendtree_check.ival)
		Con_Printf("  r_blendtree_check: %u overlapping pairs, %u in the wrong order (by up to %.1f units)\n", btstats.pairs, btstats.wrong, btstats.worst);
	memset(&btstats, 0, sizeof(btstats));
}
static void BT_Register(void)
{
	Cvar_Register(&r_blendtree, "Graphical Nicaties");
	Cvar_Register(&r_blendtree_merge, "Graphical Nicaties");
	Cvar_Register(&r_blendtree_copies, "Graphical Nicaties");
	Cvar_Register(&r_blendtree_models, "Graphical Nicaties");
	Cvar_Register(&r_blendtree_sheets, "Graphical Nicaties");
	Cvar_Register(&r_blendtree_solids, "Graphical Nicaties");
	Cvar_Register(&r_blendtree_check, "Graphical Nicaties");
	Cvar_Register(&r_blendtree_things, "Graphical Nicaties");
	Cvar_Register(&r_skipinvisible, "Graphical Nicaties");
	Cmd_AddCommandD("r_blendtree_info", BT_Info_f, "Debug: the size of the see-through order's tree and what the views since the last call drew from it.");
}
