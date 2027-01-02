/* Copyright (C) 2026 FTESurf contributors. SPDX-License-Identifier: GPL-2.0-or-later */
/*
pm_player_test.c - Patch 3045: the part of pm_selftest about what belongs to a player beside the rules of movement: pm_player.c,
the player's sweeps against single boxes, the stored state and its text. No map is needed.
*/
#include "quakedef.h"
#include "pm_mover.h"
#include "pm_player.h"
#include "pm_ag.h"
#include "com_bih_ts.h"

pmtest_t pmtest;

void PMPlayer_Check (const char *what, float got, float want, float slack)
{
	if (fabs(got - want) <= slack)
		Con_Printf("  ^2ok^7   %-34s %12.5f\n", what, got);
	else
	{	/* also when it is no number at all */
		Con_Printf("  ^1FAIL^7 %-34s %12.5f  (expected %.5f)\n", what, got, want);
		pmtest.failed++;
	}
}

/* The settings of a kind of play as the game's files have them, for pm_dettest as well: its recorded results go by them. */
void PMPlayer_TestSettings (int number)
{
	const qboolean surf = number == PMSRC_NEWSURF || PMSRC_IS_EXACT(number);

	movevars.ticrate			= surf ? 0.015f : 0.01f;
	movevars.airaccelerate		= surf ? 150 : 1000;
	movevars.maxspeed			= surf ? 260 : 250;
	movevars.jumpvelocity		= 301.9933774f;
	movevars.autobunny			= true;
	movevars.maxvelocity		= 3500;
	movevars.duckspeed			= 0.34f;
	movevars.walkspeed			= 0.52f;
	movevars.walkkeyspeed		= 0;
	movevars.crouchroom			= true;
	movevars.duckheight			= 45;
	movevars.viewheight			= 64;
	movevars.duckviewheight		= 47;
	movevars.viewscale			= 0.5f;
	movevars.normalizejump		= 0;
	movevars.stamina			= !surf;
	movevars.staminajumpcost	= 25;
	movevars.staminarecovery	= 19;
	movevars.standablenormal	= 0.7f;
	movevars.groundtracedist	= 2;
	movevars.stepheight			= 18;
	movevars.snaptoground		= true;
	movevars.groundquadrants	= true;
	movevars.slide				= false;
	movevars.bumpcount			= 8;
	movevars.watersinkspeed		= 60;
	movevars.ladderdampen		= 0.2f;
	movevars.ladderangle		= -0.707f;
	if (number == PMSRC_NEWAHOP)
	{	/* Patch 3045: as mode_ahop.cfg has them */
		movevars.ticrate			= 0.015f;
		movevars.gravity			= 600;
		movevars.accelerate			= 10;
		movevars.airaccelerate		= 10;
		movevars.stopspeed			= 100;
		movevars.maxspeed			= 190;
		movevars.walkspeed			= 1.68421053f;
		movevars.walkkeyspeed		= 0.789473684f;
		movevars.jumpvelocity		= 160;
		movevars.fixslopes			= 3;
		movevars.standheight		= 72;
		movevars.duckheight			= 36;
		movevars.duckviewheight		= 28;
		movevars.viewscale			= 1;
		movevars.duckspeed			= 0.33333333f;
		movevars.stamina			= 0;
	}
	if (number == PMSRC_NEWHL2)
	{	/* as SV_ApplyMovementProfile has them for hl2-post */
		movevars.profilekind		= PMPROFILE_HL2POST;
		movevars.ticrate			= 0.015f;
		movevars.gravity			= 600;
		movevars.accelerate			= 10;
		movevars.airaccelerate		= 10;
		movevars.stopspeed			= 100;
		movevars.maxspeed			= 190;
		movevars.walkspeed			= 0;
		movevars.jumpvelocity		= 160;
		movevars.fixslopes			= 0;
		movevars.fixrampbugs		= 0;
		movevars.snaptoground		= false;
		movevars.groundquadrants	= false;
		movevars.bumpcount			= 4;
		movevars.standheight		= 72;
		movevars.duckheight			= 36;
		movevars.duckviewheight		= 28;
		movevars.viewscale			= 1;
		movevars.duckspeed			= 0.333f;
		movevars.stamina			= 0;
	}
	if (number == PMSRC_NEWREST)
	{	/* default.cfg, which every map without a set of its own has */
		movevars.ticrate			= 0.015f;
		movevars.airaccelerate		= 150;
		movevars.maxspeed			= 260;
		movevars.stamina			= 0;
	}
	if (number == PMSRC_NEWTRICK)
	{	/* as cfg/maps has them for the three maps */
		movevars.accelerate			= 10;
		movevars.stopspeed			= 100;
		movevars.maxspeed			= 260;
		movevars.fixslopes			= 2.5f;
		movevars.stamina			= 0;
	}
}

#define PT_NEWNUMBERS	(PMSRC_VERSION - PMSRC_OLDMOVER)

/* An empty world, a player at 0 0 0 in the air, and the settings of a number */
static void PT_Player (int number)
{
	memset(&pmove, 0, sizeof(pmove));
	pmove.skipent = -1;
	pmove.pm_type = PM_NORMAL;
	pmove.surfacefriction = 1;
	VectorSet(pmove.player_mins, -16, -16, 0);
	VectorSet(pmove.player_maxs, 16, 16, 62);

	memset(&movevars, 0, sizeof(movevars));
	movevars.physicsmode = PHYSMODE_SOURCE;
	movevars.sourceversion = number;
	movevars.gravity = 800;
	movevars.entgravity = 1;
	movevars.friction = 4;
	movevars.stopspeed = 75;
	movevars.accelerate = 5;
	movevars.maxairspeed = 30;
	movevars.standheight = 62;
	movevars.fixslopes = 2;
	movevars.fixrampbugs = 2;
	movevars.ladders = 1;
	PMPlayer_TestSettings(number);
}

static physent_t *PT_Box (float x0, float y0, float z0, float x1, float y1, float z1)
{
	physent_t *pe = &pmove.physents[pmove.numphysent];

	memset(pe, 0, sizeof(*pe));
	VectorSet(pe->mins, x0, y0, z0);
	VectorSet(pe->maxs, x1, y1, z1);
	pe->info = pmove.numphysent++;
	return pe;
}

static void PT_Floor (void)
{
	PT_Box(-4096, -4096, -64, 4096, 4096, 0);
	VectorSet(pmove.origin, 0, 0, 0.03125f);
	pmove.onground = true;
}

static void PT_Command (int ms)
{
	pmove.cmd.msec = ms;
	PMPlayer_Command(1);
}


/* ------------------------------------------------------------------------------------------------- one command */

