/* P1061: VM-only TAS movement checkpoints. No input, file or human-proof import.
 * The QC ring owns selection/recording cuts; this bounded native ring preserves
 * Source carry/jump/duck state that ordinary save policy deliberately resets.
 * World, counters, command freshness and assistance are never rolled back. */
#define SV_TAS_BUTTONS_MAX PMKEYS_PACKED_MAX
#include "sv_tas_input.h"
#include "sv_tas_strafe.h"
#include "sv_tas_control.h"
#define TAS_REWIND_SLOTS 4000
#define TAS_REWIND_LIMIT 16000000u
#define TAS_REWIND_FLAGS (FL_ONGROUND | FL_WATERJUMP | FL_JUMPRELEASED)

typedef struct
{
	unsigned int token, pmepoch;
	pmsourcestate_t source;
	qboolean jumpheld;
	vec3_t origin, oldorigin, velocity, angles, viewangles, mins, maxs, viewofs, gravitydir, basevelocity;
	float teleporttime, gravity, entgravity, waterlevel, watertype;
	sv_bankgravity_source_t gravitybank_property, gravitybank_cached;
	float forceduck, momlimit, momcool, momslide, drop;
	int flags, pmflags;
	sv_tas_input_t input; // immutable availability; not a historical live-counter key
	sv_tas_input_t planinput;
	float planamount, pitchfollow;
	unsigned short planyaw;
	int planmode;
} tas_rewind_state_t;

typedef struct
{
	int userid, spawncount;
	sv_tas_input_t lastinput, lastplaninput;
	double lastmove;
	float lastplanamount, lastpitchfollow;
	int lastplanmode;
	sv_tas_tape_t tape;
	sv_tas_input_t planinput;
	unsigned int planepoch;
	unsigned short planyaw;
	float planamount;
	int planmode, planair, planpostpending; // live0/manual1/left2/right3/guide4/hold5
	tas_rewind_state_t state[TAS_REWIND_SLOTS];
} tas_rewind_pool_t;

static tas_rewind_pool_t *tas_rewind_pool[MAX_CLIENTS];
// One local live-play base, not a4000-state TAS allocation for every human.
static struct
{
	int userid, spawncount;
	tas_rewind_state_t state;
} tas_play_base[MAX_CLIENTS];
static unsigned int tas_rewind_token;
static sv_tas_clock_t tas_clock_context[MAX_CLIENTS];

static float SV_TASCurrentTick(void)
{
	extern cvar_t pm_ticrate;
	return pm_ticrate.value > 0 ? pm_ticrate.value : SV_TAS_TICK;
}

static int SV_TASClockForClient(client_t *cl, int *changed)
{
	extern cvar_t pm_physicsmode;
	int index = cl - svs.clients, supported;
	if (index < 0 || index >= sv.allocated_client_slots || index >= MAX_CLIENTS) return 0;
	supported = SV_TASClockContextSupported(&tas_clock_context[index],cl->userid,svs.spawncount,
		pm_physicsmode.ival == PHYSMODE_SOURCE,SV_TASCurrentTick(),
		sv.gamespeed,cl->pmsrc.msec_carry);
	if (changed) *changed = tas_clock_context[index].blocked;
	return supported;
}

void SV_TASRewindClear(void)
{
	unsigned int i;
	memset(tas_clock_context,0,sizeof(tas_clock_context));
	memset(tas_play_base,0,sizeof(tas_play_base));
	for (i = 0; i < countof(tas_rewind_pool); ++i)
	{
		if (tas_rewind_pool[i]) Z_Free(tas_rewind_pool[i]);
		tas_rewind_pool[i] = NULL;
	}
	tas_rewind_token = 0; // all QC handles expire at this progs/map boundary too
}

static eval_t *SV_TASRewindField(edict_t *e, const char *name, etype_t type)
{
	return svprogfuncs->GetEdictFieldValue(svprogfuncs, e, name, type, NULL);
}

