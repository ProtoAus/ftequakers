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
// sys_win.h

#include "quakedef.h"

#include "winquake.h"
#include "resource.h"
#include "errno.h"
#include "fcntl.h"
#include <limits.h>
#include <conio.h>
#include <io.h>
#include <direct.h>
#include "pr_common.h"
#include "fs.h"

#ifdef _MSC_VER
#define MSVC_SEH
#endif

//#define RESTARTTEST

#ifdef MULTITHREAD
#include <process.h>
#endif

//exports that 3rd-party drivers can see in order to use descrete graphics cards over integrated ones, FOR MORE POWAH!
__declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;	//13.35+

static void Sys_InitClock(void);
static void Sys_ClockType_Changed(cvar_t *var, char *oldval);
static void Sys_ClockPrecision_Changed(cvar_t *var, char *oldval);

#ifdef WINRT	//you're going to need a different sys_ port.
qboolean isDedicated = false;
void VARGS Sys_Error (const char *error, ...){}	//eep
void VARGS Sys_Printf (char *fmt, ...){}		//safe, but not ideal (esp for debugging)
void Sys_SendKeyEvents (void){}					//safe, but not ideal
void Sys_ServerActivity(void){}					//empty is safe
void Sys_RecentServer(char *command, char *target, char *title, char *desc){}	//empty is safe
qboolean Sys_InitTerminal(void){return false;}	//failure will break 'setrenderer sv'
char *Sys_ConsoleInput (void){return NULL;}		//safe to stub
void Sys_CloseTerminal (void){}					//called when switching from dedicated->non-dedicated
dllhandle_t *Sys_LoadLibrary(const char *name, dllfunction_t *funcs){return NULL;}	//can just about get away with it
void *Sys_GetAddressForName(dllhandle_t *module, const char *exportname){return NULL;}
void Sys_CloseLibrary(dllhandle_t *lib){}		//safe, ish
void Sys_Init (void){}							//safe, stub is fine. used to register system-specific cvars/commands.
void Sys_Shutdown(void){}						//safe
qboolean Sys_RandomBytes(qbyte *string, int len){return false;}
qboolean Sys_GetDesktopParameters(int *width, int *height, int *bpp, int *refreshrate){return false;}
void INS_Move(void){}							//safe
void INS_Commands(void){}						//safe
void INS_Init(void){}							//safe. should be xinput2 I guess. nothing else is actually supported. touchscreens don't really count.
void INS_ReInit(void){}							//safe
void INS_Shutdown(void){}						//safe
void INS_UpdateGrabs(int fullscreen, int activeapp){}	//safe
void *RT_GetCoreWindow(int *width, int *height){return NULL;}	//I already wrote the d3d11 code, but it needs a window to attach to. you can override width+height by writing to them
void D3D11_DoResize(int newwidth, int newheight);	//already written, call if resized since getcorewindow

static char *clippy;
void Sys_Clipboard_PasteText(clipboardtype_t cbt, void (*callback)(void *cb, char *utf8), void *ctx)
{
	callback(ctx, clippy);
}
void Sys_SaveClipboard(clipboardtype_t cbt, char *text)
{
	if (cbt != CBT_CLIPBOARD)
		return;	//don't copy on mere selection. windows users won't expect it.
	Z_Free(clippy);
	clippy = Z_StrDup(text);
}

static LARGE_INTEGER timestart, timefreq;
static qboolean timeinited = false;
unsigned int Sys_Milliseconds(void)
{
	LARGE_INTEGER cur, diff;
	if (!timeinited)
	{
		timeinited = true;
		QueryPerformanceFrequency(&timefreq); 
		QueryPerformanceCounter(&timestart);
	}
	QueryPerformanceCounter(&cur);
	diff.QuadPart = cur.QuadPart - timestart.QuadPart;
	diff.QuadPart *= 1000;
	diff.QuadPart /= timefreq.QuadPart;
	return diff.QuadPart;
}
double Sys_DoubleTime (void)
{
	LARGE_INTEGER cur, diff;
	if (!timeinited)
	{
		timeinited = true;
		QueryPerformanceFrequency(&timefreq); 
		QueryPerformanceCounter(&timestart);
	}
	QueryPerformanceCounter(&cur);
	diff.QuadPart = cur.QuadPart - timestart.QuadPart;
	diff.QuadPart *= 1000;
	return (double)diff.QuadPart / (double)timefreq.QuadPart;	//I hope the timefreq doesn't get rounded and cause milliseconds and doubletime to start to drift apart.
}

void Sys_Quit (void)
{
	Host_Shutdown ();
	exit(EXIT_SUCCESS);
}

void Sys_mkdir (const char *path)
{
	wchar_t wide[MAX_OSPATH];
	widen(wide, sizeof(wide), path);
	CreateDirectoryW(wide, NULL);
}
qboolean Sys_rmdir (const char *path)
{
	RemoveDirectoryW(wide)

	if (rmdir (path) == 0)
		return true;
	if (errno == ENOENT)
		return true;
	return false;
}

qboolean Sys_remove (const char *path)
{
	wchar_t wide[MAX_OSPATH];
	widen(wide, sizeof(wide), path);
	if (DeleteFileW(wide))
		return true;	//success
	if (GetLastError() == ERROR_FILE_NOT_FOUND)
		return true;	//succeed when the file already didn't exist
	return false;		//other errors? panic
}

qboolean Sys_Rename (const char *oldfname, const char *newfname)
{
	wchar_t oldwide[MAX_OSPATH];
	wchar_t newwide[MAX_OSPATH];
	widen(oldwide, sizeof(oldwide), oldfname);
	widen(newwide, sizeof(newwide), newfname);
	return MoveFileExW(oldwide, newwide, MOVEFILE_REPLACE_EXISTING|MOVEFILE_COPY_ALLOWED);
}

//enumeratefiles is recursive for */* to work
static int Sys_EnumerateFiles2 (const char *match, int matchstart, int neststart, int (QDECL *func)(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath), void *parm, searchpathfuncs_t *spath)
{
	qboolean go;

	HANDLE r;
	WIN32_FIND_DATAW fd;
	int nest = neststart;	//neststart refers to just after a /
	qboolean wild = false;

	while(match[nest] && match[nest] != '/')
	{
		if (match[nest] == '?' || match[nest] == '*')
			wild = true;
		nest++;
	}
	if (match[nest] == '/')
	{
		char submatch[MAX_OSPATH];
		char tmproot[MAX_OSPATH];

		if (!wild)
			return Sys_EnumerateFiles2(match, matchstart, nest+1, func, parm, spath);

		if (nest-neststart+1> MAX_OSPATH)
			return 1;
		memcpy(submatch, match+neststart, nest - neststart);
		submatch[nest - neststart] = 0;
		nest++;

		if (neststart+4 > MAX_OSPATH)
			return 1;
		memcpy(tmproot, match, neststart);
		strcpy(tmproot+neststart, "*.*");

		{
			wchar_t wroot[MAX_OSPATH];
			r = FindFirstFileExW(widen(wroot, sizeof(wroot), tmproot), FindExInfoStandard, &fd, FindExSearchNameMatch, NULL, 0);
		}
		strcpy(tmproot+neststart, "");
		if (r==(HANDLE)-1)
			return 1;
		go = true;
		do
		{
			char utf8[MAX_OSPATH];
			char file[MAX_OSPATH];
			narrowen(utf8, sizeof(utf8), fd.cFileName);
			if (*utf8 == '.');	//don't ever find files with a name starting with '.'
			else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)	//is a directory
			{
				if (wildcmp(submatch, utf8))
				{
					int newnest;
					if (strlen(tmproot) + strlen(utf8) + strlen(match+nest) + 2 < MAX_OSPATH)
					{
						Q_snprintfz(file, sizeof(file), "%s%s/", tmproot, utf8);
						newnest = strlen(file);
						strcpy(file+newnest, match+nest);
						go = Sys_EnumerateFiles2(file, matchstart, newnest, func, parm, spath);
					}
				}
			}
		} while(FindNextFileW(r, &fd) && go);
		FindClose(r);
	}
	else
	{
		const char *submatch = match + neststart;
		char tmproot[MAX_OSPATH];

		if (neststart+4 > MAX_OSPATH)
			return 1;
		memcpy(tmproot, match, neststart);
		strcpy(tmproot+neststart, "*.*");

		{
			wchar_t wroot[MAX_OSPATH];
			r = FindFirstFileExW(widen(wroot, sizeof(wroot), tmproot), FindExInfoStandard, &fd, FindExSearchNameMatch, NULL, 0);
		}
		strcpy(tmproot+neststart, "");
		if (r==(HANDLE)-1)
			return 1;
		go = true;
		do
		{
			char utf8[MAX_OSPATH];
			char file[MAX_OSPATH];

			narrowen(utf8, sizeof(utf8), fd.cFileName);
			if (*utf8 == '.')
				;	//don't ever find files with a name starting with '.' (includes .. and . directories, and unix hidden files)
			else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)	//is a directory
			{
				if (wildcmp(submatch, utf8))
				{
					if (strlen(tmproot+matchstart) + strlen(utf8) + 2 < MAX_OSPATH)
					{
						Q_snprintfz(file, sizeof(file), "%s%s/", tmproot+matchstart, utf8);
						go = func(file, qofs_Make(fd.nFileSizeLow, fd.nFileSizeHigh), 0, parm, spath);
					}
				}
			}
			else
			{
				if (wildcmp(submatch, utf8))
				{
					if (strlen(tmproot+matchstart) + strlen(utf8) + 1 < MAX_OSPATH)
					{
						Q_snprintfz(file, sizeof(file), "%s%s", tmproot+matchstart, utf8);
						go = func(file, qofs_Make(fd.nFileSizeLow, fd.nFileSizeHigh), 0, parm, spath);
					}
				}
			}
		} while(FindNextFileW(r, &fd) && go);
		FindClose(r);
	}
	return go;
}
int Sys_EnumerateFiles (const char *gpath, const char *match, int (QDECL *func)(const char *fname, qofs_t fsize, void *parm, searchpathfuncs_t *spath), void *parm, searchpathfuncs_t *spath)
{
	char fullmatch[MAX_OSPATH];
	int start;
	if (strlen(gpath) + strlen(match) + 2 > MAX_OSPATH)
		return 1;

	strcpy(fullmatch, gpath);
	start = strlen(fullmatch);
	if (start && fullmatch[start-1] != '/')
		fullmatch[start++] = '/';
	fullmatch[start] = 0;
	strcat(fullmatch, match);
	return Sys_EnumerateFiles2(fullmatch, start, start, func, parm, spath);
}

#else

#if defined(GLQUAKE)
#define PRINTGLARRAYS
#endif

#if defined(_DEBUG) || defined(DEBUG)
#if !defined(_MSC_VER) || _MSC_VER > 1200
#define CATCHCRASH
#endif
#endif

#if !defined(CLIENTONLY) && !defined(SERVERONLY)
qboolean isDedicated = false;
#endif
extern int isPlugin;
qboolean debugout;
float gammapending;	//to cope with ATI. When it times out, v_gamma is reforced in order to correct/update gamma now the drivers think that they have won.

HWND sys_parentwindow;
unsigned int sys_parentleft;	//valid if sys_parentwindow is set
unsigned int sys_parenttop;
unsigned int sys_parentwidth;	//valid if sys_parentwindow is set
unsigned int sys_parentheight;

static struct
{
	int width;
	int height;
	int rate;
	int bpp;
} desktopsettings;
static void Sys_QueryDesktopParameters(void);

//used to do special things with awkward windows versions.
int qwinvermaj;
int qwinvermin;

char		*sys_argv[MAX_NUM_ARGVS];


#ifdef RESTARTTEST
jmp_buf restart_jmpbuf;
#endif
/*
================
Sys_RandomBytes
================
*/
#include <wincrypt.h>
qboolean Sys_RandomBytes(qbyte *string, int len)
{
	HCRYPTPROV  prov;

	if(!CryptAcquireContext( &prov, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT))
	{
		return false;
	}

	if(!CryptGenRandom(prov, len, (BYTE *)string))
	{
		CryptReleaseContext( prov, 0);
		return false;
	}
	CryptReleaseContext(prov, 0);
	return true;
}
#ifndef CALG_SHA_512
#define ALG_SID_SHA_256                 12
#define ALG_SID_SHA_384                 13
#define ALG_SID_SHA_512                 14
#define CALG_SHA_256            (ALG_CLASS_HASH | ALG_TYPE_ANY | ALG_SID_SHA_256)
#define CALG_SHA_384            (ALG_CLASS_HASH | ALG_TYPE_ANY | ALG_SID_SHA_384)
#define CALG_SHA_512            (ALG_CLASS_HASH | ALG_TYPE_ANY | ALG_SID_SHA_512)
#endif

//returns 0 on failure, otherwise returns the actual digest size and the digest (overallocate if lazy)
size_t HashCalculate(const char *hashtype, const void *data, size_t data_size, void *digest_out, size_t digest_size)
{
	HCRYPTPROV	prov;
	HCRYPTHASH	hash;
	ALG_ID		alg;

	if (!Q_strcasecmp(hashtype, "MD4"))
		alg = CALG_MD4;
	else if (!Q_strcasecmp(hashtype, "MD5"))
		alg = CALG_MD5;
	else if (!Q_strcasecmp(hashtype, "SHA1"))
		alg = CALG_SHA1;
#ifdef CALG_SHA_256
	else if (!Q_strcasecmp(hashtype, "SHA256"))
		alg = CALG_SHA_256;	//only on xp sp3+
#endif
#ifdef CALG_SHA_384
	else if (!Q_strcasecmp(hashtype, "SHA384"))
		alg = CALG_SHA_384;	//only on xp sp3+
#endif
#ifdef CALG_SHA_512
	else if (!Q_strcasecmp(hashtype, "SHA512"))
		alg = CALG_SHA_512;	//only on xp sp3+
#endif
	else
		return 0;

	memset(digest_out, 0, digest_size);

	if(CryptAcquireContext(&prov, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT))
	{
		if (CryptCreateHash(prov, alg, 0, 0, &hash))
		{
			if (CryptHashData(hash, data, (DWORD)data_size, 0))
			{
				DWORD grr = digest_size;
				if (CryptGetHashParam(hash, HP_HASHVAL, digest_out, &grr, 0))
				{
					CryptDestroyHash(hash);
					CryptReleaseContext(prov, 0);
					return grr;
				}
			}
			CryptDestroyHash(hash);
		}
		CryptReleaseContext(prov, 0);
	}
	return 0;
}

/*
=================
Library loading
=================
*/
void Sys_CloseLibrary(dllhandle_t *lib)
{
	FreeLibrary((HMODULE)lib);
}
HMODULE LoadLibraryU(const char *name)
{
	HMODULE ret;
	if (WinNT)
	{
		wchar_t wide[MAX_OSPATH];
		widen(wide, sizeof(wide), name);

		ret = LoadLibraryW(wide);
	}
	else
	{
		wchar_t wide[MAX_OSPATH];
		char ansi[MAX_OSPATH];
		widen(wide, sizeof(wide), name);
		ansi[WideCharToMultiByte(CP_ACP, 0, wide, wcslen(wide), ansi, sizeof(ansi)-1, NULL, NULL)] = 0;
		ret = LoadLibraryA(ansi);
	}
	return ret;
}
dllhandle_t *Sys_LoadLibrary(const char *name, dllfunction_t *funcs)
{
	int i;
	HMODULE lib;
	DWORD err;

	lib = LoadLibraryU(name);
	if (!lib)
	{
		err = GetLastError();
		switch(err)
		{
		case ERROR_MOD_NOT_FOUND:
			break;
		case ERROR_BAD_EXE_FORMAT:
			Con_Printf("Error ERROR_BAD_EXE_FORMAT loading %s\n", name);
			break;
		case ERROR_PROC_NOT_FOUND:
			Con_Printf("Error ERROR_PROC_NOT_FOUND loading %s\n", name);
			break;
		default:
			Con_Printf("Error %u loading %s\n", (unsigned)err, name);
			break;
		}

		if (!strstr(COM_SkipPath(name), ".dll"))
		{	//.dll implies that it is a system dll, or something that is otherwise windows-specific already.
			char libname[MAX_OSPATH];
#ifdef _WIN64
			Q_snprintfz(libname, sizeof(libname), "%s_64", name);
#elif defined(_WIN32)
			Q_snprintfz(libname, sizeof(libname), "%s_32", name);
#else
#error wut? not win32?
#endif
			lib = LoadLibraryU(libname);
		}
		if (!lib)
			return NULL;
	}

	if (funcs)
	{
		for (i = 0; funcs[i].name; i++)
		{
			*funcs[i].funcptr = GetProcAddress(lib, funcs[i].name);
			if (!*funcs[i].funcptr)
				break;
		}
		if (funcs[i].name)
		{
			Con_DPrintf("Missing export \"%s\" in \"%s\"\n", funcs[i].name, name);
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
	return GetProcAddress((HINSTANCE)module, exportname);
}
#ifdef HLSERVER
char *Sys_GetNameForAddress(dllhandle_t *module, void *address)
{
	//windows doesn't provide a function to do this, so we have to do it ourselves.
	//this isn't the fastest way...
	//halflife needs this function.
	char *base = (char *)module;

	IMAGE_DATA_DIRECTORY *datadir;
	IMAGE_EXPORT_DIRECTORY *block;
	IMAGE_NT_HEADERS *ntheader;
	IMAGE_DOS_HEADER *dosheader = (void*)base;

	int i, j;
	DWORD *funclist;
	DWORD *namelist;
	SHORT *ordilist;

	if (!dosheader || dosheader->e_magic != IMAGE_DOS_SIGNATURE)
		return NULL; //yeah, that wasn't an exe

	ntheader = (void*)(base + dosheader->e_lfanew);
	if (!dosheader->e_lfanew || ntheader->Signature != IMAGE_NT_SIGNATURE)
		return NULL;	//urm, wait, a 16bit dos exe?


	datadir = &ntheader->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];

	block = (IMAGE_EXPORT_DIRECTORY *)(base + datadir->VirtualAddress);
	funclist = (DWORD*)(base+block->AddressOfFunctions);
	namelist = (DWORD*)(base+block->AddressOfNames);
	ordilist = (SHORT*)(base+block->AddressOfNameOrdinals);
	for (i = 0; i < block->NumberOfFunctions; i++)
	{
		if (base+funclist[i] == address)
		{
			for (j = 0; j < block->NumberOfNames; j++)
			{
				if (ordilist[j] == i)
				{
					return base+namelist[i];
				}
			}
			//it has no name. huh?
			return NULL;
		}
	}
	return NULL;
}
#endif

int		starttime;
qboolean Minimized;
qboolean	WinNT;	//NT has a) proper unicode support that does not unconditionally result in errors. b) a few different registry paths.

static HANDLE		hinput, houtput;

HANDLE		qwclsemaphore;

static HANDLE	tevent;

int VARGS Sys_DebugLog(char *file, char *fmt, ...)
{
	FILE *fd;
	va_list argptr;
	static char data[1024];

	va_start(argptr, fmt);
	vsnprintf(data, sizeof(data)-1, fmt, argptr);
	va_end(argptr);

#if defined(CRAZYDEBUGGING) && CRAZYDEBUGGING > 1
	{
		static int sock;
		if (!sock)
		{
			struct sockaddr_in sa;
			netadr_t na;
			int _true = true;
			int listip;
			listip = COM_CheckParm("-debugip");
			NET_StringToAdr(listip?com_argv[listip+1]:"127.0.0.1", &na);
			NetadrToSockadr(&na, (struct sockaddr_qstorage*)&sa);
			sa.sin_port = htons(10000);
			sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (-1==connect(sock, (struct sockaddr*)&sa, sizeof(sa)))
				Sys_Error("Couldn't send debug log lines\n");
			setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (char*)&_true, sizeof(_true));
		}
		send(sock, data, strlen(data), 0);
	}
#endif
	fd = fopen(file, "ab");
	if (fd)
	{
		fprintf(fd, "%s", data);
		fclose(fd);
		return 0;
	}

	return 1;
};

