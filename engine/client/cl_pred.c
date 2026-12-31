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
#include "winquake.h"
#include "pm_ag.h"
extern unsigned int r_spikes_pmoves;	//pr_csqc.c, FTESurf Patch 1446
extern double r_spikes_pmus, r_spikes_hookus;

cvar_t	cl_predict_extrapolate = CVARD("cl_predict_extrapolate", "", "If 1, enables prediction based upon partial input frames which can change over time resulting in a swimmy feel but does not need to interpolate. If 0, prediction will stay in the past and thus use only completed frames. Interpolation will then be used to smooth movement.\nThis cvar only applies when video and input frames are independant (ie: cl_netfps is set).");
static cvar_t	cl_predict_timenudge = CVARD("cl_predict_timenudge", "0", "A debug feature. You should normally leave this as 0. Nudges local player prediction into the future if positive (resulting in extrapolation), or into the past if negative (resulting in laggy interpolation). Value is in seconds, so small decimals are required. This cvar applies even if input frames are tied to video frames.");
cvar_t	cl_lerp_smooth = CVARD("cl_lerp_smooth", "2", "If 2, will act as 1 when playing demos/singleplayer and otherwise act as if set to 0 (ie: deathmatch).\nIf 1, interpolation will run in the past, resulting in really smooth movement at the cost of latency (even on bunchy german ISDNs).\nIf 0, interpolation will be based upon packet arrival times and may judder due to packet loss.");
static cvar_t	cl_lerp_driftbias = CVARD("cl_lerp_driftbias", "0", "Additional bias, can be set to a negative value to hold interpolation in the past.");
static cvar_t	cl_lerp_driftfrac = CVARD("cl_lerp_driftfrac", "0", "Proportion of the latest time vs the older time to favour drifting towards.");
cvar_t	cl_nopred = CVARD("cl_nopred","0", "Disables clientside movement prediction.");
static cvar_t cl_source_practice_lerp = CVARD("cl_source_practice_lerp", "1", "Pace the slow-practice camera by completed Source ticks, buffering one scaled tick plus a packet. No change to body, physics, timers or eligibility. 0 restores the classic view.");
/*FTESurf Patch 269.  The instrument that found the standing-still velocity
  flicker.  CSQC's hud_veltrace can see that pmove_vel moves between rendered
  frames while pmove_org does not, but it cannot see WHY, because everything
  that produces that pair happens here.  This dumps the final arithmetic of
  CL_PredictMovePNum once per rendered frame: how many replayed commands ran,
  whether the extrapolated partial command ran and which usercmd it copied,
  the movement values in that command, the two velocities being blended and
  the blend fraction.  Self-clearing, like hud_veltrace, so it cannot be left
  on by accident.*/
static cvar_t	cl_predtrace = CVARD("cl_predtrace","0", "Debugging aid: dump this many rendered frames of the prediction's replay/extrapolate/blend arithmetic, then switch itself off.");
/*The trace is RECORDED to memory and printed afterwards, which is not a nicety.
  The first version of this printed four lines per rendered frame as it went and
  measured 200 rendered frames against 199 command frames -- about 50fps, one
  render per command.  That is precisely the regime in which the defect cannot
  occur, because the defect needs MANY rendered frames per command; the console
  writes had throttled the framerate into a clean result.  An instrument that
  destroys the condition it measures reports a pass.  So: record cheaply, dump
  once, and never print from inside the measured window.*/
/*Patch 269b: 512 was sized for ~1300fps, where it spans about 27 command
  frames.  The user reports the defect is worst at ~12000fps, which is ~180
  rendered frames per command -- 512 records would cover under three commands
  and could not show a per-command pattern at all.  4096 spans ~23 commands
  there, and the whole array is a fixed ~500KB of BSS that only exists in a
  debug build's data segment.*/
#define PT_MAX 4096
static struct
{
	int		seq, replays, extrap, btn, cmdmsec;
	int		nopred;		/*Patch 269b: the fix is gated on !nopred, so a frame
						  that took the nopred path still runs the old blend.
						  Not recording this was the hole in 269's verification:
						  a clean dump could have meant "fixed" or "the bad
						  frames were never sampled".*/
	float	msec, f;
	float	cmdf, cmds, cmdu;
	vec3_t	fromvel, tovel, simvel;
	vec3_t	fromorg, toorg, simorg;
	float	vhr, crouchr;	/*P1301: after the roof rewrite and CL_CalcCrouch: the drawn eye is simorg + crouchr + vhr*/
	float	viewheight, crouch;	/*Patch 269b: the reported symptom is "position
								  flickers 0-4", and these two are the only
								  per-frame offsets between simorg and the eye.
								  crouch is the stair smoother; it sweeps.*/
} pt_recs[PT_MAX];
static int pt_count = 0;
static double pt_time0 = 0;	/*Patch 269b: wall clock at the first record, so the
							  verdict reports a MEASURED framerate rather than one
							  inferred from an assumed command rate.*/
/*FTESurf Patch 243.  See the block that reads it in CL_PredictMove.*/
/*FTESurf Patch 269.  See the block that reads it at the end of
  CL_PredictMovePNum.*/
static cvar_t	cl_predict_velblend = CVARD("cl_predict_velblend","2", "How the speed shown is smoothed between frames. 0 none, 1 blend with last server speed, 2 blend with predicted speed (most accurate).");
static cvar_t	cl_predict_freshtype = CVARD("cl_predict_freshtype","1", "Take the decision to predict or interpolate from the newest received player state rather than from the previous frame's copy of it. 0 restores the historical one-frame-stale behaviour, in which the frame a freeze (MOVETYPE_NONE, PM_FREEZE) begins still predicts and the frame it ends still interpolates.");
/*FTESurf Patch 335: master gate on the CSQC per-command prediction hook. The
  hook itself is inert unless the csprogs exports CSQC_PredictPlayerMove; this
  cvar exists so an engine-side 0 is still a bisectable answer.*/
cvar_t	cl_predict_qchook = CVARD("cl_predict_qchook","1", "Let the game's client code predict map triggers like teleports, so they feel instant. 0 off, 1 on.");
/*FTESurf Patch 862: the trigger mirror on a listen server.  See CSQC_PredictListenGated.*/
cvar_t	cl_predict_listen = CVARD("cl_predict_listen","1", "Predict teleports, pushes and speed triggers on a server you host yourself too. 0 off, 1 on.");
/*FTESurf Patch 1588: the warp-op pre-move hook and the predicted hold on a listen server.
  See CSQC_PredictListenOpsGated.*/
cvar_t	cl_predict_listenops = CVARD("cl_predict_listenops","1", "Also predict save loads and resets on a server you host yourself. Needs cl_predict_listen 1. 0 off, 1 on.");
cvar_t	cl_predict_angleexact = CVARD("cl_predict_angleexact","1", "Match a predicted teleport view turn exactly with the server's. 0 off, 1 on.");
cvar_t	cl_predict_angledebug = CVARD("cl_predict_angledebug","0", "Debug: record view turn decisions for predangle_dump. 0 off, 1 record, 2 record more detail.");
static cvar_t	cl_prederror = CVARD("cl_prederror","4", "Print a line when the server's position differs from your predicted one by more than this many units. 0 off.");
//FTESurf Patch 1195: the prederror report.  QC watches the count; prederr_dump writes the ring.
static cvar_t cl_pred_mover_view = CVARFD("cl_pred_mover_view", "1", CVAR_ARCHIVE,
	"Ease small camera corrections next to rotating Source brush movers. Does not change player movement or collision. 0 disables; 2 logs each eased correction.");
static cvar_t	cl_prederror_count = CVARFD("cl_prederror_count","0", CVAR_NOSAVE|CVAR_NOSET, "Set by the game; leave it alone. How many prediction error lines were printed this session.");
static cvar_t	cl_prederror_last = CVARFD("cl_prederror_last","", CVAR_NOSAVE|CVAR_NOSET, "Set by the game; leave it alone. The last prediction error line printed.");
#define PRING_MAX 512		//about 7 s of acks at 72 server frames a second
#define PRING_DUMPS 200		//per session: a server can stuffcmd prederr_dump
typedef struct
{
	double			t;
	int				seq;
	vec3_t			porg, sorg, pvel, svel;
	qbyte			pground, sground, pmtype;
	float			msec;
	short			ang[3];
	int				fm, sm, um;
	unsigned int	buttons;
	qboolean cmdvalid, predvalid;
	int predpm, seedseq, phasehit, parts, ticks;
	float seedcarry;
} pring_t;

typedef struct {
	qboolean valid;
	int sequence, phasehit, parts, ticks;
	float carry;
} pred_diag_seed_t;

static void CL_PredictionDiagAnchor(pred_diag_seed_t *d, int sequence, float carry, qboolean phasehit)
{
	if (d->valid)
		return;
	d->valid = true;
	d->sequence = sequence;
	d->carry = carry;
	d->phasehit = phasehit;
}

static void CL_PredictionDiagKeep(playerview_t *pv, int sequence, int pmtype, int seedseq, float seedcarry, qboolean phasehit, int parts, int ticks)
{
	pv->prop.diag.valid = !IS_NAN(seedcarry);
	pv->prop.diag.sequence = sequence;
	pv->prop.diag.pmtype = pmtype;
	pv->prop.diag.seedseq = seedseq;
	pv->prop.diag.seedcarry = seedcarry;
	pv->prop.diag.phasehit = phasehit;
	pv->prop.diag.parts = parts;
	pv->prop.diag.ticks = ticks;
}

static void CL_PredictionDiagCopy(pring_t *r, const playerview_t *pv, int sequence, qboolean cmdvalid)
{
	r->cmdvalid = cmdvalid;
	r->predvalid = pv->prop.diag.valid && pv->prop.diag.sequence == sequence;
	r->predpm = r->predvalid ? pv->prop.diag.pmtype : 0;
	r->seedseq = r->predvalid ? pv->prop.diag.seedseq : 0;
	r->seedcarry = r->predvalid ? pv->prop.diag.seedcarry : 0;
	r->phasehit = r->predvalid ? pv->prop.diag.phasehit : 0;
	r->parts = r->predvalid ? pv->prop.diag.parts : 0;
	r->ticks = r->predvalid ? pv->prop.diag.ticks : 0;
}

static pring_t pring[MAX_SPLITS][PRING_MAX];
static int pring_head[MAX_SPLITS], pring_n[MAX_SPLITS], pring_lastseq[MAX_SPLITS], pring_dumps, pring_firsti;
static int pring_server[MAX_SPLITS];	//cl.servercount the rows belong to

// P2455: the previous prediction's completed-command bracket, before eye and camera adjustments.
typedef struct
{
	int server, player, seed, to;
	double fromtime, totime;
	float frac;
	vec3_t simorg;
} pred_diag_view_t;
static pred_diag_view_t pred_view[MAX_SPLITS];

#define PRED_DETAIL_MAX 96
typedef struct
{
	int ack, snapshot, mask, oldseed, to;
	float frac, distance;
} pred_detail_t;
static pred_detail_t pred_detail[MAX_SPLITS][PRED_DETAIL_MAX];
static int pred_detail_head[MAX_SPLITS];

extern int CL_PredictionOriginMask(int frame, int seat, int entnum);
static pred_detail_t *CL_PredictionDetail(int seat, int entnum, int snapshot, const pring_t *r)
{
	const inframe_t *in = &cl.inframes[snapshot & UPDATE_MASK];
	pred_detail_t *d;
	vec3_t delta;
	float error2;
	VectorSubtract(r->sorg, r->porg, delta);
	error2 = DotProduct(delta, delta);
	if (IS_NAN(error2) || error2 < 8*8)
		return NULL;
	d = &pred_detail[seat][pred_detail_head[seat]];
	pred_detail_head[seat] = (pred_detail_head[seat]+1) % PRED_DETAIL_MAX;
	d->ack = r->seq;
	d->snapshot = d->mask = d->oldseed = d->to = -1;
	d->frac = d->distance = -1;
	if (snapshot > 0 && in->frameid == snapshot && !in->invalid && in->ackframe == r->seq)
	{
		d->snapshot = snapshot;
		if (cls.fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS)
			d->mask = CL_PredictionOriginMask(snapshot, seat, entnum);
	}
	return d;
}

// Re-sample the ordinary origin blend (including its teleport cut) at the OLD fraction.
// Not frame-to-frame travel, a camera measurement or an attribution to the ACK alone.
static void CL_PredictionReblend(pred_detail_t *d, const pred_diag_view_t *old,
	double fromtime, double totime, const vec3_t from, const vec3_t to)
{
	vec3_t move, delta;
	float f = old->frac, dist2;
	int i;
	if (old->seed >= d->ack || old->fromtime != fromtime || old->totime != totime)
		return;
	VectorSubtract(to, from, move);
	if (DotProduct(move, move) > 128*128)
		VectorSubtract(to, old->simorg, delta);
	else
		for (i = 0; i < 3; i++)
			delta[i] = ((1-f)*from[i] + f*to[i]) - old->simorg[i];
	dist2 = DotProduct(delta, delta);
	if (IS_NAN(dist2))
		return;
	d->oldseed = old->seed;
	d->to = old->to;
	d->frac = f;
	d->distance = sqrt(dist2);
}

/* P1301: each full predicted command's Source eye height after P916's roof clip, by sequence.
   A rendered frame lerps the feet between two ticks; the clipped eye must follow, or under a
   sloping roof it holds one tick's limit and then steps (surf_classics: 2-13 units at 66 Hz). */
#define SRCEYE_RING 64
typedef struct
{
	int			frame, servercount;
	vec3_t		feet;	//a kept eye is used only while from.state is still here
	float		eye;	//world z, as P917's limit
	float		raw;	//P1686: the unclipped eye offset, lerped under a clip too
	qboolean	clipped;
} srceye_t;
static srceye_t srceye[MAX_SPLITS][SRCEYE_RING];
/*FTESurf P2313: every finalised command's propagated (never networked) state, so a seed from an older ack than
  prop.sequence still gets its duck/jump state.  surf_anubis (13 prederror reports, 12 Dec): an ack jump S->N within
  15 ms of N's send finalised S+1, which no snapshot acknowledges; the next frame's seed fell back to S (the newest ack
  <= prop.sequence) with a zeroed pmsrc, the held duck counted as a new press and lifted the body 8.5 u
  clear of an 8 u teleport slab.  P2267's lobby no-collide size 0 keeps PMPlayer_FollowServer out.*/
#define PROPRING UPDATE_BACKUP	//the replay finalises up to 63 past its seed
static struct playerpredprop_s cl_propring[MAX_SPLITS][PROPRING];
static int cl_propring_server[MAX_SPLITS], cl_propring_last[MAX_SPLITS];
static const struct playerpredprop_s *CL_PropRing (int seat, int frame)
{
	const struct playerpredprop_s *p = &cl_propring[seat][frame & (PROPRING-1)];
	if (cl_propring_server[seat] != cl.servercount || frame > cl_propring_last[seat])
		return NULL;	//another connection's numbers, or not finalised yet
	return (frame && p->sequence == frame) ? p : NULL;
}
void CL_PropRingClear (void)	//CL_ClearState: a reconnect to the same map keeps cl.servercount (NQ: always 0)
{
	memset(cl_propring, 0, sizeof(cl_propring));
	memset(cl_propring_last, 0, sizeof(cl_propring_last));
	memset(pred_view, 0, sizeof(pred_view));
	memset(pred_detail, 0, sizeof(pred_detail));
}
static void CL_PropRingKeep (int seat, const struct playerpredprop_s *prop)
{
	//a new map or connection restarts the command numbers (Netchan_Setup): the old rows are another game's. Not on a
	//small step back: every frame re-finalises from the seed up, and the seed's own row must survive (pring's rule).
	if (cl_propring_server[seat] != cl.servercount || prop->sequence + UPDATE_BACKUP < cl_propring_last[seat])
		memset(cl_propring[seat], 0, sizeof(cl_propring[seat]));
	cl_propring_server[seat] = cl.servercount;
	cl_propring_last[seat] = prop->sequence;
	cl_propring[seat][prop->sequence & (PROPRING-1)] = *prop;
}
static void CL_PropApply (player_state_t *state, const struct playerpredprop_s *p)
{
	if (!(cls.z_ext & Z_EXT_PF_ONGROUND))
		state->onground = p->onground;
	if (!(cls.z_ext & Z_EXT_PM_TYPE))
		state->jump_held = p->jump_held;
	state->jump_msec = p->jump_msec;
	state->waterjumptime = p->waterjumptime;
	state->pmsrc = p->pmsrc;
	if (!(cls.fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS))
		VectorCopy(p->gravitydir, state->gravitydir);
}

static void CL_SourceEyeKeep (int seat, int frame, const vec3_t feet)
{
	srceye_t *e = &srceye[seat][frame & (SRCEYE_RING-1)];
	e->frame = frame;
	e->servercount = cl.servercount;
	VectorCopy(feet, e->feet);
	e->eye = feet[2] + pmove.viewheight;
	e->raw = movevars.physicsmode == PHYSMODE_SOURCE ? PMPlayer_PostureEye() : pmove.viewheight;
	e->clipped = movevars.physicsmode == PHYSMODE_SOURCE && pmove.pm_type == PM_NORMAL && pmove.viewheight < e->raw;
}
#define PRING_KEEP 120		//report files kept in data/prederr/ (a report is two)
static cvar_t	cl_pushlatency = CVAR("pushlatency","-999");

extern float	pm_airaccelerate;

extern usercmd_t cl_pendingcmd[MAX_SPLITS];

#ifdef Q2CLIENT
#define	MAX_PARSE_ENTITIES	1024
extern entity_state_t	clq2_parse_entities[MAX_PARSE_ENTITIES];

char *Get_Q2ConfigString(int i);

void VARGS Q2_Pmove (q2pmove_t *pmove);
#define	Q2PMF_DUCKED			1
#define	Q2PMF_JUMP_HELD		2
#define	Q2PMF_ON_GROUND		4
#define	Q2PMF_TIME_WATERJUMP	8	// pm_time is waterjump
#define	Q2PMF_TIME_LAND		16	// pm_time is time before rejump
#define	Q2PMF_TIME_TELEPORT	32	// pm_time is non-moving time
#define Q2PMF_NO_PREDICTION	64	// temporarily disables prediction (used for grappling hook)

static struct
{
	vec3_t origin;
	int seq;
} cl_predictions[MAX_SPLITS][UPDATE_BACKUP];


/*
===================
CL_CheckPredictionError
===================
*/
void CLQ2_CheckPredictionError (void)
{
	int		frame;
	int		delta[3];
	int		i;
	int		len;
	int		seat;
	q2player_state_t *ps;
	playerview_t *pv;

	for (seat = 0; seat < cl.splitclients; seat++)
	{
		ps = &cl.q2frame.seat[seat].playerstate;
		pv = &cl.playerview[seat];

		if (cl_nopred.value || (ps->pmove.pm_flags & Q2PMF_NO_PREDICTION))
			continue;

		// calculate the last usercmd_t we sent that the server has processed
		frame = cl.ackedmovesequence;
		frame &= (UPDATE_MASK);

		if (cl_predictions[seat][frame].seq != cl.ackedmovesequence)
			continue;

		// compare what the server returned with what we had predicted it to be
		VectorSubtract (ps->pmove.origin, cl_predictions[seat][frame].origin, delta);

		// save the prediction error for interpolation
		len = abs(delta[0]) + abs(delta[1]) + abs(delta[2]);
		if (len > 640)	// 80 world units
		{	// a teleport or something
			VectorClear (pv->prediction_error);
		}
		else
		{
//			if (/*cl_showmiss->value && */(delta[0] || delta[1] || delta[2]) )
//				Con_Printf ("prediction miss on %i: %i\n", cl.q2frame.serverframe,
//				delta[0] + delta[1] + delta[2]);

			VectorCopy (ps->pmove.origin, cl_predictions[seat][frame].origin);

			// save for error itnerpolation
			for (i=0 ; i<3 ; i++)
				pv->prediction_error[i] = delta[i]*0.125;
		}
	}
}


/*
====================
CL_ClipMoveToEntities

====================
*/
int predignoreentitynum;
void CLQ2_ClipMoveToEntities ( vec3_t start, vec3_t mins, vec3_t maxs, vec3_t end, trace_t *tr )
{
	int			i;
	trace_t		trace;
	float		*angles;
	entity_state_t	*ent;
	int			num;
	model_t		*cmodel;
	vec3_t		bmins, bmaxs;

	for (i=0 ; i<cl.q2frame.num_entities ; i++)
	{
		num = (cl.q2frame.parse_entities + i)&(MAX_PARSE_ENTITIES-1);
		ent = &clq2_parse_entities[num];

		if (ent->solidsize == ES_SOLID_NOT)
			continue;

		if (ent->number == predignoreentitynum)
			continue;

		if (ent->solidsize == ES_SOLID_BSP)
		{	// special value for bmodel
			cmodel = cl.model_precache[ent->modelindex];
			if (!cmodel)
				continue;
			angles = ent->angles;
		}
		else
		{	// encoded bbox
			COM_DecodeSize(ent->solidsize, bmins, bmaxs);
			cmodel = CM_TempBoxModel (bmins, bmaxs);
			angles = vec3_origin;	// boxes don't rotate
		}

		if (tr->allsolid)
			return;

		World_TransformedTrace (cmodel, 0, 0, start, end, mins, maxs, false, &trace, ent->origin, angles, MASK_PLAYERSOLID);

		if (trace.allsolid || trace.startsolid || trace.fraction < tr->fraction)
		{
			trace.ent = (struct edict_s *)ent;
			*tr = trace;
		}
	}
}


/*
================
CL_PMTrace
================
*/
q2trace_t	VARGS CLQ2_PMTrace (vec3_t start, vec3_t mins, vec3_t maxs, vec3_t end)
{
	q2trace_t	q2t;
	trace_t		t;

	// check against world
	cl.worldmodel->funcs.NativeTrace(cl.worldmodel, 0, NULLFRAMESTATE, NULL, start, end, mins, maxs, false, MASK_PLAYERSOLID, &t);
	if (t.fraction < 1.0)
		t.ent = (struct edict_s *)1;

	// check all other solid models
	CLQ2_ClipMoveToEntities (start, mins, maxs, end, &t);

	q2t.allsolid = t.allsolid;
	q2t.contents = t.contents;
	VectorCopy(t.endpos, q2t.endpos);
	q2t.ent = t.ent;
	q2t.fraction = t.fraction;
	q2t.plane = t.plane;
	q2t.startsolid = t.startsolid;
	q2t.surface = t.surface;

	return q2t;
}

int		VARGS CLQ2_PMpointcontents (vec3_t point)
{
	int			i;
	entity_state_t	*ent;
	int			num;
	model_t		*cmodel;
	int			contents;
	vec3_t		axis[3], relpos;

	contents = cl.worldmodel->funcs.PointContents(cl.worldmodel, NULL, point);

	for (i=0 ; i<cl.q2frame.num_entities ; i++)
	{
		num = (cl.q2frame.parse_entities + i)&(MAX_PARSE_ENTITIES-1);
		ent = &clq2_parse_entities[num];

		if (ent->solidsize != ES_SOLID_BSP) // special value for bmodel
			continue;

		cmodel = cl.model_precache[ent->modelindex];
		if (!cmodel)
			continue;

		AngleVectors (ent->angles, axis[0], axis[1], axis[2]);
		VectorNegate(axis[1], axis[1]);
		VectorSubtract(point, ent->origin, relpos);
		contents |= cmodel->funcs.PointContents(cmodel, axis, relpos);
	}

	return contents;
}

/*
=================
CL_PredictMovement

Sets cl.predicted_origin and cl.predicted_angles
=================
*/
static void CLQ2_UserCmdToQ2(q2usercmd_t *out, const usercmd_t *cmd)
{
	out->msec = cmd->msec;
	out->buttons = cmd->buttons;
	VectorCopy(cmd->angles, out->angles);
	out->forwardmove = cmd->forwardmove;
	out->sidemove = cmd->sidemove;
	out->upmove = cmd->upmove;
	out->impulse = cmd->impulse;
	out->lightlevel = cmd->lightlevel;
}
static void CLQ2_PredictMovement (int seat)	//q2 doesn't support split clients.
{
	int			ack, current;
	int			frame;
	int			oldframe;
	q2pmove_t	pm;
	int			step;
	int			oldz;
	int			i;
	q2player_state_t *ps = &cl.q2frame.seat[seat].playerstate;
	playerview_t *pv = &cl.playerview[seat];

	if (cls.state != ca_active)
		return;

//	if (cl_paused->value)
//		return;
	
	if (cl_nopred.value || cls.demoplayback || (ps->pmove.pm_flags & Q2PMF_NO_PREDICTION))
	{	// just set angles
		for (i=0 ; i<3 ; i++)
		{
			pv->predicted_angles[i] = pv->viewangles[i] + SHORT2ANGLE(ps->pmove.delta_angles[i]);
		}
		return;
	}
	ack = cl.ackedmovesequence;	//index was received
	current = cl.movesequence;	//count generated, [current] is thus invalid.

	// if we are too far out of date, just freeze
	if (current - ack >= UPDATE_MASK)
	{
//		if (cl_showmiss->value)
//			Con_Printf ("exceeded CMD_BACKUP\n");
		return;
	}

	// copy current state to pmove
	memset (&pm, 0, sizeof(pm));
	pm.trace = CLQ2_PMTrace;
	pm.pointcontents = CLQ2_PMpointcontents;

	pm_airaccelerate = atof(Get_Q2ConfigString(Q2CS_AIRACCEL));

	pm.s = ps->pmove;

//	SCR_DebugGraph (current - ack - 1, 0);

	frame = 0;

	predignoreentitynum = cl.q2frame.seat[seat].clientnum+1;//cl.playerview[seat].playernum+1;

	// run frames
	while (++ack < current)
	{
		frame = ack & (UPDATE_MASK);
		CLQ2_UserCmdToQ2(&pm.cmd, &cl.outframes[frame].cmd[seat]);
		Q2_Pmove (&pm);

		// save for debug checking
		VectorCopy (pm.s.origin, cl_predictions[seat][frame].origin);
		cl_predictions[seat][frame].seq = ack;
	}

	if (cl_pendingcmd[seat].msec)
	{
		CLQ2_UserCmdToQ2(&pm.cmd, &cl_pendingcmd[seat]);
		Q2_Pmove (&pm);
	}

	oldframe = (ack-1) & (UPDATE_MASK);
	oldz = cl_predictions[seat][oldframe].origin[2];
	step = pm.s.origin[2] - oldz;
	if (step > 63 && step < 160 && (pm.s.pm_flags & Q2PMF_ON_GROUND) )
	{
		pv->predicted_step = step * 0.125;
		pv->predicted_step_time = realtime;// - host_frametime;// * 0.5;
	}

	pv->onground = !!(pm.s.pm_flags & Q2PMF_ON_GROUND);


	// copy results out for rendering
	pv->predicted_origin[0] = pm.s.origin[0]*0.125;
	pv->predicted_origin[1] = pm.s.origin[1]*0.125;
	pv->predicted_origin[2] = pm.s.origin[2]*0.125;

	VectorScale (pm.s.velocity, 0.125, pv->simvel);
	VectorCopy (pm.viewangles, pv->predicted_angles);
}

