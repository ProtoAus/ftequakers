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

#define BUTTON_ATTACK 1
#define BUTTON_JUMP 2
#define BUTTON_DUCK 8		//FTESurf: the crouch key. Only the Source and AG movement read it.
#define BUTTON_SPEED 128	//FTESurf: the speed key. Bit 7, and ONLY set when the
							//client's in_speedbutton is on, so no other game sees it.
							//Only affects the flight target in noclip.
#define BUTTON_WALK 64		//Patch 3045: the walk key, +walk (.button7). Only the new ahop acts by it, see PMMover_WalkKey.
#define BUTTON_NOCLIP_SMOOTH 32 // WOS opt-in (.button6), ignored without pm_noclipsmooth.

typedef enum {
	PM_NORMAL,			// normal ground movement
	PM_OLD_SPECTATOR,	// fly, no clip to world (QW bug)
	PM_SPECTATOR,		// fly, no clip to world
	PM_DEAD,			// no acceleration
	PM_FLY,				// fly, bump into walls
	PM_NONE,			// can't move
	PM_FREEZE,			// can't move or look around (TODO)
	PM_WALLWALK,		// sticks to walls. on ground while near one
	PM_6DOF				// spaceship mode
} pmtype_t;

#define PMF_JUMP_HELD			1
#define PMF_LADDER				2	//pmove flags. seperate from flags
#define PMF_DUCKED				4	//FTESurf: the movement is holding the ducked hull

/*FTESurf Patch 280: func_slide.  The QC tags a SOLID slide brush with .skin in
  PMSLIDE_SKIN_MIN..PMSLIDE_SKIN_MAX, the "content override" channel that already
  carries ladders (-16) and water (-3) through sv_user.c AddEntityToPmove,
  cl_ents.c CL_SetSolidEntities and world.c World_ClipMoveToEntity, and the
  skinnum wire encoding (sv_ents.c:1346 biases by +64; cl_ents.c:486 sign-extends
  224..255 on the vanilla byte path, so -32 is the lowest value every path can
  carry; -25 keeps clear of Q1CONTENTS_CORPSE, -19).  skin - MIN is the flag
  byte.  Unlike the contents overrides it is NOT a contents value: every one of
  those sites must trace the brush exactly as a skin-0 SOLID_BSP and only
  remember the byte in physent_t.slideflags for the movement.*/
#define PMSLIDE_STAYON			1	//func_slide "stayonslide": snap back onto a face that curves away
#define PMSLIDE_ALLOWJUMP		2	//func_slide "allowjump": +jump on a standable slide face grounds and jumps
#define PMSLIDE_NOGRAVITY		4	//func_slide "disablegravity": no gravity while in contact
#define PMSLIDE_ACTIVE			8	//always set on a slide physent, so a slide with every key 0 is still a slide
#define PMSLIDE_SKIN_MIN		(-32)
#define PMSLIDE_SKIN_MAX		(-25)
#define PMSLIDE_FLAGS_FROM_SKIN(s)	(((s) >= PMSLIDE_SKIN_MIN && (s) <= PMSLIDE_SKIN_MAX) ? (PMSLIDE_ACTIVE | ((s) - PMSLIDE_SKIN_MIN)) : 0)

#define PM_PORTAL_CONTACT 2
#define PM_CONTACT_PLANE	0.125f	//how far in front of the surface the hull meets a contact portal
#define PM_CONTACT_WALL_LEAN	9.0f	//fallback for an axial wall linked to a non-axial surface
#define PM_CONTACT_WALL_TIP	0.125f	//wall-facing hull support left at a straight wall-to-wall opening
#define PM_CONTACT_WALL_AXIAL(f) (fabsf((f)[0]) > 0.99999f || fabsf((f)[1]) > 0.99999f)
#define PM_CONTACT_BAND		0.1875f	//and how far past that plane a hull resting on the surface (1/32 off it) may start
#define PM_CONTACT_APERTURE	0.65f	//the part of the drawn oval the hull's centre may enter by
#define PM_CONTACT_FLOOREXIT	200.0f	//least speed out of an upward exit, as PM_PortalTransform's older floor portals use
#define PM_CONTACT_UPWARD	0.2f	//from this normal z a surface holds the body on it: entered from along it, and left by that speed
#define	MAX_PHYSENTS	2048
typedef struct
{
	vec3_t	origin;
	vec3_t	angles;
	model_t	*model;		// only for bsp models
	vec3_t	mins, maxs;	// only for non-bsp models
	unsigned int	info;		// for client or server to identify
	qbyte		nonsolid;		//contributes to contents, but does not block. FIXME: why not just use the contentsmask directly?
	qbyte		notouch;		//don't trigger touch events. FIXME: why are these entities even in the list?
	float		portalhalf[2]; // exact linked-door half-width/height
	float		portalexitwidth; // partner half-width, vertical after a quarter turn
	vec3_t		portaltransform[4]; // cached destination origin and forward/right/up
	qbyte		isportal;		//1: linked aperture; PM_PORTAL_CONTACT: hull contact, no CSG
	qbyte		slideflags;		//FTESurf Patch 280: PMSLIDE_* of a func_slide brush, 0 for everything else.
								//Occupies the padding byte after isportal (three qbytes then a 4-aligned
								//unsigned int), so sizeof(physent_t) and every later offset are unchanged.
	qbyte		portalshelf;	// practice gun only: walkable lower edge and solid sides
	unsigned int forcecontentsmask;
	float		scale;		//nettest Patch 57: prop scale for convex-hull collision (<=0 treated as 1)
//	framestate_t framestate;
#define PE_FRAMESTATE NULLFRAMESTATE	//remove this once we start wanting players to interact with ents in different frames.
} physent_t;
qboolean PM_ContactPortalOpen(physent_t *pe);
qboolean PM_DoorExitBox(const physent_t *door, vec3_t mins, vec3_t maxs);
qboolean PM_DoorExitRoom(const physent_t *door, vec3_t org, const vec3_t centre);

