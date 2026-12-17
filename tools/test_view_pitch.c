/*Patch 2420: the engine's own view clamp, command timing and building, predicted snap, angle message, angle history
  and late warp code against synthetic doors, mice and messages. test_view_pitch.py extracts that code and builds this:
  subject.inc is the tree under test, baseline.inc the parent's copies, named Base_. In the paired tests seat 0 runs the
  tree and seat 1 the parent. usage: test_view_pitch <seed> <scale>

  Nothing here repeats the fix's arithmetic. A view is judged by where AngleVectors says it points, or against the
  baseline function given the same direction as an ordinary pitch.*/
#include "quakedef.h"
#include "shader.h"
#include "r_latewarp.h"
#include <stdarg.h>

client_state_t cl;
client_static_t cls;
double realtime;
movevars_t movevars;
playermove_t pmove;
cvar_t r_meshpitch, r_meshroll, in_vraim, cl_predict_angleexact;

/*what the extracted code calls*/
static void PA_Log(const char *fmt, ...) { (void)fmt; }
static float wire[3];	//the angles the next message carries
static int wirepos;
static float Wire_Next(void) { return wire[wirepos++]; }
static qboolean Test_SetAngles(int seat, vec3_t ang, qboolean delta) { (void)seat; (void)ang; (void)delta; return false; }
#define CSQC_Parse_SetAngles Test_SetAngles
#define MSG_ReadAngle16 Wire_Next
#define MSG_ReadAngle Wire_Next
#define MSG_ReadByte() ((void)0)	//only with EZPEXT1_SETANGLEREASON, which is off
#define VRUI_SnapAngle() ((void)0)
#define IN_IMPULSECACHE 32
static int in_impulse[MAX_SPLITS][IN_IMPULSECACHE], in_nextimpulse[MAX_SPLITS], in_impulsespending[MAX_SPLITS];
usercmd_t cl_pendingcmd[MAX_SPLITS];
#define CL_GatherButtons(cmd, seat) ((void)0)
#define Cbuf_Waited() ((void)0)
#define CL_FilterTime(time, fps, limit, ignore) ((void)(fps), 0)	//only without a whole-tick interval
static void Test_Clamp(int seat, float frametime);	//CL_ClampPitch, checked
//CL_SendCmd's variables
static double msecs, msecsround;
static float framemsecs, cmdlag;
static int fullsend, msecstouse;
static qboolean accumulate;	//it got as far as CL_AccumlateInput

static struct { qboolean capturing, scenedrawn; float vmdepth; double tpeek; float proj[16], view[16]; vec3_t angles, origin; vrect_t vrect; } lw;
static struct { unsigned int turned, clamped, events, pumpedframes; double sumdeg, maxdeg; } lwstats;
static cvar_t r_latewarp_debugspin, r_latewarp_viewmodel, r_latewarp_posmax, r_latewarp_posgrid;
static cvar_t r_latewarp_debugmove = {"r_latewarp_debugmove"}, r_latewarp_debugturn = {"r_latewarp_debugturn"};
void (*latewarp_pumpinput)(void);
static float pending[2], turned[2];	//the look the mouse has queued; the turn the warp asked for
static int lwmode = 2;
static int LW_Mode(void) { return lwmode; }
#define Sys_DoubleTime() (0.0)
static qboolean LW_Pos(void) { return false; }
static qboolean LW_TestsAllowed(void) { return false; }
static qboolean Test_No(void) { return false; }
#undef Key_Dest_Has
#define Key_Dest_Has(k) Test_No()
#define Key_MouseShouldBeFree Test_No
static latewarp_why_t Test_PendingLook(int seat, float *dpitch, float *dyaw, int *events)
{
	(void)seat;
	*dpitch = pending[0]; *dyaw = pending[1]; *events = 0;
	return LW_WARPED;
}
#define IN_LateWarp_PendingLook Test_PendingLook
static qboolean Test_LookScale(int seat, float *y, float *p) { (void)seat; *y = *p = 1; return true; }
#define IN_LateWarp_LookScale Test_LookScale
static qboolean Test_ViewCheck(const float *view, const vec3_t ang) { (void)view; (void)ang; return true; }
#define LateWarp_ViewCheck Test_ViewCheck
static qboolean Test_Homography(const float *p, const float *v, const vec3_t a, float dpitch, float dyaw, float *H)
{
	(void)p; (void)v; (void)a; (void)H;
	turned[0] = dpitch; turned[1] = dyaw;
	return true;
}
#define LateWarp_Homography Test_Homography

#include "subject.inc"
#include "baseline.inc"

enum {NOW, DOORS, DOORSFAST, SENT, TURNS, COMMANDS, FAST, TILTFAST, LIMITS, HANDOVER, MESSAGES, LATEWARP, DISPLAY,
	SAMEPLAIN, SAMEMATRIX, SAMEOTHER, NUMGROUPS};
static struct { const char *name; unsigned int cases, fails; char first[320]; } groups[NUMGROUPS] =
{
	{"wrapped pitch, roll exactly 0: same as the ordinary pitch"},
	{"predicted doors: direction and roll, looks under 90"},
	{"predicted doors: direction and roll, faster looks"},
	{"predicted doors: the pitch in the command, every frame"},
	{"angle samples on different turns, and late crossings"},
	{"ordinary angles: every command the same as the parent's"},
	{"fast looks, with and without roll"},
	{"fast looks, unusual gravity"},
	{"looking all the way to a limit and back"},
	{"views handed over by 6DOF, unusual gravity and QC"},
	{"angle messages over leftover pitch and roll"},
	{"late warp turns by the pending look"},
	{"late warp changes no view, sample or command"},
	{"bit for bit: roll 0, pitch -180..180, NaN, infinity"},
	{"bit for bit: roll or unusual gravity, looks under 90"},
	{"bit for bit: 6DOF, intermission, plain Quake 2 and 3"},
};
static void Check(int g, qboolean ok, const char *fmt, ...)
{
	va_list va;
	groups[g].cases++;
	if (ok)
		return;
	if (!groups[g].fails++)
	{
		va_start(va, fmt);
		vsnprintf(groups[g].first, sizeof(groups[g].first), fmt, va);
		va_end(va);
	}
}

static unsigned long long seed;
static unsigned int Rand(void)
{
	seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
	return (unsigned int)((seed * 0x2545F4914F6CDD1DULL) >> 32);
}
static float Range(double lo, double hi) { return lo + (hi - lo) * (Rand() / 4294967296.0); }
#define PICK(list) ((list)[Rand() % countof(list)])
static unsigned int Bits(float f) { unsigned int u; memcpy(&u, &f, sizeof(u)); return u; }
static qboolean SameBits(const float *a, const float *b, int n) { return !memcmp(a, b, n * sizeof(*a)); }

static const float limits[][2] = {{-89, 89}, {-70, 80}, {-89.9f, 89.9f}, {-30, 45}};
static const float pitches[] = {-89, -88.99999f, -60, -30, -3, -0.02f, -0.00001f, -0.0f, 0, 0.00001f, 0.02f, 3, 30, 60, 88.99999f, 89};
static const float rates[] = {20, 60, 144, 300, 1000};

/*where the view pointed, up or down, when each recent sample was kept; a forced turn turns them all, as it should*/
static struct { double time, pitch; } seen[CL_ANGHIST];
static int numseen;
static void Reset(int limit)
{
	playerview_t *pv = &cl.playerview[0];
	int i;
	memset(pv, 0, sizeof(*pv));
	VectorSet(pv->gravitydir, 0, 0, -1);
	pv->pmovetype = PM_NORMAL;
	cl.intermissionmode = IM_NONE;
	cl.minpitch = limits[limit][0];
	cl.maxpitch = limits[limit][1];
	cls.protocol = CP_QUAKEWORLD;
	cls.demoplayback = DPB_NONE;
	in_vraim.ival = 0;
	cl_predict_angleexact.ival = 1;
	movevars.physicsmode = PHYSMODE_SOURCE;
	movevars.sourceversion = 17;
	for (i = 0; i < UPDATE_BACKUP; i++)
		cl.outframes[i].cmd_sequence = -1;
	cls.netchan.incoming_acknowledged = 1;
	realtime += 1000;	//no snap or message from the last case is still live
	cls.state = ca_active;
	cl.movesequence = 100;
	memset(cl_pendingcmd, 0, sizeof(cl_pendingcmd));
	for (i = 0; i < MAX_SPLITS; i++)
		cl_pendingcmd[i].sequence = cl.movesequence;
	msecs = msecsround = 0;
	numseen = 0;
	lwmode = 2;
	CSQC_PredictAngleFlush(0);
	CL_ClearAngleHistory();
	Base_CSQC_PredictAngleFlush(1);
	Base_CL_ClearAngleHistory();
}

