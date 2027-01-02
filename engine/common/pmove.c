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

movevars_t		movevars;
playermove_t	pmove;
FTE_TLS movevars_t		*mv_ctx = &movevars;	//Patch 1467: pm_thread.h's (a tas_rollout_batch worker binds its own)
FTE_TLS playermove_t	*pm_ctx = &pmove;
void PM_ThreadBind(playermove_t *pm, movevars_t *mv)
{
	pm_ctx = pm ? pm : &pmove;
	mv_ctx = mv ? mv : &movevars;
}
#include "pm_thread.h"
#include "pm_ag.h"
extern cvar_t	pm_noround;	//evile.

#define movevars_dpflags		MOVEFLAG_QWCOMPAT
#define movevars_maxairspeed	30
#define movevars_jumpspeed		270

FTE_TLS float		frametime;

vec3_t		forward, right, up;

// P2241: Source/AG share the same flight response. Velocity is already in the
// snapshot and prediction chain; don't carry a separate ramp or clock.
void PM_NoclipStep(vec3_t direction, float speed, float dt)
{
	vec3_t target, delta;
	float response, tau;
	qboolean has_direction = VectorNormalize(direction) > 0;

	if (has_direction)
		VectorScale(direction, speed, target);
	else
		VectorClear(target);

	if (!movevars.noclipsmooth || !(pmove.cmd.buttons & BUTTON_NOCLIP_SMOOTH) ||
		(pmove.pm_type != PM_SPECTATOR && pmove.pm_type != PM_OLD_SPECTATOR))
	{
		VectorCopy(target, pmove.velocity);
		VectorMA(pmove.origin, dt, pmove.velocity, pmove.origin);
		return;
	}

	// Integrate the exponential, not just its end velocity. This makes a
	// constant input independent of how the command was split into ticks.
	// 55 ms time constant: 90% in 127 ms, a full reversal crosses zero in 38 ms.
	// FTESurf Patch 2301: the player's own constant (userinfo ncsmooth, movevars.noclipsmoothtau) where the
	// server advertises *ncsmooth; both ends read the same userinfo text, so prediction agrees.
	if (dt <= 0)
		return;
	tau = movevars.noclipsmoothtau > 0 ? movevars.noclipsmoothtau : 0.055f;
	response = 1 - expf(-dt / tau);
	VectorSubtract(pmove.velocity, target, delta);
	VectorMA(pmove.origin, dt, target, pmove.origin);
	VectorMA(pmove.origin, tau * response, delta, pmove.origin);
	VectorMA(target, 1 - response, delta, pmove.velocity);
	// Stop the coast once it's smaller than the snapshot's velocity precision.
	if (!has_direction && DotProduct(pmove.velocity, pmove.velocity) < 0.125f * 0.125f)
		VectorClear(pmove.velocity);
}

// FTESurf Patch 2301: cl_noclipsmooth_time as sent in userinfo "ncsmooth": milliseconds to reach 90% of the
// target speed (or to lose 90% of it), 50..1500. The exponential's time constant is that over ln 10.
float PM_NoclipSmoothTau(const char *ms)
{
	float v;
	if (!ms || !*ms)
		return 0;
	v = atof(ms);
	if (!(v > 0))	//NaN fails it
		return 0;
	v = bound(50, v, 1500);
	return (v / 1000.0f) / 2.302585093f;
}

qboolean PM_ApplyPreInput(playermove_t *move, const pmpreinput_t *input)
{
	int i;
	/* Validate the entire selected payload before changing even the carrier. */
	if (input->flags < 0 || (input->flags & ~PMPI_ALL))
		return false;
	if (input->flags & PMPI_BODY)
	{
		for (i = 0; i < 3; i++)
			if (IS_NAN(input->origin[i]) || IS_NAN(input->velocity[i]))
				return false;
		if (input->onground != 0 && input->onground != 1)
			return false;
	}
	if ((input->flags & PMPI_MODE) && (input->pm_type < PM_NORMAL || input->pm_type > PM_6DOF))
		return false;
	if ((input->flags & PMPI_DUCK) && input->forceduck != 1 && input->forceduck != 2)
		return false;

	if (input->flags & PMPI_BODY)
	{
		VectorCopy(input->origin, move->origin);
		VectorCopy(input->velocity, move->velocity);
		move->onground = input->onground;
		move->safeorigin_known = false;
	}
	if (input->flags & PMPI_MODE)
		move->pm_type = input->pm_type;
	if (input->flags & PMPI_DUCK)
	{
		move->ducked = (input->forceduck == 2);
		move->ducking = false;
		move->ducktime = 0;
		// A forced stand needs a fresh duck edge even if the key stayed held.
		if (input->forceduck == 1)
			move->oldbuttons &= ~BUTTON_DUCK;
	}
	if (input->flags & PMPI_HOLD)
		move->cmd.msec = 0;
	if (input->flags & PMPI_CLEARCARRIER)
		VectorClear(move->basevelocity);
	return true;
}

void PM_Init (void)
{
	PM_InitBoxHull();
	PMPlayer_Init();	//FTESurf: registers pm_selftest
}

#define	MIN_STEP_NORMAL	0.7		// roughly 45 degrees

#define	STOP_EPSILON	0.1
#define BLOCKED_FLOOR	1
#define BLOCKED_STEP	2
#define BLOCKED_OTHER	4
#define BLOCKED_ANY		7

/*
** Add an entity to touch list, discarding duplicates
*/
void PM_AddTouchedEnt (int num)	//FTESurf: was static; the Source movement reuses it
{
	if (pmove.numtouch == MAX_PHYSENTS)
		return;

	if (pmove.numtouch)
		if (pmove.touchindex[pmove.numtouch - 1] == num)
			return; // already added

	pmove.touchindex[pmove.numtouch] = num;
	VectorCopy(pmove.velocity, pmove.touchvel[pmove.numtouch]);
	pmove.numtouch++;
}


/*
==================
PM_ClipVelocity

Slide off of the impacting object
==================
*/

void PM_ClipVelocity (vec3_t in, vec3_t normal, vec3_t out, float overbounce)
{
	float	backoff;
	float	change;
	int		i;
	
	backoff = DotProduct (in, normal) * overbounce;

	for (i=0 ; i<3 ; i++)
	{
		change = normal[i]*backoff;
		out[i] = in[i] - change;
		if (out[i] > -STOP_EPSILON && out[i] < STOP_EPSILON)
			out[i] = 0;
	}
}

#include "pr_common.h"
FTE_TLS int pm_portalqc;	//FTESurf Patch 1720: portal camera_transform QC runs, so cl_pred.c's memo never keeps a move that ran QC
/* Patch 3045: does this door of the map lead so near that the command about to start has to know what stands behind it? Then
 * the box of what counts there. The server lists by it (sv_user.c) and the client leaves out by it (cl_pred.c), so both test
 * the exit against the same things. Older movements never knew them, and their recordings were made that way. */
qboolean PM_DoorExitBox(const physent_t *door, vec3_t mins, vec3_t maxs)
{
	const float half = max(door->portalhalf[0], door->portalhalf[1]);
	int k;

	if (movevars.physicsmode != PHYSMODE_SOURCE || !PMSRC_IS_NEW(movevars.sourceversion) || door->isportal != 1 || half <= 0)
		return false;
	for (k = 0; k < 3; k++)
	{
		if (fabsf(door->origin[k] - pmove.origin[k]) > half + 256)
			return false;
		mins[k] = door->portaltransform[0][k] - half - 256;
		maxs[k] = door->portaltransform[0][k] + half + 256;
	}
	return true;
}

/* Patch 3045: no room behind a map's door, a brush reaches into the opening for example. The player is then moved in the plane
 * of the opening, the middle of his box straight towards the middle of the opening, only until the box fits. org is the plain
 * place behind the door, centre the middle of the box in the player. False, and org as it was: not even the middle has room. */
qboolean PM_DoorExitRoom(const physent_t *door, vec3_t org, const vec3_t centre)
{
	const float *const middle = door->portaltransform[0], *const out = door->portaltransform[1];
	const float ahead = 1/16.0f;	/* the sweep runs this far in front of the opening, or the door there would stop it */
	vec3_t off, fits, from, to, at;
	trace_t tr;
	int i;

	for (i = 0; i < 3; i++)
		off[i] = org[i] + centre[i] - middle[i];
	VectorMA(off, -DotProduct(off, out), out, off);
	VectorSubtract(org, off, fits);
	if (!PM_TestPlayerPosition(fits, true))
		return false;
	VectorMA(fits, ahead, out, from);
	VectorMA(org, ahead, out, to);
	tr = PM_PlayerTrace(from, to, MASK_PLAYERSOLID);
	if (tr.startsolid || tr.allsolid)
		return false;
	VectorMA(tr.endpos, -ahead, out, at);
	for (i = 0; i <= 8; i++)
	{	/* a slanted face may still reach the box without that little bit in front: then further, at the latest to the middle */
		VectorInterpolate(at, i / 8.0f, fits, to);
		if (PM_TestPlayerPosition(to, true))
		{
			VectorCopy(to, org);
			return true;
		}
	}
	return false;
}

