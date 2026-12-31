/*
	Posture, ladders and getting out of the water, for the players of the two practice styles.

	Everything here runs once per tick on pmove. PMAg_Crouch switches between the tall and the low
	box, PMAg_Eye tells how high the eye is in that posture and PMAg_CrouchPace how much of the
	movement keys is left in it. PMAg_Climb moves somebody on a ladder. PMAg_BankBegin notices a
	swimmer in front of a bank, and PMAg_BankRise carries them up in the ticks after that.

	Written from a description (clean room, 31 Dec 2026).
	SPDX-License-Identifier: GPL-2.0-or-later
*/

// the crouch clock runs down, in ms
#define PMAG_CROUCH_CLOCK		1000.0f		// at the press of the key
#define PMAG_CROUCH_MSEC		400.0f		// how long the way down takes on the ground
#define PMAG_CROUCH_SHIFT		18.0f		// between the middles of the two boxes with the feet in one place
#define PMAG_CROUCH_MAXLIFT		36			// how far a stuck low box is lifted at most
#define PMAG_CROUCH_PACE		0.333f		// what crouching leaves of the movement keys

#define PMAG_EYE_LOW			12.0f		// above the middle of the low box
#define PMAG_EYE_SUNK			-6.0f		// the same height, seen from the middle of the tall box

#define PMAG_LADDER_REACH		24.0f
#define PMAG_LADDER_FLAT		0.999f		// a normal with this much z belongs to a floor or a ceiling
#define PMAG_LADDER_SPEED		200.0f		// of each direction key
#define PMAG_LADDER_FOOTPUSH	200.0f		// away from the ladder, for somebody who backs off at its foot
#define PMAG_LADDER_THROW		270.0f		// away from the ladder, with the jump key
#define PMAG_LADDER_INSIDE		2			// PM_LadderEntPlane: inside the ladder, no face of its own
#define PMAG_LADDER_TOUCHED		1			// PM_LadderEntPlane: the face was filled in

#define PMAG_BANK_WATERLEVEL	2			// in the water, but with the eye above it
#define PMAG_BANK_MAXSINK		180.0f
#define PMAG_BANK_REACH			24.0f
#define PMAG_BANK_RAYHEIGHT		8.0f		// of the ray that looks for the wall, above the middle
#define PMAG_BANK_UPRIGHT		0.1f		// a wall's normal has less z than this
#define PMAG_BANK_RISE			225.0f
#define PMAG_BANK_PUSH			50.0f		// into the wall, so that they end up on the bank
#define PMAG_BANK_SECONDS		2.0f


/*
	Height of the eye above the middle of the box, from the posture alone.
*/
static float PMAg_Eye(void)
{
	float stand, t;

	if (pmove.ducked)
		return PMAG_EYE_LOW;

	stand = PMAg_StandView();
	if (!pmove.ducking)
		return stand;

	// the share of the time is bent so that the eye starts and stops softly
	t = (PMAG_CROUCH_CLOCK - pmove.ducktime) / PMAG_CROUCH_MSEC;
	t = bound(0.0f, t, 1.0f);
	return stand + (PMAG_EYE_SUNK - stand) * (3.0f * t * t - 2.0f * t * t * t);
}


/*
	The box gets low. On the ground the feet stay in place, in the air the middle does.
*/
static void PMAg_CrouchGoLow(void)
{
	vec3_t place;
	int lift;

	pmove.ducking = false;
	pmove.ducked = true;
	PMAg_Hull();

	if (!pmove.onground)
		return;

	pmove.origin[2] -= PMAG_CROUCH_SHIFT;

	// the lower place may be blocked: take the nearest free one above it, or stay if there is none
	VectorCopy(pmove.origin, place);
	for (lift = 0; lift <= PMAG_CROUCH_MAXLIFT; lift++)
	{
		place[2] = pmove.origin[2] + lift;
		if (PMAg_Clear(place))
		{
			VectorCopy(place, pmove.origin);
			break;
		}
	}

	PMAg_Categorize();
}

/*
	Ends crouching if there is room for it, otherwise nothing changes and the caller tries again
	in the next tick.
	One rule serves both cases on the ground: from the low box the 18 up keep the feet where they
	are, and on the way down, where the box is still tall, they are the lift of a short press.
*/
static void PMAg_CrouchEnd(void)
{
	qboolean waslow = pmove.ducked;
	vec3_t place;

	VectorCopy(pmove.origin, place);
	if (pmove.onground)
		place[2] += PMAG_CROUCH_SHIFT;

	// on some maps each box has walls of its own, so the low one can be stuck where the tall one is free;
	// whoever is low has to fit there with both, and this asks for the low one while it is still on
	if (waslow && !PMAg_Clear(place))
		return;

	// the question about room is always about the present box, so the tall one is put on first
	pmove.ducked = false;
	PMAg_Hull();
	if (!PMAg_Clear(place))
	{
		pmove.ducked = waslow;
		PMAg_Hull();
		return;
	}

	VectorCopy(place, pmove.origin);
	pmove.ducking = false;
	pmove.ducktime = 0;
	PMAg_Categorize();
}

