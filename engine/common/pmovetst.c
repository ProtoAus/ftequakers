/*
Copyright (C) 1996-1997 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/
#include "quakedef.h"
#include "pm_thread.h"
#include "com_bih_ts.h"	//FTESurf Patch 1713: bih_vphys

static qboolean PM_TransformedHullCheck (model_t *model, framestate_t *framestate, vec3_t start, vec3_t end, vec3_t mins, vec3_t maxs, trace_t *trace, vec3_t origin, vec3_t angles, float scale);
extern cvar_t pm_physentcull;	//FTESurf Patch 1714, defined in common.c
extern cvar_t pm_portalcsg_scanall;	//FTESurf Patch 283, defined in common.c
extern cvar_t pm_skipent_portals;	//FTESurf Patch 283, defined in common.c
int Q1BSP_HullPointContents(hull_t *hull, vec3_t p);
//Patch 1467: one a thread (a tas_rollout_batch worker binds its own; PM_InitBoxHull on each)
typedef struct
{
	hull_t		box_hull;
	mclipnode_t	box_clipnodes[6];
	mplane_t	box_planes[6];
	float		carveexit_frac;		// Patch 758: where PM_PortalCSG stopped at plane 0, see PM_CarveExitRest
	vec3_t		carveexit_dir;		// ...and the door's forward, which the rest starts 1/16 along
	int			carveexit_depth;
	qboolean	jambheld;			// Patch 3064: see PM_JambHeld
} pmt_state_t;
static pmt_state_t pmt_main;
static FTE_TLS pmt_state_t *pmt_ctx = &pmt_main;
size_t PM_ThreadStateSize(void) { return sizeof(pmt_state_t); }
void PM_ThreadState(void *state) { pmt_ctx = state ? state : &pmt_main; }
#define box_hull			(pmt_ctx->box_hull)
#define box_clipnodes		(pmt_ctx->box_clipnodes)
#define box_planes			(pmt_ctx->box_planes)
#define pm_carveexit_frac	(pmt_ctx->carveexit_frac)
#define pm_carveexit_dir	(pmt_ctx->carveexit_dir)
#define pm_carveexit_depth	(pmt_ctx->carveexit_depth)
#define pm_jambheld			(pmt_ctx->jambheld)
FTE_TLS int pm_threadabort;
static cvar_t *pm_propcol;	//sv_prop_collision, looked up on the main thread (PM_PrepareThreads or the first trace)
void PM_PrepareThreads(void)
{
	if (!pm_propcol)
		pm_propcol = Cvar_Get("sv_prop_collision", "2", CVAR_SERVERINFO, NULL);
}

/*
===================
PM_InitBoxHull

Set up the planes and clipnodes so that the six floats of a bounding box
can just be stored out and get a proper hull_t structure.
===================
*/
void PM_InitBoxHull (void)
{
	int		i;
	int		side;

	pm_carveexit_frac = -1;	//Patch 1467: a worker's state starts zeroed

	box_hull.clipnodes = box_clipnodes;
	box_hull.planes = box_planes;
	box_hull.firstclipnode = 0;
	box_hull.lastclipnode = 5;

	for (i=0 ; i<6 ; i++)
	{
		box_clipnodes[i].planenum = i;
		
		side = i&1;
		
		box_clipnodes[i].children[side] = Q1CONTENTS_EMPTY;
		if (i != 5)
			box_clipnodes[i].children[side^1] = i + 1;
		else
			box_clipnodes[i].children[side^1] = Q1CONTENTS_SOLID;
		
		box_planes[i].type = i>>1;
		box_planes[i].normal[i>>1] = 1;
	}
	
}


/*
===================
PM_HullForBox

To keep everything totally uniform, bounding boxes are turned into small
BSP trees instead of being compared directly.
===================
*/
static hull_t	*PM_HullForBox (vec3_t mins, vec3_t maxs)
{
	box_planes[0].dist = maxs[0];
	box_planes[1].dist = mins[0];
	box_planes[2].dist = maxs[1];
	box_planes[3].dist = mins[1];
	box_planes[4].dist = maxs[2];
	box_planes[5].dist = mins[2];

	return &box_hull;
}


static int PM_TransformedModelPointContents (model_t *mod, vec3_t p, vec3_t origin, vec3_t angles)
{
	vec3_t p_l, axis[3];
	VectorSubtract (p, origin, p_l);

	if (!mod->funcs.PointContents)
		return FTECONTENTS_EMPTY;

	// rotate start and end into the models frame of reference
	if (angles[0] || angles[1] || angles[2])
	{
		AngleVectors (angles, axis[0], axis[1], axis[2]);
		VectorNegate(axis[1], axis[1]);
		return mod->funcs.PointContents(mod, axis, p_l);
	}

	return mod->funcs.PointContents(mod, NULL, p_l);
}


/*
==================
PM_PointContents

==================
*/
/*
FTESurf Patch 1733: the prediction memo's query box (cl_pred.c CL_PredictMemoMove). While pm_memoq is set, every
physent query of the move grows it -- as two boxes, the union of the query origins (start/end/pos/p) and the union of
the player boxes they swept: PM_PlayerTrace, PM_TestPlayerPosition, PM_ExtraBoxContents and PM_LadderEntPlane with the
player box, PM_PointContents with none (the ladder's second trace only follows a hit on the same physent). The pair is
P1714's own sweep and box, so PM_PhysentOutOfReach keeps its rotated-box allowance and its convex-hull refusal (review 1:
a box flattened into a point sweep lost both). Portal physents are keyed whole by the memo (PM_PortalCSG scans them
all). A non-finite query makes the sweep everything.
*/
FTE_TLS qboolean pm_memoq;
FTE_TLS vec3_t pm_memoq_omins, pm_memoq_omaxs, pm_memoq_bmins, pm_memoq_bmaxs;
static void PM_MemoQ (const vec3_t a, const vec3_t b, const vec3_t mins, const vec3_t maxs)
{
	int i;
	if (!pm_memoq)
		return;
	for (i = 0; i < 3; i++)
	{
		if (!isfinite(a[i]) || !isfinite(b[i]) || !isfinite(mins[i]) || !isfinite(maxs[i]))
		{
			VectorSet(pm_memoq_omins, -INFINITY, -INFINITY, -INFINITY);
			VectorSet(pm_memoq_omaxs, INFINITY, INFINITY, INFINITY);
			return;
		}
		pm_memoq_omins[i] = min(pm_memoq_omins[i], min(a[i], b[i]));
		pm_memoq_omaxs[i] = max(pm_memoq_omaxs[i], max(a[i], b[i]));
		pm_memoq_bmins[i] = min(pm_memoq_bmins[i], mins[i]);
		pm_memoq_bmaxs[i] = max(pm_memoq_bmaxs[i], maxs[i]);
	}
}

int PM_PointContents (vec3_t p)
{
	int			num;

	int pc;
	physent_t *pe;
	model_t *pm;

	PM_MemoQ(p, p, vec3_origin, vec3_origin);	//FTESurf Patch 1733
	//check world.
	pm = pmove.physents[0].model;
	if (!pm || pm->loadstate != MLS_LOADED)
		return FTECONTENTS_EMPTY;
	pc = pm->funcs.PointContents(pm, NULL, p);

	//we need this for e2m2 - waterjumping on to plats wouldn't work otherwise.
	for (num = 1; num < pmove.numphysent; num++)
	{
		pe = &pmove.physents[num];

		if (pe->info == pmove.skipent)
			continue;

		pm = pe->model;
		if (pm)
		{
			if (p[0] >= pe->origin[0]+pm->mins[0] && p[0] <= pe->origin[0]+pm->maxs[0] && 
				p[1] >= pe->origin[1]+pm->mins[1] && p[1] <= pe->origin[1]+pm->maxs[1] &&
				p[2] >= pe->origin[2]+pm->mins[2] && p[2] <= pe->origin[2]+pm->maxs[2])
			{
				if (pe->forcecontentsmask)
				{
					if (PM_TransformedModelPointContents(pm, p, pe->origin, pe->angles))
						pc |= pe->forcecontentsmask;
				}
				else
				{
					if (pe->nonsolid)
						continue;
					pc |= PM_TransformedModelPointContents(pm, p, pe->origin, pe->angles);
				}
			}
		}
		else if (pe->forcecontentsmask)
		{
			if (p[0] >= pe->origin[0]+pe->mins[0] && p[0] <= pe->origin[0]+pe->maxs[0] && 
				p[1] >= pe->origin[1]+pe->mins[1] && p[1] <= pe->origin[1]+pe->maxs[1] &&
				p[2] >= pe->origin[2]+pe->mins[2] && p[2] <= pe->origin[2]+pe->maxs[2])
				pc |= pe->forcecontentsmask;
		}
	}

	return pc;
}

int PM_ExtraBoxContents (vec3_t p)
{
	int			num;

	int pc = 0;
	physent_t *pe;
	model_t *pm;
	trace_t tr;

	PM_MemoQ(p, p, pmove.player_mins, pmove.player_maxs);	//FTESurf Patch 1733

	for (num = 1; num < pmove.numphysent; num++)
	{
		pe = &pmove.physents[num];
		if (!pe->nonsolid)
			continue;
		pm = pe->model;
		if (pm)
		{
			if (pe->forcecontentsmask)
			{
				if (!PM_TransformedHullCheck(pm, PE_FRAMESTATE, p, p, pmove.player_mins, pmove.player_maxs, &tr, pe->origin, pe->angles, pe->scale))
					continue;
				if (tr.startsolid || tr.inwater)
					pc |= pe->forcecontentsmask;
			}
		}
		else if (pe->forcecontentsmask)
		{
			if (p[0]+pmove.player_maxs[0] >= pe->origin[0]+pe->mins[0] && p[0]+pmove.player_mins[0] <= pe->origin[0]+pe->maxs[0] && 
				p[1]+pmove.player_maxs[1] >= pe->origin[1]+pe->mins[1] && p[1]+pmove.player_mins[1] <= pe->origin[1]+pe->maxs[1] &&
				p[2]+pmove.player_maxs[2] >= pe->origin[2]+pe->mins[2] && p[2]+pmove.player_mins[2] <= pe->origin[2]+pe->maxs[2])
				pc |= pe->forcecontentsmask;
		}
	}

	return pc;
}

/* FTESurf Patch 1655: the plane of the ladder brush entity the player's box touches -- a point trace from the
   origin toward the brush model's centre, as GoldSrc takes it.  Only
   non-blocking ladder-contents physents with a model qualify: a GoldSrc func_ladder.  0 none touched,
   1 normal filled, 2 the origin is inside the brush (no face to hit). */
int PM_LadderEntPlane (vec3_t origin, vec3_t normal)
{
	int			num, inside = 0;
	physent_t	*pe;
	model_t		*pm;
	trace_t		tr;
	vec3_t		centre;

	PM_MemoQ(origin, origin, pmove.player_mins, pmove.player_maxs);	//FTESurf Patch 1733

	for (num = 1; num < pmove.numphysent; num++)
	{
		pe = &pmove.physents[num];
		if (!pe->nonsolid || !(pe->forcecontentsmask & FTECONTENTS_LADDER))
			continue;
		pm = pe->model;
		if (!pm || pm->loadstate != MLS_LOADED)
			continue;
		if (!PM_TransformedHullCheck(pm, PE_FRAMESTATE, origin, origin, pmove.player_mins, pmove.player_maxs, &tr, pe->origin, pe->angles, pe->scale))
			continue;
		if (!tr.startsolid && !tr.inwater)
			continue;
		VectorAdd(pm->mins, pm->maxs, centre);
		VectorMA(pe->origin, 0.5, centre, centre);
		if (!PM_TransformedHullCheck(pm, PE_FRAMESTATE, origin, centre, vec3_origin, vec3_origin, &tr, pe->origin, pe->angles, pe->scale))
			continue;
		if (tr.startsolid || tr.allsolid)
		{
			inside = 2;
			continue;
		}
		if (tr.fraction == 1)
			continue;
		VectorCopy(tr.plane.normal, normal);
		return 1;
	}
	return inside;
}

/*
===============================================================================

LINE TESTING IN HULLS

===============================================================================
*/

