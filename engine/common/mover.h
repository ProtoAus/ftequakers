/* mover.h: shared header of the player mover, with all its types, constants and functions.
 * Written from a description (clean room, 29 Dec 2026).
 *
 * This program is free software; you can redistribute it and/or modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either version 2 of the License, or (at your option) any
 * later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied
 * warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 *
 * Units: length in units, speed in units per second (u/s), time in seconds unless the name ends in _ms,
 * angles in degrees. z is up. Positions of the player are positions of the feet.
 *
 * How it works:
 * - The mover gets a plain struct, changes it, and returns a list of what was touched. It keeps nothing between
 *   calls: no globals, no static variables. Several threads may run it at once, each with its own structs.
 * - Trials work on copies (mover_body_t, each with its own mover_report_t). Only the winner is kept, except for the
 *   list of touched entities, which is joined from all attempts, and for the up or down speed after some stairs,
 *   which comes from the direct attempt, see Mover_Walk.
 * - Asking (Mover_LookDown) and deciding (Mover_Land) are separate.
 * - One function, Mover_Travel, moves the box through the world: in the air, on the floor, in water, on a ladder,
 *   on a slide.
 * - Boards, crash sounds, TAS and the like read the report afterwards. The mover does not know them.
 *
 * The including file must have included the engine's quakedef.h before this one, or define MOVER_STANDALONE.
 * What the description left open is listed at the end of the file under "Decisions made here".
 */

#ifndef MOVER_H
#define MOVER_H

#ifdef __cplusplus
#error "mover.h is for C files only"
#endif

#ifdef MOVER_STANDALONE
/* Stand-ins for the engine's types, so that a test program can do without the engine. stddef.h gives NULL. */
#include <stddef.h>
typedef float vec_t;
typedef vec_t vec3_t[3];
#endif


/* ------------------------------------------------------------------------------------------------------------
 * Constants
 * ------------------------------------------------------------------------------------------------------------ */

/* Room for contacts in one report. */
#define MOVER_MAX_CONTACTS			16

/* Room for touched entities in one report. */
#define MOVER_MAX_TOUCHED			32

/* Value of floor_ent and of hit.ent that means "nothing". 0 is a real entity: the world. */
#define MOVER_NO_ENT				(-1)

/* ticks_since_landing stops counting here. An adapter whose stored form has another highest value translates it. */
#define MOVER_LANDING_TICKS_MAX		32767

/* The keys that really act: pressed and not forbidden by a trigger. "in" is a pointer to a mover_input_t. */
#define MOVER_ACTIVE_KEYS(in)		((in)->keys & ~(in)->forbid)


/* ------------------------------------------------------------------------------------------------------------
 * Enums
 * ------------------------------------------------------------------------------------------------------------ */

/* Keys, as bits. The first three appear in input.keys and in state.held (the speed key there only with
 * rules.speed_key_new_press 1), all of them in input.forbid. state.dropped holds only the four directions.
 * "Only in forbid" below means: never in input.keys or state.held. */
typedef enum
{
	MOVER_KEY_JUMP			= 1,	/* jump */
	MOVER_KEY_CROUCH		= 2,	/* crouch */
	MOVER_KEY_SPEED			= 4,	/* the walk key; rules.speed_key says what it does */
	MOVER_KEY_FORWARD		= 8,	/* only in forbid: takes away a positive input.forward */
	MOVER_KEY_BACK			= 16,	/* only in forbid: takes away a negative input.forward */
	MOVER_KEY_LEFT			= 32,	/* only in forbid: takes away a negative input.side */
	MOVER_KEY_RIGHT			= 64,	/* only in forbid: takes away a positive input.side */
	MOVER_KEY_ALL_MOVES		= 120	/* the four directions together; input.up is never forbidden */
} mover_key_t;

/* Posture. It says where the eye is on its way, not how high the box is: that is state.low_box. */
typedef enum
{
	MOVER_CROUCH_STANDING	= 0,	/* upright; crouch_ms is 0, low_box is 0 */
	MOVER_CROUCH_GOING_DOWN	= 1,	/* on the way down; box tall, or low if the key was pressed again while getting up */
	MOVER_CROUCH_DOWN		= 2,	/* crouched; low_box is 1; crouch_ms is 0, or crouch_up_ms: wants to get up, has no room */
	MOVER_CROUCH_GETTING_UP	= 3		/* on the way up; box low, or tall if the key was let go before the box had changed */
} mover_crouch_t;

/* What sort of player the input is for. */
typedef enum
{
	MOVER_KIND_WALKING		= 0,	/* normal play */
	MOVER_KIND_DEAD			= 1,	/* no keys act, posture stays, a ladder is let go; the body still falls, slides, slows down */
	MOVER_KIND_FROZEN		= 2		/* place, speed and posture stay; the floor is still judged and tired legs still rest */
} mover_kind_t;

/* What a touch on a slope does to the speed. */
typedef enum
{
	MOVER_LANDING_STANDARD	= 0,	/* the usual help on slopes */
	MOVER_LANDING_TRICK		= 1,	/* as standard, but the boost of running up a wedge stays */
	MOVER_LANDING_AHOP		= 2,	/* as standard, but a slope that would throw the player up faster than leave_speed does so:
									 * the player is turned along it and does not land */
	MOVER_LANDING_PLAIN		= 3,	/* no help at all */
	MOVER_LANDING_SURF		= 4		/* as standard, but who touches a gentle uphill slope in flight is turned along it like on
									 * any other face and loses speed (with standard the speed is kept for the landing); a slope
									 * that would throw the player up faster than leave_speed keeps the player from landing there
									 * too; the exact rules come with the descriptions of the floor and the travel file */
} mover_landing_t;

/* Extra speed at take-off, along the flat view. See Mover_TakeOff. */
typedef enum
{
	MOVER_JUMP_PUSH_NONE		= 0,	/* no push */
	MOVER_JUMP_PUSH_LIMITED		= 1,	/* a push up to a limit a little above the top speed; who is faster is corrected */
	MOVER_JUMP_PUSH_UNLIMITED	= 2		/* a push at every jump, whatever the speed */
} mover_jump_push_t;

/* What the walk key does. */
typedef enum
{
	MOVER_SPEED_KEY_SLOWER			= 0,	/* slower than normal */
	MOVER_SPEED_KEY_FASTER			= 1,	/* faster than normal */
	MOVER_SPEED_KEY_FASTER_UPRIGHT	= 2		/* faster than normal, without effect if the tick began with a low box (began_low_box 1) */
} mover_speed_key_t;

/* Answer of Mover_MayJump. If several reasons hold, the lowest number is returned. */
typedef enum
{
	MOVER_JUMP_YES				= 0,	/* the jump may happen */
	MOVER_JUMP_NOT_WALKING		= 1,	/* dead or frozen */
	MOVER_JUMP_NO_KEY			= 2,	/* the jump key is not pressed */
	MOVER_JUMP_FORBIDDEN		= 3,	/* a trigger forbids jumping */
	MOVER_JUMP_NO_FLOOR			= 4,	/* neither on a floor nor on a slide that allows a jump here, see Mover_MayJump */
	MOVER_JUMP_KEY_STILL_HELD	= 5,	/* the key was not released since the last tick, and holding is not allowed */
	MOVER_JUMP_PAUSE			= 6,	/* the pause between jumps is not over */
	MOVER_JUMP_GETTING_UP		= 7		/* on the way up from a crouch with the box still low, or with a tall box and up_from_air 1,
										 * and the rules refuse that */
} mover_jump_answer_t;

/* What fills a point or what was hit, as bits. Several may be set at once, for example a ladder in water. */
typedef enum
{
	MOVER_CONTENTS_NONE		= 0,	/* open space */
	MOVER_CONTENTS_WATER	= 1,	/* water */
	MOVER_CONTENTS_SLIME	= 2,	/* slime */
	MOVER_CONTENTS_LAVA		= 4,	/* lava */
	MOVER_CONTENTS_LADDER	= 8,	/* ladder */
	MOVER_CONTENTS_SOLID	= 16	/* solid */
} mover_contents_t;

/* Flags of slide brushes and slide areas, as bits. 0 = no slide. The last three may be combined in any way, and
 * MOVER_SLIDE_ON is always set with them. */
typedef enum
{
	MOVER_SLIDE_ON			= 1,	/* glide here instead of walking */
	MOVER_SLIDE_HOLD		= 2,	/* the slide also holds the player down on it, see Mover_Settle */
	MOVER_SLIDE_JUMP		= 4,	/* a jump is allowed from a face just below, see Mover_MayJump; not if MOVER_SLIDE_HOLD is set too */
	MOVER_SLIDE_NO_GRAVITY	= 8		/* no share of gravity acts in a tick on this slide */
} mover_slide_flag_t;

/* What is below the feet. With rules.ledge_help 1 a corner of the box may count instead of its middle: if the middle touches a
 * steep slide brush and a corner finds a gentle floor beside it, the kind is that of the corner's face. */
typedef enum
{
	MOVER_FLOOR_NOTHING		= 0,	/* nothing within rules.floor_gap */
	MOVER_FLOOR_STAND		= 1,	/* a face one can stand on */
	MOVER_FLOOR_STEEP		= 2,	/* a face, but too steep to stand on */
	MOVER_FLOOR_SLIDE		= 3		/* a slide brush, gentle or steep (see floor.too_steep); never if rules.slides is 0 */
} mover_floor_kind_t;