/*
=================
CL_NudgePosition

If pmove.origin is in a solid position,
try nudging slightly on all axis to
allow for the cut precision of the net coordinates
=================
*/
void CL_NudgePosition (void)
{
	vec3_t	base;
	int		x, y;

	if (cl.worldmodel->funcs.PointContents (cl.worldmodel, NULL, pmove.origin) == FTECONTENTS_EMPTY)
		return;

	VectorCopy (pmove.origin, base);
	for (x=-1 ; x<=1 ; x++)
	{
		for (y=-1 ; y<=1 ; y++)
		{
			pmove.origin[0] = base[0] + x * 1.0/8;
			pmove.origin[1] = base[1] + y * 1.0/8;
			if (cl.worldmodel->funcs.PointContents (cl.worldmodel, NULL, pmove.origin) == FTECONTENTS_EMPTY)
				return;
		}
	}
	Con_DPrintf ("CL_NudgePosition: stuck\n");
}

#endif

/*
==============
CL_PredictUsercmd
==============
*/
/*FTESurf Patch 335: CL_PredictUsercmd runs for MORE than the local player --
  cl_ents.c pose-predicts every other predicted entity through it with a
  synthetic command whose sequence is 0, and pr_csqc's runplayerphysics has
  its own copy.  The CSQC trigger hook must fire ONLY for the seat's own
  replay chain: its angle snap writes the real view, and its per-chain state
  is keyed on the chain's sequences.  Set around the two calls in
  CL_PredictMovePNum and tested beside the hook.*/
static qboolean cl_pred_localchain;
static int cl_pred_diag_parts, cl_pred_diag_ticks;
/* P924: packet snapshots never contained msec_carry. A player's last rendered
   prop is not an authoritative command's phase. One string stat keeps its tag
   and value atomic even when the stat sender runs out of packet space. */
// Patch 1589: CS 1.6's tiredness after the tagged command, seeded with the phase (never networked otherwise).
static float cl_srcstamina[MAX_SPLITS][UPDATE_BACKUP];
static qboolean cl_srcstaminavalid[MAX_SPLITS][UPDATE_BACKUP];
static unsigned int cl_srckeys[MAX_SPLITS][UPDATE_BACKUP];	//Patch 3045: and the new ahop's keys and legs, 0 if not said
void CL_CacheSourcePhase(int seat, const char *text)
{
	float stamina = 0;
	qboolean hasstamina = false;
	unsigned long owner, lo, hi;
	unsigned int tag, slot, keys = 0;
	const char *p;
	char *end;
	float phase, tick = movevars.ticrate < 0.001f ? 0.015f : movevars.ticrate;

	if (seat < 0 || seat >= MAX_SPLITS || IS_NAN(tick) || !text || !*text || strlen(text) >= 64 ||
		strcmp(InfoBuf_ValueForKey(&cl.serverinfo, "fs_sourcephase"), "1"))
		return;
	// strtoul overflow is defined and rejected by the bounds; scanf overflow is not.
	p = text;
	if (*p < '0' || *p > '9') return;
	owner = strtoul(p, &end, 10);
	if (*end != ':' || owner != (unsigned int)(cl.playerview[seat].playernum + 1)) return;
	p = end + 1;
	if (*p < '0' || *p > '9') return;
	lo = strtoul(p, &end, 10);
	if (*end != ':' || lo > 65535) return;
	p = end + 1;
	if (*p < '0' || *p > '9') return;
	hi = strtoul(p, &end, 10);
	if (*end != ':' || hi > 65535) return;
	p = end + 1;
	phase = strtof(p, &end);
	if (end != p && *end == ':' && movevars.profilekind == PMPROFILE_CS16)
	{
		p = end + 1;
		stamina = strtof(p, &end);
		if (end == p || IS_NAN(stamina) || stamina < 0 || stamina > 2000) return;
		hasstamina = true;
	}
	if (end != p && *end == ':' && end[1] == 'k' && end[2] >= '0' && end[2] <= '9' && PMMover_KeyRules())
	{	//Patch 3045
		keys = strtoul(end + 2, &end, 10);
		if (keys < PMKEYS_WIREON || keys >= PMKEYS_WIREON*2) return;
	}
	if (end == p || *end || IS_NAN(phase) || phase < 0 || phase >= tick) return;
	tag = ((unsigned int)hi << 16) | (unsigned int)lo;
	slot = tag & UPDATE_MASK;
	cl_srcstamina[seat][slot] = stamina;
	cl_srcstaminavalid[seat][slot] = hasstamina;
	cl_srckeys[seat][slot] = keys;
	cl.sourcephase[seat][slot].sequence = tag;
	cl.sourcephase[seat][slot].owner = owner;
	cl.sourcephase[seat][slot].carry = phase;
	cl.sourcephase[seat][slot].valid = true;
}

static qboolean CL_PredictSourcePhase(int seat, int sequence, player_state_t *state)
{
	unsigned int slot, localowner = cl.playerview[seat].playernum + 1;
	float phase, tick = movevars.ticrate < 0.001f ? 0.015f : movevars.ticrate;

	if ((movevars.physicsmode != PHYSMODE_SOURCE && movevars.physicsmode != PHYSMODE_AG) || IS_NAN(tick) ||
		strcmp(InfoBuf_ValueForKey(&cl.serverinfo, "fs_sourcephase"), "1"))
		return false;
	if (cl.playerview[seat].source_return.minack && sequence <= cl.playerview[seat].source_return.minack)
		return false; // the neutral prepared seed has reset phase, even if a stat string is stale
	CL_CacheSourcePhase(seat, cl.playerview[seat].statsstr[STAT_FS_SOURCEPHASE]);
	// Keep phases at receipt, including packets read between rendered frames.
	slot = (unsigned int)sequence & UPDATE_MASK;
	if (!cl.sourcephase[seat][slot].valid ||
		cl.sourcephase[seat][slot].sequence != (unsigned int)sequence ||
		cl.sourcephase[seat][slot].owner != localowner)
		return false;
	phase = cl.sourcephase[seat][slot].carry;
	if (phase < 0 || phase >= tick) return false;
	state->pmsrc.msec_carry = phase;
	if (movevars.profilekind == PMPROFILE_CS16 && cl_srcstaminavalid[seat][slot])
		state->pmsrc.stamina = cl_srcstamina[seat][slot];
	if (cl_srckeys[seat][slot] && PMMover_KeyRules())
		PMMover_KeysFromWire(cl_srckeys[seat][slot], &state->pmsrc.movekeys, &state->pmsrc.movelegs);
	return true;
}

/*
FTESurf Patch 1720: the prediction memo.

Prediction replays every unacknowledged command each rendered frame (cl_pred.c CL_PredictMovePNum): at 150 ms on a
100-tick map, 11-12 commands a frame, and most of them ran last frame from exactly the same state.  PM_PlayerMove is a
function of the pmove state it starts from (all of it but the physents and the touch list, which it rebuilds), the
movevars, the physents, the game speed, the collision models (BIH's epoch) and the pm_/bih_ cvars it reads (their
epoch, cvar.c) -- its per-command scratch is reset each command (Patch 1467).  So a move whose inputs are byte-for-byte
those of one already run gets that run's result instead of running again.  The CSQC hooks either side of the move
(CSQC_PredictPlayerPreMove before, CSQC_PredictPlayerMove after) still run for every command as before, so QC's replay
chain, its triggers and anything it imposes on the move are untouched; a hook that changes the state makes the next
command's inputs differ, and that command runs.  Only the main thread uses it (TAS rollout workers run their own moves).
Review 1: also keyed are the cvars the traces read under other names (sv_prop_collision, r_meshpitch/roll); pmove.c's
forward/right/up are kept and restored; a move during which a portal's camera_transform QC ran is never kept (pm_portalqc);
not used for the QuakeWorld mover (groundplane persists), beside terrain, or under pm_dispprobe/pm_ladderprobe.

cl_predict_memo 0: run every move, as before.  1: reuse (default).  2: reuse, but also run every reused move and compare
the result byte for byte (must be 0 differences): cl_predict_memostats.
*/
cvar_t	cl_predict_memo = CVARFD("cl_predict_memo", "1", CVAR_NOTFROMSERVER|CVAR_NOSAVE, "Speeds up prediction by reusing identical moves. 0 off, 1 on, 2 on with a self-check for testing.");
/*
FTESurf Patch 1742: Source's prediction optimisation (cl_pred_optimize).  Each rendered frame replays the unacknowledged
commands from the server's state for the command it last finalised (pv->prop.sequence).  When a snapshot moves that
base on, the server's state is the authority, but it is the same simulation with the same inputs, so it differs from
what the client predicted for that command only by what the wire rounds away -- and every later command then starts
from different bytes, so Patch 1720's memo reran them all: at sv_minping 300 prediction was 1.80 ms of bhop_canals'
3.63 ms frame.  When the server's origin and velocity agree with the prediction within these tolerances (and its
ground and jump state match), the replay starts from the prediction instead and the memo answers every older command;
a real disagreement (a push, a teleport, a missed input) is past them and snaps to the server as before.  Each kept
base is within the tolerance of that snapshot, so the client never sits further off than that (it does not add up);
measured agreement is origin within 0.01 and velocity within ~0.24, so the defaults are tight on purpose (review 1: at
0.25 a slow error -- the wire-rounded velocity a snap takes, an unpredicted slow push -- built up and popped in one
step).  The server's simulation is untouched; the prederr ring still compares the server's state with the prediction.
*/
cvar_t	cl_predict_keep = CVARFD("cl_predict_keep", "1", CVAR_NOTFROMSERVER|CVAR_NOSAVE, "Keep your own prediction when the server agrees closely, instead of restarting from the server. 0 off, 1 on.");
cvar_t	cl_predict_keep_origin = CVARFD("cl_predict_keep_origin", "0.03", CVAR_NOTFROMSERVER|CVAR_NOSAVE, "How far in units the server position may differ from your prediction and still be kept. At most 1.");
cvar_t	cl_predict_keep_velocity = CVARFD("cl_predict_keep_velocity", "0.5", CVAR_NOTFROMSERVER|CVAR_NOSAVE, "How far in units per second the server speed may differ from your prediction and still be kept. At most 8.");
static unsigned int pkeep_kept, pkeep_snapped;
static qboolean CL_PredictKeepAgrees(const player_state_t *s, const playerview_t *pv)
{
	vec3_t d;
	float to = cl_predict_keep_origin.value, tv = cl_predict_keep_velocity.value;
	int k;
	for (k = 0; k < 3; k++)
		if (!isfinite(s->origin[k]) || !isfinite(s->velocity[k]) || !isfinite(pv->prop.origin[k]) || !isfinite(pv->prop.velocity[k]))
			return false;
	if (!(to >= 0) || !(tv >= 0))
		return false;
	to = min(to, 1);	//review 1: a big tolerance would hide a teleport or reset locally
	tv = min(tv, 8);
	if ((cls.fteprotocolextensions2 & PEXT2_EXACTVELOCITY) && (cls.ezprotocolextensions1 & EZPEXT1_FLOATENTCOORDS))
	{	//P2970: nothing is rounded on the wire, so a difference is a real one: take the server's
		to = min(to, 0.002f);
		tv = min(tv, 0.01f);
	}
	VectorSubtract(s->origin, pv->prop.origin, d);
	if (DotProduct(d, d) > to * to)
		return false;
	VectorSubtract(s->velocity, pv->prop.velocity, d);
	if (DotProduct(d, d) > tv * tv)
		return false;
	if ((cls.z_ext & Z_EXT_PF_ONGROUND) && !s->onground != !pv->prop.onground)
		return false;
	if ((cls.z_ext & Z_EXT_PM_TYPE) && !s->jump_held != !pv->prop.jump_held)
		return false;
	return true;
}
//the replay's base: a copy of the server's state carrying the prediction's origin, velocity, ground and jump, when they agree
static player_state_t *CL_PredictKeep(playerview_t *pv, player_state_t *s, player_state_t *keep)
{
	if (!cl_predict_keep.ival || s == keep || !CL_PredictKeepAgrees(s, pv))
		return s;
	*keep = *s;
	VectorCopy(pv->prop.origin, keep->origin);
	VectorCopy(pv->prop.velocity, keep->velocity);
	keep->onground = pv->prop.onground;
	keep->jump_held = pv->prop.jump_held;
	return keep;
}

// A long replay and the fractional preview compete for the same buckets, even when all their inputs are stable.
// Keep a few entries per bucket. Hashes only select candidates; neither input comparison is relaxed.
cvar_t cl_predict_memo_assoc = CVARFD("cl_predict_memo_assoc", "1", CVAR_NOTFROMSERVER|CVAR_NOSAVE, "Use a four-way prediction memo instead of one entry per bucket. 0 selects the original cache for comparison.");
cvar_t cl_predict_memo_telemetry = CVARFD("cl_predict_memo_telemetry", "1", CVAR_NOTFROMSERVER|CVAR_NOSAVE, "Ignore previous-move tick and portal counters in the prediction memo input. 0 keeps them in the key for comparison.");
static cvar_t cl_predict_memo_world = CVARFD("cl_predict_memo_world", "1", CVAR_NOTFROMSERVER|CVAR_NOSAVE, "Reuse collision-list work while the ordered physent list and collision epoch are unchanged. 0 disables this shortcut; 2 verifies against the original checks.");
#define PMMEMO_SLOTS	256
#define PMMEMO_WAYS	4
#define PMMEMO_KEYMAX	(32*1024)
#define PMMEMO_TOUCHMAX	32
#define PMI_A1	offsetof(playermove_t, physents)
#define PMI_B0	offsetof(playermove_t, cmd)
#define PMI_B1	offsetof(playermove_t, numtouch)
#define PMI_C0	offsetof(playermove_t, onground)
#define PMI_SIZE	(PMI_A1 + (PMI_B1 - PMI_B0) + (sizeof(playermove_t) - PMI_C0))
typedef struct
{
	unsigned int hash, used;
	int keylen, keycap;
	qbyte *key;
	int rellen, relcap;	//FTESurf Patch 1733: the reached physents' bytes in rel
	qbyte *rel;
	uint64_t worldserial;	//nonzero only after checking this entry against that exact list
	vec3_t omins, omaxs, bmins, bmaxs;	//the move's query origins and player-box union (pmovetst.c PM_MemoQ)
	qbyte *img;		//PMI_SIZE: pmove after the move, but the physents and the touch list
	vec3_t fwd, rt, upv;	//pmove.c's forward/right/up after it (review 1)
	int numtouch;
	int touchindex[PMMEMO_TOUCHMAX];
	vec3_t touchvel[PMMEMO_TOUCHMAX];
} pmmemo_t;
static pmmemo_t pmmemo[PMMEMO_SLOTS][PMMEMO_WAYS];
static unsigned int pmmemo_clock;
static unsigned int pmmemo_hits, pmmemo_runs, pmmemo_unkeyed, pmmemo_checked, pmmemo_bad;
static unsigned int pmmemo_relmiss, pmmemo_occupied;
static unsigned int pmmemo_world_kept, pmmemo_world_changed, pmmemo_world_checked, pmmemo_world_bad;
static unsigned int pmmemo_timed;
static double pmmemo_us;
static struct
{
	physent_t physents[MAX_PHYSENTS];
	int count, epoch, skipent, ownbox;
	uint64_t serial;
	qboolean anyslide, unkeyed;
	qbyte portals[PMMEMO_KEYMAX];
	int portallen;
} pmmemo_world;
extern int cvar_physepoch;			//cvar.c, FTESurf Patch 1720
extern int BIH_CollisionEpoch(void);	//com_bih.c
extern cvar_t pm_dispprobe, pm_ladderprobe;
extern vec3_t forward, right, up;		//pmove.c: written by the move, read after it (CL_CatagorizePosition)
extern FTE_TLS int pm_portalqc;			//pmove.c: portal camera_transform QC runs
extern FTE_TLS qboolean pm_memoq;			//pmovetst.c, FTESurf Patch 1733: the move's query box
extern FTE_TLS vec3_t pm_memoq_omins, pm_memoq_omaxs, pm_memoq_bmins, pm_memoq_bmaxs;
extern qboolean PM_PhysentReachesBox (const physent_t *pe, const vec3_t omins, const vec3_t omaxs, const vec3_t bmins, const vec3_t bmaxs);
static void PMMemo_Image(qbyte *out)
{
	const qbyte *p = (const qbyte *)&pmove;
	memcpy(out, p, PMI_A1);
	memcpy(out + PMI_A1, p + PMI_B0, PMI_B1 - PMI_B0);
	memcpy(out + PMI_A1 + (PMI_B1 - PMI_B0), p + PMI_C0, sizeof(playermove_t) - PMI_C0);
}
static void PMMemo_Restore(const qbyte *in)
{
	qbyte *p = (qbyte *)&pmove;
	memcpy(p, in, PMI_A1);
	memcpy(p + PMI_B0, in + PMI_A1, PMI_B1 - PMI_B0);
	memcpy(p + PMI_C0, in + PMI_A1 + (PMI_B1 - PMI_B0), sizeof(playermove_t) - PMI_C0);
}
#define PMMEMO_PUT(x) do { if (n + (int)sizeof(x) > PMMEMO_KEYMAX) return -1; memcpy(key + n, &(x), sizeof(x)); n += sizeof(x); } while (0)
//a physent's fields, as the key holds them
static int PMMemo_Physent(qbyte *key, int n, const physent_t *pe)
{
	PMMEMO_PUT(pe->origin); PMMEMO_PUT(pe->angles); PMMEMO_PUT(pe->model); PMMEMO_PUT(pe->mins); PMMEMO_PUT(pe->maxs);
	PMMEMO_PUT(pe->info); PMMEMO_PUT(pe->nonsolid); PMMEMO_PUT(pe->notouch); PMMEMO_PUT(pe->portalhalf);
	PMMEMO_PUT(pe->portaltransform); PMMEMO_PUT(pe->isportal); PMMEMO_PUT(pe->slideflags);
	PMMEMO_PUT(pe->forcecontentsmask); PMMEMO_PUT(pe->scale);
	return n;
}
/*
FTESurf Patch 1733: the physents the move's queries reach, index and fields, in order; -1 past the buffer. A physent
they cannot reach answered nothing the move asked (pmovetst.c PM_MemoQ), so a move asked the same with the same
reached physents is the same move however far-away movers or other players moved. Portals are in the key already.
Never examined either: the skipent body when solid (PM_PointContents, PM_TestPlayerPosition and PM_PlayerTrace skip it;
the other two read only nonsolid physents) -- at 150 ms the server's copy of the player trails it within reach and moved
every snapshot, a third of bhop_canals' reruns -- and a nonsolid physent with no forced contents (read only by its mask).
*/
static int PMMemo_Reached(qbyte *key, const vec3_t omins, const vec3_t omaxs, const vec3_t bmins, const vec3_t bmaxs)
{
	int n = 0, i;
	for (i = 0; i < pmove.numphysent; i++)
	{
		const physent_t *pe = &pmove.physents[i];
		if (pe->isportal || (i && (pe->nonsolid ? !pe->forcecontentsmask : pe->info == pmove.skipent)))
			continue;	//review 2: never the world (PM_PointContents and pm_ag_world.c read it whatever skipent is)
		if (!PM_PhysentReachesBox(pe, omins, omaxs, bmins, bmaxs))
			continue;
		PMMEMO_PUT(i);
		if ((n = PMMemo_Physent(key, n, &pmove.physents[i])) < 0)
			return -1;
	}
	return n;
}
static qboolean PMMemo_FallbackModel(const physent_t *pe)
{
	return pe->model && (pe->model->terrain ||
		(pe->model->loadstate == MLS_LOADED && !pe->model->funcs.NativeTrace &&
		 (!pe->nonsolid || pe->forcecontentsmask)));
}

// An ordinary solid, box-only self has no effect on anyslide, the portal key, or the fallback-model
// guard, and the exact reach builder ignores it. Ignore its pose, but never its index or classification.
static qboolean PMMemo_OwnBox(const physent_t *pe)
{
	return pe->info == pmove.skipent && !pe->model && !pe->isportal && !pe->nonsolid && !pe->slideflags;
}

/* Reaching physents depends on the ordered list, collision epoch and the move's capsule/skipent (both
   in the input key). Compare the live list's bytes on every call; don't assume QC leaves it alone.
   Reuse the list's memo eligibility and portal bytes too. A different list/epoch always falls back to
   the ordinary reach comparison; the own-box exception is exactly a box that contributes nothing. */
