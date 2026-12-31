/*FTESurf Patch 2688: game controllers on Linux, read from evdev (/dev/input/event*).

  The window backends (gl_vidwayland.c, gl_vidlinuxglx.c) give us keyboards and mice; neither protocol carries controllers. This
  file reads them, for both, and says what in_win.c's XInput code says: the same six axes and the same K_GP_ keys, so binds, dead
  zones, the journal and the controller mark (Patch 1694) see no difference.

  Buttons follow the kernel's Documentation/input/gamepad.rst, with SDL's exceptions (SDL_sysjoystick.c), because Steam's virtual
  pads and most drivers are tested against SDL. SDL's environment variables are how Steam tells a game which devices it has
  taken over: without them the Steam Deck's own controls would arrive twice.*/
#include "quakedef.h"

#ifdef __linux__
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

//newer than some kernel headers
#ifndef BTN_GRIPL
#define BTN_GRIPL	0x224
#define BTN_GRIPR	0x225
#define BTN_GRIPL2	0x226
#define BTN_GRIPR2	0x227
#endif

#define EVDIR "/dev/input"
#define EV_WORDS(n) (((n)+8*sizeof(long)-1)/(8*sizeof(long)))
#define EV_BIT(a,b) (((a)[(b)/(8*sizeof(long))]>>((b)%(8*sizeof(long))))&1)

#define VENDOR_SONY 0x054c
#define VENDOR_NINTENDO 0x057e
#define VENDOR_VALVE 0x28de
#define PRODUCT_STEAMVIRTUAL 0x11ff

static cvar_t in_steamdesktop = CVARFD("in_steamdesktop", "0", CVAR_NOSET|CVAR_NOSAVE, "1: a Steam Deck in Desktop Mode, and Steam did not start the game: it sends the controls as keys and a mouse until its Menu button is held.");
static cvar_t vid_keyboardroom = CVARFD("vid_keyboardroom", "1", CVAR_ARCHIVE, "Leaves full screen while you type or bind a key: an on-screen keyboard opens behind a full-screen game.\n0: never\n1: on a Steam Deck in Desktop Mode\n2: always");
static cvar_t in_gamepad = CVARFD("in_gamepad", "1", CVAR_ARCHIVE, "Reads game controllers. Those plugged in later are picked up.\n0: ignore them.");

enum
{	//buttons made from axes, after the real ones in evpad_s.down
	EB_LT_UP, EB_LT_DOWN, EB_LT_LEFT, EB_LT_RIGHT,
	EB_RT_UP, EB_RT_DOWN, EB_RT_LEFT, EB_RT_RIGHT,
	EB_LTRIGGER, EB_RTRIGGER,
	EB_HAT_UP, EB_HAT_DOWN, EB_HAT_LEFT, EB_HAT_RIGHT,
	EB_COUNT
};
static const int ev_axiskeys[EB_COUNT] =
{
	K_GP_LEFT_THUMB_UP, K_GP_LEFT_THUMB_DOWN, K_GP_LEFT_THUMB_LEFT, K_GP_LEFT_THUMB_RIGHT,
	K_GP_RIGHT_THUMB_UP, K_GP_RIGHT_THUMB_DOWN, K_GP_RIGHT_THUMB_LEFT, K_GP_RIGHT_THUMB_RIGHT,
	K_GP_LEFT_TRIGGER, K_GP_RIGHT_TRIGGER,
	K_GP_DPAD_UP, K_GP_DPAD_DOWN, K_GP_DPAD_LEFT, K_GP_DPAD_RIGHT
};
#define MAXHELD 40
#define AX_NONE -1
#define AX_HAT -2

/*FTESurf Patch 2692: rumble. Giving an effect to Steam's virtual pad waits for Steam to answer (the kernel's uinput.c, up to 30
  seconds), so that has a thread and a file of its own. The thread opens the node at a pad's first rumble and never touches evpad.*/
static struct evff_s
{
	//under evff_cond
	qboolean used;		//set by the main thread, cleared by the other
	qboolean gone;		//the pad was closed
	int padfd;			//and what it was read from: closing that waits for Steam as well
	char node[32];
	quint16_t low, high;
	int length;			//milliseconds
	unsigned int wanted, done;
	int error;			//why it has none, for the main thread to say
	//the thread's own
	int fd;				//-1: not opened yet, -2: has no rumble
	struct ff_effect fx;
} evff[16];		//twice the pads: a closed one may still be waiting for its thread
static void *evff_cond;

