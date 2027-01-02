/*
box_sweep.h: a moving box against one convex brush, for the player's movement

Written from a description (clean room, 30 Dec 2026), based on CM_TraceThroughBrush of Quake III Arena,
Copyright (C) 1999-2005 Id Software, Inc.

This file is free software; you can redistribute it and/or modify it under the terms of the GNU General Public
License as published by the Free Software Foundation; either version 2 of the License, or (at your option) any
later version. It is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the
implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
more details.

How to use it: BoxSweep_Prepare once for a way, then BoxSweep_Brush for each brush near it, always with the same
boxstop_t, which the caller starts with share 1, limit 1, side -1.

Old recordings are replayed and compared, so the results must stay the same to the last bit. Do not reorder the
sums, do not use double, and see the first of the questions at the end about the settings of the compiler.
*/

#ifndef BOX_SWEEP_H
#define BOX_SWEEP_H

#if defined(__cplusplus) || (defined(__STDC_VERSION__) && __STDC_VERSION__ >= 199901L)
#define BOX_INLINE static inline
#elif defined(__GNUC__)
#define BOX_INLINE static __inline__
#elif defined(_MSC_VER)
#define BOX_INLINE static __inline
#else
#define BOX_INLINE static
#endif

typedef struct
{
	float start[3];		/* the middle of the box at the start of the way */
	float end[3];		/* and at its end */
	float half[3];		/* half the size of the box */
} boxway_t;

typedef struct
{
	float share;		/* how much of the way is free, 0 to 1 */
	float limit;		/* what the next brush has to be below, 0 to 1 */
	int side;			/* the side that stops the box, counted from 0; -1: none yet */
} boxstop_t;

enum
{
	BOX_MISSED,			/* the brush does not matter for this way, or another one is nearer */
	BOX_STOPPED,		/* the brush is the nearest so far; replaces boxstop_t */
	BOX_BEGAN_INSIDE,	/* the box starts in the brush and gets out of it */
	BOX_STAYED_INSIDE,	/* the box starts in the brush and ends in it */
	BOX_SEAM			/* a prop's ramp, if another piece of it goes on there: side is the ramp, share where the box leaves it */
};

/*
================
BoxSweep_Prepare

The part that is the same for all brushes. The box of a player is not even around its origin, so the way is moved
to the middle of the box: then half the size is enough to know how far the box reaches in any direction.
================
*/
BOX_INLINE void BoxSweep_Prepare (boxway_t *way, const float *from, const float *to, const float *mins, const float *maxs)
{
	int i;

	for (i = 0; i < 3; i++)
	{
		float middle = (mins[i] + maxs[i]) * 0.5f;

		way->half[i] = maxs[i] - middle;
		way->start[i] = from[i] + middle;
		way->end[i] = to[i] + middle;
	}
}

/* How exactly the edges of a brush are met. The movement numbers up to 30 have only the first. */
enum
{
	BOX_STANDARD,
	BOX_EXACT,			/* a brush that the box leaves as the move begins is not met */
	BOX_EXACT_PROP		/* and for a piece of a prop: its ramps are met where the box stops in front of them */
};

