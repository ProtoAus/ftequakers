/* FTESurf Patch 3036: pm_moverbox, the player movement as a black box.  Included by sv_ccmds.c.

   A text file goes in, a text file comes out: a state, the settings and the pressed keys on one side, the whole
   state after every tick on the other.  A developer's tool.  It calls PM_PlayerMove as the server and pm_recsim do
   and changes nothing in the movement; no game code uses it.

     pm_moverbox <in> momstep/<out>.txt [bits] [contacts] [gravity]
     pm_moverbox record <file.rec> momstep/<in>.txt momstep/<want>.txt [first] [count]
     pm_moverbox names

   THE INPUT, line by line; everything after # is a comment:
     set <setting>=<value> ...   settings.  Before the first `case`: for the whole file.  After it: until the next `case`.
     case <name>                 a new case: the file's settings, the plain state (hanging in the air at 0 0 0), no keys.
     state <field>=<value> ...   the state to begin with.  What is not named stays.
     do [ticks] <name>=<value>   runs that many ticks (1), the same command each time.  Keys and view angles stay
                                 until they are changed; a state field given here is written before the first of them.
     fields <name> ...           the columns of the `row` lines: `case`, `tick`, any field or setting, or - for none.
     row <values> [<name>=<v>]   a case of one tick on one line.  Later names win over the columns.

   VALUES: 1.5, or 1.5:3fc00000, or :3fc00000 -- the eight digits are the float's bits and win.  Whole numbers are
   plain.  Buttons may be words: jump+duck.

   THE OUTPUT is itself an input file: `set` (every setting), `fields`, and one `row` a tick with the whole state after
   that tick and the command it was given.  So any of its rows can be put into a new file and goes on from there.
   `bits` leaves out the readable numbers.  `contacts` adds a comment line for each surface a trace of the tick met.
   `gravity` asks the server's question at every tick: did a changed gravity really alter it?  `# gravity mattered` = yes.

   `record` replays a recording as pm_recsim does and writes both sides of it: what the replay gave the mover for
   `count` commands from command `first` on (as a `case` for this command), and the states it got back (as this
   command's output).  Running the first must give the second, bit for bit. */

typedef struct
{
	const char *name;
	qbyte sect;		//'s' state, 'k' command, 'r' result, 'm' setting
	qbyte type;
	union { float *f; int *i; unsigned int *u; qboolean *q; qbyte *y; } at;
	const char *what;
} mbfield_t;
enum { MB_F, MB_I, MB_U, MB_Q, MB_Y };

static struct
{
	//the command
	float	ms, ang[3];
	int		buttons, forward, side, up, trigladder;
	//what the mover does not keep under these names
	int		groundent;
	float	gamespeed, tracecv[3];
} mb;