/*where a view points, in degrees*/
typedef struct { double pitch, yaw; } facing_t;
static facing_t Facing(const float *angles)
{
	vec3_t f;
	facing_t r;
	AngleVectors(angles, f, NULL, NULL);
	r.pitch = -atan2(f[2], hypot(f[0], f[1])) * 180 / M_PI;
	r.yaw = atan2(f[1], f[0]) * 180 / M_PI;
	return r;
}
static double Apart(facing_t a, facing_t b)
{
	double d = M_PI / 180, ca = cos(a.pitch*d), cb = cos(b.pitch*d);
	double x = ca*cos(a.yaw*d) - cb*cos(b.yaw*d), y = ca*sin(a.yaw*d) - cb*sin(b.yaw*d), z = sin(a.pitch*d) - sin(b.pitch*d);
	return 2 * asin(min(1, sqrt(x*x + y*y + z*z) / 2)) / d;
}
static double Roll(const float *angles) { return remainder(angles[ROLL], 360); }

/*one clamp: the view must turn by exactly the look, stop only at its own limit, and lose roll no faster than 180
  degrees a second*/
#define AWAY 0.002	//degrees; a matrix path frame rounds to about a tenth of this
static int clampgroup;
static void Test_Clamp(int seat, float frametime)
{
	playerview_t *pv = &cl.playerview[seat];
	float dpitch = pv->viewanglechange[PITCH], dyaw = pv->viewanglechange[YAW];
	int g = (clampgroup == DOORS && fabs(dpitch) >= 90) ? DOORSFAST : clampgroup;
	vec3_t before;
	facing_t from = Facing(pv->viewangles), want = from, got;
	double roll = Roll(pv->viewangles), left;
	VectorCopy(pv->viewangles, before);
	CL_ClampPitch(seat, frametime);
	got = Facing(pv->viewangles);
	if (!dpitch && !dyaw && SameBits(before, pv->viewangles, 3))
		return;	//left alone
	want.pitch = bound(cl.minpitch, want.pitch + dpitch, cl.maxpitch);
	want.yaw += dyaw;
	Check(g, Apart(want, got) < AWAY, "view %.9g %.9g %.9g [%08x %08x], look %g %g in %g s: now %.9g %.9g %.9g, %.4f degrees from where it should point",
		before[0], before[1], before[2], Bits(before[0]), Bits(before[2]), dpitch, dyaw, frametime,
		pv->viewangles[0], pv->viewangles[1], pv->viewangles[2], Apart(want, got));
	Check(g, SameBits(pv->viewangles, pv->aimangles, 3), "aimangles differ from viewangles");
	if (fabs(want.pitch) < 85 && fabs(from.pitch) < 85 && before[ROLL])
	{	//steeper, yaw and roll trade places in the rounding
		left = max(0, fabs(roll) - 180 * frametime);
		Check(g, fabs(fabs(Roll(pv->viewangles)) - left) < 0.01, "roll %.9g became %.9g in %g s", before[ROLL], pv->viewangles[ROLL], frametime);
	}
}
static void Look(int seat, float dpitch, float dyaw)
{
	cl.playerview[seat].viewanglechange[PITCH] += dpitch;
	cl.playerview[seat].viewanglechange[YAW] += dyaw;
}
static void Frame(int g, float dpitch, float dyaw, float frametime)
{
	Look(0, dpitch, dyaw);
	clampgroup = g;
	Test_Clamp(0, frametime);
}

/*one more view for `seen`*/
static void Seen(double pitch)
{
	memmove(seen + 1, seen, sizeof(seen) - sizeof(*seen));
	seen[0].time = realtime;
	seen[0].pitch = pitch;
	numseen = min(numseen + 1, CL_ANGHIST);
}

/*one frame of CL_SendCmd up to its send. On any frame the command's pitch must be between the views either side of the
  moment it is for, give or take one 16-bit step. That can be before this command's first frame: msecsround adds up to
  1 ms to the lag. (Not yaw: see Test_KnownYaw.)*/
static void Command_Frame(int g, int sent, float dpitch, float dyaw, double frametime, double slot)
{
	playerview_t *pv = &cl.playerview[0];
	facing_t before, after, said;
	double lo, hi, moved;
	qboolean first;
	vec3_t ang;
	int i;
	realtime += frametime;
	Command_Pace(frametime, slot);
	if (!accumulate)
		return;
	before = Facing(pv->viewangles);
	moved = numseen ? before.pitch - seen[0].pitch : 0;
	for (i = 0; i < numseen; i++)
		seen[i].pitch += moved;
	first = !cl_pendingcmd[0].msec && framemsecs;
	Look(0, dpitch, dyaw);
	clampgroup = g;
	Command_Build(0, frametime);
	after = Facing(pv->viewangles);
	Seen(after.pitch);
	lo = hi = after.pitch;
	for (i = 1; i < numseen && !first && seen[i - 1].time > realtime - cmdlag * 0.001; i++)
	{
		lo = min(lo, seen[i].pitch);
		hi = max(hi, seen[i].pitch);
	}
	for (i = 0; i < 3; i++)
		ang[i] = SHORT2ANGLE(cl_pendingcmd[0].angles[i]);
	said = Facing(ang);
	if (lo > -85 && hi < 85)
		Check(sent, said.pitch > lo - 0.008 && said.pitch < hi + 0.008, "views from %.6f to %.6f, %.3f ms behind at %.3f ms a frame, %s: the command says %.9g",
			lo, hi, cmdlag, frametime * 1000, first ? "a command's first frame" : "a later frame", ang[0]);
}
static qboolean Command_Due(void) { return accumulate && fullsend && framemsecs > 0; }
/*and the send: both seats' commands, as CL_SendCmd leaves them*/
static unsigned int Command_Send(void)
{
	unsigned int seq = cl.movesequence;
	int seat;
	outframe_t *of = &cl.outframes[seq & UPDATE_MASK];
	of->cmd_sequence = seq;
	of->senttime = realtime;
	cl.movesequence++;
	for (seat = 0; seat < 2; seat++)
	{
		of->cmd[seat] = cl_pendingcmd[seat];
		cl_pendingcmd[seat].sequence = cl.movesequence;
		cl_pendingcmd[seat].msec = 0;
		cl_pendingcmd[seat].impulse = 0;
	}
	msecs -= (double)msecstouse;
	return seq;
}

static struct { unsigned int now, cleared, clearedfast, resampledpitch, resampledyaw, warpwrapped[3]; } covered;	//so a run that never got there cannot pass

/*Patch 725's rotation, as the door's QC does it: this is input, not code under test*/
typedef struct { vec3_t in, out; } door_t;
static void Door_Turn(const door_t *d, const vec3_t ang, vec3_t out)
{
	vec3_t v[3], e[3], x[3], t[2];
	int i, j;
	AngleVectors(ang, v[0], v[1], v[2]);
	AngleVectors(d->in, e[0], e[1], e[2]);
	AngleVectors(d->out, x[0], x[1], x[2]);
	for (j = 0; j < 2; j++)
		for (i = 0; i < 3; i++)
			t[j][i] = (0 - DotProduct(v[j*2], e[0])) * x[0][i] + (0 - DotProduct(v[j*2], e[1])) * x[1][i] + DotProduct(v[j*2], e[2]) * x[2][i];
	VectorAngles(t[0], t[1], out, false);
}

/*a walk through a door `trips` times and back. The crossing is predicted `late` frames after its command is sent (0: at
  once, as usual), and the server's answer comes `ping` after that (answer 0: never; 2: it did not make the crossing)*/