static void PT_Ticks (void)
{
	static const int want[6] = {0, 1, 1, 0, 1, 1};	/* 10 ms at a time, ticks of 15 */
	vec3_t place, speed;
	int i, wrong = 0, n;

	PT_Player(PMSRC_NEWSURF);
	PT_Floor();
	for (i = 0; i < 60; i++)
	{
		PT_Command(10);
		wrong += pmove.ticksrun != want[i % 6];
	}
	PMPlayer_Check("ticks: 10 ms commands, 15 ms ticks", wrong, 0, 0);
	PMPlayer_Check("ticks: how long one was", pmove.tickused, 0.015f, 0);
	pmove.msec_carry = 0;
	PT_Command(250);
	PMPlayer_Check("ticks: never more than 8", pmove.ticksrun, 8, 0);
	PMPlayer_Check("ticks: and the rest is dropped", pmove.msec_carry, 0, 0);

	for (n = PMSRC_OLDMOVER+1; n <= PMSRC_VERSION; n++)
	{	/* three ticks in one command, or one in each of three */
		const int ms = n == PMSRC_NEWBHOP ? 10 : 15;
		PT_Player(n);
		PT_Floor();
		VectorSet(pmove.velocity, 200, 90, 0);
		pmove.cmd.forwardmove = 450;
		pmove.cmd.sidemove = -450;
		pmove.cmd.buttons = BUTTON_JUMP;
		movevars.ticrate = ms * 0.001f;
		PT_Command(3*ms);
		PMPlayer_Check(va("%i: three ticks in one command", n), pmove.ticksrun, 3, 0);
		VectorCopy(pmove.origin, place);
		VectorCopy(pmove.velocity, speed);
		VectorClear(pmove.origin);
		pmove.origin[2] = 0.03125f;
		PT_Player(n);
		PT_Floor();
		VectorSet(pmove.velocity, 200, 90, 0);
		movevars.ticrate = ms * 0.001f;
		for (i = 0; i < 3; i++)
		{
			pmove.cmd.forwardmove = 450;
			pmove.cmd.sidemove = -450;
			pmove.cmd.buttons = BUTTON_JUMP;
			PT_Command(ms);
		}
		PMPlayer_Check(va("%i: the same as in three commands", n), VectorCompare(place, pmove.origin) && VectorCompare(speed, pmove.velocity) && place[2] > 5, 1, 0);
	}
}

/* What Battle and Bomb do to a player who was hit: for a while a top speed of 0.01, so that the keys do nothing while he
 * flies or slides on, and a push between two commands that takes him off the floor. Only a top speed of exactly 0 means
 * "the usual one". */
static void PT_Dizzy (void)
{
	int i, k;

	for (k = 0; k < 2; k++)
	{
		PT_Player(PMSRC_NEWREST);
		movevars.maxspeed = k ? 0 : 0.01f;
		VectorSet(pmove.velocity, 300, 0, 75);
		pmove.cmd.sidemove = -450;
		for (i = 0; i < 20; i++)
			PT_Command(15);
		PMPlayer_Check(k ? "top speed 0 is the usual one: the keys steer" : "dizzy in the air: the keys do not steer", fabs(pmove.velocity[1]) > 1, k, 0);
		PMPlayer_Check("and the speed ahead stays", pmove.velocity[0], 300, 0);
	}

	PT_Player(PMSRC_NEWREST);
	PT_Floor();
	movevars.maxspeed = 0.01f;
	VectorSet(pmove.velocity, 300, 0, 0);
	pmove.cmd.forwardmove = 450;
	PT_Command(15);
	PMPlayer_Check("dizzy on the floor: friction as usual, no push from the keys", pmove.velocity[0], 300*(1 - 4*0.015f), 0.02f);
	VectorSet(pmove.velocity, 290, 0, 75*4);
	PT_Command(15);
	PMPlayer_Check("pushed between two commands: off the floor at once", pmove.onground, 0, 0);
	PMPlayer_Check("and without friction", pmove.velocity[0], 290, 0.02f);
	for (i = 0; i < 200 && !pmove.onground; i++)
		PT_Command(15);
	PMPlayer_Check("and down again", pmove.onground, 1, 0);
}

/* The walk key and the sprint of the new ahop, held and let go on a level floor: the speed after 1.5 s of each. */
static void PT_Walk (void)
{
	static const struct
	{
		int buttons;
		float want;
		const char *what;
	} steps[] = {
		{0, 190, "running"}, {BUTTON_WALK, 150, "walk key"}, {BUTTON_WALK|BUTTON_SPEED, 150, "a sprint pressed while walking"},
		{BUTTON_SPEED, 190, "is used up"}, {0, 190, "all let go"}, {BUTTON_SPEED, 320, "sprint"},
		{BUTTON_SPEED|BUTTON_WALK, 320, "walk key while sprinting"}, {BUTTON_WALK, 150, "sprint let go"},
		{BUTTON_WALK|BUTTON_DUCK, 190/3.0f, "crouched"}, {BUTTON_WALK, 150, "and up again"}, {0, 190, "walk key let go"},
		{BUTTON_SPEED|BUTTON_WALK, 320, "both at once"}};
	vec3_t place;
	int i, k, n;

	PT_Player(PMSRC_NEWAHOP);
	PT_Floor();
	pmove.physents[0].mins[0] = -65536;
	pmove.physents[0].maxs[0] = 65536;
	pmove.cmd.forwardmove = 450;
	for (i = 0; i < countof(steps); i++)
	{
		pmove.cmd.buttons = steps[i].buttons;
		for (k = 0; k < 100; k++)
			PT_Command(15);
		PMPlayer_Check(va("walk key: %s", steps[i].what), sqrt(pmove.velocity[0]*pmove.velocity[0] + pmove.velocity[1]*pmove.velocity[1]), steps[i].want, 0.01f);
		if (!(steps[i].buttons & BUTTON_DUCK))
			PMPlayer_Check("walk key: what the HUD is told", PMMover_TopSpeed(pmove.movekeys), steps[i].want, 0.01f);
	}
	for (i = 0; i < 3; i++)
	{	/* a jump from a standstill: the push, half of the top speed (sprint: a tenth) */
		static const int keys[3] = {0, BUTTON_WALK, BUTTON_SPEED};
		static const float want[3] = {190*0.5f, 150*0.5f, 320*0.1f};
		VectorClear(pmove.velocity);
		pmove.cmd.forwardmove = 0;
		pmove.cmd.buttons = 0;
		for (k = 0; k < 100; k++)
			PT_Command(15);
		pmove.cmd.forwardmove = 450;
		pmove.cmd.buttons = keys[i]|BUTTON_JUMP;
		PT_Command(15);
		PMPlayer_Check(va("walk key: speed after a standing jump, buttons %i", keys[i]), sqrt(pmove.velocity[0]*pmove.velocity[0] + pmove.velocity[1]*pmove.velocity[1]), want[i], 0.01f);
		pmove.cmd.forwardmove = 0;
		pmove.cmd.buttons = 0;
		for (k = 0; k < 100 && !pmove.onground; k++)
			PT_Command(15);
	}
	pmove.cmd.forwardmove = 450;
	pmove.cmd.buttons = BUTTON_WALK|BUTTON_JUMP;
	PT_Command(15);
	pmove.cmd.buttons = BUTTON_WALK|BUTTON_DUCK;
	for (i = 0, k = 0; k < 20; k++)
	{
		PT_Command(15);
		i += (pmove.movekeys & PMKEYS_WALKON) && !pmove.onground;
	}
	PMPlayer_Check("walk key: in the air also crouched", i, 20, 0);

	for (i = 0; i < 3; i++)
	{	/* and how much one tick of a key pulls there */
		static const int keys[3] = {0, BUTTON_WALK, BUTTON_SPEED};
		static const float pull[3] = {28.5f, 22.5f, 30};
		PT_Player(PMSRC_NEWAHOP);
		pmove.velocity[2] = -100;
		pmove.cmd.sidemove = 450;
		pmove.cmd.buttons = keys[i];
		PT_Command(15);
		PMPlayer_Check(va("walk key: pull of a key in the air, buttons %i", keys[i]), fabs(pmove.velocity[1]), pull[i], 0.001f);
	}

	PT_Player(PMSRC_NEWAHOP);
	PT_Floor();
	pmove.cmd.forwardmove = 450;
	pmove.cmd.buttons = BUTTON_WALK;
	pmove.momlimit = PMLIM_WALK;
	PT_Command(15);
	PMPlayer_Check("walk key: not where the map forbids it", pmove.movekeys & PMKEYS_WALKON, 0, 0);

	PMPlayer_Check("walk key: in a recording", PMMover_PackButtons(BUTTON_JUMP|BUTTON_DUCK|BUTTON_SPEED|BUTTON_WALK|BUTTON_ATTACK), 15, 0);
	PMPlayer_Check("walk key: and out of it", PMMover_UnpackButtons(8), BUTTON_WALK, 0);
	for (n = PMSRC_OLDMOVER; n <= PMSRC_VERSION; n++)
	{	/* nobody else knows the key, whatever the setting says */
		if (!PMSRC_KNOWN(n) || n == PMSRC_NEWAHOP)
			continue;
		for (k = 0; k < 2; k++)
		{
			PT_Player(n);
			PT_Floor();
			movevars.walkkeyspeed = 0.5f;
			pmove.cmd.forwardmove = 450;
			pmove.cmd.buttons = k ? BUTTON_WALK : 0;
			for (i = 0; i < 40; i++)
				PT_Command(15);
			if (!k)
				VectorCopy(pmove.origin, place);
		}
		PMPlayer_Check(va("walk key: nothing in %i", n), VectorCompare(place, pmove.origin) && !pmove.movekeys, 1, 0);
		PMPlayer_Check(va("walk key: not recorded in %i", n), PMMover_PackButtons(BUTTON_SPEED|BUTTON_WALK), 4, 0);
	}
}