#define MB_FL(n,m,w)	{n, MBSECT, MB_F, {.f = &(m)}, w}
#define MB_IN(n,m,w)	{n, MBSECT, MB_I, {.i = &(m)}, w}
#define MB_UN(n,m,w)	{n, MBSECT, MB_U, {.u = &(m)}, w}
#define MB_QB(n,m,w)	{n, MBSECT, MB_Q, {.q = &(m)}, w}
#define MB_BY(n,m,w)	{n, MBSECT, MB_Y, {.y = &(m)}, w}
#define MB_V3(a,b,c,m,w)	MB_FL(a,(m)[0],w), MB_FL(b,(m)[1],""), MB_FL(c,(m)[2],"")
static const mbfield_t mb_fields[] =
{
#define MBSECT 's'
	MB_V3("x", "y", "z", pmove.origin, "position of the feet"),
	MB_V3("vx", "vy", "vz", pmove.velocity, "velocity, units a second"),
	MB_V3("basevx", "basevy", "basevz", pmove.basevelocity, "motion of what carries the player (belts, lifts)"),
	MB_QB("onground", pmove.onground, "1: stands on something"),
	MB_IN("groundent", mb.groundent, "entity number underfoot, 0 the world, -1 none.  No tick reads it"),
	MB_V3("groundnx", "groundny", "groundnz", pmove.groundnormal, "plane underfoot, or the last one met"),
	MB_FL("grip", pmove.surfacefriction, "of the surface, as the last tick left it.  1 is plain, 0 counts as 1"),
	MB_IN("pmtype", pmove.pm_type, "0 normal, 1/2 flying observer, 3 dead, 4 flying, 5 none, 6 frozen"),
	MB_QB("ducked", pmove.ducked, "1: has the small box"),
	MB_QB("ducking", pmove.ducking, "1: on the way down or up"),
	MB_FL("ducktime", pmove.ducktime, "milliseconds, counts down from 1000"),
	MB_FL("staminams", pmove.stamina, "milliseconds until rested after a jump"),
	MB_IN("oldbuttons", pmove.oldbuttons, "the buttons of the tick before (numbers as in `buttons`)"),
	MB_QB("jumpheld", pmove.jump_held, "QuakeWorld and pm_autobunny: jump is held"),
	MB_IN("jumpmsec", pmove.jump_msec, "QuakeWorld: since the last jump"),
	MB_IN("landticks", pmove.landticks, "ticks since the last landing"),
	MB_IN("movekeys", pmove.movekeys, "new ahop: 1 forward, 2 back, 4 left, 8 right taken away by a jump, 16 and 32 ticks the back key is remembered, 64 sprint on, 128 and held, 256 jumped, 512 stood up in the air"),
	MB_FL("movelegs", pmove.movelegs, "new ahop: milliseconds left with the legs drawn up after a jump"),
	MB_IN("waterlevel", pmove.waterlevel, "0 dry, 1 feet, 2 waist, 3 eyes"),
	MB_IN("watertype", pmove.watertype, "contents number of that water"),
	MB_FL("waterjumptime", pmove.waterjumptime, "QuakeWorld: climb out of the water, seconds left"),
	MB_FL("wjtime", pmove.waterjumpremaining, "Source and GoldSrc: climb out of the water, seconds left"),
	MB_FL("wjx", pmove.waterjumpdir[0], "and its push"),
	MB_FL("wjy", pmove.waterjumpdir[1], ""),
	MB_QB("agwaterjump", pmove.agwaterjump, "GoldSrc: that climb is on"),
	MB_QB("ladder", pmove.srcladder, "1: on a ladder"),
	MB_V3("laddernx", "ladderny", "laddernz", pmove.srcladdernormal, "its plane"),
	MB_FL("rampoff", pmove.rampoff, "seconds since the last ramp"),
	MB_FL("rampcontact", pmove.rampcontact, "1: on a ramp"),
	MB_FL("boardcount", pmove.boardcount, "ramps met so far"),
	MB_FL("carry", pmove.msec_carry, "seconds of command time not yet run"),
	MB_V3("portalx", "portaly", "portalz", pmove.portaloffset, "eye offset after a rotated portal"),
	MB_IN("momlimit", pmove.momlimit, "bits a map trigger forbids: 1 forward, 2 left, 4 right, 8 back, 16 jump, 32 duck, 64 hops, 128 walk key, 256 speed key"),
	MB_FL("momcool", pmove.momcool, "seconds between hops under 64"),
	MB_IN("momslide", pmove.momslide, "bits of a map's slide trigger: 1 stays on, 2 may jump, 4 no gravity, 8 active"),
	MB_V3("minx", "miny", "minz", pmove.player_mins, "the player's box.  Source and GoldSrc take the height from the settings; GoldSrc's z is the middle"),
	MB_V3("maxx", "maxy", "maxz", pmove.player_maxs, ""),
	MB_QB("capsule", pmove.capsule, "1: a capsule instead of a box"),
	MB_V3("gravx", "gravy", "gravz", pmove.gravitydir, "direction of gravity.  Source always takes 0 0 -1"),
	MB_QB("safeknown", pmove.safeorigin_known, "QuakeWorld ladders: a last good place is known"),
	MB_V3("safex", "safey", "safez", pmove.safeorigin, "and where"),
#undef MBSECT
#define MBSECT 'k'
	MB_IN("buttons", mb.buttons, "attack 1, jump 2, duck 8, smooth (noclip) 32, slow 64 (the new ahop's walk key), walk 128 (the speed key)"),
	MB_IN("forward", mb.forward, "move key, units a second, back is negative"),
	MB_IN("side", mb.side, "right is positive"),
	MB_IN("up", mb.up, "swimming and flying"),
	MB_V3("pitch", "yaw", "roll", mb.ang, "view angles, degrees; the mover gets them in steps of 360/65536, but the yaw as it is from movement 31 on"),
	MB_FL("ms", mb.ms, "length of the command in milliseconds, -1: exactly one tick"),
	MB_IN("trigladder", mb.trigladder, "touches a ladder trigger: 1 yes, 0 no, -1 as the map says.  GoldSrc and QuakeWorld climb by it; Source finds ladder brushes"),
#undef MBSECT
#define MBSECT 'r'
	MB_UN("ticks", pmove.ticksrun, "ticks this command ran"),
	MB_FL("ticklen", pmove.tickused, "and their length, seconds"),
	MB_FL("eye", pmove.viewheight, "eye above the feet"),
	MB_QB("onladder", pmove.onladder, "1: moved on a ladder"),
	MB_QB("surfing", pmove.surfing, "1: met a face too steep to stand on"),
	MB_IN("touches", pmove.numtouch, "entities touched"),
	MB_IN("crossings", pmove.portalcrossings, "portals passed"),
	MB_V3("outpitch", "outyaw", "outroll", pmove.angles, "view angles after the tick (a portal turns them)"),
	MB_V3("rampnx", "rampny", "rampnz", pmove.rampnormal, "the ramp met on this tick"),
	MB_V3("boardnx", "boardny", "boardnz", pmove.boardnormal, "the ramp met last"),
	MB_V3("boardvx", "boardvy", "boardvz", pmove.boardvelocity, "and the velocity just before it"),
#undef MBSECT
#define MBSECT 'm'
	MB_IN("mover", movevars.sourceversion, "number of the Source mover, 1 up to this engine's"),
	MB_IN("physmode", movevars.physicsmode, "0 QuakeWorld, 1 Source, 2 GoldSrc (needs a profile)"),
	MB_IN("agprofile", movevars.agprofile, "GoldSrc: ticks a second"),
	MB_IN("profilekind", movevars.profilekind, "0 none, 1 AG, 2 CS 1.6, 3 HL2 before and 4 after its jump limiter"),
	MB_FL("gamespeed", mb.gamespeed, "command time is multiplied by this"),
	MB_FL("ticrate", movevars.ticrate, "length of a tick, seconds"),
	MB_FL("gravity", movevars.gravity, ""),
	MB_FL("entgravity", movevars.entgravity, "the player's own factor on it"),
	MB_FL("stopspeed", movevars.stopspeed, ""),
	MB_FL("maxspeed", movevars.maxspeed, ""),
	MB_FL("spectatormaxspeed", movevars.spectatormaxspeed, ""),
	MB_FL("accelerate", movevars.accelerate, ""),
	MB_FL("airaccelerate", movevars.airaccelerate, ""),
	MB_FL("wateraccelerate", movevars.wateraccelerate, ""),
	MB_FL("friction", movevars.friction, ""),
	MB_FL("waterfriction", movevars.waterfriction, ""),
	MB_FL("flyfriction", movevars.flyfriction, ""),
	MB_FL("bunnyspeedcap", movevars.bunnyspeedcap, ""),
	MB_FL("watersinkspeed", movevars.watersinkspeed, ""),
	MB_FL("ktjump", movevars.ktjump, ""),
	MB_FL("edgefriction", movevars.edgefriction, ""),
	MB_IN("walljump", movevars.walljump, ""),
	MB_QB("slidefix", movevars.slidefix, ""),
	MB_QB("airstep", movevars.airstep, ""),
	MB_QB("pground", movevars.pground, ""),
	MB_QB("stepdown", movevars.stepdown, ""),
	MB_QB("slidyslopes", movevars.slidyslopes, ""),
	MB_QB("autobunny", movevars.autobunny, "jump may be held"),
	MB_QB("bunnyfriction", movevars.bunnyfriction, ""),
	MB_IN("stepheight", movevars.stepheight, ""),
	MB_BY("coordtype", movevars.coordtype, ""),
	MB_UN("flags", movevars.flags, ""),
	MB_FL("maxairspeed", movevars.maxairspeed, ""),
	MB_FL("jumpvelocity", movevars.jumpvelocity, ""),
	MB_FL("standablenormal", movevars.standablenormal, ""),
	MB_FL("bounce", movevars.bounce, ""),
	MB_FL("maxvelocity", movevars.maxvelocity, "on each axis"),
	MB_FL("standheight", movevars.standheight, ""),
	MB_FL("duckheight", movevars.duckheight, ""),
	MB_FL("duckspeed", movevars.duckspeed, ""),
	MB_FL("viewheight", movevars.viewheight, ""),
	MB_FL("duckviewheight", movevars.duckviewheight, ""),
	MB_FL("viewscale", movevars.viewscale, ""),
	MB_FL("noclipspeed", movevars.noclipspeed, ""),
	MB_FL("stamina", movevars.stamina, "1: jumps tire the player"),
	MB_FL("staminajumpcost", movevars.staminajumpcost, ""),
	MB_FL("staminalandcost", movevars.staminalandcost, ""),
	MB_FL("staminarecovery", movevars.staminarecovery, ""),
	MB_FL("normalizejump", movevars.normalizejump, ""),
	MB_FL("jumpaddrise", movevars.jumpaddrise, ""),
	MB_FL("jumpzoffset", movevars.jumpzoffset, ""),
	MB_FL("walkspeed", movevars.walkspeed, ""),
	MB_FL("groundtracedist", movevars.groundtracedist, ""),
	MB_FL("bumpcount", movevars.bumpcount, ""),
	MB_FL("snaptoground", movevars.snaptoground, ""),
	MB_FL("groundquadrants", movevars.groundquadrants, ""),
	MB_FL("fixslopes", movevars.fixslopes, ""),
	MB_FL("fixedges", movevars.fixedges, ""),
	MB_FL("fixrampbugs", movevars.fixrampbugs, "below 2 with mover 1, 2 with mover 2"),
	MB_FL("rampretrace", movevars.rampretrace, ""),
	MB_FL("ladders", movevars.ladders, ""),
	MB_FL("ladderdampen", movevars.ladderdampen, ""),
	MB_FL("ladderangle", movevars.ladderangle, ""),
	MB_FL("slide", movevars.slide, ""),
	MB_QB("noclipsmooth", movevars.noclipsmooth, ""),
	MB_FL("noclipsmoothtau", movevars.noclipsmoothtau, ""),
	MB_FL("trisoup", mb.tracecv[0], "pm_trisoup_bevels"),
	MB_FL("rotboxes", mb.tracecv[1], "pm_rotatedboxhulls"),
	MB_FL("portalcsg", mb.tracecv[2], "pm_portalcsg_scanall"),
	MB_FL("walkkeyspeed", movevars.walkkeyspeed, "new ahop: top speed with the walk key, as a share of maxspeed"),
	MB_FL("crouchroom", movevars.crouchroom, "1 nobody gets up into a prop, 0 as before Patch 3065"),
#undef MBSECT
};
#undef MB_FL
#undef MB_IN
#undef MB_UN
#undef MB_QB
#undef MB_BY
#undef MB_V3
#define MB_COUNT ((int)countof(mb_fields))
//columns of a `row` that are no field
#define MB_COL_NONE	-1
#define MB_COL_CASE	-2
#define MB_COL_TICK	-3