/* tight, if somebody asks: how far PM_DoorExitRoom had to move the player at the opening itself, zero with room. */
static qboolean PM_PortalTransform(world_t *w, physent_t *pe, vec3_t org, vec3_t move, vec3_t newang, vec3_t newvel, vec3_t neweye, vec3_t tight)
{
	vec3_t rounded, centre = {0,0,0}, eye = {0,0,0};
	qboolean linked = movevars.physicsmode == PHYSMODE_SOURCE && movevars.sourceversion >= 4 && pe->portalhalf[0] > 0;
	// Patch 756, mover 5: snapping a linked landing to 1/8 put a walker's feet
	// (floor + 1/32) exactly on the exit sill, where the window carve leaves the
	// ground probes nothing to stand on: the player stalls until they jump or duck.
	qboolean exact = linked && movevars.sourceversion >= 5;
	qboolean okay = true, smoothwall = false;
	wedict_t *portal = WEDICT_NUM_UB(w->progs, pe->info);
	int oself = *w->g.self;
	void *pr_globals = PR_globals(w->progs, PR_CURRENT);
	int i;
	int tmp;
	float f;

	if (tight)
		VectorClear(tight);
	*w->g.self = EDICT_TO_PROG(w->progs, portal);
	// Linked doors rotate the hull centre, not Source's feet origin.
	if (linked)
	{
		VectorAdd(pmove.player_mins, pmove.player_maxs, centre);
		VectorScale(centre, 0.5f, centre);
		VectorCopy(pmove.portaloffset, eye);
		eye[2] += pmove.viewheight;
		VectorSubtract(eye, centre, eye);
	}
	VectorAdd(org, centre, G_VECTOR(OFS_PARM0));
	VectorCopy(pmove.angles, G_VECTOR(OFS_PARM1));
	VectorCopy(pmove.velocity, w->g.v_forward);
	VectorCopy(move, w->g.v_right);
	if (linked)
		VectorCopy(eye, w->g.v_up);
	else
		VectorCopy(pmove.gravitydir, w->g.v_up);
	if (!linked && !DotProduct(w->g.v_up, w->g.v_up))
		w->g.v_up[2] = -1;

	pm_portalqc++;
	PR_ExecuteProgram (w->progs, portal->xv->camera_transform);

	for (i = 0; i < 3; i++)
	{
		tmp = floor((G_VECTOR(OFS_RETURN)[i] - centre[i])*8 + 0.5);
		rounded[i] = exact ? G_VECTOR(OFS_RETURN)[i] - centre[i] : tmp/8.0;
	}
	if (linked && movevars.sourceversion >= 6 && pe->isportal == PM_PORTAL_CONTACT)
	{
		vec3_t f, candidate, delta;
		const float *normal = pe->portaltransform[1];
		float depth;
		// Stand just beyond the transfer plane so a deliberate reverse can
		// cross it again, while one tick's remaining travel stays intact.
		const float exitdepth = PM_CONTACT_WALL_TIP + 2 * PM_CONTACT_PLANE;
		PM_PortalAxes(pe->angles, f, NULL, NULL);
		if (PM_CONTACT_WALL_AXIAL(f) && PM_CONTACT_WALL_AXIAL(normal))
		{
			VectorAdd(rounded, centre, delta);
			VectorSubtract(delta, pe->portaltransform[0], delta);
			depth = DotProduct(delta, normal);
			// If the partial hull can't fit, retain the ordinary safe landing.
			VectorMA(rounded, exitdepth - depth, normal, candidate);
			if (PM_TestPlayerPosition(candidate, false))
			{
				VectorCopy(candidate, rounded);
				smoothwall = true;
			}
		}
	}
	// A normal landing still needs the full collision hull.
	okay = smoothwall || PM_TestPlayerPosition(rounded, true);
	if (!okay && pe->isportal == PM_PORTAL_CONTACT)
	{	// P1929: too close to a wall or floor beside the exit: slide toward the exit's centre, where placement
		// proved a standing hull fits, instead of refusing the portal
		vec3_t off, base;
		VectorCopy(rounded, base);
		VectorAdd(base, centre, off);
		VectorSubtract(off, pe->portaltransform[0], off);
		VectorMA(off, -DotProduct(off, pe->portaltransform[1]), pe->portaltransform[1], off);
		for (i = 1; i <= 8 && !okay; i++)
		{
			VectorMA(base, -i/8.0f, off, rounded);
			okay = PM_TestPlayerPosition(rounded, true);
		}
	}
	if (!okay && linked && pe->isportal != PM_PORTAL_CONTACT && PMSRC_IS_NEW(movevars.sourceversion))
	{
		vec3_t plain;
		VectorCopy(rounded, plain);
		okay = PM_DoorExitRoom(pe, rounded, centre);
		if (okay && tight)
			VectorSubtract(rounded, plain, tight);
	}
	if (okay)
	{
		VectorCopy(rounded, org);
		VectorCopy(w->g.v_forward, newvel);
		VectorCopy(w->g.v_right, move);
		VectorCopy(pmove.portaloffset, neweye);
		if (linked)
		{
			VectorAdd(w->g.v_up, centre, neweye);
			neweye[2] -= pmove.viewheight;
		}

		//floor+floor, ish
		if (!linked && DotProduct(w->g.v_up, pmove.gravitydir) < 0.7)
		{
			f = DotProduct(newvel, newvel);
			if (f < 200*200)
			{
				VectorScale(newvel, 200 / sqrt(f), newvel);
			}
		}


		//transform the angles too
		VectorCopy(org, G_VECTOR(OFS_PARM0));
		VectorCopy(pmove.angles, G_VECTOR(OFS_PARM1));
		AngleVectors(pmove.angles, w->g.v_forward, w->g.v_right, w->g.v_up);
		pm_portalqc++;
		PR_ExecuteProgram (w->progs, portal->xv->camera_transform);
		VectorAngles(w->g.v_forward, w->g.v_up, newang, false);
	}

	*w->g.self = oself;
	return okay;
}

/*FTESurf P1929: would this contact portal take the player from where they are?  The player is not moved, and the safe
  origin PM_TestPlayerPosition keeps is put back (the portal QC still runs and overwrites v_*).  A ground probe asks, so a portal whose exit is blocked is the solid surface the move finds, not a hole that never lets you go.*/
qboolean PM_ContactPortalOpen(physent_t *pe)
{
	vec3_t org, move = {0,0,0}, ang, vel, eye, safe;
	qboolean known = pmove.safeorigin_known, open;
	VectorCopy(pmove.safeorigin, safe);
	VectorCopy(pmove.origin, org);
	open = PM_PortalTransform(pmove.world, pe, org, move, ang, vel, eye, NULL) && PM_TestPlayerPosition(org, false);
	VectorCopy(safe, pmove.safeorigin);
	pmove.safeorigin_known = known;
	return open;
}

/* Assist a steep drop between floor portals. Do not let a tiny residual
   sidemove from jumping onto the opening disable the loop entirely. */
static qboolean PM_ContactFloorDrop(const physent_t *pe, const vec3_t f)
{
	float into;
	vec3_t lateral;
	if (pe->isportal != PM_PORTAL_CONTACT || f[2] < 0.94f || pe->portaltransform[1][2] < 0.94f ||
		pmove.onground || pmove.pm_type != PM_NORMAL)
		return false;
	into = -DotProduct(pmove.velocity, f);
	if (into < 75)
		return false;
	VectorMA(pmove.velocity, into, f, lateral);
	return DotProduct(lateral, lateral) <= min(110*110, into*into * 0.45f*0.45f);
}

static void PM_ContactCenterFloorExit(const physent_t *pe, trace_t *exit, vec3_t end, vec3_t velocity)
{
	vec3_t centre, f, offset, step, shifted;
	trace_t sweep;
	float distance, gain;
	PM_PortalAxes(pe->angles, f, NULL, NULL);
	if (!PM_ContactFloorDrop(pe, f))
		return;
	VectorAdd(pmove.player_mins, pmove.player_maxs, centre);
	VectorMA(exit->endpos, 0.5f, centre, offset);
	VectorSubtract(pe->portaltransform[0], offset, offset);
	VectorMA(offset, -DotProduct(offset, pe->portaltransform[1]), pe->portaltransform[1], offset);
	distance = VectorLength(offset);
	// Pull toward centre and tame residual sideways drift, not upward
	// speed. Use a weaker correction while actively steering.
	gain = (pmove.cmd.forwardmove || pmove.cmd.sidemove) ? 0.45f : 0.82f;
	VectorScale(offset, min(gain, 22.0f/max(0.5f, distance)), step);
	VectorAdd(exit->endpos, step, shifted);
	sweep = PM_PlayerTrace(exit->endpos, shifted, MASK_PLAYERSOLID);
	if (sweep.fraction == 1 && !sweep.startsolid && !sweep.allsolid && PM_TestPlayerPosition(shifted, false))
	{
		vec3_t lateral;
		const float *normal = pe->portaltransform[1];
		VectorCopy(shifted, exit->endpos);
		VectorAdd(end, step, end);
		VectorMA(velocity, -DotProduct(velocity, normal), normal, lateral);
		VectorMA(velocity, -gain, lateral, velocity);
	}
}

/* A fast airborne near-miss can move slightly in the plane of a gun portal.
   Only an actual hit on its supporting BSP can qualify. Sweep the player hull
   sideways before accepting it; do not expand the collision aperture, steer
   velocity, or apply this to ordinary movement probes or authored doors. */