/* pm_fixrampbugs 2 must reach the sweeps of every new number, HL2's excepted, whose profile has it at 0. */
static void PT_Sweeps (qboolean running, int runs, float setting, int profile)
{
	int n;

	for (n = PMSRC_OLDMOVER+1; n <= PMSRC_VERSION; n++)
	{
		PT_Player(n);
		PT_Floor();
		pmp->sweeps = 0;
		PT_Command(15);
		PMPlayer_Check(va("%i sweeps with the player's own brush test", n), !!(pmp->sweeps & PMSWEEP_BRUSH), n != PMSRC_NEWHL2, 0);
		PMPlayer_Check(va("%i sweeps by the newest rules for props", n), !!(pmp->sweeps & PMSWEEP_NEWEST), 1, 0);
		PMPlayer_Check(va("%i leaves nobody else its sweeps", n), bih_sourceclip || bih_phybrushes || bih_phyfix || bih_vphys ||
			bih_vphysmdl || bih_oldwind || bih_oldbevel || bih_oldscale, 0, 0);
	}
	if (running && PMSRC_IS_NEW(runs) && !PM_ProfileHL2(profile))
		PMPlayer_Check("this map has pm_fixrampbugs 2", setting, 2, 0);
}

static void PT_Numbers (void)
{
	PMPlayer_Check("numbers: the older movement is gone", PMSRC_KNOWN(PMSRC_OLDMOVER) || PMSRC_KNOWN(18) || PMSRC_KNOWN(0), 0, 0);
	PMPlayer_Check("numbers: the new ones are", PMSRC_KNOWN(PMSRC_OLDMOVER+1) && PMSRC_KNOWN(PMSRC_VERSION), 1, 0);
	PMPlayer_Check("numbers: one on trial is", PMSRC_KNOWN(PMSRC_TRIAL_BASE+18), 1, 0);
	PMPlayer_Check("numbers: both Surf trials are known and distinct", PMSRC_KNOWN(1024) && PMSRC_KNOWN(1026) &&
		PMSRC_TRIAL_LIP == 1026 && PMSRC_IS_TRIAL(PMSRC_TRIAL_LIP) && PMSRC_PLAY(1024) == 24 && PMSRC_PLAY(1026) == 24, 1, 0);
	PMPlayer_Check("numbers: others are not", PMSRC_KNOWN(PMSRC_VERSION+1) || PMSRC_KNOWN(PMSRC_TRIAL_BASE+PMSRC_NEWBHOP) || PMSRC_KNOWN(PMSRC_TRIAL_OLDMARK+18), 0, 0);
	PT_Player(18);
	PT_Floor();
	VectorSet(pmove.velocity, 200, 0, 0);
	PT_Command(45);
	PMPlayer_Check("numbers: one that is missing moves nobody", !pmove.ticksrun && pmove.origin[0] == 0, 1, 0);
}

/* A worker thread's notes stay with it */
static void PT_Threads (void)
{
	const pmplayer_t before = *pmp;
	void *own = BZ_Malloc(PMPlayer_ThreadStateSize());

	pmp->box_warned = true;
	pmp->surfed = false;
	PMPlayer_WatchContacts(false);
	PMPlayer_ThreadStateCopy(own);
	PMPlayer_ThreadState(own);
	PMPlayer_Check("thread: knows what was said already", pmp->box_warned, 1, 0);
	PMPlayer_WatchContacts(true);
	PMPlayer_NoteWall();
	PMPlayer_NoteSurfing();
	PMPlayer_Check("thread: has its own notes", PMPlayer_MetWall() && pmp->surfed, 1, 0);
	PMPlayer_ThreadState(NULL);
	PMPlayer_Check("thread: and the main one has not", PMPlayer_MetWall() || pmp->surfed || pmp->contacts_asked, 0, 0);
	BZ_Free(own);
	*pmp = before;
}


/* ----------------------------------------------------------------------------------------- the box and the eye */