/*
	Crouching and standing up, every tick for everybody, after PMAg_Categorize.
*/
static void PMAg_Crouch(void)
{
	// the dead have no keys, they only get their tall box back
	if (pmove.pm_type == PM_DEAD)
	{
		if (pmove.ducked)
			PMAg_CrouchEnd();
		return;
	}

	if (!(pmove.cmd.buttons & BUTTON_DUCK))
	{
		if (pmove.ducked || pmove.ducking)
			PMAg_CrouchEnd();
		return;
	}

	if (pmove.ducked)
		return;

	// only a fresh press begins the way down, or begins it anew
	if (!(pmove.oldbuttons & BUTTON_DUCK))
	{
		pmove.ducking = true;
		pmove.ducktime = PMAG_CROUCH_CLOCK;
	}
	if (!pmove.ducking)
		return;

	// the way down takes time only for somebody who stands on something
	if (pmove.onground && pmove.ducktime > PMAG_CROUCH_CLOCK - PMAG_CROUCH_MSEC)
		return;

	PMAg_CrouchGoLow();
}


/*
	What crouching leaves of the movement keys. Asked for before PMAg_Crouch, so the posture is
	still the one of the tick before.
*/
static void PMAg_CrouchPace(float *ahead, float *side, float *up)
{
	qboolean slow = pmove.ducked;
	float length, scale;

	// style C is slow from the first tick of the press, not only once the box is low
	if (movevars.profilekind == PMPROFILE_CS16 && pmove.pm_type != PM_DEAD)
	{
		if ((pmove.cmd.buttons & BUTTON_DUCK) || pmove.ducking)
			slow = true;
	}
	if (!slow)
		return;

	// brought down to the top speed first, otherwise big amounts would outweigh the slowness
	length = sqrtf(*ahead * *ahead + *side * *side);
	if (movevars.maxspeed > 0 && length > movevars.maxspeed)
	{
		scale = movevars.maxspeed / length;
		*ahead *= scale;
		*side *= scale;
	}

	*ahead *= PMAG_CROUCH_PACE;
	*side *= PMAG_CROUCH_PACE;
	*up *= PMAG_CROUCH_PACE;
}


/*
	Is there a ladder at the player, for somebody who may use one?
*/
static qboolean PMAg_LadderNear(void)
{
	if (pmove.pm_type != PM_NORMAL)
		return false;
	if (pmove.onladder)
		return true;
	if (PM_PointContents(pmove.origin) & FTECONTENTS_LADDER)
		return true;
	return (PM_ExtraBoxContents(pmove.origin) & FTECONTENTS_LADDER) != 0;
}

/*
	Floors and ceilings have no way up along them, so they are no face to climb.
	The empty normal of somebody in the middle of a ladder passes, and is meant to.
*/
static qboolean PMAg_LadderClimbable(const float *normal)
{
	return fabsf(normal[2]) < PMAG_LADDER_FLAT;
}

/*
	Finds the face to climb. False if there is none, then normal means nothing.
	The face is 0 0 0 for somebody who is so deep in a ladder that the box does not get out of it
	within reach. That is a ladder all the same, only one without a direction.
*/
static qboolean PMAg_LadderFace(vec3_t normal)
{
	vec3_t forward, end;
	trace_t trace;
	int touch;

	// what they look at counts first, be it the ladder or the wall behind it
	AngleVectors(pmove.angles, forward, NULL, NULL);
	VectorMA(pmove.origin, PMAG_LADDER_REACH, forward, end);
	trace = PM_PlayerTrace(pmove.origin, end, MASK_PLAYERSOLID|FTECONTENTS_LADDER);
	if (trace.fraction < 1 && PMAg_LadderClimbable(trace.plane.normal))
	{
		VectorCopy(trace.plane.normal, normal);
		return true;
	}

	// only worlds of this kind let somebody hold on to a ladder while looking away from it
	if (!pmove.physents[0].model || pmove.physents[0].model->fromgame != fg_halflife)
		return false;

	touch = PM_LadderEntPlane(pmove.origin, normal);
	if (touch == PMAG_LADDER_INSIDE && pmove.srcladder)
	{
		// from inside there is no telling which side they came from, so the face kept goes on
		VectorCopy(pmove.srcladdernormal, normal);
	}
	else if (touch != PMAG_LADDER_TOUCHED)
	{
		return false;
	}
	return PMAg_LadderClimbable(normal);
}