static int PM_ContactPortalGuide(const trace_t *wall, unsigned int solidmask, vec3_t entry)
{
	vec3_t centre;
	int i;
	if (wall->entnum != 0 || wall->startsolid || wall->fraction >= 1 ||
		movevars.physicsmode != PHYSMODE_SOURCE || movevars.sourceversion < 6 ||
		pmove.pm_type != PM_NORMAL || pmove.onground ||
		(fabsf(wall->plane.normal[2]) > 0.45f && wall->plane.normal[2] < 0.94f))
		return -1;
	VectorAdd(pmove.player_mins, pmove.player_maxs, centre);
	VectorScale(centre, 0.5f, centre);
	for (i = 1; i < pmove.numphysent; ++i)
	{
		const physent_t *pe = &pmove.physents[i];
		vec3_t f, r, u, delta, side, start, end;
		float into, support = 0, x, y, w, h, oval, shift, limit;
		trace_t swept;
		int k;
		if (pe->isportal != PM_PORTAL_CONTACT || pe->nonsolid || pe->portalhalf[0] <= 0 || pe->portalhalf[1] <= 0)
			continue;
		PM_PortalAxes(pe->angles, f, r, u);
		if (DotProduct(f, wall->plane.normal) < 0.999f)
			continue;
		// The oval guide must not pull a player through a solid side or lid.
		if (pe->portalshelf && PM_CONTACT_WALL_AXIAL(f) && fabsf(u[2]) >= 0.99999f)
			continue;
		if (f[2] >= 0.94f)
		{
			if (!PM_ContactFloorDrop(pe, f))
				continue;
			limit = 6.0f;
		}
		else
		{
			into = -DotProduct(pmove.velocity, f);
			if (into < 160 || into*into < 0.09f*DotProduct(pmove.velocity, pmove.velocity))
				continue;
			limit = 9;
		}
		VectorAdd(wall->endpos, centre, delta);
		VectorSubtract(delta, pe->origin, delta);
		for (k = 0; k < 3; ++k)
			support += 0.5f * (pmove.player_maxs[k] - pmove.player_mins[k]) * fabsf(f[k]);
		if (fabsf(DotProduct(delta, f) - support) > 0.25f)
			continue;
		w = PM_CONTACT_APERTURE * pe->portalhalf[0];
		h = PM_CONTACT_APERTURE * pe->portalhalf[1];
		x = DotProduct(delta, r);
		y = DotProduct(delta, u);
		oval = x*x/(w*w) + y*y/(h*h);
		if (oval <= 1)
			continue;
		shift = 0.985f / sqrtf(oval) - 1;
		VectorScale(r, x * shift, side);
		VectorMA(side, y * shift, u, side);
		if (DotProduct(side, side) > limit*limit)
			continue;
		// A small normal standoff keeps an exactly parallel sweep out of the wall.
		VectorMA(wall->endpos, 0.25f, f, start);
		VectorAdd(start, side, end);
		swept = PM_PlayerTrace(start, end, solidmask);
		if (swept.startsolid || swept.allsolid || swept.fraction < 1)
			continue;
		VectorAdd(wall->endpos, side, entry);
		return i;
	}
	return -1;
}

// A quarter-turn swaps the width reserve and the height reserve. Bring
// just the excess shoulder offset back inside the future sill/ceiling on
// the entry side, where we can sweep the full box before transforming it.
static qboolean PM_FitTurn(const physent_t *p, vec3_t from, vec3_t start)
{
	vec3_t f, r, u, delta, target;
	float x, limit, adjust;
	trace_t side;
	if (p->isportal == PM_PORTAL_CONTACT || movevars.physicsmode != PHYSMODE_SOURCE ||
		movevars.sourceversion < 22 || p->portalhalf[0] <= 0 || fabsf(p->portaltransform[2][2]) < 0.99999f)
		return true;
	PM_PortalAxes(p->angles, f, r, u);
	if (fabsf(u[2]) < 0.99999f || !PM_CONTACT_WALL_AXIAL(f))
		return true;
	// The exit can be resized independently of the entry. Older QC may
	// not provide a partner; in that case retain the ordinary guarded exit.
	if (!(p->portalexitwidth > 0))
		return true;
	limit = p->portalexitwidth - 0.5f * (pmove.player_maxs[2] - pmove.player_mins[2]) - 0.03125f;
	if (limit < 0)
		return false;
	VectorSubtract(from, p->origin, delta);
	x = DotProduct(delta, r);
	if (fabsf(x) <= limit)
		return true;
	adjust = (x < 0 ? -limit : limit) - x;
	if (fabsf(adjust) > 16.0625f)
		return false;
	// Sweep the entire corrected approach, not just the adjustment at
	// the starting depth. A prop near the door can block a fast diagonal.
	VectorMA(from, adjust, r, target);
	side = PM_TurnTrace(start, target, p);
	if (side.startsolid || side.allsolid || side.fraction != 1)
		return false;
	VectorCopy(target, from);
	return true;
}

/*FTESurf Patch 203: no longer static -- the Source movement calls it
  too now.  Declared in pmove.h.*/
trace_t	PM_PlayerTracePortals(vec3_t start, vec3_t end, unsigned int solidmask, float *tookportal)
{
	qboolean contact;
	trace_t trace = PM_PlayerTraceWithContact(start, end, MASK_PLAYERSOLID, tookportal ? &contact : NULL);
	vec3_t guidedentry, turnend;
	trace_t jamb;
	qboolean turning = false;
	int guided = -1;
	if (tookportal) *tookportal = 0;
	if (tookportal && trace.fraction < 1 && !trace.startsolid &&
		movevars.physicsmode == PHYSMODE_SOURCE && movevars.sourceversion >= 22 &&
		trace.entnum == 0 && fabsf(trace.plane.normal[2]) < 0.001f)
	{
		// A diagonal walk along the jamb can hit the side before it
		// reaches the transfer plane. V22 spent a whole move stepping
		// sideways, even when the plane was still several moves away.
		int j;
		for (j = 1; j < pmove.numphysent; ++j)
		{
			const physent_t *p = &pmove.physents[j];
			vec3_t f, r, u, delta, step, target;
			float along, edge;
			if (p->isportal != 1 || p->nonsolid || p->portalhalf[0] <= 0 || fabsf(p->portaltransform[2][2]) < 0.99999f)
				continue;
			PM_PortalAxes(p->angles, f, r, u);
			VectorSubtract(start, p->origin, delta);
			VectorSubtract(end, start, step);
			along = DotProduct(delta, f);
			edge = fabsf(DotProduct(delta, r));
			if (along < 0 || along > 16.125f || DotProduct(step, f) > -0.001f ||
				fabsf(DotProduct(trace.plane.normal, r)) < 0.99999f ||
				edge > p->portalhalf[0] - 16 + 0.03125f ||
				delta[2] + pmove.player_mins[2] < -p->portalhalf[1] ||
				delta[2] + pmove.player_maxs[2] > p->portalhalf[1])
				continue;
			if (movevars.sourceversion >= 23 && along + DotProduct(step, f) >= 0)
				continue;
			VectorCopy(start, target);
			if (!PM_FitTurn(p, target, start) || fabsf(DotProduct(target, r)-DotProduct(start, r)) <= 0.03125f)
				continue;
			if (movevars.sourceversion == 22)
				return PM_TurnTrace(start, target, p);

			// Slide along the jamb from the swept fit. Keep the inward
			// travel and vertical motion, including the part past the plane.
			// Only a real hit on this door can commit either leg of the move.
			edge = DotProduct(step, r);
			VectorMA(step, -edge, r, step);
			VectorAdd(target, step, turnend);
			jamb = trace;
			trace = PM_PlayerTrace(target, turnend, solidmask);
			if (trace.entnum != j || trace.startsolid || trace.allsolid || trace.fraction >= 1)
				return jamb;
			turning = true;
			break;
		}
	}
	if (tookportal)
	{
		if (contact && pmove.world && trace.entnum == 0)
			guided = PM_ContactPortalGuide(&trace, solidmask, guidedentry);
	}
	if (trace.entnum >= 0 && pmove.world)
	{
		physent_t *impact = &pmove.physents[guided >= 0 ? guided : trace.entnum];
		if (impact->isportal)
		{
			vec3_t move;
			vec3_t from;
			vec3_t newang, neweye, newvel = {0,0,0}, safe, tight;
			qboolean safeknown = pmove.safeorigin_known;
			qboolean guardedexit = impact->isportal != PM_PORTAL_CONTACT && impact->portalhalf[0] > 0 &&
				movevars.physicsmode == PHYSMODE_SOURCE && (movevars.sourceversion >= 21 ||
				(movevars.sourceversion >= 20 && fabs(impact->portaltransform[2][2]) > 0.99999f));

			VectorCopy(pmove.safeorigin, safe);
			VectorCopy((guided >= 0 ? guidedentry : trace.endpos), from);
			VectorSubtract((turning ? turnend : end), trace.endpos, move);
			if (PM_FitTurn(impact, from, start) && PM_PortalTransform(pmove.world, impact, from, move, newang, newvel, neweye, tight))
			{
				trace_t exit;
				vec3_t exit_end;
				int i, tmp;
				VectorAdd(from, move, exit_end);
				if (tight[0] || tight[1] || tight[2])
				{	/* Patch 3045: he makes room for himself where the move ends, not at the opening. By then he has often
					 * fallen a little, so it takes less. Only if nothing stands between the two places. */
					vec3_t late, middle;
					VectorSubtract(exit_end, tight, late);
					VectorAdd(pmove.player_mins, pmove.player_maxs, middle);
					VectorScale(middle, 0.5f, middle);
					if (PM_DoorExitRoom(impact, late, middle))
					{
						exit = PM_PlayerTrace(from, late, MASK_PLAYERSOLID);
						if (exit.fraction == 1 && !exit.startsolid && !exit.allsolid)
							VectorCopy(late, exit_end);
					}
				}
				if (impact->isportal != PM_PORTAL_CONTACT && !guardedexit)
					VectorCopy(exit_end, end);

				// Re-trace what remains of this move on the far side.
				exit = PM_PlayerTrace (from, exit_end, MASK_PLAYERSOLID);

				// Mover 5 keeps a linked landing exact; see PM_PortalTransform.
				if (!(movevars.physicsmode == PHYSMODE_SOURCE && movevars.sourceversion >= 5 && impact->portalhalf[0] > 0))
					for (i = 0; i < 3; i++)
					{
						tmp = floor(exit.endpos[i]*8 + 0.5);
						exit.endpos[i] = tmp/8.0;
					}
				if (PM_TestPlayerPosition(exit.endpos, false))
				{
					if (tookportal && impact->isportal == PM_PORTAL_CONTACT)
						PM_ContactCenterFloorExit(impact, &exit, exit_end, newvel);
					VectorCopy(exit_end, end);
					if (tookportal)
						*tookportal = movevars.physicsmode == PHYSMODE_SOURCE && movevars.sourceversion >= 4 ? max(trace.fraction, 0.000001f) : trace.fraction;
					if (impact->isportal == PM_PORTAL_CONTACT && impact->portaltransform[1][2] >= PM_CONTACT_UPWARD)
					{	// P1929: out of a floor or ramp, with time to steer clear of the opening
						float out = DotProduct(newvel, impact->portaltransform[1]);
						if (out < PM_CONTACT_FLOOREXIT)
							VectorMA(newvel, PM_CONTACT_FLOOREXIT - out, impact->portaltransform[1], newvel);
					}
					if (tookportal && impact->isportal == PM_PORTAL_CONTACT)
					{
						++pmove.gunportalcrossings;
						Con_DPrintf("portalgun transfer: entry %.3f %.3f %.3f exit %.3f %.3f %.3f speed %.1f duck %i\n",
							trace.endpos[0], trace.endpos[1], trace.endpos[2], from[0], from[1], from[2],
							VectorLength(newvel), pmove.player_maxs[2] - pmove.player_mins[2] < movevars.standheight - 0.01f);
					}
					if (guided >= 0)
						Con_DPrintf("portalgun: guided airborne entry\n");
					VectorCopy(newang, pmove.angles);
					VectorCopy(newvel, pmove.velocity);
					VectorCopy(neweye, pmove.portaloffset);

					return exit;
				}

				/* FTESurf Patch 203.  A refusal here is INVISIBLE from outside:
				   the player is left standing against the portal, and because
				   the bump made no progress the movement then deletes
				   their velocity -- so the symptom is "the doorway is a wall
				   that eats your speed", with no clue as to which of the three
				   gates said no.  It cost a full run and a hand derivation of
				   PM_PortalCSG's plane arithmetic to learn that the landing was
				   0.3 units behind the exit plane against a 0.125 tolerance.
				   Say which gate, and where. */
				Con_DPrintf("portal %i: landing refused at %.3f %.3f %.3f\n",
					impact->info, exit.endpos[0], exit.endpos[1], exit.endpos[2]);
			}
			else
				Con_DPrintf("portal %i: transform refused from %.3f %.3f %.3f\n",
					impact->info, trace.endpos[0], trace.endpos[1], trace.endpos[2]);
			if (turning)
			{
				VectorCopy(safe, pmove.safeorigin);
				pmove.safeorigin_known = safeknown;
				return jamb;
			}
			if (guided >= 0)
			{
				// A rejected near-miss keeps the unaided wall trace and safe origin.
				VectorCopy(safe, pmove.safeorigin);
				pmove.safeorigin_known = safeknown;
			}
			else if (impact->isportal == PM_PORTAL_CONTACT)
			{
				// A blocked exit (e.g. a moving brush) leaves a real wall.
				impact->nonsolid = true;
				trace = PM_PlayerTrace(start, end, solidmask);
				impact->nonsolid = false;
			}
			else if (guardedexit)
			{
				// A refused exit is a wall, not a licence to walk
				// behind the gate. Stay one trace epsilon in front: rounding
				// onto the far side defeats the next front-to-back test.
				float approach = DotProduct(start, trace.plane.normal) - DotProduct(end, trace.plane.normal);
				VectorCopy(safe, pmove.safeorigin);
				pmove.safeorigin_known = safeknown;
				if (approach > 0)
				{
					trace.fraction = max(0, trace.fraction - (1/32.0f) / approach);
					VectorInterpolate(start, trace.fraction, end, trace.endpos);
				}
			}
		}
	}
	return trace;
}