static void PT_Posture (void)
{
	static const vec3_t tall[2] = {{-16, -16, 0}, {16, 16, 62}}, low[2] = {{-16, -16, 0}, {16, 16, 45}}, odd[2] = {{-16, -16, 0}, {16, 16, 54}},
		gstall[2] = {{-16, -16, -36}, {16, 16, 36}}, gslow[2] = {{-16, -16, -18}, {16, 16, 18}};
	pmsourcestate_t s;
	int warned = pmp->box_warned;

	PT_Player(PMSRC_NEWSURF);
	PMPlayer_Check("box: tall", PMPlayer_TallBox(), 62, 0);
	PMPlayer_Check("box: low", PMPlayer_LowBox(), 45, 0);
	movevars.standheight = movevars.duckheight = 0;
	PMPlayer_Check("box: nothing set is 62", PMPlayer_TallBox(), 62, 0);
	PMPlayer_Check("box: and 45", PMPlayer_LowBox(), 45, 0);

	PT_Player(PMSRC_NEWSURF);
	PT_Floor();
	VectorSet(pmove.player_mins, -20, -20, -16);	/* what a model set after the size makes of it */
	VectorSet(pmove.player_maxs, 20, 20, 16);
	pmp->box_warned = true;
	PT_Command(5);
	pmp->box_warned = warned;
	PMPlayer_Check("box: begins at the feet", pmove.player_mins[2], 0, 0);
	PMPlayer_Check("box: as high as set", pmove.player_maxs[2], 62, 0);
	PMPlayer_Check("box: as wide as the game has it", pmove.player_maxs[0] - pmove.player_mins[1], 40, 0);
	pmove.ducked = true;
	pmove.oldbuttons = pmove.cmd.buttons = BUTTON_DUCK;
	PT_Command(5);
	PMPlayer_Check("box: low for who is down", pmove.player_maxs[2], 45, 0);

	/* the client takes the posture from the server's box */
	memset(&s, 0, sizeof(s));
	s.ducking = true;
	s.ducktime = 700;
	PMPlayer_FollowServer(&s, tall[0], tall[1], 64);
	PMPlayer_Check("server: same posture, nothing changed", !s.ducked && s.ducking && s.ducktime == 700, 1, 0);
	PMPlayer_FollowServer(&s, odd[0], odd[1], 64);
	PMPlayer_Check("server: a box of another height says nothing", !s.ducked && s.ducking && s.ducktime == 700, 1, 0);
	PMPlayer_FollowServer(&s, low[0], low[1], 47);
	PMPlayer_Check("server: put down, so down here too", s.ducked && !s.ducking && !s.ducktime, 1, 0);
	s.oldbuttons = BUTTON_DUCK;
	PMPlayer_FollowServer(&s, tall[0], tall[1], 55);
	PMPlayer_Check("server: still on its way down, wait", s.ducked, 1, 0);
	PMPlayer_FollowServer(&s, tall[0], tall[1], 64);
	PMPlayer_Check("server: put up although the key is held", s.ducked, 0, 0);
	s.ducked = true;
	s.oldbuttons = 0;
	PMPlayer_FollowServer(&s, tall[0], tall[1], 55);
	PMPlayer_Check("server: tall and no key, so up", s.ducked, 0, 0);
	movevars.physicsmode = PHYSMODE_AG;
	PMPlayer_FollowServer(&s, tall[0], tall[1], 28);
	PMPlayer_FollowServer(&s, gslow[0], gslow[1], 12);
	PMPlayer_Check("server: GoldSrc, down", s.ducked, 1, 0);
	PMPlayer_FollowServer(&s, low[0], low[1], 28);
	PMPlayer_Check("server: GoldSrc, a box of Source says nothing", s.ducked, 1, 0);
	PMPlayer_FollowServer(&s, gstall[0], gstall[1], 28);
	PMPlayer_Check("server: GoldSrc, up", s.ducked, 0, 0);
}

static void PT_Eye (void)
{
	float ceiling, feet;
	int n, i, wrong = 0;
	physent_t *roof;

	for (n = PMSRC_OLDMOVER+1; n <= PMSRC_VERSION; n++)
	{
		PT_Player(n);
		PT_Floor();
		PT_Command(15);
		PMPlayer_Check(va("%i eye: standing", n), pmove.viewheight, 64, 0);
		PMPlayer_Check(va("%i eye: by the posture alone", n), PMPlayer_PostureEye(), 64, 0);
		ceiling = PMPlayer_TallBox() + 1;
		roof = PT_Box(-128, -128, ceiling, 128, 128, ceiling + 32);
		PT_Command(15);
		PMPlayer_Check(va("%i eye: 12 below a low ceiling", n), pmove.viewheight, ceiling - 12, 0.1f);
		PMPlayer_Check(va("%i eye: the box and the place stay", n), pmove.player_maxs[2] == PMPlayer_TallBox() && pmove.origin[2] == 0.03125f, 1, 0);
		PMPlayer_Check(va("%i eye: the posture does not see it", n), PMPlayer_PostureEye(), 64, 0);
		roof->nonsolid = true;
		PT_Command(15);
		PMPlayer_Check(va("%i eye: a ceiling that is not solid", n), pmove.viewheight, 64, 0);
		roof->nonsolid = false;
		pmove.pm_type = PM_SPECTATOR;
		PT_Command(15);
		PMPlayer_Check(va("%i eye: who flies minds no ceiling", n), pmove.viewheight, 64, 0);
	}
	/* the picture: the feet are drawn smoothly over stairs, the ceiling does not move */
	for (i = -15; i <= 6; i++)
	{
		feet = i * 0.25f;
		wrong += fabs(feet + PMPlayer_DrawnEye(64, 56, feet) - 56) > 0.00001f;
	}
	PMPlayer_Check("drawn eye: stays below the ceiling", wrong, 0, 0);
	PMPlayer_Check("drawn eye: as high as usual further down", PMPlayer_DrawnEye(64, 56, -16), 64, 0);
	PMPlayer_Check("drawn eye: never below the feet", PMPlayer_DrawnEye(64, 56, 256), 0, 0);
}


/* --------------------------------------------------------------------------------------- what others want to know */

static trace_t PT_Face (int ent, float x, float z, float dist)
{
	trace_t tr;

	memset(&tr, 0, sizeof(tr));
	tr.fraction = 0.5f;
	tr.entnum = ent;
	VectorSet(tr.plane.normal, x, 0, z);
	tr.plane.dist = dist;
	VectorSet(tr.endpos, 12, 0, 0);
	return tr;
}

static int PT_Met (const trace_t *first, const trace_t *second)
{
	vec3_t normal, point;
	float distance;

	PMPlayer_WatchContacts(true);
	if (first)
		PMPlayer_NoteContact(first);
	if (second)
		PMPlayer_NoteContact(second);
	return PMPlayer_Contact(normal, &distance, point);
}

