#include "quakedef.h"
#include "com_bih_ts.h"
//Patch 1748: a brush leaf's brush; a BIH_BRUSHPAIR gives its old brush to movement numbers below 16
#define BIH_LEAFBRUSH(n)	(((n)->type == BIH_BRUSHPAIR && !bih_oldbevel) ? (n)->data.brushpair.farfix : (n)->data.brush)
//Patch 1467: the clip flags and probe record, one set a thread (com_bih_ts.h)
static bih_tstate_t bih_main_ts = {0, 0, 0, -1};
FTE_TLS bih_tstate_t *bih_ts = &bih_main_ts;
size_t BIH_ThreadStateSize(void) { return sizeof(bih_tstate_t); }
void BIH_ThreadState(void *state) { bih_ts = state ? state : &bih_main_ts; }

//FTESurf Patch 2719: sys.h says what it promises. Here because a worker traces with the caller's clip flags.
#if defined(MULTITHREAD) && defined(FTE_TLS_OK)
#ifndef _WIN32
#include <unistd.h>
#endif
#ifdef __linux__
#include <sys/syscall.h>
#include <sys/resource.h>
#endif
/*FTESurf Patch 2778: a dedicated server too, on the cores it may use (a lobby is moved between them as it runs). Its helpers
  give way: the other lobbies' players are on the same cores.*/
static int COM_ServerCores(void)
{
#ifdef __linux__
	unsigned long mask[16];
	int n = 0, i, len = syscall(SYS_sched_getaffinity, 0, sizeof(mask), mask);
	for (i = 0; i < len/(int)sizeof(mask[0]); i++)
		n += __builtin_popcountl(mask[i]);
	return bound(1, n, PARALLEL_MAX);
#else
	return PARALLEL_MAX;
#endif
}
static void COM_HelperThread(void)
{
#ifdef __linux__
	if (isDedicated)
		setpriority(PRIO_PROCESS, syscall(SYS_gettid), 5);
#endif
}
typedef struct
{
	void (QDECL *func)(void *ctx, int worker, int idx);
	void *ctx;
	int count;
	qatomic32_t next;
	bih_tstate_t flags;
} parallelfor_t;
typedef struct
{
	parallelfor_t *job;
	int worker;
	void *thread;
} parallelworker_t;
static FTE_TLS int parallel_inside;
static int COM_ParallelWorker(void *arg)
{
	parallelworker_t *w = arg;
	parallelfor_t *job = w->job;
	bih_tstate_t ts = job->flags;
	int i;
	COM_HelperThread();
	BIH_ThreadState(&ts);
	parallel_inside = true;
	while ((i = FTE_Atomic32_Inc(&job->next) - 1) < job->count)
		job->func(job->ctx, w->worker, i);
	BIH_ThreadState(NULL);
	return 0;
}
static int COM_ParallelThreads(void)
{
	static int cores;
	if (!cores)
	{
#ifdef _WIN32
		const char *e = getenv("NUMBER_OF_PROCESSORS");
		int n = e ? atoi(e) : 1;
#else
		int n = sysconf(_SC_NPROCESSORS_ONLN);
#endif
		cores = bound(1, n, PARALLEL_MAX);
	}
	if (parallel_inside)
		return 1;
	return isDedicated ? min(cores, COM_ServerCores()) : cores;
}
void QDECL COM_ParallelFor(void (QDECL *func)(void *ctx, int worker, int idx), void *ctx, int count)
{
	parallelfor_t job;
	parallelworker_t w[PARALLEL_MAX];
	int i, n = min(COM_ParallelThreads(), count);
	if (n > 1)
	{
		job.func = func;
		job.ctx = ctx;
		job.count = count;
		job.next = 0;
		job.flags = *bih_ts;
		for (i = 1; i < n; i++)
		{
			w[i].job = &job;
			w[i].worker = i;
			w[i].thread = Sys_CreateThread("parallel", COM_ParallelWorker, &w[i], THREADP_NORMAL, 0);
		}
		parallel_inside = true;
		while ((i = FTE_Atomic32_Inc(&job.next) - 1) < count)
			func(ctx, 0, i);
		parallel_inside = false;
		for (i = 1; i < n; i++)
			if (w[i].thread)
				Sys_WaitOnThread(w[i].thread);
		return;
	}
	for (i = 0; i < count; i++)
		func(ctx, 0, i);
}
typedef struct
{
	void (QDECL *func)(void *ctx);
	void *ctx;
	void *thread;
} asyncjob_t;
static int COM_AsyncThread(void *arg)
{
	asyncjob_t *job = arg;
	COM_HelperThread();
	job->func(job->ctx);
	return 0;
}
void *QDECL COM_AsyncStart(void (QDECL *func)(void *ctx), void *ctx)
{
	asyncjob_t *job;
	if (COM_ParallelThreads() < 2)
		return NULL;
	job = malloc(sizeof(*job));
	if (!job)
		return NULL;
	job->func = func;
	job->ctx = ctx;
	job->thread = Sys_CreateThread("async", COM_AsyncThread, job, THREADP_NORMAL, 0);
	if (!job->thread)
	{
		free(job);
		return NULL;
	}
	return job;
}
void QDECL COM_AsyncFinish(void *handle)
{
	asyncjob_t *job = handle;
	if (!job)
		return;
	Sys_WaitOnThread(job->thread);
	free(job);
}
#else
void *QDECL COM_AsyncStart(void (QDECL *func)(void *ctx), void *ctx)
{
	return NULL;
}
void QDECL COM_AsyncFinish(void *handle)
{
}
void QDECL COM_ParallelFor(void (QDECL *func)(void *ctx, int worker, int idx), void *ctx, int count)
{
	int i;
	for (i = 0; i < count; i++)
		func(ctx, 0, i);
}
#endif
#ifndef SERVERONLY
#include "glquake.h"
#endif
#include "com_mesh.h"
#include "com_bih.h"
#if defined(Q2BSPS) || defined(Q3BSPS)
#include "box_sweep.h"
#endif

//BIH traces are capable of checking each object only once, thus our collision structures can be fully const.
//this also allows traces to be threaded, if we can avoid the temptation to (ab)use globals.
//so don't use any globals!

struct bihnode_s
{
	//in a bih tree there are two values per node instead of a kd-tree's single midpoint
	//this allows the two sides to overlap, which prevents the need to chop large objects into multiple leafs
	//(it also allows gaps in the middle, which can further skip recursion)
	enum bihtype_e type;
	union
	{
		struct{
			int firstchild;
			int numchildren;
		} group;
#ifdef BIH_USEBVH
		struct{
			int firstchild;
			vec3_t min, max;
			float cmin;
			float cmax;
		} bvhnode;
#endif
#ifdef BIH_USEBIH
		struct{
			int firstchild;
			float cmin[2];
			float cmax[2];
		} bihnode;
#endif
		struct bihdata_s data;
	};
};
struct bihbox_s {
	vec3_t min;
	vec3_t max;
};
struct bihtrace_s
{
	struct bihbox_s bounds;
	struct bihbox_s size;
	vec3_t expand;
	vec3_t up;	//capsule's upwards direction
	vec3_t capsulesize;	//radius, up, down
	qboolean negativedir[3];

	/*FTESurf Patch 320.  When this trace runs inside a ROTATED submodel the
	  positions are rotated into model space but the box is not -- it cannot be,
	  an AABB has no way to express "rotated".  boxaxis[j] is world axis j
	  expressed in MODEL space, which is all the support function needs to treat
	  the box as the oriented box it really is.  Identity (and boxrotated false)
	  for the world and for any unrotated submodel, where the old code was already
	  right. */
	qboolean boxrotated;
	qboolean turnback;	//Patch 3063: rotated, and the caller set bih_turnback
	vec3_t boxaxis[3];

	enum {
		shape_ispoint,
		shape_isbox,
		shape_iscapsule,
	} shape;
	unsigned int hitcontents;
	vec3_t startpos;	//bounds.[min|max]
	vec3_t totalmove;
	vec3_t endpos;	//bounds.[min|max]
#if defined(Q2BSPS) || defined(Q3BSPS)
	boxway_t way;	//a moving player's box, for box_sweep.h (BIH_SweepPlayer)
	const clipbrush_t *clipbrushes;	//Patch 3087: the model's, NULL = none or not asked for (bih_exact)
	const cliporder_t *ramporder;	//of the ramp that stops the box right where it is, NULL = something else does
#endif
	qboolean solidends;	//FTESurf Patch 2754: nothing but startsolid matters once it is set
	trace_t trace;
};

static const q2mapsurface_t	nullsurface;

static qboolean BIH_BoundsIntersect (const vec3_t mins1, const vec3_t maxs1, const vec3_t mins2, const vec3_t maxs2)
{
	return (mins1[0] <= maxs2[0] && mins1[1] <= maxs2[1] && mins1[2] <= maxs2[2] &&
		 maxs1[0] >= mins2[0] && maxs1[1] >= mins2[1] && maxs1[2] >= mins2[2]);
}

#define PlaneDiff(point,plane) (((plane)->type < 3 ? (point)[(plane)->type] : DotProduct((point), (plane)->normal)) - (plane)->dist)

/*FTESurf Patch 320.  Pushing a plane out by the box is a support-function query:
  dist += h_B(n), the furthest the box reaches along the plane's normal.  For a box
  axis-aligned in the SAME frame as the plane that is sum(extent_i * |n_i|), which is
  what the unrotated branch below computes (the box is recentred before we get here,
  so size.max IS the half-extent and size.min is -it).

  Inside a ROTATED submodel that is wrong, and silently so.  BIH_RecursiveTrace's
  BIH_MODEL case rotates startpos/endpos into model space but hands the box through
  untouched, so an AABB in world space gets treated as an AABB in model space -- the
  player's box effectively rotates with the prop.  The error is zero at 0/90/180/270
  and worst at 45: on surf_boreas's ramps (yaw -135, surface normal
  (-0.5367 0.5676 0.6243)) the engine computed an offset of 12.843 where the true
  one is 17.669, and 4.826/0.6243 = 7.73 units of ride height.  Every solid prop in
  the game placed at a diagonal yaw sat that much too deep.

  The fix is the standard oriented-box support: sum(extent_j * |dot(u_j, n)|) over
  the box's OWN axes u_j, which here are the world axes expressed in model space.
  With u_j identity it reduces to the unrotated formula exactly, which is why the
  old path is kept verbatim rather than folded in -- it is the hot one. */
#define boxdist(dist,plane)	\
		default:			\
		case shape_isbox:	\
			if (tr->boxrotated)	\
			{	\
				dist = plane->dist	\
					+ tr->size.max[0]*fabs(DotProduct(tr->boxaxis[0], plane->normal))	\
					+ tr->size.max[1]*fabs(DotProduct(tr->boxaxis[1], plane->normal))	\
					+ tr->size.max[2]*fabs(DotProduct(tr->boxaxis[2], plane->normal));	\
				break;	\
			}	\
			/* FIXME: needs special case for axial */	\
			for (j=0 ; j<3 ; j++)	\
			{	\
				if (plane->normal[j] < 0)	\
					ofs[j] = tr->size.max[j];	\
				else	\
					ofs[j] = tr->size.min[j];	\
			}	\
			dist = DotProduct (ofs, plane->normal);	\
			dist = plane->dist - dist;	\
			break;
#define capsuledist(dist,plane)					\
		case shape_iscapsule:								\
			dist = DotProduct(tr->up, plane->normal);		\
			dist = dist*(tr->capsulesize[(dist<0)?1:2]) - tr->capsulesize[0];	\
			dist = plane->dist - dist;						\
			break;
#define pointdist(dist,plane)	\
		case shape_ispoint:		\
			dist = plane->dist;	\
			break;
#define calcdist(dist,plane) switch(tr->shape)	{	\
		boxdist(dist,plane)	\
		capsuledist(dist,plane)	\
		pointdist(dist,plane)	\
		}

#define	DIST_EPSILON	(0.03125)

#if defined(Q2BSPS) || defined(Q3BSPS)
//Patch 888: the brushes the mover sweeps for this prop, or 0 to trace its model.
static unsigned int BIH_PropBrushes (const struct bihtransform_s *trn, q2cbrush_t **brushes)
{
	if (bih_phyfix && trn->phyfix)
	{
		*brushes = trn->phyfixbrushes;
		return trn->numphyfixbrushes;
	}
	*brushes = trn->phybrushes;
	return trn->numphybrushes;
}
#endif
/*FTESurf Patch 2150: the model and transform a prop leaf traces; NULL = none.  A BIH_MODELSCALED leaf is a scaled
  prop's scale-1 shape, which only movement numbers below 19 meet (bih_oldscale): everywhere else -- number 19, and every
  trace outside the movement -- it is skipped, and the world's scaledtree (BIH_SCALEDTREE) holds the prop at its scale.*/
static model_t *BIH_LeafModel (const struct bihdata_s *d, enum bihtype_e type, const struct bihtransform_s **trn)
{
	*trn = d->mesh.tr;
	if (type == BIH_MODELSCALED && !bih_oldscale)
		return NULL;
	return d->mesh.model;
}
//FTESurf Patch 2150: the second tree a model's trace walks after its own, or NULL (gl_model.h, scaledtree).  Only a
//Source BSP's own model_t (the world, its submodels) is read: plugin-built twins may be an older plugin's shorter struct.
#define BIH_SCALEDTREE(m)	((!bih_oldscale && ((m)->engineflags & MDLF_SOURCEBSP) && (m)->scaledtree && (m)->scaledtree->cnodes) ? (m)->scaledtree : NULL)
/*static void BIH_ClipBoxToPlanes (struct bihtrace_s *fte_restrict tr, vec3_t plmins, vec3_t plmaxs, const mplane_t *plane, int numplanes, const q2csurface_t *surf)
{
	int			i, j;
	const mplane_t	*clipplane;
	float		dist;
	float		enterfrac, leavefrac;
	vec3_t		ofs;
	float		d1, d2;
	qboolean	getout, startout;
	float		f;
	static const mplane_t	bboxplanes[6] = //we change the dist, but nothing else
	{
		{{1, 0, 0}},
		{{0, 1, 0}},
		{{0, 0, 1}},
		{{-1, 0, 0}},
		{{0, -1, 0}},
		{{0, 0, -1}},
	};
	size_t u;

	float nearfrac=0;
	enterfrac = -1;
	leavefrac = 2;
	clipplane = NULL;

	getout = false;
	startout = false;

	for (i=0 ; i<numplanes ; i++, plane++)
	{
		calcdist(dist, plane)

		d1 = DotProduct (tr->startpos, plane->normal) - dist;
		d2 = DotProduct (tr->endpos, plane->normal) - dist;

		if (d2 > 0)
			getout = true;	// endpoint is not in solid
		if (d1 > 0)
			startout = true;

		// if completely in front of face, no intersection
		if (d1 > 0 && d2 >= d1)
			return;

		if (d1 <= 0 && d2 <= 0)
			continue;

		// crosses face
		if (d1 > d2)
		{	// enter
			f = (d1) / (d1-d2);
			if (f > enterfrac)
			{
				enterfrac = f;
				nearfrac = (d1-DIST_EPSILON) / (d1-d2);
				clipplane = plane;
			}
		}
		else
		{	// leave
			f = (d1) / (d1-d2);
			if (f < leavefrac)
				leavefrac = f;
		}
	}

	if (tr->shape)	//bevel the brush axially (to match the player's bbox), in case that wasn't already done
	for (i=0, plane = bboxplanes; i<countof(bboxplanes) ; i++, plane++)
	{
		if (i < 3)
		{	//positive normal
			dist = tr->size.min[i];
			dist = plmaxs[i] - dist;
			d1 = tr->startpos[i] - dist;
			d2 = tr->endpos[i] - dist;
		}
		else
		{	//negative normal
			j = i-3;
			dist = -tr->size.max[j];
			dist = -plmins[j] - dist;
			d1 = -tr->startpos[j] - dist;
			d2 = -tr->endpos[j] - dist;
		}

		if (d2 > 0)
			getout = true;	// endpoint is not in solid
		if (d1 > 0)
			startout = true;

		// if completely in front of face, no intersection
		if (d1 > 0 && d2 >= d1)
			return;

		if (d1 <= 0 && d2 <= 0)
			continue;

		// crosses face
		if (d1 > d2)
		{	// enter
			f = (d1) / (d1-d2);
			if (f > enterfrac)
			{
				enterfrac = f;
				nearfrac = (d1-DIST_EPSILON) / (d1-d2);
				clipplane = plane;
			}
		}
		else
		{	// leave
			f = (d1) / (d1-d2);
			if (f < leavefrac)
				leavefrac = f;
		}
	}

	if (!startout)
	{	// original point was inside brush
		tr->trace.startsolid = true;
		if (!getout)
			tr->trace.allsolid = true;
		return;
	}
	if (enterfrac <= leavefrac)
	{
		if (enterfrac > -1 && enterfrac <= tr->trace.truefraction)
		{
			if (enterfrac < 0)
				enterfrac = 0;

			tr->trace.fraction = nearfrac;
			tr->trace.truefraction = enterfrac;

			if ((u=clipplane-bboxplanes) < countof(bboxplanes))	//hit one of the bbox planes. get the proper plane dist.
				tr->trace.plane.dist = (u < 3)?plmaxs[u]:-plmins[u-3];
			else
				tr->trace.plane.dist = clipplane->dist;
			VectorCopy(clipplane->normal, tr->trace.plane.normal);
			tr->trace.surface = surf;
			tr->trace.contents = surf->value;
		}
	}
}*/
/*FTESurf Patch 258: a diagnostic tap on the triangle clipper, and nothing else.

  pm_dispprobe reported that the displacement-seam snag SURVIVES Patch 256's
  winding fix: the player stops dead (fraction 0, origin unchanged) against a
  normal with z 0.411 -- too steep to stand on, too steep to step onto.

  A normal on its own cannot say why.  It is one thing if the terrain there
  really is a 66-degree slope, and quite another if it is one of the three
  in-plane edge planes below being applied outside the region where it is valid,
  which is the bevel deficiency the plan calls Bug B.  Those two demand opposite
  work, so record WHICH plane of the set stopped the trace, and the triangle it
  came from.

  The winning normal is recorded alongside on purpose.  A pmove trace is merged
  across several models, and the last triangle to win an INNER trace is not
  necessarily the one that won the OUTER one -- so the reader must compare this
  normal against the trace it is printing before believing the record.  The two
  brush clippers clear the index for the same reason.

  Not compiled out: the whole value of pm_dispprobe is that it can be switched on
  in a shipped build, on the machine where the snag actually reproduces. */

/*FTESurf Patch 317.  The record above can say WHICH PLANE stopped a trisoup
  triangle, and nothing else -- not which triangle, not which model, and for a
  brush not even that a brush won rather than nothing at all.  On surf_boreas
  that is the difference between a diagnosis and two patches of dead end:
  Patch 258's snag01 probed the map, got "not a trisoup triangle", wrote it down
  as "a brush", and ruled surf_boreas out (ENGINE_PATCHES.md:18742).  The ramps
  there are prop_static .phy hulls, which ARE trisoup -- reached through a
  BIH_MODEL leaf, whose record never made it back out.  Three separate reasons:

    1. BIH_MODEL (BIH_RecursiveTrace, below) runs the submodel's own BIH_Trace,
       which works in MODEL space.  bih_probe_norm/_tri are written inside that
       inner trace and never rotated back, while trace.plane.normal IS
       (the Matrix3x3_RM_Invert_Simple block at the end of BIH_Trace).  So for a
       rotated prop -- ramp_c1m on surf_boreas sits at yaw -135 -- the reader's
       0.002 match test compares model space against world space, fails, and
       prints "via: unknown".  It is not that the probe said nothing; it is that
       it said the one thing guaranteed to be ignored.
    2. The inner trace writes the globals whether or not the submodel goes on to
       win the OUTER truefraction compare, so a losing prop overwrites the record
       of the brush that won.
    3. A brush win clears bih_probe_plane and records nothing in its place, so
       "brush", "patch" and "nothing hit" are one indistinguishable message.

  _seq is the staleness token: snapshot it around a nested trace and you can tell
  "the submodel recorded nothing" from "the submodel recorded this".  _idx is the
  triangle's identity -- there is no ordinal to be had, because bihdata_s's tri
  arm holds only the index pointer and BIH_BuildAlias does not keep the mesh base
  (adding one would grow every leaf, and a displacement map has one leaf per
  terrain triangle).  The vertex-index triple is deterministic in the loader's
  own numbering, so it maps straight onto an offline dump of the same file. */

