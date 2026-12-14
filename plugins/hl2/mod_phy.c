/*
===========================================================================
  mod_phy.c -- Source .phy VPhysics collision hulls.          FTESurf Build 8

  WHAT THIS IS FOR.

  Until now every Source model in this plugin collided against its VISIBLE
  MESH.  Mod_LoadHL2Model finished by handing mod->meshinfo -- the render
  geometry -- straight to BIH_BuildAlias, and mod_vbsp.c put a BIH_MODEL leaf
  per solid static prop into the world tree pointing at that same model.  The
  file's own header comment admitted it:

      "Static Props - these are solid, but use the visible mesh for collisions
       instead of the special/simpler collision mesh."

  Source does not do that.  Every solid model ships a sibling `.phy` holding a
  VPhysics hull, and that hull is what the player collides with.  The two are
  not the same shape and are not meant to be: props_c17/fence01a is 12
  collision triangles (two boxes) against a render mesh with every rail, post
  and wire in it.  Colliding against the render mesh makes the game STRICTER
  than Source everywhere a prop has foliage, a railing, a grate or a skirt --
  which is exactly the shape of "an invisible block stopped me mid-surf".

  WHAT WAS MEASURED BEFORE ANY OF THIS WAS WRITTEN.

  Every .phy in the mounted CS:S and Half-Life 2 archives was extracted and run
  through this algorithm offline: 3,084 files, 3,081 of them valid, ZERO parse
  failures.  Of those, 2,922 pass the acceptance rules below, and against the
  MDL's own hull bounds the assembled hull's worst overshoot is
      median -0.28   p99 -0.25   (units; negative == INSIDE the render bounds)
  which is what a simplified collision hull should look like.  Only 16 of 2,922
  stick out by more than 4 units and every one of those is a jointed model whose
  solid is expressed in a bone's space -- see THE BOUNDS CHECK below, which is
  what catches them.

  Coordinate convention: IVP works in metres and in its own axis order.  The
  mapping was NOT taken from memory -- all 48 signed axis permutations were
  fitted against the MDL hull bounds of every sample, and one wins by a factor
  of twelve over the next distinguishable candidate:

      HL = ( ivp.x, ivp.z, -ivp.y ) * (1 / 0.0254)

===========================================================================
*/

#include "../plugin.h"
#include "../engine/common/com_mesh.h"

/* IVP is metric; Source is inches.  0.0254 m per inch. */
#define PHY_IVP2HL          (1.0f / 0.0254f)

/* sizeof(IVP_Compact_Ledgetree_Node): two offsets, a sphere, three box bytes
   and a pad.  Getting this wrong walks the tree into hyperspace, so it is
   spelled out rather than sizeof()'d off a struct the compiler may pad. */
#define PHY_NODE_SIZE       28

/* sizeof(IVP_Compact_Triangle): a packed index word plus three 4-byte edges. */
#define PHY_TRI_SIZE        16

/* sizeof(IVP_U_Float_Point4): xyz plus an unused w. */
#define PHY_POINT_SIZE      16

/* The only compact-surface version this parser has ever been checked against.
   Every one of the 3,081 valid files in CS:S and HL2 is 256.  257 exists in
   Strata Source content (two weapon models in Momentum's own tree) and moves
   at least one field; it is REFUSED rather than guessed at, because a hull
   parsed at the wrong offset is not a failure you can see -- it is a plausible
   solid in the wrong place. */
#define PHY_VERSION_IVPS    256

/* modelType 0 is IVP_COMPACT_SURFACE.  Anything else (mopp) is a different
   structure entirely. */
#define PHY_MODELTYPE_IVPS  0

/* Sanity caps.  These are diagnostics, not limits: nothing legitimate comes
   close, so tripping one means the file is not what we think it is. */
#define PHY_MAX_SOLIDS      256
#define PHY_MAX_LEDGES      65536
#define PHY_MAX_TRIS        1048576

/* Depth-first walk stack.  Sized generously rather than tightly: a balanced
   tree over 65536 leaves is 16 deep, and this bounds the DEGENERATE case, which
   is the one a malformed file produces.  Heap-allocated, not static -- models
   load on worker threads (VBSP_BuildBIHMain says so), so anything file-scope
   and mutable here would be two props racing over one buffer. */
#define PHY_MAX_DEPTH       1024

/* FTESurf Patch 888: index_t is 16 bits.  The old layout copied a ledge's points once
   PER LEDGE and its indices wrapped past this many; mover <= 8 still traces that
   wrapped hull, so its triangles never reach past the first PHY_OLD_KEEP copies. */
#define PHY_OLD_KEEP        65536
typedef char phy_index_t_is_16_bits[sizeof(index_t) == 2 ? 1 : -1];	/*a wider one moves the wrap*/

/*
  THE BOUNDS CHECK, and why it is not optional.

  A .phy solid belongs to a rigid body.  For a static prop that body is the
  whole model and the hull is in model space -- which is what the 2,922-sample
  measurement above confirms.  For a JOINTED model (a ragdoll, an animated
  door, a gib) each solid is expressed in its bone's space, and merging those
  without the bind-pose transform puts the hull somewhere the model is not.

  Two guards, because one is not enough:

    - solidCount must be 1.  A multi-solid .phy IS a jointed body by
      definition; 162 of the 3,084 samples are, and every one of the worst
      offenders was among them.
    - and even then, the assembled hull must sit inside the model's own bounds
      plus this slack.  That catches the single-solid animated props (doors,
      an APC, a ladder set) whose one solid is still bone-relative.

  8 units is comfortably above the p99 residual of -0.25 and rejects all 16
  outliers.  A rejection costs nothing: the caller falls back to the render
  mesh, which is exactly the behaviour that shipped in build 7.
*/
#define PHY_BOUNDS_SLACK    8.0f

/*
  Census, so "is the .phy actually being used" is a number rather than a hope.
  Counted across every model loaded since the last map change and printed by
  mod_vbsp's static-prop report.  Written from model-loading WORKER THREADS, so
  these are deliberately plain counters whose exact totals do not matter --
  a lost increment costs a diagnostic, never correctness.
*/
volatile int phy_stat_hull;      /* used the .phy hull */
volatile int phy_stat_nofile;    /* no .phy shipped -- render mesh */
volatile int phy_stat_jointed;   /* multi-solid -- a SUBSET of phy_stat_rejected */
volatile int phy_stat_rejected;  /* had a .phy, did not use it (any reason) */
volatile int phy_stat_bbox;      /* hl2_propcollision 2 */
volatile int phy_stat_tris;      /* total collision triangles from hulls */
/*FTESurf Patch 317.  The winding census, so "every .phy in the library is inside
  out" is a number this build printed rather than a claim from an offline script.
  _inv counts faces already CLOCKWISE from outside (correct for the BIH as
  shipped); _out counts ANTICLOCKWISE ones (the ones that need re-winding).  If
  _out is not ~100% of the total on a real map, the premise of the patch is
  wrong and the cvar should go back to 0. */