typedef struct
{
	vfsfile_t *f;
	int len;
	char b[1<<16];
} mbout_t;
typedef struct
{
	unsigned int plain[MB_COUNT];	//what a new case starts from; its settings are the file's
	unsigned int block[MB_COUNT];	//settings of the open case
	unsigned int told[MB_COUNT];	//settings a reader of the output knows
	mbout_t *out;
	qboolean bits, contacts, gravity;
	qboolean fresh, boxgiven, safegiven;	//nothing ran yet, and whether its box and last good place were named
	qboolean changed;	//settings since they were checked and told
	char name[64];
	int tick;
	wedict_t *proxy;
	int nhook;
	struct { model_t *model; qboolean (*trace) (struct model_s *model, int hulloverride, const framestate_t *framestate, const vec3_t axis[3], const vec3_t p1, const vec3_t p2, const vec3_t mins, const vec3_t maxs, qboolean capsule, unsigned int against, struct trace_s *trace); } hook[256];
} mbrun_t;
static mbrun_t *mb_run;	//while the command runs

/* ---- text out ------------------------------------------------------------------------------------------- */

static void MB_Flush (mbout_t *o)
{
	if (o->f && o->len)
		VFS_WRITE(o->f, o->b, o->len);
	o->len = 0;
}
static void MB_Char (mbout_t *o, char c)
{
	if (o->len + 128 > (int)sizeof(o->b))
		MB_Flush(o);
	o->b[o->len++] = c;
}
static void MB_Text (mbout_t *o, const char *s)
{
	while (*s)
		MB_Char(o, *s++);
}
static void MB_Float (mbout_t *o, unsigned int b, qboolean bits)
{
	float v;
	int i;
	MB_Char(o, ' ');	//leaves room for a number
	o->len--;
	memcpy(&v, &b, sizeof(v));
	if (bits)
		;
	else if (!b)
		o->b[o->len++] = '0';
	else
	{
		Q_snprintfz(o->b + o->len, 64, "%.9g", v);
		o->len += strlen(o->b + o->len);
	}
	o->b[o->len++] = ':';
	for (i = 28; i >= 0; i -= 4)
		o->b[o->len++] = "0123456789abcdef"[(b >> i) & 15];
}
static unsigned int MB_Get (const mbfield_t *f)
{
	unsigned int b = 0;
	if (f->type == MB_Y)
		return *f->at.y;
	memcpy(&b, f->at.i, sizeof(b));
	return b;
}
static void MB_Put (const mbfield_t *f, unsigned int b)
{
	if (f->type == MB_Y)
		*f->at.y = b;
	else
		memcpy(f->at.i, &b, sizeof(b));
}
static void MB_Field (mbout_t *o, const mbfield_t *f, unsigned int b, qboolean bits)
{
	char t[16];
	if (f->type == MB_F)
		MB_Float(o, b, bits);
	else
	{
		Q_snprintfz(t, sizeof(t), (f->type == MB_U) ? "%u" : "%i", b);
		MB_Text(o, t);
	}
}
static void MB_Named (mbout_t *o, const mbfield_t *f, qboolean bits)
{
	MB_Char(o, ' ');
	MB_Text(o, f->name);
	MB_Char(o, '=');
	MB_Field(o, f, MB_Get(f), bits);
}
//the settings that differ from what the reader was told
static void MB_TellSettings (mbout_t *o, unsigned int *told, qboolean all, qboolean bits)
{
	int i, n = 0;
	for (i = 0; i < MB_COUNT; i++)
	{
		unsigned int b;
		if (mb_fields[i].sect != 'm')
			continue;
		b = MB_Get(&mb_fields[i]);
		if (!all && b == told[i])
			continue;
		told[i] = b;
		if (!(n++ % 8))
			MB_Text(o, n > 1 ? "\nset" : "set");
		MB_Named(o, &mb_fields[i], bits);
	}
	if (n)
		MB_Char(o, '\n');
}
static void MB_TellFields (mbout_t *o)
{
	int i;
	MB_Text(o, "fields case tick");
	for (i = 0; i < MB_COUNT; i++)
		if (mb_fields[i].sect != 'm')
		{
			MB_Char(o, ' ');
			MB_Text(o, mb_fields[i].name);
		}
	MB_Char(o, '\n');
}
static void MB_TellRow (mbout_t *o, const char *name, int tick, qboolean bits)
{
	char t[16];
	int i;
	MB_Text(o, "row ");
	MB_Text(o, name);
	Q_snprintfz(t, sizeof(t), " %i", tick);
	MB_Text(o, t);
	for (i = 0; i < MB_COUNT; i++)
		if (mb_fields[i].sect != 'm')
		{
			MB_Char(o, ' ');
			MB_Field(o, &mb_fields[i], MB_Get(&mb_fields[i]), bits);
		}
	MB_Char(o, '\n');
}