/* Which look at the floor is being judged, for Mover_Land. */
typedef enum
{
	MOVER_WHEN_START		= 0,	/* the look at the start of the tick, before the move */
	MOVER_WHEN_END			= 1		/* the look at the end of the tick, after the move */
} mover_when_t;

/* What a sweep is for. The adapter may choose by it which things count as obstacles. */
typedef enum
{
	MOVER_WHY_MOVE			= 0,	/* the real way of the player */
	MOVER_WHY_FLOOR			= 1,	/* looking for a floor below */
	MOVER_WHY_STAIR			= 2,	/* up and down parts of a stair attempt */
	MOVER_WHY_LADDER		= 3,	/* looking for a ladder */
	MOVER_WHY_ROOM			= 4,	/* is there room, for example for a climb out of water */
	MOVER_WHY_WAY_OUT		= 5,	/* looking for a way out of a ramp */
	MOVER_WHY_EYE			= 6		/* looking for a ceiling above the eye; Mover_Eye passes it, and the adapter may use it for eye
									 * sweeps of its own */
} mover_why_t;

/* Where a move takes place, for Mover_Travel. */
typedef enum
{
	MOVER_WHERE_FLOOR		= 0,	/* walking */
	MOVER_WHERE_AIR			= 1,	/* flying or falling, also while climbing out of water */
	MOVER_WHERE_WATER		= 2,	/* swimming */
	MOVER_WHERE_LADDER		= 3,	/* on a ladder */
	MOVER_WHERE_SLIDE		= 4		/* gliding: no help on slopes; a body that got nowhere stands still like everywhere else */
} mover_where_t;

/* Where a contact comes from. */
typedef enum
{
	MOVER_FROM_MOVE			= 0,	/* the plain move */
	MOVER_FROM_STAIR		= 1,	/* the stair attempt, which won */
	MOVER_FROM_WAY_OUT		= 2		/* the way out of a ramp */
} mover_from_t;


/* ------------------------------------------------------------------------------------------------------------
 * The player and the tick
 * ------------------------------------------------------------------------------------------------------------ */

/* The player, carried from tick to tick. Plain data: it may be copied.
 * A fresh state is all zero, except floor_ent = MOVER_NO_ENT, floor_normal = 0 0 1 and grip = 1.
 *
 * Must be stored between ticks: origin, velocity, on_floor, grip, crouch, crouch_ms, low_box, held, tired_ms, on_ladder,
 * ladder_normal, ticks_since_landing, climb_out_s, climb_out_dir, dropped, back_left, speed_on, legs_ms, from_jump, up_from_air.
 * Need not be stored: floor_ent, floor_normal, slide, began_low_box, began_on_floor, began_depth. At the start of a tick they
 * may hold anything (the numbers of entities can change between two commands). The mover must not rely on them before it has
 * written them in the same tick.
 *
 * The three began_ fields say how the tick began. Mover_Tick sets them right after the first look at the floor, before crouch
 * and jump, and does not touch them again until its end. Mover_KeyScale and Mover_Wish go by them, not by the present low_box
 * and on_floor; Mover_Swim goes by began_low_box. Whoever calls these functions from outside a tick (TAS help, tests) sets the
 * three fields first.
 *
 * The game may have cleared on_floor before the tick, for example after a teleport. The mover must cope with that.
 * If the stored form of a climb holds the push itself, the adapter gets climb_out_dir by dividing it by
 * rules.climb_out_flat_speed. */
typedef struct
{
	vec3_t			origin;					/* place of the feet, middle of the box, units */
	vec3_t			velocity;				/* own speed, u/s; does not contain input.carry between ticks */
	int				on_floor;				/* 1 = standing, also at the foot of a ladder or on the bottom of a pool; 0 on a slide */
	int				floor_ent;				/* entity stood on, 0 = the world, MOVER_NO_ENT if on_floor is 0; not stored */
	vec3_t			floor_normal;			/* direction of the last floor or face below, length 1; may be old in the air; not stored */
	float			grip;					/* how strongly the keys pull, 0 to 1; always 1 on a floor; judged by Mover_SetFloor */
	mover_crouch_t	crouch;					/* posture; does not tell the height of the box */
	float			crouch_ms;				/* time left in the change of posture, ms; 0 when standing; when down it is 0, or
											 * crouch_up_ms if the player wants to get up but has no room */
	int				low_box;				/* 1 = the box has the crouched height, 0 = the standing height; see mover_crouch_t */
	unsigned		held;					/* MOVER_KEY_JUMP and _CROUCH as really pressed in the last tick, even if forbidden;
											 * with speed_key_new_press 1 also MOVER_KEY_SPEED */
	float			tired_ms;				/* tired legs, ms; meaning in pm_stamina.h; not touched if rules.tired_mode is 0 */
	int				on_ladder;				/* 1 = the ladder held the player in the last tick */
	vec3_t			ladder_normal;			/* from the ladder towards the player, length 1; only valid if on_ladder is 1 */
	int				ticks_since_landing;	/* 0 in the tick of landing, then +1 per tick, also in the air; has a highest value */
	float			climb_out_s;			/* time left in the climb over a water edge, seconds; 0 = not climbing */
	float			climb_out_dir[2];		/* flat direction (x, y) of that climb, length 1; only valid if climb_out_s > 0 */
	unsigned		dropped;				/* movement keys taken away by a jump and not let go since: MOVER_KEY_FORWARD, _BACK,
											 * _LEFT, _RIGHT; 0 = none */
	int				back_left;				/* ticks for which the back key is still remembered, 0 or more; 0 = not */
	int				speed_on;				/* 1 = the speed key acts; only used with speed_key_new_press 1 */
	float			legs_ms;				/* time left with the legs drawn up after a jump, ms; 0 = not */
	int				from_jump;				/* 1 = in the air since a jump and not landed yet; only used with jump_lifts_legs_ms
											 * above 0 */
	int				up_from_air;			/* 1 = the present MOVER_CROUCH_GETTING_UP began in the air, on a floor close below:
											 * the box is tall already, but a jump is refused as if it was low; only means
											 * something while the posture is GETTING_UP */
	int				slide;					/* MOVER_SLIDE_ flags acting in this tick; for the look at the end only those of the
											 * slide area; set by Mover_Tick, valid only inside it; not stored */
	int				began_low_box;			/* low_box as the tick began; valid only inside a tick; not stored */
	int				began_on_floor;			/* on_floor after the first look at the floor; valid only inside a tick; not stored */
	int				began_depth;			/* depth as the tick began, 0 to 3, see Mover_Depth; valid only inside a tick; not stored */
} mover_state_t;

/* Wishes and circumstances of this tick. The mover never changes it. */
typedef struct
{
	float			forward;				/* wanted speed ahead as sent, u/s; negative = back */
	float			side;					/* wanted speed to the right as sent, u/s; negative = left */
	float			up;						/* wanted speed upwards as sent, u/s; negative = down; has an effect in water only */
	unsigned		keys;					/* pressed keys: MOVER_KEY_JUMP, _CROUCH, _SPEED; read it with MOVER_ACTIVE_KEYS */
	float			view[3];				/* view: 0 = up/down (looking down is positive), 1 = left/right, 2 = tilt; degrees */
	float			carry[3];				/* [0], [1]: speed of the ground or of a booster, u/s, acts on a floor, in the air, on a
											 * slide and in water, not on a ladder and not during a climb out.
											 * [2]: vertical booster; in the air it works like a pull over time, see
											 * Mover_ApplyGravity; in water it is a plain speed for the move, u/s, see Mover_Swim */
	unsigned		forbid;					/* keys a trigger forbids, MOVER_KEY_ bits; the adapter leaves them in keys, forward and
											 * side; every function that reads those takes the forbidden ones out itself */
	float			hop_wait_s;				/* pause between landing and next jump, seconds; 0 = none; see Mover_MayJump */
	int				slide_area;				/* MOVER_SLIDE_ flags of the slide area the player is in, 0 = none; acts in free flight too */
	mover_kind_t	kind;					/* walking, dead or frozen */
} mover_input_t;


/* ------------------------------------------------------------------------------------------------------------
 * The rules
 * ------------------------------------------------------------------------------------------------------------ */

/* The rules of the kind of play. Read only for the mover. The adapter sets every field once per command.
 * There are no hidden defaults: 0 means 0. Where a setting of 0 means something else today (no gravity factor = normal
 * gravity, top speed 0 = the default), the adapter translates it. Switches are 1 = on, 0 = off.
 * A number that a later file needs and does not find here becomes a new field. Only small tolerances that no player can
 * see may stay in the code. */