volatile int phy_stat_tris_outward;   /* anticlockwise from outside -> was inverted for the BIH */
volatile int phy_stat_tris_inverted;  /* already clockwise -> was correct */
volatile int phy_stat_unwrapped;      /* Patch 888: hulls whose old indices wrapped */

void Mod_PHY_ResetStats (void)
{
	phy_stat_hull = phy_stat_nofile = phy_stat_jointed = 0;
	phy_stat_rejected = phy_stat_bbox = phy_stat_tris = 0;
	phy_stat_tris_outward = phy_stat_tris_inverted = 0;
	phy_stat_unwrapped = 0;
}

typedef struct
{
	int size;           /* sizeof(phyheader_t), == 16 */
	int id;
	int solidCount;
	int checksum;
} phyheader_t;

/* Offsets INSIDE one solid, measured from the solid's leading size field.
   size(4) + "VPHY"(4) + version(2) + modelType(2) + surfaceSize(4)
   + dragAxisAreas(12) + axisMapSize(4)  ==  32, where the compact surface
   (IVP's legacysurfaceheader_t) begins. */
#define PHY_SOLID_MAGIC_OFS      4
#define PHY_SOLID_VERSION_OFS    8
#define PHY_SOLID_MODELTYPE_OFS  10
#define PHY_SOLID_SURFACE_OFS    32

/* ...and offsets inside the compact surface itself.
   mass_center(12) rotation_inertia(12) upper_limit_radius(4)
   max_deviation:8|byte_size:24 (4) offset_ledgetree_root(4) dummy[3](12) */
#define PHY_SURF_ROOT_OFS        32
#define PHY_SURF_IVPS_OFS        44

/* compactledge_t: c_point_offset(4) ledgetree_node_offset(4) flags(4)
   n_triangles(2) pad(2) */
#define PHY_LEDGE_HEADER_SIZE    16

typedef struct
{
	const qbyte     *base;      /* the whole file */
	size_t           filelen;

	/* accumulated across every accepted ledge */
	vecV_t          *xyz;
	index_t         *idx;
	size_t           numverts, maxverts;
	size_t           numidx,   maxidx;

	/* FTESurf Patch 317.  0 = emit the file's own order, 1 = re-wind for
	   collision, 2 = decide per ledge from its own geometry.  Carried on the
	   context rather than in a global because models load on WORKER THREADS
	   (see the note at the top of this file) -- a file-scope mutable here is two
	   props racing over one variable. */
	int              winding;
	/* measured, per file, for the census the cvar description quotes */
	int              tris_outward, tris_inverted;

	/* FTESurf Patch 764: where each accepted ledge's triangles begin in idx.  A
	   ledge is one convex piece, which Mod_PHY_ConvexPieces hands back whole. */
	size_t          *ledgestart;
	size_t           numledges, maxledges;
	qboolean         nostats;	/* Patch 764: a re-parse, not a model load */

	/* Patch 888.  fixed 0: the old per-ledge layout, numverts counting every copy
	   and only storedverts (<= PHY_OLD_KEEP) of them kept.  fixed 1: each point
	   array once, from `arrays` (sorted by file offset). */
	int              fixed;
	size_t           storedverts;
	struct phyarray_s *arrays;
	size_t           numarrays;
	vec3_t           mn, mx;	/* over every point read: the bounds check's input */
	qboolean         anypoint;
	/* FTESurf Patch 1713: when set, each accepted ledge's client_data (VBSP stores the brush number there,
	   SetConvexGameData), parallel to ledgestart; grown with it. */
	int             *ledgedata;
} phyctx_t;

struct phyarray_s { size_t points; unsigned int maxidx; size_t base; };

static unsigned int PHY_ReadU32 (const qbyte *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1]<<8) | ((unsigned int)p[2]<<16) | ((unsigned int)p[3]<<24);
}
static int PHY_ReadI32 (const qbyte *p)
{
	return (int)PHY_ReadU32(p);
}
static short PHY_ReadI16 (const qbyte *p)
{
	return (short)((unsigned short)p[0] | ((unsigned short)p[1]<<8));
}
static float PHY_ReadF32 (const qbyte *p)
{
	union { unsigned int u; float f; } c;
	c.u = PHY_ReadU32(p);
	return c.f;
}

/*
  Collect the LEAF ledges of one solid's ledge tree.

  Iterative rather than recursive on purpose -- this parses untrusted file data
  and a malformed offset is the normal failure mode, not the exceptional one.
  A recursive walk on a cyclic tree blows the stack; this one just runs out of
  slots and returns false.

  And it walks the TREE rather than the ledges linearly.  A linear walk by
  size_div_16 also picks up the interior "virtual" ledges the tree builds over
  the real ones, which silently doubles the geometry and puts phantom surfaces
  through the middle of the hull.
*/
typedef struct { size_t ofs; int depth; } phynodestack_t;

static qboolean PHY_CollectLedges (phyctx_t *ctx, size_t surf, size_t end,
                                   size_t root, size_t *ledges, size_t *numledges,
                                   phynodestack_t *stack)
{
	int sp = 0;

	*numledges = 0;
	stack[sp].ofs = root;
	stack[sp].depth = 0;
	sp++;

	while (sp > 0)
	{
		size_t o;
		int depth, offr, offl;

		sp--;
		o     = stack[sp].ofs;
		depth = stack[sp].depth;

		if (o < surf || o + PHY_NODE_SIZE > end)
			return false;
		if (depth >= PHY_MAX_DEPTH-1)
			return false;

		offr = PHY_ReadI32(ctx->base + o + 0);
		offl = PHY_ReadI32(ctx->base + o + 4);

		if (offr == 0)
		{	/* leaf: offset_compact_ledge is relative to the node */
			size_t l = o + (size_t)(ptrdiff_t)offl;
			if (offl < 0 && (size_t)(-(ptrdiff_t)offl) > o)
				return false;
			if (l < surf || l + PHY_LEDGE_HEADER_SIZE > end)
				return false;
			if (*numledges >= PHY_MAX_LEDGES)
				return false;
			ledges[(*numledges)++] = l;
			continue;
		}

		if (sp + 2 > PHY_MAX_DEPTH)
			return false;
		/* left child sits immediately after this node; right is offr away */
		stack[sp].ofs = o + PHY_NODE_SIZE;
		stack[sp].depth = depth+1;
		sp++;
		if (offr < 0 && (size_t)(-(ptrdiff_t)offr) > o)
			return false;
		stack[sp].ofs = o + (size_t)(ptrdiff_t)offr;
		stack[sp].depth = depth+1;
		sp++;
	}
	return *numledges > 0;
}