static void Walk(const door_t *door, float pitch, float yaw, float fps, double ping, int mouse, int trips, int answer, int late)
{
	playerview_t *pv = &cl.playerview[0];
	door_t back, *d;
	usercmd_t crossed;
	vec3_t base, target;
	float delta[3] = {0, 0, 0};
	double ackat = 0, dt;
	int trip, f, i, frames = max(8, (int)(fps * 0.12)), at, wait;
	VectorCopy(door->out, back.in); VectorCopy(door->in, back.out);
	memset(&crossed, 0, sizeof(crossed));
	VectorSet(pv->viewangles, pitch, yaw, 0);
	for (trip = 0; trip < trips; trip++)
	{
		d = (trip & 1) ? &back : (door_t*)door;
		at = wait = -1;
		for (f = 0; f < frames || at < 0 || wait >= 0 || ackat; f++)
		{
			float look[2] = {0, 0};
			qboolean up, rolled = pv->viewangles[ROLL] != 0;
			dt = Range(0.8, 1.2) / fps;
			if (ackat && realtime >= ackat)
			{	//the server's answer, read as cl_parse.c reads it
				cls.netchan.incoming_acknowledged = crossed.sequence;
				VectorCopy(delta, wire); wirepos = 0;
				ackat = 0;
				Message_Delta(0);
			}
			if (mouse == 1 || mouse == 3)
			{
				look[0] = 0.022f * ((int)(Rand() % 9) - 4);
				look[1] = 0.022f * ((int)(Rand() % 9) - 4);
			}
			if (mouse >= 2 && (rolled || !(Rand() % 16)))
				look[0] = Range(-400, 400);
			up = Facing(pv->viewangles).pitch < 0;
			Command_Frame(DOORS, SENT, look[0], look[1], dt, 15);
			if (up && rolled && !pv->viewangles[ROLL])
			{
				covered.cleared++;
				if (fabs(look[0]) > 90)
					covered.clearedfast++;
			}
			if (Command_Due())
			{
				unsigned int seq = Command_Send();
				if (at < 0 && f >= 2)
				{
					at = f;
					crossed = cl.outframes[seq & UPDATE_MASK].cmd[0];
					wait = late;
				}
			}
			if (wait < 0 || wait--)
				continue;
			for (i = 0; i < 3; i++)
				base[i] = SHORT2ANGLE(crossed.angles[i]);
			Door_Turn(d, base, target);
			VectorCopy(target, pmove.angles);
			CSQC_PredictPortalAngles(0, &crossed);
			if (Facing(pv->viewangles).pitch < -0.01 && !pv->viewangles[ROLL])
				covered.now++;
			for (i = 0; i < 3; i++)	//the 16-bit delta a server sends
				delta[i] = (short)((int)((answer == 2 ? 0 : target[i] - base[i]) * (65536/360.0))&65535) * (360.0/65536);
			if (answer)
				ackat = realtime + ping;
		}
	}
}

static void Test_Now(int scale)
{
	static const double turns[] = {360, -360, 720, -1080};
	static const float edges[] = {180.00002f, -180.00002f, 359.99997f, -359.99997f, 360, -360, 360.00003f, -360.00003f,
		539.99994f, -539.99994f, 540.00006f, -540.00006f, 719.99994f, 720, -720};
	playerview_t *pv = &cl.playerview[0];
	playerview_t start;
	vec3_t got;
	int n;
	for (n = 0; n < scale * 4000; n++)
	{
		float wrapped, ordinary, frametime = (Rand() & 1) ? 0 : 1 / PICK(rates);
		Reset(Rand() % countof(limits));
		wrapped = (n < (int)countof(pitches)) ? pitches[n] + 360 : (n < 64) ? edges[n % countof(edges)] : (Rand() & 1) ? Range(180.001, 360) : Range(-89.9, 89.9) + PICK(turns);
		ordinary = remainder(wrapped, 360);	//exact, and not how the engine does it
		if (fabs(ordinary) == 180)
			continue;	//either sign is the same direction
		VectorSet(pv->viewangles, wrapped, Range(-720, 720), (Rand() & 1) ? 0.0f : -0.0f);
		pv->viewanglechange[PITCH] = (n < (int)countof(pitches) || !(Rand() & 3)) ? 0 : (Rand() & 1) ? Range(-2, 2) : Range(-720, 720);
		pv->viewanglechange[YAW] = Range(-10, 10);
		start = *pv;
		CL_ClampPitch(0, frametime);
		VectorCopy(pv->viewangles, got);
		*pv = start;
		pv->viewangles[PITCH] = ordinary;
		Base_CL_ClampPitch(0, frametime);
		Check(NOW, SameBits(got, pv->viewangles, 3), "pitch %.9g [%08x] roll 0 with look %g gave %.9g; as %.9g it gives %.9g",
			wrapped, Bits(wrapped), start.viewanglechange[PITCH], got[0], ordinary, pv->viewangles[0]);
	}
}

static void Test_Doors(int scale)
{
	static const float turns[] = {0, 40, 90, 180};
	static const double pings[] = {0.004, 0.05, 0.1};
	int n, kind, t, p;
	for (n = 0; n < scale; n++)
		for (kind = 0; kind < 4; kind++)
			for (t = 0; t < (int)countof(turns); t++)
				for (p = 0; p < (int)countof(pitches); p++)
				{
					door_t d;
					float yaw = 90 * (Rand() & 3);
					memset(&d, 0, sizeof(d));
					d.in[YAW] = yaw + 180;
					d.out[YAW] = yaw + turns[t];
					if (kind == 1)
						d.in[PITCH] = (Rand() & 1) ? 90 : -90;	//flat
					if (kind == 2)
					{
						d.in[PITCH] = Range(-60, 60); d.in[ROLL] = Range(-60, 60);
						d.out[PITCH] = Range(-60, 60); d.out[ROLL] = Range(-60, 60);
					}
					if (kind == 3)
						d.out[ROLL] = 180;	//upside down, so roll wraps
					Reset(Rand() % 2);
					Walk(&d, bound(cl.minpitch, pitches[p], cl.maxpitch), (Rand() & 1) ? yaw : Range(-180, 180), PICK(rates),
						PICK(pings), Rand() & 3, 1 + (Rand() & 3), Rand() % 3, (Rand() & 1) ? 0 : Rand() % 5);
				}
}

/*two samples `turns` apart in pitch, one exactly on each side of the moment asked for*/
static void Sample_Pair(float oldpitch, float newpitch, float oldyaw, float newyaw, double dt, double when)
{
	vec3_t a = {oldpitch, oldyaw, 0}, b = {newpitch, newyaw, 0}, got, was;
	double now = realtime;
	facing_t from = Facing(a), to = Facing(b), said;
	CL_ClearAngleHistory();
	Base_CL_ClearAngleHistory();
	realtime = now - dt;
	CL_PushAngleSample(0, a);
	Base_CL_PushAngleSample(1, a);
	realtime = now;
	CL_PushAngleSample(0, b);
	Base_CL_PushAngleSample(1, b);
	CL_AngleAt(0, when, got);
	Base_CL_AngleAt(1, when, was);
	if (fabs(newpitch - oldpitch) <= 540)
	{
		Check(TURNS, SameBits(got, was, 3), "samples %.9g and %.9g, %g s apart, at %g: %.9g %.9g, the parent's %.9g %.9g",
			oldpitch, newpitch, dt, now - when, got[0], got[1], was[0], was[1]);
		return;
	}
	said = Facing(got);
	Check(TURNS, said.pitch > min(from.pitch, to.pitch) - 0.001 && said.pitch < max(from.pitch, to.pitch) + 0.001 && SameBits(got + 1, was + 1, 2),
		"samples %.9g and %.9g point %.6f and %.6f: between them, %.9g points %.6f (yaw and roll %s the parent's)",
		oldpitch, newpitch, from.pitch, to.pitch, got[0], said.pitch, SameBits(got + 1, was + 1, 2) ? "are" : "are not");
}

/*CL_FinishMove's clamp changes how a command's first view is written, after its sample is kept. A crossing predicted
  before the next sample then turns that sample as well. CL_FinishMove replaces the angles of a command's first frame, so
  this can only reach a command sent on a later frame:
  arm 0  the crossing is predicted as its one-frame command is sent. The next command has two frames, and msecsround (the
         timing block leaves some after a frame of over 37.5 ms) takes it back past its first frame
  arm 1  the crossing is first predicted between the two frames of a command, as after a late correction*/