/*Patch 317.  A nested BIH_MODEL trace clobbers the record whether or not it goes
  on to win, so the two callers snapshot it across the call and put it back when
  the submodel loses.  ~100 bytes of stack, and only on a BIH_MODEL node. */
struct bihproberec_s
{
	int				plane;
	int				kind;
	index_t			idx[3];
	model_t		   *model;
	vec3_t			norm;
	vec3_t			tri[3];
	vec3_t			modelorg;
	unsigned int	contents;
	unsigned int	seq;
	char			surf[32];
};
static void BIH_ProbeSave (struct bihproberec_s *s)
{
	s->plane = bih_probe_plane;
	s->kind = bih_probe_kind;
	s->idx[0] = bih_probe_idx[0]; s->idx[1] = bih_probe_idx[1]; s->idx[2] = bih_probe_idx[2];
	s->model = bih_probe_model;
	VectorCopy(bih_probe_norm, s->norm);
	VectorCopy(bih_probe_tri[0], s->tri[0]);
	VectorCopy(bih_probe_tri[1], s->tri[1]);
	VectorCopy(bih_probe_tri[2], s->tri[2]);
	VectorCopy(bih_probe_modelorg, s->modelorg);
	s->contents = bih_probe_contents;
	s->seq = bih_probe_seq;
	memcpy(s->surf, bih_probe_surf, sizeof(s->surf));
}
static void BIH_ProbeRestore (const struct bihproberec_s *s)
{
	bih_probe_plane = s->plane;
	bih_probe_kind = s->kind;
	bih_probe_idx[0] = s->idx[0]; bih_probe_idx[1] = s->idx[1]; bih_probe_idx[2] = s->idx[2];
	bih_probe_model = s->model;
	VectorCopy(s->norm, bih_probe_norm);
	VectorCopy(s->tri[0], bih_probe_tri[0]);
	VectorCopy(s->tri[1], bih_probe_tri[1]);
	VectorCopy(s->tri[2], bih_probe_tri[2]);
	VectorCopy(s->modelorg, bih_probe_modelorg);
	bih_probe_contents = s->contents;
	bih_probe_seq = s->seq;
	memcpy(bih_probe_surf, s->surf, sizeof(bih_probe_surf));
}
/*Rotate a record written by an inner (model-space) trace out into world space,
  with the SAME inverse BIH_Trace itself uses on the plane normal at the bottom
  of this file -- if the two ever disagree the reader's match test starts
  rejecting props again, which is the failure this whole block exists to end. */
static void BIH_ProbeToWorld (model_t *submod, const struct bihtransform_s *trn)
{
	vec3_t iaxis[3], v;
	int i;

	bih_probe_model = submod;
	VectorCopy(trn->origin, bih_probe_modelorg);

	Matrix3x3_RM_Invert_Simple((const void *)trn->axis, iaxis);

	VectorCopy(bih_probe_norm, v);
	bih_probe_norm[0] = DotProduct(v, iaxis[0]);
	bih_probe_norm[1] = DotProduct(v, iaxis[1]);
	bih_probe_norm[2] = DotProduct(v, iaxis[2]);

	for (i = 0; i < 3; i++)
	{
		VectorCopy(bih_probe_tri[i], v);
		bih_probe_tri[i][0] = DotProduct(v, iaxis[0]) + trn->origin[0];
		bih_probe_tri[i][1] = DotProduct(v, iaxis[1]) + trn->origin[1];
		bih_probe_tri[i][2] = DotProduct(v, iaxis[2]) + trn->origin[2];
	}
}

/*
==================
BIH_ProbeReport			FTESurf Patch 317

Print the identity of whatever stopped the last trace.  Lives here rather than in
the movement (where Patch 258 put the first version) because this file OWNS the
record and is linked into the client as well as the server, so the mover and
`solid_here` can both call it and print the same line.

The plane-name tables are Patch 258's, unchanged -- that naming is the whole
value of the thing.  What is new is the line above them saying WHAT was hit, so
that "a brush won", "a patch won", "a prop's triangle won" and "nothing was
recorded" stop being one message.

Every record is checked against the trace being printed before it is believed: a
pmove trace is merged across models and the last thing to win an INNER trace need
not be the one that won this one.
==================
*/
void BIH_ProbeReport (const trace_t *t, const char *tag)
{
	/*Index space: 0..4 are Patch 258's original five, 5..13 its edge-cross-axis
	  bevels in build order, 100..105 the axial bevels the `if (tr->shape)` block
	  adds.  A point trace builds neither of the last two groups. */
	static const char *planename[5] = {
		"FACE", "BACK-SLAB(+4)", "edge p1p2", "edge p2p3", "edge p3p1"};
	static const char *axialname[6] = {
		"axial +x", "axial +y", "axial +z", "axial -x", "axial -y", "axial -z"};
	const char *what;
	char bevelbuf[32];
	vec3_t e1, e2, n;
	float len;
	qboolean matches;

	matches = (fabs(bih_probe_norm[0] - t->plane.normal[0]) <= 0.002 &&
	           fabs(bih_probe_norm[1] - t->plane.normal[1]) <= 0.002 &&
	           fabs(bih_probe_norm[2] - t->plane.normal[2]) <= 0.002);

	switch (bih_probe_kind)
	{
	case 0:
		Con_Printf ("%s   hit: nothing recorded (zero-length test, terrain, or nothing hit)\n", tag);
		return;
	case 2:
	case 3:
		if (bih_probe_model)	//Patch 764: a piece of a static prop's hull
			Con_Printf ("%s   hit: BIH_BRUSH (prop hull piece)  model \"%s\"  origin %.1f %.1f %.1f\n",
			            tag, bih_probe_model->name,
			            bih_probe_modelorg[0], bih_probe_modelorg[1], bih_probe_modelorg[2]);
		Con_Printf ("%s   hit: %s  surface \"%s\"  contents 0x%08x  norm %.3f %.3f %.3f  (matches this trace: %s)\n",
		            tag, (bih_probe_kind==2)?"BIH_BRUSH":"BIH_PATCHBRUSH",
		            bih_probe_surf, bih_probe_contents,
		            bih_probe_norm[0], bih_probe_norm[1], bih_probe_norm[2],
		            matches?"yes":"NO");
		return;
	default:
		break;
	}

	/*A triangle.  bih_probe_model is NULL for one in the world tree (a
	  displacement); non-NULL means it came out of a BIH_MODEL leaf and has been
	  rotated into world space on the way out. */
	if (bih_probe_model)
		Con_Printf ("%s   hit: BIH_TRIANGLE  model \"%s\"  origin %.1f %.1f %.1f  contents 0x%08x\n",
		            tag, bih_probe_model->name,
		            bih_probe_modelorg[0], bih_probe_modelorg[1], bih_probe_modelorg[2],
		            bih_probe_contents);
	else
		Con_Printf ("%s   hit: BIH_TRIANGLE  world (displacement/trisoup)  contents 0x%08x\n",
		            tag, bih_probe_contents);

	if (bih_probe_plane < 0)
		what = "?";
	else if (bih_probe_plane < 5)
		what = planename[bih_probe_plane];
	else if (bih_probe_plane < 14)
	{	/*Patch 258's bevels, in build order (edge-major).  Deliberately NOT
		  labelled "edge N x axis M": a bevel whose cross product degenerates is
		  skipped, so the index is a position in the list, not a fixed pairing.
		  The normal on the line below identifies it exactly. */
		Q_snprintfz (bevelbuf, sizeof(bevelbuf), "bevel #%i", bih_probe_plane-5);
		what = bevelbuf;
	}
	else if (bih_probe_plane >= 100 && bih_probe_plane < 106)
		what = axialname[bih_probe_plane-100];
	else
		what = "?";

	VectorSubtract (bih_probe_tri[0], bih_probe_tri[1], e1);
	VectorSubtract (bih_probe_tri[2], bih_probe_tri[1], e2);
	CrossProduct (e1, e2, n);
	len = VectorLength (n);
	if (len > 0)
		VectorScale (n, 1/len, n);

	Con_Printf ("%s         tri idx %i/%i/%i  (%.1f %.1f %.1f)(%.1f %.1f %.1f)(%.1f %.1f %.1f)  face norm %.3f %.3f %.3f\n",
	            tag, (int)bih_probe_idx[0], (int)bih_probe_idx[1], (int)bih_probe_idx[2],
	            bih_probe_tri[0][0], bih_probe_tri[0][1], bih_probe_tri[0][2],
	            bih_probe_tri[1][0], bih_probe_tri[1][1], bih_probe_tri[1][2],
	            bih_probe_tri[2][0], bih_probe_tri[2][1], bih_probe_tri[2][2],
	            n[0], n[1], n[2]);

	/*The face normal above is cross(p1-p2, p3-p2) -- the same expression
	  BIH_ClipToTriangle uses for planes[0], so it is the SOLID-SIDE normal and
	  should point OUT of the model.  A surface you are standing on that reports
	  `via plane 1 BACK-SLAB(+4)` with a face norm pointing DOWN is the winding
	  inversion: you are resting on the back of the four-unit slab, 4/|n_z| units
	  above the visible surface. */
	Con_Printf ("%s   via plane %i %s  norm %.3f %.3f %.3f  (matches this trace: %s)\n",
	            tag, bih_probe_plane, what,
	            bih_probe_norm[0], bih_probe_norm[1], bih_probe_norm[2],
	            matches?"yes":"NO");
}

extern cvar_t pm_trisoup_bevels;	//FTESurf Patch 258, defined in common.c
extern cvar_t pm_rotatedboxhulls;	//FTESurf Patch 320, defined in common.c

/*
==================
BIH_TriangleBevel			FTESurf Patch 258

The nine edge-cross-axis bevel planes that an AABB sweep against a triangle
needs, and that this file has never built.

WHY THE OLD SET IS NOT ENOUGH.  Sweeping a box against a triangle is a point
query against the Minkowski sum of the two.  That sum's faces are: the two
triangle face planes, the six box face planes, and one plane for each pairing of
a triangle edge with a box edge direction -- three edges by three axes, nine.
BIH_ClipToTriangle built the first two groups (planes[0..1], and the axial block
under `if (tr->shape)`) and, instead of the nine, three IN-PLANE edge planes with
a `//FIXME: use adjacency info` beside them.  Those three are valid supporting
planes, so they never over-tighten -- but they leave the swept volume a strict
SUPERSET of the true sum, bulging along every edge.

WHAT THAT COST.  On bhop_monster_jam, standing at 10529.1 -324.1 5357.3 on
displacement #89, the player is stopped dead: fraction 0, origin unchanged, on a
normal of 0.506 -0.759 0.411.  That normal is perpendicular to the triangle's own
face normal to within 0.0002 -- it IS one of the in-plane edge planes -- and the
triangle it belongs to has a face normal of z 0.859, comfortably standable.  An
exact separating-axis test puts the box 0.11 units clear of that triangle, and
names the separating axis: edge2 cross Y, one of the nine that were missing.  The
reported normal's z of 0.411 is below what one can stand on, so the step-down is
refused too, and the player is wedged on empty air next to walkable ground.

ORIENTATION.  For each edge, the normal is signed so the third vertex ends up
INSIDE (d <= 0), which is the same thing as taking the triangle's support in that
direction; the two vertices on the edge share a distance because the normal is
perpendicular to the edge.

AND THE SLAB, which is the subtle part.  planes[1] gives every triangle four
units of solid BEHIND its face, so the shape these planes must contain is not the
triangle but the prism.  A bevel normal is not perpendicular to the face normal,
so a plane that merely supports the triangle can slice the corners off the back of
that prism -- and a plane that cuts the solid volume is a FALSE EXCLUSION, which
means falling through the world, a far worse failure than the snag being fixed.
So the distance is the support of the whole prism: the back vertices are
v - 4*facenormal, which shifts the plane by -4*dot(n, facenormal), and only when
that shift is outward does it matter.  Four of the nine need it on the triangle
above; the one that does the work does not, so the fix is unaffected by the
safety margin.  With this the construction cannot exclude a real contact at all,
by construction rather than by sampling.

Both clippers call this, and that is deliberate: BIH_ClipToTriangle and
BIH_TestToTriangle must agree about what is solid or a move can end at a position
the unswept test still calls solid, and the movement would clear velocity
there.  One function means they cannot drift apart.
==================
*/
static qboolean BIH_TriangleBevel(mplane_t *out, const mplane_t *face, const float *const v[3], int e, int a)
{
	static const int ev[3][3] = {{0,1,2},{1,2,0},{2,0,1}};	//edge start, edge end, off-vertex
	vec3_t edge, axis, n;
	float d, l;

	VectorSubtract(v[ev[e][1]], v[ev[e][0]], edge);
	VectorClear(axis);
	axis[a] = 1;
	CrossProduct(edge, axis, n);
	if (VectorNormalize(n) < 1e-5)
		return false;	//edge is parallel to this axis; there is no such face

	d = DotProduct(v[ev[e][0]], n);
	if (DotProduct(v[ev[e][2]], n) > d)
	{	//point it away from the triangle
		VectorNegate(n, n);
		d = -d;
	}

	l = DotProduct(n, face->normal);
	if (l < 0)
		d -= 4*l;	//also support the back of the four-unit slab

	VectorCopy(n, out->normal);
	out->dist = d;
	return true;
}

/*FTESurf Patch 2747: a triangle's planes, made one at a time as the clippers ask: the face, its back, the three edges,
  then (bevels) the nine above.  Each needs a square root, all fourteen used to be made before the first was tested, and
  most triangles near a move are out by the first or second.  The ramp fix's search of the movement of that time (27 sweeps
  a bump) spent 5 to 7 ms a move on them at the foot of a bhop_canals wall.*/
typedef struct
{
	const float *v[3];
	vec3_t edge1, edge2, edge3;
	qboolean bevels;
	int bevel;	//the next of the nine
	int count;	//made so far
	mplane_t planes[5+9];
} bihtriplanes_t;
static const mplane_t *BIH_TriangleNextPlane(bihtriplanes_t *t)
{
	mplane_t *p = &t->planes[t->count];
	switch(t->count)
	{
	case 0:
		VectorSubtract(t->v[0], t->v[1], t->edge1);
		VectorSubtract(t->v[2], t->v[1], t->edge2);
		VectorSubtract(t->v[0], t->v[2], t->edge3);
		CrossProduct(t->edge1, t->edge2, p->normal);
		VectorNormalize(p->normal);
		p->dist = DotProduct(t->v[0], p->normal);
		break;
	case 1:
		VectorNegate(t->planes[0].normal, p->normal);
		p->dist = -t->planes[0].dist + 4;
		break;

	//determine edges
	//FIXME: use adjacency info
	case 2:
		CrossProduct(t->edge1, t->planes[0].normal, p->normal);
		VectorNormalize(p->normal);
		p->dist = DotProduct(t->v[1], p->normal);
		break;
	case 3:
		CrossProduct(t->planes[0].normal, t->edge2, p->normal);
		VectorNormalize(p->normal);
		p->dist = DotProduct(t->v[2], p->normal);
		break;
	case 4:
		CrossProduct(t->planes[0].normal, t->edge3, p->normal);
		VectorNormalize(p->normal);
		p->dist = DotProduct(t->v[0], p->normal);
		break;
	default:
		if (!t->bevels)
			return NULL;
		while (t->bevel < 9)
		{
			int b = t->bevel++;
			if (BIH_TriangleBevel(p, &t->planes[0], t->v, b/3, b%3))
			{
				t->count++;
				return p;
			}
		}
		return NULL;
	}
	t->count++;
	return p;
}

/*FTESurf Patch 1630: a displacement triangle is solid on the side it is drawn on.  Patch 256 had turned a third of them
  round for collision, which put their slab in front of the visible surface.  Only movement numbers below 13 (bih_oldwind)
  still meet them that way, so that old recordings replay.*/
static void BIH_RenderWinding(struct bihdata_s *d, index_t rw[3])
{
	rw[0] = d->tri.indexes[0];
	rw[1] = d->tri.indexes[2];
	rw[2] = d->tri.indexes[1];
	d->tri.indexes = rw;
}
static void BIH_ClipToTriangle(struct bihtrace_s *fte_restrict tr, const struct bihdata_s *info);
static void BIH_TestToTriangle(struct bihtrace_s *fte_restrict tr, const struct bihdata_s *info);
/*FTESurf Patch 3063: a triangle of a turned prop, met in the map's axes, where the box stands straight.  The two clippers
  below take the box's sides along the PROP's axes, so at a prop turned by 90 degrees its width and its depth change places.
  A player's box is square and cannot tell, and recordings hold what it meets, so only a caller that sets bih_turnback comes
  here: its box is a player's with a part cut off.*/