/*
	Sets the velocity that the direction keys give on a ladder with this face.
	With the face 0 0 0 nothing points into it or away from it, so the keys simply move them the
	way they look.
*/
static void PMAg_LadderVelocity(vec3_t normal)
{
	vec3_t forward, right, wish, climb, below;
	float speed, away;

	// a key counts fully or not at all, and two of them are not shortened
	speed = min(PMAG_LADDER_SPEED, movevars.maxspeed);
	AngleVectors(pmove.angles, forward, right, NULL);
	VectorClear(wish);
	if (pmove.cmd.forwardmove > 0)
	{
		VectorMA(wish, speed, forward, wish);
	}
	else if (pmove.cmd.forwardmove < 0)
	{
		VectorMA(wish, -speed, forward, wish);
	}
	if (pmove.cmd.sidemove > 0)
	{
		VectorMA(wish, speed, right, wish);
	}
	else if (pmove.cmd.sidemove < 0)
	{
		VectorMA(wish, -speed, right, wish);
	}

	// the steepest way up along the face is straight up without its share through the face
	VectorSet(climb, 0, 0, 1);
	VectorMA(climb, -normal[2], normal, climb);
	VectorNormalize(climb);

	// the share through the face is taken out and comes back as climbing: up for into the face, down for away
	away = DotProduct(wish, normal);
	VectorMA(wish, -away, normal, pmove.velocity);
	VectorMA(pmove.velocity, -away, climb, pmove.velocity);

	// at the foot climbing down leads nowhere, so backing off has to lead away from the ladder
	if (away > 0)
	{
		VectorCopy(pmove.origin, below);
		below[2] += pmove.player_mins[2] - 1;
		if (PM_PointContents(below) & FTECONTENTS_SOLID)
		{
			VectorMA(pmove.velocity, PMAG_LADDER_FOOTPUSH, normal, pmove.velocity);
		}
	}
}

/*
	Moves somebody on a ladder. True if it did, then nothing else may move them in this tick.
*/
static qboolean PMAg_Climb(void)
{
	vec3_t normal;

	if (!PMAg_LadderNear())
	{
		pmove.srcladder = false;
		return false;
	}

	// without a face srcladder stays as it is, the face kept may be needed again
	if (!PMAg_LadderFace(normal))
		return false;

	pmove.srcladder = true;
	VectorCopy(normal, pmove.srcladdernormal);
	pmove.onground = false;

	if (pmove.cmd.buttons & BUTTON_JUMP)
	{
		// in the middle of a ladder there is no way off it, so there they only let go, without any speed
		VectorScale(normal, PMAG_LADDER_THROW, pmove.velocity);
		pmove.srcladder = false;
		pmove.onladder = false;
		pmove.jump_held = true;
	}
	else
	{
		PMAg_LadderVelocity(normal);
	}

	PMAg_Slide();
	return true;
}


/*
	Looks whether a swimmer is in front of a bank they can get onto, and if so starts the lift.
	The moving is left to swimming in this tick and to PMAg_BankRise from the next one on.
*/
static void PMAg_BankBegin(void)
{
	vec3_t ahead, start, end;
	trace_t wall, above;

	if (pmove.waterlevel != PMAG_BANK_WATERLEVEL || pmove.waterjumpremaining != 0)
		return;
	if (pmove.velocity[2] < -PMAG_BANK_MAXSINK)
		return;

	AngleVectors(pmove.angles, ahead, NULL, NULL);
	ahead[2] = 0;
	VectorNormalize(ahead);

	// ahead is level, so only the level velocity counts here; standing still is good enough
	if (DotProduct(pmove.velocity, ahead) < 0)
		return;

	VectorCopy(pmove.origin, start);
	start[2] += PMAG_BANK_RAYHEIGHT;
	VectorMA(start, PMAG_BANK_REACH, ahead, end);
	wall = PMAg_PointTrace(start, end);
	if (wall.fraction >= 1 || fabsf(wall.plane.normal[2]) >= PMAG_BANK_UPRIGHT)
		return;

	// the bank has to end below the top of the box, otherwise it is just a wall
	start[2] = pmove.origin[2] + pmove.player_maxs[2];
	end[2] = start[2];
	above = PMAg_PointTrace(start, end);
	if (above.fraction < 1 || above.startsolid)
		return;

	pmove.velocity[2] = PMAG_BANK_RISE;
	pmove.waterjumpdir[0] = -PMAG_BANK_PUSH * wall.plane.normal[0];
	pmove.waterjumpdir[1] = -PMAG_BANK_PUSH * wall.plane.normal[1];
	pmove.waterjumpremaining = PMAG_BANK_SECONDS;
	pmove.waterjumptime = PMAG_BANK_SECONDS;
	pmove.agwaterjump = true;
	pmove.jump_held = true;
}

/*
	One tick of the lift onto the bank. True if it moved the player.
*/
static qboolean PMAg_BankRise(void)
{
	if (!pmove.agwaterjump)
		return false;

	// the tick in which it ends is still moved by it
	pmove.waterjumpremaining -= pmove.cmd.msec / 1000.0f;
	if (pmove.waterjumpremaining < 0 || pmove.waterlevel == 0)
	{
		pmove.waterjumpremaining = 0;
		pmove.agwaterjump = false;
	}

	// set anew every time, because sliding along the wall takes the push away
	pmove.velocity[0] = pmove.waterjumpdir[0];
	pmove.velocity[1] = pmove.waterjumpdir[1];
	PMAg_Slide();
	return true;
}