typedef struct
{
	/* tick and gravity */
	float				tick_s;					/* length of one tick, seconds, above 0 */
	float				gravity;				/* gravity, u/s per second, positive = downwards */
	float				gravity_factor;			/* factor on gravity for this player, 1 = normal, 0 = none */
	int					gravity_parts;			/* equal shares of gravity per tick, 1 or more; the first acts before the move */

	/* speeds */
	float				top_speed;				/* highest speed the keys can ask for, u/s; no limit for the real speed */
	float				axis_speed_max;			/* highest speed per axis, u/s, above 0; maps may set it (up to 10,000) */
	float				ground_accel;			/* acceleration on the ground and in water, share of the wanted speed gained per second */
	float				air_accel;				/* acceleration in the air, share of the wanted speed gained per second */
	float				air_wish_limit;			/* in the air the keys bring the speed in the wanted direction only up to this, u/s */
	float				friction;				/* stopping on the ground and in water, share of the speed lost per second */
	float				stop_speed;				/* below this speed, u/s, friction acts as if the speed were this high */
	float				walk_min_speed;			/* below this speed, u/s, a player on a floor is stopped and not moved, see Mover_Walk;
												 * at depth 2 and 3 it is not asked for */
	float				crouch_speed_share;		/* speed while crouched, as a share of normal speed, 0 to 1 */
	mover_speed_key_t	speed_key;				/* what the walk key does */
	float				speed_key_factor;		/* factor on top_speed while that key acts: below 1 slower, above 1 faster */

	/* grip in the air; on a floor the grip is always 1 */
	float				rising_grip;			/* grip of a player who rises slowly with no face to stand on just below, 0 to 1;
												 * for all others it is 1, see Mover_SetFloor */
	int					keep_air_grip;			/* 1 = a tick in free flight uses the grip judged in the tick before,
												 * 0 = the grip is judged anew at the start of each tick.
												 * Deep water, any slide and the tick after a ladder held the player are not
												 * free flight: there the grip is always judged anew */

	/* box, eye and crouch */
	float				box_width;				/* full width of the box in x and y, units */
	float				height_stand;			/* height of the tall box, units */
	float				height_crouch;			/* height of the low box, units, not above height_stand */
	float				eye_stand;				/* eye above the feet when standing, units; for Mover_Eye and Mover_FindEdge */
	float				eye_crouch;				/* eye above the feet when crouched, units; for Mover_Eye and Mover_FindEdge */
	float				eye_head_room;			/* free space the head needs above the eye, units; 0 = the eye does not mind a low
												 * ceiling; see Mover_Eye */
	float				crouch_feet_up;			/* how far the feet move up when crouching in the air, units, 0 or more */
	float				crouch_down_ms;			/* time to go down, ms, 0 = at once; only on a floor or a slide, in the air always at once */
	float				crouch_up_ms;			/* time to get up, ms, 0 = at once; only on a floor or a slide, in the air always at once */
	int					crouch_sees_props;		/* 1 = nobody is put into something by getting up; 0 = not looked at, as in recordings
											 * from before Patch 3065: fits does not see props made of triangles */
	int					crouch_weakens_air_keys;	/* 1 = crouching weakens the keys in the air too, 0 = on the floor only */

	/* jump */
	float				jump_speed;				/* upward speed of a jump, u/s */
	int					even_jumps;				/* 1 = every jump reaches the same height, however one came to the floor */
	mover_jump_push_t	jump_push;				/* extra speed at take-off: none, limited, unlimited */
	float				jump_push_small;		/* push with the speed key or while crouched, share of the wanted forward speed */
	float				jump_push_large;		/* push otherwise, share of the wanted forward speed; both unused for PUSH_NONE */
	int					no_jump_getting_up;		/* 1 = a jump on the way up from a crouch is refused while the box is still low */
	int					hold_to_jump;			/* 1 = a held key jumps again (pm_autobunny), 0 = it must be released first */
	int					tired_mode;				/* tired legs: 0 = off, other values as pm_stamina, see pm_stamina.h */
	float				tired_jump_cost;		/* cost of a jump, as pm_staminajumpcost; unit in pm_stamina.h */
	float				tired_recovery;			/* recovery, as pm_staminarecovery; unit in pm_stamina.h */

	/* keys and legs at a jump */
	int					jump_drops_keys;		/* 1 = a jump by a player who has stood for a moment takes the pressed movement keys
												 * away until they are let go; 0 = no key is ever taken away and back_key_memory
												 * has no effect either. See Mover_KeysAtJump */
	float				jump_drops_from_speed;	/* below this flat speed, u/s, no key is taken away */
	int					back_key_memory;		/* for so many ticks after it was let go or taken away, the back key still acts in a
												 * jump; 0 = not */
	float				jump_lifts_legs_ms;		/* after a jump the legs stay drawn up for this time, ms, as if the crouch key was
												 * held; 0 = not. See Mover_Crouch */
	int					speed_key_new_press;	/* 1 = the speed key acts only if it was newly pressed while the box was tall;
												 * 0 = it acts whenever it is held. See Mover_KeysBegin */

	/* floor */
	mover_landing_t		landing;				/* what a touch on a slope does to the speed, one of five kinds; the kind of play
												 * Surf uses MOVER_LANDING_SURF, Bhop MOVER_LANDING_STANDARD */
	float				floor_steepness;		/* a face can be stood on if its normal[2] is at least this, 0 to 1 */
	float				floor_gap;				/* how far above a floor still counts as standing, units, above 0 */
	float				leave_speed;			/* upward speed, u/s, above which a floor within reach is not stood on; also the limit
												 * between rising slowly and rising fast for the grip */
	float				step_height;			/* highest stair that is climbed, and deepest drop that is followed, units */
	int					ledge_help;				/* 1 = help with one corner on a ledge, and staying on a floor that drops */
	int					exact;					/* 1 = the view's two axes are rounded and made length 1 before the keys are mixed, and
											 * nothing of a speed into a face is left over from rounding */
	int					check_lip;				/* 1 = check support ahead before landing above a lip without jump */

	/* slides */
	int					slides;					/* 1 = slide brushes and areas work, 0 = all slide flags are ignored */
	float				slide_hold_reach;		/* from how far away a slide that holds pulls the player back, units */

	/* moving the box */
	int					max_contacts;			/* tries in one call of Mover_Travel, 1 to MOVER_MAX_CONTACTS; each attempt of a stair
												 * has its own */
	int					ramp_recovery;			/* 1 = a player who hangs at a seam of a ramp is freed */
	float				free_step;				/* how far the way out of a seam between two ramp pieces may shift the player, units */
	float				free_reach;				/* how far a player who is inside something may be moved to get out, units (Mover_Free) */

	/* water; slowing down and speeding up use friction and ground_accel */
	float				sink_speed;				/* speed of sinking when swimming without keys, u/s, positive = downwards */
	float				water_speed_share;		/* swimming speed as a share of normal speed, 0 to 1 */
	float				water_rise_speed;		/* upward speed with the jump key held in water, u/s */
	float				slime_rise_speed;		/* the same in slime, u/s */
	float				lava_rise_speed;		/* the same in lava, u/s */
	float				climb_out_reach;		/* how far ahead an edge is looked for, units */
	float				climb_out_max_fall;		/* fastest fall at which a climb out still starts, u/s, positive = downwards */
	float				climb_out_speed;		/* upward speed at the start of a climb out, u/s */
	float				climb_out_flat_speed;	/* flat speed of a climb out, u/s; fixed, whatever the speed before; above 0 */
	float				climb_out_time_s;		/* longest time a climb out may take, seconds */

	/* ladder */
	float				ladder_speed;			/* climbing speed, u/s; see Mover_Ladder for what changes it */
	float				ladder_catch_reach;		/* how far away a ladder can be caught, units */
	float				ladder_hold_reach;		/* how far away a ladder still holds a player who is on it already, units */
	float				ladder_dampen;			/* factor on the speed across the ladder while the wish points into it as far as
												 * ladder_angle asks, 0 to 1 (pm_ladderdampen) */
	float				ladder_angle;			/* cosine (pm_ladderangle): how much of the wish must point into the ladder before
												 * sideways climbing is weakened; -1 to 0, -1 = straight into it (usually -0.707) */
	float				ladder_jump_speed;		/* speed away from the ladder when jumping off, u/s */
	float				ladder_crouch_share;	/* factor on the climbing speed while the crouch key is pressed, 0 to 1; the same in
												 * every kind of play (0.34) */

	/* free flight */
	float				fly_speed;				/* speed of the free flight, u/s; see Mover_Fly */
	float				fly_fast_factor;		/* factor on fly_speed while MOVER_KEY_SPEED is pressed */
	float				fly_smooth_s;			/* how softly the free flight starts and stops, seconds; 0 = at once. After this time
												 * about 63 % of a change is done */
} mover_rules_t;


/* ------------------------------------------------------------------------------------------------------------
 * The world
 * ------------------------------------------------------------------------------------------------------------ */

/* The box of the player, measured from the feet. */
typedef struct
{
	float			mins[3];				/* lowest corner, units; [2] is 0 */
	float			maxs[3];				/* highest corner, units; [2] is the height */
} mover_box_t;

/* The part of the player that a trial copies. A losing copy is thrown away, nothing has to be undone. Only Mover_Walk may take
 * the up or down speed from it first. */