static void PT_Observers (void)
{
	const trace_t face = PT_Face(0, 0.8660254f, 0.5f, 32), entity = PT_Face(1, 0.8660254f, 0.5f, 32), nobody = PT_Face(2, 0.8660254f, 0.5f, 32),
		beside = PT_Face(0, 0.8660254f, 0.5f, 33), endless = PT_Face(0, 0.8660254f, 0.5f, HUGE_VALF), none = PT_Face(0, 0, 0, 32), wall = PT_Face(0, 1, 0, 32);
	const vec3_t fast = {-400, 0, 0}, stopped = {0, 0, 0}, turned = {0, 380, 0}, slow = {-150, 0, 0};
	const vec3_t run = {1600, 0, 0}, ramp = {700, 0, 1400}, launch = {0, 45, 730}, hit = {0, 70, -35};
	vec3_t normal, point;
	float distance;
	int n, kind;

	PT_Player(PMSRC_NEWSURF);
	PT_Box(-1, -1, -1, 1, 1, 1);
	PT_Box(-1, -1, -1, 1, 1, 1);
	PMPlayer_WatchContacts(false);
	PMPlayer_NoteContact(&face);
	PMPlayer_Check("contact: not asked", PMPlayer_Contact(normal, &distance, point), PMCONTACT_NONE, 0);
	PMPlayer_Check("contact: nothing met", PT_Met(NULL, NULL), PMCONTACT_NONE, 0);
	PMPlayer_WatchContacts(true);
	PMPlayer_NoteContact(&face);
	PMPlayer_NoteWall();
	PMPlayer_Check("contact: a wall as well", PMPlayer_MetWall(), 1, 0);
	kind = PMPlayer_Contact(normal, &distance, point);
	PMPlayer_Check("contact: the map", kind, PMCONTACT_WORLD, 0);
	PMPlayer_Check("contact: its face", normal[2] == 0.5f && distance == 32 && point[0] == 12, 1, 0);
	kind = PMPlayer_Contact(normal, &distance, point);
	PMPlayer_Check("contact: asked once only", kind || PMPlayer_MetWall() || normal[2] || distance || point[0], 0, 0);
	PMPlayer_Check("contact: an entity", PT_Met(&entity, NULL), PMCONTACT_ENTITY, 0);
	PMPlayer_Check("contact: the same face twice", PT_Met(&face, &face), PMCONTACT_WORLD, 0);
	PMPlayer_Check("contact: two faces", PT_Met(&face, &beside), PMCONTACT_UNCLEAR, 0);
	PMPlayer_Check("contact: the map and an entity", PT_Met(&face, &entity), PMCONTACT_UNCLEAR, 0);
	PMPlayer_Check("contact: an entity that is not there", PT_Met(&nobody, NULL), PMCONTACT_UNCLEAR, 0);
	PMPlayer_Check("contact: a face without end", PT_Met(&endless, NULL), PMCONTACT_UNCLEAR, 0);
	PMPlayer_Check("contact: no face", PT_Met(&none, &face), PMCONTACT_UNCLEAR, 0);
	PMPlayer_WatchContacts(true);
	PMPlayer_NoteUnclear();
	PMPlayer_NoteContact(&face);
	PMPlayer_Check("contact: after being freed", PMPlayer_Contact(normal, &distance, point), PMCONTACT_UNCLEAR, 0);
	PMPlayer_WatchContacts(true);
	PMPlayer_NoteContact(&face);
	PMPlayer_NoteTick();
	PMPlayer_Check("contact: of an earlier tick", PMPlayer_Contact(normal, &distance, point), PMCONTACT_NONE, 0);

	pmove.rampoff = 0.2f;
	PMPlayer_NoteRamp(&face, fast);
	PMPlayer_Check("ramp: boarded", pmove.boardcount == 1 && pmove.rampcontact && !pmove.rampoff && pmove.boardvelocity[0] == -400 && pmove.boardnormal[2] == 0.5f, 1, 0);
	pmove.rampoff = 0.015f;
	PMPlayer_NoteRamp(&wall, stopped);
	PMPlayer_Check("ramp: riding on is no new board", pmove.boardcount == 1 && pmove.rampnormal[0] == 1 && pmove.boardnormal[2] == 0.5f, 1, 0);

	PMPlayer_NoteKnock(&wall, fast, stopped);
	PMPlayer_Check("knock: nobody asks", pmove.qp_crash_loss, 0, 0);
	pmove.qp_crash_track = true;
	PMPlayer_NoteKnock(&wall, slow, stopped);
	PMPlayer_Check("knock: too slow", pmove.qp_crash_loss, 0, 0);
	PMPlayer_NoteKnock(&face, fast, stopped);
	PMPlayer_Check("knock: a slope is no wall", pmove.qp_crash_loss, 0, 0);
	PMPlayer_NoteKnock(&wall, fast, stopped);
	PMPlayer_Check("knock: how hard", pmove.qp_crash_loss, 400, 0);
	pmove.qp_crash_loss = 500;
	PMPlayer_NoteKnock(&wall, fast, stopped);
	PMPlayer_Check("knock: the hardest one counts", pmove.qp_crash_loss, 500, 0);
	PMPlayer_Check("crash: turned aside keeps the speed", PMPlayer_Crashed(fast, turned), 0, 0);
	PMPlayer_Check("crash: up a ramp keeps the speed", PMPlayer_Crashed(run, ramp), 0, 0);
	PMPlayer_Check("crash: up and still fast", PMPlayer_Crashed(run, launch), 0, 0);
	PMPlayer_Check("crash: a wall takes it", PMPlayer_Crashed(run, hit), 1, 0);

	for (n = PMSRC_OLDMOVER+1; n <= PMSRC_VERSION; n++)
	{
		int i, answer = 0;
		for (i = 0; i < 4; i++)
		{	/* a changed gravity in the air; the usual one; a changed one on the floor; one nobody asks about */
			PT_Player(n);
			PT_Floor();
			if (i != 2)
			{
				pmove.origin[2] = 500;
				pmove.onground = false;
			}
			movevars.entgravity = i == 1 ? 1 : 0.5f;
			PMPlayer_WatchGravity(i != 3);
			PT_Command(15);
			answer |= PMPlayer_GravityMattered() << i;
		}
		PMPlayer_Check(va("%i gravity: only a changed one, in the air", n), answer, 1, 0);
		PMPlayer_Check(va("%i gravity: and only until it was asked", n), PMPlayer_GravityMattered(), 0, 0);
	}
}


/* ----------------------------------------------------------------------------------- the player's sweeps, single boxes */

static void PT_Boxes (void)
{
	static const int numbers[] = {18, 23, 24, PMSRC_NEWBHOP, PMSRC_NEWSURF, PMSRC_NEWAHOP, PMSRC_NEWTRICK, PMSRC_NEWHL2, PMSRC_NEWREST, PMSRC_EXACTSURF};
	vec3_t up = {0, 0, 16};
	physent_t *door, *sheet;
	trace_t tr;
	int i;

	for (i = 0; i < countof(numbers); i++)
	{	/* two faces at the same distance: the map's counts, except on a map with a linked door */
		PT_Player(numbers[i]);
		PT_Box(-128, -128, 68, 128, 128, 100);
		PT_Box(-128, -128, 68, 128, 128, 100);
		PMPlayer_Check(va("%i sweep: a tie is the map's", numbers[i]), PM_PlayerTrace(pmove.origin, up, MASK_PLAYERSOLID).entnum, numbers[i] == 23, 0);
		door = PT_Box(-1, -1, -1, 1, 1, 1);
		door->nonsolid = true;
		door->isportal = 1;
		if (numbers[i] >= 23)
			PMPlayer_Check(va("%i sweep: with a linked door the entity's", numbers[i]), PM_PlayerTrace(pmove.origin, up, MASK_PLAYERSOLID).entnum, 1, 0);
		/* a thin sheet with a player in it, solid and not */
		PT_Player(numbers[i]);
		sheet = PT_Box(-136, -2, -18, 136, 2, 18);
		VectorSet(sheet->origin, 3638, -6200, 10047);
		VectorSet(pmove.origin, 3709.8f, -6198.3f, 10030);
		tr = PM_PlayerTrace(pmove.origin, pmove.origin, MASK_PLAYERSOLID);
		PMPlayer_Check(va("%i sweep: held in a sheet", numbers[i]), tr.startsolid || tr.allsolid, 1, 0);
		sheet->nonsolid = true;
		tr = PM_PlayerTrace(pmove.origin, pmove.origin, MASK_PLAYERSOLID);
		PMPlayer_Check(va("%i sweep: not by one that is not solid", numbers[i]), !tr.startsolid && !tr.allsolid && tr.fraction == 1, 1, 0);
	}
	/* the mark a slide leaves on its entity */
	PMPlayer_Check ("slide skin -32 (no keys)", PMSLIDE_FLAGS_FROM_SKIN(-32), PMSLIDE_ACTIVE, 0);
	PMPlayer_Check ("slide skin -31 (stayonslide)", PMSLIDE_FLAGS_FROM_SKIN(-31), PMSLIDE_ACTIVE|PMSLIDE_STAYON, 0);
	PMPlayer_Check ("slide skin -30 (allowjump)", PMSLIDE_FLAGS_FROM_SKIN(-30), PMSLIDE_ACTIVE|PMSLIDE_ALLOWJUMP, 0);
	PMPlayer_Check ("slide skin -28 (disablegravity)", PMSLIDE_FLAGS_FROM_SKIN(-28), PMSLIDE_ACTIVE|PMSLIDE_NOGRAVITY, 0);
	PMPlayer_Check ("slide skin -25 (all three)", PMSLIDE_FLAGS_FROM_SKIN(-25), PMSLIDE_ACTIVE|7, 0);
	PMPlayer_Check ("skin -24 is not a slide", PMSLIDE_FLAGS_FROM_SKIN(-24), 0, 0);
	PMPlayer_Check ("skin -33 is not a slide", PMSLIDE_FLAGS_FROM_SKIN(-33), 0, 0);
	PMPlayer_Check ("ladder skin -16 is not a slide", PMSLIDE_FLAGS_FROM_SKIN(-16), 0, 0);
	PMPlayer_Check ("skin 0 is not a slide", PMSLIDE_FLAGS_FROM_SKIN(0), 0, 0);
}