static uint64_t PMMemo_WorldSerial(int epoch)
{
	size_t count;
	int i, n = 0;
	qbyte *key = pmmemo_world.portals;
	if (cl_predict_memo_world.ival <= 0 || pmove.numphysent < 0 || pmove.numphysent > MAX_PHYSENTS)
		return 0;
	count = pmove.numphysent;
	if (pmmemo_world.serial && pmmemo_world.count == pmove.numphysent && pmmemo_world.epoch == epoch &&
		pmmemo_world.skipent == pmove.skipent)
	{
		int own = pmmemo_world.ownbox;
		if (own < 0 ? !memcmp(pmmemo_world.physents, pmove.physents, count * sizeof(physent_t)) :
			(PMMemo_OwnBox(&pmove.physents[own]) &&
			 !memcmp(pmmemo_world.physents, pmove.physents, own * sizeof(physent_t)) &&
			 !memcmp(pmmemo_world.physents + own + 1, pmove.physents + own + 1, (count - own - 1) * sizeof(physent_t))))
			return pmmemo_world.serial;
	}
	memcpy(pmmemo_world.physents, pmove.physents, count * sizeof(physent_t));
	pmmemo_world.count = pmove.numphysent;
	pmmemo_world.epoch = epoch;
	pmmemo_world.skipent = pmove.skipent;
	pmmemo_world.ownbox = -1;
	pmmemo_world.anyslide = pmmemo_world.unkeyed = false;
	for (i = 0; i < pmove.numphysent; ++i)
	{
		const physent_t *pe = &pmove.physents[i];
		if (pe->slideflags)
			pmmemo_world.anyslide = true;
		if (PMMemo_FallbackModel(pe))
			pmmemo_world.unkeyed = true;
		if (i && pmmemo_world.ownbox < 0 && PMMemo_OwnBox(pe))
			pmmemo_world.ownbox = i;
		if (pe->isportal && n >= 0)
		{
			if (n + (int)sizeof(i) > PMMEMO_KEYMAX)
				n = -1;
			else
			{
				memcpy(key + n, &i, sizeof(i));
				n = PMMemo_Physent(key, n + sizeof(i), pe);
			}
		}
	}
	pmmemo_world.portallen = n;
	if (++pmmemo_world.serial == 0) // Never recycle a serial even on counter wrap.
	{
		int j;
		for (i = 0; i < PMMEMO_SLOTS; ++i)
			for (j = 0; j < PMMEMO_WAYS; ++j)
				pmmemo[i][j].worldserial = 0;
		pmmemo_world.serial = 1;
	}
	pmmemo_world_changed++;
	return pmmemo_world.serial;
}
//the move's inputs, field by field where padding could differ. P1733: of the physents only the portals (PM_PortalCSG
//scans every one when a trace starts solid; PM_AnyPortals switches the mover) and whether any is a slide (the
//movement looks for one only then); the rest by reach (PMMemo_Reached)
static int PMMemo_Key(qbyte *key, float gamespeed, qboolean anyslide, int epoch, uint64_t serial)
{
	static cvar_t *propcol;
	int n = PMI_SIZE, i, cm;
	float meshpitch = r_meshpitch.value, meshroll = r_meshroll.value;
	if (serial && pmmemo_world.unkeyed)
		return -1;
	if (!propcol)
		propcol = Cvar_FindVar("sv_prop_collision");
	cm = propcol ? propcol->ival : 2;	//review 1: pmovetst.c picks a prop's collision by it
	PMMemo_Image(key);
	if (cl_predict_memo_telemetry.ival)
	{
		// PM_PlayerMove clears these before either mover can read them, even for zero-tick commands.
		// They still belong in PMMemo_Image and PMMemo_Restore: the caller reads the new values.
#define PMMEMO_CLEAR(field) memset(key + (PMI_A1 + (PMI_B1 - PMI_B0) + (offsetof(playermove_t, field) - PMI_C0)), 0, sizeof(pmove.field))
		PMMEMO_CLEAR(ticksrun);
		PMMEMO_CLEAR(tickused);
		PMMEMO_CLEAR(portalcrossings);
		PMMEMO_CLEAR(gunportalcrossings); // P1929: reset at move entry, preserved in the result image.
#undef PMMEMO_CLEAR
	}
	PMMEMO_PUT(movevars);
	PMMEMO_PUT(gamespeed);
	PMMEMO_PUT(epoch);
	PMMEMO_PUT(cvar_physepoch);
	PMMEMO_PUT(cm);
	PMMEMO_PUT(meshpitch);	//review 1: AngleVectorsMesh turns a mesh prop's traces by them
	PMMEMO_PUT(meshroll);
	PMMEMO_PUT(anyslide);
	if (serial)
	{
		if (pmmemo_world.portallen < 0 || n + pmmemo_world.portallen > PMMEMO_KEYMAX)
			return -1;
		memcpy(key + n, pmmemo_world.portals, pmmemo_world.portallen);
		return n + pmmemo_world.portallen;
	}
	for (i = 0; i < pmove.numphysent; i++)
		if (pmove.physents[i].isportal)
		{
			PMMEMO_PUT(i);
			if ((n = PMMemo_Physent(key, n, &pmove.physents[i])) < 0)
				return -1;
		}
	return n;
}
#undef PMMEMO_PUT
static size_t PMMemo_FieldOffset(size_t imgoff)
{	//an image offset back to an offset in playermove_t (for the mismatch report)
	if (imgoff < PMI_A1)
		return imgoff;
	if (imgoff < PMI_A1 + (PMI_B1 - PMI_B0))
		return PMI_B0 + (imgoff - PMI_A1);
	return PMI_C0 + (imgoff - PMI_A1 - (PMI_B1 - PMI_B0));
}
static void CL_PredictMemoMove(float gamespeed)
{
	static qbyte key[PMMEMO_KEYMAX];
	static qbyte rel[PMMEMO_KEYMAX];
	static qbyte img[PMI_SIZE];
	unsigned int h, w;
	int len, k, mode = cl_predict_memo.ival, qcruns, epoch, rellen = -1;
	uint64_t serial = 0;
	int ways = cl_predict_memo_assoc.ival ? PMMEMO_WAYS : 1;
	qboolean anyslide = false, relmiss = false;
	pmmemo_t *bucket, *m, *victim;

	//review 1: the Source and AG movers only (QuakeWorld's keeps groundplane across calls); never beside terrain,
	//which streams in without a collision epoch (com_bih.c's trace cache steps aside for it too), nor under the probes
	if (!mode || pm_dispprobe.ival || pm_ladderprobe.ival || !Sys_IsMainThread() ||
		(movevars.physicsmode != PHYSMODE_SOURCE && movevars.physicsmode != PHYSMODE_AG) ||
		(cl.worldmodel && cl.worldmodel->terrain))
	{
		PM_PlayerMove(gamespeed);
		return;
	}
	//P1733: a slide anywhere is one bit of the key (the trace reads the flags of the physent it hit, which the reach
	//keys). A traced physent whose model has no NativeTrace traces the box_planes the last PM_HullForBox left -- from
	//any model-less physent near or far, or from a previous move -- state no key holds (review 1-2; Patch 1720 had the
	//same hole): then the move is not remembered. The same applies to any terrain model, not just the world;
	// terrain sections can stream without an epoch, and live brush edits can attach terrain to a submodel.
	epoch = BIH_CollisionEpoch();
	serial = PMMemo_WorldSerial(epoch);
	if (serial)
		anyslide = pmmemo_world.anyslide;
	else
	{
		for (k = 0; k < pmove.numphysent; k++)
		{
			const physent_t *pe = &pmove.physents[k];
			if (pe->slideflags)
				anyslide = true;
			if (PMMemo_FallbackModel(pe))
				break;
		}
		if (k < pmove.numphysent)
		{
			pmmemo_unkeyed++;
			PM_PlayerMove(gamespeed);
			return;
		}
	}
	len = PMMemo_Key(key, gamespeed, anyslide, epoch, serial);
	if (serial && cl_predict_memo_world.ival >= 2)
	{
		// Verify *both* shortcuts: input key / guard and per-entry reach. Return the slow result on failure.
		static qbyte ref[PMMEMO_KEYMAX];
		int ref_len;
		qboolean ref_slide = false;
		for (k = 0; k < pmove.numphysent; k++)
		{
			const physent_t *pe = &pmove.physents[k];
			if (pe->slideflags)
				ref_slide = true;
			if (PMMemo_FallbackModel(pe))
				break;
		}
		ref_len = k < pmove.numphysent ? -1 : PMMemo_Key(ref, gamespeed, ref_slide, epoch, 0);
		if (len != ref_len || (len >= 0 && memcmp(key, ref, len)))
		{
			if (pmmemo_world_bad++ < 8)
				Con_Printf(CON_WARNING "prediction memo: unchanged list failed input-key verification\n");
			len = ref_len;
			if (len >= 0)
				memcpy(key, ref, len);
			serial = 0;
		}
	}
	if (len < 0 || (serial && epoch != BIH_CollisionEpoch()))
	{
		pmmemo_unkeyed++;
		PM_PlayerMove(gamespeed);
		return;
	}
	for (h = 2166136261u, k = 0; k + 4 <= len; k += 4)
	{
		memcpy(&w, key + k, 4);
		h = (h ^ w) * 16777619u;
	}
	for (; k < len; k++)
		h = (h ^ key[k]) * 16777619u;
	bucket = pmmemo[(h ^ (h >> 15)) & (PMMEMO_SLOTS-1)];
	victim = bucket;
	++pmmemo_clock;
	for (k = 0; k < ways; ++k)
	{
		m = &bucket[k];
		if (!m->key || (victim->key && pmmemo_clock - m->used > pmmemo_clock - victim->used))
			victim = m;
		if (!m->key || m->hash != h || m->keylen != len || memcmp(m->key, key, len))
			continue;
		if (serial && serial == m->worldserial && cl_predict_memo_world.ival == 1)
			pmmemo_world_kept++;
		else
		{
			qboolean fast = serial && serial == m->worldserial;
			rellen = PMMemo_Reached(rel, m->omins, m->omaxs, m->bmins, m->bmaxs);
			if (fast)
				pmmemo_world_checked++;
			if (rellen != m->rellen || memcmp(rel, m->rel, rellen))
			{
				if (fast && pmmemo_world_bad++ < 8)
					Con_Printf(CON_WARNING "prediction memo: unchanged list failed reach verification\n");
				m->worldserial = 0;
				relmiss = true;
				continue;
			}
			m->worldserial = serial;
		}
		m->used = pmmemo_clock;
		if (mode >= 2)
		{
			PM_PlayerMove(gamespeed);
			PMMemo_Image(img);
			pmmemo_checked++;
			if (memcmp(img, m->img, PMI_SIZE) || pmove.numtouch != m->numtouch ||
				!VectorCompare(forward, m->fwd) || !VectorCompare(right, m->rt) || !VectorCompare(up, m->upv) ||
				(pmove.numtouch > 0 && pmove.numtouch <= PMMEMO_TOUCHMAX &&
				 (memcmp(pmove.touchindex, m->touchindex, sizeof(int)*pmove.numtouch) ||
				  memcmp(pmove.touchvel, m->touchvel, sizeof(vec3_t)*pmove.numtouch))))
			{
				size_t d;
				for (d = 0; d < PMI_SIZE && img[d] == m->img[d]; d++)
					;
				if (pmmemo_bad++ < 8)
					Con_Printf(CON_WARNING "cl_predict_memo: a reused move differs (playermove_t offset %u of %u%s)\n",
						(unsigned int)(d < PMI_SIZE ? PMMemo_FieldOffset(d) : 0), (unsigned int)sizeof(playermove_t),
						d < PMI_SIZE ? "" : ", touches");
			}
			return;	//the real result stands
		}
		PMMemo_Restore(m->img);
		VectorCopy(m->fwd, forward);
		VectorCopy(m->rt, right);
		VectorCopy(m->upv, up);
		pmove.numtouch = m->numtouch;
		memcpy(pmove.touchindex, m->touchindex, sizeof(int)*m->numtouch);
		memcpy(pmove.touchvel, m->touchvel, sizeof(vec3_t)*m->numtouch);
		pmmemo_hits++;
		return;
	}
	m = victim;
	pmmemo_relmiss += relmiss;
	pmmemo_occupied += !!m->key;
	qcruns = pm_portalqc;
	//P1733: record what the move asks
	VectorSet(pm_memoq_omins, INFINITY, INFINITY, INFINITY);
	VectorSet(pm_memoq_omaxs, -INFINITY, -INFINITY, -INFINITY);
	VectorSet(pm_memoq_bmins, INFINITY, INFINITY, INFINITY);
	VectorSet(pm_memoq_bmaxs, -INFINITY, -INFINITY, -INFINITY);
	pm_memoq = true;
	PM_PlayerMove(gamespeed);
	pm_memoq = false;
	pmmemo_runs++;
	if (pm_portalqc != qcruns)
		return;	//review 1: a portal's camera_transform QC ran inside it (reads and writes beyond the key): not kept.
				//A kept move ran no QC, and the same inputs reach no portal QC again.
	if (pmove.numtouch < 0 || pmove.numtouch > PMMEMO_TOUCHMAX)
		return;	//too many touches to keep: this move is simply not remembered
	if ((rellen = PMMemo_Reached(rel, pm_memoq_omins, pm_memoq_omaxs, pm_memoq_bmins, pm_memoq_bmaxs)) < 0)
		return;	//P1733: reached too much to keep
	if (!m->img)
		m->img = BZ_Malloc(PMI_SIZE);
	// Grow on demand instead of reserving two 32 KiB buffers per entry.
	if (len > m->keycap)
		m->key = BZ_Realloc(m->key, m->keycap = len);
	if (rellen > m->relcap || !m->rel)
		m->rel = BZ_Realloc(m->rel, m->relcap = max(rellen, 1));
	m->used = pmmemo_clock;
	m->worldserial = 0;	//first hit validates reach before it stamps this entry
	m->rellen = rellen;
	memcpy(m->rel, rel, rellen);
	VectorCopy(pm_memoq_omins, m->omins);
	VectorCopy(pm_memoq_omaxs, m->omaxs);
	VectorCopy(pm_memoq_bmins, m->bmins);
	VectorCopy(pm_memoq_bmaxs, m->bmaxs);
	m->hash = h;
	m->keylen = len;
	memcpy(m->key, key, len);
	PMMemo_Image(m->img);
	VectorCopy(forward, m->fwd);
	VectorCopy(right, m->rt);
	VectorCopy(up, m->upv);
	m->numtouch = pmove.numtouch;
	memcpy(m->touchindex, pmove.touchindex, sizeof(int)*pmove.numtouch);
	memcpy(m->touchvel, pmove.touchvel, sizeof(vec3_t)*pmove.numtouch);
}
/*
P2972: the server lists only the solids within 256 units of where a command starts (sv_user.c SV_RunCmd), so it tests
the exit of a map's linked door without the brush entities there. The client has them all: it refused a door whose exit
one reaches into, and stopped the player dead. Within reach of such a door, leave out what the server leaves out.
P3045: with the new movements the server lists what stands behind such a door too, so here it stays in as well.
*/
static cvar_t cl_predict_doorlist = CVARFD("cl_predict_doorlist", "1", CVAR_NOTFROMSERVER|CVAR_NOSAVE, "Near a linked door, predict with the solids the server tests: those within 256 units of where the command starts and, with the new movements, those behind the door. 0 predicts with every solid the client knows.");
static qboolean CL_PhysentInBox(const physent_t *pe, const vec3_t boxmins, const vec3_t boxmaxs)
{	// World_LinkEdict's absmin and absmax against a box of sv_user.c's
	const float *mins = pe->model ? pe->model->mins : pe->mins, *maxs = pe->model ? pe->model->maxs : pe->maxs;
	float s = pe->model && pe->scale > 0 ? pe->scale : 1;
	qboolean turned = pe->model && (pe->angles[0] || pe->angles[1] || pe->angles[2]);
	vec3_t axis[3];
	int i, k;
	if (turned)
	{
		AngleVectors(pe->angles, axis[0], axis[1], axis[2]);
		VectorNegate(axis[1], axis[1]);
	}
	for (k = 0; k < 3; k++)
	{
		float lo = mins[k]*s, hi = maxs[k]*s;
		if (turned)
			for (lo = hi = 0, i = 0; i < 3; i++)
			{
				lo += s * min(axis[i][k]*mins[i], axis[i][k]*maxs[i]);
				hi += s * max(axis[i][k]*mins[i], axis[i][k]*maxs[i]);
			}
		if (pe->origin[k] + lo - 1 > boxmaxs[k] || pe->origin[k] + hi + 1 < boxmins[k])
			return false;
	}
	return true;
}
static void CL_PredictDoorMove(float gamespeed)
{
	static struct {int num; qbyte nonsolid, slideflags; unsigned int contents;} out[MAX_PHYSENTS];
	int i, k, n = 0, boxes = 1;
	float reach = 256 + VectorLength(pmove.velocity) * pmove.cmd.msec * (2/1000.0f);
	physent_t *pe;
	vec3_t mins[8], maxs[8];	// pmove_mins and pmove_maxs, then what counts behind each door
	for (i = 1; i < pmove.numphysent && cl_predict_doorlist.ival; i++)
	{
		pe = &pmove.physents[i];
		if (pe->isportal != 1 || pe->portalhalf[0] <= 0)
			continue;
		for (k = 0; k < 3 && fabsf(pmove.origin[k] - pe->origin[k]) <= reach; k++)
			;
		if (k == 3)
			break;
	}
	if (i < pmove.numphysent && cl_predict_doorlist.ival)
	{
		for (k = 0; k < 3; k++)
		{
			mins[0][k] = pmove.origin[k] - 256;
			maxs[0][k] = pmove.origin[k] + 256;
		}
		for (i = 1; i < pmove.numphysent && boxes < countof(mins); i++)
			if (PM_DoorExitBox(&pmove.physents[i], mins[boxes], maxs[boxes]))
				boxes++;
		for (i = 1; i < pmove.numphysent; i++)
		{
			pe = &pmove.physents[i];
			for (k = 0; k < boxes && !CL_PhysentInBox(pe, mins[k], maxs[k]); k++)
				;
			if (pe->isportal || k < boxes)
				continue;
			out[n].num = i;
			out[n].nonsolid = pe->nonsolid;
			out[n].slideflags = pe->slideflags;
			out[n++].contents = pe->forcecontentsmask;
			pe->nonsolid = true;	// with no contents forced, nothing looks at it
			pe->slideflags = 0;
			pe->forcecontentsmask = 0;
		}
	}
	CL_PredictMemoMove(gamespeed);
	while (n-- > 0)
	{
		pe = &pmove.physents[out[n].num];
		pe->nonsolid = out[n].nonsolid;
		pe->slideflags = out[n].slideflags;
		pe->forcecontentsmask = out[n].contents;
	}
}
static void CL_PredictMemoStats_f(void)
{
	Con_Printf("cl_predict_memo %i: %u reused, %u run, %u not keyed, %u reused-and-checked, %u of those differed (must be 0)\n",
		cl_predict_memo.ival, pmmemo_hits, pmmemo_runs, pmmemo_unkeyed, pmmemo_checked, pmmemo_bad);
	Con_Printf("cl_predict_keep %i: %u replays from an agreeing prediction, %u from the server's state\n",
		cl_predict_keep.ival, pkeep_kept, pkeep_snapped);
	Con_Printf("prediction memo: %i way(s), %u reaching-key misses, %u misses with a full bucket\n",
		cl_predict_memo_assoc.ival ? PMMEMO_WAYS : 1, pmmemo_relmiss, pmmemo_occupied);
	Con_Printf("prediction memo world: %u reach checks saved, %u list changes, %u verified, %u differences (must be 0)\n",
		pmmemo_world_kept, pmmemo_world_changed, pmmemo_world_checked, pmmemo_world_bad);
	if (pmmemo_timed)
		Con_Printf("prediction memo timing: %.0f us in %u calls\n", pmmemo_us, pmmemo_timed);
	pmmemo_timed = 0;
	pmmemo_us = 0;
	pmmemo_world_kept = pmmemo_world_changed = pmmemo_world_checked = pmmemo_world_bad = 0;
	pmmemo_hits = pmmemo_runs = pmmemo_unkeyed = pmmemo_checked = pmmemo_bad = 0;
	pmmemo_relmiss = pmmemo_occupied = 0;
	pkeep_kept = pkeep_snapped = 0;
}

static void CL_PredictUsercmdPart (int pnum, int entnum, player_state_t *from, player_state_t *to, usercmd_t *u, float offsetmsec, qboolean *carrier_cleared, qboolean later)
{
	int preflags = 0;
	const float ncbase = movevars.noclipspeed;
	vec3_t preorigin;
	qboolean preground;

	// P924: match SV_RunCmdPart's one-Source-tick parts, including carried time.
	// fs_tickparts confirms the progs declares input_cmd_later; old progs opt out.
	if (cl_pred_localchain && !later && movevars.physicsmode == PHYSMODE_SOURCE &&
		strtol(InfoBuf_ValueForKey(&cl.serverinfo, "sv_tickparts"), NULL, 10) > 0 &&
		strtol(InfoBuf_ValueForKey(&cl.serverinfo, "fs_tickparts"), NULL, 10) > 0)
	{
		float tick = movevars.ticrate < 0.001f ? 0.015f : movevars.ticrate;
		float gs = cl.gamespeed > 0 ? cl.gamespeed : 1;
		float carry = from->pmsrc.msec_carry;
		float parts = (carry + u->msec * 0.001f * gs + 1e-5f) / tick;
		// Server-controlled gamespeed must not bypass the mover's work bound.
		// Normal wire commands fit; outliers use the existing eight-tick path.
		if (!IS_NAN(parts) && parts >= 2 && parts < 33 && carry >= 0 && carry < tick)
		{
			int n = (int)parts;
			player_state_t work[2], *src = from, *dst;
			usercmd_t part = *u;
			float tickms = tick * 1000 / gs;
			float off = offsetmsec, left = u->msec;
			int k;
			for (k = 0; k < n - 1; k++)
			{
				usercmd_t one = part;
				one.msec = k ? tickms : ((tick - carry) * 1000 / gs + 0.01f);
				if (one.msec > left) one.msec = left;
				dst = &work[k & 1];
				CL_PredictUsercmdPart(pnum, entnum, src, dst, &one, off, carrier_cleared, k > 0);
				src = dst;
				part.impulse = 0;
				off += one.msec;
				left -= one.msec;
			}
			part.msec = left;
			CL_PredictUsercmdPart(pnum, entnum, src, to, &part, off, carrier_cleared, true);
			return;
		}
	}
	// P2462: match SV_RunCmdPart's CS16 native parts (a Source map on a cs16 lobby). The lobby checks
	// velocity and touches triggers at each 10 ms step; one whole-command move skipped those checks.
	if (cl_pred_localchain && !later && movevars.physicsmode == PHYSMODE_AG && movevars.ticrate == 0.01f &&
		(cl.gamespeed > 0 ? cl.gamespeed : 1) == 1 && !cl.playerview[pnum].spectator &&
		*InfoBuf_ValueForKey(&cl.serverinfo, "*lobby_cs16_source") &&
		strtol(InfoBuf_ValueForKey(&cl.serverinfo, "fs_tickparts"), NULL, 10) > 0)
	{
		float parts[8];
		int n = PMAg_CS16CommandParts(from->pmsrc.msec_carry, u->msec, parts);
		if (n >= 2)
		{
			player_state_t work[2], *src = from, *dst;
			usercmd_t part = *u;
			float off = offsetmsec;
			int k;
			for (k = 0; k < n; k++)
			{
				part.msec = parts[k];
				dst = (k == n - 1) ? to : &work[k & 1];
				CL_PredictUsercmdPart(pnum, entnum, src, dst, &part, off, carrier_cleared, k > 0);
				src = dst;
				part.impulse = 0;
				off += parts[k];
			}
			return;
		}
	}
	// split up very long moves
	if (u->msec > 50 && !later && movevars.physicsmode != PHYSMODE_AG)
	{
		player_state_t temp;
		usercmd_t split;

		split = *u;
		split.msec = u->msec / 2;	//special care to avoid forgetting an msec here and there

		if (split.msec > 500)
		{
			split.msec = 500;
			CL_PredictUsercmdPart (pnum, entnum, from, to, &split, offsetmsec, carrier_cleared, later);
		}
		else
		{
			CL_PredictUsercmdPart (pnum, entnum, from, &temp, &split, offsetmsec, carrier_cleared, later);
			offsetmsec += split.msec;
			split.msec = u->msec - split.msec;
			CL_PredictUsercmdPart (pnum, entnum, &temp, to, &split, offsetmsec, carrier_cleared, later);
		}
		return;
	}
	if (!cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED)
		return;

	VectorCopy (from->origin, pmove.origin);
	VectorCopy (u->angles, pmove.angles);
	VectorCopy (from->velocity, pmove.velocity);
	/*
	FTESurf Patch 240: basevelocity is server-only.  It is not in
	pmsourcestate_t and is not networked, so there is nothing here to replay --
	but pmove is ONE global, and on a listen server SV_RunCmd has just written
	the local player's carrier velocity into it.  Left alone, the client would
	predict a push it is also about to be told about, i.e. apply it twice, and
	only in singleplayer.  Clearing it makes the prediction honestly ignorant
	instead of wrong.
	*/
	VectorClear (pmove.basevelocity);
	VectorCopy (from->gravitydir, pmove.gravitydir);

	// P2455: SV_RunCmdPart checks the incoming body before PreThink and carrier cash-out, even on a
	// zero-tick command; PMAg_Tick's later cap can use pm_maxvelocity instead. A CS16 lobby's native
	// parts each come through here (P2462), so each part is checked as the lobby checks it.
	if (cl_pred_localchain && movevars.physicsmode == PHYSMODE_AG && from->pm_type == PM_NORMAL &&
		!cls.demoplayback && !cl.playerview[pnum].spectator && PMAg_ContextValid(&movevars))
	{
		const char *s = InfoBuf_ValueForKey(&cl.serverinfo, "sv_maxvelocity");
		float cap = Q_atof(s);
		int axis;
		for (axis = 0; axis < 3; axis++)
		{
			if (IS_NAN(pmove.velocity[axis]))
				pmove.velocity[axis] = 0;
			else if (*s && cap >= 0 && !IS_NAN(cap))
				pmove.velocity[axis] = bound(-cap, pmove.velocity[axis], cap);
		}
	}
	else if (IS_NAN(pmove.velocity[0]))
	{
		Con_DPrintf("nan velocity!\n");
		pmove.velocity[0] = 0;
		pmove.velocity[1] = 0;
		pmove.velocity[2] = 0;
	}

	pmove.onground = from->onground;
	pmove.jump_msec = (cls.z_ext & Z_EXT_PM_TYPE) ? 0 : from->jump_msec;
	pmove.jump_held = from->jump_held;
	pmove.waterjumptime = from->waterjumptime;
	pmove.pm_type = from->pm_type;
	PMPlayer_Restore(&from->pmsrc);	//FTESurf: duck/tick state, replayed forward

	pmove.cmd = *u;
	pmove.skipent = entnum;

	movevars.entgravity = cl.playerview[pnum].entgravity;
	movevars.maxspeed = cl.playerview[pnum].maxspeed;
	movevars.noclipsmoothtau = CL_NoclipSmoothTau();	//FTESurf Patch 2301
	//FTESurf Patch 882: the server's latest; a trigger edge mispredicts until it arrives
	pmove.momlimit = cl.playerview[pnum].statsf[STAT_MOMLIMIT];
	pmove.momslide = cl.playerview[pnum].statsf[STAT_MOMSLIDE];
	pmove.momcool = cl.playerview[pnum].statsf[STAT_MOMCOOL];
	movevars.bunnyspeedcap = cl.bunnyspeedcap;
	pmove.onladder = false;
	pmove.safeorigin_known = false;
	pmove.capsule = false;	//FIXME

	VectorCopy(from->szmins, pmove.player_mins);
	VectorCopy(from->szmaxs, pmove.player_maxs);

	if (cl_pred_localchain)
	{
		preflags = CSQC_PredictPlayerPreMove(pnum, u, offsetmsec);
		if (preflags & PMPI_CLEARCARRIER)
			*carrier_cleared = true;
		/* Clear before cash-out, and never restore sequence-1 after a clear
		   in an earlier piece of this same logical input command. */
		/* P924: sequence-1 is the input's starting carrier, not each split
		   piece's. Later pieces must consume the previous piece's touch state. */
		CSQC_PredictConsumeBaseVel(pnum, u->sequence, !*carrier_cleared && offsetmsec == 0);
	}
	VectorCopy(pmove.origin, preorigin);
	preground = pmove.onground;
	r_spikes_pmoves++;	//FTESurf Patch 1446
	{
		qboolean timing = r_speeds_timing;
		double t0 = timing ? Sys_DoubleTime() : 0;
		CL_PredictDoorMove (cl.gamespeed);	//P2972, then the memo (Patch 1720)
		if (timing)
		{
			double us = (Sys_DoubleTime() - t0) * 1e6;
			r_spikes_pmus += us;
			if (Sys_IsMainThread())
			{
				pmmemo_us += us;
				pmmemo_timed++;
			}
		}
	}
	movevars.noclipspeed = ncbase; // P2241: a pending notch may only change this piece's target
	if (cl_pred_localchain)
	{
		cl_pred_diag_parts++;
		cl_pred_diag_ticks += pmove.ticksrun;
	}
	if (cl_pred_localchain && pmove.portalcrossings)
		CSQC_PredictPortalAngles(pnum, u);

	/*FTESurf Patch 335: the CSQC trigger hook, between the move and the
	  writeback, so anything QC imposes on predmove_* lands in to->state and
	  propagates down the rest of the replay chain.  Local chain only -- see
	  cl_pred_localchain.*/
	if (cl_pred_localchain)
	{
		if (preflags & PMPI_HOLD)
			CSQC_PredictSaveBaseVel(pnum, u->sequence);
		else
		{
			double t0 = r_speeds_timing ? Sys_DoubleTime() : 0;
			CSQC_PredictPlayerMove(pnum, u, preorigin, offsetmsec, preground);
			if (r_speeds_timing)
				r_spikes_hookus += (Sys_DoubleTime() - t0) * 1e6;
		}
	}

	to->waterjumptime = pmove.waterjumptime;
	to->jump_held = pmove.jump_held;
	to->jump_msec = pmove.jump_msec;
	PMPlayer_Store(&to->pmsrc);	//FTESurf
	pmove.jump_msec = 0;

	VectorCopy (pmove.origin, to->origin);
	VectorCopy (pmove.angles, to->viewangles);
	VectorCopy (pmove.velocity, to->velocity);
	VectorCopy (pmove.gravitydir, to->gravitydir);
	to->onground = pmove.onground;

	to->weaponframe = from->weaponframe;
	to->pm_type = pmove.pm_type;

	VectorCopy(pmove.player_mins, to->szmins);
	VectorCopy(pmove.player_maxs, to->szmaxs);
}