/*
============
PM_SlideMove

The basic solid body movement clip that slides along multiple planes
============
*/
#define	MAX_CLIP_PLANES	5

int PM_SlideMove (void)
{
	int			bumpcount, numbumps;
	vec3_t		dir;
	float		d;
	int			numplanes;
	vec3_t		planes[MAX_CLIP_PLANES];
	vec3_t		primal_velocity, original_velocity;
	int			i, j;
	trace_t		trace;
	vec3_t		end;
	float		time_left;
	int			blocked;
	float		tookportal;
	vec3_t		start;

	numbumps = 4;

	blocked = 0;
	VectorCopy (pmove.velocity, original_velocity);
	VectorCopy (pmove.velocity, primal_velocity);
	numplanes = 0;

	time_left = frametime;

//	VectorAdd(pmove.velocity, pmove.basevelocity, pmove.velocity);

	for (bumpcount=0 ; bumpcount<numbumps ; bumpcount++)
	{
		for (i=0 ; i<3 ; i++)
			end[i] = pmove.origin[i] + time_left * pmove.velocity[i];

		VectorCopy(pmove.origin, start);
		trace = PM_PlayerTracePortals (start, end, MASK_PLAYERSOLID, &tookportal);
		if (tookportal)
		{
			//made progress, but hit a portal
			time_left -= time_left * tookportal;
			VectorCopy (pmove.velocity, primal_velocity);
			VectorCopy (pmove.velocity, original_velocity);
			numplanes = 0;
		}


		if (trace.startsolid || trace.allsolid)
		{	// entity is trapped in another solid
			VectorClear (pmove.velocity);
			return 3;
		}

		if (trace.fraction > 0)
		{	// actually covered some distance
			VectorCopy (trace.endpos, pmove.origin);
			numplanes = 0;
		}

		if (trace.fraction == 1)
			 break;		// moved the entire distance

		// save entity for contact
		PM_AddTouchedEnt (trace.entnum);

		if (trace.plane.normal[2] >= MIN_STEP_NORMAL)
			blocked |= BLOCKED_FLOOR;
		else if (!trace.plane.normal[2])
			blocked |= BLOCKED_STEP;
		else
			blocked |= BLOCKED_OTHER;

		time_left -= time_left * trace.fraction;

	// cliped to another plane
		if (numplanes >= MAX_CLIP_PLANES)
		{	// this shouldn't really happen
			VectorClear (pmove.velocity);
			break;
		}

		VectorCopy (trace.plane.normal, planes[numplanes]);
		numplanes++;

//
// modify original_velocity so it parallels all of the clip planes
//
		for (i=0 ; i<numplanes ; i++)
		{
			if (movevars.walljump == 2)	//just bounce off!
			{	//pinball
				PM_ClipVelocity (original_velocity, planes[i], pmove.velocity, 2);
				return blocked;
			}
			//regular run at a wall and jump off
			if (movevars.walljump && planes[i][2] != 1	//not on floors
				&& Length(pmove.velocity)>200 && pmove.cmd.buttons & 2 && !pmove.jump_held && !pmove.waterjumptime)
			{
				PM_ClipVelocity (original_velocity, planes[i], pmove.velocity, 2);
				if (pmove.velocity[2] < movevars_jumpspeed)
					pmove.velocity[2] = movevars_jumpspeed;
				pmove.jump_msec = pmove.cmd.msec;
				pmove.jump_held = true;
				pmove.waterjumptime = 0;
				return blocked;
			}
			PM_ClipVelocity (original_velocity, planes[i], pmove.velocity, 1);
			for (j=0 ; j<numplanes ; j++)
				if (j != i)
				{
					if (DotProduct (pmove.velocity, planes[j]) < 0)
						break;	// not ok
				}
			if (j == numplanes)
				break;
		}

		if (i != numplanes)
		{	// go along this plane
		}
		else
		{	// go along the crease
			if (numplanes != 2)
			{
				VectorClear (pmove.velocity);
				break;
			}
			CrossProduct (planes[0], planes[1], dir);
			d = DotProduct (dir, pmove.velocity);
			VectorScale (dir, d, pmove.velocity);
		}

//
// if velocity is against the original velocity, stop dead
// to avoid tiny occilations in sloping corners
//
		if (DotProduct (pmove.velocity, primal_velocity) <= 0)
		{
			VectorClear (pmove.velocity);
			break;
		}
	}

	if (pmove.waterjumptime)
	{
		VectorCopy (primal_velocity, pmove.velocity);
	}
	return blocked;
}