typedef struct
{
	// player state
	vec3_t		origin;
	vec3_t		safeorigin;	//valid when safeorigin_known. needed for extrasr4's ladders otherwise they bug out.
	vec3_t		angles;
	vec3_t		velocity;
	vec3_t		basevelocity;
	vec3_t		gravitydir;
	qboolean		jump_held;
	int			jump_msec;	// msec since last jump
	float		waterjumptime;
	int			pm_type;
	vec3_t		player_mins;
	vec3_t		player_maxs;
	qboolean	capsule;

	// world state
	int			numphysent;
	physent_t	physents[MAX_PHYSENTS];	// 0 should be the world

	// input
	usercmd_t	cmd;

	qboolean onladder;
	qboolean safeorigin_known;

	// results
	int			skipent;
	int			numtouch;
	int			touchindex[MAX_PHYSENTS];
	vec3_t		touchvel[MAX_PHYSENTS];
	qboolean		onground;
	int			groundent;		// index in physents array, only valid
								// when onground is true
	int			waterlevel;
	int			watertype;

	struct world_s		*world;

	//FTESurf: Counter-Strike: Source movement state (pm_player.c).
	//APPEND ONLY -- plugins bake struct strides, so inserting a field
	//mid-struct silently corrupts a stale plugin at map load.
	//All of these are part of the PREDICTED state: anything here that the
	//client cannot reproduce exactly will show up as rubber-banding.
	float		surfacefriction;	//grip of the surface. 1, or 0.25 airborne+rising.
	float		ducktime;			//MILLISECONDS, counts down from 1000
	qboolean	ducking;			//mid-transition
	qboolean	ducked;				//hull is the small one
	float		msec_carry;			//fixed-tick accumulator remainder, seconds
	int			oldbuttons;			//the last tick's keys, for the jump/duck edge tests
	vec3_t		groundnormal;		//plane underfoot, or the last one clipped against
	qboolean	surfing;			//this move clipped a too-steep-to-stand face
	float		stamina;			//milliseconds until the player is rested after a jump.
									//PREDICTED -- also lives in pmsourcestate_t.
	vec3_t		portaloffset; // eye continuity after a rotated crossing
	float		viewheight;			//OUTPUT ONLY: eye above the origin this tick, on
									//the way into or out of a crouch.  Derived from ducktime
									//every tick, so it is NOT part of the carried state.

	//FTESurf board telemetry (Patch 131).  The HUD grades the moment you land
	//on a ramp, and doing that honestly needs the plane we actually clipped
	//against and the velocity we actually had going in -- both of which exist
	//only inside the move's bump loop and are gone by the time any
	//QC runs.  These publish them.  OUTPUT ONLY: nothing here feeds back into
	//the movement, so a stale value can never change where the player goes.
	vec3_t		boardnormal;		//the ramp plane of the most recent board
	vec3_t		boardvelocity;		//velocity at that instant, BEFORE the clip
	float		boardcount;			//increments once per NEW ramp contact.
									//PREDICTED -- also in pmsourcestate_t, so a
									//counter can never be missed between frames.
	float		rampcontact;		//1 while clipping a ramp; the falling edge is
									//"left the ramp", which is what leaving-speed
									//is measured on.
	float		rampoff;			//seconds off a ramp, the arrival gate.
									//PREDICTED -- also in pmsourcestate_t.
	vec3_t		rampnormal;			//FTESurf Patch 137: the plane THIS tick clipped.
									//boardnormal above is latched on ENTRY, which it
									//has to be or the board grade would re-fire every
									//tick of a ride -- but the strafe bar wants the
									//opposite, the plane under you right now, updated
									//as a curved ramp turns.  Zeroed when not riding.
									//OUTPUT ONLY, like the rest of this block.

	/*FTESurf Patch 260: the Source mover's ladder state.  Deliberately NOT the
	  pmove.onladder field far above, and deliberately APPENDED here rather than
	  placed beside it -- this struct's stride is baked into already-built plugins,
	  so a field inserted mid-struct silently corrupts a stale one at map load.

	  onladder cannot carry this.  Four callers hard-zero it immediately before
	  PM_PlayerMove (cl_pred.c, pr_csqc.c, pr_cmds.c, svhl_game.c) and a fifth
	  rebuilds it from a trigger touch (sv_user.c), so a value stored there is
	  destroyed on every replayed command -- which, on the client, is every
	  command.  These two ride in pmsourcestate_t, which is saved and restored
	  around prediction by design.  PREDICTED, not output: the probe DISTANCE and
	  the probe DIRECTION both depend on srcladder, so losing it does not merely
	  drop you off the ladder, it changes where the next trace looks.
	  pmove.onladder is still WRITTEN every tick as an output so QC and CSQC keep
	  seeing PMF_LADDER. */
	qboolean	srcladder;
	vec3_t		srcladdernormal;

	/*FTESurf Patch 325: how many fixed mover ticks THIS command ran.

	  OUTPUT ONLY, and per-command rather than cumulative, for two reasons that
	  both come from `pmove` being a single global (pmove.c) shared by every
	  client's SV_RunCmd, by the demo-playback spectator, by the runplayerphysics
	  builtins and by SV_AntiKnockBack.  A cumulative counter here would be a
	  different player's total on the very next move -- the Patch 240 basevelocity
	  bug exactly.  So this module publishes the count and the CALLER, which is
	  the only side that knows whose move it just ran, does the accumulating.

	  NOT in pmsourcestate_t, and that is the interesting half.  It does not need
	  to be: msec_carry is already carried there, and the carry is what makes the
	  tick count invariant under command splitting -- SV_RunCmd chops a command
	  over 50ms into halves, and because `avail` is conserved across the pieces,
	  sum(ticksrun) over the halves equals the ticksrun of the whole.  So the
	  count needs no predicted state of its own.

	  Zeroed at the top of PM_PlayerMove, so the QuakeWorld path -- which never
	  writes it -- cannot leave a stale value for a reader to believe. */
	unsigned int ticksrun;

	/*FTESurf Patch 325: the tick length those ticks were, in seconds.

	  Published rather than re-derived because a tick count is NOT a duration
	  without its rate, and the rate has two definitions in this codebase: the
	  mover takes movevars.ticrate with a 0.015 fallback, QC takes
	  cvar("pm_ticrate") with a compile-time 0.015 fallback of its own.  While the
	  run clock was seconds a disagreement between them cost rounding.  Once the
	  stored quantity is TICKS it multiplies every recorded time by their ratio --
	  so the rate the mover actually used travels with the count, from the one
	  line that decided it. */
	float		tickused;

	/* FTESurf Patch 346: linked-portal crossings committed by this call, at both
	   sites that note one.  That note is per tick; this survives the call so the
	   caller can publish it.  Zeroed with
	   ticksrun. */
	int			portalcrossings;
	int			gunportalcrossings; // last move only; confirmed traversal, not prediction/probes
	// Optional server-side cosmetic observer, reset around a real move.
	qboolean qp_crash_track;
	float qp_crash_loss;
	vec3_t qp_crash_org, qp_crash_normal, qp_crash_vel;

	/* FTESurf Patch 882: Momentum's trigger_momentum_limitmovement and
	   trigger_momentum_slide, as the player stood after the last command's
	   touches.  INPUTS, pinned (momlimit/momcool/momslide); read only at
	   sourceversion >= 10.  Appended: plugins bake this struct's stride. */
	int			momlimit;			//PMLIM_* bits
	float		momcool;			//bhop cooldown, seconds (PMLIM_BHOP)
	int			momslide;			//PMSLIDE_* bits, ACTIVE set while inside
	int			landticks;			//ticks since the last landing; carried (pmsourcestate_t)
	float		waterjumpremaining;	//P916: Source assist, seconds; not Quake teleport_time
	vec2_t		waterjumpdir;		//fixed wall-normal XY push, carried across commands
	qboolean	agwaterjump;	//AG timer and flag have distinct zero-boundary semantics
	int			movekeys;		//Patch 3045: PMKEYS_* bits, what a jump did to the keys (the new ahop only); carried
	float		movelegs;		//and the milliseconds left with the legs drawn up after it; carried
} playermove_t;