void CL_PredictUsercmd (int pnum, int entnum, player_state_t *from, player_state_t *to, usercmd_t *u)
{
	qboolean carrier_cleared = false;
	if (cl_pred_localchain)
		cl_pred_diag_parts = cl_pred_diag_ticks = 0;
	CL_PredictUsercmdPart(pnum, entnum, from, to, u, 0, &carrier_cleared, false);
}

//Used when cl_nopred is 1 to determine whether we are on ground, otherwise stepup smoothing code produces ugly jump physics
void CL_CatagorizePosition (playerview_t *pv, float *org)
{
	//fixme: in nq, we are told by the server and should skip this, which avoids needing to know the player's size.
	if (pv->spectator && !CAM_ISLOCKED(pv))
	{
		pv->onground = false;	// in air
		return;
	}
	VectorClear (pmove.velocity);
	VectorCopy (org, pmove.origin);
	pmove.numtouch = 0;
	PM_CategorizePosition ();
	pv->onground = pmove.onground;
}
//Smooth out stair step ups.
//Called before CL_EmitEntities so that the player's lightning model origin is updated properly
void CL_CalcCrouch (playerview_t *pv)
{
	qboolean teleported;
	vec3_t delta;
	float orgz = -DotProduct(pv->simorg, pv->gravitydir);	//compensate for running on walls.

	VectorSubtract(pv->simorg, pv->oldorigin, delta);

	teleported = Length(delta)>48;

	if (teleported)
	{
		// possibly teleported or respawned
		pv->oldz = orgz;
		pv->extracrouch = 0;
		pv->crouchspeed = 100;
		pv->crouch = 0;
		VectorCopy (pv->simorg, pv->oldorigin);
		return;
	}

	VectorCopy (pv->simorg, pv->oldorigin);

	if (pv->onground && orgz - pv->oldz)
	{
		if (pv->oldz > orgz && movevars.physicsmode == PHYSMODE_AG)
		{	//FTESurf Patch 1628: HL1's view (V_CalcRefdef) eases only steps UP. Easing down caught the duck's own 18-unit
			//origin drop on finishing, holding the camera up to 15 high then lowering it again (Lex, 20 Nov: "a reduck").
			pv->oldz = orgz;
			pv->crouchspeed = 100;
			pv->extracrouch = 0;
		}
		else if (pv->oldz > orgz)
		{	//stepping down should be a little faster than stepping up.
			//so steps will still feel a little juddery. my knees hate walking down steep hills, so I guess this is similar.
			if (pv->crouchspeed > 0)
				pv->crouchspeed = -pv->crouchspeed*2;

			if (orgz - pv->oldz < -movevars.stepheight-2)
			{
				// if on steep stairs, increase speed
				if (pv->crouchspeed > -160*2)
				{
					pv->extracrouch = orgz - pv->oldz + host_frametime * 400 + 15;
					pv->extracrouch = max(pv->extracrouch, -5);
					//FTESurf Patch 805: and never above 0.  One long frame over the drop
					//(a 0.25 s hitch on surf_null's 25 u spawn fall) made this +88, and the
					//clamp below then pinned oldz at orgz+15+extracrouch: the camera 103 u
					//up until a jump left the ground.
					pv->extracrouch = min(pv->extracrouch, 0);
				}
				pv->crouchspeed = -160*2;
			}

			pv->oldz += host_frametime * pv->crouchspeed;
			if (pv->oldz < orgz)
				pv->oldz = orgz;

			if (pv->oldz > orgz + 15 - pv->extracrouch)
				pv->oldz = orgz + 15 + pv->extracrouch;
			if (pv->extracrouch < -host_frametime*400)
				pv->extracrouch += host_frametime * 400;
			else if (pv->extracrouch < 0)
				pv->extracrouch = 0;
			else if (pv->extracrouch > 0)	//FTESurf Patch 805: a step-up's, carried in
				pv->extracrouch = max(0, pv->extracrouch - host_frametime * 400);
		}
		else
		{
			if (pv->crouchspeed < 0)
				pv->crouchspeed = -pv->crouchspeed/2;

			if (orgz - pv->oldz > movevars.stepheight+2)
			{
				// if on steep stairs, increase speed
				if (pv->crouchspeed < 160)
				{
					pv->extracrouch = orgz - pv->oldz - host_frametime * 200 - 15;
					pv->extracrouch = min(pv->extracrouch, 5);
					pv->extracrouch = max(pv->extracrouch, 0);	//FTESurf Patch 805: the mirror
				}
				pv->crouchspeed = 160;
			}

			pv->oldz += host_frametime * pv->crouchspeed;
			if (pv->oldz > orgz)
				pv->oldz = orgz;
		

//			if (orgz - pv->oldz > 15 + pv->extracrouch)
			if (pv->oldz < orgz - 15 + pv->extracrouch)
				pv->oldz = orgz - 15 - pv->extracrouch;
			if (pv->extracrouch >= host_frametime * 200)
				pv->extracrouch -= host_frametime * 200;
			else if (pv->extracrouch > 0)
				pv->extracrouch = 0;
			else if (pv->extracrouch < 0)	//FTESurf Patch 805: a step-down's, carried in
				pv->extracrouch = min(0, pv->extracrouch + host_frametime * 200);
		}

		pv->crouch = pv->oldz - orgz;
	}
	else
	{
		// in air or moving down
		pv->oldz = orgz;
		if (pv->crouch > 0)
		{
			//step-down
			pv->crouch -= host_frametime * 150;
			if (orgz - pv->oldz > 0)
				pv->crouch += orgz - pv->oldz;	//if the view moved down, remove that amount from our crouching to avoid unneeded bobbing
			if (pv->crouch > 0)
				pv->crouch = 0;
			pv->crouchspeed = -100;
		}
		else
		{	//step-up
			pv->crouch += host_frametime * 150;
			if (orgz - pv->oldz < 0)
				pv->crouch -= orgz - pv->oldz;	//if the view moved down, remove that amount from our crouching to avoid unneeded bobbing
			if (pv->crouch > 0)
				pv->crouch = 0;
			pv->crouchspeed = 100;
		}
		pv->extracrouch = 0;
	}
}

float LerpAngles360(float to, float from, float frac)
{
	float delta;
	delta = (from-to);

	if (delta > 180)
		delta -= 360;
	if (delta < -180)
		delta += 360;

	return to + frac*delta;
}

short LerpAngles16(short to, short from, float frac)
{
	int delta;
	delta = (from-to);

	if (delta > 32767)
		delta -= 65535;
	if (delta < -32767)
		delta += 65535;

	return to + frac*delta;
}

void CL_CalcClientTime(void)
{
	extern cvar_t cl_demospeed;
	if (!cls.state)
	{
		if (!cl.implicitpause)
			cl.servertime += host_frametime;
		cl.time = cl.servertime;
		return;
	}
	else// if (cls.protocol != CP_QUAKE3)
	{
//		float oldst = realtime;

		if (cls.demoplayback && cls.timedemo)
		{	//more deterministic. one frame is drawn per demo packet parsed. so sync to it as closely as possible.
			/*NOTE: this also has the effect of speeding up particles etc*/
			extern float olddemotime;
			cl.servertime = olddemotime;
		}
		//q2 has no drifting (our code can't cope with picking anything beyond old/new snapshots, and frankly its 10fps which is horrendous enough as it is).
		//q3 always drifts (gamecode does snapshot selection).
		//qw code can drift (but oh noes! my latency!)
		//FIXME: nq code should be able to drift, but is apparently buggy somewhere and ends up uncomfortably stuttery right now.
		//default is to drift in demos+SP but not live (oh noes! added latency!)
		if (cls.protocol == CP_QUAKE2 || cls.protocol==CP_NETQUAKE/*FIXME*/ || (cls.protocol != CP_QUAKE3 && (!cl_lerp_smooth.ival || (cl_lerp_smooth.ival == 2 && !(cls.demoplayback || cl.allocated_client_slots == 1 || cl.playerview[0].spectator))) && cls.demoplayback!=DPB_MVD))
		{	//no drift logic
			double f;
			extern cvar_t cl_demospeed;
			f = cl.gametime - cl.oldgametime;
			if (f > 0.1)
				f = 0.1;
			f = (realtime - cl.gametimemark) / (f);
			if (cls.demoplayback && cl_demospeed.value > 0 && cls.state == ca_active)
				f *= cl_demospeed.value;
			f = bound(0, f, 1);
			cl.servertime = cl.oldgametime + f*(cl.gametime-cl.oldgametime);
		}
		else
		{	//funky magic drift logic. we be behind the most recent frame in order to attempt to cover network congestions (which is apparently common in germany).
			float min, max;
			float r;

//			oldst = cl.servertime;

			max = cl.gametime;
			min = cl.oldgametime;
			FloatInterpolate(min, cl_lerp_driftfrac.value, max, min);
			min += cl_lerp_driftbias.value;
			if (max < min)
				max = min;

			if (cls.demoplayback && cl_demospeed.value > 0 && cls.state == ca_active)
				r = cl_demospeed.value;
			else
				r = 1;

			if (max)
				cl.servertime += host_frametime*r;
			else
				cl.servertime = 0;

			if (!cl.oldgametime)
				cl.servertime = max; //map start (or reload/connect or something). snap to current.
			else if (cl.servertime > min)
			{
				if (cl.servertime > max)
				{
					cl.servertime = max;
//					Con_Printf("clamped to new time\n");
				}
				else
				{
					cl.servertime -= 0.02*(max - cl.servertime)*r;
					if (cl.servertime < cl.time)
						cl.servertime = cl.time;
				}
			}
			if (cl.servertime < min)
			{
				if (cl.servertime < min-0.5)
				{
					cl.servertime = min-0.5;
//					Con_Printf("clamped to old time\n");
				}
				else if (cl.servertime < min-0.3)
				{
					cl.servertime += 0.02*(min - cl.servertime)*r;
//					Con_Printf("running really slow\n");
				}
				else
				{
					cl.servertime += 0.01*(min - cl.servertime)*r;
//					Con_Printf("running slow\n");
				}
			}
		}
		cl.time = cl.servertime;
/*		if (oldst == 0)
		{
			int i;
			for (i = 0; i < cl.allocated_client_slots; i++)
			{
				cl.players[i].entertime += cl.servertime;
			}
		}
*/
		return;
	}

#if 0
	if (cls.protocol == CP_NETQUAKE || (cls.demoplayback && cls.demoplayback != DPB_MVD && cls.demoplayback != DPB_EZTV))
	{
		float want;
//		float off;

		want = cl.oldgametime + realtime - cl.gametimemark;
//		off = (want - cl.time);
		if (want>cl.time)	//don't decrease
			cl.time = want;

//		Con_Printf("Drifted to %f off by %f\n", cl.time, off);

//		Con_Printf("\n");
		if (cl.time > cl.gametime)
		{
			cl.time = cl.gametime;
//			Con_Printf("max TimeClamp\n");
		}
		if (cl.time < cl.oldgametime)
		{
			cl.time = cl.oldgametime;
//			Con_Printf("old TimeClamp\n");
		}

	}
	else
	{
		if (cl_pushlatency.value > 0)
			Cvar_Set (&cl_pushlatency, "0");

		cl.time = realtime - cls.latency - cl_pushlatency.value*0.001;
		if (cl.time > realtime)
			cl.time = realtime;
	}
#endif
}

static void CL_DecodeStateSize(unsigned int solid, int modelindex, vec3_t mins, vec3_t maxs)
{
	if (solid == ES_SOLID_BSP)
	{
		if (modelindex < MAX_PRECACHE_MODELS && cl.model_precache[modelindex] && cl.model_precache[modelindex]->loadstate == MLS_LOADED)
		{
			VectorCopy(cl.model_precache[modelindex]->mins, mins);
			VectorCopy(cl.model_precache[modelindex]->maxs, maxs);
		}
		else
		{
			VectorClear(mins);
			VectorClear(maxs);
		}
	}
	else if (solid)
		COM_DecodeSize(solid, mins, maxs);
	else
	{
		VectorClear(mins);
		VectorClear(maxs);
	}
}

/*called on packet reception*/
#include "pr_common.h"
static void CL_EntStateToPlayerState(player_state_t *plstate, entity_state_t *state)
{
	vec3_t a;
	int pmtype;
	unsigned int flags = plstate->flags;
	qboolean onground = plstate->onground;
	qboolean jumpheld = plstate->jump_held;
	vec3_t vel;
	VectorCopy(plstate->velocity, vel);
	memset(plstate, 0, sizeof(*plstate));
	plstate->jump_held = jumpheld;

	switch(state->u.q1.pmovetype & 0x3f)
	{
	case MOVETYPE_NOCLIP:
		if (cls.z_ext & Z_EXT_PM_TYPE_NEW)
			pmtype = PM_SPECTATOR;
		else
			pmtype = PM_OLD_SPECTATOR;
		break;
	
	case MOVETYPE_FLY:
		pmtype = PM_FLY;
		break;
	case MOVETYPE_NONE:
		pmtype = PM_NONE;
		break;
	case MOVETYPE_BOUNCE:
	case MOVETYPE_TOSS:
		pmtype = PM_DEAD;
		break;
	case MOVETYPE_WALLWALK:
		pmtype = PM_WALLWALK;
		break;
	case MOVETYPE_6DOF:
		pmtype = PM_6DOF;
		break;
	default:
		pmtype = PM_NORMAL;
		break;
	}

	VectorCopy(state->origin, plstate->origin);
	if (cls.protocol == CP_NETQUAKE && !(cls.fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS))
	{	//nq is annoying, this stuff wasn't part of the entity state, so don't break it
		VectorCopy(vel, plstate->velocity);
		pmtype = PM_NORMAL;
		plstate->onground = onground;
	}
	else
	{
		VectorCopy(state->u.q1.exactvelocity, plstate->velocity);	//P2970
		plstate->onground = !!(state->u.q1.pmovetype&128);
		plstate->jump_held = !!(state->u.q1.pmovetype&64);
	}
	plstate->pm_type = pmtype;
	plstate->flags = flags & PF_INWATER;

	plstate->viewangles[0] = SHORT2ANGLE(state->u.q1.vangle[0]);
	plstate->viewangles[1] = SHORT2ANGLE(state->u.q1.vangle[1]);
	plstate->viewangles[2] = SHORT2ANGLE(state->u.q1.vangle[2]);

	if (!state->u.q1.gravitydir[0] && !state->u.q1.gravitydir[1])
		VectorSet(plstate->gravitydir, 0, 0, -1);
	else
	{
		a[0] = ((192+state->u.q1.gravitydir[0])/256.0f) * 360;
		a[1] = (state->u.q1.gravitydir[1]/256.0f) * 360;
		a[2] = 0;
		AngleVectors(a, plstate->gravitydir, NULL, NULL);
	}

	if (!state->solidsize || !(cls.fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS))
	{
		VectorSet(plstate->szmins, -16, -16, -24);
		VectorSet(plstate->szmaxs, 16, 16, 32);
	}
	else
		CL_DecodeStateSize(state->solidsize, state->modelindex, plstate->szmins, plstate->szmaxs);
}
static void CL_EntStateToPlayerCommand(usercmd_t *cmd, entity_state_t *state, float age)
{
	int msec;
	float extra;
	memset(cmd, 0, sizeof(*cmd));

	extra = /*-cls.latency + */ 0.02;				//network latency
	extra += age;	//if the state is not exactly current
//	extra += realtime - cl.inframes[cl.validsequence&UPDATE_MASK].receivedtime;
//	extra += (cl.inframes[cl.validsequence&UPDATE_MASK].receivedtime - cl.inframes[cl.oldvalidsequence&UPDATE_MASK].receivedtime)*4;
	msec = 1000*extra;
//	Con_DPrintf("%i: age = %i, stale=%i\n", state->number, msec, state->u.q1.msec);
	msec += state->u.q1.msec;	//this is the age on the server
	cmd->msec = bound(0, msec, 250);

	cmd->forwardmove = state->u.q1.movement[0];
	cmd->sidemove = state->u.q1.movement[1];
	cmd->upmove = state->u.q1.movement[2];

	cmd->angles[0] = state->u.q1.vangle[0];// * -3 *65536/360.0;
	cmd->angles[1] = state->u.q1.vangle[1];// * 65536/360.0;
	cmd->angles[2] = state->u.q1.vangle[2];// * 65536/360.0;
}

void CL_PredictEntityMovement(entity_state_t *estate, float age)
{
	player_state_t startstate, resultstate;
	usercmd_t cmd;
	int oldphysent;
	extern cvar_t cl_predict_players;
	//build the entitystate state into a player state for prediction to use

	if (!estate->u.q1.pmovetype || !cl_predict_players.ival || age <= 0)
		VectorCopy(estate->origin, estate->u.q1.predorg);
	else
	{
		VectorClear(startstate.velocity);
		startstate.onground = false;
		startstate.jump_held = false;
		startstate.flags = 0;
		CL_EntStateToPlayerState(&startstate, estate);
		CL_EntStateToPlayerCommand(&cmd, estate, age);

//		cmd.forwardmove = 5000;
//		cmd.msec = sin(realtime*6) * 128 + 128;
		oldphysent = pmove.numphysent;
		pmove.onground = startstate.onground;
		CL_PredictUsercmd(0, estate->number, &startstate, &resultstate, &cmd);	//uses player 0's maxspeed/grav...
		pmove.numphysent = oldphysent;

		VectorCopy(resultstate.origin, estate->u.q1.predorg);
	}
}

float CL_GetPredictionRealtime(playerview_t *pv)
{
	float simtime;
//these are to make svc_viewentity work better
	float netfps = cl_netfps.value;

	if (!netfps)
	{
		//every video frame has its own input frame.
		simtime = realtime;
	}
	else
	{
		qboolean extrap = cl_predict_extrapolate.ival;
//		float fps = 1/host_frametime;
//		fps = bound(6.7, fps, cls.maxfps);
		netfps = bound(6.7, netfps, cls.maxfps);
//		if (netfps > fps)
//			netfps = fps;
		if (!*cl_predict_extrapolate.string)
			extrap = netfps < 30;
		if (cls.protocol == CP_NETQUAKE && CPNQ_IS_DP)
			extrap = true;	//DP servers do a nasty thing where they send packets without any entities. This messes with our timings. Its much smoother to just always use extrapolation in this case (otherwise we'd have to backdate too much for prediction to do much).
		if (!extrap)
		{
			//interpolate. The input rate is completely smoothed out, at the cost of some latency.
			//You can still get juddering if the video rate doesn't match the monitor refresh rate (and isn't so high that it doesn't matter).
			//note that the code below will back-date input frames if the server acks too fast.
			simtime = realtime - (1.0/netfps);
		}
		else
		{
			//extrapolate if we've a low net rate. This should reduce apparent lag, but will be jerky if the net rate is not an (inverse) multiple of the monitor rate.
			//this is in addition to any monitor desync.
			simtime = realtime;
		}
	}

	if (cls.demoplayback == DPB_QUAKEWORLD || pv->cam_state == CAM_EYECAM)
		simtime -= cls.latency;	//push back when playing demos.
	simtime += bound(-0.5, cl_predict_timenudge.value, 0.5);

	return simtime;
}

qboolean CSQC_GetSSQCEntityOrigin(unsigned int ssqcent, float *out);
/*
==============
CL_PredictMove
==============
*/
/* P1138: slow practice is server-authoritative. Its completed Source ticks are
   farther apart than network packets. Blend completed poses, not duplicate
   packets, with one scaled-tick presentation delay. No mover/input/clock state
   is changed, and the known endpoints bound the result during packet gaps. */
#define SOURCE_PRACTICE_POSES 32

typedef struct
{
	double time; /* Existing native realtime, not the packet-clamped game clock. */
	vec3_t origin, velocity;
	float viewheight;
} sourcepracticepose_t;

typedef struct
{
	sourcepracticepose_t pose[SOURCE_PRACTICE_POSES];
	vec3_t viewoffset;
	float rendertime;
	int next, count, owner, servercount, modelindex, solidsize;
	qboolean blocked, hasoffset, haveview, releasing, seeded;
	vec3_t vieworg, sampleorg, releaseoffset;
	double viewtime, releasebegin, releaseduration;
	double playtime, lastframe;
	int poseack;
	qboolean parked;
	unsigned int sequence, effects;
	const void *world;
	float scale, tick, packettime, saveop, saveseq, viewheight;
	float sampleheight, releaseheight;
} sourcepracticelerp_t;

static sourcepracticelerp_t sourcepractice[MAX_SPLITS];

static void CL_SourcePracticeEntry(const vec3_t origin, const vec3_t gravity,
	float stair, vec3_t out)
{
	/* Enter from the already presented feet, including the legacy stair
	   correction that the interpolated view will no longer apply again. */
	VectorMA(origin, -stair, gravity, out);
}

static float CL_SourcePracticeDelay(float tick, float scale)
{
	/* Whole physics poses arrive on real packet boundaries. At e.g. .75,
	   a nominal20ms step can need a30ms packet gap: reserve one packet tick
	   too, rather than clamping at the newest pose until the next arrives. */
	return tick / scale + tick;
}

static qboolean CL_SourcePracticeSaveEpochChanged(float oldseq, float oldop,
	float seq, float op)
{
	/* Existing STAT_FS_SLOP: SLOP_SAVED=1 is metadata, not a body warp.
	   WOPACK also advances for refused/non-spatial requests: do not use it. */
	return (oldseq != seq || oldop != op) && op != 1;
}

/* Kept separate from the native adapter so the exact source can be exercised
   without simulating a second mover or rebuilding an interpolation model. */
static qboolean CL_SourcePracticePush(sourcepracticelerp_t *s, double time,
	const vec3_t origin, const vec3_t velocity, float interval, float viewheight)
{
	sourcepracticepose_t *p;
	int i;
	if (!(time > -1e9f && time < 1e9f && interval > 0 && interval <= 1 &&
		viewheight > -1024 && viewheight < 1024))
		return false;
	for (i = 0; i < 3; i++)
		if (IS_NAN(origin[i]) || IS_NAN(velocity[i]))
			return false;
	if (s->count)
	{
		p = &s->pose[(s->next + SOURCE_PRACTICE_POSES - 1) % SOURCE_PRACTICE_POSES];
		if (time < p->time)
			return false;
		if (!s->seeded && VectorCompare(origin, p->origin) &&
			VectorCompare(velocity, p->velocity) && viewheight == p->viewheight)
			return true; /* No new completed motion tick. Keep its first stamp. */
		if (time == p->time)
			return false;
		/* Keep the old stop endpoint: retiming it replays earlier movement.
		   Add a second stationary point before the new motion instead. */
		if (!s->seeded && VectorCompare(p->velocity, vec3_origin) &&
			time - p->time > interval)
		{
			sourcepracticepose_t hold = *p;
			hold.time = time - interval;
			s->pose[s->next] = hold;
			s->next = (s->next + 1) % SOURCE_PRACTICE_POSES;
			if (s->count < SOURCE_PRACTICE_POSES)
				s->count++;
		}
	}
	p = &s->pose[s->next];
	p->time = time;
	p->viewheight = viewheight;
	VectorCopy(origin, p->origin);
	VectorCopy(velocity, p->velocity);
	s->seeded = false;
	s->next = (s->next + 1) % SOURCE_PRACTICE_POSES;
	if (s->count < SOURCE_PRACTICE_POSES)
		s->count++;
	return true;
}