/*
=============
PM_StepSlideMove

Each intersection will try to step over the obstruction instead of
sliding along it.
=============
*/
int PM_StepSlideMove (qboolean in_air)
{
	vec3_t	dest;
	trace_t	trace;
	vec3_t	original, originalvel, down, up, downvel;
	float	downdist, updist;
	int		blocked;
	float	stepsize;

	// try sliding forward both on ground and up 16 pixels
	// take the move that goes farthest
	VectorCopy (pmove.origin, original);
	VectorCopy (pmove.velocity, originalvel);

	blocked = PM_SlideMove ();

	if (!blocked)
	{
		if (!in_air && movevars.stepdown)
		{	//if we were onground, try stepping down after the move to try to stay on said ground.
			VectorMA (pmove.origin, movevars.stepheight, pmove.gravitydir, dest);
			trace = PM_PlayerTracePortals (pmove.origin, dest, MASK_PLAYERSOLID, NULL);
			if (trace.fraction != 1 && -DotProduct(pmove.gravitydir, trace.plane.normal) > MIN_STEP_NORMAL)
			{
				if (!trace.startsolid && !trace.allsolid)
					VectorCopy (trace.endpos, pmove.origin);
			}
		}

		return blocked;		// moved the entire distance
	}

	if (in_air)
	{
		// don't let us step up unless it's indeed a step we bumped in
		// (that is, there's solid ground below)
		float *org;

		if (!(blocked & BLOCKED_STEP))
			return blocked;

		org = (-DotProduct(pmove.gravitydir, originalvel) < 0) ? pmove.origin : original;
		VectorMA (org, movevars.stepheight, pmove.gravitydir, dest);
		trace = PM_PlayerTrace (org, dest, MASK_PLAYERSOLID);
		if (trace.fraction == 1 || -DotProduct(pmove.gravitydir, trace.plane.normal) < MIN_STEP_NORMAL)
			return blocked;

		// adjust stepsize, otherwise it would be possible to walk up a
		// a step higher than STEPSIZE
		//FIXME gravitydir, portals
		stepsize = movevars.stepheight - (org[2] - trace.endpos[2]);
	}
	else
		stepsize = movevars.stepheight;

	VectorCopy (pmove.origin, down);
	VectorCopy (pmove.velocity, downvel);

	VectorCopy (original, pmove.origin);
	VectorCopy (originalvel, pmove.velocity);

// move up a stair height
	VectorMA (pmove.origin, -stepsize, pmove.gravitydir, dest);
	trace = PM_PlayerTracePortals (pmove.origin, dest, MASK_PLAYERSOLID, NULL);
	if (!trace.startsolid && !trace.allsolid)
	{
		VectorCopy (trace.endpos, pmove.origin);
	}

	if (in_air && -DotProduct(pmove.gravitydir, original) < 0)
		VectorMA(pmove.velocity, -DotProduct(pmove.velocity, pmove.gravitydir), pmove.gravitydir, pmove.velocity); //z=0

	PM_SlideMove ();

// press down the stepheight
	VectorMA (pmove.origin, stepsize, pmove.gravitydir, dest);
	trace = PM_PlayerTracePortals (pmove.origin, dest, MASK_PLAYERSOLID, NULL);
	if (trace.fraction != 1 && -DotProduct(pmove.gravitydir, trace.plane.normal) < MIN_STEP_NORMAL)
		goto usedown;
	if (!trace.startsolid && !trace.allsolid)
	{
		VectorCopy (trace.endpos, pmove.origin);
	}

	if (-DotProduct(pmove.gravitydir, pmove.origin) < -DotProduct(pmove.gravitydir, original))
		goto usedown;

	VectorCopy (pmove.origin, up);

	// decide which one went farther (in the forwards direction regardless of step values)
	VectorSubtract(down, original, dest);
	VectorMA(dest, -DotProduct(dest, pmove.gravitydir), pmove.gravitydir, dest); //z=0
	downdist = DotProduct(dest, dest);
	VectorSubtract(up, original, dest);
	VectorMA(dest, -DotProduct(dest, pmove.gravitydir), pmove.gravitydir, dest); //z=0
	updist = DotProduct(dest, dest);

	if (downdist >= updist)
	{
usedown:
		VectorCopy (down, pmove.origin);
		VectorCopy (downvel, pmove.velocity);
		return blocked;
	}

	// copy z value from slide move
	VectorMA(pmove.velocity, DotProduct(downvel, pmove.gravitydir)-DotProduct(pmove.velocity, pmove.gravitydir), pmove.gravitydir, pmove.velocity); //z=downvel

	if (!pmove.onground && pmove.waterlevel < 2 && (blocked & BLOCKED_STEP)) {
		float scale;
		// in pm_airstep mode, walking up a 16 unit high step
		// will kill 16% of horizontal velocity
		scale = 1 - 0.01*(pmove.origin[2] - original[2]);
		//FIXME gravitydir
		pmove.velocity[0] *= scale;
		pmove.velocity[1] *= scale;
	}

	return blocked;
}



/*
==================
PM_Friction

Handles both ground friction and water friction
==================
*/
void PM_Friction (void)
{
	float	speed, newspeed, control;
	float	friction;
	float	drop;
	vec3_t	start, stop;
	trace_t	trace;

	if (pmove.waterjumptime)
		return;

	speed = Length(pmove.velocity);
	if (speed < 1)
	{
//fixme: gravitydir fix needed
		pmove.velocity[0] = 0;
		pmove.velocity[1] = 0;
		if (pmove.pm_type == PM_FLY || pmove.pm_type == PM_6DOF)
			pmove.velocity[2] = 0;
		return;
	}

	if (pmove.waterlevel >= 2)
		// apply water friction, even if in fly mode
		drop = speed*movevars.waterfriction*pmove.waterlevel*frametime;
	else if (pmove.pm_type == PM_FLY || pmove.pm_type == PM_6DOF) {
		// apply flymode friction
		drop = speed * movevars.flyfriction * frametime;
	}
	else if (pmove.onground) {
		// apply ground friction
		friction = movevars.friction;
		if (movevars.edgefriction != 1.0)
		{
			// if the leading edge is over a dropoff, increase friction
			start[0] = stop[0] = pmove.origin[0] + pmove.velocity[0]/speed*16;
			start[1] = stop[1] = pmove.origin[1] + pmove.velocity[1]/speed*16;
			//FIXME: gravitydir.
			//id quirk: this is a tracebox, NOT a traceline, yet still starts BELOW the player.
			start[2] = pmove.origin[2] + pmove.player_mins[2];
			stop[2] = start[2] - 34;
			if (movevars.flags & MOVEFLAG_QWEDGEBOX)	//vanilla qw behaviour is to use a tracebox, which makes edge friction almost unnoticable.
				trace = PM_PlayerTrace (start, stop, MASK_PLAYERSOLID);
			else
			{	//traceline instead.
				vec3_t min, max;
				VectorCopy(pmove.player_mins, min);
				VectorCopy(pmove.player_maxs, max);
				VectorClear(pmove.player_mins);
				VectorClear(pmove.player_maxs);
				trace = PM_PlayerTrace (start, stop, MASK_PLAYERSOLID);
				VectorCopy(min, pmove.player_mins);
				VectorCopy(max, pmove.player_maxs);
			}
			if (trace.fraction == 1 && !trace.startsolid)
				friction *= movevars.edgefriction;
		}
		control = speed < movevars.stopspeed ? movevars.stopspeed : speed;
		drop = control*friction*frametime;
	}
	else if (pmove.onladder)
	{
		control = speed < movevars.stopspeed ? movevars.stopspeed : speed;
		drop = control*movevars.friction*frametime*6;
	}
	else
		return;		// in air, no friction

// scale the velocity
	newspeed = speed - drop;
	if (newspeed < 0)
		newspeed = 0;

	VectorScale (pmove.velocity, newspeed / speed, pmove.velocity);
}


/*
==============
PM_Accelerate
==============
*/
void PM_Accelerate (vec3_t wishdir, float wishspeed, float accel)
{
	int			i;
	float		addspeed, accelspeed, currentspeed;

	if (pmove.pm_type == PM_DEAD)
		return;
	if (pmove.waterjumptime)
		return;

	currentspeed = DotProduct (pmove.velocity, wishdir);
	addspeed = wishspeed - currentspeed;
	if (addspeed <= 0)
		return;
	accelspeed = accel*frametime*wishspeed;
	if (accelspeed > addspeed)
		accelspeed = addspeed;

	for (i=0 ; i<3 ; i++)
		pmove.velocity[i] += accelspeed*wishdir[i];
}

void PM_AirAccelerate (vec3_t wishdir, float wishspeed, float accel)
{
	int			i;
	float		addspeed, accelspeed, currentspeed, wishspd = wishspeed;
	float		originalspeed, newspeed, speedcap;

	if (pmove.pm_type == PM_DEAD)
		return;
	if (pmove.waterjumptime)
		return;

	if (movevars.bunnyspeedcap > 0)
	{
		originalspeed = sqrt(pmove.velocity[0]*pmove.velocity[0] +
						pmove.velocity[1]*pmove.velocity[1]);
	}
	else
		originalspeed = 0;	//shh compiler.

	if (wishspd > movevars_maxairspeed)
		wishspd = movevars_maxairspeed;
	currentspeed = DotProduct (pmove.velocity, wishdir);
	addspeed = wishspd - currentspeed;
	if (addspeed <= 0)
		return;
	accelspeed = accel * wishspeed * frametime;
	if (accelspeed > addspeed)
		accelspeed = addspeed;

	for (i=0 ; i<3 ; i++)
		pmove.velocity[i] += accelspeed*wishdir[i];

	if (movevars.bunnyspeedcap > 0)
	{
		newspeed = sqrt(pmove.velocity[0]*pmove.velocity[0] +
					pmove.velocity[1]*pmove.velocity[1]);
		if (newspeed > originalspeed)
		{
			speedcap = movevars.maxspeed * movevars.bunnyspeedcap;
			if (newspeed > speedcap)
			{
				if (originalspeed < speedcap)
					originalspeed = speedcap;
				pmove.velocity[0] *= originalspeed / newspeed;
				pmove.velocity[1] *= originalspeed / newspeed;
			}
		}
	}
}



/*
===================
PM_WaterMove
===================
*/
void PM_WaterMove (void)
{
	int		i;
	vec3_t	wishvel;
	float	wishspeed;
	vec3_t	wishdir;

//
// user intentions
//
	for (i=0 ; i<3 ; i++)
		wishvel[i] = forward[i]*pmove.cmd.forwardmove + right[i]*pmove.cmd.sidemove;

	if (pmove.pm_type != PM_FLY && !pmove.cmd.forwardmove && !pmove.cmd.sidemove && !pmove.cmd.upmove && !pmove.onladder)
	{
		VectorMA(wishvel, movevars.watersinkspeed, pmove.gravitydir, wishvel);
	}
	else
	{
		VectorMA(wishvel, -pmove.cmd.upmove, pmove.gravitydir, wishvel);
	}

	VectorCopy (wishvel, wishdir);
	wishspeed = VectorNormalize(wishdir);

	if (wishspeed > movevars.maxspeed) {
		VectorScale (wishvel, movevars.maxspeed/wishspeed, wishvel);
		wishspeed = movevars.maxspeed;
	}
	wishspeed *= 0.7;

//
// water acceleration
//
	PM_Accelerate (wishdir, wishspeed, movevars.wateraccelerate);

	PM_StepSlideMove (false);
}