typedef struct
{
	vec3_t			origin;					/* place of the feet, units */
	vec3_t			velocity;				/* speed of this move, u/s; contains the carry while the move is going on */
	float			carry[3];				/* the carry that was added to velocity, u/s; 0 0 0 if none was added; a door turns it like
											 * the velocity; whoever added the carry always takes this off after the move, also from
											 * a velocity that has become 0 0 0 */
	float			view[3];				/* view, degrees, as in mover_input_t; only a door changes it */
	mover_box_t		box;					/* box for the whole move */
} mover_body_t;

/* One collision answer. If nothing was hit: share 1, normal 0 0 0, plane_dist 0, ent MOVER_NO_ENT, contents 0, slide 0. */
typedef struct
{
	float			share;					/* how much of the way was free, 0 to 1; 1 = nothing hit; 0 if stayed_inside */
	float			end[3];					/* place of the feet at the end of the free way, units; safe to stand at if not inside */
	float			normal[3];				/* direction of the face hit, length 1, away from it; may be 0 0 0 if began_inside */
	float			plane_dist;				/* distance of the face along normal, units; only for telling two faces apart */
	int				ent;					/* entity hit, 0 = the world, MOVER_NO_ENT = nothing */
	int				contents;				/* MOVER_CONTENTS_ bits of what was hit */
	int				slide;					/* MOVER_SLIDE_ flags of the slide brush hit, 0 = no slide; ignore it if rules.slides is 0 */
	int				began_inside;			/* 1 = the box was in something solid at the start */
	int				stayed_inside;			/* 1 = the box was in something solid all the way; then began_inside is 1 too */
} mover_hit_t;

/* What is below the feet. Filled by Mover_LookDown. */
typedef struct
{
	mover_floor_kind_t	kind;				/* nothing, floor, too steep, slide */
	int					too_steep;			/* 1 = the face is too steep to stand on; filled for a slide brush too; 0 if nothing */
	float				distance;			/* from the feet down to the face, units, 0 to floor_gap; floor_gap if nothing */
	mover_hit_t			hit;				/* the answer of the world; for MOVER_FLOOR_NOTHING it says "nothing hit" */
} mover_floor_t;

/* What the mover may ask. All four functions must be set. They must give the same answer to the same question
 * during one tick, and must be safe to call from the thread that runs the mover. */
typedef struct
{
	/* For the adapter only. The mover hands it on and never looks at it. May be NULL. One per thread if it holds changing data. */
	void	*ctx;

	/* Moves a box from one place of the feet to another and fills all of out. why is a mover_why_t. from and to may
	 * be equal: then it only tells whether the box is inside something. Passes no door. Changes nothing. */
	void	(*sweep) (void *ctx, const vec3_t from, const vec3_t to, const mover_box_t *box, int why, mover_hit_t *out);

	/* As sweep with MOVER_WHY_MOVE from body->origin, but the body may pass a door, at most one per call.
	 * Returns 1 if it did: place, speed, carry and view of the body are then those behind the door, and out->share is the
	 * part of the way used up to the door; the rest of out is as for "nothing hit". The rest of the way is up to the caller.
	 * Returns 0 if not: the body is unchanged and out is the answer of a sweep. */
	int		(*through) (void *ctx, mover_body_t *body, const vec3_t to, mover_hit_t *out);

	/* What fills this point: MOVER_CONTENTS_ bits, 0 = open space. */
	int		(*contents) (void *ctx, const vec3_t point);

	/* 1 if the box has room with the feet at this place, 0 if it touches the inside of something solid. */
	int		(*fits) (void *ctx, const vec3_t at, const mover_box_t *box);
} mover_world_t;


/* ------------------------------------------------------------------------------------------------------------
 * The report
 * ------------------------------------------------------------------------------------------------------------ */

/* One contact. */
typedef struct
{
	mover_hit_t		hit;					/* what was touched, and where */
	float			before[3];				/* speed just before the touch, u/s, with the carry of the move */
	float			after[3];				/* speed just after the touch, u/s, with the carry of the move */
	mover_from_t	from;					/* plain move, stair or way out */
} mover_contact_t;

/* What happened in this tick. Filled with zeros it is an empty report. Mover_Tick clears it; all other functions
 * only add to it. Facts are 1 = yes, 0 = no, unless the comment says otherwise. landed, jumped and left_floor are written
 * as soon as they happen. */
typedef struct
{
	mover_contact_t	contact[MOVER_MAX_CONTACTS];	/* contacts of the winning attempts only, in order; valid below contact_count */
	int				contact_count;			/* number of valid contacts, 0 to MOVER_MAX_CONTACTS */
	int				contacts_lost;			/* contacts that had an effect but found no room in the list, normally 0 */
	int				touched[MOVER_MAX_TOUCHED];	/* entities run into, losing attempts included, none twice; valid below touched_count;
											 * for the game, which lets them react; observers use the contacts instead */
	int				touched_count;			/* number of valid entries in touched, 0 to MOVER_MAX_TOUCHED */
	int				touched_lost;			/* touches that found no room in touched, normally 0; may count one entity twice */
	int				crossed;				/* number of doors passed, 0 or more */
	int				landed;					/* the player came to stand on a floor in this tick */
	int				jumped;					/* the player jumped in this tick, from a floor or from a slide that allows it */
	int				left_floor;				/* on_floor went from 1 to 0 in this tick, by a jump or otherwise; landed may be 1 too */
	float			takeoff_from[3];		/* place of the feet just before Mover_TakeOff, units; only valid if jumped is 1 */
	float			takeoff_to[3];			/* place of the feet just after it, before the move, units; only valid if jumped is 1 */
	int				went_nowhere;			/* there was speed and time to move, but the box did not get anywhere; for the mover itself */
	int				had_to_be_freed;		/* a player who hung at a seam was freed, or one who was inside something (Mover_Free) */
	int				depth;					/* depth in a liquid, 0 dry to 3 under, see Mover_Depth; after the tick: that at its end */
	int				liquid;					/* which liquid: one of MOVER_CONTENTS_WATER, _SLIME, _LAVA, or 0 if depth is 0 */
	int				slide_now;				/* MOVER_SLIDE_ flags acting at the end of the tick, 0 = none */
	float			view[3];				/* view at the end of the tick, degrees; the only place for the new view after a door;
											 * differs from the input only if crossed is not 0 */
} mover_report_t;


/* ------------------------------------------------------------------------------------------------------------
 * Functions
 *
 * For all of them: no pointer may be NULL unless the comment allows it, and input, rules and state must be filled
 * in completely. Unless a comment says so, an output may not be the same array as an input.
 * Some functions read s->slide or the three began_ fields. Inside a tick Mover_Tick has set them; whoever calls these
 * functions from outside sets the fields before.
 * ------------------------------------------------------------------------------------------------------------ */

/* ----- forces ----- */

/* The three directions of a view (degrees, as in mover_input_t): ahead, to the right, and above the head. Each has length 1,
 * and they stand at right angles to each other. Any of the three may be NULL if it is not wanted; the others must be different
 * arrays. The angles may have any finite value, also outside 0 to 360. For flat directions the caller passes a copy of the
 * view with [0] and [2] set to 0.
 * Every file of the mover, the jump file too, uses this function instead of the sine and cosine of the C library. Those may
 * differ in the last digit from one system to another, and server and players must agree to the last bit. So this function
 * must not call them either. How it reckons, and which way each angle turns, comes with the description of the forces file. */
void Mover_ViewDirs (const float view[3], vec3_t ahead, vec3_t right, vec3_t above);

/* Takes one share of gravity from velocity[2]: gravity * gravity_factor * tick_s / gravity_parts.
 * part counts from 0. Part 0 acts before the move of the tick, all later parts after it. With part 0 it also adds
 * in->carry[2] * tick_s to velocity[2]: a vertical booster works like a pull over time. The input stays as it is.
 * For a swimmer the booster is a plain speed for the move instead, added by Mover_Swim, on the bottom by Mover_Walk;
 * Mover_Tick sees to it that it does not act twice.
 * It does not ask whether gravity should act: Mover_Tick decides that. The rule for the tick of a take-off, for a climb out,
 * for leaving a slide without gravity, and for a booster on such a slide comes with the description of the tick. */
void Mover_ApplyGravity (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, int part);

/* Vertical speed at the start of the next tick, u/s, if nothing is touched. up_speed is the vertical speed after the
 * move of this tick, before the later parts of gravity (all but part 0), which this function adds. Changes nothing.
 * It reckons with usual gravity and knows nothing of boosters and slides. */
float Mover_FallNext (float up_speed, const mover_rules_t *r);

/* Brings each axis of the velocity into -axis_speed_max to +axis_speed_max. An axis that is not a number becomes 0.
 * The origin is not looked at: a broken place is repaired by the adapter.
 * Mover_Tick calls it after each share of gravity, after friction or take-off, and between the move and the last share.
 * The first share of gravity and the limit after it also come before friction on a floor: a player who is too fast there is
 * limited first and slowed down afterwards. */
void Mover_LimitSpeed (mover_state_t *s, const mover_rules_t *r);

/* One tick of friction on the floor. Shortens the velocity, never turns it round, and stops at 0.
 * Does nothing if on_floor is 0. */
void Mover_Slow (mover_state_t *s, const mover_rules_t *r);