static client_t *SV_TASMovementClient(edict_t *e, qboolean assisted)
{
	eval_t *f;
	int slot;
	if (svs.gametype != GT_PROGS || !svprogfuncs || !e || e != sv_player ||
		sv.state != ss_active || !host_client) return NULL;
	slot = e->entnum - 1;
	if (slot < 0 || slot >= sv.allocated_client_slots || slot >= MAX_CLIENTS ||
		host_client != &svs.clients[slot] || host_client->edict != e ||
		host_client->state != cs_spawned || host_client->userid <= 0 || host_client->spectator ||
		!SV_TASRewindCount(host_client->movetickcount) ||
		host_client->protocol != SCP_QUAKEWORLD ||
		(host_client->fteprotocolextensions2 & PEXT2_VRINPUTS) || sv_nqplayerphysics.ival ||
		PR_FindFunction(svprogfuncs, "SV_RunClientCommand", PR_ANY) ||
		!(e->v->health > 0) ||
		!SV_TASClockForClient(host_client,NULL)) return NULL;
	if (assisted)
	{
		f = SV_TASRewindField(e, "run_tas_mode", ev_float);
		if (!f || f->_float != 1) return NULL;
		f = SV_TASRewindField(e, "run_tas_used", ev_float);
		if (!f || f->_float != 1) return NULL;
	}
	return host_client;
}

static client_t *SV_TASRewindClient(edict_t *e)
{
	return SV_TASMovementClient(e, true);
}

static void SV_TASTapePublish(edict_t *e, const tas_rewind_pool_t *p);
static void SV_TASTapeStop(edict_t *e, tas_rewind_pool_t *pool, enum sv_tas_tape_state reason);
static void SV_TASInputCancel(edict_t *e);

static tas_rewind_pool_t *SV_TASPool(client_t *cl, qboolean create)
{
	int index = cl - svs.clients;
	tas_rewind_pool_t *p;
	if (index < 0 || index >= sv.allocated_client_slots || index >= MAX_CLIENTS) return NULL;
	p = tas_rewind_pool[index];
	if (!p && create)
	{
		tas_rewind_pool[index] = p = Z_Malloc(sizeof(*p));
		memset(p, 0, sizeof(*p));
	}
	if (!p) return NULL;
	if (p->userid != cl->userid || p->spawncount != svs.spawncount)
	{
		if (!create) return NULL;
		memset(p, 0, sizeof(*p));
		p->planamount = 1;
		p->userid = cl->userid; p->spawncount = svs.spawncount;
	}
	return p;
}