/*returns if it actually did a trace*/
//nettest Patch 57: client mirror of the server's World_HullTrace (server/world.c). Clips
//the swept player box against model->hullplanes (model-space outward normal .xyz + support
//.w), rotated into world by the prop angles, scaled by the prop scale, origin-shifted; an
//enter/leave-fraction loop with the SAME 0.03125 back-off. start/end/mins/maxs are WORLD
//space. Keeps client prediction bit-identical to server authority so SOLID_PHYSICS_TRIMESH
//props don't glitch through / rubber-band / FPS-dip.
//nettest Patch 61: client mirror of the server's World_HullClipOne — clip the swept box
//against ONE convex piece. Returns false on a clean miss. MUST match the server bit-for-bit.
static qboolean PM_HullClipOne (int numplanes, vec4_t *planes, const vec3_t axis[3], const vec3_t origin, float scale,
		const vec3_t start, const vec3_t end, const vec3_t mins, const vec3_t maxs,
		float *out_enterfrac, float *out_nearfrac, vec3_t out_hitnorm, qboolean *out_startout, qboolean *out_getout)
{
	vec3_t	nw, ofs, hitnorm;
	float	enterfrac = -1, nearfrac = -1, leavefrac = 2, d1, d2, f, dist, dw;
	qboolean startout = false, getout = false;
	int		j;

	VectorClear (hitnorm);
	for (j = 0; j < numplanes; j++)
	{
		const float *pl = planes[j];
		nw[0] = pl[0]*axis[0][0] + pl[1]*axis[1][0] + pl[2]*axis[2][0];
		nw[1] = pl[0]*axis[0][1] + pl[1]*axis[1][1] + pl[2]*axis[2][1];
		nw[2] = pl[0]*axis[0][2] + pl[1]*axis[1][2] + pl[2]*axis[2][2];
		dw = pl[3] * scale + DotProduct (origin, nw);

		ofs[0] = (nw[0] < 0) ? maxs[0] : mins[0];
		ofs[1] = (nw[1] < 0) ? maxs[1] : mins[1];
		ofs[2] = (nw[2] < 0) ? maxs[2] : mins[2];
		dist = dw - DotProduct (ofs, nw);
		d1 = DotProduct (start, nw) - dist;
		d2 = DotProduct (end,   nw) - dist;
		if (d1 > 0) startout = true;
		if (d2 > 0) getout = true;
		if (d1 > 0 && d2 >= d1) return false;	//in front of a plane: clean miss of this piece
		if (d1 <= 0 && d2 <= 0) continue;		//behind it: inside this plane
		if (d1 > d2)
		{
			f = d1 / (d1 - d2);
			if (f > enterfrac)
			{	//nettest Patch 63: raw enter (union compare) + normal-direction back-off (match server)
				enterfrac = f;
				nearfrac = (d1 - 0.03125) / (d1 - d2);
				VectorCopy (nw, hitnorm);
			}
		}
		else
		{
			f = d1 / (d1 - d2);
			if (f < leavefrac) leavefrac = f;
		}
	}
	*out_startout = startout;
	*out_getout = getout;
	if (enterfrac <= leavefrac)
	{
		*out_enterfrac = enterfrac;
		*out_nearfrac  = nearfrac;
	}
	else
	{
		*out_enterfrac = -1;
		*out_nearfrac  = -1;
	}
	VectorCopy (hitnorm, out_hitnorm);
	return true;
}

//nettest Patch 57/61: client mirror of World_HullTrace. 'usedecomp' clips against the
//per-submesh decomposition (mode 3); else the single hull (mode 2). Union: nearest entered
//piece wins; startsolid if inside any piece. MUST stay bit-identical to the server or
//SOLID_PHYSICS_TRIMESH props glitch through / rubber-band.
static void PM_HullTrace (model_t *model, qboolean usedecomp, vec3_t origin, vec3_t angles, float scale, vec3_t start, vec3_t end, vec3_t mins, vec3_t maxs, trace_t *trace)
{
	vec3_t	axis[3], hitnorm, besthitnorm;
	vec3_t	lmin, lmax;	//nettest Patch 65: swept player box in the prop LOCAL frame, for the per-piece cull
	float	bestenter = 1, bestnear = 1;
	qboolean anystart = false, anyall = false, hashit = false;
	int		h, nh, k;

	memset (trace, 0, sizeof(*trace));
	trace->fraction = 1;
	trace->truefraction = 1;
	trace->inopen = true;	//nettest Patch 61: match the server World_HullTrace
	VectorCopy (end, trace->endpos);

	if (IS_NAN(end[0]) || IS_NAN(end[1]) || IS_NAN(end[2]))	//match the server's guard
		return;

	if (scale <= 0) scale = 1;
	//nettest Patch 64: match the renderer + server World_HullTrace (AngleVectorsMesh = r_meshpitch
	//on pitch, r_meshroll on roll) so the predicted hull matches the visible pitched/rolled model.
	//SOLID_PHYSICS_TRIMESH is always alias; identical to raw AngleVectors at r_meshpitch 1.
	AngleVectorsMesh (angles, axis[0], axis[1], axis[2]);
	VectorNegate (axis[1], axis[1]);

	//nettest Patch 65: swept player box in the prop LOCAL frame for the per-piece cull (mirror the
	//server World_HullTrace EXACTLY — model_pt = axis.(world-origin)).
	{
		vec3_t ds, de, pcenter, phalf;
		for (k = 0; k < 3; k++) { pcenter[k] = (maxs[k]+mins[k])*0.5f; phalf[k] = (maxs[k]-mins[k])*0.5f; }
		VectorSubtract (start, origin, ds);
		VectorSubtract (end,   origin, de);
		for (k = 0; k < 3; k++)
		{
			float c  = DotProduct(axis[k], pcenter);
			float lh = fabs(axis[k][0])*phalf[0] + fabs(axis[k][1])*phalf[1] + fabs(axis[k][2])*phalf[2];
			float a  = DotProduct(ds, axis[k]) + c;
			float b  = DotProduct(de, axis[k]) + c;
			lmin[k] = (a < b ? a : b) - lh;
			lmax[k] = (a > b ? a : b) + lh;
		}
	}

	VectorClear (besthitnorm);
	nh = usedecomp ? model->numhulls : 1;
	for (h = 0; h < nh; h++)
	{
		int np; vec4_t *pl;
		float enterfrac, nearfrac; qboolean startout, getout;
		if (usedecomp)
		{	//per-piece AABB cull (match the server bit-for-bit: piece AABB unscaled -> *scale).
			const convhull_t *ch = &model->convhulls[h];
			if (lmin[0] > ch->maxs[0]*scale || lmax[0] < ch->mins[0]*scale ||
			    lmin[1] > ch->maxs[1]*scale || lmax[1] < ch->mins[1]*scale ||
			    lmin[2] > ch->maxs[2]*scale || lmax[2] < ch->mins[2]*scale)
				continue;
			np = ch->numplanes; pl = ch->planes;
		}
		else           { np = model->numhullplanes;      pl = model->hullplanes; }
		if (np < 4)
			continue;
		if (!PM_HullClipOne (np, pl, axis, origin, scale, start, end, mins, maxs, &enterfrac, &nearfrac, hitnorm, &startout, &getout))
			continue;
		if (!startout)
		{
			anystart = true;
			if (!getout) anyall = true;
		}
		else if (enterfrac > -1)
		{	//nearest entered piece (min raw enterfrac); use its normal-back-off nearfrac
			if (enterfrac < bestenter)
			{
				bestenter = enterfrac;
				bestnear  = nearfrac;
				VectorCopy (hitnorm, besthitnorm);
				hashit = true;
			}
		}
	}

	if (anystart)
	{
		trace->startsolid = true;
		if (anyall)
			trace->allsolid = true;
		return;
	}
	if (hashit)
	{	//nettest Patch 63: fraction = normal back-off (match server World_HullTrace exactly)
		float efn = (bestnear  < 0) ? 0 : bestnear;
		float eft = (bestenter < 0) ? 0 : bestenter;
		trace->fraction = efn;
		trace->truefraction = eft;
		VectorInterpolate (start, efn, end, trace->endpos);
		VectorCopy (besthitnorm, trace->plane.normal);
		VectorNormalize (trace->plane.normal);
		trace->plane.dist = DotProduct (trace->endpos, trace->plane.normal);
		trace->contents = FTECONTENTS_BODY;
	}
}

static void PM_ModelAxes(const model_t *model, const vec3_t angles, vec3_t axis[3])
{
	if (model->type == mod_alias)
		AngleVectorsMesh (angles, axis[0], axis[1], axis[2]);
	else
		AngleVectors (angles, axis[0], axis[1], axis[2]);
	VectorNegate(axis[1], axis[1]);
}
static qboolean PM_TransformedHullCheckFull (model_t *model, framestate_t *framestate, vec3_t start, vec3_t end, vec3_t player_mins, vec3_t player_maxs, trace_t *trace, vec3_t origin, vec3_t angles, float scale, const vec3_t *axisfor)
{	//axisfor (FTESurf Patch 2724): the axes the rotated branch below would make from these angles, or NULL to make them
	vec3_t		start_l, end_l;
	int i;
	vec3_t		axis[3];

	//nettest Patch 57: a SOLID_PHYSICS_TRIMESH prop with a convex hull uses the SAME hull
	//trace the server does (sv_prop_collision 2, the default) so client prediction matches
	//authority — no glitch-through, no per-triangle FPS dip, correct scale. The SERVERINFO
	//cvar is synced to the client, so both sides pick the same mode.
	if (model && (model->numhullplanes >= 4 || model->numhulls > 0) &&
	    (player_mins[0]!=player_maxs[0] || player_mins[1]!=player_maxs[1] || player_mins[2]!=player_maxs[2]))
	{
		int cm;
		if (!pm_propcol && Sys_IsMainThread())
			pm_propcol = Cvar_Get("sv_prop_collision", "2", CVAR_SERVERINFO, NULL);
		cm = pm_propcol ? pm_propcol->ival : 2;
		if (cm == 3 && (model->numhulls > 0 || model->numhullplanes >= 4))
		{	//convex decomposition (mode 3) — mirror the server's per-submesh union
			PM_HullTrace (model, model->numhulls > 0, origin, angles, scale, start, end, player_mins, player_maxs, trace);
			return true;	//endpos already world-space
		}
		if (cm == 2 && model->numhullplanes >= 4)
		{	//single convex hull (mode 2)
			PM_HullTrace (model, false, origin, angles, scale, start, end, player_mins, player_maxs, trace);
			return true;	//endpos already world-space
		}
	}

	// subtract origin offset
	VectorSubtract (start, origin, start_l);
	VectorSubtract (end, origin, end_l);

	// sweep the box through the model
	if (model && model->funcs.NativeTrace)
	{
		if (angles[0] || angles[1] || angles[2])
		{
			//nettest Patch 64: mirror the server World_TransformedTrace EXACTLY — an alias/IQM
			//model's basis uses r_meshpitch/r_meshroll (AngleVectorsMesh), a brush uses raw. The
			//client previously used raw here while the server applied meshpitch -> a mode-1
			//(sv_prop_collision 1, per-triangle) prediction desync on a pitched prop. Now matched.
			if (!axisfor)
				PM_ModelAxes(model, angles, axis);
			model->funcs.NativeTrace(model, 0, framestate, axisfor?axisfor:(const vec3_t*)axis, start_l, end_l, player_mins, player_maxs, pmove.capsule, MASK_PLAYERSOLID, trace);
		}
		else
		{
			//FTESurf Patch 1713: a moving player's box meets vphysalt, which can be larger than the model
			const model_t *bm = (bih_vphys && model->vphysalt && !VectorEquals(player_mins, player_maxs) &&
				(model->type != mod_alias || bih_vphysmdl)) ? model->vphysalt : model;	//(Patch 1812: likewise)
			for (i = 0; i < 3; i++)
			{
				if (start_l[i]+player_mins[i] > bm->maxs[i] && end_l[i] + player_mins[i] > bm->maxs[i])
					return false;
				if (start_l[i]+player_maxs[i] < bm->mins[i] && end_l[i] + player_maxs[i] < bm->mins[i])
					return false;
			}
			model->funcs.NativeTrace(model, 0, framestate, NULL, start_l, end_l, player_mins, player_maxs, pmove.capsule, MASK_PLAYERSOLID, trace);
		}
	}
	else
	{
		for (i = 0; i < 3; i++)
		{
			if (start_l[i]+player_mins[i] > box_planes[0+i*2].dist && end_l[i] + player_mins[i] > box_planes[0+i*2].dist)
				return false;
			if (start_l[i]+player_maxs[i] < box_planes[1+i*2].dist && end_l[i] + player_maxs[i] < box_planes[1+i*2].dist)
				return false;
		}

		memset (trace, 0, sizeof(trace_t));
		trace->fraction = 1;
		trace->allsolid = true;
		Q1BSP_RecursiveHullCheck (&box_hull, box_hull.firstclipnode, start_l, end_l, MASK_PLAYERSOLID, trace);
	}

	trace->endpos[0] += origin[0];
	trace->endpos[1] += origin[1];
	trace->endpos[2] += origin[2];
	return true;
}