//nettest (crash diag): UNCONDITIONAL crash-address logger (the release mingw build compiles out the whole
//CATCHCRASH handler below, so a segfault otherwise leaves no trace). A process-wide vectored handler
//registered in WinMain calls this; it records the faulting module-relative address to crashaddr.txt for
//addr2line, then returns CONTINUE_SEARCH so normal handling is unchanged. Benign first-chance exceptions
//pass through. Uses raw Win32 + an absolute path because FTE's `#define fopen fopen_nolink` + an unknown
//cwd swallowed earlier attempts.
LONG CALLBACK nettest_CrashAddrLogger(PEXCEPTION_POINTERS ei)
{
	DWORD code = ei->ExceptionRecord->ExceptionCode;
	if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION
	 || code == EXCEPTION_STACK_OVERFLOW   || code == EXCEPTION_IN_PAGE_ERROR
	 || code == EXCEPTION_PRIV_INSTRUCTION)
	{
		char *base = (char*)GetModuleHandle(NULL);
		char *addr = (char*)ei->ExceptionRecord->ExceptionAddress;
		char buf[256];
		buf[0] = 0;
		snprintf(buf, sizeof(buf), "code=0x%08lx addr=%p base=%p rva=0x%llx\r\n",
			(unsigned long)code, (void*)addr, (void*)base, (unsigned long long)(addr - base));
		//NEXT TO THE RUNNING EXE, derived at crash time.  This was a hard-coded
		//C:\FTEQuake\quakers\crashaddr.txt (and before that ...\nettest\, a folder that had been
		//renamed).  One tree builds two games and deploys to two installs, so every FTESurf crash
		//was appending into the OTHER game's gamedir -- which is exactly where nobody looked, and
		//is why the map-switch crash was believed to produce no diagnostics at all for a whole
		//build.  It had been recording a full symbolisable backtrace the entire time.
		//GetModuleFileNameA + a manual truncation, because a crash handler must not allocate.
		char path[MAX_OSPATH];
		DWORD pn = GetModuleFileNameA(NULL, path, sizeof(path)-24);
		HANDLE h;
		if (pn && pn < sizeof(path)-24)
		{
			while (pn && path[pn-1] != '\\' && path[pn-1] != '/')
				pn--;
			memcpy(path+pn, "crashaddr.txt", 14);
		}
		else
			memcpy(path, "crashaddr.txt", 14);
		h = CreateFileA(path, FILE_APPEND_DATA,
			FILE_SHARE_READ|FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
		if (h != INVALID_HANDLE_VALUE)
		{
			DWORD wrote;
			void *frames[28];
			USHORT nf, fi;
			SetFilePointer(h, 0, NULL, FILE_END);
			WriteFile(h, buf, (DWORD)strlen(buf), &wrote, NULL);
			//also capture the call stack (module-relative) so addr2line can show the FULL chain.
			nf = CaptureStackBackTrace(0, 28, frames, NULL);
			for (fi = 0; fi < nf; fi++)
			{
				char fbuf[80];
				fbuf[0] = 0;
				snprintf(fbuf, sizeof(fbuf), "  frame[%u] rva=0x%llx\r\n",
					(unsigned)fi, (unsigned long long)((char*)frames[fi] - base));
				WriteFile(h, fbuf, (DWORD)strlen(fbuf), &wrote, NULL);
			}
			CloseHandle(h);
		}
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

#ifndef CATCHCRASH
//FTESurf Patch 2976: a crash no handler took leaves data/crash/error.txt, which the next start turns into a report the
//player can send. The logger above sees every first chance, also the faults a driver catches itself. The exe and the DLLs
//by name only: a path holds the player's name.
static LPTOP_LEVEL_EXCEPTION_FILTER sys_crashnext;
static const char *Sys_CrashWhere(void *addr, char *out, size_t outlen)
{
	MEMORY_BASIC_INFORMATION mbi;
	char mod[MAX_PATH], *c, *file = mod;
	if (!VirtualQuery(addr, &mbi, sizeof(mbi)) || !mbi.AllocationBase || !GetModuleFileNameA((HMODULE)mbi.AllocationBase, mod, sizeof(mod)))
		Q_snprintfz(out, outlen, "%p", addr);
	else
	{
		mod[sizeof(mod)-1] = 0;
		for (c = mod; *c; c++)
			if (*c == '\\' || *c == '/')
				file = c+1;
		Q_snprintfz(out, outlen, "%.60s +0x%llx", file, (unsigned long long)((char*)addr - (char*)mbi.AllocationBase));
	}
	return out;
}
static void Sys_CrashWrite(const char *what, const char *stack)
{
	static WCHAR wide[MAX_OSPATH];
	const char *path, *rec = Log_Crash(what, stack, &path);
	HANDLE h;
	DWORD wrote;
	if (!rec || !MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, sizeof(wide)/sizeof(wide[0])))
		return;
	h = CreateFileW(wide, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return;
	WriteFile(h, rec, (DWORD)strlen(rec), &wrote, NULL);
	CloseHandle(h);
}
static LONG WINAPI Sys_CrashReport(PEXCEPTION_POINTERS ei)
{
	static LONG busy;
	static char stack[48*96], what[256];
	static void *frames[40];
	char where[96], *o = stack;
	USHORT n, i;
	if (!InterlockedExchange(&busy, 1))
	{
		Q_snprintfz(what, sizeof(what), "0x%08lx at %s, %s thread", (unsigned long)ei->ExceptionRecord->ExceptionCode,
			Sys_CrashWhere(ei->ExceptionRecord->ExceptionAddress, where, sizeof(where)), Sys_IsMainThread() ? "main" : "another");
		Sys_CrashWrite(what, "== no stack: walking it crashed too\n");
		Q_snprintfz(o, sizeof(stack), "== the stack\n");
		n = CaptureStackBackTrace(0, sizeof(frames)/sizeof(frames[0]), frames, NULL);
		for (i = 0; i < n; i++)
		{
			o += strlen(o);
			Q_snprintfz(o, stack+sizeof(stack)-o, "%s\n", Sys_CrashWhere(frames[i], where, sizeof(where)));
		}
		Sys_CrashWrite(what, stack);
	}
	return sys_crashnext ? sys_crashnext(ei) : EXCEPTION_CONTINUE_SEARCH;
}
#endif

#ifdef CATCHCRASH
#include "dbghelp.h"
typedef BOOL (WINAPI *MINIDUMPWRITEDUMP) (
	HANDLE hProcess,
	DWORD ProcessId,
	HANDLE hFile,
	MINIDUMP_TYPE DumpType,
	PMINIDUMP_EXCEPTION_INFORMATION ExceptionParam,
	PMINIDUMP_USER_STREAM_INFORMATION UserStreamParam,
	PMINIDUMP_CALLBACK_INFORMATION CallbackParam
	);
void DumpGLState(void);
void *watchdogthread;
DWORD CrashExceptionHandler (qboolean iswatchdog, DWORD exceptionCode, LPEXCEPTION_POINTERS exceptionInfo)
{
	HANDLE hProc = GetCurrentProcess();
	HMODULE hKernel;
	BOOL (WINAPI *pIsDebuggerPresent)(void);
	DWORD (WINAPI *pSymSetOptions)(DWORD SymOptions);
	BOOL (WINAPI *pSymInitialize)(HANDLE hProcess, PSTR UserSearchPath, BOOL fInvadeProcess);
	BOOL (WINAPI *pSymFromAddr)(HANDLE hProcess, DWORD64 Address, PDWORD64 Displacement, PSYMBOL_INFO Symbol);

#ifdef _WIN64
#define DBGHELP_POSTFIX "64"
	BOOL (WINAPI *pStackWalkX)(DWORD MachineType, HANDLE hProcess, HANDLE hThread, LPSTACKFRAME64 StackFrame, PVOID ContextRecord, PREAD_PROCESS_MEMORY_ROUTINE64 ReadMemoryRoutine, PFUNCTION_TABLE_ACCESS_ROUTINE64 FunctionTableAccessRoutine, PGET_MODULE_BASE_ROUTINE64 GetModuleBaseRoutine, PTRANSLATE_ADDRESS_ROUTINE64 TranslateAddress);
	PVOID (WINAPI *pSymFunctionTableAccessX)(HANDLE hProcess, DWORD64 AddrBase);
	DWORD64 (WINAPI *pSymGetModuleBaseX)(HANDLE hProcess, DWORD64 qwAddr);
	BOOL (WINAPI *pSymGetLineFromAddrX)(HANDLE hProcess, DWORD64 qwAddr, PDWORD pdwDisplacement, PIMAGEHLP_LINE64 Line64);
	BOOL (WINAPI *pSymGetModuleInfoX)(HANDLE hProcess, DWORD64 qwAddr, PIMAGEHLP_MODULE64 ModuleInfo);
	#define STACKFRAMEX STACKFRAME64
	#define IMAGEHLP_LINEX IMAGEHLP_LINE64
	#define IMAGEHLP_MODULEX IMAGEHLP_MODULE64
#else
#define DBGHELP_POSTFIX ""
	BOOL (WINAPI *pStackWalkX)(DWORD MachineType, HANDLE hProcess, HANDLE hThread, LPSTACKFRAME StackFrame, PVOID ContextRecord, PREAD_PROCESS_MEMORY_ROUTINE ReadMemoryRoutine, PFUNCTION_TABLE_ACCESS_ROUTINE FunctionTableAccessRoutine, PGET_MODULE_BASE_ROUTINE GetModuleBaseRoutine, PTRANSLATE_ADDRESS_ROUTINE TranslateAddress);
	PVOID (WINAPI *pSymFunctionTableAccessX)(HANDLE hProcess, DWORD AddrBase);
	DWORD (WINAPI *pSymGetModuleBaseX)(HANDLE hProcess, DWORD dwAddr);
	BOOL (WINAPI *pSymGetLineFromAddrX)(HANDLE hProcess, DWORD dwAddr, PDWORD pdwDisplacement, PIMAGEHLP_LINE Line);
	BOOL (WINAPI *pSymGetModuleInfoX)(HANDLE hProcess, DWORD dwAddr, PIMAGEHLP_MODULE ModuleInfo);
	#define STACKFRAMEX STACKFRAME
	#define IMAGEHLP_LINEX IMAGEHLP_LINE
	#define IMAGEHLP_MODULEX IMAGEHLP_MODULE
#endif
	dllfunction_t debughelpfuncs[] =
	{
		{(void*)&pSymFromAddr,				"SymFromAddr"},
		{(void*)&pSymSetOptions,			"SymSetOptions"},
		{(void*)&pSymInitialize,			"SymInitialize"},
		{(void*)&pStackWalkX,				"StackWalk"DBGHELP_POSTFIX},
		{(void*)&pSymFunctionTableAccessX,	"SymFunctionTableAccess"DBGHELP_POSTFIX},
		{(void*)&pSymGetModuleBaseX,		"SymGetModuleBase"DBGHELP_POSTFIX},
		{(void*)&pSymGetLineFromAddrX,		"SymGetLineFromAddr"DBGHELP_POSTFIX},
		{(void*)&pSymGetModuleInfoX,		"SymGetModuleInfo"DBGHELP_POSTFIX},
		{NULL, NULL}
	};

	switch(exceptionCode)
	{
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_DATATYPE_MISALIGNMENT:
	case EXCEPTION_SINGLE_STEP:
	case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
	case EXCEPTION_FLT_DENORMAL_OPERAND:
	case EXCEPTION_FLT_DIVIDE_BY_ZERO:
	case EXCEPTION_FLT_INEXACT_RESULT:
	case EXCEPTION_FLT_INVALID_OPERATION:
	case EXCEPTION_FLT_OVERFLOW:
	case EXCEPTION_FLT_STACK_CHECK:
	case EXCEPTION_FLT_UNDERFLOW:
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_INT_OVERFLOW:
	case EXCEPTION_PRIV_INSTRUCTION:
	case EXCEPTION_IN_PAGE_ERROR:
	case EXCEPTION_ILLEGAL_INSTRUCTION:
	case EXCEPTION_NONCONTINUABLE_EXCEPTION:
	case EXCEPTION_STACK_OVERFLOW:
	case EXCEPTION_INVALID_DISPOSITION:
	case EXCEPTION_GUARD_PAGE:
	case EXCEPTION_INVALID_HANDLE:
//	case EXCEPTION_POSSIBLE_DEADLOCK:
		break;
	case EXCEPTION_BREAKPOINT:
		hKernel = LoadLibrary ("kernel32");
		pIsDebuggerPresent = (void*)GetProcAddress(hKernel, "IsDebuggerPresent");
		if (pIsDebuggerPresent && pIsDebuggerPresent())
			return EXCEPTION_CONTINUE_SEARCH;
		break;
		return EXCEPTION_CONTINUE_EXECUTION;
	default:
		//because windows is a steaming pile of shite, we have to ignore any software-generated exceptions, because most of them are not in fact fatal, *EVEN IF THEY CLAIM TO BE NON-CONTINUABLE*
		return EXCEPTION_CONTINUE_SEARCH;
	}

#ifdef PRINTGLARRAYS
	if (!iswatchdog && qrenderer == QR_OPENGL && Sys_IsMainThread())
		DumpGLState();
#endif

	hKernel = LoadLibrary ("kernel32");
	pIsDebuggerPresent = (void*)GetProcAddress(hKernel, "IsDebuggerPresent");

#ifdef GLQUAKE
	//restores gamma
	GLVID_Crashed();
#endif

	if (!iswatchdog && pIsDebuggerPresent && pIsDebuggerPresent ())
	{
		/*if we have a current window, minimize it to bring us out of fullscreen*/
/*		extern qboolean vid_initializing;
		qboolean oldval = vid_initializing;
		vid_initializing = true;
		ShowWindow(mainwindow, SW_MINIMIZE);
		vid_initializing = oldval;
*/
		return EXCEPTION_CONTINUE_SEARCH;
	}

	/*if we have a current window, kill it, so it can't steal input of handle window messages or anything risky like that*/
	if (iswatchdog)
	{
	}
	else
	{
		DestroyWindow(mainwindow);

		if (Sys_LoadLibrary("DBGHELP", debughelpfuncs))
		{
			STACKFRAMEX stack;
			CONTEXT *pcontext = exceptionInfo->ContextRecord;
			IMAGEHLP_LINEX line;
			IMAGEHLP_MODULEX module;
			struct
			{
				SYMBOL_INFO sym;
				char name[1024];
			} sym;
			int frameno;
			char stacklog[8192];
			int logpos, logstart;
			char *logline;

			stacklog[logpos=0] = 0;

			pSymInitialize(hProc, NULL, TRUE);
			pSymSetOptions(SYMOPT_LOAD_LINES);

			memset(&stack, 0, sizeof(stack));
#ifdef _WIN64
			#define IMAGE_FILE_MACHINE_THIS IMAGE_FILE_MACHINE_AMD64
			stack.AddrPC.Mode = AddrModeFlat;
			stack.AddrPC.Offset = pcontext->Rip;
			stack.AddrFrame.Mode = AddrModeFlat;
			stack.AddrFrame.Offset = pcontext->Rbp;
			stack.AddrStack.Mode = AddrModeFlat;
			stack.AddrStack.Offset = pcontext->Rsp;
#else
			#define IMAGE_FILE_MACHINE_THIS IMAGE_FILE_MACHINE_I386
			stack.AddrPC.Mode = AddrModeFlat;
			stack.AddrPC.Offset = pcontext->Eip;
			stack.AddrFrame.Mode = AddrModeFlat;
			stack.AddrFrame.Offset = pcontext->Ebp;
			stack.AddrStack.Mode = AddrModeFlat;
			stack.AddrStack.Offset = pcontext->Esp;
#endif

			Q_strncpyz(stacklog+logpos, FULLENGINENAME " or dependancy has crashed. The following stack dump been copied to your windows clipboard.\n"
#ifdef _MSC_VER
				"Would you like to generate a core dump too?\n"
#endif
				"\n", sizeof(stacklog)-logpos);
			logstart = logpos += strlen(stacklog+logpos);

			//so I know which one it is
#if defined(DEBUG) || defined(_DEBUG)
	#define BUILDDEBUGREL "Debug"
#else
	#define BUILDDEBUGREL "Optimised"
#endif
#ifdef MINIMAL
	#define BUILDMINIMAL "Min"
#else
	#define BUILDMINIMAL ""
#endif
#if defined(GLQUAKE) && !defined(D3DQUAKE) && !defined(VKQUAKE)
	#define BUILDTYPE "GL"
#elif !defined(GLQUAKE) && defined(D3DQUAKE) && !defined(VKQUAKE)
	#define BUILDTYPE "D3D"
#elif !defined(GLQUAKE) && !defined(D3DQUAKE) && defined(VKQUAKE)
	#define BUILDTYPE "VK"
#else
	#define BUILDTYPE "Merged"
#endif

			Q_snprintfz(stacklog+logpos, sizeof(stacklog)-logpos, "Build: %s %s %s: %s\r\n", BUILDDEBUGREL, PLATFORM, BUILDMINIMAL BUILDTYPE, version_string());
			logpos += strlen(stacklog+logpos);

			for(frameno = 0; ; frameno++)
			{
				DWORD64 symdisp;
				DWORD linedisp;
				DWORD_PTR symaddr;
				if (!pStackWalkX(IMAGE_FILE_MACHINE_THIS, hProc, GetCurrentThread(), &stack, pcontext, NULL, pSymFunctionTableAccessX, pSymGetModuleBaseX, NULL))
					break;
				memset(&module, 0, sizeof(module));
				module.SizeOfStruct = sizeof(module);
				pSymGetModuleInfoX(hProc, stack.AddrPC.Offset, &module);
				memset(&line, 0, sizeof(line));
				line.SizeOfStruct = sizeof(line);
				symdisp = 0;
				memset(&sym, 0, sizeof(sym));
				sym.sym.MaxNameLen = sizeof(sym.name);
				symaddr = stack.AddrPC.Offset;
				sym.sym.SizeOfStruct = sizeof(sym.sym);
				if (pSymFromAddr(hProc, symaddr, &symdisp, &sym.sym))
				{
					if (pSymGetLineFromAddrX(hProc, stack.AddrPC.Offset, &linedisp, &line))
						logline = va("%-20s - %s:%i (%s)\r\n", sym.sym.Name, line.FileName, (int)line.LineNumber, module.LoadedImageName);
					else
						logline = va("%-20s+%#x (%s)\r\n", sym.sym.Name, (unsigned int)symdisp, module.LoadedImageName);
				}
				else
					logline = va("0x%p (%s)\r\n", (void*)(DWORD_PTR)stack.AddrPC.Offset, module.LoadedImageName);
				Q_strncpyz(stacklog+logpos, logline, sizeof(stacklog)-logpos);
				logpos += strlen(stacklog+logpos);
				if (logpos+1 >= sizeof(stacklog))
					break;
			}
			Sys_SaveClipboard(CBT_CLIPBOARD, stacklog+logstart);
#ifdef _MSC_VER
			if (MessageBoxA(0, stacklog, "KABOOM!", MB_ICONSTOP|MB_YESNO) != IDYES)
			{
				if (pIsDebuggerPresent && pIsDebuggerPresent ())
				{
					//its possible someone attached a debugger while we were showing that message
					return EXCEPTION_CONTINUE_SEARCH;
				}
				return EXCEPTION_EXECUTE_HANDLER;
			}
#else
			MessageBox(0, stacklog, "KABOOM!", MB_ICONSTOP);
			return EXCEPTION_EXECUTE_HANDLER;
#endif
		}
		else
		{
			MessageBoxA(NULL, "We crashed.\nUnable to load dbghelp library. Stack info is not available", DISTRIBUTION " Sucks", MB_ICONSTOP);
			return EXCEPTION_EXECUTE_HANDLER;
		}
	}

	//generate a minidump, but only if we were compiled by something that used usable debugging info. its a bit pointless otherwise.
#ifdef _MSC_VER
	{
		char dumpPath[1024];
		char msg[1024];
		DWORD procid = GetCurrentProcessId();
		HANDLE dumpfile;
		HMODULE hDbgHelp;
		MINIDUMPWRITEDUMP fnMiniDumpWriteDump;

		hDbgHelp = LoadLibraryA ("DBGHELP");
		if (hDbgHelp)
			fnMiniDumpWriteDump = (MINIDUMPWRITEDUMP)GetProcAddress (hDbgHelp, "MiniDumpWriteDump");
		else
			fnMiniDumpWriteDump = NULL;

		if (fnMiniDumpWriteDump)
		{
			if (iswatchdog)
			{
				switch (MessageBoxA(NULL, "Fizzle... We hit an infinite loop! Or something is just really slow.\nBlame the monkey in the corner.\nI hope you saved your work.\nWould you like to take a dump now?\n(click cancel to wait a bit longer)", DISTRIBUTION " Sucks", MB_ICONSTOP|MB_YESNOCANCEL|MB_DEFBUTTON3))
				{
				case IDYES:
					break;	//take a dump.
				case IDNO:
					exit(EXIT_FAILURE);
				default:	//cancel = run the exception handler, which means we reset the watchdog.
					return EXCEPTION_EXECUTE_HANDLER;
				}
			}

			/*take a dump*/
			if (*com_homepath)
				Q_strncpyz(dumpPath, com_homepath, sizeof(dumpPath));
			else if (*com_gamepath)
				Q_strncpyz(dumpPath, com_gamepath, sizeof(dumpPath));
			else
				GetTempPathA (sizeof(dumpPath)-16, dumpPath);
			Q_strncatz(dumpPath, DISTRIBUTION"CrashDump.dmp", sizeof(dumpPath));
			dumpfile = CreateFileA (dumpPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
			if (dumpfile)
			{
				MINIDUMP_EXCEPTION_INFORMATION crashinfo;
				crashinfo.ClientPointers = TRUE;
				crashinfo.ExceptionPointers = exceptionInfo;
				crashinfo.ThreadId = GetCurrentThreadId ();
				if (fnMiniDumpWriteDump(hProc, procid, dumpfile, MiniDumpWithIndirectlyReferencedMemory|MiniDumpWithDataSegs, &crashinfo, NULL, NULL))
				{
					CloseHandle(dumpfile);
					Q_snprintfz(msg, sizeof(msg), "You can find the crashdump at:\n%s\nPlease send this file to someone.\n\nWarning: sensitive information (like your current user name) might be present in the dump.\nYou will probably want to compress it.", dumpPath);
					MessageBoxA(NULL, msg, DISTRIBUTION " Sucks", 0);
				}
				else
					MessageBoxA(NULL, "MiniDumpWriteDump failed", "oh noes", 0);
			}
			else
			{
				Q_snprintfz(msg, sizeof(msg), "unable to open %s\nno dump created.", dumpPath);
				MessageBoxA(NULL, msg, "oh noes", 0);
			}
		}
		else
			MessageBoxA(NULL, "Kaboom! Sorry. No MiniDumpWriteDump function.", DISTRIBUTION " Sucks", 0);
	}
#endif
	return EXCEPTION_EXECUTE_HANDLER;
}

//most compilers do not support __try. perhaps we should avoid its use entirely?
LONG CALLBACK nonmsvc_CrashExceptionHandler(PEXCEPTION_POINTERS ExceptionInfo)
{
	DWORD foo = EXCEPTION_CONTINUE_SEARCH;
	foo = CrashExceptionHandler(false, ExceptionInfo->ExceptionRecord->ExceptionCode, ExceptionInfo);
	//we have no handler. thus we handle it by exiting.
	if (foo == EXCEPTION_EXECUTE_HANDLER)
		exit(EXIT_FAILURE);
	return foo;
}

volatile int watchdogframe;	//incremented each frame.
void *watchdogthread;
int watchdogthreadfunction(void *arg)
{
#ifdef _MSC_VER
	int oldframe = watchdogframe;
	int newframe;
	int secs = 0;
	while(1)
	{ 
		newframe = watchdogframe;
		if (oldframe != newframe)
		{
			oldframe = newframe;
			secs = 0;
		}
		else
		{
			secs++;
			if (secs > 10)
			{
				secs = 0;
				__try
				{
					*(int*)arg = -3;
				}
				__except (CrashExceptionHandler(true, GetExceptionCode(), GetExceptionInformation()))
				{
				}
			}
		}
		Sleep(1000);
	}
#endif
	return 0;
}
#endif

#ifndef SERVERONLY

#if (_WIN32_WINNT < 0x0400)
	#define LLKHF_ALTDOWN        0x00000020
	#define LLKHF_UP             0x00000080
	#define WH_KEYBOARD_LL     13
	typedef struct {
		DWORD vkCode;
		DWORD scanCode;
		DWORD flags;
		DWORD time;
		DWORD dwExtraInfo;
	} KBDLLHOOKSTRUCT;
#elif defined(MINGW)
	#ifndef LLKHF_UP
		#define LLKHF_UP             0x00000080
	#endif
#endif

static struct
{
	HHOOK llkeyboardhook;

	//windows hooks can be used for code injection etc.
	//hide these symbols from shitty exports scanners so we don't look like the keylogger that we aren't. Note the 'vid.activeapp' requirement below - we are not a keylogger, we only see a limited set of keys and only when we already have focus.
	HHOOK (WINAPI *pSetWindowsHookEx) (int idHook, HOOKPROC lpfn, HINSTANCE hmod, DWORD dwThreadId);	//W and A versions have the same signature.
	LRESULT (WINAPI *pCallNextHookEx) (HHOOK hhk, int nCode, WPARAM wParam, LPARAM lParam);
	BOOL (WINAPI *pUnhookWindowsHookEx) (HHOOK hhk);
} winkeys;

cvar_t	sys_disableWinKeys = CVAR("sys_disableWinKeys", "0");
cvar_t	sys_disableTaskSwitch = CVARF("sys_disableTaskSwitch", "0", CVAR_NOTFROMSERVER);	// please don't encourage people to use this...

LRESULT CALLBACK LowLevelKeyboardProc (INT nCode, WPARAM wParam, LPARAM lParam)
{
	KBDLLHOOKSTRUCT *pkbhs = (KBDLLHOOKSTRUCT *) lParam;
	if (vid.activeapp)
	switch (nCode)
	{
	case HC_ACTION:
		{
		//Trap the Left Windowskey
			if (pkbhs->vkCode == VK_SNAPSHOT)
			{
				INS_HookKeySource(pkbhs->flags);	//FTESurf Patch 1576/2289: counted, never dropped
				IN_KeyEvent (0, !(pkbhs->flags & LLKHF_UP), K_PRINTSCREEN, 0);
				return 1;
			}
			if (sys_disableWinKeys.ival)
			{
				if (pkbhs->vkCode == VK_LWIN)
				{
					INS_HookKeySource(pkbhs->flags);
					IN_KeyEvent (0, !(pkbhs->flags & LLKHF_UP), K_LWIN, 0);
					return 1;
				}
			//Trap the Right Windowskey
				if (pkbhs->vkCode == VK_RWIN)
				{
					INS_HookKeySource(pkbhs->flags);
					IN_KeyEvent(0, !(pkbhs->flags & LLKHF_UP), K_RWIN, 0);
					return 1;
				}
			//Trap the Application Key (what a pointless key)
				if (pkbhs->vkCode == VK_APPS)
				{
					INS_HookKeySource(pkbhs->flags);
					IN_KeyEvent (0, !(pkbhs->flags & LLKHF_UP), K_APP, 0);
					return 1;
				}
			}

		// Disable CTRL+ESC
			//this works, but we've got to give some way to tab out...
			if (sys_disableTaskSwitch.ival)
			{
				if (pkbhs->vkCode == VK_ESCAPE && GetAsyncKeyState (VK_CONTROL) >> ((sizeof(SHORT) * 8) - 1))
					return 1;
		// Disable ATL+TAB
				if (pkbhs->vkCode == VK_TAB && pkbhs->flags & LLKHF_ALTDOWN)
					return 1;
		// Disable ALT+ESC
				if (pkbhs->vkCode == VK_ESCAPE && pkbhs->flags & LLKHF_ALTDOWN)
					return 1;
			}

			break;
		}
	default:
		break;
	}
	return winkeys.pCallNextHookEx (winkeys.llkeyboardhook, nCode, wParam, lParam);
}

void SetHookState(qboolean state)
{
	if (!sys_disableTaskSwitch.ival && !sys_disableWinKeys.ival)
		state = false;

	if (!state == !winkeys.llkeyboardhook)	//not so types are comparable
		return;
	if (!winkeys.pSetWindowsHookEx)
	{
		HMODULE dll = LoadLibraryA("user32.dll");
		if (!dll)
			return;
		winkeys.pSetWindowsHookEx		= (void*)GetProcAddress(dll, WinNT?"SetWindowsHookExW":"SetWindowsHookExA");
		winkeys.pCallNextHookEx			= (void*)GetProcAddress(dll, "CallNextHookEx");
		winkeys.pUnhookWindowsHookEx	= (void*)GetProcAddress(dll, "UnhookWindowsHookEx");
		if (!winkeys.pSetWindowsHookEx)
			return;
	}

	if (winkeys.llkeyboardhook)
	{
		winkeys.pUnhookWindowsHookEx(winkeys.llkeyboardhook);
		winkeys.llkeyboardhook = NULL;
	}
	if (state)
		winkeys.llkeyboardhook = winkeys.pSetWindowsHookEx(WH_KEYBOARD_LL, LowLevelKeyboardProc, GetModuleHandle(NULL), 0);
}

#endif

/*
===============================================================================

FILE IO

===============================================================================
*/

void Sys_mkdir (const char *path)
{
	if (WinNT)
	{
		wchar_t wide[MAX_OSPATH];
		widen(wide, sizeof(wide), path);
		CreateDirectoryW(wide, NULL);
	}
	else
		_mkdir (path);
}

qboolean Sys_rmdir (const char *path)
{
	if (WinNT)
	{
		wchar_t wide[MAX_OSPATH];
		widen(wide, sizeof(wide), path);
		return RemoveDirectoryW(wide);
	}
	else
		return 0==_mkdir (path);
}


qboolean Sys_remove (const char *path)
{
	if (WinNT)
	{
		wchar_t wide[MAX_OSPATH];
		DWORD err;
		widen(wide, sizeof(wide), path);
		if (DeleteFileW(wide))
			return true;	//success
		err = GetLastError();
		if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
			return true;	//succeed when the file already didn't exist
		if (err == ERROR_ACCESS_DENIED)
			return false;	//windows is shite. this may simply include that its open in another process that didn't include the SHARE_DELETE permission.
		return false;		//other errors? panic
	}
	else
	{
		if (remove (path) != 0)
		{
			int e = errno;
			if (e == ENOENT)
				return true;	//return success if it doesn't already exist.
			return false;
		}
		return true;
	}
}

qboolean Sys_Rename (const char *oldfname, const char *newfname)
{
	if (WinNT)
	{
		wchar_t oldwide[MAX_OSPATH];
		wchar_t newwide[MAX_OSPATH];
		widen(oldwide, sizeof(oldwide), oldfname);
		widen(newwide, sizeof(newwide), newfname);
		return MoveFileW(oldwide, newwide);
	}
	else
		return !rename(oldfname, newfname);
}

#ifdef _MSC_VER
#define ULL(x) x##ui64
#else
#define ULL(x) x##ull
#endif

static time_t Sys_FileTimeToTime(FILETIME ft)
{
	ULARGE_INTEGER ull;
	ull.LowPart = ft.dwLowDateTime;
	ull.HighPart = ft.dwHighDateTime;
	return ull.QuadPart / ULL(10000000) - ULL(11644473600);
}

static int Sys_EnumerateFiles_9x (const char *match, int matchstart, int neststart, int (QDECL *func)(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath), void *parm, searchpathfuncs_t *spath)
{
	qboolean go;
	HANDLE r;
	WIN32_FIND_DATAA fd;
	int nest = neststart;	//neststart refers to just after a /
	qboolean wild = false;

	while(match[nest] && match[nest] != '/')
	{
		if (match[nest] == '?' || match[nest] == '*')
			wild = true;
		nest++;
	}
	if (match[nest] == '/')
	{
		char submatch[MAX_OSPATH];
		char tmproot[MAX_OSPATH];
		char file[MAX_OSPATH];

		if (!wild)
			return Sys_EnumerateFiles_9x(match, matchstart, nest+1, func, parm, spath);

		if (nest-neststart+1> MAX_OSPATH)
			return 1;
		memcpy(submatch, match+neststart, nest - neststart);
		submatch[nest - neststart] = 0;
		nest++;

		if (neststart+4 > MAX_OSPATH)
			return 1;
		memcpy(tmproot, match, neststart);
		strcpy(tmproot+neststart, "*.*");

		r = FindFirstFileA(tmproot, &fd);
		strcpy(tmproot+neststart, "");
		if (r==(HANDLE)-1)
			return 1;
		go = true;
		do
		{
			if (*fd.cFileName == '.');	//don't ever find files with a name starting with '.'
			else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)	//is a directory
			{
				if (wildcmp(submatch, fd.cFileName))
				{
					int newnest;
					if (strlen(tmproot) + strlen(fd.cFileName) + strlen(match+nest) + 2 < MAX_OSPATH)
					{
						Q_snprintfz(file, sizeof(file), "%s%s/", tmproot, fd.cFileName);
						newnest = strlen(file);
						strcpy(file+newnest, match+nest);
						go = Sys_EnumerateFiles_9x(file, matchstart, newnest, func, parm, spath);
					}
				}
			}
		} while(FindNextFileA(r, &fd) && go);
		FindClose(r);
	}
	else
	{
		const char *submatch = match + neststart;
		char tmproot[MAX_OSPATH];
		char file[MAX_OSPATH];

		if (neststart+4 > MAX_OSPATH)
			return 1;
		memcpy(tmproot, match, neststart);
		strcpy(tmproot+neststart, "*.*");

		r = FindFirstFileA(tmproot, &fd);
		strcpy(tmproot+neststart, "");
		if (r==(HANDLE)-1)
			return 1;
		go = true;
		do
		{
			if (*fd.cFileName == '.')
				;	//don't ever find files with a name starting with '.' (includes .. and . directories, and unix hidden files)
			else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)	//is a directory
			{
				if (wildcmp(submatch, fd.cFileName))
				{
					if (strlen(tmproot+matchstart) + strlen(fd.cFileName) + 2 < MAX_OSPATH)
					{
						Q_snprintfz(file, sizeof(file), "%s%s/", tmproot+matchstart, fd.cFileName);
						go = func(file, qofs_Make(fd.nFileSizeLow, fd.nFileSizeHigh), Sys_FileTimeToTime(fd.ftLastWriteTime), parm, spath);
					}
				}
			}
			else
			{
				if (wildcmp(submatch, fd.cFileName))
				{
					if (strlen(tmproot+matchstart) + strlen(fd.cFileName) + 1 < MAX_OSPATH)
					{
						Q_snprintfz(file, sizeof(file), "%s%s", tmproot+matchstart, fd.cFileName);
						go = func(file, qofs_Make(fd.nFileSizeLow, fd.nFileSizeHigh), Sys_FileTimeToTime(fd.ftLastWriteTime), parm, spath);
					}
				}
			}
		} while(FindNextFileA(r, &fd) && go);
		FindClose(r);
	}
	return go;
}
static int Sys_EnumerateFiles_NT (const char *match, int matchstart, int neststart, int (QDECL *func)(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath), void *parm, searchpathfuncs_t *spath)
{
	qboolean go;
	HANDLE r;
	WIN32_FIND_DATAW fd;
	int nest = neststart;	//neststart refers to just after a /
	qboolean wild = false;
	char tmproot[MAX_OSPATH];
	char utf8[MAX_OSPATH];
	char file[MAX_OSPATH];

	for(;;)
	{
		while(match[nest] && match[nest] != '/')
		{
			if (match[nest] == '?' || match[nest] == '*')
				wild = true;
			nest++;
		}

		if (match[nest] == '/' && !wild)
		{
			nest = neststart = nest+1;
			wild = false;
		}
		else
			break;
	}
	if (match[nest] == '/')
	{
		char submatch[MAX_OSPATH];

		if (nest-neststart+1> MAX_OSPATH)
			return 1;
		memcpy(submatch, match+neststart, nest - neststart);
		submatch[nest - neststart] = 0;
		nest++;

		if (neststart+4 > MAX_OSPATH)
			return 1;
		memcpy(tmproot, match, neststart);
		strcpy(tmproot+neststart, "*.*");

		{
			wchar_t wroot[MAX_OSPATH];
			r = FindFirstFileW(widen(wroot, sizeof(wroot), tmproot), &fd);
		}
		strcpy(tmproot+neststart, "");
		if (r==(HANDLE)-1)
			return 1;
		go = true;
		do
		{
			narrowen(utf8, sizeof(utf8), fd.cFileName);
			if (*utf8 == '.');	//don't ever find files with a name starting with '.'
			else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)	//is a directory
			{
				if (wildcmp(submatch, utf8))
				{
					int newnest;
					if (strlen(tmproot) + strlen(utf8) + strlen(match+nest) + 2 < MAX_OSPATH)
					{
						Q_snprintfz(file, sizeof(file), "%s%s/", tmproot, utf8);
						newnest = strlen(file);
						strcpy(file+newnest, match+nest);
						go = Sys_EnumerateFiles_NT(file, matchstart, newnest, func, parm, spath);
					}
				}
			}
		} while(FindNextFileW(r, &fd) && go);
		FindClose(r);
	}
	else
	{
		const char *submatch = match + neststart;
		char tmproot[MAX_OSPATH];

		if (neststart+4 > MAX_OSPATH)
			return 1;
		memcpy(tmproot, match, neststart);
		strcpy(tmproot+neststart, "*.*");

		{
			wchar_t wroot[MAX_OSPATH];
			r = FindFirstFileW(widen(wroot, sizeof(wroot), tmproot), &fd);
		}
		strcpy(tmproot+neststart, "");
		if (r==(HANDLE)-1)
			return 1;
		go = true;
		do
		{
			narrowen(utf8, sizeof(utf8), fd.cFileName);
			if (*utf8 == '.')
				;	//don't ever find files with a name starting with '.' (includes .. and . directories, and unix hidden files)
			else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)	//is a directory
			{
				if (wildcmp(submatch, utf8))
				{
					if (strlen(tmproot+matchstart) + strlen(utf8) + 2 < MAX_OSPATH)
					{
						Q_snprintfz(file, sizeof(file), "%s%s/", tmproot+matchstart, utf8);
						go = func(file, qofs_Make(fd.nFileSizeLow, fd.nFileSizeHigh), Sys_FileTimeToTime(fd.ftLastWriteTime), parm, spath);
					}
				}
			}
			else
			{
				if (wildcmp(submatch, utf8))
				{
					if (strlen(tmproot+matchstart) + strlen(utf8) + 1 < MAX_OSPATH)
					{
						Q_snprintfz(file, sizeof(file), "%s%s", tmproot+matchstart, utf8);
						go = func(file, qofs_Make(fd.nFileSizeLow, fd.nFileSizeHigh), Sys_FileTimeToTime(fd.ftLastWriteTime), parm, spath);
					}
				}
			}
		} while(FindNextFileW(r, &fd) && go);
		FindClose(r);
	}
	return go;
}
int Sys_EnumerateFiles (const char *gpath, const char *match, int (QDECL *func)(const char *fname, qofs_t fsize, time_t mtime, void *parm, searchpathfuncs_t *spath), void *parm, searchpathfuncs_t *spath)
{
	char fullmatch[MAX_OSPATH];
	int start;
	if (!gpath)
		gpath = "";
	if (strlen(gpath) + strlen(match) + 2 > MAX_OSPATH)
		return 1;

	strcpy(fullmatch, gpath);
	start = strlen(fullmatch);
	if (start && fullmatch[start-1] != '/')
		fullmatch[start++] = '/';
	fullmatch[start] = 0;
	strcat(fullmatch, match);
	if (WinNT)
		return Sys_EnumerateFiles_NT(fullmatch, start, start, func, parm, spath);
	else
		return Sys_EnumerateFiles_9x(fullmatch, start, start, func, parm, spath);
}