static qboolean PHY_GrowVerts (phyctx_t *ctx, size_t want)
{
	if (want <= ctx->maxverts)
		return true;
	while (ctx->maxverts < want)
		ctx->maxverts = ctx->maxverts ? ctx->maxverts*2 : 256;
	ctx->xyz = plugfuncs->Realloc(ctx->xyz, sizeof(*ctx->xyz)*ctx->maxverts);
	return ctx->xyz != NULL;
}
static qboolean PHY_GrowIdx (phyctx_t *ctx, size_t want)
{
	if (want <= ctx->maxidx)
		return true;
	while (ctx->maxidx < want)
		ctx->maxidx = ctx->maxidx ? ctx->maxidx*2 : 768;
	ctx->idx = plugfuncs->Realloc(ctx->idx, sizeof(*ctx->idx)*ctx->maxidx);
	return ctx->idx != NULL;
}

/*
  Patch 888: point i of the array at `points`, model space; into *out when given,
  and into ctx's bounds either way.  HL = (x, z, -y) * 39.37 -- fitted, see the
  header note.
*/
static void PHY_PointAt (const phyctx_t *ctx, size_t points, unsigned int i, vec3_t p)
{
	const qbyte *pp = ctx->base + points + (size_t)i*PHY_POINT_SIZE;
	p[0] =  PHY_ReadF32(pp+0) * PHY_IVP2HL;
	p[1] =  PHY_ReadF32(pp+8) * PHY_IVP2HL;
	p[2] = -PHY_ReadF32(pp+4) * PHY_IVP2HL;
}
static void PHY_KeepPoint (phyctx_t *ctx, size_t points, unsigned int i, vecV_t *out)
{
	vec3_t p;
	int a;

	PHY_PointAt(ctx, points, i, p);
	if (!ctx->anypoint)
	{
		VectorCopy(p, ctx->mn);
		VectorCopy(p, ctx->mx);
		ctx->anypoint = true;
	}
	else for (a = 0; a < 3; a++)
	{
		if (p[a] < ctx->mn[a]) ctx->mn[a] = p[a];
		if (p[a] > ctx->mx[a]) ctx->mx[a] = p[a];
	}
	if (!out)
		return;
	VectorCopy(p, *out);
	/* vecV_t is an aligned vec4 on every target but web; leaving w
	   uninitialised means the SSE-width copies downstream carry
	   whatever was in the heap.  The compiler folds this away where
	   vecV_t is a vec3. */
	if (sizeof(vecV_t) >= sizeof(float)*4)
		((float*)out)[3] = 1;
}

/*
  A ledge's points live at `c_point_offset` from the ledge and are indexed by
  the triangles' edges.  There is NO point count in the format: the array is
  sized by the highest index any of this ledge's triangles reaches, which is
  what everything that reads these files does.
  1 = points and maxidx set, 0 = no triangles (legal), -1 = malformed.
*/
static int PHY_LedgePoints (const phyctx_t *ctx, size_t lo, size_t surf, size_t end,
                            size_t *points, unsigned int *maxidx)
{
	int      cpo  = PHY_ReadI32(ctx->base + lo + 0);
	short    ntri = PHY_ReadI16(ctx->base + lo + 12);
	int      t, k;

	if (ntri <= 0)
		return 0;                       /* an empty ledge is legal, not an error */
	if (lo + PHY_LEDGE_HEADER_SIZE + (size_t)ntri*PHY_TRI_SIZE > end)
		return -1;

	*maxidx = 0;
	for (t = 0; t < ntri; t++)
	{
		const qbyte *tp = ctx->base + lo + PHY_LEDGE_HEADER_SIZE + (size_t)t*PHY_TRI_SIZE;
		for (k = 0; k < 3; k++)
		{
			unsigned e = PHY_ReadU32(tp + 4 + k*4) & 0xffff;   /* start_point_index:16 */
			if (e > *maxidx)
				*maxidx = e;
		}
	}

	if (cpo < 0 && (size_t)(-(ptrdiff_t)cpo) > lo)
		return -1;
	*points = lo + (size_t)(ptrdiff_t)cpo;
	if (*points < surf || *points + ((size_t)*maxidx+1)*PHY_POINT_SIZE > end)
		return -1;
	return 1;
}

static int PHY_ArrayCmp (const void *a, const void *b)
{
	size_t x = ((const struct phyarray_s*)a)->points;
	size_t y = ((const struct phyarray_s*)b)->points;
	return x < y ? -1 : x > y;
}

/*
  Patch 888, mover 9: every point array the ledges index, copied ONCE and as far
  as any ledge reaches, so an index is the array's base plus the file's own.
  ramp07 is one 679-point array under 427 ledges (171,827 copies the old way).
  False if malformed, or if even this overflows index_t.
*/
static qboolean PHY_FixArrays (phyctx_t *ctx, const size_t *ledges, size_t numledges,
                               size_t surf, size_t end)
{
	struct phyarray_s *a;
	size_t i, n = 0, total = 0;
	unsigned int k;

	a = ctx->arrays = plugfuncs->Malloc(sizeof(*a)*(numledges ? numledges : 1));
	if (!a)
		return false;
	for (i = 0; i < numledges; i++)
	{
		int r = PHY_LedgePoints(ctx, ledges[i], surf, end, &a[n].points, &a[n].maxidx);
		if (r < 0)
			return false;
		n += r;
	}
	qsort(a, n, sizeof(*a), PHY_ArrayCmp);
	for (i = 0; i < n; i++)
	{
		if (ctx->numarrays && a[ctx->numarrays-1].points == a[i].points)
		{
			if (a[i].maxidx > a[ctx->numarrays-1].maxidx)
				a[ctx->numarrays-1].maxidx = a[i].maxidx;
			continue;
		}
		a[ctx->numarrays++] = a[i];
	}
	for (i = 0; i < ctx->numarrays; i++)
	{
		a[i].base = total;
		total += (size_t)a[i].maxidx + 1;
		if (total > PHY_OLD_KEEP)
			return false;	/*checked per array: a 32-bit size_t could wrap the sum*/
	}
	if (!PHY_GrowVerts(ctx, total))
		return false;
	for (i = 0; i < ctx->numarrays; i++)
		for (k = 0; k <= a[i].maxidx; k++)
			PHY_KeepPoint(ctx, a[i].points, k, &ctx->xyz[a[i].base + k]);
	ctx->numverts = ctx->storedverts = total;
	return true;
}

/* Patch 888: the base PHY_FixArrays gave the array at `points` (always present). */
static size_t PHY_ArrayBase (const phyctx_t *ctx, size_t points)
{
	size_t lo = 0, hi = ctx->numarrays;
	while (lo < hi)
	{
		size_t mid = (lo + hi) / 2;
		if (ctx->arrays[mid].points < points)
			lo = mid + 1;
		else
			hi = mid;
	}
	return ctx->arrays[lo].base;
}