float SV_TASRewind(edict_t *e, unsigned int slot, unsigned int token, unsigned int op)
{
	client_t *cl;
	tas_rewind_pool_t *pool;
	tas_rewind_state_t *s;
	eval_t *f;
	int index;
	if (slot > TAS_REWIND_SLOTS || op > 3) return 0;
	if ((op == 3 && slot != TAS_REWIND_SLOTS) || (op == 0 && slot == TAS_REWIND_SLOTS)) return 0;
	cl = op == 3 ? SV_TASMovementClient(e, false) : SV_TASRewindClient(e);
	if (!cl) return 0;
	// NET_IsLoopBackAddress means an in-process listen socket, not127.0.0.1/::1.
	if (op == 3 && NET_ClassifyAddress(&cl->netchan.remote_address, NULL) > ASCOPE_HOST) return 0;
	index = e->entnum - 1;
	pool = tas_rewind_pool[index];
	if (pool && (pool->userid != cl->userid || pool->spawncount != svs.spawncount)) pool = NULL;
	if (op == 0 || op == 3)
	{
		// Carriers are world state. Capture only a normal private walk body.
		if (e->v->movetype != MOVETYPE_WALK ||
			(((int)e->v->flags & FL_ONGROUND) && e->v->groundentity) ||
			tas_rewind_token >= TAS_REWIND_LIMIT) return 0;
		if (op == 0)
		{
			pool = SV_TASPool(cl, true);
			if (!pool) return 0;
			s = &pool->state[slot];
		}
		else
		{
			tas_play_base[index].userid = cl->userid;
			tas_play_base[index].spawncount = svs.spawncount;
			s = &tas_play_base[index].state;
		}
		memset(s, 0, sizeof(*s));
		s->token = ++tas_rewind_token;
		s->pmepoch = cl->pmepoch;
		s->source = cl->pmsrc;
		s->jumpheld = cl->jump_held;
		s->planyaw = SV_TASPlanAngleWord(e->v->v_angle[YAW]);
		if (op == 3)
		{
			// Recorded live movement, not an authored recipe or human-proof grant.
			s->planamount = 1;
		}
		else if (pool->lastinput.valid && pool->lastmove == cl->movetickcount)
		{
			s->input = pool->lastinput;
			s->planinput = pool->lastplaninput;
			s->planmode = pool->lastplanmode;
			s->planamount = pool->lastplanamount;
			s->pitchfollow = pool->lastpitchfollow;
		}
		else
		{
			s->planinput = pool->planinput; s->planmode = pool->planmode;
			s->planamount = pool->planamount;
			f = SV_TASRewindField(e,"run_tas_pitchfollow",ev_float);
			s->pitchfollow = f ? f->_float : 0;
		}
		VectorCopy(e->v->origin, s->origin); VectorCopy(e->v->oldorigin, s->oldorigin);
		VectorCopy(e->v->velocity, s->velocity); VectorCopy(e->v->angles, s->angles);
		VectorCopy(e->v->v_angle, s->viewangles); VectorCopy(e->v->mins, s->mins);
		VectorCopy(e->v->maxs, s->maxs); VectorCopy(e->v->view_ofs, s->viewofs);
		VectorCopy(e->xv->gravitydir, s->gravitydir);
		s->flags = (int)e->v->flags & TAS_REWIND_FLAGS;
		s->pmflags = (int)e->xv->pmove_flags & (PMF_DUCKED | PMF_LADDER);
		s->teleporttime = max(0, e->v->teleport_time - sv.time);
		s->gravity = e->xv->gravity; s->entgravity = cl->entgravity;
		s->gravitybank_property = cl->gravitybank_property;
		s->gravitybank_cached = cl->gravitybank_cached;
		s->waterlevel = e->v->waterlevel; s->watertype = e->v->watertype;
		f = SV_TASRewindField(e, "run_basevelocity", ev_vector);
		if (f) VectorCopy(f->_vector, s->basevelocity);
#define TAS_CAPTURE_FIELD(name, member) f = SV_TASRewindField(e, name, ev_float); if (f) s->member = f->_float
		TAS_CAPTURE_FIELD("run_forceduck", forceduck);
		TAS_CAPTURE_FIELD("run_momlimit", momlimit);
		TAS_CAPTURE_FIELD("run_momcool", momcool);
		TAS_CAPTURE_FIELD("run_momslide", momslide);
		TAS_CAPTURE_FIELD("run_drop", drop);	/* P3089: falling from a teleport, no direction keys */
#undef TAS_CAPTURE_FIELD
		return s->token;
	}
	if (!token) return 0;
	if (slot == TAS_REWIND_SLOTS)
	{
		if (tas_play_base[index].userid != cl->userid || tas_play_base[index].spawncount != svs.spawncount) return 0;
		s = &tas_play_base[index].state;
	}
	else
	{
		if (!pool) return 0;
		s = &pool->state[slot];
	}
	if (s->token != token) return 0;
	// Watch holds legitimately change the live pin epoch; do not mistake that
	// for a different owner. Rules/world are current, not rolled back by a go.
	if (op == 1) return 1; // read-only preflight; never changes body or recording
	if (pool && (pool->tape.state == SV_TAPE_ACTIVE || pool->tape.state == SV_TAPE_STAGING))
	{
		SV_TASTapeStop(e, pool, SV_TAPE_CANCELLED);
		return 0; // no replay can silently attach to a different placement
	}
	if (e->v->movetype != MOVETYPE_WALK) return 0;
	f = SV_TASRewindField(e, "run_tas_paused", ev_float);
	if (!f || f->_float != 1) return 0;
	if (!pool) pool = SV_TASPool(cl, true);
	if (!pool) return 0;
	SV_TASInputCancel(e); // a placement never revives a latent future-input plan
	cl->pmsrc = s->source; cl->jump_held = s->jumpheld;
	pool->lastinput = s->input; // state-only snapshots explicitly clear availability
	pool->lastmove = cl->movetickcount; // rebind, NEVER rewind the connection counter
	pool->planinput = pool->lastplaninput = s->planinput;
	pool->planamount = pool->lastplanamount = s->planamount;
	pool->planmode = pool->lastplanmode = s->planmode;
	pool->lastpitchfollow = s->pitchfollow;
	pool->planyaw = s->planyaw;
	pool->planepoch = cl->pmepoch;
	f = SV_TASRewindField(e,"run_tas_pitchfollow",ev_float);
	if (f) f->_float = s->pitchfollow;
	// Publish restored carried state immediately, never the cumulative tick.
	f = SV_TASRewindField(e, "run_movecarry", ev_float);
	if (f) f->_float = cl->pmsrc.msec_carry;
	f = SV_TASRewindField(e, "run_boardcount", ev_float);
	if (f) f->_float = cl->pmsrc.boardcount;
	f = SV_TASRewindField(e, "run_movekeys", ev_float);
	if (f) f->_float = PMMover_KeysToWire(cl->pmsrc.movekeys, cl->pmsrc.movelegs);
	VectorCopy(s->origin, e->v->origin); VectorCopy(s->oldorigin, e->v->oldorigin);
	VectorCopy(s->velocity, e->v->velocity); VectorCopy(s->angles, e->v->angles);
	VectorCopy(s->viewangles, e->v->v_angle); VectorCopy(s->mins, e->v->mins);
	VectorCopy(s->maxs, e->v->maxs); VectorCopy(s->viewofs, e->v->view_ofs);
	VectorCopy(s->gravitydir, e->xv->gravitydir);
	VectorSubtract(e->v->maxs, e->v->mins, e->v->size);
	e->v->flags = ((int)e->v->flags & ~TAS_REWIND_FLAGS) | s->flags;
	e->v->groundentity = 0;
	e->xv->pmove_flags = ((int)e->xv->pmove_flags & ~(PMF_DUCKED | PMF_LADDER)) | s->pmflags;
	e->v->teleport_time = s->teleporttime > 0 ? sv.time + s->teleporttime : 0;
	e->xv->gravity = s->gravity; cl->entgravity = s->entgravity;
	cl->gravitybank_property = s->gravitybank_property;
	cl->gravitybank_cached = s->gravitybank_cached;
	e->v->waterlevel = s->waterlevel; e->v->watertype = s->watertype;
	f = SV_TASRewindField(e, "run_basevelocity", ev_vector);
	if (f) VectorCopy(s->basevelocity, f->_vector);
#define TAS_RESTORE_FIELD(name, member) f = SV_TASRewindField(e, name, ev_float); if (f) f->_float = s->member
	TAS_RESTORE_FIELD("run_forceduck", forceduck);
	TAS_RESTORE_FIELD("run_momlimit", momlimit);
	TAS_RESTORE_FIELD("run_momcool", momcool);
	TAS_RESTORE_FIELD("run_momslide", momslide);
	TAS_RESTORE_FIELD("run_drop", drop);
#undef TAS_RESTORE_FIELD
	// This restore owns its notification; keep historical body angles off the wire.
	e->v->fixangle = FIXANGLE_NO;
	SV_SendFixAngle(cl, NULL, FIXANGLE_FIXED, true);
	World_LinkEdict(&sv.world, (wedict_t*)e, false);
	SV_TASTapePublish(e, pool);
	return 1;
}