/*
*/
void PM_FlyMove (void)
{
	int		i;
	vec3_t	wishvel;
	float	wishspeed;
	vec3_t	wishdir;

	if (pmove.pm_type == PM_6DOF)
	{
		for (i=0 ; i<3 ; i++)
			wishvel[i] = forward[i]*pmove.cmd.forwardmove + right[i]*pmove.cmd.sidemove + up[i]*pmove.cmd.upmove;
	}
	else
	{
		for (i=0 ; i<3 ; i++)
			wishvel[i] = forward[i]*pmove.cmd.forwardmove + right[i]*pmove.cmd.sidemove;

		VectorMA(wishvel, -pmove.cmd.upmove, pmove.gravitydir, wishvel);
	}

	VectorCopy (wishvel, wishdir);
	wishspeed = VectorNormalize(wishdir);

	if (wishspeed > movevars.maxspeed) {
		VectorScale (wishvel, movevars.maxspeed/wishspeed, wishvel);
		wishspeed = movevars.maxspeed;
	}

	PM_Accelerate (wishdir, wishspeed, movevars.accelerate);

	PM_StepSlideMove (false);
}

void PM_LadderMove (void)
{
	int		i;
	vec3_t	wishvel;
	float	wishspeed;
	vec3_t	wishdir;
	vec3_t	start, dest;
	trace_t	trace;

//
// user intentions
//
	for (i=0 ; i<3 ; i++)
		wishvel[i] = forward[i]*pmove.cmd.forwardmove + right[i]*pmove.cmd.sidemove + up[i]*pmove.cmd.upmove;

	if (wishvel[2] >= 100 || wishvel[2] <= -100)	//large up/down move
		wishvel[2]*=10;

	if (pmove.cmd.buttons & 2)
	{
		VectorMA(wishvel, -movevars.maxspeed, pmove.gravitydir, wishvel);
	}

	VectorCopy (wishvel, wishdir);
	wishspeed = VectorNormalize(wishdir);

	if (wishspeed > movevars.maxspeed)
	{
		VectorScale (wishvel, movevars.maxspeed/wishspeed, wishvel);
		wishspeed = movevars.maxspeed;
	}

	PM_Accelerate (wishdir, wishspeed, movevars.wateraccelerate);

// assume it is a stair or a slope, so press down from stepheight above
	VectorMA (pmove.origin, frametime, pmove.velocity, dest);
	VectorMA(dest, -(movevars.stepheight + 1), pmove.gravitydir, start);
	trace = PM_PlayerTrace (start, dest, MASK_PLAYERSOLID);
	if (!trace.startsolid && !trace.allsolid)	// FIXME: check steep slope?
	{	// walked up the step
		VectorCopy (trace.endpos, pmove.origin);
		return;
	}

	PM_FlyMove ();

}

/*
===================
PM_AirMove

===================
*/
void PM_AirMove (void)
{
	int			i;
	float		fmove, smove;
	vec3_t		wishdir;
	float		wishspeed;

	if (pmove.gravitydir[2] == -1 && (pmove.angles[0] == 90 || pmove.angles[0] == -90))
	{	//HACK: attempt to avoid a stupid numerical precision issue.
		//You know its a hack because I'm comparing exact angles.
		vec3_t tmp;
		VectorSet(tmp, pmove.angles[0]*0.99, pmove.angles[1], pmove.angles[2]);
		AngleVectors (tmp, forward, right, up);
	}

	fmove = pmove.cmd.forwardmove;
	smove = pmove.cmd.sidemove;
	VectorMA(forward, -DotProduct(forward, pmove.gravitydir), pmove.gravitydir, forward); //z=0
	VectorMA(right, -DotProduct(right, pmove.gravitydir), pmove.gravitydir, right); //z=0
	VectorNormalize (forward);
	VectorNormalize (right);

	for (i=0 ; i<3 ; i++)
		wishdir[i] = forward[i]*fmove + right[i]*smove;
	VectorMA(wishdir, -DotProduct(wishdir, pmove.gravitydir), pmove.gravitydir, wishdir); //z=0

	wishspeed = VectorNormalize(wishdir);

//
// clamp to server defined max speed
//
	if (wishspeed > movevars.maxspeed)
	{
		wishspeed = movevars.maxspeed;
	}

	if (pmove.onground)
	{
		if (movevars.slidefix)
		{
			if (DotProduct(pmove.velocity, pmove.gravitydir) < 0)
			{
				VectorMA(pmove.velocity, -DotProduct(pmove.velocity, pmove.gravitydir), pmove.gravitydir, pmove.velocity); //z=0
				//pmove.velocity[2] = min(pmove.velocity[2], 0);	// bound above by 0
			}
			PM_Accelerate (wishdir, wishspeed, movevars.accelerate);
			// add gravity
			VectorMA(pmove.velocity, movevars.entgravity * movevars.gravity * frametime, pmove.gravitydir, pmove.velocity);
		}
		else
		{
			VectorMA(pmove.velocity, -DotProduct(pmove.velocity, pmove.gravitydir), pmove.gravitydir, pmove.velocity); //z=0
			PM_Accelerate (wishdir, wishspeed, movevars.accelerate);
		}

		//clear the z out, so we can test if we're moving horizontally relative to gravity
		VectorMA(pmove.velocity, -DotProduct(pmove.velocity, pmove.gravitydir), pmove.gravitydir, wishdir);
		if (!DotProduct(wishdir, wishdir) && !movevars.slidyslopes)
		{
			//clear z if we're not moving
			VectorClear(pmove.velocity);
			return;
		}
		else if (!movevars.slidefix && !movevars.slidyslopes)
			VectorMA(pmove.velocity, -DotProduct(pmove.velocity, pmove.gravitydir), pmove.gravitydir, pmove.velocity); //z=0

		PM_StepSlideMove(false);
	}
	else
	{
		int blocked;

		// not on ground, so little effect on velocity
		PM_AirAccelerate (wishdir, wishspeed, movevars.accelerate);

		// add gravity
		VectorMA(pmove.velocity, movevars.entgravity * movevars.gravity * frametime, pmove.gravitydir, pmove.velocity);

		if (DotProduct(pmove.velocity,pmove.velocity) > 1000*1000)
		{
			//when in a windtunnel, step up from where we are rather than the actual ground in order to more closely match nq.
			//this is needed for r1m5 (770 800 192), just beyond the silver key door.
			blocked = PM_StepSlideMove (false);
		}
		else if (movevars.airstep)
			blocked = PM_StepSlideMove (true);
		else
			blocked = PM_SlideMove ();

		if (movevars.pground && (blocked & BLOCKED_FLOOR))
			pmove.onground = true;
	}
}


cplane_t	groundplane;

/*
=============
PM_CategorizePosition
=============
*/
trace_t PM_TraceLine (vec3_t start, vec3_t end);
void PM_CategorizePosition (void)
{
	vec3_t		point;
	int			cont;
	trace_t		trace;

	if (pmove.gravitydir[0] == 0 && pmove.gravitydir[1] == 0 && pmove.gravitydir[2] == 0)
	{
		pmove.gravitydir[0] = 0;
		pmove.gravitydir[1] = 0;
		pmove.gravitydir[2] = -1;
	}
	if (pmove.pm_type == PM_WALLWALK)
	{
		vec3_t tmin,tmax;
		VectorCopy(pmove.player_mins, tmin);
		VectorCopy(pmove.player_maxs, tmax);

//		//try tracing forwards+down
//		VectorMA(pmove.origin, -48, up, point);
//		VectorMA(point, 48, forward, point);
//		trace = PM_TraceLine(pmove.origin, point);
//		trace.fraction = 1;
//		if (1)//trace.fraction == 1)
		{	//getting desparate
			VectorMA(pmove.origin, -48, up, point);
			VectorMA(point, 48, forward, point);
			trace = PM_TraceLine(pmove.origin, point);
		}
		if (trace.fraction == 1)
		{
			//try tracing directly down only (we may be stepping off a cliff)
			VectorMA(pmove.origin, -48, up, point);
			trace = PM_TraceLine(pmove.origin, point);
		}
		if (trace.fraction == 1)
		{
			vec3_t point2;
			//try tracing back from the cliff to see if we can find the ground beyond
			VectorMA(point, 48, forward, point2);
			VectorMA(point2, 48, forward, point);
			trace = PM_TraceLine(point2, point);
		}
		if (trace.fraction == 1)
		{	//getting desparate
			VectorMA(pmove.origin, -48, up, point);
			VectorMA(point, -48, forward, point);
			trace = PM_TraceLine(pmove.origin, point);
		}

		VectorCopy(tmin, pmove.player_mins);
		VectorCopy(tmax, pmove.player_maxs);

		if (trace.fraction < 1)
			VectorNegate(trace.plane.normal, pmove.gravitydir);
	}

// if the player hull point one unit down is solid, the player
// is on ground

// see if standing on something solid
	VectorAdd(pmove.origin, pmove.gravitydir, point);
	trace.startsolid = trace.allsolid = true;
	VectorClear(trace.endpos);
	if (-DotProduct(pmove.gravitydir, pmove.velocity) > 180)
	{
		pmove.onground = false;
	}
	else if (!movevars.pground || pmove.onground)
	{
		trace = PM_PlayerTracePortals (pmove.origin, point, MASK_PLAYERSOLID, NULL);
		if (!trace.startsolid && trace.fraction < 1 && -DotProduct(pmove.gravitydir, trace.plane.normal) < MIN_STEP_NORMAL)
		{	//if the trace hit a slope, slide down the slope to see if we can find ground below. this should fix the 'base-of-slope-is-slide' bug.
			vec3_t bounce;
			PM_ClipVelocity (pmove.gravitydir, trace.plane.normal, bounce, 2);
			VectorMA(trace.endpos, 1-trace.fraction, bounce, point);
			trace = PM_PlayerTracePortals (trace.endpos, point, MASK_PLAYERSOLID, NULL);
		}

		if (!trace.startsolid && (trace.fraction == 1 || -DotProduct(pmove.gravitydir, trace.plane.normal) < MIN_STEP_NORMAL))
			pmove.onground = false;
		else
		{
			pmove.onground = !trace.startsolid;
			pmove.groundent = trace.entnum;
			groundplane = trace.plane;
			pmove.waterjumptime = 0;
		}

		// standing on an entity other than the world
		if (trace.entnum > 0)
			PM_AddTouchedEnt (trace.entnum);
	}

//
// get waterlevel
//
	pmove.waterlevel = 0;
	pmove.watertype = FTECONTENTS_EMPTY;

	//FIXME: gravitydir
	VectorCopy(pmove.origin, point);
	point[2] = pmove.origin[2] + pmove.player_mins[2] + 1;
	cont = PM_PointContents (point);

	if (cont & FTECONTENTS_FLUID)
	{
		pmove.watertype = cont;
		pmove.waterlevel = 1;
		point[2] = pmove.origin[2] + (pmove.player_mins[2] + pmove.player_maxs[2])*0.5;
		cont = PM_PointContents (point);
		if (cont & FTECONTENTS_FLUID)
		{
			pmove.waterlevel = 2;
			point[2] = pmove.origin[2] + pmove.player_mins[2]+24+DEFAULT_VIEWHEIGHT;
			cont = PM_PointContents (point);
			if (cont & FTECONTENTS_FLUID)
				pmove.waterlevel = 3;
		}
	}

	//bsp objects marked as ladders mark regions to stand in to be classed as on a ladder.
	cont = PM_ExtraBoxContents(pmove.origin);

	if (pmove.physents[0].model)
	{
#ifdef Q3BSPS
		//q3 has surfaceflag-based ladders
		if (pmove.physents[0].model->fromgame == fg_quake3)
		{
			trace_t t;
			vec3_t flatforward, fwd1;

			flatforward[0] = forward[0];
			flatforward[1] = forward[1];
			flatforward[2] = 0;
			VectorNormalize (flatforward);

			VectorMA (pmove.origin, 24, flatforward, fwd1);

			pmove.physents[0].model->funcs.NativeTrace(pmove.physents[0].model, 0, PE_FRAMESTATE, NULL, pmove.origin, fwd1, pmove.player_mins, pmove.player_maxs, pmove.capsule, MASK_PLAYERSOLID, &t);
			if (t.surface && t.surface->flags & Q3SURFACEFLAG_LADDER)
			{
				pmove.onladder = true;
				pmove.onground = false;	// too steep
			}
		}
#endif
		//q2 has contents-based ladders
		if ((cont & FTECONTENTS_LADDER) || ((cont & Q2CONTENTS_LADDER) && pmove.physents[0].model->fromgame == fg_quake2))
		{
			trace_t t;
			vec3_t flatforward, fwd1;

			flatforward[0] = forward[0];
			flatforward[1] = forward[1];
			flatforward[2] = 0;
			VectorNormalize (flatforward);

			VectorMA (pmove.origin, 24, flatforward, fwd1);

			//if we hit a wall when going forwards and we are in a ladder region, then we are on a ladder.
			t = PM_PlayerTrace(pmove.origin, fwd1, MASK_PLAYERSOLID);
			if (t.fraction < 1)
			{
				pmove.onladder = true;
				pmove.onground = false;	// too steep
			}
		}
	}

	if (!movevars.pground && pmove.onground && pmove.pm_type != PM_FLY && pmove.waterlevel < 2)
	{
		// snap to ground so that we can't jump higher than we're supposed to
		if (!trace.startsolid && !trace.allsolid)
			VectorCopy (trace.endpos, pmove.origin);
	}
}