/* Patch 3045: what the new ahop carries from tick to tick beside everybody's state (mover.h: dropped, back_left, speed_on, the
   speed key in held, from_jump, up_from_air; legs_ms is movelegs). 0 for every other kind of play and on the old mover. */
#define PMKEYS_FORWARD		(1<<0)	//taken away by a jump and not let go since
#define PMKEYS_BACK			(1<<1)
#define PMKEYS_LEFT			(1<<2)
#define PMKEYS_RIGHT		(1<<3)
#define PMKEYS_MEMORY		4		//shift, two bits: ticks for which the back key is still remembered
#define PMKEYS_SPEEDON		(1<<6)	//the speed key acts
#define PMKEYS_SPEEDHELD	(1<<7)	//and was pressed in the last tick
#define PMKEYS_JUMPED		(1<<8)	//in the air since a jump
#define PMKEYS_AIRSTAND		(1<<9)	//gets up since a floor close below was met in the air
#define PMKEYS_WALKON		(1<<10)	//the walk key acted in the last tick
#define PMKEYS_ALL			((1<<11)-1)
#define PMLEGS_MAX			1000	//ms, for whoever reads a stored value
//One number for the server's word to the client about it: the bits, the ticks left with the legs drawn up, and that the kind of
//play has any of this. Small enough for a QC float.
#define PMKEYS_WIRELEGS		11		//shift, eight bits
#define PMKEYS_WIREON		(1<<19)
qboolean PMMover_WalkKey(void);		//does the kind of play in movevars have the walk key (BUTTON_WALK)?
//The keys as recordings and TAS tapes write them: 1 jump, 2 crouch, 4 the speed key, 8 the walk key
#define PMKEYS_PACKED_MAX (PMMover_WalkKey() ? 15 : 7)
int PMMover_PackButtons(quint64_t buttons);
int PMMover_UnpackButtons(int packed);
qboolean PMMover_KeyRules(void);	//does the kind of play in movevars take keys away?
float PMMover_TopSpeed(int keys);	//of the last tick, by these stored bits: sprint or walk key or neither. 0: this kind of play has neither
int PMMover_KeysToWire(int keys, float legs);	//0 if it does not
void PMMover_KeysFromWire(int wire, int *keys, float *legs);	//leaves *legs alone if it means the same number of ticks
qboolean PMMover_KeysThatAct(const pmsourcestate_t *state, qboolean onground, float *forward, float *side, int *buttons);	//TAS help: what the next tick acts on; true = the crouch counts as held
//Patch 3045, only for the numbers of the new movement: what the next tick will do with these keys, for the TAS help...
float PMMover_KeySpeed(const pmsourcestate_t *state, qboolean onground, float forward, float side, int buttons);
float PMMover_NextAirGrip(const pmsourcestate_t *state, const vec3_t velocity, qboolean crouches);	//0 = cannot be told
double PMMover_SpeedAfter(const pmsourcestate_t *state, const vec3_t velocity, qboolean onground, float forward, float side, int buttons, float yaw);	//squared, flat
int PMMover_GroundEnt(void);	//...and which physent the player in pmove stands on, or -1