static struct evpad_s
{
	int fd;				//-1: free
	char node[32];		//eventN
	char name[128];
	struct input_id id;
	unsigned int devid;	//DEVID_UNSET until it is used, as in_win.c does
	qboolean triggeraxes;
	signed char axisof[ABS_CNT];	//GPAXIS_*, AX_HAT, or AX_NONE
	struct input_absinfo abs[ABS_CNT];
	float axis[6], sent[6];
	int held[MAXHELD];	//qkeys that are down, released if the pad goes
	int numheld;
	unsigned int axisbuttons;	//1<<EB_*
	qboolean dropped;	//the kernel's queue overflowed: ignore events up to the next report, then ask for the state
	struct evff_s *ff;
	double rumbleend;	//0: silent
} evpad[8];
static int ev_notify = -1;
static qboolean ev_started, ev_rescan, ev_norumble;

static int EV_AllocateDevID(void)
{	//as in_win.c: the first press gives a pad its player
	extern cvar_t in_skipplayerone;
	int id, j;
	for (id = in_skipplayerone.ival?1:0; ; id++)
	{
		for (j = 0; j < countof(evpad); j++)
			if (evpad[j].fd >= 0 && evpad[j].devid == id)
				break;
		if (j == countof(evpad))
			return id;
	}
}

static int EV_ButtonKey(struct evpad_s *p, int code)
{
	qboolean positional = p->id.vendor == VENDOR_SONY || p->id.vendor == VENDOR_NINTENDO;
	if (code >= BTN_TRIGGER_HAPPY1 && code <= BTN_TRIGGER_HAPPY4)
	{	//each driver has its own use for these four
		static const int valve[4] = {K_GP_PADDLE2, K_GP_PADDLE1, K_GP_PADDLE4, K_GP_PADDLE3};	//hid-steam before BTN_GRIP*: L4 R4 L5 R5
		static const int sony[4] = {0, 0, K_GP_PADDLE2, K_GP_PADDLE1};	//hid-playstation, the DualSense Edge: Fn, Fn, left and right paddle
		static const int other[4] = {K_GP_DPAD_LEFT, K_GP_DPAD_RIGHT, K_GP_DPAD_UP, K_GP_DPAD_DOWN};	//xpad, for dance mats
		code -= BTN_TRIGGER_HAPPY1;
		return (p->id.vendor == VENDOR_VALVE)?valve[code]:(p->id.vendor == VENDOR_SONY)?sony[code]:other[code];
	}
	switch(code)
	{
	case BTN_SOUTH:		return K_GP_DIAMOND_DOWN;
	case BTN_EAST:		return K_GP_DIAMOND_RIGHT;
	//BTN_NORTH is also BTN_X, which is the left one on an xbox pad. The drivers of these two makers mean north.
	case BTN_NORTH:		return positional?K_GP_DIAMOND_UP:K_GP_DIAMOND_LEFT;
	case BTN_WEST:		return positional?K_GP_DIAMOND_LEFT:K_GP_DIAMOND_UP;
	case BTN_TL:		return K_GP_LEFT_SHOULDER;
	case BTN_TR:		return K_GP_RIGHT_SHOULDER;
	case BTN_TL2:		return p->triggeraxes ? 0 : K_GP_LEFT_TRIGGER;	//the axis says it already
	case BTN_TR2:		return p->triggeraxes ? 0 : K_GP_RIGHT_TRIGGER;
	case BTN_SELECT:	return K_GP_VIEW;
	case BTN_START:		return K_GP_MENU;
	case BTN_MODE:		return K_GP_GUIDE;
	case BTN_THUMBL:	return K_GP_LEFT_STICK;
	case BTN_THUMBR:	return K_GP_RIGHT_STICK;
	case BTN_DPAD_UP:	return K_GP_DPAD_UP;
	case BTN_DPAD_DOWN:	return K_GP_DPAD_DOWN;
	case BTN_DPAD_LEFT:	return K_GP_DPAD_LEFT;
	case BTN_DPAD_RIGHT:	return K_GP_DPAD_RIGHT;
	case BTN_GRIPR:
	case BTN_GEAR_UP:	//the 2015 Steam Controller, before BTN_GRIP*
	case BTN_TRIGGER_HAPPY5:	return K_GP_PADDLE1;	//5-8: xpad before BTN_GRIP*
	case BTN_GRIPL:
	case BTN_GEAR_DOWN:
	case BTN_TRIGGER_HAPPY7:	return K_GP_PADDLE2;
	case BTN_GRIPR2:
	case BTN_TRIGGER_HAPPY6:	return K_GP_PADDLE3;
	case BTN_GRIPL2:
	case BTN_TRIGGER_HAPPY8:	return K_GP_PADDLE4;
	case KEY_RECORD:	return K_GP_MISC1;
	}
	return 0;
}

