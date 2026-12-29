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

//well, linux or cygwin (windows with posix emulation layer), anyway...

#ifndef _GNU_SOURCE
# define _GNU_SOURCE
#endif
#include <unistd.h>
#include <signal.h>
#include <stdlib.h>
#include <limits.h>
#include <time.h>
#include <sys/time.h>
#include <sys/types.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <dlfcn.h>
#include <dirent.h>
#include <sys/stat.h>
#include <string.h>
#include <ctype.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <errno.h>
#ifndef NO_X11
# if !defined(__MACOSX__) && !defined(__DJGPP__) && !defined(NO_X11)
#  include <X11/Xlib.h>
# else
#  define NO_X11
# endif
#endif

#ifdef __CYGWIN__
#define USE_LIBTOOL
#endif
#ifdef USE_LIBTOOL
#include <ltdl.h>
#endif

#include "quakedef.h"
#include "netinc.h"
#ifdef PLUGINS
#define FTEENGINE
#include "../plugins/plugin.h"
#endif
#include "fs.h"

#undef malloc

static int noconinput = 0;
static int nostdout = 0;

static FILE *dedcon; //replaces our stdin/out when set.
static int dedconproc = -1;

extern int isPlugin;
int sys_parentleft;
int sys_parenttop;
int sys_parentwidth;
int sys_parentheight;
long	sys_parentwindow;
qboolean sys_gracefulexit;

qboolean X11_GetDesktopParameters(int *width, int *height, int *bpp, int *refreshrate);
static void Sys_InitClock(void);

qboolean Sys_InitTerminal (void)	//we either have one or we don't.
{
	if (isatty(STDIN_FILENO))
		return true;	//already attached to a terminal in some form. don't need another.

	if (dedcon)	//already got one open... shouldn't really happen. future paranoia.
		return true;
	else
	{
		int pty = posix_openpt(O_RDWR|O_NOCTTY);
		if (pty >= 0)
		{
			int fd;
			char *slavename, window[64], buf[64];
			grantpt(pty);
			unlockpt(pty);
			slavename = ptsname(pty);
			dedcon = fopen(slavename, "r+e");
			if (dedcon)
			{
				snprintf(buf, sizeof buf, "-S%s/%d", strrchr(slavename,'/')+1, pty);
				dedconproc = fork();
				if(!dedconproc)
				{	//oh hey, we're the child.
					execlp("xterm", "xterm", buf, (char *)0);
					_exit(1);
				}
				close(pty);	//can close it now, we'll keep track of it with our slave fd
				if (dedconproc >= 0)
				{	//if the xterm fails, does this EPIPE properly?
					fgets(window, sizeof window, dedcon);
					//printf("window: %s\n", window);

					//switch input to non-blocking, so we can actually still do stuff...
					fd = fileno(dedcon);
					fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);

					#ifdef HAVE_EPOLL
					{
						extern int epoll_fd;
						if (epoll_fd >= 0)
						{
							struct epoll_event event = {EPOLLIN, {NULL}};
							epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &event);
						}
					}
					#else
						//FIXME: NET_Sleep needs to wake up on dedcon input
					#endif
					return true;
				}
				//else fork failed.
				fclose(dedcon);
				dedcon = NULL;
			}
			close(pty);
		}
	}
	return false;	//nope, soz
}
void Sys_CloseTerminal (void)
{
	if (dedcon)
	{
#ifdef HAVE_EPOLL
		extern int epoll_fd;
		if (epoll_fd >= 0)
			epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fileno(dedcon), NULL);	//don't get confused if the FD# is later reopened as something else...
#endif
		fclose(dedcon);
		dedcon = NULL;
	}
	dedconproc = -1;
}

void Sys_RecentServer(char *command, char *target, char *title, char *desc)
{
}

#ifndef CLIENTONLY
qboolean isDedicated;
#endif
// =======================================================================
// General routines
// =======================================================================

#if 1
static int ansiremap[8] = {0, 4, 2, 6, 1, 5, 3, 7};
static void ApplyColour(FILE *out, unsigned int chrflags)
{
	static int oldflags = CON_WHITEMASK;
	int bg, fg;

	if (oldflags == chrflags)
		return;
	oldflags = chrflags;

	fprintf(out, "\e[0;"); // reset

	if (chrflags & CON_BLINKTEXT)
		fprintf(out, "5;"); // set blink

	bg = (chrflags & CON_BGMASK) >> CON_BGSHIFT;
	fg = (chrflags & CON_FGMASK) >> CON_FGSHIFT;

	// don't handle intensive bit for background
	// as terminals differ too much in displaying \e[1;7;3?m
	bg &= 0x7;

	if (chrflags & CON_NONCLEARBG)
	{
		if (fg & 0x8) // intensive bit set for foreground
		{
			fprintf(out, "1;"); // set bold/intensity ansi flag
			fg &= 0x7; // strip intensive bit
		}

		// set foreground and background colors
		fprintf(out, "3%i;4%im", ansiremap[fg], ansiremap[bg]);
	}
	else
	{
		switch(fg)
		{
		//to get around wierd defaults (like a white background) we have these special hacks for colours 0 and 7
		case COLOR_BLACK:
			fprintf(out, "7m"); // set inverse
			break;
		case COLOR_GREY:
			fprintf(out, "1;30m"); // treat as dark grey
			break;
		case COLOR_WHITE:
			fprintf(out, "m"); // set nothing else
			break;
		default:
			if (fg & 0x8) // intensive bit set for foreground
			{
				fprintf(out, "1;"); // set bold/intensity ansi flag
				fg &= 0x7; // strip intensive bit
			}

			fprintf(out, "3%im", ansiremap[fg]); // set foreground
			break;
		}
	}
}

#include <wchar.h>
void Sys_Printf (char *fmt, ...)
{
	va_list		argptr;
	char		text[2048];
	conchar_t	ctext[2048];
	conchar_t       *c, *e;
	wchar_t		w;
	unsigned int codeflags, codepoint;
	FILE *out = stdout;

#ifdef SUBSERVERS
	if (SSV_IsSubServer())
	{
		va_start (argptr,fmt);
		vsnprintf (text,sizeof(text)-1, fmt,argptr);
		va_end (argptr);
		if (SSV_PrintToMaster(text))
			return;
	}
#endif

	if (dedcon)
		out = dedcon;
	else if (nostdout)
	{
#ifdef _DEBUG
		out = stderr;
#else
		return;
#endif
	}

	va_start (argptr,fmt);
	vsnprintf (text,sizeof(text)-1, fmt,argptr);
	va_end (argptr);

	if (strlen(text) > sizeof(text))
		Sys_Error("memory overwrite in Sys_Printf");

	e = COM_ParseFunString(CON_WHITEMASK, text, ctext, sizeof(ctext), false);

	for (c = ctext; c < e; )
	{
		c = Font_Decode(c, &codeflags, &codepoint);
		if (codeflags & CON_HIDDEN)
			continue;

		if ((codeflags&CON_RICHFORECOLOUR) || (codepoint == '\n' && (codeflags&CON_NONCLEARBG)))
			codeflags = CON_WHITEMASK;	//make sure we don't get annoying backgrounds on other lines.
		ApplyColour(out, codeflags);
		w = codepoint;
		if (w >= 0xe000 && w < 0xe100)
		{
			/*not all quake chars are ascii compatible, so map those control chars to safe ones so we don't mess up anyone's xterm*/
			if ((w & 0x7f) >= 0x20)
				putc(w&0x7f, out);
			else if (w & 0x80)
			{
				static char tab[32] = "---#@.@@@@ # >.." "[]0123456789.---";
				putc(tab[w&31], out);
			}
			else
			{
				static char tab[32] = ".####.#### # >.." "[]0123456789.---";
				putc(tab[w&31], out);
			}
		}
		else if (w < ' ' && w != '\t' && w != '\r' && w != '\n')
			putc('?', out);	//don't let anyone print escape codes or other things that could crash an xterm.
		else
		{
			/*putwc doesn't like me. force it in utf8*/
			if (w >= 0x80)
			{
				if (w > 0x800)
				{
					putc(0xe0 | ((w>>12)&0x0f), out);
					putc(0x80 | ((w>>6)&0x3f), out);
				}
				else
					putc(0xc0 | ((w>>6)&0x1f), out);
				putc(0x80 | (w&0x3f), out);
			}
			else
				putc(w, out);
		}
	}

	ApplyColour(out, CON_WHITEMASK);
	fflush(out);
}
#else
void Sys_Printf (char *fmt, ...)
{
	va_list		argptr;
	char		text[2048];
	unsigned char		*p;

	va_start (argptr,fmt);
	vsnprintf (text,sizeof(text)-1, fmt,argptr);
	va_end (argptr);

	if (strlen(text) > sizeof(text))
		Sys_Error("memory overwrite in Sys_Printf");

	if (nostdout)
		return;

	for (p = (unsigned char *)text; *p; p++)
		if ((*p > 128 || *p < 32) && *p != 10 && *p != 13 && *p != 9)
			printf("[%02x]", *p);
		else
			putc(*p, stdout);
}
#endif

void Sys_Quit (void)
{
#ifndef SERVERONLY
	extern void R_VulkanTrialOver(qboolean frame);
	R_VulkanTrialOver(false);	//FTESurf Patch 2850
#endif
	Host_Shutdown();
#ifndef __DJGPP__
	if (!noconinput)
		fcntl (0, F_SETFL, fcntl (0, F_GETFL, 0) & ~FNDELAY);
#endif

#ifdef USE_LIBTOOL
	lt_dlexit();
#endif
	exit(0);
}