/*
  FTESurf Patch 1714: a physent the move cannot reach is not traced.

  Client prediction replays every unacknowledged command each rendered frame (ping / tick of them: 11-12 at
  150 ms on a 100-tick bhop/ahop map), and each command's traces visit every physent.  Only an axis-aligned
  model had a bounds test (above); a rotated prop or brush went to the full transformed trace every time.
  ahop_coast (43 physents) ran ~7,700 BIH traces a frame moving at 150 ms: prediction 1.9 ms of a 3.1 ms
  frame here, 1.9-2.4 ms of a 3.9-4.5 ms frame on a player's PC.

  The bound is on the trace ORIGIN, not on a world-aligned box: every rotated path turns the box with the model
  or pushes the model's planes out by the box's reach (review 1).  In the model's own frame every claimed leaf is
  capped by axial planes at its box grown by the trace's size (a triangle with area by BIH's caps; a brush by its six
  axial sides, which BIH_Build checks, review 2), and that size on any axis is at most the player box's farthest
  corner from the origin, rho (triangle caps: at most |h| + |c| <= sqrt(2) rho in all).  So a contact needs the
  origin within R + sqrt(3) rho of the physent origin under any angles (R: the geometry box's farthest corner),
  and a segment whose box misses that cube touches nothing: the full check would give no fraction below 1, no
  startsolid/allsolid/inwater, which every caller treats as `false`.

  Claimed: a BIH tree BIH_Build made whose every leaf is a capped triangle or a brush with its six axial sides
  and a finite box (BIH_LeafBounds: their union), with the model's bounds and its .phy tree's (Patch 888).
  PM_REACHSLOP adds a triangle's 4-unit back face (point traces get no caps) and BIH's epsilons.  Everything else
  is traced as before: the convex hull paths (a near-axial hull face may stand in for an axial bevel), Quake/
  GoldSrc hulls (a chosen hull may outgrow the player box), Q2/Q3, Mod_Trace meshes, the box_planes fallback,
  capsules, non-finite input.

  pm_physentcull 0: trace every physent, as before.  1: skip the unreachable (default).  2: decide, but trace
  them anyway and count any that did touch (must stay 0): pm_physentstats.
*/
#define PM_REACHSLOP 10	//units: a triangle's 4-unit back face, a brush side up to a unit off its box, epsilons
static unsigned int pm_pec_traced, pm_pec_culled, pm_pec_checked, pm_pec_bad;
extern qboolean BIH_LeafBounds (const model_t *mod, vec3_t mins, vec3_t maxs);	//com_bih.c
static qboolean PM_GrowReach (vec3_t reach, const vec3_t mins, const vec3_t maxs)
{	//false on a non-finite bound: max() would drop it and shrink the reach (review 2)
	int i;
	for (i = 0; i < 3; i++)
	{
		if (!isfinite(mins[i]) || !isfinite(maxs[i]))
			return false;
		reach[i] = max(reach[i], max(fabs(mins[i]), fabs(maxs[i])));
	}
	return true;
}
//FTESurf Patch 2724: the box of everything a box trace of the player's size can meet in this model, in its own frame: the
//claims of PM_PhysentOutOfReach below, which says why each is made. False: no claim.
static qboolean PM_AddLeafBox (const model_t *model, vec3_t mins, vec3_t maxs)
{
	vec3_t lo, hi;
	int i;
	if (model->loadstate != MLS_LOADED || !BIH_LeafBounds(model, lo, hi))
		return false;
	for (i = 0; i < 3; i++)
	{
		if (!isfinite(lo[i]) || !isfinite(hi[i]) || !isfinite(model->mins[i]) || !isfinite(model->maxs[i]))
			return false;
		mins[i] = min(mins[i], min(lo[i], model->mins[i]));
		maxs[i] = max(maxs[i], max(hi[i], model->maxs[i]));
	}
	return true;
}
static qboolean PM_PhysentBox (const model_t *model, vec3_t mins, vec3_t maxs)
{
	if (model->numhullplanes >= 4 || model->numhulls > 0)
		return false;	//(a point-sized player box would not use the hulls; it only loses the skip)
	VectorSet(mins, 99999999, 99999999, 99999999);
	VectorSet(maxs, -99999999, -99999999, -99999999);
	return PM_AddLeafBox(model, mins, maxs) && (!model->phyfixed || PM_AddLeafBox(model->phyfixed, mins, maxs)) &&
		(!model->vphysalt || PM_AddLeafBox(model->vphysalt, mins, maxs));
}
static qboolean PM_PhysentOutOfReach (model_t *model, const vec3_t start, const vec3_t end, const vec3_t player_mins, const vec3_t player_maxs, const vec3_t origin, float scale)
{
	vec3_t reach = {0, 0, 0}, mins, maxs, pr = {0, 0, 0};
	float r, rho, lo, hi;
	int i;

	if (!model || model->loadstate != MLS_LOADED || pmove.capsule)
		return false;
	for (i = 0; i < 3; i++)
		if (!isfinite(start[i]) || !isfinite(end[i]) || !isfinite(origin[i]) || !isfinite(player_mins[i]) || !isfinite(player_maxs[i]))
			return false;
	//the convex hull paths of PM_TransformedHullCheckFull are not claimed (review 2: Mod_AddHullBevels may keep a
	//near-axial face in place of an axial bevel, so the box does not cap the hull exactly)
	if ((player_mins[0]!=player_maxs[0] || player_mins[1]!=player_maxs[1] || player_mins[2]!=player_maxs[2]) &&
		(model->numhullplanes >= 4 || model->numhulls > 0))
		return false;
	if (!BIH_LeafBounds(model, mins, maxs))
		return false;	//not a tree BIH_Build made and could bound: no claim
	if (!PM_GrowReach(reach, mins, maxs) || !PM_GrowReach(reach, model->mins, model->maxs))
		return false;
	if (model->phyfixed)
	{	//bih_phyfix may walk the .phy tree instead (Patch 888)
		if (model->phyfixed->loadstate != MLS_LOADED || !BIH_LeafBounds(model->phyfixed, mins, maxs) ||
			!PM_GrowReach(reach, mins, maxs) || !PM_GrowReach(reach, model->phyfixed->mins, model->phyfixed->maxs))
			return false;
	}
	if (model->vphysalt)
	{	//bih_vphys may walk the vcollide tree instead (Patch 1713); its pieces' axial sides sit at their margin-grown boxes
		if (model->vphysalt->loadstate != MLS_LOADED || !BIH_LeafBounds(model->vphysalt, mins, maxs) ||
			!PM_GrowReach(reach, mins, maxs) || !PM_GrowReach(reach, model->vphysalt->mins, model->vphysalt->maxs))
			return false;
	}
	PM_GrowReach(pr, player_mins, player_maxs);	//finite: checked above
	r = sqrt(DotProduct(reach, reach)) * max(1, scale);
	rho = sqrt(DotProduct(pr, pr));
	if (!(r > 0) || !isfinite(r) || !isfinite(rho) || 2*rho > BIH_CLAIMREACH)
		return false;
	r += 1.7320508f * rho + PM_REACHSLOP;
	for (i = 0; i < 3; i++)
	{
		lo = min(start[i], end[i]) - origin[i];
		hi = max(start[i], end[i]) - origin[i];
		if (lo > r || hi < -r)
			return true;
	}
	return false;
}
//FTESurf Patch 1733: may this physent touch anything the move asked (P1714's exact reject with the query origins as
//the sweep and the player-box union as the box; a model-less physent's own axial box, grown by a unit, against the
//swept union)? false only when it cannot.
qboolean PM_PhysentReachesBox (const physent_t *pe, const vec3_t omins, const vec3_t omaxs, const vec3_t bmins, const vec3_t bmaxs)
{
	float s, lo, hi;
	int i;
	if (!(omins[0] <= omaxs[0] && omins[1] <= omaxs[1] && omins[2] <= omaxs[2]))
		return false;	//nothing was asked
	if (pe->model)
		return !PM_PhysentOutOfReach(pe->model, omins, omaxs, bmins, bmaxs, pe->origin, pe->scale);
	s = max(1, pe->scale);
	for (i = 0; i < 3; i++)
	{
		lo = pe->origin[i] + pe->mins[i] * s - 1;
		hi = pe->origin[i] + pe->maxs[i] * s + 1;
		if (!isfinite(lo) || !isfinite(hi) || !isfinite(omins[i] + bmins[i]) || !isfinite(omaxs[i] + bmaxs[i]))
			return true;
		if (lo > omaxs[i] + bmaxs[i] || hi < omins[i] + bmins[i])
			return false;
	}
	return true;
}
static void PM_PhysentCheckSkip (const model_t *model, const vec3_t origin, const vec3_t start, const vec3_t end, qboolean hit, const trace_t *trace)
{	//pm_physentcull 2: what a skipped trace found
	pm_pec_checked++;
	if (hit && (trace->fraction < 1 || trace->startsolid || trace->allsolid || trace->inwater))
	{
		if (pm_pec_bad++ < 8)
			Con_Printf(CON_WARNING "pm_physentcull: %s at %g %g %g touched (fraction %g%s%s) from %g %g %g to %g %g %g\n",
				model->name, origin[0], origin[1], origin[2], trace->fraction, trace->startsolid ? " startsolid" : "",
				trace->allsolid ? " allsolid" : "", start[0], start[1], start[2], end[0], end[1], end[2]);
	}
}
static qboolean PM_TransformedHullCheck (model_t *model, framestate_t *framestate, vec3_t start, vec3_t end, vec3_t player_mins, vec3_t player_maxs, trace_t *trace, vec3_t origin, vec3_t angles, float scale)
{
	qboolean hit, onmain = Sys_IsMainThread();
	if (pm_physentcull.ival && PM_PhysentOutOfReach(model, start, end, player_mins, player_maxs, origin, scale))
	{
		if (pm_physentcull.ival < 2)
		{
			if (onmain)
				pm_pec_culled++;
			return false;
		}
		hit = PM_TransformedHullCheckFull(model, framestate, start, end, player_mins, player_maxs, trace, origin, angles, scale, NULL);
		if (onmain)
			PM_PhysentCheckSkip(model, origin, start, end, hit, trace);
		return hit;
	}
	if (onmain)
		pm_pec_traced++;
	return PM_TransformedHullCheckFull(model, framestate, start, end, player_mins, player_maxs, trace, origin, angles, scale, NULL);
}

/*
  FTESurf Patch 2724: what the check above works out again for every trace, kept per physent.

  Pushing forward against bhop_canals' spawn ran 6,300 of these a frame, 1.7 ms of a 3.2 ms frame. Three quarters were
  model checks that touched nothing: P1714's bound is a cube about the physent's origin, which a long turned prop fills with
  mostly empty space, and each one made the prop's axes (six sines and cosines) and its reach again.

  The bound here is P1714's own argument kept in the model's frame instead of turned into a cube: every claimed leaf is
  capped by axial planes at its box grown by the trace's size, at most sqrt(2) rho on an axis, so a contact needs the trace
  origin inside the model's box grown by that (sqrt(3) rho + PM_REACHSLOP, as there) along each of the model's axes.
  Whatever that keeps gets the same trace from the same axes. pm_physentcull 2 re-traces what this skips too.

  Kept until the physent's model, angles or scale, r_meshpitch/r_meshroll or any model's collision (BIH_CollisionEpoch: a
  load, a purge, a rebuilt tree) changes. Two to a slot: a listen server's own moves list other physents. Main thread only.
*/
extern cvar_t r_meshpitch, r_meshroll;
extern int BIH_CollisionEpoch(void);
typedef struct
{
	const model_t *model;
	unsigned int gen;		//0: nothing kept
	float scale;
	vec3_t angles;
	qbyte claim, turned;
	vec3_t mins, maxs;		//PM_PhysentBox, at the scale
	vec3_t axis[3];
} physentkeep_t;
static physentkeep_t pm_keep[MAX_PHYSENTS][2];
static qbyte pm_keeplast[MAX_PHYSENTS];
static struct
{
	float meshpitch, meshroll;
	int epoch;
	vec3_t mins, maxs;		//the player box `grow` is of
	float grow;				//how far outside a model's box the trace origin can be and still meet it; <0: no claim for this box
} pm_keepkey;
static unsigned int pm_keepgen;
static physentkeep_t *PM_PhysentKeep (const physent_t *pe, size_t n)
{
	physentkeep_t *k = &pm_keep[n][pm_keeplast[n]];
	int i, tries;
	float s;
	for (tries = 0; tries < 2; tries++, k = &pm_keep[n][pm_keeplast[n] ^= 1])
		if (k->gen == pm_keepgen && k->model == pe->model && k->scale == pe->scale && !memcmp(k->angles, pe->angles, sizeof(vec3_t)))
			return k;
	k = &pm_keep[n][pm_keeplast[n] ^= 1];	//the one not used last
	k->gen = pm_keepgen;
	k->model = pe->model;
	k->scale = pe->scale;
	VectorCopy(pe->angles, k->angles);
	k->turned = pe->angles[0] || pe->angles[1] || pe->angles[2];
	if (k->turned)
		PM_ModelAxes(pe->model, pe->angles, k->axis);
	k->claim = PM_PhysentBox(pe->model, k->mins, k->maxs) && isfinite(pe->scale);
	for (i = 0, s = max(1, pe->scale); i < 3 && k->claim; i++)
	{
		k->mins[i] = min(k->mins[i], k->mins[i]*s);
		k->maxs[i] = max(k->maxs[i], k->maxs[i]*s);
	}
	return k;
}
static qboolean PM_PhysentHullCheck (const physent_t *pe, vec3_t start, vec3_t end, trace_t *trace)
{
	size_t n = pe - pmove.physents;
	model_t *model = pe->model;
	physentkeep_t *k;
	vec3_t a, b;
	float da, db;
	int i;
	qboolean hit;

	if (!pm_physentcull.ival || !model || n >= MAX_PHYSENTS || !Sys_IsMainThread() ||
		!isfinite(start[0]+start[1]+start[2]+end[0]+end[1]+end[2]+pe->origin[0]+pe->origin[1]+pe->origin[2]))
		return PM_TransformedHullCheck(model, PE_FRAMESTATE, start, end, pmove.player_mins, pmove.player_maxs, trace, (float*)pe->origin, (float*)pe->angles, pe->scale);

	if (!pm_keepgen || pm_keepkey.epoch != BIH_CollisionEpoch() ||
		pm_keepkey.meshpitch != r_meshpitch.value || pm_keepkey.meshroll != r_meshroll.value)
	{
		pm_keepkey.meshpitch = r_meshpitch.value;
		pm_keepkey.meshroll = r_meshroll.value;
		pm_keepkey.epoch = BIH_CollisionEpoch();
		if (!++pm_keepgen)
		{
			memset(pm_keep, 0, sizeof(pm_keep));
			pm_keepgen = 1;
		}
	}
	if (memcmp(pm_keepkey.mins, pmove.player_mins, sizeof(vec3_t)) || memcmp(pm_keepkey.maxs, pmove.player_maxs, sizeof(vec3_t)) || !pm_keepkey.grow)
	{
		vec3_t pr = {0, 0, 0};
		float rho = PM_GrowReach(pr, pmove.player_mins, pmove.player_maxs) ? sqrt(DotProduct(pr, pr)) : BIH_CLAIMREACH;
		VectorCopy(pmove.player_mins, pm_keepkey.mins);
		VectorCopy(pmove.player_maxs, pm_keepkey.maxs);
		pm_keepkey.grow = (2*rho <= BIH_CLAIMREACH) ? 1.7320508f * rho + PM_REACHSLOP : -1;
	}

	k = PM_PhysentKeep(pe, n);
	if (k->claim && pm_keepkey.grow > 0 && !pmove.capsule)
	{
		float grow = pm_keepkey.grow;
		VectorSubtract(start, pe->origin, a);
		VectorSubtract(end, pe->origin, b);
		for (i = 0; i < 3; i++)
		{
			da = k->turned ? DotProduct(a, k->axis[i]) : a[i];
			db = k->turned ? DotProduct(b, k->axis[i]) : b[i];
			if ((da > k->maxs[i]+grow && db > k->maxs[i]+grow) || (da < k->mins[i]-grow && db < k->mins[i]-grow))
				break;
		}
		if (i < 3)
		{
			if (pm_physentcull.ival < 2)
			{
				pm_pec_culled++;
				return false;
			}
			hit = PM_TransformedHullCheckFull(model, PE_FRAMESTATE, start, end, pmove.player_mins, pmove.player_maxs, trace, (float*)pe->origin, (float*)pe->angles, pe->scale, NULL);
			PM_PhysentCheckSkip(model, pe->origin, start, end, hit, trace);
			return hit;
		}
	}
	pm_pec_traced++;
	return PM_TransformedHullCheckFull(model, PE_FRAMESTATE, start, end, pmove.player_mins, pmove.player_maxs, trace, (float*)pe->origin, (float*)pe->angles, pe->scale,
		k->turned ? (const vec3_t*)k->axis : NULL);
}
void PM_PhysentStats_f (void)
{
	Con_Printf("pm_physentcull %i: %u traced, %u skipped, %u skipped-but-checked, %u of those touched (must be 0)\n",
		pm_physentcull.ival, pm_pec_traced, pm_pec_culled, pm_pec_checked, pm_pec_bad);
	pm_pec_traced = pm_pec_culled = pm_pec_checked = pm_pec_bad = 0;
}