static void EV_SendKey(struct evpad_s *p, int qkey, qboolean down)
{
	int i;
	for (i = 0; i < p->numheld && p->held[i] != qkey; i++)
		;
	if (down == (i < p->numheld))
		return;	//known
	if (down)
	{
		if (!vid.activeapp || p->numheld == MAXHELD)
			return;	//someone else's press
		if (p->devid == DEVID_UNSET)
			p->devid = EV_AllocateDevID();
		p->held[p->numheld++] = qkey;
	}
	else
		p->held[i] = p->held[--p->numheld];
	IN_KeyEvent(p->devid, down, qkey, 0);
}

static int EV_RumbleThread(void *unused)
{
	struct evff_s *f, now;
	struct input_event play;
	char path[64];
	int err;
	Sys_LockConditional(evff_cond);
	for (;;)
	{
		for (f = evff; f < evff+countof(evff) && f->wanted == f->done; f++)
			;
		if (f == evff+countof(evff))
		{
			Sys_ConditionWait(evff_cond);
			continue;
		}
		f->done = f->wanted;
		now = *f;
		Sys_UnlockConditional(evff_cond);

		err = 0;
		if (f->fd == -1 && !now.gone)
		{
			Q_snprintfz(path, sizeof(path), EVDIR"/%s", now.node);
			f->fd = open(path, O_RDWR|O_NONBLOCK|O_CLOEXEC);
			memset(&f->fx, 0, sizeof(f->fx));
			f->fx.type = FF_RUMBLE;	//the kernel makes this a sine for a pad that only has those
			f->fx.id = -1;
			if (f->fd < 0)
			{
				err = errno;
				f->fd = -2;
			}
		}
		if (f->fd >= 0)
		{	//as SDL does it, silence included: a new strength for the same effect, then play
			f->fx.u.rumble.strong_magnitude = now.low;
			f->fx.u.rumble.weak_magnitude = now.high;
			f->fx.replay.length = now.length;
			if (ioctl(f->fd, EVIOCSFF, &f->fx) < 0)
			{
				f->fx.id = -1;	//the driver may have lost it
				if (ioctl(f->fd, EVIOCSFF, &f->fx) < 0)
					err = errno;
			}
			if (!err)
			{
				memset(&play, 0, sizeof(play));
				play.type = EV_FF;
				play.code = f->fx.id;
				play.value = 1;
				if (write(f->fd, &play, sizeof(play)) < 0)
					err = errno;
			}
			if (err || now.gone)
			{
				close(f->fd);	//stops what still plays
				f->fd = -2;
			}
		}
		if (now.gone)
			close(now.padfd);

		Sys_LockConditional(evff_cond);
		if (err)
			f->error = err;
		if (now.gone)
			f->used = false;
	}
	return 0;
}
static void EV_Rumble(struct evpad_s *p, unsigned int low, unsigned int high, unsigned int length, qboolean gone)
{
	struct evff_s *f = p->ff;
	int i;
	if (!f)
	{
		void *thread;
		if (!(low|high))
			return;
		if (!evff_cond)
		{
			evff_cond = Sys_CreateConditional();
			thread = evff_cond?Sys_CreateThread("rumble", EV_RumbleThread, NULL, THREADP_NORMAL, 0):NULL;
			if (!thread)
			{
				Con_Printf("Controller rumble: no thread\n");
				ev_norumble = true;
				return;
			}
			Sys_DetachThread(thread);
		}
		if (ev_norumble)
			return;
		Sys_LockConditional(evff_cond);
		for (i = 0; i < countof(evff) && evff[i].used; i++)
			;
		if (i < countof(evff))
		{
			f = p->ff = &evff[i];
			f->used = true;
			f->gone = false;
			f->error = 0;
			f->fd = -1;
			Q_strncpyz(f->node, p->node, sizeof(f->node));
		}
		Sys_UnlockConditional(evff_cond);
		if (!f)
			return;
	}
	if (!(low|high) && !p->rumbleend && !gone)
		return;	//is silent
	Sys_LockConditional(evff_cond);
	f->low = low;
	f->high = high;
	f->length = length;
	f->gone = gone;
	f->padfd = p->fd;
	f->wanted++;
	Sys_ConditionSignal(evff_cond);
	Sys_UnlockConditional(evff_cond);
	p->rumbleend = (low|high)?Sys_DoubleTime() + length/1000.0:0;
}