/* Wanted direction and speed from keys and view. Returns the speed in u/s, 0 or more, and writes the direction to dir
 * with length 1. Without a wish it returns 0 and dir is 0 0 0.
 * flat 1: only left/right of the view counts, input.up is ignored and dir[2] is 0. flat 0: the full view and input.up count.
 * Forbidden keys are taken out. The speed key changes the top speed: the wish is limited to top_speed, times speed_key_factor
 * while that key acts. So a fast key makes nobody faster than the keys ask for. Then the crouch weakens the wish
 * (Mover_KeyScale). The caller must not apply any of this again. air_wish_limit is not part of it, see Mover_PushAir.
 * The crouch and MOVER_SPEED_KEY_FASTER_UPRIGHT go by how the tick began: began_low_box, began_on_floor and began_depth, not by
 * the present low_box and on_floor. Whoever calls this from outside a tick (TAS help, tests) sets the three fields first.
 * If in->kind is not walking, there is no wish. */
float Mover_Wish (const mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, int flat, vec3_t dir);

/* One tick of speeding up on the floor towards dir, up to speed (u/s) in that direction, with ground_accel and grip.
 * dir has length 1. Does nothing if dir is 0 0 0 or speed is not above 0. Never slows down. Does not look at on_floor:
 * that is up to the caller. Not for swimming: Mover_Swim has its own way of speeding up. */
void Mover_PushFloor (mover_state_t *s, const vec3_t dir, float speed, const mover_rules_t *r);

/* One tick of speeding up in the air towards dir, with air_accel and s->grip. speed is the full wish (u/s) from Mover_Wish.
 * It is used in two ways: the strength of the pull follows the full wish, but the speed in the direction of dir is brought
 * only up to air_wish_limit, or up to speed if that is lower. Speed in other directions is not limited.
 * dir has length 1. Does nothing if dir is 0 0 0 or speed is not above 0. Never slows down in the direction of dir. */
void Mover_PushAir (mover_state_t *s, const vec3_t dir, float speed, const mover_rules_t *r);

/* The grip that will act in the next tick in the air, 0 to 1. For the TAS help. s is the state after a finished tick.
 * With keep_air_grip 1 it is s->grip, with 0 it is judged from the velocity as at the start of the next tick. If on_floor
 * is 1 the answer is 1. A change of the box in the next tick is not foreseen. Changes nothing.
 * It keeps this simple rule on purpose: it does not know whether there is a face just below, nor deep water, slides and
 * ladders. In those cases the real grip can differ, see Mover_SetFloor and rules.keep_air_grip. */
float Mover_NextAirGrip (const mover_state_t *s, const mover_rules_t *r);

/* ----- ladder ----- */

/* Looks for a ladder and decides whether it holds the player. It is caught within ladder_catch_reach; if on_ladder is
 * already 1, it holds within ladder_hold_reach. Returns 1 if the ladder owns this tick: on_ladder, ladder_normal and velocity
 * are set, and the caller only has to move the box, without the carry.
 * Returns 0 if not: on_ladder is 0 and the tick goes on as usual. When the player jumps off, it returns 0 as well, but the
 * velocity has already been set away from the ladder. Who presses jump in the tick in which a ladder would be caught is
 * pushed off in the same way. A dead player always lets go.
 * Never changes the origin or on_floor: a player who holds a ladder at its foot still counts as standing.
 * The speed key, input.up and how hard the keys are pressed do not change the climbing speed. The crouch key does, by
 * ladder_crouch_share, at once, not only when the box is low. What the back key and the jump key do at the foot of a ladder,
 * and how fast one climbs sideways, comes with the description of the ladder file. */
int Mover_Ladder (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w);

/* ----- crouch ----- */

/* One tick of the crouch: starts, continues, turns round or ends a change of posture. Writes crouch, crouch_ms and low_box,
 * and in the air also origin[2]. It also writes legs_ms, from_jump and up_from_air. The velocity is not changed. on_floor and
 * slide must be set for this tick before.
 * - On a floor and on any slide a change takes crouch_down_ms or crouch_up_ms, and the feet stay where they are. The box
 *   gets low at the end of going down, and tall at the end of getting up.
 * - In the air a change takes no time, in both directions: the box changes in the tick of the key, and the feet move up or
 *   down by crouch_feet_up. All crouch jumps depend on this.
 * - It goes by the key as it is now, not by a new press. Who holds the key through an area that forbids crouching stands up
 *   there and goes down again behind it.
 * - Letting go on the way down while the box is still tall: the player comes back from the same Mover_CrouchShare, and the box
 *   stays tall.
 * - Letting go while the box is low, also on a second way down: getting up always takes the full crouch_up_ms, counted from
 *   the last time the key was let go. Quick taps make nobody tall sooner.
 * - Pressing again on the way up: with a tall box a new way down begins, with the full crouch_down_ms. A box that was still
 *   low stays low, and the way down goes on from the same Mover_CrouchShare; that concerns only the eye.
 * - Room to stand is needed during the whole way up, so it is asked for before getting up begins and in every tick of it.
 *   Without room the player is DOWN at once, with the eye low, and needs the full crouch_up_ms once there is room. As long as
 *   the player wants to get up and has no room, crouch_ms is crouch_up_ms and not 0.
 * - Dead or frozen: nothing changes.
 * - With legs_ms above 0 it counts that time down, and in the air the crouch key counts as held as long as time is left.
 * - With from_jump 1, a low box and the crouch key not held, a floor less than crouch_feet_up below the feet is stood on at
 *   once in the tall box.
 * The exact rules of the last two points come with the description of the crouch file.
 * After a change of low_box in the air the floor and the grip have to be judged again, in every kind of play, also with
 * keep_air_grip 1. That is the job of Mover_Tick, not of this function. */
void Mover_Crouch (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w);

/* 1 if there is room for the tall box, otherwise 0. where gets the place of the feet after standing up: the origin on
 * a floor and on a slide (on_floor or slide not 0), crouch_feet_up lower in the air. Without room, or if the box is tall
 * already (low_box 0), where is the origin; in the second case the answer is 1. Changes nothing else.
 * With crouch_sees_props there is no room either where the tall box would begin inside something while the low one is free. */
int Mover_RoomToStand (const mover_state_t *s, const mover_rules_t *r, const mover_world_t *w, vec3_t where);

/* How far down the player is, 0 standing to 1 down, even in time. For the eye, see Mover_Eye, which bends the value for a soft
 * start and end. Uses crouch, crouch_ms and the two times of the rules, not low_box. If the time of a change is 0 in the
 * rules, the change counts as finished. For MOVER_CROUCH_DOWN the answer is 1, whatever crouch_ms holds.
 * The answer never leaves 0 to 1. */
float Mover_CrouchShare (const mover_state_t *s, const mover_rules_t *r);

/* How much crouching weakens the keys: 1 = not at all, otherwise crouch_speed_share. keys are the keys to judge by, with
 * forbidden ones already taken out; they need not be those of this tick.
 * It goes by how the tick began: began_low_box, began_on_floor and began_depth, not by the present low_box and on_floor.
 * Whoever calls it from outside a tick (TAS help, tests) sets the three fields first.
 * - On a floor (began_on_floor 1) only began_low_box counts, not the key: the tick in which the box gets low still has full
 *   keys, the tick in which it gets tall still has weak ones. Who starts the tick on a floor with a low box and jumps has weak
 *   keys in that tick too.
 * - In deep water (began_depth 2 or 3) and not on a floor the answer is always 1.
 * - In the air (all the rest) the answer is 1 unless crouch_weakens_air_keys is 1; then the crouch key in keys counts at once,
 *   and so does began_low_box.
 * The speed key is not part of it. Mover_Swim does not ask this function in free water, where the crouch weakens nothing. On
 * the bottom it weakens the keys by crouch_speed_share if the box was low at the start of the tick (s->began_low_box, not
 * s->low_box); the crouch key itself does not count there. */
float Mover_KeyScale (const mover_state_t *s, unsigned keys, const mover_rules_t *r);

/* The box as it is now: height_crouch if low_box is 1, otherwise height_stand. Reads only low_box and the rules, not the
 * posture word. Changes only out. */
void Mover_Box (const mover_state_t *s, const mover_rules_t *r, mover_box_t *out);

/* ----- eye ----- */

/* Height of the eye above the feet, units: between eye_stand and eye_crouch by the posture, with a soft start and end, and
 * lower under a low ceiling, so that the head has eye_head_room above the eye. Changes nothing.
 * w may be NULL: then the ceiling does not count, for a drawing between two ticks and for players who fly freely. With
 * eye_head_room 0 the ceiling does not count either. Sweeps for the ceiling are made with MOVER_WHY_EYE.
 * The exact rules come with the description of the eye file. */
float Mover_Eye (const mover_state_t *s, const mover_rules_t *r, const mover_world_t *w);

/* ----- keys ----- */

/* Which keys act in this tick. Mover_Tick calls it once per tick after Mover_Crouch, with its own copy of the input, not the
 * caller's. s->held must still be that of the last tick.
 * Forgets taken-away keys that were let go (s->dropped), decides whether the speed key acts (s->speed_on), and adds to
 * in->forbid the keys that have no effect in this tick. It takes no bit out of in->forbid and leaves the rest of in alone.
 * With jump_drops_keys 0 and speed_key_new_press 0 it changes nothing.
 * The exact rules, also those for s->back_left, come with the description of the keys file. */