//Patch 882: what a limitmovement trigger forbids: its spawnflags >> 13.
#define PMLIM_FORWARD	1
#define PMLIM_LEFT		2
#define PMLIM_RIGHT		4
#define PMLIM_BACK		8
#define PMLIM_JUMP		16
#define PMLIM_CROUCH	32
#define PMLIM_BHOP		64
#define PMLIM_WALK		128	//Momentum's walk key, AHOP only: BUTTON_WALK
#define PMLIM_SPRINT	256	//Momentum's sprint key: BUTTON_SPEED, CS:S's shift-walk
#define PMLIM_LANDMAX	1000000	//landticks saturates here

/* FTESurf Patch 346: bump on ANY change to the movement or the trace layer that can
   alter a trajectory.  Recordings pin it (`pmsrcver` in the pin text); a verifier
   running a different number cannot vouch for a replay and must say so.
   Patch 492/538: versions 1/2 retain drift-only water and their original
   fixrampbugs clip cycle. Live version 3 adds swimming at either ramp setting.
   Patch 756: version 5 keeps a linked portal landing's exact position.
   Patch 758: version 6 keeps moving when the hull clears a linked door's front.
   Patch 764: version 7 traces a static prop's .phy hull as its convex pieces.
   Patch 813: version 8 recovers a surfer whose retrace hits the same face again at fraction 0.
   Patch 888: version 9 traces a .phy hull whose 16-bit indices wrapped as it really is.
   Patch 882: version 10 honours momlimit/momcool/momslide (Momentum's limitmovement and slide triggers).
   Patch 916: version 11 adds Source water-lip assist and ceiling eye clearance.
   Patch 1713: version 15 zeroes vertical speed whenever the player is found to stand on something, as Source does.
   Patch 1748: version 16 traces a far brush's bevels rebuilt about itself (BIH_BRUSHPAIR); a map with none pins 15.
   Patch 1812: version 17 sweeps a box against a Source prop model's .phy convex pieces as brushes (its vphysalt, as
   static props since 7), not the hull's triangle prisms (before Patch 888's twin); it pins 17 on every map.
   Version 18 picks the normal of a Source BSP brush box sweep before applying the collision epsilon.
   Patch 2150: version 19 collides a static prop the map places at a scale (sprp v11+) at that scale, as Source and
   Strata do (BIH_MODELSCALED); before it such a prop was drawn scaled and collided at 1.  A map with none moves as 18
   and the server records 18 there (SV_SourceVersion), so its runs stay comparable and older readers keep reading them. */