//wide only. we let the windows api sort out the mess of file urls. system-wide consistancy.
qboolean Sys_ResolveFileURL(const char *inurl, int inlen, char *out, int outlen)
{
	char *cp;
	wchar_t wurl[MAX_PATH];
	wchar_t local[MAX_PATH];
	DWORD grr;
	static HRESULT (WINAPI *pPathCreateFromUrlW)(PCWSTR pszUrl, PWSTR pszPath, DWORD *pcchPath, DWORD dwFlags);
	if (!pPathCreateFromUrlW)
		pPathCreateFromUrlW = Sys_GetAddressForName(Sys_LoadLibrary("Shlwapi.dll", NULL), "PathCreateFromUrlW");
	if (!pPathCreateFromUrlW)
		return false;

	//need to make a copy, because we can't terminate the inurl easily.
	cp = malloc(inlen+1);
	memcpy(cp, inurl, inlen);
	cp[inlen] = 0;
	widen(wurl, sizeof(wurl), cp);
	free(cp);
	grr = sizeof(local)/sizeof(wchar_t);
	if (FAILED(pPathCreateFromUrlW(wurl, local, &grr, 0)))
		return false;
	narrowen(out, outlen, local);
	while(*out)
	{
		if (*out == '\\')
			*out = '/';
		out++;
	}
	return true;
}
/*
===============================================================================

SYSTEM IO

===============================================================================
*/

/*
================
Sys_MakeCodeWriteable
================
*/
#if 0
void Sys_MakeCodeWriteable (void *startaddr, unsigned long length)
{
	DWORD  flOldProtect;

//@@@ copy on write or just read-write?
	if (!VirtualProtect(startaddr, length, PAGE_EXECUTE_READWRITE, &flOldProtect))
	{
		char str[1024];

		FormatMessage(FORMAT_MESSAGE_FROM_SYSTEM,
						NULL,
						GetLastError(),
						MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
						str,
						sizeof(str),
						NULL);
		Sys_Error("Protection change failed!\nError %d: %s\n", (int)GetLastError(), str);
	}
}
#endif

void Sys_DoFileAssociations(int elevated, const char *scheme);
void Sys_Register_File_Associations_f(void)
{
	if (Cmd_IsInsecure())
		return;
	if (!Q_strcasecmp(Cmd_Argv(1), "quiet"))
		Sys_DoFileAssociations(2, fs_manifest->schemes);	//current user only.
	else
		Sys_DoFileAssociations(0, fs_manifest->schemes);	//user+machine(with elevation on failure)
}

static void QDECL Sys_Priority_Changed(cvar_t *var, char *oldval)
{
	HANDLE h = GetCurrentProcess();
	DWORD pc;

	if (var->ival >= 3)
		pc = REALTIME_PRIORITY_CLASS;
	else if (var->ival >= 2)
		pc = HIGH_PRIORITY_CLASS;
	else if (var->ival >= 1)
		pc = ABOVE_NORMAL_PRIORITY_CLASS;
	else if (var->ival >= 0)
		pc = NORMAL_PRIORITY_CLASS;
	else if (var->ival >= -1)
		pc = BELOW_NORMAL_PRIORITY_CLASS;
	else
		pc = IDLE_PRIORITY_CLASS;

	SetPriorityClass(h, pc);
}
static cvar_t sys_priority = CVARFCD("sys_highpriority", "0", CVAR_NOTFROMSERVER, Sys_Priority_Changed, "Controls the process priority");
static cvar_t sys_clocktype = CVARFCD("sys_clocktype", "", CVAR_NOTFROMSERVER, Sys_ClockType_Changed, "Controls which system clock to base timings from.\n0: auto\n1: timeGetTime (low precision).\n2: QueryPerformanceCounter (may drift, desync between cpu cores, or run fast with longer uptimes depending on cpu(s) and windows version).\n3: QueryPerformanceCounter-with-force-affinity (shouldn't drift, but may result in less cpu time available).");
static cvar_t sys_clockprecision = CVARFCD("sys_clockprecision", "1", CVAR_NOTFROMSERVER, Sys_ClockPrecision_Changed, "Attempts to control windows' interrupt interval, in milliseconds. This can cause windows to give better clock precision and shorter waits, but also more overhead from process rescheduling.");
static void Sys_FramePacing_Changed(cvar_t *var, char *oldval);
static cvar_t sys_framepacing = CVARFCD("sys_framepacing", "5", CVAR_NOTFROMSERVER, Sys_FramePacing_Changed, "Smoother frame timing when you cap your FPS. 0 off, 1-3 more precise timing, 4-5 also hold frames for an even rhythm (5 keeps latency low; on Vulkan 4 acts as 3).");
//nettest: how deep the sys_framepacing 4 GPU drain reaches back.  The original behaviour was
//"fence this frame, then immediately wait on it", which forbids frame N's GPU work from
//overlapping frame N+1's CPU work.  Measured on fy_killzone that cost 623us/frame -- 22% of the
//whole frame, 361->481 fps -- while the GPU still had headroom (r_renderscale 2 vs 1 was 14.7us
//with the drain off).  Waiting on the PREVIOUS frame's fence bounds queue depth just as well,
//so the paced flip is still the real present, but the pipeline keeps its overlap.
static cvar_t sys_framepacing_quantile = CVARFD("sys_framepacing_quantile", "100", CVAR_NOTFROMSERVER, "Mode 5 pacing: how cautiously to start each frame, as a percent of recent frame times. 100 is safest; lower means less delay but more late frames.");
static cvar_t sys_framepacing_drain = CVARFD("sys_framepacing_drain", "2", CVAR_NOTFROMSERVER,
	"How far back the GPU drain of sys_framepacing 4 and 5 waits before the paced flip. 0: no drain (fastest, but the swap can sit behind a deep GPU queue and the cadence sawtooths). 1: drain THIS frame -- the original behaviour; flattest cadence, but it serialises CPU and GPU and costs ~a fifth of the frame. 2: drain the PREVIOUS frame (default) -- caps queue depth at one frame while keeping CPU/GPU overlap. 3: drain two frames back -- looser still, more latency, least stall. Only used by sys_framepacing 4, and 5 while capped, on OpenGL.");
//FTESurf Patch 2234: uncapped (cl_maxfps 0) nothing bounded the GPU queue, so frames piled up 30-90 ms deep (Patch 2218's
//surf_fairy stall): input lag, and the desktop compositor waited behind them ("the whole system lags", Lex)
static cvar_t sys_framepacing_uncapped = CVARFD("sys_framepacing_uncapped", "1", CVAR_NOTFROMSERVER, "With no FPS cap, stop frames piling up behind the graphics card. 1 on (less input lag), 0 off.");
void Sys_FramePacedWait(double seconds);
static void Sys_FramePacing_Stats_f(void);
static void Sys_FrameTimes_f(void);
static void Sys_FramePacing_Init(void);
/*
================
Sys_Init
================
*/
void Sys_Init (void)
{
//	LARGE_INTEGER	PerformanceFreq;
//	unsigned int	lowpart, highpart;

	Sys_QueryDesktopParameters();

	Cvar_Register(&sys_priority, "System vars");

	Cvar_Register(&sys_clocktype, "System vars");
	Cvar_Register(&sys_clockprecision, "System vars");
	Cvar_Register(&sys_framepacing, "System vars");
	Cvar_Register(&sys_framepacing_drain, "System vars");
	Cvar_Register(&sys_framepacing_uncapped, "System vars");	//FTESurf Patch 2234
	Cvar_Register(&sys_framepacing_quantile, "System vars");	//FTESurf Patch 1413
	Cmd_AddCommandD("sys_framepacing_stats", Sys_FramePacing_Stats_f,
		"Reports what sys_framepacing is actually doing: current mode, acquired timer resolution, waitable-timer tier, DXGI handle availability, and wait-accuracy stats over the last 128 frames. Use this to verify non-zero modes have any effect.");
	Cmd_AddCommandD("frametimes", Sys_FrameTimes_f,
		"Frame pacing since the last time you ran it: average fps, 1% low, percentiles of the present-to-present interval, and when the slow frames were. Run it once, play, run it again. OpenGL on Windows.");
#ifndef SERVERONLY
	Cvar_Register(&sys_disableWinKeys, "System vars");
	Cvar_Register(&sys_disableTaskSwitch, "System vars");
	Cmd_AddCommandD("sys_register_file_associations", Sys_Register_File_Associations_f, "Register FTE as the system handler for .bsp .mvd .qwd .dem files. Also register the URL protocol. This command will probably trigger a UAC prompt in Windows Vista and up. Deny it for current-user-only asociations (will also prevent listing in windows' 'default programs' ui due to microsoft bugs/limitations).");

#ifdef QUAKESPYAPI
#ifndef CLIENTONLY
	if (!isDedicated && !COM_CheckParm("-nomutex"))
#else
	if (!COM_CheckParm("-nomutex"))	//we need to create a mutex to allow gamespy to realise that we're running, but it might not be desired as it prevents other clients from running too.
#endif
	{
		// allocate a named semaphore on the client so the
		// front end can tell if it is alive

		// mutex will fail if semephore already exists
		qwclsemaphore = CreateMutex(
			NULL,         // Security attributes
			0,            // owner
			"qwcl"); // Semaphore name
	//	if (!qwclsemaphore)
	//		Sys_Error ("QWCL is already running on this system");
		CloseHandle (qwclsemaphore);

		qwclsemaphore = CreateSemaphore(
			NULL,         // Security attributes
			0,            // Initial count
			1,            // Maximum count
			"qwcl"); // Semaphore name
	}
#endif
#endif

	Sys_InitClock();

#if _MSC_VER >= 1600 //msvc2010 runtime does not work on 9x any more. get rid of the deprecation warnings in later versions.
	WinNT = true;

	qwinvermaj = 6;	//Hack: assume 6.2 (aka win8). this will block 16bit colour depths.
	qwinvermin = 2;
#else
	{
		OSVERSIONINFO	vinfo;
		vinfo.dwOSVersionInfoSize = sizeof(vinfo);
		if (!GetVersionEx (&vinfo))
			Sys_Error ("Couldn't get OS info");

		if ((vinfo.dwMajorVersion < 4) ||
			(vinfo.dwPlatformId == VER_PLATFORM_WIN32s))
		{
			Sys_Error (FULLENGINENAME " requires at least Win95 or NT 4.0");
		}

		if (vinfo.dwPlatformId == VER_PLATFORM_WIN32_NT)
			WinNT = true;
		else
			WinNT = false;

		qwinvermaj = vinfo.dwMajorVersion;
		qwinvermin = vinfo.dwMinorVersion;
	}
#endif
}


void Sys_Shutdown(void)
{
	int i;
	if (tevent)
		CloseHandle (tevent);
	tevent = NULL;

	if (qwclsemaphore)
		CloseHandle (qwclsemaphore);
	qwclsemaphore = NULL;

	for (i = 0; i < MAX_NUM_ARGVS; i++)
	{
		if (!sys_argv[i])
			break;
		free(sys_argv[i]);
		sys_argv[i] = NULL;
	}
}

void VARGS Sys_Error (const char *error, ...)
{
	va_list		argptr;
	char		text[1024];
//	DWORD		dummy;

 	va_start (argptr, error);
	vsnprintf (text, sizeof(text), error, argptr);
	va_end (argptr);

	Log_Fatal(text);	//FTESurf Patch 1417
	COM_WorkerAbort(text);

#ifndef SERVERONLY
	SetHookState(false);
	Host_Shutdown ();
#else
	SV_Shutdown();
#endif

	{
		wchar_t		wtext[1024];
		widen(wtext, sizeof(wtext), text);
		MessageBoxW(NULL, wtext, L"Error", 0);
	}

#ifndef SERVERONLY
	CloseHandle (qwclsemaphore);
	SetHookState(false);
#endif

	TL_Shutdown();

#ifdef USE_MSVCRT_DEBUG
	if (_CrtDumpMemoryLeaks())
		OutputDebugStringA("Leaks detected\n");
#endif

	exit (EXIT_FAILURE);
}

void VARGS Sys_Printf (char *fmt, ...)
{
	va_list		argptr;
	char		text[4096];
	DWORD		dummy;

	conchar_t msg[4096], *end, *in;
	wchar_t wide[4096], *out;
	int wlen;

	if (!houtput && !debugout && !SSV_IsSubServer())
		return;

	va_start (argptr,fmt);
	vsnprintf (text, sizeof(text), fmt, argptr);
	va_end (argptr);

#ifdef SUBSERVERS
	if (SSV_IsSubServer())
	{
		SSV_PrintToMaster(text);
		return;
	}
#endif

	end = COM_ParseFunString(CON_WHITEMASK, text, msg, sizeof(msg), false);
	out = wide;
	in = msg;
	wlen = 0;
	for (in = msg; in < end && wlen+3 < countof(wide); )
	{
		unsigned int flags, cp;
		in = Font_Decode(in, &flags, &cp);
		if (!(flags & CON_HIDDEN))
		{
			cp = COM_DeQuake(cp);
			if (cp > 0xffff)
			{
				cp -= 0x10000;
				*out++ = 0xD800 | (cp>>10);
				*out++ = 0xDC00 | (cp&0x3ff);
				wlen += 2;
			}
			else
			{
				*out++ = cp;
				wlen++;
			}
		}
	}
	*out = 0;

	if (debugout)
		OutputDebugStringW(wide);
	if (houtput)
	{
		if (WinNT)
			WriteConsoleW(houtput, wide, wlen, &dummy, NULL);
		else
		{
			//win95 doesn't support wide chars *sigh*. blank consoles suck. this conversion might loose stuff if the multibytes are too long.
			WriteConsole(houtput, text, WideCharToMultiByte(CP_ACP, 0, wide, wlen, text, sizeof(text), NULL, NULL), &dummy, NULL);
		}
	}
}

static unsigned int sys_interrupt_freq;
static void Sys_ClockPrecision_Changed(cvar_t *var, char *oldval)
{
	if (sys_interrupt_freq)
		timeEndPeriod(sys_interrupt_freq);
	sys_interrupt_freq = 0;

	if (var && var->ival > 0)
	{
		sys_interrupt_freq = var->ival;
		if (TIMERR_NOERROR != timeBeginPeriod(sys_interrupt_freq) && oldval)
			Con_Printf(CON_ERROR"%s: timeBeginPeriod(%u) failed.\n", var->name, sys_interrupt_freq);
	}
}

/*
==================================================================
 SpecialK-style frame pacing layer.

 The engine limiter (CL_FilterTime + Host_Frame's oldrealtime carry)
 already decides WHEN each frame is due and is drift-free; this layer
 only makes the WAIT land on that target precisely.

 Mode 0 = vanilla FTE (original Sys_Sleep).
 Mode 1 = NtSetTimerResolution (~0.5ms) + high-res waitable timer for
          the bulk of the wait, then a YieldProcessor() spin for the
          final sub-millisecond sliver.  Works on every renderer.
 Mode 2 = (1) + the DXGI frame-latency waitable-object wait on D3D11
          (handle from D3D11_GetFrameLatencyWaitHandle); identical to
          mode 1 on OpenGL/Vulkan.
 Mode 3 = (2) + the absolute-grid anchor: the limiter aims each frame at
          a fixed time grid (base + N/fps) via Sys_FramePaceAnchorDelay()
          instead of relative-to-last-frame, shedding the limiter's small
          residual phase drift.  The anchor is pure timing, so it works on
          every renderer (the DXGI part of mode 2 is still D3D11-only).
 Mode 4 = present-pacing (SpecialK-style).  Modes 1-3 pace the frame START,
          so render-time variance leaks into the PRESENT (what a VRR display
          follows).  Mode 4 instead renders frames ASAP and HOLDS the swap to
          a fixed grid via Sys_FramePacePresent() (hooked before the renderer's
          buffer swap), so the present cadence is flat -- at ~one frame more
          latency than mode 3.  OpenGL only for now (hook is in gl_screen.c).
 Mode 5 = predictive present pacing (FTESurf Patch 1413): see the block over
          Sys_FramePacePredictActive.

 Cvar live-toggleable.  All Windows APIs resolved via GetProcAddress
 so the binary still loads on pre-Win10-1803.
==================================================================
*/
extern cvar_t cl_maxfps;
#ifdef D3D11QUAKE
extern HANDLE D3D11_GetFrameLatencyWaitHandle(void);
#endif
#ifdef GLQUAKE
extern int GLVID_FramePaceDrainPath(void);	//nettest: sys_framepacing 4 GPU-drain path — 1=ARB_sync fence, 2=glFinish fallback
#endif

/* ntdll.dll signatures */
typedef LONG (NTAPI *NtSetTimerResolution_pfn)(ULONG DesiredResolution, BOOLEAN SetResolution, PULONG CurrentResolution);
typedef LONG (NTAPI *NtQueryTimerResolution_pfn)(PULONG MinimumResolution, PULONG MaximumResolution, PULONG CurrentResolution);

static NtSetTimerResolution_pfn   pNtSetTimerResolution   = NULL;
static NtQueryTimerResolution_pfn pNtQueryTimerResolution = NULL;

/* CreateWaitableTimerExW signature (kernel32, Vista+; the flag
 * CREATE_WAITABLE_TIMER_HIGH_RESOLUTION = 0x2 is Win10 1803+) */
typedef HANDLE (WINAPI *CreateWaitableTimerExW_pfn)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
static CreateWaitableTimerExW_pfn pCreateWaitableTimerExW = NULL;

/* Bookkeeping for the wait path */
static HANDLE   g_pace_timer         = NULL;
static int      g_pace_timer_highres = 0;
static double   g_pace_timer_res_s   = 0.001;   /* effective scheduler tick */
static int      g_pace_inited        = 0;
static double   g_pace_next_sanitize = 0;

/* Mode-3 absolute-grid anchor state (renderer-agnostic, pure timing). */
static double   g_anchor_base = 0;   /* engine-realtime of grid slot 0 */
static double   g_anchor_tpf  = 0;   /* seconds-per-frame the grid was built for */

/* Diagnostic ring: wait-error samples in microseconds.  Each call to
 * Sys_FramePacedWait records (actual_elapsed - requested_wait), so
 * positive = we overshot, negative = returned early.  A vanilla Sleep
 * at default 15.6ms scheduler tick shows ±15000us spread; a working
 * high-res hybrid should show ±50us.  Exposed via the
 * sys_framepacing_stats console command. */
#define PACE_ERR_RING 128
static double g_pace_err_ring[PACE_ERR_RING];
static int    g_pace_err_head  = 0;
static int    g_pace_err_count = 0;
static double g_pace_last_req_s  = 0;
static double g_pace_last_err_us = 0;
static int    g_pace_last_path   = 0;  /* 0=sleep, 1=timer+spin, 2=spin-only */

/* Diagnostic ring: PRESENT cadence — the actual present-to-present interval (seconds),
 * sampled once per swap by Sys_FramePace_RecordPresent.  This is the real VRR-smoothness
 * metric: low jitter == a flat cadence the display can follow.  Modes 0-3 pace the frame
 * START so render variance leaks in here; mode 4 holds the swap to a grid so it stays flat. */
static double g_present_ring[PACE_ERR_RING];
static int    g_present_head   = 0;
static int    g_present_count  = 0;
static double g_last_present_t = 0, g_prev_present_t = 0;

// FTESurf Patch 758: every present interval since the last `frametimes`, so a 1% low
// covers a whole run (the ring above holds 128 swaps). 2^18 frames is ~9 min at 500 fps.
#define FT_MAX (1<<18)
static float  g_ft_ms[FT_MAX];
static float  g_ft_at[FT_MAX];	// seconds since the window opened
static int    g_ft_count;
static int    g_ft_lost;	// frames after the window filled
static double g_ft_start;

static void Sys_FramePacing_Init(void)
{
	HMODULE ntdll;
	HMODULE k32;
	ULONG minres = 0, maxres = 0, curres = 0;

	if (g_pace_inited)
		return;
	g_pace_inited = 1;

	ntdll = GetModuleHandleA("ntdll.dll");
	if (ntdll)
	{
		pNtSetTimerResolution   = (NtSetTimerResolution_pfn)  (void*)GetProcAddress(ntdll, "NtSetTimerResolution");
		pNtQueryTimerResolution = (NtQueryTimerResolution_pfn)(void*)GetProcAddress(ntdll, "NtQueryTimerResolution");
	}

	k32 = GetModuleHandleA("kernel32.dll");
	if (k32)
		pCreateWaitableTimerExW = (CreateWaitableTimerExW_pfn)(void*)GetProcAddress(k32, "CreateWaitableTimerExW");

	/* Create the waitable timer we re-use across frames.  Flags:
	 * 0x1 = CREATE_WAITABLE_TIMER_MANUAL_RESET (we don't use; 0 = auto)
	 * 0x2 = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION (Win10 1803+)
	 * TIMER_ALL_ACCESS = 0x1F0003. */
	if (pCreateWaitableTimerExW)
	{
		g_pace_timer = pCreateWaitableTimerExW(NULL, NULL, 0x2 /*HIGH_RES*/, 0x1F0003);
		if (g_pace_timer)
			g_pace_timer_highres = 1;
	}
	if (!g_pace_timer)
		g_pace_timer = CreateWaitableTimer(NULL, FALSE, NULL);

	/* Ask the kernel for its best timer resolution and latch it. */
	if (pNtQueryTimerResolution && pNtSetTimerResolution)
	{
		pNtQueryTimerResolution(&minres, &maxres, &curres);
		/* maxres is the finest available (smallest value), in 100ns units. */
		if (maxres > 0)
		{
			pNtSetTimerResolution(maxres, TRUE, &curres);
			g_pace_timer_res_s = curres * 1e-7; /* 100ns units -> seconds */
		}
	}
	else if (sys_interrupt_freq > 0)
	{
		g_pace_timer_res_s = sys_interrupt_freq * 1e-3;
	}
	if (g_pace_timer_res_s <= 0 || g_pace_timer_res_s > 0.016)
		g_pace_timer_res_s = 0.001;

	Con_DPrintf("sys_framepacing: %s timer (%.2fms), %s\n",
		g_pace_timer_highres ? "high-res waitable" : "basic waitable",
		g_pace_timer_res_s * 1000.0,
		g_pace_timer ? "ready" : "unavailable");
}

/* Periodically re-apply the timer resolution; other processes (including
 * Windows itself on some versions) can quietly lower it.  Called from the
 * wait path, not per-frame, to avoid overhead. */
static void Sys_FramePacing_SanitizeRes(void)
{
	ULONG curres = 0;
	double now;
	if (!pNtSetTimerResolution)
		return;
	now = Sys_DoubleTime();
	if (now < g_pace_next_sanitize)
		return;
	g_pace_next_sanitize = now + 2.0;  /* every 2 seconds */
	pNtSetTimerResolution(1, TRUE, &curres);               /* push to max */
	pNtSetTimerResolution(5000, TRUE, &curres);            /* ~0.5ms */
	if (curres > 0)
		g_pace_timer_res_s = curres * 1e-7;
}