static void EV_ReleaseAll(struct evpad_s *p)
{
	int i;
	EV_Rumble(p, 0, 0, 0, false);
	while (p->numheld)
		EV_SendKey(p, p->held[p->numheld-1], false);
	p->axisbuttons = 0;
	for (i = 0; i < countof(p->sent); i++)
	{
		if (p->sent[i] && p->devid != DEVID_UNSET)
			IN_JoystickAxisEvent(p->devid, i, 0);
		p->sent[i] = 0;
	}
}

static void EV_AxisButton(struct evpad_s *p, int button, float value)
{	//let go a little later than pressed, or a stick resting at the edge chatters
	qboolean was = !!(p->axisbuttons & (1u<<button));
	qboolean is = value > (was?0.4:0.5);
	if (is == was)
		return;
	p->axisbuttons ^= 1u<<button;
	EV_SendKey(p, ev_axiskeys[button], is);
}
static void EV_Abs(struct evpad_s *p, int code, int value)
{
	const struct input_absinfo *a = &p->abs[code];
	int ax = p->axisof[code];
	float v;
	if (code == ABS_HAT0X || code == ABS_HAT0Y)
	{
		if (ax != AX_HAT)
			return;
		v = value;
		EV_AxisButton(p, (code == ABS_HAT0X)?EB_HAT_LEFT:EB_HAT_UP, -v);
		EV_AxisButton(p, (code == ABS_HAT0X)?EB_HAT_RIGHT:EB_HAT_DOWN, v);
		return;
	}
	if (ax < 0 || a->maximum <= a->minimum)
		return;
	v = (value - (double)a->minimum) / ((double)a->maximum - a->minimum);
	v = bound(0, v, 1);
	if (ax == GPAXIS_LT_TRIGGER || ax == GPAXIS_RT_TRIGGER)
		EV_AxisButton(p, (ax == GPAXIS_LT_TRIGGER)?EB_LTRIGGER:EB_RTRIGGER, v);
	else
	{
		int first = (ax >= GPAXIS_RT_RIGHT)?EB_RT_UP:EB_LT_UP;
		qboolean down = (ax == GPAXIS_LT_DOWN || ax == GPAXIS_RT_DOWN);
		v = v*2 - 1;
		EV_AxisButton(p, first+(down?0:2), -v);
		EV_AxisButton(p, first+(down?1:3), v);
	}
	p->axis[ax] = v;
}

static void EV_Resync(struct evpad_s *p)
{	//the kernel dropped events (a long hitch): ask what is down, and say only what changed
	unsigned long keys[EV_WORDS(KEY_CNT)] = {0};
	struct input_absinfo a;
	int i, h;
	for (i = 0; i < ABS_CNT; i++)
		if (p->axisof[i] != AX_NONE && ioctl(p->fd, EVIOCGABS(i), &a) >= 0)
			EV_Abs(p, i, a.value);
	if (ioctl(p->fd, EVIOCGKEY(sizeof(keys)), keys) < 0)
		return;
	for (h = p->numheld-1; h >= 0; h--)
	{
		for (i = 0; i < EB_COUNT; i++)
			if ((p->axisbuttons & (1u<<i)) && ev_axiskeys[i] == p->held[h])
				break;
		if (i < EB_COUNT)
			continue;
		for (i = BTN_MISC; i < KEY_CNT; i++)
			if (EV_BIT(keys, i) && EV_ButtonKey(p, i) == p->held[h])
				break;
		if (i == KEY_CNT)
			EV_SendKey(p, p->held[h], false);
	}
	for (i = BTN_MISC; i < KEY_CNT; i++)
		if (EV_BIT(keys, i) && EV_ButtonKey(p, i))
			EV_SendKey(p, EV_ButtonKey(p, i), true);
}