/* Version 20 keeps a player's upright hull above the sill of a rolled door.
   Version 21 keeps it between the jambs of an upright door.
   Version 22 checks a lateral fit before a quarter-turn.
   Version 23 commits a jamb fit only with its crossing.
   Version 24 uses Momentum's airborne duck crop and carried surface friction in Surf. */
#define PMSRC_OLDMOVER 24	//the last number of the movement before this one. Patch 3054: it is gone, recordings with such a number are not
/* Patch 3042: the new player mover (mover.h, pm_mover.c) has numbers of its own, one for each kind of play it runs.
   One bhop number serves the maps that had 18, 19 or 23: scaled props and linked doors collide right from 19 and 23 on,
   and those rules do nothing on a map without them. Whoever asks for a kind of play asks PMSRC_PLAY, not "24 or more". */
#define PMSRC_NEWBHOP 25
#define PMSRC_NEWSURF 26
#define PMSRC_NEWAHOP 27	//Patch 3045: with a leaderboard of its own
#define PMSRC_NEWTRICK 28	//the practice maps for tricks: bhop's rules with a landing of their own
#define PMSRC_NEWHL2 29	//both Half-Life 2 profiles; their settings and *movementprofile say the rest
#define PMSRC_NEWREST 30	//everything else, by its settings: climb, kz, rj, sj, conc, df, Battle, Bomb, no mode
/* Patch 3087: Surf as Momentum's recordings have it: the view's yaw as the player's mouse made it instead of in 65536 steps
   (usercmd_t.fineyaw), the edges of ramps (com_bih.c, BIH_SweepExact), nothing left over from rounding (mover.h, exact), and
   a fall past the lip of a ledge (check_lip). 26 stays as it was for its recordings. */
#define PMSRC_EXACTSURF 31
#define PMSRC_IS_EXACT(version) ((version) == PMSRC_EXACTSURF)
#define PMSRC_VERSION 31	//the highest number this engine runs
/* The trial of the new player mover (server setting pm_mover_trial). Its number is this
   plus the one the map has with the old mover, so a client knows the kind of play from it. Far above the real ones: an
   engine without the trial, a checker of recordings and an older client all refuse it. */
#define PMSRC_TRIAL_BASE 1000
//Patch 3075: 1000 + today's Surf number. Keep the old 1024 trial exact in recordings and projects.
#define PMSRC_TRIAL_LIP 1026
#define PMSRC_IS_TRIAL(version) ((version) >= PMSRC_TRIAL_BASE)
//Only in recordings from Patch 3042 to 3053: this and an old number is a run on the OLD movement, on a map that was on trial.
#define PMSRC_TRIAL_OLDMARK 2000
#define PMSRC_PINPLAYS(pinned) ((pinned) >= PMSRC_TRIAL_OLDMARK ? (pinned) - PMSRC_TRIAL_OLDMARK : (pinned))
qboolean PM_TrialMap(void);	//pm_mover_trial is on for this map, here or on the server: nothing of it leaves the PC (pr_bgcmd.c)
#define PMSRC_IS_NEW(version) ((version) > PMSRC_OLDMOVER)	//runs in pm_mover.c, on trial or not
//the old mover's number for the same kind of play: 24 is Surf
#define PMSRC_PLAY(version) ((version) == PMSRC_TRIAL_LIP ? 24 : PMSRC_IS_TRIAL(version) ? (version) - PMSRC_TRIAL_BASE : (version) == PMSRC_NEWSURF || (version) == PMSRC_EXACTSURF ? 24 : PMSRC_IS_NEW(version) ? 18 : (version))
//Does this engine run it? 0: a server from before the numbers.
#define PMSRC_KNOWN(version) ((version) == PMSRC_TRIAL_LIP || (((version) <= PMSRC_VERSION || (PMSRC_IS_TRIAL(version) && (version) <= PMSRC_TRIAL_BASE + PMSRC_OLDMOVER)) && PMSRC_IS_NEW(version)))
#define PMSRC_NEWBHOP_MAXVELOCITY "100000"	//Momentum's sv_maxvelocity in bhop; Surf and ahop have 3500 there as here