/* Accurate paced wait: a high-res waitable-timer sleep for the bulk of the
 * interval, then a tight spin for the final microseconds, and (mode >= 2) a
 * piggy-back on the DXGI frame-latency waitable object when the D3D11 renderer
 * has one exposed.  Returns with wall clock >= (start + seconds).  The engine
 * limiter supplies the drift-corrected `seconds`. */
void Sys_FramePacedWait(double seconds)
{
	double start = Sys_DoubleTime();
	double target;
	double actual;
	int    mode = sys_framepacing.ival;
	int    took_timer = 0;

	g_pace_last_req_s = seconds;

	/* Mode 0 or pathological inputs: behave exactly like vanilla. */
	if (mode <= 0 || seconds <= 0)
	{
		if (seconds > 0)
			Sleep((DWORD)(seconds * 1000.0));
		actual = Sys_DoubleTime() - start;
		g_pace_last_err_us = (actual - seconds) * 1e6;
		g_pace_last_path   = 0;
		g_pace_err_ring[g_pace_err_head] = g_pace_last_err_us;
		g_pace_err_head = (g_pace_err_head + 1) % PACE_ERR_RING;
		if (g_pace_err_count < PACE_ERR_RING) g_pace_err_count++;
		return;
	}

	if (!g_pace_inited)
		Sys_FramePacing_Init();
	Sys_FramePacing_SanitizeRes();

	/* The engine limiter already computed how long to wait and carries any
	 * sub-frame remainder itself, so we just need to land on that target. */
	target = start + seconds;

	/* Bulk wait: kernel timer for most of the interval; leave a small
	 * tail for the spin so the OS scheduler jitter is absorbed. */
	if (g_pace_timer)
	{
		double to_wait;
		for (;;)
		{
			double now = Sys_DoubleTime();
			LARGE_INTEGER due;
			HANDLE waits[2];
			DWORD  nwaits = 0;
			DWORD  wait_ms;

			to_wait = target - now;
			if (to_wait <= g_pace_timer_res_s * 2.875)
				break; /* short enough to fall into the spin phase */

			/* Negative due = relative time in 100ns units.  Undershoot by
			 * ~1.125x the timer resolution (SpecialK's fSwapWaitRatio) so the
			 * spin tail, not the timer, is what lands us on target. */
			due.QuadPart = -(LONGLONG)((to_wait - g_pace_timer_res_s * 1.125) * 10000000.0);
			if (due.QuadPart >= 0)
				break;
			if (!SetWaitableTimer(g_pace_timer, &due, 0, NULL, NULL, FALSE))
				break;	/* couldn't arm the timer; fall through to the spin */
			took_timer = 1;
			waits[nwaits++] = g_pace_timer;
#ifdef D3D11QUAKE
			if (mode >= 2)
			{
				HANDLE hsw = D3D11_GetFrameLatencyWaitHandle();
				if (hsw)
					waits[nwaits++] = hsw;
			}
#endif
			wait_ms = (DWORD)((to_wait - g_pace_timer_res_s * 1.125) * 1000.0) + 1;
			if (nwaits > 1)
				WaitForMultipleObjects(nwaits, waits, FALSE, wait_ms);
			else
				WaitForSingleObject(waits[0], wait_ms);
			break;
		}
	}

	/* Spin out the final sub-millisecond sliver for precise wake. */
	/* Spin all the way to the boundary (not a margin short): the engine limiter
	 * only renders once realtime reaches it, so landing early just makes it
	 * busy-loop the remainder in tiny waits that flood the pacing stats. */
	while (Sys_DoubleTime() < target)
		YieldProcessor();

	/* Record wait error for sys_framepacing_stats. */
	actual = Sys_DoubleTime() - start;
	g_pace_last_err_us = (actual - seconds) * 1e6;
	g_pace_last_path   = took_timer ? 1 : 2;
	g_pace_err_ring[g_pace_err_head] = g_pace_last_err_us;
	g_pace_err_head = (g_pace_err_head + 1) % PACE_ERR_RING;
	if (g_pace_err_count < PACE_ERR_RING) g_pace_err_count++;
}

/* Reported to the engine frame limiter (cl_main.c Host_Frame) so it yields the
 * remaining frame time to the paced wait whenever pacing is enabled, regardless
 * of cl_yieldcpu. */
qboolean Sys_FramePacingActive(void)
{
	return sys_framepacing.ival > 0;
}

/* Mode 3 only: the absolute-grid anchor.  The engine limiter's target drifts
 * relative to wall-clock (it carries a bounded sub-frame remainder); this pins
 * each frame to a fixed grid at base + N/fps so that small bias can't
 * accumulate.  Renderer-agnostic: pure QPC-time math, no D3D/DXGI. */
qboolean Sys_FramePacingAnchor(void)
{
	/* mode 3 always; mode 4 too when present-pacing can't run (non-GL) so it cleanly
	 * degrades to the frame-START grid anchor instead of doing nothing. */
	return sys_framepacing.ival == 3 || (sys_framepacing.ival == 4 && qrenderer != QR_OPENGL);
}

/* Returns how long to wait (seconds, in the engine's realtime base) so the next
 * frame lands on the absolute grid.  `tpf` is the seconds-per-frame the caller
 * (Host_Frame) computes to match the engine limiter's own frame-due threshold;
 * `now`/`frameref` are Host_Frame's realtime/oldrealtime.  Snaps the last frame
 * to its nearest grid slot and aims one slot past it, so repeated calls within a
 * frame converge instead of jumping (a long stall just drops to the next slot). */
double Sys_FramePaceAnchorDelay(double tpf, double now, double frameref)
{
	double slot, target;
	if (tpf <= 0)
		return 0;
	/* (re)establish the grid on first use / interval change, and re-anchor every
	 * few minutes so double precision can't accumulate visible error. */
	if (tpf != g_anchor_tpf || g_anchor_base <= 0 || (frameref - g_anchor_base) > 600.0)
	{
		g_anchor_base = frameref;
		g_anchor_tpf  = tpf;
	}
	slot   = floor((frameref - g_anchor_base) / tpf + 0.5);	/* nearest slot to last frame */
	target = g_anchor_base + (slot + 1.0) * tpf;				/* one slot past it */
	return (target > now) ? (target - now) : 0;
}

/* Mode 4 only: present-pacing (the SpecialK approach).  Modes 1-3 pace the frame
 * START, so render-time variance leaks into the PRESENT (what a VRR display
 * follows) as jitter.  Mode 4 instead lets frames render as soon as the previous
 * flip completes and HOLDS the buffer swap to a fixed time grid -- absorbing
 * render variance for a flat present cadence, at the cost of ~one frame of
 * latency vs mode 3's present-ASAP.  Renderer-agnostic timing; hooked from the
 * renderer just before the swap (GL: gl_screen.c). */
static double g_present_base     = 0;	/* QPC-time of present grid slot 0 */
static double g_present_interval = 0;	/* seconds per present the grid was built for */

/* nettest: drain depth for the GL present pacer.  0 = none, 1 = this frame (legacy full
 * serialisation), 2 = previous frame, 3 = two frames back.  See sys_framepacing_drain. */
int Sys_FramePaceDrainDepth(void)
{
	int d = sys_framepacing_drain.ival;
	if (d < 0) d = 0;
	if (d > 3) d = 3;
	return d;
}

qboolean Sys_FramePacePresentActive(void)
{
	/* present-pacing only exists in the GL swap hook (gl_screen.c); off-GL, mode 4
	 * falls back to the mode-3 frame-START anchor (see Sys_FramePacingAnchor). */
	return sys_framepacing.ival == 4 && qrenderer == QR_OPENGL;
}

/*FTESurf Patch 1413: mode 5, predictive present pacing. Mode 4 renders as soon as the last flip is done and
  holds the swap to the grid: a flat cadence, but input is read about a frame early and a frame that misses its
  slot waits a whole one (bhop_ceaseless save 35, cl_maxfps 100: p99.9 19.7 ms). Mode 5 starts each frame its
  predicted render time before its slot -- sys_framepacing_quantile of the last 64 render times plus 0.5 ms --
  and holds the swap to that slot only: an early frame waits, a late one presents at once. Render time is frame
  start to just before the hold, after the drain (so it includes the GPU's backlog). An on-time frame's successor
  aims one slot on; a late one's aims at the slot after its present. With vid_vsync on, or while the swap itself
  blocks (driver-forced vsync: median of the last 32 over SWAP_BLOCKS), mode 5 stands aside for the mode-2 limiter:
  holding to a grid vsync does not share drops frames in runs (simulated: 25 at 30 fps, cap 60 on 59.94 Hz). The
  swap test is not demonstrated: windowed on the PC's rig, vid_vsync 1 did not block the swap (p50 0.25 ms).*/