static struct { unsigned int cases, two, used, wrong; } late[2];
static double Late_Time(int arm, int f)
{	//this frame's seconds: both commands that matter have two frames
	static double first;
	if (!f)
		return first = arm ? Range(0.0076, 0.013) : Range(0.0152, 0.019);
	if (f > 1)
		return Range(0.005, 0.010);
	if (arm)
		return Range(0.0153 - first, 0.0148);
	return (15 - msecs - Range(0.05, 0.9) * msecsround) * 0.001;
}
//the two samples a command resampled `back` ms behind would use are over 540 apart
#define USES_GAP(hist, head, len, seat, axis, back, result) do { \
	int k_, newer_ = ((head)[seat] - 1 + CL_ANGHIST) % CL_ANGHIST, older_; \
	result = false; \
	for (k_ = 1; k_ < (len)[seat] && (back) > 0; k_++) \
	{ \
		older_ = ((head)[seat] - 1 - k_ + 2*CL_ANGHIST) % CL_ANGHIST; \
		if ((hist)[seat][older_].time <= realtime - (back) * 0.001) \
		{ \
			result = fabs((hist)[seat][newer_].ang[axis] - (hist)[seat][older_].ang[axis]) > 540; \
			break; \
		} \
		newer_ = older_; \
	} \
} while (0)
static void Late_Setup(int arm, float pitch, float yaw, float roll, double *dt, usercmd_t *crossed)
{	//the view before the frame, its sample, and for arm 1 the command already sent
	playerview_t *pv = &cl.playerview[0];
	int i;
	msecsround = arm ? 0 : Range(0.3, 0.999);
	*dt = Late_Time(arm, 0);
	VectorSet(pv->viewangles, pitch, yaw, roll * *dt);
	VectorCopy(pv->viewangles, pv->aimangles);
	cl.playerview[1] = *pv;
	CL_PushAngleSample(0, pv->viewangles);
	Base_CL_PushAngleSample(1, pv->viewangles);
	Seen(Facing(pv->viewangles).pitch);
	memset(crossed, 0, sizeof(*crossed));
	crossed->sequence = cl.movesequence - 1;
	for (i = 0; i < 3; i++)
		crossed->angles[i] = (int)(ANGLE2SHORT(pv->viewangles[i]))&65535;
	cl.outframes[crossed->sequence & UPDATE_MASK].cmd[0] = cl.outframes[crossed->sequence & UPDATE_MASK].cmd[1] = *crossed;
	cl.outframes[crossed->sequence & UPDATE_MASK].cmd_sequence = crossed->sequence;
	cl.outframes[crossed->sequence & UPDATE_MASK].senttime = realtime;
}
static void Door_Predict(const door_t *d, int seat, const usercmd_t *crossed)
{
	vec3_t base;
	int i;
	for (i = 0; i < 3; i++)
		base[i] = SHORT2ANGLE(crossed->angles[i]);
	Door_Turn(d, base, pmove.angles);
	if (seat)
		Base_CSQC_PredictPortalAngles(seat, crossed);
	else
		CSQC_PredictPortalAngles(seat, crossed);
}

static void Test_Turns(int scale)
{
	int n, f, i;
	for (n = 0; n < scale * 8000; n++)
	{
		float from = Range(-88, 88), to = from + ((Rand() & 1) ? Range(-3, 3) : Range(-170, 170)), yaw = Range(-360, 360);
		double dt = 1 / (double)PICK(rates), at = Range(-0.2, 1.4);
		Reset(0);
		to = bound(-88, to, 88);	//a macro: it works its arguments out more than once
		i = (n & 3) == 3 ? 2 + (Rand() & 1) : (n & 3) ? 1 : 0;	//turns apart: 0, 1 or, one time in four, 2 or 3
		Sample_Pair(from + 360 * ((Rand() & 1) ? 0 : 1), to + 360 * ((Rand() & 1) ? 0 : 1) + ((Rand() & 1) ? 360 : -360) * i, yaw, yaw + Range(-170, 170), dt, realtime - at * dt);
	}
	for (n = 0; n < scale * 4000; n++)
	{
		int arm = n & 1, sends = 0;
		unsigned int failed = groups[TURNS].fails, two = 0, used = 0;
		float yaw = 90 * (Rand() & 3);
		usercmd_t crossed;
		door_t d;
		double dt;
		Reset(0);
		memset(&d, 0, sizeof(d));
		d.in[YAW] = yaw + 180;
		d.out[YAW] = yaw + 90 * (Rand() & 3);
		Late_Setup(arm, Range(-80, -1) + 360, yaw, Range(-0.9, 0.9) * 180, &dt, &crossed);
		for (f = 0; f < 60 && sends < 3; f++)
		{
			int h;
			qboolean first = !cl_pendingcmd[0].msec, gap;
			Command_Frame(DOORS, TURNS, f ? 0.022f * ((int)(Rand() % 5) - 2) : 0.022f, 0.022f, f ? Late_Time(arm, f) : dt, 15);
			USES_GAP(cl_anghist, cl_anghist_head, cl_anghist_len, 0, PITCH, cmdlag, gap);
			used |= gap && !first && Command_Due();
			h = cl_anghist_head[0];
			if (fabs(cl_anghist[0][(h + CL_ANGHIST - 1) % CL_ANGHIST].ang[PITCH] - cl_anghist[0][(h + CL_ANGHIST - 2) % CL_ANGHIST].ang[PITCH]) > 540)
				two = 1;
			if (Command_Due())
			{
				unsigned int seq = Command_Send();
				if (!sends++ && !arm)
					Door_Predict(&d, 0, &cl.outframes[seq & UPDATE_MASK].cmd[0]);
			}
			if (!f && arm)
				Door_Predict(&d, 0, &crossed);
		}
		late[arm].cases++;
		late[arm].two += two;
		late[arm].used += used;
		late[arm].wrong += groups[TURNS].fails != failed;
	}
}

/*the tree and the parent, given the same ordinary views, looks and frame times: every command, every frame*/
static void Test_Commands(int scale)
{
	static const double slots[] = {15, 15, 10, 30};
	static const float speeds[] = {20, 45, 60, 66.7f, 100, 144, 300, 1000, 3000};
	static const double back[] = {0, 0.25, 0.5, 1, 1.5, 2.5, 8, 40};
	playerview_t *pv = cl.playerview;
	int n, f, i;
	for (n = 0; n < scale * 60; n++)
	{
		double slot = PICK(slots);
		float fps = PICK(speeds);
		Reset(Rand() % countof(limits));
		pv[0].viewangles[PITCH] = PICK(pitches);
		VectorSet(pv[0].viewangles, (Rand() & 1) ? bound(cl.minpitch, pv[0].viewangles[PITCH], cl.maxpitch) : Range(cl.minpitch, cl.maxpitch),
			(Rand() & 1) ? Range(-0.1, 0.1) + 360 * (Rand() & 1) : Range(-720, 720), 0);
		pv[1] = pv[0];
		cl.movesequence = cl_pendingcmd[0].sequence = cl_pendingcmd[1].sequence = 3 + Rand() % 100000;	//the 64 command ring wraps
		for (f = 0; f < 400; f++)
		{
			double dt = Range(0.7, 1.3) / fps;
			float look[2] = {0, 0};
			vec3_t got, was;
			if (!(Rand() % 40))
				dt = Range(0.02, 0.4);	//a hitch
			if (!(Rand() % 50))
				fps = PICK(speeds);
			if (!(Rand() % 80))
			{	//frames with no command or sample
				realtime += dt * (1 + Rand() % 5);
				continue;
			}
			if (!(Rand() % 150))
			{	//a map change
				CL_ClearAngleHistory();
				Base_CL_ClearAngleHistory();
			}
			switch (Rand() % 8)
			{
			case 0: break;
			case 1: look[0] = Range(-400, 400); break;	//a flick, past the limit and back
			case 2: look[1] = Range(-175, 175); break;
			case 3: look[1] = (Rand() & 1 ? 1 : -1) * 180 * dt; break;	//a turn key
			default: look[0] = 0.022f * ((int)(Rand() % 41) - 20); look[1] = 0.022f * ((int)(Rand() % 41) - 20); break;
			}
			realtime += dt;
			Command_Pace(dt, slot);
			if (!accumulate)
				continue;
			for (i = 0; i < 2; i++)
				Look(i, look[0], look[1]);
			clampgroup = FAST;
			Command_Build(0, dt);
			Base_Command_Build(1, dt);
			Check(COMMANDS, !memcmp(&cl_pendingcmd[0], &cl_pendingcmd[1], sizeof(cl_pendingcmd[0])) && SameBits(pv[0].viewangles, pv[1].viewangles, 3),
				"%g fps, %g ms commands, %.3f ms behind, frame %s of the command: angles %i %i %i, the parent's %i %i %i", fps, slot, cmdlag,
				cl_pendingcmd[0].msec == framemsecs && cl_pendingcmd[0].msec <= (int)(dt*1000) + 1 ? "1" : "2 or later",
				cl_pendingcmd[0].angles[0], cl_pendingcmd[0].angles[1], cl_pendingcmd[0].angles[2],
				cl_pendingcmd[1].angles[0], cl_pendingcmd[1].angles[1], cl_pendingcmd[1].angles[2]);
			for (i = 0; i < (int)countof(back); i++)
			{	//as if more commands were built in this frame, each further behind
				CL_AngleAt(0, realtime - back[i] * dt, got);
				Base_CL_AngleAt(1, realtime - back[i] * dt, was);
				Check(COMMANDS, SameBits(got, was, 3), "%g fps, %g frames behind: %.9g %.9g %.9g, the parent's %.9g %.9g %.9g",
					fps, back[i], got[0], got[1], got[2], was[0], was[1], was[2]);
			}
			if (Command_Due())
			{
				outframe_t *of = &cl.outframes[Command_Send() & UPDATE_MASK];
				Check(COMMANDS, !memcmp(&of->cmd[0], &of->cmd[1], sizeof(of->cmd[0])), "the commands sent differ");
				//so this cannot pass on commands that never use a resampled angle
				covered.resampledpitch += (unsigned short)of->cmd[1].angles[PITCH] != ((int)(ANGLE2SHORT(pv[1].aimangles[PITCH]))&65535);
				covered.resampledyaw += (unsigned short)of->cmd[1].angles[YAW] != ((int)(ANGLE2SHORT(pv[1].aimangles[YAW]))&65535);
			}
		}
	}
}