char *Sys_URIScheme_NeedsRegistering(void)
{
	qboolean found;
	qofs_t insize;
	char *in;
	char confbase[MAX_OSPATH];

	char scheme[64];
	const char *schemes = fs_manifest->schemes;

	schemes=COM_ParseOut(schemes, scheme, sizeof(scheme));
	if (!schemes)
		return NULL;

	{	//user
		const char *config = getenv("XDG_CONFIG_HOME");
		const char *home = getenv("HOME");
		if (config && *config)
			Q_strncpyz(confbase, config, sizeof(confbase));
		else
		{
			if (home && *home)
				Q_snprintfz(confbase, sizeof(confbase), "%s/.config", home);
			else
				return NULL;	//can't register anyway, just pretend its registered.
		}
	}

	//check if the scheme is registered or not.
	in = FS_MallocFile(va("%s/mimeapps.list", confbase), FS_SYSTEM, &insize);
	if (in)
	{
		do
		{
			qboolean inadded = false;
			char *l = in;
			const char *schemeline = va("x-scheme-handler/%s=fte-%s.desktop;", scheme, fs_manifest->installation);
			size_t schemelinelen = strlen(schemeline);
			found = false;
			while(*l)
			{
				char *le;
				while(*l == ' ' || *l == '\n')
					l++;
				le = strchr(l, '\n');
				if (le)
					le = le+1;
				else
					le = l + strlen(l);
				if (!strncmp(l, "[Added Associations]", 20))
					inadded = true;
				else if (!strncmp(l, "[", 1))
					inadded = false;
				else if (inadded && !strncmp(l, schemeline, schemelinelen))
				{
					found = true;
					break;
				}
				l = le;
			}
		} while(found && (schemes=COM_ParseOut(schemes, scheme, sizeof(scheme))));
		Z_Free(in);
	}
	else
		found = false;

	if (found)
		return NULL;
	return Z_StrDup(scheme);
}
static void Sys_Register_File_Associations_f(void)
{
	const char *s;
	char xdgbase[MAX_OSPATH];
	char confbase[MAX_OSPATH];

	char scheme[MAX_OSPATH];
	const char *schemes = fs_manifest->schemes;

	if (Cmd_IsInsecure())
		return;
	if (1)
	{	//user
		const char *data = getenv("XDG_DATA_HOME");
		const char *config = getenv("XDG_CONFIG_HOME");
		const char *home = getenv("HOME");
		if (data && *data)
			Q_strncpyz(xdgbase, data, sizeof(xdgbase));
		else
		{
			if (home && *home)
				Q_snprintfz(xdgbase, sizeof(xdgbase), "%s/.local/share", home);
			else
			{
				Con_Printf("homedir not known\n");
				return;
			}
		}

		if (config && *config)
			Q_strncpyz(confbase, config, sizeof(confbase));
		else
		{
			if (home && *home)
				Q_snprintfz(confbase, sizeof(confbase), "%s/.config", home);
			else
			{
				Con_Printf("homedir not known\n");
				return;
			}
		}
	}
	else
	{	//system... gotta be root...
		const char *data = getenv("XDG_DATA_DIRS");
		const char *config = getenv("XDG_CONFIG_DIRS");
		while (data && *data == ':')
			data++;
		if (data && *data)
		{
			char *c;
			Q_strncpyz(xdgbase, data, sizeof(xdgbase));
			c = strchr(xdgbase, ':');
			if (*c)
				*c = 0;
		}
		else
			Q_strncpyz(xdgbase, "/usr/local/share/", sizeof(xdgbase));
		while (config && *config == ':')
			config++;
		if (config && *config)
		{
			char *c;
			Q_strncpyz(confbase, config, sizeof(confbase));
			c = strchr(confbase, ':');
			if (*c)
				*c = 0;
		}
		else
			Q_strncpyz(confbase, "/etc/xdg/", sizeof(confbase));
	}

	//we need to create some .desktop file first, so stuff knows how to start us up.
	{
		vfsfile_t *f;
		char iconsyspath[MAX_OSPATH];
		char *exe = realpath(host_parms.argv[0], NULL);
		char *basedir = realpath(com_gamepath, NULL);
		const char *iconname = fs_manifest->installation;

		if (!exe)
		{
			int i;
			if (strchr(host_parms.argv[0], '/') && (i=readlink("/proc/self/exe", iconsyspath, sizeof(iconsyspath)-1))>0)
			{	//if they used a relative path to invoke the binary, replace it with an absolute one.
				iconsyspath[i] = 0;
				exe = strdup(iconsyspath);
			}
			else	//no absolute path. assume it was loaded from the (default) path.
				exe = strdup(host_parms.argv[0]);
		}

		if (!strcmp(iconname, "afterquake") || !strcmp(iconname, "nq"))	//hacks so that we don't need to create icons.
			iconname = "quake";

		if (FS_SystemPath("icon.png", FS_PUBBASEGAMEONLY, iconsyspath, sizeof(iconsyspath)))
			iconname = iconsyspath;

		s = va("%s/applications/fte-%s.desktop", xdgbase, fs_manifest->installation);
		FS_CreatePath(s, FS_SYSTEM);
		f = FS_OpenVFS(s, "wb", FS_SYSTEM);
		if (f)
		{
			VFS_PRINTF(f,
				"[Desktop Entry]\n"
				"Type=Application\n"
				"Encoding=UTF-8\n"
				"Name=%s\n"
				"Comment=Awesome First Person Shooter\n"	//again should be a manicfest item
				"Exec=\"%s\" %%u %s\n"
				"Path=%s\n"
				"Icon=%s\n"
				"Terminal=false\n"
				"Categories=Game;\n"
				"MimeType=" "application/x-quakeworlddemo;",
					fs_manifest->formalname?fs_manifest->formalname:fs_manifest->installation,
					exe, FS_GetManifestArgs(), basedir, iconname);

			for (s = schemes; (s=COM_ParseOut(s,scheme,sizeof(scheme)));)
				VFS_PRINTF(f, "x-scheme-handler/%s;", scheme);
			VFS_PRINTF(f, "\n");

			VFS_CLOSE(f);
		}

		free(exe);
		free(basedir);

		//FIXME: read icon.png and write it to ~/.local/share/icons/hicolor/WxH/apps/foo.png
	}

	//we need to set some default applications.
	//write out a new file and rename the new over the top of the old
	for (s = schemes; (s=COM_ParseOut(s,scheme,sizeof(scheme)));)
	{
		char *foundassoc = NULL;
		vfsfile_t *out = FS_OpenVFS(va("%s/.mimeapps.list.new", confbase), "wb", FS_SYSTEM);
		if (out)
		{
			qofs_t insize;
			char *in = FS_MallocFile(va("%s/mimeapps.list", confbase), FS_SYSTEM, &insize);
			if (in)
			{
				qboolean inadded = false;
				char *l = in;
				const char *schemeline = va("x-scheme-handler/%s=", scheme);
				size_t schemelinelen = strlen(schemeline);
				while(*l)
				{
					char *le;
					while(*l == ' ' || *l == '\n')
						l++;
					le = strchr(l, '\n');
					if (le)
						le = le+1;
					else
						le = l + strlen(l);
					if (!strncmp(l, "[Added Associations]", 20))
					{
						inadded = true;
						if (!foundassoc)
							foundassoc = le;
					}
					else if (!strncmp(l, "[", 1))
						inadded = false;
					else if (inadded && !strncmp(l, schemeline, schemelinelen))
					{
						foundassoc = l;
						insize -= le-l;
						memmove(l, le, strlen(le));	//remove the line
					}
					l = le;
				}
				if (foundassoc)
				{	//if we found it, or somewhere to insert it, then insert it.
					VFS_WRITE(out, in, foundassoc-in);
					VFS_PRINTF(out, "x-scheme-handler/%s=fte-%s.desktop;\n", scheme, fs_manifest->installation);
					VFS_WRITE(out, foundassoc, insize - (foundassoc-in));
				}
				else
					VFS_WRITE(out, in, insize);	//not found, just write everything as-is
				Z_Free(in);
			}
			if (!foundassoc)
			{	//if file not found, or no appropriate section, just concat it on the end.
				VFS_PRINTF(out, "[Added Associations]\n");
				VFS_PRINTF(out, "x-scheme-handler/%s=fte-%s.desktop;\n", scheme, fs_manifest->installation);
			}
			VFS_FLUSH(out);
			VFS_CLOSE(out);
			FS_Rename2(va("%s/.mimeapps.list.new", confbase), va("%s/mimeapps.list", confbase), FS_SYSTEM, FS_SYSTEM);
		}
	}
}

extern float CL_MaxFPSFloor(float fps);
/*FTESurf Patch 1607: sys_framepacing on Linux -- sys_win.c's Patch 1413 modes (the same names and logic, so cl_main.c
  and gl_screen.c call them unchanged); the wait is nanosleep to just short of the target, then a spin. Without
  it a capped game paced frame STARTS and the render time's variance reached every present: surf_andromeda at
  cl_maxfps 300, p50 3.33 ms, max 5.7 ms, while its views cost 1.1-1.7 ms.*/