#define PRED_RING 64
#define SWAP_RING 32
#define SWAP_BLOCKS 0.001
static double g_pred_ring[PRED_RING];
static int g_pred_head, g_pred_count;
static double g_pred_start, g_pred_target;	/* the frame in flight: its start and the slot it aims at (0: none) */
static double g_pred_laststart;				/* the last frame mode 5 started */
static double g_pred_ontime;				/* the slot the last frame presented on time for (0: it was late) */
static qboolean g_pred_stale;				/* a frame mode 5 started never reached the swap hook (loading) */
static double g_swap_ring[SWAP_RING];
static int g_swap_head, g_swap_count;
static qboolean g_swap_blocks;
#ifdef VKQUAKE
extern qboolean VK_FramePaceable(void);	//FTESurf Patch 2853: vk_init.c
#endif
/* cl_main.c's limiter: mode 5 plans this frame's start */
qboolean Sys_FramePacePredictActive(void)
{
	extern cvar_t vid_vsync;
#ifdef VKQUAKE
	if (qrenderer == QR_VULKAN)	//FTESurf Patch 2853
		return sys_framepacing.ival == 5 && !vid_vsync.value && !g_swap_blocks && VK_FramePaceable();
#endif
	return sys_framepacing.ival == 5 && qrenderer == QR_OPENGL && !vid_vsync.value && !g_swap_blocks;
}
/* gl_screen.c's drain gate: mode 4, or a frame mode 5 started */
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
	double s[PRED_RING];
	int k;
	if (count <= 0)
		return 0;
	count = min(count, PRED_RING);
	memcpy(s, ring, sizeof(*s) * count);
	qsort(s, count, sizeof(*s), Sys_FramePace_CmpD);
	k = (int)(count * q);
	return s[bound(0, k, count - 1)];
}
static double Sys_FramePacePredicted(void)
{
	return Sys_FramePace_Quantile(g_pred_ring, g_pred_count, bound(0, sys_framepacing_quantile.value, 100) / 100.0);
}
/* How long the limiter should still wait (seconds) before this frame starts; 0 = start now. */
double Sys_FramePacePredictDelay(double fps)
{
	double now = Sys_DoubleTime(), interval, target, start;
	if (fps <= 0)
	{	/* cl_main.c: the old limiter starts this frame; a mode-5 start that never presented is dropped */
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
	{	/* the frame started last never reached the swap hook; plain starts until one does */
		g_pred_start  = 0;
		g_pred_stale  = true;
		g_pred_ontime = 0;
	}
	if (g_pred_stale || g_last_present_t <= g_present_base || now - g_last_present_t > 0.25)
	{	/* nothing to plan from (loading, just switched on, a re-base, minimised): plain interval starts aimed at
		 * the next slot, so the plan never chases a slot that moves with the clock */
		if (g_pred_laststart > 0 && now >= g_pred_laststart && now - g_pred_laststart < interval)
			return interval - (now - g_pred_laststart);
		target = g_present_base + (floor((now - g_present_base) / interval) + 1.0) * interval;
	}
	else
	{
		if (g_pred_ontime > 0)
			target = g_pred_ontime + interval;
		else	/* +0.05: a present a hair before its slot (the wait's precision) is not taken for the slot before */
			target = g_present_base + (floor((g_last_present_t - g_present_base) / interval + 0.05) + 1.0) * interval;
		start = target - Sys_FramePacePredicted() - 0.0005;
		if (start > now)
			return start - now;
	}
	g_pred_start = g_pred_laststart = now;
	g_pred_target = target;
	return 0;
}

/* P2368: GL owns the hold, so the late composite can finish on this deadline. */
double Sys_FramePacePresentTarget(void)
{
	double fps = CL_MaxFPSFloor(cl_maxfps.value);	//FTESurf Patch 1472: Host_Frame's cap
	double now, slot, target = 0;
	if (sys_framepacing.ival == 5)
	{	/* FTESurf Patch 1413: record the render time of a frame mode 5 started, then hold it to its slot if early */
		g_pred_stale = false;
		g_pred_ontime = 0;
		if (g_pred_start > 0)
		{
			now = Sys_DoubleTime();
			g_pred_ring[g_pred_head] = min(now - g_pred_start, g_present_interval);	/* longer cannot be planned for */
			g_pred_head = (g_pred_head + 1) % PRED_RING;
			if (g_pred_count < PRED_RING)
				g_pred_count++;
			target = g_pred_target;
			if (target >= now)
				g_pred_ontime = target;
			g_pred_start = 0;
		}
		return target;
	}
	if (sys_framepacing.ival != 4 || fps <= 0)
		return 0;	/* not in present mode, or uncapped -> swap immediately */
	now = Sys_DoubleTime();
	if ((1.0 / fps) != g_present_interval || g_present_base <= 0 || (now - g_present_base) > 600.0)
	{
		g_present_base     = now;
		g_present_interval = 1.0 / fps;
	}
	slot   = floor((now - g_present_base) / g_present_interval) + 1.0;	/* next slot after now */
	return g_present_base + slot * g_present_interval;
}

/* Called once per frame from the renderer right after the buffer swap, to sample the
 * actual present-to-present interval for sys_framepacing_stats — the real VRR-cadence
 * metric (independent of which pacing mode is active).  Renderer-agnostic timing. */
void Sys_FramePace_Planned(double when)	//FTESurf Patch 2853: Vulkan presents on another thread. When this frame's is due, for the next plan
{
	g_last_present_t = when;
}
void Sys_FramePace_RecordPresent(double swapstart, double now)
{
	if (g_prev_present_t > 0)
	{
		g_present_ring[g_present_head] = now - g_prev_present_t;
		g_present_head = (g_present_head + 1) % PACE_ERR_RING;
		if (g_present_count < PACE_ERR_RING) g_present_count++;
		if (!g_ft_start)
			g_ft_start = g_prev_present_t;
		if (g_ft_count < FT_MAX)
		{
			g_ft_ms[g_ft_count] = (now - g_prev_present_t) * 1000;
			g_ft_at[g_ft_count] = now - g_ft_start;
			g_ft_count++;
		}
		else
			g_ft_lost++;
	}
	g_prev_present_t = now;
	if (qrenderer != QR_VULKAN)
		g_last_present_t = now;
	if (swapstart > 0 && now >= swapstart)
	{	/* FTESurf Patch 1413: how long the swap itself blocked; mode 5 stands aside while it does */
		g_swap_ring[g_swap_head] = now - swapstart;
		g_swap_head = (g_swap_head + 1) % SWAP_RING;
		if (g_swap_count < SWAP_RING)
			g_swap_count++;
		if (sys_framepacing.ival == 5)
			g_swap_blocks = g_swap_count >= SWAP_RING / 2 && Sys_FramePace_Quantile(g_swap_ring, g_swap_count, 0.5) > SWAP_BLOCKS;
	}
}

static int QDECL Sys_FrameTimes_Cmp(const void *a, const void *b)
{
	float x = *(const float *)a, y = *(const float *)b;
	return (x > y) - (x < y);
}

// Prints the window since the last call, then opens a new one.
static void Sys_FrameTimes_f(void)
{
	int n = g_ft_count, lost = g_ft_lost, i, k, spikes = 0, shown = 0;
	float *s, med, lim;
	double sum = 0, worst = 0;
	char line[1024];

	g_ft_count = 0;
	g_ft_lost = 0;
	g_ft_start = 0;
	if (n < 100)
	{
		Con_Printf("frametimes: new window open (%i frames in the last); play, then run it again\n", n);
		return;
	}
	s = BZ_Malloc(n * sizeof(*s));
	memcpy(s, g_ft_ms, n * sizeof(*s));
	qsort(s, n, sizeof(*s), Sys_FrameTimes_Cmp);
	for (i = 0; i < n; i++)
		sum += s[i];
	k = max(1, n / 100);
	for (i = n - k; i < n; i++)
		worst += s[i];
	med = s[n / 2];
	Con_Printf("frametimes: %i frames in %.1f s, avg %.0f fps, 1%% low %.0f fps\n", n, sum / 1000, n * 1000 / sum, k * 1000 / worst);
	Con_Printf("  ms: p50 %.2f  p99 %.2f  p99.9 %.2f  max %.2f\n", med, s[min(n - 1, (int)(n * 0.99))], s[min(n - 1, (int)(n * 0.999))], s[n - 1]);
	if (lost)
		Con_Printf("  the window filled at %i frames; the %i after it are not counted\n", n, lost);
	BZ_Free(s);

	// Spikes in time order, so a period shows.
	lim = max(med * 2, med + 2);
	*line = 0;
	for (i = 0; i < n; i++)
	{
		if (g_ft_ms[i] < lim)
			continue;
		spikes++;
		if (shown < 40)
		{
			Q_strncatz(line, va(" %.2f(%.1f)", g_ft_at[i], g_ft_ms[i]), sizeof(line));
			shown++;
		}
	}
	Con_Printf("  %i frames over %.1f ms; at s(ms):%s%s\n", spikes, lim, line, spikes > shown ? " ..." : "");
}

/* Called when sys_framepacing changes.  Force-init the subsystem so the
 * stats command shows accurate state without waiting for a frame, and
 * clear the wait-error ring so only samples from the new mode show. */
static void Sys_FramePacing_Changed(cvar_t *var, char *oldval)
{
	int mode = var ? var->ival : 0;
	int i;
	g_pace_err_head  = 0;
	g_pace_err_count = 0;
	for (i = 0; i < PACE_ERR_RING; i++) g_pace_err_ring[i] = 0;
	g_present_head = 0;	/* restart present-cadence sampling so stats reflect the new mode */
	g_present_count = 0;
	g_last_present_t = g_prev_present_t = 0;
	g_anchor_base = 0;	/* re-establish the mode-3 grid on next use */
	g_anchor_tpf  = 0;
	g_pred_count = g_pred_head = 0;	/* FTESurf Patch 1413: mode 5 relearns its render time */
	g_pred_start = g_pred_target = g_pred_laststart = g_pred_ontime = 0;
	g_pred_stale = g_swap_blocks = false;
	g_swap_count = g_swap_head = 0;
	if (mode > 0)
	{
		Sys_FramePacing_Init();   /* idempotent */
		if (oldval)
			Con_Printf("sys_framepacing: mode %i active (timer res %.3fms, waitable %s, dxgi %s)\n",
				mode, g_pace_timer_res_s * 1000.0,
				g_pace_timer ? (g_pace_timer_highres ? "high-res" : "standard") : "none",
#ifdef D3D11QUAKE
				D3D11_GetFrameLatencyWaitHandle() ? "ready" : "absent"
#else
				"N/A (no D3D11)"
#endif
				);
	}
	else if (oldval)
		Con_Printf("sys_framepacing: vanilla Sleep() path\n");
}

/* Console command: prints what the pacing subsystem is actually doing.
 * Answers the question "is sys_framepacing doing anything?" by dumping
 * mode, acquired timer resolution, waitable-timer tier, whether the
 * DXGI waitable handle is available, and running wait-accuracy stats
 * over the last ~128 frames. */
static void Sys_FramePacing_Stats_f(void)
{
	double mn = 0, mx = 0, sum = 0, stddev = 0, avg = 0;
	int i;
	int mode = sys_framepacing.ival;
#ifdef D3D11QUAKE
	HANDLE hdxgi = D3D11_GetFrameLatencyWaitHandle();
#else
	HANDLE hdxgi = NULL;
#endif

	Con_Printf("sys_framepacing mode: %i\n", mode);
	Con_Printf("  0 = vanilla Sleep()\n");
	Con_Printf("  1 = high-res waitable timer + spin\n");
	Con_Printf("  2 = (1) + DXGI frame-latency waitable (D3D11 only)\n");
	Con_Printf("  3 = (2) + absolute-grid anchor on frame START (all renderers)\n");
	Con_Printf("  4 = present-pacing: hold the SWAP to the grid (flat VRR cadence, GL only; falls back to mode 3 off-GL)\n");
	Con_Printf("  5 = predictive: start each frame its recent render time before the slot, hold the swap to it (GL only)\n");
	if (mode == 5)
		Con_Printf("  mode 5 render time  : %.3f ms predicted (sys_framepacing_quantile of the last %i frames), frames start %.3f ms before their slot\n",
			Sys_FramePacePredicted() * 1000, g_pred_count, (Sys_FramePacePredicted() + 0.0005) * 1000);
	if (g_swap_count)
		Con_Printf("  swap blocked        : p50 %.3f  p90 %.3f  max %.3f ms (last %i)%s\n",
			Sys_FramePace_Quantile(g_swap_ring, g_swap_count, 0.5) * 1000, Sys_FramePace_Quantile(g_swap_ring, g_swap_count, 0.9) * 1000,
			Sys_FramePace_Quantile(g_swap_ring, g_swap_count, 1.0) * 1000, g_swap_count,
			mode != 5 ? "" : !Sys_FramePacePredictActive() ? " -- mode 5 stands aside (vid_vsync, or the swap blocks)" : " -- mode 5 pacing");
	Con_Printf("\n");
	Con_Printf("Subsystem state:\n");
	Con_Printf("  initialised        : %s\n", g_pace_inited ? "yes" : "no (lazy init on first wait)");
	Con_Printf("  NtSetTimerResolution: %s\n", pNtSetTimerResolution ? "resolved" : "NOT AVAILABLE");
	Con_Printf("  effective timer res : %.3f ms\n", g_pace_timer_res_s * 1000.0);
	Con_Printf("  waitable timer tier : %s\n", g_pace_timer ? (g_pace_timer_highres ? "HIGH_RESOLUTION (Win10 1803+)" : "standard (Win7/Vista)") : "none");
	Con_Printf("  DXGI waitable handle: %s\n", hdxgi ? "present (D3D11 renderer active)" : "absent (GL/Vk/non-D3D11 renderer, or not created yet)");
	{	//sys_framepacing 4 GPU-drain path — confirms the ARB_sync fence is live vs the glFinish fallback
		const char *drain = "n/a (only modes 4 and 5 drain the GPU before the paced swap)";
		if (mode == 4 || mode == 5)
		{
#ifdef GLQUAKE
			if (qrenderer == QR_OPENGL)
			{
				static const char *depthname[4] = {
					"OFF (sys_framepacing_drain 0 -- no GPU wait before the flip)",
					"THIS frame (sys_framepacing_drain 1 -- legacy; serialises CPU and GPU, costs ~a fifth of the frame)",
					"PREVIOUS frame (sys_framepacing_drain 2 -- caps queue depth, keeps CPU/GPU overlap)",
					"TWO frames back (sys_framepacing_drain 3 -- loosest, most latency, least stall)"};
				drain = (GLVID_FramePaceDrainPath() == 1) ? "ARB_sync fence (surgical)" : "glFinish (ARB_sync absent on this context)";
				Con_Printf("  GPU drain depth     : %s\n", depthname[Sys_FramePaceDrainDepth()]);
			}
			else
#endif
				drain = "n/a (off-GL: mode 4 falls back to the mode-3 anchor, mode 5 to mode 2)";
		}
		Con_Printf("  GPU drain (4/5)     : %s\n", drain);
	}

	if (mode == 3 || mode == 4)
	{
		Con_Printf("\nAbsolute-grid anchor:\n");
		Con_Printf("  grid fps           : %.2f\n", g_anchor_tpf > 0 ? 1.0 / g_anchor_tpf : 0.0);
		Con_Printf("  seconds per frame  : %.5f\n", g_anchor_tpf);
	}

	Con_Printf("\nWait accuracy (last %i frames):\n", g_pace_err_count);
	if (g_pace_err_count > 0)
	{
		mn = mx = g_pace_err_ring[0];
		for (i = 0; i < g_pace_err_count; i++)
		{
			double v = g_pace_err_ring[i];
			sum += v;
			if (v < mn) mn = v;
			if (v > mx) mx = v;
		}
		avg = sum / g_pace_err_count;
		for (i = 0; i < g_pace_err_count; i++)
		{
			double d = g_pace_err_ring[i] - avg;
			stddev += d * d;
		}
		stddev = sqrt(stddev / g_pace_err_count);
		Con_Printf("  actual - requested : min %+7.1f us  avg %+7.1f us  max %+7.1f us  stddev %.1f us\n",
			mn, avg, mx, stddev);
		Con_Printf("  last sample error  : %+.1f us (%s path)\n", g_pace_last_err_us,
			g_pace_last_path == 0 ? "Sleep" : g_pace_last_path == 1 ? "timer+spin" : "spin-only (sleep < timer res)");
		Con_Printf("  last requested wait: %.3f ms\n", g_pace_last_req_s * 1000.0);
		Con_Printf("\nInterpretation:\n");
		Con_Printf("  vanilla Sleep()       : stddev typically > 1000 us (up to 15000 at default scheduler tick)\n");
		Con_Printf("  high-res hybrid       : stddev ~20-200 us\n");
		Con_Printf("  pure spin (tiny wait) : stddev < 50 us\n");
		Con_Printf("  if stddev looks similar between modes, your sleeps are sub-ms already\n");
		Con_Printf("  (try cl_maxfps 60 to force a 15ms sleep budget where modes differ drastically)\n");
	}
	else
	{
		Con_Printf("  no samples yet — wait a few frames then retry.\n");
	}

	Con_Printf("\nPresent cadence (last %i swaps):\n", g_present_count);
	if (g_present_count > 1)
	{
		mn = mx = g_present_ring[0]; sum = 0; stddev = 0;
		for (i = 0; i < g_present_count; i++)
		{
			double v = g_present_ring[i];
			sum += v;
			if (v < mn) mn = v;
			if (v > mx) mx = v;
		}
		avg = sum / g_present_count;
		for (i = 0; i < g_present_count; i++)
		{
			double d = g_present_ring[i] - avg;
			stddev += d * d;
		}
		stddev = sqrt(stddev / g_present_count);
		Con_Printf("  interval           : avg %.3f ms (%.1f fps)  min %.3f  max %.3f ms\n",
			avg * 1000.0, avg > 0 ? 1.0 / avg : 0.0, mn * 1000.0, mx * 1000.0);
		Con_Printf("  jitter (stddev)    : %.1f us   spread (max-min) %.1f us\n",
			stddev * 1e6, (mx - mn) * 1e6);
		Con_Printf("  -> lower jitter = flatter present cadence (smoother on a VRR/G-Sync display);\n");
		Con_Printf("     mode 4 should be far below mode 2 here even if wait-accuracy looks similar.\n");
	}
	else
		Con_Printf("  present cadence: no samples yet.\n");
}

static quint64_t timer_qpc_frequency;
static unsigned int timer_tgt_period;
static quint64_t timer_basetime;	//used by all clocks to bias them to starting at 0
static DWORD_PTR timer_threadaffinity;
static enum
{
	CLOCK_TGT = 1,
	CLOCK_QPC = 2,
	CLOCK_QPC_SINGLE = 3,
} timer_clocktype;
static quint64_t Sys_GetClock(quint64_t *freq)
{
	if (timer_clocktype == CLOCK_QPC || timer_clocktype == CLOCK_QPC_SINGLE)
	{
		static LARGE_INTEGER last;
		LARGE_INTEGER pc;
		QueryPerformanceCounter(&pc);
		*freq = timer_qpc_frequency;
		if (last.QuadPart <= pc.QuadPart)	//never let it go backwards. multiple cpus are bad. ignore it till it catches up.
			last.QuadPart = pc.QuadPart;
		return last.QuadPart - timer_basetime;
	}
	else //if (timer_clocktype == CLOCK_TGT)
	{
		static DWORD last;
		DWORD cur = timeGetTime();
		if (last > cur && last - cur < 0x80000000u)
			cur = last;	//FTESurf Patch 2719: another thread read it a moment later. not a wrap, which is a jump back of nearly 2^32
		if (last > cur)
		{
			timer_basetime -= (quint64_t)1 << 32;	//if it wrapped then try to compensate with the 64bit var that we do use so that Sys_DoubleTime won't suddenly go backwards
			if (host_initialized)
				Con_Printf("Clock wrapped\n");
		}
		last = cur;
		*freq = 1000;
		return last - timer_basetime;
	}
}
static void Sys_ClockType_Changed(cvar_t *var, char *oldval)
{
	int newtype = var?var->ival:0;
	if (newtype <= 0)
		newtype = CLOCK_QPC;
	if ((newtype == CLOCK_QPC || newtype == CLOCK_QPC_SINGLE) && !timer_qpc_frequency)
		newtype = CLOCK_TGT;	//QueryPerformanceCounter can fail on older versions of windows.

	if (newtype != timer_clocktype)
	{
		quint64_t oldtime, oldfreq;
		quint64_t newtime, newfreq;


		oldtime = Sys_GetClock(&oldfreq);
		//kill old clock's evil global settings
		if (timer_clocktype == CLOCK_TGT)
			timeEndPeriod(timer_tgt_period);
		if (timer_clocktype == CLOCK_QPC_SINGLE)	//restore it.
			SetThreadAffinityMask(GetCurrentThread(), timer_threadaffinity);
		
		//override necessary global state for new clock mode
		if (newtype == CLOCK_QPC_SINGLE)			//lock it down to a single core
		{
			DWORD_PTR old = timer_threadaffinity, sys, m;
			if (!old)
			{	//try and get the default/existing value....
				GetProcessAffinityMask(GetCurrentProcess(), &old, &sys);	//wtf? there is no thread call!
				old &= sys;
			}
			for (m = 1; old > m; m<<=1)
				;	//scan to find the LAST cpu. First cpu often has overheads like interrupt handling, second is weird and unreliable (and often hyperthreads with the first).
			old = SetThreadAffinityMask(GetCurrentThread(), old);
			if (!timer_threadaffinity)
				timer_threadaffinity = old;
		}
		if (newtype == CLOCK_TGT)
		{
			timeBeginPeriod(timer_tgt_period);
			if (host_initialized && timer_tgt_period > 1)
				Con_Printf(CON_WARNING"System timer is limited to only %ums precision\n", timer_tgt_period);
		}

		//switch over internal state
		timer_clocktype = newtype;
		timer_basetime = 0;
		newtime = Sys_GetClock(&newfreq);

		//and fix the bias to avoid crazy stalls due to offsets/frequencies changing.
		timer_basetime = newtime - (newfreq * (oldtime) / oldfreq);
	}
}
static void Sys_InitClock(void)
{
	quint64_t freq;
	TIMECAPS tc;
	LARGE_INTEGER t;

	//QPC timer
	if (QueryPerformanceFrequency(&t))
		timer_qpc_frequency = t.QuadPart;
	else
		timer_qpc_frequency = 0;

	//TGT timer
	timeGetDevCaps(&tc, sizeof(tc));
	timer_tgt_period = max(1,tc.wPeriodMin);	//make sure its at least 1, because 0 is probably a bug...

	//calibrate it, and apply.
	timer_basetime = Sys_GetClock(&freq);
	Sys_ClockType_Changed(&sys_clocktype, NULL);

	Sys_ClockPrecision_Changed(&sys_clocktype, NULL);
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

void Sys_Quit (void)
{
	Sys_ClockType_Changed(NULL, NULL);
	Sys_ClockPrecision_Changed(NULL, NULL);

#ifndef SERVERONLY
	SetHookState(false);

	Host_Shutdown ();

	SetHookState(false);
#else
	SV_Shutdown();
#endif

	TL_Shutdown();

#ifdef RESTARTTEST
	longjmp(restart_jmpbuf, 1);
#endif

#ifdef USE_MSVCRT_DEBUG
	if (_CrtDumpMemoryLeaks())
		OutputDebugStringA("Leaks detected\n");
#endif

	exit(EXIT_SUCCESS);
}


#if 0
/*
================
Sys_DoubleTime
================
*/
double Sys_DoubleTime (void)
{
	static int			first = 1;
	static LARGE_INTEGER		qpcfreq;
	LARGE_INTEGER		PerformanceCount;
	static LONGLONG			oldcall;
	static LONGLONG			firsttime;
	LONGLONG			diff;

	QueryPerformanceCounter (&PerformanceCount);
	if (first)
	{
		first = 0;
		QueryPerformanceFrequency(&qpcfreq);
		firsttime = PerformanceCount.QuadPart;
		diff = 0;
	}
	else
		diff = PerformanceCount.QuadPart - oldcall;
	if (diff >= 0)
		oldcall = PerformanceCount.QuadPart;
	return (oldcall - firsttime) / (double)qpcfreq.QuadPart;
}
unsigned int Sys_Milliseconds (void)
{
	return Sys_DoubleTime()*1000;
}
#elif 0
unsigned int Sys_Milliseconds (void)
{
	static DWORD starttime;
	static qboolean first = true;
	DWORD now;
//	double t;

	now = timeGetTime();

	if (first) {
		first = false;
		starttime = now;
		return 0.0;
	}
	/*
	if (now < starttime) // wrapped?
	{
		double r;
		r = (now) + (LONG_MAX - starttime);
		starttime = now;
		return r;
	}

	if (now - starttime == 0)
		return 0.0;
*/
	return (now - starttime);
}

double Sys_DoubleTime (void)
{
	return Sys_Milliseconds()/1000.f;
}
#endif



/////////////////////////////////////////////////////////////
//clipboard
void Sys_Clipboard_PasteText(clipboardtype_t cbt, void (*callback)(void *cb, const char *utf8), void *ctx)
{
	HANDLE	clipboardhandle;
	char *cliputf8;
	if (OpenClipboard(NULL))
	{
		//windows programs interpret CF_TEXT as ansi (aka: gibberish)
		//so grab utf-16 text and convert it to utf-8 if our console parsing is set to accept that.
		clipboardhandle = GetClipboardData(CF_UNICODETEXT);
		if (clipboardhandle)
		{
			unsigned short *clipWText = GlobalLock(clipboardhandle);
			if (clipWText)
			{
				unsigned int l, c;
				char *utf8;
				for (l = 0; clipWText[l]; l++)
					;
				l = l*4 + 1;
				utf8 = cliputf8 = malloc(l);
				while(*clipWText)
				{
					unsigned int cp = *clipWText++;
					if (cp == '\r' && *clipWText == '\n')	//bloomin microsoft.
						cp = *clipWText++;
					if (cp >= 0xD800u && cp <= 0xDBFFu)
					{	//handle utf-16 surrogates
						if (*clipWText >= 0xDC00u && *clipWText <= 0xDFFFu)
						{
							cp = (cp&0x3ff)<<10;
							cp |= *clipWText++ & 0x3ff;
							cp += 0x10000;
						}
						else
							cp = 0xFFFDu;
					}

					c = utf8_encode(utf8, cp, l);
					if (!c)
						break;
					l -= c;
					utf8 += c;
				}
				*utf8 = 0;
				callback(ctx, cliputf8);
				free(cliputf8);
				GlobalUnlock(clipboardhandle);
				CloseClipboard();
				return;
			}

			//failed at the last hurdle

			GlobalUnlock(clipboardhandle);
		}

		clipboardhandle = GetClipboardData(CF_TEXT);
		if (clipboardhandle)
		{
			char *clipText = GlobalLock(clipboardhandle);
			if (clipText)
			{
				unsigned int l, c;
				char *utf8;
				for (l = 0; clipText[l]; l++)
					;
				l = l*4 + 1;
				utf8 = cliputf8 = malloc(l);
				while(*clipText)
				{
					if (clipText[0] == '\r' && clipText[1] == '\n')	//bloomin microsoft.
						clipText++;
					c = utf8_encode(utf8, *clipText++, l);
					if (!c)
						break;
					l -= c;
					utf8 += c;
				}
				*utf8 = 0;
				callback(ctx, cliputf8);
				free(cliputf8);
			}

			//failed at the last hurdle

			GlobalUnlock(clipboardhandle);
		}
		CloseClipboard();
	}
}
void Sys_SaveClipboard(clipboardtype_t cbt, const char *text)
{
	HANDLE glob;
	char *temp;
	unsigned short *tempw;
	unsigned int codepoint;
	if (!OpenClipboard(NULL))
		return;
	EmptyClipboard();

	if (WinNT)
	{
		glob = GlobalAlloc(GMEM_MOVEABLE, (strlen(text) + 1)*4);
		if (glob)
		{
			tempw = GlobalLock(glob);
			if (tempw != NULL)
			{
				int error;
				while(*text)
				{
					codepoint = unicode_decode(&error, text, &text, false);
					if (codepoint == '\n')
					{	//windows is stupid and annoying.
						*tempw++ = '\r';
						*tempw++ = '\n';
					}
					else if (codepoint > 0xffff)
					{	//and badly designed, too.
						codepoint -= 0x10000;
						*tempw++ = 0xD800 | ((codepoint>>10)&0x3ff);
						*tempw++ = 0xDC00 | (codepoint&0x3ff);
					}
					else
						*tempw++ = codepoint;
				}
				*tempw = 0;
				GlobalUnlock(glob);
				SetClipboardData(CF_UNICODETEXT, glob);
			}
			else
				GlobalFree(glob);
		}
	}
	else
	{
		glob = GlobalAlloc(GMEM_MOVEABLE, strlen(text)*2 + 1);
		if (glob)
		{
			//yes, quake chars will get mangled horribly.
			temp = GlobalLock(glob);
			if (temp != NULL)
			{
				int error;
				while (*text)
				{
					codepoint = unicode_decode(&error, text, &text, false);
					if (codepoint == '\n')
						*temp++ = '\r';
					*temp++ = codepoint;
				}
				*temp = 0;
				strcpy(temp, text);
				GlobalUnlock(glob);
				SetClipboardData(CF_TEXT, glob);
			}
			else
				GlobalFree(glob);
		}
	}

	CloseClipboard();
}


//end of clipboard
/////////////////////////////////////////////////////////////




/////////////////////////////////////////
//the system console stuff

char *Sys_ConsoleInput (void)
{
	static char	text[256];
	static int		len;
	INPUT_RECORD	recs[1024];
//	int		count;
	int		ch;
	DWORD numevents, numread, dummy=0;
	HANDLE	th;
	char	*clipText, *textCopied;

#ifdef SUBSERVERS
	if (SSV_IsSubServer())
		return NULL;
#endif


	if (!hinput)
		return NULL;

	for ( ;; )
	{
		if (!GetNumberOfConsoleInputEvents (hinput, &numevents))
			Sys_Error ("Error getting # of console events");

		if (numevents <= 0)
			break;

		if (WinNT)
		{
			if (!ReadConsoleInputW(hinput, recs, 1, &numread))
				Sys_Error ("Error reading console input");
		}
		else
		{
			if (!ReadConsoleInputA(hinput, recs, 1, &numread))
				Sys_Error ("Error reading console input");
		}

		if (numread != 1)
			Sys_Error ("Couldn't read console input");

		if (recs[0].EventType == KEY_EVENT)
		{
			if (recs[0].Event.KeyEvent.bKeyDown)
			{
				ch = recs[0].Event.KeyEvent.uChar.UnicodeChar;

				switch (ch)
				{
					case '\r':
						WriteFile(houtput, "\r\n", 2, &dummy, NULL);

						if (len)
						{
							text[len] = 0;
							len = 0;
							return text;
						}
						break;

					case '\b':
						if (len)
						{
							len--;
							WriteFile(houtput, "\b \b", 3, &dummy, NULL);
						}
						break;

					default:
						if (((ch=='V' || ch=='v') && (recs[0].Event.KeyEvent.dwControlKeyState &
							(LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED))) || ((recs[0].Event.KeyEvent.dwControlKeyState
							& SHIFT_PRESSED) && (recs[0].Event.KeyEvent.wVirtualKeyCode
							==VK_INSERT))) {
							if (OpenClipboard(NULL)) {
								th = GetClipboardData(CF_TEXT);
								if (th) {
									clipText = GlobalLock(th);
									if (clipText) {
										int i;
										textCopied = BZ_Malloc(GlobalSize(th)+1);
										strcpy(textCopied, clipText);
/* Substitutes a NULL for every token */strtok(textCopied, "\n\r\b");
										i = strlen(textCopied);
										if (i+len>=256)
											i=256-len;
										if (i>0) {
											textCopied[i]=0;
											text[len]=0;
											strcat(text, textCopied);
											len+=dummy;
											WriteFile(houtput, textCopied, i, &dummy, NULL);
										}
										BZ_Free(textCopied);
									}
									GlobalUnlock(th);
								}
								CloseClipboard();
							}
						} else if (ch >= ' ')
						{
							wchar_t wch = ch;
							if (WinNT)
								WriteConsoleW(houtput, &wch, 1, &dummy, NULL);
							else
							{
								char mb[8];	//hopefully ucs-2-only will be sufficient...
								WriteConsoleA(houtput, mb, WideCharToMultiByte(CP_ACP, 0, &wch, 1, mb, sizeof(mb), NULL, NULL), &dummy, NULL);
							}
							len += utf8_encode(text+len, ch, sizeof(text)-1-len);
						}

						break;

				}
			}
		}
	}

	return NULL;
}

BOOL WINAPI HandlerRoutine (DWORD dwCtrlType)
{
	switch (dwCtrlType)
	{
		case CTRL_C_EVENT:
		case CTRL_BREAK_EVENT:
		case CTRL_CLOSE_EVENT:
		case CTRL_LOGOFF_EVENT:
		case CTRL_SHUTDOWN_EVENT:
			Cbuf_AddText ("quit\n", RESTRICT_LOCAL);
			return true;
	}

	return false;
}

#ifndef CP_UTF8
#define CP_UTF8                   65001
#endif
qboolean Sys_InitTerminal (void)
{
	DWORD m;

	if (SSV_IsSubServer())
		return true;	//just pretend we did

	if (!AllocConsole())
		return false;

#ifndef SERVERONLY
	if (qwclsemaphore)
	{
		CloseHandle(qwclsemaphore);
		qwclsemaphore = NULL;
	}
#endif

	SetConsoleCtrlHandler (HandlerRoutine, TRUE);
	SetConsoleCP(CP_UTF8);
	SetConsoleOutputCP(CP_UTF8);
	SetConsoleTitleW (_L(FULLENGINENAME) L" dedicated server");
	if (isPlugin)
	{
		hinput = CreateFileA("CONIN$",GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ,0,OPEN_EXISTING,0,0);
		houtput = CreateFileA("CONOUT$",GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ,0,OPEN_EXISTING,0,0);
	}
	else
	{
		hinput = GetStdHandle (STD_INPUT_HANDLE);
		houtput = GetStdHandle (STD_OUTPUT_HANDLE);
	}

	if (hinput)
	{
		GetConsoleMode(hinput, &m);
		SetConsoleMode(hinput, m | 0x40 | 0x80);
	}

	return true;
}
void Sys_CloseTerminal (void)
{
	FreeConsole();

	hinput = NULL;
	houtput = NULL;
}


//
////////////////////////////

//FTESurf Patch 1442: for one long frame (CL_MakeActive's warm-up). Windows ghosts a window that has not checked its
//queue for 5 s; PM_NOREMOVE leaves input for the next frame's Sys_SendKeyEvents (only sent messages are dispatched).
void Sys_KeepAlive (void)
{
	MSG msg;
	if (!isDedicated)
		PeekMessage(&msg, NULL, 0, 0, PM_NOREMOVE);
}

qboolean QCExternalDebuggerCommand(char *text);
extern qboolean r_spikes_on;	//cl_screen.c: r_spikes is sampling
double r_spikes_pipeus, r_spikes_pumpus, r_spikes_msgus;
unsigned int r_spikes_msgs, r_spikes_msgid;
void Sys_SendKeyEvents (void)
{
    MSG        msg;
	double t0 = r_spikes_on ? Sys_DoubleTime() : 0, t1;

	if (isPlugin)
	{
		DWORD avail;
		static char	text[256], *nl;
		static int textpos = 0;

		HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
		if (!PeekNamedPipe(input, NULL, 0, NULL, &avail, NULL))
		{
			wantquit = true;
			Cmd_ExecuteString("quit force", RESTRICT_LOCAL);
		}
		else if (avail)
		{
			if (avail > sizeof(text)-1-textpos)
				avail = sizeof(text)-1-textpos;
			if (ReadFile(input, text+textpos, avail, &avail, NULL))
			{
				textpos += avail;
				if (textpos > sizeof(text)-1)
					Sys_Error("No.");
			}
		}
		while (textpos)
		{
			text[textpos] = 0;
			nl = strchr(text, '\n');
			if (nl)
			{
				*nl++ = 0;
				in_extcommands++;	//FTESurf Patch 1576: every line another program sends is a guard lapse
				if (qrenderer <= QR_NONE && !strncmp(text, "vid_recenter ", 13))
				{
					Cmd_TokenizeString(text, false, false);
					sys_parentleft = strtoul(Cmd_Argv(1), NULL, 0);
					sys_parenttop = strtoul(Cmd_Argv(2), NULL, 0);
					sys_parentwidth = strtoul(Cmd_Argv(3), NULL, 0);
					sys_parentheight = strtoul(Cmd_Argv(4), NULL, 0); 
					sys_parentwindow = (HWND)(qintptr_t)strtoull(Cmd_Argv(5), NULL, 16);
				}
#if !defined(CLIENTONLY) || defined(CSQC_DAT) || defined(MENU_DAT)
				else if (QCExternalDebuggerCommand(text))
				{	//FTESurf Patch 1576: the debugger can write QC globals, so the guards cannot vouch for this session
					if (strncmp(text, "debuggerwnd ", 12))
						in_qcdebugged = 1;
				}
#endif
				else
				{
					Cbuf_AddText(text, RESTRICT_LOCAL);
					Cbuf_AddText("\n", RESTRICT_LOCAL);
				}
				memmove(text, nl, textpos - (nl - text));
				textpos -= (nl - text);
			}
			else
				break;
		}
	}
	if (r_spikes_on)
		r_spikes_pipeus += (Sys_DoubleTime() - t0) * 1000000;
	if (isDedicated)
	{
#ifndef CLIENTONLY
		SV_GetConsoleCommands ();
#endif
		return;
	}

	if (gammapending)
	{
		gammapending -= host_frametime;
		if (gammapending < host_frametime)
		{
			gammapending = 0;
			Cvar_ForceCallback(&v_gamma);
		}
	}

	if (r_spikes_on)
	{
		t1 = Sys_DoubleTime();
		for (;;)
		{
			double m0 = Sys_DoubleTime(), us;
			if (!PeekMessage (&msg, NULL, 0, 0, PM_REMOVE))
				break;
			DispatchMessage (&msg);
			us = (Sys_DoubleTime() - m0) * 1000000;
			r_spikes_msgs++;
			if (us > r_spikes_msgus)
				r_spikes_msgus = us, r_spikes_msgid = msg.message;
		}
		r_spikes_pumpus += (Sys_DoubleTime() - t1) * 1000000;
		return;
	}
	while (PeekMessage (&msg, NULL, 0, 0, PM_REMOVE))
	{
	// we always update if there are any event, even if we're paused
		//if (!GetMessage (&msg, NULL, 0, 0))
		//	break;
//			Sys_Quit ();
//		if (TranslateMessage (&msg))
//			continue;
      	DispatchMessage (&msg);
	}
}


void Sys_ServerActivity(void)
{
#ifndef SERVERONLY
	if (GetActiveWindow() != mainwindow)
		FlashWindow(mainwindow, true);
#endif
}

/*
==============================================================================

 WINDOWS CRAP

==============================================================================
*/

/*
==================
WinMain
==================
*/
void SleepUntilInput (int time)
{

	MsgWaitForMultipleObjects(1, &tevent, FALSE, time, QS_ALLINPUT);
}








qboolean Sys_Startup_CheckMem(quakeparms_t *parms)
{
	return true;
}

/*
==================
WinMain
==================
*/
HINSTANCE	global_hInstance;
int			global_nCmdShow;
HWND		hwnd_dialog;

static const IID qIID_IShellLinkW	= {0x000214F9L, 0, 0, {0xc0,0,0,0,0,0,0,0x46}};

#include <shlobj.h>
#if defined(_MSC_VER) && _MSC_VER <= 1200
#define pSHBrowseForFolderW SHBrowseForFolderW
#define pSHGetPathFromIDListW SHGetPathFromIDListW
#define pSHGetSpecialFolderPathW SHGetSpecialFolderPathW
#define pShell_NotifyIconW Shell_NotifyIconW
void Win7_Init(void)
{
}
#else

typedef struct qSHARDAPPIDINFOLINK {
  IShellLinkW *psl;
  PCWSTR     pszAppID;
} qSHARDAPPIDINFOLINK;

#define qSHARD_APPIDINFOLINK 0x00000007

typedef struct {
  GUID  fmtid;
  DWORD pid;
} qPROPERTYKEY;

typedef struct qIPropertyStore qIPropertyStore;
struct qIPropertyStore
{
    CONST_VTBL struct
	{
		/*IUnknown*/
		HRESULT ( STDMETHODCALLTYPE *QueryInterface )(
				qIPropertyStore * This,
				REFIID riid,
				void **ppvObject);
		ULONG ( STDMETHODCALLTYPE *AddRef )(
				qIPropertyStore * This);
		ULONG ( STDMETHODCALLTYPE *Release )(
				qIPropertyStore * This);

		/*property store stuff*/
		HRESULT ( STDMETHODCALLTYPE *GetCount)(
				qIPropertyStore * This,
				ULONG *count);

		HRESULT  ( STDMETHODCALLTYPE *GetAt)(
				qIPropertyStore * This,
				DWORD prop,
				qPROPERTYKEY * key);

		HRESULT  ( STDMETHODCALLTYPE *GetValue)(
				qIPropertyStore * This,
				qPROPERTYKEY * key,
				PROPVARIANT * val);

		HRESULT  ( STDMETHODCALLTYPE *SetValue)(
				qIPropertyStore * This,
				qPROPERTYKEY * key,
				PROPVARIANT * val);

		HRESULT  ( STDMETHODCALLTYPE *Commit)(
				qIPropertyStore * This);
	} *lpVtbl;
};

static const IID qIID_IPropertyStore = {0x886d8eeb, 0x8cf2, 0x4446, {0x8d, 0x02, 0xcd, 0xba, 0x1d, 0xbd, 0xcf, 0x99}};

#define qIObjectArray IUnknown 
static const IID qIID_IObjectArray = {0x92ca9dcd, 0x5622, 0x4bba, {0xa8,0x05,0x5e,0x9f,0x54,0x1b,0xd8,0xc9}};

typedef struct qIObjectCollection
{
    struct qIObjectCollectionVtbl
	{
		HRESULT ( __stdcall *QueryInterface )(
			/* [in] IShellLink*/ void *This,
			/* [in] */ const GUID * const riid,
			/* [out] */ void **ppvObject);

		ULONG ( __stdcall *AddRef )(
			/* [in] IShellLink*/ void *This);

		ULONG ( __stdcall *Release )(
			/* [in] IShellLink*/ void *This);

		HRESULT ( __stdcall *GetCount )(
			/* [in] IShellLink*/ void *This,
			/* [out] */ UINT *pcObjects);

		HRESULT ( __stdcall *GetAt )(
			/* [in] IShellLink*/ void *This,
			/* [in] */ UINT uiIndex,
			/* [in] */ const GUID * const riid,
			/* [iid_is][out] */ void **ppv);

		HRESULT ( __stdcall *AddObject )(
			/* [in] IShellLink*/ void *This,
			/* [in] */ void *punk);

		HRESULT ( __stdcall *AddFromArray )(
			/* [in] IShellLink*/ void *This,
			/* [in] */ qIObjectArray *poaSource);

		HRESULT ( __stdcall *RemoveObjectAt )(
			/* [in] IShellLink*/ void *This,
			/* [in] */ UINT uiIndex);

		HRESULT ( __stdcall *Clear )(
			/* [in] IShellLink*/ void *This);
	} *lpVtbl;
} qIObjectCollection;
static const IID qIID_IObjectCollection = {0x5632b1a4, 0xe38a, 0x400a, {0x92,0x8a,0xd4,0xcd,0x63,0x23,0x02,0x95}};
static const CLSID qCLSID_EnumerableObjectCollection = {0x2d3468c1, 0x36a7, 0x43b6, {0xac,0x24,0xd3,0xf0,0x2f,0xd9,0x60,0x7a}};

typedef struct qICustomDestinationList
{
	struct qICustomDestinationListVtbl
	{
		HRESULT ( __stdcall *QueryInterface ) (
			/* [in] ICustomDestinationList*/ void *This,
			/* [in] */  const GUID * const riid,
			/* [out] */ void **ppvObject);

		ULONG ( __stdcall *AddRef )(
			/* [in] ICustomDestinationList*/ void *This);

		ULONG ( __stdcall *Release )(
			/* [in] ICustomDestinationList*/ void *This);

		HRESULT ( __stdcall *SetAppID )(
			/* [in] ICustomDestinationList*/ void *This,
			/* [string][in] */ LPCWSTR pszAppID);

		HRESULT ( __stdcall *BeginList )(
			/* [in] ICustomDestinationList*/ void *This,
			/* [out] */ UINT *pcMinSlots,
			/* [in] */  const GUID * const riid,
			/* [out] */ void **ppv);

		HRESULT ( __stdcall *AppendCategory )(
			/* [in] ICustomDestinationList*/ void *This,
			/* [string][in] */ LPCWSTR pszCategory,
			/* [in] IObjectArray*/ void *poa);

		HRESULT ( __stdcall *AppendKnownCategory )(
			/* [in] ICustomDestinationList*/ void *This,
			/* [in] KNOWNDESTCATEGORY*/ int category);

		HRESULT ( __stdcall *AddUserTasks )(
			/* [in] ICustomDestinationList*/ void *This,
			/* [in] IObjectArray*/ void *poa);

		HRESULT ( __stdcall *CommitList )(
			/* [in] ICustomDestinationList*/ void *This);

		HRESULT ( __stdcall *GetRemovedDestinations )(
			/* [in] ICustomDestinationList*/ void *This,
			/* [in] */ const IID * const riid,
			/* [out] */ void **ppv);

		HRESULT ( __stdcall *DeleteList )(
			/* [in] ICustomDestinationList*/ void *This,
			/* [string][unique][in] */ LPCWSTR pszAppID);

		HRESULT ( __stdcall *AbortList )(
			/* [in] ICustomDestinationList*/ void *This);

	} *lpVtbl;
} qICustomDestinationList;

static const IID qIID_ICustomDestinationList = {0x6332debf, 0x87b5, 0x4670, {0x90,0xc0,0x5e,0x57,0xb4,0x08,0xa4,0x9e}};
static const CLSID qCLSID_DestinationList = {0x77f10cf0, 0x3db5, 0x4966, {0xb5,0x20,0xb7,0xc5,0x4f,0xd3,0x5e,0xd6}};

#define WIN7_APPNAME L"FTEQuake"

static IShellLinkW *CreateShellLink(char *command, char *target, char *title, char *desc)
{
	HRESULT hr;
	IShellLinkW *link;
	qIPropertyStore *prop_store;

	WCHAR buf[1024];
	char tmp[1024], *s;

	// Get a pointer to the IShellLink interface.
	hr = CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &qIID_IShellLinkW, (void**)&link);
	if (FAILED(hr))
		return NULL;

	GetModuleFileNameW(NULL, buf, countof(buf)-1);
	IShellLinkW_SetIconLocation(link, buf, 0);  /*grab the first icon from our exe*/
	IShellLinkW_SetPath(link, buf); /*program to run*/

	Q_strncpyz(tmp, com_gamepath, sizeof(tmp));
	/*normalize the gamedir, so we don't end up with the same thing multiple times*/
	for(s = tmp; *s; s++)
	{
		if (*s == '\\')
			*s = '/';
		else
			*s = tolower(*s);
	}
	IShellLinkW_SetArguments(link, widen(buf, sizeof(buf), va("%s \"%s\" -basedir \"%s\"", command, target, tmp))); /*args*/
	IShellLinkW_SetDescription(link, widen(buf, sizeof(buf), desc));  /*tooltip*/


	hr = IShellLinkW_QueryInterface(link, &qIID_IPropertyStore, (void**)&prop_store);

	if(SUCCEEDED(hr))
	{
		PROPVARIANT pv;
		qPROPERTYKEY PKEY_Title;
		pv.vt=VT_LPSTR;
		pv.pszVal=title; /*item text*/
		CLSIDFromString(L"{F29F85E0-4FF9-1068-AB91-08002B27B3D9}", &(PKEY_Title.fmtid));
		PKEY_Title.pid=2;
		hr = prop_store->lpVtbl->SetValue(prop_store, &PKEY_Title, &pv);
		hr = prop_store->lpVtbl->Commit(prop_store);
		prop_store->lpVtbl->Release(prop_store);
	}

	return link;
}

void Sys_RecentServer(char *command, char *target, char *title, char *desc)
{
	qSHARDAPPIDINFOLINK appinfo;
	IShellLinkW *link;

	link = CreateShellLink(command, target, title, desc);
	if (!link)
		return;

	appinfo.pszAppID=WIN7_APPNAME;
	appinfo.psl=link;
	SHAddToRecentDocs(qSHARD_APPIDINFOLINK, &appinfo);
	IShellLinkW_Release(link);
}


typedef struct {
  LPCWSTR            pcszFile;
  LPCWSTR            pcszClass;
  int oaifInFlags;
} qOPENASINFO;
HRESULT (WINAPI *pSHOpenWithDialog)(HWND hwndParent, const qOPENASINFO *poainfo);


LPITEMIDLIST (STDAPICALLTYPE *pSHBrowseForFolderW)(LPBROWSEINFOW lpbi);
BOOL (STDAPICALLTYPE *pSHGetPathFromIDListW)(LPCITEMIDLIST pidl, LPWSTR pszPath);
BOOL (STDAPICALLTYPE *pSHGetSpecialFolderPathW)(HWND hwnd, LPWSTR pszPath, int csidl, BOOL fCreate);
BOOL (STDAPICALLTYPE *pShell_NotifyIconW)(DWORD dwMessage, PNOTIFYICONDATAW lpData);
void Win7_Init(void)
{
	HANDLE h;
	HRESULT (WINAPI *pSetCurrentProcessExplicitAppUserModelID)(PCWSTR AppID);

	h = LoadLibraryU("shell32.dll");
	if (h)
	{
		pSHBrowseForFolderW			= (void*)GetProcAddress(h, "SHBrowseForFolderW");
		pSHGetPathFromIDListW		= (void*)GetProcAddress(h, "SHGetPathFromIDListW");
		pSHGetSpecialFolderPathW	= (void*)GetProcAddress(h, "SHGetSpecialFolderPathW");
		pShell_NotifyIconW			= (void*)GetProcAddress(h, "Shell_NotifyIconW");

		pSHOpenWithDialog = (void*)GetProcAddress(h, "SHOpenWithDialog");

		pSetCurrentProcessExplicitAppUserModelID = (void*)GetProcAddress(h, "SetCurrentProcessExplicitAppUserModelID");
		if (pSetCurrentProcessExplicitAppUserModelID)
			pSetCurrentProcessExplicitAppUserModelID(WIN7_APPNAME);
	}
}

void Win7_TaskListInit(void)
{
	qICustomDestinationList *cdl;
	qIObjectCollection *col;
	qIObjectArray *arr;
	IShellLinkW *link;
	CoInitialize(NULL);
	if (SUCCEEDED(CoCreateInstance(&qCLSID_DestinationList, NULL, CLSCTX_INPROC_SERVER, &qIID_ICustomDestinationList, (void**)&cdl)))
	{
		UINT minslots;
		IUnknown *removed;
		cdl->lpVtbl->BeginList(cdl, &minslots, &qIID_IObjectArray, (void**)&removed);

		if (SUCCEEDED(CoCreateInstance(&qCLSID_EnumerableObjectCollection, NULL, CLSCTX_INPROC_SERVER, &qIID_IObjectCollection, (void**)&col)))
		{

			switch(M_GameType())
			{
			case MGT_QUAKE1:
				link = CreateShellLink("+menu_servers", "", "Server List", "Pick a multiplayer server to join");
				if (link)
				{
					col->lpVtbl->AddObject(col, (IUnknown*)link);
					link->lpVtbl->Release(link);
				}
				link = CreateShellLink("+map start", "", "Start New Game (Quake)", "Begin a new single-player game");
				if (link)
				{
					col->lpVtbl->AddObject(col, (IUnknown*)link);
					link->lpVtbl->Release(link);
				}
				break;
			case MGT_QUAKE2:
				link = CreateShellLink("+menu_servers", "", "Quake2 Server List", "Pick a multiplayer server to join");
				if (link)
				{
					col->lpVtbl->AddObject(col, (IUnknown*)link);
					link->lpVtbl->Release(link);
				}
				link = CreateShellLink("+map unit1", "", "Start New Game (Quake2)", "Begin a new game");
				if (link)
				{
					col->lpVtbl->AddObject(col, (IUnknown*)link);
					link->lpVtbl->Release(link);
				}
				break;
#ifdef HEXEN2
			case MGT_HEXEN2:
				link = CreateShellLink("+menu_servers", "", "Hexen2 Server List", "Pick a multiplayer server to join");
				if (link)
				{
					col->lpVtbl->AddObject(col, (IUnknown*)link);
					link->lpVtbl->Release(link);
				}
				link = CreateShellLink("+map demo1", "", "Start New Game (Hexen2)", "Begin a new game");
				if (link)
				{
					col->lpVtbl->AddObject(col, (IUnknown*)link);
					link->lpVtbl->Release(link);
				}
				break;
#endif
			}

			if (SUCCEEDED(col->lpVtbl->QueryInterface(col, &qIID_IObjectArray, (void**)&arr)))
			{
				cdl->lpVtbl->AddUserTasks(cdl, arr);
				arr->lpVtbl->Release(arr);
			}
			col->lpVtbl->Release(col);
		}
		cdl->lpVtbl->AppendKnownCategory(cdl, 1);
		cdl->lpVtbl->CommitList(cdl);
		cdl->lpVtbl->Release(cdl);
	}
}
#endif

//using this like posix' access function, but with much more code, microsoftisms, and no errno codes/info
//no, I don't really have a clue why it needs to be so long.
//#include <svrapi.h>
#ifndef ACCESS_READ	
#define         ACCESS_READ     0x1
#define         ACCESS_WRITE    0x2
#endif
static BOOL microsoft_accessW(LPWSTR pszFolder, DWORD dwAccessDesired)
{
	HANDLE			hToken;
	PRIVILEGE_SET	PrivilegeSet;
	DWORD			dwPrivSetSize;
	DWORD			dwAccessGranted;
	BOOL			fAccessGranted = FALSE;
	GENERIC_MAPPING	GenericMapping;
	SECURITY_INFORMATION si = (SECURITY_INFORMATION)( OWNER_SECURITY_INFORMATION|GROUP_SECURITY_INFORMATION|DACL_SECURITY_INFORMATION);
	PSECURITY_DESCRIPTOR psdSD = NULL;
	DWORD			dwNeeded;
	GetFileSecurityW(pszFolder,si,NULL,0,&dwNeeded);
	psdSD = malloc(dwNeeded);
	GetFileSecurityW(pszFolder,si,psdSD,dwNeeded,&dwNeeded);
	ImpersonateSelf(SecurityImpersonation);
	OpenThreadToken(GetCurrentThread(), TOKEN_ALL_ACCESS, TRUE, &hToken);
	memset(&GenericMapping, 0xff, sizeof(GENERIC_MAPPING));
	GenericMapping.GenericRead = ACCESS_READ;
	GenericMapping.GenericWrite = ACCESS_WRITE;
	GenericMapping.GenericExecute = 0;
	GenericMapping.GenericAll = ACCESS_READ | ACCESS_WRITE;
	MapGenericMask(&dwAccessDesired, &GenericMapping);
	dwPrivSetSize = sizeof(PRIVILEGE_SET);
	AccessCheck(psdSD, hToken, dwAccessDesired, &GenericMapping, &PrivilegeSet, &dwPrivSetSize, &dwAccessGranted, &fAccessGranted);
	free(psdSD);
	return fAccessGranted;
}
static BOOL microsoft_accessU(LPCSTR pszFolder, DWORD dwAccessDesired)
{
	wchar_t			wpath[MAX_OSPATH];
	return microsoft_accessW(widen(wpath, sizeof(wpath), pszFolder), dwAccessDesired);
}


#ifndef SVNREVISION
	#if 0	//1 to debug engine update in msvc.
		#define SVNREVISION 1
	#else
		#define SVNREVISION -
	#endif
#endif
#define SVNREVISIONSTR STRINGIFY(SVNREVISION)

#if 0//ndef NOLEGACY
	#if defined(SVNREVISION) && !defined(MINIMAL)
		#if defined(OFFICIAL_RELEASE)
			#define UPD_BUILDTYPE "rel"
		#else
			#define UPD_BUILDTYPE "test"
			//WARNING: Security comes from the fact that the triptohell.info certificate is hardcoded in the tls code.
			//this will correctly detect insecure tls proxies also.
//			#define UPDATE_URL_ROOT		"https://triptohell.info/moodles/"
//			#define UPDATE_URL_TESTED	UPDATE_URL_ROOT "autoup/"
//			#define UPDATE_URL_NIGHTLY	UPDATE_URL_ROOT
//			#define UPDATE_URL_VERSION	"%sversion.txt"
/*			#ifdef NOLEGACY
				#ifdef _WIN64
					#define UPDATE_URL_BUILD "%snocompat64/fte" EXETYPE "64.exe"
				#else
					#define UPDATE_URL_BUILD "%snocompat/fte" EXETYPE ".exe"
				#endif
			#else
				#ifdef _WIN64
					#define UPDATE_URL_BUILD "%swin64/fte" EXETYPE "64.exe"
				#else
					#define UPDATE_URL_BUILD "%swin32/fte" EXETYPE ".exe"
				#endif
			#endif*/
		#endif

		#if defined(SERVERONLY)
			#define EXETYPE "qwsv"	//not gonna happen, but whatever.
		#elif defined(GLQUAKE) && defined(D3DQUAKE)
			#define EXETYPE "qw"
		#elif defined(GLQUAKE)
			#ifdef MINIMAL
				#define EXETYPE "minglqw"
			#else
				#define EXETYPE "glqw"
			#endif
		#elif defined(D3DQUAKE)
			#define EXETYPE "d3dqw"
		#elif defined(SWQUAKE)
			#define EXETYPE "swqw"
		#else
			//erm...
			#define EXETYPE "qw"
		#endif
	#endif
#endif

#ifdef HAVEAUTOUPDATE
//this is for legacy reasons. old builds stored a 'pending' name in the registry for the 'frontend' to rename+use
qboolean Sys_SetUpdatedBinary(const char *newbinary)
{
/* //legacy crap, completely redundant when we're replacing the original binary
#ifdef UPD_BUILDTYPE
	//downloads menu has provided a new binary to use
	MyRegSetValue(HKEY_CURRENT_USER, "Software\\"FULLENGINENAME, "pending" UPD_BUILDTYPE EXETYPE, REG_SZ, newbinary, strlen(newbinary)+1);
#endif
*/
	wchar_t newbinaryw[MAX_OSPATH];
	wchar_t enginebinary[MAX_OSPATH];
	wchar_t enginebinarybackup[MAX_OSPATH+4];
	size_t len;
	static qboolean alreadymoved = false;
	
	//update blocked via commandline. to be doubly sure its checked.
	if (COM_CheckParm("-noupdate") || COM_CheckParm("--noupdate") || COM_CheckParm("-noautoupdate") || COM_CheckParm("--noautoupdate"))
		return false;

	//windows is annoying. we can't delete a file that's in use (no orphaning)
	//we can normally rename it to something else before writing a new file with the original name.
	//then delete the old file later (sadly only on reboot)

	//because microsoft suck.
	widen(newbinaryw, sizeof(newbinaryw), newbinary);
	//get the binary name
	GetModuleFileNameW(NULL, enginebinary, countof(enginebinary)-1);
#ifdef HAVE_LEGACY
	//--fromfrontend was removed for r5596.
	//it had two args - launcher version and launcher filename, so that if the user manually updated then it'd use the more recent build.
	//replace the original launcher instead.
	{
		int arg = COM_CheckParm("--fromfrontend");
		if (arg)
			widen(enginebinary, sizeof(enginebinary), com_argv[arg+2]);
	}
#endif
	//generate the temp name
	memcpy(enginebinarybackup, enginebinary, sizeof(enginebinary));
	len = wcslen(enginebinarybackup);
	if (len > 4 && !_wcsicmp(enginebinarybackup+len-4, L".exe"))
		len -= 4;	//swap its extension over, if we can.
	wcscpy(enginebinarybackup+len, L".bak");

	//can fail if we don't have write access. can fail for a few other reasons.
	if (alreadymoved || MoveFileExW(enginebinary, enginebinarybackup, MOVEFILE_REPLACE_EXISTING))
	{
		//can fail if windows is bugging out again
		if (CopyFileW(newbinaryw, enginebinary, FALSE))
		{	//delete the old one eventually, when we can.
			if (!DeleteFileW(enginebinarybackup))	//if we can directly delete it... sadly this will normally fail but lets try it anyway. maybe it'll get opened with SHARE_DELETE some time!
				MoveFileExW(enginebinarybackup, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);	//schedule it to delete if we can't do it from the start.
			alreadymoved = true; //if we already moved it, don't try to delete-by-overwrite the current binary, just delete it...
			return true;	//yay! it worked!
		}
		if (!alreadymoved)
			MoveFileExW(enginebinarybackup, enginebinary, 0);
	}
	alreadymoved = false;
	return false;
}
qboolean Sys_EngineMayUpdate(void)
{
	wchar_t enginebinaryw[MAX_OSPATH];
	if (!COM_CheckParm("-allowupdate"))
	{
		char enginebinary[MAX_OSPATH*4];
		char *s;
		if (revision_number(true) <= 0)
			return false;

		GetModuleFileNameW(NULL, enginebinaryw, countof(enginebinaryw)-1);
		narrowen(enginebinary, sizeof(enginebinary), enginebinaryw);
		//if there's 3 consecutive digits or digit.digit then assume the user is doing their own versioning, and disallow engine updates (unless they use the -allowupdate arg).
		//(that or they ran one of our older builds directly)
        for (s=COM_SkipPath(enginebinary); *s; s++)
		{
			if ( s[0] >= '0' && s[0] <= '9')
			if ((s[1] >= '0' && s[1] <= '9') || s[1] == '.' || s[1] == '_' || s[1] == '-')
			if ( s[2] >= '0' && s[2] <= '9')
				return false;
		}
	}

	//update blocked via commandline
	if (COM_CheckParm("-noupdate") || COM_CheckParm("--noupdate") || COM_CheckParm("-noautoupdate") || COM_CheckParm("--noautoupdate"))
		return false;

	return true;
}
/*
qboolean Sys_EngineWasUpdated(char *newbinary)
{
	wchar_t launchbinary[2048];
	wchar_t launcherbinary[MAX_OSPATH];
	wchar_t wargs[8192];
	wchar_t rev[2048];
	PROCESS_INFORMATION childinfo;
	STARTUPINFOW startinfo = {sizeof(startinfo)};

	//if we were called from a frontend, then don't chain to another, because that would be recursive, and that would be bad.
	if (COM_CheckParm("--fromfrontend"))
		return false;
	//if we're not allowed for some other reason
	if (!Sys_EngineCanUpdate())
		return false;

	memset(&childinfo, 0, sizeof(childinfo));
	startinfo.dwFlags = STARTF_USESTDHANDLES;
	startinfo.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	startinfo.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
	startinfo.hStdError = GetStdHandle(STD_ERROR_HANDLE);

	GetModuleFileNameW(NULL, launcherbinary, countof(launcherbinary)-1);
	widen(launchbinary, sizeof(launchbinary), newbinary);
	_snwprintf(wargs, countof(wargs), L"%s --fromfrontend \"%s\" \"%s\"", GetCommandLineW(), widen(rev, sizeof(rev), SVNREVISIONSTR), launcherbinary);
	if (CreateProcessW(launchbinary, wargs, NULL, NULL, TRUE, 0, NULL, NULL, &startinfo, &childinfo))
	{
		CloseHandle(childinfo.hProcess);
		CloseHandle(childinfo.hThread);
		return true;	//it started up, we need to die now.
	}

	return false;	//failure!
}
*/
#endif

#include "shellapi.h"
const GUID qIID_IApplicationAssociationRegistrationUI = {0x1f76a169,0xf994,0x40ac, {0x8f,0xc8,0x09,0x59,0xe8,0x87,0x47,0x10}};
const GUID qCLSID_ApplicationAssociationRegistrationUI = {0x1968106d,0xf3b5,0x44cf,{0x89,0x0e,0x11,0x6f,0xcb,0x9e,0xce,0xf1}};
struct qIApplicationAssociationRegistrationUI;
typedef struct qIApplicationAssociationRegistrationUI
{
	struct qIApplicationAssociationRegistrationUI_vtab
	{
		HRESULT  (WINAPI *QueryInterface)				(struct qIApplicationAssociationRegistrationUI *, const GUID *riid, void **ppvObject);
		HRESULT  (WINAPI *AddRef)						(struct qIApplicationAssociationRegistrationUI *);
		HRESULT  (WINAPI *Release)						(struct qIApplicationAssociationRegistrationUI *);
		HRESULT  (WINAPI *LaunchAdvancedAssociationUI)	(struct qIApplicationAssociationRegistrationUI *, LPCWSTR app);
	} *lpVtbl;
} qIApplicationAssociationRegistrationUI;

char *Sys_URIScheme_NeedsRegistering(void)
{   //just disables the prompts.
	HKEY root;
	char buffer[2048];
	char scheme[64];
	const char *s, *schemes = fs_manifest->schemes;
	char *exec, *me;
	size_t i;
	wchar_t enginebinaryw[MAX_OSPATH];
	char enginebinary[MAX_OSPATH*4];

	for (s = schemes; (s=COM_ParseOut(s, scheme, sizeof(scheme))); )
	{
		root = HKEY_CURRENT_USER;
		if (!MyRegGetStringValue(root, va("Software\\Classes\\%s", scheme), "", buffer, sizeof(buffer)))
		{
			root = HKEY_LOCAL_MACHINE;
			if (!MyRegGetStringValue(root, va("Software\\Classes\\%s", scheme), "", buffer, sizeof(buffer)))
				break;
		}

		//the scheme exists at least...
		if (!MyRegGetStringValue(root, va("Software\\Classes\\%s\\shell\\open\\command", scheme), "", buffer, sizeof(buffer)))
			break; //erk, missing.
		COM_Parse(buffer);
		if (!microsoft_accessU(com_token, ACCESS_READ))
			break;	//can't read it? doesn't exist?
		exec = COM_SkipPath(com_token);
		for (i = 0; exec[i]; i++)
			if (exec[i] == '_' || exec[i] == '.' || (exec[i] >= '0' && exec[i] <= '9'))
			{	//anything that looks like a revision number
				exec[i] = 0;
				break;
			}

		GetModuleFileNameW(NULL, enginebinaryw, countof(enginebinaryw)-1);
		narrowen(enginebinary, sizeof(enginebinary), enginebinaryw);
		me = COM_SkipPath(enginebinary);
		for (i = 0; me[i]; i++)
			if (me[i] == '_' || me[i] == '.' || (me[i] >= '0' && me[i] <= '9'))
			{	//anything that looks like a revision number
				me[i] = 0;
				break;
			}
		if (Q_strcasecmp(exec, me))
			break;	//looks like its set to something else.
	}

	if (s)
		return Z_StrDup(scheme);
    return NULL;
}
void Sys_DoFileAssociations(int elevated, const char *schemes)
{
	//elevated:
	//	0: console command
	//	1: running as an elevated/admin process
	//	2: register as current user only (do not show associations prompt).
	char command[1024];
	char scheme[64];
	const char *s;
	qboolean ok = true;
	HKEY root;

	//I'd do everything in current_user if I could, but windows sucks too much for that.
	//'registered applications' simply does not work in hkcu, we MUST use hklm for that.
	//if there's a registered application and we are not, we are unable to grab that association, ever.
	//thus we HAVE to do things to the local machine or we might as well not bother doing anything.
	//still, with a manifest not giving false success, if the user clicks 'no' to the UAC prompt, we'll write everything to the current user anyway, so if microsoft do ever fix things, then yay.
	//also, I hate the idea of creating a 'registered application' in globally without the file types it uses being local.

	//on xp, we use ONLY current user. no 'registered applications' means no 'registered applications bug', which means no need to use hklm at all.
	//in vista/7, we have to create stuff in local_machine. in which case we might as well put ALL associations in there. the ui stuff will allow user-specific settings, so this is not an issue other than the fact that it triggers uac.
	//in 8, we cannot programatically force ownership of our associations, so we might as well just use the ui method even for vista+7 instead of the ruder version.
	//in win10, the 'ui' stuff is just a quick popup to tell the user to configure defaults themselves. hopefully we can fall back on the regular associations for when the user didn't override anyting.
	if (qwinvermaj < 6)
		elevated = 2;

	root = (elevated>=2)?HKEY_CURRENT_USER:HKEY_LOCAL_MACHINE;

//	#define ASSOC_VERSION 2
#define ASSOCV "1"

	//register the basic demo class
	Q_snprintfz(command, sizeof(command), "Quake or QuakeWorld Demo");
	ok = ok & MyRegSetValue(root, "Software\\Classes\\"DISTRIBUTION"_DemoFile."ASSOCV, "", REG_SZ, command, strlen(command));
	Q_snprintfz(command, sizeof(command), "\"%s\",0", com_argv[0]);
	ok = ok & MyRegSetValue(root, "Software\\Classes\\"DISTRIBUTION"_DemoFile."ASSOCV"\\DefaultIcon", "", REG_SZ, command, strlen(command));
	Q_snprintfz(command, sizeof(command), "\"%s\" \"%%1\"", com_argv[0]);
	ok = ok & MyRegSetValue(root, "Software\\Classes\\"DISTRIBUTION"_DemoFile."ASSOCV"\\shell\\open\\command", "", REG_SZ, command, strlen(command));
	if (ok)
	{	//and now the extensions themselves...
		MyRegSetValue(root, "Software\\Classes\\.qtv", "", REG_SZ, DISTRIBUTION"_DemoFile."ASSOCV, strlen(DISTRIBUTION"_DemoFile."ASSOCV));
		MyRegSetValue(root, "Software\\Classes\\.mvd", "", REG_SZ, DISTRIBUTION"_DemoFile."ASSOCV, strlen(DISTRIBUTION"_DemoFile."ASSOCV));
		MyRegSetValue(root, "Software\\Classes\\.qwd", "", REG_SZ, DISTRIBUTION"_DemoFile."ASSOCV, strlen(DISTRIBUTION"_DemoFile."ASSOCV));
		MyRegSetValue(root, "Software\\Classes\\.dem", "", REG_SZ, DISTRIBUTION"_DemoFile."ASSOCV, strlen(DISTRIBUTION"_DemoFile."ASSOCV));
	}

	//register the basic map class. yeah, the command is the same as for demos. but the description is different!
	Q_snprintfz(command, sizeof(command), "Quake Map");
	ok = ok & MyRegSetValue(root, "Software\\Classes\\"DISTRIBUTION"_BSPFile."ASSOCV, "", REG_SZ, command, strlen(command));
	Q_snprintfz(command, sizeof(command), "\"%s\",0", com_argv[0]);
	ok = ok & MyRegSetValue(root, "Software\\Classes\\"DISTRIBUTION"_BSPFile."ASSOCV"\\DefaultIcon", "", REG_SZ, command, strlen(command));
	Q_snprintfz(command, sizeof(command), "\"%s\" \"%%1\"", com_argv[0]);
	ok = ok & MyRegSetValue(root, "Software\\Classes\\"DISTRIBUTION"_BSPFile."ASSOCV"\\shell\\open\\command", "", REG_SZ, command, strlen(command));
	if (ok)
	{	//and now the extensions themselves...
		MyRegSetValue(root, "Software\\Classes\\.bsp", "", REG_SZ, DISTRIBUTION"_BSPFile."ASSOCV, strlen(DISTRIBUTION"_BSPFile."ASSOCV));
		MyRegSetValue(root, "Software\\Classes\\.map", "", REG_SZ, DISTRIBUTION"_BSPFile."ASSOCV, strlen(DISTRIBUTION"_BSPFile."ASSOCV));
	}

	//register the basic uri scheme class
	Q_snprintfz(command, sizeof(command), "QuakeWorld Server");
	ok = ok & MyRegSetValue(root, "Software\\Classes\\"DISTRIBUTION"_Server."ASSOCV"", "", REG_SZ, command, strlen(command));
	ok = ok & MyRegSetValue(root, "Software\\Classes\\"DISTRIBUTION"_Server."ASSOCV"", "URL Protocol", REG_SZ, "", strlen(""));
	Q_snprintfz(command, sizeof(command), "\"%s\",0", com_argv[0]);
	ok = ok & MyRegSetValue(root, "Software\\Classes\\"DISTRIBUTION"_Server."ASSOCV"\\DefaultIcon", "", REG_SZ, command, strlen(command));
	Q_snprintfz(command, sizeof(command), "\"%s\" \"%%1\"", com_argv[0]);
	ok = ok & MyRegSetValue(root, "Software\\Classes\\"DISTRIBUTION"_Server."ASSOCV"\\shell\\open\\command", "", REG_SZ, command, strlen(command));
	if (ok)
	{	//and now the schemes themselves... (doesn't really use the same scheme stuff)
		for (s = schemes; (s=COM_ParseOut(s, scheme, sizeof(scheme))); )
		{
			Q_snprintfz(command, sizeof(command), "QuakeWorld Server");
			MyRegSetValue(root, va("Software\\Classes\\%s", scheme), "", REG_SZ, command, strlen(command));
			MyRegSetValue(root, va("Software\\Classes\\%s", scheme), "URL Protocol", REG_SZ, "", strlen(""));
			Q_snprintfz(command, sizeof(command), "\"%s\",0", com_argv[0]);
			MyRegSetValue(root, va("Software\\Classes\\%s\\DefaultIcon", scheme), "", REG_SZ, command, strlen(command));
			Q_snprintfz(command, sizeof(command), "\"%s\" \"%%1\"", com_argv[0]);
			MyRegSetValue(root, va("Software\\Classes\\%s\\shell\\open\\command", scheme), "", REG_SZ, command, strlen(command));
		}
	}


	//now try to get ourselves listed in windows' 'default programs' ui.
	Q_snprintfz(command, sizeof(command), "%s", FULLENGINENAME);
	ok = ok & MyRegSetValue(root, "Software\\"FULLENGINENAME"\\Capabilities", "ApplicationName", REG_SZ, command, strlen(command));
	Q_snprintfz(command, sizeof(command), "%s", FULLENGINENAME" is an awesome hybrid game engine able to run multiple Quake-compatible/derived games.");
	ok = ok & MyRegSetValue(root, "Software\\"FULLENGINENAME"\\Capabilities", "ApplicationDescription", REG_SZ, command, strlen(command));

	Q_snprintfz(command, sizeof(command), DISTRIBUTION"_DemoFile.1");
	ok = ok & MyRegSetValue(root, "Software\\"FULLENGINENAME"\\Capabilities\\FileAssociations", ".qtv", REG_SZ, command, strlen(command));
	ok = ok & MyRegSetValue(root, "Software\\"FULLENGINENAME"\\Capabilities\\FileAssociations", ".mvd", REG_SZ, command, strlen(command));
	ok = ok & MyRegSetValue(root, "Software\\"FULLENGINENAME"\\Capabilities\\FileAssociations", ".qwd", REG_SZ, command, strlen(command));
	ok = ok & MyRegSetValue(root, "Software\\"FULLENGINENAME"\\Capabilities\\FileAssociations", ".dem", REG_SZ, command, strlen(command));
//	ok = ok & MyRegSetValue(root, "Software\\"FULLENGINENAME"\\Capabilities\\FileAssociations", ".dm2", REG_SZ, command, strlen(command));

	Q_snprintfz(command, sizeof(command), DISTRIBUTION"_BSPFile.1");
	ok = ok & MyRegSetValue(root, "Software\\"FULLENGINENAME"\\Capabilities\\FileAssociations", ".bsp", REG_SZ, command, strlen(command));
	ok = ok & MyRegSetValue(root, "Software\\"FULLENGINENAME"\\Capabilities\\FileAssociations", ".map", REG_SZ, command, strlen(command));

//	ok = ok & MyRegSetValue(root, "Software\\"FULLENGINENAME"\\Capabilities\\FileAssociations", ".fmf", REG_SZ, DISTRIBUTION"_ManifestFile", strlen(DISTRIBUTION"_ManifestFile"));
//	ok = ok & MyRegSetValue(root, "Software\\"FULLENGINENAME"\\Capabilities\\MIMEAssociations", "application/x-ftemanifest", REG_SZ, DISTRIBUTION"_ManifestFile", strlen(DISTRIBUTION"_ManifestFile"));

	Q_snprintfz(command, sizeof(command), DISTRIBUTION"_Server."ASSOCV);
	for (s = schemes; (s=COM_ParseOut(s, scheme, sizeof(scheme))); )
	{
		ok = ok & MyRegSetValue(root, "Software\\"FULLENGINENAME "\\Capabilities\\UrlAssociations", scheme, REG_SZ, command, strlen(command));
	}
	
	Q_snprintfz(command, sizeof(command), "Software\\"FULLENGINENAME"\\Capabilities");
	ok = ok & MyRegSetValue(root, "Software\\RegisteredApplications", FULLENGINENAME, REG_SZ, command, strlen(command));

	//also try to add it to current user.
	if (root==HKEY_LOCAL_MACHINE)
		Sys_DoFileAssociations(2, schemes);

	//let the shell know that file associations changed (otherwise we might have to wait for a reboot)
	SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);

	if (!ok && root==HKEY_LOCAL_MACHINE)
	{
		ShellExecute(mainwindow, "runas", com_argv[0], va("-register_types \"%s\"", schemes), NULL, SW_SHOWNORMAL);
		return;
	}

	if (ok && root==HKEY_LOCAL_MACHINE)
	{
		//attempt to display the vista+ prompt (only way possible in win8, apparently)
		//note that in win10 this will supposedly just show a notification popup with the user required to configure it manually via control panel.
		qIApplicationAssociationRegistrationUI *aarui = NULL;

		CoInitialize(NULL);
		if (FAILED(CoCreateInstance(&qCLSID_ApplicationAssociationRegistrationUI, 0, CLSCTX_INPROC_SERVER, &qIID_IApplicationAssociationRegistrationUI, (LPVOID*)&aarui)))
			aarui = NULL;

		if (aarui)
		{
#define wideify2(a) L##a
#define wideify(a) wideify2(a)
			aarui->lpVtbl->LaunchAdvancedAssociationUI(aarui, wideify(FULLENGINENAME));
			aarui->lpVtbl->Release(aarui);
		}
		else
		{

/*
#define wideify2(a) L##a
#define wideify(a) wideify2(a)
			qOPENASINFO open_as_info = {0};
			open_as_info.pcszFile = L".mvd";
			open_as_info.pcszClass = wideify(DISTRIBUTION)L"_DemoFile.1";
			open_as_info.oaifInFlags = 8 | 2;//OAIF_FORCE_REGISTRATION | OAIF_REGISTER_EXT;
			if (pSHOpenWithDialog)
				pSHOpenWithDialog(NULL, &open_as_info);
			SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);
*/
		}
	}
}