typedef struct {
	//standard quakeworld
	float gravity;
	float stopspeed;
	float maxspeed;
	float spectatormaxspeed;
	float accelerate;
	float airaccelerate;
	float wateraccelerate;
	float friction;
	float waterfriction;
	float flyfriction;
	float entgravity;

	//extended stuff, sent via serverinfo
	float bunnyspeedcap;
	float watersinkspeed;
	float ktjump;
	float edgefriction; //default 2
	int	walljump;
	qboolean slidefix;
	qboolean airstep;
	qboolean pground;
	qboolean stepdown;
	qboolean slidyslopes;
	qboolean autobunny;
	qboolean bunnyfriction;	//force at least one frame of friction when bunnying.
	int stepheight;

	qbyte coordtype;	//FIXME: EZPEXT1_FLOATENTCOORDS should mean 4, but the result does not match ezquake/mvdsv's round-towards-origin which would result in inconsistencies. so player coords are rounded inconsistently.

	unsigned int	flags;

	//FTESurf: Counter-Strike: Source movement parameters (pm_player.c).
	//APPEND ONLY.  All are pushed through serverinfo like the other pm_*
	//extended movevars, so client prediction and the server agree.
	int		physicsmode;		//PHYSMODE_*. 0 keeps QuakeWorld's pmove.c untouched.
	int		agprofile;		//authoritative closed profile rate (100/250), zero is unbound
	float	ticrate;			//fixed physics step, seconds. 0.015 == 66.666.. Hz
	float	maxairspeed;		//30. The surf budget.
	float	jumpvelocity;		//301.9933774 == sqrt(2*800*57): Momentum's jump, 57 high at gravity 800
	float	standablenormal;	//0.7 -- normal.z below this is a surf ramp
	float	bounce;				//sv_bounce, for the airborne wall-clip overbounce
	float	maxvelocity;		//3500, clamped PER AXIS. Follows sv_maxvelocity unless pm_maxvelocity overrides.
	float	standheight;		//62 -- the height of Momentum's player, NOT CS:S's 72
	float	duckheight;			//45 -- the same, crouched. 62-45 = 17, but see viewscale below
	float	duckspeed;			//0.34 speed modifier while ducked
	float	viewheight;			//64 -- eye above the feet standing
	float	duckviewheight;		//47 -- eye above the feet ducked
	float	noclipspeed;		//4 -- noclip flies at this * maxspeed
	float	stamina;			//0/1: do jumps tire the player? The rules are in pm_stamina.h
	float	staminajumpcost;	//percent weaker right after a jump, 0 == a jump does not tire
	float	staminalandcost;	//does nothing (Patch 3034). Recordings, pins and tools know its name and place
	float	staminarecovery;	//percentage points that come back per second
	float	normalizejump;		//Momentum mom_mv_normalize_jump_height. 0 == stock Source's variable jump.
	float	jumpaddrise;		//FTESurf Patch 241. 0 == the jump discards upward speed it was handed. 1 == build-38, adds to it.
	float	jumpzoffset;		//Momentum sv_jump_z_offset, 1.5. Takeoff is PINNED this far above the ground, not raised by it.
	float	walkspeed;			//CS:S's slow walk. Scales maxspeed while the speed button is held.
	float	walkkeyspeed;		//Patch 3045: the same for the walk key, which only the new ahop has. 0: no such key
	float	crouchroom;			//Patch 3065: getting up never puts anybody into a prop. 0: a server or recording from before it
	float	groundtracedist;	//Momentum sv_considered_on_ground. How far down the floor is looked for. 2 == Source.
	float	bumpcount;			//Momentum sv_ramp_bumpcount, 8. The most traces one tick's move may take; Source ships 4.
	float	snaptoground;		//Momentum sv_snap_to_ground. 0: a walker is never put back down onto a floor that falls away.
	float	groundquadrants;	//Momentum mom_mv_check_ground_quadrants. The four sub-box ground retest.
	float	fixslopes;			//Momentum sv_slope_fix. Adopt a landing collision only when it GAINS 2d speed.
	float	fixedges;			//Momentum sv_edge_fix. Do not ground on a plane you would edgebug off next tick.
	float	fixrampbugs;		//Momentum sv_ramp_fix. Recover from a movement trace that starts solid instead of stopping dead.
	float	rampretrace;		//Momentum sv_ramp_initial_retrace_length, 0.2. How far to nudge out along a recovered plane.
	float	viewscale;			//0.5 for every CS-based mode, as in Momentum.
								//The mid-air duck moves the ORIGIN by viewscale*(standheight-duckheight),
								//not by the whole difference: the box shrinks from the top AND the bottom,
								//8.5 each at 62/45.
								//Patch 241 went by plain Source instead and concluded "the FULL delta, not
								//half", which is why a crouch-jump used to lift the feet by 18.
	float	ladders;			//FTESurf Patch 260. 0 disables the ladder mover entirely.
	float	ladderdampen;		//Momentum sv_ladder_dampen, 0.2 -- how much sideways motion is
								//damped when you approach the rungs at a glancing angle.
	float	ladderangle;		//Momentum sv_ladder_angle, -0.707 (cos 135). The incidence
								//cosine below which ladderdampen starts applying.
	float	slide;				//FTESurf Patch 280. pm_slide: honour func_slide. 0 leaves every slide
								//physent's flag byte unread, which is the pre-280 mover exactly.
	int		sourceversion;		//Patch 538: live serverinfo or replay pmsrcver. <3 retains the old water drift.
	int		profilekind;		//Patch 1589: PMPROFILE_* of *movementprofile, 0 for none
	qboolean noclipsmooth;	// WOS allows the per-command smooth noclip button.
	float	noclipsmoothtau;	//FTESurf Patch 2301: this player's smooth-noclip time constant, seconds; 0 = 0.055
} movevars_t;
float PM_NoclipSmoothTau(const char *ms);	//FTESurf Patch 2301: userinfo "ncsmooth" (ms to 90%) -> seconds, 0 if unset