//a portal is flush with a world surface behind it.
//this causes problems. namely that we can't pass through the portal plane if the bsp behind it prevents out origin from getting through.
//so if the trace was clipped and ended infront of the portal, continue the trace to the edges of the portal cutout instead.
/*
  FTESurf Patch 206.  The quietest failure in the portal path, made audible.

  When this window refuses, NOTHING downstream can report it, and that is not an
  oversight in the logging -- it is structural.  A refused carve leaves the world
  trace stopping the player's BOX short of the plane, while the portal's own
  point trace only reaches the aperture AT the plane; the box trace therefore has
  the smaller fraction and wins the comparison in PM_PlayerTrace, so total.entnum
  stays 0 (the world).  PM_PlayerTracePortals' `if (impact->isportal)` is never
  entered, camera_transform is never called, and BOTH of Patch 203's refusal
  prints -- written precisely to catch this -- are unreachable.  The player just
  stops, silently, and every log says nothing at all.

  TWO filters, and the first one is not optional.  AddPortalsToPmove adds EVERY
  portal on the map to every move regardless of distance (sv_user.c:7158-7197) --
  that is deliberate, it is what makes the exit-side carve possible -- so this
  function runs eighteen times per trace on surf_kitsune and seventeen of those
  are doors thousands of units away refusing by thousands of units.  Reporting
  those buries the one that matters: the first run of this printed 18 lines per
  trace and several thousand lines per second.  Only a near miss is a diagnosis.

  The second is printing on change rather than per frame, the way
  Surf_VoidVisReport does: a player leaning on a doorway generates the same line
  hundreds of times a second, and a diagnostic that floods gets turned off.
*/
#define PM_PORTALREPORTDIST 256
static void PM_PortalCSGReport(int entnum, int plane, float miss)
{
	static const char *edge[6] = {"in front of it", "behind it", "past its right edge",
	                              "past its left edge", "above it", "below it"};
	/* Keyed PER DOOR, not one slot for the lot.  A single last-seen slot looks
	   right and is defeated by the commonest case there is: two doorways in
	   reach of the same trace alternate, each counting as "a change" from the
	   other, and the line prints hundreds of times a second anyway.

	   PATCH 208 CORRECTS THE FIX FOR THAT, which claimed "a collision costs one
	   extra line, never a missed diagnosis".  It costs an unbounded number of
	   lines, because a collision does not happen once -- it happens on every
	   trace, forever, and it is exactly the alternation the single slot was
	   replaced to cure.  Sixteen slots hashed as entnum&15 alias every pair of
	   doors sixteen apart, and surf_kitsune's entry hall has FOUR such doors in
	   range at once: 1 with 17, and 3 with 19.  Standing still in front of them
	   wrote about a thousand lines per door in one screenshot's worth of time,
	   dragged the game to 0.9 fps, and cost a verification run.

	   So: linear probing, which gives distinct entities distinct slots outright
	   instead of hoping they do not collide.  A full table (more doors in range
	   at once than there are slots) degrades to overwriting at the hash, i.e. to
	   the old behaviour, which is the right floor to fall back to.

	   The threshold is the other half.  At one unit, WALKING toward a door is a
	   change every single tick -- 250 u/s is 2.5 units a tick -- so the approach
	   floods even with the table behaving.  Eight units bounds one approach to
	   at most PM_PORTALREPORTDIST/8 lines per door while still printing the
	   refusal itself exactly, which is the line anyone is reading this for. */
	#define PM_PORTALREPORTSLOTS 64
	#define PM_PORTALREPORTDELTA 8
	static int   lastplane[PM_PORTALREPORTSLOTS];
	static float lastmiss[PM_PORTALREPORTSLOTS];
	static int   lastent[PM_PORTALREPORTSLOTS];	//0 == free; a portal is never entity 0
	int slot, probe, i;

	if (plane < 0 || plane > 5)
		return;
	if (-miss > PM_PORTALREPORTDIST)
		return;		//a door on the other side of the map, not a diagnosis

	slot = probe = (unsigned int)entnum % PM_PORTALREPORTSLOTS;
	for (i = 0; i < PM_PORTALREPORTSLOTS; i++)
	{
		probe = (slot + i) % PM_PORTALREPORTSLOTS;
		if (!lastent[probe] || lastent[probe] == entnum)
			break;		//free slot, or this door's own slot
	}
	if (i == PM_PORTALREPORTSLOTS)
		probe = slot;	//table full: overwrite at the hash rather than lose the report
	slot = probe;

	if (lastent[slot] == entnum && lastplane[slot] == plane &&
		fabs(miss - lastmiss[slot]) < PM_PORTALREPORTDELTA)
		return;
	lastent[slot] = entnum;
	lastplane[slot] = plane;
	lastmiss[slot] = miss;

	Con_DPrintf("portal %i: aperture refused, %s by %.1f units\n",
		entnum, edge[plane], -miss);
}


/*FTESurf Patch 2835: AngleVectors of a portal, which every trace asks for each portal it might meet and which only turn
  with one. By the bits of the angles, so the answer is the one it would have computed.*/
void PM_PortalAxes(const vec3_t angles, vec3_t f, vec3_t r, vec3_t u)
{
	static FTE_TLS struct { vec3_t angles, axis[3]; qboolean valid; } memo[32];
	unsigned int b[3], h;
	memcpy(b, angles, sizeof(b));
	h = b[0]*2654435761u ^ b[1]*2246822519u ^ b[2]*3266489917u;
	h = (h ^ (h >> 15)) >> 7 & 31;
	if (!memo[h].valid || memcmp(memo[h].angles, b, sizeof(b)))
	{
		memcpy(memo[h].angles, b, sizeof(b));
		AngleVectors(angles, memo[h].axis[0], memo[h].axis[1], memo[h].axis[2]);
		memo[h].valid = true;
	}
	VectorCopy(memo[h].axis[0], f);
	if (r)
		VectorCopy(memo[h].axis[1], r);
	if (u)
		VectorCopy(memo[h].axis[2], u);
}

/* Patch 3063: a door cuts away what lies BEHIND its plane. The ground, a pillar or a ledge before it stays solid, so the
 * world is asked once more, only with what of the box is in front of the plane and inside the opening. Nothing solid there:
 * the cut stays as it always was, to the bit. The way is taken in stretches, each as far as the next place where a side of
 * the box passes a border: a side is cut either all along a stretch or not at all. A cut side stands still at its border,
 * so that part of the box grows or shrinks; the smallest it gets, moved along and also held still at the border, covers it.
 * to: how far of the way the door forgives.
 * 0: nothing in the way (or the door faces along no axis of the map: its front part is no box), 1: *hit, -1: already in solid. */
#define PM_DOOR_FRONT	(6/32.0f)	//in front begins here: the cut's 4/32, the 1/32 its rest starts further on, 1/32 of air
#define PM_DOOR_EDGE	(3/64.0f)	//a floor or wall level with the opening's edge is not inside it
#define PM_DOOR_TOUCH	(1/128.0f)	//less than this is a touch: a few of the last bits of a place far out in the map
#define PM_DOOR_AHEAD	16
static int PM_DoorFront(const physent_t *door, vec4_t *planes, const float *trmin, const float *trmax, const vec3_t start, const vec3_t end, float to, trace_t *hit)
{
	physent_t *world = &pmove.physents[0];
	const float *f = planes[1], *r = planes[3], *u = planes[5];
	const int k = fabsf(f[0]) > 0.99999f ? 0 : fabsf(f[1]) > 0.99999f ? 1 : 2;
	float back[2], half = 0.5f * (trmax[k] - trmin[k]), from = 0, next, first;
	vec3_t low, high, mins, maxs, less, more, a, b, p, q, still;
	int i, leg, legs, held;
	qboolean met;
	trace_t tr;

	if (fabsf(f[k]) <= 0.99999f || !world->model || world->model->loadstate != MLS_LOADED)
		return 0;
	for (i = 0; i < 2; i++)
		back[i] = f[k] > 0 ? (i ? end : start)[k] + trmin[k] - door->origin[k] : door->origin[k] - (i ? end : start)[k] - trmax[k];
	if (min(back[0], back[1]) >= PM_DOOR_FRONT)
		return 0;
	if (back[0] > PM_DOOR_FRONT)
		from = (back[0] - PM_DOOR_FRONT) / (back[0] - back[1]);
	if (back[1] < -half && back[1] < back[0])	//no further than to where his middle passes the plane
		to = min(to, max(0, (back[0] + half) / (back[0] - back[1])));
	if (from > to)
		return 0;	//he is not at the door within what it forgives
	for (i = 0; i < 3; i++)
	{
		float edge = fabsf(r[i]) * door->portalhalf[0] + fabsf(u[i]) * door->portalhalf[1] - PM_DOOR_EDGE;
		low[i] = i != k ? door->origin[i] - edge : f[k] > 0 ? door->origin[k] + PM_DOOR_FRONT : -INFINITY;
		high[i] = i != k ? door->origin[i] + edge : f[k] > 0 ? INFINITY : door->origin[k] - PM_DOOR_FRONT;
	}

	for (;; from = next)
	{
		next = to;
		for (i = 0; i < 3; i++)
			if (start[i] != end[i])
			{
				float at = (low[i] - trmin[i] - start[i]) / (end[i] - start[i]);
				if (at > from + 1e-5f && at < next)
					next = at;
				at = (high[i] - trmax[i] - start[i]) / (end[i] - start[i]);
				if (at > from + 1e-5f && at < next)
					next = at;
			}
		VectorInterpolate(start, from, end, a);
		VectorInterpolate(start, next, end, b);

		held = 0;
		legs = 8;
		for (i = 0; i < 3; i++)
		{
			float middle = 0.5f * (a[i] + b[i]);
			mins[i] = trmin[i];
			maxs[i] = trmax[i];
			still[i] = max(a[i], b[i]);
			if (middle + trmax[i] > high[i])
			{
				maxs[i] = high[i] - still[i];
				held |= (a[i] != b[i]) << i;
			}
			if (middle + trmin[i] < low[i])
			{
				still[i] = min(a[i], b[i]);
				mins[i] = low[i] - still[i];
				held |= (a[i] != b[i]) << i;
			}
			if (mins[i] >= maxs[i])
				legs = 0;	//nothing of him is in front here
		}
		first = 1;
		for (leg = 0; leg < legs; leg++)
		{
			if (leg & ~held)
				continue;
			for (i = 0; i < 3; i++)
			{
				p[i] = (leg & (1<<i)) ? still[i] : a[i];
				q[i] = (leg & (1<<i)) ? still[i] : b[i];
			}
			if (leg && VectorEquals(p, q))
				continue;
			bih_turnback = 1;	//this box is not square
			met = PM_TransformedHullCheckFull(world->model, PE_FRAMESTATE, p, q, mins, maxs, &tr, world->origin, world->angles, world->scale, NULL);
			if (met && (tr.startsolid || tr.allsolid) && !VectorEquals(start, end))
			{	//a move that begins in it, or that only touches it to the last bit: then he may slide and leave, but come no nearer,
				//so look further along. Not for a place, or he would be let out a little inside a pillar
				for (i = 0; i < 3; i++)
				{
					less[i] = mins[i] + PM_DOOR_TOUCH;
					more[i] = maxs[i] - PM_DOOR_TOUCH;
					q[i] = p[i] + PM_DOOR_AHEAD * (q[i] - p[i]);
				}
				met = less[0] < more[0] && less[1] < more[1] && less[2] < more[2] &&
					PM_TransformedHullCheckFull(world->model, PE_FRAMESTATE, p, q, less, more, &tr, world->origin, world->angles, world->scale, NULL);
				tr.fraction *= PM_DOOR_AHEAD;
			}
			bih_turnback = 0;
			if (!met)
				continue;
			if (tr.startsolid || tr.allsolid)
				return -1;
			if (tr.fraction < first)
			{
				first = tr.fraction;
				*hit = tr;
			}
		}
		if (first < 1)
		{
			hit->fraction = from + (next - from) * first;
			return 1;
		}
		if (next >= to)
			return 0;
	}
}