/* Behind a map's door without room: a brush hangs down in front of the upper part of the opening. */
static void PT_Doors (void)
{
	static const struct {const char *name; float height, slab, x, z, wantx, wantz; int ok;} t[] =
	{
		{"with room",				45, 6688, 8148, 6600, 8148, 6600, 1},
		{"head in the brush",		45, 6688, 8148, 6661.5f, 8166.531f, 6642.969f, 1},
		{"standing",				62, 6688, 8240, 6640, 8218.274f, 6625.969f, 1},
		{"no room in the middle",	45, 6650, 8148, 6661.5f, 8148, 6661.5f, 0},
	};
	physent_t *door;
	vec3_t place, middle;
	int i, k;

	for (i = 0; i < countof(t); i++)
	{
		PT_Player(PMSRC_NEWSURF);
		pmove.player_maxs[2] = t[i].height;
		PT_Box(0, 0, 0, 64, 64, 64);
		PT_Box(7168, -5152, t[i].slab, 9216, -224, 6752);
		for (k = 0; k < 2; k++)
		{	/* the door gone through and the one one comes out of, whose own opening must not stop the sweep */
			door = PT_Box(-1, -1, -1, 1, 1, 1);
			door->isportal = 1;
			door->portalhalf[0] = door->portalhalf[1] = 88;
			VectorSet(door->origin, 5056, -16088, -13992);
			VectorSet(door->angles, 0, 90, 0);
			VectorSet(door->portaltransform[0], 8192, -232, 6640);
			VectorSet(door->portaltransform[1], 0, -1, 0);
			VectorSet(door->portaltransform[2], -1, 0, 0);
			VectorSet(door->portaltransform[3], 0, 0, 1);
		}
		VectorSet(door->origin, 8192, -232, 6640);
		VectorSet(door->angles, 0, 270, 0);
		VectorSet(place, t[i].x, -232, t[i].z);
		VectorSet(middle, 0, 0, t[i].height * 0.5f);
		PMPlayer_Check(va("door, %s: room", t[i].name), PM_DoorExitRoom(&pmove.physents[2], place, middle), t[i].ok, 0);
		PMPlayer_Check(va("door, %s: sideways", t[i].name), place[0], t[i].wantx, 0.002);
		PMPlayer_Check(va("door, %s: along the way", t[i].name), place[1], -232, 0);
		PMPlayer_Check(va("door, %s: up", t[i].name), place[2], t[i].wantz, 0.002);
	}

	/* what stands behind the door counts for a command that starts near it, in the new movements only */
	VectorSet(pmove.origin, 5056, -15745, -13992);
	PMPlayer_Check("door: what is behind it counts", PM_DoorExitBox(&pmove.physents[2], place, middle), 1, 0);
	PMPlayer_Check("door: as far as this", middle[2], 6640 + 88 + 256, 0);
	pmove.origin[1] = -15743;
	PMPlayer_Check("door: not from far away", PM_DoorExitBox(&pmove.physents[2], place, middle), 0, 0);
	pmove.origin[1] = -16000;
	movevars.sourceversion = PMSRC_OLDMOVER;
	PMPlayer_Check("door: not in the older movement", PM_DoorExitBox(&pmove.physents[2], place, middle), 0, 0);
}


/* ------------------------------------------------------------------------------------- the HUD's strafe help */

/* What the HUD (sh_strafe.qc) and the TAS guide call the best turn, asked of the new movement itself. */
static float PT_Gain (float speed, float up, float yaw, qboolean onground)
{
	const vec3_t velocity = {speed, 0, up};
	pmsourcestate_t s;

	memset(&s, 0, sizeof(s));
	s.surfacefriction = 1;
	return sqrt(PMMover_SpeedAfter(&s, velocity, onground, 450, 0, 0, yaw)) - speed;
}

/* The square of the speed after one tick along a face, keys towards "heading": what the HUD's search looks through */
static double PT_AlongFace (const vec3_t n, const vec3_t v, float heading, float most, float fall)
{
	const double w[2] = {cos(heading), sin(heading)};
	const double add = min(movevars.maxairspeed - (v[0]*w[0] + v[1]*w[1]), most), wn = w[0]*n[0] + w[1]*n[1];
	double u[3], sq = 0;
	int k;

	for (k = 0; k < 3; k++)
	{
		u[k] = v[k] - fall * ((k == 2) - n[k]*n[2]) + (add > 0 && k < 2 ? add * w[k] : 0);
		sq += u[k] * u[k];
	}
	return add > 0 ? sq - add*add*wn*wn : sq;
}