#ifdef __GNUC__
__attribute__((noinline))	//its copies are not the clippers'
#endif
static void BIH_TriangleTurnedBack(struct bihtrace_s *fte_restrict tr, const struct bihdata_s *info, void (*clip)(struct bihtrace_s *fte_restrict tr, const struct bihdata_s *info))
{
	struct bihtrace_s straight = *tr;
	struct bihdata_s d = *info;
	index_t indexes[3] = {0, 1, 2};
	vecV_t v[3];
	vec3_t n;
	int i, j;

	straight.boxrotated = straight.turnback = false;
	for (j = 0; j < 3; j++)
	{	//boxaxis[j] is the map's axis j as the prop sees it
		straight.startpos[j] = DotProduct(tr->startpos, tr->boxaxis[j]);
		straight.endpos[j] = DotProduct(tr->endpos, tr->boxaxis[j]);
		straight.bounds.min[j] = min(straight.startpos[j], straight.endpos[j]) + tr->size.min[j];
		straight.bounds.max[j] = max(straight.startpos[j], straight.endpos[j]) + tr->size.max[j];
		for (i = 0; i < 3; i++)
			v[i][j] = DotProduct(info->tri.xyz[info->tri.indexes[i]], tr->boxaxis[j]);
	}
	d.tri.xyz = v;
	d.tri.indexes = indexes;
	straight.trace.surface = NULL;
	clip(&straight, &d);
	if (!straight.trace.surface)
		straight.trace.surface = tr->trace.surface;
	else
	{	//it is the nearest so far, and the caller turns the normal of whatever is into the map's axes
		VectorCopy(straight.trace.plane.normal, n);
		for (i = 0; i < 3; i++)
			straight.trace.plane.normal[i] = n[0]*tr->boxaxis[0][i] + n[1]*tr->boxaxis[1][i] + n[2]*tr->boxaxis[2][i];
	}
	tr->trace = straight.trace;
}
static void BIH_ClipToTriangle(struct bihtrace_s *fte_restrict tr, const struct bihdata_s *info)
{
	int i, j;
	float *p1, *p2, *p3;
	bihtriplanes_t tri;
	const mplane_t *plane;
	vec3_t tmins, tmaxs;

	const mplane_t	*clipplane;
	float		dist;
	float		enterfrac, leavefrac, nearfrac;
	vec3_t		ofs;
	float		d1, d2;
	qboolean	getout, startout;
	float		f;
	float		boxenter, boxleave;
	qboolean	boxout;
	static const mplane_t	bboxplanes[6] =
	{
		{{1, 0, 0}},
		{{0, 1, 0}},
		{{0, 0, 1}},
		{{-1, 0, 0}},
		{{0, -1, 0}},
		{{0, 0, -1}},
	};
	size_t u;

	if (tr->turnback)
	{
		BIH_TriangleTurnedBack(tr, info, BIH_ClipToTriangle);
		return;
	}

	p1 = info->tri.xyz[info->tri.indexes[0]];
	p2 = info->tri.xyz[info->tri.indexes[1]];
	p3 = info->tri.xyz[info->tri.indexes[2]];

	//determine the triangle extents, and skip the triangle if we're completely out of bounds
	for (j = 0; j < 3; j++)
	{
		tmins[j] = p1[j];
		if (tmins[j] > p2[j])
			tmins[j] = p2[j];
		if (tmins[j] > p3[j])
			tmins[j] = p3[j];
		if (tr->bounds.max[j]+(1/8.f) < tmins[j])
			return;
		tmaxs[j] = p1[j];
		if (tmaxs[j] < p2[j])
			tmaxs[j] = p2[j];
		if (tmaxs[j] < p3[j])
			tmaxs[j] = p3[j];
		if (tr->bounds.min[j]-(1/8.f) > tmaxs[j])
			return;
	}

	/*FTESurf Patch 2747: the box's own six planes first, for a verdict of "no" only: they need no normal.  enterfrac only
	  grows and leavefrac only falls, so once the enter is past the leave or past what the trace has already hit, no
	  further plane can make this triangle count; the six are gone through again below, in their old place, for the
	  triangles that remain, so that which plane is reported does not change.*/
	boxenter = -1;
	boxleave = 2;
	boxout = false;
	if (tr->shape)
	{
		for (i = 0; i < countof(bboxplanes); i++)
		{
			if (i < 3)
			{	//positive normal
				dist = tr->size.min[i];
				dist = tmaxs[i] - dist;
				d1 = tr->startpos[i] - dist;
				d2 = tr->endpos[i] - dist;
			}
			else
			{	//negative normal
				j = i-3;
				dist = -tr->size.max[j];
				dist = -tmins[j] - dist;
				d1 = -tr->startpos[j] - dist;
				d2 = -tr->endpos[j] - dist;
			}
			if (d1 > 0)
			{
				if (d2 >= d1)
					return;
				boxout = true;
			}
			else if (d2 <= 0)
				continue;
			f = (d1) / (d1-d2);
			if (d1 > d2)
			{
				if (f > boxenter)
					boxenter = f;
			}
			else if (f < boxleave)
				boxleave = f;
		}
		if (boxout && (boxenter > boxleave || boxenter > tr->trace.truefraction))
			return;
	}

	tri.v[0] = p1;
	tri.v[1] = p2;
	tri.v[2] = p3;
	tri.count = tri.bevel = 0;
	/*FTESurf Patch 258 -- see the essay above BIH_TriangleBevel.  Only for a
	  shaped trace: a point trace's Minkowski sum IS the prism, so the three
	  in-plane planes above are already exact for it and these would be pure
	  cost.  tr->shape is 0 for shape_ispoint, which is the same test the axial
	  bevel block below uses. */
	tri.bevels = tr->shape && pm_trisoup_bevels.ival;

	nearfrac=0;
	enterfrac = -1;
	leavefrac = 2;
	clipplane = NULL;

	getout = false;
	startout = false;

	while ((plane = BIH_TriangleNextPlane(&tri)))
	{
		calcdist(dist, plane)

		d1 = DotProduct (tr->startpos, plane->normal) - dist;
		d2 = DotProduct (tr->endpos, plane->normal) - dist;

		if (d2 > 0)
			getout = true;	// endpoint is not in solid
		if (d1 > 0)
			startout = true;

		// if completely in front of face, no intersection
		if (d1 > 0 && d2 >= d1)
			return;

		if (d1 <= 0 && d2 <= 0)
			continue;

		// crosses face
		if (d1 > d2)
		{	// enter
			f = (d1) / (d1-d2);
			if (f > enterfrac)
			{
				enterfrac = f;
				nearfrac = (d1-DIST_EPSILON) / (d1-d2);
				clipplane = plane;
			}
		}
		else
		{	// leave
			f = (d1) / (d1-d2);
			if (f < leavefrac)
				leavefrac = f;
		}
		if ((startout || boxout) && (enterfrac > leavefrac || enterfrac > boxleave || boxenter > leavefrac || enterfrac > tr->trace.truefraction))
			return;	//Patch 2747
	}

	if (tr->shape)	//bevel the brush axially (to match the player's bbox), in case that wasn't already done
	for (i=0, plane = bboxplanes; i<countof(bboxplanes) ; i++, plane++)
	{
		if (i < 3)
		{	//positive normal
			dist = tr->size.min[i];
			dist = tmaxs[i] - dist;
			d1 = tr->startpos[i] - dist;
			d2 = tr->endpos[i] - dist;
		}
		else
		{	//negative normal
			j = i-3;
			dist = -tr->size.max[j];
			dist = -tmins[j] - dist;
			d1 = -tr->startpos[j] - dist;
			d2 = -tr->endpos[j] - dist;
		}

		if (d2 > 0)
			getout = true;	// endpoint is not in solid
		if (d1 > 0)
			startout = true;

		// if completely in front of face, no intersection
		if (d1 > 0 && d2 >= d1)
			return;

		if (d1 <= 0 && d2 <= 0)
			continue;

		// crosses face
		if (d1 > d2)
		{	// enter
			f = (d1) / (d1-d2);
			if (f > enterfrac)
			{
				enterfrac = f;
				nearfrac = (d1-DIST_EPSILON) / (d1-d2);
				clipplane = plane;
			}
		}
		else
		{	// leave
			f = (d1) / (d1-d2);
			if (f < leavefrac)
				leavefrac = f;
		}
	}

	if (!startout)
	{	// original point was inside brush
		tr->trace.startsolid = true;
		if (!getout)
			tr->trace.allsolid = true;
		return;
	}
	if (enterfrac <= leavefrac)
	{
		if (enterfrac > -1 && enterfrac <= tr->trace.truefraction)
		{
			if (enterfrac < 0)
				enterfrac = 0;

			tr->trace.fraction = nearfrac;
			tr->trace.truefraction = enterfrac;
			tr->ramporder = NULL;

			if ((u=clipplane-bboxplanes) < countof(bboxplanes))	//hit one of the bbox planes. get the proper plane dist.
				tr->trace.plane.dist = (u < 3)?tmaxs[u]:-tmins[u-3];
			else
				tr->trace.plane.dist = clipplane->dist;
			VectorCopy(clipplane->normal, tr->trace.plane.normal);
			tr->trace.surface = &nullsurface.c;
			tr->trace.contents = info->contents;

			//FTESurf Patch 258: see the essay above this function.  u is always
			//assigned by the test above, and is the bbox-plane index when it is
			//in range; otherwise clipplane points into tri.planes[].
			bih_probe_plane = (u < countof(bboxplanes))?100+(int)u:(int)(clipplane-tri.planes);
			VectorCopy(clipplane->normal, bih_probe_norm);
			VectorCopy(p1, bih_probe_tri[0]);
			VectorCopy(p2, bih_probe_tri[1]);
			VectorCopy(p3, bih_probe_tri[2]);

			/*Patch 317.  Same branch, so nothing is paid on the losing path.
			  model stays NULL here on purpose: a triangle in the WORLD bih is a
			  displacement and genuinely has no model, and the BIH_MODEL frame is
			  the only thing that knows otherwise -- it fills this in on the way
			  back out, along with the rotation into world space. */
			bih_probe_kind = 1;
			bih_probe_idx[0] = info->tri.indexes[0];
			bih_probe_idx[1] = info->tri.indexes[1];
			bih_probe_idx[2] = info->tri.indexes[2];
			bih_probe_contents = info->contents;
			bih_probe_model = NULL;
			VectorClear(bih_probe_modelorg);
			bih_probe_surf[0] = 0;
			bih_probe_seq++;
		}
	}
}

static void BIH_TestToTriangle(struct bihtrace_s *fte_restrict tr, const struct bihdata_s *info)
{
	int j;
	float *p1, *p2, *p3;
	bihtriplanes_t tri;	//FTESurf Patch 258: it MUST match BIH_ClipToTriangle
	const mplane_t *plane;
	vec3_t tmins, tmaxs;

	int			i;
	float		dist;
	vec3_t		ofs;
	float		d1;
	static const mplane_t	bboxplanes[6] = //we change the dist, but nothing else
	{
		{{1, 0, 0}},
		{{0, 1, 0}},
		{{0, 0, 1}},
		{{-1, 0, 0}},
		{{0, -1, 0}},
		{{0, 0, -1}},
	};

	if (tr->turnback)
	{
		BIH_TriangleTurnedBack(tr, info, BIH_TestToTriangle);
		return;
	}

	p1 = info->tri.xyz[info->tri.indexes[0]];
	p2 = info->tri.xyz[info->tri.indexes[1]];
	p3 = info->tri.xyz[info->tri.indexes[2]];

	//determine the triangle extents, and skip the triangle if we're completely out of bounds
	for (j = 0; j < 3; j++)
	{
		tmins[j] = p1[j];
		if (tmins[j] > p2[j])
			tmins[j] = p2[j];
		if (tmins[j] > p3[j])
			tmins[j] = p3[j];
		if (tr->bounds.max[j]+(1/8.f) < tmins[j])
			return;
		tmaxs[j] = p1[j];
		if (tmaxs[j] < p2[j])
			tmaxs[j] = p2[j];
		if (tmaxs[j] < p3[j])
			tmaxs[j] = p3[j];
		if (tr->bounds.min[j]-(1/8.f) > tmaxs[j])
			return;
	}

	//FTESurf Patch 2747: before the triangle's own planes, which need normals; any plane in front is a no
	if (tr->shape)	//bevel the brush axially (to match the player's bbox), in case that wasn't already done
	for (i=0, plane = bboxplanes; i<countof(bboxplanes) ; i++, plane++)
	{
		if (i < 3)
		{	//positive normal
			dist = tr->size.min[i];
			dist = tmaxs[i] - dist;
			d1 = tr->startpos[i] - dist;
		}
		else
		{	//negative normal
			j = i-3;
			dist = -tr->size.max[j];
			dist = -tmins[j] - dist;
			d1 = -tr->startpos[j] - dist;
		}

		// if completely in front of face, no intersection
		if (d1 > 0)
			return;
	}

	//FTESurf Patch 258: in lockstep with BIH_ClipToTriangle, via the same builder.
	tri.v[0] = p1;
	tri.v[1] = p2;
	tri.v[2] = p3;
	tri.count = tri.bevel = 0;
	tri.bevels = tr->shape && pm_trisoup_bevels.ival;
	while ((plane = BIH_TriangleNextPlane(&tri)))
	{
		calcdist(dist, plane)
		d1 = DotProduct (tr->startpos, plane->normal) - dist;
		if (d1 > 0)
			return;
	}

	tr->trace.startsolid = tr->trace.allsolid = true;
	tr->trace.contents |= info->contents;
}

#if defined(Q2BSPS) || defined(Q3BSPS)
//This side of this brush stops the box, as far as is known. The shares are written by the caller.
static void BIH_BrushWon (struct bihtrace_s *fte_restrict tr, const q2cbrush_t *brush, const q2cbrushside_t *side)
{
	tr->trace.plane.dist = side->plane->dist;
	VectorCopy(side->plane->normal, tr->trace.plane.normal);
	tr->trace.surface = &(side->surface->c);
	tr->trace.contents = brush->contents;
	bih_probe_plane = -1;	//FTESurf Patch 258: a brush won, so any triangle record is stale.

	/*Patch 317.  bih_probe_plane STAYS -1: there is no triangle plane
	  here and the five-plane naming table does not apply to a brush
	  side.  What it must stop doing is being the ONLY thing said -- the
	  reader could not tell "a brush won" from "a patch won" from
	  "nothing was hit", and reported all three as the first one.  With
	  the normal recorded the reader can run the same match test it runs
	  on triangles and state which of the three it was. */
	bih_probe_kind = 2;
	VectorCopy(side->plane->normal, bih_probe_norm);
	bih_probe_contents = brush->contents;
	Q_strncpyz(bih_probe_surf, side->surface->c.name, sizeof(bih_probe_surf));
	bih_probe_model = NULL;
	VectorClear(bih_probe_modelorg);
	bih_probe_idx[0] = bih_probe_idx[1] = bih_probe_idx[2] = 0;
	bih_probe_seq++;
}

/*The box of a moving player (bih_sourceclip) is swept by box_sweep.h, for everything else BIH_ClipBoxToBrush below asks.
  BIH_TraceUncached fills tr->way once for all brushes of a model.*/
static inline const float *BIH_BrushSide (const void *brush, int number)
{	//mplane_t begins with the normal and the distance
	return (const float*)((const q2cbrush_t*)brush)->brushside[number].plane;
}
typedef struct
{
	const struct bihtrace_s *tr;
	const q2cbrush_t *brush;
	float *plane;
} bihturned_t;
static inline const float *BIH_TurnedSide (const void *turned, int number)
{	//in a turned model the box stands askew, which box_sweep.h does not know: the plane is moved out by the box here, and tr->way has no size
	const bihturned_t *t = turned;
	const struct bihtrace_s *tr = t->tr;
	const mplane_t *plane = t->brush->brushside[number].plane;
	VectorCopy(plane->normal, t->plane);
	t->plane[3] = plane->dist
		+ tr->size.max[0]*fabs(DotProduct(tr->boxaxis[0], plane->normal))
		+ tr->size.max[1]*fabs(DotProduct(tr->boxaxis[1], plane->normal))
		+ tr->size.max[2]*fabs(DotProduct(tr->boxaxis[2], plane->normal));
	return t->plane;
}
/* Patch 3087: the edges of ramps, for the movement numbers from 31 (bih_exact). Ramps are most often made of several brushes or
 * of several pieces of a prop, and a player slides over from one to the next all the time. Which of them holds him in the one
 * tick in which he is on both, or on neither, decides about his speed.
 *
 * The tree is walked by place. Of two ramps that are met right at the start, the one counts that comes first in the first leaf
 * of the map that has both. */
static int BIH_RampOrder (const cliporder_t *a, const cliporder_t *b)
{
	while (a && b)
	{
		if (a->leaf == b->leaf)
			return a->rank - b->rank;
		if (a->leaf < b->leaf)
			a = a->next;
		else
			b = b->next;
	}
	return 0;
}

static qboolean BIH_RampSide (const q2cbrush_t *brush, int side)
{
	const float up = brush->brushside[side].plane->normal[2];
	return up >= 0.1f && up < 0.7f;
}

static float BIH_BoxGap (const boxway_t *way, const float *plane, const float *point)
{
	const float reach = way->half[0]*fabsf(plane[0]) + way->half[1]*fabsf(plane[1]) + way->half[2]*fabsf(plane[2]);
	return DotProduct(point, plane) - (plane[3] + reach);
}

/* The box leaves this ramp of a prop (BOX_SEAM) after that share of its way. Does another piece of the prop go on there? It has
 * to reach past the place by the usual gap, and what it holds the box up with has to be a ramp too, not a wall. */
static qboolean BIH_RampGoesOn (const boxway_t *way, float share, const q2cbrush_t *brush, int side, const q2cbrush_t *pieces, unsigned int numpieces)
{
	const float *ramp = BIH_BrushSide(brush, side);
	const float end = BIH_BoxGap(way, ramp, way->end);
	const float into = BIH_BoxGap(way, ramp, way->start) - end;
	vec3_t point;
	unsigned int i;
	int j;

	for (j = 0; j < 3; j++)
		point[j] = way->start[j] + share * (way->end[j] - way->start[j]);
	for (i = 0; i < numpieces; i++)
	{
		const q2cbrush_t *b = &pieces[i];
		int nearest = 0;
		float largest = 0;
		if (b == brush || b->contents != brush->contents || !b->numsides)
			continue;
		for (j = 0; j < b->numsides; j++)
		{
			const float gap = BIH_BoxGap(way, BIH_BrushSide(b, j), point);
			if (gap > -DIST_EPSILON)
				break;
			if (!j || gap > largest)
			{
				largest = gap;
				nearest = j;
			}
		}
		if (j == b->numsides && BIH_RampSide(b, nearest))
		{	/* A way along the ramp stays within the usual gap. One that goes deeper may not skip a hole between the two pieces
			 * that is wider than the part of this way that goes into the other ramp, and the gap. */
			const float *p = BIH_BrushSide(b, nearest);
			if (end >= -DIST_EPSILON || BIH_BoxGap(way, p, way->start) <= DIST_EPSILON + into * DotProduct(p, ramp))
				return true;
		}
	}
	return false;
}

/* BoxSweep_Brush for a brush that is not turned; BOX_MISSED also where an earlier ramp goes first. */
static int BIH_SweepExact (struct bihtrace_s *fte_restrict tr, const q2cbrush_t *brush, const q2cbrush_t *pieces, unsigned int numpieces, boxstop_t *stop)
{
	const clipbrush_t *clip = tr->clipbrushes && brush->clip ? &tr->clipbrushes[brush->clip-1] : NULL;
	const int order = clip ? BIH_RampOrder(clip->order, tr->ramporder) : 0;
	int result;

	if (order < 0)
		stop->limit = 1;	/* so that it is met at all: right at the start is not nearer than right at the start */
	result = BoxSweep_Brush(&tr->way, brush, brush->numsides, BIH_BrushSide, stop, brush->contents == FTECONTENTS_BODY ? BOX_EXACT_PROP : BOX_EXACT);
	if (result == BOX_SEAM)
	{
		if (!BIH_RampSide(brush, stop->side) || !BIH_RampGoesOn(&tr->way, stop->share, brush, stop->side, pieces, numpieces))
			return BOX_MISSED;
		stop->share = stop->limit = 0;
		result = BOX_STOPPED;
	}
	if (result == BOX_MISSED && (brush->contents & FTECONTENTS_PLAYERCLIP) && clip && clip->mapsides > 0 && clip->mapsides < brush->numsides)
	{	/* The loader's bevels can end a ramp of player clip a tick too early. They are for coming to it; who is on it already
		 * goes by the sides that the map has. */
		boxstop_t bare = *stop;
		if (BoxSweep_Brush(&tr->way, brush, clip->mapsides, BIH_BrushSide, &bare, BOX_EXACT) == BOX_STOPPED && bare.share == 0 &&
			BIH_RampSide(brush, bare.side))
		{
			*stop = bare;
			result = BOX_STOPPED;
		}
	}
	if (result == BOX_STOPPED)
	{
		const qboolean start = stop->share == 0 && BIH_RampSide(brush, stop->side);
		if ((order < 0 && !start) || (order > 0 && start))
			return BOX_MISSED;
		tr->ramporder = start && clip ? clip->order : NULL;
	}
	return result;
}

/* pieces: the prop's, this brush among them; NULL = it is none of a prop's */
static void BIH_SweepPlayer (struct bihtrace_s *fte_restrict tr, const q2cbrush_t *brush, const q2cbrush_t *pieces, unsigned int numpieces)
{
	boxstop_t stop;
	int result;

	stop.share = tr->trace.fraction;
	stop.limit = tr->trace.truefraction;
	stop.side = -1;
	if (tr->boxrotated)
	{
		float plane[4];
		bihturned_t turned;
		turned.tr = tr;
		turned.brush = brush;
		turned.plane = plane;
		result = BoxSweep_Brush(&tr->way, &turned, brush->numsides, BIH_TurnedSide, &stop, BOX_STANDARD);
		if (result == BOX_STOPPED)
			tr->ramporder = NULL;
	}
	else if (bih_exact)
		result = BIH_SweepExact(tr, brush, pieces, numpieces, &stop);
	else
		result = BoxSweep_Brush(&tr->way, brush, brush->numsides, BIH_BrushSide, &stop, BOX_STANDARD);

	switch (result)
	{
	case BOX_STAYED_INSIDE:
		tr->trace.allsolid = true;
		//fallthrough
	case BOX_BEGAN_INSIDE:
		tr->trace.startsolid = true;
		break;
	case BOX_STOPPED:
		tr->trace.fraction = stop.share;
		tr->trace.truefraction = stop.limit;
		BIH_BrushWon(tr, brush, &brush->brushside[stop.side]);
		break;
	}
}