static void PM_PortalCSG(physent_t *portal, int entnum, float *trmin, float *trmax, vec3_t start, vec3_t end, trace_t *trace)
{
	vec4_t planes[7];	//far, near, right, left, up, down; 6: the feet against the bottom edge (P756)
	int plane;
	vec3_t worldpos;
	vec3_t center;		//P203: the aperture's centre, world space
	vec3_t halfsize;	//P203: the aperture's half-extents, on world axes
	float hwidth, hheight;	//P203: those half-extents along the portal's own right and up
	int hitplane = -1;
	float bestfrac;
	vec3_t movedir;		//P214: which way this trace is trying to go
	qboolean linked = movevars.physicsmode == PHYSMODE_SOURCE && movevars.sourceversion >= 4 && portal->portalhalf[0] > 0;
	qboolean wasstartsolid = trace->startsolid;
	vec3_t botcorner;	//P216: the player box's lowest corner along the aperture's up
	float aperturebottom;	//P216: the opening's own bottom edge, with no box slop on it
	qboolean rolled, jambs;
	float feetdist;
	// Contact portals are in front of their surface; they never carve a brush.
	if (portal->isportal == PM_PORTAL_CONTACT)
		return;
	//only run this code if we impacted on the portal's parent.
	if (trace->fraction == 1 && !trace->startsolid)
		return;

	if (trace->startsolid)
		VectorCopy(start, worldpos);	//make sure we use a sane valid position.
	else
		VectorCopy(trace->endpos, worldpos);

	//determine the csg area. normals should be facing in
	PM_PortalAxes(portal->angles, planes[1], planes[3], planes[5]);
	VectorNegate(planes[1], planes[0]);
	VectorNegate(planes[3], planes[2]);
	VectorNegate(planes[5], planes[4]);

	/* ---- FTESurf Patch 203, gap G2: the window, from the portal's own bounds ----

	   This function is what lets a player walk THROUGH a portal that is flush
	   against a wall: it carves the world behind the aperture out of the trace.
	   It was carving a fixed box -- portalradius 128, halved to 64, then shrunk
	   by a hardcoded 24 on each side plane -- so the accepted region was +-40
	   about the portal ORIGIN along right and up, for every portal in existence.

	   That cannot reach the player.  The origin of a linked_portal_door is the
	   CENTRE of its rectangle; a player's origin is at the FEET.  For an 88-tall
	   door standing on the floor the feet are 44 below centre, 44 > 40, so the up
	   plane rejected, the function took its `return; //end is already outside`, the
	   wall stayed solid, and the movement then shoved the player up to 16 units
	   every tick they stood in the doorway.  The portal was unusable on foot.

	   Two changes.  The window now comes from the entity's own mins/maxs -- which
	   Patch 203's other half finally copies into the physent -- projected onto the
	   portal's local right and up.  QC bounds are world-axis-aligned, so the
	   projection is exact at 0/90/180/270 yaw and conservative in between; that is
	   the same limitation the box trace in PM_PlayerTrace carries, and it is stated
	   in both places rather than pretended away.

	   The other is the +=24.  Its intent is right -- the player's box must be
	   entirely inside the aperture before we dare carve the world -- but the corner
	   it wants is the box's MINIMUM support along the plane normal, and both 24 and
	   the commented-out DotProduct(nearest, ...) use the MAXIMUM.  With a hull of
	   (-16,-16,0)..(16,16,72) the difference is the whole disagreement: the maximum
	   reading demands the player's feet be 28..44 above the door's centre, i.e.
	   floating; the minimum reading gives feet in [floor, floor+16], which is a
	   72-tall player fitting inside an 88-tall hole and is the answer.

	   Note that only the four SIDE planes move.  Planes 0 and 1 stay anchored on
	   portal->origin: that pair is the portal PLANE, the thing camera_transform
	   mirrors about and the thing whose crossing sets trace->entnum below, and it
	   does not belong to the box. */
	for (plane = 0; plane < 3; plane++)
	{
		center[plane] = portal->origin[plane] + (portal->mins[plane] + portal->maxs[plane]) * 0.5;
		halfsize[plane] = (portal->maxs[plane] - portal->mins[plane]) * 0.5;
		if (halfsize[plane] < 0)
			halfsize[plane] = 0;
	}
	hwidth  = fabs(planes[3][0])*halfsize[0] + fabs(planes[3][1])*halfsize[1] + fabs(planes[3][2])*halfsize[2];
	hheight = fabs(planes[5][0])*halfsize[0] + fabs(planes[5][1])*halfsize[1] + fabs(planes[5][2])*halfsize[2];
	if (linked)
	{
		vec3_t approach;
		// A one-way door is not a hole from behind. Legitimate exits are
		// nudged in front, where the overlapping hull must still be carved.
		for (plane = 0; plane < 3; plane++)
			approach[plane] = start[plane] + (trmin[plane] + trmax[plane]) * 0.5f - portal->origin[plane];
		if (DotProduct(approach, planes[1]) < -(1/32.0f))
			return;
		hwidth = portal->portalhalf[0];
		hheight = portal->portalhalf[1];
		VectorCopy(portal->origin, center);
	}
	if (hwidth <= 0 || hheight <= 0)
	{	//no usable bounds. fall back to the pre-P203 fixed window so anything that
		//reached here without them behaves exactly as it did before.
		hwidth = hheight = 128/2;
		VectorCopy(portal->origin, center);
	}

	planes[0][3] = DotProduct(portal->origin, planes[0]) - (4.0/32);
	planes[1][3] = DotProduct(portal->origin, planes[1]) - (4.0/32);	//an epsilon beyond the portal. this needs to cover funny angle differences
	planes[2][3] = DotProduct(center, planes[2]) - hwidth;
	planes[3][3] = DotProduct(center, planes[3]) - hwidth;
	planes[4][3] = DotProduct(center, planes[4]) - hheight;
	planes[5][3] = DotProduct(center, planes[5]) - hheight;

	/* ---- FTESurf Patch 216: keep the opening's OWN bottom edge ----
	   The loop below offsets every side plane by some corner of the player's box,
	   which is right for deciding whether they line up with the hole and wrong for
	   deciding where the hole is.  This is the line the doorway FLOOR sits on, and
	   no amount of player height may be allowed to move it. */
	aperturebottom = planes[5][3];
	// A quarter-turn puts the floor on a RIGHT edge, not local -up.
	// Use the four actual supports for both stationary and swept tests. A
	// backed wall may be carved along the normal, never through the rim.
	rolled = linked && movevars.sourceversion >= 20 && fabs(planes[3][2]) > 0.99999f;
	// An upright doorway can cut the backing wall but not the two
	// perpendicular corridor walls. Keep P206's vertical jump clearance.
	jambs = linked && movevars.sourceversion >= 21 && fabs(planes[5][2]) > 0.99999f;
	for (plane = 0; plane < 3; plane++)
		botcorner[plane] = (planes[5][plane] >= 0) ? trmin[plane] : trmax[plane];
	VectorCopy(planes[5], planes[6]);
	planes[6][3] = aperturebottom - DotProduct(botcorner, planes[6]);

	//if we're actually inside the csg region
	for (plane = 0; plane < 6; plane++)
	{
		vec3_t corner;
		float d = DotProduct(worldpos, planes[plane]);
		int k;
		if (!plane)
		{	//front plane gets further away with size: the box need only TOUCH the
			//portal plane to count, so expand by its support along this normal.
			for (k = 0; k < 3; k++)
				corner[k] = (planes[plane][k]>=0)?trmax[k]:trmin[k];
			planes[plane][3] -= DotProduct(corner, planes[plane]);
		}
		else if (plane == 1 && linked)
		{
			// Keep the hole carved while the upright hull overlaps the plane.
			for (k = 0; k < 3; k++)
				corner[k] = planes[plane][k] >= 0 ? trmax[k] : trmin[k];
			planes[plane][3] -= DotProduct(corner, planes[plane]);
		}
		else if (plane>1)
		{	/* ---- FTESurf Patch 206: the side planes test the box's CENTRE ----

			   P203 used the box's MINIMUM support here, which spells "the whole
			   player must be inside the aperture".  That reading is defensible
			   and it is unplayable: an 88-tall opening minus a 72-tall standing
			   hull leaves SIXTEEN UNITS of freedom, sitting at the bottom of the
			   opening.  On surf_kitsune, whose apertures span z 860..948, the
			   accepted band for the feet was [860, 876].  The ducked hull is 54
			   tall, which widens it to [860, 894] -- and that is the entire
			   reason the doors could only be entered by crouch-jumping, which is
			   how the user found it.  P203's own test fixture set a +50 u/s lift
			   specifically so the feet would arrive at ~870, the middle of the
			   band, and its comment says so: the measurement was built to land
			   inside the thing it was measuring.

			   The centre is the honest test.  Your middle is in the hole, so you
			   are going through the hole.  The band becomes
			   [824, 912]: the whole doorway.

			   It is safe to let half the box sit inside the wall during a
			   crossing because the EXIT carves symmetrically -- this same
			   function is applied to the arrival from PM_TestPlayerPosition's
			   fallback below, so a landing that is partly inside the exit wall is
			   accepted for exactly the same reason the departure was.

			   Planes 0 and 1 are deliberately untouched: that pair is the portal
			   PLANE, the thing camera_transform mirrors about, and it does not
			   belong to the box. */
			for (k = 0; k < 3; k++)
				corner[k] = (rolled || (jambs && plane <= 3)) ? (planes[plane][k] >= 0 ? trmin[k] : trmax[k]) : (trmin[k] + trmax[k]) * 0.5;
			planes[plane][3] -= DotProduct(corner, planes[plane]);
		}
		if (d - planes[plane][3] >= 0)
			continue;	//endpos is inside
		else
		{
			PM_PortalCSGReport(entnum, plane, d - planes[plane][3]);
			return;		//end is already outside
		}
	}
	//yup, we're inside, the trace shouldn't end where it actually did
	bestfrac = 1;
	hitplane = -1;
	for (plane = 0; plane < 6; plane++)
	{
		float ds = DotProduct(start, planes[plane]) - planes[plane][3];
		float de = DotProduct(end, planes[plane]) - planes[plane][3];
		float frac;
		if ((ds >= 0 || (rolled && plane >= 2 && ds >= -(1/32.0) && de < ds)) && de < 0)
		{
			frac = (ds - (1/32.0)) / (ds - de);
			if (frac < bestfrac)
			{
				if (frac < 0)
					frac = 0;
				hitplane = plane;
				bestfrac = frac;
				/* No VectorInterpolate here any more.  It was writing trace->endpos
				   from inside the search, so the `return` below could leave a trace
				   whose endpos had moved but whose fraction had not -- and the value
				   was overwritten unconditionally further down anyway.  The winning
				   fraction is all this loop needs to produce. */
			}
		}
	}
	/* FTESurf Patch 756, mover 5: the bottom edge also bounds the SWEEP. A
	   walker crosses on the centre plane with half the hull still in the wall
	   behind the exit, so every trace starts in solid and was carved down
	   through the sill: the ground probe found nothing and gravity's move ended
	   inside the real floor, which the move check refused every tick. Only an
	   upright door's bottom edge is a floor; tilted doors keep mover 4's sweep. */
	if (linked && movevars.sourceversion >= 5 && planes[5][2] >= 0.7f && !rolled)
	{
		float ds = DotProduct(start, planes[6]) - planes[6][3];
		float de = DotProduct(end, planes[6]) - planes[6][3];
		if (ds >= -(1/32.0) && de < 0 && de < ds)
		{
			float frac = (ds - (1/32.0)) / (ds - de);
			if (frac < 0)
				frac = 0;
			if (frac < bestfrac)
			{
				hitplane = 6;
				bestfrac = frac;
			}
		}
	}

	/* ---- FTESurf Patch 216, part 1: nothing BELOW the opening is forgiven ----

	   Patch 206 tests the side planes against the box's CENTRE, so plane 5 accepts a
	   player whose centre is above the opening's bottom edge -- their feet 36 units
	   under it, for a (-16,-16,0)..(16,16,72) hull.  On surf_kitsune's portal_hub_exit
	   the opening's bottom edge IS the doorway floor (aperture z 96..272, floor 96),
	   so that reading says "a player buried up to 36 units in the floor is in the
	   doorway".  It is what the clear below then forgives, and forgiving it is exactly
	   why a player who ends up under the floor STAYS there: PM_TestPlayerPosition's
	   point test (:856-869) hands this function a start == end probe, we clear
	   allsolid, the position is reported VALID, and so the movement never
	   pushes them out.  The user's words for that state, in order across two
	   builds: "stuck in the floor 64~ units, you can jump out", then "fall 30~ units
	   down, now you slide around and I can't jump out".  36 is the number the centre
	   offset predicts and it is the middle of those two reports.

	   The centre reading is right for LINING UP with a hole and wrong for standing in
	   one.  A hole in a wall has a bottom edge; below that edge is not the doorway,
	   it is the floor.  So the box's own lowest corner is tested against the
	   rectangle's own bottom edge, with no slop in either.

	   This costs normal play nothing, and that is checkable rather than hopeful: a
	   player standing in the doorway is in open air, their world trace is not
	   allsolid, and the point test above never calls this function at all.  The gate
	   can only ever fire on a position that is ALREADY inside solid brushwork, where
	   the honest answer is "no, get out". */
	for (plane = 0; plane < 3; plane++)
		botcorner[plane] = (planes[5][plane] >= 0) ? trmin[plane] : trmax[plane];
	feetdist = DotProduct(worldpos, planes[5]) + DotProduct(botcorner, planes[5]);
	if (!rolled && feetdist < aperturebottom - (1/32.0))
	{
		PM_PortalCSGReport(entnum, 5, feetdist - aperturebottom);
		return;		//under the opening: that is the floor, not the wall it is set into
	}

	/* The player's box is in the aperture, so the wall it straddles does not count
	   FOR THEM.  This half is the actual contract: it is what PM_TestPlayerPosition's
	   point test (start == end, which reaches no plane crossing at all and so lands
	   here with hitplane -1) needs in order to accept a landing that is partly inside
	   the exit wall, and it is what stops a player who arrives that way from being
	   pinned by PM_SlideMove's startsolid bail (pmove.c:268).  It is unconditional
	   below the gate above and deliberately above both gates below -- forgiving the
	   wall and travelling through it are separate permissions, which is the whole
	   lesson of 214 and 215. */
	if (linked && PMSRC_IS_NEW(movevars.sourceversion) && trace->entnum <= 0 &&
		(wasstartsolid || fabs(DotProduct(trace->plane.normal, planes[1])) >= 0.5f))
	{	//Patch 3063: the wall he straddles is forgiven, what stands in front of the door is not
		trace_t front;
		int before = PM_DoorFront(portal, planes, trmin, trmax, start, end, bestfrac, &front);
		if (before < 0)
			return;
		if (before && front.fraction < bestfrac)
		{
			front.entnum = trace->entnum;
			*trace = front;
			VectorInterpolate(start, trace->fraction, end, trace->endpos);
			return;
		}
	}
	trace->startsolid = trace->allsolid = false;
	if (linked)
	{
		// Carve both entry and departure overlaps. A probe leaving an exit
		// must not report the wall as ground simply because it moves outward.
		if (wasstartsolid || fabs(DotProduct(trace->plane.normal, planes[1])) >= 0.5f)
		{
			// Keep the swept boundary: otherwise a diagonal can leave the
			// aperture before crossing, then tunnel through a thin wall.
			trace->fraction = bestfrac;
			VectorInterpolate(start, bestfrac, end, trace->endpos);
			if (hitplane >= 0)
			{
				VectorCopy(planes[hitplane], trace->plane.normal);
				trace->plane.dist = planes[hitplane][3];
			}
			// Mover 6 (Patch 758): plane 0 is the hull clearing the door into the room
			// in front, not a surface. Mover 4/5 stopped dead there (8 of 20 hops).
			if (hitplane == 0 && movevars.sourceversion >= 6)
			{
				pm_carveexit_frac = bestfrac;
				VectorCopy(planes[1], pm_carveexit_dir);
			}
		}
		return; // only the separate centre-plane intersection may traverse
	}

	/* ---- FTESurf Patch 214: only a trace HEADING INTO the aperture may be
	   elongated ----

	   ELONGATING IS NOT THE SAME PERMISSION AS IGNORING THE WALL, and conflating the
	   two deleted the floor.

	   Patch 212 corrected the aperture from 88 to 176 units, which also doubled the
	   collision box the window above is derived from -- and Patch 206 tests the four
	   side planes against the player box's CENTRE, so the bottom plane sits at
	   `door_z - halfheight - 36` for a (-16,-16,0)..(16,16,72) hull.  On
	   surf_kitsune's portal_hub_exit (origin z 184) that moved from z 104 to z 60,
	   and the doorway floor is at z 96.  Measured, not inferred: the engine's own
	   PM_PortalCSGReport logged the `below it` edge 58 times in the pre-fix run and
	   every one of them at exactly 8.0 units, i.e. feet at 96 against a plane at 104.
	   After the size fix it logs none, because the plane is 36 units UNDER the floor.

	   So the player's downward ground trace began ending INSIDE the window.  It
	   crosses none of the six planes, so hitplane is -1 and bestfrac is 1, and the
	   code below then set fraction = 1 -- deleting the floor out from under anyone
	   standing in a doorway.  They sink to about z 60, where the window refuses again
	   and the brush closes around them, and PM_TestPlayerPosition's portal fallback
	   clears allsolid so the embedded position is judged VALID.  The user's words
	   were "you can fall inbetween them and get stuck in the floor, you can jump out".

	   WHAT THIS GATE IS NOT.  The first attempt gated on `hitplane == 1`, reasoning
	   that a crossing must leave through the portal plane because that is the only
	   case that stamps entnum below.  That is true of the FINAL tick and false of
	   every tick before it, and it broke the crossing outright -- measured, not
	   argued: with it, walking the hub door left the timer at 0:00.000 and the player
	   in the hub, where the build without it reached stage 1 at 0:03.840.  A player
	   walking at ~3 units a tick first stops with their box FACE on the plane, which
	   is 16 units of origin travel short of it; the whole point of the elongation is
	   to carry those 16 units, and across that stretch the trace crosses no plane at
	   all.  hitplane -1 is the normal case for a crossing, not an anomaly.

	   The honest discriminator is DIRECTION.  The carve exists to let a trace pass
	   THROUGH the aperture, so it applies to a trace trying to go through it: one
	   whose motion has a component along the portal's inward normal.  A walk into the
	   doorway has one.  A downward ground trace -- the thing that decides whether you
	   are standing on anything -- is perpendicular to it and has none, so the floor
	   is left exactly as the world reported it.  PM_TestPlayerPosition's point test
	   (start == end) has none either, and does not need one: it wants the solidity
	   clear above, which is unconditional and stays that way.

	   This is deliberately independent of aperture size: it touches no plane
	   position, no half-extent, and no QC.  Shrinking the portal back would "fix" the
	   fall too, and would be wrong -- 176 is the measured width of the doorway. */
	VectorSubtract(end, start, movedir);
	if (DotProduct(movedir, planes[1]) >= 0)
		return;		//not heading into the aperture: nothing to pass through

	/* ---- FTESurf Patch 216, part 2: only the wall the portal is SET INTO ----

	   PATCH 214 WAS NECESSARY AND NOT SUFFICIENT, and the hole in it is worth stating
	   plainly because it is the same mistake one level down.  214 asks "is this trace
	   heading into the aperture?", which excludes the purely vertical ground probe and
	   nothing else.  A player who is walking forward AND falling -- the exact state
	   you are in for the tick you arrive at a doorway, and every tick of a surf ramp
	   -- has a movement vector with BOTH components, so 214 waves it through and the
	   elongation below then sets fraction to bestfrac, which is 1, which discards the
	   floor that same trace had just found.  Direction says where you are going; it
	   says nothing about what you hit.

	   What you hit is recorded, and it is the honest discriminator.  The carve exists
	   to remove one specific surface: the face of the wall the portal is mounted in,
	   whose normal is parallel to the portal's own.  A floor, a ceiling or a side wall
	   that happens to lie inside the window is not that surface and must stay solid.
	   0.5 is +-60 degrees, which covers a wall that is not perfectly axial without
	   admitting anything that could be stood on (Quake calls 0.7 the walkable limit).

	   startsolid is exempt because there is no surface to ask about -- an embedded
	   trace reports no plane.  That case is the arrival-inside-the-exit-wall unstick,
	   it is already bounded by part 1 above (which refuses anything under the
	   opening), and leaving it carved is what keeps a legitimate arrival from being
	   welded in place. */
	if (!trace->startsolid && fabs(DotProduct(trace->plane.normal, planes[1])) < 0.5)
		return;		//we hit a floor/ceiling/side wall, not the portal's own wall

	//if we cross the front of the portal, don't shorten the trace, that will artificially clip us
	if (hitplane == 0 && trace->fraction > bestfrac)
		return;
	//okay, elongate to clip to the portal hole properly.
	trace->fraction = bestfrac;
	VectorInterpolate(start, bestfrac, end, trace->endpos);

	if (hitplane >= 0)
	{
		VectorCopy(planes[hitplane], trace->plane.normal);
		trace->plane.dist = planes[hitplane][3];
		if (hitplane == 1)
			trace->entnum = entnum;
	}
}