/*
=============
PM_CheckJump
=============
*/
static void PM_CheckJump (void)
{
	if (pmove.pm_type == PM_FLY)
		return;

	if (pmove.pm_type == PM_DEAD)
	{
		pmove.jump_held = true;	// don't jump on respawn
		return;
	}

	if (!(pmove.cmd.buttons & BUTTON_JUMP))
	{
		pmove.jump_held = false;
		return;
	}

	if (pmove.waterjumptime)
		return;

	if (pmove.waterlevel >= 2)
	{	// swimming, not jumping
		float speed;
		pmove.onground = false;

		if (pmove.watertype == FTECONTENTS_WATER)
			speed = 100;
		else if (pmove.watertype == FTECONTENTS_SLIME)
			speed = 80;
		else
			speed = 50;

		VectorMA(pmove.velocity, -speed-DotProduct(pmove.velocity, pmove.gravitydir), pmove.gravitydir, pmove.velocity);
		return;
	}

	if (!pmove.onground)
		return;		// in air, so no effect

	if (pmove.jump_held && !pmove.jump_msec)
		return;		// don't pogo stick

	// check for jump bug
	// groundplane normal was set in the call to PM_CategorizePosition
	if (!movevars.pground && -DotProduct(pmove.gravitydir, pmove.velocity) < 0 && DotProduct(pmove.velocity, groundplane.normal) < -0.1)
	{
		// pmove.velocity is pointing into the ground, clip it
		PM_ClipVelocity (pmove.velocity, groundplane.normal, pmove.velocity, 1);
	}

	pmove.onground = false;
	VectorMA(pmove.velocity, -movevars_jumpspeed, pmove.gravitydir, pmove.velocity);

	if (movevars.ktjump > 0 && pmove.pm_type != PM_WALLWALK)
	{
		if (movevars.ktjump > 1)
			movevars.ktjump = 1;
		if (pmove.velocity[2] < movevars_jumpspeed)
			pmove.velocity[2] = pmove.velocity[2] * (1 - movevars.ktjump)
				+ movevars_jumpspeed * movevars.ktjump;
	}

	pmove.jump_held = true;		// don't jump again until released
	pmove.jump_msec = pmove.cmd.msec;
}

/*
=============
PM_CheckWaterJump
=============
*/
static void PM_CheckWaterJump (void)
{
	vec3_t	spot, spot2;
//	int		cont;
	vec3_t	flatforward;
	trace_t tr;
	vec3_t oldmin, oldmax;

	if (pmove.waterjumptime>0)
		return;
	if (pmove.pm_type == PM_DEAD)
		return;

	// don't hop out if we just jumped in
	if (pmove.velocity[2] < -180)
		return;

	// see if near an edge
	flatforward[0] = forward[0];
	flatforward[1] = forward[1];
	flatforward[2] = 0;
	VectorNormalize (flatforward);

#if 1	//NQ does a traceline, which gives more permissive results. This is required for various maps that have awkward water jumps.
	VectorCopy(pmove.player_mins, oldmin);
	VectorCopy(pmove.player_maxs, oldmax);
	VectorCopy(pmove.origin, spot);
	spot[2] += 8 + 24+pmove.player_mins[2];	//hexen2 fix. calculated from the normal bottom of bbox
	VectorMA (spot, 24, flatforward, spot2);
	tr = PM_TraceLine(spot, spot2);
	VectorCopy(oldmin, pmove.player_mins);
	VectorCopy(oldmax, pmove.player_maxs);
	if (tr.fraction == 1)	//(possibly) give up if open at waist
	{	//NQ bug workaround: NQ does waterjump checks inside prethink, and THEN sets waterlevel after.
		//The player then moves to where waterlevel SHOULD be 3, except you're still allowed to waterjump because of last frame.
		//Which is horrible buggy framerate-dependant behaviour...
		//so lets just try again 2qu up.
		//This'll cause slight prediction issues with other qw engines, and maybe some newly bugged maps, but those maps were probably already buggy with a low enough nq framerate.
		spot[2] += 2;
		spot2[2] += 2;
		tr = PM_TraceLine(spot, spot2);
		VectorCopy(oldmin, pmove.player_mins);
		VectorCopy(oldmax, pmove.player_maxs);
		if (tr.fraction == 1)	//give up if open at waist
			return;
	}
	spot[2] += 24;
	spot2[2] += 24;
	tr = PM_TraceLine(spot, spot2);
	VectorCopy(oldmin, pmove.player_mins);
	VectorCopy(oldmax, pmove.player_maxs);
	if (tr.fraction < 1)	//give up if blocked at eye
		return;
#else
	VectorMA (pmove.origin, 24, flatforward, spot);
	spot[2] += 8 + 24+pmove.player_mins[2];	//hexen2 fix. calculated from the normal bottom of bbox
	cont = PM_PointContents (spot);
	if (!(cont & FTECONTENTS_SOLID))
		return;
	spot[2] += 24;
	cont = PM_PointContents (spot);
	if (cont != FTECONTENTS_EMPTY)
		return;
#endif
	// jump out of water
	VectorScale (flatforward, 50, pmove.velocity);
	pmove.velocity[2] = 310;
	pmove.waterjumptime = 2;	// safety net
	pmove.jump_held = true;		// don't jump again until released
}