#include <time.h>
static void Sys_FramePacing_Changed(cvar_t *var, char *oldval);
static cvar_t sys_framepacing = CVARFCD("sys_framepacing", "5", CVAR_NOTFROMSERVER, Sys_FramePacing_Changed, "Smoother frame timing when you cap your FPS. 0 off, 1-3 more precise timing, 4-5 also hold frames for an even rhythm (5 keeps latency low; on Vulkan 4 acts as 3).");
static cvar_t sys_framepacing_quantile = CVARFD("sys_framepacing_quantile", "100", CVAR_NOTFROMSERVER, "Mode 5 pacing: how cautiously to start each frame, as a percent of recent frame times. 100 is safest; lower means less delay but more late frames.");
static cvar_t sys_framepacing_drain = CVARFD("sys_framepacing_drain", "2", CVAR_NOTFROMSERVER,
	"How far back the GPU is drained before a paced swap (sys_framepacing 4/5). 0 none, 1 this frame, 2 the previous frame (default), 3 two frames back.");
//FTESurf Patch 2234: uncapped (cl_maxfps 0) nothing bounded the GPU queue, so frames piled up 30-90 ms deep (Patch 2218's
//surf_fairy stall): input lag, and the desktop compositor waited behind them ("the whole system lags", Lex)
static cvar_t sys_framepacing_uncapped = CVARFD("sys_framepacing_uncapped", "1", CVAR_NOTFROMSERVER, "With no FPS cap, stop frames piling up behind the graphics card. 1 on (less input lag), 0 off.");
#define PACE_RING 128
static double g_present_ring[PACE_RING], g_last_present_t, g_prev_present_t;
static int g_present_head, g_present_count;
static double g_anchor_base, g_anchor_tpf;
static double g_present_base, g_present_interval;
static double g_wait_err_us[PACE_RING];
static int g_wait_head, g_wait_count;

void Sys_FramePacedWait(double seconds)
{
	double start = Sys_DoubleTime(), target = start + seconds, ahead;
	if (seconds <= 0)
		return;
	if (sys_framepacing.ival <= 0)
	{
		Sys_Sleep(seconds);
		return;
	}
	ahead = seconds - 0.0003;	//wake 0.3 ms early (hrtimer slack and the scheduler), spin the rest
	if (ahead > 0)
	{
		struct timespec ts;
		ts.tv_sec = (time_t)ahead;
		ts.tv_nsec = (long)((ahead - ts.tv_sec) * 1e9);
		while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
			;
	}
	for (;;)
	{	//a pause, as YieldProcessor: sched_yield gives up the slice (~3 ms under EEVDF) when the core is shared
		double now = Sys_DoubleTime();
		if (now >= target || now < start)	//(a stepped-back clock: sys_clocktype 1/3)
			break;
#if defined(__i386__) || defined(__x86_64__)
		__builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
		__asm__ __volatile__("yield");
#endif
	}
	g_wait_err_us[g_wait_head] = (Sys_DoubleTime() - target) * 1e6;
	g_wait_head = (g_wait_head + 1) % PACE_RING;
	if (g_wait_count < PACE_RING)
		g_wait_count++;
}
qboolean Sys_FramePacingActive(void)
{
	return sys_framepacing.ival > 0;
}
qboolean Sys_FramePacingAnchor(void)
{
	return sys_framepacing.ival == 3 || (sys_framepacing.ival == 4 && qrenderer != QR_OPENGL);
}
double Sys_FramePaceAnchorDelay(double tpf, double now, double frameref)
{
	double slot, target;
	if (tpf <= 0)
		return 0;
	if (tpf != g_anchor_tpf || g_anchor_base <= 0 || (frameref - g_anchor_base) > 600.0)
	{
		g_anchor_base = frameref;
		g_anchor_tpf  = tpf;
	}
	slot   = floor((frameref - g_anchor_base) / tpf + 0.5);
	target = g_anchor_base + (slot + 1.0) * tpf;
	return (target > now) ? (target - now) : 0;
}
int Sys_FramePaceDrainDepth(void)
{
	return bound(0, sys_framepacing_drain.ival, 3);
}
qboolean Sys_FramePacePresentActive(void)
{
	return sys_framepacing.ival == 4 && qrenderer == QR_OPENGL;
}

//mode 5, as sys_win.c's block over Sys_FramePacePredictActive describes
#define PRED_RING 64
#define PRED_MARGIN (qrenderer == QR_VULKAN ? 0.0002 : 0.0005)	//seconds, all of it input lag. FTESurf Patch 3027: less on Vulkan, where another thread holds the present. Not tried on Windows: sys_win.c has 0.5 ms
#define SWAP_RING 32
#define SWAP_BLOCKS 0.001
static double g_pred_ring[PRED_RING];
static int g_pred_head, g_pred_count;
static double g_pred_start, g_pred_target, g_pred_laststart, g_pred_ontime;
static qboolean g_pred_stale;
static double g_swap_ring[SWAP_RING];
static int g_swap_head, g_swap_count;
static qboolean g_swap_blocks;
#ifdef VKQUAKE
extern qboolean VK_FramePaceable(void);	//FTESurf Patch 2853: vk_init.c
#endif
qboolean Sys_FramePacePredictActive(void)
{
	extern cvar_t vid_vsync;
#ifdef VKQUAKE
	if (qrenderer == QR_VULKAN)	//FTESurf Patch 2853
		return sys_framepacing.ival == 5 && !vid_vsync.value && !g_swap_blocks && VK_FramePaceable();
#endif
	return sys_framepacing.ival == 5 && qrenderer == QR_OPENGL && !vid_vsync.value && !g_swap_blocks;
}
qboolean Sys_FramePaceDrainActive(void)
{
	extern qboolean cl_frameuncapped;
	if (qrenderer == QR_VULKAN && !cl_frameuncapped && g_pred_laststart > 0 && Sys_FramePacePredictActive())
		return true;	//FTESurf Patch 2853: its wait comes after the present is planned, so no start is pending
	return Sys_FramePacePresentActive() || (sys_framepacing.ival == 5 && qrenderer == QR_OPENGL && g_pred_start > 0) ||
		(sys_framepacing_uncapped.ival && cl_frameuncapped && (qrenderer == QR_OPENGL || qrenderer == QR_VULKAN));	//FTESurf Patch 2234; Vulkan: Patch 2656
}
//FTESurf Patch 2197: r_pipelinehud's pacing column (sys_linux.c and sys_win.c alike)
const char *Sys_FramePacing_Describe(void)
{
	static char out[96];
	const char *state = "";
	if (sys_framepacing.ival == 5)
		state = g_swap_blocks ? " (aside: the swap waits)" : Sys_FramePacePredictActive() ? " (planning starts)" : " (idle)";
	if (Sys_FramePaceDrainActive() && Sys_FramePaceDrainDepth() > 0)	//drain 1 waits for this frame, 2 the one before, ...
		Q_snprintfz(out, sizeof(out), "%i%s, gpu queue <= %i", sys_framepacing.ival, state, Sys_FramePaceDrainDepth() - 1);
	else if (g_swap_blocks)
		Q_snprintfz(out, sizeof(out), "%i%s", sys_framepacing.ival, state);	//the swap itself waits for the GPU: no queue to bound
	else
		Q_snprintfz(out, sizeof(out), "%i%s, gpu queue not bounded", sys_framepacing.ival, state);
	return out;
}
static int QDECL Sys_FramePace_CmpD(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return (x > y) - (x < y);
}
static double Sys_FramePace_Quantile(const double *ring, int count, double q)
{
	double s[PACE_RING];
	int k;
	if (count <= 0)
		return 0;
	count = min(count, PACE_RING);
	memcpy(s, ring, sizeof(*s) * count);
	qsort(s, count, sizeof(*s), Sys_FramePace_CmpD);
	k = (int)(count * q);
	return s[bound(0, k, count - 1)];
}
static double Sys_FramePacePredicted(void)
{
	return Sys_FramePace_Quantile(g_pred_ring, g_pred_count, bound(0, sys_framepacing_quantile.value, 100) / 100.0);
}
double Sys_FramePacePredictDelay(double fps)
{
	double now = Sys_DoubleTime(), interval, target, start;
	if (fps <= 0)
	{
		g_pred_start = 0;
		return 0;
	}
	interval = 1.0 / fps;
	if (interval != g_present_interval || g_present_base <= 0 || (now - g_present_base) > 600.0)
	{
		g_present_base     = now;
		g_present_interval = interval;
		g_pred_ontime      = 0;
	}
	if (g_pred_start > 0)
	{
		g_pred_start  = 0;
		g_pred_stale  = true;
		g_pred_ontime = 0;
	}
	if (g_pred_stale || g_last_present_t <= g_present_base || now - g_last_present_t > 0.25)
	{
		if (g_pred_laststart > 0 && now >= g_pred_laststart && now - g_pred_laststart < interval)
			return interval - (now - g_pred_laststart);
		target = g_present_base + (floor((now - g_present_base) / interval) + 1.0) * interval;
	}
	else
	{
		if (g_pred_ontime > 0)
			target = g_pred_ontime + interval;
		else
			target = g_present_base + (floor((g_last_present_t - g_present_base) / interval + 0.05) + 1.0) * interval;
		start = target - Sys_FramePacePredicted() - PRED_MARGIN;
		if (start > now)
			return start - now;
	}
	g_pred_start = g_pred_laststart = now;
	g_pred_target = target;
	return 0;
}
// P2368: GL owns the hold, so the late composite can finish on this deadline.
double Sys_FramePacePresentTarget(void)
{
	extern cvar_t cl_maxfps;
	extern float LateWarp_RenderFPS(float fps);
	double fps = CL_MaxFPSFloor(LateWarp_RenderFPS(cl_maxfps.value)), now, slot, target = 0;
	if (sys_framepacing.ival == 5)
	{
		g_pred_stale = false;
		g_pred_ontime = 0;
		if (g_pred_start > 0)
		{
			now = Sys_DoubleTime();
			g_pred_ring[g_pred_head] = min(now - g_pred_start, g_present_interval);
			g_pred_head = (g_pred_head + 1) % PRED_RING;
			if (g_pred_count < PRED_RING)
				g_pred_count++;
			target = g_pred_target;
			if (target >= now)
				g_pred_ontime = target;
			g_pred_start = 0;
		}
	}
	else if (sys_framepacing.ival == 4 && fps > 0)
	{
		now = Sys_DoubleTime();
		if ((1.0 / fps) != g_present_interval || g_present_base <= 0 || (now - g_present_base) > 600.0)
		{
			g_present_base     = now;
			g_present_interval = 1.0 / fps;
		}
		slot   = floor((now - g_present_base) / g_present_interval) + 1.0;
		target = g_present_base + slot * g_present_interval;
	}
	return target;
}
void Sys_FramePace_Planned(double when)	//FTESurf Patch 2853: Vulkan presents on another thread. When this frame's is due, for the next plan
{
	g_last_present_t = when;
}
void Sys_FramePace_RecordPresent(double swapstart, double now)
{
	if (g_prev_present_t > 0)
	{
		g_present_ring[g_present_head] = now - g_prev_present_t;
		g_present_head = (g_present_head + 1) % PACE_RING;
		if (g_present_count < PACE_RING)
			g_present_count++;
	}
	g_prev_present_t = now;
	if (qrenderer != QR_VULKAN)
		g_last_present_t = now;
	if (swapstart > 0 && now >= swapstart)
	{	//how long the swap itself blocked; mode 5 stands aside while it does
		g_swap_ring[g_swap_head] = now - swapstart;
		g_swap_head = (g_swap_head + 1) % SWAP_RING;
		if (g_swap_count < SWAP_RING)
			g_swap_count++;
		if (sys_framepacing.ival == 5)
			g_swap_blocks = g_swap_count >= SWAP_RING / 2 && Sys_FramePace_Quantile(g_swap_ring, g_swap_count, 0.5) > SWAP_BLOCKS;
	}
}
//as sys_win.c's: a mode switch starts every ring and plan again
static void Sys_FramePacing_Changed(cvar_t *var, char *oldval)
{
	g_wait_head = g_wait_count = 0;
	g_present_head = g_present_count = 0;
	g_last_present_t = g_prev_present_t = 0;
	g_anchor_base = g_anchor_tpf = 0;
	g_pred_count = g_pred_head = 0;
	g_pred_start = g_pred_target = g_pred_laststart = g_pred_ontime = 0;
	g_pred_stale = g_swap_blocks = false;
	g_swap_count = g_swap_head = 0;
}
static void Sys_FramePacing_Stats_f(void)
{
	int i, n = g_present_count;
	double sum = 0, sq = 0, avg;
	Con_Printf("sys_framepacing %i (Linux, Patch 1607)%s\n", sys_framepacing.ival,
		sys_framepacing.ival != 5 ? "" : Sys_FramePacePredictActive() ? " -- mode 5 pacing" : " -- mode 5 stands aside (vid_vsync, a waiting swap, or on Vulkan r_latewarp, or vk_reflex while the cap is not met)");
	if (sys_framepacing.ival == 5)
		Con_Printf("  render time %.3f ms predicted (last %i), frames start %.3f ms before their slot\n",
			Sys_FramePacePredicted() * 1000, g_pred_count, (Sys_FramePacePredicted() + PRED_MARGIN) * 1000);
	if (g_swap_count)
		Con_Printf("  swap blocked: p50 %.3f  p90 %.3f  max %.3f ms (last %i)\n", Sys_FramePace_Quantile(g_swap_ring, g_swap_count, 0.5) * 1000,
			Sys_FramePace_Quantile(g_swap_ring, g_swap_count, 0.9) * 1000, Sys_FramePace_Quantile(g_swap_ring, g_swap_count, 1.0) * 1000, g_swap_count);
	if (g_wait_count)
		Con_Printf("  wait error: p50 %.1f  max %.1f us (last %i)\n", Sys_FramePace_Quantile(g_wait_err_us, g_wait_count, 0.5),
			Sys_FramePace_Quantile(g_wait_err_us, g_wait_count, 1.0), g_wait_count);
	if (n)
	{
		for (i = 0; i < n; i++)
			sum += g_present_ring[i];
		avg = sum / n;
		for (i = 0; i < n; i++)
			sq += (g_present_ring[i] - avg) * (g_present_ring[i] - avg);
		Con_Printf("  present interval: avg %.3f ms, stddev %.3f ms, p99 %.3f ms (last %i)\n", avg * 1000, sqrt(sq / n) * 1000,
			Sys_FramePace_Quantile(g_present_ring, n, 0.99) * 1000, n);
	}
}