static void PT_StrafeHelp (void)
{
	mover_rules_t rules;
	static const float speeds[3] = {150, 250, 400}, gains[3] = {9.7500f, 3.4728f, -12.1863f};
	const vec3_t n = {0.8f, 0, 0.6f}, v = {0, 1000, 0};
	const float turn = 328 * (2*M_PI/65536), keep = 1 - 4*0.015f;
	float push, after, side, most, fall, span, mid, low, h;
	double best = 0, found = 0;
	vec3_t hit, along;
	int i, k;

	PT_Player(PMSRC_NEWSURF);
	movevars.maxspeed = 250;
	push = movevars.accelerate * movevars.ticrate * movevars.maxspeed;
	for (i = 0; i < 3; i++)
	{	/* on the floor: as far aside as the push can still be used up */
		after = speeds[i] * keep;
		h = acos(min(1, (movevars.maxspeed - push) / after)) * 180/M_PI;
		PMPlayer_Check(va("strafe help: best on the floor at %g", speeds[i]), PT_Gain(speeds[i], 0, h, true), gains[i], 0.003f);
	}
	PMPlayer_Check("strafe help: straight aside is wrong there", PT_Gain(250, 0, 90, true), -14.2532f, 0.003f);
	PMPlayer_Check("strafe help: and right in the air", PT_Gain(1000, -100, 90, false), sqrt(1000*1000 + 30*30) - 1000, 0.001f);

	/* turning at an even rate on the floor ends at this speed, whatever sv_accelerate is */
	for (i = 0; i < 3; i++)
	{
		PT_Player(PMSRC_NEWSURF);
		PT_Floor();
		movevars.accelerate = i == 0 ? 5 : i == 1 ? 150 : 10000;
		pmove.velocity[0] = 260;
		pmove.cmd.forwardmove = 450;
		for (k = 0; k < 4000; k++)
		{
			pmove.angles[YAW] = (short)(k * 328) * (360/65536.0f);
			PT_Command(15);
		}
		side = keep * 260 * sin(turn) / (1 - keep * cos(turn));
		PMPlayer_Check(va("strafe help: prestrafe, accelerate %g", movevars.accelerate), sqrt(pmove.velocity[0]*pmove.velocity[0] + pmove.velocity[1]*pmove.velocity[1]),
			sqrt(260*260 + side*side), 0.05f);
	}

	/* on a ramp: the sum the HUD works with is what the movement does, and its search finds the best of it */
	PT_Player(PMSRC_NEWSURF);
	fall = movevars.gravity * movevars.ticrate;
	most = movevars.airaccelerate * 250 * movevars.ticrate;
	VectorSet(hit, 30, 1000, -fall);
	memset(&rules, 0, sizeof(rules));
	Mover_Deflect(hit, n, along, &rules);
	PMPlayer_Check("strafe help: the sum for a ramp", sqrt(PT_AlongFace(n, v, 0, most, fall)), VectorLength(along), 0.001f);
	for (i = 0; i < 36000; i++)
		best = max(best, PT_AlongFace(n, v, i * (2*M_PI/36000), most, fall));
	PMPlayer_Check("strafe help: the best on that ramp", sqrt(best) - 1000, 0.435862f, 0.0005f);
	span = 2*M_PI/72;
	for (mid = 0, i = 0; i < 72; i++)
		if (PT_AlongFace(n, v, i*span, most, fall) > found)
			found = PT_AlongFace(n, v, mid = i*span, most, fall);
	for (k = 0; k < 2; k++)
	{
		low = mid - span;
		span /= 6;
		for (i = 0; i <= 12; i++)
			if (PT_AlongFace(n, v, low + i*span, most, fall) > found)
				found = PT_AlongFace(n, v, mid = low + i*span, most, fall);
	}
	PMPlayer_Check("strafe help: the search finds it", sqrt(best) - sqrt(found), 0, 0.002f);
}


/* --------------------------------------------------------------------------------------------- the stored state */

static void PT_Stored (void)
{
	pmsourcestate_t a, b;
	size_t i, wrong = 0;

	/* every byte that goes in has to come out, also of a field somebody adds later to one of the two only */
	memset(&a, 0x15, sizeof(a));
	memset(&b, 0x2a, sizeof(b));
	PMPlayer_Restore(&a);
	PMPlayer_Store(&b);
	for (i = 0; i < sizeof(a); i++)
		wrong += ((qbyte*)&a)[i] != ((qbyte*)&b)[i];
	PMPlayer_Check("stored state: in and out again", wrong, 0, 0);
}