/*
  One ledge -> triangles appended to ctx.  The old layout (fixed 0) copies the
  ledge's points afresh at numverts -- see PHY_OLD_KEEP; fixed 1 indexes the
  arrays PHY_FixArrays copied.
*/
static qboolean PHY_ReadLedge (phyctx_t *ctx, size_t lo, size_t surf, size_t end)
{
	short    ntri   = PHY_ReadI16(ctx->base + lo + 12);
	size_t   points, firstvert;
	int      t, k, r;
	unsigned maxidx = 0;

	if (ntri > 0 && ctx->numidx/3 + (size_t)ntri > PHY_MAX_TRIS)
		return false;
	r = PHY_LedgePoints(ctx, lo, surf, end, &points, &maxidx);
	if (r <= 0)
		return r == 0;

	if (ctx->fixed)
		firstvert = PHY_ArrayBase(ctx, points);
	else
	{
		size_t keep;
		unsigned i;

		firstvert = ctx->numverts;
		keep = firstvert + maxidx + 1;
		if (keep > PHY_OLD_KEEP)
			keep = PHY_OLD_KEEP;
		if (keep > ctx->storedverts && !PHY_GrowVerts(ctx, keep))
			return false;
		for (i = 0; i <= maxidx; i++)
			PHY_KeepPoint(ctx, points, i, (firstvert + i < keep) ? &ctx->xyz[firstvert + i] : NULL);
		if (keep > ctx->storedverts)
			ctx->storedverts = keep;
	}
	if (!PHY_GrowIdx(ctx, ctx->numidx + (size_t)ntri*3))
		return false;

	/*
	  FTESurf Patch 317 -- THE WINDING.

	  BIH_ClipToTriangle (com_bih.c) takes its face plane as
	      planes[0].normal = cross(p1-p2, p3-p2)
	  and then hands it four units of solid BEHIND that plane
	      planes[1].dist = -planes[0].dist + 4
	  so planes[0].normal must point OUT of the model.  Since
	      cross(p1-p2, p3-p2) == -cross(p2-p1, p3-p1)
	  the engine's convention is CLOCKWISE as seen from outside.

	  IVP's compactledge triangles are ANTICLOCKWISE from outside, and the
	  (x, z, -y) map above is a determinant +1 rotation, so it preserves that.
	  Measured over 166 .phy files: 25181 of 25182 faces anticlockwise, 0
	  clockwise.  Every .phy hull in the game has therefore been inside out since
	  Build 8: the four-unit slab sits ON TOP of the visible surface instead of
	  under it, the player rides 4/|n_z| units up (4 flat, 6.81 on the 54-degree
	  surf_boreas ramp) with a perfectly standable-looking normal, and the model's
	  interior is hollow.

	  This is the same defect Patch 256 fixed for displacements -- and this is the
	  path its own text (ENGINE_PATCHES.md:18715) named as also affected, and then
	  did not touch.  Where such a hull meets correctly-wound terrain, the step is
	  the seam snag, which is what surf_boreas's ramps do.

	  The flip is in place, not into a second array: Patch 256 needed a separate
	  array because its indices are memcpy'd into the RENDER mesh, and it says so.
	  These indices have exactly one consumer -- Mod_PHY_CollisionMesh's return
	  value goes to BIH_BuildAlias and nowhere else -- so there is nothing to
	  protect, and copying that shape would be cargo-culting the structure without
	  the reason.

	  Do NOT decide this per triangle.  Two adjacent coplanar triangles with slabs
	  on opposite sides make a real 4-8 unit step in the middle of a flat face
	  with no visual cue -- far worse than the uniform offset being fixed.  Mode 2
	  therefore measures every triangle and lets the LEDGE vote.
	*/
	if (ctx->numledges == ctx->maxledges)
	{	/* Patch 764 */
		size_t want = ctx->maxledges ? ctx->maxledges*2 : 64;
		size_t *grown = plugfuncs->Realloc(ctx->ledgestart, sizeof(*ctx->ledgestart)*want);
		if (!grown)
			return false;
		ctx->ledgestart = grown;
		if (ctx->ledgedata)
		{	/* Patch 1713 */
			int *gd = plugfuncs->Realloc(ctx->ledgedata, sizeof(*ctx->ledgedata)*want);
			if (!gd)
				return false;
			ctx->ledgedata = gd;
		}
		ctx->maxledges = want;
	}
	if (ctx->ledgedata)
		ctx->ledgedata[ctx->numledges] = PHY_ReadI32(ctx->base + lo + 4);	/* Patch 1713: client_data */
	ctx->ledgestart[ctx->numledges++] = ctx->numidx;

	{
		int flip = (ctx->winding == 1);
		int outward = 0, inverted = 0;

		if (ctx->winding)
		{	/*measure: is cross(p2-p1,p3-p1) pointing away from the ledge's own
			  interior?  A convex combination of a convex body's vertices is an
			  interior point, so the incidence-weighted centroid is a valid one. */
			vec3_t cen = {0,0,0};
			float inv = 1.0f / (float)(ntri*3);
			for (t = 0; t < ntri; t++)
			{
				const qbyte *tp = ctx->base + lo + PHY_LEDGE_HEADER_SIZE + (size_t)t*PHY_TRI_SIZE;
				for (k = 0; k < 3; k++)
				{
					unsigned e = PHY_ReadU32(tp + 4 + k*4) & 0xffff;
					vec3_t v;
					PHY_PointAt(ctx, points, e, v);	/*Patch 888: the old layout may not keep it*/
					cen[0] += v[0]; cen[1] += v[1]; cen[2] += v[2];
				}
			}
			VectorScale(cen, inv, cen);

			for (t = 0; t < ntri; t++)
			{
				const qbyte *tp = ctx->base + lo + PHY_LEDGE_HEADER_SIZE + (size_t)t*PHY_TRI_SIZE;
				unsigned e0 = PHY_ReadU32(tp + 4 + 0*4) & 0xffff;
				unsigned e1 = PHY_ReadU32(tp + 4 + 1*4) & 0xffff;
				unsigned e2 = PHY_ReadU32(tp + 4 + 2*4) & 0xffff;
				vec3_t a, b, c, u, v, n, r;
				PHY_PointAt(ctx, points, e0, a);
				PHY_PointAt(ctx, points, e1, b);
				PHY_PointAt(ctx, points, e2, c);
				VectorSubtract(b, a, u);
				VectorSubtract(c, a, v);
				CrossProduct(u, v, n);
				VectorSubtract(a, cen, r);
				if (DotProduct(n, r) > 0)
					outward++;		/*anticlockwise from outside -> INVERTED for the BIH*/
				else
					inverted++;		/*already clockwise -> correct for the BIH*/
			}
			ctx->tris_outward  += outward;
			ctx->tris_inverted += inverted;

			if (ctx->winding == 2)
				flip = (outward > inverted);
		}

		for (t = 0; t < ntri; t++)
		{
			const qbyte *tp = ctx->base + lo + PHY_LEDGE_HEADER_SIZE + (size_t)t*PHY_TRI_SIZE;
			static const int korder[2][3] = {{0,1,2},{0,2,1}};
			const int *ko = korder[flip?1:0];
			for (k = 0; k < 3; k++)
			{
				unsigned e = PHY_ReadU32(tp + 4 + ko[k]*4) & 0xffff;
				ctx->idx[ctx->numidx++] = (index_t)(firstvert + e);
			}
		}
	}

	if (!ctx->fixed)
		ctx->numverts = firstvert + maxidx + 1;
	return true;
}