// P1065: movement-only inputs, not raw network/hardware evidence.
static tas_rewind_pool_t *SV_TASInputPool(client_t *cl)
{
	int index;
	tas_rewind_pool_t *p;
	if (!cl || !cl->edict) return NULL;
	index = cl->edict->entnum - 1;
	if (index < 0 || index >= sv.allocated_client_slots || index >= MAX_CLIENTS ||
		cl != &svs.clients[index]) return NULL;
	p = tas_rewind_pool[index];
	if (!p || p->userid != cl->userid || p->spawncount != svs.spawncount) return NULL;
	return p;
}

static float SV_TASInputField(edict_t *e, const char *name)
{
	eval_t *f = SV_TASRewindField(e, name, ev_float);
	return f ? f->_float : 0;
}

static void SV_TASInputSet(edict_t *e, const char *name, float value)
{
	eval_t *f = SV_TASRewindField(e, name, ev_float);
	if (f) f->_float = value;
}

static void SV_TASTapePublish(edict_t *e, const tas_rewind_pool_t *p)
{
	SV_TASInputSet(e, "run_tas_replaystate", p->tape.state);
	SV_TASInputSet(e, "run_tas_replaycount", p->tape.count);
	SV_TASInputSet(e, "run_tas_replayat", p->tape.at);
	SV_TASInputSet(e, "run_tas_planmode", p->planmode);
	SV_TASInputSet(e, "run_tas_planforward", p->planinput.move[0]);
	SV_TASInputSet(e, "run_tas_planside", p->planinput.move[1]);
	SV_TASInputSet(e, "run_tas_planpitch", SHORT2ANGLE(p->planinput.angle[0]) > 180 ? SHORT2ANGLE(p->planinput.angle[0])-360 : SHORT2ANGLE(p->planinput.angle[0]));
	SV_TASInputSet(e, "run_tas_planyaw", SHORT2ANGLE(p->planinput.angle[1]) > 180 ? SHORT2ANGLE(p->planinput.angle[1])-360 : SHORT2ANGLE(p->planinput.angle[1]));
	SV_TASInputSet(e, "run_tas_planbits", p->planinput.buttons);
	SV_TASInputSet(e, "run_tas_planair", p->planair);
	SV_TASInputSet(e, "run_tas_planamount", p->planamount);
}