void Mover_KeysBegin (mover_state_t *s, mover_input_t *in, const mover_rules_t *r);

/* What a jump does to the keys. Called in an ordinary tick right after Mover_MayJump and before Mover_TakeOff, whether the
 * player jumps or not. may is the answer of Mover_MayJump: MOVER_JUMP_YES = the jump happens in this tick.
 * in is the same copy of the input as in Mover_KeysBegin, not the caller's input.
 * Decides which keys a jump takes away, and whether a back key that is remembered acts. Changes in, which is then for
 * Mover_TakeOff and for the move on the floor, and always fills *pull, which is for the pull of the keys in the air: a full
 * copy of in that may differ in forward. pull must not be the same as in; what it held before does not matter.
 * With jump_drops_keys 0 it only copies in to pull.
 * The exact rules come with the description of the keys file. */
void Mover_KeysAtJump (mover_state_t *s, int may, mover_input_t *in, mover_input_t *pull, const mover_rules_t *r);

/* ----- jump ----- */

/* May the player jump now, from a floor or from a slide that allows it? 0 (MOVER_JUMP_YES) = yes, otherwise the reason, a
 * mover_jump_answer_t. f is the latest answer of Mover_LookDown in this tick; it matters only if on_floor is 0.
 * Without a floor a jump needs all of these, otherwise MOVER_JUMP_NO_FLOOR holds:
 * - s->slide has MOVER_SLIDE_JUMP and not MOVER_SLIDE_HOLD.
 * - There is a face just below that is not too steep to stand on: f->kind is not MOVER_FLOOR_NOTHING, and f->too_steep is 0.
 * - The upward speed velocity[2] is not above leave_speed.
 * So the jump key does nothing on a steep slide, and nothing in free flight inside a slide area.
 * The pause is over when ticks_since_landing * tick_s has reached hop_wait_s. The comparison needs a tolerance far below one
 * tick: a pause that is an exact number of ticks lasts exactly that many, whatever the rounding.
 * With no_jump_getting_up 1 a jump on the way up from a crouch (MOVER_CROUCH_GETTING_UP) is refused while the box is low, and
 * also when the box is tall but up_from_air is 1.
 * Knows nothing of water and ladders: the caller asks only when neither owns the tick. Changes nothing. */
int Mover_MayJump (const mover_state_t *s, const mover_floor_t *f, const mover_input_t *in, const mover_rules_t *r);

/* The jump itself: sets the upward speed, adds the push, sets on_floor to 0 and floor_ent to MOVER_NO_ENT.
 * With jump_lifts_legs_ms above 0 it also sets legs_ms to that time and from_jump to 1; with 0 it leaves both alone.
 * The caller must have asked Mover_MayJump; it is not asked again.
 * With even_jumps 1 the jump starts from the floor itself: the feet may be lowered a little for that, never raised, if there
 * is room. Otherwise the origin stays.
 * The push acts along the flat view, not along the flight. It is a share of the wanted forward speed: without the forward key
 * there is none, with the back key it goes backwards. The share is jump_push_small with the speed key or with a low box
 * (low_box as it is now, not began_low_box), otherwise jump_push_large. For MOVER_JUMP_PUSH_LIMITED the limit lies above the
 * top speed by the same share. A player above the limit is corrected along the flat view: facing forward the jump costs speed,
 * facing backwards it gives speed, even without a key. The exact rule comes with the description of the jump file.
 * Applies no gravity; Mover_Tick decides about gravity in this tick. The caller writes jumped, left_floor, takeoff_from and
 * takeoff_to into the report. The world is only asked, never changed. */
void Mover_TakeOff (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w);

/* ----- swim ----- */

/* Depth in a liquid at the present place: 0 dry, 1 feet, 2 middle of the box, 3 under (near the top of the box, not the eye).
 * liquid gets MOVER_CONTENTS_WATER, _SLIME or _LAVA, or 0 when dry; with several at once lava wins over slime, slime over
 * water. liquid may be NULL. Changes nothing else. */
int Mover_Depth (const mover_state_t *s, const mover_box_t *box, const mover_world_t *w, int *liquid);

/* One whole tick of swimming: slowing down, wish, sinking and the move. Slowing down and speeding up use friction,
 * ground_accel and s->grip. The carry acts on all three axes: it is added for the move and taken off afterwards. When
 * Mover_Walk makes the move, it does this itself, under water on all three axes too.
 * The function does not use Mover_Wish. In free water the crouch does not weaken the wish. For a player who stands on the
 * bottom (on_floor 1) with a box that was low at the start of the tick (s->began_low_box, not s->low_box), the keys are
 * weakened by crouch_speed_share; the crouch key itself does not count, only the box.
 * Swimming has its own way of speeding up, not that of Mover_PushFloor: the keys pull only while the whole speed of the player,
 * whatever its direction, is below the swimming speed. Who falls into water fast cannot turn before having slowed down. The
 * exact rule comes with the description of the swim file.
 * A held jump key makes the swimmer rise at once with water_rise_speed, slime_rise_speed or lava_rise_speed. The wish upwards
 * comes on top. The key need not have been released before. If Mover_FindEdge has started a climb in this tick (climb_out_s
 * above 0), velocity[2] is left alone, although the jump key is held.
 * A player who stands on the bottom (on_floor 1) keeps standing and climbs stairs under water too. There the move is always
 * made by Mover_Walk, with velocity[2] as it is, so such a player can sink onto the bottom while standing, and rise.
 * rep->depth and rep->liquid must hold the present depth and liquid. Changes origin and velocity and adds to the report.
 * Applies no gravity. It is called at depth 2 and 3 only; the caller sees to that.
 * What a swimmer gains by looking up and swimming ahead, and how much the grip changes, comes with the description of the swim
 * file. */
void Mover_Swim (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w, mover_report_t *rep);

/* Looks for an edge to climb out of the water. Returns 1 if a climb starts. Then it sets only climb_out_s, climb_out_dir and
 * velocity[2], the last to climb_out_speed. The flat velocity stays as it is in this tick: climb_out_flat_speed comes with
 * the first Mover_ClimbOut, in the next tick. The caller goes on with Mover_Swim in this tick, which then leaves velocity[2]
 * alone although the jump key is held.
 * Returns 0 if not, and then changes nothing. A player who falls faster than climb_out_max_fall starts no climb. How high the
 * edge may be depends on the height of the eye (eye_stand, eye_crouch), so a crouched player reaches less.
 * Does not move the player. It works at depth 2 only and asks Mover_Depth itself; at any other depth it returns 0. The caller
 * asks only when climb_out_s is 0.
 * It needs no key. Which way the player may look comes with the description of the swim file. */
int Mover_FindEdge (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w);

/* One tick of the climb: keeps the flat speed climb_out_flat_speed along climb_out_dir, moves the box without the carry,
 * takes tick_s from climb_out_s and sets it to 0 when the climb is over. Does nothing if climb_out_s is 0.
 * Keys and view have no effect; in is only handed on to Mover_Travel. The climb ends with the tick that begins at depth 0
 * (Mover_Depth, asked after the crouch), or when the time is over.
 * Applies no gravity: Mover_Tick decides about it, and that rule comes with the description of the tick. */
void Mover_ClimbOut (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w, mover_report_t *rep);

/* ----- floor ----- */

/* What is below the feet, down to floor_gap: nothing, floor, too steep, slide. Fills all of out and changes nothing else.
 * Judges by the face and the slide brush. The speed matters in one case only: with ledge_help 1 it also asks the four corners of
 * the box, but only if s->velocity[2] is not above leave_speed. It does not know slide areas or whether the player wants to land. */
void Mover_LookDown (const mover_state_t *s, const mover_rules_t *r, const mover_world_t *w, mover_floor_t *out);

/* Decides whether the player stands on what Mover_LookDown found. Returns 1 = yes, 0 = no. No collision test, no change to
 * the state, so it can be tested from a table. speed is always filled: with the speed kept (speed[2] is 0) if the answer is 1,
 * with a copy of the velocity if it is 0.
 * The answer is 0 for nothing, too steep, a slide brush, a slide area, and an upward speed above leave_speed. A jump from a
 * slide does not need a 1 here, see Mover_MayJump.
 * when is a mover_when_t: start or end of the tick. At the start Mover_Tick asks before the first share of gravity, at the end
 * after the move and before the later shares. This function reckons with the missing shares itself, but only for the limits on
 * the rising speed at the start of the tick. The speed kept comes from the velocity as it is, at the start and at the end.
 * The answer can differ between the two for a player who rises quickly just
 * above an uphill slope. The exact rule comes with the description of the floor file. */
int Mover_Land (const mover_state_t *s, const mover_floor_t *f, const mover_input_t *in, const mover_rules_t *r, int when,
	vec3_t speed);

/* After Mover_Land says yes: should this look defer the landing? Only the check_lip trial asks this.
 * If yes, use the original velocity and set landed to 0. The actual downward motion still collides normally. */
int Mover_PassesLip (const mover_state_t *s, const mover_floor_t *f, const mover_input_t *in,
	const mover_rules_t *r, const mover_world_t *w, int when, const mover_report_t *rep);