void Sys_Init(void)
{
	Sys_InitClock();
	Cvar_Register(&sys_framepacing, "System vars");	//FTESurf Patch 1607
	Cvar_Register(&sys_framepacing_quantile, "System vars");
	Cvar_Register(&sys_framepacing_drain, "System vars");
	Cvar_Register(&sys_framepacing_uncapped, "System vars");	//FTESurf Patch 2234
	Cmd_AddCommandD("sys_framepacing_stats", Sys_FramePacing_Stats_f, "Reports what sys_framepacing is doing: the mode, mode 5's predicted render time, how long the swap blocks, the wait's error and the present-to-present interval.");
	Cmd_AddCommandD("sys_register_file_associations", Sys_Register_File_Associations_f, "Register FTE as the default handler for various file+protocol types, using FreeDesktop standards.\n");
}
void Sys_Shutdown(void)
{
	Z_Free((char*)(host_parms.binarydir));
	host_parms.binarydir = NULL;
}

void Sys_Error (const char *error, ...)
{
	va_list argptr;
	char string[1024];

#ifndef __DJGPP__
// change stdin back to blocking, so the shell doesn't bug out.
	if (!noconinput)
		fcntl (0, F_SETFL, fcntl (0, F_GETFL, 0) & ~FNDELAY);
#endif

	va_start (argptr,error);
	vsnprintf (string,sizeof(string)-1, error,argptr);
	va_end (argptr);

	Log_Fatal(string);	//FTESurf Patch 1417
	COM_WorkerAbort(string);

	fprintf(stderr, "Error: %s\n", string);

	Host_Shutdown ();

#ifdef USE_LIBTOOL
	lt_dlexit();
#endif

	fflush(stdout);
	fflush(stderr);

	if (!isatty(STDERR_FILENO) && (getenv("DISPLAY") || getenv("WAYLAND_DISPLAY")) && !getenv("WOS_NOERRORDIALOG"))	//FTESurf Patch 1629: no modal hang without a display or in a rig
	{	//if we're a graphical x11 program then its quite likely that we have no stdout with the user never knowing why the game just disappeared
		//the crash could have come from malloc failures, this means we can't really depend upon xlib
		//but we can start some other program to display the message.
		//FTESurf Patch 1629: xmessage needs X core fonts, which Wayland desktops lack ("Unable to load any usable ISO8859
		//font"), so the window just vanished. Each exec returns only when that program is not there.
		execlp("zenity", "zenity", "--error", "--no-wrap", "--no-markup", "--text", string, (char*)NULL);
		execlp("kdialog", "kdialog", "--error", string, (char*)NULL);
		execl("/usr/bin/xmessage", "xmessage", string, NULL);
	}
	exit (1);
}

void Sys_Warn (char *warning, ...)
{
	va_list argptr;
	char string[1024];

	va_start (argptr,warning);
	vsnprintf (string,sizeof(string)-1, warning,argptr);
	va_end (argptr);

	fprintf(stderr, "Warning: %s", string);
}

void Sys_mkdir (const char *path)
{
	mkdir (path, 0760);
}
qboolean Sys_rmdir (const char *path)
{
	if (rmdir (path) == 0)
		return true;
	if (errno == ENOENT)
		return true;
	return false;
}
qboolean Sys_remove (const char *path)
{
	//remove is part of c89.
	if (remove(path) == -1)
		return false;
	return true;
}
qboolean Sys_Rename (const char *oldfname, const char *newfname)
{
	return !rename(oldfname, newfname);
}
#if _POSIX_C_SOURCE >= 200112L
	#include <sys/statvfs.h>
#endif
qboolean Sys_GetFreeDiskSpace(const char *path, quint64_t *freespace)
{
#if _POSIX_C_SOURCE >= 200112L
	//posix 2001
	struct statvfs inf;
	if(0==statvfs(path, &inf))
	{
		*freespace = inf.f_bsize*(quint64_t)inf.f_bavail;	//grab the quota-free value rather than the actual free space
		return true;
	}
#endif
	return false;
}

int Sys_DebugLog(char *file, char *fmt, ...)
{
	va_list argptr;
	static char data[1024];
	int fd;
	size_t result;

	va_start(argptr, fmt);
	vsnprintf (data,sizeof(data)-1, fmt, argptr);
	va_end(argptr);

	if (strlen(data) > sizeof(data))
		Sys_Error("Sys_DebugLog's buffer was stomped\n");

//	fd = open(file, O_WRONLY | O_BINARY | O_CREAT | O_APPEND, 0666);
	fd = open(file, O_WRONLY | O_CREAT | O_APPEND, 0666);
	if (fd)
	{
		result = write(fd, data, strlen(data)); // do something with result

		if (result != strlen(data))
			Con_SafePrintf("Sys_DebugLog() write: Filename: %s, expected %lu, result was %lu (%s)\n",file,(unsigned long)strlen(data),(unsigned long)result,strerror(errno));

		close(fd);
		return 0;
	}
	return 1;
}