/*late warp draws the picture; the view, the samples and the commands must be the same with it or without it.
  The presenter's clamp runs here on one thread: its thread, swaps and drawing are not tested.*/
static void Test_Display(int scale)
{
	static struct { playerview_t pv; char hist[sizeof(cl_anghist)]; int head[MAX_SPLITS], len[MAX_SPLITS];
		usercmd_t pendingcmd[MAX_SPLITS]; outframe_t frames[UPDATE_BACKUP]; double msecs, msecsround; } before, after;
	static char keepseen[sizeof(seen)];
	int keepnum;
	static struct { usercmd_t cmd; vec3_t view, aim; } with, without;
	playerview_t *pv = &cl.playerview[0];
	unsigned int n, i, pass;
#define KEEP(s) do { s.pv = *pv; memcpy(s.hist, cl_anghist, sizeof(s.hist)); memcpy(s.head, cl_anghist_head, sizeof(s.head)); \
		memcpy(s.len, cl_anghist_len, sizeof(s.len)); memcpy(s.pendingcmd, cl_pendingcmd, sizeof(s.pendingcmd)); \
		memcpy(s.frames, cl.outframes, sizeof(s.frames)); s.msecs = msecs; s.msecsround = msecsround; } while (0)
	for (n = 0; n < (unsigned int)scale * 1500; n++)
	{
		qboolean wrap = (n / 3) & 1;
		float H[9], dpitch = Range(-3, 3), dyaw = Range(-3, 3);
		double dt = 1 / (double)PICK(rates), now;
		latewarp_snap_t snap;
		latewarp_why_t why;
		Reset(Rand() % 2);
		pv->playernum = 0; pv->viewentity = 1;
		VectorSet(pv->viewangles, Range(cl.minpitch, wrap ? -0.01 : cl.maxpitch), Range(0, 360), 0);
		for (i = 0; i < 4; i++)
		{
			Command_Frame(FAST, SENT, Range(-0.1, 0.1), Range(-0.1, 0.1), dt, 15);
			if (Command_Due())
				Command_Send();
		}
		if (wrap && pv->viewangles[PITCH] < 0)
		{	//the same direction as a predicted crossing writes it, until the next clamp
			pv->viewangles[PITCH] += 360;
			VectorCopy(pv->viewangles, pv->aimangles);
			covered.warpwrapped[lwmode = n % 3]++;
		}
		lwmode = n % 3;
		VectorCopy(pv->viewangles, lw.angles);
		lw.capturing = lw.scenedrawn = true;
		pending[0] = (Rand() & 3) ? Range(0.5, 3) : Range(90, 200);
		pending[1] = Range(0.5, 3);
		turned[0] = turned[1] = 0;
		KEEP(before);
		memcpy(keepseen, seen, sizeof(seen));
		keepnum = numseen;
		why = LW_ComputeWarp(H);
		LateWarp_Snapshot(&snap);
		Presenter_Turn(&snap, pending[0]);
		KEEP(after);
		Check(DISPLAY, lwmode ? why == LW_WARPED && (turned[0] || turned[1]) && snap.warp == (lwmode == 2) : why != LW_WARPED && !turned[0] && !turned[1] && !snap.warp,
			"r_latewarp %i did not act as that mode does (%i, turned %g %g, snapshot warp %i)", lwmode, why, turned[0], turned[1], snap.warp);
		Check(DISPLAY, !memcmp(&before, &after, sizeof(before)), "r_latewarp %i, pitch %.9g: view %.9g became %.9g, aim %.9g became %.9g, or a sample or command changed",
			lwmode, before.pv.viewangles[0], before.pv.viewangles[0], after.pv.viewangles[0], before.pv.aimangles[0], after.pv.aimangles[0]);
		now = realtime;
		for (pass = 0; pass < 2; pass++)
		{	//the next frame's view and command after the warp, then from the state before it
			if (pass)
			{
				*pv = before.pv;
				memcpy(cl_anghist, before.hist, sizeof(before.hist));
				memcpy(cl_anghist_head, before.head, sizeof(before.head));
				memcpy(cl_anghist_len, before.len, sizeof(before.len));
				memcpy(cl_pendingcmd, before.pendingcmd, sizeof(before.pendingcmd));
				memcpy(cl.outframes, before.frames, sizeof(before.frames));
				msecs = before.msecs;
				msecsround = before.msecsround;
				realtime = now;
			}
			memcpy(seen, keepseen, sizeof(seen));
			numseen = keepnum;
			Command_Frame(FAST, SENT, dpitch, dyaw, dt, 15);
			if (!pass)
			{
				with.cmd = cl_pendingcmd[0]; VectorCopy(pv->viewangles, with.view); VectorCopy(pv->aimangles, with.aim);
			}
			else
			{
				without.cmd = cl_pendingcmd[0]; VectorCopy(pv->viewangles, without.view); VectorCopy(pv->aimangles, without.aim);
			}
		}
		Check(DISPLAY, !memcmp(&with, &without, sizeof(with)), "r_latewarp %i, pitch %.9g: the next command or view differs", lwmode, before.pv.viewangles[0]);
	}
#undef KEEP
}

/*P2420: a crossing can leave neighbouring YAW samples
  two turns apart near yaw 0/360 and the command between them can then have the wrong yaw. This only counts commands that
  CL_SendCmd would send, in states made to reach it. It says nothing about how often it happens in play.*/
