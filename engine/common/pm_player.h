/* Copyright (C) 2026 FTESurf contributors. SPDX-License-Identifier: GPL-2.0-or-later */
/* Patch 3045: what pm_player.c shares with the movement it runs, pm_mover.c. Internal to these files; everybody else finds PMPlayer_... in pmove.h.
 * Include it after quakedef.h and before pm_thread.h. */
#ifndef PM_PLAYER_H
#define PM_PLAYER_H

/* A ramp or wall the player met in this command, for the TAS tools */
typedef struct
{
	int		kind;			/* PMCONTACT_... */
	vec3_t	normal, point;
	float	distance;		/* of the face, along its normal */
} pmcontact_t;
#define PMCONTACT_NONE		0
#define PMCONTACT_WORLD		1	/* the map itself */
#define PMCONTACT_ENTITY	2
#define PMCONTACT_UNCLEAR	3	/* two different faces, or one that cannot be told */

/* What lives for one command and is no part of the player. Each thread has its own. */
typedef struct
{
	float		tick;				/* seconds; every tick of a command is as long as pm_ticrate says */
	vec3_t		mins, maxs;			/* the box as the game gave it; only its width counts */
	qboolean	surfed;				/* a tick of this command rode a face too steep to stand on */
	qboolean	gravity_asked;		/* the server wants to know whether a changed gravity made a difference */
	qboolean	gravity_mattered;
	qboolean	contacts_asked;		/* the TAS tools want to know what was met */
	pmcontact_t	contact;
	qboolean	wall;				/* a wall or a ceiling was among it */
	qboolean	box_warned;			/* said once that the game's box does not begin at the feet */
	int			sweeps;				/* PMSWEEP_..., how the last command that ran a tick swept the box */
} pmplayer_t;
extern FTE_TLS pmplayer_t *pmp;

/* pmplayer_t.sweeps: the rules of the map's brushes and props for the player's box, one bit each */
#define PMSWEEP_BRUSH		1	/* the player's own test against brushes (pm_fixrampbugs 2); every new number but HL2's needs it */
#define PMSWEEP_NEWEST		2	/* props, prop models and far brushes all as in the newest numbers */

/* ----- pm_player.c ----- */
float PMPlayer_TallBox (void);								/* pm_standheight, pm_duckheight or their usual value */
float PMPlayer_LowBox (void);
void PMPlayer_PutTallBox (void);							/* on pmove, from the feet up */
void PMPlayer_PutBox (void);								/* the one of the present posture */

/* What a movement tells. The box's sweeps, the pmove fields the HUD reads and the prints follow from it. */
void PMPlayer_NoteTick (void);								/* a tick begins: what the one before it met is old */
void PMPlayer_NoteSurfing (void);
void PMPlayer_NoteWall (void);
void PMPlayer_NoteUnclear (void);							/* the place was not reached by the plain move */
void PMPlayer_NoteContact (const trace_t *tr);				/* for the TAS tools alone */
void PMPlayer_NoteRamp (const trace_t *tr, const vec3_t before);	/* the same, and the HUD's ramp fields */
void PMPlayer_NoteKnock (const trace_t *tr, const vec3_t before, const vec3_t after);	/* a run into a wall */
void PMPlayer_NoteJump (const vec3_t from, const vec3_t to);
qboolean PMPlayer_GravityAsked (void);						/* and not answered yet */
void PMPlayer_NoteGravity (void);							/* it did make a difference */
void PMPlayer_ShowLadder (const vec3_t forward);			/* pm_ladderprobe */

/* The faces the HUD and the TAS tools call a ramp lean at least this much and are no floor. Below it is a wall. */
#define PMPLAYER_RAMP_LOW	0.1f
/* Seconds away from a ramp until touching one again counts as a new board */
#define PMPLAYER_BOARD_PAUSE	0.08f

/* ----- pm_player_test.c ----- */
typedef struct
{
	int		failed;
} pmtest_t;
extern pmtest_t pmtest;
void PMPlayer_Check (const char *what, float got, float want, float slack);
void PMPlayer_SelfTest (void);

#endif
