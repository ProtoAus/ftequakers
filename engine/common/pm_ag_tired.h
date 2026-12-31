/*
 * Tired after a jump, in style C.
 *
 * A jump leaves the player tired for a while. As long as that lasts, running on
 * the ground is slower and the next jump is lower. The tiredness is kept as the
 * ms that are left of it (move->stamina). It runs out by itself, tick by tick,
 * and every jump sets it to the full time again. All effects use the same
 * number: the share of the strength that is left.
 *
 * Written from a description (clean room, 31 Dec 2026).
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

// share of the strength that one ms of tiredness takes away (0.019 %)
#define PMAG_TIRED_PER_MS		0.00019f

// tiredness after a jump in ms: makes a jump right after another one 25 % weaker
#define PMAG_TIRED_JUMP_MS		1315.789429f

// a jump may begin with this many times maxspeed ...
#define PMAG_TIRED_FAST_LIMIT	1.2f

// ... and whoever is faster is brought down to this share of that limit
#define PMAG_TIRED_FAST_KEEP	0.8f

// What is left of the strength: 1 when not tired.
float PMAg_TiredShare(const playermove_t *move)
{
	if (move->stamina <= 0)
	{
		return 1.0f;
	}

	return 1.0f - move->stamina * PMAG_TIRED_PER_MS;
}

// Once per tick: the player recovers by the length of the tick.
void PMAg_TiredRest(playermove_t *move)
{
	move->stamina = max(0.0f, move->stamina - move->cmd.msec);
}

// Every tick, dead or alive: tired legs slow down whoever is on the ground.
void PMAg_TiredGround(playermove_t *move)
{
	float share;

	if (!move->onground || move->stamina <= 0)
	{
		return;
	}

	// up and down is left alone, only running gets slower
	share = PMAg_TiredShare(move);
	move->velocity[0] *= share;
	move->velocity[1] *= share;
}

// A jump begins.
static void PMAg_TiredJump(playermove_t *move, const movevars_t *vars, float jumpspeed)
{
	float limit = PMAG_TIRED_FAST_LIMIT * vars->maxspeed;
	float speed = sqrtf(DotProduct(move->velocity, move->velocity));

	// Without a maxspeed there is no limit to measure against.
	// This has to come before the jump speed is set, which must not be shortened.
	if (vars->maxspeed > 0 && speed > limit)
	{
		VectorScale(move->velocity, PMAG_TIRED_FAST_KEEP * limit / speed, move->velocity);
	}

	// The share still belongs to the jump before, so the new tiredness comes last.
	move->velocity[2] = jumpspeed * PMAg_TiredShare(move);
	move->stamina = PMAG_TIRED_JUMP_MS;
}

/*
 * Questions
 * - The type of move->stamina is not given. It is taken to be a float, because
 *   the time after a jump has a fraction.
 * - The description does not say how the share and the shortened speed are rounded.
 *   Both are worked out in single precision, the speed as 0.8 of the limit and not
 *   as 0.96 times maxspeed. The last bit may differ from today's.
 */
