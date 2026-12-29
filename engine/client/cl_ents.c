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
// cl_ents.c -- entity parsing and management

#include "quakedef.h"
#include "particles.h"
#include "shader.h"
#include "glquake.h"
#include "com_bih.h"	//FTESurf Patch 319: r_showbrushes walks the world BIH for BIH_BRUSH leaves

extern	cvar_t	cl_predict_players;
extern	cvar_t	cl_predict_players_frac;
extern	cvar_t	cl_predict_players_latency;
extern	cvar_t	cl_predict_players_nudge;
extern	cvar_t	cl_lerp_players;
extern  cvar_t	cl_lerp_maxinterval;
extern  cvar_t	cl_debug_animrate;	//nettest Patch 155
extern	cvar_t	cl_lerp_maxdistance;
extern	cvar_t	cl_solid_players;
extern	cvar_t	cl_item_bobbing;

extern	cvar_t	r_rocketlight;
extern	cvar_t	r_lightflicker;
extern	cvar_t	r_dimlight_colour;
extern	cvar_t	r_brightlight_colour;
extern	cvar_t	r_redlight_colour;
extern	cvar_t	r_greenlight_colour;
extern	cvar_t	r_bluelight_colour;
extern	cvar_t	cl_r2g;
extern	cvar_t	r_powerupglow;
extern	cvar_t	v_powerupshell;
extern	cvar_t	cl_nolerp;
extern	cvar_t	cl_nolerp_netquake;
extern	cvar_t	r_torch;
extern  cvar_t r_shadows;
extern	cvar_t	r_showbboxes;
extern	cvar_t	r_showhull;
extern	cvar_t	r_showhull_maxdist;	//nettest Patch 69: cull hull viz beyond this many units from the view (0=unlimited)
extern	cvar_t gl_simpleitems;
float r_blobshadows;

extern	cvar_t	cl_gibfilter, cl_deadbodyfilter;
extern int cl_playerindex;
static qboolean cl_expandvisents;

extern world_t csqc_world;

static struct predicted_player
{
	int flags;
	qboolean active;
	vec3_t origin;	// predicted origin

	vec3_t	oldo;
	vec3_t	olda;
	vec3_t	oldv;
	qboolean predict;
	player_state_t *oldstate;
} predicted_players[MAX_CLIENTS];

static void CL_LerpNetFrameState(framestate_t *fs, lerpents_t *le, model_t *model);
void CL_PlayerFrameUpdated(player_state_t *plstate, entity_state_t *state, int sequence);
void CL_AckedInputFrame(int inseq, int outseq, qboolean worldstateokay);


extern int cl_playerindex, cl_h_playerindex, cl_rocketindex, cl_grenadeindex, cl_gib1index, cl_gib2index, cl_gib3index;

qboolean CL_FilterModelindex(int modelindex, int frame)
{
	if (modelindex == cl_playerindex)
	{
		if (cl_deadbodyfilter.ival == 2)
		{
			if (frame >= 41 && frame <= 102)
				return true;
		}
		else if (cl_deadbodyfilter.ival)
		{
			if (frame == 49 || frame == 60 || frame == 69 || frame == 84 || frame == 93 || frame == 102)
				return true;
		}
	}

	if (cl_gibfilter.ival && (
			modelindex == cl_h_playerindex ||
			modelindex == cl_gib1index ||
			modelindex == cl_gib2index ||
			modelindex == cl_gib3index))
		return true;
	return false;
}


static void *AllocateBoneSpace(packet_entities_t *pack, unsigned char bonecount, unsigned int *allocationpos)
{
	size_t space = bonecount * sizeof(short)*7;
	void *r;
	if (pack->bonedatacur + space > pack->bonedatamax)
	{	//expand the storage as needed. messy, but whatever.
		pack->bonedatamax = pack->bonedatacur + space;
		pack->bonedata = BZ_Realloc(pack->bonedata, pack->bonedatamax);
	}
	r = pack->bonedata + pack->bonedatacur;
	*allocationpos = pack->bonedatacur;
	pack->bonedatacur += space;
	return r;
}
void *GetBoneSpace(packet_entities_t *pack, unsigned int allocationpos)
{
	if (allocationpos >= pack->bonedatacur)
		return NULL;
	return pack->bonedata + allocationpos;
}

//============================================================

void CL_FreeDlights(void)
{
#ifdef RTLIGHTS
	int i;
	if (cl_dlights)
		for (i = 0; i < rtlights_max; i++)
		{
			if (cl_dlights[i].customstyle)
				Z_Free(cl_dlights[i].customstyle);
			if (cl_dlights[i].worldshadowmesh)
				SH_FreeShadowMesh(cl_dlights[i].worldshadowmesh);

#ifdef GLQUAKE
			if (cl_dlights[i].coronaocclusionquery)
				qglDeleteQueriesARB(1, &cl_dlights[i].coronaocclusionquery);
#endif
		}
#endif

	rtlights_max = cl_maxdlights = 0;
	BZ_Free(cl_dlights);
	cl_dlights = NULL;
}
void CL_InitDlights(void)
{
	CL_FreeDlights();
	rtlights_max = cl_maxdlights = RTL_FIRST;
	cl_dlights = BZ_Realloc(cl_dlights, sizeof(*cl_dlights)*cl_maxdlights);
	memset(cl_dlights, 0, sizeof(*cl_dlights)*cl_maxdlights);
}

void CL_CloneDlight(dlight_t *dl, dlight_t *src)
{
	char *customstyle = dl->customstyle;
	void *sm = dl->worldshadowmesh;
	unsigned int oq = dl->coronaocclusionquery;
	unsigned int oqr = (dl->key == src->key)?dl->coronaocclusionresult:false;
	memcpy (dl, src, sizeof(*dl));
	dl->coronaocclusionquery = oq;
	dl->coronaocclusionresult = oqr;
	dl->rebuildcache = true;
	dl->worldshadowmesh = sm;
	dl->customstyle = src->customstyle?Z_StrDup(src->customstyle):NULL;
	Z_Free(customstyle);
}
static void CL_ClearDlight(dlight_t *dl, int key, qboolean reused)
{
	void *sm = dl->worldshadowmesh;
	unsigned int oq = dl->coronaocclusionquery;
	unsigned int oqr = reused?dl->coronaocclusionresult:false;
	Z_Free(dl->customstyle);
	memset (dl, 0, sizeof(*dl));
	dl->coronaocclusionquery = oq;
	dl->coronaocclusionresult = oqr;
	dl->rebuildcache = true;
	dl->worldshadowmesh = sm;
	dl->axis[0][0] = 1;
	dl->axis[1][1] = 1;
	dl->axis[2][2] = 1;
	dl->key = key;
	dl->flags = LFLAG_DYNAMIC;
	dl->color[0] = 1;
	dl->color[1] = 1;
	dl->color[2] = 1;
	dl->corona = bound(0, 1 * 0.25, 1);
	dl->coronascale = bound(0, r_flashblendscale.value, 1);
	dl->style = -1;
#ifdef RTLIGHTS
	dl->lightcolourscales[0] = r_shadow_realtime_dlight_ambient.value;
	dl->lightcolourscales[1] = r_shadow_realtime_dlight_diffuse.value;
	dl->lightcolourscales[2] = r_shadow_realtime_dlight_specular.value;
#endif
//	if (r_shadow_realtime_dlight_shadowmap.value)
//		dl->flags |= LFLAG_SHADOWMAP;
}

dlight_t *CL_AllocSlight(void)
{
	dlight_t	*dl;
	int i;
	for (i = RTL_FIRST; i < rtlights_max; i++)
	{
		if (cl_dlights[i].radius <= 0)
			break;
	}
	if (i == rtlights_max)
	{
		if (rtlights_max == cl_maxdlights)
		{
			cl_maxdlights = rtlights_max+8;
			cl_dlights = BZ_Realloc(cl_dlights, sizeof(*cl_dlights)*cl_maxdlights);
			memset(&cl_dlights[rtlights_max], 0, sizeof(*cl_dlights)*(cl_maxdlights-rtlights_max));
		}
		i = rtlights_max++;
	}
	dl = &cl_dlights[i];

	CL_ClearDlight(dl, 0, false);
	dl->flags = LFLAG_REALTIMEMODE;
	dl->corona = 0;
	return dl;
}

/*
===============
CL_AllocDlight

===============
*/
dlight_t *CL_AllocDlight (int key)
{
	int		i;
	dlight_t	*dl;

// first look for an exact key match
	if (key)
	{
		dl = cl_dlights+rtlights_first;
		for (i=rtlights_first ; i<RTL_FIRST ; i++, dl++)
		{
			if (dl->key == key)
			{
				CL_ClearDlight(dl, key, true);
				return dl;
			}
		}
	}

	//default to the first
	dl = &cl_dlights[rtlights_first?rtlights_first-1:0];
	//try and find one that is free
	for (i=RTL_FIRST; i > rtlights_first && i > 0; )
	{
		i--;
		if (!cl_dlights[i].radius)
		{
			dl = &cl_dlights[i];
			break;
		}
	}
	if (rtlights_first > dl - cl_dlights)
		rtlights_first = dl - cl_dlights;

	CL_ClearDlight(dl, key, false);
	return dl;
}

dlight_t *CL_AllocDlightOrg (int keyidx, vec3_t keyorg)
{
	int		i;
	dlight_t	*dl;

// first look for an exact key match
	dl = cl_dlights+rtlights_first;
	for (i=rtlights_first ; i<RTL_FIRST ; i++, dl++)
	{
		if (dl->key == keyidx && VectorCompare(dl->origin, keyorg))
		{
			CL_ClearDlight(dl, keyidx, true);
			VectorCopy(keyorg, dl->origin);
			return dl;
		}
	}

	//default to the first
	dl = &cl_dlights[rtlights_first?rtlights_first-1:0];
	//try and find one that is free
	for (i=RTL_FIRST; i > rtlights_first && i > 0; )
	{
		i--;
		if (!cl_dlights[i].radius)
		{
			dl = &cl_dlights[i];
			break;
		}
	}
	if (rtlights_first > dl - cl_dlights)
		rtlights_first = dl - cl_dlights;

	CL_ClearDlight(dl, keyidx, false);
	VectorCopy(keyorg, dl->origin);
	return dl;
}


/*
===============
CL_NewDlight
===============
*/
dlight_t *CL_NewDlight (int key, const vec3_t org, float radius, float time,
				   float r, float g, float b)
{
	dlight_t	*dl;

	dl = CL_AllocDlight (key);
	VectorCopy(org, dl->origin);
	dl->radius = radius;
	dl->die = cl.time + time;
	dl->color[0] = r;
	dl->color[1] = g;
	dl->color[2] = b;

	return dl;
}


/*
===============
CL_DecayLights

===============
*/
void CL_DecayLights (void)
{
	int			i;
	dlight_t	*dl;
	float frametime = host_frametime;

	if (cl.paused)	//DON'T DO IT!!!
		frametime = 0;

	dl = cl_dlights+rtlights_first;
	for (i=rtlights_first ; i<RTL_FIRST ; i++, dl++)
	{
		if (!dl->radius)
		{
			continue;
		}

		if (!dl->die)
		{
			continue;
		}

		if (dl->die < (float)cl.time)
		{
			if (i==rtlights_first)
				rtlights_first++;
			dl->radius = 0;
			continue;
		}

		if (r_dynamic.ival == 2)
		{	//don't decay quite so fast, this should aproximate winquake a bit better.
			dl->die -= frametime * 0.5;
			dl->radius -= frametime*dl->decay * 0.5;
		}
		else
			dl->radius -= frametime*dl->decay;
		if (dl->radius < 0)
		{
			if (i==rtlights_first)
				rtlights_first++;
			dl->radius = 0;
			continue;
		}

		if (dl->channelfade[0])
		{
			dl->color[0] -= frametime*dl->channelfade[0];
			if (dl->color[0] < 0)
				dl->color[0] = 0;
		}

		if (dl->channelfade[1])
		{
			dl->color[1] -= frametime*dl->channelfade[1];
			if (dl->color[1] < 0)
				dl->color[1] = 0;
		}

		if (dl->channelfade[2])
		{
			dl->color[2] -= frametime*dl->channelfade[2];
			if (dl->color[2] < 0)
				dl->color[2] = 0;
		}
	}
}


/*
=========================================================================

PACKET ENTITY PARSING / LINKING

=========================================================================
*/

/*
==================
CL_ParseDelta

Can go from either a baseline or a previous packet_entity
==================
*/
//int	bitcounts[32];	/// just for protocol profiling
void CLQW_ParseDelta (entity_state_t *from, entity_state_t *to, int bits)
{
	int			i;
#ifdef PROTOCOLEXTENSIONS
	int morebits=0;
#endif

	// set everything to the state we are delta'ing from
	*to = *from;

	to->number = bits & 511;
	to->sequence = cls.netchan.incoming_sequence;
	bits &= ~511;

	if (bits & U_MOREBITS)
	{	// read in the low order bits
		i = MSG_ReadByte ();
		bits |= i;
	}

	// count the bits for net profiling
//	for (i=0 ; i<16 ; i++)
//		if (bits&(1<<i))
//			bitcounts[i]++;

#ifdef PROTOCOLEXTENSIONS
	if ((bits & U_EVENMORE) && (cls.fteprotocolextensions & (PEXT_SCALE|PEXT_TRANS|PEXT_FATNESS|PEXT_HEXEN2|PEXT_COLOURMOD|PEXT_DPFLAGS|PEXT_MODELDBL|PEXT_ENTITYDBL|PEXT_ENTITYDBL2)))
		morebits = MSG_ReadByte ();
	if (morebits & U_YETMORE)
		morebits |= MSG_ReadByte()<<8;
#endif

	if ((morebits & U_ENTITYDBL) && (cls.fteprotocolextensions & PEXT_ENTITYDBL))
		to->number += 512;
	if ((morebits & U_ENTITYDBL2) && (cls.fteprotocolextensions & PEXT_ENTITYDBL2))
		to->number += 1024;

	if (bits & U_MODEL)
	{
		to->modelindex = MSG_ReadByte ();
		if (morebits & U_MODELDBL && (cls.fteprotocolextensions & PEXT_MODELDBL))
			to->modelindex += 256;
	}
	else if (morebits & U_MODELDBL && (cls.fteprotocolextensions & PEXT_MODELDBL))
		to->modelindex = MSG_ReadShort();

	if (bits & U_FRAME)
		to->frame = MSG_ReadByte ();

	if (bits & U_COLORMAP)
		to->colormap = MSG_ReadByte();

	if (bits & U_SKIN)
	{
		to->skinnum = MSG_ReadByte();
		if (to->skinnum >= 256-32) /*final 32 skins are taken as a content value instead*/
			to->skinnum = (char)to->skinnum;
	}

	if (bits & U_EFFECTS)
		to->effects = (to->effects&0xff00)|MSG_ReadByte();

	if (bits & U_ORIGIN1)
	{
		if (cls.ezprotocolextensions1 & EZPEXT1_FLOATENTCOORDS)
			to->origin[0] = MSG_ReadCoordFloat ();
		else
			to->origin[0] = MSG_ReadCoord ();
	}

	if (bits & U_ANGLE1)
		to->angles[0] = MSG_ReadAngle ();

	if (bits & U_ORIGIN2)
	{
		if (cls.ezprotocolextensions1 & EZPEXT1_FLOATENTCOORDS)
			to->origin[1] = MSG_ReadCoordFloat ();
		else
			to->origin[1] = MSG_ReadCoord ();
	}

	if (bits & U_ANGLE2)
		to->angles[1] = MSG_ReadAngle ();

	if (bits & U_ORIGIN3)
	{
		if (cls.ezprotocolextensions1 & EZPEXT1_FLOATENTCOORDS)
			to->origin[2] = MSG_ReadCoordFloat ();
		else
			to->origin[2] = MSG_ReadCoord ();
	}

	if (bits & U_ANGLE3)
		to->angles[2] = MSG_ReadAngle ();

	to->solidsize = ES_SOLID_BSP;
	if (bits & U_SOLID)
	{
		//doesn't mean anything in vanilla. solidity is infered instead.

	}

#ifdef PEXT_SCALE
	if ((morebits & U_SCALE) && (cls.fteprotocolextensions & PEXT_SCALE))
		to->scale = MSG_ReadByte();
#endif
#ifdef PEXT_TRANS
	if ((morebits & U_TRANS) && (cls.fteprotocolextensions & PEXT_TRANS))
		to->trans = MSG_ReadByte();
#endif
#ifdef PEXT_FATNESS
	if ((morebits & U_FATNESS) && (cls.fteprotocolextensions & PEXT_FATNESS))
		to->fatness = MSG_ReadChar();
#endif

	if ((morebits & U_DRAWFLAGS) && (cls.fteprotocolextensions & PEXT_HEXEN2))
		to->hexen2flags = MSG_ReadByte();
	if ((morebits & U_ABSLIGHT) && (cls.fteprotocolextensions & PEXT_HEXEN2))
		to->abslight = MSG_ReadByte();

	if ((morebits & U_COLOURMOD) && (cls.fteprotocolextensions & PEXT_COLOURMOD))
	{
		to->colormod[0] = MSG_ReadByte();
		to->colormod[1] = MSG_ReadByte();
		to->colormod[2] = MSG_ReadByte();
	}

	if (morebits & U_DPFLAGS)// && cls.fteprotocolextensions & PEXT_DPFLAGS)
	{
		// these are bits for the 'flags' field of the entity_state_t

		i = MSG_ReadByte();
		to->dpflags = i;
	}
	if (!(cls.fteprotocolextensions & PEXT_DPFLAGS))
	{
		if (to->frame)
			to->dpflags |= RENDER_STEP;
	}
	if (morebits & U_TAGINFO)
	{
		to->tagentity = MSG_ReadShort();
		to->tagindex = MSG_ReadShort();
	}
	if (morebits & U_LIGHT)
	{
		to->light[0] = MSG_ReadShort();
		to->light[1] = MSG_ReadShort();
		to->light[2] = MSG_ReadShort();
		to->light[3] = MSG_ReadShort();
		to->lightstyle = MSG_ReadByte();
		to->lightpflags = MSG_ReadByte();
	}

	if (morebits & U_EFFECTS16)
		to->effects = (to->effects&0x00ff)|(MSG_ReadByte()<<8);
}


/*
=================
FlushEntityPacket
=================
*/
void FlushEntityPacket (void)
{
	int			word;
	entity_state_t	olde, newe;

	Con_DPrintf ("FlushEntityPacket\n");

	memset (&olde, 0, sizeof(olde));

	if ((cl.validsequence&UPDATE_MASK) == (cls.netchan.incoming_sequence&UPDATE_MASK))
		cl.validsequence = 0;		// last-known-good sequence is becoming invalid.
	cl.inframes[cls.netchan.incoming_sequence&UPDATE_MASK].invalid = true;

	// read it all, but ignore it
	while (1)
	{
		word = (unsigned short)MSG_ReadShort ();
		if (msg_badread)
		{	// something didn't parse right...
			Host_EndGame ("msg_badread in packetentities");
			return;
		}

		if (!word)
			break;	// done

		CLQW_ParseDelta (&olde, &newe, word);
	}
}

/*
FTESurf Patch 270 -- per-modelindex count of RECEIVED entity deltas.

The public-lobby design (sv_lobby.qc) rests on one claim that has to be
measurable FROM THE CLIENT: an avatar that is a non-client entity moved at
lobby_av_rate Hz costs lobby_av_rate updates a second, and not the 66.7 that
SVFTE_DeltaCalcBits (sv_ents.c:998-1006) forces onto a moving PLAYER edict with
delta compression deliberately bypassed.  Getting that wrong is a 4.5x
bandwidth error that looks perfectly fine on a LAN with two clients and falls
over at 32.  It needs a number, not an impression.

Nothing already in the engine answers it:
  - cl_shownet 3 prints a line per update (line 640 below).  Correct, and
    unreadable -- which is what prompted this.
  - r_netgraph 2 -> CL_ShowTrafficUsage (cl_parse.c:10207) gives
    svc_fte_updateentities BYTES/sec, with no per-model breakdown.
  - CSQC getentity() exposes no sequence or update field; the GE_ list ends at
    GE_TRAILEFFECTNUM (pr_common.h:1022-1059) and the default case prints
    "field is not supported".
  - deltalisten() (#371) looks like the answer and is not.  Its callback is
    dispatched from CL_LinkPacketEntities (cl_ents.c:5352), a per-RENDERED-FRAME
    walk over cl.currentpackentities, so counting invocations measures framerate
    times entity count -- it would have read ~500 for a 15 Hz avatar and looked
    like a catastrophic bandwidth bug.

CLFTE_ReadDelta is the one function that runs exactly once per received delta.
64 KB of counters (MAX_PRECACHE_MODELS is 16384, bothdefs.h:933) matches what
pr_csqc.c:5742-5743 already spends on deltafunction[]/deltaflags[].
*/
unsigned int cl_deltacount[MAX_PRECACHE_MODELS];

// P2455: a copied entity and a delta carrying the same coordinates look alike after decoding.
static struct { int frame, entnum, mask; } cl_pred_delta[UPDATE_BACKUP][MAX_SPLITS];

int CL_PredictionOriginMask(int frame, int seat, int entnum)
{
	int slot = frame & UPDATE_MASK;
	if (entnum < 1 || entnum > MAX_CLIENTS || cl_pred_delta[slot][seat].frame != frame ||
		cl_pred_delta[slot][seat].entnum != entnum)
		return -1;
	return cl_pred_delta[slot][seat].mask;
}

void CL_ClearDeltaCounts(void)
{
	memset(cl_pred_delta, 0, sizeof(cl_pred_delta));
	memset(cl_deltacount, 0, sizeof(cl_deltacount));
}

unsigned int CL_GetDeltaCount(unsigned int modelindex)
{
	if (modelindex >= MAX_PRECACHE_MODELS)
		return 0;
	return cl_deltacount[modelindex];
}

void CLFTE_ReadDelta(unsigned int entnum, entity_state_t *news, entity_state_t *olds, entity_state_t *baseline, packet_entities_t *newp, packet_entities_t *oldp)
{
	unsigned int predbits = 0;
	unsigned int bits;

	bits = MSG_ReadByte();
	if (bits & UF_EXTEND1)
		bits |= MSG_ReadByte()<<8;
	if (bits & UF_EXTEND2)
		bits |= MSG_ReadByte()<<16;
	if (bits & UF_EXTEND3)
		bits |= MSG_ReadByte()<<24;
	if (bits & UF_EXTEND4)
		Host_EndGame("ent update bit %#x\n", UF_EXTEND4);

	if (cl_shownet.ival >= 3)
		Con_Printf("%3i:     Update %4i 0x%x\n", MSG_GetReadCount(), entnum, bits);

	if (bits & UF_RESET)
	{
//		Con_Printf("%3i: Reset %i @ %i\n", msg_readcount, entnum, cls.netchan.incoming_sequence);
		*news = *baseline;
	}
	else if (!olds)
	{
		/*reset got lost, probably the data will be filled in later - FIXME: we should probably ignore this entity*/
		Con_DPrintf("New entity %i without reset\n", entnum);
		*news = nullentitystate;
//		*news = *baseline;
	}
	else
		*news = *olds;
	news->number = entnum;
	news->sequence = cls.netchan.incoming_sequence;
	
	if (bits & UF_FRAME)
	{
		if (cls.fteprotocolextensions2 & PEXT2_LERPTIME)
			news->frame = MSG_ReadULEB128();
		else
		{
			if (bits & UF_16BIT_LERPTIME)
				news->frame = MSG_ReadShort();
			else
				news->frame = MSG_ReadByte();
		}
	}

	if (cls.ezprotocolextensions1 & EZPEXT1_FLOATENTCOORDS)
	{
		if (bits & UF_ORIGINXY)
		{
			news->origin[0] = MSG_ReadFloat();
			news->origin[1] = MSG_ReadFloat();
		}
		if (bits & UF_ORIGINZ)
			news->origin[2] = MSG_ReadFloat();
	}
	else
	{
		if (bits & UF_ORIGINXY)
		{
			news->origin[0] = MSG_ReadCoord();
			news->origin[1] = MSG_ReadCoord();
		}
		if (bits & UF_ORIGINZ)
			news->origin[2] = MSG_ReadCoord();
	}

	if ((bits & UF_PREDINFO) && !(cls.fteprotocolextensions2 & PEXT2_PREDINFO))
	{
		/*predicted stuff gets more precise angles*/
		if (bits & UF_ANGLESXZ)
		{
			news->angles[0] = MSG_ReadAngle16();
			news->angles[2] = MSG_ReadAngle16();
		}
		if (bits & UF_ANGLESY)
			news->angles[1] = MSG_ReadAngle16();
	}
	else
	{
		if (bits & UF_ANGLESXZ)
		{
			news->angles[0] = MSG_ReadAngle();
			news->angles[2] = MSG_ReadAngle();
		}
		if (bits & UF_ANGLESY)
			news->angles[1] = MSG_ReadAngle();
	}

	if (cls.fteprotocolextensions2 & PEXT2_LERPTIME)
	{
		if (bits & UF_16BIT_LERPTIME)
			news->lerpend = cl.gametime + MSG_ReadULEB128()*(1/1000.0);	//most things will animate at 100ms, so this will usually fit a single byte, without capping out.
		if (bits & UF_EFFECTS)
			news->effects = MSG_ReadULEB128();
		if (bits & UF_EFFECTS2_OLD)
			Host_EndGame("Received unexpected (redefined) bit %#x\n", UF_EFFECTS2_OLD);
	}
	else
	{
		if ((bits & (UF_EFFECTS | UF_EFFECTS2_OLD)) == (UF_EFFECTS | UF_EFFECTS2_OLD))
			news->effects = MSG_ReadLong();
		else if (bits & UF_EFFECTS2_OLD)
			news->effects = (unsigned short)MSG_ReadShort();
		else if (bits & UF_EFFECTS)
			news->effects = MSG_ReadByte();
	}

	news->u.q1.movement[0] = 0;
	news->u.q1.movement[1] = 0;
	news->u.q1.movement[2] = 0;
	news->u.q1.velocity[0] = 0;
	news->u.q1.velocity[1] = 0;
	news->u.q1.velocity[2] = 0;
	VectorClear(news->u.q1.exactvelocity);
	if (bits & UF_PREDINFO)
	{
		predbits = MSG_ReadByte();

		if (predbits & UFP_FORWARD)
			news->u.q1.movement[0] = MSG_ReadShort();
		else
			news->u.q1.movement[0] = 0;
		if (predbits & UFP_SIDE)
			news->u.q1.movement[1] = MSG_ReadShort();
		else
			news->u.q1.movement[1] = 0;
		if (predbits & UFP_UP)
			news->u.q1.movement[2] = MSG_ReadShort();
		else
			news->u.q1.movement[2] = 0;
		if (predbits & UFP_MOVETYPE)
			news->u.q1.pmovetype = MSG_ReadByte();
		if (predbits & UFP_VELOCITYXY)
		{	/*FTESurf: must mirror SV_WriteEntityState's width exactly*/
			if (cls.fteprotocolextensions2 & PEXT2_EXACTVELOCITY)
			{
				news->u.q1.exactvelocity[0] = MSG_ReadFloat();
				news->u.q1.exactvelocity[1] = MSG_ReadFloat();
			}
			else if (cls.fteprotocolextensions2 & PEXT2_BIGVELOCITY)
			{
				news->u.q1.velocity[0] = MSG_ReadLong();
				news->u.q1.velocity[1] = MSG_ReadLong();
			}
			else
			{
				news->u.q1.velocity[0] = MSG_ReadShort();
				news->u.q1.velocity[1] = MSG_ReadShort();
			}
		}
		else
		{
			news->u.q1.velocity[0] = 0;
			news->u.q1.velocity[1] = 0;
		}
		if (predbits & UFP_VELOCITYZ)
		{
			if (cls.fteprotocolextensions2 & PEXT2_EXACTVELOCITY)
				news->u.q1.exactvelocity[2] = MSG_ReadFloat();
			else if (cls.fteprotocolextensions2 & PEXT2_BIGVELOCITY)
				news->u.q1.velocity[2] = MSG_ReadLong();
			else
				news->u.q1.velocity[2] = MSG_ReadShort();
		}
		else
			news->u.q1.velocity[2] = 0;
		if (cls.fteprotocolextensions2 & PEXT2_EXACTVELOCITY)
		{	//P2970: the 1/8 field follows, for whatever still reads it
			int k;
			for (k = 0; k < 3; k++)
			{
				if (!isfinite(news->u.q1.exactvelocity[k]))
					news->u.q1.exactvelocity[k] = 0;
				news->u.q1.velocity[k] = (int)bound(-1073741824.0f, news->u.q1.exactvelocity[k] * 8, 1073741824.0f);
			}
		}
		else
			VectorScale(news->u.q1.velocity, 1/8.0f, news->u.q1.exactvelocity);
		if (predbits & UFP_MSEC)
			news->u.q1.msec = MSG_ReadByte();
		else
			news->u.q1.msec = 0;

		if (cls.fteprotocolextensions2 & PEXT2_PREDINFO)
		{
			if (predbits & UFP_VIEWANGLE)
			{
				if (bits & UF_ANGLESXZ)
				{
					news->u.q1.vangle[0] = MSG_ReadShort();
					news->u.q1.vangle[2] = MSG_ReadShort();
				}
				if (bits & UF_ANGLESY)
					news->u.q1.vangle[1] = MSG_ReadShort();
			}
		}
		else
		{
			if (predbits & UFP_WEAPONFRAME_OLD)
			{
				news->u.q1.weaponframe = MSG_ReadByte();
				if (news->u.q1.weaponframe & 0x80)
					news->u.q1.weaponframe = (news->u.q1.weaponframe & 127) | (MSG_ReadByte()<<7);
			}
		}
	}
	else
	{
		news->u.q1.msec = 0;
	}

	if (!(predbits & UFP_VIEWANGLE) || !(cls.fteprotocolextensions2 & PEXT2_PREDINFO))
	{
		if (bits & UF_ANGLESXZ)
			news->u.q1.vangle[0] = ANGLE2SHORT(news->angles[0] * ((bits & UF_PREDINFO)?-3:-1));
		if (bits & UF_ANGLESY)
			news->u.q1.vangle[1] = ANGLE2SHORT(news->angles[1]);
		if (bits & UF_ANGLESXZ)
			news->u.q1.vangle[2] = ANGLE2SHORT(news->angles[2]);
	}

	if (bits & UF_MODEL)
	{
		if (cls.fteprotocolextensions2 & PEXT2_LERPTIME)
			news->modelindex = MSG_ReadULEB128();
		else
		{
			if (bits & UF_16BIT_LERPTIME)
				news->modelindex = MSG_ReadShort();
			else
				news->modelindex = MSG_ReadByte();
		}
	}
	if (bits & UF_SKIN)
	{
		if (cls.fteprotocolextensions2 & PEXT2_LERPTIME)
			news->skinnum = MSG_ReadULEB128()-64;	//biased for content overrides
		else
		{
			if (bits & UF_16BIT_LERPTIME)
				news->skinnum = MSG_ReadShort();
			else
				news->skinnum = MSG_ReadByte();
		}
	}
	if (bits & UF_COLORMAP)
	{
		if (cls.fteprotocolextensions2 & PEXT2_LERPTIME)
			news->colormap = MSG_ReadULEB128();
		else
			news->colormap = MSG_ReadByte();
	}

	if (bits & UF_SOLID)
	{
		if (cls.fteprotocolextensions2 & PEXT2_NEWSIZEENCODING)
		{
			qbyte enc = MSG_ReadByte();
			if (enc == 0)
				news->solidsize = ES_SOLID_NOT;
			else if (enc == 1)
				news->solidsize = ES_SOLID_BSP;
			else if (enc == 2)
				news->solidsize = ES_SOLID_HULL1;
			else if (enc == 3)
				news->solidsize = ES_SOLID_HULL2;
			else if (enc == 16)
				news->solidsize = MSG_ReadSize16(&net_message);
			else if (enc == 32)
				news->solidsize = MSG_ReadLong();
			else
				Sys_Error("Solid+Size encoding not known");
		}
		else
			news->solidsize = MSG_ReadSize16(&net_message);
	}

	if (bits & UF_FLAGS)
	{
		if (cls.fteprotocolextensions2 & PEXT2_LERPTIME)
			news->dpflags = MSG_ReadULEB128();
		else
			news->dpflags = MSG_ReadByte();
	}

	if (bits & UF_ALPHA)
		news->trans = MSG_ReadByte();
	if (bits & UF_SCALE)
		news->scale = MSG_ReadByte();
	if (bits & UF_BONEDATA)
	{
		unsigned char fl = MSG_ReadByte();
		if (fl & 0x80)
		{
			//this is NOT finalized
			short *bonedata;
			int i;
			news->bonecount = MSG_ReadByte();
			bonedata = AllocateBoneSpace(newp, news->bonecount, &news->boneoffset);
			for (i = 0; i < news->bonecount*7; i++)
				bonedata[i] = MSG_ReadShort();
		}
		else
			news->bonecount = 0;	//oo, it went away.
		if (fl & 0x40)
		{
			if (cls.fteprotocolextensions2 & PEXT2_LERPTIME)
			{
				news->basebone = MSG_ReadULEB128();
				news->baseframe = MSG_ReadULEB128();
			}
			else
			{
				news->basebone = MSG_ReadByte();
				news->baseframe = MSG_ReadShort();
			}
		}
		else
		{
			news->basebone = 0;
			news->baseframe = 0;
		}
		//nettest Patch 125: HL bone controllers.  The server only ever sets 0x20
		//for a client that negotiated PEXT2_BONECONTROLS, so an old client still
		//reaches the Host_EndGame below exactly as before - which is what keeps
		//old demos replayable.
		if (fl & 0x20)
		{
			news->bonecontrol[0] = MSG_ReadShort();
			news->bonecontrol[1] = MSG_ReadShort();
			news->bonecontrol[2] = MSG_ReadShort();
			news->bonecontrol[3] = MSG_ReadShort();
			news->bonecontrol[4] = MSG_ReadShort();
		}
		else
		{
			news->bonecontrol[0] = news->bonecontrol[1] = news->bonecontrol[2] =
			news->bonecontrol[3] = news->bonecontrol[4] = 0;
		}

		//nettest Patch 131: the HL bodygroup.  Absent means zero, matching the
		//writer, which only sets the bit for a non-zero value - so a barney who
		//holsters his gun again is one byte cheaper than one who keeps it out.
		if (fl & 0x10)
			news->bodygroup = MSG_ReadByte();
		else
			news->bodygroup = 0;

		//nettest Patch 155: the playback rate, biased so that absent == 0 ==
		//normal speed.  The writer only sets the bit for a non-zero biased
		//value, so an entity that stops reversing costs two bytes once and then
		//nothing.
		if (fl & 0x08)
			news->animrate = MSG_ReadShort();
		else
			news->animrate = 0;

		//fixme: basebone, baseframe, etc.
		//0x07, not 0x0f: 0x08 is the playback-rate bit above, as 0x10 is the
		//bodygroup's.  Leaving a newly used bit in this mask would make the new
		//extension end the game on its first use.
		if (fl & 0x07)
			Host_EndGame("unsupported entity delta info\n");
	}
	else if (news->bonecount)
	{	//still has bone data from the previous frame.
		short *bonedata = AllocateBoneSpace(newp, news->bonecount, &news->boneoffset);
		memcpy(bonedata, oldp->bonedata+olds->boneoffset, sizeof(short)*7*news->bonecount);
	}

	if (bits & UF_DRAWFLAGS)
	{
		news->hexen2flags = MSG_ReadByte();
		if ((news->hexen2flags & MLS_MASK) >= MLS_ADDLIGHT)
			news->abslight = MSG_ReadByte();
		else
			news->abslight = 0;
	}
	if (bits & UF_TAGINFO)
	{
		news->tagentity = MSGCL_ReadEntity();
		if (cls.fteprotocolextensions2 & PEXT2_LERPTIME)
			news->tagindex = MSG_ReadULEB128()-1;	//biased for q3-like portals.
		else
		{
			news->tagindex = MSG_ReadByte();
			if (news->tagindex == 0xff)
				news->tagindex = ~0;
		}
	}
	if (bits & UF_LIGHT)
	{
		news->light[0] = MSG_ReadShort();
		news->light[1] = MSG_ReadShort();
		news->light[2] = MSG_ReadShort();
		news->light[3] = MSG_ReadShort();
		if (cls.fteprotocolextensions2 & PEXT2_LERPTIME)
			news->lightstyle = MSG_ReadULEB128();
		else
			news->lightstyle = MSG_ReadByte();
		news->lightpflags = MSG_ReadByte();
	}
	if (bits & UF_TRAILEFFECT)
	{
		if (cls.fteprotocolextensions2 & PEXT2_LERPTIME)
		{
			news->u.q1.traileffectnum = MSG_ReadULEB128();
			news->u.q1.emiteffectnum = MSG_ReadULEB128();
		}
		else
		{
			unsigned short s;
			s = MSG_ReadShort();
			news->u.q1.traileffectnum = s & 0x3fff;
			if (s & 0x8000)
				news->u.q1.emiteffectnum = MSG_ReadShort() & 0x3fff;
			else
				news->u.q1.emiteffectnum = 0;
		}

		if (news->u.q1.traileffectnum >= countof(cl.particle_ssprecache))
			news->u.q1.traileffectnum = 0;
		if (news->u.q1.emiteffectnum >= countof(cl.particle_ssprecache))
			news->u.q1.emiteffectnum = 0;
	}

	if (bits & UF_COLORMOD)
	{
		news->colormod[0] = MSG_ReadByte();
		news->colormod[1] = MSG_ReadByte();
		news->colormod[2] = MSG_ReadByte();
	}
	if (bits & UF_GLOW)
	{
		news->glowsize = MSG_ReadByte();
		news->glowcolour = MSG_ReadByte();
		news->glowmod[0] = MSG_ReadByte();
		news->glowmod[1] = MSG_ReadByte();
		news->glowmod[2] = MSG_ReadByte();
	}
	if (bits & UF_FATNESS)
		news->fatness = MSG_ReadByte();
	if (bits & UF_MODELINDEX2)
	{
		if (cls.fteprotocolextensions2 & PEXT2_LERPTIME)
			news->modelindex2 = MSG_ReadULEB128();
		else
		{
			if (bits & UF_16BIT_LERPTIME)
				news->modelindex2 = MSG_ReadShort();
			else
				news->modelindex2 = MSG_ReadByte();
		}
	}
	if (bits & UF_GRAVITYDIR)
	{
		news->u.q1.gravitydir[0] = MSG_ReadByte();
		news->u.q1.gravitydir[1] = MSG_ReadByte();
	}
	if (bits & UF_UNUSED1)
	{
		Host_EndGame("ent update bit %#x\n", UF_UNUSED1);
	}

	//FTESurf Patch 270.  Counted at the END of the function on purpose:
	//news->modelindex is not final until UF_MODEL has been parsed above, so
	//incrementing next to the cl_shownet line at the top would attribute every
	//update to the entity's PREVIOUS model -- and a lobby avatar changes model
	//on every duck (sv_lobby.qc, Lobby_AvatarPose), so the whole duck swap
	//would land in the wrong bucket.
	//
	//newp is NULL only when CLFTE_ParseBaseline (just below) borrows this
	//function to read a spawn baseline.  A baseline is not a received update
	//and counting it would put a spike on every map load.
	if (newp && news->modelindex < MAX_PRECACHE_MODELS)
		cl_deltacount[news->modelindex]++;
	if (newp && entnum <= MAX_CLIENTS)
	{
		unsigned int seat, slot = cls.netchan.incoming_sequence & UPDATE_MASK;
		for (seat = 0; seat < cl.splitclients; seat++)
			if (cl_pred_delta[slot][seat].entnum == (int)entnum)
				cl_pred_delta[slot][seat].mask = 4 | ((bits & UF_ORIGINXY) ? 1 : 0) |
					((bits & UF_ORIGINZ) ? 2 : 0) | ((bits & UF_RESET) ? 8 : 0);
	}
}

void CLFTE_ParseBaseline(entity_state_t *es, qboolean numberisimportant)
{
	int entnum = 0;
	if (numberisimportant)
		entnum = MSGCL_ReadEntity();
	CLFTE_ReadDelta(entnum, es, &nullentitystate, &nullentitystate, NULL, NULL);
}


void CL_PredictEntityMovement(entity_state_t *estate, float age);

/*
Note: strictly speaking, you don't need multiple frames, just two and flip between them.
FTE retains the full 64 frames because its interpolation will go multiple packets back in time to cover packet loss.
*/
void CLFTE_ParseEntities(void)
{
	int			oldpacket, newpacket;
	packet_entities_t	*oldp, *newp, nullp;
	entity_state_t *news, *olds;
	unsigned int newnum, oldnum;
	int			oldindex;
	qboolean	isvalid = false;
	qboolean removeflag;
	int inputframe = cls.netchan.incoming_sequence;
	unsigned int seat;
#if defined(QUAKESTATS) || defined(NQPROT)
	int i;
#endif

//	int i;
//	for (i = cl.validsequence+1; i < cls.netchan.incoming_sequence; i++)
//	{
//		Con_Printf("CL: Dropped %i\n", i);
//	}

	if (cls.demoplayback == DPB_MVD)
	{
		cls.netchan.incoming_sequence++;
		cls.netchan.incoming_acknowledged++;
	}
#ifdef NQPROT
	else if (cls.protocol == CP_NETQUAKE)
	{
		cls.netchan.incoming_sequence++;
		cl.last_servermessage = realtime;
		if (cls.fteprotocolextensions2 & PEXT2_PREDINFO)
		{
			inputframe = (unsigned short)MSG_ReadShort();
			inputframe = (cl.movesequence&0xffff0000) | inputframe;
			if (inputframe > cl.movesequence)
				inputframe -= 0x00010000;	//err, if its in the future then cl.movesequence must have wrapped.
		}
		else
			inputframe = cl.movesequence;

		if (cl.numackframes == sizeof(cl.ackframes)/sizeof(cl.ackframes[0]))
			cl.numackframes--;
		if (!cl.validsequence)
			cl.ackframes[cl.numackframes++] = -1;
		else
			cl.ackframes[cl.numackframes++] = cls.netchan.incoming_unreliable;

		{
			extern vec3_t demoangles;
			int fr = cls.netchan.incoming_sequence&UPDATE_MASK;
			for (i = 0; i < MAX_SPLITS; i++)
				cl.inframes[fr&UPDATE_MASK].packet_entities.fixangles[i] = false;
			if (cls.demoplayback)
			{
				cl.inframes[fr&UPDATE_MASK].packet_entities.fixangles[0] = 2;
				VectorCopy(demoangles, cl.inframes[fr&UPDATE_MASK].packet_entities.fixedangles[0]);
			}
		}

//		if (cl.validsequence != cls.netchan.incoming_sequence-1)
//			Con_Printf("CLIENT: Dropped a frame\n");
	}
#endif

	newpacket = cls.netchan.incoming_sequence&UPDATE_MASK;
	oldpacket = cl.validsequence&UPDATE_MASK;
	newp = &cl.inframes[newpacket].packet_entities;
	oldp = &cl.inframes[oldpacket].packet_entities;
	cl.inframes[newpacket].invalid = true;
	cl.inframes[newpacket].receivedtime = realtime;
	cl.inframes[newpacket].frameid = cls.netchan.incoming_sequence;
	for (seat = 0; seat < cl.splitclients; seat++)
	{
		cl_pred_delta[newpacket][seat].frame = cls.netchan.incoming_sequence;
		cl_pred_delta[newpacket][seat].entnum = cl.playerview[seat].playernum + 1;
		cl_pred_delta[newpacket][seat].mask = 0;	//no local entity delta in this snapshot yet
	}

#ifdef QUAKESTATS
	for (i = 0; i < cl.splitclients; i++)
	{
		cl.inframes[newpacket&UPDATE_MASK].packet_entities.punchangle[i][0] = cl.playerview[i].statsf[STAT_PUNCHANGLE_X];
		cl.inframes[newpacket&UPDATE_MASK].packet_entities.punchangle[i][1] = cl.playerview[i].statsf[STAT_PUNCHANGLE_Y];
		cl.inframes[newpacket&UPDATE_MASK].packet_entities.punchangle[i][2] = cl.playerview[i].statsf[STAT_PUNCHANGLE_Z];
		cl.inframes[newpacket&UPDATE_MASK].packet_entities.punchorigin[i][0] = cl.playerview[i].statsf[STAT_PUNCHVECTOR_X];
		cl.inframes[newpacket&UPDATE_MASK].packet_entities.punchorigin[i][1] = cl.playerview[i].statsf[STAT_PUNCHVECTOR_Y];
		cl.inframes[newpacket&UPDATE_MASK].packet_entities.punchorigin[i][2] = cl.playerview[i].statsf[STAT_PUNCHVECTOR_Z];
	}
#endif


	if (!cl.validsequence || cls.netchan.incoming_sequence-cl.validsequence >= UPDATE_BACKUP-1 || oldp == newp)
	{
		//yes, this results in a load of invalid packets for a while.
		//server is meant to notice and send a reset packet, which causes it to become valid again
		oldp = &nullp;
		oldp->num_entities = 0;
		oldp->max_entities = 0;
	}
	else
		isvalid = true;

	newp->servertime = MSG_ReadFloat();

	if (cl.gametime != newp->servertime)
	{
		cl.oldgametime = cl.gametime;
		cl.oldgametimemark = cl.gametimemark;
		cl.gametime = newp->servertime;
		cl.gametimemark = realtime;
	}

	/*clear all entities*/
	newp->num_entities = 0;
	newp->bonedatacur = 0;
	oldindex = 0;
	while(1)
	{
		//high bit means remove, second high bit means 22bit index
		newnum = (unsigned short)(short)MSG_ReadShort();
		removeflag = !!(newnum & 0x8000);
		if (newnum & 0x4000)
			newnum = (newnum & 0x3fff) | (MSG_ReadByte()<<14);
		else
			newnum &= ~0x8000;

		if ((!newnum && !removeflag) || msg_badread)
		{
			/*reached the end, don't forget old entities*/
			while(oldindex < oldp->num_entities)
			{
				if (newp->num_entities >= newp->max_entities)
				{
					newp->max_entities = newp->num_entities+1;
					newp->entities = BZ_Realloc(newp->entities, sizeof(entity_state_t)*newp->max_entities);
				}

				//copy it over
				news = &newp->entities[newp->num_entities++];
				olds = &oldp->entities[oldindex++];
				*news = *olds;
				if (news->bonecount)
				{	//still has bone data somehow.
					short *bonedata = AllocateBoneSpace(newp, news->bonecount, &news->boneoffset);
					memcpy(bonedata, oldp->bonedata+olds->boneoffset, sizeof(short)*7*news->bonecount);
				}
			}
			break;
		}

		oldnum = (oldindex >= oldp->num_entities) ? 0xffffffff : oldp->entities[oldindex].number;

		/*if we skipped some, then they were unchanged*/
		while (newnum > oldnum)
		{
			if (newp->num_entities >= newp->max_entities)
			{
				newp->max_entities = newp->num_entities+1;
				newp->entities = BZ_Realloc(newp->entities, sizeof(entity_state_t)*newp->max_entities);
			}

			//copy it over
			news = &newp->entities[newp->num_entities++];
			olds = &oldp->entities[oldindex++];
			*news = *olds;
			if (news->bonecount)
			{	//still has bone data somehow.
				short *bonedata = AllocateBoneSpace(newp, news->bonecount, &news->boneoffset);
				memcpy(bonedata, oldp->bonedata+olds->boneoffset, sizeof(short)*7*news->bonecount);
			}

			oldnum = (oldindex >= oldp->num_entities) ? 0xffffffff : oldp->entities[oldindex].number;
		}

		if (removeflag)
		{
			if (cl_shownet.ival >= 3)
				Con_Printf("%3i:     Remove %i @ %i\n", MSG_GetReadCount(), newnum, cls.netchan.incoming_sequence);

			if (!newnum)
			{
				/*removal of world - means forget all entities*/
				if (cl_shownet.ival >= 3)
					Con_Printf("%3i:     Reset all\n", MSG_GetReadCount());
				newp->num_entities = 0;
				oldp = &nullp;
				oldp->num_entities = 0;
				oldp->max_entities = 0;
				isvalid = true;

				cls.demohadkeyframe = true;	//we can reactivate deltas when recording now.
				continue;
			}

			if (oldnum == newnum)
				oldindex++;
			continue;
		}
		else
		{
			if (!CL_CheckBaselines(newnum))
				Host_EndGame("CL_ParsePacketEntities: check baselines failed with size %i", newnum);

			if (newp->num_entities >= newp->max_entities)
			{
				newp->max_entities = newp->num_entities+1;
				newp->entities = BZ_Realloc(newp->entities, sizeof(entity_state_t)*newp->max_entities);
			}

			if (oldnum == newnum)
				CLFTE_ReadDelta(newnum, &newp->entities[newp->num_entities++], &oldp->entities[oldindex++], cl_baselines + newnum, newp, oldp);
			else
				CLFTE_ReadDelta(newnum, &newp->entities[newp->num_entities++], NULL, cl_baselines + newnum, newp, NULL);
		}
	}

	if (cl.do_lerp_players)
	{
		float packetage = (realtime - cl.outframes[cl.ackedmovesequence & UPDATE_MASK].senttime) - cls.latency*cl_predict_players_latency.value + cl_predict_players_nudge.value;
		//predict in-place based upon calculated latencies and stuff, stuff can then be interpolated properly
		for (oldindex = 0; oldindex < newp->num_entities; oldindex++)
		{
			CL_PredictEntityMovement(newp->entities + oldindex, (newp->entities[oldindex].u.q1.msec / 1000.0f + packetage) *0.5);
		}
	}

	if (isvalid)
	{
		cl.oldvalidsequence = cl.validsequence;
		cl.validsequence = cls.netchan.incoming_sequence;
		CL_AckedInputFrame(cls.netchan.incoming_sequence, inputframe, true);
		cl.inframes[newpacket].invalid = false;
	}
	else
	{
		newp->num_entities = 0;
		cl.validsequence = 0;

		CL_AckedInputFrame(cls.netchan.incoming_sequence, inputframe, false);
	}
}

/*
==================
CL_ParsePacketEntities

An svc_packetentities has just been parsed, deal with the
rest of the data stream.
==================
*/
void CLQW_ParsePacketEntities (qboolean delta)
{
	int			oldpacket, newpacket;
	packet_entities_t	*oldp, *newp, dummy;
	int			oldindex, newindex;
	int			word, newnum, oldnum;
	qboolean	full;
	int		from;

	newpacket = cls.netchan.incoming_sequence&UPDATE_MASK;
	newp = &cl.inframes[newpacket].packet_entities;
	cl.inframes[newpacket].invalid = false;
	cl.inframes[newpacket].frameid = cls.netchan.incoming_sequence;
	cl.inframes[newpacket].receivedtime = realtime;

	if (cls.protocol == CP_QUAKEWORLD && cls.demoplayback == DPB_MVD)
	{
		extern float olddemotime;	//time from the most recent demo packet
		cl.oldgametime = cl.gametime;
		cl.oldgametimemark = cl.gametimemark;
		cl.gametime = olddemotime + cl.demogametimebias;
		cl.gametimemark = realtime;
	}
	else if (!(cls.fteprotocolextensions & PEXT_ACCURATETIMINGS) && cls.protocol == CP_QUAKEWORLD)
	{
		extern cvar_t cl_demospeed;
		float scale = cls.demoplayback?cl_demospeed.value:1;
		cl.oldgametime = cl.gametime;
		cl.oldgametimemark = cl.gametimemark;
		if (realtime - cl.gametimemark > 0)
			cl.gametime += (realtime - cl.gametimemark)*scale;//cl.frames[newpacket].senttime - cl.frames[(newpacket-1)&UPDATE_MASK].senttime;
		cl.gametimemark = realtime;
	}

	newp->servertime = cl.gametime;

	if (delta)
	{
		from = MSG_ReadByte ();

//		Con_Printf("%i %i from %i\n", cls.netchan.outgoing_sequence, cls.netchan.incoming_sequence, from);
		if (cls.demoplayback == DPB_MVD)
			from = oldpacket = cls.netchan.incoming_sequence - 1;
		oldpacket = cl.inframes[from & UPDATE_MASK].frameid;

		if (cl.inframes[from&UPDATE_MASK].invalid ||	//old frame is unusable
			cls.netchan.outgoing_sequence - oldpacket >= UPDATE_BACKUP - 1)	// we must have lost the sequence its trying to delta from (or just too old).
		{
			FlushEntityPacket ();
			return;
		}

		oldp = &cl.inframes[from & UPDATE_MASK].packet_entities;
		full = false;
	}
	else
	{	// this is a full update that we can start delta compressing from now
		oldp = &dummy;
		dummy.num_entities = 0;
		full = true;
	}

	//FIXME
	cl.oldvalidsequence = cl.validsequence;
	cl.validsequence = cls.netchan.incoming_sequence;
	CL_AckedInputFrame(cls.netchan.incoming_sequence, cls.netchan.incoming_sequence, true);

	oldindex = 0;
	newindex = 0;
	newp->num_entities = 0;

	while (1)
	{
		word = (unsigned short)MSG_ReadShort ();
		if (msg_badread)
		{	// something didn't parse right...
			Host_EndGame ("msg_badread in packetentities");
			return;
		}

		if (!word)
		{
			while (oldindex < oldp->num_entities)
			{	// copy all the rest of the entities from the old packet
//Con_Printf ("copy %i\n", oldp->entities[oldindex].number);
				if (newindex >= newp->max_entities)
				{
					newp->max_entities = newindex+1;
					newp->entities = BZ_Realloc(newp->entities, sizeof(entity_state_t)*newp->max_entities);
				}
				if (oldindex >= oldp->max_entities)
					Host_EndGame("Old packet entity too big\n");
				newp->entities[newindex] = oldp->entities[oldindex];
				newindex++;
				oldindex++;
			}
			break;
		}
		newnum = word&511;

		if (word & U_MOREBITS)
		{
			int oldpos = MSG_GetReadCount();
			int excessive;
			excessive = MSG_ReadByte();
			if (excessive & U_EVENMORE)
			{
				excessive = MSG_ReadByte();
				if (excessive & U_ENTITYDBL)
					newnum += 512;
				if (excessive & U_ENTITYDBL2)
					newnum += 1024;
			}

			MSG_ReadSkip(oldpos-MSG_GetReadCount());//undo the read...
		}
		oldnum = oldindex >= oldp->num_entities ? 9999 : oldp->entities[oldindex].number;

		while (newnum > oldnum)
		{
			if (full)
			{
				Con_Printf ("WARNING: oldcopy on full update");
				FlushEntityPacket ();
				return;
			}

//Con_Printf ("copy %i\n", oldnum);
			// copy one of the old entities over to the new packet unchanged
			if (newindex >= newp->max_entities)
			{
				newp->max_entities = newindex+1;
				newp->entities = BZ_Realloc(newp->entities, sizeof(entity_state_t)*newp->max_entities);
			}
			if (oldindex >= oldp->max_entities)
				Host_EndGame("Old packet entity too big\n");
			newp->entities[newindex] = oldp->entities[oldindex];
			newindex++;
			oldindex++;
			oldnum = oldindex >= oldp->num_entities ? 9999 : oldp->entities[oldindex].number;
		}

		if (newnum < oldnum)
		{	// new from baseline
//Con_Printf ("baseline %i\n", newnum);
			if (word & U_REMOVE)
			{	//really read the extra entity number if required
				if (word & U_MOREBITS)
					if (MSG_ReadByte() & U_EVENMORE)
						MSG_ReadByte();

				if (full)
				{
					cl.validsequence = 0;
					Con_Printf ("WARNING: U_REMOVE on full update\n");
					FlushEntityPacket ();
					return;
				}
				continue;
			}
			if (newindex >= newp->max_entities)
			{
				newp->max_entities = newindex+1;
				newp->entities = BZ_Realloc(newp->entities, sizeof(entity_state_t)*newp->max_entities);
			}

			if (!CL_CheckBaselines(newnum))
				Host_EndGame("CL_ParsePacketEntities: check baselines failed with size %i", newnum);
			CLQW_ParseDelta (cl_baselines + newnum, &newp->entities[newindex], word);
			newindex++;
			continue;
		}

		if (newnum == oldnum)
		{	// delta from previous
			if (full)
			{
				cl.validsequence = 0;
				Con_Printf ("WARNING: delta on full update");
			}
			if (word & U_REMOVE)
			{
				if (word & U_MOREBITS)
					if (MSG_ReadByte() & U_EVENMORE)
						MSG_ReadByte();
				oldindex++;
				continue;
			}

			if (newindex >= newp->max_entities)
			{
				newp->max_entities = newindex+1;
				newp->entities = BZ_Realloc(newp->entities, sizeof(entity_state_t)*newp->max_entities);
			}

//Con_Printf ("delta %i\n",newnum);
			CLQW_ParseDelta (&oldp->entities[oldindex], &newp->entities[newindex], word);
			newindex++;
			oldindex++;
		}

	}

	newp->num_entities = newindex;
}


entity_state_t *CL_FindOldPacketEntity(int num)
{
	int					pnum;
	entity_state_t		*s1;
	packet_entities_t	*pack;
	if (!cl.validsequence)
		return NULL;
	pack = &cl.inframes[(cls.netchan.incoming_sequence-1)&UPDATE_MASK].packet_entities;

	for (pnum=0 ; pnum<pack->num_entities ; pnum++)
	{
		s1 = &pack->entities[pnum];

		if (num == s1->number)
			return s1;
	}
	return NULL;
}
#ifdef NQPROT
void DP5_ParseDelta(entity_state_t *s, packet_entities_t *pack)
{
	unsigned int bits;

	if (cl_shownet.ival >= 3)
		Con_Printf("%3i:     Update %i", MSG_GetReadCount(), s->number);

	bits = MSG_ReadByte();
	if (bits & E5_EXTEND1)
	{
		bits |= MSG_ReadByte() << 8;
		if (bits & E5_EXTEND2)
		{
			bits |= MSG_ReadByte() << 16;
			if (bits & E5_EXTEND3)
				bits |= MSG_ReadByte() << 24;
		}
	}

	if (cl_shownet.ival >= 3)
	{
		if (bits & E5_FULLUPDATE)		Con_Printf(" full");
		if (bits & E5_ORIGIN)			Con_Printf(" origin");
		if (bits & E5_ANGLES)			Con_Printf(" angles");
		if (bits & E5_MODEL)			Con_Printf(" model");
		if (bits & E5_FRAME)			Con_Printf(" frame");
		if (bits & E5_SKIN)				Con_Printf(" kin");
		if (bits & E5_EFFECTS)			Con_Printf(" effects");
		if (bits & E5_EXTEND1)			Con_Printf(" extend1");
		if (bits & E5_FLAGS)			Con_Printf(" flags");
		if (bits & E5_ALPHA)			Con_Printf(" alpha");
		if (bits & E5_SCALE)			Con_Printf(" scale");
		if (bits & E5_ORIGIN32)			Con_Printf(" origin32");
		if (bits & E5_ANGLES16)			Con_Printf(" angles16");
		if (bits & E5_MODEL16)			Con_Printf(" model16");
		if (bits & E5_COLORMAP)			Con_Printf(" colormap");
		if (bits & E5_EXTEND2)			Con_Printf(" extend2");
		if (bits & E5_ATTACHMENT)		Con_Printf(" attachment");
		if (bits & E5_LIGHT)			Con_Printf(" light");
		if (bits & E5_GLOW)				Con_Printf(" glow");
		if (bits & E5_EFFECTS16)		Con_Printf(" effects16");
		if (bits & E5_EFFECTS32)		Con_Printf(" effects32");
		if (bits & E5_FRAME16)			Con_Printf(" frame16");
		if (bits & E5_COLORMOD)			Con_Printf(" colormod");
		if (bits & E5_EXTEND3)			Con_Printf(" extend3");
		if (bits & E5_GLOWMOD)			Con_Printf(" glowmod");
		if (bits & E5_COMPLEXANIMATION)	Con_Printf(" complexanimation");
		if (bits & E5_TRAILEFFECTNUM)	Con_Printf(" traileffectnum");
		if (bits & E5_UNUSED27)			Con_Printf(" unused27");
		if (bits & E5_UNUSED28)			Con_Printf(" unused28");
		if (bits & E5_UNUSED29)			Con_Printf(" unused29");
		if (bits & E5_UNUSED30)			Con_Printf(" unused30");
		if (bits & E5_EXTEND4)			Con_Printf(" extend4");
		Con_Printf("\n");
	}

	if (bits & E5_ALLUNUSED)
	{
		Host_EndGame("Detected 'unused' bits in DP5+ entity delta - %x (%x)\n", bits, (bits & E5_ALLUNUSED));
	}

	if (bits & E5_FULLUPDATE)
	{
		int num;
		num = s->number;
		*s = nullentitystate;
		s->number = num;
		s->solidsize = ES_SOLID_BSP;
//		s->active = true;
	}
	if (bits & E5_FLAGS)
	{
		int i = MSG_ReadByte();
		s->dpflags = i;
	}
	if (bits & E5_ORIGIN)
	{
		if (bits & E5_ORIGIN32)
		{
			s->origin[0] = MSG_ReadFloat();
			s->origin[1] = MSG_ReadFloat();
			s->origin[2] = MSG_ReadFloat();
		}
		else
		{
			s->origin[0] = MSG_ReadShort()*(1/8.0f);
			s->origin[1] = MSG_ReadShort()*(1/8.0f);
			s->origin[2] = MSG_ReadShort()*(1/8.0f);
		}
	}
	if (bits & E5_ANGLES)
	{
		if (bits & E5_ANGLES16)
		{
			s->angles[0] = MSG_ReadAngle16();
			s->angles[1] = MSG_ReadAngle16();
			s->angles[2] = MSG_ReadAngle16();
		}
		else
		{
			s->angles[0] = MSG_ReadChar() * (360.0/256);
			s->angles[1] = MSG_ReadChar() * (360.0/256);
			s->angles[2] = MSG_ReadChar() * (360.0/256);
		}
	}
	if (bits & E5_MODEL)
	{
		if (bits & E5_MODEL16)
			s->modelindex = (unsigned short) MSG_ReadShort();
		else
			s->modelindex = MSG_ReadByte();
	}
	if (bits & E5_FRAME)
	{
		if (bits & E5_FRAME16)
			s->frame = (unsigned short) MSG_ReadShort();
		else
			s->frame = MSG_ReadByte();
	}
	if (bits & E5_SKIN)
		s->skinnum = MSG_ReadByte();
	if (bits & E5_EFFECTS)
	{
		if (bits & E5_EFFECTS32)
			s->effects = (unsigned int) MSG_ReadLong();
		else if (bits & E5_EFFECTS16)
			s->effects = (unsigned short) MSG_ReadShort();
		else
			s->effects = MSG_ReadByte();
	}
	if (bits & E5_ALPHA)
		s->trans = MSG_ReadByte();
	if (bits & E5_SCALE)
		s->scale = MSG_ReadByte();
	if (bits & E5_COLORMAP)
		s->colormap = MSG_ReadByte();
	if (bits & E5_ATTACHMENT)
	{
		s->tagentity = MSGCL_ReadEntity();
		s->tagindex = MSG_ReadByte();
	}
	if (bits & E5_LIGHT)
	{
		s->light[0] = MSG_ReadShort();
		s->light[1] = MSG_ReadShort();
		s->light[2] = MSG_ReadShort();
		s->light[3] = MSG_ReadShort();
		s->lightstyle = MSG_ReadByte();
		s->lightpflags = MSG_ReadByte();
	}
	if (bits & E5_GLOW)
	{
		s->glowsize = MSG_ReadByte();
		s->glowcolour = MSG_ReadByte();
	}
	if (bits & E5_COLORMOD)
	{
		s->colormod[0] = MSG_ReadByte();
		s->colormod[1] = MSG_ReadByte();
		s->colormod[2] = MSG_ReadByte();
	}
	if (bits & E5_GLOWMOD)
	{
		s->glowmod[0] = MSG_ReadByte();
		s->glowmod[1] = MSG_ReadByte();
		s->glowmod[2] = MSG_ReadByte();
	}
	if (bits & E5_COMPLEXANIMATION)
	{
		int type = MSG_ReadByte();
		int i, numbones;
		if (type == 4)
		{
			short *bonedata;

			/*modelindex = */MSG_ReadShort();
			numbones = MSG_ReadByte();

			bonedata = AllocateBoneSpace(pack, numbones, &s->boneoffset);
			s->bonecount = numbones;
			for (i = 0; i < numbones*7; i++)
				bonedata[i] = MSG_ReadShort();
		}
		else if (type < 4)
		{	//n-way blends
			s->bonecount = 0;
			type++;
			for (i = 0; i < type; i++)
				/*frame = */MSG_ReadShort();
			for (i = 0; i < type; i++)
				/*age = */MSG_ReadShort();
			for (i = 0; i < type; i++)
				/*frac = */(type==1)?255:MSG_ReadByte();
		}
		else
			Host_Error("E5_COMPLEXANIMATION: Parse error - unknown type %i\n", type);
	}
	if (bits & E5_TRAILEFFECTNUM)
		s->u.q1.traileffectnum = MSG_ReadShort();
}

static int QDECL CLDP_SortEntities(const void *va, const void *vb)
{
	const entity_state_t *a = va, *b = vb;
	if (a->inactiveflag != b->inactiveflag)
		return a->inactiveflag?1:-1;
	if (a->number != b->number)
		return a->number < b->number?-1:1;
	return 0;
}

void CLDP_ParseDarkPlaces5Entities(void)	//the things I do.. :o(
{
	//the incoming entities do not come in in any order. :(
	//well, they come in in order of priorities, but that's not useful to us.
	//I guess this means we'll have to go slowly.

	//dp deltas update in-place
	//this gets in the way of tracking multiple frames, and thus doesn't match fte too well


	packet_entities_t	*oldpack, *newpack;

	entity_state_t		*to, *from;
	unsigned int read;
	int oldi;
	qboolean remove;

	//server->client sequence
	if (cl.numackframes == sizeof(cl.ackframes)/sizeof(cl.ackframes[0]))
		cl.numackframes--;
	cl.ackframes[cl.numackframes++] = MSG_ReadLong(); /*server sequence to be acked*/

	//client->server sequence ack
	if (cls.protocol_nq >= CPNQ_DP7)
		CL_AckedInputFrame(cls.netchan.incoming_sequence, MSG_ReadLong(), true); /*client input sequence which has been acked*/

	if (cl.validsequence)
		oldpack = &cl.inframes[(cl.validsequence)&UPDATE_MASK].packet_entities;
	else
		oldpack = NULL;
	cl.validsequence = cls.netchan.incoming_sequence;
	cl.inframes[(cls.netchan.incoming_sequence)&UPDATE_MASK].receivedtime = realtime;
	cl.inframes[(cls.netchan.incoming_sequence)&UPDATE_MASK].frameid = cls.netchan.incoming_sequence;
	newpack = &cl.inframes[(cls.netchan.incoming_sequence)&UPDATE_MASK].packet_entities;
	newpack->servertime = cl.gametime;

	//copy old state to new state
	if (newpack != oldpack)
	{
		if (oldpack)
		{
			newpack->num_entities = oldpack->num_entities;
			newpack->max_entities = newpack->num_entities+16;	//for slop for new ents, to reduce reallocs
			newpack->entities = BZ_Realloc(newpack->entities, sizeof(entity_state_t)*newpack->max_entities);
			memcpy(newpack->entities, oldpack->entities, sizeof(entity_state_t)*newpack->num_entities);
		}
		else
			newpack->num_entities = 0;
		newpack->bonedatacur = 0;

		//flag them all as having old bones
		//they'll be renewed after parsing
		for (oldi=0 ; oldi<newpack->num_entities ; oldi++)
			newpack->entities[oldi].boneoffset |= 0x80000000;
	}

	for (;;)
	{
		read = MSG_ReadShort();
		if (msg_badread)
			Host_EndGame("Corrupt entity message packet\n");
		remove = !!(read&0x8000);
		read&=0x7fff;
		if (remove && !read)
			break;	//remove world signals end of packet.

		if (read >= MAX_EDICTS)
			Host_EndGame("Too many entities.\n");

		from = &nullentitystate;
		to = NULL;

		for (oldi=0 ; oldi<newpack->num_entities ; oldi++)
		{
			if (read == newpack->entities[oldi].number)
			{
				from = &newpack->entities[oldi];
				to = &newpack->entities[oldi];
				break;
			}
		}

		if (!to)
		{	//okay, so this is new
			if (newpack->num_entities==newpack->max_entities)
			{
				newpack->max_entities = newpack->num_entities+16;
				newpack->entities = BZ_Realloc(newpack->entities, sizeof(entity_state_t)*newpack->max_entities);
			}

			to = &newpack->entities[newpack->num_entities];
			newpack->num_entities++;
		}

		memcpy(to, from, sizeof(*to));
		to->number = read;

		if (remove)
		{	//ent is meant to be removed. flag it as such. we'll strip it out later.
			if (cl_shownet.ival >= 3)
				Con_Printf("Remove %i\n", read);
			to->inactiveflag = 1;
			to->bonecount = 0;
		}
		else
		{
			if (cl_shownet.ival > 3)
				Con_Printf("Update %i\n", read);
			DP5_ParseDelta(to, newpack);
			to->sequence = cls.netchan.incoming_sequence;
			to->inactiveflag = 0;
		}
	}

	qsort(newpack->entities, newpack->num_entities, sizeof(entity_state_t), CLDP_SortEntities);

	//get rid of any removed ents (we sorted these to the end)
	while (newpack->num_entities)
	{
		if (newpack->entities[newpack->num_entities-1].inactiveflag)
			newpack->num_entities--;
		else
			break;
	}

	//make sure any bone states are refreshed
	for (oldi=0, to = newpack->entities; oldi<newpack->num_entities ; oldi++, to++)
	{
		if (to->bonecount && (to->boneoffset & 0x80000000))
		{
			unsigned int oldoffset = to->boneoffset & 0x7fffffff;
			void *dest = AllocateBoneSpace(newpack, to->bonecount, &to->boneoffset);
			void *src = GetBoneSpace(oldpack, oldoffset);
			memcpy(dest, src, to->bonecount * sizeof(short)*7);
		}
	}
}

#ifdef HEXEN2
#define UH2_MOREBITS	(1u<<0)
#define UH2_ORIGIN1		(1u<<1)
#define UH2_ORIGIN2		(1u<<2)
#define UH2_ORIGIN3		(1u<<3)
#define UH2_ANGLE2		(1u<<4)
#define UH2_STEP		(1u<<5)
#define UH2_FRAME		(1u<<6)
#define UH2_SIGNAL		(1u<<7)

#define UH2_ANGLE1		(1u<<8)
#define UH2_ANGLE3		(1u<<9)
#define UH2_MODEL		(1u<<10)
//#define UH2_			(1u<<11)
//#define UH2_			(1u<<12)
//#define UH2_			(1u<<13)
#define UH2_LONGENTITY	(1u<<14)
#define UH2_EVENMORE	(1u<<15)

#define UH2_SKIN		(1u<<16)
#define UH2_EFFECTS		(1u<<17)
#define UH2_SCALE		(1u<<18)
#define UH2_COLORMAP	(1u<<19)

void CLH2_ParseEntities(void)
{
	//h2mp apparently uses some sort of delta compression
	//there's three parts to this, the start, the updates, and the removes at the end.
	//so we can be a bit lazy and parse the 'fast updates' here and assert they end with a final clear.
	//entities are ordered.

	packet_entities_t	*oldpack, *newpack;

	entity_state_t		*to, *from;
	unsigned int read, bits;
	int oldi;
	unsigned int removecount;

	int frame = MSG_ReadByte();
	int seq = MSG_ReadByte();

	//not really sure what to do with this.
	(void)frame;
	(void)seq;

	if (cl.validsequence)
		oldpack = &cl.inframes[(cl.validsequence)&UPDATE_MASK].packet_entities;
	else
		oldpack = NULL;
	cl.validsequence = cls.netchan.incoming_sequence;
	cl.inframes[(cls.netchan.incoming_sequence)&UPDATE_MASK].receivedtime = realtime;
	cl.inframes[(cls.netchan.incoming_sequence)&UPDATE_MASK].frameid = cls.netchan.incoming_sequence;
	newpack = &cl.inframes[(cls.netchan.incoming_sequence)&UPDATE_MASK].packet_entities;
	newpack->servertime = cl.gametime;

	//copy old state to new state
	if (newpack != oldpack)
	{
		if (oldpack)
		{
			newpack->num_entities = oldpack->num_entities;
			newpack->max_entities = newpack->num_entities+16;	//for slop for new ents, to reduce reallocs
			newpack->entities = BZ_Realloc(newpack->entities, sizeof(entity_state_t)*newpack->max_entities);
			memcpy(newpack->entities, oldpack->entities, sizeof(entity_state_t)*newpack->num_entities);
		}
		else
			newpack->num_entities = 0;
		newpack->bonedatacur = 0;

		//flag them all as having old bones
		//they'll be renewed after parsing
		for (oldi=0 ; oldi<newpack->num_entities ; oldi++)
			newpack->entities[oldi].boneoffset |= 0x80000000;
	}

	for (;;)
	{
		bits = MSG_ReadByte();
		if ((bits&0x80) == 0)
			break;	//no fast-update bit!
		if (bits & UH2_MOREBITS)
			bits |= MSG_ReadByte()<<8;
		if (bits & UH2_EVENMORE)
			bits |= MSG_ReadByte()<<16;
		if (bits & UH2_LONGENTITY)
			read = MSG_ReadUInt16();
		else
			read = MSG_ReadByte();

		if (msg_badread)
			Host_EndGame("Corrupt entity message packet\n");

		if (!read)
			break;	//remove world signals end of packet.

		if (read >= MAX_EDICTS)
			Host_EndGame("Too many entities.\n");

		if (!CL_CheckBaselines(read))
			Host_EndGame("CLNQ_ParseEntity: check baselines failed with size %i", read);
		from = &cl_baselines[read];
		to = NULL;

		for (oldi=0 ; oldi<newpack->num_entities ; oldi++)
		{
			if (read == newpack->entities[oldi].number)
			{
				from = &newpack->entities[oldi];
				to = &newpack->entities[oldi];
				break;
			}
		}

		if (!to)
		{	//okay, so this is new
			if (newpack->num_entities==newpack->max_entities)
			{
				newpack->max_entities = newpack->num_entities+16;
				newpack->entities = BZ_Realloc(newpack->entities, sizeof(entity_state_t)*newpack->max_entities);
			}

			to = &newpack->entities[newpack->num_entities];
			newpack->num_entities++;

			if (cl_shownet.ival >= 3)
				Con_Printf("%3i:     New %i %x\n", MSG_GetReadCount(), to->number, bits);
		}
		else if (cl_shownet.ival >= 3)
			Con_Printf("%3i:     Update %i %x\n", MSG_GetReadCount(), to->number, bits);

		memcpy(to, from, sizeof(*to));
		to->number = read;

		if (bits & UH2_MODEL)	to->modelindex = MSG_ReadShort();
		if (bits & UH2_FRAME)	to->frame = MSG_ReadByte();
		if (bits & UH2_COLORMAP)to->colormap = MSG_ReadByte();
		if (bits & UH2_SKIN)	to->skinnum = MSG_ReadByte();
		if (bits & UH2_SKIN)	to->hexen2flags = MSG_ReadByte();	//yes, shared with skin
		if (bits & UH2_EFFECTS)	to->effects = MSG_ReadByte();
		if (bits & UH2_ORIGIN1)	to->origin[0] = MSG_ReadCoord();
		if (bits & UH2_ANGLE1)	to->angles[0] = MSG_ReadAngle();
		if (bits & UH2_ORIGIN2)	to->origin[1] = MSG_ReadCoord();
		if (bits & UH2_ANGLE2)	to->angles[1] = MSG_ReadAngle();
		if (bits & UH2_ORIGIN3)	to->origin[2] = MSG_ReadCoord();
		if (bits & UH2_ANGLE3)	to->angles[2] = MSG_ReadAngle();
		if (bits & UH2_SCALE)	to->scale = (MSG_ReadByte()/100.0)*16;
		if (bits & UH2_SCALE)	to->abslight = MSG_ReadByte();

		to->sequence = cls.netchan.incoming_sequence;
		to->inactiveflag = 0;
	}

	//handle the removes
	if (bits != 48)
		Host_EndGame("Corrupt entity message packet\n");
	removecount = (qbyte)MSG_ReadByte();
	while (removecount --> 0)
	{
		read = MSG_ReadUInt16();
		for (oldi=0 ; oldi<newpack->num_entities ; oldi++)
		{
			if (read == newpack->entities[oldi].number)
			{
				newpack->entities[oldi].inactiveflag = true;
				break;
			}
		}
	}

	//sort them, just in case. the removes will bubble to the end.
	qsort(newpack->entities, newpack->num_entities, sizeof(entity_state_t), CLDP_SortEntities);
	while (newpack->num_entities)
	{	//pop those removes.
		if (newpack->entities[newpack->num_entities-1].inactiveflag)
			newpack->num_entities--;
		else
			break;
	}


	//make sure any bone states are refreshed
	for (oldi=0, to = newpack->entities; oldi<newpack->num_entities ; oldi++, to++)
	{
		if (to->bonecount && (to->boneoffset & 0x80000000))
		{
			unsigned int oldoffset = to->boneoffset & 0x7fffffff;
			void *dest = AllocateBoneSpace(newpack, to->bonecount, &to->boneoffset);
			void *src = GetBoneSpace(oldpack, oldoffset);
			memcpy(dest, src, to->bonecount * sizeof(short)*7);
		}
	}
}
#endif

void CLNQ_ParseEntity(unsigned int bits)
{
	int i;
	int num;
	entity_state_t		*state;//, *from;
	entity_state_t	*base;
	packet_entities_t	*pack;

	qboolean isnehahra = CPNQ_IS_BJP||(cls.protocol_nq == CPNQ_NEHAHRA);
	qboolean floatcoords;

	if (cls.signon == 4 - 1)
	{	// first update is the final signon stage
		cls.signon = 4;
		CLNQ_SignonReply ();
	}
	pack = &cl.inframes[cls.netchan.incoming_sequence&UPDATE_MASK].packet_entities;


	if (bits & NQU_MOREBITS)
	{
		i = MSG_ReadByte ();
		bits |= (i<<8);
	}

	if (bits & DPU_EXTEND1)
	{
		if (!isnehahra)
		{
			i = MSG_ReadByte ();
			bits |= (i<<16);
		
			if (bits & DPU_EXTEND2)
			{
				i = MSG_ReadByte ();
				bits |= (i<<24);
			}
		}
	}

	if (bits & NQU_LONGENTITY)
		num = MSGCL_ReadEntity ();
	else
		num = MSG_ReadByte ();

//	state = CL_FindPacketEntity(num);
//	if (!state)
	{
//		if ((int)(lasttime*100) != (int)(realtime*100))
//			pack->num_entities=0;
//		else
			if (pack->num_entities==pack->max_entities)
		{
			pack->max_entities = pack->num_entities+1;
			pack->entities = BZ_Realloc(pack->entities, sizeof(entity_state_t)*pack->max_entities);
			memset(pack->entities + pack->num_entities, 0, sizeof(entity_state_t));
		}
		state = &pack->entities[pack->num_entities++];
	}

//	from = CL_FindOldPacketEntity(num);	//this could be optimised.

	if (!CL_CheckBaselines(num))
		Host_EndGame("CLNQ_ParseEntity: check baselines failed with size %i", num);
	base = cl_baselines + num;
	memcpy(state, base, sizeof(*state));

	state->number = num;
	state->sequence = cls.netchan.incoming_sequence;
	state->solidsize = ES_SOLID_BSP;

	state->dpflags = 0;

	floatcoords = cls.qex && (bits & QE_U_FLOATCOORDS);

	if (bits & NQU_MODEL)
	{
		if (CPNQ_IS_BJP)
			state->modelindex = MSG_ReadShort ();
		else
			state->modelindex = MSG_ReadByte ();
	}

	if (bits & NQU_FRAME)
		state->frame = MSG_ReadByte();

	if (bits & NQU_COLORMAP)
		state->colormap = MSG_ReadByte();

	if (bits & NQU_SKIN)
		state->skinnum = MSG_ReadByte();

	if (bits & NQU_EFFECTS)
	{
		i = MSG_ReadByte();
		if (cls.qex)
		{
			unsigned fixed = i & ~(REEF_QUADLIGHT|REEF_PENTLIGHT|REEF_CANDLELIGHT);
			if (i & REEF_QUADLIGHT)
				fixed |= EF_BLUE;
			if (i & REEF_PENTLIGHT)
				fixed |= EF_RED;
			if (i & REEF_CANDLELIGHT)
				fixed |= 0;	//tiny light
			i = fixed;
		}
		state->effects = i;
	}

	if (bits & NQU_ORIGIN1)
		state->origin[0] = floatcoords?MSG_ReadFloat():MSG_ReadCoord ();
	if (bits & NQU_ANGLE1)
		state->angles[0] = MSG_ReadAngle();

	if (bits & NQU_ORIGIN2)
		state->origin[1] = floatcoords?MSG_ReadFloat():MSG_ReadCoord ();
	if (bits & NQU_ANGLE2)
		state->angles[1] = MSG_ReadAngle();

	if (bits & NQU_ORIGIN3)
		state->origin[2] = floatcoords?MSG_ReadFloat():MSG_ReadCoord ();
	if (bits & NQU_ANGLE3)
		state->angles[2] = MSG_ReadAngle();

	if (bits & NQU_NOLERP)
		state->dpflags |= RENDER_STEP;

	if (isnehahra)
	{
		if (bits & DPU_EXTEND1)	//U_TRANS
		{
			float tmp = MSG_ReadFloat();
			float alpha = MSG_ReadFloat();
			if (tmp == 2)
			{
				if (MSG_ReadFloat() > 0.5)
					state->effects |= EF_FULLBRIGHT;
			}
			if (!alpha)
				alpha = 1;
			state->trans = bound(0, 255 * alpha, 255);
		}
	}
	else if (cls.protocol_nq == CPNQ_FITZ666)
	{
		if (bits & FITZU_ALPHA)
			state->trans = (MSG_ReadByte()-1)&0xff;

		if (bits & RMQU_SCALE)
			state->scale = MSG_ReadByte();

		if (bits & FITZU_FRAME2)
			state->frame = (state->frame & 0xff) | (MSG_ReadByte() << 8);

		if (bits & FITZU_MODEL2)
			state->modelindex = (state->modelindex & 0xff) | (MSG_ReadByte() << 8);

		if (bits & FITZU_LERPFINISH)
			state->lerpend = cl.gametime + MSG_ReadByte()/255.0f;

		if (cls.qex)
		{
			if (bits & QE_U_SOLIDTYPE)	/*state->solidsize =*/ MSG_ReadByte();		//needed for correct prediction
			if (bits & QE_U_ENTFLAGS)	/*state->entflags = */ MSG_ReadULEB128();	//for onground/etc state
			if (bits & QE_U_HEALTH)		/*state->health =*/ MSG_ReadSignedQEX();	//health... not really sure why, I suppose it changes player physics (they should have sent movetype instead though).
			if (bits & QE_U_UNKNOWN26)	/*unknown =*/MSG_ReadByte();
			if (bits & QE_U_UNUSED27)	Con_Printf(CON_WARNING"QE_U_UNUSED27: %u\n", MSG_ReadByte());

			if (bits & QE_U_UNUSED28)	Con_Printf(CON_WARNING"QE_U_UNUSED28: %u\n", MSG_ReadByte());
			if (bits & QE_U_UNUSED29)	Con_Printf(CON_WARNING"QE_U_UNUSED29: %u\n", MSG_ReadByte());
			if (bits & QE_U_UNUSED30)	Con_Printf(CON_WARNING"QE_U_UNUSED30: %u\n", MSG_ReadByte());
			if (bits & QE_U_UNUSED31)	Con_Printf(CON_WARNING"QE_U_UNUSED31: %u\n", MSG_ReadByte());
		}
	}
	else
	{	//dp tends to leak stuff, so parse as quakedp if the normal protocol doesn't define it as something better.

//		if (bits & DPU_DELTA)	//should delta from the previous frame. DP doesn't generate this any more, so whatever.
//			Host_EndGame("CLNQ_ParseEntity: DPU_DELTA not supported");

		if (bits & DPU_ALPHA)
			state->trans = MSG_ReadByte();

		if (bits & DPU_SCALE)
			state->scale = MSG_ReadByte();

		if (bits & DPU_EFFECTS2)
			state->effects |= MSG_ReadByte() << 8;

		if (bits & DPU_GLOWSIZE)
			state->glowsize = MSG_ReadByte();

		if (bits & DPU_GLOWCOLOR)
			state->glowcolour = MSG_ReadByte();

		if (bits & DPU_COLORMOD)
		{
			i = MSG_ReadByte(); // follows format RRRGGGBB
			state->colormod[0] = (qbyte)(((i >> 5) & 7) * (32.0f / 7.0f));
			state->colormod[1] = (qbyte)(((i >> 2) & 7) * (32.0f / 7.0f));
			state->colormod[2] = (qbyte)((i & 3) * (32.0f / 3.0f));
		}

		if (bits & DPU_GLOWTRAIL)
			state->dpflags |= RENDER_GLOWTRAIL;

		if (bits & DPU_FRAME2)
			state->frame |= MSG_ReadByte() << 8;

		if (bits & DPU_MODEL2)
			state->modelindex |= MSG_ReadByte() << 8;

		if (bits & DPU_VIEWMODEL)
			state->dpflags |= RENDER_VIEWMODEL;
		if (bits & DPU_EXTERIORMODEL)
			state->dpflags |= RENDER_EXTERIORMODEL;
	}
}
#endif
#ifdef PEXT_SETVIEW
entity_state_t *CL_FindPacketEntity(int num)
{
	int					pnum;
	entity_state_t		*s1;
	packet_entities_t	*pack = cl.currentpackentities;
	if (pack)
		for (pnum=0 ; pnum<pack->num_entities ; pnum++)
		{
			s1 = &pack->entities[pnum];

			if (num == s1->number)
				return s1;
		}
	return NULL;
}
#endif

void CL_RotateAroundTag(entity_t *ent, int entnum, int parenttagent, int parenttagnum)
{
	entity_state_t *ps;
	float *org=NULL, *ang=NULL;
	vec3_t axis[3];
	float transform[12], parent[12], result[12], old[12], temp[12];

	model_t *model;
	framestate_t fstate;

	if (parenttagent >= cl.maxlerpents)
	{
		Con_Printf("tag entity out of range!\n");
		return;
	}

	//old is the entity's relative transform (relative to the parent entity's tag)
	old[0] = ent->axis[0][0];
	old[1] = ent->axis[1][0];
	old[2] = ent->axis[2][0];
	old[3] = ent->origin[0];
	old[4] = ent->axis[0][1];
	old[5] = ent->axis[1][1];
	old[6] = ent->axis[2][1];
	old[7] = ent->origin[1];
	old[8] = ent->axis[0][2];
	old[9] = ent->axis[1][2];
	old[10] = ent->axis[2][2];
	old[11] = ent->origin[2];

	memset(&fstate, 0, sizeof(fstate));

	//for visibility checks
	ent->keynum = parenttagent;

	ps = CL_FindPacketEntity(parenttagent);
	if (ps)
	{
		if (parenttagent >= cl.maxlerpents)
		{
			org = ps->origin;
			ang = ps->angles;
		}
		else
		{
			lerpents_t *le = &cl.lerpents[parenttagent];
			org = le->origin;
			ang = le->angles;
		}

		if (ps->modelindex <= countof(cl.model_precache) && cl.model_precache[ps->modelindex] && cl.model_precache[ps->modelindex]->loadstate == MLS_LOADED)
			model = cl.model_precache[ps->modelindex];
		else
			model = NULL;
		if (model && model->type == mod_alias && !(model->engineflags & MDLF_SOURCEPITCH))	//FTESurf Patch 1027
			AngleVectorsMesh(ang, axis[0], axis[1], axis[2]);
		else
			AngleVectors(ang, axis[0], axis[1], axis[2]);
		VectorInverse(axis[1]);

		parent[0] = axis[0][0];
		parent[1] = axis[1][0];
		parent[2] = axis[2][0];
		parent[3] = org[0];
		parent[4] = axis[0][1];
		parent[5] = axis[1][1];
		parent[6] = axis[2][1];
		parent[7] = org[1];
		parent[8] = axis[0][2];
		parent[9] = axis[1][2];
		parent[10] = axis[2][2];
		parent[11] = org[2];

		CL_LerpNetFrameState(&fstate, &cl.lerpents[parenttagent], model);	//nettest Patch 155: parent's model, resolved just above

		/*inherit certain properties from the parent entity*/
		if (ps->dpflags & RENDER_VIEWMODEL)
			ent->flags |= RF_WEAPONMODEL|Q2RF_MINLIGHT|RF_DEPTHHACK;
		if ((ps->dpflags & RENDER_EXTERIORMODEL) || r_refdef.playerview->viewentity == ps->number)
			ent->flags |= RF_EXTERNALMODEL;

		//hack for xonotic.
		if ((ent->flags & RF_WEAPONMODEL) && ent->playerindex == -1 && ps->colormap > 0 && ps->colormap <= cl.allocated_client_slots)
		{
			ent->playerindex = ps->colormap-1;
			ent->topcolour    = cl.players[ent->playerindex].dtopcolor;
			ent->bottomcolour = cl.players[ent->playerindex].dbottomcolor;
		}
	}
	else
	{
		extern int parsecountmod;
//		Con_Printf("tagent %i\n", tagent);
		if (parenttagent <= cl.allocated_client_slots && parenttagent > 0)
		{
			if (parenttagent == cl.playerview[0].playernum+1)
			{
				org = cl.playerview[0].simorg;
				ang = cl.playerview[0].simangles;
			}
			else
			{
				org = cl.inframes[parsecountmod].playerstate[parenttagent-1].origin;
				ang = cl.inframes[parsecountmod].playerstate[parenttagent-1].viewangles;
			}
			model = cl.model_precache[cl.inframes[parsecountmod].playerstate[parenttagent-1].modelindex];

			CL_LerpNetFrameState(&fstate, &cl.lerpplayers[parenttagent-1], model);	//nettest Patch 155
		}
		else
		{
			//nettest Patch 155: NULL - this branch has no parent model at all
			//(it sets model = 0 immediately below).  A reversed sequence on such
			//a parent pins to its first pose; see the note on the function.
			CL_LerpNetFrameState(&fstate, &cl.lerpents[parenttagent], NULL);
			model = 0;
		}
	}

	{
//		fstate.g[FS_REG].lerpfrac = CL_EntLerpFactor(tagent);
//		fstate.g[FS_REG].frametime[0] = cl.time - cl.lerpents[tagent].framechange;
//		fstate.g[FS_REG].frametime[1] = cl.time - cl.lerpents[tagent].oldframechange;

		if (Mod_GetTag(model, parenttagnum, &fstate, transform))
		{
//			parent -> transform -> old

			R_ConcatTransforms((void*)parent, (void*)transform, (void*)temp);
			R_ConcatTransforms((void*)temp, (void*)old, (void*)result);

			ent->axis[0][0] = result[0];
			ent->axis[1][0] = result[1];
			ent->axis[2][0] = result[2];
			ent->origin[0] = result[3];
			ent->axis[0][1] = result[4];
			ent->axis[1][1] = result[5];
			ent->axis[2][1] = result[6];
			ent->origin[1] = result[7];
			ent->axis[0][2] = result[8];
			ent->axis[1][2] = result[9];
			ent->axis[2][2] = result[10];
			ent->origin[2] = result[11];
		}
		else	//hrm.
		{
			R_ConcatTransforms((void*)parent, (void*)old, (void*)result);

			ent->axis[0][0] = result[0];
			ent->axis[1][0] = result[1];
			ent->axis[2][0] = result[2];
			ent->origin[0] = result[3];
			ent->axis[0][1] = result[4];
			ent->axis[1][1] = result[5];
			ent->axis[2][1] = result[6];
			ent->origin[1] = result[7];
			ent->axis[0][2] = result[8];
			ent->axis[1][2] = result[9];
			ent->axis[2][2] = result[10];
			ent->origin[2] = result[11];
		}
	}

	if (ps && ps->tagentity)
		CL_RotateAroundTag(ent, entnum, ps->tagentity, ps->tagindex);
}

void V_AddAxisEntity(entity_t *in)
{
	entity_t *ent;

	if (cl_numvisedicts == cl_maxvisedicts)
	{
		return;		// object list is full
	}
	ent = &cl_visedicts[cl_numvisedicts];
	cl_numvisedicts++;

	*ent = *in;
}
void V_ClearEntity(entity_t *e)
{
	memset(e, 0, sizeof(*e));
	e->pvscache.num_leafs = -1;
	e->playerindex = -1;
	e->topcolour = TOP_DEFAULT;
	e->bottomcolour = BOTTOM_DEFAULT;
}
entity_t *V_AddEntity(entity_t *in)
{
	entity_t *ent;

	if (cl_numvisedicts == cl_maxvisedicts)
	{
		return NULL;		// object list is full
	}
	ent = &cl_visedicts[cl_numvisedicts];
	cl_numvisedicts++;

	*ent = *in;

	AngleVectorsMesh(ent->angles, ent->axis[0], ent->axis[1], ent->axis[2]);
	VectorInverse(ent->axis[1]);

	return ent;
}
entity_t *V_AddNewEntity(void)
{
	entity_t *ent;

	if (cl_numvisedicts == cl_maxvisedicts)
	{
		cl_expandvisents = true;
		return NULL;		// object list is full
	}
	ent = &cl_visedicts[cl_numvisedicts];
	cl_numvisedicts++;
	return ent;
}
/*
void VQ2_AddLerpEntity(entity_t *in)	//a convienience function
{
	entity_t *ent;
	float fwds, back;
	int i;

	if (cl_numvisedicts == MAX_VISEDICTS)
		return;		// object list is full
	ent = &cl_visedicts[cl_numvisedicts];
	cl_numvisedicts++;

	*ent = *in;

	fwds = ent->framestate.g[FS_REG].lerpfrac;
	back = 1 - ent->framestate.g[FS_REG].lerpfrac;
	for (i = 0; i < 3; i++)
	{
		ent->origin[i] = in->origin[i]*fwds + in->oldorigin[i]*back;
	}

	ent->framestate.g[FS_REG].lerpfrac = back;

	AngleVectorsMesh(ent->angles, ent->axis[0], ent->axis[1], ent->axis[2]);
	VectorInverse(ent->axis[1]);
}
*/
int V_AddLight (int entsource, vec3_t org, float quant, float r, float g, float b)
{
	return CL_NewDlight (entsource, org, quant, -0.1, r*5, g*5, b*5) - cl_dlights;
}

void CLQ1_AddOrientedHalfSphere(shader_t *shader, float radius, float gap, float *matrix, float r, float g, float b, float a)
{
	//use simple algo
	//a series of cylinders that gets progressively narrower
	const int latsteps = 16;
	const int lngsteps = 8;//16;
	float cradius;
	int v, i, j;
	scenetris_t *t;
	vec3_t corner;
	float x,y;
	int flags = BEF_NODLIGHT|BEF_NOSHADOWS;

	if (!r && !g && !b)
		return;

	/*reuse the previous trigroup if its the same shader*/
	if (cl_numstris && cl_stris[cl_numstris-1].shader == shader && cl_stris[cl_numstris-1].flags == flags && cl_stris[cl_numstris-1].numvert < MAX_INDICIES-(latsteps-1)*(lngsteps-1))
		t = &cl_stris[cl_numstris-1];
	else
	{
		if (cl_numstris == cl_maxstris)
		{
			cl_maxstris += 8;
			cl_stris = BZ_Realloc(cl_stris, sizeof(*cl_stris)*cl_maxstris);
		}
		t = &cl_stris[cl_numstris++];
		t->shader = shader;
		t->numidx = 0;
		t->numvert = 0;
		t->firstidx = cl_numstrisidx;
		t->firstvert = cl_numstrisvert;
		t->flags = flags;
	}

	if (cl_numstrisvert + latsteps*lngsteps > cl_maxstrisvert)
		cl_stris_ExpandVerts(cl_numstrisvert + latsteps*lngsteps);
	if (cl_maxstrisidx < cl_numstrisidx+latsteps*(lngsteps-1)*6)
	{
		cl_maxstrisidx = cl_numstrisidx+latsteps*(lngsteps-1)*6 + 64;
		cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
	}

	for (i = 0; i < latsteps; i++)
	{
		x = sin(i * 2 * M_PI / latsteps);
		y = cos(i * 2 * M_PI / latsteps);
		for (j = 0; j < lngsteps; j++)
		{
			v = i*lngsteps + j;
			cradius = sin(j * 0.5 * M_PI / (lngsteps-1))*radius;
			corner[0] = x*cradius;
			corner[1] = y*cradius;
			corner[2] = (cos(j * 0.5 * M_PI / (lngsteps-1))*-radius) - gap;
			Matrix3x4_RM_Transform3(matrix, corner, cl_strisvertv[cl_numstrisvert+v]);

			cl_strisvertt[cl_numstrisvert+v][0] = 0;
			cl_strisvertt[cl_numstrisvert+v][1] = 0;

			cl_strisvertc[cl_numstrisvert+v][0] = r;
			cl_strisvertc[cl_numstrisvert+v][1] = g;
			cl_strisvertc[cl_numstrisvert+v][2] = b;
			cl_strisvertc[cl_numstrisvert+v][3] = a;
		}
	}

	if (radius < 0)
	{
		for (i = 0; i < lngsteps-1; i++)
		{
			v = latsteps-1;
			for (v = 0; v < latsteps-1; v++)
			{
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+lngsteps	+ v*lngsteps + i;
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+0			+ v*lngsteps + i;
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1			+ v*lngsteps + i;
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+lngsteps+1	+ v*lngsteps + i;
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+lngsteps	+ v*lngsteps + i;
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1			+ v*lngsteps + i;
			}
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert					+ i;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+0				+ v*lngsteps + i;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1				+ v*lngsteps + i;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1				+ i;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert					+ i;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1				+ v*lngsteps + i;
		}
	}
	else
	{
		for (i = 0; i < lngsteps-1; i++)
		{
			v = latsteps-1;
			for (v = 0; v < latsteps-1; v++)
			{
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+0			+ v*lngsteps + i;
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+lngsteps	+ v*lngsteps + i;
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1			+ v*lngsteps + i;
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+lngsteps	+ v*lngsteps + i;
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+lngsteps+1	+ v*lngsteps + i;
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1			+ v*lngsteps + i;
			}
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+0				+ v*lngsteps + i;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert					+ i;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1				+ v*lngsteps + i;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert					+ i;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1				+ i;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1				+ v*lngsteps + i;
		}
	}

	t->numvert += lngsteps*latsteps;
	t->numidx = cl_numstrisidx - t->firstidx;
	cl_numstrisvert += lngsteps*latsteps;
}

void CLQ1_AddOrientedSphere(shader_t *shader, float radius, float *matrix, float r, float g, float b, float a)
{
	CLQ1_AddOrientedHalfSphere(shader, radius, 0, matrix, r, g, b, a);
	CLQ1_AddOrientedHalfSphere(shader, -radius, 0, matrix, r, g, b, a);
}

void CLQ1_AddOrientedCylinder(shader_t *shader, float radius, float height, qboolean capsule, float *matrix, float r, float g, float b, float a)
{
	int sides = 16;
	int v;
	scenetris_t *t;
	vec3_t corner;
	int flags = BEF_NODLIGHT|BEF_NOSHADOWS;

	if (!r && !g && !b)
		return;

	radius *= 0.5;
	height *= 0.5;

	if (capsule)
		height -= radius;

	if (height > 0)
	{
		/*reuse the previous trigroup if its the same shader*/
		if (cl_numstris && cl_stris[cl_numstris-1].shader == shader && cl_stris[cl_numstris-1].flags == flags)
			t = &cl_stris[cl_numstris-1];
		else
		{
			if (cl_numstris == cl_maxstris)
			{
				cl_maxstris += 8;
				cl_stris = BZ_Realloc(cl_stris, sizeof(*cl_stris)*cl_maxstris);
			}
			t = &cl_stris[cl_numstris++];
			t->shader = shader;
			t->numidx = 0;
			t->numvert = 0;
			t->firstidx = cl_numstrisidx;
			t->firstvert = cl_numstrisvert;
			t->flags = flags;
		}

		if (cl_numstrisvert + sides*2 > cl_maxstrisvert)
			cl_stris_ExpandVerts(cl_numstrisvert + sides*2);
		if (cl_maxstrisidx < cl_numstrisidx+sides*6)
		{
			cl_maxstrisidx = cl_numstrisidx+sides*6 + 64;
			cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
		}


		for (v = 0; v < sides*2; v++)
		{
			corner[0] = sin((v>>1) * 2 * M_PI / sides)*radius;
			corner[1] = cos((v>>1) * 2 * M_PI / sides)*radius;
			corner[2] = (v & 1)?height:-height;
			Matrix3x4_RM_Transform3(matrix, corner, cl_strisvertv[cl_numstrisvert+v]);

			cl_strisvertt[cl_numstrisvert+v][0] = 0;
			cl_strisvertt[cl_numstrisvert+v][1] = 0;

			cl_strisvertc[cl_numstrisvert+v][0] = r;
			cl_strisvertc[cl_numstrisvert+v][1] = g;
			cl_strisvertc[cl_numstrisvert+v][2] = b;
			cl_strisvertc[cl_numstrisvert+v][3] = a;
		}
		for (v = 0; v < sides-1; v++)
		{
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+2 + v*2;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1 + v*2;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+0 + v*2;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+3 + v*2;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1 + v*2;
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+2 + v*2;
		}
		cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+0;
		cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1 + v*2;
		cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+0 + v*2;
		cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1;
		cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1 + v*2;
		cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+0;

		if (!capsule)
		{
			for (v = 4; v < sides*2; v+=2)
			{
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+v;
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+(v-2);
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+0;

				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1;
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+(v-2)+1;
				cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+v+1;
			}
		}

		t->numvert += sides*2;
		t->numidx = cl_numstrisidx - t->firstidx;
		cl_numstrisvert += sides*2;
	}

	if (capsule)
	{
		CLQ1_AddOrientedHalfSphere(shader, radius, height, matrix, r, g, b, a);
		CLQ1_AddOrientedHalfSphere(shader, -radius, -height, matrix, r, g, b, a);
	}
}
void CLQ1_DrawLine(shader_t *shader, vec3_t v1, vec3_t v2, float r, float g, float b, float a)
{
	scenetris_t *t;
	int flags = BEF_NODLIGHT|BEF_NOSHADOWS|BEF_LINES;

	//nettest Patch 66: also require room for 2 more verts under MAX_INDICIES (16-bit index_t cap) —
	//without this, a prop with many decomposition pieces (van/sofa) overflowed one scenetris batch
	//and the relative indices wrapped, so its whole r_showhull wireframe silently vanished. Sibling
	//helpers (CLQ1_AddSpriteQuad/CLQ1_AddBox) already guard this way; start a new batch near the cap.
	if (cl_numstris && cl_stris[cl_numstris-1].shader == shader && cl_stris[cl_numstris-1].flags == flags
		&& cl_stris[cl_numstris-1].numvert + 2 <= MAX_INDICIES)
		t = &cl_stris[cl_numstris-1];
	else
	{
		if (cl_numstris == cl_maxstris)
		{
			cl_maxstris += 8;
			cl_stris = BZ_Realloc(cl_stris, sizeof(*cl_stris)*cl_maxstris);
		}
		t = &cl_stris[cl_numstris++];
		t->shader = shader;
		t->numidx = 0;
		t->numvert = 0;
		t->firstidx = cl_numstrisidx;
		t->firstvert = cl_numstrisvert;
		t->flags = flags;
	}
	if (cl_numstrisvert + 2 > cl_maxstrisvert)
		cl_stris_ExpandVerts(cl_numstrisvert + 2);
	if (cl_maxstrisidx < cl_numstrisidx+2)
	{
		cl_maxstrisidx = cl_numstrisidx+2;
		cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
	}

	VectorCopy(v1, cl_strisvertv[cl_numstrisvert+0]);
	cl_strisvertt[cl_numstrisvert+0][0] = 0;
	cl_strisvertt[cl_numstrisvert+0][1] = 0;
	cl_strisvertc[cl_numstrisvert+0][0] = r;
	cl_strisvertc[cl_numstrisvert+0][1] = g;
	cl_strisvertc[cl_numstrisvert+0][2] = b;
	cl_strisvertc[cl_numstrisvert+0][3] = a;

	VectorCopy(v2, cl_strisvertv[cl_numstrisvert+1]);
	cl_strisvertt[cl_numstrisvert+1][0] = 0;
	cl_strisvertt[cl_numstrisvert+1][1] = 0;
	cl_strisvertc[cl_numstrisvert+1][0] = r;
	cl_strisvertc[cl_numstrisvert+1][1] = g;
	cl_strisvertc[cl_numstrisvert+1][2] = b;
	cl_strisvertc[cl_numstrisvert+1][3] = a;

	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+0;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert-t->firstvert+1;

	t->numvert += 2;
	t->numidx = cl_numstrisidx - t->firstidx;
	cl_numstrisvert += 2;
}
/*
FTESurf Patch 331 -- the triangle half of the hull visualiser.

CLQ1_DrawLine's sibling for FACES: one trifan per convex winding, batched
exactly like the lines but without BEF_LINES, so the same scenetris path
rasterises it as geometry.  The shader is expected to be an ordered-dither
program (scripts/hover.shader -> glsl/ftesurf_ditherfill.glsl): the alpha
argument is the dither COVERAGE, not a blend factor, which is what lets forty
overlapping faces of one hull stipple over each other without a single sort
decision.  Vertices carry the colour and the coverage because rgbgen vertex
plus the default ALPHA_GEN_VERTEX put both in v_colour, which is all the
program reads.

n<3 is the caller's degeneracy answer (a supporting bevel plane has no face of
its own) and is re-tested here so the helper is safe on its own.
*/
void CLQ1_DrawPolyFan(shader_t *shader, vecV_t *verts, int n, float r, float g, float b, float a)
{
	scenetris_t *t;
	int flags = BEF_NODLIGHT|BEF_NOSHADOWS;
	int i, idx;

	if (!shader || n < 3)
		return;

	if (cl_numstris && cl_stris[cl_numstris-1].shader == shader && cl_stris[cl_numstris-1].flags == flags
		&& cl_stris[cl_numstris-1].numvert + n <= MAX_INDICIES)
		t = &cl_stris[cl_numstris-1];
	else
	{
		if (cl_numstris == cl_maxstris)
		{
			cl_maxstris += 8;
			cl_stris = BZ_Realloc(cl_stris, sizeof(*cl_stris)*cl_maxstris);
		}
		t = &cl_stris[cl_numstris++];
		t->shader = shader;
		t->numidx = 0;
		t->numvert = 0;
		t->firstidx = cl_numstrisidx;
		t->firstvert = cl_numstrisvert;
		t->flags = flags;
	}
	if (cl_numstrisvert + n > cl_maxstrisvert)
		cl_stris_ExpandVerts(cl_numstrisvert + n);
	if (cl_maxstrisidx < cl_numstrisidx+3*(n-2))
	{
		cl_maxstrisidx = cl_numstrisidx+3*(n-2);
		cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
	}

	for (i = 0; i < n; i++)
	{
		VectorCopy(verts[i], cl_strisvertv[cl_numstrisvert+i]);
		cl_strisvertt[cl_numstrisvert+i][0] = 0;
		cl_strisvertt[cl_numstrisvert+i][1] = 0;
		cl_strisvertc[cl_numstrisvert+i][0] = r;
		cl_strisvertc[cl_numstrisvert+i][1] = g;
		cl_strisvertc[cl_numstrisvert+i][2] = b;
		cl_strisvertc[cl_numstrisvert+i][3] = a;
	}
	for (i = 1; i+1 < n; i++)
	{
		idx = cl_numstrisvert - t->firstvert;
		cl_strisidx[cl_numstrisidx++] = idx+0;
		cl_strisidx[cl_numstrisidx++] = idx+i;
		cl_strisidx[cl_numstrisidx++] = idx+i+1;
	}

	t->numvert += n;
	t->numidx = cl_numstrisidx - t->firstidx;
	cl_numstrisvert += n;
}
/*FTESurf Patch 1201: a winding's outline, one closed loop of lines (n verts, 2n indices).
  Each vertex is pulled 1/512 of the way to the eye: the same pixels at a nearer depth, so an
  edge lying on a drawn face does not z-fight it.  polygonoffset reaches filled polygons only
  (gl_backend.c enables GL_POLYGON_OFFSET_FILL), never a GL_LINES batch.*/
void CLQ1_DrawPolyEdges(shader_t *shader, vecV_t *verts, int n, float r, float g, float b, float a)
{
	scenetris_t *t;
	int flags = BEF_NODLIGHT|BEF_NOSHADOWS|BEF_LINES;
	int i, idx;
	vec3_t d;

	if (!shader || n < 2)
		return;

	if (cl_numstris && cl_stris[cl_numstris-1].shader == shader && cl_stris[cl_numstris-1].flags == flags
		&& cl_stris[cl_numstris-1].numvert + n <= MAX_INDICIES)
		t = &cl_stris[cl_numstris-1];
	else
	{
		if (cl_numstris == cl_maxstris)
		{
			cl_maxstris += 8;
			cl_stris = BZ_Realloc(cl_stris, sizeof(*cl_stris)*cl_maxstris);
		}
		t = &cl_stris[cl_numstris++];
		t->shader = shader;
		t->numidx = 0;
		t->numvert = 0;
		t->firstidx = cl_numstrisidx;
		t->firstvert = cl_numstrisvert;
		t->flags = flags;
	}
	if (cl_numstrisvert + n > cl_maxstrisvert)
		cl_stris_ExpandVerts(cl_numstrisvert + n);
	if (cl_maxstrisidx < cl_numstrisidx+2*n)
	{
		cl_maxstrisidx = cl_numstrisidx+2*n;
		cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
	}

	for (i = 0; i < n; i++)
	{
		VectorSubtract(r_refdef.vieworg, verts[i], d);
		VectorMA(verts[i], 1.0f/512, d, cl_strisvertv[cl_numstrisvert+i]);
		cl_strisvertt[cl_numstrisvert+i][0] = 0;
		cl_strisvertt[cl_numstrisvert+i][1] = 0;
		cl_strisvertc[cl_numstrisvert+i][0] = r;
		cl_strisvertc[cl_numstrisvert+i][1] = g;
		cl_strisvertc[cl_numstrisvert+i][2] = b;
		cl_strisvertc[cl_numstrisvert+i][3] = a;
	}
	idx = cl_numstrisvert - t->firstvert;
	for (i = 0; i < n; i++)
	{
		cl_strisidx[cl_numstrisidx++] = idx+i;
		cl_strisidx[cl_numstrisidx++] = idx+(i+1)%n;
	}

	t->numvert += n;
	t->numidx = cl_numstrisidx - t->firstidx;
	cl_numstrisvert += n;
}

/*FTESurf Patch 1201: how surf_view and ent_view draw brush faces.  Bit 1: translucent planes
  instead of Patch 331's ordered dither (the coverage becomes the opacity).  Bit 0: every face
  edged too; ent_view's hover and clip hulls were always edged, so it adds the in-view set's.*/
cvar_t surf_view_style = CVARFD("surf_view_style", "1", CVAR_ARCHIVE, "How surf_view and ent_view draw surfaces. 0 dotted fill, 1 dotted fill with edges, 2 see-through planes, 3 see-through planes with edges.");
#define OVERLAY_EDGES(s)	((s) & 1)
#define OVERLAY_BLEND(s)	((s) & 2)
static const char *CLQ1_OverlayStyleName (int style)
{
	static const char *names[4] = {"dither", "dither + edges", "translucent", "translucent + edges"};
	return names[style & 3];
}
//a blended plane, no depth write.  `sort additive`: after BLEND, so glass or water behind a plane
//cannot paint over it; polygonoffset alone makes it a DECAL (Shader_Finish), drawn before them.
static shader_t *CLQ1_OverlayBlend (const char *name, qboolean twosided)
{
	return R_RegisterShader(name, SUF_NONE, twosided ?
		"{\n"
			"polygonoffset\n"
			"sort additive\n"
			"cull disable\n"
			"{\n"
				"map $whiteimage\n"
				"rgbgen vertex\n"
				"alphagen vertex\n"
				"blendfunc blend\n"
			"}\n"
		"}\n" :
		"{\n"
			"polygonoffset\n"
			"sort additive\n"
			"{\n"
				"map $whiteimage\n"
				"rgbgen vertex\n"
				"alphagen vertex\n"
				"blendfunc blend\n"
			"}\n"
		"}\n");
}
void CLQ1_AddSpriteQuad(shader_t *shader, vec3_t mid, float radius)
{
	float r=1, g=1, b=1;
	scenetris_t *t;
	int flags = BEF_NODLIGHT|BEF_NOSHADOWS;

	if (cl_numstris && cl_stris[cl_numstris-1].shader == shader && cl_stris[cl_numstris-1].flags == flags && cl_stris[cl_numstris-1].numvert + 4 <= MAX_INDICIES)
		t = &cl_stris[cl_numstris-1];
	else
	{
		if (cl_numstris == cl_maxstris)
		{
			cl_maxstris+=8;
			cl_stris = BZ_Realloc(cl_stris, sizeof(*cl_stris)*cl_maxstris);
		}
		t = &cl_stris[cl_numstris++];
		t->shader = shader;
		t->firstidx = cl_numstrisidx;
		t->firstvert = cl_numstrisvert;
		t->numvert = 0;
		t->numidx = 0;
		t->flags = flags;
	}

	if (cl_numstrisidx+6 > cl_maxstrisidx)
	{
		cl_maxstrisidx=cl_numstrisidx+6 + 64;
		cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
	}
	if (cl_numstrisvert+4 > cl_maxstrisvert)
		cl_stris_ExpandVerts(cl_maxstrisvert+64);

	{
		VectorMA(mid, radius, vright,     cl_strisvertv[cl_numstrisvert]);
		VectorMA(cl_strisvertv[cl_numstrisvert], radius, vup,   cl_strisvertv[cl_numstrisvert]);
		Vector4Set(cl_strisvertc[cl_numstrisvert], r, g, b, 0.2);
		Vector2Set(cl_strisvertt[cl_numstrisvert], 1, 1);
		cl_numstrisvert++;

		VectorMA(mid, radius, vright,  cl_strisvertv[cl_numstrisvert]);
		VectorMA(cl_strisvertv[cl_numstrisvert], -radius, vup, cl_strisvertv[cl_numstrisvert]);
		Vector4Set(cl_strisvertc[cl_numstrisvert], r, g, b, 0.2);
		Vector2Set(cl_strisvertt[cl_numstrisvert], 1, 0);
		cl_numstrisvert++;

		VectorMA(mid, -radius, vright,    cl_strisvertv[cl_numstrisvert]);
		VectorMA(cl_strisvertv[cl_numstrisvert], -radius, vup,  cl_strisvertv[cl_numstrisvert]);
		Vector4Set(cl_strisvertc[cl_numstrisvert], r, g, b, 0.2);
		Vector2Set(cl_strisvertt[cl_numstrisvert], 0, 0);
		cl_numstrisvert++;

		VectorMA(mid, -radius, vright,    cl_strisvertv[cl_numstrisvert]);
		VectorMA(cl_strisvertv[cl_numstrisvert], radius, vup,   cl_strisvertv[cl_numstrisvert]);
		Vector4Set(cl_strisvertc[cl_numstrisvert], r, g, b, 0.2);
		Vector2Set(cl_strisvertt[cl_numstrisvert], 0, 1);
		cl_numstrisvert++;
	}

	/*build the triangles*/
	cl_strisidx[cl_numstrisidx++] = t->numvert + 0;
	cl_strisidx[cl_numstrisidx++] = t->numvert + 1;
	cl_strisidx[cl_numstrisidx++] = t->numvert + 2;

	cl_strisidx[cl_numstrisidx++] = t->numvert + 0;
	cl_strisidx[cl_numstrisidx++] = t->numvert + 2;
	cl_strisidx[cl_numstrisidx++] = t->numvert + 3;


	t->numidx = cl_numstrisidx - t->firstidx;
	t->numvert += 4;
}
#include "shader.h"
void CL_DrawDebugPlane(float *normal, float dist, float r, float g, float b, qboolean enqueue)
{
	const float radius = 8192;	//infinite is quite small nowadays.
	scenetris_t *t;
	if (!enqueue)
		cl_numstris = 0;

	if (cl_numstris == cl_maxstris)
	{
		cl_maxstris+=8;
		cl_stris = BZ_Realloc(cl_stris, sizeof(*cl_stris)*cl_maxstris);
	}
	t = &cl_stris[cl_numstris++];
	t->shader = R_RegisterShader("testplane", SUF_NONE, "{\n{\nmap $whiteimage\nrgbgen vertex\nalphagen vertex\nblendfunc add\nnodepth\n}\n}\n");
	t->firstidx = cl_numstrisidx;
	t->firstvert = cl_numstrisvert;
	t->numvert = 0;
	t->numidx = 0;

	if (cl_numstrisidx+6 > cl_maxstrisidx)
	{
		cl_maxstrisidx=cl_numstrisidx+6 + 64;
		cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
	}
	if (cl_numstrisvert+4 > cl_maxstrisvert)
		cl_stris_ExpandVerts(cl_maxstrisvert+64);

	{
		vec3_t tmp = {0,0.04,0.96};
		vec3_t right, forward;
		CrossProduct(normal, tmp, right);
		VectorNormalize(right);
		CrossProduct(normal, right, forward);
		VectorNormalize(forward);

		VectorScale(                        normal,    dist,      cl_strisvertv[cl_numstrisvert]);
		VectorMA(cl_strisvertv[cl_numstrisvert], radius, right,     cl_strisvertv[cl_numstrisvert]);
		VectorMA(cl_strisvertv[cl_numstrisvert], radius, forward,   cl_strisvertv[cl_numstrisvert]);
		Vector4Set(cl_strisvertc[cl_numstrisvert], r, g, b, 0.2);
		cl_numstrisvert++;

		VectorScale(                             normal,    dist, cl_strisvertv[cl_numstrisvert]);
		VectorMA(cl_strisvertv[cl_numstrisvert], radius, right,  cl_strisvertv[cl_numstrisvert]);
		VectorMA(cl_strisvertv[cl_numstrisvert], -radius, forward, cl_strisvertv[cl_numstrisvert]);
		Vector4Set(cl_strisvertc[cl_numstrisvert], r, g, b, 0.2);
		cl_numstrisvert++;

		VectorScale(                             normal,    dist, cl_strisvertv[cl_numstrisvert]);
		VectorMA(cl_strisvertv[cl_numstrisvert], -radius, right,    cl_strisvertv[cl_numstrisvert]);
		VectorMA(cl_strisvertv[cl_numstrisvert], -radius, forward,  cl_strisvertv[cl_numstrisvert]);
		Vector4Set(cl_strisvertc[cl_numstrisvert], r, g, b, 0.2);
		cl_numstrisvert++;

		VectorScale(                             normal,    dist, cl_strisvertv[cl_numstrisvert]);
		VectorMA(cl_strisvertv[cl_numstrisvert], -radius, right,    cl_strisvertv[cl_numstrisvert]);
		VectorMA(cl_strisvertv[cl_numstrisvert], radius, forward,   cl_strisvertv[cl_numstrisvert]);
		Vector4Set(cl_strisvertc[cl_numstrisvert], r, g, b, 0.2);
		cl_numstrisvert++;
	}




	/*build the triangles*/
	cl_strisidx[cl_numstrisidx++] = t->numvert + 0;
	cl_strisidx[cl_numstrisidx++] = t->numvert + 1;
	cl_strisidx[cl_numstrisidx++] = t->numvert + 2;

	cl_strisidx[cl_numstrisidx++] = t->numvert + 0;
	cl_strisidx[cl_numstrisidx++] = t->numvert + 2;
	cl_strisidx[cl_numstrisidx++] = t->numvert + 3;


	t->numidx = cl_numstrisidx - t->firstidx;
	t->numvert += 4;

	if (!enqueue)
	{
//		int oldents = cl_numvisedicts;
//		cl_numvisedicts = 0;
		r_refdef.scenevis = NULL;
		BE_DrawWorld(NULL);
		cl_numstris = 0;
//		cl_numvisedicts = oldents;
	}
}
void CLQ1_AddOrientedCube(shader_t *shader, vec3_t mins, vec3_t maxs, float *matrix, float r, float g, float b, float a)
{
	int v;
	scenetris_t *t;
	vec3_t corner;
	int flags = BEF_NODLIGHT|BEF_NOSHADOWS;

	if (!r && !g && !b)
		return;

	/*reuse the previous trigroup if its the same shader*/
	if (cl_numstris && cl_stris[cl_numstris-1].shader == shader && cl_stris[cl_numstris-1].flags == flags && cl_stris[cl_numstris-1].numvert + 8 <= MAX_INDICIES)
		t = &cl_stris[cl_numstris-1];
	else
	{
		if (cl_numstris == cl_maxstris)
		{
			cl_maxstris += 8;
			cl_stris = BZ_Realloc(cl_stris, sizeof(*cl_stris)*cl_maxstris);
		}
		t = &cl_stris[cl_numstris++];
		t->shader = shader;
		t->numidx = 0;
		t->numvert = 0;
		t->firstidx = cl_numstrisidx;
		t->firstvert = cl_numstrisvert;
		t->flags = flags;
	}


	if (cl_numstrisvert + 8 > cl_maxstrisvert)
		cl_stris_ExpandVerts(cl_numstrisvert + 8 + 1024);

	if (cl_maxstrisidx < cl_numstrisidx+6*6)
	{
		cl_maxstrisidx = cl_numstrisidx + 6*6 + 1024;
		cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
	}


	for (v = 0; v < 8; v++)
	{
		corner[0] = (v & 1)?mins[0]:maxs[0];
		corner[1] = (v & 2)?mins[1]:maxs[1];
		corner[2] = (v & 4)?mins[2]:maxs[2];
		if (matrix)
			Matrix3x4_RM_Transform3(matrix, corner, cl_strisvertv[cl_numstrisvert+v]);
		else
			VectorCopy(corner, cl_strisvertv[cl_numstrisvert+v]);

		cl_strisvertt[cl_numstrisvert+v][0] = 0;
		cl_strisvertt[cl_numstrisvert+v][1] = 0;

		cl_strisvertc[cl_numstrisvert+v][0] = r;
		cl_strisvertc[cl_numstrisvert+v][1] = g;
		cl_strisvertc[cl_numstrisvert+v][2] = b;
		cl_strisvertc[cl_numstrisvert+v][3] = a;
	}

	/*top*/
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+2 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+1 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+0 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+3 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+1 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+2 - t->firstvert;

	/*bottom*/
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+4 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+5 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+6 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+6 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+5 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+7 - t->firstvert;

	/*'left'*/
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+5 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+4 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+0 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+1 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+5 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+0 - t->firstvert;

	/*right*/
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+2 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+6 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+7 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+2 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+7 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+3 - t->firstvert;

	/*urm, the other way*/
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+2 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+4 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+6 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+4 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+2 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+0 - t->firstvert;

	/*and its oposite*/
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+7 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+5 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+3 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+1 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+3 - t->firstvert;
	cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+5 - t->firstvert;

	t->numvert += 8;
	t->numidx = cl_numstrisidx - t->firstidx;
	cl_numstrisvert += 8;
}
#include "pr_common.h"
void CLQ1_AddVisibleBBoxes(void)
{
	world_t *w;
	wedict_t *e;
	int i;
	shader_t *s;
	vec3_t min, max, size;

	#pragma message("Temporary Code: BBoxes calling R2D_Flush")
	/*
	* HACK(fhomolka): For some reason, bboxes like to mess with progs-drawn Polygons.
	* The clean way would be to understand WHY they mess with eachother, for now this must do.
	* TODO(fhomolka)
	* Comment by Spike: "qc's polys should have been flushed inside renderscene"
	*/
	if(R2D_Flush) R2D_Flush();

	switch(r_showbboxes.ival & 3)
	{
	default:
		return;

	#ifndef CLIENTONLY
	case 1:
		w = &sv.world;
		break;
	#endif
	#ifdef CSQC_DAT
	case 2:
		{
			extern world_t csqc_world;
			w = &csqc_world;
		}
		break;
	#endif
	case 3:
		{
			inframe_t *frame;
			packet_entities_t *pak;
			entity_state_t *state;
			model_t *mod;
			s = R_RegisterShader("bboxshader", SUF_NONE,
				"{\n"
					"polygonoffset\n"
					"sort additive\n"
					"{\n"
						"map $whiteimage\n"
						"blendfunc add\n"
						"rgbgen vertex\n"
						"alphagen vertex\n"
					"}\n"
				"}\n");
			frame = &cl.inframes[cl.parsecount & UPDATE_MASK];
			pak = &frame->packet_entities;

			for (i=0 ; i<pak->num_entities ; i++)
			{
				state = &pak->entities[i];

				if (state->solidsize == ES_SOLID_NOT && !state->skinnum)
					continue;

				if (state->solidsize == ES_SOLID_BSP)
				{	/*bsp model size*/
					if (state->modelindex <= 0)
						continue;
					if (!cl.model_precache[state->modelindex])
						continue;
					/*this makes non-inline bsp objects non-solid for prediction*/
					if ((cls.fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS) || ((*cl.model_precache[state->modelindex]->name == '*' || cl.model_precache[state->modelindex]->numsubmodels) && cl.model_precache[state->modelindex]->hulls[1].firstclipnode))
					{
						mod = cl.model_precache[state->modelindex];
						VectorAdd(state->origin, mod->mins, min);
						VectorAdd(state->origin, mod->maxs, max);
						CLQ1_AddOrientedCube(s, min, max, NULL, 0.1, 0, 0, 1);
					}
				}
				else
				{
					/*don't bother with angles*/
					COM_DecodeSize(state->solidsize, min, max);
					VectorAdd(state->origin, min, min);
					VectorAdd(state->origin, max, max);
					CLQ1_AddOrientedCube(s, min, max, NULL, 0.1, 0, 0, 1);

					COM_DecodeSize(state->solidsize, min, max);
					VectorAdd(state->u.q1.predorg, min, min);
					VectorAdd(state->u.q1.predorg, max, max);
					CLQ1_AddOrientedCube(s, min, max, NULL, 0, 0, 0.1, 1);
				}
			}
		}
		return;
	}

	if (!w->progs)
		return;
	
	s = R_RegisterShader("bboxshader", SUF_NONE,
		"{\n"
			"polygonoffset\n"
			"sort additive\n"
			"{\n"
				"map $whiteimage\n"
				"blendfunc add\n"
				"rgbgen vertex\n"
				"alphagen vertex\n"
			"}\n"
		"}\n");
	for (i = 1; i < w->num_edicts; i++)
	{
		e = WEDICT_NUM_PB(w->progs, i);
		if (ED_ISFREE(e))
			continue;

		if (r_showbboxes.ival & 4)
		{
			//shows the hulls instead

			/*mins is easy*/
			VectorAdd(e->v->origin, e->v->mins, min);

			/*maxs is weeeeird*/
			VectorSubtract (e->v->maxs, e->v->mins, size);
			if (size[0] < 3)
				VectorCopy(min, max);
			else if (size[0] <= 32)
			{
				max[0] = min[0] + 32;
				max[1] = min[1] + 32;
				max[2] = min[2] + 56;
			}
			else
			{
				max[0] = min[0] + 64;
				max[1] = min[1] + 64;
				max[2] = min[2] + 88;
			}
		}
		else
		{
			if (e->v->solid == SOLID_BSP)
			{
				VectorCopy(e->v->absmin, min);
				VectorCopy(e->v->absmax, max);
			}
			else
			{
				VectorAdd(e->v->origin, e->v->mins, min);
				VectorAdd(e->v->origin, e->v->maxs, max);
			}
		}
		if (e->xv->geomtype == GEOMTYPE_CAPSULE)
		{
			float rad = ((e->v->maxs[0]-e->v->mins[0]) + (e->v->maxs[1]-e->v->mins[1]))/4.0;
			float height = (e->v->maxs[2]-e->v->mins[2])/2;
			float matrix[12] = {1,0,0,0,0,1,0,0,0,0,1,0};
			matrix[3] = e->v->origin[0];
			matrix[7] = e->v->origin[1];
			matrix[11] = e->v->origin[2] + (e->v->maxs[2]-height);
			CLQ1_AddOrientedCylinder(s, rad*2, height*2, true, matrix, (e->v->solid || e->v->movetype)?0.1:0, (e->v->movetype == MOVETYPE_STEP || e->v->movetype == MOVETYPE_TOSS || e->v->movetype == MOVETYPE_BOUNCE)?0.1:0, ((int)e->v->flags & (FL_ONGROUND | ((e->v->movetype == MOVETYPE_STEP)?FL_FLY:0)))?0.1:0, 1);
		}
		else
		{
			if (!e->v->solid && !e->v->movetype)
			{
				vec3_t ep = {1,1,1};
				VectorAdd(max, ep, max);
				VectorSubtract(min, ep, min);
				CLQ1_AddOrientedCube(s, min, max, NULL, 0, 0.1, 0, 1);
			}
			else
				CLQ1_AddOrientedCube(s, min, max, NULL, (e->v->solid || e->v->movetype)?0.1:0, (e->v->movetype == MOVETYPE_STEP || e->v->movetype == MOVETYPE_TOSS || e->v->movetype == MOVETYPE_BOUNCE)?0.1:0, ((int)e->v->flags & (FL_ONGROUND | ((e->v->movetype == MOVETYPE_STEP)?FL_FLY:0)))?0.1:0, 1);
		}
	}
}

//nettest Patch 56: draw the convex-hull collision geometry of SOLID_PHYSICS_TRIMESH props
//as green lines (r_showhull) so the actual player-collision shape is visible. The hull
//surface triangles are baked into the model at load (com_mesh.c Mod_BuildHullPlanes); here
//each vert is rotated by the entity angles, scaled, and translated to world — the SAME
//transform World_HullTrace uses, so the lines land exactly on what the player collides with.
static void CLQ1_HullVizVert(vec3_t out, const vec3_t src, vec3_t axis[3], const vec3_t origin, float sc)
{
	out[0] = origin[0] + sc*(src[0]*axis[0][0] + src[1]*axis[1][0] + src[2]*axis[2][0]);
	out[1] = origin[1] + sc*(src[0]*axis[0][1] + src[1]*axis[1][1] + src[2]*axis[2][1]);
	out[2] = origin[2] + sc*(src[0]*axis[0][2] + src[1]*axis[1][2] + src[2]*axis[2][2]);
}
//nettest Patch 60: 12 edges of a box, as pairs of corner indices (see cv[] below).
static const int CLQ1_BoxEdges[12][2] =
{
	{0,1},{1,2},{2,3},{3,0},	//bottom
	{4,5},{5,6},{6,7},{7,4},	//top
	{0,4},{1,5},{2,6},{3,7}		//verticals
};
void CLQ1_AddVisibleHulls(void)
{
	static int hullviz_lastshow = 0;
	world_t *w = NULL;
	wedict_t *e;
	model_t *mod;
	shader_t *s;
	int i, t, solid, showdecomp;
	vec3_t axis[3], v0, v1, v2, cv[8];
	float sc;
	qboolean diag;
	static cvar_t *r_propcol;

	if (!(r_showhull.ival & 3))
	{
		hullviz_lastshow = 0;	//re-print the hull-state summary next time it's toggled on
		return;
	}
	diag = (r_showhull.ival != hullviz_lastshow);	//one-shot console summary on (re)enable
	hullviz_lastshow = r_showhull.ival;
	//nettest Patch 61: show the per-submesh DECOMPOSITION (mode 3) when active, else the single hull.
	if (!r_propcol) r_propcol = Cvar_Get("sv_prop_collision", "2", CVAR_SERVERINFO, NULL);
	showdecomp = (r_propcol && r_propcol->ival == 3);
	if (R2D_Flush) R2D_Flush();

	switch (r_showhull.ival & 3)
	{
#ifndef CLIENTONLY
	case 1:
		w = &sv.world;
		break;
#endif
#ifdef CSQC_DAT
	case 2:
		{
			extern world_t csqc_world;
			w = &csqc_world;
		}
		break;
#endif
	default:
		return;
	}
	if (!w || !w->progs)
		return;

	//nettest Patch 101: OPAQUE lines (was `sort additive` + `blendfunc add`).  A hull wireframe is
	//dense, self-overlapping thin geometry, so every crossing line paid a blend — pure overdraw on a
	//debug view whose whole point is to be cheap enough to leave on.  Opaque lines also READ better:
	//additive blending washed overlapping edges toward white and hid the per-piece decomposition hues.
	//`alphagen vertex` dropped with the blendfunc — with nothing to blend against, alpha is unused
	//(CLQ1_DrawLine writes a=1 for every hull line anyway).  `rgbgen vertex` KEPT: the per-piece
	//decomposition colours and the green/yellow single-hull-vs-fallback-box distinction ride on it.
	//`polygonoffset` KEPT: it is what stops the lines z-fighting with the surface they hug.
	s = R_RegisterShader("hullshader", SUF_NONE,
		"{\n"
			"polygonoffset\n"
			"{\n"
				"map $whiteimage\n"
				"rgbgen vertex\n"
			"}\n"
		"}\n");

	for (i = 1; i < w->num_edicts; i++)
	{
		e = WEDICT_NUM_PB(w->progs, i);
		if (ED_ISFREE(e))
			continue;
		solid = e->v->solid;
		if ((solid != SOLID_PHYSICS_TRIMESH && solid != SOLID_PHYSICS_BOX) || !e->v->modelindex)
			continue;

		//nettest Patch 69: cull props far from the view so a prop-dense scene doesn't overflow the
		//(unbounded) scenetris LINE buffer — without this, once enough distant props piled lines in,
		//the near hulls stopped drawing too. r_showhull_maxdist 0 = unlimited (old behaviour). Squared
		//compare avoids the sqrt. Debug-viz ONLY — collision (Get_CModel hull) is unaffected.
		//
		//nettest Patch 101: HOISTED ABOVE Get_CModel (was below it).  Get_CModel is NOT free: for a
		//model that is still loading it calls COM_WorkerPartialSync and BLOCKS THE RENDER THREAD until
		//the worker finishes — and a heavy concave prop's load includes its whole ACD decomposition
		//(up to 64 QuickHull builds).  That is the "first sight of a big prop hitches" stall.  Testing
		//the cheap distance/frustum rejects first means we never even ask about props we are not going
		//to draw.  (This loop runs EVERY frame over EVERY edict, so the order matters a lot.)
		if (r_showhull_maxdist.value > 0)
		{
			vec3_t hd;
			VectorSubtract(e->v->origin, r_refdef.vieworg, hd);
			if (DotProduct(hd, hd) > r_showhull_maxdist.value * r_showhull_maxdist.value)
				continue;
		}

		//nettest Patch 101: PEEK, don't Get.  Get_CModel BLOCKS the render thread
		//(COM_WorkerPartialSync) until a still-loading model finishes — and a heavy concave prop's load
		//runs its entire ACD decomposition (up to 64 QuickHull builds), which is the multi-second
		//"hitch the first time I look at the van with r_showhull on".  A debug wireframe has no business
		//stalling the frame for that: peek, and if the model is not ready yet just skip it this frame.
		//It draws itself in a later frame the moment the worker is done, which is exactly the existing
		//behaviour anyway (the hull pops in when the load completes) — minus the stall.
		//Peek never kicks the load; the prop's real collision/render path already does that.
		mod = w->Peek_CModel ? w->Peek_CModel(w, e->v->modelindex) : w->Get_CModel(w, e->v->modelindex);
		if (!mod)
			continue;

		//nettest Patch 101: FRUSTUM cull.  r_showhull_maxdist alone is a RAW RADIUS, so hulls
		//BEHIND the camera were still fully rebuilt every frame — for a decomposed prop that is
		//pieces x tris x 3 lines of pure CPU work thrown away by the rasteriser.  R_CullSphere (not
		//R_CullEntityBox): there is no entity_t here, the sphere test is 4 dot products, and it has
		//no inside-out failure mode.
		//The +32 slack absorbs a one-frame frustum staleness: this runs from CL_LinkPacketEntities,
		//which CL_EmitEntities calls BEFORE R_SetFrustum runs for this frame, so r_refdef.frustum is
		//still last frame's.  Slack keeps a fast turn from popping hulls at the screen edge.
		{
			float hullrad = mod->radius * ((e->xv->scale > 0) ? e->xv->scale : 1);
			if (R_CullSphere(e->v->origin, hullrad + 32))
				continue;
		}

		//one-shot readout so a "blank" prop reports WHY (hulltris==0 -> no hull viz; a
		//SOLID_PHYSICS_BOX prop draws its oriented box instead). Fires once per (re)enable.
		if (diag)
			Con_Printf("r_showhull: %s solid=%i hullplanes=%i hulltris=%i hulls=%i\n",
				mod->name, solid, mod->numhullplanes, mod->numhulltris, mod->numhulls);

		//nettest Patch 64: these are SOLID_PHYSICS_TRIMESH/BOX (alias) props — build the viz
		//basis with r_meshpitch (AngleVectorsMesh) like the collision + render, so the debug
		//lines land on the actual collision surface when the prop is pitched/rolled.
		//FTESurf Patch 1027: a Source model is drawn, and pmove collides it, with Source's pitch.
		if (mod->engineflags & MDLF_SOURCEPITCH)
			AngleVectors(e->v->angles, axis[0], axis[1], axis[2]);
		else
			AngleVectorsMesh(e->v->angles, axis[0], axis[1], axis[2]);
		VectorNegate(axis[1], axis[1]);

		if (showdecomp && mod->numhulls > 0)
		{	//convex DECOMPOSITION (mode 3) — each per-submesh piece in a cycling color, so the
			//concave breakup (van body vs wheels) is visible. This is what mode 3 collides with.
			static const float hue[6][3] = {{0,1,0},{0,1,1},{1,0,1},{1,1,0},{1,0.5,0},{0.4,0.7,1}};
			int hh;
			sc = e->xv->scale;
			if (sc <= 0)
				sc = 1;
			for (hh = 0; hh < mod->numhulls; hh++)
			{
				const convhull_t *ch = &mod->convhulls[hh];
				const float *col = hue[hh % 6];
				for (t = 0; t < ch->numtris; t++)
				{
					CLQ1_HullVizVert(v0, ch->tris[t*3+0], axis, e->v->origin, sc);
					CLQ1_HullVizVert(v1, ch->tris[t*3+1], axis, e->v->origin, sc);
					CLQ1_HullVizVert(v2, ch->tris[t*3+2], axis, e->v->origin, sc);
					CLQ1_DrawLine(s, v0, v1, col[0], col[1], col[2], 1);
					CLQ1_DrawLine(s, v1, v2, col[0], col[1], col[2], 1);
					CLQ1_DrawLine(s, v2, v0, col[0], col[1], col[2], 1);
				}
			}
		}
		else if (mod->numhulltris > 0 && mod->hulltris)
		{	//single convex-hull surface (green) — the mode-2 player-collision shape
			sc = e->xv->scale;
			if (sc <= 0)
				sc = 1;
			for (t = 0; t < mod->numhulltris; t++)
			{
				CLQ1_HullVizVert(v0, mod->hulltris[t*3+0], axis, e->v->origin, sc);
				CLQ1_HullVizVert(v1, mod->hulltris[t*3+1], axis, e->v->origin, sc);
				CLQ1_HullVizVert(v2, mod->hulltris[t*3+2], axis, e->v->origin, sc);
				CLQ1_DrawLine(s, v0, v1, 0, 1, 0, 1);
				CLQ1_DrawLine(s, v1, v2, 0, 1, 0, 1);
				CLQ1_DrawLine(s, v2, v0, 0, 1, 0, 1);
			}
		}
		else
		{	//no hull (SOLID_PHYSICS_BOX .mdl/cabinet, or a hull-less prop) -> the oriented bbox
			//(yellow). e->v->mins/maxs are already world-scale (setsize), so sc=1 here.
			vec3_t mn, mx;
			VectorCopy(e->v->mins, mn);
			VectorCopy(e->v->maxs, mx);
			VectorSet(cv[0], mn[0], mn[1], mn[2]);
			VectorSet(cv[1], mx[0], mn[1], mn[2]);
			VectorSet(cv[2], mx[0], mx[1], mn[2]);
			VectorSet(cv[3], mn[0], mx[1], mn[2]);
			VectorSet(cv[4], mn[0], mn[1], mx[2]);
			VectorSet(cv[5], mx[0], mn[1], mx[2]);
			VectorSet(cv[6], mx[0], mx[1], mx[2]);
			VectorSet(cv[7], mn[0], mx[1], mx[2]);
			for (t = 0; t < 8; t++)
			{
				vec3_t tmp;
				CLQ1_HullVizVert(tmp, cv[t], axis, e->v->origin, 1);
				VectorCopy(tmp, cv[t]);
			}
			for (t = 0; t < 12; t++)
				CLQ1_DrawLine(s, cv[CLQ1_BoxEdges[t][0]], cv[CLQ1_BoxEdges[t][1]], 1, 1, 0, 1);
		}
	}
}

/*
==================================================
r_showbrushes				FTESurf Patch 319

Draw WORLD BRUSH collision hulls as wireframe.

Why this had to exist.  The surf_boreas invisible wall is a worldspawn PLAYERCLIP
brush textured nodraw, and VBSP strips nodraw faces out of the face lump
altogether -- the brush has no surface, no texture and no renderable geometry of
any kind.  "Turning on tool brushes shows me nothing" is therefore the correct
result, not a missing setting: there is nothing there to show.  The only surviving
description of the shape is the collision hull, so the only way to see it is to
draw that.

Two modes, and the difference between them is the whole point:
  1  the BRUSH, as it sits in the map.  What the mapper built.
  2  the SWEPT hull -- every plane pushed out by the player box's support in that
     direction, which is exactly what BIH_ClipBoxToBrush's `boxdist` macro does.
     This is the surface your ORIGIN is stopped by, so it hangs below the brush by
     the hull height and out by 16 in x/y, and looks wrong until you remember the
     origin is at your feet.  Mode 2 is what makes Patch 318 visible: without the
     edge bevels the swept hull bulges past the true Minkowski sum along every
     slanted edge (13.93 units on boreas brush 170), and toggling hl2_brushbevels
     on a fresh map load visibly shrinks it.

A bevel plane contributes a degenerate winding in mode 1 -- it supports the hull
along an edge, so it has no face of its own -- which is why mode 1 looks identical
with bevels on and off.  That is correct and is the reason mode 2 exists.
==================================================
*/
cvar_t r_showbrushes			= CVARFD("r_showbrushes", "0", 0, "Show invisible collision shapes as wireframe. 1 as built, 2 the shape your player box actually hits. Orange is player clip, green solid, blue other.");
cvar_t r_showbrushes_dist		= CVARFD("r_showbrushes_dist", "768", 0, "r_showbrushes: only draw brushes within this many units of the view. A whole map's brush hulls will overflow the line buffer and then nothing draws at all.");
cvar_t r_showbrushes_mask		= CVARFD("r_showbrushes_mask", "0", 0, "r_showbrushes: if non-zero, only draw brushes whose contents share a bit with this mask. 65536 (0x10000) is PLAYERCLIP alone, which is usually what you want -- 0 draws every solid brush near you and is unreadable indoors.");
cvar_t r_showbrushes_fill		= CVARFD("r_showbrushes_fill", "0.25", 0, "Fill r_showbrushes shapes with a dotted shade so they look solid. From 0 (wireframe only) to 1 (densest).");

#if defined(Q2BSPS) || defined(Q3BSPS)
struct brushviz_s
{
	shader_t	*shader;
	unsigned int mask;
	int			expand;		//mode 2: offset each plane by the player box support
	vec3_t		hullmins, hullmaxs;
	int			brushes, faces;
	/*FTESurf Patch 331: the dither FILL under the wireframe.  NULL = lines only,
	  the Patch 319 picture exactly.  When set, every face winding also goes out
	  as a triangle fan through an ordered-dither program, and fillalpha is the
	  dither COVERAGE (a bayer threshold fraction), not a blend factor.*/
	shader_t	*fill;
	float		fillalpha;
	int		nolines;	//Patch 331 addendum: fill-only pass (the in-view set)
	qboolean teleport;	//P693: CSQC's entity classname, not brush contents
	qboolean usecolour;	//FTESurf Patch 2325: r_wireframe_clips/_triggers draw in their own colour
	vec3_t colour;
	qboolean transform;
	vec3_t origin, axis[3];
};
static void CLQ1_DrawOneBrush (void *ctx, const q2cbrush_t *brush)
{
	struct brushviz_s *v = ctx;
	vec4_t	planes[512];
	vecV_t	verts[64];
	int		i, j;
	size_t	n;
	float	r, g, b;

	if (v->mask && !(brush->contents & v->mask))
		return;
	if (brush->numsides < 4 || brush->numsides > countof(planes))
		return;

	for (i = 0; i < brush->numsides; i++)
	{
		VectorCopy(brush->brushside[i].plane->normal, planes[i]);
		planes[i][3] = brush->brushside[i].plane->dist;
		if (v->expand)
		{	/*the same offset BIH_ClipBoxToBrush's boxdist macro applies: the box's
			  support in -normal, i.e. the corner that touches this plane first. */
			vec3_t ofs;
			for (j = 0; j < 3; j++)
				ofs[j] = (planes[i][j] < 0) ? v->hullmaxs[j] : v->hullmins[j];
			planes[i][3] -= DotProduct(ofs, planes[i]);
		}
	}

	if (v->usecolour)							{r=v->colour[0]; g=v->colour[1]; b=v->colour[2];}	//FTESurf Patch 2325
	else if (v->teleport)						{r=1.0; g=0.12; b=0.12;}
	else if (brush->contents & FTECONTENTS_PLAYERCLIP)	{r=1.0; g=0.35; b=0.10;}
	else if (brush->contents & FTECONTENTS_SOLID)	{r=0.25; g=0.80; b=0.25;}
	else											{r=0.40; g=0.55; b=1.00;}

	for (i = 0; i < brush->numsides; i++)
	{
		n = Fragment_ClipPlaneToBrush(verts, countof(verts), planes, sizeof(planes[0]), brush->numsides, planes[i]);
		if (n < 3)
			continue;	/*a supporting bevel has no face of its own -- expected*/
		if (v->transform)
		{
			for (j = 0; j < (int)n; j++)
			{
				vec3_t local;
				VectorCopy(verts[j], local);
				VectorCopy(v->origin, verts[j]);
				VectorMA(verts[j], local[0], v->axis[0], verts[j]);
				VectorMA(verts[j], local[1], v->axis[1], verts[j]);
				VectorMA(verts[j], local[2], v->axis[2], verts[j]);
			}
		}
		v->faces++;
		if (!v->nolines)
			CLQ1_DrawPolyEdges(v->shader, verts, (int)n, r, g, b, 1);	//P1201: was a DrawLine per edge
		if (v->fill)
			CLQ1_DrawPolyFan(v->fill, verts, (int)n, r, g, b, v->fillalpha);
	}
	v->brushes++;
}
#endif
void CLQ1_AddVisibleBrushes(void)
{
#if defined(Q2BSPS) || defined(Q3BSPS)
	static int lastshow = 0;
	struct brushviz_s v;
	vec3_t mins, maxs;
	float d;
	qboolean entclips;
	cvar_t *active = Cvar_FindVar("ent_view_active");
	cvar_t *clips = Cvar_FindVar("ent_view_clips");
	cvar_t *dist = Cvar_FindVar("ent_view_dist");

	// Separate from cheat debug settings: ent_view never rewrites r_showbrushes.
	entclips = (!r_showbrushes.ival && active && active->ival && clips && clips->ival);
	if ((!r_showbrushes.ival && !entclips) || !cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED)
	{
		lastshow = 0;
		return;
	}
	if (R2D_Flush)
		R2D_Flush();

	memset(&v, 0, sizeof(v));
	/*same shader as r_showhull: opaque lines with polygonoffset so they do not
	  z-fight the surface they hug, rgbgen vertex for the per-contents colour. */
	v.shader = R_RegisterShader("hullshader", SUF_NONE,
		"{\n"
			"polygonoffset\n"
			"{\n"
				"map $whiteimage\n"
				"rgbgen vertex\n"
			"}\n"
		"}\n");
	/*Patch 331: the dither fill.  Inline script like hullshader's own; the GLSL
	  program it names lives in the gamedir (glsl/ftesurf_ditherfill.glsl), which
	  is the half the mod can retune.*/
	if (entclips && OVERLAY_BLEND(surf_view_style.ival))
	{
		v.fill = CLQ1_OverlayBlend("ftesurf_brushfill_blend", false);	//P1201; r_showbrushes keeps the dither
		v.fillalpha = 0.25;
	}
	else if (entclips || r_showbrushes_fill.value > 0)
	{
		v.fill = R_RegisterShader("ftesurf_brushfill", SUF_NONE,
			"{\n"
				"polygonoffset\n"
				"{\n"
					"program ftesurf_ditherfill\n"
					"map $whiteimage\n"
					"rgbgen vertex\n"
				"}\n"
			"}\n");
		v.fillalpha = entclips ? 0.25 : r_showbrushes_fill.value;
	}
	v.mask = entclips ? (FTECONTENTS_PLAYERCLIP|FTECONTENTS_MONSTERCLIP) : (unsigned int)r_showbrushes_mask.ival;
	v.expand = (!entclips && r_showbrushes.ival == 2);
	/*the player hull, so mode 2 draws the volume THIS player's origin is stopped
	  by. pm_source's defaults; a ducked or otherwise resized player differs, and
	  that is honest -- the swept hull is per-hull, not a property of the brush. */
	VectorSet(v.hullmins, -16, -16, 0);
	VectorSet(v.hullmaxs,  16,  16, 62);

	d = entclips ? ((dist && dist->value > 0) ? dist->value : 1024) : r_showbrushes_dist.value;
	if (d <= 0)
		d = 768;
	VectorSet(mins, r_refdef.vieworg[0]-d, r_refdef.vieworg[1]-d, r_refdef.vieworg[2]-d);
	VectorSet(maxs, r_refdef.vieworg[0]+d, r_refdef.vieworg[1]+d, r_refdef.vieworg[2]+d);

	BIH_EnumBrushes(cl.worldmodel, mins, maxs, CLQ1_DrawOneBrush, &v);

	/*one-shot readout on (re)enable: a blank screen should say WHY. "0 brushes"
	  with a mask set is a mask problem; "0 faces" would be a winding problem. */
	if ((entclips ? 3 : r_showbrushes.ival) != lastshow)
	{
		lastshow = entclips ? 3 : r_showbrushes.ival;
		Con_Printf("r_showbrushes %i: %i brush(es), %i face(s) within %g units, mask 0x%x%s\n",
			r_showbrushes.ival, v.brushes, v.faces, d, v.mask,
			v.expand?" (SWEPT hull: offset by the 32x32x62 player box, so it hangs below the brush)":"");
	}
#endif
}

/*FTESurf Patch 2325 (Lex, 14 Dec: "r_wireframe separate colours for ... trigger and clip brushes"): neither has a face
  the renderer draws (hl2_hidetools gives tool faces a nodraw shader, and world batches drop those), so they cannot ride
  the wireframe pass. Their brushes can: clips from the world's BIH (PLAYERCLIP/MONSTERCLIP contents, as r_showbrushes
  mask 0x30000), triggers from each trigger_* entity's own submodel BIH (its "*N" in the entity lump, posed by its keys,
  as SurfView_Teleports does). Lines only, depth-tested (a see-through line from a scene-tri batch draws nothing:
  Patch 331), within r_wireframe_tools_dist, in r_wireframe_colour_clips / _triggers. r_wireframe on its own shows them too.*/
#if defined(Q2BSPS) || defined(Q3BSPS)
#define WF_TRIGGERS_MAX 1024
static struct
{
	model_t *world;
	int count;
	struct {model_t *mod; vec3_t origin, angles, mins, maxs;} t[WF_TRIGGERS_MAX];
} wf_triggers;
static void CLQ1_WireframeTriggerList(void)
{
	const char *data = Mod_GetEntitiesString(cl.worldmodel);
	char key[256], value[1024], cn[128], mdl[64];
	vec3_t org, ang;
	model_t *mod;
	wf_triggers.world = cl.worldmodel;
	wf_triggers.count = 0;
	while (data && (data = COM_ParseOut(data, key, sizeof(key))) && key[0] == '{')
	{
		*cn = *mdl = 0;
		VectorClear(org);
		VectorClear(ang);
		while ((data = COM_ParseOut(data, key, sizeof(key))) && key[0] != '}')
		{
			if (!(data = COM_ParseOut(data, value, sizeof(value))))
				break;
			if (!strcmp(key, "classname"))
				Q_strncpyz(cn, value, sizeof(cn));
			else if (!strcmp(key, "model"))
				Q_strncpyz(mdl, value, sizeof(mdl));
			else if (!strcmp(key, "origin"))
				sscanf(value, "%f %f %f", &org[0], &org[1], &org[2]);
			else if (!strcmp(key, "angles"))
				sscanf(value, "%f %f %f", &ang[0], &ang[1], &ang[2]);
			else if (!strcmp(key, "angle"))
				ang[1] = atof(value);
		}
		if (!data)
			break;
		if (strncmp(cn, "trigger_", 8) || mdl[0] != '*' || wf_triggers.count >= WF_TRIGGERS_MAX)
			continue;
		mod = Mod_ForName(Mod_FixName(mdl, cl.worldmodel->publicname), MLV_SILENT);
		if (!mod || mod->loadstate != MLS_LOADED || !mod->cnodes)
			continue;
		wf_triggers.t[wf_triggers.count].mod = mod;
		VectorCopy(org, wf_triggers.t[wf_triggers.count].origin);
		VectorCopy(ang, wf_triggers.t[wf_triggers.count].angles);
		VectorAdd(org, mod->mins, wf_triggers.t[wf_triggers.count].mins);	//angles ignored for the cull: a little generous
		VectorAdd(org, mod->maxs, wf_triggers.t[wf_triggers.count].maxs);
		if (ang[0] || ang[1] || ang[2])
		{	//a rotated trigger: cull on the sphere that holds it
			float rad = max(VectorLength(mod->mins), VectorLength(mod->maxs));
			VectorSet(wf_triggers.t[wf_triggers.count].mins, org[0]-rad, org[1]-rad, org[2]-rad);
			VectorSet(wf_triggers.t[wf_triggers.count].maxs, org[0]+rad, org[1]+rad, org[2]+rad);
		}
		wf_triggers.count++;
	}
}
#endif
void CLQ1_AddWireframeTools(void)
{
#if defined(Q2BSPS) || defined(Q3BSPS)
	struct brushviz_s v;
	vec3_t mins, maxs, fwd, right, up;
	vec4_t colour;
	float d;
	int i, k, clips = R_WireframeMode(R_WF_CLIP), triggers = R_WireframeMode(R_WF_TRIGGER), cb = 0, tb = 0, tn = 0;
	static int lastclips, lasttriggers;
	if ((!clips && !triggers) || !cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED || !cl.worldmodel->cnodes)
	{
		lastclips = lasttriggers = 0;
		return;
	}
	if (R2D_Flush)
		R2D_Flush();
	d = R_WireframeToolsDist();
	VectorSet(mins, r_refdef.vieworg[0]-d, r_refdef.vieworg[1]-d, r_refdef.vieworg[2]-d);
	VectorSet(maxs, r_refdef.vieworg[0]+d, r_refdef.vieworg[1]+d, r_refdef.vieworg[2]+d);
	memset(&v, 0, sizeof(v));
	v.shader = R_RegisterShader("hullshader", SUF_NONE,
		"{\n"
			"polygonoffset\n"
			"{\n"
				"map $whiteimage\n"
				"rgbgen vertex\n"
			"}\n"
		"}\n");
	v.usecolour = true;
	if (clips)
	{
		R_WireframeColour(R_WF_CLIP, colour);
		VectorCopy(colour, v.colour);
		v.mask = FTECONTENTS_PLAYERCLIP|FTECONTENTS_MONSTERCLIP;
		BIH_EnumBrushes(cl.worldmodel, mins, maxs, CLQ1_DrawOneBrush, &v);
		cb = v.brushes;
	}
	if (triggers)
	{
		vec3_t all0 = {-131072, -131072, -131072}, all1 = {131072, 131072, 131072};
		if (wf_triggers.world != cl.worldmodel)
			CLQ1_WireframeTriggerList();
		R_WireframeColour(R_WF_TRIGGER, colour);
		VectorCopy(colour, v.colour);
		v.mask = 0;
		for (i = 0; i < wf_triggers.count; i++)
		{
			for (k = 0; k < 3; k++)
				if (wf_triggers.t[i].maxs[k] < mins[k] || wf_triggers.t[i].mins[k] > maxs[k])
					break;
			if (k < 3)
				continue;
			v.transform = (wf_triggers.t[i].origin[0] || wf_triggers.t[i].origin[1] || wf_triggers.t[i].origin[2] ||
				wf_triggers.t[i].angles[0] || wf_triggers.t[i].angles[1] || wf_triggers.t[i].angles[2]);
			if (v.transform)
			{
				AngleVectors(wf_triggers.t[i].angles, fwd, right, up);
				VectorCopy(wf_triggers.t[i].origin, v.origin);
				VectorCopy(fwd, v.axis[0]);
				VectorNegate(right, v.axis[1]);
				VectorCopy(up, v.axis[2]);
			}
			BIH_EnumBrushes(wf_triggers.t[i].mod, all0, all1, CLQ1_DrawOneBrush, &v);
			tn++;
		}
		tb = v.brushes - cb;
	}
	if (clips != lastclips || triggers != lasttriggers)
	{	//one readout when turned on: a blank screen should say why
		lastclips = clips;
		lasttriggers = triggers;
		Con_Printf("r_wireframe tools within %g units: %i clip brush(es); %i of %i trigger entities, %i brush(es)\n",
			d, cb, tn, triggers ? wf_triggers.count : 0, tb);
	}
#endif
}

/*
==================================================
The hovered brush entity		FTESurf Patch 331

The crosshair half of the inspector.  CSQC publishes the "*N" of whichever
brush entity the probe trace is on this frame in the ent_hover_model cvar
(empty when nothing is hovered or the overlay is off), and this draws THAT
submodel's brushes -- exact faces, from its own BIH, not a bounding box --
with the dither fill through ftesurf_enthover, whose nodepthtest + sort banner
put the stipple OVER the walls that hide the trigger.  That is the whole
reason it is a separate material from r_showbrushes' fill: a trigger's faces
are inside geometry by construction, so a depth-tested fill of a trigger shows
nothing at all.

The wireframe edges come along for free from the same visitor, so the volume
reads as faces AND edges, and the per-contents palette (orange PLAYERCLIP,
green SOLID, blue other) is shared with r_showbrushes so one colour language
covers both views.

Distance and mask culls are deliberately absent: the hover is ONE submodel,
chosen by the player's own aim, so the unreadable-everything case that
r_showbrushes_dist exists for cannot arise.
==================================================
*/
#if defined(Q2BSPS) || defined(Q3BSPS)
static void CLQ1_EntViewPose(int idx, struct brushviz_s *v)
{
	cvar_t *cv = Cvar_FindVar("ent_view_poses");
	const char *p = cv ? cv->string : "";
	vec3_t origin, angles;
	int id, used, c;
	while (*p)
	{
		used = 0;
		if (sscanf(p, "%d %f %f %f %f %f %f %n", &id, &origin[0], &origin[1], &origin[2],
			&angles[0], &angles[1], &angles[2], &used) != 7 || !used)
			return;
		p += used;
		if (id != idx) continue;
		for (c = 0; c < 3; c++)
		{
			unsigned int obits, abits;
			memcpy(&obits, &origin[c], sizeof(obits));
			memcpy(&abits, &angles[c], sizeof(abits));
			if ((obits & 0x7f800000u) == 0x7f800000u || (abits & 0x7f800000u) == 0x7f800000u) return;
		}
		VectorCopy(origin, v->origin);
		AngleVectors(angles, v->axis[0], v->axis[1], v->axis[2]);
		VectorNegate(v->axis[1], v->axis[1]);
		v->transform = true;
		return;
	}
}

static qboolean CLQ1_EntViewTeleport(int idx)
{
	cvar_t *cv = Cvar_FindVar("ent_view_teleports");
	const char *p = cv ? cv->string : "";
	while (*p)
	{
		while (*p == ' ') p++;
		if (!*p) break;
		if (atoi(p) == idx) return true;
		while (*p && *p != ' ') p++;
	}
	return false;
}
#endif

void CLQ1_AddHoverBrushes(void)
{
#if defined(Q2BSPS) || defined(Q3BSPS)
	static cvar_t *hm, *vm;
	shader_t *fillsh, *linesh;	//Patch 883: not static -- a renderer restart frees every shader
	struct brushviz_s v;
	vec3_t mins, maxs;
	model_t *mod;
	const char *s;
	char *end;
	int idx, drawn;
	int style = surf_view_style.ival & 3;	//Patch 1201

	if (!hm)
	{
		hm = Cvar_FindVar("ent_hover_model");	//QC registercvar's these; absent until first use
		vm = Cvar_FindVar("ent_view_models");
	}
	if (!cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED)
		return;
	if ((!vm || !*vm->string) && (!hm || !*hm->string))
		return;

	{
		/*Same shape as ftesurf_brushfill -- polygonoffset, depth-tested, default
		  sort -- because that is the shape MEASURABLY draws from a scenetris
		  batch.  Two see-through attempts were tried and both rasterised
		  nothing: sort banner (a 2D sort slot; the batch is never drawn in a 3D
		  view) and nodepthtest (mean|on-off| over the floor region 1.1/255 with
		  the census reporting 148 faces submitted).  What is lost is the
		  through-walls view of a trigger buried in solid; what is kept is every
		  face that bounds open space, which is what a trigger volume is made
		  of, pushed toward the eye by the offset so a face flush with a wall
		  still wins it.*/
		if (OVERLAY_BLEND(style))
			fillsh = CLQ1_OverlayBlend("ftesurf_enthover_blend", false);
		else
			fillsh = R_RegisterShader("ftesurf_enthover", SUF_NONE,
				"{\n"
					"polygonoffset\n"
					"{\n"
						"program ftesurf_ditherfill\n"
						"map $whiteimage\n"
						"rgbgen vertex\n"
					"}\n"
				"}\n");
		linesh = R_RegisterShader("hullshader", SUF_NONE,
			"{\n"
				"polygonoffset\n"
				"{\n"
					"map $whiteimage\n"
					"rgbgen vertex\n"
				"}\n"
			"}\n");
	}

	/*
	  Patch 331 addendum -- THE IN-VIEW SET.  CSQC publishes the "*N" of every
	  brush entity its box walk drew this frame (ent_view_models, capped at 48,
	  empty when the overlay is off), and each one gets its exact faces dithered
	  at 3/16 -- faint enough to see the world through, present enough to say
	  "this volume is here, and this is its shape".  That is the answer to "I
	  was expecting the trigger_ and like func_ladders to also be dither
	  filled": the hover alone made the feature a spotlight, and an inspector
	  that only lights what you already point at cannot help you FIND the next
	  one.  No lines for these: 48 hulls of wireframe is the unreadable case,
	  and the stipple alone reads as a volume.  (Patch 1201: unless
	  surf_view_style asks for edges.)
	*/
	if (vm && *vm->string)
	{
		static int lastmodels = -2, lastfaces = -2, laststyle = -1;
		int totfaces = 0;
		s = vm->string;
		drawn = 0;
		while (*s && drawn < 64)
		{
			idx = (int)strtol(s, &end, 10);
			if (end == s)
				break;
			s = end;
			while (*s == ' ')
				s++;
			if (hm && *hm->string && idx == atoi(hm->string+1))
				continue;	//the hover gets the brighter pass below, not two fills
			/*RESOLVE "*N" THE WAY setmodel DOES: Mod_FixName rewrites it to the
			  submodel's registered name ("*N:<worldname>", the name
			  BeginSubmodelLoad gave it) and Mod_ForName finds the already-loaded
			  model_t.  Two measured faults forced this route: cl.model_precache[N]
			  is the Nth PRECACHE SLOT, not lump *N (the winding it produced sat
			  ten thousand units from the view), and worldmodel->submodels[N] does
			  not carry the plugin's brush array at all (segfault).  The submodel
			  model_t is the one object that has the brushes, model-local, in a
			  BIH of BIH_BRUSH leaves -- VBSP_BuildBIHSubmodel builds it at load.
			  The box is the whole coordinate space on purpose: that BIH holds
			  only this submodel's brushes, so the box is the question "which of
			  your brushes", and the answer is all.*/
			mod = Mod_ForName(Mod_FixName(va("*%i", idx), cl.worldmodel->publicname), MLV_WARN);
			if (!mod || mod->loadstate != MLS_LOADED || !mod->cnodes)
				continue;
			memset(&v, 0, sizeof(v));
			v.shader = linesh;
			v.nolines = 1;
			v.fill = fillsh;
			v.fillalpha = 0.1875;	//3/16: present, but the world stays the picture
			v.teleport = CLQ1_EntViewTeleport(idx);
			CLQ1_EntViewPose(idx, &v);
			VectorSet(mins, -131072, -131072, -131072);
			VectorSet(maxs,  131072,  131072,  131072);
			BIH_EnumBrushes(mod, mins, maxs, CLQ1_DrawOneBrush, &v);
			totfaces += v.faces;
			if (OVERLAY_EDGES(style))
			{	//P1201: a second walk for the lines, so fill and line batches do not alternate per face
				v.fill = NULL;
				v.nolines = 0;
				BIH_EnumBrushes(mod, mins, maxs, CLQ1_DrawOneBrush, &v);
			}
			drawn++;
		}
		/*one-shot readout on change, like r_showbrushes' own: a blank screen
		  should say whether the list arrived empty or the walk found nothing.*/
		if (drawn != lastmodels || totfaces != lastfaces || style != laststyle)
		{
			lastmodels = drawn;
			lastfaces = totfaces;
			laststyle = style;
			Con_Printf("entview fill: %i model(s), %i face(s) in view, %s\n", drawn, totfaces, CLQ1_OverlayStyleName(style));
		}
	}

	/*THE HOVER, brighter and edged: the one volume you are asking about.*/
	if (!hm || !*hm->string || hm->string[0] != '*')
		return;
	idx = atoi(hm->string+1);
	mod = Mod_ForName(Mod_FixName(va("*%i", idx), cl.worldmodel->publicname), MLV_WARN);
	if (!mod || mod->loadstate != MLS_LOADED || !mod->cnodes)
		return;

	memset(&v, 0, sizeof(v));
	v.shader = linesh;
	v.fill = fillsh;
	v.fillalpha = 0.375;	//6/16: the hover out-reads the in-view set
	v.teleport = CLQ1_EntViewTeleport(idx);
	CLQ1_EntViewPose(idx, &v);
	VectorSet(mins, -131072, -131072, -131072);
	VectorSet(maxs,  131072,  131072,  131072);
	BIH_EnumBrushes(mod, mins, maxs, CLQ1_DrawOneBrush, &v);
	{
		static int lastidx = -1, lastfaces = -1, lastteleport = -1;
		if (idx != lastidx || v.faces != lastfaces || v.teleport != lastteleport)
		{
			lastidx = idx; lastfaces = v.faces; lastteleport = v.teleport;
			Con_Printf("entview hover: *%i teleport %i, %i brush(es), %i face(s), origin %g %g %g\n", idx, v.teleport, v.brushes, v.faces, v.origin[0], v.origin[1], v.origin[2]);
		}
	}
#endif
}

/*
==================================================
surf_view					FTESurf Patch 776

Red: every trigger_*teleport* volume (the resets).  Blue: faces you can surf, a
clip brush's included.  Yellow: the other faces of brushes with no face drawn
(clip, toolsinvisible).  Patch 818: a
nodraw side of a drawn brush is nothing (P776 painted every ramp's back yellow),
and ramps are no longer the teleports' red.  Read off COLLISION, not the drawn
surfaces, because an invisible ramp has no surface and a drawn one can be
non-solid.  The world and the lump's teleports are cut into windings once per
map; solid brush entities move, so they are cut each frame from the packet
entities the prediction collides with.  ENGINE_PATCHES.md, Patches 776 and 818.
==================================================
*/
#define SURFVIEW_RAMP	0
#define SURFVIEW_CLIP	1
#define SURFVIEW_TELE	2
#define SURFVIEW_WALL	0.1f	//pm_source.c's ramp band (Patch 131): below this a face is a wall
cvar_t surf_view_dist = CVARFD("surf_view_dist", "8192", 0, "How far from you, in units, surf_view draws surfaces.");
cvar_t surf_view_fill = CVARFD("surf_view_fill", "0.25", 0, "How dense the surf_view dotted fill is, from 0 to 1, or how solid the planes are in see-through styles.");
static qboolean surfview_on;

#if defined(Q2BSPS) || defined(Q3BSPS)
typedef struct
{
	unsigned int firstvert;
	unsigned short numverts;
	unsigned char kind;
	vec3_t mid;
	float rad;
} surfviewface_t;		//world space, classified once
typedef struct
{
	unsigned int firstvert;
	unsigned short numverts;
	qboolean clip;			//its brush has no face drawn
	vec3_t normal;
} surfviewlocal_t;		//a brush entity's, in its model's space: posed and classified per frame
typedef struct
{
	model_t *mod;
	unsigned int firstface, numfaces;
} surfviewmodel_t;
static struct
{
	model_t *world;			//what the caches were cut from
	int servercount;
	surfviewface_t *faces;
	size_t numfaces, maxfaces;
	vecV_t *verts;
	size_t numverts, maxverts;
	surfviewmodel_t *models;
	size_t nummodels, maxmodels;
	surfviewlocal_t *local;
	size_t numlocal, maxlocal;
	vecV_t *lverts;
	size_t numlverts, maxlverts;
	unsigned int count[3], teleports, props, propsnohull;
	unsigned int skybits;	//the texinfo flags that mean sky on this map's format
	double buildms;
	qboolean reported;
} surfview;
struct surfviewcut_s
{
	qboolean teleport;		//every face red, whatever its slope
	qboolean local;			//into the brush-entity cache, unposed and unclassified
	qboolean transform;
	vec3_t origin, axis[3];
};

static void *SurfView_Grow (void *p, size_t *max, size_t need, size_t elem, size_t first)
{
	if (need <= *max)
		return p;
	while (*max < need)
		*max = *max ? *max*2 : first;
	return BZ_Realloc(p, elem * *max);
}

static float SurfView_Standable (void)
{
	return (movevars.standablenormal > 0) ? movevars.standablenormal : 0.7f;	//PMSrc_Standable
}

//a face you can surf, whatever brush it is on (a clip ramp is a ramp, as wrlines draws it),
//else any other face of a clip brush, else -1
static int SurfView_Kind (const vec3_t nrm, qboolean clip)
{
	if (nrm[2] >= SURFVIEW_WALL && nrm[2] < SurfView_Standable())
		return SURFVIEW_RAMP;
	return clip ? SURFVIEW_CLIP : -1;
}

static void SurfView_Colour (int kind, float *rgb)
{
	if (kind == SURFVIEW_CLIP)
		VectorSet(rgb, 1.0, 0.85, 0.10);
	else if (kind == SURFVIEW_TELE)
		VectorSet(rgb, 1.0, 0.12, 0.12);	//ent_view's teleport red
	else
		VectorSet(rgb, 0.15, 0.45, 1.0);
}

static void SurfView_Pose (struct surfviewcut_s *c, const vec3_t origin, const vec3_t angles)
{
	c->transform = (origin[0] || origin[1] || origin[2] || angles[0] || angles[1] || angles[2]);
	VectorCopy(origin, c->origin);
	AngleVectors(angles, c->axis[0], c->axis[1], c->axis[2]);
	VectorNegate(c->axis[1], c->axis[1]);	//as CLQ1_EntViewPose
}
static void SurfView_Rotate (const struct surfviewcut_s *c, const vec_t *in, vec_t *out)
{
	VectorScale(c->axis[0], in[0], out);
	VectorMA(out, in[1], c->axis[1], out);
	VectorMA(out, in[2], c->axis[2], out);
}
static void SurfView_Place (const struct surfviewcut_s *c, const vec_t *in, vec_t *out)
{
	SurfView_Rotate(c, in, out);
	VectorAdd(out, c->origin, out);
}

static void SurfView_Cache (int kind, vecV_t *verts, int n)
{
	surfviewface_t *f;
	vec3_t d;
	float r;
	int i;

	surfview.faces = SurfView_Grow(surfview.faces, &surfview.maxfaces, surfview.numfaces+1, sizeof(*surfview.faces), 4096);
	surfview.verts = SurfView_Grow(surfview.verts, &surfview.maxverts, surfview.numverts+n, sizeof(*surfview.verts), 16384);
	f = &surfview.faces[surfview.numfaces++];
	f->firstvert = surfview.numverts;
	f->numverts = n;
	f->kind = kind;
	VectorClear(f->mid);
	for (i = 0; i < n; i++)
	{
		VectorCopy(verts[i], surfview.verts[surfview.numverts+i]);
		VectorAdd(f->mid, verts[i], f->mid);
	}
	VectorScale(f->mid, 1.0f/n, f->mid);
	f->rad = 0;
	for (i = 0; i < n; i++)
	{
		VectorSubtract(verts[i], f->mid, d);
		r = VectorLength(d);
		if (r > f->rad)
			f->rad = r;
	}
	surfview.numverts += n;
	surfview.count[kind]++;
}

//one face of a brush, in the brush's own space
static void SurfView_Face (struct surfviewcut_s *c, vecV_t *verts, int n, const vec_t *normal, qboolean clip)
{
	surfviewlocal_t *l;
	vec3_t nrm, p;
	int i, kind;

	if (c->local)
	{
		surfview.local = SurfView_Grow(surfview.local, &surfview.maxlocal, surfview.numlocal+1, sizeof(*surfview.local), 256);
		surfview.lverts = SurfView_Grow(surfview.lverts, &surfview.maxlverts, surfview.numlverts+n, sizeof(*surfview.lverts), 2048);
		l = &surfview.local[surfview.numlocal++];
		l->firstvert = surfview.numlverts;
		l->numverts = n;
		l->clip = clip;
		VectorCopy(normal, l->normal);
		memcpy(&surfview.lverts[surfview.numlverts], verts, sizeof(*verts)*n);
		surfview.numlverts += n;
		return;
	}
	if (c->transform)
	{
		for (i = 0; i < n; i++)
		{
			VectorCopy(verts[i], p);
			SurfView_Place(c, p, verts[i]);
		}
		SurfView_Rotate(c, normal, nrm);
	}
	else
		VectorCopy(normal, nrm);
	kind = c->teleport ? SURFVIEW_TELE : SurfView_Kind(nrm, clip);
	if (kind >= 0)
		SurfView_Cache(kind, verts, n);
}

static void SurfView_Brush (void *ctx, const q2cbrush_t *brush)
{
	struct surfviewcut_s *c = ctx;
	vec4_t planes[512];
	vecV_t verts[64];
	int i;
	size_t n;
	unsigned int sflags;
	qboolean clip;

	if (!c->teleport && !(brush->contents & MASK_PLAYERSOLID))
		return;
	if (brush->numsides < 4 || brush->numsides > countof(planes))
		return;
	for (i = 0; i < brush->numsides; i++)
	{
		VectorCopy(brush->brushside[i].plane->normal, planes[i]);
		planes[i][3] = brush->brushside[i].plane->dist;
	}
	//Clip is a brush with no face drawn, read off the faces: Source compiles textured
	//grates and toolsinvisible to grate, which FTE loads as clip, so contents cannot tell a
	//drawn grate from an invisible wall.  SURF_NODRAW is 0x80 and sky 0x4 in Q2, Q3 and
	//Source; 0x2 is Source's 2D sky but Q2/Q3's slick.
	clip = false;
	if (!c->teleport)
	{
		for (i = 0; i < brush->numsides; i++)
		{
			n = Fragment_ClipPlaneToBrush(verts, countof(verts), planes, sizeof(planes[0]), brush->numsides, planes[i]);
			if (n < 3)
				continue;
			sflags = brush->brushside[i].surface ? brush->brushside[i].surface->c.flags : 0;
			if (!(sflags & 0x80) || (sflags & surfview.skybits))
				break;
		}
		clip = (i == brush->numsides);
	}

	for (i = 0; i < brush->numsides; i++)
	{
		n = Fragment_ClipPlaneToBrush(verts, countof(verts), planes, sizeof(planes[0]), brush->numsides, planes[i]);
		if (n < 3)
			continue;	//a supporting bevel has no face of its own
		SurfView_Face(c, verts, (int)n, planes[i], clip);
	}
}

static void SurfView_Tri (void *ctx, const vec_t *a, const vec_t *b, const vec_t *t3, unsigned int contents)
{
	vec3_t e1, e2, nrm;
	vecV_t verts[3];
	float nz;

	if (!(contents & MASK_PLAYERSOLID))
		return;
	VectorSubtract(a, b, e1);
	VectorSubtract(t3, b, e2);
	CrossProduct(e1, e2, nrm);	//BIH_ClipToTriangle's plane
	if (VectorNormalize(nrm) <= 0)
		return;
	nz = fabs(nrm[2]);	//collided as a 4-unit slab, so either side carries you
	if (nz < SURFVIEW_WALL || nz >= SurfView_Standable())
		return;
	VectorCopy(a, verts[0]);
	VectorCopy(b, verts[1]);
	VectorCopy(t3, verts[2]);
	SurfView_Cache(SURFVIEW_RAMP, verts, 3);	//one winding: the shader does not cull
}

//every trigger_*teleport* in the lump, posed from its own keys as ent_view poses them
static void SurfView_Teleports (void)
{
	const char *data = Mod_GetEntitiesString(cl.worldmodel);
	char key[256], value[1024], cn[128], mdl[64];
	vec3_t org, ang, mins, maxs;
	struct surfviewcut_s c;
	model_t *mod;

	VectorSet(mins, -131072, -131072, -131072);
	VectorSet(maxs,  131072,  131072,  131072);
	while (data && (data = COM_ParseOut(data, key, sizeof(key))) && key[0] == '{')
	{
		*cn = *mdl = 0;
		VectorClear(org);
		VectorClear(ang);
		while ((data = COM_ParseOut(data, key, sizeof(key))) && key[0] != '}')
		{
			if (!(data = COM_ParseOut(data, value, sizeof(value))))
				break;
			if (!strcmp(key, "classname"))
				Q_strncpyz(cn, value, sizeof(cn));
			else if (!strcmp(key, "model"))
				Q_strncpyz(mdl, value, sizeof(mdl));
			else if (!strcmp(key, "origin"))
				sscanf(value, "%f %f %f", &org[0], &org[1], &org[2]);
			else if (!strcmp(key, "angles"))
				sscanf(value, "%f %f %f", &ang[0], &ang[1], &ang[2]);
			else if (!strcmp(key, "angle"))
				ang[1] = atof(value);
		}
		if (!data)
			break;
		if (strncmp(cn, "trigger_", 8) || !strstr(cn, "teleport") || mdl[0] != '*')
			continue;
		mod = Mod_ForName(Mod_FixName(mdl, cl.worldmodel->publicname), MLV_WARN);
		if (!mod || mod->loadstate != MLS_LOADED || !mod->cnodes)
			continue;
		memset(&c, 0, sizeof(c));
		c.teleport = true;
		SurfView_Pose(&c, org, ang);
		BIH_EnumBrushes(mod, mins, maxs, SurfView_Brush, &c);
		surfview.teleports++;
	}
}

static void SurfView_Build (void)
{
	struct bihenum_s en;
	struct surfviewcut_s c;
	vec3_t mins, maxs;
	double t0 = Sys_DoubleTime();

	surfview.world = cl.worldmodel;
	surfview.servercount = cl.servercount;
	surfview.numfaces = surfview.numverts = 0;
	surfview.nummodels = surfview.numlocal = surfview.numlverts = 0;
	memset(surfview.count, 0, sizeof(surfview.count));
	surfview.teleports = 0;
	surfview.reported = false;
	surfview.skybits = (cl.worldmodel->fromgame == fg_quake2 || cl.worldmodel->fromgame == fg_quake3) ? 0x04 : 0x06;

	memset(&c, 0, sizeof(c));
	memset(&en, 0, sizeof(en));
	en.ctx = &c;
	en.brush = SurfView_Brush;
	en.tri = SurfView_Tri;
	VectorSet(mins, -131072, -131072, -131072);
	VectorSet(maxs,  131072,  131072,  131072);
	BIH_EnumCollision(cl.worldmodel, mins, maxs, &en);
	surfview.props = en.props;
	surfview.propsnohull = en.propsnohull;
	SurfView_Teleports();
	surfview.buildms = (Sys_DoubleTime() - t0) * 1000;
}

//a brush entity's faces, cut once per model; the caller poses them
static const surfviewmodel_t *SurfView_Model (model_t *mod)
{
	struct surfviewcut_s c;
	surfviewmodel_t *m;
	vec3_t mins, maxs;
	size_t i;

	for (i = 0; i < surfview.nummodels; i++)
		if (surfview.models[i].mod == mod)
			return &surfview.models[i];
	surfview.models = SurfView_Grow(surfview.models, &surfview.maxmodels, surfview.nummodels+1, sizeof(*surfview.models), 16);
	m = &surfview.models[surfview.nummodels++];
	m->mod = mod;
	m->firstface = surfview.numlocal;
	memset(&c, 0, sizeof(c));
	c.local = true;
	VectorSet(mins, -131072, -131072, -131072);
	VectorSet(maxs,  131072,  131072,  131072);
	BIH_EnumBrushes(mod, mins, maxs, SurfView_Brush, &c);
	m->numfaces = surfview.numlocal - m->firstface;
	return m;
}
#endif

static void SurfView_f (void)
{
	surfview_on = (Cmd_Argc() > 1) ? !!atoi(Cmd_Argv(1)) : !surfview_on;
#if defined(Q2BSPS) || defined(Q3BSPS)
	surfview.reported = false;
#endif
	Con_Printf("surf_view %s\n", surfview_on ? "on: red = teleports, yellow = clip, blue = ramps" : "off");
}

void CLQ1_SurfViewInit (void)
{
	Cvar_Register (&surf_view_dist, "GL Renderer Options");	//renderer.c's GLRENDEREROPTIONS
	Cvar_Register (&surf_view_fill, "GL Renderer Options");
	Cvar_Register (&surf_view_style, "GL Renderer Options");	//Patch 1201
	{ extern cvar_t cl_entleafmemo; Cvar_Register (&cl_entleafmemo, "GL Renderer Options"); }	//FTESurf Patch 1911
	Cmd_AddCommand ("surf_view", SurfView_f);
}

#if defined(Q2BSPS) || defined(Q3BSPS)
//Patch 1201: one pass over everything surf_view shows, as dither/translucent fill or as edges
struct surfviewdraw_s
{
	shader_t *sh;
	qboolean edges;
	float coverage, dist, conecos, conesin;
	vec3_t fwd;
	unsigned int faces;
};

static void SurfView_Out (struct surfviewdraw_s *d, vecV_t *verts, int n, int kind)
{
	vec3_t rgb;
	SurfView_Colour(kind, rgb);
	if (d->edges)	//lighter than the fill, so an outline reads over its own colour
		CLQ1_DrawPolyEdges(d->sh, verts, n, rgb[0]*0.6+0.4, rgb[1]*0.6+0.4, rgb[2]*0.6+0.4, 1);
	else
		CLQ1_DrawPolyFan(d->sh, verts, n, rgb[0], rgb[1], rgb[2], d->coverage);
	d->faces++;
}

static void SurfView_Pass (struct surfviewdraw_s *dw)
{
	struct surfviewcut_s c;
	const surfviewmodel_t *m;
	const surfviewlocal_t *l;
	surfviewface_t *f;
	packet_entities_t *pak;
	entity_state_t *state;
	model_t *mod;
	vecV_t placed[64];
	vec_t *org, *ang;
	vec3_t mid, rel, nrm;
	float along, d, lim;
	size_t i, j, k;
	int kind;

	for (i = 0; i < surfview.numfaces; i++)
	{
		f = &surfview.faces[i];
		VectorSubtract(f->mid, r_refdef.vieworg, rel);
		d = DotProduct(rel, rel);
		lim = dw->dist + f->rad;
		if (d > lim*lim)
			continue;
		d = sqrt(d);
		along = DotProduct(rel, dw->fwd);
		//the centre's distance outside the cone's surface, against the radius
		if (sqrt((d > fabs(along)) ? d*d - along*along : 0)*dw->conecos - along*dw->conesin > f->rad + 32)
			continue;
		SurfView_Out(dw, &surfview.verts[f->firstvert], f->numverts, f->kind);
	}

	//the brush entities CL_SetSolidEntities hands the prediction, cut once and posed here
	pak = &cl.inframes[cl.validsequence&UPDATE_MASK].packet_entities;
	for (i = 0; i < (size_t)pak->num_entities; i++)
	{
		state = &pak->entities[i];
		if (state->solidsize != ES_SOLID_BSP || state->modelindex <= 0 || state->modelindex >= MAX_PRECACHE_MODELS)
			continue;
		mod = cl.model_precache[state->modelindex];
		if (!mod || mod == cl.worldmodel || mod->type != mod_brush || mod->loadstate != MLS_LOADED || !mod->cnodes)
			continue;
		//the interpolated pose the renderer draws, so a moving door's fill stays on it --
		//when this frame's lerp holds the entity (view.c's nametags make the same test)
		if (state->number < cl.maxlerpents && cl.lerpentssequence && cl.lerpents[state->number].sequence == cl.lerpentssequence)
		{
			org = cl.lerpents[state->number].origin;
			ang = cl.lerpents[state->number].angles;
		}
		else
		{
			org = state->origin;
			ang = state->angles;
		}
		VectorAdd(mod->mins, mod->maxs, mid);
		VectorMA(org, 0.5, mid, mid);
		VectorSubtract(mid, r_refdef.vieworg, rel);
		if (VectorLength(rel) - mod->radius > dw->dist)
			continue;
		m = SurfView_Model(mod);
		memset(&c, 0, sizeof(c));
		SurfView_Pose(&c, org, ang);
		for (j = 0; j < m->numfaces; j++)
		{
			l = &surfview.local[m->firstface + j];
			if (c.transform)
				SurfView_Rotate(&c, l->normal, nrm);
			else
				VectorCopy(l->normal, nrm);
			kind = SurfView_Kind(nrm, l->clip);
			if (kind < 0)
				continue;
			for (k = 0; k < l->numverts; k++)
			{
				if (c.transform)
					SurfView_Place(&c, surfview.lverts[l->firstvert+k], placed[k]);
				else
					VectorCopy(surfview.lverts[l->firstvert+k], placed[k]);
			}
			SurfView_Out(dw, placed, l->numverts, kind);
		}
	}
}
#endif

void CLQ1_AddSurfView (void)
{
#if defined(Q2BSPS) || defined(Q3BSPS)
	static int laststyle = -1;
	struct surfviewdraw_s dw;
	vec3_t right, up;
	float cone;
	int style = surf_view_style.ival & 3;
	unsigned int filled;

	if (!surfview_on || !cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED)
		return;
	if (surfview.world != cl.worldmodel || surfview.servercount != cl.servercount)
		SurfView_Build();
	if (!surfview.reported)
	{
		Con_Printf("surf_view: %u ramp face(s), %u clip face(s), %u teleport(s) in %u face(s), cut in %.0f ms%s\n",
			surfview.count[SURFVIEW_RAMP], surfview.count[SURFVIEW_CLIP], surfview.teleports, surfview.count[SURFVIEW_TELE],
			surfview.buildms, cl.worldmodel->cnodes ? "" : " -- this map keeps no collision brushes to read");
		if (surfview.propsnohull)
			Con_Printf("surf_view: %u of %u static prop(s) have no hull pieces and are not shown\n", surfview.propsnohull, surfview.props);
	}

	if (R2D_Flush)
		R2D_Flush();
	memset(&dw, 0, sizeof(dw));
	if (OVERLAY_BLEND(style))
		dw.sh = CLQ1_OverlayBlend("ftesurf_surfview_blend", true);
	else
		dw.sh = R_RegisterShader("ftesurf_surfview", SUF_NONE,	//r_showbrushes' fill, two-sided
			"{\n"
				"polygonoffset\n"
				"cull disable\n"
				"{\n"
					"program ftesurf_ditherfill\n"
					"map $whiteimage\n"
					"rgbgen vertex\n"
				"}\n"
			"}\n");
	dw.dist = (surf_view_dist.value > 0) ? surf_view_dist.value : 8192;
	dw.coverage = bound(0, surf_view_fill.value, 1);

	/*The view cone through the screen's corners, not R_CullSphere: by now r_refdef.frustum
	  is whichever view rendered last, and on a map with a 3D sky or a portal that is not this
	  one (measured: 85992 of 86076 faces culled looking over surf_boreas).  CSQC's clearscene
	  zeroes fov_x/fov_y until renderscene, so they are rebuilt from afov: applied to the
	  screen's MINOR pixel axis, which bounds every scr_fov_mode from above.*/
	AngleVectors(r_refdef.viewangles, dw.fwd, right, up);
	if (r_refdef.fov_x > 0 && r_refdef.fov_y > 0)
		cone = atan(sqrt(pow(tan(r_refdef.fov_x*(M_PI/360)), 2) + pow(tan(r_refdef.fov_y*(M_PI/360)), 2)));
	else
	{
		float w = max(vid.pixelwidth, 1), h = max(vid.pixelheight, 1);
		float ratio = (w > h) ? w/h : h/w;
		float afov = (r_refdef.afov > 0) ? r_refdef.afov : scr_fov.value;
		cone = atan(tan(bound(1, afov, 170)*(M_PI/360)) * sqrt(1 + ratio*ratio));
	}
	if (!(cone > 0) || cone > 1.56)
		cone = 1.56;	//just short of pi/2: past it the test would cull nothing anyway
	dw.conecos = cos(cone);
	dw.conesin = sin(cone);

	SurfView_Pass(&dw);
	filled = dw.faces;
	dw.faces = 0;
	if (OVERLAY_EDGES(style))
	{	//after the fill, so its batches and the lines' do not alternate per face
		dw.edges = true;
		dw.sh = R_RegisterShader("hullshader", SUF_NONE,
			"{\n"
				"polygonoffset\n"
				"{\n"
					"map $whiteimage\n"
					"rgbgen vertex\n"
				"}\n"
			"}\n");
		SurfView_Pass(&dw);
	}
	if (!surfview.reported || style != laststyle)
	{
		Con_Printf("surf_view: %s, %u face(s) filled and %u edged this frame\n", CLQ1_OverlayStyleName(style), filled, dw.faces);
		surfview.reported = true;
		laststyle = style;
	}
#endif
}

extern cvar_t r_decal_lightmap;	//nettest

typedef struct
{
	scenetris_t *t;
	vec4_t rgbavalue;

	vec3_t axis[3];
	float offset[3];
	float scale[3];

	//nettest r_decal_lightmap: lazy strip-open + per-lightmap-page split
	shader_t *shader;
	unsigned int flags;
	int curpage;	//lightmap page of ctx->t (-2 = none opened yet)
	qboolean dolm;	//compute + carry lightmap st for this decal (world has usable lightmaps)
	//nettest: the texture range mapped across the footprint. (0,1),(0,1) is the identity and what
	//every caller before this used implicitly. It exists because the projection frame is a fixed
	//PROPER ROTATION -- axis[1]xaxis[2] is identically -axis[0] -- so a mirrored image is not
	//reachable by any choice of up/side, and because a hardwired 0..1 cannot express a texture that
	//repeats or that shows only a sub-rectangle of itself. Source's baked overlays need all three:
	//6.3% are mirrored, 17.8% tile (median 13x) and 1.4% crop.
	float srange[2], trange[2];
} cl_adddecal_ctx_t;

//nettest r_decal_lightmap helpers -------------------------------------------------
//Drop the axis most aligned with the surface normal so a coplanar 3D point -> 2D.
static void DecalLM_PickAxes(const vec3_t n, int *ax0, int *ax1)
{
	float ax = fabs(n[0]), ay = fabs(n[1]), az = fabs(n[2]);
	if      (ax >= ay && ax >= az) { *ax0 = 1; *ax1 = 2; }
	else if (ay >= ax && ay >= az) { *ax0 = 0; *ax1 = 2; }
	else                           { *ax0 = 0; *ax1 = 1; }
}
//2D barycentric weights of p in triangle (a,b,c).  false if degenerate.
static qboolean DecalLM_Bary(const float a[2], const float b[2], const float c[2], const float p[2], float *u, float *v, float *w)
{
	float v0x=b[0]-a[0], v0y=b[1]-a[1];
	float v1x=c[0]-a[0], v1y=c[1]-a[1];
	float v2x=p[0]-a[0], v2y=p[1]-a[1];
	float den = v0x*v1y - v1x*v0y;
	float inv;
	if (den > -1e-9 && den < 1e-9) return false;
	inv = 1.0/den;
	*v = (v2x*v1y - v1x*v2y) * inv;	//weight of b
	*w = (v0x*v2y - v2x*v0y) * inv;	//weight of c
	*u = 1.0 - *v - *w;				//weight of a
	return true;
}
//Interpolate the surface's final (atlased) lightmap st at point p.  Inside-test with eps;
//nearest-tri clamp fallback.
//nettest: this used to hardcode the trifan winding (tris (0,k+1,k+2)).  That is only the winding
//Q1/Q2 polys are built with; a Source DISPLACEMENT is an indexed diamond-flipped quad grid that
//sets mesh->istrifan = false (plugins/hl2/mod_vbsp.c:2376) while still carrying real lmst_array
//data.  Fanning over such a mesh tests triangles that are not faces of the surface (for a 5x5 disp,
//(v0,v4,v5) spans an entire grid row), so the point-in-tri test picks the wrong triangle and the
//decal samples the wrong luxel.  It never read out of bounds — both arrays are numvertexes long —
//so the symptom was silently wrong lighting, not a crash.  Walk mesh->indexes when it has them,
//exactly as the CLIPPER already does (Fragment_Mesh, engine/common/q1bsp.c:481-491).
static qboolean DecalLM_Interp(const mesh_t *sm, const vec3_t n, const vec3_t p, vec2_t out)
{
	int ax0, ax1, k, numtris, best=-1, bi0=0,bi1=0,bi2=0;
	float p2[2], bu=0,bv=0,bw=0, bestcl=1e30;
	const float eps = 0.01;
	qboolean fan;
	if (!sm || sm->numvertexes < 3 || !sm->lmst_array[0] || !sm->xyz_array)
		return false;
	fan = sm->istrifan || !sm->indexes || sm->numindexes < 3;
	numtris = fan ? sm->numvertexes-2 : sm->numindexes/3;
	DecalLM_PickAxes(n, &ax0, &ax1);
	p2[0]=p[ax0]; p2[1]=p[ax1];
	for (k = 0; k < numtris; k++)
	{
		int i0 = fan?0:sm->indexes[k*3+0];
		int i1 = fan?k+1:sm->indexes[k*3+1];
		int i2 = fan?k+2:sm->indexes[k*3+2];
		float a[2], b[2], c[2];
		float u,v,w, cl;
		if (i0 >= sm->numvertexes || i1 >= sm->numvertexes || i2 >= sm->numvertexes)
			continue;	//defensive: a malformed index list must not read past the vertex arrays
		a[0]=sm->xyz_array[i0][ax0]; a[1]=sm->xyz_array[i0][ax1];
		b[0]=sm->xyz_array[i1][ax0]; b[1]=sm->xyz_array[i1][ax1];
		c[0]=sm->xyz_array[i2][ax0]; c[1]=sm->xyz_array[i2][ax1];
		if (!DecalLM_Bary(a,b,c,p2,&u,&v,&w)) continue;
		if (u>=-eps&&v>=-eps&&w>=-eps && u<=1+eps&&v<=1+eps&&w<=1+eps)
		{
			out[0]=u*sm->lmst_array[0][i0][0]+v*sm->lmst_array[0][i1][0]+w*sm->lmst_array[0][i2][0];
			out[1]=u*sm->lmst_array[0][i0][1]+v*sm->lmst_array[0][i1][1]+w*sm->lmst_array[0][i2][1];
			return true;
		}
		cl = 0; if(u<cl)cl=u; if(v<cl)cl=v; if(w<cl)cl=w; cl=-cl;	//how far outside
		if (cl<bestcl){bestcl=cl;best=k;bu=u;bv=v;bw=w;bi0=i0;bi1=i1;bi2=i2;}
	}
	if (best>=0)
	{	//nearest-tri fallback: clamp + renormalise weights
		float u=bu<0?0:(bu>1?1:bu), v=bv<0?0:(bv>1?1:bv), w=bw<0?0:(bw>1?1:bw);
		float s=u+v+w; if(s<1e-6){u=1;v=0;w=0;s=1;} u/=s;v/=s;w/=s;
		out[0]=u*sm->lmst_array[0][bi0][0]+v*sm->lmst_array[0][bi1][0]+w*sm->lmst_array[0][bi2][0];
		out[1]=u*sm->lmst_array[0][bi0][1]+v*sm->lmst_array[0][bi1][1]+w*sm->lmst_array[0][bi2][1];
		return true;
	}
	return false;
}
//Reuse the last scenetris strip iff (shader,flags,page) match, else open a new one.
static scenetris_t *CL_Decal_GetStrip(cl_adddecal_ctx_t *ctx, int page)
{
	scenetris_t *t;
	if (cl_numstris && cl_stris[cl_numstris-1].shader == ctx->shader
		&& cl_stris[cl_numstris-1].flags == ctx->flags
		&& cl_stris[cl_numstris-1].lightmap == page)
		t = &cl_stris[cl_numstris-1];
	else
	{
		if (cl_numstris == cl_maxstris)
		{
			cl_maxstris += 8;
			cl_stris = BZ_Realloc(cl_stris, sizeof(*cl_stris)*cl_maxstris);
		}
		t = &cl_stris[cl_numstris++];
		t->shader = ctx->shader;
		t->numidx = 0;
		t->numvert = 0;
		t->flags = ctx->flags;
		t->lightmap = page;
		t->firstidx = cl_numstrisidx;
		t->firstvert = cl_numstrisvert;
	}
	ctx->t = t;
	ctx->curpage = page;
	return t;
}

// Set up lazy strip allocation before any clipped fragment goes to CL_AddDecal_Callback.
static void CL_Decal_InitStrips(cl_adddecal_ctx_t *ctx, shader_t *shader)
{
	ctx->t = NULL;
	ctx->shader = shader;
	ctx->flags = BEF_NODLIGHT|BEF_NOSHADOWS;
	ctx->curpage = -2;
	ctx->dolm = false;
	ctx->srange[0] = ctx->trange[0] = 0;
	ctx->srange[1] = ctx->trange[1] = 1;
}

//nettest: fill the decal projection ctx (axis/offset/scale + aspect footprint + lightmap gate) and
//return the non-unit clip tangents + clipsize for Mod_ClipDecal. Shared by CL_AddDecal (transient) and
//CL_ClipPersistDecal (persistent) so the projection/aspect/lightmap math lives in exactly one place.
static void CL_Decal_SetupCtx(cl_adddecal_ctx_t *ctx, shader_t *shader, vec3_t origin, vec3_t up, vec3_t side,
							  vec3_t rgbvalue, float alphavalue, float aspect, const float *texrange,
							  vec3_t out_cliptan1, vec3_t out_cliptan2, float *out_clipsize)
{
	float l, s, radius, vradius, hradius, clipsize;

	if (aspect <= 0)
		aspect = 1;

	//nettest: the texture range mapped across the footprint, as (s0,s1,t0,t1). NULL means the
	//identity (0..1 on both axes), which is what every caller did implicitly before this existed.
	CL_Decal_InitStrips(ctx, shader);
	if (texrange)
	{
		ctx->srange[0] = texrange[0];	ctx->srange[1] = texrange[1];
		ctx->trange[0] = texrange[2];	ctx->trange[1] = texrange[3];
	}

	VectorNegate(up, ctx->axis[0]);
	VectorCopy(side, ctx->axis[2]);

	s = DotProduct(ctx->axis[2], ctx->axis[2]);
	l = DotProduct(ctx->axis[0], ctx->axis[0]);
	vradius = 1/sqrt(l);
	radius = 1/sqrt(s);
	hradius = radius * aspect;

	VectorScale(ctx->axis[0], vradius, ctx->axis[0]);
	VectorScale(ctx->axis[2], radius, ctx->axis[2]);

	CrossProduct(ctx->axis[0], ctx->axis[2], ctx->axis[1]);

	ctx->offset[2] = DotProduct(origin, ctx->axis[2]) + 0.5*radius;
	ctx->offset[1] = DotProduct(origin, ctx->axis[1]) + 0.5*hradius;
	ctx->offset[0] = DotProduct(origin, ctx->axis[0]);

	ctx->scale[2] = 1/radius;
	ctx->scale[1] = 1/hradius;
	ctx->scale[0] = 2/vradius;

	//nettest: this used to test fromgame == fg_quake||fg_halflife, which made EVERY decal on a Source,
	//Quake2/3 or CoD world fullbright — VBSP sets fromgame = fg_new (plugins/hl2/mod_vbsp.c:6293) and
	//was never in the list. Test the two PROPERTIES the interpolation actually needs instead of a game
	//id: surfstyles>0 is exactly the condition under which mesh->lmst_array[0] is non-NULL
	//(gl_model.c:3406-3466), and count>0 is exactly the condition under which the surfaces' batch
	//lightmap pages were rebased from model-local to global atlas indices (r_surf.c:4499 returns before
	//the rebase at :4563 when count is 0). Doom 3 sets surfstyles but never any lightmap, so it is
	//still correctly excluded; CoD sets both and is correctly admitted.
	ctx->dolm = r_decal_lightmap.ival && cl.worldmodel
				&& cl.worldmodel->lightmaps.surfstyles > 0 && cl.worldmodel->lightmaps.count > 0;

	VectorCopy(rgbvalue, ctx->rgbavalue);
	ctx->rgbavalue[3] = alphavalue;

	//rectangular clip footprint: hradius/2 (axis[1]/S) and radius/2 (axis[2]/T); clipsize sets depth.
	clipsize = max(radius, vradius);
	if (clipsize <= 0)
		clipsize = 1;	//defensive: only reachable via a degenerate (inf) side/up
	VectorScale(ctx->axis[1], hradius / clipsize, out_cliptan1);
	VectorScale(ctx->axis[2], radius  / clipsize, out_cliptan2);
	*out_clipsize = clipsize;
}

//nettest: per-clipped-vertex decal attributes — texcoord, the edge-fade alpha FACTOR (kept separate
//from base alpha so persistent decals can fade without re-clipping), and the atlas lightmap st. Shared
//by CL_AddDecal_Callback (transient) and CL_AddDecalStatic_Callback (persistent) so they stay identical.
static void CL_Decal_VertexAttribs(const cl_adddecal_ctx_t *ctx, const msurface_t *surf, int page, const vec3_t lmp,
								   const vec3_t p, vec2_t out_st, vec2_t out_lm, float *out_valpha)
{
	//Both of these ran 0..1 across the footprint and were used directly as the texcoord. Keep them as
	//the normalised position and map the caller's texture range onto them, so a decal can mirror
	//(s1 < s0), tile (a span > 1) or crop (a sub-range) -- none of which the footprint's own frame,
	//a fixed proper rotation, can express.
	float snorm = 1 + (DotProduct(p, ctx->axis[1]) - ctx->offset[1]) * ctx->scale[1];
	float tnorm =    -(DotProduct(p, ctx->axis[2]) - ctx->offset[2]) * ctx->scale[2];
	out_st[0] = ctx->srange[0] + (ctx->srange[1]-ctx->srange[0]) * snorm;
	out_st[1] = ctx->trange[0] + (ctx->trange[1]-ctx->trange[0]) * tnorm;
	*out_valpha = 1 - fabs(DotProduct(p, ctx->axis[0]) - ctx->offset[0]) * ctx->scale[0];
	//nettest: valpha reaches 0 at |depth| = vradius/2 but geometry is accepted out to clipsize/2 =
	//max(radius,vradius)/2, so whenever the decal is wider than it is deep this goes NEGATIVE — and the
	//decal shader is `blendfunc gl_one gl_one_minus_src_alpha` with `alphagen vertex`, which turns a
	//negative alpha into a multiplicative BRIGHTENING of whatever is behind it. At the stock
	//fs_decal_size 32 / DECAL_DEPTH 8 that is alpha = -3 at the edge of the clip box.
	if (*out_valpha < 0)
		*out_valpha = 0;
	if (ctx->dolm && page >= 0 && surf && surf->mesh && surf->plane)
	{
		if (!DecalLM_Interp(surf->mesh, surf->plane->normal, lmp, out_lm))
		{	//DecalLM_Interp returns false when lmst_array[0] is NULL, so the old fallback dereferenced
			//exactly the pointer whose NULL-ness sent it here. Harmless while the gate was Q1/HL-only.
			if (surf->mesh->lmst_array[0])
				Vector2Copy(surf->mesh->lmst_array[0][0], out_lm);
			else
				out_lm[0] = out_lm[1] = 0;
		}
	}
	else
	{
		out_lm[0] = 0;
		out_lm[1] = 0;
	}
}

static void CL_AddDecal_Callback(void *vctx, vec3_t *fte_restrict points, size_t numtris, shader_t *shader)
{
	cl_adddecal_ctx_t *ctx = vctx;
	const msurface_t *surf = Mod_Decal_CurrentSurface;	//nettest r_decal_lightmap
	scenetris_t *t;
	size_t numpoints = numtris*3;
	size_t v;
	int page;

	if (!numtris)
		return;

	//nettest: select/open the strip for this fragment's lightmap page (atlas page-split).
	page = (ctx->dolm && surf && surf->sbatch) ? surf->sbatch->lightmap[0] : -1;
	if (!ctx->t || ctx->curpage != page)
		t = CL_Decal_GetStrip(ctx, page);
	else
		t = ctx->t;

	if (cl_numstrisvert + numpoints > cl_maxstrisvert)
		cl_stris_ExpandVerts(cl_numstrisvert + numpoints);
	if (cl_maxstrisidx < cl_numstrisidx+numpoints)
	{
		cl_maxstrisidx = cl_numstrisidx+numpoints + 64;
		cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
	}


	for (v = 0; v < numpoints; v++)
	{
		vec2_t st, lm;
		float valpha;
		VectorCopy(points[v], cl_strisvertv[cl_numstrisvert+v]);
		CL_Decal_VertexAttribs(ctx, surf, page, points[v], points[v], st, lm, &valpha);
		cl_strisvertt[cl_numstrisvert+v][0] = st[0];
		cl_strisvertt[cl_numstrisvert+v][1] = st[1];
		cl_strisvertc[cl_numstrisvert+v][0] = ctx->rgbavalue[0];
		cl_strisvertc[cl_numstrisvert+v][1] = ctx->rgbavalue[1];
		cl_strisvertc[cl_numstrisvert+v][2] = ctx->rgbavalue[2];
		cl_strisvertc[cl_numstrisvert+v][3] = ctx->rgbavalue[3] * valpha;
		cl_strisvertlm[cl_numstrisvert+v][0] = lm[0];
		cl_strisvertlm[cl_numstrisvert+v][1] = lm[1];
	}
	for (v = 0; v < numpoints; v++)
	{
		cl_strisidx[cl_numstrisidx++] = cl_numstrisvert+v - t->firstvert;
	}

	t->numvert += numpoints;
	t->numidx += numpoints;
	cl_numstrisvert += numpoints;
}

void CL_AddDecal(shader_t *shader, vec3_t origin, vec3_t up, vec3_t side, vec3_t rgbvalue, float alphavalue, float aspect)
{
	cl_adddecal_ctx_t ctx;
	vec3_t cliptan1, cliptan2;
	float clipsize;

	if (R2D_Flush)
		R2D_Flush();

	CL_Decal_SetupCtx(&ctx, shader, origin, up, side, rgbvalue, alphavalue, aspect, NULL, cliptan1, cliptan2, &clipsize);
	Mod_ClipDecal(cl.worldmodel, origin, ctx.axis[0], cliptan1, cliptan2, clipsize, 0,0, CL_AddDecal_Callback, &ctx);
}

//nettest: PERSISTENT LIT DECALS ================================================================
// Clip a decal ONCE at spawn and cache the clipped geometry (+ per-vertex lightmap st + atlas page)
// so it re-renders every frame as a cheap vertex copy instead of a per-frame BSP re-clip (the
// Source/Momentum "static decal" model, keeping the per-pixel lightmap). Driven by the
// adddecal_static/removedecal/updatedecal builtins; emitted each frame by CL_EmitPersistentDecals
// (called from the world draw in r_surf.c, exactly like the particle-udecal R_AddClippedDecal path).
typedef struct persistdecaltri_s
{
	struct persistdecaltri_s	*next;
	vec3_t	vertex[3];
	vec2_t	texcoord[3];
	vec2_t	lmcoord[3];		//atlas lightmap st (from DecalLM_Interp); valid iff lightmap>=0
	float	valpha[3];		//edge-fade factor (1-|depth|*scale); base alpha applied at emit
	int		lightmap;		//lightmap atlas page for these 3 verts (-1 = unlit)
} persistdecaltri_t;

typedef struct
{
	int			inuse;
	unsigned int seq;			//generation counter -> stale-handle detection
	shader_t	*shader;		//resolved by name; re-resolved on r_regsequence change
	unsigned int builtepoch;	//r_regsequence this decal was last clipped/resolved at
	persistdecaltri_t *tris;	//clipped geometry (>=0 tris)
	//authoritative spawn params (enough to RE-CLIP after a vid_restart / lightmap-atlas rebuild)
	char		shadername[64];
	vec3_t		origin, up, side;
	float		aspect;
	vec4_t		texrange;		//(s0,s1,t0,t1) mapped across the footprint; (0,1,0,1) = the identity
	vec4_t		rgba;			//base rgb+alpha (updatedecal rewrites this; NO re-clip)
	qboolean	dolm;
	float		die;			//0 = never; else cl.time to expire
	unsigned int clipflags;		//FTESurf Patch 772: PDC_*
	vec3_t		mins, maxs;		//FTESurf Patch 772: the clipped geometry's bounds, for the frustum cull
	pvscache_t	pvs;			//FTESurf Patch 1698: leaves of mins/maxs, for the PVS cull on Source maps
} persistdecal_t;

static persistdecal_t		*cl_persistdecals;
static int					cl_numpersistdecals, cl_maxpersistdecals;
static int					*cl_persistdecal_free;		//free-stack of slot indices
static int					cl_persistdecal_freecount;
static persistdecaltri_t	*cl_persisttri_freelist;	//recycled tri nodes (pooled across maps)
static int					cl_persistdecal_portalframe = -2;	//FTESurf Patch 772: cls.framecount a portal view last drew the world
static qboolean				cl_persistdecals_reclip;	//set on renderer restart -> re-resolve shaders + re-clip all next emit

//handle = (index+1) | (seq<<16). index 16 bits, seq 8 bits -> max 2^24-1 (exact as a QC float).
#define PDH_MAKE(idx,seq)	(((idx)+1) | (((seq)&0xff)<<16))

static persistdecaltri_t *CL_PersistTri_Alloc(void)
{
	persistdecaltri_t *t = cl_persisttri_freelist;
	if (t)
		cl_persisttri_freelist = t->next;
	else
		t = Z_Malloc(sizeof(*t));
	return t;
}
static void CL_PersistTri_FreeList(persistdecaltri_t *head)
{
	while (head)
	{
		persistdecaltri_t *n = head->next;
		head->next = cl_persisttri_freelist;
		cl_persisttri_freelist = head;
		head = n;
	}
}

static int CL_PersistDecal_AllocSlot(void)
{
	int idx;
	if (cl_persistdecal_freecount > 0)
		idx = cl_persistdecal_free[--cl_persistdecal_freecount];
	else
	{
		if (cl_numpersistdecals >= 0xFFFE)
			return -1;	//the handle packs the index into 16 bits; refuse past the addressable range (caller falls back to transient adddecal)
		if (cl_numpersistdecals == cl_maxpersistdecals)
		{
			cl_maxpersistdecals += 128;
			cl_persistdecals     = BZ_Realloc(cl_persistdecals,     sizeof(*cl_persistdecals)    *cl_maxpersistdecals);
			cl_persistdecal_free = BZ_Realloc(cl_persistdecal_free, sizeof(*cl_persistdecal_free)*cl_maxpersistdecals);
		}
		idx = cl_numpersistdecals++;
		cl_persistdecals[idx].seq = 0;
	}
	return idx;
}
static void CL_PersistDecal_FreeSlot(int idx)
{
	persistdecal_t *rec = &cl_persistdecals[idx];
	CL_PersistTri_FreeList(rec->tris);
	rec->tris = NULL;
	rec->inuse = 0;
	rec->seq++;		//invalidate any outstanding handle to this slot
	cl_persistdecal_free[cl_persistdecal_freecount++] = idx;
}
static persistdecal_t *CL_PersistDecal_Resolve(int handle)
{
	int idx = (handle & 0xffff) - 1;
	unsigned int seq = (handle >> 16) & 0xff;
	if (idx < 0 || idx >= cl_numpersistdecals)		return NULL;
	if (!cl_persistdecals[idx].inuse)				return NULL;
	if ((cl_persistdecals[idx].seq & 0xff) != seq)	return NULL;
	return &cl_persistdecals[idx];
}

//Open/extend a scene-tris strip by (shader,flags,page) — standalone twin of CL_Decal_GetStrip for the
//per-frame persistent emit (which has no cl_adddecal_ctx_t).
static scenetris_t *CL_Decal_OpenStrip(shader_t *shader, unsigned int flags, int page)
{
	scenetris_t *t;
	if (cl_numstris && cl_stris[cl_numstris-1].shader == shader
		&& cl_stris[cl_numstris-1].flags == flags
		&& cl_stris[cl_numstris-1].lightmap == page
		&& cl_stris[cl_numstris-1].numvert + 3 <= MAX_INDICIES)	//break before the relative index overflows index_t (16-bit build)
		t = &cl_stris[cl_numstris-1];
	else
	{
		if (cl_numstris == cl_maxstris)
		{
			cl_maxstris += 8;
			cl_stris = BZ_Realloc(cl_stris, sizeof(*cl_stris)*cl_maxstris);
		}
		t = &cl_stris[cl_numstris++];
		t->shader = shader;
		t->numidx = 0;
		t->numvert = 0;
		t->flags = flags;
		t->lightmap = page;
		t->firstidx = cl_numstrisidx;
		t->firstvert = cl_numstrisvert;
	}
	return t;
}

//Clip callback for a persistent decal: store the clipped tris (pos+texcoord+lmcoord+valpha+page)
//into the record instead of the transient scene buffer. Mirrors CL_AddDecal_Callback, but base rgba
//is NOT baked in here (applied at emit so updatedecal never re-clips).
typedef struct
{
	cl_adddecal_ctx_t base;
	persistdecal_t *rec;
	vec3_t shift;	//FTESurf Patch 772: a brush entity's origin -- its model is clipped in its own space
} cl_persistdecal_clipctx_t;
static void CL_AddDecalStatic_Callback(void *vctx, vec3_t *fte_restrict points, size_t numtris, shader_t *shader)
{
	cl_persistdecal_clipctx_t *cc = vctx;
	cl_adddecal_ctx_t *ctx = &cc->base;
	const msurface_t *surf = Mod_Decal_CurrentSurface;
	int page = (ctx->dolm && surf && surf->sbatch) ? surf->sbatch->lightmap[0] : -1;
	size_t tr, k;
	vec3_t lift = {0, 0, 0};
	//FTESurf Patch 1218: off the face, as Source lifts an overlay (0.1 there, at a near plane of 7;
	//ours is 1) -- clipped from the face's own polygon, the decal lay on it and could z-fight.
	//Out of the face is against axis[0] (the decal's normal, negated): a VBSP face stores its own
	//plane, a BSP one the node's (SURF_PLANEBACK), and this reads right for both.
	if (surf && surf->plane)
		VectorScale(surf->plane->normal, (DotProduct(surf->plane->normal, ctx->axis[0]) > 0) ? -0.25f : 0.25f, lift);
	for (tr = 0; tr < numtris; tr++)
	{
		persistdecaltri_t tmp, *tri;
		for (k = 0; k < 3; k++)
		{
			VectorAdd(points[tr*3+k], cc->shift, tmp.vertex[k]);
			CL_Decal_VertexAttribs(ctx, surf, page, points[tr*3+k], tmp.vertex[k], tmp.texcoord[k], tmp.lmcoord[k], &tmp.valpha[k]);
			VectorAdd(tmp.vertex[k], lift, tmp.vertex[k]);
		}
		//FTESurf Patch 1721: past the depth fade at every corner draws nothing.  A Source-sized decal's deep box
		//reached the wall behind a prop hull, and those invisible tris counted the decal placed (no retry).
		if (tmp.valpha[0] <= 0 && tmp.valpha[1] <= 0 && tmp.valpha[2] <= 0)
			continue;
		tri = CL_PersistTri_Alloc();
		tri->lightmap = page;
		memcpy(tri->vertex, tmp.vertex, sizeof(tri->vertex));
		memcpy(tri->texcoord, tmp.texcoord, sizeof(tri->texcoord));
		memcpy(tri->lmcoord, tmp.lmcoord, sizeof(tri->lmcoord));
		memcpy(tri->valpha, tmp.valpha, sizeof(tri->valpha));
		tri->next = cc->rec->tris;
		cc->rec->tris = tri;
	}
}

//(Re)clip a persistent decal's geometry. Resolves the shader BY NAME (returns the QC-registered
//_lm shader; never fabricate) and stamps the current r_regsequence epoch. Returns false if it
//produced no geometry (no shader / no world / off any surface).
static qboolean CL_ClipPersistDecal(persistdecal_t *rec)
{
	cl_persistdecal_clipctx_t cc;
	vec3_t cliptan1, cliptan2;
	float clipsize;

	CL_PersistTri_FreeList(rec->tris);
	rec->tris = NULL;
	rec->builtepoch = r_regsequence;

	rec->shader = R_RegisterShader(rec->shadername, SUF_NONE, NULL);
	if (!rec->shader || !cl.worldmodel)
		return false;

	if ((rec->clipflags & PDC_SOURCESIZE) && rec->shader->decalsize[0] > 0 && rec->shader->decalsize[1] > 0)
	{	//FTESurf Patch 1721: side's length is 1/height, aspect width/height (CL_Decal_SetupCtx)
		float l = VectorLength(rec->side);
		if (l > 0)
		{
			VectorScale(rec->side, 1/(l * rec->shader->decalsize[1]), rec->side);
			rec->aspect = rec->shader->decalsize[0] / rec->shader->decalsize[1];
		}
	}
	cc.rec = rec;
	VectorClear(cc.shift);
	CL_Decal_SetupCtx(&cc.base, rec->shader, rec->origin, rec->up, rec->side, rec->rgba, rec->rgba[3], rec->aspect, rec->texrange, cliptan1, cliptan2, &clipsize);
	if (rec->clipflags & PDC_NO_LIGHTMAP)
		cc.base.dolm = false;
	rec->dolm = cc.base.dolm;
	Mod_ClipDecal(cl.worldmodel, rec->origin, cc.base.axis[0], cliptan1, cliptan2, clipsize, 0,0, CL_AddDecalStatic_Callback, &cc);
	if (rec->clipflags & PDC_SOURCE)
	{	//FTESurf Patch 772: where Source puts a decal and the world's leaves do not reach --
		//displacements, and the brush entities in this packet. Source stores a brush entity's
		//model about its origin, so the decal is clipped in model space and shifted back; a
		//turned one is left out, and a mover's paint stays where it was clipped.
		packet_entities_t *pack = cl.currentpackentities;
		entity_state_t *es;
		model_t *m;
		vec3_t c;
		int i, k;
		float reach = 0.5f * clipsize * sqrt(DotProduct(cliptan1,cliptan1) + DotProduct(cliptan2,cliptan2) + 1);
		Mod_ClipDecalDisplacements(cl.worldmodel, rec->origin, cc.base.axis[0], cliptan1, cliptan2, clipsize, CL_AddDecalStatic_Callback, &cc);
		for (i = 0; pack && i < pack->num_entities; i++)
		{
			es = &pack->entities[i];
			if (es->modelindex <= 0 || es->modelindex >= MAX_PRECACHE_MODELS)
				continue;
			m = cl.model_precache[es->modelindex];
			if (!m || m->submodelof != cl.worldmodel || m->loadstate != MLS_LOADED)
				continue;
			if (es->angles[0] || es->angles[1] || es->angles[2])
				continue;
			VectorSubtract(rec->origin, es->origin, c);
			for (k = 0; k < 3; k++)
				if (c[k] + reach < m->mins[k] || c[k] - reach > m->maxs[k])
					break;
			if (k < 3)
				continue;
			VectorCopy(es->origin, cc.shift);
			Mod_ClipDecal(m, c, cc.base.axis[0], cliptan1, cliptan2, clipsize, 0,0, CL_AddDecalStatic_Callback, &cc);
		}
		VectorClear(cc.shift);
	}
	{
		persistdecaltri_t *tri;
		int k;
		ClearBounds(rec->mins, rec->maxs);
		for (tri = rec->tris; tri; tri = tri->next)
			for (k = 0; k < 3; k++)
				AddPointToBounds(tri->vertex[k], rec->mins, rec->maxs);
	}
	memset(&rec->pvs, 0, sizeof(rec->pvs));
	if (rec->tris && cl.worldmodel->funcs.FindTouchedLeafs)
		cl.worldmodel->funcs.FindTouchedLeafs(cl.worldmodel, &rec->pvs, rec->mins, rec->maxs);
	return rec->tris != NULL;
}

int CL_AddPersistentDecal(const char *shadername, const vec3_t origin, const vec3_t up, const vec3_t side, const vec3_t rgb, float alpha, float aspect, float lifetime, const float *texrange, unsigned int clipflags)
{
	int idx;
	persistdecal_t *rec;
	unsigned int seq;

	idx = CL_PersistDecal_AllocSlot();
	if (idx < 0)
		return -1;	//store full -> caller falls back to the transient adddecal path
	rec = &cl_persistdecals[idx];
	seq = rec->seq;
	memset(rec, 0, sizeof(*rec));
	rec->seq = seq;
	rec->inuse = 1;
	Q_strncpyz(rec->shadername, shadername, sizeof(rec->shadername));
	VectorCopy(origin, rec->origin);
	VectorCopy(up, rec->up);
	VectorCopy(side, rec->side);
	VectorCopy(rgb, rec->rgba);
	rec->rgba[3] = alpha;
	rec->aspect = aspect;
	if (texrange)
		Vector4Copy(texrange, rec->texrange);
	else
		Vector4Set(rec->texrange, 0, 1, 0, 1);
	rec->die = (lifetime > 0) ? cl.time + lifetime : 0;
	rec->clipflags = clipflags;

	if (!CL_ClipPersistDecal(rec))
	{	//off-surface / no world / no shader -> caller falls back to the transient path
		CL_PersistDecal_FreeSlot(idx);
		return -1;
	}
	return PDH_MAKE(idx, rec->seq);
}
qboolean CL_PersistentDecalAlive(int handle)
{
	persistdecal_t *rec = CL_PersistDecal_Resolve(handle);
	return rec && (!rec->die || rec->die >= cl.time);
}
void CL_KeepPersistentDecal(int handle)
{
	persistdecal_t *rec = CL_PersistDecal_Resolve(handle);
	if (rec && rec->die >= cl.time)
		rec->die = 0;
}
void CL_RemovePersistentDecal(int handle)
{
	persistdecal_t *rec = CL_PersistDecal_Resolve(handle);
	if (rec)
		CL_PersistDecal_FreeSlot((int)(rec - cl_persistdecals));
}
void CL_UpdatePersistentDecal(int handle, const vec3_t rgb, float alpha)
{
	persistdecal_t *rec = CL_PersistDecal_Resolve(handle);
	if (rec)
	{
		VectorCopy(rgb, rec->rgba);
		rec->rgba[3] = alpha;
	}
}

//Re-copy one persistent decal's cached tris into the transient scene buffer (no BSP clip). This is
//R_AddClippedDecal PLUS per-vertex lmcoord + per-tri lightmap-page split, so the _lm shader lights it.
static void CL_EmitPersistDecalTris(persistdecal_t *rec)
{
	persistdecaltri_t *tri;
	for (tri = rec->tris; tri; tri = tri->next)
	{
		scenetris_t *t = CL_Decal_OpenStrip(rec->shader, BEF_NODLIGHT|BEF_NOSHADOWS|BEF_DECALDEPTH, tri->lightmap);
		int k;
		if (cl_numstrisvert + 3 > cl_maxstrisvert)
			cl_stris_ExpandVerts(cl_numstrisvert + 3 + 256);
		if (cl_maxstrisidx < cl_numstrisidx + 3)
		{
			cl_maxstrisidx = cl_numstrisidx + 3 + 256;
			cl_strisidx = BZ_Realloc(cl_strisidx, sizeof(*cl_strisidx)*cl_maxstrisidx);
		}
		for (k = 0; k < 3; k++)
		{
			VectorCopy(tri->vertex[k], cl_strisvertv[cl_numstrisvert]);
			cl_strisvertt[cl_numstrisvert][0] = tri->texcoord[k][0];
			cl_strisvertt[cl_numstrisvert][1] = tri->texcoord[k][1];
			cl_strisvertc[cl_numstrisvert][0] = rec->rgba[0];
			cl_strisvertc[cl_numstrisvert][1] = rec->rgba[1];
			cl_strisvertc[cl_numstrisvert][2] = rec->rgba[2];
			cl_strisvertc[cl_numstrisvert][3] = rec->rgba[3] * tri->valpha[k];
			cl_strisvertlm[cl_numstrisvert][0] = tri->lmcoord[k][0];
			cl_strisvertlm[cl_numstrisvert][1] = tri->lmcoord[k][1];
			cl_strisidx[cl_numstrisidx++] = cl_numstrisvert - t->firstvert;
			cl_numstrisvert++;
		}
		t->numvert += 3;
		t->numidx += 3;
	}
}
//FTESurf Patch 772: a portal or mirror view draws the main view's scene tris (BE_GenModelBatches),
//so a decal outside the main frustum may still be seen through one. Cull only on frames that follow
//one with no such view; the skyroom draws no scene tris (RDF_DISABLEPARTICLES) and does not count.
//The first frame a portal appears, the main view has already culled: a one-frame pop in it.
static int cl_persistdecal_otherplaceframe;	//FTESurf Patch 1698: a portal into another place, not a water capture
void CL_PersistentDecals_PortalView(qboolean otherplace)
{
	cl_persistdecal_portalframe = cls.framecount;
	if (otherplace)
		cl_persistdecal_otherplaceframe = cls.framecount;
}
void CL_EmitPersistentDecals(const qbyte *vis, const int *areas)
{
	extern qboolean R_EntPVSSource(void);
	int i;
	qboolean cull = (unsigned int)(cls.framecount - cl_persistdecal_portalframe) > 1;
	//FTESurf Patch 1698: another stage's decal is not drawn in your sky. A water capture shows this view's PVS
	//mirrored, so only a portal into another place, last frame, keeps decals outside it.
	qboolean pvscull = (unsigned int)(cls.framecount - cl_persistdecal_otherplaceframe) > 1 && vis && R_EntPVSSource();
	if (areas && (areas[0] < 1 || areas[1] <= 0))
		areas = NULL;	//eye in solid: no area is connected to it (gl_alias.c)
	for (i = 0; i < cl_numpersistdecals; i++)
	{
		persistdecal_t *rec = &cl_persistdecals[i];
		if (!rec->inuse)
			continue;
		if (rec->die && rec->die < cl.time)
		{
			CL_PersistDecal_FreeSlot(i);
			continue;
		}
		if (cl_persistdecals_reclip || rec->builtepoch != r_regsequence)	//renderer restart / lightmap-atlas rebuild -> re-resolve shader (stale ptr) + re-clip (stale page)
			CL_ClipPersistDecal(rec);
		if (!rec->shader || !rec->tris)
			continue;
		if (cull && R_CullBox(rec->mins, rec->maxs))
			continue;
		if (pvscull && rec->pvs.num_leafs && !cl.worldmodel->funcs.EdictInFatPVS(cl.worldmodel, &rec->pvs, vis, areas))
			continue;
		if ((rec->clipflags & PDC_TEXTURE_READY) && R_GetShaderSizes(rec->shader, NULL, NULL, false) <= 0)
			continue;
		CL_EmitPersistDecalTris(rec);
	}
	cl_persistdecals_reclip = false;
}
//Called from the renderer-restart path (renderer.c): the shader cache was Z_Free'd and the lightmap atlas
//rebuilt, so every record's rec->shader is now dangling and tri->lightmap pages are stale. r_regsequence is
//NOT bumped on vid_restart, so flag a re-resolve+re-clip on the next emit (which replaces rec->shader BEFORE
//it is used, so no use-after-free).
void CL_PersistentDecals_Restarted(void)
{
	cl_persistdecals_reclip = true;
}
void CL_WipePersistentDecals(void)
{	//map change / disconnect / CSQC restart: drop all decals (QC handles reset with them)
	int i;
	for (i = 0; i < cl_numpersistdecals; i++)
		if (cl_persistdecals[i].inuse)
			CL_PersistDecal_FreeSlot(i);
}

/*
FTESurf Patch 2717: a mesh that lies on the world and never changes (ramp wear, cl_rampwear.qc). csprogs hands it over once
(worldmesh_set) and asks for it in each scene (worldmesh_draw). It sits in a buffer on the GPU; every view -- the main one,
a portal, a water capture -- draws the surfaces that its own PVS, frustum and the reach let through. As loose polygons csprogs
walked every triangle every frame, and a ramp of another stage showed its marks against your sky, because Source does not
draw the ramp or the walls before it when their leaves are out of the PVS (Patch 1698 fixed the same for decals).
*/
typedef struct
{
	vec3_t mins, maxs;
	unsigned int firstpart, numparts;	//leaf records; none: its place is not known and it is never culled by them
	mesh_t mesh;
} worldmeshsurf_t;
typedef struct {vec3_t mins, maxs;} worldmeshbox_t;
static struct
{
	char shadername[MAX_QPATH];
	shader_t *shader;		//NULL after a renderer restart, until csprogs asks again
	model_t *world;			//its leaves and the buffer belong to this one
	qboolean located;		//the leaf records are built (the world was loaded)
	float reach;			//0: not asked for in this scene
	unsigned int numsurfs, numverts;
	worldmeshsurf_t *surfs;
	worldmeshbox_t *boxes;	//their boxes again, close together: every view asks all of them and keeps few
	mesh_t **list;			//what a view draws, numsurfs for each recursion level: an outer view is still drawing its own
	pvscache_t *parts;
	unsigned int numparts, maxparts;
	vecV_t *coord;
	vec2_t *st;
	avec4_t *rgba;
	index_t *index;			//each surface from 0
	vbo_t vbo;
	unsigned int drawn, offered;	//the last main view's
} cl_worldmesh;

#define WM_MAXPTS 64
typedef struct
{
	model_t *w;
	unsigned int *stamp, seq;		//by cluster: the last surface that has it
	unsigned int n, max, found;
	struct {int cluster, area;} *c;
} worldmeshwalk_t;
static void CL_WorldMesh_AddCluster(worldmeshwalk_t *k, int cluster, int area)
{
	if (cluster < 0 || cluster >= k->w->numclusters)
		return;
	k->found++;
	if (k->stamp[cluster] == k->seq)
		return;
	k->stamp[cluster] = k->seq;
	if (k->n == k->max)
	{
		k->max = k->max ? k->max*2 : 256;
		k->c = BZ_Realloc(k->c, sizeof(*k->c)*k->max);
	}
	k->c[k->n].cluster = cluster;
	k->c[k->n].area = area;
	k->n++;
}
//every leaf a polygon passes through: cut by the nodes on the way down. The caller lifts it off its face.
static void CL_WorldMesh_Walk(worldmeshwalk_t *k, const mnode_t *node, vec3_t *pt, int n)
{
	vec3_t side[2][WM_MAXPTS+4];
	float d[WM_MAXPTS+4];
	int i, j, c[2], front, back;
	while (node->contents == -1)
	{
		for (i = 0, front = back = 0; i < n; i++)
		{
			d[i] = DotProduct(pt[i], node->plane->normal) - node->plane->dist;
			front += d[i] > 0.01f;
			back += d[i] < -0.01f;
		}
		if (front && !back)
			node = node->children[0];
		else if (back && !front)
			node = node->children[1];
		else if (!front || n >= WM_MAXPTS)
		{	//in the plane itself, or too many corners to cut again: both sides
			CL_WorldMesh_Walk(k, node->children[0], pt, n);
			node = node->children[1];
		}
		else
		{
			c[0] = c[1] = 0;
			for (i = 0; i < n; i++)
			{
				j = i+1 == n ? 0 : i+1;
				if (d[i] >= 0)
				{
					VectorCopy(pt[i], side[0][c[0]]);
					c[0]++;
				}
				if (d[i] <= 0)
				{
					VectorCopy(pt[i], side[1][c[1]]);
					c[1]++;
				}
				if ((d[i] > 0 && d[j] < 0) || (d[i] < 0 && d[j] > 0))
				{
					vec3_t mid;
					VectorInterpolate(pt[i], d[i] / (d[i]-d[j]), pt[j], mid);
					VectorCopy(mid, side[0][c[0]]);
					c[0]++;
					VectorCopy(mid, side[1][c[1]]);
					c[1]++;
				}
			}
			if (c[0])
				CL_WorldMesh_Walk(k, node->children[0], side[0], c[0]);
			if (!c[1])
				return;
			pt = side[1];
			n = c[1];
			node = node->children[1];
			if (node->contents == -1)
			{	//side[] is written again by the next cut
				CL_WorldMesh_Walk(k, node, pt, n);
				return;
			}
		}
	}
	CL_WorldMesh_AddCluster(k, ((const mleaf_t*)node)->cluster, ((const mleaf_t*)node)->area);
}
//The leaf records, in the same form as an entity's, so the areas a door closes count as they do for those.
static void CL_WorldMesh_Locate(void)
{
	worldmeshwalk_t k;
	unsigned int s, i, j, a;
	double t = Sys_DoubleTime();
	unsigned int lost = 0;
	memset(&k, 0, sizeof(k));
	k.w = cl_worldmesh.world;
	cl_worldmesh.located = true;
	if (!(k.w->engineflags & MDLF_SOURCEBSP) || !k.w->nodes || k.w->numclusters <= 0 || !k.w->funcs.FindTouchedLeafs || !k.w->funcs.EdictInFatPVS)
		return;
	k.stamp = BZ_Malloc(sizeof(*k.stamp)*k.w->numclusters);
	memset(k.stamp, 0, sizeof(*k.stamp)*k.w->numclusters);
	for (s = 0; s < cl_worldmesh.numsurfs; s++)
	{
		worldmeshsurf_t *surf = &cl_worldmesh.surfs[s];
		const vecV_t *v = cl_worldmesh.coord + surf->mesh.vbofirstvert;
		qboolean known = true;
		k.seq++;
		k.n = 0;
		for (i = 0; i+2 < (unsigned int)surf->mesh.numvertexes && known; i += 3)
		{
			vec3_t pt[3], e1, e2, nrm, lo, hi;
			unsigned int side;
			VectorSubtract(v[i+1], v[i], e1);
			VectorSubtract(v[i+2], v[i], e2);
			CrossProduct(e1, e2, nrm);
			if (!VectorNormalize(nrm))
				continue;	//no area
			//the winding is not promised to face out, and one side of a face is solid, which has no cluster: ask both
			k.found = 0;
			for (side = 0; side < 2; side++)
			{
				for (j = 0; j < 3; j++)
					VectorMA(v[i+j], side ? -0.5f : 0.5f, nrm, pt[j]);
				CL_WorldMesh_Walk(&k, k.w->nodes, pt, 3);
			}
			if (!k.found)
			{	//a displacement below its own brush's face: the leaves around it
				pvscache_t pc;
				ClearBounds(lo, hi);
				for (j = 0; j < 3; j++)
					AddPointToBounds(v[i+j], lo, hi);
				for (j = 0; j < 3; j++)
				{
					lo[j] -= 16;
					hi[j] += 16;
				}
				k.w->funcs.FindTouchedLeafs(k.w, &pc, lo, hi);
				if (pc.num_leafs <= 0)
					known = false;
				else for (j = 0; j < (unsigned int)pc.num_leafs; j++)
					CL_WorldMesh_AddCluster(&k, pc.leafnums[j], pc.areanum);
			}
		}
		if (!known || !k.n)
		{
			lost++;
			continue;
		}
		surf->firstpart = cl_worldmesh.numparts;
		for (i = 0; i < k.n; i++)
		{
			pvscache_t *pc;
			if (k.c[i].cluster < 0)
				continue;	//filed
			a = k.c[i].area;
			pc = NULL;
			for (j = i; j < k.n; j++)
			{
				if (k.c[j].cluster < 0 || (unsigned int)k.c[j].area != a)
					continue;
				if (!pc || pc->num_leafs == MAX_ENT_LEAFS)
				{
					if (cl_worldmesh.numparts == cl_worldmesh.maxparts)
					{
						cl_worldmesh.maxparts = cl_worldmesh.maxparts ? cl_worldmesh.maxparts*2 : 256;
						cl_worldmesh.parts = BZ_Realloc(cl_worldmesh.parts, sizeof(*cl_worldmesh.parts)*cl_worldmesh.maxparts);
					}
					pc = &cl_worldmesh.parts[cl_worldmesh.numparts++];
					memset(pc, 0, sizeof(*pc));
					pc->areanum = a;
				}
				pc->leafnums[pc->num_leafs++] = k.c[j].cluster;
				k.c[j].cluster = -1;
			}
		}
		surf->numparts = cl_worldmesh.numparts - surf->firstpart;
	}
	BZ_Free(k.stamp);
	BZ_Free(k.c);
	Con_DPrintf("worldmesh: %u surfaces in %u leaf records, %u with no place, %.2f ms\n", cl_worldmesh.numsurfs, cl_worldmesh.numparts, lost, (Sys_DoubleTime()-t)*1000);
}
//The GPU's copy only (a renderer restart, a new map): the next draw makes it again.
void CL_WorldMesh_Purge(void)
{
	if (cl_worldmesh.vbo.vertcount && qrenderer)
	{
		BE_VBO_Destroy(&cl_worldmesh.vbo.coord, cl_worldmesh.vbo.vbomem);
		BE_VBO_Destroy(&cl_worldmesh.vbo.indicies, cl_worldmesh.vbo.ebomem);
	}
	memset(&cl_worldmesh.vbo, 0, sizeof(cl_worldmesh.vbo));
	cl_worldmesh.shader = NULL;
	cl_worldmesh.reach = 0;
}
void CL_WorldMesh_Free(void)
{
	CL_WorldMesh_Purge();
	BZ_Free(cl_worldmesh.surfs);
	BZ_Free(cl_worldmesh.boxes);
	BZ_Free(cl_worldmesh.list);
	BZ_Free(cl_worldmesh.parts);
	BZ_Free(cl_worldmesh.coord);
	BZ_Free(cl_worldmesh.st);
	BZ_Free(cl_worldmesh.rgba);
	BZ_Free(cl_worldmesh.index);
	memset(&cl_worldmesh, 0, sizeof(cl_worldmesh));
}
//verts: 9 floats each (xyz, st, rgba), three to a triangle, surface after surface; tris: each surface's triangle count
qboolean CL_WorldMesh_Set(const char *shadername, const float *verts, const int *tris, unsigned int numsurfs, unsigned int numverts)
{
	unsigned int s, i, v;
	CL_WorldMesh_Free();
	if (!cl.worldmodel || !numsurfs || !numverts || numverts > MAX_INDICIES || strlen(shadername) >= sizeof(cl_worldmesh.shadername))
		return false;
	Q_strncpyz(cl_worldmesh.shadername, shadername, sizeof(cl_worldmesh.shadername));
	cl_worldmesh.world = cl.worldmodel;
	cl_worldmesh.numsurfs = numsurfs;
	cl_worldmesh.numverts = numverts;
	cl_worldmesh.surfs = BZ_Malloc(sizeof(*cl_worldmesh.surfs)*numsurfs);
	memset(cl_worldmesh.surfs, 0, sizeof(*cl_worldmesh.surfs)*numsurfs);
	cl_worldmesh.boxes = BZ_Malloc(sizeof(*cl_worldmesh.boxes)*numsurfs);
	cl_worldmesh.list = BZ_Malloc(sizeof(*cl_worldmesh.list)*numsurfs*R_MAX_RECURSE);
	cl_worldmesh.coord = BZ_Malloc(sizeof(*cl_worldmesh.coord)*numverts);
	cl_worldmesh.st = BZ_Malloc(sizeof(*cl_worldmesh.st)*numverts);
	cl_worldmesh.rgba = BZ_Malloc(sizeof(*cl_worldmesh.rgba)*numverts);
	cl_worldmesh.index = BZ_Malloc(sizeof(*cl_worldmesh.index)*numverts);
	memset(cl_worldmesh.coord, 0, sizeof(*cl_worldmesh.coord)*numverts);
	for (s = 0, v = 0; s < numsurfs; s++)
	{
		worldmeshsurf_t *surf = &cl_worldmesh.surfs[s];
		mesh_t *m = &surf->mesh;
		m->numvertexes = m->numindexes = tris[s]*3;	//the caller made sure these add up to numverts
		m->vbofirstvert = m->vbofirstelement = v;
		m->xyz_array = cl_worldmesh.coord+v;
		m->st_array = cl_worldmesh.st+v;
		m->colors4f_array[0] = cl_worldmesh.rgba+v;
		m->indexes = cl_worldmesh.index+v;
		ClearBounds(surf->mins, surf->maxs);
		for (i = 0; i < (unsigned int)m->numvertexes; i++, v++, verts += 9)
		{
			VectorCopy(verts, cl_worldmesh.coord[v]);
			Vector2Copy(verts+3, cl_worldmesh.st[v]);
			Vector4Copy(verts+5, cl_worldmesh.rgba[v]);
			cl_worldmesh.index[v] = i;
			AddPointToBounds(verts, surf->mins, surf->maxs);
		}
		VectorCopy(surf->mins, cl_worldmesh.boxes[s].mins);
		VectorCopy(surf->maxs, cl_worldmesh.boxes[s].maxs);
	}
	return true;
}
qboolean CL_WorldMesh_Draw(float reach)
{
	if (!cl_worldmesh.numsurfs || cl_worldmesh.world != cl.worldmodel || !qrenderer)
		return false;
	if (!cl_worldmesh.shader)
		cl_worldmesh.shader = R_RegisterCustom(NULL, cl_worldmesh.shadername, 0, Shader_PolygonShader, NULL);
	cl_worldmesh.reach = reach;
	return true;
}
void CL_WorldMesh_Report(unsigned int *drawn, unsigned int *offered)
{
	*drawn = cl_worldmesh.drawn;
	*offered = cl_worldmesh.offered;
}
static void CL_WorldMesh_Upload(void)
{
	vbobctx_t ctx;
	unsigned int i, s, n = cl_worldmesh.numverts;
	index_t *idx = BZ_Malloc(sizeof(*idx)*n);
	for (s = 0; s < cl_worldmesh.numsurfs; s++)
	{	//the GPU's count from the buffer's start
		const mesh_t *m = &cl_worldmesh.surfs[s].mesh;
		for (i = 0; i < (unsigned int)m->numindexes; i++)
			idx[m->vbofirstelement+i] = m->vbofirstvert + m->indexes[i];
	}
	BE_VBO_Begin(&ctx, (sizeof(*cl_worldmesh.coord)+sizeof(*cl_worldmesh.st)+sizeof(*cl_worldmesh.rgba))*n);
	BE_VBO_Data(&ctx, cl_worldmesh.coord, sizeof(*cl_worldmesh.coord)*n, &cl_worldmesh.vbo.coord);
	BE_VBO_Data(&ctx, cl_worldmesh.st, sizeof(*cl_worldmesh.st)*n, &cl_worldmesh.vbo.texcoord);
	BE_VBO_Data(&ctx, cl_worldmesh.rgba, sizeof(*cl_worldmesh.rgba)*n, &cl_worldmesh.vbo.colours[0]);
	BE_VBO_Finish(&ctx, idx, sizeof(*idx)*n, &cl_worldmesh.vbo.indicies, &cl_worldmesh.vbo.vbomem, &cl_worldmesh.vbo.ebomem);
	cl_worldmesh.vbo.colours_bytes = false;
	cl_worldmesh.vbo.vertcount = cl_worldmesh.vbo.indexcount = n;
	BZ_Free(idx);
}
//From BE_GenModelBatches, once a view, before the loose polygons join the lists: those are drawn over it, as before.
void CL_WorldMesh_Emit(batch_t **batches)
{
	extern qboolean R_EntPVSSource(void);
	const qbyte *vis = r_refdef.sceneentvis;
	const int *areas = r_refdef.sceneareas;
	shader_t *shader = cl_worldmesh.shader;
	mesh_t **list;
	batch_t *b;
	unsigned int s, i, n = 0, offered = 0;
	float reach = cl_worldmesh.reach, d;
	if (!(reach > 0) || !shader || cl_worldmesh.world != cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED || r_refdef.recurse >= R_MAX_RECURSE)
		return;
	if ((unsigned int)shader->sort >= SHADER_SORT_COUNT)
		return;
	if (!cl_worldmesh.located)
		CL_WorldMesh_Locate();
	if (!R_EntPVSSource())
		vis = NULL;
	if (areas && (areas[0] < 1 || areas[1] <= 0))
		areas = NULL;	//eye in solid: no area is connected to it (gl_alias.c)
	list = cl_worldmesh.list + r_refdef.recurse*cl_worldmesh.numsurfs;
	for (s = 0; s < cl_worldmesh.numsurfs; s++)
	{
		worldmeshbox_t *box = &cl_worldmesh.boxes[s];
		worldmeshsurf_t *surf;
		for (i = 0, d = 0; i < 3; i++)
		{	//from the eye to its box
			float o = r_refdef.vieworg[i];
			o = o < box->mins[i] ? box->mins[i]-o : o > box->maxs[i] ? o-box->maxs[i] : 0;
			d += o*o;
		}
		if (d > reach*reach || R_CullBox(box->mins, box->maxs))
			continue;
		surf = &cl_worldmesh.surfs[s];
		offered++;
		if (vis && surf->numparts)
		{
			for (i = 0; i < surf->numparts; i++)
				if (cl.worldmodel->funcs.EdictInFatPVS(cl.worldmodel, &cl_worldmesh.parts[surf->firstpart+i], vis, areas))
					break;
			if (i == surf->numparts)
				continue;
		}
		list[n++] = &surf->mesh;
	}
	if (!r_refdef.recurse)
	{
		cl_worldmesh.drawn = n;
		cl_worldmesh.offered = offered;
	}
	if (!n)
		return;
	b = BE_GetTempBatch();
	if (!b)
		return;
	if (!cl_worldmesh.vbo.vertcount)
		CL_WorldMesh_Upload();
	memset(b, 0, sizeof(*b));
	for (i = 0; i < MAXRLIGHTMAPS; i++)
		b->lightmap[i] = -1;
	b->ent = &r_worldentity;
	b->mesh = list;
	b->meshes = n;
	b->vbo = &cl_worldmesh.vbo;
	b->shader = shader;
	b->flags = BEF_NOSHADOWS;
	b->next = batches[shader->sort];
	batches[shader->sort] = b;
}

void R_AddItemTimer(vec3_t shadoworg, float yaw, float radius, float percent, vec3_t rgb)
{
	vec3_t eang;
	shader_t *s;
	cl_adddecal_ctx_t ctx;

//	if (!r_shadows.value)
//		return;

	s = R_RegisterShader("timershader", SUF_NONE,
		"{\n"
			"polygonoffset\n"
			"fte_program itemtimer\n"
			"{\n"
				"map $diffuse\n"
				"blendfunc src_alpha one\n"
				"rgbgen vertex\n"
				"alphagen vertex\n"
			"}\n"
		"}\n");
	if (!s->prog)
		return;
	TEXASSIGN(s->defaulttextures->base, balltexture);


	eang[0] = 0;
	eang[1] = yaw;
	eang[2] = 0;
	AngleVectors(eang, ctx.axis[1], ctx.axis[2], ctx.axis[0]);
	VectorNegate(ctx.axis[0], ctx.axis[0]);

	ctx.offset[2] = DotProduct(shadoworg, ctx.axis[2]) + 0.5*radius;
	ctx.offset[1] = DotProduct(shadoworg, ctx.axis[1]) + 0.5*radius;
	ctx.offset[0] = DotProduct(shadoworg, ctx.axis[0]);
	ctx.scale[1] = 1/radius;
	ctx.scale[2] = 1/radius;
	ctx.scale[0] = 0;//.5/radius;

	if (R2D_Flush)
		R2D_Flush();

	CL_Decal_InitStrips(&ctx, s);
	Vector4Set(ctx.rgbavalue, rgb[0], rgb[1], rgb[2], percent);
	Mod_ClipDecal(cl.worldmodel, shadoworg, ctx.axis[0], ctx.axis[1], ctx.axis[2], radius, 0,0, CL_AddDecal_Callback, &ctx);
}
void CLQ1_AddShadow(entity_t *ent)
{
	float radius;
	vec3_t shadoworg;
	vec3_t eang;
	float tx, ty;
	shader_t *s;
	cl_adddecal_ctx_t ctx;

	if (!r_blobshadows || !ent->model || (ent->model->type != mod_alias && ent->model->type != mod_halflife) || (ent->flags & RF_NOSHADOW))
		return;

	s = R_RegisterShader("shadowshader", SUF_NONE,
		"{\n"
			"polygonoffset\n"
			"{\n"
				"map $diffuse\n"
				"blendfunc blend\n"
				"rgbgen vertex\n"
				"alphagen vertex\n"
			"}\n"
		"}\n");
	TEXASSIGN(s->defaulttextures->base, balltexture);

	tx = ent->model->maxs[0] - ent->model->mins[0];
	ty = ent->model->maxs[1] - ent->model->mins[1];

	if (tx > ty)
		radius = tx;
	else
		radius = ty;
	radius/=2;

	shadoworg[0] = ent->origin[0];
	shadoworg[1] = ent->origin[1];
	shadoworg[2] = ent->origin[2] + ent->model->mins[2];

	eang[0] = 0;
	eang[1] = ent->angles[1];
	eang[2] = 0;
	AngleVectors(eang, ctx.axis[1], ctx.axis[2], ctx.axis[0]);
	VectorNegate(ctx.axis[0], ctx.axis[0]);

	ctx.offset[2] = DotProduct(shadoworg, ctx.axis[2]) + 0.5*radius;
	ctx.offset[1] = DotProduct(shadoworg, ctx.axis[1]) + 0.5*radius;
	ctx.offset[0] = DotProduct(shadoworg, ctx.axis[0]);
	ctx.scale[1] = 1/radius;
	ctx.scale[2] = 1/radius;
	ctx.scale[0] = 0.5/radius;

	if (R2D_Flush)
		R2D_Flush();

	CL_Decal_InitStrips(&ctx, s);
	Vector4Set(ctx.rgbavalue, 0, 0, 0, r_blobshadows*((ent->flags & RF_TRANSLUCENT)?ent->shaderRGBAf[3]:1));
	Mod_ClipDecal(cl.worldmodel, shadoworg, ctx.axis[0], ctx.axis[1], ctx.axis[2], radius, 0,0, CL_AddDecal_Callback, &ctx);
}
void CLQ1_AddPowerupShell(entity_t *ent, qboolean viewweap, unsigned int effects)
{
	entity_t *shell;
	if (!(effects & (EF_BLUE | EF_RED | EF_GREEN)) || !v_powerupshell.value || !ent)
		return;

	if (cl_numvisedicts == cl_maxvisedicts)
		return;		// object list is full
	shell = &cl_visedicts[cl_numvisedicts++];

	*shell = *ent;

	/*view weapons are much closer to the screen, the scales don't work too well, so use a different shader with a smaller expansion*/
	if (viewweap)
	{
		shell->forcedshader = R_RegisterShader("powerups/shellweapon", SUF_NONE,
				"{\n"
					"program defaultpowerupshell\n"
					"sort additive\n"
					"deformVertexes wave 100 sin 0.5 0 0 0\n"
					"noshadows\n"
					"surfaceparm nodlight\n"
					"{\n"
						"map $whiteimage\n"
						"rgbgen entity\n"
						"alphagen entity\n"
						"blendfunc src_alpha one\n"
					"}\n"
				"}\n"
			);
	}
	else
	{
		shell->forcedshader = R_RegisterShader("powerups/shell", SUF_NONE,
				"{\n"
					"program defaultpowerupshell\n"
					"sort additive\n"
					"deformVertexes wave 100 sin 3 0 0 0\n"
					"noshadows\n"
					"surfaceparm nodlight\n"
					"{\n"
						"map $whiteimage\n"
						"rgbgen entity\n"
						"alphagen entity\n"
						"blendfunc src_alpha one\n"
					"}\n"
				"}\n"
			);
	}
	shell->shaderRGBAf[0] *= (effects & EF_RED)?1:0;
	shell->shaderRGBAf[1] *= (effects & EF_GREEN)?1:0;
	shell->shaderRGBAf[2] *= (effects & EF_BLUE)?1:0;
	shell->shaderRGBAf[3] *= v_powerupshell.value;
	/*let the shader do all the work*/
	shell->flags &= ~RF_TRANSLUCENT|RF_ADDITIVE;
}

//nettest Patch 155: `model` is used only to ask how long a sequence lasts, and
//only when the rate is negative - a reversed sequence has to start at its END,
//which is the one thing the client cannot work out from the timestamps alone.
//Callers that genuinely have no model (the tag-parent paths below, which are
//building a framestate for something whose model they have not resolved yet)
//pass NULL and get 0, i.e. a reversed sequence there pins to its first pose.
//That is a corner of a corner - a tag parent playing an animation backwards -
//and every path that actually renders a monster has its model to hand.
static void CL_LerpNetFrameState(framestate_t *fs, lerpents_t *le, model_t *model)
{
	int fsanim;
	float rate = le->animrate ? le->animrate : 1;
	for (fsanim = 0; fsanim < FS_COUNT; fsanim++)
	{
		float seqtime = cl.servertime - le->newframestarttime[fsanim];

		fs->g[fsanim].frame[0] = le->newframe[fsanim];
		fs->g[fsanim].frame[1] = le->oldframe[fsanim];

		if (rate == 1)
		{	//the overwhelming majority of entities, and byte-for-byte the old path.
			fs->g[fsanim].frametime[0] = seqtime;
			fs->g[fsanim].frametime[1] = cl.servertime - le->oldframestarttime[fsanim];
		}
		else
		{
			float t = le->animphase[fsanim] + (cl.servertime - le->animphasetime[fsanim]) * rate;
			//A negative rate counts DOWN from the end of the sequence, which is
			//how Half-Life expresses a node-graph transition walked backwards
			//(FindTransition returns *piDir = -1; CTentacle turns that into
			//pev->framerate = -1 with pev->frame parked at 255).
			if (rate < 0 && model)
				t += Mod_GetFrameDuration(model, 0, le->newframe[fsanim]);
			fs->g[fsanim].frametime[0] = t;
			//The outgoing sequence keeps the same rate.  It is only alive for the
			//length of a cross-fade, and the alternative - remembering the rate
			//the previous sequence was playing at - buys nothing visible.
			fs->g[fsanim].frametime[1] = (cl.servertime - le->oldframestarttime[fsanim]) * rate;
		}

		//Wall-clock, deliberately: see the note on framestate_t.seqtime.  Both
		//the frame-blend weight here and the sequence cross-fade in gl_hlmdl.c
		//are asking "how far through the TRANSITION are we", which has nothing
		//to do with how fast the sequence itself is being played.
		fs->g[fsanim].seqtime = seqtime;

		fs->g[fsanim].lerpweight[0] = seqtime / le->framelerpdeltatime[fsanim];
		fs->g[fsanim].lerpweight[0] = bound(0, fs->g[FS_REG].lerpweight[0], 1);
		fs->g[fsanim].lerpweight[1] = 1 - fs->g[fsanim].lerpweight[0];
	}
	fs->g[0].endbone = le->basebone;

	//nettest Patch 125: hand the networked HL bone controllers to the renderer.
	//framestate_t.bonecontrols is what HLMDL_GetBoneData_Internal already reads
	//(gl_hlmdl.c:1367) - it has always been there, and until now only CSQC could
	//ever fill it, which is why a SERVER-side HL model could never aim.
	//
	//Undo the fixed point here, so everything downstream sees the same degrees a
	//CSQC-set controller would have produced.
	fs->bonecontrols[0] = le->bonecontrol[0] * (1.0/ES_BONECONTROL_SCALE);
	fs->bonecontrols[1] = le->bonecontrol[1] * (1.0/ES_BONECONTROL_SCALE);
	fs->bonecontrols[2] = le->bonecontrol[2] * (1.0/ES_BONECONTROL_SCALE);
	fs->bonecontrols[3] = le->bonecontrol[3] * (1.0/ES_BONECONTROL_SCALE);
	fs->bonecontrols[4] = le->bonecontrol[4] * (1.0/ES_BONECONTROL_SCALE);

	//nettest Patch 126: hand the PREVIOUS pair over too, with how far between them
	//we are, so HL_CalcBoneAdj can smooth the bounded controllers.  The fraction is
	//computed the same way the frame lerp above is - elapsed over the delta between
	//the last two arrivals - so a head follows exactly the cadence the body does.
	fs->bonecontrols_old[0] = le->bonecontrol_old[0] * (1.0/ES_BONECONTROL_SCALE);
	fs->bonecontrols_old[1] = le->bonecontrol_old[1] * (1.0/ES_BONECONTROL_SCALE);
	fs->bonecontrols_old[2] = le->bonecontrol_old[2] * (1.0/ES_BONECONTROL_SCALE);
	fs->bonecontrols_old[3] = le->bonecontrol_old[3] * (1.0/ES_BONECONTROL_SCALE);
	fs->bonecontrols_old[4] = le->bonecontrol_old[4] * (1.0/ES_BONECONTROL_SCALE);

	if (le->bonecontroldeltatime > 0)
	{
		float f = (cl.servertime - le->bonecontrolstarttime) / le->bonecontroldeltatime;
		//Clamped, not extrapolated.  Overshooting a head turn past its newest
		//known angle looks worse than arriving early and waiting, and a stalled
		//entity (one that stops sending because nothing changed) would otherwise
		//keep swinging forever.
		if (f < 0) f = 0;
		if (f > 1) f = 1;
		fs->bonecontrol_lerpfrac = f;
	}
	else
		fs->bonecontrol_lerpfrac = 1;	//no history yet: use the newest as-is

	//nettest Patch 126: the jaw, driven by the actual audio.
	//
	//This is how GoldSrc does it and the reason a QC-side approximation never
	//looked right: the mouth is not game state at all, it is the amplitude of
	//whatever this entity is saying, sampled where playback currently is.
	//S_GetChannelLevel already returns exactly that (snd_dma.c) and had no callers
	//outside a CSQC builtin.  Negative means "nothing playing on that channel",
	//which HL_CalcBoneAdj treats as a closed mouth.
	{
		float lvl = S_GetChannelLevel(le - cl.lerpents, CHAN_VOICE);
		fs->mouthopen = (lvl > 0) ? lvl : 0;
	}
}

//nettest Patch 125: carry the parsed HL bone controllers into the lerp entity.
//Kept as its own two-line helper rather than an extra argument on
//CL_UpdateNetFrameLerpState because one of that function's three call sites is
//the player path, which has no entity_state_t to take them from.
//
//No interpolation, deliberately.  These are absolute pose parameters, and
//blending two aim angles across the short way vs the long way round is not
//something the value itself tells you - a turret that snapped from 179 to -179
//would sweep the whole way back through zero.  Half-Life sets them per-frame for
//the same reason.
static void CL_UpdateBoneControls(lerpents_t *le, const entity_state_t *snew)
{
	//Patch 126: keep the previous pair and stamp the arrival, so
	//CL_LerpNetFrameState can blend across the gap.  Only re-stamp when the values
	//actually CHANGED - a monster holding a steady head angle re-sends the same
	//numbers every snapshot, and re-stamping on those would restart a zero-length
	//blend forever and pin the fraction at 0.
	if (memcmp(le->bonecontrol, snew->bonecontrol, sizeof(le->bonecontrol)))
	{
		float dt = cl.servertime - le->bonecontrolstarttime;
		memcpy(le->bonecontrol_old, le->bonecontrol, sizeof(le->bonecontrol_old));
		memcpy(le->bonecontrol, snew->bonecontrol, sizeof(le->bonecontrol));
		//Guard the first update on an entity (starttime 0 -> a huge dt) and any
		//hitch, or the blend would take minutes.  0.1s is the AI think rate these
		//come from, which is the common case by a wide margin.
		if (dt <= 0 || dt > 0.5)
			dt = 0.1;
		le->bonecontrolstarttime = cl.servertime;
		le->bonecontroldeltatime = dt;
	}
}

//nettest Patch 155: carry the parsed playback rate into the lerp entity, and
//rebase the phase so a rate change mid-sequence is continuous.
//
//Its own helper for the same reason CL_UpdateBoneControls is one: the third
//caller of CL_UpdateNetFrameLerpState is the player path, which has no
//entity_state_t to read this from.
//
//MUST be called AFTER CL_UpdateNetFrameLerpState.  If the sequence changed this
//frame that function has already rebased the phase to the start, and rebasing
//again here would be harmless but pointless; if it did NOT change, the phase
//still refers to the old rate and has to be carried forward at that rate before
//the new one takes over.  Doing it the other way round would apply the new rate
//retroactively to time that was played at the old one.
static void CL_UpdateAnimRate(lerpents_t *le, const entity_state_t *snew)
{
	float rate = snew->animrate * (1.0/ES_ANIMRATE_SCALE) + ES_ANIMRATE_BIAS;
	int fst;

	if (rate == le->animrate)
		return;		//steady state, and that is nearly always

	for (fst = 0; fst < FS_COUNT; fst++)
	{
		//Where the old rate had got to by now becomes the new rate's origin.
		//Note this is the raw phase and deliberately does NOT include the
		//duration offset a negative rate gets in CL_LerpNetFrameState, so a
		//rate change that keeps its sign stays exactly continuous.  A change
		//that FLIPS sign mid-sequence would pop; Half-Life always sets the
		//sequence and the direction together (tentacle.cpp), so that case does
		//not arise in practice.
		le->animphase[fst] += (cl.servertime - le->animphasetime[fst]) * le->animrate;
		le->animphasetime[fst] = cl.servertime;
	}
	le->animrate = rate;

	//Throttled and developer-gated, because "the server set it" and "the client
	//received it" are different claims and only this one can be checked from a
	//headless client.  Rate 1 is the steady state and is not worth a line; a
	//NEGATIVE rate is the interesting event, so it says so explicitly.
	if (cl_debug_animrate.ival && rate != 1)
	{
		static float animratetimer;
		Con_ThrottlePrintf(&animratetimer, 0, "[animrate] ent %i: %s %g\n",
			snew->number, (rate < 0)?"REVERSE":"rate", rate);
	}
}

//nettest: the loaded model for an entity state, or NULL if there is not one yet.
//Only used to ask a sequence's duration; a miss simply falls back to the old
//replay-from-the-top behaviour rather than failing.
static model_t *CL_LerpModelFor(const entity_state_t *s)
{
	model_t *m;
	if (!s || s->modelindex <= 0 || s->modelindex >= countof(cl.model_precache))
		return NULL;
	m = cl.model_precache[s->modelindex];
	if (!m || m->loadstate != MLS_LOADED)
		return NULL;
	return m;
}

//nettest: `model` is consulted ONLY on the force path, to answer "how long is the
//sequence this entity is arriving mid-way through".  Callers that have no model to
//hand (the player path) pass NULL and get the old behaviour exactly.
static void CL_UpdateNetFrameLerpState(qboolean force, int curframe, int curbaseframe, int curbasebone, lerpents_t *le, float lerpend, model_t *model)
{
	int fst, frame;
	if (curbasebone != le->basebone)
	{
		//FIXME: we should be able to treat 0 and 255 specially by ignoring the change and locking the respective value to the other's value.
		if (!curbasebone)
			curbaseframe = curframe;
		else if (curbasebone == 255)
			curframe = curbaseframe;
		le->basebone = curbasebone;
	}
	for (fst = 0; fst < FS_COUNT; fst++)
	{
		frame = (fst==FST_BASE)?curbaseframe:curframe;
		if (force || frame != le->newframe[fst])
		{
			if (lerpend)
				le->framelerpdeltatime[fst] = bound(0, lerpend - cl.servertime, cl_lerp_maxinterval.value);	//clamp to 10 tics per second
			else
				le->framelerpdeltatime[fst] = bound(0, cl.servertime - le->newframestarttime[fst], cl_lerp_maxinterval.value);	//clamp to 10 tics per second

			if (!force)
			{
				le->oldframe[fst] = le->newframe[fst];
				le->oldframestarttime[fst] = le->newframestarttime[fst];
			}
			else
			{
				le->oldframe[fst] = frame;
				le->oldframestarttime[fst] = cl.servertime;
			}
			le->newframe[fst] = frame;
			le->newframestarttime[fst] = cl.servertime;

			//nettest Patch 155: a new sequence starts at its own beginning, so
			//the playback clock rebases to zero here.  For a NEGATIVE rate zero
			//means the end - CL_LerpNetFrameState adds the sequence duration,
			//because that is the only place with the model to ask.
			le->animphase[fst] = 0;
			le->animphasetime[fst] = cl.servertime;

			//nettest: AN ENTITY ARRIVING MID-SEQUENCE DOES NOT REPLAY IT.
			//
			//This is Spike's own commented-out block, restored - his note read
			//"if its new, we need to tweak the age of the animation. looping anims
			//won't appear any different, while non-looping ones will clamp to the
			//last pose of the animation when its new."  It could not be enabled as
			//written because it asked `le->model`, and lerpents_t has no such
			//field; the model is now passed in from the callers, which have the
			//entity state and therefore the modelindex.
			//
			//The symptom without it is the reported one: walk out of a room and
			//back, and every corpse in it DIES AGAIN.  A dead monster holds the
			//last frame of a non-looping death sequence, and the whole of that
			//pose is a function of `cl.servertime - newframestarttime`.  When the
			//entity drops out of the PVS and comes back, `isnew` is set, that
			//timestamp is stamped to NOW, and the death plays from the top.  The
			//server is not involved and cannot be: the animation clock for a
			//networked entity is entirely client-side.
			//
			//Back-dating by one sequence duration puts a non-looping animation
			//straight at its clamped final pose, and leaves a looping one on
			//exactly the phase it would have had anyway - a whole period earlier
			//is the same place in the cycle.  So idle and walk cycles are
			//bit-identical and only the once-through animations change, which is
			//precisely the set that was wrong.
			if (force && model)
			{
				float dur = Mod_GetFrameDuration(model, 0, frame);
				if (dur > 0)
				{
					le->oldframestarttime[fst] -= dur;
					le->newframestarttime[fst] -= dur;
					//...and the same for the rate-scaled clock, which is a
					//separate accumulator (see CL_UpdateAnimRate).
					le->animphase[fst] = dur;
				}
			}
		}
	}
}

void CL_ClearLerpEntsParticleState(void)
{
	int i;
	for (i = 0; i < cl.maxlerpents; i++)
	{
		pe->DelinkTrailstate(&(cl.lerpents[i].trailstate));
		pe->DelinkTrailstate(&(cl.lerpents[i].emitstate));
	}
}

void CL_LinkStaticEntities(void *pvs, int *areas)
{
	int i;
	entity_t *ent;
	model_t		*clmodel;
	static_entity_t *stat;
	extern cvar_t r_drawflame, gl_part_flame;
	vec3_t mins, maxs;

	if (r_drawflame.ival < 0 || r_drawentities.ival == 0)
		return;

	/*
	  FTESurf build 17 dropped every static entity here while r_voidvis was
	  showing the void, on the reasoning that 653 per-instance-lit static props
	  are what the void costs you where the batched world is affordable.

	  BUILD 19 REMOVED IT.  Measured from outside surf_666 and aimed at it, the
	  entity census reads zero at every r_voidvis setting including the one where
	  no gate runs at all -- on a VBSP map the props are emitted by the world
	  model's own prepare-frame and its PVS and radius culls have already
	  rejected them, and this function never sees them in the first place.  So it
	  was dropping nothing while looking like the reason the feature worked.  See
	  the r_voidvis essay in renderer.c for the numbers.
	*/

	if (!cl.worldmodel)
		return;

	for (i = 0; i < cl.num_statics; i++)
	{
		if (cl_numvisedicts == cl_maxvisedicts)
		{
			cl_expandvisents=true;
			break;
		}
		stat = &cl_static_entities[i];

		clmodel = stat->ent.model;
		if ((r_refdef.flags & RDF_WORLDONLY) && clmodel && clmodel->type != mod_brush)
			continue;

		if (!clmodel)
		{
			if (stat->mdlidx < 0)
			{
				if (stat->mdlidx > -MAX_CSMODELS)
					clmodel = cl.model_csqcprecache[-stat->mdlidx];
			}
			else
			{
				if (stat->mdlidx < MAX_PRECACHE_MODELS)
					clmodel = cl.model_precache[stat->mdlidx];
			}
			if (!clmodel || clmodel->loadstate != MLS_LOADED)	//nettest: was ==MLS_LOADING — a static entity with a FAILED/dummy model (e.g. a Source model that didn't load) passed this guard and crashed in the bounds/PVS/axis setup below. Skip anything not fully loaded (matches every other model-use site).
				continue;
			if (!cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED)
				continue;

			if ((r_refdef.flags & RDF_WORLDONLY) && clmodel->type != mod_brush)
				continue;
			stat->ent.model = clmodel;

			//figure out the correct axis for the model
			if (clmodel && clmodel->type == mod_alias && !(clmodel->engineflags & MDLF_SOURCEPITCH) && (cls.protocol == CP_QUAKEWORLD || cls.protocol == CP_NETQUAKE))
			{	//q2 is fixed, but q1 pitches the wrong way, and hexen2 rolls the wrong way too.
				AngleVectorsMesh(stat->state.angles, stat->ent.axis[0], stat->ent.axis[1], stat->ent.axis[2]);
			}
			else
				AngleVectors(stat->state.angles, stat->ent.axis[0], stat->ent.axis[1], stat->ent.axis[2]);
			VectorInverse(stat->ent.axis[1]);


			if (clmodel)
			{
				//FIXME: wait for model to load so we know the correct size?
				/*FIXME: compensate for angle*/
				VectorAdd(stat->state.origin, clmodel->mins, mins);
				VectorAdd(stat->state.origin, clmodel->maxs, maxs);
			}
			else
			{
				VectorCopy(stat->state.origin, mins);
				VectorCopy(stat->state.origin, maxs);
			}
			cl.worldmodel->funcs.FindTouchedLeafs(cl.worldmodel, &stat->ent.pvscache, mins, maxs);
		}
		else if (clmodel->loadstate != MLS_LOADED)
		{
			if (clmodel->loadstate == MLS_NOTLOADED && !(r_refdef.flags & RDF_WORLDONLY)) //flushed?
				Mod_LoadModel(clmodel, MLV_WARN);		//load it, but don't otherwise care for now.
			continue;
		}

		/*pvs test*/
		if (pvs && !cl.worldmodel->funcs.EdictInFatPVS(cl.worldmodel, &stat->ent.pvscache, pvs, areas))
			continue;


		// P1345: keep structural statics, not their emitters.
		if (!(r_refdef.flags & RDF_WORLDONLY))
		{
			if (stat->state.u.q1.emiteffectnum)
				P_EmitEffect (stat->ent.origin, stat->ent.axis, MDLF_EMITFORWARDS, CL_TranslateParticleFromServer(stat->state.u.q1.emiteffectnum), &(stat->emit));
			else if (clmodel)
			{
				if (clmodel->particleeffect >= 0 && gl_part_flame.ival)
					P_EmitEffect(stat->ent.origin, stat->ent.axis, clmodel->engineflags, clmodel->particleeffect, &stat->emit);
				if ((!r_drawflame.ival) && (clmodel->engineflags & MDLF_FLAME))
					continue;
			}
		}

		//prepare to draw it
		if (!clmodel || clmodel->loadstate != MLS_LOADED)
			continue;

		ent = &cl_visedicts[cl_numvisedicts++];
		*ent = stat->ent;
		ent->framestate.g[FS_REG].frametime[0] = cl.time;
		ent->framestate.g[FS_REG].frametime[1] = cl.time;

//  FIXME: no effects on static ents
//		CLQ1_AddPowerupShell(ent, false, stat->effects);
	}
}

//returns cos(angle)
static float CompareAngles (const vec3_t angles1, const vec3_t angles2)
{
	float		angle;
	vec3_t dir1, dir2;

	angle = angles1[YAW] * (M_PI*2 / 360);
	dir1[1] = sin(angle);
	dir1[0] = cos(angle);
	if (angles1[PITCH])
	{
		angle = angles1[PITCH] * (M_PI*2 / 360);
		dir1[2] = -sin(angle);
		angle = cos(angle);
		dir1[0] *= angle;
		dir1[1] *= angle;
	}
	else
		dir1[2] = 0;

	angle = angles2[YAW] * (M_PI*2 / 360);
	dir2[1] = sin(angle);
	dir2[0] = cos(angle);
	if (angles2[PITCH])
	{
		angle = angles2[PITCH] * (M_PI*2 / 360);
		dir2[2] = -sin(angle);
		angle = cos(angle);
		dir2[0] *= angle;
		dir2[1] *= angle;
	}
	else
		dir2[2] = 0;

	return DotProduct(dir1,dir2);
}

/*
===============
CL_LinkPacketEntities

===============
*/
void R_FlameTrail(vec3_t start, vec3_t end, float seperation);

/*
Interpolates the two packets by the given time, writes its results into the lerpentities array.
*/
static void CL_TransitionPacketEntities(int newsequence, packet_entities_t *newpack, packet_entities_t *oldpack, float frac, float servertime)
{
	lerpents_t		*le;
	entity_state_t		*snew, *sold;
	int					i;
	int					oldpnum, newpnum;
	float				*snew__origin;
	float				*sold__origin;
	float				cos_theta;
	int oldsequence;
	extern cvar_t r_nolerp;

	qboolean			isnew;

	vec3_t move;

	float a1, a2;
	float maxdist = cl_lerp_maxdistance.value*cl_lerp_maxdistance.value;

	/*
		seeing as how dropped packets cannot be filled in due to the reliable networking stuff,
		We can simply detect changes and lerp towards them
	*/

	//we have two index-sorted lists of entities
	//we figure out which ones are new,
	//we don't care about old, as our caller will use the lerpents array we fill, and the entity numbers from the 'new' packet.

	oldsequence = cl.lerpentssequence;
	if (!oldsequence)
		oldsequence = -1;	//something invalid, so everything is new
	cl.lerpentssequence = newsequence;

	cl.packfrac = frac;
	cl.currentpacktime = servertime;
	cl.currentpackentities = newpack;
	cl.previouspackentities = oldpack;

	oldpnum=0;
	for (newpnum=0 ; newpnum<newpack->num_entities ; newpnum++)
	{
		snew = &newpack->entities[newpnum];

		sold = NULL;
		for ( ; oldpnum<oldpack->num_entities ; )
		{
			sold = &oldpack->entities[oldpnum];
			if (sold->number >= snew->number)
			{
				if (sold->number > snew->number)
					sold = NULL;	//woo, it's a new entity.
				else
					oldpnum++;
				break;
			}
			oldpnum++;

#ifdef RAGDOLL
			//note: not entirely reliable
			le = &cl.lerpents[sold->number];
			if (sold->number < cl.maxlerpents && le->skeletalobject)
				rag_removedeltaent(le);
#endif
		}

		if (snew->number >= cl.maxlerpents)
		{
			int newmaxle = snew->number+16;
			cl.lerpents = BZ_Realloc(cl.lerpents, newmaxle*sizeof(lerpents_t));
			memset(cl.lerpents + cl.maxlerpents, 0, sizeof(lerpents_t)*(newmaxle - cl.maxlerpents));
			cl.maxlerpents = newmaxle;
		}

		if (!sold)
		{
			isnew = true;
			sold = snew;	//don't crash if anything tries poking sold
		}
		else
			isnew = false;

		le = &cl.lerpents[snew->number];
		if (le->sequence != oldsequence)
			isnew = true;
		le->sequence = newsequence;
		le->entstate = snew;

		if (snew->u.q1.pmovetype)
		{
			if (!cl.do_lerp_players)
			{
				entity_state_t *from;
				float age;
				packet_entities_t *latest;
				if (isnew)
				{
					/*keep trails correct*/
					le->isnew = true;
					VectorCopy(le->origin, le->lastorigin);
				}
				CL_UpdateNetFrameLerpState(sold == snew, snew->frame, snew->baseframe, snew->basebone, le, snew->lerpend, CL_LerpModelFor(snew));
				CL_UpdateBoneControls(le, snew);
				CL_UpdateAnimRate(le, snew);	//nettest Patch 155 - after the frame state, see the note on it


				from = sold;	//eww
				age = servertime - oldpack->servertime;
				latest = &cl.inframes[cl.validsequence & UPDATE_MASK].packet_entities;
				for (i = 0; i < latest->num_entities; i++)
				{
					if (latest->entities[i].number == snew->number)
					{
						from = &latest->entities[i];
						//use realtime instead.
						//also, use the sent timings instead of received as those are assumed to be more reliable
						age = (realtime - cl.outframes[cl.ackedmovesequence & UPDATE_MASK].senttime) - cls.latency*cl_predict_players_latency.value + cl_predict_players_nudge.value;
						break;
					}
				}
				if (age > 1)
					age = 1;

				if (cl_predict_players.ival && pmove.numphysent)
				{
					CL_PredictEntityMovement(from, age);
					VectorCopy(from->u.q1.predorg, le->origin);
				}
				else
					VectorCopy(from->origin, le->origin);
				VectorCopy(from->angles, le->angles);
				continue;
			}

			//FIXME: find a packet where this entity changed.

			snew__origin = snew->u.q1.predorg;
			sold__origin = sold->u.q1.predorg;
			cos_theta = 1;	//don't cut off lerping when the player spins too fast.
		}
		else
		{
			snew__origin = snew->origin;
			sold__origin = sold->origin;
			cos_theta = CompareAngles(sold->angles, snew->angles);
		}

		VectorSubtract(snew__origin, sold__origin, move);
		if (DotProduct(move, move) > maxdist || cos_theta < 0.707 || snew->modelindex != sold->modelindex || ((sold->effects ^ snew->effects) & EF_TELEPORT_BIT))
		{
			isnew = true;	//disable lerping (and indirectly trails)
//			VectorClear(move);
		}

		VectorCopy(le->origin, le->lastorigin);
		if (isnew)
		{
#ifdef RAGDOLL	//make sure nothing gets stale
			if (le->skeletalobject)
				rag_removedeltaent(le);
#endif

			le->newsequence = snew->sequence;

			//new this frame (or we noticed something changed significantly)
			VectorCopy(snew__origin, le->origin);
			VectorCopy(snew->angles, le->angles);

			VectorCopy(snew__origin, le->oldorigin);
			VectorCopy(snew->angles, le->oldangle);
			VectorCopy(snew__origin, le->neworigin);
			VectorCopy(snew->angles, le->newangle);

			if (snew->lerpend)
				le->orglerpdeltatime = bound(0.001, snew->lerpend - newpack->servertime, cl_lerp_maxinterval.value);
			else
				le->orglerpdeltatime = newpack->servertime - oldpack->servertime;
			le->orglerpstarttime = oldpack->servertime;

			le->isnew = true;
			VectorCopy(le->origin, le->lastorigin);
		}
		else
		{
			if ((sold->effects ^ snew->effects) & EF_RESTARTANIM_BIT)
				isnew = true;

			if (snew->dpflags & RENDER_STEP)
			{
				float lfrac;
				//ignore the old packet entirely, except for maybe its time.
				if (!VectorEquals(le->neworigin, snew__origin) || !VectorEquals(le->newangle, snew->angles))
				{
					le->newsequence = snew->sequence;
					le->orglerpdeltatime = bound(0, oldpack->servertime - le->orglerpstarttime, cl_lerp_maxinterval.value);	//clamp to 10 tics per second
					le->orglerpstarttime = oldpack->servertime;

					VectorCopy(le->neworigin, le->oldorigin);
					VectorCopy(le->newangle, le->oldangle);
 
					VectorCopy(snew__origin, le->neworigin);
					VectorCopy(snew->angles, le->newangle);
				}

				if (snew->lerpend)
					le->orglerpdeltatime = bound(0.001, snew->lerpend - le->orglerpstarttime, cl_lerp_maxinterval.value);
				lfrac = (servertime - le->orglerpstarttime) / le->orglerpdeltatime;
				lfrac = bound(0, lfrac, 1);
				if (r_nolerp.ival)
				{
					lfrac = 1;
					isnew = true;
				}
				for (i = 0; i < 3; i++)
				{
					le->origin[i] = le->oldorigin[i] + lfrac*(le->neworigin[i] - le->oldorigin[i]);

					a1 = le->oldangle[i];
					a2 = le->newangle[i];
					if (a1 - a2 > 180)
						a1 -= 360;
					if (a1 - a2 < -180)
						a1 += 360;
					le->angles[i] = a1 + lfrac * (a2 - a1);
				}
			}
			else
			{
				float lfrac;

				if (le->newsequence != snew->sequence)
				{
					le->newsequence = snew->sequence;
					VectorCopy(le->neworigin, le->oldorigin);
					VectorCopy(le->newangle, le->oldangle);
					VectorCopy(snew__origin, le->neworigin);
					VectorCopy(snew->angles, le->newangle);

					//fixme: should be oldservertime
					le->orglerpdeltatime = bound(0.001, servertime-le->orglerpstarttime, cl_lerp_maxinterval.value);
					le->orglerpstarttime = servertime;
				}

				if (snew->lerpend)
					le->orglerpdeltatime = bound(0.001, snew->lerpend - le->orglerpstarttime, cl_lerp_maxinterval.value);
				lfrac = (servertime - le->orglerpstarttime) / le->orglerpdeltatime;
				lfrac = bound(0, lfrac, 1);

				//lerp based purely on the packet times,
				for (i = 0; i < 3; i++)
				{
					le->origin[i] = le->oldorigin[i] + lfrac*(le->neworigin[i] - le->oldorigin[i]);

					a1 = le->oldangle[i];
					a2 = le->newangle[i];
					if (a1 - a2 > 180)
						a1 -= 360;
					if (a1 - a2 < -180)
						a1 += 360;
					le->angles[i] = a1 + lfrac * (a2 - a1);
				}
			}
		}

#ifdef RAGDOLL //this preprocessor is misnamed, but oh well
		if (snew->bonecount)
		{
			void *newbones = GetBoneSpace(newpack, snew->boneoffset);
			if (sold && snew->bonecount == sold->bonecount)
				rag_lerpdeltaent(le, snew->bonecount, newbones, r_nolerp.ival?1:frac, GetBoneSpace(oldpack, sold->boneoffset));
			else
				rag_lerpdeltaent(le, snew->bonecount, newbones, 1, newbones);
		}
#endif

		CL_UpdateNetFrameLerpState(isnew, snew->frame, snew->baseframe, snew->basebone, le, snew->lerpend, CL_LerpModelFor(snew));
		CL_UpdateBoneControls(le, snew);
		CL_UpdateAnimRate(le, snew);	//nettest Patch 155 - after the frame state, see the note on it
	}
}

static qboolean CL_ChooseInterpolationFrames(int *newf, int *oldf, float servertime)
{
	int i;
	float newtime = 0;
	*oldf = -1;
	*newf = -1;

	//choose the two packets.
	//we should be picking the packet just after the server time, and the one just before
	for (i = cls.netchan.incoming_sequence; i >= cls.netchan.incoming_sequence-UPDATE_MASK; i--)
	{
		if (cl.inframes[i&UPDATE_MASK].frameid != i || cl.inframes[i&UPDATE_MASK].invalid)
			continue;	//packetloss/choke, it's really only a problem for the oldframe, but...

		if (cl.inframes[i&UPDATE_MASK].packet_entities.servertime >= servertime)
		{
			if (cl.inframes[i&UPDATE_MASK].packet_entities.servertime)
			{
				if (!newtime || newtime != cl.inframes[i&UPDATE_MASK].packet_entities.servertime)	//if it's a duplicate, pick the latest (so just-shot rockets are still present)
				{
					newtime = cl.inframes[i&UPDATE_MASK].packet_entities.servertime;
					*newf = i;
				}
			}
		}
		else if (newtime)
		{
			if (cl.inframes[i&UPDATE_MASK].packet_entities.servertime != newtime)
			{	//it does actually lerp, and isn't an identical frame.
				*oldf = i;
				break;
			}
		}
	}

	if (*newf == -1)
	{
		/*
		This can happen if the client's predicted time is greater than the most recently received packet.
		This should of course not happen...
		*/
//		Con_DPrintf("Warning: No lerp-to frame packet\n");

		/*just grab the most recent frame that is valid*/
		for (i = cls.netchan.incoming_sequence; i >= cls.netchan.incoming_sequence-UPDATE_MASK; i--)
		{
			if (cl.inframes[i&UPDATE_MASK].frameid != i || cl.inframes[i&UPDATE_MASK].invalid)
				continue;	//packetloss/choke, it's really only a problem for the oldframe, but...
			*oldf = *newf = i;
			return true;
		}
		return false;
	}
	else if (*oldf == -1)	//can happen at map start, and really laggy games, but really shouldn't in a normal game
	{
		*oldf = *newf;
	}
	return true;
}

qboolean CL_MayLerp(void)
{
	//force lerping when playing low-framerate demos.
	if (cls.demoplayback == DPB_MVD)
		return true;
#ifdef NQPROT
	if (cls.demoplayback == DPB_NETQUAKE)
		return true;

	if (cls.protocol == CP_NETQUAKE)	//this includes DP protocols.
		return !cl_nolerp_netquake.ival;
#endif
	if (cl_nolerp.ival == 2 && !cls.deathmatch)
		return true;
	return !cl_nolerp.ival;
}

/*fills in cl.lerpents and cl.currentpackentities*/
void CL_TransitionEntities (void)
{
	packet_entities_t	*packnew, *packold;
	int newf, newff, oldf, i;
	qboolean nolerp;
	float servertime, frac;

	if (cls.protocol == CP_QUAKEWORLD && cls.demoplayback == DPB_MVD)
	{
		nolerp = false;
	}
	else
	{
		nolerp = !CL_MayLerp() && cls.demoplayback != DPB_MVD;
	}

	if (cl.demonudge < 0)
	{	//demo playback allows nudging to earlier frames, generally only when paused though...
		servertime = cl.inframes[(cls.netchan.incoming_sequence+cl.demonudge)&UPDATE_MASK].packet_entities.servertime;
		nolerp = true;
	}
	else if (nolerp)
	{
		//force our emulated time to as late as we can, if we're not using interpolation, which has the effect of disabling all interpolation
		servertime = cl.inframes[cls.netchan.incoming_sequence&UPDATE_MASK].packet_entities.servertime;
	}
	else
	{
		//otherwise go for the latest frame we can.
		servertime = cl.servertime;
	}

//	servertime -= 0.1;

	/*make sure we have some info for it, on failure keep the info from the last frame (its possible that the frame data can be changed by a network packet, but mneh, but chances are if there's no info then there are NO packets at all)*/
	if (!CL_ChooseInterpolationFrames(&newf, &oldf, servertime))
		return;

	newff = newf;
	newf&=UPDATE_MASK;
	oldf&=UPDATE_MASK;
	/*transition the ents and stuff*/
	packnew = &cl.inframes[newf].packet_entities;
	packold = &cl.inframes[oldf].packet_entities;
	if (packnew->servertime == packold->servertime)
		frac = 1; //lerp totally into the new (avoid any division-by-0 issues here)
	else
		frac = (servertime-packold->servertime)/(packnew->servertime-packold->servertime);

//	if (!cl.paused)
//		Con_DPrintf("%f %s%f^7 %f (%f) (%i) %f %s%f^7 %f\n", packold->servertime, (servertime<packold->servertime||packnew->servertime<servertime)?"^1":"",servertime, packnew->servertime, frac, newff, cl.oldgametime, (servertime<cl.oldgametime||cl.gametime<servertime)?"^3":"", servertime, cl.gametime);

	CL_TransitionPacketEntities(newff, packnew, packold, frac, servertime);

	for (i = 0; i < cl.splitclients; i++)
	{
		VectorInterpolate(packold->punchangle[i], frac, packnew->punchangle[i], cl.playerview[i].punchangle_sv);
		VectorInterpolate(packold->punchorigin[i], frac, packnew->punchorigin[i], cl.playerview[i].punchorigin);
	}


	/*and transition players too*/
	{
		float frac, a1, a2;
		int i, p;
		vec3_t move;
		lerpents_t *le;
		player_state_t *pnew, *pold;
		if (!cl.do_lerp_players)
		{
			newf = newff = oldf = cl.parsecount;
			newf&=UPDATE_MASK;
			oldf&=UPDATE_MASK;
		}
		if (packnew->servertime == packold->servertime)
			frac = 1; //lerp totally into the new
		else
			frac = (servertime-packold->servertime)/(packnew->servertime-packold->servertime);
		pnew = &cl.inframes[newf].playerstate[0];
		pold = &cl.inframes[oldf].playerstate[0];
		for (p = 0; p < cl.allocated_client_slots; p++, pnew++, pold++)
		{
			if (pnew->messagenum != newff)
			{
				continue;
			}
		
			le = &cl.lerpplayers[p];
			VectorSubtract(pnew->predorigin, pold->predorigin, move);

			if (DotProduct(move, move) > 120*120)
				frac = 1;

			//lerp based purely on the packet times,
			for (i = 0; i < 3; i++)
			{
				le->origin[i] = pold->predorigin[i] + frac*(move[i]);

				a1 = SHORT2ANGLE(pold->command.angles[i]);
				a2 = SHORT2ANGLE(pnew->command.angles[i]);
				if (a1 - a2 > 180)
					a1 -= 360;
				if (a1 - a2 < -180)
					a1 += 360;
				le->angles[i] = a1 + frac * (a2 - a1);
			}
			le->orglerpdeltatime = 0.1;
			le->orglerpstarttime = packold->servertime;
		}
	}
}

/*FTESurf Patch 1911: the leaves a packet entity touches, kept by entity number while its box and the world stay the same.
  CL_LinkPacketEntities found them again for every entity every frame (VBSP_FindTouchedLeafs: ~3% of a bhop_canals frame),
  though nearly all of them -- doors at rest, triggers' brushes, props -- do not move; the walk depends on nothing else.
  cl_entleafmemo 0 = walk every frame.*/
cvar_t cl_entleafmemo = CVARD("cl_entleafmemo", "1", "Speeds up drawing by remembering where still objects are. 0 off, 1 on.");
typedef struct
{
	vec3_t mins, maxs;
	pvscache_t pc;
	qboolean valid;
} entleafmemo_t;
static struct
{
	entleafmemo_t *memo;
	unsigned int num;
	model_t *world;
	const void *surfs;
} cl_entleafs[2];	//0: network entities by number; 1: CSQC entities by edict number (pr_csqc.c)
void CL_FindEntLeafsMemo(int table, unsigned int num, pvscache_t *pc, const vec3_t mins, const vec3_t maxs)
{
	entleafmemo_t *m;
	if (!cl_entleafmemo.ival || num >= 65536 || (unsigned int)table >= countof(cl_entleafs))
	{
		R_FindEntLeafs(cl.worldmodel, pc, mins, maxs);
		return;
	}
	if (cl_entleafs[table].world != cl.worldmodel || cl_entleafs[table].surfs != cl.worldmodel->surfaces)
	{	//another world (or the same one loaded again): nothing kept stands
		if (cl_entleafs[table].memo)
			memset(cl_entleafs[table].memo, 0, sizeof(entleafmemo_t) * cl_entleafs[table].num);
		cl_entleafs[table].world = cl.worldmodel;
		cl_entleafs[table].surfs = cl.worldmodel->surfaces;
	}
	if (num >= cl_entleafs[table].num)
	{
		unsigned int o = cl_entleafs[table].num, n = max(num + 1, o * 2);
		cl_entleafs[table].memo = BZ_Realloc(cl_entleafs[table].memo, sizeof(entleafmemo_t) * n);
		memset(cl_entleafs[table].memo + o, 0, sizeof(entleafmemo_t) * (n - o));
		cl_entleafs[table].num = n;
	}
	m = &cl_entleafs[table].memo[num];
	if (m->valid && VectorCompare(m->mins, mins) && VectorCompare(m->maxs, maxs))
	{
		*pc = m->pc;
		return;
	}
	R_FindEntLeafs(cl.worldmodel, pc, mins, maxs);
	m->pc = *pc;
	VectorCopy(mins, m->mins);
	VectorCopy(maxs, m->maxs);
	m->valid = true;
}

void CL_LinkPacketEntities (void)
{
	extern cvar_t gl_part_flame;
	entity_t			*ent;
	packet_entities_t	*pack;
	entity_state_t		*state;
	lerpents_t		*le;
	model_t				*model, *model2;
	vec3_t				old_origin;
	float				autorotate;
	int					i;
	int					newpnum;
	//, spnum;
	dlight_t			*dl;
	vec3_t				angles;
	static int flickertime;
	static int flicker;
	int trailef, trailidx;
	int modelflags;
	struct itemtimer_s	*timer, **timerlink;
	float timestep = cl.time-cl.lastlinktime;
	extern cvar_t r_ignoreentpvs;
	extern qboolean R_EntPVSSource(void);
	vec3_t absmin, absmax;
	cl.lastlinktime = cl.time;
	timestep = bound(0, timestep, 0.1);

	pack = cl.currentpackentities;
	if (!pack)
		return;

	i = cl.currentpacktime*20;
	if (flickertime != i)
	{
		flickertime = i;
		flicker = rand();
	}

	autorotate = anglemod(100*cl.currentpacktime);

#ifdef CSQC_DAT
	CSQC_DeltaStart(cl.currentpacktime);
#endif


	for (timerlink = &cl.itemtimers; (timer=*timerlink); )
	{
		if (cl.time > timer->end)
		{
			*timerlink = timer->next;
			Z_Free(timer);
		}
		else
		{
			timerlink = &(*timerlink)->next;
/*			if (timer->entnum>0)
			{
				if (timer->entnum < cl.maxlerpents)
				{
					le = &cl.lerpents[timer->entnum];
					if (le->sequence == cl.lerpentssequence)
						VectorCopy(le->origin, timer->origin);
				}
			}*/
			if (!(r_refdef.flags & RDF_WORLDONLY))
				R_AddItemTimer(timer->origin, cl.time*90 + timer->origin[0] + timer->origin[1] + timer->origin[2], timer->radius, (cl.time - timer->start) / timer->duration, timer->rgb);
		}
	}

	for (newpnum=0 ; newpnum<pack->num_entities ; newpnum++)
	{
		state = &pack->entities[newpnum];

#ifdef CSQC_DAT
		if (CSQC_DeltaUpdate(state))
			continue;
#endif
		//P1345: retain actual brush geometry, reject decorative models before effects/lighting.
		if (r_refdef.flags & RDF_WORLDONLY)
		{
			if (state->modelindex <= 0 || state->modelindex >= countof(cl.model_precache))
				continue;
			model = cl.model_precache[state->modelindex];
			if (!model || model->loadstate != MLS_LOADED || model->type != mod_brush)
				continue;
		}

		if (cl_numvisedicts == cl_maxvisedicts)
			break;

		if (state->number >= cl.maxlerpents)
			continue;

		le = &cl.lerpents[state->number];

		ent = &cl_visedicts[cl_numvisedicts];

		ent->rtype = RT_MODEL;
		ent->playerindex = -1;
		ent->customskin = 0;
		ent->topcolour = TOP_DEFAULT;
		ent->bottomcolour = BOTTOM_DEFAULT;
#ifdef HEXEN2
		ent->h2playerclass = 0;
#endif
		ent->light_known = 0;
		ent->forcedshader = NULL;
		ent->shaderTime = 0;

		memset(&ent->framestate, 0, sizeof(ent->framestate));

		VectorCopy(le->origin, ent->origin);

		//bots or powerup glows. items always glow, bots can be disabled
		if (!(r_refdef.flags & RDF_WORLDONLY) && (state->modelindex != cl_playerindex || r_powerupglow.ival))
		if (state->effects & (EF_GREEN | EF_BLUE | EF_RED | EF_BRIGHTLIGHT | EF_DIMLIGHT))
		{
			vec3_t colour;
			float radius;
			colour[0] = 0;
			colour[1] = 0;
			colour[2] = 0;
			radius = 0;

			if (state->effects & EF_BRIGHTLIGHT)
			{
				radius = max(radius,r_brightlight_colour.vec4[3]);
				if (!(state->effects & (EF_RED|EF_GREEN|EF_BLUE)))
					VectorAdd(colour, r_brightlight_colour.vec4, colour);
			}
			if (state->effects & EF_DIMLIGHT)
			{
				radius = max(radius,r_dimlight_colour.vec4[3]);
				if (!(state->effects & (EF_RED|EF_GREEN|EF_BLUE)))
					VectorAdd(colour, r_dimlight_colour.vec4, colour);
			}
			if (state->effects & EF_BLUE)
			{
				radius = max(radius,r_bluelight_colour.vec4[3]);
				VectorAdd(colour, r_bluelight_colour.vec4, colour);
			}
			if (state->effects & EF_RED)
			{
				radius = max(radius,r_redlight_colour.vec4[3]);
				VectorAdd(colour, r_redlight_colour.vec4, colour);
			}
			if (state->effects & EF_GREEN)
			{
				radius = max(radius,r_greenlight_colour.vec4[3]);
				VectorAdd(colour, r_greenlight_colour.vec4, colour);
			}

			if (radius)
			{
				radius += r_lightflicker.value?((flicker + state->number)&31):0;
				dl = CL_NewDlight(state->number, ent->origin, radius, 0.1, colour[0], colour[1], colour[2]);

				if (state->effects & EF_BRIGHTLIGHT)
				{	//urgh. apparently correct for vanilla quake. puts the bright effect about where the firing point is. broken for hexen2, yet still consistent with the hexen2 engine...
					dl->origin[2] += 16;
				}
			}
		}
		if (!(r_refdef.flags & RDF_WORLDONLY) && (state->lightpflags & (PFLAGS_FULLDYNAMIC|PFLAGS_CORONA)) && ((state->lightpflags&PFLAGS_FULLDYNAMIC)||state->light[3]))
		{
			vec3_t colour;
			if (!state->light[0] && !state->light[1] && !state->light[2])
			{
				colour[0] = colour[1] = colour[2] = 1;
			}
			else
			{
				colour[0] = state->light[0]/1024.0f;
				colour[1] = state->light[1]/1024.0f;
				colour[2] = state->light[2]/1024.0f;
			}
			dl = CL_NewDlight(state->number, ent->origin, state->light[3]?state->light[3]:350, 0.1, colour[0], colour[1], colour[2]);
			if (!(state->lightpflags & PFLAGS_FULLDYNAMIC))	//corona-only lights shouldn't do much else.
			{
				dl->flags &= ~(LFLAG_LIGHTMAP|LFLAG_FLASHBLEND);
#ifdef RTLIGHTS
				/*make sure there's no rtlight*/
				memset(dl->lightcolourscales, 0, sizeof(dl->lightcolourscales));
#endif
			}
			dl->corona = (state->lightpflags & PFLAGS_CORONA)?1:0;
			dl->coronascale = 0.25;
			dl->style = state->lightstyle;
			dl->flags &= ~LFLAG_FLASHBLEND;
			dl->flags |= (state->lightpflags & PFLAGS_NOSHADOW)?LFLAG_NOSHADOWS:0;
#ifdef RTLIGHTS
			if (state->skinnum)
			{
				VectorCopy(le->angles, angles);
				//if (model && model->type == mod_alias)
					AngleVectorsMesh(angles, dl->axis[0], dl->axis[1], dl->axis[2]);	//pflags matches alias models.
				//else
				//	AngleVectors(angles, dl->axis[0], dl->axis[1], dl->axis[2]);
				VectorInverse(dl->axis[1]);
				R_LoadNumberedLightTexture(dl, state->skinnum);
			}
#endif
		}

		if (!(r_refdef.flags & RDF_WORLDONLY) && r_torch.ival && state->number <= cl.allocated_client_slots)
		{
			dlight_t *dl;
			dl = CL_NewDlight(state->number, ent->origin, 300, r_torch.ival, 0.9, 0.9, 0.6);
			dl->flags |= LFLAG_SHADOWMAP|LFLAG_FLASHBLEND;
			dl->fov = 90;
			VectorCopy(le->angles, angles);
			angles[0] *= 3;
//			angles[1] += sin(realtime)*8;
//			angles[0] += cos(realtime*1.13)*5;
			AngleVectorsMesh(angles, dl->axis[0], dl->axis[1], dl->axis[2]);
			VectorInverse(dl->axis[1]);

			VectorMA(dl->origin, 16, dl->axis[0], dl->origin);
		}

		// if set to invisible, skip
		if (state->modelindex<1 || (state->effects & NQEF_NODRAW))
		{
			if (state->tagindex == 0xffff)
			{
				if (state->tagentity)
				{
					ent->rtype = RT_PORTALCAMERA;
					ent->keynum = state->tagentity;
				}
				else
				{
					ent->rtype = RT_PORTALSURFACE;
					VectorCopy(ent->origin, ent->oldorigin);
				}
			}
			else
				continue;
			model = NULL;

			modelflags = state->effects>>24;
		}
		else
		{
			if (CL_FilterModelindex(state->modelindex, state->frame))
				continue;

			model = cl.model_precache[state->modelindex];
			if (!model)
			{
				Con_DPrintf("Bad modelindex (%i)\n", state->modelindex);
				continue;
			}
			if (model->loadstate != MLS_LOADED)
			{
				if (model->loadstate == MLS_NOTLOADED)
					Mod_LoadModel(model, MLV_WARN);
				continue;	//still waiting for it to load, don't poke anything here
			}

			//DP extension. .modelflags (which is sent in the high parts of effects) allows to specify exactly the q1-compatible flags.
			//the extra bit allows for setting to 0.
			//note that hexen2 has additional flags which cannot be expressed.
			modelflags = state->effects>>24;
			if (!(state->effects & EF_NOMODELFLAGS))
				modelflags |= model->flags;
		}

#ifdef HAVE_LEGACY
		if (cl.model_precache_vwep[0] && state->modelindex2 < MAX_VWEP_MODELS)
		{
			if (state->modelindex == cl_playerindex && cl.model_precache_vwep[0]->loadstate == MLS_LOADED &&
				state->modelindex2 && cl.model_precache_vwep[state->modelindex2] && cl.model_precache_vwep[state->modelindex2]->loadstate == MLS_LOADED)
			{
				model = cl.model_precache_vwep[0];
				model2 = cl.model_precache_vwep[state->modelindex2];
			}
			else
				model2 = NULL;
		}
		else
#endif
			if (state->modelindex2 && state->modelindex2 < MAX_PRECACHE_MODELS)
			model2 = cl.model_precache[state->modelindex2];
		else
			model2 = NULL;


		if ((r_ignoreentpvs.ival && !R_EntPVSSource()) || !model)	//FTESurf Patch 1698: Source maps keep records
		{
			ent->pvscache.num_leafs = 0;
#if defined(Q2BSPS) || defined(Q3BSPS) || defined(TERRAIN)
			ent->pvscache.areanum = 0;
			ent->pvscache.areanum2 = 0;
			ent->pvscache.headnode = 0;
#endif
		}
		else
		{
			/*bsp model size*/
			if (model->type == mod_brush && (state->angles[0]||state->angles[1]||state->angles[2]) && model->radius > 0 && R_EntPVSSource())
			{	//FTESurf Patch 1698: the bounding radius covers every rotation; the Q2 cube below misses a turned slab's corners
				int i;
				for (i=0 ; i<3 ; i++)
				{
					absmin[i] = ent->origin[i] - model->radius;
					absmax[i] = ent->origin[i] + model->radius;
				}
			}
			else if (model->type == mod_brush && (state->angles[0]||state->angles[1]||state->angles[2]))
			{
				int i;
				float v;
				float max;
				//q2 method, works best with origin brushes.
				max = 0;
				for (i=0 ; i<3 ; i++)
				{
					v =fabs( model->mins[i]);
					if (v > max)
						max = v;
					v =fabs( model->maxs[i]);
					if (v > max)
						max = v;
				}
				for (i=0 ; i<3 ; i++)
				{
					absmin[i] = ent->origin[i] - max;
					absmax[i] = ent->origin[i] + max;
				}
			}
			else if (model->type != mod_brush && model->radius > 0 &&
				(state->angles[0]||state->angles[1]||state->angles[2]||(state->scale && state->scale != 16)))
			{	//Patch 1559: a rotated or scaled model's leaves come from its scaled radius, not its
				//unscaled, unrotated box (ent->scale is only set further down, from the same byte).
				float r = model->radius * (state->scale ? state->scale/16.0f : 1);
				int i;
				for (i=0 ; i<3 ; i++)
				{
					absmin[i] = ent->origin[i] - r;
					absmax[i] = ent->origin[i] + r;
				}
			}
			else
			{
				VectorAdd(model->mins, ent->origin, absmin);
				VectorAdd(model->maxs, ent->origin, absmax);
			}
			CL_FindEntLeafsMemo(0, state->number, &ent->pvscache, absmin, absmax);	//FTESurf Patch 1823: keeps an overflowed record's box (Patch 1911: kept while the box stays)
		}

		cl_numvisedicts++;

		ent->forcedshader = NULL;

		ent->keynum = state->number;

		if (cl_r2g.value && state->modelindex == cl_rocketindex && cl_rocketindex != -1 && cl_grenadeindex != -1)
			model = cl.model_precache[cl_grenadeindex];
		ent->model = model;

		ent->flags = 0;
		if ((state->dpflags & RENDER_EXTERIORMODEL) || r_refdef.playerview->viewentity == state->number)
			ent->flags |= RF_EXTERNALMODEL;
		if (state->dpflags & RENDER_VIEWMODEL)
		{
			ent->flags |= RF_WEAPONMODEL|Q2RF_MINLIGHT|RF_DEPTHHACK;
			if (state->effects & DPEF_NOGUNBOB)
				ent->flags |= RF_WEAPONMODELNOBOB;
		}
		if (state->effects & NQEF_ADDITIVE)
			ent->flags |= RF_ADDITIVE;
		if (state->effects & EF_NODEPTHTEST)
			ent->flags |= RF_NODEPTHTEST;
		if (state->effects & EF_NOSHADOW)
			ent->flags |= RF_NOSHADOW;
		if (state->trans < 0xfe)
		{
			ent->shaderRGBAf[3] = state->trans/(float)0xfe;
			ent->flags |= RF_TRANSLUCENT;
		}
		else
			ent->shaderRGBAf[3] = 1;

/*		if (le->origin[2] < r_refdef.waterheight != le->lastorigin[2] < r_refdef.waterheight)
		{
			P_RunParticleEffectTypeString(le->origin, NULL, 1, "te_watertransition");
		}
*/
		// set colormap
		if (state->dpflags & RENDER_COLORMAPPED)
		{
			ent->topcolour    = (state->colormap>>4) & 0xf;
			ent->bottomcolour = (state->colormap>>0) & 0xf;
		}
		else if (state->colormap > 0 && state->colormap <= cl.allocated_client_slots)
		{
			ent->playerindex = state->colormap-1;
#ifdef HEXEN2
			ent->h2playerclass = cl.players[ent->playerindex].h2playerclass;
#endif
			ent->topcolour    = cl.players[ent->playerindex].dtopcolor;
			ent->bottomcolour = cl.players[ent->playerindex].dbottomcolor;
		}

		// set skin
		ent->skinnum = state->skinnum;
		ent->body    = state->bodygroup;	//nettest Patch 131

#ifdef HEXEN2
		ent->abslight = state->abslight;
		ent->drawflags = state->hexen2flags;
#endif

		CL_LerpNetFrameState(&ent->framestate, le, ent->model);	//nettest Patch 155

#ifdef PEXT_SCALE
		//set scale
		ent->scale = state->scale/16.0;
#endif
		if (state->colormod[0] == 32 && state->colormod[1] == 32 && state->colormod[2] == 32)
			ent->shaderRGBAf[0] = ent->shaderRGBAf[1] = ent->shaderRGBAf[2] = 1;
		else
		{
			ent->flags |= RF_FORCECOLOURMOD;
			ent->shaderRGBAf[0] = (state->colormod[0]*8.0f)/256;
			ent->shaderRGBAf[1] = (state->colormod[1]*8.0f)/256;
			ent->shaderRGBAf[2] = (state->colormod[2]*8.0f)/256;
		}
		VectorScale(state->glowmod, 8.0/256.0, ent->glowmod);

#ifdef PEXT_FATNESS
		//set trans
		ent->fatness = state->fatness/16.0;
#endif

		//swap items with sprites if desired.
		if (gl_simpleitems.ival && ent->skinnum >= 0 && ent->skinnum < countof(model->simpleskin) && model)
		{
			if (!model->simpleskin[ent->skinnum])
			{
				char basename[64], name[MAX_QPATH];
				COM_FileBase(model->name, basename, sizeof(basename));
				if (!strncmp(model->name, "maps/", 5))
					Q_snprintfz(name, sizeof(name), "textures/bmodels/simple_%s_%i.tga", basename, ent->skinnum);
				else
					Q_snprintfz(name, sizeof(name), "textures/models/simple_%s_%i.tga", basename, ent->skinnum);
				model->simpleskin[ent->skinnum] = R_RegisterShader(name, 0, va("{\nnomipmaps\nprogram defaultsprite#MASK=0.5\nsurfaceparm noshadows\nsurfaceparm nodlight\nsort seethrough\n{\nmap \"%s\"\nalphafunc ge128\n}\n}\n", name));
			}
			VectorCopy(le->angles, angles);

			if (R_GetShaderSizes(model->simpleskin[ent->skinnum], NULL, NULL, false) > 0)
			{
				float tr[2];
				ent->forcedshader = model->simpleskin[ent->skinnum];
				ent->rtype = RT_SPRITE;
				ent->scale *= 16;

				tr[0] = sin(le->angles[1] * M_PI / 180.0);
				tr[1] = cos(le->angles[1] * M_PI / 180.0);
				ent->origin[1] += tr[0] * (model->maxs[0] + model->mins[0])*0.5 + tr[1] * (model->maxs[1] + model->mins[1])*0.5;
				ent->origin[0] += tr[1] * (model->maxs[1] + model->mins[1])*0.5 - tr[0] * (model->maxs[0] + model->mins[0])*0.5;
				ent->origin[2] += model->mins[2];

				ent->origin[2] += ent->scale;

				if (cl_item_bobbing.value)
					ent->origin[2] += 5+sin(cl.time*3+(ent->origin[0]+ent->origin[1])/8)*5.5;	//don't let it into the ground
			}
			else if (modelflags & MF_ROTATE)
			{	//surely there's a more sane way to handle this.
				angles[0] = 0;
				angles[1] = autorotate;
				angles[2] = 0;

				if (cl_item_bobbing.value)
					ent->origin[2] += 5+sin(cl.time*3+(state->origin[0]+state->origin[1])/8)*5.5;	//don't let it into the ground
			}
		}
		// rotate pickup objects locally
		else if (modelflags & MF_ROTATE)
		{
			angles[0] = 0;
			angles[1] = autorotate;
			angles[2] = 0;

			if (cl_item_bobbing.value)
				ent->origin[2] += 5+sin(cl.time*3+(state->origin[0]+state->origin[1])/8)*5.5;	//don't let it into the ground
		}
		else
		{
			for (i=0 ; i<3 ; i++)
			{
				angles[i] = le->angles[i];
			}
		}

		VectorCopy(angles, ent->angles);
		//FTESurf Patch 1027: a Source model takes the map's pitch as Source does, nose-down
		//(bhop_ceaseless's spider, "45 0 0", hung upside down).  Draw only: pmove already sees
		//Source's pitch, its physent (CL_SetSolidEntities) and pmovetst.c flipping it once each.
		if (model && model->type == mod_alias && !(model->engineflags & MDLF_SOURCEPITCH))	//portals have no model
			AngleVectorsMesh(angles, ent->axis[0], ent->axis[1], ent->axis[2]);
		else
			AngleVectors(angles, ent->axis[0], ent->axis[1], ent->axis[2]);
		VectorInverse(ent->axis[1]);

		/*if this entity is in a player's slot...*/
		if (ent->keynum <= cl.allocated_client_slots)
		{
			if (!cl.playerview[0].nolocalplayer)
				ent->keynum += MAX_EDICTS;
		}

		if (state->tagindex == 0xffff)
		{
			if (state->tagentity)
			{
				ent->rtype = RT_PORTALCAMERA;
				ent->keynum = state->tagentity;
			}
			else
			{
				ent->rtype = RT_PORTALSURFACE;
				VectorCopy(ent->origin, ent->oldorigin);
			}
		}
		else if (state->tagentity)
		{	//ent is attached to a tag, rotate this ent accordingly.
			CL_RotateAroundTag(ent, state->number, state->tagentity, state->tagindex);
		}

#ifdef RAGDOLL
		if (model && (model->dollinfo || le->skeletalobject))
		{
			//nettest: a server death ragdoll is a PACKET entity with networked bones.  On a packet entity
			//`le->skeletalobject` (or a .doll, which this mod never uses) == a server ragdoll — players are
			//CSQC proxies, props have no bones.  Two mod-driven touch-ups the QC can't reach on a packet ent:
			//(1) KILLCAM CULL — while a local killcam replay reconstructs the rewound scene the mod sets
			//    cl_killcam_hideragdolls; skip the present-time ragdoll (un-commit the visedict added above).
			static cvar_t *rag_kchide;
			if (!rag_kchide) rag_kchide = Cvar_FindVar("cl_killcam_hideragdolls");
			if (rag_kchide && rag_kchide->ival)
			{
				cl_numvisedicts--;
				continue;
			}

			rag_updatedeltaent(&csqc_world, ent, le);

			//(2) BRIGHTNESS CAP — CSQC_ApplyTeamTints only caps player_visual_proxy CSQC entities, so a packet
			//    ragdoll blows out.  Replicate cl_teamtint.qc CSQC_MaxlightScale: getlight = diffuse+0.5*ambient,
			//    brightest channel, Reinhard rolloff toward r_playermodels_maxlight (soft knee r_maxlight_softknee).
			{
				static cvar_t *rag_cap, *rag_knee;
				float cap;
				if (!rag_cap)  rag_cap  = Cvar_FindVar("r_playermodels_maxlight");
				if (!rag_knee) rag_knee = Cvar_FindVar("r_maxlight_softknee");
				cap = rag_cap ? rag_cap->value : 0;
				if (cap > 0 && cl.worldmodel && cl.worldmodel->funcs.LightPointValues)
				{
					vec3_t res_diffuse, res_ambient, ldir;
					float c0, c1, c2, maxch, knee;
					cl.worldmodel->funcs.LightPointValues(cl.worldmodel, ent->origin, res_diffuse, res_ambient, ldir);
					c0 = res_diffuse[0] + 0.5f*res_ambient[0];
					c1 = res_diffuse[1] + 0.5f*res_ambient[1];
					c2 = res_diffuse[2] + 0.5f*res_ambient[2];
					maxch = c0; if (c1 > maxch) maxch = c1; if (c2 > maxch) maxch = c2;
					knee = cap * (rag_knee ? rag_knee->value : 1);
					if (maxch > knee)
					{
						float range = cap - knee, over = maxch - knee;
						float outv  = (range > 0) ? knee + over/(1.0f + over/range) : cap;
						float scale = outv / maxch;		//<=1, hue-neutral (all 3 channels)
						ent->shaderRGBAf[0] *= scale;
						ent->shaderRGBAf[1] *= scale;
						ent->shaderRGBAf[2] *= scale;
						ent->flags |= RF_FORCECOLOURMOD;
					}
				}
			}
		}
#endif
		ent->framestate.g[FS_REG].frame[0] &= ~0x8000;
		ent->framestate.g[FS_REG].frame[1] &= ~0x8000;

		if (r_refdef.flags & RDF_WORLDONLY)
			continue; // structural entity already linked; no shells, vweaps, emission or trails.
		CLQ1_AddShadow(ent);
		CLQ1_AddPowerupShell(ent, false, state->effects);

		if (model2)
			CL_AddVWeapModel (ent, model2);

		//figure out which trail this entity is using
		if (model)
		{
			trailef = model->particletrail;
			trailidx = model->traildefaultindex;
		}
		else
		{
			trailef = P_INVALID;
			trailidx = P_INVALID;
		}
		if ((state->effects & EF_HASPARTICLETRAIL) || modelflags)
			P_DefaultTrail (state->effects, modelflags, &trailef, &trailidx);
		if (state->u.q1.traileffectnum)
			trailef = CL_TranslateParticleFromServer(state->u.q1.traileffectnum);

		if (state->u.q1.emiteffectnum)
			P_EmitEffect (ent->origin, ent->axis, MDLF_EMITFORWARDS, CL_TranslateParticleFromServer(state->u.q1.emiteffectnum), &(le->emitstate));
		else if (model && model->particleeffect != P_INVALID && cls.allow_anyparticles && gl_part_flame.ival)
			P_EmitEffect (ent->origin, ent->axis, model->engineflags, model->particleeffect, &(le->emitstate));

		// add automatic particle trails
		if (!model || (!(modelflags&~MF_ROTATE) && trailef < 0))
			continue;

		if (!cls.allow_anyparticles && !(modelflags & ~MF_ROTATE))
			continue;

		if (le->isnew)
		{
			le->isnew = false;
			pe->DelinkTrailstate(&(cl.lerpents[state->number].trailstate));
			pe->DelinkTrailstate(&(cl.lerpents[state->number].emitstate));
			continue;		// not in last message
		}

		VectorCopy(le->lastorigin, old_origin);
		for (i=0 ; i<3 ; i++)
		{
			if ( fabs(old_origin[i] - ent->origin[i]) > 128)
			{	// no trail if too far
				VectorCopy (ent->origin, old_origin);
				break;
			}
		}

		//and emit it
//		if (lasttime != cl.currentpacktime)
		{
			if (trailef == P_INVALID || pe->ParticleTrail (old_origin, ent->origin, trailef, timestep, ent->keynum, ent->axis, &(le->trailstate)))
				if (model->traildefaultindex >= 0)
					pe->ParticleTrailIndex(old_origin, ent->origin, P_INVALID, timestep, trailidx, 0, &(le->trailstate));

			//dlights are not so customisable.
			if (r_rocketlight.value && (modelflags & MF_ROCKET) && !(state->lightpflags & (PFLAGS_FULLDYNAMIC|PFLAGS_CORONA)))
			{
				float rad = 0;
				extern cvar_t r_rocketlight_colour;
				rad = r_rocketlight_colour.vec4[3];
				rad += r_lightflicker.value?((flicker + state->number)&31):0;

				dl = CL_AllocDlight (state->number);
				memcpy(dl->axis, ent->axis, sizeof(dl->axis));
				VectorCopy (ent->origin, dl->origin);
				dl->die = (float)cl.time;
				if (modelflags & MF_ROCKET)
					dl->origin[2] += 1; // is this even necessary
				dl->radius = rad * r_rocketlight.value;
				VectorCopy(r_rocketlight_colour.vec4, dl->color);
			}
		}
	}
#ifdef CSQC_DAT
	CSQC_DeltaEnd();
#endif

	if (r_refdef.flags & RDF_WORLDONLY)
		return;
	CLQ1_AddVisibleBBoxes();
	CLQ1_AddVisibleHulls();
	CLQ1_AddVisibleBrushes();	//FTESurf Patch 319
	CLQ1_AddWireframeTools();	//FTESurf Patch 2325
	CLQ1_AddHoverBrushes();	//FTESurf Patch 331
	CLQ1_AddSurfView();	//FTESurf Patch 776

#ifdef RTLIGHTS
	R_EditLights_DrawLights();
#endif
}

/*
=========================================================================

PROJECTILE PARSING / LINKING

=========================================================================
*/

typedef struct
{
	int		modelindex;
	vec3_t	origin;
	vec3_t	angles;
} projectile_t;

#define	MAX_PROJECTILES	32
projectile_t	cl_projectiles[MAX_PROJECTILES];
int				cl_num_projectiles;

extern int cl_spikeindex;

void CL_ClearProjectiles (void)
{
	cl_num_projectiles = 0;
}

/*
=====================
CL_ParseProjectiles

Nails are passed as efficient temporary entities
=====================
*/
void CL_ParseProjectiles (int modelindex, qboolean nails2)
{
	int		i, c, j;
	qbyte	bits[6];
	projectile_t	*pr;

	c = MSG_ReadByte ();
	for (i=0 ; i<c ; i++)
	{
		if (nails2)
			MSG_ReadByte();
		for (j=0 ; j<6 ; j++)
			bits[j] = MSG_ReadByte ();

		if (cl_num_projectiles == MAX_PROJECTILES)
			continue;

		pr = &cl_projectiles[cl_num_projectiles];
		cl_num_projectiles++;

		pr->modelindex = modelindex;
		pr->origin[0] = ( ( bits[0] + ((bits[1]&15)<<8) ) <<1) - 4096;
		pr->origin[1] = ( ( (bits[1]>>4) + (bits[2]<<4) ) <<1) - 4096;
		pr->origin[2] = ( ( bits[3] + ((bits[4]&15)<<8) ) <<1) - 4096;
		pr->angles[0] = 360*(((int)bits[4]>>4)/16.0f + 1/32.0f);
		pr->angles[1] = 360*(int)bits[5]/256.0f;
	}
}

/*
=============
CL_LinkProjectiles

=============
*/
void CL_LinkProjectiles (void)
{
	int		i;
	projectile_t	*pr;
	entity_t		*ent;

	for (i=0, pr=cl_projectiles ; i<cl_num_projectiles ; i++, pr++)
	{
		if (pr->modelindex < 1)
			continue;

		// grab an entity to fill in
		if (cl_numvisedicts == cl_maxvisedicts)
			break;		// object list is full
		ent = &cl_visedicts[cl_numvisedicts];
		cl_numvisedicts++;
		memset(ent, 0, sizeof(*ent));

		ent->model = cl.model_precache[pr->modelindex];
		ent->playerindex = -1;
		ent->topcolour = TOP_DEFAULT;
		ent->bottomcolour = BOTTOM_DEFAULT;
		ent->framestate.g[FS_REG].lerpweight[0] = 1;

#ifdef PEXT_SCALE
		ent->scale = 1;
#endif

		ent->shaderRGBAf[0] = 1;
		ent->shaderRGBAf[1] = 1;
		ent->shaderRGBAf[2] = 1;
		ent->shaderRGBAf[3] = 1;

		VectorCopy (pr->origin, ent->origin);
		VectorCopy (pr->angles, ent->angles);

		AngleVectorsMesh(ent->angles, ent->axis[0], ent->axis[1], ent->axis[2]);
		VectorInverse(ent->axis[1]);
	}
}

//========================================

extern	int		cl_spikeindex, cl_playerindex, cl_flagindex, cl_rocketindex, cl_grenadeindex;

entity_t *CL_NewTempEntity (void);

static int MVD_TranslateFlags(int src)
{
	int dst = 0;

	if (src & DF_EFFECTS)
		dst |= PF_EFFECTS;
	if (src & DF_SKINNUM)
		dst |= PF_SKINNUM;
	if (src & DF_DEAD)
		dst |= PF_DEAD;
	if (src & DF_GIB)
		dst |= PF_GIB;
	if (src & DF_WEAPONFRAME)
		dst |= PF_WEAPONFRAME;
	if (src & DF_MODEL)
		dst |= PF_MODEL;

	return dst;
}

/*
===================
CL_ParsePlayerinfo
===================
*/
extern int parsecountmod, oldparsecountmod;
extern double parsecounttime;

void CL_ParseClientdata (void);
void CL_MVDUpdateSpectator(void)
{
	CL_ParseClientdata();
}


void CLQW_ParsePlayerinfo (void)
{
	float			msec;
	unsigned int			flags;
	player_info_t	*info;
	player_state_t	*state, *oldstate;
	unsigned int			num;
	int			i;
	int newf;
	vec3_t		org, dist;

	if (cls.fteprotocolextensions2&PEXT2_LONGINDEXES)
		num = MSG_ReadUInt64 ();
	else
		num = MSG_ReadByte ();
	if (num >= MAX_CLIENTS)
		Host_EndGame ("CL_ParsePlayerinfo: bad num");

	info = &cl.players[num];

	oldstate = &cl.inframes[oldparsecountmod].playerstate[num];
	state = &cl.inframes[parsecountmod].playerstate[num];

	if (cls.demoplayback == DPB_MVD)
	{
#ifdef QUAKESTATS
		int i;
		const char *viewmodel = NULL;
		static struct {
			const char *vmdl;
			const char *vwep;
		} vwep_mapping[] =
		{
			{"progs/v_axe.mdl",	"progs/w_axe.mdl"},
			{"progs/v_shot.mdl",	"progs/w_shot.mdl"},
			{"progs/v_shot2.mdl",	"progs/w_shot2.mdl"},
			{"progs/v_nail.mdl",	"progs/w_nail.mdl"},
			{"progs/v_nail2.mdl",	"progs/w_nail2.mdl"},
			{"progs/v_rock.mdl",	"progs/w_rock.mdl"},
			{"progs/v_rock2.mdl",	"progs/w_rock2.mdl"},
			{"progs/v_light.mdl",	"progs/w_light.mdl"},
		};
#endif
		player_state_t	dummy;
		if (!cl.parsecount || info->prevcount > cl.parsecount || cl.parsecount - info->prevcount >= UPDATE_BACKUP - 1)
		{
			memset(&dummy, 0, sizeof(dummy));
			oldstate = &dummy;
		}
		else
		{
			oldstate = &cl.inframes[info->prevcount & UPDATE_MASK].playerstate[num];
		}
		memcpy(state, oldstate, sizeof(player_state_t));
		info->prevcount = cl.parsecount;

#ifdef QUAKESTATS
		if (cls.findtrack && info->stats[STAT_HEALTH] > 0)
		{	//FIXME: is this still needed with the autotrack stuff?
			Cam_Lock(&cl.playerview[0], num);
			cls.findtrack = false;
		}
#endif

		flags = MSG_ReadShort ();
		state->flags = MVD_TranslateFlags(flags);

		state->messagenum = cl.parsecount;
		state->command.msec = 0;
		state->command.impulse = 0;

#ifdef QUAKESTATS
		i = cl.players[num].stats[STAT_WEAPONMODELI];
		if (i>0&&i<MAX_PRECACHE_MODELS && cl.model_name_vwep[0])
			viewmodel = cl.model_name[i];
		if(viewmodel)
		{
			for (i = 0; i < countof(vwep_mapping); i++)
			{
				if (!strcmp(viewmodel, vwep_mapping[i].vmdl))
				{
					viewmodel = vwep_mapping[i].vwep;
					for (i = 1; i < countof(cl.model_name_vwep); i++)
					{
						if (!cl.model_name_vwep[i])
							break;
						if (!strcmp(viewmodel, cl.model_name_vwep[i]))
						{
							state->command.impulse = i;
							break;
						}
					}
					break;
				}
			}
		}
#endif

		state->frame = MSG_ReadByte ();

		state->state_time = parsecounttime;

		for (i = 0; i < 3; i++)
		{
			if (flags & (DF_ORIGINX << i))
			{
				if (cls.ezprotocolextensions1 & EZPEXT1_FLOATENTCOORDS)
					state->origin[i] = MSG_ReadCoordFloat ();
				else
					state->origin[i] = MSG_ReadCoord ();
			}
		}

		VectorSubtract(state->origin, oldstate->origin, dist);
		VectorScale(dist, 1/(cl.inframes[parsecountmod].packet_entities.servertime - cl.inframes[oldparsecountmod].packet_entities.servertime), state->velocity);
		VectorCopy (state->origin, state->predorigin);

		for (i = 0; i < 3; i++)
		{
			if (flags & (DF_ANGLEX << i))
			{
				state->command.angles[i] = MSG_ReadShort();
			}
			state->viewangles[i] = state->command.angles[i] * (360.0/65536);
		}

		if (flags & DF_MODEL)
			state->modelindex = MSG_ReadByte ();

		if (flags & DF_SKINNUM)
			state->skinnum = MSG_ReadByte ();

		if (flags & DF_EFFECTS)
			state->effects = MSG_ReadByte ();

		if (flags & DF_WEAPONFRAME)
			state->weaponframe = MSG_ReadByte ();

		VectorSet(state->szmins, -16, -16, -24);
		VectorSet(state->szmaxs, 16, 16, 32);
		state->scale = 1;
		state->alpha = 255;
		state->fatness = 0;

		state->colourmod[0] = 32;
		state->colourmod[1] = 32;
		state->colourmod[2] = 32;

		state->gravitydir[0] = 0;
		state->gravitydir[1] = 0;
		state->gravitydir[2] = -1;

		state->pm_type = PM_NORMAL;

#ifdef QUAKESTATS
		TP_ParsePlayerInfo(oldstate, state, info);

		//can't CL_SetStatInt as we don't know if its actually us or not
		cl.players[num].stats[STAT_WEAPONFRAME] = state->weaponframe;
		cl.players[num].statsf[STAT_WEAPONFRAME] = state->weaponframe;
		for (i = 0; i < cl.splitclients; i++)
		{
			playerview_t *pv = &cl.playerview[i];
			if (pv->cam_spec_track == num)
			{
				pv->stats[STAT_WEAPONFRAME] = state->weaponframe;
				pv->statsf[STAT_WEAPONFRAME] = state->weaponframe;
			}
		}
#endif

		//add a new splitscreen autotrack view if we can
		if (cl.splitclients < MAX_SPLITS && !cl.players[num].spectator)
		{
			if (cl.splitclients < cl_splitscreen.value+1)
			{
				for (i = 0; i < cl.splitclients; i++)
				{
					playerview_t *pv = &cl.playerview[i];
					if (pv->cam_state != CAM_FREECAM && pv->cam_spec_track == num)
						return;
				}

				if (i == cl.splitclients)
				{
					playerview_t *pv = &cl.playerview[cl.splitclients++];
					Cam_Lock(pv, num);
				}
			}
		}
		return;
	}

	flags = (unsigned short)MSG_ReadShort ();

	if (cls.fteprotocolextensions & (PEXT_HULLSIZE|PEXT_TRANS|PEXT_SCALE|PEXT_FATNESS))
	{
		if (flags & PF_EXTRA_PFS)
			flags |= MSG_ReadByte()<<16;
	}
	else
		flags = (flags & 0x3fff) | ((flags & 0xc000)<<8);

	state->flags = flags;

	state->messagenum = cl.parsecount;
	if (cls.ezprotocolextensions1 & EZPEXT1_FLOATENTCOORDS)
	{
		org[0] = MSG_ReadCoordFloat ();
		org[1] = MSG_ReadCoordFloat ();
		org[2] = MSG_ReadCoordFloat ();
	}
	else
	{
		org[0] = MSG_ReadCoord ();
		org[1] = MSG_ReadCoord ();
		org[2] = MSG_ReadCoord ();
	}

	VectorCopy(org, state->origin);

	newf = MSG_ReadByte ();
	if (state->frame != newf)
	{
//		state->lerpstarttime = realtime;
		state->frame = newf;
	}

	// the other player's last move was likely some time
	// before the packet was sent out, so accurately track
	// the exact time it was valid at
	if (flags & PF_MSEC)
	{
		extern cvar_t cl_demospeed;
		msec = MSG_ReadByte ();
		if (cls.demoplayback)
			state->state_time = parsecounttime - msec*0.001 * cl_demospeed.value;
		else
			state->state_time = parsecounttime - msec*0.001;
	}
	else
	{
		msec = 0;
		state->state_time = parsecounttime;
	}

	if (flags & PF_COMMAND)
	{
		MSGQW_ReadDeltaUsercmd (&nullcmd, &state->command, cl.protocol_qw);

		state->viewangles[0] = state->command.angles[0] * (360.0/65536);
		state->viewangles[1] = state->command.angles[1] * (360.0/65536);
		state->viewangles[2] = state->command.angles[2] * (360.0/65536);

		if (!(cls.z_ext & Z_EXT_VWEP))
			state->command.impulse = 0;
	}

	for (i=0 ; i<3 ; i++)
	{
		if (flags & (PF_VELOCITY1<<i) )
			state->velocity[i] = MSG_ReadShort();
		else
			state->velocity[i] = 0;
	}
	if (flags & PF_MODEL)
		state->modelindex = MSG_ReadByte ();
	else
		state->modelindex = cl_playerindex;

	if (flags & PF_SKINNUM)
	{
		state->skinnum = MSG_ReadByte ();
		if (state->skinnum & (1<<7) && (flags & PF_MODEL))
		{
			state->modelindex+=256;
			state->skinnum -= (1<<7);
		}
	}
	else
		state->skinnum = 0;

	if (flags & PF_EFFECTS)
		state->effects = MSG_ReadByte ();
	else
		state->effects = 0;

	if (flags & PF_WEAPONFRAME)
		state->weaponframe = MSG_ReadByte ();
	else
		state->weaponframe = 0;

	VectorSet(state->szmins, -16, -16, -24);
	VectorSet(state->szmaxs, 16, 16, 32);
	state->scale = 1;
	state->alpha = 255;
	state->fatness = 0;

	state->gravitydir[0] = 0;
	state->gravitydir[1] = 0;
	state->gravitydir[2] = -1;

#ifdef PEXT_SCALE
	if ((flags & PF_SCALE) && (cls.fteprotocolextensions & PEXT_SCALE))
		state->scale = MSG_ReadByte()/50.0;
#endif
#ifdef PEXT_TRANS
	if ((flags & PF_TRANS) && (cls.fteprotocolextensions & PEXT_TRANS))
		state->alpha = MSG_ReadByte();
#endif
#ifdef PEXT_FATNESS
	if ((flags & PF_FATNESS) && (cls.fteprotocolextensions & PEXT_FATNESS))
		state->fatness = MSG_ReadChar();
#endif
#ifdef PEXT_HULLSIZE
	if ((cls.fteprotocolextensions & PEXT_HULLSIZE) && (flags & PF_HULLSIZE_Z))
	{
		int num;
		num = MSG_ReadByte();

		if (!cl.worldmodel || cl.worldmodel->fromgame != fg_quake)
		{
			VectorScale(state->szmins, num/56.0f, state->szmins);
			VectorScale(state->szmaxs, num/56.0f, state->szmaxs);
		}
		else
		{
			VectorCopy(cl.worldmodel->hulls[num&(MAX_MAP_HULLSM-1)].clip_mins, state->szmins);
			VectorCopy(cl.worldmodel->hulls[num&(MAX_MAP_HULLSM-1)].clip_maxs, state->szmaxs);
		}
		if (num & 128)
		{	//this hack is for hexen2.
			state->szmaxs[2] -= state->szmins[2];
			state->szmins[2] = 0;
		}
	}
	//should be passed to player move func.
#endif
	if (cls.z_ext & Z_EXT_PF_ONGROUND)
		state->onground = !!(flags & PF_ONGROUND);
	else
		state->onground = false;

	if ((cls.fteprotocolextensions & PEXT_COLOURMOD) && (flags & PF_COLOURMOD))
	{
		state->colourmod[0] = MSG_ReadByte();
		state->colourmod[1] = MSG_ReadByte();
		state->colourmod[2] = MSG_ReadByte();
	}
	else
	{
		state->colourmod[0] = 32;
		state->colourmod[1] = 32;
		state->colourmod[2] = 32;
	}

	//if we have no solidity info, guess.
	if (!(cls.z_ext & Z_EXT_PF_SOLID))
	{
		if (cl.players[num].spectator || state->flags & PF_DEAD)
			state->flags &= ~PF_SOLID;
		else
			state->flags |= PF_SOLID;
	}

	if (cls.z_ext & Z_EXT_PM_TYPE)
	{
		int pm_code;

		pm_code = (flags&PF_PMC_MASK) >> PF_PMC_SHIFT;
		if (pm_code == PMC_NORMAL || pm_code == PMC_NORMAL_JUMP_HELD)
		{
			if (flags & PF_DEAD)
				state->pm_type = PM_DEAD;
			else
			{
				state->pm_type = PM_NORMAL;
				state->jump_held = (pm_code == PMC_NORMAL_JUMP_HELD);
			}
		}
		else if (pm_code == PMC_OLD_SPECTATOR)
			state->pm_type = PM_OLD_SPECTATOR;
		else
		{
			if (cls.z_ext & Z_EXT_PM_TYPE_NEW)
			{
				if (pm_code == PMC_SPECTATOR)
					state->pm_type = PM_SPECTATOR;
				else if (pm_code == PMC_FLY)
					state->pm_type = PM_FLY;
				else if (pm_code == PMC_NONE)
					state->pm_type = PM_NONE;
				else if (pm_code == PMC_FREEZE)
					state->pm_type = PM_FREEZE;
				else if (pm_code == PMC_WALLWALK)
					state->pm_type = PM_WALLWALK;
				else {
					// future extension?
					goto guess_pm_type;
				}
			}
			else
			{
				// future extension?
				goto guess_pm_type;
			}
		}
	}
	else
	{
guess_pm_type:
		if (cl.players[num].spectator)
			state->pm_type = PM_OLD_SPECTATOR;
		else if (flags & PF_DEAD)
			state->pm_type = PM_DEAD;
		else
			state->pm_type = PM_NORMAL;
	}

#ifdef QUAKESTATS
	TP_ParsePlayerInfo(oldstate, state, info);

	//can't CL_SetStatInt as we don't know if its actually us or not
	for (i = 0; i < cl.splitclients; i++)
	{
		playerview_t *pv = &cl.playerview[i];
		if ((pv->spectator?pv->cam_spec_track:pv->playernum) == num)
		{
			pv->stats[STAT_WEAPONFRAME] = state->weaponframe;
			pv->statsf[STAT_WEAPONFRAME] = state->weaponframe;
		}
	}
#endif

	if (cl.worldmodel && cl.do_lerp_players && cl_predict_players.ival)
	{
		player_state_t exact;
		msec -= 1000 * (cls.latency*cl_predict_players_latency.value-cl_predict_players_nudge.value);
//		msec = 1000*((realtime - cls.latency + 0.02) - state->state_time);
		// predict players movement
		state->command.msec = bound(0, msec, 255);

		//FIXME: flag these and do the pred elsewhere.
		CL_SetSolidEntities();
		CL_SetSolidPlayers();
		CL_PredictUsercmd (0, num+1, state, &exact, &state->command);	//uses player 0's maxspeed/grav...
		VectorCopy (exact.origin, state->predorigin);
	}
	else
		VectorCopy (state->origin, state->predorigin);
}

/*
void CL_ParseClientPersist(void)
{
	player_info_t	*info;
	int flags;
	flags = MSG_ReadShort();
	info = &cl.players[lastplayerinfo];
	if (flags & 1)
		info->vweapindex = MSG_ReadShort();
}
*/

/*
================
CL_AddFlagModels

Called when the CTF flags are set
================
*/
void CL_AddFlagModels (entity_t *ent, int team)
{
	int		i;
	float	f;
	vec3_t	v_forward, v_right, v_up;
	entity_t	*newent;
	vec3_t	angles;
	float offs = 0;

	if (cl_flagindex == -1)
		return;

	for (i = 0; i < FRAME_BLENDS; i++)
	{
		if (!ent->framestate.g[FS_REG].lerpweight[i])
			continue;
		f = 14;
		if (ent->framestate.g[FS_REG].frame[i] >= 29 && ent->framestate.g[FS_REG].frame[i] <= 40) {
			if (ent->framestate.g[FS_REG].frame[i] >= 29 && ent->framestate.g[FS_REG].frame[i] <= 34) { //axpain
				if      (ent->framestate.g[FS_REG].frame[i] == 29) f = f + 2;
				else if (ent->framestate.g[FS_REG].frame[i] == 30) f = f + 8;
				else if (ent->framestate.g[FS_REG].frame[i] == 31) f = f + 12;
				else if (ent->framestate.g[FS_REG].frame[i] == 32) f = f + 11;
				else if (ent->framestate.g[FS_REG].frame[i] == 33) f = f + 10;
				else if (ent->framestate.g[FS_REG].frame[i] == 34) f = f + 4;
			} else if (ent->framestate.g[FS_REG].frame[i] >= 35 && ent->framestate.g[FS_REG].frame[i] <= 40) { // pain
				if      (ent->framestate.g[FS_REG].frame[i] == 35) f = f + 2;
				else if (ent->framestate.g[FS_REG].frame[i] == 36) f = f + 10;
				else if (ent->framestate.g[FS_REG].frame[i] == 37) f = f + 10;
				else if (ent->framestate.g[FS_REG].frame[i] == 38) f = f + 8;
				else if (ent->framestate.g[FS_REG].frame[i] == 39) f = f + 4;
				else if (ent->framestate.g[FS_REG].frame[i] == 40) f = f + 2;
			}
		} else if (ent->framestate.g[FS_REG].frame[i] >= 103 && ent->framestate.g[FS_REG].frame[i] <= 118) {
			if      (ent->framestate.g[FS_REG].frame[i] >= 103 && ent->framestate.g[FS_REG].frame[i] <= 104) f = f + 6;  //nailattack
			else if (ent->framestate.g[FS_REG].frame[i] >= 105 && ent->framestate.g[FS_REG].frame[i] <= 106) f = f + 6;  //light
			else if (ent->framestate.g[FS_REG].frame[i] >= 107 && ent->framestate.g[FS_REG].frame[i] <= 112) f = f + 7;  //rocketattack
			else if (ent->framestate.g[FS_REG].frame[i] >= 112 && ent->framestate.g[FS_REG].frame[i] <= 118) f = f + 7;  //shotattack
		}

		offs += f * ent->framestate.g[FS_REG].lerpweight[i];
	}

	newent = CL_NewTempEntity ();
	newent->model = cl.model_precache[cl_flagindex];
	newent->skinnum = team;
	newent->keynum = ent->keynum;
	newent->flags |= ent->flags;

	AngleVectors (ent->angles, v_forward, v_right, v_up);
	v_forward[2] = -v_forward[2]; // reverse z component
	for (i=0 ; i<3 ; i++)
		newent->origin[i] = ent->origin[i] - offs*v_forward[i] + 22*v_right[i];
	newent->origin[2] -= 16;

	VectorCopy (ent->angles, newent->angles);
	newent->angles[2] -= 45;

	VectorCopy(newent->angles, angles);
	AngleVectorsMesh(angles, newent->axis[0], newent->axis[1], newent->axis[2]);
	VectorInverse(newent->axis[1]);
}

void CL_AddVWeapModel(entity_t *player, model_t *model)
{
	entity_t	*newent;
//	vec3_t	angles;
	if (!model)
		return;
	newent = CL_NewTempEntity ();

	newent->keynum = player->keynum;
	newent->flags |= player->flags;

	VectorCopy(player->origin, newent->origin);
	VectorCopy(player->angles, newent->angles);
	newent->skinnum = player->skinnum;
	newent->model = model;
	newent->framestate = player->framestate;

	AngleVectors(newent->angles, newent->axis[0], newent->axis[1], newent->axis[2]);
	VectorInverse(newent->axis[1]);
}

/*
=============
CL_LinkPlayers

Create visible entities in the correct position
for all current players
=============
*/
vec3_t nametagorg[MAX_CLIENTS];
qboolean nametagseen[MAX_CLIENTS];
void CL_LinkPlayers (void)
{
	int pnum;
	int				j;
	player_info_t	*info;
	player_state_t	*state;
	player_state_t	exact;
	double			playertime;
	entity_t		*ent;
	float			msec;
	inframe_t		*frame;
	int				oldphysent;
	vec3_t			angles;
	qboolean		predictplayers;
	model_t			*model;
	static int		flickertime;
	static int		flicker;
	float			predictmsmult = 1000*cl_predict_players_frac.value;
#ifdef HAVE_LEGACY
	int				modelindex2;
#endif
	extern cvar_t	cl_demospeed;
	int displayseq;

	if (!cl.worldmodel || cl.worldmodel->loadstate != MLS_LOADED)
		return;

	if (cl.paused)
		predictmsmult = 0;
	if (cls.demoplayback)
		predictmsmult *= cl_demospeed.value;

	playertime = realtime - cls.latency*cl_predict_players_latency.value + cl_predict_players_nudge.value;
	if (playertime > realtime)
		playertime = realtime;

	if (cl.demonudge < 0)
		displayseq = cl.lerpentssequence;
	else
		displayseq = cl.validsequence;
	frame = &cl.inframes[displayseq&UPDATE_MASK];

	predictplayers = cl_predict_players.ival;
	if (cls.demoplayback == DPB_MVD)
		predictplayers = false;

	for (j=0, info=cl.players, state=frame->playerstate ; j < cl.allocated_client_slots
		; j++, info++, state++)
	{
		nametagseen[j] = false;

		if (state->messagenum != displayseq)
		{
#ifdef CSQC_DAT
			CSQC_DeltaPlayer(j, NULL);
#endif
			continue;	// not present this frame
		}

		CL_UpdateNetFrameLerpState(false, state->frame, 0, 0, &cl.lerpplayers[j], 0, NULL);
		cl.lerpplayers[j].sequence = cl.lerpentssequence;

#ifdef CSQC_DAT
		if (CSQC_DeltaPlayer(j, state))
			continue;
#endif

		if (info->spectator || state->modelindex >= countof(cl.model_precache))
			continue;

		//the extra modelindex check is to stop lame mods from using vweps with rings
#ifdef HAVE_LEGACY
		if (state->command.impulse && cl.model_precache_vwep[0] && cl.model_precache_vwep[0]->type != mod_dummy && state->modelindex == cl_playerindex)
		{
			model = cl.model_precache_vwep[0];
			modelindex2 = state->command.impulse;
		}
		else
#endif
		{
			model = cl.model_precache[state->modelindex];
#ifdef HAVE_LEGACY
			modelindex2 = 0;
#endif
		}

		// spawn light flashes, even ones coming from invisible objects
		if (r_powerupglow.value && !(r_powerupglow.value == 2 && j == cl.playerview[0].playernum)
			&& (state->effects & (EF_BLUE|EF_RED|EF_GREEN|EF_BRIGHTLIGHT|EF_DIMLIGHT)))
		{
			vec3_t colour;
			float radius;
			colour[0] = 0;
			colour[1] = 0;
			colour[2] = 0;
			radius = 0;

			if (state->effects & EF_BRIGHTLIGHT)
			{
				radius = max(radius,r_brightlight_colour.vec4[3]);
				if (!(state->effects & (EF_RED|EF_GREEN|EF_BLUE)))
					VectorAdd(colour, r_brightlight_colour.vec4, colour);
			}
			if (state->effects & EF_DIMLIGHT)
			{
				radius = max(radius,r_dimlight_colour.vec4[3]);
				if (!(state->effects & (EF_RED|EF_GREEN|EF_BLUE)))
					VectorAdd(colour, r_dimlight_colour.vec4, colour);
			}
			if (state->effects & EF_BLUE)
			{
				radius = max(radius,r_bluelight_colour.vec4[3]);
				VectorAdd(colour, r_bluelight_colour.vec4, colour);
			}
			if (state->effects & EF_RED)
			{
				radius = max(radius,r_redlight_colour.vec4[3]);
				VectorAdd(colour, r_redlight_colour.vec4, colour);
			}
			if (state->effects & EF_GREEN)
			{
				radius = max(radius,r_greenlight_colour.vec4[3]);
				VectorAdd(colour, r_greenlight_colour.vec4, colour);
			}

			if (radius)
			{
				vec3_t org;
				VectorCopy(state->origin, org);
				//make the light appear at the predicted position rather than anywhere else.
				for (pnum = 0; pnum < cl.splitclients; pnum++)
					if (cl.playerview[pnum].playernum == j)
						VectorCopy(cl.playerview[pnum].simorg, org);
				if (model)
				{
					org[2] += model->mins[2];
					org[2] += 32;
				}
				if (r_lightflicker.value)
				{
					pnum = realtime*20;
					if (flickertime != pnum)
					{
						flickertime = pnum;
						flicker = rand();
					}
					radius += (flicker+j)&31;
				}
				CL_NewDlight(j+1, org, radius, 0.1, colour[0], colour[1], colour[2])->flags &= ~LFLAG_FLASHBLEND;
			}
		}

		if (state->modelindex < 1)
			continue;

		if (CL_FilterModelindex(state->modelindex, state->frame))
			continue;
/*
		if (!Cam_DrawPlayer(j))
			continue;
*/
		// grab an entity to fill in
		if (cl_numvisedicts == cl_maxvisedicts)
			break;		// object list is full
		ent = &cl_visedicts[cl_numvisedicts];
		cl_numvisedicts++;
		memset(ent, 0, sizeof(*ent));
		ent->keynum = j+1;
		ent->model = model;

		ent->skinnum = state->skinnum;
		//nettest Patch 131: NO bodygroup on the player path.  This `state` is a
		//player_state_t, a different struct with its own much tighter wire
		//format, and players in this mod do not use HL bodygroups - the viewmodel
		//and the world weapon are separate entities.  Monsters go through the
		//entity path above, which is what the report was about.
		ent->body    = 0;

		CL_LerpNetFrameState(&ent->framestate,	&cl.lerpplayers[j], ent->model);	//nettest Patch 155

		// set colormap
		ent->playerindex = j;
		ent->topcolour	  = info->dtopcolor;
		ent->bottomcolour = info->dbottomcolor;
#ifdef HEXEN2
		ent->h2playerclass = info->h2playerclass;
#endif

#ifdef PEXT_SCALE
		ent->scale = state->scale;
#endif
		ent->glowmod[0] = ent->glowmod[1] = ent->glowmod[2] = 1;
		ent->shaderRGBAf[0] = state->colourmod[0]/32.0f;
		ent->shaderRGBAf[1] = state->colourmod[1]/32.0f;
		ent->shaderRGBAf[2] = state->colourmod[2]/32.0f;
		ent->shaderRGBAf[3] = state->alpha/255.0f;
		if (state->alpha != 255)
			ent->flags |= RF_TRANSLUCENT;

		ent->fatness = state->fatness;
		//
		// angles
		//
		angles[PITCH] = -state->viewangles[PITCH]/3;
		angles[YAW] = state->viewangles[YAW];
		angles[ROLL] = 0;
		angles[ROLL] = V_CalcRoll (angles, state->velocity)*4;

		if (j+1 == r_refdef.playerview->viewentity || (r_refdef.playerview->cam_state == CAM_EYECAM && r_refdef.playerview->cam_spec_track == j))
			ent->flags |= RF_EXTERNALMODEL;
		// the player object gets added with flags | 2
		for (pnum = 0; pnum < cl.splitclients; pnum++)
		{
			playerview_t *pv = &cl.playerview[pnum];
			if (j == pv->playernum)
			{
/*				if (cl.spectator)
				{
					cl_numvisedicts--;
					continue;
				}
*/				angles[0] = -1*pv->viewangles[0] / 3;
				angles[1] = pv->viewangles[1];
				angles[2] = pv->viewangles[2];
				ent->origin[0] = pv->simorg[0];
				ent->origin[1] = pv->simorg[1];
				ent->origin[2] = pv->simorg[2]+pv->crouch;
			}
		}

		if (model && model->type == mod_alias)
		{
			angles[0]*=r_meshpitch.value;	//carmack screwed up when he added alias models - they pitch the wrong way.
			angles[2]*=r_meshroll.value;	//hexen2 screwed it up even more - they roll the wrong way.
		}
		VectorCopy(angles, ent->angles);
		AngleVectors(angles, ent->axis[0], ent->axis[1], ent->axis[2]);
		VectorInverse(ent->axis[1]);

		// only predict half the move to minimize overruns
		msec = predictmsmult*(playertime - state->state_time);

		if (pnum < cl.splitclients)
		{	//this is a local player
		}
		else if (cl.do_lerp_players)
		{
			lerpents_t *le = &cl.lerpplayers[j];
			VectorCopy (le->origin, ent->origin);

			VectorCopy(le->angles, ent->angles);
			ent->angles[0] /= 3;
			AngleVectors(ent->angles, ent->axis[0], ent->axis[1], ent->axis[2]);
			VectorInverse(ent->axis[1]);
		}
		else if (msec <= 0 || (!predictplayers))
		{
			VectorCopy (state->origin, ent->origin);
//Con_DPrintf ("nopredict\n");
		}
		else
		{
			// predict players movement
			if (msec > 250)
				msec = 250;
			state->command.msec = msec;
//Con_DPrintf ("predict: %i\n", msec);

			oldphysent = pmove.numphysent;
			CL_SetSolidPlayers ();
			CL_PredictUsercmd (0, j+1, state, &exact, &state->command);	//uses player 0's maxspeed/grav...
			pmove.numphysent = oldphysent;
			VectorCopy (exact.origin, ent->origin);
		}

		VectorCopy(ent->origin, nametagorg[j]);
		nametagseen[j] = true;

		if (state->effects & QWEF_FLAG1)
			CL_AddFlagModels (ent, 0);
		else if (state->effects & QWEF_FLAG2)
			CL_AddFlagModels (ent, 1);
#ifdef HAVE_LEGACY
		if (modelindex2)
			CL_AddVWeapModel (ent, cl.model_precache_vwep[modelindex2]);
#endif

		CLQ1_AddShadow(ent);
		CLQ1_AddPowerupShell(ent, false, state->effects);

		if ((r_showbboxes.ival & 3) == 3)
		{
			vec3_t min, max;
			shader_t *s = R_RegisterShader("bboxshader", SUF_NONE, NULL);
			if (s)
			{
				VectorAdd(state->origin, pmove.player_mins, min);
				VectorAdd(state->origin, pmove.player_maxs, max);
				CLQ1_AddOrientedCube(s, min, max, NULL, 0.1, 0, 0, 1);

				VectorAdd(ent->origin, pmove.player_mins, min);
				VectorAdd(ent->origin, pmove.player_maxs, max);
				CLQ1_AddOrientedCube(s, min, max, NULL, 0, 0, 0.1, 1);
			}
		}


		if (r_torch.ival)
		{
			dlight_t *dl;
			dl = CL_NewDlight(j+1, ent->origin, 300, r_torch.ival, 0.5, 0.5, 0.2);
			dl->flags |= LFLAG_SHADOWMAP|LFLAG_FLASHBLEND;
			dl->fov = 60;
			angles[0] *= 3;
			angles[1] += sin(realtime)*8;
			angles[0] += cos(realtime*1.13)*5;
			AngleVectors(angles, dl->axis[0], dl->axis[1], dl->axis[2]);
		}
	}
}

void CL_LinkViewModel(void)
{
#ifdef QUAKESTATS
	extern cvar_t r_viewpreselgun;
	entity_t	ent;

	unsigned int plnum;
	unsigned int playereffects;
	float alpha;
	playerview_t *pv = r_refdef.playerview;
	const char *preselectedmodelname;

	extern cvar_t cl_gunx, cl_guny, cl_gunz;
	extern cvar_t cl_gunanglex, cl_gunangley, cl_gunanglez;

	if (r_drawviewmodel.value <= 0 || !Cam_DrawViewModel(r_refdef.playerview))
		return;

#ifdef Q2CLIENT
	if (cls.protocol == CP_QUAKE2)
	{
		//generate root matrix..
		VectorCopy(pv->simorg, r_refdef.weaponmatrix[3]);
		AngleVectors(pv->simangles, r_refdef.weaponmatrix[0], r_refdef.weaponmatrix[1], r_refdef.weaponmatrix[2]);
		VectorInverse(r_refdef.weaponmatrix[1]);
		memcpy(r_refdef.weaponmatrix_bob, r_refdef.weaponmatrix, sizeof(r_refdef.weaponmatrix_bob));

		V_ClearEntity(&ent);
		ent.model = pv->vm.oldmodel;

		ent.framestate.g[FS_REG].frame[0] = pv->vm.prevframe;
		ent.framestate.g[FS_REG].frame[1] = pv->vm.oldframe;
		ent.framestate.g[FS_REG].frametime[0] = cl.time-pv->vm.lerptime;
		ent.framestate.g[FS_REG].frametime[1] = cl.time-pv->vm.oldlerptime;
		ent.framestate.g[FS_REG].lerpweight[0] = (cl.time - pv->vm.lerptime)*10;
		ent.framestate.g[FS_REG].lerpweight[1] = 1 - ent.framestate.g[FS_REG].lerpweight[0];

		ent.flags |= RF_WEAPONMODEL|RF_DEPTHHACK|RF_NOSHADOW;
		if (pv->handedness == 1)
			ent.flags |= RF_XFLIP;
		else if (pv->handedness == 2)
			return;

		ent.shaderRGBAf[0] = ent.shaderRGBAf[1] = ent.shaderRGBAf[2] = 1;
		ent.shaderRGBAf[3] = bound(0, r_drawviewmodel.value, 1);

		V_AddEntity (&ent);
		return;
	}
#endif

	if (!r_drawentities.ival)
		return;

	if ((r_refdef.playerview->stats[STAT_ITEMS] & IT_INVISIBILITY) && r_drawviewmodelinvis.value <= 0)
		return;

	if (r_refdef.playerview->stats[STAT_HEALTH] <= 0)
		return;

	if (cl.intermissionmode != IM_NONE)
		return;

	if (pv->stats[STAT_WEAPONMODELI] <= 0 || pv->stats[STAT_WEAPONMODELI] >= MAX_PRECACHE_MODELS)
		return;

	if (r_drawviewmodel.value > 0 && r_drawviewmodel.value < 1)
		alpha = r_drawviewmodel.value;
	else
		alpha = 1;

	if ((pv->stats[STAT_ITEMS] & IT_INVISIBILITY)
		&& r_drawviewmodelinvis.value > 0
		&& r_drawviewmodelinvis.value < 1)
		alpha *= r_drawviewmodelinvis.value;

	//FIXME: scale alpha by the player's alpha too

	if (alpha <= 0)
		return;

	V_ClearEntity(&ent);

#ifdef PEXT_SCALE
	ent.scale = 1;
#endif

	ent.origin[0] = cl_gunz.value;
	ent.origin[1] = -cl_gunx.value;
	ent.origin[2] = -cl_guny.value;

	ent.angles[0] = cl_gunanglex.value;
	ent.angles[1] = cl_gunangley.value;
	ent.angles[2] = cl_gunanglez.value;

	ent.glowmod[0] = ent.glowmod[1] = ent.glowmod[2] = 1;
	ent.shaderRGBAf[0] = ent.shaderRGBAf[1] = ent.shaderRGBAf[2] = 1;
	ent.shaderRGBAf[3] = alpha;
	if (alpha != 1)
	{
		ent.flags |= RF_TRANSLUCENT;
	}

	preselectedmodelname = r_viewpreselgun.ival?IN_GetPreselectedViewmodelName(pv-cl.playerview):NULL;
	if (preselectedmodelname)
		ent.model = Mod_ForName(preselectedmodelname, MLV_SILENT);
	else
		ent.model = NULL;
	if (!ent.model)
	ent.model = cl.model_precache[pv->stats[STAT_WEAPONMODELI]];
	if (!ent.model)
	{
		pv->vm.oldmodel = NULL;
		return;
	}

#ifdef HLCLIENT
	if (!CLHL_AnimateViewEntity(&ent))
#endif
	{
		//if the model changed, reset everything.
		if (ent.model != pv->vm.oldmodel)
		{
			pv->vm.oldmodel = ent.model;
			pv->vm.oldframe = pv->vm.prevframe = pv->stats[STAT_WEAPONFRAME];
			pv->vm.oldlerptime = pv->vm.lerptime = cl.time;
			pv->vm.frameduration = 0.1;
		}
		//if the frame changed, update the oldframe to lerp into the new frame
		else if (pv->stats[STAT_WEAPONFRAME] != pv->vm.prevframe)
		{
			pv->vm.oldframe = pv->vm.prevframe;
			pv->vm.prevframe = pv->stats[STAT_WEAPONFRAME];
			pv->vm.oldlerptime = pv->vm.lerptime;

			pv->vm.frameduration = (cl.time - pv->vm.lerptime);
			if (pv->vm.frameduration < 0.01)//no faster than 100 times a second... to avoid divide by zero
				pv->vm.frameduration = 0.01;
			if (pv->vm.frameduration > 0.2)	//no slower than 5 times a second
				pv->vm.frameduration = 0.2;
			pv->vm.lerptime = cl.time;
		}
		//work out the blend fraction
		ent.framestate.g[FS_REG].frame[0] = pv->vm.prevframe;
		ent.framestate.g[FS_REG].frame[1] = pv->vm.oldframe;
		ent.framestate.g[FS_REG].frametime[0] = cl.time - pv->vm.lerptime;
		ent.framestate.g[FS_REG].frametime[1] = cl.time - pv->vm.oldlerptime;
		ent.framestate.g[FS_REG].lerpweight[0] = (cl.time-pv->vm.lerptime)/pv->vm.frameduration;
		ent.framestate.g[FS_REG].lerpweight[0] = bound(0, ent.framestate.g[FS_REG].lerpweight[0], 1);
		ent.framestate.g[FS_REG].lerpweight[1] = 1-ent.framestate.g[FS_REG].lerpweight[0];
	}

	ent.flags |= RF_WEAPONMODEL|RF_DEPTHHACK|RF_NOSHADOW;

	plnum = -1;
	if (pv->spectator)
		plnum = Cam_TrackNum(pv);
	if (plnum == -1)
		plnum = r_refdef.playerview->playernum;
	playereffects = 0;
	if (r_refdef.playerview->nolocalplayer && plnum < cl.maxlerpents)
	{
		if (plnum+1 < cl.maxlerpents)
		{
			lerpents_t *le = &cl.lerpents[plnum+1];
			if (le->entstate)
			{
				playereffects = le->entstate->effects;
#ifdef HEXEN2
				if (!le->entstate->modelindex || (le->entstate->hexen2flags & DRF_TRANSLUCENT))
				{	//urgh.
					ent.shaderRGBAf[3] *= .5;
					ent.flags |= RF_TRANSLUCENT;
				}
#endif
			}
		}
	}
	else if (plnum < cl.allocated_client_slots)
		playereffects = cl.inframes[parsecountmod].playerstate[plnum].effects;

	if (playereffects & DPEF_NOGUNBOB)
		ent.flags |= RF_WEAPONMODELNOBOB;

/*	ent.topcolour = TOP_DEFAULT;//cl.players[plnum].ttopcolor;
	ent.bottomcolour = cl.players[plnum].tbottomcolor;
	ent.h2playerclass = cl.players[plnum].h2playerclass;
*/
	CLQ1_AddPowerupShell(V_AddEntity(&ent), true, playereffects);

	//small hack to mask depth so only the front faces of the weaponmodel appear (no glitchy intra faces).
	if (alpha < 1 && (qrenderer == QR_OPENGL || qrenderer == QR_VULKAN))	//FTESurf Patch 2851: Vulkan too
	{
		ent.forcedshader = 	R_RegisterShader("viewmodeldepthmask", SUF_NONE,
				"{\n"
					"noshadows\n"
					"surfaceparm nodlight\n"
					"{\n"
						"map $whiteimage\n"
						"maskcolor\n"
						"depthwrite\n"
					"}\n"
				"}\n"
				);
		ent.shaderRGBAf[3] = 1;
		ent.flags &= ~RF_TRANSLUCENT;
		V_AddEntity(&ent);
		ent.forcedshader = NULL;
		ent.shaderRGBAf[3] = alpha;
		ent.flags |= RF_TRANSLUCENT;
	}
#endif
}

//======================================================================

#ifdef CSQC_DAT
/*
===============
CL_AddCSQCPortalsToPmove

FTESurf Patch 203, gap G4: the CSQC portals, as physents.

pe->isportal was assigned in exactly one place in the whole engine before this
patch -- sv_user.c's AddEntityToPmove -- so it was a server-only concept.  The
client builds its physents from cl.inframes[...].packet_entities and nothing
else, which means a portal that lives in CSQC (as ours does: the doors are
static map entities, derived on both sides from the BSP entity lump rather than
networked) was invisible to prediction.  The server would walk the player
through the doorway and the client would predict them walking into the wall
behind it, once per frame, forever -- a permanent rubber-band exactly at the
place the player is trying to use.

pmove.world is already &csqc_world (below), which is what PM_PortalTransform
needs to call camera_transform, so this is the only piece that was missing.

Walking w->portallist rather than the edict table is deliberate: World_LinkEdict
puts SOLID_PORTAL entities on their own list precisely because portals must be
considered regardless of distance (sv_user.c's AddPortalsToPmove says the same),
and it is O(portals) rather than O(entities) on a path that runs every frame.

Two limitations, stated rather than hidden:

 * pe->info here is a CSQC entity number, while every other physent on the
   client carries an SSQC one.  Nothing mixes them -- info reaches
   PM_PortalTransform only for isportal physents, and PM_PortalTransform
   resolves it against pmove.world, which is csqc_world -- except
   pmove.skipent, which cl_pred.c sets to the player's SSQC entnum.  A CSQC
   portal that happened to share that number would be skipped.
 * a portal is only predicted while CSQC has it linked.  A door created after
   the fact, or one whose camera_transform is not yet resolved, simply is not
   in the list, and prediction falls back to "solid wall" for that frame.
===============
*/
//FTESurf Patch 1905: the six lpd_* field lookups below, cached per CSQC VM (CL_PortalFieldsReset runs in CSQC_Shutdown,
//which frees the field table the cache points into). By name each was a strcmp walk of every csprogs field, six per
//portal per frame: ED_FindField was 1.2-1.5% of a bhop_canals main thread.
static evalc_t cl_lpdcache[9];
void CL_PortalFieldsReset(void)
{
	memset(cl_lpdcache, 0, sizeof(cl_lpdcache));
}
static void CL_AddCSQCPortalsToPmove (void)
{
	world_t		*w = &csqc_world;
	link_t		*l, *next;
	wedict_t	*check;
	physent_t	*pent;

	if (!w->progs)
		return;

#ifdef USEAREAGRID
	for (l = w->portallist.l.next; l != &w->portallist.l; l = next)
	{
		next = l->next;
		check = ((areagridlink_t*)l)->ed;
#else
	for (l = w->portallist.edicts.next; l != &w->portallist.edicts; l = next)
	{
		next = l->next;
		check = (wedict_t*)EDICT_FROM_AREA(l);
#endif
		if (check->v->solid != SOLID_PORTAL)
			continue;	//shouldn't happen; the unlink is what takes them off this list
		if (!check->xv->camera_transform)
			continue;	//PM_PortalTransform would PR_ExecuteProgram(0) and fault
		if (!check->v->size[0])
			continue;	//points are not meant to be solid -- same rule AddEntityToPmove uses

		eval_t *contact = w->progs->GetEdictFieldValue(w->progs, (void*)check, "pg_contact", ev_float, &cl_lpdcache[6]);
		qboolean practice = contact && contact->_float > 0;
		if (practice)
		{
			if (cl.splitclients != 1 || cl.playerview[0].spectator || !contact || (int)contact->_float != cl.playerview[0].playernum + 1)
				continue;
			// In a mixed lobby, CSQC supplies this physent only for the
			// recipient's current server-issued traversal grant.
			if (strcmp(InfoBuf_ValueForKey(&cl.serverinfo, "sv_portalgun_stage"), "1") &&
				strcmp(InfoBuf_ValueForKey(&cl.serverinfo, "sv_portalgun_lobbies"), "1"))
			{
#ifdef HAVE_SERVER
				if (cls.netchan.remote_address.type != NA_LOOPBACK || !SV_ContactPortalsAllowed(
					(wedict_t*)EDICT_NUM_PB(svprogfuncs, cl.playerview[0].playernum+1)))
#endif
					continue;
			}
		}
		if (pmove.numphysent == MAX_PHYSENTS)
			break;
		pent = &pmove.physents[pmove.numphysent++];
		memset(pent, 0, sizeof(*pent));
		pent->model = NULL;		//ours are point entities sized with setsize
		pent->isportal = practice ? PM_PORTAL_CONTACT : true;
		if (practice)
		{
			eval_t *shelf = w->progs->GetEdictFieldValue(w->progs, (void*)check, "pg_shelf", ev_float, &cl_lpdcache[7]);
			pent->portalshelf = shelf && shelf->_float == 1;
		}
		pent->scale = 1;
		pent->info = NUM_FOR_EDICT(w->progs, (struct edict_s*)check);
		VectorCopy (check->v->origin, pent->origin);
		VectorCopy (check->v->angles, pent->angles);
		VectorCopy (check->v->mins, pent->mins);
		VectorCopy (check->v->maxs, pent->maxs);
		{
			static const char *fields[] = {"lpd_ob", "lpd_fb", "lpd_rb", "lpd_ub"};
			int p;
			eval_t *hw = w->progs->GetEdictFieldValue(w->progs, (void*)check, "lpd_hw", ev_float, &cl_lpdcache[0]);
			eval_t *hh = w->progs->GetEdictFieldValue(w->progs, (void*)check, "lpd_hh", ev_float, &cl_lpdcache[1]);
			if (hw && hh)
			{
				pent->portalhalf[0] = hw->_float;
				pent->portalhalf[1] = hh->_float;
			}
			if (!practice)
			{
				eval_t *dst = w->progs->GetEdictFieldValue(w->progs, (void*)check, "lpd_dst", ev_entity, &cl_lpdcache[8]);
				if (dst && dst->edict > 0 && (unsigned)dst->edict < w->num_edicts)
				{
					edict_t *partner = EDICT_NUM_PB(w->progs, dst->edict);
					hw = w->progs->GetEdictFieldValue(w->progs, partner, "lpd_hw", ev_float, &cl_lpdcache[0]);
					if (hw) pent->portalexitwidth = hw->_float;
				}
			}
			for (p = 0; p < countof(fields); p++)
			{
				eval_t *basis = w->progs->GetEdictFieldValue(w->progs, (void*)check, fields[p], ev_vector, &cl_lpdcache[2 + p]);
				if (basis) VectorCopy(basis->_vector, pent->portaltransform[p]);
			}
		}
	}
}
#endif

/*
===============
CL_SetSolid

Builds all the pmove physents for the current frame
===============
*/
void CL_SetSolidEntities (void)
{
	int		i;
	inframe_t	*frame;
	packet_entities_t	*pak;
	entity_state_t		*state;
	physent_t			*pent;
	model_t				*mod;

	VALGRIND_MAKE_MEM_UNDEFINED(&pmove, sizeof(pmove));
#ifdef CSQC_DAT
	pmove.world = &csqc_world;
#endif

	memset(&pmove.physents[0], 0, sizeof(physent_t));
	pmove.physents[0].model = cl.worldmodel;
	VectorClear (pmove.physents[0].origin);
	pmove.physents[0].info = 0;
	pmove.numphysent = 1;

	/* P203: immediately after the world and before the packet entities.  Two
	   reasons, both structural rather than aesthetic.  A map with enough networked
	   entities to reach MAX_PHYSENTS would otherwise drop the portals, which are
	   the few physents the player cannot do without.  And PM_PlayerTrace's
	   world-is-allsolid recovery only scans FORWARD from the entity it is testing
	   for portals to carve with (pmovetst.c, `for (j = i+1; ...)`), so a portal
	   that sits before the world in the array can never be found by it. */
#ifdef CSQC_DAT
	CL_AddCSQCPortalsToPmove ();
#endif

	frame = &cl.inframes[cl.validsequence&UPDATE_MASK];
	pak = &frame->packet_entities;

	for (i=0 ; i<pak->num_entities ; i++)
	{
		state = &pak->entities[i];

		if (state->solidsize==ES_SOLID_NOT)
			continue;

		if (state->solidsize == ES_SOLID_BSP)
		{	/*bsp model size*/
			if (state->modelindex <= 0)
				continue;
			mod = cl.model_precache[state->modelindex];
			if (!mod || mod->loadstate != MLS_LOADED)
				continue;
			/*vanilla protocols have no 'solid' information. all entities get assigned ES_SOLID_BSP, even if its not actually solid.
			so we need to make sure that item pickups are not erroneously considered solid, but doors etc are.
			normally, ONLY inline models are considered solid when we have no solid info.
			monsters will always be non-solid, too.
			Exception: alias/IQM models that expose a NativeTrace function are
			meant to be solid (e.g. SOLID_PHYSICS_TRIMESH props). The server
			only sends ES_SOLID_BSP for them when it actively wants the client
			to predict mesh collision (see sv_ents.c SV_Snapshot_BuildStateQ1),
			so trust that signal even on vanilla protocol.
			*/
			if (!(cls.fteprotocolextensions2 & PEXT2_REPLACEMENTDELTAS) && mod->numsubmodels <= 1
				&& !(mod->funcs.NativeTrace
					&& (mod->type == mod_alias || mod->type == mod_halflife)))
				continue;
	
			pent = &pmove.physents[pmove.numphysent];
			memset(pent, 0, sizeof(physent_t));
			pent->model = mod;
			VectorCopy (state->angles, pent->angles);
			pent->angles[0]*=r_meshpitch.value;
			pent->angles[2]*=r_meshroll.value;
			//nettest Patch 57: prop scale (4.4 fixed, same decode as the renderer) so the
			//client's convex-hull prediction (PM_HullTrace) matches the scaled server hull.
			pent->scale = state->scale/16.0;
			if (pent->scale <= 0) pent->scale = 1;
		}
		else
		{
			pent = &pmove.physents[pmove.numphysent];
			memset(pent, 0, sizeof(physent_t));
			pent->info = state->number;
			/*don't bother with angles*/
			COM_DecodeSize(state->solidsize, pent->mins, pent->maxs);
		}
		if (++pmove.numphysent == MAX_PHYSENTS)
			break;
		VectorCopy(state->origin, pent->origin);
		pent->info = state->number;

		/* FTESurf Patch 280: func_slide.  The tag rides in skinnum exactly as the
		   ladder/water overrides below do, but it is not a contents value: no
		   case below matches it, so the physent stays SOLID with
		   forcecontentsmask 0 -- byte-for-byte what a skin-0 brush gets -- and
		   only the flag byte is kept for pm_source.c.  The server feeds its own
		   pmove the identical byte from the identical .skin (sv_user.c
		   AddEntityToPmove), which is what makes the slide predictable. */
		pent->slideflags = PMSLIDE_FLAGS_FROM_SKIN((int)state->skinnum);

		switch((int)state->skinnum)
		{
		case 0:
			break;
		case Q1CONTENTS_EMPTY:
			// P919: match server AddEntityToPmove for authored skin=-1 illusionaries.
			pent->nonsolid = true;
			pent->forcecontentsmask = FTECONTENTS_EMPTY;
			break;
		case Q1CONTENTS_LADDER:
			pent->nonsolid = true;
			pent->forcecontentsmask = FTECONTENTS_LADDER;
			break;
		case Q1CONTENTS_SKY:
			pent->nonsolid = true;
			pent->forcecontentsmask = FTECONTENTS_SKY;
			break;
		case Q1CONTENTS_LAVA:
			pent->nonsolid = true;
			pent->forcecontentsmask = FTECONTENTS_LAVA;
			break;
		case Q1CONTENTS_SLIME:
			pent->nonsolid = true;
			pent->forcecontentsmask = FTECONTENTS_SLIME;
			break;
		case Q1CONTENTS_WATER:
			pent->nonsolid = true;
			pent->forcecontentsmask = FTECONTENTS_WATER;
			break;
		}
	}

}

/*
===
Calculate the new position of players, without other player clipping

We do this to set up real player prediction.
Players are predicted twice, first without clipping other players,
then with clipping against them.
This sets up the first phase.
===
*/
void CL_SetUpPlayerPrediction(qboolean dopred)
{
	int				j;
	player_state_t	*state;
	player_state_t	exact;
	double			playertime;
	int				msec;
	inframe_t			*frame;
	struct predicted_player *pplayer;
	extern cvar_t cl_nopred, cl_demospeed;
	float predictmsmult = 1000*cl_predict_players_frac.value;

	int s;

	playertime = realtime - cls.latency*cl_predict_players_latency.value + cl_predict_players_nudge.value;
	if (playertime > realtime)
		playertime = realtime;

	if (cl_nopred.value || /*cls.demoplayback ||*/ cl.paused || cl.worldmodel->loadstate != MLS_LOADED)
		return;

	if (cls.demoplayback)
		predictmsmult *= cl_demospeed.value;

	frame = &cl.inframes[cl.parsecount&UPDATE_MASK];

	for (j=0, pplayer = predicted_players, state=frame->playerstate;
		j < cl.allocated_client_slots;
		j++, pplayer++, state++)
	{

		pplayer->active = false;

		if (state->messagenum != cl.parsecount)
			continue;	// not present this frame

		if (!state->modelindex)
			continue;

		pplayer->active = true;
		pplayer->flags = state->flags;

		// note that the local players are special, since they move locally
		// we use their last predicted postition
		for (s = 0; s < cl.splitclients; s++)
		{
			if (j == cl.playerview[s].playernum)
			{
				VectorCopy(cl.inframes[cls.netchan.outgoing_sequence&UPDATE_MASK].playerstate[cl.playerview[s].playernum].origin, pplayer->origin);
				break;
			}
		}
		if (s == cl.splitclients)
		{
			// only predict half the move to minimize overruns
			msec = predictmsmult*(playertime - state->state_time);
			if (msec <= 0 ||
				!cl_predict_players.ival ||
				!dopred)
			{
				VectorCopy (state->origin, pplayer->origin);
	//Con_DPrintf ("nopredict\n");
			}
			else
			{
				// predict players movement
				if (msec > 250)
					msec = 250;
				state->command.msec = msec;
	//Con_DPrintf ("predict: %i\n", msec);

				CL_PredictUsercmd (0, j+1, state, &exact, &state->command);
				VectorCopy (exact.origin, pplayer->origin);
			}
		}
	}
}

/*
===============
CL_SetSolid

Builds all the pmove physents for the current frame
Note that CL_SetUpPlayerPrediction() must be called first!
pmove must be setup with world and solid entity hulls before calling
(via CL_PredictMove)
===============
*/
void CL_SetSolidPlayers (void)
{
	int		j;
	struct predicted_player *pplayer;
	physent_t *pent;

	if (!cl_solid_players.ival)
		return;

	pent = pmove.physents + pmove.numphysent;

	if (pmove.numphysent == MAX_PHYSENTS)	//too many.
		return;

	for (j=0, pplayer = predicted_players; j < cl.allocated_client_slots;	j++, pplayer++)
	{
		if (!pplayer->active)
			continue;	// not present this frame
		if (!(pplayer->flags & PF_SOLID))
			continue;

		memset(pent, 0, sizeof(physent_t));
		VectorCopy(pplayer->origin, pent->origin);
		pent->info = j+1;
		VectorCopy(pmove.player_mins, pent->mins);
		VectorCopy(pmove.player_maxs, pent->maxs);
		if (++pmove.numphysent == MAX_PHYSENTS)	//we just hit 88 miles per hour.
			break;
		pent++;
	}
}

/*
===============
CL_EmitEntities

Builds the visedicts array for cl.time

Made up of: clients, packet_entities, nails, and tents
===============
*/
void CL_ClearEntityLists(void)
{
	cl_framecount++;
	if (cl_expandvisents || cl_numvisedicts+128 >= cl_maxvisedicts)
	{
		int newnum = cl_maxvisedicts + 256;
		entity_t *n = BZ_Realloc(cl_visedicts, newnum * sizeof(*n));
		if (n)
		{
			cl_visedicts = n;
			cl_maxvisedicts = newnum;
		}
		cl_expandvisents = false;
	}
	cl_numvisedicts = 0;
	cl_numstrisidx = 0;
	cl_numstrisvert = 0;
	cl_numstris = 0;
	cl_worldmesh.reach = 0;	//FTESurf Patch 2717
}
void CL_FreeVisEdicts(void)
{
	cl_framecount++;
	BZ_Free(cl_visedicts);
	cl_visedicts = NULL;
	cl_maxvisedicts = 0;
	cl_numvisedicts = 0;
}
/*
static void CL_WaterSplashes(void)
{
	int i;
	entity_t *ent;
	vec3_t org;

	static unsigned int ltime;
	unsigned int ntime = cl.time*1000;
	if (ntime - ltime < 200)
		return;
	ltime = ntime;

	for (i = 0; i < cl_numvisedicts; i++)
	{
		ent = &cl_visedicts[i];

		if (ent->model)
		{
			if (ent->origin[2] + ent->model->mins[2] < r_refdef.waterheight &&
				ent->origin[2] + ent->model->maxs[2] > r_refdef.waterheight)
			{
				org[0] = ent->origin[0];
				org[1] = ent->origin[1];
				org[2] = r_refdef.waterheight;
				P_RunParticleEffectTypeString(org, NULL, 1, "te_watertransition");
			}
		}
	}
}
*/
void CL_EmitEntities (void)
{
	if (cls.state != ca_active)
		return;

	CL_DecayLights ();

#ifdef Q2CLIENT
	if (cls.protocol == CP_QUAKE2)
	{
		CL_ClearEntityLists();
		CLQ2_AddEntities();
		return;
	}
#endif
	if (!cl.validsequence)
		return;

	CL_ClearEntityLists();

	CL_LinkPlayers ();
	CL_LinkPacketEntities ();
	CL_LinkProjectiles ();
	CL_UpdateTEnts ();

//	CL_WaterSplashes();
}











void CL_ClearPredict(void)
{
	memset(predicted_players, 0, sizeof(predicted_players));
}