/* Writes the result of Mover_Land. Always copies speed to the velocity, and the normal to floor_normal unless f is "nothing".
 * landed 1: on_floor 1, floor_ent from f, grip 1; ticks_since_landing becomes 0 if on_floor was 0 before.
 * landed 0: on_floor 0, floor_ent MOVER_NO_ENT, and the grip is judged from the new velocity and from f. It is rising_grip if
 * the player rises, but not faster than leave_speed, and f is "nothing" or a face too steep to stand on (f->too_steep 1).
 * Otherwise it is 1: also for a player who glides up a gentle slide, or who is just above a floor but was not allowed to land.
 * The exact limits come with the description of the floor file.
 * It always judges the grip. Keeping the grip of the tick before (keep_air_grip) is the job of Mover_Tick.
 * Does not move the player and does not write the report: the caller writes landed and left_floor at once. */
void Mover_SetFloor (mover_state_t *s, const mover_floor_t *f, int landed, const vec3_t speed, const mover_rules_t *r);

/* One move on the floor, with stairs and with the flat part of the carry. A player slower than walk_min_speed is stopped and
 * not moved; whether the carry counts for that comes with the description of the floor file.
 * That holds at rep->depth 0 and 1. At rep->depth 2 or 3 (Mover_Swim calls it then) it uses the whole velocity and the whole
 * carry, up and down too, and does not ask for walk_min_speed. So rep->depth must be set before the call.
 * Tries the direct way first; if that had contacts, tries a stair on a second copy. Which attempt wins:
 * - If the direct attempt passes a door, there is no stair attempt. If the stair attempt passes one, it wins at once.
 * - A stair attempt that ends on something too steep to stand on never wins. Nor does one that ends with nothing below within
 *   reach of a stair (step_height): a low rail with a drop behind it stops a walker.
 * - With MOVER_LANDING_STANDARD and MOVER_LANDING_SURF, a player who is thrown up fast by a wedge keeps the direct attempt,
 *   however far the other got. The exact limit, and the other kinds of landing, come with the description of the floor file.
 * - Otherwise the attempt that got further in the flat wins, the stair attempt if equal.
 * The speed after a stair attempt has won: with MOVER_LANDING_STANDARD and MOVER_LANDING_SURF it is all from the stair attempt.
 * With the other three kinds (TRICK, AHOP and PLAIN) the place and the flat speed are from the stair attempt, but the up or
 * down speed is from the direct one. A stair attempt that passed a door keeps all of its own speed, whatever the kind.
 * Changes origin and velocity and adds the winner's report to rep, but the touched entities of both attempts.
 * The carry is always taken off after the move, also if the player went nowhere.
 * Friction, speeding up and the search for the floor are up to the caller. */
void Mover_Walk (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w, mover_report_t *rep);

/* Brings the player down to a floor that drops by up to step_height (only if ledge_help is 1), or back onto a slide that holds,
 * from up to slide_hold_reach away (only if one of the two parameters has MOVER_SLIDE_HOLD and rules.slides is 1).
 * brush_slide holds the flags of the slide brush just below, area_slide those of the slide area, each 0 = none. s->slide is
 * not used, because it mixes both. What can hold the player:
 * - If area_slide has MOVER_SLIDE_HOLD: any face within reach, also an ordinary floor or a steep wall of a ramp.
 * - Otherwise: only the face of a slide brush that has MOVER_SLIDE_HOLD itself (hit.slide).
 * On a floor it changes origin only. On a slide it changes the velocity too: the part that leads away from the face and the
 * part that presses into it are both taken away, so that the player goes on exactly along the face. Finding nothing to stand
 * or slide on, it changes nothing.
 * The caller must not call it after a jump, after a door, on a ladder or when swimming.
 * When a slide holds, it is called after the later shares of gravity, see the description of the tick.
 * How far a slide may drop away in one tick before a fast player comes off comes with the description of the floor file. */
void Mover_Settle (mover_state_t *s, const mover_rules_t *r, const mover_world_t *w, int brush_slide, int area_slide);

/* ----- travel ----- */

/* Moves the body with its velocity for this time (seconds), and along the faces it touches. where is a mover_where_t.
 * It works on a body and does not know the state. in is not used at present; the callers pass it all the same. It does not add
 * the carry: the caller has put it into b->velocity and b->carry.
 * For gentle faces in flight it uses rules.landing, floor_steepness and leave_speed, see the description of the travel file.
 * Changes origin and velocity of the body, and carry and view if it passes a door; adds contacts, touched entities and the
 * facts crossed, went_nowhere, had_to_be_freed and view to rep. Returns 1 if it passed at least one door in this call,
 * otherwise 0. It may pass several; each uses up one of the max_contacts tries. When the tries are used up, the rest of the
 * time is lost.
 * A body that could not move at all loses all its speed: velocity becomes 0 0 0. carry stays as it is, and the caller takes it
 * off as after any other move. With MOVER_WHERE_SLIDE there is no help on slopes, and a body that got nowhere stands still like
 * everywhere else. The exact rule comes with the description of the travel file.
 * Does nothing and returns 0 if seconds is not above 0 or the velocity is 0 0 0. */
int Mover_Travel (mover_body_t *b, float seconds, int where, const mover_input_t *in, const mover_rules_t *r,
	const mover_world_t *w, mover_report_t *rep);

/* Speed after touching a face: takes away the part that goes into the face and leaves the rest. No bounce.
 * normal has length 1; if it is 0 0 0, out is a copy of in. A speed that leads away from the face loses that part too.
 * in and out may be the same array. */
void Mover_Deflect (const vec3_t in, const vec3_t normal, vec3_t out, const mover_rules_t *r);

/* For a player whose box is inside something solid at the start of a tick, after a teleport, or because a door or a platform
 * moved into the player. Moves the origin to a near free place, at most rules.free_reach away.
 * Returns 1 if the box is free afterwards, also if it was free from the start; then nothing changes. Returns 0 if no free place
 * was found; then nothing changes either. Never changes the velocity. Sets rep->had_to_be_freed if it moved the player.
 * Mover_Tick calls it first of all, right after clearing the report and before the look at the floor; not for a frozen player.
 * So it must not rely on the fields of the state that are not stored. The box is that of Mover_Box.
 * How it searches comes with the description of the travel file. */
int Mover_Free (mover_state_t *s, const mover_rules_t *r, const mover_world_t *w, mover_report_t *rep);

/* Can a box at this place get on: is there room, and does the way down not begin inside something? (Some worlds see room where
 * every way begins inside.) */
int Mover_Clear (const vec3_t at, const mover_box_t *box, const mover_rules_t *r, const mover_world_t *w);

/* ----- fly ----- */

/* One tick of free flight, for practice flight and watching: through walls and floors, without gravity. The caller calls it
 * instead of Mover_Tick, not from inside it. It asks the world nothing, so the box may be inside something solid afterwards.
 * Clears rep first, as Mover_Tick does, and copies in->view to rep->view. It enters no contacts, touched entities or doors.
 * Forbidden keys, carry and speed limits do not count here: in->forbid takes no key away, in->carry is not added, and neither
 * top_speed nor axis_speed_max limits the flight. The speed comes from fly_speed, fly_fast_factor and fly_smooth_s.
 * Afterwards the player is in the air: on_floor is 0 and floor_ent is MOVER_NO_ENT. The input stays as it is.
 * The exact rules, also what becomes of the other fields of the state, come with the description of the fly file. */
void Mover_Fly (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, mover_report_t *rep);

/* ----- tick ----- */

/* Everything for one tick. Clears rep first, then changes s and fills rep. The input stays as it is; the new view after a
 * door is in rep->view only. At the end it writes held.
 * This is the only function the adapter needs for moving a player who does not fly freely, see Mover_Fly; the others are for
 * the mover, tests, observers and TAS.
 * Jobs that no other function does:
 * - It sets s->slide: the flags of in->slide_area, also in free flight, together with those of a slide brush just below,
 *   also when the player rises fast along it. 0 if rules.slides is 0. For the look at the end of the tick it sets s->slide to
 *   the flags of the slide area alone, and puts it back afterwards.
 * - It sets began_low_box, began_on_floor and began_depth right after the first look at the floor, before crouch and jump.
 * - It makes a copy of the input for Mover_KeysBegin and Mover_KeysAtJump, and hands that copy on from there instead of the
 *   input it was given.
 * - It decides which shares of gravity act: none on a slide with MOVER_SLIDE_NO_GRAVITY. For the tick of a take-off, for a climb
 *   out and for a slide left during the tick, the rule comes with the description of the tick.
 * - It puts the first share of gravity and the limit after it before friction, also on a floor, see Mover_LimitSpeed.
 * - It carries out keep_air_grip, in free flight only: not in deep water, not on a slide, and not in the tick after a ladder
 *   held the player. It judges floor and grip again when the box has changed in the air.
 * - It adds 1 to ticks_since_landing, up to MOVER_LANDING_TICKS_MAX.
 * - Frozen player: place, speed and posture stay, but the floor is still judged and written, and tired legs still rest.
 * The order of the steps comes with the description of the tick.
 * A player whose tick led nowhere because every way began inside something, although there is room, hangs: he is given the
 * usual gap and the tick is made again. A tick that gets him anywhere is never made again. */