static void BIH_ClipBoxToBrush (struct bihtrace_s *fte_restrict tr, const q2cbrush_t *brush, const q2cbrush_t *pieces, unsigned int numpieces)
{
	int			i, j;
	mplane_t	*plane;
	float		dist;
	float		enterfrac, leavefrac;
	vec3_t		ofs;
	float		d1, d2;
	qboolean	getout, startout;
	float		f;
	q2cbrushside_t	*side, *leadside;

	float nearfrac=0;
	enterfrac = -1;
	leavefrac = 2;

	if (bih_sourceclip && tr->shape == shape_isbox)
	{
		BIH_SweepPlayer(tr, brush, pieces, numpieces);
		return;
	}
	if (!brush->numsides)
		return;

	getout = false;
	startout = false;
	leadside = NULL;

	for (i=0 ; i<brush->numsides ; i++)
	{
		side = brush->brushside+i;
		plane = side->plane;

		calcdist(dist, plane)
		d1 = DotProduct (tr->startpos, plane->normal) - dist;
		d2 = DotProduct (tr->endpos, plane->normal) - dist;

		if (d2 > 0)
			getout = true;	// endpoint is not in solid
		if (d1 > 0)
			startout = true;

		// if completely in front of face, no intersection
		if (d1 > 0 && d2 >= d1)
			return;

		if (d1 <= 0 && d2 <= 0)
			continue;

		// crosses face
		if (d1 > d2)
		{	// enter
			f = (d1) / (d1-d2);
			if (f > enterfrac)
			{
				enterfrac = f;
				nearfrac = (d1-DIST_EPSILON) / (d1-d2);
				leadside = side;
			}
		}
		else
		{	// leave
			f = (d1) / (d1-d2);
			if (f < leavefrac)
				leavefrac = f;
		}
	}

	if (!startout)
	{	// original point was inside brush
		tr->trace.startsolid = true;
		if (!getout)
			tr->trace.allsolid = true;
		return;
	}
	if (enterfrac <= leavefrac)
	{
		if (enterfrac > -1 && enterfrac <= tr->trace.truefraction)
		{
			if (enterfrac < 0)
				enterfrac = 0;

			tr->trace.fraction = nearfrac;
			tr->trace.truefraction = enterfrac;
			BIH_BrushWon(tr, brush, leadside);
		}
	}
}
static void BIH_TestBoxInBrush (struct bihtrace_s *fte_restrict tr, q2cbrush_t *brush)
{
	int			i, j;
	mplane_t	*plane;
	float		dist;
	vec3_t		ofs;
	float		d1;
	q2cbrushside_t	*side;

	if (!brush->numsides)
		return;

	for (i=0 ; i<brush->numsides ; i++)
	{
		side = brush->brushside+i;
		plane = side->plane;

		calcdist(dist, plane)
		d1 = DotProduct (tr->startpos, plane->normal) - dist;

		// if completely in front of face, no intersection
		if (d1 > 0)
			return;
	}

	// inside this brush
	tr->trace.startsolid = tr->trace.allsolid = true;
	tr->trace.contents |= brush->contents;
}
#endif

#ifdef Q3BSPS
static void BIH_ClipBoxToPatch (struct bihtrace_s *fte_restrict tr, q2cbrush_t *brush)
{
	int			i, j;
	mplane_t	*plane, *clipplane;
	float		enterfrac, leavefrac, nearfrac = 0;
	vec3_t		ofs;
	float		d1, d2;
	float dist;
	qboolean	startout;
	float		f;
	q2cbrushside_t	*side, *leadside;

	if (!brush->numsides)
		return;

	enterfrac = -1;
	leavefrac = 2;
	clipplane = NULL;
	startout = false;
	leadside = NULL;

	for (i=0 ; i<brush->numsides ; i++)
	{
		side = brush->brushside+i;
		plane = side->plane;

		calcdist(dist, plane)
		d1 = DotProduct (tr->startpos, plane->normal) - dist;
		d2 = DotProduct (tr->endpos, plane->normal) - dist;

		// if completely in front of face, no intersection
		if (d1 > 0 && d2 >= d1)
			return;

		if (d1 > 0)
			startout = true;

		if (d1 <= 0 && d2 <= 0)
			continue;

		// crosses face
		if (d1 > d2)
		{	// enter
			f = (d1) / (d1-d2);
			if (f > enterfrac)
			{
				enterfrac = f;
				nearfrac = (d1-DIST_EPSILON) / (d1-d2);
				clipplane = plane;
				leadside = side;
			}
		}
		else
		{	// leave
			f = (d1) / (d1-d2);
			if (f < leavefrac)
				leavefrac = f;
		}
	}

	if (!startout)
	{
		tr->trace.startsolid = true;
		return;		// original point is inside the patch
	}

	if (nearfrac <= leavefrac)
	{
		if (leadside && leadside->surface
			&& enterfrac <= tr->trace.truefraction)
		{
			if (enterfrac < 0)
				enterfrac = 0;
			tr->trace.truefraction = enterfrac;
			tr->ramporder = NULL;
			tr->trace.fraction = nearfrac;
			tr->trace.plane.dist = clipplane->dist;
			VectorCopy(clipplane->normal, tr->trace.plane.normal);
			tr->trace.surface = &leadside->surface->c;
			tr->trace.contents = brush->contents;
			bih_probe_plane = -1;	//FTESurf Patch 258: a patch won, so any triangle record is stale.
		}
		else if (enterfrac < tr->trace.truefraction)
			leavefrac=0;
	}
}
static void BIH_TestBoxInPatch (struct bihtrace_s *fte_restrict tr, q2cbrush_t *brush)
{
	int			i, j;
	mplane_t	*plane;
	vec3_t		ofs, ofs2;
	float dist, thickness;
	float		d1;
	q2cbrushside_t	*side;

	if (!brush->numsides)
		return;

	i = 0;	//front plane
	{
		side = brush->brushside+i;
		plane = side->plane;

		switch(tr->shape)
		{
		default:
		case shape_isbox:
			for (j=0 ; j<3 ; j++)
			{
				if (plane->normal[j] < 0)
					ofs[j] = tr->size.max[j], ofs2[j] = tr->size.min[j];
				else
					ofs[j] = tr->size.min[j], ofs2[j] = tr->size.max[j];
			}

			dist = DotProduct (ofs, plane->normal);
			thickness = DotProduct (ofs2, plane->normal)-dist;
			dist = plane->dist - dist;
			break;
		case shape_iscapsule:
			dist = DotProduct(tr->up, plane->normal);
			thickness = dist*(tr->capsulesize[(dist<0)?2:1]) + tr->capsulesize[0]*2;
			dist = dist*(tr->capsulesize[(dist<0)?1:2]) - tr->capsulesize[0];
			dist = plane->dist - dist;
			break;
		case shape_ispoint:
			dist = plane->dist;
			thickness = 0;
			break;
		}

		d1 = DotProduct (tr->startpos, plane->normal) - dist;

		// if completely in front of face, no intersection
		if (d1 > 0)
			return;

		//point is behind the front plane, so no real intersection.
		if (thickness < 0.25)
			thickness = 0.25; //FIXME: patches should probably be infinitely thin, but that makes stuff messy.
		if (d1 < -thickness)
			return;
	}

	for (i=1 ; i<brush->numsides ; i++)
	{
		side = brush->brushside+i;
		plane = side->plane;

		calcdist(dist, plane)
		d1 = DotProduct (tr->startpos, plane->normal) - dist;

		// if completely in front of face, no intersection
		if (d1 > 0)
			return;
	}

	// inside this patch
	tr->trace.startsolid = tr->trace.allsolid = true;
	tr->trace.contents = brush->contents;
}
#endif


// Use packed binary32 only in builds where the scalar multiply and add do not fuse.
#if defined(BIH_USEBIH) && defined(__x86_64__) && defined(__SSE2__) && !defined(__FMA__) && !defined(__FMA4__) && !defined(__FAST_MATH__)
#include <emmintrin.h>
#define BIH_SIMD_CLIP
static inline __m128 BIH_WalkLoad3(const vec3_t v)
{
	return _mm_setr_ps(v[0], v[1], v[2], v[0]);
}
static inline void BIH_WalkClip3(const struct bihtrace_s *tr, const struct bihbox_s *move, float nearfrac, float farfrac, struct bihbox_s *out)
{
	const __m128 start = BIH_WalkLoad3(tr->startpos), dir = BIH_WalkLoad3(tr->totalmove);
	const __m128 expand = BIH_WalkLoad3(tr->expand);
	const __m128 nearpt = _mm_add_ps(start, _mm_mul_ps(_mm_set1_ps(nearfrac), dir));
	const __m128 farpt = _mm_add_ps(start, _mm_mul_ps(_mm_set1_ps(farfrac), dir));
	// Select the second operand on ties or unordered inputs, just like the original comparisons.
	const __m128 lo = _mm_max_ps(BIH_WalkLoad3(move->min), _mm_sub_ps(_mm_min_ps(farpt, nearpt), expand));
	const __m128 hi = _mm_min_ps(BIH_WalkLoad3(move->max), _mm_add_ps(_mm_max_ps(nearpt, farpt), expand));
	memcpy(out->min, &lo, sizeof(vec3_t));
	memcpy(out->max, &hi, sizeof(vec3_t));
}
#elif defined(BIH_USEBIH) && defined(__aarch64__) && defined(__ARM_NEON) && !defined(__FAST_MATH__)
//FTESurf Patch 2834: the same for the ARM servers. Compare and select, not fmin/fmax, which settle ties and unordered inputs otherwise.
#include <arm_neon.h>
#define BIH_SIMD_CLIP
static inline float32x4_t BIH_WalkLoad3(const vec3_t v)
{
	return vcombine_f32(vld1_f32(v), vld1_dup_f32(v+2));
}
static inline void BIH_WalkStore3(vec3_t v, float32x4_t x)
{
	vst1_f32(v, vget_low_f32(x));
	vst1q_lane_f32(v+2, x, 2);
}
static inline void BIH_WalkClip3(const struct bihtrace_s *tr, const struct bihbox_s *move, float nearfrac, float farfrac, struct bihbox_s *out)
{
	const float32x4_t start = BIH_WalkLoad3(tr->startpos), dir = BIH_WalkLoad3(tr->totalmove), expand = BIH_WalkLoad3(tr->expand);
	const float32x4_t movemin = BIH_WalkLoad3(move->min), movemax = BIH_WalkLoad3(move->max);
	const float32x4_t nearpt = vaddq_f32(start, vmulq_n_f32(dir, nearfrac)), farpt = vaddq_f32(start, vmulq_n_f32(dir, farfrac));	//two roundings
	const uint32x4_t s = vcgtq_f32(nearpt, farpt);
	const float32x4_t lo = vsubq_f32(vbslq_f32(s, farpt, nearpt), expand), hi = vaddq_f32(vbslq_f32(s, nearpt, farpt), expand);
	BIH_WalkStore3(out->min, vbslq_f32(vcgtq_f32(movemin, lo), movemin, lo));
	BIH_WalkStore3(out->max, vbslq_f32(vcltq_f32(movemax, hi), movemax, hi));
}
#endif
#ifdef BIH_USEBIH
static inline void BIH_WalkClip(const struct bihtrace_s *tr, const struct bihbox_s *move, float nearfrac, float farfrac, struct bihbox_s *out)
{
#ifdef BIH_SIMD_CLIP
	BIH_WalkClip3(tr, move, nearfrac, farfrac, out);
#else
	unsigned int a, s;
	vec3_t points[2];
	VectorMA(tr->startpos, nearfrac, tr->totalmove, points[0]);
	VectorMA(tr->startpos, farfrac, tr->totalmove, points[1]);
	for (a = 0; a < 3; a++)
	{
		s = points[0][a] > points[1][a];
		out->min[a] = max(move->min[a], points[s][a] - tr->expand[a]);
		out->max[a] = min(move->max[a], points[!s][a] + tr->expand[a]);
	}
#endif
}
#endif

#ifdef __GNUC__
__attribute__((noinline))	//its trace_t and saved registers are not the walk's
#endif
static void BIH_TraceModel (struct bihtrace_s *fte_restrict tr, const struct bihnode_s *fte_restrict node)
{	//a BIH_MODEL or BIH_MODELSCALED leaf (Patch 2150: on the model and transform BIH_LeafModel picks)
	trace_t sub;
	vec3_t start_l;
	vec3_t end_l;
	struct bihproberec_s probesave;	//Patch 317
	unsigned int probeseq;

	const struct bihtransform_s *ltr;
	model_t *submod = BIH_LeafModel(&node->data, node->type, &ltr);
#if defined(Q2BSPS) || defined(Q3BSPS)
	q2cbrush_t *brushes;
	unsigned int nb;
#endif
	if (!submod)
		return;	//Patch 2150
#if defined(Q2BSPS) || defined(Q3BSPS)
	if (bih_phybrushes && (nb = BIH_PropBrushes(ltr, &brushes)))
	{	//Patch 764: every convex piece of the prop is swept like a brush, so the faces
		//where two pieces meet lie inside the solid and stop nothing.
		const struct bihtransform_s *trn = ltr;
		unsigned int i;
		probeseq = bih_probe_seq;
		for (i = 0; i < nb; i++)
		{
			q2cbrush_t *b = &brushes[i];
			//the whole move, not movesubbounds: a hull may reach past the leaf's bounds
			if ((b->contents & tr->hitcontents) && BIH_BoundsIntersect(b->absmins, b->absmaxs, tr->bounds.min, tr->bounds.max))
				BIH_ClipBoxToBrush (tr, b, brushes, nb);
		}
		if (bih_probe_seq != probeseq)
		{
			bih_probe_model = submod;
			VectorCopy(trn->origin, bih_probe_modelorg);
		}
		return;
	}
#endif

	if (submod->loadstate != MLS_LOADED && !Sys_IsMainThread())
	{	//Patch 1467: a tas_rollout_batch worker may not load: its candidate is rerun on the main thread
		pm_threadabort = true;
		return;
	}
	if (submod->loadstate != MLS_LOADED)
	{
		static float throttle;
		COM_AssertMainThread("BIH_RecursiveTrace embedded model reloading");
		if (submod->loadstate == MLS_NOTLOADED)	//pull it back in if it was flushed.
		Mod_LoadModel(submod, MLV_WARN);
		while(submod->loadstate == MLS_LOADING)
			COM_WorkerPartialSync(submod, &submod->loadstate, MLS_LOADING);
		if (submod->loadstate != MLS_LOADED)
		{
			Con_ThrottlePrintf(&throttle, 1, "BIH: embedded model %s failed to load\n", submod->name);
			return; //something bad happened...
		}
		Con_DPrintf("BIH: embedded model ^[%s\\modelviewer\\%s^] now loading\n", submod->name,submod->name);
	}

	VectorSubtract (tr->startpos, ltr->origin, start_l);
	VectorSubtract (tr->endpos, ltr->origin, end_l);
	BIH_ProbeSave(&probesave);	//Patch 317
	probeseq = bih_probe_seq;
	submod->funcs.NativeTrace(submod, 0, NULLFRAMESTATE, ltr->axis, start_l, end_l, tr->size.min, tr->size.max, tr->shape==shape_iscapsule, tr->hitcontents, &sub);

	if (sub.truefraction < tr->trace.truefraction)
	{
		tr->trace.truefraction = sub.truefraction;
		tr->ramporder = NULL;
		tr->trace.fraction = sub.fraction;
		tr->trace.plane.dist = sub.plane.dist;
		VectorCopy(sub.plane.normal, tr->trace.plane.normal);
		tr->trace.surface = sub.surface;
		tr->trace.contents = sub.contents;
		tr->trace.startsolid |= sub.startsolid;
		tr->trace.allsolid = sub.allsolid;
		VectorAdd (sub.endpos, ltr->origin, tr->trace.endpos);

		/*Patch 317: the submodel WON, so its record is the live one --
		  but it is in model space.  If the seq did not move, the
		  submodel won through a path that taps nothing (terrain, or a
		  leaf type with no hook): say so rather than promoting whatever
		  was in there from some earlier trace. */
		if (bih_probe_seq == probeseq)
		{
			bih_probe_kind = 0;
			bih_probe_plane = -1;
			bih_probe_model = submod;
			VectorCopy(ltr->origin, bih_probe_modelorg);
		}
		else
			BIH_ProbeToWorld(submod, ltr);
	}
	else
	{
		tr->trace.startsolid |= sub.startsolid;
		tr->trace.allsolid &= sub.allsolid;
		BIH_ProbeRestore(&probesave);	//Patch 317: it lost; do not let it overwrite the winner
	}
}
//false: not a leaf
static inline qboolean BIH_TraceLeaf (struct bihtrace_s *fte_restrict tr, const struct bihnode_s *fte_restrict node, const struct bihbox_s *movesubbounds)
{
	switch(node->type)
	{	//leaf
#if defined(Q2BSPS) || defined(Q3BSPS)
	case BIH_BRUSH:
	case BIH_BRUSHPAIR:	//Patch 1748
		if (node->data.contents & tr->hitcontents)
		{
			q2cbrush_t *b = BIH_LEAFBRUSH(node);
			if (BIH_BoundsIntersect(b->absmins, b->absmaxs, movesubbounds->min, movesubbounds->max))
				BIH_ClipBoxToBrush (tr, b, NULL, 0);
		}
		return true;
#endif
#ifdef Q3BSPS
	case BIH_PATCHBRUSH:
		if (node->data.contents & tr->hitcontents)
		{
			q2cbrush_t *b = node->data.patchbrush;
			if (BIH_BoundsIntersect(b->absmins, b->absmaxs, movesubbounds->min, movesubbounds->max))
				BIH_ClipBoxToPatch (tr, b);
		}
		return true;
	case BIH_TRISOUP:
		/*if (node->data.contents & tr->hitcontents)
		{
			q3cmesh_t *cmesh = node->data.cmesh;
			if (BIH_BoundsIntersect(cmesh->absmins, cmesh->absmaxs, movesubbounds->min, movesubbounds->max))
				Mod_Trace_Trisoup_(cmesh->xyz_array, cmesh->indicies, cmesh->numincidies, trace_start, trace_end, trace_mins, trace_maxs, &trace_trace, &cmesh->surface->c);
		}*/
		return true;
#endif
	case BIH_TRIANGLE:
		if (node->data.contents & tr->hitcontents)
			BIH_ClipToTriangle(tr, &node->data);
		return true;
	case BIH_TRIANGLE_REWOUND:	//FTESurf Patch 1630
		if (node->data.contents & tr->hitcontents)
		{
			struct bihdata_s d = node->data;
			index_t rw[3];
			if (!bih_oldwind)
				BIH_RenderWinding(&d, rw);
			BIH_ClipToTriangle(tr, &d);
		}
		return true;
	case BIH_MODELSCALED:
	case BIH_MODEL:
		BIH_TraceModel(tr, node);
		return true;
	default:
		return false;
	}
}