static int Sys_EnumerateFiles2 (const char *truepath, int apathofs, const char *match, int (*func)(const char *, qofs_t, time_t modtime, void *, searchpathfuncs_t *), void *parm, searchpathfuncs_t *spath)
{
	DIR *dir;
	char file[MAX_OSPATH];
	const char *s;
	struct dirent *ent;
	struct stat st;
	const char *wild;
	const char *apath = truepath+apathofs;

	//if there's a * in a system path, then we need to scan its parent directory to figure out what the * expands to.
	//we can just recurse quicklyish to try to handle it.
	wild = strchr(apath, '*');
	if (!wild)
		wild = strchr(apath, '?');
	if (wild)
	{
		char subdir[MAX_OSPATH];
		for (s = wild+1; *s && *s != '/'; s++)
			;
		while (wild > truepath)
		{
			if (*(wild-1) == '/')
				break;
			wild--;
		}
		memcpy(file, truepath, wild-truepath);
		file[wild-truepath] = 0;

		dir = opendir(file);
		memcpy(subdir, wild, s-wild);
		subdir[s-wild] = 0;
		if (dir)
		{
			do
			{
				ent = readdir(dir);
				if (!ent)
					break;
				if (*ent->d_name != '.' && !strpbrk(ent->d_name, "*?"))	//such a name would be a pattern again
				{
#ifdef _DIRENT_HAVE_D_TYPE
					if (ent->d_type != DT_DIR && ent->d_type != DT_UNKNOWN)
						continue;
#endif
					if (wildcmp(subdir, ent->d_name))
					{
						memcpy(file, truepath, wild-truepath);
						Q_snprintfz(file+(wild-truepath), sizeof(file)-(wild-truepath), "%s%s", ent->d_name, s);
						if (!Sys_EnumerateFiles2(file, apathofs, match, func, parm, spath))
						{
							closedir(dir);
							return false;
						}
					}
				}
			} while(1);
			closedir(dir);
		}
		return true;
	}


	dir = opendir(truepath);
	if (!dir)
	{
		Con_DLPrintf((errno==ENOENT)?2:1, "Failed to open dir %s\n", truepath);
		return true;
	}
	do
	{
		ent = readdir(dir);
		if (!ent)
			break;
		if (*ent->d_name != '.')
		{
			if (wildcmp(match, ent->d_name))
			{
				Q_snprintfz(file, sizeof(file), "%s%s", truepath, ent->d_name);

				if (stat(file, &st) == 0)
				{
					Q_snprintfz(file, sizeof(file), "%s%s%s", apath, ent->d_name, S_ISDIR(st.st_mode)?"/":"");

					if (!func(file, st.st_size, st.st_mtime, parm, spath))
					{
//						Con_DPrintf("giving up on search after finding %s\n", file);
						closedir(dir);
						return false;
					}
				}
//				else
//					Con_DPrintf("Stat failed for \"%s\"\n", file);	//can happen with dead symlinks
			}
		}
	} while(1);
	closedir(dir);
	return true;
}
int Sys_EnumerateFiles (const char *gpath, const char *match, int (*func)(const char *, qofs_t, time_t modtime, void *, searchpathfuncs_t *), void *parm, searchpathfuncs_t *spath)
{
	char apath[MAX_OSPATH];
	char truepath[MAX_OSPATH];
	char *s;
	int  suboffset;

	if (!gpath)
		gpath = "";
	*apath = '\0';

	Q_strncpyz(apath, match, sizeof(apath));
	for (s = apath+strlen(apath)-1; s >= apath; s--)
	{
		if (*s == '/')
		{
			s[1] = '\0';
			match += s - apath+1;
			break;
		}
	}
	if (s < apath)	//didn't find a '/'
		*apath = '\0';

	suboffset = strlen(gpath);
	if (suboffset + 1 + strlen(apath) >= sizeof(truepath))
		return false;	//overflow...
	memcpy(truepath, gpath, suboffset);
	if (suboffset && truepath[suboffset-1] != '/')
		truepath[suboffset++] = '/';
	Q_strncpyz(truepath+suboffset, apath, sizeof(truepath)-suboffset);

	return Sys_EnumerateFiles2(truepath, suboffset, match, func, parm, spath);
}

static quint64_t timer_basetime;	//used by all clocks to bias them to starting at 0
static void Sys_ClockType_Changed(cvar_t *var, char *oldval);
static cvar_t sys_clocktype = CVARFCD("sys_clocktype", "", CVAR_NOTFROMSERVER, Sys_ClockType_Changed, "Controls which system clock to base timings from.\n0: auto\n"
	"1: gettimeofday (may be discontinuous).\n"
	"2: monotonic.");
static enum
{
	QCLOCK_AUTO = 0,

	QCLOCK_GTOD,
	QCLOCK_MONOTONIC,
	QCLOCK_REALTIME,

	QCLOCK_INVALID
} timer_clocktype;
static quint64_t Sys_GetClock(quint64_t *freq)
{
	quint64_t t;
	switch(timer_clocktype)
	{
#ifdef CLOCK_MONOTONIC
	case QCLOCK_MONOTONIC:
		{
			struct timespec ts;
			clock_gettime(CLOCK_MONOTONIC, &ts);
			*freq = 1000000000;
			t = (ts.tv_sec*(quint64_t)1000000000) + ts.tv_nsec;
		}
		break;
#endif
#ifdef CLOCK_REALTIME
	case QCLOCK_REALTIME:
		{
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			*freq = 1000000000;
			t = (ts.tv_sec*(quint64_t)1000000000) + ts.tv_nsec;

			//WARNING t can go backwards
		}
		break;
#endif
	default:	//QCLOCK_GTOD
		{
			struct timeval tp;
			gettimeofday(&tp, NULL);
			*freq = 1000000;
			t = tp.tv_sec*(quint64_t)1000000 + tp.tv_usec;

			//WARNING t can go backwards
		}
		break;
	}
	return t - timer_basetime;
}
static void Sys_ClockType_Changed(cvar_t *var, char *oldval)
{
	int newtype = var?var->ival:0;
	if (newtype >= QCLOCK_INVALID)
		newtype = QCLOCK_AUTO;
	if (newtype <= QCLOCK_AUTO)
		newtype = QCLOCK_MONOTONIC;

	if (newtype != timer_clocktype)
	{
		quint64_t oldtime, oldfreq;
		quint64_t newtime, newfreq;

		oldtime = Sys_GetClock(&oldfreq);
		timer_clocktype = newtype;
		timer_basetime = 0;
		newtime = Sys_GetClock(&newfreq);

		timer_basetime = newtime - (newfreq * (oldtime) / oldfreq);

		/*if (host_initialized)
		{
			const char *clockname = "unknown";
			switch(timer_clocktype)
			{
			case QCLOCK_GTOD:		clockname = "gettimeofday";	break;
#ifdef CLOCK_MONOTONIC
			case QCLOCK_MONOTONIC:	clockname = "monotonic";	break;
#endif
#ifdef CLOCK_REALTIME
			case QCLOCK_REALTIME:	clockname = "realtime";	break;
#endif
			case QCLOCK_AUTO:
			case QCLOCK_INVALID:	break;
			}
			Con_Printf("Clock %s, wraps after %"PRIu64" days, %"PRIu64" years\n", clockname, (((quint64_t)-1)/newfreq)/(24*60*60), (((quint64_t)-1)/newfreq)/(24*60*60*365));
		}*/
	}
}
static void Sys_InitClock(void)
{
	quint64_t freq;

	Cvar_Register(&sys_clocktype, "System vars");

	//calibrate it, and apply.
	Sys_ClockType_Changed(NULL, NULL);
	timer_basetime = 0;
	timer_basetime = Sys_GetClock(&freq);
}
double Sys_DoubleTime (void)
{
	quint64_t denum, num = Sys_GetClock(&denum);
	return num / (long double)denum;
}
unsigned int Sys_Milliseconds (void)
{
	quint64_t denum, num = Sys_GetClock(&denum);
	num *= 1000;
	return num / denum;
}



#ifdef USE_LIBTOOL
void Sys_CloseLibrary(dllhandle_t *lib)
{
	lt_dlclose((void*)lib);
}

dllhandle_t *Sys_LoadLibrary(const char *name, dllfunction_t *funcs)
{
	int i;
	dllhandle_t *lib;

	lib = NULL;
	if (!lib)
		lib = lt_dlopenext (name);
	if (!lib)
	{
		Con_DLPrintf(2, "%s: %s\n", name, lt_dlerror());
		return NULL;
	}

	if (funcs)
	{
		for (i = 0; funcs[i].name; i++)
		{
			*funcs[i].funcptr = lt_dlsym(lib, funcs[i].name);
			if (!*funcs[i].funcptr)
				break;
		}
		if (funcs[i].name)
		{
			Con_DPrintf("Unable to find symbol \"%s\" in \"%s\"\n", funcs[i].name, name);
			Sys_CloseLibrary((dllhandle_t*)lib);
			lib = NULL;
		}
	}

	return (dllhandle_t*)lib;
}

void *Sys_GetAddressForName(dllhandle_t *module, const char *exportname)
{
	if (!module)
		return NULL;
	return lt_dlsym((void*)module, exportname);
}
#else
void Sys_CloseLibrary(dllhandle_t *lib)
{
	dlclose((void*)lib);
}

