/*
pm_stamina.h - tiredness from jumping: slower jumps and slower ground movement
Written from measurements in the running game (clean room, 29 Dec 2026).

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation; either version 2 of the License, or (at your option) any later
version. It is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE. See the GNU General Public License for more details.

The pool is the time in milliseconds until the player is fully rested.
Order in one tick: Fall, then either JumpVelocity and AfterJump, or
GroundFactor on the flat speed after friction and before the move keys.

Client and server must get the same bits on different processors, so only
+ - * / and comparisons are used here.
*/
#ifndef PM_STAMINA_H
#define PM_STAMINA_H

#include <math.h>

#define PMSTAMINA_JUMPCOST	25.0f	/* percent weaker right after a jump */
#define PMSTAMINA_RECOVERY	19.0f	/* percentage points that come back per second */
#define PMSTAMINA_GROUNDPOWER	70.0	/* how often per second the ground slowdown applies in full */

/* A product that is rounded on its own. Some compilers join a product and the
   sum after it into one step with other last bits; volatile prevents that. */
static inline double PMStamina_Mul( double a, double b )
{
	volatile double product = a * b;

	return product;
}

/* c[0] + c[1] * x + c[2] * x^2 + ... up to c[last] */
static inline double PMStamina_Series( const double *c, int last, double x )
{
	double sum = c[last];
	int i;

	for( i = last - 1; i >= 0; i-- )
		sum = c[i] + PMStamina_Mul( sum, x );

	return sum;
}

/* base ^ power for a base in 0..1, always the same amount of work.
   Counts how many halvings lead from 1 to the base, multiplies that count by
   the power, and halves 1 that many times. */
static inline double PMStamina_Power( double base, double power )
{
	/* size[i] is 2 ^ step[i] */
	static const double step[9] =
	{
		256.0, 128.0, 64.0, 32.0, 16.0, 8.0, 4.0, 2.0, 1.0
	};
	static const double size[9] =
	{
		1.1579208923731620e77, 3.4028236692093846e38, 18446744073709551616.0,
		4294967296.0, 65536.0, 256.0, 16.0, 4.0, 2.0
	};
	/* 1 / (2n + 1), for the logarithm */
	static const double logterm[8] =
	{
		1.0, 0.33333333333333333333, 0.2, 0.14285714285714285714,
		0.11111111111111111111, 0.090909090909090909091,
		0.076923076923076923077, 0.066666666666666666667
	};
	/* 1 / n!, for the way back */
	static const double expterm[13] =
	{
		1.0, 1.0, 0.5, 0.16666666666666666667, 0.041666666666666666667,
		0.0083333333333333333333, 0.0013888888888888888889,
		1.9841269841269841270e-4, 2.4801587301587301587e-5,
		2.7557319223985890653e-6, 2.7557319223985890653e-7,
		2.5052108385441718775e-8, 2.0876756987868098979e-9
	};
	double halvings = 0.0;
	double scale = 1.0;
	double scaled, ratio;
	int i;

	if( !( power > 0.0 ))
		return 1.0;
	if( !( base > 0.0 ))
		return 0.0;
	if( base >= 1.0 )
		return 1.0;

	/* bring the base close to 1; doubling loses no bits */
	for( i = 0; i < 9; i++ )
	{
		scaled = base * size[i];
		if( scaled < 1.0 )
		{
			base = scaled;
			halvings += step[i];
		}
	}

	if( base < 0.70710678118654752440 )
	{
		base *= 2.0;
		halvings += 1.0;
	}

	/* the part that is not a whole halving; the constant is 2 / ln 2 */
	ratio = ( base - 1.0 ) / ( base + 1.0 );
	halvings -= PMStamina_Mul( ratio * 2.8853900817779268147,
		PMStamina_Series( logterm, 7, ratio * ratio ));
	halvings = PMStamina_Mul( halvings, power );

	/* far below the smallest float */
	if( halvings >= 512.0 )
		return 0.0;

	/* whole halvings first, less than one is left for the series */
	for( i = 0; i < 9; i++ )
	{
		if( halvings >= step[i] )
		{
			halvings -= step[i];
			scale /= size[i];
		}
	}

	/* the constant is -ln 2 */
	return scale * PMStamina_Series( expterm, 12, halvings * -0.69314718055994530942 );
}

/* The pool to calculate with: a negative or not finite one counts as rested. */
static inline float PMStamina_Pool( float pool )
{
	if( isfinite( pool ) && pool > 0.0f )
		return pool;

	return 0.0f;
}

