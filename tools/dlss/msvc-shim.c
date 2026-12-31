/*The few Visual C++ runtime symbols that NVIDIA's nvsdk_ngx_s.lib expects, so that clang and lld can link fte-ngx-sr.dll on
  Linux (setup-proton-nr.py). Not used by the Visual Studio build. Compile with:
    clang --target=x86_64-w64-mingw32 -O2 -fno-stack-protector -fno-emulated-tls -c msvc-shim.c
  Everything else comes from mingw-w64's UCRT import libraries.*/
#include <windows.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>

/*operator new and delete, and the two throw helpers of std::string and std::vector. Without a C++ runtime to throw with, running
  out of memory ends the program.*/
void *vc_new(size_t size) __asm__("??2@YAPEAX_K@Z");
void *vc_new(size_t size) {void *p = malloc(size ? size : 1); if (!p) abort(); return p;}
void vc_delete(void *p) __asm__("??3@YAXPEAX@Z");
void vc_delete(void *p) {free(p);}
void vc_bad_alloc(void) __asm__("?_Xbad_alloc@std@@YAXXZ");
void vc_bad_alloc(void) {abort();}
void vc_length_error(const char *what) __asm__("?_Xlength_error@std@@YAXPEBD@Z");
void vc_length_error(const char *what) {(void)what; abort();}

/*Stack cookies (/GS). The cookie changes at load, before any function of the library runs. A smashed one stops the program.*/
uintptr_t __security_cookie = 0x2B992DDFA232ull;
__attribute__((constructor)) static void vc_seed_cookie(void)
{
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	__security_cookie ^= (((uintptr_t)now.QuadPart << 16) ^ GetCurrentProcessId()) & 0xFFFFFFFFFFFFull;	/*top 16 bits stay 0*/
}
__attribute__((naked)) void __security_check_cookie(uintptr_t cookie)
{	/*may only touch the flags*/
	__asm__("cmpq __security_cookie(%rip), %rcx\n jne 1f\n ret\n1: ud2");
}

/*Exception handlers of functions with a cookie. Unwinding skips the extra cookie check; the C++ one then goes to the usual handler,
  whose data comes first in the frame's own.*/
EXCEPTION_DISPOSITION __CxxFrameHandler3(void*, void*, void*, void*);
EXCEPTION_DISPOSITION __GSHandlerCheck(void *rec, void *frame, void *ctx, void *disp)
{
	(void)rec; (void)frame; (void)ctx; (void)disp;
	return ExceptionContinueSearch;
}
EXCEPTION_DISPOSITION __GSHandlerCheck_EH(void *rec, void *frame, void *ctx, void *disp)
{
	return __CxxFrameHandler3(rec, frame, ctx, disp);
}

/*Control Flow Guard: no table in this DLL, so every target passes. Callers expect all registers back.*/
__attribute__((naked)) static void vc_guard_pass(void *target) {__asm__("ret");}
void (*__guard_check_icall_fptr)(void*) = vc_guard_pass;

/*Function-local statics (/Zc:threadSafeInit). A guard is 0 before, -1 during, and the epoch at which it finished after.*/
int _Init_global_epoch = INT_MIN;
__thread int _Init_thread_epoch = INT_MIN;
static SRWLOCK vc_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE vc_done = CONDITION_VARIABLE_INIT;
void _Init_thread_header(int *guard)
{
	AcquireSRWLockExclusive(&vc_lock);
	while (*guard == -1)
		SleepConditionVariableSRW(&vc_done, &vc_lock, INFINITE, 0);
	if (!*guard)
		*guard = -1;	/*the caller runs the initialiser, then the footer*/
	else
		_Init_thread_epoch = _Init_global_epoch;
	ReleaseSRWLockExclusive(&vc_lock);
}
void _Init_thread_footer(int *guard)
{
	AcquireSRWLockExclusive(&vc_lock);
	*guard = _Init_thread_epoch = ++_Init_global_epoch;
	ReleaseSRWLockExclusive(&vc_lock);
	WakeAllConditionVariable(&vc_done);
}

int _fltused = 0x9875;	/*"uses floating point"*/

/*Stack probe for frames over a page, size in rax; it keeps every register. mingw's lives in libgcc, which this link does without.*/
__attribute__((naked)) void ___chkstk_ms(void)
{
	__asm__(
		"pushq %rcx\n pushq %rax\n leaq 24(%rsp), %rcx\n"
		"1: cmpq $0x1000, %rax\n jb 2f\n"
		"subq $0x1000, %rcx\n orq $0, (%rcx)\n subq $0x1000, %rax\n jmp 1b\n"
		"2: subq %rax, %rcx\n orq $0, (%rcx)\n popq %rax\n popq %rcx\n ret");
}