/*
================
PM_TestPlayerPosition

Returns false if the given player position is not valid (in solid)
================
*/
/* Use a feet-relative reference for the vertical wall oval so crouching
   doesn't move the opening away from the player. The sweep still clips
   against the actual crouched/standing hull. */
static void PM_ContactWallAperture(const vec3_t up, vec3_t a, vec3_t b)
{
	float stand = movevars.standheight > 0 ? movevars.standheight : 62;
	float actual = pmove.player_maxs[2] - pmove.player_mins[2];
	float stable = max(0, 0.5f * (stand - actual));
	// Shift toward standing centre in world Z even when the portal rolls.
	if (fabsf(up[2]) > 0.99999f)
	{
		a[2] += stable;
		b[2] += stable;
	}
}

// The solid wall throat is a box, independent of the decorative oval.
// PG_WalkAlign places the centre PG_HH + 8 above the walk-in floor.
// Measure clearance for the current hull so ducking never moves the sill.
static float PM_ContactBoxHeight(const physent_t *p, const vec3_t f, const vec3_t u)
{
	if (!p->portalshelf || !PM_CONTACT_WALL_AXIAL(f) || fabsf(u[2]) < 0.99999f)
		return 0;
	return max(0, p->portalhalf[1] + 8 - 0.5f * (pmove.player_maxs[2] - pmove.player_mins[2]));
}

static float PM_ContactWallInset(const physent_t *p, const vec3_t normal, float support)
{
	if (movevars.sourceversion < 6 || !PM_CONTACT_WALL_AXIAL(normal))
		return 0;
	if (PM_CONTACT_WALL_AXIAL(p->portaltransform[1]))
		return max(0, support - PM_CONTACT_WALL_TIP);
	return support > PM_CONTACT_WALL_LEAN ? PM_CONTACT_WALL_LEAN : 0;
}

/* Cut only the wall-facing part of the hull, rather than disabling the
   world trace. The rest of the hull must fit and its projected centre
   must stay in the opening over the entire segment. */
static qboolean PM_ContactWallHull(const physent_t *p, const vec3_t a, const vec3_t b, vec3_t mins, vec3_t maxs)
{
	vec3_t f, r, u, half, centre, d[2];
	float front, inset, x, y, w, h, box;
	int axis, i;
	if (p->isportal != PM_PORTAL_CONTACT || p->nonsolid || movevars.physicsmode != PHYSMODE_SOURCE ||
		movevars.sourceversion < 6 || p->portalhalf[0] <= 0 || p->portalhalf[1] <= 0)
		return false;
	PM_PortalAxes(p->angles, f, r, u);
	if (!PM_CONTACT_WALL_AXIAL(f))
		return false;
	axis = fabsf(f[0]) > 0.5f ? 0 : 1;
	VectorAdd(pmove.player_mins, pmove.player_maxs, centre);
	VectorScale(centre, 0.5f, centre);
	VectorSubtract(pmove.player_maxs, pmove.player_mins, half);
	VectorScale(half, 0.5f, half);
	inset = PM_ContactWallInset(p, f, half[axis]);
	if (!inset)
		return false;
	w = PM_CONTACT_APERTURE * p->portalhalf[0];
	h = PM_CONTACT_APERTURE * p->portalhalf[1];
	VectorAdd(a, centre, d[0]);
	VectorSubtract(d[0], p->origin, d[0]);
	VectorAdd(b, centre, d[1]);
	VectorSubtract(d[1], p->origin, d[1]);
	box = PM_ContactBoxHeight(p, f, u);
	if (box) h = box;
	else PM_ContactWallAperture(u, d[0], d[1]);
	for (i = 0; i < 2; ++i)
	{
		front = DotProduct(d[i], f) - half[axis];
		if (front > 32 || front < -inset - 1)
			return false;
		x = DotProduct(d[i], r) / w;
		y = DotProduct(d[i], u) / h;
		if (box ? (fabsf(x) > 1 || fabsf(y) > 1) : x*x + y*y > 1)
			return false;
	}
	VectorCopy(pmove.player_mins, mins);
	VectorCopy(pmove.player_maxs, maxs);
	if (f[axis] > 0) mins[axis] += inset;
	else maxs[axis] -= inset;
	return true;
}

static qboolean PM_ContactWallTrace(physent_t *world, const physent_t *p, vec3_t a, vec3_t b, trace_t *trace)
{
	vec3_t mins, maxs;
	if (!world->model || !world->model->funcs.NativeTrace || !PM_ContactWallHull(p, a, a, mins, maxs))
		return false;
	// A fresh native trace: the ordinary trace memo keys the full hull.
	world->model->funcs.NativeTrace(world->model, 0, NULL, NULL, a, b, mins, maxs, pmove.capsule, MASK_PLAYERSOLID, trace);
	// A downward ground probe can aim past the bottom of the opening, but
	// actually stop on the floor still inside it. Check the real endpoint.
	if (PM_ContactWallHull(p, a, trace->endpos, mins, maxs))
		return true;
	if (p->portalshelf && !trace->startsolid && !trace->allsolid)
	{
		// Only clip the clear prefix, and only while leaning into the
		// wall. The first crossed face wins, even on a diagonal.
		vec3_t f, r, u, d, step;
		float w, h, dx, dz, side, height;
		int axis;
		PM_PortalAxes(p->angles, f, r, u);
		axis = fabsf(f[0]) > 0.5f ? 0 : 1;
		VectorSubtract(a, p->origin, d);
		h = PM_ContactBoxHeight(p, f, u);
		if (!h || DotProduct(d, f) + min(f[axis]*pmove.player_mins[axis], f[axis]*pmove.player_maxs[axis]) >= 0)
			return false;
		w = PM_CONTACT_APERTURE * p->portalhalf[0];
		VectorSubtract(b, a, step);
		VectorMA(d, 0.5f, pmove.player_mins, d);
		VectorMA(d, 0.5f, pmove.player_maxs, d);
		dx = DotProduct(step, r);
		dz = step[2];
		side = dx ? ((dx < 0 ? -w : w) - DotProduct(d, r)) / dx : 2;
		height = dz ? ((dz < 0 ? -h : h) - d[2]) / dz : 2;
		if (min(side, height) > trace->fraction)
			return false;
		memset(trace, 0, sizeof(*trace));
		if (height <= side)
			trace->plane.normal[2] = dz < 0 ? 1 : -1;
		else
			VectorScale(r, dx < 0 ? 1 : -1, trace->plane.normal);
		trace->fraction = max(0, min(side, height));
		VectorMA(a, trace->fraction, step, trace->endpos);
		trace->plane.dist = DotProduct(trace->endpos, trace->plane.normal);
		return true;
	}
	return false;
}