void Mover_Tick (mover_state_t *s, const mover_input_t *in, const mover_rules_t *r, const mover_world_t *w, mover_report_t *rep);


/* ------------------------------------------------------------------------------------------------------------
 * Decisions made here
 *
 * The description left these points open. If a later description says otherwise, it wins, and this header has to be
 * changed with it.
 *
 * General
 *  1. Where a comment says that a rule "comes with the description" of a file, nothing is decided here. The writer of that
 *     file does not guess, but asks if the description is silent.
 *  2. No pointer may be NULL, except ctx in mover_world_t, liquid in Mover_Depth, w in Mover_Eye, and ahead, right and above in
 *     Mover_ViewDirs.
 *  3. crouch_weakens_air_keys and keep_air_grip are names of fields only. What the new setting for them is called is up to
 *     the adapter.
 *
 * Fields that the description does not name
 *  4. body.carry: after a door the direction of the speed has changed, so the carry can only be taken off if it was turned as
 *     well. The adapter turns it in "through" together with the velocity.
 *  5. rules.speed_key_factor, crouch_down_ms, crouch_up_ms and most water and ladder values: the description asks for the
 *     behaviour or the group, not for single names.
 *  6. rules.tired_mode, tired_jump_cost and tired_recovery hold the three settings as they are, without translation.
 *  7. report.contacts_lost: a full list is not silent. Contacts without room still act on the player.
 *  8. MOVER_WHY_EYE: so that sweeps for the eye, by Mover_Eye or by the adapter, do not pass for sweeps that move the player.
 *
 * Keys and crouch
 *  9. held stores what was really pressed, forbidden or not. A jump key held through a forbidding trigger or through the pause
 *     between jumps is not a new press. With hold_to_jump 1 this makes no difference.
 * 10. Mover_Wish limits the wish first and weakens it by the crouch afterwards, so the crouch works in full even if the keys
 *     ask for more than the top speed.
 * 11. "While crouched" means the present low_box for the size of the push at the jump. For MOVER_SPEED_KEY_FASTER_UPRIGHT it
 *     means began_low_box.
 * 12. In Mover_KeyScale everything with began_on_floor 0 and began_depth 0 or 1 counts as air, also a slide. If the key counts
 *     there, a box that was low when the tick began counts too, even without the key.
 * 13. In Mover_Crouch and Mover_RoomToStand "in the air" means on_floor 0 and slide 0, so also swimming and hanging on a ladder.
 * 14. If the room is missing at any time on the way up, the player is DOWN again at once and starts anew when there is room.
 *     Until then crouch_ms is crouch_up_ms, which tells this player from one who wants to stay down (0).
 * 15. Mover_CrouchShare follows the time that runs. Pressing the key again while getting up with a tall box starts it from 0, and
 *     letting go while the box is still low starts it from 1, since the full time runs again in both cases. The eye may jump
 *     there. An adapter that minds smooths it. Pressing again while the box is still low makes no jump: the share goes on from
 *     where it is, and only the eye moves.
 * 16. A change of posture that is going on when the player dies or is frozen stops where it is.
 *
 * Grip, floor and slides
 * 17. Mover_SetFloor always judges the grip. With keep_air_grip 1 Mover_Tick puts the grip of the tick before back after the
 *     look at the start, if the player is in free flight: on_floor 0, slide 0, began_depth 0 or 1, and on_ladder was 0 when the
 *     tick began. It does not do so after a change of the box.
 * 18. Mover_NextAirGrip answers 1 for a player on a floor, because a jump begins with the grip of the floor.
 * 19. Mover_Tick adds the 1 to ticks_since_landing once, at its start; Mover_SetFloor only sets the 0. A fresh state starts at 0,
 *     so a pause between jumps also runs after a spawn.
 * 20. Mover_Tick sets s->slide and the three began_ fields back to 0 at its end, so that two states can be compared. Observers
 *     read rep->slide_now.
 * 21. Mover_Settle gets the flags of brush and area as parameters, since s->slide does not tell them apart. A slide area
 *     without MOVER_SLIDE_HOLD changes nothing about what a slide brush holds.
 * 22. Mover_Walk calls Mover_Travel with MOVER_WHERE_FLOOR, also when Mover_Swim calls it for a player on the bottom.
 * 23. A frozen player's ladder and climb out stay as they are.
 *
 * Carry and doors
 * 24. The carry is added for the move and taken off afterwards by the function that starts the move: by Mover_Walk, by
 *     Mover_Swim if it does not call Mover_Walk, and by Mover_Tick in the air and on a slide. Never twice. Mover_Swim adds all
 *     three axes, and so does Mover_Walk when Mover_Swim calls it (depth 2 and 3). In all other cases only the flat part is
 *     added.
 * 25. A body that went nowhere loses its velocity, but the carry is taken off as always. The player's own speed then just
 *     cancels the carry: the player stands still, and who jumps there goes straight up instead of flying off with the carry.
 * 26. Each door uses up one try, so that two doors facing each other cannot keep Mover_Travel busy for ever.
 *
 * Report and trials
 * 27. Mover_Tick clears the report and copies in->view to rep->view at once. Whoever builds a mover_body_t takes the view from
 *     rep->view. A test that calls Mover_Walk, Mover_Swim or Mover_ClimbOut directly has to prepare the report in the same way.
 * 28. The report of an attempt starts empty, except crossed, view, landed, jumped, left_floor, depth and liquid, which are
 *     copied from the main report. When it wins, its contacts are added at the end, its facts are joined, and crossed and view
 *     are taken over. Its touched entities are added in any case.
 * 29. Mover_Travel cannot know that it works for a stair. It marks contacts as MOVER_FROM_MOVE or MOVER_FROM_WAY_OUT;
 *     Mover_Walk changes MOVER_FROM_MOVE to MOVER_FROM_STAIR when the stair attempt wins.
 * 30. landed, jumped, left_floor, the two places of a take-off, depth, liquid and slide_now are written by Mover_Tick, the
 *     other facts by Mover_Travel, had_to_be_freed also by Mover_Free. depth and liquid are written before the move, for
 *     Mover_Swim and Mover_Walk, and again at the end.
 * 31. Only Mover_Travel enters touched entities, one for each contact, the world (0) included. Mere questions (floor, room,
 *     ladder, up and down parts of a stair) do not count. Whether the floor stood on is entered as well is open: the
 *     description of the tick should say so.
 * 32. plane_dist may or may not include the size of the box, as the adapter likes, but always in the same way. The mover may
 *     only compare it with another plane_dist of the same box.
 *
 * Added later
 * 33. A stair attempt that passed a door keeps its own up or down speed in every kind of play. That of the direct attempt
 *     belongs to the near side of the door and may point elsewhere behind it.
 * 34. Mover_MayJump gets the latest look at the floor. If the box has changed in the air in this tick, that is the look after
 *     the change.
 * 35. Mover_ViewDirs takes any finite angle, and has no switch for flat directions: the caller sets view[0] and view[2] to 0 in
 *     a copy. Mover_Wish with flat 1 and the push at the jump do it this way.
 * 36. Four points differ from the game of today on purpose: a door turns the carry too (4). The time of a change of posture
 *     stops for the dead and the frozen (16). rules.slides 0 switches off slide areas as well as slide brushes. Who lets go of
 *     the crouch key while the box is still tall and then jumps keeps the tall box, and the feet are not moved.
 * 37. Mover_Swim tells from climb_out_s above 0 that Mover_FindEdge has started a climb in this tick: all later ticks of a climb
 *     belong to Mover_ClimbOut. That function asks Mover_Depth itself at its start, after the crouch has been done, and does not
 *     use began_depth.
 * 38. MOVER_CROUCH_DOWN is fully down for the eye, also with crouch_ms above 0 (14): Mover_CrouchShare answers 1.
 * 39. Mover_Free goes by free_reach alone: ramp_recovery is for seams only and has no effect on it, and with free_reach 0 nobody
 *     is moved. It enters no contacts in the report.
 * 40. The bits that the two keys functions add to forbid exist only in the copy that Mover_Tick makes. held is still written
 *     from the keys really pressed (9), so a key without effect does not look like a new press later.
 * 41. Whoever calls Mover_Wish from outside a tick (TAS help, tests) with jump_drops_keys 1 or speed_key_new_press 1 first calls
 *     Mover_KeysBegin, on a copy of the state and a copy of the input. Otherwise keys act that have no effect in the real tick.
 * 42. up_from_air counts like a low box for the refused jump only, and so only with no_jump_getting_up 1. The height of the box
 *     and the strength of the keys go by low_box and began_low_box as always.
 * 43. Mover_Fly takes the place of Mover_Tick, so it is an exception to three general comments above: it clears the report and
 *     sets rep->view itself, it reads the keys without taking the forbidden ones out, and it moves the player without
 *     Mover_Travel. "Forbidden keys do not count" is read as: what a trigger forbids has no effect on the free flight.
 * 44. "Free flight" in the comments on keep_air_grip, slide_area and Mover_Tick means an ordinary player in the air, not
 *     Mover_Fly.
 * ------------------------------------------------------------------------------------------------------------ */

#endif /* MOVER_H */