/* ---- contacts: the models' own trace functions, wrapped for one tick --------------------------------------- */

static qboolean MB_Trace (struct model_s *model, int hulloverride, const framestate_t *framestate, const vec3_t axis[3], const vec3_t p1, const vec3_t p2, const vec3_t mins, const vec3_t maxs, qboolean capsule, unsigned int against, struct trace_s *trace)
{
	mbrun_t *r = mb_run;
	mbout_t *o = r->out;
	qboolean ret;
	unsigned int b[14];
	char t[64];
	int i;
	for (i = 0; i < r->nhook && r->hook[i].model != model; i++)
		;
	if (i == r->nhook)
		return false;	//cannot be: only these are wrapped
	ret = r->hook[i].trace(model, hulloverride, framestate, axis, p1, p2, mins, maxs, capsule, against, trace);
	if (trace->fraction == 1 && !trace->startsolid)
		return ret;
	memcpy(b, &trace->fraction, 4);
	memcpy(b+1, trace->plane.normal, 12);
	memcpy(b+4, &trace->plane.dist, 4);
	memcpy(b+5, p1, 12);
	memcpy(b+8, p2, 12);
	memcpy(b+11, &mins[2], 4);
	memcpy(b+12, &maxs[2], 4);
	MB_Text(o, "# contact ");
	MB_Text(o, r->name);
	Q_snprintfz(t, sizeof(t), " %i", r->tick + 1);
	MB_Text(o, t);
	MB_Text(o, trace->allsolid ? " allsolid" : trace->startsolid ? " startsolid" : " hit");
	for (i = 0; i < 13; i++)
	{	//fraction, plane, from, to, box
		MB_Char(o, ' ');
		MB_Float(o, b[i], r->bits);
	}
	MB_Char(o, ' ');
	MB_Text(o, model == sv.world.worldmodel ? "world" : model->name);
	MB_Char(o, '\n');
	return ret;
}
static void MB_Unhook (mbrun_t *r)
{
	while (r->nhook > 0)
	{
		r->nhook--;
		r->hook[r->nhook].model->funcs.NativeTrace = r->hook[r->nhook].trace;
	}
}
static void MB_Hook (mbrun_t *r)
{
	int i;
	for (i = 0; i < pmove.numphysent && r->nhook < (int)countof(r->hook); i++)
	{
		model_t *m = pmove.physents[i].model;
		if (!m || !m->funcs.NativeTrace || m->funcs.NativeTrace == MB_Trace)
			continue;
		r->hook[r->nhook].model = m;
		r->hook[r->nhook].trace = m->funcs.NativeTrace;
		r->nhook++;
		m->funcs.NativeTrace = MB_Trace;
	}
}

/* ---- one command ------------------------------------------------------------------------------------------ */

//groundent as the entity's number, as a QC program would see it
static void MB_ReadGround (void)
{
	mb.groundent = (pmove.onground && pmove.groundent >= 0 && pmove.groundent < pmove.numphysent) ?
		(int)pmove.physents[pmove.groundent].info : -1;
}
//Settings that this engine never runs with, or that would end the server.
static const char *MB_Refusal (void)
{
	int i;
	for (i = 0; i < MB_COUNT; i++)
		if (mb_fields[i].sect == 'm' && mb_fields[i].type == MB_F && !isfinite(*mb_fields[i].at.f))
			return va("the setting %s is not a number", mb_fields[i].name);
	if (movevars.physicsmode == PHYSMODE_AG || movevars.agprofile)
		return PMAg_ContextValid(&movevars) ? NULL : "GoldSrc needs one of the profiles ag-100, ag-250, ag-1000, cs16, and mover 1";
	if (movevars.physicsmode != PHYSMODE_SOURCE)
		return movevars.physicsmode == PHYSMODE_QUAKEWORLD ? NULL : "no such physmode (0, 1 or 2)";
	if (movevars.profilekind && !PM_ProfileHL2(movevars.profilekind))
		return "no such profilekind for Source (0, 3 or 4)";
	if (!PMSRC_KNOWN(movevars.sourceversion))
		return va("no such mover (%i to %i, or %i and more for one on trial)", PMSRC_OLDMOVER+1, PMSRC_VERSION, PMSRC_TRIAL_BASE);
	return NULL;
}
static void MB_Command (mbrun_t *r)
{
	float tick = movevars.ticrate < 0.001f ? 0.015f : movevars.ticrate;
	int k;

	if (r->fresh)
	{
		if (!r->boxgiven)
			pmove.player_maxs[2] = movevars.standheight;
		if (!r->safegiven)
		{
			VectorCopy(pmove.origin, pmove.safeorigin);
			pmove.safeorigin_known = true;
		}
		r->fresh = false;
	}
	for (k = 0; k < 3; k++)
	{
		recsim_tracecv[k]->value = mb.tracecv[k];
		recsim_tracecv[k]->ival = (int)mb.tracecv[k];
	}

	memset(&pmove.cmd, 0, sizeof(pmove.cmd));
	pmove.cmd.msec = mb.ms >= 0 ? mb.ms : tick * 1000.0f / mb.gamespeed;
	pmove.cmd.forwardmove = mb.forward;
	pmove.cmd.sidemove = mb.side;
	pmove.cmd.upmove = mb.up;
	pmove.cmd.buttons = (unsigned int)mb.buttons;
	for (k = 0; k < 3; k++)
		pmove.cmd.angles[k] = SV_RecSim_AngleShort(mb.ang[k]);
	if (PMSRC_IS_EXACT(movevars.sourceversion))
	{	//Patch 3088
		pmove.cmd.angles[1] = ANGLE2CODE(mb.ang[1]);
		pmove.cmd.fineyaw = mb.ang[1];
	}

	//what is around the player, as SV_RunCmd and pm_recsim collect it
	pmove.numphysent = 1;
	pmove.physents[0].model = sv.world.worldmodel;
	pmove.skipent = -1;
	pmove.world = &sv.world;
	for (k = 0; k < 3; k++)
	{
		pmove_mins[k] = pmove.origin[k] - 256;
		pmove_maxs[k] = pmove.origin[k] + 256;
	}
	pmove.onladder = false;
	if (r->proxy)
	{
		r->proxy->xv->pmove_flags = (int)r->proxy->xv->pmove_flags & ~PMF_LADDER;
		AddAllLinksToPmove(&sv.world, r->proxy);
		pmove.onladder = ((int)r->proxy->xv->pmove_flags & PMF_LADDER) != 0;
	}
	if (mb.trigladder >= 0)
		pmove.onladder = mb.trigladder != 0;
	pmove.groundent = -1;
	for (k = 0; k < pmove.numphysent && mb.groundent >= 0; k++)
		if (pmove.physents[k].info == (unsigned int)mb.groundent)
			{ pmove.groundent = k; break; }

	if (r->contacts)
		MB_Hook(r);
	if (r->gravity)
		PMPlayer_WatchGravity(true);
	PM_PlayerMove(mb.gamespeed);
	if (r->gravity)
	{
		if (PMPlayer_GravityMattered())
			MB_Text(r->out, "# gravity mattered\n");
	}
	MB_Unhook(r);
	MB_ReadGround();
	r->tick++;
	MB_TellRow(r->out, r->name, r->tick, r->bits);
}