static void SV_TASTapeStop(edict_t *e, tas_rewind_pool_t *p, enum sv_tas_tape_state reason)
{
	SV_TASTapeEnd(&p->tape, reason);
	p->planmode = p->planair = p->planpostpending = 0;
	p->lastinput.valid = 0;
	SV_TASInputSet(e, "run_tas_pending", 0);
	if (reason == SV_TAPE_FAULT)
	{
		SV_TASInputSet(e, "run_tas_paused", 1);
		SV_TASInputSet(e, "run_tas_fault", 1);
	}
	SV_TASTapePublish(e, p);
}

// Cleanup uses only trusted VM/client identity, never alive/clock capability.
static void SV_TASInputCancel(edict_t *e)
{
	int index;
	client_t *cl;
	tas_rewind_pool_t *p;
	if (!e || svs.gametype != GT_PROGS || !svprogfuncs) return;
	index = e->entnum - 1;
	if (index < 0 || index >= sv.allocated_client_slots || index >= MAX_CLIENTS) return;
	cl = &svs.clients[index];
	if (cl->edict != e) return;
	p = tas_rewind_pool[index];
	if (!p) return;
	if (p->userid != cl->userid || p->spawncount != svs.spawncount)
	{
		memset(p, 0, sizeof(*p));
		p->userid = cl->userid; p->spawncount = svs.spawncount;
		p->planamount = 1;
	}
	p->lastinput.valid = 0;
	p->planmode = p->planair = p->planpostpending = 0;
	if (p->tape.state == SV_TAPE_ACTIVE || p->tape.state == SV_TAPE_STAGING)
		SV_TASTapeStop(e, p, SV_TAPE_CANCELLED);
	else
		SV_TASTapePublish(e, p);
}

static void SV_TASInputInvalidate(client_t *cl)
{
	tas_rewind_pool_t *p = SV_TASInputPool(cl);
	if (p)
	{
		p->lastinput.valid = 0; // includes ordinary sub-tick state changes
		if (p->planmode)
		{
			p->planmode = p->planair = p->planpostpending = 0;
			SV_TASTapePublish(cl->edict, p);
		}
	}
}

/* Patch 3088: a TAS project is built from these commands and holds their angles in whole steps, so its run must go by them.
 * What the client predicts for it is then off by less than a step of the yaw. */
static qboolean SV_TASWholeSteps(edict_t *e)
{
	return SV_TASInputField(e, "run_tas_mode") || SV_TASInputField(e, "run_tas_used");
}

static int SV_TASInputCapture(const usercmd_t *cmd, sv_tas_input_t *out)
{
	vec3_t moves, angles;
	float buttons;
	int i;
	memset(out, 0, sizeof(*out));
	if (cmd->impulse || cmd->weapon || (cmd->buttons & ~(quint64_t)PMMover_UnpackButtons(PMKEYS_PACKED_MAX))) return 0;
	// FTE supplies passive cursor traces during ordinary walking. They are NOT
	// movement inputs: omit them, reject action buttons, clear live extras on replay.
	moves[0] = cmd->forwardmove; moves[1] = cmd->sidemove; moves[2] = cmd->upmove;
	for (i = 0; i < 3; ++i) angles[i] = cmd->angles[i];
	buttons = PMMover_PackButtons(cmd->buttons);
	return SV_TASInputDecode(moves, angles, buttons, out);
}