// 22/23 were selected only on linked-door maps. On ordinary Surf, 24 must
// keep the old world/prop tie, even if a portal gun placed a contact disc.
static qboolean PM_WorldOnlyCarve(void)
{
	int i;
	if (movevars.physicsmode != PHYSMODE_SOURCE || movevars.sourceversion < 22)
		return false;
	if (movevars.sourceversion < 24)
		return true;
	for (i = 1; i < pmove.numphysent; i++)
		if (pmove.physents[i].isportal == 1)
			return true;
	return false;
}

qboolean PM_TestPlayerPosition (vec3_t pos, qboolean ignoreportals)
{
	int			i, j;
	physent_t	*pe;
	vec3_t		mins, maxs;
	hull_t		*hull;
	trace_t		trace;
	int			csged = false;

	PM_MemoQ(pos, pos, pmove.player_mins, pmove.player_maxs);	//FTESurf Patch 1733
	for (i=0 ; i< pmove.numphysent ; i++)
	{
		pe = &pmove.physents[i];

		//FTESurf Patch 283: skipent must not be able to hide a portal. See the
		//essay over the identical test in PM_PlayerTrace.
		if (pe->info == pmove.skipent && !(pm_skipent_portals.ival && pe->isportal))
			continue;

		if (pe->nonsolid)
			continue;

		if (pe->forcecontentsmask && !(pe->forcecontentsmask & MASK_PLAYERSOLID))
			continue;

	// get the clipping hull
		if (pe->isportal)
		{
			if (ignoreportals || (movevars.physicsmode == PHYSMODE_SOURCE && movevars.sourceversion >= 4 && pe->portalhalf[0] > 0))
				continue; // a linked opening is a plane, not its solid AABB
			//if the trace ended up inside a portal region, then its not valid.
			if (pe->model)
			{
				if (!PM_TransformedHullCheck (pe->model, PE_FRAMESTATE, pos, pos, vec3_origin, vec3_origin, &trace, pe->origin, pe->angles, pe->scale))
					continue;
				if (trace.allsolid)
					return false;
			}
			else
			{
				hull = PM_HullForBox (pe->mins, pe->maxs);
				VectorSubtract(pos, pe->origin, mins);
				if (Q1BSP_HullPointContents(hull, mins) & MASK_PLAYERSOLID)
					return false;
			}
		}
		else
		{
			if (pe->model)
			{
				if (!PM_PhysentHullCheck (pe, pos, pos, &trace))
					continue;
				if (trace.allsolid)
				{
					/*
					  FTESurf Patch 283: scan ALL physents for a portal to carve
					  with, not only those after this one. Same reasoning as the
					  copy of this loop in PM_PlayerTrace, where the essay lives.
					  Provably a no-op on the server; only the client's physent
					  order differs. `pp` rather than reusing `pe`, because the
					  old loop left `pe` pointing at the last portal it examined
					  and that is a trap waiting for the next edit.
					*/
					int jstart = pm_portalcsg_scanall.ival ? 0 : i+1;
					if (i && PM_WorldOnlyCarve())
						return false; // never carve a packet solid at the exit
					for (j = jstart; j < pmove.numphysent && trace.allsolid; j++)
					{
						physent_t *pp = &pmove.physents[j];
						if (j == i)
							continue;
						if (pp->isportal == PM_PORTAL_CONTACT && i == 0 && !ignoreportals)
						{
							trace_t reduced;
							if (PM_ContactWallTrace(pe, pp, pos, pos, &reduced) && !reduced.startsolid && !reduced.allsolid)
								trace = reduced;
						}
						else if (pp->isportal)
							PM_PortalCSG(pp, j, pmove.player_mins, pmove.player_maxs, pos, pos, &trace);
					}
					if (trace.allsolid)
						return false;
					csged = true;
				}
			}
			else
			{
				VectorSubtract (pe->mins, pmove.player_maxs, mins);
				VectorSubtract (pe->maxs, pmove.player_mins, maxs);
				hull = PM_HullForBox (mins, maxs);
				VectorSubtract(pos, pe->origin, mins);

				if (Q1BSP_HullPointContents(hull, mins) & MASK_PLAYERSOLID)
					return false;
			}
		}
	}

	if (!csged && !ignoreportals)
	{
		//the point the player is returned to if the portal dissipates
		pmove.safeorigin_known = true;
		VectorCopy (pmove.origin, pmove.safeorigin);
	}

	return true;
}

/*
================
PM_AnyPortals

FTESurf Patch 206.  Is there a portal anywhere in this move's physent set?

The Source movement has portal-aware trace sites and plain ones, and the
plain ones are not merely unaware -- they are actively fooled.  PM_PortalCSG
ELONGATES a trace through the wall when it accepts, and stamps trace->entnum
only when the move leaves through the portal plane itself (hitplane == 1).  A
move that enters the carved region and leaves through a SIDE plane therefore
comes back looking like an ordinary world trace that happens to have travelled
through solid brushwork.  Cache a trace like that and reuse it later and the
player is moved through the wall with no transform ever running.

There is no per-trace flag to test for that, so the honest question is the
coarse one: does this map have portals at all?  1290 of the library's 1308 maps
answer no and take a single early-out, so the conservative behaviour on the
other 18 costs nothing anywhere else.
================
*/
qboolean PM_AnyPortals (void)
{
	int i;
	for (i = 0; i < pmove.numphysent; i++)
		if (pmove.physents[i].isportal)
			return true;
	return false;
}

/* Patch 3064: was a trace since the last call held at the exit of a door because the rest of its way began in solid? So it is
   for a box that touches the jamb to the last bit. dir: the exit's forward. Only PMMover_MakeTick asks. */
qboolean PM_JambHeld (vec3_t dir)
{
	qboolean held = pm_jambheld;
	pm_jambheld = false;
	VectorCopy(pm_carveexit_dir, dir);
	return held;
}

/* Patch 758, mover 6: a trace PM_PortalCSG stopped at a linked door's front boundary
   carries on as an ordinary trace from 1/16 along the door's forward, 1/32 clear of the
   carve (a wall face within the carve's 1/8 slop is then behind the hull), so whatever
   is really in front stops it. That nudge is the only untraced motion: restarting along
   the move skipped most of a grazing one, through a jamb (P758 review round 2). A rest
   that starts in solid keeps mover 5's stop: passing it on as a move carried a
   non-upright exit through a wall (round 1). One level. */
static trace_t PM_CarveExitRest(trace_t total, vec3_t start, vec3_t end, unsigned int solidmask)
{
	trace_t rest;
	vec3_t from, m, p;
	float f = total.fraction, mm;
	if (pm_carveexit_frac < 0 || f != pm_carveexit_frac || total.startsolid || pm_carveexit_depth)
		return total;
	VectorMA(total.endpos, 1/16.0, pm_carveexit_dir, from);
	pm_carveexit_depth++;
	rest = PM_PlayerTrace(from, end, solidmask);
	pm_carveexit_depth--;
	pm_jambheld |= rest.startsolid || rest.allsolid;
	if (rest.startsolid || rest.allsolid)
		return total;
	if (rest.fraction < 1)
	{	// the move's progress is endpos projected on it: the nudge is off its line.
		// Blocked stays below 1, or the mover skips this bump's clip (round 3).
		VectorSubtract(end, start, m);
		VectorSubtract(rest.endpos, start, p);
		mm = DotProduct(m, m);
		rest.fraction = mm > 0 ? min(nextafterf(1, 0), max(f, DotProduct(p, m) / mm)) : f;
	}
	return rest;
}

/*
================
PM_PlayerTrace
================
*/
/*
FTESurf P1929: where a move meets a portal gun portal (PM_PORTAL_CONTACT).  a/b are the hull centre relative to the
portal, da/db their distance from the contact plane.  A hull at rest sits 1/32 off a surface and so starts just PAST
that plane; only counting moves that began in front of it left the portal solid underfoot until you jumped.  From
there: into the surface enters, away from it never does, and along it enters only where gravity holds the body
against it (an upward-facing surface), so strafing past a wall portal does not pull you in.
*/
static qboolean PM_ContactPortalHit (const physent_t *pe, const vec3_t a, const vec3_t b, const vec3_t f, const vec3_t r, const vec3_t u, float da, float db, float *frac)
{
	float w = PM_CONTACT_APERTURE * pe->portalhalf[0], h = PM_CONTACT_APERTURE * pe->portalhalf[1];
	vec3_t entry, end;
	float box = PM_ContactBoxHeight(pe, f, u);
	if (box)
	{
		// Use exactly the same opening as the wall cut. In particular a
		// walker in either lower corner must be able to cross back out.
		if (db >= 0 || da < -PM_CONTACT_BAND || (da < 0 && da - db < 0.001f))
			return false;
		*frac = da > 0 ? da / (da - db) : 0;
		VectorInterpolate(a, *frac, b, entry);
		return fabsf(DotProduct(entry, r)) <= w && fabsf(entry[2]) <= box;
	}
	VectorCopy(a, entry);
	VectorCopy(b, end);
	if (movevars.sourceversion >= 6 && PM_CONTACT_WALL_AXIAL(f))
		PM_ContactWallAperture(u, entry, end);
	float x = DotProduct(entry, r) / w, y = DotProduct(entry, u) / h;
	float dx = DotProduct(end, r) / w - x, dy = DotProduct(end, u) / h - y;
	float qa, qb, qc, disc;

	if (da >= 0)
	{
		if (db >= 0)
			return false;
		*frac = da / (da - db);
		x += dx * *frac;
		y += dy * *frac;
		return x*x + y*y <= 1;
	}
	if (da < -PM_CONTACT_BAND || db > da + 0.001f)
		return false;
	if (da - db < 0.001f && (f[2] < PM_CONTACT_UPWARD || dx*dx + dy*dy < 1e-8f))
		return false;
	//the first point of the move inside the opening
	*frac = 0;
	qc = x*x + y*y - 1;
	if (qc <= 0)
		return true;
	qa = dx*dx + dy*dy;
	qb = 2 * (x*dx + y*dy);
	disc = qb*qb - 4*qa*qc;
	if (qa < 1e-8f || qb >= 0 || disc < 0)
		return false;
	*frac = (-qb - sqrt(disc)) / (2*qa);
	return *frac >= 0 && *frac <= 1;
}