/*FTESurf Patch 2834: the same tests and arithmetic in the same order, but a step to a node's only or last child goes round
the loop. It was a call for every node, each saving ten registers and copying the bounds, in the longest function here.*/
static void BIH_RecursiveTrace (struct bihtrace_s *fte_restrict tr, const struct bihnode_s *fte_restrict node, const struct bihbox_s *movesubbounds, const struct bihbox_s *nodebox)
{
	//if the tree were 1d, we wouldn't need to be so careful with the bounds, but if the trace is long then we want to avoid hitting all surfaces within that entire-map-encompassing move aabb
	struct bihbox_s move, bounds;	//this node's
	struct bihbox_s childmove, childbounds;
	float min[2], max[2], nearfrac, farfrac;
	unsigned int axis, child, i;
	int n;
	if (tr->solidends && tr->trace.startsolid)
		return;	//FTESurf Patch 2754: no leaf takes startsolid back
	if (BIH_TraceLeaf(tr, node, movesubbounds))
		return;
	move = *movesubbounds;
	bounds = *nodebox;
	for (;;)
	{
		if (node->type == BIH_GROUP)
		{
			n = node->group.numchildren;
			node += node->group.firstchild;
			for (; n > 1; n--, node++)
				BIH_RecursiveTrace(tr, node, &move, &bounds);
			if (n <= 0)
				return;
			goto next;
		}
#ifdef BIH_USEBIH
		axis = node->type-BIH_X;
		for (child = 0; child < 2; child++)
		{	//expand the bounds according to the player's size
			min[child] = node->bihnode.cmin[child] - tr->expand[axis];
			max[child] = node->bihnode.cmax[child] + tr->expand[axis];
		}
		if (!tr->totalmove[axis])
		{	//doesn't move with respect to this axis. don't allow infinities.
			//only recurse if we are actually within the child
			const qboolean second = min[1] <= tr->startpos[axis] && tr->startpos[axis] <= max[1];
			node += node->bihnode.firstchild;
			child = 0;
			if (min[0] <= tr->startpos[axis] && tr->startpos[axis] <= max[0])
			{
				if (second)
				{
					childbounds = bounds;
					childbounds.min[axis] = min[0];
					childbounds.max[axis] = max[0];
					BIH_RecursiveTrace(tr, node, &move, &childbounds);
					child = 1;
				}
			}
			else if (second)
				child = 1;
			else
				return;
			node += child;
			bounds.min[axis] = min[child];
			bounds.max[axis] = max[child];
			goto next;
		}
		else
		{
			// Both children inherit the same bounds on the other two axes. On a
			// moving axis, a miss on either inherited axis rejects both children.
			// Keep <= and >= to match the original inclusive overlap test.
			const unsigned int a1 = axis == 0 ? 1 : 0;
			const unsigned int a2 = axis == 2 ? 1 : 2;
			const qboolean neg = tr->negativedir[axis];	//trace goes from right to left so favour the right.
			if (!(move.min[a1] <= bounds.max[a1] && move.max[a1] >= bounds.min[a1] &&
				  move.min[a2] <= bounds.max[a2] && move.max[a2] >= bounds.min[a2]))
				return;
			node += node->bihnode.firstchild;
			for (i = 0; i < 2; i++)
			{
				child = neg ? 1-i : i;
				if (!(move.min[axis] <= max[child] && move.max[axis] >= min[child]))
					continue;
				nearfrac = ((neg ? max[child] : min[child]) - tr->startpos[axis])/tr->totalmove[axis];
				if (!(nearfrac <= tr->trace.truefraction))
					continue;
				if (node[child].type == BIH_TRIANGLE)
				{	//asks nothing of the bounds
					if (!(tr->solidends && tr->trace.startsolid) && (node[child].data.contents & tr->hitcontents))
						BIH_ClipToTriangle(tr, &node[child].data);
					continue;
				}
				farfrac = ((neg ? min[child] : max[child]) - tr->startpos[axis])/tr->totalmove[axis];
				if (i)
				{
					node += child;
					BIH_WalkClip(tr, &move, nearfrac, farfrac, &move);
					bounds.min[axis] = min[child];
					bounds.max[axis] = max[child];
					goto next;
				}
				BIH_WalkClip(tr, &move, nearfrac, farfrac, &childmove);
				childbounds = bounds;
				childbounds.min[axis] = min[child];
				childbounds.max[axis] = max[child];
				BIH_RecursiveTrace(tr, node+child, &childmove, &childbounds);
			}
			return;
		}
#endif
next:
		if (tr->solidends && tr->trace.startsolid)
			return;
		if (BIH_TraceLeaf(tr, node, &move))
			return;
	}
}

//tracebox-with-no-movement, can be a little faster.
#ifdef __GNUC__
__attribute__((noinline))
#endif
static void BIH_TestModel (struct bihtrace_s *fte_restrict tr, const struct bihnode_s *fte_restrict node)
{	//lame...
	trace_t sub;
	vec3_t start_l;
	vec3_t end_l;
	const struct bihtransform_s *ltr;
	model_t *submod = BIH_LeafModel(&node->data, node->type, &ltr);
#if defined(Q2BSPS) || defined(Q3BSPS)
	q2cbrush_t *brushes;
	unsigned int nb;
#endif
	if (!submod)
		return;	//Patch 2150
#if defined(Q2BSPS) || defined(Q3BSPS)
	if (bih_phybrushes && (nb = BIH_PropBrushes(ltr, &brushes)))
	{	//Patch 764: must agree with BIH_RecursiveTrace about what is solid
		unsigned int i;
		for (i = 0; i < nb && !tr->trace.allsolid; i++)
		{
			q2cbrush_t *b = &brushes[i];
			if (b->contents & tr->hitcontents)
				BIH_TestBoxInBrush (tr, b);
		}
		return;
	}
#endif

	if (!submod || submod->loadstate != MLS_LOADED || !submod->funcs.NativeTrace)
		return;	//nettest: a flushed/non-collidable static prop (model not loaded / no NativeTrace fn) — skip it instead of calling a NULL fn pointer. The sibling BIH_RecursiveTrace already guards loadstate; this Test variant didn't.
	VectorSubtract (tr->startpos, ltr->origin, start_l);
	VectorSubtract (tr->endpos, ltr->origin, end_l);
	submod->funcs.NativeTrace(submod, 0, NULLFRAMESTATE, ltr->axis, start_l, end_l, tr->size.min, tr->size.max, tr->shape==shape_iscapsule, tr->hitcontents, &sub);

	if (sub.truefraction < tr->trace.truefraction)
	{
		tr->trace.truefraction = sub.truefraction;
		tr->trace.fraction = sub.fraction;
		tr->trace.plane.dist = sub.plane.dist;
		VectorCopy(sub.plane.normal, tr->trace.plane.normal);
		tr->trace.surface = sub.surface;
		tr->trace.contents = sub.contents;
		tr->trace.startsolid |= sub.startsolid;
		tr->trace.allsolid = sub.allsolid;
		VectorAdd (sub.endpos, ltr->origin, tr->trace.endpos);
	}
	else
	{
		tr->trace.startsolid |= sub.startsolid;
		tr->trace.allsolid &= sub.allsolid;
	}
}
static void BIH_RecursiveTest (struct bihtrace_s *fte_restrict tr, const struct bihnode_s *fte_restrict node)
{	//FTESurf Patch 2834: the only or last child goes round the loop, as in BIH_RecursiveTrace
	//with BIH, its possible for a large child node to have a box larger than its sibling.
	int n;
	for (;;)
	{
		switch(node->type)
		{
#if defined(Q2BSPS) || defined(Q3BSPS)
		case BIH_BRUSH:
		case BIH_BRUSHPAIR:	//Patch 1748
			if (node->data.contents & tr->hitcontents)
			{
				q2cbrush_t *b = BIH_LEAFBRUSH(node);
//				if (BIH_BoundsIntersect(tr->bounds.min, tr->bounds.max, b->absmins, b->absmaxs))
					BIH_TestBoxInBrush (tr, b);
			}
			return;
#endif
#ifdef Q3BSPS
		case BIH_PATCHBRUSH:
			if (node->data.contents & tr->hitcontents)
			{
				q2cbrush_t *b = node->data.patchbrush;
//				if (BIH_BoundsIntersect(tr->bounds.min, tr->bounds.max, b->absmins, b->absmaxs))
					BIH_TestBoxInPatch (tr, b);
			}
			return;
		case BIH_TRISOUP:
			/*if (node->data.contents & tr->hitcontents)
//				if (BIH_BoundsIntersect(cmesh->absmins, cmesh->absmaxs, tr->bounds.min, tr->bounds.max))
				{
					q3cmesh_t *cmesh = node->data.cmesh;
					Mod_Trace_Trisoup_(cmesh->xyz_array, cmesh->indicies, cmesh->numincidies, trace_start, trace_end, trace_mins, trace_maxs, &trace_trace, &cmesh->surface->c);
				}*/
			return;
#endif
		case BIH_TRIANGLE:
			if (node->data.contents & tr->hitcontents)
				BIH_TestToTriangle(tr, &node->data);
			return;
		case BIH_TRIANGLE_REWOUND:	//FTESurf Patch 1630
			if (node->data.contents & tr->hitcontents)
			{
				struct bihdata_s d = node->data;
				index_t rw[3];
				if (!bih_oldwind)
					BIH_RenderWinding(&d, rw);
				BIH_TestToTriangle(tr, &d);
			}
			return;
		case BIH_MODELSCALED:	//Patch 2150
		case BIH_MODEL:
			BIH_TestModel(tr, node);
			return;
		case BIH_GROUP:
			n = node->group.numchildren;
			node += node->group.firstchild;
			for (; n > 1; n--, node++)
			{
				BIH_RecursiveTest(tr, node);
				if (tr->trace.allsolid)
					return;
			}
			if (n <= 0)
				return;
			continue;
#ifdef BIH_USEBIH
		case BIH_X:
		case BIH_Y:
		case BIH_Z:
			{	//node (x y or z)
				const int axis = node->type - BIH_X;
				const float at = tr->startpos[axis], expand = tr->expand[axis];	//expand the bounds according to the player's size
				//the point can potentially be within both children, or neither.
				//it doesn't really matter which order we walk the tree, just be sure to do it efficiently.
				const qboolean first = node->bihnode.cmin[0] - expand <= at && at <= node->bihnode.cmax[0] + expand;
				const qboolean second = node->bihnode.cmin[1] - expand <= at && at <= node->bihnode.cmax[1] + expand;
				node += node->bihnode.firstchild;
				if (first && second)
				{
					BIH_RecursiveTest(tr, node);
					if (tr->trace.allsolid)
						return;
				}
				else if (!first && !second)
					return;
				if (second)
					node++;
			}
			continue;
#endif
		}
	}
}
/*FTESurf Patch 1266: exact reuse of a trace asked again. The key is every input BIH_TraceUncached reads; the
  trees it walks, the props nested in them and their load state change only through BIH_Build, Mod_ModelLoaded
  or Mod_PurgeModel, which bump bih_collisionepoch (a zero-length test skips a prop still loading, and BIH_Build
  runs before the load is marked done). A hit does not write the probe record, so the cache stands aside while
  anything reads it (pm_dispprobe, or a holder of bih_probe_readers such as pm_dettest). Main thread only.*/
extern cvar_t bih_tracecache, pm_dispprobe;
static int bih_collisionepoch = 1;
int BIH_CollisionEpoch(void) { return *(volatile int *)&bih_collisionepoch; }	//FTESurf Patch 1720: cl_pred.c's memo key
int bih_probe_readers;
void BIH_CollisionChanged(void)
{
	FTE_Atomic32_Inc(&bih_collisionepoch);
}
struct bihtracekey_s
{
	const void *model, *nodes;
	unsigned int epoch, contents, flags;
	int forcehullnum, bevels, rotated;
	float v[12+9+6];	//start end mins maxs, axis, then the model's bounds (worldsize; set after BIH_Build by some loaders)
};
#define BIH_TRACECACHE	256	//~60 KB: a frame and a half of prediction's traces; 2048 (~490 KB) measured no gain
static struct
{
	struct bihtracekey_s key;
	trace_t trace;
	qboolean hit, valid;
} bih_tracecache_e[BIH_TRACECACHE];
static unsigned int bih_tc_hits, bih_tc_misses, bih_tc_bad, bih_tc_tested;
//bih_tracecache 2: every named field, bitwise (struct padding is not part of the answer)
#define BIH_SAME(f) (!memcmp(&a->f, &b->f, sizeof(a->f)))
static qboolean BIH_TraceSame(const trace_t *a, const trace_t *b)
{
	return BIH_SAME(allsolid) && BIH_SAME(startsolid) && BIH_SAME(fraction) && BIH_SAME(endpos) &&
		BIH_SAME(plane.normal) && BIH_SAME(plane.dist) && BIH_SAME(plane.type) && BIH_SAME(plane.signbits) &&
		BIH_SAME(surface) && BIH_SAME(contents) && BIH_SAME(ent) && BIH_SAME(entnum) && BIH_SAME(inopen) &&
		BIH_SAME(inwater) && BIH_SAME(truefraction) && BIH_SAME(brush_id) && BIH_SAME(brush_face) &&
		BIH_SAME(surface_id) && BIH_SAME(triangle_id) && BIH_SAME(bone_id);
}
#undef BIH_SAME
void BIH_TraceStats_f(void)
{
	Con_Printf("bih_tracecache %i: %u reused, %u computed, %u reused answers re-traced, %u differed\n",
		bih_tracecache.ival, bih_tc_hits, bih_tc_misses, bih_tc_tested, bih_tc_bad);
	bih_tc_hits = bih_tc_misses = bih_tc_tested = bih_tc_bad = 0;
}
static qboolean BIH_TraceUncached(model_t *model, int forcehullnum, const framestate_t *framestate, const vec3_t axis[3], const vec3_t start, const vec3_t end, const vec3_t mins, const vec3_t maxs, qboolean capsule, unsigned int contents, trace_t *out_trace);
static qboolean BIH_Trace(model_t *model, int forcehullnum, const framestate_t *framestate, const vec3_t axis[3], const vec3_t start, const vec3_t end, const vec3_t mins, const vec3_t maxs, qboolean capsule, unsigned int contents, trace_t *out_trace)
{
	struct bihtracekey_s key;
	model_t *m;	//as BIH_TraceUncached resolves it
	if (bih_vphysmdl && bih_vphys && model && model->type == mod_alias && model->vphysalt && !VectorEquals(mins, maxs))
		m = model->vphysalt;	//Patch 1812: a model's pieces before Patch 888's twin (which has none)
	else
	{
		m = (bih_phyfix && model && model->phyfixed) ? model->phyfixed : model;
		if (bih_vphys && m && m->vphysalt && !VectorEquals(mins, maxs) && m->type != mod_alias)
			m = m->vphysalt;	//Patch 1713: likewise
	}
	unsigned int h, i, p[6];
	qboolean hit;

	if (!bih_tracecache.ival || pm_dispprobe.ival || bih_probe_readers || !m || !m->cnodes || m->terrain || !Sys_IsMainThread())
		return BIH_TraceUncached(model, forcehullnum, framestate, axis, start, end, mins, maxs, capsule, contents, out_trace);
	memset(&key, 0, sizeof(key));
	key.epoch = *(volatile int*)&bih_collisionepoch;
	key.model = m;
	key.nodes = m->cnodes;
	key.contents = contents;
	key.forcehullnum = forcehullnum;
	key.flags = (capsule?1u:0u) | (axis?2u:0u) | (bih_sourceclip?4u:0u) | (bih_phybrushes?8u:0u) | (bih_phyfix?16u:0u) | (bih_oldwind?64u:0u) | (bih_vphys?128u:0u) | (bih_oldbevel?256u:0u) | (bih_vphysmdl?512u:0u) | (bih_oldscale?2048u:0u) | (bih_solidends?4096u:0u) | (bih_turnback?8192u:0u) | (bih_exact?16384u:0u);
	key.bevels = pm_trisoup_bevels.ival;
	key.rotated = pm_rotatedboxhulls.ival;
	VectorCopy(start, key.v+0);
	VectorCopy(end, key.v+3);
	VectorCopy(mins, key.v+6);
	VectorCopy(maxs, key.v+9);
	if (axis)
	{
		VectorCopy(axis[0], key.v+12);
		VectorCopy(axis[1], key.v+15);
		VectorCopy(axis[2], key.v+18);
	}
	VectorCopy(m->mins, key.v+21);
	VectorCopy(m->maxs, key.v+24);
	// The hash only chooses a slot. Model identity and endpoint bits vary across rays;
	// the whole-key comparison below still decides whether the stored trace is valid.
	memcpy(p, key.v, sizeof(p));
	h = (unsigned int)((uintptr_t)m >> 4) ^ (p[0]*2246822519u + p[3]*3266489917u)
		^ (p[1]*668265263u + p[4]*374761393u) ^ (p[2]*2654435761u + p[5]*1597334677u);
	h ^= h >> 16;
	h *= 2246822519u;
	i = (h ^ (h >> 15)) & (BIH_TRACECACHE-1);
	if (bih_tracecache_e[i].valid && !memcmp(&bih_tracecache_e[i].key, &key, sizeof(key)))
	{
		*out_trace = bih_tracecache_e[i].trace;	//copied out first: the verifying trace below can nest into a prop
		hit = bih_tracecache_e[i].hit;			//whose own miss overwrites this slot
		bih_tc_hits++;
		if (bih_tracecache.ival >= 2)
		{	//verify: what a fresh trace says
			trace_t fresh;
			qboolean freshhit = BIH_TraceUncached(model, forcehullnum, framestate, axis, start, end, mins, maxs, capsule, contents, &fresh);
			bih_tc_tested++;
			if (freshhit != hit || !BIH_TraceSame(&fresh, out_trace))
			{
				bih_tc_bad++;
				if (bih_tc_bad <= 8)
					Con_Printf(CON_WARNING "bih_tracecache: reused trace differs (frac %.9g/%.9g, normal %g %g %g / %g %g %g)\n",
						out_trace->fraction, fresh.fraction, out_trace->plane.normal[0], out_trace->plane.normal[1],
						out_trace->plane.normal[2], fresh.plane.normal[0], fresh.plane.normal[1], fresh.plane.normal[2]);
			}
			if (!(bih_tc_tested % 20000))
				Con_Printf("bih_tracecache: %u reused, %u computed, %u reused answers re-traced, %u differed\n",
					bih_tc_hits, bih_tc_misses, bih_tc_tested, bih_tc_bad);
		}
		return hit;
	}
	bih_tc_misses++;
	hit = BIH_TraceUncached(model, forcehullnum, framestate, axis, start, end, mins, maxs, capsule, contents, out_trace);
	if (key.epoch != (unsigned int)*(volatile int*)&bih_collisionepoch || m->cnodes != key.nodes)
		return hit;	//a load it waited on, or a tree swapped under it
	bih_tracecache_e[i].key = key;
	bih_tracecache_e[i].trace = *out_trace;
	bih_tracecache_e[i].hit = hit;
	bih_tracecache_e[i].valid = true;
	return hit;
}
static qboolean BIH_TraceUncached(model_t *model, int forcehullnum, const framestate_t *framestate, const vec3_t axis[3], const vec3_t start, const vec3_t end, const vec3_t mins, const vec3_t maxs, qboolean capsule, unsigned int contents, trace_t *out_trace)
{
	int		i;
	vec3_t point;
	struct bihtrace_s tr;

	if (bih_vphysmdl && bih_vphys && model->type == mod_alias && model->vphysalt && !VectorEquals(mins, maxs))
		;	//Patch 1812: a model's vphysalt (below) before Patch 888's twin, which has none
	else if (bih_phyfix && model->phyfixed)
		model = model->phyfixed;	//Patch 888
	/* Patch 1713: some brush entities have a second shape (vphysalt), which the hl2 plugin builds (mod_vbsp.c,
	   VBSP_VPhysAlt).  A box meets that one, a line or a point the brushes. */
	if (bih_vphys && model->vphysalt && !VectorEquals(mins, maxs) && (model->type != mod_alias || bih_vphysmdl))
	{	//Patch 1812: a prop model's (its .phy pieces as brushes) only from movement number 17
		model = model->vphysalt;
	}

	if (axis)
	{	//rotate everything
		VectorSet(tr.startpos, DotProduct(start, axis[0]), DotProduct(start, axis[1]), DotProduct(start, axis[2]));
		VectorSet(tr.endpos,   DotProduct(end,   axis[0]), DotProduct(end,   axis[1]), DotProduct(end,   axis[2]));
		VectorSet(tr.up, axis[0][2], -axis[1][2], axis[2][2]);
		/*FTESurf Patch 320.  The positions just moved into model space; the box did
		  not and cannot.  Record the world axes IN MODEL SPACE -- the transform above
		  is p_model[i] = dot(p_world, axis[i]), so world axis j lands on the j'th
		  COLUMN of that matrix -- and let boxdist do an oriented-box support instead
		  of an axis-aligned one. */
		tr.boxrotated = pm_rotatedboxhulls.ival?true:false;
		tr.turnback = tr.boxrotated && bih_turnback;
		VectorSet(tr.boxaxis[0], axis[0][0], axis[1][0], axis[2][0]);
		VectorSet(tr.boxaxis[1], axis[0][1], axis[1][1], axis[2][1]);
		VectorSet(tr.boxaxis[2], axis[0][2], axis[1][2], axis[2][2]);
	}
	else
	{	//axial bboxes. woo.
		VectorCopy(start, tr.startpos);
		VectorCopy(end, tr.endpos);
		VectorSet(tr.up, 0, 0, 1);
		tr.boxrotated = tr.turnback = false;
		VectorSet(tr.boxaxis[0], 1, 0, 0);
		VectorSet(tr.boxaxis[1], 0, 1, 0);
		VectorSet(tr.boxaxis[2], 0, 0, 1);
	}


	// fill in a default trace
	memset (&tr.trace, 0, sizeof(tr.trace));
	tr.solidends = bih_solidends && !bih_probe_readers && !pm_dispprobe.ival;	//Patch 2754 (the probe record is of the whole walk)
#ifdef TERRAIN
	if (model && model->terrain)
		tr.solidends = false;	//its heightmap hit is compared with the whole walk's fraction
#endif
	tr.trace.fraction = tr.trace.truefraction = 1;
	tr.trace.surface = &(nullsurface.c);
	tr.ramporder = NULL;
	tr.clipbrushes = NULL;

	if (model)	// map is loaded...
	{
		tr.hitcontents = contents;
		VectorCopy (mins, tr.size.min);
		VectorCopy (maxs, tr.size.max);

#if defined(Q2BSPS) || defined(Q3BSPS)
		if (bih_exact)
			tr.clipbrushes = model->clipbrushes;
		if (bih_sourceclip && !tr.boxrotated)
			BoxSweep_Prepare(&tr.way, tr.startpos, tr.endpos, mins, maxs);	//it goes to the middle of the box by itself
#endif
		if (1)	//center the point of the trace in the middle...
		{
			VectorAdd(tr.size.max, tr.size.min, point);
			VectorScale(point, 0.5, point);

			if (tr.boxrotated)
			{	/*FTESurf Patch 320: the offset from the origin to the box centre is a
				  WORLD-space vector (0,0,31 for a standing player), and startpos is
				  already in model space -- so it has to make the same trip. Yaw-only
				  props happen to leave (0,0,z) alone, which is why this was invisible;
				  a pitched or rolled prop would have moved the player bodily. */
				vec3_t pm;
				VectorSet(pm, DotProduct(point, axis[0]), DotProduct(point, axis[1]), DotProduct(point, axis[2]));
				VectorAdd(tr.startpos, pm, tr.startpos);
				VectorAdd(tr.endpos, pm, tr.endpos);
#if defined(Q2BSPS) || defined(Q3BSPS)
				if (bih_sourceclip)
					BoxSweep_Prepare(&tr.way, tr.startpos, tr.endpos, vec3_origin, vec3_origin);	//BIH_TurnedSide has the size
#endif
			}
			else
			{
				VectorAdd(tr.startpos, point, tr.startpos);
				VectorAdd(tr.endpos, point, tr.endpos);
			}
			VectorSubtract(tr.size.min, point, tr.size.min);
			VectorSubtract(tr.size.max, point, tr.size.max);
		}



		// build a bounding box of the entire move (for patches)
		ClearBounds (tr.bounds.min, tr.bounds.max);

		//determine the type of trace that we're going to use, and the max extents
		if (tr.size.min[0] == 0 && tr.size.min[1] == 0 && tr.size.min[2] == 0 && tr.size.max[0] == 0 && tr.size.max[1] == 0 && tr.size.max[2] == 0)
		{
			tr.shape = shape_ispoint;
			VectorSet (tr.expand, 1/32.0, 1/32.0, 1/32.0);
			//acedemic
			AddPointToBounds (tr.startpos, tr.bounds.min, tr.bounds.max);
			AddPointToBounds (tr.endpos, tr.bounds.min, tr.bounds.max);
		}
		else if (capsule)
		{
			float ext;
			tr.shape = shape_iscapsule;
			//determine the capsule sizes
			tr.capsulesize[0] = ((tr.size.max[0]-tr.size.min[0]) + (tr.size.max[1]-tr.size.min[1]))/4.0;
			tr.capsulesize[1] = tr.size.max[2];
			tr.capsulesize[2] = tr.size.min[2];
			//make sure the mins_z/maxs_z isn't screwed.
	//		if (tr.capsulesize[1]-tr.capsulesize[2] < tr.capsulesize[0])
	//			tr.capsulesize[1] = tr.capsulesize[0]+tr.capsulesize[2];
			ext = (tr.capsulesize[1] > -tr.capsulesize[2])?tr.capsulesize[1]:-tr.capsulesize[2];
			tr.capsulesize[1] -= tr.capsulesize[0];
			tr.capsulesize[2] += tr.capsulesize[0];
			tr.expand[0] = ext+1;
			tr.expand[1] = ext+1;
			tr.expand[2] = ext+1;

			//determine the total range
			VectorSubtract (tr.startpos, tr.expand, point);
			AddPointToBounds (point, tr.bounds.min, tr.bounds.max);
			VectorAdd (tr.startpos, tr.expand, point);
			AddPointToBounds (point, tr.bounds.min, tr.bounds.max);
			VectorSubtract (tr.endpos, tr.expand, point);
			AddPointToBounds (point, tr.bounds.min, tr.bounds.max);
			VectorAdd (tr.endpos, tr.expand, point);
			AddPointToBounds (point, tr.bounds.min, tr.bounds.max);
		}
		else
		{
			/*FTESurf Patch 320: bounds must cover the box as it really sits. Rotated,
			  its model-space AABB half-extent along axis i is sum_j(extent_j *
			  |boxaxis[j][i]|) -- up to sqrt(2) larger than the unrotated one at 45
			  degrees. These bounds only ever CULL, so too small is a missed collision
			  and too large is just wasted work; this is the exact enclosing box, and
			  it collapses to size.min/max when boxaxis is identity. */
			vec3_t bmin, bmax;
			if (tr.boxrotated)
			{
				int a;
				for (a = 0; a < 3; a++)
				{
					bmax[a] = tr.size.max[0]*fabs(tr.boxaxis[0][a])
							+ tr.size.max[1]*fabs(tr.boxaxis[1][a])
							+ tr.size.max[2]*fabs(tr.boxaxis[2][a]);
					bmin[a] = -bmax[a];
				}
			}
			else
			{
				VectorCopy(tr.size.min, bmin);
				VectorCopy(tr.size.max, bmax);
			}

			VectorAdd (tr.startpos, bmin, point);
			AddPointToBounds (point, tr.bounds.min, tr.bounds.max);
			VectorAdd (tr.startpos, bmax, point);
			AddPointToBounds (point, tr.bounds.min, tr.bounds.max);
			VectorAdd (tr.endpos, bmin, point);
			AddPointToBounds (point, tr.bounds.min, tr.bounds.max);
			VectorAdd (tr.endpos, bmax, point);
			AddPointToBounds (point, tr.bounds.min, tr.bounds.max);

			tr.shape = shape_isbox;
			tr.expand[0] = ((-bmin[0] > bmax[0]) ? -bmin[0] : bmax[0])+1;
			tr.expand[1] = ((-bmin[1] > bmax[1]) ? -bmin[1] : bmax[1])+1;
			tr.expand[2] = ((-bmin[2] > bmax[2]) ? -bmin[2] : bmax[2])+1;
		}

		tr.bounds.min[0] -= 1.0;
		tr.bounds.min[1] -= 1.0;
		tr.bounds.min[2] -= 1.0;
		tr.bounds.max[0] += 1.0;
		tr.bounds.max[1] += 1.0;
		tr.bounds.max[2] += 1.0;


		for (i = 0; i < 3; i++)
			tr.negativedir[i] = (tr.endpos[i] - tr.startpos[i]) < 0;
		VectorSubtract(tr.endpos, tr.startpos, tr.totalmove);
		if (tr.startpos[0] == tr.endpos[0] && tr.startpos[1] == tr.endpos[1] && tr.startpos[2] == tr.endpos[2])
		{
			BIH_RecursiveTest(&tr, model->cnodes);
			if (BIH_SCALEDTREE(model) && !tr.trace.allsolid)
				BIH_RecursiveTest(&tr, model->scaledtree->cnodes);	//Patch 2150
		}
		else
		{
			struct bihbox_s worldsize;
			VectorCopy(model->mins, worldsize.min);
			VectorCopy(model->maxs, worldsize.max);
			BIH_RecursiveTrace(&tr, model->cnodes, &tr.bounds, &worldsize);
			if (BIH_SCALEDTREE(model))
			{	//Patch 2150: after the model's own tree, so a tie keeps what that tree found
				VectorCopy(model->scaledtree->mins, worldsize.min);
				VectorCopy(model->scaledtree->maxs, worldsize.max);
				BIH_RecursiveTrace(&tr, model->scaledtree->cnodes, &tr.bounds, &worldsize);
			}
		}

		if (tr.trace.fraction<0)
			tr.trace.fraction=0;
	}

	*out_trace = tr.trace;
#ifdef TERRAIN
	if (model->terrain)
	{	//terrain is weird.
		trace_t hmt;
		Heightmap_Trace(model, forcehullnum, framestate, NULL, tr.startpos, tr.endpos, mins, maxs, capsule, contents, &hmt);
		if (hmt.fraction < out_trace->fraction)
			*out_trace = hmt;
	}
#endif

	if (out_trace->fraction == 1)
	{
		VectorCopy (end, out_trace->endpos);
	}
	else
	{
		VectorInterpolate(start, out_trace->fraction, end, out_trace->endpos);	//too lazy to compute the endpos for each impact
		if (axis)
		{
			vec3_t iaxis[3];
			vec3_t norm;
			Matrix3x3_RM_Invert_Simple((const void *)axis, iaxis);
			VectorCopy(out_trace->plane.normal, norm);
			out_trace->plane.normal[0] = DotProduct(norm, iaxis[0]);
			out_trace->plane.normal[1] = DotProduct(norm, iaxis[1]);
			out_trace->plane.normal[2] = DotProduct(norm, iaxis[2]);

			/*just interpolate it, its easier than inverse matrix rotations*/
			VectorInterpolate(start, out_trace->fraction, end, out_trace->endpos);
		}
	}
	return out_trace->fraction != 1;
}