static qboolean CL_SourcePracticeSample(const sourcepracticelerp_t *s, double time,
	vec3_t out, float *viewheight)
{
	const sourcepracticepose_t *a, *b;
	float f;
	int i, n;
	if (!s->count || !(time > -1e9f && time < 1e9f))
		return false;

	n = (s->next + SOURCE_PRACTICE_POSES - 1) % SOURCE_PRACTICE_POSES;
	b = &s->pose[n];
	if (time >= b->time)
	{
		VectorCopy(b->origin, out); /* Never extrapolate unknown movement. */
		*viewheight = b->viewheight;
		return true;
	}
	for (i = 1; i < s->count; i++)
	{
		n = (n + SOURCE_PRACTICE_POSES - 1) % SOURCE_PRACTICE_POSES;
		a = &s->pose[n];
		if (time >= a->time)
		{
			f = bound(0, (time - a->time) / (b->time - a->time), 1);
			VectorInterpolate(a->origin, f, b->origin, out);
			*viewheight = a->viewheight + f * (b->viewheight - a->viewheight);
			return true;
		}
		b = a;
	}
	VectorCopy(b->origin, out);
	*viewheight = b->viewheight;
	return true;
}

/* A changed presentation delay must start from the last DRAWN feet, not
   rewind the old ring or abruptly expose the undelayed body. Both endpoints
   remain known poses; this never extrapolates future movement. */
static qboolean CL_SourcePracticeRebase(sourcepracticelerp_t *s, double time,
	float tick, float scale, const vec3_t anchor, float viewheight)
{
	s->count = s->next = 0;
	s->releasing = s->seeded = false;
	if (!CL_SourcePracticePush(s, time - CL_SourcePracticeDelay(tick, scale),
		anchor, vec3_origin, tick/scale, viewheight))
		return false;
	/* This is a drawn presentation anchor, not a stopped server pose. Do not
	   insert an idle hold before the first authoritative endpoint. */
	s->seeded = true;
	return true;
}

/* P2453: a packet is not a movement tick. Predict the presentation clock,
   never a position. Jitter inside the spare packet doesn't change segment
   lengths. Steer slowly back to the requested buffer when the two clocks
   drift, and don't spend time stalled at an endpoint on the next segment. */
static qboolean CL_SourcePracticeFrame(sourcepracticelerp_t *s, double now, double target,
	float tick, float interval, int ack, int steps, const vec3_t origin,
	const vec3_t velocity, float height, vec3_t sampled, float *sampleheight)
{
	const sourcepracticepose_t *p = &s->pose[(s->next + SOURCE_PRACTICE_POSES - 1) % SOURCE_PRACTICE_POSES];
	double stamp, span, error, dt = now - s->lastframe;
	qboolean first = s->seeded;
	qboolean stopped = VectorCompare(p->velocity, vec3_origin);

	if (dt < 0 && !first)
		return false;
	if (first || !VectorCompare(p->origin, origin) || !VectorCompare(p->velocity, velocity) || p->viewheight != height)
	{
		stamp = now;
		if (first && s->parked)
		{
			/* Already looking at the held feet: begin the first confirmed
			   segment immediately, not after another packet's idle time. */
			if (!steps)
			{
				/* No tagged pair (parked NONE commands keep no ack): the
				   first moved packet may already hold two ticks. Count them
				   horizontally (duck shifts, landings), at most 2: walls and
				   base velocity move feet that the sent velocity doesn't. */
				double pertick = sqrt(velocity[0]*velocity[0] + velocity[1]*velocity[1]) * tick;
				double moved = sqrt((origin[0]-p->origin[0])*(origin[0]-p->origin[0]) +
					(origin[1]-p->origin[1])*(origin[1]-p->origin[1]));
				steps = pertick > .01 ? bound(1, floor(moved / pertick + .5), 2) : 1;
			}
			stamp = target + steps * (double)interval;
			s->parked = false;
		}
		else if (!first && stopped)
			stamp = fmax(now, p->time + interval);
		else if (!first)
		{
			/* No tagged pair (e.g. a missing stat): use the nearest
			   plausible grid slot. Never invent intermediate positions. */
			if (!steps)
				steps = bound(1, floor((now - p->time) / interval + .5), 4);
			span = steps * (double)interval;
			stamp = p->time + span;
			error = now - stamp;
			/* Non-integral rates (e.g. .333) can complete up to one whole
			   packet late even on loopback. Ignore that and ms rounding. */
			if (fabs(error) > tick + .001)
				stamp += bound(-span * .03, error * .1, span * .03);
		}
		if (!CL_SourcePracticePush(s, stamp, origin, velocity, interval, height))
			return false;
		s->poseack = ack;
		/* A stop can last arbitrarily long. Push inserted a duplicate
		   hold point, so skip the idle interval, not the incoming move. */
		if (first || (stopped && target > p->time))
			s->playtime = target;
	}
	p = &s->pose[(s->next + SOURCE_PRACTICE_POSES - 1) % SOURCE_PRACTICE_POSES];
	s->lastframe = now;
	s->playtime = fmin(p->time, fmin(target, s->playtime + fmax(0, dt) * 1.05));
	return CL_SourcePracticeSample(s, s->playtime, sampled, sampleheight);
}

static void CL_SourcePracticeRelease(sourcepracticelerp_t *s, double time,
	const vec3_t origin, const vec3_t gravity, float stair, float viewheight)
{
	vec3_t classic;
	CL_SourcePracticeEntry(origin, gravity, stair, classic);
	VectorSubtract(s->vieworg, classic, s->releaseoffset);
	s->releaseheight = s->viewheight - viewheight;
	s->releasebegin = time;
	s->releaseduration = fmax(.08, CL_SourcePracticeDelay(s->tick, s->scale));
	s->releasing = true;
	s->count = 0;
}

static qboolean CL_SourcePracticeReleaseView(sourcepracticelerp_t *s, double time,
	const vec3_t origin, const vec3_t gravity, float stair, vec3_t out,
	float height, float *viewheight)
{
	double f = bound(0, (time - s->releasebegin)/s->releaseduration, 1);
	if (f >= 1)
	{
		s->releasing = false;
		return false;
	}
	CL_SourcePracticeEntry(origin, gravity, stair, out);
	/* Retire only the cosmetic offset; ordinary prediction/input is already
	   active at speed1. Preserve the classic stair height on BOTH sides. */
	f = 1 - f*f*(3 - 2*f);
	VectorMA(out, f, s->releaseoffset, out);
	*viewheight = height + f * s->releaseheight;
	return true;
}

/* Source changes its hull at completed duck transitions, independently of the
   eye spline. Only those configured posture hulls may keep camera history. */
static qboolean CL_SourcePracticePosture(int oldsolid, int solid,
	float standheight, float duckheight)
{
	vec3_t oldmins, oldmaxs, mins, maxs;
	int standsolid, ducksolid;
	if (oldsolid == solid)
		return true;
	if (oldsolid == ES_SOLID_NOT || oldsolid == ES_SOLID_BSP ||
		solid == ES_SOLID_NOT || solid == ES_SOLID_BSP)
		return false;
	COM_DecodeSize(oldsolid, oldmins, oldmaxs);
	COM_DecodeSize(solid, mins, maxs);
	if (oldmins[2] != 0 || !VectorCompare(oldmins, mins) ||
		oldmaxs[0] != maxs[0] || oldmaxs[1] != maxs[1] ||
		oldmaxs[0] <= 0 || oldmaxs[1] <= 0)
		return false;
	/* Same defaults as PMPlayer_TallBox/LowBox; presentation only. */
	oldmaxs[2] = oldmins[2] + (standheight > 0 ? standheight : 62);
	standsolid = COM_EncodeSize(oldmins, oldmaxs);
	oldmaxs[2] = oldmins[2] + (duckheight > 0 ? duckheight : 45);
	ducksolid = COM_EncodeSize(oldmins, oldmaxs);
	return (oldsolid == standsolid && solid == ducksolid) ||
		(oldsolid == ducksolid && solid == standsolid);
}

static qboolean CL_SourcePracticeContext(const playerview_t *pv)
{
	return cl_source_practice_lerp.ival && cls.state == ca_active && cl.validsequence &&
		!cls.demoplayback && cl.intermissionmode == IM_NONE && !cl.paused &&
		!pv->spectator && pv->cam_state == CAM_FREECAM &&
		pv->viewentity == pv->playernum + 1 && cl.worldmodel &&
		cl.worldmodel->loadstate == MLS_LOADED &&
		(cls.fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS) &&
		movevars.physicsmode == PHYSMODE_SOURCE &&
		!strcmp(InfoBuf_ValueForKey(&cl.serverinfo, "fs_sourcephase"), "1") &&
		pv->statsf[STAT_FS_TIMESCALE] >= 0.1f && pv->statsf[STAT_FS_TIMESCALE] <= 1 &&
		movevars.ticrate >= 0.001f && movevars.ticrate <= 0.1f &&
		pv->statsf[STAT_FS_TASPAUSE] == 0;
}

/* SOURCEPHASE is tagged by command, not packet. The outgoing ring already
   contains the integer durations *after* CSQC's fractional timescale carry.
   Use that seat's two tagged remainders to count coalesced completed ticks.
   Missing tags, a stale slot or a reset must not be treated as a long move. */
static int CL_SourcePracticeSteps(int seat, int previous, int ack, float tick)
{
	unsigned int a = (unsigned int)previous & UPDATE_MASK, b = (unsigned int)ack & UPDATE_MASK;
	int i, count;
	double elapsed;
	if (previous <= 0 || ack <= previous || ack - previous > UPDATE_MASK ||
		previous <= cl.playerview[seat].source_return.minack ||
		!cl.sourcephase[seat][a].valid || !cl.sourcephase[seat][b].valid ||
		!(cl.sourcephase[seat][a].carry >= 0 && cl.sourcephase[seat][a].carry < tick) ||
		!(cl.sourcephase[seat][b].carry >= 0 && cl.sourcephase[seat][b].carry < tick) ||
		cl.sourcephase[seat][a].sequence != (unsigned int)previous ||
		cl.sourcephase[seat][b].sequence != (unsigned int)ack ||
		cl.sourcephase[seat][a].owner != (unsigned int)(cl.playerview[seat].playernum + 1) ||
		cl.sourcephase[seat][b].owner != cl.sourcephase[seat][a].owner)
		return 0;
	elapsed = cl.sourcephase[seat][a].carry - cl.sourcephase[seat][b].carry;
	for (i = ack; i > previous; --i)
	{
		const outframe_t *out = &cl.outframes[i & UPDATE_MASK];
		if (out->cmd_sequence != i)
			return 0;
		elapsed += out->cmd[seat].msec * .001 * cl.gamespeed;
	}
	if (!(elapsed > 0 && elapsed <= tick * 4 + .0001))
		return 0;
	count = (int)floor(elapsed / tick + .5);
	return fabs(elapsed - count * tick) < .0001 ? count : 0;
}

static void CL_UpdateSourcePracticeView(int seat, playerview_t *pv, qboolean nopred)
{
	sourcepracticelerp_t *s = &sourcepractice[seat];
	packet_entities_t *pack;
	entity_state_t *ent = NULL;
	vec3_t velocity, delta, sampled, anchor;
	float scale = pv->statsf[STAT_FS_TIMESCALE];
	float tick = movevars.ticrate, interval, height = pv->viewheight, anchorheight;
	double time, target;
	float saveop = floor(pv->statsf[STAT_FS_SLOP] / 1000); /* Existing FS_SLOP_RADIX. */
	unsigned int sequence = cl.validsequence;
	int i, ack, steps;
	qboolean parked;

	if ((!nopred && scale != 1) || !CL_SourcePracticeContext(pv))
		goto reset;
	interval = tick / scale;
	/* CL_CalcClientTime can hold cl.servertime at the newest packet. A
	   delayed sample of that clock still freezes even inside a known segment.
	   Use realtime for playback and a separate grid for completed poses. */
	time = realtime;
	target = time - CL_SourcePracticeDelay(tick, scale);
	pack = &cl.inframes[sequence & UPDATE_MASK].packet_entities;
	if (!(time >= 0 && time < 1e9f && target > -1e9f && target < 1e9f))
		goto reset;
	for (i = 0; i < pack->num_entities; i++)
		if (pack->entities[i].number == pv->viewentity)
		{
			ent = &pack->entities[i];
			break;
		}
	if (!ent)
		goto reset;
	parked = scale < 1 && pv->statsf[STAT_FS_HOLD] == 1 &&
		(ent->u.q1.pmovetype & 0x3f) == MOVETYPE_NONE;
	if (!parked && (ent->u.q1.pmovetype & 0x3f) != MOVETYPE_WALK)
		goto reset;
	VectorCopy(ent->u.q1.exactvelocity, velocity);	//P2970
	if (s->blocked && sequence == s->sequence)
	{
		/* Even classic nopred can blend a short reset: hold its acknowledged
		   server endpoint, not an old/new intermediate body position. */
		VectorSubtract(s->sampleorg, pv->simorg, s->viewoffset);
		s->rendertime = cl.servertime;
		return;
	}
	s->blocked = false;
	if (s->haveview && !s->count && !s->releasing &&
		(s->owner != pv->viewentity || s->world != cl.worldmodel || s->servercount != cl.servercount))
		s->haveview = false;
	if ((s->count || s->releasing || s->parked) &&
		(s->owner != pv->viewentity || s->world != cl.worldmodel ||
		s->servercount != cl.servercount ||
		sequence - s->sequence > 0x7fffffffu || pack->servertime < s->packettime ||
		pack->servertime - s->packettime > interval * 4 ||
		((s->effects ^ ent->effects) & EF_TELEPORT_BIT) ||
		s->modelindex != ent->modelindex ||
		!CL_SourcePracticePosture(s->solidsize, ent->solidsize,
			movevars.standheight, movevars.duckheight) ||
		CL_SourcePracticeSaveEpochChanged(s->saveseq, s->saveop,
			pv->statsf[STAT_FS_SLSEQ], saveop)))
		goto discontinuity;
	/* A parked body is MOVETYPE_NONE. Do not fall through to classic
	   interpolation between the pre-load and parked body, even on a short
	   load. WALK can resume a command before the first tick moves the feet. */
	if (parked)
		goto discontinuity;
	if (s->parked)
	{
		VectorSubtract(ent->origin, s->sampleorg, delta);
		if (scale == 1 || !s->haveview || s->scale != scale || s->tick != tick ||
			DotProduct(delta, delta) > 128 * 128)
			goto discontinuity;
		if (VectorCompare(ent->origin, s->sampleorg) && pv->viewheight == s->sampleheight)
		{
			parked = true;
			goto discontinuity;
		}
	}
	if (s->count)
	{
		VectorSubtract(ent->origin, s->pose[(s->next + SOURCE_PRACTICE_POSES - 1) % SOURCE_PRACTICE_POSES].origin, delta);
		if (DotProduct(delta, delta) > 128 * 128)
			goto discontinuity; /* Same spherical bound as the nopred path. */
	}
	if (scale == 1)
	{
		if (s->count && s->haveview && time >= s->viewtime && time - s->viewtime < .25)
			CL_SourcePracticeRelease(s, time, pv->simorg, pv->gravitydir, pv->crouch, pv->viewheight);
		s->count = 0;
	}
	else if (!s->count || s->scale != scale || s->tick != tick)
	{
		if (s->haveview && time >= s->viewtime && time - s->viewtime < .25)
		{
			VectorCopy(s->vieworg, anchor);
			anchorheight = s->viewheight;
		}
		else
		{
			CL_SourcePracticeEntry(pv->simorg, pv->gravitydir, pv->crouch, anchor);
			anchorheight = pv->viewheight;
		}
		if (!CL_SourcePracticeRebase(s, time, tick, scale, anchor, anchorheight))
			goto reset;
	}
	s->hasoffset = false;
	if (scale < 1)
	{
		ack = cl.inframes[sequence & UPDATE_MASK].ackframe;
		steps = 0;
		if (!s->seeded || s->parked)
		{
			if (sequence != s->sequence)
				steps = CL_SourcePracticeSteps(seat, s->poseack, ack, tick);
			else /* another render of this packet is not a new eye sample */
				height = s->pose[(s->next + SOURCE_PRACTICE_POSES - 1) % SOURCE_PRACTICE_POSES].viewheight;
		}
		if (!CL_SourcePracticeFrame(s, time, target, tick, interval, ack, steps,
			ent->origin, velocity, height, sampled, &height))
			goto reset;
		if (cl_predtrace.ival && seat == 0 && sequence != s->sequence)
			Con_Printf("sourceview pace seq%u ack%d ticks%d buffer%.1f server%g view%g\n",
				sequence, ack, steps, (time - s->playtime) * 1000, ent->origin[0], sampled[0]);
		s->hasoffset = true;
	}
	else if (s->releasing)
		s->hasoffset = CL_SourcePracticeReleaseView(s, time, pv->simorg, pv->gravitydir,
			pv->crouch, sampled, pv->viewheight, &height);
	if (s->hasoffset)
	{
		s->sampleheight = height;
		VectorCopy(sampled, s->sampleorg);
		VectorSubtract(sampled, pv->simorg, s->viewoffset);
	}
	goto commit;
discontinuity:
	if (cl_predtrace.ival && seat == 0)
		Con_Printf("sourceview snap seq%u effects%u server%g body%g\n", sequence, ent->effects, ent->origin[0], pv->simorg[0]);
	s->count = s->next = 0;
	s->releasing = false;
	s->blocked = s->hasoffset = s->haveview = true;
	s->parked = parked;
	/* Keep the last unchanged WALK ack through rebase: several completed
	   ticks may arrive together after it. Parked NONE commands don't move. */
	s->poseack = parked && (ent->u.q1.pmovetype & 0x3f) == MOVETYPE_WALK ?
		cl.inframes[sequence & UPDATE_MASK].ackframe : 0;
	VectorCopy(ent->origin, s->vieworg);
	VectorCopy(ent->origin, s->sampleorg);
	s->viewheight = s->sampleheight = pv->viewheight;
	s->viewtime = time;
	VectorSubtract(ent->origin, pv->simorg, s->viewoffset);
commit:
	s->owner = pv->viewentity;
	s->world = cl.worldmodel;
	s->servercount = cl.servercount;
	s->scale = scale; s->tick = tick;
	s->sequence = sequence; s->packettime = pack->servertime;
	s->effects = ent->effects;
	s->modelindex = ent->modelindex; s->solidsize = ent->solidsize;
	s->saveop = saveop; s->saveseq = pv->statsf[STAT_FS_SLSEQ];
	s->rendertime = cl.servertime;
	/* Only V_CalcRefdef consumes this delta. Keep the shared body pair,
	   input callbacks, HUD/trail state and command buffers on their old path. */
	return;
reset:
	memset(s, 0, sizeof(*s));
}

qboolean CL_GetSourcePracticeViewOffset(const playerview_t *pv, vec3_t out, float *viewheight)
{
	sourcepracticelerp_t *s;
	int seat;
	for (seat = 0; seat < MAX_SPLITS; seat++)
		if (pv == &cl.playerview[seat])
			break;
	if (seat == MAX_SPLITS || !CL_SourcePracticeContext(pv))
		return false;
	s = &sourcepractice[seat];
	if (s->sequence != (unsigned int)cl.validsequence || s->rendertime != (float)cl.servertime)
		return false;
	/* Prediction/CSQC can refresh simorg again before this actual render
	   consumer. Keep the absolute sampled endpoint: reusing a delta measured
	   against an earlier simorg smears a short acknowledged reset. */
	if (s->hasoffset && s->releasing)
		s->hasoffset = CL_SourcePracticeReleaseView(s, realtime, pv->simorg,
			pv->gravitydir, pv->crouch, s->sampleorg, pv->viewheight, &s->sampleheight);
	if (s->hasoffset)
	{
		VectorCopy(s->sampleorg, s->vieworg);
		s->viewheight = s->sampleheight;
	}
	else
	{
		CL_SourcePracticeEntry(pv->simorg, pv->gravitydir, pv->crouch, s->vieworg);
		s->viewheight = pv->viewheight;
	}
	s->haveview = true;
	s->viewtime = realtime;
	if (!s->hasoffset)
		return false;
	VectorSubtract(s->sampleorg, pv->simorg, out);
	*viewheight = s->sampleheight;
	return true;
}

// These are derived QC handshake stats, not a protocol/capture format version.
#define STAT_SOURCE_RETURN_REQUEST 202
#define STAT_SOURCE_RETURN_SEED 203

static qboolean CL_SourceReturnOwner(int seat)
{
	playerview_t *pv = &cl.playerview[seat];
	qboolean owned = seat == 0 && cl.splitclients == 1 && cls.state == ca_active &&
		cls.protocol == CP_QUAKEWORLD && !cls.demoplayback &&
		!(cls.fteprotocolextensions2 & PEXT2_VRINPUTS) &&
		!pv->spectator && pv->cam_state == CAM_FREECAM && pv->cam_spec_track == -1 &&
		(unsigned int)pv->playernum < (unsigned int)cl.allocated_client_slots &&
		pv->viewentity == pv->playernum + 1;
	if (!owned || pv->source_return.owner != pv->playernum + 1 ||
		pv->source_return.userid != cl.players[pv->playernum].userid)
	{
		memset(&pv->source_return, 0, sizeof(pv->source_return));
		if (!owned)
			return false;
		pv->source_return.owner = pv->playernum + 1;
		pv->source_return.userid = cl.players[pv->playernum].userid;
	}
	return true;
}

// Interpolation exposes ring slots; prediction exposes full incoming identities.
// Normalize before applying the same absolute receive/epoch fence to both.
static int CL_SourceReturnEndpointFrame(int frame, qboolean ringslot)
{
	return ringslot ? cl.inframes[frame & UPDATE_MASK].frameid : frame;
}

static qboolean CL_SourceReturnFrameAllowed(const playerview_t *pv, int frame)
{
	const inframe_t *in = &cl.inframes[frame & UPDATE_MASK];
	return frame > 0 && frame <= cl.validsequence &&
		frame > cls.netchan.incoming_sequence - UPDATE_BACKUP &&
		in->frameid == frame && !in->invalid && in->ackframe >= pv->source_return.minack &&
		cl.outframes[in->ackframe & UPDATE_MASK].cmd_sequence == in->ackframe;
}

static void CL_SourceReturnClearCarry(player_state_t *state)
{
	memset(&state->pmsrc, 0, sizeof(state->pmsrc));
	state->jump_held = false;
	state->jump_msec = 0;
	state->waterjumptime = 0;
}

qboolean CL_SourcePracticePredictReset(int seat, float request, float seedframe)
{
	playerview_t *pv;
	inframe_t *in;
	player_state_t seed;
	int b, a, i;
	float oldstamina;
	int oldlandticks;
	if ((unsigned int)seat >= MAX_SPLITS || !CL_SourceReturnOwner(seat))
		return false;
	pv = &cl.playerview[seat];
	if (movevars.physicsmode != PHYSMODE_SOURCE || cl.intermissionmode != IM_NONE ||
		cl.paused || !cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED ||
		!(request >= 1 && request <= 16000000) || request != floor(request))
		return false;
	// Idempotence must not erase legitimate movement after the ready/final ACK.
	if (pv->source_return.completed == (int)request && seedframe == pv->source_return.seedframe)
		return true;
	if (pv->statsf[STAT_SOURCE_RETURN_REQUEST] != request)
		return false;
	if (seedframe == 0)
	{
		pv->source_return.request = request;
		return false;
	}
	if (pv->source_return.request != (int)request ||
		!(seedframe >= 1 && seedframe <= 16000000) || seedframe != floor(seedframe) ||
		pv->statsf[STAT_SOURCE_RETURN_SEED] != seedframe)
		return false;
	b = seedframe;
	if (!cl.validsequence || cl.validsequence > cls.netchan.incoming_sequence ||
		cl.validsequence <= cls.netchan.incoming_sequence - UPDATE_BACKUP)
		return false;
	in = &cl.inframes[cl.validsequence & UPDATE_MASK];
	a = in->ackframe;
	if (in->frameid != cl.validsequence || in->invalid || a != cl.ackedmovesequence ||
		b <= pv->source_return.minack || a < b || a - b >= UPDATE_BACKUP ||
		a >= cl.movesequence)
		return false;
	// Missing/stale/nonneutral history is a refusal, never a best-effort reset.
	for (i = b; i <= a; i++)
	{
		outframe_t *out = &cl.outframes[i & UPDATE_MASK];
		usercmd_t *cmd = &out->cmd[seat];
		if (out->cmd_sequence != i || cmd->sequence != (unsigned int)i ||
			cmd->msec != 0 || cmd->buttons || cmd->impulse ||
			cmd->forwardmove || cmd->sidemove || cmd->upmove)
			return false;
	}
	seed = in->playerstate[pv->playernum];
	if (cls.fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS)
	{
		packet_entities_t *pe = &in->packet_entities;
		for (i = 0; i < pe->num_entities; i++)
			if (pe->entities[i].number == pv->viewentity)
				break;
		if (i == pe->num_entities)
			return false;
		// Conversion reads network velocity/hull/type but also retains jumpheld.
		// Do it on a temporary, then clear carry, before mutating any history.
		CL_EntStateToPlayerState(&seed, &pe->entities[i]);
	}
	else if (seed.messagenum != cl.validsequence)
		return false;
	if (seed.pm_type != PM_NORMAL)
		return false;
	oldstamina = pv->prop.pmsrc.stamina;
	oldlandticks = pv->prop.pmsrc.landticks;
	for (i = 0; i < UPDATE_BACKUP; i++)
		CL_SourceReturnClearCarry(&cl.inframes[i].playerstate[pv->playernum]);
	CL_SourceReturnClearCarry(&seed);
	in->playerstate[pv->playernum] = seed;
	memset(&pv->prop, 0, sizeof(pv->prop));
	pv->prop.sequence = a;
	pv->prop.onground = seed.onground;
	VectorCopy(seed.gravitydir, pv->prop.gravitydir);
	VectorCopy(seed.velocity, pv->prop.velocity);
	VectorCopy(seed.origin, pv->prop.origin);
	memset(cl_propring[seat], 0, sizeof(cl_propring[seat]));	//FTESurf P2313: no row from before the reset seeds after it
	CL_PropRingKeep(seat, &pv->prop);
	CSQC_PredictBaseVelResetSeat(seat);
	pv->source_return.completed = request;
	pv->source_return.seedframe = b;
	pv->source_return.minack = a;
	Con_DPrintf("sourcepractice_predictreset req=%i B=%i A=%i oldprop stamina=%.9g landticks=%i new stamina=%.9g landticks=%i carry=%.9g minbase=%i\n",
		(int)request, b, a, oldstamina, oldlandticks, pv->prop.pmsrc.stamina,
		pv->prop.pmsrc.landticks, pv->prop.pmsrc.msec_carry, pv->source_return.minack);
	return true;
}