static struct { unsigned int cases, gap[2], used[2], wrong[2], unrelated[2], both; } knownyaw[2][2];	//[up or down][arm]
static qboolean Wrong_Yaw(facing_t from, facing_t to, const usercmd_t *cmd)
{
	double said = remainder(SHORT2ANGLE((short)cmd->angles[YAW]) - from.yaw, 360), turn = remainder(to.yaw - from.yaw, 360);
	return said < min(0, turn) - 0.05 || said > max(0, turn) + 0.05;
}
static void Test_KnownYaw(int scale)
{
	static const float edges[] = {0, 360, 0.00001f, 359.99997f, -0.00001f, 0.000031f};
	playerview_t *pv = cl.playerview;
	int n, f, i;
	for (n = 0; n < scale * 20000; n++)
	{
		int up = n & 1, arm = (n >> 1) & 1, sends = 0;
		float yaw = (Rand() & 1) ? PICK(edges) : Range(-0.05, 0.05), facing = Range(0, 360);
		qboolean wrong[2] = {false, false}, gap[2] = {false, false}, used[2] = {false, false}, unrelated[2] = {false, false}, bad, uses;
		usercmd_t crossed, sent;
		facing_t from[2];
		door_t d;
		double dt;
		Reset(0);
		memset(&d, 0, sizeof(d));
		d.in[YAW] = facing;
		d.out[YAW] = facing + 180;
		if (n & 4)
		{	//tilted, and the exit is the entry turned half round: the view keeps its direction
			vec3_t fwd, right, upv;
			d.in[PITCH] = Range(-60, 60); d.in[ROLL] = Range(-60, 60);
			AngleVectors(d.in, fwd, right, upv);
			VectorNegate(fwd, fwd);
			VectorAngles(fwd, upv, d.out, false);
		}
		Late_Setup(arm, up ? Range(-80, -1) + 360 : Range(1, 80), yaw, Range(-1.2, 1.2) * 180, &dt, &crossed);
		for (f = 0; f < 60 && sends < 3; f++)
		{
			double frametime = f ? Late_Time(arm, f) : dt;
			qboolean first = !cl_pendingcmd[0].msec;
			float look[2] = {0.022f * ((int)(Rand() % 5) - 2), 0.022f * ((int)(Rand() % 5) - 2)};
			realtime += frametime;
			Command_Pace(frametime, 15);
			if (!accumulate)
				break;
			clampgroup = DOORS;
			for (i = 0; i < 2; i++)
			{
				from[i] = Facing(pv[i].viewangles);
				Look(i, look[0], look[1]);
			}
			Command_Build(0, frametime);
			Base_Command_Build(1, frametime);
			for (i = 0; i < 2; i++)
			{
				int h = i ? Base_cl_anghist_head[1] : cl_anghist_head[0], a = (h + CL_ANGHIST - 1) % CL_ANGHIST, b = (h + CL_ANGHIST - 2) % CL_ANGHIST;
				gap[i] |= fabs((i ? Base_cl_anghist[1][a].ang[YAW] : cl_anghist[0][a].ang[YAW]) - (i ? Base_cl_anghist[1][b].ang[YAW] : cl_anghist[0][b].ang[YAW])) > 540;
				if (!Command_Due() || !sends || first)
					continue;
				if (i)
					USES_GAP(Base_cl_anghist, Base_cl_anghist_head, Base_cl_anghist_len, 1, YAW, cmdlag, uses);
				else
					USES_GAP(cl_anghist, cl_anghist_head, cl_anghist_len, 0, YAW, cmdlag, uses);
				bad = Wrong_Yaw(from[i], Facing(pv[i].viewangles), &cl_pendingcmd[i]);
				used[i] |= uses;
				wrong[i] |= bad && uses;
				unrelated[i] |= bad && !uses;
			}
			if (Command_Due())
			{
				unsigned int seq = Command_Send();
				if (!sends++ && !arm)
					for (i = 0; i < 2; i++)
					{
						sent = cl.outframes[seq & UPDATE_MASK].cmd[i];
						Door_Predict(&d, i, &sent);
					}
			}
			if (!f && arm)
			{
				for (i = 0; i < 2; i++)
					Door_Predict(&d, i, &crossed);
				sends = 1;	//its command was sent before; count from the next one
			}
		}
		knownyaw[up][arm].cases++;
		for (i = 0; i < 2; i++)
		{
			knownyaw[up][arm].gap[i] += gap[i];
			knownyaw[up][arm].used[i] += used[i];
			knownyaw[up][arm].wrong[i] += wrong[i];
			knownyaw[up][arm].unrelated[i] += unrelated[i];
		}
		knownyaw[up][arm].both += wrong[0] && wrong[1];
	}
}

static void Test_Fast(int scale)
{
	static const float small[] = {0.0000002f, -0.0000002f, 359.99997f, 360, 0.5f, -0.5f, 2, -2, 40, -40, 179.99f, -179.99f, 180};
	playerview_t *pv = &cl.playerview[0];
	int n, i;
	for (n = 0; n < scale * 6000; n++)
	{
		float frametime = 1 / PICK(rates), look = Range(-1, 1) < 0 ? Range(-700, -90) : Range(90, 700);
		Reset(Rand() % countof(limits));
		VectorSet(pv->viewangles, Range(cl.minpitch, cl.maxpitch), Range(0, 360), 0);
		if (Rand() & 1)
			pv->viewangles[PITCH] = PICK(pitches);
		pv->viewangles[PITCH] = bound(cl.minpitch, pv->viewangles[PITCH], cl.maxpitch);
		if (pv->viewangles[PITCH] < -0.001 && (Rand() & 1))
			pv->viewangles[PITCH] += 360;
		if (Rand() & 3)
			pv->viewangles[ROLL] = (Rand() & 1) ? Range(-0.99, 0.99) * 180 * frametime : PICK(small);	//the first clears on this frame
		Frame(FAST, look, Range(-400, 400), frametime);
		for (i = 0; i < 3; i++)	//and what it left behind
			Frame(FAST, i ? Range(-0.1, 0.1) : 0, 0, frametime);
	}
	for (n = 0; n < scale * 4000; n++)
	{	//the limits follow the surface: a look of over a quarter turn must end at the one it was heading for
		vec3_t up, f;
		float look = (Rand() & 1) ? Range(-700, -180) : Range(180, 700);
		double height;
		Reset(Rand() % countof(limits));
		VectorSet(pv->gravitydir, Range(-1, 1), Range(-1, 1), Range(-1, 1));
		VectorNormalize(pv->gravitydir);
		VectorNegate(pv->gravitydir, up);
		VectorSet(pv->viewangles, Range(-80, 80), Range(0, 360), Range(0, 360));
		pv->viewanglechange[PITCH] = look;
		CL_ClampPitch(0, 1 / PICK(rates));
		AngleVectors(pv->viewangles, f, NULL, NULL);
		height = -asin(bound(-1, DotProduct(f, up), 1)) * 180 / M_PI;
		Check(TILTFAST, fabs(height - (look < 0 ? cl.minpitch : cl.maxpitch)) < 0.1, "gravity %g %g %g, look %g: %.3f degrees below the surface's level, limits %g and %g",
			pv->gravitydir[0], pv->gravitydir[1], pv->gravitydir[2], look, height, cl.minpitch, cl.maxpitch);
	}
}

static void Test_Limits(int scale)
{
	static const float rolls[] = {0, 0.0000002f, 360, 20, -20};
	playerview_t *pv = &cl.playerview[0];
	int n, i, l, dir;
	for (n = 0; n < scale * 4; n++)
		for (l = 0; l < (int)countof(limits); l++)
			for (dir = -1; dir <= 1; dir += 2)
				for (i = 0; i < (int)countof(pitches) * (int)countof(rolls); i++)
				{
					int f;
					float limit, step = PICK(rates) < 100 ? 7.3f : 1.1f, frametime = 1 / PICK(rates);
					Reset(l);
					limit = dir < 0 ? cl.minpitch : cl.maxpitch;
					VectorSet(pv->viewangles, bound(cl.minpitch, pitches[i % countof(pitches)], cl.maxpitch), Range(0, 360), rolls[i / countof(pitches)]);
					if (Facing(pv->viewangles).pitch < -0.001)
						pv->viewangles[PITCH] += 360 * (n & 1);
					for (f = 0; f < 200; f++)
						Frame(LIMITS, dir * step, 0.1f, frametime);
					Check(LIMITS, fabs(Facing(pv->viewangles).pitch - limit) < AWAY, "looking toward %g stopped at %.9g", limit, pv->viewangles[PITCH]);
					if (!pv->viewangles[ROLL])	//and exactly on it, once the plain path has it
					{
						Frame(LIMITS, dir * step, 0, frametime);
						if (!pv->viewangles[ROLL])
							Check(LIMITS, Bits(pv->viewangles[PITCH]) == Bits(limit), "looking toward %g stopped at %.9g", limit, pv->viewangles[PITCH]);
					}
					Frame(LIMITS, -dir * 5, 0, frametime);
					Check(LIMITS, fabs(Facing(pv->viewangles).pitch - (limit - dir * 5)) < AWAY * 2, "looking 5 back from %g gave %.9g", limit, pv->viewangles[PITCH]);
				}
}