#ifdef HAVE_SERVER
static void PT_StoredText (void)
{
	pmsourcestate_t state, parsed;
	char text[1024];
	const char *base = "surfacefriction=1 ducktime=0 ducking=0 ducked=0 msec_carry=0 oldbuttons=0 stamina=0 rampoff=0 boardcount=0 rampcontact=0 srcladder=0 ladnx=0 ladny=0 ladnz=0 landticks=7";

	PT_Player(PMSRC_NEWSURF);
	memset(&state, 0, sizeof(state));
	state.surfacefriction = 1;
	state.waterjumpremaining = 2;	/* climbing out of the water */
	state.waterjumpdir[0] = 50;
	PMPlayer_Check("assist text: write", SV_PMStateText(&state, text, sizeof(text)) > 0, 1, 0);
	PMPlayer_Check("assist text: parse", SV_PMStateParse(text, &parsed), 1, 0);
	PMPlayer_Check("assist text: has all state", SV_PMStateHasWater(text), 1, 0);
	PMPlayer_Check("assist text: timer roundtrip", parsed.waterjumpremaining, 2, 0);
	PMPlayer_Check("assist text: push roundtrip", parsed.waterjumpdir[0], 50, 0);
	PMPlayer_Check("old state remains readable", SV_PMStateParse(base, &parsed), 1, 0);
	PMPlayer_Check("old state has no assist", parsed.waterjumpremaining, 0, 0);
	PMPlayer_Check("old state not exact at v11", SV_PMStateHasWater(base), 0, 0);
	PMPlayer_Check("partial assist refused", SV_PMStateParse(va("%s wjtime=1", base), &parsed), 0, 0);
	PMPlayer_Check("bad timer refused", SV_PMStateParse(va("%s wjtime=3 wjx=0 wjy=0", base), &parsed), 0, 0);
	PMPlayer_Check("nonnumeric push refused", SV_PMStateParse(va("%s wjtime=1 wjx=bad wjy=0", base), &parsed), 0, 0);
	PMPlayer_Check("infinite push refused", SV_PMStateParse(va("%s wjtime=1 wjx=inf wjy=0", base), &parsed), 0, 0);
	PMPlayer_Check("NaN timer refused", SV_PMStateParse(va("%s wjtime=nan wjx=0 wjy=0", base), &parsed), 0, 0);
	{	/* Patch 3045: the new ahop's keys and legs, in a state's text and in the word to the client */
		static const float rates[] = {0.015f, 0.01f, 0.0078125f};
		const int oldversion = movevars.sourceversion, oldmode = movevars.physicsmode, oldprofile = movevars.profilekind;
		const float oldslopes = movevars.fixslopes, oldrate = movevars.ticrate;
		int r, bad = 0, kept = 0;
		PMPlayer_Check("keys text: nothing to say, nothing said", !strstr(text, "mvkeys") && !parsed.movekeys && !parsed.movelegs, 1, 0);
		PMPlayer_Check("keys text: a state from before reads as 0", SV_PMStateParse(base, &parsed) && !parsed.movekeys && !parsed.movelegs, 1, 0);
		state.movekeys = PMKEYS_FORWARD | PMKEYS_JUMPED | 1<<PMKEYS_MEMORY;
		state.movelegs = 502.187469f;
		PMPlayer_Check("keys text: write", SV_PMStateText(&state, text, sizeof(text)) > 0, 1, 0);
		PMPlayer_Check("keys text: read back exactly", SV_PMStateParse(text, &parsed) && parsed.movekeys == state.movekeys && parsed.movelegs == state.movelegs, 1, 0);
		state.movekeys = 0;
		state.movelegs = 0;
		PMPlayer_Check("keys text: one without the other refused", SV_PMStateParse(va("%s mvkeys=1", base), &parsed), 0, 0);
		PMPlayer_Check("keys text: a bit too many refused", SV_PMStateParse(va("%s mvkeys=2048 mvlegs=0", base), &parsed), 0, 0);
		PMPlayer_Check("keys text: half a bit refused", SV_PMStateParse(va("%s mvkeys=1.5 mvlegs=0", base), &parsed), 0, 0);
		PMPlayer_Check("keys text: NaN refused", SV_PMStateParse(va("%s mvkeys=1 mvlegs=nan", base), &parsed), 0, 0);
		PMPlayer_Check("keys text: too long refused", SV_PMStateParse(va("%s mvkeys=1 mvlegs=1001", base), &parsed), 0, 0);
		movevars.physicsmode = PHYSMODE_SOURCE;
		movevars.profilekind = PMPROFILE_NONE;
		movevars.fixslopes = 3;
		movevars.sourceversion = PMSRC_OLDMOVER;
		PMPlayer_Check("the old mover has none", PMMover_KeysToWire(PMKEYS_ALL, 300), 0, 0);
		movevars.sourceversion = PMSRC_NEWAHOP;
		for (r = 0; r < countof(rates); r++)
		{
			float legs = 510;
			movevars.ticrate = rates[r];
			for (; legs > 0.01f; legs -= rates[r]*1000)
			{
				const int wire = PMMover_KeysToWire(PMKEYS_LEFT, legs);
				int keys = 0;
				float same = legs, other = 0;
				PMMover_KeysFromWire(wire, &keys, &same);
				PMMover_KeysFromWire(wire, &keys, &other);
				bad += keys != PMKEYS_LEFT || wire != PMMover_KeysToWire(PMKEYS_LEFT, other);
				kept += same != legs;
			}
		}
		PMPlayer_Check("to the client: the same ticks at every rate", bad, 0, 0);
		PMPlayer_Check("to the client: what agrees keeps its bits", kept, 0, 0);
		movevars.fixslopes = 2;
		PMPlayer_Check("no other kind of play has any", PMMover_KeyRules(), 0, 0);
		movevars.sourceversion = oldversion;	movevars.physicsmode = oldmode;	movevars.profilekind = oldprofile;
		movevars.fixslopes = oldslopes;	movevars.ticrate = oldrate;
	}
	{
		char source[1024], ag[1024];
		state.waterjumpremaining = 0; state.agwaterjump = false;
		SV_PMStateText(&state, source, sizeof(source));
		state.agwaterjump = true;
		SV_PMStateTextForModel(&state, PHYSMODE_SOURCE, ag, sizeof(ag));
		PMPlayer_Check("AG state: Source bytes unchanged", !strcmp(source, ag), 1, 0);
		PMPlayer_Check("AG state: Source wrapper accepts Source", SV_PMStateParseForModel(source, PHYSMODE_SOURCE, &parsed), 1, 0);
		PMPlayer_Check("AG state: Source lookalike not marker", SV_PMStateParseForModel(va("%s xagwaterjump=1", source), PHYSMODE_SOURCE, &parsed), 1, 0);
		SV_PMStateTextForModel(&state, PHYSMODE_AG, ag, sizeof(ag));
		PMPlayer_Check("AG state: Source wrapper refuses AG", SV_PMStateParseForModel(ag, PHYSMODE_SOURCE, &parsed), 0, 0);
		PMPlayer_Check("AG state: Source finds marker after lookalike", SV_PMStateParseForModel(va("xagwaterjump=1 %s", ag), PHYSMODE_SOURCE, &parsed), 0, 0);
		PMPlayer_Check("AG state: legacy parser unchanged", SV_PMStateParse(ag, &parsed), 1, 0);
		PMPlayer_Check("AG state: legacy Source no water still accepted", SV_PMStateParseForModel(base, PHYSMODE_SOURCE, &parsed), 1, 0);
		PMPlayer_Check("AG state: missing complete water refused", SV_PMStateParseForModel(va("%s agwaterjump=1", base), PHYSMODE_AG, &parsed), 0, 0);
		PMPlayer_Check("AG state: partial water refused", SV_PMStateParseForModel(va("%s wjtime=0 agwaterjump=1", base), PHYSMODE_AG, &parsed), 0, 0);
		PMPlayer_Check("AG state: malformed water refused", SV_PMStateParseForModel(va("%s wjtime=bad wjx=0 wjy=0 agwaterjump=1", base), PHYSMODE_AG, &parsed), 0, 0);
		PMPlayer_Check("AG state: active zero parse", SV_PMStateParseForModel(ag, PHYSMODE_AG, &parsed), 1, 0);
		PMPlayer_Check("AG state: active zero retained", parsed.agwaterjump && parsed.waterjumpremaining == 0, 1, 0);
		state.agwaterjump = false;
		SV_PMStateTextForModel(&state, PHYSMODE_AG, ag, sizeof(ag));
		PMPlayer_Check("AG state: inactive zero parse", SV_PMStateParseForModel(ag, PHYSMODE_AG, &parsed) && !parsed.agwaterjump, 1, 0);
		state.agwaterjump = true; state.waterjumpremaining = 1.5f;
		SV_PMStateTextForModel(&state, PHYSMODE_AG, ag, sizeof(ag));
		PMPlayer_Check("AG state: positive timer retained", SV_PMStateParseForModel(ag, PHYSMODE_AG, &parsed) && parsed.agwaterjump && parsed.waterjumpremaining == 1.5f, 1, 0);
		PMPlayer_Check("AG state: missing bit refused", SV_PMStateParseForModel(source, PHYSMODE_AG, &parsed), 0, 0);
		PMPlayer_Check("AG state: wrong model refused", SV_PMStateParseForModel(ag, 999, &parsed), 0, 0);
		PMPlayer_Check("AG state: malformed bit refused", SV_PMStateParseForModel(va("%s agwaterjump=2", source), PHYSMODE_AG, &parsed), 0, 0);
	}
}
#endif


/* ---------------------------------------------------------------------------------------------------------- all */

void PMPlayer_SelfTest (void)
{
	playermove_t *savedmove = BZ_Malloc(sizeof(*savedmove));
	const movevars_t savedvars = movevars;
	const pmplayer_t savedplayer = *pmp;
	qboolean running = movevars.physicsmode == PHYSMODE_SOURCE;

#ifdef HAVE_SERVER
	running = running && sv.state == ss_active;
#endif
	*savedmove = pmove;
	PT_Numbers();
	PT_Ticks();
	PT_Dizzy();
	PT_Walk();
	PT_Sweeps(running, savedvars.sourceversion, savedvars.fixrampbugs, savedvars.profilekind);
	PT_Threads();
	PT_Posture();
	PT_Eye();
	PT_Observers();
	PT_Boxes();
	PT_Doors();
	PT_StrafeHelp();
	PT_Stored();
#ifdef HAVE_SERVER
	PMPlayer_Check("numbers: only ordinary movement throughout a counted run", SV_RecSimTrialTest(), 1, 0);
	PT_StoredText();
#endif
	pmove = *savedmove;
	movevars = savedvars;
	*pmp = savedplayer;
	BZ_Free(savedmove);
}