/*
  Parse the whole file into ctx.  Returns false and leaves the caller to free
  whatever was accumulated.
*/
static qboolean PHY_Parse (phyctx_t *ctx, const char *dbgname)
{
	phyheader_t hdr;
	size_t off, base, end, surf, root;
	size_t         *ledges = NULL;
	phynodestack_t *stack  = NULL;
	size_t numledges, i;
	int ssize, ver, mtype;
	qboolean ok = false;

	if (ctx->filelen < sizeof(phyheader_t))
		return false;

	hdr.size       = PHY_ReadI32(ctx->base + 0);
	hdr.id         = PHY_ReadI32(ctx->base + 4);
	hdr.solidCount = PHY_ReadI32(ctx->base + 8);
	hdr.checksum   = PHY_ReadI32(ctx->base + 12);

	if (hdr.size < (int)sizeof(phyheader_t) || (size_t)hdr.size > ctx->filelen)
		return false;
	if (hdr.solidCount < 1 || hdr.solidCount > PHY_MAX_SOLIDS)
		return false;

	/* See THE BOUNDS CHECK: a multi-solid .phy is a jointed body and its solids
	   are bone-relative.  Refusing them here is not a limitation, it is the
	   correctness rule -- and it is 162 of 3,084 files, all ragdolls and gibs
	   that are never solid static props. */
	if (hdr.solidCount != 1)
	{
		if (ctx->nostats)
			return false;
		phy_stat_jointed++;
		Con_DPrintf("%s: .phy has %i solids (jointed) -- using the render mesh\n",
		            dbgname, hdr.solidCount);
		return false;
	}

	off = (size_t)hdr.size;
	if (off + 16 > ctx->filelen)
		return false;

	ssize = PHY_ReadI32(ctx->base + off);
	if (ssize < PHY_SOLID_SURFACE_OFS + PHY_SURF_IVPS_OFS ||
	    off + 4 + (size_t)ssize > ctx->filelen)
		return false;

	base = off;
	end  = off + 4 + (size_t)ssize;

	if (memcmp(ctx->base + base + PHY_SOLID_MAGIC_OFS, "VPHY", 4))
		return false;

	ver   = PHY_ReadI16(ctx->base + base + PHY_SOLID_VERSION_OFS);
	mtype = PHY_ReadI16(ctx->base + base + PHY_SOLID_MODELTYPE_OFS);
	if (ver != PHY_VERSION_IVPS || mtype != PHY_MODELTYPE_IVPS)
	{
		Con_DPrintf("%s: .phy version %i type %i is not the checked layout -- using the render mesh\n",
		            dbgname, ver, mtype);
		return false;
	}

	surf = base + PHY_SOLID_SURFACE_OFS;
	if (surf + PHY_SURF_IVPS_OFS + 4 > end)
		return false;
	/* "IVPS" sits at a fixed place in the compact surface.  If it is not there,
	   the layout is not the one these offsets describe and nothing below is
	   trustworthy. */
	if (memcmp(ctx->base + surf + PHY_SURF_IVPS_OFS, "IVPS", 4))
		return false;

	{
		int r = PHY_ReadI32(ctx->base + surf + PHY_SURF_ROOT_OFS);
		if (r < 0)
			return false;
		root = surf + (size_t)r;
	}

	/* Heap, not file scope: models load on worker threads. */
	ledges = plugfuncs->Malloc(sizeof(*ledges)*PHY_MAX_LEDGES);
	stack  = plugfuncs->Malloc(sizeof(*stack)*PHY_MAX_DEPTH);
	if (!ledges || !stack)
		goto done;

	if (!PHY_CollectLedges(ctx, surf, end, root, ledges, &numledges, stack))
		goto done;
	if (ctx->fixed && !PHY_FixArrays(ctx, ledges, numledges, surf, end))
	{
		Con_DPrintf("%s: .phy point arrays do not fit 16-bit indices even copied once\n", dbgname);
		goto done;
	}

	for (i = 0; i < numledges; i++)
		if (!PHY_ReadLedge(ctx, ledges[i], surf, end))
			goto done;

	ok = (ctx->numidx >= 3);

done:
	plugfuncs->Free(ledges);
	plugfuncs->Free(stack);
	plugfuncs->Free(ctx->arrays);	/*Patch 888*/
	ctx->arrays = NULL;
	return ok;
}

/*
  THE BOUNDS CHECK.  See the note at the top: a hull in the wrong place is worse
  than a hull that is too fat, because the second is visible and the first is
  not.  If what we assembled does not sit inside the model, we got it wrong --
  say so and fall back.
*/
static qboolean PHY_HullInsideModel (const phyctx_t *ctx, model_t *mod)
{
	const float *mn = ctx->mn, *mx = ctx->mx;	/*Patch 888: every point read, in file order*/
	int    a;

	if (!ctx->anypoint)
		return false;
	for (a = 0; a < 3; a++)
	{
		if (mn[a] < mod->mins[a] - PHY_BOUNDS_SLACK ||
		    mx[a] > mod->maxs[a] + PHY_BOUNDS_SLACK)
		{
			Con_DPrintf("%s: .phy hull [%.1f %.1f %.1f]..[%.1f %.1f %.1f] "
			            "escapes the model [%.1f %.1f %.1f]..[%.1f %.1f %.1f] "
			            "-- bone-relative solid, using the render mesh\n",
			            mod->name, mn[0],mn[1],mn[2], mx[0],mx[1],mx[2],
			            mod->mins[0],mod->mins[1],mod->mins[2],
			            mod->maxs[0],mod->maxs[1],mod->maxs[2]);
			return false;
		}
	}
	return true;
}

/* Copy a parse out of the grow buffers into the model's own memgroup, so it lives
   and dies with the model rather than with the loader. */
static galiasinfo_t *PHY_MeshOut (model_t *mod, const phyctx_t *ctx, unsigned int contents)
{
	galiasinfo_t *out = plugfuncs->GMalloc(&mod->memgroup, sizeof(*out));
	memset(out, 0, sizeof(*out));

	out->ofs_skel_xyz = plugfuncs->GMalloc(&mod->memgroup, sizeof(vecV_t)*ctx->storedverts);
	memcpy(out->ofs_skel_xyz, ctx->xyz, sizeof(vecV_t)*ctx->storedverts);
	out->numverts = ctx->storedverts;

	out->ofs_indexes = plugfuncs->GMalloc(&mod->memgroup, sizeof(index_t)*ctx->numidx);
	memcpy(out->ofs_indexes, ctx->idx, sizeof(index_t)*ctx->numidx);
	out->numindexes = ctx->numidx;

	Q_strlcpy(out->surfacename, "phy_hull", sizeof(out->surfacename));
	out->contents     = contents;
	out->shares_verts = -1;
	out->shares_bones = -1;
	out->nextsurf     = NULL;
	return out;
}