#define PHYSMODE_QUAKEWORLD	0
#define PHYSMODE_SOURCE		1
#define PHYSMODE_AG		2

//pmsourcestate_t is declared in protocol.h -- client.h needs it and is
//included before this header (client/quakedef.h:186 vs :196).
void PMPlayer_Store(pmsourcestate_t *to);	//out of pmove, and back into it
void PMPlayer_Restore(const pmsourcestate_t *from);
void PMPlayer_FollowServer(pmsourcestate_t *s, const vec3_t mins, const vec3_t maxs, float servereye);	//client: the posture the server's box shows
float PMPlayer_PostureEye(void);	//the eye by the posture alone, without a look at the ceiling
float PMPlayer_DrawnEye(float eye, float ceiling, float feet);	//display only: held below a ceiling that stays where it is

#define MOVEFLAG_VALID							0x80000000	//to signal that these are actually known. otherwise reserved.
//#define MOVEFLAG_Q2AIRACCELERATE				0x00000001
#define MOVEFLAG_NOGRAVITYONGROUND				0x00000002	//no slope sliding
//#define MOVEFLAG_GRAVITYUNAFFECTEDBYTICRATE	0x00000004	//apply half-gravity both before AND after the move, which better matches the curve
#define MOVEFLAG_QWEDGEBOX						0x00010000	//calculate edgefriction using tracebox and a buggy start pos
#define MOVEFLAG_QWCOMPAT						(MOVEFLAG_NOGRAVITYONGROUND|MOVEFLAG_QWEDGEBOX)

extern	movevars_t		movevars;
extern	playermove_t	pmove;
//Patch 1467: the movement code reads pmove and movevars through these (pm_thread.h): the globals above unless
//a tas_rollout_batch worker bound its own
extern	FTE_TLS playermove_t	*pm_ctx;
extern	FTE_TLS movevars_t		*mv_ctx;
extern	FTE_TLS int				pm_threadabort;	//a worker met something only the main thread may do (a model load)
void PM_PrepareThreads(void);				//main thread, before workers move: lazy lookups done
void PM_InitBoxHull(void);
void PM_NoclipStep(vec3_t direction, float speed, float dt);
void PM_ThreadBind(playermove_t *pm, movevars_t *mv);	//NULL, NULL: the globals again
size_t PM_ThreadStateSize(void);			//pmovetst.c's box hull and carve state
void PM_PortalAxes(const vec3_t angles, vec3_t f, vec3_t r, vec3_t u);	//Patch 2835: AngleVectors, remembered; r and u may be NULL
void PM_ThreadState(void *state);			//NULL: the main one
size_t PMPlayer_ThreadStateSize(void);		//the memory of a command (pm_player.c)
void PMPlayer_ThreadStateCopy(void *state);	//fills it from the main thread's, which waits
void PMPlayer_ThreadState(void *state);