/* ---- text in ---------------------------------------------------------------------------------------------- */

static qboolean MB_IsSpace (char c)
{
	return c == ' ' || c == '\t' || c == '\r';
}
//the next word of a line, cut out in place; NULL at its end
static char *MB_Word (char **line)
{
	char *p = *line, *w;
	while (MB_IsSpace(*p))
		p++;
	if (!*p || *p == '#')
		return NULL;
	for (w = p; *p && !MB_IsSpace(*p); p++)
		;
	if (*p)
		*p++ = 0;
	*line = p;
	return w;
}
static int MB_Find (const char *name)
{	//files name them in the table's order: try the next one first
	static int next;
	int i;
	if (next < MB_COUNT && !strcmp(mb_fields[next].name, name))
		return next++;
	for (i = 0; i < MB_COUNT; i++)
		if (!strcmp(mb_fields[i].name, name))
		{
			next = i + 1;
			return i;
		}
	return -1;
}
static qboolean MB_Buttons (const char *s, unsigned int *b)
{
	static const struct { const char *name; int bit; } words[] =
		{{"none", 0}, {"attack", BUTTON_ATTACK}, {"jump", BUTTON_JUMP}, {"duck", BUTTON_DUCK}, {"walk", BUTTON_SPEED}, {"slow", BUTTON_WALK}, {"smooth", BUTTON_NOCLIP_SMOOTH}};
	size_t i, n;
	*b = 0;
	for (;; s += n + 1)
	{
		n = strcspn(s, "+");
		for (i = 0; i < countof(words); i++)
			if (strlen(words[i].name) == n && !strncmp(words[i].name, s, n))
				break;
		if (i == countof(words))
			return false;
		*b |= words[i].bit;
		if (!s[n])
			return true;
	}
}
static const char *MB_Value (const mbfield_t *f, const char *s, unsigned int *b)
{
	const char *c = strchr(s, ':');
	char *end;
	double d;
	float v;
	if (c)
	{
		int n;
		for (*b = 0, n = 0, c++; *c; c++, n++)
		{
			int h = *c >= '0' && *c <= '9' ? *c - '0' : *c >= 'a' && *c <= 'f' ? *c - 'a' + 10 : *c >= 'A' && *c <= 'F' ? *c - 'A' + 10 : -1;
			if (h < 0 || n == 8)
				return "is not eight hex digits";
			*b = (*b << 4) | h;
		}
		if (n != 8)
			return "is not eight hex digits";
	}
	else if ((f->at.i == &mb.buttons || f->at.i == &pmove.oldbuttons) && ((*s >= 'a' && *s <= 'z')))
		return MB_Buttons(s, b) ? NULL : "is no list of buttons (jump+duck+walk+attack+smooth, none)";
	else
	{
		d = strtod(s, &end);
		if (end == s || *end)
			return "is not a number";
		if (f->type == MB_F)
		{
			v = d;
			memcpy(b, &v, sizeof(v));
		}
		else if (!(d >= -2147483648.0 && d <= 4294967295.0) || floor(d) != d)
			return "is not a whole number";
		else
			*b = d < 0 ? (unsigned int)(int)d : (unsigned int)d;
	}
	if (f->type == MB_F && (*b & 0x7f800000) == 0x7f800000 && !(f->at.f >= pmove.velocity && f->at.f < pmove.velocity + 3))
		return "is not finite";	//only a velocity may be: the mover has a rule for it
	if ((f->type == MB_Q && *b > 1) || (f->type == MB_Y && *b > 255))
		return "is out of range";
	return NULL;
}
static void MB_Assign (mbrun_t *r, int i, unsigned int b)
{
	const mbfield_t *f = &mb_fields[i];
	MB_Put(f, b);
	if (f->sect == 'm')
		r->changed = true;
	else if (f->at.f == &pmove.player_maxs[2])
		r->boxgiven = true;
	else if (f->sect == 's' && (f->at.q == &pmove.safeorigin_known || (f->at.f >= pmove.safeorigin && f->at.f < pmove.safeorigin + 3)))
		r->safegiven = true;
}
//profile=<name>: the mover's own part of it.  Its speeds and heights are the server's, or the file's.
static const char *MB_Profile (mbrun_t *r, const char *name)
{
	const pmprofile_t *p = PM_ProfileBySelector(name);
	r->changed = true;
	if (!p)
	{
		if (strcmp(name, "none"))
			return "is no profile (none, ag-100, ag-250, ag-1000, cs16, hl2-pre, hl2-post)";
		if (movevars.physicsmode == PHYSMODE_AG)
		{
			movevars.physicsmode = PHYSMODE_SOURCE;
			movevars.sourceversion = SV_SourceVersion();
		}
		movevars.agprofile = 0;
		movevars.profilekind = PMPROFILE_NONE;
		return NULL;
	}
	movevars.ticrate = p->tick;
	movevars.profilekind = p->kind;
	movevars.agprofile = p->rate;
	if (PM_ProfileGoldSrc(p->kind))
	{
		movevars.physicsmode = PHYSMODE_AG;
		movevars.sourceversion = PMAG_VERSION;
	}
	else if (movevars.physicsmode != PHYSMODE_SOURCE)
	{
		movevars.physicsmode = PHYSMODE_SOURCE;
		movevars.sourceversion = SV_SourceVersion();
	}
	return NULL;
}
//name=value.  only: 'm' for a `set` line, 0 for any.
static const char *MB_Pair (mbrun_t *r, char *w, char only)
{
	char *e = strchr(w, '=');
	const char *bad;
	unsigned int b;
	int i;
	if (!e)
		return va("%s has no =", w);
	*e++ = 0;
	if (!strcmp(w, "profile") && only == 'm')
	{
		bad = MB_Profile(r, e);
		return bad ? va("%s %s", e, bad) : NULL;
	}
	i = MB_Find(w);
	if (i < 0)
		return va("%s is no field or setting", w);
	if ((only == 'm') != (mb_fields[i].sect == 'm'))
		return only == 'm' ? va("%s is not a setting", w) : va("%s is a setting; it belongs in a `set` line", w);
	bad = MB_Value(&mb_fields[i], e, &b);
	if (bad)
		return va("%s: %s %s", w, e, bad);
	MB_Assign(r, i, b);
	return NULL;
}
static void MB_Reset (mbrun_t *r, qboolean settings)
{
	int i;
	for (i = 0; i < MB_COUNT; i++)
		if (mb_fields[i].sect != 'm')
			MB_Put(&mb_fields[i], r->plain[i]);
		else if (settings)
			MB_Put(&mb_fields[i], r->plain[i]);
	if (settings)
		r->changed = true;
	r->fresh = true;
	r->boxgiven = r->safegiven = false;
	r->tick = 0;
}
static void MB_KeepSettings (unsigned int *to)
{
	int i;
	for (i = 0; i < MB_COUNT; i++)
		if (mb_fields[i].sect == 'm')
			to[i] = MB_Get(&mb_fields[i]);
}
//Checks and prints changed settings before the next tick.
static const char *MB_Settle (mbrun_t *r)
{
	const char *bad;
	if (!(mb.gamespeed > 0.001f && mb.gamespeed <= 100))
		return "gamespeed is out of range";
	if (!r->changed)
		return NULL;
	bad = MB_Refusal();
	if (!bad)
	{
		r->changed = false;
		MB_TellSettings(r->out, r->told, false, r->bits);
	}
	return bad;
}