//simplest form. no movement, no size.
unsigned int BIH_TestContents (const struct bihnode_s *fte_restrict node, const vec3_t p)
{
restart:
	switch(node->type)
	{	//leaf
#if defined(Q2BSPS) || defined(Q3BSPS)
	case BIH_BRUSH:
	case BIH_BRUSHPAIR:	//Patch 1748
		{
			q2cbrush_t *b = BIH_LEAFBRUSH(node);
			q2cbrushside_t *brushside = b->brushside;
			size_t j;
			if (!BIH_BoundsIntersect(p, p, b->absmins, b->absmaxs))
				return 0;

			for ( j = 0; j < b->numsides; j++, brushside++ )
			{
				if ( PlaneDiff (p, brushside->plane) > 0 )
					return 0;
			}
			return b->contents;	//inside all planes
		}
#endif
#ifdef Q3BSPS
	case BIH_PATCHBRUSH:
		{	//patches have no contents...
			return 0;
		}
	case BIH_TRISOUP:
		{
			//trisoup has no contents... depending upon epsilons would be crazy.
			return 0;
		}
#endif
	case BIH_TRIANGLE:
	case BIH_TRIANGLE_REWOUND:	//FTESurf Patch 1630
		return 0;
	case BIH_MODELSCALED:	//Patch 2150
	case BIH_MODEL:
		{
			vec3_t pos;
			const struct bihtransform_s *ltr;
			model_t *submod = BIH_LeafModel(&node->data, node->type, &ltr);
			if (!submod)
				return 0;	//Patch 2150
			VectorSubtract (p, ltr->origin, pos);
			return submod->funcs.PointContents(submod, ltr->axis, pos);
		}
	case BIH_GROUP:
		{
			int i;
			unsigned int contents = 0;
			for (i = 0; i < node->group.numchildren; i++)
				contents |= BIH_TestContents(node+node->group.firstchild+i, p);
			return contents;
		}
#ifdef BIH_USEBIH
	case BIH_X:
	case BIH_Y:
	case BIH_Z:
		{	//node (x y or z)
			unsigned int axis = node->type - BIH_X;

			//the point can potentially be within both children, or neither.
			//it doesn't really matter which order we walk the tree, just be sure to do it efficiently.
			if (node->bihnode.cmin[0] <= p[axis] && p[axis] <= node->bihnode.cmax[0])
			{
				if (node->bihnode.cmin[1] <= p[axis] && p[axis] <= node->bihnode.cmax[1])
				{	//need to walk both
					return
						BIH_TestContents(node+node->bihnode.firstchild+0, p) |
						BIH_TestContents(node+node->bihnode.firstchild+1, p);
				}
				//only need the left side.
				node = node+node->bihnode.firstchild+0;
				goto restart;
			}
			else
			{
				if (node->bihnode.cmin[1] <= p[axis] && p[axis] <= node->bihnode.cmax[1])
					;
				else
					return 0;	//walk neither.
				//only need to walk the right
				node = node+node->bihnode.firstchild+1;
				goto restart;

			}
		}
#endif
#ifdef BIH_USEBVH
	case BVH_X:
	case BVH_Y:
	case BVH_Z:
		{	//node (x y or z)
			unsigned int contents;
			unsigned int axis = node->type - BVH_X;

			//the point can potentially be within both children, or neither.
			//it doesn't really matter which order we walk the tree, just be sure to do it efficiently.
			if (node->bvhnode.min[axis] <= p[axis] && p[axis] <= node->bvhnode.cmax)
				contents = BIH_TestContents(node+node->bvhnode.firstchild+0, p);
			else
				contents = 0;

			if (node->bvhnode.cmin <= p[axis] && p[axis] <= node->bvhnode.max[axis])
				contents |= BIH_TestContents(node+node->bvhnode.firstchild+1, p);
			return contents;
		}
#endif
	}
	FTE_UNREACHABLE;
	return 0;
}
static unsigned int BIH_PointContents(struct model_s *mod, const vec3_t axis[3], const vec3_t p)
{
	unsigned int contents;
	vec3_t n;
	if (bih_phyfix && mod->phyfixed)
		mod = mod->phyfixed;	//Patch 888
	if (axis)
	{
		VectorSet(n, DotProduct(p, axis[0]), DotProduct(p, axis[1]), DotProduct(p, axis[2]));
		p = n;
	}
	contents = BIH_TestContents (mod->cnodes, p);
	if (BIH_SCALEDTREE(mod))
		contents |= BIH_TestContents (mod->scaledtree->cnodes, p);	//Patch 2150
#ifdef TERRAIN
	if (mod->terrain)
		contents |= Heightmap_PointContents(mod, NULL, p);
#endif
	return contents;
}

static unsigned int BIH_NativeContents(struct model_s *mod, int hulloverride, const framestate_t *framestate, const vec3_t axis[3], const vec3_t p, const vec3_t mins, const vec3_t maxs)
{	//we don't support boxcontents... sorry.
	unsigned int contents;
	vec3_t n;
	if (bih_phyfix && mod->phyfixed)
		mod = mod->phyfixed;	//Patch 888
	if (axis)
	{
		VectorSet(n, DotProduct(p, axis[0]), DotProduct(p, axis[1]), DotProduct(p, axis[2]));
		p = n;
	}
	contents = BIH_TestContents (mod->cnodes, p);
	if (BIH_SCALEDTREE(mod))
		contents |= BIH_TestContents (mod->scaledtree->cnodes, p);	//Patch 2150
#ifdef TERRAIN
	if (mod->terrain)
		contents |= Heightmap_PointContents(mod, NULL, p);
#endif
	return contents;
}









#if defined(BIH_USEBIH) || defined(BIH_USEBVH)
/*
  ftesurf Patch 323: THE COLLISION TREE'S SHAPE IS NO LONGER A PROPERTY OF THE
  LIBC THAT BUILT THE BINARY.  Read the Patch 322 history below before touching
  any of this -- it is the record of a fix that looked obvious, was measured,
  and was reverted.

  THE MECHANISM, unchanged from 322.  These three comparators fed `qsort`, and
  they returned `am > bm` -- 0 or 1, NEVER NEGATIVE -- which does not satisfy
  qsort's contract; on top of that qsort is not required to be STABLE, and they
  return 0 for equal keys.  Either fault alone leaves equal-key leaf order
  implementation-defined, so the tree's shape followed the sort algorithm rather
  than the map.  The trace then tie-breaks with `enterfrac <= truefraction` at
  three sites (:271, :820, :1047) -- among surfaces hit at the SAME fraction the
  last one visited wins -- and which is last follows the shape.  Ties are not
  exotic here: coplanar brush faces and abutting .phy hulls are most of a surf
  ramp.

  THE FIX IS A STABLE SORT, NOT A SIGN, and the distinction is the whole patch.
  `BIH_SortLeafs` below is an in-tree bottom-up merge sort that takes the LEFT
  run whenever the comparator does not say "greater".  Stability is what makes
  the output a pure function of (input array, comparator): equal keys keep their
  input order, which is the map file's order, which is the same on every
  machine.  That is a TOTAL order without needing a unique key -- and a unique
  key was not available anyway, because the obvious one is the leaf's index and
  `struct bihleaf_s` CROSSES THE PLUGIN ABI (plugins/cod/codbsp.c and the hl2
  VBSP loader both fill leaf arrays and call `modfuncs->BIH_Build`), so widening
  it would be a layout break between two binaries that ship separately and can
  reach a player independently.  A pointer tie-break is worse: addresses are not
  portable and not even stable run to run.

  The comparators are now proper 3-way as well.  That is not what buys the
  determinism -- the stable merge does -- but a 0/1 comparator is a loaded gun
  for the next person who hands one to qsort.  NaN deliberately falls through
  both tests to 0, so a degenerate bound keeps input order instead of making the
  comparator inconsistent with itself.

  COST, and why it is the cheapest available: one scratch array of numleafs
  entries for the duration of the build, and the same O(n log n).  It is
  allocated once in BIH_Build and threaded down, so the recursion does not
  allocate per node.  surf_affliction's map load measured 6014ms before and
  6054ms after on the Pi (one sample each, i.e. indistinguishable).

  MEASURED, `pm_dettest` trace hash, both architectures, fully matched arms:

                              bhop_eazy           surf_affliction
    Windows x86-64, before    dd79174b95e2e3f8    04952f47d2caa12b
    Windows x86-64, after     f7958b04dbcd1008    04952f47d2caa12b
    Pi aarch64, before        f7958b04dbcd1008    04952f47d2caa12b
    Pi aarch64, after         f7958b04dbcd1008    04952f47d2caa12b

  Read the second column first, because it is the one that stops this being
  over-claimed: on surf_affliction NOTHING MOVED AT ALL, on either machine.
  Size is not the discriminator -- surf_affliction is one of the heaviest maps
  in the library and it has no tie the two sorts resolved differently.  What
  discriminates is tie geometry, and bhop_eazy has it.

  THE PI DID NOT MOVE ON EITHER MAP, and that is the result that matters to
  players: every standing record was set on the Pi's lobbies, and the server's
  collision is bit-identical before and after.  It is not luck -- the Pi runs
  glibc 2.36, whose qsort is `msort_with_tmp`, a MERGE sort, so the order it was
  already producing IS the stable order.  The entire physics change lands on the
  Windows CLIENT, which was the side quietly disagreeing with the server it
  predicts for; so this is a prediction fix as much as a determinism one.

  And note what that implies about NOT patching: glibc 2.37 replaced qsort with
  an in-place introsort, which is not stable.  Left alone, a routine `apt
  upgrade` on the Pi would have silently changed which surface wins a tie on
  every map in the library, with no code change and nothing to point at.

  ---------------------------------------------------------------------------
  ftesurf Patch 322 (plan experiment E4), KEPT AS HISTORY: the obvious fix was
  tried, measured, and reverted.  Writing `return (am > bm) - (am < bm);` and
  nothing else:

    x86-64/msvcrt  the trace hash MOVED (3486c2f3 -> 26640d5b), i.e. it really
                   does change which surface wins ties, i.e. it changes physics
                   and would invalidate standing records on tie geometry.
    aarch64/glibc  the trace hash did NOT move at all.  glibc's merge sort
                   already produced the corrected order; msvcrt's quicksort did
                   not.  So the bug's effect is libc-specific, and the fix's
                   effect is too.
    together       the two STILL disagreed afterwards, with identical source,
                   identical plugin and contraction off.

  That is why a sign alone was rejected: it bought no determinism and cost a
  physics change, the worst available trade.  What E4 did establish is that with
  -ffp-contract=off on aarch64 the MOVER is bit-identical across the two
  architectures over 2048 ticks (b4d8e3a39a1fcdb8) and libm agrees too, so this
  sort was the whole residual.  See ENGINE_PATCHES.md patches 322 and 323, and
  cfg/testrun/p322det.cfg, which is the falsifier for both.
*/
/*
ftesurf Patch 323: a stable bottom-up merge sort, replacing qsort.

`<= 0 takes the left run` is the stability, and stability is the whole point:
equal-key leaves come out in the order they went in, which is the order the map
file gave them, which is the same on every machine.  No libc is consulted.

Bottom-up rather than recursive so there is one scratch buffer for the whole
build and no per-node allocation; `scratch` must hold `numleafs` entries and is
owned by BIH_Build.

FTESurf Patch 2720: the same merges on eight-byte keys, then the leaves are moved once.  Moving whole leaves (over 60 bytes)
at every level of every node's sort was most of a big map's build.  A merge takes the left run unless its key is greater,
which is what `cmp <= 0` said, NaN included, so the order is the same one.
*/
struct bihkey_s
{
	float v;	//twice the box's middle on the axis
	unsigned int idx;
};
static void BIH_SortLeafs (struct bihleaf_s *leafs, size_t numleafs, struct bihleaf_s *scratch, struct bihkey_s *keys, int axis)
{
	struct bihkey_s *in = keys, *out = keys+numleafs, *t;
	size_t width, i;
	for (i = 0; i < numleafs; i++)
	{
		in[i].v = leafs[i].maxs[axis]+leafs[i].mins[axis];
		in[i].idx = i;
	}
	for (width = 1; width < numleafs; width *= 2)
	{
		for (i = 0; i < numleafs; i += width*2)
		{
			size_t l = i, lend = i+width, r = i+width, rend = i+width*2, o = i;
			if (lend > numleafs) lend = numleafs;
			if (r    > numleafs) r    = numleafs;
			if (rend > numleafs) rend = numleafs;
			while (l < lend && r < rend)
			{
				unsigned int right = in[l].v > in[r].v;
				out[o++] = in[right ? r : l];
				r += right;
				l += !right;
			}
			while (l < lend)
				out[o++] = in[l++];
			while (r < rend)
				out[o++] = in[r++];
		}
		t = in;
		in = out;
		out = t;
	}
	for (i = 0; i < numleafs; i++)
		scratch[i] = leafs[in[i].idx];
	memcpy(leafs, scratch, numleafs*sizeof(*leafs));
}
#endif
#ifdef BIH_USEBIH
//The two halves of a big node's build, either side of its children's (Patch 2720: apart, for BIH_BuildParallel).
//First: which axis splits it, and its leaves in order along that.
static void BIH_SplitNode (struct bihnode_s *node, struct bihleaf_s *leafs, size_t numleafs, struct bihleaf_s *scratch, struct bihkey_s *keys)
{
	struct bihbox_s bounds;
	size_t i, j;
	VectorCopy(leafs[0].mins, bounds.min);
	VectorCopy(leafs[0].maxs, bounds.max);
	for (i = 1; i < numleafs; i++)
	{
		for(j = 0; j < 3; j++)
		{
			if (bounds.min[j] > leafs[i].mins[j])
				bounds.min[j] = leafs[i].mins[j];
			if (bounds.max[j] < leafs[i].maxs[j])
				bounds.max[j] = leafs[i].maxs[j];
		}
	}
#if 1
	{	//balanced by counts
		vec3_t mid;
		int onleft[3], onright[3], weight[3];
		VectorAvg(bounds.max, bounds.min, mid);
		VectorClear(onleft);
		VectorClear(onright);
		for (i = 0; i < numleafs; i++)
		{
			for (j = 0; j < 3; j++)
			{	//ignore leafs that split the node.
				if (leafs[i].maxs[j] < mid[j])
					onleft[j]++;
				if (mid[j] > leafs[i].mins[j])
					onright[j]++;
			}
		}
		for (j = 0; j < 3; j++)
			weight[j] = onleft[j]+onright[j] - abs(onleft[j]-onright[j]);
		//pick the most balanced.
		if (weight[0] > weight[1] && weight[0] > weight[2])
			node->type = BIH_X;
		else if (weight[1] > weight[2])
			node->type = BIH_Y;
		else
			node->type = BIH_Z;
	}
#else
	{	//balanced by volume
		vec3_t size;
		VectorSubtract(bounds.max, bounds.min, size);
		if (size[0] > size[1] && size[0] > size[2])
			node->type = BIH_X;
		else if (size[1] > size[2])
			node->type = BIH_Y;
		else
			node->type = BIH_Z;*/
	}
#endif
	BIH_SortLeafs(leafs, numleafs, scratch, keys, node->type-BIH_X);	/*ftesurf P323: was qsort*/
}
//Last: where each child's boxes end on that axis.
static struct bihbox_s BIH_JoinNode (struct bihnode_s *node, const struct bihbox_s *left, const struct bihbox_s *right)
{
	struct bihbox_s bounds = *left;
	node->bihnode.cmin[0] = left->min[node->type-BIH_X];
	node->bihnode.cmax[0] = left->max[node->type-BIH_X];
	node->bihnode.cmin[1] = right->min[node->type-BIH_X];
	node->bihnode.cmax[1] = right->max[node->type-BIH_X];
	AddPointToBounds(right->min, bounds.min, bounds.max);
	AddPointToBounds(right->max, bounds.min, bounds.max);
	return bounds;
}
#endif
/*ftesurf P323: `scratch` (numleafs entries, owned by BIH_Build) is the stable
  sort's workspace -- threaded down rather than allocated per node.*/
