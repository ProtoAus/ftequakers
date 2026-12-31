/* Copyright (C) 2026 FTESurf contributors. SPDX-License-Identifier: GPL-2.0-or-later */
/* Patch 3042: between pm_player.c, which runs the ticks of a command, and pm_mover.c, which hands one tick to the
 * player mover of mover.h and tells the rest of the game what happened. Internal to these two files.
 * Include it after quakedef.h and before pm_thread.h. */
#ifndef PM_MOVER_H
#define PM_MOVER_H

#include "mover.h"

/* What one command needs. It lies on the stack of PMPlayer_Command, so a worker thread has its own. */
typedef struct
{
	mover_rules_t	rules;
	mover_world_t	world;
	mover_state_t	state;
	mover_input_t	input;
	mover_report_t	report;
	int				haveportals;	/* some physent of this command is a portal */
	int				overdoor;		/* the last look of the whole box at the floor met an open door ... */
	vec3_t			doorplace;		/* ... from this place */
	int				walk_on;		/* the walk key acts, see PMMover_Walk */
	int				silent;			/* this is the copy that asks what would have been; it prints nothing */
} pmmover_t;

/* ----- pm_mover.c ----- */
qboolean PMMover_Flies (int pm_type);						/* free flight: through everything, without gravity */
void PMMover_Begin (pmmover_t *m, float tick, const vec3_t mins, const vec3_t maxs);	/* the rules and the world */
void PMMover_Tick (pmmover_t *m);							/* one tick: pmove in, pmove out */
void PMMover_PutEye (pmmover_t *m);							/* pmove.viewheight at the end of a command */
float PMMover_PostureEye (void);							/* the same without a look at the ceiling */

/* ----- pm_mover_test.c ----- */
int PMMover_SelfTest (int record);							/* part of pm_selftest; returns the number of failed checks */

#endif