//The plain start: this server's settings, and a player who hangs in the air at 0 0 0.
extern void SV_SetMoveVars(void);
extern cvar_t sv_gravity, sv_maxspeed, sv_gamespeed;
extern cvar_t pm_bunnyspeedcap, pm_ktjump, pm_slidefix, pm_airstep, pm_pground, pm_stepdown, pm_walljump, pm_slidyslopes, pm_bunnyfriction, pm_autobunny;
static void MB_Plain (mbrun_t *r)
{
	int i;
	SV_SetMoveVars();
	//and what SV_SetQWClientMoveVars adds for a client with nothing special about him
	movevars.gravity = sv_gravity.value;
	movevars.maxspeed = sv_maxspeed.value;
	movevars.bunnyspeedcap = pm_bunnyspeedcap.value;
	movevars.ktjump = pm_ktjump.value;
	movevars.slidefix = (pm_slidefix.value != 0);
	movevars.airstep = (pm_airstep.value != 0);
	movevars.pground = (pm_pground.value != 0);
	movevars.stepdown = (pm_stepdown.value != 0);
	movevars.walljump = pm_walljump.value;
	movevars.slidyslopes = (pm_slidyslopes.value != 0);
	movevars.bunnyfriction = (pm_bunnyfriction.value != 0);
	movevars.autobunny = (pm_autobunny.value != 0);
	movevars.noclipsmoothtau = 0;

	memset(&pmove, 0, sizeof(pmove));
	memset(&mb, 0, sizeof(mb));
	pmove.surfacefriction = 1;
	pmove.pm_type = PM_NORMAL;
	pmove.groundent = -1;
	VectorSet(pmove.player_mins, -16, -16, 0);
	VectorSet(pmove.player_maxs, 16, 16, movevars.standheight);
	VectorCopy(sv.world.g.defaultgravitydir, pmove.gravitydir);
	mb.ms = -1;
	mb.trigladder = -1;
	mb.groundent = -1;
	mb.gamespeed = sv.gamespeed;
	for (i = 0; i < 3; i++)
		mb.tracecv[i] = recsim_tracecv[i]->value;
	for (i = 0; i < MB_COUNT; i++)
		r->plain[i] = r->block[i] = r->told[i] = MB_Get(&mb_fields[i]);
}

/* ---- the recording side: called by SV_RecSim_Run around each command of its open loop ------------------------ */

static struct
{
	mbout_t *in, *want;		//NULL: not recording
	unsigned int told[MB_COUNT], last[MB_COUNT];
	int first, count, done;
	char name[64];
} mb_rec;

static void MB_RecordBefore (int row, float gamespeed)
{
	mbout_t *o = mb_rec.in;
	qboolean start = !mb_rec.done;
	int i, k;
	if (row < mb_rec.first || mb_rec.done >= mb_rec.count)
		return;
	mb.ms = pmove.cmd.msec;
	mb.buttons = pmove.cmd.buttons;
	mb.forward = pmove.cmd.forwardmove;
	mb.side = pmove.cmd.sidemove;
	mb.up = pmove.cmd.upmove;
	for (k = 0; k < 3; k++)
	{
		mb.ang[k] = SHORT2ANGLE(pmove.cmd.angles[k]);
		mb.tracecv[k] = recsim_tracecv[k]->value;
	}
	mb.ang[1] = PM_CommandYaw(&pmove.cmd);	//Patch 3088
	mb.trigladder = -1;
	mb.gamespeed = gamespeed;
	if (start)
	{
		mb.groundent = -1;
		MB_Text(o, "case ");
		MB_Text(o, mb_rec.name);
		MB_Char(o, '\n');
	}
	MB_TellSettings(o, mb_rec.told, start, false);
	MB_TellSettings(mb_rec.want, mb_rec.last, start, false);
	if (start)
	{
		MB_TellFields(mb_rec.want);
		MB_Text(o, "state");
	}
	else
		MB_Text(o, "do 1");
	for (i = 0; i < MB_COUNT; i++)
	{
		if (mb_fields[i].sect == 'm' || (start && mb_fields[i].sect == 'k'))
			continue;
		//what the last tick left needs no word, nor what every command sets afresh
		if (start || (MB_Get(&mb_fields[i]) != mb_rec.last[i] && mb_fields[i].at.f != &pmove.angles[0] &&
				mb_fields[i].at.f != &pmove.angles[1] && mb_fields[i].at.f != &pmove.angles[2] && mb_fields[i].at.q != &pmove.onladder))
			MB_Named(o, &mb_fields[i], false);
	}
	if (start)
	{
		MB_Text(o, "\ndo 1");
		for (i = 0; i < MB_COUNT; i++)
			if (mb_fields[i].sect == 'k')
				MB_Named(o, &mb_fields[i], false);
	}
	MB_Char(o, '\n');
}
static void MB_RecordAfter (int row)
{
	int i;
	if (row < mb_rec.first || mb_rec.done >= mb_rec.count)
		return;
	mb_rec.done++;
	MB_ReadGround();
	MB_TellRow(mb_rec.want, mb_rec.name, mb_rec.done, false);
	for (i = 0; i < MB_COUNT; i++)
		if (mb_fields[i].sect != 'm')
			mb_rec.last[i] = MB_Get(&mb_fields[i]);
}