static void EV_Close(struct evpad_s *p, const char *why)
{
	if (p->fd < 0)
		return;
	EV_ReleaseAll(p);
	if (p->ff)
		EV_Rumble(p, 0, 0, 0, true);	//closes it
	else
		close(p->fd);
	p->ff = NULL;
	p->fd = -1;
	if (why)
		Con_Printf("Controller %s: %s\n", why, p->name);
	ev_rescan = true;	//there may be one that waited for this one to go
}

//Steam's lists: "0x045e/0x028e,0x054c/0x0ce6"
static qboolean EV_InDeviceList(const char *list, unsigned int vendor, unsigned int product)
{
	while (list && (list = strstr(list, "0x")))
	{
		char *end;
		unsigned int v = strtoul(list, &end, 16);
		list = end;
		if (*end != '/')
			continue;
		if (v == vendor && strtoul(end+1, &end, 16) == product)
			return true;
		list = end;
	}
	return false;
}
static qboolean EV_IsSteamCopy(const struct input_id *id)
{	//Steam's virtual pad, in a game that Steam did not start: a copy of a pad that may be here as well
	const char *allow = getenv("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD");
	return id->vendor == VENDOR_VALVE && id->product == PRODUCT_STEAMVIRTUAL && (!allow || !*allow || *allow == '0');
}
static qboolean EV_Ignored(const struct input_id *id)
{
	const char *only = getenv("SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT");
	int i;
	if (id->vendor == VENDOR_VALVE && id->product == PRODUCT_STEAMVIRTUAL)
	{	//SDL never takes a copy. We take it when it is all there is: a Steam Deck in Desktop Mode whose layout was switched to a
		//gamepad has no other, as Steam holds the real one.
		for (i = 0; EV_IsSteamCopy(id) && i < countof(evpad); i++)
			if (evpad[i].fd >= 0 && !EV_IsSteamCopy(&evpad[i].id))
				return true;
		return false;
	}
	if (only && strstr(only, "0x"))
		return !EV_InDeviceList(only, id->vendor, id->product);
	return EV_InDeviceList(getenv("SDL_GAMECONTROLLER_IGNORE_DEVICES"), id->vendor, id->product);
}

/*Closing an evdev node can take the kernel tens of milliseconds, so the ones that are no controller are told apart by what sysfs
  says of their buttons. It prints them as longs in hex, the highest first.*/
static qboolean EV_WorthOpening(const char *node)
{
	char path[128], buf[1024], *word[EV_WORDS(KEY_CNT)+1], *c;
	int fd, len, n = 0, i;
	Q_snprintfz(path, sizeof(path), "/sys/class/input/%s/device/capabilities/key", node);
	fd = open(path, O_RDONLY|O_CLOEXEC);
	if (fd < 0)
		return true;	//unknown
	len = read(fd, buf, sizeof(buf)-1);
	close(fd);
	if (len <= 0)
		return true;
	buf[len] = 0;
	for (c = strtok(buf, " \n"); c && n < countof(word); c = strtok(NULL, " \n"))
		word[n++] = c;
	i = n-1 - (int)(BTN_GAMEPAD/(8*sizeof(long)));
	if (i < 0)
		return false;
	return (strtoul(word[i], NULL, 16) >> (BTN_GAMEPAD%(8*sizeof(long)))) & 1;
}

/*FTESurf Patch 2695: Steam sends a game its own controller layout only while it sees the game's window in front, and Steam sees X11
  windows only. In front of a Wayland window it keeps its desktop layout: on a Steam Deck the stick and the d-pad are both the arrow
  keys, and its virtual pad says nothing. SteamOS 3.8's Desktop Mode is a Wayland session. So what Steam started, with a controller
  there, takes X11 (WL_GetPriority). Game Mode has no Wayland for games and was right already.*/