static void Test_Handover(int scale)
{
	playerview_t *pv = &cl.playerview[0];
	unsigned int n, i, flat[2] = {0, 0};
	for (n = 0; n < (unsigned int)scale * 6000; n++)
	{
		int how = n % 3;
		float frametime = 1 / PICK(rates);
		Reset(Rand() % 2);
		VectorSet(pv->viewangles, Range(cl.minpitch, cl.maxpitch), (Rand() & 1) ? 90 * (Rand() & 3) : Range(0, 360), 0);
		if (how == 0)
		{	//leaving 6DOF
			pv->pmovetype = PM_6DOF;
			CL_ClampPitch(0, frametime);
			pv->pmovetype = PM_NORMAL;
		}
		else if (how == 1)
		{	//gravity back to straight down
			VectorSet(pv->gravitydir, 0, 0, -2);
			pv->viewanglechange[YAW] = 0.022f;
			CL_ClampPitch(0, frametime);
			VectorSet(pv->gravitydir, 0, 0, -1);
		}
		else	//QC wrote a makevectors-style view (VF_CL_VIEWANGLES)
			pv->viewangles[PITCH] += (Rand() & 1) ? 360 : -360;
		if (how < 2 && pv->viewangles[PITCH] > 180 && !pv->viewangles[ROLL])
			flat[how]++;
		for (i = 0; i < 4; i++)
			Frame(HANDOVER, i & 1 ? Range(-2, 2) : 0, Range(-2, 2), i == 2 ? 0 : frametime);
	}
	Check(HANDOVER, flat[0] && flat[1], "no wrapped pitch with roll 0 came out of 6DOF (%u) or unusual gravity (%u)", flat[0], flat[1]);
}

static void Test_Messages(int scale)
{
	static const float step = 360.0/65536;
	playerview_t *pv = &cl.playerview[0];
	int n, i;
	for (n = 0; n < scale * 4000; n++)
	{
		int how = n % 4;
		float frametime = 1 / PICK(rates);
		vec3_t to = {Range(-80, 80), Range(-180, 180), 0}, was;
		facing_t want;
		Reset(0);
		VectorSet(pv->viewangles, Range(-80, -1) + 360, Range(0, 360), (how & 1) ? step : 0.0000002f);
		VectorCopy(pv->viewangles, was);
		for (i = 0; i < 2; i++)
			to[i] = (short)((int)(ANGLE2SHORT(to[i]))&65535) * (360.0/65536);	//a wire angle
		wirepos = 0;
		if (how < 2)
		{	//relative: the command it answers had this view in it, as a signed pitch
			usercmd_t *c = &cl.outframes[1].cmd[0];
			cl.outframes[1].cmd_sequence = 1;
			cl.outframes[1].senttime = realtime;
			for (i = 0; i < 3; i++)
			{
				c->angles[i] = (int)(ANGLE2SHORT(was[i]))&65535;
				wire[i] = (short)((int)((to[i] - SHORT2ANGLE(c->angles[i])) * (65536/360.0))&65535) * (360.0/65536);
			}
			Message_Delta(0);
			if (how == 1)
				Check(MESSAGES, pv->viewangles[ROLL] == 0, "the message left roll %.9g", pv->viewangles[ROLL]);
		}
		else
		{	//absolute; a float one can itself be past 180
			VectorCopy(to, wire);
			if (how == 3 && to[PITCH] < 0)
				wire[PITCH] += 360;
			Message_Absolute(0);
		}
		want = Facing(to);
		Check(MESSAGES, Apart(Facing(pv->viewangles), want) < step * 3, "message %.9g %.9g gave %.9g %.9g", to[0], to[1], pv->viewangles[0], pv->viewangles[1]);
		for (i = 0; i < 6; i++)
			Frame(MESSAGES, i ? Range(-1, 1) : 0, Range(-1, 1), i == 3 ? 0 : frametime);
	}
}

static void Test_LateWarp(int scale)
{
	playerview_t *pv = &cl.playerview[0];
	latewarp_snap_t snap;
	int n;
	for (n = 0; n < scale * 4000; n++)
	{
		float H[9], ordinary, want, base[2], shown;
		qboolean wrap = n & 1;
		Reset(Rand() % 2);
		ordinary = Range(cl.minpitch, wrap ? -0.01 : cl.maxpitch);
		if (wrap)
			ordinary = (float)(ordinary + 360) - 360;	//as a wrapped view holds it
		VectorSet(pv->viewangles, ordinary, Range(0, 360), 0);
		pv->playernum = 0; pv->viewentity = 1;
		pending[0] = (Rand() & 3) ? Range(-3, 3) : Range(-200, 200);
		pending[1] = Range(-3, 3);
		VectorCopy(pv->viewangles, lw.angles);
		lw.capturing = lw.scenedrawn = true;
		turned[0] = turned[1] = 0;
		Base_LW_ComputeWarp(H);
		base[0] = turned[0]; base[1] = turned[1];
		if (wrap)
			pv->viewangles[PITCH] += 360;
		VectorCopy(pv->viewangles, lw.angles);
		turned[0] = turned[1] = 0;
		Check(LATEWARP, LW_ComputeWarp(H) == LW_WARPED, "the warp stood aside");
		Check(LATEWARP, SameBits(turned, base, 2), "pitch %.9g (%.9g), pending %g: turned %g, not %g", pv->viewangles[PITCH], ordinary, pending[0], turned[0], base[0]);

		//r_latewarp 2's presenter, from the snapshot it is given
		LateWarp_Snapshot(&snap);
		want = bound(cl.minpitch, ordinary + pending[0], cl.maxpitch) - ordinary;
		shown = Presenter_Turn(&snap, pending[0]);
		Check(LATEWARP, snap.warp && Bits(shown) == Bits(want), "pitch %.9g (%.9g), pending %g: presenter turned %g, not %g", pv->viewangles[PITCH], ordinary, pending[0], shown, want);
	}
}