/* ---- the command ------------------------------------------------------------------------------------------ */

static void SV_RecSim_Run (const char *fname, int stopat, qboolean verify, const char *source_challenge);

static mbout_t *MB_Open (const char *name)
{
	size_t len = strlen(name);
	mbout_t *o;
	vfsfile_t *f;
	if (strncmp(name, "momstep/", 8) || len < 13 || strcmp(name + len - 4, ".txt"))
		{ Con_Printf("pm_moverbox: it writes to momstep/<name>.txt only\n"); return NULL; }
	f = FS_OpenVFS(name, "wb", FS_GAMEONLY);
	if (!f)
		{ Con_Printf("pm_moverbox: cannot write %s\n", name); return NULL; }
	o = Z_Malloc(sizeof(*o));
	o->f = f;
	return o;
}
static void MB_Close (mbout_t *o)
{
	if (!o)
		return;
	MB_Flush(o);
	VFS_CLOSE(o->f);
	Z_Free(o);
}
static void MB_Record (void)
{
	mbout_t *in, *want;
	if (Cmd_Argc() < 5 || !strcmp(Cmd_Argv(3), Cmd_Argv(4)))
		{ Con_Printf("pm_moverbox record <file.rec> momstep/<in>.txt momstep/<want>.txt [first] [count]\n"); return; }
	in = MB_Open(Cmd_Argv(3));
	want = in ? MB_Open(Cmd_Argv(4)) : NULL;
	if (want)
	{
		memset(&mb_rec, 0, sizeof(mb_rec));
		mb_rec.first = Cmd_Argc() > 5 ? atoi(Cmd_Argv(5)) : 0;
		mb_rec.count = Cmd_Argc() > 6 ? atoi(Cmd_Argv(6)) : 0x7fffffff;
		Q_snprintfz(mb_rec.name, sizeof(mb_rec.name), "row%i", mb_rec.first);
		mb_rec.in = in;
		mb_rec.want = want;
		SV_RecSim_Run(Cmd_Argv(2), 0, false, NULL);
		mb_rec.in = mb_rec.want = NULL;
		if (mb_rec.done)
			Con_Printf("MOVERBOX recorded %i commands of %s from command %i on\n", mb_rec.done, Cmd_Argv(2), mb_rec.first);
		else
			Con_Printf("MOVERBOX recorded nothing: the replay of %s did not get to command %i, or the file has no exact state\n", Cmd_Argv(2), mb_rec.first);
	}
	MB_Close(in);
	MB_Close(want);
}
static void MB_Names (void)
{
	static const struct { char sect; const char *title; } part[] =
		{{'s', "state"}, {'k', "command"}, {'r', "results (no tick reads them)"}, {'m', "settings"}};
	int p, i;
	for (p = 0; p < countof(part); p++)
	{
		Con_Printf("^5%s^7\n", part[p].title);
		for (i = 0; i < MB_COUNT; i++)
			if (mb_fields[i].sect == part[p].sect)
				Con_Printf("  %-18s %s\n", mb_fields[i].name, mb_fields[i].what);
	}
}