/*
=================
PM_NudgePosition

If pmove.origin is in a solid position,
try nudging slightly on all axis to
allow for the cut precision of the net coordinates
=================
*/
static void PM_NudgePosition (void)
{
	vec3_t	base, nudged;
	int		x, y, z;
	int		i;
	static float	sign[] = {0, -1/8.0, 1/8.0};

	VectorCopy (pmove.origin, base);

	//really we want to just use this here
	//base[i] = MSG_FromCoord(MSG_ToCoord(pmove.origin[i], movevars.coordsize), movevars.coordsize);
	//but it has overflow issues, so do things the painful way instead.
	//this stuff is so annoying because we're trying to avoid biasing the position towards 0. you'll see the effects of that if you use a low forwardspeed or low sv_gamespeed etc, but its also noticable with default settings too.
	if (
#ifdef HAVE_LEGACY
			pm_noround.ival ||
#endif
			movevars.coordtype == COORDTYPE_FLOAT_32)	//float precision on the network. no need to truncate.
	{
		VectorCopy (base, nudged);
	}
	else if (movevars.coordtype == COORDTYPE_FIXED_13_3)	//1/8th precision, but don't truncate because that screws everything up.
	{
		for (i=0 ; i<3 ; i++)
		{
			/*if (pmove.velocity[i])
			{	//round in the direction of velocity, which means we're less likely to get stuck.
				if (pmove.velocity[i] >= 0)
					nudged[i] = (qintptr_t)(base[i]*8+0.5f) / 8.0;
				else
					nudged[i] = (qintptr_t)(base[i]*8-0.5f) / 8.0;
			}
			else*/
			{
				if (base[i] >= 0)
					nudged[i] = (qintptr_t)(base[i]*8+0.5f) / 8.0;
				else
					nudged[i] = (qintptr_t)(base[i]*8-0.5f) / 8.0;
			}
		}
	}
	else for (i=0 ; i<3 ; i++)
		nudged[i] = ((qintptr_t) (pmove.origin[i] * 8)) * 0.125;	//legacy compat, which biases towards the origin.

//	VectorCopy (base, pmove.origin);

	//if we're moving, allow that spot without snapping to any grid
//	if (pmove.velocity[0] || pmove.velocity[1] || pmove.velocity[2])
//		if (PM_TestPlayerPosition (pmove.origin, false))
//			return;

	//this is potentially 27 tests, and required for qw compat...
	//with unquantized floors it often succeeds only after 19 checks. which sucks.
	for (z=0 ; z<countof(sign) ; z++)
	{
		for (x=0 ; x<countof(sign) ; x++)
		{
			for (y=0 ; y<countof(sign) ; y++)
			{
				pmove.origin[0] = nudged[0] + sign[x];
				pmove.origin[1] = nudged[1] + sign[y];
				pmove.origin[2] = nudged[2] + sign[z];
				if (PM_TestPlayerPosition (pmove.origin, false))
					return;
			}
		}
	}

	//still not managed it... be more agressive axially.
	for (z=0 ; z<3; z++)
	{
		VectorCopy(base, pmove.origin);
		pmove.origin[z] = nudged[z] + (2/8.0);
		if (PM_TestPlayerPosition (pmove.origin, false))
			return;

		VectorCopy(base, pmove.origin);
		pmove.origin[z] = nudged[z] - (2/8.0);
		if (PM_TestPlayerPosition (pmove.origin, false))
			return;
	}

	//be more aggresssive at moving up, to match NQ
	for (z=1 ; z<movevars.stepheight ; z++)
	{
		for (x=0 ; x<3 ; x++)
		{
			for (y=0 ; y<3 ; y++)
			{
				pmove.origin[0] = nudged[0] + sign[x];
				pmove.origin[1] = nudged[1] + sign[y];
				pmove.origin[2] = nudged[2] + z;
				if (PM_TestPlayerPosition (pmove.origin, false))
					return;
			}
		}
	}

	if (pmove.safeorigin_known && PM_TestPlayerPosition(pmove.safeorigin, false))
		VectorCopy (pmove.safeorigin, pmove.origin);
	else
		VectorCopy (base, pmove.origin);
//	Con_DPrintf ("NudgePosition: stuck\n");
}

/*
===============
PM_SpectatorMove
===============
*/
void PM_SpectatorMove (void)
{
	float	speed, drop, friction, control, newspeed;
	float	currentspeed, addspeed, accelspeed;
	int			i;
	vec3_t		wishvel;
	float		fmove, smove;
	vec3_t		wishdir;
	float		wishspeed;

	// friction

	speed = Length (pmove.velocity);
	if (speed < 1)
	{
		VectorClear (pmove.velocity);
	}
	else
	{
		drop = 0;

		friction = movevars.friction*1.5;	// extra friction
		control = speed < movevars.stopspeed ? movevars.stopspeed : speed;
		drop += control*friction*frametime;

		// scale the velocity
		newspeed = speed - drop;
		if (newspeed < 0)
			newspeed = 0;
		newspeed /= speed;

		VectorScale (pmove.velocity, newspeed, pmove.velocity);
	}

	// accelerate
	fmove = pmove.cmd.forwardmove;
	smove = pmove.cmd.sidemove;

	VectorNormalize (forward);
	VectorNormalize (right);

	for (i=0 ; i<3 ; i++)
		wishvel[i] = forward[i]*fmove + right[i]*smove;
	wishvel[2] += pmove.cmd.upmove;

	VectorCopy (wishvel, wishdir);
	wishspeed = VectorNormalize(wishdir);

	//
	// clamp to server defined max speed
	//
	if (wishspeed > movevars.spectatormaxspeed)
	{
		VectorScale (wishvel, movevars.spectatormaxspeed/wishspeed, wishvel);
		wishspeed = movevars.spectatormaxspeed;
	}

	currentspeed = DotProduct(pmove.velocity, wishdir);
	addspeed = wishspeed - currentspeed;

	// Buggy QW spectator mode, kept for compatibility
	if (pmove.pm_type == PM_OLD_SPECTATOR)
	{
		if (addspeed <= 0)
			return;
	}

	if (addspeed > 0) {
		accelspeed = movevars.accelerate*frametime*wishspeed;
		if (accelspeed > addspeed)
			accelspeed = addspeed;

		for (i=0 ; i<3 ; i++)
			pmove.velocity[i] += accelspeed*wishdir[i];
	}

	// move
	VectorMA (pmove.origin, frametime, pmove.velocity, pmove.origin);
}

float PM_CommandYaw (const usercmd_t *cmd)
{
	const float fine = cmd->fineyaw;
	if (movevars.physicsmode == PHYSMODE_SOURCE && PMSRC_IS_EXACT(movevars.sourceversion) &&
		fine > -720 && fine < 720 && ANGLE2CODE(fine) == cmd->angles[1])
		return fine;
	return SHORT2ANGLE(cmd->angles[1]);
}

/*
=============
PM_PlayerMove

Returns with origin, angles, and velocity modified in place.

Numtouch and touchindex[] will be set if any of the physents
were contacted during the move.
=============
*/
void PM_PlayerMove (float gamespeed)
{
//	int i;
//	int tmp;	//for rounding

	frametime = pmove.cmd.msec * 0.001*gamespeed;
	pmove.numtouch = 0;

	/*FTESurf Patch 325: zeroed HERE, above the PHYSMODE_SOURCE dispatch, and not
	  in PMPlayer_Command.  `pmove` is one global shared by eight call sites and
	  only the Source path ever writes ticksrun, so a QuakeWorld move -- or one of
	  the builtins that drives this with no PMSrc bracketing at all -- would
	  otherwise hand its caller the PREVIOUS mover's count as if it were its own.
	  Zeroing at the single common entry makes "no Source move ran" read as 0
	  rather than as stale, for every present and future caller. */
	pmove.ticksrun = 0;
	pmove.tickused = 0;
	pmove.portalcrossings = 0;	//FTESurf Patch 346
	pmove.gunportalcrossings = 0;

	// take angles directly from command
	pmove.angles[0] = SHORT2ANGLE(pmove.cmd.angles[0]);
	pmove.angles[1] = PM_CommandYaw(&pmove.cmd);
	pmove.angles[2] = SHORT2ANGLE(pmove.cmd.angles[2]);

	//FTESurf: Counter-Strike: Source movement lives in its own module and
	//shares nothing below this line but the trace layer.  Defaults to off,
	//so every other game on this engine keeps QuakeWorld's physics exactly.
	if (movevars.physicsmode == PHYSMODE_AG || movevars.agprofile)
	{
		if (!PMAg_ContextValid(&movevars))
			Host_Error("Refusing movement: unbound or mismatched AG context");
		PMAg_PlayerMove(gamespeed);
		return;
	}
	if (movevars.physicsmode == PHYSMODE_SOURCE)
	{
		PMPlayer_Command (gamespeed);
		return;
	}

	if (pmove.pm_type == PM_NONE || pmove.pm_type == PM_FREEZE)
	{
		PM_CategorizePosition ();
		return;
	}

	AngleVectors (pmove.angles, forward, right, up);

	if (pmove.pm_type == PM_SPECTATOR || pmove.pm_type == PM_OLD_SPECTATOR)
	{
		PM_SpectatorMove ();
		pmove.onground = false;
		return;
	}

	PM_NudgePosition ();

	// set onground, watertype, and waterlevel
	PM_CategorizePosition ();

	if (movevars.autobunny && !pmove.onground)
		pmove.jump_held = false;

	if (pmove.waterlevel == 2 && pmove.pm_type != PM_FLY)
		PM_CheckWaterJump ();

	if (-DotProduct(pmove.gravitydir, pmove.velocity) < 0 || pmove.pm_type == PM_DEAD)
		pmove.waterjumptime = 0;

	if (pmove.waterjumptime)
	{
		pmove.waterjumptime -= frametime;
		if (pmove.waterjumptime < 0)
			pmove.waterjumptime = 0;
	}

	if (pmove.jump_msec)
	{
		pmove.jump_msec += pmove.cmd.msec;
		if (pmove.jump_msec > 50)
			pmove.jump_msec = 0;
	}


	if (!movevars.bunnyfriction)
		PM_CheckJump ();	//qw-style bunny
	PM_Friction ();

	if (pmove.waterlevel >= 2)
		PM_WaterMove ();
	else if (pmove.pm_type == PM_FLY || pmove.pm_type == PM_6DOF)
		PM_FlyMove ();
	else if (pmove.onladder)
		PM_LadderMove ();
	else
		PM_AirMove ();

	if (movevars.bunnyfriction)
		PM_CheckJump ();	//nq-style bunny. note tick rate differences too.

/*	//round to network precision
	for (i = 0; i < 3; i++)
	{
		tmp = floor(pmove.velocity[i]*8 + 0.5);
		pmove.velocity[i] = tmp/8.0;
		tmp = floor(pmove.origin[i]*8 + 0.5);
		pmove.origin[i] = tmp/8.0;
	}
	PM_NudgePosition ();
*/
	// set onground, watertype, and waterlevel for final spot
	PM_CategorizePosition ();

	// this is to make sure landing sound is not played twice
	// and falling damage is calculated correctly
	if (!movevars.pground && pmove.onground && -DotProduct(pmove.gravitydir, pmove.velocity) < -300
		&& DotProduct(pmove.velocity, groundplane.normal) < -0.1)
	{
		PM_ClipVelocity (pmove.velocity, groundplane.normal, pmove.velocity, 1);
	}
}