static qboolean EV_DeckDesktop(void)
{
	static int is = -1;
	if (is < 0)
	{
		char buf[32];
		int fd = open("/sys/class/dmi/id/product_name", O_RDONLY|O_CLOEXEC), len = 0;
		const char *gs = getenv("GAMESCOPE_WAYLAND_DISPLAY");
		if (fd >= 0)
		{
			len = read(fd, buf, sizeof(buf)-1);
			close(fd);
		}
		buf[max(0,len)] = 0;
		is = (!strcmp(buf, "Jupiter\n") || !strcmp(buf, "Galileo\n")) && !(gs && *gs);	//the LCD and the OLED Deck
	}
	return is;
}
qboolean EVDEV_SteamLayouts(void)
{
	const char *steam = getenv("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD");
	const char *x = getenv("DISPLAY");
	struct dirent *e;
	qboolean found;
	DIR *d;
	if (!steam || !*steam || *steam == '0' || !x || !*x)
		return false;
	found = EV_DeckDesktop();
	if (!found && (d = opendir(EVDIR)))
	{
		while (!found && (e = readdir(d)))
			found = !strncmp(e->d_name, "event", 5) && EV_WorthOpening(e->d_name);
		closedir(d);
	}
	return found;
}
//whether the window should leave full screen for now
qboolean EVDEV_KeyboardRoom(void)
{
	static double until;
	double now = Sys_DoubleTime();
	if (!vid.activeapp || !vid_keyboardroom.ival || (vid_keyboardroom.ival == 1 && !EV_DeckDesktop()))
		until = 0;
	else if (vid.textfield || vid.textkey || vid.ime_allow)
		until = now + 0.5;	//from one field to the next it stays
	return now < until;
}

static void EV_MapAxes(struct evpad_s *p, const unsigned long *absbits, const unsigned long *keybits)
{
	int i, rx = -1, ry = -1, lt = -1, rt = -1;
	#define HAS(a) EV_BIT(absbits, a)
	for (i = 0; i < ABS_CNT; i++)
		p->axisof[i] = AX_NONE;
	if (HAS(ABS_RX) && HAS(ABS_RY))
		rx = ABS_RX, ry = ABS_RY;
	else if (HAS(ABS_Z) && HAS(ABS_RZ))
		rx = ABS_Z, ry = ABS_RZ;
	if (HAS(ABS_HAT2Y) && HAS(ABS_HAT2X))
		lt = ABS_HAT2Y, rt = ABS_HAT2X;
	else if (HAS(ABS_BRAKE) && HAS(ABS_GAS))
		lt = ABS_BRAKE, rt = ABS_GAS;
	else if (rx != ABS_Z && HAS(ABS_Z) && HAS(ABS_RZ))
		lt = ABS_Z, rt = ABS_RZ;
	p->axisof[ABS_X] = GPAXIS_LT_RIGHT;
	p->axisof[ABS_Y] = GPAXIS_LT_DOWN;
	if (rx >= 0)
		p->axisof[rx] = GPAXIS_RT_RIGHT, p->axisof[ry] = GPAXIS_RT_DOWN;
	if (lt >= 0)
	{
		p->axisof[lt] = GPAXIS_LT_TRIGGER, p->axisof[rt] = GPAXIS_RT_TRIGGER;
		p->triggeraxes = true;
	}
	//with d-pad buttons the hat is something else (the Steam Deck's left trackpad)
	if (HAS(ABS_HAT0X) && HAS(ABS_HAT0Y) && !EV_BIT(keybits, BTN_DPAD_UP))
		p->axisof[ABS_HAT0X] = p->axisof[ABS_HAT0Y] = AX_HAT;
	#undef HAS
	for (i = 0; i < ABS_CNT; i++)
		if (p->axisof[i] != AX_NONE && ioctl(p->fd, EVIOCGABS(i), &p->abs[i]) < 0)
			p->axisof[i] = AX_NONE;
}