/*
#ifdef _MSC_VER
#include <signal.h>
void VARGS Signal_Error_Handler(int i)
{
	int *basepointer;
	__asm {mov basepointer,ebp};
	Sys_Error("Received signal, offset was 0x%8x", basepointer[73]);
}
#endif
*/

extern char sys_language[64];

static int Sys_ProcessCommandline(char **argv, int maxargc, char *argv0)
{
	int argc = 0, i;
	wchar_t *wc = GetCommandLineW();
	unsigned char utf8cmdline[4096], *cl = utf8cmdline;
	narrowen(utf8cmdline, sizeof(utf8cmdline), wc);

//	argv[argc] = argv0;
//	argc++;

	while (*cl && (argc < maxargc))
	{
		while (*cl && *cl <= 32)
			cl++;

		if (*cl)
		{
			if (*cl == '\"')
			{
				cl++;

				argv[argc] = cl;
				argc++;

				while (*cl && *cl != '\"')
					cl++;
			}
			else
			{
				argv[argc] = cl;
				argc++;


				while (*cl && *cl > 32)
					cl++;
			}

			if (*cl)
			{
				*cl = 0;
				cl++;
			}
		}
	}
	if (argc < 1)
	{
		argv[0] = argv0;
		argc = 1;
	}
	for (i = 0; i < argc; i++)
		argv[i] = strdup(argv[i]);
	return i;
}