/* Optional pre-input edits. Unselected fields retain their baseline values.
   This is a mover boundary, not an acknowledgement or a full-state restore. */
#define PMPI_BODY          1
#define PMPI_MODE          2
#define PMPI_DUCK          4
#define PMPI_HOLD          8   // zero command duration, not a universal body freeze
#define PMPI_CLEARCARRIER 16
#define PMPI_ALL          31
/* P1211: movevars, not playermove_t, so CSQC_PredictPlayerPreMove applies it and
   PM_ApplyPreInput never sees it. QC sets it only when predinput_version >= 1211:
   an older engine rejects the whole mask over an unknown bit. */
#define PMPI_GRAVITY      32
/* P2973: pmove.msec_carry, applied by the same function; predinput_version >= 2973. */
#define PMPI_CARRY        64
/* P3089: pmove.momlimit, applied by the same function; predinput_version >= 3089. */
#define PMPI_LIMIT       128

typedef struct
{
	int flags;
	vec3_t origin, velocity;
	int onground, pm_type, forceduck; // forceduck: 1 stand, 2 duck (server policy)
} pmpreinput_t;
qboolean PM_ApplyPreInput(playermove_t *move, const pmpreinput_t *input);

void PM_PlayerMove (float gamespeed);
float PM_CommandYaw (const usercmd_t *cmd);	//Patch 3087: cmd->fineyaw where the movement goes by it and it belongs to cmd->angles, else those
void PM_Init (void);
void PM_InitBoxHull (void);
void PM_AddTouchedEnt (int num);

//Patch 3045: Source movement (PHYSMODE_SOURCE), pm_player.c. PM_PlayerMove gives it the whole command.
void PMPlayer_Command (float gamespeed);
//What others want to know of one command: switched on before it, asked after it. No part of the player.
void PMPlayer_WatchGravity(qboolean on);	//did a gravity that game code changed make a difference?
qboolean PMPlayer_GravityMattered(void);
void PMPlayer_WatchContacts(qboolean on);	//which ramp or wall was met? For the TAS tools
qboolean PMPlayer_MetWall(void);			//ask it before PMPlayer_Contact
int PMPlayer_Contact(vec3_t normal, float *distance, vec3_t point);	//0 none, 1 the map, 2 an entity, 3 cannot be told
qboolean PMPlayer_Crashed(const vec3_t before, const vec3_t after);	//was that run into a wall a crash?
float PMPlayer_KeySpeed(const pmsourcestate_t *state, qboolean onground, float forward, float side, int buttons);	//u/s these keys ask for
void PMPlayer_Init (void);		//registers pm_selftest
void PMPlayer_TestSettings (int number);	//movevars as the game's files set them for a new number, for the fixed tests

void PM_CategorizePosition (void);
int PM_HullPointContents (hull_t *hull, int num, vec3_t p);

int PM_ExtraBoxContents (vec3_t p);	//Peeks for HL-style water.
int PM_LadderEntPlane (vec3_t origin, vec3_t normal);	//FTESurf Patch 1655: a GoldSrc ladder brush's own plane
int PM_PointContents (vec3_t point);
qboolean PM_TestPlayerPosition (vec3_t point, qboolean ignoreportals);
qboolean PM_AnyPortals (void);	//FTESurf Patch 206: the movement's plain trace sites need to know
qboolean PM_JambHeld (vec3_t dir);	//Patch 3064: a trace since the last call was held at the exit of a door
#ifndef __cplusplus
struct trace_s PM_PlayerTrace (vec3_t start, vec3_t stop, unsigned int solidmask);
struct trace_s PM_PlayerTraceWithContact (vec3_t start, vec3_t stop, unsigned int solidmask, qboolean *contact);
struct trace_s PM_TurnTrace(vec3_t start, vec3_t end, const physent_t *door);
//FTESurf Patch 203: PM_PlayerTrace, plus "and if that hit a portal, go through it
//and re-trace from the far side".  Was static to pmove.c because QuakeWorld's
//PM_SlideMove was its only caller; the Source movement is now a second one.  *tookportal
//comes back as the fraction of the ORIGINAL segment that was spent reaching the
//portal plane -- 0 when nothing was traversed -- and on a traversal pmove.angles
//and pmove.velocity have already been rewritten into the far side's frame.
struct trace_s PM_PlayerTracePortals (vec3_t start, vec3_t end, unsigned int solidmask, float *tookportal);
#endif