dllhandle_t *Sys_LoadLibrary(const char *name, dllfunction_t *funcs)
{
	int i;
	dllhandle_t *lib;

	lib = NULL;
	if (!lib)
		lib = dlopen (name, RTLD_LOCAL|RTLD_LAZY);
	if (!lib && !strstr(name, ARCH_DL_POSTFIX))
		lib = dlopen (va("%s"ARCH_DL_POSTFIX, name), RTLD_LOCAL|RTLD_LAZY);
	if (!lib && !strstr(name, ARCH_DL_POSTFIX) && !strncmp(name, "./", 2) && host_parms.binarydir)
		lib = dlopen (va("%s%s"ARCH_DL_POSTFIX, host_parms.binarydir, name+2), RTLD_LOCAL|RTLD_LAZY);
	if (!lib)
	{
		Con_DLPrintf(2,"%s\n", dlerror());
		return NULL;
	}

	if (funcs)
	{
		for (i = 0; funcs[i].name; i++)
		{
			*funcs[i].funcptr = dlsym(lib, funcs[i].name);
			if (!*funcs[i].funcptr)
				break;
		}
		if (funcs[i].name)
		{
			Con_DPrintf("Unable to find symbol \"%s\" in \"%s\"\n", funcs[i].name, name);
			Sys_CloseLibrary((dllhandle_t*)lib);
			lib = NULL;
		}
	}

	return (dllhandle_t*)lib;
}

void *Sys_GetAddressForName(dllhandle_t *module, const char *exportname)
{
	if (!module)
		return NULL;
	return dlsym(module, exportname);
}
#endif

// =======================================================================
//friendly way to crash, including stack traces. should help reduce gdb use.
#if defined(__linux__) && defined(__GLIBC__) /*should probably be GNUC but whatever*/
#include <execinfo.h>
#ifdef __i386__
#include <ucontext.h>
#endif
#ifdef DEBUG
void DumpGLState(void);
#endif
//FTESurf Patch 2976: a crash too leaves data/crash/error.txt, which the next start turns into a report the player can
//send. crash.log stayed on the player's disk. Files by name only: a path holds the player's name.
static char sys_crashstack[48*96];
static void Sys_CrashReport(const char *signame, void **frames, size_t n)	//no frames: the first record, before the stack is walked
{
	char what[200], *o = sys_crashstack;
	const char *path, *rec, *file;
	size_t i;
	int fd;
	Dl_info di;
	Q_snprintfz(what, sizeof(what), "%s, %s thread", signame, Sys_IsMainThread() ? "main" : "another");
	Q_snprintfz(o, sizeof(sys_crashstack), n ? "== the stack\n" : "== no stack: walking it crashed too\n");
	for (i = 0; i < n && i < 40; i++)
	{
		o += strlen(o);
		if (!dladdr(frames[i], &di) || !di.dli_fname)
			Q_snprintfz(o, sys_crashstack+sizeof(sys_crashstack)-o, "%p\n", frames[i]);
		else
		{
			file = strrchr(di.dli_fname, '/');
			Q_snprintfz(o, sys_crashstack+sizeof(sys_crashstack)-o, "%.60s +%#zx\n", file ? file+1 : di.dli_fname, (size_t)((char*)frames[i] - (char*)di.dli_fbase));
		}
	}
	rec = Log_Crash(what, sys_crashstack, &path);
	fd = rec ? open(path, O_WRONLY|O_CREAT|O_TRUNC, S_IRUSR|S_IWUSR|S_IRGRP|S_IROTH) : -1;
	if (fd != -1)
	{
		if (write(fd, rec, strlen(rec)) < 0)
			fprintf(stderr, "crash: %s was not written\n", path);
		close(fd);
	}
}
static void Friendly_Crash_Handler(int sig, siginfo_t *info, void *vcontext)
{
	int fd;
	void *array[64];
	size_t size;
	int firstframe = 0;
	char signame[32];

	switch(sig)
	{
	case SIGINT:    strcpy(signame, "SIGINT");  break;
	case SIGILL:    strcpy(signame, "SIGILL");  break;
	case SIGFPE:    strcpy(signame, "SIGFPE");  break;
	case SIGBUS:    strcpy(signame, "SIGBUS");  break;
	case SIGABRT:   strcpy(signame, "SIGABRT"); break;
	case SIGSEGV:   Q_snprintfz(signame, sizeof(signame), "SIGSEGV (%p)", info->si_addr);   break;
	default:    Q_snprintfz(signame, sizeof(signame), "%i", sig);   break;
	}

	signal(SIGALRM, SIG_DFL);	//FTESurf Patch 2976: whatever this waits for (a lock the crash holds), the game is gone in 10 s
	alarm(10);
	if (sig != SIGINT && !fs_readonly)
		Sys_CrashReport(signame, NULL, 0);

	// get void*'s for all entries on the stack
	size = backtrace(array, sizeof(array)/sizeof(array[0]));

#if defined(__i386__)
	//x86 signals don't leave the stack in a clean state, so replace the signal handler with the real crash address, and hide this function
	array[1] = (void*)((ucontext_t*)vcontext)->uc_mcontext.gregs[REG_EIP];
	firstframe = 1;
#elif defined(__amd64__)
	//amd64 is sane enough, but this function and the libc signal handler are on the stack, and should be ignored.
	firstframe = 2;
#endif

	// print out all the frames to stderr
#ifdef SVNREVISION
	fprintf(stderr, "Error: signal %s (revision "STRINGIFY(SVNREVISION)")\n", signame);
#else
	fprintf(stderr, "Error: signal %s:\n", signame);
#endif
	backtrace_symbols_fd(array+firstframe, size-firstframe, 2);
	if (sig != SIGINT && !fs_readonly)
		Sys_CrashReport(signame, array+firstframe, size-firstframe);

	if (sig == SIGINT || fs_readonly)
		fd = -1;	//don't write out crash logs on ctrl+c
	else
		fd = open("crash.log", O_WRONLY|O_CREAT|O_APPEND, S_IRUSR | S_IWUSR | S_IRGRP);
	if (fd != -1)
	{
		time_t rawtime;
		struct tm * timeinfo;
		char buffer [80];

		time (&rawtime);
		timeinfo = localtime (&rawtime);
		strftime (buffer, sizeof(buffer), "Time: %Y-%m-%d %H:%M:%S\n",timeinfo);
		write(fd, buffer, strlen(buffer));

		Q_snprintfz(buffer, sizeof(buffer), "Ver: %i.%02i%s\n", FTE_VER_MAJOR, FTE_VER_MINOR,
#ifdef OFFICIAL_RELEASE
			" (official)");
#else
			"");
#endif
		write(fd, buffer, strlen(buffer));

#if defined(SVNREVISION) && defined(SVNDATE)
		Q_snprintfz(buffer, sizeof(buffer), "Revision: %s, %s\n", STRINGIFY(SVNREVISION), STRINGIFY(SVNDATE));
#else
		Q_snprintfz(buffer, sizeof(buffer),
		#ifdef SVNREVISION
			"Revision: "STRINGIFY(SVNREVISION)"\n"
		#endif
		"Binary: "__DATE__" "__TIME__"\n");
#endif
		write(fd, buffer, strlen(buffer));
		//FTESurf Patch 2850
		Q_snprintfz(buffer, sizeof(buffer), "Renderer: %s\n", qrenderer == QR_VULKAN ? "Vulkan" : qrenderer == QR_OPENGL ? "OpenGL" : "none");
		write(fd, buffer, strlen(buffer));

		backtrace_symbols_fd(array + firstframe, size - firstframe, fd);
		write(fd, "\n", 1);
		close(fd);
	}
#if defined(DEBUG) && defined(GLQUAKE)
	if (qrenderer == QR_OPENGL)
		DumpGLState();
#endif
	//FTESurf Patch 2976: not exit(): the driver's own shutdown, run from a crashed thread, waited for itself and left the
	//window frozen until the alarm. Only the console text still in stdout is saved.
	alarm(1);
	fflush(stdout);
	_exit(1);
}
#endif

/*FTESurf Patch 2713: Steam's Exit game stops us with SIGINT, a session's end with SIGTERM or SIGHUP. SIGINT was
  a crash (exit(1)) and the others killed us, so binds and settings changed since the last map were never written.
  The main loop now quits as the console `quit` does, like the server (Patch 2164). A repeat 3 s later means that
  loop is stuck: SIGINT then prints the backtrace it always did. Sooner repeats are one stop sent twice.*/
static volatile sig_atomic_t sys_quitsignal;
static volatile time_t sys_quitsince;
static void Sys_QuitSignal(int sig, siginfo_t *info, void *vcontext)
{
	time_t now = time(NULL);
	if (!sys_quitsignal)
	{
		sys_quitsince = now;
		sys_quitsignal = sig;
	}
	else if (now - sys_quitsince >= 3)
	{
#if defined(__linux__) && defined(__GLIBC__)
		if (sig == SIGINT && !COM_CheckParm("-nodumpstack"))
			Friendly_Crash_Handler(sig, info, vcontext);
#endif
		_exit(1);
	}
}
static void Sys_CheckQuitSignal(void)
{
	if (sys_quitsignal)
	{
		Con_Printf("signal %i: quitting\n", (int)sys_quitsignal);
		Sys_Quit();
	}
}
// =======================================================================
// Sleeps for microseconds
// =======================================================================