int MessageBoxU(HWND hWnd, char *lpText, char *lpCaption, UINT uType)
{
	wchar_t widecaption[256];
	wchar_t widetext[2048];
	widen(widetext, sizeof(widetext), lpText);
	widen(widecaption, sizeof(widecaption), lpCaption);
	return MessageBoxW(hWnd, widetext, widecaption, uType);
}

#ifdef WEBCLIENT
#ifndef GWLP_WNDPROC
#define GWLP_WNDPROC GWL_WNDPROC
#define SetWindowLongPtr SetWindowLong
#define LONG_PTR LONG
#endif
#ifndef BIF_NEWDIALOGSTYLE
#define BIF_NEWDIALOGSTYLE	0x00000040		//v5
#define BFFM_SETOKTEXT		(WM_USER + 105)	//v6
#define BFFM_SETEXPANDED	(WM_USER + 106)	//v6
#endif
static const IID qIID_IPersistFile	= {0x0000010BL, 0, 0, {0xc0,0,0,0,0,0,0,0x46}};

static WNDPROC omgwtfwhyohwhy;
static LRESULT CALLBACK stoopidstoopidstoopid(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
	switch (m)
	{
	case WM_NOTIFY:
		switch (((LPNMHDR)lp)->code)
		{
		case TVN_ENDLABELEDITW:
			{
				LRESULT r;
				NMTVDISPINFOW *fu = (NMTVDISPINFOW*)lp;
				NMTREEVIEWW gah;
				gah.action = TVC_UNKNOWN;
				gah.itemOld = fu->item;
				gah.itemNew = fu->item;
				gah.ptDrag.x = gah.ptDrag.y = 0;
				gah.hdr = fu->hdr;
				gah.hdr.code = TVN_SELCHANGEDW;
				r = CallWindowProcW(omgwtfwhyohwhy,w,m,wp,lp);
				CallWindowProcW(omgwtfwhyohwhy,w,WM_NOTIFY,wp,(LPARAM)&gah);
				return r;
			}
			break;
		case TVN_ENDLABELEDITA:
			{
				LRESULT r;
				NMTVDISPINFOA *fu = (NMTVDISPINFOA*)lp;
				NMTREEVIEWA gah;
				gah.action = TVC_UNKNOWN;
				gah.itemOld = fu->item;
				gah.itemNew = fu->item;
				gah.ptDrag.x = gah.ptDrag.y = 0;
				gah.hdr = fu->hdr;
				gah.hdr.code = TVN_SELCHANGEDA;
				r = CallWindowProcW(omgwtfwhyohwhy,w,m,wp,lp);
				CallWindowProcW(omgwtfwhyohwhy,w,WM_NOTIFY,wp,(LPARAM)&gah);
				return r;
			}
			break;
		case TVN_SELCHANGEDA:
		case TVN_SELCHANGEDW:
			break;
		}
		break;
	}
	return CallWindowProcW(omgwtfwhyohwhy,w,m,wp,lp);
}

struct egadsthisisretarded
{
	wchar_t title[MAX_OSPATH];
	char subdir[MAX_OSPATH];
	char parentdir[MAX_OSPATH];
	char statustext[MAX_OSPATH];
};

void FS_Directorize(char *fname, size_t fnamesize)
{
	size_t l = strlen(fname);
	if (!l)	//technically already a directory
		return;
	if (fname[l-1] == '\\' || fname[l-1] == '/')
		return;	//already a directory
	Q_strncatz(fname, "/", fnamesize);
}

static INT CALLBACK StupidBrowseCallbackProc(HWND hwnd, UINT uMsg, LPARAM lp, LPARAM pDatafoo) 
{	//'stolen' from microsoft's knowledge base.
	//required to work around microsoft being annoying.
	struct egadsthisisretarded *pData = (struct egadsthisisretarded*)pDatafoo;
//	char *foo;
	HWND edit = FindWindowEx(hwnd, NULL, "EDIT", NULL);
	HWND list;
//	OutputDebugString(va("got %u (%u)\n", uMsg, lp));
	switch(uMsg)
	{
	case BFFM_INITIALIZED:
		//combat windows putting new windows behind everything else if it takes a while for UAC prompts to go away
		SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE|SWP_NOSIZE);

		//combat windows bug where renaming something doesn't update the dialog's path
		list = FindWindowExW(hwnd, NULL, L"SHBROWSEFORFOLDER SHELLNAMESPACE CONTROL", NULL);
		if (list)
			omgwtfwhyohwhy = (WNDPROC)SetWindowLongPtr(list, GWLP_WNDPROC, (LONG_PTR)stoopidstoopidstoopid);

		{
			wchar_t szDir[MAX_PATH];
#ifndef _DEBUG
			extern qboolean	com_homepathenabled;
			//the standard location iiuc
			if (com_homepathenabled && pSHGetSpecialFolderPathW(NULL, szDir, CSIDL_PROGRAM_FILES, TRUE) && microsoft_accessW(szDir, ACCESS_READ | ACCESS_WRITE))
				;
			else if (microsoft_accessU("C:\\Games\\", ACCESS_READ | ACCESS_WRITE))
				widen(szDir, sizeof(szDir), "C:\\Games\\");
			else if (microsoft_accessU("C:\\", ACCESS_READ | ACCESS_WRITE))
				widen(szDir, sizeof(szDir), "C:\\");
			//if we're not an admin, install it somewhere else.
			else if (pSHGetSpecialFolderPathW(NULL, szDir, CSIDL_LOCAL_APPDATA, TRUE) && microsoft_accessW(szDir, ACCESS_READ | ACCESS_WRITE))
				;
			else
#endif
				if (GetCurrentDirectoryW(countof(szDir), szDir))// && microsoft_access(szDir, ACCESS_READ | ACCESS_WRITE))
					;
			SendMessageW(hwnd, BFFM_SETSELECTIONW, TRUE, (LPARAM)szDir);
			SendMessageW(hwnd, BFFM_SETEXPANDED, TRUE, (LPARAM)szDir);
			SendMessageW(hwnd, BFFM_SETOKTEXT, TRUE, (LPARAM)widen(szDir, sizeof(szDir), "Install"));
		}
		break;
	case BFFM_VALIDATEFAILEDA:
	case BFFM_VALIDATEFAILEDW:
		if (!microsoft_accessU(pData->parentdir, ACCESS_READ | ACCESS_WRITE))
		{
			MessageBoxU(hwnd, va("%s is not writable.", pData->parentdir), fs_gamename.string, 0);
			return 1;
		}
		if (edit)
		{
			wchar_t wide[256];
			GetWindowTextW(edit, wide, countof(wide));
			narrowen(pData->subdir, sizeof(pData->subdir), wide);
		}

		if (microsoft_accessU(va("%s%s", pData->parentdir, pData->subdir), ACCESS_READ))
			return MessageBoxU(hwnd, va("%s%s already exists!\nThis installer will (generally) not overwrite existing data files.\nIf you want to re-install, you must manually uninstall it first.\n\nContinue?", pData->parentdir, pData->subdir), fs_gamename.string, MB_ICONWARNING|MB_OKCANCEL|MB_TOPMOST) == IDCANCEL;
		else
			return MessageBoxU(hwnd, va("Install to %s%s ?", pData->parentdir, pData->subdir), fs_gamename.string, MB_OKCANCEL) == IDCANCEL;
	case BFFM_SELCHANGED: 
		{
			wchar_t wide[MAX_PATH*2+2];
			char *foo;
			if (pSHGetPathFromIDListW((LPITEMIDLIST)lp, wide))
			{
				narrowen(pData->parentdir, sizeof(pData->parentdir), wide);
				FS_Directorize(pData->parentdir, sizeof(pData->parentdir));

				//this'll make microsoft happy.
				while((foo = strchr(pData->parentdir, '/')))
					*foo = '\\';

				if (edit)
				{
					wchar_t wide[128];
					SetWindowTextW(edit, widen(wide, sizeof(wide), fs_gamename.string));
					SendMessageW(hwnd, BFFM_SETSTATUSTEXT, 0, (LPARAM)widen(wide, sizeof(wide), va("%s", pData->parentdir)));
				}
				else
					SendMessageW(hwnd, BFFM_SETSTATUSTEXT, 0, (LPARAM)widen(wide, sizeof(wide), va("%s%s", pData->parentdir, fs_gamename.string)));
			}
		}
		break;
//	case BFFM_IUNKNOWN:
//		break;
	}
	return 0;
}

LRESULT CALLBACK NoCloseWindowProc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
	if (m == WM_CLOSE)
		return 0;
	return DefWindowProc(w, m, wp, lp);
}

BOOL CopyFileU(const char *src, const char *dst, BOOL bFailIfExists)
{
	wchar_t wide1[2048];
	wchar_t wide2[2048];
	return CopyFileW(widen(wide1, sizeof(wide1), src), widen(wide2, sizeof(wide2), dst), bFailIfExists);
}

#ifdef WEBCLIENT
static qboolean Sys_DoInstall(void)
{
	extern ftemanifest_t *fs_manifest;
	char exepath[MAX_OSPATH];
	char newexepath[MAX_OSPATH];
	wchar_t wide[MAX_PATH];
	wchar_t wide2[MAX_PATH];
	char resultpath[MAX_OSPATH];
	BROWSEINFOW bi;
	LPITEMIDLIST il;
	struct egadsthisisretarded diediedie;

	if (!pSHGetSpecialFolderPathW)
	{
		MessageBoxU(NULL, "SHGetSpecialFolderPathW is not supported\n", fs_gamename.string, 0);
		return TRUE;
	}

	if (fs_manifest && fs_manifest->eula)
	{
		if (MessageBoxU(NULL, fs_manifest->eula, fs_gamename.string, MB_OKCANCEL|MB_TOPMOST|MB_DEFBUTTON2) != IDOK)
			return TRUE;
	}

	Q_strncpyz(diediedie.subdir, fs_gamename.string, sizeof(diediedie.subdir));
	_snwprintf(diediedie.title, countof(diediedie.title), L"Where would you like to install %s to?", widen(wide, sizeof(wide), fs_gamename.string));
	GetCurrentDirectoryW(countof(wide)-1, wide);

	memset(&bi, 0, sizeof(bi));
	bi.hwndOwner = mainwindow; //note that this is usually still null
	bi.pidlRoot = NULL;
	bi.pszDisplayName = wide;
	bi.lpszTitle = diediedie.title;
	bi.ulFlags = BIF_RETURNONLYFSDIRS|BIF_STATUSTEXT | BIF_EDITBOX|BIF_NEWDIALOGSTYLE|BIF_VALIDATE;
	bi.lpfn = StupidBrowseCallbackProc;
	bi.lParam = (LPARAM)&diediedie;
	bi.iImage = 0;

	il = pSHBrowseForFolderW?pSHBrowseForFolderW(&bi):NULL;
	if (il)
	{
		pSHGetPathFromIDListW(il, wide);
		CoTaskMemFree(il);
	}
	else
		return true;
	narrowen(resultpath, sizeof(resultpath), wide);

	FS_Directorize(resultpath, sizeof(resultpath));
	if (*diediedie.subdir)
	{
		Q_strncatz(resultpath, diediedie.subdir, sizeof(resultpath));
		FS_Directorize(resultpath, sizeof(resultpath));
	}

	FS_CreateBasedir(resultpath);

	GetModuleFileNameW(NULL, wide, countof(wide));
	narrowen(exepath, sizeof(exepath), wide);
	FS_SystemPath(va("%s.exe", fs_gamename.string), FS_ROOT, newexepath, sizeof(newexepath));
	CopyFileU(exepath, newexepath, FALSE);

	/*the game can now be run (using regular autoupdate stuff), but most installers are expected to install the data instead of just more downloaders, so lets do that with a 'nice' progress box*/
	{
		HINSTANCE hInstance = NULL;
		HWND progress, label, wnd;
		WNDCLASS wc;
		RECT ca;
		int sh;
		int pct = -100;
		char fname[MAX_OSPATH];
		memset(&wc, 0, sizeof(wc));
		wc.style = 0;
		wc.lpfnWndProc		= NoCloseWindowProc;//Progress_Wnd;
		wc.hInstance		= hInstance;
		wc.hCursor			= LoadCursor (NULL,IDC_ARROW);
		wc.hbrBackground	= (void *)COLOR_WINDOW;
		wc.lpszClassName	= "FTEPROG";
		RegisterClass(&wc);

		ca.right = GetSystemMetrics(SM_CXSCREEN);
		ca.bottom = GetSystemMetrics(SM_CYSCREEN);

		mainwindow = wnd = CreateWindowEx(0, wc.lpszClassName, va("%s Installer",  fs_gamename.string), 0, (ca.right-320)/2, (ca.bottom-100)/2, 320, 100, NULL, NULL, hInstance, NULL);

		GetClientRect(wnd, &ca); 
		sh = GetSystemMetrics(SM_CYVSCROLL);

		Sys_LoadLibrary("comctl32.dll", NULL);
//		InitCommonControls();

		label = CreateWindow("STATIC","", WS_CHILD | WS_VISIBLE | SS_PATHELLIPSIS, sh, ((ca.bottom-ca.top-sh)/3), ca.right-ca.left-2*sh, sh, wnd, NULL, hInstance, NULL);
		progress = CreateWindowEx(0, PROGRESS_CLASS, NULL, WS_CHILD | WS_VISIBLE | PBS_SMOOTH, sh, ((ca.bottom-ca.top-sh)/3)*2, ca.right-ca.left-2*sh, sh, wnd, NULL, hInstance, NULL);

		ShowWindow(wnd, SW_NORMAL);
		SetWindowPos(wnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE|SWP_NOSIZE);

		SendMessage(progress, PBM_SETRANGE32, 0, 10000);
		*fname = 0;
		HTTP_CL_Think(NULL, NULL);
		while(FS_DownloadingPackage())
		{
			MSG msg;
			char *cur = cls.download?COM_SkipPath(cls.download->localname):"Please Wait";
			int newpct = cls.download?cls.download->percent*100:0;

			if (cls.download && cls.download->sizeunknown)
			{
				//marquee needs manifest bollocks in order to work. so lets just not bother.
				float time = Sys_DoubleTime();
				newpct = 10000 * (time - (int)time);
				if ((int)time & 1)
					newpct = 10000 - newpct;
			}

			if (Q_strcmp(fname, cur))
			{
				Q_strncpyz(fname, cur, sizeof(fname));
				SetWindowText(label, fname);
			}
			if (pct != newpct)
			{
				SendMessage(progress, PBM_SETPOS, pct, 0);
				pct = newpct;
			}

			while (PeekMessage (&msg, NULL, 0, 0, PM_REMOVE))
				DispatchMessage (&msg);

			Sleep(10);
			HTTP_CL_Think(NULL, NULL);
		}
		DestroyWindow(progress);
		DestroyWindow(wnd);
		UnregisterClass("FTEPROG", hInstance);
		mainwindow = NULL;
	}

	/*create startmenu icon*/
	if (MessageBoxU(NULL, va("Create start-menu icon for %s?", fs_gamename.string), fs_gamename.string, MB_YESNO|MB_ICONQUESTION|MB_TOPMOST) == IDYES)
	{
		HRESULT hres;
		IShellLinkW *psl;
		hres = CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &qIID_IShellLinkW, (LPVOID*)&psl);
		if (SUCCEEDED(hres))
		{
			char startmenu[MAX_OSPATH];
			WCHAR wsz[MAX_PATH];
			IPersistFile *ppf;
			widen(wsz, sizeof(wsz), newexepath);
			psl->lpVtbl->SetPath(psl, wsz);
			widen(wsz, sizeof(wsz), resultpath);
			psl->lpVtbl->SetWorkingDirectory(psl, wsz);
			hres = psl->lpVtbl->QueryInterface(psl, &qIID_IPersistFile, (LPVOID*)&ppf);
			if (SUCCEEDED(hres) && pSHGetSpecialFolderPathW(NULL, wsz, CSIDL_COMMON_PROGRAMS, TRUE))
			{
				WCHAR wsz[MAX_PATH];
				narrowen(startmenu, sizeof(startmenu), wsz);
				widen(wsz, sizeof(wsz), va("%s/%s.lnk", startmenu, fs_gamename.string));
				hres = ppf->lpVtbl->Save(ppf, wsz, TRUE);
				if (hres == E_ACCESSDENIED && pSHGetSpecialFolderPathW(NULL, wsz, CSIDL_PROGRAMS, TRUE))
				{
					narrowen(startmenu, sizeof(startmenu), wsz);
					widen(wsz, sizeof(wsz), va("%s/%s.lnk", startmenu, fs_gamename.string));
					hres = ppf->lpVtbl->Save(ppf, wsz, TRUE);
				}
				ppf->lpVtbl->Release(ppf);
			}
			psl->lpVtbl->Release(psl);
		}
	}

	//now start it up properly.
	ShellExecuteW(mainwindow, L"open", widen(wide, sizeof(wide), newexepath), Q_strcasecmp(fs_manifest->installation, "quake")?L"":L"+sys_register_file_associations", widen(wide2, sizeof(wide2), resultpath), SW_SHOWNORMAL);
	return true;
}
qboolean Sys_RunInstaller(void)
{
	HINSTANCE ch;
	char exepath[MAX_OSPATH];
	if (COM_CheckParm("-doinstall"))
		return Sys_DoInstall();
	if (!com_installer)
		return false;
	if (MessageBoxU(NULL, va("%s is not installed. Install now?", fs_gamename.string), fs_gamename.string, MB_OKCANCEL|MB_ICONQUESTION|MB_TOPMOST) == IDOK)
	{
		GetModuleFileName(NULL, exepath, sizeof(exepath));
		ch = ShellExecute(mainwindow, "runas", com_argv[0], va("%s -doinstall", COM_Parse(GetCommandLine())), NULL, SW_SHOWNORMAL);
		if ((qintptr_t)ch > 32)
			return true;	//succeeded. should quit out.
		return Sys_DoInstall();	//if it failed, try doing it with the current privileges
	}
	return true;
}
#endif

#define RESLANG MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_UK)
static const char *Sys_FindManifest(void)
{
	const char *fmf;
	HRSRC hdl = FindResource(NULL, MAKEINTRESOURCE(1), RT_RCDATA);
	HGLOBAL hgl = LoadResource(NULL, hdl);
	fmf = LockResource(hgl);
//	MessageBox(NULL, fmf, "Embedded manifest", 0);
	return fmf;
}

//size info that microsoft recommends
static const struct
{
	int width;
	int height;
	int bpp;
} icosizes[] = {
//	{96, 96, 32},
//	{48, 48, 32},
//	{32, 32, 32},
//	{16, 16, 32},
//	{16, 16, 4},
//	{48, 48, 4},
//	{32, 32, 4},
//	{16, 16, 1},
//	{48, 48, 1},
//	{32, 32, 1},
	{256, 256, 32}	//vista!
};
//dates back to 16bit windows. bah.
#pragma pack(push)
#pragma pack(2)
typedef struct
{
	WORD idReserved;
	WORD idType;
	WORD idCount;
	struct
	{
		BYTE  bWidth;
		BYTE  bHeight;
		BYTE  bColorCount;
		BYTE  bReserved;
		WORD  wPlanes;
		WORD  wBitCount;
		DWORD dwBytesInRes;
		WORD  nId;
	} idEntries[sizeof(icosizes)/sizeof(icosizes[0])];
} icon_group_t;
#pragma pack(pop)

