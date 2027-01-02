/*
Copyright (C) 2011 Id Software, Inc.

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

/*

  EXT_CSQC is the 'root' extension
  EXT_CSQC_1 are a collection of additional features to cover omissions in the original spec

  simplecsqc lacks CSQC_UpdateView and has CSQC_DrawHud+CSQC_DrawScores instead.
  if we're running arbitrary csqc, we block things that require too much game interaction...
*/

#ifdef CSQC_DAT

#include "glquake.h"	//evil to include this
#include "r_latewarp.h"
#include "shader.h"

#include "pr_common.h"
#include "snd_vis.h"
#include "com_bih.h"

//FTESurf Patch 1446: r_spikes' per-frame counts (cl_screen.c reads and zeroes them); the times only while r_speeds_timing
unsigned int r_spikes_entnew, r_spikes_entupd, r_spikes_pmoves, r_spikes_qcpmoves;
double r_spikes_entus, r_spikes_predus[3], r_spikes_pmus, r_spikes_hookus;
int r_spikes_physents;

extern usercmd_t cl_pendingcmd[MAX_SPLITS];
extern cvar_t sv_demo_write_csqc;


static pubprogfuncs_t *csqcprogs;

static qboolean csprogs_promiscuous;
static unsigned int csprogs_checksum;
static size_t csprogs_checksize;
static char csprogs_checkname[MAX_QPATH];
qboolean csqc_resortfrags;
world_t csqc_world;

int	csqc_playerseat;	//can be negative.
static playerview_t *csqc_playerview;
qboolean csqc_dp_lastwas3d;	//to emulate DP correctly, we need to track whether drawpic/drawfill or clearscene was called last. blame 515.
#ifndef HAVE_LEGACY
#define csqc_isdarkplaces false	//hopefully this will allow a smart enough compiler to optimise it out cleanly
#else
static qboolean csqc_isdarkplaces;
#endif
static qboolean csqc_nogameaccess;	/*the module is not trusted by the server, so isn't allowed to access origins+stuffcmds+etc*/
static qboolean csqc_singlecheats;	/*single player or cheats active, allowing custom addons*/
static float *csqc_pmove_rampcontact, *csqc_pmove_topspeed;
//FTESurf Patch 1576: connected without cheats, no debugger may change the client's game code -- the ranked
//input report lives there. poke_csqc's own rule, for every other way in (pipe, breakpoints, editor).
qboolean CSQC_DebugAllowed(void)
{
	return csqc_singlecheats || !cls.state;
}
static int CSQC_DebugWriteBlocked(void *ppf)
{
	return ppf && ppf == (void*)csqcprogs && !CSQC_DebugAllowed();
}
static qboolean csqc_mayread;		/*csqc is allowed to ReadByte();*/
static qboolean csqc_worldchanged;	/*make sure any caches are rebuilt properly before the next renderscene*/

static char csqc_printbuffer[8192];

#define CSQCPROGSGROUP "CSQC progs control"
cvar_t	pr_csqc_maxedicts = CVAR("pr_csqc_maxedicts", "65536");	//not tied to protocol nor server. can be set arbitrarily high, except for memory allocations.
cvar_t	pr_csqc_memsize = CVAR("pr_csqc_memsize", "-1");
//FTESurf Patch 2936: takes effect at once, in both directions
static cvar_t	pr_csqc_jit = CVARFD("pr_csqc_jit", "1", CVAR_ARCHIVE|CVAR_NOTFROMSERVER, "Turns the client's game code into machine code as it runs, on 64-bit PCs. Faster. 0 interprets it, as before.");
cvar_t	cl_csqcdebug = CVAR("cl_csqcdebug", "0");	//prints entity numbers which arrive (so I can tell people not to apply it to players...)
static cvar_t	cl_csqc_nodeprecate = CVARAD("cl_csqc_nodeprecate", "0", "dpcompat_nocsqcwarnings", "When set, disables deprecation warnings.");
cvar_t  cl_nocsqc = CVAR("cl_nocsqc", "0");
cvar_t  pr_csqc_coreonerror = CVAR("pr_csqc_coreonerror", "1");
#if defined(NOBUILTINMENUS) && !defined(MENU_DAT)
cvar_t  pr_csqc_formenus = CVARF("pr_csqc_formenus", "1", CVAR_NOSET);
#else
cvar_t  pr_csqc_formenus = CVAR("pr_csqc_formenus", "0");
#endif
static cvar_t	dpcompat_csqcinputeventtypes = CVARD("dpcompat_csqcinputeventtypes", "999999", "Specifies the first csqc input event that the mod does not recognise. This should never have been a thing, but some mods are simply too buggy.");
extern cvar_t dpcompat_stats;
extern cvar_t	in_vraim;

// standard effect cvars/sounds
extern cvar_t r_explosionlight;
extern cvar_t r_ragdoll_timescale;	//nettest: client ragdoll slow-mo/freeze (com_mesh.c)
extern cvar_t r_ragdoll_rate;	//FTESurf Patch 2279: client ragdoll step rate (com_mesh.c)
extern cvar_t r_ragdoll_async;	//FTESurf Patch 2281: client ragdoll steps on a worker thread (com_mesh.c)
#if defined(USERBE) && defined(RAGDOLL)
static void CSQC_RagKick(void);
void CSQC_RagJoin(void);
#endif
extern sfx_t			*cl_sfx_wizhit;
extern sfx_t			*cl_sfx_knighthit;
extern sfx_t			*cl_sfx_tink1;
extern sfx_t			*cl_sfx_ric1;
extern sfx_t			*cl_sfx_ric2;
extern sfx_t			*cl_sfx_ric3;
extern sfx_t			*cl_sfx_r_exp3;

typedef struct {
#define globalfloatdep(name,dep) globalfloat(name)
#define globalfloat(name) float *name;
#define globalint(name) int *name;
#define globaluint(name) unsigned int *name;
#define globaluint64(name) puint64_t *name;
#define globalvector(name) float *name;
#define globalentity(name) int *name;
#define globalstring(name) string_t *name;
#define globalfunction(name,type) func_t name;
//These are the functions the engine will call to, found by name.

	csqcglobals

#undef globalfloat
#undef globalint
#undef globaluint
#undef globaluint64
#undef globalvector
#undef globalentity
#undef globalstring
#undef globalfunction
	float *portal_exitclip_normal, *portal_exitclip_dist;
} csqcglobals_t;
static csqcglobals_t csqcg;

playerview_t csqc_nullview;

static void VARGS CSQC_Abort (const char *format, ...);	//an error occured.
static void cs_set_input_state (usercmd_t *cmd);

//fixme: we should be using entity numbers, not view numbers.
static void CSQC_ChangeLocalPlayer(int seat)
{
	if (seat < 0 || seat >= MAX_SPLITS)
	{
		csqc_playerseat = -1;
		csqc_playerview = &csqc_nullview;
	}
	else
	{
		csqc_playerseat = seat;
		csqc_playerview = &cl.playerview[seat];
	}
	if (csqcg.player_localentnum)
	{
		if (csqc_playerview->viewentity)
			*csqcg.player_localentnum = csqc_playerview->viewentity;
		else if (csqc_playerview->spectator && Cam_TrackNum(csqc_playerview) >= 0)
			*csqcg.player_localentnum = Cam_TrackNum(csqc_playerview) + 1;
		else if (csqc_playerview == &csqc_nullview)
			*csqcg.player_localentnum = 0;
		else
			*csqcg.player_localentnum = csqc_playerview->playernum+1;
	}
	if (csqcg.player_localnum)
		*csqcg.player_localnum = csqc_playerview->playernum;

	if (csqc_nogameaccess)
		return;	//don't give much info otherwise.

	if (csqc_pmove_rampcontact)
		*csqc_pmove_rampcontact = csqc_isdarkplaces ? 0 : csqc_playerview->simrampcontact;
	if (csqc_pmove_topspeed)
		*csqc_pmove_topspeed = csqc_isdarkplaces ? 0 : csqc_playerview->simtopspeed;
	if (csqcg.view_angles)
	{
		csqcg.view_angles[0] = csqc_playerview->viewangles[0];
		csqcg.view_angles[1] = csqc_playerview->viewangles[1];
		csqcg.view_angles[2] = csqc_playerview->viewangles[2];
	}
	if ((unsigned int)seat < MAX_SPLITS)
	{
//		int i;
		usercmd_t *cmd = &cl_pendingcmd[seat];
//		usercmd_t tmp;
//		for (i=0 ; i<3 ; i++)
//			cmd->angles[i] = ((int)(csqc_playerview->viewangles[i]*65536.0/360)&65535);
//		if (!cmd->msec)
//			CL_BaseMove (cmd, seat, cmd->msec, newtime);
//		tmp = *cmd;
//		cmd = &tmp;
//		cmd->msec = (realtime - cl.outframes[(cl.movesequence-1)&UPDATE_MASK].senttime)*1000;
		cs_set_input_state(cmd);

		if (csqcg.pmove_org)
			VectorCopy(csqc_playerview->simorg, csqcg.pmove_org);
		if (csqc_isdarkplaces)
		{	//dp mods tend to require these to be totally unlerped
			if (csqcg.pmove_vel)
				VectorCopy(cl.inframes[cl.validsequence&UPDATE_MASK].playerstate[csqc_playerview->playernum].velocity, csqcg.pmove_vel);
			if (csqcg.pmove_onground)
				*csqcg.pmove_onground = cl.inframes[cl.validsequence&UPDATE_MASK].playerstate[csqc_playerview->playernum].onground;
		}
		else
		{
			if (csqcg.pmove_vel)
				VectorCopy(csqc_playerview->simvel, csqcg.pmove_vel);
			if (csqcg.pmove_onground)
				*csqcg.pmove_onground = csqc_playerview->onground;
		}
	}
}

// Optional read-only exports must be float scalars.
static float *CSQC_FindFloatGlobal(const char *name)
{
	etype_t type = ev_void;
	float *value = (float *)PR_FindGlobal(csqcprogs, name, 0, &type);
	if (!value || (type & 0xfff) != ev_float)
		return NULL;
	*value = 0;
	return value;
}

/*FTESurf Patch 1938: the csprogs' `float latewarp_runack;` -- set by its .view writer once the run's header declares the
  latched r_latewarp, cleared by the engine at every run edge (r_latewarp.c LateWarp_RunLatch). Only QC writes a QC
  global, and an older csprogs has none, so a recorded run is warped only when its own header said so.*/
static float *csqc_latewarpack;
static func_t csqc_consolekeytext;
float *CSQC_LateWarpAck(void)
{
	return csqcprogs ? csqc_latewarpack : NULL;
}
/*FTESurf Patch 2518: the csprogs' `float input_lookheld;`, nonzero while it pins the view (a held save-load key,
  the resume count-in). It eats the mouse there, but r_latewarp reads the raw counts, so it stands aside too.*/
static float *csqc_lookheld;
qboolean CSQC_LookHeld(void)
{
	return csqcprogs && csqc_lookheld && *csqc_lookheld;
}
static void CSQC_FindGlobals(qboolean nofuncs)
{
	static eval_t junk;
	static float csphysicsmode = 0;
	static float dimension_default = 255;
	static vec3_t defaultgravity = {0, 0, -1};
	etype_t typ;
#define globalfloat(name) csqcg.name = (float*)PR_FindGlobal(csqcprogs, #name, 0, NULL);
#define globalint(name) csqcg.name = (int*)PR_FindGlobal(csqcprogs, #name, 0, NULL);
#define globaluint(name) csqcg.name = (unsigned int*)PR_FindGlobal(csqcprogs, #name, 0, NULL);
#define globaluint64(name) csqcg.name = (puint64_t*)PR_FindGlobal(csqcprogs, #name, 0, &typ); if ((typ&0xfff) != ev_uint64 && csqcg.name) {Con_Printf(CON_WARNING"csqc global "#name" wrongly defined as type %i\n", typ&0xfff); csqcg.name = NULL;}
#define globalvector(name) csqcg.name = (float*)PR_FindGlobal(csqcprogs, #name, 0, NULL);
#define globalentity(name) csqcg.name = (int*)PR_FindGlobal(csqcprogs, #name, 0, NULL);
#define globalstring(name) csqcg.name = (string_t*)PR_FindGlobal(csqcprogs, #name, 0, NULL);
#define globalfunction(name,typestr) csqcg.name = nofuncs?0:PR_FindFunction(csqcprogs,#name,PR_ANY);

	csqcglobals

#undef globalfloat
#undef globalint
#undef globaluint
#undef globaluint64
#undef globalvector
#undef globalentity
#undef globalstring
#undef globalfunction

	csqc_pmove_rampcontact = CSQC_FindFloatGlobal("pmove_rampcontact");
	csqc_pmove_topspeed = CSQC_FindFloatGlobal("pmove_topspeed");
	csqcg.predinput_sequence_lo = CSQC_FindFloatGlobal("predinput_sequence_lo");
	csqcg.predinput_sequence_hi = CSQC_FindFloatGlobal("predinput_sequence_hi");
	csqcg.portal_exitclip_normal = (float *)PR_FindGlobal(csqcprogs, "portal_exitclip_normal", 0, &typ);
	if (csqcg.portal_exitclip_normal && (typ & 0xfff) != ev_vector)
		csqcg.portal_exitclip_normal = NULL;
	csqcg.portal_exitclip_dist = (float *)PR_FindGlobal(csqcprogs, "portal_exitclip_dist", 0, &typ);
	if (csqcg.portal_exitclip_dist && (typ & 0xfff) != ev_float)
		csqcg.portal_exitclip_dist = NULL;

#define ensurefloat(name)	do{if (!csqcg.name) csqcg.name = &junk._float;}while(0)
#define ensureint(name)		do{if (!csqcg.name) csqcg.name = &junk._int;  }while(0)
#define ensurevector(name)	do{if (!csqcg.name) csqcg.name = junk._vector;}while(0)
#define ensureentity(name)	do{if (!csqcg.name) csqcg.name = &junk.edict; }while(0)

#define ensureprivfloat(name)	do{if (!csqcg.name) {static pvec_t f; csqcg.name = &f;}}while(0)
#define ensureprivint(name)		do{if (!csqcg.name) {static pint_t i; csqcg.name = &i;}}while(0)
#define ensureprivvector(name)	do{if (!csqcg.name) {static pvec3_t v; csqcg.name = v;}}while(0)
#define ensurepriventity(name)	do{if (!csqcg.name) {static pint_t e; csqcg.name = &e;}}while(0)

	if (csqc_nogameaccess)
	{
		csqcg.CSQC_UpdateView = 0;	//would fail
		csqcg.CSQC_UpdateViewLoading = 0;	//would fail
		csqcg.CSQC_Parse_StuffCmd = 0;	//could block cvar changes, thus allow cheats
		csqcg.CSQC_Parse_SetAngles = 0;	//too evil
		csqcg.CSQC_Input_Frame = 0;	//no aimbot writing
		csqcg.CSQC_Event_Sound = csqcg.CSQC_ServerSound = 0; //no sound snooping
		csqcg.CSQC_Parse_TempEntity = 0; //compat nightmare
		csqcg.view_angles = NULL;
		csqcg.physics_mode = NULL;	//no thinks stuff
		csqcg.pmove_org = NULL;	//can't make aimbots if you don't know where you're aiming from.
		csqcg.pmove_vel = NULL;	//no dead reckoning please
		csqc_pmove_rampcontact = csqc_pmove_topspeed = NULL;
		csqcg.pmove_mins = csqcg.pmove_maxs = csqcg.pmove_jump_held = csqcg.pmove_waterjumptime = csqcg.pmove_onground = NULL; //I just want to kill theses
		csqcg.CSQC_PredictPlayerPreMove = 0;
		csqcg.predinput_apply = csqcg.predinput_origin = csqcg.predinput_velocity = NULL;
		csqcg.predinput_onground = csqcg.predinput_pmtype = csqcg.predinput_forceduck = NULL;
		csqcg.predinput_sequence_lo = csqcg.predinput_sequence_hi = csqcg.predinput_held = NULL;
		csqcg.predinput_entgravity = csqcg.predinput_version = csqcg.predinput_noclipspeed = csqcg.predinput_carry = csqcg.predinput_limit = NULL;
		csqcg.CSQC_PredictGroundVelocity = 0;
		csqcg.predground_active = NULL;
		csqcg.CSQC_PredictPlayerMove = 0;	//FTESurf P335: an untrusted module must not rewrite predicted movement
		csqcg.predmove_org0 = csqcg.predmove_org = csqcg.predmove_vel = csqcg.predmove_basevel = NULL;
		csqcg.predmove_bvfired = csqcg.predmove_offset = NULL;
		csqcg.predmove_bvset = csqcg.predmove_bvsetflag = csqcg.predmove_wasground = NULL;
		csqcg.predmove_onground = csqcg.predmove_pmtype = csqcg.predmove_buttons = csqcg.predmove_fixangle = NULL;
		csqcg.predmove_ticks = csqcg.predmove_viewheight = NULL;
		csqcg.predmove_mins = csqcg.predmove_maxs = csqcg.predmove_anglesnap = csqcg.predmove_cmdangles = NULL;
		csqcg.input_sequence = NULL;
		csqcg.input_angles = csqcg.input_movevalues = csqcg.input_buttons = csqcg.input_impulse = csqcg.input_lightlevel = csqcg.input_servertime = NULL;
		csqcg.input_weapon = NULL;
		csqcg.input_clienttime = csqcg.input_cursor_screen = csqcg.input_cursor_trace_start = csqcg.input_cursor_trace_endpos = csqcg.input_cursor_entitynumber = NULL;
		csqcg.input_head_status = csqcg.input_left_status = csqcg.input_right_status = NULL;
		csqcg.input_head_angles = csqcg.input_left_angles = csqcg.input_right_angles = NULL;
		csqcg.input_head_origin = csqcg.input_left_origin = csqcg.input_right_origin = NULL;
		csqcg.input_head_weapon = csqcg.input_left_weapon = csqcg.input_right_weapon = NULL;
	}
	else if (csqcg.CSQC_UpdateView || csqcg.CSQC_UpdateViewLoading)
	{	//full csqc AND simplecsqc's entry points at the same time are a bad idea that just result in confusion.
		//full csqc mods should just disable engine hud drawing
		csqcg.CSQC_DrawHud = 0;
		csqcg.CSQC_DrawScores = 0;
	}

#ifndef HAVE_LEGACY
	{
		etype_t etype = ev_void;
		if (!csqcg.trace_surfaceflagsi)
			csqcg.trace_surfaceflagsi = (int*)PR_FindGlobal(csqcprogs, "trace_surfaceflags", 0, &etype);
		if (!csqcg.trace_endcontentsi)
			csqcg.trace_endcontentsi = (int*)PR_FindGlobal(csqcprogs, "trace_endcontents", 0, &etype);
	}
#else
	if (!csqcg.trace_surfaceflagsf && !csqcg.trace_surfaceflagsi)
	{
		etype_t etype = ev_void;
		eval_t *v = PR_FindGlobal(csqcprogs, "trace_surfaceflags", 0, &etype);
		if (etype == ev_float)
			csqcg.trace_surfaceflagsf = &v->_float;
		else if (etype == ev_integer)
			csqcg.trace_surfaceflagsi = &v->_int;
	}
	if (!csqcg.trace_endcontentsf && !csqcg.trace_endcontentsi)
	{
		etype_t etype = ev_void;
		eval_t *v = PR_FindGlobal(csqcprogs, "trace_endcontents", 0, &etype);
		if (etype == ev_float)
			csqcg.trace_endcontentsf = &v->_float;
		else if (etype == ev_integer)
			csqcg.trace_endcontentsi = &v->_int;
	}
	ensurefloat(trace_surfaceflagsf);
	ensurefloat(trace_endcontentsf);
#endif

	ensurefloat(trace_allsolid);
	ensurefloat(trace_startsolid);
	ensurefloat(trace_fraction);
	ensurefloat(trace_inwater);
	ensurefloat(trace_inopen);
	ensurevector(trace_endpos);
	ensurevector(trace_plane_normal);
	ensurefloat(trace_plane_dist);
	ensureint(trace_surfaceflagsi);
	ensureint(trace_endcontentsi);
	ensureint(trace_brush_id);
	ensureint(trace_brush_faceid);
	ensureint(trace_surface_id);
	ensureint(trace_bone_id);
	ensureint(trace_triangle_id);
	ensurefloat(trace_networkentity);
	ensureentity(trace_ent);

	ensureprivfloat(clientcommandframe);
	ensureprivfloat(input_timelength);
	ensureprivvector(input_angles);
	ensureprivvector(input_movevalues);
	ensureprivfloat(input_buttons);
//	ensureprivfloat(input_impulse);

	if (csqcg.time)
		*csqcg.time = cl.servertime;
	if (csqcg.cltime)
		*csqcg.cltime = realtime-cl.mapstarttime;

	if (!csqcg.global_gravitydir)
		csqcg.global_gravitydir = defaultgravity;

	CSQC_ChangeLocalPlayer(cl_forceseat.ival?(cl_forceseat.ival - 1) % cl.splitclients:0);

	csqc_world.g.self = csqcg.self;
	csqc_world.g.other = csqcg.other;
	csqc_world.g.force_retouch = (float*)PR_FindGlobal(csqcprogs, "force_retouch", 0, NULL);
	csqc_world.g.physics_mode = csqcg.physics_mode;
	csqc_world.g.frametime = csqcg.frametime;
	csqc_world.g.newmis = (int*)PR_FindGlobal(csqcprogs, "newmis", 0, NULL);
	csqc_world.g.time = csqcg.time;
	csqc_world.g.v_forward = csqcg.v_forward;
	csqc_world.g.v_right = csqcg.v_right;
	csqc_world.g.v_up = csqcg.v_up;
	csqc_world.g.defaultgravitydir = csqcg.global_gravitydir;
	csqc_world.g.drawfont = (float*)PR_FindGlobal(csqcprogs, "drawfont", 0, NULL);
	csqc_world.g.drawfontscale = (float*)PR_FindGlobal(csqcprogs, "drawfontscale", 0, NULL);
	csqc_latewarpack = (float*)PR_FindGlobal(csqcprogs, "latewarp_runack", 0, NULL);	//FTESurf Patch 1938
	csqc_lookheld = (float*)PR_FindGlobal(csqcprogs, "input_lookheld", 0, NULL);	//FTESurf Patch 2518
	csqc_consolekeytext = nofuncs ? 0 : PR_FindFunction(csqcprogs, "CSQC_ConsoleKeyText", PR_ANY);

	if (!csqc_world.g.physics_mode)
	{
		csphysicsmode = csqc_isdarkplaces?1:0;	/*note: dp handles think functions as part of addentity rather than elsewhere. if we're in a compat mode, we don't want to have to duplicate work*/
		csqc_world.g.physics_mode = &csphysicsmode;
	}

	if (!csqcg.dimension_default)
		csqcg.dimension_default = &dimension_default;

	if (csqcg.maxclients)
		*csqcg.maxclients = cl.allocated_client_slots;
}

static void CSQC_InitFields(void)
{	//CHANGING THIS FUNCTION REQUIRES CHANGES TO csqcentvars_t
#define comfieldfloat(name,desc) PR_RegisterFieldVar(csqcprogs, ev_float, #name, (size_t)&((csqcentvars_t*)0)->name, -1);
#define comfieldint(name,desc) PR_RegisterFieldVar(csqcprogs, ev_integer, #name, (size_t)&((csqcentvars_t*)0)->name, -1);
#define comfieldvector(name,desc) PR_RegisterFieldVar(csqcprogs, ev_vector, #name, (size_t)&((csqcentvars_t*)0)->name, -1);
#define comfieldentity(name,desc) PR_RegisterFieldVar(csqcprogs, ev_entity, #name, (size_t)&((csqcentvars_t*)0)->name, -1);
#define comfieldstring(name,desc) PR_RegisterFieldVar(csqcprogs, ev_string, #name, (size_t)&((csqcentvars_t*)0)->name, -1);
#define comfieldfunction(name, typestr,desc) PR_RegisterFieldVar(csqcprogs, ev_function, #name, (size_t)&((csqcentvars_t*)0)->name, -1);
comqcfields
#undef comfieldfloat
#undef comfieldint
#undef comfieldvector
#undef comfieldentity
#undef comfieldstring
#undef comfieldfunction

#ifdef VM_Q1
#define comfieldfloat(name,desc) PR_RegisterFieldVar(csqcprogs, ev_float, #name, sizeof(csqcentvars_t) + (size_t)&((csqcextentvars_t*)0)->name, -1);
#define comfieldint(name,desc) PR_RegisterFieldVar(csqcprogs, ev_integer, #name, sizeof(csqcentvars_t) + (size_t)&((csqcextentvars_t*)0)->name, -1);
#define comfieldvector(name,desc) PR_RegisterFieldVar(csqcprogs, ev_vector, #name, sizeof(csqcentvars_t) + (size_t)&((csqcextentvars_t*)0)->name, -1);
#define comfieldentity(name,desc) PR_RegisterFieldVar(csqcprogs, ev_entity, #name, sizeof(csqcentvars_t) + (size_t)&((csqcextentvars_t*)0)->name, -1);
#define comfieldstring(name,desc) PR_RegisterFieldVar(csqcprogs, ev_string, #name, sizeof(csqcentvars_t) + (size_t)&((csqcextentvars_t*)0)->name, -1);
#define comfieldfunction(name, typestr,desc) PR_RegisterFieldVar(csqcprogs, ev_function, #name, sizeof(csqcentvars_t) + (size_t)&((csqcextentvars_t*)0)->name, -1);
#else
#define comfieldfloat(name,desc) PR_RegisterFieldVar(csqcprogs, ev_float, #name, (size_t)&((csqcentvars_t*)0)->name, -1);
#define comfieldint(name,desc) PR_RegisterFieldVar(csqcprogs, ev_integer, #name, (size_t)&((csqcentvars_t*)0)->name, -1);
#define comfieldvector(name,desc) PR_RegisterFieldVar(csqcprogs, ev_vector, #name, (size_t)&((csqcentvars_t*)0)->name, -1);
#define comfieldentity(name,desc) PR_RegisterFieldVar(csqcprogs, ev_entity, #name, (size_t)&((csqcentvars_t*)0)->name, -1);
#define comfieldstring(name,desc) PR_RegisterFieldVar(csqcprogs, ev_string, #name, (size_t)&((csqcentvars_t*)0)->name, -1);
#define comfieldfunction(name, typestr,desc) PR_RegisterFieldVar(csqcprogs, ev_function, #name, (size_t)&((csqcentvars_t*)0)->name, -1);
#endif
comextqcfields
csqcextfields
#undef fieldfloat
#undef fieldint
#undef fieldvector
#undef fieldentity
#undef fieldstring
#undef fieldfunction

	PR_RegisterFieldVar(csqcprogs, ev_void, NULL, pr_fixbrokenqccarrays.ival, -1);
}

static csqcedict_t **csqcent;
static int maxcsqcentities;

static int csqcentsize;

static const char *csqcmapentitydata;
static void CSQC_EntText_Free(void);
static qboolean csqcmapentitydataloaded;

static unsigned int csqc_deprecated_warned;
#define csqc_deprecated(s) do {if (!csqc_deprecated_warned++){Con_Printf(CON_WARNING"csqc deprecation warning: %s\n", s); PR_StackTrace (prinst, false);}}while(0)

static model_t *CSQC_GetModelForIndex(int index);

static void CS_CheckVelocity(csqcedict_t *ent)
{
}






static void cs_getframestate(csqcedict_t *in, unsigned int rflags, framestate_t *fte_restrict out)
{
	//FTE_CSQC_HALFLIFE_MODELS
#ifdef HALFLIFEMODELS
	out->bonecontrols[0] = in->xv->bonecontrol1;
	out->bonecontrols[1] = in->xv->bonecontrol2;
	out->bonecontrols[2] = in->xv->bonecontrol3;
	out->bonecontrols[3] = in->xv->bonecontrol4;
	out->bonecontrols[4] = in->xv->bonecontrol5;
	out->g[FS_REG].subblendfrac = in->xv->subblendfrac;
	out->g[FS_REG].subblend2frac = in->xv->subblend2frac;
	out->g[FST_BASE].subblendfrac = in->xv->subblendfrac;
	out->g[FST_BASE].subblend2frac = in->xv->subblend2frac;
#endif

	//FTE_CSQC_BASEFRAME
	out->g[FST_BASE].endbone = in->xv->basebone;
	if (out->g[FST_BASE].endbone)
	{	//small optimisation.
		out->g[FST_BASE].endbone -= 1;

		out->g[FST_BASE].frame[0] = in->xv->baseframe;
		out->g[FST_BASE].frame[1] = in->xv->baseframe2;
		out->g[FST_BASE].lerpweight[1] = in->xv->baselerpfrac;
		//out->g[FST_BASE].frame[3] = in->xv->baseframe4;

#if 0//FRAME_BLENDS >= 4
//		out->g[FST_BASE].frame[2] = in->xv->baseframe3;
//		out->g[FST_BASE].lerpweight[2] = in->xv->baselerpfrac3;
//		out->g[FST_BASE].frame[3] = in->xv->baseframe3;
//		out->g[FST_BASE].lerpweight[3] = in->xv->baselerpfrac4;
		out->g[FST_BASE].lerpweight[0] = 1-(out->g[FST_BASE].lerpweight[1]+out->g[FST_BASE].lerpweight[2]+out->g[FST_BASE].lerpweight[3]);
#else
		out->g[FST_BASE].lerpweight[0] = 1-(out->g[FST_BASE].lerpweight[1]);
#endif
		if (rflags & CSQCRF_FRAMETIMESARESTARTTIMES)
		{
			out->g[FST_BASE].frametime[0] = *csqcg.time - in->xv->baseframe1time;
			out->g[FST_BASE].frametime[1] = *csqcg.time - in->xv->baseframe2time;
			//out->g[FST_BASE].frametime[2] = *csqcg.simtime - in->xv->baseframe3time;
			//out->g[FST_BASE].frametime[3] = *csqcg.simtime - in->xv->baseframe4time;
		}
		else
		{
			out->g[FST_BASE].frametime[0] = in->xv->baseframe1time;
			out->g[FST_BASE].frametime[1] = in->xv->baseframe2time;
			//out->g[FST_BASE].frametime[2] = in->xv->baseframe3time;
			//out->g[FST_BASE].frametime[3] = in->xv->baseframe4time;
		}
	}

	//and the normal frames.
	out->g[FS_REG].endbone = 0x7fffffff;
	out->g[FS_REG].frame[0] = in->v->frame;
	out->g[FS_REG].frame[1] = in->xv->frame2;
	out->g[FS_REG].lerpweight[1] = in->xv->lerpfrac;
#if FRAME_BLENDS >= 4
	out->g[FS_REG].frame[2] = in->xv->frame3;
	out->g[FS_REG].lerpweight[2] = in->xv->lerpfrac3;
	out->g[FS_REG].frame[3] = in->xv->frame4;
	out->g[FS_REG].lerpweight[3] = in->xv->lerpfrac4;
	out->g[FS_REG].lerpweight[0] = 1-(out->g[FS_REG].lerpweight[1]+out->g[FS_REG].lerpweight[2]+out->g[FS_REG].lerpweight[3]);
#else
	out->g[FS_REG].lerpweight[0] = 1-(out->g[FS_REG].lerpweight[1]);
#endif
	if ((rflags & CSQCRF_FRAMETIMESARESTARTTIMES) || csqc_isdarkplaces)
	{
		out->g[FS_REG].frametime[0] = *csqcg.time - in->xv->frame1time;
		out->g[FS_REG].frametime[1] = *csqcg.time - in->xv->frame2time;
#if FRAME_BLENDS >= 4
		out->g[FS_REG].frametime[2] = *csqcg.time - in->xv->frame3time;
		out->g[FS_REG].frametime[3] = *csqcg.time - in->xv->frame4time;
#endif
	}
	else
	{
		out->g[FS_REG].frametime[0] = in->xv->frame1time;
		out->g[FS_REG].frametime[1] = in->xv->frame2time;
#if FRAME_BLENDS >= 4
		out->g[FS_REG].frametime[2] = in->xv->frame3time;
		out->g[FS_REG].frametime[3] = in->xv->frame4time;
#endif
	}

	//nettest Patch 155: same reasoning as the SSQC builder in pr_cmds.c - this
	//function fills the struct member by member and several of its callers keep
	//a framestate_t on the stack, so an unwritten member is garbage.  CSQC drives
	//its own animation clock, so the cross-fade gets exactly the value it read
	//before this member existed.
	out->g[FS_REG].seqtime   = out->g[FS_REG].frametime[0];
	out->g[FST_BASE].seqtime = out->g[FST_BASE].frametime[0];


#if defined(SKELETALOBJECTS) || defined(RAGDOLL)
	out->bonecount = 0;
	out->bonestate = NULL;
	if (in->xv->skeletonindex)
		skel_lookup(&csqc_world, in->xv->skeletonindex, out);
#endif
}


static void QCBUILTIN PF_cs_remove (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *ed;

	ed = (csqcedict_t*)G_EDICT(prinst, OFS_PARM0);

	if (ED_ISFREE(ed))
	{
		csqc_deprecated("Tried removing free entity");
		return;
	}

	if (!ed->entnum)
	{
		Con_Printf("Unable to remove the world.\n");
		PR_StackTrace (prinst, false);
		return;
	}
	if (ed->readonly)
	{
		Con_Printf("Entity %i is readonly.\n", ed->entnum);
		return;
	}

	if (pe)
		pe->DelinkTrailstate(&ed->trailstate);
	World_UnlinkEdict((wedict_t*)ed);
	ED_Free (prinst, (void*)ed);
}
static void QCBUILTIN PF_cs_removeinstant (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *ed;

	ed = (csqcedict_t*)G_EDICT(prinst, OFS_PARM0);

	if (ED_ISFREE(ed))
	{
		csqc_deprecated("Tried removing free entity");
		return;
	}

	if (!ed->entnum)
	{
		Con_Printf("Unable to remove the world. Try godmode.\n");
		PR_StackTrace (prinst, false);
		return;
	}
	if (ed->readonly)
	{
		Con_Printf("Entity %i is readonly.\n", ed->entnum);
		return;
	}

	if (pe)
		pe->DelinkTrailstate(&ed->trailstate);
	World_UnlinkEdict((wedict_t*)ed);
	prinst->EntFree(prinst, (void*)ed, true);
}

static void QCBUILTIN PF_cvar (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	cvar_t	*var;
	const char	*str;

	str = PR_GetStringOfs(prinst, OFS_PARM0);

	if (str[0] != 'v' || strncmp(str, "vid_con", 7))
	{	//nearly every call: a thousand a frame
		var = PF_Cvar_FindOrGet (str);
		G_FLOAT(OFS_RETURN) = (var && !(var->flags & CVAR_NOUNSAFEEXPAND)) ? var->value : 0;
	}
	else if (!strcmp(str, "vid_conwidth"))
	{
		if (!csqc_isdarkplaces)	//don't warn when its unfixable...
			csqc_deprecated("vid_conwidth - use (vector)getviewprop(VF_SCREENVSIZE)");
		G_FLOAT(OFS_RETURN) = vid.width;
	}
	else if (!strcmp(str, "vid_conheight"))
	{
		if (!csqc_isdarkplaces)
			csqc_deprecated("vid_conheight - use (vector)getviewprop(VF_SCREENVSIZE)");
		G_FLOAT(OFS_RETURN) = vid.height;
	}
	else
	{
		var = PF_Cvar_FindOrGet (str);
		if (var && !(var->flags & CVAR_NOUNSAFEEXPAND))
			G_FLOAT(OFS_RETURN) = var->value;
		else
			G_FLOAT(OFS_RETURN) = 0;
	}
}

//too specific to the prinst's builtins.
static void QCBUILTIN PF_Fixme (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int binum;
	char fname[MAX_QPATH];
	if (!prinst->GetBuiltinCallInfo(prinst, &binum, fname, sizeof(fname)))
	{
		binum = 0;
		strcpy(fname, "?unknown?");
	}

	Con_Printf("\n");

	prinst->RunError(prinst, "\nBuiltin %i:%s not implemented.\nCSQC is not compatible.", binum, fname);
	PR_BIError (prinst, "bulitin not implemented");
}
static void QCBUILTIN PF_Ignore (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_INT(OFS_RETURN) = 0;
}
static void QCBUILTIN PF_NoCSQC (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int binum;
	char fname[MAX_QPATH];
	if (!prinst->GetBuiltinCallInfo(prinst, &binum, fname, sizeof(fname)))
	{
		binum = 0;
		strcpy(fname, "?unknown?");
	}

	Con_Printf("\n");

	prinst->RunError(prinst, "\nBuiltin %i:%s does not make sense in csqc.\nCSQC is not compatible.", binum, fname);
	PR_BIError (prinst, "bulitin not implemented");
}
static void QCBUILTIN PF_checkbuiltin (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	func_t funcref = G_INT(OFS_PARM0);
	char *funcname = NULL;
	int args;
	int builtinno;
	if (prinst->GetFunctionInfo(prinst, funcref, &args, NULL, &builtinno, funcname, sizeof(funcname)))
	{	//qc defines the function at least. nothing weird there...
		if (builtinno > 0 && builtinno < prinst->parms->numglobalbuiltins)
		{
			if (!prinst->parms->globalbuiltins[builtinno] || prinst->parms->globalbuiltins[builtinno] == PF_Fixme || prinst->parms->globalbuiltins[builtinno] == PF_Ignore || prinst->parms->globalbuiltins[builtinno] == PF_NoCSQC)
				G_FLOAT(OFS_RETURN) = false;	//the builtin with that number isn't defined.
			else
			{
				G_FLOAT(OFS_RETURN) = true;		//its defined, within the sane range, mapped, everything. all looks good.
				//we should probably go through the available builtins and validate that the qc's name matches what would be expected
				//this is really intended more for builtins defined as #0 though, in such cases, mismatched assumptions are impossible.
			}
		}
		else
			G_FLOAT(OFS_RETURN) = false;	//not a valid builtin (#0 builtins get remapped according to the function name)
	}
	else
	{	//not valid somehow.
		G_FLOAT(OFS_RETURN) = false;
	}
}

static void QCBUILTIN PF_cl_cprint (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *str = PF_VarString(prinst, 0, pr_globals);
	if (csqc_playerseat >= 0)
		SCR_CenterPrint(csqc_playerseat, str, true);
}

static void QCBUILTIN PF_cs_makevectors (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (!csqcg.v_forward || !csqcg.v_right || !csqcg.v_up)
		Host_EndGame("PF_makevectors: one of v_forward, v_right or v_up was not defined\n");
	AngleVectors (G_VECTOR(OFS_PARM0), csqcg.v_forward, csqcg.v_right, csqcg.v_up);
}

static int CS_FindModel(const char *name, int *free)
{
	int i;
	const char *fixedname;

	*free = 0;

	if (!name || !*name)
		return 0;

	//FTESurf Patch 2723: a vid_restart while the map is changing leaves no world until the new one arrives
	fixedname = Mod_FixName(name, csqc_world.worldmodel?csqc_world.worldmodel->publicname:NULL);

	for (i = 1; i < MAX_CSMODELS; i++)
	{
		if (!*cl.model_csqcname[i])
		{
			*free = -i;
			break;
		}
		if (!strcmp(cl.model_csqcname[i], fixedname))
			return -i;
	}
	for (i = 1; i < MAX_PRECACHE_MODELS; i++)
	{
		if (!cl.model_name[i])
			break;
		if (!strcmp(cl.model_name[i], name))
			return i;
	}
	return 0;
}

static model_t *CSQC_GetModelForIndex(int index)
{
	if (index == 0)
		return NULL;
	else if (index > 0 && index < MAX_PRECACHE_MODELS)
		return cl.model_precache[index];
	else if (index < 0 && index > -MAX_CSMODELS)
	{
		if (!cl.model_csqcprecache[-index])
			cl.model_csqcprecache[-index] = Mod_ForName(Mod_FixName(cl.model_csqcname[-index], csqc_world.worldmodel?csqc_world.worldmodel->publicname:NULL), MLV_WARN);
		return cl.model_csqcprecache[-index];
	}
	else
		return NULL;
}

static model_t *CSQC_GetModelForName(const char *modelname)
{
	int modelindex, freei;
	if (!modelname && *modelname)
		return NULL;	//zomg, no name
	modelindex = CS_FindModel(modelname, &freei);

	//make sure it has an index.
	if (!modelindex)
	{
		if (!freei)
			Host_EndGame("CSQC ran out of model slots\n");
		Con_DPrintf("Late caching model \"%s\"\n", modelname);
		Q_strncpyz(cl.model_csqcname[-freei], modelname, sizeof(cl.model_csqcname[-freei]));	//allocate a slot now
		modelindex = freei;

		cl.model_csqcprecache[-freei] = NULL;
	}
	return CSQC_GetModelForIndex(modelindex);
}

static float CSQC_PitchScaleForModelIndex(int index)
{
	model_t *mod = CSQC_GetModelForIndex(index);
	if (mod && (mod->type == mod_alias || mod->type == mod_halflife))
		return r_meshpitch.value;	//these are buggy.
	return 1;
}

#ifdef SKELETALOBJECTS
wedict_t *skel_gettaginfo_args (pubprogfuncs_t *prinst, vec3_t axis[3], vec3_t origin, int tagent, int tagnum);
#endif

static qboolean CopyCSQCEdictToEntity(csqcedict_t *fte_restrict in, entity_t *fte_restrict out)
{
	int ival;
	model_t *model;
	unsigned int rflags;
	unsigned int effects;

	ival = in->v->modelindex;
	model = CSQC_GetModelForIndex(ival);
	if (!model)
		return false; //there might be other ent types later as an extension that stop this.

	memset(out, 0, sizeof(*out));
	out->model = model;
	out->pvscache = in->pvsinfo;
	{	//FTESurf Patch 1698: the record where it is drawn this frame, for any rotation and scale: CSQC moves
		//entities by field writes (no relink) and links ignore .scale, so pvsinfo can be stale or too small
		extern qboolean R_EntPVSSource(void);
		if (R_EntPVSSource())
		{
			float sc = in->xv->scale ? fabs(in->xv->scale) : 1;
			float r = (model->radius > 0 ? model->radius : RadiusFromBounds(model->mins, model->maxs)) * sc;
			vec3_t amin, amax;
			int i;
			// A displaced sheet's IQM covers the largest possible tile. Opt in only
			// when the caller supplies a complete, world-aligned render box.
			if (((int)in->xv->renderflags & CSQCRF_PVSBOX) &&
				in->v->mins[0] < in->v->maxs[0] && in->v->mins[1] < in->v->maxs[1] && in->v->mins[2] < in->v->maxs[2])
			{
				VectorAdd(in->v->origin, in->v->mins, amin);
				VectorAdd(in->v->origin, in->v->maxs, amax);
			}
			else for (i = 0; i < 3; i++)
			{
				amin[i] = in->v->origin[i] - r;
				amax[i] = in->v->origin[i] + r;
				if (in->v->absmin[i] <= in->v->absmax[i])
				{	//its link may be bigger (a RF_USEAXIS portal door sized by setsize); stale links only widen it
					amin[i] = min(amin[i], in->v->absmin[i]);
					amax[i] = max(amax[i], in->v->absmax[i]);
				}
			}
			{	//FTESurf Patch 1823 (Patch 1911: kept while its box stays, cl_ents.c)
				extern void CL_FindEntLeafsMemo(int table, unsigned int num, pvscache_t *pc, const vec3_t mins, const vec3_t maxs);
				CL_FindEntLeafsMemo(1, in->entnum, &out->pvscache, amin, amax);
			}
		}
	}

	rflags = in->xv->renderflags;
	if (csqc_isdarkplaces)
		rflags ^= CSQCRF_FRAMETIMESARESTARTTIMES;
	if (rflags)
	{
		rflags = in->xv->renderflags;
		if (rflags & CSQCRF_VIEWMODEL)
		{
			out->flags |= RF_DEPTHHACK|RF_WEAPONMODEL;
			out->pvscache.num_leafs = -1;
		}
		if (rflags & CSQCRF_EXTERNALMODEL)
			out->flags |= RF_EXTERNALMODEL;
		if (rflags & CSQCRF_FIRSTPERSON)
			out->flags |= RF_FIRSTPERSON;
		if (rflags & CSQCRF_DEPTHHACK)
			out->flags |= RF_DEPTHHACK;
		if (rflags & CSQCRF_ADDITIVE)
			out->flags |= RF_ADDITIVE;
		//CSQCRF_USEAXIS is below
		if (rflags & CSQCRF_NOSHADOW)
			out->flags |= RF_NOSHADOW;
		if (rflags & CSQCRF_NOSELFSHADOW)	//nettest: don't RECEIVE the fake-sun shadowmap (still casts) — drives e_noshadowrecv
			out->flags |= RF_NOSHADOWRECV;
		if (rflags & CSQCRF_FPFADE)			//nettest: first-person body — dither away above a height band — drives e_fpfade
			out->flags |= RF_FPFADE;
		if (rflags & CSQCRF_XFLIP)
			out->flags |= RF_XFLIP;
		//CSQCRF_FRAMETIMESARESTARTTIMES is handled by cs_getframestate below

//		if (rflags & CSQCRF_REMOVED)
//			Con_Printf("Warning: CSQCRF_NOAUTOADD is no longer supported\n");
	}

	effects = in->v->effects;
	if (effects & EF_FULLBRIGHT)
		out->flags |= RF_FULLBRIGHT;
	if (effects & NQEF_ADDITIVE)
		out->flags |= RF_ADDITIVE;
	if (effects & EF_NOSHADOW)
		out->flags |= RF_NOSHADOW;
	if (effects & EF_NODEPTHTEST)
		out->flags |= RF_NODEPTHTEST;
	if ((effects & DPEF_NOGUNBOB) && (out->flags & RF_WEAPONMODEL))
		out->flags |= RF_WEAPONMODELNOBOB;

	cs_getframestate(in, rflags, &out->framestate);

	VectorCopy(in->v->origin, out->origin);
	VectorCopy(in->v->oldorigin, out->oldorigin);
	if (in->v->enemy)
	{
		csqcedict_t *ed = (csqcedict_t*)PROG_TO_EDICT(csqcprogs, in->v->enemy);
		VectorSubtract(out->oldorigin, ed->v->oldorigin, out->oldorigin);
	}

	if (rflags & CSQCRF_USEAXIS)
	{
		VectorCopy(csqcg.v_forward, out->axis[0]);
		VectorNegate(csqcg.v_right, out->axis[1]);
		VectorCopy(csqcg.v_up, out->axis[2]);
		out->scale = 1;
	}
	else
	{
		VectorCopy(in->v->angles, out->angles);
		if (model && model->type == mod_alias)
		{
			out->angles[0] *= r_meshpitch.value;
			out->angles[2] *= r_meshroll.value;
		}
		AngleVectors(out->angles, out->axis[0], out->axis[1], out->axis[2]);
		VectorInverse(out->axis[1]);

		if (!in->xv->scale)
			out->scale = 1;
		else
			out->scale = in->xv->scale;
	}

	if (csqc_isdarkplaces && in->xv->tag_entity)
	{
#ifdef SKELETALOBJECTS
		csqcedict_t *p = (csqcedict_t*)skel_gettaginfo_args(csqcprogs, out->axis, out->origin, in->xv->tag_entity, in->xv->tag_index);
		if (p && (int)p->xv->renderflags & CSQCRF_VIEWMODEL)
			out->flags |= RF_DEPTHHACK|RF_WEAPONMODEL;
		out->pvscache = p->pvsinfo; //for the areas.
		out->pvscache.num_leafs = -1;	//make visible globally
#if defined(Q2BSPS) || defined(Q3BSPS) || defined(TERRAIN)
		out->pvscache.headnode = 0;
#endif
#endif
	}

	ival = in->v->colormap;
	out->playerindex = -1;
	if (ival > 0 && ival <= MAX_CLIENTS)
	{
		out->playerindex = ival - 1;
		out->topcolour = cl.players[ival-1].dtopcolor;
		out->bottomcolour = cl.players[ival-1].dbottomcolor;
		if (rflags & CSQCRF_SWAPCOLORS)
		{
			// Some models (notably the Quake remaster player vs. the
			// surf avatar) put the same two ramps on opposite regions.
			out->topcolour = cl.players[ival-1].dbottomcolor;
			out->bottomcolour = cl.players[ival-1].dtopcolor;
		}
	}
	else if (ival /*>= 1024*/)
	{
		//DP COLORMAP extension
		out->topcolour = (ival>>4) & 0x0f;
		out->bottomcolour = ival & 0xf;
	}
	else
	{
		out->topcolour = TOP_DEFAULT;
		out->bottomcolour = BOTTOM_DEFAULT;
	}

	if (!in->xv->colormod[0] && !in->xv->colormod[1] && !in->xv->colormod[2])
		VectorSet(out->shaderRGBAf, 1, 1, 1);
	else
	{
		out->flags |= RF_FORCECOLOURMOD;
		VectorCopy(in->xv->colormod, out->shaderRGBAf);
	}
	if (!in->xv->alpha || in->xv->alpha == 1)
		out->shaderRGBAf[3] = 1.0f;
	else
	{
		out->flags |= RF_TRANSLUCENT;
		out->shaderRGBAf[3] = in->xv->alpha;
	}

	if (!in->xv->glowmod[0] && !in->xv->glowmod[1] && !in->xv->glowmod[2])
		VectorSet(out->glowmod, 1, 1, 1);
	else
		VectorCopy(in->xv->glowmod, out->glowmod);

#ifdef HEXEN2
	out->drawflags = in->xv->drawflags;
	out->abslight = in->xv->abslight;
#endif
	out->skinnum = in->v->skin;
	out->body = in->xv->body;	//nettest Patch 131: HL bodygroup, CSQC side
	out->fatness = in->xv->fatness;
	ival = in->xv->forceshader;
	if (ival >= 1 && ival <= r_numshaders)
		out->forcedshader = r_shaders[(ival-1)];
	else
		out->forcedshader = NULL;
	out->customskin = (in->skinobject<0)?-in->skinobject:in->skinobject;

	if (in->xv->entnum && !in->xv->camera_transform)	//yes, camera_transform is this hacky
		out->keynum = in->xv->entnum;
	else
		out->keynum = -in->entnum;

	return true;
}

const char *CSQC_GetExtraFieldInfo(void *went, char *out, size_t outsize)
{
	csqcedict_t *ent = went;
	char *r = out;
	char *e = out+outsize;
	int i;
	skinfile_t *sk = Mod_LookupSkin((ent->skinobject<0)?-ent->skinobject:ent->skinobject);
	if (sk)
	{
		Q_snprintfz(out, e-out, "skin %s\nrefs %i\n", sk->skinname, sk->refcount);
		out+=strlen(out);
		for (i = 0; i < sk->nummappings; i++)
		{
			Q_snprintfz(out, e-out, "replace \"%s\" \"%s\"\n", sk->mappings[i].surface, sk->mappings[i].shader?sk->mappings[i].shader->name:"NULL SHADER");
			out+=strlen(out);
		}
		for (i = 0; i < MAX_GEOMSETS; i++)
		{
			if (sk->geomset[i])
			{
				Q_snprintfz(out, e-out, "geomset %i %i\n", i, sk->geomset[i]);
				out+=strlen(out);
			}
		}
#ifdef QWSKINS
		if (*sk->qwskinname)
		{
			Q_snprintfz(out, e-out, "qwskin %s\n", sk->qwskinname);
			out+=strlen(out);
		}
		if (sk->q1upper != Q1UNSPECIFIED)
		{
			Q_snprintfz(out, e-out, "q1upper %#x\n", sk->q1upper);
			out+=strlen(out);
		}
		if (sk->q1lower != Q1UNSPECIFIED)
		{
			Q_snprintfz(out, e-out, "q1lower %#x\n", sk->q1lower);
			out+=strlen(out);
		}
#ifdef HEXEN2
		if (sk->h2class != Q1UNSPECIFIED)
		{
			Q_snprintfz(out, e-out, "h2class %i\n", sk->h2class);
			out+=strlen(out);
		}
#endif
#endif

		return r;
	}
	return r==out?NULL:r;
}

static void QCBUILTIN PF_cs_makestatic (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{	//still does a remove.
	csqcedict_t *in = (void*)G_EDICT(prinst, OFS_PARM0);
	entity_t *ent;

	if (cl.num_statics == cl_max_static_entities)
	{
		cl_max_static_entities += 16;
		cl_static_entities = BZ_Realloc(cl_static_entities, sizeof(*cl_static_entities) * cl_max_static_entities);
	}

	ent = &cl_static_entities[cl.num_statics].ent;
	if (CopyCSQCEdictToEntity(in, ent))
	{
		entity_state_t *state = &cl_static_entities[cl.num_statics].state;
		memset(state, 0, sizeof(*state));
		cl_static_entities[cl.num_statics].emit = trailkey_null;
		cl_static_entities[cl.num_statics].mdlidx = in->v->modelindex;
		if (cl.worldmodel && cl.worldmodel->funcs.FindTouchedLeafs)
			cl.worldmodel->funcs.FindTouchedLeafs(cl.worldmodel, &cl_static_entities[cl.num_statics].ent.pvscache, in->v->absmin, in->v->absmax);
		else
			memset(&cl_static_entities[cl.num_statics].ent.pvscache, 0, sizeof(cl_static_entities[cl.num_statics].ent.pvscache));
		cl.num_statics++;

		//rtlights kinda need all this junk
		VectorCopy(ent->origin, state->origin);
		VectorCopy(ent->angles, state->angles);
		state->modelindex = in->v->modelindex;
		state->light[3] = in->xv->light_lev;
		VectorCopy(in->xv->color, state->light);
		state->lightpflags = in->xv->pflags;
		state->lightstyle = in->xv->style;
		state->skinnum = in->v->skin;
	}

	PF_cs_remove(prinst, pr_globals);
}

static void QCBUILTIN PF_R_AddEntity(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *in = (void*)G_EDICT(prinst, OFS_PARM0);
	entity_t ent;
	if (ED_ISFREE(in) || in->entnum == 0)
	{
		csqc_deprecated("Tried drawing a free/removed/world entity\n");
		return;
	}

	if (CopyCSQCEdictToEntity(in, &ent))
	{
		CLQ1_AddShadow(&ent);
		V_AddAxisEntity(&ent);
	}
}

// One posed entity, two complementary half spaces. Compute the cut in
// model space once, so both sides interpolate exactly the same vertices.
static void QCBUILTIN PF_R_AddEntityPortal(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *in = (void*)G_EDICT(prinst, OFS_PARM0);
	entity_t ent;
	vec3_t delta, axes[3];
	int i, j;
	G_FLOAT(OFS_RETURN) = false;
	if (prinst->callargc != 7 || ED_ISFREE(in) || !in->entnum || cl_maxvisedicts - cl_numvisedicts < 2)
		return;
	for (i = 1; i <= 6; i++)
		for (j = 0; j < 3; j++)
			if (!isfinite(G_VECTOR(OFS_PARM0 + i*3)[j]))
				return;
	if (!CopyCSQCEdictToEntity(in, &ent) || !ent.model || ent.model->type != mod_alias)
		return;
	VectorSubtract(ent.origin, G_VECTOR(OFS_PARM1), delta);
	ent.flags |= RF_PORTALSLICE;
	for (i = 0; i < 3; i++)
	{
		ent.portalplane[i] = DotProduct(ent.axis[i], G_VECTOR(OFS_PARM2)) * ent.scale;
		VectorCopy(ent.axis[i], axes[i]);
	}
	ent.portalplane[3] = DotProduct(delta, G_VECTOR(OFS_PARM2));
	V_AddAxisEntity(&ent);
	// The remaining three arguments are the images of world X,Y,Z.
	for (j = 0; j < 3; j++)
	{
		vec3_t row = {G_VECTOR(OFS_PARM4)[j], G_VECTOR(OFS_PARM5)[j], G_VECTOR(OFS_PARM6)[j]};
		ent.origin[j] = G_VECTOR(OFS_PARM3)[j] + DotProduct(delta, row);
		for (i = 0; i < 3; i++)
			ent.axis[i][j] = DotProduct(axes[i], row);
	}
	for (i = 0; i < 4; i++)
		ent.portalplane[i] = -ent.portalplane[i];
	ent.pvscache.num_leafs = -1;
	V_AddAxisEntity(&ent);
	G_FLOAT(OFS_RETURN) = true;
}

static void QCBUILTIN PF_R_AddEntityLighting(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *in = (void*)G_EDICT(prinst, OFS_PARM0);
	entity_t ent;
	if (ED_ISFREE(in) || in->entnum == 0)
	{
		csqc_deprecated("Tried drawing a free/removed/world entity\n");
		return;
	}

	if (CopyCSQCEdictToEntity(in, &ent))
	{
		ent.light_known = true;
		VectorCopy(G_VECTOR(OFS_PARM1), ent.light_dir);
		VectorCopy(G_VECTOR(OFS_PARM2), ent.light_avg);
		VectorCopy(G_VECTOR(OFS_PARM3), ent.light_range);

		CLQ1_AddShadow(&ent);
		V_AddAxisEntity(&ent);
	}
}

/*Lighting-only draw API for ordinary models. The affine columns transform the engine's
  existing origin+24Z sample, not the entity. This does not specify Source's closed
  renderer consumer point, origin/offset precedence, or dynamic-light policy. QC owns
  helper matrices/references and chooses ONE builtin; weapons return 0 for fallback.*/
static void PF_R_AddEntityLightingPoint(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals, qboolean relative)
{
	csqcedict_t *in = (void*)G_EDICT(prinst, OFS_PARM0);
	entity_t ent;
	vec3_t point, base;
	int i, j;
	G_FLOAT(OFS_RETURN) = 0;
	if (ED_ISFREE(in) || in->entnum == 0)
	{
		csqc_deprecated("Tried drawing a free/removed/world entity\n");
		return;
	}
	for (i = 0; i < (relative ? 4 : 1); i++)
		for (j = 0; j < 3; j++)
			if (!isfinite(G_VECTOR(OFS_PARM1 + i*3)[j]))
				return;
	//V_AddAxisEntity silently drops a full list; success must mean actually submitted.
	if (cl_numvisedicts == cl_maxvisedicts)
		return;
	if (!CopyCSQCEdictToEntity(in, &ent) || (ent.flags & RF_WEAPONMODEL))
		return;
	if (relative)
	{
		VectorCopy(ent.origin, base);
		base[2] += 24;
		for (i = 0; i < 3; i++)
			point[i] = G_VECTOR(OFS_PARM1)[i] +
				G_VECTOR(OFS_PARM2)[i]*base[0] +
				G_VECTOR(OFS_PARM3)[i]*base[1] +
				G_VECTOR(OFS_PARM4)[i]*base[2];
	}
	else
		VectorCopy(G_VECTOR(OFS_PARM1), point);
	for (i = 0; i < 3; i++)
		if (!isfinite(point[i]))
			return;
	VectorCopy(point, ent.light_samplepoint);
	ent.light_known = MODEL_LIGHT_PENDING_POINT;
	CLQ1_AddShadow(&ent);
	V_AddAxisEntity(&ent);
	G_FLOAT(OFS_RETURN) = 1;
}

static void QCBUILTIN PF_R_AddEntityLightingOrigin(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	PF_R_AddEntityLightingPoint(prinst, pr_globals, false);
}

static void QCBUILTIN PF_R_AddEntityLightingOffset(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	PF_R_AddEntityLightingPoint(prinst, pr_globals, true);
}

static void QCBUILTIN PF_R_RemoveEntity(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *in = (void*)G_EDICT(prinst, OFS_PARM0);
	int keynum, i;
	if (ED_ISFREE(in) || in->entnum == 0)
	{
		csqc_deprecated("Tried drawing a free/removed/world entity\n");
		return;
	}

	//work out the internal key that relates to the given ent. we'll remove all ents with the same key.
	if (in->xv->entnum && !in->xv->camera_transform)	//yes, camera_transform is this hacky
		keynum = in->xv->entnum;
	else
		keynum = -in->entnum;

	for (i = 0; i < cl_numvisedicts; )
	{
		if (cl_visedicts[i].keynum == keynum)
		{
			cl_numvisedicts--;
			memmove(&cl_visedicts[i], &cl_visedicts[i+1], sizeof(*cl_visedicts)*(cl_numvisedicts-i));
		}
		else
			i++;
	}
}
void CL_AddDecal(shader_t *shader, vec3_t origin, vec3_t up, vec3_t side, vec3_t rgbvalue, float alphavalue, float aspect);
static void QCBUILTIN PF_R_AddDecal(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	shader_t *shader = R_RegisterShader(PR_GetStringOfs(prinst, OFS_PARM0), SUF_NONE, 
		"{\n"
			"polygonOffset\n"
			"surfaceparms nodlight\n"
			"{\n"
				"map $diffuse\n"
				"rgbgen vertex\n"
				"alphagen vertex\n"
				"blendfunc gl_one gl_one_minus_src_alpha\n"
			"}\n"
		"}\n");
	float *org = G_VECTOR(OFS_PARM1);
	float *up = G_VECTOR(OFS_PARM2);
	float *side = G_VECTOR(OFS_PARM3);
	float *rgb = G_VECTOR(OFS_PARM4);
	float alpha = G_FLOAT(OFS_PARM5);
	float aspect = (prinst->callargc > 6) ? G_FLOAT(OFS_PARM6) : 1;	//nettest: optional width/height (default 1 = square)
	if (shader)
		CL_AddDecal(shader, org, up, side, rgb, alpha, aspect);
}

static void QCBUILTIN PF_R_PrecacheDecal(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *name = PR_GetStringOfs(prinst, OFS_PARM0);
	// Match CL_ClipPersistDecal's shader registration (not the 2D pic path).
	// Wait on the texture here, at feature setup, not on the first impact.
	shader_t *shader = *name ? R_RegisterShader(name, SUF_NONE, NULL) : NULL;
	G_FLOAT(OFS_RETURN) = R_GetShaderSizes(shader, NULL, NULL, true) > 0;
}

//nettest: persistent lit decals — clip once + cache (with lightmap), re-render cheaply each frame.
//adddecal_static returns a handle for removedecal/updatedecal; -1 = failed (QC falls back to adddecal).
static void QCBUILTIN PF_R_AddDecalStatic(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{	//float(string shader, vector org, vector up, vector side, vector rgb,
	//      optional vector alpha_aspect_life, optional vector srange, optional vector trange)
	//
	//nettest: alpha, aspect and lifetime share ONE vector, and that is not tidiness -- it is the
	//parameter budget. A builtin can be handed at most 8 arguments: the call opcodes stop at OP_CALL8
	//(engine/qclib/pr_comp.h:119), so a ninth is neither passed nor counted -- prinst->callargc reads
	//8 no matter how many the QC wrote, and reading past OFS_PARM7 returns whatever globals happen to
	//sit there. Measured, not assumed: a 10-argument call built without a warning and arrived as
	//"argc 8" with both extra vectors missing. So the texture range, which needs four floats, can only
	//exist if three scalars give up two slots between them.
	const char *shadername = PR_GetStringOfs(prinst, OFS_PARM0);
	float *org = G_VECTOR(OFS_PARM1);
	float *up = G_VECTOR(OFS_PARM2);
	float *side = G_VECTOR(OFS_PARM3);
	float *rgb = G_VECTOR(OFS_PARM4);
	float *aal = (prinst->callargc > 5) ? G_VECTOR(OFS_PARM5) : NULL;
	float alpha    = aal ? aal[0] : 1;
	float aspect   = (aal && aal[1]) ? aal[1] : 1;
	float lifetime = aal ? aal[2] : 0;
	//The texture range mapped across the footprint, as (s0,s1,_) and (t0,t1,_). Omitted means 0..1 on
	//both axes, which is what the footprint always mapped before this existed. It is the only way to
	//express a mirrored image (s1 < s0) -- the projection frame is a fixed proper rotation, so no
	//choice of up/side can reflect -- or a texture that repeats or shows only a sub-rectangle.
	vec4_t texrange;
	unsigned int clipflags = 0;
	if (prinst->callargc > 7)
	{
		float *sr = G_VECTOR(OFS_PARM6), *tr = G_VECTOR(OFS_PARM7);
		Vector4Set(texrange, sr[0], sr[1], tr[0], tr[1]);
		clipflags = (unsigned int)sr[2];	//FTESurf Patch 772: PDC_*; older engines ignore srange's third figure
	}
	else
		Vector4Set(texrange, 0, 1, 0, 1);
	if (developer.ival >= 2)
		Con_DPrintf("adddecal_static \"%s\": argc %i alpha %g aspect %g life %g texrange s %g..%g t %g..%g\n",
					shadername, prinst->callargc, alpha, aspect, lifetime,
					texrange[0], texrange[1], texrange[2], texrange[3]);
	G_FLOAT(OFS_RETURN) = CL_AddPersistentDecal(shadername, org, up, side, rgb, alpha, aspect, lifetime, texrange, clipflags);
}
static void QCBUILTIN PF_R_DecalAlive(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = CL_PersistentDecalAlive((int)G_FLOAT(OFS_PARM0));
}
static void QCBUILTIN PF_R_KeepDecal(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	CL_KeepPersistentDecal((int)G_FLOAT(OFS_PARM0));
}
static void QCBUILTIN PF_R_RemoveDecal(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{	//void(float handle)
	CL_RemovePersistentDecal((int)G_FLOAT(OFS_PARM0));
}
static void QCBUILTIN PF_R_UpdateDecal(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{	//void(float handle, vector rgb, float alpha)
	CL_UpdatePersistentDecal((int)G_FLOAT(OFS_PARM0), G_VECTOR(OFS_PARM1), G_FLOAT(OFS_PARM2));
}

static void QCBUILTIN PF_R_DynamicLight_Set(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *s;
	dlight_t *l;
	size_t lno = G_FLOAT(OFS_PARM0);
	int field = G_FLOAT(OFS_PARM1);
	while (lno >= cl_maxdlights)
	{
		if (lno > 1000)
			return;
		CL_AllocSlight();
	}
	l = cl_dlights+lno;
	switch (field)
	{
	case lfield_origin:
		VectorCopy(G_VECTOR(OFS_PARM2), l->origin);
		l->rebuildcache = true;
		break;
	case lfield_colour:
		VectorCopy(G_VECTOR(OFS_PARM2), l->color);
		break;
	case lfield_radius:
		l->radius = G_FLOAT(OFS_PARM2);
		l->rebuildcache = true;
		if (lno >= rtlights_max)
			rtlights_max = lno+1;
		break;
	case lfield_flags:
		l->flags = G_FLOAT(OFS_PARM2);
		l->rebuildcache = true;
		break;
	case lfield_style:
		l->style = G_FLOAT(OFS_PARM2);
		break;
	case lfield_angles:
		VectorCopy(G_VECTOR(OFS_PARM2), l->angles);
		AngleVectors(l->angles, l->axis[0], l->axis[1], l->axis[2]);
		VectorInverse(l->axis[1]);
		break;
	case lfield_fov:
		l->fov = G_FLOAT(OFS_PARM2);
		break;
	case lfield_nearclip:
		l->nearclip = G_FLOAT(OFS_PARM2);
		break;
	case lfield_corona:
		l->corona = G_FLOAT(OFS_PARM2);
		break;
	case lfield_coronascale:
		l->coronascale = G_FLOAT(OFS_PARM2);
		break;
	case lfield_cubemapname:
		s = PR_GetStringOfs(prinst, OFS_PARM2);
		Q_strncpyz(l->cubemapname, s, sizeof(l->cubemapname));
		if (*l->cubemapname)
			l->cubetexture = R_LoadReplacementTexture(l->cubemapname, "", IF_TEXTYPE_CUBE, NULL, 0, 0, TF_INVALID);
		else
			l->cubetexture = r_nulltex;
		break;
#ifdef RTLIGHTS
	case lfield_stylestring:
		s = PR_GetStringOfs(prinst, OFS_PARM2);
		Z_Free(l->customstyle);
		l->customstyle = (s&&*s)?Z_StrDup(s):NULL;
		break;
	case lfield_ambientscale:
		l->lightcolourscales[0] = G_FLOAT(OFS_PARM2);
		break;
	case lfield_diffusescale:
		l->lightcolourscales[1] = G_FLOAT(OFS_PARM2);
		break;
	case lfield_specularscale:
		l->lightcolourscales[2] = G_FLOAT(OFS_PARM2);
		break;
	case lfield_rotation:
		l->rotation[0] = G_FLOAT(OFS_PARM2+0);
		l->rotation[1] = G_FLOAT(OFS_PARM2+1);
		l->rotation[2] = G_FLOAT(OFS_PARM2+2);
		break;
#endif
	case lfield_dietime:
		l->die = G_FLOAT(OFS_PARM2);
		break;
	case lfield_rgbdecay:
		l->channelfade[0] = G_FLOAT(OFS_PARM2+0);
		l->channelfade[1] = G_FLOAT(OFS_PARM2+1);
		l->channelfade[2] = G_FLOAT(OFS_PARM2+2);
		break;
	case lfield_radiusdecay:
		l->decay = G_FLOAT(OFS_PARM2);
		break;
	case lfield_owner:
		{
			csqcedict_t *ed = (csqcedict_t*)G_EDICT(prinst, OFS_PARM2);
			if (ed->xv->entnum > 0)
				l->key = ed->xv->entnum;	//attach it to the indicated ssqc ent.
			else
				l->key = -ed->entnum;		//use the csqc index for it.
		}
		break;
	default:
		break;
	}
}
static void QCBUILTIN PF_R_DynamicLight_Get(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	dlight_t *l;
	unsigned int lno = G_FLOAT(OFS_PARM0);
	enum lightfield_e field = G_FLOAT(OFS_PARM1);
	if (lno >= rtlights_max)
	{
		if ((int)field == -1)
			G_FLOAT(OFS_RETURN) = rtlights_max;
		else
			G_INT(OFS_RETURN) = 0;
		return;
	}
	l = cl_dlights+lno;
	switch (field)
	{
	case lfield_origin:
		VectorCopy(l->origin, G_VECTOR(OFS_RETURN));
		break;
	case lfield_colour:
		VectorCopy(l->color, G_VECTOR(OFS_RETURN));
		break;
	case lfield_radius:
		G_FLOAT(OFS_RETURN) = l->radius;
		break;
	case lfield_flags:
		G_FLOAT(OFS_RETURN) = l->flags;
		break;
	case lfield_style:
		G_FLOAT(OFS_RETURN) = l->style;
		break;
	case lfield_angles:
		VectorCopy(l->angles, G_VECTOR(OFS_RETURN));
		break;
	case lfield_fov:
		G_FLOAT(OFS_RETURN) = l->fov;
		break;
	case lfield_nearclip:
		G_FLOAT(OFS_PARM2) = l->nearclip;
		break;
	case lfield_corona:
		G_FLOAT(OFS_RETURN) = l->corona;
		break;
	case lfield_coronascale:
		G_FLOAT(OFS_RETURN) = l->coronascale;
		break;
	case lfield_cubemapname:
		RETURN_TSTRING(l->cubemapname);
		break;
#ifdef RTLIGHTS
	case lfield_stylestring:
		if (l->customstyle)
			RETURN_TSTRING(l->customstyle);
		else
			RETURN_TSTRING("");
		break;
	case lfield_ambientscale:
		G_FLOAT(OFS_RETURN) = l->lightcolourscales[0];
		break;
	case lfield_diffusescale:
		G_FLOAT(OFS_RETURN) = l->lightcolourscales[1];
		break;
	case lfield_specularscale:
		G_FLOAT(OFS_RETURN) = l->lightcolourscales[2];
		break;
	case lfield_rotation:
		G_FLOAT(OFS_RETURN+0) = l->rotation[0];
		G_FLOAT(OFS_RETURN+1) = l->rotation[1];
		G_FLOAT(OFS_RETURN+2) = l->rotation[2];
		break;
#endif
	case lfield_dietime:
		G_FLOAT(OFS_RETURN) = l->die;
		break;
	case lfield_rgbdecay:
		G_FLOAT(OFS_RETURN+0) = l->channelfade[0];
		G_FLOAT(OFS_RETURN+1) = l->channelfade[1];
		G_FLOAT(OFS_RETURN+2) = l->channelfade[2];
		break;
	case lfield_radiusdecay:
		G_FLOAT(OFS_RETURN) = l->decay;
		break;

	case lfield_owner:
		if (l->key < 0 && -l->key < prinst->edicttable_length && prinst->edicttable[-l->key])	//csqc ent
			RETURN_EDICT(prinst, prinst->edicttable[-l->key]);
		else if (l->key > 0 && l->key < maxcsqcentities && csqcent[l->key]) 	//ssqc ent
			RETURN_EDICT(prinst, csqcent[l->key]);
		else
			RETURN_EDICT(prinst, prinst->edicttable[0]);	//probably an ssqc ent not known to the csqc, so we can't report this info.
		break;
	default:
		G_INT(OFS_RETURN) = 0;
		break;
	}
}

static void PF_R_DynamicLight_AddInternal(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals, qboolean isstatic)
{
	float *org = G_VECTOR(OFS_PARM0);
	float radius = G_FLOAT(OFS_PARM1);
	float *rgb = G_VECTOR(OFS_PARM2);
	float style = (prinst->callargc > 3)?G_FLOAT(OFS_PARM3):0;
	const char *cubemapname = (prinst->callargc > 4)?PR_GetStringOfs(prinst, OFS_PARM4):"";
	int pflags = (prinst->callargc > 5)?G_FLOAT(OFS_PARM5):PFLAGS_CORONA;

#ifdef RTLIGHTS
//	float *ambientdiffusespec = (prinst->callargc > 5)?{0,1,1}:G_VECTOR(OFS_PARM6);
//	fov, orientation, corona, coronascale, rotation, die, etc, just use dynamiclight_set
#endif

	wedict_t *self;
	dlight_t *dl;
	int dlkey;
	
	if (prinst == csqc_world.progs)
	{
		self = PROG_TO_WEDICT(prinst, *csqcg.self);
		dlkey = VectorCompare(self->v->origin, org)?-self->entnum:0;
	}
	else
		dlkey = 0;

	if (isstatic)
	{
		dl = CL_AllocSlight();
		dl->die = 0;
		dl->flags = LFLAG_NORMALMODE|LFLAG_REALTIMEMODE;
	}
	else
	{
		dl = CL_AllocDlight(dlkey);
		dl->die = cl.time - 0.1;
		dl->flags = LFLAG_DYNAMIC;
	}

	VectorCopy(org, dl->origin);
	dl->radius = radius;
	VectorCopy(rgb, dl->color);

	if (*dl->cubemapname)
	{
		VectorCopy(csqcg.v_forward,	dl->axis[0]);
		VectorCopy(csqcg.v_right,		dl->axis[1]);
		VectorCopy(csqcg.v_up,		dl->axis[2]);
	}

	if (pflags & PFLAGS_NOSHADOW)
		dl->flags |= LFLAG_NOSHADOWS;
	if (pflags & PFLAGS_CORONA)
		dl->corona = 1;
	else
		dl->corona = 0;
	dl->style = style;
	Q_strncpyz(dl->cubemapname, cubemapname, sizeof(dl->cubemapname));
	if (*dl->cubemapname)
		dl->cubetexture = R_LoadReplacementTexture(dl->cubemapname, "", IF_TEXTYPE_CUBE, NULL, 0, 0, TF_INVALID);
	else
		dl->cubetexture = r_nulltex;

	G_FLOAT(OFS_RETURN) = dl - cl_dlights;
}

void QCBUILTIN PF_R_DynamicLight_AddStatic(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	PF_R_DynamicLight_AddInternal(prinst, pr_globals, true);
}
void QCBUILTIN PF_R_DynamicLight_AddDynamic(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	PF_R_DynamicLight_AddInternal(prinst, pr_globals, false);
}

//nettest: interactive water ripples.  QC spawns an expanding ring at a world point (a splash, a
//bullet hitting water, a prop dropping in, a player wading); the renderer's DEFORMV_RIPPLE deform
//sums it onto the tessellated liquid surface.  No-op unless r_waterripple_react > 0.
//void(vector org, float amplitude, [float size, float speed, float lifetime]) addwaterripple
void QCBUILTIN PF_cs_addwaterripple(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *org      = G_VECTOR(OFS_PARM0);
	float amplitude = G_FLOAT(OFS_PARM1);
	float size      = (prinst->callargc > 2)?G_FLOAT(OFS_PARM2):16;
	float speed     = (prinst->callargc > 3)?G_FLOAT(OFS_PARM3):60;
	float lifetime  = (prinst->callargc > 4)?G_FLOAT(OFS_PARM4):1.5;
	R_AddWaterRipple(org, amplitude, size, speed, lifetime);
}

//P1345: loaded geometry only; never late-load a decorative CSQC model to classify it.
static qboolean CSQC_OverviewBrush(csqcedict_t *ent)
{
	int index = ent->v->modelindex;
	model_t *model = NULL;
	if (index > 0 && index < MAX_PRECACHE_MODELS)
		model = cl.model_precache[index];
	else if (index < 0 && index > -MAX_CSMODELS)
		model = cl.model_csqcprecache[-index];
	return model && model->loadstate == MLS_LOADED && model->type == mod_brush;
}

static void QCBUILTIN PF_R_AddEntityMask(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int mask = G_FLOAT(OFS_PARM0);
	qboolean worldonly = Surf_WorldOnlyView(csqc_playerview);
	csqcedict_t *ent;
	entity_t rent;
	int e;
	int maxe;

	int oldself = *csqcg.self;
	r_refdef.flags &= ~RDF_WORLDONLY;
	if (worldonly)
		r_refdef.flags |= RDF_WORLDONLY;
	RSpeedMark();
	prinst->ProfileExclude(prinst, true);	//FTESurf Patch 800: "entity setup" is World's; predraw QC still counts

	if (cl.worldmodel)
	{
		if (mask & MASK_DELTA)
		{
#ifdef Q2CLIENT
			if (cls.protocol == CP_QUAKE2)
				CLQ2_AddEntities();
			else
#endif
			{
				if (!worldonly)
					CL_LinkPlayers ();
				CL_LinkPacketEntities ();
			}
		}
	}

	if (csqc_isdarkplaces)
	{
		//hopelessly inefficient version for compat with DP.
		maxe = *prinst->parms->num_edicts;
		for (e=1; e < maxe; e++)
		{
			ent = (void*)EDICT_NUM_PB(prinst, e);
			if (ED_ISFREE(ent))
				continue;
			if (ent->v->think)
			{
				WPhys_RunThink (&csqc_world, (wedict_t*)ent);
				if (ED_ISFREE(ent))
					continue;
			}
			if (worldonly && !CSQC_OverviewBrush(ent))
				continue;
			if (!worldonly && ent->xv->predraw)
			{
				*csqcg.self = EDICT_TO_PROG(prinst, (void*)ent);
				PR_ExecuteProgram(prinst, ent->xv->predraw);
				if (ED_ISFREE(ent))
					continue;	//bummer...
			}
			if ((int)ent->xv->drawmask & mask)
			{
				if (CopyCSQCEdictToEntity(ent, &rent))
				{
					CLQ1_AddShadow(&rent);
					V_AddAxisEntity(&rent);
				}
			}
		}
	}
	else
	{
		maxe = *prinst->parms->num_edicts;
		for (e=1; e < maxe; e++)
		{
			ent = (void*)EDICT_NUM_PB(prinst, e);
			if (ED_ISFREE(ent))
				continue;
			if (worldonly && !CSQC_OverviewBrush(ent))
				continue;

			if ((int)ent->xv->drawmask & mask)
			{
				if (!worldonly && ent->xv->predraw)
				{
					*csqcg.self = EDICT_TO_PROG(prinst, (void*)ent);
					PR_ExecuteProgram(prinst, ent->xv->predraw);

					if (ED_ISFREE(ent) || G_FLOAT(OFS_RETURN))
						continue;	//bummer...
				}
				if (CopyCSQCEdictToEntity(ent, &rent))
				{
					CLQ1_AddShadow(&rent);
					V_AddAxisEntity(&rent);
				}
			}
		}
	}
	*csqcg.self = oldself;

	if (cl.worldmodel)
	{
		if (!worldonly && (mask & MASK_STDVIEWMODEL))
		{
			CL_LinkViewModel ();
		}
		if (!worldonly && (mask & MASK_DELTA))
		{
			CL_LinkProjectiles ();
			CL_UpdateTEnts ();
		}
	}

	prinst->ProfileExclude(prinst, false);
	RSpeedEnd(RSPEED_LINKENTITIES);
}

//enum {vb_vertexcoord, vb_texcoord, vb_rgba, vb_normal, vb_sdir, vb_tdir, vb_indexes, vb_rgb, vb_alpha};
//vboidx = vbuff_create(numverts, numidx, flags)
//vbuff_updateptr(vboidx, datatype, ptr, firstvert, numverts)
//vbuff_updateone(vboidx, datatype, index, __variant data)
//vbuff_render(vboidx, shaderid, uniforms, uniformssize)
//vbuff_delete(vboidx), vboidx=0

static shader_t *csqc_poly_shader;
static int csqc_poly_origvert;
static int csqc_poly_origidx;
static int csqc_poly_startvert;
static int csqc_poly_startidx;
static int csqc_poly_flags;
static int csqc_poly_2d;

static void CSQC_PolyFlush(void)
{
	mesh_t mesh;
	R2D_Flush = NULL;

	//make sure there's actually something there...
	if (cl_numstrisvert == csqc_poly_origvert)
		return;

	if (!csqc_poly_2d)
	{
		scenetris_t *t;
		if (cl_numstris == cl_maxstris)
		{
			cl_maxstris+=8;
			cl_stris = BZ_Realloc(cl_stris, sizeof(*cl_stris)*cl_maxstris);
		}
		t = &cl_stris[cl_numstris++];
		t->shader = csqc_poly_shader;
		t->flags = csqc_poly_flags;
		t->firstidx = csqc_poly_origidx;
		t->firstvert = csqc_poly_origvert;

		t->numidx = cl_numstrisidx - t->firstidx;
		t->numvert = cl_numstrisvert-t->firstvert;
	}
	else
	{
		/*2d polys need to be flushed now*/
		memset(&mesh, 0, sizeof(mesh));

		mesh.istrifan = (csqc_poly_origvert == csqc_poly_startvert);
		mesh.xyz_array = cl_strisvertv + csqc_poly_origvert;
		mesh.st_array = cl_strisvertt + csqc_poly_origvert;
		mesh.colors4f_array[0] = cl_strisvertc + csqc_poly_origvert;
		mesh.indexes = cl_strisidx + csqc_poly_origidx;
		mesh.numindexes = cl_numstrisidx - csqc_poly_origidx;
		mesh.numvertexes = cl_numstrisvert-csqc_poly_origvert;
		/*undo the positions so we don't draw the same verts more than once*/
		cl_numstrisvert = csqc_poly_origvert;
		cl_numstrisidx = csqc_poly_origidx;	//FTESurf Patch 2521: was origvert, so 3D polygons queued after a 2D one overwrote earlier batches' indices (triangles joining two objects)

		BE_DrawMesh_Single(csqc_poly_shader, &mesh, NULL, csqc_poly_flags);
	}

	//must call begin before the next poly
	csqc_poly_shader = NULL;
}

static shader_t *PR_R_PolygonShader(const char *shadername, qboolean twod)
{
	extern shader_t *shader_draw_fill_trans;
	shader_t *shader;
	if (!*shadername)
		shader = shader_draw_fill_trans;	//dp compat...
	else if (twod)
		shader = R_RegisterPic(shadername, NULL);
	else
		shader = R_RegisterCustom(NULL, shadername, 0, Shader_PolygonShader, NULL);
	return shader;
}

// #306 void(string texturename) R_BeginPolygon (EXT_CSQC_???)
void QCBUILTIN PF_R_PolygonBegin(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *shadername = PR_GetStringOfs(prinst, OFS_PARM0);
	int qcflags = (prinst->callargc > 1)?G_FLOAT(OFS_PARM1):0;
	shader_t *shader;
	int beflags;
	qboolean twod;

	if (prinst->callargc > 2)
		twod = G_FLOAT(OFS_PARM2);
	else if (csqc_isdarkplaces)
	{
		twod = !csqc_dp_lastwas3d;
		csqc_deprecated("guessing 2d mode based upon random builtin calls");
	}
	else
		twod = qcflags & DRAWFLAG_2D;

	if ((qcflags & 3) == DRAWFLAG_ADD)
		beflags = BEF_NOSHADOWS|BEF_FORCEADDITIVE;
	else if ((qcflags & 3) == DRAWFLAG_MODULATE)
		beflags = BEF_NOSHADOWS|BEF_FORCETRANSPARENT;
	else
		beflags = BEF_NOSHADOWS;
	if (csqc_isdarkplaces || (qcflags & DRAWFLAG_TWOSIDED))
		beflags |= BEF_FORCETWOSIDED;
	if (qcflags & DRAWFLAG_NODEPTHTEST)
		beflags |= BEF_FORCENODEPTH;	//FTESurf Patch 274, see pr_common.h
	if (qcflags & DRAWFLAG_UNDERBLEND)
		beflags |= BEF_UNDERBLEND;	//FTESurf Patch 847
	if ((qcflags & DRAWFLAG_VIEWMODEL) && !twod)
		beflags |= BEF_VIEWMODEL;	//FTESurf Patch 2471, see BE_GenPolyBatches

	shader = PR_R_PolygonShader(shadername, twod);

	if (R2D_Flush && (R2D_Flush != CSQC_PolyFlush || csqc_poly_shader != shader || csqc_poly_flags != beflags || csqc_poly_2d != twod))
		R2D_Flush();
	if (!R2D_Flush)
	{	//this is where our current (2d) batch starts
		csqc_poly_origvert = cl_numstrisvert;
		csqc_poly_origidx = cl_numstrisidx;
	}
	R2D_Flush = CSQC_PolyFlush;
	csqc_poly_shader = shader;
	csqc_poly_flags = beflags;
	csqc_poly_2d = twod;

	//this is where our current poly starts
	csqc_poly_startvert = cl_numstrisvert;
	csqc_poly_startidx = cl_numstrisidx;
}

// #307 void(vector org, vector texcoords, vector rgb, float alpha) R_PolygonVertex (EXT_CSQC_???)
void QCBUILTIN PF_R_PolygonVertex(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (cl_numstrisvert == cl_maxstrisvert)
		cl_stris_ExpandVerts(cl_numstrisvert+64);

	VectorCopy(G_VECTOR(OFS_PARM0), cl_strisvertv[cl_numstrisvert]);
	Vector2Copy(G_VECTOR(OFS_PARM1), cl_strisvertt[cl_numstrisvert]);
	VectorCopy(G_VECTOR(OFS_PARM2), cl_strisvertc[cl_numstrisvert]);
	cl_strisvertc[cl_numstrisvert][3] = G_FLOAT(OFS_PARM3);
	cl_numstrisvert++;
}

// #308 void() R_EndPolygon (EXT_CSQC_???)
void QCBUILTIN PF_R_PolygonEnd(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int i;
	int nv;
	int flags = csqc_poly_flags;
	int first;

	if (!csqc_poly_shader)
		return;

	nv = cl_numstrisvert-csqc_poly_startvert;
	if (nv == 2)
		flags |= BEF_LINES;
	else
		flags &= ~BEF_LINES;

	if (flags != csqc_poly_flags || (cl_numstrisvert-csqc_poly_origvert) >= 32768)
	{
		int sv = cl_numstrisvert - nv;
		shader_t *shader = csqc_poly_shader;	//FTESurf Patch 645: the flush clears it, and this polygon is still to draw
		cl_numstrisvert -= nv;
		CSQC_PolyFlush();
		csqc_poly_shader = shader;

		csqc_poly_origvert = cl_numstrisvert;
		csqc_poly_origidx = cl_numstrisidx;
		R2D_Flush = CSQC_PolyFlush;
		csqc_poly_flags = flags;
		csqc_poly_startvert = cl_numstrisvert;
		csqc_poly_startidx = cl_numstrisidx;

		memcpy(cl_strisvertv+cl_numstrisvert, cl_strisvertv + sv, sizeof(*cl_strisvertv) * nv);
		memcpy(cl_strisvertt+cl_numstrisvert, cl_strisvertt + sv, sizeof(*cl_strisvertt) * nv);
		memcpy(cl_strisvertc+cl_numstrisvert, cl_strisvertc + sv, sizeof(*cl_strisvertc) * nv);
		cl_numstrisvert += nv;
	}

	if (flags & BEF_LINES)
	{
		nv = cl_numstrisvert-csqc_poly_startvert;
		if (cl_numstrisidx+nv > cl_maxstrisidx)
		{
			cl_maxstrisidx=cl_numstrisidx+nv + 64;
			cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
		}

		first = csqc_poly_startvert - csqc_poly_origvert;
		/*build the line list fan out of triangles*/
		for (i = 1; i < nv; i++)
		{
			cl_strisidx[cl_numstrisidx++] = first + i-1;
			cl_strisidx[cl_numstrisidx++] = first + i;
		}
	}
	else
	{
		nv = cl_numstrisvert-csqc_poly_startvert;
		if (cl_numstrisidx+(nv-2)*3 > cl_maxstrisidx)
		{
			cl_maxstrisidx=cl_numstrisidx+(nv-2)*3 + 64;
			cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
		}

		first = csqc_poly_startvert - csqc_poly_origvert;
		/*build the triangle fan out of triangles*/
		for (i = 2; i < nv; i++)
		{
			cl_strisidx[cl_numstrisidx++] = first + 0;
			cl_strisidx[cl_numstrisidx++] = first + i-1;
			cl_strisidx[cl_numstrisidx++] = first + i;
		}
	}

	/*set up ready for the next poly*/
	csqc_poly_startvert = cl_numstrisvert;
	csqc_poly_startidx = cl_numstrisidx;
}

// FTESurf P2601: cl_ropes.qc's parabolic span, after R_BeginPolygon.
// shape = (4 * sag, half width, V per subdivision). Keep the same four
// vertices per fan: EndPolygon handles material batching and the 32k split.
static void QCBUILTIN PF_R_RopeSpan(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	VM_VECTORARG(eye, OFS_PARM0);
	VM_VECTORARG(p0, OFS_PARM1);
	VM_VECTORARG(dp, OFS_PARM2);
	VM_VECTORARG(shape, OFS_PARM3);
	VM_VECTORARG(rgb, OFS_PARM4);
	float count = G_FLOAT(OFS_PARM5), step = G_FLOAT(OFS_PARM6);
	vec3_t pos, tangent, dir, side, minus = {0}, plus = {0};
	float v = 0;
	int prev, k;

	G_FLOAT(OFS_RETURN) = 0;
	if (prinst->callargc != 7 || !csqc_poly_shader || csqc_poly_2d || R2D_Flush != CSQC_PolyFlush ||
		cl_numstrisvert != csqc_poly_startvert || !(count >= 4 && count <= 16) || count != (int)count ||
		(step != 1 && step != 2))
		return;

	for (prev = k = 0; ; prev = k, k = min(k + (int)step, (int)count))
	{
		float f = k / count;
		VectorMA(p0, f, dp, pos);
		pos[2] -= shape[0] * f * (1 - f);
		VectorCopy(dp, tangent);
		tangent[2] -= shape[0] * (1 - 2*f);
		VectorSubtract(eye, pos, dir);
		CrossProduct(tangent, dir, side);
		VectorNormalize(side);
		VectorScale(side, shape[1], side);
		if (k)
		{
			unsigned int i, first = cl_numstrisvert;
			if (first + 4 > cl_maxstrisvert)
				cl_stris_ExpandVerts(first + 64);
			VectorCopy(minus, cl_strisvertv[first]);
			VectorCopy(plus, cl_strisvertv[first+1]);
			Vector2Set(cl_strisvertt[first], 0, v);
			Vector2Set(cl_strisvertt[first+1], 1, v);
			v += shape[2] * (k - prev);	// an odd final segment can be shorter
			Vector2Set(cl_strisvertt[first+2], 1, v);
			Vector2Set(cl_strisvertt[first+3], 0, v);
			VectorAdd(pos, side, cl_strisvertv[first+2]);
			VectorSubtract(pos, side, cl_strisvertv[first+3]);
			for (i = first; i < first + 4; i++)
			{
				VectorCopy(rgb, cl_strisvertc[i]);
				cl_strisvertc[i][3] = 1;
			}
			cl_numstrisvert += 4;
			PF_R_PolygonEnd(prinst, pr_globals);
		}
		if (k == count)
			break;
		VectorSubtract(pos, side, minus);
		VectorAdd(pos, side, plus);
	}
	G_FLOAT(OFS_RETURN) = 1;
}

/*FTESurf Patch 2759: cl_fx.qc's electric arc, after R_BeginPolygon: ten jittered quads facing the eye, the same float steps
  as the script's. shape: the jitter's size, half the width, 1 to taper to one unit. Four vertices a fan as R_RopeSpan's.*/
static void QCVectorNormalize(float *v)
{	//PF_normalize's
	float len = sqrt((float)(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]));
	if (len == 0)
		VectorClear(v);
	else
	{
		len = 1 / len;
		VectorScale(v, len, v);
	}
}
static void QCBUILTIN PF_R_ArcSpan(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	VM_VECTORARG(eye, OFS_PARM0);
	VM_VECTORARG(p, OFS_PARM1);
	VM_VECTORARG(q, OFS_PARM2);
	VM_VECTORARG(shape, OFS_PARM3);
	VM_VECTORARG(rgb, OFS_PARM4);
	float seed = G_FLOAT(OFS_PARM5), len, inv, dot, ha, hb, half = shape[1];
	const vec3_t zaxis = {0, 0, 1};
	vec3_t dir, side, up, pa, pb, along, away, sp;
	int k, j, v;

	G_FLOAT(OFS_RETURN) = 0;
	if (!csqc_poly_shader || csqc_poly_2d || R2D_Flush != CSQC_PolyFlush || cl_numstrisvert != csqc_poly_startvert)
		return;
	VectorSubtract(q, p, dir);
	len = sqrt(DotProduct(dir, dir));
	inv = 1 / len;
	VectorScale(dir, inv, dir);
	CrossProduct(dir, zaxis, side);
	QCVectorNormalize(side);
	dot = DotProduct(side, side);
	if (dot < 0.5f)
		VectorSet(side, 1, 0, 0);
	CrossProduct(side, dir, up);
	VectorCopy(p, pb);
	for (k = 1; k <= 10; k++)
	{
		float at = len * k / 10;
		VectorCopy(pb, pa);
		VectorMA(p, at, dir, pb);
		if (k < 10)
		{	//the arc's own shape, the same every frame: hashed from its seed and the segment
			float a = sin((float)(seed + k * 12.9898f)), b = sin((float)(seed + k * 78.233f));
			a *= 43758.5453f;
			b *= 43758.5453f;
			a = (a - (float)floor(a)) * 2 - 1;
			b = (b - (float)floor(b)) * 2 - 1;
			for (j = 0; j < 3; j++)
				pb[j] += (side[j] * a + up[j] * b) * shape[0];
		}
		VectorSubtract(pb, pa, along);
		VectorSubtract(pa, eye, away);
		CrossProduct(along, away, sp);
		dot = DotProduct(sp, sp);
		if (!(dot > 0.0001f))
			continue;
		QCVectorNormalize(sp);
		ha = hb = half;
		if (shape[2])
		{
			ha = half + (0.5f - half) * (k - 1) / 10;
			hb = half + (0.5f - half) * k / 10;
		}
		v = cl_numstrisvert;
		if (v + 4 > cl_maxstrisvert)
			cl_stris_ExpandVerts(v + 64);
		for (j = 0; j < 3; j++)
		{
			float sa = sp[j] * ha, sb = sp[j] * hb;
			cl_strisvertv[v][j] = pa[j] - sa;
			cl_strisvertv[v+1][j] = pa[j] + sa;
			cl_strisvertv[v+2][j] = pb[j] + sb;
			cl_strisvertv[v+3][j] = pb[j] - sb;
		}
		Vector2Set(cl_strisvertt[v], 0, (k - 1) / 10.0f);
		Vector2Set(cl_strisvertt[v+1], 1, (k - 1) / 10.0f);
		Vector2Set(cl_strisvertt[v+2], 1, k / 10.0f);
		Vector2Set(cl_strisvertt[v+3], 0, k / 10.0f);
		for (j = v; j < v + 4; j++)
		{
			VectorCopy(rgb, cl_strisvertc[j]);
			cl_strisvertc[j][3] = 1;
		}
		cl_numstrisvert += 4;
		PF_R_PolygonEnd(prinst, pr_globals);
	}
	G_FLOAT(OFS_RETURN) = 1;
}

/*FTESurf Patch 2758: float(int *set, vector eye, vector fwd, vector right, vector up, float time, vector counts, float mode)
  smokevol_draw: cl_emit.qc's SmokeVol_Draw from its sort on, up to 1024 turning billboards a frame, blended and so far to
  near. The same float steps as the script's, so the same order and the same corners. set: org col (vectors) ang rot
  alpha half mat vol vis perm dist ord dist2 (floats) mats (strings); counts: particles, last frame's drawn list, materials;
  mode 1 sort (the eye moved), 2 filter (it moved or turned, or a volume's visibility changed). Returns the list's length.*/
static void QCBUILTIN PF_cs_smokevol_draw(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const int *set = PR_GetReadQCPtr(prinst, G_INT(OFS_PARM0), 14*sizeof(int));
	VM_VECTORARG(eye, OFS_PARM1);
	VM_VECTORARG(fwd, OFS_PARM2);
	VM_VECTORARG(right, OFS_PARM3);
	VM_VECTORARG(up, OFS_PARM4);
	float now = G_FLOAT(OFS_PARM5);
	unsigned int n = G_VECTOR(OFS_PARM6)[0], drawn = G_VECTOR(OFS_PARM6)[1], mats = G_VECTOR(OFS_PARM6)[2];
	unsigned int mode = G_FLOAT(OFS_PARM7), i, j, k, v;
	const vec3_t *org, *col;
	const float *ang, *rot, *alpha, *half, *mat, *vol, *vis;
	const string_t *matname;
	float *perm, *dist, *ord, *dist2;
	float *f[11];
	int last = -1;

	G_FLOAT(OFS_RETURN) = 0;
	if (!set || !n || n > 65536 || drawn > n || !mats || mats > 256)
		return;
	org = PR_GetReadQCPtr(prinst, set[0], sizeof(*org)*n);
	col = PR_GetReadQCPtr(prinst, set[1], sizeof(*col)*n);
	matname = PR_GetReadQCPtr(prinst, set[13], sizeof(*matname)*mats);
	for (i = 0, k = !!org && !!col && !!matname; i < countof(f); i++)
	{	//vol and vis are per volume, never more of them than particles
		f[i] = PR_GetWriteQCPtr(prinst, set[2+i], sizeof(float)*n);
		k &= !!f[i];
	}
	if (!k)
	{
		PR_BIError(prinst, "smokevol_draw: invalid array\n");
		return;
	}
	ang = f[0], rot = f[1], alpha = f[2], half = f[3], mat = f[4], vol = f[5], vis = f[6], perm = f[7], dist = f[8], ord = f[9], dist2 = f[10];

	if (mode & 1)
	{	//last frame's order is nearly this one's: an insertion sort
		for (k = 0; k < n; k++)
		{
			vec3_t d;
			float p = perm[k], len;
			i = p;
			if (i >= n)
				return;
			VectorSubtract(org[i], eye, d);
			len = sqrt(DotProduct(d, d));
			for (j = k; j > 0 && dist[j-1] < len; j--)
			{
				perm[j] = perm[j-1];
				dist[j] = dist[j-1];
			}
			perm[j] = p;
			dist[j] = len;
		}
	}
	if (mode & 2)
	{
		for (drawn = k = 0; k < n; k++)
		{
			vec3_t d;
			i = perm[k];
			if (i >= n || (unsigned int)vol[i] >= n || !vis[(unsigned int)vol[i]])
				continue;
			VectorSubtract(org[i], eye, d);
			if (DotProduct(d, fwd) < -half[i])
				continue;	//wholly behind the eye
			ord[drawn] = perm[k];
			dist2[drawn++] = dist[k];
		}
	}
	for (j = 0; j < drawn; j++)
	{
		float h, al, an, c, s;
		vec3_t rr, uu;
		i = ord[j];
		if (i >= n || (unsigned int)mat[i] >= mats)
			continue;
		h = half[i];
		al = dist2[j] / h - 0.5f;
		al = alpha[i] * (al < 0 ? 0 : al > 1 ? 1 : al);	//fades out inside its own radius
		if (al <= 0.004f)
			continue;
		an = (ang[i] + rot[i] * now) * (3.14159f / 180.0f);	//the scripts' M_PI
		c = cos(an);
		s = sin(an);
		for (k = 0; k < 3; k++)
		{
			rr[k] = (right[k] * c + up[k] * s) * h;
			uu[k] = (up[k] * c - right[k] * s) * h;
		}
		if ((int)mat[i] != last)
		{	//R_BeginPolygon
			shader_t *shader = PR_R_PolygonShader(PR_GetString(prinst, matname[(unsigned int)mat[i]]), false);
			last = mat[i];
			if (R2D_Flush && (R2D_Flush != CSQC_PolyFlush || csqc_poly_shader != shader || csqc_poly_flags != BEF_NOSHADOWS || csqc_poly_2d))
				R2D_Flush();
			if (!R2D_Flush)
			{
				csqc_poly_origvert = cl_numstrisvert;
				csqc_poly_origidx = cl_numstrisidx;
			}
			R2D_Flush = CSQC_PolyFlush;
			csqc_poly_shader = shader;
			csqc_poly_flags = BEF_NOSHADOWS;
			csqc_poly_2d = false;
			csqc_poly_startvert = cl_numstrisvert;
			csqc_poly_startidx = cl_numstrisidx;
		}
		v = cl_numstrisvert;
		if (v + 4 > cl_maxstrisvert)
			cl_stris_ExpandVerts(v + 64);
		for (k = 0; k < 3; k++)
		{
			cl_strisvertv[v][k] = org[i][k] - rr[k] + uu[k];
			cl_strisvertv[v+1][k] = org[i][k] + rr[k] + uu[k];
			cl_strisvertv[v+2][k] = org[i][k] + rr[k] - uu[k];
			cl_strisvertv[v+3][k] = org[i][k] - rr[k] - uu[k];
		}
		Vector2Set(cl_strisvertt[v], 0, 0);
		Vector2Set(cl_strisvertt[v+1], 1, 0);
		Vector2Set(cl_strisvertt[v+2], 1, 1);
		Vector2Set(cl_strisvertt[v+3], 0, 1);
		for (k = v; k < v + 4; k++)
		{
			VectorCopy(col[i], cl_strisvertc[k]);
			cl_strisvertc[k][3] = al;
		}
		cl_numstrisvert += 4;
		PF_R_PolygonEnd(prinst, pr_globals);
	}
	G_FLOAT(OFS_RETURN) = drawn;
}

//input is a line of verts, output is a quad strip
void QCBUILTIN PF_R_PolygonEndRibbon(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int i;
	int nv;
	int flags = csqc_poly_flags;
	int first;

	vec3_t tang;
	vec3_t dir;
	vec3_t eyedir;

	float separation = G_FLOAT(OFS_PARM0);
	float sseparation = G_FLOAT(OFS_PARM1+0);
	float tseparation = G_FLOAT(OFS_PARM1+1);

	if (!csqc_poly_shader)
		return;

	nv = cl_numstrisvert-csqc_poly_startvert;
	if (nv < 2)
	{
		csqc_poly_startvert = cl_numstrisvert;
		csqc_poly_startidx = cl_numstrisidx;
		return; //sod off.
	}
	flags &= ~BEF_LINES;

	if (flags != csqc_poly_flags || (cl_numstrisvert-csqc_poly_origvert) >= 32768)
	{
		int sv = cl_numstrisvert - nv;
		shader_t *shader = csqc_poly_shader;	//FTESurf Patch 645: the flush clears it, and this polygon is still to draw
		cl_numstrisvert -= nv;
		CSQC_PolyFlush();
		csqc_poly_shader = shader;

		csqc_poly_origvert = cl_numstrisvert;
		csqc_poly_origidx = cl_numstrisidx;
		R2D_Flush = CSQC_PolyFlush;
		csqc_poly_flags = flags;
		csqc_poly_startvert = cl_numstrisvert;
		csqc_poly_startidx = cl_numstrisidx;

		memcpy(cl_strisvertv+cl_numstrisvert, cl_strisvertv + sv, sizeof(*cl_strisvertv) * nv);
		memcpy(cl_strisvertt+cl_numstrisvert, cl_strisvertt + sv, sizeof(*cl_strisvertt) * nv);
		memcpy(cl_strisvertc+cl_numstrisvert, cl_strisvertc + sv, sizeof(*cl_strisvertc) * nv);
		cl_numstrisvert += nv;
	}

	nv = cl_numstrisvert-csqc_poly_startvert;
	//dupe the verts
	//nettest: this test was inverted - it grew the arrays only when the copy
	//ALREADY fitted, and skipped the growth in exactly the case that needed it,
	//so the memcpys below ran off the end of the heap block.  cl_stris_ExpandVerts
	//also *assigns* cl_maxstrisvert rather than taking a max, so the old test
	//additionally shrank the buffer to a perfect fit whenever it did fire - which
	//left zero slack and made the NEXT ribbon in the same frame overflow for
	//certain.  PF_R_PolygonVertex only ever grows in 64-vert chunks, so any ribbon
	//longer than 64 verts overflowed on its own.  Compare the two index-array
	//tests below, which both use the correct sense.
	//+64 of headroom, so a frame with many ribbons (They Hunger's rain is 129
	//env_beams) doesn't realloc four parallel arrays once per beam.
	if (cl_numstrisvert+nv > cl_maxstrisvert)
		cl_stris_ExpandVerts(cl_numstrisvert+nv+64);
	memcpy(&cl_strisvertv[cl_numstrisvert], &cl_strisvertv[csqc_poly_startvert], sizeof(*cl_strisvertv)*nv);
	memcpy(&cl_strisvertt[cl_numstrisvert], &cl_strisvertt[csqc_poly_startvert], sizeof(*cl_strisvertt)*nv);
	memcpy(&cl_strisvertc[cl_numstrisvert], &cl_strisvertc[csqc_poly_startvert], sizeof(*cl_strisvertc)*nv);

	//apply separation
	VectorSubtract(cl_strisvertv[csqc_poly_startvert+0+1], cl_strisvertv[csqc_poly_startvert+0], dir);
	VectorSubtract(cl_strisvertv[csqc_poly_startvert+0], r_refdef.vieworg, eyedir);
	VectorNormalize(dir); VectorNormalize(eyedir);
	CrossProduct(dir, eyedir, tang);
	VectorMA(cl_strisvertv[csqc_poly_startvert+0], separation, tang, cl_strisvertv[csqc_poly_startvert+0]);
	VectorMA(cl_strisvertv[cl_numstrisvert+0], -separation, tang, cl_strisvertv[cl_numstrisvert+0]);
	cl_strisvertt[csqc_poly_startvert+0][0] += sseparation; //and update the generated s coord.
	cl_strisvertt[csqc_poly_startvert+0][1] += tseparation; //and update the generated t coord.
	for (i = 1; i < nv-1; i++)
	{	//direction comes from its two neighbours, rather than itself and one of those neighbours
		VectorSubtract(cl_strisvertv[csqc_poly_startvert+i+1], cl_strisvertv[csqc_poly_startvert+i-1], dir);
		VectorSubtract(cl_strisvertv[csqc_poly_startvert+i], r_refdef.vieworg, eyedir);
		VectorNormalize(dir); VectorNormalize(eyedir);
		CrossProduct(dir, eyedir, tang);
		VectorMA(cl_strisvertv[csqc_poly_startvert+i], separation, tang, cl_strisvertv[csqc_poly_startvert+i]);
		VectorMA(cl_strisvertv[cl_numstrisvert+i], -separation, tang, cl_strisvertv[cl_numstrisvert+i]);
		cl_strisvertt[csqc_poly_startvert+i][0] += sseparation; //and update the generated s coord.
		cl_strisvertt[csqc_poly_startvert+i][1] += tseparation; //and update the generated t coord.
	}
	//don't wrap over
	VectorSubtract(cl_strisvertv[csqc_poly_startvert+i], cl_strisvertv[csqc_poly_startvert+i-1], dir);
	VectorSubtract(cl_strisvertv[csqc_poly_startvert+i], r_refdef.vieworg, eyedir);
	VectorNormalize(dir); VectorNormalize(eyedir);
	CrossProduct(dir, eyedir, tang);
	VectorMA(cl_strisvertv[csqc_poly_startvert+i], separation, tang, cl_strisvertv[csqc_poly_startvert+i]);
	VectorMA(cl_strisvertv[cl_numstrisvert+i], -separation, tang, cl_strisvertv[cl_numstrisvert+i]);
	cl_strisvertt[csqc_poly_startvert+i][0] += sseparation; //and update the generated s coord.
	cl_strisvertt[csqc_poly_startvert+i][1] += tseparation; //and update the generated t coord.
	//verts are all set up right
	cl_numstrisvert += nv;

	if (cl_numstrisidx+(nv-1)*6 > cl_maxstrisidx)
	{
		cl_maxstrisidx=cl_numstrisidx+(nv-1)*6 + 64;
		cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
	}

	first = csqc_poly_startvert - csqc_poly_origvert;
	/*build a double-triangle strip out of our lined verts*/
	for (i = 1; i < nv; i++)
	{
		cl_strisidx[cl_numstrisidx++] = first + i-1;
		cl_strisidx[cl_numstrisidx++] = first + i;
		cl_strisidx[cl_numstrisidx++] = first + i+nv;

		cl_strisidx[cl_numstrisidx++] = first + i+nv;
		cl_strisidx[cl_numstrisidx++] = first + i-1+nv;
		cl_strisidx[cl_numstrisidx++] = first + i-1;
	}

	/*set up ready for the next poly*/
	csqc_poly_startvert = cl_numstrisvert;
	csqc_poly_startidx = cl_numstrisidx;
}

typedef struct
{
	vec3_t xyz;
	vec2_t st;
	vec4_t rgba;
//	vec3_t norm;
//	vec3_t sdir;
//	vec3_t tdir;
} qcvertex_t;
void QCBUILTIN PF_R_AddTrisoup_Simple(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	shader_t *shader;		//parm 0
	const char *shadername = PR_GetStringOfs(prinst, OFS_PARM0);
	unsigned int qcflags	= G_INT(OFS_PARM1);
	unsigned int vertsptr	= G_INT(OFS_PARM2);
	unsigned int indexesptr	= G_INT(OFS_PARM3);
	unsigned int numindexes	= G_INT(OFS_PARM4);
	qboolean twod = qcflags & DRAWFLAG_2D;
	unsigned int beflags;
	unsigned int maxverts;
	const qcvertex_t *fte_restrict vert;
	const unsigned int *fte_restrict idx;
	unsigned int i, j, first;

	if ((qcflags & 3) == DRAWFLAG_ADD)
		beflags = BEF_NOSHADOWS|BEF_FORCEADDITIVE;
	else if ((qcflags & 3) == DRAWFLAG_MODULATE)
		beflags = BEF_NOSHADOWS|BEF_FORCETRANSPARENT;
	else
		beflags = BEF_NOSHADOWS;
	if (qcflags & DRAWFLAG_TWOSIDED)
		beflags |= BEF_FORCETWOSIDED;
	if (qcflags & DRAWFLAG_LINES)
		beflags |= BEF_LINES;
	if (qcflags & DRAWFLAG_NODEPTHTEST)
		beflags |= BEF_FORCENODEPTH;	//FTESurf Patch 274, as PF_R_PolygonBegin
	if (qcflags & DRAWFLAG_UNDERBLEND)
		beflags |= BEF_UNDERBLEND;	//FTESurf Patch 847
	if ((qcflags & DRAWFLAG_VIEWMODEL) && !twod)
		beflags |= BEF_VIEWMODEL;	//FTESurf Patch 2471, see BE_GenPolyBatches

	shader = PR_R_PolygonShader(shadername, twod);

	if (R2D_Flush && (R2D_Flush != CSQC_PolyFlush || csqc_poly_shader != shader || csqc_poly_flags != beflags || csqc_poly_2d != twod))
		R2D_Flush();
	if (!R2D_Flush)
	{	//this is where our current (2d) batch starts
		csqc_poly_origvert = cl_numstrisvert;
		csqc_poly_origidx = cl_numstrisidx;
	}

	//validates the pointer.
	maxverts = (prinst->stringtablesize - vertsptr) / sizeof(qcvertex_t);
	if (maxverts < 1 || vertsptr <= 0 || vertsptr+maxverts*sizeof(qcvertex_t) > prinst->stringtablesize)
	{
		PR_BIError(prinst, "PF_R_AddTrisoup: invalid vertexes pointer\n");
		return;
	}
	vert = (const qcvertex_t*)(prinst->stringtable + vertsptr);
	if (indexesptr <= 0 || indexesptr+numindexes*sizeof(int) > prinst->stringtablesize)
	{
		PR_BIError(prinst, "PF_R_AddTrisoup: invalid indexes pointer\n");
		return;
	}
	idx = (const int*)(prinst->stringtable + indexesptr);

	first = cl_numstrisvert - csqc_poly_origvert;
	if (first + numindexes > MAX_INDICIES)
	{
		if (numindexes > MAX_INDICIES)
		{
			PR_BIError(prinst, "PF_R_AddTrisoup: single batch exceeds MAX_INDICIES\n");
			return;
		}
		else if (R2D_Flush)	//should always be true
		{
			R2D_Flush();
			first = 0;
			csqc_poly_origvert = cl_numstrisvert;
			csqc_poly_origidx = cl_numstrisidx;
		}
	}

	R2D_Flush = CSQC_PolyFlush;
	csqc_poly_shader = shader;
	csqc_poly_flags = beflags;
	csqc_poly_2d = twod;

	//hacky crappy solution - make a copy of each used vert rather than copying the entire data out.

	if (cl_numstrisidx+numindexes > cl_maxstrisidx)
	{
		cl_maxstrisidx=cl_numstrisidx+numindexes;
		cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
	}
	if (cl_numstrisvert+numindexes > cl_maxstrisvert)
		cl_stris_ExpandVerts(cl_numstrisvert+numindexes);
	for (i = 0; i < numindexes; i++)
	{
		j = *idx++;
		if (j >= maxverts)
			j = 0;	//out of bounds.

		VectorCopy(vert[j].xyz, cl_strisvertv[cl_numstrisvert]);
		Vector2Copy(vert[j].st, cl_strisvertt[cl_numstrisvert]);
		Vector4Copy(vert[j].rgba, cl_strisvertc[cl_numstrisvert]);
		cl_numstrisvert++;

		cl_strisidx[cl_numstrisidx++] = first++;
	}


	//in case someone calls polygonvertex+end without beginpolygon
	csqc_poly_startvert = cl_numstrisvert;
	csqc_poly_startidx = cl_numstrisidx;
}


qboolean csqc_rebuildmatricies;
float csqc_proj_matrix[16];
float csqc_proj_matrix_inverse[16];
float csqc_proj_frustum[2];
void V_ApplyAFov(playerview_t *pv);
static void cs_buildmatricies(void)
{
	float modelview[16];
	float proj[16];
	float ofovx = r_refdef.fov_x,ofovy=r_refdef.fov_y;
	float ofovvx = r_refdef.fovv_x,ofovvy=r_refdef.fovv_y;

	V_ApplyAFov(csqc_playerview);

	if (csqc_isdarkplaces)
	{
		/*doesn't bother to use the projection matrix. it isn't much of a transform.*/
		Matrix4x4_CM_ModelViewMatrix(csqc_proj_matrix, r_refdef.viewangles, r_refdef.vieworg);

		csqc_proj_frustum[0] = tan(r_refdef.fov_x * M_PI / 360.0);
		csqc_proj_frustum[1] = tan(r_refdef.fov_y * M_PI / 360.0);
	}
	else
	{
		/*build view and projection matricies*/
		Matrix4x4_CM_ModelViewMatrix(modelview, r_refdef.viewangles, r_refdef.vieworg);
		if (r_refdef.useperspective)
			Matrix4x4_CM_Projection2(proj, r_refdef.fov_x, r_refdef.fov_y, 4);
		else
			Matrix4x4_CM_Orthographic(proj, -r_refdef.fov_x/2, r_refdef.fov_x/2, -r_refdef.fov_y/2, r_refdef.fov_y/2, r_refdef.mindist, r_refdef.maxdist>=1?r_refdef.maxdist:9999);

		/*build the vp matrix*/
		Matrix4_Multiply(proj, modelview, csqc_proj_matrix);
	}

	/*build the unproject matrix (inverted vp matrix)*/
	Matrix4_Invert(csqc_proj_matrix, csqc_proj_matrix_inverse);

	csqc_rebuildmatricies = false;

	r_refdef.fov_x = ofovx,
	r_refdef.fov_y = ofovy;
	r_refdef.fovv_x = ofovvx,
	r_refdef.fovv_y = ofovvy;
}
//FTESurf Patch 836: project()'s arithmetic, shared with lines_label, which must land where QC's
//own project() would. The caller rebuilds the matrices first.
static void CS_ProjectPoint(const float *in, float *out)
{
	float v[4], tempv[4];

	v[0] = in[0];
	v[1] = in[1];
	v[2] = in[2];
	v[3] = 1;

	Matrix4x4_CM_Transform4(csqc_proj_matrix, v, tempv);

	tempv[0] /= tempv[3];
	tempv[1] /= tempv[3];
	tempv[2] /= tempv[3];
	if (r_xflip.ival)	//Patch 982: the view is drawn mirrored (gl_rmain.c swaps fov_l/fov_r); this matrix is not
		tempv[0] = -tempv[0];

	if (csqc_isdarkplaces)
	{	/*sigh*/
		tempv[0] = -tempv[0]/tempv[2]/csqc_proj_frustum[0];
		tempv[1] = tempv[1]/tempv[2]/csqc_proj_frustum[1];
		out[0] = (1+tempv[0])/2;
		out[1] = (1+tempv[1])/2;
		out[2] = -tempv[2];

		out[0] = out[0]*vid.width;
		out[1] = out[1]*vid.height;
	}
	else
	{
		out[0] = (1+tempv[0])/2;
		out[1] = 1-(1+tempv[1])/2;
		out[2] = tempv[2];

		out[0] = out[0]*r_refdef.vrect.width + r_refdef.vrect.x;
		out[1] = out[1]*r_refdef.vrect.height + r_refdef.vrect.y;
	}
	if (tempv[3] < 0)
		out[2] *= -1;
}
static void QCBUILTIN PF_cs_project (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (csqc_rebuildmatricies)
		cs_buildmatricies();
	CS_ProjectPoint(G_VECTOR(OFS_PARM0), G_VECTOR(OFS_RETURN));
}
static void QCBUILTIN PF_cs_unproject (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (csqc_rebuildmatricies)
		cs_buildmatricies();

	{
		float *in = G_VECTOR(OFS_PARM0);
		float *out = G_VECTOR(OFS_RETURN);
		float tx = in[0], ty = in[1];

		float v[4], tempv[4];

		if (csqc_isdarkplaces)
		{	/*sigh*/
			tx = ((tx)/vid.width);
			ty = ((ty)/vid.height);

			//this is kinda screwy
			v[2] = -in[2];
			v[0] = -(tx*2-1)*v[2]*csqc_proj_frustum[0];
			v[1] = (ty*2-1)*v[2]*csqc_proj_frustum[1];
		}
		else
		{
			tx = ((tx-r_refdef.vrect.x)/r_refdef.vrect.width);
			ty = ((ty-r_refdef.vrect.y)/r_refdef.vrect.height);
			ty = 1-ty;
			v[0] = tx*2-1;
			if (r_xflip.ival)	//Patch 982: undo the mirrored view, as CS_ProjectPoint applies it
				v[0] = -v[0];
			v[1] = ty*2-1;
			v[2] = in[2]*2-1;	//gl projection matrix scales -1 to 1 (unlike d3d, which is 0 to 1)

			//don't use 1, because the far clip plane really is an infinite distance away. and that tends to result division by infinity.
			if (v[2] >= 1)
				v[2] = 0.999999;
		}
		v[3] = 1;

		Matrix4x4_CM_Transform4(csqc_proj_matrix_inverse, v, tempv);

		out[0] = tempv[0]/tempv[3];
		out[1] = tempv[1]/tempv[3];
		out[2] = tempv[2]/tempv[3];
	}
}

#include "pr_csqc_lines.inc"	//FTESurf Patch 645: the run lines' strip, natively

/*FTESurf Patch 1886: float(vector start, vector end) skysegment -- the game's sprite sky test (cl_sprites.qc
  Sprite_SkyTest) asks whether the first thing a trace from the eye to a sprite hits is a sky/ face; on bhop_canals those
  traces were 0.37 ms of csprogs a frame.  A trace's first hit can only be a sky face if the segment meets a brush that
  has one, so this answers 0 (no world brush with a sky/ side has a box the segment meets: the trace's answer is "not
  sky" without tracing), 1 (one might: trace), or -1 (no answer here: no brush collision tree, or too many sky-sided
  brush entities).  The boxes are the brushes' own, in a small tree built when the world's collision tree changes; an
  inline brush model with a sky/ side (bhop_canals' *12, a func_water_analog) moves with its entity, so each frame the
  boxes of the csqc entities that are solid with one of those models are tested too.*/
#if defined(Q2BSPS) || defined(Q3BSPS)
typedef struct
{
	float mins[3], maxs[3];
	int first, count;	//count > 0: a leaf of boxes [first, first+count); else children first, first+1
} csskynode_t;
static struct
{
	model_t *model;
	void *cnodes;
	int state;			//0 unbuilt, 1 usable, -1 refused
	float (*box)[6];
	const q2cbrush_t **brush;	//each box's brush: a box the segment meets is then tested on the brush's planes
	int nboxes, maxboxes;
	const q2cbrush_t **subbrush;	//the sky-sided inline models' sky-sided brushes, in model space
	int nsubbrush, maxsubbrush, subfirst[33];
	csskynode_t *node;
	int nnodes;
	unsigned int asked, clear;	//skysegment_info
	const char *why;			//the reason it refused
	model_t *sub[32];			//inline models with a sky/ side
	int nsub;
	float ent[64][6];			//this frame's solid csqc entities with one of them
	float entorg[64][3];		//and where their model sits (unturned ones; entsub -1 = turned: box only)
	int entsub[64];
	int nent, entframe;
} cs_sky;
static qboolean CS_SkyBrushHasSky(const q2cbrush_t *b)
{
	int i;
	for (i = 0; i < b->numsides; i++)
		if (b->brushside[i].surface && !Q_strncasecmp(b->brushside[i].surface->c.name, "sky/", 4))
			return true;
	return false;
}
static void CS_SkyBrushCB(void *ctx, const q2cbrush_t *b)
{
	if (!CS_SkyBrushHasSky(b))
		return;
	if (cs_sky.nboxes == cs_sky.maxboxes)
	{
		cs_sky.maxboxes = cs_sky.maxboxes ? cs_sky.maxboxes * 2 : 256;
		cs_sky.box = BZ_Realloc(cs_sky.box, sizeof(*cs_sky.box) * cs_sky.maxboxes);
		cs_sky.brush = BZ_Realloc((void*)cs_sky.brush, sizeof(*cs_sky.brush) * cs_sky.maxboxes);
	}
	cs_sky.brush[cs_sky.nboxes] = b;
	VectorCopy(b->absmins, cs_sky.box[cs_sky.nboxes]);
	VectorCopy(b->absmaxs, cs_sky.box[cs_sky.nboxes]+3);
	cs_sky.nboxes++;
}
static void CS_SkySubSkyCB(void *ctx, const q2cbrush_t *b)
{
	if (!CS_SkyBrushHasSky(b))
		return;
	*(qboolean*)ctx = true;
	if (cs_sky.nsubbrush == cs_sky.maxsubbrush)
	{
		cs_sky.maxsubbrush = cs_sky.maxsubbrush ? cs_sky.maxsubbrush * 2 : 64;
		cs_sky.subbrush = BZ_Realloc((void*)cs_sky.subbrush, sizeof(*cs_sky.subbrush) * cs_sky.maxsubbrush);
	}
	cs_sky.subbrush[cs_sky.nsubbrush++] = b;
}
//the segment start + t*dir, t in [0,1], against a brush's planes; only ever errs towards "meets" (a false "misses"
//would skip a trace that hits sky)
static qboolean CS_SkySegmentBrush(const q2cbrush_t *b, const vec3_t start, const vec3_t dir)
{
	float enter = 0, leave = 1, d1, d2, f;
	int i;
	for (i = 0; i < b->numsides; i++)
	{
		const mplane_t *pl = b->brushside[i].plane;
		if (!pl)
			return true;
		d1 = DotProduct(start, pl->normal) - pl->dist;
		d2 = d1 + DotProduct(dir, pl->normal);
		if (d1 > 0.25f && d2 > 0.25f)
			return false;	//wholly in front of one of its planes: outside the brush
		if (d1 <= 0 && d2 <= 0)
			continue;
		f = d1 / (d1 - d2);
		if (d1 > d2)
		{	//entering through this plane
			if (f - 0.001f > enter)
				enter = f - 0.001f;
		}
		else if (f + 0.001f < leave)
			leave = f + 0.001f;
		if (enter > leave)
			return false;
	}
	return true;
}
static int CS_SkyBoxCmpAxis;
typedef struct {float box[6]; const q2cbrush_t *brush;} csskysort_t;
static int CS_SkyBoxCmp(const void *a, const void *b)
{
	float ca = ((const csskysort_t*)a)->box[CS_SkyBoxCmpAxis] + ((const csskysort_t*)a)->box[CS_SkyBoxCmpAxis+3];
	float cb = ((const csskysort_t*)b)->box[CS_SkyBoxCmpAxis] + ((const csskysort_t*)b)->box[CS_SkyBoxCmpAxis+3];
	return (ca > cb) - (ca < cb);
}
static int CS_SkyBuild_r(int first, int count)
{
	int n = cs_sky.nnodes++, i, k, axis = 0;
	csskynode_t *nd = &cs_sky.node[n];
	VectorCopy(cs_sky.box[first], nd->mins);
	VectorCopy(cs_sky.box[first]+3, nd->maxs);
	for (i = first+1; i < first+count; i++)
		for (k = 0; k < 3; k++)
		{
			nd->mins[k] = min(nd->mins[k], cs_sky.box[i][k]);
			nd->maxs[k] = max(nd->maxs[k], cs_sky.box[i][k+3]);
		}
	if (count <= 4)
	{
		nd->first = first;
		nd->count = count;
		return n;
	}
	for (k = 1; k < 3; k++)
		if (nd->maxs[k] - nd->mins[k] > nd->maxs[axis] - nd->mins[axis])
			axis = k;
	CS_SkyBoxCmpAxis = axis;
	{	//sort boxes and their brushes together
		csskysort_t *tmp = BZ_Malloc(sizeof(*tmp) * count);
		for (i = 0; i < count; i++)
		{
			memcpy(tmp[i].box, cs_sky.box[first+i], sizeof(tmp[i].box));
			tmp[i].brush = cs_sky.brush[first+i];
		}
		qsort(tmp, count, sizeof(*tmp), CS_SkyBoxCmp);
		for (i = 0; i < count; i++)
		{
			memcpy(cs_sky.box[first+i], tmp[i].box, sizeof(tmp[i].box));
			cs_sky.brush[first+i] = tmp[i].brush;
		}
		BZ_Free(tmp);
	}
	nd->count = 0;
	nd->first = cs_sky.nnodes;	//the two children are made next, in order
	cs_sky.nnodes += 2;
	{
		int l = cs_sky.nnodes - 2, half = count / 2;
		int c0 = CS_SkyBuild_r(first, half), c1 = CS_SkyBuild_r(first + half, count - half);
		//CS_SkyBuild_r returns its own index; keep the children adjacent by copying them into the reserved pair
		cs_sky.node[l] = cs_sky.node[c0];
		cs_sky.node[l+1] = cs_sky.node[c1];
	}
	return n;
}
static void CS_SkyRebuild(model_t *wm)
{
	int i;
	qboolean subsky = false;
	vec3_t mins, maxs;
	cs_sky.model = wm;
	cs_sky.cnodes = wm ? wm->cnodes : NULL;
	cs_sky.nboxes = cs_sky.nnodes = 0;
	cs_sky.state = -1;
	cs_sky.why = "no world";
	if (!wm || wm->loadstate != MLS_LOADED)
		return;
	cs_sky.why = "no brush collision tree";
	if (!wm->cnodes)
		return;
	cs_sky.why = "not a brush world";
	if (wm->fromgame != fg_quake2 && wm->fromgame != fg_quake3 && !(wm->engineflags & MDLF_SOURCEBSP))
		return;
	cs_sky.nsub = 0;
	cs_sky.nsubbrush = 0;
	cs_sky.entframe = -1;
	for (i = 1; i < MAX_PRECACHE_MODELS; i++)
	{	//an inline model's brushes move with its entity: those with a sky/ side are tested where their entities are
		model_t *m = cl.model_precache[i];
		int was = cs_sky.nsubbrush;
		subsky = false;
		if (m && *m->name == '*' && m->loadstate == MLS_LOADED && m->cnodes && m->cnodes != wm->cnodes)
			BIH_EnumBrushes(m, m->mins, m->maxs, CS_SkySubSkyCB, &subsky);
		if (!subsky)
			continue;
		cs_sky.why = "too many sky-sided brush entities";
		if (cs_sky.nsub == countof(cs_sky.sub))
			return;
		cs_sky.subfirst[cs_sky.nsub] = was;
		cs_sky.sub[cs_sky.nsub++] = m;
	}
	cs_sky.subfirst[cs_sky.nsub] = cs_sky.nsubbrush;
	cs_sky.why = NULL;
	VectorSet(mins, -1e9, -1e9, -1e9);
	VectorSet(maxs, 1e9, 1e9, 1e9);
	BIH_EnumBrushes(wm, mins, maxs, CS_SkyBrushCB, NULL);
	cs_sky.state = 1;
	if (!cs_sky.nboxes)
		return;
	cs_sky.node = BZ_Realloc(cs_sky.node, sizeof(*cs_sky.node) * cs_sky.nboxes * 3);	//a binary tree with leaves of 1-4
	CS_SkyBuild_r(0, cs_sky.nboxes);
}
#define CS_SKYBOXSLACK 0.25f	//review: boxes grow by the brush-plane test's slack, so a graze the trace's own plane maths
							//rounds to a touch is never a slab-maths miss (it may only err towards "meets")
static qboolean CS_SkySegmentBox(const float *mins, const float *maxs, const vec3_t start, const vec3_t dir)
{	//slab test on t in [0,1], touching counts
	float t0 = 0, t1 = 1, a, b;
	int k;
	for (k = 0; k < 3; k++)
	{
		if (dir[k] == 0)
		{
			if (start[k] < mins[k] - CS_SKYBOXSLACK || start[k] > maxs[k] + CS_SKYBOXSLACK)
				return false;
			continue;
		}
		a = (mins[k] - CS_SKYBOXSLACK - start[k]) / dir[k];
		b = (maxs[k] + CS_SKYBOXSLACK - start[k]) / dir[k];
		if (a > b) { float t = a; a = b; b = t; }
		if (a > t0) t0 = a;
		if (b < t1) t1 = b;
		if (t0 > t1)
			return false;
	}
	return true;
}
static qboolean CS_SkySegment_r(int n, const vec3_t start, const vec3_t dir)
{
	const csskynode_t *nd = &cs_sky.node[n];
	int i;
	if (!CS_SkySegmentBox(nd->mins, nd->maxs, start, dir))
		return false;
	if (nd->count)
	{
		for (i = nd->first; i < nd->first + nd->count; i++)
			if (CS_SkySegmentBox(cs_sky.box[i], cs_sky.box[i]+3, start, dir) && CS_SkySegmentBrush(cs_sky.brush[i], start, dir))
				return true;
		return false;
	}
	return CS_SkySegment_r(nd->first, start, dir) || CS_SkySegment_r(nd->first+1, start, dir);
}
#endif
//review: a new world (Surf_NewMap) forgets the sky boxes -- a world reloaded into the same model_t, its tree at the
//same address, would otherwise keep the old load's brush and inline-model pointers
void CS_SkySegmentFlush(void)
{
#if defined(Q2BSPS) || defined(Q3BSPS)
	cs_sky.model = NULL;
	cs_sky.cnodes = NULL;
	cs_sky.state = 0;
	cs_sky.nsub = cs_sky.nent = 0;
	cs_sky.entframe = -1;
#endif
}
static void QCBUILTIN PF_cs_skysegment(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
#if defined(Q2BSPS) || defined(Q3BSPS)
	float *start = G_VECTOR(OFS_PARM0), *end = G_VECTOR(OFS_PARM1);
	vec3_t dir, s0;
	model_t *wm = cl.worldmodel;
	if (!wm || cs_sky.model != wm || cs_sky.cnodes != wm->cnodes)
		CS_SkyRebuild(wm);
	if (cs_sky.state < 0)
	{
		G_FLOAT(OFS_RETURN) = -1;
		return;
	}
	cs_sky.asked++;
	VectorCopy(start, s0);
	VectorSubtract(end, start, dir);
	if (cs_sky.nsub && cs_sky.entframe != host_framecount)
	{	//this frame's solid csqc entities wearing a sky-sided inline model
		int i, k;
		cs_sky.nent = 0;
		cs_sky.entframe = host_framecount;
		for (i = 1; i < *prinst->parms->num_edicts; i++)
		{
			csqcedict_t *e = (csqcedict_t*)EDICT_NUM_PB(prinst, i);
			model_t *m;
			int mi;
			if (ED_ISFREE(e) || e->v->solid == SOLID_NOT)
				continue;
			mi = e->v->modelindex;	//never CSQC_GetModelForIndex: that loads a csqc-precached model on first ask, mid-frame
			if (mi > 0 && mi < MAX_PRECACHE_MODELS)
				m = cl.model_precache[mi];
			else if (mi < 0 && mi > -MAX_CSMODELS)
				m = cl.model_csqcprecache[-mi];
			else
				continue;
			for (k = 0; k < cs_sky.nsub && m != cs_sky.sub[k]; k++)
				;
			if (k == cs_sky.nsub && !m && mi < 0 && *cl.model_csqcname[-mi] == '*')
				k = 0;	//a csqc-set inline model not loaded yet: its box counts, conservatively (a turned one's would too)
			if (k == cs_sky.nsub)
				continue;
			if (!m)
				k = -1;
			if (cs_sky.nent == countof(cs_sky.ent))
			{
				cs_sky.nent = -1;	//too many to say this frame: trace
				break;
			}
			VectorCopy(e->v->absmin, cs_sky.ent[cs_sky.nent]);
			VectorCopy(e->v->absmax, cs_sky.ent[cs_sky.nent]+3);
			VectorCopy(e->v->origin, cs_sky.entorg[cs_sky.nent]);
			cs_sky.entsub[cs_sky.nent] = (k < 0 || e->v->angles[0] || e->v->angles[1] || e->v->angles[2]) ? -1 : k;
			cs_sky.nent++;
		}
	}
	if (cs_sky.nsub && cs_sky.nent)
	{
		int k;
		qboolean hit = cs_sky.nent < 0;
		for (k = 0; k < cs_sky.nent && !hit; k++)
		{
			if (!CS_SkySegmentBox(cs_sky.ent[k], cs_sky.ent[k]+3, s0, dir))
				continue;
			if (cs_sky.entsub[k] < 0)
				hit = true;	//turned: its box is all this says
			else
			{	//unturned: the model's sky-sided brushes, in its space
				int j, sm = cs_sky.entsub[k];
				vec3_t ls;
				VectorSubtract(s0, cs_sky.entorg[k], ls);
				for (j = cs_sky.subfirst[sm]; j < cs_sky.subfirst[sm+1] && !hit; j++)
					hit = CS_SkySegmentBrush(cs_sky.subbrush[j], ls, dir);
			}
		}
		if (hit)
		{
			G_FLOAT(OFS_RETURN) = 1;
			return;
		}
	}
	if (!cs_sky.nboxes || !CS_SkySegment_r(0, s0, dir))
	{
		cs_sky.clear++;
		G_FLOAT(OFS_RETURN) = 0;
	}
	else
		G_FLOAT(OFS_RETURN) = 1;
#else
	G_FLOAT(OFS_RETURN) = -1;
#endif
}
static void CS_SkySegmentInfo_f(void)
{
#if defined(Q2BSPS) || defined(Q3BSPS)
	Con_Printf("skysegment_info: %s%s%s, %i sky-sided brush boxes, %i sky-sided brush models (%i solid entities last frame), %u asked, %u answered clear (%.1f%%)\n",
		cs_sky.state > 0 ? "answering" : cs_sky.state < 0 ? "refused: " : "not built", cs_sky.state < 0 && cs_sky.why ? cs_sky.why : "",
		cs_sky.state < 0 && cs_sky.why && *cs_sky.why == '*' ? " has a sky/ side" : "",
		cs_sky.nboxes, cs_sky.nsub, cs_sky.nent, cs_sky.asked, cs_sky.clear, cs_sky.asked ? 100.0 * cs_sky.clear / cs_sky.asked : 0.0);
	cs_sky.asked = cs_sky.clear = 0;
#endif
}

//clear scene, and set up the default stuff.
static void QCBUILTIN PF_R_ClearScene (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (R2D_Flush)
		R2D_Flush();

	if (prinst->callargc > 0)
		CSQC_ChangeLocalPlayer(G_FLOAT(OFS_PARM0));

	csqc_rebuildmatricies = true;
	csqc_dp_lastwas3d = true;	//cleared by the next drawpic.
	csqc_poly_shader = NULL;

	CL_DecayLights ();

#if defined(SKELETALOBJECTS) || defined(RAGDOLLS)
	skel_dodelete(&csqc_world);
#endif
	CL_ClearEntityLists();

	V_ClearRefdef(csqc_playerview);
	r_refdef.drawsbar = false;	//csqc defaults to no sbar.
	r_refdef.drawcrosshair = false;

	V_CalcRefdef(csqc_playerview);	//set up the defaults
}

void QCBUILTIN PF_R_GetViewFlag(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	viewflags parametertype = G_FLOAT(OFS_PARM0);
	float *r = G_VECTOR(OFS_RETURN);

	r[0] = 0;
	r[1] = 0;
	r[2] = 0;

#ifdef HAVE_LEGACY
	if (csqc_isdarkplaces && prinst == csqc_world.progs)
	{
		switch(parametertype)
		{
		case VF_VIEWPORT:
			r[0] = r_refdef.grect.width * (float)vid.pixelwidth / vid.width;;
			r[1] = r_refdef.grect.height * (float)vid.pixelheight / vid.height;
			return;
		case VF_SIZE_X:
			*r = r_refdef.grect.width * (float)vid.pixelwidth / vid.width;
			return;
		case VF_SIZE_Y:
			*r = r_refdef.grect.height * (float)vid.pixelheight / vid.height;
			return;
		case VF_SIZE:
			r[0] = r_refdef.grect.width * (float)vid.pixelwidth / vid.width;;
			r[1] = r_refdef.grect.height * (float)vid.pixelheight / vid.height;
			r[2] = 0;
			return;
		case VF_DP_MAINVIEW:
			r[0] = 1;
			return;
		case VF_DP_MINFPS_QUALITY:
			r[0] = 1;
			return;
		case VF_DP_CLEARSCREEN:
			r[0] = 0;
			return;
		case VF_DP_FOG_DENSITY:
			r[0] = r_refdef.globalfog.density;
			return;
		case VF_DP_FOG_COLOR:
			r[0] = r_refdef.globalfog.colour[0];
			r[1] = r_refdef.globalfog.colour[1];
			r[2] = r_refdef.globalfog.colour[2];
			return;
		case VF_DP_FOG_COLOR_R:
			r[0] = r_refdef.globalfog.colour[0];
			return;
		case VF_DP_FOG_COLOR_G:
			r[0] = r_refdef.globalfog.colour[1];
			return;
		case VF_DP_FOG_COLOR_B:
			r[0] = r_refdef.globalfog.colour[2];
			return;
		case VF_DP_FOG_ALPHA:
			r[0] = r_refdef.globalfog.alpha;
			return;
		case VF_DP_FOG_START:
		case VF_DP_FOG_END:
		case VF_DP_FOG_HEIGHT:
		case VF_DP_FOG_FADEDEPTH:
			return;
		default:
			break;
		}
	}
#endif

	switch(parametertype)
	{
nogameaccess:
		csqc_deprecated("PF_R_GetViewFlag: game access is blocked");
		break;
	case VF_ACTIVESEAT:
		if (prinst == csqc_world.progs)
			*r = csqc_playerseat;
		break;
	case VF_FOV:
		r[0] = r_refdef.fov_x;
		r[1] = r_refdef.fov_y;
		break;

	case VF_FOV_X:
		*r = r_refdef.fov_x;
		break;

	case VF_FOV_Y:
		*r = r_refdef.fov_y;
		break;

	case VF_AFOV:
		*r = r_refdef.afov;
		break;
	case VF_VIEWMODEL_AFOV:
		*r = r_refdef.viewmodel_afov;
		break;
	case VF_WORLDONLY:
		*r = Surf_WorldOnlyView(csqc_playerview);
		break;
	case VF_MOTIONVEL:	//FTESurf P2276
		VectorCopy(r_refdef.motionvel, r);
		break;

	case VF_SKYROOM_CAMERA:
		if (r_refdef.skyroom_enabled)
			VectorCopy(r_refdef.skyroom_pos, r);
		else
			VectorClear(r);	//not really correct, but no other way to really signal this. -0? yuck.
		break;

	case VF_ORIGIN:
		if (csqc_nogameaccess && prinst == csqc_world.progs)
			goto nogameaccess;
		VectorCopy(r_refdef.vieworg, r);
		break;

	case VF_ORIGIN_Z:
	case VF_ORIGIN_X:
	case VF_ORIGIN_Y:
		if (csqc_nogameaccess && prinst == csqc_world.progs)
			goto nogameaccess;
		*r = r_refdef.vieworg[parametertype-VF_ORIGIN_X];
		break;

	case VF_ANGLES:
		if (csqc_nogameaccess && prinst == csqc_world.progs)
			goto nogameaccess;
		VectorCopy(r_refdef.viewangles, r);
		break;
	case VF_ANGLES_X:
	case VF_ANGLES_Y:
	case VF_ANGLES_Z:
		if (csqc_nogameaccess && prinst == csqc_world.progs)
			goto nogameaccess;
		*r = r_refdef.viewangles[parametertype-VF_ANGLES_X];
		break;

	case VF_VRBASEORIENTATION:
		if (csqc_nogameaccess && prinst == csqc_world.progs)
			goto nogameaccess;
		VectorCopy(r_refdef.base_angles, r);
		break;

	case VF_CL_VIEWANGLES_V:
		if (csqc_nogameaccess && prinst == csqc_world.progs)
			goto nogameaccess;
		if (csqc_playerview)
			VectorCopy(csqc_playerview->viewangles, r);
		break;
	case VF_CL_VIEWANGLES_X:
	case VF_CL_VIEWANGLES_Y:
	case VF_CL_VIEWANGLES_Z:
		if (csqc_nogameaccess && prinst == csqc_world.progs)
			goto nogameaccess;
		if (csqc_playerview)
			*r = csqc_playerview->viewangles[parametertype-VF_CL_VIEWANGLES_X];
		break;

	case VF_CARTESIAN_ANGLES:
		if (csqc_nogameaccess && prinst == csqc_world.progs)
			goto nogameaccess;
		Con_Printf(CON_WARNING "WARNING: CARTESIAN ANGLES ARE NOT YET SUPPORTED!\n");
		break;

	case VF_VIEWPORT:
		r[0] = r_refdef.grect.width;
		r[1] = r_refdef.grect.height;
		break;

	case VF_SIZE_X:
		*r = r_refdef.grect.width;
		break;
	case VF_SIZE_Y:
		*r = r_refdef.grect.height;
		break;
	case VF_SIZE:
		r[0] = r_refdef.grect.width;
		r[1] = r_refdef.grect.height;
		r[2] = 0;
		break;

	case VF_MIN_X:
		*r = r_refdef.grect.x;
		break;
	case VF_MIN_Y:
		*r = r_refdef.grect.y;
		break;
	case VF_MIN:
		r[0] = r_refdef.grect.x;
		r[1] = r_refdef.grect.y;
		break;

	case VF_MINDIST:
		*r = r_refdef.mindist;
		break;
	case VF_MAXDIST:
		*r = r_refdef.maxdist;
		break;

	case VF_DRAWWORLD:
		*r = !(r_refdef.flags&RDF_NOWORLDMODEL);
		break;
	case VF_RT_COVERAGE:	//FTESurf Patch 871: -1 while any other target is bound (screenshot_mega, a capture,
						//CSQC's own): switching back from a coverage target returns to the screen, not to it
		*r = (vid.framebuffer || (*r_refdef.rt_destcolour[0].texname && !r2d_coverage)) ? -1 : r2d_coverage;
		break;
	case VF_ENGINESBAR:
		*r = r_refdef.drawsbar;
		break;
	case VF_DRAWCROSSHAIR:
		*r = r_refdef.drawcrosshair;
		break;

	case VF_PERSPECTIVE:
		*r = r_refdef.useperspective;
		break;

	case VF_PROJECTIONOFFSET:
		r[0] = r_refdef.projectionoffset[0];
		r[1] = r_refdef.projectionoffset[1];
		break;

	case VF_SCREENVSIZE:
		r[0] = vid.width;
		r[1] = vid.height;
		break;
	case VF_SCREENPSIZE:
		r[0] = vid.rotpixelwidth;
		r[1] = vid.rotpixelheight;
		break;
	case VF_PIXELPSCALE:
		r[0] = vid.dpi_x;
		r[1] = vid.dpi_y;
		r[2] = vid.dpi_y/vid.dpi_x;	//aspect
		break;

	default:
		Con_DPrintf("GetViewFlag: %i not recognised\n", parametertype);
		break;
	}
}
uploadfmt_t PR_TranslateTextureFormat(int qcformat)
{
	switch(qcformat)
	{
	case 1: return PTI_RGBA8;
	case 2: return PTI_RGBA16F;
	case 3: return PTI_RGBA32F;

	case 4: return PTI_DEPTH16;
	case 5: return PTI_DEPTH24;
	case 6: return PTI_DEPTH32;

	case 7: return PTI_R8;
	case 8: return PTI_R16F;
	case 9: return PTI_R32F;

	case 10: return PTI_A2BGR10;
	case 11: return PTI_RGB565;
	case 12: return PTI_RGBA4444;
	case 13: return PTI_RG8;
	case 14: return PTI_RGB32F;

	case 15: return TF_8PAL24;
	case 16: return TF_8PAL32;

	default:
		qcformat = -qcformat;
		if ((unsigned int)qcformat < PTI_MAX)
			return qcformat;
		return PTI_INVALID;
	}
}
int PR_UnTranslateTextureFormat(uploadfmt_t pixelformat)
{
	switch(pixelformat)
	{
	case PTI_RGBA8:		return 1;
	case PTI_RGBA16F:	return 2;
	case PTI_RGBA32F:	return 3;

	case PTI_DEPTH16:	return 4;
	case PTI_DEPTH24:	return 5;
	case PTI_DEPTH32:	return 6;

	case PTI_R8:		return 7;
	case PTI_R16F:		return 8;
	case PTI_R32F:		return 9;

	case PTI_A2BGR10:	return 10;
	case PTI_RGB565:	return 11;
	case PTI_RGBA4444:	return 12;
	case PTI_RG8:		return 13;
	case PTI_RGB32F:	return 14;

	case TF_8PAL24:		return 15;
	case TF_8PAL32:		return 16;

	default:return -pixelformat;
	}
}
void QCBUILTIN PF_R_SetViewFlag(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	viewflags parametertype = G_FLOAT(OFS_PARM0);
	float *p = G_VECTOR(OFS_PARM1);

	if (prinst->callargc < 2)
	{
		csqc_deprecated("PF_R_SetViewFlag called with wrong argument count\n");
		PF_R_GetViewFlag(prinst, pr_globals);
		return;
	}

	if (R2D_Flush)
		R2D_Flush();

	csqc_rebuildmatricies = true;
	G_FLOAT(OFS_RETURN) = 1;

#ifdef HAVE_LEGACY
	if (csqc_isdarkplaces && prinst == csqc_world.progs)
	{
		switch(parametertype)
		{
		case VF_VIEWPORT:
			r_refdef.grect.x = p[0] * (float)vid.width / vid.pixelwidth;
			r_refdef.grect.y = p[1] * (float)vid.height / vid.pixelheight;
			p = G_VECTOR(OFS_PARM2);
			r_refdef.grect.width = p[0] * (float)vid.width / vid.pixelwidth;
			r_refdef.grect.height = p[1] * (float)vid.height / vid.pixelheight;
			r_refdef.dirty |= RDFD_FOV;
			return;
		case VF_SIZE_X:
			r_refdef.grect.width = *p * (float)vid.width / vid.pixelwidth;
			r_refdef.dirty |= RDFD_FOV;
			return;
		case VF_SIZE_Y:
			r_refdef.grect.height = *p * (float)vid.height / vid.pixelheight;
			r_refdef.dirty |= RDFD_FOV;
			return;
		case VF_SIZE:
			r_refdef.grect.width = p[0] * (float)vid.width / vid.pixelwidth;
			r_refdef.grect.height = p[1] * (float)vid.height / vid.pixelheight;
			r_refdef.dirty |= RDFD_FOV;
			return;
		case VF_DP_MAINVIEW:
		case VF_DP_MINFPS_QUALITY:
		case VF_DP_CLEARSCREEN:
		case VF_DP_FOG_DENSITY:
		case VF_DP_FOG_COLOR:
		case VF_DP_FOG_COLOR_R:
		case VF_DP_FOG_COLOR_G:
		case VF_DP_FOG_COLOR_B:
		case VF_DP_FOG_ALPHA:
		case VF_DP_FOG_START:
		case VF_DP_FOG_END:
		case VF_DP_FOG_HEIGHT:
		case VF_DP_FOG_FADEDEPTH:
			return;
		default:
			break;
		}
	}
#endif

	switch(parametertype)
	{
	case VF_ACTIVESEAT:
		if (prinst == csqc_world.progs)
		{
			if (csqc_playerseat != (int)*p)
			{
				CSQC_ChangeLocalPlayer(*p);
				if (prinst->callargc < 3 || G_FLOAT(OFS_PARM2))
					V_CalcRefdef(csqc_playerview);	//set up the default position+angles for the named player.
			}
		}
		break;
	case VF_VIEWENTITY:
		//switches over EXTERNALMODEL flags and clears WEAPONMODEL flagged entities.
		//FIXME: make affect addentities(MASK_ENGINE) calls too.
		V_EditExternalModels(*p, NULL, 0);
		break;
	case VF_FOV:
		//explicit fov overrides aproximate fov
		r_refdef.afov = 0;
		r_refdef.fov_x = p[0];
		r_refdef.fov_y = p[1];
		r_refdef.fovv_x = r_refdef.fovv_y = 0;
		r_refdef.dirty |= RDFD_FOV;
		break;

	case VF_FOV_X:
		r_refdef.afov = 0;
		r_refdef.fov_x = *p;
		r_refdef.fovv_x = r_refdef.fovv_y = 0;
		r_refdef.dirty |= RDFD_FOV;
		break;

	case VF_FOV_Y:
		r_refdef.afov = 0;
		r_refdef.fov_y = *p;
		r_refdef.fovv_x = r_refdef.fovv_y = 0;
		r_refdef.dirty |= RDFD_FOV;
		break;

	case VF_AFOV:
		r_refdef.afov = *p;
		r_refdef.fov_x = r_refdef.fov_y = 0;
		r_refdef.fovv_x = r_refdef.fovv_y = 0;
		r_refdef.dirty |= RDFD_FOV;
		break;

	case VF_VIEWMODEL_AFOV:
		if (!isfinite(*p) || *p < -1 || *p >= 180 || (*p < 0 && *p != -1))
		{
			G_FLOAT(OFS_RETURN) = false;
			break;
		}
		r_refdef.viewmodel_afov = *p;
		r_refdef.fovv_x = r_refdef.fovv_y = 0;
		r_refdef.dirty |= RDFD_FOV;
		break;

	case VF_MOTIONVEL:	//FTESurf P2276: r_speedblur's camera velocity for this view
		if (!isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2]))
		{
			G_FLOAT(OFS_RETURN) = false;
			break;
		}
		VectorCopy(p, r_refdef.motionvel);
		r_refdef.motionvel_known = true;
		break;

	case VF_SKYROOM_CAMERA:
		r_refdef.skyroom_enabled = true;
		VectorCopy(p, r_refdef.skyroom_pos);
		if (prinst->callargc >= 4)
		{
			VectorCopy(G_VECTOR(OFS_PARM2), r_refdef.skyroom_spin);
			r_refdef.skyroom_spin[3] = G_FLOAT(OFS_PARM3);
		}
		else
			Vector4Set(r_refdef.skyroom_spin, 0, 0, 0, 0);
		// FTESurf Patch 758: an optional parallax scale. R_DrawSkyroom moves the
		// camera by (that view's eye - this eye) / scale, so a view through a
		// portal sees the sky from its own eye.
		VectorCopy(r_refdef.vieworg, r_refdef.skyroom_eye);
		r_refdef.skyroom_scale = (prinst->callargc >= 5) ? G_FLOAT(OFS_PARM4) : 0;
		break;

	case VF_ORIGIN:
		VectorCopy(p, r_refdef.vieworg);
		//FTESurf Patch 1230: a view into a render target (the aura's mask) is not the player's
		//view, and zeroing its stair smoothing every frame stopped the smoothing. screenshot_mega's is.
		if (csqc_playerview && (!*r_refdef.rt_destcolour[0].texname || !strcmp(r_refdef.rt_destcolour[0].texname, "megascreeny")))
			csqc_playerview->crouch = 0;
		break;

	case VF_ORIGIN_Z:
		if (csqc_playerview && (!*r_refdef.rt_destcolour[0].texname || !strcmp(r_refdef.rt_destcolour[0].texname, "megascreeny")))
			csqc_playerview->crouch = 0;
	case VF_ORIGIN_X:
	case VF_ORIGIN_Y:
		r_refdef.vieworg[parametertype-VF_ORIGIN_X] = *p;
		break;

	case VF_ANGLES:
		VectorCopy(p, r_refdef.viewangles);
		break;
	case VF_ANGLES_X:
	case VF_ANGLES_Y:
	case VF_ANGLES_Z:
		r_refdef.viewangles[parametertype-VF_ANGLES_X] = *p;
		break;

	case VF_VRBASEORIENTATION:
		in_vraim.ival = 0;	//csqc mod with explicit vr stuff.
		r_refdef.base_known = true;
		VectorCopy(p, r_refdef.base_angles);
		VectorCopy(G_VECTOR(OFS_PARM2), r_refdef.base_origin);
		break;

	case VF_CL_VIEWANGLES_V:
		if (csqc_playerview)
			VectorCopy(p, csqc_playerview->viewangles);
		break;
	case VF_CL_VIEWANGLES_X:
	case VF_CL_VIEWANGLES_Y:
	case VF_CL_VIEWANGLES_Z:
		if (csqc_playerview)
			csqc_playerview->viewangles[parametertype-VF_CL_VIEWANGLES_X] = *p;
		break;

	case VF_CARTESIAN_ANGLES:
		Con_Printf(CON_WARNING "WARNING: CARTESIAN ANGLES ARE NOT YET SUPPORTED!\n");
		break;

	case VF_VIEWPORT:
		r_refdef.grect.x = p[0];
		r_refdef.grect.y = p[1];
		p = G_VECTOR(OFS_PARM2);
		r_refdef.grect.width = p[0];
		r_refdef.grect.height = p[1];
		r_refdef.dirty |= RDFD_FOV;
		break;

	case VF_SIZE_X:
		r_refdef.grect.width = *p;
		r_refdef.dirty |= RDFD_FOV;
		break;
	case VF_SIZE_Y:
		r_refdef.grect.height = *p;
		r_refdef.dirty |= RDFD_FOV;
		break;
	case VF_SIZE:
		r_refdef.grect.width = p[0];
		r_refdef.grect.height = p[1];
		r_refdef.dirty |= RDFD_FOV;
		break;

	case VF_MIN_X:
		r_refdef.grect.x = *p;
		break;
	case VF_MIN_Y:
		r_refdef.grect.y = *p;
		break;
	case VF_MIN:
		r_refdef.grect.x = p[0];
		r_refdef.grect.y = p[1];
		break;
	case VF_MINDIST:
		r_refdef.mindist = *p;
		r_refdef.flags |= RDF_EXPLICITMINDIST;
		break;
	case VF_MAXDIST:
		r_refdef.maxdist = *p;
		break;

	case VF_DRAWWORLD:
		r_refdef.flags = (r_refdef.flags&~RDF_NOWORLDMODEL) | (*p?0:RDF_NOWORLDMODEL);
		break;
	case VF_RT_COVERAGE:	//FTESurf Patch 871: the 2D drawn before the switch keeps the blends it was queued with
		if (R2D_Flush)
			R2D_Flush();
		r2d_coverage = !!*p;
		break;
	case VF_ENGINESBAR:
		r_refdef.drawsbar = !!*p;
		break;
	case VF_DRAWCROSSHAIR:
		r_refdef.drawcrosshair = *p;
		break;

	case VF_PERSPECTIVE:
		r_refdef.useperspective = *p;
		break;

	case VF_PROJECTIONOFFSET:
		r_refdef.projectionoffset[0] = p[0];
		r_refdef.projectionoffset[1] = p[1];
		break;

	case VF_RT_DESTCOLOUR0:
	case VF_RT_DESTCOLOUR1:
	case VF_RT_DESTCOLOUR2:
	case VF_RT_DESTCOLOUR3:
	case VF_RT_DESTCOLOUR4:
	case VF_RT_DESTCOLOUR5:
	case VF_RT_DESTCOLOUR6:
	case VF_RT_DESTCOLOUR7:
		{
			int i = parametertype - VF_RT_DESTCOLOUR0;
			Q_strncpyz(r_refdef.rt_destcolour[i].texname, PR_GetStringOfs(prinst, OFS_PARM1), sizeof(r_refdef.rt_destcolour[i].texname));
			if (prinst->callargc >= 4 && *r_refdef.rt_destcolour[i].texname)
			{
				int fmt = G_FLOAT(OFS_PARM2);
				float *size = G_VECTOR(OFS_PARM3);
				if (fmt < 0)
					R2D_RT_Configure(r_refdef.rt_destcolour[i].texname, size[0], size[1], PR_TranslateTextureFormat(-fmt), (RT_IMAGEFLAGS&~IF_LINEAR)|IF_NEAREST);
				else
					R2D_RT_Configure(r_refdef.rt_destcolour[i].texname, size[0], size[1], PR_TranslateTextureFormat(fmt), RT_IMAGEFLAGS);
			}
			BE_RenderToTextureUpdate2d(true);
		}
		break;
	case VF_RT_SOURCECOLOUR:
		Q_strncpyz(r_refdef.rt_sourcecolour.texname, PR_GetStringOfs(prinst, OFS_PARM1), sizeof(r_refdef.rt_sourcecolour));
		if (prinst->callargc >= 4 && *r_refdef.rt_sourcecolour.texname)
		{
			int fmt = G_FLOAT(OFS_PARM2);
			float *size = G_VECTOR(OFS_PARM3);
			if (fmt < 0)
				R2D_RT_Configure(r_refdef.rt_sourcecolour.texname, size[0], size[1], PR_TranslateTextureFormat(-fmt), (RT_IMAGEFLAGS&~IF_LINEAR)|IF_NEAREST);
			else
				R2D_RT_Configure(r_refdef.rt_sourcecolour.texname, size[0], size[1], PR_TranslateTextureFormat(fmt), RT_IMAGEFLAGS);
		}
		BE_RenderToTextureUpdate2d(false);
		break;
	case VF_RT_DEPTH:
		Q_strncpyz(r_refdef.rt_depth.texname, PR_GetStringOfs(prinst, OFS_PARM1), sizeof(r_refdef.rt_depth.texname));
		if (prinst->callargc >= 4 && *r_refdef.rt_depth.texname)
		{
			int fmt = G_FLOAT(OFS_PARM2);
			float *size = G_VECTOR(OFS_PARM3);
			if (fmt < 0)
				R2D_RT_Configure(r_refdef.rt_depth.texname, size[0], size[1], PR_TranslateTextureFormat(-fmt), (RT_IMAGEFLAGS&~IF_LINEAR)|IF_NEAREST);
			else
				R2D_RT_Configure(r_refdef.rt_depth.texname, size[0], size[1], PR_TranslateTextureFormat(fmt), RT_IMAGEFLAGS);
		}
		BE_RenderToTextureUpdate2d(false);
		break;
	case VF_RT_RIPPLE:
		Q_strncpyz(r_refdef.rt_ripplemap.texname, PR_GetStringOfs(prinst, OFS_PARM1), sizeof(r_refdef.rt_ripplemap.texname));
		if (prinst->callargc >= 4 && *r_refdef.rt_ripplemap.texname)
		{
			int fmt = G_FLOAT(OFS_PARM2);
			float *size = G_VECTOR(OFS_PARM3);
			if (fmt < 0)
				R2D_RT_Configure(r_refdef.rt_ripplemap.texname, size[0], size[1], PR_TranslateTextureFormat(-fmt), (RT_IMAGEFLAGS&~IF_LINEAR)|IF_NEAREST);
			else
				R2D_RT_Configure(r_refdef.rt_ripplemap.texname, size[0], size[1], PR_TranslateTextureFormat(fmt), RT_IMAGEFLAGS);
		}
		BE_RenderToTextureUpdate2d(false);
		break;

	case VF_ENVMAP:
		Q_strncpyz(r_refdef.nearenvmap.texname, PR_GetStringOfs(prinst, OFS_PARM1), sizeof(r_refdef.nearenvmap.texname));
		BE_RenderToTextureUpdate2d(false);
		break;

	case VF_USERDATA:
		{
			int qcptr = G_INT(OFS_PARM1);
			int size = G_INT(OFS_PARM2);
			void *ptr;

			if (size > sizeof(r_refdef.userdata))
				size = sizeof(r_refdef.userdata);

			//validates the pointer.
			if (qcptr < 0 || qcptr+size >= prinst->stringtablesize || size < 0)
			{
				PR_BIError(prinst, "PF_R_SetViewFlag: invalid pointer\n");
				return;
			}
			ptr = (prinst->stringtable + qcptr);
			memcpy(r_refdef.userdata, ptr, size);
			if (qrenderer == QR_VULKAN)
				BE_RenderToTextureUpdate2d(false);	//its w_user is in the entity block; GL sets the uniform per draw
		}
		break;

	default:
		Con_DPrintf("SetViewFlag: %i not recognised\n", parametertype);
		G_FLOAT(OFS_RETURN) = 0;
		break;
	}
}

void R2D_PolyBlend (void);
void R_DrawNameTags(void);
//FTESurf Patch 1698: checkpvs for CSQC, on a Source map under r_entpvs_source, with the entity cull's rules
//(gl_alias.c BE_GenModelBatches): no record is visible, an eye in solid judges from the last good cluster (Patch
//138) with no area unless the void overview draws everything, area 0 tests no area, r_novis nothing, an unvised map
//areas only. Rows are kept for the last few clusters asked (portal eyes take turns with the main one).
#define CS_PVSROWS 40	//FTESurf Patch 1907: was 8; the main eye, the 3D sky's and up to LPD_MAXEYES (32) portal eyes take turns per probe
//the cluster PF_cs_checkpvs judges an eye from
static int CS_PVSCluster(model_t *w, const vec3_t org, int *area)
{
	extern int Surf_LastGoodCluster(model_t *w);
	extern qboolean Surf_MainVoidView(void);
	int cluster = w->funcs.ClusterForPoint(w, org, area);
	if (cluster < 0)
	{
		cluster = Surf_MainVoidView() ? -1 : Surf_LastGoodCluster(w);
		*area = 0;
	}
	return cluster;
}
//FTESurf Patch 2717: float(string shader, void *verts, int *tris, int surfs) worldmesh_set: cl_ents.c's static mesh on the
//world, in place of the last one. verts: xyz, st, rgba (addtrisoup_simple's), three to a triangle, surface after surface;
//tris: the triangles of each surface. 0: not taken. No surfaces: just drops it.
static void QCBUILTIN PF_cs_worldmesh_set(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *shadername = PR_GetStringOfs(prinst, OFS_PARM0);
	unsigned int vertsptr = G_INT(OFS_PARM1), trisptr = G_INT(OFS_PARM2), surfs = G_INT(OFS_PARM3), s;
	unsigned int size = prinst->stringtablesize;
	size_t verts = 0;
	const int *tris;
	G_FLOAT(OFS_RETURN) = 0;
	if (!surfs)
	{
		CL_WorldMesh_Free();
		return;
	}
	if (!trisptr || (trisptr & 3) || trisptr >= size || surfs > (size-trisptr)/sizeof(int))
	{
		PR_BIError(prinst, "worldmesh_set: invalid surface pointer\n");
		return;
	}
	tris = (const int*)(prinst->stringtable + trisptr);
	for (s = 0; s < surfs; s++)
	{
		if (tris[s] < 0 || tris[s] > 0x1000000)
		{
			PR_BIError(prinst, "worldmesh_set: invalid triangle count\n");
			return;
		}
		verts += (size_t)tris[s]*3;
	}
	if (!vertsptr || (vertsptr & 3) || vertsptr >= size || verts > (size-vertsptr)/(sizeof(float)*9))
	{
		PR_BIError(prinst, "worldmesh_set: invalid vertex pointer\n");
		return;
	}
	G_FLOAT(OFS_RETURN) = CL_WorldMesh_Set(shadername, (const float*)(prinst->stringtable + vertsptr), tris, surfs, verts);
}
//float(float reach) worldmesh_draw: it joins this scene (clearscene takes it out), up to reach units from each view's eye.
static void QCBUILTIN PF_cs_worldmesh_draw(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = CL_WorldMesh_Draw(G_FLOAT(OFS_PARM0));
}
//vector() worldmesh_stats: surfaces the last main view drew, and how many its reach and frustum offered
static void QCBUILTIN PF_cs_worldmesh_stats(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	unsigned int drawn, offered;
	CL_WorldMesh_Report(&drawn, &offered);
	VectorSet(G_VECTOR(OFS_RETURN), drawn, offered, 0);
}
//FTESurf Patch 1907: float(vector eye) pvscluster: that cluster, so QC can renew checkpvs answers it caches the frame the
//eye changes cluster; -2 when checkpvs is not judging by clusters (not a Source map under r_entpvs_source).
static void QCBUILTIN PF_cs_pvscluster(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	extern qboolean R_EntPVSSource(void);
	int area;
	if (!R_EntPVSSource() || !cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED)
		G_FLOAT(OFS_RETURN) = -2;
	else
		G_FLOAT(OFS_RETURN) = CS_PVSCluster(cl.worldmodel, G_VECTOR(OFS_PARM0), &area);
}
static void QCBUILTIN PF_cs_checkpvs(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	extern qboolean R_EntPVSSource(void);
	extern qbyte *Surf_AllVis(model_t *w);
	static struct { pvsbuffer_t buf; model_t *w; void *vis; int cluster; unsigned int used; } rows[CS_PVSROWS];
	static unsigned int rowclock;
	model_t *w = cl.worldmodel;
	wedict_t *ent;
	int cluster, area, areas[2], i, pick;
	qbyte *pvs;
	if (!R_EntPVSSource())
	{
		PF_checkpvs(prinst, pr_globals);
		return;
	}
	ent = G_WEDICT(prinst, OFS_PARM1);
	if (!ent->pvsinfo.num_leafs)
	{
		G_FLOAT(OFS_RETURN) = true;
		return;
	}
	cluster = CS_PVSCluster(w, G_VECTOR(OFS_PARM0), &area);
	if (r_novis.ival)
		pvs = NULL;
	else if (!w->vis)
		pvs = Surf_AllVis(w);
	else if (cluster < 0)
		pvs = NULL;
	else
	{
		for (i = 0, pick = 0; i < CS_PVSROWS; i++)
		{
			if (rows[i].w == w && rows[i].vis == w->vis && rows[i].cluster == cluster && rows[i].buf.buffersize >= w->pvsbytes)
				break;
			if (rows[i].used < rows[pick].used)
				pick = i;
		}
		if (i == CS_PVSROWS)
		{
			i = pick;
			w->funcs.ClusterPVS(w, cluster, &rows[i].buf, PVM_REPLACE);
			rows[i].w = w;
			rows[i].vis = w->vis;
			rows[i].cluster = cluster;
		}
		rows[i].used = ++rowclock;
		pvs = rows[i].buf.buffer;
	}
	if (!pvs)
	{
		G_FLOAT(OFS_RETURN) = true;	//nothing to judge from
		return;
	}
	areas[0] = 1;
	areas[1] = area;
	G_FLOAT(OFS_RETURN) = w->funcs.EdictInFatPVS(w, &ent->pvsinfo, pvs, area > 0 ? areas : NULL);
	{	//FTESurf Patch 1823: an overflowed record answers by the leaves its link box touches, as the entity cull does
		extern cvar_t r_entpvs_exact;
		if (G_FLOAT(OFS_RETURN) && ent->pvsinfo.num_leafs == -1 && r_entpvs_exact.ival && ent->v->absmin[0] <= ent->v->absmax[0])
		{	//the box the cull judges it by (CopyCSQCEdictToEntity): links ignore .scale and can be stale
			model_t *m = CSQC_GetModelForIndex(ent->v->modelindex);
			vec3_t amin, amax;
			VectorCopy(ent->v->absmin, amin);
			VectorCopy(ent->v->absmax, amax);
			if (m && m->loadstate == MLS_LOADED)
			{
				float r = (m->radius > 0 ? m->radius : RadiusFromBounds(m->mins, m->maxs)) * (ent->xv->scale ? fabs(ent->xv->scale) : 1);
				for (i = 0; i < 3; i++)
				{
					amin[i] = min(amin[i], ent->v->origin[i] - r);
					amax[i] = max(amax[i], ent->v->origin[i] + r);
				}
			}
			G_FLOAT(OFS_RETURN) = R_EntPVSSplit(w, amin, amax, pvs, 0);
		}
	}
}

static void QCBUILTIN PF_R_RenderScene(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	qboolean scissored;
	qboolean worldonly = Surf_WorldOnlyView(csqc_playerview);
	static qboolean lastworldonly;
	//FTESurf Patch 1230: not screenshot_mega's target, which is the screen view at another size
	qboolean rtview = *r_refdef.rt_destcolour[0].texname && strcmp(r_refdef.rt_destcolour[0].texname, "megascreeny");
	vrect_t oldvrect = r_refdef.vrect;
	pxrect_t oldpxrect = r_refdef.pxrect;

	if (R2D_Flush)
		R2D_Flush();
	csqc_poly_shader = NULL;

	if (csqc_worldchanged)
	{
		csqc_worldchanged = false;
		cl.worldmodel = r_worldentity.model = csqc_world.worldmodel;
		if (cl.worldmodel)
			FS_LoadMapPackFile(cl.worldmodel->name, cl.worldmodel->archive);
		Surf_NewMap(csqc_world.worldmodel);
		CL_UpdateWindowTitle();

		World_RBE_Shutdown(&csqc_world);
		World_RBE_Start(&csqc_world);
	}
#if defined(USERBE) && defined(RAGDOLL)
	CSQC_RagKick();	//FTESurf Patch 2281: the frame's QC has read the bodies; drawing does not
#endif

	R2D_ImageColours(1,1,1,1);	//apparently does matter.

	r_refdef.flags &= ~RDF_WORLDONLY;
	if (worldonly)
		r_refdef.flags |= RDF_WORLDONLY;
	if (!r_refdef.recurse && (!*r_refdef.rt_destcolour[0].texname || !strcmp(r_refdef.rt_destcolour[0].texname, "megascreeny")))
	{
		//P1345: discard hidden transient state at either edge, never replay it on reentry.
		if (worldonly != lastworldonly && cl.splitclients <= 1 && pe)
		{	//FTESurf Patch 1701: particles only, not every type's shader (p_script.c)
#ifdef PSET_SCRIPT
			extern qboolean pscript_clearkeeplooks;
			pscript_clearkeeplooks = true;
			P_ClearParticles();
			pscript_clearkeeplooks = false;
#else
			P_ClearParticles();
#endif
		}
		lastworldonly = worldonly;
	}
	//P1348: suppressed scenes must still retire the previous light epoch.
	if (cl.worldmodel)
		R_PushDlights ();

	r_refdef.playerview = csqc_playerview;

	V_ApplyRefdef();
	V_CalcGunPositionAngle(csqc_playerview, V_CalcBob(csqc_playerview, true));

	prinst->ProfileExclude(prinst, true);	//FTESurf Patch 800: the 3D view has its own r_budget groups
	R_RenderView();
	prinst->ProfileExclude(prinst, false);
	if (!worldonly)
		R2D_PolyBlend ();

	if (r_refdef.grect.x || r_refdef.grect.y || r_refdef.grect.width != vid.fbvwidth || r_refdef.grect.height != vid.fbvheight)
	{
		srect_t srect;
		srect.x = (float)r_refdef.grect.x / vid.fbvwidth;
		srect.y = (float)r_refdef.grect.y / vid.fbvheight;
		srect.width = (float)r_refdef.grect.width / vid.fbvwidth;
		srect.height = (float)r_refdef.grect.height / vid.fbvheight;
		srect.dmin = -99999;
		srect.dmax = 99999;
		srect.y = (1-srect.y) - srect.height;
		BE_Scissor(&srect);
		scissored = true;
	}
	else
		scissored = false;

	if (!vrui.enabled)	//when we're using the vrui, this stuff needs to be part of the scene, drawn seperately for each eye
	{
		if (!worldonly)
			R_DrawNameTags();
#ifdef RTLIGHTS
		R_EditLights_DrawInfo();
#endif

		if (r_refdef.drawsbar)
		{
#ifdef PLUGINS
			Plug_SBar (r_refdef.playerview);
#else
			if (Sbar_ShouldDraw(r_refdef.playerview))
			{
				SCR_TileClear (sb_lines);
				Sbar_Draw (r_refdef.playerview);
				Sbar_DrawScoreboard (r_refdef.playerview);
			}
			else
				SCR_TileClear (0);
#endif

			if (!Key_Dest_Has(kdm_menu|kdm_cwindows))
			{
				if (cl.intermissionmode == IM_NQFINALE || cl.intermissionmode == IM_NQCUTSCENE || cl.intermissionmode == IM_H2FINALE)
				{
					SCR_CheckDrawCenterString ();
				}
				else if (cl.intermissionmode != IM_NONE)
				{
					Sbar_IntermissionOverlay (r_refdef.playerview);
				}
			}

			SCR_ShowPics_Draw();
		}

		if (r_refdef.drawcrosshair)
			R2D_DrawCrosshair();
	}

	if (scissored)
	{
		if (R2D_Flush)
			R2D_Flush();

		BE_Scissor(NULL);
	}
	if (rtview)
	{	//FTESurf Patch 1230: project() before the next screen view reads vrect; leave it the screen's.
		r_refdef.vrect = oldvrect;
		r_refdef.pxrect = oldpxrect;
		csqc_rebuildmatricies = true;
	}
}

static void QCBUILTIN PF_cs_getstat_int(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int stnum = G_FLOAT(OFS_PARM0);
	if (stnum < 0 || stnum >= MAX_CL_STATS)
	{
		G_INT(OFS_RETURN) = 0;
		PR_RunWarning(prinst, "PF_cs_getstat_int: invalid stat index (%i)\n", stnum);
	}
	else if (stnum >= 128 && csqc_isdarkplaces && cls.protocol != CP_NETQUAKE && !CPNQ_IS_DP)
	{	//dpp7 stats are fucked.
		G_FLOAT(OFS_RETURN) = csqc_playerview->statsf[stnum];
		csqc_deprecated("hacked stat type");
	}
	else
		G_INT(OFS_RETURN) = csqc_playerview->stats[stnum];
}
// float(float request, float seedframe) sourcepractice_predictreset
static void QCBUILTIN PF_cs_sourcepractice_predictreset(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = 0;
	if (prinst != csqcprogs || prinst->callargc != 2 || csqc_playerseat != 0 ||
		csqc_playerview != &cl.playerview[0])
		return;
	G_FLOAT(OFS_RETURN) = CL_SourcePracticePredictReset(csqc_playerseat,
		G_FLOAT(OFS_PARM0), G_FLOAT(OFS_PARM1));
}

static void QCBUILTIN PF_cs_getstat_float(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{	//read a numeric stat into a qc float.
	//if bits offsets are specified, reads explicitly the integer version of the stat, allowing high bits to be read for items2/serverflags. the float stat should have the same value, just with lower precision as a float can't hold a 32bit value. maybe we should just use doubles.

	int stnum = G_FLOAT(OFS_PARM0);
	if (stnum < 0 || stnum >= MAX_CL_STATS)
	{
		G_FLOAT(OFS_RETURN) = 0;
		PR_RunWarning(prinst, "PF_cs_getstat_float: invalid stat index (%i)\n", stnum);
	}
	else if (prinst->callargc > 1)
	{	//like getstati but with partial itof
		int val = csqc_playerview->stats[stnum];
		int first, count;
		first = G_FLOAT(OFS_PARM1);
		if (prinst->callargc > 2)
			count = G_FLOAT(OFS_PARM2);
		else
			count = 1;
		G_FLOAT(OFS_RETURN) = (((unsigned int)val)&(((1<<count)-1)<<first))>>first;
	}
	else if (csqc_isdarkplaces && cls.protocol != CP_NETQUAKE && !CPNQ_IS_DP)
	{
		G_FLOAT(OFS_RETURN) = (int)csqc_playerview->statsf[stnum];	//stupid. mods like xonotic end up with an ugly hud if they're actually given any precision
		if (G_FLOAT(OFS_RETURN) != csqc_playerview->statsf[stnum])
			csqc_deprecated("getstat_float stat truncation");	//this is a common call. only get pissy if there's a reason to get pissy.
	}
	else
		G_FLOAT(OFS_RETURN) = csqc_playerview->statsf[stnum];
}
static void QCBUILTIN PF_cs_getstat_string(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int stnum = G_FLOAT(OFS_PARM0);

	if (stnum < 0 || stnum >= MAX_CL_STATS)
	{
		G_INT(OFS_RETURN) = 0;
		PR_RunWarning(prinst, "PF_cs_getstats: invalid stat index (%i)\n", stnum);
	}
	else if (cls.fteprotocolextensions & PEXT_CSQC)
		RETURN_TSTRING(csqc_playerview->statsstr[stnum]);
	else if (stnum >= MAX_CL_STATS-3)	//we'll be reading the following 3 extra stats too.
	{
		G_INT(OFS_RETURN) = 0;
		PR_RunWarning(prinst, "PF_cs_getstats: invalid packed-string stat index (%i)\n", stnum);
	}
	else
	{
		char out[17];

		//the network protocol byteswaps

		((unsigned int*)out)[0] = LittleLong(csqc_playerview->stats[stnum+0]);
		((unsigned int*)out)[1] = LittleLong(csqc_playerview->stats[stnum+1]);
		((unsigned int*)out)[2] = LittleLong(csqc_playerview->stats[stnum+2]);
		((unsigned int*)out)[3] = LittleLong(csqc_playerview->stats[stnum+3]);
		out[sizeof(out)-1] = 0;	//make sure it's null terminated

		RETURN_TSTRING(out);
	}
}

static void QCBUILTIN PF_cs_SetOrigin(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	wedict_t *ent = (void*)G_WEDICT(prinst, OFS_PARM0);
	float *org = G_VECTOR(OFS_PARM1);
	if (ent->readonly)
	{
		PR_RunWarning(prinst, "setorigin on entity %i\n", ent->entnum);
		return;
	}
	VectorCopy(org, ent->v->origin);
	World_LinkEdict(w, (wedict_t*)ent, false);
}

static void QCBUILTIN PF_cs_SetSize (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;
	wedict_t	*e;
	float	*min, *max;

	e = G_WEDICT(prinst, OFS_PARM0);
	if (ED_ISFREE(e))
	{
		PR_RunWarning(prinst, "%s edict was free\n", "setsize");
		return;
	}
	if (e->readonly)
	{
		PR_RunWarning(prinst, "setsize on entity %i\n", e->entnum);
		return;
	}
	min = G_VECTOR(OFS_PARM1);
	max = G_VECTOR(OFS_PARM2);
	VectorCopy (min, e->v->mins);
	VectorCopy (max, e->v->maxs);
	VectorSubtract (max, min, e->v->size);
	World_LinkEdict (w, (wedict_t*)e, false);
}

static void cs_settracevars(pubprogfuncs_t *prinst, trace_t *tr)
{
	*csqcg.trace_allsolid = tr->allsolid;
	*csqcg.trace_startsolid = tr->startsolid;
	*csqcg.trace_fraction = tr->fraction;
	*csqcg.trace_inwater = tr->inwater;
	*csqcg.trace_inopen = tr->inopen;
	VectorCopy (tr->endpos, csqcg.trace_endpos);
	VectorCopy (tr->plane.normal, csqcg.trace_plane_normal);
	*csqcg.trace_plane_dist =  tr->plane.dist;
	*csqcg.trace_surfaceflagsi = tr->surface?tr->surface->flags:0;
	if (csqcg.trace_surfacename)
		prinst->SetStringField(prinst, NULL, csqcg.trace_surfacename, tr->surface?tr->surface->name:NULL, true);
	*csqcg.trace_endcontentsi = tr->contents;
	*csqcg.trace_brush_id = tr->brush_id;
	*csqcg.trace_brush_faceid = tr->brush_face;
	*csqcg.trace_surface_id = tr->surface_id;
	*csqcg.trace_bone_id = tr->bone_id;
	*csqcg.trace_triangle_id = tr->triangle_id;
	if (tr->ent)
		*csqcg.trace_ent = EDICT_TO_PROG(csqcprogs, (void*)tr->ent);
	else
		*csqcg.trace_ent = EDICT_TO_PROG(csqcprogs, (void*)csqc_world.edicts);
	*csqcg.trace_networkentity = tr->entnum;

#ifdef HAVE_LEGACY
	*csqcg.trace_endcontentsf = tr->contents;
	*csqcg.trace_surfaceflagsf = tr->surface?tr->surface->flags:0;

	if (csqcg.trace_dphittexturename)
		prinst->SetStringField(prinst, NULL, csqcg.trace_dphittexturename, tr->surface?tr->surface->name:NULL, true);
	if (csqcg.trace_dpstartcontents)
		*csqcg.trace_dpstartcontents = FTEToDPContents(0);	//fixme, maybe
	if (csqcg.trace_dphitcontents)
		*csqcg.trace_dphitcontents = FTEToDPContents(tr->contents);
	if (csqcg.trace_dphitq3surfaceflags)
		*csqcg.trace_dphitq3surfaceflags = tr->surface?tr->surface->flags:0;
#endif
}

static void QCBUILTIN PF_cs_traceline(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float	*v1, *v2, *mins, *maxs;
	trace_t	trace;
	int		nomonsters;
	csqcedict_t	*ent;

	v1 = G_VECTOR(OFS_PARM0);
	v2 = G_VECTOR(OFS_PARM1);
	nomonsters = G_FLOAT(OFS_PARM2);
	ent = (csqcedict_t*)G_EDICT(prinst, OFS_PARM3);

//	if (*prinst->callargc == 6)
//	{
//		mins = G_VECTOR(OFS_PARM4);
//		maxs = G_VECTOR(OFS_PARM5);
//	}
//	else
	{
		mins = vec3_origin;
		maxs = vec3_origin;
	}

	trace = World_Move (&csqc_world, v1, mins, maxs, v2, nomonsters|MOVE_IGNOREHULL, (wedict_t*)ent);

	cs_settracevars(prinst, &trace);
}
static void QCBUILTIN PF_cs_tracebox(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float	*v1, *v2, *mins, *maxs;
	trace_t	trace;
	int		nomonsters;
	csqcedict_t	*ent;

	v1 = G_VECTOR(OFS_PARM0);
	mins = G_VECTOR(OFS_PARM1);
	maxs = G_VECTOR(OFS_PARM2);
	v2 = G_VECTOR(OFS_PARM3);
	nomonsters = G_FLOAT(OFS_PARM4);
	ent = (csqcedict_t*)G_EDICT(prinst, OFS_PARM5);

	trace = World_Move (&csqc_world, v1, mins, maxs, v2, nomonsters|MOVE_IGNOREHULL, (wedict_t*)ent);

	cs_settracevars(prinst, &trace);
}

static trace_t CS_Trace_Toss (csqcedict_t *tossent, csqcedict_t *ignore)
{
	int i;
	float gravity;
	vec3_t move, end;
	trace_t trace;
//	float maxvel = Cvar_Get("sv_maxvelocity", "2000", 0, "CSQC physics")->value;

	vec3_t origin, velocity;

	// this has to fetch the field from the original edict, since our copy is truncated
	gravity = 1;//tossent->v->gravity;
	if (!gravity)
		gravity = 1.0;
	gravity *= Cvar_Get("sv_gravity", "800", 0, "CSQC physics")->value * 0.05;

	VectorCopy (tossent->v->origin, origin);
	VectorCopy (tossent->v->velocity, velocity);

	CS_CheckVelocity (tossent);

	for (i = 0;i < 200;i++) // LordHavoc: sanity check; never trace more than 10 seconds
	{
		velocity[2] -= gravity;
		VectorScale (velocity, 0.05, move);
		VectorAdd (origin, move, end);
		trace = World_Move (&csqc_world, origin, tossent->v->mins, tossent->v->maxs, end, MOVE_NORMAL|MOVE_IGNOREHULL, (wedict_t*)tossent);
		VectorCopy (trace.endpos, origin);

		CS_CheckVelocity (tossent);

		if (trace.fraction < 1 && trace.ent && (void*)trace.ent != ignore)
			break;
	}

	trace.fraction = 0; // not relevant
	return trace;
}
static void QCBUILTIN PF_cs_tracetoss (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	trace_t	trace;
	csqcedict_t	*ent;
	csqcedict_t	*ignore;

	ent = (csqcedict_t*)G_EDICT(prinst, OFS_PARM0);
	if (ent == (csqcedict_t*)csqc_world.edicts)
		Con_DPrintf("tracetoss: can not use world entity\n");
	ignore = (csqcedict_t*)G_EDICT(prinst, OFS_PARM1);

	trace = CS_Trace_Toss (ent, ignore);

	cs_settracevars(prinst, &trace);
}

static void QCBUILTIN PF_cs_pointcontents(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;

	float	*v;
	int cont;

	v = G_VECTOR(OFS_PARM0);

	cont = w->worldmodel?World_PointContentsWorldOnly(w, v):FTECONTENTS_EMPTY;
	if (cont & FTECONTENTS_SOLID)
		G_FLOAT(OFS_RETURN) = Q1CONTENTS_SOLID;
	else if (cont & FTECONTENTS_SKY)
		G_FLOAT(OFS_RETURN) = Q1CONTENTS_SKY;
	else if (cont & FTECONTENTS_LAVA)
		G_FLOAT(OFS_RETURN) = Q1CONTENTS_LAVA;
	else if (cont & FTECONTENTS_SLIME)
		G_FLOAT(OFS_RETURN) = Q1CONTENTS_SLIME;
	else if (cont & FTECONTENTS_WATER)
		G_FLOAT(OFS_RETURN) = Q1CONTENTS_WATER;
	else
		G_FLOAT(OFS_RETURN) = Q1CONTENTS_EMPTY;
}
static void QCBUILTIN PF_cs_pointcontentsmask(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	world_t *w = prinst->parms->user;

	float	*v;
	int cont;

	v = G_VECTOR(OFS_PARM0);

	if (!w->worldmodel || w->worldmodel->loadstate != MLS_LOADED)
		cont = FTECONTENTS_EMPTY;
	else if (prinst->callargc < 1 || G_FLOAT(OFS_PARM1))
		cont = World_PointContentsWorldOnly(w, v);
	else
		cont = World_PointContentsAllBSPs(w, v);
	G_UINT(OFS_RETURN) = cont;
}

#if defined(Q2BSPS) || defined(Q3BSPS)
typedef struct
{
	model_t *world;
	int servercount, frame, count;
	vec3_t point, normal;
	float distance;
	vecV_t verts[64];
} csqcbrushface_t;

static void CSQC_BrushFace(void *ctx, const q2cbrush_t *brush)
{
	csqcbrushface_t *face = ctx;
	vec4_t planes[512];
	vecV_t verts[64];
	vec3_t p, edge, side, delta;
	float d, v, tolerance;
	qboolean positive, negative;
	int i, j;
	size_t n;

	if (!(brush->contents & MASK_PLAYERSOLID) || brush->numsides < 4 || brush->numsides > countof(planes))
		return;
	for (i = 0; i < brush->numsides; i++)
	{
		VectorCopy(brush->brushside[i].plane->normal, planes[i]);
		planes[i][3] = brush->brushside[i].plane->dist;
	}
	for (i = 0; i < brush->numsides; i++)
	{
		if (DotProduct(face->normal, planes[i]) < 0.9999f)
			continue;
		d = DotProduct(face->point, planes[i]) - planes[i][3];
		if (fabs(d) > face->distance)
			continue;
		n = Fragment_ClipPlaneToBrush(verts, countof(verts), planes, sizeof(planes[0]), brush->numsides, planes[i]);
		if (n < 3)
			continue; // supporting bevels have no winding
		VectorMA(face->point, -d, planes[i], p);
		positive = negative = false;
		for (j = 0; j < n; j++)
		{
			VectorSubtract(verts[(j+1)%n], verts[j], edge);
			CrossProduct(edge, planes[i], side);
			VectorSubtract(p, verts[j], delta);
			v = DotProduct(delta, side);
			tolerance = 0.01f * VectorLength(edge);
			positive |= v > tolerance;
			negative |= v < -tolerance;
		}
		if (positive && negative)
			continue;
		face->distance = fabs(d);
		face->count = (int)n;
		memcpy(face->verts, verts, n * sizeof(*verts));
	}
}
#endif

// World collision-brush winding at an actual trace hit. Index -1 returns [count,0,0].
// This uses the same brush-plane cutter as surf_view; no render surface or ABI alias.
static void QCBUILTIN PF_cs_getworldbrushfacepoint(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	VectorClear(G_VECTOR(OFS_RETURN));
#if defined(Q2BSPS) || defined(Q3BSPS)
	world_t *w = prinst->parms->user;
	static csqcbrushface_t face;
	vec3_t mins, maxs, normal;
	const float *point = G_VECTOR(OFS_PARM0), *nrm = G_VECTOR(OFS_PARM1);
	float vertex = G_FLOAT(OFS_PARM2);
	int i;

	if (!w->worldmodel || w->worldmodel->loadstate != MLS_LOADED || !isfinite(vertex))
		return;
	for (i = 0; i < 3; i++)
		if (!isfinite(point[i]) || !isfinite(nrm[i]))
			return;
	VectorCopy(nrm, normal);
	if (VectorNormalize(normal) < 0.5f)
		return;
	if (face.world != w->worldmodel || face.servercount != cl.servercount || face.frame != host_framecount
		|| !VectorCompare(face.point, point) || !VectorCompare(face.normal, normal))
	{
		face.world = w->worldmodel;
		face.servercount = cl.servercount;
		face.frame = host_framecount;
		VectorCopy(point, face.point);
		VectorCopy(normal, face.normal);
		face.count = 0;
		face.distance = 0.5f; // includes the native trace's 1/32-unit surface bias
		for (i = 0; i < 3; i++) { mins[i] = point[i]-2; maxs[i] = point[i]+2; }
		BIH_EnumBrushes(w->worldmodel, mins, maxs, CSQC_BrushFace, &face);
	}
	if (vertex == -1)
		G_VECTOR(OFS_RETURN)[0] = face.count;
	else if (vertex >= 0 && vertex < face.count && vertex == floor(vertex))
		VectorCopy(face.verts[(int)vertex], G_VECTOR(OFS_RETURN));
#endif
}

static model_t *csqc_setmodel(pubprogfuncs_t *prinst, csqcedict_t *ent, int modelindex)
{
	model_t *model;
	
	if (ent->readonly)
	{
		Con_Printf("setmodel on readonly entity %i\n", ent->entnum);
		return NULL;
	}

	ent->v->modelindex = modelindex;
	if (modelindex < 0)
	{
		if (modelindex <= -MAX_CSMODELS)
			return NULL;
		prinst->SetStringField(prinst, (void*)ent, &ent->v->model, cl.model_csqcname[-modelindex], true);
		if (!cl.model_csqcprecache[-modelindex])
			cl.model_csqcprecache[-modelindex] = Mod_ForName(Mod_FixName(cl.model_csqcname[-modelindex], csqc_world.worldmodel?csqc_world.worldmodel->publicname:NULL), MLV_WARN);
		model = cl.model_csqcprecache[-modelindex];
	}
	else
	{
		if (modelindex >= MAX_PRECACHE_MODELS || !cl.model_name[modelindex])
			return NULL;
		prinst->SetStringField(prinst, (void*)ent, &ent->v->model, cl.model_name[modelindex], true);
		model = cl.model_precache[modelindex];
	}
	if (model)
	{
		//csqc probably needs to know the actual model size for any entity. it might as well.
		while(model->loadstate == MLS_LOADING)
			COM_WorkerPartialSync(model, &model->loadstate, MLS_LOADING);

		VectorCopy(model->mins, ent->v->mins);
		VectorCopy(model->maxs, ent->v->maxs);
		VectorSubtract (model->maxs, model->mins, ent->v->size);

		if (!ent->entnum)
		{	//setmodel(world, "maps/foo.bsp"); may be used to switch the csqc's worldmodel.
			csqc_world.worldmodel = model;
			csqc_worldchanged = true;

			VectorAdd(ent->v->origin, ent->v->mins, ent->v->absmin);
			VectorAdd(ent->v->origin, ent->v->maxs, ent->v->absmax);

			World_ClearWorld (&csqc_world, true);	//make sure any pvs stuff is rebuilt.
			cl.num_statics = 0;	//has pvs indexes that can cause crashes.
			return model;
		}
	}
	else
	{
		VectorClear(ent->v->mins);
		VectorClear(ent->v->maxs);
	}

	World_LinkEdict(&csqc_world, (wedict_t*)ent, false);

	return model;
}

static void QCBUILTIN PF_cs_SetModel(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *ent = (void*)G_EDICT(prinst, OFS_PARM0);
	const char *modelname = PR_GetStringOfs(prinst, OFS_PARM1);
	int freei;
	int modelindex = CS_FindModel(modelname, &freei);
	model_t *mod;

	if (!modelindex && modelname && *modelname)
	{
		if (!freei)
			Host_EndGame("CSQC ran out of model slots\n");
		Con_DPrintf("Late caching model \"%s\"\n", modelname);
		Q_strncpyz(cl.model_csqcname[-freei], modelname, sizeof(cl.model_csqcname[-freei]));	//allocate a slot now
		modelindex = freei;

		cl.model_csqcprecache[-freei] = NULL;
	}

	mod = csqc_setmodel(prinst, ent, modelindex);
	if (mod)
		ent->xv->modelflags = mod->flags;
}
static void QCBUILTIN PF_cs_SetModelIndex(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *ent = (void*)G_EDICT(prinst, OFS_PARM0);
	int modelindex = G_FLOAT(OFS_PARM1);

	csqc_setmodel(prinst, ent, modelindex);
}
static int PF_cs_PrecacheModel_Internal(pubprogfuncs_t *prinst, const char *modelname, qboolean queryonly)
{
	int modelindex, freei;
	const char *fixedname;
	int i;

	if (!*modelname)
		return 0;

	for (i = 1; i < MAX_PRECACHE_MODELS; i++)	//Make sure that the server specified model is loaded..
	{
		if (!cl.model_name[i])
			break;
		if (!strcmp(cl.model_name[i], modelname))
		{
			if (!cl.model_precache[i])
				cl.model_precache[i] = Mod_ForName(Mod_FixName(modelname, csqc_world.worldmodel?csqc_world.worldmodel->publicname:NULL), MLV_WARN);
			break;
		}
	}

	modelindex = CS_FindModel(modelname, &freei);	//now load it

	if (!modelindex && !queryonly)
	{
		if (!freei)
			Host_EndGame("CSQC ran out of model slots\n");
		fixedname = Mod_FixName(modelname, csqc_world.worldmodel?csqc_world.worldmodel->publicname:NULL);
		Q_strncpyz(cl.model_csqcname[-freei], fixedname, sizeof(cl.model_csqcname[-freei]));	//allocate a slot now
		modelindex = freei;

		CL_CheckOrEnqueDownloadFile(modelname, modelname, 0);
		cl.model_csqcprecache[-freei] = Mod_ForName(fixedname, MLV_WARN);
	}

	return modelindex;
}
static void QCBUILTIN PF_cs_PrecacheModel (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char	*s = PR_GetStringOfs(prinst, OFS_PARM0);

	G_INT(OFS_RETURN) = G_INT(OFS_PARM0);
	PF_cs_PrecacheModel_Internal(prinst, s, false);
}

static void QCBUILTIN PF_cs_getmodelindex (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char	*s = PR_GetStringOfs(prinst, OFS_PARM0);
	qboolean queryonly = (prinst->callargc >= 2)?G_FLOAT(OFS_PARM1):false;

	G_FLOAT(OFS_RETURN) = PF_cs_PrecacheModel_Internal(prinst, s, queryonly);
}
static void QCBUILTIN PF_cs_getsoundindex (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char	*s = PR_GetStringOfs(prinst, OFS_PARM0);
	qboolean queryonly = (prinst->callargc >= 2)?G_FLOAT(OFS_PARM1):false;
	int i;

	G_FLOAT(OFS_RETURN) = 0;
	//look for the server's names first...
	for (i = 1; i < MAX_PRECACHE_SOUNDS; i++)
	{
		if (!cl.sound_name[i])
			break;
		if (!strcmp(cl.sound_name[i], s))
		{
			G_FLOAT(OFS_RETURN) = i;
			return;
		}
	}

	//FIXME: we don't track clientside sound precaches (the sound system has its own, but can be flushed at any time forgetting/reordering them)
	//can still make sure its cached though.
	if (!queryonly)
		S_PrecacheSound(s);
}
static void QCBUILTIN PF_cs_precachefile(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *filename = PR_GetStringOfs(prinst, OFS_PARM0);
	G_FLOAT(OFS_RETURN) = CL_CheckOrEnqueDownloadFile(filename, NULL, 0);	
}
static void QCBUILTIN PF_cs_PrecacheSound(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *soundname = PR_GetStringOfs(prinst, OFS_PARM0);
	if (!*soundname)	//invalid
		return;
	Sound_CheckDownload(soundname);
	S_PrecacheSound(soundname);
}

static void QCBUILTIN PF_cs_ModelnameForIndex(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int modelindex = G_FLOAT(OFS_PARM0);

	if (modelindex < 0 && (-modelindex) < MAX_CSMODELS)
		G_INT(OFS_RETURN) = (int)PR_SetString(prinst, cl.model_csqcname[-modelindex]);
	else if (modelindex >= 0 && modelindex < MAX_PRECACHE_MODELS && cl.model_name[modelindex])
		G_INT(OFS_RETURN) = (int)PR_SetString(prinst, cl.model_name[modelindex]);
	else
		G_INT(OFS_RETURN) = 0;
}
static void QCBUILTIN PF_cs_SoundnameForIndex(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int soundindex = G_FLOAT(OFS_PARM0);

	//FIXME: no private indexes. still useful for sending sound names from the ssqc via indexes.
	if (soundindex >= 0 && soundindex < MAX_PRECACHE_SOUNDS && cl.sound_name[soundindex])
		G_INT(OFS_RETURN) = (int)PR_SetString(prinst, cl.sound_name[soundindex]);
	else
		G_INT(OFS_RETURN) = 0;
}

static void QCBUILTIN PF_cs_spriteframe(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *modelname = PR_GetStringOfs(prinst, OFS_PARM0);
	int frame = G_INT(OFS_PARM1);
	float frametime = G_INT(OFS_PARM2);

	model_t *mod = NULL;

	G_INT(OFS_RETURN) = 0;	//default result
	mod = CSQC_GetModelForName(modelname);

	if (!mod)
		return;
	if (mod->loadstate == MLS_NOTLOADED)	//pull it back in if it was flushed.
		Mod_LoadModel(mod, MLV_WARN);
	while(mod->loadstate == MLS_LOADING)	//wait for it if its still loading.
		COM_WorkerPartialSync(mod, &mod->loadstate, MLS_LOADING);

	if (mod->type != mod_sprite)
		return;
	{	//okay, its in memory, and its a sprite. actually do what we're here for.
		msprite_t		*psprite = mod->meshinfo;
		mspritegroup_t	*pspritegroup;
		mspriteframe_t	*pspriteframe;
		int				i, numframes;
		float			*pintervals, fullinterval;

		if ((frame >= psprite->numframes) || (frame < 0))
			return;

		if (psprite->frames[frame].type == SPR_SINGLE)
			pspriteframe = psprite->frames[frame].frameptr;
		else if (psprite->frames[frame].type == SPR_ANGLED)
		{	//just take frametime as 0-1
			pspritegroup = (mspritegroup_t *)psprite->frames[frame].frameptr;
			i = frametime/pspritegroup->numframes;
			pspriteframe = pspritegroup->frames[i%pspritegroup->numframes];
		}
		else
		{
			pspritegroup = (mspritegroup_t *)psprite->frames[frame].frameptr;
			pintervals = pspritegroup->intervals;
			numframes = pspritegroup->numframes;
			fullinterval = pintervals[numframes-1];
			frametime = frametime - ((int)(frametime / fullinterval)) * fullinterval;	//make it loop...
			for (i=0 ; i<(numframes-1) ; i++)
			{
				if (pintervals[i] > frametime)
					break;
			}
			pspriteframe = pspritegroup->frames[i];
		}

		//and let the caller know which model name they should draw with
		RETURN_TSTRING(pspriteframe->shader->name);
	}
}

void QCBUILTIN PF_cs_setcustomskin (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *ent = (void*)G_EDICT(prinst, OFS_PARM0);
	const char *fname = PR_GetStringOfs(prinst, OFS_PARM1);
	const char *skindata = PF_VarString(prinst, 2, pr_globals);

	if (ent->skinobject > 0)
		Mod_WipeSkin(ent->skinobject, false);
	ent->skinobject = 0;

	if (*fname || *skindata)
	{
		if (*skindata)
			ent->skinobject = Mod_ReadSkinFile(fname, skindata);
		else
			ent->skinobject = Mod_RegisterSkinFile(fname);

		if (*fname)
			ent->skinobject *= -1;//negative means it doesn't bother refcounting, just leaves it loaded the whole time.
	}
}
void QCBUILTIN PF_cs_loadcustomskin (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *fname = PR_GetStringOfs(prinst, OFS_PARM0);
	const char *skindata = PF_VarString(prinst, 1, pr_globals);

	if (*fname || *skindata)
	{
		if (*skindata)
			G_FLOAT(OFS_RETURN) = Mod_ReadSkinFile(fname, skindata);
		else
			G_FLOAT(OFS_RETURN) = Mod_RegisterSkinFile(fname);
	}
	else
		G_FLOAT(OFS_RETURN) = 0;
}
void QCBUILTIN PF_cs_releasecustomskin (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int oldskin = G_FLOAT(OFS_PARM0);
	if (oldskin > 0)
		Mod_WipeSkin(oldskin, false);
}
void QCBUILTIN PF_cs_applycustomskin (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *ent = (void*)G_EDICT(prinst, OFS_PARM0);
	int newskin = G_FLOAT(OFS_PARM1);
	int oldskin = ent->skinobject;
	skinfile_t *sk;
	ent->skinobject = -abs(newskin);
	if (oldskin > 0)
		Mod_WipeSkin(oldskin, false);
	if (ent->skinobject > 0)
	{	//add a ref, so it doesn't get forgotten so fast.
		sk = Mod_LookupSkin(ent->skinobject);
		if (sk)
			sk->refcount++;
	}
}

static void QCBUILTIN PF_ReadByte(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadByte is not valid at this time");
		G_FLOAT(OFS_RETURN) = -1;
		return;
	}
	G_FLOAT(OFS_RETURN) = MSG_ReadByte();
}

static void QCBUILTIN PF_ReadChar(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadChar is not valid at this time");
		G_FLOAT(OFS_RETURN) = -1;
		return;
	}
	G_FLOAT(OFS_RETURN) = MSG_ReadChar();
}

static void QCBUILTIN PF_ReadShort(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadShort is not valid at this time");
		G_FLOAT(OFS_RETURN) = -1;
		return;
	}
	G_FLOAT(OFS_RETURN) = MSG_ReadShort();
}

static void QCBUILTIN PF_ReadEntityNum(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	unsigned int val;
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadEntityNum is not valid at this time");
		G_FLOAT(OFS_RETURN) = -1;
		return;
	}
	val = MSGCL_ReadEntity();
	G_FLOAT(OFS_RETURN) = val;
}

static void QCBUILTIN PF_ReadLong(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadLong is not valid at this time");
		G_FLOAT(OFS_RETURN) = -1;
		return;
	}
	G_FLOAT(OFS_RETURN) = MSG_ReadLong();
}

static void QCBUILTIN PF_ReadCoord(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadCoord is not valid at this time");
		G_FLOAT(OFS_RETURN) = -1;
		return;
	}
	G_FLOAT(OFS_RETURN) = MSG_ReadCoord();
}

static void QCBUILTIN PF_ReadFloat(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadFloat is not valid at this time");
		G_FLOAT(OFS_RETURN) = -1;
		return;
	}
	G_FLOAT(OFS_RETURN) = MSG_ReadFloat();
}
static void QCBUILTIN PF_ReadDouble(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadDouble is not valid at this time");
		G_FLOAT(OFS_RETURN) = -1;
		return;
	}
	G_DOUBLE(OFS_RETURN) = MSG_ReadDouble();
}
static void QCBUILTIN PF_ReadInt(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadInt is not valid at this time");
		G_INT(OFS_RETURN) = -1;
		return;
	}
	G_INT(OFS_RETURN) = MSG_ReadLong();
}
static void QCBUILTIN PF_ReadInt64(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadInt64 is not valid at this time");
		G_INT(OFS_RETURN) = -1;
		return;
	}
	G_INT64(OFS_RETURN) = MSG_ReadInt64();
}
static void QCBUILTIN PF_ReadUInt64(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadUInt64 is not valid at this time");
		G_INT(OFS_RETURN) = -1;
		return;
	}
	G_INT64(OFS_RETURN) = MSG_ReadUInt64();
}

static void QCBUILTIN PF_ReadString(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	char *read;
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadString is not valid at this time");
		G_INT(OFS_RETURN) = 0;
		return;
	}
	read = MSG_ReadString();
	RETURN_TSTRING(read);
}

static void QCBUILTIN PF_ReadAngle(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadAngle is not valid at this time");
		G_FLOAT(OFS_RETURN) = -1;
		return;
	}
	G_FLOAT(OFS_RETURN) = MSG_ReadAngle();
}

//basically acts as a readstring, but with added precache (and download)
static void QCBUILTIN PF_ReadPicture(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	char *imagename;
	unsigned short size;
	if (!csqc_mayread)
	{
		CSQC_Abort("PF_ReadPicture is not valid at this time");
		G_INT(OFS_RETURN) = 0;
		return;
	}
	imagename = MSG_ReadString();
	size = MSG_ReadShort();
	MSG_ReadSkip(size);

	//do the precache+download thing
	{
		shader_t *pic = R2D_SafeCachePic(imagename);
		char ext[8];

		//fixme: probably shouldn't block here.
		if ((!pic || !R_GetShaderSizes(pic, NULL, NULL, true)) && cls.state
#ifndef CLIENTONLY
			&& !sv.active
#endif
			&& *COM_FileExtension(imagename, ext, sizeof(ext)))	//only try to download it if it looks as though it contains a path.
			CL_CheckOrEnqueDownloadFile(imagename, imagename, 0);
	}

	RETURN_TSTRING(imagename);
}


static void QCBUILTIN PF_objerror (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char	*s;
	struct edict_s	*ed;

	s = PF_VarString(prinst, 0, pr_globals);
/*	Con_Printf ("======OBJECT ERROR in %s:\n%s\n", PR_GetString(pr_xfunction->s_name),s);
*/	ed = PROG_TO_EDICT(prinst, *csqcg.self);
/*	ED_Print (ed);
*/
	prinst->ED_Print(prinst, ed);
	Con_Printf("%s", s);

	if (developer.value)
		prinst->debug_trace = 2;
	else
	{
		ED_Free (prinst, ed);

		prinst->AbortStack(prinst);

		PR_BIError (prinst, "Program error: %s", s);
	}
}

static void QCBUILTIN PF_cs_setsensitivityscaler (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	in_sensitivityscale = G_FLOAT(OFS_PARM0);
}

static void QCBUILTIN PF_cs_boxparticles(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int effectnum = CL_TranslateParticleFromServer(G_FLOAT(OFS_PARM0));
//	csqcedict_t *ent	= (csqcedict_t*)G_EDICT(prinst, OFS_PARM1);
	float *org_from		= G_VECTOR(OFS_PARM2);
	float *org_to		= G_VECTOR(OFS_PARM3);
	float *vel_from		= G_VECTOR(OFS_PARM4);
	float *vel_to		= G_VECTOR(OFS_PARM5);
	float count			= G_FLOAT(OFS_PARM6);
	int flags			= (prinst->callargc < 7)?0:G_FLOAT(OFS_PARM7);

/*	if (flags & 1)	//PARTICLES_USEALPHA
	{
		float *alphamin = (float*)PR_FindGlobal(csqcprogs, "particles_alphamin", 0, NULL);
		float *alphamax = (float*)PR_FindGlobal(csqcprogs, "particles_alphamax", 0, NULL);
		if (alphamin && alphamax)
			;
	}
	if (flags & 2)	//PARTICLES_USECOLOR
	{	//rgb vectors
		float *colourmin = (float*)PR_FindGlobal(csqcprogs, "particles_colormin", 0, NULL);
		float *colourmax = (float*)PR_FindGlobal(csqcprogs, "particles_colormax", 0, NULL);
		if (colourmin && colourmax)
			;
	}
	if (flags & 4)	//PARTICLES_USEFADE
	{
		float *fade = (float*)PR_FindGlobal(csqcprogs, "particles_fade", 0, NULL);
		if (fade)
			;
	}
*/

	if (flags & 128)	//PARTICLES_DRAWASTRAIL
	{
		flags &= ~128;
		P_ParticleTrail(org_from, org_to, effectnum, 1, 0, NULL, NULL);
	}
	else
	{
		P_RunParticleCube(effectnum, org_from, org_to, vel_from, vel_to, count, 0, true, 0);
	}

	if (flags & ~128)
	{
		static float throttletimer;
		Con_ThrottlePrintf(&throttletimer, 1, "PF_cs_boxparticles: flags & %x is not supported\n", flags);
	}
}

static void QCBUILTIN PF_cs_pointparticles (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int effectnum = G_FLOAT(OFS_PARM0);
	float *org = G_VECTOR(OFS_PARM1);
	float *vel = G_VECTOR(OFS_PARM2);
	float count = G_FLOAT(OFS_PARM3);

	if (prinst->callargc < 3)
		vel = vec3_origin;
	if (prinst->callargc < 4)
		count = 1;

	effectnum = CL_TranslateParticleFromServer(effectnum);
	P_RunParticleEffectType(org, vel, count, effectnum);
}

static void QCBUILTIN PF_cs_trailparticles (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int efnum;
	csqcedict_t *ent;
	float *start = G_VECTOR(OFS_PARM2);
	float *end = G_VECTOR(OFS_PARM3);
	float timestep = host_frametime;

	if ((unsigned int)G_INT(OFS_PARM1) >= MAX_EDICTS)
	{	//ents can't be negative, nor can they be huge (like floats are if expressed as an integer)
		efnum = G_FLOAT(OFS_PARM1);
		ent = (csqcedict_t*)G_EDICT(prinst, OFS_PARM0);
	}
	else
	{
		efnum = G_FLOAT(OFS_PARM0);
		ent = (csqcedict_t*)G_EDICT(prinst, OFS_PARM1);
	}
	efnum = CL_TranslateParticleFromServer(efnum);

	if (!ent->entnum)	//world trails are non-state-based.
		pe->ParticleTrail(start, end, efnum, timestep, 0, NULL, NULL);
	else
		pe->ParticleTrail(start, end, efnum, timestep, -ent->entnum, NULL, &ent->trailstate);
}

void CSQC_ResetTrails(void)
{
	pubprogfuncs_t *prinst = csqc_world.progs;
	int i;
	csqcedict_t	*ent;

	if (!prinst)
		return;

	for (i = 0; i < *prinst->parms->num_edicts; i++)
	{
		ent = (csqcedict_t*)EDICT_NUM_PB(prinst, i);
		ent->trailstate = trailkey_null;
	}
}

//0 for error, non-0 for success.
//>0 match server
//<0 are client-only.
static void QCBUILTIN PF_cs_particleeffectnum (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int i;
	const char *effectname = PR_GetStringOfs(prinst, OFS_PARM0);

	G_FLOAT(OFS_RETURN) = 0;	//default to failure.

	//use the server's index first.
	for (i = 1; i < MAX_SSPARTICLESPRE && cl.particle_ssname[i]; i++)
	{
		if (!strcmp(cl.particle_ssname[i], effectname))
		{
			G_FLOAT(OFS_RETURN) = i;
			return;
		}
	}

	//then look for an existing client id
	for (i = 1; i < MAX_CSPARTICLESPRE && cl.particle_csname[i]; i++)
	{
		if (!strcmp(cl.particle_csname[i], effectname))
		{
			//effects can be in the list despite now being stale. they still take up a slot to avoid reuse as the qc can potentially still potentially reference it.
			//csqc needs to be able to detect a now-stale effect
			//if (cl.particle_csprecache[i] != P_INVALID)
				G_FLOAT(OFS_RETURN) = -i;
			return;
		}
	}
	//create if new
	if (i < MAX_CSPARTICLESPRE)
	{
		free(cl.particle_csname[i]);
		cl.particle_csname[i] = NULL;
		cl.particle_csprecache[i] = P_FindParticleType(effectname);
		//if (cl.particle_csprecache[i] != P_INVALID)
		{
			//it exists, allow it.
			cl.particle_csname[i] = strdup(effectname);
			G_FLOAT(OFS_RETURN) = -i;
		}
		cl.particle_csprecaches = true;
	}
}

static void QCBUILTIN PF_cs_particleeffectquery (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int id = G_FLOAT(OFS_PARM0);
	qboolean body = G_FLOAT(OFS_PARM1);
	char retstr[65536]; /* includes the bounded particle texframe table */

	id = CL_TranslateParticleFromServer(id);

	if (pe->ParticleQuery && pe->ParticleQuery(id, body, retstr, sizeof(retstr)))
	{
		RETURN_TSTRING(retstr);
	}
	else
		G_INT(OFS_RETURN) = 0;
}

static void QCBUILTIN PF_cs_sendevent (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *ent;
	int i;
	const char *eventname = PR_GetStringOfs(prinst, OFS_PARM0);
	const char *argtypes = PR_GetStringOfs(prinst, OFS_PARM1);

	if (!cls.state)
		return;

	MSG_WriteByte(&cls.netchan.message, clcfte_qcrequest);

	for (i = 0; i < 6; i++)
	{
		if (argtypes[i] == 's')
		{
			MSG_WriteByte(&cls.netchan.message, ev_string);
			MSG_WriteString(&cls.netchan.message, PR_GetStringOfs(prinst, OFS_PARM2+i*3));
		}
		else if (argtypes[i] == 'p' && i>0)
		{
			unsigned int len = G_UINT(OFS_PARM1+i*3);
			unsigned int qcptr = G_UINT(OFS_PARM2+i*3);
			char *p = prinst->stringtable + qcptr;
			if (len >= prinst->stringtablesize || qcptr > prinst->stringtablesize-len)
				break;
			MSG_WriteByte(&cls.netchan.message, ev_pointer);
			SZ_Write(&cls.netchan.message, p, len);
		}
		else if (argtypes[i] == 'f')
		{
			MSG_WriteByte(&cls.netchan.message, ev_float);
			MSG_WriteFloat(&cls.netchan.message, G_FLOAT(OFS_PARM2+i*3));
		}
		else if (argtypes[i] == 'F')
		{
			MSG_WriteByte(&cls.netchan.message, ev_double);
			MSG_WriteDouble(&cls.netchan.message, G_DOUBLE(OFS_PARM2+i*3));
		}
		else if (argtypes[i] == 'i')
		{
			MSG_WriteByte(&cls.netchan.message, ev_integer);
			MSG_WriteLong(&cls.netchan.message, G_INT(OFS_PARM2+i*3));
		}
		else if (argtypes[i] == 'u')
		{
			MSG_WriteByte(&cls.netchan.message, ev_uint);
			MSG_WriteLong(&cls.netchan.message, G_UINT(OFS_PARM2+i*3));
		}
		else if (argtypes[i] == 'I')
		{
			MSG_WriteByte(&cls.netchan.message, ev_int64);
			MSG_WriteInt64(&cls.netchan.message, G_INT64(OFS_PARM2+i*3));
		}
		else if (argtypes[i] == 'U')
		{
			MSG_WriteByte(&cls.netchan.message, ev_uint64);
			MSG_WriteUInt64(&cls.netchan.message, G_UINT64(OFS_PARM2+i*3));
		}
		else if (argtypes[i] == 'v')
		{
			MSG_WriteByte(&cls.netchan.message, ev_vector);
			MSG_WriteFloat(&cls.netchan.message, G_FLOAT(OFS_PARM2+i*3+0));
			MSG_WriteFloat(&cls.netchan.message, G_FLOAT(OFS_PARM2+i*3+1));
			MSG_WriteFloat(&cls.netchan.message, G_FLOAT(OFS_PARM2+i*3+2));
		}
		else if (argtypes[i] == 'e')
		{
			ent = (csqcedict_t*)G_EDICT(prinst, OFS_PARM2+i*3);
			MSG_WriteByte(&cls.netchan.message, ev_entity);
			MSG_WriteEntity(&cls.netchan.message, ent->xv->entnum);
		}
		else
			break;
	}
	if (csqc_playerseat > 0)
		MSG_WriteByte(&cls.netchan.message, 200+csqc_playerseat);
	MSG_WriteByte(&cls.netchan.message, 0);
	MSG_WriteString(&cls.netchan.message, eventname);
}

static void cs_set_input_state (usercmd_t *cmd)
{
	if (csqcg.input_sequence)
		*csqcg.input_sequence = cmd->sequence;
	if (csqcg.input_timelength)
		*csqcg.input_timelength = cmd->msec/1000.0f * cl.gamespeed;
	if (csqcg.input_angles)
	{
		csqcg.input_angles[0] = SHORT2ANGLE(cmd->angles[0]);
		csqcg.input_angles[1] = SHORT2ANGLE(cmd->angles[1]);
		csqcg.input_angles[2] = SHORT2ANGLE(cmd->angles[2]);
	}
	if (csqcg.input_fineyaw)
		*csqcg.input_fineyaw = cmd->fineyaw;	//FTESurf Patch 3087
	if (csqcg.input_movevalues)
	{
		csqcg.input_movevalues[0] = cmd->forwardmove;
		csqcg.input_movevalues[1] = cmd->sidemove;
		csqcg.input_movevalues[2] = cmd->upmove;
	}
	if (csqcg.input_buttons)
		*csqcg.input_buttons = cmd->buttons;

	if (csqcg.input_impulse)
		*csqcg.input_impulse = cmd->impulse;
	if (csqcg.input_lightlevel)
		*csqcg.input_lightlevel = cmd->lightlevel;
	if (csqcg.input_weapon)
		*csqcg.input_weapon = cmd->weapon;
	if (csqcg.input_servertime)
		*csqcg.input_servertime = cmd->fservertime;
	if (csqcg.input_clienttime)
		*csqcg.input_clienttime = cmd->fclienttime;

	if (csqcg.input_cursor_screen)
	{
		Vector2Copy(cmd->cursor_screen, csqcg.input_cursor_screen);
		csqcg.input_cursor_screen[2] = 0;
	}
	if (csqcg.input_cursor_trace_start)
		VectorCopy(cmd->cursor_start, csqcg.input_cursor_trace_start);
	if (csqcg.input_cursor_trace_endpos)
		VectorCopy(cmd->cursor_impact, csqcg.input_cursor_trace_endpos);
	if (csqcg.input_cursor_entitynumber)
		*csqcg.input_cursor_entitynumber = cmd->cursor_entitynumber;


	if (csqcg.input_head_status)
		*csqcg.input_head_status = cmd->vr[VRDEV_HEAD].status;
	if (csqcg.input_head_origin)
		VectorCopy(cmd->vr[VRDEV_HEAD].origin, csqcg.input_head_origin);
	if (csqcg.input_head_velocity)
		VectorCopy(cmd->vr[VRDEV_HEAD].velocity, csqcg.input_head_velocity);
	if (csqcg.input_head_angles)
	{
		csqcg.input_head_angles[0] = SHORT2ANGLE(cmd->vr[VRDEV_HEAD].angles[0]);
		csqcg.input_head_angles[1] = SHORT2ANGLE(cmd->vr[VRDEV_HEAD].angles[1]);
		csqcg.input_head_angles[2] = SHORT2ANGLE(cmd->vr[VRDEV_HEAD].angles[2]);
	}
	if (csqcg.input_head_avelocity)
	{
		csqcg.input_head_avelocity[0] = SHORT2ANGLE(cmd->vr[VRDEV_HEAD].avelocity[0]);
		csqcg.input_head_avelocity[1] = SHORT2ANGLE(cmd->vr[VRDEV_HEAD].avelocity[1]);
		csqcg.input_head_avelocity[2] = SHORT2ANGLE(cmd->vr[VRDEV_HEAD].avelocity[2]);
	}
	if (csqcg.input_head_weapon)
		*csqcg.input_head_weapon = cmd->vr[VRDEV_HEAD].weapon;

	if (csqcg.input_left_status)
		*csqcg.input_left_status = cmd->vr[VRDEV_LEFT].status;
	if (csqcg.input_left_origin)
		VectorCopy(cmd->vr[VRDEV_LEFT].origin, csqcg.input_left_origin);
	if (csqcg.input_left_velocity)
		VectorCopy(cmd->vr[VRDEV_LEFT].velocity, csqcg.input_left_velocity);
	if (csqcg.input_left_angles)
	{
		csqcg.input_left_angles[0] = SHORT2ANGLE(cmd->vr[VRDEV_LEFT].angles[0]);
		csqcg.input_left_angles[1] = SHORT2ANGLE(cmd->vr[VRDEV_LEFT].angles[1]);
		csqcg.input_left_angles[2] = SHORT2ANGLE(cmd->vr[VRDEV_LEFT].angles[2]);
	}
	if (csqcg.input_left_avelocity)
	{
		csqcg.input_left_avelocity[0] = SHORT2ANGLE(cmd->vr[VRDEV_LEFT].avelocity[0]);
		csqcg.input_left_avelocity[1] = SHORT2ANGLE(cmd->vr[VRDEV_LEFT].avelocity[1]);
		csqcg.input_left_avelocity[2] = SHORT2ANGLE(cmd->vr[VRDEV_LEFT].avelocity[2]);
	}

	if (csqcg.input_right_status)
		*csqcg.input_right_status = cmd->vr[VRDEV_RIGHT].status;
	if (csqcg.input_right_origin)
		VectorCopy(cmd->vr[VRDEV_RIGHT].origin, csqcg.input_right_origin);
	if (csqcg.input_right_velocity)
		VectorCopy(cmd->vr[VRDEV_RIGHT].velocity, csqcg.input_right_velocity);
	if (csqcg.input_right_angles)
	{
		csqcg.input_right_angles[0] = SHORT2ANGLE(cmd->vr[VRDEV_RIGHT].angles[0]);
		csqcg.input_right_angles[1] = SHORT2ANGLE(cmd->vr[VRDEV_RIGHT].angles[1]);
		csqcg.input_right_angles[2] = SHORT2ANGLE(cmd->vr[VRDEV_RIGHT].angles[2]);
	}
	if (csqcg.input_right_avelocity)
	{
		csqcg.input_right_avelocity[0] = SHORT2ANGLE(cmd->vr[VRDEV_RIGHT].avelocity[0]);
		csqcg.input_right_avelocity[1] = SHORT2ANGLE(cmd->vr[VRDEV_RIGHT].avelocity[1]);
		csqcg.input_right_avelocity[2] = SHORT2ANGLE(cmd->vr[VRDEV_RIGHT].avelocity[2]);
	}
}

static void cs_get_input_state (usercmd_t *cmd)
{
//	if (csqcg.input_sequence)
//		cmd->sequence = *csqcg.input_sequence;
	if (csqcg.input_timelength)
		cmd->msec = *csqcg.input_timelength*1000;
	if (csqcg.input_angles)
	{
		cmd->angles[0] = ANGLE2SHORT(csqcg.input_angles[0]);
		cmd->angles[1] = ANGLE2SHORT(csqcg.input_angles[1]);
		cmd->angles[2] = ANGLE2SHORT(csqcg.input_angles[2]);
	}
	if (csqcg.input_fineyaw)
		cmd->fineyaw = *csqcg.input_fineyaw;	//FTESurf Patch 3087: game code that turns the player leaves it, and then it counts no more
	if (csqcg.input_movevalues)
	{
		cmd->forwardmove = csqcg.input_movevalues[0];
		cmd->sidemove = csqcg.input_movevalues[1];
		cmd->upmove = csqcg.input_movevalues[2];
	}
	if (csqcg.input_buttons)
		cmd->buttons = *csqcg.input_buttons;

	if (csqcg.input_impulse)
		cmd->impulse = *csqcg.input_impulse;
	if (csqcg.input_lightlevel)
		cmd->lightlevel = *csqcg.input_lightlevel;
	if (csqcg.input_weapon)
		cmd->weapon = *csqcg.input_weapon;
	if (csqcg.input_servertime)
	{
		cmd->fservertime = *csqcg.input_servertime;
		cmd->servertime = *csqcg.input_servertime*1000;
	}
	if (csqcg.input_clienttime)
		cmd->fclienttime = *csqcg.input_clienttime;

	if (csqcg.input_cursor_screen)
		Vector2Copy(csqcg.input_cursor_screen, cmd->cursor_screen);
	if (csqcg.input_cursor_trace_start)
		VectorCopy(csqcg.input_cursor_trace_start, cmd->cursor_start);
	if (csqcg.input_cursor_trace_endpos)
		VectorCopy(csqcg.input_cursor_trace_endpos, cmd->cursor_impact);
	if (csqcg.input_cursor_entitynumber)
		cmd->cursor_entitynumber = *csqcg.input_cursor_entitynumber;

	if (csqcg.input_head_status)
		cmd->vr[VRDEV_HEAD].status = *csqcg.input_head_status;
	if (csqcg.input_head_origin)
		VectorCopy(csqcg.input_head_origin, cmd->vr[VRDEV_HEAD].origin);
	if (csqcg.input_head_velocity)
		VectorCopy(csqcg.input_head_velocity, cmd->vr[VRDEV_HEAD].velocity);
	if (csqcg.input_head_angles)
	{
		cmd->vr[VRDEV_HEAD].angles[0] = ANGLE2SHORT(csqcg.input_head_angles[0]);
		cmd->vr[VRDEV_HEAD].angles[1] = ANGLE2SHORT(csqcg.input_head_angles[1]);
		cmd->vr[VRDEV_HEAD].angles[2] = ANGLE2SHORT(csqcg.input_head_angles[2]);
	}
	if (csqcg.input_head_avelocity)
	{
		cmd->vr[VRDEV_HEAD].avelocity[0] = ANGLE2SHORT(csqcg.input_head_avelocity[0]);
		cmd->vr[VRDEV_HEAD].avelocity[1] = ANGLE2SHORT(csqcg.input_head_avelocity[1]);
		cmd->vr[VRDEV_HEAD].avelocity[2] = ANGLE2SHORT(csqcg.input_head_avelocity[2]);
	}
	if (csqcg.input_head_weapon)
		cmd->vr[VRDEV_HEAD].weapon = *csqcg.input_head_weapon;

	if (csqcg.input_left_status)
		cmd->vr[VRDEV_LEFT].status = *csqcg.input_left_status;
	if (csqcg.input_left_origin)
		VectorCopy(csqcg.input_left_origin, cmd->vr[VRDEV_LEFT].origin);
	if (csqcg.input_left_velocity)
		VectorCopy(csqcg.input_left_velocity, cmd->vr[VRDEV_LEFT].velocity);
	if (csqcg.input_left_angles)
	{
		cmd->vr[VRDEV_LEFT].angles[0] = ANGLE2SHORT(csqcg.input_left_angles[0]);
		cmd->vr[VRDEV_LEFT].angles[1] = ANGLE2SHORT(csqcg.input_left_angles[1]);
		cmd->vr[VRDEV_LEFT].angles[2] = ANGLE2SHORT(csqcg.input_left_angles[2]);
	}
	if (csqcg.input_left_avelocity)
	{
		cmd->vr[VRDEV_LEFT].avelocity[0] = ANGLE2SHORT(csqcg.input_left_avelocity[0]);
		cmd->vr[VRDEV_LEFT].avelocity[1] = ANGLE2SHORT(csqcg.input_left_avelocity[1]);
		cmd->vr[VRDEV_LEFT].avelocity[2] = ANGLE2SHORT(csqcg.input_left_avelocity[2]);
	}
	if (csqcg.input_left_weapon)
		cmd->vr[VRDEV_LEFT].weapon = *csqcg.input_left_weapon;

	if (csqcg.input_right_status)
		cmd->vr[VRDEV_RIGHT].status = *csqcg.input_right_status;
	if (csqcg.input_right_origin)
		VectorCopy(csqcg.input_right_origin, cmd->vr[VRDEV_RIGHT].origin);
	if (csqcg.input_right_velocity)
		VectorCopy(csqcg.input_right_velocity, cmd->vr[VRDEV_RIGHT].velocity);
	if (csqcg.input_right_angles)
	{
		cmd->vr[VRDEV_RIGHT].angles[0] = ANGLE2SHORT(csqcg.input_right_angles[0]);
		cmd->vr[VRDEV_RIGHT].angles[1] = ANGLE2SHORT(csqcg.input_right_angles[1]);
		cmd->vr[VRDEV_RIGHT].angles[2] = ANGLE2SHORT(csqcg.input_right_angles[2]);
	}
	if (csqcg.input_right_avelocity)
	{
		cmd->vr[VRDEV_RIGHT].avelocity[0] = ANGLE2SHORT(csqcg.input_right_avelocity[0]);
		cmd->vr[VRDEV_RIGHT].avelocity[1] = ANGLE2SHORT(csqcg.input_right_avelocity[1]);
		cmd->vr[VRDEV_RIGHT].avelocity[2] = ANGLE2SHORT(csqcg.input_right_avelocity[2]);
	}
	if (csqcg.input_right_weapon)
		cmd->vr[VRDEV_RIGHT].weapon = *csqcg.input_right_weapon;
}

//sets implicit pause (only works when singleplayer)
static void QCBUILTIN PF_cl_setpause (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	cl.implicitpause = !!G_FLOAT(OFS_PARM0);
}

static void QCBUILTIN PF_cl_RotateMoves (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{	//changes the past...
	float *angles = G_VECTOR(OFS_PARM0);
	int frame;
	vec3_t of,ou, nf,nu;
	vec4_t mat[3];
	vec3_t a;
	int seat = ((prinst->callargc>1)?G_FLOAT(OFS_PARM1):csqc_playerseat);
	if (seat < 0 || seat >= MAX_SPLITS)
	{
		G_FLOAT(OFS_RETURN) = false;
		return;
	}
	AngleVectorsFLU(angles, mat[0], mat[1], mat[2]);
	mat[0][3] = mat[1][3] = mat[2][3] = 0;
	for (frame = 0; frame < countof(cl.outframes); frame++)
	{
		if (cl.outframes[frame].cmd_sequence > cl.ackedmovesequence)
		{
			a[0] = SHORT2ANGLE(cl.outframes[frame].cmd[seat].angles[0]);
			a[1] = SHORT2ANGLE(cl.outframes[frame].cmd[seat].angles[1]);
			a[2] = SHORT2ANGLE(cl.outframes[frame].cmd[seat].angles[2]);
			AngleVectors(a, of, NULL, ou);
			VectorTransform(of, mat, nf);
			VectorTransform(ou, mat, nu);
			VectorAngles(nf, nu, a, false);
			cl.outframes[frame].cmd[seat].angles[0] = ANGLE2SHORT(a[0]);
			cl.outframes[frame].cmd[seat].angles[1] = ANGLE2SHORT(a[1]);
			cl.outframes[frame].cmd[seat].angles[2] = ANGLE2SHORT(a[2]);
		}
	}
}
//get the input commands, and stuff them into some globals.
static void QCBUILTIN PF_cs_getinputstate (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	usercmd_t *cmd;
	usercmd_t tmp;
	extern usercmd_t cl_pendingcmd[MAX_SPLITS];
	int f = G_FLOAT(OFS_PARM0);
	int seat = ((prinst->callargc>1)?G_FLOAT(OFS_PARM1):csqc_playerseat);

	if (seat < 0 || seat >= MAX_SPLITS)
	{
		G_FLOAT(OFS_RETURN) = false;
		return;
	}

	f = G_FLOAT(OFS_PARM0);
	if (cl.paused && f >= cl.ackedmovesequence)
	{
		G_FLOAT(OFS_RETURN) = false;
		return;
	}

	/*outgoing_sequence says how many packets have actually been sent, but there's an extra pending packet which has not been sent yet - be warned though, its data will change in the coming frames*/
	if (f == cl.movesequence)
	{
		int i;
		cmd = &cl_pendingcmd[seat];

		tmp = *cmd;
		cmd = &tmp;
		for (i=0 ; i<3 ; i++)
			cmd->angles[i] = ((int)(csqc_playerview->viewangles[i]*65536.0/360)&65535);
		if (!cmd->msec)
			*cmd = cl.outframes[(f-1)&UPDATE_MASK].cmd[seat];
		cmd->msec = (realtime - cl.outframes[(f-1)&UPDATE_MASK].senttime)*1000;
		cmd->sequence = f;

		//make sure we have the latest info...
		cmd->vr[VRDEV_LEFT] = csqc_playerview->vrdev[VRDEV_LEFT];
		cmd->vr[VRDEV_RIGHT] = csqc_playerview->vrdev[VRDEV_RIGHT];
		cmd->vr[VRDEV_HEAD] = csqc_playerview->vrdev[VRDEV_HEAD];
	}
	else
	{
		if (cl.outframes[f&UPDATE_MASK].cmd_sequence != f)
		{
			G_FLOAT(OFS_RETURN) = false;
			return;
		}
		cmd = &cl.outframes[f&UPDATE_MASK].cmd[seat];
	}

	cs_set_input_state(cmd);

	G_FLOAT(OFS_RETURN) = true;
}

//read lots of globals, run the default player physics, write lots of globals.
//not intended to affect client state at all
static void QCBUILTIN PF_cs_runplayerphysics (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float msecs;
	r_spikes_qcpmoves++;	//FTESurf Patch 1446
	float oldtime = *csqcg.time;

	csqcedict_t *ent = (void*)G_EDICT(prinst, OFS_PARM0);
	int mt = ent->v->movetype;
	if (prinst->callargc < 1)
	{
		csqc_deprecated("runplayerphysics with no ent");
		return;
	}
	if (ent->readonly)
	{
		csqc_deprecated("runplayerphysics called on read-only entity");
		return;
	}

	if (!csqc_world.worldmodel)
		return;	//urm..

	VALGRIND_MAKE_MEM_UNDEFINED(&pmove, sizeof(pmove));

	//debugging field

	pmove.jump_msec = 0;//(cls.z_ext & Z_EXT_PM_TYPE) ? 0 : from->jump_msec;

//set up the movement command
	msecs = *csqcg.input_timelength*1000;
	//precision inaccuracies. :(
	pmove.cmd.angles[0] = ANGLE2SHORT(csqcg.input_angles[0]);
	pmove.cmd.angles[1] = ANGLE2SHORT(csqcg.input_angles[1]);
	pmove.cmd.angles[2] = ANGLE2SHORT(csqcg.input_angles[2]);
	pmove.cmd.fineyaw = csqcg.input_fineyaw ? *csqcg.input_fineyaw : 0;	//FTESurf Patch 3087
	VectorCopy(csqcg.input_angles, pmove.angles);

	pmove.cmd.sequence = *csqcg.clientcommandframe;
	pmove.cmd.forwardmove = csqcg.input_movevalues[0];
	pmove.cmd.sidemove = csqcg.input_movevalues[1];
	pmove.cmd.upmove = csqcg.input_movevalues[2];
	pmove.cmd.buttons = *csqcg.input_buttons;
	pmove.onladder = false;
	pmove.safeorigin_known = false;
	pmove.capsule = false;	//FIXME

	movevars.bunnyspeedcap = cl.bunnyspeedcap;
	movevars.coordtype = cls.netchan.message.prim.coordtype;
	movevars.noclipsmoothtau = CL_NoclipSmoothTau();	//FTESurf Patch 2301
	if (csqc_playerseat >= 0 && cl.playerview[csqc_playerseat].playernum+1 == ent->xv->entnum)
	{
		movevars.entgravity = cl.playerview[csqc_playerseat].entgravity;
		movevars.maxspeed = cl.playerview[csqc_playerseat].maxspeed;
	}
	else
	{
		movevars.entgravity = 1;
		movevars.maxspeed = cl.playerview[0].maxspeed;
	}
	if (ent->xv->gravity)
		movevars.entgravity = ent->xv->gravity;

	if (ent->xv->entnum)
		pmove.skipent = ent->xv->entnum;
	else
		pmove.skipent = -1;
	mt &= 255;
	switch(mt)
	{
	default:
	case MOVETYPE_WALK:
		pmove.pm_type = PM_NORMAL;
		break;
	case MOVETYPE_NOCLIP:
		pmove.pm_type = PM_SPECTATOR;
		break;
	case MOVETYPE_FLY_WORLDONLY:
	case MOVETYPE_FLY:
		pmove.pm_type = PM_FLY;
		break;
	}
	pmove.jump_held = (int)ent->xv->pmove_flags & PMF_JUMP_HELD;
	pmove.waterjumptime = 0;
	pmove.onground = !!((int)ent->v->flags & FL_ONGROUND);
	VectorCopy(ent->v->origin, pmove.origin);
	VectorCopy(ent->v->velocity, pmove.velocity);
	VectorCopy(ent->v->maxs, pmove.player_maxs);
	VectorCopy(ent->v->mins, pmove.player_mins);
	VectorCopy(ent->xv->gravitydir, pmove.gravitydir);

	CL_SetSolidEntities();
	pmove.momlimit = pmove.momslide = 0;	pmove.momcool = 0;	//FTESurf Patch 882: no trigger state here

	while(msecs > 0)	//break up longer commands
	{
		pmove.cmd.msec = msecs;
		if (pmove.cmd.msec > 50)
			pmove.cmd.msec = 50;
		msecs -= pmove.cmd.msec;
		PM_PlayerMove(1);
	}

	VectorCopy(pmove.angles, ent->v->angles);
	ent->v->angles[0] *= r_meshpitch.value * 1/3.0f;	//FIXME
	VectorCopy(pmove.origin, ent->v->origin);
	VectorCopy(pmove.velocity, ent->v->velocity);
	if (pmove.onground)
		ent->v->flags = (int)ent->v->flags | FL_ONGROUND;
	else
		ent->v->flags = (int)ent->v->flags & ~FL_ONGROUND;
	ent->xv->pmove_flags = 0;
	ent->xv->pmove_flags += pmove.jump_held ? PMF_JUMP_HELD : 0;
	ent->xv->pmove_flags += pmove.onladder ? PMF_LADDER : 0;

	//fixme: touch triggers?
	World_LinkEdict (&csqc_world, (wedict_t*)ent, true);

	*csqcg.time = oldtime;
}

/*FTESurf Patch 2720: getentitytoken("", "class1 class2* @named"): a walk of the map's text that meets only those
  entities.  Three dozen scripts each read the whole text at map start for the few entities they want, a string made
  and compared for every key of every entity.  Here the text is split once, with the parser and the pairing the scripts
  use, and a walk goes from one wanted entity to the next.  What a walk gets is never less than asked for: the first
  entity always comes (a script takes any at all to mean the text was there), and so does one with two classnames.*/
enum
{
	ENTTEXT_NAMED	= 1,	//"@named": a targetname
	ENTTEXT_BRUSH	= 2,	//"@brush": a model of the map's own, "*n"
	ENTTEXT_IO		= 4,	//"@io": a key starting "on", which is every output
	ENTTEXT_ALWAYS	= 8
};
typedef struct
{
	const char *start, *end;	//its "{", and past its "}"
	unsigned int cls;			//index into enttext.cls, ~0u if none
	unsigned int flags;
} enttextent_t;
typedef struct
{
	bucket_t buck;
	unsigned int idx;
	qboolean wanted;
	char name[1];
} enttextcls_t;
static struct
{
	const char *text;	//Mod_GetEntitiesString's, not ours
	unsigned int gen;	//mod_entitiesgen when it was split
	enttextent_t *ent;
	size_t num, max;
	enttextcls_t **cls;
	size_t numcls, maxcls;
	qboolean odd;		//a key with no name: scripts take that for the entity's end, so only the text itself will do
	qboolean filtering;
	unsigned int wantflags;
	size_t at;			//the entity csqcmapentitydata is in
} enttext;
char *QCC_COM_Parse (const char *data);
extern char qcc_token[];
static void CSQC_EntText_Free(void)
{
	size_t i;
	for (i = 0; i < enttext.numcls; i++)
		Z_Free(enttext.cls[i]);
	Z_Free(enttext.cls);
	Z_Free(enttext.ent);
	memset(&enttext, 0, sizeof(enttext));
}
static void CSQC_EntText_Split(const char *text)
{
	const char *prev, *data = text;
	enttextent_t *e;
	enttextcls_t *c;
	hashtable_t names;
	bucket_t *buckets[256];
	qboolean isclass, isname, ismodel;

	CSQC_EntText_Free();
	enttext.text = text;
	enttext.gen = mod_entitiesgen;
	memset(buckets, 0, sizeof(buckets));
	Hash_InitTable(&names, countof(buckets), buckets);
	for (;;)
	{
		prev = data;
		data = QCC_COM_Parse(data);
		if (!data || !*qcc_token)
			return;		//the text's end, or what a script takes for it
		if (strcmp(qcc_token, "{"))
			continue;
		if (enttext.num == enttext.max)
			Z_ReallocElements((void**)&enttext.ent, &enttext.max, enttext.max?enttext.max*2:1024, sizeof(*enttext.ent));
		e = &enttext.ent[enttext.num];
		e->start = prev;
		e->cls = ~0u;
		e->flags = enttext.num?0:ENTTEXT_ALWAYS;
		enttext.num++;
		for (;;)
		{
			prev = data;
			data = QCC_COM_Parse(data);
			if (!data)
			{
				e->end = prev;
				return;
			}
			if (!*qcc_token)
			{
				enttext.odd = true;
				return;
			}
			if (!strcmp(qcc_token, "}"))
				break;
			isclass = !Q_strcasecmp(qcc_token, "classname");
			isname = !Q_strcasecmp(qcc_token, "targetname");
			ismodel = !Q_strcasecmp(qcc_token, "model");
			if (!Q_strncasecmp(qcc_token, "on", 2))
				e->flags |= ENTTEXT_IO;
			prev = data;
			data = QCC_COM_Parse(data);
			if (!data)
			{
				e->end = prev;
				return;
			}
			if (isname && *qcc_token)
				e->flags |= ENTTEXT_NAMED;
			else if (ismodel && *qcc_token == '*')
				e->flags |= ENTTEXT_BRUSH;
			else if (isclass && e->cls != ~0u)
				e->flags |= ENTTEXT_ALWAYS;
			else if (isclass)
			{
				c = Hash_GetInsensitive(&names, qcc_token);
				if (!c)
				{
					if (enttext.numcls == enttext.maxcls)
						Z_ReallocElements((void**)&enttext.cls, &enttext.maxcls, enttext.maxcls?enttext.maxcls*2:128, sizeof(*enttext.cls));
					c = Z_Malloc(sizeof(*c) + strlen(qcc_token));
					strcpy(c->name, qcc_token);
					c->idx = enttext.numcls;
					enttext.cls[enttext.numcls++] = c;
					Hash_AddInsensitive(&names, c->name, c, &c->buck);
				}
				e->cls = c->idx;
			}
		}
		e->end = data;
	}
}
//Sets a walk of text up to meet what want names and nothing else.
static void CSQC_EntText_Want(const char *text, const char *want)
{
	size_t i, len;
	char word[128];
	enttext.filtering = false;
	if (!text)
		return;
	if (enttext.text != text || enttext.gen != mod_entitiesgen)
		CSQC_EntText_Split(text);
	if (enttext.odd || !enttext.num)
		return;
	enttext.wantflags = ENTTEXT_ALWAYS;
	for (i = 0; i < enttext.numcls; i++)
		enttext.cls[i]->wanted = false;
	while ((want = COM_ParseOut(want, word, sizeof(word))))
	{
		len = strlen(word);
		if (!strcmp(word, "@named"))
			enttext.wantflags |= ENTTEXT_NAMED;
		else if (!strcmp(word, "@brush"))
			enttext.wantflags |= ENTTEXT_BRUSH;
		else if (!strcmp(word, "@io"))
			enttext.wantflags |= ENTTEXT_IO;
		else if (len && word[len-1] == '*')
		{
			for (i = 0; i < enttext.numcls; i++)
				if (!Q_strncasecmp(enttext.cls[i]->name, word, len-1))
					enttext.cls[i]->wanted = true;
		}
		else if (*word == '@')
			return;		//a later engine's: everything, which is always right
		else for (i = 0; i < enttext.numcls; i++)
			if (!Q_strcasecmp(enttext.cls[i]->name, word))
				enttext.cls[i]->wanted = true;
	}
	enttext.at = 0;		//always wanted
	csqcmapentitydata = enttext.ent[0].start;
	enttext.filtering = true;
}
static void QCBUILTIN PF_cs_getentitytoken (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	if (prinst->callargc)
	{
		const char *s = PR_GetStringOfs(prinst, OFS_PARM0);
		if (*s == 0 && csqc_world.worldmodel)
		{
			if (csqc_world.worldmodel && csqc_world.worldmodel->loadstate == MLS_LOADING)
				COM_WorkerPartialSync(csqc_world.worldmodel, &csqc_world.worldmodel->loadstate, MLS_LOADING);
			s = Mod_GetEntitiesString(csqc_world.worldmodel);
		}
		csqcmapentitydata = s;
		enttext.filtering = false;
		if (prinst->callargc > 1 && !*PR_GetStringOfs(prinst, OFS_PARM0))
			CSQC_EntText_Want(s, PR_GetStringOfs(prinst, OFS_PARM1));
		G_INT(OFS_RETURN) = 0;
		return;
	}

	if (enttext.filtering && csqcmapentitydata && csqcmapentitydata >= enttext.ent[enttext.at].end)
	{
		enttextent_t *e;
		csqcmapentitydata = NULL;
		if (enttext.gen == mod_entitiesgen)	//else the text may be gone
		while (++enttext.at < enttext.num)
		{
			e = &enttext.ent[enttext.at];
			if ((e->flags & enttext.wantflags) || (e->cls != ~0u && enttext.cls[e->cls]->wanted))
			{
				csqcmapentitydata = e->start;
				break;
			}
		}
	}

	if (!csqcmapentitydata)
	{
		//nothing more to parse
		G_INT(OFS_RETURN) = 0;
	}
	else
	{
		csqcmapentitydata = QCC_COM_Parse(csqcmapentitydata);

		if (!csqcmapentitydata)	//hit the end
			G_INT(OFS_RETURN) = 0;
		else
			RETURN_TSTRING(qcc_token);
	}
}

static void CheckSendPings(void)
{	//quakeworld sends a 'pings' client command to retrieve the frequently updating stuff
	if (realtime - cl.last_ping_request > 2)
	{
		cl.last_ping_request = realtime;
		CL_SendClientCommand(true, "pings");
	}
}

static const char *PF_cs_getplayerkey_internal (unsigned int pnum, const char *keyname)
{
	static char buffer[64];
	char *ret;

	if ((unsigned int)pnum >= (unsigned int)cl.allocated_client_slots)
		ret = "";
	else if (!strcmp(keyname, "viewentity"))	//compat with DP. Yes, I know this is in the wrong place. This is an evil hack.
	{
		ret = buffer;
		sprintf(ret, "%i", pnum+1);
	}
	else if (!*cl.players[pnum].name)
		ret = "";	//player isn't on the server.
	else if (!strcmp(keyname, "spectator_target"))
	{
		// Like viewentity, this is an edict number, but it also works in wallcam.
		int seat, target = -1;
		for (seat = 0; seat < cl.splitclients; ++seat)
			if (cl.playerview[seat].playernum == pnum && cl.playerview[seat].spectator)
			{
				target = Cam_TrackNum(&cl.playerview[seat]);
				break;
			}
		snprintf(buffer, sizeof(buffer), "%d", target + 1);
		ret = buffer;
	}
	else if (!strcmp(keyname, "ping"))
	{
		CheckSendPings();

		ret = buffer;
		sprintf(ret, "%i", cl.players[pnum].ping);
	}
	else if (!strcmp(keyname, "frags"))
	{
		ret = buffer;
		sprintf(ret, "%i", cl.players[pnum].frags);
	}
	else if (!strcmp(keyname, "userid"))
	{
		ret = buffer;
		sprintf(ret, "%i", cl.players[pnum].userid);
	}
	else if (!strcmp(keyname, "pl"))	//packet loss
	{
		CheckSendPings();

		ret = buffer;
		sprintf(ret, "%i", cl.players[pnum].pl);
	}
	else if (!strcmp(keyname, "activetime"))
	{
		ret = buffer;
		sprintf(ret, "%f", realtime - cl.players[pnum].realentertime);
	}
//	else if (!strcmp(keyname, "entertime"))
//	{
//		ret = buffer;
//		sprintf(ret, "%i", (int)cl.players[pnum].entertime);
//	}
	else if (!strcmp(keyname, "topcolor_rgb"))
	{
		unsigned int col = cl.players[pnum].dtopcolor;
		ret = buffer;
		if (col < 16)
		{
			col = Sbar_ColorForMap(col);
			sprintf(ret, "'%g %g %g'", host_basepal[col*3+0]/255.0, host_basepal[col*3+1]/255.0, host_basepal[col*3+2]/255.0);
		}
		else
			sprintf(ret, "'%g %g %g'", ((col&0xff0000)>>16)/255.0, ((col&0x00ff00)>>8)/255.0, ((col&0x0000ff)>>0)/255.0);
	}
	else if (!strcmp(keyname, "bottomcolor_rgb"))
	{
		unsigned int col = cl.players[pnum].dbottomcolor;
		ret = buffer;
		if (col < 16)
		{
			col = Sbar_ColorForMap(col);
			sprintf(ret, "'%g %g %g'", host_basepal[col*3+0]/255.0, host_basepal[col*3+1]/255.0, host_basepal[col*3+2]/255.0);
		}
		else
			sprintf(ret, "'%g %g %g'", ((col&0xff0000)>>16)/255.0, ((col&0x00ff00)>>8)/255.0, ((col&0x0000ff)>>0)/255.0);
	}
#ifdef HAVE_LEGACY
	else if (csqc_isdarkplaces && !strcmp(keyname, "colors"))	//checks to see if a player has locally been set to ignored (for text chat)
	{
		ret = buffer;
		sprintf(ret, "%i", cl.players[pnum].dtopcolor + cl.players[pnum].dbottomcolor*16);
	}
#endif
	else if (!strcmp(keyname, "ignored"))	//checks to see if a player has locally been set to ignored (for text chat)
	{
		ret = buffer;
		sprintf(ret, "%i", (int)cl.players[pnum].ignored);
	}
#ifdef VOICECHAT
	else if (!strcmp(keyname, "vignored"))	//checks to see this player's voicechat is ignored.
	{
		ret = buffer;
		sprintf(ret, "%i", (int)cl.players[pnum].vignored);
	}
	else if (!strcmp(keyname, "voipspeaking"))
	{
		ret = buffer;
		sprintf(ret, "%i", S_Voip_Speaking(pnum));
	}
	else if (!strcmp(keyname, "voiploudness"))
	{
		ret = buffer;
		if (pnum == csqc_playerview->playernum)
			sprintf(ret, "%i", S_Voip_Loudness(false));
		else
			sprintf(ret, "%i", S_Voip_ClientLoudness(pnum));
	}
#endif
	else
	{
		ret = InfoBuf_ValueForKey(&cl.players[pnum].userinfo, keyname);
	}
	return ret;
}

//string(float pnum, string keyname)
static void QCBUILTIN PF_cs_getplayerkeystring (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int pnum = G_FLOAT(OFS_PARM0);
	const char *keyname = PR_GetStringOfs(prinst, OFS_PARM1);
	const char *ret;
	if (pnum < 0)
	{
		if (csqc_resortfrags)
		{
			Sbar_SortFrags(true, false);
			csqc_resortfrags = false;
		}
		if (pnum >= -scoreboardlines)
		{//sort by
			pnum = fragsort[-(pnum+1)];
		}
	}

	ret = PF_cs_getplayerkey_internal(pnum, keyname);
	if (*ret)
		RETURN_TSTRING(ret);
	else
		G_INT(OFS_RETURN) = 0;
}
static void QCBUILTIN PF_cs_getplayerkeyfloat (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int pnum = G_FLOAT(OFS_PARM0);
	const char *keyname = PR_GetStringOfs(prinst, OFS_PARM1);
	const char *ret;
	if (pnum < 0)
	{
		if (csqc_resortfrags)
		{
			Sbar_SortFrags(true, false);
			csqc_resortfrags = false;
		}
		if (pnum >= -scoreboardlines)
		{//sort by
			pnum = fragsort[-(pnum+1)];
		}
	}

	ret = PF_cs_getplayerkey_internal(pnum, keyname);
	if (*ret)
		G_FLOAT(OFS_RETURN) = strtod(ret, NULL);
	else
		G_FLOAT(OFS_RETURN) = (prinst->callargc >= 3)?G_FLOAT(OFS_PARM2):0;
}
static void QCBUILTIN PF_cs_getplayerkeyblob (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int pnum = G_FLOAT(OFS_PARM0);
	const char *keyname = PR_GetStringOfs(prinst, OFS_PARM1);
	int qcptr = G_INT(OFS_PARM2);
	int qcsize = G_INT(OFS_PARM3);
	void *ptr;
	if (pnum < 0)
	{
		if (csqc_resortfrags)
		{
			Sbar_SortFrags(true, false);
			csqc_resortfrags = false;
		}
		if (pnum >= -scoreboardlines)
		{//sort by
			pnum = fragsort[-(pnum+1)];
		}
	}

	if (qcptr < 0 || qcptr+qcsize >= prinst->stringtablesize)
	{
		PR_BIError(prinst, "PF_cs_getplayerkeyblob: invalid pointer\n");
		return;
	}
	ptr = (prinst->stringtable + qcptr);

	if ((unsigned int)pnum >= (unsigned int)cl.allocated_client_slots)
		G_INT(OFS_RETURN) = 0;
	else
	{
		size_t blobsize = 0;
		const char *blob = InfoBuf_BlobForKey(&cl.players[pnum].userinfo, keyname, &blobsize, NULL);

		if (qcptr)
		{
			blobsize = min(blobsize, qcsize);
			memcpy(ptr, blob, blobsize);
			G_INT(OFS_RETURN) = blobsize;
		}
		else
			G_INT(OFS_RETURN) = blobsize;
	}
}

static void QCBUILTIN PF_cs_infokey (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *ent = (csqcedict_t*)G_EDICT(prinst, OFS_PARM0);
	const char *keyname = PR_GetStringOfs(prinst, OFS_PARM1);
	const char *ret;
	if (!ent->entnum)
		ret = PF_cl_serverkey_internal(keyname);
	else
	{
		int pnum = ent->xv->entnum-1;	//figure out which ssqc entity this is meant to be
		if (pnum < 0)
		{
			csqc_deprecated("infokey: entity does not correlate to an ssqc entity\n");
			ret = "";
		}
		else if (pnum >= cl.allocated_client_slots)
		{
			csqc_deprecated("infokey: entity does not correlate to an ssqc player entity\n");
			ret = "";
		}
		else
			ret = PF_cs_getplayerkey_internal(pnum, keyname);
	}
	if (*ret)
		RETURN_TSTRING(ret);
	else
		G_INT(OFS_RETURN) = 0;
}

static int PR_CSQC_NamedBuiltinUnsupported(const char *name);
static void QCBUILTIN PF_checkextension (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *extname = PR_GetStringOfs(prinst, OFS_PARM0);
	static unsigned short last[64];	//where the name at this address was found last time: tried first
	unsigned short *l = &last[(((size_t)extname * 0x9E3779B1u) >> 16) & (countof(last)-1)];
	int i = *l, ebi;
	if (i >= QSG_Extensions_count || !QSG_Extensions[i].name || strcmp(QSG_Extensions[i].name, extname))
		i = 0;
	for (; i < QSG_Extensions_count; i++)
	{
		if (!QSG_Extensions[i].name)
			continue;

		if (!strcmp(QSG_Extensions[i].name, extname))
		{
			*l = i;
			if (QSG_Extensions[i].extensioncheck)
			{
				extcheck_t ctx = {prinst->parms->user, cls.fteprotocolextensions, cls.fteprotocolextensions2};
				G_FLOAT(OFS_RETURN) = QSG_Extensions[i].extensioncheck(&ctx);
			}
			else
			{
				//make sure all of its builtins are actually supported.
				//if any is marked as 'fixme' then we've not implemented it in csqc yet.
				for (ebi = 0; ebi < countof(QSG_Extensions[i].builtinnames) && QSG_Extensions[i].builtinnames[ebi]; ebi++)
					if (PR_CSQC_NamedBuiltinUnsupported(QSG_Extensions[i].builtinnames[ebi]))
					{
						G_FLOAT(OFS_RETURN) = false;
						return;
					}

				G_FLOAT(OFS_RETURN) = true;
			}
			return;
		}
	}
	G_FLOAT(OFS_RETURN) = false;
}

void QCBUILTIN PF_soundupdate (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	wedict_t		*entity	= G_WEDICT(prinst, OFS_PARM0);
	int				channel	= G_FLOAT(OFS_PARM1);
	const char		*sample = PR_GetStringOfs(prinst, OFS_PARM2);
	float			volume = G_FLOAT(OFS_PARM3);
	float			attenuation = G_FLOAT(OFS_PARM4);
	float			pitchpct = (prinst->callargc >= 6)?G_FLOAT(OFS_PARM5)*0.01:0;
	unsigned int	flags = (prinst->callargc>=7)?G_FLOAT(OFS_PARM6):0;
	float			startoffset = (prinst->callargc>=8)?G_FLOAT(OFS_PARM7):0;

	sfx_t		*sfx = S_PrecacheSound(sample);
	vec3_t		org;

	VectorCopy(entity->v->origin, org);
	if (entity->v->solid == SOLID_BSP)
	{
		VectorMA(org, 0.5, entity->v->mins, org);
		VectorMA(org, 0.5, entity->v->maxs, org);
	}

	G_FLOAT(OFS_RETURN) = S_UpdateSound(-entity->entnum, channel, sfx, org, entity->v->velocity, volume, attenuation, startoffset, pitchpct, flags);
}
void QCBUILTIN PF_stopsound (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	wedict_t	*entity	= G_WEDICT(prinst, OFS_PARM0);
	int			channel	= G_FLOAT(OFS_PARM1);

	S_StopSound(-entity->entnum, channel);
}
void QCBUILTIN PF_getsoundtime (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	wedict_t	*entity	= G_WEDICT(prinst, OFS_PARM0);
	int			channel	= G_FLOAT(OFS_PARM1);

	G_FLOAT(OFS_RETURN) = S_GetSoundTime(-entity->entnum, channel);
}
void QCBUILTIN PF_getchannellevel (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	wedict_t	*entity	= G_WEDICT(prinst, OFS_PARM0);
	int			channel	= G_FLOAT(OFS_PARM1);

	G_FLOAT(OFS_RETURN) = S_GetChannelLevel(-entity->entnum, channel);
}
static void QCBUILTIN PF_cs_sound(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char		*sample;
	int			channel;
	csqcedict_t		*entity;
	float volume;
	float attenuation;
	float pitchpct;
	unsigned int flags;
	float startoffset;

	sfx_t *sfx;
	vec3_t		org;

	entity = (csqcedict_t*)G_EDICT(prinst, OFS_PARM0);
	channel = G_FLOAT(OFS_PARM1);
	sample = PR_GetStringOfs(prinst, OFS_PARM2);
	volume = G_FLOAT(OFS_PARM3);
	attenuation = G_FLOAT(OFS_PARM4);
	pitchpct = (prinst->callargc>=6)?G_FLOAT(OFS_PARM5)*0.01:0;
	flags = (prinst->callargc>=7)?G_FLOAT(OFS_PARM6):0;
	startoffset = (prinst->callargc>=8)?G_FLOAT(OFS_PARM7):0;

	sfx = S_PrecacheSound(sample);

	VectorCopy(entity->v->origin, org);
	if (entity->v->solid == SOLID_BSP)
	{
		VectorMA(org, 0.5, entity->v->mins, org);
		VectorMA(org, 0.5, entity->v->maxs, org);
	}

	if (sfx)
		S_StartSound(-entity->entnum, channel, sfx, org, entity->v->velocity, volume, attenuation, startoffset, pitchpct, flags);
}

static void QCBUILTIN PF_cs_pointsound(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *sample;
	float *origin;
	float volume;
	float attenuation;
	float pitchpct;

	sfx_t *sfx;

	origin = G_VECTOR(OFS_PARM0);
	sample = PR_GetStringOfs(prinst, OFS_PARM1);
	volume = G_FLOAT(OFS_PARM2);
	attenuation = G_FLOAT(OFS_PARM3);
	if (prinst->callargc >= 5)
		pitchpct = G_FLOAT(OFS_PARM4)*0.01;
	else
		pitchpct = 0;

	sfx = S_PrecacheSound(sample);
	if (sfx)
		S_StartSound(0, 0, sfx, origin, NULL, volume, attenuation, 0, pitchpct, 0);
}

static void QCBUILTIN PF_cs_particle(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *org = G_VECTOR(OFS_PARM0);
	float *dir = G_VECTOR(OFS_PARM1);
	float colour = G_FLOAT(OFS_PARM2);
	float count = G_FLOAT(OFS_PARM2);

	pe->RunParticleEffect(org, dir, colour, count);
}
static void QCBUILTIN PF_cs_particle2(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float		*org, *dmin, *dmax;
	float		colour;
	float		count;
	float    effect;

	org = G_VECTOR(OFS_PARM0);
	dmin = G_VECTOR(OFS_PARM1);
	dmax = G_VECTOR(OFS_PARM2);
	colour = G_FLOAT(OFS_PARM3);
	effect = G_FLOAT(OFS_PARM4);
	count = G_FLOAT(OFS_PARM5);

	pe->RunParticleEffect2 (org, dmin, dmax, colour, effect, count);
}

static void QCBUILTIN PF_cs_particle3(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float		*org, *box;
	float		colour;
	float		count;
	float    effect;

	org = G_VECTOR(OFS_PARM0);
	box = G_VECTOR(OFS_PARM1);
	colour = G_FLOAT(OFS_PARM2);
	effect = G_FLOAT(OFS_PARM3);
	count = G_FLOAT(OFS_PARM4);

	pe->RunParticleEffect3(org, box, colour, effect, count);
}

static void QCBUILTIN PF_cs_particle4(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float		*org;
	float		radius;
	float		colour;
	float		count;
	float    effect;

	org = G_VECTOR(OFS_PARM0);
	radius = G_FLOAT(OFS_PARM1);
	colour = G_FLOAT(OFS_PARM2);
	effect = G_FLOAT(OFS_PARM3);
	count = G_FLOAT(OFS_PARM4);

	pe->RunParticleEffect4(org, radius, colour, effect, count);
}


void QCBUILTIN PF_cl_effect(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *org = G_VECTOR(OFS_PARM0);
	const char *name = PR_GetStringOfs(prinst, OFS_PARM1);
	float startframe = G_FLOAT(OFS_PARM2);
	float endframe = G_FLOAT(OFS_PARM3);
	float framerate = G_FLOAT(OFS_PARM4);
	model_t *mdl;

	mdl = Mod_ForName(name, MLV_WARN);
	if (mdl)
		CL_SpawnSpriteEffect(org, NULL, NULL, mdl, startframe, endframe, framerate, mdl->type==mod_sprite?-1:1, 1, 0, 0, P_INVALID, 0, 0, 1.0f, 1.0f, 1.0f);
	else
		Con_Printf("PF_cl_effect: Couldn't load model %s\n", name);
}

void QCBUILTIN PF_cl_ambientsound(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char		*samp;
	float		*pos;
	float 		vol, attenuation;

	pos = G_VECTOR (OFS_PARM0);
	samp = PR_GetStringOfs(prinst, OFS_PARM1);
	vol = G_FLOAT(OFS_PARM2);
	attenuation = G_FLOAT(OFS_PARM3);

	S_StaticSound (S_PrecacheSound (samp), pos, vol, attenuation);
}

static void QCBUILTIN PF_cs_lightstyle (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int stnum = G_FLOAT(OFS_PARM0);
	const char *str = PR_GetStringOfs(prinst, OFS_PARM1);
	vec3_t rgb = {1,1,1};
	
	if (prinst->callargc >= 3)	//fte is a quakeworld engine
		VectorCopy(G_VECTOR(OFS_PARM2), rgb);

	R_UpdateLightStyle(stnum, str, rgb[0],rgb[1],rgb[2]);
}

static void QCBUILTIN PF_getlightstyle (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	unsigned int stnum = G_FLOAT(OFS_PARM0);

	if (stnum >= cl_max_lightstyles)
	{
		VectorSet(G_VECTOR(OFS_PARM1), 0, 0, 0);
		G_INT(OFS_RETURN) = 0;
		return;
	}

	VectorCopy(cl_lightstyle[stnum].colours, G_VECTOR(OFS_PARM1));
	if (!cl_lightstyle[stnum].length)
		G_INT(OFS_RETURN) = 0;
	else
		RETURN_TSTRING(cl_lightstyle[stnum].map);
}
static void QCBUILTIN PF_getlightstylergb (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	unsigned int stnum = G_FLOAT(OFS_PARM0);
	int value;	//could be float, but that would exceed the precision of R_AnimateLight

	if (stnum >= MAX_NET_LIGHTSTYLES)
	{
		Con_Printf ("PF_getlightstyle: stnum > MAX_LIGHTSTYLES");
		return;
	}

	if (stnum >= cl_max_lightstyles)
	{
		value = ('m'-'a')*22 * r_lightstylescale.value;
		G_VECTOR(OFS_RETURN)[0] = G_VECTOR(OFS_RETURN)[1] = G_VECTOR(OFS_RETURN)[2] = value*(1.0/256);
		return;
	}
	else if (!cl_lightstyle[stnum].length)
		value = ('m'-'a')*22 * r_lightstylescale.value;
	else if (cl_lightstyle[stnum].map[0] == '=')
		value = atof(cl_lightstyle[stnum].map+1)*256*r_lightstylescale.value;
	else
	{
		int v1, v2, vd, i;
		float f;

		f = (cl.time*r_lightstylespeed.value);
		if (f < 0)
			f = 0;
		i = (int)f;
		f -= i;	//this can require updates at 1000 times a second.. Depends on your framerate of course

		v1 = i % cl_lightstyle[stnum].length;
		v1 = cl_lightstyle[stnum].map[v1] - 'a';
		v2 = (i+1) % cl_lightstyle[stnum].length;
		v2 = cl_lightstyle[stnum].map[v2] - 'a';
		vd = v1 - v2;
		if (!r_lightstylesmooth.ival || vd < -r_lightstylesmooth_limit.ival || vd > r_lightstylesmooth_limit.ival)
			value = v1*22*r_lightstylescale.value;
		else
			value = (v1*(1-f) + v2*(f))*22*r_lightstylescale.value;
	}

	VectorScale(cl_lightstyle[stnum].colours, value*(1.0/256), G_VECTOR(OFS_RETURN));
}

static void QCBUILTIN PF_cl_te_gunshot (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	float scaler = 1;
	if (prinst->callargc >= 2)	//fte is a quakeworld engine
		scaler = G_FLOAT(OFS_PARM1);
	if (P_RunParticleEffectType(pos, NULL, scaler, pt_gunshot))
		P_RunParticleEffect (pos, vec3_origin, 0, 20*scaler);
}
static void QCBUILTIN PF_cl_te_bloodqw (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	float scaler = 1;
	if (prinst->callargc >= 2)	//fte is a quakeworld engine
		scaler = G_FLOAT(OFS_PARM1);
	if (P_RunParticleEffectType(pos, NULL, scaler, ptqw_blood))
		if (P_RunParticleEffectType(pos, NULL, scaler, ptdp_blood))
			P_RunParticleEffect (pos, vec3_origin, 73, 20*scaler);
}
static void QCBUILTIN PF_cl_te_blooddp (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	float *dir = G_VECTOR(OFS_PARM1);
	float scaler = G_FLOAT(OFS_PARM2);

	if (P_RunParticleEffectType(pos, dir, scaler, ptdp_blood))
		if (P_RunParticleEffectType(pos, dir, scaler, ptqw_blood))
			P_RunParticleEffect (pos, dir, 73, 20*scaler);
}
static void QCBUILTIN PF_cl_te_lightningblood (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	if (P_RunParticleEffectType(pos, NULL, 1, ptqw_lightningblood))
		P_RunParticleEffect (pos, vec3_origin, 225, 50);
}
static void QCBUILTIN PF_cl_te_spike (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	if (P_RunParticleEffectType(pos, NULL, 1, pt_spike))
		if (P_RunParticleEffectType(pos, NULL, 10, pt_gunshot))
			P_RunParticleEffect (pos, vec3_origin, 0, 10);
}
static void QCBUILTIN PF_cl_te_superspike (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	if (P_RunParticleEffectType(pos, NULL, 1, pt_superspike))
		if (P_RunParticleEffectType(pos, NULL, 2, pt_spike))
			if (P_RunParticleEffectType(pos, NULL, 20, pt_gunshot))
				P_RunParticleEffect (pos, vec3_origin, 0, 20);
}
static void QCBUILTIN PF_cl_te_explosion (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);

	// light
	if (r_explosionlight.value) {
		dlight_t *dl;

		dl = CL_AllocDlight (0);
		VectorCopy (pos, dl->origin);
		dl->radius = 150 + r_explosionlight.value*200;
		dl->die = cl.time + 1;
		dl->decay = 300;

		dl->color[0] = 0.2;
		dl->color[1] = 0.155;
		dl->color[2] = 0.05;
		dl->channelfade[0] = 0.196;
		dl->channelfade[1] = 0.23;
		dl->channelfade[2] = 0.12;
	}

	if (P_RunParticleEffectType(pos, NULL, 1, pt_explosion))
		P_RunParticleEffect(pos, NULL, 107, 1024); // should be 97-111

	Surf_AddStain(pos, -1, -1, -1, 100);

	S_StartSound (0, 0, cl_sfx_r_exp3, pos, NULL, 1, 1, 0, 0, 0);
}
static void QCBUILTIN PF_cl_te_tarexplosion (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	P_RunParticleEffectType(pos, NULL, 1, pt_tarexplosion);

	S_StartSound (0, 0, cl_sfx_r_exp3, pos, NULL, 1, 1, 0, 0, 0);
}
static void QCBUILTIN PF_cl_te_wizspike (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	if (P_RunParticleEffectType(pos, NULL, 1, pt_wizspike))
		P_RunParticleEffect (pos, vec3_origin, 20, 30);

	S_StartSound (0, 0, cl_sfx_knighthit, pos, NULL, 1, 1, 0, 0, 0);
}
static void QCBUILTIN PF_cl_te_knightspike (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	if (P_RunParticleEffectType(pos, NULL, 1, pt_knightspike))
		P_RunParticleEffect (pos, vec3_origin, 226, 20);

	S_StartSound (0, 0, cl_sfx_knighthit, pos, NULL, 1, 1, 0, 0, 0);
}
static void QCBUILTIN PF_cl_te_lavasplash (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	P_RunParticleEffectType(pos, NULL, 1, pt_lavasplash);
}
static void QCBUILTIN PF_cl_te_teleport (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	P_RunParticleEffectType(pos, NULL, 1, pt_teleportsplash);
}
static void QCBUILTIN PF_cl_te_gunshotquad (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	if (P_RunParticleEffectTypeString(pos, vec3_origin, 1, "te_gunshotquad"))
		if (P_RunParticleEffectType(pos, NULL, 1, pt_gunshot))
			P_RunParticleEffect (pos, vec3_origin, 0, 20);
}
static void QCBUILTIN PF_cl_te_spikequad (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	if (P_RunParticleEffectTypeString(pos, vec3_origin, 1, "te_spikequad"))
		if (P_RunParticleEffectType(pos, NULL, 1, pt_spike))
			if (P_RunParticleEffectType(pos, NULL, 10, pt_gunshot))
				P_RunParticleEffect (pos, vec3_origin, 0, 10);
}
static void QCBUILTIN PF_cl_te_superspikequad (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	if (P_RunParticleEffectTypeString(pos, vec3_origin, 1, "te_superspikequad"))
		if (P_RunParticleEffectType(pos, NULL, 1, pt_superspike))
			if (P_RunParticleEffectType(pos, NULL, 2, pt_spike))
				if (P_RunParticleEffectType(pos, NULL, 20, pt_gunshot))
					P_RunParticleEffect (pos, vec3_origin, 0, 20);
}
static void QCBUILTIN PF_cl_te_explosionquad (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	if (P_RunParticleEffectTypeString(pos, vec3_origin, 1, "te_explosionquad"))
		if (P_RunParticleEffectType(pos, NULL, 1, pt_explosion))
			P_RunParticleEffect(pos, NULL, 107, 1024); // should be 97-111

	Surf_AddStain(pos, -1, -1, -1, 100);

	// light
	if (r_explosionlight.value) {
		dlight_t *dl;

		dl = CL_AllocDlight (0);
		VectorCopy (pos, dl->origin);
		dl->radius = 150 + r_explosionlight.value*200;
		dl->die = cl.time + 1;
		dl->decay = 300;

		dl->color[0] = 0.2;
		dl->color[1] = 0.155;
		dl->color[2] = 0.05;
		dl->channelfade[0] = 0.196;
		dl->channelfade[1] = 0.23;
		dl->channelfade[2] = 0.12;
	}

	S_StartSound (0, 0, cl_sfx_r_exp3, pos, NULL, 1, 1, 0, 0, 0);
}

//void(vector org, float radius, float lifetime, vector color) te_customflash
static void QCBUILTIN PF_cl_te_customflash (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *org = G_VECTOR(OFS_PARM0);
	float radius = G_FLOAT(OFS_PARM1);
	float lifetime = G_FLOAT(OFS_PARM2);
	float *colour = G_VECTOR(OFS_PARM3);

	dlight_t *dl;
	// light
	dl = CL_AllocDlight (0);
	VectorCopy (org, dl->origin);
	dl->radius = radius;
	dl->die = cl.time + lifetime;
	dl->decay = dl->radius / lifetime;
	dl->color[0] = colour[0]*0.5f;
	dl->color[1] = colour[1]*0.5f;
	dl->color[2] = colour[2]*0.5f;
}

static void QCBUILTIN PF_cl_te_bloodshower (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *minb = G_VECTOR(OFS_PARM0);
	float *maxb = G_VECTOR(OFS_PARM1);
	vec3_t vel = {0,0,-G_FLOAT(OFS_PARM2)};
	float howmany = G_FLOAT(OFS_PARM3);
	
	P_RunParticleCube(P_FindParticleType("te_bloodshower"), minb, maxb, vel, vel, howmany, 0, false, 0);
}
static void QCBUILTIN PF_cl_te_particlecube (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *minb = G_VECTOR(OFS_PARM0);
	float *maxb = G_VECTOR(OFS_PARM1);
	float *vel = G_VECTOR(OFS_PARM2);
	float howmany = G_FLOAT(OFS_PARM3);
	float color = G_FLOAT(OFS_PARM4);
	float gravity = G_FLOAT(OFS_PARM5);
	float jitter = G_FLOAT(OFS_PARM6);

	P_RunParticleCube(P_INVALID, minb, maxb, vel, vel, howmany, color, gravity, jitter);
}
static void QCBUILTIN PF_cl_te_spark (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	float *pos2 = G_VECTOR(OFS_PARM1);
	float cnt = G_FLOAT(OFS_PARM2);
	P_RunParticleEffectType(pos, pos2, cnt, ptdp_spark);
}
static void QCBUILTIN PF_cl_te_smallflash (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	dlight_t *dl = CL_AllocDlight (0);
	VectorCopy (pos, dl->origin);
	dl->radius = 200;
	dl->decay = 1000;
	dl->die = cl.time + 0.2;
	dl->color[0] = 2.0;
	dl->color[1] = 2.0;
	dl->color[2] = 2.0;
}
static void QCBUILTIN PF_cl_te_explosion2 (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);
	int colorStart = G_FLOAT(OFS_PARM1);
	int colorLength = G_FLOAT(OFS_PARM2);
	int ef = P_FindParticleType(va("TE_EXPLOSION2_%i_%i", colorStart, colorLength));
	if (ef == P_INVALID)
		ef = pt_explosion;
	P_RunParticleEffectType(pos, NULL, 1, ef);
	if (r_explosionlight.value)
	{
		dlight_t *dl = CL_AllocDlight (0);
		VectorCopy (pos, dl->origin);
		dl->radius = 350;
		dl->die = cl.time + 0.5;
		dl->decay = 300;
	}
	S_StartSound (0, 0, cl_sfx_r_exp3, pos, NULL, 1, 1, 0, 0, 0);
}

static void QCBUILTIN PF_cl_te_flamejet (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	vec3_t pos, vel;
	int count;

	// origin
	pos[0] = MSG_ReadCoord ();
	pos[1] = MSG_ReadCoord ();
	pos[2] = MSG_ReadCoord ();

	// velocity
	vel[0] = MSG_ReadCoord ();
	vel[1] = MSG_ReadCoord ();
	vel[2] = MSG_ReadCoord ();

	// count
	count = MSG_ReadByte ();

	if (P_RunParticleEffectType(pos, vel, count, P_FindParticleType("TE_FLAMEJET")))
		P_RunParticleEffect (pos, vel, 232, count);
}

static void QCBUILTIN PF_cl_te_lightning1 (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *ent = (csqcedict_t*)G_EDICT(prinst, OFS_PARM0);
	float *start = G_VECTOR(OFS_PARM1);
	float *end = G_VECTOR(OFS_PARM2);

	CL_AddBeam(BT_Q1LIGHTNING1, ent->entnum+(ent->entnum?MAX_EDICTS:0), start, end);
}
static void QCBUILTIN PF_cl_te_lightning2 (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *ent = (csqcedict_t*)G_EDICT(prinst, OFS_PARM0);
	float *start = G_VECTOR(OFS_PARM1);
	float *end = G_VECTOR(OFS_PARM2);

	CL_AddBeam(BT_Q1LIGHTNING2, ent->entnum+(ent->entnum?MAX_EDICTS:0), start, end);
}
static void QCBUILTIN PF_cl_te_lightning3 (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *ent = (csqcedict_t*)G_EDICT(prinst, OFS_PARM0);
	float *start = G_VECTOR(OFS_PARM1);
	float *end = G_VECTOR(OFS_PARM2);

	CL_AddBeam(BT_Q1LIGHTNING3, ent->entnum+(ent->entnum?MAX_EDICTS:0), start, end);
}
static void QCBUILTIN PF_cl_te_beam (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *ent = (csqcedict_t*)G_EDICT(prinst, OFS_PARM0);
	float *start = G_VECTOR(OFS_PARM1);
	float *end = G_VECTOR(OFS_PARM2);

	CL_AddBeam(BT_Q1BEAM, ent->entnum+(ent->entnum?MAX_EDICTS:0), start, end);
}
static void QCBUILTIN PF_cl_te_plasmaburn (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *pos = G_VECTOR(OFS_PARM0);

	if (P_RunParticleEffectType(pos, NULL, 1, P_FindParticleType("te_plasmaburn")))
		P_RunParticleEffect(pos, vec3_origin, 15, 50);
}
static void QCBUILTIN PF_cl_te_explosionrgb (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *org = G_VECTOR(OFS_PARM0);
	float *colour = G_VECTOR(OFS_PARM1);

	dlight_t *dl;

	if (P_RunParticleEffectType(org, NULL, 1, pt_explosion))
		P_RunParticleEffect(org, NULL, 107, 1024); // should be 97-111

	Surf_AddStain(org, -1, -1, -1, 100);

	// light
	if (r_explosionlight.value)
	{
		dl = CL_AllocDlight (0);
		VectorCopy (org, dl->origin);
		dl->radius = 150 + r_explosionlight.value*200;
		dl->die = cl.time + 0.5;
		dl->decay = 300;

		dl->color[0] = 0.4f*colour[0];
		dl->color[1] = 0.4f*colour[1];
		dl->color[2] = 0.4f*colour[2];
		dl->channelfade[0] = 0;
		dl->channelfade[1] = 0;
		dl->channelfade[2] = 0;
	}

	S_StartSound (0, 0, cl_sfx_r_exp3, org, NULL, 1, 1, 0, 0, 0);
}
static void QCBUILTIN PF_cl_te_particlerain (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *min = G_VECTOR(OFS_PARM0);
	float *max = G_VECTOR(OFS_PARM1);
	float *vel = G_VECTOR(OFS_PARM2);
	float howmany = G_FLOAT(OFS_PARM3);
	float colour = G_FLOAT(OFS_PARM4);

	P_RunParticleWeather(min, max, vel, howmany, colour, "rain");
}
static void QCBUILTIN PF_cl_te_particlesnow (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *min = G_VECTOR(OFS_PARM0);
	float *max = G_VECTOR(OFS_PARM1);
	float *vel = G_VECTOR(OFS_PARM2);
	float howmany = G_FLOAT(OFS_PARM3);
	float colour = G_FLOAT(OFS_PARM4);

	P_RunParticleWeather(min, max, vel, howmany, colour, "snow");
}

static void QCBUILTIN PF_cs_OpenPortal (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int state	= G_FLOAT(OFS_PARM1)!=0;
	wedict_t *ent = G_WEDICT(prinst, OFS_PARM0);
	int portal = ent->xv->style;
	int area1 = ent->pvsinfo.areanum, area2 = ent->pvsinfo.areanum2;
	if (csqc_world.worldmodel && csqc_world.worldmodel->funcs.SetAreaPortalState)
		csqc_world.worldmodel->funcs.SetAreaPortalState(csqc_world.worldmodel, portal, area1, area2, state);
}

static void QCBUILTIN PF_cs_droptofloor (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t		*ent;
	vec3_t		end;
	vec3_t		start;
	trace_t		trace;

	ent = (csqcedict_t*)PROG_TO_EDICT(prinst, *csqcg.self);

	VectorCopy (ent->v->origin, end);
	end[2] -= 512;

	VectorCopy (ent->v->origin, start);
	trace = World_Move (&csqc_world, start, ent->v->mins, ent->v->maxs, end, MOVE_NORMAL, (wedict_t*)ent);

	if (trace.fraction == 1 || trace.allsolid)
		G_FLOAT(OFS_RETURN) = 0;
	else
	{
		VectorCopy (trace.endpos, ent->v->origin);
		World_LinkEdict(&csqc_world, (wedict_t*)ent, false);
		ent->v->flags = (int)ent->v->flags | FL_ONGROUND;
		ent->v->groundentity = EDICT_TO_PROG(prinst, trace.ent);
		G_FLOAT(OFS_RETURN) = 1;
	}
}

// Session cache for static start floors. Never retain QC pointers, dynamic
// stamps or image handles. Fixed footprint, no synchronous filesystem I/O.
// The BSP checksum comes from the loaded model, not the server's map name.
#define SNOW_TEXELS (128*128)
static void QCBUILTIN PF_cl_snowtilecache(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	typedef struct {
		unsigned int bsp, progs, used;
		vec3_t origin, shape;
		char lighting[65];
		unsigned int floor[SNOW_TEXELS], light[SNOW_TEXELS];
	} tile_t;
	static tile_t tiles[16];
	static unsigned int clock;
	tile_t *t, *oldest = tiles;
	model_t *w = csqc_world.worldmodel;
	const char *lighting;
	int i, floorofs, lightofs;
	void *heightbuf, *lightbuf;
	const int bytes = sizeof(tiles[0].floor);
	G_FLOAT(OFS_RETURN) = 0;
	if (prinst->callargc != 6 || !w || w->loadstate != MLS_LOADED || !(w->engineflags & MDLF_SOURCEBSP) || !w->checksum)
		return;
	lighting = PR_GetStringOfs(prinst, OFS_PARM3);
	floorofs = G_INT(OFS_PARM4);
	lightofs = G_INT(OFS_PARM5);
	// Both arguments are mutable QC grid buffers (not VM string handles).
	if (strlen(lighting) != 64 || floorofs <= 0 || lightofs <= 0 ||
		prinst->stringtablesize < bytes || floorofs > prinst->stringtablesize - bytes ||
		lightofs > prinst->stringtablesize - bytes ||
		(floorofs < lightofs ? lightofs - floorofs : floorofs - lightofs) < bytes)
		return;
	heightbuf = PR_GetWriteQCPtr(prinst, floorofs, bytes);
	lightbuf = PR_GetWriteQCPtr(prinst, lightofs, bytes);
	if (!heightbuf || !lightbuf) return;
	for (i = 0; i < countof(tiles); ++i)
	{
		t = &tiles[i];
		if (t->used < oldest->used) oldest = t;
		if (t->bsp != w->checksum || t->progs != csprogs_checksum || strcmp(t->lighting, lighting) ||
			!VectorCompare(t->origin, G_VECTOR(OFS_PARM1)) || !VectorCompare(t->shape, G_VECTOR(OFS_PARM2)))
			continue;
		t->used = ++clock;
		if (!G_FLOAT(OFS_PARM0))
		{
			memcpy(heightbuf, t->floor, bytes);
			memcpy(lightbuf, t->light, bytes);
		}
		G_FLOAT(OFS_RETURN) = 1;
		return;
	}
	if (!G_FLOAT(OFS_PARM0)) return;
	t = oldest;
	t->used = ++clock;
	t->bsp = w->checksum;
	t->progs = csprogs_checksum;
	VectorCopy(G_VECTOR(OFS_PARM1), t->origin);
	VectorCopy(G_VECTOR(OFS_PARM2), t->shape);
	Q_strncpyz(t->lighting, lighting, sizeof(t->lighting));
	memcpy(t->floor, heightbuf, bytes);
	memcpy(t->light, lightbuf, bytes);
	for (i = 0; i < SNOW_TEXELS; ++i) t->floor[i] &= ~255u;
	G_FLOAT(OFS_RETURN) = 1;
}

/*FTESurf Patch 3055: the map's own particle effects. A map is a stranger's file, so its text never passes the
  command buffer: the rows are strings for the game code, the looks go to the parser that takes only r_part blocks.*/
static struct
{
	void *module;
	plugmapeffectsfuncs_t *funcs;
	const mapeffects_t *now;	//of this world:
	model_t *world;
	unsigned int checksum;
} mapfx;
qboolean CSQC_RegisterMapEffects(void *module, plugmapeffectsfuncs_t *funcs)
{
	if (!funcs && mapfx.module != module)
		return false;
	memset(&mapfx, 0, sizeof(mapfx));
	mapfx.module = funcs?module:NULL;
	mapfx.funcs = funcs;
	return true;
}
qboolean CSQC_HasMapEffects(void)
{
	return !!mapfx.funcs;
}
static const mapeffects_t *MapEffects_Now(void)
{
	model_t *w = csqc_world.worldmodel;
	return (w && w->loadstate == MLS_LOADED && w == mapfx.world && w->checksum == mapfx.checksum)?mapfx.now:NULL;
}
static void QCBUILTIN PF_cs_mapfx_load(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	model_t *w = csqc_world.worldmodel;
	G_FLOAT(OFS_RETURN) = -1;
	if (!mapfx.funcs || !w || w->loadstate != MLS_LOADED)
		return;
	mapfx.world = w;
	mapfx.checksum = w->checksum;
	mapfx.now = mapfx.funcs->Load(w);
	G_FLOAT(OFS_RETURN) = mapfx.now?mapfx.now->numrows:0;
}
static void QCBUILTIN PF_cs_mapfx_row(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const mapeffects_t *fx = MapEffects_Now();
	float i = G_FLOAT(OFS_PARM0);
	RETURN_TSTRING((fx && i >= 0 && i < fx->numrows)?fx->row[(unsigned int)i]:"");
}
static void QCBUILTIN PF_cs_mapfx_looks(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const mapeffects_t *fx = MapEffects_Now();
	G_FLOAT(OFS_RETURN) = 0;
#ifdef PSET_SCRIPT
	if (fx)	//a map of nothing but ropes has rows and no blocks
		G_FLOAT(OFS_RETURN) = !fx->looks || PScript_QueueText(fx->looks, fx->lookslen, RESTRICT_INSECURE);
#endif
}

static void QCBUILTIN PF_cl_getlight (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	vec3_t ambient, diffuse, dir;

	if (!csqc_world.worldmodel || csqc_world.worldmodel->lightmaps.maxstyle >= cl_max_lightstyles || csqc_world.worldmodel->loadstate != MLS_LOADED || !csqc_world.worldmodel->funcs.LightPointValues)
		VectorSet(G_VECTOR(OFS_RETURN), 0, 0, 0);
	else
	{
		//FTESurf Patch 2293 (FTESURF_GETLIGHT_LIGHTMAP): lpflags 1 reads the lightmap of the floor up to 96 units below
		if (prinst->callargc > 1 && ((int)G_FLOAT(OFS_PARM1) & 1) && csqc_world.worldmodel->LightPointLightmap)
		{
			vec3_t end;
			VectorCopy(G_VECTOR(OFS_PARM0), end);
			end[2] -= 96;
			if (csqc_world.worldmodel->LightPointLightmap(csqc_world.worldmodel, G_VECTOR(OFS_PARM0), end, G_VECTOR(OFS_RETURN)))
			{
				// Scale actual lightmap hits, never the ambient fallback.
				if (prinst->callargc == 3 && ((int)G_FLOAT(OFS_PARM1) & 2))
					VectorScale(G_VECTOR(OFS_RETURN), G_FLOAT(OFS_PARM2), G_VECTOR(OFS_RETURN));
				return;
			}
		}
		csqc_world.worldmodel->funcs.LightPointValues(csqc_world.worldmodel, G_VECTOR(OFS_PARM0), ambient, diffuse, dir);
		VectorMA(ambient, 0.5, diffuse, G_VECTOR(OFS_RETURN));
	}
}

/*
static void QCBUILTIN PF_Stub (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	Con_Printf("Obsolete csqc builtin (%i) executed\n", prinst->lastcalledbuiltinnumber);
}
*/

static void QCBUILTIN PF_rotatevectorsbytag (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqcedict_t *ent = (csqcedict_t*)G_EDICT(prinst, OFS_PARM0);
	int tagnum = G_FLOAT(OFS_PARM1);

	float *srcorg = ent->v->origin;
	int modelindex = ent->v->modelindex;

	float *retorg = G_VECTOR(OFS_RETURN);

	model_t *mod = CSQC_GetModelForIndex(modelindex);
	float transforms[12];
	float src[12];
	float dest[12];
	int i;
	framestate_t fstate;

	cs_getframestate(ent, ent->xv->renderflags, &fstate);

	if (Mod_GetTag(mod, tagnum, &fstate, transforms))
	{
		VectorCopy(csqcg.v_forward, src+0);
		src[3] = 0;
		VectorNegate(csqcg.v_right, src+4);
		src[7] = 0;
		VectorCopy(csqcg.v_up, src+8);
		src[11] = 0;

		if (ent->xv->scale)
		{
			for (i = 0; i < 12; i+=4)
			{
				transforms[i+0] *= ent->xv->scale;
				transforms[i+1] *= ent->xv->scale;
				transforms[i+2] *= ent->xv->scale;
				transforms[i+3] *= ent->xv->scale;
			}
		}

		R_ConcatRotationsPad((void*)transforms, (void*)src, (void*)dest);

		VectorCopy(dest+0, csqcg.v_forward);
		VectorNegate(dest+4, csqcg.v_right);
		VectorCopy(dest+8, csqcg.v_up);

		VectorCopy(srcorg, retorg);
		for (i = 0 ; i < 3 ; i++)
		{
			retorg[0] += transforms[i*4+3]*src[4*i+0];
			retorg[1] += transforms[i*4+3]*src[4*i+1];
			retorg[2] += transforms[i*4+3]*src[4*i+2];
		}
		return;
	}

	VectorCopy(srcorg, retorg);
}




static void QCBUILTIN PF_cs_break (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	PR_RunWarning (prinst, "break statement\n");
}

//fixme merge with ssqc
static void QCBUILTIN PF_cs_walkmove (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	wedict_t	*ent;
	float	yaw, dist;
	vec3_t	move;
//	dfunction_t	*oldf;
	int 	oldself;
	qboolean settrace;
	vec3_t axis[3];
	float s;

	ent = PROG_TO_WEDICT(prinst, *csqcg.self);
	yaw = G_FLOAT(OFS_PARM0);
	dist = G_FLOAT(OFS_PARM1);
	if (prinst->callargc >= 3 && G_FLOAT(OFS_PARM2))
		settrace = true;
	else
		settrace = false;

	if ( !( (int)ent->v->flags & (FL_ONGROUND|FL_FLY|FL_SWIM) ) )
	{
		G_FLOAT(OFS_RETURN) = 0;
		return;
	}

	World_GetEntGravityAxis(ent, axis);

	yaw = yaw*M_PI*2 / 360;

	s = cos(yaw)*dist;
	VectorScale(axis[0], s, move);
	s = sin(yaw)*dist;
	VectorMA(move, s, axis[1], move);

// save program state, because CS_movestep may call other progs
	oldself = *csqcg.self;

	G_FLOAT(OFS_RETURN) = World_movestep(&csqc_world, (wedict_t*)ent, move, axis, true, false, settrace?cs_settracevars:NULL);

// restore program state
	*csqcg.self = oldself;
}

//fixme merge with ssqc
static void QCBUILTIN PF_cs_movetogoal (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	wedict_t	*ent;
	float dist;
	ent = (wedict_t*)PROG_TO_EDICT(prinst, *csqcg.self);
	dist = G_FLOAT(OFS_PARM0);
	World_MoveToGoal (&csqc_world, ent, dist);
}

/*FTESurf P1598: the level of the console command csprogs is running, -1 outside one.  A builtin that must
  answer only to the player (movementprofile_switch) reads it: a registered command runs for any source.*/
static int csqc_cmdlevel = -1;
static void CS_ConsoleCommand_f(void)
{
	char cmd[2048];
	int seat = CL_TargettedSplit(false);
	int was = csqc_cmdlevel;
	Q_snprintfz(cmd, sizeof(cmd), "%s %s", Cmd_Argv(0), Cmd_Args());
	csqc_cmdlevel = Cmd_ExecLevel;
	CSQC_ConsoleCommand(seat, cmd);
	csqc_cmdlevel = was;
}
/*FTESurf P1598: float() cmdlevel_local -- inside a console command the player ran (their console, their binds)?
  The mode picker refuses `open` otherwise: a server's bind could open it under the player's digit.*/
static void QCBUILTIN PF_cs_cmdlevel_local (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = csqc_cmdlevel == RESTRICT_LOCAL;
}
static void QCBUILTIN PF_cs_registercommand (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	const char *str = PR_GetStringOfs(prinst, OFS_PARM0);
	const char *desc = (prinst->callargc>1)?PR_GetStringOfs(prinst, OFS_PARM1):NULL;
	if (desc && !*desc)
		desc = NULL;
	if (!Cmd_Exists(str))
		Cmd_AddCommandD(str, CS_ConsoleCommand_f, desc);
}

static void QCBUILTIN PF_cs_setlistener (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *origin = G_VECTOR(OFS_PARM0);
	float *forward = G_VECTOR(OFS_PARM1);
	float *right = G_VECTOR(OFS_PARM2);
	float *up = G_VECTOR(OFS_PARM3);
	size_t reverbtype = (prinst->callargc>4)?G_FLOAT(OFS_PARM4):0;
	float *velocity = (prinst->callargc>5)?G_VECTOR(OFS_PARM5):NULL;

	int i = (csqc_playerseat>=0)?csqc_playerseat:0;

	cl.playerview[i].audio.defaulted = false;
	cl.playerview[i].audio.entnum = csqcg.player_localentnum?*csqcg.player_localentnum:cl.playerview[i].viewentity;
	VectorCopy(origin, cl.playerview[i].audio.origin);
	VectorCopy(forward, cl.playerview[i].audio.forward);
	VectorCopy(right, cl.playerview[i].audio.right);
	VectorCopy(up, cl.playerview[i].audio.up);
	cl.playerview[i].audio.reverbtype = reverbtype;
	if (velocity)
		VectorCopy(velocity, cl.playerview[i].audio.velocity);
	else
		VectorClear(cl.playerview[i].audio.velocity);
}
static void QCBUILTIN PF_cs_setupreverb (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int reverbslot = G_FLOAT(OFS_PARM0);
	int qcptr = G_INT(OFS_PARM1);
	int size = G_INT(OFS_PARM2);
	struct reverbproperties_s *ptr;

	//validates the pointer.
	if (qcptr < 0 || qcptr+size >= prinst->stringtablesize)
	{
		PR_BIError(prinst, "PF_cs_setupreverb: invalid reverb pointer\n");
		return;
	}
	ptr = (struct reverbproperties_s*)(prinst->stringtable + qcptr);

	//let the sound system do its thing.
	S_UpdateReverb(reverbslot, ptr, size);
}

#define RSES_NOLERP 1
#define RSES_NOROTATE 2
#define RSES_NOTRAILS 4
#define RSES_NOLIGHTS 8

static void CSQC_LerpStateToCSQC(lerpents_t *le, csqcedict_t *ent, qboolean nolerp)
{
	ent->v->frame = le->newframe[FS_REG];
	ent->xv->frame1time = max(0, cl.servertime - le->newframestarttime[FS_REG]);
	ent->xv->frame2 = le->oldframe[FS_REG];
	ent->xv->frame2time = max(0, cl.servertime - le->oldframestarttime[FS_REG]);
	ent->xv->lerpfrac = bound(0, 1-(ent->xv->frame1time) / le->framelerpdeltatime[FS_REG], 1);

	ent->xv->baseframe = le->newframe[FST_BASE];
	ent->xv->baseframe1time = max(0, cl.servertime - le->newframestarttime[FST_BASE]);
	ent->xv->baseframe2 = le->oldframe[FST_BASE];
	ent->xv->baseframe2time = max(0, cl.servertime - le->oldframestarttime[FST_BASE]);
	ent->xv->baselerpfrac = bound(0, 1-(ent->xv->baseframe1time) / le->framelerpdeltatime[FST_BASE], 1);
	ent->xv->basebone = le->basebone;

	//nettest Patch 155: hand CSQC the networked playback rate so a csqc-side
	//re-render of an engine-networked entity agrees with what the engine's own
	//renderer would have drawn.
	//
	//The frame*time fields above are deliberately left as raw wall-clock.  CSQC
	//may set RF_FRAMETIMESARESTARTTIMES, under which the engine subtracts them
	//from `time` itself (pr_csqc.c, CSQC_FrameStateToRenderState), so baking a
	//rate into them here would apply it twice.  QC that wants rate-correct
	//playback multiplies frame1time by .animrate itself - and for a negative
	//rate counts down from frameduration() - which is the same arithmetic the
	//engine does in CL_LerpNetFrameState and is now expressible from QC.
	ent->xv->animrate = le->animrate ? le->animrate : 1;


	if (nolerp)
	{
		ent->v->origin[0] = le->neworigin[0];
		ent->v->origin[1] = le->neworigin[1];
		ent->v->origin[2] = le->neworigin[2];
		ent->v->angles[0] = le->newangle[0];
		ent->v->angles[1] = le->newangle[1];
		ent->v->angles[2] = le->newangle[2];
	}
	else
	{
		ent->v->origin[0] = le->origin[0];
		ent->v->origin[1] = le->origin[1];
		ent->v->origin[2] = le->origin[2];
		ent->v->angles[0] = le->angles[0];
		ent->v->angles[1] = le->angles[1];
		ent->v->angles[2] = le->angles[2];
	}
}

void CSQC_EntStateToCSQC(unsigned int flags, float lerptime, entity_state_t *src, csqcedict_t *ent)
{
	model_t *model;
	lerpents_t		*le;
	vec3_t oorg, oang, omin, omax;	//FTESurf Patch 1363: collision fields before the update
	float omodel = ent->v->modelindex, osolid = ent->v->solid;

	VectorCopy(ent->v->origin, oorg);
	VectorCopy(ent->v->angles, oang);
	VectorCopy(ent->v->mins, omin);
	VectorCopy(ent->v->maxs, omax);
	le = &cl.lerpents[src->number];

	CSQC_LerpStateToCSQC(le, ent, flags & RSES_NOLERP);


	model = cl.model_precache[src->modelindex];
	if (!(flags & RSES_NOTRAILS))
	{
		//use entnum as a test to see if its new (if the old origin isn't usable)
		if (ent->xv->entnum)
		{
			if (model->particletrail == P_INVALID || pe->ParticleTrail (ent->v->origin, src->origin, model->particletrail, host_frametime, src->number, NULL, &(le->trailstate)))
				if (model->traildefaultindex >= 0)
					pe->ParticleTrailIndex(ent->v->origin, src->origin, P_INVALID, host_frametime, model->traildefaultindex, 0, &(le->trailstate));
		}
	}

	ent->xv->entnum = src->number;
	ent->v->modelindex = src->modelindex;
//	ent->xv->vw_index = src->modelindex2;
//	ent->v->flags = src->flags;
	ent->v->effects = src->effects;

//we ignore the q2 state fields

	ent->v->colormap = src->colormap;
	ent->v->skin = src->skinnum;
	ent->xv->scale = src->scale/16.0f;
	ent->xv->fatness = src->fatness/16.0f;
#ifdef HEXEN2
	ent->xv->drawflags = src->hexen2flags;
	ent->xv->abslight = src->abslight;
#endif
//	ent->xv->abslight = src->abslight;
//	ent->v->dpflags = src->dpflags;
	ent->xv->colormod[0] = src->colormod[0]*(8/256.0f);
	ent->xv->colormod[1] = src->colormod[1]*(8/256.0f);
	ent->xv->colormod[2] = src->colormod[2]*(8/256.0f);
	ent->xv->glowmod[0] = src->glowmod[0]*(8/256.0f);
	ent->xv->glowmod[1] = src->glowmod[1]*(8/256.0f);
	ent->xv->glowmod[2] = src->glowmod[2]*(8/256.0f);
//	ent->xv->glow_size = src->glowsize*4;
//	ent->xv->glow_color = src->glowcolour;
//	ent->xv->glow_trail = !!(state->dpflags & RENDER_GLOWTRAIL);
	ent->xv->alpha = (src->trans==255)?0:src->trans/254.0f;
//	ent->v->solid = src->solid;
//	ent->v->color[0] = src->light[0]/255.0;
//	ent->v->color[1] = src->light[1]/255.0;
//	ent->v->color[2] = src->light[2]/255.0;
//	ent->v->light_lev = src->light[3];
//	ent->xv->style = src->lightstyle;
//	ent->xv->pflags = src->lightpflags;

	ent->xv->tag_entity = src->tagentity;
	ent->xv->tag_index = src->tagindex;

	if (src->solidsize == ES_SOLID_BSP)
	{
		ent->v->solid = SOLID_BSP;
		VectorCopy(model->mins, ent->v->mins);
		VectorCopy(model->maxs, ent->v->maxs);
	}
	else if (src->solidsize)
	{
		ent->v->solid = SOLID_BBOX;
		COM_DecodeSize(src->solidsize, ent->v->mins, ent->v->maxs);
	}
	else
		ent->v->solid = SOLID_NOT;
	if (((wedict_t*)ent)->gridareas[0].l.prev && (ent->v->solid == SOLID_BSP || ent->v->solid == SOLID_PORTAL) &&
		(osolid != ent->v->solid || omodel != ent->v->modelindex || !VectorCompare(oorg, ent->v->origin) ||
		 !VectorCompare(oang, ent->v->angles) || !VectorCompare(omin, ent->v->mins) || !VectorCompare(omax, ent->v->maxs)))
	{	//linked, solid, and moved without a relink: csqc_linewalk stands aside until it is relinked
		extern void CSQC_LineWalkStale(unsigned int entnum, qboolean stale);
		CSQC_LineWalkStale(((wedict_t*)ent)->entnum, true);
	}

	ent->v->movetype = src->u.q1.pmovetype;
	VectorCopy(src->u.q1.exactvelocity, ent->v->velocity);	//P2970

	if (model)
	{
		if (!(flags & RSES_NOROTATE) && (model->flags & MF_ROTATE))
		{
			ent->v->angles[0] = 0;
			ent->v->angles[1] = 100*lerptime;
			ent->v->angles[2] = 0;
		}
	}
}
void CSQC_PlayerStateToCSQC(int pnum, player_state_t *srcp, csqcedict_t *ent)
{
	ent->xv->entnum = pnum+1;

	ent->v->modelindex = srcp->modelindex;
//	ent->xv->vw_index = srcp->modelindex2;
	ent->v->skin = srcp->skinnum;

	CSQC_LerpStateToCSQC(&cl.lerpplayers[pnum], ent, true);
	ent->xv->lerpfrac = 1-(ent->xv->frame1time) / cl.lerpplayers[pnum].framelerpdeltatime[FS_REG];
	ent->xv->lerpfrac = bound(0, ent->xv->lerpfrac, 1);


	VectorCopy(srcp->origin, ent->v->origin);
	VectorCopy(srcp->viewangles, ent->v->angles);

	VectorCopy(srcp->velocity, ent->v->velocity);
	ent->v->angles[0] *= r_meshpitch.value * 0.333;
	ent->v->colormap = pnum+1;
	ent->xv->scale = srcp->scale;
	//ent->v->fatness = srcp->fatness;
	ent->xv->alpha = (srcp->alpha==255)?0:(srcp->alpha/254.0f);

//	ent->v->colormod[0] = srcp->colormod[0]*(8/256.0f);
//	ent->v->colormod[1] = srcp->colormod[1]*(8/256.0f);
//	ent->v->colormod[2] = srcp->colormod[2]*(8/256.0f);
//	ent->v->effects = srcp->effects;
}

unsigned int deltaflags[MAX_PRECACHE_MODELS];
func_t deltafunction[MAX_PRECACHE_MODELS];

typedef struct
{
	unsigned int readpos;	//pos
	unsigned int numents;	//present
	unsigned int maxents;	//buffer size
	struct
	{
		unsigned int n;	//don't rely on the ent->v->entnum, as csqc can corrupt that
		csqcedict_t *e;	//the csqc ent
	} *e;
} csqcdelta_pack_t;
static csqcdelta_pack_t csqcdelta_pack_new;
static csqcdelta_pack_t csqcdelta_pack_old;
float csqcdelta_time;

static csqcedict_t *csqcdelta_playerents[MAX_CLIENTS];

static void CSQC_EntRemove(csqcedict_t *ed)
{
	if (csqcg.CSQC_Ent_Remove)
	{
		*csqcg.self = EDICT_TO_PROG(csqcprogs, ed);
		PR_ExecuteProgram(csqcprogs, csqcg.CSQC_Ent_Remove);
	}
	else
	{
		pe->DelinkTrailstate(&ed->trailstate);
		World_UnlinkEdict((wedict_t*)ed);
		ED_Free (csqcprogs, (void*)ed);
	}
}

qboolean CSQC_DeltaPlayer(int playernum, player_state_t *state)
{
	func_t func;

	if (!state || state->modelindex <= 0 || state->modelindex >= MAX_PRECACHE_MODELS)
	{
		if (csqcdelta_playerents[playernum])
		{
			CSQC_EntRemove(csqcdelta_playerents[playernum]);
			csqcdelta_playerents[playernum] = NULL;
		}
		return false;
	}

	func = deltafunction[state->modelindex];
	if (func)
	{
		void *pr_globals;
		csqcedict_t *ent;

		ent = csqcdelta_playerents[playernum];
		if (!ent)
		{
			ent = (csqcedict_t *)ED_Alloc(csqcprogs, false, 0);
			ent->xv->drawmask = MASK_DELTA;
		}

		CSQC_PlayerStateToCSQC(playernum, state, ent);

		*csqcg.self = EDICT_TO_PROG(csqcprogs, (void*)ent);
		pr_globals = PR_globals(csqcprogs, PR_CURRENT);
		G_FLOAT(OFS_PARM0) = !csqcdelta_playerents[playernum];
		PR_ExecuteProgram(csqcprogs, func);

		csqcdelta_playerents[playernum] = ent;

		return G_FLOAT(OFS_RETURN);
	}
	else if (csqcdelta_playerents[playernum])
	{
		CSQC_EntRemove(csqcdelta_playerents[playernum]);
		csqcdelta_playerents[playernum] = NULL;
	}
	return false;
}

void CSQC_DeltaStart(float time)
{
	csqcdelta_pack_t tmp;
	csqcdelta_time = time;

	tmp = csqcdelta_pack_new;
	csqcdelta_pack_new = csqcdelta_pack_old;
	csqcdelta_pack_old = tmp;

	csqcdelta_pack_new.numents = 0;

	csqcdelta_pack_new.readpos = 0;
	csqcdelta_pack_old.readpos = 0;
}
qboolean CSQC_DeltaUpdate(entity_state_t *src)
{
	//FTE ensures that this function is called with increasing ent numbers each time
	func_t func;
	func = deltafunction[src->modelindex];
	if (func)
	{
		void *pr_globals;
		csqcedict_t *ent, *oldent;

		while (csqcdelta_pack_old.readpos < csqcdelta_pack_old.numents && csqcdelta_pack_old.e[csqcdelta_pack_old.readpos].n < src->number)
		{
			//this entity is stale, remove it.
			CSQC_EntRemove(csqcdelta_pack_old.e[csqcdelta_pack_old.readpos].e);
			csqcdelta_pack_old.readpos++;
		}

		if (csqcdelta_pack_old.readpos >= csqcdelta_pack_old.numents)
			oldent = NULL;	//reached the end of the old frame's ents (so we must be new)
		else if (src->number < csqcdelta_pack_old.e[csqcdelta_pack_old.readpos].n)
			oldent = NULL;	//there's a gap, this one must be new.
		else
		{	//already known.
			oldent = csqcdelta_pack_old.e[csqcdelta_pack_old.readpos].e;
			csqcdelta_pack_old.readpos++;
		}

		if (src->number < maxcsqcentities && csqcent[src->number])
		{
			//in the csqc list (don't permit in the delta list too)
			if (oldent)
				CSQC_EntRemove(oldent);
			return false;
		}

		if (oldent)
			ent = oldent;
		else
		{
			ent = (csqcedict_t *)ED_Alloc(csqcprogs, false, 0);
			if (!csqc_isdarkplaces)
				ent->xv->drawmask = MASK_DELTA;
		}

		CSQC_EntStateToCSQC(deltaflags[src->modelindex], csqcdelta_time, src, ent);


		*csqcg.self = EDICT_TO_PROG(csqcprogs, (void*)ent);
		pr_globals = PR_globals(csqcprogs, PR_CURRENT);
		G_FLOAT(OFS_PARM0) = !oldent;
		PR_ExecuteProgram(csqcprogs, func);
		if (ent->v->solid != SOLID_BSP && ent->v->solid != SOLID_PORTAL)
		{	//FTESurf Patch 1363: the listener left it non-solid (cl_proximity.qc), so no eligible trace can reach it
			extern void CSQC_LineWalkStale(unsigned int entnum, qboolean stale);
			CSQC_LineWalkStale(((wedict_t*)ent)->entnum, false);
		}


		if (csqcdelta_pack_new.maxents <= csqcdelta_pack_new.numents)
		{
			csqcdelta_pack_new.maxents = csqcdelta_pack_new.numents + 64;
			csqcdelta_pack_new.e = BZ_Realloc(csqcdelta_pack_new.e, sizeof(*csqcdelta_pack_new.e)*csqcdelta_pack_new.maxents);
		}
		csqcdelta_pack_new.e[csqcdelta_pack_new.numents].e = ent;
		csqcdelta_pack_new.e[csqcdelta_pack_new.numents].n = src->number;
		csqcdelta_pack_new.numents++;

		return G_FLOAT(OFS_RETURN);
	}
	return false;
}

void CSQC_DeltaEnd(void)
{
	//remove any unreferenced ents stuck on the end
	while (csqcdelta_pack_old.readpos < csqcdelta_pack_old.numents)
	{
		CSQC_EntRemove(csqcdelta_pack_old.e[csqcdelta_pack_old.readpos].e);
		csqcdelta_pack_old.readpos++;
	}
}

static void QCBUILTIN PF_DeltaListen(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int i;
	const char *mname = PR_GetStringOfs(prinst, OFS_PARM0);
	func_t func = G_INT(OFS_PARM1);
	unsigned int flags = G_FLOAT(OFS_PARM2);

	if (csqc_nogameaccess)
	{
		csqc_deprecated("PF_DeltaListen: game access is blocked");
		return;
	}

	if (!prinst->GetFunctionInfo(prinst, func, NULL, NULL, NULL, NULL, 0))
	{
		Con_Printf("PF_DeltaListen: Bad function index\n");
		return;
	}

	if (!strcmp(mname, "*"))
	{
		//yes, even things that are not allocated yet
		for (i = 0; i < MAX_PRECACHE_MODELS; i++)
		{
			deltafunction[i] = func;
			deltaflags[i] = flags;
		}
	}
	else
	{
		for (i = 1; i < MAX_PRECACHE_MODELS; i++)
		{
			if (!cl.model_name[i])
				break;
			if (!strcmp(cl.model_name[i], mname))
			{
				deltafunction[i] = func;
				deltaflags[i] = flags;
				break;
			}
		}
	}
}

/*
FTESurf Patch 270 -- float(float modelindex) getdeltacount

Returns the running total of entity deltas RECEIVED for that modelindex since
the last map load.  Free-running and monotonic on purpose: the caller samples
it twice and divides by the elapsed time, which is the only shape that cannot
be fooled by the sampler's own framerate.

It sits next to PF_DeltaListen because that is the builtin everyone reaches for
first, and it is the wrong one.  deltalisten's callback is driven from
CL_LinkPacketEntities (cl_ents.c:5352), once per rendered frame per matching
entity -- so it measures the framerate, not the network.  This counter is
incremented in CLFTE_ReadDelta, which is entered exactly once per delta
actually parsed out of a packet.

Two things the caller has to get right, neither of them obvious:
  - The count is per MODEL, not per entity, so N bodies sharing one model
    advance it N times as fast.  Divide.
  - A model index is only valid for the map that precached it, and
    CL_ClearState zeroes the counters on every map change (cl_main.c) -- so
    resolve the index per map, not once at startup.
*/
static void QCBUILTIN PF_cs_netcapture (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float action = G_FLOAT(OFS_PARM0);
	RETURN_TSTRING(CL_NetCapture_Query(action == 1 ? 1 : action == 2 ? 2 : 0));
}

static void QCBUILTIN PF_cs_getdeltacount (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float mi = G_FLOAT(OFS_PARM0);

	//G_FLOAT is a float and QC has no unsigned type, so a negative argument
	//would otherwise wrap to a huge index inside CL_GetDeltaCount's bound test.
	if (mi < 0)
		G_FLOAT(OFS_RETURN) = 0;
	else
		G_FLOAT(OFS_RETURN) = CL_GetDeltaCount((unsigned int)mi);
}

static void AngleVectorsIndex (const vec3_t angles, int modelindex, vec3_t forward, vec3_t right, vec3_t up)
{
	vec3_t fixedangles;
	fixedangles[0] = angles[0] * CSQC_PitchScaleForModelIndex(modelindex);
	fixedangles[1] = angles[1];
	fixedangles[2] = angles[2];
	AngleVectors(fixedangles, forward, right, up);
}
static void QCBUILTIN PF_getentity(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int entnum = G_FLOAT(OFS_PARM0);
	int fldnum = G_FLOAT(OFS_PARM1);
	lerpents_t *le;
	entity_state_t *es;

	if (csqc_nogameaccess)
	{
		G_FLOAT(OFS_RETURN+0) = 0;
		G_FLOAT(OFS_RETURN+1) = 0;
		G_FLOAT(OFS_RETURN+2) = 0;
		return;
	}

	if (fldnum == GE_MAXENTS)
	{
		G_FLOAT(OFS_RETURN) = cl.maxlerpents;
		return;
	}

	if (entnum > 0 && entnum <= cl.allocated_client_slots && cl.lerpplayers[entnum-1].sequence == cl.lerpentssequence)
	{
		player_state_t *ps = &cl.inframes[cl.validsequence&UPDATE_MASK].playerstate[entnum-1];
		le = &cl.lerpplayers[entnum-1];

		switch(fldnum)
		{
		case GE_ACTIVE:
			G_FLOAT(OFS_RETURN) = 1;
			break;

		case GE_ORIGIN:
			/*lerped position*/
			VectorCopy(le->origin, G_VECTOR(OFS_RETURN));
			break;
		case GE_SCALE:
			G_FLOAT(OFS_RETURN) = ps->scale / 16.0f;
			break;
		case GE_ALPHA:
			G_FLOAT(OFS_RETURN) = ps->alpha / 255.0f;
			break;
		case GE_COLORMOD:
			G_FLOAT(OFS_RETURN+0) = ps->colourmod[0] / 8.0f;
			G_FLOAT(OFS_RETURN+1) = ps->colourmod[1] / 8.0f;
			G_FLOAT(OFS_RETURN+2) = ps->colourmod[2] / 8.0f;
			break;
		case GE_SKIN:
			G_FLOAT(OFS_RETURN) = ps->skinnum;
			break;
		case GE_MINS:
			VectorCopy(ps->szmins, G_VECTOR(OFS_RETURN));
			break;
		case GE_MAXS:
			VectorCopy(ps->szmaxs, G_VECTOR(OFS_RETURN));
			break;

		case GE_ABSMIN:
			VectorAdd(ps->szmins, le->origin, G_VECTOR(OFS_RETURN));
			break;
		case GE_ABSMAX:
			VectorAdd(ps->szmaxs, le->origin, G_VECTOR(OFS_RETURN));
			break;
		case GE_ORIGINANDVECTORS:
			VectorCopy(le->origin, G_VECTOR(OFS_RETURN));
			AngleVectorsIndex(le->angles, ps->modelindex, csqcg.v_forward, csqcg.v_right, csqcg.v_up);
			break;
		case GE_FORWARD:
			AngleVectorsIndex(le->angles, ps->modelindex, G_VECTOR(OFS_RETURN), NULL, NULL);
			break;
		case GE_RIGHT:
			AngleVectorsIndex(le->angles, ps->modelindex, NULL, G_VECTOR(OFS_RETURN), NULL);
			break;
		case GE_UP:
			AngleVectorsIndex(le->angles, ps->modelindex, NULL, NULL, G_VECTOR(OFS_RETURN));
			break;
		case GE_PANTSCOLOR:
			G_FLOAT(OFS_RETURN) = cl.players[entnum-1].dbottomcolor;
			break;
		case GE_SHIRTCOLOR:
			G_FLOAT(OFS_RETURN) = cl.players[entnum-1].dtopcolor;
			break;
		case GE_LIGHT:
			G_FLOAT(OFS_RETURN) = 0;
			break;

		case GE_MODELINDEX:
			G_FLOAT(OFS_RETURN) = ps->modelindex;
			break;
		case GE_MODELINDEX2:
			G_FLOAT(OFS_RETURN) = ps->command.impulse;	//evil hack
			break;
		case GE_EFFECTS:
			G_FLOAT(OFS_RETURN) = ps->effects;
			break;
		case GE_FRAME:
			G_FLOAT(OFS_RETURN) = ps->frame;
			break;
		case GE_ANGLES:
			VectorCopy(le->angles, G_VECTOR(OFS_RETURN));
			break;
		case GE_FATNESS:
			G_FLOAT(OFS_RETURN) = ps->fatness;
			break;
		case GE_DRAWFLAGS:
			G_FLOAT(OFS_RETURN) = SCALE_ORIGIN_ORIGIN;
			break;
		case GE_ABSLIGHT:
			G_FLOAT(OFS_RETURN) = 0;
			break;
		case GE_GLOWMOD:
			VectorSet(G_VECTOR(OFS_RETURN), 1, 1, 1);
			break;
		case GE_GLOWSIZE:
			G_FLOAT(OFS_RETURN) = 0;
			break;
		case GE_GLOWCOLOUR:
			G_FLOAT(OFS_RETURN) = 0;
			break;
		case GE_RTSTYLE:
			G_FLOAT(OFS_RETURN) = 0;
			break;
		case GE_RTPFLAGS:
			G_FLOAT(OFS_RETURN) = 0;
			break;
		case GE_RTCOLOUR:
			VectorSet(G_VECTOR(OFS_RETURN), 1, 1, 1);
			break;
		case GE_RTRADIUS:
			G_FLOAT(OFS_RETURN) = 0;
			break;
		case GE_TAGENTITY:
			G_FLOAT(OFS_RETURN) = 0;
			break;
		case GE_TAGINDEX:
			G_FLOAT(OFS_RETURN) = 0;
			break;
		case GE_GRAVITYDIR:
			VectorCopy(ps->gravitydir, G_VECTOR(OFS_RETURN));
			break;
		case GE_TRAILEFFECTNUM:
			G_FLOAT(OFS_RETURN) = 0;
			break;

		default:
			VectorCopy(vec3_origin, G_VECTOR(OFS_RETURN));
			break;
		}
		return;
	}

	if (entnum >= cl.maxlerpents || !cl.lerpentssequence || cl.lerpents[entnum].sequence != cl.lerpentssequence)
	{
		if (fldnum != GE_ACTIVE)
			Con_DPrintf("PF_getentity: entity %i is not valid\n", entnum);
		VectorCopy(vec3_origin, G_VECTOR(OFS_RETURN));
		return;
	}
	le = &cl.lerpents[entnum];
	es = le->entstate;
	switch(fldnum)
	{
	case GE_ACTIVE:
		G_FLOAT(OFS_RETURN) = 1;
		break;
	case GE_ORIGIN:
		/*lerped position*/
		VectorCopy(le->origin, G_VECTOR(OFS_RETURN));
		break;
	case GE_SCALE:
		G_FLOAT(OFS_RETURN) = es->scale / 16.0f;
		break;
	case GE_ALPHA:
		G_FLOAT(OFS_RETURN) = es->trans / 255.0f;
		break;
	case GE_COLORMOD:
		G_FLOAT(OFS_RETURN+0) = es->colormod[0] / 8.0f;
		G_FLOAT(OFS_RETURN+1) = es->colormod[1] / 8.0f;
		G_FLOAT(OFS_RETURN+2) = es->colormod[2] / 8.0f;
		break;
	case GE_SKIN:
		G_FLOAT(OFS_RETURN) = es->skinnum;
		break;
	case GE_MINS:
		{
			vec3_t maxs;
			COM_DecodeSize(es->solidsize, G_VECTOR(OFS_RETURN), maxs);
		}
		break;
	case GE_MAXS:
		{
			vec3_t mins;
			COM_DecodeSize(es->solidsize, mins, G_VECTOR(OFS_RETURN));
		}
		break;

	case GE_ABSMIN:
		{
			vec3_t maxs;
			COM_DecodeSize(es->solidsize, G_VECTOR(OFS_RETURN), maxs);
			VectorAdd(G_VECTOR(OFS_RETURN), le->origin, G_VECTOR(OFS_RETURN));
		}
		break;
	case GE_ABSMAX:
		{
			vec3_t mins;
			COM_DecodeSize(es->solidsize, mins, G_VECTOR(OFS_RETURN));
			VectorAdd(G_VECTOR(OFS_RETURN), le->origin, G_VECTOR(OFS_RETURN));
		}
		break;
	case GE_ORIGINANDVECTORS:
		VectorCopy(le->origin, G_VECTOR(OFS_RETURN));
		AngleVectorsIndex(le->angles, es->modelindex, csqcg.v_forward, csqcg.v_right, csqcg.v_up);
		break;
	case GE_FORWARD:
		AngleVectorsIndex(le->angles, es->modelindex, G_VECTOR(OFS_RETURN), NULL, NULL);
		break;
	case GE_RIGHT:
		AngleVectorsIndex(le->angles, es->modelindex, NULL, G_VECTOR(OFS_RETURN), NULL);
		break;
	case GE_UP:
		AngleVectorsIndex(le->angles, es->modelindex, NULL, NULL, G_VECTOR(OFS_RETURN));
		break;
	case GE_PANTSCOLOR:
		if (es->colormap <= cl.allocated_client_slots && !(es->dpflags & RENDER_COLORMAPPED))
			G_FLOAT(OFS_RETURN) = cl.players[es->colormap].dbottomcolor;
		else
			G_FLOAT(OFS_RETURN) = es->colormap & 15;
		break;
	case GE_SHIRTCOLOR:
		if (es->colormap <= cl.allocated_client_slots && !(es->dpflags & RENDER_COLORMAPPED))
			G_FLOAT(OFS_RETURN) = cl.players[es->colormap].dtopcolor;
		else
			G_FLOAT(OFS_RETURN) = es->colormap>>4;
		break;
	case GE_LIGHT:
		G_FLOAT(OFS_RETURN) = 0;
		break;

	case GE_MODELINDEX:
		G_FLOAT(OFS_RETURN) = es->modelindex;
		break;
	case GE_MODELINDEX2:
		G_FLOAT(OFS_RETURN) = es->modelindex2;
		break;
	case GE_EFFECTS:
		G_FLOAT(OFS_RETURN) = es->effects;
		break;
	case GE_FRAME:
		G_FLOAT(OFS_RETURN) = es->frame;
		break;
	case GE_ANGLES:
		VectorCopy(le->angles, G_VECTOR(OFS_RETURN));
		break;
	case GE_FATNESS:
		G_FLOAT(OFS_RETURN) = es->fatness;
		break;
	case GE_DRAWFLAGS:
		G_FLOAT(OFS_RETURN) = es->hexen2flags;
		break;
	case GE_ABSLIGHT:
		G_FLOAT(OFS_RETURN) = es->abslight;
		break;
	case GE_GLOWMOD:
		VectorScale(es->glowmod, 1/8.0, G_VECTOR(OFS_RETURN));
		break;
	case GE_GLOWSIZE:
		G_FLOAT(OFS_RETURN) = es->glowsize;
		break;
	case GE_GLOWCOLOUR:
		G_FLOAT(OFS_RETURN) = es->glowcolour;
		break;
	case GE_RTSTYLE:
		G_FLOAT(OFS_RETURN) = es->lightstyle;
		break;
	case GE_RTPFLAGS:
		G_FLOAT(OFS_RETURN) = es->lightpflags;
		break;
	case GE_RTCOLOUR:
		VectorScale(es->light, 1/1024.0, G_VECTOR(OFS_RETURN));
		break;
	case GE_RTRADIUS:
		G_FLOAT(OFS_RETURN) = es->light[3];
		break;
	case GE_TAGENTITY:
		G_FLOAT(OFS_RETURN) = es->tagentity;
		break;
	case GE_TAGINDEX:
		G_FLOAT(OFS_RETURN) = es->tagindex;
		break;
	case GE_GRAVITYDIR:
		{
			vec3_t a;
			a[0] = ((192+es->u.q1.gravitydir[0])/256.0f) * 360;
			a[1] = (es->u.q1.gravitydir[1]/256.0f) * 360;
			a[2] = 0;
			AngleVectors(a, G_VECTOR(OFS_RETURN), NULL, NULL);
		}
		break;
	case GE_TRAILEFFECTNUM:
		G_FLOAT(OFS_RETURN) = es->u.q1.traileffectnum;
		break;

	default:
		Con_Printf("PF_getentity: field %i is not supported\n", fldnum);
		VectorCopy(vec3_origin, G_VECTOR(OFS_RETURN));
		break;
	}
}


static void QCBUILTIN PF_cs_getplayerstat(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	unsigned int playernum = G_FLOAT(OFS_PARM0);
	unsigned int statnum = G_FLOAT(OFS_PARM1);
	unsigned int stattype = G_FLOAT(OFS_PARM2);
	unsigned int i, j;
	if (playernum >= cl.allocated_client_slots || statnum >= MAX_CL_STATS)
		stattype = ev_void;

	switch(stattype)
	{
	default:
	case ev_void:
		G_FLOAT(OFS_RETURN+0) = 0;
		G_FLOAT(OFS_RETURN+1) = 0;
		G_FLOAT(OFS_RETURN+2) = 0;
		break;

	case ev_integer:
	case ev_uint:
	case ev_field:		//Hopefully NOT useful, certainly not reliable
	case ev_function:	//Hopefully NOT useful
	case ev_pointer:	//NOT useful in a networked capacity.
		G_INT(OFS_RETURN) = cl.players[playernum].stats[statnum];
		break;

	case ev_int64:		//lamely takes two consecutive stats.
	case ev_uint64:
		G_UINT64(OFS_RETURN) =   (puint64_t)((statnum+0 >= MAX_CL_STATS)?0:cl.players[playernum].stats[statnum+0]) |
								((puint64_t)((statnum+1 >= MAX_CL_STATS)?0:cl.players[playernum].stats[statnum+1]) <<32);
		break;

	case ev_float:
		G_FLOAT(OFS_RETURN) = cl.players[playernum].statsf[statnum];
		break;
	case ev_double:	//lame truncation for network.
		G_DOUBLE(OFS_RETURN) = cl.players[playernum].statsf[statnum];
		break;
	case ev_vector:
		G_FLOAT(OFS_RETURN+0) = (statnum+0 >= MAX_CL_STATS)?0:cl.players[playernum].statsf[statnum+0];
		G_FLOAT(OFS_RETURN+1) = (statnum+1 >= MAX_CL_STATS)?0:cl.players[playernum].statsf[statnum+1];
		G_FLOAT(OFS_RETURN+2) = (statnum+2 >= MAX_CL_STATS)?0:cl.players[playernum].statsf[statnum+2];
		break;
	case ev_entity:
		j = cl.players[playernum].stats[statnum];
		if (j < maxcsqcentities && csqcent[j])
			G_INT(OFS_RETURN) = EDICT_TO_PROG(csqcprogs, csqcent[j]);
		else if (j <= cl.allocated_client_slots && j > 0 && csqcdelta_playerents[j])
			G_INT(OFS_RETURN) = EDICT_TO_PROG(csqcprogs, csqcdelta_playerents[j]);
		else
		{
			G_INT(OFS_RETURN) = 0;
			//scan for the delta entity reference.
			for (i = 0; i < csqcdelta_pack_new.numents; i++)
			{
				if (csqcdelta_pack_old.e[i].n == j && csqcdelta_pack_old.e[i].e)
				{
					G_INT(OFS_RETURN) = EDICT_TO_PROG(csqcprogs, csqcdelta_pack_old.e[i].e);
					break;
				}
			}
		}
		break;
	case ev_string:
		G_INT(OFS_RETURN) = 0;	//FIXME: no info, these are not currently tracked in mvds apparently.
		break;
	}
}

void CL_CalcCrouch (playerview_t *pv);
static void QCBUILTIN PF_V_CalcRefdef(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{	//this function is essentially an overcomplicated way to shirk from defining your own view bobbing.
	csqcedict_t *ent = (csqcedict_t*)G_EDICT(prinst, OFS_PARM0);
	vec3_t savedvel;
	/*enum
	{
		TELEPORTED,
		JUMPING,
		DEAD,
		INTERMISSION
	} flags = G_FLOAT(OFS_PARM1);*/
//	csqc_deprecated("V_CalcRefdef has too much undefined behaviour.\n");
//	if (ent->xv->entnum >= 1 && ent->xv->entnum <= MAX_CLIENTS)
//		CSQC_ChangeLocalPlayer(ent->xv->entnum-1);

	/* xonotic requires:
	   cl_followmodel
	   cl_smoothviewheight
	   cl_bobfall
	*/

	csqc_rebuildmatricies = true;

	CL_DecayLights ();

//	CL_ClearEntityLists();

	V_ClearRefdef(csqc_playerview);
	r_refdef.drawsbar = false;	//csqc defaults to no sbar.
	r_refdef.drawcrosshair = false;

	VectorCopy(csqc_playerview->simvel, savedvel);
	VectorCopy(ent->v->origin, csqc_playerview->simorg);
	VectorCopy (ent->v->velocity, csqc_playerview->simvel);
	csqc_playerview->onground = !!((int)ent->v->flags & FL_ONGROUND);
	CL_CalcCrouch (csqc_playerview);
	V_CalcRefdef(csqc_playerview);	//set up the defaults

	VectorCopy(savedvel, csqc_playerview->simvel);
}

static void QCBUILTIN PF_getlocationname(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float *loc = G_VECTOR(OFS_PARM0);
	RETURN_TSTRING(TP_LocationName(loc));
}

#if 1
//static void QCBUILTIN PF_ReadServerEntityState(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
//{
//}
#else
packet_entities_t *CL_ProcessPacketEntities(float *servertime, qboolean nolerp);
static void QCBUILTIN PF_ReadServerEntityState(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	//read the arguments the csqc gave us
	unsigned int flags = G_FLOAT(OFS_PARM0);
	float servertime = G_FLOAT(OFS_PARM1);

	//locals
	packet_entities_t *pack;
	csqcedict_t *ent;
	entity_state_t *src;
	unsigned int i;
	lerpents_t		*le;
	csqcedict_t *oldent;
	oldcsqcpack_t *oldlist, *newlist;
	int oldidx = 0, newidx = 0;
	model_t *model;
	player_state_t *srcp;

	//setup
	servertime += cl.servertime;
	pack = CL_ProcessPacketEntities(&servertime, (flags & RSES_NOLERP));
	if (!pack)
		return;	//we're lagging. can't do anything, just don't update

	for (i = 0; i < cl.allocated_client_slots; i++)
	{
		srcp = &cl.frames[cl.validsequence&UPDATE_MASK].playerstate[i];
		ent = deltaedplayerents[i];
		if (srcp->messagenum == cl.validsequence && (i+1 >= maxcsqcentities || !csqcent[i+1]))
		{
			if (!ent)
			{
				ent = (csqcedict_t *)ED_Alloc(prinst);
				deltaedplayerents[i] = ent;
				G_FLOAT(OFS_PARM0) = true;
			}
			else
			{
				G_FLOAT(OFS_PARM0) = false;
			}

			CSQC_PlayerStateToCSQC(i, srcp, ent);

			if (csqcg.delta_update)
			{
				*csqcg.self = EDICT_TO_PROG(prinst, (void*)ent);
				PR_ExecuteProgram(prinst, csqcg.delta_update);
			}
		}
		else if (ent)
		{
			*csqcg.self = EDICT_TO_PROG(prinst, (void*)ent);
			PR_ExecuteProgram(prinst, csqcg.delta_remove);
			deltaedplayerents[i] = NULL;
		}
	}

	oldlist = &loadedcsqcpack[loadedcsqcpacknum];
	loadedcsqcpacknum ^= 1;
	newlist = &loadedcsqcpack[loadedcsqcpacknum];
	newlist->numents = 0;

	for (i = 0; i < pack->num_entities; i++)
	{
		src = &pack->entities[i];
// CL_LinkPacketEntities

#ifdef warningmsg
#pragma warningmsg("what to do here?")
#endif
//		if (csqcent[src->number])
//			continue;	//don't add the entity if we have one sent specially via csqc protocols.

		if (oldidx == oldlist->numents)
		{	//reached the end of the old frame's ents
			oldent = NULL;
		}
		else
		{
			while (oldidx < oldlist->numents && oldlist->entnum[oldidx] < src->number)
			{
				//this entity is stale, remove it.
				oldent = oldlist->entptr[oldidx];
				*csqcg.self = EDICT_TO_PROG(prinst, (void*)oldent);
				PR_ExecuteProgram(prinst, csqcg.delta_remove);
				oldidx++;
			}

			if (src->number < oldlist->entnum[oldidx])
				oldent = NULL;
			else
			{
				oldent = oldlist->entptr[oldidx];
				oldidx++;
			}
		}

		if (src->number < maxcsqcentities && csqcent[src->number])
		{
			//in the csqc list
			if (oldent)
			{
				*csqcg.self = EDICT_TO_PROG(prinst, (void*)oldent);
				PR_ExecuteProgram(prinst, csqcg.delta_remove);
			}
			continue;
		}

		//note: we don't delta the state here. we just replace the old.
		//its already lerped

		if (oldent)
			ent = oldent;
		else
			ent = (csqcedict_t *)ED_Alloc(prinst);

		CSQC_EntStateToCSQC(flags, servertime, src, ent);

		if (csqcg.delta_update)
		{
			*csqcg.self = EDICT_TO_PROG(prinst, (void*)ent);
			G_FLOAT(OFS_PARM0) = !oldent;
			PR_ExecuteProgram(prinst, csqcg.delta_update);
		}

		if (newlist->maxents <= newidx)
		{
			newlist->maxents = newidx + 64;
			newlist->entptr = BZ_Realloc(newlist->entptr, sizeof(*newlist->entptr)*newlist->maxents);
			newlist->entnum = BZ_Realloc(newlist->entnum, sizeof(*newlist->entnum)*newlist->maxents);
		}
		newlist->entptr[newidx] = ent;
		newlist->entnum[newidx] = src->number;
		newidx++;

	}

	//remove any unreferenced ents stuck on the end
	while (oldidx < oldlist->numents)
	{
		oldent = oldlist->entptr[oldidx];
		*csqcg.self = EDICT_TO_PROG(prinst, (void*)oldent);
		PR_ExecuteProgram(prinst, csqcg.delta_remove);
		oldidx++;
	}

	newlist->numents = newidx;
}
#endif
//be careful to not touch the resource unless we're meant to, to avoid stalling
static void QCBUILTIN PF_resourcestatus(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	int restype = G_FLOAT(OFS_PARM0);
	int doload = G_FLOAT(OFS_PARM1);
	const char *resname = PR_GetStringOfs(prinst, OFS_PARM2);
	int idx, idx2;
	model_t *mod;
	image_t *img;
//	shader_t *sh;
	sfx_t *sfx;
	G_FLOAT(OFS_RETURN) = RESSTATE_NOTKNOWN;
	switch(restype)
	{
	case RESTYPE_MODEL:
		idx = CS_FindModel(resname, &idx2);
		if (idx < 0)
		{
			mod = cl.model_csqcprecache[-idx];
			if (!cl.model_csqcprecache[-idx] && doload && cl.model_csqcname[-idx])
				mod = cl.model_csqcprecache[-idx] = Mod_ForName(Mod_FixName(cl.model_csqcname[-idx], cl.model_name[1]), MLV_WARN);
		}
		else if (idx > 0)
		{
			mod = cl.model_precache[idx];
			if (!cl.model_precache[idx] && doload && cl.model_name[idx])
				mod = cl.model_precache[idx] = Mod_ForName(Mod_FixName(cl.model_name[idx], cl.model_name[1]), MLV_WARN);
		}
		else
			return;

		if (!mod)
			G_FLOAT(OFS_RETURN) = RESSTATE_NOTLOADED;
		else
		{
			if (doload && mod->loadstate == MLS_NOTLOADED)
				Mod_LoadModel (mod, MLV_SILENT);	//should avoid blocking.
			switch(mod->loadstate)
			{
			default:
			case MLS_NOTLOADED:
				G_FLOAT(OFS_RETURN) = RESSTATE_NOTLOADED;
				break;
			case MLS_LOADING:
				G_FLOAT(OFS_RETURN) = RESSTATE_LOADING;
				break;
			case MLS_LOADED:
				G_FLOAT(OFS_RETURN) = RESSTATE_LOADED;
				break;
			case MLS_FAILED:
				G_FLOAT(OFS_RETURN) = RESSTATE_FAILED;
				break;
			}
		}
		return;
	case RESTYPE_SOUND:
		sfx = NULL;
		for (idx=1 ; idx<MAX_PRECACHE_SOUNDS; idx++)
		{
			if (!strcmp(cl.sound_name[idx], resname))
			{
				sfx = cl.sound_precache[idx];
				break;
			}
		}
		if (!sfx)
			sfx = S_FindName(resname, doload, false);
		if (!sfx)
			G_FLOAT(OFS_RETURN) = RESSTATE_NOTKNOWN;
		else
		{
			if (doload && sfx->loadstate == SLS_NOTLOADED)
				S_LoadSound(sfx, true);
			switch(sfx->loadstate)
			{
			case SLS_NOTLOADED:
				G_FLOAT(OFS_RETURN) = RESSTATE_NOTLOADED;
				break;
			case SLS_LOADING:
				G_FLOAT(OFS_RETURN) = RESSTATE_LOADING;
				break;
			case SLS_LOADED:
				G_FLOAT(OFS_RETURN) = RESSTATE_LOADED;
				break;
			case SLS_FAILED:
				G_FLOAT(OFS_RETURN) = RESSTATE_FAILED;
				break;
			}
		}
		break;
/*
	case RESTYPE_PARTICLE:
		G_FLOAT(OFS_RETURN) = RESSTATE_NOTKNOWN;
		break;
	case RESTYPE_SHADER:
		sh = R_RegisterCustom(resname, 0, NULL, NULL);
		if (sh)
		{
			//FIXME: scan through the images.
		}
		else
			G_FLOAT(OFS_RETURN) = RESSTATE_NOTKNOWN;
		break;
	case RESTYPE_SKIN:
		G_FLOAT(OFS_RETURN) = RESSTATE_NOTKNOWN;
		break;
*/
	case RESTYPE_TEXTURE:
		G_FLOAT(OFS_RETURN) = RESSTATE_NOTKNOWN;
		img = Image_FindTexture(resname, NULL, IF_TEXTYPE_ANY);
		if (!img)
			G_FLOAT(OFS_RETURN) = RESSTATE_NOTKNOWN;
		else
		{
			switch(img->status)
			{
			case TEX_NOTLOADED:
				G_FLOAT(OFS_RETURN) = RESSTATE_NOTLOADED;
				break;
			case TEX_LOADING:
				G_FLOAT(OFS_RETURN) = RESSTATE_LOADING;
				break;
			case TEX_LOADED:
				G_FLOAT(OFS_RETURN) = RESSTATE_LOADED;
				break;
			case TEX_FAILED:
				G_FLOAT(OFS_RETURN) = RESSTATE_FAILED;
				break;
			}
		}
		break;
	default:
		G_FLOAT(OFS_RETURN) = RESSTATE_UNSUPPORTED;
		break;
	}
}

//FTESurf Patch 667: clipboard_get is below, beside csqc_realkey: it asks the player.

void QCBUILTIN PF_CL_DrawTextField (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);

/*P1712: float() cl_windowactive: the window has focus (vid.activeapp); the TAS upload offer's countdown waits for it*/
static void QCBUILTIN PF_cl_windowactive(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = vid.activeapp ? 1 : 0;
}
static void QCBUILTIN PF_ui_native_gamefocus(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	//The engine owns console/menu/prompt precedence; QC cannot infer it from cursor mode.
	G_FLOAT(OFS_RETURN) = Key_Dest_Has(kdm_game) && !Key_Dest_Has_Higher(kdm_game);
}

//prefixes:
//PF_ - common, works on any vm
//PF_cs_ - works in csqc only (dependant upon globals or fields)
//PF_cl_ - works in csqc and menu (if needed...)

//warning: functions that depend on globals are bad, mkay?
/*FTESurf Patch 625: defined beside CSQC_KeyPress, below.*/
static void QCBUILTIN PF_cl_acct_sign (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);
static void QCBUILTIN PF_cl_acct_random (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);
static void QCBUILTIN PF_cl_acct_browse (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);
static void QCBUILTIN PF_cl_sys_openfolder (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);
static void QCBUILTIN PF_cl_tasrev_sign (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);
static void QCBUILTIN PF_cs_movementprofile_switch (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);
static void QCBUILTIN PF_cs_video_renderer(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);
static void QCBUILTIN PF_cs_latewarp_set (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);
static void QCBUILTIN PF_cs_latewarp_target (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);
void QCBUILTIN PF_cl_textfield_active (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals);
void CL_Receipt_VM(qboolean made);
void CL_Receipt_VMCode(const void *data, size_t len);
static qboolean csqc_realkey;	/*and its two budgets: see CSQC_KeyPress*/
static int csqc_realkey_signs, csqc_realkey_browses;

/*
  FTESurf Patch 667: PASTE FOR GAME CODE.  Upstream leaves clipboard_get out of
  this VM ("too risky"): the code is the server's, and a clipboard holds
  passwords.  Here the builtin exists and hands nothing over: under a device's
  press of a paste chord (Ctrl+V or Shift+Ins, once a press: CSQC_RealKey) the
  engine asks the player (pr_clcmd.c, CL_PasteAsk), and a yes comes back as
  CSIE_PASTE events for the VM that asked.
*/
static unsigned int csqc_pastevm;	/*moves whenever a VM is shut*/
static int csqc_realkey_pastes;	/*a third budget of a press*/
static int csqc_realkey_code;	/*...and the key that press was of*/
static qboolean CSQC_RealKey(void);
void CL_PasteAsk(void (*give)(const unsigned int *text, int chars, unsigned int vm), unsigned int vm);
void CL_PasteDrop(void (*give)(const unsigned int *text, int chars, unsigned int vm));

static void CSQC_PasteGive(const unsigned int *text, int chars, unsigned int vm)
{
	void *pr_globals;
	int i;

	if (vm != csqc_pastevm)
		return;
	for (i = 0; i < chars; i++)
	{
		if (!csqcprogs || !csqcg.CSQC_InputEvent || CSIE_PASTE >= dpcompat_csqcinputeventtypes.ival)
			break;
		pr_globals = PR_globals(csqcprogs, PR_CURRENT);
		G_FLOAT(OFS_PARM0) = CSIE_PASTE;
		G_FLOAT(OFS_PARM1) = 0;
		G_FLOAT(OFS_PARM2) = text[i];
		G_FLOAT(OFS_PARM3) = 0;
		PR_ExecuteProgram (csqcprogs, csqcg.CSQC_InputEvent);
	}
}
/*float(float cliptype) clipboard_get: `cliptype` is not read, it is the clipboard.
  -> the key being handled is a device's paste chord (so it is not text).*/
static void QCBUILTIN PF_cs_clipboard_get(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	qboolean chord = false;
	if (csqc_realkey_code == 'v' || csqc_realkey_code == 'V')	/*not AltGr's Ctrl+Alt*/
		chord = (keydown[K_LCTRL] || keydown[K_RCTRL]) && !(keydown[K_LALT] || keydown[K_RALT]);
	else if (csqc_realkey_code == K_INS)
		chord = (keydown[K_LSHIFT] || keydown[K_RSHIFT]);
	G_FLOAT(OFS_RETURN) = 0;
	if (!chord || !CSQC_RealKey())
		return;
	G_FLOAT(OFS_RETURN) = 1;
	if (csqc_realkey_pastes < 1)
		return;
	csqc_realkey_pastes--;
	CL_PasteAsk(CSQC_PasteGive, csqc_pastevm);
}

#if defined(USERBE) && defined(RAGDOLL)
static qboolean csqc_quake_physics;
static double csqc_quake_remainder;
#endif

static qboolean csqc_quake_mute;
static int csqc_quake_audioseat;

qboolean CSQC_QuakeMutesSound(int entnum, const char *name, const float *origin)
{
	playerview_t *pv;
	vec3_t delta;
	qboolean teleport;
	if (!csqc_quake_mute || cls.state != ca_active || csqc_quake_audioseat >= cl.splitclients)
		return false;
	pv = &cl.playerview[csqc_quake_audioseat];
	if (*name == '*') name++;
	teleport = !strnicmp(name, "misc/r_tele", 11) || !strnicmp(name, "misc/tele", 9) ||
		!strnicmp(name, "player/teleport", 15) || !strnicmp(name, "ambient/machines/teleport", 25);
	if (entnum > 0 && entnum == pv->playernum+1)
		return teleport || !strnicmp(name, "player/footsteps/", 17) || !strnicmp(name, "player/land", 11) ||
			!strnicmp(name, "player/pl_land", 14) || !strnicmp(name, "player/pl_step", 14) ||
			!strnicmp(name, "player/damage", 13) || !strnicmp(name, "player/pl_fall", 14) ||
			!strnicmp(name, "player/plyrland", 15) || !strnicmp(name, "player/jump", 11) ||
			!strnicmp(name, "player/portal_exit", 18);
	// The stock teleport particle can emit a point sound instead of using
	// the owner's entity. Do not mute map ambience or other players by name.
	if (entnum != 0 || !teleport || !origin)
		return false;
	VectorSubtract(origin, pv->simorg, delta);
	return DotProduct(delta, delta) < 56*56;
}

static void QCBUILTIN PF_quake_camera_audio(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	csqc_quake_audioseat = csqc_playerview ? csqc_playerview - cl.playerview : 0;
	csqc_quake_mute = csqc_quake_audioseat >= 0 && G_FLOAT(OFS_PARM0) != 0;
}

static void QCBUILTIN PF_quake_player_physics(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = 0;
#if defined(USERBE) && defined(RAGDOLL)
	// A plugin loaded at the console did not exist at CSQC_WorldLoaded.
	// Start the missing client world only; never reset an existing solver.
	if (cls.state == ca_active && !cls.demoplayback && csqc_world.worldmodel && csqcmapentitydataloaded)
	{
#ifdef STATIC_BOX3D
		extern cvar_t cl_quake_player;
		// The preference and mount persist across restarts, not the physics plugin.
		// FTESurf Patch 2309: a nonzero argument (Source ragdolls) needs no Quake preference.
		if ((!cl_quake_player.ival && !(prinst->callargc > 0 && G_FLOAT(OFS_PARM0))) || (!csqc_world.rbe && !Plug_EnsureQuakeBox3D()))
			return;
#endif
		if (!csqc_world.rbe)
			World_RBE_Start(&csqc_world);
		if (csqc_world.rbe && !csqc_quake_physics)
		{
			csqc_quake_physics = true;
			csqc_quake_remainder = 0;
		}
		G_FLOAT(OFS_RETURN) = csqc_world.rbe != NULL;
	}
#endif
}

static void QCBUILTIN PF_quake_player_chase(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	// Older gamecode does not have the new clipped view path.
	G_FLOAT(OFS_RETURN) = V_SurfCameraAllowed(csqc_playerview) &&
		(cls.netchan.remote_address.type == NA_LOOPBACK || cls.allow_cheats);
}

static void QCBUILTIN PF_surf_camera_view(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	qboolean allowed = V_SurfCameraAllowed(csqc_playerview);
	G_FLOAT(OFS_RETURN) = allowed;
	if (!allowed || !prinst->callargc)
		return; // with no arguments, just query permission

	// Keep visibility at the sweep's start, not at the displaced camera.
	// For a crash that is the ragdoll near the impact, even after respawn.
	VectorCopy(G_VECTOR(OFS_PARM0), r_refdef.pvsorigin);
	r_refdef.flags |= RDF_SURF_EYEPVS;
	r_refdef.externalview = true;
	r_refdef.drawcrosshair = false;
}

static struct {
	char *name;
	builtin_t bifunc;
	int ebfsnum;
}  BuiltinList[] = {
//0
	{"makevectors",				PF_cs_makevectors, 1},		// #1 void() makevectors (QUAKE)
	{"setorigin",				PF_cs_SetOrigin, 2},		// #2 void(entity e, vector org) setorigin (QUAKE)
	{"setmodel",				PF_cs_SetModel, 3},			// #3 void(entity e, string modl) setmodel (QUAKE)
	{"setsize",					PF_cs_SetSize, 4},			// #4 void(entity e, vector mins, vector maxs) setsize (QUAKE)
//5
	{"breakpoint",				PF_cs_break, 6},			// #6 void() debugbreak (QUAKE)
	{"random",					PF_random,	7},				// #7 float() random (QUAKE)
	{"sound",					PF_cs_sound,	8},			// #8 void(entity e, float chan, string samp, float vol, float atten) sound (QUAKE)
	{"normalize",				PF_normalize,	9},			// #9 vector(vector in) normalize (QUAKE)
//10
	{"error",					PF_error,	10},				// #10 void(string errortext) error (QUAKE)
	{"objerror",				PF_objerror,	11},			// #11 void(string errortext) onjerror (QUAKE)
	{"vlen",					PF_vlen,	12},				// #12 float(vector v) vlen (QUAKE)
	{"vectoyaw",				PF_vectoyaw,	13},			// #13 float(vector v) vectoyaw (QUAKE)
	{"spawn",					PF_Spawn,	14},				// #14 entity() spawn (QUAKE)
	{"remove",					PF_cs_remove,	15},			// #15 void(entity e) remove (QUAKE)
	{"removeinstant",			PF_cs_removeinstant,	0},
	{"traceline",				PF_cs_traceline,	16},		// #16 void(vector v1, vector v2, float nomonst, entity forent) traceline (QUAKE)
	{"checkclient",				PF_NoCSQC,	17},				// #17 entity() checkclient (QUAKE) (don't support)
	{"find",					PF_FindString,	18},			// #18 entity(entity start, .string fld, string match) findstring (QUAKE)
	{"precache_sound",			PF_cs_PrecacheSound,	19},	// #19 void(string str) precache_sound (QUAKE)
//20
	{"precache_model",			PF_cs_PrecacheModel,	20},	// #20 void(string str) precache_model (QUAKE)
	{"stuffcmd",				PF_NoCSQC,	21},		// #21 void(entity client, string s) stuffcmd (QUAKE) (don't support)
	{"findradius",				PF_findradius,	22},		// #22 entity(vector org, float rad) findradius (QUAKE)
#ifdef QCGC
	{"findradius_list",			PF_findradius_list, 0},
	{"find_list",				PF_FindList,			0},
#endif
	{"bprint",					PF_NoCSQC,	23},				// #23 void(string s, ...) bprint (QUAKE) (don't support)
	{"sprint",					PF_NoCSQC,	24},				// #24 void(entity e, string s, ...) sprint (QUAKE) (don't support)
	{"dprint",					PF_dprint,	25},				// #25 void(string s, ...) dprint (QUAKE)
	{"ftos",					PF_ftos,	26},				// #26 string(float f) ftos (QUAKE)
	{"vtos",					PF_vtos,	27},				// #27 string(vector f) vtos (QUAKE)
	{"coredump",				PF_coredump,	28},			// #28 void(void) coredump (QUAKE)
	{"traceon",					PF_traceon,	29},				// #29 void() traceon (QUAKE)
//30
	{"traceoff",				PF_traceoff,	30},			// #30 void() traceoff (QUAKE)
	{"eprint",					PF_eprint,	31},				// #31 void(entity e) eprint (QUAKE)
	{"walkmove",				PF_cs_walkmove,	32},			// #32 float(float yaw, float dist) walkmove (QUAKE)
	{"?",						PF_Fixme,	33},				// #33
	{"droptofloor",				PF_cs_droptofloor,	34},		// #34
	{"lightstyle",				PF_cs_lightstyle,	35},		// #35 void(float lightstyle, string stylestring) lightstyle (QUAKE)
	{"rint",					PF_rint,	36},				// #36 float(float f) rint (QUAKE)
	{"floor",					PF_floor,	37},				// #37 float(float f) floor (QUAKE)
	{"ceil",					PF_ceil,	38},				// #38 float(float f) ceil (QUAKE)
//	{"?",						PF_Fixme,	39},				// #39
//40
	{"checkbottom",				PF_checkbottom,	40},	// #40 float(entity e) checkbottom (QUAKE)
	{"pointcontents",			PF_cs_pointcontents,	41},	// #41 float(vector org) pointcontents (QUAKE)
	{"pointcontentsmask",		PF_cs_pointcontentsmask,	0},	// #41 float(vector org) pointcontents (QUAKE)
//	{"?",						PF_Fixme,	42},				// #42
	{"fabs",					PF_fabs,	43},				// #43 float(float f) fabs (QUAKE)
	{"aim",						PF_NoCSQC,	44},				// #44 vector(entity e, float speed) aim (QUAKE) (don't support)
	{"cvar",					PF_cvar,	45},				// #45 float(string cvarname) cvar (QUAKE)
	{"localcmd",				PF_localcmd,	46},			// #46 void(string str) localcmd (QUAKE)
	{"nextent",					PF_nextent,	47},				// #47 entity(entity e) nextent (QUAKE)
	{"particle",				PF_cs_particle,	48},		// #48 void(vector org, vector dir, float colour, float count) particle (QUAKE)
	{"changeyaw",				PF_changeyaw,	49},			// #49 void() changeyaw (QUAKE)
//50
//	{"?",	PF_Fixme,	50},				// #50
	{"vectoangles",				PF_vectoangles,	51},			// #51 vector(vector v) vectoangles (QUAKE)
//	{"WriteByte",				PF_Fixme,	52},				// #52 void(float to, float f) WriteByte (QUAKE)
//	{"WriteChar",				PF_Fixme,	53},				// #53 void(float to, float f) WriteChar (QUAKE)
//	{"WriteShort",				PF_Fixme,	54},				// #54 void(float to, float f) WriteShort (QUAKE)

//	{"WriteLong",				PF_Fixme,	55},				// #55 void(float to, float f) WriteLong (QUAKE)
//	{"WriteCoord",				PF_Fixme,	56},				// #56 void(float to, float f) WriteCoord (QUAKE)
//	{"WriteAngle",				PF_Fixme,	57},				// #57 void(float to, float f) WriteAngle (QUAKE)
//	{"WriteString",				PF_Fixme,	58},				// #58 void(float to, float f) WriteString (QUAKE)
//	{"WriteEntity",				PF_Fixme,	59},				// #59 void(float to, float f) WriteEntity (QUAKE)

//60
	{"sin",						PF_Sin,	60},					// #60 float(float angle) sin (DP_QC_SINCOSSQRTPOW)
	{"cos",						PF_Cos,	61},					// #61 float(float angle) cos (DP_QC_SINCOSSQRTPOW)
	{"sqrt",					PF_Sqrt,	62},				// #62 float(float value) sqrt (DP_QC_SINCOSSQRTPOW)
	{"changepitch",				PF_changepitch,	63},			// #63 void(entity ent) changepitch (DP_QC_CHANGEPITCH)
	{"tracetoss",				PF_cs_tracetoss,	64},		// #64 void(entity ent, entity ignore) tracetoss (DP_QC_TRACETOSS)

	{"etos",					PF_etos,	65},				// #65 string(entity ent) etos (DP_QC_ETOS)
	{"?",						PF_Fixme,	66},				// #66
	{"movetogoal",				PF_cs_movetogoal,	67},		// #67 void(float step) movetogoal (QUAKE)
	{"precache_file",			PF_cs_precachefile,	68},		// #68 void(string s) precache_file (QUAKE) (don't support)
	{"makestatic",				PF_cs_makestatic,	69},		// #69 void(entity e) makestatic (QUAKE)
//70
	{"changelevel",				PF_NoCSQC,	70},				// #70 void(string mapname) changelevel (QUAKE) (don't support)
//	{"?",						PF_Fixme,	71},				// #71
	{"cvar_set",				PF_cvar_set,	72},			// #72 void(string cvarname, string valuetoset) cvar_set (QUAKE)
	{"centerprint",				PF_NoCSQC,	73},				// #73 void(entity ent, string text) centerprint (QUAKE) (don't support - cprint is supported instead)
	{"ambientsound",			PF_cl_ambientsound,	74},		// #74 void (vector pos, string samp, float vol, float atten) ambientsound (QUAKE)

	{"precache_model2",			PF_cs_PrecacheModel,	75},	// #75 void(string str) precache_model2 (QUAKE)
	{"precache_sound2",			PF_cs_PrecacheSound,	76},	// #76 void(string str) precache_sound2 (QUAKE)
	{"precache_file2",			PF_cs_precachefile,	77},		// #77 void(string str) precache_file2 (QUAKE)
	{"setspawnparms",			PF_NoCSQC,	78},				// #78 void() setspawnparms (QUAKE) (don't support)
	{"logfrag",					PF_NoCSQC,	79},				// #79 void(entity killer, entity killee) logfrag (QW_ENGINE) (don't support)

//80
	{"infokey",					PF_cs_infokey,	80},			// #80 string(entity e, string keyname) infokey (QW_ENGINE) (don't support)
	{"stof",					PF_stof,	81},				// #81 float(string s) stof (FRIK_FILE or QW_ENGINE)
	{"multicast",				PF_NoCSQC,	82},				// #82 void(vector where, float set) multicast (QW_ENGINE) (don't support)

	{"getlightstyle",			PF_getlightstyle,		0},
	{"getlightstylergb",		PF_getlightstylergb,		0},

//90
	{"tracebox",				PF_cs_tracebox,	90},
	{"randomvec",				PF_randomvector,	91},		// #91 vector() randomvec (DP_QC_RANDOMVEC)
	{"snowtilecache",			PF_cl_snowtilecache,	0},
	{"mapfx_load",				PF_cs_mapfx_load,		0},	//FTESurf Patch 3055
	{"mapfx_row",				PF_cs_mapfx_row,		0},
	{"mapfx_looks",				PF_cs_mapfx_looks,		0},
	{"getlight",				PF_cl_getlight,	92},			// #92 vector(vector org) getlight (DP_QC_GETLIGHT)
	{"registercvar",			PF_registercvar,	93},		// #93 void(string cvarname, string defaultvalue) registercvar (DP_QC_REGISTERCVAR)
	{"min",						PF_min,	94},				// #94 float(float a, floats) min (DP_QC_MINMAXBOUND)

	{"max",						PF_max,	95},					// #95 float(float a, floats) max (DP_QC_MINMAXBOUND)
	{"bound",					PF_bound,	96},				// #96 float(float minimum, float val, float maximum) bound (DP_QC_MINMAXBOUND)
	{"pow",						PF_pow,	97},					// #97 float(float value) pow (DP_QC_SINCOSSQRTPOW)
	{"logarithm",				PF_Logarithm,	0},
	{"findfloat",				PF_FindFloat,	98},			// #98 entity(entity start, .float fld, float match) findfloat (DP_QC_FINDFLOAT)
	{"findentity",				PF_FindFloat,	98},			// #98 entity(entity start, .float fld, float match) findfloat (DP_QC_FINDFLOAT)
	{"checkextension",			PF_checkextension,	99},		// #99 float(string extname) checkextension (EXT_CSQC)
	{"checkbuiltin",			PF_checkbuiltin,	0},
	{"anglemod",				PF_anglemod,		102},
	{"anglesub",				PF_anglesub,		0},

//110
	{"fopen",					PF_fopen,	110},				// #110 float(string strname, float accessmode) fopen (FRIK_FILE)
	{"fclose",					PF_fclose,	111},				// #111 void(float fnum) fclose (FRIK_FILE)
	{"fgets",					PF_fgets,	112},				// #112 string(float fnum) fgets (FRIK_FILE)
	{"fputs",					PF_fputs,	113},				// #113 void(float fnum, string str) fputs (FRIK_FILE)
	{"file_sha256_step",		PF_file_sha256_step, 0},
	{"fread",					PF_fread,	0},
	{"fwrite",					PF_fwrite,	0},
	{"fseek",					PF_fseek32,	0},
	{"fsize",					PF_fsize32,	0},
	{"fseek64",					PF_fseek64,	0},
	{"fsize64",					PF_fsize64,	0},
	{"strlen",					PF_strlen,	114},				// #114 float(string str) strlen (FRIK_FILE)

	{"strcat",					PF_strcat,		115},			// #115 string(string str1, string str2, ...) strcat (FRIK_FILE)
	{"substring",				PF_substring,	116},			// #116 string(string str, float start, float length) substring (FRIK_FILE)
	{"stov",					PF_stov,		117},			// #117 vector(string str) stov (FRIK_FILE)
	{"strzone",					PF_strzone,		118},			// #118 string(string str) dupstring (FRIK_FILE)
	{"strunzone",				PF_strunzone,	119},			// #119 void(string str) freestring (FRIK_FILE)
#ifdef QCGC
	{"createbuffer",			PF_createbuffer,	0},
#endif

	{"localsound",				PF_cl_localsound,	177},

//200
	{"getmodelindex",			PF_cs_getmodelindex,	200},
	{"getsoundindex",			PF_cs_getsoundindex,	0},
	{"externcall",				PF_externcall,	201},
	{"addprogs",				PF_cl_addprogs,	202},
	{"externvalue",				PF_externvalue,	203},
	{"externset",				PF_externset,	204},

	{"externrefcall",			PF_externrefcall,	205},
	{"instr",					PF_instr,	206},
	{"openportal",				PF_cs_OpenPortal,	207},	//q2bsps
	{"registertempent",			PF_NoCSQC,	208},//{"RegisterTempEnt", PF_RegisterTEnt,	0,		0,		0,		208},
	{"customtempent",			PF_NoCSQC,	209},//{"CustomTempEnt",	PF_CustomTEnt,		0,		0,		0,		209},
//210
	{"fork",					PF_Fork,	210},//{"fork",			PF_Fork,			0,		0,		0,		210},
	{"abort",					PF_Abort,	211}, //#211 void() abort (FTE_MULTITHREADED)
	{"sleep",					PF_Sleep,	212},//{"sleep",			PF_Sleep,			0,		0,		0,		212},
	{"forceinfokey",			PF_NoCSQC,	213},//{"forceinfokey",	PF_ForceInfoKey,	0,		0,		0,		213},
	{"forceinfokeyblob",		PF_NoCSQC,	0},//{"forceinfokey",	PF_ForceInfoKey,	0,		0,		0,		213},
	{"chat",					PF_NoCSQC,	214},//{"chat",			PF_chat,			0,		0,		0,		214},// #214 void(string filename, float starttag, entity edict) SV_Chat (FTE_NPCCHAT)

	{"particle2",				PF_cs_particle2,	215}, //215 (FTE_PEXT_HEXEN2)
	{"particle3",				PF_cs_particle3,	216}, //216 (FTE_PEXT_HEXEN2)
	{"particle4",				PF_cs_particle4,	217}, //217 (FTE_PEXT_HEXEN2)

//EXT_DIMENSION_PLANES
	{"bitshift",				PF_bitshift,	218},		//#218 bitshift (EXT_DIMENSION_PLANES)
	{"te_lightningblood",		PF_cl_te_lightningblood,	219},// #219 te_lightningblood void(vector org) (FTE_TE_STANDARDEFFECTBUILTINS)

//220
//	{"map_builtin",				PF_Fixme,	220},	//like #100 - takes 2 args. arg0 is builtinname, 1 is number to map to.
	{"strstrofs",				PF_strstrofs,	221},	// #221 float(string s1, string sub) strstrofs (FTE_STRINGS)
	{"str2chr",					PF_str2chr,	222},		// #222 float(string str, float index) str2chr (FTE_STRINGS)
	{"chr2str",					PF_chr2str,	223},		// #223 string(float chr, ...) chr2str (FTE_STRINGS)
	{"strconv",					PF_strconv,	224},		// #224 string(float ccase, float redalpha, float redchars, string str, ...) strconv (FTE_STRINGS)

	{"strpad",					PF_strpad,	225},		// #225 string strpad(float pad, string str1, ...) strpad (FTE_STRINGS)
	{"infoadd",					PF_infoadd,	226},		// #226 string(string old, string key, string value) infoadd
	{"infoget",					PF_infoget,	227},		// #227 string(string info, string key) infoget
	{"strcmp",					PF_strncmp,	228},		// #228 float(string s1, string s2) strcmp (FTE_STRINGS)
	{"strncmp",					PF_strncmp,	228},		// #228 float(string s1, string s2, float len) strncmp (FTE_STRINGS)
	{"strcasecmp",				PF_strncasecmp,	229},	// #229 float(string s1, string s2) strcasecmp (FTE_STRINGS)

//230
	{"strncasecmp",				PF_strncasecmp,	230},	// #230 float(string s1, string s2, float len) strncasecmp (FTE_STRINGS)
	{"strtrim",					PF_strtrim,		0},
	{"calltimeofday",			PF_calltimeofday,	231},
	{"clientstat",				PF_NoCSQC,	232},		// #231 clientstat
	{"runclientphys",			PF_NoCSQC,	233},		// #232 runclientphys
//	{"isbackbuffered",			PF_NoCSQC,	234},		// #233 float(entity ent) isbackbuffered
//I messed up, 234 is meant to be isbackbuffered. luckily that's not present in csqc, but still, this is messy. Don't document this.
	{"rotatevectorsbytag",		PF_rotatevectorsbytag,	234},	// #234

	{"rotatevectorsbyangle",	PF_rotatevectorsbyangles,	235}, // #235
	{"rotatevectorsbyvectors",	PF_rotatevectorsbymatrix,	236}, // #236
	{"skinforname",				PF_skinforname,	237},		// #237
	{"shaderforname",			PF_shaderforname,	238},	// #238
	{"remapshader",				PF_remapshader,		0},
	{"te_bloodqw",				PF_cl_te_bloodqw,	239},	// #239 void te_bloodqw(vector org[, float count]) (FTE_TE_STANDARDEFFECTBUILTINS)

	{"checkpvs",				PF_cs_checkpvs,		240},	//FTESurf Patch 1698
//	{"matchclientname",			PF_matchclient,		241},
	{"sendpacket",				PF_cl_SendPacket,	242},	//void(string dest, string content) sendpacket = #242; (FTE_QC_SENDPACKET)

//	{"bulleten",				PF_bulleten,		243}, (removed builtin)
	{"rotatevectorsbytag",		PF_rotatevectorsbytag,	244},
	{"mod",						PF_mod,				245},

	{"sqlconnect",				PF_NoCSQC,			250},	// #250 float([string host], [string user], [string pass], [string defaultdb], [string driver]) sqlconnect (FTE_SQL)
	{"sqldisconnect",			PF_NoCSQC,			251},	// #251 void(float serveridx) sqldisconnect (FTE_SQL)
	{"sqlopenquery",			PF_NoCSQC,			252},	// #252 float(float serveridx, void(float serveridx, float queryidx, float rows, float columns, float eof) callback, float querytype, string query) sqlopenquery (FTE_SQL)
	{"sqlclosequery",			PF_NoCSQC,			253},	// #253 void(float serveridx, float queryidx) sqlclosequery (FTE_SQL)
	{"sqlreadfield",			PF_NoCSQC,			254},	// #254 string(float serveridx, float queryidx, float row, float column) sqlreadfield (FTE_SQL)
	{"sqlerror",				PF_NoCSQC,			255},	// #255 string(float serveridx, [float queryidx]) sqlerror (FTE_SQL)
	{"sqlescape",				PF_NoCSQC,			256},	// #256 string(float serveridx, string data) sqlescape (FTE_SQL)
	{"sqlversion",				PF_NoCSQC,			257},	// #257 string(float serveridx) sqlversion (FTE_SQL)
	{"sqlreadfloat",			PF_NoCSQC,			258},	// #258 float(float serveridx, float queryidx, float row, float column) sqlreadfloat (FTE_SQL)

	{"json_parse",				PF_json_parse,				0},
	{"json_free",				PF_memfree,					0},
	{"json_get_value_type",		PF_json_get_value_type,		0},
	{"json_get_integer",		PF_json_get_integer,		0},
	{"json_get_float",			PF_json_get_float,			0},
	{"json_get_string",			PF_json_get_string,			0},
	{"json_find_object_child",	PF_json_find_object_child,	0},
	{"json_get_length",			PF_json_get_length,			0},
	{"json_get_child_at_index",	PF_json_get_child_at_index,	0},
	{"json_get_name",			PF_json_get_name,			0},

	{"js_run_script",			PF_js_run_script,	0},

	{"stoi",					PF_stoi,			259},
	{"itos",					PF_itos,			260},
	{"stoh",					PF_stoh,			261},
	{"htos",					PF_htos,			262},
	{"ftoi",					PF_ftoi,			0},
	{"itof",					PF_itof,			0},
	{"ftou",					PF_ftou,			0},
	{"utof",					PF_utof,			0},

	{"skel_create",				PF_skel_create,			263},//float(float modlindex) skel_create = #263; // (FTE_CSQC_SKELETONOBJECTS)
	{"skel_build",				PF_skel_build,			264},//float(float skel, entity ent, float modelindex, float retainfrac, float firstbone, float lastbone, optional float addition) skel_build = #264; // (FTE_CSQC_SKELETONOBJECTS)
	{"skel_build_ptr",			PF_skel_build_ptr,		0},//float(float skel, int numblends, __variant *blends, int blendsize) skel_build_ptr = #0;
	{"skel_get_numbones",		PF_skel_get_numbones,	265},//float(float skel) skel_get_numbones = #265; // (FTE_CSQC_SKELETONOBJECTS)
	{"skel_get_bonename",		PF_skel_get_bonename,	266},//string(float skel, float bonenum) skel_get_bonename = #266; // (FTE_CSQC_SKELETONOBJECTS) (returns tempstring)
	{"skel_get_boneparent",		PF_skel_get_boneparent,	267},//float(float skel, float bonenum) skel_get_boneparent = #267; // (FTE_CSQC_SKELETONOBJECTS)
	{"skel_find_bone",			PF_skel_find_bone,		268},//float(float skel, string tagname) skel_get_boneidx = #268; // (FTE_CSQC_SKELETONOBJECTS)
	{"skel_get_bonerel",		PF_skel_get_bonerel,	269},//vector(float skel, float bonenum) skel_get_bonerel = #269; // (FTE_CSQC_SKELETONOBJECTS) (sets v_forward etc)
	{"skel_get_boneabs",		PF_skel_get_boneabs,	270},//vector(float skel, float bonenum) skel_get_boneabs = #270; // (FTE_CSQC_SKELETONOBJECTS) (sets v_forward etc)
	{"skel_set_bone",			PF_skel_set_bone,		271},//void(float skel, float bonenum, vector org) skel_set_bone = #271; // (FTE_CSQC_SKELETONOBJECTS) (reads v_forward etc)
	{"skel_premul_bone",		PF_skel_premul_bone,	272},//void(float skel, float bonenum, vector org) skel_mul_bone = #272; // (FTE_CSQC_SKELETONOBJECTS) (reads v_forward etc)
	{"skel_premul_bones",		PF_skel_premul_bones,	273},//void(float skel, float startbone, float endbone, vector org) skel_mul_bone = #273; // (FTE_CSQC_SKELETONOBJECTS) (reads v_forward etc)
	{"skel_postmul_bone",		PF_skel_postmul_bone,	0},//void(float skel, float bonenum, vector org) skel_mul_bone = #272; // (FTE_CSQC_SKELETONOBJECTS) (reads v_forward etc)
//	{"skel_postmul_bones",		PF_skel_postmul_bones,	0},//void(float skel, float startbone, float endbone, vector org) skel_mul_bone = #273; // (FTE_CSQC_SKELETONOBJECTS) (reads v_forward etc)
	{"skel_copybones",			PF_skel_copybones,		274},//void(float skeldst, float skelsrc, float startbone, float entbone) skel_copybones = #274; // (FTE_CSQC_SKELETONOBJECTS)
	{"skel_delete",				PF_skel_delete,			275},//void(float skel) skel_delete = #275; // (FTE_CSQC_SKELETONOBJECTS)
	{"frameforname",			PF_frameforname,		276},//float(float modidx, string framename) frameforname = #276 (FTE_CSQC_SKELETONOBJECTS)
	{"frameduration",			PF_frameduration,		277},//float(float modidx, float framenum) frameduration = #277 (FTE_CSQC_SKELETONOBJECTS)
	{"frameforaction",			PF_frameforaction,		0},//float(float modidx, int actionid) frameforaction = #0
	{"processmodelevents",		PF_processmodelevents,	0},
	{"getnextmodelevent",		PF_getnextmodelevent,	0},
	{"getmodeleventidx",		PF_getmodeleventidx,	0},

	{"getlocationname",			PF_getlocationname,		0},
	{"crossproduct",			PF_crossproduct,		0},
	{"pushmove", 				PF_pushmove, 			0},
#ifdef TERRAIN
	{"terrain_edit",			PF_terrain_edit,		278},//void(float action, vector pos, float radius, float quant) terrain_edit = #278 (??FTE_TERRAIN_EDIT??)
	{"brush_get",				PF_brush_get,			0},
	{"brush_create",			PF_brush_create,		0},
	{"brush_delete",			PF_brush_delete,		0},
	{"brush_selected",			PF_brush_selected,		0},
	{"brush_getfacepoints",		PF_brush_getfacepoints,	0},
	{"brush_calcfacepoints",	PF_brush_calcfacepoints,0},
	{"brush_findinvolume",		PF_brush_findinvolume,	0},

	{"patch_getcp",				PF_patch_getcp,			0},
	{"patch_getmesh",			PF_patch_getmesh,		0},
	{"patch_create",			PF_patch_create,		0},
	{"patch_evaluate",			PF_patch_evaluate,		0},
#endif

#ifdef ENGINE_ROUTING
	{"route_calculate",		PF_route_calculate,		0},
#endif

	{"touchtriggers",			PF_touchtriggers,		279},//void() touchtriggers = #279;
	{"skel_ragupdate",			PF_skel_ragedit,		281},// (FTE_QC_RAGDOLL)
#if defined(SKELETALOBJECTS) && defined(RAGDOLL)
	{"skel_ragupdate_scaled",	PF_skel_ragedit_scaled,	0},
#endif
	{"skel_mmap",				PF_skel_mmap,			282},// (FTE_QC_RAGDOLL)
	{"skel_set_bone_world",		PF_skel_set_bone_world,	283},
	{"frametoname",				PF_frametoname,			284},//string(float modidx, float framenum) frametoname
	{"skintoname",				PF_skintoname,			285},//string(float modidx, float skin) skintoname
	{"resourcestatus",			PF_resourcestatus,		286},

	{"hash_createtab",			PF_hash_createtab,			287},
	{"hash_destroytab",			PF_hash_destroytab,			288},
	{"hash_add",				PF_hash_add,				289},
	{"hash_get",				PF_hash_get,				290},
	{"hash_delete",				PF_hash_delete,				291},
	{"hash_getkey",				PF_hash_getkey,				292},
	{"hash_getcb",				PF_hash_getcb,				293},
	{"checkcommand",			PF_checkcommand,			294},
	{"argescape",				PF_argescape,				295},

	{"modelframecount",			PF_modelframecount,			0},
	{"addmodelhitbox",			PF_addmodelhitbox,			0},	//nettest Patch 36 Part B

//300
	{"clearscene",				PF_R_ClearScene,	300},				// #300 void() clearscene (EXT_CSQC)
	{"addentities",				PF_R_AddEntityMask,	301},				// #301 void(float mask) addentities (EXT_CSQC)
	{"addentity",				PF_R_AddEntity,		302},					// #302 void(entity ent) addentity (EXT_CSQC)
	{"addentity_portal",		PF_R_AddEntityPortal,		0},
	{"addentity_lighting",		PF_R_AddEntityLighting,		0},
	{"addentity_lightingorigin",	PF_R_AddEntityLightingOrigin,	0},
	{"addentity_lightingoffset",	PF_R_AddEntityLightingOffset,	0},

	{"removeentity",			PF_R_RemoveEntity,	0},
	{"setproperty",				PF_R_SetViewFlag,	303},				// #303 float(float property, ...) setproperty (EXT_CSQC)
	{"renderscene",				PF_R_RenderScene,	304},				// #304 void() renderscene (EXT_CSQC)

	{"dynamiclight_add",		PF_R_DynamicLight_AddDynamic,	305},			// #305 float(vector org, float radius, vector lightcolours) adddynamiclight (EXT_CSQC)

	{"R_BeginPolygon",			PF_R_PolygonBegin,	306},				// #306 void(string texturename) R_BeginPolygon (EXT_CSQC_???)
	{"R_PolygonVertex",			PF_R_PolygonVertex,	307},				// #307 void(vector org, vector texcoords, vector rgb, float alpha) R_PolygonVertex (EXT_CSQC_???)
	{"R_EndPolygon",			PF_R_PolygonEnd,	308},				// #308 void() R_EndPolygon (EXT_CSQC_???)
	{"R_EndPolygonRibbon",		PF_R_PolygonEndRibbon, 0},
	{"R_RopeSpan",				PF_R_RopeSpan,			0},
	{"addtrisoup_simple",		PF_R_AddTrisoup_Simple,	0},
	{"R_ArcSpan",			PF_R_ArcSpan,			0},	//FTESurf Patch 2759
	{"smokevol_draw",		PF_cs_smokevol_draw,	0},	//FTESurf Patch 2758

	{"getproperty",				PF_R_GetViewFlag,	309},				// #309 vector/float(float property) getproperty (EXT_CSQC_1)

//310
//maths stuff that uses the current view settings.
	{"unproject",				PF_cs_unproject,	310},				// #310 vector (vector v) unproject (EXT_CSQC)
	{"project",					PF_cs_project,		311},				// #311 vector (vector v) project (EXT_CSQC)

//	{"?",	PF_Fixme,			312},				// #312
//	{"?",	PF_Fixme,		313},					// #313

//2d (immediate) operations
	{"drawtextfield",			PF_CL_DrawTextField,			0/*314*/},
	{"drawline",				PF_CL_drawline,					315},			// #315 void(float width, vector pos1, vector pos2) drawline (EXT_CSQC)
	{"iscachedpic",				PF_CL_is_cached_pic,			316},		// #316 float(string name) iscachedpic (EXT_CSQC)
	{"precache_pic",			PF_CL_precache_pic,				317},		// #317 string(string name, float trywad) precache_pic (EXT_CSQC)
	{"r_uploadimage",			PF_CL_uploadimage,				0},
	{"r_readimage",				PF_CL_readimage,				0},
	{"drawgetimagesize",		PF_CL_drawgetimagesize,			318},		// #318 vector(string picname) draw_getimagesize (EXT_CSQC)
	{"drawgetimagesize_async",	PF_CL_drawgetimagesize_async,	0},			//FTESurf Patch 2746: '0 0 0' while the picture loads, as menu QC has it
	{"freepic",					PF_CL_free_pic,					319},		// #319 void(string name) freepic (EXT_CSQC)
	{"spriteframe",				PF_cs_spriteframe,				0},
//320
	{"drawcharacter",			PF_CL_drawcharacter,			320},		// #320 float(vector position, float character, vector scale, vector rgb, float alpha [, float flag]) drawcharacter (EXT_CSQC, [EXT_CSQC_???])
	{"drawrawstring",			PF_CL_drawrawstring,			321},	// #321 float(vector position, string text, vector scale, vector rgb, float alpha [, float flag]) drawstring (EXT_CSQC, [EXT_CSQC_???])
	{"drawpic",					PF_CL_drawpic,					322},		// #322 float(vector position, string pic, vector size, vector rgb, float alpha [, float flag]) drawpic (EXT_CSQC, [EXT_CSQC_???])
	{"drawrotpic",				PF_CL_drawrotpic,				0},
	{"drawfill",				PF_CL_drawfill,					323},		// #323 float(vector position, vector size, vector rgb, float alpha [, float flag]) drawfill (EXT_CSQC, [EXT_CSQC_???])
	{"drawsetcliparea",			PF_CL_drawsetcliparea,			324},	// #324 void(float x, float y, float width, float height) drawsetcliparea (EXT_CSQC_???)
	{"drawresetcliparea",		PF_CL_drawresetcliparea,		325},		// #325 void(void) drawresetcliparea (EXT_CSQC_???)
	{"ui_native_gamefocus",	PF_ui_native_gamefocus,	0},
	{"cl_windowactive",		PF_cl_windowactive,		0},	//FTESurf P1712
	{"ui_native_status",		PF_ui_native_status,		0},
	{"ui_native_open",		PF_ui_native_open,		0},
	{"ui_native_draw",		PF_ui_native_draw,		0},
	{"ui_native_close",		PF_ui_native_close,		0},
	{"ui_native_input_status",	PF_ui_native_input_status,	0},
	{"ui_native_input",		PF_ui_native_input,		0},
	{"ui_native_poll",		PF_ui_native_poll,		0},
	{"ui_native_model_status",	PF_ui_native_model_status,	0},
	{"ui_native_model_limit",	PF_ui_native_model_limit,	0},
	{"ui_native_model_begin",	PF_ui_native_model_begin,	0},
	{"ui_native_model_widget",	PF_ui_native_model_widget,	0},
	{"ui_native_model_commit",	PF_ui_native_model_commit,	0},
	{"ui_native_model_poll",	PF_ui_native_model_poll,		0},
	{"ui_native_plot_status",	PF_ui_native_plot_status,	0},
	{"ui_native_plot_begin",	PF_ui_native_plot_begin,	0},
	{"ui_native_plot_series",	PF_ui_native_plot_series,	0},
	{"ui_native_plot_rows",	PF_ui_native_plot_rows,		0},
	{"ui_native_plot_commit",	PF_ui_native_plot_commit,	0},
	{"ui_native_plot_view",	PF_ui_native_plot_view,		0},
	{"skysegment",			PF_cs_skysegment,		0},	//FTESurf Patch 1886
	{"pvscluster",			PF_cs_pvscluster,		0},	//FTESurf Patch 1907
	{"worldmesh_set",		PF_cs_worldmesh_set,	0},	//FTESurf Patch 2717
	{"worldmesh_draw",		PF_cs_worldmesh_draw,	0},
	{"worldmesh_stats",		PF_cs_worldmesh_stats,	0},
#ifdef AVAIL_GZDEC
	{"file_pack",			PF_file_pack,			0},	//FTESurf Patch 2727
	{"buf_readlines",		PF_buf_readlines,		0},	//FTESurf Patch 2749
	{"buf_matchfile",		PF_buf_matchfile,		0},
	{"buf_digestchain",		PF_buf_digestchain,		0},
	{"buf_tally",			PF_buf_tally,			0},
	{"buf_diffcols",		PF_buf_diffcols,		0},
#endif
	{"lines_width",			PF_cs_lines_width,		0},	//FTESurf Patch 645, pr_csqc_lines.inc
	{"lines_segment",		PF_cs_lines_segment,	0},
	{"lines_strip2d",		PF_cs_lines_strip2d,	0},
	{"lines_arrays",		PF_cs_lines_arrays,		0},
	{"lines_lod",			PF_cs_lines_lod,		0},
	{"lines_draw",			PF_cs_lines_draw,		0},
	{"lines_label",			PF_cs_lines_label,		0},	//FTESurf Patch 836
	{"memnostrings",		PF_memnostrings,		0},	//FTESurf Patch 763

	{"drawstring",				PF_CL_drawcolouredstring,		326},	// #326
	{"stringwidth",				PF_CL_stringwidth,				327},	// #327 EXT_CSQC_'DARKPLACES'
	{"drawsubpic",				PF_CL_drawsubpic,				328},	// #328 EXT_CSQC_'DARKPLACES'
	{"drawrotsubpic",			PF_CL_drawrotsubpic,			0},
	{"drawroundbox",			PF_CL_drawroundbox,				0},	//FTESurf Patch 2734
#ifdef HAVE_LEGACY
	{"drawrotpic_dp",			PF_CL_drawrotpic_dp,			329},
#endif

//330
	{"getstati",				PF_cs_getstat_int,				330},	// #330 int(float stnum) getstati (EXT_CSQC)
	{"sourcepractice_predictreset", PF_cs_sourcepractice_predictreset, 0},
	{"getstatf",				PF_cs_getstat_float,			331},	// #331 float(float stnum) getstatf (EXT_CSQC)
	{"getstats",				PF_cs_getstat_string,			332},	// #332 string(float firststnum) getstats (EXT_CSQC)
	{"getplayerstat",			PF_cs_getplayerstat,			0},		// #0 __variant(float playernum, float statnum, float stattype) getplayerstat
	{"setmodelindex",			PF_cs_SetModelIndex,			333},	// #333 void(entity e, float mdlindex) setmodelindex (EXT_CSQC)
	{"modelnameforindex",		PF_cs_ModelnameForIndex,		334},	// #334 string(float mdlindex) modelnameforindex (EXT_CSQC)
	{"soundnameforindex",		PF_cs_SoundnameForIndex,		0},

	{"particleeffectnum",		PF_cs_particleeffectnum,		335},	// #335 float(string effectname) particleeffectnum (EXT_CSQC)
	{"trailparticles",			PF_cs_trailparticles,			336},	// #336 void(float effectnum, entity ent, vector start, vector end) trailparticles (EXT_CSQC),
	{"trailparticles_dp",		PF_cs_trailparticles,			336},	// #336 DP sucks
	{"pointparticles",			PF_cs_pointparticles,			337},	// #337 void(float effectnum, vector origin [, vector dir, float count]) pointparticles (EXT_CSQC)

	{"cprint",					PF_cl_cprint,					338},	// #338 void(string s) cprint (EXT_CSQC)
	{"print",					PF_print,						339},	// #339 void(string s) print (EXT_CSQC)
	{"setwatchpoint",			PF_setwatchpoint,				0},

//340
	{"keynumtostring",			PF_cl_keynumtostring,			340},	// #340 string(float keynum) keynumtostring (EXT_CSQC)
	{"stringtokeynum",			PF_cl_stringtokeynum,			341},	// #341 float(string keyname) stringtokeynum (EXT_CSQC)
	{"getkeybind",				PF_cl_getkeybind,				342},	// #342 string(float keynum) getkeybind (EXT_CSQC)

	{"setcursormode",			PF_cl_setcursormode,			343},	// #343 This is originally a DP extension
	{"getcursormode",			PF_cl_getcursormode,			0},		//
	{"setmousepos",				PF_cl_setmousepos,				0},		//
	{"getmousepos",				PF_cl_getmousepos,				344},	// #344 This is a DP extension

	{"clipboard_get",			PF_cs_clipboard_get,			0},		//FTESurf Patch 667: it asks the player first (upstream: "too risky", and left out).
	{"clipboard_set",			PF_cl_clipboard_set,			0},		//it can change it though, no real problem there. just kill the program if its filling it with crap.
	{"acct_sign",				PF_cl_acct_sign,				0},		//FTESurf Patch 625: string(string nonce, float kind)
	{"acct_random",				PF_cl_acct_random,			0},		//FTESurf Patch 625: string(float bytes)
	{"acct_browse",				PF_cl_acct_browse,			0},		//FTESurf Patch 625: float(string opener)
	{"sys_openfolder",			PF_cl_sys_openfolder,		0},		//FTESurf Patch 1797: float(string gamepath)
	{"tasrev_sign",				PF_cl_tasrev_sign,			0},		//FTESurf P1090: string(string sha, string parent, string mapcrc, float from, float to)
	{"textfield_active",	PF_cl_textfield_active,	0},	// P2687: pr_menu.c
	{"latewarp_target",	PF_cs_latewarp_target,	0},	// P2368: -1 without presenter, 0 without auto cap
	{"video_renderer",	PF_cs_video_renderer,	0},
	{"latewarp_set",	PF_cs_latewarp_set,	0},	// P2368: old 0/1 selectors
	{"latewarp_option",	PF_cs_latewarp_set,	0},	// P2375: extended tab (old engines treat every nonzero selector as cap)
	{"movementprofile_switch",	PF_cs_movementprofile_switch,	0},		//FTESurf P1598: float(string mode)
	{"cmdlevel_local",		PF_cs_cmdlevel_local,		0},		//FTESurf P1598: float()

	{"getinputstate",			PF_cs_getinputstate,			345},	// #345 float(float framenum) getinputstate (EXT_CSQC)
	{"setsensitivityscaler",	PF_cs_setsensitivityscaler, 	346},	// #346 void(float sens) setsensitivityscaler (EXT_CSQC)

	{"runstandardplayerphysics",PF_cs_runplayerphysics,			347},	// #347 void() runstandardplayerphysics (EXT_CSQC)

	{"getplayerkeyvalue",		PF_cs_getplayerkeystring,		348},	// #348 string(float playernum, string keyname) getplayerkeyvalue (EXT_CSQC)
	{"getplayerkeyfloat",		PF_cs_getplayerkeyfloat,		0},		// #348 string(float playernum, string keyname) getplayerkeyvalue
	{"getplayerkeyblob",		PF_cs_getplayerkeyblob,			0},		// #0   int(float playernum, string keyname, optional void *outptr, int size) getplayerkeyblob
	{"setlocaluserinfo",		PF_cl_setlocaluserinfo,			0},
	{"getlocaluserinfo",		PF_cl_getlocaluserinfostring,	0},
	{"setlocaluserinfoblob",	PF_cl_setlocaluserinfo,			0},
	{"getlocaluserinfoblob",	PF_cl_getlocaluserinfoblob,		0},

	{"isdemo",					PF_cl_playingdemo,				349},	// #349 float() isdemo (EXT_CSQC)
//350
	{"isserver",				PF_cl_runningserver,			350},	// #350 float() isserver (EXT_CSQC)

	{"SetListener",				PF_cs_setlistener, 				351},	// #351 void(vector origin, vector forward, vector right, vector up) SetListener (EXT_CSQC)
	{"setup_reverb",			PF_cs_setupreverb, 				0},
	{"queueaudio",				PF_cl_queueaudio,				0},
	{"getqueuedaudiotime",		PF_cl_getqueuedaudiotime,		0},
	{"registercommand",			PF_cs_registercommand,			352},	// #352 void(string cmdname) registercommand (EXT_CSQC)
	{"wasfreed",				PF_WasFreed,					353},	// #353 float(entity ent) wasfreed (EXT_CSQC) (should be availabe on server too)

	{"serverkey",				PF_cl_serverkey,				354},	// #354 string(string key) serverkey;
	{"serverkeyfloat",			PF_cl_serverkeyfloat,			0},		// #0 float(string key) serverkeyfloat;
	{"quake_player_chase",		PF_quake_player_chase,			0},
	{"surf_camera_view",		PF_surf_camera_view,			0},
	{"quake_player_physics",	PF_quake_player_physics,		0},
	{"quake_camera_audio",		PF_quake_camera_audio,			0},
	{"serverkeyblob",			PF_cl_serverkeyblob,			0},
	{"getentitytoken",			PF_cs_getentitytoken,			355},	// #355 string() getentitytoken;
	{"findfont",				PF_CL_findfont,					356},
	{"loadfont",				PF_CL_loadfont,					357},
//	{"?",						PF_Fixme,						358},	// #358
	{"sendevent",				PF_cs_sendevent,				359},	// #359	void(string evname, string evargs, ...) (EXT_CSQC_1)

//360
//note that 'ReadEntity' is pretty hard to implement reliably. Modders should use a combination of ReadShort, and findfloat, and remember that it might not be known clientside (pvs culled or other reason)
	{"readbyte",				PF_ReadByte,					360},	// #360 float() readbyte (EXT_CSQC)
	{"readchar",				PF_ReadChar,					361},	// #361 float() readchar (EXT_CSQC)
	{"readshort",				PF_ReadShort,					362},	// #362 float() readshort (EXT_CSQC)
	{"readlong",				PF_ReadLong,					363},	// #363 float() readlong (EXT_CSQC)
	{"readcoord",				PF_ReadCoord,					364},	// #364 float() readcoord (EXT_CSQC)

	{"readangle",				PF_ReadAngle,					365},	// #365 float() readangle (EXT_CSQC)
	{"readstring",				PF_ReadString,					366},	// #366 string() readstring (EXT_CSQC)
	{"readfloat",				PF_ReadFloat,					367},	// #367 float() readfloat (EXT_CSQC)
	{"readdouble",				PF_ReadDouble,					0},		// #367 __double() readdouble (EXT_CSQC)
	{"readint",					PF_ReadInt,						0},		// #0 int() readint
	{"readint64",				PF_ReadInt64,					0},		// #0 __int64() readint64
	{"readuint64",				PF_ReadUInt64,					0},		// #0 __uint64() readuint64
	{"readentitynum",			PF_ReadEntityNum,				368},	// #368 float() readentitynum (EXT_CSQC)

//	{"readserverentitystate",	PF_ReadServerEntityState,		369},	// #369 void(float flags, float simtime) readserverentitystate (EXT_CSQC_1)
//	{"readsingleentitystate",	PF_ReadSingleEntityState,		370},
	{"deltalisten",				PF_DeltaListen,					371},		// #371 float(string modelname, float flags) deltalisten  (EXT_CSQC_1)
	{"getdeltacount",			PF_cs_getdeltacount,			0},		//FTESurf Patch 270
	{"netcapture",				PF_cs_netcapture,			0},		// P2108: string(float action)

	{"dynamiclight_spawnstatic",PF_R_DynamicLight_AddStatic,0},
	{"dynamiclight_get",		PF_R_DynamicLight_Get,		372},
	{"dynamiclight_set",		PF_R_DynamicLight_Set,		373},
	{"particleeffectquery",		PF_cs_particleeffectquery,	374},
	{"adddecal",				PF_R_AddDecal,				375},
	{"adddecal_static",			PF_R_AddDecalStatic,		0},		//nettest: persistent lit decals
	{"precache_decal",			PF_R_PrecacheDecal,		0},
	{"removedecal",				PF_R_RemoveDecal,			0},		//nettest
	{"decal_alive",				PF_R_DecalAlive,				0},
	{"keepdecal",				PF_R_KeepDecal,				0},
	{"updatedecal",				PF_R_UpdateDecal,			0},		//nettest
	{"setcustomskin",			PF_cs_setcustomskin,		376},
	{"loadcustomskin",			PF_cs_loadcustomskin,		377},
	{"applycustomskin",			PF_cs_applycustomskin,		378},
	{"releasecustomskin",		PF_cs_releasecustomskin,	379},

	{"memalloc",				PF_memalloc,				384},
	{"memrealloc",				PF_memrealloc,				0},
	{"memfree",					PF_memfree,					385},
	{"memcmp",					PF_memcmp,					0},
	{"memcpy",					PF_memcpy,					386},
	{"memfill8",				PF_memfill8,				387},
	{"memgetval",				PF_memgetval,				388},
	{"memsetval",				PF_memsetval,				389},
	{"memptradd",				PF_memptradd,				390},
	{"memstrsize",				PF_memstrsize,				0},
	{"base64encode",			PF_base64encode,			0},
	{"base64decode",			PF_base64decode,			0},

	{"con_getset",				PF_SubConGetSet,			391},
	{"con_printf",				PF_SubConPrintf,			392},
	{"con_draw",				PF_SubConDraw,				393},
	{"con_input",				PF_SubConInput,				394},

	{"setwindowcaption",		PF_cl_setwindowcaption,		0},

	{"cvars_haveunsaved",		PF_cvars_haveunsaved,		0},
	{"entityprotection",		PF_entityprotection,		0},
//400
	{"copyentity",				PF_copyentity,				400},	// #400 void(entity from, entity to) copyentity (DP_QC_COPYENTITY)
	{"setcolor",				PF_NoCSQC,					401},	// #401 void(entity cl, float colours) setcolors (DP_SV_SETCOLOR) (don't implement)
	{"findchain",				PF_findchain,				402},	// #402 entity(string field, string match) findchain (DP_QC_FINDCHAIN)
	{"findchainfloat",			PF_findchainfloat,			403},	// #403 entity(float fld, float match) findchainfloat (DP_QC_FINDCHAINFLOAT)
	{"effect",					PF_cl_effect,				404},		// #404 void(vector org, string modelname, float startframe, float endframe, float framerate) effect (DP_SV_EFFECT)

	{"te_blood",				PF_cl_te_blooddp,			405},	// #405 void(vector org, vector velocity, float howmany) te_blood (DP_TE_BLOOD)
	{"te_bloodshower",			PF_cl_te_bloodshower,		406},		// #406 void(vector mincorner, vector maxcorner, float explosionspeed, float howmany) te_bloodshower (DP_TE_BLOODSHOWER)
	{"te_explosionrgb",			PF_cl_te_explosionrgb,		407},	// #407 void(vector org, vector color) te_explosionrgb (DP_TE_EXPLOSIONRGB)
	{"te_particlecube",			PF_cl_te_particlecube,		408},		// #408 void(vector mincorner, vector maxcorner, vector vel, float howmany, float color, float gravityflag, float randomveljitter) te_particlecube (DP_TE_PARTICLECUBE)
	{"te_particlerain",			PF_cl_te_particlerain,		409},	// #409 void(vector mincorner, vector maxcorner, vector vel, float howmany, float color) te_particlerain (DP_TE_PARTICLERAIN)

	{"te_particlesnow",			PF_cl_te_particlesnow,		410},		// #410 void(vector mincorner, vector maxcorner, vector vel, float howmany, float color) te_particlesnow (DP_TE_PARTICLESNOW)
	{"te_spark",				PF_cl_te_spark,				411},		// #411 void(vector org, vector vel, float howmany) te_spark (DP_TE_SPARK)
	{"te_gunshotquad",			PF_cl_te_gunshotquad,		412},	// #412 void(vector org) te_gunshotquad (DP_TE_QUADEFFECTS1)
	{"te_spikequad",			PF_cl_te_spikequad,			413},		// #413 void(vector org) te_spikequad (DP_TE_QUADEFFECTS1)
	{"te_superspikequad",		PF_cl_te_superspikequad,	414},	// #414 void(vector org) te_superspikequad (DP_TE_QUADEFFECTS1)

	{"te_explosionquad",		PF_cl_te_explosionquad,		415},	// #415 void(vector org) te_explosionquad (DP_TE_QUADEFFECTS1)
	{"te_smallflash",			PF_cl_te_smallflash,		416},	// #416 void(vector org) te_smallflash (DP_TE_SMALLFLASH)
	{"te_customflash",			PF_cl_te_customflash,		417},	// #417 void(vector org, float radius, float lifetime, vector color) te_customflash (DP_TE_CUSTOMFLASH)
	{"te_gunshot",				PF_cl_te_gunshot,			418},		// #418 void(vector org) te_gunshot (DP_TE_STANDARDEFFECTBUILTINS)
	{"te_spike",				PF_cl_te_spike,				419},		// #419 void(vector org) te_spike (DP_TE_STANDARDEFFECTBUILTINS)

	{"te_superspike",			PF_cl_te_superspike,420},		// #420 void(vector org) te_superspike (DP_TE_STANDARDEFFECTBUILTINS)
	{"te_explosion",			PF_cl_te_explosion,	421},		// #421 void(vector org) te_explosion (DP_TE_STANDARDEFFECTBUILTINS)
	{"te_tarexplosion",			PF_cl_te_tarexplosion,422},		// #422 void(vector org) te_tarexplosion (DP_TE_STANDARDEFFECTBUILTINS)
	{"te_wizspike",				PF_cl_te_wizspike,	423},		// #423 void(vector org) te_wizspike (DP_TE_STANDARDEFFECTBUILTINS)
	{"te_knightspike",			PF_cl_te_knightspike,424},		// #424 void(vector org) te_knightspike (DP_TE_STANDARDEFFECTBUILTINS)

	{"te_lavasplash",			PF_cl_te_lavasplash,425},		// #425 void(vector org) te_lavasplash  (DP_TE_STANDARDEFFECTBUILTINS)
	{"te_teleport",				PF_cl_te_teleport,	426},		// #426 void(vector org) te_teleport (DP_TE_STANDARDEFFECTBUILTINS)
	{"te_explosion2",			PF_cl_te_explosion2,427},		// #427 void(vector org, float color, float colorlength) te_explosion2 (DP_TE_STANDARDEFFECTBUILTINS)
	{"te_lightning1",			PF_cl_te_lightning1,	428},	// #428 void(entity own, vector start, vector end) te_lightning1 (DP_TE_STANDARDEFFECTBUILTINS)
	{"te_lightning2",			PF_cl_te_lightning2,429},		// #429 void(entity own, vector start, vector end) te_lightning2 (DP_TE_STANDARDEFFECTBUILTINS)

	{"te_lightning3",			PF_cl_te_lightning3,				430},		// #430 void(entity own, vector start, vector end) te_lightning3 (DP_TE_STANDARDEFFECTBUILTINS)
	{"te_beam",					PF_cl_te_beam,						431},		// #431 void(entity own, vector start, vector end) te_beam (DP_TE_STANDARDEFFECTBUILTINS)
	{"vectorvectors",			PF_vectorvectors,					432},		// #432 void(vector dir) vectorvectors (DP_QC_VECTORVECTORS)
	{"te_plasmaburn",			PF_cl_te_plasmaburn,				433},		// #433 void(vector org) te_plasmaburn (DP_TE_PLASMABURN)
	{"getsurfacenumpoints",		PF_getsurfacenumpoints,				434},		// #434 float(entity e, float s) getsurfacenumpoints (DP_QC_GETSURFACE)

	{"getsurfacepoint",			PF_getsurfacepoint,					435},		// #435 vector(entity e, float s, float n) getsurfacepoint (DP_QC_GETSURFACE)
	{"getsurfacenormal",		PF_getsurfacenormal,				436},		// #436 vector(entity e, float s) getsurfacenormal (DP_QC_GETSURFACE)
	{"getsurfacetexture",		PF_getsurfacetexture,				437},			// #437 string(entity e, float s) getsurfacetexture (DP_QC_GETSURFACE)
	{"getworldbrushfacepoint", PF_cs_getworldbrushfacepoint, 0},
	{"getsurfacecontact",		PF_getsurfacecontact,				0},		// P2452: candidate for a two-unit contact; verify with #439
	{"getsurfacenearpoint",		PF_getsurfacenearpoint,				438},		// #438 float(entity e, vector p) getsurfacenearpoint (DP_QC_GETSURFACE)
	{"getsurfaceclippedpoint",	PF_getsurfaceclippedpoint,			439},			// #439 vector(entity e, float s, vector p) getsurfaceclippedpoint (DP_QC_GETSURFACE)

	{"clientcommand",			PF_NoCSQC,			440},		// #440 void(entity e, string s) clientcommand (KRIMZON_SV_PARSECLIENTCOMMAND) (don't implement)
	{"tokenize",				PF_Tokenize,		441},		// #441 float(string s) tokenize (KRIMZON_SV_PARSECLIENTCOMMAND)
	{"argv",					PF_ArgV,			442},		// #442 string(float n) argv (KRIMZON_SV_PARSECLIENTCOMMAND)
	{"argc",					PF_ArgC,			0},			// #0 float() argc pointless, but whatever
	{"setattachment",			PF_setattachment,	443},		// #443 void(entity e, entity tagentity, string tagname) setattachment (DP_GFX_QUAKE3MODELTAGS)
	{"search_begin",			PF_search_begin,	444},		// #444 float	search_begin(string pattern, float caseinsensitive, float quiet) (DP_QC_FS_SEARCH)

	{"search_end",				PF_search_end,			445},	// #445 void	search_end(float handle) (DP_QC_FS_SEARCH)
	{"search_getsize",			PF_search_getsize,	446},		// #446 float	search_getsize(float handle) (DP_QC_FS_SEARCH)
	{"search_getfilename",		PF_search_getfilename,447},		// #447 string	search_getfilename(float handle, float num) (DP_QC_FS_SEARCH)
	{"search_getfilesize",		PF_search_getfilesize,	0},
	{"search_getfilemtime",		PF_search_getfilemtime,	0},
	{"search_getpackagename",	PF_search_getpackagename, 0},
	{"search_fopen",			PF_search_fopen,			0},
	{"cvar_string",				PF_cvar_string,		448},		// #448 string(float n) cvar_string (DP_QC_CVAR_STRING)
	{"findflags",				PF_FindFlags,		449},		// #449 entity(entity start, .entity fld, float match) findflags (DP_QC_FINDFLAGS)

	{"findchainflags",			PF_findchainflags,	450},		// #450 entity(.float fld, float match) findchainflags (DP_QC_FINDCHAINFLAGS)
	{"gettagindex",				PF_gettagindex,		451},		// #451 float(entity ent, string tagname) gettagindex (DP_MD3_TAGSINFO)
	{"gettaginfo",				PF_gettaginfo,		452},		// #452 vector(entity ent, float tagindex) gettaginfo (DP_MD3_TAGSINFO)
	{"dropclient",				PF_NoCSQC,			453},		// #453 void(entity player) dropclient (DP_SV_BOTCLIENT) (don't implement)
	{"spawnclient",				PF_NoCSQC,			454},		// #454	entity() spawnclient (DP_SV_BOTCLIENT) (don't implement)

	{"clienttype",				PF_NoCSQC,			455},		// #455 float(entity client) clienttype (DP_SV_BOTCLIENT) (don't implement)


//	{"WriteUnterminatedString",PF_WriteString2,		456},	//writestring but without the null terminator. makes things a little nicer.

//DP_TE_FLAMEJET
	{"te_flamejet",				PF_cl_te_flamejet,			457},	// #457 void(vector org, vector vel, float howmany) te_flamejet

	//no 458 documented.

//DP_QC_EDICT_NUM
	{"edict_num",				PF_edict_for_num,		459},	// #459 entity(float entnum) edict_num

//DP_QC_STRINGBUFFERS
	{"buf_create",				PF_buf_create,		460},	// #460 float() buf_create
	{"buf_del",					PF_buf_del,				461},	// #461 void(float bufhandle) buf_del
	{"buf_getsize",				PF_buf_getsize,		462},	// #462 float(float bufhandle) buf_getsize
	{"buf_copy",				PF_buf_copy,		463},	// #463 void(float bufhandle_from, float bufhandle_to) buf_copy
	{"buf_sort",				PF_buf_sort,		464},	// #464 void(float bufhandle, float sortpower, float backward) buf_sort
	{"buf_implode",				PF_buf_implode,		465},	// #465 string(float bufhandle, string glue) buf_implode
	{"bufstr_get",				PF_bufstr_get,		466},	// #466 string(float bufhandle, float string_index) bufstr_get
	{"bufstr_set",				PF_bufstr_set,		467},	// #467 void(float bufhandle, float string_index, string str) bufstr_set
	{"bufstr_add",				PF_bufstr_add,		468},	// #468 float(float bufhandle, string str, float order) bufstr_add
	{"bufstr_free",				PF_bufstr_free,			469},	// #469 void(float bufhandle, float string_index) bufstr_free

	//no 470 documented

//DP_QC_ASINACOSATANATAN2TAN
	{"asin",					PF_asin,			471},	// #471 float(float s) asin
	{"acos",					PF_acos,			472},	// #472 float(float c) acos
	{"atan",					PF_atan,			473},	// #473 float(float t) atan
	{"atan2",					PF_atan2,			474},	// #474 float(float c, float s) atan2
	{"tan",						PF_tan,				475},	// #475 float(float a) tan


//DP_QC_STRINGCOLORFUNCTIONS
	{"strlennocol",				PF_strlennocol,		476},	// #476 float(string s) strlennocol
	{"strdecolorize",			PF_strdecolorize,	477},	// #477 string(string s) strdecolorize

//DP_QC_STRFTIME
	{"strftime",				PF_strftime,		478},	// #478 string(float uselocaltime, string format, ...) strftime

//DP_QC_TOKENIZEBYSEPARATOR
	{"tokenizebyseparator",		PF_tokenizebyseparator,	479},	// #479 float(string s, string separator1, ...) tokenizebyseparator

//DP_QC_STRING_CASE_FUNCTIONS
	{"strtolower",				PF_strtolower,		480},	// #476 string(string s) strtolower
	{"strtoupper",				PF_strtoupper,		481},	// #476 string(string s) strlennocol

//DP_QC_CVAR_DEFSTRING
	{"cvar_defstring",			PF_cvar_defstring,	482},	// #482 string(string s) cvar_defstring

//DP_SV_POINTSOUND
	{"pointsound",				PF_cs_pointsound,		483},	// #483 void(vector origin, string sample, float volume, float attenuation) pointsound

//DP_QC_STRREPLACE
	{"strreplace",				PF_strreplace,		484},	// #484 string(string search, string replace, string subject) strreplace
	{"strireplace",				PF_strireplace,		485},	// #485 string(string search, string replace, string subject) strireplace


//DP_QC_GETSURFACEPOINTATTRIBUTE
	{"getsurfacepointattribute",PF_getsurfacepointattribute,	486},	// #486vector(entity e, float s, float n, float a) getsurfacepointattribute

#ifdef HAVE_MEDIA_DECODER
//DP_GECKO_SUPPORT
	{"gecko_create",			PF_cs_media_create,				487},	// #487 float(string name)
	{"gecko_destroy",			PF_cs_media_destroy,			488},	// #488 void(string name)
	{"gecko_navigate",			PF_cs_media_command,			489},	// #489 void(string name, string URI)
	{"gecko_keyevent",			PF_cs_media_keyevent,			490},	// #490 float(string name, float key, float eventtype)
	{"gecko_mousemove",			PF_cs_media_mousemove,			491},	// #491 void(string name, float x, float y)
	{"gecko_resize",			PF_cs_media_resize,				492},	// #492 void(string name, float w, float h)
	{"gecko_get_texture_extent",PF_cs_media_get_texture_extent,	493},	// #493 vector(string name)
	{"gecko_getproperty",		PF_cs_media_getproperty},
	{"cin_open",				PF_cs_media_create},
	{"cin_close",				PF_cs_media_destroy},
	{"cin_setstate",			PF_cs_media_setstate},
	{"cin_getstate",			PF_cs_media_getstate},
	{"cin_restart",				PF_cs_media_restart},
#endif

//DP_QC_CRC16
	{"crc16",					PF_crc16,					494},	// #494 float(float caseinsensitive, string s, ...) crc16

//DP_QC_CVAR_TYPE
	{"cvar_type",				PF_cvar_type,				495},	// #495 float(string name) cvar_type

//DP_QC_ENTITYDATA
	{"numentityfields",			PF_numentityfields,			496},	// #496 float() numentityfields
	{"findentityfield",			PF_findentityfield,			0},
	{"entityfieldref",			PF_entityfieldref,			0},
	{"entityfieldname",			PF_entityfieldname,			497},	// #497 string(float fieldnum) entityfieldname
	{"entityfieldtype",			PF_entityfieldtype,			498},	// #498 float(float fieldnum) entityfieldtype
	{"getentityfieldstring",	PF_getentityfieldstring,	499},	// #499 string(float fieldnum, entity ent) getentityfieldstring
	{"putentityfieldstring",	PF_putentityfieldstring,	500},	// #500 float(float fieldnum, entity ent, string s) putentityfieldstring

//DP_SV_WRITEPICTURE
	{"ReadPicture",				PF_ReadPicture,				501},	// #501 void(float to, string s, float sz) WritePicture

	{"boxparticles",			PF_cs_boxparticles,			502},

//DP_QC_WHICHPACK
	{"whichpack",				PF_whichpack,				503},	// #503 string(string filename) whichpack

//DP_CSQC_QUERYRENDERENTITY
	{"getentity",				PF_getentity,				504},	// #504 __variant(float entnum, fload fieldnum) getentity

//DP_QC_URI_ESCAPE
	{"uri_escape",				PF_uri_escape,				510},	// #510 string(string in) uri_escape
	{"uri_unescape",			PF_uri_unescape,			511},	// #511 string(string in) uri_unescape = #511;

//DP_QC_NUM_FOR_EDICT
	{"num_for_edict",			PF_num_for_edict,			512},	// #512 float(entity ent) num_for_edict

//DP_QC_URI_GET
	{"uri_get",					PF_uri_get,					513},	// #513 float(string uril, float id) uri_get
	{"uri_post",				PF_uri_get,					513},	// #513 float(string uril, float id) uri_post

	{"tokenize_console",		PF_tokenize_console,		514},
	{"argv_start_index",		PF_argv_start_index,		515},
	{"argv_end_index",			PF_argv_end_index,			516},
	{"buf_cvarlist",			PF_buf_cvarlist,			517},
	{"cvar_description",		PF_cvar_description,		518},
	{"cvar_setdescription",		PF_cvar_setdescription,		0},	//FTESurf Patch 2302

	{"gettimef",				PF_gettimef,				519},
	{"gettimed",				PF_gettimed,				0},

	{"keynumtostring_omgwtf",	PF_cl_keynumtostring,		520},
	{"findkeysforcommand",		PF_cl_findkeysforcommand,	521},
	{"findkeysforcommandex",	PF_cl_findkeysforcommandex,	0},

	{"loadfromdata",			PF_loadfromdata,			529},
	{"loadfromfile",			PF_loadfromfile,			530},
	{"setpause",				PF_cl_setpause,				531},
	{"log",						PF_Logarithm,				532},

	{"stopsound",				PF_stopsound,				0},
	{"soundupdate",				PF_soundupdate,				0},
	{"getsoundtime",			PF_getsoundtime,			533},
	{"getchannellevel",			PF_getchannellevel,			0},
	{"snd_getvis",				PF_snd_getvis,				0},	//FTESurf: snd_vis.c
	{"snd_visimage",			PF_snd_visimage,			0},
	{"soundlength",				PF_soundlength,				534},
	{"buf_loadfile",			PF_buf_loadfile,			535},
	{"buf_writefile",			PF_buf_writefile,			536},
	{"bufstr_find",				PF_bufstr_find,				537},
//	{"matchpattern",			PF_Fixme,					538},
//	{"undefined",				PF_Fixme,					539},

#ifdef USERBE
	{"physics_enable",			PF_physics_enable,			540},
	{"physics_addforce",		PF_physics_addforce,		541},
	{"physics_addtorque",		PF_physics_addtorque,		542},
#endif

	{"setmousetarget",			PF_cl_setmousetarget,		603},
	{"getmousetarget",			PF_cl_getmousetarget,		604},

	{"callfunction",			PF_callfunction,			605},
	{"writetofile",				PF_writetofile,				606},
	{"isfunction",				PF_isfunction,				607},
	{"getresolution",			PF_cl_getresolution,		608},
	{"keynumtostring_menu",		PF_cl_keynumtostring,		609},	//while present in dp's menuqc, dp doesn't actually support keynumtostring=609 in csqc. Which is probably a good thing because csqc would have 3 separate versions if it did.

	{"findkeysforcommand_menu",	PF_cl_findkeysforcommand,	610},
	{"gethostcachevalue",		PF_cl_gethostcachevalue,	611},
	{"gethostcachestring",		PF_cl_gethostcachestring,	612},
	{"parseentitydata",			PF_parseentitydata,			613},
	{"generateentitydata",		PF_generateentitydata,		0},
	{"stringtokeynum_menu",		PF_cl_stringtokeynum,		614},

	{"resethostcachemasks",		PF_cl_resethostcachemasks,		615},
	{"sethostcachemaskstring",	PF_cl_sethostcachemaskstring,	616},
	{"sethostcachemasknumber",	PF_cl_sethostcachemasknumber,	617},
	{"resorthostcache",			PF_cl_resorthostcache,			618},
	{"sethostcachesort",		PF_cl_sethostcachesort,			619},
	{"refreshhostcache",		PF_cl_refreshhostcache,			620},
	{"gethostcachenumber",		PF_cl_gethostcachenumber,		621},
	{"gethostcacheindexforkey",	PF_cl_gethostcacheindexforkey,	622},
	{"addwantedhostcachekey",	PF_cl_addwantedhostcachekey,	623},
#ifdef CL_MASTER
	{"getextresponse",			PF_cl_getextresponse,		624},
#endif
	{"netaddress_resolve",		PF_netaddress_resolve,		625},
	{"getgamedirinfo",			PF_cl_getgamedirinfo,		626},
#ifdef PACKAGEMANAGER
	{"getpackagemanagerinfo",	PF_cl_getpackagemanagerinfo,0},
#endif
	{"sprintf",					PF_sprintf,					627},
	{"getsurfacenumtriangles",	PF_getsurfacenumtriangles,	628},
	{"getsurfacetriangle",		PF_getsurfacetriangle,		629},

	{"setkeybind",				PF_cl_setkeybind,			630},
	{"getbindmaps",				PF_cl_GetBindMap,			631},
	{"setbindmaps",				PF_cl_SetBindMap,			632},
//	{NULL,						PF_Fixme,					633},
//	{NULL,						PF_Fixme,					634},
//	{NULL,						PF_Fixme,					635},
//	{NULL,						PF_Fixme,					636},
//	{NULL,						PF_Fixme,					637},
	{"CL_RotateMoves",			PF_cl_RotateMoves,			638},
	{"digest_hex",				PF_digest_hex,				639},
	{"digest_ptr",				PF_digest_ptr,				0},
	{"V_CalcRefdef",			PF_V_CalcRefdef,			640},
//	{NULL,						PF_Fixme,					641},
//	{NULL,						PF_Fixme,					642},
//	{NULL,						PF_Fixme,					643},
//	{NULL,						PF_Fixme,					644},
//	{NULL,						PF_Fixme,					645},
//	{NULL,						PF_Fixme,					646},
//	{NULL,						PF_Fixme,					647},
//	{NULL,						PF_Fixme,					648},
//	{NULL,						PF_Fixme,					649},
	{"fcopy",					PF_fcopy,					650},
	{"frename",					PF_frename,					651},
	{"fwritepathstatus",		PF_fwritepathstatus,			0}, // P1568: uncached own write-path metadata, same sandbox
	{"fremove",					PF_fremove,					652},
	{"fexists",					PF_fexists,					653},
	{"rmtree",					PF_rmtree,					654},

	{"stachievement_unlock",	PF_Fixme,					730},	// EXT_STEAM_REKI
	{"stachievement_query",		PF_Fixme,					731},	// EXT_STEAM_REKI
	{"ststat_setvalue",			PF_Fixme,					732},	// EXT_STEAM_REKI
	{"ststat_increment",		PF_Fixme,					733},	// EXT_STEAM_REKI
	{"ststat_query",			PF_Fixme,					734},	// EXT_STEAM_REKI
	{"stachievement_register",	PF_Fixme,					735},	// EXT_STEAM_REKI
	{"ststat_register",			PF_Fixme,					736},	// EXT_STEAM_REKI
	{"controller_query",		PF_cl_gp_querywithcb,		740},	// EXT_CONTROLLER_REKI
	{"controller_rumble",		PF_cl_gp_rumble,			741},	// EXT_CONTROLLER_REKI
	{"controller_rumbletriggers",PF_cl_gp_rumbletriggers,	742},	// EXT_CONTROLLER_REKI

	{"gp_getlayout",			PF_cl_gp_getbuttontype,		0}, // #0 float(float devid) gp_getbuttontype
	{"gp_rumble",				PF_cl_gp_rumble,			0}, // #0 void(float devid, float amp_low, float amp_high, float duration) gp_rumble
	{"gp_rumbletriggers",		PF_cl_gp_rumbletriggers,	0}, // #0 void(float devid, float left, float right, float duration) gp_rumbletriggers
	{"gp_setledcolor",			PF_cl_gp_setledcolor,		0}, // #0 void(float devid, float red, float green, float blue) gp_setledcolor
	{"gp_settriggerfx",			PF_cl_gp_settriggerfx,		0}, // #0 void(float devid, const void *data, int size) gp_settriggerfx

	{"addwaterripple",			PF_cs_addwaterripple,		0}, // #0 void(vector org, float amplitude, float size, float speed, float lifetime) addwaterripple (nettest)

	{NULL}
};

static int PR_CSQC_NamedBuiltinUnsupported(const char *name)
{
	int i;
	for (i = 0; BuiltinList[i].name; i++)
	{
		if (!strcmp(BuiltinList[i].name, name))
			return (BuiltinList[i].bifunc == PF_Fixme);
	}
	return false;
}
int PR_CSQC_BuiltinValid(char *name, int num)
{
	int i;
	for (i = 0; BuiltinList[i].name; i++)
	{
		if (BuiltinList[i].ebfsnum == num)
		{
			if (!strcmp(BuiltinList[i].name, name))
			{
				if (BuiltinList[i].bifunc == PF_NoCSQC || BuiltinList[i].bifunc == PF_Fixme)
					return false;
				else
					return true;
			}
		}
	}
	return false;
}

static builtin_t csqc_builtin[800];

static int PDECL PR_CSQC_MapNamedBuiltin(pubprogfuncs_t *progfuncs, int headercrc, const char *builtinname)
{
	int i, binum;
	for (i = 0;BuiltinList[i].name;i++)
	{
		if (!strcmp(BuiltinList[i].name, builtinname) && BuiltinList[i].bifunc != PF_Fixme)
		{
			for (binum = sizeof(csqc_builtin)/sizeof(csqc_builtin[0]); --binum; )
			{
				if (csqc_builtin[binum] && csqc_builtin[binum] != PF_Fixme && BuiltinList[i].bifunc)
					continue;
				csqc_builtin[binum] = BuiltinList[i].bifunc;
				return binum;
			}
			Con_Printf("No more builtin slots to allocate for %s\n", builtinname);
			break;
		}
	}
	if (!csqc_nogameaccess)
		Con_DPrintf("Unknown csqc builtin: %s\n", builtinname);
	return 0;
}




static jmp_buf csqc_abort;
static progparms_t csqcprogparms;


//Any menu builtin error or anything like that will come here.
static void VARGS CSQC_Abort (const char *format, ...)	//an error occured.
{
	va_list		argptr;
	char		string[1024];

	va_start (argptr, format);
	vsnprintf (string,sizeof(string)-1, format,argptr);
	va_end (argptr);

	Con_Printf("CSQC_Abort: %s\nShutting down csqc\n", string);

	if (pr_csqc_coreonerror.value)
	{
		size_t size = 1024*1024*8;
		char *buffer = BZ_Malloc(size);
		csqcprogs->save_ents(csqcprogs, buffer, &size, size, 3);
		COM_WriteFile("csqccore.txt", FS_GAMEONLY, buffer, size);
		BZ_Free(buffer);
	}

	Host_EndGame("csqc error");
}

static void PDECL CSQC_EntSpawn (struct edict_s *e, int loading)
{
	struct csqcedict_s *ent = (csqcedict_t*)e;
#ifdef VM_Q1
	if (!ent->xv)
		ent->xv = (csqcextentvars_t *)(ent->v+1);
#endif

	if (1)
	{
//		ent->xv->dimension_see = csqc_world.dimension_default;
//		ent->xv->dimension_seen = csqc_world.dimension_default;
//		ent->xv->dimension_ghost = 0;
		ent->xv->dimension_solid = *csqcg.dimension_default;
		ent->xv->dimension_hit = *csqcg.dimension_default;

#ifdef HEXEN2
		ent->xv->drawflags = SCALE_ORIGIN_ORIGIN;
#endif
	}
}

static pbool QDECL CSQC_EntFree (struct edict_s *e)
{
	struct csqcedict_s *ent = (csqcedict_t*)e;
	extern void CSQC_LineWalkStale(unsigned int entnum, qboolean stale);
	CSQC_LineWalkStale(((wedict_t*)ent)->entnum, false);	//FTESurf Patch 1363: freed, so nothing of it is linked
	ent->v->solid = SOLID_NOT;
	ent->v->movetype = 0;
	ent->v->modelindex = 0;
	ent->v->think = 0;
	ent->v->nextthink = 0;
	ent->xv->predraw = 0;
	ent->xv->drawmask = 0;
	ent->xv->renderflags = 0;

	if (ent->skinobject>0)
		Mod_WipeSkin(ent->skinobject, false);
	ent->skinobject = 0;

#ifdef USERBE
	if (csqc_world.rbe)
	{
#ifdef RAGDOLL
		if (ent->rbe.physics || ent->rbe.joint.joint)
			CSQC_RagJoin();	//FTESurf Patch 2281
#endif
		csqc_world.rbe->RemoveFromEntity(&csqc_world, (wedict_t*)ent);
		csqc_world.rbe->RemoveJointFromEntity(&csqc_world, (wedict_t*)ent);
	}
#endif

	return true;
}

static void QDECL CSQC_Event_Touch(world_t *w, wedict_t *s, wedict_t *o, trace_t *trace)
{
	int oself = *csqcg.self;
	int oother = *csqcg.other;

	*csqcg.self = EDICT_TO_PROG(w->progs, (edict_t*)s);
	*csqcg.other = EDICT_TO_PROG(w->progs, (edict_t*)o);
	*csqcg.time = w->physicstime;

	PR_ExecuteProgram (w->progs, s->v->touch);

	*csqcg.self = oself;
	*csqcg.other = oother;
}

static void QDECL CSQC_Event_Think(world_t *w, wedict_t *s)
{
	*csqcg.self = EDICT_TO_PROG(w->progs, (edict_t*)s);
	*csqcg.other = EDICT_TO_PROG(w->progs, (edict_t*)w->edicts);
	*csqcg.time = w->physicstime;

	if (!s->v->think)
		Con_Printf("CSQC entity \"%s\" has nextthink with no think function\n", PR_GetString(w->progs, s->v->classname));
	else
		PR_ExecuteProgram (w->progs, s->v->think);
}

static void QDECL CSQC_Event_Sound (float *origin, wedict_t *wentity, int channel, const char *sample, int volume, float attenuation, float pitchadj, float timeoffset, unsigned int flags)
{
	int i;
	vec3_t originbuf;
	if (!origin)
	{
		if (wentity->v->solid == SOLID_BSP)
		{
			origin = originbuf;
			for (i=0 ; i<3 ; i++)
				origin[i] = wentity->v->origin[i]+0.5*(wentity->v->mins[i]+wentity->v->maxs[i]);
		}
		else
			origin = wentity->v->origin;
	}

	S_StartSound(NUM_FOR_EDICT(csqcprogs, (edict_t*)wentity), channel, S_PrecacheSound(sample), origin, NULL, volume/255.0, attenuation, timeoffset, pitchadj, flags);
}

static qboolean QDECL CSQC_Event_ContentsTransition(world_t *w, wedict_t *ent, int oldwatertype, int newwatertype)
{
	if (ent->xv->contentstransition)
	{
		void *pr_globals = PR_globals(w->progs, PR_CURRENT);
		*csqcg.self = EDICT_TO_PROG(w->progs, ent);
		*csqcg.time = w->physicstime;
		G_FLOAT(OFS_PARM0) = oldwatertype;
		G_FLOAT(OFS_PARM1) = newwatertype;
		PR_ExecuteProgram (w->progs, ent->xv->contentstransition);
		return true;
	}
	return false;	//do legacy behaviour
}

//nettest Patch 101: non-blocking peek — see the Peek_CModel comment in world.h.  Never loads, never
//COM_WorkerPartialSyncs; a still-loading model reads as "not ready yet".
static model_t *QDECL CSQC_World_PeekModelForIndex(world_t *w, int modelindex)
{
	model_t *mod = CSQC_GetModelForIndex(modelindex);
	if (mod && mod->loadstate == MLS_LOADED)
		return mod;
	return NULL;
}
static model_t *QDECL CSQC_World_ModelForIndex(world_t *w, int modelindex)
{
	model_t *mod = CSQC_GetModelForIndex(modelindex);
	if (mod && mod->loadstate != MLS_LOADED)
	{
		if (mod->loadstate == MLS_NOTLOADED)
			Mod_LoadModel(mod, MLV_SILENT);
		if (mod->loadstate == MLS_LOADING)
			COM_WorkerPartialSync(mod, &mod->loadstate, MLS_LOADING);
		if (mod->loadstate != MLS_LOADED)
			mod = NULL;	//gah, it failed!
	}
	return mod;
}
static void QDECL CSQC_World_GetFrameState(world_t *w, wedict_t *win, framestate_t *out)
{
	csqcedict_t *in = (csqcedict_t *)win;
	cs_getframestate(in, in->xv->renderflags, out);
}

static qboolean CSQC_GenerateMaterial(struct shaderparsestate_s *ps, const char *materialname, void (*LoadMaterialString)(struct shaderparsestate_s *ps, const char *script))
{
	COM_AssertMainThread("CSQC_GenerateMaterial");
	if (csqcg.CSQC_GenerateMaterial)
	{
		void *pr_globals = PR_globals(csqcprogs, PR_CURRENT);
		(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(csqcprogs, materialname));
		PR_ExecuteProgram(csqcprogs, csqcg.CSQC_GenerateMaterial);
		if (G_INT(OFS_RETURN))
		{	//we got the script, now pass it to our material system to parse it.
			LoadMaterialString(ps, PR_GetStringOfs(csqcprogs, OFS_RETURN));
			return true;
		}
	}
	return false;
}
static plugmaterialloaderfuncs_t csqcmaterialloader = {"csqc", CSQC_GenerateMaterial};

void CSQC_Shutdown(void)
{
	csqc_quake_mute = false;
	int i;
#if defined(USERBE) && defined(RAGDOLL)
	CSQC_RagJoin();	//FTESurf Patch 2281
#endif
	r2d_coverage = 0;	/*Patch 871: an aborted VM can leave it set inside its target*/
	csqc_realkey = false;	/*Patch 625: no VM inherits a key press*/
	csqc_cmdlevel = -1;
	csqc_pastevm++;	/*Patch 667: nor a question about the clipboard*/
	CL_PasteDrop(CSQC_PasteGive);
	csqc_realkey_signs = csqc_realkey_browses = csqc_realkey_pastes = 0;
	CL_Receipt_VM(false);
	if (csqcprogs)
	{
		if (csqcg.CSQC_Shutdown)
			PR_ExecuteProgram(csqcprogs, csqcg.CSQC_Shutdown);

		Material_RegisterLoader(&csqc_world, NULL);

		key_dest_absolutemouse &= ~kdm_game;
		PR_ReleaseFonts(kdm_game);
		Plug_NativeUI_Release(csqcprogs);
		PR_Common_Shutdown(csqcprogs, false);
		World_Destroy(&csqc_world);
		csqcprogs->Shutdown(csqcprogs);
		csqc_world.progs = csqcprogs = NULL;
		csqc_latewarpack = NULL;	//FTESurf Patch 1938
		csqc_lookheld = NULL;	//FTESurf Patch 2518
		csqc_consolekeytext = 0;
		CL_PortalFieldsReset();	//FTESurf Patch 1905: its field cache points into the freed table
	}
	else
	{
		PR_Route_Shutdown (&csqc_world);
		World_Destroy(&csqc_world);
	}

	CSQC_Lines_Reset();	/*Patch 645: no later VM inherits this one's sample arrays*/
	Cmd_RemoveCommands(CS_ConsoleCommand_f);


	Z_Free(csqcdelta_pack_new.e);
	memset(&csqcdelta_pack_new, 0, sizeof(csqcdelta_pack_new));
	Z_Free(csqcdelta_pack_old.e);
	memset(&csqcdelta_pack_old, 0, sizeof(csqcdelta_pack_old));

	memset(&deltafunction, 0, sizeof(deltafunction));
	memset(csqcdelta_playerents, 0, sizeof(csqcdelta_playerents));

	Z_Free(csqcent);
	csqcent = NULL;
	maxcsqcentities = 0;

	for (i = 0; i < MAX_CSPARTICLESPRE && cl.particle_csname[i]; i++)
	{
		free(cl.particle_csname[i]);
		cl.particle_csname[i] = NULL;
	}

	csqcmapentitydata = NULL;
	csqcmapentitydataloaded = false;
	CSQC_EntText_Free();

	in_sensitivityscale = 1;
	csqc_world.num_edicts = 0;
	memset(&csqc_world, 0, sizeof(csqc_world));
	memset(&csqcg, 0, sizeof(csqcg));

	in_vraim.ival = in_vraim.value;	//csqc mod with explicit vr stuff.

	if (csqc_deprecated_warned>1)
	{
		if (!cl_csqc_nodeprecate.ival)
			Con_Printf("total %u csqc deprecation warnings suppressed\n", csqc_deprecated_warned-1);
		csqc_deprecated_warned = 0;
	}
}

static qboolean CSQC_ValidateMainCSProgs(void *file, size_t filesize, unsigned int checksum, size_t checksize)
{
	if (!file)
		return false;
	if (checksize && filesize != checksize)
		return false;
	if (cls.protocol == CP_NETQUAKE && !(cls.fteprotocolextensions2 & PEXT2_PREDINFO))
	{	//DP uses really lame checksums.
		if (CalcHashInt(&hash_crc16, file, filesize) != checksum)
			return false;
	}
	else
	{	//FTE uses folded-md4. yeah, its broken but at least its still more awkward
		if (LittleLong(CalcHashInt(&hash_md4, file, filesize)) != checksum)
			return false;
	}
	return true;
}
static void *CSQC_FindMainProgs(size_t *sz, const char *name, unsigned int checksum, size_t checksize)
{	//returns a TempFile
	char newname[MAX_QPATH];
	void *file = NULL;

	//the filename we'll cache to
	snprintf(newname, MAX_QPATH, "csprogsvers/%x.dat", checksum);

	//we can use FSLF_IGNOREPURE because we have our own hashes/size checks instead.
	//this should make it slightly easier for server admins
	if (checksum)
	{
		file = COM_LoadTempFile (newname, FSLF_IGNOREPURE, sz);
		if (!CSQC_ValidateMainCSProgs(file, *sz, checksum, checksize))
			file = NULL;
	}

	if (!file)
	{
		const char *progsname = cls.state?InfoBuf_ValueForKey(&cl.serverinfo, "*csprogsname"):"csprogs.dat";
		flocation_t loc={0};
		vfsfile_t *f;
		qboolean found = false;
		if (!found && *progsname)
			found = FS_FLocateFile(progsname, FSLF_IGNOREPURE, &loc);
		if (!found && strcmp(progsname, "csprogs.dat"))
		{
			progsname = "csprogs.dat";
			found = FS_FLocateFile(progsname, FSLF_IGNOREPURE, &loc);
		}
		if (found && (f=FS_OpenReadLocation(progsname, &loc)))
		{
			*sz = VFS_GETLEN(f);
			file = Hunk_TempAlloc (*sz);
			VFS_READ(f, file, *sz);
			VFS_CLOSE(f);

			if (file && !cls.demoplayback)	//allow them to use csprogs.dat if playing a demo, and don't care about the checksum
			{
				if (checksum && !csprogs_promiscuous)
				{
					if (!CSQC_ValidateMainCSProgs(file, *sz, checksum, checksize))
					{	//its not a match... maybe we can get a better one from the pure paths instead...
						file = COM_LoadTempFile (progsname, 0, sz);
						if (!CSQC_ValidateMainCSProgs(file, *sz, checksum, checksize))
							file = NULL;
					}

					//we write the csprogs into our archive if it was loaded from outside of there.
					//this is to ensure that demos will play on the same machine later on...
					//this is unreliable though, and redundant if we're writing the csqc into the demos themselves.
					//also kinda irrelevant with sv_pure.
					//FIXME: don't back up if it was in a package.
#ifndef FTE_TARGET_WEB
					if (file && !sv_state && !FS_WhichPackForLocation(&loc, false)
#if !defined(CLIENTONLY) && defined(MVD_RECORDING)
						&& !sv_demo_write_csqc.ival
#endif
						)
						//back it up
						COM_WriteFile(newname, FS_GAMEONLY, file, *sz);
#endif
				}
			}
		}
	}
	return file;
}
qboolean CSQC_CheckDownload(const char *name, unsigned int checksum, size_t checksize)
{
	size_t sz;
	if (CSQC_FindMainProgs(&sz, name, checksum, checksize))
		return true;
	return false;
}

//when the qclib needs a file, it calls out to this function.
void *PDECL CSQC_PRLoadFile (const char *path, unsigned char *(PDECL *buf_get)(void *ctx, size_t len), void *buf_ctx, size_t *sz, pbool issource)
{
	qbyte *file;

	if (!strcmp(path, csprogs_checkname))
	{
		file = CSQC_FindMainProgs(sz, csprogs_checkname, csprogs_checksum, csprogs_checksize);
		if (file)
			CL_Receipt_VMCode(file, *sz);	/*Patch 625: the code an account proof will name*/
	}
	else
	{
		size_t l = strlen(path);
		file = COM_LoadTempFile (path, 0, sz);
		/*Any other file handed to the VM leaves it with no one name (line
		  numbers are not code).  BESIDE the count at signing, not instead of
		  it: the hash above is taken when the main file is READ, and a main
		  file the loader then refuses leaves slot 0 to a fallback.*/
		if (file && !(l > 4 && !Q_strcasecmp(path + l - 4, ".lno")))
			CL_Receipt_VMCode(NULL, 0);
	}

	if (file)
	{
		qbyte *buffer = buf_get(buf_ctx, *sz);
		memcpy(buffer, file, *sz);
		return buffer;
	}
	return NULL;
}

int QDECL CSQC_PRFileSize (const char *path)
{
	return COM_FileSize(path);
}

qboolean CSQC_Inited(void)
{
	if (csqcprogs)
		return true;
	return false;
}
//FTESurf Patch 800: r_budget_csqc's profiler. pr_enable_profiling keeps it on regardless.
qboolean CSQC_SetProfiling(qboolean on)
{
	if (!csqcprogs || !csqcprogs->SetProfiling)
		return false;
	return csqcprogs->SetProfiling(csqcprogs, on || pr_enable_profiling.ival);
}
void CSQC_PrewarmGC(void)
{	//FTESurf Patch 1451
	if (csqcprogs && csqcprogs->PrewarmGC)
		csqcprogs->PrewarmGC(csqcprogs);
}
void CSQC_EnumProfile(void (*cb)(void *ctx, const char *func, const char *file, double selfus, double totalus), void *ctx)
{
	if (csqcprogs && csqcprogs->EnumProfile)
		csqcprogs->EnumProfile(csqcprogs, cb, ctx, true);
}

qboolean CSQC_UnconnectedOkay(qboolean inprinciple)
{
	if (!pr_csqc_formenus.ival)
		return false;

	if (!inprinciple)
	{
		if (!csqcprogs)
			return false;
	}
	return true;
}
qboolean CSQC_UnconnectedInit(void)
{
	if (!CSQC_UnconnectedOkay(true))
		return false;

	if (csqcprogs)
		return true;
	return CSQC_Init(true, "csprogs.dat", 0, 0);
}
void ASMCALL CSQC_StateOp(pubprogfuncs_t *prinst, float var, func_t func)
{
	world_t *w = prinst->parms->user;
	stdentvars_t *vars = PROG_TO_EDICT(prinst, *w->g.self)->v;
	vars->nextthink = *w->g.time+0.1;
	vars->think = func;
	vars->frame = var;
}
void ASMCALL CSQC_CStateOp(pubprogfuncs_t *progs, float first, float last, func_t currentfunc)
{
	float min, max;
	float step;
	world_t *w = progs->parms->user;
	wedict_t *e = PROG_TO_WEDICT(progs, *w->g.self);
	float frame = e->v->frame;

//	if (progstype == PROG_H2)
//		e->v->nextthink = *w->g.time+0.05;
//	else
		e->v->nextthink = *w->g.time+0.1;
	e->v->think = currentfunc;

	if (csqcg.cycle_wrapped)
		*csqcg.cycle_wrapped = false;

	if (first > last)
	{	//going backwards
		min = last;
		max = first;
		step = -1.0;
	}
	else
	{	//forwards
		min = first;
		max = last;
		step = 1.0;
	}
	if (frame < min || frame > max)
		frame = first;	//started out of range, must have been a different animation
	else
	{
		frame += step;
		if (frame < min || frame > max)
		{	//became out of range, must have wrapped
			if (csqcg.cycle_wrapped)
				*csqcg.cycle_wrapped = true;
			frame = first;
		}
	}
	e->v->frame = frame;
}
static void ASMCALL CSQC_CWStateOp (pubprogfuncs_t *prinst, float first, float last, func_t currentfunc)
{
	float min, max;
	float step;
	world_t *w = prinst->parms->user;
	wedict_t *e = PROG_TO_WEDICT(prinst, *w->g.self);
	float frame = e->v->weaponframe;

//	if (progstype == PROG_H2)
//		e->v->nextthink = *w->g.time+0.05;
//	else
		e->v->nextthink = *w->g.time+0.1;
	e->v->think = currentfunc;

	if (csqcg.cycle_wrapped)
		*csqcg.cycle_wrapped = false;

	if (first > last)
	{	//going backwards
		min = last;
		max = first;
		step = -1.0;
	}
	else
	{	//forwards
		min = first;
		max = last;
		step = 1.0;
	}
	if (frame < min || frame > max)
		frame = first;	//started out of range, must have been a different animation
	else
	{
		frame += step;
		if (frame < min || frame > max)
		{	//became out of range, must have wrapped
			if (csqcg.cycle_wrapped)
				*csqcg.cycle_wrapped = true;
			frame = first;
		}
	}
	e->v->weaponframe = frame;
}
void ASMCALL CSQC_ThinkTimeOp(pubprogfuncs_t *progs, edict_t *ed, float var)
{
	world_t *w = progs->parms->user;
	stdentvars_t *vars = ed->v;
	vars->nextthink = *w->g.time+var;
}

pbool PDECL CSQC_CheckHeaderCrc(pubprogfuncs_t *progs, progsnum_t num, int crc, const char *filename)
{
	if (!num)
	{
		switch(crc)
		{
		case PROGHEADER_CRC_CSQC:
			break;	//fte's full csqc stuff
		case PROGHEADER_CRC_QW:
		case PROGHEADER_CRC_NQ:
		case PROGHEADER_CRC_PREREL:
		case PROGHEADER_CRC_TENEBRAE:
		case PROGHEADER_CRC_H2:
		case PROGHEADER_CRC_H2MP:
		case PROGHEADER_CRC_H2DEMO:
			break;	//simple csqc. but only if it has the right entry points.
#ifndef csqc_isdarkplaces
		case PROGHEADER_CRC_CSQC_DP:
			csqc_isdarkplaces = true;
			Con_DPrintf(CON_WARNING "Running darkplaces csprogs.dat version\n");
			break;
		case 23147:
			csqc_isdarkplaces = true;
			Con_DPrintf(CON_WARNING "Running ^aINVALID^a csprogs.dat version\n");
			break;
#endif
		default:
			Con_Printf(CON_WARNING "Running unknown csprogs.dat version\n");
			break;
		}
	}
	return true;
}

/*
=================================================================
ftesurf (P282): why CSQC did not start
=================================================================
CSQC_Init has SIX ways to fail and, before this, five of them were reachable
without printing anything a player would ever see.  The worst is not even an
error path: when the server advertises no *csprogs at all, csqc_nogameaccess is
set below and the load block at :8329 is SKIPPED ENTIRELY -- the client's own
csprogs.dat is never even attempted, progs.dat is tried and missing, and the
function returns false having printed exactly nothing, at any developer level.

For FTESurf that is not a cosmetic gap.  The entire HUD is CSQC (HUD_Draw is
called only from CSQC_UpdateView, cl_main.qc:871) and cl_main.qc:768 sets
VF_DRAWENGINESBAR 0 -- so with no CSQC the engine falls through to Sbar_Draw and
the player gets Quake's 1996 health-and-armour bar. That is a bug report we
received, twice, and it cost a full investigation to answer a question the
engine could have answered in one line.

WHY THE REASON IS RECORDED HERE AND PRINTED AT THE CALL SITE.  CSQC_Init is also
called for demo playback, for csaddon/editor mode, and on a listen server, where
"no csprogs" is perfectly legitimate; an unconditional print here would be noise
in three places to fix one.  cl_parse.c's CSQC stage is exactly "we are joining
a server and there is no client game", which for this game is never fine.  So
the reason is latched and the consequence is announced.
*/
static char csqc_failreason[256];
static void CSQC_SetFailReason(const char *fmt, ...)
{
	va_list argptr;
	va_start(argptr, fmt);
	Q_vsnprintfz(csqc_failreason, sizeof(csqc_failreason), fmt, argptr);
	va_end(argptr);
}
const char *CSQC_FailReason(void)
{
	return *csqc_failreason ? csqc_failreason : "no reason recorded";
}

double  csqctime;
qboolean CSQC_Init (qboolean anycsqc, const char *csprogsname, unsigned int checksum, size_t progssize)
{
	int i;
	string_t *str;
	csqcedict_t *worldent;
	char *cheats;
	qboolean csdatenabled = true;
	//ftesurf (P282): a stale reason from a previous connect is worse than none.
	CSQC_SetFailReason("no reason recorded");
	if (!csprogsname)
	{
		csdatenabled = false;
		csprogsname = "csprogs.dat";
	}
	if (!*csprogsname)
		csprogsname = "csprogs.dat";
	if (csprogs_promiscuous != anycsqc || csprogs_checksum != checksum || csprogs_checksize != progssize || strcmp(csprogs_checkname,csprogsname))
		CSQC_Shutdown();
	csprogs_promiscuous = anycsqc;
	csprogs_checksum = checksum;
	csprogs_checksize = progssize;
	Q_strncpyz(csprogs_checkname, csprogsname, sizeof(csprogs_checkname));

	csqc_mayread = false;

	csqc_singlecheats = cls.demoplayback;
#ifdef HAVE_SERVER
	if (sv.state == ss_active)
	{
		cheats = InfoBuf_ValueForKey(&svs.info, "*cheats");
		if (!*cheats && sv.allocated_client_slots == 1)
			cheats = "ON";
	}
	else
#endif
		cheats = InfoBuf_ValueForKey(&cl.serverinfo, "*cheats");
	if (!Q_strcasecmp(cheats, "ON") || atoi(cheats))
		csqc_singlecheats = true;

	//its already running...
	if (csqcprogs)
		return false;

	if (qrenderer == QR_NONE)
	{
		CSQC_SetFailReason("no renderer");	//ftesurf (P282); normal on a dedicated server
		return false;
	}

	if (cl_nocsqc.value)
	{
		CSQC_SetFailReason("disabled by %s", cl_nocsqc.name);	//ftesurf (P282)
		if (checksum || progssize)
			Con_Printf(CON_WARNING"Server is using csqc, but its disabled via %s\n", cl_nocsqc.name);
		return false;
	}

	if (cls.state == ca_disconnected)
	{
		movevars.gravity = 800;
		movevars.entgravity = 1;
		movevars.maxspeed = 320;
		movevars.bunnyspeedcap = 0;//pm_bunnyspeedcap.value;
		movevars.ktjump = false;//pm_ktjump.value;
		movevars.slidefix = true;//(pm_slidefix.value != 0);
		movevars.airstep = true;//(pm_airstep.value != 0);
		movevars.pground = true;
		movevars.stepdown = true;
		movevars.walljump = false;//(pm_walljump.value);
		movevars.slidyslopes = false;//(pm_slidyslopes.value!=0);
		movevars.bunnyfriction = false;
		movevars.autobunny = false;	//pm_autobunny.value!=0
		movevars.watersinkspeed = 60;//*pm_watersinkspeed.string?pm_watersinkspeed.value:60;
		movevars.flyfriction = 4;//*pm_flyfriction.string?pm_flyfriction.value:4;
		movevars.edgefriction = 2;//*pm_edgefriction.string?pm_edgefriction.value:2;
		movevars.stepheight = PM_DEFAULTSTEPHEIGHT;
		movevars.coordtype = COORDTYPE_FLOAT_32;
		movevars.flags = MOVEFLAG_NOGRAVITYONGROUND;
	}

	for (i = 0; i < sizeof(csqc_builtin)/sizeof(csqc_builtin[0]); i++)
		csqc_builtin[i] = PF_Fixme;
	for (i = 0; BuiltinList[i].bifunc; i++)
	{
		if (BuiltinList[i].ebfsnum)
			csqc_builtin[BuiltinList[i].ebfsnum] = BuiltinList[i].bifunc;
	}

	csqc_deprecated_warned = !!cl_csqc_nodeprecate.ival;
	memset(cl.model_csqcname, 0, sizeof(cl.model_csqcname));
	memset(cl.model_csqcprecache, 0, sizeof(cl.model_csqcprecache));

	csqcprogparms.progsversion = PROGSTRUCT_VERSION;
	csqcprogparms.ReadFile = CSQC_PRLoadFile;
	csqcprogparms.FileSize = CSQC_PRFileSize;//int (*FileSize) (char *fname);	//-1 if file does not exist
	csqcprogparms.WriteFile = QC_WriteFile;//bool (*WriteFile) (char *name, void *data, int len);
	csqcprogparms.Printf = PR_Printf;//Con_Printf;//void (*printf) (char *, ...);
	csqcprogparms.DPrintf = PR_DPrintf;//Con_Printf;//void (*printf) (char *, ...);
	csqcprogparms.Sys_Error = Sys_Error;
	csqcprogparms.Abort = CSQC_Abort;
	csqcprogparms.CheckHeaderCrc = CSQC_CheckHeaderCrc;
	csqcprogparms.edictsize = sizeof(csqcedict_t);

	csqcprogparms.entspawn = CSQC_EntSpawn;//void (*entspawn) (struct edict_s *ent);	//ent has been spawned, but may not have all the extra variables (that may need to be set) set
	csqcprogparms.entcanfree = CSQC_EntFree;//bool (*entcanfree) (struct edict_s *ent);	//return true to stop ent from being freed
	csqcprogparms.stateop = CSQC_StateOp;//StateOp;//void (*stateop) (float var, func_t func);
	csqcprogparms.cstateop = CSQC_CStateOp;//CStateOp;
	csqcprogparms.cwstateop = CSQC_CWStateOp;//CWStateOp;
	csqcprogparms.thinktimeop = CSQC_ThinkTimeOp;//ThinkTimeOp;

	csqcprogparms.MapNamedBuiltin = PR_CSQC_MapNamedBuiltin;
	csqcprogparms.loadcompleate = NULL;//void (*loadcompleate) (int edictsize);	//notification to reset any pointers.

	csqcprogparms.memalloc = PR_CB_Malloc;//void *(*memalloc) (int size);	//small string allocation	malloced and freed randomly
	csqcprogparms.memfree = PR_CB_Free;//void (*memfree) (void * mem);


	csqcprogparms.globalbuiltins = csqc_builtin;//builtin_t *globalbuiltins;	//these are available to all progs
	csqcprogparms.numglobalbuiltins = sizeof(csqc_builtin)/sizeof(csqc_builtin[0]);

	csqcprogparms.autocompile = PR_COMPILEIGNORE;//enum {PR_NOCOMPILE, PR_COMPILENEXIST, PR_COMPILECHANGED, PR_COMPILEALWAYS} autocompile;

	csqcprogparms.gametime = &csqctime;
	csqcprogparms.jit = &pr_csqc_jit.ival;
#ifdef MULTITHREAD
	csqcprogparms.usethreadedgc = pr_gc_threaded.ival;
	csqcprogparms.gcwritewatch = pr_gc_writewatch.ival;
#endif

	csqcprogparms.edicts = (struct edict_s **)&csqc_world.edicts;
	csqcprogparms.num_edicts = &csqc_world.num_edicts;

	{
		extern int (*qclib_debugwriteblocked)(void *ppf);
		qclib_debugwriteblocked = CSQC_DebugWriteBlocked;	//FTESurf Patch 1576: every evaluator write path
	}
	csqcprogparms.useeditor = QCEditor;//void (*useeditor) (char *filename, int line, int nump, char **parms);
	csqcprogparms.user = &csqc_world;
	csqc_world.keydestmask = kdm_game;

	csqctime = Sys_DoubleTime();
	if (!csqcprogs)
	{
		int csprogsnum = -1;
		int csaddonnum = -1;
		in_sensitivityscale = 1;
		csqcmapentitydataloaded = true;
		cl.mapstarttime = realtime;
		csqcprogs = InitProgs(&csqcprogparms);
		CL_Receipt_VM(true);	/*Patch 625: whose game code this is*/
		csqc_world.progs = csqcprogs;
		csqc_world.usesolidcorpse = true;
		PR_Configure(csqcprogs, PR_ReadBytesString(pr_csqc_memsize.string), MAX_PROGS, pr_enable_profiling.ival);
		csqc_world.worldmodel = cl.worldmodel;
		csqc_world.Event_Touch = CSQC_Event_Touch;
		csqc_world.Event_Think = CSQC_Event_Think;
		csqc_world.Event_Sound = CSQC_Event_Sound;
		csqc_world.Event_ContentsTransition = CSQC_Event_ContentsTransition;
		csqc_world.Get_CModel = CSQC_World_ModelForIndex;
		csqc_world.Peek_CModel = CSQC_World_PeekModelForIndex;	//nettest Patch 101 (non-blocking; debug viz)
		csqc_world.Get_FrameState = CSQC_World_GetFrameState;
		World_ClearWorld(&csqc_world, false);
		CSQC_InitFields();	//let the qclib know the field order that the engine needs.

		if (setjmp(csqc_abort))
		{
			//ftesurf (P282): a QC error during init longjmps here. Do NOT overwrite
			//a reason that was already set -- PR_LoadProgs' own error is more
			//specific than anything we could say from the landing pad.
			if (!strcmp(csqc_failreason, "no reason recorded"))
				CSQC_SetFailReason("the client game aborted while starting up");
			CSQC_Shutdown();
			return false;
		}

#ifndef csqc_isdarkplaces
		csqc_isdarkplaces = false;
#endif
		if (csdatenabled || csqc_singlecheats || anycsqc)
			csqc_nogameaccess = false;
		else
			csqc_nogameaccess = true;

		if (!csqc_nogameaccess)
		{	//only load csprogs if its expected to be able to work without failing for game access reasons
			csprogsnum = PR_LoadProgs(csqcprogs, csprogs_checkname);
			if (csprogsnum >= 0)
				Con_DPrintf("Loaded csprogs.dat\n");
			else if (csprogs_checksum || csprogs_checksize)
			{
				//ftesurf (P282): the server named a checksum and we could not
				//produce a matching file. Either the download has not happened
				//yet or the cached copy is wrong -- and the QW arm has no
				//self-heal, so a wrong cached copy is permanent for the session.
				//cl_parse.c's self-heal is what turns this from fatal to a retry.
				CSQC_SetFailReason("no csprogs matching the server's checksum %#x "
								   "(%u bytes) -- csprogsvers/%x.dat is missing or wrong",
								   csprogs_checksum, (unsigned)csprogs_checksize,
								   csprogs_checksum);
				Con_Printf(CON_WARNING"Unable to load \"csprogsvers/%x.dat\"\n", csprogs_checksum);
			}
			else
				CSQC_SetFailReason("\"%s\" could not be loaded", csprogs_checkname);
		}
		else
		{
			/*
			  ftesurf (P282): THE SILENT ONE.  csqc_nogameaccess is set because
			  csdatenabled is false, which happens when the caller passed a NULL
			  csprogsname -- which cl_parse.c does when the server's *csprogs
			  serverinfo key is EMPTY.  The block above is skipped entirely, so
			  the client's own perfectly good csprogs.dat is never even opened,
			  and every remaining print on this path is a Con_DPrintf.

			  The server publishes "" whenever it could not read csprogs.dat at
			  SV_SpawnServer time (sv_init.c:1255-1261), and it re-reads on EVERY
			  map load -- so a non-atomic deploy that lands mid-rotation produces
			  exactly this, for one map, and then recovers. "Sometimes, depends
			  on the map" is the shape of the bug this line explains.
			*/
			CSQC_SetFailReason("the server advertised no csprogs (empty *csprogs "
							   "in serverinfo), so the client game was never loaded");
		}
		
		if (csprogsnum >= 0 && !Q_strcasecmp(csprogs_checkname, "csaddon.dat"))
			;	//using csaddon directly... map editor mode?
		else if (csqc_singlecheats || anycsqc)
		{
			csaddonnum = PR_LoadProgs(csqcprogs, "csaddon.dat");
			if (csaddonnum >= 0)
				Con_DPrintf("loaded csaddon.dat...\n");
			else
				Con_DPrintf("unable to find csaddon.dat.\n");
		}
		else
			Con_DPrintf("skipping csaddon.dat due to cheat restrictions\n");

		if (csprogsnum < 0 && csaddonnum < 0)		//simple csqc optionally uses the nq progs, but its explicitly limited
		{
			csqc_nogameaccess = true;
			csprogsnum = PR_LoadProgs(csqcprogs, "progs.dat");
		}

		if (csprogsnum == -1 && csaddonnum == -1)
		{
			CSQC_Shutdown();
			return false;
		}

		if (csqc_nogameaccess && !PR_FindFunction (csqcprogs, "CSQC_DrawHud", PR_ANY) && !PR_FindFunction (csqcprogs, "CSQC_DrawScores", PR_ANY))
		{	//simple csqc module is not csqc. abort now.
			//ftesurf (P282): keep the reason set above -- "the server advertised
			//no csprogs" is the useful half. This branch is only reached BECAUSE
			//of that, and "progs.dat has no CSQC_DrawHud" describes the fallback
			//rather than the cause.
			CSQC_Shutdown();
			Con_DPrintf("progs.dat is not suitable for SimpleCSQC - no CSQC_DrawHud\n");
			return false;
		}
		else if (csqc_nogameaccess)
			Con_DPrintf("Loaded [csqc]progs.dat\n");

		PR_ProgsAdded(csqcprogs, csprogsnum, "csprogs.dat");
		PR_ProgsAdded(csqcprogs, csaddonnum, "csaddon.dat");

		PF_InitTempStrings(csqcprogs);

		csqc_world.physicstime = 0;
		if (!csqc_world.worldmodel)
			csqc_world.worldmodel = Mod_ForName("", MLV_SILENT); 
		csqc_worldchanged = false;

		memset(csqcent, 0, sizeof(*csqcent)*maxcsqcentities);	//clear the server->csqc entity translations.

		if (csqc_isdarkplaces)
			CSQC_FindGlobals(true);
		else
			CSQC_FindGlobals(false);

		for (i = 0; i < csqcprogs->numprogs; i++)
		{
			func_t f = PR_FindFunction (csqcprogs, "init", i);
			if (f)
			{
				void *pr_globals = PR_globals(csqcprogs, PR_CURRENT);
				G_PROG(OFS_PARM0) = i-1;
				PR_ExecuteProgram(csqcprogs, f);
			}
		}

		csqcentsize = PR_InitEnts(csqcprogs, pr_csqc_maxedicts.value);

		if (csqcg.CSQC_GenerateMaterial)
			Material_RegisterLoader(&csqc_world, &csqcmaterialloader);

		//world edict becomes readonly
		worldent = (csqcedict_t *)EDICT_NUM_PB(csqcprogs, 0);
		worldent->ereftype = ER_ENTITY;

		for (i = 0; i < csqcprogs->numprogs; i++)
		{
			func_t f = PR_FindFunction (csqcprogs, "initents", i);
			if (f)
			{
				void *pr_globals = PR_globals(csqcprogs, PR_CURRENT);
				G_PROG(OFS_PARM0) = i-1;
				PR_ExecuteProgram(csqcprogs, f);
			}
		}

		/*DP compat*/
		str = (string_t*)csqcprogs->GetEdictFieldValue(csqcprogs, (edict_t*)worldent, "message", ev_string, NULL);
		if (str)
			*str = PR_NewString(csqcprogs, cl.levelname);

		str = (string_t*)PR_FindGlobal(csqcprogs, "mapname", 0, NULL);
		if (str)
		{
			char *s = InfoBuf_ValueForKey(&cl.serverinfo, "map");
			if (!*s)
				s = cl.model_name[1];
			if (!s || !*s)
				s = "unknown";
			*str = PR_NewString(csqcprogs, s);
		}

		if (csqcg.deathmatch)
			*csqcg.deathmatch = cl.deathmatch;
		if (csqcg.coop)
			*csqcg.coop = !cl.deathmatch && cl.allocated_client_slots > 1;

		if (csqcg.CSQC_Init)
		{
			void *pr_globals = PR_globals(csqcprogs, PR_CURRENT);
			G_FLOAT(OFS_PARM0) = CSQC_API_VERSION;	//api version
			(((string_t *)pr_globals)[OFS_PARM1] = PR_TempString(csqcprogs, FULLENGINENAME));
			G_FLOAT(OFS_PARM2) = version_number();
			PR_ExecuteProgram(csqcprogs, csqcg.CSQC_Init);
		}
/*
		{
			char *watchname = "something";
			void *dbg = PR_FindGlobal(csqcprogs, watchname, 0, NULL);
			if (!csqcprogs->SetWatchPoint(csqcprogs, watchname))
				Con_Printf("Unable to watch %s\n", watchname);
		}
*/
//		csqcprogs->ToggleBreak(csqcprogs, "something", 0, 2);

		Con_DPrintf("Loaded csqc\n");
		csqcmapentitydataloaded = false;

		csqc_world.physicstime = 0.1;

		CSQC_RendererRestarted(true);

		if (cls.state == ca_disconnected)
			CSQC_WorldLoaded();
	}

	return true; //success!
}

void CSQC_RendererRestarted(qboolean initing)
{
	int i;
	if (!csqcprogs)
		return;

	if (initing)
	{
		//called at startup
		if (csqc_worldchanged)
		{
			csqc_worldchanged = false;
			cl.worldmodel = r_worldentity.model = csqc_world.worldmodel;
			if (cl.worldmodel)
				FS_LoadMapPackFile(cl.worldmodel->name, cl.worldmodel->archive);
			Surf_NewMap(csqc_world.worldmodel);
			CL_UpdateWindowTitle();

			World_RBE_Shutdown(&csqc_world);
			World_RBE_Start(&csqc_world);
		}
	}
	else
	{	//FIXME: this might be awkward in the purecsqc case.
		csqc_world.worldmodel = cl.worldmodel;

		for (i = 0; i < MAX_CSMODELS; i++)
		{
			cl.model_csqcprecache[i] = NULL;
		}
		/*FTESurf Patch 2515: the renderer's shutdown wiped the skin registry (R_GAliasFlushSkinCache) and new skins
		  reuse its ids, so an entity's old id would wipe or wear another entity's new skin; setcustomskin makes it again.*/
		for (i = 1; i < *csqcprogs->parms->num_edicts; i++)
		{
			csqcedict_t *e = (csqcedict_t*)EDICT_NUM_PB(csqcprogs, i);
			if (!ED_ISFREE(e))
				e->skinobject = 0;
		}
	}

	//FIXME: registered shaders

	//let the csqc know that its rendertargets got purged
	if (csqcg.CSQC_RendererRestarted)
	{
		void *pr_globals = PR_globals(csqcprogs, PR_CURRENT);
		(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(csqcprogs, rf->description));
		PR_ExecuteProgram(csqcprogs, csqcg.CSQC_RendererRestarted);
	}
	//in case it drew to any render targets.
	if (R2D_Flush)
		R2D_Flush();
	if (*r_refdef.rt_destcolour[0].texname)
	{
		Q_strncpyz(r_refdef.rt_destcolour[0].texname, "", sizeof(r_refdef.rt_destcolour[0].texname));
		BE_RenderToTextureUpdate2d(true);
	}
}

void CSQC_WorldLoaded(void)
{
	csqc_quake_mute = false;
#if defined(USERBE) && defined(RAGDOLL)
	CSQC_RagJoin();	//FTESurf Patch 2281
	csqc_quake_physics = false;
	csqc_quake_remainder = 0;
#endif
	csqcedict_t *worldent;
	int tmp;
	int wmodelindex;

	if (!csqcprogs)
		return;
	if (csqcmapentitydataloaded)
		return;

	if (csqc_isdarkplaces)
		CSQC_FindGlobals(false);

	csqc_world.worldmodel = cl.worldmodel;

	csqcmapentitydataloaded = true;
	csqcmapentitydata = Mod_GetEntitiesString(csqc_world.worldmodel);

	/*FTESurf Patch 335: a predicted angle snap belongs to the map it fired on.
	  Patch 337: and so does every held basevelocity -- a new map must never
	  inherit a cash-out.*/
	for (tmp = 0; tmp < MAX_SPLITS; tmp++)
		CSQC_PredictAngleFlush(tmp);
	CSQC_PredictBaseVelFlush();

	World_RBE_Start(&csqc_world);

	worldent = (csqcedict_t *)EDICT_NUM_PB(csqcprogs, 0);
	worldent->v->solid = SOLID_BSP;
	wmodelindex = CS_FindModel(csqc_world.worldmodel?csqc_world.worldmodel->name:"", &tmp);
	tmp = csqc_worldchanged;
	csqc_setmodel(csqcprogs, worldent, wmodelindex);
	csqc_worldchanged = tmp;

	worldent->readonly = false;	//just in case

	World_ClearWorld(&csqc_world, true);

	if (csqc_isdarkplaces)
	{
		if (csqcg.CSQC_Init)
		{
			void *pr_globals = PR_globals(csqcprogs, PR_CURRENT);
			G_FLOAT(OFS_PARM0) = CSQC_API_VERSION;	//api version
			(((string_t *)pr_globals)[OFS_PARM1] = PR_TempString(csqcprogs, FULLENGINENAME));
			G_FLOAT(OFS_PARM2) = version_number();
			PR_ExecuteProgram(csqcprogs, csqcg.CSQC_Init);
		}
	}

	if (csqcg.CSQC_WorldLoaded)
		PR_ExecuteProgram(csqcprogs, csqcg.CSQC_WorldLoaded);
	csqcmapentitydata = NULL;

	worldent->readonly = true;
}

void CSQC_CoreDump(void)
{
	if (Cmd_IsInsecure())
	{
		Con_Printf("%s is not permitted from untrusted commands\n", Cmd_Argv(0));
		return;
	}
	if (!csqcprogs)
	{
		Con_Printf("Can't core dump, you need to be running the CSQC progs first.");
		return;
	}

	{
		size_t size = 1024*1024*8;
		char *buffer = BZ_Malloc(size);
		csqcprogs->save_ents(csqcprogs, buffer, &size, size, 3);
		COM_WriteFile("csqccore.txt", FS_GAMEONLY, buffer, size);
		BZ_Free(buffer);
	}

}

void PR_CSExtensionList_f(void)
{
	int i;
	int ebi;
	int bi;
	qc_extension_t *extlist;
	qboolean inactive;

	char biissues[8192];
	const builtin_t *pr_builtin = csqc_builtin;
	int num;
	qboolean wrongmodule;
	int j;
	const char *extname;

	extcheck_t extcheck = {&csqc_world, cls.fteprotocolextensions, cls.fteprotocolextensions2};


#define SHOW_ACTIVEEXT 1
#define SHOW_ACTIVEBI 2
#define SHOW_NOTSUPPORTEDEXT 4
#define SHOW_NOTACTIVEEXT 8
#define SHOW_NOTACTIVEBI 16

	int showflags = atoi(Cmd_Argv(1));
	if (!showflags)
		showflags = SHOW_ACTIVEEXT|SHOW_NOTACTIVEEXT;

	//make sure the info is valid
	if (!csqc_builtin[0])
	{
		for (i = 0; i < sizeof(csqc_builtin)/sizeof(csqc_builtin[0]); i++)
			csqc_builtin[i] = PF_Fixme;
		for (i = 0; BuiltinList[i].bifunc; i++)
		{
			if (BuiltinList[i].ebfsnum)
				csqc_builtin[BuiltinList[i].ebfsnum] = BuiltinList[i].bifunc;
		}
	}


	if (showflags & (SHOW_ACTIVEBI|SHOW_NOTACTIVEBI))
	for (i = 0; BuiltinList[i].name; i++)
	{
		if (!BuiltinList[i].ebfsnum)
			continue;	//a reserved builtin.
		if (BuiltinList[i].bifunc == PF_Fixme)
			Con_Printf("^1%s:%i needs to be added\n", BuiltinList[i].name, BuiltinList[i].ebfsnum);
		else if (csqc_builtin[BuiltinList[i].ebfsnum] == BuiltinList[i].bifunc)
		{
			if (showflags & SHOW_ACTIVEBI)
				Con_Printf("%s is active on %i\n", BuiltinList[i].name, BuiltinList[i].ebfsnum);
		}
		else
		{
			if (showflags & SHOW_NOTACTIVEBI)
				Con_Printf("^4%s is NOT active (%i)\n", BuiltinList[i].name, BuiltinList[i].ebfsnum);
		}
	}

	if (showflags & (SHOW_NOTSUPPORTEDEXT|SHOW_NOTACTIVEEXT|SHOW_ACTIVEEXT))
	{
		extlist = QSG_Extensions;

		for (i = 0; i < QSG_Extensions_count; i++)
		{
			*biissues = 0;
			inactive = false;
			if (!extlist[i].name)
				continue;

			for (ebi = 0; ebi < countof(extlist[i].builtinnames) && extlist[i].builtinnames[ebi]; ebi++)
			{
				wrongmodule = false;

				for (bi = 0; BuiltinList[bi].name; bi++)
				{
					if (!strcmp(BuiltinList[bi].name, extlist[i].builtinnames[ebi]))
					{
						if (BuiltinList[bi].bifunc == PF_Fixme)
							wrongmodule=true;
						else
							break;
					}
				}

				if (!BuiltinList[bi].name)
				{
					if (wrongmodule)
						continue;
					Q_strncatz2(biissues, va(CON_ERROR"\t^4#:%s is not known\n", extlist[i].builtinnames[ebi]));
					inactive = true;
					continue;
				}


				num = BuiltinList[bi].ebfsnum;
				if (!num)
					;//builtins with no number are handled at load time. there are no number conflicts so no way for the builtin to be inactive. if there is an error then its not because of the extension itself.
				else if (pr_builtin[num] != BuiltinList[bi].bifunc)
				{
					if (pr_builtin[num] == PF_Fixme)
						Q_strncatz2(biissues, va("\t^4#%i:%s is not implemented\n", num, BuiltinList[bi].name));
					else
					{
						for (j = 0; BuiltinList[j].name; j++)
						{
							if (BuiltinList[j].bifunc == pr_builtin[num])
							{
								Q_strncatz2(biissues, va("\t#%i:%s is currently %s\n", num,BuiltinList[bi].name, BuiltinList[j].name));
								break;
							}
						}
						if (!BuiltinList[j].name)
							Q_strncatz2(biissues, va("\t^4#%i:%s is currently unknown\n", num, BuiltinList[bi].name));
					}
					inactive = true;
				}
			}

			if (extlist[i].description)
				extname = va("^[%s\\tip\\%s^]", extlist[i].name, extlist[i].description);
			else
				extname = extlist[i].name;

			if (extlist[i].extensioncheck && !extlist[i].extensioncheck(&extcheck))
			{
				if (showflags & SHOW_NOTSUPPORTEDEXT)
					Con_Printf(CON_WARNING"protocol %s is blocked\n%s", extname, biissues);
			}
			else if (inactive)
			{
				if (showflags & SHOW_NOTSUPPORTEDEXT)
					Con_Printf(CON_ERROR"%s is inactive\n%s", extname, biissues);
			}
			else
			{
				if (showflags & SHOW_ACTIVEEXT)
				{
					if (!extlist[i].builtinnames[0])
						Con_Printf("%s is supported\n%s", extname, biissues);
					else
						Con_Printf("%s is currently active\n%s", extname, biissues);
				}
			}
		}
	}
}

void CSQC_Breakpoint_f(void)
{
	int wasset;
	int isset;
	char *filename = Cmd_Argv(1);
	int line = atoi(Cmd_Argv(2));

	if (!csqcprogs)
	{
		Con_Printf("CSQC not running\n");
		return;
	}
	if (!CSQC_DebugAllowed())
	{	//FTESurf Patch 1576
		Con_Printf("%s is a cheat command\n", Cmd_Argv(0));
		return;
	}
	wasset = csqcprogs->ToggleBreak(csqcprogs, filename, line, 3);
	isset = csqcprogs->ToggleBreak(csqcprogs, filename, line, 2);

	if (wasset == isset)
		Con_Printf("Breakpoint was not valid\n");
	else if (isset)
		Con_Printf("Breakpoint has been set\n");
	else
		Con_Printf("Breakpoint has been cleared\n");

//	Cvar_Set(Cvar_FindVar("pr_debugger"), "1");
}


static void CSQC_Poke_f(void)
{
	if (!csqc_singlecheats && cls.state)
		Con_Printf("%s is a cheat command\n", Cmd_Argv(0));
	else if (csqcprogs)
		Con_Printf("Result: %s\n", csqcprogs->EvaluateDebugString(csqcprogs, Cmd_Args()));
	else
		Con_Printf("csqc not running\n");
}
void CSQC_WatchPoint_f(void)
{
	char *variable = Cmd_Argv(1);
	if (!*variable)
		variable = NULL;

	if (!csqc_singlecheats)
	{
		Con_Printf("%s is a cheat command\n", Cmd_Argv(0));
		return;	//FTESurf Patch 1576: it used to say so and set the watchpoint anyway
	}
	else if (!csqcprogs)
	{
		Con_Printf("csqc not running\n");
		return;
	}
	if (csqcprogs->SetWatchPoint(csqcprogs, variable, variable))
		Con_Printf("Watchpoint set\n");
	else
		Con_Printf("Watchpoint cleared\n");
}
void PR_CSProfile_f(void)
{
	if (csqcprogs && csqcprogs->DumpProfile)
		if (!csqcprogs->DumpProfile(csqcprogs, !atof(Cmd_Argv(1))))
			Con_Printf("Enabled csqc Profiling.\n");
}

static void CSQC_GameCommand_f(void);
static void CSQC_PredAngDump_f(void);
void CSQC_RegisterCvarsAndThings(void)
{
	Cmd_AddCommand("coredump_csqc", CSQC_CoreDump);
	Cmd_AddCommandD("predangle_dump", CSQC_PredAngDump_f, "Debug: print and clear the cl_predict_angledebug log.");
	Cmd_AddCommandD("skysegment_info", CS_SkySegmentInfo_f, "Debug: show sky test statistics since the last call.");
	Cmd_AddCommand ("extensionlist_csqc", PR_CSExtensionList_f);
	Cmd_AddCommandD("cl_cmd", CSQC_GameCommand_f, "Calls the csqc's GameCommand function");
	Cmd_AddCommand("breakpoint_csqc", CSQC_Breakpoint_f);
	Cmd_AddCommand ("watchpoint_csqc", CSQC_WatchPoint_f);
	Cmd_AddCommandD("poke_csqc", CSQC_Poke_f, "Allows you to inspect/debug ");
	Cmd_AddCommand ("profile_csqc", PR_CSProfile_f);

#ifdef USEAREAGRID
	{
		extern cvar_t csqc_emptygrid;
		extern void CSQC_LineWalk_Register(const char *group);
		Cvar_Register(&csqc_emptygrid, CSQCPROGSGROUP);
		CSQC_LineWalk_Register(CSQCPROGSGROUP);
	}
#endif
	Cvar_Register(&pr_csqc_formenus, CSQCPROGSGROUP);
	Cvar_Register(&pr_csqc_memsize, CSQCPROGSGROUP);
	Cvar_Register(&pr_csqc_jit, CSQCPROGSGROUP);
	Cvar_Register(&pr_csqc_maxedicts, CSQCPROGSGROUP);
	Cvar_Register(&cl_csqcdebug, CSQCPROGSGROUP);
	Cvar_Register(&cl_nocsqc, CSQCPROGSGROUP);
	Cvar_Register(&pr_csqc_coreonerror, CSQCPROGSGROUP);
	Cvar_Register(&cl_csqc_nodeprecate, CSQCPROGSGROUP);
	Cvar_Register(&dpcompat_csqcinputeventtypes, CSQCPROGSGROUP);
}

void CSQC_CvarChanged(cvar_t *var)
{
	if (csqcprogs)
	{
		PR_AutoCvar(csqcprogs, var);
	}
}

qboolean CSQC_UseGamecodeLoadingScreen(void)
{
	return csqcprogs && csqcg.CSQC_UpdateViewLoading;
}

//evil evil function. calling qc from inside the renderer is BAD.
qboolean CSQC_SetupToRenderPortal(int entkeynum, plane_t *exitclip)
{
#ifdef TEXTEDITOR
	if (editormodal)
		return false;
#endif

	if (csqcprogs && entkeynum < 0)
	{
		csqcedict_t *e = (void*)EDICT_NUM_UB(csqcprogs, -entkeynum);
		if (e->xv->camera_transform)
		{
			int oself = *csqcg.self;
			void *pr_globals = PR_globals(csqcprogs, PR_CURRENT);
			qboolean hasclip = csqcg.portal_exitclip_normal && csqcg.portal_exitclip_dist;

			*csqcg.self = EDICT_TO_PROG(csqcprogs, e);
			VectorCopy(r_refdef.vieworg, G_VECTOR(OFS_PARM0));
			VectorAngles(vpn, vup, G_VECTOR(OFS_PARM1), true/*FIXME*/);
			VectorCopy(vpn, csqcg.v_forward);
			VectorCopy(vright, csqcg.v_right);
			VectorCopy(vup, csqcg.v_up);
			VectorCopy(r_refdef.vieworg/*r_refdef.pvsorigin*/, csqcg.trace_endpos);
			// Optional explicit destination clip plane. A zero normal keeps
			// the legacy transformed mesh plane for existing CSQC portals.
			if (hasclip)
			{
				VectorClear(csqcg.portal_exitclip_normal);
				*csqcg.portal_exitclip_dist = 0;
			}

			PR_ExecuteProgram (csqcprogs, e->xv->camera_transform);

			memset(exitclip, 0, sizeof(*exitclip));
			if (hasclip)
			{
				VectorCopy(csqcg.portal_exitclip_normal, exitclip->normal);
				exitclip->dist = *csqcg.portal_exitclip_dist;
			}
			VectorCopy(csqcg.v_forward, vpn);
			VectorCopy(csqcg.v_right, vright);
			VectorCopy(csqcg.v_up, vup);
			VectorCopy(G_VECTOR(OFS_RETURN), r_refdef.vieworg);
			VectorCopy(csqcg.trace_endpos, r_refdef.pvsorigin);

			*csqcg.self = oself;
			return true;
		}
	}
	return false;
}

// The eye can cross before the upright hull's centre (or lag it after a turn).
// Draw from its actual side of the opening until the body catches up.
void CSQC_PortalView(playerview_t *pv)
{
	vec3_t body, a, b, f, r, u, p;
	int i, oself;
	void *pr_globals;
	if (!csqcprogs || pmove.world != &csqc_world || movevars.physicsmode != PHYSMODE_SOURCE || movevars.sourceversion < 4 ||
		pv->spectator || (pv->portalpmtype != PM_NORMAL && pv->portalpmtype != PM_DEAD))
		return;
	VectorAdd(pv->simorg, pv->portalcentre, body);
	for (i = 1; i < pmove.numphysent; i++)
	{
		physent_t *pe = &pmove.physents[i];
		csqcedict_t *e;
		float da, db;
		if (!pe->isportal || pe->portalhalf[0] <= 0)
			continue;
		AngleVectors(pe->angles, f, r, u);
		VectorSubtract(body, pe->origin, a);
		VectorSubtract(r_refdef.vieworg, pe->origin, b);
		da = DotProduct(a, f);
		db = DotProduct(b, f);
		if (da < 0 || db >= 0)
			continue;
		VectorInterpolate(a, da / (da - db), b, p);
		if (fabs(DotProduct(p, r)) > pe->portalhalf[0] || fabs(DotProduct(p, u)) > pe->portalhalf[1])
			continue;
		e = (void*)EDICT_NUM_UB(csqcprogs, pe->info);
		if (!e->xv->camera_transform)
			continue;
		oself = *csqcg.self;
		pr_globals = PR_globals(csqcprogs, PR_CURRENT);
		*csqcg.self = EDICT_TO_PROG(csqcprogs, e);
		VectorCopy(r_refdef.vieworg, G_VECTOR(OFS_PARM0));
		VectorCopy(r_refdef.viewangles, G_VECTOR(OFS_PARM1));
		AngleVectors(r_refdef.viewangles, csqcg.v_forward, csqcg.v_right, csqcg.v_up);
		PR_ExecuteProgram(csqcprogs, e->xv->camera_transform);
		VectorCopy(G_VECTOR(OFS_RETURN), r_refdef.vieworg);
		VectorAngles(csqcg.v_forward, csqcg.v_up, r_refdef.viewangles, false);
		VectorCopy(csqcg.trace_endpos, r_refdef.pvsorigin);
		*csqcg.self = oself;
		return;
	}
}

#if defined(USERBE) && defined(RAGDOLL)
float csqc_ragdoll_fraction = 1;
extern void rag_captureinterpolation(world_t *world);
extern void rag_capturelist(world_t *world);
extern void rag_capturelisted(world_t *world);

//FTESurf Patch 2281: the Quake-physics ragdoll steps run on a worker thread. A frame's batch starts once
//its QC has read the bodies (the first renderscene, else the end of CSQC_DrawView) and is joined before
//anything here touches the world again: the next frame, skel_ragupdate, a doll or entity body freed, the
//world shut down (CSQC_RagJoin's callers). The bodies are drawn one frame later, blended as before: the
//worker captures the poses before its last step (rag_capturelisted).
static struct
{
#ifdef MULTITHREAD
	void *thread, *cond;
	int steps;			//guarded by cond: a handed-over batch, 0 once the worker has run it
	double dt;
	world_t *world;
	double workms;		//guarded by cond
#endif
	qboolean busy;		//a batch was handed over and not yet joined
	qboolean active;	//this frame steps through CSQC_RagKick
	qboolean kick;		//this frame's batch may start
	double kicktime, kicktic;
	float fraction;		//csqc_ragdoll_fraction for the bodies as joined
	double mainms, waitms, tracetime;	//r_ragdoll_async 2
	int tracesteps;
} ragjob = {0};

#ifdef MULTITHREAD
static int CSQC_RagWorker(void *arg)
{
	Sys_LockConditional(ragjob.cond);
	for (;;)
	{
		int i, n;
		double dt, t0;
		world_t *w;
		while (!ragjob.steps)
			Sys_ConditionWait(ragjob.cond);
		n = ragjob.steps;
		dt = ragjob.dt;
		w = ragjob.world;
		Sys_UnlockConditional(ragjob.cond);
		t0 = Sys_DoubleTime();
		for (i = 0; i < n; i++)
		{
			if (i == n - 1)
				rag_capturelisted(w);
			w->rbe->RagStep(w, dt);
		}
		t0 = Sys_DoubleTime() - t0;
		Sys_LockConditional(ragjob.cond);
		ragjob.workms += t0 * 1000;
		ragjob.steps = 0;
		Sys_ConditionBroadcast(ragjob.cond);
	}
	return 0;	//never: one thread for the process, idle on cond
}
#endif

static qboolean CSQC_RagCanAsync(world_t *w)
{
#ifdef MULTITHREAD
	if ((r_ragdoll_async.ival != 1 && r_ragdoll_async.ival != 2) || !w->rbe->RagStepMode || !w->rbe->RagStepPrepare || !w->rbe->RagStep)
		return false;
	if (!w->rbe->RagStepMode(w))
		return false;
	if (!ragjob.cond)
	{
		ragjob.cond = Sys_CreateConditional();
		if (!ragjob.cond)
			return false;
	}
	if (!ragjob.thread)
		ragjob.thread = Sys_CreateThread("ragdoll physics", CSQC_RagWorker, NULL, THREADP_NORMAL, 0);
	return ragjob.thread != NULL;
#else
	return false;
#endif
}

void CSQC_RagJoin(void)
{
#ifdef MULTITHREAD
	if (ragjob.busy)
	{
		double t0 = Sys_DoubleTime();
		Sys_LockConditional(ragjob.cond);
		while (ragjob.steps)
			Sys_ConditionWait(ragjob.cond);
		Sys_UnlockConditional(ragjob.cond);
		ragjob.busy = false;
		ragjob.waitms += (Sys_DoubleTime() - t0) * 1000;
	}
#endif
	if (ragjob.active)
		csqc_ragdoll_fraction = ragjob.fraction;
}

static void CSQC_RagKick(void)
{
	world_t *w = &csqc_world;
	double t0, dt;
	int n = 0, i, mode;
	if (!ragjob.kick)
		return;
	ragjob.kick = false;
	if (!w->rbe || !csqc_quake_physics || !*w->g.physics_mode)
		return;
	t0 = Sys_DoubleTime();
	CSQC_RagJoin();
	csqc_quake_remainder += ragjob.kicktime;
	while (csqc_quake_remainder >= ragjob.kicktic)
	{
		csqc_quake_remainder -= ragjob.kicktic;
		n++;
	}
	if (n)
	{
		dt = ragjob.kicktic * max(0, r_ragdoll_timescale.value);
		mode = w->rbe->RagStepMode ? w->rbe->RagStepMode(w) : 0;
		if (mode == 1)
		{	//Prepare runs the backend's entity pass (map collision, movers) here, once per batch
			rag_doallanimations(w);	//once per batch: no WorldofSurf doll animates its bodies
			rag_capturelist(w);
			w->rbe->RagStepPrepare(w, dt, n, 800);
			//defensive: Prepare empties the queue, and a new entity physics body only sets
			//rbe_hasphysicsents in the next World_Physics_Frame, so that frame falls back instead
			mode = w->rbe->RagStepMode(w);
		}
#ifdef MULTITHREAD
		if (mode == 1)
		{
			Sys_LockConditional(ragjob.cond);
			ragjob.world = w;
			ragjob.dt = dt;
			ragjob.steps = n;
			Sys_ConditionSignal(ragjob.cond);
			Sys_UnlockConditional(ragjob.cond);
			ragjob.busy = true;
		}
		else
#endif
		if (mode == 0)
		{	//entity physics bodies or queued commands: step here, as before
			for (i = 0; i < n; i++)
			{
				rag_doallanimations(w);
				rag_captureinterpolation(w);
				w->rbe->RunFrame(w, dt, 800);
			}
		}
	}
	ragjob.fraction = csqc_quake_remainder / ragjob.kicktic;
	ragjob.mainms += (Sys_DoubleTime() - t0) * 1000;
	ragjob.tracesteps += n;
	ragjob.tracetime += ragjob.kicktime;
	if (r_ragdoll_async.ival >= 2 && ragjob.tracetime >= 1)
	{
		double workms = 0;
#ifdef MULTITHREAD
		Sys_LockConditional(ragjob.cond);
		workms = ragjob.workms;
		ragjob.workms = 0;
		Sys_UnlockConditional(ragjob.cond);
#endif
		Con_Printf("ragdoll physics: %i steps in %.2fs; main thread %.2f ms (waited %.2f), worker %.2f ms\n",
			ragjob.tracesteps, ragjob.tracetime, ragjob.mainms, ragjob.waitms, workms);
		ragjob.tracesteps = 0;
		ragjob.tracetime = ragjob.mainms = ragjob.waitms = 0;
	}
}
#endif

qboolean CSQC_DrawView(void)
{
	int ticlimit = 10;
	float mintic = 0.01;
	float maxtic = 0.1;
	double clframetime = host_frametime;
	RSpeedLocals();

	csqc_resortfrags = true;
	csqctime = Sys_DoubleTime();

	if (!csqcg.CSQC_UpdateView || !csqcprogs)
		return false;

	if (cls.state < ca_active && !CSQC_UnconnectedOkay(false) && !CSQC_UseGamecodeLoadingScreen())
		return false;

	r_secondaryview = 0;

	if (csqcg.frametime)
		*csqcg.frametime = host_frametime;

	csqc_dp_lastwas3d = false;
#if defined(USERBE) && defined(RAGDOLL)
	csqc_ragdoll_fraction = 1;
	ragjob.kick = false;
	if (csqc_quake_physics && csqc_world.rbe && *csqc_world.g.physics_mode)
	{
		// The server snapshot clock can stall (or move back when a packet lands).
		// Local cosmetic rigid bodies advance on the presentation clock instead.
		// Do not re-time StartFrame/EndFrame, QC thinks, or any network pose.
		//FTESurf Patch 2279: r_ragdoll_rate steps per second (was a fixed 100). Drawing blends the
		//last two steps by csqc_ragdoll_fraction, so a lower rate stays smooth at any frame rate.
		float ragtic = 1.0f / bound(20, r_ragdoll_rate.value, 200);
		double dt = cl.paused ? 0 : bound(0, clframetime, 0.09);
		CSQC_RagJoin();
		if (CSQC_RagCanAsync(&csqc_world))
		{	//FTESurf Patch 2281: this frame's steps start in CSQC_RagKick
			if (!ragjob.active)	//from the main-thread path: the same blend, no hitch
				ragjob.fraction = csqc_quake_remainder / ragtic;
			ragjob.active = ragjob.kick = true;
			ragjob.kicktime = dt;
			ragjob.kicktic = ragtic;
			csqc_ragdoll_fraction = ragjob.fraction;
		}
		else
		{
			double t0 = Sys_DoubleTime();
			int n = 0;
			ragjob.active = false;
			csqc_quake_remainder += dt;
			while (csqc_quake_remainder >= ragtic)
			{
				rag_doallanimations(&csqc_world);
				rag_captureinterpolation(&csqc_world);
				csqc_world.rbe->RunFrame(&csqc_world, ragtic * max(0, r_ragdoll_timescale.value), 800);
				csqc_quake_remainder -= ragtic;
				n++;
			}
			csqc_ragdoll_fraction = csqc_quake_remainder / ragtic;
			ragjob.mainms += (Sys_DoubleTime() - t0) * 1000;
			ragjob.tracesteps += n;
			ragjob.tracetime += dt;
			if (r_ragdoll_async.ival >= 2 && ragjob.tracetime >= 1)
			{	//r_ragdoll_async 2 also traces the main-thread path it falls back to
				Con_Printf("ragdoll physics: %i steps in %.2fs; main thread %.2f ms (no worker)\n",
					ragjob.tracesteps, ragjob.tracetime, ragjob.mainms);
				ragjob.tracesteps = 0;
				ragjob.tracetime = ragjob.mainms = ragjob.waitms = 0;
			}
		}
	}
	else
		ragjob.active = false;
#endif

	RSpeedRemark();
	if (*csqc_world.g.physics_mode == 0)
	{
		csqc_world.physicstime = cl.servertime;
		// let the progs know that a new frame has started
		if (csqcg.StartFrame)
		{
			*csqc_world.g.self = EDICT_TO_PROG(csqcprogs, csqc_world.edicts);
			*csqc_world.g.other = EDICT_TO_PROG(csqcprogs, csqc_world.edicts);
			*csqc_world.g.time = csqc_world.physicstime;
			PR_ExecuteProgram (csqcprogs, csqcg.StartFrame);
		}
		PR_RunThreads(&csqc_world);
		if (csqcg.EndFrame)
		{	//consistency. or something.
			*csqc_world.g.self = EDICT_TO_PROG(csqcprogs, csqc_world.edicts);
			*csqc_world.g.other = EDICT_TO_PROG(csqcprogs, csqc_world.edicts);
			*csqc_world.g.time = csqc_world.physicstime;
			PR_ExecuteProgram (csqcprogs, csqcg.EndFrame);
		}
	}
	else if (*csqc_world.g.physics_mode)
	{
#ifdef USERBE
		if (csqc_world.rbe)
			maxtic = mintic;	//physics engines need a fixed tick rate.
#endif
		while(1)
		{
			host_frametime = cl.servertime - csqc_world.physicstime;
			if (host_frametime < mintic)
				break;
			if (!--ticlimit)
			{
#if defined(USERBE) && defined(RAGDOLL)
				if (!csqc_quake_physics && csqc_world.rbe)
					rag_captureinterpolation(&csqc_world);
#endif
				csqc_world.physicstime = cl.servertime;
				break;
			}
			if (host_frametime > maxtic)
				host_frametime = maxtic;

			// let the progs know that a new frame has started
			if (csqcg.StartFrame)
			{
				*csqc_world.g.self = EDICT_TO_PROG(csqcprogs, csqc_world.edicts);
				*csqc_world.g.other = EDICT_TO_PROG(csqcprogs, csqc_world.edicts);
				*csqc_world.g.time = csqc_world.physicstime;
				PR_ExecuteProgram (csqcprogs, csqcg.StartFrame);
			}

#ifdef USERBE
			if (csqc_world.rbe
#ifdef RAGDOLL
				&& !csqc_quake_physics
#endif
			)
			{
				double ragdt;
#ifdef RAGDOLL
				rag_doallanimations(&csqc_world);
				rag_captureinterpolation(&csqc_world);
#endif
				//nettest: scale the ragdoll sim dt for slow-mo/freeze inspection (r_ragdoll_timescale;
				//physicstime below still advances by the full host_frametime so the accumulator stays synced).
				ragdt = host_frametime * r_ragdoll_timescale.value;
				if (ragdt < 0) ragdt = 0;
				csqc_world.rbe->RunFrame(&csqc_world, ragdt, 800);
			}
#endif

			PR_RunThreads(&csqc_world);
			World_Physics_Frame(&csqc_world);
			csqc_world.physicstime += host_frametime;

			//all thinks done. for consistency with the ssqc extension.
			if (csqcg.EndFrame)
			{
				*csqc_world.g.self = EDICT_TO_PROG(csqcprogs, csqc_world.edicts);
				*csqc_world.g.other = EDICT_TO_PROG(csqcprogs, csqc_world.edicts);
				*csqc_world.g.time = csqc_world.physicstime;
				PR_ExecuteProgram (csqcprogs, csqcg.EndFrame);
			}
		}
#if defined(USERBE) && defined(RAGDOLL)
		if (!csqc_quake_physics && csqc_world.rbe && cl.servertime >= csqc_world.physicstime)
			csqc_ragdoll_fraction = bound(0, (cl.servertime - csqc_world.physicstime) / mintic, 1);
#endif
	}
	RSpeedEnd(RSPEED_CSQCPHYSICS);

	RSpeedRemark();

	host_frametime = clframetime;

	if (csqcg.frametime)
		*csqcg.frametime = cl.paused?0:bound(0, cl.time - cl.lasttime, 0.1);
	if (csqcg.clframetime)
		*csqcg.clframetime = host_frametime;

	if (csqcg.numclientseats)
		*csqcg.numclientseats = cl.splitclients;

	if (csqcg.intermission)
		*csqcg.intermission = cl.intermissionmode;
	if (csqcg.intermission_time)
		*csqcg.intermission_time = cl.completed_time;

	//nettest: PREDICTION bucket.  These three sit inside the CSQC Drawing bracket and in no child
	//bucket, so they were part of the ~325us that CSQC Drawing carries above its measured children.
	//Suspected to be dominated by CL_PredictMove tracing against every SOLID_PHYSICS_TRIMESH prop
	//with no broadphase: PM_TransformedHullCheck's convex-hull branch (common/pmovetst.c ~407)
	//calls PM_HullTrace and returns BEFORE the cheap AABB rejects at ~436, and the rotated-model
	//path has no reject at all.  Bracketed to find out whether that is actually where the time is
	//before writing a broadphase for it.
	{
	double t0, t1, t2;
	RSpeedMark();
	t0 = r_speeds_timing ? Sys_DoubleTime() : 0;
	//work out which packet entities are solid
	CL_SetSolidEntities ();
	t1 = r_speeds_timing ? Sys_DoubleTime() : 0;
	CL_TransitionEntities();
	t2 = r_speeds_timing ? Sys_DoubleTime() : 0;
	if (cl.worldmodel)
		CL_PredictMove ();
	if (r_speeds_timing)
	{	//FTESurf Patch 1446: which of the three a slow frame spent its prediction bucket in
		r_spikes_predus[0] += (t1 - t0) * 1e6;
		r_spikes_predus[1] += (t2 - t1) * 1e6;
		r_spikes_predus[2] += (Sys_DoubleTime() - t2) * 1e6;
		r_spikes_physents = max(r_spikes_physents, pmove.numphysent);
	}
	RSpeedEnd(RSPEED_CSQC_PREDICT);
	}

	if (csqcg.cltime)
		*csqcg.cltime = realtime-cl.mapstarttime;
	if (csqcg.time)
		*csqcg.time = cl.servertime;
	if (csqcg.clientcommandframe)
		*csqcg.clientcommandframe = cl.movesequence;
	if (csqcg.servercommandframe)
		*csqcg.servercommandframe = cl.ackedmovesequence;
	if (csqcg.gamespeed)
		*csqcg.gamespeed = cl.gamespeed;
	if (cl.paused)
	{
		if (csqcg.gamespeed)
			*csqcg.gamespeed = 0;
	}
	if (cl.currentpackentities && cl.previouspackentities)
	{
		if (csqcg.servertime)
			*csqcg.servertime = cl.currentpackentities->servertime;
		if (csqcg.serverprevtime)
			*csqcg.serverprevtime = cl.previouspackentities->servertime;
		if (csqcg.serverdeltatime)
			*csqcg.serverdeltatime = cl.currentpackentities->servertime - cl.previouspackentities->servertime;
	}

	//always revert to a usable default.
	CSQC_ChangeLocalPlayer(cl_forceseat.ival?(cl_forceseat.ival - 1) % cl.splitclients:0);
	DropPunchAngle (csqc_playerview);	//FIXME: this seems like the wrong place for this.
	if (cl.worldmodel)
		Surf_LessenStains();

#ifdef HAVE_LEGACY
	if (csqcg.autocvar_vid_conwidth)
		*csqcg.autocvar_vid_conwidth = vid.width;
	if (csqcg.autocvar_vid_conheight)
		*csqcg.autocvar_vid_conheight = vid.height;
#endif

	{
		extern qboolean	scr_drawloading;
		extern int		loading_stage;
		void *pr_globals = PR_globals(csqcprogs, PR_CURRENT);
		if (csqc_isdarkplaces)
		{	//fucked for compatibility.
			G_FLOAT(OFS_PARM0) = vid.pixelwidth;
			G_FLOAT(OFS_PARM1) = vid.pixelheight;
		}
		else
		{
			G_FLOAT(OFS_PARM0) = vid.width;
			G_FLOAT(OFS_PARM1) = vid.height;
		}
		G_FLOAT(OFS_PARM2) = !Key_Dest_Has(kdm_menu|kdm_cwindows) && !r_refdef.eyeoffset[0] && !r_refdef.eyeoffset[1];

		//nettest: QCVIEW bucket.  CSQC Drawing carries ~434us above the sum of its measured
		//children; that is the mod's QC plus this function's engine-side prologue/epilogue, and
		//they want different fixes.  This bracket contains the QC AND every builtin it calls
		//(addentities, renderscene, ...), so:
		//    CSQC Drawing - QCVIEW              = engine-side setup outside the QC call
		//    QCVIEW - (the renderscene children) = QC statement time + builtin overhead
		//Note FTE charges builtin time to the QC function that called it (qclib/pr_comp.h:719-720
		//-- profilechildtime excludes builtins; execloop.h:919-945 -- builtins bypass
		//PR_EnterFunction), which is exactly why profile_csqc could never answer this on its own.
		//MUST be a brace block with RSpeedMark(), NOT a bare RSpeedRemark().  RSpeedRemark only
		//ASSIGNS the existing `rsp` (render.h), and CSQC_DrawView's own RSpeedRemark at the top of
		//this function owns that variable for the whole RSPEED_CSQCREDRAW bracket -- remarking here
		//silently reset the parent's start time, so "CSQC Drawing" measured from this call instead
		//of from the top of the function and came out identical to this child.  RSpeedMark declares
		//a fresh shadowing `rsp` scoped to the block, which is what nesting requires.
		{
		RSpeedMark();
		Plug_NativeUI_Begin(csqcprogs, 2);
		if (csqcg.CSQC_UpdateViewLoading && ((cls.state && cls.state < ca_active) || scr_drawloading || loading_stage))
			PR_ExecuteProgram(csqcprogs, csqcg.CSQC_UpdateViewLoading);
		else
			PR_ExecuteProgram(csqcprogs, csqcg.CSQC_UpdateView);
		Plug_NativeUI_End(csqcprogs);
		RSpeedEnd(RSPEED_CSQC_QCVIEW);
		}
	}

	//FTESurf Patch 871: a view that errored out inside its target must not leave coverage on
	if (r2d_coverage)
	{
		if (R2D_Flush)
			R2D_Flush();
		r2d_coverage = 0;
	}
	if (*r_refdef.rt_destcolour[0].texname)
	{
		if (R2D_Flush)
			R2D_Flush();
		Q_strncpyz(r_refdef.rt_destcolour[0].texname, "", sizeof(r_refdef.rt_destcolour[0].texname));
		BE_RenderToTextureUpdate2d(true);
	}

	RSpeedEnd(RSPEED_CSQCREDRAW);

#if defined(USERBE) && defined(RAGDOLL)
	CSQC_RagKick();	//FTESurf Patch 2281: a view without renderscene
#endif

	return true;
}

qboolean CSQC_DrawHud(playerview_t *pv)
{
	if (csqcg.CSQC_DrawHud && (pv==cl.playerview/* || csqcg.numclientseats*/))
	{
		RSpeedMark();
		void *pr_globals = PR_globals(csqcprogs, PR_CURRENT);

		//set csqc globals
		CSQC_ChangeLocalPlayer(pv-cl.playerview);
		if (csqcg.numclientseats)
			*csqcg.numclientseats = cl.splitclients;
		if (csqcg.time)
			*csqcg.time = cl.time;
		if (csqcg.frametime)
			*csqcg.frametime = host_frametime;
		if (csqcg.cltime)
			*csqcg.cltime = realtime-cl.mapstarttime;

		G_FLOAT(OFS_PARM0+0) = r_refdef.grect.width;
		G_FLOAT(OFS_PARM0+1) = r_refdef.grect.height;
		G_FLOAT(OFS_PARM0+2) = 0;
#ifdef QUAKEHUD
		G_FLOAT(OFS_PARM1) = (pv->sb_showscores?1:0) | (pv->sb_showteamscores?2:0);
#else
		G_FLOAT(OFS_PARM1) = false;	//hmm
#endif
		G_FLOAT(OFS_PARM2+0) = 0;//r_refdef.grect.x;
		G_FLOAT(OFS_PARM2+1) = 0;//r_refdef.grect.y;
		G_FLOAT(OFS_PARM2+2) = 0;//pv-cl.playerview;
		Plug_NativeUI_Begin(csqcprogs, 2);
		PR_ExecuteProgram(csqcprogs, csqcg.CSQC_DrawHud);
		Plug_NativeUI_End(csqcprogs);

		if (*r_refdef.rt_destcolour[0].texname)
		{
			if (R2D_Flush)
				R2D_Flush();
			Q_strncpyz(r_refdef.rt_destcolour[0].texname, "", sizeof(r_refdef.rt_destcolour[0].texname));
			BE_RenderToTextureUpdate2d(true);
		}

		RSpeedEnd(RSPEED_CSQCREDRAW);
		return true;
	}
	return false;
}
qboolean CSQC_DrawScores(playerview_t *pv)
{
	if (csqcg.CSQC_DrawScores && (pv==cl.playerview/* || csqcg.numclientseats*/))
	{
		RSpeedMark();
		void *pr_globals = PR_globals(csqcprogs, PR_CURRENT);

		//set csqc globals (in case CSQC_DrawHud wasn't implemented)
		CSQC_ChangeLocalPlayer(pv-cl.playerview);
		if (csqcg.numclientseats)
			*csqcg.numclientseats = cl.splitclients;
		if (csqcg.time)
			*csqcg.time = cl.time;
		if (csqcg.frametime)
			*csqcg.frametime = host_frametime;
		if (csqcg.cltime)
			*csqcg.cltime = realtime-cl.mapstarttime;

		G_FLOAT(OFS_PARM0+0) = r_refdef.grect.width;
		G_FLOAT(OFS_PARM0+1) = r_refdef.grect.height;
		G_FLOAT(OFS_PARM0+2) = 0;
#ifdef QUAKEHUD
		G_FLOAT(OFS_PARM1) = (pv->sb_showscores?1:0) | (pv->sb_showteamscores?2:0);
#else
		G_FLOAT(OFS_PARM1) = false;	//hmm
#endif
		G_FLOAT(OFS_PARM2+0) = 0;//r_refdef.grect.x;
		G_FLOAT(OFS_PARM2+1) = 0;//r_refdef.grect.y;
		G_FLOAT(OFS_PARM2+2) = 0;//pv-cl.playerview;
		Plug_NativeUI_Begin(csqcprogs, 2);
		PR_ExecuteProgram(csqcprogs, csqcg.CSQC_DrawScores);
		Plug_NativeUI_End(csqcprogs);

		if (*r_refdef.rt_destcolour[0].texname)
		{
			if (R2D_Flush)
				R2D_Flush();
			Q_strncpyz(r_refdef.rt_destcolour[0].texname, "", sizeof(r_refdef.rt_destcolour[0].texname));
			BE_RenderToTextureUpdate2d(true);
		}

		RSpeedEnd(RSPEED_CSQCREDRAW);
		return true;
	}
	return false;
}

/*
  FTESurf Patch 625: ACCOUNT PROOFS, FOR GAME CODE AND NOBODY ELSE.  Until now
  the account link was signed by the console command `rec_sign`, which game
  code reached with localcmd -- and localcmd is text, built in fifty places
  out of pieces a server can supply.  These three are the same signature as
  builtins: nothing a console line says can reach them, and what they sign is
  a statement of its own (cl_receipt.c), which no older engine can produce.

  csqc_realkey is TRUE only while CSQC_InputEvent is running for a key that a
  device pressed (IN_RealKeyDown, in_generic.c).  The kinds that make a link
  are signed only then, and the browser is opened only then.
*/
qboolean IN_RealKeyDown(void);
void IN_RealKeyAbort(void);
qboolean CL_Receipt_AcctSign(const char *nonce, int kind, qboolean keyed, char *out, size_t outlen);
qboolean CL_Receipt_Browse(const char *opener);
qboolean CL_OpenRunFolder(const char *gamepath);
/*
  ONE PRESS BUYS ONE LINK SIGNATURE AND ONE BROWSER, and a held key's repeats
  buy nothing: the review looped both builtins inside one handler call.  The
  flags come down at every way out of the handler, the longjmp included
  (CSQC_RealKeyAbort, from Host_Frame's landing), and a VM starts with none.
*/
static qboolean CSQC_RealKey(void)
{
	return csqc_realkey && IN_RealKeyDown();	/*both, so one stale flag is not enough*/
}
void CSQC_RealKeyAbort(void)
{
	csqc_realkey = false;
	csqc_cmdlevel = -1;	/*P1598: a QC error inside a command*/
	csqc_realkey_signs = csqc_realkey_browses = csqc_realkey_pastes = 0;
	IN_RealKeyAbort();
}

/*string(string nonce, float kind) acct_sign: `<pub> <key> <sig> "<server>"`, or "".*/
static void QCBUILTIN PF_cl_acct_sign (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	char out[512];
	float f = G_FLOAT(OFS_PARM1);
	int kind = (f >= -7 && f <= -2) ? (int)f : 0;	/*a NaN is nobody's kind*/
	qboolean keyed = CSQC_RealKey();

	/*the statement names ONE file of code: a VM holding a second (an addon,
	  addprogs under any name) has no one name.  The VM's own count, not a
	  guess from what the file hook was asked for.*/
	if (prinst->numprogs != 1)
		CL_Receipt_VMCode(NULL, 0);
	if (kind == -7)
		keyed = false;	/*P1712: never keyed, and spends no press*/
	else if (kind != -2)
	{
		/*a link's kind: this press's one signature, or none*/
		if (!keyed || csqc_realkey_signs < 1)
			keyed = false;
		else
			csqc_realkey_signs--;
	}
	if (kind && CL_Receipt_AcctSign(PR_GetStringOfs(prinst, OFS_PARM0), kind, keyed, out, sizeof(out)))
		RETURN_TSTRING(out);
	else
		RETURN_TSTRING("");
}
/*P1090: string(string sha, string parent, string mapcrc, float from, float to) tasrev_sign:
  `<pub> <sig> <code>`, or "".  Spends this press's one signature, as acct_sign's link kinds do.*/
qboolean CL_Receipt_TasRevSign(const char *sha, const char *parent, const char *mapcrc,
							   int from, int to, qboolean keyed, char *out, size_t outlen);
static void QCBUILTIN PF_cl_tasrev_sign (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	char out[320];	/*64 + 128 + 64 hex and two spaces*/
	float a = G_FLOAT(OFS_PARM3), b = G_FLOAT(OFS_PARM4);
	qboolean keyed = CSQC_RealKey() && csqc_realkey_signs >= 1;

	if (keyed)
		csqc_realkey_signs--;
	if (prinst->numprogs != 1)
		CL_Receipt_VMCode(NULL, 0);	/*as acct_sign: a second progs file has no one name*/
	/*a NaN, a fraction or anything past a float's exact integers is no tick*/
	if (!(a >= 1 && a <= 16777215 && a == (int)a) || !(b >= 1 && b <= 16777215 && b == (int)b))
		RETURN_TSTRING("");
	else if (CL_Receipt_TasRevSign(PR_GetStringOfs(prinst, OFS_PARM0), PR_GetStringOfs(prinst, OFS_PARM1),
								   PR_GetStringOfs(prinst, OFS_PARM2), (int)a, (int)b, keyed, out, sizeof(out)))
		RETURN_TSTRING(out);
	else
		RETURN_TSTRING("");
}

// P2675: read-only outside a local console command or an actual mouse press.
static void QCBUILTIN PF_cs_video_renderer(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = R_MenuRenderer(G_FLOAT(OFS_PARM0),
		(CSQC_RealKey() && csqc_realkey_code == K_MOUSE1) || csqc_cmdlevel == RESTRICT_LOCAL);
}

// P2368: like the mode picker below. Never queue arbitrary text or relax CVAR_NOTFROMSERVER.
static void QCBUILTIN PF_cs_latewarp_set(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	float option = G_FLOAT(OFS_PARM0);
	G_FLOAT(OFS_RETURN) = (CSQC_RealKey() || csqc_cmdlevel == RESTRICT_LOCAL) &&
		option >= 0 && option <= 5 && option == (int)option && LateWarp_MenuSet((int)option, G_FLOAT(OFS_PARM1));
}
static void QCBUILTIN PF_cs_latewarp_target(pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = latewarp2_active ? LateWarp2_AutoCap() : -1;
}

/*FTESurf Patch 1598: float(string mode) movementprofile_switch, the hud_gamemode picker's switch.  Text cannot
  reach the console command, so the picker calls this.  It acts for the player only: under a device's key press
  or click (CSQC_RealKey), or inside a console command run at RESTRICT_LOCAL -- the install's own csprogs can be
  driven by server text too (review) -- and only while this process hosts the game (SV_MovementProfileSwitch).
  -> 1 switched (the map reloads), 0 refused (it prints why).*/
static void QCBUILTIN PF_cs_movementprofile_switch (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
#ifdef HAVE_SERVER
	extern const char *SV_MovementProfileSwitch(const char *sel);
	const char *why;
	if (!CSQC_RealKey() && csqc_cmdlevel != RESTRICT_LOCAL)
		why = "only from your own key press, click or console";
	else
		why = SV_MovementProfileSwitch(PR_GetStringOfs(prinst, OFS_PARM0));
	if (why)
		Con_Printf("movementprofile: %s\n", why);
	G_FLOAT(OFS_RETURN) = why ? 0 : 1;
#else
	G_FLOAT(OFS_RETURN) = 0;
#endif
}
/*string(float bytes) acct_random: that many bytes from the system, as hex; "" if it has none.*/
static void QCBUILTIN PF_cl_acct_random (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	qbyte raw[32];
	char hex[sizeof(raw)*2+2];
	float f = G_FLOAT(OFS_PARM0);
	int n = (f >= 1 && f <= sizeof(raw)) ? (int)f : 0;	/*a NaN is no count*/
	if (n < 1 || !Sys_RandomBytes(raw, n))
	{
		RETURN_TSTRING("");
		return;
	}
	Base16_EncodeBlock((const char*)raw, n, (qbyte*)hex, sizeof(hex));
	hex[n*2] = 0;
	RETURN_TSTRING(hex);
}
/*float(string opener) acct_browse: the sign-in page for that opener, in the player's browser.*/
static void QCBUILTIN PF_cl_acct_browse (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = 0;
	if (!CSQC_RealKey() || csqc_realkey_browses < 1)
		return;
	csqc_realkey_browses--;
	G_FLOAT(OFS_RETURN) = CL_Receipt_Browse(PR_GetStringOfs(prinst, OFS_PARM0));
}
/*float(string gamepath) sys_openfolder: a data/runs folder of this game in the file manager (Patch 1797), on a press.*/
static void QCBUILTIN PF_cl_sys_openfolder (pubprogfuncs_t *prinst, struct globalvars_s *pr_globals)
{
	G_FLOAT(OFS_RETURN) = 0;
	if (!CSQC_RealKey() || csqc_realkey_browses < 1)
		return;
	if (prinst->numprogs != 1)
		CL_Receipt_VMCode(NULL, 0);	/*review 2: one file of code, as acct_sign asks*/
	if (CL_OpenRunFolder(PR_GetStringOfs(prinst, OFS_PARM0)))
	{
		csqc_realkey_browses--;
		G_FLOAT(OFS_RETURN) = 1;
	}
}

qboolean CSQC_KeyPress(int key, int unicode, qboolean down, unsigned int devid)
{
	static qbyte csqckeysdown[K_MAX];
	void *pr_globals;
	int ie = down?CSIE_KEYDOWN:CSIE_KEYUP;

	if (!csqcprogs || !csqcg.CSQC_InputEvent || ie >= dpcompat_csqcinputeventtypes.ival)
		return false;
#ifdef TEXTEDITOR
	if (editormodal)
		return false;
#endif

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	G_FLOAT(OFS_PARM0) = ie;
	G_FLOAT(OFS_PARM1) = MP_TranslateFTEtoQCCodes(key);
	G_FLOAT(OFS_PARM2) = unicode;
	G_FLOAT(OFS_PARM3) = devid;

	//small sanity check, so things don't break too much if things get big.
	if ((unsigned)devid >= sizeof(csqckeysdown[0])*8)
		devid = sizeof(csqckeysdown[0])*8-1;
	if (key < 0 || key >= K_MAX)
		key = 0;	//panic. everyone panic.

	if (down)
	{
		qcinput_scan = G_FLOAT(OFS_PARM1);
		qcinput_unicode = G_FLOAT(OFS_PARM2);

		/*Patch 625: a press (in_generic.c says what one is), and its budget*/
		csqc_realkey = IN_RealKeyDown();
		csqc_realkey_signs = csqc_realkey_browses = csqc_realkey_pastes = csqc_realkey ? 1 : 0;
		csqc_realkey_code = key;
		csqckeysdown[key] |= (1u<<devid);
	}
	else
	{
		if (key && !(csqckeysdown[key] & (1u<<devid)))
			return false;	//prevent up events being able to leak 
		csqckeysdown[key] &= ~(1u<<devid);
	}
	if (!down)
		csqc_realkey = false;
	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_InputEvent);
	csqc_realkey = false;
	csqc_realkey_signs = csqc_realkey_browses = csqc_realkey_pastes = 0;
	qcinput_scan = 0;	//and stop replay attacks
	qcinput_unicode = 0;

	return G_FLOAT(OFS_RETURN);
}
qboolean CSQC_MousePosition(float xabs, float yabs, unsigned int devid)
{
	void *pr_globals;

	if (!csqcprogs || !csqcg.CSQC_InputEvent || CSIE_MOUSEABS >= dpcompat_csqcinputeventtypes.ival)
		return false;

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	G_FLOAT(OFS_PARM0) = CSIE_MOUSEABS;
	G_FLOAT(OFS_PARM1) = (xabs * vid.width) / vid.pixelwidth;
	G_FLOAT(OFS_PARM2) = (yabs * vid.height) / vid.pixelheight;
	G_FLOAT(OFS_PARM3) = devid;

	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_InputEvent);

	return G_FLOAT(OFS_RETURN);
}
qboolean CSQC_MouseMove(float xdelta, float ydelta, unsigned int devid)
{
	void *pr_globals;

	if (!csqcprogs || !csqcg.CSQC_InputEvent || CSIE_MOUSEDELTA >= dpcompat_csqcinputeventtypes.ival)
		return false;

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	G_FLOAT(OFS_PARM0) = CSIE_MOUSEDELTA;
	G_FLOAT(OFS_PARM1) = (xdelta * vid.width) / vid.pixelwidth;
	G_FLOAT(OFS_PARM2) = (ydelta * vid.height) / vid.pixelheight;
	G_FLOAT(OFS_PARM3) = devid;

	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_InputEvent);

	return G_FLOAT(OFS_RETURN);
}

qboolean CSQC_JoystickAxis(int axis, float value, unsigned int devid)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_InputEvent || CSIE_JOYAXIS >= dpcompat_csqcinputeventtypes.ival)
		return false;
	pr_globals = PR_globals(csqcprogs, PR_CURRENT);

	G_FLOAT(OFS_PARM0) = CSIE_JOYAXIS;
	G_FLOAT(OFS_PARM1) = axis;
	G_FLOAT(OFS_PARM2) = value;
	G_FLOAT(OFS_PARM3) = devid;
	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_InputEvent);
	return G_FLOAT(OFS_RETURN);
}

qboolean CSQC_Accelerometer(float x, float y, float z)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_InputEvent || CSIE_ACCELEROMETER >= dpcompat_csqcinputeventtypes.ival)
		return false;
	pr_globals = PR_globals(csqcprogs, PR_CURRENT);

	G_FLOAT(OFS_PARM0) = CSIE_ACCELEROMETER;
	G_FLOAT(OFS_PARM1) = x;
	G_FLOAT(OFS_PARM2) = y;
	G_FLOAT(OFS_PARM3) = z;
	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_InputEvent);
	return G_FLOAT(OFS_RETURN);
}
qboolean CSQC_Gyroscope(float x, float y, float z)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_InputEvent || CSIE_GYROSCOPE >= dpcompat_csqcinputeventtypes.ival)
		return false;
	pr_globals = PR_globals(csqcprogs, PR_CURRENT);

	G_FLOAT(OFS_PARM0) = CSIE_GYROSCOPE;
	G_FLOAT(OFS_PARM1) = x;
	G_FLOAT(OFS_PARM2) = y;
	G_FLOAT(OFS_PARM3) = z;
	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_InputEvent);
	return G_FLOAT(OFS_RETURN);
}

qboolean CSQC_ConsoleKeyText(void)
{
	void *pr_globals;
	if (!csqcprogs || !csqc_consolekeytext)
		return false;
	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	PR_ExecuteProgram(csqcprogs, csqc_consolekeytext);
	return G_FLOAT(OFS_RETURN) == 1;
}

qboolean CSQC_WeaponMouse(void)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_WeaponMouse || csqc_nogameaccess || cls.state != ca_active ||
	    cls.demoplayback || cl.splitclients != 1)
		return false;

	CSQC_ChangeLocalPlayer(0);
	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	PR_ExecuteProgram(csqcprogs, csqcg.CSQC_WeaponMouse);
	return G_FLOAT(OFS_RETURN) == 1;
}

qboolean CSQC_ConsoleLink(char *text, char *info)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_ConsoleLink)
		return false;
	if (strstr(info, "\\code\\"))
		return false;	//FTESurf: the engine's own (Cmd_LinkTag, the player footer): csprogs must not learn the code

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	(((string_t *)pr_globals)[OFS_PARM1] = PR_TempString(csqcprogs, info));
	*info = 0;
	(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(csqcprogs, text));
	*info = '\\';
	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_ConsoleLink);
	return G_FLOAT(OFS_RETURN);
}

qboolean CSQC_ConsoleCommand(int seat, const char *cmd)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_ConsoleCommand)
		return false;
#ifdef TEXTEDITOR
	if (editormodal)
		return false;
#endif

	if (seat < 0)
		seat = CL_TargettedSplit(false);
	CSQC_ChangeLocalPlayer(seat);

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(csqcprogs, cmd));

	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_ConsoleCommand);
	return G_FLOAT(OFS_RETURN);
}
/*
FTESurf Patch 341: the client's `say` offered to csprogs before the engine
sends it.  FTESurf's chatbox draws its own typing line and the engine's
kdm_message corner input is exactly what the feature replaced, but `say`
 typed at the console is an engine command (cmd beats alias beats cvar,
 cmd.c:3326) so no QC-side claim could ever reach it.  Name-bound like every
 other csqc globalfunction: an old csprogs without CSQC_ChatSay simply never
 gets asked, and an old engine never asks -- both directions degrade to the
 engine's own prompt.
*/
qboolean CSQC_ChatSay(qboolean team, const char *args)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_ChatSay)
		return false;
#ifdef TEXTEDITOR
	if (editormodal)
		return false;
#endif

	CSQC_ChangeLocalPlayer(CL_TargettedSplit(false));

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(csqcprogs, args));
	((float *)pr_globals)[OFS_PARM1] = team;

	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_ChatSay);
	return G_FLOAT(OFS_RETURN);
}
static void CSQC_GameCommand_f(void)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.GameCommand)
		return;

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(csqcprogs, Cmd_Args()));

	PR_ExecuteProgram (csqcprogs, csqcg.GameCommand);
}

void CSQC_PlayerInfoChanged(int player)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_PlayerInfoChanged)
		return;

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	G_FLOAT(OFS_PARM0) = player;
//	(((string_t *)pr_globals)[OFS_PARM1] = PR_TempString(csqcprogs, keyname));
	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_PlayerInfoChanged);
}
void CSQC_ServerInfoChanged(void)
{
//	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_ServerInfoChanged)
		return;

//	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
//	(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(csqcprogs, keyname));
	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_ServerInfoChanged);
}

qboolean CSQC_ParseTempEntity(void)
{
	int obit;
	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_Parse_TempEntity)
		return false;

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	csqc_mayread = true;
	obit = net_message.currentbit;
	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_Parse_TempEntity);
	csqc_mayread = false;
	if (G_FLOAT(OFS_RETURN))
		return true;
	//failed. reset the read position.
	net_message.currentbit = obit;
	msg_badread = false;
	return false;
}

qboolean CSQC_ParseGamePacket(int seat, qboolean sized)
{
	int parsefnc = csqcg.CSQC_Parse_Event?csqcg.CSQC_Parse_Event:csqcg.CSQC_Parse_TempEntity;

	if (sized)
	{
		int len = (unsigned short)MSG_ReadShort();
		int start = MSG_GetReadCount(), end;

		if (!csqcprogs || !parsefnc)
		{
			MSG_ReadSkip(len);
			return false;
		}

		csqc_mayread = true;
		CSQC_ChangeLocalPlayer(seat);
		PR_ExecuteProgram (csqcprogs, parsefnc);

		end = MSG_GetReadCount();
		if (end != start + len)
		{
			Con_Printf("Gamecode misread a gamecode packet (%i bytes too much)\n", end - (start+len));
			MSG_ReadSkip(start + len - end);	//unread or skip.
		}
	}
	else
	{
		if (!csqcprogs || !parsefnc)
		{
			int next = MSG_ReadByte();
			if (!csqcprogs)
				Host_EndGame("This server requires CSQC support, but \"csprogsvers/%x.dat\" wasn't loaded.\n", csprogs_checksum);
			else
				Host_EndGame("Loaded CSQC module is unable to parse events (lead byte %i).\n", next);
			return false;
		}
		csqc_mayread = true;
		CSQC_ChangeLocalPlayer(seat);
		PR_ExecuteProgram (csqcprogs, parsefnc);
	}
	csqc_mayread = false;
	return true;
}

void CSQC_MapEntityEdited(int modelindex, int idx, const char *newe)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_MapEntityEdited)
		return;

	if (modelindex != 1)
		return;

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	G_INT(OFS_PARM0) = idx;
	(((string_t *)pr_globals)[OFS_PARM1] = PR_TempString(csqcprogs, newe));
	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_MapEntityEdited);
}

/*qboolean CSQC_LoadResource(char *resname, char *restype)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.loadresource)
		return true;

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(csqcprogs, resname));
	(((string_t *)pr_globals)[OFS_PARM1] = PR_TempString(csqcprogs, restype));

	PR_ExecuteProgram (csqcprogs, csqcg.loadresource);

	return !!G_FLOAT(OFS_RETURN);
}*/

qboolean CSQC_Parse_Damage(int seat, float save, float take, vec3_t source)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_Parse_Damage)
		return false;

	CSQC_ChangeLocalPlayer(seat);
	
	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	((float *)pr_globals)[OFS_PARM0] = save;
	((float *)pr_globals)[OFS_PARM1] = take;
	((float *)pr_globals)[OFS_PARM2+0] = source[0];
	((float *)pr_globals)[OFS_PARM2+1] = source[1];
	((float *)pr_globals)[OFS_PARM2+2] = source[2];
	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_Parse_Damage);

	return G_FLOAT(OFS_RETURN);
}

qboolean CSQC_ParsePrint(char *message, int printlevel)
{
	void *pr_globals;
	int bufferpos;
	char *nextline;
	qboolean doflush;
	if (!csqcprogs || !csqcg.CSQC_Parse_Print)
	{
		return false;
	}

	bufferpos = strlen(csqc_printbuffer);

	//fix-up faked bot chat
	if (*message == '\1' && *csqc_printbuffer == '\1')
		message++;

	while(*message)
	{
		nextline = strchr(message, '\n');
		if (nextline)
		{
			nextline+=1;
			doflush = true;
		}
		else
		{
			nextline = message+strlen(message);
			doflush = false;
		}

		if (bufferpos + nextline-message >= sizeof(csqc_printbuffer))
		{
			//if this would overflow the buffer, cap its length and flush the buffer
			//this copes with too many strings and too long strings.
			nextline = message + sizeof(csqc_printbuffer)-1 - bufferpos;
			doflush = true;
		}

		memcpy(csqc_printbuffer+bufferpos, message, nextline-message);
		bufferpos += nextline-message;
		csqc_printbuffer[bufferpos] = '\0';
		message = nextline;

		if (doflush)
		{
			pr_globals = PR_globals(csqcprogs, PR_CURRENT);
			(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(csqcprogs, csqc_printbuffer));
			G_FLOAT(OFS_PARM1) = printlevel;
			PR_ExecuteProgram (csqcprogs, csqcg.CSQC_Parse_Print);

			bufferpos = 0;
			csqc_printbuffer[bufferpos] = 0;
		}
	}
	return true;
}

qboolean CSQC_StuffCmd(int lplayernum, char *cmd, char *cmdend)
{
	void *pr_globals;
	char tmp[2];
	if (!csqcprogs || !csqcg.CSQC_Parse_StuffCmd)
		return false;

	CSQC_ChangeLocalPlayer(lplayernum);

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	tmp[0] = cmdend[0];
	tmp[1] = cmdend[1];
	cmdend[0] = '\n';
	cmdend[1] = 0;
	(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(csqcprogs, cmd));
	cmdend[0] = tmp[0];
	cmdend[1] = tmp[1];

	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_Parse_StuffCmd);
	return true;
}
qboolean CSQC_CenterPrint(int seat, const char *cmd)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_Parse_CenterPrint)
		return false;

	CSQC_ChangeLocalPlayer(seat);

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	(((string_t *)pr_globals)[OFS_PARM0] = PR_TempString(csqcprogs, cmd));

	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_Parse_CenterPrint);
	return G_FLOAT(OFS_RETURN) || csqc_isdarkplaces;
}

qboolean CSQC_Parse_SetAngles(int seat, vec3_t newangles, qboolean wasdelta)
{
	void *pr_globals;
	if (!csqcprogs || !csqcg.CSQC_Parse_SetAngles)
		return false;

	CSQC_ChangeLocalPlayer(seat);

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	((float *)pr_globals)[OFS_PARM0+0] = newangles[0];
	((float *)pr_globals)[OFS_PARM0+1] = newangles[1];
	((float *)pr_globals)[OFS_PARM0+2] = newangles[2];
	((float *)pr_globals)[OFS_PARM1] = wasdelta;

	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_Parse_SetAngles);
	return G_FLOAT(OFS_RETURN);
}

/*
===========================================================================
  FTESurf Patch 335 -- the per-command prediction hook.

  Server QC touches (trigger_teleport, trigger_push, trigger_setspeed and the
  rest of the Source IO graph) run inside SV_RunCmd and reach the client only
  as the snapshot that follows, so every imposed state change costs a round
  trip and arrives as an origin correction the renderer refuses to lerp.  The
  client already replays each unacked usercmd through the same deterministic
  mover; what it could not do is run the TRIGGERS, because nothing called back
  into CSQC at the point in the replay where a server-side touch would have
  fired.

  CSQC_PredictPlayerMove is that callback: once per predicted usercmd,
  immediately after PM_PlayerMove and before the post-move state is written
  back, with the whole pmove result exposed read-write through the predmove_*
  globals.  QC that does not export the entry point pays nothing: every field
  is looked up by name and the wrapper is inert when the function or the
  globals are absent, so an old csprogs.dat on a new engine and a new
  csprogs.dat on an old engine both behave exactly as they did before.

  THREE SEMANTICS THAT HAD TO MATCH THE SERVER RATHER THAN BE INVENTED:

  1. The basevelocity carrier.  predmove_basevel is NOT applied to the command
     that wrote it; it is folded into pmove.basevelocity at the top of the
     NEXT predicted command and zeroed as it is read -- the same one-command
     read-and-clear window engine Patch 240 gives .run_basevelocity on the
     server, so the movement cashes it out on the same command
     on both sides.  Keyed by command sequence, not by call, because
     CL_PredictUsercmd recurses over 50ms splits and the halves of one command
     must consume once, like the server's one SV_RunCmd.

  2. The angle snap.  A predicted trigger_teleport that snaps the view cannot
     simply write pv->viewangles and wait for the server to agree: the server
     computes its svcfte_setangledelta against ITS lastcmd, and a client that
     already rotated would rotate a second time when the delta lands.  So the
     snap is applied as the rotation (snap - the triggering command's angles)
     through the same CSQC_Parse_SetAngles funnel every server-side fixangle
     uses (which keeps the ghost camera logic in cl_ghost.qc in charge of WHO
     gets rotated), and the rotation is remembered in a small ring.  When the
     server's delta arrives, the remembered rotation is subtracted from it
     before application: what is left is exactly the turn the player made
     between the teleport command and the server's lastcmd, which is the part
     the local snap could not have known.  Patch 396: that was NOT exact -- the
     delta's basis is often not the snap's command, and the snap can fire after
     the delta landed; it now matches by value (CSQC_PredictAngleCorrect).

  3. The listen server.  With a local server active the SSQC touch functions
     run in the same process and the hook was skipped outright, as Patch 240's
     precedent.  Patch 862 runs it there too (CSQC_PredictListenGated).
===========================================================================
*/
extern cvar_t cl_predict_qchook;
extern cvar_t cl_predict_angleexact, cl_predict_angledebug;	/*cl_pred.c, Patch 396*/
extern cvar_t cl_predict_listen;	/*cl_pred.c, Patch 862*/
extern cvar_t cl_predict_listenops;	/*cl_pred.c, Patch 1588*/

/*FTESurf Patch 862: the trigger mirror (this hook and its carrier ring) also runs on a
  listen server.  Patch 335 gated it off as Patch 240's double apply, but nothing it
  writes reaches the server: of the shared pmove it writes origin, velocity, onground
  and basevelocity, and SV_RunCmd reloads all four from the edict for every command
  (sv_user.c; basevelocity from run_basevelocity or cleared), while CSQC's state is
  its own VM.  The view snap goes through the same Patch 396 reconciliation as against
  a remote server.  The warp-op pre-move hook and the hold gate are Patch 1588's, below.*/
static qboolean CSQC_PredictListenGated(void)
{
#ifdef HAVE_SERVER
	return sv.state != ss_dead && !cl_predict_listen.ival;
#else
	return false;
#endif
}

/*FTESurf Patch 1588: the warp-op pre-move hook and the predicted hold also run on a listen
  server, so a local load rides the command's impulse as a remote one has since P753/P1544
  instead of a stringcmd whose release waits for the server (every local load showed
  "Loading save"; under sv_minping the body froze a round trip).  Same argument as 862: the
  hook writes only pmove fields (body, pm_type, duck state, cmd.msec, basevelocity,
  safeorigin_known, oldbuttons) that CL_PredictUsercmdPart and PM_PlayerMove already write on
  every listen piece and SV_RunCmd reloads per client, and movevars.entgravity, which sv_user.c
  sets before each command.  Only with the trigger mirror on: without cl_predict_listen the
  post-move hook never runs, so a save would capture a stale posture (WarpOp_PostMove).*/
static qboolean CSQC_PredictListenOpsGated(void)
{
#ifdef HAVE_SERVER
	return sv.state != ss_dead && (!cl_predict_listenops.ival || !cl_predict_listen.ival);
#else
	return false;
#endif
}

/*FTESurf Patch 396: a snap keeps its absolute target and command sequence, so a server
  setangle is matched by value.  ENGINE_PATCHES.md has the timing cases.*/
#define PRED_SNAP_RING 8
#define PRED_SNAP_TOL 1.05	/*deg: the 16-bit wire step + an unpatched server's int newa*/
#define PRED_SNAP_OLDWIN 16	/*the delta was built up to this many commands after the snap's (choke, bunching, c2s loss)*/
#define PRED_SNAP_NEWWIN 2	/*...or the local crossing came up to this many commands late*/
#define PRED_SNAP_LIFE 1.5	/*s*/
typedef struct {
	vec3_t target, rot, base;
	qboolean rigid;
	unsigned short cmdangles[3];
	double cmdtime;
	unsigned int seq, first;	/*the last and the first command that turned to this target: each gets a server answer*/
	double time, seen;	/*when it went on screen, when seq did*/
	qboolean used;
} predsnap_t;
static predsnap_t predsnaps[MAX_SPLITS][PRED_SNAP_RING];
static struct {
	vec3_t target;	/*the last server setangle, absolute*/
	int basis;
	double time;
	qboolean valid;
} predsrv[MAX_SPLITS];
static double pred_trace_until[MAX_SPLITS];	/*cl_predict_angledebug 2 logs sent commands until then*/

static float PredAngNorm(float a)
{
	return a - 360*floor((a + 180) / 360);	/* -> [-180,180) */
}
static qboolean PredAngClose(const vec3_t a, const vec3_t b)
{
	return fabs(PredAngNorm(a[PITCH] - b[PITCH])) <= PRED_SNAP_TOL && fabs(PredAngNorm(a[YAW] - b[YAW])) <= PRED_SNAP_TOL && fabs(PredAngNorm(a[ROLL] - b[ROLL])) <= PRED_SNAP_TOL;
}
static qboolean PredAngExact(void)
{	//QW only: the command sequence is the netchan sequence (cl_input.c CLQW_SendCmd)
	return cl_predict_angleexact.ival && cls.protocol == CP_QUAKEWORLD && !cls.demoplayback;
}

/*Recorded, never printed while recording: a Con_Printf costs ~5 ms (Patch 269b) and would
  change the frame timing under test.*/
static char pa_log[512][128];
static int pa_log_n;
static void VARGS PA_Log(const char *fmt, ...) LIKEPRINTF(1);
static void VARGS PA_Log(const char *fmt, ...)
{
	va_list argptr;
	if (!cl_predict_angledebug.ival || pa_log_n >= countof(pa_log))
		return;
	va_start(argptr, fmt);
	Q_vsnprintfz(pa_log[pa_log_n++], sizeof(pa_log[0]), fmt, argptr);
	va_end(argptr);
}
static void CSQC_PredAngDump_f(void)
{
	int i;
	for (i = 0; i < pa_log_n; i++)
		Con_Printf("%s\n", pa_log[i]);
	Con_Printf("predangle: %i lines%s\n", pa_log_n, pa_log_n >= countof(pa_log) ? " (RING FULL)" : "");
	pa_log_n = 0;
}
/*FTESurf Patch 337: the basevelocity state machine, client side.

  The server's model (Patch 240/249, sv_entities.qc): trigger_push_touch
  WRITES a held carrier (.run_basevel) and sets a flag (.run_basevel_armed)
  every command the player is inside; SV_BaseVelocityFrame, running PreThink
  BEFORE the move, (a) CASHES OUT the held carrier into real velocity --
  velocity += (1 + pm_ticrate*0.5) * held -- on the first command nothing
  re-armed it, (b) clears the flag unconditionally, (c) hands the held vector
  to the engine's one-command window (.run_basevelocity -> pmove.basevelocity,
  '0 0 0' on exactly the command the money is paid), and (d) spends the held
  Z, because the movement is about to spend the window's.

  The client mirror runs from the same two hooks around the same PM: the
  frame half here (restore, cash out, hand over, spend Z), the touch half in
  QC (TG_FirePush writes predmove_basevel / predmove_bvfired).  The state is
  a RING keyed by the sequence of the command that produced it, because the
  chain restarts from the acked state on EVERY rendered frame: a single slot
  cleared at chain start loses the first replayed command's push (a stable
  4.00 u error on 400 u/s boosters, measured twice in play on
  bhop_mom_training_beta), and no cash-out at all loses the whole exit
  impulse (errors growing 4 u per command, also measured).  Stale entries
  self-invalidate -- the restore only accepts tag == sequence-1 -- and
  CSQC_WorldLoaded flushes the ring so a new map never inherits a cash-out.

  The 50 ms-split halves both run the frame half against the same restored
  state; the server's second half would run against its first half's touch.
  That differs only when a split command crosses a volume boundary -- rare,
  bounded by one command, and the pre-337 seq-dedupe was wrong there too.*/
#define PRED_BVEL_RING 64
static struct {
	vec3_t held;
	qboolean armed;
	unsigned int seq;
	qboolean used;
} pred_bvring[MAX_SPLITS][PRED_BVEL_RING];
static vec3_t pred_bv_held[MAX_SPLITS];
static qboolean pred_bv_armed[MAX_SPLITS];

void CSQC_PredictBaseVelResetSeat(int seat)
{
	if ((unsigned int)seat >= MAX_SPLITS)
		return;
	memset(pred_bvring[seat], 0, sizeof(pred_bvring[seat]));
	VectorClear(pred_bv_held[seat]);
	pred_bv_armed[seat] = false;
}

void CSQC_PredictBaseVelFlush(void)
{
	memset(pred_bvring, 0, sizeof(pred_bvring));
	memset(pred_bv_held, 0, sizeof(pred_bv_held));
	memset(pred_bv_armed, 0, sizeof(pred_bv_armed));
}
static int pred_snap_lastseq[MAX_SPLITS];	/*-1 = none; the chain replays every unacked cmd on every rendered frame, so an angle snap must be applied to the live view ONCE per command sequence, not once per replay*/

static void CSQC_PredictAngleReset(int seat)
{
	int i;
	for (i = 0; i < PRED_SNAP_RING; i++)
		predsnaps[seat][i].used = true;
	pred_snap_lastseq[seat] = -1;
	predsrv[seat].valid = false;
	pred_trace_until[seat] = 0;
}

void CSQC_PredictAngleFlush(int seat)
{
	if ((unsigned int)seat >= MAX_SPLITS)
		return;
	CSQC_PredictAngleReset(seat);
}

// Compose target * inverse(base) with a live view. Euler subtraction is not
// a rotation when a portal changes pitch/roll and the mouse has moved since cmd.
static void PredAngCompose(const vec3_t base, const vec3_t target, const vec3_t in, vec3_t out)
{
	vec3_t bf, br, bu, tf, tr, tu, f, u, nf, nu;
	AngleVectors(base, bf, br, bu);
	AngleVectors(target, tf, tr, tu);
	AngleVectors(in, f, NULL, u);
	VectorScale(tf, DotProduct(f, bf), nf);
	VectorMA(nf, DotProduct(f, br), tr, nf);
	VectorMA(nf, DotProduct(f, bu), tu, nf);
	VectorScale(tf, DotProduct(u, bf), nu);
	VectorMA(nu, DotProduct(u, br), tr, nu);
	VectorMA(nu, DotProduct(u, bu), tu, nu);
	VectorAngles(nf, nu, out, false);
}

static qboolean PredAngTargetClose(const vec3_t a, const vec3_t b, qboolean rigid)
{
	vec3_t af, ar, au, bf, br, bu;
	float cosine;
	if (!rigid)
		return PredAngClose(a, b);
	AngleVectors(a, af, ar, au);
	AngleVectors(b, bf, br, bu);
	cosine = (DotProduct(af, bf) + DotProduct(ar, br) + DotProduct(au, bu) - 1) * 0.5f;
	// Euler yaw/roll are not unique at a vertical view. Compare orientation,
	// with the existing three-axis quantization budget.
	return cosine >= cos(2.1 * M_PI / 180);
}

/* Apply one locally-predicted angle snap: rotate the live view by
   (snap - the triggering command's angles), through the same funnel every
   server fixangle uses, and remember it for the server's setangle. */
static void CSQC_PredictAngleApplySnap(int seat, const vec3_t snap, const usercmd_t *cmd, qboolean rigid)
{
	playerview_t *pv = &cl.playerview[seat];
	vec3_t newang, rot, target, before, base;
	qboolean exact = PredAngExact();
	double oldest;
	int i, slot = 0, self = -1;

	/*the same command replays on every rendered frame until it is acked; only
	  the first pass may rotate the live view*/
	if (pred_snap_lastseq[seat] >= 0 && cmd->sequence <= pred_snap_lastseq[seat])
		return;
	pred_snap_lastseq[seat] = cmd->sequence;
	pred_trace_until[seat] = realtime + 1;

	for (i = 0; i < 3; i++)
		target[i] = PredAngNorm(snap[i]);
	//Patch 396: the server already answered this command, so its angle rode that reply (or was
	//lost with it). Only the stale-base replay (cl_pred.c, prop.sequence behind the ack) gets here.
	if (exact && (int)cmd->sequence <= cls.netchan.incoming_acknowledged)
	{
		PA_Log("predangle: %.4f snap seq %u tgt %.3f skip-acked (ack %i)", realtime, cmd->sequence, target[YAW], cls.netchan.incoming_acknowledged);
		return;
	}
	//Patch 396: the server crossed a command or two earlier and its angle already landed.
	if (exact && predsrv[seat].valid && realtime - predsrv[seat].time <= PRED_SNAP_LIFE &&
		(int)cmd->sequence - predsrv[seat].basis > 0 && (int)cmd->sequence - predsrv[seat].basis <= PRED_SNAP_NEWWIN &&
		PredAngTargetClose(predsrv[seat].target, target, rigid))
	{
		PA_Log("predangle: %.4f snap seq %u tgt %.3f skip-server (basis %i)", realtime, cmd->sequence, target[YAW], predsrv[seat].basis);
		return;
	}
	//Patch 396 review: live snaps applied after this command was sampled (sent: its senttime;
	//unsent: this frame, before the chain ran) are on screen but not in its angles -- a correction
	//moved the crossing later, or a chained teleport.  Rotate from its angles plus theirs.
	for (i = 0; i < 3; i++)
		base[i] = SHORT2ANGLE(cmd->angles[i]);
	if (exact)
	{
		const outframe_t *of = &cl.outframes[cmd->sequence & UPDATE_MASK];
		double sampled = of->cmd_sequence == cmd->sequence ? of->senttime : realtime;
		for (i = 0; i < PRED_SNAP_RING; i++)
		{
			predsnap_t *s = &predsnaps[seat][i];
			if (s->used || realtime - s->seen > PRED_SNAP_LIFE)
				continue;
			if (s->time >= sampled)
			{
				if (s->rigid) PredAngCompose(s->base, s->target, base, base);
				else VectorAdd(base, s->rot, base);
			}
			if (PredAngTargetClose(s->target, target, rigid) && (self < 0 || (int)(s->seq - predsnaps[seat][self].seq) > 0))
				self = i;
		}
	}
	//skip-self: a live snap already put the view on this target (the same crossing moved later,
	//any distance, comes out at 0 up to the mouse).
	if (self >= 0 && PredAngTargetClose(base, target, rigid))
	{
		PA_Log("predangle: %.4f snap seq %u tgt %.3f skip-self (slot seq %u, cmd %.3f base %.3f)", realtime, cmd->sequence, target[YAW],
			predsnaps[seat][self].seq, SHORT2ANGLE(cmd->angles[YAW]), base[YAW]);
		predsnaps[seat][self].seq = cmd->sequence;	//CSQC_PredictAngleCorrect windows on it
		predsnaps[seat][self].seen = realtime;	//first stays: a second load of the same save has its own answer
		return;
	}
	for (i = 0; i < 3; i++)
	{
		rot[i] = PredAngNorm(target[i] - base[i]);
		newang[i] = pv->viewangles[i] + rot[i];
	}
	if (rigid)
		PredAngCompose(base, target, pv->viewangles, newang);
	VectorCopy(pv->viewangles, before);

	if (!CSQC_Parse_SetAngles(seat, newang, true))
	{
		VectorCopy(newang, pv->viewangles);
		VectorCopy(newang, pv->simangles);
		VectorCopy(pv->viewangles, pv->intermissionangles);
	}
	CL_AngleHistoryFollow(seat, before);

	/* record the snap, oldest slot first so the ring stays chronological */
	oldest = 1e30;
	for (i = 0; i < PRED_SNAP_RING; i++)
	{
		if (predsnaps[seat][i].time < oldest)
		{
			oldest = predsnaps[seat][i].time;
			slot = i;
		}
	}
	VectorCopy(target, predsnaps[seat][slot].target);
	VectorCopy(rot, predsnaps[seat][slot].rot);
	VectorCopy(base, predsnaps[seat][slot].base);
	predsnaps[seat][slot].rigid = rigid;
	for (i = 0; i < 3; i++)
		predsnaps[seat][slot].cmdangles[i] = cmd->angles[i];
	predsnaps[seat][slot].cmdtime = cl.outframes[cmd->sequence & UPDATE_MASK].senttime;
	predsnaps[seat][slot].seq = predsnaps[seat][slot].first = cmd->sequence;
	predsnaps[seat][slot].time = predsnaps[seat][slot].seen = realtime;
	predsnaps[seat][slot].used = false;
	PA_Log("predangle: %.4f snap seq %u tgt %.3f cmd %.3f base %.3f rot %.3f view %.3f -> %.3f %s", realtime, cmd->sequence, target[YAW],
		SHORT2ANGLE(cmd->angles[YAW]), base[YAW], rot[YAW], before[YAW], pv->viewangles[YAW], exact ? "applied" : "legacy-applied");
}

/*Patch 335's arithmetic, kept for cl_predict_angleexact 0: subtract the oldest live rotation.*/
static void CSQC_PredictAngleCorrectLegacy(int seat, vec3_t delta)
{
	double oldest;
	int i, slot = -1;

	oldest = realtime - PRED_SNAP_LIFE;	/* a server delta more than 1.5s behind the snap is not the snap's */
	for (i = 0; i < PRED_SNAP_RING; i++)
	{
		if (predsnaps[seat][i].used || predsnaps[seat][i].time < oldest)
			continue;
		if (slot < 0 || predsnaps[seat][i].time < predsnaps[seat][slot].time)
			slot = i;
	}
	if (slot >= 0)
	{
		predsnaps[seat][slot].used = true;
		VectorSubtract(delta, predsnaps[seat][slot].rot, delta);
		PA_Log("predangle: %.4f delta basis %i legacy minus rot %.3f (seq %u) -> %.3f", realtime, cls.netchan.incoming_acknowledged,
			predsnaps[seat][slot].rot[YAW], predsnaps[seat][slot].seq, delta[YAW]);
	}
	else
		PA_Log("predangle: %.4f delta basis %i din %.3f legacy no-slot", realtime, cls.netchan.incoming_acknowledged, delta[YAW]);
}

/*Patch 396: rebuild the server's absolute target from the command it answered (its lastcmd is
  the acked outframe's) and compare that with the snaps, instead of assuming the delta's basis
  is the snap's command.*/
void CSQC_PredictPortalAngles(int seat, const usercmd_t *cmd)
{
	if (movevars.physicsmode == PHYSMODE_SOURCE && movevars.sourceversion >= 4)
		CSQC_PredictAngleApplySnap(seat, pmove.angles, cmd, true);
}

/*The newest command an answer with basis K settles for the snap it matches: a later command that
  turned to the same target is still to be answered, and its record stays live.*/
static unsigned int PredAngUpTo(const predsnap_t *s, unsigned int K)
{
	unsigned int seq = (int)(s->seq - K) <= PRED_SNAP_NEWWIN ? s->seq : s->first;
	return (int)(seq - K) > 0 ? seq : K;
}

void CSQC_PredictAngleCorrect(int seat, vec3_t delta)
{
	outframe_t *of = NULL;
	outframe_t recovered;
	vec3_t ssrv, din;
	const char *verdict;
	int i, j, K = 0, m = -1, r = -1;

	if ((unsigned int)seat >= MAX_SPLITS)
		return;
	pred_trace_until[seat] = realtime + 1;
	if (!PredAngExact())
	{
		CSQC_PredictAngleCorrectLegacy(seat, delta);
		return;
	}
	for (i = 0; i < 4 && !of; i++)
	{	//a packet without a move leaves its outframe stale; the server's lastcmd is then the move before it
		K = cls.netchan.incoming_acknowledged - i;
		if (cl.outframes[K & UPDATE_MASK].cmd_sequence == K)
			of = &cl.outframes[K & UPDATE_MASK];
	}
	if (!of)
	{
		CSQC_PredictAngleCorrectLegacy(seat, delta);
		return;
	}
	VectorCopy(delta, din);
	for (i = 0; i < 3; i++)
		ssrv[i] = PredAngNorm(SHORT2ANGLE(of->cmd[seat].angles[i]) + delta[i]);

	// Reliable output may be delayed well beyond its packet's acknowledgement.
	// Retain the submitted command basis to recognize its rigid result without
	// applying the same portal rotation twice, even after outframe reuse.
	{
		int match = -1;
		for (j = 0; j < countof(predsnaps[seat]); j++)
		{
			predsnap_t *s = &predsnaps[seat][j];
			vec3_t target;
			if (s->used || !s->rigid || realtime - s->time > PRED_SNAP_LIFE ||
				(int)(s->seq - (unsigned int)cls.netchan.incoming_acknowledged) > PRED_SNAP_NEWWIN)
				continue;
			for (i = 0; i < 3; i++)
				target[i] = PredAngNorm(SHORT2ANGLE(s->cmdangles[i]) + din[i]);
			if (PredAngTargetClose(target, s->target, true) &&
				(match < 0 || (int)(s->seq - predsnaps[seat][match].seq) > 0))
				match = j;
		}
		if (match >= 0)
		{
			predsnap_t *s = &predsnaps[seat][match];
			memset(&recovered, 0, sizeof(recovered));
			K = s->seq;
			recovered.senttime = s->cmdtime;
			for (i = 0; i < 3; i++)
			{
				recovered.cmd[seat].angles[i] = s->cmdangles[i];
				ssrv[i] = PredAngNorm(SHORT2ANGLE(s->cmdangles[i]) + din[i]);
			}
			of = &recovered;
		}
	}

	//m = the newest live snap the server's target confirms; r = the newest live snap
	for (j = 0; j < PRED_SNAP_RING; j++)
	{
		predsnap_t *s = &predsnaps[seat][j];
		if (s->used)
			continue;
		if (realtime - s->seen > PRED_SNAP_LIFE || (int)(s->seq - (unsigned int)K) < -PRED_SNAP_OLDWIN)
		{
			s->used = true;
			continue;
		}
		if (r < 0 || (int)(s->seq - predsnaps[seat][r].seq) > 0)
			r = j;
		if ((int)(s->first - (unsigned int)K) <= PRED_SNAP_NEWWIN && PredAngTargetClose(s->target, ssrv, s->rigid) &&
			(m < 0 || (int)(s->seq - predsnaps[seat][m].seq) > 0))
			m = j;
	}

	if (m >= 0)
	{	//already on screen: only a newer snap the server ran past without making is undone
		unsigned int upto = PredAngUpTo(&predsnaps[seat][m], K);
		if (r != m && (int)(predsnaps[seat][r].seq - (unsigned int)K) <= 0)
		{
			for (i = 0; i < 3; i++)
				delta[i] = PredAngNorm(ssrv[i] - predsnaps[seat][r].target[i]);
			verdict = "match-undo-newer";
		}
		else
		{
			VectorClear(delta);
			verdict = "match";
		}
		for (j = 0; j < PRED_SNAP_RING; j++)
			if (!predsnaps[seat][j].used && (int)(predsnaps[seat][j].seq - upto) <= 0)
				predsnaps[seat][j].used = true;
		PA_Log("predangle: %.4f delta basis %i base %.3f din %.3f srv %.3f %s seq %u -> %.3f", realtime, K,
			SHORT2ANGLE(of->cmd[seat].angles[YAW]), din[YAW], ssrv[YAW], verdict, predsnaps[seat][m].seq, delta[YAW]);
	}
	else
	{
		//no snap matches: the server's angle wins.  A live snap applied after K was sampled is
		//on screen but not in A_K, so re-base on it; otherwise A_K carries it and the delta is right.
		if (r >= 0 && predsnaps[seat][r].time >= of->senttime)
		{
			for (i = 0; i < 3; i++)
				delta[i] = PredAngNorm(ssrv[i] - predsnaps[seat][r].target[i]);
			verdict = "rebase";
		}
		else
			verdict = r >= 0 ? "plain-inbase" : "plain";
		PA_Log("predangle: %.4f delta basis %i base %.3f din %.3f srv %.3f %s seq %i -> %.3f", realtime, K,
			SHORT2ANGLE(of->cmd[seat].angles[YAW]), din[YAW], ssrv[YAW], verdict, r >= 0 ? (int)predsnaps[seat][r].seq : -1, delta[YAW]);
		for (j = 0; j < PRED_SNAP_RING; j++)
			predsnaps[seat][j].used = true;
	}

	if (r >= 0 && predsnaps[seat][r].rigid &&
		((m >= 0 && r != m && (int)(predsnaps[seat][r].seq - (unsigned int)K) <= 0) ||
		 (m < 0 && predsnaps[seat][r].time >= of->senttime)))
	{
		vec3_t corrected;
		PredAngCompose(predsnaps[seat][r].target, ssrv, cl.playerview[seat].viewangles, corrected);
		for (i = 0; i < 3; i++)
			delta[i] = PredAngNorm(corrected[i] - cl.playerview[seat].viewangles[i]);
	}
	VectorCopy(ssrv, predsrv[seat].target);
	predsrv[seat].basis = K;
	predsrv[seat].time = realtime;
	predsrv[seat].valid = true;
}

/*Patch 396: an absolute svc_setangle.  Patch 335 flushed here, and clearing lastseq let the next
  stale-base replay fire the snap again on top of it.  Review fix: it retires the snaps up to its
  basis (and the one it matches, as a delta does); a newer snap the server has not run stays live,
  so the absolute only re-bases older state.
  The server sends an absolute when it forces a second angle within one round trip (a load right after
  a load or a fail).  A snap it confirms is already on screen, with what the player turned since: the
  view stays, as for a delta.  Setting the target here took that turn back a round trip later.*/
qboolean CSQC_PredictAngleAbsolute(int seat, vec3_t ang)
{
	int i, K, m = -1, n = -1, r = -1;
	const char *verdict = "abs-server";
	unsigned int upto;
	if ((unsigned int)seat >= MAX_SPLITS)
		return false;
	if (!PredAngExact())
	{
		CSQC_PredictAngleReset(seat);
		return true;
	}
	K = cls.netchan.incoming_acknowledged;
	for (i = 0; i < 3; i++)
		predsrv[seat].target[i] = PredAngNorm(ang[i]);
	for (i = 0; i < PRED_SNAP_RING; i++)
	{	//m as CSQC_PredictAngleCorrect picks it
		predsnap_t *s = &predsnaps[seat][i];
		int d = (int)(s->first - (unsigned int)K);
		if (!s->used && realtime - s->seen <= PRED_SNAP_LIFE && d <= PRED_SNAP_NEWWIN && PredAngTargetClose(s->target, predsrv[seat].target, s->rigid) &&
			(m < 0 || (int)(s->seq - predsnaps[seat][m].seq) > 0))
			m = i;
	}
	upto = m >= 0 ? PredAngUpTo(&predsnaps[seat][m], K) : K;
	for (i = 0; i < PRED_SNAP_RING; i++)
	{
		predsnap_t *s = &predsnaps[seat][i];
		if (s->used)
			continue;
		if (realtime - s->seen <= PRED_SNAP_LIFE && (r < 0 || (int)(s->seq - predsnaps[seat][r].seq) > 0))
			r = i;
		if (realtime - s->seen > PRED_SNAP_LIFE || (int)(s->seq - upto) <= 0)
			s->used = true;
		else if (n < 0 || (int)(s->seq - predsnaps[seat][n].seq) > 0)
			n = i;
	}
	if (n >= 0 || (m >= 0 && r == m))
	{	//n is the newest live snap too: the view is its target plus the mouse since
		VectorCopy(cl.playerview[seat].viewangles, ang);
		verdict = n >= 0 ? "abs-keep-newer" : "abs-match";
	}
	else if (m >= 0)
	{	//the server ran past a newer snap without making it: only that one is undone
		if (predsnaps[seat][r].rigid)
			PredAngCompose(predsnaps[seat][r].target, predsrv[seat].target, cl.playerview[seat].viewangles, ang);
		else for (i = 0; i < 3; i++)
			ang[i] = cl.playerview[seat].viewangles[i] + PredAngNorm(predsrv[seat].target[i] - predsnaps[seat][r].target[i]);
		verdict = "abs-match-undo-newer";
	}
	predsrv[seat].basis = K;
	predsrv[seat].time = realtime;
	predsrv[seat].valid = true;
	pred_trace_until[seat] = realtime + 1;
	PA_Log("predangle: %.4f absolute %.3f basis %i %s seq %i -> %.3f", realtime, predsrv[seat].target[YAW], K,
		verdict, n >= 0 ? (int)predsnaps[seat][n].seq : m >= 0 ? (int)predsnaps[seat][m].seq : -1, ang[YAW]);
	return m < 0 && n < 0;
}

/*FTESurf Patch 754: a module with the pre-move hook can apply a held body's
  release at its command (FTESurf's warp ops), which needs the replay to keep
  running while the server reports PM_NONE.  A PM_NONE replay moves nothing.
  Opt-in per server through predinput_held: PM_NONE also means "server-side
  physics" under sv_nqplayerphysics, where only interpolation is right.*/
qboolean CSQC_PredictsHeld(void)
{
	if (!csqcprogs || !csqcg.CSQC_PredictPlayerPreMove || !csqcg.predinput_apply || !cl_predict_qchook.ival)
		return false;
	if (!csqcg.predinput_held || !*csqcg.predinput_held || cls.demoplayback)
		return false;
	if (CSQC_PredictListenOpsGated())
		return false;
	return true;
}

int CSQC_PredictPlayerPreMove(int seat, const usercmd_t *cmd, float offsetmsec)
{
	pmpreinput_t input;
	float flags, value, gravity = 0, carry = -1;
	int limit = -1;
	qboolean setgravity = false;
	void *pr_globals;
	int slot;

	if (!csqcprogs || !csqcg.CSQC_PredictPlayerPreMove || !csqcg.predinput_apply || !cl_predict_qchook.ival)
		return 0;
	if (CSQC_PredictListenOpsGated())
		return 0;
	if ((unsigned int)seat >= MAX_SPLITS)
		return 0;

	CSQC_ChangeLocalPlayer(seat);
	*csqcg.predinput_apply = 0;
	if (csqcg.predinput_sequence_lo)
		*csqcg.predinput_sequence_lo = cmd->sequence & 0xffffu;
	if (csqcg.predinput_sequence_hi)
		*csqcg.predinput_sequence_hi = cmd->sequence >> 16;
	if (csqcg.predinput_origin)
		VectorCopy(pmove.origin, csqcg.predinput_origin);
	if (csqcg.predinput_velocity)
		VectorCopy(pmove.velocity, csqcg.predinput_velocity);
	if (csqcg.predinput_onground)
		*csqcg.predinput_onground = pmove.onground;
	if (csqcg.predinput_pmtype)
		*csqcg.predinput_pmtype = pmove.pm_type;
	if (csqcg.predinput_forceduck)
		*csqcg.predinput_forceduck = 0;
	/* P1211: the server's gravity (svc_entgravity, sent with every frame since P1211) is
	   right for the first command after an ack; QC's mirror owns the ones after it. */
	if (csqcg.predinput_entgravity)
		*csqcg.predinput_entgravity = movevars.entgravity;
	if (csqcg.predinput_version)
		*csqcg.predinput_version = 3089;
	if (csqcg.predinput_carry)
		*csqcg.predinput_carry = pmove.msec_carry;
	if (csqcg.predinput_limit)
		*csqcg.predinput_limit = pmove.momlimit;
	if (csqcg.predinput_noclipspeed)
		*csqcg.predinput_noclipspeed = 0;
	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	((float *)pr_globals)[OFS_PARM0] = seat;
	((float *)pr_globals)[OFS_PARM1] = cmd->sequence;
	((float *)pr_globals)[OFS_PARM2] = cmd->msec / 1000.0f;
	((float *)pr_globals)[OFS_PARM3] = offsetmsec / 1000.0f;
	PR_ExecuteProgram(csqcprogs, csqcg.CSQC_PredictPlayerPreMove);

	/* Check floats before casting; NaN/Inf/out-of-range casts are undefined. */
	flags = *csqcg.predinput_apply;
	if (IS_NAN(flags) || flags < 0 || flags > (PMPI_ALL | PMPI_GRAVITY | PMPI_CARRY | PMPI_LIMIT) || flags != (int)flags)
		goto invalid;
	if ((int)flags & PMPI_GRAVITY)
	{
		if (!csqcg.predinput_entgravity)
			goto invalid;
		value = *csqcg.predinput_entgravity;
		if (IS_NAN(value) || value < -1000 || value > 1000)
			goto invalid;
		gravity = value;
		setgravity = true;
		flags = (int)flags & ~PMPI_GRAVITY;
	}
	if ((int)flags & PMPI_CARRY)
	{
		if (!csqcg.predinput_carry)
			goto invalid;
		carry = *csqcg.predinput_carry;
		if (IS_NAN(carry) || carry < 0 || carry >= (movevars.ticrate < 0.001f ? 0.015f : movevars.ticrate))
			carry = -1;	/* a save made at another tick rate: the server does not put it back either */
		flags = (int)flags & ~PMPI_CARRY;
	}
	if ((int)flags & PMPI_LIMIT)
	{
		if (!csqcg.predinput_limit)
			goto invalid;
		value = *csqcg.predinput_limit;
		if (IS_NAN(value) || value < 0 || value > 511 || value != (int)value)
			goto invalid;
		limit = (int)value;
		flags = (int)flags & ~PMPI_LIMIT;
	}
	memset(&input, 0, sizeof(input));
	input.flags = (int)flags;
	if (input.flags & PMPI_BODY)
	{
		if (!csqcg.predinput_origin || !csqcg.predinput_velocity || !csqcg.predinput_onground)
			goto invalid;
		VectorCopy(csqcg.predinput_origin, input.origin);
		VectorCopy(csqcg.predinput_velocity, input.velocity);
		value = *csqcg.predinput_onground;
		if (value != 0 && value != 1)
			goto invalid;
		input.onground = (int)value;
	}
	if (input.flags & PMPI_MODE)
	{
		if (!csqcg.predinput_pmtype)
			goto invalid;
		value = *csqcg.predinput_pmtype;
		if (IS_NAN(value) || value < PM_NORMAL || value > PM_6DOF || value != (int)value)
			goto invalid;
		input.pm_type = (int)value;
	}
	if (input.flags & PMPI_DUCK)
	{
		if (!csqcg.predinput_forceduck)
			goto invalid;
		value = *csqcg.predinput_forceduck;
		if (value != 1 && value != 2)
			goto invalid;
		input.forceduck = (int)value;
	}
	if (!PM_ApplyPreInput(&pmove, &input))
		goto invalid;
	if (carry >= 0)
		pmove.msec_carry = carry;	/* P2973: a save's own, which the server's snapshot puts back */
	if (limit >= 0)
		pmove.momlimit = limit;		/* this piece only: cl_pred.c sets the server's again before the next */
	if (setgravity)
		movevars.entgravity = gravity;	/* this piece only: cl_pred.c resets it before the next */
	if (csqcg.predinput_noclipspeed && movevars.noclipsmooth && (cmd->buttons & BUTTON_NOCLIP_SMOOTH) &&
		(pmove.pm_type == PM_SPECTATOR || pmove.pm_type == PM_OLD_SPECTATOR))
	{
		value = *csqcg.predinput_noclipspeed;
		if (value >= 0.25f && value <= 16.0f)
			movevars.noclipspeed = value; /* cl_pred.c restores it after this piece */
	}

	if (input.flags & PMPI_CLEARCARRIER)
	{
		/* Do not erase old history: earlier sequences must still replay it. */
		VectorClear(pred_bv_held[seat]);
		pred_bv_armed[seat] = false;
		slot = (unsigned int)cmd->sequence & (PRED_BVEL_RING - 1);
		VectorClear(pred_bvring[seat][slot].held);
		pred_bvring[seat][slot].armed = false;
		pred_bvring[seat][slot].seq = cmd->sequence;
		pred_bvring[seat][slot].used = true;
	}
	return input.flags;
invalid:
	Con_DPrintf("CSQC_PredictPlayerPreMove returned invalid input; ignored\n");
	return 0;
}

void CSQC_PredictSaveBaseVel(int seat, int sequence)
{
	int slot;
	if ((unsigned int)seat >= MAX_SPLITS || !cl_predict_qchook.ival)
		return;
	if (CSQC_PredictListenGated())
		return;
	slot = (unsigned int)sequence & (PRED_BVEL_RING - 1);
	VectorCopy(pred_bv_held[seat], pred_bvring[seat][slot].held);
	pred_bvring[seat][slot].armed = pred_bv_armed[seat];
	pred_bvring[seat][slot].seq = sequence;
	pred_bvring[seat][slot].used = true;
}

/* P924: probe the starting body, not pmove.groundent left by another replay
   or by a command that ran no fixed tick. Match Source's ground quadrants. */
static int CSQC_PredictGroundInfo(void)
{
	trace_t tr;
	vec3_t end, mins, maxs;
	float standable = movevars.standablenormal > 0 ? movevars.standablenormal : 0.7f;
	int q;

	if (movevars.physicsmode == PHYSMODE_SOURCE && PMSRC_IS_NEW(movevars.sourceversion))
	{	//Patch 3045: the new movement answers itself
		q = PMMover_GroundEnt();
		return q < 0 ? -1 : pmove.physents[q].info;
	}

	VectorCopy(pmove.origin, end);
	end[2] -= movevars.groundtracedist > 0 ? movevars.groundtracedist : 2;
	tr = PM_PlayerTrace(pmove.origin, end, MASK_PLAYERSOLID);
	if (movevars.groundquadrants && (tr.fraction == 1 || tr.plane.normal[2] < standable))
	{
		VectorCopy(pmove.player_mins, mins);
		VectorCopy(pmove.player_maxs, maxs);
		for (q = 0; q < 4; q++)
		{
			VectorCopy(mins, pmove.player_mins);
			VectorCopy(maxs, pmove.player_maxs);
			if (q & 1) pmove.player_mins[0] = (mins[0] + maxs[0]) * 0.5f;
			else pmove.player_maxs[0] = (mins[0] + maxs[0]) * 0.5f;
			if (q & 2) pmove.player_mins[1] = (mins[1] + maxs[1]) * 0.5f;
			else pmove.player_maxs[1] = (mins[1] + maxs[1]) * 0.5f;
			tr = PM_PlayerTrace(pmove.origin, end, MASK_PLAYERSOLID);
			if (tr.fraction < 1 && tr.plane.normal[2] >= standable)
				break;
		}
		VectorCopy(mins, pmove.player_mins);
		VectorCopy(maxs, pmove.player_maxs);
	}
	if (tr.fraction == 1 || tr.plane.normal[2] < standable || tr.entnum < 0 || tr.entnum >= pmove.numphysent)
		return -1;
	return pmove.physents[tr.entnum].info;
}

void CSQC_PredictConsumeBaseVel(int seat, int sequence, qboolean restoreprevious)
{
	int slot;
	if (!csqcg.predmove_basevel || !cl_predict_qchook.ival)
		return;
	if (CSQC_PredictListenGated())
		return;
	if ((unsigned int)seat >= MAX_SPLITS)
		return;

	/* After a pre-input clear, subsequent pieces of this logical command
	   consume newly armed state, never resurrect sequence-1's old carrier. */
	if (restoreprevious)
	{
		slot = (unsigned int)(sequence - 1) & (PRED_BVEL_RING - 1);
		if (pred_bvring[seat][slot].used && pred_bvring[seat][slot].seq == (unsigned int)(sequence - 1))
		{
			VectorCopy(pred_bvring[seat][slot].held, pred_bv_held[seat]);
			pred_bv_armed[seat] = pred_bvring[seat][slot].armed;
		}
		else
		{
			VectorClear(pred_bv_held[seat]);
			pred_bv_armed[seat] = false;
		}
	}

	/* P924: the server's CheckMovingGround arms before this command's cash-out.
	   Ground is an argument only; the trusted provider returns the carrier. */
	if (csqcg.CSQC_PredictGroundVelocity && csqcg.predground_active && *csqcg.predground_active &&
		pmove.pm_type == PM_NORMAL && pmove.onground)
	{
		int ground = CSQC_PredictGroundInfo();
		if (ground > 0)
		{
			vec3_t velocity;
			void *globals;
			CSQC_ChangeLocalPlayer(seat);
			globals = PR_globals(csqcprogs, PR_CURRENT);
			((float *)globals)[OFS_PARM0] = seat;
			((float *)globals)[OFS_PARM1] = sequence;
			((float *)globals)[OFS_PARM2] = ground;
			PR_ExecuteProgram(csqcprogs, csqcg.CSQC_PredictGroundVelocity);
			VectorCopy((float *)globals + OFS_RETURN, velocity);
			if (!IS_NAN(velocity[0]) && !IS_NAN(velocity[1]) && !IS_NAN(velocity[2]) &&
				(velocity[0] || velocity[1] || velocity[2]))
			{
				if (pred_bv_armed[seat]) VectorAdd(pred_bv_held[seat], velocity, pred_bv_held[seat]);
				else VectorCopy(velocity, pred_bv_held[seat]);
				pred_bv_armed[seat] = true;
			}
		}
	}

	/* (a) the cash-out: horizontal only, because (d) spent the Z already */
	if (!pred_bv_armed[seat] &&
		(pred_bv_held[seat][0] || pred_bv_held[seat][1] || pred_bv_held[seat][2]))
	{
		float scale = 1 + movevars.ticrate * 0.5f;
		VectorMA(pmove.velocity, scale, pred_bv_held[seat], pmove.velocity);
		VectorClear(pred_bv_held[seat]);
	}
	/* (b) */
	pred_bv_armed[seat] = false;
	/* (c) the window: overwrite, as the server's sv_user.c consume does */
	VectorCopy(pred_bv_held[seat], pmove.basevelocity);
	/* (d) */
	pred_bv_held[seat][2] = 0;
}

/*FTESurf Patch 337: CSQC_PredictResetChain is GONE.  It cleared the carrier at
  every chain restart -- i.e. every rendered frame -- which is precisely the bug
  the ring above fixes: nothing about the carrier is chain-scoped state any
  more.  The angle-snap ring was already frame-surviving by design. */


void CSQC_PredictPlayerMove(int seat, const usercmd_t *cmd, const float *preorigin, float offsetmsec, qboolean preground)
{
	vec3_t oldorg, oldvel;
	void *pr_globals;

	if (!csqcprogs || !csqcg.CSQC_PredictPlayerMove || !cl_predict_qchook.ival)
		return;
	if (!csqcg.predmove_org || !csqcg.predmove_vel || !csqcg.predmove_onground)
		return;
	/* Listen server: gated only at cl_predict_listen 0 (Patch 862, above).  NOT
	   sv.active: that field is never written anywhere in this tree; sv.state is the
	   live one (sv_init.c:1820). */
	if (CSQC_PredictListenGated())
		return;
	if ((unsigned int)seat >= MAX_SPLITS)
		return;

	CSQC_ChangeLocalPlayer(seat);

	if (csqcg.predmove_offset)
		*csqcg.predmove_offset = offsetmsec * 0.001f;
	if (csqcg.predmove_org0)
		VectorCopy(preorigin, csqcg.predmove_org0);
	VectorCopy(pmove.origin, csqcg.predmove_org);
	VectorCopy(pmove.velocity, csqcg.predmove_vel);
	*csqcg.predmove_onground = pmove.onground;
	if (csqcg.predmove_wasground)	//FTESurf P1025: the pre-move hook may not run on a listen server (cl_predict_listenops 0, P1588)
		*csqcg.predmove_wasground = preground;
	if (csqcg.predmove_mins)
		VectorCopy(pmove.player_mins, csqcg.predmove_mins);
	if (csqcg.predmove_maxs)
		VectorCopy(pmove.player_maxs, csqcg.predmove_maxs);
	if (csqcg.predmove_viewheight)	//FTESurf P2920
		*csqcg.predmove_viewheight = pmove.viewheight;
	if (csqcg.predmove_pmtype)
		*csqcg.predmove_pmtype = pmove.pm_type;
	if (csqcg.predmove_ticks)	//FTESurf P2305: a piece shorter than the tick left runs no tick but still touches
		*csqcg.predmove_ticks = pmove.ticksrun;
	if (csqcg.predmove_buttons)
		*csqcg.predmove_buttons = cmd->buttons;
	if (csqcg.predmove_cmdangles)
		VectorCopy(pmove.angles, csqcg.predmove_cmdangles);
	if (csqcg.predmove_fixangle)
		*csqcg.predmove_fixangle = 0;
	if (csqcg.predmove_basevel)
		VectorClear(csqcg.predmove_basevel);
	if (csqcg.predmove_bvfired)
		*csqcg.predmove_bvfired = 0;
	if (csqcg.predmove_bvsetflag)
		*csqcg.predmove_bvsetflag = 0;

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);
	((float *)pr_globals)[OFS_PARM0] = seat;
	((float *)pr_globals)[OFS_PARM1] = cmd->sequence;
	((float *)pr_globals)[OFS_PARM2] = cmd->msec / 1000.0f;
	VectorCopy(pmove.origin, oldorg);
	VectorCopy(pmove.velocity, oldvel);

	PR_ExecuteProgram(csqcprogs, csqcg.CSQC_PredictPlayerMove);

	if (IS_NAN(csqcg.predmove_org[0]) || IS_NAN(csqcg.predmove_org[1]) || IS_NAN(csqcg.predmove_org[2]) ||
		IS_NAN(csqcg.predmove_vel[0]) || IS_NAN(csqcg.predmove_vel[1]) || IS_NAN(csqcg.predmove_vel[2]))
	{
		Con_DPrintf("CSQC_PredictPlayerMove returned NaN; ignored\n");
		VectorCopy(oldorg, csqcg.predmove_org);
		VectorCopy(oldvel, csqcg.predmove_vel);
		*csqcg.predmove_onground = pmove.onground;
	}

	VectorCopy(csqcg.predmove_org, pmove.origin);
	VectorCopy(csqcg.predmove_vel, pmove.velocity);
	pmove.onground = *csqcg.predmove_onground;

	if (csqcg.predmove_fixangle && *csqcg.predmove_fixangle && csqcg.predmove_anglesnap)
	{
		*csqcg.predmove_fixangle = 0;
		CSQC_PredictAngleApplySnap(seat, csqcg.predmove_anglesnap, cmd, false);
	}

	/*FTESurf Patch 337: the touch half of the basevelocity machine -- what
	   QC's TG_FirePush wrote IS the server's trigger_push_touch write (the net
	   of every volume overlapping this command; QC accumulates exactly like
	   the server's armed-flag sum).  Take it into the held state and snapshot
	   the ring slot for this sequence, so the next chain's replay of
	   sequence+1 -- possibly after an ack restart, possibly a different
	   rendered frame -- restores the same state the server's PreThink saw.*/
	if (csqcg.predmove_basevel)
	{
		qboolean fired = csqcg.predmove_bvfired ? (*csqcg.predmove_bvfired != 0) : (csqcg.predmove_basevel[0] != 0 || csqcg.predmove_basevel[1] != 0 || csqcg.predmove_basevel[2] != 0);
		if (fired)
		{
			VectorCopy(csqcg.predmove_basevel, pred_bv_held[seat]);
			pred_bv_armed[seat] = true;
		}
		/*FTESurf Patch 1025: the server's AddOutput basevelocity -- an overwrite of the held
		  carrier that leaves the armed flag alone, after this command's touches (an OnEndTouch
		  fired in the next PreThink, or an OnStartTouch in this command's touch).  The server
		  stores it divided by the cash-out's scale so the next command pays exactly this.*/
		if (csqcg.predmove_bvset && csqcg.predmove_bvsetflag && *csqcg.predmove_bvsetflag)
			VectorScale(csqcg.predmove_bvset, 1 / (1 + movevars.ticrate * 0.5f), pred_bv_held[seat]);
		CSQC_PredictSaveBaseVel(seat, cmd->sequence);
	}
}

void CSQC_Input_Frame(int seat, usercmd_t *cmd)
{
	if (!csqcprogs || !csqcg.CSQC_Input_Frame)
		return;

	CSQC_ChangeLocalPlayer(seat);

	if (csqcg.time)
		*csqcg.time = cl.servertime;
	if (csqcg.cltime)
		*csqcg.cltime = realtime-cl.mapstarttime;

	if (csqcg.clientcommandframe)
		*csqcg.clientcommandframe = cl.movesequence;

	cs_set_input_state(cmd);
	PR_ExecuteProgram (csqcprogs, csqcg.CSQC_Input_Frame);
	cs_get_input_state(cmd);

	if (cl_predict_angledebug.ival >= 2 && (unsigned int)seat < MAX_SPLITS && realtime < pred_trace_until[seat])	//Patch 396
		PA_Log("predangle: %.4f cmd %u yaw %.4f view %.4f", realtime, cmd->sequence, SHORT2ANGLE(cmd->angles[YAW]), cl.playerview[seat].viewangles[YAW]);
}

//this protocol allows up to 32767 edicts.
#ifdef PEXT_CSQC
//nettest: returns false on a corrupt/out-of-range entity index so callers recover gracefully.
// The wire protocol tops out at 22-bit indices (PEXT2_REPLACEMENTDELTAS:
// (entnum&0x3fff)|(MSG_ReadByte()<<14)); anything beyond 0x3fffff is a bad read at a packet
// boundary -- a failed MSG_ReadByte() returns -1 and the <<14 sign-extends into the high bits,
// yielding ~0xFFFFFFxx. Left unbounded, newmax*sizeof(ptr) reached tens of GB and the BZ_Realloc +
// memset below OOM-crashed the client (the d1_canals_01 ~34GB balloon; also a remote-server DoS).
// Returning false makes the entity-parse loop treat it as end-of-packet and the sound paths skip
// the bad sound -- the connection stays alive (a prop-dense map that overflows the CSQC entity
// datagram just renders the entities that fit, instead of disconnecting to a black screen).
static qboolean CSQC_EntityCheck(unsigned int entnum)
{
	unsigned int newmax;

	if (entnum > 0x3fffff)
		return false;

	if (entnum >= maxcsqcentities)
	{
		newmax = entnum+64;
		csqcent = BZ_Realloc(csqcent, sizeof(*csqcent)*newmax);
		memset(csqcent + maxcsqcentities, 0, (newmax - maxcsqcentities)*sizeof(csqcent));
		maxcsqcentities = newmax;
	}
	return true;
}

int CSQC_StartSound(int entnum, int channel, char *soundname, vec3_t pos, float vol, float attenuation, float pitchmod, float timeofs, unsigned int flags)
{
	void *pr_globals;
	csqcedict_t *ent;

	if (!csqcprogs)
		return false;
	if (csqcg.CSQC_Event_Sound)
	{
		pr_globals = PR_globals(csqcprogs, PR_CURRENT);

		if (!CSQC_EntityCheck(entnum))
			return false;	//nettest: corrupt entnum -> let the engine play the sound normally
		ent = csqcent[entnum];
		if (ent)
			*csqcg.self = EDICT_TO_PROG(csqcprogs, (void*)ent);
		else
			*csqcg.self = 0;

		G_FLOAT(OFS_PARM0) = entnum;
		G_FLOAT(OFS_PARM1) = channel;
		G_INT(OFS_PARM2) = PR_TempString(csqcprogs, soundname);
		G_FLOAT(OFS_PARM3) = vol;
		G_FLOAT(OFS_PARM4) = attenuation;
		VectorCopy(pos, G_VECTOR(OFS_PARM5));
		G_FLOAT(OFS_PARM6) = pitchmod*100;
		G_FLOAT(OFS_PARM7) = flags;
//		G_FLOAT(OFS_PARM8) = timeofs;

		PR_ExecuteProgram(csqcprogs, csqcg.CSQC_Event_Sound);

		return G_FLOAT(OFS_RETURN);
	}
	else if (csqcg.CSQC_ServerSound)
	{
		if (!CSQC_EntityCheck(entnum))
			return false;	//nettest: corrupt entnum -> let the engine play the sound normally
		ent = csqcent[entnum];
		if (!ent)
			return false;

		pr_globals = PR_globals(csqcprogs, PR_CURRENT);

		*csqcg.self = EDICT_TO_PROG(csqcprogs, (void*)ent);
		G_FLOAT(OFS_PARM0) = channel;
		G_INT(OFS_PARM1) = PR_TempString(csqcprogs, soundname);
		VectorCopy(pos, G_VECTOR(OFS_PARM2));
		G_FLOAT(OFS_PARM3) = vol;
		G_FLOAT(OFS_PARM4) = attenuation;
		G_FLOAT(OFS_PARM5) = flags;
		G_FLOAT(OFS_PARM6) = timeofs;

		PR_ExecuteProgram(csqcprogs, csqcg.CSQC_ServerSound);

		return G_FLOAT(OFS_RETURN);
	}
	return false;
}

qboolean CSQC_GetEntityOrigin(unsigned int csqcent, float *out)
{
	wedict_t *ent;
	if (!csqcprogs)
		return false;
	ent = WEDICT_NUM_UB(csqcprogs, csqcent);
	VectorCopy(ent->v->origin, out);
	return true;
}
qboolean CSQC_GetSSQCEntityOrigin(unsigned int ssqcent, float *out)
{
	csqcedict_t *ent;
	if (csqcprogs && ssqcent < maxcsqcentities)
	{
		ent = csqcent[ssqcent];
		if (ent)
		{
			if (out)
				VectorCopy(ent->v->origin, out);
			return true;
		}
	}
	return false;
}

void CSQC_ParseEntities(qboolean sized)
{
	csqcedict_t *ent;
	unsigned int entnum;
	void *pr_globals;
	int packetsize;
	int packetstart;
	qboolean removeflag;

	if (!csqcprogs)
	{
		const char *fname = va("csprogsvers/%x.dat", (unsigned int)strtoul(InfoBuf_ValueForKey(&cl.serverinfo, "*csprogs"), NULL, 0));
		const char *msg;
		if (cl_nocsqc.value)
			msg = "blocked by cl_nocsqc.\n";
		else if (!COM_FCheckExists(fname))
		{
			extern cvar_t cl_downloads, cl_download_csprogs;
			if (!cl_downloads.ival || !cl_download_csprogs.ival)
				msg = "downloading blocked by cl_downloads or cl_download_csprogs.\n";
			else
				msg = "unable to download.\n";
		}
		else
			msg = "not initialised.\n";
		Host_EndGame("%s required, but %s", fname, msg);
	}

	if (!csqcg.CSQC_Ent_Update || !csqcg.self)
		Host_EndGame("CSQC has no CSQC_Ent_Update function\n");
	if (!csqc_world.worldmodel || csqc_world.worldmodel->loadstate != MLS_LOADED)
		Host_EndGame("world is not yet initialised\n");

	pr_globals = PR_globals(csqcprogs, PR_CURRENT);

	CL_CalcClientTime();
	if (csqcg.time)		//estimated server time
		*csqcg.time = cl.servertime;
	if (csqcg.cltime)	//smooth client time.
		*csqcg.cltime = realtime-cl.mapstarttime;

	if (csqcg.servertime)
		*csqcg.servertime = cl.gametime;
	if (csqcg.serverprevtime)
		*csqcg.serverprevtime = cl.oldgametime;
	if (csqcg.serverdeltatime)
		*csqcg.serverdeltatime = cl.gametime - cl.oldgametime;

	if (!csqc_isdarkplaces)
	{
		if (csqcg.clientcommandframe)
			*csqcg.clientcommandframe = cl.movesequence;
		if (csqcg.servercommandframe)
			*csqcg.servercommandframe = cl.ackedmovesequence;
	}

	for(;;)
	{
		//replacement deltas now also includes 22bit entity num indicies.
		if (cls.fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS)
		{
			entnum = (unsigned short)MSG_ReadShort();
			removeflag = !!(entnum & 0x8000);
			if (entnum & 0x4000)
				entnum = (entnum & 0x3fff) | (MSG_ReadByte()<<14);
			else
				entnum &= ~0x8000;
		}
		else
		{
			entnum = (unsigned short)MSG_ReadShort();
			removeflag = !!(entnum & 0x8000);
			entnum &= ~0x8000;
		}

		if ((!entnum && !removeflag) || msg_badread)
			break;

		if (removeflag)
		{	//remove
			if (!entnum)
				Host_EndGame("CSQC cannot remove world!\n");

			if (!CSQC_EntityCheck(entnum))
				break;	//nettest: truncated/corrupt packet boundary -> stop parsing this packet, keep the connection

			if (cl_shownet.ival == 3)
				Con_Printf("%3i:     Remove %i\n", MSG_GetReadCount(), entnum);
			else if (cl_csqcdebug.ival)
				Con_Printf("Remove %i\n", entnum);

			ent = csqcent[entnum];
			csqcent[entnum] = NULL;

			if (!ent)	//hrm.
				continue;

			CSQC_EntRemove(ent);
			//the csqc is expected to call the remove builtin.
		}
		else
		{
			if (!CSQC_EntityCheck(entnum))
				break;	//nettest: truncated/corrupt packet boundary -> stop parsing this packet, keep the connection

			if (sized)
			{
				packetsize = MSG_ReadShort();
				packetstart = MSG_GetReadCount();
			}
			else
			{
				packetsize = 0;
				packetstart = 0;
			}

			ent = csqcent[entnum];
			if (!ent)
			{
				if (csqcg.CSQC_Ent_Spawn)
				{
					*csqcg.self = 0;
					G_FLOAT(OFS_PARM0) = entnum;
					PR_ExecuteProgram(csqcprogs, csqcg.CSQC_Ent_Spawn);
					ent = csqcent[entnum] = (csqcedict_t*)PROG_TO_WEDICT(csqcprogs, *csqcg.self);	//allow the mod to change the ent.
				}
				else
				{
					ent = (csqcedict_t*)ED_Alloc(csqcprogs, false, 0);
					csqcent[entnum] = ent;
					ent->xv->entnum = entnum;
				}

				G_FLOAT(OFS_PARM0) = true;
				r_spikes_entnew++;

				if (cl_shownet.ival == 3)
					Con_Printf("%3i:     Added %i (%i)\n", MSG_GetReadCount(), entnum, packetsize);
				else if (cl_csqcdebug.ival)
					Con_Printf("Add %i\n", entnum);
			}
			else
			{
				G_FLOAT(OFS_PARM0) = false;
				if (cl_shownet.ival == 3)
					Con_Printf("%3i:     Update %i (%i)\n", MSG_GetReadCount(), entnum, packetsize);
				else if (cl_csqcdebug.ival)
					Con_Printf("Update %i\n", entnum);
			}
#ifdef QUAKESTATS
			if (entnum-1 < cl.allocated_client_slots && cls.findtrack && cl.players[entnum-1].stats[STAT_HEALTH] > 0)
			{	//FIXME: is this still needed with the autotrack stuff?
				Cam_Lock(&cl.playerview[0], entnum-1);
				cls.findtrack = false;
			}
#endif

			*csqcg.self = EDICT_TO_PROG(csqcprogs, (void*)ent);
			csqc_mayread = true;
			{
				double t0 = r_speeds_timing ? Sys_DoubleTime() : 0;
				PR_ExecuteProgram(csqcprogs, csqcg.CSQC_Ent_Update);
				if (r_speeds_timing)
					r_spikes_entus += (Sys_DoubleTime() - t0) * 1e6;
				r_spikes_entupd++;
			}
			csqc_mayread = false;
			if (csqcg.CSQC_Ent_Spawn)
				csqcent[entnum] = (csqcedict_t*)PROG_TO_WEDICT(csqcprogs, *csqcg.self);	//allow the mod to change the ent.

			if (sized)
			{
				unsigned int readcount = MSG_GetReadCount();
				if (readcount != packetstart+packetsize)
				{
					if (readcount > packetstart+packetsize)
						Con_Printf("CSQC overread entity %i. Size %i, read %i", entnum, packetsize, readcount - packetstart);
					else
						Con_Printf("CSQC underread entity %i. Size %i, read %i", entnum, packetsize, readcount - packetstart);
					Con_Printf(", first byte is %i(%x)\n", net_message.data[readcount], net_message.data[readcount]);
#ifndef CLIENTONLY
					if (sv.state)
					{
						Con_Printf("Server classname: \"%s\"\n", PR_GetString(svprogfuncs, EDICT_NUM_UB(svprogfuncs, entnum)->v->classname));
					}
#endif
				}
				MSG_ReadSkip(packetstart+packetsize - readcount);	//unread or skip.
			}
		}
	}
}
#endif

#endif