char *Sys_ConsoleInput(void)
{
#if 1
	static char text[256];
	char *nl;

	if (dedcon)
	{
		int e;
		if (fgets(text, sizeof(text), dedcon))
			return text;
		e = errno;
		switch(e)
		{
		case EAGAIN:
		case EINTR:	//not meant to be blocking, but can still be interrupted.
			break;	//cos we made it non-blocking.
		case EPIPE:	//not seen, but possible I guess.
		case EIO:	//can happen if the other end dies.
			Sys_CloseTerminal();
			return "quit";	//kill the server if we were actually using the terminal... or at least try not to run silently.
		default:
			Sys_Printf(CON_WARNING "fgets errno %i\n", e);
			break;
		}
	}

	if (noconinput)
		return NULL;

#if defined(__linux__) && defined(_DEBUG)
	{
		int fl = fcntl (STDIN_FILENO, F_GETFL, 0);
		if (!(fl & FNDELAY))
		{
			fcntl(STDIN_FILENO, F_SETFL, fl | FNDELAY);
//			Sys_Printf(CON_WARNING "stdin flags became blocking - gdb bug?\n");
		}
	}
#endif

//	if (!qrenderer)
	{
		if (!fgets(text, sizeof(text), stdin))
		{
			if (errno == EIO)
			{
				Sys_Printf(CON_WARNING "Backgrounded, ignoring stdin\n");
				noconinput |= 2;
			}
			return NULL;
		}
		nl = strchr(text, '\n');
		if (!nl)	//err? wut?
			return NULL;
		*nl = 0;

//Con_Printf("console input: %s\n", text);

		if (!strncmp(text, "vid_recenter ", 13))
		{
			Cmd_TokenizeString(text, false, false);
			sys_parentleft = strtoul(Cmd_Argv(1), NULL, 0);
			sys_parenttop = strtoul(Cmd_Argv(2), NULL, 0);
			sys_parentwidth = strtoul(Cmd_Argv(3), NULL, 0);
			sys_parentheight = strtoul(Cmd_Argv(4), NULL, 0);
			sys_parentwindow = strtoul(Cmd_Argv(5), NULL, 16);
		}

		return text;
	}
#endif
	return NULL;
}

//begin meta generation helper
static int Crypto_GenerateSignature(qbyte *hashdata, size_t hashsize, qbyte *signdata, size_t signsizemax)
{
	int i;
	int sigsize = -1;
	for (i = 0; sigsize==-1 && i<cryptolib_count; i++)
	{
		if (cryptolib[i] && cryptolib[i]->GenerateSignature)
			sigsize = cryptolib[i]->GenerateSignature(hashdata, hashsize, signdata, signsizemax);
	}
	return sigsize;
}
static void DoSign(const char *fname, int signtype)
{
	qbyte digest[1024], digest2[1024];
	qbyte signature[2048];
	qbyte base64[2048*4];
	int sigsize;
	vfsfile_t *f;
	const char *auth = "Unknown";
	const char *prefix = "";
	int i = COM_CheckParm("-certhost");
	if (i)
		auth = com_argv[i+1];
	i = COM_CheckParm("-prefix");
	if (i)
		prefix = com_argv[i+1];

	f = FS_OpenVFS(fname, "rb", FS_SYSTEM);
	if (f && signtype == -1)
	{	//just report the qhash
		searchpathfuncs_t *search = FS_OpenPackByExtension(f, NULL, fname, fname, prefix);
		if (search)
		{
			printf("%#08x", search->GeneratePureCRC(search, NULL));
			search->ClosePath(search);
		}
		else
			printf("-");
	}
	else if (f)
	{
		hashfunc_t *h = (signtype==1)?&hash_sha1:
						(signtype==256)?&hash_sha2_256:
						&hash_sha2_512;
		size_t l, ts = 0;
		void *ctx = alloca(h->contextsize);
		qbyte data[65536*16];
		h->init(ctx);
		while ((l=VFS_READ(f, data, sizeof(data)))>0)
		{
			h->process(ctx, data, l);
			ts += l;
		}
		h->terminate(digest, ctx);
		VFS_CLOSE(f);

		//prefix it by the prefix
		if (*prefix)
		{
			h->init(ctx);
			h->process(ctx, prefix, strlen(prefix));
			h->process(ctx, "\0", 1);
			h->process(ctx, digest, h->digestsize);
			h->terminate(digest2, ctx);
		}
		else
			memcpy(digest2, digest, h->digestsize);

		if (signtype == 3)
		{	//the stupid package crap in fmf files which is different just to be an absolute pain
			printf(" prefix \"%s\"", prefix);
			printf(" filesize %zu", ts);

			base64[Base16_EncodeBlock(digest, h->digestsize, base64+2048, sizeof(base64)-2048-1)] = 0;
			printf(" sha512 \"%s\"", base64+2048);

			sigsize = Crypto_GenerateSignature(digest2, h->digestsize, signature, sizeof(signature));
			Base64_EncodeBlock(signature, sigsize, base64, sizeof(base64));
			printf(" signature \"%s:%s\"\n", auth, base64);
		}
		else if (signtype == 0)
		{	//old junk
			if (*prefix)
				printf(" \\\"prefix=%s\\\"", prefix);
			printf(" \\\"dlsize=%zu\\\"", ts);

			base64[Base16_EncodeBlock(digest, h->digestsize, base64, sizeof(base64)-1)] = 0;
			printf(" \\\"sha512=%s\\\"", base64);

			sigsize = Crypto_GenerateSignature(digest2, h->digestsize, signature, sizeof(signature));
			Base64_EncodeBlock(signature, sigsize, base64, sizeof(base64));
			printf(" \\\"sign=%s:%s\\\"\n", auth, base64);
		}
		else if (signtype == 2)
		{	//spits out the raw signature.
			sigsize = Crypto_GenerateSignature(digest2, h->digestsize, signature, sizeof(signature));
			Base64_EncodeBlock(signature, sigsize, base64, sizeof(base64));

			printf("%s", base64);
		}
		else
		{	//just spits out the hash
			base64[Base16_EncodeBlock(digest, h->digestsize, base64, sizeof(base64))] = 0;
			printf("%s", base64);
		}
	}
}
//end meta helpers

static char *Sys_GetBinary(void)
{
#ifdef __linux__
	#define SYMLINK_TO_BINARY "/proc/self/exe"
#elif defined(__bsd__)
	#define SYMLINK_TO_BINARY "/proc/curproc/file"
#endif

#ifdef KERN_PROC_PATHNAME
	//freebsd favours this over /proc, for good reason.
	int id[] =
	{
		CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1
	};
	size_t sz=0;
	if (sysctl(id, countof(id), NULL, &sz, NULL, 0) && sz > 0)
	{
		char *bindir = Z_Malloc(sz+1);
		if (sysctl(id, countof(id), bindir, &sz, NULL, 0) && sz > 0)
		{
			bindir[sz] = 0;
			return bindir;
		}
		Z_Free(bindir);
	}
#endif
#ifdef SYMLINK_TO_BINARY
	{
		//attempt to figure out where the exe is located
		size_t sz = 64;
		for(sz = 64; ; sz += 64)
		{
			char *bindir = Z_Malloc(sz+1);
			ssize_t i = readlink(SYMLINK_TO_BINARY, bindir, sz);
			if (i > 0 && i < sz)
			{
				bindir[i] = 0;
				return bindir;
			}
			Z_Free(bindir);
			if (i == sz)
				continue;	//continue
			break;	//some other kind of screwup
		}
	}
#endif
	return NULL;
}