static void Sys_MakeInstaller(const char *name)
{
	vfsfile_t *filehandle;
	qbyte *filedata;
	unsigned int filelen;
	char *error = NULL;
	char *warn = NULL;
	HANDLE bin;
	char ourname[MAX_OSPATH];
	char newname[MAX_OSPATH];
	char tmpname[MAX_OSPATH];

	Q_snprintfz(newname, sizeof(newname), "%s.exe", name);
	Q_snprintfz(tmpname, sizeof(tmpname), "tmp.exe");

	GetModuleFileName(NULL, ourname, sizeof(ourname));

	if (!CopyFile(ourname, tmpname, FALSE))
		error = va("\"%s\" already exists or cannot be written", tmpname);

	if (!(bin = BeginUpdateResource(tmpname, FALSE)))
		error = "BeginUpdateResource failed";
	else
	{
		filehandle = VFSOS_Open(va("%s.png", name), "rb");
		if (filehandle)
		{
			icon_group_t icondata;
			qbyte *rgbadata;
			int imgwidth, imgheight;
			int iconid = 1;
			uploadfmt_t format;
			memset(&icondata, 0, sizeof(icondata));
			icondata.idType = 1;
			filelen = VFS_GETLEN(filehandle);
			filedata = BZ_Malloc(filelen);
			VFS_READ(filehandle, filedata, filelen);
			VFS_CLOSE(filehandle);

			//nuke existing icons.
			UpdateResource(bin, RT_GROUP_ICON, MAKEINTRESOURCE(1), RESLANG, NULL, 0);
			UpdateResource(bin, RT_GROUP_ICON, MAKEINTRESOURCE(2), RESLANG, NULL, 0);
//			UpdateResource(bin, RT_GROUP_ICON, MAKEINTRESOURCE(3), RESLANG, NULL, 0);

			rgbadata = ReadRawImageFile(filedata, filelen, &imgwidth, &imgheight, &format, true, va("%s.png", name));
			if (!rgbadata)
				error = "unable to read icon image";
			else
			{
				void *data = NULL;
				unsigned int datalen = 0;
				unsigned int i;
				extern cvar_t gl_lerpimages;
				gl_lerpimages.ival = 1;
				for (i = 0; i < sizeof(icosizes)/sizeof(icosizes[0]); i++)
				{
					unsigned int x,y;
					if (icosizes[i].width > imgwidth || icosizes[i].height > imgheight)
						continue;	//ignore icons if they're bigger than the original icon.

					if (icosizes[i].bpp == 32 && icosizes[i].width >= 128 && icosizes[i].height >= 128 && icosizes[i].width == imgwidth && icosizes[i].height == imgheight)
					{	//png compression. oh look. we originally loaded a png!
						data = filedata;
						datalen = filelen;
					}
					else
					{
						//generate the bitmap info
						BITMAPV4HEADER *bi;
						qbyte *out, *outmask;
						qbyte *in, *inrow;
						unsigned int outidx;

						bi = data = Z_Malloc(sizeof(*bi) + icosizes[i].width * icosizes[i].height * 5 + icosizes[i].height*4);
						memset(bi,0, sizeof(BITMAPINFOHEADER));
						bi->bV4Size				= sizeof(BITMAPINFOHEADER);
						bi->bV4Width			= icosizes[i].width;
						bi->bV4Height			= icosizes[i].height * 2;
						bi->bV4Planes			= 1;
						bi->bV4BitCount			= icosizes[i].bpp;
						bi->bV4V4Compression	= BI_RGB;
						bi->bV4ClrUsed			= (icosizes[i].bpp>=32?0:(1u<<icosizes[i].bpp));

						datalen = bi->bV4Size;
						out = (qbyte*)data + datalen;
						datalen += ((icosizes[i].width*icosizes[i].bpp/8+3)&~3) * icosizes[i].height;
						outmask = (qbyte*)data + datalen;
						datalen += ((icosizes[i].width+31)&~31)/8 * icosizes[i].height;

						in = Image_ResampleTexture(format, rgbadata, imgwidth, imgheight, NULL, icosizes[i].width, icosizes[i].height);

						inrow = in;
						outidx = 0;
						if (icosizes[i].bpp == 32)
						{
							for (y = 0; y < icosizes[i].height; y++)
							{
								inrow = in + 4*icosizes[i].width*(icosizes[i].height-1-y);
								for (x = 0; x < icosizes[i].width; x++)
								{
									if (inrow[3] == 0)	//transparent
										outmask[outidx>>3] |= 1u<<(outidx&7);
									else
									{
										out[0] = inrow[2];
										out[1] = inrow[1];
										out[2] = inrow[0];
									}
									out += 4;
									outidx++;
									inrow += 4;
								}
								if (x & 3)
									out += 4 - (x&3);
								outidx = (outidx + 31)&~31;
							}
						}
					}

					if (!error && !UpdateResource(bin, RT_ICON, MAKEINTRESOURCE(iconid), 0, data, datalen))
						error = "UpdateResource failed (icon data)";

					//and make a copy of it in the icon list
					icondata.idEntries[icondata.idCount].bWidth = (icosizes[i].width<256)?icosizes[i].width:0;
					icondata.idEntries[icondata.idCount].bHeight = (icosizes[i].height<256)?icosizes[i].height:0;
					icondata.idEntries[icondata.idCount].wBitCount = icosizes[i].bpp;
					icondata.idEntries[icondata.idCount].wPlanes = 1;
					icondata.idEntries[icondata.idCount].bColorCount = (icosizes[i].bpp>=8)?0:(1u<<icosizes[i].bpp);
					icondata.idEntries[icondata.idCount].dwBytesInRes = datalen;
					icondata.idEntries[icondata.idCount].nId = iconid++;
					icondata.idCount++;
				}
			}

			if (!error && !UpdateResource(bin, RT_GROUP_ICON, MAKEINTRESOURCE(IDI_ICON1), RESLANG, &icondata, (qbyte*)&icondata.idEntries[icondata.idCount] - (qbyte*)&icondata))
				error = "UpdateResource failed (icon group)";
			BZ_Free(filedata);
		}
		else
			warn = va("%s.png not found", name);

		filehandle = VFSOS_Open(va("%s.fmf", name), "rb");
		if (filehandle)
		{
			filelen = VFS_GETLEN(filehandle);
			filedata = BZ_Malloc(filelen+1);
			filedata[filelen] = 0;
			VFS_READ(filehandle, filedata, filelen);
			VFS_CLOSE(filehandle);
			if (!error && !UpdateResource(bin, RT_RCDATA, MAKEINTRESOURCE(1), 0, filedata, filelen+1))
				error = "UpdateResource failed (manicfest)";
			BZ_Free(filedata);
		}
		else
			error = va("%s.fmf not found in working directory", name);

		if (!EndUpdateResource(bin, !!error) && !error)
			error = "EndUpdateResource failed. Check access permissions.";

		DeleteFile(newname);
		MoveFile(tmpname, newname);
	}

	if (!error)
		error = warn;

	if (error)
	{
		Sys_Printf("%s", error);
		Sys_Error("%s", error);
	}
}
#endif

#if defined(_MSC_VER) && defined(_AMD64_)
#pragma optimize( "", off)	//64bit msvc sucks and falls over when trying to inline Host_Frame
#endif
#ifdef __GNUC__
__attribute__((visibility("default")))
#endif
int WINAPI WinMain (HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow)
{
//    MSG				msg;
	quakeparms_t	parms;
	double			time, oldtime, newtime;
	char	cwd[1024], bindir[1024];
	const char *qtvfile = NULL;
	char lang[32];
	char ctry[32];
	int c;

	/* previous instances do not exist in Win32 */
	if (hPrevInstance)
		return EXIT_FAILURE;

	/* determine if we're on nt early, so we don't do the wrong thing when checking commandlines */
	{
		OSVERSIONINFOA vinfo;
		vinfo.dwOSVersionInfoSize = sizeof(vinfo);
		if (GetVersionExA (&vinfo))
			WinNT = vinfo.dwPlatformId == VER_PLATFORM_WIN32_NT;
	}

#if defined(_DEBUG) && defined(_MSC_VER) && defined(MULTITHREAD)
	Sys_SetThreadName(-1, "main thread");
#endif

	memset(&parms, 0, sizeof(parms));

	/*work around potentially serious windows flaw loading dlls from the current directory, by loading a dll...*/
	{
		BOOL (WINAPI *pSetDllDirectoryW)(LPCWSTR lpPathName);
		dllfunction_t ffsfuncs[] = {{(void*)&pSetDllDirectoryW, "SetDllDirectoryW"}, {NULL,NULL}};
		if (Sys_LoadLibrary("kernel32.dll", ffsfuncs))
			pSetDllDirectoryW(L"");	//disables it (null for 'use working directory')
	}
	{	//FTESurf Patch 1454: a long single-call load (surf_quarantine's first: ~5 s in the hl2 plugin's BSP loader after
		//the CS:GO mount) must not turn the window into Windows' "Not Responding" ghost; Sys_KeepAlive covers the warm-up only
		void (WINAPI *pDisableProcessWindowsGhosting)(void);
		dllfunction_t ghostfuncs[] = {{(void*)&pDisableProcessWindowsGhosting, "DisableProcessWindowsGhosting"}, {NULL,NULL}};
		if (Sys_LoadLibrary("user32.dll", ghostfuncs))
			pDisableProcessWindowsGhosting();
	}

	Win7_Init();

#ifdef _MSC_VER
#if _M_IX86_FP >= 1
	{
		int idedx;
		char cpuname[13];
		/*I'm not going to check to make sure cpuid works.*/
		__asm
		{
			xor eax, eax
			cpuid
			mov dword ptr [cpuname+0],ebx
			mov dword ptr [cpuname+4],edx
			mov dword ptr [cpuname+8],ecx
		}
		cpuname[12] = 0;
		__asm
		{
			mov eax, 0x1
			cpuid
			mov idedx, edx
		}
#if _M_IX86_FP >= 2
		if (!(idedx&(1<<26)))
			MessageBox(NULL, "This is an SSE2 optimised build, and your cpu doesn't seem to support it", DISTRIBUTION, 0);
		else
#endif
			  if (!(idedx&(1<<25)))
				MessageBox(NULL, "This is an SSE optimised build, and your cpu doesn't seem to support it", DISTRIBUTION, 0);
	}
#endif
#endif

	//nettest (crash diag): register the crash-address logger UNCONDITIONALLY + process-wide (vectored) so a
	//segfault records its faulting address even in release (where the CATCHCRASH __try below is compiled out).
	{
		PVOID (WINAPI *pAVEHlog)(ULONG, PVECTORED_EXCEPTION_HANDLER);
		dllfunction_t avehlogfuncs[] = {{(void*)&pAVEHlog, "AddVectoredExceptionHandler"}, {NULL,NULL}};
		if (Sys_LoadLibrary("kernel32.dll", avehlogfuncs) && pAVEHlog)
			pAVEHlog(1, nettest_CrashAddrLogger);
	}
#ifndef CATCHCRASH
	{	//FTESurf Patch 2976, with some stack kept back so that running out of it is reported as well
		BOOL (WINAPI *pSetThreadStackGuarantee)(PULONG);
		ULONG keep = 64*1024;
		dllfunction_t guar[] = {{(void*)&pSetThreadStackGuarantee, "SetThreadStackGuarantee"}, {NULL,NULL}};
		if (Sys_LoadLibrary("kernel32.dll", guar) && pSetThreadStackGuarantee)
			pSetThreadStackGuarantee(&keep);
		sys_crashnext = SetUnhandledExceptionFilter(Sys_CrashReport);
	}
#endif
#ifdef CATCHCRASH
	LoadLibraryU ("DBGHELP");	//heap corruption can prevent loadlibrary from working properly, so do this in advance.
#ifdef MSVC_SEH
	__try
#else
	{
		PVOID (WINAPI *pAddVectoredExceptionHandler)(ULONG	FirstHandler,	PVECTORED_EXCEPTION_HANDLER VectoredHandler);
		dllfunction_t dbgfuncs[] = {{(void*)&pAddVectoredExceptionHandler, "AddVectoredExceptionHandler"}, {NULL,NULL}};
		if (Sys_LoadLibrary("kernel32.dll", dbgfuncs) && pAddVectoredExceptionHandler)
			pAddVectoredExceptionHandler(0, nonmsvc_CrashExceptionHandler);
	}
#endif
#endif
	{
/*
#ifndef _DEBUG
#ifdef _MSC_VER
		signal (SIGFPE,	Signal_Error_Handler);
		signal (SIGILL,	Signal_Error_Handler);
		signal (SIGSEGV,	Signal_Error_Handler);
#endif
#endif
*/
		global_hInstance = hInstance;
		global_nCmdShow = nCmdShow;

#ifdef RESTARTTEST
		setjmp (restart_jmpbuf);
#endif

		if (WinNT)
		{
			wchar_t widebindir[1024];
			GetModuleFileNameW(NULL, widebindir, sizeof(widebindir)/sizeof(widebindir[0])-1);
			narrowen(bindir, sizeof(bindir)-1, widebindir);
		}
		else
			GetModuleFileNameA(NULL, bindir, sizeof(bindir)-1);
		parms.argc = Sys_ProcessCommandline(sys_argv, MAX_NUM_ARGVS, bindir);
		*COM_SkipPath(bindir) = 0;
		parms.argv = (const char **)sys_argv;

		parms.binarydir = bindir;
		COM_InitArgv (parms.argc, parms.argv);

#ifdef PLUGINS
		c = COM_CheckParm("--plugwrapper");
		if (c)
		{
			int (QDECL *thefunc) (void);
			dllhandle_t *lib;
			host_parms = parms;//not really initialising, but the filesystem needs it
			lib = Sys_LoadLibrary(com_argv[c+1], NULL);
			if (lib)
			{
				thefunc = Sys_GetAddressForName(lib, com_argv[c+2]);
				if (thefunc)
					return thefunc();
			}
			MessageBox(NULL, "Unable to start up plugin wrapper", FULLENGINENAME, 0);
			return EXIT_FAILURE;
		}
#endif

		c = COM_CheckParm("-qcdebug");
		if (c)
			isPlugin = 3;
		else
		{
			c = COM_CheckParm("-plugin");
			if (c)
			{
				if (c < com_argc && !strcmp(com_argv[c+1], "qcdebug"))
					isPlugin = 2;
				else
					isPlugin = 1;
			}
			else
				isPlugin = 0;
		}

		c = COM_CheckParm("-register_types");
		if (c)
		{
			Sys_DoFileAssociations(1, (c+1 < com_argc)?com_argv[c+1]:NULL);
			return EXIT_SUCCESS;
		}
		/*
		else if (!isPlugin)
		{
			if (MyRegGetIntValue(HKEY_CURRENT_USER, "Software\\"FULLENGINENAME, "filetypes", -1) != ASSOC_VERSION)
			{
				DWORD dw = ASSOC_VERSION;
				if (IDYES == MessageBox(NULL, "Register file associations?", "FTE First Start", MB_YESNO))
					Sys_DoFileAssociations(0);
				MyRegSetValue(HKEY_CURRENT_USER, "Software\\"FULLENGINENAME, "filetypes", REG_DWORD, &dw, sizeof(dw)); 
			}
		}
		*/

#if defined(CATCHCRASH) && defined(MULTITHREAD)
#ifdef _MSC_VER
		if (COM_CheckParm("-watchdog"))
			watchdogthread = Sys_CreateThread("watchdog", watchdogthreadfunction, NULL, 0, 0); 
#endif
#endif

		if (isPlugin==1)
		{
			printf("status Starting up!\n");
			fflush(stdout);
		}

		if (COM_CheckParm("--version") || COM_CheckParm("-v"))
		{
			printf("version: %s\n", version_string());
			return EXIT_SUCCESS;
		}
		if (COM_CheckParm("-outputdebugstring"))
			debugout = true;

		if (WinNT)
		{
			wchar_t wcwd[MAX_OSPATH];
			if (!GetCurrentDirectoryW (sizeof(wcwd)/sizeof(wchar_t), wcwd))
				Sys_Error ("Couldn't determine current directory");
			narrowen(cwd, sizeof(cwd), wcwd);
		}
		else
		{
			if (!GetCurrentDirectoryA (sizeof(cwd), cwd))
				Sys_Error ("Couldn't determine current directory");
		}

#ifdef WEBCLIENT
		c = COM_CheckParm("-makeinstaller");
		if (c)
		{
			Sys_MakeInstaller(parms.argv[c+1]);
			return EXIT_SUCCESS;
		}
		parms.manifest = Sys_FindManifest();
#endif

		if (parms.argc >= 2)
		{
			if (*parms.argv[1] != '-' && *parms.argv[1] != '+')
			{
				char *e;

				if (parms.argc == 2 && !strchr(parms.argv[1], '\"') && !strchr(parms.argv[1], ';') && !strchr(parms.argv[1], '\n') && !strchr(parms.argv[1], '\r'))
				{
					HWND old;
					qtvfile = parms.argv[1];

					old = FindWindowW(L"FTEGLQuake", NULL);
					if (!old)
						old = FindWindowW(L"FTED3D11QUAKE", NULL);
					if (!old)
						old = FindWindowW(L"FTED3D9QUAKE", NULL);
					if (!old)
						old = FindWindowW(L"FTED3D8QUAKE", NULL);
					if (old)
					{
						COPYDATASTRUCT cds;
						cds.dwData = FS_COPYDATA_OWN;
						cds.cbData = strlen(qtvfile);
						cds.lpData = (void*)qtvfile;
						if (SendMessage(old, WM_COPYDATA, (WPARAM)GetDesktopWindow(), (LPARAM)&cds))
						{
							Sleep(10*1000);	//sleep for 10 secs so the real engine has a chance to open it, if the program that gave it is watching to see if we quit.
							return EXIT_SUCCESS;	//message sent.
						}
					}
				}
				else
				{
					MessageBox(NULL, va("Invalid commandline:\n%s", lpCmdLine), FULLENGINENAME, 0);
					return EXIT_FAILURE;
				}

				GetModuleFileName(NULL, cwd, sizeof(cwd)-1);
				for (e = cwd+strlen(cwd)-1; e >= cwd; e--)
				{
					if (*e == '/' || *e == '\\')
					{
						*e = 0;
						break;
					}
				}
			}
		}

		//98+/nt4+
		if (GetLocaleInfo(LOCALE_USER_DEFAULT, LOCALE_SISO639LANGNAME, lang, sizeof(lang)) > 0)
		{
			if (GetLocaleInfoA(LOCALE_USER_DEFAULT, LOCALE_SISO3166CTRYNAME, ctry, sizeof(ctry)) > 0)
				Q_snprintfz(sys_language, sizeof(sys_language), "%s_%s", lang, ctry); 
			else
				Q_snprintfz(sys_language, sizeof(sys_language), "%s", lang); 
		}

		TL_InitLanguages(parms.binarydir);
		//tprints are now allowed

		if (*cwd && cwd[strlen(cwd)-1] != '\\' && cwd[strlen(cwd)-1] != '/')
			Q_strncatz(cwd, "/", sizeof(cwd));

		parms.basedir = cwd;

		parms.argc = com_argc;
		parms.argv = com_argv;

#if !defined(CLIENTONLY) && !defined(SERVERONLY)
		if (COM_CheckParm ("-dedicated"))
			isDedicated = true;
	#ifdef SUBSERVERS
		if (COM_CheckParm("-clusterslave"))
		{
			isDedicated = isClusterSlave = true;
#ifdef _DEBUG
			MessageBox(0, "New cluster slave starting\nAttach to process now, if desired.", "FTEQW Debug Build", 0);
#endif
			SSV_SetupControlPipe(Sys_GetStdInOutStream(), false);
		}
	#endif
#endif

		if (isDedicated)
		{
#if !defined(CLIENTONLY)
			if (!Sys_InitTerminal())
				Sys_Error ("Couldn't allocate dedicated server console");
#endif
		}

		if (!Sys_Startup_CheckMem(&parms))
			Sys_Error ("Not enough memory free; check disk space\n");

//		FS_ChangeGame(NULL, true, true);
//		if (Sys_CheckUpdated(bindir, sizeof(bindir)))
//			return true;


#ifndef CLIENTONLY
		if (isDedicated)	//compleate denial to switch to anything else - many of the client structures are not initialized.
		{
			float delay;

			SV_Init (&parms);

			delay = SV_Frame();

			while (1)
			{
				if (!isDedicated)
					Sys_Error("Dedicated was cleared");
				NET_Sleep(delay, false);
				delay = SV_Frame();
			}
			return EXIT_FAILURE;
		}
#endif

		tevent = CreateEvent(NULL, FALSE, FALSE, NULL);
		if (!tevent)
			Sys_Error ("Couldn't create event");

#ifdef SERVERONLY
		Sys_Printf ("SV_Init\n");
		SV_Init(&parms);
#else
		Sys_Printf ("Host_Init\n");
		Host_Init (&parms);
#endif

		oldtime = Sys_DoubleTime ();

	//client console should now be initialized.

		#ifndef MINGW
		#if _MSC_VER > 1200
		Win7_TaskListInit();
		#endif
		#endif

		if (isPlugin==1)
		{
			printf("status Running!\n");
			fflush(stdout);
		}

		/* main window message loop */
		while (1)
		{
#ifdef CATCHCRASH
			watchdogframe++;
#endif
			if (isDedicated)
			{
	#ifndef CLIENTONLY
				float delay;

			// find time passed since last cycle
				newtime = Sys_DoubleTime ();
				time = newtime - oldtime;
				oldtime = newtime;

				delay = SV_Frame ();

				NET_Sleep(delay, false);
	#else
				Sys_Error("wut?");
	#endif
			}
			else
			{
	#ifndef SERVERONLY
				double sleeptime;
				newtime = Sys_DoubleTime ();
				time = newtime - oldtime;
				sleeptime = Host_Frame (time);
				oldtime = newtime;

				SetHookState(vid.activeapp);

				/*sleep if its not yet time for a frame*/
				if (sleeptime)
					Sys_FramePacedWait(sleeptime);
	#else
				Sys_Error("wut?");
	#endif
			}
		}
	}
#ifdef CATCHCRASH
#ifdef MSVC_SEH
	__except (CrashExceptionHandler(false, GetExceptionCode(), GetExceptionInformation()))
	{
		return EXIT_FAILURE;
	}
#endif
#endif

	/* return success of application */
	return EXIT_FAILURE;
}
#ifdef _MSC_VER
#pragma optimize( "", on)	//revert back to default optimisations again.
#endif

#if 0	//define this if you're somehow getting windows' consle subsystem instead of the proper windows one
int __cdecl main(void)
{
	char *cmdline;
	FreeConsole();
	cmdline = GetCommandLine();
	while (*cmdline && *cmdline == ' ')
		cmdline++;
	if (*cmdline == '\"')
	{
		cmdline++;
		while (*cmdline && *cmdline != '\"')
			cmdline++;
		if (*cmdline == '\"')
			cmdline++;
	}
	else
	{
		while (*cmdline && *cmdline != ' ')
			cmdline++;
	}
	return WinMain(GetModuleHandle(NULL), NULL, cmdline, SW_NORMAL);
}
#endif 

//now queries at startup and then caches, to avoid mode changes from giving weird results.
qboolean Sys_GetDesktopParameters(int *width, int *height, int *bpp, int *refreshrate)
{
	*width = desktopsettings.width;
	*height = desktopsettings.height;
	*bpp = desktopsettings.bpp;
	*refreshrate = desktopsettings.rate;
	return true;
}

static void Sys_QueryDesktopParameters(void)
{
	HDC hdc;

	hdc = GetDC(NULL);

	desktopsettings.width = GetDeviceCaps(hdc, HORZRES);
	desktopsettings.height = GetDeviceCaps(hdc, VERTRES);
	desktopsettings.bpp = GetDeviceCaps(hdc, BITSPIXEL);
	desktopsettings.rate = GetDeviceCaps(hdc, VREFRESH);

	if (desktopsettings.rate == 1)
		desktopsettings.rate = 0;

	ReleaseDC(NULL, hdc);
}

void Sys_Sleep (double seconds)
{
	Sleep(seconds * 1000);
}




HCURSOR	hArrowCursor, hCustomCursor;
void *WIN_CreateCursor(const qbyte *imagedata, int width, int height, uploadfmt_t format, float hotx, float hoty, float scale)
{
	BITMAPV4HEADER bi;
	DWORD x,y;
	HCURSOR hAlphaCursor = NULL;
	ICONINFO ii;
	HDC maindc;

	const qbyte *rgbadata;
	qbyte *bgradata, *bgradata_start;
	void *scaled = NULL;
	if (!imagedata)
		return NULL;

	// FIXME: CreateIconIndirect does NOT understand DPI scaling, and will show a tiny cursor in such cases.
	// we should rescale scale by vid_conautoscale etc.
	if (scale != 1)
	{
		int nw,nh;
		qbyte *nd;
		nw = width * scale;
		nh = height * scale;
		if (nw <= 0 || nh <= 0 || nw > 128 || nh > 128)	//don't go crazy.
			return NULL;
		nd = Image_ResampleTexture(format, imagedata, width, height, NULL, nw, nh);
		width = nw;
		height = nh;
		imagedata = scaled = nd;
	}

	memset(&bi,0, sizeof(bi));
	bi.bV4Size			= sizeof(bi);
	bi.bV4Width			= width;
	bi.bV4Height		= height;
	bi.bV4Planes		= 1;
	bi.bV4BitCount		= 32;
	bi.bV4V4Compression	= BI_BITFIELDS;
	// The following mask specification specifies a supported 32 BPP
	// alpha format for Windows XP.
	//FIXME: can we not just specify it as RGBA? meh.
	bi.bV4RedMask		= 0x00FF0000;
	bi.bV4GreenMask		= 0x0000FF00;
	bi.bV4BlueMask		= 0x000000FF;
	bi.bV4AlphaMask		= 0xFF000000; 

	// Create the DIB section with an alpha channel.
	maindc = GetDC(mainwindow);
	ii.hbmColor = CreateDIBSection(maindc, (BITMAPINFO *)&bi, DIB_RGB_COLORS, (void **)&bgradata_start, NULL, 0);
	ReleaseDC(mainwindow, maindc);

	if (!ii.hbmColor)
	{
		BZ_Free(scaled);
		return NULL;
	}

	for (rgbadata=imagedata,y=0;y<height;y++)
	{
		bgradata = bgradata_start + (height-1-y)*width*4;
		for (x=0;x<width;x++)
		{
			bgradata[0] = rgbadata[2];
			bgradata[1] = rgbadata[1];
			bgradata[2] = rgbadata[0];
			bgradata[3] = rgbadata[3];
			bgradata+=4;
			rgbadata+=4;
		}
	}

	BZ_Free(scaled);

	ii.fIcon = FALSE;  // Change fIcon to TRUE to create an alpha icon
	ii.xHotspot = hotx;
	ii.yHotspot = hoty;
	ii.hbmMask = CreateBitmap(width,height,1,1,NULL);

	// Create the alpha cursor with the alpha DIB section.
	hAlphaCursor = CreateIconIndirect(&ii);

	DeleteObject(ii.hbmColor);
	DeleteObject(ii.hbmMask);

	return hAlphaCursor;
}

qboolean WIN_SetCursor(void *cursor)
{
	static POINT		current_pos;	//static to avoid bugs in vista(32) with largeaddressaware (this is fixed in win7). fixed exe base address prevents this from going above 2gb.

	hCustomCursor = cursor;

	//move the cursor to ensure the WM_SETCURSOR thing is invoked properly.
	//this ensures all the nastyness of random programs randomly setting the current global cursor is handled by microsoft's code instead of mine.
	//if you're using rawinput there'll be no lost inpuit problems, yay...
	GetCursorPos(&current_pos);
	SetCursorPos(current_pos.x, current_pos.y);
	return true;
}
void WIN_DestroyCursor(void *cursor)
{
	DestroyIcon(cursor);
}



/*
static HRESULT STDMETHODCALLTYPE DD_QueryInterface(IDropTarget *This, REFIID riid, void **ppvObject) {return E_NOINTERFACE;}
static ULONG STDMETHODCALLTYPE DD_AddRef(IDropTarget *This) {return 1;}
static ULONG STDMETHODCALLTYPE DD_Release(IDropTarget *This) {return 1;}
static HRESULT STDMETHODCALLTYPE DD_DragEnter(IDropTarget *This, IDataObject *pDataObj, DWORD grfKeyState, POINTL pt, DWORD *pdwEffect)
{
	*pdwEffect &= DROPEFFECT_COPY;
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE DD_DragOver(IDropTarget *This, DWORD grfKeyState, POINTL pt, DWORD *pdwEffect)
{
	*pdwEffect &= DROPEFFECT_COPY;
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE DD_DragLeave(IDropTarget *This)
{
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE DD_Drop(IDropTarget *This, IDataObject *pDataObj, DWORD grfKeyState, POINTL pt, DWORD *pdwEffect)
{
	*pdwEffect &= DROPEFFECT_COPY;
	return S_OK;
}
static struct IDropTargetVtbl MyDropTargetVtbl =
{
	DD_QueryInterface,
	DD_AddRef,
	DD_Release,
	DD_DragEnter,
	DD_DragOver,
	DD_DragLeave,
	DD_Drop
};
static IDropTarget MyDropTarget = {&MyDropTargetVtbl};*/
void WIN_WindowCreated(HWND window)
{
//	OleInitialize(NULL);
//	if (FAILED(RegisterDragDrop(window, &MyDropTarget)))
//		Con_Printf("RegisterDragDrop failed\n");
	DragAcceptFiles(window, TRUE);
}
#endif
