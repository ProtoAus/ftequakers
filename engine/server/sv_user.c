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
// sv_user.c -- server code for moving users

#include "quakedef.h"
#include "fs.h"
#include "pm_ag.h"

#ifndef CLIENTONLY
#include "pr_common.h"
#include "sv_held_session.h"
#include "sv_tas.h"
#include "pm_thread.h"	//Patch 1467: last -- pmove and movevars are this thread's
#include "com_bih_ts.h"	//Patch 1467: the BIH clip flags and probe record, a worker binds its own

#define Q2EDICT_NUM(i) (q2edict_t*)((char *)ge->edicts+i*ge->edict_size)
#define Q2NUM_FOR_EDICT(ent) (((char *)ent - (char *)ge->edicts) / ge->edict_size)
hull_t *SV_HullForEntity (edict_t *ent, int hullnum, vec3_t mins, vec3_t maxs, vec3_t offset);

edict_t	*sv_player;

static usercmd_t	cmd;

/*
FTESurf Patch 139 -- THE MAP-SWITCH CRASH.

These five cache the field lookups for the board/ramp telemetry SV_RunCmd
publishes (see the PHYSMODE_SOURCE block near the end of this file).  They were
function statics there, and that is a use-after-free that took roughly five map
switches in seven.

QC_GetEdictFieldValue (qclib/initlib.c:929-958) memoises a field by storing
`cache->ofs32 = var` -- a POINTER INTO prinst.field[], the progs' own field
table -- and every later call does

	if (cache->ofs32 == NULL) return NULL;
	return &ed->fields[cache->ofs32->ofs];

with no check that the progs are still the ones the pointer came from.  Load a
new map, the server progs are reloaded, that table is freed and rebuilt, and the
cache is left holding a dangling pointer that is NOT null -- so the guard passes,
a garbage offset comes back, and the write lands on a wild address.  The stack
recorded it exactly: SV_RunCmd+0xe1c, reached from SV_Begin_Core -> SV_Begin_f,
i.e. the client's very first usercmd after `begin` -- which is why it always
landed on "Player entered the game".  Intermittent because it depends on what
the freed table happens to still contain, which is also why it never reproduced
under a debugger.

The engine already knew about this trap: PR_LoadGlabalStruct memsets its own two
file-scope caches (pr_cmds.c:1028-1029) on every progs load.  Ours simply were
not on that list.  Every other evalc_t in the tree is a local, zeroed per use.
*/
evalc_t	evalc_bnorm, evalc_bvel, evalc_bcount, evalc_rcontact, evalc_rnorm;
static evalc_t evalc_qpcrash[4];
static evalc_t evalc_tascontactinfo, evalc_tascontactplane, evalc_tascontactpoint;
evalc_t	evalc_forceduck;	//FTESurf Patch 142
evalc_t	evalc_basevel;		//FTESurf Patch 240
evalc_t	evalc_mtick, evalc_mtickrate, evalc_mcarry;	//FTESurf Patch 325
evalc_t	evalc_mstamina;	//Patch 1589
evalc_t	evalc_mkeys;	//Patch 3045
static evalc_t evalc_cs16_lastbatch, evalc_cs16_nativepost;
static void SV_PostRunCmdImpl(void);
static qboolean SV_ClientMayPrint(client_t *c);	//FTESurf P1998: a connection's lines on the console are limited
static qboolean SV_ClientMayDPrint(client_t *c);	//...the same for Con_DPrintf lines
evalc_t	evalc_pmepoch, evalc_physcrc, evalc_portalx, evalc_portalorg, evalc_portalvel;	//FTESurf Patch 346
static evalc_t evalc_gunportalx;
evalc_t	evalc_pmhold;		//FTESurf Patch 380
evalc_t	evalc_momlimit, evalc_momcool, evalc_momslide;	//FTESurf Patch 882
evalc_t	evalc_lpdob, evalc_lpdfb;	//FTESurf Patch 802: sv_ents.c's portal cameras
evalc_t evalc_sl_pvs_eye;		//FTESurf Patch 2331: selected save camera
static evalc_t evalc_pmportal[8];	//FTESurf Patch 1911: AddEntityToPmove's portal fields (lpd_hw, lpd_hh, lpd_ob/fb/rb/ub)

// P1055: optional VM protocol; caches, including misses, reset on every progs load.
enum { TAS_PAUSED, TAS_USED, TAS_PENDING, TAS_DONE, TAS_READY, TAS_FAULT,
	TAS_KEY, TAS_GHOST, TAS_RESUME, TAS_HOLD, TAS_SAVEHOLD, TAS_WATCHHOLD,
	TAS_VIEWOWNER, TAS_FIELDS };
static evalc_t evalc_tas[TAS_FIELDS];
static void SV_TASInvalidate(client_t *cl);

/*
FTESurf P1929: which entities are portal gun gates.  Kept here, not in a field: a map key, AddOutput, a template copy,
a save or game code can set any field, uniquespawnid and Version (and through Version, csqcentversion) included.  An
entity gets in only through the portalgate builtin, which refuses unless gun portals are allowed, and leaves when its
edict is freed, so whatever reuses the edict is not one.  Every progs load (so every map and loaded game) empties it.
*/
cvar_t sv_portalgun_stage = CVARFD("sv_portalgun_stage", "0", CVAR_SERVERINFO|CVAR_MAPLATCH|CVAR_NOTFROMSERVER,
	"Opt-in portal gun staging for a private server without a leaderboard backend. Requires matching clients.");
cvar_t sv_portalgun_lobbies = CVARFD("sv_portalgun_lobbies", "0", CVAR_SERVERINFO|CVAR_MAPLATCH|CVAR_NOTFROMSERVER,
	"Opt-in mixed lobby portal practice. Only equipped players and explicitly admitted guests can use gun portals.");
static struct { unsigned int gate, owner; int userid; } sv_contactgates[SV_MAX_CONTACT_GATES];
// One inbound share per seat. Both connection IDs must still match; no save restores this table.
static struct { unsigned int owner; int ownerid, guestid; } sv_contactshares[MAX_CLIENTS];
static evalc_t evalc_contactpractice;
qboolean SV_ContactGateSet(wedict_t *ent, wedict_t *player)
{
	unsigned int num = NUM_FOR_EDICT(svprogfuncs, (edict_t*)ent);
	unsigned int owner = NUM_FOR_EDICT(svprogfuncs, (edict_t*)player);
	int i, slot = -1, owned = 0;
	if (num <= sv.allocated_client_slots || !SV_ContactPortalsAllowed(player))
		return false;
	for (i = 0; i < countof(sv_contactgates); i++)
	{
		if (sv_contactgates[i].gate == num)
			return sv_contactgates[i].owner == owner && sv_contactgates[i].userid == svs.clients[owner-1].userid;
		if (sv_contactgates[i].gate && sv_contactgates[i].owner == owner && sv_contactgates[i].userid == svs.clients[owner-1].userid)
			++owned;
		if (!sv_contactgates[i].gate && slot < 0)
			slot = i;
	}
	if (slot < 0 || owned >= 2)
		return false;
	sv_contactgates[slot].gate = num;
	sv_contactgates[slot].owner = owner;
	sv_contactgates[slot].userid = svs.clients[owner-1].userid;
	return true;
}
qboolean SV_IsContactGate(world_t *w, wedict_t *ent)
{
	int i;
	unsigned int num;
	if (w != &sv.world)
		return false;
	num = NUM_FOR_EDICT(svprogfuncs, (edict_t*)ent);
	for (i = 0; i < countof(sv_contactgates); i++)
		if (num && sv_contactgates[i].gate == num)
			return true;
	return false;
}
wedict_t *SV_ContactGateAt(unsigned int slot, wedict_t *player)
{
	unsigned int owner;
	if (!player || slot >= countof(sv_contactgates) || !sv_contactgates[slot].gate || sv_contactgates[slot].gate >= sv.world.num_edicts)
		return NULL;
	owner = NUM_FOR_EDICT(svprogfuncs, (edict_t*)player);
	if (!owner || owner > sv.allocated_client_slots || sv_contactgates[slot].owner != owner ||
		sv_contactgates[slot].userid != svs.clients[owner-1].userid)
		return NULL;
	return (wedict_t *)EDICT_NUM_PB(svprogfuncs, sv_contactgates[slot].gate);
}
wedict_t *SV_ContactShareOwner(wedict_t *guest)
{
	unsigned int g, o;
	client_t *cl;
	if (sv_portalgun_lobbies.ival != 1 || !guest)
		return NULL;
	g = NUM_FOR_EDICT(svprogfuncs, (edict_t*)guest) - 1;
	if (g >= sv.allocated_client_slots || g >= countof(sv_contactshares))
		return NULL;
	o = sv_contactshares[g].owner;
	if (!o || o > sv.allocated_client_slots || sv_contactshares[g].guestid != svs.clients[g].userid || !SV_ContactPortalsAllowed(guest))
		return NULL;
	cl = &svs.clients[o-1];
	if (sv_contactshares[g].ownerid != cl->userid || !cl->edict || !SV_ContactPortalsAllowed((wedict_t*)cl->edict))
		return NULL;
	return (wedict_t*)cl->edict;
}

qboolean SV_ContactShareSet(wedict_t *owner, wedict_t *guest, qboolean on)
{
	unsigned int o = NUM_FOR_EDICT(svprogfuncs, (edict_t*)owner);
	unsigned int g = NUM_FOR_EDICT(svprogfuncs, (edict_t*)guest) - 1;
	if (!o || o > sv.allocated_client_slots || g >= sv.allocated_client_slots || g >= countof(sv_contactshares) || o == g + 1)
		return false;
	if (!on)
	{
		if (sv_contactshares[g].owner != o)
			return false;
		memset(&sv_contactshares[g], 0, sizeof(sv_contactshares[g]));
		return true;
	}
	// P2466: the sharer may itself be someone's guest. Its guests get only its
	// own pair (SV_ContactMoverOwners never follows a chain of shares).
	if (sv_portalgun_lobbies.ival != 1 || !SV_ContactPortalsAllowed(owner) || !SV_ContactPortalsAllowed(guest) ||
		SV_ContactShareOwner(guest))
		return false;
	sv_contactshares[g].owner = o;
	sv_contactshares[g].ownerid = svs.clients[o-1].userid;
	sv_contactshares[g].guestid = svs.clients[g].userid;
	return true;
}

wedict_t *SV_ContactMoverOwner(wedict_t *player)
{
	eval_t *practice;
	wedict_t *owner;
	if (!player)
		return NULL;
	practice = svprogfuncs->GetEdictFieldValue(svprogfuncs, (edict_t*)player,
		"run_t_pgused", ev_float, &evalc_contactpractice);
	if (!practice || practice->_float != 1 || !SV_ContactPortalsAllowed(player))
		return NULL;
	owner = SV_ContactShareOwner(player);
	return owner ? owner : player;
}

/* P2466: whose gun gates this player's mover and portal cameras use: its own
   pair, and the pair of whoever shares with it. A guest without a gun has no
   gates of its own, so it still gets exactly the owner's pair, in the same
   physent order as before. */
int SV_ContactMoverOwners(wedict_t *player, wedict_t *owners[2])
{
	wedict_t *shared;
	int n = 0;
	if (!SV_ContactMoverOwner(player))	// the practice mark and admission
		return 0;
	owners[n++] = player;
	shared = SV_ContactShareOwner(player);
	if (shared && shared != player)
		owners[n++] = shared;
	return n;
}

qboolean SV_ContactGateOwned(wedict_t *gate, wedict_t *player)
{
	unsigned int i;
	if (!gate || ED_ISFREE(gate))
		return false;
	for (i = 0; i < countof(sv_contactgates); ++i)
		if (SV_ContactGateAt(i, player) == gate)
			return true;
	return false;
}
void SV_ContactGateFreed(unsigned int num)
{
	int i;
	for (i = 0; i < countof(sv_contactgates); i++)
		if (sv_contactgates[i].gate == num || sv_contactgates[i].owner == num)
			memset(&sv_contactgates[i], 0, sizeof(sv_contactgates[i]));
	if (num > 0 && num <= countof(sv_contactshares))
		for (i = 0; i < countof(sv_contactshares); ++i)
			if (i + 1 == num || sv_contactshares[i].owner == num)
				memset(&sv_contactshares[i], 0, sizeof(sv_contactshares[i]));
}

void SV_FS_ResetFieldCaches(void)
{
	memset(sv_contactgates, 0, sizeof(sv_contactgates));
	memset(sv_contactshares, 0, sizeof(sv_contactshares));
	memset(&evalc_contactpractice, 0, sizeof(evalc_contactpractice));
	SV_BankGravityClear();
	SV_TASRewindClear();
	memset(evalc_tas, 0, sizeof(evalc_tas));
	memset(&evalc_lpdob,     0, sizeof(evalc_lpdob));		//FTESurf Patch 802
	memset(&evalc_lpdfb,     0, sizeof(evalc_lpdfb));
	memset(&evalc_sl_pvs_eye, 0, sizeof(evalc_sl_pvs_eye));
	memset(evalc_pmportal,   0, sizeof(evalc_pmportal));	//FTESurf Patch 1911
	memset(&evalc_pmepoch,   0, sizeof(evalc_pmepoch));		//FTESurf Patch 346
	memset(&evalc_physcrc,   0, sizeof(evalc_physcrc));
	memset(&evalc_portalx,   0, sizeof(evalc_portalx));
	memset(&evalc_gunportalx, 0, sizeof(evalc_gunportalx));
	memset(&evalc_portalorg, 0, sizeof(evalc_portalorg));
	memset(&evalc_portalvel, 0, sizeof(evalc_portalvel));
	memset(&evalc_bnorm,     0, sizeof(evalc_bnorm));
	memset(&evalc_bvel,      0, sizeof(evalc_bvel));
	memset(&evalc_bcount,    0, sizeof(evalc_bcount));
	memset(evalc_qpcrash, 0, sizeof(evalc_qpcrash));
	memset(&evalc_rcontact,  0, sizeof(evalc_rcontact));
	memset(&evalc_rnorm,     0, sizeof(evalc_rnorm));
	memset(&evalc_tascontactinfo, 0, sizeof(evalc_tascontactinfo));
	memset(&evalc_tascontactplane, 0, sizeof(evalc_tascontactplane));
	memset(&evalc_tascontactpoint, 0, sizeof(evalc_tascontactpoint));
	PMPlayer_WatchContacts(false);
	memset(&evalc_forceduck, 0, sizeof(evalc_forceduck));
	memset(&evalc_basevel,   0, sizeof(evalc_basevel));
	memset(&evalc_mtick,     0, sizeof(evalc_mtick));		//FTESurf Patch 325
	memset(&evalc_mtickrate, 0, sizeof(evalc_mtickrate));	//FTESurf Patch 325
	memset(&evalc_mcarry,    0, sizeof(evalc_mcarry));		//FTESurf Patch 325
	memset(&evalc_mstamina,  0, sizeof(evalc_mstamina));	//Patch 1589
	memset(&evalc_mkeys,     0, sizeof(evalc_mkeys));		//Patch 3045
	memset(&evalc_cs16_lastbatch, 0, sizeof(evalc_cs16_lastbatch));
	memset(&evalc_cs16_nativepost, 0, sizeof(evalc_cs16_nativepost));
	memset(&evalc_pmhold,    0, sizeof(evalc_pmhold));		//FTESurf Patch 380
	memset(&evalc_momlimit,  0, sizeof(evalc_momlimit));	//FTESurf Patch 882
	memset(&evalc_momcool,   0, sizeof(evalc_momcool));
	memset(&evalc_momslide,  0, sizeof(evalc_momslide));
}

/*
  FTESurf Patch 346 -- THE PIN: every value PM_PlayerMove is handed that the usercmd
  does not carry, snapshotted per move from the variables the mover actually reads
  (movevars/pmove after SV_SetSourceMoveVars), never from cvars: maxspeed
  lags by a send frame (entgravity did until P1211, SV_ClientGravityRefresh) (six movevars were spawn-latched until Patch 977).  One table, one
  order, one text form, shared by the recorder's infokeys and by pm_recsim.
  APPEND ONLY: a reader matches tokens by name, but the fill order is the table.
*/
extern cvar_t sv_maxvelocity, pm_trisoup_bevels, pm_rotatedboxhulls, pm_portalcsg_scanall;
const char *sv_pmpin_names[SV_PMPIN_COUNT] =
{
	"pmsrcver", "physmode", "pmtype", "gamespeed",
	"hullx0", "hully0", "hullx1", "hully1", "capsule",
	"svmaxvel", "trisoup", "rotboxes", "portalcsg",
	"gravity", "stopspeed", "maxspeed", "spectatormaxspeed", "accelerate",
	"airaccelerate", "wateraccelerate", "friction", "waterfriction", "flyfriction",
	"entgravity", "bunnyspeedcap", "watersinkspeed", "ktjump", "edgefriction",
	"walljump", "slidefix", "airstep", "pground", "stepdown",
	"slidyslopes", "autobunny", "bunnyfriction", "stepheight", "ticrate",
	"maxairspeed", "jumpvelocity", "standablenormal", "bounce", "maxvelocity",
	"standheight", "duckheight", "duckspeed", "viewheight", "duckviewheight",
	"noclipspeed", "stamina", "staminajumpcost", "staminalandcost", "staminarecovery",
	"normalizejump", "jumpaddrise", "jumpzoffset", "walkspeed", "groundtracedist",
	"bumpcount", "snaptoground", "groundquadrants", "fixslopes", "fixedges",
	"fixrampbugs", "rampretrace", "viewscale", "ladders", "ladderdampen",
	"ladderangle", "slide",
	"momlimit", "momcool", "momslide",	//Patch 882: mover 10's inputs
	"walkkeyspeed",	//Patch 3045: only number 27 has it (SV_PMPinNames)
	"crouchroom"	//Patch 3065: only where it is 1 (SV_PMPinText), and never asked for
};
//How many of the names a recording of this number must carry. All others stay as they were, letter for letter. Not the last one,
//which a recording from before Patch 3065 does not have: a save's sum (SV_PMSnapshotPin) goes over these names, too.
int SV_PMPinNames(const float *pin)
{
	return PMSRC_PINPLAYS(pin[0]) == PMSRC_NEWAHOP && pin[1] == PHYSMODE_SOURCE ? SV_PMPIN_CROUCHROOM : SV_PMPIN_WALKKEY;
}

//The movement a pin's number means, or 0 when this engine does not have it: a number up to PMSRC_OLDMOVER (Patch 3054), one it has
//never heard of, or a NaN, which no cvar holds and only an edited file can. The checks of the names are here so the verifier,
//which never fills a pin, makes them too.
int SV_PMSrcVer(const float *pin)
{
	float f = pin[SV_PMPIN_FIXRAMPBUGS];
	if (pin[1] == PHYSMODE_AG) return pin[0] == 1 ? 1 : 0;
	if (strcmp(sv_pmpin_names[SV_PMPIN_FIXRAMPBUGS], "fixrampbugs"))
		Sys_Error("SV_PMSrcVer: SV_PMPIN_FIXRAMPBUGS is \"%s\"", sv_pmpin_names[SV_PMPIN_FIXRAMPBUGS]);
	if (strcmp(sv_pmpin_names[SV_PMPIN_FIXSLOPES], "fixslopes"))
		Sys_Error("SV_PMSrcVer: SV_PMPIN_FIXSLOPES is \"%s\"", sv_pmpin_names[SV_PMPIN_FIXSLOPES]);
	//Reject non-finite pins before the shortcut, even with fast-math enabled.
	if (IS_NAN(f))
		return 0;
	//Patch 3042: these numbers say all by themselves, whatever the map holds and this server runs.
	if (pin[0] > PMSRC_OLDMOVER && pin[0] <= PMSRC_VERSION && pin[0] == (int)pin[0])
		return pin[0];
	//and on trial, one number for each kind of play. pm_verify refuses it all the same.
	if (PMSRC_IS_TRIAL(pin[0]) && PMSRC_KNOWN(pin[0]) && pin[0] == (int)pin[0])
		return pin[0];
	return 0;
}

//Patch 882: the names a pin of its own version publishes.  Mover 10 appended
//three; an older pin is complete without them (they replay as 0).
int SV_PMPinNeed(const float *pin)
{
	return pin[1] == PHYSMODE_AG || SV_PMSrcVer(pin) >= 10 ? SV_PMPinNames(pin) : SV_PMPIN_COUNT_PRE882;
}

void SV_PMPinFill(float *v)
{
	float *o = v;
	*o++ = movevars.sourceversion;	*o++ = movevars.physicsmode;	*o++ = pmove.pm_type;	*o++ = sv.gamespeed;
	*o++ = pmove.player_mins[0];	*o++ = pmove.player_mins[1];
	*o++ = pmove.player_maxs[0];	*o++ = pmove.player_maxs[1];	*o++ = pmove.capsule;
	*o++ = sv_maxvelocity.value;	*o++ = pm_trisoup_bevels.value;	*o++ = pm_rotatedboxhulls.value;	*o++ = pm_portalcsg_scanall.value;
	*o++ = movevars.gravity;	*o++ = movevars.stopspeed;	*o++ = movevars.maxspeed;	*o++ = movevars.spectatormaxspeed;
	*o++ = movevars.accelerate;	*o++ = movevars.airaccelerate;	*o++ = movevars.wateraccelerate;	*o++ = movevars.friction;
	*o++ = movevars.waterfriction;	*o++ = movevars.flyfriction;	*o++ = movevars.entgravity;	*o++ = movevars.bunnyspeedcap;
	*o++ = movevars.watersinkspeed;	*o++ = movevars.ktjump;	*o++ = movevars.edgefriction;	*o++ = movevars.walljump;
	*o++ = movevars.slidefix;	*o++ = movevars.airstep;	*o++ = movevars.pground;	*o++ = movevars.stepdown;
	*o++ = movevars.slidyslopes;	*o++ = movevars.autobunny;	*o++ = movevars.bunnyfriction;	*o++ = movevars.stepheight;
	*o++ = movevars.ticrate;	*o++ = movevars.maxairspeed;	*o++ = movevars.jumpvelocity;	*o++ = movevars.standablenormal;
	*o++ = movevars.bounce;	*o++ = movevars.maxvelocity;	*o++ = movevars.standheight;	*o++ = movevars.duckheight;
	*o++ = movevars.duckspeed;	*o++ = movevars.viewheight;	*o++ = movevars.duckviewheight;	*o++ = movevars.noclipspeed;
	*o++ = movevars.stamina;	*o++ = movevars.staminajumpcost;	*o++ = movevars.staminalandcost;	*o++ = movevars.staminarecovery;
	*o++ = movevars.normalizejump;	*o++ = movevars.jumpaddrise;	*o++ = movevars.jumpzoffset;	*o++ = movevars.walkspeed;
	*o++ = movevars.groundtracedist;	*o++ = movevars.bumpcount;	*o++ = movevars.snaptoground;	*o++ = movevars.groundquadrants;
	*o++ = movevars.fixslopes;	*o++ = movevars.fixedges;	*o++ = movevars.fixrampbugs;	*o++ = movevars.rampretrace;
	*o++ = movevars.viewscale;	*o++ = movevars.ladders;	*o++ = movevars.ladderdampen;	*o++ = movevars.ladderangle;
	*o++ = movevars.slide;
	*o++ = pmove.momlimit;	*o++ = pmove.momcool;	*o++ = pmove.momslide;
	*o++ = PMMover_WalkKey() ? movevars.walkkeyspeed : 0;
	*o++ = movevars.physicsmode == PHYSMODE_SOURCE && movevars.crouchroom > 0;
	if (o - v != SV_PMPIN_COUNT)
		Sys_Error("SV_PMPinFill: %i values for %i names", (int)(o - v), SV_PMPIN_COUNT);
	v[0] = SV_PMSrcVer(v);
}

//name=value, %.9g: every float32 round-trips.  Returns 0 if it would not fit.
static size_t SV_PMTokens(const char *const *names, const float *v, int n, char *out, size_t outsz)
{
	size_t len = 0;
	int i;
	for (i = 0; i < n; i++)
	{
		if (Q_snprintfz(out+len, outsz-len, "%s%s=%.9g", i?" ":"", names[i], v[i]))
			{ *out = 0; return 0; }	//truncated
		len += strlen(out+len);
	}
	return len;
}
size_t SV_PMPinText(const float *v, char *out, size_t outsz)
{
	size_t len = SV_PMTokens(sv_pmpin_names, v, SV_PMPinNames(v), out, outsz);
	if (len && v[SV_PMPIN_CROUCHROOM])
	{
		if (Q_snprintfz(out + len, outsz - len, " %s=1", sv_pmpin_names[SV_PMPIN_CROUCHROOM]))
		{
			*out = 0; return 0;
		}
		len = strlen(out);
	}
	return len;
}
size_t SV_PMStateText(const pmsourcestate_t *st, char *out, size_t outsz)
{
	static const char *names[] = {"surfacefriction", "ducktime", "ducking", "ducked",
		"msec_carry", "oldbuttons", "stamina", "rampoff", "boardcount", "rampcontact",
		"srcladder", "ladnx", "ladny", "ladnz", "landticks", "wjtime", "wjx", "wjy"};
	float v[countof(names)];
	v[0] = st->surfacefriction;	v[1] = st->ducktime;	v[2] = st->ducking;	v[3] = st->ducked;
	v[4] = st->msec_carry;	v[5] = st->oldbuttons;	v[6] = st->stamina;	v[7] = st->rampoff;
	v[8] = st->boardcount;	v[9] = st->rampcontact;	v[10] = st->srcladder;
	VectorCopy(st->srcladdernormal, v+11);
	v[14] = st->landticks;	//Patch 882
	v[15] = st->waterjumpremaining;
	Vector2Copy(st->waterjumpdir, v+16);
	{
		size_t len = SV_PMTokens(names, v, countof(names), out, outsz);
		if (len && (st->movekeys || st->movelegs))	//Patch 3045: only the new ahop has any, and only then is it said
		{
			if (Q_snprintfz(out + len, outsz - len, " mvkeys=%i mvlegs=%.9g", st->movekeys, st->movelegs))
			{
				*out = 0; return 0;
			}
			len = strlen(out);
		}
		return len;
	}
}

size_t SV_PMStateTextForModel(const pmsourcestate_t *st, int model, char *out, size_t outsz)
{
	size_t len = SV_PMStateText(st, out, outsz);
	if (!len || model != PHYSMODE_AG) return len;
	if (Q_snprintfz(out + len, outsz - len, " agwaterjump=%i", st->agwaterjump ? 1 : 0))
	{
		*out = 0; return 0;
	}
	return strlen(out);
}
qboolean SV_PMStateParseForModel(const char *text, int model, pmsourcestate_t *st)
{
	const char *p;
	char *end;
	double value;
	if (!text) return false;
	p = text;
	while ((p = strstr(p, "agwaterjump=")))
	{
		if (p == text || p[-1] == ' ') break;
		p += 12;
	}
	if (model == PHYSMODE_SOURCE) return !p && SV_PMStateParse(text, st);
	if (model != PHYSMODE_AG || !p || !SV_PMStateHasWater(text) || !SV_PMStateParse(text, st)) return false;
	value = strtod(p + 12, &end);
	if (end == p + 12 || (*end && *end != ' ') || (value != 0 && value != 1) || strstr(end, "agwaterjump=")) return false;
	st->agwaterjump = value != 0;
	return true;
}

//Chunk idx of text, split at spaces, each at most 240 chars: infokey's buffer is 256.
qboolean SV_PMTextChunk(const char *text, int idx, char *out, size_t outsz)
{
	const char *s = text, *e, *brk;
	*out = 0;
	for (;;)
	{
		if (!*s)
			return false;
		e = s;
		brk = NULL;
		while (*e && e - s < 240)
		{
			if (*e == ' ')
				brk = e;
			e++;
		}
		if (*e && brk)
			e = brk;	//cut at the last token boundary
		if (!idx--)
		{
			if ((size_t)(e - s) >= outsz)
				return false;
			memcpy(out, s, e - s);
			out[e - s] = 0;
			return true;
		}
		s = (*e == ' ') ? e+1 : e;
	}
}

/* The reader's half (pm_recsim).  Tokens matched BY NAME; returns how many of
   the table's names the text supplied (missing ones keep *v's prior value; not
   "crouchroom", which a text leaves out where it is 0: a text is always a whole one.
   It is not counted, so the count is the one SV_PMPinNeed asks for). */
int SV_PMPinParse(const char *text, float *v)
{
	int i, found = 0;
	qboolean seen[SV_PMPIN_COUNT] = {0};	//Patch 882: a repeated name counts once
	char tok[64];
	const char *s = text;
	v[SV_PMPIN_CROUCHROOM] = 0;
	while (*s)
	{
		const char *e = s, *eq;
		while (*e && *e != ' ') e++;
		if (e - s > 0 && e - s < (int)sizeof(tok))
		{
			memcpy(tok, s, e - s);
			tok[e - s] = 0;
			eq = strchr(tok, '=');
			if (eq)
				for (i = 0; i < SV_PMPIN_COUNT; i++)
					if (!strncmp(tok, sv_pmpin_names[i], eq - tok) && !sv_pmpin_names[i][eq - tok])
						{ v[i] = atof(eq + 1); found += !seen[i] && i != SV_PMPIN_CROUCHROOM; seen[i] = true; break; }
		}
		s = *e ? e + 1 : e;
	}
	return found;
}

//Patch 882: how many of the table's first `below` names the text supplies, each once -- an
//exact replay needs every name its version publishes, and later names cannot stand in for them.
int SV_PMPinNamesBelow(const char *text, int below)
{
	qboolean seen[SV_PMPIN_COUNT] = {0};
	int i, n = 0;
	char tok[64];
	const char *s = text;
	while (*s)
	{
		const char *e = s, *eq;
		while (*e && *e != ' ') e++;
		if (e - s > 0 && e - s < (int)sizeof(tok))
		{
			memcpy(tok, s, e - s);
			tok[e - s] = 0;
			eq = strchr(tok, '=');
			if (eq)
				for (i = 0; i < below && i < SV_PMPIN_COUNT; i++)
					if (!strncmp(tok, sv_pmpin_names[i], eq - tok) && !sv_pmpin_names[i][eq - tok])
						{ n += !seen[i]; seen[i] = true; break; }
		}
		s = *e ? e + 1 : e;
	}
	return n;
}

//The inverse of SV_PMPinFill, for a replay: movevars and the pmove inputs.
//gamespeed, svmaxvel and the trace cvars are the caller's (not movevars).
void SV_PMPinApply(const float *v)
{
	const float *o = v + 4;
	movevars.sourceversion = PMSRC_PINPLAYS(v[0]);
	movevars.physicsmode = v[1];	pmove.pm_type = v[2];
	pmove.player_mins[0] = *o++;	pmove.player_mins[1] = *o++;
	pmove.player_maxs[0] = *o++;	pmove.player_maxs[1] = *o++;	pmove.capsule = *o++;
	o += 4;	//svmaxvel trisoup rotboxes portalcsg
	movevars.gravity = *o++;	movevars.stopspeed = *o++;	movevars.maxspeed = *o++;	movevars.spectatormaxspeed = *o++;
	movevars.accelerate = *o++;	movevars.airaccelerate = *o++;	movevars.wateraccelerate = *o++;	movevars.friction = *o++;
	movevars.waterfriction = *o++;	movevars.flyfriction = *o++;	movevars.entgravity = *o++;	movevars.bunnyspeedcap = *o++;
	movevars.watersinkspeed = *o++;	movevars.ktjump = *o++;	movevars.edgefriction = *o++;	movevars.walljump = *o++;
	movevars.slidefix = *o++;	movevars.airstep = *o++;	movevars.pground = *o++;	movevars.stepdown = *o++;
	movevars.slidyslopes = *o++;	movevars.autobunny = *o++;	movevars.bunnyfriction = *o++;	movevars.stepheight = *o++;
	movevars.ticrate = *o++;	movevars.maxairspeed = *o++;	movevars.jumpvelocity = *o++;	movevars.standablenormal = *o++;
	movevars.bounce = *o++;	movevars.maxvelocity = *o++;	movevars.standheight = *o++;	movevars.duckheight = *o++;
	movevars.duckspeed = *o++;	movevars.viewheight = *o++;	movevars.duckviewheight = *o++;	movevars.noclipspeed = *o++;
	movevars.stamina = *o++;	movevars.staminajumpcost = *o++;	movevars.staminalandcost = *o++;	movevars.staminarecovery = *o++;
	movevars.normalizejump = *o++;	movevars.jumpaddrise = *o++;	movevars.jumpzoffset = *o++;	movevars.walkspeed = *o++;
	movevars.groundtracedist = *o++;	movevars.bumpcount = *o++;	movevars.snaptoground = *o++;	movevars.groundquadrants = *o++;
	movevars.fixslopes = *o++;	movevars.fixedges = *o++;	movevars.fixrampbugs = *o++;	movevars.rampretrace = *o++;
	movevars.viewscale = *o++;	movevars.ladders = *o++;	movevars.ladderdampen = *o++;	movevars.ladderangle = *o++;
	movevars.slide = *o++;
	//Patch 882: bounded as SV_RunCmd bounds them; a file's float is not trusted to cast
	pmove.momlimit = (o[0] > 0 && o[0] < 512) ? (int)o[0] : 0;	o++;
	pmove.momcool = (o[0] > 0 && o[0] <= 60) ? o[0] : 0;	o++;
	pmove.momslide = (o[0] > 0 && o[0] < 16) ? (int)o[0] : 0;	o++;
	movevars.walkkeyspeed = (o[0] > 0 && o[0] < 100) ? o[0] : 0;	o++;
	movevars.crouchroom = o[0] > 0;	o++;
	if (o - v != SV_PMPIN_COUNT)
		Sys_Error("SV_PMPinApply: %i values for %i names", (int)(o - v), SV_PMPIN_COUNT);
	//Patch 1589: a pin names no profile; a live server's own must not reach a replay.
	movevars.agprofile = 0;
	movevars.profilekind = PMPROFILE_NONE;
}

//Patch 882: does a state text carry landticks (required for an exact replay at mover 10)?
qboolean SV_PMStateHasLand(const char *text)
{
	const char *p = text;
	while ((p = strstr(p, "landticks=")))
	{
		if (p == text || p[-1] == ' ')
			return true;
		p += 10;
	}
	return false;
}

//P916: old seeds omit the assist entirely; v11 must carry all three values.
qboolean SV_PMStateHasWater(const char *text)
{
	const char *names[] = {"wjtime=", "wjx=", "wjy="};
	int i;
	for (i = 0; i < countof(names); i++)
	{
		const char *p = text;
		while ((p = strstr(p, names[i])))
		{
			if (p == text || p[-1] == ' ')
				break;
			p += strlen(names[i]);
		}
		if (!p)
			return false;
	}
	return true;
}

//The Source movement's carried state from SV_PMStateText's tokens; false if any is missing.
qboolean SV_PMStateParse(const char *text, pmsourcestate_t *st)
{
	static const char *names[] = {"surfacefriction", "ducktime", "ducking", "ducked",
		"msec_carry", "oldbuttons", "stamina", "rampoff", "boardcount", "rampcontact",
		"srcladder", "ladnx", "ladny", "ladnz"};
	float v[countof(names)];
	int i, found = 0;
	for (i = 0; i < (int)countof(names); i++)
	{
		const char *p = text;
		size_t n = strlen(names[i]);
		v[i] = 0;
		while ((p = strstr(p, names[i])))
		{
			if ((p == text || p[-1] == ' ') && p[n] == '=')
				{ v[i] = atof(p + n + 1); found++; break; }
			p += n;
		}
	}
	memset(st, 0, sizeof(*st));
	st->surfacefriction = v[0];	st->ducktime = v[1];	st->ducking = v[2] != 0;	st->ducked = v[3] != 0;
	st->msec_carry = v[4];	st->oldbuttons = v[5];	st->stamina = v[6];	st->rampoff = v[7];
	st->boardcount = v[8];	st->rampcontact = v[9];	st->srcladder = v[10] != 0;
	VectorCopy(v+11, st->srcladdernormal);
	//Patch 882: optional -- a state from before it has no cooldown to honour.
	st->landticks = PMLIM_LANDMAX;
	{
		const char *p = text;
		while ((p = strstr(p, "landticks=")))
		{
			if (p == text || p[-1] == ' ')
			{
				char *end;
				double lt = strtod(p + 10, &end);
				if (end == p + 10 || (*end && *end != ' ' && *end != '\r' && *end != '\n') ||
					!(lt >= 0 && lt <= PMLIM_LANDMAX))
					return false;	//present and unreadable: the state is not known
				st->landticks = (int)lt;
				break;
			}
			p += 10;
		}
	}
	{
		const char *waternames[] = {"wjtime=", "wjx=", "wjy="};
		float w[3] = {0, 0, 0};
		int present = 0;
		for (i = 0; i < countof(waternames); i++)
		{
			const char *p = text;
			size_t n = strlen(waternames[i]);
			while ((p = strstr(p, waternames[i])))
			{
				if (p == text || p[-1] == ' ')
				{
					char *end;
					double val = strtod(p+n, &end);
					w[i] = val;
					if (end == p+n || (*end && *end != ' ' && *end != '\r' && *end != '\n') ||
						IS_NAN(w[i]) || (i == 0 ? (w[i] < 0 || w[i] > 2) : fabs(w[i]) > 50))
						return false;
					present++;
					break;
				}
				p += n;
			}
		}
		if (present && present != 3)
			return false;
		st->waterjumpremaining = w[0];
		Vector2Copy(w+1, st->waterjumpdir);
	}
	{	//Patch 3045: absent is 0, as in every state from before it. One without the other is not known.
		const char *keynames[] = {"mvkeys=", "mvlegs="};
		int present = 0;
		for (i = 0; i < countof(keynames); i++)
		{
			const char *p = text;
			size_t n = strlen(keynames[i]);
			while ((p = strstr(p, keynames[i])))
			{
				if (p == text || p[-1] == ' ')
				{
					char *end;
					double val = strtod(p+n, &end);
					if (end == p+n || (*end && *end != ' ' && *end != '\r' && *end != '\n') ||
						!(val >= 0 && val <= (i ? PMLEGS_MAX : PMKEYS_ALL)) || (!i && val != (int)val))
						return false;
					if (i)
						st->movelegs = val;
					else
						st->movekeys = (int)val;
					present++;
					break;
				}
				p += n;
			}
		}
		if (present && present != 2)
			return false;
	}
	return found == (int)countof(names);
}

//FNV-1a over the physent list AddAllLinksToPmove built (the world, [0], is fixed),
//field by field so struct padding cannot enter it.  Folded to 24 bits: QC floats.
unsigned int SV_PhysentDigest(void)
{
	unsigned int h = 2166136261u;
	int i;
#define PD(p,n) do { const qbyte *b_ = (const qbyte*)(p); size_t n_ = (n); while (n_--) { h ^= *b_++; h *= 16777619u; } } while(0)
	PD(&pmove.onladder, sizeof(pmove.onladder));
	for (i = 1; i < pmove.numphysent; i++)
	{
		const physent_t *pe = &pmove.physents[i];
		const char *mn = pe->model ? pe->model->name : "";
		/* Patch 352: numbered from the first non-client edict, not absolutely --
		   map entities follow the reserved player slots (32 on a lobby, 2 by
		   default), and a digest that changes with the slot count checks nothing. */
		{
			unsigned int rel = pe->info > (unsigned int)sv.allocated_client_slots
			                 ? pe->info - sv.allocated_client_slots : (pe->info | 0x80000000u);
			PD(&rel, sizeof(rel));
		}
		PD(&pe->nonsolid, 1);	PD(&pe->isportal, 1);	PD(&pe->slideflags, 1);
		if (movevars.physicsmode == PHYSMODE_SOURCE && movevars.sourceversion >= 4 && pe->isportal)
		{
			PD(pe->portalhalf, sizeof(pe->portalhalf));
			PD(pe->portaltransform, sizeof(pe->portaltransform));
		}
		PD(&pe->forcecontentsmask, sizeof(pe->forcecontentsmask));
		PD(pe->origin, sizeof(vec3_t));	PD(pe->angles, sizeof(vec3_t));
		PD(pe->mins, sizeof(vec3_t));	PD(pe->maxs, sizeof(vec3_t));
		PD(&pe->scale, sizeof(pe->scale));
		PD(mn, strlen(mn));
	}
#undef PD
	return (h ^ (h >> 24)) & 0xffffff;
}

void QDECL SV_NQPhysicsUpdate(cvar_t *var, char *oldvalue)
{
	unsigned int i;
	if (svs.gametype != GT_PROGS)
		var->ival = 0;	//nope, not a thing.
	else
	{
		if (!strcmp(var->string, "auto") || !strcmp(var->string, ""))
		{	//prediction requires nq physics, so use it by default in multiplayer.
			if ((svprogfuncs&&PR_FindFunction(svprogfuncs, "SV_RunClientCommand", PR_ANY)))
				var->ival = 0;	//mods that use explicit custom player physics/pred ALWAYS want qw-like physics (just hope noone forces it off)
			else if ((svprogfuncs&&PR_FindFunction(svprogfuncs, "SV_PlayerPhysics", PR_ANY)))
				var->ival = 1;	//DP mods wanting DP's weird physics also suffer NQ behaviours
			else if (	progstype <= PROG_QW ||	//none or qw use qw physics by default
					(!isDedicated &&  sv.allocated_client_slots > 1))	//multiplayer dedicated servers use qw physics for nq mods too. server admins are expected to be able to spend a little more time to configure things properly.
				var->ival = 0;
			else
				var->ival = 1;
		}
	}
	// P1055: world-frame physics bypasses command admission, even without a
	// new client packet. Do not leave cached readiness or a live grant behind.
	if (var->ival && sv.state == ss_active)
		for (i = 0; i < sv.allocated_client_slots; ++i)
			SV_TASInvalidate(&svs.clients[i]);
}

extern cvar_t dpcompat_nopreparse;
#ifdef SERVERONLY
cvar_t	cl_rollspeed = CVAR("cl_rollspeed", "200");
cvar_t	cl_rollangle = CVAR("cl_rollangle", "2.0");
#else
extern cvar_t	cl_rollspeed;
extern cvar_t	cl_rollangle;
#endif
cvar_t	sv_spectalk	= CVAR("sv_spectalk", "1");

#define nqcompat_spawnbeforeready 1

cvar_t	sv_mapcheck	= CVAR("sv_mapcheck", "1");

cvar_t	sv_fullredirect = CVARD("sv_fullredirect", "", "This is the ip:port to redirect players to when the server is full");
cvar_t	sv_antilag			= CVARFD("sv_antilag", "", CVAR_SERVERINFO, "Attempt to backdate impacts to compensate for lag via the MOVE_ANTILAG feature.\n0=completely off.\n1=mod-controlled (default).\n2=forced, which might break certain uses of traceline.\n3=Also attempt to recalculate trace start positions to avoid lagged knockbacks.");
cvar_t	sv_antilag_frac		= CVARF("sv_antilag_frac", "", CVAR_SERVERINFO);
cvar_t	sv_showpredloss		= CVARD("sv_showpredloss", "0", "Print messages whenever input frames are ignored or forced serverside, to prevent speedcheats or hover cheats. Any such prints will be accompanied by prediction misses in the named client.");
#ifndef NEWSPEEDCHEATPROT
cvar_t	sv_cheatpc				= CVARD("sv_cheatpc", "125", "If the client tried to claim more than this percentage of time within any speed-cheat period, the client will be deemed to have cheated.");
cvar_t	sv_cheatspeedchecktime	= CVARD("sv_cheatspeedchecktime", "30", "The interval between each speed-cheat check.");
#endif
cvar_t	sv_tickparts			= CVARFD("sv_tickparts", "1", CVAR_SERVERINFO, "Server setting: process player input one movement tick at a time so triggers and recording act on every tick. 0 off, 1 on.");
cvar_t	sv_playermodelchecks	= CVAR("sv_playermodelchecks", "0");
cvar_t	sv_ping_ignorepl		= CVARD("sv_ping_ignorepl", "0", "If 1, ping times reported for players will ignore the effects of packetloss on ping times. 0 is slightly more honest, but less useful for connection diagnosis.");
cvar_t	sv_protocol_nq			= CVARD("sv_protocol_nq", "", "Specifies the default protocol to use for new NQ clients. This is only relevent for clients that do not report their supported protocols. Supported values are\n0 = autodetect\n15 = vanilla\n666 = fitzquake\n999 = rmq protocol\nThe sv_bigcoords cvar forces upgrades as required.");

cvar_t	sv_minpitch		 = CVARAFD("minpitch", "",	"sv_minpitch", CVAR_SERVERINFO, "Assumed to be -70");
cvar_t	sv_maxpitch		 = CVARAFD("maxpitch", "",	"sv_maxpitch", CVAR_SERVERINFO, "Assumed to be 80");

cvar_t	sv_cmdlikercon	= CVAR("sv_cmdlikercon", "0");	//set to 1 to allow a password of username:password instead of the correct rcon password.
cvar_t cmd_allowaccess	= CVAR("cmd_allowaccess", "0");	//set to 1 to allow cmd to execute console commands on the server.
cvar_t cmd_gamecodelevel	= CVARF("cmd_gamecodelevel", STRINGIFY(RESTRICT_LOCAL), CVAR_NOTFROMSERVER);	//execution level which gamecode is told about (for unrecognised commands)

cvar_t	sv_pure	= CVARFD("sv_pure", "", CVAR_SERVERINFO, "The most evil cvar in the world, many clients will ignore this.\n0=standard quake rules.\n1=clients should prefer files within packages present on the server.\n2=clients should use *only* files within packages present on the server.\nDue to quake 1.01/1.06 differences, a setting of 2 only works in total conversions.");
cvar_t	sv_nqplayerphysics	= CVARAFCD("sv_nqplayerphysics", "auto", "sv_nomsec", CVAR_ARCHIVE, SV_NQPhysicsUpdate, "Disable player prediction and run NQ-style player physics instead. This can be used for compatibility with mods that expect exact behaviour. A value of 2 will not block prediction, and may be juddery/jerky/swimmy.");

#ifdef HAVE_LEGACY
static cvar_t	sv_brokenmovetypes	= CVARD("sv_brokenmovetypes", "0", "Emulate vanilla quakeworld by forcing MOVETYPE_WALK on all players. Shouldn't be used for any games other than QuakeWorld.");
cvar_t pext_ezquake_nochunks	= CVARD("pext_ezquake_nochunks", "0", "Prevents ezquake clients from being able to use the chunked download extension. This sidesteps numerous ezquake issues, and will make downloads slower but more robust.");
cvar_t pext_ezquake_verfortrans	= CVARD("pext_ezquake_verfortrans", "7088"/*Reki's revision at least*/, "ezQuake does not implement PEXT_TRANS properly. This is the version of ezquake required for PEXT_TRANS to be allowed. This was still broken when I wrote this description, hence the large value.");
#endif

cvar_t	sv_chatfilter	= CVAR("sv_chatfilter", "0");

cvar_t	sv_floodprotect				= CVAR("sv_floodprotect", "1");
cvar_t	sv_floodprotect_messages	= CVAR("sv_floodprotect_messages", "4");
cvar_t	sv_floodprotect_interval	= CVAR("sv_floodprotect_interval", "4");
cvar_t  sv_floodprotect_silencetime	= CVAR("sv_floodprotect_silencetime", "10");
cvar_t	sv_floodprotect_suicide		= CVAR("sv_floodprotect_suicide", "1");
cvar_t	sv_floodprotect_sendmessage	= CVARAF("sv_floodprotect_sendmessage", "",
											 "floodprotmsg", 0);

cvar_t	votelevel	= CVARD("votelevel", "0", "This is the restriction level of commands that players may vote for. You can reconfigure commands, cvars, or aliases individually. Additionally, aliases can be configured via aliaslevel to be executed at a different level from their restriction level. This can be used to indirectly allow voting for 'map dm4' for instance, without allowing people to vote for every map.");
cvar_t	voteminimum	= CVARD("voteminimum", "4", "At least this many players must vote the same way for the vote to pass.");
cvar_t	votepercent	= CVARD("votepercent", "-1", "At least this percentage of players must vote the same way for the vote to pass.");
cvar_t	votetime	= CVARD("votetime", "10", "Votes will be discarded after this many minutes");

cvar_t	pr_allowbutton1 = CVARFD("pr_allowbutton1", "1", CVAR_MAPLATCH, "The button1 field is believed to have been intended to work with the +use command, but it was never hooked up. In NetQuake, this field was often repurposed for other things as it was not otherwise used (and cannot be removed without breaking the crc), while third-party QuakeWorld engines did decide to implement it as believed was intended. As a result, this cvar only applies to QuakeWorld mods and a value of 1 is only likely to cause issues with NQ mods that were ported to QW.");
extern cvar_t sv_minping;


extern cvar_t	pm_bunnyspeedcap;
extern cvar_t	pm_ktjump;
extern cvar_t	pm_slidefix;
extern cvar_t	pm_slidyslopes;
extern cvar_t	pm_bunnyfriction;
extern cvar_t	pm_autobunny;
extern cvar_t	pm_airstep;
extern cvar_t	pm_pground;
extern cvar_t	pm_stepdown;
extern cvar_t	pm_walljump;
extern cvar_t	pm_watersinkspeed;
extern cvar_t	pm_flyfriction;
extern cvar_t	pm_edgefriction;
extern cvar_t	sv_stopspeed, sv_accelerate, sv_airaccelerate, sv_wateraccelerate, sv_friction, sv_waterfriction;
cvar_t sv_pushplayers = CVAR("sv_pushplayers", "0");

//yes, realip cvars need to be fully initialised or realip will be disabled
cvar_t sv_getrealip = CVARD("sv_getrealip", "0", "Attempt to obtain a more reliable IP for clients, rather than just their proxy.\n0: Don't attempt.\n1: Unreliable checks.\n2: Validate if possible.\n3: Mandatory validation.");
cvar_t sv_realip_kick = CVARD("sv_realip_kick", "0", "Kicks clients if their realip could not be validated to the level specified by sv_getrealip.");
cvar_t sv_realiphostname_ipv4 = CVARD("sv_realiphostname_ipv4", "", "This is the server's public ip:port. This is needed for realip to work when the autodetected/local ip is not globally routable");
cvar_t sv_realiphostname_ipv6 = CVARD("sv_realiphostname_ipv6", "", "This is the server's public ip:port. This is needed for realip to work when the autodetected/local ip is not globally routable");
cvar_t sv_realip_timeout = CVAR("sv_realip_timeout", "10");

cvar_t sv_userinfo_keylimit = CVARD("sv_userinfo_keylimit", "128", "This is the maximum number of userinfo keys each user may create.");
cvar_t sv_userinfo_bytelimit = CVARD("sv_userinfo_bytelimit", "8192", "This is the maximum number of bytes that may be stored into each user's userinfo. Note that this includes key names too.");

#ifdef VOICECHAT
cvar_t sv_voip = CVARD("sv_voip", "1", "Enable reception of voice packets.");
cvar_t sv_voip_record = CVARD("sv_voip_record", "0", "Record voicechat into mvds. Requires player support. 0=noone, 1=everyone, 2=spectators only");
cvar_t sv_voip_echo = CVARD("sv_voip_echo", "0", "Echo voice packets back to their sender, a debug/test setting.");
#endif

char sv_votinggroup[] = "server voting";


extern char cvargroup_serverpermissions[];
extern char cvargroup_serverinfo[];
extern char cvargroup_serverphysics[];
extern char cvargroup_servercontrol[];

extern cvar_t pausable;

/*
============================================================

USER STRINGCMD EXECUTION

host_client and sv_player will be valid.
============================================================
*/

qboolean SV_CheckRealIP(client_t *client, qboolean force)
{
	//returns true if they have a real ip
	char *serverip;
	char *msg;

	if (sv_getrealip.value <= client->realip_status || sv_getrealip.value > 3)
		return true;

	if (client->netchan.remote_address.type == NA_LOOPBACK)
		return true;	//the loopback client doesn't have to pass realip checks

	if (client->realip_status == 3)
		return true;	//we know that the ip is authentic
	if (client->realip_status == 2)
	{
		SV_PrintToClient(client, PRINT_HIGH, "Couldn't verify your real ip\n");
		return true;	//client doesn't support certainty.
	}
	if (client->realip_status == -1)
		return true;	//this client timed out.

	//if they're using some weird protocol just give up right away.
	if (realtime - client->connection_started > sv_realip_timeout.value ||
		client->netchan.remote_address.prot != NP_DGRAM || !(
		(client->netchan.remote_address.type == NA_IP&&*sv_realiphostname_ipv4.string) ||
		(client->netchan.remote_address.type == NA_IPV6&&sv_realiphostname_ipv6.string)))
	{
		if (client->realip_status > 0)
			SV_PrintToClient(client, PRINT_HIGH, "Couldn't verify your real ip\n");
		else
			SV_PrintToClient(client, PRINT_HIGH, "Couldn't determine your real ip\n");
		if (sv_realip_kick.value > host_client->realip_status)
		{
			client->drop = true;
			return false;
		}
		if (!client->realip_status)
			client->realip_status = -1;
		return true;
	}


	if (client->realip_status == 1)
	{
		msg = va("\xff\xff\xff\xff%c %i", A2A_PING, client->realip_ping);
		NET_SendPacket(svs.sockets, strlen(msg), msg, &client->realip);
	}
	else
	{
		if (client->netchan.remote_address.type == NA_IPV6)
		{
			serverip = sv_realiphostname_ipv6.string;
//			serverip = NET_AdrToString (net_local_sv_ip6adr);
		}
		else
		{
			serverip = sv_realiphostname_ipv4.string;
//			serverip = NET_AdrToString (net_local_sv_ipadr);
		}

		if (!*serverip)
		{
			Con_Printf("realip not fully configured\n");
			client->realip_status = -1;
			return true;
		}

		ClientReliableWrite_Begin(client, svc_stufftext, 256);
		ClientReliableWrite_String(client, va("packet %s \"realip %i %i\"\n", serverip, (int)(client-svs.clients), client->realip_num));
	}
	return false;
}

/*
================
SV_New_f

Sends the first message from the server to a connected client.
This will be sent on the initial connection and upon each server load.
================
*/
void SV_New_f (void)
{
	char		*gamedir;
	int			playernum;
	int splitnum;
	client_t *split;
	unsigned int fteext1, fteext2, ezext1, vers;	//reported to client

	{	//Patch 1589: an older client would refuse the identity or predict without its rules.
		const pmprofile_t *prof = PM_ProfileByIdentity(InfoBuf_ValueForKey(&svs.info, "*movementprofile"));
		if (prof && prof->since > atoi(InfoBuf_ValueForKey(&host_client->userinfo, "*pmprofile")) && prof->since > 1542)
		{
			SV_ClientPrintf(host_client, PRINT_HIGH, "The %s movement profile needs a newer client.\n", prof->selector);
			SV_DropClient(host_client);
			return;
		}
		//Patch 1591: an older AG mover never autohops, so it would mispredict every held-jump landing.
		if (prof && PM_ProfileGoldSrc(prof->kind) && pm_autobunny.value &&
			atoi(InfoBuf_ValueForKey(&host_client->userinfo, "*pmprofile")) < PMAG_AUTOHOPVERSION)
		{
			SV_ClientPrintf(host_client, PRINT_HIGH, "The %s movement profile needs a newer client (autohop).\n", prof->selector);
			SV_DropClient(host_client);
			return;
		}
	}
	// A version pin tells a client what to predict, not whether it knows how.
	if (movevars.physicsmode == PHYSMODE_SOURCE && SV_SourceVersion() >= 24 && !PMSRC_IS_TRIAL(SV_SourceVersion()) &&
		atoi(InfoBuf_ValueForKey(&host_client->userinfo, "*pmsource")) < SV_SourceVersion())
	{
		if (SV_SourceVersion() == 24)
			SV_ClientPrintf(host_client, PRINT_HIGH, "Surf movement 24 requires an updated World of Surf client. Please update and reconnect.\n");
		else	//Patch 3042. The words are for a game up to 0.2.21: it looks for an update when it starts, at the title screen every ten minutes only.
			SV_ClientPrintf(host_client, PRINT_HIGH, "This server has the new player movement (%i), and your World of Surf is too old for it. Restart the game so that it updates itself, then join again. If you turned updates off: F2, Updates.\n", SV_SourceVersion());
		SV_DropClient(host_client);
		return;
	}
	//Patch 3042: the new movement on trial; both sides must be builds of the same trial.
	if (SV_MoverTrialOn() &&
		(atoi(InfoBuf_ValueForKey(&host_client->userinfo, "*pmtrial")) != PMSRC_TRIAL_BASE ||
		 (SV_SourceVersion() == PMSRC_TRIAL_LIP && strcmp(InfoBuf_ValueForKey(&host_client->userinfo, "*pmlip"), STRINGIFY(PMSRC_TRIAL_LIP)))))
	{
		SV_ClientPrintf(host_client, PRINT_HIGH, "This server tries out a new movement. It needs the same test build as the server's.\n");
		SV_DropClient(host_client);
		return;
	}
	if (movevars.physicsmode == PHYSMODE_AG &&
		strcmp(InfoBuf_ValueForKey(&host_client->userinfo, "*agmove"), "1"))
	{
		SV_ClientPrintf(host_client, PRINT_HIGH, "Experimental AG movement requires an AG-v1 capable client.\n");
		SV_DropClient(host_client);
		return;
	}
	if (host_client->state == cs_spawned)
		return;	//they're already playing, so don't change anything.

	host_client->prespawn_stage = PRESPAWN_INVALID;
	host_client->prespawn_idx = 0;
	host_client->spawnfinished = false;

	host_client->isindependant = false;

	if (host_client->redirect)
	{
		if (host_client->redirect == 1)
		{
			char *msg = va("connect \"%s\"\n", sv_fullredirect.string);
			ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(msg));
			ClientReliableWrite_String (host_client, msg);
		}
		return;
	}
	else
	{
		const char *srv = InfoBuf_ValueForKey(&host_client->userinfo, "*redirect");
		if (*srv)
		{
			char *msg = va("connect \"%s\"\n", srv);
			ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(msg));
			ClientReliableWrite_String (host_client, msg);
			return;
		}
	}

	if (dpcompat_nopreparse.ival && progstype != PROG_QW)
	{
		SV_PrintToClient(host_client, PRINT_HIGH, "This server has network preparsing disabled, and thus only supports NetQuake clients\n");
		Con_Printf("%s was not using NQ protocols\n", host_client->name);
		host_client->drop = true;
		return;
	}

	if (!host_client->pextknown && host_client->zquake_extensions && host_client->netchan.remote_address.type != NA_LOOPBACK)
	{
		char *msg = "cmd pext\n";
		ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(msg));
		ClientReliableWrite_String (host_client, msg);
		return;
	}
	host_client->pextknown = true;

	gamedir = InfoBuf_ValueForKey (&svs.info, "*gamedir");
	if (!gamedir[0])
	{
		if (ISQWCLIENT(host_client) || ISQ2CLIENT(host_client))
			gamedir = FS_GetGamedir(true);
		else
			gamedir = "";
	}

	fteext1 = host_client->fteprotocolextensions;
	fteext2 = host_client->fteprotocolextensions2;
	ezext1 = host_client->ezprotocolextensions1;

	if (ISQ2CLIENT(host_client))
	{
		if (host_client->protocol==SCP_QUAKE2EX)
		{
//			if (svs.netprim.coordtype == COORDTYPE_FLOAT_32)
				vers = PROTOCOL_VERSION_Q2EX;
//			else
//				vers = PROTOCOL_VERSION_Q2EXDEMO;	//has some explicitly bigger sizes without using generic primatives.
		}
		else
			vers = PROTOCOL_VERSION_Q2;
	}
	else
		vers = PROTOCOL_VERSION_QW;

	switch(svs.netprim.coordtype)
	{
	case COORDTYPE_FLOAT_32:
		if (host_client->protocol==SCP_QUAKE2EX)
			fteext1 &= ~PEXT_FLOATCOORDS;
		else
		{
			fteext1 |= PEXT_FLOATCOORDS;
			ezext1 &= ~EZPEXT1_FLOATENTCOORDS; //redundant.
			if (!(host_client->fteprotocolextensions & PEXT_FLOATCOORDS))
			{
				SV_ClientPrintf(host_client, 2, "\nForcing bigcoords.\nIf this doesn't work, please update your engine\n");
				host_client->fteprotocolextensions |= PEXT_FLOATCOORDS;
//				Con_Printf("%s does not support bigcoords\n", host_client->name);
//				host_client->drop = true;
//				return;
			}
		}
		break;
	case COORDTYPE_FIXED_13_3:
		fteext1 &= ~PEXT_FLOATCOORDS;
		break;
	default:
		SV_ClientPrintf(host_client, 2, "Unsupported coord type\n");
		Con_Printf("%s unsupported coord type\n", host_client->name);
		host_client->drop = true;
		return;
	}
	fteext2 &= ~PEXT2_STUNAWARE;	//don't complicate demos.

	ClientReliableCheckBlock(host_client, 800);	//okay, so it might be longer, but I'm too lazy to work out the real size.

	// send the serverdata
	ClientReliableWrite_Byte (host_client, ISQ2CLIENT(host_client)?svcq2_serverdata:svc_serverdata);
	if (fteext1)//let the client know
	{
		ClientReliableWrite_Long (host_client, PROTOCOL_VERSION_FTE1);
		ClientReliableWrite_Long (host_client, fteext1);
	}
	if (fteext2)//let the client know
	{
		ClientReliableWrite_Long (host_client, PROTOCOL_VERSION_FTE2);
		ClientReliableWrite_Long (host_client, fteext2);
	}
	if (ezext1)//let the client know
	{
		ClientReliableWrite_Long (host_client, PROTOCOL_VERSION_EZQUAKE1);
		ClientReliableWrite_Long (host_client, ezext1);
	}
	ClientReliableWrite_Long (host_client, vers);
	ClientReliableWrite_Long (host_client, svs.spawncount);
	if (ISQ2CLIENT(host_client))
	{
		ClientReliableWrite_Byte (host_client, 0);	//demo mode.
		if (host_client->protocol==SCP_QUAKE2EX)
			ClientReliableWrite_Byte (host_client, 10);	//tick rate.
	}
	ClientReliableWrite_String (host_client, gamedir);

	if (fteext2 & PEXT2_MAXPLAYERS)
	{
		/*is this a sane way to do it? or should we split the spectator thing off entirely?*/
		ClientReliableWrite_Byte (host_client, sv.allocated_client_slots);
		splitnum = 0;
		for (split = host_client, splitnum = 0; split; split = split->controlled)
			splitnum++;
		if (fteext2 & PEXT2_VRINPUTS)
			ClientReliableWrite_Byte (host_client, splitnum);
		else
			ClientReliableWrite_Byte (host_client, (host_client->spectator?128:0) | splitnum); //read each player's userinfo to see if its a spectator or not. this hint is merely a cheat.
		for (split = host_client; split; split = split->controlled)
		{
			playernum = split - svs.clients;// NUM_FOR_EDICT(svprogfuncs, split->edict)-1;
			if (ISQ2CLIENT(host_client) && sv.state == ss_cinematic)
				playernum = -1;
			ClientReliableWrite_Byte (host_client, playernum);

			split->state = cs_connected;
		#ifdef SVRANKING
			split->stats_started = realtime;
		#endif
		}
	}
	else
	{
		if (host_client->protocol==SCP_QUAKE2EX)
		{	//let it know how many to expect
			for (split = host_client, splitnum=0; split; split = split->controlled)
				splitnum++;

			if (splitnum != 1)
			{
				ClientReliableWrite_Short (host_client, -2);
				ClientReliableWrite_Short (host_client, splitnum);
			}
		}

		splitnum = 0;
		for (split = host_client; split; split = split->controlled)
		{
			switch(svs.gametype)
			{
	#ifdef HLSERVER
			case GT_HALFLIFE:
				playernum = split - svs.clients;
				break;
	#endif
	#ifdef Q2SERVER
			case GT_QUAKE2:
				playernum = Q2NUM_FOR_EDICT(split->q2edict)-1;
				break;
	#endif
			default:
				playernum = NUM_FOR_EDICT(svprogfuncs, split->edict)-1;
			}
	#ifdef SERVER_DEMO_PLAYBACK
			if (sv.demostate)
			{
				playernum = (MAX_CLIENTS-1-splitnum)|128;
			}
			else
	#endif
				if (split->spectator)
				playernum |= 128;

			split->state = cs_connected;
		#ifdef SVRANKING
			split->stats_started = realtime;
		#endif
			splitnum++;

			if (ISQ2CLIENT(host_client))
			{
				if (sv.state == ss_cinematic)
					playernum = -1;
				ClientReliableWrite_Short (host_client, playernum);
				if (host_client->protocol!=SCP_QUAKE2EX)
					break;
			}
			else
				ClientReliableWrite_Byte (host_client, playernum);
		}

		if (!ISQ2CLIENT(host_client))
		{
			if (host_client->fteprotocolextensions & PEXT_SPLITSCREEN)
				ClientReliableWrite_Byte (host_client, 128);
		}
	}

	// send full levelname
#ifdef SERVER_DEMO_PLAYBACK
	if (sv.demostatevalid)
		ClientReliableWrite_String (host_client, sv.demfullmapname);
	else
#endif
		ClientReliableWrite_String (host_client, sv.mapname);

	//
	// game server
	//
#ifdef Q2SERVER
	if (ISQ2CLIENT(host_client))
	{
		if (sv.state != ss_cinematic)
		{
//			host_client->q2edict = Q2NUM_FOR_EDICT(split->q2edict)-1;
			memset (&host_client->lastcmd, 0, sizeof(host_client->lastcmd));

			// begin fetching configstrings
			ClientReliableWrite_Byte (host_client, svcq2_stufftext);
			ClientReliableWrite_String (host_client, va("cmd configstrings %i 0\n",svs.spawncount) );
		}
		return;
	}
#endif
	// send the movevars
	ClientReliableWrite_Float(host_client, movevars.gravity);
	ClientReliableWrite_Float(host_client, movevars.stopspeed);
	ClientReliableWrite_Float(host_client, movevars.maxspeed);
	ClientReliableWrite_Float(host_client, movevars.spectatormaxspeed);
	ClientReliableWrite_Float(host_client, movevars.accelerate);
	ClientReliableWrite_Float(host_client, movevars.airaccelerate);
	ClientReliableWrite_Float(host_client, movevars.wateraccelerate);
	ClientReliableWrite_Float(host_client, movevars.friction);
	ClientReliableWrite_Float(host_client, movevars.waterfriction);
	ClientReliableWrite_Float(host_client, movevars.entgravity);

	host_client->csqcactive = false;

	host_client->realip_num = rand()+(host_client->challenge<<16);
	SV_CheckRealIP(host_client, false);

	SV_LogPlayer(host_client, "new (QW)");

	if (sv.state == ss_cinematic)
	{
		char tmp[1024];
		MSG_WriteByte (&host_client->netchan.message, svc_stufftext);
		MSG_WriteString(&host_client->netchan.message, va("\nplayfilm %s\n", COM_QuotedString(svs.name, tmp, sizeof(tmp), false)));
		host_client->prespawn_stage = PRESPAWN_INVALID;
		host_client->prespawn_idx = 0;
		return;
	}

	host_client->prespawn_stage = PRESPAWN_SERVERINFO;
	host_client->prespawn_idx = 0;
}

#ifdef NQPROT
void SVNQ_New_f (void)
{
	extern cvar_t coop;
	char	message[2048];
	char	build[256], mapname[128];
	int		i;
	int		op;
	unsigned int protext1 = 0, protext2 = 0, protmain = 0, protfl = 0;
	char *protoname;
	extern cvar_t sv_listen_nq;
	const char *gamedir;
	unsigned int modelcount, soundcount;
	extern cvar_t allow_download;

	if (host_client->state == cs_spawned)
		return;	//FTESurf: they're already playing, so don't change anything (as SV_New_f).

	host_client->prespawn_stage = PRESPAWN_INVALID;
	host_client->prespawn_idx = 0;
	host_client->spawnfinished = false;

	host_client->isindependant = false;

	host_client->send_message = true;
	if (host_client->redirect)
	{
		if (host_client->redirect == 1)
		{
			char *msg = va("connect \"%s\"\n", sv_fullredirect.string);
			ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(msg));
			ClientReliableWrite_String (host_client, msg);
		}
		return;
	}
	if (host_client->drop)
		return;

	if (!host_client->pextknown && (sv_listen_nq.ival != 1||host_client->supportedprotocols&(1u<<SCP_FITZ666)) && !host_client->qex)	//1 acts as a legacy mode, used for clients that can't cope with cmd before serverdata (either because they crash out or because they refuse to send reliables until after they got the first serverdata)
	{
		if (!host_client->supportedprotocols && host_client->netchan.remote_address.type != NA_LOOPBACK)
		{	//don't override cl_loopbackprotocol's choice
			char *msg = "cmd protocols\n";
			ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(msg));
			ClientReliableWrite_String (host_client, msg);
		}
		{
			char *msg = "cmd pext\n";
			ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(msg));
			ClientReliableWrite_String (host_client, msg);
		}
		return;
	}
	else
		host_client->pextknown = true;	//just in case.

	if (dpcompat_nopreparse.ival && progstype == PROG_QW)
	{
		SV_PrintToClient(host_client, PRINT_HIGH, "This server has network preparsing disabled, and thus only supports QuakeWorld clients\n");
		Con_Printf("%s was not using QW protocols\n", host_client->name);
		host_client->drop = true;
		return;
	}

	host_client->csqcactive = false;

	protext1 = host_client->fteprotocolextensions;
	protext2 = host_client->fteprotocolextensions2;
	protmain = PROTOCOL_VERSION_NQ;
	protfl = 0;
	//force floatcoords as required.
	if (sv.nqdatagram.prim.coordtype == COORDTYPE_FLOAT_32)
		protext1 |= PEXT_FLOATCOORDS;
	else
		protext1 &= ~PEXT_FLOATCOORDS;
	protext2 &= ~PEXT2_STUNAWARE;	//always clear this, don't confuse demos.

	op = host_client->protocol;
	if (host_client->supportedprotocols)
	{
		int i;
		static const struct
		{
			int id;
			qboolean big;	//used as a filter to exclude protocols that don't match our coord+angles mode
			qboolean pextonly;
		} preferedprot[] =
		{
			//favour fitz over dp's. this is on the assumption that we can use pext stuff when both are available.
			{SCP_FITZ666, true,		true},	//actually fte+999... shh...
			{SCP_FITZ666, false,	true},	//actually fte+666.
			//next best is probably dp's stuff
			{SCP_DARKPLACES7, true},
			{SCP_DARKPLACES6, true},
			//unextended fitz is kinda lame, but has some bells on it.
			{SCP_FITZ666, true},	//actually 999... shh...
			{SCP_FITZ666, false},
			//well, we can still get bigger model/soundindexes out of this
			{SCP_BJP3, false}	//should we only use this when we have >255 models/sounds?
		};
		for (i = 0; i < countof(preferedprot); i++)
		{
			if (preferedprot[i].big == !!(protext1 & PEXT_FLOATCOORDS))
			if (!preferedprot[i].pextonly || (protext2&PEXT2_REPLACEMENTDELTAS))
			{
				if (host_client->supportedprotocols & (1u<<preferedprot[i].id))
				{
					host_client->protocol = preferedprot[i].id;
					break;
				}
			}
		}
	}

	switch(host_client->protocol)
	{
	case SCP_NETQUAKE:
	case SCP_BJP3:
	case SCP_FITZ666:
		SV_LogPlayer(host_client, "new (NQ)");
		if (host_client->protocol == SCP_FITZ666 ||
			sv.nqdatagram.prim.anglesize != 1 || sv.nqdatagram.prim.coordtype != COORDTYPE_FIXED_13_3)
		{
			protfl = ((sv.nqdatagram.prim.anglesize==2)?RMQFL_SHORTANGLE:0);
			switch(sv.nqdatagram.prim.coordtype)
			{
			case COORDTYPE_FLOAT_32:	protfl |= RMQFL_FLOATCOORD;	break;
			case COORDTYPE_FIXED_28_4:	protfl |= RMQFL_INT32COORD;	break;
			case COORDTYPE_FIXED_16_8:	protfl |= RMQFL_24BITCOORD;	break;
			case COORDTYPE_FIXED_13_3:	protfl |= 0;	break;
			default:
				host_client->drop = true;
				break;
			}
			host_client->protocol = SCP_FITZ666; /*mneh, close enough, the rmq stuff is just modifiers*/

			if (protfl)
			{
				protext1 &= ~PEXT_FLOATCOORDS;		//never report floatcoords when using rmq protocol, as the base protocol allows us to be more specific anyway.
				protmain = PROTOCOL_VERSION_RMQ;
				protoname = host_client->qex?"QE999":"RMQ";
			}
			else
			{
				protmain = PROTOCOL_VERSION_FITZ;
				protoname = host_client->qex?"QE666":"666";
			}
		}
		else if (host_client->protocol == SCP_BJP3)
		{
			protmain = PROTOCOL_VERSION_BJP3;
			protoname = "BJP3";
		}
		else
		{
			if (!host_client->supportedprotocols && !host_client->fteprotocolextensions && !host_client->fteprotocolextensions2)
			{
				for (modelcount = 1; modelcount < MAX_PRECACHE_MODELS && sv.strings.model_precache[modelcount]; modelcount++)
					;
				for (soundcount = 1; soundcount < MAX_PRECACHE_SOUNDS && sv.strings.sound_precache[soundcount]; soundcount++)
					;
				if (modelcount > 255 || soundcount > 255 || sv.world.num_edicts > 600)
				{
					Q_snprintfz (message, sizeof(message), "\x02\n"
						"!!! THIS MAP REQUIRES AN IMPROVED PROTOCOL,\n"
						"!!! BUT YOUR CLIENT DOESN'T APPEAR TO SUPPORT ANY.\n"
						"!!! EXPECT MISSING MODELS, SOUNDS, OR ENTITIES\n");
						//if you're reading this message to try to avoid your client being described as shitty, implement support for 'cmd protocol' and maybe 'cmd pext' stuffcmds.
						//simply put, I can't use 666 if I don't know that its safe to do so.
					SV_PrintToClient(host_client, PRINT_HIGH, message);
				}
			}

			host_client->protocol = SCP_NETQUAKE;	//identical other than the client->server angles
			protmain = PROTOCOL_VERSION_NQ;
			protoname = host_client->qex?"QE15":"NQ";
		}
		break;
	case SCP_DARKPLACES6:
		SV_LogPlayer(host_client, "new (DP6)");
		protmain = PROTOCOL_VERSION_DP6;
		protext1 &= ~PEXT_FLOATCOORDS;	//always enabled, try not to break things
		protext2 = host_client->fteprotocolextensions2 = host_client->fteprotocolextensions2 & ~(PEXT2_PREDINFO|PEXT2_REPLACEMENTDELTAS);	//always disabled. kinda interferes with expectations.
		protoname = "DPP6";
		break;
	case SCP_DARKPLACES7:
		SV_LogPlayer(host_client, "new (DP7)");
		protmain = PROTOCOL_VERSION_DP7;
		protext1 &= ~PEXT_FLOATCOORDS;	//always enabled, try not to break things
		protext2 = host_client->fteprotocolextensions2 = host_client->fteprotocolextensions2 & ~(PEXT2_PREDINFO|PEXT2_REPLACEMENTDELTAS);	//always disabled. kinda interferes with expectations.
		protoname = "DPP7";
		break;
	default:
		host_client->drop = true;
		protoname = "Unknown";
		break;
	}

#ifdef OFFICIAL_RELEASE
	Q_snprintfz(build, sizeof(build), "v%i.%02i", FTE_VER_MAJOR, FTE_VER_MINOR);
#elif defined(FTE_BRANCH)
	Q_snprintfz(build, sizeof(build), "Rev %s", STRINGIFY(SVNREVISION));
#elif defined(SVNREVISION)
	Q_snprintfz(build, sizeof(build), "SVN %s", STRINGIFY(SVNREVISION));
#else
	Q_snprintfz(build, sizeof(build), "%s", __DATE__);
#endif

	gamedir = InfoBuf_ValueForKey (&svs.info, "*gamedir");
	if (!gamedir[0])
	{
		gamedir = FS_GetGamedir(true);
#ifdef HAVE_LEGACY
		if (!strcmp(gamedir, "qw"))	//hack: hide the qw dir from nq clients.
			gamedir = "";
#endif
	}
	COM_FileBase(sv.modelname, mapname, sizeof(mapname));

	
	if (op != host_client->protocol)
		SV_ClientProtocolExtensionsChanged(host_client);

//	if (host_client->netchan.remote_address.type != NA_LOOPBACK) //don't display this to localhost, because its just spam at the end of the day. you don't want to see it in single player.
	{
		//note that certain clients glitch out if this does not have a trailing new line.
		//note that those clients will also glitch out from vanilla servers too.
		//vanilla prints something like: VERSION 1.08 SERVER (%i CRC)
		//which isn't all that useful. so lets customise it to advertise properly, as well as provide gamedir and map (file)name info
		if (protext2 & PEXT2_REPLACEMENTDELTAS)
		{
			Q_snprintfz (message, sizeof(message), "%c\n"DISTRIBUTION" %s - %s - %s", 2,
				build,gamedir, mapname);
		}
		else
		{
			Q_snprintfz (message, sizeof(message), "%c\n"DISTRIBUTION" (%s%s%s, %s) - %s - %s", 2,
				protoname,(protext1||(protext2&~PEXT2_VOICECHAT))?"+":"",(protext2&PEXT2_VOICECHAT)?"Voip":"",
				build,gamedir, mapname);
		}
		SV_PrintToClient(host_client, PRINT_HIGH, message);
	}

	if (host_client->protocol == SCP_DARKPLACES6 || host_client->protocol == SCP_DARKPLACES7)
	{
		char buf[1024];
		size_t sz = 0;
		char *f;
		char *csprogsname = InfoBuf_ValueForKey(&svs.info, "*csprogsname");
		if (!*csprogsname && *InfoBuf_ValueForKey(&svs.info, "*csprogs"))
			csprogsname = "csprogs.dat";

		f = *csprogsname?COM_LoadTempFile(csprogsname, 0, &sz):NULL;
		if (f)
		{
			MSG_WriteByte (&host_client->netchan.message, svc_stufftext);
			MSG_WriteString (&host_client->netchan.message, va("csqc_progname %s\n", COM_QuotedString(csprogsname, buf, sizeof(buf), false)));
			MSG_WriteByte (&host_client->netchan.message, svc_stufftext);
			MSG_WriteString (&host_client->netchan.message, va("csqc_progsize %u\n", (unsigned int)sz));
			MSG_WriteByte (&host_client->netchan.message, svc_stufftext);
			MSG_WriteString (&host_client->netchan.message, va("csqc_progcrc %i\n", CalcHashInt(&hash_crc16, f, sz)));

			MSG_WriteByte (&host_client->netchan.message, svc_stufftext);
			MSG_WriteString (&host_client->netchan.message, "cmd enablecsqc\n");
		}
		else
		{
//			MSG_WriteByte (&host_client->netchan.message, svc_stufftext);
//			MSG_WriteString (&host_client->netchan.message, "csqc_progcrc \"\"\n");
		}
	}

	if (sv.state == ss_cinematic)
	{
		MSG_WriteByte (&host_client->netchan.message, svc_stufftext);
		MSG_WriteString(&host_client->netchan.message, va("\nplayfilm %s\n", COM_QuotedString(svs.name, message, sizeof(message), false)));
		host_client->prespawn_stage = PRESPAWN_INVALID;
		host_client->prespawn_idx = 0;
		host_client->netchan.nqunreliableonly = 2;
		return;
	}

	MSG_WriteByte (&host_client->netchan.message, svc_serverdata);
	if (protext1)
	{
		MSG_WriteLong (&host_client->netchan.message, PROTOCOL_VERSION_FTE1);
		MSG_WriteLong (&host_client->netchan.message, protext1);
	}
	if (protext2)
	{
		MSG_WriteLong (&host_client->netchan.message, PROTOCOL_VERSION_FTE2);
		MSG_WriteLong (&host_client->netchan.message, protext2);
	}
	MSG_WriteLong (&host_client->netchan.message, protmain);
	if (protmain == PROTOCOL_VERSION_RMQ)
		MSG_WriteLong (&host_client->netchan.message, protfl);

	if (protext2 & PEXT2_PREDINFO)
		MSG_WriteString(&host_client->netchan.message, gamedir);
	MSG_WriteByte (&host_client->netchan.message, (sv.allocated_client_slots>host_client->max_net_clients)?host_client->max_net_clients:sv.allocated_client_slots);
	if (host_client->qex)
		MSG_WriteString(&host_client->netchan.message, gamedir);

	if (!coop.value && deathmatch.value)
		MSG_WriteByte (&host_client->netchan.message, GAME_DEATHMATCH);
	else
		MSG_WriteByte (&host_client->netchan.message, GAME_COOP);

	MSG_WriteString (&host_client->netchan.message, sv.mapname);


	if (host_client->fteprotocolextensions2)
	{	//don't bother sending much. we'll spew late precaches later.
		if (sv.strings.model_precache[1])
			MSG_WriteString (&host_client->netchan.message, sv.strings.model_precache[1]);
		MSG_WriteByte (&host_client->netchan.message, 0);	//models. worldmodel only.
		MSG_WriteByte (&host_client->netchan.message, 0);	//sounds. none at all.
	}
	else
	{
		//fixme: don't send too many models.
		for (i = 1; sv.strings.model_precache[i] ; i++)
			MSG_WriteString (&host_client->netchan.message, sv.strings.model_precache[i]);
		MSG_WriteByte (&host_client->netchan.message, 0);

		//fixme: don't send too many sounds.
		for (i = 1; sv.strings.sound_precache[i] ; i++)
			MSG_WriteString (&host_client->netchan.message, sv.strings.sound_precache[i]);
		MSG_WriteByte (&host_client->netchan.message, 0);
	}

	if (allow_download.value && (protext1||protext2||ISDPCLIENT(host_client)))
	{	//technically this is a DP extension, but is separate from actual protocols and shouldn't harm anything.
		//it is annoying to have prints about unknown commands however, hence the above pext checks (which are unfortunate).
		MSG_WriteByte (&host_client->netchan.message, svc_stufftext);
		MSG_WriteString (&host_client->netchan.message, "cl_serverextension_download 1\n");
	}

	if (host_client->qex)
	{	//FIXME: these may change mid-map.
		extern cvar_t sv_friction, sv_stopspeed, sv_maxvelocity, sv_accelerate, sv_gravity;
		unsigned int bits = QEX_GV_ALL;

		MSG_WriteByte (&host_client->netchan.message, svcqex_servervars);
		MSG_WriteULEB128 (&host_client->netchan.message, bits);
		if (bits & QEX_GV_DEATHMATCH)
			MSG_WriteByte (&host_client->netchan.message, deathmatch.ival);
		if (bits & QEX_GV_IDEALPITCHSCALE)
			MSG_WriteFloat (&host_client->netchan.message, 0);
		if (bits & QEX_GV_FRICTION)
			MSG_WriteFloat (&host_client->netchan.message, sv_friction.value);
		if (bits & QEX_GV_EDGEFRICTION)
			MSG_WriteFloat (&host_client->netchan.message, *pm_edgefriction.string?pm_edgefriction.value:2);
		if (bits & QEX_GV_STOPSPEED)
			MSG_WriteFloat (&host_client->netchan.message, sv_stopspeed.value);
		if (bits & QEX_GV_MAXVELOCITY)
			MSG_WriteFloat (&host_client->netchan.message, sv_maxvelocity.value);
		if (bits & QEX_GV_GRAVITY)
			MSG_WriteFloat (&host_client->netchan.message, sv_gravity.value);
		if (bits & QEX_GV_NOSTEP)
			MSG_WriteByte (&host_client->netchan.message, false);
		if (bits & QEX_GV_MAXSPEED)
			MSG_WriteFloat (&host_client->netchan.message, sv_maxspeed.value);
		if (bits & QEX_GV_ACCELERATE)
			MSG_WriteFloat (&host_client->netchan.message, sv_accelerate.value);
		if (bits & QEX_GV_CONTROLLERONLY)
			MSG_WriteByte (&host_client->netchan.message, 0);
		if (bits & QEX_GV_TIMELIMIT)
			MSG_WriteFloat (&host_client->netchan.message, timelimit.value);
		if (bits & QEX_GV_FRAGLIMIT)
			MSG_WriteFloat (&host_client->netchan.message, fraglimit.value);
		if (bits & QEX_GV_TEAMPLAY)
			MSG_WriteByte (&host_client->netchan.message, teamplay.ival&0xff);
	}

// set view
	MSG_WriteByte (&host_client->netchan.message, svc_setview);
	MSG_WriteEntity (&host_client->netchan.message, (host_client - svs.clients)+1);//NUM_FOR_EDICT(svprogfuncs, host_client->edict));

	if (!(host_client->fteprotocolextensions2 & PEXT2_PREDINFO))
	{	//old clients can't cope with reliables until they finish loading the models specified above.
		//we need to wait before sending any more
		//updated clients can wait a bit, and use signonnum 1 to tell them when to start loading stuff.
		MSG_WriteByte (&host_client->netchan.message, svcnq_signonnum);
		MSG_WriteByte (&host_client->netchan.message, 1);
		host_client->netchan.nqunreliableonly = 2;
	}

//	host_client->sendsignon = true;
//	host_client->spawned = false;		// need prespawn, spawn, etc

	if (op != host_client->protocol)
		host_client->prespawn_stage = PRESPAWN_PROTOCOLSWITCH;
	else
		host_client->prespawn_stage = PRESPAWN_SERVERINFO;
	host_client->prespawn_idx = 0;
}
#endif




#ifdef Q2SERVER

static const char *SVQ2_GetQ2EXConfigString(int i)
{	//remap from vanilla to q2e
	if (i == Q2EXCS_MAPCHECKSUM && sv.world.worldmodel)
		return va("%i", sv.world.worldmodel->checksum2);
#define REMAPR(n,l) 		if (i >= Q2EXCS_##n && i < Q2EXCS_##n+Q2MAX_##l) return sv.strings.configstring[i-Q2EXCS_##n+Q2CS_##n]; else
#define REMAPS(n)			if (i == Q2EXCS_##n) return sv.strings.configstring[i-Q2EXCS_##n+Q2CS_##n]; else
#define Q2MAX_STATUSBAR 1//(Q2EXCS_AIRACCEL-Q2EXCS_STATUSBAR)
	REMAPS(NAME)
	REMAPS(CDTRACK)
	REMAPS(SKY)
	REMAPS(SKYAXIS)
	REMAPS(SKYROTATE)
	REMAPR(STATUSBAR, STATUSBAR)
	REMAPS(AIRACCEL)
	REMAPS(MAXCLIENTS)
	REMAPS(MAPCHECKSUM)
	REMAPR(MODELS, MODELS)
	REMAPR(SOUNDS, SOUNDS)
	REMAPR(IMAGES, IMAGES)
	REMAPR(LIGHTS, LIGHTSTYLES)
	REMAPR(ITEMS, ITEMS)
	REMAPR(PLAYERSKINS, CLIENTS)
	REMAPR(GENERAL, GENERAL)
	return NULL;
}

void SVQ2_ConfigStrings_f (void)
{
	unsigned int			start;
	const char *str;

	Con_DPrintf ("Configstrings() from %s\n", host_client->name);

	if (host_client->state != cs_connected)
	{
		if (SV_ClientMayDPrint(host_client))
			Con_DPrintf ("configstrings not valid -- already spawned\n");
		return;
	}

	// handle the case of a level changing while a client was connecting
	if ( atoi(Cmd_Argv(1)) != svs.spawncount )
	{
		if (SV_ClientMayDPrint(host_client))
			Con_DPrintf ("SV_Configstrings_f from different level\n");
		SV_New_f ();
		return;
	}

	start = strtoul(Cmd_Argv(2), NULL, 0);

	// write a packet full of data
	if (host_client->protocol == SCP_QUAKE2EX)
	{
		while ( host_client->netchan.message.cursize < host_client->netchan.message.maxsize/2
			&& start < Q2EXMAX_CONFIGSTRINGS)
		{
			str = SVQ2_GetQ2EXConfigString(start);
			if (str && *str)
			{
				MSG_WriteByte (&host_client->netchan.message, svcq2_configstring);
				MSG_WriteShort (&host_client->netchan.message, (unsigned short)start);
				MSG_WriteString (&host_client->netchan.message, str);
			}
			start++;
		}

		if (start == Q2EXMAX_CONFIGSTRINGS)
			start = 0xc000+MAX_PRECACHE_SOUNDS;
	}
	else
	{
		while ( host_client->netchan.message.cursize < host_client->netchan.message.maxsize/2
			&& start < Q2MAX_CONFIGSTRINGS)
		{
			str = sv.strings.configstring[start];
			if (str && *str)
			{
				MSG_WriteByte (&host_client->netchan.message, svcq2_configstring);
				MSG_WriteShort (&host_client->netchan.message, (unsigned short)start);
				MSG_WriteString (&host_client->netchan.message, str);
			}
			start++;
		}

		//model overflows
		if (start == Q2MAX_CONFIGSTRINGS)
			start = 0x8000;
		while ( host_client->netchan.message.cursize < host_client->netchan.message.maxsize/2
			&& start < 0x8000+MAX_PRECACHE_MODELS)
		{
			str = sv.strings.q2_extramodels[start-0x8000];
			if (str && *str)
			{
				MSG_WriteByte (&host_client->netchan.message, svcq2_configstring);
				MSG_WriteShort (&host_client->netchan.message, start);
				MSG_WriteString (&host_client->netchan.message, str);
			}
			start++;
		}

		//sound overflows
		if (start == 0x8000+MAX_PRECACHE_MODELS)
			start = 0xc000;
		while ( host_client->netchan.message.cursize < host_client->netchan.message.maxsize/2
			&& start < 0xc000+MAX_PRECACHE_SOUNDS)
		{
			str = sv.strings.q2_extrasounds[start-0xc000];
			if (str && *str)
			{
				MSG_WriteByte (&host_client->netchan.message, svcq2_configstring);
				MSG_WriteShort (&host_client->netchan.message, start);
				MSG_WriteString (&host_client->netchan.message, str);
			}
			start++;
		}
	}

	// send next command

	if (start == 0xc000+MAX_PRECACHE_SOUNDS)
	{
		MSG_WriteByte (&host_client->netchan.message, svcq2_stufftext);
		MSG_WriteString (&host_client->netchan.message, va("cmd baselines %i 0\n",svs.spawncount) );
	}
	else
	{
		MSG_WriteByte (&host_client->netchan.message, svcq2_stufftext);
		MSG_WriteString (&host_client->netchan.message, va("cmd configstrings %i %i\n",svs.spawncount, start) );
	}
}
#endif

#ifdef Q2SERVER
void SVQ2_BaseLines_f (void)
{
	int		start;
	q2entity_state_t	nullstate;
	q2entity_state_t	*base;

	extern q2entity_state_t	sv_baselines[Q2MAX_EDICTS];

	Con_DPrintf ("Baselines() from %s\n", host_client->name);

	if (host_client->state != cs_connected)
	{
		if (SV_ClientMayPrint(host_client))
			Con_Printf ("baselines not valid -- already spawned\n");
		return;
	}

	// handle the case of a level changing while a client was connecting
	if ( atoi(Cmd_Argv(1)) != svs.spawncount )
	{
		if (SV_ClientMayPrint(host_client))
			Con_Printf ("SV_Baselines_f from different level\n");
		SV_New_f ();
		return;
	}

	start = atoi(Cmd_Argv(2));

	memset (&nullstate, 0, sizeof(nullstate));

	// write a packet full of data

	while ( host_client->netchan.message.cursize <  host_client->netchan.message.maxsize/2
		&& start < Q2MAX_EDICTS)
	{
		base = &sv_baselines[start];
		if (base->modelindex || base->sound || base->effects)
		{
			MSG_WriteByte (&host_client->netchan.message, svcq2_spawnbaseline);
			MSGQ2_WriteDeltaEntity (&nullstate, base, &host_client->netchan.message, true, true, host_client->protocol==SCP_QUAKE2EX);
		}
		start++;
	}

	// send next command

	if (start == Q2MAX_EDICTS)
	{
		MSG_WriteByte (&host_client->netchan.message, svcq2_stufftext);
		MSG_WriteString (&host_client->netchan.message, va("precache %i\n", svs.spawncount) );
	}
	else
	{
		MSG_WriteByte (&host_client->netchan.message, svcq2_stufftext);
		MSG_WriteString (&host_client->netchan.message, va("cmd baselines %i %i\n",svs.spawncount, start) );
	}
}

void SVQ2_NextServer_f (void)
{
	if (!*sv.modelname && atoi(Cmd_Argv(1)) == svs.spawncount)
	{
		cvar_t *nsv = Cvar_FindVar("nextserver");
		if (!nsv || !*nsv->string)
			return;

		svs.spawncount++;	// make sure another doesn't sneak in

		Cbuf_AddText(nsv->string, RESTRICT_LOCAL);
		Cbuf_AddText("\n", RESTRICT_LOCAL);
		Cvar_Set(nsv, "");
	}
}
#endif

/*
==================
SV_Soundlist_f
==================
*/
void SVQW_Soundlist_f (void)
{
	host_client->prespawn_allow_soundlist = true;
}

/*
==================
SV_Modellist_f
==================
*/
void SVQW_Modellist_f (void)
{
	host_client->prespawn_allow_modellist = true;
}

/*FTESurf Patch 2786: the sign-on goes out one reliable message at a time, and the next waits for the client to acknowledge
  it: a round trip each, and up to 80 ms more, as a client that is loading answers 12.5 times a second. Each held some 720
  bytes, so surf_trick_xmasjungle's 25 KB took 35 of them: 4.4 seconds of every join and map change at 100 ms ping, 7.8 at
  200. A client that can put a split packet together again (NCF_FRAGABLE) gets as much at once as a new TCP connection
  would. From its spawn on a message is one packet again: what is lost with a part of it is all of it.
  Patch 2788: until then one that did not arrive goes again in smaller parts (Netchan_MessageCut).*/
#define SIGNON_PACKETS 10
static void SV_SignonMessageSize(client_t *client)
{
	netchan_t *chan = &client->netchan;
	if (client->state >= cs_spawned)
	{
		if (client->signonmsgsize && !client->num_backbuf && chan->message.cursize <= client->signonmsgsize/2)
		{
			chan->message.maxsize = client->signonmsgsize;
			client->signonmsgsize = 0;
		}
	}
	else if (!client->signonmsgsize/*the probes raise mtu_cur meanwhile*/ && ISQWCLIENT(client) && (chan->flags & NCF_FRAGABLE)
		&& chan->message.maxsize && chan->message.maxsize < SIGNON_PACKETS*chan->mtu_cur && SIGNON_PACKETS*chan->mtu_cur < sizeof(chan->message_buf)/2)
	{
		client->signonmsgsize = chan->message.maxsize;
		chan->message.maxsize = SIGNON_PACKETS*chan->mtu_cur;
	}
}

static void SV_WriteClientPrespawnInfo(client_t *client, int maxsize)
{
	qboolean started;
	int i;
	entity_state_t *state;
	staticsound_state_t *sound;
	edict_t *ent;
	svcustomtents_t *ctent;
	//much of this function is written to fill packets enough to overflow them (assuming max packet sizes are large enough), but some bits are lazy and just backbuffer as needed.
	//FIXME: have per-stage indicies, to allow returning to a previous stage when new precaches or whatever get added

	if (client->prespawn_stage == PRESPAWN_PROTOCOLSWITCH)
	{
		if (client->prespawn_idx++ > 10)
		{
			client->prespawn_idx = 0;
			client->prespawn_stage++;
		}
		else
			return;
	}

	if (client->prespawn_stage == PRESPAWN_SERVERINFO)
	{
		char buffer[1024];

#ifdef PEXT_CSQC
		if (sv.csqcchecksum && !(client->fteprotocolextensions & PEXT_CSQC) && !ISDPCLIENT(client))
			SV_PrintToClient(client, PRINT_HIGH, "This server is using CSQC - you are missing out due to your choice of outdated client / protocol!\n");
#endif

		while (client->netchan.message.cursize < maxsize)
		{
			if (client->prespawn_idx == 0)
			{
				FS_GetPackNames(buffer, sizeof(buffer), 2, true); /*retain extensions, or we'd have to assume pk3*/
				ClientReliableWrite_Begin(client, svc_stufftext, 1+11+strlen(buffer)+1+1);
				ClientReliableWrite_SZ(client, "//paknames ", 11);
				ClientReliableWrite_SZ(client, buffer, strlen(buffer));
				ClientReliableWrite_String(client, "\n");
			}
			else if (client->prespawn_idx == 1)
			{
				FS_GetPackHashes(buffer, sizeof(buffer), false);
				ClientReliableWrite_Begin(client, svc_stufftext, 1+7+strlen(buffer)+1+1);
				ClientReliableWrite_SZ(client, "//paks ", 7);
				ClientReliableWrite_SZ(client, buffer, strlen(buffer));
				ClientReliableWrite_String(client, "\n");
			}
			else if (client->prespawn_idx == 2)
			{
				// Closed AG context must accompany *movementprofile before the first active command.
				static const char *prioritykeys[] = {"*", "fpd", "teamplay", "deathmatch", "maxfps", "pm_physicsmode", "pm_agversion", "pm_ticrate", NULL};	//make sure these are in there.
				static const char *ignorekeys[] = {"mapname"/*here for q3, useless for qw*/, NULL};
				if (!ISNQCLIENT(client) || (client->fteprotocolextensions & PEXT_CSQC) || (client->fteprotocolextensions2 & PEXT2_PREDINFO))
				{	//nq does not normally get serverinfo sent to it.
					i = InfoBuf_ToString(&svs.info, buffer, sizeof(buffer), prioritykeys, ignorekeys, NULL, &client->infosync, &svs.info);
					Info_SetValueForStarKey(buffer, "*z_ext", va("%i", client->zquake_extensions), sizeof(buffer)); //should already be in there, so this should only ever make it shorter.
					ClientReliableWrite_Begin(client, svc_stufftext, 20 + i);
					ClientReliableWrite_String (client, va("fullserverinfo \"%s\"\n", buffer) );
					client->ncspeed_spawn = -1;	//FTESurf Patch 1383: a reconnect on this map hears the shared one
				}
			}
			else if (client->prespawn_idx == 3)
			{
				int track = 0;
				const char *noise = "";

#ifdef HEXEN2
				if (progstype == PROG_H2)
				{
					track = sv.h2cdtrack;	//hexen2 has a special hack
				} else
#endif
				if (svprogfuncs)
				{
					track = ((edict_t*)sv.world.edicts)->v->sounds;
					noise = PR_GetString(svprogfuncs, ((edict_t*)sv.world.edicts)->v->noise);
				}

				if (track == -2)
					; //don't change it at all
				else if (track == -1 && *noise)
					SV_StuffcmdToClient(client, va("cd loop \"%s\"\n", noise));
				else
				{
					ClientReliableWrite_Begin(client, svc_cdtrack, 2);
					ClientReliableWrite_Byte (client, track);
					if (ISNQCLIENT(client))
						ClientReliableWrite_Byte (client, track);
#ifdef HEXEN2
					if (!track && *sv.h2miditrack)
						SV_StuffcmdToClient(client, va("music \"%s\"\n", sv.h2miditrack));
#endif
				}
			}
			else if (client->prespawn_idx == 4)
			{
				ClientReliableWrite_Begin(client, svc_setpause, 2);
				ClientReliableWrite_Byte (client, sv.oldpaused!=0);

				if (sv.oldpaused && sv.oldpaused&~PAUSE_AUTO)
					SV_PrintToClient(client, PRINT_HIGH, "server is paused\n");
			}
			else
			{
				client->prespawn_stage++;
				client->prespawn_idx = 0;
				client->prespawn_idx2 = 0;
				break;
			}
			client->prespawn_idx++;
		}
	}

#ifdef MVD_RECORDING
	if (client->prespawn_stage == PRESPAWN_CSPROGS)
	{
		extern cvar_t sv_demo_write_csqc;
		if (client == &demo.recorder && (sv_demo_write_csqc.ival || !*sv_demo_write_csqc.string))	//we only really want to do this for demos(hopefully we're gzipping). actual clients can make the request themselves.
		if ((client->fteprotocolextensions & PEXT_CHUNKEDDOWNLOADS) && (client->fteprotocolextensions & PEXT_CSQC))	//there's many different download mechanisms...
		{
			if (!client->prespawn_idx && !client->download)
			{
				extern cvar_t sv_csqc_progname;
				Q_strncpyz(client->downloadfn, sv_csqc_progname.string, sizeof(client->downloadfn));
				client->download = FS_OpenVFS(sv_csqc_progname.string, "rb", FS_GAME);
				client->downloadcount = 0;
				client->prespawn_idx = 1;
				if (client->download)
				{
					client->downloadsize = VFS_GETLEN(client->download);

					//send the size+filename
					ClientReliableWrite_Begin (client, svc_download, 18+strlen(client->downloadfn));
					ClientReliableWrite_Long (client, -1);	//offset
					if (client->downloadsize >= 0x7fffffff)
					{	//avoid unsigned values.
						ClientReliableWrite_Long (client, 0x80000000);	//signal that its 64bit
						ClientReliableWrite_Long (client, qofs_Low(client->downloadsize));
						ClientReliableWrite_Long (client, qofs_High(client->downloadsize));
					}
					else
						ClientReliableWrite_Long (client, client->downloadsize);
					ClientReliableWrite_String (client, client->downloadfn);
				}
			}
			//send the data while possible+needed
			if (client->prespawn_idx && client->download)
			{
				while (client->downloadcount < client->downloadsize)
				{
					qbyte chunk[DLBLOCKSIZE];
					int sz;
					if (client->netchan.message.maxsize - client->netchan.message.cursize < 1100)
						return;	//don't flood...
					sz = VFS_READ(client->download, chunk, DLBLOCKSIZE);
					if (sz <= 0)
						break;
					if (sz < DLBLOCKSIZE)
					{
						memset(chunk+sz, 0, DLBLOCKSIZE-sz);	//zero-fill if the chunk is at the end.
						sz = DLBLOCKSIZE;
					}

					ClientReliableWrite_Begin (client, svc_download, 5+sz);
					ClientReliableWrite_Long(client, client->downloadcount/DLBLOCKSIZE);
					ClientReliableWrite_SZ(client, chunk, sz);
					client->downloadcount += sz;
				}

				//don't need to write completion. the client should be tracking that itself with chunks.
				VFS_CLOSE(client->download);
				client->download = NULL;
			}
		}

		client->prespawn_stage++;
		client->prespawn_idx = 0;
	}
#endif

	//FTESurf Patch 362: the list stages write straight into the message, so without this they
	//overtake a fullserverinfo that went to the backbuf.  The client's csprogs download check and
	//CSQC start both read serverinfo when the lists complete, and found none (measured: 0 keys).
	if (client->num_backbuf)
		return;
	if (client->prespawn_stage == PRESPAWN_SOUNDLIST)
	{
		if (ISQWCLIENT(client))
		{
			int maxclientsupportedsounds = 256;
#ifdef PEXT_SOUNDDBL
			if (client->fteprotocolextensions & PEXT_SOUNDDBL)
				maxclientsupportedsounds = MAX_PRECACHE_SOUNDS;
#endif
#ifdef PEXT2_REPLACEMENTDELTAS
			if (client->fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS)
				maxclientsupportedsounds = MAX_PRECACHE_SOUNDS;
#endif
			started = false;

			//allows stalling for the soundlist command, for compat.
			if (!client->prespawn_allow_soundlist)
				if (!(client->fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS))
					return;

			while (client->netchan.message.cursize < maxsize)
			{
				if (!started)
				{
					started = true;
					client->prespawn_allow_soundlist = false;
	#if defined(PEXT_SOUNDDBL) || defined(PEXT2_REPLACEMENTDELTAS)
					if (client->prespawn_idx > 255)
					{
						MSG_WriteByte (&client->netchan.message, svcfte_soundlistshort);
						MSG_WriteShort (&client->netchan.message, client->prespawn_idx);
					}
					else
	#endif
					{
						MSG_WriteByte (&client->netchan.message, svc_soundlist);
						MSG_WriteByte (&client->netchan.message, client->prespawn_idx);
					}
				}
				client->prespawn_idx++;

				if (client->prespawn_idx >= maxclientsupportedsounds || !sv.strings.sound_precache[client->prespawn_idx])
				{
					//write final-end-of-list
					MSG_WriteByte (&client->netchan.message, 0);
					MSG_WriteByte (&client->netchan.message, 0);
					started = 0;

					if (sv.strings.sound_precache[client->prespawn_idx] && !(client->plimitwarned & PLIMIT_SOUNDS))
					{
						client->plimitwarned |= PLIMIT_SOUNDS;
						SV_ClientPrintf(client, PRINT_HIGH, "WARNING: Your client's network protocol only supports %i sounds. Please upgrade or enable extensions.\n", client->prespawn_idx);
					}

					client->prespawn_stage++;
					client->prespawn_idx = 0;
					break;
				}
				else
					MSG_WriteString (&client->netchan.message, sv.strings.sound_precache[client->prespawn_idx]);
			}
			if (started)
			{
				//write end-of-packet
				MSG_WriteByte (&client->netchan.message, 0);
				MSG_WriteByte (&client->netchan.message, (client->prespawn_idx&0xff)?client->prespawn_idx&0xff:0xff);

			}
		}
		else if (ISNQCLIENT(client) && client->fteprotocolextensions2)
		{
			if (client->prespawn_idx < 1)
				client->prespawn_idx = 1;
			while (client->netchan.message.cursize < maxsize)
			{
				if (client->prespawn_idx >= MAX_PRECACHE_SOUNDS || !sv.strings.sound_precache[client->prespawn_idx])
				{
					if (sv.strings.sound_precache[client->prespawn_idx] && !(client->plimitwarned & PLIMIT_SOUNDS))
					{
						client->plimitwarned |= PLIMIT_SOUNDS;
						SV_ClientPrintf(client, PRINT_HIGH, "WARNING: Your client's network protocol only supports %i sounds. Please upgrade or enable extensions.\n", client->prespawn_idx);
					}

					client->prespawn_stage++;
					client->prespawn_idx = 0;
					break;
				}
				MSG_WriteByte (&client->netchan.message, svcdp_precache);
				MSG_WriteShort(&client->netchan.message, 0x8000|client->prespawn_idx);
				MSG_WriteString (&client->netchan.message, sv.strings.sound_precache[client->prespawn_idx]);
				client->prespawn_idx++;
			}
		}
		else
			client->prespawn_stage++;
	}

#ifdef HAVE_LEGACY
	if (client->prespawn_stage == PRESPAWN_VWEPMODELLIST)
	{
		//no indicies. the protocol can't cope with them.
		if (client->zquake_extensions & Z_EXT_VWEP)
		{
			char mname[MAX_QPATH];
			char ext[8];
			char vweaplist[2048] = "//vwep";

			for (i = 0; sv.strings.vw_model_precache[i]; i++)
			{
				//grab the model name... without a progs/ prefix if it has one
				if (!strncmp(sv.strings.vw_model_precache[i], "progs/", 6))
					Q_strncpyz(mname, sv.strings.vw_model_precache[i]+6, sizeof(mname));
				else
					Q_strncpyz(mname, sv.strings.vw_model_precache[i], sizeof(mname));

				//strip .mdl extensions, for compat with ezquake
				COM_FileExtension(mname, ext, sizeof(ext));
				if (!strcmp(ext, "mdl"))
					COM_StripExtension(mname, mname, sizeof(mname));

				//add it to the vweap command, taking care of any remaining spaces in names.
				if (strchr(mname, ' ') || !*mname)
					Q_strncatz(vweaplist, va(" \"%s\"", mname), sizeof(vweaplist));
				else
					Q_strncatz(vweaplist, va(" %s", mname), sizeof(vweaplist));
			}

			if (strlen(vweaplist) <= sizeof(vweaplist)-2)
			{
				Q_strncatz(vweaplist, "\n", sizeof(vweaplist));

				ClientReliableWrite_Begin(client, svc_stufftext, 2+strlen(vweaplist));
				ClientReliableWrite_String(client, vweaplist);
			}
		}
		client->prespawn_stage++;
	}
#endif

	if (client->num_backbuf)
		return;	//Patch 362: see PRESPAWN_SOUNDLIST
	if (client->prespawn_stage == PRESPAWN_MODELLIST)
	{
		if (ISQWCLIENT(client))
		{
			started = false;

			//allows stalling for the modellist command, for compat.
			if (!client->prespawn_allow_modellist)
				if (!(client->fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS))
					return;

			while (client->netchan.message.cursize < maxsize)
			{
				if (!started)
				{
					started = true;
					client->prespawn_allow_modellist = false;
	#if defined(PEXT_SOUNDDBL) || defined(PEXT2_REPLACEMENTDELTAS)
					if (client->prespawn_idx > 255)
					{
						MSG_WriteByte (&client->netchan.message, svcfte_modellistshort);
						MSG_WriteShort (&client->netchan.message, client->prespawn_idx);
					}
					else
	#endif
					{
						MSG_WriteByte (&client->netchan.message, svc_modellist);
						MSG_WriteByte (&client->netchan.message, client->prespawn_idx);
					}
				}
				client->prespawn_idx++;

				if (client->prespawn_idx >= client->maxmodels || !sv.strings.model_precache[client->prespawn_idx])
				{
					//write final-end-of-list
					MSG_WriteByte (&client->netchan.message, 0);
					MSG_WriteByte (&client->netchan.message, 0);
					started = 0;

					if (sv.strings.model_precache[client->prespawn_idx] && !(client->plimitwarned & PLIMIT_MODELS))
					{
						client->plimitwarned |= PLIMIT_MODELS;
						SV_ClientPrintf(client, PRINT_HIGH, "WARNING: Your client's network protocol only supports %i models. Please upgrade or enable extensions.\n", client->prespawn_idx);
					}

					client->prespawn_stage++;
					client->prespawn_idx = 0;
					break;
				}
				else
					MSG_WriteString (&client->netchan.message, sv.strings.model_precache[client->prespawn_idx]);
			}
			if (started)
			{
				//write end-of-packet
				MSG_WriteByte (&client->netchan.message, 0);
				MSG_WriteByte (&client->netchan.message, (client->prespawn_idx&0xff)?client->prespawn_idx&0xff:0xff);
			}
		}
		else if (ISNQCLIENT(client) && client->fteprotocolextensions2)
		{
			if (client->prespawn_idx < 1)
				client->prespawn_idx = 1;
			while (client->netchan.message.cursize < maxsize)
			{
				if (client->prespawn_idx >= client->maxmodels || !sv.strings.model_precache[client->prespawn_idx])
				{
					if (sv.strings.model_precache[client->prespawn_idx] && !(client->plimitwarned & PLIMIT_MODELS))
					{
						client->plimitwarned |= PLIMIT_MODELS;
						SV_ClientPrintf(client, PRINT_HIGH, "WARNING: Your client's network protocol only supports %i models. Please upgrade or enable extensions.\n", client->prespawn_idx);
					}

					client->prespawn_stage++;
					client->prespawn_idx = 0;
					break;
				}
				MSG_WriteByte (&client->netchan.message, svcdp_precache);
				MSG_WriteShort(&client->netchan.message, client->prespawn_idx);
				MSG_WriteString (&client->netchan.message, sv.strings.model_precache[client->prespawn_idx]);
				client->prespawn_idx++;
			}
		}
		else
			client->prespawn_stage++;
	}
	if (client->prespawn_stage == PRESPAWN_NQSIGNON1)
	{
		if (ISNQCLIENT(client) && (client->fteprotocolextensions2 & PEXT2_PREDINFO))
		{	//wasn't sent earlier...
			ClientReliableWrite_Begin(client, svcnq_signonnum, 2);
			ClientReliableWrite_Byte (client, 1);
		}
		client->prespawn_stage++;
	}

	if (client->prespawn_stage == PRESPAWN_MAPCHECK)
	{
		//can't progress beyond this as we're waiting for the client.
//		host_client->prespawn_idx = client->prespawn_idx;
		return;
	}

	if (client->prespawn_stage == PRESPAWN_PARTICLES)
	{
		if (!(client->fteprotocolextensions & PEXT_CSQC))
			client->prespawn_idx = MAX_SSPARTICLESPRE;
		while (client->netchan.message.cursize < maxsize)
		{
			if (client->prespawn_idx >= MAX_SSPARTICLESPRE)
			{
				client->prespawn_stage++;
				client->prespawn_idx = 0;
				break;
			}

			if (sv.strings.particle_precache[client->prespawn_idx])
			{
				ClientReliableWrite_Begin (client, ISNQCLIENT(client)?svcdp_precache:svcfte_precache, 4 + strlen(sv.strings.particle_precache[client->prespawn_idx]));
				ClientReliableWrite_Short (client, client->prespawn_idx | PC_PARTICLE);
				ClientReliableWrite_String (client, sv.strings.particle_precache[client->prespawn_idx]);
			}
			client->prespawn_idx++;
		}
	}

	if (client->prespawn_stage == PRESPAWN_CUSTOMTENTS)
	{
		while (client->netchan.message.cursize < maxsize)
		{
			if (client->prespawn_idx >= 255)
			{
				client->prespawn_stage++;
				client->prespawn_idx = 0;
				break;
			}

			ctent = &sv.customtents[client->prespawn_idx];

			if (*ctent->particleeffecttype)
			{
				if (client->fteprotocolextensions & PEXT_CUSTOMTEMPEFFECTS)
				{
					MSG_WriteByte(&client->netchan.message, svcfte_customtempent);
					MSG_WriteByte(&client->netchan.message, 255);
					MSG_WriteByte(&client->netchan.message, client->prespawn_idx);
					MSG_WriteByte(&client->netchan.message, ctent->netstyle);
					MSG_WriteString(&client->netchan.message, ctent->particleeffecttype);
					if (ctent->netstyle & CTE_STAINS)
					{
						MSG_WriteChar(&client->netchan.message, ctent->stain[0]);
						MSG_WriteChar(&client->netchan.message, ctent->stain[0]);
						MSG_WriteChar(&client->netchan.message, ctent->stain[0]);
						MSG_WriteByte(&client->netchan.message, ctent->radius);
					}
					if (ctent->netstyle & CTE_GLOWS)
					{
						MSG_WriteByte(&client->netchan.message, ctent->dlightrgb[0]);
						MSG_WriteByte(&client->netchan.message, ctent->dlightrgb[1]);
						MSG_WriteByte(&client->netchan.message, ctent->dlightrgb[2]);
						MSG_WriteByte(&client->netchan.message, ctent->dlightradius);
						MSG_WriteByte(&client->netchan.message, ctent->dlighttime);
					}
				}
			}
			client->prespawn_idx++;
		}
	}

	if (client->prespawn_stage == PRESPAWN_SIGNON_BUF)
	{
		int nextsize;
		while (client->netchan.message.cursize < maxsize)
		{
			if (client->prespawn_idx >= sv.used_signon_space)
			{
				client->prespawn_stage++;
				client->prespawn_idx = 0;
				break;
			}

			nextsize = sv.signon_buffer[client->prespawn_idx] | (sv.signon_buffer[client->prespawn_idx+1]<<8);
			if (client->netchan.message.cursize+nextsize+30 <= client->netchan.message.maxsize)
			{
				SZ_Write (&client->netchan.message, sv.signon_buffer+client->prespawn_idx+2, nextsize);
				client->prespawn_idx+=2+nextsize;
			}
			else if (!client->netchan.message.cursize && nextsize+30 > client->netchan.message.maxsize)
			{	//signon data is meant to be split up into smallish chunks to avoid network fragmentation.
				//but sometimes a single blob is too large (eg: gamecode not using MSG_MULTICAST and just writing 16k in one splurge)
				//fteqw and nq protocols can cope, vanilla qw cannot, so we do need to warn. the alternative is to kick.
				SV_PrintToClient(client, PRINT_HIGH, va("\x01" "Dropping %i bytes of signon data\n", nextsize));
				client->prespawn_idx+=2+nextsize;
				break;
			}
			else
				break;
		}
	}

	if (client->prespawn_stage == PRESPAWN_SPAWNSTATIC)
	{
		int maxstatics = sv.num_static_entities;
		if (maxstatics > 1024 && ISDPCLIENT(client))
			maxstatics = 1024;
		while (client->netchan.message.cursize < maxsize)	//static entities
		{
			if (client->prespawn_idx >= maxstatics)
			{
				client->prespawn_stage++;
				client->prespawn_idx = 0;
				break;
			}

			state = &sv_staticentities[client->prespawn_idx];
			client->prespawn_idx++;

			if (client->fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS)
			{
				MSG_WriteByte(&client->netchan.message, svcfte_spawnstatic2);
				SVFTE_EmitBaseline(state, false, &client->netchan.message, client->fteprotocolextensions2, client->ezprotocolextensions1);
				continue;
			}
			if (client->fteprotocolextensions & PEXT_SPAWNSTATIC2)
			{
				/*if it uses some new feature, use the updated spawnstatic*/
				if (state->hexen2flags || state->trans || state->modelindex >= 256 || state->frame > 255 || state->scale || state->abslight)
				{
					MSG_WriteByte(&client->netchan.message, svcfte_spawnstatic2);
					SVQW_WriteDelta(&nullentitystate, state, &client->netchan.message, true, client->fteprotocolextensions, client->ezprotocolextensions1);
					continue;
				}
			}
			if (client->protocol == SCP_BJP3)
			{
				MSG_WriteByte(&client->netchan.message, svc_spawnstatic);

				MSG_WriteShort (&client->netchan.message, state->modelindex);

				MSG_WriteByte (&client->netchan.message, state->frame);
				MSG_WriteByte (&client->netchan.message, (int)state->colormap);
				MSG_WriteByte (&client->netchan.message, (int)state->skinnum);
				for (i=0 ; i<3 ; i++)
				{
					MSG_WriteCoord(&client->netchan.message, state->origin[i]);
					MSG_WriteAngle(&client->netchan.message, state->angles[i]);
				}
				continue;
			}
			/*couldn't use protocol extensions?
			  use the fallback, unless the model is invalid as that's silly*/
			if (state->modelindex < 256)
			{
				MSG_WriteByte(&client->netchan.message, svc_spawnstatic);

				MSG_WriteByte (&client->netchan.message, state->modelindex);

				MSG_WriteByte (&client->netchan.message, state->frame);
				MSG_WriteByte (&client->netchan.message, (int)state->colormap);
				MSG_WriteByte (&client->netchan.message, (int)state->skinnum);
				for (i=0 ; i<3 ; i++)
				{
					MSG_WriteCoord(&client->netchan.message, state->origin[i]);
					MSG_WriteAngle(&client->netchan.message, state->angles[i]);
				}
				continue;
			}
		}
	}
	if (client->prespawn_stage == PRESPAWN_AMBIENTSOUND)
	{
		while (client->netchan.message.cursize < maxsize)	//static entities
		{
			qboolean large = false;

			if (client->prespawn_idx >= sv.num_static_sounds)
			{
				client->prespawn_stage++;
				client->prespawn_idx = 0;
				client->prespawn_idx2 = 0;
				break;
			}

			sound = &sv_staticsounds[client->prespawn_idx];
			client->prespawn_idx++;

			/*if (client->protocol == SCP_BJP2)
			{
				large = true;
				MSG_WriteByte(&client->netchan.message, svc_spawnstaticsound);
			}
			else */if (sound->soundnum > 0xff)
			{
				large = true;
				if (client->protocol == SCP_BJP3)
					continue;	//not supported
				else if (ISQWCLIENT(client) && (client->fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS))
				{
					MSG_WriteByte(&client->netchan.message, svcfte_spawnstaticsound2);
					MSG_WriteByte(&client->netchan.message, 1);
				}
				else if (ISDPCLIENT(client))
					MSG_WriteByte(&client->netchan.message, svcdp_spawnstaticsound2);
				else if (client->protocol == SCP_FITZ666)
					MSG_WriteByte(&client->netchan.message, svcfitz_spawnstaticsound2);
				else
					continue; //not supported
			}
			else
				MSG_WriteByte(&client->netchan.message, svc_spawnstaticsound);

			for (i=0 ; i<3 ; i++)
				MSG_WriteCoord(&client->netchan.message, sound->position[i]);
			if (large)
			{
				if (client->fteprotocolextensions2&PEXT2_LERPTIME)
					MSG_WriteULEB128(&client->netchan.message, sound->soundnum);
				else
					MSG_WriteShort(&client->netchan.message, sound->soundnum);
			}
			else
				MSG_WriteByte(&client->netchan.message, sound->soundnum);
			MSG_WriteByte(&client->netchan.message, sound->volume);
			MSG_WriteByte(&client->netchan.message, sound->attenuation);
		}
	}

	if (client->prespawn_stage == PRESPAWN_BASELINES)
	{
		while (client->netchan.message.cursize < maxsize)	//baselines
		{
			if (client->prespawn_idx >= sv.world.num_edicts)
			{
				client->prespawn_stage++;
				client->prespawn_idx = 0;
				break;
			}

			ent = EDICT_NUM_PB(svprogfuncs, client->prespawn_idx);

			if (!ent)
				state = &nullentitystate;
			else
				state = &ent->baseline;

			if (!state->number || !state->modelindex)
			{	//ent doesn't have a baseline
				client->prespawn_idx++;
				continue;
			}

			if (state->number >= client->max_net_ents || state->modelindex >= client->maxmodels)
			{
				/*can't send this ent*/
			}
			else if (client->fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS)
			{
				MSG_WriteByte(&client->netchan.message, svcfte_spawnbaseline2);
				SVFTE_EmitBaseline(state, true, &client->netchan.message, client->fteprotocolextensions2, client->ezprotocolextensions1);
			}
			else if (client->fteprotocolextensions & PEXT_SPAWNSTATIC2)
			{
				MSG_WriteByte(&client->netchan.message, svcfte_spawnbaseline2);
				SVQW_WriteDelta(&nullentitystate, state, &client->netchan.message, true, client->fteprotocolextensions, client->ezprotocolextensions1);
			}
			else if (ISDPCLIENT(client) && (state->modelindex > 255 || state->frame > 255))
			{
				MSG_WriteByte(&client->netchan.message, svcdp_spawnbaseline2);
				MSG_WriteEntity (&client->netchan.message, state->number);

				MSG_WriteShort (&client->netchan.message, state->modelindex);
				MSG_WriteShort (&client->netchan.message, state->frame);
				MSG_WriteByte (&client->netchan.message, (int)state->colormap);
				MSG_WriteByte (&client->netchan.message, (int)state->skinnum);
				for (i=0 ; i<3 ; i++)
				{
					MSG_WriteCoord(&client->netchan.message, state->origin[i]);
					MSG_WriteAngle(&client->netchan.message, state->angles[i]);
				}
			}
			else if (client->protocol == SCP_FITZ666 && (state->modelindex > 255 || state->frame > 255 || state->trans != 255 || state->scale != 16))
			{
				int fl = 0;
				if (state->modelindex > 255)	fl |= FITZ_B_LARGEMODEL;
				if (state->frame > 255)			fl |= FITZ_B_LARGEFRAME;
				if (state->trans != 255)		fl |= FITZ_B_ALPHA;
				if (state->scale != 16)			fl |= RMQFITZ_B_SCALE;

				MSG_WriteByte(&client->netchan.message, svcfitz_spawnbaseline2);
				MSG_WriteEntity (&client->netchan.message, state->number);
				MSG_WriteByte(&client->netchan.message, fl);
				if (fl & FITZ_B_LARGEMODEL)
					MSG_WriteShort (&client->netchan.message, state->modelindex);
				else
					MSG_WriteByte (&client->netchan.message, state->modelindex);
				if (fl & FITZ_B_LARGEFRAME)
					MSG_WriteShort (&client->netchan.message, state->frame);
				else
					MSG_WriteByte (&client->netchan.message, state->frame);
				MSG_WriteByte (&client->netchan.message, state->colormap);
				MSG_WriteByte (&client->netchan.message, state->skinnum);
				for (i=0 ; i<3 ; i++)
				{
					MSG_WriteCoord(&client->netchan.message, state->origin[i]);
					MSG_WriteAngle(&client->netchan.message, state->angles[i]);
				}
				if (fl & FITZ_B_ALPHA)
					MSG_WriteByte (&client->netchan.message, state->trans);
				if (fl & RMQFITZ_B_SCALE)
					MSG_WriteByte (&client->netchan.message, state->scale);
			}
			else if (state->modelindex)
			{
				MSG_WriteByte(&client->netchan.message, svc_spawnbaseline);
				MSG_WriteEntity (&client->netchan.message, state->number);

				if (client->protocol == SCP_BJP3)
					MSG_WriteShort (&client->netchan.message, state->modelindex&0xffff);
				else if (state->modelindex > 255)
					MSG_WriteByte (&client->netchan.message, 0);	//invalid modelindex. at least try to give something
				else
					MSG_WriteByte (&client->netchan.message, state->modelindex&0xff);
				MSG_WriteByte (&client->netchan.message, state->frame & 0xff);
				MSG_WriteByte (&client->netchan.message, state->colormap & 0xff);
				MSG_WriteByte (&client->netchan.message, state->skinnum & 0xff);
				for (i=0 ; i<3 ; i++)
				{
					MSG_WriteCoord(&client->netchan.message, state->origin[i]);
					MSG_WriteAngle(&client->netchan.message, state->angles[i]);
				}
			}

			client->prespawn_idx++;
		}
	}
	if (client->prespawn_stage == PRESPAWN_SPAWN)
	{
		//we'll spawn the client and then send all the updating stuff only when we know the channel is clear, by pinging the client for it.
		if (ISNQCLIENT(client))
		{
			//effectively a cmd spawn... but also causes the client to actually send the player's name too.
			ClientReliableWrite_Begin (client, svcnq_signonnum, 2);
			ClientReliableWrite_Byte (client, 2);
		}
		else
		{
			char *cmd = va("cmd spawn %i\n",svs.spawncount);
			ClientReliableWrite_Begin(client, svc_stufftext, 2+strlen(cmd));
			ClientReliableWrite_String(client, cmd);
		}
		client->prespawn_stage++;
		client->prespawn_idx = 0;
		client->prespawn_idx2 = 0;
	}

	//this is extra stuff that will happen after we're on the server

	if (client->prespawn_stage == PRESPAWN_BRUSHES)
	{	//when brush editing, connecting clients need a copy of all the brushes.
		while (client->netchan.message.cursize < maxsize)
		{
#ifdef TERRAIN
			if (!SV_Prespawn_Brushes(&client->netchan.message, &client->prespawn_idx, &client->prespawn_idx2))
#endif
			{
				client->prespawn_stage++;
				client->prespawn_idx = 0;
				client->prespawn_idx2 = 0;
				break;
			}
		}
	}
}

void SV_SendClientPrespawnInfo(client_t *client)
{
	sizebuf_t *msg = &client->netchan.message;
	int maxsize, limit, was;

	SV_SignonMessageSize(client);

	if (client->num_backbuf || client->prespawn_stage == PRESPAWN_COMPLETED)
	{
		//don't spam too much.
		return;
	}

	//just because we CAN generate huge messages doesn't mean that we should.
	//try to keep packets within reasonable sizes so that we don't trigger insane burst+packetloss on map changes.
	maxsize = (client->signonmsgsize?client->signonmsgsize:msg->maxsize)/2;
	if (client->netchan.mtu_cur && maxsize > client->netchan.mtu_cur-200)
	{
		maxsize = client->netchan.mtu_cur-200;
		if (maxsize < 500)
			maxsize = 500;
	}
	if (!client->signonmsgsize)
	{
		SV_WriteClientPrespawnInfo(client, maxsize);
		return;
	}
	limit = msg->maxsize - MAX_QWMSGLEN;	//room for what one step writes past its size
	do
	{	//as many of those as the message holds
		was = msg->cursize;
		Netchan_MessageCut(&client->netchan, maxsize);
		SV_WriteClientPrespawnInfo(client, was + maxsize);
	} while (msg->cursize > was && msg->cursize < limit && !client->num_backbuf && client->prespawn_stage != PRESPAWN_COMPLETED);
}

/*
==================
SV_PreSpawn_f
==================
*/
void SVQW_PreSpawn_f (void)
{
	unsigned	check;

	if (host_client->state != cs_connected)
	{
		if (SV_ClientMayPrint(host_client))
			Con_Printf ("prespawn not valid -- already spawned\n");
		return;
	}
	if (host_client->prespawn_stage != PRESPAWN_MAPCHECK)
	{
		if (SV_ClientMayPrint(host_client))
			Con_Printf("Wrong stage for prespawn command\n");
		return;
	}

	// handle the case of a level changing while a client was connecting
	if ( atoi(Cmd_Argv(1)) != svs.spawncount)
	{
		if (SV_ClientMayPrint(host_client))
			Con_Printf ("SV_PreSpawn_f from different level\n");
		//FIXME: we shouldn't need the following line.
		SV_New_f ();
		return;
	}

	if (host_client->prespawn_stage == PRESPAWN_MAPCHECK)
	{
		check = atoi(Cmd_Argv(3));

//		Con_DPrintf("Client check = %d\n", check);

		if (sv_mapcheck.value && check != sv.world.worldmodel->checksum &&
			COM_RemapMapChecksum(sv.world.worldmodel, check) != COM_RemapMapChecksum(sv.world.worldmodel, LittleLong(sv.world.worldmodel->checksum2)))
#ifdef SERVER_DEMO_PLAYBACK
		if (!sv.demofile || (sv.demofile && !sv.democausesreconnect))	//demo playing causes no check. If it's the return level, check anyway to avoid that loophole.
#endif
		{
			char *msg;
			SV_ClientTPrintf (host_client, PRINT_HIGH,
				"Map model file does not match (%s), %#X != %#X/%#X.\nYou may need a new version of the map, or the proper install files.\n",
				sv.modelname, check, sv.world.worldmodel->checksum, sv.world.worldmodel->checksum2);


			msg = va("\n//kickfile \"%s\"\n", sv.modelname);
			ClientReliableWrite_Begin (host_client, svc_stufftext, 3+strlen(msg));
			ClientReliableWrite_String (host_client, msg);
			SV_DropClient (host_client);
			return;
		}
		host_client->checksum = check;
		host_client->prespawn_stage = PRESPAWN_MAPCHECK+1;
		host_client->prespawn_idx = 0;
		return;
	}
}

/*
==================
SV_Spawn_f
==================
*/
void SVQW_Spawn_f (void)
{
	int		i;
	client_t	*client, *split;
	edict_t	*ent;

#ifdef QUAKESTATS
	int secret_total, secret_found, monsters_total, monsters_found;
#endif

	if (host_client->state != cs_connected)
	{
		if (SV_ClientMayPrint(host_client))
			Con_Printf ("Spawn not valid -- already spawned\n");
		return;
	}
	if (host_client->prespawn_stage <= PRESPAWN_SPAWN)
	{
		if (SV_ClientMayPrint(host_client))
			Con_Printf ("%s sent spawn without prespawn!\n", host_client->name);
		SV_New_f ();
		return;
	}

// handle the case of a level changing while a client was connecting
	if ( atoi(Cmd_Argv(1)) != svs.spawncount)
	{
		if (SV_ClientMayPrint(host_client))
			Con_Printf ("SV_Spawn_f from different level\n");
		SV_New_f ();
		return;
	}

// send all current names, colors, and frag counts
	// FIXME: is this a good thing?
//	SZ_Clear (&host_client->netchan.message);

// send current status of all other players

	// normally this could overflow, but no need to check due to backbuf
	for (i=0, client = svs.clients ; i<svs.allocated_client_slots ; i++, client++)
		SV_FullClientUpdate(client, host_client);
#ifdef MVD_RECORDING
	SV_MVD_FullClientUpdate(NULL, host_client);
#endif

// send all current light styles
	for (i=0 ; i<sv.maxlightstyles ; i++)
	{
#ifdef SERVER_DEMO_PLAYBACK
		if (sv.democausesreconnect)
		{
			if (i >= MAX_STANDARDLIGHTSTYLES)
				continue;
			ClientReliableWrite_Begin (host_client, svc_lightstyle,
				3 + (sv.demolightstyles[i] ? strlen(sv.demolightstyles[i]) : 1));
			ClientReliableWrite_Byte (host_client, (char)i);
			ClientReliableWrite_String (host_client, sv.demolightstyles[i]);
		}
		else
#endif
		SV_SendLightstyle(host_client, NULL, i, true);
	}

#ifdef HLSERVER
	if (svs.gametype == GT_HALFLIFE)
	{
		for (split = host_client; split; split = split->controlled)
		{
			split->entgravity = 1;
			split->maxspeed = 320;

			SVHL_PutClientInServer(split);
		}

		secret_total = 0;
		secret_found = 0;
		monsters_total = 0;
		monsters_found = 0;
	}
	else
#endif
	{
		// set up the edict
		for (split = host_client; split; split = split->controlled)
		{
			ent = split->edict;

			if (split->spawned)	//minimal setup
			{
				split->entgravity = ent->xv->gravity;
				SV_BankGravitySelect(split);
				split->maxspeed = ent->xv->maxspeed;
#ifdef HEXEN2
				split->playerclass = ent->xv->playerclass;
#endif
			}
			else
			{
				SV_SetUpClientEdict(split, ent);
			}

		//
		// force stats to be updated
		//
			memset (split->statsi, 0, sizeof(split->statsi));
			memset (split->statsf, 0, sizeof(split->statsf));
			memset (split->statss, 0, sizeof(split->statss));
		}

#ifdef QUAKESTATS
		secret_total = pr_global_struct->total_secrets;
		secret_found = pr_global_struct->found_secrets;
		monsters_total = pr_global_struct->total_monsters;
		monsters_found = pr_global_struct->killed_monsters;
#endif
	}

#ifdef QUAKESTATS
	ClientReliableWrite_Begin (host_client, svcqw_updatestatlong, 6);
	ClientReliableWrite_Byte (host_client, STAT_TOTALSECRETS);
	ClientReliableWrite_Long (host_client, secret_total);

	ClientReliableWrite_Begin (host_client, svcqw_updatestatlong, 6);
	ClientReliableWrite_Byte (host_client, STAT_TOTALMONSTERS);
	ClientReliableWrite_Long (host_client, monsters_total);

	ClientReliableWrite_Begin (host_client, svcqw_updatestatlong, 6);
	ClientReliableWrite_Byte (host_client, STAT_SECRETS);
	ClientReliableWrite_Long (host_client, secret_found);

	ClientReliableWrite_Begin (host_client, svcqw_updatestatlong, 6);
	ClientReliableWrite_Byte (host_client, STAT_MONSTERS);
	ClientReliableWrite_Long (host_client, monsters_found);
#endif

	// get the client to check and download skins
	// when that is completed, a begin command will be issued
	ClientReliableWrite_Begin (host_client, svc_stufftext, 8);
	ClientReliableWrite_String (host_client, "skins\n" );

	if (sv.allocated_client_slots > 1 && svs.gametype == GT_PROGS)
	{	//okay, so nq player physics don't suppot prediction.
		//if we use qw physics in nq mods then we risk breaking things.
		//the only progs many players will have is the vanilla nq one.
		//so prediction is broken on most people's quicky servers.
		//which really sucks.
		//so let multiplayer people know what's going on so that they don't think its an actual bug, and can harass the admin to get it fixed in mods that allow for it.
		if (!strcmp(sv_nqplayerphysics.string, "auto") || !strcmp(sv_nqplayerphysics.string, ""))
		{
			if (svprogfuncs&&(PR_FindFunction(svprogfuncs, "SV_RunClientCommand", PR_ANY)	//modern mod with custom physics
				||PR_FindFunction(svprogfuncs, "SV_PlayerPhysics", PR_ANY)))	//lame dp mod with hacky player physics.
				;	//say nothing. its annoying. this mod ain't gonna have weird badly defined behaviour anyway.
			else if (sv_nqplayerphysics.ival == 2)
				SV_PrintToClient(host_client, PRINT_MEDIUM, CON_WARNING"Movement prediction may not match server due to non-quakeworld mod compatibilty\n");
			else if (sv_nqplayerphysics.ival)
				SV_PrintToClient(host_client, PRINT_HIGH, CON_WARNING"Movement prediction is disabled in favour of non-quakeworld mod compatibilty\n");
//			else
//				SV_PrintToClient(host_client, PRINT_LOW, CON_NOTICE"Movement prediction works, yay this server is awesome and good and all that is right with the world\n");
		}
	}

	if (!host_client->controller)
	{	//'begin' can start them now.
		host_client->spawnfinished = true;
		host_client->spawnfinishedcount = svs.spawncount;
	}
}

/*
==================
SV_SpawnSpectator
==================
*/
void SV_SpawnSpectator (void)
{
	int		i;
	edict_t	*e;

	VectorClear (sv_player->v->origin);
	VectorClear (sv_player->v->view_ofs);
	sv_player->v->view_ofs[2] = DEFAULT_VIEWHEIGHT;
	sv_player->v->movetype = MOVETYPE_NOCLIP;

	// search for an info_playerstart to spawn the spectator at
	//this is only useful when a mod doesn't nativly support spectators. old qw on nq mods.

	for (i=svs.allocated_client_slots+1 ; i<sv.world.num_edicts ; i++)
	{
		e = EDICT_NUM_PB(svprogfuncs, i);
		if (!strcmp(PR_GetString(svprogfuncs, e->v->classname), "info_player_start"))
		{
			VectorCopy (e->v->origin, sv_player->v->origin);
			return;
		}
	}
}

void SV_DespawnClient(client_t *cl)
{	//this disconnects the client from its entity state
	if (!cl->spawned)
		return;	//nothing to do.
	cl->spawned = false;

#ifdef Q2SERVER
	if (ge)
	{
		ge->ClientDisconnect(cl->q2edict);
		return;
	}
#endif


	if (svprogfuncs)
	{
		if (host_initialized)
		{
#ifdef VM_Q1
			if (svs.gametype == GT_Q1QVM)
			{
				Q1QVM_DropClient(cl);
			}
			else
#endif
			{
				if (!cl->spectator)
				{
				// call the prog function for removing a client
				// this will set the body to a dead frame, among other things
					pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, cl->edict);
					if (pr_global_ptrs->ClientDisconnect)
						PR_ExecuteProgram (svprogfuncs, pr_global_struct->ClientDisconnect);
					sv.spawned_client_slots--;
				}
				else
				{
					// call the prog function for removing a client
					// this will set the body to a dead frame, among other things
					pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, cl->edict);
					if (SpectatorDisconnect)
						PR_ExecuteProgram (svprogfuncs, SpectatorDisconnect);
					sv.spawned_observer_slots--;
				}
			}

			if (progstype == PROG_NQ)
				ED_Clear(svprogfuncs, cl->edict);
		}

		if (svprogfuncs && cl->edict && cl->edict->v)
			cl->edict->v->frags = 0;
	}
}

void SV_Begin_Core(client_t *split)
{	//this is the client-protocol-independant core, for q1/q2 gamecode
	client_t	*oh;
#ifdef HEXEN2
	if (progstype == PROG_H2 && split->playerclass)
		split->edict->xv->playerclass = split->playerclass;	//make sure it's set the same as the userinfo
#endif

	if (split->spawned)
	{
		if (svprogfuncs)
		{
			//NEH_RESTOREGAME
			//officially RestoreGame tells the mod when the game has been loaded.
			//this allows mods to send any stuffcmds the client will have forgotten.
			//the original intention would not have been client-specific (and indeed nehahra only saves in singleplayer)
			//doing it elsewhere unfortunately results in race conditions.
			func_t f = PR_FindFunction(svprogfuncs, "RestoreGame", PR_ANY);
			if (f)
			{
				pr_global_struct->time = sv.world.physicstime;
				pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, split->edict);
				PR_ExecuteProgram (svprogfuncs, f);
			}

			SV_SendFixAngle(split, NULL, FIXANGLE_FIXED, false);
			split->edict->v->fixangle = FIXANGLE_NO;	//no point doing it again
		}
		return;
	}
	split->spawned = true;
	split->lastcmd.cursor_entitynumber = 0;	//make sure this doesn't get reapplied between maps...
	split->lastcmd.buttons = 0;
	split->lastcmd.impulse = 0;
	split->lastcmd.weapon = 0;

#ifdef Q2SERVER
	if (ge)
	{
		char userinfo[8192];
		InfoBuf_ToString(&split->userinfo, userinfo, sizeof(userinfo), NULL, NULL, NULL, NULL, NULL);
		ge->ClientUserinfoChanged (split->q2edict, userinfo);	//tell the gamecode
		SV_ExtractFromUserinfo(split, true);	//let the server routines know

		ge->ClientBegin(split->q2edict);
		split->istobeloaded = false;
		sv.spawned_client_slots++;
	}
	else
#endif
	{
#ifdef HAVE_LEGACY
		split->edict->xv->clientcolors = split->playercolor;
		if (progstype != PROG_QW)
		{	//some redundant things, purely for dp compat
			eval_t *eval;
			edict_t *ent = split->edict;
			ent->v->team = split->playercolor&15;

			eval = svprogfuncs->GetEdictFieldValue(svprogfuncs, ent, "playermodel", ev_string, NULL);
			if (eval)
				svprogfuncs->SetStringField(svprogfuncs, ent, &eval->string, InfoBuf_ValueForKey(&split->userinfo, "model"), false);

			eval = svprogfuncs->GetEdictFieldValue(svprogfuncs, ent, "playerskin", ev_string, NULL);
			if (eval)
				svprogfuncs->SetStringField(svprogfuncs, ent, &eval->string, InfoBuf_ValueForKey(&split->userinfo, "skin"), false);

			eval = svprogfuncs->GetEdictFieldValue(svprogfuncs, ent, "netaddress", ev_string, NULL);
			if (eval)
			{
				char buf[256];
				if (split->netchan.remote_address.type == NA_LOOPBACK)
					svprogfuncs->SetStringField(svprogfuncs, ent, &eval->string, "local", false);	//sigh...
				else
					svprogfuncs->SetStringField(svprogfuncs, ent, &eval->string, NET_AdrToString(buf, sizeof(buf), &split->netchan.remote_address), false);
			}
		}
#endif


		if (split->spectator)
		{
			SV_SpawnSpectator ();

			if (SpectatorConnect)
			{
				//keep the spectator tracking the player from the previous map
				if (split->spec_track > 0)
					split->edict->v->goalentity = EDICT_TO_PROG(svprogfuncs, EDICT_NUM_UB(svprogfuncs, split->spec_track));
				else
					split->edict->v->goalentity = 0;


				// copy spawn parms out of the client_t
				SV_SpawnParmsToQC(split);

				// call the spawn function
				{
					globalvars_t *pr_globals = PR_globals(svprogfuncs, PR_CURRENT);
					pr_global_struct->time = sv.world.physicstime;
					pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, split->edict);

					if (pr_globals)
						G_FLOAT(OFS_PARM0) = split->csqcactive;	//this arg is part of EXT_CSQC_1, but doesn't have to be supported by the mod
					PR_ExecuteProgram (svprogfuncs, SpectatorConnect);
				}
			}
			sv.spawned_observer_slots++;
		}
		else
		{
			sv.spawned_client_slots++;

			if (svprogfuncs)
			{
				eval_t *eval, *eval2;
				eval = PR_FindGlobal(svprogfuncs, "ClientReEnter", 0, NULL);
				if (eval && eval->function && split->spawninfo)
				{
					globalvars_t *pr_globals = PR_globals(svprogfuncs, PR_CURRENT);
					size_t j;
					edict_t *ent;
					ent = split->edict;
					j = strlen(split->spawninfo);
					World_UnlinkEdict((wedict_t*)ent);
					svprogfuncs->restoreent(svprogfuncs, split->spawninfo, &j, ent);

					eval2 = svprogfuncs->GetEdictFieldValue(svprogfuncs, ent, "stats_restored", ev_float, NULL);
					if (eval2)
						eval2->_float = 1;
					SV_SpawnParmsToQC(split);
					pr_global_struct->time = sv.world.physicstime;
					pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, ent);
					G_FLOAT(OFS_PARM0) = sv.time - split->spawninfotime;
					PR_ExecuteProgram(svprogfuncs, eval->function);
				}
				else
				{
					// copy spawn parms out of the client_t
					SV_SpawnParmsToQC(split);

					// call the spawn function
#ifdef VM_Q1
					if (svs.gametype == GT_Q1QVM)
						Q1QVM_ClientConnect(split);
					else
#endif
					{
						globalvars_t *pr_globals = PR_globals(svprogfuncs, PR_CURRENT);

						pr_global_struct->time = sv.world.physicstime;
						pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, split->edict);
						if (pr_globals)
							G_FLOAT(OFS_PARM0) = split->csqcactive;	//this arg is part of EXT_CSQC_1, but doesn't have to be supported by the mod
						sv.skipbprintclient = host_client;
						if (pr_global_ptrs->ClientConnect)
							PR_ExecuteProgram (svprogfuncs, *pr_global_ptrs->ClientConnect);
						sv.skipbprintclient = NULL;

						// actually spawn the player
						pr_global_struct->time = sv.world.physicstime;
						pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, split->edict);
						if (pr_global_ptrs->PutClientInServer)
							PR_ExecuteProgram (svprogfuncs, *pr_global_ptrs->PutClientInServer);
						else
						{
							split->edict->v->health = 100;
							split->edict->v->mins[0] = -16;
							split->edict->v->mins[1] = -16;
							split->edict->v->mins[2] = -24;
							split->edict->v->maxs[0] = 16;
							split->edict->v->maxs[1] = 16;
							split->edict->v->maxs[2] = 32;
							split->edict->v->view_ofs[2] = DEFAULT_VIEWHEIGHT;
							if (sv.world.worldmodel->fromgame == fg_quake3)
								split->edict->v->view_ofs[2] = 26;	//q3 defaults to slightly higher view heights (though same player size as quake).
							if (sv.world.worldmodel->hulls[1].clip_maxs[2]-sv.world.worldmodel->hulls[1].clip_mins[2]>0)
							{
								VectorCopy(sv.world.worldmodel->hulls[1].clip_mins, split->edict->v->mins);
								VectorCopy(sv.world.worldmodel->hulls[1].clip_maxs, split->edict->v->maxs);
							}
							split->edict->v->movetype = MOVETYPE_NOCLIP;
						}
						VectorCopy(split->edict->v->origin, split->edict->v->oldorigin);	//make sure oldorigin isn't 0 0 0 or anything too clumsy like that. stuck somewhere killable is better than stuck outside the map.
					}

					oh = host_client;
					host_client = split;
					sv_player = host_client->edict;
					SV_PreRunCmd();
					{
						usercmd_t cmd;
						memset(&cmd, 0, sizeof(cmd));
						cmd.msec = 0;
#define ANGLE2SHORT(x) (x) * (65536/360.0)
						cmd.angles[0] = ANGLE2SHORT(split->edict->v->v_angle[0]);
						cmd.angles[1] = ANGLE2SHORT(split->edict->v->v_angle[1]);
						cmd.angles[2] = ANGLE2SHORT(split->edict->v->v_angle[2]);
						SV_RunCmd(&cmd, false);
					}
					SV_PostRunCmd();
					split->lastruncmd = sv.time*1000;
					host_client = oh;
					sv_player = oh?oh->edict:NULL;
				}
			}
		}
		SV_SendFixAngle(split, NULL, FIXANGLE_FIXED, false);
		split->edict->v->fixangle = FIXANGLE_NO;	//no point doing it again

#ifdef HAVE_LEGACY
		split->dp_ping = NULL;
		split->dp_pl = NULL;
		if (progstype == PROG_NQ)
		{
			split->dp_ping = (float*)sv.world.progs->GetEdictFieldValue(sv.world.progs, split->edict, "ping", ev_float, NULL);
			split->dp_pl = (float*)sv.world.progs->GetEdictFieldValue(sv.world.progs, split->edict, "ping_packetloss", ev_float, NULL);
		}
#endif
	}
}

/*
==================
SV_Begin_f
==================
*/
void SV_Begin_f (void)
{
	client_t	*split;
	client_t	*controller = host_client->controller?host_client->controller:host_client;
	unsigned pmodel = 0, emodel = 0;

	if (!SV_CheckRealIP(host_client, true))
	{
		if (ISQ2CLIENT(host_client))
			ClientReliableWrite_Begin (host_client, svcq2_stufftext, 13+strlen(Cmd_Args()));
		else
			ClientReliableWrite_Begin (host_client, svc_stufftext, 13+strlen(Cmd_Args()));
		ClientReliableWrite_String (host_client, va("cmd begin %s\n", Cmd_Args()));
		return;
	}

	if (host_client->state == cs_spawned)
		return; // don't begin again

	// handle the case of a level changing while a client was connecting
	if ( atoi(Cmd_Argv(1)) != svs.spawncount)
	{	//check this first, because SV_New_f does nothing for a client that's already spawned.
		if (SV_ClientMayPrint(host_client))
			Con_Printf ("SV_Begin_f from different level\n");
		SV_New_f ();
		return;
	}

	//'spawn' sets up their entity, so don't start them without it. q2 doesn't have that command.
	if (!ISQ2CLIENT(host_client) && (!controller->spawnfinished || controller->spawnfinishedcount != svs.spawncount))
	{
		if (SV_ClientMayDPrint(host_client))
			Con_DPrintf ("%s sent begin without spawn\n", host_client->name);
		if (host_client == controller && host_client->prespawn_stage == PRESPAWN_INVALID)
			SV_New_f ();	//they haven't started joining. otherwise let them carry on.
		return;
	}
	if (host_client == controller)
		host_client->spawnfinished = false;

	for (split = host_client; split; split = split->controlled)
		split->state = cs_spawned;

	for (split = host_client; split; split = split->controlled)
	{	//tell the gamecode they're ready
		SV_Begin_Core(split);
	}

	// clear the net statistics, because connecting gives a bogus picture
	host_client->netchan.frame_latency = 0;
	host_client->netchan.frame_rate = 0;
	host_client->netchan.drop_count = 0;

	//check he's not cheating
	if (progstype == PROG_QW)
	{
		pmodel = atoi(InfoBuf_ValueForKey (&host_client->userinfo, "pmodel"));
		emodel = atoi(InfoBuf_ValueForKey (&host_client->userinfo, "emodel"));

		if (pmodel != sv.model_player_checksum ||
			emodel != sv.eyes_player_checksum)
			SV_BroadcastTPrintf (PRINT_HIGH, "warning: %s eyes or player model does not match\n", host_client->name);
	}

#ifdef MVD_RECORDING
	SV_MVD_AutoRecord();
#endif
}

//=============================================================================

#ifdef NQPROT
//dp downloads are a 2-stream system
//the server->client stream is as you'd expect. except that its unreliable rather than reliable
//the client->server stream contains no actual data.
//when c2s has a hole, the s2c stream is reset to the last-known 'good' position.
//eventually the client is left acking packets with no data in them, the server then tells the client that the download is complete.
//the client does no checks to see if there's a hole, other than the crc

//so any single lost packet (even client->server) means that the entire stream will be set back by your ping time
void SV_DarkPlacesDownloadChunk(client_t *cl, sizebuf_t *msg)
{
#define MAXDPDOWNLOADCHUNK 1024
	char buffer[MAXDPDOWNLOADCHUNK];

	int size, start;

	if (!ISNQCLIENT(cl))
		return;
	if (!cl->download)
		return;

	if (!cl->downloadstarted)
		return;

	if (cl->num_backbuf)
		return;

	size = 1024;	//fixme

	if (size > msg->maxsize - msg->cursize)
		size = msg->maxsize - msg->cursize;
	if (size <= 7)
		return;	//no space.
	size -= 7;

	if (size > MAXDPDOWNLOADCHUNK)	//don't clog it too much
		size = MAXDPDOWNLOADCHUNK;

	start = VFS_TELL(cl->download);
	if (start < 0 || start >= cl->downloadsize)
		size = 0;	//their acks can put us past the end.
	else if (size > cl->downloadsize - start)	//clamp to the size of the file.
		size = cl->downloadsize - start;

	size = VFS_READ(cl->download, buffer, size);
	if (size < 0)
		size = 0;

	MSG_WriteByte(msg, svcdp_downloaddata);
	MSG_WriteLong (msg, start);
	MSG_WriteShort (msg, size);
	SZ_Write(msg, buffer, size);
}

void SVDP_StartDownload_f(void)
{
//	if (host_client->protocol != SCP_DARKPLACES7)
//		return;
	if (!host_client->download)
		return;
	host_client->downloadstarted = true;
	host_client->downloadacked = 0;
}

void SV_DarkPlacesDownloadAck(client_t *cl)
{
	int start = MSG_ReadLong();
	int size = (unsigned short)MSG_ReadShort();

	if (!cl->download)
		return;

	//FTESurf P2025: finishing hashes the whole file, so only once the client has asked for the data (sv_startdownload)
	//and acknowledged all of it; an early "all done" is handled as packet loss below.
	if (start == cl->downloadsize && !size && cl->downloadstarted && cl->downloadacked == cl->downloadsize)
	{
		char *s;
		const hashfunc_t *hfunc = &hash_crc16;
		void *hctx = alloca(hfunc->contextsize);
		int pos=0, csize;
		qbyte chunk[65536];
		hfunc->init(hctx);
		VFS_SEEK(host_client->download, 0);
		while (pos < host_client->downloadsize)
		{
			csize = sizeof(chunk);
			if (pos + csize > host_client->downloadsize)
				csize = host_client->downloadsize - pos;
			if (csize != VFS_READ(host_client->download, chunk, csize))
				break;
			hfunc->process(hctx, chunk, csize);
			pos += csize;
		}

		s = va("\ncl_downloadfinished %u %i \"%s\"\n", (unsigned int)host_client->downloadsize, hashfunc_terminate_uint(hfunc, hctx), host_client->downloadfn);
		ClientReliableWrite_Begin (cl, svc_stufftext, 2+strlen(s));
		ClientReliableWrite_String(cl, s);

		VFS_CLOSE(host_client->download);
		host_client->send_message = true;
		host_client->download = NULL;
		host_client->downloadsize = 0;
	}
	else if (start != cl->downloadacked || !size)
	{
		//packetloss
		VFS_SEEK(cl->download, cl->downloadacked);
		cl->downloadcount = cl->downloadacked;
	}
	else
		cl->downloadacked = start+size;	//successful packet
}
#endif

static void SV_NextChunkedDownload(unsigned int chunknum, int ezpercent, int ezfilenum, int chunks)
{
	char buffer[DLBLOCKSIZE];
	qbyte oobdata[1+ (sizeof("\\chunk")-1) + 4 + 1 + 4 + DLBLOCKSIZE];
	sizebuf_t *msg, msg_oob;
	int i;
	int error = false;
//can't support this yet. at least forcing to 1 avoids too bad infinite loops. this can be a nasty dos attack on a server.  	if (chunks < 1)
		chunks = 1;

	msg = &host_client->datagram;

	if (chunknum == -1)
		error = 2;	//silent, don't report it
	else if (chunknum*DLBLOCKSIZE > host_client->downloadsize)
	{
		SV_ClientTPrintf (host_client, PRINT_HIGH, "Warning: Invalid file chunk requested %u to %u of %u.\n", chunknum*DLBLOCKSIZE, (chunknum+1)*DLBLOCKSIZE, host_client->downloadsize);
		error = 2;
	}

	if (!error && VFS_SEEK (host_client->download, (qofs_t)chunknum*DLBLOCKSIZE) == false)
		error = true;
	else
	{
		if (host_client->downloadcount < chunknum*DLBLOCKSIZE)
			host_client->downloadcount = chunknum*DLBLOCKSIZE;
	}

	
	while (!error && chunks > 0)
	{
		if ((host_client->datagram.cursize + DLBLOCKSIZE+5+50 > host_client->datagram.maxsize) || (host_client->datagram.cursize + DLBLOCKSIZE+5 > 1400))
		{
			//would overflow the packet, or result in (ethernet) fragmentation and high packet loss.
			msg = &msg_oob;

			if (!ezfilenum)	//can't oob it
				return;

			if (host_client->waschoked)
				return;	//don't let chunked downloads flood out the standard packets.

			if (!Netchan_CanPacket(&host_client->netchan, SV_RateForClient(host_client)))
				return;
		}

		i = VFS_READ (host_client->download, buffer, DLBLOCKSIZE);

		if (i > 0)
		{
			if (msg == &msg_oob)
			{
				msg = &msg_oob;
				msg->cursize = 0;
				msg->maxsize = sizeof(oobdata);
				msg->currentbit = 0;
				msg->packing = SZ_RAWBYTES;
				msg->allowoverflow = 0;
				msg->overflowed = 0;
				msg->data = oobdata;
				MSG_WriteByte(msg, A2C_PRINT);
				SZ_Write(msg, "\\chunk", 6);
				MSG_WriteLong(msg, ezfilenum);	//echoing the file num is used so the packets don't go out of sync.
			}

			if (i != DLBLOCKSIZE)
				memset(buffer+i, 0, DLBLOCKSIZE-i);

			MSG_WriteByte(msg, svc_download);
			MSG_WriteLong(msg, chunknum);
			SZ_Write(msg, buffer, DLBLOCKSIZE);

			if (msg == &msg_oob)
			{
				Netchan_OutOfBand(NCF_SERVER, &host_client->netchan.remote_address, msg_oob.cursize, msg_oob.data);
				Netchan_Block(&host_client->netchan, msg_oob.cursize, SV_RateForClient(host_client));
				host_client->netchan.bytesout += msg_oob.cursize;
			}
		}
		else if (i < 0)
			error = true;

		chunks--;
		chunknum++;
	}

	if (error)
	{
		VFS_CLOSE (host_client->download);
		host_client->download = NULL;

		if (error != 2)
		{/*work around for ezquake*/
			ClientReliableWrite_Begin (host_client, svc_download, 10+strlen(host_client->downloadfn));
			ClientReliableWrite_Long (host_client, -1);
			ClientReliableWrite_Long (host_client, -3);
			ClientReliableWrite_String (host_client, host_client->downloadfn);
		}

#ifdef NQPROT
		host_client->downloadstarted = false;
#endif

#if defined(HAVE_LEGACY) && defined(MVD_RECORDING)
		SV_DownloadQueueNext(host_client);
#endif
	}
}

/*
==================
SV_NextDownload_f
==================
*/
void SV_NextDownload_f (void)
{
	qbyte	buffer[1024];
	int		r;
	int		percent;
	int		size;

	if (!host_client->download)
		return;

#ifdef PEXT_CHUNKEDDOWNLOADS
	if (host_client->fteprotocolextensions & PEXT_CHUNKEDDOWNLOADS)
	{
		if (Cmd_Argc() < 2)
			SV_NextChunkedDownload(atoi(Cmd_Argv(1)), atoi(Cmd_Argv(2)), atoi(Cmd_Argv(3)), atoi(Cmd_Argv(4)));
		else
			SV_NextChunkedDownload(atoi(Cmd_Argv(1)), atoi(Cmd_Argv(2)), atoi(Cmd_Argv(3)), atoi(Cmd_Argv(4)));
		return;
	}
#endif

	//limit it before storing it, as what's left of a big file won't fit in an int.
	if (host_client->downloadcount >= host_client->downloadsize)
		r = 0;
	else if (host_client->downloadsize - host_client->downloadcount > 768)
		r = 768;
	else
		r = host_client->downloadsize - host_client->downloadcount;
	/*
#ifdef PEXT_ZLIBDL
	if (host_client->protocolextensions & PEXT_ZLIBDL)
	{
		if (r>1024)	//expect a little more.
			r=1024;
	}
	else
#endif
		*/
	if (r > 768)
		r = 768;
	r = VFS_READ (host_client->download, buffer, r);
	if (r < 0)
		r = 0;	//read error
	ClientReliableWrite_Begin (host_client, ISQ2CLIENT(host_client)?svcq2_download:svc_download, 6+r);
	ClientReliableWrite_Short (host_client, r);

	host_client->downloadcount += r;
	size = host_client->downloadsize;

	if (host_client->downloadcount < size)
	{
		if (!size)
			size = 1;

		percent = (double)host_client->downloadcount*100.0/size;
		percent = bound(0, percent, 99);
	}
	else
		percent = 100;

#ifdef PEXT_ZLIBDL
	if (host_client->fteprotocolextensions & PEXT_ZLIBDL)
	{
		ClientReliableWrite_Byte (host_client, percent+101);
		ClientReliableWrite_ZLib (host_client, buffer, r);
	}
	else
#endif
	{
		ClientReliableWrite_Byte (host_client, percent);
		ClientReliableWrite_SZ (host_client, buffer, r);
	}

	if (host_client->downloadcount < host_client->downloadsize)
		return;

	VFS_CLOSE (host_client->download);
	host_client->download = NULL;

#if defined(HAVE_LEGACY) && defined(MVD_RECORDING)
	SV_DownloadQueueNext(host_client);
#endif
}

void VARGS OutofBandPrintf(netadr_t *where, char *fmt, ...)
{
	va_list		argptr;
	char	send[1024];

	send[0] = 0xff;
	send[1] = 0xff;
	send[2] = 0xff;
	send[3] = 0xff;
	send[4] = A2C_PRINT;
	va_start (argptr, fmt);
	vsnprintf (send+5, sizeof(send)-5, fmt, argptr);
	va_end (argptr);

	NET_SendPacket (svs.sockets, strlen(send)+1, send, where);
}

/*
  FTESurf Patch 418: ONE TIDY END FOR AN UPLOAD, because there are three ways
  out and before this they did three different subsets of the same four things:
  `snap` cleared the name and left the handle open with the part file on disk,
  the drop path closed the handle and removed whatever the name said BY THEN,
  and a new request overwrote the name from under a live stream.  The partial
  goes for the reason SV_DropClient gives: a truncated sidecar beside a
  recording is read as a digest mismatch, which is the shape of an accusation.
*/
/*
  Silence, not duration: refreshed by every chunk taken below.  A sidecar is one
  768-byte chunk per round trip -- 25s at 30ms, 80s at 150ms, measured off the
  netchan -- so a slow link is nowhere near this, and an armed destination the
  client never answers stops being writable.
*/
#define SV_UPLOADWAIT	120
#define SV_UPLOADASK	15	/*...and how long an ASKED-FOR one waits for its first chunk*/

qboolean SV_UploadStale (client_t *cl)
{
	/*
	  TWO CLOCKS, because two different things are being waited on.

	  With a handle open, bytes really are arriving and the wait is the rest of
	  the transfer: 120 s of SILENCE, refreshed by every chunk.  With no handle
	  the wait is one round trip, and a client that is never going to answer --
	  a journal over its own 4 MiB cap, a staged file already swept, a run whose
	  evidence it simply declines -- would otherwise hold the destination for
	  the full two minutes AND, through the in-flight guard, block the next
	  runs' evidence behind it.  At twenty seconds a run that is six runs.
	*/
	if (!cl->upload)
		return realtime - cl->uploadat > SV_UPLOADASK;
	return realtime - cl->uploadat > SV_UPLOADWAIT;
}

/*
  THE REQUEST STILL CARRIES NO PATH -- it carries the RUN and the KIND.

  `rec_ul_send` used to be a bare word, and the client answered with the lowest
  file it had armed.  That is wrong whenever the answer is late, which two
  reviewers derived independently and which the transport makes ORDINARY: a run
  ends, its sidecar goes out one chunk per round trip, the next run ends and
  re-arms both slots, and the server's request for run A's JOURNAL is then
  answered with run B's SIDECAR -- filed under run A's runid, where the checker
  holds it against run A's signed journal digest and reports a mismatch about a
  player who did nothing wrong.

  The nonce is the run's own, which both ends already have (Patch 416), and the
  kind comes from the extension of the destination the SERVER chose.  Neither
  says anything about the client's filesystem.
*/
void SV_UploadAsk (client_t *cl)
{
	extern cvar_t sv_recupload_https;	//FTESurf Patch 1704
	const char *kind = "";
	size_t l = strlen(cl->uploadfn);

	if (l > 5 && !strcmp(cl->uploadfn + l - 5, ".view"))
		kind = "view";
	else if (l > 4 && !strcmp(cl->uploadfn + l - 4, ".hid"))
		kind = "hid";
	if (!*kind || !*cl->uploadnonce)
	{	/*SV_RecUpload_f validates both; this is the belt for a future caller*/
		Con_DPrintf("SV_UploadAsk: %s has no run to ask about\n", cl->uploadfn);
		return;
	}
	/*Old clients never offered the separate raw-upload consent control. Keep
	  their angle sidecars, but do not request a raw journal from them.*/
	if (!strcmp(kind, "hid") && strcmp(InfoBuf_ValueForKey(&cl->userinfo, "fshidhttp"), "1"))
	{
		Con_DPrintf("sv_recupload: raw journal not requested from legacy client\n");
		Q_strncpyz(cl->uploadfn, cl->uploadnext, sizeof(cl->uploadfn));
		*cl->uploadnext = 0;
		if (*cl->uploadfn)
			SV_UploadAsk(cl);
		else
			SV_UploadCancel(cl);
		return;
	}
	/*P774: capable clients post journals to the fixed HTTPS collector. The
	  basename still comes from SSQC's destination, not the client's path.
	  No netchan destination remains armed and no empty .hid is published.
	  FTESurf Patch 1704: views too, on a server with sv_recupload_https 1 (the
	  official lobbies), from clients that say so (fsviewhttp); over the netchan 23
	  of 51 asked views landed. The client queues its POSTs, so the journal after
	  the view is asked for at once.*/
	if (((!strcmp(kind, "hid") && !*cl->uploadnext &&
		  !strcmp(InfoBuf_ValueForKey(&cl->userinfo, "fshidhttp"), "1")) ||
		 (!strcmp(kind, "view") && sv_recupload_https.ival &&
		  !strcmp(InfoBuf_ValueForKey(&cl->userinfo, "fsviewhttp"), "1"))) &&
		!strncmp(cl->uploadfn, "data/evidence/", 14))
	{
		const char *map = cl->uploadfn + 14;
		const char *slash = strchr(map, '/');
		const char *p;
		qboolean valid = true;
		char mapname[65], runid[97], command[320];
		size_t ext = strlen(kind) + 1;		/*".hid" or ".view"*/
		size_t ml = slash ? (size_t)(slash - map) : 0;
		size_t rl = (slash && strlen(slash + 1) > ext) ? strlen(slash + 1) - ext : 0;
		for (p = map; slash && *p; p++)
			if (!( (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
				(*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || (*p == '+' && p < slash) || p == slash ||
				(*p == '.' && (p < slash || p == cl->uploadfn + l - ext)) ))
				valid = false;
		if (valid && ml && ml < sizeof(mapname) && rl && rl < sizeof(runid) && *map != '+' && *map != '-' && *map != '.' && !strstr(map, ".."))	//surfd's MAP
		{
			Q_strncpyz(mapname, map, ml + 1);
			Q_strncpyz(runid, slash + 1, rl + 1);
			Q_snprintfz(command, sizeof(command), "rec_ul_http %s %s %s %s\n", cl->uploadnonce, kind, mapname, runid);
			ClientReliableWrite_Begin(cl, svc_stufftext, strlen(command) + 2);
			ClientReliableWrite_String(cl, command);
			Con_Printf("sv_recupload: asked %s for %s over HTTPS\n", cl->name, cl->uploadfn);	//the route, in production logs
			if (*cl->uploadnext)
			{	//the journal after the view (SV_RecUpload_f's order)
				Q_strncpyz(cl->uploadfn, cl->uploadnext, sizeof(cl->uploadfn));
				*cl->uploadnext = 0;
				SV_UploadAsk(cl);
			}
			else
				SV_UploadCancel(cl);
			return;
		}
	}
	cl->uploadwant = true;
	ClientReliableWrite_Begin (cl, svc_stufftext, 64);
	ClientReliableWrite_String (cl, va("rec_ul_send %s %s\n", cl->uploadnonce, kind));
}

void SV_UploadPartName (client_t *cl, char *buf, size_t bufsize)
{
	Q_snprintfz(buf, bufsize, "%s.part", cl->uploadfn);
}

void SV_UploadCancel (client_t *cl)
{
	char part[MAX_QPATH+8];

	if (cl->upload)
	{
		VFS_CLOSE(cl->upload);
		cl->upload = NULL;
		if (*cl->uploadfn)
		{
			SV_UploadPartName(cl, part, sizeof(part));
			FS_Remove(part, FS_GAMEONLY);
		}
	}
	*cl->uploadfn = 0;
	*cl->uploadnext = 0;
	cl->uploadgot = 0;
	cl->uploadat = 0;
	cl->uploadrec = false;
	cl->uploadwant = false;
	cl->uploadseq = -1;
	*cl->uploadnonce = 0;
}

/*
==================
SV_NextUpload
==================
*/
void SV_NextUpload (void)
{
	int		percent;
	int		size;
	extern cvar_t sv_uploadmax;	//FTESurf Patch 418

	/*
	  FTESurf Patch 418: THE LENGTH IS THE CLIENT'S AND IS TREATED AS SUCH, AND
	  IT IS READ AND CLAMPED BEFORE ANY BRANCH.

	  MSG_ReadShort SIGN-EXTENDS, so 0xffff arrives as -1.  That decremented the
	  byte counter the cap below depends on and handed VFS_WRITE a negative
	  length; nothing checked it against the bytes actually in the packet
	  either, so a large positive size copied whatever followed the message --
	  net_message_buffer is one 64 KB global shared by every inbound datagram --
	  into an evidence file.

	  The first fix clamped only the path that WRITES, and the "nothing armed"
	  exit below still read the raw short to drain the packet.  That was worse
	  than the bug it left: MSG_ReadSkip(-4) REWINDS the read cursor four bytes,
	  back onto the clc_upload byte it just consumed, and sets msg_badread only
	  if the cursor goes below zero -- which it does not.  The clc parse loop
	  then reads the same command forever.  ONE PACKET FROM ANY CONNECTED
	  CLIENT, AT ANY TIME, AND THE SERVER SPINS AT 100% UNTIL IT IS KILLED.
	  Reading and clamping once, above every exit, is the only shape of this
	  that stays correct when someone adds a third exit.
	*/
	size = MSG_ReadShort ();
	percent = MSG_ReadByte ();
	if (size < 0)
		size = 0;
	if (size > net_message.cursize - MSG_GetReadCount())
		size = net_message.cursize - MSG_GetReadCount();
	if (size < 0)
		size = 0;

	/*
	  AN UNANSWERED REQUEST EXPIRES.  `sv_recupload` arms a destination and then
	  waits on the client; before this it waited for the rest of the connection.
	  The two request sites test the same age (SV_UploadStale), because a client
	  that goes silent AFTER opening the file cannot be reached from here at
	  all -- it never sends again, which was one packet's worth of permanent
	  exemption from evidence collection.
	*/
	if (*host_client->uploadfn && SV_UploadStale(host_client))
	{
		Con_Printf("%s: %s stopped sending -- destination dropped\n",
			host_client->name, host_client->uploadfn);
		SV_UploadCancel(host_client);
	}

	/*
	  AND A CHUNK WE DID NOT ASK FOR IS NOT TAKEN.  The protocol is strictly one
	  chunk per request -- the client sends one and waits for `nextul` -- so the
	  server has no reason to accept a second before it asks, and accepting them
	  was the whole rate story: a modified client could push at its full
	  upstream into a destination bounded only by sv_uploadmax, which a new run
	  resets.  With the handshake enforced the rate is one chunk per server
	  frame, which is what the honest client already does.
	*/
	if (!*host_client->uploadfn || !host_client->uploadwant)
	{
		SV_ClientTPrintf(host_client, PRINT_HIGH, "Upload denied\n");
		ClientReliableWrite_Begin (host_client, svc_stufftext, 8);
		ClientReliableWrite_String (host_client, "stopul\n");
		MSG_ReadSkip(size);
		return;
	}
	host_client->uploadwant = false;

	/*
	  AND ONE CHUNK PER PACKET, WHICH IS NOT THE SAME TEST.  `uploadwant` is set
	  when `nextul` is QUEUED into the reliable buffer, and the clc loop runs
	  every command in a datagram before any of it is sent -- so two chunks in
	  one packet both passed the flag, and the second could be written into a
	  destination the server had not asked about yet (the completion of the
	  first promotes the second destination in the same loop).  The sequence
	  number is what makes "one per request" true rather than intended.
	*/
	if (host_client->uploadseq == host_client->netchan.incoming_sequence)
	{
		Con_DPrintf("%s: second upload chunk in one packet, ignored\n", host_client->name);
		MSG_ReadSkip(size);
		return;
	}
	host_client->uploadseq = host_client->netchan.incoming_sequence;

	if (!host_client->upload)
	{
		/*
		  WRITTEN TO `<name>.part` AND RENAMED AT THE END, which is what the
		  recorder does with `data/parts/` and for the same reason: a file that
		  stops halfway is not the file the client signed a digest for, and a
		  truncated `.view` sitting beside a recording reads as "does not match
		  the committed digest" -- an accusation about a player whose power went
		  out.  Every clean teardown already deleted the partial; a SIGKILL or a
		  crash cannot, and the rename is what covers those.
		*/
		char part[MAX_QPATH+8];
		SV_UploadPartName(host_client, part, sizeof(part));
		FS_CreatePath(part, FS_GAMEONLY);
		host_client->upload = FS_OpenVFS(part, "wb", FS_GAMEONLY);
		if (!host_client->upload)
		{
			Sys_Printf("Can't create %s\n", part);
			ClientReliableWrite_Begin (host_client, svc_stufftext, 8);
			ClientReliableWrite_String (host_client, "stopul\n");
			/*AND THE PAYLOAD IS STILL DRAINED.  Returning without the skip left
			  the client's file data to be parsed as protocol by the clc loop --
			  the one exit of the three that forgot it.*/
			MSG_ReadSkip(size);
			SV_UploadCancel(host_client);
			return;
		}
		Con_Printf("Receiving %s from %d...\n", host_client->uploadfn, host_client->userid);
		if (host_client->remote_snap)
			OutofBandPrintf(&host_client->snap_from, "Server receiving %s from %d...\n", host_client->uploadfn, host_client->userid);
	}

	/*
	  FTESurf Patch 418: A CAP, because this is now reachable for something
	  other than a screenshot.  Declared here rather than in a header on the
	  file's own precedent -- sv_minping and sv_listen_nq do the same.  The client decides how many chunks it sends and
	  the server wrote every one of them; on a twelve-lobby box sharing one data
	  directory, "as many bytes as the client feels like" is a disk the operator
	  does not own.  The evidence this exists for is a few hundred KB, the
	  client's own cap is 4 MB, and a client that walks past this one has
	  stopped being the client we asked.
	*/
	host_client->uploadgot += size;
	if (host_client->uploadgot > sv_uploadmax.ival && sv_uploadmax.ival > 0)
	{
		Con_Printf("%s upload from %d exceeded %i bytes -- dropped\n",
			host_client->uploadfn, host_client->userid, sv_uploadmax.ival);
		SV_UploadCancel(host_client);	/*one teardown, not a fourth copy of it*/
		ClientReliableWrite_Begin (host_client, svc_stufftext, 8);
		ClientReliableWrite_String (host_client, "stopul\n");
		MSG_ReadSkip(size);
		return;
	}

	host_client->uploadat = realtime;	/*a chunk landed; the silence timer restarts*/
	VFS_WRITE (host_client->upload, net_message.data + MSG_GetReadCount(), size);
	MSG_ReadSkip(size);

	if (percent != 100)
	{
		host_client->uploadwant = true;
		ClientReliableWrite_Begin (host_client, svc_stufftext, 8);
		ClientReliableWrite_String (host_client, "nextul\n");
	}
	else
	{
		char part[MAX_QPATH+8];
		SV_UploadPartName(host_client, part, sizeof(part));
		VFS_CLOSE (host_client->upload);
		host_client->upload = NULL;

		/*
		  `percent` IS THE CLIENT'S BYTE AND THE SERVER HAS NO EXPECTED LENGTH,
		  so "completed" means "the client says so".  The count goes in the line
		  because without it a one-byte upload and a real sidecar read the same
		  in a log, and an EMPTY one is thrown away: nothing legitimate produces
		  it (CL_StartUploadFile refuses a zero-length file), and a zero-byte
		  file under a runid is the digest mismatch this patch keeps saying it
		  will not manufacture.  Anything else that arrives short is kept and
		  fails the digest, which is the honest outcome -- the checker is the
		  place that judgement belongs.
		*/
		if (!host_client->uploadgot)
		{
			Con_Printf("%s: %s completed with no data -- discarded\n",
				host_client->name, host_client->uploadfn);
			FS_Remove(part, FS_GAMEONLY);
		}
		else
		{
			FS_Remove(host_client->uploadfn, FS_GAMEONLY);
			if (!FS_Rename(part, host_client->uploadfn, FS_GAMEONLY))
			{	/*AND THEN IT IS NOT COMPLETED.  Printing both lines said the
				  file was in place on the line after saying it could not be put
				  there, and left a `.part` that nothing could find again --
				  `uploadfn` is cleared two lines below.*/
				Con_Printf("%s: cannot rename %s into place -- discarded\n",
					host_client->name, part);
				FS_Remove(part, FS_GAMEONLY);
			}
			else
				Con_Printf("%s upload completed, %i bytes.\n",
					host_client->uploadfn, host_client->uploadgot);
		}

		if (host_client->remote_snap)
		{
			char *p;

			if ((p = strchr(host_client->uploadfn, '/')) != NULL)
				p++;
			else
				p = host_client->uploadfn;
			OutofBandPrintf(&host_client->snap_from, "%s upload completed.\nTo download, enter:\ndownload %s\n",
				host_client->uploadfn, p);
		}
		*host_client->uploadfn = 0;	//don't let it get overwritten again

		/*
		  FTESurf Patch 418: THE SECOND FILE, IF ONE WAS ASKED FOR.  An upload
		  is a single stream through one netchan, so a run's two evidence files
		  go one after the other -- and the moment to ask for the second is the
		  moment the first finishes, which is here and nowhere else.  The client
		  chooses WHICH file that is, out of what its gamecode armed; this only
		  names where the server's copy lands.
		*/
		if (*host_client->uploadnext)
		{
			/*THE PROMOTED DESTINATION SETS ITS OWN STATE rather than inheriting
			  whatever the last one left.  Only sv_recupload ever fills
			  `uploadnext`, so this is always evidence and never a screenshot --
			  but an operator `snap` landing in the request window used to leave
			  `uploadrec` false and `remote_snap` true, which turned the
			  completion into a `download data/evidence/...` line sent to
			  whoever held the rcon, and turned a decline into a broadcast
			  about a screenshot nobody asked for.*/
			Q_strncpyz(host_client->uploadfn, host_client->uploadnext, sizeof(host_client->uploadfn));
			*host_client->uploadnext = 0;
			host_client->uploadgot = 0;
			host_client->uploadat = realtime;
			host_client->uploadrec = true;
			host_client->remote_snap = false;
			host_client->uploadwant = true;
			SV_UploadAsk(host_client);
		}
		else
		{	/*NOTHING FOLLOWS, so the rest of the state goes too.  `uploadfn` was
			  cleared above and the other five were not, which left `uploadrec`
			  true with nothing armed -- so a later `snap` from that client
			  logged "refused evidence upload" about a player who had in fact
			  sent theirs.*/
			host_client->uploadgot = 0;
			host_client->uploadat = 0;
			host_client->uploadrec = false;
			host_client->uploadwant = false;
			host_client->uploadseq = -1;
			*host_client->uploadnonce = 0;
		}
	}
}

#ifdef VOICECHAT
/*
Pivicy issues:
By sending voice chat to a server, you are unsure who might be listening.
Voice can be recorded to an mvd, potentially including voice.
Spectators tracvking you are able to hear team chat of your team.
You're never quite sure if anyone might join the server and your team before you finish saying a sentance.
You run the risk of sounds around you being recorded by quake, including but not limited to: TV channels, loved ones, phones, YouTube videos featuring certain moans.
Default on non-team games is to broadcast.
*/

#define VOICE_RING_SIZE 512 /*POT*/
struct
{
	struct voice_ring_s
	{
			unsigned int sender;
			unsigned char receiver[(MAX_CLIENTS+7)/8];
			unsigned char gen;
			unsigned char seq;
			unsigned int datalen;
			unsigned char data[1024];
	} ring[VOICE_RING_SIZE];
	unsigned int write;
} voice;
void SV_VoiceReadPacket(void)
{
	unsigned int vt = host_client->voice_target;
	unsigned int j;
	struct voice_ring_s *ring;
	unsigned short bytes;
	client_t *cl;
	unsigned char data[sizeof(voice.ring[0].data)];
	unsigned char gen = MSG_ReadByte();
	unsigned char seq = MSG_ReadByte();
	/*read the data from the client*/
	bytes = MSG_ReadShort();
	//voice data does not get echoed to the sender unless sv_voip_echo is on too, which is rarely the case, so no worries about leaking the mute+deaf talking-to-yourself thing
	//FTESurf P2068: only a player who has joined may talk (cs_connected clients were heard by everyone)
	if (bytes > sizeof(data) || (host_client->penalties & (BAN_MUTE|BAN_VMUTE)) || !sv_voip.ival || host_client->state != cs_spawned)
	{
		MSG_ReadSkip(bytes);
		return;
	}
	MSG_ReadData(data, bytes);
	if (msg_badread)
		return;	//FTESurf P2068: cut off, so it is never queued (the reader then drops the sender)
	ring = &voice.ring[voice.write & (VOICE_RING_SIZE-1)];
	voice.write++;
	memcpy(ring->data, data, bytes);

	ring->datalen = bytes;
	ring->sender = host_client - svs.clients;
	ring->gen = gen;
	ring->seq = seq;

	/*broadcast it its to their team, and its not teamplay*/
	if (vt == VT_TEAM && (!teamplay.ival || coop.ival))
		vt = VT_ALL;

	/*figure out which team members are meant to receive it*/
	for (j = 0; j < (MAX_CLIENTS+7)/8; j++)
		ring->receiver[j] = 0;
	for (j = 0, cl = svs.clients; j < svs.allocated_client_slots; j++, cl++)
	{
		if (cl->state != cs_spawned && cl->state != cs_connected)
			continue;
		/*spectators may only talk to spectators*/
		if (host_client->spectator && !sv_spectalk.ival)
			if (!cl->spectator)
				continue;

		if (cl->penalties & BAN_DEAF)
			continue;

		if (vt == VT_TEAM)
		{
			// the spectator team
			if (host_client->spectator)
			{
				if (!cl->spectator)
					continue;
			}
			else
			{
				if (strcmp(cl->team, host_client->team) || cl->spectator)
					continue;	// on different teams
			}
		}
		else if (vt == VT_NONMUTED)
		{
			//FTESurf Patch 270: &7, not &3.  The array is (MAX_CLIENTS+7)/8
			//bytes, i.e. EIGHT bits per byte, and >>3 already picked the byte --
			//so the bit index has to be the low THREE bits.  With &3 only bits
			//0-3 of each byte are ever touched and clients 4-7 alias onto 0-3,
			//12-15 onto 8-11, and so on.  Eight sites, all of them this typo.
			if (host_client->voice_mute[j>>3] & (1<<(j&7)))
				continue;
		}
		else if (vt == VT_SPECSELF)
		{
			//spectators spectating self hear it.
			//self hears it (for demos, voip_echo stops it from actually being echoed)
			if (!host_client->spectator || host_client->spec_track != host_client-svs.clients)
				if (j != host_client-svs.clients)
					continue;
		}
		else if (vt >= VT_PLAYERSLOT0)
		{
			if (j != vt - VT_PLAYERSLOT0)
				continue;
		}

		ring->receiver[j>>3] |= 1<<(j&7);	//FTESurf Patch 270: &7 -- see above
	}

#ifdef MVD_RECORDING
	if (sv.mvdrecording && sv_voip_record.ival && !(sv_voip_record.ival == 2 && !host_client->spectator))
	{
		sizebuf_t *msg;
		// non-team messages should be seen always, even if not tracking any player
		if (vt == VT_ALL && (!host_client->spectator || sv_spectalk.ival))
		{
			msg = MVDWrite_Begin (dem_all, 0, ring->datalen+6);
		}
		else
		{
			unsigned int cls;
			cls = ring->receiver[0] |
				(ring->receiver[1]<<8) |
				(ring->receiver[2]<<16) |
				(ring->receiver[3]<<24);
			//FIXME: 32 maxplayers limit.
			msg = MVDWrite_Begin (dem_multiple, cls, ring->datalen+6);
		}

		MSG_WriteByte(msg, svcfte_voicechat);
		MSG_WriteByte(msg, ring->sender);
		MSG_WriteByte(msg, ring->gen);
		MSG_WriteByte(msg, ring->seq);
		MSG_WriteShort(msg, ring->datalen);
		SZ_Write(msg, ring->data, ring->datalen);
	}
#endif
}
void SV_VoiceInitClient(client_t *client)
{
	client->voice_target = VT_TEAM;
	client->voice_active = false;
	client->voice_read = voice.write;
	memset(client->voice_mute, 0, sizeof(client->voice_mute));
}
void SV_VoiceSendPacket(client_t *client, sizebuf_t *buf)
{
	unsigned int clno;
	qboolean send;
	struct voice_ring_s *ring;

	if (client->controller)
		client = client->controller;
	clno = client - svs.clients;

	if (!(client->fteprotocolextensions2 & PEXT2_VOICECHAT))
		return;
	if (!client->voice_active || client->num_backbuf)
	{
		client->voice_read = voice.write;
		return;
	}

	while(client->voice_read < voice.write)
	{
		/*they might be too far behind*/
		if (client->voice_read+VOICE_RING_SIZE < voice.write)
			client->voice_read = voice.write - VOICE_RING_SIZE;

		ring = &voice.ring[(client->voice_read) & (VOICE_RING_SIZE-1)];

		/*figure out if it was for us*/
		send = false;
		if (ring->receiver[clno>>3] & (1<<(clno&7)))	//FTESurf Patch 270: &7
			send = true;

		/*if you're spectating, you can hear whatever your tracked player can hear*/
		if (host_client->spectator && host_client->spec_track && host_client->spec_track <= sv.allocated_client_slots)
			if (ring->receiver[(host_client->spec_track-1)>>3] & (1<<((host_client->spec_track-1)&7)))	//FTESurf Patch 270: &7
				send = true;


		if (client->voice_mute[ring->sender>>3] & (1<<(ring->sender&7)))	//FTESurf Patch 270: &7
			send = false;

		if (ring->sender == clno && !sv_voip_echo.ival)
			send = false;

		/*additional ways to block voice*/
		if (client->download)
			send = false;

		if (send)
		{
			if (buf->maxsize - buf->cursize < ring->datalen+6)
				break;
			MSG_WriteByte(buf, svcfte_voicechat);
			MSG_WriteByte(buf, ring->sender);
			MSG_WriteByte(buf, ring->gen);
			MSG_WriteByte(buf, ring->seq);
			MSG_WriteShort(buf, ring->datalen);
			SZ_Write(buf, ring->data, ring->datalen);
		}
		client->voice_read++;
	}
}

void SV_Voice_Ignore_f(void)
{
	unsigned int other;
	int type = 0;

	if (Cmd_Argc() < 2)
	{
		/*only a name = toggle*/
		type = 0;
	}
	else
	{
		/*mute if 1, unmute if 0*/
		if (atoi(Cmd_Argv(2)))
			type = 1;
		else
			type = -1;
	}
	other = atoi(Cmd_Argv(1));
	if (other >= svs.allocated_client_slots)
		return;

	switch(type)
	{
	case -1:
		host_client->voice_mute[other>>3] &= ~(1<<(other&7));	//FTESurf Patch 270: &7
		break;
	case 0:
		host_client->voice_mute[other>>3] ^= (1<<(other&7));	//FTESurf Patch 270: &7
		break;
	case 1:
		host_client->voice_mute[other>>3] |= (1<<(other&7));	//FTESurf Patch 270: &7
	}
}
void SV_Voice_Target_f(void)
{
	unsigned int other;
	char *t = Cmd_Argv(1);
	char *v = Cmd_Argv(2);
	qboolean verbose = *v?atoi(v):host_client->voice_active;
	if (!strcmp(t, "team"))
	{
		host_client->voice_target = VT_TEAM;
		if (verbose)
		{
			if (teamplay.ival)
				SV_ClientTPrintf(host_client, PRINT_HIGH, "Now sending voice to team\n");
			else
				SV_ClientTPrintf(host_client, PRINT_HIGH, "Now sending voice to all (no teamplay)\n");
		}
	}
	else if (!strcmp(t, "all"))
	{
		host_client->voice_target = VT_ALL;
		if (verbose)
			SV_ClientTPrintf(host_client, PRINT_HIGH, "Now sending voice to all\n");
	}
	else if (!strcmp(t, "specself"))
	{
		host_client->voice_target = VT_SPECSELF;
		if (verbose)
			SV_ClientTPrintf(host_client, PRINT_HIGH, "Now sending voice to your personal admirers\n");
	}
	else if (!strcmp(t, "nonmuted"))
	{
		host_client->voice_target = VT_NONMUTED;
		if (verbose)
			SV_ClientTPrintf(host_client, PRINT_HIGH, "Now sending voice to all people you've not ignored\n");
	}
	else if (*t >= '0' && *t <= '9')
	{
		other = atoi(t);
		if (other >= svs.allocated_client_slots)
		{
			if (verbose)
				SV_ClientTPrintf(host_client, PRINT_HIGH, "Invalid client\n");
			return;
		}
		host_client->voice_target = VT_PLAYERSLOT0 + other;
		if (verbose)
		{
			if (host_client->state >= cs_connected)
				SV_ClientTPrintf(host_client, PRINT_HIGH, "Now sending voice only to %s\n", host_client->name);
			else
				SV_ClientTPrintf(host_client, PRINT_HIGH, "Now sending voice only to player slot %i, if someone occupies it\n", other);
		}
	}
	else
	{
		/*don't know who you mean, futureproofing*/
		host_client->voice_target = VT_TEAM;
		if (verbose)
			SV_ClientTPrintf(host_client, PRINT_HIGH, "Now sending voice to team\n");
	}
}
void SV_Voice_MuteAll_f(void)
{
	host_client->voice_active = false;
}
void SV_Voice_UnmuteAll_f(void)
{
	host_client->voice_active = true;
}
#else
void SV_Voice_UnmuteAll_f(void)
{	//no-op
}
#endif

int SV_FindRemotePackage(const char *package, char *url, size_t urlsize)
{
	//basedir/gamedir/curl_urls.txt contains something like:
	//maps_*.pk3 https://host/maps/
	//* https://host/gamedir/

	//or something.

	vfsfile_t *f;
	char line[512];

	//filter out the gamedir, so different gamedirs can have different sets of urls.
	//(useful for eg pakN.pak, if it were not blocked elsewhere)
	char *sep = strchr(package, '/');
	if (sep && sep-package<sizeof(line))
	{
		sep++;
		memcpy(line, package, sep-package);
		line[sep-package] = 0;
		//line is now 'gamedir/', sep is the gamedirless package

		/*compat with xonotic*/
		Q_strncatz(line, "curl_urls.txt", sizeof(line));
		f = FS_OpenVFS(line, "rb", FS_ROOT);	//this is for server admins to deal with. urls are too unreliable for paks.
		if (f)
		{
			char pattern[256];
			char *e;
			while (VFS_GETS(f, line, sizeof(line)))
			{
				e = COM_ParseOut(line, pattern, sizeof(pattern));
				if (*pattern && wildcmp(pattern, sep))
				{
					COM_ParseOut(e, url, urlsize);
					Q_strncatz(url, sep, urlsize);
					VFS_CLOSE(f);
					return DLERR_SV_REDIRECTPACK;
				}
			}
			VFS_CLOSE(f);
		}
	}

	//curl stuff is explicit so goes first.
	//NOW try the package manager. probably it'll just redirect to the dlcache dir.
//	if (PM_HandleRedirect(package, url, urlsize))
//		return DLERR_SV_PACKAGE;

	if (*fs_dlURL.string)
	{	//a fallback, though the above mechanism allows for a wildcard for all.
		if (strlen(fs_dlURL.string)+strlen(package) < urlsize)
		{
			Q_snprintfz(url, urlsize, "%s%s", fs_dlURL.string, package);
			return DLERR_SV_REDIRECTPACK;
		}
		//too long for the reply, so look for the package itself instead.
	}
	return DLERR_FILENOTFOUND;
}

//Use of this function is on name only.
//Be aware that the maps directory should be restricted based on weather the file was from a pack file
//this is to preserve copyright - please do not breach due to a bug.
qboolean SV_AllowDownload (const char *name)
{
	extern	cvar_t	allow_download;
	extern	cvar_t	allow_download_skins;
	extern	cvar_t	allow_download_models;
	extern	cvar_t	allow_download_sounds;
	extern	cvar_t	allow_download_particles;
	extern	cvar_t	allow_download_demos;
	extern	cvar_t	allow_download_maps;
	extern	cvar_t	allow_download_textures;
	extern	cvar_t	allow_download_packages;
	extern	cvar_t	allow_download_wads;
	extern	cvar_t	allow_download_root;
	extern	cvar_t	allow_download_logs;
	extern	cvar_t	allow_download_configs;
	extern	cvar_t	allow_download_locs;
	extern	cvar_t	allow_download_copyrighted;
	extern	cvar_t	allow_download_other;
	extern	cvar_t	sv_allow_download_anything;	//nettest P37
	char cleanname[MAX_QPATH];
	char ext[8];
	int i=0;
	if (strlen(name) >= MAX_QPATH)
		return false;
	do
	{
		cleanname[i++] = *name;
	} while(*name++);
	name = cleanname;

	//allowed at all?
	if (!allow_download.ival)
		return false;

	//no subdirs?
	if (strstr (name, ".."))	//no under paths.
		return false;
	if (*name == '.')	//relative is pointless
		return false;
	if (*name == '/')	//no absolute.
		return false;
	if (strchr(name, ':'))	//no drives, alternative resources, etc. the filesystem should refuse such a file so this should just be paranoia.
		return false;
	if (strchr(name, '\\'))	//no windows paths - grow up you lame windows users.
		return false;

	COM_FileExtension(name, ext, sizeof(ext));

	//block attempts to download logs
	if (!Q_strcasecmp("log", ext))
		return !!allow_download_logs.value;
	if (Q_strncasecmp(name,	"logs/", 5) == 0)
		return !!allow_download_logs.value;

	//nettest P37: sv_allow_download_anything also lifts the per-type asset gates (allow_download_other/
	//textures/wads/etc.) so a client can pull EVERY file the map needs from a copy-protected mount - wads,
	//skybox faces (gfx/env/* or materials/skybox/*), and misc assets - in one go. Still NEVER hand out
	//configs (.cfg or config(s)/), which can leak the rcon password (logs are already blocked just above).
	//The copyright (SPF_COPYPROTECTED) veto is lifted separately in SV_LocateDownload.
	if (sv_allow_download_anything.ival)
	{
		if (!Q_strcasecmp("cfg", ext) || !Q_strncasecmp(name, "config/", 7) || !Q_strncasecmp(name, "configs/", 8))
			return false;
		return true;
	}

	if (!Q_strncasecmp(name, "package/", 8))
	{
		//eg: package/id1/foobar.pk3
		if (!Q_strcasecmp("pk4", ext) || !Q_strcasecmp("pk3", ext) || !Q_strcasecmp("pak", ext) || (!Q_strncasecmp(name, "package/downloads/", 18) && !Q_strcasecmp("zip", ext)))
		{
			if (!allow_download_packages.ival)
				return false;
			/*do not permit 'id1/pak1.pak' or 'baseq3/pak0.pk3' or any similarly named packages. such packages would violate copyright, and must be obtained through other means (like buying the damn game)*/
			if (!allow_download_copyrighted.ival && !FS_GetPackageDownloadable(name+8))
				return false;

			return true;
		}
		return false;
	}

	if ((Q_strncasecmp(name,	"maps/", 5) == 0) ||
		(Q_strncasecmp(name,	"levelshots/", 11) == 0) ||
		(Q_strncasecmp(name,	"overviews/", 10) == 0))
		return !!allow_download_maps.value;

	//skins?
	if (Q_strncasecmp(name,	"skins/", 6) == 0)
		return !!allow_download_skins.value;
	//models
	if ((Q_strncasecmp(name,	"progs/", 6) == 0) ||
		(Q_strncasecmp(name,	"models/", 7) == 0) ||
		(Q_strncasecmp(name,	"sprites/", 8) == 0))
		return !!allow_download_models.value;
	//sound
	if (Q_strncasecmp(name,	"sound/", 6) == 0)
		return !!allow_download_sounds.value;
	//particles
	if (Q_strncasecmp(name,	"particles/", 10) == 0)
		return !!allow_download_particles.value;
	//demos
	if (Q_strncasecmp(name,	"demos/", 6) == 0)
		return !!allow_download_demos.value;

	//textures
	if (Q_strncasecmp(name,	"textures/", 9) == 0)
		return !!allow_download_textures.value;

	if (Q_strncasecmp(name,	"locs/", 5) == 0)
		return !!allow_download_locs.value;

	//wads
	if (Q_strncasecmp(name,	"wads/", 5) == 0)
		return !!allow_download_wads.value;
	if (!strchr(name, '/') && !Q_strcasecmp("wad", ext))
		return !!allow_download_wads.value;

	//configs
	if (Q_strncasecmp(name,	"config/", 7) == 0)
		return !!allow_download_configs.value;
	if (!Q_strcasecmp("cfg", ext))
		return !!allow_download_configs.value;

	//pak/pk3s.
	if (!strchr(name, '/') && (!Q_strcasecmp("pk4", ext) || !Q_strcasecmp("pk3", ext) || !Q_strcasecmp("pak", ext)))
	{
		if (Q_strncasecmp(name, "pak", 3))	//don't give out core pak/pk3 files. This matches q3 logic.
			return !!allow_download_packages.value;
		else
			return !!allow_download_packages.value && !!allow_download_copyrighted.value;
	}

	//root of gamedir
	if (!strchr(name, '/') && !allow_download_root.value)
	{
		if (!strcmp(name, "csprogs.dat"))	//we always allow csprogs.dat to be downloaded (if downloads are permitted).
			return true;
		return false;
	}

	//any other subdirs are allowed
	return !!allow_download_other.value;
}

static int SV_LocateDownload(const char *name, flocation_t *loc, char **replacementname, qboolean redirectpaks)
{
	extern	cvar_t	allow_download_anymap, allow_download_pakcontents, allow_download_copyrighted, allow_download_packages;
	extern	cvar_t	sv_allow_download_anything;	//nettest P37
	qboolean copyprotected;
	qboolean found;
	static char tmpname[MAX_QPATH];

//Con_Printf("%s request for %s\n", redirectpaks?"dlsize":"download", name);

	if (replacementname)
		*replacementname = NULL;

#ifdef MVD_RECORDING
	//mvdsv demo downloading support demonum/ -> demos/XXXX (sets up the client paths)
	if (!Q_strncasecmp(name, "demonum/", 8))
	{
		if (replacementname)
		{
			char mvdnamebuffer[MAX_QPATH];
			char *mvdname = SV_MVDNum(mvdnamebuffer, sizeof(mvdnamebuffer), atoi(name+8));
			if (!mvdname)
			{
				SV_ClientPrintf (host_client, PRINT_HIGH, "%s is an invalid MVD demonum.\n", name+8);
				Sys_Printf ("%s requested invalid demonum %s\n", host_client->name, name+8);
				return -1;	//not found
			}
			name = *replacementname = va("demos/%s", mvdname);
			return DLERR_REDIRECTFILE;
		}
	}
#endif

	if (!SV_AllowDownload(name))
	{
		Sys_Printf ("%s denied download of %s due to path/name rules\n", host_client->name, name);
		return DLERR_PERMISSIONS;	//not permitted (even if it exists).
	}

#ifdef MVD_RECORDING
	//mvdsv demo downloading support. demos/ -> demodir (sets up the server paths)
	if (!Q_strncasecmp(name, "demos/", 6) && *sv_demoDir.string)
	{
		Q_snprintfz(tmpname, sizeof(tmpname), "%s/%s", sv_demoDir.string, name+6);		
		found = FS_FLocateFile(name, FSLF_IFFOUND, loc);

		if (!found && *sv_demoDirAlt.string)
		{
			Q_snprintfz(tmpname, sizeof(tmpname), "%s/%s", sv_demoDirAlt.string, name+6);
			found = FS_FLocateFile(name, FSLF_IFFOUND, loc);
		}
		if (found)
			name = tmpname;
	}
	else
#endif

	if (!Q_strncasecmp(name, "package/", 8))
	{
		vfsfile_t *f = NULL;
		searchpath_t *p;
		if (redirectpaks)
		{
			int redir = SV_FindRemotePackage(name+8, tmpname, sizeof(tmpname));
//			can't handle http here. caller won't know what we mean
			if (redir == DLERR_SV_PACKAGE)
			{
Con_Printf("Complex Redirecting %s to %s\n", name, tmpname);
				Q_strncpyz(loc->rawname, tmpname, sizeof(loc->rawname));
				return DLERR_SV_PACKAGE;
			}
			else if (redir == DLERR_SV_REDIRECTPACK)
			{	//probably an http(s) path
Con_Printf("Simple Redirecting %s to %s\n", name, tmpname);
				*replacementname = tmpname;
				return DLERR_SV_REDIRECTPACK;
			}
		}

		p = FS_GetPackage(name+8);
		if (p && !*p->prefix)
		{
			if (FS_GenCachedPakName(name+8, va("%i", p->crc_check), loc->rawname, sizeof(loc->rawname)))
			{
				f = FS_OpenVFS(loc->rawname, "rb", FS_ROOT);	//it was cached
				if (!f)
				{
					Q_strncpyz(loc->rawname, name+8, sizeof(loc->rawname));
					f = FS_OpenVFS(loc->rawname, "rb", FS_ROOT);	//not cached go direct.
				}
			}
			//else some evil path we're best off avoiding
		}
		else
			f = NULL;	//don't let em grab paks we're not using ourselves.
		if (f)
		{
			loc->len = VFS_GETLEN(f);
			VFS_CLOSE(f);
			return DLERR_SV_PACKAGE;	//found package
		}
		else
			return DLERR_FILENOTFOUND;	//not found/unable to open
	}
#ifdef TERRAIN
	else if (Terrain_LocateSection(name, loc))
	{
		found = true;
	}
#endif
	else
		found = FS_FLocateFile(name, FSLF_IFFOUND, loc);

	if (!found && replacementname)
	{
		size_t alt;
		static const char *alternatives[][4] = {
			//orig-path, new-path, orig-ext, new-ext
			//nexuiz qc names [sound/]sound/foo.wav but expects sound/foo.ogg and variations of that (the [sound/] is implied, but ignored)
			{"",		"", ".wav", ".ogg"},	//nexuiz qc names .wav, but the paks use .ogg
			{"sound/", "",	".wav",	".wav"},	//nexuiz qc names sound/ but that's normally implied, resulting in doubles that don't exist in the filesystem
			{"sound/", "",	".wav",	".ogg"}, 	//both of nexuiz's issues at the same time

			//we request wads from textures/*.wad but they could also be simply *.wad
			{"textures/","",".wad",	".wad"}
		};

		for (alt = 0; alt < countof(alternatives); alt++)
		{
			char tryalt[MAX_QPATH];
			char ext[8];
			if (!Q_strncasecmp(name, alternatives[alt][0], strlen(alternatives[alt][0])))
			{
				if (*alternatives[alt][2])
				{
					if (Q_strcasecmp(COM_FileExtension(name, ext, sizeof(ext)), alternatives[alt][2]+1))
						continue;
					memcpy(tryalt, alternatives[alt][1], strlen(alternatives[alt][1]));
					COM_StripExtension(name+strlen(alternatives[alt][0]), tryalt+strlen(alternatives[alt][1]), sizeof(tryalt)-strlen(alternatives[alt][1]));
					COM_DefaultExtension(tryalt, alternatives[alt][3], sizeof(tryalt));
				}
				else
				{
					memcpy(tryalt, alternatives[alt][1], strlen(alternatives[alt][1]));
					Q_strncpyz(tryalt+strlen(alternatives[alt][1]), name+strlen(alternatives[alt][0]), sizeof(tryalt)-strlen(alternatives[alt][1]));
				}
				found = FS_FLocateFile(tryalt, FSLF_IFFOUND, loc);
				if (found)
				{
					Q_snprintfz(tmpname, sizeof(tmpname), "%s", tryalt);
					name = *replacementname = tmpname;
					break;
				}
			}
		}
	}

	if (found)
	{
		const char *pakname = FS_GetPackageDownloadFilename(loc);
		qboolean ispak = loc->search && !(loc->search->flags & SPF_ISDIR);
		copyprotected = loc->search && (loc->search->flags & SPF_COPYPROTECTED);
		if (sv_allow_download_anything.ival)	//nettest P37: opt-in - ignore copy-protection on our own searchpaths so loose copyrighted files (eg a map in a mounted cstrike/) can be sent. The non-copyright allow_download_* gates + path rules still apply.
			copyprotected = false;

		if (replacementname)
		{	//if we're able to redirect it then do so.
			if (ispak && pakname && strchr(pakname, '/'))
			{
				if (allow_download_packages.ival && !(loc->search && (loc->search->flags&SPF_TEMPORARY)))
				{
					if (allow_download_copyrighted.ival || !copyprotected)
					{	//this path is non authoritive, but we shouldn't be pushing people to download files they're not going to be allowed to download.
						Q_snprintfz(tmpname, sizeof(tmpname), "package/%s", pakname);
						*replacementname = tmpname;
						return DLERR_SV_REDIRECTPACK;	//redirect
					}
				}
			}
		}

		if (ispak)
		{
			int pakcontents = (!Q_strncasecmp(name, "maps/", 5)?allow_download_anymap.ival:allow_download_pakcontents.ival);
			if (pakcontents == 2)
			{	//qw-like allow-and-ignore-copyrights, skip the following cases...
			}
			else if (copyprotected)
			{
				Sys_Printf ("%s denied download of %s - it is in a copyrighted pak\n", host_client->name, name);
				return DLERR_PERMISSIONS;
			}
			else if (!pakcontents)
			{	//block it if its entirely disabllowed
				Sys_Printf ("%s denied download of %s - it is in a pak\n", host_client->name, name);
				return DLERR_PERMISSIONS;
			}
		}
		else if (copyprotected)
		{	//not really sure how we can get here, but oh well.
			Sys_Printf ("%s denied download of %s - it is copyrighted\n", host_client->name, name);
			return DLERR_PERMISSIONS;
		}

		if (replacementname && *replacementname)
			return DLERR_SV_REDIRECTPACK;
		return 0;
	}
	return -1;	//not found
}

//this function is only meaningful for nq/qw
void SV_DownloadSize_f(void)
{
	flocation_t loc;
	char *name = Cmd_Argv(1);
	char *redirected = "";

	if (strlen(name) >= MAX_OSPATH)
		return;	//our reply repeats the name, so it has to fit.

	switch(SV_LocateDownload(name, &loc, &redirected, true))
	{
	case DLERR_SV_REDIRECTPACK: /*redirect (the containing package)*/

	case DLERR_REDIRECTFILE: /*redirect (extension difference or so)*/
		name = va("dlsize \"%s\" r \"%s\"\n", name, redirected);
		ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(name));
		ClientReliableWrite_String (host_client, name);
		break;
	default:
	case DLERR_FILENOTFOUND: /*not found*/
		name = va("dlsize \"%s\" e\n", name);
		ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(name));
		ClientReliableWrite_String (host_client, name);
		break;
	case DLERR_PERMISSIONS: /*permission*/
		name = va("dlsize \"%s\" p\n", name);
		ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(name));
		ClientReliableWrite_String (host_client, name);
		break;
	case DLERR_SV_PACKAGE: /*requested file is a package*/
	case 0: /*file exists*/
		name = va("dlsize \"%s\" %u\n", name, (unsigned int)loc.len);
		ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(name));
		ClientReliableWrite_String (host_client, name);
		break;
	}
}

#ifdef MVD_RECORDING

#ifdef HAVE_LEGACY
#define SV_DLQUEUE_MAX 32	//FTESurf P2032: demos that may wait in the queue (each one added copies the whole queue)
qboolean SV_DownloadQueueAdd(client_t *client, const char *name)
{
	if (!client->dlqueue)
	{
		client->dlqueue = Z_StrDup(name);
		SV_ClientPrintf (client, PRINT_HIGH, "Using legacy serverside download queue. This is subject to race conditions, be careful.\n");
	}
	else
	{
		const char *c;
		unsigned int queued = 1;
		for (c = client->dlqueue; *c; c++)
			if (*c == '\\')
				queued++;
		if (queued >= SV_DLQUEUE_MAX)
			return false;
		Z_StrCat(&client->dlqueue, "\\");
		Z_StrCat(&client->dlqueue, name);
	}
	return true;
}
void SV_DownloadQueueNext(client_t *client)
{
	char buf[MAX_QPATH*2];
	char *name = client->dlqueue;
	char *next;
	if (!name)
		return;
	next = strchr(name, '\\');
	if (next)
	{
		host_client->dlqueue = Z_StrDup(next+1);
		*next = 0;
	}
	else
		client->dlqueue = NULL;

	next = va("download \"%s\"\n", COM_QuotedString(name, buf, sizeof(buf), true));
	ClientReliableWrite_Begin (client, svc_stufftext, 2+strlen(next));
	ClientReliableWrite_String (client, next);
	Z_Free(name);
}
void SV_DownloadQueueClear(client_t *client)
{
	if (client->dlqueue)
		Z_Free(client->dlqueue);
	client->dlqueue = NULL;
}
#endif

void SV_DemoDownload_f(void)
{
	int arg;
	unsigned long num;
	const char *name, *mvdname;
	char mvdnamebuffer[MAX_QPATH];
	if (Cmd_Argc() < 2)
	{
		//fixme: help text, or possibly just display links to the last 10 demos?
		return;
	}
	if (Cmd_Argc() == 2)
	{
		name = Cmd_Argv(1);
		if (!strcmp(name, "\\") || !Q_strcasecmp(name, "stop") || !Q_strcasecmp(name, "cancel"))
		{
			if (strcmp(name, "\\"))
			{	//cancel/stop kill any current download too. which is annoying
				if (host_client->download)
					VFS_CLOSE (host_client->download);
				host_client->download = NULL;
#ifdef NQPROT
				host_client->downloadstarted = false;
#endif
			}
#ifdef HAVE_LEGACY
			SV_DownloadQueueClear(host_client);
#endif
			return;
		}
	}

	for (arg = 1; arg < Cmd_Argc(); arg++)
	{
		name = Cmd_Argv(arg);
		if (*name == '.')
		{	//just count the dots
			for (num = 0, mvdname = name; *mvdname == '.'; mvdname++)
				num++;
			if (*mvdname)
			{
				SV_ClientPrintf (host_client, PRINT_HIGH, "invalid demo id %s\n", name);
				continue;
			}
			mvdname = SV_MVDLastNum(num);
		}
		else
		{
			char *e;
			num = strtoul(name, &e, 10);
			if (!num || *e)
			{
				SV_ClientPrintf (host_client, PRINT_HIGH, "invalid demo id %s\n", name);
				continue;
			}
			mvdname = SV_MVDNum(mvdnamebuffer, sizeof(mvdnamebuffer), num);
		}

		if (!mvdname)
			SV_ClientPrintf (host_client, PRINT_HIGH, "%s is an invalid MVD demonum.\n", name);
#ifdef HAVE_LEGACY
		else if (!(host_client->protocol & PEXT_CHUNKEDDOWNLOADS) || !strncmp(InfoBuf_ValueForKey(&host_client->userinfo, "*client"), "ezQuake", 7))
		{	//chunked downloads was built around the client being in control (because only it knows which files are needed)
			//but ezquake never implemented that part
			if (!SV_DownloadQueueAdd(host_client, va("demos/%s", mvdname)))
			{
				SV_ClientPrintf (host_client, PRINT_HIGH, "Download queue is full (%i demos)\n", SV_DLQUEUE_MAX);
				break;
			}
			continue;
		}
#endif
		else
		{
			const char *s = va("download \"demos/%s\"\n", mvdname);
			ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(s));
			ClientReliableWrite_String (host_client, s);
		}
	}
#ifdef HAVE_LEGACY
	if (!host_client->download)
		SV_DownloadQueueNext(host_client);
#endif
}
#endif

/*
==================
SV_BeginDownload_f
==================
*/
void SV_BeginDownload_f(void)
{
	char *name = Cmd_Argv(1);
	char *redirection = NULL;
	extern	cvar_t	allow_download_anymap, allow_download_pakcontents;
	flocation_t loc;
	int result;
	char joined[MAX_OSPATH];

	//FTESurf P427: a QW download takes one argument, so more than one is a pre-427 client's
	//unquoted name cut at its spaces. Rejoin it: a reply naming the fragment never matches
	//the client's pending download, and its queue waits on it for good.
	if (host_client->protocol == SCP_QUAKEWORLD && Cmd_Argc() > 2)
	{
		size_t n;
		Q_strncpyz(joined, Cmd_Args(), sizeof(joined));
		for (n = strlen(joined); n > 0 && (joined[n-1] == ' ' || joined[n-1] == '\t'); )
			joined[--n] = 0;
		name = joined;
	}

	if (strlen(name) >= MAX_OSPATH)
		return;	//our reply repeats the name, so it has to fit.

	/*if (ISNQCLIENT(host_client) && host_client->protocol != SCP_DARKPLACES7)
	{
		SV_PrintToClient(host_client, PRINT_HIGH, "Your client isn't meant to support downloads\n");
		return;
	}*/

/*
	if (ISQWCLIENT(host_client) && !strcmp(name, "ezquake-security.dll"))
	{
		vfsfile_t *f = FS_OpenVFS("evil.dll", "rb", FS_GAME);
		if (f)
		{
			int chunk, o = 0;
			int l = VFS_GETLEN(f);
			char *data = malloc(l);
			VFS_READ(f, data, l);
			VFS_CLOSE(f);

			while (o < l)
			{
				chunk = 768;
				if (o + chunk > l)
					chunk = l - o;

				ClientReliableWrite_Begin (host_client, ISQ2CLIENT(host_client)?svcq2_download:svc_download, 6+chunk);
				ClientReliableWrite_Short (host_client, chunk);
				ClientReliableWrite_Byte (host_client, (o+chunk == l)?100:0);	//lame, whatever.
				ClientReliableWrite_SZ (host_client, data + o, chunk);
				o += chunk;
			}
		}

		ClientReliableWrite_Begin	(host_client, svc_stufftext, 128);
		ClientReliableWrite_String	(host_client, "cmd new\n");
		return;
	}
*/

	*host_client->downloadfn = 0;

	if (host_client->download)
	{
		VFS_CLOSE (host_client->download);
		host_client->download = NULL;
	}

	if (!strcmp(name, "csprogs.dat.gz") && SV_AllowDownload("csprogs.dat") && (host_client->download = SV_CSQCPack_Open()))
		result = 0;	//FTESurf Patch 2787: not a file, the packed copy of what the serverinfo advertises
	else
		result = SV_LocateDownload(name, &loc, &redirection, false);

	if (host_client->download)
		;
	else if (result == DLERR_SV_PACKAGE)
	{
		//package download
		result = 0;
		host_client->download = FS_OpenVFS(loc.rawname, "rb", FS_ROOT);
	}
	else
	{
		//redirection protocol-specific code goes here.
		if (result == DLERR_SV_REDIRECTPACK || result == DLERR_REDIRECTFILE)
		{
#ifdef PEXT_CHUNKEDDOWNLOADS
			//ezquake etc cannot cope with proper redirects
			if ((host_client->fteprotocolextensions & PEXT_CHUNKEDDOWNLOADS) && (host_client->fteprotocolextensions & PEXT_CSQC))
			{
				//redirect the client (before the message saying download failed)
//				char *s = va("dlsize \"%s\" r \"%s\"\n", name, redirection);
//				ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(s));
//				ClientReliableWrite_String (host_client, s);

				ClientReliableWrite_Begin (host_client, svc_download, 10+strlen(redirection));
				ClientReliableWrite_Long (host_client, -1);
				ClientReliableWrite_Long (host_client, DLERR_REDIRECTFILE);
				ClientReliableWrite_String (host_client, redirection);
				if (ISNQCLIENT(host_client))
					host_client->send_message = true;
				return;
			}
			else if (result == DLERR_REDIRECTFILE && host_client->protocol == SCP_QUAKEWORLD)
			{	//crappy hack for crappy clients. tell them to download the new file instead without telling them about any failure.
				//this will seriously mess with any download queues or anything like that
				//this doesn't apply to packages, because these shitty clients won't know to actually load said packages before attempting to request more files, meaning the same package gets downloaded 80 times and then only actually used AFTER they restart the client.
				char *s = va("download \"%s\"\n", redirection);
				ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(s));
				ClientReliableWrite_String (host_client, s);
				if (ISNQCLIENT(host_client))
					host_client->send_message = true;
				return;
			}
#endif
		}

		if (result == 0)
		{	//if we are allowed and could find it
			host_client->download = FS_OpenReadLocationRaw(name, &loc);
		}
	}

	if (!host_client->download && !result)
		result = -1;	//this isn't likely, but hey.

	//handle errors
	if (result != 0)
	{	// don't allow anything with .. path
		char *error;
		switch(result)
		{
		case DLERR_FILENOTFOUND:
		default:
			result = DLERR_FILENOTFOUND;
			error = "Download %s could not be found\n";
			break;
		case DLERR_UNKNOWN:
			error = "Download %s: Filesystem error\n";
			break;
		case DLERR_PERMISSIONS:
			error = "Download %s: Permission denied\n";
			break;
		case DLERR_REDIRECTFILE:
			result = DLERR_PERMISSIONS;
			error = "Client doesn't support file redirection for %s\n";
			break;
		case DLERR_SV_REDIRECTPACK:
		case DLERR_SV_PACKAGE:
			result = DLERR_PERMISSIONS;
			error = "Package contents not available individually\n";
			break;
		}
#ifdef PEXT_CHUNKEDDOWNLOADS
		if (host_client->fteprotocolextensions & PEXT_CHUNKEDDOWNLOADS)
		{
			ClientReliableWrite_Begin (host_client, svc_download, 10+strlen(name));
			ClientReliableWrite_Long (host_client, -1);
			ClientReliableWrite_Long (host_client, result);
			ClientReliableWrite_String (host_client, name);
		}
		else
#endif
		if (ISNQCLIENT(host_client))
		{	//dp's download protocol
			SV_PrintToClient(host_client, PRINT_HIGH, va(error, name));

			ClientReliableWrite_Begin (host_client, svc_stufftext, 2+12);
			ClientReliableWrite_String (host_client, "\nstopdownload\n");
		}
		else
		{
			SV_PrintToClient(host_client, PRINT_HIGH, va(error, name));

			ClientReliableWrite_Begin (host_client, ISQ2CLIENT(host_client)?svcq2_download:svc_download, 4);
			ClientReliableWrite_Short (host_client, -1);
			ClientReliableWrite_Byte (host_client, 0);
		}
		if (ISNQCLIENT(host_client))
			host_client->send_message = true;
#if defined(HAVE_LEGACY) && defined(MVD_RECORDING)
		SV_DownloadQueueNext(host_client);
#endif
		return;
	}

	Q_strncpyz(host_client->downloadfn, name, sizeof(host_client->downloadfn));
	host_client->downloadcount = 0;
#ifdef NQPROT
	host_client->downloadstarted = false;
#endif

	host_client->downloadsize = VFS_GETLEN(host_client->download);

#ifdef PEXT_CHUNKEDDOWNLOADS
	if (host_client->fteprotocolextensions & PEXT_CHUNKEDDOWNLOADS)
	{
		if (host_client->download->seekstyle != SS_SEEKABLE)
		{	//if seeking is a bad plan (for whatever reason - usually because of zip files)
			//create a temp file instead
			int i, len;
			char buffer[8192];
			vfsfile_t *tmp;
			tmp = FS_OpenTemp();

			for (i = 0; ; i+=len)
			{
				len = sizeof(buffer);
				if (len > host_client->downloadsize-i)
					len = host_client->downloadsize-i;
				if (len == 0)
					break;
				VFS_READ(host_client->download, buffer, len);
				VFS_WRITE(tmp, buffer, len);
			}
			VFS_CLOSE(host_client->download);
			host_client->download = tmp;
		}

		ClientReliableWrite_Begin (host_client, svc_download, 18+strlen(host_client->downloadfn));
		ClientReliableWrite_Long (host_client, -1);
		if (host_client->downloadsize >= 0x7fffffff)
		{	//avoid unsigned values.
			ClientReliableWrite_Long (host_client, 0x80000000);	//signal that its 64bit
			ClientReliableWrite_Long (host_client, qofs_Low(host_client->downloadsize));
			ClientReliableWrite_Long (host_client, qofs_High(host_client->downloadsize));
		}
		else
			ClientReliableWrite_Long (host_client, host_client->downloadsize);
		ClientReliableWrite_String (host_client, host_client->downloadfn);
	}
	else
#endif
		if (ISNQCLIENT(host_client))
	{
		//FIXME support 64bit files
		char *s = va("\ncl_downloadbegin %u %s\n", (unsigned int)host_client->downloadsize, host_client->downloadfn);
		ClientReliableWrite_Begin (host_client, svc_stufftext, 2+strlen(s));
		ClientReliableWrite_String (host_client, s);
		host_client->send_message = true;
	}
	else
		SV_NextDownload_f ();

	SV_EndRedirect();
	Con_Printf ("Downloading %s to %s\n", host_client->downloadfn, host_client->name);
}

void SV_StopDownload_f(void)
{
	//this doesn't mean the download failed or was canceled.
	if (host_client->download)
	{
		VFS_CLOSE (host_client->download);
		host_client->download = NULL;
	}
	else
		SV_ClientPrintf(host_client, PRINT_HIGH, "Can't stop download - not downloading anything\n");

#ifdef NQPROT
	host_client->downloadstarted = false;
#endif

#if defined(HAVE_LEGACY) && defined(MVD_RECORDING)
	SV_DownloadQueueNext(host_client);
//	SV_DownloadQueueClear(host_client);
#endif
}

//=============================================================================


/*
==================
SV_SayOne_f
==================
*/
void SV_SayOne_f (void)
{
	char	text[1024];
	client_t	*to;
	int i;
	char *s, *s2;
	int clnum=-1;

	if (Cmd_Argc () < 3)
		return;

	if ((host_client->penalties & BAN_MUTE) && !(host_client->penalties & (BAN_DEAF|BAN_STEALTH)))
	{
		SV_ClientTPrintf(host_client, PRINT_CHAT, "You are muted\n");
		return;
	}

	while((to = SV_GetClientForString(Cmd_Argv(1), &clnum)))
	{
		if ((host_client->penalties & BAN_MUTE) && to != host_client)
			continue;
		if (host_client->spectator)
		{
			if (!sv_spectalk.value || to->spectator)
				Q_snprintfz (text, sizeof(text), "[SPEC] {%s}:", host_client->name);
			else
				continue;
		}
		else
			Q_snprintfz (text, sizeof(text), "{%s}:", host_client->name);

		if (to->penalties & BAN_DEAF)
			continue;

		for (i = 2; ; i++)
		{
			s = Cmd_Argv(i);
			if (!*s)
				break;

			if (strlen(text) + strlen(s) + 2 >= sizeof(text)-1)
				break;
			strcat(text, " ");
			strcat(text, s);
		}

	//filter out '\n' and '\r'
		s = text;
		s2 = text;
		while(*s2)
		{
			if (*s2 == '\r' || *s2 == '\n')
			{
				s2++;
				continue;
			}
			*s = *s2;
			s++;
			s2++;
		}
		*s = '\0';

		strcat(text, "\n");
		SV_ClientPrintf(to, PRINT_CHAT, "%s", text);
	}

	if (clnum==-1)	//none found
	{
		SV_ClientTPrintf(host_client, PRINT_CHAT, "client does not exist\n");
		return;
	}
}

float SV_CheckFloodProt(client_t *client)
{
	if (!sv_floodprotect.value)
		return 0;
	if (sv_floodprotect_messages.value <= 0 || sv_floodprotect_interval.value <= 0)
		return 0;
	if (sv.paused)
		return 0;
	if (realtime < client->lockedtill)
		return client->lockedtill - realtime;

	if (client->floodprotmessage > sv_floodprotect_messages.value)
	{
		client->lockedtill = realtime + sv_floodprotect_silencetime.value;
		client->floodprotmessage = 0.0;
		client->lastspoke = 0.0;
		if (sv_floodprotect_sendmessage.string[0])
			 SV_ClientPrintf(client, PRINT_CHAT, "FloodProt: %s\n", sv_floodprotect_sendmessage.string);
		return sv_floodprotect_silencetime.value;
	}

	return 0;
}

void SV_PushFloodProt(client_t *client)
{
	if (!sv_floodprotect.value)
		return;
	if (sv_floodprotect_messages.value <= 0 || sv_floodprotect_interval.value <= 0)
		return;
	if (sv.paused)
		return;

	if (client->lastspoke)
	{
		client->floodprotmessage -= (realtime - client->lastspoke)
			* sv_floodprotect_messages.value
			/ sv_floodprotect_interval.value;
		client->floodprotmessage = max(0, client->floodprotmessage);
		client->floodprotmessage++;
	}
	else
		client->floodprotmessage = 1.0;
	client->lastspoke = realtime;
}

#ifdef NQPROT
static void SV_SendQEXChat(client_t *to, int clcolour, int chatcolour, const char *sendername, const char *message)
{
	if (to->controller)
		to = to->controller;

	switch (to->protocol)
	{
	case SCP_BAD:	//bot
		break;
	case SCP_QUAKE2:
	case SCP_QUAKE3:
	case SCP_QUAKEWORLD:
		break;	//doesn't make sense.
	case SCP_QUAKE2EX:
		break;	//send it via the lobby...
	case SCP_DARKPLACES6:
	case SCP_DARKPLACES7:
	case SCP_NETQUAKE:
	case SCP_BJP3:
	case SCP_FITZ666:
		ClientReliableWrite_Begin (to, svcqex_chat, 3 + strlen(sendername)+strlen(message));
		ClientReliableWrite_Byte (to, clcolour);
		ClientReliableWrite_Byte (to, chatcolour);
		ClientReliableWrite_String (to, sendername);
		ClientReliableWrite_String (to, message);
		break;
	}
}
#endif

/*
==================
SV_Say
==================
*/
void SV_Say (qboolean team)
{
	client_t *client;
	int		j;
	char	*p;
	char	text[1024];
	char	t1[32], *t2;
	int cls = 0;
	float floodtime;
#ifdef MVD_RECORDING
	sizebuf_t *msg;
	qboolean mvdrecording;
#endif

	qboolean sent[MAX_CLIENTS];	//so we don't send to the same splitscreen connection twice. (it's ugly)
	int cln;

	char *s, *s2;

	if (Cmd_Argc () < 2)
		return;

	if (!(host_client->penalties & BAN_MUTE))
		Sys_ServerActivity();

	memset(sent, 0, sizeof(sent));

	if (1)//team)
	{
		Q_strncpyz (t1, InfoBuf_ValueForKey(&host_client->userinfo, "team"), sizeof(t1));
	}

	if (host_client->spectator && (!sv_spectalk.value || team))
		Q_snprintfz (text, sizeof(text), "[SPEC] %s: ", host_client->name);
	else if (team)
		Q_snprintfz (text, sizeof(text), "(%s): ", host_client->name);
	else
		Q_snprintfz (text, sizeof(text), "%s: ", host_client->name);

	if ((host_client->penalties & BAN_MUTE) && !(host_client->penalties & (BAN_DEAF|BAN_STEALTH)))
	{
		SV_ClientTPrintf(host_client, PRINT_CHAT, "You cannot chat while muted\n");
		return;
	}

#ifdef VM_Q1
	if (Q1QVM_ClientSay(sv_player, team))
		return;
#endif

	if ((floodtime=SV_CheckFloodProt(host_client)))
	{
		SV_ClientTPrintf(host_client, PRINT_CHAT, "You can't talk for %i more seconds\n", (int) (floodtime));
		return;
	}
	SV_PushFloodProt(host_client);

	p = Cmd_Args();

	if (*p == '"')
	{
		char *e = p + strlen(p)-1;
		*p++ = 0;
		if (*e == '\"')
			*e = 0;
	}

	if (strlen(text)+strlen(p)+2 >= sizeof(text)-10)
	{
		SV_ClientTPrintf(host_client, PRINT_CHAT, "buffer overflow protection: failure\n");
		return;
	}
	if (svprogfuncs)
		if (PR_QCChat(p, team))	//true if handled.
			return;

	Q_strcat(text, p);

	//filter out '\n' and '\r'
	if (sv_chatfilter.value)
	{
		s = text;
		s2 = text;
		while(*s2)
		{
			if (*s2 == '\r' || *s2 == '\n')
			{
				s2++;
				continue;
			}
			*s = *s2;
			s++;
			s2++;
		}
		*s = '\0';
	}

	Q_strcat(text, "\n");

	if (!(host_client->penalties & BAN_MUTE))
		Sys_Printf ("%s", text);

#ifdef MVD_RECORDING
	mvdrecording = sv.mvdrecording;
	sv.mvdrecording = false;	//so that the SV_ClientPrintf doesn't send to all players.
#endif
	for (j = 0, client = svs.clients; j < svs.allocated_client_slots; j++, client++)
	{
		if (client->state != cs_spawned && client->state != cs_connected)
			continue;
		if (host_client->spectator && !sv_spectalk.value)
			if (!client->spectator)
				continue;

		if (team)
		{
			// the spectator team
			if (host_client->spectator) {
				if (!client->spectator)
					continue;
			} else {
				t2 = InfoBuf_ValueForKey (&client->userinfo, "team");
				if (strcmp(t1, t2) || client->spectator)
					continue;	// on different teams
			}
		}

		if (host_client->penalties & BAN_MUTE)
		{
			if (client != host_client)
				continue;
		}
		else if (client->penalties & BAN_DEAF)
		{
			if (client != host_client || !(host_client->penalties & BAN_STEALTH))
				continue;
		}

		cls |= 1 << j;

//make sure we don't send the say to the same client 20 times due to splitscreen
		if (client->controller)
			cln = client->controller - svs.clients;
		else
			cln = client - svs.clients;
		if (sent[cln])
			continue;
		else
			sent[cln] = true;

#ifdef NQPROT
		if (client->qex)
		{	//white, green, cyan, yellow
			int c = 0;
			if (client == host_client)
				c = 3;	//yellow for yourself.
			else
			{
				t2 = InfoBuf_ValueForKey (&client->userinfo, "team");
				if (strcmp(t1, t2))
					c = 1;	//green for other team. should probably be red but that's not an option.
				else
					c = 2;	//cyan for same team.
			}
			SV_SendQEXChat(client, c, !!team, host_client->name, p);
		}
		else
#endif
			SV_ClientPrintf(client, PRINT_CHAT, "%s", text);
	}
#ifdef MVD_RECORDING
	sv.mvdrecording = mvdrecording;

	if (strstr(p, "password"))	//just a friendly reminder.
		SV_ClientPrintf(host_client, PRINT_HIGH, "DON'T SHARE PASSWORDS HERE, YOU MUPPET!\r");

	if (!sv.mvdrecording || !cls)
		return;

	// non-team messages should be seen always, even if not tracking any player
	if (!team && ((host_client->spectator && sv_spectalk.value) || !host_client->spectator))
		msg = MVDWrite_Begin (dem_all, 0, strlen(text)+3);
	else
		msg = MVDWrite_Begin (dem_multiple, cls, strlen(text)+3);

	MSG_WriteByte (msg, svc_print);
	MSG_WriteByte (msg, PRINT_CHAT);
	MSG_WriteString (msg, text);
#endif
}


/*
==================
SV_Say_f
==================
*/
void SV_Say_f(void)
{
	SV_Say (false);
}
/*
==================
SV_Say_Team_f
==================
*/
void SV_Say_Team_f(void)
{
	SV_Say (true);
}



//============================================================================

/*
=================
SV_Pings_f

The client is showing the scoreboard, so send new ping times for all
clients
=================
*/
void SV_Pings_f (void)
{
	client_t *client;
	int		j;

#ifdef SERVER_DEMO_PLAYBACK
	if (sv.demofile)
	{
		for (j = 0, client = svs.clients; j < svs.allocated_client_slots; j++, client++)
		{
			if (!*sv.recordedplayer[j].userinfo)
				continue;
			ClientReliableWrite_Begin (host_client, svc_updateping, 4);
			ClientReliableWrite_Byte (host_client, j);
			ClientReliableWrite_Short (host_client, sv.recordedplayer[j].ping);
			ClientReliableWrite_Begin (host_client, svc_updatepl, 4);
			ClientReliableWrite_Byte (host_client, j);
			ClientReliableWrite_Byte (host_client, sv.recordedplayer[j].pl);
		}
		return;
	}
#endif
	if (ISNQCLIENT(host_client))
	{
		char *s;
		ClientReliableWrite_Begin(host_client, svc_stufftext, 15+10*sv.allocated_client_slots);
		ClientReliableWrite_SZ(host_client, "pingplreport", 12);
		for (j = 0, client = svs.clients; j < sv.allocated_client_slots && j < host_client->max_net_clients; j++, client++)
		{
			s = va(" %i %i", SV_CalcPing(client, false), client->lossage);
			ClientReliableWrite_SZ(host_client, s, strlen(s));
		}
		ClientReliableWrite_Byte (host_client, '\n');
		ClientReliableWrite_Byte (host_client, '\0');

	}
	else
	{
		for (j = 0, client = svs.clients; j < sv.allocated_client_slots && j < host_client->max_net_clients; j++, client++)
		{
			if (client->state != cs_spawned)
				continue;

			ClientReliableWrite_Begin (host_client, svc_updateping, 4);
			ClientReliableWrite_Byte (host_client, j);
			ClientReliableWrite_Short (host_client, SV_CalcPing(client, false));
			ClientReliableWrite_Begin (host_client, svc_updatepl, 4);
			ClientReliableWrite_Byte (host_client, j);
			ClientReliableWrite_Byte (host_client, client->lossage);
		}
	}
}



/*
==================
SV_Kill_f
==================
*/
void SV_Kill_f (void)
{
	float floodtime;

#ifdef HLSERVER
	if (svs.gametype == GT_HALFLIFE)
	{
		HLSV_ClientCommand(host_client);
		return;
	}
#endif

	switch(svs.gametype)
	{
#ifdef VM_Q1
	case GT_Q1QVM:
		pr_global_struct->time = sv.world.physicstime;
		pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, sv_player);
		Q1QVM_ClientCommand();
		return;
#endif
#ifdef VM_LUA
	case GT_LUA:
#endif
	case GT_PROGS:
		break;
	default:
		return;	//should have its own parsing.
	}

	if (sv_player->v->health <= 0)
	{
		SV_ClientTPrintf (host_client, PRINT_HIGH, "Can't suicide -- Already dead\n");
		return;
	}

	if (sv_floodprotect_suicide.value)
	{
		if ((floodtime = SV_CheckFloodProt(host_client)))
		{
			SV_ClientPrintf (host_client, PRINT_HIGH, "You can't suicide for %i seconds\n", (int)floodtime);
			return;
		}
		SV_PushFloodProt(host_client);
	}

	pr_global_struct->time = sv.world.physicstime;
	pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, sv_player);

	if (pr_global_ptrs->ClientKill)
		PR_ExecuteProgram (svprogfuncs, pr_global_struct->ClientKill);
}

/*
==================
SV_TogglePause
==================
*/
qboolean SV_TogglePause (client_t *initiator)
{
	int newv;

	newv = sv.paused^PAUSE_EXPLICIT;

	if (!PR_ShouldTogglePause(initiator, newv))
		return false;

	sv.paused = newv;

	sv.pausedstart = Sys_DoubleTime();

	return true;
}


/*
==================
SV_Pause_f
==================
*/
void SV_Pause_f (void)
{
	int maypause;
	if (!*pausable.string)
		maypause = !deathmatch.ival;
	else
		maypause = pausable.ival;
	if (!maypause)
	{
		SV_ClientTPrintf (host_client, PRINT_HIGH, "Can't pause. Not allowed\n");
		return;
	}

	if (host_client->spectator)
	{
		SV_ClientTPrintf (host_client, PRINT_HIGH, "Spectators may not pause the game\n");
		return;
	}

	if (SV_TogglePause(host_client))
	{
		if (sv.paused & PAUSE_EXPLICIT)
			SV_BroadcastTPrintf (PRINT_HIGH, "%s paused the game\n", host_client->name);
		else
			SV_BroadcastTPrintf (PRINT_HIGH, "%s unpaused the game\n", host_client->name);
	}

}

static void SV_UpdateSeats(client_t *controller)
{
	client_t *cl;
	int curclients;
	
	if (ISQ2CLIENT(controller))
		return;	//wait for the clientinfo stuff instead.

	for (curclients = 0, cl = controller; cl; cl = cl->controlled)
		cl->seat = curclients++;

	ClientReliableWrite_Begin(controller, svcfte_splitscreenconfig, 2+curclients);
	ClientReliableWrite_Byte(controller, curclients);
	for (curclients = 0, cl = controller; cl; cl = cl->controlled, curclients++)
	{
		ClientReliableWrite_Byte(controller, cl - svs.clients);
	}

	/*for (curclients = 0, cl = controller; cl; cl = cl->controlled, curclients++)
	{
		SV_SendFixAngle(cl, NULL, FIXANGLE_FIXED, false);
		cl->edict->v->fixangle = FIXANGLE_NO;	//no point doing it again
	}*/
}

/*
=================
SV_Drop_f

The client is going to disconnect, so remove the connection immediately
=================
*/
void SV_Drop_f (void)
{
	extern cvar_t sv_fullredirect;
	client_t *prev;

	SV_EndRedirect ();
	if (!host_client->drop)
	{
		if (host_client->redirect == 2)
			SV_BroadcastPrintf (PRINT_HIGH, "%s transfered to %s\n", host_client->name, host_client->transfer);
		else if (host_client->redirect)
			SV_BroadcastPrintf (PRINT_HIGH, "%s redirected to %s\n", host_client->name, sv_fullredirect.string);
		else
		{
			if (!host_client->spectator)
				SV_BroadcastTPrintf (PRINT_HIGH, "%s dropped\n", host_client->name);
		}
		host_client->drop = true;
	}

	//if splitscreen, orphan the dropper
	if (host_client->controller)
	{
		for (prev = host_client->controller; prev; prev = prev->controlled)
		{
			if (prev->controlled == host_client)
			{
				prev->controlled = host_client->controlled;
				host_client->netchan.remote_address.type = NA_INVALID;	//so the remaining client doesn't get the kick too.
				host_client->protocol = SCP_BAD;	//make it a bit like a bot, so we don't try sending any datagrams/reliables at someone that isn't able to receive anything.

				SV_UpdateSeats(host_client->controller);
				host_client->controller->joinobservelockeduntil = realtime + 3;
				host_client->controlled = NULL;
				host_client->controller = NULL;
				break;
			}
		}
	}
}

/*
=================
SV_PTrack_f

Change the bandwidth estimate for a client
=================
*/
void SV_PTrack_f (void)
{
	int		i;
	edict_t *ent, *tent;

	if (!host_client->spectator
#ifdef SERVER_DEMO_PLAYBACK
		&& !sv.demofile
#endif
		)
		return;

	if (Cmd_Argc() != 2)
	{
		if (SV_TourneyTrackOnly(host_client))
			return;
		// turn off tracking
		host_client->spec_track = 0;
		ent = EDICT_NUM_PB(svprogfuncs, host_client - svs.clients + 1);
		tent = EDICT_NUM_PB(svprogfuncs, 0);
		ent->v->goalentity = EDICT_TO_PROG(svprogfuncs, tent);

		if (ISNQCLIENT(host_client))
		{
			ClientReliableWrite_Begin(host_client, svc_setview, 4);
			ClientReliableWrite_Entity(host_client, host_client - svs.clients + 1);
		}
		return;
	}

	i = atoi(Cmd_Argv(1));
#ifdef SERVER_DEMO_PLAYBACK
	if (*sv.recordedplayer[i].userinfo)
	{
		host_client->spec_track = i+1;
		return;
	}
#endif

	if (!SV_CanTrack(host_client, i+1))
	{
		if (SV_TourneyTrackOnly(host_client))
			return;
		if (i < 0 || i >= sv.allocated_client_slots)
			SV_ClientTPrintf (host_client, PRINT_HIGH, "invalid player to track\n");
		else if (svs.clients[i].spectator)
			SV_ClientTPrintf (host_client, PRINT_HIGH, "cannot track other spectators\n");
		else if (svs.clients[i].state != cs_spawned)
			SV_ClientTPrintf (host_client, PRINT_HIGH, "cannot track - player not spawned yet\n");
		else
			SV_ClientTPrintf (host_client, PRINT_HIGH, "invalid player to track\n");
		host_client->spec_track = 0;
		ent = EDICT_NUM_PB(svprogfuncs, host_client - svs.clients + 1);
		tent = EDICT_NUM_PB(svprogfuncs, 0);
		ent->v->goalentity = EDICT_TO_PROG(svprogfuncs, tent);

		if (ISNQCLIENT(host_client))
		{
			ClientReliableWrite_Begin(host_client, svc_setview, 4);
			ClientReliableWrite_Entity(host_client, host_client - svs.clients + 1);
		}
		return;
	}
	host_client->spec_track = i + 1; // now tracking

	ent = EDICT_NUM_PB(svprogfuncs, host_client - svs.clients + 1);
	tent = EDICT_NUM_PB(svprogfuncs, i + 1);
	ent->v->goalentity = EDICT_TO_PROG(svprogfuncs, tent);

	if (ISNQCLIENT(host_client))
	{
		ClientReliableWrite_Begin(host_client, svc_setview, 4);
		ClientReliableWrite_Entity(host_client, i + 1);
	}
}


/*
=================
SV_Rate_f

Change the bandwidth estimate for a client
=================
*/
void SV_Rate_f (void)
{
	if (Cmd_Argc() != 2)
	{
		int rate = SV_RateForClient(host_client);
		if (!rate)
			SV_ClientPrintf (host_client, PRINT_HIGH, "Effective rate is unlimited\n");
		else
			SV_ClientPrintf (host_client, PRINT_HIGH, "Effective rate %i\n", rate);
		//FTESurf Patch 1939: which kind of choke net_graph has been showing
		SV_ClientPrintf (host_client, PRINT_HIGH, "Choked replies since connect: %u by rate, %u merged\n", host_client->chokedrate, host_client->chokedmerged);
		return;
	}

	InfoBuf_SetKey (&host_client->userinfo, "rate", Cmd_Argv(1));
	SV_ExtractFromUserinfo (host_client, true);

	if (host_client->state > cs_connected)
		SV_ClientTPrintf (host_client, PRINT_HIGH, "rate is changed to %i\n", SV_RateForClient(host_client));
}


/*
=================
SV_Msg_f

Change the message level for a client
=================
*/
void SV_Msg_f (void)
{
	if (Cmd_Argc() != 2)
	{
		SV_ClientTPrintf (host_client, PRINT_HIGH, "current msg level is %i\n",
			host_client->messagelevel);
		return;
	}

	host_client->messagelevel = atoi(Cmd_Argv(1));

	SV_ClientTPrintf (host_client, PRINT_HIGH, "new msg level set to %i\n", host_client->messagelevel);
}

qboolean SV_UserInfoIsBasic(const char *infoname)
{
	int i;
	for (i = 1; basicuserinfos[i]; i++)
	{
		if (*infoname == '*' || !strcmp(infoname, basicuserinfos[i]))
			return true;
	}
	return false;
}

/*
==================
SV_SetInfo_f

Allow clients to change userinfo
==================
*/
void SV_SetInfo_f (void)
{
	char oldval[MAX_INFO_KEY];
	char *key, *val, *t;
	size_t offset, keysize, valsize, cursize, k;
	qboolean final;

	if (Cmd_Argc() == 1)
	{
		SV_ClientPrintf(host_client, PRINT_HIGH, "User info settings:\n");

		for (k = 0; k < host_client->userinfo.numkeys; k++)
		{
			char *partial = key = host_client->userinfo.keys[k].partial?"<PARTIAL>":"";
			if (host_client->num_backbuf > MAX_BACK_BUFFERS/2)
				break;	//stop printing if there's too many...
			key = host_client->userinfo.keys[k].name;
			val = host_client->userinfo.keys[k].value;

			if (host_client->userinfo.keys[k].size != strlen(host_client->userinfo.keys[k].value))
				SV_ClientPrintf(host_client, PRINT_HIGH, "\t%-20s%s<BINARY %u BYTES>\n", key, partial, (unsigned int)host_client->userinfo.keys[k].size);
			else if (host_client->userinfo.keys[k].size > 64 || strchr(val, '\n') || strchr(val, '\r') || strchr(val, '\t'))
				SV_ClientPrintf(host_client, PRINT_HIGH, "\t%-20s%s<%u BYTES>\n", key, partial, (unsigned int)host_client->userinfo.keys[k].size);
			else
				SV_ClientPrintf(host_client, PRINT_HIGH, "\t%-20s%s%s\n", key, partial, val);
		}
		SV_ClientPrintf(host_client, PRINT_HIGH, "[%u/%i, %u/%i]\n", (unsigned int)host_client->userinfo.numkeys, sv_userinfo_keylimit.ival, (unsigned int)host_client->userinfo.totalsize, sv_userinfo_bytelimit.ival);
		return;
	}

	if (Cmd_Argc() == 4 && (host_client->fteprotocolextensions2 & PEXT2_INFOBLOBS))
	{
		offset = strtoul(Cmd_Argv(3), &t, 0);
		final = (*t != '+');
	}
	else if (Cmd_Argc() == 3)
	{
		offset = 0;
		final = true;
	}
	else
	{
		SV_ClientPrintf(host_client, PRINT_HIGH, "usage: setinfo [ <key> <value> ]\n");
		return;
	}

#ifdef VM_Q1
	if (Q1QVM_UserInfoChanged(sv_player, false))
		return;
#endif

	key = Cmd_Argv(1);
	val = Cmd_Argv(2);
	if (strstr(key, "\\") || strstr(val, "\\"))
		return;		// illegal char, at least at this point.
	if (host_client->fteprotocolextensions2 & PEXT2_INFOBLOBS)
	{
		key = InfoBuf_DecodeString(key, key+strlen(key), &keysize);
		val = InfoBuf_DecodeString(val, val+strlen(val), &valsize);
	}
	else
	{
		keysize = strlen(key);
		key = Z_StrDup(key);
		valsize = strlen(val);
		val = Z_StrDup(val);
	}

	if (InfoBuf_FindKey(&host_client->userinfo, key, &k))
		cursize = strlen(host_client->userinfo.keys[k].name)+2+host_client->userinfo.keys[k].size;
	else
		cursize = 0;

	if (key[0] == '*' && !(ISNQCLIENT(host_client) && !host_client->spawned && !strcmp(key, "*ver")))	//nq clients are allowed to set some * keys if ClientConnect wasn't called yet. FIXME: saved games may still be an issue.
		SV_ClientPrintf(host_client, PRINT_HIGH, "setinfo: %s may not be changed mid-game\n", key);
	else if (sv_userinfo_keylimit.ival >= 0 && host_client->userinfo.numkeys >= sv_userinfo_keylimit.ival && !offset && *val && !InfoBuf_FindKey(&host_client->userinfo, key, &k))	//when the limit is hit, allow people to freely change existing keys, but not new ones. they can also silently remove any that don't exist yet, too.
		SV_ClientPrintf(host_client, PRINT_MEDIUM, "setinfo: userinfo is limited to %i keys. Ignoring setting %s\n", sv_userinfo_keylimit.ival, key);
	else if (offset+valsize > cursize && sv_userinfo_bytelimit.ival >= 0 && host_client->userinfo.totalsize+(keysize+2+valsize) >= sv_userinfo_bytelimit.ival)
	{
		SV_ClientPrintf(host_client, PRINT_MEDIUM, "setinfo: userinfo is limited to %i bytes. Ignoring setting %s\n", sv_userinfo_bytelimit.ival, key);
		if (offset)	//kill it if they're part way through sending one, so that they're not penalised by the presence of partials that will never complete.
			InfoBuf_RemoveKey(&host_client->userinfo, key);
	}
	else if (InfoBuf_SyncReceive(&host_client->userinfo, key, keysize, val, valsize, offset, final))
	{
#ifdef Q2SERVER
		if (svs.gametype == GT_QUAKE2)
		{
			char tempbuffer[32768];
			InfoBuf_ToString(&host_client->userinfo, tempbuffer, sizeof(tempbuffer), NULL, NULL, NULL, NULL, NULL);
			ge->ClientUserinfoChanged (host_client->q2edict, tempbuffer);	//tell the gamecode
			SV_ExtractFromUserinfo(host_client, true);	//let the server routines know
		}
		else
#endif
		{

			if (progstype != PROG_QW && !strcmp(key, "bottomcolor"))
			{	//team fortress has a nasty habit of booting people without this
				sv_player->v->team = atoi(Cmd_Argv(2))+1;
			}
#ifdef HAVE_LEGACY
			if (progstype != PROG_QW && !strcmp(key, "model"))
			{
				eval_t *eval = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "playermodel", ev_string, NULL);
				if (eval)
					svprogfuncs->SetStringField(svprogfuncs, sv_player, &eval->string, Cmd_Argv(2), false);
			}
			if (progstype != PROG_QW && !strcmp(key, "skin"))
			{
				eval_t *eval = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "playerskin", ev_string, NULL);
				if (eval)
					svprogfuncs->SetStringField(svprogfuncs, sv_player, &eval->string, Cmd_Argv(2), false);
			}
#endif

			// process any changed values
			// chat happens far too often and makes debugging annoying, as well as making logs spammy
			if (strcmp(key, "chat"))
			{
				SV_ExtractFromUserinfo (host_client, true);
				SV_LogPlayer(host_client, "userinfo changed");
			}

			PR_ClientUserInfoChanged(key, oldval, InfoBuf_ValueForKey(&host_client->userinfo, key));
		}
	}

#ifdef VM_Q1
	Q1QVM_UserInfoChanged(sv_player, true);
#endif

	Z_Free(key);
	Z_Free(val);
}

/*
==================
SV_ShowServerinfo_f

Dumps the serverinfo info string
==================
*/
void SV_ShowServerinfo_f (void)
{
	SV_BeginRedirect(RD_CLIENT, host_client->language);
	InfoBuf_Print (&svs.info, "");
	SV_EndRedirect();
}

void SV_NoSnap_f(void)
{
	/*The log line says WHICH of the two this was.  It used to say "refused
	  snap" for both, so the one case worth reading -- a player declining to
	  send their own run's evidence -- was recorded as a screenshot refusal.*/
	SV_LogPlayer(host_client, host_client->uploadrec ? "refused evidence upload" : "refused snap");

	if (*host_client->uploadfn || host_client->upload)
	{
		/*
		  FTESurf Patch 418: `snap` IS A CLIENT STRINGCMD AND IT CAN NOW MEET AN
		  EVIDENCE UPLOAD.  It cleared the name and walked away, which left the
		  handle open and a truncated `.view` the drop path could no longer find
		  -- it removes by `uploadfn` -- so one console command left exactly the
		  file the checker reports as not matching its digest.  The broadcast
		  stays on the screenshot path: a player declining to send a sidecar is
		  not chat, and saying "refused remote screenshot" about it is a lie.
		*/
		qboolean evidence = host_client->uploadrec;
		SV_UploadCancel(host_client);
		if (!evidence)
			SV_BroadcastTPrintf (PRINT_HIGH, "%s refused remote screenshot\n", host_client->name);
	}
}

//3 votes per player.
typedef struct voteinfo_s {
	struct voteinfo_s *next;
	float timeout;
	int clientid;
	char command[1];
} voteinfo_t;
voteinfo_t *voteinfo;


void VoteAdd (char *cmd, int id)
{
	voteinfo_t *vote;
	vote = Z_Malloc(sizeof(voteinfo_t)+strlen(cmd));	//null term is part of voteinfo_t
	strcpy(vote->command, cmd);
	vote->clientid = id;
	vote->timeout = realtime+votetime.value*60;
	vote->next = voteinfo;
	voteinfo = vote;
}

void VoteRemoveCommands(char *command, int id)	//all of one command
{
	voteinfo_t *vote, *prev;
	prev = NULL;
	for (vote = voteinfo; vote; vote = vote->next)
	{
		if ((!command || !strcmp(vote->command, command)) && (vote->clientid == id || id == -1))
		{
			if (prev)
				prev->next = vote->next;
			else
				voteinfo = vote->next;

			Z_Free(vote);
			VoteRemoveCommands(command, id);
			return;
		}
		else
			prev = vote;
	}
}
void VoteFlushAll(void)
{
	VoteRemoveCommands(NULL, -1);
}

int VoteCount(char *command, int id)	//all of one command
{
	voteinfo_t *vote;
	int num=0;
	for (vote = voteinfo; vote; vote = vote->next)
	{
		if (!command || !strcmp(vote->command, command))
		{
			if (vote->clientid == id || id == -1)
				num++;
		}
	}

	return num;
}

void VoteCheckTimes(void)
{
	voteinfo_t *vote, *prev = NULL, *next;
	for (vote = voteinfo; vote; vote = next)
	{
		next = vote->next;
		if (vote->timeout < realtime)
		{
			if (prev)
				prev->next = next;
			else
				voteinfo = next;
			Z_Free(vote);
		}
		else
			prev = vote;
	}
}

void SV_Vote_f (void)
{
	char *command = Cmd_Args();
	char *base;
	int id = host_client->userid;
	int num;
	int totalusers = 0;
	qboolean passes;

	if (!votelevel.value || ((host_client->penalties & (BAN_MUTE|BAN_DEAF)) == (BAN_MUTE|BAN_DEAF)))
	{
		SV_ClientTPrintf(host_client, PRINT_HIGH, "Voting is dissallowed on this server\n");
		return;
	}
	if (!*command)
	{
		char cmds[900];
		Cmd_EnumerateLevel(votelevel.value, cmds, sizeof(cmds));
		SV_ClientTPrintf(host_client, PRINT_HIGH, "Allowed commands:\n%s\n", cmds);
		return;
	}
	if (host_client->penalties & BAN_MUTE)
	{
		//pretend to vote for it
		if (host_client->penalties & BAN_STEALTH)
			SV_ClientTPrintf(host_client, PRINT_HIGH, "%s casts a vote for '%s'\n", host_client->name, command);
		else
			SV_ClientTPrintf(host_client, PRINT_HIGH, "Sorry, you cannot vote when muted as it may allow you to send a message.\n");
		return;
	}

	Cmd_ExecLevel = votelevel.value;
	base = command;
	while(*base>' ')
		base++;
	if (*base)
		*base = '\0';
	else
		base = NULL;
	if (strchr(command, ';') || !strcmp(command, "if"))
	{
		SV_ClientTPrintf(host_client, PRINT_HIGH, "You arn't allowed to vote for that\n");
		return;
	}
	num = Cmd_Level(command);
	if (base)
		*base = ' ';
	if (num != Cmd_ExecLevel)
	{
		SV_ClientTPrintf(host_client, PRINT_HIGH, "You arn't allowed to vote for that\n");
		return;
	}


	VoteCheckTimes();

	for (num = 0; num < sv.allocated_client_slots; num++)
		if (svs.clients[num].state == cs_spawned)
			totalusers++;

	if (VoteCount(command, id))
	{
		VoteRemoveCommands(command, id);
		SV_ClientTPrintf(host_client, PRINT_HIGH, "Old vote removed.\n");
		return;
	}
	if (VoteCount(NULL, id)>=3)
	{
		VoteRemoveCommands(NULL, id);
		SV_ClientTPrintf(host_client, PRINT_HIGH, "All votes removed.\n");
	}

	num = VoteCount(command, -1)+1;

	passes = true;
	if (votepercent.value < 0 && (float)(totalusers-num) >= 0.5*totalusers)
		passes = false;
	if (votepercent.value >= 0 && num <= totalusers*votepercent.value/100)
		passes = false;
	if (num < voteminimum.value)
		passes = false;

	if (passes)	//>min number of votes, and meets the percent required
	{
		SV_BroadcastTPrintf(PRINT_HIGH, "%s casts final vote for '%s'\n", host_client->name, command);

		VoteRemoveCommands(command, -1);
		Cbuf_AddText(command, votelevel.value);
		Cbuf_AddText("\n", votelevel.value);
		//Cmd_ExecuteString (command, votelevel.value);
		return;
	}
	else	//otherwise, try later.
	{
		SV_BroadcastTPrintf(PRINT_HIGH, "%s casts a vote for '%s'\n", host_client->name, command);

		VoteAdd(command, id);
	}
}

void Cmd_Notarget_f (void)
{
	if (!SV_MayCheat())
	{
		SV_PrintToClient(host_client, PRINT_HIGH, "Cheats are not allowed on this server\n");
		return;
	}

	if (svs.gametype != GT_PROGS)
		return;

	SV_LogPlayer(host_client, "notarget cheat");
	if ((int) (sv_player->v->flags = (int) sv_player->v->flags ^ FL_NOTARGET) & FL_NOTARGET)
		SV_ClientPrintf (host_client, PRINT_HIGH, "notarget ON\n");
	else
		SV_ClientPrintf (host_client, PRINT_HIGH, "notarget OFF\n");
}

//Sets client to godmode
void Cmd_God_f (void)
{
	if (!SV_MayCheat())
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Cheats are not allowed on this server\n");
		return;
	}

	if (svs.gametype != GT_PROGS)
		return;

	SV_LogPlayer(host_client, "god cheat");
	if ((int) (sv_player->v->flags = (int) sv_player->v->flags ^ FL_GODMODE) & FL_GODMODE)
		SV_ClientTPrintf (host_client, PRINT_HIGH, "godmode ON\n");
	else
		SV_ClientTPrintf (host_client, PRINT_HIGH, "godmode OFF\n");
}


void Cmd_Give_f (void)
{
#ifdef HLSERVER
	if (svs.gametype == GT_HALFLIFE)
	{
		HLSV_ClientCommand(host_client);
		return;
	}
#endif

	if (!SV_MayCheat())
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Cheats are not allowed on this server\n");
		return;
	}

	if (!svprogfuncs)
		return;

	SV_LogPlayer(host_client, "give cheat");
#ifdef QUAKESTATS
	{
		char *t = Cmd_Argv(1);
		if (strlen(t) == 1 && (Cmd_Argc() == 3 || (*t>='0' && *t <= '9')))
		{
			int v = atoi (Cmd_Argv(2));
			switch (t[0])
			{
			case '2':
			case '3':
			case '4':
			case '5':
			case '6':
			case '7':
			case '8':
			case '9':
				sv_player->v->items = (int) sv_player->v->items | IT_SHOTGUN<< (t[0] - '2');
				break;

			case 's':
				sv_player->v->ammo_shells = v;
				break;
			case 'n':
				sv_player->v->ammo_nails = v;
				break;
			case 'r':
				sv_player->v->ammo_rockets = v;
				break;
			case 'h':
				sv_player->v->health = v;
				break;
			case 'c':
				sv_player->v->ammo_cells = v;
				break;
			default:
				SV_TPrintToClient(host_client, PRINT_HIGH, "give: unknown item\n");
			}
			return;
		}
	}
#endif
	if (svprogfuncs->EvaluateDebugString)
	{
		if (developer.value < 2 && host_client->netchan.remote_address.type != NA_LOOPBACK)	//we don't want clients doing nasty things... like setting movetype 3123
		{
			SV_TPrintToClient(host_client, PRINT_HIGH, "'give' debugging command requires developer 2 set on the server before you may use it\n");
		}
		else
		{
			int oldself;
			oldself = pr_global_struct->self;
			pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, sv_player);
			SV_ClientTPrintf(host_client, PRINT_HIGH, "Result: %s\n", svprogfuncs->EvaluateDebugString(svprogfuncs, Cmd_Args()));
			pr_global_struct->self = oldself;
		}
	}
}

void Cmd_Spiderpig_f(void)
{
	if (!SV_MayCheat())
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Cheats are not allowed on this server\n");
		return;
	}

	if (!svprogfuncs)
		return;

	SV_LogPlayer(host_client, "spiderpig cheat");
	if (sv_player->v->movetype != MOVETYPE_WALLWALK)
	{
		sv_player->v->movetype = MOVETYPE_WALLWALK;
		sv_player->v->solid = SOLID_TRIGGER;
		SV_ClientTPrintf (host_client, PRINT_HIGH, "Spider-Pig, Spider-Pig, does whatever a Spider-Pig does...\n");
	}
	else
	{
		sv_player->v->movetype = MOVETYPE_WALK;
		if (sv_player->v->health > 0)
			sv_player->v->solid = SOLID_SLIDEBOX;
		else
			sv_player->v->solid = SOLID_NOT;
		SV_ClientTPrintf (host_client, PRINT_HIGH, "Spider-Pig, Spider-Pig!\n");
	}
}
void Cmd_Noclip_f (void)
{
#ifdef HLSERVER
	if (svs.gametype == GT_HALFLIFE)
	{
		HLSV_ClientCommand(host_client);
		return;
	}
#endif

	if (!SV_MayCheat())
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Cheats are not allowed on this server\n");
		return;
	}

	if (!svprogfuncs)
		return;

	SV_LogPlayer(host_client, "noclip cheat");
	if (sv_player->v->movetype != MOVETYPE_NOCLIP)
	{
		sv_player->v->movetype = MOVETYPE_NOCLIP;
		sv_player->v->solid = SOLID_TRIGGER;
		SV_ClientTPrintf (host_client, PRINT_HIGH, "noclip ON\n");
	}
	else
	{
		sv_player->v->movetype = MOVETYPE_WALK;
		if (sv_player->v->health > 0)
			sv_player->v->solid = SOLID_SLIDEBOX;
		else
			sv_player->v->solid = SOLID_NOT;
		SV_ClientTPrintf (host_client, PRINT_HIGH, "noclip OFF\n");
	}
}

void Cmd_6dof_f (void)
{
	if (!SV_MayCheat())
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Cheats are not allowed on this server\n");
		return;
	}

	if (!svprogfuncs)
		return;

	SV_LogPlayer(host_client, "6dof cheat");
	if (sv_player->v->movetype != MOVETYPE_6DOF)
	{
		sv_player->v->movetype = MOVETYPE_6DOF;
		SV_ClientTPrintf (host_client, PRINT_HIGH, "6dof mode ON\n");
	}
	else
	{
		sv_player->v->movetype = MOVETYPE_WALK;
		if (sv_player->v->health > 0)
			sv_player->v->solid = SOLID_SLIDEBOX;
		else
			sv_player->v->solid = SOLID_NOT;
		SV_ClientTPrintf (host_client, PRINT_HIGH, "6dof mode OFF\n");
	}
}

void Cmd_Fly_f (void)
{
	if (!SV_MayCheat())
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Cheats are not allowed on this server\n");
		return;
	}

	if (!svprogfuncs)
		return;

	SV_LogPlayer(host_client, "fly cheat");
	if (sv_player->v->movetype != MOVETYPE_FLY)
	{
		sv_player->v->movetype = MOVETYPE_FLY;
		SV_ClientTPrintf (host_client, PRINT_HIGH, "flymode ON\n");
	}
	else
	{
		sv_player->v->movetype = MOVETYPE_WALK;
		if (sv_player->v->health > 0)
			sv_player->v->solid = SOLID_SLIDEBOX;
		else
			sv_player->v->solid = SOLID_NOT;
		SV_ClientTPrintf (host_client, PRINT_HIGH, "flymode OFF\n");
	}
}

#if defined(_DEBUG) && defined(SUBSERVERS)
void Cmd_SSV_Transfer_f(void)
{
	char *dest = Cmd_Argv(1);
	if (!SV_MayCheat())
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Cheats are not allowed on this server\n");
		return;
	}

	SSV_InitiatePlayerTransfer(host_client, dest);
}

void Cmd_SSV_AllSay_f(void)
{
	char *text = Cmd_Args();
	if (!SV_MayCheat())
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Cheats are not allowed on this server\n");
		return;
	}

	SSV_Send("", host_client->name, "say", text);
}

void Cmd_SSV_Join_f(void)
{
	int i;
	char *who = Cmd_Argv(1);
	if (!SV_MayCheat())
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Cheats are not allowed on this server\n");
		return;
	}

	for (i = 0; i < sv.allocated_client_slots; i++)
	{
		if (!strcmp(who, svs.clients[i].name))
		{
//			VectorCopy(svs.clients[i].edict->v->origin, sv_player->v->oldorigin);
			VectorCopy(svs.clients[i].edict->v->origin, sv_player->v->origin);
			World_LinkEdict (&sv.world, (wedict_t*)sv_player, false);

			sv_player->xv->dimension_hit	= (int)sv_player->xv->dimension_hit & ~128;
			sv_player->xv->dimension_solid	= (int)sv_player->xv->dimension_solid & 128;
			svs.clients[i].edict->xv->dimension_hit		= (int)svs.clients[i].edict->xv->dimension_hit & ~128;
			svs.clients[i].edict->xv->dimension_solid	= (int)svs.clients[i].edict->xv->dimension_solid & 128;
			return;
		}
	}
	SSV_Send(who, host_client->name, "join", "");
}
#endif

/*
====================
Host_SetPos_f  UDC
By Alex Shadowalker (and added to fte because he kept winging)
====================
*/
void Cmd_SetPos_f(void)
{
	if (!SV_MayCheat())
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Cheats are not allowed on this server\n");
		return;
	}

	if (!svprogfuncs)
		return;

	if (Cmd_Argc() != 4 && Cmd_Argc() != 7)
	{
		SV_ClientPrintf(host_client, PRINT_HIGH, "setpos %f %f %f %f %f %f\n", sv_player->v->origin[0], sv_player->v->origin[1], sv_player->v->origin[2], sv_player->v->v_angle[0], sv_player->v->v_angle[1], sv_player->v->v_angle[2]);
		return;
	}
	SV_LogPlayer(host_client, "setpos cheat");
	if (sv_player->v->movetype != MOVETYPE_NOCLIP)
	{
		sv_player->v->movetype = MOVETYPE_NOCLIP;
		SV_TPrintToClient(host_client, PRINT_HIGH, "noclip on\n");
	}

	//make sure they're not going to whizz away from it
	VectorClear(sv_player->v->velocity);

	sv_player->v->origin[0] = atof(Cmd_Argv(1));
	sv_player->v->origin[1] = atof(Cmd_Argv(2));
	sv_player->v->origin[2] = atof(Cmd_Argv(3));
	World_LinkEdict (&sv.world, (wedict_t*)sv_player, false);

	if (Cmd_Argc() > 4)
	{
		/*
		FTESurf Patch 165: v_angle as well, or the view snaps straight back.

		.angles on a player is the MODEL's orientation.  The view is .v_angle,
		which SV_RunCmd refills from the usercmd every frame -- and then
		re-derives .angles from it.  So writing .angles alone survives exactly
		until the next usercmd arrives, which is about 15ms: the position moves
		and the view does not.  `setpos x y z pitch yaw roll` has therefore
		never been able to aim, which makes it useless for the one thing it is
		reached for, namely "put me exactly here looking at exactly that".

		Identical to the fix Build 13 made for trigger_teleport_touch, and for
		the same reason -- SV_ZoneGotoAng writes both, which is why `!s` and
		zone_goto have always aimed correctly and these two never did.

		The angle order is pitch/yaw/roll, matching what the no-argument form
		above prints, so its output can be pasted straight back in.
		*/
		sv_player->v->v_angle[0] = sv_player->v->angles[0] = atof(Cmd_Argv(4));
		sv_player->v->v_angle[1] = sv_player->v->angles[1] = atof(Cmd_Argv(5));
		sv_player->v->v_angle[2] = sv_player->v->angles[2] = atof(Cmd_Argv(6));
		sv_player->v->fixangle = FIXANGLE_FIXED;
	}
}

void SV_SetUpClientEdict (client_t *cl, edict_t *ent)
{
#ifdef VM_Q1
	if (svs.gametype == GT_Q1QVM)
	{
		string_t preserve;
		preserve = ent->v->netname;
		if (progstype != PROG_NQ)	//allow frikbots to work in NQ mods (but not qw!)
			ED_Clear(svprogfuncs, ent);
		ent->v->netname = preserve;
	}
	else
#endif
	{
		if (progstype != PROG_NQ)	//allow frikbots to work in NQ mods (but not qw!)
			ED_Clear(svprogfuncs, ent);
		svprogfuncs->SetStringField(svprogfuncs, ent, &ent->v->netname, cl->name, true);
	}
	ED_Spawned(ent, false);
	ent->ereftype = ER_ENTITY;

	ent->v->colormap = NUM_FOR_EDICT(svprogfuncs, ent);

#ifdef HAVE_LEGACY
	{
		if (pr_teamfield)
			((string_t *)ent->v)[pr_teamfield] = (string_t)(cl->team-svprogfuncs->stringtable);
	}

	{
		int tc = atoi(InfoBuf_ValueForKey(&cl->userinfo, "topcolor"));
		int bc = atoi(InfoBuf_ValueForKey(&cl->userinfo, "bottomcolor"));
		if (tc < 0 || tc > 13)
			tc = 0;
		if (bc < 0 || bc > 13)
			bc = 0;
		ent->xv->clientcolors = 16*tc + bc;
	}

	cl->dp_ping = NULL;
	cl->dp_pl = NULL;
	if (progstype == PROG_NQ)
	{
		cl->dp_ping = (float*)sv.world.progs->GetEdictFieldValue(sv.world.progs, ent, "ping", ev_float, NULL);
		cl->dp_pl = (float*)sv.world.progs->GetEdictFieldValue(sv.world.progs, ent, "ping_packetloss", ev_float, NULL);
	}
#endif


	ent->xv->gravity = cl->entgravity = 1.0;
	SV_BankGravityBind(ent, 0, 0, 0);
	SV_BankGravitySelect(cl);
	ent->xv->maxspeed = cl->maxspeed = sv_maxspeed.value;
	ent->v->movetype = MOVETYPE_NOCLIP;

	ent->v->frags = 0;
}

//dynamically add/remove a splitscreen client
static void Cmd_AddSeat_f(void)
{
	client_t *cl, *prev;
	qboolean changed = false;
	//don't allow an altseat to add or remove. that's not how this works.
	if (host_client->controller)
		return;

	if (host_client->state != cs_spawned)
		return;

	if (!(host_client->fteprotocolextensions & PEXT_SPLITSCREEN))
		return;

	if (Cmd_Argc()>1)
	{
		int num = atoi(Cmd_Argv(1));
		int count;

		if (num<=0 || host_client->joinobservelockeduntil > realtime)
			return;
		if (host_client->netchan.remote_address.type != NA_LOOPBACK)
			host_client->joinobservelockeduntil = realtime + 2;

		for (count = 1, prev = host_client, cl = host_client->controlled; cl; cl = cl->controlled)
		{
			if (count >= num)
			{
				for(; cl; cl = prev->controlled)
				{
					//unlink it
					prev->controlled = cl->controlled;
					cl->controller = NULL;
					cl->controlled = NULL;

					//make it into a pseudo-bot
					cl->netchan.remote_address.type = NA_INVALID;	//so the remaining client doesn't get the kick too.
					cl->protocol = SCP_BAD;	//make it a bit like a bot, so we don't try sending any datagrams/reliables at someone that isn't able to receive anything.

					//okay, it can get lost now.
					cl->drop = true;
				}
				host_client->joinobservelockeduntil = realtime + 3;
				changed = true;
				break;
			}
			prev = cl;
			count++;
		}

		if (!changed && count+1 == num && Cmd_Argc()>2)
			changed = !!SV_AddSplit(host_client, Cmd_Argv(2), num-1);
	}
	else
	{
		cl = NULL;
/*		if (host_client->joinobservelockeduntil > realtime)
		{
			SV_TPrintToClient(host_client, PRINT_HIGH, va("Please wait %.1g more seconds\n", host_client->joinobservelockeduntil-realtime));
			return;
		}
		host_client->joinobservelockeduntil = realtime + 2;

		cl = SV_AddSplit(host_client, host_client->userinfo, 0);
*/
	}

	if (cl || changed)
		SV_UpdateSeats(host_client);
}

/*
==================
Cmd_Join_f

Set client to player mode without reconnecting
==================
*/
void Cmd_Join_f (void)
{
	int		i;
	client_t	*cl;
	int		numclients;
	extern cvar_t	maxclients;
	int seats;
	qboolean wasspawned;

	if (host_client->controller)
	{
		host_client = host_client->controller;
		sv_player = host_client->edict;
	}

	if (host_client->state != cs_spawned)
		return;

	if (svs.gametype != GT_PROGS && svs.gametype != GT_Q1QVM)
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Sorry, not implemented in this gamecode type. Try moaning at the dev team\n");
		return;
	}

	if (!ISNQCLIENT(host_client) && !(host_client->zquake_extensions & Z_EXT_JOIN_OBSERVE))
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Your game client doesn't support this command\n");
		return;
	}

	if (!host_client->spectator)
	{
		SV_ClientTPrintf(host_client, PRINT_HIGH, "You are not currently spectating.\n");
		return;
	}
	if (host_client->joinobservelockeduntil > realtime)
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, va("Please wait %.1g more seconds\n", host_client->joinobservelockeduntil-realtime));
		return;
	}
	host_client->joinobservelockeduntil = realtime + 2;

	if (password.string[0] && stricmp(password.string, "none"))
	{
		SV_ClientTPrintf(host_client, PRINT_HIGH, "This server requires a %s password. Please disconnect, set the password and reconnect as %s.\n", "player", "player");
		return;
	}

	if (host_client->penalties & BAN_SPECONLY)
	{
		SV_ClientTPrintf(host_client, PRINT_HIGH, "You are banned from joining the game.\n");
		return;
	}

	// count players already on server
	numclients = 0;
	seats = 0;
	for (i=0,cl=svs.clients ; i<sv.allocated_client_slots ; i++,cl++)
	{
		if (cl->state != cs_free && !cl->spectator)
			numclients++;
		if ((cl == host_client || cl->controller == host_client) && cl->spectator)
			seats++;
	}
	if (numclients+seats > maxclients.value)
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Can't join, all player slots full\n");
		return;
	}

	if (ISNQCLIENT(host_client))
	{	//make sure the nq client is viewing from its own player entity again
		ClientReliableWrite_Begin(host_client, svc_setview, 4);
		ClientReliableWrite_Entity(host_client, host_client - svs.clients + 1);
	}

	for (; host_client; host_client = host_client->controlled)
	{
		sv_player = host_client->edict;
		if (!host_client->spectator)
			continue;

		wasspawned = host_client->spawned;
		SV_DespawnClient(host_client);

		// turn the spectator into a player
		host_client->spectator = false;
		InfoBuf_RemoveKey (&host_client->userinfo, "*spectator");
		if (!wasspawned)
			continue;
		//need to respawn them now.
		SV_SetUpClientEdict (host_client, host_client->edict);

		// FIXME, bump the client's userid?

		// call the progs to get default spawn parms for the new client
#ifdef VM_Q1
		if (svs.gametype == GT_Q1QVM)
			Q1QVM_SetNewParms();
		else
#endif
			if (pr_global_ptrs->SetNewParms)
			PR_ExecuteProgram (svprogfuncs, pr_global_struct->SetNewParms);

		SV_SpawnParmsToClient(host_client);

#ifdef VM_Q1
		if (svs.gametype == GT_Q1QVM)
			Q1QVM_ClientConnect(host_client);
		else
#endif
		{
			// call the spawn function
			pr_global_struct->time = sv.world.physicstime;
			pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, sv_player);
			PR_ExecuteProgram (svprogfuncs, pr_global_struct->ClientConnect);

			// actually spawn the player
			pr_global_struct->time = sv.world.physicstime;
			pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, sv_player);
			PR_ExecuteProgram (svprogfuncs, pr_global_struct->PutClientInServer);
		}
		host_client->spawned = true;
		sv.spawned_client_slots++;

		// send notification to all clients
		host_client->old_frags = host_client->edict->v->frags;
		host_client->sendinfo = true;

		SV_LogPlayer(host_client, "joined");
	}
}


/*
==================
Cmd_Observe_f

Set client to spectator mode without reconnecting
==================
*/
void Cmd_Observe_f (void)
{
	int		i;
	client_t	*cl;
	int		numspectators;
	extern cvar_t	maxspectators, spectator_password;
	int seats;
	qboolean wasspawned;

	if (host_client->controller)
	{
		host_client = host_client->controller;
		sv_player = host_client->edict;
	}

	if (host_client->state != cs_spawned)
		return;

	if (svs.gametype != GT_PROGS && svs.gametype != GT_Q1QVM)
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Sorry, not implemented in this gamecode type. Try moaning at the dev team\n");
		return;
	}

	if (!ISNQCLIENT(host_client) && !(host_client->zquake_extensions & Z_EXT_JOIN_OBSERVE))
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Your game client doesn't support this command\n");
		return;
	}

	if (host_client->spectator)
	{
		SV_ClientTPrintf(host_client, PRINT_HIGH, "You are already spectating.\n");
		return;
	}
	if (host_client->joinobservelockeduntil > realtime)
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, va("Please wait %.1g more seconds\n", host_client->joinobservelockeduntil-realtime));
		return;
	}
	host_client->joinobservelockeduntil = realtime + 2;

	if (spectator_password.string[0] && stricmp(spectator_password.string, "none"))
	{
		SV_ClientTPrintf(host_client, PRINT_HIGH, "This server requires a %s password. Please disconnect, set the password and reconnect as %s.\n", "spectator", "spectator");
		return;
	}

	// count spectators already on server
	numspectators = 0;
	seats = 0;
	for (i=0,cl=svs.clients ; i<sv.allocated_client_slots ; i++,cl++)
	{
		if (cl->state != cs_free && cl->spectator)
			numspectators++;
		if ((cl == host_client || cl->controller == host_client) && !cl->spectator)
			seats++;
	}
	if (numspectators+seats > maxspectators.value)
	{
		SV_TPrintToClient(host_client, PRINT_HIGH, "Can't join, all spectator slots full\n");
		return;
	}

	for (; host_client; host_client = host_client->controlled)
	{
		sv_player = host_client->edict;
		if (host_client->spectator)
			continue;

		wasspawned = host_client->spawned;
		SV_DespawnClient(host_client);

		// turn the player into a spectator
		host_client->spectator = true;
		InfoBuf_SetValueForStarKey (&host_client->userinfo, "*spectator", "1");
		if (!wasspawned)
			continue;
		//need to respawn them now.
		SV_SetUpClientEdict (host_client, host_client->edict);

		// FIXME, bump the client's userid?

		// call the progs to get default spawn parms for the new client
#ifdef VM_Q1
		if (svs.gametype == GT_Q1QVM)
			Q1QVM_SetNewParms();
		else
#endif
			if (pr_global_ptrs->SetNewParms)
			PR_ExecuteProgram (svprogfuncs, pr_global_struct->SetNewParms);

		SV_SpawnParmsToClient(host_client);
		SV_SpawnSpectator ();

		// call the spawn function
#ifdef VM_Q1
		if (svs.gametype == GT_Q1QVM)
			Q1QVM_ClientConnect(host_client);
		else
#endif
		{
			if (SpectatorConnect)
			{
				pr_global_struct->time = sv.world.physicstime;
				pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, sv_player);
				PR_ExecuteProgram (svprogfuncs, SpectatorConnect);
			}
			else
			{
				sv_player->v->movetype = MOVETYPE_NOCLIP;
				sv_player->v->model = 0;
				sv_player->v->modelindex = 0;
			}
		}
		host_client->spawned = true;
		sv.spawned_observer_slots++;

		// send notification to all clients
		host_client->old_frags = host_client->edict->v->frags;
		host_client->sendinfo = true;

		SV_LogPlayer(host_client, "observing");
	}
}

void SV_CalcNetRates(client_t *cl, double *ftime, int *frames, double *minf, double *maxf)
{
	int f;
	int fmsec;
	*minf = 1000;
	*maxf = 0;
	*ftime = 0;
	*frames = 0;

	if (ISQWCLIENT(cl) || ISNQCLIENT(cl))
	{
		if (cl->frameunion.frames)
		{
			for (f = 0; f < UPDATE_BACKUP; f++)
			{
				if (cl->frameunion.frames[f].move_msecs >= 0)
				{
					if (!cl->frameunion.frames[f].move_msecs)
					{
						fmsec = 1001;
					}
					else
					{
						fmsec = 1000.0f/cl->frameunion.frames[f].move_msecs;
					}
					*ftime += fmsec;
					if (*minf > fmsec)
						*minf = fmsec;
					if (*maxf < fmsec)
						*maxf = fmsec;
					*frames+=1;
				}
			}
		}
	}
}

static void Cmd_FPSList_f(void)
{
	client_t *cl;
	int c;
	double minf, maxf;
	double ftime;
	int frames;
	char *protoname;


	for (c = 0; c < sv.allocated_client_slots; c++)
	{
		cl = &svs.clients[c];
		if (!cl->state)
			continue;

		SV_CalcNetRates(cl, &ftime, &frames, &minf, &maxf);

		safeswitch(cl->protocol)
		{
		case SCP_QUAKEWORLD: protoname = (cl->fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS)?"fteqw":(cl->fteprotocolextensions||cl->fteprotocolextensions2?"qw":"qwid"); break;
		case SCP_QUAKE2: protoname = "q2"; break;
		case SCP_QUAKE2EX: protoname = "q2"; break;
		case SCP_QUAKE3: protoname = "q3"; break;
		case SCP_NETQUAKE: protoname = (cl->fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS)?"ftenq":"nq"; break;
		case SCP_BJP3: protoname = (cl->fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS)?"ftenq":"bjp3"; break;
		case SCP_FITZ666: protoname = (cl->fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS)?"ftenq":"fitz"; break;
		case SCP_DARKPLACES6: protoname = "dpp6"; break;
		case SCP_DARKPLACES7: protoname = "dpp7"; break;
		case SCP_BAD: protoname = "bot"; break;
		safedefault: protoname = "?"; break;
		}

		if (frames)
			SV_ClientPrintf(host_client, PRINT_HIGH, "%s: %gfps (%g - %g), c2s: %ibps, s2c: %ibps, ping %ims(-%i), pl %i%% %s\n", cl->name, ftime/frames, minf, maxf, (int)cl->inrate, (int)cl->outrate, SV_CalcPing(cl, false), (int)(1000*cl->delay), cl->lossage, protoname);
		else
			SV_ClientPrintf(host_client, PRINT_HIGH, "%s: unknown framerate, c2s: %ibps, s2c: %ibps, ping %ims(-%i), pl %i%% %s\n", cl->name, (int)cl->inrate, (int)cl->outrate, SV_CalcPing(cl, false), (int)(1000*cl->delay), cl->lossage, protoname);

//		SV_ClientPrintf(host_client, PRINT_HIGH, CON_DEBUG"%s: %i\n", cl->name, cl->netchan.mtu_cur);
	}
}

void SV_EnableClientsCSQC(void)
{
	size_t e;
	if (host_client->controller)
		return;

	host_client->csqcactive = true;

	//if the csqc has just restarted, its probably going to want us to resend all csqc ents from scratch because of all the setup it might do.
	if (host_client->pendingcsqcbits)
		for (e = 1; e < host_client->max_net_ents; e++)
			if (host_client->pendingcsqcbits[e] & SENDFLAGS_PRESENT)
				host_client->pendingcsqcbits[e] |= SENDFLAGS_USABLE;
}
void SV_DisableClientsCSQC(void)
{
#ifdef PEXT_CSQC
	host_client->csqcactive = false;
#endif
}

void SV_UserCmdMVDList_f (void);

#ifdef NQPROT
static void SVNQ_Spawn_f (void)
{
	extern cvar_t sv_gravity;
	int		i;
	client_t	*client;
	edict_t	*ent;

	if (host_client->state != cs_connected)
	{
		if (SV_ClientMayPrint(host_client))
			Con_Printf ("spawn not valid -- already spawned\n");
		return;
	}

// send all current names, colors, and frag counts
	// FIXME: is this a good thing?
//	SZ_Clear (&host_client->netchan.message);

// send current status of all other players

	// normally this could overflow, but no need to check due to backbuf
	for (i=0, client = svs.clients; i<sv.allocated_client_slots ; i++, client++)
		SV_FullClientUpdate(client, host_client);
#ifdef MVD_RECORDING
	SV_MVD_FullClientUpdate(NULL, host_client);
#endif

// send all current light styles
	for (i=0 ; i<sv.maxlightstyles ; i++)
		SV_SendLightstyle(host_client, NULL, i, true);

	// set up the edict
	ent = host_client->edict;

	if (!ent)
	{
	}
	else if (host_client->istobeloaded)	//minimal setup
	{
		host_client->entgravity = ent->xv->gravity*sv_gravity.value;
		SV_BankGravitySelect(host_client);
		host_client->maxspeed = ent->xv->maxspeed;
	}
	else
		SV_SetUpClientEdict(host_client, ent);

//
// force stats to be updated
//
	memset (host_client->statsi, 0, sizeof(host_client->statsi));
	memset (host_client->statsf, 0, sizeof(host_client->statsf));
	memset (host_client->statss, 0, sizeof(host_client->statss));

	if (pr_global_ptrs->total_secrets)
	{
		ClientReliableWrite_Begin (host_client, svcnq_updatestatlong, 6);
		ClientReliableWrite_Byte (host_client, STAT_TOTALSECRETS);
		ClientReliableWrite_Long (host_client, pr_global_struct->total_secrets);
	}
	if (pr_global_ptrs->total_monsters)
	{
		ClientReliableWrite_Begin (host_client, svcnq_updatestatlong, 6);
		ClientReliableWrite_Byte (host_client, STAT_TOTALMONSTERS);
		ClientReliableWrite_Long (host_client, pr_global_struct->total_monsters);
	}
	if (pr_global_ptrs->found_secrets)
	{
		ClientReliableWrite_Begin (host_client, svcnq_updatestatlong, 6);
		ClientReliableWrite_Byte (host_client, STAT_SECRETS);
		ClientReliableWrite_Long (host_client, pr_global_struct->found_secrets);
	}
	if (pr_global_ptrs->killed_monsters)
	{
		ClientReliableWrite_Begin (host_client, svcnq_updatestatlong, 6);
		ClientReliableWrite_Byte (host_client, STAT_MONSTERS);
		ClientReliableWrite_Long (host_client, pr_global_struct->killed_monsters);
	}

	//nq servers call ClientConnect early.
	//qw servers hold off until the last possible moment.
	//so qw servers prevent the player from getting shot too early.
	//while nq ensures that reliables sent in ClientConnect are actually flushed before unreliables/entities start to arrive.
	SV_Begin_Core(host_client);

	ClientReliableWrite_Begin (host_client, svcnq_signonnum, 2);
	ClientReliableWrite_Byte (host_client, 3);

	host_client->send_message = true;

	//FTESurf: 'begin' can start them now (as SVQW_Spawn_f).
	host_client->spawnfinished = true;
	host_client->spawnfinishedcount = svs.spawncount;
}
static void SVNQ_Begin_f (void)
{
	unsigned pmodel = 0, emodel = 0;

	if (host_client->state == cs_spawned)
		return; // don't begin again

	//FTESurf: nq sets up the entity in 'spawn', so don't start them without it (as SV_Begin_f).
	if (!host_client->spawnfinished || host_client->spawnfinishedcount != svs.spawncount)
	{
		if (SV_ClientMayDPrint(host_client))
			Con_DPrintf ("%s sent begin without spawn\n", host_client->name);
		return;
	}
	host_client->spawnfinished = false;

	host_client->state = cs_spawned;

	//while qw spawns player entity in the 'begin' stage, nq spawns in the 'spawn' stage rather than here.
//	SV_Begin_Core(host_client);

	// clear the net statistics, because connecting gives a bogus picture
	host_client->netchan.frame_latency = 0;
	host_client->netchan.frame_rate = 0;
	host_client->netchan.drop_count = 0;

	//check he's not cheating

	if (sv_playermodelchecks.value)
	{
		pmodel = atoi(InfoBuf_ValueForKey (&host_client->userinfo, "pmodel"));
		emodel = atoi(InfoBuf_ValueForKey (&host_client->userinfo, "emodel"));

		if (pmodel != sv.model_player_checksum ||
			emodel != sv.eyes_player_checksum)
			SV_BroadcastTPrintf (PRINT_HIGH, "warning: %s eyes or player model not verified\n", host_client->name);
	}

//	MSG_WriteByte (&host_client->netchan.message, svc_signonnum);
//	MSG_WriteByte (&host_client->netchan.message, 4);


	host_client->send_message = true;


	SV_PreRunCmd();
	host_client->lastcmd.msec = 0;
	SV_RunCmd (&host_client->lastcmd, false);
	SV_PostRunCmd();
	host_client->lastruncmd = sv.time*1000;

#ifdef MVD_RECORDING
	SV_MVD_AutoRecord();
#endif
}
static void SVNQ_PreSpawn_f (void)
{
	if (host_client->prespawn_stage < PRESPAWN_MAPCHECK)
		SV_StuffcmdToClient(host_client, va("cmd prespawn %s\n", Cmd_Args()));
	else if (host_client->prespawn_stage == PRESPAWN_MAPCHECK)
	{
		host_client->checksum = ~0u;
		host_client->prespawn_stage = PRESPAWN_MAPCHECK+1;
		host_client->prespawn_idx = 0;

		if (sv_mapcheck.value)
		{
			const char *prot = "";
			switch(host_client->protocol)
			{
			default:
				break;
			case SCP_NETQUAKE:
				prot = host_client->qex?" (qe15)":" (nq)";
				break;
			case SCP_BJP3:
				prot = " (bjp3)";
				break;
			case SCP_FITZ666:
				prot = host_client->qex?" (qe666)":" (fitz)";
				break;
			case SCP_DARKPLACES6:
				prot = " (dpp6)";
				break;
			case SCP_DARKPLACES7:
				prot = " (dpp7)";
				break;
			}
			Con_DPrintf("Warning: %s cannot be enforced on player %s%s.\n", sv_mapcheck.name, host_client->name, prot);	//as you can fake it in a client anyway, this is hardly a significant issue.
		}
	}

	host_client->send_message = true;
}
static void SVNQ_NQInfo_f (void)
{
	char buf[8192];
	Cmd_TokenizeString(va("setinfo \"%s\" %s\n", Cmd_Argv(0), COM_QuotedString(Cmd_Argv(1), buf, sizeof(buf), false)), false, false);
	SV_SetInfo_f();
}

static void SVNQ_NQColour_f (void)
{
	char *val;
	unsigned int top;
	unsigned int bottom;

	val = Cmd_Argv(1);
	if (!strncmp(val, "0x", 2))
		top = 0xff000000|strtoul(val+2, NULL, 16);
	else
		top = atoi(val)&15;

	if (Cmd_Argc() == 2)
		bottom = top;
	else
	{
		val = Cmd_Argv(2);
		if (!strncmp(val, "0x", 2))
			bottom = 0xff000000|strtoul(val+2, NULL, 16);
		else
			bottom = atoi(val)&15;
	}

	if (top < 16 && top > 13)
		top = 13;
	if (bottom < 16 && bottom > 13)
		bottom = 13;

	if (progstype != PROG_QW && host_client->edict)
		host_client->edict->v->team = bottom + 1;

	if (top < 16)
		val = va("%i", top);
	else
		val = va("%#x", top&0xffffff);
	if (InfoBuf_SetValueForKey(&host_client->userinfo, "topcolor", val))
		SV_BroadcastUserinfoChange(host_client, true, "topcolor", NULL);

	if (top < 16)
		val = va("%i", bottom);
	else
		val = va("%#x", bottom&0xffffff);
	if (InfoBuf_SetValueForKey(&host_client->userinfo, "bottomcolor", val))
		SV_BroadcastUserinfoChange(host_client, true, "bottomcolor", NULL);

	switch(bottom)
	{
	case 4:
		val = "red";
		break;
	case 14:
		val = "blue";
		break;
	default:
		val = va("t%i", bottom+1);
		break;
	}
	if (strcmp(val, InfoBuf_ValueForKey(&host_client->userinfo, "team")))
	{
		InfoBuf_SetValueForKey(&host_client->userinfo, "team", val);
		SV_BroadcastUserinfoChange(host_client, true, "team", NULL);
	}

	SV_ExtractFromUserinfo (host_client, true);
}

static void SVNQ_DPModel_f (void)
{
	Cmd_TokenizeString(va("setinfo model \"%s\"\n", Cmd_Argv(1)), false, false);
	SV_SetInfo_f();
}
static void SVNQ_DPSkin_f (void)
{
	Cmd_TokenizeString(va("setinfo skin \"%s\"\n", Cmd_Argv(1)), false, false);
	SV_SetInfo_f();
}

static void SVNQ_Ping_f(void)
{
	int i;
	client_t *cl;

	//don't translate this, most advanced clients (including us) automate and parse them, the results being visible in the scoreboard and NOT the console.
	//translating these prints can thus confuse things greatly.
	SV_PrintToClient(host_client, PRINT_HIGH, "Client ping times:\n");
	for (i=0,cl=svs.clients ; i<sv.allocated_client_slots ; i++,cl++)
	{
		if (!cl->state)
			continue;

		SV_PrintToClient(host_client, PRINT_HIGH, va("%3i %s\n", SV_CalcPing (cl, false), cl->name));
	}
}
static void SVNQ_Status_f(void)
{	//note: numerous NQ clients poll for this...
	//so try to ensure that we adhere to various rules...
	//we have a different function for server operators to use which contains more info.
	int i;
	client_t *cl;
	int count;
	extern cvar_t maxclients, maxspectators;

	/*
	int nummodels, numsounds;
	for (nummodels = 1; nummodels < MAX_PRECACHE_MODELS; nummodels++)
		if (!sv.strings.model_precache[nummodels])
			break;
	for (numsounds = 1; numsounds < MAX_PRECACHE_SOUNDS; numsounds++)
		if (!sv.strings.sound_precache[numsounds])
			break;*/

	SV_PrintToClient(host_client, PRINT_HIGH, va("host:    %s\n", hostname.string));	//must be first, with same first 9 chars
	SV_PrintToClient(host_client, PRINT_HIGH, va("version: %s\n", version_string()));
//	SV_PrintToClient(host_client, PRINT_HIGH, va("IPv4:     \n", ));
//	SV_PrintToClient(host_client, PRINT_HIGH, va("IPv6:     \n", ));
	SV_PrintToClient(host_client, PRINT_HIGH, va("map:     %s\n", svs.name));
/*	for (count = 1; count < MAX_PRECACHE_MODELS; count++)
		if (!sv.strings.model_precache[count])
			break;
	SV_PrintToClient(host_client, PRINT_HIGH, va("models:  %i/%i\n", count-1, MAX_PRECACHE_MODELS-1));*/
/*	for (count = 1; count < MAX_PRECACHE_SOUNDS; count++)
		if (!sv.strings.sound_precache[count])
			break;
	SV_PrintToClient(host_client, PRINT_HIGH, va("sounds:  %i/%i\n", count-1, MAX_PRECACHE_SOUNDS-1));*/
//	SV_PrintToClient(host_client, PRINT_HIGH, va("entities:%i/%i\n", sv.world.num_edicts, sv.world.max_edicts));
	for (count=0,i=0,cl=svs.clients ; i<sv.allocated_client_slots ; i++,cl++)
	{
		if (cl->state)
			count++;
	}
	SV_PrintToClient(host_client, PRINT_HIGH, va("players: %i active (%i max)\n\n", count, min(maxclients.ival+maxspectators.ival,sv.allocated_client_slots)));//must be last
	for (i=0,cl=svs.clients ; i<sv.allocated_client_slots ; i++,cl++)
	{
		int hours, mins, secs;
		if (!cl->state)
			continue;
		if (i >= host_client->max_net_clients)
			break;	//don't send more than it expects. the ping parsers will give up and get spammy (sucks).
		secs = realtime - cl->connection_started;
		mins = secs/60;
		secs -= mins*60;
		hours = mins/60;
		mins -= hours*60;

		SV_PrintToClient(host_client, PRINT_HIGH, va("#%-2u %-16.16s  %3i  %2i:%02i:%02i\n", i+1, cl->name, cl->old_frags, hours, mins, secs));
		SV_PrintToClient(host_client, PRINT_HIGH, va("   %s\n", SV_PlayerPublicAddress(cl)));
	}
}

static void SVNQ_Protocols_f(void)
{
	int i;
	host_client->supportedprotocols = 0;
	for (i = 1; i < Cmd_Argc(); )
	{
		switch(strtoul(Cmd_Argv(i++), NULL, 0))
		{
		case PROTOCOL_VERSION_BJP3:
			host_client->supportedprotocols |= 1u<<SCP_BJP3;
			break;
		case PROTOCOL_VERSION_FITZ:
			host_client->supportedprotocols |= 1u<<SCP_FITZ666;
			break;
		case PROTOCOL_VERSION_RMQ:
			host_client->supportedprotocols |= 1u<<SCP_FITZ666;
			break;
		case PROTOCOL_VERSION_DP6:
			host_client->supportedprotocols |= 1u<<SCP_DARKPLACES6;
			break;
		case PROTOCOL_VERSION_DP7:
			host_client->supportedprotocols |= 1u<<SCP_DARKPLACES7;
			break;
		default:	//don't know what you are. at least don't bug out.
			host_client->supportedprotocols |= 1u<<SCP_NETQUAKE;
			break;
		}
	}
}
static void SV_PlayerExFlags_f(void)
{
	int i = atoi(Cmd_Argv(1));
	const char *v = "";
	switch(i&3)
	{
	case 0:
		v = "";
		break;
	case 1:
		v = "0";
		break;
	case 2:
		v = "1";
		break;
	}
	InfoBuf_SetKey(&host_client->userinfo, "w_switch", v);
}

/*
void SVNQ_ExecuteUserCommand (char *s)
{
	client_t *oldhost = host_client;
	ucmd_t	*u;

	Cmd_TokenizeString (s, false, false);
	sv_player = host_client->edict;

	Cmd_ExecLevel=1;

	for (u=nqucmds ; u->name ; u++)
	{
		if (!strcmp (Cmd_Argv(0), u->name) )
		{
			if (/ *!fromQC && * /!u->noqchandling)
				if (PR_UserCmd(s))
				{
					host_client = oldhost;
					return;
				}

			if (!u->func)
			{
				SV_BeginRedirect (RD_CLIENT, host_client->language);
				Con_Printf("Command was disabled\n");
				SV_EndRedirect ();
			}
			else
			{
				SV_BeginRedirect (RD_CLIENT, host_client->language);
				u->func ();
				SV_EndRedirect ();
			}

			host_client = oldhost;
			return;
		}
	}

	if (!u->name)
		Con_Printf("%s tried to \"%s\"\n", host_client->name, s);
}
*/
#endif

//used when we can't use our getchallenge handshake for some reason.
//this is both nq (where there's no challenge at all) and qw-via-qwfwd (where the proxy handshakes before talking to the actual server)
void SV_Pext_f(void)
{
	int i;
	char *tag;
	char *val;

	if (host_client->pextknown)
		return;
	host_client->pextknown = true;

	host_client->fteprotocolextensions = 0;
	host_client->fteprotocolextensions2 = 0;
	host_client->ezprotocolextensions1 = 0;
	for (i = 1; i < Cmd_Argc(); )
	{
		tag = Cmd_Argv(i++);
		val = Cmd_Argv(i++);
		switch(strtoul(tag, NULL, 0))
		{
		case PROTOCOL_VERSION_FTE1:
			host_client->fteprotocolextensions = strtoul(val, NULL, 0) & Net_PextMask(PROTOCOL_VERSION_FTE1, ISNQCLIENT(host_client)) & PEXT_SERVERADVERTISE;
			break;
		case PROTOCOL_VERSION_FTE2:
			host_client->fteprotocolextensions2 = strtoul(val, NULL, 0) & Net_PextMask(PROTOCOL_VERSION_FTE2, ISNQCLIENT(host_client)) & PEXT2_SERVERADVERTISE;
			break;
		case PROTOCOL_VERSION_EZQUAKE1:
			host_client->ezprotocolextensions1 = strtoul(val, NULL, 0) & Net_PextMask(PROTOCOL_VERSION_EZQUAKE1, ISNQCLIENT(host_client)) & EZPEXT1_SERVERADVERTISE;
			break;
		}
	}

	SV_ClientProtocolExtensionsChanged(host_client);

	if (!host_client->supportedprotocols && Cmd_Argc() == 1)
		Con_DPrintf("%s reports no extended capabilities.\n", host_client->name);
	else
		Con_DPrintf("%s now using pext: %x, %x, %x\n", host_client->name, host_client->fteprotocolextensions, host_client->fteprotocolextensions2, host_client->ezprotocolextensions1);

#ifdef NQPROT
	if (ISNQCLIENT(host_client))
		SVNQ_New_f();
	else
#endif
		SV_New_f();
}



void SV_UserMVDList_f (void);
void SV_UserMVDInfo_f (void);
typedef struct
{
	char	*name;
	void	(*func) (void);
	int	noqchandling;
} ucmd_t;

ucmd_t ucmds[] =
{
	/*connection process*/
	{"new",			SV_New_f, true},
	{"pext",		SV_Pext_f, true},
	{"modellist",	SVQW_Modellist_f, true},
	{"soundlist",	SVQW_Soundlist_f, true},
	{"prespawn",	SVQW_PreSpawn_f, true},
	{"spawn",		SVQW_Spawn_f, true},
	{"begin",		SV_Begin_f, true},

	{"drop",		SV_Drop_f},
	{"disconnect",	SV_Drop_f},
	{"pings",		SV_Pings_f},
	{"enablecsqc",	SV_EnableClientsCSQC, 2},
	{"disablecsqc",	SV_DisableClientsCSQC, 2},

	/* issued by hand at client console*/
	{"rate",		SV_Rate_f},
	{"kill",		SV_Kill_f},
	{"pause",		SV_Pause_f},
	{"msg",			SV_Msg_f},
	{"efpslist",	Cmd_FPSList_f},	//don't conflict with the ktpro one
	{"vote",		SV_Vote_f},

	//{"ban",		Cmd_Ban_f},		//for admins
	//{"banip",		Cmd_BanIP_f},	//for admins
	//{"banrem",	Cmd_BanRem_f},	//for admins

	/*user interactions*/
	{"sayone",		SV_SayOne_f},
	{"say",			SV_Say_f},
	{"say_team",	SV_Say_Team_f},
#ifdef NQPROT
	{"status",		SVNQ_Status_f},
#endif

#ifdef SVRANKING
	{"topten",		Rank_ListTop10_f},
#endif

	{"setinfo",		SV_SetInfo_f},
	{"serverinfo",	SV_ShowServerinfo_f},

	/*download/demo commands*/
#ifdef MVD_RECORDING
	{"demolist",	SV_UserCmdMVDList_f},
	{"dlist",		SV_UserCmdMVDList_f},	//apparently people are too lazy to type.
									//mvdsv has 4 more variants, for 6 total doing the same thing.
	{"demoinfo",	SV_UserMVDInfo_f},
	{"dl",			SV_DemoDownload_f},
#endif
	{"stopdownload",SV_StopDownload_f},
	{"stopdl",		SV_StopDownload_f},	//mvdsv compat
	{"dlsize",		SV_DownloadSize_f},
	{"download",	SV_BeginDownload_f},
	{"nextdl",		SV_NextDownload_f, true},

	/*quakeworld specific things*/
	{"addseat",		Cmd_AddSeat_f},	//splitscreen
	{"join",		Cmd_Join_f},
	{"observe",		Cmd_Observe_f},
	{"ptrack",		SV_PTrack_f}, //ZOID - used with autocam
	{"snap",		SV_NoSnap_f},	//cheat detection

	/*cheats*/
	{"god",			Cmd_God_f},
	{"give",		Cmd_Give_f},
	{"noclip",		Cmd_Noclip_f},
	{"spiderpig",	Cmd_Spiderpig_f},
	{"6dof",		Cmd_6dof_f},
	{"fly",			Cmd_Fly_f},
	{"notarget",	Cmd_Notarget_f},
	{"setpos",		Cmd_SetPos_f},
#if defined(_DEBUG) && defined(SUBSERVERS)
	{"ssvtransfer", Cmd_SSV_Transfer_f},//transfer the player to a different map/server
	{"ssvsay",		Cmd_SSV_AllSay_f},	//says realm-wide
	{"ssvjoin",		Cmd_SSV_Join_f},	//transfer the player to a different map/server
#endif

#ifdef NQPROT
	{"name",		SVNQ_NQInfo_f},
#endif

#ifdef VOICECHAT
	{"voicetarg",	SV_Voice_Target_f},
	{"vignore",		SV_Voice_Ignore_f},	/*ignore/mute specific player*/
	{"muteall",		SV_Voice_MuteAll_f},	/*disables*/
#endif
	{"unmuteall",	SV_Voice_UnmuteAll_f}, /*reenables*/

	{NULL, NULL}
};

#ifdef Q2SERVER
ucmd_t ucmdsq2[] = {
	{"new", SV_New_f, true},
	{"configstrings", SVQ2_ConfigStrings_f, true},
	{"baselines", SVQ2_BaseLines_f, true},
	{"begin", SV_Begin_f, true},

	{"serverinfo", SV_ShowServerinfo_f, true},
	{"info", SV_ShowServerinfo_f, true},

	{"download", SV_BeginDownload_f, true},
	{"nextdl", SV_NextDownload_f, true},

	{"nextserver", SVQ2_NextServer_f, true},

	//fte stuff
	{"setinfo", SV_SetInfo_f, true},
	{"ftevote", SV_Vote_f, true},	//voting... kinda messed up by 'vote' being common in mods
	{"addseat", Cmd_AddSeat_f, true},		//for splitscreen

//#ifdef SVRANKING
//	{"topten", Rank_ListTop10_f, true},
//#endif

	//quakeworld uses 'drop', quake2 commonly uses that to chuck items away / to a friend.
	{"disconnect", SV_Drop_f, true},

	{NULL, NULL}
};
#endif

#ifdef NQPROT
ucmd_t nqucmds[] =
{
	{"new",			SVNQ_New_f, true},
	{"spawn",		SVNQ_Spawn_f, true},
	{"begin",		SVNQ_Begin_f, true},
	{"prespawn",	SVNQ_PreSpawn_f, true},

	{"status",		SVNQ_Status_f},


	{"god",			Cmd_God_f},
	{"give",		Cmd_Give_f},
	{"notarget",	Cmd_Notarget_f},
	{"fly",			Cmd_Fly_f},
	{"noclip",		Cmd_Noclip_f},
	{"setpos",		Cmd_SetPos_f},

	{"say",			SV_Say_f},
	{"say_team",	SV_Say_Team_f},
	{"tell",		SV_SayOne_f},
	{"efpslist",	Cmd_FPSList_f},	//don't conflict with the ktpro one

	{"pings",		SV_Pings_f},
	{"ping",		SVNQ_Ping_f},

	{"kill",		SV_Kill_f},
	{"pause",		SV_Pause_f},
	{"kick",		NULL},
	{"ban",			NULL},
	{"vote",		SV_Vote_f},

	/*DP download protocol*/
	{"dlsize",		SV_DownloadSize_f},
	{"download",	SV_BeginDownload_f},
	{"sv_startdownload",	SVDP_StartDownload_f},
	{"stopdownload",	SV_StopDownload_f},

	{"serverinfo", SV_ShowServerinfo_f},
	/*userinfo stuff*/
	{"setinfo",		SV_SetInfo_f},
	{"name",		SVNQ_NQInfo_f},
	{"color",		SVNQ_NQColour_f},
	{"playermodel",	SVNQ_DPModel_f},
//	{"pmodel",		SVNQ_DPModel_f},	//nehahra
	{"playerskin",	SVNQ_DPSkin_f},
	{"rate",		SV_Rate_f},
	{"rate_burstsize",	NULL},

#ifdef SVRANKING
	{"topten",		Rank_ListTop10_f},
#endif

	/*various misc extensions*/
	{"protocols",	SVNQ_Protocols_f, true},
	{"pext",		SV_Pext_f, true},
	{"enablecsqc",	SV_EnableClientsCSQC, 2},
	{"disablecsqc",	SV_DisableClientsCSQC, 2},
	{"challengeconnect", NULL},

	/*spectating, this should be fun...*/
	{"join", Cmd_Join_f},
	{"observe", Cmd_Observe_f},
	{"ptrack", SV_PTrack_f}, //ZOID - used with autocam

#ifdef VOICECHAT
	{"voicetarg",	SV_Voice_Target_f},
	{"vignore",		SV_Voice_Ignore_f},	/*ignore/mute specific player*/
	{"muteall",		SV_Voice_MuteAll_f},	/*disables*/
	{"unmuteall",	SV_Voice_UnmuteAll_f}, /*reenables*/
#endif

	{"playerexflags", SV_PlayerExFlags_f},

	{NULL, NULL}
};
#endif

/*
==================
SV_ExecuteUserCommand
==================
*/
/*FTESurf P2080 part A: a client command QC parses, or a csqc request, longer than
  sv_clientqc_maxlen (honest max 812 bytes) is not run, and a request's text past it is never made into QC strings.
  QC tokenizes without the engine's 80-argument cap, so length bounds what one command can make QC copy.*/
static cvar_t sv_clientqc_maxlen = CVARD("sv_clientqc_maxlen", "4096", "Server setting: longest player command accepted, in bytes; longer ones are ignored. 0 no limit.");
/*FTESurf P2080: each connection owes what its QC messages measurably cost -- temp bytes and temps
  made (sv_qcgcstats, kept by qclib) and time -- decaying at a rate a second. A new connection starts owing most of each
  burst, so reconnecting does not refill one. While owing more than a burst, its QC-bound messages are skipped before
  they are tokenized or any QC text is made; a connection that keeps sending while skipped is dropped. Honest worst
  case (a full save-sync listing) ~1.2 MB / ~70K temps in ~3 s; slowest honest message ~9 ms on x86.*/
static cvar_t sv_clientqc_bytes = CVARD("sv_clientqc_bytes", "4194304", "Server setting: temporary script text in bytes one player's messages may use at once before they are skipped. 0 no limit.");
static cvar_t sv_clientqc_bytesrate = CVARD("sv_clientqc_bytesrate", "1048576", "Server setting: how much of that text allowance is earned back each second.");
static cvar_t sv_clientqc_temps = CVARD("sv_clientqc_temps", "131072", "Server setting: temporary script strings one player's messages may make at once. 0 no limit.");
static cvar_t sv_clientqc_tempsrate = CVARD("sv_clientqc_tempsrate", "32768", "Server setting: how much of that string allowance is earned back each second.");
static cvar_t sv_clientqc_ms = CVARD("sv_clientqc_ms", "500", "Server setting: milliseconds of server time one player's messages may use at once. 0 no limit.");
static cvar_t sv_clientqc_msrate = CVARD("sv_clientqc_msrate", "150", "Server setting: how much of that time allowance is earned back each second.");
static cvar_t sv_clientqc_startshare = CVARD("sv_clientqc_startshare", "0.6", "Server setting: share of each allowance a new player starts with, from 0 to 1.");
static cvar_t sv_clientqc_skips = CVARD("sv_clientqc_skips", "4000", "Server setting: number of skipped messages after which a player is dropped. 0 never.");
static cvar_t sv_clientqc_skipsrate = CVARD("sv_clientqc_skipsrate", "1600", "Server setting: how fast the skipped message count falls, per second.");
typedef struct
{
	client_t *c;
	size_t bytes, temps;
	double t;
} qcacctmark_t;
static client_t *SV_QCOwner(void)
{
	return host_client->controller ? host_client->controller : host_client;
}
static void SV_QCAcctDecay(client_t *c)
{
	double now = Sys_DoubleTime(), dt;
	if (!c->qcacct_open)
	{
		double owe = 1 - bound(0, sv_clientqc_startshare.value, 1);
		c->qcacct_open = true;
		c->qcacct_time = now;
		c->qcacct_bytes = owe * max(0, sv_clientqc_bytes.value);
		c->qcacct_temps = owe * max(0, sv_clientqc_temps.value);
		c->qcacct_ms = owe * max(0, sv_clientqc_ms.value);
		c->qcacct_skips = 0;
		c->qcacct_steps = 0;
		return;
	}
	dt = now - c->qcacct_time;
	if (!(dt >= 0))
		dt = 0;
	else if (dt > 3600)
		dt = 3600;
	c->qcacct_time = now;
	c->qcacct_bytes = max(0, c->qcacct_bytes - dt*max(0, sv_clientqc_bytesrate.value));
	c->qcacct_temps = max(0, c->qcacct_temps - dt*max(0, sv_clientqc_tempsrate.value));
	c->qcacct_ms = max(0, c->qcacct_ms - dt*max(0, sv_clientqc_msrate.value));
	c->qcacct_skips = max(0, c->qcacct_skips - dt*max(0, sv_clientqc_skipsrate.value));
	c->qcacct_steps = max(0, c->qcacct_steps - dt*4);
}
static qboolean SV_QCAcctInDebt(client_t *c)
{
	SV_QCAcctDecay(c);
	if (c->netchan.remote_address.type == NA_LOOPBACK)
		return false;	//FTESurf Patch 2751: the game's own player. Loading a long run owed for up to a minute, and their save and load keys did nothing
	return (sv_clientqc_bytes.value > 0 && c->qcacct_bytes > sv_clientqc_bytes.value)
		|| (sv_clientqc_temps.value > 0 && c->qcacct_temps > sv_clientqc_temps.value)
		|| (sv_clientqc_ms.value > 0 && c->qcacct_ms > sv_clientqc_ms.value);
}
static void SV_QCAcctSkip(client_t *c)
{
	double now = Sys_DoubleTime();
	c->qcacct_skips += 1;
	if (now - c->qcacct_told >= 1)
	{
		c->qcacct_told = now;
		Con_DPrintf("%s: QC messages skipped, over its budget\n", c->name);
	}
	if (sv_clientqc_skips.value > 0 && c->qcacct_skips > sv_clientqc_skips.value)
	{
		if (!c->drop)
			Con_Printf("%s kept sending commands past this server's limits, dropped\n", c->name);
		c->drop = true;
		msg_badread = true;	//every client message loop stops reading this packet and drops them
	}
}
/*FTESurf: a client sends these once and never again: skipping one stalls a join that a big download has put in debt.
  In debt, 16 at once and 4 a second still run (and are still charged); past that they are skipped like the rest.*/
static qboolean SV_QCAcctJoinStep(client_t *c, const char *s)
{
	static const char *const steps[] = {"download", "enablecsqc", "setinfo"};
	size_t i, n;

	for (i = 0; i < countof(steps); i++)
	{
		n = strlen(steps[i]);
		if (!strncmp(s, steps[i], n) && (!s[n] || s[n] == ' '))
		{
			if (c->qcacct_steps >= 16)
				return false;
			c->qcacct_steps += 1;
			return true;
		}
	}
	return false;
}
static void SV_QCAcctBegin(qcacctmark_t *m)
{
	m->c = SV_QCOwner();
	m->bytes = sv_qcgcstats.totalbytes;
	m->temps = sv_qcgcstats.totalallocs;
	m->t = Sys_DoubleTime();
}
static void SV_QCAcctEnd(qcacctmark_t *m)
{
	client_t *c = m->c;
	SV_QCAcctDecay(c);
	c->qcacct_bytes += (double)(sv_qcgcstats.totalbytes - m->bytes);
	c->qcacct_temps += (double)(sv_qcgcstats.totalallocs - m->temps);
	c->qcacct_ms += (Sys_DoubleTime() - m->t) * 1000;
}
static ucmd_t *SV_UCmds(void)
{
#ifdef Q2SERVER
	if (ISQ2CLIENT(host_client))
		return ucmdsq2;
#endif
#ifdef NQPROT
	if (ISNQCLIENT(host_client))
		return nqucmds;
#endif
	return ucmds;
}
static qboolean SV_IsEngineOnly(const char *name)
{
	ucmd_t *u;
	for (u = SV_UCmds(); u->name; u++)
		if (!strcmp(name, u->name))
			return u->noqchandling == 1;
	return false;
}
//cheap, before tokenizing: only text that STARTS with an engine-only (noqchandling 1) name ended by a space, a tab or the
//end is passed; anything else (leading whitespace, or a name followed by punctuation) is treated as if it may reach QC.
//SV_ExecuteUserCommandBody checks Cmd_Argv(0) again after tokenizing.
static qboolean SV_CommandMayReachQC(const char *s)
{
	char name[64];
	size_t n = 0;
	while (*s && *s != ' ' && *s != '\t' && n < sizeof(name)-1)
	{
		if ((unsigned char)*s <= ' ')
			return true;
		name[n++] = *s++;
	}
	name[n] = 0;
	if (*s && *s != ' ' && *s != '\t')
		return true;	//longer than any command name
	return !SV_IsEngineOnly(name);
}

static qboolean SV_ClientQCAdmit(size_t bytes)
{
	client_t *c = host_client->controller ? host_client->controller : host_client;

	if (sv_clientqc_maxlen.ival > 0 && bytes > (size_t)sv_clientqc_maxlen.ival)
	{
		if (!c->qcadmit_warned)
			Con_DPrintf("%s sent a %u-byte command, over sv_clientqc_maxlen: not run\n", c->name, (unsigned int)bytes);
		c->qcadmit_warned = true;
		return false;
	}
	return true;
}

/*FTESurf P1998: at developer 1 (how the lobbies run) every client command was echoed whole and without a limit. Each
  echo is now cut short, and a connection's echoes are limited to sv_cmdecho_rate a second (sv_cmdecho_burst at once);
  the number held back is printed with its next echo. Measured honest clients: at most 11 commands a second (37 in 10 s)
  outside downloads, whose nextdl commands come at up to 1,900 a second.*/
static cvar_t sv_cmdecho_rate = CVARD("sv_cmdecho_rate", "20", "FTESurf P1998: console lines about one connection's commands a second; the rest are counted. 0: no limit.");
static cvar_t sv_cmdecho_burst = CVARD("sv_cmdecho_burst", "100", "FTESurf P1998: ...this many at once.");
//takes one of the connection's lines; false if it has none left (counted, and the count is printed with its next line)
static qboolean SV_ClientMayPrint(client_t *c)
{
	double now, burst;

	if (sv_cmdecho_rate.value > 0)
	{
		now = Sys_DoubleTime();
		burst = max(1, sv_cmdecho_burst.value);
		if (!c->cmdecho_open)
		{
			c->cmdecho_open = true;
			c->cmdecho_tokens = burst;
			c->cmdecho_time = now;
		}
		if (now > c->cmdecho_time)
			c->cmdecho_tokens = min(burst, c->cmdecho_tokens + (now - c->cmdecho_time) * sv_cmdecho_rate.value);
		c->cmdecho_time = now;
		if (c->cmdecho_tokens < 1)
		{
			c->cmdecho_held++;
			return false;
		}
		c->cmdecho_tokens -= 1;
	}
	if (c->cmdecho_held)
	{
		Con_Printf("(%u lines about %s not shown)\n", c->cmdecho_held, c->name);
		c->cmdecho_held = 0;
	}
	return true;
}
static qboolean SV_ClientMayDPrint(client_t *c)
{
	extern cvar_t log_developer;
	return (developer.ival || log_developer.ival) && SV_ClientMayPrint(c);
}
static void SV_CommandEcho(client_t *c, const char *s)
{
	int level = (c->netchan.remote_address.type==NA_LOOPBACK)?2:1;
	extern cvar_t log_developer;
	char text[132];

	if (developer.ival < level && !log_developer.ival)
		return;	//Con_DLPrintf would not print it
	if (SV_ClientMayPrint(c))
		Con_DLPrintf(level, "Client command: %s\n", SV_OutsideText(s, text, sizeof(text)));
}

static void SV_ExecuteUserCommandRun (const char *s, qboolean fromQC, qboolean indebt)
{
	ucmd_t	*u;
	client_t *oldhost = host_client;

	SV_CommandEcho(SV_QCOwner(), s);	//FTESurf P1998

	Cmd_TokenizeString (s, false, false);
	if (indebt && !SV_IsEngineOnly(Cmd_Argv(0)))
	{	//...and checked again on the name the tokenizer really read
		SV_QCAcctSkip(SV_QCOwner());
		return;
	}
	sv_player = host_client->edict;

	Cmd_ExecLevel=1;

#ifdef Q2SERVER
	if (ISQ2CLIENT(host_client))
		u = ucmdsq2;
	else
#endif
#ifdef NQPROT
	if (ISNQCLIENT(host_client))
		u = nqucmds;
	else
#endif
		u=ucmds;

	for ( ; u->name ; u++)
		if (!strcmp (Cmd_Argv(0), u->name) )
		{
			if (u->noqchandling==2)
			{	//issue the command then let the QC handle it too
				if (!fromQC && !SV_ClientQCAdmit(strlen(s)))	//FTESurf P2080
				{
					host_client = oldhost;
					return;
				}
				if (!fromQC)
				{
					if (u->func)
						u->func();
					if (host_client->spawned)
						PR_KrimzonParseCommand(s);
				}
				host_client = oldhost;
				return;
			}
			if (!fromQC && !u->noqchandling && !SV_ClientQCAdmit(strlen(s)))	//FTESurf P2080
			{
				host_client = oldhost;
				return;
			}
			if (!fromQC && !u->noqchandling)
			{
				if (PR_KrimzonParseCommand(s))	//KRIMZON_SV_PARSECLIENTCOMMAND has the opportunity to parse out certain commands.
				{
					host_client = oldhost;
					return;
				}
			}
//			SV_BeginRedirect (RD_CLIENT, host_client->language);
			if (u->func)
				u->func();
			host_client = oldhost;
//			SV_EndRedirect ();
			return;
		}

	if (!u->name)
	{
#ifdef HLSERVER
		if (HLSV_ClientCommand(host_client))
		{
			host_client = oldhost;
			return;
		}
#endif

		if (!fromQC && !SV_ClientQCAdmit(strlen(s)))	//FTESurf P2080
		{
			host_client = oldhost;
			return;
		}
		if (!fromQC)
		{
			if (PR_UserCmd(s))			//Q2 and MVDSV command handling only happens if the engine didn't recognise it.
			{
				host_client = oldhost;
				return;
			}
		}
#ifdef SVRANKING
		if (sv_cmdlikercon.value && host_client->rankid)
		{
			char adr[MAX_ADR_SIZE];
			char remaining[1024];
			int i;
			rankstats_t stats;

			if (!Rank_GetPlayerStats(host_client->rankid, &stats))
			{
				host_client = oldhost;
				return;
			}

			Log_String(LOG_RCON, va("cmd from %s - %s:\n%s\n"
				, NET_AdrToString (adr, sizeof(adr), &net_from), host_client->name, s));

			Con_TPrintf ("cmd from %s:\n%s\n"
				, host_client->name, s);

			SV_BeginRedirect (RD_CLIENT, host_client->language);

			remaining[0] = 0;

			for (i=0 ; i<Cmd_Argc() ; i++)
			{
				if (strlen(remaining)+strlen(Cmd_Argv(i))>=sizeof(remaining)-1)
				{
					Con_Printf("cmd was too long\n");
					host_client = oldhost;
					SV_EndRedirect ();
					Con_Printf ("cmd from %s:\n%s\n"
						, NET_AdrToString (adr, sizeof(adr), &net_from), "Was too long - possible buffer overflow attempt");
					return;
				}
				Q_strncatz(remaining, Cmd_Argv(i), sizeof(remaining));
				Q_strncatz(remaining, " ", sizeof(remaining));
			}

			Cmd_ExecuteString (remaining, stats.trustlevel);
			host_client = oldhost;
			SV_EndRedirect ();
			return;
		}
#endif
		if (SV_ClientMayDPrint(host_client))
			Con_DPrintf ("Bad user command: %s\n", Cmd_Argv(0));	//FTESurf: developer only, a packet can hold 20,000 of them
	}

	host_client = oldhost;
	SV_EndRedirect ();
}

/*FTESurf P2077: everything a client's command costs -- echo, tokenizing, length checks, the QC parse, and the engine
  command's own body (setinfo, kill, dl...; they ran after the QC's cost was taken, and the engine-only ones were never
  measured) -- goes on its connection's P2080 account. What is skipped while in debt is unchanged: QC-bound commands,
  never "drop", an engine-only one or a few join steps a second (SV_QCAcctJoinStep). Measured honest clients use at most 13 ms a second of the 150 ms a second the
  account earns back (x86-64, nextdl downloads included).*/
static void SV_ExecuteUserCommandBody (const char *s, qboolean fromQC)
{
	qboolean indebt;
	qcacctmark_t m;

	if (host_client->state < cs_connected)
		return;
	if (fromQC)
	{	//QC asked for it: its cost is on the account of whatever the QC is running for (a client message, or none)
		SV_ExecuteUserCommandRun(s, true, false);
		return;
	}

	//FTESurf P2080 D2: in debt, its QC-bound commands are skipped before they are even tokenized...
	indebt = SV_QCAcctInDebt(SV_QCOwner());
	if (indebt && (!strcmp(s, "drop") || SV_QCAcctJoinStep(SV_QCOwner(), s)))
		indebt = false;	//leaving is always allowed (or it stays a ghost until the timeout)
	if (indebt && SV_CommandMayReachQC(s))
	{
		SV_QCAcctSkip(SV_QCOwner());
		return;
	}

	SV_QCAcctBegin(&m);
	SV_ExecuteUserCommandRun(s, false, indebt);
	SV_QCAcctEnd(&m);
}

#ifdef SERVERONLY
sv_slowcmd_t sv_slowcmd;
#endif
void SV_ExecuteUserCommand (const char *s, qboolean fromQC)
{
	client_t *client = host_client;
	SV_HeldSourceBoundary(client, fromQC ? HELD_EFFECT : HELD_COMMAND_ENTER);
	if (!fromQC) SV_HeldSourceCommand(client,s,true);
#ifdef SERVERONLY
	if (!fromQC && sv_showwakes.value)
	{	//FTESurf Patch 2783
		double t = Sys_DoubleTime();
		char name[sizeof(sv_slowcmd.name)];
		size_t i;
		for (i = 0; i < sizeof(name)-1 && ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '_'); i++)
			name[i] = s[i];	//a client's text: only what a command's name is made of
		name[i] = 0;
		SV_ExecuteUserCommandBody(s, fromQC);
		t = Sys_DoubleTime() - t;
		if (t > sv_slowcmd.secs)
		{
			sv_slowcmd.secs = t;
			memcpy(sv_slowcmd.name, name, sizeof(name));
		}
	}
	else
#endif
	SV_ExecuteUserCommandBody(s, fromQC);
	if (!fromQC) SV_HeldSourceCommand(client,s,false);
	SV_HeldSourceBoundary(client, fromQC ? HELD_EFFECT : HELD_COMMAND_EXIT);
}

int implevels[256];
qboolean SV_FilterImpulse(int imp, int level)
{
	if (imp < 0 || imp > 255)
		return true;	//erm

	if (implevels[imp] > level)
		return false;

	return true;
}
void SV_FilterImpulseInit(void)
{
	char buffer[1024];
	char *s;
	int lev;
	int imp;
	memset(implevels, 0, sizeof(implevels));

	s = COM_LoadStackFile("impfiltr.cfg", buffer, sizeof(buffer), NULL);
	if (!s)
		Con_DPrintf("impfiltr.cfg not found. Impulse filters are disabled\n");

	while(s)
	{
		s = COM_Parse(s);
		if (!s)
			return;
		imp = atoi(com_token);
		s = COM_Parse(s);
		if (!s)
		{
			Con_Printf("Unexpected eof in impfiltr.cfg\n");
			return;
		}
		lev = atoi(com_token);
		if (imp > 255 || imp < 0 || lev < 0 || lev > RESTRICT_MAX)
			Con_Printf("impfiltr.cfg - bad paramters\n");
		else
			implevels[imp] = lev;
	}
}
/*
===========================================================================

USER CMD EXECUTION

===========================================================================
*/
#ifdef SERVERONLY
/*
===============
V_CalcRoll

Used by view and sv_user
===============
*/
float V_CalcRoll (vec3_t angles, vec3_t velocity)
{
	vec3_t	forward, right, up;
	float	sign;
	float	side;
	float	value;

	AngleVectors (angles, forward, right, up);
	side = DotProduct (velocity, right);
	sign = side < 0 ? -1 : 1;
	side = fabs(side);

	value = cl_rollangle.value;

	if (side < cl_rollspeed.value)
		side = side * value / cl_rollspeed.value;
	else
		side = value;

	return side*sign;

}
#endif



//============================================================================

vec3_t	pmove_mins, pmove_maxs;

/*
FTESurf P1929: gun gates require an eligible local or explicitly opted-in lobby player.
Validate at movement/snapshot time as well as in game code: the once-a-frame QC sweep can run after a packet.
*/
qboolean SV_ContactPortalsAllowed(wedict_t *player)
{
#ifndef USEAREAGRID
	return false;
#else
	extern cvar_t sv_public;
	unsigned int owner;
	int i, players = 0;
	client_t *cl;
	cvar_t *master, *key, *lobby;
	if (!player || sv.state != ss_active || sv_nqplayerphysics.ival)
		return false;
	owner = NUM_FOR_EDICT(svprogfuncs, (edict_t*)player);
	if (!owner || owner > sv.allocated_client_slots)
		return false;
	cl = &svs.clients[owner-1];
	if (cl->state != cs_spawned || cl->spectator || cl->protocol == SCP_BAD || cl->controller || cl->controlled)
		return false;
	master = Cvar_FindVar("lobby_master");
	key = Cvar_FindVar("lobby_master_key");
	if (sv_portalgun_stage.ival == 1)
		return sv_public.ival == 0 && (!master || !*master->string) && (!key || !*key->string);
	lobby = Cvar_FindVar("lobby_enable");
	if (sv_portalgun_lobbies.ival == 1)
	{
#ifdef PEXT_CSQC
		cvar_t *nocollide = Cvar_FindVar("lobby_nocollide");
		return lobby && lobby->ival && nocollide && nocollide->ival && cl->protocol == SCP_QUAKEWORLD &&
			(cl->fteprotocolextensions & PEXT_CSQC);
#else
		return false;
#endif
	}
	// Solo listen-server Practice is independent of the network and cheats switches.
	if (isDedicated || sv_public.ival > 0 || (lobby && lobby->ival) || (master && *master->string) ||
		(key && *key->string) || cl->netchan.remote_address.type != NA_LOOPBACK)
		return false;
	for (i = 0; i < svs.allocated_client_slots; i++)
	{
		client_t *cl = &svs.clients[i];
		if (cl->state == cs_free || cl->state == cs_zombie)
			continue;
		if (cl->state != cs_spawned || cl->spectator || cl->protocol == SCP_BAD ||
			cl->netchan.remote_address.type != NA_LOOPBACK || ++players > 1)
			return false;
	}
	return players == 1;
#endif
}

static qboolean AddPmovePhysent(world_t *w, wedict_t *player, wedict_t *check, qboolean contact)
{
	physent_t	*pe;
	int			solid = contact ? SOLID_PORTAL : check->v->solid;
	enum q1contents_e			q1contents;
	// Reject foreign copies before they consume a prediction slot.
	if (!World_PuzzleAllows(check, player))
		return true;
	if (pmove.numphysent == MAX_PHYSENTS)
		return false;
	pe = &pmove.physents[pmove.numphysent];
	pe->notouch = !((int)player->xv->dimension_solid & (int)check->xv->dimension_hit);
	if (!((int)player->xv->dimension_hit & (int)check->xv->dimension_solid))
		return true;
	if (!check->v->size[0])	//points are not meant to be solid
		return true;
	pmove.numphysent++;

	VectorCopy (check->v->origin, pe->origin);
	pe->info = NUM_FOR_EDICT(w->progs, check);
	pe->nonsolid = solid == SOLID_TRIGGER;
	pe->isportal = solid == SOLID_PORTAL;
	pe->portalhalf[0] = pe->portalhalf[1] = 0;
	memset(pe->portaltransform, 0, sizeof(pe->portaltransform));
	if (pe->isportal)
	{
		static const char *fields[] = {"lpd_ob", "lpd_fb", "lpd_rb", "lpd_ub"};
		int p;
		//FTESurf Patch 1911: remembered field lookups (reset on every progs load, SV_FS_ResetFieldCaches), not a name
		//search per portal per player move; the world here is always the server's (svprogfuncs)
		evalc_t *c = (w->progs == svprogfuncs) ? evalc_pmportal : NULL;
		eval_t *hw = w->progs->GetEdictFieldValue(w->progs, (void*)check, "lpd_hw", ev_float, c ? &c[0] : NULL);
		eval_t *hh = w->progs->GetEdictFieldValue(w->progs, (void*)check, "lpd_hh", ev_float, c ? &c[1] : NULL);
		if (contact)
		{
			eval_t *shelf = w->progs->GetEdictFieldValue(w->progs, (void*)check, "pg_shelf", ev_float, c ? &c[6] : NULL);
			pe->isportal = PM_PORTAL_CONTACT;
			pe->portalshelf = shelf && shelf->_float == 1;
		}
		else
		{
			eval_t *dst = w->progs->GetEdictFieldValue(w->progs, (void*)check, "lpd_dst", ev_entity, c ? &c[7] : NULL);
			if (dst && dst->edict > 0 && (unsigned)dst->edict < w->num_edicts)
			{
				edict_t *partner = EDICT_NUM_PB(w->progs, dst->edict);
				eval_t *exitwidth = w->progs->GetEdictFieldValue(w->progs, partner, "lpd_hw", ev_float, c ? &c[0] : NULL);
				if (exitwidth) pe->portalexitwidth = exitwidth->_float;
			}
		}
		if (hw && hh)
		{
			pe->portalhalf[0] = hw->_float;
			pe->portalhalf[1] = hh->_float;
		}
		for (p = 0; p < countof(fields); p++)
		{
			eval_t *basis = w->progs->GetEdictFieldValue(w->progs, (void*)check, fields[p], ev_vector, c ? &c[2+p] : NULL);
			if (basis) VectorCopy(basis->_vector, pe->portaltransform[p]);
		}
	}
	q1contents = (int)check->v->skin;
	/* FTESurf Patch 280: a func_slide.  Its skin is a TAG, not a contents
	   override -- the brush must collide exactly as a skin-0 SOLID_BSP does, so
	   the switch below is fed 0 (safedefault: forcecontentsmask 0, solid) and
	   only the flag byte remembers what it was.  pe is not memset (see the
	   Patch 203 note below), so this is written on every path through here. */
	pe->slideflags = PMSLIDE_FLAGS_FROM_SKIN((int)q1contents);
	if (pe->slideflags)
		q1contents = 0;
	if (solid == SOLID_LADDER)
		q1contents = Q1CONTENTS_LADDER;	//legacy crap
	else if (solid == SOLID_CORPSE)
		q1contents = Q1CONTENTS_CORPSE;	//legacy crap
	safeswitch(q1contents)
	{
	case Q1CONTENTS_EMPTY:			pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_EMPTY;	break;
	case Q1CONTENTS_SOLID:			pe->nonsolid = false;	pe->forcecontentsmask = FTECONTENTS_SOLID;	break;
	case Q1CONTENTS_WATER:			pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_WATER;	break;
	case Q1CONTENTS_LAVA:			pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_LAVA;	break;
	case Q1CONTENTS_SLIME:			pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_SLIME;	break;
	case Q1CONTENTS_SKY:			pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_SKY;	break;
	case HLCONTENTS_CLIP:			pe->nonsolid = false;	pe->forcecontentsmask = FTECONTENTS_PLAYERCLIP|FTECONTENTS_MONSTERCLIP;	break;
	case HLCONTENTS_CURRENT_0:		pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_WATER|Q2CONTENTS_CURRENT_0;			break;
	case HLCONTENTS_CURRENT_90:		pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_WATER|Q2CONTENTS_CURRENT_90;		break;
	case HLCONTENTS_CURRENT_180:	pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_WATER|Q2CONTENTS_CURRENT_180;		break;
	case HLCONTENTS_CURRENT_270:	pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_WATER|Q2CONTENTS_CURRENT_270;		break;
	case HLCONTENTS_CURRENT_UP:		pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_WATER|Q2CONTENTS_CURRENT_UP;		break;
	case HLCONTENTS_CURRENT_DOWN:	pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_WATER|Q2CONTENTS_CURRENT_DOWN;		break;
	case HLCONTENTS_TRANS:			pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_EMPTY;	break;
	case Q1CONTENTS_LADDER:			pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_LADDER;			break;
	case Q1CONTENTS_MONSTERCLIP:	pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_MONSTERCLIP;	break;
	case Q1CONTENTS_PLAYERCLIP:		pe->nonsolid = false;	pe->forcecontentsmask = FTECONTENTS_PLAYERCLIP;		break;
	case Q1CONTENTS_CORPSE:			pe->nonsolid = true;	pe->forcecontentsmask = FTECONTENTS_CORPSE;			break;
	safedefault:
		pe->forcecontentsmask = 0;
		break;
	}
	/* FTESurf Patch 203.  pe is taken raw out of the array at :7045 and is NOT
	   memset, so every field this function does not write is whatever the last
	   occupant of the slot left there.  scale is one of those: nothing in this
	   file has ever set it, and PM_TransformedHullCheck passes it to
	   PM_HullTrace.  That path needs model->numhullplanes >= 4, which no
	   SOLID_BSP brush has and no prop reaches (the filters above admit only
	   TRIGGER/BSP/PORTAL/BBOX/SLIDEBOX/LADDER), so the garbage has never been
	   read -- but it is one `if` away from being read, and PM_HullTrace's own
	   `if (scale <= 0) scale = 1` says what the intended value is. */
	pe->scale = 1;

	if (solid == SOLID_PORTAL || solid == SOLID_BSP || solid == SOLID_BSPTRIGGER)
	{
		if(progstype != PROG_H2)
			pe->angles[0]*=r_meshpitch.value;	//quake is wierd. I guess someone fixed it hexen2... or my code is buggy or something...
		pe->model = sv.models[(int)(check->v->modelindex)];
		VectorCopy (check->v->angles, pe->angles);

		/* FTESurf Patch 203, gap G3 -- a modelless SOLID_PORTAL got garbage bounds.

		   This branch never wrote mins/maxs; the `else` below was the only place
		   they were set.  For a SOLID_BSP that is harmless, because pe->model is
		   non-NULL and PM_PlayerTrace then takes a path that never reads them.

		   A portal does not have to have a model.  Source's linked_portal_door is
		   a point entity whose aperture comes from setsize, so modelindex is 0,
		   pe->model comes back NULL, and PM_PlayerTrace fell into its `!pe->model`
		   branch -- which read the stale mins/maxs as a box (a random size, at the
		   portal's origin) and, worse, did not call PM_PortalCSG at all.  So the
		   portal both blocked like a wall and never carved the wall behind it.

		   Copying them here is free for the model case (still never read) and is
		   the entire aperture for the modelless one.  NULL the model explicitly
		   instead of trusting sv.models[0]: index 0 is the empty precache slot and
		   nothing in the loader promises what sits in it. */
		if (!(int)check->v->modelindex)
			pe->model = NULL;
		VectorCopy (check->v->mins, pe->mins);
		VectorCopy (check->v->maxs, pe->maxs);
	}
	/*
	FTESurf Patch 229 -- the server never gave a prop to its own pmove.

	SOLID_PHYSICS_TRIMESH props were absent from AddLinksToPmove's solid filter
	entirely, so they never got here; and this function only ever attached a
	model in the SOLID_BSP branch above, so even once admitted they would have
	collided as a bounding box.  Both halves are needed and either alone is inert.

	The CLIENT has predicted these props as solid all along -- CL_SetSolidEntities
	accepts an alias model that exposes NativeTrace (cl_ents.c:7232-7241) -- so the
	disagreement ran the surprising way round: the client stopped the player at the
	prop and the server, which had nothing there at all, said they never stopped.
	That is the rubber-band, and it is a total absence rather than a mismatch.
	Server-side traceline/bullets always worked, because those go through
	World_Move (world.c:1268), which is why the code reads as though it were fine.

	Everything downstream already exists from Patches 54-64: sv_ents.c:3601 encodes
	this solid as ES_SOLID_BSP so the client predicts it, and PM_TransformedHullCheck
	handles NativeTrace + hull + scale (pmovetst.c:304, 384-443).  pmovetst.c lives
	in common/ and is compiled into both sides, so once pe->{model,origin,angles,
	scale} match, both run the same function on the same data and agree by
	construction.  This is only the wiring.

	SEPARATE BRANCH, not an extension of the one above, for two reasons.  That one
	multiplies pe->angles[0] by r_meshpitch BEFORE its VectorCopy overwrites it --
	dead code operating on the previous slot's occupant, left alone here because
	fixing it is not this patch's job.  And the order below is deliberate: it
	mirrors CL_SetSolidEntities (cl_ents.c:7246-7248) EXACTLY, copy-then-multiply,
	because prediction parity is between these two pmove feeds and nothing else.
	(Note for whoever reads this next: pmovetst.c then calls AngleVectorsMesh, which
	applies r_meshpitch AGAIN, while the server's non-pmove path in world.c:1156
	applies it once to raw angles.  So pmove and World_Move already disagree for a
	PITCHED or ROLLED prop.  Invisible today -- props are yaw-only -- and it is a
	pre-existing inconsistency in the other path, not one introduced here.  Matching
	the client is unambiguously right for THIS function.)
	*/
	else if (solid == SOLID_PHYSICS_TRIMESH || solid == SOLID_PHYSICS_BOX)
	{
		pe->model = ((int)check->v->modelindex) ? sv.models[(int)check->v->modelindex] : NULL;

		VectorCopy (check->v->angles, pe->angles);
		pe->angles[0] *= r_meshpitch.value;
		pe->angles[2] *= r_meshroll.value;

		//The value the CLIENT DECODES, not the raw float: sv_ents.c:3950-3953 sends
		//`!scale ? 16 : bound(1, scale*16, 255)` and cl_ents.c:7791 divides by 16.
		//Using the raw float here would desync any non-dyadic modelscale by up to
		//1/16 -- and 52% of the props in this library carry a modelscale != 1.
		//
		//THE (int) IS THE WHOLE POINT AND IT WAS MISSING.  entity_state_t::scale is
		//a qbyte (protocol.h:1434), so the wire value is trunc(scale*16); without
		//the cast this computed the right EXPRESSION at the wrong PRECISION and the
		//comment above described a parity the line did not deliver.  modelscale 1.4
		//predicted as 1.3750 on the client and moved against 1.4000 here.  Measured
		//at 1970 solid props across 97 maps, worst surf_spacemonkeys at 174
		//(FTESurf tools/census/propsolid.py).
		//
		//FTESurf's SV_SpawnProp now floors .scale to 1/16 at the source, which makes
		//this cast a no-op there and brings World_Move (world.c:1405, :1420, :1428,
		//raw float) into line as well -- three readers no QC can reach from here.
		//The cast stays because it is what makes the ENGINE self-consistent for a
		//mod that does not quantise, and it is idempotent for one that does.
		if (!check->xv->scale)
			pe->scale = 1;
		else
			pe->scale = (float)(int)bound(1, check->xv->scale*16, 255) / 16.0;

		//Kept for the model-less case: PM_PlayerTrace falls back to a box, exactly
		//as the client does when its own model_precache slot is not loaded yet.
		VectorCopy (check->v->mins, pe->mins);
		VectorCopy (check->v->maxs, pe->maxs);
	}
	else
	{
		pe->model = NULL;
		VectorCopy (check->v->mins, pe->mins);
		VectorCopy (check->v->maxs, pe->maxs);
		VectorClear (pe->angles);
	}
	return true;
}

static qboolean AddEntityToPmove(world_t *w, wedict_t *player, wedict_t *check)
{
	return AddPmovePhysent(w, player, check, false);
}

#if 1
#ifdef USEAREAGRID
extern size_t areagridsequence;
static void AddLinksToPmove (world_t *w, wedict_t *player, areagridlink_t *node)
{
	int Q1_HullPointContents (hull_t *hull, int num, vec3_t p);
	link_t		*l, *next;
	wedict_t		*check;
	int			pl;
	int			i;
	int			solid;

	pl = EDICT_TO_PROG(w->progs, player);

	// touch linked edicts
	for (l = node->l.next ; l != &node->l ; l = next)
	{
		next = l->next;
		for (i=0 ; i<3 ; i++)
			if (((areagridlink_t*)l)->absmin[i] > pmove_maxs[i]
			|| ((areagridlink_t*)l)->absmax[i] < pmove_mins[i])
				break;
		if (i != 3)
			continue;
		check = ((areagridlink_t*)l)->ed;

		if (check->gridareasequence == areagridsequence)
			continue;
		check->gridareasequence = areagridsequence;

		if (check->v->owner == pl)
			continue;		// player's own missile
		if (check == player)
			continue;
		solid = check->v->solid;
		if (
			(solid == SOLID_TRIGGER && check->v->skin < 0)
			|| solid == SOLID_BSP
			|| solid == SOLID_PORTAL
			|| solid == SOLID_BBOX
			|| solid == SOLID_SLIDEBOX
			|| solid == SOLID_LADDER
			//FTESurf Patch 229: Source props. Without these two the player's move
			//never even considers a prop_dynamic/prop_physics on the SERVER, while
			//the client predicts it solid -- see AddEntityToPmove for the whole story.
			|| solid == SOLID_PHYSICS_TRIMESH
			|| solid == SOLID_PHYSICS_BOX
			//|| (solid == SOLID_PHASEH2 && progstype == PROG_H2) //logically matches hexen2, but I hate it
			)
		{
			if (!AddEntityToPmove(w, player, check))
				break;
		}
	}
}

//ignores mins/maxs.
//portals are expected to be weird. player movement code is nasty.
static void AddPortalsToPmove (world_t *w, wedict_t *player, areagridlink_t *node)
{
	link_t		*l, *next;
	wedict_t	*check;
	int			pl;
//	int			i;
	int			solid;

	pl = EDICT_TO_PROG(w->progs, player);

	// touch linked edicts
	for (l = node->l.next ; l != &node->l ; l = next)
	{
		next = l->next;
		check = ((areagridlink_t*)l)->ed;

		if (check->gridareasequence == areagridsequence)
			continue;
		check->gridareasequence = areagridsequence;

		if (check->v->owner == pl)
			continue;		// player's own missile
		if (check == player)
			continue;
		solid = check->v->solid;
		if (
			(solid == SOLID_TRIGGER && check->v->skin < 0)
			|| solid == SOLID_BSP
			|| solid == SOLID_PORTAL
			|| solid == SOLID_BBOX
			|| solid == SOLID_SLIDEBOX
			|| solid == SOLID_LADDER
			//FTESurf Patch 229: Source props. Without these two the player's move
			//never even considers a prop_dynamic/prop_physics on the SERVER, while
			//the client predicts it solid -- see AddEntityToPmove for the whole story.
			|| solid == SOLID_PHYSICS_TRIMESH
			|| solid == SOLID_PHYSICS_BOX
			//|| (solid == SOLID_PHASEH2 && progstype == PROG_H2) //logically matches hexen2, but I hate it
			)
		{
			if (!AddEntityToPmove(w, player, check))
				break;
		}
	}
}
/*
FTESurf P1929: what stands at a contact portal's exit, so the server sees it as the client does.  The lists above reach
256 units from the player and an exit can be anywhere.  Does nothing unless a contact portal is in the list, and those
get there only when SV_ContactPortalsAllowed.  If the list fills up the exits cannot be checked, so the portals are
left out and their surfaces stay solid.
*/
static void AddExitLinksToPmove (world_t *w, wedict_t *player, areagridlink_t *node, const vec3_t mins, const vec3_t maxs)
{
	link_t *l, *next;
	int i, solid, pl = EDICT_TO_PROG(w->progs, player);
	unsigned int num;

	for (l = node->l.next ; l != &node->l ; l = next)
	{
		wedict_t *check = ((areagridlink_t*)l)->ed;
		next = l->next;
		if (check->v->owner == pl || check == player)
			continue;
		solid = check->v->solid;
		if (!((solid == SOLID_TRIGGER && check->v->skin < 0) || solid == SOLID_BSP || solid == SOLID_BBOX || solid == SOLID_SLIDEBOX ||
			solid == SOLID_LADDER || solid == SOLID_PHYSICS_TRIMESH || solid == SOLID_PHYSICS_BOX))
			continue;	//the portals are all in the list already
		for (i = 0; i < 3; i++)
			if (check->v->absmin[i] > maxs[i] || check->v->absmax[i] < mins[i])
				break;
		if (i != 3)
			continue;
		num = NUM_FOR_EDICT(w->progs, check);
		for (i = 1; i < pmove.numphysent; i++)
			if (pmove.physents[i].info == num)
				break;
		if (i < pmove.numphysent)
			continue;
		if (!AddEntityToPmove(w, player, check))
			return;
	}
}
//everything solid in this box behind a portal
static void AddExitToPmove (world_t *w, wedict_t *player, const vec3_t mins, const vec3_t maxs)
{
	int ming[2], maxg[2], g[2];
	CALCAREAGRIDBOUNDS(w, mins, maxs);
	AddExitLinksToPmove(w, player, &w->jumboarea, mins, maxs);
	for (g[0] = ming[0]; g[0] < maxg[0]; g[0]++)
		for (g[1] = ming[1]; g[1] < maxg[1]; g[1]++)
			AddExitLinksToPmove(w, player, &w->gridareas[g[0] + g[1]*w->gridsize[0]], mins, maxs);
}
//Patch 3045: the same for the map's own doors that the player can reach with this command. Without it he comes out inside a
//brush entity there, unseen until the next command. Older movements keep doing so, their recordings were made that way.
static void AddDoorExitsToPmove (world_t *w, wedict_t *player)
{
	int i, count = pmove.numphysent;
	vec3_t mins, maxs;
	for (i = 1; i < count; i++)
		if (PM_DoorExitBox(&pmove.physents[i], mins, maxs))
			AddExitToPmove(w, player, mins, maxs);
}
static void AddContactExitsToPmove (world_t *w, wedict_t *player)
{
	int i, k, count = pmove.numphysent;
	vec3_t mins, maxs;
	for (i = 1; i < count; i++)
	{
		if (pmove.physents[i].isportal != PM_PORTAL_CONTACT)
			continue;
		for (k = 0; k < 3; k++)
		{
			mins[k] = pmove.physents[i].portaltransform[0][k] - 256;
			maxs[k] = pmove.physents[i].portaltransform[0][k] + 256;
		}
		AddExitToPmove(w, player, mins, maxs);
		if (pmove.numphysent == MAX_PHYSENTS)
		{
			for (k = 1; k < count; k++)
				if (pmove.physents[k].isportal == PM_PORTAL_CONTACT)
					pmove.physents[k].nonsolid = true;
			return;
		}
	}
}
void AddAllLinksToPmove (world_t *w, wedict_t *player)
{
	int ming[2], maxg[2], g[2];
	unsigned int i;
	wedict_t *gate, *owners[2];
	int o, nowners;
	qboolean checked = false;
	CALCAREAGRIDBOUNDS(w, pmove_mins, pmove_maxs);

	areagridsequence++;

	AddLinksToPmove(w, player, &w->jumboarea);
	for (g[0] = ming[0]; g[0] < maxg[0]; g[0]++)
		for (g[1] = ming[1]; g[1] < maxg[1]; g[1]++)
			AddLinksToPmove(w, player, &w->gridareas[g[0] + g[1]*w->gridsize[0]]);

	AddPortalsToPmove(w, player, &w->portallist);
	if (w == &sv.world)
		AddDoorExitsToPmove(w, player);
	// Gun gates are SOLID_NOT in the world. Never let them fall back to map
	// portal CSG (including on load before the game DLL has swept old gates).
	if (w != &sv.world || !(nowners = SV_ContactMoverOwners(player, owners)))
		return;
	for (o = 0; o < nowners; ++o)
		for (i = 0; i < countof(sv_contactgates); ++i)
		{
			gate = SV_ContactGateAt(i, owners[o]);
			if (!gate || ED_ISFREE(gate) || gate->v->solid != SOLID_NOT || !gate->xv->camera_transform)
				continue;
			checked = true;
			if (!AddPmovePhysent(w, player, gate, true))
			{
				o = nowners;
				break;
			}
		}
	if (checked)
		AddContactExitsToPmove(w, player);
}

/* Patch 1467: AddAllLinksToPmove for a tas_rollout_batch worker: the same edicts in the same order, each visit kept
 * in its own list instead of the shared stamp gridareasequence; no portals (a batch refuses maps with any). More
 * visits than the list holds leaves the candidate to the main thread. */
#define PMLOCAL_SEEN 1024
static void AddLinksToPmoveLocal (world_t *w, wedict_t *player, areagridlink_t *node, wedict_t **seen, int *nseen, const vec3_t mins, const vec3_t maxs)
{
	link_t		*l, *next;
	wedict_t	*check;
	int			pl, i, s, solid;
	pl = EDICT_TO_PROG(w->progs, player);
	for (l = node->l.next ; l != &node->l ; l = next)
	{
		next = l->next;
		check = ((areagridlink_t*)l)->ed;
		for (s = 0; s < *nseen && seen[s] != check; s++)
			;
		if (s < *nseen)
			continue;
		if (*nseen == PMLOCAL_SEEN)
		{
			pm_threadabort = true;
			return;
		}
		seen[(*nseen)++] = check;

		if (check->v->owner == pl)
			continue;		// player's own missile
		if (check == player)
			continue;
		solid = check->v->solid;
		if (
			(solid == SOLID_TRIGGER && check->v->skin < 0)
			|| solid == SOLID_BSP
			|| solid == SOLID_PORTAL
			|| solid == SOLID_BBOX
			|| solid == SOLID_SLIDEBOX
			|| solid == SOLID_LADDER
			|| solid == SOLID_PHYSICS_TRIMESH
			|| solid == SOLID_PHYSICS_BOX
			)
		{
			for (i=0 ; i<3 ; i++)
				if (check->v->absmin[i] > maxs[i]
				|| check->v->absmax[i] < mins[i])
					break;
			if (i != 3)
				continue;

			if (!AddEntityToPmove(w, player, check))
				break;
		}
	}
}
void AddAllLinksToPmoveLocal (world_t *w, wedict_t *player, const vec3_t mins, const vec3_t maxs)
{
	wedict_t *seen[PMLOCAL_SEEN];
	int nseen = 0;
	int ming[2], maxg[2], g[2];
	CALCAREAGRIDBOUNDS(w, mins, maxs);
	AddLinksToPmoveLocal(w, player, &w->jumboarea, seen, &nseen, mins, maxs);
	for (g[0] = ming[0]; g[0] < maxg[0]; g[0]++)
		for (g[1] = ming[1]; g[1] < maxg[1]; g[1]++)
			AddLinksToPmoveLocal(w, player, &w->gridareas[g[0] + g[1]*w->gridsize[0]], seen, &nseen, mins, maxs);
}
#else
/*
====================
AddLinksToPmove

====================
*/
void AddLinksToPmove (world_t *w, wedict_t *player, areanode_t *node)
{
	int Q1_HullPointContents (hull_t *hull, int num, vec3_t p);
	link_t		*l, *next;
	wedict_t		*check;
	int			pl;
	int			i;
	int			solid;

	pl = EDICT_TO_PROG(w->progs, player);

	// touch linked edicts
	for (l = node->edicts.next ; l != &node->edicts ; l = next)
	{
		next = l->next;
		check = (wedict_t*)EDICT_FROM_AREA(l);

		if (check->v->owner == pl)
			continue;		// player's own missile
		if (check == player)
			continue;
		solid = check->v->solid;
		if (
			(solid == SOLID_TRIGGER && check->v->skin < 0)
			|| solid == SOLID_BSP
			|| solid == SOLID_PORTAL
			|| solid == SOLID_BBOX
			|| solid == SOLID_SLIDEBOX
			|| solid == SOLID_LADDER
			//FTESurf Patch 229: Source props. Without these two the player's move
			//never even considers a prop_dynamic/prop_physics on the SERVER, while
			//the client predicts it solid -- see AddEntityToPmove for the whole story.
			|| solid == SOLID_PHYSICS_TRIMESH
			|| solid == SOLID_PHYSICS_BOX
			//|| (solid == SOLID_PHASEH2 && progstype == PROG_H2) //logically matches hexen2, but I hate it
			)
		{

			for (i=0 ; i<3 ; i++)
				if (check->v->absmin[i] > pmove_maxs[i]
				|| check->v->absmax[i] < pmove_mins[i])
					break;
			if (i != 3)
				continue;

			if (!AddEntityToPmove(w, player, check))
				break;
		}
	}

// recurse down both sides
	if (node->axis == -1)
		return;

	if (pmove_maxs[node->axis] > node->dist)
		AddLinksToPmove (w, player, node->children[0]);
	if (pmove_mins[node->axis] < node->dist)
		AddLinksToPmove (w, player, node->children[1]);
}

//ignores mins/maxs.
//portals are expected to be weird. player movement code is nasty.
void AddLinksToPmove_Force (world_t *w, wedict_t *player, areanode_t *node)
{
	link_t		*l, *next;
	wedict_t		*check;
	int			pl;
//	int			i;
	int			solid;

	pl = EDICT_TO_PROG(w->progs, player);

	// touch linked edicts
	for (l = node->edicts.next ; l != &node->edicts ; l = next)
	{
		next = l->next;
		check = (wedict_t*)EDICT_FROM_AREA(l);

		if (check->v->owner == pl)
			continue;		// player's own missile
		if (check == player)
			continue;
		solid = check->v->solid;
		if (
			(solid == SOLID_TRIGGER && check->v->skin < 0)
			|| solid == SOLID_BSP
			|| solid == SOLID_PORTAL
			|| solid == SOLID_BBOX
			|| solid == SOLID_SLIDEBOX
			|| solid == SOLID_LADDER
			//FTESurf Patch 229: Source props. Without these two the player's move
			//never even considers a prop_dynamic/prop_physics on the SERVER, while
			//the client predicts it solid -- see AddEntityToPmove for the whole story.
			|| solid == SOLID_PHYSICS_TRIMESH
			|| solid == SOLID_PHYSICS_BOX
			//|| (solid == SOLID_PHASEH2 && progstype == PROG_H2) //logically matches hexen2, but I hate it
			)
		{
			if (!AddEntityToPmove(w, player, check))
				break;
		}
	}

// recurse down both sides
	if (node->axis == -1)
		return;

	if (pmove_maxs[node->axis] > node->dist)
		AddLinksToPmove_Force (w, player, node->children[0]);
	if (pmove_mins[node->axis] < node->dist)
		AddLinksToPmove_Force (w, player, node->children[1]);
}
#endif

#else
/*
================
AddAllEntsToPmove

For debugging
================
*/
void AddAllEntsToPmove (wedict_t *player, world_t *w)
{
	int			e;
	wedict_t		*check;
	int			i;
	int			pl;

	pl = EDICT_TO_PROG(w->progs, player);
	for (e=1 ; e<w->num_edicts ; e++)
	{
		check = EDICT_NUM(w->progs, e);
		if (ED_ISFREE(check))
			continue;
		if (check->v->owner == pl)
			continue;
		if (check->v->solid == SOLID_BSP
			|| check->v->solid == SOLID_BBOX
			|| check->v->solid == SOLID_SLIDEBOX)
		{
			if (check == player)
				continue;

			for (i=0 ; i<3 ; i++)
				if (check->v->absmin[i] > pmove_maxs[i]
				|| check->v->absmax[i] < pmove_mins[i])
					break;
			if (i != 3)
				continue;

			if (!AddEntityToPmove(player, check))
				break;
		}
	}
}
#endif

int SV_PMTypeForClient (client_t *cl, edict_t *ent)
{
#ifdef SERVER_DEMO_PLAYBACK
	if (sv.demostatevalid)
	{	//force noclip... This does create problems for closing demos.
		if (cl->zquake_extensions & Z_EXT_PM_TYPE_NEW)
			return PM_SPECTATOR;
		return PM_OLD_SPECTATOR;
	}
#endif

#ifdef HAVE_LEGACY
	if (sv_brokenmovetypes.value)	//this is to mimic standard qw servers, which don't support movetypes other than MOVETYPE_FLY.
	{								//it prevents bugs from being visible in unsuspecting mods.
		if (cl && cl->spectator)
		{
			if ((cl->zquake_extensions & Z_EXT_PM_TYPE_NEW) || (cl->fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS))
				return PM_SPECTATOR;
			return PM_OLD_SPECTATOR;
		}

		if (ent->v->health <= 0)
			return PM_DEAD;
		return PM_NORMAL;
	}
#endif

	if (sv_nqplayerphysics.ival && sv_nqplayerphysics.ival != 2)
		return PM_NONE;	//let the client know that its prediction is fucked. should make it just lerp.

	switch((int)ent->v->movetype)
	{
	case MOVETYPE_NOCLIP:
		/*older/vanilla clients have a b0rked spectator mode that we don't want to break*/
		if (cl)
			if ((cl->zquake_extensions & Z_EXT_PM_TYPE_NEW) || (cl->fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS))
				return PM_SPECTATOR;
		return PM_OLD_SPECTATOR;

	case MOVETYPE_WALLWALK:
		return PM_WALLWALK;
	
	case MOVETYPE_6DOF:
		return PM_6DOF;

	case MOVETYPE_FLY_WORLDONLY:
	case MOVETYPE_FLY:
		return PM_FLY;

	case MOVETYPE_NONE:
		return PM_NONE;

#ifndef HAVE_LEGACY
	case MOVETYPE_TOSS:
	case MOVETYPE_BOUNCE:
		return PM_DEAD;
#endif

	case MOVETYPE_WALK:
	default:
#ifdef HAVE_LEGACY
		if (cl && ent->v->health <= 0)
			return PM_DEAD;
#endif
		return PM_NORMAL;
	}
}


/*
===========
SV_PreRunCmd
===========
Done before running a player command.  Clears the touch array
*/
qbyte *playertouch;
size_t playertouchmax;

/* Apply the actual QW per-client overrides to an already prepared base.
 * Shared with pre-input capture so no later mover state is copied backward. */
/*FTESurf Patch 1383: a player's own noclip speed.  Userinfo "ncspeed" (0.25..16, csprogs' Shift+wheel)
  is that player's speed on the moves that fly by it -- noclip, a spectator -- and only those: the pin
  records movevars, and TAS project identity compares the pin (review 2), so a walking move keeps the
  shared value.  Released clients predict from serverinfo pm_noclipspeed, which only noclip prediction
  reads, so this client alone is told its own value whatever it is doing, and again whenever the engine's
  serverinfo sync sent it the shared one (ncspeed_spawn -1, sv_send.c) or a map's serverdata did.
  %.9g so the client's atof gets the server's float exactly.*/
static void SV_ClientNoclipSpeed(client_t *client)
{
	const char *s = InfoBuf_ValueForKey(&client->userinfo, "ncspeed");
	//FTESurf Patch 2301: this player's smooth-noclip weight (cl_noclipsmooth_time), on every move: it only acts
	//on a smooth noclip command, and each client sets it fresh (movevars is shared between clients).
	movevars.noclipsmoothtau = PM_NoclipSmoothTau(InfoBuf_ValueForKey(&client->userinfo, "ncsmooth"));
	float v = *s ? atof(s) : 0;
	float shared = movevars.noclipspeed;
	float want = shared;
	float told;
	char val[32];
	sizebuf_t *buf;

	if (v >= 0.25 && v <= 16)	//NaN fails it
	{
		int pmt = client->edict ? SV_PMTypeForClient(client, client->edict) : PM_NORMAL;
		want = v;
		//review 3: the mover's own set, not the movetype
		if (pmt == PM_SPECTATOR || pmt == PM_OLD_SPECTATOR || pmt == PM_FLY || pmt == PM_6DOF)
			movevars.noclipspeed = v;
	}
	if (client->ncspeed_spawn != svs.spawncount || client->ncspeed_global != shared)
	{
		client->ncspeed_spawn = svs.spawncount;
		client->ncspeed_global = shared;
		client->ncspeed_told = 0;
	}
	told = client->ncspeed_told ? client->ncspeed_told : shared;
	if (want == told || !ISQWCLIENT(client) || client->num_backbuf
		|| client->netchan.message.cursize >= MAX_BACKBUFLEN/2)
		return;	//a backed-up reliable stream: a later move
	Q_snprintfz(val, sizeof(val), "%.9g", want);
	buf = ClientReliable_StartWrite(client, 2+strlen("pm_noclipspeed")+1+strlen(val)+1);
	MSG_WriteByte(buf, svc_serverinfo);
	MSG_WriteString(buf, "pm_noclipspeed");
	MSG_WriteString(buf, val);
	ClientReliable_FinishWrite(client);
	client->ncspeed_told = (want == shared) ? 0 : want;
}

void SV_SetQWClientMoveVars(client_t *client)
{
	//FTESurf Patch 977: these six were latched at spawn (SV_SetMoveVars), so one
	//set under sv_cheats 1 read back but never moved anyone; gravity always followed.
	//The lock keeps them canonical otherwise, and the pin still snapshots movevars.
	movevars.stopspeed = sv_stopspeed.value;
	movevars.accelerate = sv_accelerate.value;
	movevars.airaccelerate = sv_airaccelerate.value;
	movevars.wateraccelerate = sv_wateraccelerate.value;
	movevars.friction = sv_friction.value;
	movevars.waterfriction = sv_waterfriction.value;
	movevars.entgravity = client->entgravity/movevars.gravity;
	movevars.maxspeed = client->maxspeed;
	movevars.bunnyspeedcap = pm_bunnyspeedcap.value;
	movevars.ktjump = pm_ktjump.value;
	movevars.slidefix = (pm_slidefix.value != 0);
	movevars.airstep = (pm_airstep.value != 0);
	movevars.pground = (pm_pground.value != 0);
	movevars.stepdown = (pm_stepdown.value != 0);
	movevars.walljump = (pm_walljump.value);
	movevars.slidyslopes = (pm_slidyslopes.value!=0);
	movevars.bunnyfriction = (pm_bunnyfriction.value!=0);
	movevars.autobunny = (pm_autobunny.value!=0);
	movevars.watersinkspeed = *pm_watersinkspeed.string?pm_watersinkspeed.value:60;
	movevars.flyfriction = *pm_flyfriction.string?pm_flyfriction.value:4;
	movevars.edgefriction = *pm_edgefriction.string?pm_edgefriction.value:2;
	movevars.coordtype = client->netchan.netprim.coordtype;
	movevars.flags = MOVEFLAG_VALID|MOVEFLAG_NOGRAVITYONGROUND|(*pm_edgefriction.string?0:MOVEFLAG_QWEDGEBOX);
	SV_SetSourceMoveVars();
	SV_ClientNoclipSpeed(client);	//FTESurf Patch 1383
}

void SV_PreRunCmd(void)
{
	size_t max = (sv.world.num_edicts+512+7)&~7;
	if (host_client)
		host_client->cs16_postran = false;
	if (max > playertouchmax)
	{
		playertouchmax = max;
		BZ_Free(playertouch);
		playertouch = BZ_Malloc((playertouchmax>>3)+1);
	}
	memset(playertouch, 0, playertouchmax>>3);
}
void SV_RunCmdCleanup(void)
{
	BZ_Free(playertouch);
	playertouch = NULL;
	playertouchmax = 0;
}

void Sh_CalcPointLight(vec3_t point, vec3_t light);

/*
===========
SV_RunCmd
===========
*/
// FTESurf Patch 675: scoped provenance, not operation admission or an ACK.
// Kind 1 is decoded QW input; kind 2 is FTE timestamp-derived execution.
// Synthetic loss fill and legacy/server-tick callers use kind 0.
static void SV_PublishCmdContext(const usercmd_t *ucmd, int kind, float totalmsec, float offsetmsec)
{
	globalptrs_t *g = pr_global_ptrs;
	qboolean complete = g->input_cmd_kind && g->input_cmd_sequence_lo && g->input_cmd_sequence_hi &&
		g->input_cmd_msec && g->input_cmd_piece_msec && g->input_cmd_offset_msec;
	if (!complete || (kind != 1 && kind != 2) || !ucmd ||
		!isfinite(totalmsec) || !isfinite(offsetmsec) || !isfinite(ucmd->msec) ||
		totalmsec < 0 || totalmsec > 500 || offsetmsec < 0 || ucmd->msec < 0 ||
		offsetmsec + ucmd->msec > totalmsec)
		kind = 0;
	if (g->input_cmd_kind) *g->input_cmd_kind = kind;
	if (g->input_cmd_sequence_lo) *g->input_cmd_sequence_lo = kind ? (ucmd->sequence & 0xffffu) : 0;
	if (g->input_cmd_sequence_hi) *g->input_cmd_sequence_hi = kind ? (ucmd->sequence >> 16) : 0;
	if (g->input_cmd_msec) *g->input_cmd_msec = kind ? totalmsec : 0;
	if (g->input_cmd_piece_msec) *g->input_cmd_piece_msec = kind ? ucmd->msec : 0;
	if (g->input_cmd_offset_msec) *g->input_cmd_offset_msec = kind ? offsetmsec : 0;
}

#include "sv_bankgravity.inc"
#include "sv_tas_rewind.inc"
#include "sv_pm_snapshot.inc" /* P1827: ordinary save snapshots, not TAS gates */
#include "sv_tas_plan.inc"
#include "sv_tas_rollout.inc"

static void SV_TASInvalidate(client_t *cl)
{
	static const char *const names[] = {"run_tas_ready", "run_tas_paused", "run_tas_pending"};
	static const int fields[] = {TAS_READY, TAS_PAUSED, TAS_PENDING};
	unsigned int i;
	eval_t *f;
	if (svs.gametype != GT_PROGS || !svprogfuncs || !cl->edict || sv.state != ss_active)
		return;
	SV_TASInputCancel(cl->edict); // P1065: no tape can outlive legacy/protocol invalidation
	for (i = 0; i < countof(fields); ++i)
	{
		f = svprogfuncs->GetEdictFieldValue(svprogfuncs, cl->edict, names[i], ev_float, &evalc_tas[fields[i]]);
		if (f) f->_float = 0;
	}
}

// P1055: raw command debit precedes this gate. Blocked input never enters
// per-command PreThink or the mover; neither carry nor movement state is consumed.
static enum sv_tas_action SV_TASCommandPlan(usercmd_t *cmd, int kind, eval_t **f)
{
	static const char *const names[TAS_FIELDS] = {"run_tas_paused", "run_tas_used",
		"run_tas_pending", "run_tas_done", "run_tas_ready", "run_tas_fault",
		"run_tas_cmdkey", "rec_gh_on", "run_ms_phase", "run_pmhold",
		"rec_sl_hold", "rec_wt_hold", "run_t_viewowner"};
	uint32_t previous = 0;
	int i, valid, fresh, supported, bodyfree, clockchanged = 0;
	eval_t *rewindpin;
	enum sv_tas_action action;

	if (svs.gametype != GT_PROGS || !svprogfuncs)
		return SV_TAS_NORMAL;
	for (i = 0; i < TAS_FIELDS; ++i)
	{
		f[i] = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, names[i],
			i == TAS_KEY ? ev_vector : ev_float, &evalc_tas[i]);
		if (!f[i])
		{
			if (SV_TASTapeGuard(host_client, sv_player, 0, 0, 0) < 0) return SV_TAS_BLOCK;
			return SV_TAS_NORMAL; // old QC/mods: no protocol, no behavior change
		}
	}
	supported = !sv_nqplayerphysics.ival &&
		!PR_FindFunction(svprogfuncs, "SV_RunClientCommand", PR_ANY) &&
		host_client->protocol == SCP_QUAKEWORLD &&
		!(host_client->fteprotocolextensions2 & PEXT2_VRINPUTS) &&
		SV_TASClockForClient(host_client,&clockchanged);
	if (clockchanged && f[TAS_USED]->_float > 0)
	{
		f[TAS_PENDING]->_float = 0;
		f[TAS_FAULT]->_float = 1;
	}
	valid = f[TAS_KEY]->_vector[2] == 1 &&
		isfinite(f[TAS_KEY]->_vector[0]) && isfinite(f[TAS_KEY]->_vector[1]) &&
		f[TAS_KEY]->_vector[0] >= 0 && f[TAS_KEY]->_vector[0] <= 65535 &&
		f[TAS_KEY]->_vector[1] >= 0 && f[TAS_KEY]->_vector[1] <= 65535 &&
		floorf(f[TAS_KEY]->_vector[0]) == f[TAS_KEY]->_vector[0] &&
		floorf(f[TAS_KEY]->_vector[1]) == f[TAS_KEY]->_vector[1];
	if (valid)
		previous = (uint32_t)f[TAS_KEY]->_vector[0] | ((uint32_t)f[TAS_KEY]->_vector[1] << 16);
	else if (f[TAS_KEY]->_vector[2] != 0)
		supported = false;
	f[TAS_READY]->_float = supported;
	fresh = SV_TASFresh(cmd->sequence, previous, valid);
	bodyfree = sv_player->v->movetype == MOVETYPE_WALK && sv_player->v->health > 0 &&
		!f[TAS_HOLD]->_float && !f[TAS_SAVEHOLD]->_float && !f[TAS_WATCHHOLD]->_float &&
		!f[TAS_VIEWOWNER]->_float && !f[TAS_GHOST]->_float && !f[TAS_RESUME]->_float;
	if (SV_TASTapeGuard(host_client, sv_player, supported, bodyfree,
		kind == 1 && fresh && cmd->impulse) < 0) return SV_TAS_BLOCK;
	action = SV_TASPlan(f[TAS_PAUSED]->_float != 0, f[TAS_USED]->_float > 0,
		supported, bodyfree, kind == 1, fresh, cmd->impulse,
		f[TAS_PENDING]->_float, f[TAS_DONE]->_float);
	// P1061: our own rewind pin is a paused body, not an unrelated takeover.
	// It consumes no move budget; transactional impulses must still escape.
	if (action == SV_TAS_CANCEL)
	{
		rewindpin = SV_TASRewindField(sv_player, "run_tas_rwpin", ev_float);
		if (rewindpin)
		if (SV_TASRewindHold(f[TAS_PAUSED]->_float != 0, f[TAS_USED]->_float > 0,
			rewindpin->_float == 1 && sv_player->v->movetype == MOVETYPE_NONE &&
			!f[TAS_SAVEHOLD]->_float && !f[TAS_VIEWOWNER]->_float &&
			!f[TAS_GHOST]->_float && !f[TAS_RESUME]->_float,
			sv_player->v->health > 0, f[TAS_WATCHHOLD]->_float != 0, cmd->impulse))
			action = SV_TAS_BLOCK;
	}
	if (kind == 1 && fresh)
	{
		f[TAS_KEY]->_vector[0] = cmd->sequence & 0xffffu;
		f[TAS_KEY]->_vector[1] = cmd->sequence >> 16;
		f[TAS_KEY]->_vector[2] = 1;
	}
	if (action == SV_TAS_CANCEL)
		f[TAS_PAUSED]->_float = f[TAS_PENDING]->_float = 0;
	return action;
}

//FTESurf Patch 893: later = a later part of a usercmd split per tick (a parameter, so nothing outlives it)
// Source zero commands and AG sub-tick commands may not categorize. Resolve
// this body's support identity against its rebuilt list, never a prior index.
static void SV_SeedPlayerGround(unsigned int groundentity)
{
	int i;
	pmove.groundent = -1;
	for (i = 0; i < pmove.numphysent; i++)
		if (pmove.physents[i].info == groundentity)
		{
			pmove.groundent = i;
			return;
		}
	// Unknown support must not turn into a different nearby brush or an OOB read.
	pmove.onground = false;
}

static void SV_RunCmdPart (usercmd_t *ucmd, qboolean recurse, int kind, float totalmsec, float offsetmsec, qboolean later)
{
	edict_t		*ent;
	int			i, n;
	int			oldmsec, firstmsec;
	qboolean jumpable;
	qboolean held = false;	//FTESurf Patch 380
	qboolean tas_step = false, tas_replay = false, tas_planned = false;
	qboolean cs16_move = false;
	eval_t *cs16_post = NULL;
	usercmd_t tas_cmd;
	sv_tas_input_t tas_input;
	eval_t *tas[TAS_FIELDS];
	enum sv_tas_action tas_action;
	vec3_t new_vel;
	vec3_t old_vel;

	// To prevent a infinite loop
	if (!recurse)
	{
#ifdef NEWSPEEDCHEATPROT
		if (ucmd->msec && host_client->msecs > 500)
		{	//FTESurf P2315: the clipped time is real time the client has not yet claimed (an arrival gap: its commands
			//are still coming). Without a pool the reserve stayed 500 - gap for good (the client claims real time, so the
			//bank never refills) and later jitter dropped commands. Bounded: bank + pool <= 1000 ms at every payment; the
			//pool also fills from ordinary late arrivals, so a client has up to ~1 s of reserve, not 0.5 s. Not after
			//forced anti-hover steps (hoverms, cleared below only by a command that spends time): those already spent the
			//gap, so its late commands get no pool and run exactly as before (a long hold is never simulated twice).
			if (host_client->hoverms)
				host_client->msecs_spare = 0;
			else
			{
				host_client->msecs_spare += host_client->msecs - 500;
				if (host_client->msecs_spare > 500)
					host_client->msecs_spare = 500;
			}
			host_client->msecs = 500;
		}
		if (host_client->hoverms && ucmd->msec)	//FTESurf P2315: an msec 0 command must not clear it before the clip sees it
		{
			if (sv_showpredloss.ival)
				Con_Printf("%s: forcing %g msecs (anti-hover)\n", host_client->name, cmd.msec);
			host_client->hoverms = 0;
		}
		if (ucmd->msec > host_client->msecs && host_client->msecs_spare > 0 &&
			((ucmd->msec > 10) ? ucmd->msec - 1 : ucmd->msec) <= host_client->msecs + host_client->msecs_spare)
		{	//FTESurf P2315: the pool pays first, only for a command the truncation below will then accept
			float take = ucmd->msec - host_client->msecs;
			if (take > host_client->msecs_spare)
				take = host_client->msecs_spare;
			host_client->msecs += take;
			host_client->msecs_spare -= take;
		}
		if (ucmd->msec > host_client->msecs)
		{	//they're over their timeslice allocation
			//if they're not taking the piss then be prepared to truncate the frame. this should hide clockskew without allowing full-on speedcheats.
			if (ucmd->msec > 10)
				ucmd->msec -= 1;
			if (ucmd->msec > host_client->msecs)
			{
				if (sv_showpredloss.ival)
					Con_Printf("%s: ignoring %g msecs (anti speed cheat)\n", host_client->name, ucmd->msec);
				return;
			}
			ucmd->msec = host_client->msecs;
		}
		host_client->msecs -= ucmd->msec;
#else
		// DMW copied this KK hack copied from QuakeForge anti-cheat
		// (also extra inside parm on all SV_RunCmds that follow)

		//FIXME: update protocol to use server's timestamps instead of msecs over the wire, obsoleting speed cheat checks (by allowing the server to clamp sanely).

		if (!host_client->last_check)
		{
			host_client->msecs = 0;
			host_client->last_check = realtime;
		}
		host_client->msecs += ucmd->msec;

		if ((tmp_time = realtime - host_client->last_check) >= sv_cheatspeedchecktime.value)
		{
			extern int	isPlugin;
			double  tmp_time;
			tmp_time = tmp_time * 1000.0 * sv_cheatpc.value/100.0;
			if (host_client->msecs > tmp_time &&
				isPlugin < 2)	//qc-debugging can result in WEIRD timings, so don't warn about weird timings if we're likely to get blocked out for long periods
			{
				host_client->msec_cheating++;
				SV_BroadcastTPrintf(PRINT_HIGH,
						"Speed cheat possibility, analyzing:\n  %d>%.1f %d for: %s\n",
							host_client->msecs, tmp_time,
							host_client->msec_cheating, host_client->name);

				if (host_client->msec_cheating >= 2)
				{
					char adr[MAX_ADR_SIZE];
					SV_BroadcastTPrintf(PRINT_HIGH,
							"%s was kicked for speedcheating (%s)\n",
								host_client->name, NET_AdrToString(adr, sizeof(adr), &host_client->netchan.remote_address));
					host_client->drop = true;	//drop later
				}
			}

			host_client->msecs = 0;
			host_client->last_check = realtime;
		}
		// end KK hack copied from QuakeForge anti-cheat
		//it's amazing how code get's copied around...
#endif
	}

	if (ucmd->fineyaw && SV_TASWholeSteps(sv_player))
	{	//Patch 3088
		tas_cmd = *ucmd;
		tas_cmd.fineyaw = 0;
		ucmd = &tas_cmd;
	}
	tas_action = SV_TASCommandPlan(ucmd, kind, tas);
	if (tas_action == SV_TAS_BLOCK)
	{
		eval_t *laterg = PR_FindGlobal(svprogfuncs, "input_cmd_later", 0, NULL);
		SV_PublishCmdContext(NULL, 0, 0, 0);
		if (laterg) laterg->_float = 0;
		return;
	}
	if (tas_action == SV_TAS_STEP)
	{
		tas_cmd = *ucmd;
		tas_cmd.msec = SV_TASTickMsec(SV_TASCurrentTick()); // one admitted tick, preserving carry
		tas_replay = SV_TASTapeOverlay(host_client, sv_player, &tas_cmd);
		if (!tas_replay && SV_TASPlanActive(host_client))
		{
			SV_ClientGravityRefresh(host_client);	//P1211: as the mover below
			SV_SetQWClientMoveVars(host_client);
			tas_planned = SV_TASPlanOverlay(host_client, sv_player, &tas_cmd);
		}
		SV_TASInputCapture(&tas_cmd, &tas_input); // supplied input, before mover limits
		ucmd = &tas_cmd;
		tas_step = true;
		// An effective TAS command is NOT the decoded command's duration/provenance.
		kind = 0;
		totalmsec = offsetmsec = 0;
		later = false;
	}
	if (!tas_step) SV_TASInputInvalidate(host_client);
	if (SV_RunFullQCMovement(host_client, ucmd))
	{
		SV_HeldSourceBoundary(host_client, HELD_EFFECT);
		return;
	}


	// Budget enforcement can shorten input. Do not advertise the original boundary then.
	if (!recurse && ucmd->msec != totalmsec)
		kind = 0;
	cmd = *ucmd;

	//FTESurf Patch 893: one Source tick per part.  A command of several ticks ran QC once, so a
	//trigger (a thin limit, a fail plate) entered and left between its first and last tick was never
	//touched; Source runs one usercmd a tick.  A command the mover will run as n >= 2 ticks (counted
	//with the carry, tick and epsilon of the movement's loop) runs as n parts of exactly one tick: the first
	//completes the carried tick (+0.01 ms, so rounding cannot leave it short), the middle ones are a
	//tick, the last takes the rest -- never a part of no tick or of two.  Only for progs that declare
	//input_cmd_later: it is set on a later part, and the recorder marks that row (fl 8) so the angle
	//check does not join it; older progs keep one part a command.  The parts keep the command's
	//context, and only the first keeps the impulse, as the halving below does.  A later part is one
	//tick already: it is not split again (a held part runs no tick, so its carry stays and it would
	//count two) nor halved.  sv_tickparts is a locked movevar (sv_phys.c), so it holds for a run.
	if (!tas_step && sv_tickparts.ival > 0 && svprogfuncs && !later)
	{
		extern cvar_t pm_physicsmode;
		float tick = movevars.ticrate < 0.001f ? 0.015f : movevars.ticrate;
		float gs = sv.gamespeed > 0 ? sv.gamespeed : 1;
		float carry = host_client->pmsrc.msec_carry;
		int n = (int)((carry + ucmd->msec * 0.001f * gs + 1e-5f) / tick);	//PMP_TICK_SLACK, pm_player.c
		if (pm_physicsmode.ival == PHYSMODE_SOURCE && n >= 2 && carry >= 0 && carry < tick	//a carry past a changed tick: not split
			&& PR_FindGlobal(svprogfuncs, "input_cmd_later", 0, NULL))
		{
			usercmd_t part = *ucmd;
			float tickms = tick * 1000 / gs;
			float off = offsetmsec, left = ucmd->msec;
			int k;
			for (k = 0; k < n - 1; k++)
			{
				usercmd_t one = part;
				one.msec = k ? tickms : ((tick - carry) * 1000 / gs + 0.01f);
				if (one.msec > left)
					one.msec = left;
				SV_RunCmdPart (&one, true, kind, totalmsec, off, k > 0);
				part.impulse = 0;
				off += one.msec;
				left -= one.msec;
			}
			part.msec = left;
			SV_RunCmdPart (&part, true, kind, totalmsec, off, true);
			return;
		}
	}

	// The Source CS16 lobby times zone crossings at the native step, not the packet.
	// Keep the AG mover's whole-command budget and sub-tick remainder policy.
	if (!tas_step && !host_client->spectator && movevars.physicsmode == PHYSMODE_AG &&
		movevars.ticrate == 0.01f && sv.gamespeed == 1 && svprogfuncs &&
		*InfoBuf_ValueForKey(&svs.info, "*lobby_cs16_source"))
		cs16_post = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_cs16_nativepost", ev_float, &evalc_cs16_nativepost);
	if (cs16_post && !later && PR_FindGlobal(svprogfuncs, "input_cmd_later", 0, NULL))
	{
		float parts[8];
		int n = PMAg_CS16CommandParts(host_client->pmsrc.msec_carry, ucmd->msec, parts);
		if (n >= 2)
		{
			usercmd_t part = *ucmd;
			float off = offsetmsec;
			int k;
			for (k = 0; k < n; ++k)
			{
				part.msec = parts[k];
				SV_RunCmdPart(&part, true, kind, totalmsec, off, k > 0);
				part.impulse = 0;
				off += parts[k];
			}
			return;
		}
	}

	// AG owns the whole-command eight-step budget; generic recursive halves
	// would multiply it and make prediction/server discard different time.
	if (cmd.msec > 50 && !later && movevars.physicsmode != PHYSMODE_AG)
	{
		oldmsec = ucmd->msec;
		// Preserve the existing integer split policy; P672 client splits differ.
		firstmsec = oldmsec/2;
		cmd.msec = firstmsec;
		SV_RunCmdPart (&cmd, true, kind, totalmsec, offsetmsec, later);
		// Keep the branch budget locally: recursive calls overwrite shared cmd.
		cmd.msec = oldmsec - firstmsec;
		cmd.impulse = 0;
		SV_RunCmdPart (&cmd, true, kind, totalmsec, offsetmsec + firstmsec, later);
		return;
	}

	/* Count the real post-budget, final split piece before input installation. */
	SV_HeldSourceBoundary(host_client, HELD_PIECE_BEGIN);
	VALGRIND_MAKE_MEM_UNDEFINED(&pmove, sizeof(pmove));

	host_frametime = ucmd->msec * 0.001;
	host_frametime *= sv.gamespeed;
	if (host_frametime > 0.1)
		host_frametime = 0.1;

#ifdef SERVER_DEMO_PLAYBACK
	if (sv.demostatevalid)
	{	//spectators watching MVDs do not affect the running progs.
		player_mins[0] = -16;
		player_mins[1] = -16;
		player_mins[2] = -24;

		player_maxs[0] = 16;
		player_maxs[1] = 16;
		player_maxs[2] = 32;

		pmove.angles[0] = SHORT2ANGLE(ucmd->angles[0]);
		pmove.angles[1] = SHORT2ANGLE(ucmd->angles[1]);
		pmove.angles[2] = SHORT2ANGLE(ucmd->angles[2]);

		VectorCopy (host_client->specorigin, pmove.origin);
		VectorCopy (host_client->specvelocity, pmove.velocity);
		VectorClear (pmove.basevelocity);	//FTESurf Patch 240: pmove is one global -- a spectator must not inherit a player's carrier velocity

		if (host_client->zquake_extensions & Z_EXT_PM_TYPE_NEW)
			pmove.pm_type = PM_SPECTATOR;
		else
			pmove.pm_type = PM_OLD_SPECTATOR;
		pmove.jump_held = host_client->jump_held;
		pmove.jump_msec = 0;
		pmove.waterjumptime = 0;
		pmove.numphysent = 1;
		pmove.physents[0].model = sv.world.worldmodel;
		pmove.cmd = *ucmd;
		pmove.hullnum = SV_HullNumForPlayer(0, player_mins, player_maxs);
		pmove.capsule = (sv_player->xv->geomtype == GEOMTYPE_CAPSULE);

		movevars.entgravity = 0;
		movevars.maxspeed = 0;
		movevars.bunnyspeedcap = pm_bunnyspeedcap.value;
		movevars.ktjump = pm_ktjump.value;
		movevars.slidefix = (pm_slidefix.value != 0);
		movevars.airstep = (pm_airstep.value != 0);
		movevars.pground = (pm_pground.value != 0);
		movevars.stepdown = (pm_stepdown.value != 0);
		movevars.walljump = (pm_walljump.value);
		movevars.slidyslopes = (pm_slidyslopes.value!=0);
		movevars.autobunny = (pm_autobunny.value!=0);
		movevars.watersinkspeed = *pm_watersinkspeed.string?pm_watersinkspeed.value:60;
		movevars.flyfriction = *pm_flyfriction.string?pm_flyfriction.value:4;
		movevars.edgefriction = *pm_edgefriction.string?pm_edgefriction.value:2;
		movevars.coordtype = host_client->netchan.netprim.coordtype;
		movevars.flags				= MOVEFLAG_VALID|MOVEFLAG_NOGRAVITYONGROUND|(*pm_edgefriction.string?0:MOVEFLAG_QWEDGEBOX);

		for (i=0 ; i<3 ; i++)
		{
			pmove_mins[i] = pmove.origin[i] - 256;
			pmove_maxs[i] = pmove.origin[i] + 256;
		}
		pmove.momlimit = pmove.momslide = 0;	pmove.momcool = 0;	//FTESurf Patch 882: no trigger state here

		PM_PlayerMove (sv.gamespeed);

		VectorCopy (pmove.origin, host_client->specorigin);
		VectorCopy (pmove.velocity, host_client->specvelocity);

		return;
	}
#endif

#ifdef SVCHAT
	if (SV_ChatMove(ucmd->impulse))
	{
		ucmd->buttons = 0;
		ucmd->impulse = 0;
		ucmd->forwardmove = ucmd->sidemove = ucmd->upmove = 0;
	}
#endif

	if (!sv_player->v->fixangle)
	{
		sv_player->v->v_angle[0] = SHORT2ANGLE(ucmd->angles[0]);
		sv_player->v->v_angle[1] = SHORT2ANGLE(ucmd->angles[1]);
		sv_player->v->v_angle[2] = SHORT2ANGLE(ucmd->angles[2]);
	}

#ifdef HEXEN2
	if (progstype == PROG_H2)
	{
		//fixme: should probably support rtlights, but this is a server, so urgh.
		if (sv.world.worldmodel && sv.world.worldmodel->funcs.LightPointValues)
		{
			vec3_t diffuse, ambient, dir;
			float lev = 0;
#if defined(RTLIGHTS) && !defined(SERVERONLY)
			Sh_CalcPointLight(sv_player->v->origin, ambient);
			lev += VectorLength(ambient);

			if (!r_shadow_realtime_world.ival || r_shadow_realtime_world_lightmaps.value)
#endif
			{
				sv.world.worldmodel->funcs.LightPointValues(sv.world.worldmodel, sv_player->v->origin, ambient, diffuse, dir);
				lev += (VectorLength(ambient) + VectorLength(diffuse)/2.0)/256;
			}
			sv_player->xv->light_level = lev * 255;
		}
		else	
			sv_player->xv->light_level = 128;	//don't know, some dummy value.
	}
#endif

	SV_SetEntityButtons(sv_player, ucmd->buttons);
	if (ucmd->impulse && SV_FilterImpulse(ucmd->impulse, host_client->trustlevel))
		sv_player->v->impulse = ucmd->impulse;

	if (host_client->penalties & BAN_CUFF)
	{
		sv_player->v->impulse = 0;
		sv_player->v->button0 = 0;
	}

	if (host_client->state && host_client->protocol != SCP_BAD)
	{
		sv_player->xv->movement[0] = ucmd->forwardmove;
		sv_player->xv->movement[1] = ucmd->sidemove;
		sv_player->xv->movement[2] = ucmd->upmove;
	}

	// Smooth flight carries the last velocity, unlike classic noclip. A
	// server-only clamp here would make prediction disagree above sv_maxvelocity.
	if (!SV_PlayerPhysicsQC && ISQWCLIENT(host_client) && sv_player->v->movetype == MOVETYPE_NOCLIP &&
		movevars.noclipsmooth && (ucmd->buttons & BUTTON_NOCLIP_SMOOTH) &&
		(movevars.physicsmode == PHYSMODE_SOURCE || movevars.physicsmode == PHYSMODE_AG))
		WPhys_CheckNoclipVelocity(&sv.world, (wedict_t*)sv_player);
	else
		WPhys_CheckVelocity(&sv.world, (wedict_t*)sv_player);

//
// angles
// show 1/3 the pitch angle and all the roll angle
	if (sv_player->v->health > 0 && sv_player->v->movetype)
	{
		if (sv_player->v->movetype == MOVETYPE_6DOF)
		{
			sv_player->v->angles[PITCH] = r_meshpitch.value * sv_player->v->v_angle[PITCH];
			sv_player->v->angles[YAW] = sv_player->v->v_angle[YAW];
			sv_player->v->angles[ROLL] = sv_player->v->v_angle[ROLL];
		}
		else
		{
			if (!sv_player->v->fixangle)
			{
				sv_player->v->angles[PITCH] = r_meshpitch.value * sv_player->v->v_angle[PITCH]/3;
				sv_player->v->angles[YAW] = sv_player->v->v_angle[YAW];
			}
			sv_player->v->angles[ROLL] =
				V_CalcRoll (sv_player->v->angles, sv_player->v->velocity)*4;
		}
	}

	if (SV_PlayerPhysicsQC && !host_client->spectator)
	{	//player movement tweaks that fuck over player prediction.
		pr_global_struct->frametime = host_frametime;
		pr_global_struct->time = sv.time;
		WPhys_RunEntity(&sv.world, (wedict_t*)sv_player);
		return;
	}


	for (i = 0; i < 3; i++)
	{
		if (sv_player->xv->punchangle[i] < 0)
		{
			sv_player->xv->punchangle[i] += 10 * host_frametime;
			if (sv_player->xv->punchangle[i] > 0)
				sv_player->xv->punchangle[i] = 0;
		}
		if (sv_player->xv->punchangle[i] > 0)
		{
			sv_player->xv->punchangle[i] -= 10 * host_frametime;
			if (sv_player->xv->punchangle[i] < 0)
				sv_player->xv->punchangle[i] = 0;
		}
	}

	if (!host_client->spectator)
	{
		vec_t oldvz;
		pr_global_struct->frametime = host_frametime;

		pr_global_struct->time = sv.time;
		pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, sv_player);

		oldvz = sv_player->v->velocity[2];
		if (progstype != PROG_QW)
		{
			jumpable = ((int)sv_player->v->flags & FL_JUMPRELEASED) && ((int)sv_player->v->flags & FL_ONGROUND);

			pmove.waterjumptime = sv_player->v->teleport_time;
			if (pmove.waterjumptime > sv.time)
				sv_player->v->flags = (int)sv_player->v->flags | FL_WATERJUMP;
		}
		else
			jumpable = false;

#ifdef VM_Q1
		if (svs.gametype == GT_Q1QVM)
			Q1QVM_PlayerPreThink();
		else
#endif
			if (pr_global_ptrs->PlayerPreThink)
			{
				eval_t *laterg = PR_FindGlobal(svprogfuncs, "input_cmd_later", 0, NULL);	//FTESurf Patch 893
				SV_PublishCmdContext(&cmd, kind, totalmsec, offsetmsec);
				if (laterg)
					laterg->_float = later;
				SV_HeldSourceBoundary(host_client, HELD_PRE_ENTER);
				PR_ExecuteProgram (svprogfuncs, *pr_global_ptrs->PlayerPreThink);
				SV_HeldSourceBoundary(host_client, HELD_PRE_EXIT);
				SV_PublishCmdContext(NULL, 0, 0, 0);
				if (laterg)
					laterg->_float = 0;
			}

		if (progstype != PROG_QW)
		{
			if (sv_player->v->velocity[2] == 225 && sv_player->v->teleport_time > sv.time)
			{
				sv_player->v->velocity[2] = oldvz;
		//		Con_Printf("Waterjump detected\n");
			}
			sv_player->v->flags = (int)sv_player->v->flags & ~FL_WATERJUMP;
			sv_player->v->teleport_time = pmove.waterjumptime;
			if (jumpable && !((int)sv_player->v->flags & FL_JUMPRELEASED))	//hmm... a jump was hit.
				sv_player->v->velocity[2] -= 270;
		}

		{
			double ptime = sv.world.physicstime;
			sv.world.physicstime = sv.time;	//urgh, WPhys_RunThink uses the wrong time base
			WPhys_RunThink (&sv.world, (wedict_t*)sv_player);
			sv.world.physicstime = ptime;
		}

		if (host_client->state && host_client->protocol == SCP_BAD && svs.gametype != GT_Q1QVM)
		{
			//botclients update their movement during prethink. make sure we use that stuff. ktx has a builtin.
			ucmd->angles[0] = (int)(sv_player->v->v_angle[0] * (65535/360.0f));
			ucmd->angles[1] = (int)(sv_player->v->v_angle[1] * (65535/360.0f));
			ucmd->angles[2] = (int)(sv_player->v->v_angle[2] * (65535/360.0f));

			ucmd->forwardmove = sv_player->xv->movement[0];
			ucmd->sidemove = sv_player->xv->movement[1];
			ucmd->upmove = sv_player->xv->movement[2];
		}
	}

//	memset(&pmove, 0, sizeof(pmove));
//	memset(&movevars, 0, sizeof(movevars));

	pmove.player_mins[0] = sv_player->v->mins[0];
	pmove.player_mins[1] = sv_player->v->mins[1];
	pmove.player_mins[2] = sv_player->v->mins[2];

	pmove.player_maxs[0] = sv_player->v->maxs[0];
	pmove.player_maxs[1] = sv_player->v->maxs[1];
	pmove.player_maxs[2] = sv_player->v->maxs[2];

	if (sv_player->xv->gravitydir[2] || sv_player->xv->gravitydir[1] || sv_player->xv->gravitydir[0])
		VectorCopy(sv_player->xv->gravitydir, pmove.gravitydir);
	else
		VectorCopy(sv.world.g.defaultgravitydir, pmove.gravitydir);

	VectorCopy(sv_player->v->origin, pmove.origin);
	VectorCopy(sv_player->v->oldorigin, pmove.safeorigin);
	pmove.safeorigin_known = progstype != PROG_QW;

	VectorCopy (sv_player->v->velocity, pmove.velocity);
	VectorCopy (sv_player->v->v_angle, pmove.angles);

	pmove.pm_type = SV_PMTypeForClient (host_client, sv_player);
	pmove.onground = ((int)sv_player->v->flags & FL_ONGROUND) != 0;
	pmove.jump_held = host_client->jump_held;
	PMPlayer_Restore(&host_client->pmsrc);	//FTESurf: duck/tick state carried between commands

	/*
	FTESurf Patch 240 -- basevelocity, Source's carrier velocity.

	The Source movement has consumed pmove.basevelocity all along.  What was missing was a WRITER.
	The only one in the tree is svhl_game.c's, behind a GT_HALFLIFE-only
	FL_BASEVELOCITY test, so for a GT_PROGS game the field was permanently
	'0 0 0' and all of that was dead code.

	OPTIONAL FIELD, the fs_forceduck idiom above: a mod that does not declare
	fs_basevelocity gets NULL back from GetEdictFieldValue -- cached NULL, so it
	costs one failed lookup for the life of the progs -- and nothing happens.
	quakers, sharing this tree, does not declare it.

	READ AND CLEAR, AND THE ORDER IS THE WHOLE DESIGN.  The field is zeroed
	HERE, before the move, not after it.  The touch loop runs AFTER
	PM_PlayerMove, so a trigger's .touch writes the field and the NEXT command
	consumes it and destroys it as it does.  Zero it after the touch loop
	instead and you erase what QC has just written, and basevelocity reads zero
	forever while looking perfectly correct.  One touch buys one command of
	push; standing in the volume re-arms it every command.  That is Source's
	"recomputed, not accumulated" without needing anything to remember to switch
	it off.

	THE ELSE-BRANCH IS NOT OPTIONAL.  pmove is a single global shared by every
	client's SV_RunCmd, and the movement clears only basevelocity[2] -- X and Y
	are never cleared there at all.  Without the else, client B inherits client
	A's booster and rides it forever, and it only shows up with more than one
	player.  svhl_game.c and SV_AntiKnockBack both clear it for the same reason.

	NOT PREDICTED, and saying so is part of shipping it.  basevelocity is not in
	pmsourcestate_t and is not networked; cl_pred.c does not mention it.  So the
	client replays unacked commands with no push and trails the server by about
	(push speed * unacked time) inside a volume.  The error is bounded by the
	unacked window and resets on every server packet rather than integrating,
	but it is visible on entry and exit.  Predicting it needs the field in
	pmsourcestate_t, a network path, and CSQC knowledge of the volume -- or the
	trigger moved into the engine's physent set, which is what Source does.
	*/
	{
		eval_t *ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_basevelocity", ev_vector, &evalc_basevel);
		if (ev)
		{
			VectorCopy(ev->_vector, pmove.basevelocity);
			VectorClear(ev->_vector);
		}
		else
			VectorClear(pmove.basevelocity);
	}

	{
		eval_t *ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_pmhold", ev_float, &evalc_pmhold);
		held = ev && ev->_float;
	}

	//FTESurf Patch 882: the limitmovement/slide triggers QC found where this move starts.
	//Bounded here (and in the replay) so the pin and the stats carry what ran.
	{
		eval_t *ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_momlimit", ev_float, &evalc_momlimit);
		float f = ev ? ev->_float : 0;
		pmove.momlimit = (f > 0 && f < 512) ? (int)f : 0;
		ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_momcool", ev_float, &evalc_momcool);
		f = ev ? ev->_float : 0;
		pmove.momcool = (f > 0 && f <= 60) ? f : 0;
		ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_momslide", ev_float, &evalc_momslide);
		f = ev ? ev->_float : 0;
		pmove.momslide = (f > 0 && f < 16) ? (int)f : 0;
		host_client->momlimit = pmove.momlimit;
		host_client->momcool = pmove.momcool;
		host_client->momslide = pmove.momslide;
	}

	//FTESurf Patch 142 -- let QC hand the duck state back.
	//
	//pmove.ducked is carried across commands inside host_client->pmsrc and is
	//the one part of a player's position QC cannot save or restore. That is
	//fine for movement and fatal for a save-lock: save while crouched under a
	//lip, load standing, and the 72-unit hull spawns inside the ceiling.
	//
	//OPTIONAL FIELD, same idiom as the Patch 131 telemetry below: a mod that
	//does not declare fs_forceduck gets NULL from GetEdictFieldValue and this
	//costs one cached lookup per command. quakers, sharing this tree, does not
	//declare it.
	//
	//ONE-SHOT, AND ZERO IS THE NO-OP. 1 stands the player up, 2 crouches them,
	//0 does nothing -- deliberately that way round rather than "-1 means leave
	//it alone", because a QC field is ZERO when the edict is spawned and this
	//has to be inert without anything remembering to initialise it. The engine
	//clears the field itself, so QC cannot leave it latched and pin a player
	//crouched forever.
	//
	//ducking/ducktime are cleared with it: those describe a transition IN
	//PROGRESS, and a restored state is a finished one. PMPlayer_PutBox rebuilds
	//player_maxs from pmove.ducked at the top of PM_PlayerMove, so the hull
	//follows without anything here touching it.
	{
		eval_t *ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_forceduck", ev_float, &evalc_forceduck);
		if (ev && ev->_float)
		{
			pmove.ducked   = (ev->_float == 2);
			pmove.ducking  = false;
			pmove.ducktime = 0;
			// Match pre-input prediction; preserve jump and the other button latches.
			if (ev->_float == 1)
				pmove.oldbuttons &= ~BUTTON_DUCK;
			ev->_float = 0;
		}
		//Patch 3045: QC writes -1 where it puts a player to a spawn point or a start: no key of before stays taken away there.
		ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_movekeys", ev_float, &evalc_mkeys);
		if (ev && ev->_float < 0)
		{
			pmove.movekeys = 0;
			pmove.movelegs = 0;
			ev->_float = 0;
		}
	}

	{
		eval_t *pending = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_forceagwater", ev_float, NULL);
		if (pending && pending->_float)
		{
			eval_t *active = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_agwateractive", ev_float, NULL);
			eval_t *timer = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_agwatertime", ev_float, NULL);
			eval_t *push = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_agwaterpush", ev_vector, NULL);
			pending->_float = 0;
			if (!PMAg_ContextValid(&movevars) || !active || !timer || !push ||
				(active->_float != 0 && active->_float != 1) || !(timer->_float >= 0 && timer->_float <= 2) ||
				!(fabs(push->_vector[0]) <= 50 && fabs(push->_vector[1]) <= 50))
				Host_Error("Refusing mismatched or malformed AG waterjump restore");
			pmove.agwaterjump = active->_float != 0;
			pmove.waterjumpremaining = timer->_float;
			Vector2Copy(push->_vector, pmove.waterjumpdir);
		}
	}
	pmove.jump_msec = 0;
	if (progstype != PROG_QW)	//this is just annoying.
		pmove.waterjumptime = sv_player->v->teleport_time - sv.time;
	else
		pmove.waterjumptime = sv_player->v->teleport_time;
	pmove.numphysent = 1;
	pmove.physents[0].model = sv.world.worldmodel;
	pmove.cmd = *ucmd;
	//FTESurf Patch 380: a held body (QC .run_pmhold, a spectate) runs ZERO mover ticks.
	//Zeroed here, after the anti-hover debit above, so the budget and back-fill are
	//untouched; with no tick nothing in pmsrc, origin, velocity or the tick count moves.
	if (held)
		pmove.cmd.msec = 0;
	pmove.skipent = -1;
	pmove.capsule = (sv_player->xv->geomtype == GEOMTYPE_CAPSULE);

	//FTESurf Patch 1211: the gravity PlayerPreThink and the last move's touches left, not the
	//last send's: a map's write takes the next move, as Source's does.
	SV_ClientGravityRefresh(host_client);
	SV_SetQWClientMoveVars(host_client);

// should already be folded into host_client->maxspeed
//	if (sv_player->xv->hasted)
//		movevars.maxspeed*=sv_player->xv->hasted;

	for (i=0 ; i<3 ; i++)
	{
		pmove_mins[i] = pmove.origin[i] - 256;
		pmove_maxs[i] = pmove.origin[i] + 256;
	}
	sv_player->xv->pmove_flags = (int)sv_player->xv->pmove_flags & ~PMF_LADDER;	//assume not touching ladder trigger
	AddAllLinksToPmove (&sv.world, (wedict_t*)sv_player);
	if (pmove.onground && (movevars.physicsmode == PHYSMODE_AG ||
		(movevars.physicsmode == PHYSMODE_SOURCE && !held &&
		 pmove.pm_type == PM_NORMAL && pmove.cmd.msec == 0)))
		SV_SeedPlayerGround(NUM_FOR_EDICT(svprogfuncs,
			PROG_TO_EDICT(svprogfuncs, sv_player->v->groundentity)));

	if ((int)sv_player->xv->pmove_flags & PMF_LADDER)
		pmove.onladder = true;
	else
		pmove.onladder = false;

	pmove.world = &sv.world;

	//FTESurf Patch 346: snapshot what the mover is about to be handed -- after every
	//input above is final, so the pin is what ran and not what was configured.
	//Not while held (Patch 380): the pin carries pmtype, and a held move is not a move.
	if ((movevars.physicsmode == PHYSMODE_SOURCE || movevars.physicsmode == PHYSMODE_AG) && !held)
	{
		float pin[SV_PMPIN_COUNT];
		SV_PMPinFill(pin);
		if (!host_client->pmepoch || memcmp(pin, host_client->pmpin, sizeof(pin)))
		{
			memcpy(host_client->pmpin, pin, sizeof(pin));
			host_client->pmepoch++;
		}
		host_client->physcrc = SV_PhysentDigest();
	}
#if 0
{
	int before, after;

before = PM_TestPlayerPosition (pmove.origin);
	PlayerMove ();
after = PM_TestPlayerPosition (pmove.origin);

if (sv_player->v->health > 0 && before && !after )
	Con_Printf ("player %s got stuck in playermove!!!!\n", host_client->name);
}
#else
	{
		eval_t *meta, *plane, *hit, *crash;
		vec3_t normal, point;
		float distance;
		int kind, j;
		qboolean observe, capable;

		meta = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player,
			"run_tas_contactinfo", ev_vector, &evalc_tascontactinfo);
		plane = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player,
			"run_tas_contactplane", ev_vector, &evalc_tascontactplane);
		hit = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player,
			"run_tas_contactpoint", ev_vector, &evalc_tascontactpoint);
		capable = meta && plane && hit && movevars.physicsmode == PHYSMODE_SOURCE;
		observe = capable && !held;
		PMPlayer_WatchContacts(observe);
		crash = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "qp_crash_loss", ev_float, &evalc_qpcrash[0]);
		pmove.qp_crash_track = crash && !held && !host_client->spectator && movevars.physicsmode == PHYSMODE_SOURCE;
		pmove.qp_crash_loss = 0;
		SV_HeldSourceBoundary(host_client, HELD_MOVER_ENTER);
		PMPlayer_WatchGravity(!held && movevars.physicsmode == PHYSMODE_SOURCE && SV_BankGravityEnabled());
		PM_PlayerMove (sv.gamespeed);
		SV_HeldSourceBoundary(host_client, HELD_MOVER_EXIT);
		if (pmove.qp_crash_track && pmove.qp_crash_loss > 0 && !pmove.portalcrossings && pmove.pm_type == PM_NORMAL &&
			PMPlayer_Crashed(pmove.qp_crash_vel, pmove.velocity))
		{
			// Preserve an impact across later commands in this packet/fail touches.
			// QC consumes the snapshot once; none of it feeds back into movement.
			eval_t *org = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "qp_crash_org", ev_vector, &evalc_qpcrash[1]);
			eval_t *n = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "qp_crash_normal", ev_vector, &evalc_qpcrash[2]);
			eval_t *v = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "qp_crash_vel", ev_vector, &evalc_qpcrash[3]);
			if (org && n && v && crash->_float < pmove.qp_crash_loss)
			{
				crash->_float = pmove.qp_crash_loss;
				VectorCopy(pmove.qp_crash_org, org->_vector);
				VectorCopy(pmove.qp_crash_normal, n->_vector);
				VectorCopy(pmove.qp_crash_vel, v->_vector);
			}
		}
		pmove.qp_crash_track = false;
		if (PMPlayer_GravityMattered())
			SV_BankGravityUsed(host_client);
		kind = PMPlayer_Contact(normal, &distance, point);
		if (observe)
		{
			if (pmove.ticksrun != 1 || pmove.pm_type != PM_NORMAL ||
				pmove.srcladder || pmove.waterlevel > 1 || pmove.portalcrossings ||
				pmove.numtouch < 0 || pmove.numtouch > MAX_PHYSENTS ||
				pmove.numphysent < 1 || pmove.numphysent > MAX_PHYSENTS)
				kind = 3;
			// A nonworld touch in either trial is conservatively unsupported.
			for (j = 0; kind != 3 && j < pmove.numtouch; ++j)
			{
				int index = pmove.touchindex[j];
				if (index < 0 || index >= pmove.numphysent ||
					pmove.physents[index].info != 0) kind = 3;
			}
		}
		if (meta)
		{
			meta->_vector[0] = capable ? 1 : 0;
			meta->_vector[1] = observe ? kind : 3;
			meta->_vector[2] = observe && kind == 1 ? distance : 0;
		}
		if (plane)
		{
			VectorClear(plane->_vector);
			if (observe && kind == 1) VectorCopy(normal, plane->_vector);
		}
		if (hit)
		{
			VectorClear(hit->_vector);
			if (observe && kind == 1) VectorCopy(point, hit->_vector);
		}
	}
#endif
	if (tas_step)
	{
		if (movevars.physicsmode == PHYSMODE_SOURCE && pmove.ticksrun == 1)
		{
			tas[TAS_DONE]->_float += 1;
			tas[TAS_PENDING]->_float = max(0, tas[TAS_PENDING]->_float - 1);
		}
		else if (held || sv_player->v->movetype != MOVETYPE_WALK || !tas[TAS_PAUSED]->_float)
			tas[TAS_PAUSED]->_float = tas[TAS_PENDING]->_float = 0;
		else
		{
			tas[TAS_PENDING]->_float = 0;
			tas[TAS_FAULT]->_float = 1; // fail closed; status, never a false completion
		}
	}
	pmove.world = NULL;

	if (host_client->state && host_client->protocol != SCP_BAD)
	{
		vec3_t delta;
		delta[0] = pmove.angles[0] - SHORT2ANGLE(pmove.cmd.angles[0]);
		delta[1] = pmove.angles[1] - PM_CommandYaw(&pmove.cmd);	//Patch 3087
		delta[2] = pmove.angles[2] - SHORT2ANGLE(pmove.cmd.angles[2]);
		if (delta[0] || delta[1] || delta[2])
		{
			if (host_client->fteprotocolextensions2 & PEXT2_SETANGLEDELTA)
			{
				client_t *cl = ClientReliableWrite_BeginSplit(host_client, svcfte_setangledelta, 7);
				for (i=0 ; i < 3 ; i++)
					ClientReliableWrite_Angle16 (cl, delta[i]);
			}
			else
			{
				client_t *cl = ClientReliableWrite_BeginSplit(host_client, svc_setangle, 7);
				for (i=0 ; i < 3 ; i++)
					ClientReliableWrite_Angle (cl, pmove.angles[i]);
			}
		}

	}

	host_client->jump_held = pmove.jump_held;
	PMPlayer_Store(&host_client->pmsrc);	//FTESurf

	//FTESurf: the engine owns the hull while the Source movement is driving, so push
	//the ducked size back onto the edict.  Without this the entity keeps its
	//standing bbox and trigger/touch tests use the wrong box while crouched.
	if (movevars.physicsmode == PHYSMODE_SOURCE || movevars.physicsmode == PHYSMODE_AG)
	{
		if (sv_player->v->maxs[2] != pmove.player_maxs[2])
		{
			VectorCopy(pmove.player_mins, sv_player->v->mins);
			VectorCopy(pmove.player_maxs, sv_player->v->maxs);
			VectorSubtract(sv_player->v->maxs, sv_player->v->mins, sv_player->v->size);
		}
		sv_player->xv->pmove_flags = (int)sv_player->xv->pmove_flags & ~PMF_DUCKED;
		if (pmove.ducked)
			sv_player->xv->pmove_flags = (int)sv_player->xv->pmove_flags | PMF_DUCKED;

		//...and the eye height, which unlike the hull moves SMOOTHLY through
		//the crouch (slow at both ends, as Source's does).  It has
		//to come from here rather than from QC because the fraction lives in
		//pmove's carried duck state and nothing else can reconstruct it.
		//SV_UpdateClientStats copies view_ofs[2] into STAT_VIEWHEIGHT as a
		//float (sv_send.c:2221), so the whole curve survives to the client.
		sv_player->v->view_ofs[2] = pmove.viewheight;

		//FTESurf board telemetry (Patch 131).  These are published into
		//OPTIONAL QC fields, which is what makes the patch inert for every
		//other game sharing this tree: a mod that does not declare them gets
		//NULL back from GetEdictFieldValue and nothing is written at all.
		//Same idiom as the playermodel/ping lookups at sv_user.c:2346-2354.
		//
		//The normal and the entry velocity are only meaningful on the move
		//where fs_boardcount changed, and QC is written to read them only
		//then -- so a value left over from another client's move is never
		//consulted.
		//
		//THE CACHES ARE FILE-SCOPE AND ARE RESET ON PROGS LOAD.  See
		//SV_FS_ResetFieldCaches below; do not move them back inside this
		//block as function statics, which is what they were and which is
		//what crashed.
		{
			eval_t *ev;

			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_boardnormal", ev_vector, &evalc_bnorm);
			if (ev)
				VectorCopy(pmove.boardnormal, ev->_vector);
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_boardvelocity", ev_vector, &evalc_bvel);
			if (ev)
				VectorCopy(pmove.boardvelocity, ev->_vector);
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_boardcount", ev_float, &evalc_bcount);
			if (ev)
				ev->_float = pmove.boardcount;
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_rampcontact", ev_float, &evalc_rcontact);
			if (ev)
				ev->_float = pmove.rampcontact;

			//Patch 137.  Unlike fs_boardnormal above this one is valid EVERY
			//move rampcontact is set, not only on the move the count changed,
			//because it answers "which plane am I on now" rather than "what
			//did I land on".  The strafe bar reads it; the board grade does
			//not, and must not.
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_rampnormal", ev_vector, &evalc_rnorm);
			if (ev)
				VectorCopy(pmove.rampnormal, ev->_vector);

			/*
			  FTESurf Patch 325 -- THE RUN CLOCK, COUNTED.

			  The run clock has always been SAMPLED: SV_TimerTicks is
			  floor((time - run_t_start)/tick + 0.5), `time` in a think hook is
			  sv.time, and sv.time advances ONCE PER SERVER FRAME.  So every
			  usercmd inside one frame reads the same clock, and the stored time
			  is a function of when packets happened to arrive and where the
			  frame loop happened to land -- neither of which is in the input
			  stream.  A run time therefore cannot be reproduced by re-simulating
			  the usercmds that produced it, which is what a verifier must do.
			  It is worse than one frame, too: PlayerPostThink is called from
			  SV_PostRunCmd, which sits OUTSIDE the per-usercmd loop, so the QC
			  timer runs once per PACKET.

			  This is the same run measured in the unit the mover actually works
			  in.  Accumulated HERE, in the caller, because `pmove` is one global
			  shared by every client -- see the note on playermove_t.ticksrun.

			  THREE FIELDS, NOT ONE, and the second is the one that prevents a
			  silent disaster.  A tick count is not a duration without a rate,
			  and QC gets its rate from `cvar("pm_ticrate")` with a compile-time
			  fallback of 0.015 while the mover uses movevars.ticrate with a
			  fallback of its own.  While the clock was seconds, a disagreement
			  cost rounding; once the stored quantity IS ticks, the same
			  disagreement MULTIPLIES every leaderboard time by their ratio.
			  This tree has already shipped that bug once in the other direction
			  (build 64, bhop maps at 0.01 read against a 0.015 constant), so the
			  rate the mover really used is published beside the count rather than
			  left to be re-derived.  The third is the sub-tick remainder, which
			  is what lets an elapsed SECONDS reading stay exact -- without it a
			  counted clock can only answer in whole ticks, and the recorder's
			  timestamps and the save-state resume both need finer than that.

			  OUTPUT ONLY and optional, on the Patch 131 precedent: a mod that
			  does not declare these fields gets NULL and nothing is written.
			*/
			host_client->movetickcount += pmove.ticksrun;
			cs16_move = cs16_post && pmove.ticksrun == 1 && !held;
			if (pmove.ticksrun > 1 && movevars.physicsmode == PHYSMODE_AG &&
				*InfoBuf_ValueForKey(&svs.info, "*lobby_cs16_source"))
			{
				ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_cs16_lastbatch", ev_float, &evalc_cs16_lastbatch);
				if (ev) ev->_float = host_client->movetickcount;
			}
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_movetick", ev_float, &evalc_mtick);
			if (ev)
				ev->_float = host_client->movetickcount;
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_movetickrate", ev_float, &evalc_mtickrate);
			if (ev)
				ev->_float = pmove.tickused;
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_movecarry", ev_float, &evalc_mcarry);
			if (ev)
				ev->_float = pmove.msec_carry;
			//Patch 1589: CS 1.6's tiredness, which the phase stat hands the client's replay seed.
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_movestamina", ev_float, &evalc_mstamina);
			if (ev)
				ev->_float = pmove.stamina;
			//Patch 3045: and what a jump did to the keys and legs in the new ahop, which rides in the same stat.
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_movekeys", ev_float, &evalc_mkeys);
			if (ev)
				ev->_float = PMMover_KeysToWire(pmove.movekeys, pmove.movelegs);
			if (tas_step)
				SV_TASInputComplete(host_client, sv_player, &tas_input,
					movevars.physicsmode == PHYSMODE_SOURCE && pmove.ticksrun == 1);

			//FTESurf Patch 346: the pin's epoch, the physent digest, and the
			//portal crossings the mover committed (with their post-move state).
			host_client->portalx += pmove.portalcrossings;
			if (pmove.gunportalcrossings)
			{
				ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "pg_moveevents", ev_float, &evalc_gunportalx);
				if (ev) ev->_float += pmove.gunportalcrossings;
			}
			if (pmove.portalcrossings)
			{
				VectorCopy(pmove.origin, host_client->portalorg);
				VectorCopy(pmove.velocity, host_client->portalvel);
			}
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_pmepoch", ev_float, &evalc_pmepoch);
			if (ev)
				ev->_float = host_client->pmepoch;
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_physcrc", ev_float, &evalc_physcrc);
			if (ev)
				ev->_float = host_client->physcrc;
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_portalx", ev_float, &evalc_portalx);
			if (ev)
				ev->_float = host_client->portalx;
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_portalorg", ev_vector, &evalc_portalorg);
			if (ev)
				VectorCopy(host_client->portalorg, ev->_vector);
			ev = svprogfuncs->GetEdictFieldValue(svprogfuncs, sv_player, "run_portalvel", ev_vector, &evalc_portalvel);
			if (ev)
				VectorCopy(host_client->portalvel, ev->_vector);
		}
	}

	if (progstype != PROG_QW)	//this is just annoying.
	{
		if (pmove.waterjumptime)
			sv_player->v->teleport_time = pmove.waterjumptime + sv.time;
	}
	else
		sv_player->v->teleport_time = pmove.waterjumptime;
	sv_player->v->waterlevel = pmove.waterlevel;

	if (pmove.watertype & FTECONTENTS_SOLID)
		sv_player->v->watertype = Q1CONTENTS_SOLID;
	else if (pmove.watertype & FTECONTENTS_SKY)
		sv_player->v->watertype = Q1CONTENTS_SKY;
	else if (pmove.watertype & FTECONTENTS_LAVA)
		sv_player->v->watertype = Q1CONTENTS_LAVA;
	else if (pmove.watertype & FTECONTENTS_SLIME)
		sv_player->v->watertype = Q1CONTENTS_SLIME;
	else if (pmove.watertype & FTECONTENTS_WATER)
		sv_player->v->watertype = Q1CONTENTS_WATER;
	else
		sv_player->v->watertype = Q1CONTENTS_EMPTY;

	if (pmove.jump_held && movevars.autobunny)	//make sure the qc thinks we released the button at some point, triggering a new jump sound.
		sv_player->v->flags = (int)sv_player->v->flags | FL_JUMPRELEASED;
	if (pmove.onground)
	{
		sv_player->v->flags = (int)sv_player->v->flags | FL_ONGROUND;
		sv_player->v->groundentity = EDICT_TO_PROG(svprogfuncs, EDICT_NUM_PB(svprogfuncs, pmove.physents[pmove.groundent].info));
	}
	else
		sv_player->v->flags = (int)sv_player->v->flags & ~FL_ONGROUND;

	VectorCopy (pmove.safeorigin, sv_player->v->oldorigin);
	VectorCopy (pmove.origin, sv_player->v->origin);
	if (!sv_player->v->fixangle)
	{
		VectorCopy (pmove.angles, sv_player->v->v_angle);

		//some clients (especially NQ ones) attempt to cheat. don't let it benefit them.
		//some things would break though.
		if ((!sv_player->xv->gravitydir[0] && !sv_player->xv->gravitydir[1] && !sv_player->xv->gravitydir[2]) && sv_player->v->movetype == MOVETYPE_WALK)
		{
			float minpitch = *sv_minpitch.string?sv_minpitch.value:-70;
			float maxpitch = *sv_maxpitch.string?sv_maxpitch.value:80;
			if (sv_player->v->v_angle[0] < minpitch)
				sv_player->v->v_angle[0] = minpitch;
			if (sv_player->v->v_angle[0] > maxpitch)
				sv_player->v->v_angle[0] = maxpitch;
		}
	}

//	VectorCopy (pmove.gravitydir, sv_player->xv->gravitydir);
	if (pmove.gravitydir[0] || pmove.gravitydir[1] || (pmove.gravitydir[2] && pmove.gravitydir[2] != -1))
	{
		if (!sv_player->v->fixangle)
		{
			//FIXME: bound to pmove.gravitydir
			vec3_t view[3];
			vec3_t surf[3];
			vec3_t fwd, up;
			AngleVectors(sv_player->v->v_angle, view[0], view[1], view[2]);
			/*calculate the surface axis with up from the pmove code and right/forwards relative to the player's directions*/
			VectorNegate(pmove.gravitydir, surf[2]);
			CrossProduct(view[0], surf[2], surf[1]);
			VectorNormalize(surf[1]);
			CrossProduct(surf[2], surf[1], surf[0]);
			/*interpolate the forward direction to be 1/3rd the player, and 2/3rds the surface forward*/
			VectorInterpolate(surf[0], 0.333, view[0], fwd);
			CrossProduct(surf[1], fwd, up);
			/*we have our player's new axis*/
			VectorAngles(fwd, up, sv_player->v->angles, true);
		}
	}

	pmove.player_mins[0] = -16;
	pmove.player_mins[1] = -16;
	pmove.player_mins[2] = -24;

	pmove.player_maxs[0] = 16;
	pmove.player_maxs[1] = 16;
	pmove.player_maxs[2] = 32;

	VectorCopy(sv_player->v->velocity, old_vel);
	VectorCopy(pmove.velocity, new_vel);
	if (progstype == PROG_QW)
		VectorCopy(new_vel, sv_player->v->velocity);

	/* Observe the actually committed counter/Source state, before any touch. */
	SV_HeldSessionMoved(host_client);

	if (!host_client->spectator)
	{
		// link into place and touch triggers -- none while held (Patch 380)
		World_LinkEdict (&sv.world, (wedict_t*)sv_player, !held);

/*		for (i = 0; i < pmove.numphysent; i++)
		{

		}
*/
		// touch other objects
		for (i=0 ; i<pmove.numtouch ; i++)
		{
			if (sv_pushplayers.value)
			{
				n = pmove.physents[pmove.touchindex[i]].info;
				if (n && n <= sv.allocated_client_slots)
				{
					float vel;
					vec3_t dir;
					vec3_t svel;
					ent = EDICT_NUM_PB(svprogfuncs, n);
					VectorSubtract(ent->v->origin, sv_player->v->origin, dir);
					VectorNormalize(dir);
					VectorCopy(sv_player->v->velocity, svel);
					VectorNormalize(svel);
					vel = DotProduct(svel, dir);
					VectorMA(ent->v->velocity, sv_pushplayers.value*vel, dir, ent->v->velocity);
				}
			}


			if (pmove.physents[pmove.touchindex[i]].notouch)
				continue;
			n = pmove.physents[pmove.touchindex[i]].info;
			ent = EDICT_NUM_PB(svprogfuncs, n);

			if (n >= playertouchmax || (playertouch[n>>3]&(1<<(n&7))))
				continue;
			playertouch[n>>3] |= 1 << (n&7);

			if (ent->v->touch)
			{
				if (progstype != PROG_QW && VectorCompare(sv_player->v->velocity, old_vel))
				{
					VectorCopy(pmove.touchvel[i], old_vel);
					VectorCopy(pmove.touchvel[i], sv_player->v->velocity);
				}
				sv.world.Event_Touch(&sv.world, (wedict_t*)ent, (wedict_t*)sv_player, NULL);
			}

			if (sv_player->v->touch && !ED_ISFREE(ent))
				sv.world.Event_Touch(&sv.world, (wedict_t*)sv_player, (wedict_t*)ent, NULL);
		}
	}

	if (progstype != PROG_QW)
	{
		if (VectorCompare(sv_player->v->velocity, old_vel))
			VectorCopy(new_vel, sv_player->v->velocity);
	}

	// P1074: touches can snap view/velocity after the mover (e.g. teleport).
	// Carry the final view and leave any genuine touch-owned fixangle intact.
	if (tas_planned) SV_TASPlanComplete(host_client, sv_player);
	if ((tas_replay || tas_planned) && !sv_player->v->fixangle)
		SV_SendFixAngle(host_client, NULL, FIXANGLE_FIXED, true);

	// QW runs its normal PostThink after the packet (including loss recovery),
	// not after these parts. In CS16 Source lobbies scan here, after native
	// movement and touches but before any next step changes the origin.
	if (cs16_move)
	{
		// 1 is the first part (or an unpacked command), 2 a later native part.
		cs16_post->_float = later ? 2 : 1;
		SV_PostRunCmdImpl();
		cs16_post->_float = 0;
		host_client->cs16_postran = true;
	}
}

/*
===========
SV_PostRunCmd
===========
Done after running a player command.
*/
// Existing callers are deliberately uncorrelatable (spawn, tick, gap-fill).
void SV_RunCmd(usercmd_t *ucmd, qboolean recurse)
{
	SV_RunCmdPart(ucmd, recurse, 0, ucmd->msec, 0, false);
}

static void SV_RunCmdNetwork(usercmd_t *ucmd, int kind)
{
	SV_RunCmdPart(ucmd, false, kind, ucmd->msec, 0, false);
}

void SV_PostRunCmd(void)
{
	if (host_client && host_client->cs16_postran)
	{
		host_client->cs16_postran = false;
		return;
	}
	SV_PostRunCmdImpl();
}

static void SV_PostRunCmdImpl(void)
{
	// run post-think

	if (!svprogfuncs)
		return;

#ifdef VM_Q1
	if (svs.gametype == GT_Q1QVM)
	{
		pr_global_struct->time = sv.time;
		pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, sv_player);
		Q1QVM_PostThink();
	}
	else
#endif
	{
		if (!host_client->spectator)
		{
			pr_global_struct->time = sv.time;
			pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, sv_player);

			if (pr_global_ptrs->PlayerPostThink)
			{
				SV_HeldSourceBoundary(host_client, HELD_POST_ENTER);
				PR_ExecuteProgram (svprogfuncs, *pr_global_ptrs->PlayerPostThink);
				SV_HeldSourceBoundary(host_client, HELD_POST_EXIT);
			}

			WPhys_RunNewmis (&sv.world);
		}
		else if (SpectatorThink)
		{
			pr_global_struct->time = sv.time;
			pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, sv_player);
			PR_ExecuteProgram (svprogfuncs, SpectatorThink);
		}
	}
	// Map-owned PostThink/new-missile view changes settle the executed head.
	SV_TASPlanPostComplete(host_client, sv_player);
}

static void SV_ReadPrydonCursor(usercmd_t *cmd)
{
	eval_t *cursor_screen, *cursor_start, *cursor_impact, *cursor_entitynumber;
	usercmd_t oldcmd = *cmd;

	cmd->cursor_screen[0] = MSG_ReadShort() * (1.0f / 32767.0f);
	cmd->cursor_screen[1] = MSG_ReadShort() * (1.0f / 32767.0f);
	cmd->cursor_start[0] = MSG_ReadFloat();
	cmd->cursor_start[1] = MSG_ReadFloat();
	cmd->cursor_start[2] = MSG_ReadFloat();
	cmd->cursor_impact[0] = MSG_ReadFloat();
	cmd->cursor_impact[1] = MSG_ReadFloat();
	cmd->cursor_impact[2] = MSG_ReadFloat();
	cmd->cursor_entitynumber = MSGSV_ReadEntity(host_client);

	if (msg_badread)
	{	//it's incomplete, so don't save or use any of it.
		Con_Printf("SV_ReadPrydonCursor: badread at %s:%i\n", __FILE__, __LINE__);
		*cmd = oldcmd;
		return;
	}

	/* client is sending junk or trying to crash us -eukara */
	if (cmd->cursor_entitynumber < 0 || cmd->cursor_entitynumber >= sv.world.num_edicts) {
		cmd->cursor_entitynumber = 0;
	}

	if (svprogfuncs)
	{
		cursor_screen	= svprogfuncs->GetEdictFieldValue(svprogfuncs, host_client->edict, "cursor_screen", ev_vector, NULL);
		cursor_start	= svprogfuncs->GetEdictFieldValue(svprogfuncs, host_client->edict, "cursor_trace_start", ev_vector, NULL);
		cursor_impact	= svprogfuncs->GetEdictFieldValue(svprogfuncs, host_client->edict, "cursor_trace_endpos", ev_vector, NULL);
		cursor_entitynumber	= svprogfuncs->GetEdictFieldValue(svprogfuncs, host_client->edict, "cursor_trace_ent", ev_entity, NULL);
	}
	else
	{
		cursor_screen	= NULL;
		cursor_start	= NULL;
		cursor_impact	= NULL;
		cursor_entitynumber	= NULL;
	}
	if (cursor_screen)
		Vector2Copy(cmd->cursor_screen, cursor_screen->_vector);
	if (cursor_start)
		VectorCopy(cmd->cursor_start, cursor_start->_vector);
	if (cursor_impact)
		VectorCopy(cmd->cursor_impact, cursor_impact->_vector);

	// as requested by FrikaC, cursor_trace_ent is reset to world if the
	// entity is free at time of receipt
	if (!svprogfuncs || ED_ISFREE(EDICT_NUM_UB(svprogfuncs, cmd->cursor_entitynumber)))
		cmd->cursor_entitynumber = 0;
	if (msg_badread) Con_Printf("SV_ReadPrydonCursor: badread at %s:%i\n", __FILE__, __LINE__);

	if (cursor_entitynumber) cursor_entitynumber->edict = cmd->cursor_entitynumber;
}

void SV_ReadQCRequest(void)
{
	int e;
	char args[8];
	char *rname, *fname;
	func_t f;
	int i;
	globalvars_t *pr_globals;
	client_t *cl = host_client;
	edict_t *ed;
	char *p;
	size_t qcbytes = 0, cap = sv_clientqc_maxlen.ival > 0 ? (size_t)sv_clientqc_maxlen.ival : 0;	//FTESurf P2080
	qboolean skip;
	qcacctmark_t m;

	if (!svprogfuncs)
	{
		msg_badread = true;
		return;
	}
	skip = SV_QCAcctInDebt(SV_QCOwner());	//FTESurf P2080 D2: in debt: read it without QC strings, then skip it
	SV_QCAcctBegin(&m);

	pr_globals = PR_globals(svprogfuncs, PR_CURRENT);

	for (i = 0; ; )
	{
		qbyte ev = MSG_ReadByte();
		if (ev >= 200 && ev < 200+MAX_SPLITS)
		{
			ev -= 200;
			while (ev-- && cl)
				cl = cl->controlled;
			continue;
		}
		if (i >= sizeof(args)-1)
		{
			if (ev != ev_void)
			{
				msg_badread = true;
				return;
			}
			goto done;
		}
		switch(ev)
		{
		default:
			args[i] = '?';
			G_INT(OFS_PARM0+i*3) = MSG_ReadLong();
			break;
		case ev_void:
			goto done;
		case ev_float:
			args[i] = 'f';
			G_FLOAT(OFS_PARM0+i*3) = MSG_ReadFloat();
			break;
		case ev_double:
			args[i] = 'F';
			G_DOUBLE(OFS_PARM0+i*3) = MSG_ReadDouble();
			break;
		case ev_vector:
			args[i] = 'v';
			G_FLOAT(OFS_PARM0+i*3+0) = MSG_ReadFloat();
			G_FLOAT(OFS_PARM0+i*3+1) = MSG_ReadFloat();
			G_FLOAT(OFS_PARM0+i*3+2) = MSG_ReadFloat();
			break;
		case ev_integer:
			args[i] = 'i';
			G_INT(OFS_PARM0+i*3) = MSG_ReadLong();
			break;
		case ev_uint:
			args[i] = 'u';
			G_UINT(OFS_PARM0+i*3) = MSG_ReadLong();
			break;
		case ev_int64:
			args[i] = 'I';
			G_INT64(OFS_PARM0+i*3) = MSG_ReadInt64();
			break;
		case ev_uint64:
			args[i] = 'U';
			G_UINT64(OFS_PARM0+i*3) = MSG_ReadUInt64();
			break;
		case ev_string:
			args[i] = 's';
			{	//FTESurf P2080: past sv_clientqc_maxlen the text stays in the read buffer (SV_ClientQCAdmit refuses the request)
				const char *str = MSG_ReadString();
				qcbytes += strlen(str);
				G_INT(OFS_PARM0+i*3) = (skip || (cap && qcbytes > cap)) ? 0 : PR_TempString(svprogfuncs, str);
			}
			break;
		case ev_pointer:
			args[i] = 'p';
			//FTESurf P2070: refused, its argument slot would keep an older value and its data would be read as more
			//arguments, so the whole request is refused (the reader drops the sender, as for any malformed request)
			if (i == 0 || args[i-1] != 'i')
			{	//requires the last to have been an int (its length)
				msg_badread = true;
				return;
			}
			e = G_UINT(OFS_PARM0+(i-1)*3);
			if (e < 0 || e > 1<<16)
			{	//and not excessive
				msg_badread = true;
				return;
			}
			if (e > net_message.cursize - MSG_GetReadCount())
			{	//don't allocate anything for data that isn't there.
				msg_badread = true;
				return;
			}
			qcbytes += e;
			if (skip || (cap && qcbytes > cap))
			{	//FTESurf P2080: as ev_string
				MSG_ReadSkip(e);
				G_INT(OFS_PARM0+i*3) = 0;
				break;
			}
			p = NULL;
			G_INT(OFS_PARM0+i*3) = svprogfuncs->AllocTempString(svprogfuncs, &p, e+1);
			if (!G_INT(OFS_PARM0+i*3) || !p)
			{	//FTESurf: the table can refuse ("panic!" in PR_AllocTempStringLen) and leave p unset
				msg_badread = true;
				return;
			}
			p[e] = 0; //always null terminate. because we can.
			MSG_ReadData(p, e);
			break;
		case ev_entity:
			args[i] = 'e';
			e = MSGSV_ReadEntity(host_client);
			if (e < 0 || e >= sv.world.num_edicts)
				e = 0;
			ed = EDICT_NUM_PB(svprogfuncs, e);
			if (!ed)
			{
				ed = (edict_t*)sv.world.edicts;
				Con_Printf("client %s sent invalid entity\n", host_client->name);
				host_client->drop = true;
			}
			G_INT(OFS_PARM0+i*3) = EDICT_TO_PROG(svprogfuncs, ed);
			break;
		}
		if (msg_badread)
			return;	//it's incomplete, so don't look for a function or run it.
		i++;
	}

done:
	args[i] = 0;
	rname = MSG_ReadString();
	if (msg_badread)
		return;
	if (skip)
	{
		SV_QCAcctSkip(SV_QCOwner());
		return;
	}
	if (!SV_ClientQCAdmit(qcbytes))	//FTESurf P2080: over the length cap: not run
	{
		SV_QCAcctEnd(&m);
		return;
	}
	//We used to use Cmd_foo_args, but that conflicts with a zquake extension and would cause [e]zquake mods that use it to be remotely exploitable (mostly crashes from uninitialised args though).
	//Instead, we've switched to some more weird prefix that's much less likly to conflict.
	if (i)
		fname = va("CSEv_%s_%s", rname, args);
	else if (strchr(rname, '_'))	//this is awkward, as not forcing an underscore would allow people to mis-call things with lingering data (the alternative is to block underscores entirely).
		fname = va("CSEv_%s_", rname);
	else
		fname = va("CSEv_%s", rname);
	f = PR_FindFunction(svprogfuncs, fname, PR_ANY);
#ifdef HAVE_LEGACY
	if (!f)
	{
		if (i)
			rname = va("Cmd_%s_%s", rname, args);
		else
			rname = va("Cmd_%s", rname);
		f = PR_FindFunction(svprogfuncs, rname, PR_ANY);
		if (f)
		{
			SV_ClientPrintf(host_client, PRINT_HIGH, "\"%s\" is no longer supported.\n", rname);
			f = 0;
		}
	}
#endif
	if (host_client->drop)
		;
	else if (!cl)
		;	//bad seat! not going to warn as they might have been removed recently
	else if (f)
	{
		pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, cl->edict);
		PR_ExecuteProgram(svprogfuncs, f);
	}
	else
		SV_ClientPrintf(host_client, PRINT_HIGH, "qcrequest \"%s\" not supported\n", fname);
	SV_QCAcctEnd(&m);	//FTESurf P2080 D2: what reading it and running it cost
}

//FTESurf P2036: a -1 ack asks for every entity to be sent again, which marks them in a scan of every entity slot
//(max_net_ents, up to 32,767). Until the server sends that client something more the marks can't change, so further
//-1 acks in between (a packet can hold thousands) skip the scan.
static qboolean SV_ResendAllDue(client_t *cl)
{
	if (cl->resendall_done && cl->resendall_seq == cl->netchan.outgoing_sequence && cl->resendall_unrel == cl->netchan.outgoing_unreliable)
		return false;
	cl->resendall_done = true;
	cl->resendall_seq = cl->netchan.outgoing_sequence;
	cl->resendall_unrel = cl->netchan.outgoing_unreliable;
	return true;
}

static double SVFTE_ExecuteClientMove(client_t *controller, unsigned int moveseq)
{
	client_t *split = controller;
	unsigned int flags = MSG_ReadUInt64();
	unsigned int seats = (flags & VRM_SEATS)?MSG_ReadUInt64():1;
	unsigned int frames = (flags & VRM_FRAMES)?MSG_ReadUInt64():3;
	unsigned int loss = (flags & VRM_LOSS)?MSG_ReadByte():0;
	double delay = (flags & VRM_DELAY)?MSG_ReadByte()/10000.0:0;	//networked as 10ths of a millisecond.
	unsigned int numacks = (flags & VRM_ACKS)?MSG_ReadUInt64():0;
	usercmd_t oldcmd, newcmd;

	unsigned int seat, frame, a;
	qboolean ran;
	unsigned int dropsequence;	//sequence<=this will be ignored as stale

#define VRM_UNSUPPORTED (~(VRM_LOSS|VRM_DELAY|VRM_SEATS|VRM_FRAMES|VRM_ACKS))
	if (flags & VRM_UNSUPPORTED)
	{
		if (!msg_badread)
			Con_Printf("SVFTE_ExecuteClientMove: unknown input flags %#x\n", flags & VRM_UNSUPPORTED);
		msg_badread = true;
		return 0;
	}

	//nothing here may depend on a count alone, as these can be far bigger than the message.
	if (msg_badread || seats > MAX_SPLITS || frames > UPDATE_BACKUP || numacks > (unsigned int)net_message.cursize/4)
	{
		msg_badread = true;
		return 0;
	}
	memset(&newcmd, 0, sizeof(newcmd));

	for (a = 0; a < numacks; a++)
	{
		int ack = MSG_ReadLong();
		if (msg_badread)
			return 0;
		controller->delta_sequence = ack;
		if (controller->delta_sequence == -1 && SV_ResendAllDue(controller))
		{
			unsigned int e;
			if (controller->pendingdeltabits)
				controller->pendingdeltabits[0] = UF_SV_REMOVE;
			if (host_client->pendingcsqcbits)
				for (e = 1; e < host_client->max_net_ents; e++)
					if (host_client->pendingcsqcbits[e] & SENDFLAGS_PRESENT)
						host_client->pendingcsqcbits[e] |= SENDFLAGS_USABLE;
		}
		SV_AckEntityFrame(controller, controller->delta_sequence);
	}

	for (seat = 0; seat < seats && !msg_badread; seat++)
	{
		if (!split)
		{	//err, they sent too many seats... assume we kicked one. swallow the extra data.
			for (frame = 0; frame < frames && !msg_badread; frame++)
				MSGFTE_ReadDeltaUsercmd(&nullcmd, &newcmd);
			continue;
		}

		host_client = split;
		sv_player = split->edict;

		split->lossage = loss;

		//all sorts of reasons why we might not want to do physics here and now.
		split->isindependant = !(sv_nqplayerphysics.ival || split->state < cs_spawned || SV_PlayerPhysicsQC || sv.paused || !sv.world.worldmodel || sv.world.worldmodel->loadstate != MLS_LOADED);

		ran = false;
		oldcmd = nullcmd;
		dropsequence = split->lastcmd.sequence;
		for (frame = 0; frame < frames; frame++)
		{
			MSGFTE_ReadDeltaUsercmd(&oldcmd, &newcmd);
			if (msg_badread)
				break;	//it's incomplete, so don't save or run it.
			newcmd.sequence = moveseq - (frames-frame-1);
			oldcmd = newcmd;

			if (newcmd.sequence <= dropsequence)
				continue;	//this one is a dupe.

			newcmd.msec = newcmd.servertime - split->lastcmd.servertime;

			if (oldcmd.msec && newcmd.msec != oldcmd.msec)
				if (sv_showpredloss.ival)
					Con_Printf("%s: %g -> %g\n", split->name, newcmd.msec, oldcmd.msec);

			split->lastcmd = newcmd;
			split->lastcmd.angles[0] += split->baseangles[0];
			split->lastcmd.angles[1] += split->baseangles[1];
			split->lastcmd.angles[2] += split->baseangles[2];

			if (split->penalties & BAN_CRIPPLED)
			{
				split->lastcmd.forwardmove = 0;
				split->lastcmd.sidemove = 0;
				split->lastcmd.upmove = 0;
			}

			if (split->state == cs_spawned)
			{
				if (split->isindependant)
				{	//this protocol uses bigger timestamps instead of msecs
					unsigned int curtime = sv.time*1000;
					if (split->lastcmd.servertime < split->lastruncmd)
					{
						if (sv_showpredloss.ival)
							Con_Printf("%s: client jumped %u msecs backwards (anti speed cheat buffering)\n", split->name, split->lastruncmd - split->lastcmd.servertime);
					}
					else if (split->lastruncmd < split->lastcmd.servertime)
					{
						if (split->lastcmd.servertime > curtime)
						{
							//from last map?... attempted speedcheat?
							if (sv_showpredloss.ival)
								Con_Printf("%s: client is %u msecs in the future (anti speed cheat)\n", split->name, split->lastcmd.servertime - curtime);
							split->lastcmd.servertime = curtime;	//push it back to what we thought it would be...
						}

						if (!ran)
						{
							SV_PreRunCmd();
							ran=true;
						}

						split->lastcmd.msec = split->lastcmd.servertime - split->lastruncmd;

						SV_Prompt_Input(split, &split->lastcmd);
						SV_RunCmdNetwork (&split->lastcmd, 2);
						split->lastruncmd = split->lastcmd.servertime;
					}
				}
				else
				{
					//handle impulse here, doing it later might mean it got skipped entirely (nq physics often skips frames).
					if (split->lastcmd.impulse)
						split->edict->v->impulse = split->lastcmd.impulse;

					SV_Prompt_Input(split, &split->lastcmd);
					SV_SetEntityButtons(split->edict, split->lastcmd.buttons);
					split->lastcmd.buttons = 0;
				}
			}
		}
		if (ran)
			SV_PostRunCmd();

		//for framerate calcs
		if (split->frameunion.frames)
			split->frameunion.frames[split->netchan.outgoing_sequence&UPDATE_MASK].move_msecs = split->lastcmd.msec;
		split->lastcmd.msec = 0;

		split = split->controlled;
	}

	host_client = controller;
	sv_player = host_client->edict;
	return delay;
}

/*
===================
SV_ExecuteClientMessage

The current net_message is parsed for the given client
===================
*/
static void SV_ExecuteClientMessageBody (client_t *cl)
{
	client_t *split = cl;
	int		c;
	char	*s;
	usercmd_t	oldest, oldcmd, newcmd;
	client_frame_t	*frame;
	unsigned int frameidx;
	vec3_t o;
	int		checksumIndex;
	qbyte	checksum, calculatedChecksum;
	int		seq_hash;
	qboolean fineyaws = false;	//Patch 3088

	if (!cl->frameunion.frames)
	{
		Con_Printf("Server bug: No frames!\n");
		cl->send_message = false;
		return;	//shouldn't happen...
	}

// calc ping time
	frameidx = cl->netchan.incoming_acknowledged & UPDATE_MASK;
	frame = &cl->frameunion.frames[frameidx];

	if (cl->lastsequence_acknowledged + UPDATE_BACKUP > cl->netchan.incoming_acknowledged && cl->netchan.incoming_sequence-cl->netchan.incoming_acknowledged<UPDATE_BACKUP)
	{
		/*note that if there is packetloss, we can change a single frame's ping_time multiple times
		  this means that the 'ping' is more latency than ping times*/
		if (frame->ping_time == -1 || !sv_ping_ignorepl.ival)
			frame->ping_time = realtime - frame->senttime;	//no more phenomanally low pings please

		if (cl->spectator || sv_minping.value<=0)
			cl->delay = 0;
		else
		{
			float diff = frame->ping_time*1000 - sv_minping.value;
			if (fabs(diff) > 1)
			{
				//FIXME: we should use actual arrival times instead, so we don't get so much noise and seesawing.
				diff = bound(-25, diff, 25);	//don't swing wildly
				cl->delay -= 0.001*(diff/25);	//scale towards the ideal value
				cl->delay = bound(0, cl->delay, UPDATE_BACKUP/77.0);	//but make sure things don't go crazy
			}
		}
		if (cl->penalties & BAN_LAGGED)
			if (cl->delay < 0.2)
				cl->delay = 0.2;
	}

	if (sv_antilag.ival || !*sv_antilag.string)
	{
#ifdef warningmsg
#pragma warningmsg("FIXME: make antilag optionally support non-player ents too")
#endif
		cl->laggedents_count = sv.allocated_client_slots;
		memcpy(cl->laggedents, frame->laggedplayer, sizeof(*cl->laggedents)*cl->laggedents_count);
		cl->laggedents_time = frame->laggedtime;
		cl->laggedents_frac = !*sv_antilag_frac.string?1:sv_antilag_frac.value;
	}
	else
		cl->laggedents_count = 0;

	// make sure the reply sequence number matches the incoming
	// sequence number
	if (cl->netchan.incoming_sequence >= cl->netchan.outgoing_sequence)
		cl->netchan.outgoing_sequence = cl->netchan.incoming_sequence;
	else
		cl->send_message = false;	// don't reply, sequences have slipped

	// save time for ping calculations
	if (cl->frameunion.frames)
	{	//split screen doesn't always have frames.
		cl->frameunion.frames[cl->netchan.outgoing_sequence & UPDATE_MASK].senttime = realtime;
		cl->frameunion.frames[cl->netchan.outgoing_sequence & UPDATE_MASK].ping_time = -1;
		cl->frameunion.frames[cl->netchan.outgoing_sequence & UPDATE_MASK].move_msecs = -1;
		cl->frameunion.frames[cl->netchan.outgoing_sequence & UPDATE_MASK].packetsizein = net_message.cursize;
		cl->frameunion.frames[cl->netchan.outgoing_sequence & UPDATE_MASK].packetsizeout = 0;
	}

	host_client = cl;
	sv_player = host_client->edict;

	seq_hash = cl->netchan.incoming_sequence;

	// mark time so clients will know how much to predict
	// other players
 	cl->localtime = sv.time;
	cl->delta_sequence = -1;	// no delta unless requested
	while (1)
	{
		if (msg_badread)
		{
			Con_Printf ("SVQW_ReadClientMessage: badread\n");
			SV_DropClient (cl);
			return;
		}
		if (cl->state < cs_connected)
		{	//something went badly... just give up instead of crashing.
			host_client = NULL;
			sv_player = NULL;
			return;
		}

		c = MSG_ReadByte ();
		if (c == -1)
			break;

//		Con_Printf("(%s) %i: %i\n", cl->name, msg_readcount, c);

		switch (c)
		{
		default:
			Con_Printf ("SVQW_ReadClientMessage: unknown command char %i\n", c);
			SV_DropClient (cl);
			return;

		case clc_nop:
			break;

		case clc_delta:
			cl->delta_sequence = MSG_ReadByte ();
			break;

		case clcfte_move:
			if (!(cl->fteprotocolextensions2 & PEXT2_VRINPUTS))
			{	//we never agreed to use these.
				msg_badread = true;
				break;
			}
			{
				double delay = SVFTE_ExecuteClientMove(cl, host_client->netchan.incoming_sequence);
				if (cl->state < cs_connected || !cl->frameunion.frames)
					return;
				frame = &cl->frameunion.frames[frameidx];	//the frames may have been replaced since the start of the message.
				frame->ping_time -= delay;
			}
			break;
		case clc_move:
			if (split == cl)
			{
				//only the first player is checksummed. its pointless as a security measure now quake is open source.
				checksumIndex = MSG_GetReadCount();
				checksum = (qbyte)MSG_ReadByte ();

				//only the first player has packetloss calculated.
				split->lossage = MSG_ReadByte();
				fineyaws = !!(split->lossage & CLC_MOVE_FINEYAW);	//Patch 3088
				split->lossage &= ~CLC_MOVE_FINEYAW;
			}
			else
			{
				checksumIndex = checksum = 0;
				if (split)
					split->lossage = cl->lossage;
			}
			MSGQW_ReadDeltaUsercmd (&nullcmd, &oldest, PROTOCOL_VERSION_QW, fineyaws);
			if (cl->state < cs_connected || !cl->frameunion.frames)
				return;
			frame = &cl->frameunion.frames[frameidx];	//the frames may have been replaced since the start of the message.
			oldest.fservertime = frame->laggedtime;	//not very accurate, but our best guess.
			oldest.servertime = frame->laggedtime*1000;	//not very accurate
			if (split)
			{
				Vector2Copy(split->lastcmd.cursor_screen, oldest.cursor_screen);
				VectorCopy(split->lastcmd.cursor_start, oldest.cursor_start);
				VectorCopy(split->lastcmd.cursor_impact, oldest.cursor_impact);
				oldest.cursor_entitynumber = split->lastcmd.cursor_entitynumber;
			}
			MSGQW_ReadDeltaUsercmd (&oldest, &oldcmd, PROTOCOL_VERSION_QW, fineyaws);
			MSGQW_ReadDeltaUsercmd (&oldcmd, &newcmd, PROTOCOL_VERSION_QW, fineyaws);
			if (msg_badread)
				break;	//they're incomplete, so don't save or run any of them.
			oldest.sequence = cl->netchan.incoming_sequence-2;
			oldcmd.sequence = cl->netchan.incoming_sequence-1;
			newcmd.sequence = cl->netchan.incoming_sequence;
			if (!split)
				break;		// either someone is trying to cheat, or they sent input commands for splitscreen clients they no longer own.

			split->localtime = sv.time;

			if (split->frameunion.frames)
				split->frameunion.frames[split->netchan.outgoing_sequence&UPDATE_MASK].move_msecs = newcmd.msec;

			if (split->state == cs_spawned)
			{
				if (split == cl)
				{
					// if the checksum fails, ignore the rest of the packet
					calculatedChecksum = COM_BlockSequenceCRCByte(
						net_message.data + checksumIndex + 1,
						MSG_GetReadCount() - checksumIndex - 1,
						seq_hash);

					if (calculatedChecksum != checksum)
					{
						if (SV_ClientMayDPrint(cl))
							Con_DPrintf ("Failed command checksum for %s(%d) (%d != %d)\n",
							split->name, split->netchan.incoming_sequence, checksum, calculatedChecksum);
						break;
					}
				}

				if (split->penalties & BAN_CRIPPLED)
				{
					split->lastcmd.forwardmove = 0;	//hmmm.... does this work well enough?
					oldest.forwardmove = 0;
					oldcmd.forwardmove = 0;
					newcmd.forwardmove = 0;

					split->lastcmd.sidemove = 0;
					oldest.sidemove = 0;
					oldcmd.sidemove = 0;
					newcmd.sidemove = 0;

					split->lastcmd.upmove = 0;
					oldest.upmove = 0;
					oldcmd.upmove = 0;
					newcmd.upmove = 0;
				}

				host_client = split;
				sv_player = split->edict;
#ifdef HLSERVER
				if (svs.gametype == GT_HALFLIFE)
				{
					SVHL_RunPlayerCommand(split, &oldest, &oldcmd, &newcmd);
				}
				else
#endif
					if (!sv.paused && sv.world.worldmodel && sv.world.worldmodel->loadstate == MLS_LOADED)
				{
					if (sv_nqplayerphysics.ival || split->state < cs_spawned)
					{
						SV_TASInvalidate(split);
						//store the info for the physics code to pick up the next time it ticks.
						//yeah, nq sucks.
						split->isindependant = false;
						/*if (!split->edict->v->fixangle)
						{
							split->edict->v->v_angle[0] = newcmd.angles[0]* (360.0/65536);
							split->edict->v->v_angle[1] = newcmd.angles[1]* (360.0/65536);
							split->edict->v->v_angle[2] = newcmd.angles[2]* (360.0/65536);
						}*/

						if (newcmd.impulse)// && SV_FilterImpulse(newcmd.impulse, host_client->trustlevel))
							split->edict->v->impulse = newcmd.impulse;

						SV_Prompt_Input(split, &newcmd);
						SV_SetEntityButtons(split->edict, newcmd.buttons);
					}
					else
					{
						//run player physics instantly.
						split->isindependant = true;
						SV_PreRunCmd();

						if (net_drop < 20)
						{
							while (net_drop > 2)
							{
								SV_Prompt_Input(split, &split->lastcmd);
								SV_RunCmd (&split->lastcmd, false);
								net_drop--;
							}
							if (net_drop > 1)
							{
								SV_Prompt_Input(split, &oldest);
								SV_RunCmdNetwork (&oldest, 1);
							}
							if (net_drop > 0)
							{
								SV_Prompt_Input(split, &oldcmd);
								SV_RunCmdNetwork (&oldcmd, 1);
							}
						}
						SV_Prompt_Input(split, &newcmd);
						SV_RunCmdNetwork (&newcmd, 1);
						split->lastruncmd = sv.time*1000;

						if (!SV_PlayerPhysicsQC || split->spectator)
							SV_PostRunCmd();
					}

				}
				else
				{
					if (newcmd.impulse)// && SV_FilterImpulse(newcmd.impulse, host_client->trustlevel))
						sv_player->v->impulse = newcmd.impulse;
				}

				split->lastcmd = newcmd;
				if (split == cl)
					SV_AngleCauseAck(cl, &newcmd);	// P1865
			}
			split = split->controlled;	//so the next splitscreen client gets the next packet.
			host_client = cl;
			sv_player = cl->edict;
			break;

		case clcfte_prydoncursor:
			SV_ReadPrydonCursor(&host_client->lastcmd);	//lame...
			break;
		case clcfte_qcrequest:
			SV_ReadQCRequest();
			break;
#ifdef TERRAIN
		case clcfte_brushedit:
			if (!SV_Parse_BrushEdit())
			{
				SV_DropClient (cl);
				return;
			}
			break;
#endif

		case clcfte_stringcmd_seat:
			c = MSG_ReadByte();
			host_client = cl;
			while (c --> 0 && host_client->controlled)
				host_client = host_client->controlled;
			sv_player = host_client->edict;
			//fall through
		case clc_stringcmd:
			s = MSG_ReadString ();
			if (!msg_badread)	//if it's incomplete then don't run it. they're about to be dropped.
				SV_ExecuteUserCommand (s, false);
#ifdef NETPREPARSE
			NPP_Flush();	//flush it just in case there was an error and we stopped preparsing. This is only really needed while debugging.
#endif
			host_client = cl;
			sv_player = cl->edict;
			break;

		case clc_tmove:
			o[0] = MSG_ReadCoord();
			o[1] = MSG_ReadCoord();
			o[2] = MSG_ReadCoord();
			//don't use a position that's cut off or too far away for any map. this form also refuses nans and infinities.
			if (msg_badread || !(fabs(o[0]) <= 1048576) || !(fabs(o[1]) <= 1048576) || !(fabs(o[2]) <= 1048576))
				break;
			// only allowed by spectators
#ifdef SERVER_DEMO_PLAYBACK
			if (sv.mvdplayback)
			{
				VectorCopy(o, host_client->specorigin);
			}
			else
#endif
			if (host_client->spectator)
			{
				VectorCopy(o, sv_player->v->origin);
				World_LinkEdict(&sv.world, (wedict_t*)sv_player, false);
			}
			break;

		case clc_upload:
			SV_NextUpload();
			break;
#ifdef VOICECHAT
		case clcfte_voicechat:
			SV_VoiceReadPacket();
			break;
#endif
		case clcdp_ackframe:
			cl->delta_sequence = MSG_ReadLong();
			if (cl->delta_sequence == -1 && SV_ResendAllDue(cl))
			{
				unsigned int e;
				if (cl->pendingdeltabits)
					cl->pendingdeltabits[0] = UF_SV_REMOVE;
				if (host_client->pendingcsqcbits)
					for (e = 1; e < host_client->max_net_ents; e++)
						if (host_client->pendingcsqcbits[e] & SENDFLAGS_PRESENT)
							host_client->pendingcsqcbits[e] |= SENDFLAGS_USABLE;
			}
			SV_AckEntityFrame(cl, cl->delta_sequence);
			break;
		}
	}

	SV_AckEntityFrame(cl, cl->netchan.incoming_acknowledged);

	host_client = NULL;
	sv_player = NULL;
}
void SV_ExecuteClientMessage (client_t *cl)
{
	SV_HeldSourceBoundary(cl, HELD_MESSAGE_ENTER);
	SV_ExecuteClientMessageBody(cl);
	SV_HeldSourceBoundary(cl, HELD_MESSAGE_EXIT);
}

void SV_HeldFrameBoundary(held_boundary_t boundary)
{
	int i;
	for (i = 0; i < sv.allocated_client_slots; ++i)
		SV_HeldSourceBoundary(&svs.clients[i], boundary);
}

void SV_HeldEffectAll(void)
{
	SV_HeldFrameBoundary(HELD_EFFECT);
}

#ifdef Q2SERVER
static void SVQ2_ClientThink(q2edict_t *ed, usercmd_t *cmd)
{
	q2usercmd_t q2;
	q2.msec = cmd->msec;
	q2.buttons = cmd->buttons;
	VectorCopy(cmd->angles, q2.angles);
	q2.forwardmove = cmd->forwardmove;
	q2.sidemove = cmd->sidemove;
	q2.upmove = cmd->upmove;
	q2.impulse = cmd->impulse;
	q2.lightlevel = cmd->lightlevel;
	ge->ClientThink (ed, &q2);
}
void InfoBuf_FromString_Q2EX(infobuf_t *info, const char *infostring, int seat)
{
	qboolean match;
	int foundseat;
	char *postfix, *end;
	InfoBuf_Clear(info, true);
	if (*infostring && *infostring == '\\')
		infostring++;

	//all keys must start with a backslash
	do
	{
		const char *keystart = infostring;
		const char *keyend;
		const char *valstart;
		const char *valend;
		char *key;
		char *val;
		size_t keysize, valsize;
		while (*infostring)
		{
			if (*infostring == '\\')
				break;
			else infostring += 1;
		}
		keyend = infostring;
		if (*infostring++ != '\\')
			break;	//missing value...
		valstart = infostring;
		while (*infostring)
		{
			if (*infostring == '\\')
				break;
			else infostring += 1;
		}
		valend = infostring;

		key = InfoBuf_DecodeString(keystart, keyend, &keysize);
		match = true;	//all, if there's no _#
		postfix = strrchr(key, '_');
		if (postfix && postfix[1])
		{
			foundseat = strtol(postfix+1, &end, 10);
			if (!*end)
			{
				*postfix = 0;	//strip the trailing part of the key name.
				match = foundseat == seat;	//there's an underscore, and a number, and nothing else after it...
			}
		}
		if (match)
		{
			val = InfoBuf_DecodeString(valstart, valend, &valsize);
			InfoBuf_SetStarBlobKey(info, key, val, valsize);
			Z_Free(val);
		}
		Z_Free(key);
	} while (*infostring++ == '\\');
}
void SVQ2_ExecuteClientMessage (client_t *cl)
{
	int		c, lc=-1;
	char	*s;
	usercmd_t	oldest, oldcmd, newcmd;
	q2client_frame_t	*frame;
	int		move_issued = 0; //only allow one move command
	int		checksumIndex;
	qbyte	checksum, calculatedChecksum;
	int		seq_hash;
	int lastframe;
	client_t *split;

	if (!ge)
	{
		Con_Printf("Q2 client without Q2 server\n");
		SV_DropClient(cl);
		return;
	}

	// make sure the reply sequence number matches the incoming
	// sequence number
	//FIXME: is this actually needed?
	/*if (cl->netchan.incoming_sequence >= cl->netchan.outgoing_sequence)
		cl->netchan.outgoing_sequence = cl->netchan.incoming_sequence;
	else
		cl->send_message = false;	// don't reply, sequences have slipped*/

	// calc ping time
	if (cl->netchan.outgoing_sequence - cl->netchan.incoming_acknowledged > Q2UPDATE_MASK)
	{
		cl->delay -= 0.001;
		if (cl->delay < 0)
			cl->delay = 0;
	}
	else
	{
		frame = &cl->frameunion.q2frames[cl->netchan.incoming_acknowledged & Q2UPDATE_MASK];
		if (frame->senttime != -1)
		{
			int ping_time = (int)(realtime*1000) - frame->senttime;	//no more phenomanally low pings please
			if (ping_time > sv_minping.value+1)
			{
				cl->delay -= 0.001;
				if (cl->delay < 0)
					cl->delay = 0;
			}
			if (ping_time < sv_minping.value)
			{
				cl->delay += 0.001;
				if (cl->delay > 1)
					cl->delay = 1;
			}
			frame->senttime = -1;
			frame->ping_time = ping_time;
		}
	}

	// save time for ping calculations
//	cl->frameunion.q2frames[cl->netchan.outgoing_sequence & Q2UPDATE_MASK].senttime = realtime*1000;
//	cl->frameunion.q2frames[cl->netchan.outgoing_sequence & Q2UPDATE_MASK].ping_time = -1;

	host_client = cl;
	sv_player = host_client->edict;

	seq_hash = cl->netchan.incoming_sequence;

	// mark time so clients will know how much to predict
	// other players
 	cl->localtime = sv.time;
	cl->delta_sequence = -1;	// no delta unless requested
	while (1)
	{
		if (msg_badread)
		{
			Con_Printf ("SVQ2_ExecuteClientMessage: badread (parsing q2clc_%i)\n", lc);
			SV_DropClient (cl);
			return;
		}

		c = MSG_ReadByte ();
		if (c == -1)
			break;

//		if (sv_shownet.ival)
//			Con_Printf("%i: %i\n", (net_message.currentbit>>3)-1, c);

		safeswitch ((enum clcq2_ops_e)c)
		{
		case clcq2_nop:
			break;

		case clcq2_move:
			if (move_issued >= MAX_SPLITS)
				return;		// someone is trying to cheat...

			for (checksumIndex = 0, split = cl; split && checksumIndex < move_issued; checksumIndex++)
				split = split->controlled;

			if (cl->protocol == SCP_QUAKE2EX)
			{
				if (move_issued)
					return;	//no dupes.
				lastframe = MSG_ReadLong();
				if (lastframe != split->delta_sequence)
					split->delta_sequence = lastframe;

nextseat:
				checksumIndex = MSG_GetReadCount();
				checksum = (qbyte)MSG_ReadByte ();
			}
			else if (move_issued)
			{
				checksumIndex = -1;
				checksum = 0;
			}
			else
			{
				checksumIndex = MSG_GetReadCount();
				checksum = (qbyte)MSG_ReadByte ();

				lastframe = MSG_ReadLong();
				if (lastframe != split->delta_sequence)
				{
					split->delta_sequence = lastframe;
				}
			}

			MSGQ2_ReadDeltaUsercmd (cl, &nullcmd, &oldest);
			MSGQ2_ReadDeltaUsercmd (cl, &oldest, &oldcmd);
			MSGQ2_ReadDeltaUsercmd (cl, &oldcmd, &newcmd);

			if ( split && split->state == cs_spawned )
			{
				if (checksumIndex != -1)
				{
					// if the checksum fails, ignore the rest of the packet
					calculatedChecksum = Q2COM_BlockSequenceCRCByte(
						net_message.data + checksumIndex + 1,
						MSG_GetReadCount() - checksumIndex - 1,
						seq_hash);

					if (calculatedChecksum != checksum)
					{
						if (SV_ClientMayDPrint(cl))
							Con_DPrintf ("Failed command checksum for %s(%d) (%d != %d)\n",
							cl->name, cl->netchan.incoming_sequence, checksum, calculatedChecksum);
						return;
					}
				}

				if (split->penalties & BAN_CRIPPLED)
				{
					split->lastcmd.forwardmove = 0;	//hmmm.... does this work well enough?
					oldest.forwardmove = 0;
					newcmd.forwardmove = 0;

					split->lastcmd.sidemove = 0;
					oldest.sidemove = 0;
					newcmd.sidemove = 0;

					split->lastcmd.upmove = 0;
					oldest.upmove = 0;
					newcmd.upmove = 0;
				}

				split->q2edict->client->ping = SV_CalcPing (split, false);
				if (!sv.paused)
				{
					if (net_drop < 20)
					{
						while (net_drop > 2)
						{
							SVQ2_ClientThink (split->q2edict, &split->lastcmd);
							net_drop--;
						}
						if (net_drop > 1)
							SVQ2_ClientThink (split->q2edict, &oldest);
						if (net_drop > 0)
							SVQ2_ClientThink (split->q2edict, &oldcmd);
					}
					SVQ2_ClientThink (split->q2edict, &newcmd);
				}

				split->lastcmd = newcmd;
			}
			move_issued++;

			if (cl->protocol == SCP_QUAKE2EX && split->controlled)
			{	//q2ex needs them all upfront.
				split = split->controlled;
				//with each seat having its own private checksum, for some reason.
				goto nextseat;
			}
			break;

		case clcq2_userinfo:
			//FIXME: allows the client to set * keys mid-game.
			s = MSG_ReadString();
			if (msg_badread)
				break;	//FTESurf: cut off, as the stringcmd readers: don't apply part of it, they're about to be dropped
			if (cl->protocol == SCP_QUAKE2EX)
			{
				int seat;
				char useruserinfo[1024];
				for (split = cl, seat = 0; split; split = split->controlled, seat++)
				{
					InfoBuf_FromString_Q2EX(&split->userinfo, s, seat);
					InfoBuf_ToString(&split->userinfo, useruserinfo, sizeof(useruserinfo), NULL, NULL, NULL, NULL, NULL);
					SV_ExtractFromUserinfo(split, true);	//let the server routines know
					ge->ClientUserinfoChanged (split->q2edict, useruserinfo);	//tell the gamecode
				}
			}
			else
			{
				InfoBuf_FromString(&cl->userinfo, s, false);
				SV_ExtractFromUserinfo(cl, true);	//let the server routines know
				ge->ClientUserinfoChanged (cl->q2edict, s);	//tell the gamecode
			}
			break;

		case clcq2_stringcmd:
		case clcq2_stringcmd_seat:
			if (c == clcq2_stringcmd_seat)
				c = MSG_ReadByte();
			else if (cl->protocol == SCP_QUAKE2EX)
				c = MSG_ReadByte()-1;
			else
				c = 0;

			host_client = cl;
			while (c --> 0 && host_client->controlled)
				host_client = host_client->controlled;
			sv_player = host_client->edict;

			//regular stringcmd
			s = MSG_ReadString ();
			if (!msg_badread)	//if it's incomplete then don't run it. they're about to be dropped.
				SV_ExecuteUserCommand (s, false);

			host_client = cl;
			sv_player = cl->edict;

			if (cl->state < cs_connected)
				return;	// disconnect command
			break;

#ifdef VOICECHAT
		case clcq2_voicechat:
			SV_VoiceReadPacket();
			break;
#endif

		case clcq2_bad:
		case clcr1q2_setting:
		case clcr1q2_multimoves:
		safedefault:
			Con_Printf ("SVQ2_ReadClientMessage: unknown command char %i (last was q2clc_%i)\n", c, lc);
			SV_DropClient (cl);
			return;
		}
		lc = c;
	}
}
#endif
#ifdef NQPROT
void SVNQ_ReadClientMove (qboolean forceangle16, qboolean quakeex)
{
	int		i;
	client_frame_t	*frame;
	float timesincelast;

	usercmd_t *from = &host_client->lastcmd;
	usercmd_t cmd;

	frame = &host_client->frameunion.frames[host_client->netchan.incoming_acknowledged & UPDATE_MASK];

	if (quakeex)
		;	//sequence is a separate clc (should have already been sent)
	else if (host_client->protocol == SCP_DARKPLACES7)
		host_client->last_sequence = MSG_ReadLong ();
	else if (host_client->fteprotocolextensions2 & PEXT2_PREDINFO)
	{
		int seq = (unsigned short)MSG_ReadShort ();
		if (seq < (host_client->last_sequence&0xffff))
			host_client->last_sequence += 0x10000;	//wrapped
		host_client->last_sequence = (host_client->last_sequence&0xffff0000) | seq;
	}
	else
		host_client->last_sequence = 0;

	cmd = nullcmd;

	cmd.sequence = host_client->last_sequence;

	//read the time, woo... should be an ack of our serverside time.
	cmd.fservertime = MSG_ReadFloat ();
	if (cmd.fservertime < from->fservertime)
		cmd.fservertime = from->fservertime;
	if (cmd.fservertime > sv.time)
		cmd.fservertime = sv.time;
	if (cmd.fservertime < sv.time - 2)	//if you do lag more than this, you won't get your free time.
		cmd.fservertime = sv.time - 2;
	cmd.servertime = cmd.fservertime*1000;

	if (quakeex)
	{	//I'm guessing this has something to do with splitscreen.
		if (MSG_ReadByte() != 1)
		{
			Con_Printf("Unknown byte wasn't 1\n");
			msg_badread = true;
		}
	}


	//read angles
	for (i=0 ; i<3 ; i++)
	{
		float a;
		if (forceangle16)
			a = MSG_ReadAngle16 ();
		else
			a = MSG_ReadAngle ();

		cmd.angles[i] = ANGLE2SHORT(a);
	}

	// read movement
	cmd.forwardmove = MSG_ReadShort ();
	cmd.sidemove = MSG_ReadShort ();
	cmd.upmove = MSG_ReadShort ();

	// read buttons
	if (host_client->protocol == SCP_DARKPLACES6 || host_client->protocol == SCP_DARKPLACES7)
		cmd.buttons = MSG_ReadLong() | (1u<<31);
	else if (host_client->fteprotocolextensions2 & PEXT2_PRYDONCURSOR)
		cmd.buttons = MSG_ReadLong();
	else
		cmd.buttons = MSG_ReadByte ();

	//impulse...
	cmd.impulse = MSG_ReadByte ();

	//weapon extension
	if (cmd.buttons & (1u<<30))
		cmd.weapon = MSG_ReadLong();
	else
		cmd.weapon = 0;

	if (msg_badread)
		return;	//it's incomplete, so don't save or use it.

	//cursor extension
	if (cmd.buttons & (1u<<31))
		SV_ReadPrydonCursor(&cmd);
	if (msg_badread)
		return;

	//clear out extension buttons that are part of the protocol rather than actual buttons..
	cmd.buttons &= ~((1u<<30)|(1u<<31));

	//figure out ping
	if ((host_client->fteprotocolextensions2 & PEXT2_PREDINFO) && host_client->delta_sequence >= 0 && host_client->delta_sequence == host_client->frameunion.frames[host_client->delta_sequence & UPDATE_MASK].sequence)
		frame->ping_time = realtime - host_client->frameunion.frames[host_client->delta_sequence & UPDATE_MASK].senttime;
	else
		frame->ping_time = sv.time - cmd.fservertime;

	//figure out how far we moved.
	timesincelast = cmd.fservertime - from->fservertime;
	cmd.msec=bound(0, timesincelast*1000, 250);
	frame->move_msecs = timesincelast*1000;

	if (frame->ping_time*1000 > sv_minping.value+1)
	{
		host_client->delay -= 0.001;
		if (host_client->delay < 0)
			host_client->delay = 0;
	}
	if (frame->ping_time*1000 < sv_minping.value)
	{
		host_client->delay += 0.001;
		if (host_client->delay > 1)
			host_client->delay = 1;
	}

	if (host_client->spectator)
	{
		qboolean tracknext = false;
		unsigned int pressed = cmd.buttons & ~from->buttons;
		if ((pressed & BUTTON_ATTACK) && !SV_TourneyTrackOnly(host_client))
		{	//enable/disable tracking
			if (host_client->spec_track)
			{	//disable tracking
				host_client->spec_track = 0;
				host_client->edict->v->goalentity = EDICT_TO_PROG(svprogfuncs, EDICT_NUM_PB(svprogfuncs, 0));
				ClientReliableWrite_Begin(host_client, svc_setview, 4);
				ClientReliableWrite_Entity(host_client, host_client - svs.clients + 1);
			}
			else	//otherwise track the next person, if we can
				tracknext = true;
		}
		if ((pressed & BUTTON_JUMP) && host_client->spec_track)
			tracknext = true;

		if (tracknext)
		{	//track the next player
			for (i = host_client->spec_track+1; i < sv.allocated_client_slots; i++)
			{
				if (SV_CanTrack(host_client, i))
					break;
			}
			//try a previous one instead of disabling
			if (i == sv.allocated_client_slots)
			{
				for (i = 1; i < host_client->spec_track; i++)
				{
					if (SV_CanTrack(host_client, i))
						break;
				}
				if (i >= host_client->spec_track)
					i = 0;
			}

			host_client->spec_track = i;
			host_client->edict->v->goalentity = EDICT_TO_PROG(svprogfuncs, EDICT_NUM_PB(svprogfuncs, i));
			ClientReliableWrite_Begin(host_client, svc_setview, 4);
			ClientReliableWrite_Entity(host_client, i?i:(host_client - svs.clients + 1));

			if (i)
				SV_ClientTPrintf (host_client, PRINT_HIGH, "tracking %s\n", svs.clients[i-1].name);
		}
	}

	SV_Prompt_Input(host_client, &cmd);

	/*host_client->edict->v->v_angle[0] = SHORT2ANGLE(cmd.angles[0]);
	host_client->edict->v->v_angle[1] = SHORT2ANGLE(cmd.angles[1]);
	host_client->edict->v->v_angle[2] = SHORT2ANGLE(cmd.angles[2]);*/

	if (SV_RunFullQCMovement(host_client, &cmd))
	{	//mod provides its own movement logic. this forces independance.
		host_client->msecs -= cmd.msec;
		pr_global_struct->time = sv.world.physicstime;
		pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, sv_player);
#ifdef VM_Q1
		if (svs.gametype == GT_Q1QVM)
			Q1QVM_PostThink();
		else
#endif
		{
			if (pr_global_struct->PlayerPostThink)
				PR_ExecuteProgram (svprogfuncs, pr_global_struct->PlayerPostThink);
		}
		host_client->isindependant = true;
	}
	else
	{
		SV_SetEntityButtons(host_client->edict, cmd.buttons);

		if (host_client->last_sequence && !sv_nqplayerphysics.ival && host_client->state == cs_spawned)
		{
			host_frametime = timesincelast;

			host_client->isindependant = true;
			SV_PreRunCmd();
			SV_RunCmd (&cmd, false);
			SV_PostRunCmd();
			cmd.impulse = 0;
			host_client->lastruncmd = sv.time*1000;
		}
		else
		{
			if (!host_client->qex)
				host_client->last_sequence = 0;	//let the client know that prediction is fucked, by not acking any input frames.
			if (cmd.impulse)
				host_client->edict->v->impulse = cmd.impulse;
			host_client->isindependant = false;
		}
	}
	*from = cmd;
}

void SVNQ_ExecuteClientMessage (client_t *cl)
{
	extern cvar_t	sv_listen_dp;
	int		c;
	char	*s;
//	client_frame_t	*frame;
	qboolean forceangle16;

	cl->netchan.outgoing_sequence++;
	cl->netchan.incoming_acknowledged = cl->netchan.outgoing_sequence-1;

	// calc ping time
//	frame = &cl->frameunion.frames[cl->netchan.incoming_acknowledged & UPDATE_MASK];
//	frame->ping_time = -1;

	// make sure the reply sequence number matches the incoming
	// sequence number
//	if (cl->netchan.incoming_sequence >= cl->netchan.outgoing_sequence)
		cl->netchan.outgoing_sequence = cl->netchan.incoming_sequence;
//	else
//		cl->send_message = false;	// don't reply, sequences have slipped

	// save time for ping calculations
//	cl->frameunion.frames[cl->netchan.outgoing_sequence & UPDATE_MASK].senttime = realtime;
//	cl->frameunion.frames[cl->netchan.outgoing_sequence & UPDATE_MASK].ping_time = -1;
//	cl->frameunion.frames[cl->netchan.outgoing_sequence & UPDATE_MASK].move_msecs = -1;
//	cl->frameunion.frames[cl->netchan.outgoing_sequence & UPDATE_MASK].packetsizein = net_message.cursize;
//	cl->frameunion.frames[cl->netchan.outgoing_sequence & UPDATE_MASK].packetsizeout = 0;

	host_client = cl;
	sv_player = host_client->edict;

	// mark time so clients will know how much to predict
	// other players
 	cl->localtime = sv.time;
	while (1)
	{
		if (msg_badread)
		{
			Con_Printf ("SVNQ_ReadClientMessage: badread\n");
			SV_DropClient (cl);
			return;
		}

		c = MSG_ReadByte ();
		if (c == -1)
			break;

		safeswitch (c)
		{
		case clc_disconnect:
			host_client = cl;
			sv_player = cl->edict;
			SV_Drop_f();
			return;
		case clc_nop:
			break;

//		case clc_delta:			//not in NQ
//			cl->delta_sequence = MSG_ReadByte ();
//			break;

		case clcfte_move:
			if (!(cl->fteprotocolextensions2 & PEXT2_VRINPUTS))
			{	//we never agreed to use these.
				msg_badread = true;
				break;
			}
			{
				int seq = (unsigned short)MSG_ReadShort ();

				unsigned int oldservertime = cl->lastcmd.servertime;
				float delay;
				client_frame_t *frame;

				//this is the input sequence that we'll need to ack later (no
				if (seq < (host_client->last_sequence&0xffff))
					host_client->last_sequence += 0x10000;	//wrapped
				host_client->last_sequence = (host_client->last_sequence&0xffff0000) | seq;

				delay = SVFTE_ExecuteClientMove(cl, host_client->last_sequence);

				if (cl->lastsequence_acknowledged>0 && cl->netchan.incoming_sequence-cl->lastsequence_acknowledged<UPDATE_BACKUP)
				{
					frame = &host_client->frameunion.frames[cl->lastsequence_acknowledged & UPDATE_MASK];
					if (frame->ping_time == -1)
						frame->ping_time = (realtime - frame->senttime);
				}
				else
				{
					frame = &host_client->frameunion.frames[cl->netchan.incoming_acknowledged & UPDATE_MASK];
					frame->ping_time = (sv.time - cl->lastcmd.servertime/1000.0);
				}
				frame->move_msecs = cl->lastcmd.servertime - oldservertime;
				if (frame->ping_time*1000 > sv_minping.value+1)
				{
					host_client->delay -= 0.001;
					if (host_client->delay < 0)
						host_client->delay = 0;
				}
				if (frame->ping_time*1000 < sv_minping.value)
				{
					host_client->delay += 0.001;
					if (host_client->delay > 1)
						host_client->delay = 1;
				}
				frame->ping_time -= delay;
			}
			break;
		case clc_move:	//bytes: 16(nq), 19(proquake/fitz), 56(dp7)
			if (cl->state != cs_spawned)
				return;	//shouldn't be sending moves at this point. typically they're stale, left from the previous map. this results in crashes if the protocol is different.

			forceangle16 = false;
			safeswitch(cl->protocol)
			{
			case SCP_FITZ666:
				forceangle16 = true;
				break;
			case SCP_NETQUAKE:
			case SCP_BJP3:
				if (sv_listen_dp.ival)
				{
					unsigned int readcount = MSG_GetReadCount();
					//Hack to work around buggy DP clients that don't reset the proquake hack for the next server
					//this ONLY works because the other clc commands are very unlikely to both be 3 bytes big and sent unreliably
					//aka: DP ProQuake angles hack hack
					//note that if a client then decides to use 16bit angles via this hack then it would be the 'fte dp proquake angles hack hack hack'....
					if (!cl->fteprotocolextensions && !cl->fteprotocolextensions2)
					if ((net_message.cursize-(readcount-1) == 16 &&  cl->proquake_angles_hack) ||
						(net_message.cursize-(readcount-1) == 19 && !cl->proquake_angles_hack))
					{
						cl->proquake_angles_hack ^= 1;
						SV_ClientPrintf(cl, PRINT_HIGH, "Client sent "S_COLOR_RED"wrong"S_COLOR_WHITE" clc_move size, switching to %u-bit angles to try to compensate\n", cl->proquake_angles_hack?16:8);
					}
				}
				forceangle16 = cl->proquake_angles_hack;
				break;
			case SCP_BAD:
			case SCP_QUAKEWORLD:
			case SCP_QUAKE2:
			case SCP_QUAKE2EX:
			case SCP_QUAKE3:
			case SCP_DARKPLACES6:
			case SCP_DARKPLACES7:
			safedefault:
				break;
			}
				
			SVNQ_ReadClientMove (forceangle16, cl->qex);
//			cmd = host_client->lastcmd;
//			SV_ClientThink();
			break;

		case clc_stringcmd:
			s = MSG_ReadString ();
			if (!msg_badread)	//if it's incomplete then don't run it. they're about to be dropped.
				SV_ExecuteUserCommand (s, false);
#ifdef NETPREPARSE
			NPP_Flush();	//flush it just in case there was an error and we stopped preparsing. This is only really needed while debugging.
#endif
			host_client = cl;
			sv_player = cl->edict;
			if (cl->state < cs_connected)
				return;
			break;

		case clcfte_qcrequest:
			SV_ReadQCRequest();

			host_client = cl;
			sv_player = cl->edict;
			if (cl->state < cs_connected)
				return;
			break;

		case clcdp_ackframe:
			cl->delta_sequence = MSG_ReadLong();
			if (cl->delta_sequence == -1 && SV_ResendAllDue(cl))
			{
				unsigned int e;
				if (cl->pendingdeltabits)
					cl->pendingdeltabits[0] = UF_SV_REMOVE;
				if (host_client->pendingcsqcbits)
					for (e = 1; e < host_client->max_net_ents; e++)
						if (host_client->pendingcsqcbits[e] & SENDFLAGS_PRESENT)
							host_client->pendingcsqcbits[e] |= SENDFLAGS_USABLE;
			}
			SV_AckEntityFrame(cl, cl->delta_sequence);
//			if (cl->frameunion.frames[cl->delta_sequence&UPDATE_MASK].sequence == cl->delta_sequence)
//				if (cl->frameunion.frames[cl->delta_sequence&UPDATE_MASK].ping_time < 0)
//					cl->frameunion.frames[cl->delta_sequence&UPDATE_MASK].ping_time = realtime - cl->frameunion.frames[cl->delta_sequence&UPDATE_MASK].senttime;
			break;
		case clcdp_ackdownloaddata:
			SV_DarkPlacesDownloadAck(cl);
			break;

#ifdef VOICECHAT
		case clcfte_voicechat:
			SV_VoiceReadPacket();
			break;
#endif

		case clc_delta://clcqex_sequence:
			host_client->last_sequence = MSG_ReadULEB128();
			break;

		case clc_tmove://clcqex_auth
			//This allows for the client's positions to be slightly wrong, with the client being authoritive instead of the server (within tolerances anyway).
			host_client->last_sequence = MSG_ReadULEB128();
			/*host_client->edict->v->origin[0] =*/ MSG_ReadFloat();
			/*host_client->edict->v->origin[1] =*/ MSG_ReadFloat();
			/*host_client->edict->v->origin[2] =*/ MSG_ReadFloat();
			break;
		safedefault:
			Con_Printf ("SVNQ_ReadClientMessage: unknown command char %i\n", c);
			SV_DropClient (cl);
			return;
		}
	}
}
#endif
/*
==============
SV_UserInit
==============
*/
void SV_UserInit (void)
{
	Cvar_Register (&sv_tas_threads, "FTESurf TAS");	//Patch 1467
#ifdef VOICECHAT
	Cvar_Register (&sv_voip, cvargroup_serverpermissions);
	Cvar_Register (&sv_voip_echo, cvargroup_serverpermissions);
	Cvar_Register (&sv_voip_record, cvargroup_serverpermissions);
#endif
#ifdef SERVERONLY
	Cvar_Register (&cl_rollspeed, "Prediction stuff");
	Cvar_Register (&cl_rollangle, "Prediction stuff");
#endif
	Cvar_Register (&sv_chatfilter, cvargroup_serverpermissions);
	Cvar_Register (&sv_spectalk, cvargroup_servercontrol);
	Cvar_Register (&sv_mapcheck, cvargroup_servercontrol);

	Cvar_Register (&sv_minpitch, cvargroup_servercontrol);
	Cvar_Register (&sv_maxpitch, cvargroup_servercontrol);

	Cvar_Register (&sv_fullredirect, cvargroup_servercontrol);
	Cvar_Register (&sv_antilag, cvargroup_servercontrol);
	Cvar_Register (&sv_antilag_frac, cvargroup_servercontrol);
#ifndef NEWSPEEDCHEATPROT
	Cvar_Register (&sv_cheatpc, cvargroup_servercontrol);
	Cvar_Register (&sv_cheatspeedchecktime, cvargroup_servercontrol);
#endif
	Cvar_Register (&sv_tickparts, cvargroup_servercontrol);	//FTESurf Patch 893
	Cvar_Register (&sv_showpredloss, cvargroup_servercontrol);
	Cvar_Register (&sv_playermodelchecks, cvargroup_servercontrol);

	Cvar_Register (&sv_getrealip, cvargroup_servercontrol);
	Cvar_Register (&sv_realip_kick, cvargroup_servercontrol);
	Cvar_Register (&sv_realiphostname_ipv4, cvargroup_servercontrol);
	Cvar_Register (&sv_realiphostname_ipv6, cvargroup_servercontrol);
	Cvar_Register (&sv_realip_timeout, cvargroup_servercontrol);

	Cvar_Register (&sv_userinfo_keylimit, cvargroup_servercontrol);
	Cvar_Register (&sv_userinfo_bytelimit, cvargroup_servercontrol);

	Cvar_Register (&sv_pushplayers, cvargroup_servercontrol);
	Cvar_Register (&sv_protocol_nq, cvargroup_servercontrol);

	Cvar_Register (&sv_pure, cvargroup_servercontrol);
	Cvar_Register (&sv_floodprotect, cvargroup_servercontrol);
	Cvar_Register (&sv_floodprotect_interval, cvargroup_servercontrol);
	Cvar_Register (&sv_floodprotect_messages, cvargroup_servercontrol);
	Cvar_Register (&sv_clientqc_maxlen, cvargroup_servercontrol);	//FTESurf P2080
	Cvar_Register (&sv_clientqc_bytes, cvargroup_servercontrol);	//FTESurf P2080
	Cvar_Register (&sv_clientqc_bytesrate, cvargroup_servercontrol);	//FTESurf P2080
	Cvar_Register (&sv_clientqc_temps, cvargroup_servercontrol);	//FTESurf P2080
	Cvar_Register (&sv_clientqc_tempsrate, cvargroup_servercontrol);	//FTESurf P2080
	Cvar_Register (&sv_clientqc_ms, cvargroup_servercontrol);	//FTESurf P2080
	Cvar_Register (&sv_clientqc_msrate, cvargroup_servercontrol);	//FTESurf P2080
	Cvar_Register (&sv_clientqc_startshare, cvargroup_servercontrol);	//FTESurf P2080
	Cvar_Register (&sv_clientqc_skips, cvargroup_servercontrol);	//FTESurf P2080
	Cvar_Register (&sv_clientqc_skipsrate, cvargroup_servercontrol);	//FTESurf P2080
	Cvar_Register (&sv_cmdecho_rate, cvargroup_servercontrol);	//FTESurf P1998
	Cvar_Register (&sv_cmdecho_burst, cvargroup_servercontrol);	//FTESurf P1998
	Cvar_Register (&sv_floodprotect_silencetime, cvargroup_servercontrol);
	Cvar_Register (&sv_floodprotect_suicide, cvargroup_servercontrol);
	Cvar_Register (&sv_floodprotect_sendmessage, cvargroup_servercontrol);

	Cvar_Register (&sv_cmdlikercon, cvargroup_serverpermissions);
	Cvar_Register(&cmd_gamecodelevel, "Access controls");
	Cvar_Register(&cmd_allowaccess, "Access controls");

	Cvar_Register (&votelevel, sv_votinggroup);
	Cvar_Register (&voteminimum, sv_votinggroup);
	Cvar_Register (&votepercent, sv_votinggroup);
	Cvar_Register (&votetime, sv_votinggroup);

#ifdef HAVE_LEGACY
	Cvar_Register (&sv_brokenmovetypes, "Backwards compatability");
	Cvar_Register (&pext_ezquake_nochunks, cvargroup_servercontrol);
	Cvar_Register (&pext_ezquake_verfortrans, cvargroup_servercontrol);
#endif
}





























































static vec3_t forward, right, up, wishdir;
static pvec_t *origin, *velocity, *angles;
extern cvar_t sv_accelerate, sv_friction;
static qboolean onground;


/*
==================
SV_UserFriction

==================
*/
static void SV_UserFriction (void)
{
	extern cvar_t sv_stopspeed;
	float	*vel;
	float	speed, newspeed, control;
	vec3_t	start, stop;
	float	friction;
	trace_t	trace;

	vel = velocity;

	speed = sqrt(vel[0]*vel[0] +vel[1]*vel[1]);
	if (!speed)
		return;

// if the leading edge is over a dropoff, increase friction
	start[0] = stop[0] = origin[0] + vel[0]/speed*16;
	start[1] = stop[1] = origin[1] + vel[1]/speed*16;
	start[2] = origin[2] + sv_player->v->mins[2];
	stop[2] = start[2] - 34;

	trace = World_Move (&sv.world, start, vec3_origin, vec3_origin, stop, true, (wedict_t*)sv_player);

	if (trace.fraction == 1.0)
		friction = sv_friction.value*(*pm_edgefriction.string?pm_edgefriction.value:2);
	else
		friction = sv_friction.value;

//	val = GetEdictFieldValue(sv_player, "friction", &frictioncache);
//	if (val && val->_float)
//		friction *= val->_float;

// apply friction
	control = speed < sv_stopspeed.value ? sv_stopspeed.value : speed;
	newspeed = speed - host_frametime*control*friction;

	if (newspeed < 0)
		newspeed = 0;
	newspeed /= speed;

	vel[0] = vel[0] * newspeed;
	vel[1] = vel[1] * newspeed;
	vel[2] = vel[2] * newspeed;
}

static void SV_Accelerate (float wishspeed)
{
	int			i;
	float		addspeed, accelspeed, currentspeed;

	currentspeed = DotProduct (velocity, wishdir);
	addspeed = wishspeed - currentspeed;
	if (addspeed <= 0)
		return;
	accelspeed = sv_accelerate.value*host_frametime*wishspeed;
	if (accelspeed > addspeed)
		accelspeed = addspeed;

	for (i=0 ; i<3 ; i++)
		velocity[i] += accelspeed*wishdir[i];
}

static void SV_AirAccelerate (vec3_t wishveloc, float wishspeed)
{
	int			i;
	float		addspeed, wishspd, accelspeed, currentspeed;

	wishspd = VectorNormalize (wishveloc);
	if (wishspd > 30)
		wishspd = 30;
	currentspeed = DotProduct (velocity, wishveloc);
	addspeed = wishspd - currentspeed;
	if (addspeed <= 0)
		return;
//	accelspeed = sv_accelerate.value * host_frametime;
	accelspeed = sv_accelerate.value*wishspeed * host_frametime;
	if (accelspeed > addspeed)
		accelspeed = addspeed;

	for (i=0 ; i<3 ; i++)
		velocity[i] += accelspeed*wishveloc[i];
}

/*
===================
SV_AirMove

===================
*/
static void SV_AirMove (void)
{
	int			i;
	vec3_t		wishvel;
	float		fmove, smove;
	float scale, maxspeed;
	float wishspeed;

	AngleVectors (sv_player->v->angles, forward, right, up);

	fmove = cmd.forwardmove;
	smove = cmd.sidemove;

// hack to not let you back into teleporter
	if (sv.time < sv_player->v->teleport_time && fmove < 0)
		fmove = 0;

	for (i=0 ; i<3 ; i++)
		wishvel[i] = forward[i]*fmove + right[i]*smove;

	if ( (int)sv_player->v->movetype != MOVETYPE_WALK)
		wishvel[2] = cmd.upmove;
	else
		wishvel[2] = 0;

	VectorCopy (wishvel, wishdir);
	wishspeed = VectorNormalize(wishdir);
//	val = GetEdictFieldValue(sv_player, "scale", &scalecache);
//	if (!val || !val->_float)
		scale = 1;
//	else
//		scale = val->_float;

	maxspeed=sv_player->xv->maxspeed;//FIXME: This isn't fully compatible code...
#ifdef HEXEN2
	if (sv_player->xv->hasted)
		maxspeed*=sv_player->xv->hasted;
#endif

	if (wishspeed > maxspeed*scale)
	{
		VectorScale (wishvel, maxspeed/wishspeed, wishvel);
		wishspeed = maxspeed*scale;
	}

	if ( sv_player->v->movetype == MOVETYPE_NOCLIP)
	{	// noclip
		VectorCopy (wishvel, velocity);
	}
	else if ( onground )
	{
		SV_UserFriction ();
		SV_Accelerate (wishspeed);
	}
	else
	{	// not on ground, so little effect on velocity
		SV_AirAccelerate (wishvel, wishspeed);
	}
}

static void SV_WaterMove (qboolean flymode)
{
	int		i;
	vec3_t	wishvel;
	float	speed, newspeed, wishspeed, addspeed, accelspeed;
	float scale;
	float maxspeed;

//
// user intentions
//
	AngleVectors (sv_player->v->v_angle, forward, right, up);

	for (i=0 ; i<3 ; i++)
		wishvel[i] = forward[i]*cmd.forwardmove + right[i]*cmd.sidemove;

	if (flymode)
		VectorMA(wishvel, cmd.upmove, up, wishvel);
	else if (!cmd.forwardmove && !cmd.sidemove && !cmd.upmove)
		wishvel[2] -= 60;		// drift towards bottom
	else
		wishvel[2] += cmd.upmove;

	wishspeed = Length(wishvel);
//	val = GetEdictFieldValue(sv_player, "scale", &scalecache);
//	if (!val || !val->_float)
		scale = 1;
//	else
//		scale = val->_float;

//	val = GetEdictFieldValue(sv_player, "maxspeed", &maxspeedcache);
//	if (val && val->_float)
//		maxspeed = sv_maxspeed.value*val->_float;
//	else
		maxspeed = host_client->maxspeed;
	if (wishspeed > maxspeed*scale)
	{
		VectorScale (wishvel, maxspeed/wishspeed, wishvel);
		wishspeed = maxspeed*scale;
	}
	if (!flymode)
		wishspeed *= 0.7;

//
// water friction
//
	speed = Length (velocity);
	if (speed)
	{
//		val = GetEdictFieldValue(sv_player, "friction", &frictioncache);
//		if (val&&val->_float)
//			newspeed = speed - host_frametime * speed * sv_friction.value*val->_float;
//		else
			newspeed = speed - host_frametime * speed * sv_friction.value;
		if (newspeed < 0)
			newspeed = 0;
		VectorScale (velocity, newspeed/speed, velocity);
	}
	else
		newspeed = 0;

//
// water acceleration
//
	if (!wishspeed)
		return;

	addspeed = wishspeed - newspeed;
	if (addspeed <= 0)
		return;

	VectorNormalize (wishvel);
	accelspeed = sv_accelerate.value * wishspeed * host_frametime;
	if (accelspeed > addspeed)
		accelspeed = addspeed;

	for (i=0 ; i<3 ; i++)
		velocity[i] += accelspeed * wishvel[i];
}


static void SV_LadderMove (void)
{
	int		i;
	vec3_t	wishvel;
	float	speed, newspeed, wishspeed, addspeed, accelspeed;
	float scale;
	float maxspeed;

//
// user intentions
//
	AngleVectors (sv_player->v->v_angle, forward, right, up);

	for (i=0 ; i<3 ; i++)
		wishvel[i] = forward[i]*cmd.forwardmove + right[i]*cmd.sidemove;
	wishvel[2] += cmd.upmove;

	wishspeed = Length(wishvel);
//	val = GetEdictFieldValue(sv_player, "scale", &scalecache);
//	if (!val || !val->_float)
		scale = 1;
//	else
//		scale = val->_float;

//	val = GetEdictFieldValue(sv_player, "maxspeed", &maxspeedcache);
//	if (val && val->_float)
//		maxspeed = sv_maxspeed.value*val->_float;
//	else
		maxspeed = host_client->maxspeed;
	if (wishspeed > maxspeed*scale)
	{
		VectorScale (wishvel, maxspeed/wishspeed, wishvel);
		wishspeed = maxspeed*scale;
	}
	wishspeed *= 0.7;

//
// water friction
//
	speed = Length (velocity);
	if (speed)
	{
//		val = GetEdictFieldValue(sv_player, "friction", &frictioncache);
//		if (val&&val->_float)
//			newspeed = speed - host_frametime * speed * sv_friction.value*val->_float;
//		else
			newspeed = speed - host_frametime * speed * sv_friction.value;
		if (newspeed < 0)
			newspeed = 0;
		VectorScale (velocity, newspeed/speed, velocity);
	}
	else
		newspeed = 0;

//
// water acceleration
//
	if (!wishspeed)
		return;

	addspeed = wishspeed - newspeed;
	if (addspeed <= 0)
		return;

	VectorNormalize (wishvel);
	accelspeed = sv_accelerate.value * wishspeed * host_frametime;
	if (accelspeed > addspeed)
		accelspeed = addspeed;

	for (i=0 ; i<3 ; i++)
		velocity[i] += accelspeed * wishvel[i];
}

static void SV_WaterJump (void)
{
	if (sv.time > sv_player->v->teleport_time
	|| !sv_player->v->waterlevel)
	{
		sv_player->v->flags = (int)sv_player->v->flags & ~FL_WATERJUMP;
		sv_player->v->teleport_time = 0;
	}
	sv_player->v->velocity[0] = sv_player->v->movedir[0];
	sv_player->v->velocity[1] = sv_player->v->movedir[1];
}



void SV_ClientThink (void)
{
	int i;
	vec3_t		v_angle;

	cmd = host_client->lastcmd;
	sv_player = host_client->edict;

	if (host_client->state && host_client->protocol != SCP_BAD)
	{
		sv_player->xv->movement[0] = cmd.forwardmove;
		sv_player->xv->movement[1] = cmd.sidemove;
		sv_player->xv->movement[2] = cmd.upmove;

		if (!sv_player->v->fixangle)
		{
			sv_player->v->v_angle[0] = SHORT2ANGLE(cmd.angles[0]);
			sv_player->v->v_angle[1] = SHORT2ANGLE(cmd.angles[1]);
			sv_player->v->v_angle[2] = SHORT2ANGLE(cmd.angles[2]);
		}
	}

	SV_SetSSQCInputs(&cmd);

	if (SV_PlayerPhysicsQC && !host_client->spectator)
	{
		pr_global_struct->time = sv.world.physicstime;
		pr_global_struct->self = EDICT_TO_PROG(svprogfuncs, sv_player);
		PR_ExecuteProgram (svprogfuncs, SV_PlayerPhysicsQC);
		return;
	}

	if (sv_player->v->movetype == MOVETYPE_NONE)
		return;

	onground = (int)sv_player->v->flags & FL_ONGROUND;

	origin = sv_player->v->origin;
	velocity = sv_player->v->velocity;

//	DropPunchAngle ();
	for (i = 0; i < 3; i++)
	{
		if (sv_player->xv->punchangle[i] < 0)
		{
			sv_player->xv->punchangle[i] += 10 * host_frametime;
			if (sv_player->xv->punchangle[i] > 0)
				sv_player->xv->punchangle[i] = 0;
		}
		if (sv_player->xv->punchangle[i] > 0)
		{
			sv_player->xv->punchangle[i] -= 10 * host_frametime;
			if (sv_player->xv->punchangle[i] < 0)
				sv_player->xv->punchangle[i] = 0;
		}
	}

//
// if dead, behave differently
//
	if (sv_player->v->health <= 0 && !host_client->spectator)
		return;

//
// angles
// show 1/3 the pitch angle and all the roll angle
	angles = sv_player->v->angles;

	VectorCopy (sv_player->v->v_angle, v_angle);
//	VectorAdd (sv_player->v->v_angle, sv_player->v->punchangle, v_angle);
	//FIXME: gravitydir stuff, the roll value gets destroyed for intents
	angles[ROLL] = V_CalcRoll (angles, velocity)*4;
	if (!sv_player->v->fixangle)
	{
		angles[PITCH] = -v_angle[PITCH]/3;
		angles[YAW] = v_angle[YAW];
	}

	if ( (int)sv_player->v->flags & FL_WATERJUMP )
	{
		SV_WaterJump ();
		return;
	}
//
// walk
//
	if ( (sv_player->v->waterlevel >= 2) && (sv_player->v->movetype != MOVETYPE_NOCLIP) )
		SV_WaterMove (false);
#ifdef HEXEN2
	else if (progstype == PROG_H2 && sv_player->v->movetype == MOVETYPE_FLY)
		SV_WaterMove (true);	//just reuse our swimming code for hexen2's flying (quake tends to deny traction).
#endif
	else if (((int)sv_player->xv->pmove_flags&PMF_LADDER) && (sv_player->v->movetype != MOVETYPE_NOCLIP) )
		SV_LadderMove();
	else
		SV_AirMove ();
}

#endif
