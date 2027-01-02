/*
 Patch 3042: pm_dettest for the new player mover (mover.h). Included by sv_ccmds.c.

 Every number walks, jump, crouch, fly and surf from places on the map (a third each from floors, from ramps, and from
 anything a box moved through the map runs into), with keys drawn from integers and every setting pinned. On a map of the
 table the result must be the recorded one: a change of the new movement or of the map's collision shows here.
 tools/pm_mover_record.py writes the table. The results need the same map and the same models for its props, which come from
 the installed games.
*/
#define PMDET_NEWSTARTS 96
#define PMDET_NEWTICKS 160
#define PMDET_NEWNUMBERS (PMSRC_VERSION - PMSRC_OLDMOVER)

typedef struct
{
	unsigned int		mapcrc;
	const char			*map;		/* only for the reader */
	unsigned long long	want[PMDET_NEWNUMBERS];	/* PMSRC_NEWBHOP and on */
} detnew_t;
/* det_new: the maps with a recorded result */
#define PMMOVER_DET_RESULTS
#include "pm_mover_results.h"

static void SV_DetPinNew (model_t *world, int number)
{
	SV_DetPinMover(world, 2, number, true);
	PMPlayer_TestSettings(number);
}

static void SV_DetNewMover (model_t *world, const int *lo, const int *hi)
{
	static const short keys[3] = {-450, 0, 450};
	movevars_t savemv = movevars;
	playermove_t savepm = pmove;
	int which, i, k, known;

	for (known = 0; known < (int)countof(det_new) && det_new[known].mapcrc != (unsigned int)world->checksum; known++)
		;
	for (which = 0; which < PMDET_NEWNUMBERS; which++)
	{
		const int number = PMSRC_NEWBHOP + which;
		unsigned long long h = SV_DETHASH_INIT;
		unsigned int seed = 3042;
		int starts = 0, draws = 0, ticks = 0, ground = 0, touched = 0, low = 0, rode = 0;

		for (; starts < PMDET_NEWSTARTS && draws < PMDET_NEWSTARTS*96; draws++)
		{
			vec3_t from, to, mins = {-16, -16, 0}, maxs = {16, 16, number == PMSRC_NEWAHOP || number == PMSRC_NEWHL2 ? 72 : 62};
			trace_t tr;
			int yaw, turn = 0;

			const int want = starts % 3;	/* 0 a floor, 1 a ramp, 2 anything */

			for (k = 0; k < 3; k++)
			{
				from[k] = (float)SV_DetRange(&seed, lo[k], hi[k]);
				to[k] = (float)SV_DetRange(&seed, lo[k], hi[k]);
			}
			if (want < 2)
			{
				to[0] = from[0];
				to[1] = from[1];
				to[2] = (float)lo[2];
			}
			memset(&tr, 0, sizeof(tr));
			world->funcs.NativeTrace(world, 0, PE_FRAMESTATE, NULL, from, to, mins, maxs, false, MASK_PLAYERSOLID, &tr);
			if (tr.startsolid || tr.allsolid || !(tr.fraction < 1))
				continue;
			if (draws < PMDET_NEWSTARTS*48 && ((want == 0 && tr.plane.normal[2] < 0.7f) || (want == 1 && (tr.plane.normal[2] < 0.1f || tr.plane.normal[2] >= 0.7f))))
				continue;
			starts++;
			SV_DetPinNew(world, number);
			for (k = 0; k < 3; k++)
			{
				pmove.origin[k] = tr.endpos[k];
				pmove.velocity[k] = (float)(k < 2 ? SV_DetRange(&seed, -600, 600) : SV_DetRange(&seed, -200, 0));
			}
			yaw = SV_DetRange(&seed, -32768, 32767);
			for (i = 0; i < PMDET_NEWTICKS && pmove.origin[2] > lo[2] - 512; i++, ticks++)
			{
				unsigned int seq0 = bih_probe_seq;
				if (!(i & 7))
				{
					unsigned int r = SV_DetRand(&seed) >> 16;
					pmove.cmd.forwardmove = keys[r % 3];
					pmove.cmd.sidemove = keys[(r / 3) % 3];
					pmove.cmd.buttons = ((r & 192) ? 0 : BUTTON_JUMP) | ((r & 768) ? 0 : BUTTON_DUCK);
					if ((number == PMSRC_NEWAHOP || number == PMSRC_NEWHL2) && (r & 1024))
						pmove.cmd.buttons |= BUTTON_SPEED;
					turn = SV_DetRange(&seed, -300, 300);
				}
				yaw += turn;
				pmove.cmd.msec = number == PMSRC_NEWBHOP || number == PMSRC_NEWTRICK ? 10 : 15;
				pmove.cmd.angles[1] = (short)yaw;
				pmove.cmd.fineyaw = 0;
				if (PMSRC_IS_EXACT(number))	/* Patch 3088: between two steps, by quarters, away from 0 */
					pmove.cmd.fineyaw = (pmove.cmd.angles[1] + (pmove.cmd.angles[1] < 0 ? -0.25f : 0.25f) * (1 + (i & 1))) * (360.0f/65536.0f);
				pmove.angles[1] = PM_CommandYaw(&pmove.cmd);
				pmove.momlimit = pmove.momslide = 0;	pmove.momcool = 0;
				PM_PlayerMove(1.0f);

				h = SV_DetHash(h, pmove.origin, sizeof(pmove.origin));
				h = SV_DetHash(h, pmove.velocity, sizeof(pmove.velocity));
				h = SV_DetHash(h, &pmove.surfacefriction, sizeof(pmove.surfacefriction));
				h = SV_DetHash(h, &pmove.stamina, sizeof(pmove.stamina));
				if (number == PMSRC_NEWAHOP)
				{
					h = SV_DetHash(h, &pmove.movekeys, sizeof(pmove.movekeys));
					h = SV_DetHash(h, &pmove.movelegs, sizeof(pmove.movelegs));
				}
				k = (!!pmove.onground) | (!!pmove.ducked)<<1 | (!!pmove.onladder)<<2 | (!!pmove.surfing)<<3 | pmove.waterlevel<<4 | pmove.ticksrun<<8;
				h = SV_DetHash(h, &k, sizeof(k));
				ground += !!pmove.onground;
				low += !!pmove.ducked;
				rode += !!pmove.surfing;
				touched += bih_probe_seq != seq0;
			}
		}
		Con_Printf("^5pm_dettest^7 new%i %016llx  %i starts, %i ticks: floor %i, ramp %i, crouched %i, touched %i -- ", number, h, starts, ticks, ground, rode, low, touched);
		if (known == (int)countof(det_new))
			Con_Printf("no recorded result for this map\n");
		else if (det_new[known].want[which] == h)
			Con_Printf("^2ok^7\n");
		else
			Con_Printf("^1FAIL^7, recorded %016llx (the props' models may be missing here)\n", det_new[known].want[which]);
	}
	movevars = savemv;
	pmove = savepm;
}