void SV_TASInput(edict_t *e, unsigned int slot, unsigned int token, unsigned int field, vec3_t out)
{
	client_t *cl;
	tas_rewind_pool_t *p;
	const sv_tas_input_t *in;
	int i;
	VectorClear(out);
	if (slot >= TAS_REWIND_SLOTS || field > 4 || !token) return;
	cl = SV_TASRewindClient(e);
	if (!cl || !(p = SV_TASInputPool(cl)) || p->state[slot].token != token) return;
	in = &p->state[slot].input;
	if (!in->valid) return;
	if (field == 0) out[0] = 1;
	else if (field == 1) for (i = 0; i < 3; ++i) out[i] = in->move[i];
	else if (field == 2) for (i = 0; i < 3; ++i) out[i] = in->angle[i];
	else if (field == 3) out[0] = in->buttons;
	else
	{
		out[0] = p->state[slot].planmode;
		out[1] = p->state[slot].planamount;
		out[2] = p->state[slot].pitchfollow;
	}
}

static int SV_TASTapeContext(edict_t *e, client_t *cl, int count)
{
	float serial = SV_TASInputField(e, "rec_rec_serial");
	return e->v->movetype == MOVETYPE_WALK && SV_TASInputField(e, "run_tas_paused") == 1 &&
		SV_TASInputField(e, "run_tas_pending") == 0 && !SV_TASInputField(e, "run_tas_fault") &&
		!SV_TASInputField(e, "rec_wt_hold") && !SV_TASInputField(e, "rec_sl_hold") &&
		!SV_TASInputField(e, "run_t_viewowner") && !SV_TASInputField(e, "rec_gh_on") &&
		!SV_TASInputField(e, "run_ms_phase") && !SV_TASInputField(e, "run_pmhold") &&
		serial > 0 && serial <= TAS_REWIND_LIMIT && floorf(serial) == serial &&
		tas_rewind_token + count + 8 < TAS_REWIND_LIMIT &&
		SV_TASTapeHeadroom(cl->movetickcount, SV_TASInputField(e, "run_tas_done"), count);
}