#define ROTATING_VIEW_TIME 0.080
#define ROTATING_VIEW_MAX 8.0f

static qboolean CL_RotatingBrushViewContext(const playerview_t *pv)
{
	return cl_pred_mover_view.ival && !cl_nopred.ival && cls.state == ca_active && cl.validsequence &&
		!cls.demoplayback && cl.intermissionmode == IM_NONE && !cl.paused &&
		!pv->spectator && pv->cam_state == CAM_FREECAM && pv->viewentity == pv->playernum + 1 &&
		pv->pmovetype == PM_NORMAL && movevars.physicsmode == PHYSMODE_SOURCE &&
		cl.worldmodel && cl.worldmodel->fromgame == fg_new &&
		pv->statsf[STAT_FS_TASPAUSE] == 0 && pv->statsf[STAT_FS_TIMESCALE] == 1;
}

static float CL_RotatingBrushViewWeight(const playerview_t *pv)
{
	double life = realtime - pv->rotatingbrushview.start;
	return pv->rotatingbrushview.active && life >= 0 && life < ROTATING_VIEW_TIME ?
		1 - life / ROTATING_VIEW_TIME : 0;
}

static const entity_state_t *CL_BrushPacketEntity(const packet_entities_t *pack, int num)
{
	int lo = 0, hi = pack->num_entities;
	while (lo < hi)
	{
		int mid = lo + (hi - lo) / 2;
		if (pack->entities[mid].number < num)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < pack->num_entities && pack->entities[lo].number == num ? &pack->entities[lo] : NULL;
}

static qboolean CL_RotatingBrushTouches(const physent_t *pe, const vec3_t angles, vec3_t start, vec3_t end, vec3_t lo, vec3_t hi)
{
	vec3_t axis[3];
	trace_t tr;
	AngleVectors(angles, axis[0], axis[1], axis[2]);
	VectorNegate(axis[1], axis[1]);
	pe->model->funcs.NativeTrace(pe->model, 0, PE_FRAMESTATE, axis, start, end, lo, hi, false, MASK_WORLDSOLID, &tr);
	return tr.startsolid || tr.allsolid || tr.fraction < 1;
}

static qboolean CL_IsRotatingBrushContact(const player_state_t *state, const vec3_t predicted)
{
	const inframe_t *latest = &cl.inframes[cl.validsequence & UPDATE_MASK];
	const packet_entities_t *history[8];
	int i, seq, samples = 0;
	vec3_t lo, hi;

	if (latest->frameid != cl.validsequence || latest->invalid)
		return false;
	// An angular reversal or a repeated packet can leave adjacent snapshots
	// at the same angle. Look back briefly, but not into stale PVS history.
	for (seq = cl.validsequence - 1; seq > 0 && seq > cl.validsequence - UPDATE_BACKUP; seq--)
	{
		const inframe_t *old = &cl.inframes[seq & UPDATE_MASK];
		if (old->frameid != seq || old->invalid)
			continue;
		if (latest->packet_entities.servertime - old->packet_entities.servertime > 0.10)
			break;
		history[samples++] = &old->packet_entities;
		if (samples == countof(history))
			break;
	}
	if (!samples)
		return false;

	VectorCopy(state->szmins, lo);
	VectorCopy(state->szmaxs, hi);
	// Include the contact clearance and modest separation as the brush swings away.
	lo[0] -= 4; lo[1] -= 4;
	hi[0] += 4; hi[1] += 4;
	for (i = 1; i < pmove.numphysent; i++)
	{
		const physent_t *pe = &pmove.physents[i];
		const entity_state_t *a, *b;
		model_t *model = pe->model;
		vec3_t start, end;
		float reach;
		int h;

		if (pe->nonsolid || !model || model->name[0] != '*' || model->type != mod_brush ||
			model->loadstate != MLS_LOADED || !model->funcs.NativeTrace)
			continue;
		VectorSubtract(state->origin, pe->origin, start);
		reach = model->radius + 96;
		if (DotProduct(start, start) > reach * reach)
			continue;
		a = CL_BrushPacketEntity(&latest->packet_entities, pe->info);
		if (!a || a->solidsize != ES_SOLID_BSP)
			continue;
		VectorSubtract(predicted, pe->origin, end);
		for (h = 0; h < samples; h++)
		{
			b = CL_BrushPacketEntity(history[h], pe->info);
			if (!b || b->solidsize != ES_SOLID_BSP || a->modelindex != b->modelindex || !VectorEquals(a->origin, b->origin))
				break;
			if (!VectorEquals(a->angles, b->angles))
			{
				// Check both the current and recent rotated shape. After a push,
				// the new client hull can already be beyond the swinging edge.
				if (CL_RotatingBrushTouches(pe, pe->angles, start, end, lo, hi) ||
					CL_RotatingBrushTouches(pe, b->angles, start, end, lo, hi))
					return true;
				break;
			}
		}
	}
	return false;
}

static void CL_RecordRotatingBrushView(playerview_t *pv, const player_state_t *state, int ack, vec3_t error)
{
	vec3_t delta;
	float len;

	if (state->pm_type != PM_NORMAL || ack <= pv->rotatingbrushview.ack)
		return;
	pv->rotatingbrushview.ack = ack;
	VectorSubtract(pv->prop.origin, state->origin, delta);
	len = DotProduct(delta, delta);
	if (len > ROTATING_VIEW_MAX * ROTATING_VIEW_MAX || fabsf(delta[2]) > 0.5f)
	{
		pv->rotatingbrushview.active = false;
		VectorClear(error);
		return;
	}
	if (len < 0.25f * 0.25f || !CL_IsRotatingBrushContact(state, pv->prop.origin))
		return;
	delta[2] = 0;
	VectorCopy(delta, error);
}

static void CL_UpdateRotatingBrushView(playerview_t *pv, qboolean nopred, const vec3_t error)
{
	vec3_t step, delta;
	float match, size = DotProduct(error, error);

	VectorSubtract(pv->rotatingbrushview.origin, pv->simorg, step);
	VectorCopy(pv->simorg, pv->rotatingbrushview.origin);
	if (nopred || pv->portalpmtype != PM_NORMAL || DotProduct(step, step) > 48*48 ||
		DotProduct(pv->portaloffset, pv->portaloffset) > 0)
	{
		pv->rotatingbrushview.active = false;
		return;
	}
	if (!CL_RotatingBrushViewWeight(pv))
		pv->rotatingbrushview.active = false;
	// The ack error and the visible step need not match: replay can already
	// have corrected it, or moved the opposite way. Never add a second kick.
	if (!size || (match = DotProduct(error, step)) <= 0)
		return;
	VectorScale(error, min(1, match / size), delta);
	VectorMA(delta, CL_RotatingBrushViewWeight(pv), pv->rotatingbrushview.offset, delta);
	if (DotProduct(delta, delta) > ROTATING_VIEW_MAX * ROTATING_VIEW_MAX)
		VectorScale(delta, ROTATING_VIEW_MAX / VectorLength(delta), delta);
	VectorCopy(delta, pv->rotatingbrushview.offset);
	pv->rotatingbrushview.offsetack = pv->rotatingbrushview.ack;
	pv->rotatingbrushview.start = realtime;
	pv->rotatingbrushview.active = true;
	if (cl_pred_mover_view.ival == 2)
		Con_Printf("moverview start ack %i rawstep %.3f %.3f offset %.3f %.3f\n",
			pv->rotatingbrushview.offsetack, -step[0], -step[1], delta[0], delta[1]);
}

void CL_ApplyRotatingBrushView(playerview_t *pv, vec3_t eye)
{
#ifdef CSQC_DAT
	extern world_t csqc_world;
	vec3_t end;
	trace_t tr;
	float weight = CL_RotatingBrushViewWeight(pv);

	if (!weight || !CL_RotatingBrushViewContext(pv) || !csqc_world.progs)
		return;
	VectorMA(eye, weight, pv->rotatingbrushview.offset, end);
	// Cut the ease immediately if a door edge or wall enters the short eye path.
	tr = World_Move(&csqc_world, eye, vec3_origin, vec3_origin, end, MOVE_NOMONSTERS, csqc_world.edicts);
	if (!tr.startsolid && !tr.allsolid && tr.fraction == 1)
	{
		if (cl_pred_mover_view.ival == 2)
			Con_Printf("moverview ack %i t %.3f eye %.3f %.3f display %.3f %.3f\n", pv->rotatingbrushview.offsetack, realtime, eye[0], eye[1], end[0], end[1]);
		VectorCopy(end, eye);
	}
	else
		pv->rotatingbrushview.active = false;
#endif
}

/*Patch 2803: the mover's own word on the ground, false where nothing was predicted. pv->onground is not it: the
  crouch smoothing's probe replaces it each frame and looks 1 u down, where Source stands a body up to 2 u up.*/
qboolean	cl_predground[MAX_SPLITS];

void CL_PredictMovePNum (int seat)
{
	//when this is called, the entity states have been interpolated.
	//interpolation state should be updated to match prediction state, so entities move correctly in mirrors/portals.

	//this entire function is pure convolouted bollocks.
	struct {
		int frame;
		double time;
		player_state_t *state;
		usercmd_t *cmd;
	} from, to;
	playerview_t *pv = &cl.playerview[seat];
	int			i;
	float		f;
	outframe_t	*backdate;
	player_state_t framebuf[2];	//need two framebufs so we can interpolate between two states.
	player_state_t keepstate;	//FTESurf Patch 1742: the replay's base when the prediction is kept
	static player_state_t nullstate;
	int			oldphysent;
	double		simtime;	//this is server time if nopred is set (lerp-only), and local time if we're predicting
	extern cvar_t cl_netfps;
	lerpents_t	*le;
	qboolean	nopred;
	qboolean	lerpangles = false;
	int			trackent;
	qboolean	cam_nowlocked = false;
	usercmd_t indcmd;
	/*FTESurf Patch 269 instrumentation -- see cl_predtrace.*/
	int			pt_replays = 0;		/*commands re-simulated from the last ack*/
	int			pt_extrap = 0;		/*0 none, 1 copied cl_pendingcmd, 2 copied the last sent cmd*/
	float		pt_msec = 0;		/*the partial command's duration*/
	float		pt_f = -1;			/*the blend fraction, -1 if no blend happened*/
	qboolean	source_eye_clipped = false;
	float		source_eye_raw = 0, source_eye_limit = 0;
	qboolean	source_eye_valid = false;
	float		source_eye_f = -1;	/*P1301: the fraction the feet were lerped by, -1 if they were not*/
	float		source_eye_to = 0;	/*P1686: the to-tick's world eye, from to.state rather than pmove's origin*/
	float		ag_eye = 0;			/*P1628: AG's newest world eye z, when ag_eye_valid*/
	qboolean	ag_eye_valid = false;
	int			pt_rec = -1;		/*P1301: this frame's cl_predtrace record, if any*/
	qboolean diag_phasehit;
	pred_diag_seed_t diag = {0};
	pred_diag_view_t previous = pred_view[seat];
	pred_detail_t *detail = NULL;
	qboolean rotatingview = CL_RotatingBrushViewContext(pv);
	vec3_t rotatingerror = {0, 0, 0};

	pred_view[seat].to = 0;	//early return, no prediction or a partial command breaks the pair
	pv->simrampcontact = 0;
	pv->simtopspeed = 0;
	cl_predground[seat] = false;
	if (!rotatingview || pv->rotatingbrushview.player != pv->playernum ||
		pv->rotatingbrushview.servercount != cl.servercount ||
		pv->rotatingbrushview.saveseq != pv->statsf[STAT_FS_SLSEQ] ||
		(cl.currentpackentities && cl.currentpackentities->fixangles[seat]))
	{
		memset(&pv->rotatingbrushview, 0, sizeof(pv->rotatingbrushview));
		pv->rotatingbrushview.player = pv->playernum;
		pv->rotatingbrushview.servercount = cl.servercount;
		pv->rotatingbrushview.saveseq = pv->statsf[STAT_FS_SLSEQ];
		rotatingview = false;
	}

	/* Clear even on the early-return paths (disconnect/demo/pause/seat swap). */
	if (!CL_SourcePracticeContext(pv))
		memset(&sourcepractice[seat], 0, sizeof(sourcepractice[seat]));
	CL_SourceReturnOwner(seat);
	simtime = CL_GetPredictionRealtime(pv);

	pv->nolocalplayer = !!(cls.fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS) || (cls.protocol != CP_QUAKEWORLD);

	if (!pv->spectator && (pv->cam_state != CAM_FREECAM || pv->cam_spec_track != -1))	//just in case
	{
		if (pv->cam_state != CAM_FREECAM)
			pv->viewentity = (cls.demoplayback)?0:(pv->playernum+1);
		pv->cam_state = CAM_FREECAM;
		pv->cam_spec_track = -1;
	}

#ifdef Q2CLIENT
	if (cls.protocol == CP_QUAKE2)
	{
		if (!cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED)
			return;
		pv->crouch = 0;
		CLQ2_PredictMovement(seat);
		return;
	}
#endif

	if (cl.paused && !(cls.demoplayback!=DPB_MVD) && pv->cam_state == CAM_FREECAM)
		return;

	if (!cl.validsequence)
	{
		return;
	}

	if (cl.intermissionmode == IM_QWSCORES)
	{
		//quakeworld locks view position once you hit intermission.
		VectorCopy (pv->intermissionangles, pv->simangles);
		return;
	}
	else if (cl.intermissionmode != IM_NONE)
		lerpangles = false;	//will do angles later.
	else
	{
		if (cl.currentpackentities && cl.currentpackentities->fixangles[seat])
		{
			if (cl.previouspackentities && cl.previouspackentities->fixangles[seat]==cl.currentpackentities->fixangles[seat])
			{
				for (i = 0; i < 3; i++)
					pv->simangles[i] = LerpAngles360(cl.currentpackentities->fixedangles[seat][i], cl.previouspackentities->fixedangles[seat][i], 1-(cl.previouspackentities->fixangles[seat]?cl.packfrac:1));
			}
			else
				VectorCopy(cl.currentpackentities->fixedangles[seat], pv->simangles);

			if (cls.demoplayback)
				VectorCopy(pv->simangles, pv->viewangles);

			if (cl.currentpackentities->fixangles[seat] == 2)
				lerpangles = (cls.demoplayback == DPB_QUAKEWORLD);
		}
		else
		{
			lerpangles = (cls.demoplayback == DPB_QUAKEWORLD);
			VectorCopy (pv->aimangles, pv->simangles);
		}
	}

	//if we now know where our target player is, we can finally lock on to them.
	if (pv->cam_state == CAM_PENDING && pv->cam_spec_track >= 0 && pv->cam_spec_track < cl.allocated_client_slots && pv->viewentity != pv->cam_spec_track+1)
	{
		if ((cl.inframes[cl.validsequence & UPDATE_MASK].playerstate[pv->cam_spec_track].messagenum == cl.validsequence) ||
			(pv->cam_spec_track+1 < cl.maxlerpents && cl.lerpents[pv->cam_spec_track+1].sequence == cl.lerpentssequence) ||
			CSQC_GetSSQCEntityOrigin(pv->cam_spec_track+1, NULL))
		{
			pv->cam_state = CAM_EYECAM;
			pv->viewentity = pv->cam_spec_track+1;
			cam_nowlocked = true;
		}
	}

	if (pv->cam_state == CAM_WALLCAM)
		trackent = pv->cam_spec_track+1;
	else
		trackent = pv->viewentity;

	nopred = cl_nopred.ival;

	//don't wrap
	if (!cl.ackedmovesequence)
		nopred = true;
	else if (cl.movesequence - cl.ackedmovesequence >= UPDATE_BACKUP-1)
		nopred = true;

	/*FTESurf Patch 243: DECIDE WITH THE MOVETYPE WE WERE JUST SENT, not with
	  the one we decided with last frame.

	  pv->pmovetype is read by the test immediately below and assigned only at
	  the two sites further down this same function (from to.state->pm_type,
	  and again after the prediction loop) -- both AFTER the read.  So the value
	  tested has always been the PREVIOUS call's, one frame stale, and stale in
	  both directions:

	    * the frame a freeze BEGINS still predicts, running pmove forward
	      against a player the server has already pinned;
	    * the frame a freeze ENDS still takes the interpolating branch below,
	      which lerps simorg and simvel between the frozen state and the
	      released one with frac < 1.  The 128-unit teleport guard in that
	      branch does not save it, because a player released from a freeze has
	      not moved anywhere.  CSQC reads that blend as pmove_vel, which is how
	      FTESurf's HUD came to print exactly one frame of a speed that was
	      neither the parked value nor the live one every time a save-lock hold
	      was let go -- reported as "it will say the wrong value for a frame,
	      but switch to the correct value".

	  This does not invent a value: it reads the same newest state that the
	  assignment further down is about to use, only earlier.  Camera-locked
	  views are excluded because their pmovetype legitimately comes from the
	  TRACKED player's state rather than our own, and CAM_ISLOCKED forces
	  nopred below in any case; nolocalplayer protocols have no player state to
	  read; and the demo/MVD paths pick their states differently.

	  cl_predict_freshtype 0 restores the historical behaviour exactly.*/
	if (cl_predict_freshtype.ival && !pv->nolocalplayer && !CAM_ISLOCKED(pv) &&
		cls.demoplayback != DPB_MVD && cl.validsequence &&
		(unsigned int)pv->playernum < (unsigned int)cl.allocated_client_slots)
	{
		player_state_t *fresh = &cl.inframes[cl.validsequence & UPDATE_MASK].playerstate[pv->playernum];
		if (fresh->messagenum == cl.validsequence)
			pv->pmovetype = fresh->pm_type;
	}

	//these things also force-disable prediction
	if (cls.demoplayback==DPB_MVD ||
		cl.intermissionmode != IM_NONE || cl.paused || pv->pmovetype == PM_FREEZE || CAM_ISLOCKED(pv) ||
		(pv->pmovetype == PM_NONE && !CSQC_PredictsHeld()))	//FTESurf Patch 754
	{
		nopred = true;
	}

	// figure out the first frame to lerp from.
	// we generate one new input frame every 1/72th of a second, with a refresh rate of 60hz that's blatently obvious
	// if we live in the present, we'll only have half a frame. in order to avoid extrapolation (which can give a swimmy feel), we live in the past by one frame time period
	// if we're running somewhere with a low latency, we can get a reply from the server before our next input frame is even generated, so we need to go backwards beyond the current state

	if (nopred)
	{
		lerpangles = false;
		//match interpolation info
		from.frame = ((char*)cl.previouspackentities - (char*)&cl.inframes[0].packet_entities) / sizeof(inframe_t);
		from.time = cl.inframes[from.frame & UPDATE_MASK].packet_entities.servertime;
		to.frame = ((char*)cl.currentpackentities - (char*)&cl.inframes[0].packet_entities) / sizeof(inframe_t);
		to.time = cl.inframes[to.frame & UPDATE_MASK].packet_entities.servertime;
		simtime = cl.currentpacktime;
		to.cmd = from.cmd = NULL;
	}
	else
	{
		to.frame = from.frame = 0;
		to.time = from.time = 0;
		to.cmd = from.cmd = NULL;

		//try to find the inbound frame that sandwiches the realtime that we're trying to simulate.
		//if we're predicting, this will be some time in the future, and thus we'll be forced to pick the most recent frame.
		//if we're interpolating, we'll need to grab the frame before that.
		//we're only interested in inbound frames, not outbound, but its outbound frames that contain the prediction timing, so we need to look that up
		//(note that in qw, inframe[i].ack==i holds true, but this code tries to be generic for unsyncronised protocols)
		//(note that in nq, using outbound times means we'll skip over dupe states without noticing, and input packets with dupes should also be handled gracefully)
//		Con_DPrintf("in:%i:%i out:%i:%i ack:%i\n", cls.netchan.incoming_sequence, cl.validsequence, cls.netchan.outgoing_sequence,cl.movesequence, cl.ackedmovesequence);
		for (i = cl.validsequence; i >= cls.netchan.incoming_sequence - UPDATE_MASK; i--)
		{
			int out;
			//skip frames which were not received, or are otherwise invalid. yay packetloss
			if (cl.inframes[i & UPDATE_MASK].frameid != i || cl.inframes[i & UPDATE_MASK].invalid)
			{
//				Con_DPrintf("stale incoming command %i\n", i);
				continue;
			}

			//each inbound frame tracks the outgoing frame that was last applied to it, and its outgoing frames that contain our timing info
			out = cl.inframes[i&UPDATE_MASK].ackframe;
			if (out < pv->source_return.minack)
				continue;
			backdate = &cl.outframes[out & UPDATE_MASK];
			if (backdate->cmd_sequence != out)
			{
//				Con_DPrintf("stale outgoing command %i (%i:%i:%i)\n", i, out, backdate->cmd_sequence, backdate->server_message_num);
				continue;
			}
			//okay, looks valid

			//if this is the first one we found, make sure both from+to are set properly
			if (!from.frame)
			{
				from.frame = i;
				from.time = backdate->senttime;
			}
			to = from;
			to.state = NULL;

			from.frame = i;
			from.time = backdate->senttime;
			from.cmd = &backdate->cmd[seat];
			if (cl.inframes[to.frame&UPDATE_MASK].ackframe > pv->prop.sequence)
				continue; //if we didn't predict to this frame yet, then the waterjump etc state will be invalid, so try to go for an older frame so that it actually propagates properly.
			if (from.time < simtime && from.frame != to.frame)
				break;	//okay, we found the first frame that is older, no need to continue looking
		}
	}

//	Con_DPrintf("sim%f, %i(%i-%i): old%f, cur%f\n", simtime, cl.ackedmovesequence, fromframe, toframe, fromtime, totime);

	// Interpolation/no-prediction must obey the same epoch as replay/extrapolation.
	if (pv->source_return.minack)
	{
		inframe_t *latest = &cl.inframes[cl.validsequence & UPDATE_MASK];
		if (!CL_SourceReturnFrameAllowed(pv, cl.validsequence))
			return;
		from.frame = CL_SourceReturnEndpointFrame(from.frame, nopred);
		to.frame = CL_SourceReturnEndpointFrame(to.frame, nopred);
		if (!CL_SourceReturnFrameAllowed(pv, from.frame) || !CL_SourceReturnFrameAllowed(pv, to.frame))
		{
			from.frame = to.frame = cl.validsequence;
			from.time = to.time = nopred ? latest->packet_entities.servertime : cl.outframes[latest->ackframe & UPDATE_MASK].senttime;
			from.cmd = to.cmd = &cl.outframes[latest->ackframe & UPDATE_MASK].cmd[seat];
		}
	}

	if ((pv->cam_state == CAM_WALLCAM || pv->cam_state == CAM_EYECAM) && trackent && trackent <= cl.allocated_client_slots)
	{
		from.state = &cl.inframes[from.frame & UPDATE_MASK].playerstate[trackent-1];
		to.state = &cl.inframes[to.frame & UPDATE_MASK].playerstate[trackent-1];
	}
	else
	{
		if (cls.demoplayback==DPB_MVD)
		{
			pv->nolocalplayer = false;
			from.state = &cl.inframes[cl.ackedmovesequence & UPDATE_MASK].playerstate[pv->playernum];
			to.state = &cl.inframes[cl.movesequence & UPDATE_MASK].playerstate[pv->playernum];
		}
		else
		{
			from.state = &cl.inframes[from.frame & UPDATE_MASK].playerstate[pv->playernum];
			to.state = &cl.inframes[to.frame & UPDATE_MASK].playerstate[pv->playernum];
		}
	}
	pv->pmovetype = to.state->pm_type;
	le = &cl.lerpplayers[pv->playernum];

	if (!from.cmd)
		from.cmd = &cl.outframes[from.frame & UPDATE_MASK].cmd[pv->playernum];
	if (!to.cmd)
		to.cmd = &cl.outframes[to.frame & UPDATE_MASK].cmd[pv->playernum];

	//if our network protocol doesn't have a concept of separate players, make sure our player states are updated from those entities
	//fixme: use entity states instead of player states to avoid the extra work here
	if (pv->nolocalplayer)
	{
		packet_entities_t *pe;
		pe = &cl.inframes[from.frame & UPDATE_MASK].packet_entities;
		if (!pe->num_entities && !from.frame)
			pe = &cl.inframes[to.frame & UPDATE_MASK].packet_entities;
		for (i = 0; i < pe->num_entities; i++)
		{
			if (pe->entities[i].number == trackent)
			{
				CL_EntStateToPlayerState(from.state, &pe->entities[i]);
				if (nopred)
					from.time -= (pe->entities[i].u.q1.msec / 1000.0f);	//correct the time to match stale players
				break;
			}
		}
		if (i == pe->num_entities && pv->nolocalplayer)
		{
			if (cls.state >= ca_active)
				return;	//no player, nothing makes sense any more.
			from.state = &nullstate;
			nopred = true;
		}

		pe = &cl.inframes[to.frame & UPDATE_MASK].packet_entities;
		for (i = 0; i < pe->num_entities; i++)
		{
			if (pe->entities[i].number == trackent)
			{
				CL_EntStateToPlayerState(to.state, &pe->entities[i]);
				if (nopred)
					to.time -= (pe->entities[i].u.q1.msec / 1000.0f);	//correct the time to match stale players. FIXME: this can push the simtime into the 'future' resulting in stuttering
				if (cls.fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS)
				{
#ifdef QUAKESTATS
					//putting weapon frames in there was a stupid idea. qwisms I guess.
					if (!(cls.fteprotocolextensions2 & PEXT2_PREDINFO))
					{
						pv->stats[STAT_WEAPONFRAME] = cl.players[pv->playernum].stats[STAT_WEAPONFRAME] = pe->entities[i].u.q1.weaponframe;
						pv->statsf[STAT_WEAPONFRAME] = cl.players[pv->playernum].statsf[STAT_WEAPONFRAME] = pe->entities[i].u.q1.weaponframe;
					}
#endif
					pv->pmovetype = to.state->pm_type;
				}
				break;
			}
		}
		if (i == pe->num_entities && pv->nolocalplayer)
		{
			to.state = &nullstate;
			nopred = true;
		}
		if (pv->nolocalplayer && trackent < cl.maxlerpents)
		{
			le = &cl.lerpents[trackent];
			if (le->sequence != cl.lerpentssequence)
				nopred = true;	//err, guys, this guy ain't valid... we don't know who we are! no point predicting.
		}
	}

	// Clear on interpolation/no-prediction paths too; a prior correction must not latch.
	VectorClear(pv->portaloffset);
	pv->portalpmtype = to.state->pm_type;
	VectorAdd(to.state->szmins, to.state->szmaxs, pv->portalcentre);
	VectorScale(pv->portalcentre, 0.5f, pv->portalcentre);

	// predict forward until cl.time <= to->senttime
	oldphysent = pmove.numphysent;
	CL_SetSolidPlayers();
	pmove.skipent = trackent;

	//just in case we don't run any prediction
	VectorCopy(to.state->gravitydir, pmove.gravitydir);

	//if all else fails...
	pmove.pm_type = to.state->pm_type;
	pmove.onground = to.state->onground;
	VectorCopy(to.state->szmins, pmove.player_mins);
	VectorCopy(to.state->szmaxs, pmove.player_maxs);

	if (!nopred)
	{
		int stopframe;
		/*FTESurf Patch 337: no chain reset here any more.  The chain restarts
		  every rendered frame, and everything the hook leaves behind -- the
		  basevelocity ring, the angle-snap ring -- is keyed by command sequence
		  precisely so restarts cannot corrupt it.  Patch 335's ResetChain call
		  cleared the carrier every frame and cost the first replayed command
		  one command of push (a stable 4.00 u error on 400 u/s boosters,
		  measured in play on bhop_mom_training_beta).*/
		//Con_Printf("Pred %i to %i\n", to.frame+1, min(from.frame+UPDATE_BACKUP, cl.movesequence));

		int snapshot = to.frame;	//selected inbound frame before conversion to its move ACK
		//fix up sequence numbers for nq
		int validsequence = cl.inframes[cl.validsequence&UPDATE_MASK].ackframe;
		from.frame = cl.inframes[from.frame&UPDATE_MASK].ackframe;
		to.frame = cl.inframes[to.frame&UPDATE_MASK].ackframe;
		pring_firsti = to.frame+1;	//FTESurf Patch 1195
		for (i=to.frame+1, stopframe=min(from.frame+UPDATE_BACKUP, cl.movesequence) ; i < stopframe; i++)
		{
			outframe_t *of = &cl.outframes[i & UPDATE_MASK];
			if (to.time >= simtime)
				break;
			if (of->cmd_sequence != i)
			{
//				Con_DPrintf("trying to predict a frame which is no longer valid\n");
				break;
			}
			//okay, move it forward a frame.
			from = to;

			to.cmd = &of->cmd[seat];
			to.time = of->senttime;
			to.frame = i;//qw debug
			to.state = &framebuf[to.frame&1];

			if (from.frame == pv->prop.sequence && pv->prop.sequence)
			{
				/*FTESurf Patch 335: THE SNAP-BACK METER.  from.state here is the
				  server's own state for a command this client already predicted,
				  and pv->prop.origin is what the prediction said -- so their
				  difference IS the correction the renderer is about to swallow.
				  Small is the ordinary residue of packet quantisation; big is
				  the two simulations disagreeing, which on a game whose whole
				  promise is "a snap-back is a bug" has to be a NUMBER somebody
				  can quote, not a vibe.  One line per acked command, gated on
				  cl_prederror (units, 0 = off).*/
				/*FTESurf Patch 1040: not while noclipping within 0.3 s of a noclip speed change (P1029's
				  Shift+wheel).  The server applies pm_noclipspeed at whichever command it runs next and the
				  client re-predicts every unacked command at the new speed, so one or two commands in flight
				  disagree by construction (5.2 or 10.4 units between 4x and 6x, measured, hosted game or not);
				  only a per-command speed would remove it.  Noclip voids the run, and this line is for
				  disagreements nobody has explained.*/
				/*FTESurf Patch 1195: every comparison, printed or not, once per acked command.  Only the
				  loop's first pass compares the server's state: later passes match a prop this loop just
				  saved, predicted against predicted (zero by construction; P1195 arm 2's ring was all such).*/
				if (i == pring_firsti && (pring_server[seat] != cl.servercount || from.frame + UPDATE_BACKUP < pring_lastseq[seat]))
				{	//a new connection restarts the sequence (Netchan_Setup), and the old rows are another game's
					pring_server[seat] = cl.servercount;
					memset(pred_detail[seat], 0, sizeof(pred_detail[seat]));
					pring_n[seat] = pring_head[seat] = pring_lastseq[seat] = 0;
				}
				if (i == pring_firsti && (from.frame > pring_lastseq[seat] || !pring_n[seat]))
				{
					pring_t *r = &pring[seat][pring_head[seat]];
					pring_lastseq[seat] = from.frame;
					pring_head[seat] = (pring_head[seat] + 1) % PRING_MAX;
					if (pring_n[seat] < PRING_MAX)
						pring_n[seat]++;
					r->t = realtime;
					r->seq = from.frame;
					VectorCopy(pv->prop.origin, r->porg);
					VectorCopy(from.state->origin, r->sorg);
					VectorCopy(pv->prop.velocity, r->pvel);
					VectorCopy(from.state->velocity, r->svel);	//not maintained for the local player under replacement deltas
					r->pground = pv->prop.onground;
					r->sground = from.state->onground;
					r->pmtype = from.state->pm_type;
					CL_PredictionDiagCopy(r, pv, from.frame,
						cl.outframes[from.frame & UPDATE_MASK].cmd_sequence == from.frame);
					detail = CL_PredictionDetail(seat, trackent, snapshot, r);
					// Diagnostic inputs belong to this acknowledged move and local seat.
					const outframe_t *cmdframe = &cl.outframes[from.frame & UPDATE_MASK];
					const usercmd_t *reportcmd = cmdframe->cmd_sequence == from.frame ? &cmdframe->cmd[seat] : NULL;
					if (reportcmd)
					{
						r->msec = reportcmd->msec;
						VectorCopy(reportcmd->angles, r->ang);
						r->fm = reportcmd->forwardmove;
						r->sm = reportcmd->sidemove;
						r->um = reportcmd->upmove;
						r->buttons = (unsigned int)reportcmd->buttons;
					}
					else
					{
						r->msec = 0;
						VectorClear(r->ang);
						r->fm = r->sm = r->um = 0;
						r->buttons = 0;
					}
				}
				if (rotatingview && from.state != &framebuf[0] && from.state != &framebuf[1])
					CL_RecordRotatingBrushView(pv, from.state, from.frame, rotatingerror);
				static float pt_ncspeed;
				static double pt_ncchanged = -1;
				if (movevars.noclipspeed != pt_ncspeed)
				{
					pt_ncspeed = movevars.noclipspeed;
					pt_ncchanged = realtime;
				}
				if (cl_prederror.value > 0 &&
					!((from.state->pm_type == PM_SPECTATOR || from.state->pm_type == PM_OLD_SPECTATOR) && realtime - pt_ncchanged < 0.3))
				{
					static int pt_err_lastseq[MAX_SPLITS];
					vec3_t perr;
					float e;
					VectorSubtract(from.state->origin, pv->prop.origin, perr);
					e = DotProduct(perr, perr);
					if (e > cl_prederror.value * cl_prederror.value && pt_err_lastseq[seat] != from.frame)
					{
						pt_err_lastseq[seat] = from.frame;
						Con_Printf("prederr: seq %i origin off by %.2f (predicted %.1f %.1f %.1f, server %.1f %.1f %.1f)\n",
								from.frame, sqrt(e),
								pv->prop.origin[0], pv->prop.origin[1], pv->prop.origin[2],
								from.state->origin[0], from.state->origin[1], from.state->origin[2]);
						Cvar_ForceSet(&cl_prederror_last, va("%i %i %.2f %.1f %.1f %.1f %.1f %.1f %.1f",
								seat, from.frame, sqrt(e),
								pv->prop.origin[0], pv->prop.origin[1], pv->prop.origin[2],
								from.state->origin[0], from.state->origin[1], from.state->origin[2]));
						Cvar_ForceSet(&cl_prederror_count, va("%i", cl_prederror_count.ival + 1));
					}
				}
				if (!(cls.z_ext & Z_EXT_PF_ONGROUND))
					from.state->onground = pv->prop.onground;
				if (!(cls.z_ext & Z_EXT_PM_TYPE))
					from.state->jump_held = pv->prop.jump_held;
				from.state->jump_msec = pv->prop.jump_msec;
				from.state->waterjumptime = pv->prop.waterjumptime;
				//FTESurf Patch 132: duck/tick state, exactly as the extrapolation
				//block below does it.  Omitting it here is not a missing nicety --
				//pmsrc is never networked, so from.state is whatever the snapshot
				//ring slot last held, i.e. ducked==false.  The origin arriving from
				//the server ALREADY contains the mid-air duck's +18,
				//so a replay seeded with ducked==false finishes the
				//duck a second time and adds another 18 units.  Whether
				//a rendered frame takes this path or the extrapolation one alternates
				//with whether this loop runs any iterations at all, which is why the
				//symptom was a camera shaking at exactly frame rate, and why it only
				//showed in mid-air: the origin bump is gated on !onground.
				from.state->pmsrc = pv->prop.pmsrc;
				if (!(cls.fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS))
					VectorCopy(pv->prop.gravitydir, from.state->gravitydir);
				//FTESurf Patch 1742: an agreeing server state hands the replay the prediction itself (a copy: the
				//snapshot ring keeps the server's), so the older commands' inputs are the bytes the memo holds
				if (i == pring_firsti && from.state != &keepstate)
				{
					player_state_t *k = CL_PredictKeep(pv, from.state, &keepstate);
					if (k != from.state)
						pkeep_kept++;
					else
						pkeep_snapped++;
					from.state = k;
				}
			}
			else if (from.state != &framebuf[0] && from.state != &framebuf[1] && CL_PropRing(seat, from.frame))
				CL_PropApply(from.state, CL_PropRing(seat, from.frame));	//FTESurf P2313: an older ack's own state
			//FTESurf Patch 754: the posture the hull states, propagated or not (a
			//resume after a no-prediction stretch seeds a zeroed pmsrc).  Our own
			//predicted frames carry a matching hull, so this only acts on a snapshot.
			diag_phasehit = CL_PredictSourcePhase(seat, from.frame, from.state);
			PMPlayer_FollowServer(&from.state->pmsrc, from.state->szmins, from.state->szmaxs, pv->statsf[STAT_VIEWHEIGHT]);
			CL_PredictionDiagAnchor(&diag, from.frame, from.state->pmsrc.msec_carry, diag_phasehit);
			cl_pred_localchain = true;	//FTESurf Patch 335
			CL_PredictUsercmd (seat, trackent, from.state, to.state, to.cmd);
			cl_pred_localchain = false;
			diag.parts += cl_pred_diag_parts;
			diag.ticks += cl_pred_diag_ticks;
			if (detail && previous.to == i && detail->snapshot > 0 && cl_pred_diag_parts &&
				previous.server == cl.servercount &&
				previous.player == pv->playernum && previous.seed >= pv->source_return.minack &&
				trackent == pv->playernum+1 && !pv->spectator && !cls.demoplayback)
				CL_PredictionReblend(detail, &previous, from.time, to.time, from.state->origin, to.state->origin);
			pt_replays++;	//FTESurf Patch 269
			if ((movevars.physicsmode == PHYSMODE_SOURCE && movevars.sourceversion >= 11) || movevars.physicsmode == PHYSMODE_AG)
				CL_SourceEyeKeep(seat, to.frame, to.state->origin);	//P1301 (P1628: and AG); extrapolated partial commands are not kept
			if (i <= validsequence && simtime >= to.time)
			{	//this frame is final keep track of our propagated values.
				pv->prop.onground = pmove.onground;
				pv->prop.jump_held = pmove.jump_held;
				pv->prop.jump_msec = pmove.jump_msec;
				pv->prop.waterjumptime = pmove.waterjumptime;
				PMPlayer_Store(&pv->prop.pmsrc);	//FTESurf
				VectorCopy(pmove.gravitydir, pv->prop.gravitydir);
				VectorCopy(pmove.velocity, pv->prop.velocity);	//FTESurf Patch 269c
				VectorCopy(to.state->origin, pv->prop.origin);	//FTESurf Patch 335: for cl_prederror
				pv->prop.sequence = i;
				CL_PredictionDiagKeep(pv, i, to.state->pm_type, diag.sequence, diag.carry,
					diag.phasehit, diag.parts, diag.ticks);
				CL_PropRingKeep(seat, &pv->prop);	//FTESurf P2313
			}
		}

		if (simtime > to.time)
		{
			//extrapolate X extra seconds
			float msec;

			msec = ((simtime - to.time) * 1000);
			if (msec >= 1)
			{
				from = to;

				if (cl_pendingcmd[seat].msec && !cls.demoplayback)
					indcmd = cl_pendingcmd[seat], pt_extrap = 1;	//FTESurf Patch 269
				else
				{
					indcmd = *to.cmd;
					// P924: a preview of the next input must not overwrite the completed input's rings.
					indcmd.sequence = to.frame + 1;
					pt_extrap = 2;
				}
				pt_msec = msec;
				to.cmd = &indcmd;
				to.time = simtime;
				to.frame+=1;
				to.state = &framebuf[to.frame&1];

				if (cls.demoplayback)
				{
					extern cvar_t cl_demospeed;
					msec *= cl_demospeed.value;
				}

				to.cmd->msec = bound(0, msec, 250);

				if (from.frame == pv->prop.sequence && pv->prop.sequence)
				{	//overwrite non-networked state, to propagate it as required.
					if (!(cls.z_ext & Z_EXT_PF_ONGROUND))
						from.state->onground = pv->prop.onground;
					if (!(cls.z_ext & Z_EXT_PM_TYPE))
						from.state->jump_held = pv->prop.jump_held;
					from.state->jump_msec = pv->prop.jump_msec;
					from.state->waterjumptime = pv->prop.waterjumptime;
					from.state->pmsrc = pv->prop.pmsrc;	//FTESurf: duck/tick state
					if (!(cls.fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS))
						VectorCopy(pv->prop.gravitydir, from.state->gravitydir);
					//FTESurf Patch 1742 review 1: the replay ran no pass (every command acked), so this extrapolates
					//from the snapshot itself -- the same keep, or the camera alternates between kept and server states
					if (from.state != &framebuf[0] && from.state != &framebuf[1])
						from.state = CL_PredictKeep(pv, from.state, &keepstate);
				}
				else if (from.state != &framebuf[0] && from.state != &framebuf[1] && CL_PropRing(seat, from.frame))
					CL_PropApply(from.state, CL_PropRing(seat, from.frame));	//FTESurf P2313
				CL_PredictSourcePhase(seat, from.frame, from.state);
				PMPlayer_FollowServer(&from.state->pmsrc, from.state->szmins, from.state->szmaxs, pv->statsf[STAT_VIEWHEIGHT]);	//Patch 754
//				Con_DPrintf(" extrap %i: %f-%f (%g)\n", toframe, fromtime, simtime, simtime-fromtime);
				cl_pred_localchain = true;	//FTESurf Patch 335
				CL_PredictUsercmd (seat, trackent, from.state, to.state, to.cmd);
				cl_pred_localchain = false;
			}
		}
		pv->onground = pmove.onground;	//(CL_CatagorizePosition below asks again, 1 u down)
		cl_predground[seat] = pmove.onground;
		pv->pmovetype = to.state->pm_type;

		// The newest local prediction, not an earlier replay or another player's pmove.
		if (!pv->spectator && !cls.demoplayback && movevars.physicsmode == PHYSMODE_SOURCE && pv->pmovetype == PM_NORMAL)
		{
			if (pt_replays || pt_extrap)
			{
				pv->simrampcontact = to.state->pmsrc.rampcontact ? 1 : -1;
				pv->simtopspeed = PMMover_TopSpeed(to.state->pmsrc.movekeys);
			}
			else if (pv->prop.sequence && pv->prop.sequence == to.frame)
			{
				pv->simrampcontact = pv->prop.pmsrc.rampcontact ? 1 : -1;
				pv->simtopspeed = PMMover_TopSpeed(pv->prop.pmsrc.movekeys);
			}
		}

		//FTESurf Patch 132b: take the PREDICTED eye height rather than the stat.
		//pmove.viewheight is derived once per PM_PlayerMove and
		//was then thrown away here, so the eye only ever moved when a snapshot
		//arrived -- one server frame after the origin it belongs to.  Ducking in
		//mid-air raises the origin by 18 and drops the eye by 18 in the same tick
		//(the absolute eye position must not move at all), so a one-snapshot lag
		//between the two halves is a visible 18-unit pop.  Only the Source module
		//writes this field; every other physicsmode leaves the stat in charge.
		VectorClear(pv->portaloffset);
		if (movevars.physicsmode == PHYSMODE_SOURCE || movevars.physicsmode == PHYSMODE_AG)
		{
			pv->viewheight = pmove.viewheight;
			if (movevars.physicsmode == PHYSMODE_AG && pmove.pm_type == PM_NORMAL)
			{	//FTESurf Patch 1628: see the blend after CL_CalcCrouch
				ag_eye = pmove.origin[2] + pmove.viewheight;
				ag_eye_valid = true;
			}
			if (movevars.sourceversion >= 11 && pmove.pm_type == PM_NORMAL)
			{
				source_eye_raw = PMPlayer_PostureEye();
				source_eye_clipped = (pmove.viewheight < source_eye_raw);
				source_eye_limit = pmove.origin[2] + pmove.viewheight;
				source_eye_to = to.state->origin[2] + pmove.viewheight;
				source_eye_valid = true;
			}
			if (movevars.sourceversion >= 4)
			{
				VectorCopy(pmove.portaloffset, pv->portaloffset);
				pv->portalpmtype = pmove.pm_type;
				VectorAdd(pmove.player_mins, pmove.player_maxs, pv->portalcentre);
				VectorScale(pv->portalcentre, 0.5f, pv->portalcentre);
			}
		}
	}

	pmove.numphysent = oldphysent;

	if (to.time == from.time)
	{
		if (!nopred && movevars.physicsmode == PHYSMODE_SOURCE && movevars.sourceversion >= 4)
			VectorCopy(to.state->pmsrc.portaloffset, pv->portaloffset);
		VectorCopy (to.state->velocity, pv->simvel);
		VectorCopy (to.state->origin, pv->simorg);

		if (trackent && trackent != pv->playernum+1 && pv->cam_state == CAM_EYECAM)
			VectorCopy(to.state->viewangles, pv->simangles);
//Con_DPrintf("%f %f %f\n", fromtime, simtime, totime);
	}
	else
	{
		vec3_t move;
		vec3_t blendfromvel;	/*FTESurf Patch 269c -- see the essay below*/
		// now interpolate some fraction of the final frame
		f = (simtime - from.time) / (to.time - from.time);

		if (f < 0)
			f = 0;
		if (f > 1)
			f = 1;
		pt_f = f;	//FTESurf Patch 269
//Con_DPrintf("%i:%f %f %i:%f (%f)\n", fromframe, fromtime, simtime, toframe, totime, f);
		VectorSubtract(to.state->origin, from.state->origin, move);
		if (!nopred && movevars.physicsmode == PHYSMODE_SOURCE && movevars.sourceversion >= 4)
		{
			if (DotProduct(move, move) > 128*128)
				VectorCopy(to.state->pmsrc.portaloffset, pv->portaloffset);
			else
				VectorInterpolate(from.state->pmsrc.portaloffset, f, to.state->pmsrc.portaloffset, pv->portaloffset);
		}
		if (DotProduct(move, move) > 128*128)
		{
			// teleported, so don't lerp
			VectorCopy (to.state->velocity, pv->simvel);
			VectorCopy (to.state->origin, pv->simorg);
		}
		else
		{
			/*FTESurf Patch 269c: BLEND AGAINST A VELOCITY THAT EXISTS.

			  Patch 269 removed this blend outright and that was too big a
			  hammer.  The blend was never wrong; one of its two inputs was.

			  from.state is the last ACKED player state.  Its origin is
			  maintained.  Its VELOCITY, for your own player under
			  PEXT2_REPLACEMENTDELTAS, is not always -- the client predicts its
			  own velocity, so the server has no reason to keep sending it, and
			  the field can sit at whatever it last held.  Measured standing
			  still after a tap: frozen at 5.2500 for 380 consecutive frames
			  while the true velocity was 0, which blended to the reported
			  "speedometer sweeps 0..4 and never settles".

			  But measured during a JUMP the same field is correct -- 0 at the
			  takeoff tick, 289.993 at its end, which is exactly what happened
			  -- and the blend built the right answer from it.  So 269 threw
			  out a blend that was doing real work everywhere except the one
			  case that motivated removing it.

			  WHAT REMOVING IT COST, and it is not subtle.  simorg is still
			  blended; 269 left simvel unblended.  That makes the reported
			  position and the reported velocity two different instants, and
			  energy -- E = z + |v|^2/2g -- is the one readout that combines
			  them, so it inherits the gap:

			      E_error = -(1-f) * v_z * dt

			  Measured across a jump (logs/jit12.log, per command frame): with
			  269 the reported energy sweeps 3.6 units LOW at takeoff, through
			  0 at the apex, to 4.1 units HIGH on the way down -- a readout
			  that climbs about 4 units over a jump that conserves energy
			  exactly.  With the blend restored the same jump holds it to 0.02.
			  The user reported precisely that: "a jump starts at 57 and rises
			  to 60, Momentum holds 57".

			  THE FIX: keep the blend, and give it a from-velocity that is
			  real.  pv->prop already exists for exactly this class of problem
			  -- "values that are propagated from one frame to the next"
			  because they do not survive the network round trip -- and
			  onground, jump_held, jump_msec, waterjumptime, pmsrc and
			  gravitydir are already carried through it under the same
			  from.frame == prop.sequence guard used here.  Velocity belongs in
			  that set for the local player, and adding it needs no new
			  bookkeeping.

			  This does NOT touch the mover.  prop.velocity is read only to
			  build the reported value; from.state is left exactly as the
			  network delivered it, so CL_PredictUsercmd still seeds from the
			  server's own state and no movement outcome or run time can move.
			  (Patch 1742: from the prediction instead when the two agree within
			  cl_predict_keep_origin/_velocity; the server's own runs never read it.)*/
			if (!nopred && pv->prop.sequence && from.frame == pv->prop.sequence &&
				cl_predict_velblend.ival >= 2)
				VectorCopy(pv->prop.velocity, blendfromvel);
			else
				VectorCopy(from.state->velocity, blendfromvel);

			source_eye_f = f;	//P1301
			for (i=0 ; i<3 ; i++)
			{
				pv->simorg[i] = (1-f)*from.state->origin[i]   + f*to.state->origin[i];
				pv->simvel[i] = (1-f)*blendfromvel[i]         + f*to.state->velocity[i];

				if (trackent && trackent != pv->playernum+1 && pv->cam_state == CAM_EYECAM)
				{
					pv->simangles[i] = LerpAngles360(from.state->viewangles[i], to.state->viewangles[i], f);// * (360.0/65535);
//					pv->viewangles[i] = LerpAngles16(fromstate->command.angles[i], tostate->command.angles[i], f) * (360.0/65535);
				}
				else if (lerpangles)
					pv->simangles[i] = LerpAngles16(from.cmd->angles[i], to.cmd->angles[i], f) * (360.0/65535);
			}

			/*FTESurf Patch 269, SUPERSEDED BY 269c ABOVE and kept only as
			  cl_predict_velblend 0, because it is still the cleanest way to
			  demonstrate what the blend is for: at 0 the speed readout is
			  correct and the ENERGY readout climbs 4 units over a jump.  The
			  original reasoning follows, and the part of it that is wrong is
			  the claim that nothing downstream cares -- energy does.

			  ORIGINAL NOTE (269): DO NOT BLEND VELOCITY WHILE PREDICTING.

			  The origin blend above is right and stays: position must be
			  continuous across a rendered frame, and both endpoints are real
			  positions.  Velocity is a different quantity with a different
			  provenance, and blending it here mixes two clocks:

			    to.state   is the PREDICTED state, freshly simulated this frame
			               and correct by construction;
			    from.state is the last ACKED state, taken from the network
			               snapshot -- and under PEXT2_REPLACEMENTDELTAS the
			               velocity field of your OWN player is not maintained
			               there at all.  Nothing needs it: the client predicts
			               its own velocity, so the server has no reason to keep
			               sending it, and the client's copy simply stops being
			               updated.  It freezes at whatever you were last moving
			               at and stays there indefinitely.

			  Measured (logs/jit05.log, 400 rendered frames at ~19 frames per
			  command, one second after a key release, standing still):

			      fromvel frozen at 5.2500 on 380 of 400 frames -- one value,
			      never changing;  tovel 0.0000 on all 400;  fromorg == toorg
			      on all 380, so the player provably did not move;
			      f ramping 0.087, 0.135, 0.178, 0.221 ... per rendered frame.

			  simvel = (1-f)*5.25 therefore swept 0..4.958 forever, which is the
			  reported "speedometer flickers 0-4 and never settles".  It scales
			  with framerate because f is recomputed per RENDERED frame: at 60fps
			  you sample the ramp once per command and it looks steady, at 1300
			  you sample it twenty times and see the whole sweep.  It needs a
			  prior tap because until you move once the stale field is still 0 --
			  the same run's untouched control was 0 nonzero in 400 frames.

			  Every consumer of simvel wants the player's actual velocity: the
			  CSQC pmove_vel the HUD reads (pr_csqc.c), the engine speedometer
			  (sbar.c), audio doppler (r_surf.c) and view bob/roll/kick (view.c).
			  None of them wants a sub-command interpolation, and none of them
			  feeds back into the mover -- pmove runs off to.state, not off
			  simvel -- so this cannot change a movement outcome or a run time.

			  Scoped to the predicting case on purpose.  When nopred is set we
			  are interpolating somebody else's player between two genuine
			  snapshots, both real network values at known times, and blending
			  their velocity is meaningful; that path is left exactly as it was.

			  The to.time == from.time branch above already took to.state's
			  velocity wholesale, so this also makes the two branches agree
			  rather than having the answer depend on which one a frame took.*/
			if (!nopred && cl_predict_velblend.ival == 0)
				VectorCopy(to.state->velocity, pv->simvel);
		}
	}
	if (pt_replays && !pt_extrap && cl_pred_diag_parts && pt_f >= 0 && diag.sequence > 0 &&
		trackent == pv->playernum+1 && !pv->spectator && !cls.demoplayback)
	{
		pred_diag_view_t *v = &pred_view[seat];
		v->server = cl.servercount;
		v->player = pv->playernum;
		v->seed = diag.sequence;
		v->to = to.frame;
		v->fromtime = from.time;
		v->totime = to.time;
		v->frac = pt_f;
		VectorCopy(pv->simorg, v->simorg);
	}
	/*FTESurf Patch 269: the dump.  Everything above is final by here -- simorg
	  and simvel are what CSQC will be handed as pmove_org/pmove_vel.*/
	if (cl_predtrace.ival != 0 && seat == 0)
	{
		/*Patch 269b: a NEGATIVE count records the same frames but prints a
		  six-line verdict instead of thousands of rows.  This exists because
		  the machine that reproduces the defect is the user's, not mine -- my
		  capture instance tops out near 1300fps and the report is about 12000 --
		  so the measurement has to be something a person can run in their own
		  session and read without an analyser.  Same recording path, same
		  window, only the presentation differs.*/
		int want = cl_predtrace.ival;
		if (want < 0)
			want = -want;
		want = min(want, PT_MAX);
		if (pt_count < want)
		{	//record only -- no console traffic inside the measured window.
			int n = pt_count++;
			pt_rec = n;
			if (!n)
				pt_time0 = realtime;	//so the verdict can state a real framerate

			pt_recs[n].seq = cl.movesequence;
			pt_recs[n].replays = pt_replays;
			pt_recs[n].extrap = pt_extrap;
			pt_recs[n].msec = pt_msec;
			pt_recs[n].f = pt_f;
			/* P1138: nopred has real states but no replay command. */
			pt_recs[n].cmdf = to.cmd ? to.cmd->forwardmove : 0;
			pt_recs[n].cmds = to.cmd ? to.cmd->sidemove : 0;
			pt_recs[n].cmdu = to.cmd ? to.cmd->upmove : 0;
			pt_recs[n].btn = to.cmd ? to.cmd->buttons : 0;
			pt_recs[n].cmdmsec = to.cmd ? to.cmd->msec : 0;
			VectorCopy(from.state->velocity, pt_recs[n].fromvel);
			VectorCopy(to.state->velocity, pt_recs[n].tovel);
			VectorCopy(pv->simvel, pt_recs[n].simvel);
			VectorCopy(from.state->origin, pt_recs[n].fromorg);
			VectorCopy(to.state->origin, pt_recs[n].toorg);
			VectorCopy(pv->simorg, pt_recs[n].simorg);
			pt_recs[n].nopred = nopred;
			pt_recs[n].viewheight = pv->viewheight;
			pt_recs[n].crouch = pv->crouch;
		}
		else
		{	//window closed: dump it all at once, then disarm.
			int n;
			/*Patch 269b: ONE line per record, not five.  The five-line form took
			  100 seconds to write 4096 records -- about 5ms per Con_Printf once
			  the console and the log file are both in the path -- which ran off
			  the end of the script's waits and killed the rest of the capture.
			  The dump is outside the measured window so its cost cannot corrupt
			  a measurement, but it can still destroy the RUN, which is the same
			  problem wearing a different hat.  Field order is fixed and named in
			  the header line so the analyser does not have to guess.*/
			if (cl_predtrace.ival < 0)
			{	/*Patch 269b: the verdict, not the evidence.*/
				int	nz = 0, np = 0, ex = 0, ncmd = 0, lastseq = -999999;
				double	elapsed;
				float	svmax = 0, fvmax = 0, tvmax = 0, ospread = 0;
				float	oxmin=0,oxmax=0,oymin=0,oymax=0,ozmin=0,ozmax=0;
				for (n = 0; n < pt_count; n++)
				{
					float sh = sqrt(pt_recs[n].simvel[0]*pt_recs[n].simvel[0] + pt_recs[n].simvel[1]*pt_recs[n].simvel[1]);
					float fh = sqrt(pt_recs[n].fromvel[0]*pt_recs[n].fromvel[0] + pt_recs[n].fromvel[1]*pt_recs[n].fromvel[1]);
					float th = sqrt(pt_recs[n].tovel[0]*pt_recs[n].tovel[0] + pt_recs[n].tovel[1]*pt_recs[n].tovel[1]);
					if (sh > 0.0001)	nz++;
					if (sh > svmax)		svmax = sh;
					if (fh > fvmax)		fvmax = fh;
					if (th > tvmax)		tvmax = th;
					if (pt_recs[n].nopred)	np++;
					if (pt_recs[n].extrap)	ex++;
					if (pt_recs[n].seq != lastseq)
					{	//new command frame: close the previous one's spread
						if (n)
						{
							if (oxmax-oxmin > ospread) ospread = oxmax-oxmin;
							if (oymax-oymin > ospread) ospread = oymax-oymin;
							if (ozmax-ozmin > ospread) ospread = ozmax-ozmin;
						}
						oxmin=oxmax=pt_recs[n].simorg[0];
						oymin=oymax=pt_recs[n].simorg[1];
						ozmin=ozmax=pt_recs[n].simorg[2];
						lastseq = pt_recs[n].seq;
						ncmd++;
					}
					if (pt_recs[n].simorg[0]<oxmin) oxmin=pt_recs[n].simorg[0];
					if (pt_recs[n].simorg[0]>oxmax) oxmax=pt_recs[n].simorg[0];
					if (pt_recs[n].simorg[1]<oymin) oymin=pt_recs[n].simorg[1];
					if (pt_recs[n].simorg[1]>oymax) oymax=pt_recs[n].simorg[1];
					if (pt_recs[n].simorg[2]<ozmin) ozmin=pt_recs[n].simorg[2];
					if (pt_recs[n].simorg[2]>ozmax) ozmax=pt_recs[n].simorg[2];
				}
				if (oxmax-oxmin > ospread) ospread = oxmax-oxmin;
				if (oymax-oymin > ospread) ospread = oymax-oymin;
				if (ozmax-ozmin > ospread) ospread = ozmax-ozmin;

				elapsed = realtime - pt_time0;
				Con_Printf("^5---- cl_predtrace verdict ----\n");
				Con_Printf("%i frames over %i command frames = ^3%.1f rendered frames per command^7, ^3%.0f fps^7 measured\n",
						pt_count, ncmd, ncmd?(float)pt_count/ncmd:0,
						(elapsed > 0)?pt_count/elapsed:0);
				Con_Printf("velocity blend: cl_predict_velblend %i   nopred frames %i   extrapolated frames %i\n",
						cl_predict_velblend.ival, np, ex);
				Con_Printf("reported speed nonzero on ^3%i of %i^7 frames, max ^3%.4f^7\n", nz, pt_count, svmax);
				Con_Printf("  (acked/from %.4f   predicted/to %.4f)\n", fvmax, tvmax);
				Con_Printf("position moved at most %.4f units within a single command frame\n", ospread);
				if (!nz && ospread < 0.05)
					Con_Printf("^2VERDICT: clean. The engine is not producing a flicker in this window.^7\n");
				else if (nz)
					Con_Printf("^1VERDICT: the engine IS producing it -- reported speed is moving while you stand still.^7\n");
				else
					Con_Printf("^3VERDICT: speed is clean but POSITION is moving within a command frame.^7\n");
			}
			else
			{
			Con_Printf("^5cl_predtrace: %i rendered frames\n", pt_count);
			Con_Printf("^5ptcols: seq f nopred replays extrap cmdmsec btn cmdf cmds simvel3 fromvel3 tovel3 simorg3 vh crouch vhr crouchr\n");
			for (n = 0; n < pt_count; n++)
			{
				Con_Printf("ptr %i %.4f %i %i %i %i %i %.2f %.2f "
						"%.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f "
						"%.3f %.3f %.3f %.3f %.3f %.3f %.3f\n",
						pt_recs[n].seq, pt_recs[n].f, pt_recs[n].nopred,
						pt_recs[n].replays, pt_recs[n].extrap,
						pt_recs[n].cmdmsec, pt_recs[n].btn,
						pt_recs[n].cmdf, pt_recs[n].cmds,
						pt_recs[n].simvel[0], pt_recs[n].simvel[1], pt_recs[n].simvel[2],
						pt_recs[n].fromvel[0], pt_recs[n].fromvel[1], pt_recs[n].fromvel[2],
						pt_recs[n].tovel[0], pt_recs[n].tovel[1], pt_recs[n].tovel[2],
						pt_recs[n].simorg[0], pt_recs[n].simorg[1], pt_recs[n].simorg[2],
						pt_recs[n].viewheight, pt_recs[n].crouch, pt_recs[n].vhr, pt_recs[n].crouchr);
			}
			}
			pt_count = 0;
			Cvar_SetValue(&cl_predtrace, 0);
		}
	}
	else
		pt_count = 0;

	if (cls.protocol == CP_NETQUAKE && nopred)
	{
		pv->onground = to.state->onground;
		if (to.state->flags & PF_INWATER)
		{
			pmove.watertype = FTECONTENTS_WATER;	//don't really know.
			pmove.waterlevel = 3;	//pick one at random.
		}
		else
		{
			pmove.watertype = FTECONTENTS_EMPTY;
			pmove.waterlevel = 0;
		}
	}
	else
		CL_CatagorizePosition(pv, to.state->origin);

	CL_CalcCrouch (pv);
	/* FTESurf Patch 1628: AG/HL1's duck ends by dropping the origin 18 and raising the eye offset 18 in one tick. The
	   drawn feet are lerped across that tick but the offset was the newest, so the eye popped up to 18 high for one
	   command (15 ms). Lerp the world eye between the two kept ticks instead, as P1301 does for Source's roof limit. */
	if (ag_eye_valid && source_eye_f >= 0)
	{
		srceye_t *e = &srceye[seat][from.frame & (SRCEYE_RING-1)];
		vec3_t moved;
		VectorSubtract(e->feet, from.state->origin, moved);
		if (e->frame == from.frame && e->servercount == cl.servercount && DotProduct(moved, moved) < 1)
			pv->viewheight = e->eye + (ag_eye - e->eye) * source_eye_f - pv->simorg[2];
	}
	/* P917: the roof limit belongs to world space, not the last mover tick.
	   Feet/stair interpolation must not turn it into a per-frame eye sawtooth.
	   Do this after the legacy categorizer, which overwrites pmove.origin.
	   P1301: when the feet were lerped and either tick clipped, lerp the limit too,
	   from the from-tick's kept world eye to the to-tick's. An unclipped end only bounds the
	   limit from below, so it carries a step-down's positive crouch. */
	if (source_eye_valid)
	{
		srceye_t *e = &srceye[seat][from.frame & (SRCEYE_RING-1)];
		vec3_t moved;
		qboolean kept;
		VectorSubtract(e->feet, from.state->origin, moved);
		kept = source_eye_f >= 0 && e->frame == from.frame && e->servercount == cl.servercount &&
			DotProduct(moved, moved) < 1;
		if (kept && (e->clipped || source_eye_clipped))
		{
			float up = max(0, pv->crouch);
			float fromeye = e->clipped ? e->eye : e->eye + up;
			float toeye = source_eye_clipped ? source_eye_limit : source_eye_limit + up;
			pv->viewheight = PMPlayer_DrawnEye(e->raw + (source_eye_raw - e->raw) * source_eye_f,	//P1686: the raw cap lerps too
				fromeye + (toeye - fromeye) * source_eye_f, pv->simorg[2] + pv->crouch);
		}
		else if (kept)	//P1686: unclipped too, or the 0.4 s duck slide steps once a tick (3 frames at 300 fps, 100 Hz)
			pv->viewheight = e->eye + (source_eye_to - e->eye) * source_eye_f - pv->simorg[2];
		else if (source_eye_clipped)
			pv->viewheight = PMPlayer_DrawnEye(source_eye_raw, source_eye_limit,
				pv->simorg[2] + pv->crouch);
	}
	if (pt_rec >= 0)
	{
		pt_recs[pt_rec].vhr = pv->viewheight;
		pt_recs[pt_rec].crouchr = pv->crouch;
	}
	pv->waterlevel = pmove.waterlevel;
	if (!DotProduct(pmove.gravitydir,pmove.gravitydir))
		VectorSet(pmove.gravitydir, 0, 0, -1);
	else
		VectorCopy(pmove.gravitydir, pv->gravitydir);

	/* P1138: entry must see this frame's final classic stair correction. */
	CL_UpdateSourcePracticeView(seat, pv, nopred);

	CL_UpdateRotatingBrushView(pv, nopred, rotatingerror);

	if (cl.intermissionmode != IM_NONE && le)
	{
		VectorCopy(le->angles, pv->simangles);
		VectorCopy(pv->simangles, pv->viewangles);
	}
	else if (le && pv->cam_state == CAM_FREECAM)
	{
		//keep the entity tracking the prediction position, so mirrors don't go all weird
		VectorMA(pv->simorg, -pv->crouch, pv->gravitydir, le->origin);
#ifdef QUAKESTATS
		if (pv->stats[STAT_HEALTH] > 0)
#endif
		{
			VectorScale(pv->simangles, 1, le->angles);
			if (pv->pmovetype != PM_6DOF)
				le->angles[0] *= 0.333;
			le->angles[0] *= r_meshpitch.value;
			le->angles[2] *= r_meshroll.value;
		}
	}

	if (cam_nowlocked)
		Cam_NowLocked(pv);
	if (pv->cam_state == CAM_WALLCAM)
	{
		vec3_t dir;

		VectorSubtract(pv->simorg, pv->cam_desired_position, dir);
		VectorAngles(dir, NULL, pv->simangles, false);
		VectorCopy(pv->simangles, pv->viewangles);
		pv->viewangles[0] = anglemod(pv->viewangles[0]);
		if (pv->viewangles[0] > 180)
			pv->viewangles[0] -= 360;
		VectorCopy(pv->cam_desired_position, pv->simorg);
		VectorClear(pv->simvel);
	}
	if (cam_nowlocked)
	{
		//invalidate the roll, so we don't spin when switching povs
		pv->rollangle = V_CalcRoll(pv->simangles, pv->simvel);
		pv->vm.oldmodel = NULL;	//invalidate the viewmodel, so the lerps get reset
	}
}

void CL_PredictMove (void)
{
	int i;
	qboolean capture = CL_NetCapture_Active();
	double start = capture ? Sys_DoubleTime() : 0;

	// Set up prediction for other players
	CL_SetUpPlayerPrediction(false);

	// do client side motion prediction
	for (i = 0; i < cl.splitclients; i++)
		CL_PredictMovePNum(i);

	// Set up prediction for other players
	CL_SetUpPlayerPrediction(true);
	if (capture)
		CL_NetCapture_Prediction(start, Sys_DoubleTime() - start);

	VALGRIND_MAKE_MEM_UNDEFINED(&pmove.onground, sizeof(pmove.onground));
}


//FTESurf Patch 1195: keep the newest PRING_KEEP files in data/prederr/, by mtime (a server can pick names).
typedef struct { char name[MAX_QPATH]; time_t mtime; } pfile_t;
struct pprune_s { pfile_t f[1024]; int n; };
static int QDECL CL_PredErrPruneAdd(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath)
{
	struct pprune_s *p = parm;
	if (p->n < (int)countof(p->f))
	{
		Q_strncpyz(p->f[p->n].name, fname, sizeof(p->f[0].name));
		p->f[p->n].mtime = mtime;
		p->n++;
	}
	return true;
}
static int QDECL CL_PredErrPruneCmp(const void *a, const void *b)
{
	time_t x = ((const pfile_t *)a)->mtime, y = ((const pfile_t *)b)->mtime;
	return (x > y) - (x < y);
}
static void CL_PredErrPrune(void)
{
	struct pprune_s *p = Z_Malloc(sizeof(*p));
	int i;
	COM_EnumerateFiles("data/prederr/*.txt", CL_PredErrPruneAdd, p);
	if (p->n > PRING_KEEP)
	{
		qsort(p->f, p->n, sizeof(p->f[0]), CL_PredErrPruneCmp);
		for (i = 0; i < p->n - PRING_KEEP; i++)
			FS_Remove(p->f[i].name, FS_GAMEONLY);
	}
	Z_Free(p);
}

//FTESurf Patch 1195: the ring, oldest first.  Only a plain name, only under data/prederr/.
static void CL_PredErrDump_f(void)
{
	const char *name = Cmd_Argv(1);
	int seat = (Cmd_Argc() > 2) ? atoi(Cmd_Argv(2)) : 0;
	size_t len = strlen(name), i;
	char path[MAX_QPATH];
	vfsfile_t *f;
	int n, k;

	if (len < 5 || len > 64 || strcmp(name + len - 4, ".txt") || name[0] == '.' || strstr(name, ".."))
	{
		Con_Printf("prederr_dump <name>.txt [seat]: a plain name, written to data/prederr/\n");
		return;
	}
	for (i = 0; i < len; i++)
	{
		char c = name[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
		{
			Con_Printf("prederr_dump: letters, digits, _ - . only\n");
			return;
		}
	}
	if (pring_dumps >= PRING_DUMPS)
	{
		Con_Printf("prederr_dump: %i dumps this session; restart to write more\n", PRING_DUMPS);
		return;
	}
	if (seat < 0 || seat >= MAX_SPLITS)
		seat = 0;
	Q_snprintfz(path, sizeof(path), "data/prederr/%s", name);
	FS_CreatePath(path, FS_GAMEONLY);
	f = FS_OpenVFS(path, "wb", FS_GAMEONLY);
	if (!f)
	{
		Con_Printf("prederr_dump: cannot write %s\n", path);
		return;
	}
	pring_dumps++;
	n = pring_n[seat];
	VFS_PRINTF(f, "FTESURF-PREDRING 2\n# engine %s\n# command_identity ack-seat-tag-v1\n# rows %i seat %i now %.4f\n"
		"# t seq porg(3) sorg(3) pvel(3) svel(3) pground sground pmtype msec pitch yaw roll fwd side up buttons cmdvalid predvalid predpm seedseq seedcarry phasehit parts ticks\n",
		version_string(), n, seat, realtime);
	VFS_PRINTF(f, "# predict_keep %i origin %g velocity %g\n", cl_predict_keep.ival, cl_predict_keep_origin.value, cl_predict_keep_velocity.value);	//FTESurf Patch 1742 review 1
	for (k = 0; k < n; k++)
	{
		const pring_t *r = &pring[seat][(pring_head[seat] - n + k + 2 * PRING_MAX) % PRING_MAX];
		VFS_PRINTF(f, "%.4f %i %.2f %.2f %.2f %.2f %.2f %.2f %.1f %.1f %.1f %.1f %.1f %.1f %i %i %i %.2f %.3f %.3f %.3f %i %i %i %u %i %i %i %i %.9g %i %i %i\n",
			r->t, r->seq, r->porg[0], r->porg[1], r->porg[2], r->sorg[0], r->sorg[1], r->sorg[2],
			r->pvel[0], r->pvel[1], r->pvel[2], r->svel[0], r->svel[1], r->svel[2],
			r->pground, r->sground, r->pmtype, r->msec,
			SHORT2ANGLE(r->ang[0]), SHORT2ANGLE(r->ang[1]), SHORT2ANGLE(r->ang[2]),
			r->fm, r->sm, r->um, r->buttons, r->cmdvalid, r->predvalid, r->predpm,
			r->seedseq, r->seedcarry, r->phasehit, r->parts, r->ticks);
	}
	// # 1 ack snapshot mask oldseed to fraction distance. -1 unknown; mask 1 XY, 2 Z, 4 delta, 8 reset.
	// Only the latest large comparisons still in the ordinary ring; no change to v2 rows or count.
	if (n)
	{
		int oldest = pring[seat][(pring_head[seat] - n + PRING_MAX) % PRING_MAX].seq;
		for (k = 0; k < PRED_DETAIL_MAX; k++)
		{
			const pred_detail_t *d = &pred_detail[seat][(pred_detail_head[seat] + k) % PRED_DETAIL_MAX];
			if (d->ack && d->ack >= oldest)
				VFS_PRINTF(f, "# 1 %i %i %i %i %i %.6f %.3f\n", d->ack, d->snapshot, d->mask,
					d->oldseed, d->to, d->frac, d->distance);
		}
	}
	VFS_CLOSE(f);
	FS_FlushFSHashWritten(path);	//as COM_WriteFile: else QC's fopen cannot see the new file (P1195 arm 1)
	Con_Printf("prederr_dump: %i rows to %s\n", n, path);
	CL_PredErrPrune();
}

/*
==============
CL_InitPrediction
==============
*/
void CL_InitPrediction (void)
{
	extern char cl_predictiongroup[];
	Cvar_Register (&cl_prederror_count,	cl_predictiongroup);	//FTESurf Patch 1195
	Cvar_Register (&cl_prederror_last,	cl_predictiongroup);	//FTESurf Patch 1195
	Cmd_AddCommandD ("prederr_dump", CL_PredErrDump_f, "Save the last few seconds of prediction comparisons to a file in data/prederr.");
	Cvar_Register (&cl_pushlatency, cl_predictiongroup);
	Cvar_Register (&cl_nopred,	cl_predictiongroup);
	Cvar_Register (&cl_source_practice_lerp, cl_predictiongroup);
	Cvar_Register (&cl_predtrace,	cl_predictiongroup);	//FTESurf Patch 269
	Cvar_Register (&cl_predict_velblend,	cl_predictiongroup);	//FTESurf Patch 269
	Cvar_Register (&cl_predict_freshtype,	cl_predictiongroup);	//FTESurf Patch 243
	Cvar_Register (&cl_predict_qchook,	cl_predictiongroup);	//FTESurf Patch 335
	Cvar_Register (&cl_predict_memo,	cl_predictiongroup);	//FTESurf Patch 1720
	Cvar_Register (&cl_predict_memo_assoc, cl_predictiongroup);
	Cvar_Register (&cl_predict_memo_telemetry, cl_predictiongroup);
	Cvar_Register (&cl_predict_memo_world, cl_predictiongroup);
	Cvar_Register (&cl_predict_doorlist, cl_predictiongroup);
	Cvar_Register (&cl_predict_keep,	cl_predictiongroup);	//FTESurf Patch 1742
	Cvar_Register (&cl_predict_keep_origin,	cl_predictiongroup);
	Cvar_Register (&cl_predict_keep_velocity,	cl_predictiongroup);
	Cmd_AddCommandD ("cl_predict_memostats", CL_PredictMemoStats_f, "Debug: show prediction reuse counts since the last call, then reset them.");
	Cvar_Register (&cl_predict_listen,	cl_predictiongroup);	//FTESurf Patch 862
	Cvar_Register (&cl_predict_listenops,	cl_predictiongroup);	//FTESurf Patch 1588
	Cvar_Register (&cl_pred_mover_view, cl_predictiongroup);
	Cvar_Register (&cl_prederror,	cl_predictiongroup);	//FTESurf Patch 335
	Cvar_Register (&cl_predict_angleexact,	cl_predictiongroup);	//FTESurf Patch 396
	Cvar_Register (&cl_predict_angledebug,	cl_predictiongroup);	//FTESurf Patch 396
	Cvar_Register (&cl_predict_extrapolate,	cl_predictiongroup);
	Cvar_Register (&cl_predict_timenudge,	cl_predictiongroup);
	Cvar_Register (&cl_lerp_smooth,	cl_predictiongroup);

	Cvar_Register (&cl_lerp_driftbias,	cl_predictiongroup);
	Cvar_Register (&cl_lerp_driftfrac,	cl_predictiongroup);
}