/* Do the rules apply? */
static inline int PMStamina_On( float mode )
{
	return mode != 0.0f;
}

/* The recovery to calculate with; an unusable one is replaced by the default. */
static inline float PMStamina_Recovery( float recovery )
{
	if( isfinite( recovery ) && recovery > 0.0f )
		return recovery;

	return PMSTAMINA_RECOVERY;
}

/* How much weaker the player is, as a share: 0 is rested, can be above 1. */
static inline double PMStamina_Weakness( float recovery, float pool )
{
	pool = PMStamina_Pool( pool );
	if( pool <= 0.0f )
		return 0.0;

	/* milliseconds and percent: 1000 * 100 */
	return (double)pool * (double)PMStamina_Recovery( recovery ) / 100000.0;
}

/* Milliseconds that a jump of this cost needs to recover, 0 if it does not tire. */
static inline double PMStamina_JumpPool( float recovery, float cost )
{
	double pool;

	if( !isfinite( cost ) || cost <= 0.0f )
		return 0.0;

	pool = (double)cost * 1000.0 / (double)PMStamina_Recovery( recovery );

	/* extreme settings must still give a number that fits */
	if( pool > 1000000000.0 )
		pool = 1000000000.0;

	return pool;
}

/* The pool after some time has passed. */
static inline float PMStamina_Fall( float pool, float seconds )
{
	/* volatile: both steps are rounded to a float, each on its own */
	volatile float passed, left;

	pool = PMStamina_Pool( pool );

	/* time that does not run forward changes nothing */
	if( pool <= 0.0f || !( seconds > 0.0f ))
		return pool;

	/* milliseconds first, so that a tick of 0.015 s takes off exactly 15 */
	passed = seconds * 1000.0f;
	left = pool - passed;
	if( !( left > 0.0f ))
		return 0.0f;

	return left;
}

/* Upward speed of a jump; pool is the one from before this jump. */
static inline float PMStamina_JumpVelocity( float mode, float recovery, float pool, float vz )
{
	double weakness;

	if( !PMStamina_On( mode ))
		return vz;

	/* only a real upward speed can get weaker */
	if( !isfinite( vz ) || vz <= 0.0f )
		return vz;

	weakness = PMStamina_Weakness( recovery, pool );
	if( weakness <= 0.0 )
		return vz;

	/* too tired to leave the ground, but never pushed down */
	if( weakness >= 1.0 )
		return 0.0f;

	return (float)( (double)vz * ( 1.0 - weakness ));
}

/* The pool right after a jump: set, not added, even if it was higher. */
static inline float PMStamina_AfterJump( float mode, float recovery, float cost, float pool )
{
	if( !PMStamina_On( mode ))
		return pool;

	/* a jump without a usable cost does not tire */
	if( !isfinite( cost ) || cost <= 0.0f )
		return PMStamina_Pool( pool );

	return (float)PMStamina_JumpPool( recovery, cost );
}

/* Factor for the flat speed in a tick on the ground, the same slowdown per
   second whatever the tick length is. */
static inline float PMStamina_GroundFactor( float mode, float recovery, float pool, float seconds )
{
	double weakness;

	if( !PMStamina_On( mode ) || !( seconds > 0.0f ))
		return 1.0f;

	weakness = PMStamina_Weakness( recovery, pool );
	if( weakness <= 0.0 )
		return 1.0f;
	if( weakness >= 1.0 )
		return 0.0f;

	return (float)PMStamina_Power( 1.0 - weakness, PMSTAMINA_GROUNDPOWER * (double)seconds );
}

/* Are all the numbers and the resulting jump speed finite? Always yes when off. */
static inline int PMStamina_Usable( float mode, float recovery, float cost, float pool, float vz )
{
	if( !PMStamina_On( mode ))
		return 1;

	if( !isfinite( mode ) || !isfinite( recovery ) || !isfinite( cost ))
		return 0;
	if( !isfinite( pool ) || !isfinite( vz ))
		return 0;

	return isfinite( PMStamina_JumpVelocity( mode, recovery, pool, vz )) ? 1 : 0;
}

/* How long one jump tires a rested player, in seconds; for a text line only. */
static inline float PMStamina_Seconds( float recovery, float cost )
{
	return (float)( PMStamina_JumpPool( recovery, cost ) / 1000.0 );
}

#endif /* PM_STAMINA_H */