static void EV_TryOpen(const char *node)
{
	unsigned long keybits[EV_WORDS(KEY_CNT)] = {0}, absbits[EV_WORDS(ABS_CNT)] = {0};
	struct evpad_s *p = NULL;
	char path[64];
	int i, fd;
	if (strncmp(node, "event", 5) || strlen(node) >= sizeof(p->node))
		return;
	for (i = 0; i < countof(evpad); i++)
	{
		if (evpad[i].fd >= 0 && !strcmp(evpad[i].node, node))
			return;	//have it
		if (evpad[i].fd < 0 && !p)
			p = &evpad[i];
	}
	if (!p || !EV_WorthOpening(node))
		return;
	Q_snprintfz(path, sizeof(path), EVDIR"/%s", node);
	fd = open(path, O_RDONLY|O_NONBLOCK|O_CLOEXEC);
	if (fd < 0)
	{	//udev grants access a moment after the node appears, and that raises another event
		Con_DPrintf("%s: %s\n", path, strerror(errno));
		return;
	}
	memset(p, 0, sizeof(*p));
	p->fd = -1;
	p->devid = DEVID_UNSET;
	Q_strncpyz(p->node, node, sizeof(p->node));
	if (ioctl(fd, EVIOCGID, &p->id) < 0 ||
		ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0 ||
		ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) < 0 ||
		!EV_BIT(keybits, BTN_GAMEPAD) ||
		!EV_BIT(absbits, ABS_X) || !EV_BIT(absbits, ABS_Y) || EV_Ignored(&p->id))
	{
		close(fd);
		return;
	}
	if (ioctl(fd, EVIOCGNAME(sizeof(p->name)-1), p->name) < 0 || !*p->name)
		Q_strncpyz(p->name, "controller", sizeof(p->name));
	p->fd = fd;
	if (!EV_IsSteamCopy(&p->id))
		for (i = 0; i < countof(evpad); i++)
			if (evpad[i].fd >= 0 && EV_IsSteamCopy(&evpad[i].id))
				EV_Close(&evpad[i], NULL);
	EV_MapAxes(p, absbits, keybits);
	Con_Printf("Controller found: %s\n", p->name);
	if (p->id.vendor == VENDOR_VALVE && p->id.product == PRODUCT_STEAMVIRTUAL && EVDEV_SteamLayouts() &&
		currentrendererstate.renderer && strstr(currentrendererstate.renderer->description, "Wayland"))
		Con_Printf("Steam cannot see this window and keeps its desktop layout: vid_restart, or start the game with the controller on\n");
	Con_DPrintf("%s: %04x/%04x\n", path, p->id.vendor, p->id.product);
}

static void EV_Scan(void)
{
	struct dirent *e;
	DIR *d = opendir(EVDIR);
	ev_rescan = false;
	if (!d)
		return;
	while ((e = readdir(d)))
		EV_TryOpen(e->d_name);
	closedir(d);
}
static void EV_Start(void)
{
	ev_started = true;
	//watch first, so nothing plugged in during the scan is missed
	ev_notify = inotify_init1(IN_NONBLOCK|IN_CLOEXEC);
	if (ev_notify >= 0)
		inotify_add_watch(ev_notify, EVDIR, IN_CREATE|IN_ATTRIB|IN_MOVED_TO|IN_DELETE);
	EV_Scan();
}
static void EV_Stop(void)
{
	int i;
	if (!ev_started)
		return;
	for (i = 0; i < countof(evpad); i++)
		EV_Close(&evpad[i], NULL);
	if (ev_notify >= 0)
		close(ev_notify);
	ev_notify = -1;
	ev_started = false;
}

static void EV_Hotplug(void)
{
	char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
	int len, ofs, i;
	while (ev_notify >= 0 && (len = read(ev_notify, buf, sizeof(buf))) > 0)
	{
		for (ofs = 0; ofs < len; )
		{
			struct inotify_event *ev = (struct inotify_event *)(buf+ofs);
			ofs += sizeof(*ev) + ev->len;
			if (!ev->len)
				continue;
			if (!(ev->mask & IN_DELETE))
				EV_TryOpen(ev->name);
			else for (i = 0; i < countof(evpad); i++)
				if (evpad[i].fd >= 0 && !strcmp(evpad[i].node, ev->name))
					EV_Close(&evpad[i], "unplugged");
		}
	}
}