static trace_t PM_TraceHullInternal(vec3_t start, vec3_t end, unsigned int solidmask, qboolean *contact, const physent_t *fit)
{
	trace_t		trace, total;
	int			i, j;
	physent_t	*pe;
	vec3_t rimclear;
	qboolean rim = false;
	qboolean worldonly = PM_WorldOnlyCarve();
	trace_t obstacle;
	qboolean solidended = false;	//FTESurf Patch 2754
	obstacle.startsolid = false;
	obstacle.fraction = 1;

	pm_carveexit_frac = -1;
	if (contact)
		*contact = false;
// fill in a default trace
	memset (&total, 0, sizeof(trace_t));
	total.fraction = 1;
	total.entnum = -1;
	VectorCopy (end, total.endpos);

	PM_MemoQ(start, end, pmove.player_mins, pmove.player_maxs);	//FTESurf Patch 1733
	for (i=0 ; i< pmove.numphysent ; i++)
	{
		pe = &pmove.physents[i];

		if (pe->nonsolid)
			continue;
		/*
		  FTESurf Patch 283: A PORTAL IS NEVER THE ENTITY YOU MEANT TO SKIP.

		  pmove.skipent exists so you do not collide with your own body (or the
		  player you are tracking). On the client it is set from the player's
		  SSQC entity number (cl_pred.c), while CSQC portal physents carry CSQC
		  edict numbers (cl_ents.c) -- two unrelated numbering spaces compared
		  with ==. cl_ents.c already documents the hazard and does nothing about
		  it: "A CSQC portal that happened to share that number would be skipped."

		  It is not hypothetical here. Portal_LoadFromWorld is the FIRST thing
		  CSQC_WorldLoaded does, so surf_kitsune's eighteen doors take the lowest
		  free CSQC edict numbers -- precisely the 1..maxclients range a player's
		  skipent occupies. Which doors vanish from prediction therefore depends
		  on WHICH PLAYER SLOT YOU JOINED IN, which is a wonderfully confusing
		  bug and a very cheap thing to test for.

		  The skip runs before the isportal branch below, so a collision removes
		  the portal from the client's prediction entirely while the server still
		  has it. No-op on the server, where skipent is -1 and no physent carries
		  info -1.
		*/
		if (pe->info == pmove.skipent && !(pm_skipent_portals.ival && pe->isportal))
			continue;
		if (pe->forcecontentsmask && !(pe->forcecontentsmask & solidmask))
			continue;

		if (fit && pe->isportal)
		{
			// A fit is clearance up to one aperture, not a traversal. Only
			// the backing world may be carved. In particular a portal after
			// a packet solid must never erase that solid's nearer hit.
			if (pe == fit && total.entnum == 0)
				PM_PortalCSG(pe, i, pmove.player_mins, pmove.player_maxs, start, end, &total);
			continue;
		}
		if (pe->isportal)
		{
			/* FTESurf Patch 203: the portal test now comes FIRST, and splits on
			   whether it has a model rather than being reachable only when it
			   does.  A modelless SOLID_PORTAL used to fall into the plain box
			   branch below, which never calls PM_PortalCSG -- so the one entity
			   type whose whole purpose is to let you through a wall was the one
			   that never carved it. */

			//make sure we don't hit the world if we're inside the portal
			PM_PortalCSG(pe, i, pmove.player_mins, pmove.player_maxs, start, end, &total);

			if (!pe->model || pe->model->loadstate != MLS_LOADED)
			{
				/* P203: point-size against the entity's OWN box, unexpanded, and
				   with no rotation.

				   Point-size because that is what SOLID_PORTAL means (pr_common.h
				   :711, "traces always use point-size") and what the model-backed
				   branch below already does.  It is also the only reading that
				   works: the traversal fires on trace.entnum, and PM_PortalTransform
				   then mirrors trace.endpos.  Expand the box by the player hull and
				   the trace stops ~16 units short of the plane, so the point handed
				   to the transform has not crossed yet and comes out on the WRONG
				   SIDE of the exit -- which is exactly how the QC teleport this
				   replaces used to leave players inside the wall.

				   No rotation because pe->mins/maxs came from QC setsize and are
				   already world-axis-aligned; PM_PortalCSG derives the aperture from
				   the same box the same way.  Exact at 0/90/180/270 yaw, which is
				   every door in surf_kitsune, and conservative in between -- an
				   off-axis door fires slightly early at its corners. */
				if (movevars.physicsmode == PHYSMODE_SOURCE && movevars.sourceversion >= 4 && pe->portalhalf[0] > 0)
				{
					vec3_t f, r, u, centre, a, b, p;
					float da, db, frac;
					PM_PortalAxes(pe->angles, f, r, u);
					VectorAdd(pmove.player_mins, pmove.player_maxs, centre);
					VectorScale(centre, 0.5f, centre);
					VectorSubtract(start, pe->origin, a);
					VectorAdd(a, centre, a);
					VectorSubtract(end, pe->origin, b);
					VectorAdd(b, centre, b);
					da = DotProduct(a, f);
					db = DotProduct(b, f);
					if (pe->isportal == PM_PORTAL_CONTACT)
					{
						float support = 0, walllean = 0;
						int k;
						if (contact)
							*contact = true;
						for (k = 0; k < 3; k++)
							support += 0.5f * (pmove.player_maxs[k] - pmove.player_mins[k]) * fabs(f[k]);
						walllean = PM_ContactWallInset(pe, f, support);
						da -= support + PM_CONTACT_PLANE - walllean;
						db -= support + PM_CONTACT_PLANE - walllean;
						if (!PM_ContactPortalHit(pe, a, b, f, r, u, da, db, &frac))
							continue;
					}
					else
					{
						if (da < 0 || db >= 0 || da == db)
							continue;
						frac = da / (da - db);
						VectorInterpolate(a, frac, b, p);
						if (fabs(DotProduct(p, r)) > pe->portalhalf[0] || fabs(DotProduct(p, u)) > pe->portalhalf[1])
							continue;
					}
					memset(&trace, 0, sizeof(trace));
					trace.fraction = frac;
					VectorInterpolate(start, frac, end, trace.endpos);
					// A contact aperture is not a floor: ground/snap probes must
					// not settle on it before the actual movement trace warps.
					if (pe->isportal != PM_PORTAL_CONTACT)
					{
						VectorCopy(f, trace.plane.normal);
						trace.plane.dist = DotProduct(pe->origin, f) - DotProduct(centre, f);
					}
				}
				else
				{
					PM_HullForBox (pe->mins, pe->maxs);
					if (!PM_TransformedHullCheck (NULL, NULL, start, end, vec3_origin, vec3_origin, &trace, pe->origin, vec3_origin, 1))
						continue;
				}
			}
			else
			{
				// trace a line through the apropriate clipping hull
				if (!PM_TransformedHullCheck (pe->model, PE_FRAMESTATE, start, end, vec3_origin, vec3_origin, &trace, pe->origin, pe->angles, pe->scale))
					continue;
			}
		}
		else if (!pe->model || pe->model->loadstate != MLS_LOADED)
		{
			vec3_t mins, maxs;

			VectorSubtract (pe->mins, pmove.player_maxs, mins);
			VectorSubtract (pe->maxs, pmove.player_mins, maxs);
			PM_HullForBox (mins, maxs);

			// trace a line through the apropriate clipping hull
			if (!PM_TransformedHullCheck (NULL, NULL, start, end, pmove.player_mins, pmove.player_maxs, &trace, pe->origin, pe->angles, pe->scale))
				continue;
		}
		else
		{
			// trace a line through the apropriate clipping hull
			if (!PM_PhysentHullCheck (pe, start, end, &trace))
				continue;

			if (!fit && i == 0 && (trace.startsolid || trace.fraction < 1))
			{
				for (j = 1; j < pmove.numphysent; ++j)
				{
					const physent_t *gate = &pmove.physents[j];
					trace_t reduced;
					vec3_t f, nearend;
					float front, normalmove, inset, nearfrac = 1, clearfrac = 1;
					int axis;
					if (gate->isportal != PM_PORTAL_CONTACT || gate->nonsolid)
						continue;
					// Only relax the backing world's actual plane. A zero trace
					// while leaning has no useful plane, but still needs the fit.
					PM_PortalAxes(gate->angles, f, NULL, NULL);
					if (!trace.startsolid && (DotProduct(f, trace.plane.normal) < 0.99999f ||
						fabsf(DotProduct(gate->origin, f) - trace.plane.dist) > 0.5f))
						continue;
					VectorSubtract(end, start, nearend);
					normalmove = DotProduct(nearend, f);
					if (!PM_CONTACT_WALL_AXIAL(f))
						continue;
					axis = fabsf(f[0]) > 0.5f ? 0 : 1;
					VectorSubtract(start, gate->origin, nearend);
					inset = PM_ContactWallInset(gate, f, 0.5f * (pmove.player_maxs[axis] - pmove.player_mins[axis]));
					if (!inset)
						continue;
					front = DotProduct(nearend, f) + min(f[axis]*pmove.player_mins[axis], f[axis]*pmove.player_maxs[axis]);
					VectorCopy(end, nearend);
					if (normalmove < -0.001f && front + normalmove < -inset)
					{
						nearfrac = bound(0, (-inset-front)/normalmove, 1);
						VectorInterpolate(start, nearfrac, end, nearend);
					}
					else if (normalmove > 0.001f && front < PM_CONTACT_PLANE && front + normalmove > PM_CONTACT_PLANE)
					{
						// The reduced hull is only for the opening. After backing
						// clear of the wall, the whole hull must clip normally.
						clearfrac = (PM_CONTACT_PLANE - front) / normalmove;
						VectorInterpolate(start, clearfrac, end, nearend);
					}
					if (!PM_ContactWallTrace(pe, gate, start, nearend, &reduced))
					{
						// The actual walk or fall leaves the opening before a transfer
						// or full hull clearance. Spend this move backing out of
						// the wall instead of pinning the player in startsolid.
						// Never displace a ground probe or a speculative trace.
						if (contact && trace.startsolid && front < 0)
						{
							vec3_t mins, maxs;
							if (PM_ContactWallHull(gate, start, start, mins, maxs))
							{
								VectorMA(start, PM_CONTACT_PLANE - front, f, rimclear);
								rim = true;
							}
						}
						continue;
					}
					if (!reduced.startsolid && !reduced.allsolid)
					{
						if (clearfrac < 1 && reduced.fraction == 1)
						{
							trace_t rest;
							// Do not reuse the memo for the original start/end.
							if (PM_TransformedHullCheckFull(pe->model, PE_FRAMESTATE, nearend, end, pmove.player_mins, pmove.player_maxs,
								&rest, pe->origin, pe->angles, pe->scale, NULL))
							{
								if (rest.startsolid || rest.allsolid)
									continue;
								reduced = rest;
								reduced.fraction = clearfrac + (1 - clearfrac) * rest.fraction;
							}
							else
								VectorCopy(end, reduced.endpos);
						}
						else
							reduced.fraction *= min(nearfrac, clearfrac);
						trace = reduced;
						if (nearfrac < 1 && reduced.fraction == 1)
						{
							VectorCopy(f, trace.plane.normal);
							trace.plane.dist = DotProduct(gate->origin, f);
						}
						break;
					}
				}
			}
			if (!fit && trace.allsolid && (!i || !worldonly))
			{
				/*
				  FTESurf Patch 283 -- THE ORDER-DEPENDENT PORTAL CARVE.

				  We are inside a solid and looking for a portal to carve it with,
				  so that a doorway cut through a wall is not treated as wall. The
				  scan only ever looked FORWARD, at j > i. That is fine when the
				  thing we are stuck in is the world (i == 0, everything is after
				  it) and wrong for anything else -- and the two sides of the wire
				  build their physent arrays in OPPOSITE orders:

				    client  world[0], then CSQC portals, then packet entities
				            (CL_AddCSQCPortalsToPmove, from CL_SetSolidEntities)
				    server  world[0], then grid entities, then portals LAST
				            (AddAllLinksToPmove -> AddPortalsToPmove)

				  So for a networked brush entity the server finds every portal
				  above it and the client finds none below it. surf_kitsune's
				  portal doorways are cut through a func_brush, which is exactly
				  that case: the server carves and the client does not, the client
				  concludes it is stuck, the movement shoves the origin 0.25
				  to 16 units every tick, and the rendered position alternates.

				  Invisible on a listen server, which is why this went unnoticed:
				  at ~0 ping CL_PredictMovePNum replays zero commands, so the
				  client's own pmove result is never actually used.

				  A NO-OP ON THE SERVER, provably: portals are appended last, so
				  for any non-portal i every portal already satisfies j > i; and
				  when i IS a portal this branch is not reached at all.

				  Not fixed by moving CL_AddCSQCPortalsToPmove later -- that would
				  restore the hazard its own P203 comment names, where a map with
				  enough networked solids to reach MAX_PHYSENTS drops the portals,
				  which are the physents the player can least afford to lose.
				  Fixing the SCAN removes the ordering dependence on both sides.
				*/
				int jstart = pm_portalcsg_scanall.ival ? 0 : i+1;
				for (j = jstart; j < pmove.numphysent && trace.allsolid; j++)
				{
					pe = &pmove.physents[j];
					if (j != i && pe->isportal)
						PM_PortalCSG(pe, j, pmove.player_mins, pmove.player_maxs, start, end, &trace);
				}
				pe = &pmove.physents[i];
			}
		}

		// A world hit may currently be earlier and later carved away.
		// Preserve *any* other obstruction regardless of physent order.
		if (fit && i && (trace.allsolid || trace.startsolid || trace.fraction < 1))
		{
			trace.entnum = i;
			return trace;
		}
		if (trace.allsolid)
			trace.startsolid = true;
		if (trace.startsolid && pe->isportal)
			trace.startsolid = false;
//		if (trace.startsolid)
//			trace.fraction = 0;
		if (bih_solidends)
		{	//FTESurf Patch 2754: a walk that ended at startsolid has not found its own fraction, which a later physent's
			//nearer hit is compared with below (and takes the startsolid away by). Such a hit: all of it again, in full.
			if (trace.startsolid)
				solidended = true;
			else if (solidended && trace.fraction < 1)
			{
				bih_solidends = 0;
				return PM_TraceHullInternal(start, end, solidmask, contact, fit);
			}
		}

		// A world wall may still be carved. Save the nearest packet hit
		// separately, even behind that wall: QC doors precede packet
		// solids on the client but follow them on the server. A door must
		// neither erase a prop nor hide one by erasing an earlier wall.
		if (worldonly && i && !pe->isportal)
		{
			if (trace.startsolid || (!obstacle.startsolid && trace.fraction < obstacle.fraction))
			{
				obstacle = trace;
				obstacle.entnum = i;
			}
			continue;
		}

	// did we clip the move?
		// P1929: the surface a contact portal is on stops the hull at the same fraction; the opening wins that tie
		if (trace.fraction < total.fraction || (trace.startsolid && !total.startsolid) ||
			(pe->isportal == PM_PORTAL_CONTACT && trace.fraction <= total.fraction + 0.00001f && trace.fraction < 1 && !total.startsolid))
		{
			// fix trace up by the offset
			total = trace;
			total.entnum = i;
		}
	}

	if (worldonly && (obstacle.startsolid || (!total.startsolid && obstacle.fraction < 1 && obstacle.fraction <= total.fraction)))
	{
		if (obstacle.startsolid) obstacle.fraction = 0;
		return obstacle;
	}

//	//this is needed to avoid *2 friction. some id bug.
	if (total.startsolid)
	{
		// Wait until the whole trace is done before reusing its memo.
		// Ordinary trace includes props and cannot itself request rim
		// recovery. The final position must also fit at full size.
		if (rim && total.entnum == 0)
		{
			trace_t escape = PM_PlayerTrace(start, rimclear, solidmask);
			if (escape.fraction == 1 && !escape.startsolid && !escape.allsolid &&
				PM_TestPlayerPosition(rimclear, true))
				return escape;
		}
		total.fraction = 0;
	}
	return fit ? total : PM_CarveExitRest(total, start, end, solidmask);
}

trace_t PM_TurnTrace(vec3_t start, vec3_t end, const physent_t *door)
{
	return PM_TraceHullInternal(start, end, MASK_PLAYERSOLID, NULL, door);
}

trace_t PM_PlayerTraceWithContact (vec3_t start, vec3_t end, unsigned int solidmask, qboolean *contact)
{
	return PM_TraceHullInternal(start, end, solidmask, contact, NULL);
}

trace_t PM_PlayerTrace (vec3_t start, vec3_t end, unsigned int solidmask)
{
	return PM_PlayerTraceWithContact(start, end, solidmask, NULL);
}

//for use outside the pmove code. lame, but works.
trace_t PM_TraceLine (vec3_t start, vec3_t end)
{
	VectorClear(pmove.player_mins);
	VectorClear(pmove.player_maxs);
	return PM_PlayerTrace(start, end, MASK_PLAYERSOLID);
}