#ifdef _POSIX_C_SOURCE
static void SigCont(int code)
{
	int fl = fcntl (STDIN_FILENO, F_GETFL, 0);
	if (!(fl & FNDELAY))
		fcntl(STDIN_FILENO, F_SETFL, fl | FNDELAY);
	noconinput &= ~2;
}
static void SigChldTerminalDied(int code, void *data)
{	//our terminal dieded? restart again (this shouldn't loop infinitely...)
	Sys_CloseTerminal();
	Cbuf_AddText ("vid_renderer \"\"; vid_restart\n", RESTRICT_LOCAL);
}
static void SigChld(int code)
{
	int wstat;
	pid_t	pid;

	for(;;)
	{
		pid = wait3 (&wstat, WNOHANG, (struct rusage *)NULL);
		if (pid == -1)
			return;	//error
		else if (pid == 0)
			return;	//nothing left to report (linux seems to like errors instead)
		else if (pid == dedconproc)
			Cmd_AddTimer(0, SigChldTerminalDied, 0, NULL, 0);
//		else	//forked subserver? we use pipes to track when it dies.
//			printf ("Return code: %d\n", wstat);
	}
}
#endif
int main (int c, const char **v)
{
	double time, oldtime, newtime;
	quakeparms_t parms;
	int i;

	signal(SIGFPE, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);
#ifdef _POSIX_C_SOURCE
	signal(SIGTTIN, SIG_IGN);	//have to ignore this if we want to not lock up when running backgrounded.
	signal(SIGCONT, SigCont);
	signal(SIGCHLD, SigChld);	//mapcluster stuff might leak zombie processes if we don't do this.
#endif


	memset(&parms, 0, sizeof(parms));

	parms.argc = c;
	parms.argv = v;
#ifdef CONFIG_MANIFEST_TEXT
	parms.manifest = CONFIG_MANIFEST_TEXT;
#endif
	parms.binarydir = Sys_GetBinary();
	if (parms.binarydir)
		*COM_SkipPath(parms.binarydir) = 0;
	COM_InitArgv(parms.argc, parms.argv);

#ifdef USE_LIBTOOL
	lt_dlinit();
#endif

#ifdef __linux__
	{
		uid_t ruid, euid, suid;
		getresuid(&ruid, &euid, &suid);
		if (!ruid || !euid || !suid)
			fprintf(stderr, "WARNING: you should NOT be running this as root!\n");
	}
#endif

#ifdef PLUGINS
	c = COM_CheckParm("--plugwrapper");
	if (c)
	{
		int (QDECL *thefunc) (plugcorefuncs_t *corefuncs);
		dllhandle_t *lib;
		host_parms = parms;//not really initialising, but the filesystem needs it
		lib = Sys_LoadLibrary(com_argv[c+1], NULL);
		if (lib)
		{
			thefunc = Sys_GetAddressForName(lib, com_argv[c+2]);

			if (thefunc)
				return thefunc(&plugcorefuncs);
		}
		return 0;
	}
#endif

#if defined(__linux__) && defined(__GLIBC__)
	if (!COM_CheckParm("-nodumpstack"))
	{
		struct sigaction act;
		//FTESurf Patch 2976: a stack of its own, or running out of stack ends the game without a trace; aborts (glibc's
		//heap checks, a driver's asserts) and divisions by zero too; and the unwinder is loaded now, not in a crash
		static char crashstack[128*1024];
		stack_t ss;
		void *warm[2];
		memset(&ss, 0, sizeof(ss));
		ss.ss_sp = crashstack;
		ss.ss_size = sizeof(crashstack);
		sigaltstack(&ss, NULL);
		backtrace(warm, 2);
		memset(&act, 0, sizeof(act));
		act.sa_sigaction = Friendly_Crash_Handler;
		act.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
		sigaction(SIGILL, &act, NULL);
		sigaction(SIGSEGV, &act, NULL);
		sigaction(SIGBUS, &act, NULL);
		sigaction(SIGABRT, &act, NULL);
		sigaction(SIGFPE, &act, NULL);
	}
#endif
	{	//no SA_RESTART: the signal also cuts the frame's sleep short
		struct sigaction act, was;
		memset(&act, 0, sizeof(act));
		act.sa_sigaction = Sys_QuitSignal;
		act.sa_flags = SA_SIGINFO;
		sigaction(SIGINT, &act, NULL);
		sigaction(SIGTERM, &act, NULL);
		if (!sigaction(SIGHUP, NULL, &was) && was.sa_handler != SIG_IGN)	//nohup
			sigaction(SIGHUP, &act, NULL);
	}

	if (COM_CheckParm("-qcdebug"))
	{
		isPlugin = 3;
		nostdout = true;	//only spew debugging messages.
	}
	else
	{
		isPlugin = !!COM_CheckParm("-plugin");
		if (isPlugin)
		{
			printf("status Starting up!\n");
			fflush(stdout);
			nostdout = true;
		}
	}

#if _POSIX_C_SOURCE >= 200809L
	{
		char *path = realpath(".", NULL);
		if (path)
		{
			size_t l = strlen(path)+2;
			char *npath = malloc(strlen(path)+2);
			Q_snprintfz(npath, l, "%s/", path);
			parms.basedir = npath;
			free(path);
		}
	}
#elif _POSIX_C_SOURCE >= 200112L && defined(PATH_MAX)
	{
		char path[PATH_MAX];
		if (realpath(".", path))
		{
			size_t l = strlen(path)+2;
			char *npath = malloc(strlen(path)+2);
			Q_snprintfz(npath, l, "%s/", path);
			parms.basedir = npath;
		}
	}
#else
	parms.basedir = "./";
#endif

	TL_InitLanguages(parms.binarydir);

	if (!isatty(STDIN_FILENO))
		noconinput = !isPlugin;	//don't read the stdin if its probably screwed (running in qtcreator seems to pipe stdout to stdin in an attempt to screw everything up).
	else
		noconinput = COM_CheckParm("-noconinput") || COM_CheckParm("-nostdin");
#ifndef __DJGPP__
	if (!noconinput)
		fcntl(STDIN_FILENO, F_SETFL, fcntl (0, F_GETFL, 0) | FNDELAY);
#endif

#ifdef HAVE_SERVER
#ifdef SUBSERVERS
	if (COM_CheckParm("-clusterslave"))
	{
		isDedicated = true;
		nostdout = noconinput = true;
		SSV_SetupControlPipe(Sys_GetStdInOutStream(), false);
	}
#endif
	if (COM_CheckParm("-dedicated"))
		isDedicated = true;
#endif

	if (COM_CheckParm("-nostdout"))
		nostdout = 1;

//begin meta generation helpers
	//fteqw -privkey privcert.key -pubkey pubcert.key -certhost Spike -prefix foo -sign binaryfile.pk3
	{
		static struct
		{
			const char *arg;
			int type;
		} signarg[] =
		{
			{"-sign", 0},
			{"-sign2", 2},
			{"-signraw", 2},
			{"-signfmfpkg", 3},
			{"-qhash", -1},
			{"-sha1", 1},
			{"-sha256", 256},
			{"-sha512", 512},
		};
		int j;
		for (j = 0; j < countof(signarg); j++)
		{
			i = COM_CheckParm(signarg[j].arg);
			if (i)
			{
				//init some useless crap
				host_parms = parms;
				Cvar_Init();
				Memory_Init ();
				COM_Init ();

				DoSign(com_argv[i+1], signarg[j].type);
				return EXIT_SUCCESS;
			}
		}
	}
//end

//	if (parms.binarydir)
//		Sys_Printf("Binary is located at \"%s\"\n", parms.binarydir);

#ifndef CLIENTONLY
	if (isDedicated)    //compleate denial to switch to anything else - many of the client structures are not initialized.
	{
		float delay;

		SV_Init (&parms);

		delay = SV_Frame();

		while (1)
		{
			if (!isDedicated)
				Sys_Error("Dedicated was cleared");
			Sys_CheckQuitSignal();
			NET_Sleep(delay, false);
			delay = SV_Frame();
		}
	}
#endif

	Host_Init(&parms);

	oldtime = Sys_DoubleTime ();
	while (1)
	{
		double sleeptime;

#ifdef __MACOSX__
		//wow, not even windows was this absurd.
#ifdef GLQUAKE
		if (glcocoaRunLoop())
		{
			oldtime = Sys_DoubleTime ();
			continue;
		}
#endif
#endif

		Sys_CheckQuitSignal();	//P2713

// find time spent rendering last frame
		newtime = Sys_DoubleTime ();
		time = newtime - oldtime;

#ifdef HAVE_SERVER
		if (isDedicated)
		{
			sleeptime = SV_Frame();
			oldtime = newtime;
			NET_Sleep(sleeptime, noconinput?false:true);
		}
		else
#endif
		{
			sleeptime = Host_Frame(time);
			oldtime = newtime;

			if (sleeptime)
				Sys_FramePacedWait(sleeptime);	//FTESurf Patch 1607: Sys_Sleep at sys_framepacing 0
		}
	}
}


/*
================
Sys_MakeCodeWriteable
================
*/
#if 0
void Sys_MakeCodeWriteable (void *startptr, unsigned long length)
{

	int r;
	uintptr_t addr;
	int psize = getpagesize();

	addr = ((uintptr_t)startptr & ~(psize-1)) - psize;

//	fprintf(stderr, "writable code %lx(%lx)-%lx, length=%lx\n", startaddr,
//			addr, startaddr+length, length);

	r = mprotect((char*)addr, length + startaddr - addr + psize, 7);

	if (r < 0)
    		Sys_Error("Protection change failed\n");
}
#endif

//fixme: some sort of taskbar/gnome panel flashing.
void Sys_ServerActivity(void)
{
}

//FIXME: this is hacky. Unlike other OSes where the GUI is part of the OS, X is seperate
//from the OS. This will cause problems with framebuffer-only setups.
qboolean Sys_GetDesktopParameters(int *width, int *height, int *bpp, int *refreshrate)
{
#if defined(NO_X11)
//this about sums up the problem with this function
	return false;
#else
	return X11_GetDesktopParameters(width, height, bpp, refreshrate);
/*
	Display *xtemp;
	int scr;

	xtemp = XOpenDisplay(NULL);

	if (!xtemp)
		return false;

	scr = DefaultScreen(xtemp);

	*width = DisplayWidth(xtemp, scr);
	*height = DisplayHeight(xtemp, scr);
	*bpp = DefaultDepth(xtemp, scr);
	*refreshrate = 0;

	XCloseDisplay(xtemp);

	return true;
*/
#endif
}

#if defined(NO_X11)
#define SYS_CLIPBOARD_SIZE		256
static char clipboard_buffer[SYS_CLIPBOARD_SIZE] = {0};

void Sys_Clipboard_PasteText(clipboardtype_t cbt, void (*callback)(void *cb, const char *utf8), void *ctx)
{
	callback(ctx, clipboard_buffer);
}

void Sys_SaveClipboard(clipboardtype_t cbt, const char *text) {
	Q_strncpyz(clipboard_buffer, text, SYS_CLIPBOARD_SIZE);
}
#endif

qboolean Sys_RandomBytes(qbyte *string, int len)
{
	qboolean res;
	int fd = open("/dev/urandom", 0);
	res = (read(fd, string, len) == len);
	close(fd);

	return res;
}

#ifdef MANIFESTDOWNLOADS
qboolean Sys_RunInstaller(void)
{
	return false;
}
#endif