/*
===========================================================================
  Mod_PHY_CollisionMesh

  Build a galiasinfo_t whose triangles are the model's COLLISION shape, for
  BIH_BuildAlias to turn into the model's trace tree.  Returns NULL to mean
  "use the render mesh", which is what shipped before this and is always a
  safe answer.

  mode is hl2_propcollision:
      0  caller should not be asking (props non-solid) -- treated as 3
      1  .phy VPhysics hull, falling back to the render mesh     (default)
      2  the model's bounding box, as Source's "solid" 2 asks for
      3  the render mesh -- build 7 behaviour, kept for A/B

  Everything returned is allocated in mod->memgroup, so it lives exactly as
  long as the model does and is freed with it.
===========================================================================
*/

/* Patch 888: *unwrapped (when asked for) is set only for a hull whose old indices
   wrapped -- its mover-9 mesh, or the render mesh -- and stays NULL otherwise. */
static galiasinfo_t *PHY_CollisionMesh (model_t *mod, int mode, int winding,
                                     plugfsfuncs_t *phy_filefuncs,
                                     plugmodfuncs_t *phy_modfuncs,
                                     unsigned int contents, galiasinfo_t **unwrapped, qboolean renderindependent)
{
	galiasinfo_t *out;
	char          name[MAX_QPATH];
	void         *file = NULL;
	size_t        filelen = 0;
	phyctx_t      ctx;
	qboolean      ok;

	/*
	  FTESurf Patch 262 note, because this is where you would expect the change and
	  it is deliberately NOT here.

	  NULL from this function means "use the render mesh", and it covers two
	  situations Source treats differently: a model that ships no .phy at all (which
	  Source does not collide, having no collision data for it), and a .phy we could
	  not use -- jointed, or a hull that escapes the model bounds -- which Source
	  DOES collide and which the render mesh honestly approximates.

	  Acting on that distinction here would mean deciding a PROP's solidity in the
	  MODEL loader, which does not know the prop: m_Solid 2 asks for the model's
	  bounding box and needs no .phy at all, so it must keep colliding.  The decision
	  therefore lives in mod_vbsp's BIH leaf builder, which has the prop record in
	  front of it.  See VBSP_ModelHasPhy there.
	*/

	if (unwrapped)
		*unwrapped = NULL;
	if (mode == 2)
	{	/* Bounding box: twelve triangles from the model's own bounds.  Doing it
		   here rather than as a new BIH leaf type means every trace path that
		   already understands a model understands this too, with no engine
		   change -- and it works for brush-mounted props, not just static ones. */
		static const int boxidx[36] =
		{
			0,2,3, 0,3,1,   4,5,7, 4,7,6,   /* -z, +z */
			0,1,5, 0,5,4,   2,6,7, 2,7,3,   /* -y, +y */
			0,4,6, 0,6,2,   1,3,7, 1,7,5    /* -x, +x */
		};
		vecV_t  *xyz;
		index_t *idx;
		int i;

		if (mod->mins[0] >= mod->maxs[0] &&
		    mod->mins[1] >= mod->maxs[1] &&
		    mod->mins[2] >= mod->maxs[2])
			return NULL;        /* degenerate bounds -- nothing useful to build */

		out = plugfuncs->GMalloc(&mod->memgroup, sizeof(*out));
		xyz = plugfuncs->GMalloc(&mod->memgroup, sizeof(*xyz)*8);
		idx = plugfuncs->GMalloc(&mod->memgroup, sizeof(*idx)*36);
		memset(out, 0, sizeof(*out));

		for (i = 0; i < 8; i++)
		{
			xyz[i][0] = (i&4) ? mod->maxs[0] : mod->mins[0];
			xyz[i][1] = (i&2) ? mod->maxs[1] : mod->mins[1];
			xyz[i][2] = (i&1) ? mod->maxs[2] : mod->mins[2];
			if (sizeof(vecV_t) >= sizeof(float)*4)
				((float*)&xyz[i])[3] = 1;
		}
		for (i = 0; i < 36; i++)
			idx[i] = (index_t)boxidx[i];

		phy_stat_bbox++;
		Q_strlcpy(out->surfacename, "phy_bbox", sizeof(out->surfacename));
		out->numverts     = 8;
		out->ofs_skel_xyz = xyz;
		out->numindexes   = 36;
		out->ofs_indexes  = idx;
		out->contents     = contents;
		out->shares_verts = -1;
		out->shares_bones = -1;
		out->nextsurf     = NULL;
		return out;
	}

	if (mode != 1)
		return NULL;            /* 3 (or anything unexpected): render mesh */

	phy_modfuncs->StripExtension(mod->name, name, sizeof(name));
	Q_strncatz(name, ".phy", sizeof(name));
	file = phy_filefuncs->LoadFile(name, &filelen);
	if (!file)
	{
		if (!renderindependent) phy_stat_nofile++;
		return NULL;        /* no hull shipped -- the render mesh is all there is */
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.base    = file;
	ctx.filelen = filelen;
	ctx.nostats = renderindependent;
	ctx.winding = winding;	/*Patch 317; see the essay in PHY_ReadLedge*/

	ok = PHY_Parse(&ctx, mod->name);

	if (ok)
		ok = PHY_HullInsideModel(&ctx, mod);

	// Wrapped mover-9 fallback may need the render mesh; never skip it.
	if (renderindependent)
	{
		size_t v;
		int a;
		if (ctx.numverts > PHY_OLD_KEEP)
			ok = false;
		for (a = 0; a < 3; a++)
			if (!isfinite(mod->mins[a]) || !isfinite(mod->maxs[a]) || mod->mins[a] > mod->maxs[a])
				ok = false;
		for (v = 0; v < ctx.storedverts; v++)
			for (a = 0; a < 3; a++)
				if (!isfinite(ctx.xyz[v][a]))
					ok = false;
	}
	if (!ok)
	{
		plugfuncs->Free(file);
		if (!renderindependent) phy_stat_rejected++;
		plugfuncs->Free(ctx.xyz);
		plugfuncs->Free(ctx.idx);
		plugfuncs->Free(ctx.ledgestart);
		return NULL;
	}
	phy_stat_hull++;
	phy_stat_tris += (int)(ctx.numidx/3);
	phy_stat_tris_outward  += ctx.tris_outward;		/*Patch 317*/
	phy_stat_tris_inverted += ctx.tris_inverted;

	out = PHY_MeshOut(mod, &ctx, contents);

	/* Patch 888: the old indices wrapped, so mover 9 gets the hull read again with
	   each point array copied once -- or the render mesh, if even that overflows. */
	if (unwrapped && ctx.numverts > PHY_OLD_KEEP)
	{
		phyctx_t fix;
		memset(&fix, 0, sizeof(fix));
		fix.base    = file;
		fix.filelen = filelen;
		fix.winding = winding;
		fix.nostats = true;
		fix.fixed   = 1;
		*unwrapped = PHY_Parse(&fix, mod->name) ? PHY_MeshOut(mod, &fix, contents) : mod->meshinfo;
		Con_DPrintf("%s: .phy indices wrapped (%u copies); mover 9 traces %u points%s\n",
		            mod->name, (unsigned)ctx.numverts, (unsigned)fix.numverts,
		            (*unwrapped == mod->meshinfo) ? " -- none: the render mesh" : "");
		plugfuncs->Free(fix.xyz);
		plugfuncs->Free(fix.idx);
		plugfuncs->Free(fix.ledgestart);
		phy_stat_unwrapped++;
	}
	plugfuncs->Free(file);

	plugfuncs->Free(ctx.xyz);
	plugfuncs->Free(ctx.idx);
	plugfuncs->Free(ctx.ledgestart);

	return out;
}

// P1838: the probe returns the actual validated hull, not an existence hint.
galiasinfo_t *Mod_PHY_StaticCollisionMesh(model_t *mod, int winding,
        plugfsfuncs_t *fs, plugmodfuncs_t *mf, unsigned int contents)
{
	return PHY_CollisionMesh(mod, 1, winding, fs, mf, contents, NULL, true);
}

galiasinfo_t *Mod_PHY_CollisionMesh(model_t *mod, int mode, int winding,
        plugfsfuncs_t *fs, plugmodfuncs_t *mf, unsigned int contents, galiasinfo_t **unwrapped)
{
	return PHY_CollisionMesh(mod, mode, winding, fs, mf, contents, unwrapped, false);
}

/*
  FTESurf Patch 764.  Mode 1's hull from the same parse and bounds check as
  Mod_PHY_CollisionMesh, kept as the convex pieces (ledges) IVP stored it in, for
  mod_vbsp to turn into a static prop's brushes.  Model space.  Ledge i is
  idx[ledgestart[i] .. ledgestart[i+1]), indexing xyz; xyz can hold points that
  ledge does not use.  False is "no usable .phy" with nothing to free; on true
  the caller frees the three arrays.  Counts nothing in phy_stat_*, which
  describe the model loads.
  Patch 888: fixed 0 is the old layout, pin 7/8's pieces, and *wrapped says
  whether its indices wrapped; fixed 1 is mover 9's, each point array once.
  Patch 2150: winding is hl2_phywinding's, as Mod_PHY_CollisionMesh takes it: the
  triangles come out in the order the model's own trace tree has them, for a
  scaled static prop's triangle tree.  Mod_PHY_ConvexPieces passes 0 (the file's
  order), which the convex brushes were always built from.
*/
qboolean Mod_PHY_ConvexPiecesWound (model_t *mod, plugfsfuncs_t *phy_filefuncs,
                                    plugmodfuncs_t *phy_modfuncs, vecV_t **xyz,
                                    index_t **idx, size_t **ledgestart, size_t *numledges,
                                    int fixed, int winding, qboolean *wrapped)
{
	char          name[MAX_QPATH];
	void         *file;
	size_t        filelen = 0;
	phyctx_t      ctx;
	qboolean      ok;

	*wrapped = false;
	phy_modfuncs->StripExtension(mod->name, name, sizeof(name));
	Q_strncatz(name, ".phy", sizeof(name));
	file = phy_filefuncs->LoadFile(name, &filelen);
	if (!file)
		return false;

	memset(&ctx, 0, sizeof(ctx));
	ctx.base    = file;
	ctx.filelen = filelen;
	ctx.nostats = true;
	ctx.fixed   = fixed;
	ctx.winding = winding;
	ok = PHY_Parse(&ctx, mod->name) && PHY_HullInsideModel(&ctx, mod);
	*wrapped = ok && !fixed && ctx.numverts > PHY_OLD_KEEP;
	plugfuncs->Free(file);
	if (ok && ctx.numledges == ctx.maxledges)
	{
		size_t *grown = plugfuncs->Realloc(ctx.ledgestart, sizeof(*ctx.ledgestart)*(ctx.maxledges+1));
		if (grown)
			ctx.ledgestart = grown;
		ok = grown != NULL;
	}
	if (!ok)
	{
		plugfuncs->Free(ctx.xyz);
		plugfuncs->Free(ctx.idx);
		plugfuncs->Free(ctx.ledgestart);
		return false;
	}
	ctx.ledgestart[ctx.numledges] = ctx.numidx;
	*xyz = ctx.xyz;
	*idx = ctx.idx;
	*ledgestart = ctx.ledgestart;
	*numledges = ctx.numledges;
	return true;
}

qboolean Mod_PHY_ConvexPieces (model_t *mod, plugfsfuncs_t *phy_filefuncs,
                               plugmodfuncs_t *phy_modfuncs, vecV_t **xyz,
                               index_t **idx, size_t **ledgestart, size_t *numledges,
                               int fixed, qboolean *wrapped)
{
	return Mod_PHY_ConvexPiecesWound(mod, phy_filefuncs, phy_modfuncs, xyz, idx, ledgestart,
		numledges, fixed, 0, wrapped);
}

/*
  FTESurf Patch 1713.  One solid of a BSP's physcollide lump -- a brush entity's
  vcollide, which VBSP builds from the model's brushes without their bevels and
  with each visible side pulled in 0.5 (utils/vbsp/ivp.cpp) -- as convex pieces
  in model space, exactly as Mod_PHY_ConvexPieces hands back a .phy's.  `solid`
  points at the solid's leading size field and `len` covers it.  The parse is a
  one-solid .phy's (fixed layout), so the lump goes through the same checks.
*/
qboolean Mod_PHY_SolidPieces (const qbyte *solid, size_t len, vecV_t **xyz,
                              index_t **idx, size_t **ledgestart, size_t *numledges, int **ledgedata)
{
	qbyte        *file;
	phyctx_t      ctx;
	qboolean      ok;
	int           k;
	static const int head[4] = {16, 0, 1, 0};	/*phyheader_t: size, id, solidCount, checksum*/

	if (!solid || len < 8)
		return false;
	file = plugfuncs->Malloc(16 + len);
	if (!file)
		return false;
	for (k = 0; k < 16; k++)	/*little-endian, as the file is*/
		file[k] = (qbyte)((unsigned int)head[k>>2] >> ((k&3)*8));
	memcpy(file + 16, solid, len);

	memset(&ctx, 0, sizeof(ctx));
	ctx.base    = file;
	ctx.filelen = 16 + len;
	ctx.nostats = true;
	ctx.fixed   = 1;
	ctx.ledgedata = plugfuncs->Malloc(sizeof(*ctx.ledgedata));	/*grown with ledgestart (maxledges starts at 0)*/
	ok = ctx.ledgedata && PHY_Parse(&ctx, "physcollide");
	plugfuncs->Free(file);
	if (ok && ctx.numledges == ctx.maxledges)
	{
		size_t *grown = plugfuncs->Realloc(ctx.ledgestart, sizeof(*ctx.ledgestart)*(ctx.maxledges+1));
		if (grown)
			ctx.ledgestart = grown;
		ok = grown != NULL;
	}
	if (!ok)
	{
		plugfuncs->Free(ctx.xyz);
		plugfuncs->Free(ctx.idx);
		plugfuncs->Free(ctx.ledgestart);
		plugfuncs->Free(ctx.ledgedata);
		return false;
	}
	ctx.ledgestart[ctx.numledges] = ctx.numidx;
	*xyz = ctx.xyz;
	*idx = ctx.idx;
	*ledgestart = ctx.ledgestart;
	*numledges = ctx.numledges;
	*ledgedata = ctx.ledgedata;
	return true;
}

/*
  FTESurf Patch 2309.  A Source MDL's ragdoll as its .phy states it, for skel_ragupdate "dollsource" (com_mesh.h
  srcragdoll_t): each solid's bone, mass and the box of its hull in that bone's frame, and each ragdollconstraint.
  The solids come first (each a leading size field, Mod_PHY_SolidPieces reads one), then the text: blocks of
  quoted key/value pairs, `solid { "index" "0" "name" "ValveBiped.Bip01_Pelvis" "mass" "12.9" ... }` and
  `ragdollconstraint { "parent" "0" "child" "1" "xmin" "-30" ... }`.  False (keep the model rigid) for a .phy with
  under two solids, a solid that does not parse, or no constraint.
*/
static const char *PHY_TextToken (const char *p, const char *end, char *out, size_t outsize)
{
	size_t n = 0;
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
		p++;
	if (p >= end || !*p)
		return NULL;
	if (*p == '"')
	{
		for (p++; p < end && *p && *p != '"'; p++)
			if (n + 1 < outsize)
				out[n++] = *p;
		if (p < end && *p == '"')
			p++;
	}
	else if (*p == '{' || *p == '}')
		out[n++] = *p++;
	else
		for (; p < end && *p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != '{' && *p != '}' && *p != '"'; p++)
			if (n + 1 < outsize)
				out[n++] = *p;
	out[n] = 0;
	return p;
}

qboolean Mod_PHY_Ragdoll (model_t *mod, plugfsfuncs_t *phy_filefuncs, plugmodfuncs_t *phy_modfuncs, srcragdoll_t *out)
{
	char         name[MAX_QPATH], blk[64], key[64], val[128];
	qbyte       *file;
	size_t       filelen = 0, off;
	const char  *p, *end;
	int          count, i, k, index;
	qboolean     ok = false, seen[SRCRAG_MAX] = {0};

	memset(out, 0, sizeof(*out));
	phy_modfuncs->StripExtension(mod->name, name, sizeof(name));
	Q_strncatz(name, ".phy", sizeof(name));
	file = phy_filefuncs->LoadFile(name, &filelen);
	if (!file)
		return false;
	if (filelen < 16 || PHY_ReadI32(file) < 16 || (size_t)PHY_ReadI32(file) > filelen)
		goto done;
	count = PHY_ReadI32(file + 8);
	if (count < 2 || count > SRCRAG_MAX)
		goto done;
	off = PHY_ReadI32(file);
	for (i = 0; i < count; i++)
	{
		vecV_t   *xyz = NULL;
		index_t  *idx = NULL;
		size_t   *ledgestart = NULL, numledges = 0, j;
		int      *ledgedata = NULL, ssize;
		if (off + 4 > filelen)
			goto done;
		ssize = PHY_ReadI32(file + off);
		if (ssize <= 0 || off + 4 + (size_t)ssize > filelen)
			goto done;
		if (!Mod_PHY_SolidPieces(file + off, 4 + (size_t)ssize, &xyz, &idx, &ledgestart, &numledges, &ledgedata))
			goto done;
		ClearBounds(out->solid[i].mins, out->solid[i].maxs);
		for (j = 0; j < ledgestart[numledges]; j++)
			AddPointToBounds(xyz[idx[j]], out->solid[i].mins, out->solid[i].maxs);
		plugfuncs->Free(xyz);
		plugfuncs->Free(idx);
		plugfuncs->Free(ledgestart);
		plugfuncs->Free(ledgedata);
		if (out->solid[i].mins[0] > out->solid[i].maxs[0])
			goto done;
		out->solid[i].mass = 1;
		off += 4 + (size_t)ssize;
	}
	out->numsolids = count;

	p = (const char*)file + off;
	end = (const char*)file + filelen;
	while ((p = PHY_TextToken(p, end, blk, sizeof(blk))))
	{
		srcragconstraint_t *c = NULL;
		if (!(p = PHY_TextToken(p, end, key, sizeof(key))) || strcmp(key, "{"))
			break;
		index = -1;
		if (!strcmp(blk, "ragdollconstraint") && out->numconstraints < SRCRAG_MAX)
		{
			c = &out->constraint[out->numconstraints];
			c->parent = c->child = -1;
		}
		while ((p = PHY_TextToken(p, end, key, sizeof(key))) && strcmp(key, "}"))
		{
			if (!(p = PHY_TextToken(p, end, val, sizeof(val))))
				break;
			if (!strcmp(blk, "solid"))
			{
				if (!strcmp(key, "index"))
					index = atoi(val);
				else if (index >= 0 && index < count && !strcmp(key, "name"))
				{
					Q_strlcpy(out->solid[index].bone, val, sizeof(out->solid[index].bone));
					seen[index] = true;
				}
				else if (index >= 0 && index < count && !strcmp(key, "mass"))
					out->solid[index].mass = atof(val);
			}
			else if (c)
			{
				if (!strcmp(key, "parent"))
					c->parent = atoi(val);
				else if (!strcmp(key, "child"))
					c->child = atoi(val);
				else if (key[0] >= 'x' && key[0] <= 'z')
				{
					if (!strcmp(key+1, "min"))
						c->limit[key[0]-'x'][0] = atof(val);
					else if (!strcmp(key+1, "max"))
						c->limit[key[0]-'x'][1] = atof(val);
				}
			}
		}
		if (c && c->parent >= 0 && c->parent < count && c->child >= 0 && c->child < count && c->parent != c->child)
			out->numconstraints++;
		if (!p)
			break;
	}
	for (k = 0, ok = out->numconstraints > 0; k < count; k++)
		if (!seen[k])
			ok = false;
done:
	plugfuncs->Free(file);
	return ok;
}