static void EV_Read(struct evpad_s *p)
{
	struct input_event ev[64];
	int len, i, k;
	for (;;)
	{
		len = read(p->fd, ev, sizeof(ev));
		if (len < 0 && errno == EINTR)
			continue;
		if (len < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;
		if (len < (int)sizeof(ev[0]))
		{
			EV_Close(p, "unplugged");
			return;
		}
		for (i = 0; i < len/(int)sizeof(ev[0]); i++)
		{
			if (ev[i].type == EV_SYN)
			{
				if (ev[i].code == SYN_DROPPED)
					p->dropped = true;
				else if (ev[i].code == SYN_REPORT && p->dropped)
				{
					p->dropped = false;
					EV_Resync(p);
				}
			}
			else if (p->dropped)
				;
			else if (ev[i].type == EV_KEY && ev[i].value != 2 && (k = EV_ButtonKey(p, ev[i].code)))
				EV_SendKey(p, k, ev[i].value);
			else if (ev[i].type == EV_ABS && ev[i].code < ABS_CNT)
				EV_Abs(p, ev[i].code, ev[i].value);
		}
	}
}

//called each frame, before the queued input is run
void EVDEV_Commands(void)
{
	static qboolean wasactive;
	struct evpad_s *p;
	int i, a;
	if (!in_gamepad.ival)
	{
		EV_Stop();
		return;
	}
	if (!ev_started)
		EV_Start();
	EV_Hotplug();
	if (ev_rescan)
		EV_Scan();
	for (i = 0; i < countof(evpad); i++)
	{
		p = &evpad[i];
		if (p->fd < 0)
			continue;
		if (!vid.activeapp && wasactive)
			EV_ReleaseAll(p);
		EV_Read(p);
		if (p->rumbleend && Sys_DoubleTime() >= p->rumbleend)
			EV_Rumble(p, 0, 0, 0, false);	//the driver should have stopped it by now
		if (p->ff && p->ff->error)
		{
			Con_DPrintf("No rumble on %s: %s\n", p->name, strerror(p->ff->error));
			p->ff->error = 0;
		}
		if (p->fd < 0 || p->devid == DEVID_UNSET || !vid.activeapp)
			continue;
		for (a = 0; a < countof(p->axis); a++)
		{	//a held stick is said again each frame, as in_win.c does: a menu, or focus going, clears what was said before
			if (!p->axis[a] && !p->sent[a])
				continue;
			IN_JoystickAxisEvent(p->devid, a, p->axis[a]);
			p->sent[a] = p->axis[a];
		}
	}
	wasactive = vid.activeapp;
}
//replaces what the pad was doing; low is the heavy motor
void EVDEV_Rumble(int id, quint16_t low, quint16_t high, quint32_t duration)
{
	int i;
	if (!vid.activeapp || !duration)
		low = high = 0;
	for (i = 0; i < countof(evpad); i++)
		if (evpad[i].fd >= 0 && evpad[i].devid == id && evpad[i].devid != DEVID_UNSET)
			EV_Rumble(&evpad[i], low, high, min(duration, 0x7fff), false);
}
void EVDEV_Init(void)
{
	int i;
	for (i = 0; i < countof(evpad); i++)
		evpad[i].fd = -1;
	Cvar_Register(&in_gamepad, "input controls");
	Cvar_Register(&in_steamdesktop, "input controls");
	if (EV_DeckDesktop() && !EVDEV_SteamLayouts())
		Cvar_ForceSet(&in_steamdesktop, "1");
	Cvar_Register(&vid_keyboardroom, "input controls");
}
void EVDEV_Shutdown(void)
{
	EV_Stop();
}
void EVDEV_EnumerateDevices(void *ctx, void(*callback)(void *ctx, const char *type, const char *devicename, unsigned int *qdevid))
{	//the names in_win.c's list uses: the journal's readers know "joy"
	int i;
	for (i = 0; i < countof(evpad); i++)
		if (evpad[i].fd >= 0)
			callback(ctx, "joy", evpad[i].name, &evpad[i].devid);
}
enum controllertype_e EVDEV_GetControllerType(int id)
{
	int i;
	for (i = 0; i < countof(evpad); i++)
	{
		if (evpad[i].fd < 0 || evpad[i].devid != id || evpad[i].devid == DEVID_UNSET)
			continue;
		if (evpad[i].id.vendor == VENDOR_SONY)
			return CONTROLLER_PLAYSTATION;
		if (evpad[i].id.vendor == VENDOR_NINTENDO)
			return CONTROLLER_NINTENDO;
		return CONTROLLER_XBOX;
	}
	return CONTROLLER_NONE;
}
#endif