float SV_TASTape(edict_t *e, unsigned int op, float a, float b,
	const vec3_t moves, const vec3_t angles, float buttons)
{
	client_t *cl;
	tas_rewind_pool_t *p;
	sv_tas_input_t in;
	unsigned int serial;
	float done, request;
	int i, same, human = op == 10;
	if (op == SV_TAPE_CANCEL) { SV_TASInputCancel(e); return 1; }
	if (op == SV_TAPE_PLANCAP) return 1308; // readonly capability, never an action ticket
	cl = SV_TASRewindClient(e);
	if (op == SV_TAPE_PLANSET || human)
	{
		if (!cl || !SV_TASStrafeFinite(a) || a < 0 || a > (human ? 5 : 3) || a != floorf(a) ||
			!SV_TASStrafeFinite(b) || (human ? (b < 0 || b > 4) : b != 0) ||
			SV_TASInputField(e, "run_tas_paused") != 1 || SV_TASInputField(e, "run_tas_pending") != 0 ||
			SV_TASInputField(e, "run_tas_fault") || e->v->movetype != MOVETYPE_WALK ||
			SV_TASInputField(e, "rec_wt_hold") || SV_TASInputField(e, "rec_sl_hold") ||
			SV_TASInputField(e, "run_t_viewowner") || SV_TASInputField(e, "rec_gh_on") ||
			SV_TASInputField(e, "run_ms_phase") || SV_TASInputField(e, "run_pmhold")) return 0;
		for (i = 0; i < 3; ++i)
			if (!SV_TASStrafeFinite(moves[i]) || !SV_TASStrafeFinite(angles[i])) return 0;
		if (!SV_TASStrafeFinite(buttons) || !SV_TASInputDecode(moves, angles, buttons, &in)) return 0;
		p = SV_TASInputPool(cl);
		if (p && (p->tape.state == SV_TAPE_ACTIVE || p->tape.state == SV_TAPE_STAGING)) return 0;
		p = SV_TASPool(cl, true);
		if (!p) return 0;
		// Equality is decided here, never from a client's potentially stale stats.
		same = p->planmode == (int)a && p->planepoch == cl->pmepoch && p->planinput.valid &&
			p->planamount == (human ? b : 1);
		for (i = 0; i < 3; ++i)
			if (p->planinput.move[i] != in.move[i] || p->planinput.angle[i] != in.angle[i]) same = 0;
		if (p->planinput.buttons != in.buttons) same = 0;
		p->planinput = in; p->planmode = (int)a; p->planair = 0;
		p->planamount = human ? b : 1;
		p->planepoch = cl->pmepoch;
		if (!same)
		{
			p->planyaw = human && (int)a == 4 ? SV_TASPlanAngleWord(e->v->v_angle[YAW]) : (unsigned short)in.angle[YAW];
			p->planpostpending = 0;
		}
		SV_TASTapePublish(e, p);
		return 1;
	}
	// Row syntax needs current TAS admission, not an earlier checkpoint pool.
	if (op == SV_TAPE_VALIDATE && cl) return SV_TASInputDecode(moves, angles, buttons, &in);
	if (!cl || !(p = SV_TASInputPool(cl)))
	{
		SV_TASInputCancel(e); // failed capability must not leave a stage to arm later
		return 0;
	}
	if (op == SV_TAPE_STATUS) return p->tape.state;
	if (op == SV_TAPE_CHECK || op == SV_TAPE_BEGIN)
	{
		if (!(a >= 1 && a <= SV_TAS_TAPE_MAX && floorf(a) == a) ||
			p->tape.state == SV_TAPE_ACTIVE || !SV_TASTapeContext(e, cl, (int)a)) return 0;
		if (op == SV_TAPE_CHECK) return 1;
		serial = (unsigned int)SV_TASInputField(e, "rec_rec_serial");
		done = SV_TASInputField(e, "run_tas_done"); request = SV_TASInputField(e, "run_tas_req");
		if (!SV_TASTapeBegin(&p->tape, ++tas_rewind_token, serial, cl->movetickcount, done, request, (int)a)) return 0;
		p->planmode = p->planair = p->planpostpending = 0;
		SV_TASTapePublish(e, p);
		return p->tape.token;
	}
	if (!(a >= 1 && a <= TAS_REWIND_LIMIT && floorf(a) == a)) return 0;
	if (op == SV_TAPE_PUT)
	{
		if (!(b >= 0 && b < SV_TAS_TAPE_MAX && floorf(b) == b))
		{
			if (p->tape.state == SV_TAPE_STAGING && p->tape.token == (unsigned int)a)
				SV_TASTapeStop(e, p, SV_TAPE_FAULT);
			return 0;
		}
		SV_TASInputDecode(moves, angles, buttons, &in);
		if (!SV_TASTapePut(&p->tape, (unsigned int)a, (int)b, &in))
		{
			SV_TASTapePublish(e, p);
			return 0;
		}
		return 1;
	}
	if (op == SV_TAPE_ARM)
	{
		if (!SV_TASTapeContext(e, cl, p->tape.count))
		{
			if (p->tape.state == SV_TAPE_STAGING && p->tape.token == (unsigned int)a)
				SV_TASTapeStop(e, p, SV_TAPE_FAULT);
			return 0;
		}
		serial = (unsigned int)SV_TASInputField(e, "rec_rec_serial");
		done = SV_TASInputField(e, "run_tas_done"); request = SV_TASInputField(e, "run_tas_req");
		if (!SV_TASTapeArm(&p->tape, (unsigned int)a, serial, cl->movetickcount, done, request))
		{
			SV_TASTapePublish(e, p);
			return 0;
		}
		SV_TASInputSet(e, "run_tas_pending", p->tape.count);
		SV_TASTapePublish(e, p);
		return 1;
	}
	return 0;
}