static struct bihbox_s BIH_BuildNode (struct bihnode_s *node, struct bihnode_s **freenodes, struct bihleaf_s *leafs, size_t numleafs, struct bihleaf_s *scratch, struct bihkey_s *keys)
{
	struct bihbox_s bounds;
#ifndef SERVERONLY
	if (numleafs >= 64)
		SCR_LoadingPump();	//FTESurf Patch 1259: the hl2 world's tree is built on the main thread
#endif
	if (numleafs == 1)	//the leaf just gives the brush pointer.
	{
		size_t i;
		VectorCopy(leafs[0].mins, bounds.min);
		VectorCopy(leafs[0].maxs, bounds.max);
		node->type = leafs[0].type;
		node->data = leafs[0].data;

		//expand by 1qu, to avoid precision issues.
		for (i = 0; i < 3; i++)
		{
			bounds.min[i] -= 1;
			bounds.max[i] += 1;
		}
	}
#ifdef BIH_USEBIH
	else if (numleafs >= 8)	//the leaf just gives the brush pointer.
	{
		size_t numleft = numleafs / 2;	//this ends up splitting at the median point.
		size_t numright = numleafs - numleft;
		struct bihbox_s left, right;
		struct bihnode_s *cnodes;
		BIH_SplitNode(node, leafs, numleafs, scratch, keys);

		cnodes = *freenodes;
		*freenodes += 2;
		node->bihnode.firstchild = cnodes - node;
		left = BIH_BuildNode (cnodes+0, freenodes, leafs, numleft, scratch, keys);
		right = BIH_BuildNode (cnodes+1, freenodes, &leafs[numleft], numright, scratch, keys);

		bounds = BIH_JoinNode(node, &left, &right);
	}
#endif
#ifdef BIH_USEBVH
	else if (numleafs >= 8)	//the leaf just gives the brush pointer.
	{
		size_t i, j;
		size_t numleft = numleafs / 2;	//this ends up splitting at the median point.
		size_t numright = numleafs - numleft;
		struct bihbox_s left, right;
		struct bihnode_s *cnodes;
		VectorCopy(leafs[0].mins, bounds.min);
		VectorCopy(leafs[0].maxs, bounds.max);
		for (i = 1; i < numleafs; i++)
		{
			for(j = 0; j < 3; j++)
			{
				if (bounds.min[j] > leafs[i].mins[j])
					bounds.min[j] = leafs[i].mins[j];
				if (bounds.max[j] < leafs[i].maxs[j])
					bounds.max[j] = leafs[i].maxs[j];
			}
		}
#if 1
		{	//balanced by counts
			vec3_t mid;
			int onleft[3], onright[3], weight[3];
			VectorAvg(bounds.max, bounds.min, mid);
			VectorClear(onleft);
			VectorClear(onright);
			for (i = 0; i < numleafs; i++)
			{
				for (j = 0; j < 3; j++)
				{	//ignore leafs that split the node.
					if (leafs[i].maxs[j] < mid[j])
						onleft[j]++;
					if (mid[j] > leafs[i].mins[j])
						onright[j]++;
				}
			}
			for (j = 0; j < 3; j++)
				weight[j] = onleft[j]+onright[j] - abs(onleft[j]-onright[j]);
			//pick the most balanced.
			if (weight[0] > weight[1] && weight[0] > weight[2])
				node->type = BVH_X;
			else if (weight[1] > weight[2])
				node->type = BVH_Y;
			else
				node->type = BVH_Z;
		}
#else
		{	//balanced by volume
			vec3_t size;
			VectorSubtract(bounds.max, bounds.min, size);
			if (size[0] > size[1] && size[0] > size[2])
				node->type = BVH_X;
			else if (size[1] > size[2])
				node->type = BVH_Y;
			else
				node->type = BVH_Z;*/
		}
#endif
		BIH_SortLeafs(leafs, numleafs, scratch, keys, node->type-BVH_X);	/*ftesurf P323: was qsort*/

		cnodes = *freenodes;
		*freenodes += 2;
		node->bvhnode.firstchild = cnodes - node;
		left = BIH_BuildNode (cnodes+0, freenodes, leafs, numleft, scratch, keys);
		right = BIH_BuildNode (cnodes+1, freenodes, &leafs[numleft], numright, scratch, keys);

		node->bvhnode.min[0] = min(left.min[0], right.min[0]);
		node->bvhnode.min[1] = min(left.min[1], right.min[1]);
		node->bvhnode.min[2] = min(left.min[2], right.min[2]);
		node->bvhnode.cmax = left.max[node->type-BVH_X];
		node->bvhnode.cmin = right.min[node->type-BVH_X];
		node->bvhnode.max[0] = max(left.max[0], right.max[0]);
		node->bvhnode.max[1] = max(left.max[1], right.max[1]);
		node->bvhnode.max[2] = max(left.max[2], right.max[2]);

		bounds = left;
		AddPointToBounds(right.min, bounds.min, bounds.max);
		AddPointToBounds(right.max, bounds.min, bounds.max);
	}
#endif
	else
	{
		struct bihnode_s *cnodes;
		struct bihbox_s cb;
		size_t i;
		node->type = BIH_GROUP;

		cnodes = *freenodes;
		*freenodes += numleafs;
		node->group.firstchild = cnodes - node;
		node->group.numchildren = numleafs;

		bounds = BIH_BuildNode(cnodes+0, freenodes, leafs+0, 1, scratch, keys);
		for (i = 1; i < numleafs; i++)
		{
			cb = BIH_BuildNode(cnodes+i, freenodes, leafs+i, 1, scratch, keys);
			AddPointToBounds(cb.min, bounds.min, bounds.max);
			AddPointToBounds(cb.max, bounds.min, bounds.max);
		}
	}
	return bounds;
}

#ifdef BIH_USEBIH
/*FTESurf Patch 2720: a big tree's branches built side by side.  A branch takes a number of nodes that follows from its
  number of leaves alone, so each is told where its nodes start and the tree is, node for node, the one the recursion makes.*/
#define BIH_PARLEVELS	4	//16 branches
#define BIH_PARLEAFS	8192	//fewer: not worth the threads
typedef struct
{
	struct bihnode_s *node, *freenodes;
	struct bihleaf_s *leafs, *scratch;
	struct bihkey_s *keys;
	size_t numleafs;
	struct bihbox_s bounds;
} bihbranch_t;
static size_t BIH_NodesBelow (size_t numleafs)
{
	if (numleafs == 1)
		return 0;
	if (numleafs < 8)
		return numleafs;
	return 2 + BIH_NodesBelow(numleafs/2) + BIH_NodesBelow(numleafs - numleafs/2);
}
static void QDECL BIH_SplitBranch (void *ctx, int worker, int idx)
{
	bihbranch_t *b = (bihbranch_t*)ctx + idx;
	BIH_SplitNode(b->node, b->leafs, b->numleafs, b->scratch, b->keys);
}
static void QDECL BIH_BuildBranch (void *ctx, int worker, int idx)
{
	bihbranch_t *b = (bihbranch_t*)ctx + idx;
	struct bihnode_s *freenodes = b->freenodes;
	b->bounds = BIH_BuildNode(b->node, &freenodes, b->leafs, b->numleafs, b->scratch, b->keys);
}
static void BIH_BuildParallel (struct bihnode_s *nodes, struct bihnode_s **freenodes, struct bihleaf_s *leafs, size_t numleafs, struct bihleaf_s *scratch, struct bihkey_s *keys)
{
	bihbranch_t tree[(2<<BIH_PARLEVELS)-1], *b;	//a heap: the children of i are i*2+1 and i*2+2
	int level, first, i;
	memset(tree, 0, sizeof(tree));
	tree[0].node = nodes;
	tree[0].freenodes = *freenodes;
	tree[0].leafs = leafs;
	tree[0].scratch = scratch;
	tree[0].keys = keys;
	tree[0].numleafs = numleafs;
	for (level = 0; level < BIH_PARLEVELS; level++)
	{
		first = (1<<level)-1;
		COM_ParallelFor(BIH_SplitBranch, tree+first, 1<<level);
		for (i = first; i < first+(1<<level); i++)
		{
			size_t numleft = tree[i].numleafs/2;
			b = &tree[i*2+1];
			tree[i].node->bihnode.firstchild = tree[i].freenodes - tree[i].node;
			b[0] = b[1] = tree[i];
			b[0].node = tree[i].freenodes+0;
			b[1].node = tree[i].freenodes+1;
			b[0].numleafs = numleft;
			b[1].numleafs -= numleft;
			b[0].freenodes = tree[i].freenodes+2;
			b[1].freenodes = b[0].freenodes + BIH_NodesBelow(numleft);
			b[1].leafs += numleft;
			b[1].scratch += numleft;
			b[1].keys += numleft*2;
		}
	}
	first = (1<<BIH_PARLEVELS)-1;
	COM_ParallelFor(BIH_BuildBranch, tree+first, 1<<BIH_PARLEVELS);
	for (i = first-1; i >= 0; i--)
		tree[i].bounds = BIH_JoinNode(tree[i].node, &tree[i*2+1].bounds, &tree[i*2+2].bounds);
	*freenodes += BIH_NodesBelow(numleafs);
}
#endif

#if defined(Q2BSPS) || defined(Q3BSPS)
/*
==================================================
BIH_EnumBrushes				FTESurf Patch 319

Hand every BIH_BRUSH leaf overlapping a box to a callback.

This exists because a nodraw PLAYERCLIP brush is invisible BY CONSTRUCTION and no
render toggle can ever show one: VBSP strips nodraw faces out of the face lump
entirely, so there is no surface, no texture and nothing for `r_wireframe` or a
tool-texture toggle to draw.  The only thing that still describes the brush is the
collision hull, and that is unreachable from anywhere else -- for a VBSP map the
q2cbrush_t array is private to the hl2 plugin, and `struct bihnode_s` is private to
this file.  So the walk has to live here.

Deliberately NOT a trace: no plane tests, no enter/leave fractions, just the leaf
bounds.  A debug view that reused the sweep would show what the sweep already
believes, which is precisely what is in question when someone is stopped by
something they cannot see.
==================================================
*/
static void BIH_EnumBrushes_r (struct bihnode_s *node, const vec3_t mins, const vec3_t maxs,
							   void (*cb)(void *ctx, const q2cbrush_t *brush), void *ctx)
{
	int i;
	switch (node->type)
	{
	case BIH_GROUP:
		for (i = 0; i < node->group.numchildren; i++)
			BIH_EnumBrushes_r (node+node->group.firstchild+i, mins, maxs, cb, ctx);
		break;
#ifdef BIH_USEBIH
	case BIH_X:
	case BIH_Y:
	case BIH_Z:
		BIH_EnumBrushes_r (node+node->bihnode.firstchild+0, mins, maxs, cb, ctx);
		BIH_EnumBrushes_r (node+node->bihnode.firstchild+1, mins, maxs, cb, ctx);
		break;
#endif
#ifdef BIH_USEBVH
	case BVH_X:
	case BVH_Y:
	case BVH_Z:
		BIH_EnumBrushes_r (node+node->bvhnode.firstchild+0, mins, maxs, cb, ctx);
		BIH_EnumBrushes_r (node+node->bvhnode.firstchild+1, mins, maxs, cb, ctx);
		break;
#endif
	case BIH_BRUSH:
	case BIH_BRUSHPAIR:	//Patch 1748
		/*the brush's own bounds, not the leaf's -- Patch 318 deliberately leaves
		  absmins/absmaxs describing the un-beveled brush, and they are what the
		  sweep's own cull uses, so this sees exactly the set a trace would. */
		if (BIH_BoundsIntersect (BIH_LEAFBRUSH(node)->absmins, BIH_LEAFBRUSH(node)->absmaxs, mins, maxs))
			cb (ctx, BIH_LEAFBRUSH(node));
		break;
	default:
		break;	/*triangles, patches and submodels are not brushes; not our job*/
	}
}
void BIH_EnumBrushes (model_t *mod, const vec3_t mins, const vec3_t maxs,
					  void (*cb)(void *ctx, const q2cbrush_t *brush), void *ctx)
{
	if (!mod || !mod->cnodes || !cb)
		return;
	BIH_EnumBrushes_r ((struct bihnode_s*)mod->cnodes, mins, maxs, cb, ctx);
}

//FTESurf Patch 776: BIH_EnumBrushes plus the two leaf kinds it skips that still stop a player
//(displacement triangles, Patch 764's static-prop hull pieces), for surf_view in cl_ents.c.
static void BIH_EnumCollision_r (struct bihnode_s *node, const vec3_t mins, const vec3_t maxs, struct bihenum_s *en)
{
	const vec_t *a, *b, *c;
	vec3_t tmins, tmaxs;
	const struct bihtransform_s *trn;
	unsigned int i;
	switch (node->type)
	{
	case BIH_GROUP:
		for (i = 0; i < (unsigned int)node->group.numchildren; i++)
			BIH_EnumCollision_r (node+node->group.firstchild+i, mins, maxs, en);
		break;
#ifdef BIH_USEBIH
	case BIH_X:
	case BIH_Y:
	case BIH_Z:
		BIH_EnumCollision_r (node+node->bihnode.firstchild+0, mins, maxs, en);
		BIH_EnumCollision_r (node+node->bihnode.firstchild+1, mins, maxs, en);
		break;
#endif
#ifdef BIH_USEBVH
	case BVH_X:
	case BVH_Y:
	case BVH_Z:
		BIH_EnumCollision_r (node+node->bvhnode.firstchild+0, mins, maxs, en);
		BIH_EnumCollision_r (node+node->bvhnode.firstchild+1, mins, maxs, en);
		break;
#endif
	case BIH_BRUSH:
	case BIH_BRUSHPAIR:	//Patch 1748
		if (en->brush && BIH_BoundsIntersect (BIH_LEAFBRUSH(node)->absmins, BIH_LEAFBRUSH(node)->absmaxs, mins, maxs))
			en->brush (en->ctx, BIH_LEAFBRUSH(node));
		break;
	case BIH_TRIANGLE:
	case BIH_TRIANGLE_REWOUND:
		if (!en->tri)
			break;
		a = node->data.tri.xyz[node->data.tri.indexes[0]];
		b = node->data.tri.xyz[node->data.tri.indexes[1]];
		c = node->data.tri.xyz[node->data.tri.indexes[2]];
		VectorCopy (a, tmins);
		VectorCopy (a, tmaxs);
		AddPointToBounds ((vec_t*)b, tmins, tmaxs);
		AddPointToBounds ((vec_t*)c, tmins, tmaxs);
		if (BIH_BoundsIntersect (tmins, tmaxs, mins, maxs))
		{
			if (en->renderwinding && node->type == BIH_TRIANGLE_REWOUND)
				en->tri (en->ctx, a, c, b, node->data.contents);
			else
				en->tri (en->ctx, a, b, c, node->data.contents);
		}
		break;
	case BIH_MODELSCALED:	//Patch 2150: what the live mover meets, as below; the scaled shape comes from scaledtree
	case BIH_MODEL:
		if (!BIH_LeafModel(&node->data, node->type, &trn))
			break;
		en->props++;
		{	//Patch 888: what the live mover sweeps -- the unwrapped pieces where there are any
			q2cbrush_t *brushes = trn ? (trn->phyfix ? trn->phyfixbrushes : trn->phybrushes) : NULL;
			unsigned int nb = trn ? (trn->phyfix ? trn->numphyfixbrushes : trn->numphybrushes) : 0;
			if (!nb)
			{
				en->propsnohull++;	//traced as its model: no brush shape to hand out
				break;
			}
			if (en->brush)
				for (i = 0; i < nb; i++)
					if (BIH_BoundsIntersect (brushes[i].absmins, brushes[i].absmaxs, mins, maxs))
						en->brush (en->ctx, &brushes[i]);
		}
		break;
	default:
		break;
	}
}
void BIH_EnumCollision (model_t *mod, const vec3_t mins, const vec3_t maxs, struct bihenum_s *en)
{
	if (!mod || !mod->cnodes || !en)
		return;
	BIH_EnumCollision_r ((struct bihnode_s*)mod->cnodes, mins, maxs, en);
	if (BIH_SCALEDTREE(mod))
		BIH_EnumCollision_r ((struct bihnode_s*)mod->scaledtree->cnodes, mins, maxs, en);	//Patch 2150
}