static void SV_MoverBox_f (void)
{
	if (Cmd_IsInsecure() && !isDedicated)
		return;	//the local user's files; a dedicated server's own progs may
	movevars_t savemv = movevars;
	playermove_t *savepm;
	mbrun_t *r;
	mbout_t *o;
	float savetv[3];
	int saveti[3];
	int column[MB_COUNT + 2], ncolumns = 0, lineno = 0, errors = 0, ran = 0, a, i;
	unsigned int b;
	qboolean incase = false, skipping = false, badrow, bits = false, contacts = false, gravity = false;
	const char *bad;
	char *buf, *p, *end, *line, *w;
	size_t fsz;
	double t0;

	if (!strcmp(Cmd_Argv(1), "names"))
		{ MB_Names(); return; }
	if (sv.state != ss_active || !sv.world.worldmodel)
		{ Con_Printf("pm_moverbox: needs a running map\n"); return; }
	if (!strcmp(Cmd_Argv(1), "record"))
		{ MB_Record(); return; }
	for (a = 3; a < Cmd_Argc(); a++)
	{
		if (!strcmp(Cmd_Argv(a), "bits"))
			bits = true;
		else if (!strcmp(Cmd_Argv(a), "contacts"))
			contacts = true;
		else if (!strcmp(Cmd_Argv(a), "gravity"))
			gravity = true;
		else
			break;
	}
	if (Cmd_Argc() < 3 || a < Cmd_Argc())
	{
		Con_Printf("pm_moverbox <in> momstep/<out>.txt [bits] [contacts] [gravity]\n"
		           "pm_moverbox record <file.rec> momstep/<in>.txt momstep/<want>.txt [first] [count]\n"
		           "pm_moverbox names\n");
		return;
	}
	buf = FS_LoadMallocFile(Cmd_Argv(1), &fsz);
	if (!buf)
		{ Con_Printf("pm_moverbox: cannot read %s\n", Cmd_Argv(1)); return; }
	o = MB_Open(Cmd_Argv(2));
	if (!o)
		{ FS_FreeFile(buf); return; }
	r = Z_Malloc(sizeof(*r));
	r->out = o;
	r->bits = bits;
	r->contacts = contacts;
	r->gravity = gravity;
	r->proxy = (wedict_t*)ED_Alloc(svprogfuncs, false, 0);
	if (r->proxy)
	{	//an edict of nobody's stands in for the player, as in pm_recsim
		r->proxy->v->solid = SOLID_NOT;
		r->proxy->xv->dimension_hit = r->proxy->xv->dimension_solid = pr_global_struct->dimension_default;
	}
	savepm = Z_Malloc(sizeof(*savepm));
	*savepm = pmove;
	for (i = 0; i < 3; i++)
	{
		savetv[i] = recsim_tracecv[i]->value;
		saveti[i] = recsim_tracecv[i]->ival;
	}
	mb_run = r;
	t0 = Sys_DoubleTime();
	MB_Plain(r);

	MB_Text(r->out, va("# pm_moverbox 1  map %s  movers 1 to %i, this map runs %i\n", svs.name, PMSRC_VERSION, SV_SourceVersion()));
	MB_TellSettings(r->out, r->told, true, bits);
	MB_TellFields(r->out);

	for (p = buf, end = buf + fsz; p < end; )
	{
		line = p;
		p = memchr(p, '\n', end - p);
		if (p)
			*p++ = 0;
		else
			p = end;	//the loader's extra 0 ends it
		lineno++;
		w = MB_Word(&line);
		if (!w)
			continue;
		bad = NULL;
		badrow = false;
		if (!strcmp(w, "case"))
		{
			w = MB_Word(&line);
			MB_Reset(r, true);
			incase = true;
			skipping = false;
			if (w)
				Q_strncpyz(r->name, w, sizeof(r->name));
			else
				bad = "a case needs a name";
			MB_KeepSettings(r->block);
		}
		else if (skipping && strcmp(w, "fields"))
			continue;	//the rest of a case that had an error
		else if (!strcmp(w, "set"))
		{
			while (!bad && (w = MB_Word(&line)))
				bad = MB_Pair(r, w, 'm');
			MB_KeepSettings(r->block);
			if (!incase)
				MB_KeepSettings(r->plain);
		}
		else if (!strcmp(w, "state"))
		{
			if (!incase)
				bad = "`state` before any `case`";
			while (!bad && (w = MB_Word(&line)))
				bad = MB_Pair(r, w, 0);
		}
		else if (!strcmp(w, "do"))
		{
			int n = 1;
			if (!incase)
				bad = "`do` before any `case`";
			for (a = 0; !bad && (w = MB_Word(&line)); a++)
			{
				if (!a && !strchr(w, '='))
				{
					char *e;
					n = strtol(w, &e, 10);
					if (*e || n < 0 || n > 10000000)
						bad = va("%s is no number of ticks", w);
				}
				else
					bad = MB_Pair(r, w, 0);
			}
			if (!bad)
				bad = MB_Settle(r);
			for (; !bad && n > 0; n--, ran++)
				MB_Command(r);
		}
		else if (!strcmp(w, "fields"))
		{
			for (ncolumns = 0; !bad && (w = MB_Word(&line)); ncolumns++)
			{
				if (ncolumns == (int)countof(column))
					bad = "too many columns";
				else if (!strcmp(w, "-"))
					column[ncolumns] = MB_COL_NONE;
				else if (!strcmp(w, "case"))
					column[ncolumns] = MB_COL_CASE;
				else if (!strcmp(w, "tick"))
					column[ncolumns] = MB_COL_TICK;
				else if ((column[ncolumns] = MB_Find(w)) < 0)
					bad = va("%s is no field or setting", w);
			}
			if (bad)
				ncolumns = 0;
		}
		else if (!strcmp(w, "row"))
		{
			qboolean set = false;
			MB_Reset(r, false);
			Q_snprintfz(r->name, sizeof(r->name), "%i", lineno);
			for (a = 0; !bad && a < ncolumns; a++)
			{
				if (!(w = MB_Word(&line)))
					bad = va("%i values for %i columns", a, ncolumns);
				else if (column[a] == MB_COL_CASE)
					Q_strncpyz(r->name, w, sizeof(r->name));
				else if (column[a] == MB_COL_TICK)
					r->tick = atoi(w);
				else if (column[a] != MB_COL_NONE)
				{
					const char *no = MB_Value(&mb_fields[column[a]], w, &b);
					if (no)
						bad = va("%s: %s %s", mb_fields[column[a]].name, w, no);
					else
						MB_Assign(r, column[a], b);
					set |= mb_fields[column[a]].sect == 'm';
				}
			}
			if (!bad && !ncolumns)
				bad = "`row` before any `fields`";
			while (!bad && (w = MB_Word(&line)))
			{
				char *e = strchr(w, '=');
				qboolean setting = false;
				if (e)
				{
					*e = 0;
					i = MB_Find(w);
					setting = !strcmp(w, "profile") || (i >= 0 && mb_fields[i].sect == 'm');
					*e = '=';
				}
				bad = MB_Pair(r, w, setting ? 'm' : 0);
				set |= setting;
			}
			if (!bad)
				bad = MB_Settle(r);
			if (!bad)
			{
				MB_Command(r);
				ran++;
			}
			if (set)
			{	//this line's only
				for (i = 0; i < MB_COUNT; i++)
					if (mb_fields[i].sect == 'm')
						MB_Put(&mb_fields[i], r->block[i]);
				r->changed = true;
			}
			if (bad)
				badrow = true;	//the other rows are cases of their own
		}
		else
			bad = va("%s is no word of this file (set, case, state, do, fields, row)", w);
		if (bad)
		{
			if (errors++ < 20)
				Con_Printf("pm_moverbox: line %i: %s\n", lineno, bad);
			MB_Text(r->out, "# error line ");
			MB_Text(r->out, va("%i: ", lineno));
			MB_Text(r->out, bad);
			MB_Char(r->out, '\n');
			skipping = !badrow;
			if (skipping && !incase)
				break;	//what holds for the whole file is wrong
		}
	}
	MB_Text(r->out, va("# end %i commands, %i errors\n", ran, errors));
	MB_Flush(r->out);
	Con_Printf("MOVERBOX %s: %i commands, %i errors, %.2f s\n", Cmd_Argv(2), ran, errors, Sys_DoubleTime() - t0);
	mb_run = NULL;
	MB_Close(o);
	FS_FreeFile(buf);
	if (r->proxy)
		ED_Free(svprogfuncs, (edict_t*)r->proxy);
	Z_Free(r);
	pmove = *savepm;
	Z_Free(savepm);
	movevars = savemv;
	for (i = 0; i < 3; i++)
	{
		recsim_tracecv[i]->value = savetv[i];
		recsim_tracecv[i]->ival = saveti[i];
	}
}