// Return true only for an active coherent tape; stale decoded packets simply wait.
static int SV_TASTapeGuard(client_t *cl, edict_t *e, int supported, int bodyfree, int impulse)
{
	tas_rewind_pool_t *p = SV_TASInputPool(cl);
	float serial;
	if (!p) return 0;
	if (p->planmode)
	{
		if (impulse || SV_TASInputField(e, "run_tas_paused") != 1)
		{
			SV_TASInputCancel(e);
			return 0;
		}
		if (!supported || !bodyfree || !SV_TASRewindClient(e) || p->planepoch != cl->pmepoch ||
			e->v->movetype != MOVETYPE_WALK)
		{
			SV_TASTapeStop(e, p, SV_TAPE_FAULT);
			return -1;
		}
	}
	if (p->tape.state != SV_TAPE_ACTIVE) return 0;
	serial = SV_TASInputField(e, "rec_rec_serial");
	if (impulse || SV_TASInputField(e, "run_tas_paused") != 1)
	{
		SV_TASTapeStop(e, p, SV_TAPE_CANCELLED);
		return 0;
	}
	if (!supported || !bodyfree || !(SV_TASInputField(e, "run_tas_used") > 0) ||
		!(serial >= 1 && serial <= TAS_REWIND_LIMIT && floorf(serial) == serial) ||
		!SV_TASTapeCoherent(&p->tape, (unsigned int)serial,
			cl->movetickcount, SV_TASInputField(e, "run_tas_done"),
			SV_TASInputField(e, "run_tas_pending"), SV_TASInputField(e, "run_tas_req")))
	{
		SV_TASTapeStop(e, p, SV_TAPE_FAULT);
		return -1; // block this execution, never fall into ordinary movement
	}
	return 1;
}

static void SV_TASApplyInput(edict_t *e, usercmd_t *cmd, const sv_tas_input_t *in)
{
	int i;
	cmd->forwardmove = in->move[0]; cmd->sidemove = in->move[1]; cmd->upmove = in->move[2];
	cmd->buttons = PMMover_UnpackButtons(in->buttons);
	cmd->impulse = cmd->weapon = 0;
	cmd->lightlevel = 0;
	memset(cmd->cursor_screen, 0, sizeof(cmd->cursor_screen));
	VectorClear(cmd->cursor_start); VectorClear(cmd->cursor_impact);
	cmd->cursor_entitynumber = 0;
	memset(cmd->vr, 0, sizeof(cmd->vr));
	cmd->fineyaw = 0;	//Patch 3087
	for (i = 0; i < 3; ++i)
	{
		cmd->angles[i] = in->angle[i];
		if (!e->v->fixangle) // genuine QC corrections retain ordinary angle ownership
			e->v->v_angle[i] = SHORT2ANGLE(cmd->angles[i]);
	}
}

static int SV_TASTapeOverlay(client_t *cl, edict_t *e, usercmd_t *cmd)
{
	tas_rewind_pool_t *p = SV_TASInputPool(cl);
	if (!p || p->tape.state != SV_TAPE_ACTIVE) return 0;
	SV_TASApplyInput(e, cmd, &p->tape.row[p->tape.at]);
	return 1;
}

static void SV_TASInputComplete(client_t *cl, edict_t *e, const sv_tas_input_t *in, int success)
{
	tas_rewind_pool_t *p = SV_TASInputPool(cl);
	eval_t *follow;
	if (!p) return;
	p->lastinput = *in;
	p->lastinput.valid = success && in->valid;
	p->lastmove = cl->movetickcount; // called AFTER the resulting counter is published
	// Bind the recipe to the executed input, not a later draft at this head.
	p->lastplaninput = p->planmode ? p->planinput : *in;
	p->lastplanmode = p->planmode; p->lastplanamount = p->planamount;
	follow = SV_TASRewindField(e,"run_tas_pitchfollow",ev_float);
	p->lastpitchfollow = follow ? follow->_float : 0;
	if (p->tape.state == SV_TAPE_ACTIVE)
	{
		if (!SV_TASTapeCommit(&p->tape, success && in->valid, cl->movetickcount,
			SV_TASInputField(e, "run_tas_done")))
			SV_TASTapeStop(e, p, SV_TAPE_FAULT);
		else SV_TASTapePublish(e, p);
	}
}