static qboolean BIH_HeldFinite(float value)
{
	unsigned int bits;
	memcpy(&bits, &value, sizeof(bits));
	return (bits & 0x7f800000u) != 0x7f800000u;
}

static qboolean BIH_HeldAirBoxEmpty_r(const struct bihnode_s *node,
	const vec3_t mins, const vec3_t maxs, unsigned int depth, unsigned int *budget)
{
	const vec_t *a, *b, *c;
	vec3_t tmins, tmaxs;
	int i, axis;
	if (!*budget || depth >= 64)
		return false;
	--*budget;
	switch (node->type)
	{
	case BIH_GROUP:
		if (node->group.numchildren < 0 || node->group.numchildren > 65536 || node->group.firstchild <= 0)
			return false;
		for (i = 0; i < node->group.numchildren; ++i)
			if (!BIH_HeldAirBoxEmpty_r(node + node->group.firstchild + i, mins, maxs, depth + 1, budget))
				return false;
		return true;
#ifdef BIH_USEBIH
	case BIH_X:
	case BIH_Y:
	case BIH_Z:
		axis = node->type - BIH_X;
		if (node->bihnode.firstchild <= 0)
			return false;
		for (i = 0; i != 2; ++i)
		{
			if (!BIH_HeldFinite(node->bihnode.cmin[i]) || !BIH_HeldFinite(node->bihnode.cmax[i]) ||
				node->bihnode.cmin[i] > node->bihnode.cmax[i])
				return false;
			if (node->bihnode.cmin[i] <= maxs[axis] && node->bihnode.cmax[i] >= mins[axis])
				if (!BIH_HeldAirBoxEmpty_r(node + node->bihnode.firstchild + i, mins, maxs, depth + 1, budget))
					return false;
		}
		return true;
#endif
	case BIH_BRUSH:
		if (!node->data.brush || node->data.contents != (unsigned int)node->data.brush->contents)
			return false;
		if (!node->data.contents)
			return true;
		for (i = 0; i != 3; ++i)
			if (!BIH_HeldFinite(node->data.brush->absmins[i]) || !BIH_HeldFinite(node->data.brush->absmaxs[i]) ||
				node->data.brush->absmins[i] > node->data.brush->absmaxs[i])
				return false;
		return !BIH_BoundsIntersect(node->data.brush->absmins, node->data.brush->absmaxs, mins, maxs);
	case BIH_TRIANGLE:
	case BIH_TRIANGLE_REWOUND:	//FTESurf Patch 1630: winding plays no part here
		if (!node->data.contents)
			return true;
		if (!node->data.tri.xyz || !node->data.tri.indexes)
			return false;
		a = node->data.tri.xyz[node->data.tri.indexes[0]];
		b = node->data.tri.xyz[node->data.tri.indexes[1]];
		c = node->data.tri.xyz[node->data.tri.indexes[2]];
		for (i = 0; i != 3; ++i)
			if (!BIH_HeldFinite(a[i]) || !BIH_HeldFinite(b[i]) || !BIH_HeldFinite(c[i]))
				return false;
		VectorCopy(a, tmins);
		VectorCopy(a, tmaxs);
		AddPointToBounds((vec_t*)b, tmins, tmaxs);
		AddPointToBounds((vec_t*)c, tmins, tmaxs);
		return !BIH_BoundsIntersect(tmins, tmaxs, mins, maxs);
	default:
		/* Includes props: never mistake an unloaded or opaque submodel for air. */
		return false;
	}
}

qboolean BIH_HeldAirBoxEmpty(model_t *mod, const vec3_t mins, const vec3_t maxs)
{
	unsigned int budget = 65536;
	int i;
	if (!mod || mod->loadstate != MLS_LOADED || !(mod->engineflags & MDLF_SOURCEBSP) || !mod->cnodes)
		return false;
	if (mod->scaledtree)
		return false;	//FTESurf Patch 2150: its scale-1 leaves do not bound the scaled hulls; no air claim on such a map
#ifdef TERRAIN
	if (mod->terrain)
		return false;
#endif
	for (i = 0; i != 3; ++i)
		if (!BIH_HeldFinite(mins[i]) || !BIH_HeldFinite(maxs[i]) || mins[i] > maxs[i])
			return false;
	return BIH_HeldAirBoxEmpty_r(mod->cnodes, mins, maxs, 0, &budget);
}

unsigned int BIH_HeldAirBoxTest(unsigned int *checks)
{
	model_t model;
	struct bihnode_s nodes[66];
	q2cbrush_t brush;
	vec3_t mins = {-1,-1,-1}, maxs = {1,1,1};
	unsigned int failures = 0, budget, nonfinite = 0x7fc00000u;
#ifdef BIH_USEBIH
	int j;
#endif
	int i;
#define HELD_BOX_CHECK(x) do { ++*checks; if (!(x)) ++failures; } while (0)
	*checks = 0;
	memset(&model, 0, sizeof(model));
	memset(nodes, 0, sizeof(nodes));
	memset(&brush, 0, sizeof(brush));
	model.cnodes = nodes;
	model.loadstate = MLS_LOADED;
	model.engineflags = MDLF_SOURCEBSP;
	nodes[0].type = BIH_BRUSH;
	nodes[0].data.brush = &brush;
	nodes[0].data.contents = brush.contents = FTECONTENTS_SOLID;
	VectorSet(brush.absmins, -2,-2,-2);
	VectorSet(brush.absmaxs, 2,2,2);
	HELD_BOX_CHECK(!BIH_HeldAirBoxEmpty(&model, mins, maxs));
	VectorSet(brush.absmins, 4,4,4);
	VectorSet(brush.absmaxs, 5,5,5);
	HELD_BOX_CHECK(BIH_HeldAirBoxEmpty(&model, mins, maxs));
	brush.contents = FTECONTENTS_WATER;
	HELD_BOX_CHECK(!BIH_HeldAirBoxEmpty(&model, mins, maxs));
	nodes[0].data.contents = brush.contents = FTECONTENTS_WATER;
	HELD_BOX_CHECK(BIH_HeldAirBoxEmpty(&model, mins, maxs));
	VectorSet(brush.absmins, -2,-2,-2);
	VectorSet(brush.absmaxs, 2,2,2);
	HELD_BOX_CHECK(!BIH_HeldAirBoxEmpty(&model, mins, maxs));
	nodes[0].type = BIH_MODEL;
	HELD_BOX_CHECK(!BIH_HeldAirBoxEmpty(&model, mins, maxs));
	model.cnodes = NULL;
	HELD_BOX_CHECK(!BIH_HeldAirBoxEmpty(&model, mins, maxs));
	model.cnodes = nodes;
	model.engineflags = 0;
	HELD_BOX_CHECK(!BIH_HeldAirBoxEmpty(&model, mins, maxs));
	model.engineflags = MDLF_SOURCEBSP;
	model.loadstate = MLS_LOADING;
	HELD_BOX_CHECK(!BIH_HeldAirBoxEmpty(&model, mins, maxs));
	model.loadstate = MLS_LOADED;
	for (i = 0; i < 65; ++i)
	{
		nodes[i].type = BIH_GROUP;
		nodes[i].group.firstchild = 1;
		nodes[i].group.numchildren = 1;
	}
	nodes[65].type = BIH_BRUSH;
	nodes[65].data.brush = &brush;
	nodes[65].data.contents = brush.contents = 0;
	HELD_BOX_CHECK(!BIH_HeldAirBoxEmpty(&model, mins, maxs));
	budget = 0;
	HELD_BOX_CHECK(!BIH_HeldAirBoxEmpty_r(nodes + 65, mins, maxs, 0, &budget));
	budget = 1;
	HELD_BOX_CHECK(BIH_HeldAirBoxEmpty_r(nodes + 65, mins, maxs, 0, &budget));
	HELD_BOX_CHECK(budget == 0);
#ifdef BIH_USEBIH
	memset(nodes, 0, sizeof(nodes));
	nodes[0].type = BIH_X;
	nodes[0].bihnode.firstchild = 1;
	for (j = 0; j != 2; ++j)
	{
		nodes[0].bihnode.cmin[j] = j ? -5 : 4;
		nodes[0].bihnode.cmax[j] = j ? -4 : 5;
		nodes[1 + j].type = BIH_MODEL;
	}
	HELD_BOX_CHECK(BIH_HeldAirBoxEmpty(&model, mins, maxs));
	nodes[0].bihnode.cmin[0] = -.5f;
	nodes[0].bihnode.cmax[0] = .5f;
	HELD_BOX_CHECK(!BIH_HeldAirBoxEmpty(&model, mins, maxs));
#endif
	memcpy(&mins[0], &nonfinite, sizeof(nonfinite));
	HELD_BOX_CHECK(!BIH_HeldAirBoxEmpty(&model, mins, maxs));
#undef HELD_BOX_CHECK
	return failures;
}
#endif

/*FTESurf Patch 1714: the union of a tree's leaf boxes, kept in front of its nodes, so pmovetst.c can tell how far
  from its origin this model's collision can reach (BIH_LeafBounds).  model_t is not touched: the plugin reads it by
  offset.  The back-pointer and the magic tell a tree built here from any other cnodes.*/
typedef struct
{
	const void *nodes;
	unsigned int magic;
	qboolean empty;		//no leaves, or a leaf the reach bound does not cover (BIH_LeafClaims): no claim
	vec3_t mins, maxs;
} bihhead_t;
#define BIH_HEADMAGIC	0x34313731u	//"1714"
#define BIH_HEADSIZE	((sizeof(bihhead_t) + 15) & ~(size_t)15)
/*Patch 1714 review 2: the reach bound needs every leaf capped by axial planes at its box.  Triangles are, in code
  (BIH_ClipToTriangle / BIH_TestToTriangle), for a shaped trace; a point trace meets the 4-unit prism -- unless the
  triangle has no area: its planes then have zero normals and a point trace is startsolid anywhere its box overlaps
  (review 3), so such a triangle leaves the tree unclaimed.  A brush is capped only by its own sides -- VBSP adds the
  six axial bevels, but nothing here enforces it (Patch 318 skips axial edges) -- so a brush must carry all six, at
  its leaf box within a unit (P2724: or tilted from axial by next to nothing).  Any other leaf type, and any non-finite box, leaves the tree unclaimed.*/
static qboolean BIH_LeafClaims (const struct bihleaf_s *leaf)
{
	int a, k;
	for (a = 0; a < 3; a++)
		if (!isfinite(leaf->mins[a]) || !isfinite(leaf->maxs[a]))
			return false;
	switch (leaf->type)
	{
	case BIH_TRIANGLE:
	case BIH_TRIANGLE_REWOUND:
		{	//the face normal as BIH_ClipToTriangle forms it; near zero or not finite: no claim
			const float *p1, *p2, *p3;
			vec3_t e1, e2, n;
			if (!leaf->data.tri.indexes || !leaf->data.tri.xyz)
				return false;
			p1 = leaf->data.tri.xyz[leaf->data.tri.indexes[0]];
			p2 = leaf->data.tri.xyz[leaf->data.tri.indexes[1]];
			p3 = leaf->data.tri.xyz[leaf->data.tri.indexes[2]];
			VectorSubtract(p1, p2, e1);
			VectorSubtract(p3, p2, e2);
			CrossProduct(e1, e2, n);
			return isfinite(n[0]) && isfinite(n[1]) && isfinite(n[2]) && DotProduct(n, n) > 1e-6f;
		}
#if defined(Q2BSPS) || defined(Q3BSPS)
	case BIH_BRUSH:
	case BIH_BRUSHPAIR:	//Patch 1748: the old brush; its farfix carries the same six axial sides
		{
			const q2cbrush_t *b = leaf->data.brush;
			unsigned int found = 0;
			if (!b)
				return false;
			for (k = 0; k < b->numsides; k++)
			{
				const mplane_t *pl = b->brushside[k].plane;
				if (!pl)
					continue;
				for (a = 0; a < 3; a++)
				{
					/*FTESurf Patch 2724: a .phy's own face stands in for an axial side when it is within 1e-4 of one
					  (VBSP_PhyPlane), and most props have such a face, tilted by 1e-8 or so: 337 of bhop_canals' models were
					  left unclaimed by a test for exactly axial. A tilted side caps the box less exactly, by its tilt times how
					  far along it a contact can be: the leaf's own size and BIH_CLAIMREACH for the trace's. Half a unit at most,
					  which PM_REACHSLOP has room for beside the unit below; no claim is made for a bigger trace (pmovetst.c).*/
					int u = (a+1)%3, v = (a+2)%3;
					if (!(fabs(pl->normal[a]) > 0.9999f &&
						fabs(pl->normal[u]) * (max(fabs(leaf->mins[u]), fabs(leaf->maxs[u])) + BIH_CLAIMREACH) +
						fabs(pl->normal[v]) * (max(fabs(leaf->mins[v]), fabs(leaf->maxs[v])) + BIH_CLAIMREACH) <= 0.5f))
						continue;
					if (pl->normal[a] > 0 && fabs(pl->dist - leaf->maxs[a]) <= 1)
						found |= 1u<<(a*2);
					else if (pl->normal[a] < 0 && fabs(pl->dist + leaf->mins[a]) <= 1)
						found |= 1u<<(a*2+1);
				}
			}
			return found == 63;
		}
#endif
	default:
		return false;
	}
}
void BIH_Build (model_t *mod, struct bihleaf_s *leafs, size_t numleafs)
{
	size_t numnodes, i;
	struct bihnode_s *nodes, *tmpnodes;
	struct bihleaf_s *scratch;
	struct bihkey_s *keys;
	bihhead_t *head;

	if (!numleafs)
	{	//if we don't actually have anything solid, we still need SOMETHING so we don't crash.
		//we can just use an empty group node for that.
		head = ZG_Malloc(&mod->memgroup, BIH_HEADSIZE + sizeof(*nodes));
		nodes = (struct bihnode_s *)((qbyte *)head + BIH_HEADSIZE);
		nodes->type = BIH_GROUP;
		nodes->group.numchildren = 0;
		head->empty = true;
	}
	else
	{
		numnodes = numleafs*2-1;
		head = ZG_Malloc(&mod->memgroup, BIH_HEADSIZE + sizeof(*nodes)*numnodes);
		nodes = (struct bihnode_s *)((qbyte *)head + BIH_HEADSIZE);
		head->empty = false;
		VectorCopy(leafs[0].mins, head->mins);
		VectorCopy(leafs[0].maxs, head->maxs);
		for (i = 0; i < numleafs && !head->empty; i++)
		{	//before the build: BIH_BuildNode sorts and partitions leafs in place
			if (!BIH_LeafClaims(&leafs[i]))
				head->empty = true;
			AddPointToBounds(leafs[i].mins, head->mins, head->maxs);
			AddPointToBounds(leafs[i].maxs, head->mins, head->maxs);
		}

		tmpnodes = nodes+1;
		/*ftesurf P323: ONE scratch array for the whole recursive build -- the
		  stable sort's workspace, threaded down so no node allocates.  Freed
		  before we return; the tree lives in mod->memgroup and never points
		  into it.*/
		scratch = BZ_Malloc(sizeof(*scratch)*numleafs);
		keys = BZ_Malloc(sizeof(*keys)*numleafs*2);
#ifdef BIH_USEBIH
		if (numleafs >= BIH_PARLEAFS)
			BIH_BuildParallel(nodes, &tmpnodes, leafs, numleafs, scratch, keys);
		else
#endif
			BIH_BuildNode(nodes, &tmpnodes, leafs, numleafs, scratch, keys);
		BZ_Free(keys);
		BZ_Free(scratch);
		if (tmpnodes > nodes+numnodes)
			Sys_Error("CM_BuildBIH: generated wrong number of nodes");
	}
	head->nodes = nodes;
	head->magic = BIH_HEADMAGIC;
	mod->cnodes = nodes;
	BIH_CollisionChanged();	//FTESurf Patch 1266
	mod->funcs.NativeTrace			= BIH_Trace;
	mod->funcs.PointContents		= BIH_PointContents;
	mod->funcs.NativeContents		= BIH_NativeContents;
}
//FTESurf Patch 1714: the leaf boxes' union of the tree BIH_Trace walks for this model, if BIH_Build made it.
//false: not a tree built here, or one with no leaves (no claim either way).
qboolean BIH_LeafBounds (const model_t *mod, vec3_t mins, vec3_t maxs)
{
	const bihhead_t *head;
	if (!mod || !mod->cnodes || mod->funcs.NativeTrace != BIH_Trace)
		return false;
	head = (const bihhead_t *)((const qbyte *)mod->cnodes - BIH_HEADSIZE);
	if (head->magic != BIH_HEADMAGIC || head->nodes != mod->cnodes || head->empty)
		return false;
	VectorCopy(head->mins, mins);
	VectorCopy(head->maxs, maxs);
	return true;
}
#ifdef SKELETALMODELS
void BIH_BuildAlias (model_t *mod, galiasinfo_t *meshes)
{
	size_t numleafs, i;
	struct bihleaf_s *leafs, *leaf;
	galiasinfo_t *submesh;

	/*
	FTESurf Patch 201: LOD surfaces are NOT collision.

	This walks whatever galiasinfo_t chain it is handed, and that chain may now
	carry every level of detail rather than just one -- so without a filter a
	model's collision tree would hold two or three overlapping copies of the same
	shape, at different densities, all solid at once.

	`mindist` is nonzero only on a reduced level (level 0 is always [0,maxdist)),
	so it is exactly the "this is not the real mesh" test.  Latent for MD3's
	external _1.md3/_2.md3 LODs since long before this patch, for the same
	reason; live now that mod_hl2.c populates the field.

	Only matters where a model's drawn mesh is its collision mesh too; a .phy hull
	has no levels of detail.
	*/
	numleafs = 0;
	for (submesh = meshes; submesh; submesh = submesh->nextsurf)
	{
		if (submesh->mindist)
			continue;
		numleafs+=submesh->numindexes/3;
	}
	leaf = leafs = BZ_Malloc(sizeof(*leafs)*numleafs);
	for (submesh = meshes; submesh; submesh = submesh->nextsurf)
	{
		if (submesh->mindist)
			continue;
		for (i = 0; i < submesh->numindexes; i+=3)
		{
			vec_t *v1,*v2,*v3;
			leaf->type = BIH_TRIANGLE;
			leaf->data.contents = submesh->contents;
			leaf->data.tri.indexes = submesh->ofs_indexes+i;
			leaf->data.tri.xyz = submesh->ofs_skel_xyz;

			v1 = leaf->data.tri.xyz[leaf->data.tri.indexes[0]];
			v2 = leaf->data.tri.xyz[leaf->data.tri.indexes[1]];
			v3 = leaf->data.tri.xyz[leaf->data.tri.indexes[2]];

			VectorCopy(v1, leaf->mins);
			VectorCopy(v1, leaf->maxs);
			AddPointToBounds(v2, leaf->mins, leaf->maxs);
			AddPointToBounds(v3, leaf->mins, leaf->maxs);
			leaf++;
		}
	}
	BIH_Build(mod, leafs, leaf-leafs);
	BZ_Free(leafs);	//FTESurf Patch 2150: BIH_Build copies the leaves into its nodes; this leaked once per model load
}
#endif