/*
================
BoxSweep_Brush

The brush grows by the box and the box becomes a point. The point is in the brush while it is behind all sides, so
the box hits if it is behind the last side it comes in through before it leaves through the first one.

side (brush, number) gives the normal (length 1, pointing out of the brush) and the distance as four floats.
================
*/
BOX_INLINE int BoxSweep_Brush (const boxway_t *way, const void *brush, int numsides,
	const float *(*side) (const void *brush, int number), boxstop_t *stop, int mode)
{
	const float keep_off = 0.03125f;	/* the box stops 1/32 before a side, so that rounding does not put it inside */
	const float never_in = -10000.0f;	/* low enough that a box which already touches a side still counts as coming in */
	float last_in = never_in;			/* the largest stopping share, this is what brushes are compared by */
	float first_out = 1.0f;				/* the smallest leaving share */
	float face_contact = -1.0f;			/* below every real contact, so the first side is always taken */
	float face_stopping = 0.0f;
	int face = -1;						/* the side that is touched last, it need not be the one that gave last_in */
	int began_outside = 0;
	int ended_outside = 0;
	int i;

	if (numsides <= 0)
	{
		return BOX_MISSED;
	}

	for (i = 0; i < numsides; i++)
	{
		const float *plane = side (brush, i);
		float nx = plane[0];
		float ny = plane[1];
		float nz = plane[2];
		float ax, ay, az;
		float reach, grown;
		float along_start, along_end;
		float gap_start, gap_end;

		/* a zero may keep its minus sign here, that changes no comparison and no share below */
		ax = nx < 0.0f ? -nx : nx;
		ay = ny < 0.0f ? -ny : ny;
		az = nz < 0.0f ? -nz : nz;

		reach = way->half[0] * ax + way->half[1] * ay + way->half[2] * az;
		grown = plane[3] + reach;

		along_start = way->start[0] * nx + way->start[1] * ny + way->start[2] * nz;
		along_end = way->end[0] * nx + way->end[1] * ny + way->end[2] * nz;
		gap_start = along_start - grown;
		gap_end = along_end - grown;

		if (gap_start > 0.0f)
		{
			float across, contact, stopping;

			/* One side that is never passed is enough to be clear of the whole brush; most brushes end here. But the place
			 * 1/32 before a prop's ramp can be reached in this tick and the ramp itself only in the next: that is a hit too.
			 * It has to be a real approach, not two nearly equal gaps of a way along the ramp. */
			if (gap_end > 0.0f && !(mode == BOX_EXACT_PROP && nz >= 0.1f && nz < 0.7f &&
				gap_end < keep_off && gap_end < gap_start * 0.5f))
			{
				return BOX_MISSED;
			}

			began_outside = 1;

			/* above 0: only one gap is above 0, or the second is less than half of the first */
			across = gap_start - gap_end;
			contact = gap_start / across;
			stopping = (gap_start - keep_off) / across;

			/* stopping stays below 0 if it is: the box is then nearer than 1/32 already, and that has to win later */
			if (stopping > last_in)
			{
				last_in = stopping;
			}

			/* with a very slow approach the stopping share is small although the side is touched last,
			   so the face is chosen by the contact; at an edge the earlier side stays */
			if (contact > face_contact)
			{
				face_contact = contact;
				face_stopping = stopping;
				face = i;
			}
		}
		else if (gap_end > 0.0f)
		{
			float leaving = (gap_start + keep_off) / (gap_start - gap_end);

			/* the only place where an end in front of a side has to be noted: the other case has returned above */
			ended_outside = 1;

			if (leaving < first_out)
			{
				first_out = leaving;
			}
		}
	}

	/* stop is left alone here: what to do with a box that is stuck is for the caller to decide */
	if (!began_outside)
	{
		return ended_outside ? BOX_BEGAN_INSIDE : BOX_STAYED_INSIDE;
	}

	/* A contact that is over before the move begins is none. Where the box leaves a prop's edge in this tick, the place 1/32
	 * before the ramp is not enough: the ramp must still be there. A contact that exists already may go on only if the caller
	 * finds another piece of the prop there. */
	if (mode != BOX_STANDARD && first_out <= 0.0f)
		return BOX_MISSED;
	if (mode == BOX_EXACT_PROP && first_out < 1.0f && face_contact >= first_out)
	{
		if (last_in > never_in && last_in < 0.0f && last_in < stop->limit && face >= 0)
		{
			stop->side = face;
			stop->share = first_out;
			return BOX_SEAM;
		}
		return BOX_MISSED;
	}

	/* last_in is compared as it is, also below 0: a brush that the box touches already takes over from a limit of 0 */
	if (last_in > never_in && last_in < first_out && last_in < stop->limit)
	{
		stop->share = face_stopping < 0.0f ? 0.0f : face_stopping;
		stop->limit = last_in < 0.0f ? 0.0f : last_in;
		stop->side = face;
		return BOX_STOPPED;
	}

	return BOX_MISSED;
}

/*
Questions

1. The description wants nothing that lets a compiler join a product and a sum, the rules say not to force it in the
   code. The header alone cannot promise it: gcc in gnu89 mode joins them by itself if the target has such an
   instruction, also across named floats. So nothing is forced here, and the same bits everywhere need the right
   settings: -ffp-contract=off, no -ffast-math, and on 32-bit x86 SSE instead of the x87 unit (-msse2 -mfpmath=sse).

2. share and limit can come from different sides, and brushes are compared by limit only. So a later brush with a
   smaller limit can put a larger share in place of a smaller one from an earlier brush. Done as described; is it meant?

3. Nothing is said about numbers that are not numbers (NaN) or endless. They are not looked for; a gap that is not a
   number counts as not above 0.

4. As soon as the box has come in through one side and last_in is not below first_out or not below stop->limit, the
   answer can only be BOX_MISSED, and the walk could end there. The description names only one place to leave at once,
   so it is not done.

5. For a compiler that is none of the three named kinds BOX_INLINE is plain static.
*/

#endif /* BOX_SWEEP_H */