/*any float, weighted toward the values that decide a branch*/
static float Any(double span)
{
	static const float edges[] = {0, -0.0f, 1e-45f, -1e-45f, 1e-7f, -1e-7f, 44.999996f, 45, 69.99999f, 70, -70, -70.00001f, 80, 80.00001f,
		88.99999f, 89, -89, 89.00001f, 89.9f, -89.9f, 90, -90, 90.00001f, 179.99998f, -179.99998f, 180, -180};
	float f;
	unsigned int u;
	if (!(Rand() & 3))
	{
		f = PICK(edges);
		return fabs(f) <= span ? f : 0;
	}
	if (!(Rand() & 3))
	{	//random bits
		u = Rand();
		memcpy(&f, &u, sizeof(f));
		if (!IS_NAN(f) && fabs(f) <= span)
			return f;
	}
	return Range(-span, span);
}
static float NotFinite(void)
{
	static const unsigned int bits[] = {0x7f800000, 0xff800000, 0x7fc00000, 0xffc00001};
	unsigned int u = PICK(bits);
	float f;
	memcpy(&f, &u, sizeof(f));
	return f;
}
/*everything CL_ClampPitch reads; pitch and roll are the caller's*/
static int RandomState(playerview_t **view)
{
	static const int protocols[] = {CP_UNKNOWN, CP_QUAKEWORLD, CP_NETQUAKE, CP_PLUGIN, CP_QUAKE2, CP_QUAKE3};
	static const float counts[] = {0.022f, -0.022f, 0.0055f, 0.88f};
	int seat = Rand() % MAX_SPLITS, i;
	playerview_t *pv = &cl.playerview[seat];
	Reset(Rand() % countof(limits));
	if (seat)
		*pv = cl.playerview[0];
	cls.protocol = PICK(protocols);
	cl.q2frame.seat[seat].playerstate.pmove.delta_angles[PITCH] = Rand();
	pv->pmovetype = (Rand() & 1) ? PM_NORMAL : PM_SPECTATOR;
	in_vraim.ival = !(Rand() & 7);
	pv->vrdev[VRDEV_HEAD].status = (Rand() & 1) ? VRSTATUS_ANG : 0;
	for (i = 0; i < 3; i++)
		pv->vrdev[VRDEV_HEAD].angles[i] = Rand();
	pv->viewangles[YAW] = (Rand() & 1) ? Range(-360, 360) : Any(100000);
	for (i = 0; i < 3; i++)
		switch (Rand() % 5)
		{
		case 0: break;
		case 1: pv->viewanglechange[i] = PICK(counts) * ((int)(Rand() % 400) - 200); break;	//mouse
		case 2: pv->viewanglechange[i] = Range(-5, 5); break;	//keys and controllers
		case 3: pv->viewanglechange[i] = Any(720); break;
		case 4: pv->viewanglechange[i] = -0.0f; break;
		}
	*view = pv;
	return seat;
}
/*two clamps, as a command's first frame gets, by each function from the same state*/
static void Same(int g, int seat)
{
	playerview_t *pv = &cl.playerview[seat];
	static playerview_t start, got;
	float frametime = (Rand() & 7) ? 1 / PICK(rates) : 0;
	start = *pv;
	CL_ClampPitch(seat, frametime);
	CL_ClampPitch(seat, 0);
	got = *pv;
	*pv = start;
	Base_CL_ClampPitch(seat, frametime);
	Base_CL_ClampPitch(seat, 0);
	Check(g, !memcmp(&got, pv, sizeof(got)), "protocol %i, view %.9g %.9g %.9g [%08x], change %.9g %.9g %.9g, gravity %g %g %g, %g s: %.9g %.9g %.9g, was %.9g %.9g %.9g",
		cls.protocol, start.viewangles[0], start.viewangles[1], start.viewangles[2], Bits(start.viewangles[0]),
		start.viewanglechange[0], start.viewanglechange[1], start.viewanglechange[2], start.gravitydir[0], start.gravitydir[1], start.gravitydir[2],
		frametime, got.viewangles[0], got.viewangles[1], got.viewangles[2], pv->viewangles[0], pv->viewangles[1], pv->viewangles[2]);
}
static void Test_Same(int scale)
{
	static const float rolls[] = {0.0000002f, -0.0000002f, 360, 359.99997f, 180, -180, 0.0055f};
	playerview_t *pv;
	int n, seat, i;
	for (n = 0; n < scale * 60000; n++)
	{
		seat = RandomState(&pv);
		pv->viewangles[PITCH] = (Rand() & 63) ? Any(180) : NotFinite();
		pv->viewangles[ROLL] = (Rand() & 1) ? 0.0f : -0.0f;
		//any roll a key adds starts the second clamp on the matrix path: its look is 0
		if (!(Rand() & 63))
			pv->viewanglechange[PITCH] = NotFinite();
		Same(SAMEPLAIN, seat);
	}
	for (n = 0; n < scale * 60000; n++)
	{
		seat = RandomState(&pv);
		pv->viewangles[PITCH] = (Rand() & 1) ? Any(180) : Range(-720, 720);
		pv->viewangles[ROLL] = (Rand() & 1) ? PICK(rolls) : Range(-360, 360);
		if (Rand() & 1)
		{	//any direction and length, none included
			for (i = 0; i < 3; i++)
				pv->gravitydir[i] = (Rand() & 3) ? Range(-2, 2) : 0;
			if (pv->gravitydir[2] == -1)
				pv->gravitydir[2] = 1;
			if (Rand() & 1)
				pv->viewangles[ROLL] = 0;
		}
		pv->viewanglechange[PITCH] = fmod(pv->viewanglechange[PITCH], 89.9);
		//the second clamp can be the plain path's, whose wrapped pitch is the fault: one clamp here
		{
			static playerview_t start, got;
			float frametime = (Rand() & 7) ? 1 / PICK(rates) : 0;
			start = *pv;
			CL_ClampPitch(seat, frametime);
			got = *pv;
			*pv = start;
			Base_CL_ClampPitch(seat, frametime);
			Check(SAMEMATRIX, !memcmp(&got, pv, sizeof(got)), "protocol %i, view %.9g %.9g %.9g, change %.9g %.9g, gravity %g %g %g, %g s: %.9g %.9g %.9g, was %.9g %.9g %.9g",
				cls.protocol, start.viewangles[0], start.viewangles[1], start.viewangles[2], start.viewanglechange[0], start.viewanglechange[1],
				start.gravitydir[0], start.gravitydir[1], start.gravitydir[2], frametime,
				got.viewangles[0], got.viewangles[1], got.viewangles[2], pv->viewangles[0], pv->viewangles[1], pv->viewangles[2]);
		}
	}
	for (n = 0; n < scale * 20000; n++)
	{	//wrapped pitch and any look included
		seat = RandomState(&pv);
		pv->viewangles[PITCH] = (Rand() & 1) ? Any(180) : Range(-1080, 1080);
		pv->viewangles[ROLL] = 0;
		switch (n % 3)
		{
		case 0: pv->pmovetype = PM_6DOF; pv->viewangles[ROLL] = Range(-360, 360); break;
		case 1: cl.intermissionmode = IM_NQCUTSCENE; pv->viewangles[ROLL] = Range(-360, 360); break;
		case 2: cls.protocol = (Rand() & 1) ? CP_QUAKE2 : CP_QUAKE3; pv->viewanglechange[ROLL] = 0; break;
		}
		Same(SAMEOTHER, seat);
	}
}

int main(int argc, char **argv)
{
	int i, failed = 0, scale = argc > 2 ? atoi(argv[2]) : 1;
	seed = argc > 1 ? strtoull(argv[1], NULL, 0) : 1952;
	r_latewarp_debugmove.string = r_latewarp_debugturn.string = "";
	printf("seed %llu, scale %i\n", seed, scale);
	if (!seed || scale < 1)
		return 2;
	Test_Now(scale);
	Test_Doors(scale * 2);
	Test_Turns(scale);
	Test_Commands(scale);
	Test_Fast(scale);
	Test_Limits(scale);
	Test_Handover(scale);
	Test_Messages(scale);
	Test_LateWarp(scale);
	Test_Display(scale);
	Test_Same(scale);
	Test_KnownYaw(scale);
	for (i=0;i<4;i++) {
		__typeof__(knownyaw[0][0]) *t=&knownyaw[i & 1][i >> 1];
		Check(TURNS,t->used[0] && t->wrong[1] && !t->wrong[0],"forced yaw case %d: used %u, baseline wrong %u, subject wrong %u",i,t->used[0],t->wrong[1],t->wrong[0]);
	}
	Check(DOORS, covered.now && covered.cleared && covered.clearedfast,
		"not reached: up with roll exactly 0 %u, roll clearing while up %u, with a fast look %u", covered.now, covered.cleared, covered.clearedfast);
	Check(COMMANDS, covered.resampledpitch && covered.resampledyaw, "no command sent used a resampled pitch (%u) or yaw (%u)", covered.resampledpitch, covered.resampledyaw);
	Check(DISPLAY, covered.warpwrapped[0] && covered.warpwrapped[1] && covered.warpwrapped[2], "no wrapped pitch under r_latewarp 0, 1 or 2 (%u %u %u)",
		covered.warpwrapped[0], covered.warpwrapped[1], covered.warpwrapped[2]);
	for (i = 0; i < NUMGROUPS; i++)
	{
		printf("%s %-58s %8u checks, %u failed\n", groups[i].fails ? "FAIL" : "PASS", groups[i].name, groups[i].cases, groups[i].fails);
		if (groups[i].fails)
			printf("     first: %s\n", groups[i].first);
		failed += groups[i].fails || !groups[i].cases;
	}
	printf("doors reached: up with roll exactly 0 %u, roll clearing while up %u, with a fast look %u\n", covered.now, covered.cleared, covered.clearedfast);
	printf("ordinary commands sent with a resampled pitch %u, yaw %u\n", covered.resampledpitch, covered.resampledyaw);
	for (i = 0; i < 2; i++)
		printf("crossing predicted %s: pitch samples two turns apart in %u of %u cases, used by a sent command in %u, a wrong pitch in a command in %u\n",
			i ? "between a command's first two frames" : "as its command is sent", late[i].two, late[i].cases, late[i].used, late[i].wrong);
	for (i = 0; i < 4; i++)
		printf("Yaw regression: looking %s, crossing predicted %s, of %u cases made to reach it. Samples two turns apart: "
			"parent %u, this tree %u. Used by a sent command: parent %u, this tree %u. Wrong yaw sent: parent %u, this tree %u, both %u. "
			"(Wrong without such a pair: %u, %u)\n", i & 1 ? "up" : "down",
			i & 2 ? "between a command's first two frames" : "as its command is sent", knownyaw[i & 1][i >> 1].cases,
			knownyaw[i & 1][i >> 1].gap[1], knownyaw[i & 1][i >> 1].gap[0], knownyaw[i & 1][i >> 1].used[1], knownyaw[i & 1][i >> 1].used[0],
			knownyaw[i & 1][i >> 1].wrong[1], knownyaw[i & 1][i >> 1].wrong[0], knownyaw[i & 1][i >> 1].both,
			knownyaw[i & 1][i >> 1].unrelated[1], knownyaw[i & 1][i >> 1].unrelated[0]);
	return failed ? 1 : 0;
}
