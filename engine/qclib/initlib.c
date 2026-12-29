#define PROGSUSED
#include "progsint.h"
#include <stdlib.h>

#ifdef QCGC_LINUXWATCH
/*FTESurf Patch 1605: GetWriteWatch for Linux. The hunk and slot table are anonymous mappings registered with a
  userfaultfd in write-protect mode with WP_ASYNC: the kernel lifts a page's protection on its first write (one minor
  fault, ~0.7 us on the PC), and PAGEMAP_SCAN lists the pages written since and protects them again in the same call.
  Kernel 6.7+; UFFD_USER_MODE_ONLY needs no privilege (vm.unprivileged_userfaultfd 0). Anything that fails -- an older
  kernel, a seccomp sandbox, no /proc -- leaves the old path: malloc and a full copy each collection.*/
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <unistd.h>
#include <linux/userfaultfd.h>
#ifndef UFFDIO_REGISTER_MODE_WP
#define UFFDIO_REGISTER_MODE_WP ((__u64)1<<1)
#endif
#ifndef UFFD_USER_MODE_ONLY
#define UFFD_USER_MODE_ONLY 1
#endif
#ifndef UFFD_FEATURE_WP_UNPOPULATED
#define UFFD_FEATURE_WP_UNPOPULATED (1<<13)
#endif
#ifndef UFFD_FEATURE_WP_ASYNC
#define UFFD_FEATURE_WP_ASYNC (1<<15)
#endif
//linux/fs.h's PAGEMAP_SCAN UAPI (6.7), spelt here: that header clashes with sys/mount.h and older ones lack it
struct qcww_region {unsigned long long start, end, categories;};
struct qcww_scan {unsigned long long size, flags, start, end, walk_end, vec, vec_len, max_pages,
	category_inverted, category_mask, category_anyof_mask, return_mask;};
#define QCWW_PAGEMAP_SCAN	_IOWR('f', 16, struct qcww_scan)
#define QCWW_IS_WRITTEN		(1<<1)	//PAGE_IS_WRITTEN
#define QCWW_IS_PRESENT		(1<<3)	//PAGE_IS_PRESENT
#define QCWW_WP_MATCHING	(1<<0)	//PM_SCAN_WP_MATCHING
#define QCWW_CHECK_WPASYNC	(1<<1)	//PM_SCAN_CHECK_WPASYNC
static int qcww_uffd = -2, qcww_pagemap = -1;	//-2: not tried yet; kept open for the process (closing unregisters)
static pid_t qcww_pid;	//both descriptors act on the address space that opened them: a forked child (Sys_ForkServer) must not use them
static void *QCWW_Map(size_t bytes, size_t *maplen);
static unsigned int QCWW_GetWriteWatch(void *base, size_t span, void **pages, size_t *count, unsigned int *gran);
static pbool QCWW_Init(void)
{
	if (qcww_uffd == -2)
	{
		struct uffdio_api api;
		memset(&api, 0, sizeof(api));
		api.api = UFFD_API;
		api.features = UFFD_FEATURE_WP_ASYNC|UFFD_FEATURE_WP_UNPOPULATED;
		qcww_uffd = -1;
		qcww_pid = getpid();
		if (sysconf(_SC_PAGESIZE) == 4096)	//the mirrors and the scan's page list are cut in 4 KB pages
			qcww_uffd = syscall(SYS_userfaultfd, O_CLOEXEC|O_NONBLOCK|UFFD_USER_MODE_ONLY);
		if (qcww_uffd >= 0 && ioctl(qcww_uffd, UFFDIO_API, &api) == 0)
			qcww_pagemap = open("/proc/self/pagemap", O_RDONLY|O_CLOEXEC);
		if (qcww_pagemap >= 0)
		{	//one page through the whole cycle, or a sandbox that filters the ioctl would cost a full copy every collection
			size_t len, count = 2;
			unsigned int gran;
			void *pages[2];
			char *p = QCWW_Map(4096, &len);
			pbool ok = p && !QCWW_GetWriteWatch(p, len, pages, &count, &gran);
			if (ok)
			{
				p[0] = 1;
				count = 2;
				ok = !QCWW_GetWriteWatch(p, len, pages, &count, &gran) && count == 1 && pages[0] == p;
			}
			if (p)
				munmap(p, len);
			if (!ok)
			{
				close(qcww_pagemap);
				qcww_pagemap = -1;
			}
		}
		if (qcww_pagemap < 0 && qcww_uffd >= 0)
		{
			close(qcww_uffd);
			qcww_uffd = -1;
		}
	}
	return qcww_uffd >= 0 && qcww_pid == getpid();
}
//zeroed memory whose writes are tracked; NULL: the caller allocates as before
static void *QCWW_Map(size_t bytes, size_t *maplen)
{
	size_t len = (bytes + 4095) & ~(size_t)4095;
	struct uffdio_register reg;
	void *p;
	*maplen = 0;
	if (!len || qcww_uffd < 0 || qcww_pid != getpid())	//QCWW_Init opened it (and probes through here)
		if (!len || !QCWW_Init())
			return NULL;
	p = mmap(NULL, len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED)
		return NULL;
	memset(&reg, 0, sizeof(reg));
	reg.range.start = (size_t)p;
	reg.range.len = len;
	reg.mode = UFFDIO_REGISTER_MODE_WP;
	if (ioctl(qcww_uffd, UFFDIO_REGISTER, &reg))
	{
		munmap(p, len);
		return NULL;
	}
	//no initial UFFDIO_WRITEPROTECT: a (re)mapped block's first start copies everything (gcmirrorused/gctablevalid 0)
	//after a scan that protects whatever it reports, and a page never protected always reads as written
	*maplen = len;
	return p;
}
static void QCWW_Unmap(void *p, size_t maplen)
{
	if (p)
		munmap(p, maplen);
}
/*GetWriteWatch with WRITE_WATCH_FLAG_RESET: 0 and the written pages of [base, base+span) since the last call,
  protected again; nonzero (or *count == cap) and the caller copies everything. A full list still protects the rest,
  so the next call is short again.*/
static unsigned int QCWW_GetWriteWatch(void *base, size_t span, void **pages, size_t *count, unsigned int *gran)
{
	struct qcww_region vec[256];
	unsigned long long pos = (size_t)base, end = pos + span, a;
	size_t cap = *count, n = 0;
	long r, i;
	*gran = 4096;
	if (qcww_pid != getpid())
		return 1;
	while (pos < end)
	{
		struct qcww_scan s;
		memset(&s, 0, sizeof(s));
		s.size = sizeof(s);
		s.flags = QCWW_WP_MATCHING|QCWW_CHECK_WPASYNC;
		s.start = pos;
		s.end = end;
		s.vec = (size_t)vec;
		s.vec_len = sizeof(vec)/sizeof(vec[0]);
		//PRESENT keeps the scan off the written-only fast path, which in 6.7/6.8 skips written pages that are swapped
		//out or migrating (it tests pte_uffd_wp on a swap entry)
		s.category_mask = QCWW_IS_WRITTEN;
		s.return_mask = QCWW_IS_WRITTEN|QCWW_IS_PRESENT;
		r = ioctl(qcww_pagemap, QCWW_PAGEMAP_SCAN, &s);
		if (r < 0 || s.walk_end <= pos || s.walk_end > end)
			return 1;
		for (i = 0; i < r; i++)
			for (a = vec[i].start; a < vec[i].end; a += 4096)
				if (n < cap)
					pages[n++] = (void*)(size_t)a;
				else
					n = cap;
		pos = s.walk_end;
	}
	*count = n;
	return n >= cap;
}
#endif

static void PR_FreeAllTemps			(progfuncs_t *progfuncs);

typedef struct prmemb_s {
	struct prmemb_s *prev;
	int level;
} prmemb_t;
void *PRHunkAlloc(progfuncs_t *progfuncs, int ammount, const char *name)
{
	prmemb_t *mem;
	ammount = sizeof(prmemb_t)+((ammount + 3)&~3);
	mem = progfuncs->funcs.parms->memalloc(ammount); 
	memset(mem, 0, ammount);
	mem->prev = prinst.memblocks;
	if (!prinst.memblocks)
		mem->level = 1;
	else
		mem->level = ((prmemb_t *)prinst.memblocks)->level+1;
	prinst.memblocks = mem;

	return ((char *)mem)+sizeof(prmemb_t);
}
static void *PDECL QC_HunkAlloc(pubprogfuncs_t *ppf, int ammount, char *name)
{
	return PRHunkAlloc((progfuncs_t*)ppf, ammount, name);
}

int PRHunkMark(progfuncs_t *progfuncs)
{
	return ((prmemb_t *)prinst.memblocks)->level;
}
void PRHunkFree(progfuncs_t *progfuncs, int mark)
{
	prmemb_t *omem;
	while(prinst.memblocks)
	{
		if (prinst.memblocks->level <= mark)
			return;

		omem = prinst.memblocks;
		prinst.memblocks = prinst.memblocks->prev;
		externs->memfree(omem);
	}
	return;
}

/*if we ran out of memory, the vm can allocate a new block, but doing so requires fixing up all sorts of pointers*/
static void PRAddressableRelocate(progfuncs_t *progfuncs, char *oldb, char *newb, int oldlen)
{
	unsigned int i;
	edictrun_t *e;
	for (i=0 ; i<prinst.maxedicts; i++)
	{
		e = (edictrun_t *)(prinst.edicttable[i]);
		if (e && (char*)e->fields >= oldb && (char*)e->fields < oldb+oldlen)
			e->fields = ((char*)e->fields - oldb) + newb;
	}
	prinst.stringgen++;	//FTESurf Patch 3030: PR_FindStringField keeps their addresses

	if (progfuncs->funcs.stringtable >= oldb && progfuncs->funcs.stringtable < oldb+oldlen)
		progfuncs->funcs.stringtable = (progfuncs->funcs.stringtable - oldb) + newb;

	for (i=0; i < prinst.maxprogs; i++)
	{
		if ((char*)prinst.progstate[i].globals >= oldb && (char*)prinst.progstate[i].globals < oldb+oldlen)
			prinst.progstate[i].globals = (float*)(((char*)prinst.progstate[i].globals - oldb) + newb);
		if (prinst.progstate[i].strings >= oldb && prinst.progstate[i].strings < oldb+oldlen)
			prinst.progstate[i].strings = (prinst.progstate[i].strings - oldb) + newb;
	}

	for (i = 0; i < prinst.numfields; i++)
	{
		if (prinst.field[i].name >= oldb && prinst.field[i].name < oldb+oldlen)
			prinst.field[i].name = (prinst.field[i].name - oldb) + newb;
	}

	externs->addressablerelocated(&progfuncs->funcs, oldb, newb, oldlen);
}

//for 64bit systems. :)
//addressable memory is memory available to the vm itself for writing.
//once allocated, it cannot be freed for the lifetime of the VM.
//if src is null, data srcsize is left uninitialised for speed.
//pad is always 0-filled.
void *PRAddressableExtend(progfuncs_t *progfuncs, void *src, size_t srcsize, int pad)
{
	char *ptr;
	int ammount = (srcsize+pad + 4)&~3;	//round up to 4
	pad = ammount - srcsize;
	pad++;	//make sure there's always a null, to allow strings to be a little more lazy.
	if (prinst.addressableused + ammount >= prinst.addressablesize)
	{
		/*only do this if the caller states that it can cope with addressable-block relocations/resizes*/
		if (externs->addressablerelocated)
		{
#if defined(_WIN32) && !defined(WINRT)
			char *newblock;
		#if 0//def _DEBUG
			int oldtot = addressablesize;
		#endif
			int newsize = (prinst.addressableused + ammount + 4096) & ~(4096-1);
			newblock = VirtualAlloc (NULL, prinst.addressablesize, MEM_RESERVE|MEM_WRITE_WATCH, PAGE_NOACCESS);	//FTESurf Patch 1481
			prinst.hunkwatch = !!newblock;
			if (!newblock)
				newblock = VirtualAlloc (NULL, prinst.addressablesize, MEM_RESERVE, PAGE_NOACCESS);
			prinst.gcmirrorused = 0;	//a new block: the collector's copy starts again
			if (newblock)
			{
				VirtualAlloc (newblock, prinst.addressableused, MEM_COMMIT, PAGE_READWRITE);
				memcpy(newblock, prinst.addressablehunk, prinst.addressableused);
		#if 0//def _DEBUG
				VirtualAlloc (prinst.addressablehunk, oldtot, MEM_RESERVE, PAGE_NOACCESS);
		#else
				VirtualFree (prinst.addressablehunk, 0, MEM_RELEASE);
		#endif
				PRAddressableRelocate(progfuncs, prinst.addressablehunk, newblock, prinst.addressableused);
				prinst.addressablehunk = newblock;
				prinst.addressablesize = newsize;
			}
#else
			int newsize = (prinst.addressableused + ammount + 1024*1024) & ~(1024*1024-1);
			char *newblock = NULL;
#ifdef QCGC_LINUXWATCH
			size_t maplen;
			newblock = QCWW_Map(newsize, &maplen);	//FTESurf Patch 1605
#endif
			if (!newblock)
				newblock = malloc(newsize);
			if (newblock)
			{
				memcpy(newblock, prinst.addressablehunk, prinst.addressableused);	//FTESurf Patch 1605: this path never copied
				PRAddressableRelocate(progfuncs, prinst.addressablehunk, newblock, prinst.addressableused);
#ifdef QCGC_LINUXWATCH
				if (prinst.hunkmaplen)
					QCWW_Unmap(prinst.addressablehunk, prinst.hunkmaplen);
				else
#endif
					free(prinst.addressablehunk);
				prinst.addressablehunk = newblock;
				prinst.addressablesize = newsize;
#ifdef QCGC_LINUXWATCH
				prinst.hunkmaplen = maplen;
				prinst.hunkwatch = !!maplen;
				prinst.gcmirrorused = 0;	//a new block: the collector's copy starts again
#endif
			}
#endif
		}

		if (prinst.addressableused + ammount >= prinst.addressablesize)
			externs->Sys_Error("Not enough addressable memory for progs VM (using %gmb)", prinst.addressablesize/(1024.0*1024));
	}

	prinst.addressableused += ammount;
	progfuncs->funcs.stringtablesize = prinst.addressableused;

#if defined(_WIN32) && !defined(WINRT)
	if (!VirtualAlloc (prinst.addressablehunk, prinst.addressableused+1, MEM_COMMIT, PAGE_READWRITE))
		externs->Sys_Error("VirtualAlloc failed. Blame windows.");
#endif

	ptr = &prinst.addressablehunk[prinst.addressableused-ammount];
	if (src)
		memcpy(ptr, src, srcsize);
#ifdef _DEBUG
	else
		memset(ptr, 0xcc, srcsize);
#endif
	memset(ptr+srcsize, 0, pad);
	return &prinst.addressablehunk[prinst.addressableused-ammount];
}


#define MARKER_USED 0xC2A4F5A6u
#define MARKER_FREE 0xF1E3E3E7u
typedef struct
{
#ifdef _DEBUG
	unsigned int marker;
#endif
	unsigned int next;
	unsigned int prev;
	unsigned int size;	//includes header size
} qcmemfreeblock_t;
typedef struct
{
	unsigned int marker;
#ifdef _DEBUG
	unsigned int next;
	unsigned int prev;
#endif
	unsigned int size;	//includes header size
} qcmemusedblock_t;
static void PF_fmem_unlink(progfuncs_t *progfuncs, qcmemfreeblock_t *p)
{
	qcmemfreeblock_t *np;
#ifdef _DEBUG
	if (p->marker != MARKER_FREE)
	{
		externs->Printf("PF_fmem_unlink: memory corruption\n");
		PR_StackTrace(&progfuncs->funcs, false);
	}
	p->marker = 0;
#endif
	if (p->prev)
	{
		np = (qcmemfreeblock_t*)(progfuncs->funcs.stringtable + p->prev);
		np->next = p->next;
	}
	else
		progfuncs->inst.mfreelist = p->next;
	if (p->next)
	{
		np = (qcmemfreeblock_t*)(progfuncs->funcs.stringtable + p->next);
		np->prev = p->prev;
	}
}

void PR_memvalidate (progfuncs_t *progfuncs)
{
	qcmemfreeblock_t *p;
	unsigned int b,l;

	b = prinst.mfreelist;
	l = 0;
	while (b)
	{
		if ((size_t)b >= (size_t)prinst.addressableused)
		{
			externs->Printf("PF_memalloc: memory corruption\n");
			PR_StackTrace(&progfuncs->funcs, false);
			return;
		}
		p = (qcmemfreeblock_t*)(progfuncs->funcs.stringtable + b);

		if (
#ifdef _DEBUG
			p->marker != MARKER_FREE ||
#endif
			p->prev != l ||
			(p->next && p->next < b + p->size) ||
			p->next >= prinst.addressableused ||
			b + p->size >= prinst.addressableused ||
			p->prev >= b)
		{
			externs->Printf("PF_memalloc: memory corruption\n");
			PR_StackTrace(&progfuncs->funcs, false);
			return;
		}
		l = b;
		b = p->next;
	}
}

//FTESurf Patch 763: a block the QC says never holds a string (a float or vector array) is left out
//of the tempstring GC's read. The GC copies or scans the whole hunk each collection, and the 80 MB
//run-line pool made that ~20 ms every ~415 frames. A false promise frees a string that is still
//referenced: with the threaded GC that is PR_QCGC_Sweep's FIXME race (a read or a grow while the
//worker frees it), which a csprogs could already reach by hiding a reference. Mark only blocks that
//never take a string.
static void PR_NoStringsDrop(progfuncs_t *progfuncs, unsigned int start, unsigned int end)
{	//forget every registration overlapping [start, end), a forged one over a freed block included
	unsigned int i, o;
	for (i = o = 0; i < prinst.numnostr; i++)
		if (prinst.nostr_end[i] <= start || prinst.nostr_start[i] >= end)
		{
			prinst.nostr_start[o] = prinst.nostr_start[i];
			prinst.nostr_end[o++] = prinst.nostr_end[i];
		}
	prinst.numnostr = o;
}
pbool PR_AddressableNoStrings(pubprogfuncs_t *ppf, void *memptr)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	qcmemusedblock_t *ub;
	size_t ptr;
	unsigned int i, start;

	if ((char*)memptr < progfuncs->funcs.stringtable + sizeof(*ub))
		return false;
	ptr = (char*)memptr - progfuncs->funcs.stringtable - sizeof(*ub);	//the block's header, as PR_memfree finds it
	if (ptr + sizeof(*ub) > prinst.addressableused || (ptr & 3))	//the whole header inside the hunk
		return false;
	ub = (qcmemusedblock_t*)(progfuncs->funcs.stringtable + ptr);
	if (ub->marker != MARKER_USED || ub->size <= sizeof(*ub) || ptr + ub->size > prinst.addressableused)
		return false;
	start = ptr + sizeof(*ub);
	for (i = 0; i < prinst.numnostr && prinst.nostr_start[i] < start; i++)
		;
	if (i < prinst.numnostr && prinst.nostr_start[i] == start)
		return true;
	if (prinst.numnostr == NOSTR_MAX)
		return false;
	memmove(prinst.nostr_start+i+1, prinst.nostr_start+i, sizeof(*prinst.nostr_start)*(prinst.numnostr-i));
	memmove(prinst.nostr_end+i+1, prinst.nostr_end+i, sizeof(*prinst.nostr_end)*(prinst.numnostr-i));
	prinst.nostr_start[i] = start;
	prinst.nostr_end[i] = ptr + ub->size;
	prinst.numnostr++;
	return true;
}
//The stretches of the hunk the GC reads, in order: all of it but those blocks. Skips are cut to
//whole words, so every word read sits where an unskipped scan reads it.
//FTESurf Patch 2785: with packed, the progs' own strings (they hold text, not references) and the locals stack above what is
//in use (4 MB of it; a word there is written before it is read again) are left out too. Not for the mirror: it is refreshed
//by written pages, and would keep what a stretch held when it was last left out.
#define QCGC_MAXSEGS (NOSTR_MAX+6)
static unsigned int PR_QCGC_SegmentsFor(progfuncs_t *progfuncs, size_t *ofs, size_t *len, pbool packed)
{
	size_t pos = 0, s, e, used = prinst.addressableused;
	unsigned int i, x, n = 0, numextra = 0, extra[5][2];
	if (packed)
	{
		for (; numextra < prinst.numfixedtext; numextra++)
		{
			extra[numextra][0] = prinst.fixedtext[numextra][0];
			extra[numextra][1] = prinst.fixedtext[numextra][1];
		}
		if (prinst.localstack && prinst.localstack_used >= 0 && prinst.spushed >= 0 && prinst.localstack_used + prinst.spushed < LOCALSTACK_SIZE)
		{
			size_t base = (char*)prinst.localstack - prinst.addressablehunk;
			extra[numextra][0] = base + sizeof(int)*(prinst.localstack_used + prinst.spushed);
			extra[numextra++][1] = base + sizeof(int)*LOCALSTACK_SIZE;
		}
		for (i = 1; i < numextra; i++)
			for (x = i; x > 0 && extra[x][0] < extra[x-1][0]; x--)
			{
				unsigned int a = extra[x][0], b = extra[x][1];
				extra[x][0] = extra[x-1][0], extra[x][1] = extra[x-1][1];
				extra[x-1][0] = a, extra[x-1][1] = b;
			}
	}
	for (i = x = 0; i < prinst.numnostr || x < numextra; )
	{
		unsigned int start, end;
		if (i == prinst.numnostr || (x < numextra && extra[x][0] < prinst.nostr_start[i]))
			start = extra[x][0], end = extra[x][1], x++;
		else
			start = prinst.nostr_start[i], end = prinst.nostr_end[i], i++;
		s = (start + (size_t)3) & ~(size_t)3;
		e = (end < used ? end : used) & ~(size_t)3;
		if (s >= e || e <= pos)
			continue;
		if (s > pos)
		{
			ofs[n] = pos;
			len[n++] = s - pos;
		}
		pos = e;
	}
	if (used > pos)
	{
		ofs[n] = pos;
		len[n++] = used - pos;
	}
	return n;
}
static unsigned int PR_QCGC_Segments(progfuncs_t *progfuncs, size_t *ofs, size_t *len)
{
	return PR_QCGC_SegmentsFor(progfuncs, ofs, len, false);
}
/*FTESurf Patch 2785: where every page cannot be watched for writes (the NanoPi's kernel), each collection copied all the VM
  holds, on the main thread: 25 MB and 11-13 ms on surf_trick_xmasjungle, 22 at worst. 19 of those were its 1,540 entities'
  fields, 3,112 words each, and only 205 of those words are text. A float, a vector, an entity or a function never refers
  to a temp string, so their words are left out; every other type is copied, and so is a word that no field covers.*/
static pbool PR_QCGC_TextRuns(progfuncs_t *progfuncs)
{
	unsigned int words = prinst.fields_size/4, i, j, n;
	char *text;
	if (prinst.gctextruns && prinst.gctextfields == prinst.numfields && prinst.gctextsize == prinst.fields_size)
		return true;
	free(prinst.gctextruns);
	prinst.gctextruns = NULL;
	if (!words || (prinst.fields_size & 3) || !(text = malloc(words)))
		return false;
	memset(text, 1, words);
	for (n = 0; n < 2; n++)	//first the words to leave out, then those that another field at the same place claims
		for (i = 0; i < prinst.numfields; i++)
		{
			unsigned int type = prinst.field[i].type & ~(DEF_SHARED|DEF_SAVEGLOBAL), size = type == ev_vector ? 3 : 1;
			pbool never = type == ev_float || type == ev_vector || type == ev_entity || type == ev_function;
			if (never == (n == 0) && prinst.field[i].ofs >= 0)
				for (j = prinst.field[i].ofs; j < prinst.field[i].ofs + size && j < words; j++)
					text[j] = n;
		}
	for (i = n = 0; i < words; i++)
		n += text[i] && (!i || !text[i-1]);
	if ((prinst.gctextruns = malloc(sizeof(*prinst.gctextruns)*2*(n?n:1))))
	{
		prinst.gcnumtextruns = n;
		prinst.gctextwords = 0;
		for (i = n = 0; i < words; i++)
		{
			if (!text[i])
				continue;
			prinst.gctextwords++;
			if (!i || !text[i-1])
			{
				prinst.gctextruns[n*2] = i;
				prinst.gctextruns[n++*2+1] = 0;
			}
			prinst.gctextruns[n*2-1]++;
		}
		prinst.gctextfields = prinst.numfields;
		prinst.gctextsize = prinst.fields_size;
	}
	free(text);
	return prinst.gctextruns != NULL;
}
static int PR_QCGC_CompareOfs(const void *a, const void *b)
{
	unsigned int x = *(const unsigned int*)a, y = *(const unsigned int*)b;
	return x < y ? -1 : x > y;
}
//the entities' field blocks, in the hunk's order. 0: copy the hunk whole
static unsigned int PR_QCGC_Entities(progfuncs_t *progfuncs)
{
	unsigned int i, n = 0;
	pbool sorted = true;
	if (externs->gcwritewatch < 0 || !PR_QCGC_TextRuns(progfuncs))
		return 0;
	if (prinst.gcentscap < prinst.maxedicts)
	{
		free(prinst.gcents);
		prinst.gcentscap = 0;
		if (!(prinst.gcents = malloc(sizeof(*prinst.gcents)*prinst.maxedicts)))
			return 0;
		prinst.gcentscap = prinst.maxedicts;
	}
	for (i = 0; i < prinst.maxedicts; i++)
	{
		edictrun_t *e = prinst.edicttable[i];
		size_t ofs;
		if (!e || !e->fields || e->fieldsize != prinst.fields_size)	//an object: it is copied as any other block
			continue;
		ofs = (char*)e->fields - prinst.addressablehunk;
		if (ofs >= prinst.addressableused || prinst.fields_size > prinst.addressableused - ofs || (ofs & 3))
			continue;
		if (n && ofs < prinst.gcents[n-1] + prinst.fields_size)
			sorted = false;
		prinst.gcents[n++] = ofs;
	}
	if (!sorted)
	{
		qsort(prinst.gcents, n, sizeof(*prinst.gcents), PR_QCGC_CompareOfs);
		for (i = 1; i < n; i++)
			if (prinst.gcents[i] < prinst.gcents[i-1] + prinst.fields_size)
				return 0;	//no two may overlap
	}
	return n;
}
//the segments packed, the entities' words that can be text only. dst NULL: how many bytes that makes
static size_t PR_QCGC_Pack(progfuncs_t *progfuncs, char *dst, const size_t *ofs, const size_t *len, unsigned int n, unsigned int numents)
{
	const char *hunk = prinst.addressablehunk;
	size_t size = 0;
	unsigned int i, r, w, e = 0;
	for (i = 0; i < n; i++)
	{
		size_t pos = ofs[i], end = ofs[i] + len[i];
		while (pos < end)
		{
			size_t stop;
			while (e < numents && prinst.gcents[e] < pos)
				e++;
			stop = (e < numents && prinst.gcents[e] + prinst.fields_size <= end) ? prinst.gcents[e] : end;
			if (dst)
				memcpy(dst + size, hunk + pos, stop - pos);
			size += stop - pos;
			pos = stop;
			if (stop == end)
				break;
			if (dst)
			{
				const unsigned int *in = (const unsigned int*)(hunk + pos), *run = prinst.gctextruns;
				unsigned int *out = (unsigned int*)(dst + size);
				for (r = 0; r < prinst.gcnumtextruns; r++, run += 2)
				{
					const unsigned int *from = in + run[0];
					for (w = 0; w < run[1]; w++)
						*out++ = from[w];
				}
			}
			size += prinst.gctextwords*4;
			pos += prinst.fields_size;
			e++;
		}
	}
	return size;
}
size_t PR_AddressableNoStringsInfo(pubprogfuncs_t *ppf, unsigned int *blocks)
{	//bytes the GC skips, for cl_status
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	size_t ofs[QCGC_MAXSEGS], len[QCGC_MAXSEGS], read = 0;
	unsigned int n = PR_QCGC_Segments(progfuncs, ofs, len), i;
	for (i = 0; i < n; i++)
		read += len[i];
	*blocks = prinst.numnostr;
	return prinst.addressableused - read;
}

static void *PDECL PR_memalloc (pubprogfuncs_t *ppf, unsigned int size)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	qcmemfreeblock_t *p, *np;
	qcmemusedblock_t *ub = NULL;
	unsigned int b,n;
	/*round size up*/
	size = (size+sizeof(qcmemusedblock_t) + 63) & ~63;

	PR_memvalidate(progfuncs);

	b = prinst.mfreelist;
	while (b)
	{
		if (/*b < 0 || */b+sizeof(qcmemfreeblock_t) >= prinst.addressableused)
		{
			externs->Printf("PF_memalloc: memory corruption\n");
			PR_StackTrace(&progfuncs->funcs, false);
			return NULL;
		}
		p = (qcmemfreeblock_t*)(progfuncs->funcs.stringtable + b);
		if (p->size >= size)
		{
			if ((p->next && p->next < b + p->size) ||
				p->next >= prinst.addressableused ||
				b + p->size >= prinst.addressableused ||
				p->prev >= b)
			{
				externs->Printf("PF_memalloc: memory corruption\n");
				PR_StackTrace(&progfuncs->funcs, false);
				return NULL;
			}

			ub = (qcmemusedblock_t*)p;
			if (p->size > size + 63)
			{
				/*make a new header just after it, with basically the same properties, and shift the important fields over*/
				n = b + size;
				np = (qcmemfreeblock_t*)(progfuncs->funcs.stringtable + b + size);
#ifdef _DEBUG
				np->marker = MARKER_FREE;
#endif
				np->prev = p->prev;
				np->next = p->next;
				np->size = p->size - size;
				if (np->prev)
				{
					p = (qcmemfreeblock_t*)(progfuncs->funcs.stringtable + np->prev);
					p->next = n;
				}
				else
					prinst.mfreelist = n;
				if (np->next)	//FTESurf Patch 2731: was p->next, and p can be the block before by now: it then wrote at offset 4
				{
					p = (qcmemfreeblock_t*)(progfuncs->funcs.stringtable + np->next);
					p->prev = n;
				}
			}
			else
			{
				size = p->size; /*alloc the entire block*/
				/*unlink this entry*/
				PF_fmem_unlink(progfuncs, p);
			}
			break;
		}
		b = p->next;
	}

	/*assign more space*/
	if (!ub)
	{
		ub = PRAddressableExtend(progfuncs, NULL, size, 0);
		if (!ub)
		{
			externs->Printf("PF_memalloc: memory exausted\n");
			PR_StackTrace(&progfuncs->funcs, false);
			return NULL;
		}
		//FIXME: merge with previous block
	}
	memset(ub, 0, size);
	ub->marker = MARKER_USED;
	ub->size = size;

	PR_memvalidate(progfuncs);

	return ub+1;
}
static void PDECL PR_memfree (pubprogfuncs_t *ppf, void *memptr)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	qcmemusedblock_t *ub;
	qcmemfreeblock_t *b, *nb, *pb; 
	unsigned int pa, na;	//prev addr, next addr
	unsigned int size;
	unsigned int ptr = memptr?((char*)memptr - progfuncs->funcs.stringtable):0;

	/*freeing NULL is ignored*/
	if (!ptr)
		return;
	PR_memvalidate(progfuncs);
	ptr -= sizeof(qcmemusedblock_t);
	if (/*ptr < 0 ||*/ ptr >= prinst.addressableused)
	{
		ptr += sizeof(qcmemusedblock_t);
		if (ptr < prinst.addressableused && !*(char*)memptr)
		{
			//the empty string is a point of contention. while we can detect it from fteqcc, its best to not give any special favours (other than nicer debugging, where possible)
			//we might not actually spot it from other qccs, so warning about it where possible is probably a very good thing.
			externs->Printf("PF_memfree: unable to free the non-null empty string constant at %x\n", ptr);
		}
		else
			externs->Printf("PF_memfree: pointer invalid - out of range (%x >= %x)\n", ptr, (unsigned int)prinst.addressableused);
		PR_StackTrace(&progfuncs->funcs, false);
		return;
	}

	//this is the used block that we're trying to free
	ub = (qcmemusedblock_t*)(progfuncs->funcs.stringtable + ptr);
	if (ub->marker != MARKER_USED || ub->size <= sizeof(*ub) || ptr + ub->size > (unsigned int)prinst.addressableused)
	{
		externs->Printf("PR_memfree: pointer lacks marker - double-freed?\n");
		PR_StackTrace(&progfuncs->funcs, false);
		return;
	}
	ub->marker = 0;	//invalidate it
	size = ub->size;
	ub = NULL;
	PR_NoStringsDrop(progfuncs, ptr, ptr + size);	//its memory may hold strings next (memrealloc frees through here too)

	//we have an (ordered) list of free blocks.
	//in order to free our memory, we need to find the free block before+after the 'new' block
	for (na = prinst.mfreelist, pa = 0; ;)
	{
		if (/*na < 0 ||*/ na >= prinst.addressableused)
		{
			externs->Printf("PF_memfree: memory corruption\n");
			PR_StackTrace(&progfuncs->funcs, false);
			return;
		}
		if (!na || na >= ptr)
		{
			pb = pa?(qcmemfreeblock_t*)(progfuncs->funcs.stringtable + pa):NULL;
			if (pb && pa+pb->size>ptr)
			{	//previous free block extends into the block that we're trying to free.
				externs->Printf("PF_memfree: double free\n");
				PR_StackTrace(&progfuncs->funcs, false);
				return;
			}
#ifdef _DEBUG
			if (pb && pb->marker != MARKER_FREE)
			{
				externs->Printf("PF_memfree: use-after-free?\n");
				PR_StackTrace(&progfuncs->funcs, false);
				return;
			}
#endif

			nb = na?(qcmemfreeblock_t*)(progfuncs->funcs.stringtable + na):NULL;
			if (nb && ptr+size > na)
			{
				externs->Printf("PF_memfree: block extends into neighbour\n");
				PR_StackTrace(&progfuncs->funcs, false);
				return;
			}
#ifdef _DEBUG
			if (nb && nb->marker != MARKER_FREE)
			{
				externs->Printf("PF_memfree: use-after-free?\n");
				PR_StackTrace(&progfuncs->funcs, false);
				return;
			}
#endif

			/*generate the free block, now we know its proper values*/
			b = (qcmemfreeblock_t*)(progfuncs->funcs.stringtable + ptr);
#ifdef _DEBUG
			b->marker = MARKER_FREE;
#endif
			b->prev = pa;
			b->next = na;
			b->size = size;
			if (na)
				nb->prev = ptr;
			if (!pa)
				prinst.mfreelist = ptr;
			else
				pb->next = ptr;

			/*extend this block and kill the next if they are adjacent*/
			if (na && b->next == ptr + size)
			{
				b->size += nb->size; 
				PF_fmem_unlink(progfuncs, nb);
			}
			/*we're adjacent to the previous block, so merge them by killing the newly freed region*/
			if (pa && pa + pb->size == ptr)
			{
				pb->size += size;
				PF_fmem_unlink(progfuncs, b);
			}
			break;
		}

		pa = na;
		b = (qcmemfreeblock_t*)(progfuncs->funcs.stringtable + pa);
		na = b->next;
	}

	PR_memvalidate(progfuncs);
}

static void *PDECL PR_memrealloc (pubprogfuncs_t *ppf, void *memptr, unsigned int newsize)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	qcmemusedblock_t *ub;
	unsigned int ptr = memptr?((char*)memptr - progfuncs->funcs.stringtable):0;
	void *newptr;
	unsigned int oldsize;

	/*freeing NULL is ignored*/
	if (!ptr)	//realloc instead of malloc is accepted.
		return PR_memalloc(ppf, newsize);
	PR_memvalidate(progfuncs);
	ptr -= sizeof(qcmemusedblock_t);
	if (/*ptr < 0 ||*/ ptr >= prinst.addressableused)
	{
		ptr += sizeof(qcmemusedblock_t);
		if (ptr < prinst.addressableused && !*(char*)memptr)
		{
			//the empty string is a point of contention. while we can detect it from fteqcc, its best to not give any special favours (other than nicer debugging, where possible)
			//we might not actually spot it from other qccs, so warning about it where possible is probably a very good thing.
			externs->Printf("PR_memrealloc: unable to free the non-null empty string constant at %x\n", ptr);
		}
		else
			externs->Printf("PR_memrealloc: pointer invalid - out of range (%x >= %x)\n", ptr, (unsigned int)prinst.addressableused);
		PR_StackTrace(&progfuncs->funcs, false);
		return NULL;
	}

	//this is the used block that we're trying to free
	ub = (qcmemusedblock_t*)(progfuncs->funcs.stringtable + ptr);
	if (ub->marker != MARKER_USED || ub->size <= sizeof(*ub) || ptr + ub->size > (unsigned int)prinst.addressableused)
	{
		externs->Printf("PR_memrealloc: pointer lacks marker - double-freed?\n");
		PR_StackTrace(&progfuncs->funcs, false);
		return NULL;
	}
	oldsize = ub->size;
	oldsize -= sizeof(qcmemusedblock_t);	//ignore the header.

	newptr = PR_memalloc(ppf, newsize);
	if (oldsize > newsize)
		oldsize = newsize;		//don't copy it all.
	memcpy(newptr, memptr, oldsize);
	newsize -= oldsize;
	memset((char*)newptr+oldsize, 0, newsize);	//clear out any extended part.
	PR_memfree(ppf, memptr);	//free the old.

	return newptr;
}

void PRAddressableFlush(progfuncs_t *progfuncs, size_t totalammount)
{
	prinst.addressableused = 0;
	prinst.mfreelist = 0;
	prinst.numnostr = 0;	//FTESurf Patch 763
	prinst.numfixedtext = 0;	//FTESurf Patch 2785
	prinst.reservedwordsofs = prinst.reservedglobalsofs = 0;
	prinst.reservedactive = false;
	prinst.reservedargc = 0;
	// Clear localstack state when flushing memory
	prinst.localstack = NULL;
	prinst.localstack_used = 0;
	prinst.spushed = 0;

	if (totalammount <= 0)	//flush
	{
		totalammount = prinst.addressablesize;
//		return;
	}

#if defined(_WIN32) && !defined(WINRT)
	if (prinst.addressablehunk && prinst.addressablesize != totalammount)
	{
		VirtualFree(prinst.addressablehunk, 0, MEM_RELEASE);	//doesn't this look complicated? :p
		prinst.addressablehunk = NULL;
	}
	if (!prinst.addressablehunk)
	{	//FTESurf Patch 1481: written pages tracked for the collector's copy (PR_QCGC_Snapshot)
		prinst.addressablehunk = VirtualAlloc (NULL, totalammount, MEM_RESERVE|MEM_WRITE_WATCH, PAGE_NOACCESS);
		prinst.hunkwatch = !!prinst.addressablehunk;
		if (!prinst.addressablehunk)
			prinst.addressablehunk = VirtualAlloc (NULL, totalammount, MEM_RESERVE, PAGE_NOACCESS);
	}
	prinst.gcmirrorused = 0;
#else
	if (prinst.addressablehunk && prinst.addressablesize != totalammount)
	{
#ifdef QCGC_LINUXWATCH
		if (prinst.hunkmaplen)
			QCWW_Unmap(prinst.addressablehunk, prinst.hunkmaplen);
		else
#endif
			free(prinst.addressablehunk);
		prinst.addressablehunk = NULL;
	}
	if (!prinst.addressablehunk)
	{
#ifdef QCGC_LINUXWATCH
		prinst.addressablehunk = QCWW_Map(totalammount, &prinst.hunkmaplen);	//FTESurf Patch 1605
		prinst.hunkwatch = !!prinst.addressablehunk;
		if (!prinst.addressablehunk)
#endif
			prinst.addressablehunk = malloc(totalammount);	//linux will allocate-on-use anyway, which is handy.
	}
#ifdef QCGC_LINUXWATCH
	prinst.gcmirrorused = 0;
#endif
//	memset(prinst.addressablehunk, 0xff, totalammount);
#endif
	if (!prinst.addressablehunk)
		externs->Sys_Error("Out of memory\n");
	prinst.addressablesize = totalammount;
	progfuncs->funcs.stringtablemaxsize = totalammount;
}

int PDECL PR_InitEnts(pubprogfuncs_t *ppf, int max_ents)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	edictrun_t *e;
	prinst.maxedicts = max_ents;

	sv_num_edicts = 0;

#if 0
	{
		int i;
		for (i = 0; i < prinst.numfields; i++)
		{
			externs->Printf("%s(%i) %i -> %i\n", prinst.field[i].name, prinst.field[i].type, prinst.field[i].progsofs, prinst.field[i].ofs);
		}
	}
#endif

	prinst.max_fields_size = prinst.fields_size;

	prinst.edicttable = (struct edictrun_s**)(progfuncs->funcs.edicttable = PRHunkAlloc(progfuncs, prinst.maxedicts*sizeof(struct edicts_s *), "edicttable"));
	progfuncs->funcs.edicttable_length = prinst.maxedicts;
	progfuncs->funcs.entwritten = PRHunkAlloc(progfuncs, prinst.maxedicts+8, "entwritten");	//read by eights
	memset(progfuncs->funcs.entwritten, true, prinst.maxedicts+8);
	e = PRHunkAlloc(progfuncs, externs->edictsize, "edict0");
	e->fieldsize = prinst.fields_size;
	e->entnum = 0;
	e->ereftype = ER_ENTITY;
	sv_edicts = (struct edict_s *)e;
	sv_num_edicts = 1;
	progfuncs->funcs.edicttable[0] = sv_edicts;
	e->fields = PRAddressableExtend(progfuncs, NULL, e->fieldsize, prinst.max_fields_size-e->fieldsize);
	QC_ClearEdict(&progfuncs->funcs, sv_edicts);

	if (externs->entspawn)
		externs->entspawn(sv_edicts, false);

	return prinst.max_fields_size;
}
edictrun_t tempedict={ER_FREE};	//used as a safty buffer
static float tempedictfields[2048];

static void PDECL PR_Configure (pubprogfuncs_t *ppf, size_t addressable_size, int max_progs, pbool profiling)	//can be used to wipe all memory
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	unsigned int i;
	edictrun_t *e;

	PR_FreeJit64(progfuncs);
	prinst.max_fields_size=0;
	prinst.fields_size = 0;
	progfuncs->funcs.stringtable = 0;
	QC_StartShares(progfuncs);
	QC_InitShares(progfuncs);

	prinst.stringgen++;	//FTESurf Patch 3030: the entities go
	for ( i=1 ; i<prinst.maxedicts; i++)
	{
		e = (edictrun_t *)(prinst.edicttable[i]);
		prinst.edicttable[i] = NULL;
//		e->entnum = i;
		if (e)
			externs->memfree(e);
	}

	PRHunkFree(progfuncs, 0);	//clear mem - our hunk may not be a real hunk.
	if (addressable_size == (size_t)-1)
	{
#if defined(_WIN64) && !defined(WINRT)
		addressable_size = 0x80000000;	//use of virtual address space rather than physical memory means we can just go crazy and use the max of 2gb.
#elif defined(FTE_TARGET_WEB)
		addressable_size = 8*1024*1024;
#else
		addressable_size = 32*1024*1024;
#endif
	}
	if (addressable_size > 0x80000000)
		addressable_size = 0x80000000;
	PRAddressableFlush(progfuncs, addressable_size);	
	progfuncs->funcs.stringtable = prinst.addressablehunk;

	pr_progstate = PRHunkAlloc(progfuncs, sizeof(progstate_t) * max_progs, "progstatetable");

/*		for(a = 0; a < max_progs; a++)
		{
			pr_progstate[a].progs = NULL;
		}		
*/
		
	prinst.maxprogs = max_progs;
	prinst.pr_typecurrent=-1;

	PR_FreeAllTemps(progfuncs);

	prinst.reorganisefields = false;

	prinst.profiling = profiling;
	prinst.profilingalert = Sys_GetClockRate();
	progfuncs->funcs.edicttable_length = prinst.maxedicts = 0;
	prinst.edicttable = (edictrun_t**)(progfuncs->funcs.edicttable = &sv_edicts);
	progfuncs->funcs.entwritten = NULL;
	sv_num_edicts = 0;	//set up a safty buffer so things won't go horribly wrong too often
	sv_edicts=(struct edict_s *)&tempedict;
	tempedict.readonly = true;
	tempedict.fields = tempedictfields;
	tempedict.ereftype = ER_OBJECT;
}



static struct globalvars_s *PDECL PR_globals (pubprogfuncs_t *ppf, progsnum_t pnum)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	if (pnum < 0)
	{
		if (!current_progstate)
		{
			static float fallback[RESERVED_OFS];
			return (struct globalvars_s *)fallback;	//err.. you've not loaded one yet.
		}
		return (struct globalvars_s *)current_progstate->globals;
	}
	return (struct globalvars_s *)pr_progstate[pnum].globals;
}

static struct entvars_s *PDECL PR_entvars (pubprogfuncs_t *ppf, struct edict_s *ed)
{
//	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	if (((edictrun_t *)ed)->ereftype != ER_ENTITY)
		return NULL;

	return (struct entvars_s *)edvars(ed);
}

static pbool PDECL PR_GetFunctionInfo(pubprogfuncs_t *ppf, func_t func, int *args, pbyte **argsizes, int *builtinnum, char *funcname, size_t funcnamesize)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;

	unsigned int pnum;
	unsigned int fnum;
	mfunction_t *f;

	pnum = (func & 0xff000000)>>24;
	fnum = (func & 0x00ffffff);

	if (pnum >= prinst.maxprogs || !pr_progstate[pnum].functions)
		return false;
	else if (fnum >= pr_progstate[pnum].progs->numfunctions)
		return false;
	else
	{
		f = pr_progstate[pnum].functions + fnum;
		if (args)
			*args = f->numparms;
		if (argsizes)
			*argsizes = f->parm_size;
		if (builtinnum)
			*builtinnum = -f->first_statement;
		if (funcname)
		{
			const char *srcname = PR_StringToNative(ppf, f->s_name);
			size_t nlen = strlen(srcname);
			if (nlen < funcnamesize)
				memcpy(funcname, srcname, nlen+1);
			else
				*funcname = 0;
		}
		return true;
	}
}

func_t PDECL PR_FindFunc(pubprogfuncs_t *ppf, const char *funcname, progsnum_t pnum)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	mfunction_t *f=NULL;
	if (pnum == PR_ANY)
	{
		for (pnum = 0; (unsigned)pnum < prinst.maxprogs; pnum++)
		{
			if (!pr_progstate[pnum].progs)
				continue;
			f = ED_FindFunction(progfuncs, funcname, &pnum, pnum);
			if (f)
				break;
		}
	}
	else if (pnum == PR_ANYBACK)	//run backwards
	{
		for (pnum = prinst.maxprogs-1; pnum >= 0; pnum--)
		{
			if (!pr_progstate[pnum].progs)
				continue;
			f = ED_FindFunction(progfuncs, funcname, &pnum, pnum);
			if (f)
				break;
		}
	}
	else
		f = ED_FindFunction(progfuncs, funcname, &pnum, pnum);
	if (!f)
		return 0;

	{
	ddef16_t *var16;
	ddef32_t *var32;
	progstate_t *ps = &pr_progstate[pnum];
	switch(ps->structtype)
	{
	case PST_KKQWSV:
	case PST_DEFAULT:
		var16 = ED_FindTypeGlobalFromProgs16(progfuncs, ps, funcname, ev_function);	//we must make sure we actually have a function def - 'light' is defined as a field before it is defined as a function.
		if (!var16)
			return (f - ps->functions) | (pnum << 24);
		return *(int *)&ps->globals[var16->ofs];
	case PST_QTEST:
	case PST_FTE32:
	case PST_UHEXEN2:
		var32 = ED_FindTypeGlobalFromProgs32(progfuncs, ps, funcname, ev_function);	//we must make sure we actually have a function def - 'light' is defined as a field before it is defined as a function.
		if (!var32)
			return (f - ps->functions) | (pnum << 24);
		return *(int *)&ps->globals[var32->ofs];
	}
	externs->Sys_Error("Error with def size (PR_FindFunc)");
	}
	return 0;
}

static void PDECL QC_FindPrefixedGlobals(pubprogfuncs_t *ppf, int pnum, char *prefix, void (PDECL *found) (pubprogfuncs_t *progfuncs, char *name, union eval_s *val, etype_t type, void *ctx), void *ctx)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	unsigned int i;
	ddef16_t		*def16;
	ddef32_t		*def32;
	int len = strlen(prefix);

	if (pnum == PR_CURRENT)
		pnum = prinst.pr_typecurrent;
	if (pnum == PR_ANY)
	{
		for (pnum = 0; (unsigned)pnum < prinst.maxprogs; pnum++)
		{
			if (!pr_progstate[pnum].progs)
				continue;
			QC_FindPrefixedGlobals(ppf, pnum, prefix, found, ctx);
		}
		return;
	}

	if (!pr_progstate[pnum].progs)
		return;

	switch(pr_progstate[pnum].structtype)
	{
	case PST_DEFAULT:
	case PST_KKQWSV:
		for (i=1 ; i<pr_progstate[pnum].progs->numglobaldefs ; i++)
		{
			def16 = &pr_progstate[pnum].globaldefs16[i];
			if (!strncmp(def16->s_name+progfuncs->funcs.stringtable,prefix, len))
				found(&progfuncs->funcs, def16->s_name+progfuncs->funcs.stringtable, (eval_t *)&pr_progstate[pnum].globals[def16->ofs], def16->type, ctx);
		}
		break;
	case PST_QTEST:
	case PST_FTE32:
	case PST_UHEXEN2:
		for (i=1 ; i<pr_progstate[pnum].progs->numglobaldefs ; i++)
		{
			def32 = &pr_progstate[pnum].globaldefs32[i];
			if (!strncmp(def32->s_name+progfuncs->funcs.stringtable,prefix, len))
				found(&progfuncs->funcs, def32->s_name+progfuncs->funcs.stringtable, (eval_t *)&pr_progstate[pnum].globals[def32->ofs], def32->type, ctx);
		}
		break;
	}
}
static pbool	PDECL PR_FindBuiltins	(pubprogfuncs_t *ppf, progsnum_t prnum, int binum, pbool (PDECL *found) (pubprogfuncs_t *progfuncs, const char *name, void *ctx), void *ctx)	//calls the callback for each function reference that's mapped to the specified builtin number.
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	mfunction_t		*func;
	unsigned int				i;

	if ((unsigned)prnum > (unsigned)prinst.maxprogs)
	{
		externs->Printf("Progsnum %"pPRIi" out of bounds\n", prnum);
		return false;
	}

	if (!pr_progstate[prnum].progs)
		return false;

	if (binum < 0)
		return false;	//invalid
	binum = -binum;

	for (i=1 ; i<pr_progstate[prnum].progs->numfunctions ; i++)
	{
		func = &pr_progstate[prnum].functions[i];
		if (func->first_statement == binum)
			if (!found(ppf, PR_StringToNative(ppf, func->s_name), ctx))
				return false;
	}
	return true;
}

eval_t *PDECL PR_FindGlobal(pubprogfuncs_t *ppf, const char *globname, progsnum_t pnum, etype_t *type)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	unsigned int i;
	ddef16_t *var16;
	ddef32_t *var32;
	progstate_t *cp;
	if (type)
		*type = ev_void;
	if (pnum == PR_CURRENT && current_progstate)
		cp = current_progstate;
	else if (pnum == PR_ANY)
	{
		eval_t *ev;
		for (i = 0; i < prinst.maxprogs; i++)
		{
			if (!pr_progstate[i].progs)
				continue;
			ev = PR_FindGlobal(&progfuncs->funcs, globname, i, type);
			if (ev)
				return ev;
		}
		return NULL;
	}
	else if (pnum >= 0 && (unsigned)pnum < prinst.maxprogs && pr_progstate[pnum].progs)
		cp = &pr_progstate[pnum];
	else
		return NULL;
	switch(cp->structtype)
	{
	case PST_DEFAULT:
	case PST_KKQWSV:
		if (!(var16 = ED_FindGlobalFromProgs16(progfuncs, cp, globname)))
			return NULL;

		if (type)
			*type = var16->type;
		return (eval_t *)&cp->globals[var16->ofs];
	case PST_QTEST:
	case PST_FTE32:
	case PST_UHEXEN2:
		if (!(var32 = ED_FindGlobalFromProgs32(progfuncs, cp, globname)))
			return NULL;

		if (type)
			*type = var32->type;
		return (eval_t *)&cp->globals[var32->ofs];
	}
	externs->Sys_Error("Error with def size (PR_FindGlobal)");
	return NULL;
}

static char *PDECL PR_VarString (pubprogfuncs_t *ppf, int	first)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	int		i;
	static char out[1024];
	const char *s;

	out[0] = 0;
	for (i=first ; i<progfuncs->funcs.callargc ; i++)
	{
		s = PR_StringToNative(ppf, G_STRING(OFS_PARM0+i*3));
		if (s)
		{
			if (strlen(out) + strlen(s) + 1 >= sizeof(out))
				return out;
			strcat (out, s);
		}
	}
	return out;
}

static int PDECL PR_QueryField (pubprogfuncs_t *ppf, unsigned int fieldoffset, etype_t *type, char const**name, evalc_t *fieldcache)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	fdef_t *var;
	var = ED_FieldAtOfs(progfuncs, fieldoffset);
	if (!var)
		return false;

	if (type)
		*type = var->type & ~(DEF_SAVEGLOBAL|DEF_SHARED);
	if (name)
		*name = var->name;
	if (fieldcache)
	{
		fieldcache->ofs32 = var;
		fieldcache->varname = var->name;
	}
		
	return true;
}

eval_t *PDECL QC_GetEdictFieldValue(pubprogfuncs_t *ppf, struct edict_s *ed, const char *name, etype_t type, evalc_t *cache)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	fdef_t *var;
	if (!cache)
	{
		var = ED_FindField(progfuncs, name);
		if (!var || (var->type != type && type))
			return NULL;
		return (eval_t *) &(((int*)(((edictrun_t*)ed)->fields))[var->ofs]);
	}
	if (!cache->varname)
	{
		cache->varname = name;
		var = ED_FindField(progfuncs, name);		
		if (!var || (var->type != type && type))
		{
			cache->ofs32 = NULL;
			return NULL;
		}
		cache->ofs32 = var;
		cache->varname = var->name;
		if (!ed)
			return (void*)~0;	//something not null
		return (eval_t *) &(((int*)(((edictrun_t*)ed)->fields))[var->ofs]);
	}
	if (cache->ofs32 == NULL)
		return NULL;
	return (eval_t *) &(((int*)(((edictrun_t*)ed)->fields))[cache->ofs32->ofs]);
}

static struct edict_s *PDECL ProgsToEdict (pubprogfuncs_t *ppf, int progs)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	if ((unsigned)progs >= (unsigned)prinst.maxedicts)
	{
		externs->Printf("Bad entity index %i\n", progs);
		if (prinst.pr_depth)
		{
			PR_StackTrace (ppf, false);
//			progfuncs->funcs.pr_trace += 1;
		}
		progs = 0;
	}
	return (struct edict_s *)PROG_TO_EDICT_PB(progfuncs.inst, progs);
}
static int PDECL EdictToProgs (pubprogfuncs_t *ppf, struct edict_s *ed)
{
//	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	return EDICT_TO_PROG(progfuncs, ed);
}

string_t PDECL PR_StringToProgs			(pubprogfuncs_t *ppf, const char *str)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	char **ntable;
	int i, free=-1;

	if (!str)
		return 0;

	if (str >= progfuncs->funcs.stringtable && str < progfuncs->funcs.stringtable + prinst.addressableused)
		return str - progfuncs->funcs.stringtable;

	for (i = prinst.numallocedstrings-1; i >= 0; i--)
	{
		if (prinst.allocedstrings[i] == str)
			return (string_t)((unsigned int)i | STRING_STATIC);
		if (!prinst.allocedstrings[i])
			free = i;
	}

	if (free != -1)
	{
		i = free;
		prinst.allocedstrings[i] = (char*)str;
		return (string_t)((unsigned int)i | STRING_STATIC);
	}
	if (prinst.numallocedstrings < prinst.maxallocedstrings)
	{
		i = prinst.numallocedstrings++;
		prinst.allocedstrings[i] = (char*)str;
		return (string_t)((unsigned int)i | STRING_STATIC);
	}

	prinst.maxallocedstrings += 1024;
	ntable = progfuncs->funcs.parms->memalloc(sizeof(char*) * prinst.maxallocedstrings); 
	memcpy(ntable, prinst.allocedstrings, sizeof(char*) * prinst.numallocedstrings);
	memset(ntable + prinst.numallocedstrings, 0, sizeof(char*) * (prinst.maxallocedstrings - prinst.numallocedstrings));
	if (prinst.allocedstrings)
		progfuncs->funcs.parms->memfree(prinst.allocedstrings);
	prinst.allocedstrings = ntable;

	i = prinst.numallocedstrings++;
	prinst.allocedstrings[i] = (char*)str;
	return (string_t)((unsigned int)i | STRING_STATIC);
}
//if ed is null, fld points to a global. if str_is_static, then s doesn't need its own memory allocated.
static void PDECL PR_SetStringField(pubprogfuncs_t *progfuncs, struct edict_s *ed, string_t *fld, const char *str, pbool str_is_static)
{
	if (!str)
		*fld = 0;
	else
	{
#ifdef QCGC
		*fld = PR_AllocTempString(progfuncs, str);
#else
		if (!str_is_static)
			str = PR_AddString(progfuncs, str, 0, false);
		*fld = PR_StringToProgs(progfuncs, str);
#endif
	}
}

static char *PDECL PR_RemoveProgsString				(pubprogfuncs_t *ppf, string_t str)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	char *ret;

	//input string is expected to be an allocated string
	//if its a temp, or a constant, just return NULL.
	if (((unsigned int)str & STRING_SPECMASK) == STRING_STATIC)
	{
		int i = str & ~STRING_SPECMASK;
		if (i >= prinst.numallocedstrings)
		{
			PR_RunWarning(&progfuncs->funcs, "invalid static string %x\n", str);
			return NULL;
		}
		if (prinst.allocedstrings[i])
		{
			ret = prinst.allocedstrings[i];
			prinst.allocedstrings[i] = NULL;	//remove it
			return ret;
		}
		else
		{
			PR_RunWarning(&progfuncs->funcs, "invalid static string %x (already free)\n", str);
			return NULL;	//urm, was freed...
		}
	}
	PR_RunWarning(&progfuncs->funcs, "invalid static string %x\n", str);
	return NULL;
}

const char *ASMCALL PR_StringToNative				(pubprogfuncs_t *ppf, string_t str)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	if (((unsigned int)str & STRING_SPECMASK) == STRING_STATIC)
	{
		int i = str & ~STRING_SPECMASK;
		if (i >= prinst.numallocedstrings)
		{	
			if (!progfuncs->funcs.debug_trace)	//don't spam this
				PR_RunWarning(&progfuncs->funcs, "invalid static string %x\n", str);
			return "";
		}
		if (prinst.allocedstrings[i])
			return prinst.allocedstrings[i];
		else
		{
			if (!progfuncs->funcs.debug_trace)
				PR_RunWarning(&progfuncs->funcs, "invalid static string %x\n", str);
			return "";	//urm, was freed...
		}
	}
	if (((unsigned int)str & STRING_SPECMASK) == STRING_TEMP)
	{
		unsigned int i = str & ~STRING_SPECMASK;
		tempstr_t *ts;
		if (i >= prinst.maxtempstrings || !(ts=prinst.tempstrings[i]))
		{
			if (!progfuncs->funcs.debug_trace)
				PR_RunWarning(&progfuncs->funcs, "invalid temp string %x\n", str);
			return "";
		}
		return ts->value;
	}

	if ((unsigned int)str >= (unsigned int)prinst.addressableused)
	{
		if (!progfuncs->funcs.debug_trace)
			PR_RunWarning(&progfuncs->funcs, "invalid string offset %x\n", str);
		return "";
	}
	return progfuncs->funcs.stringtable + str;
}

/*FTESurf Patch 3030: find() by a text field: the first entity from e on whose field reads match, 0 for none, -1: ask the slow
  way. Every search compared the texts of all entities; a map that fires 400 outputs in one tick (surf_funhouse_v1) looks for
  each of its targets among 1,044 of them, twice, 7 ms in all. Now a search checks that each entity's field still holds the
  string it held when its hash was taken, and compares texts only where the hash fits. Entities are still asked in order and
  every field is still read, so the answer is the one it always was. Strings that are not temps can change unseen (the engine's
  own, the progs' memory): those are compared as before.*/
int PR_FindStringField(pubprogfuncs_t *ppf, unsigned int field, unsigned int e, const char *match)
{
#ifdef QCGC
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	stringindex_t *x, *old;
	unsigned int num, h, i;
	const char *c;
	if (ppf->StringToNative != PR_StringToNative)
		return -1;	//another kind of VM
	num = sv_num_edicts;
	for (x = old = prinst.stringindex, i = 0; i < STRINGINDEXES; i++, x++)
	{
		if (x->max && x->field == field)
			break;
		if (x->used < old->used)
			old = x;
	}
	if (i == STRINGINDEXES)
	{
		x = old;
		x->field = field;
		x->gen = prinst.stringgen - 1;
	}
	x->used = ++prinst.stringused;
	if (x->max < num)
	{
		free(x->seen);
		x->max = max(num, prinst.maxedicts);
		if (!(x->seen = malloc(sizeof(*x->seen) * x->max)))
		{
			x->max = 0;
			return -1;
		}
		x->gen = prinst.stringgen - 1;
	}
	if (x->gen != prinst.stringgen)
	{
		memset(x->seen, 0, sizeof(*x->seen) * x->max);
		x->gen = prinst.stringgen;
	}
#define STRINGHASH(h, c) for (h = 2166136261u; *c; c++) h = (h ^ (unsigned char)*c) * 16777619u
	c = match;
	STRINGHASH(h, c);
	for (; e < num; e++)
	{
		struct stringseen_s *s = &x->seen[e];
		edictrun_t *ed;
		string_t t;
		if (s->at && *s->at == s->handle && s->hash != h)
			continue;	//nearly all of them. The entity itself is not even read
		ed = prinst.edicttable[e];
		if (ED_ISFREE(ed))
			continue;
		t = ((string_t*)edvars(ed))[field];
		if (!t)
		{	//no text, and match is one
			s->hash = 2166136261u;
			s->handle = 0;
			s->at = (string_t*)edvars(ed) + field;
			continue;
		}
		if (!s->at || t != s->handle)
		{
			i = (unsigned int)t & ~STRING_SPECMASK;
			if (((unsigned int)t & STRING_SPECMASK) == STRING_TEMP && i < prinst.maxtempstrings && prinst.tempstrings[i])
			{
				c = prinst.tempstrings[i]->value;
				STRINGHASH(s->hash, c);
				prinst.tempstrings[i]->named = true;
				s->handle = t;
				s->at = (string_t*)edvars(ed) + field;
			}
			else
				s->at = NULL;	//its text can change unseen
		}
		if ((!s->at || s->hash == h) && !strcmp(PR_StringToNative(ppf, t), match))
			return e;
	}
	return 0;
#else
	return -1;
#endif
}

//guarentees a return value for tempstrings, but requires a small enough data size to do so.
eval_t *PR_GetReadTempStringPtr(progfuncs_t *progfuncs, string_t str, size_t offset, size_t datasize)
{
	static eval_t dummy;	//don't resize anything when reading.
	if (((unsigned int)str & STRING_SPECMASK) == STRING_TEMP)
	{
		unsigned int i = str & ~STRING_SPECMASK;
		tempstr_t *temp;
		if (i < prinst.maxtempstrings && (temp=prinst.tempstrings[i]))
		{
			if (offset + datasize <= temp->size)
				return (eval_t*)(temp->value + offset);
			else if (datasize <= sizeof(dummy))
				return &dummy;
		}
	}
	return NULL;
}
#ifdef QCGC
//FTESurf P2080: PR_RunGC's byte trigger counts every allocation and resize, header and rounding included.
static void PR_GCCountBytes(progfuncs_t *progfuncs, size_t n)
{
	size_t m = prinst.gcnewbytes + n;
	prinst.gcnewbytes = (m < prinst.gcnewbytes) ? (size_t)-1 : m;
	if (externs->gcstats)
	{
		m = externs->gcstats->totalbytes + n;
		externs->gcstats->totalbytes = (m < externs->gcstats->totalbytes) ? (size_t)-1 : m;
		externs->gcstats->windowbytes = prinst.gcnewbytes;
	}
}
static void PR_GCCountAlloc(progfuncs_t *progfuncs)
{
	if (prinst.gcnewallocs != (size_t)-1)
		prinst.gcnewallocs++;
	if (externs->gcstats)
	{
		if (externs->gcstats->totalallocs != (size_t)-1)
			externs->gcstats->totalallocs++;
		externs->gcstats->windowallocs = prinst.gcnewallocs;
	}
}
static void PR_GCWindowReset(progfuncs_t *progfuncs)
{	//a collection starts (or every temp goes): the triggers and the engine's window count from here
	prinst.gcnewbytes = prinst.gcnewallocs = 0;
	if (externs->gcstats)
		externs->gcstats->windowbytes = externs->gcstats->windowallocs = 0;
}
#define PR_GCCOUNTBYTES(n) PR_GCCountBytes(progfuncs, n)
#else
#define PR_GCCOUNTBYTES(n)
#endif
//FTESurf Patch 3030: somebody gets to write to a string's text (PR_FindStringField)
#define PR_StringWritten(temp) do {if ((temp)->named) {(temp)->named = false; prinst.stringgen++;}} while(0)
eval_t *PR_GetWriteTempStringPtr(progfuncs_t *progfuncs, string_t str, size_t offset, size_t datasize)
{
	if (((unsigned int)str & STRING_SPECMASK) == STRING_TEMP)
	{
		unsigned int i = str & ~STRING_SPECMASK;
		tempstr_t *temp;
		if (i < prinst.maxtempstrings && (temp=prinst.tempstrings[i]))
		{
			if (offset + datasize >= temp->size)
			{	//access is beyond the current size. expand it.
				unsigned int newsize;
				tempstr_t *newtemp;
				newsize = offset + datasize;
				if (newsize > (1u<<20u))
					return NULL;	//gotta have a cut-off point somewhere.
				newsize = (newsize+sizeof(float)-1)&~(sizeof(float)-1);
				newtemp = progfuncs->funcs.parms->memalloc(sizeof(tempstr_t) - sizeof(((tempstr_t*)NULL)->value) + newsize);
				if (!newtemp)
					return NULL;
				newtemp->size = newsize;
				newtemp->named = temp->named;
				memcpy(newtemp->value, temp->value, temp->size);
				memset(newtemp->value+temp->size, 0, newsize-temp->size);
				progfuncs->funcs.parms->memfree(temp);
				prinst.tempstrings[i] = temp = newtemp;
				PR_GCCOUNTBYTES(sizeof(tempstr_t) - sizeof(((tempstr_t*)NULL)->value) + newsize);
			}
			PR_StringWritten(temp);
			return (eval_t*)(temp->value + offset);
		}
	}
	return NULL;
}

//returns null for invalid accesses. WARNING: invalidates any other pointers to the same tempstring so use this before getting any read pointers (or strings!).
void *PR_PointerToNative_Resize(pubprogfuncs_t *inst, pint_t ptr, size_t offset, size_t datasize)
{
	progfuncs_t *progfuncs = (progfuncs_t*)inst;
	if (((unsigned int)ptr & STRING_SPECMASK) == STRING_TEMP)
	{	//buffer. these auto-upsize.
		unsigned int i = ptr & ~STRING_SPECMASK;
		tempstr_t *temp;
		if (i < prinst.maxtempstrings && (temp=prinst.tempstrings[i]))
		{
			if (datasize > temp->size || offset >= temp->size-datasize)
			{	//access is beyond the current size. expand it.
				unsigned int newsize;
				tempstr_t *newtemp;
				newsize = offset + datasize;
				if (newsize > (1u<<20u))
					return NULL;	//gotta have a cut-off point somewhere.
				newsize = (newsize+sizeof(float)-1)&~(sizeof(float)-1);
				newtemp = progfuncs->funcs.parms->memalloc(sizeof(tempstr_t) - sizeof(((tempstr_t*)NULL)->value) + newsize);
				if (!newtemp)
					return NULL;	//erk!
				newtemp->size = newsize;
				newtemp->named = temp->named;
				memcpy(newtemp->value, temp->value, temp->size);
				memset(newtemp->value+temp->size, 0, newsize-temp->size);
				progfuncs->funcs.parms->memfree(temp);
				prinst.tempstrings[i] = temp = newtemp;
				PR_GCCOUNTBYTES(sizeof(tempstr_t) - sizeof(((tempstr_t*)NULL)->value) + newsize);
			}
			PR_StringWritten(temp);
			return (eval_t*)(temp->value + offset);
		}
		return NULL;	//nothing not allocated.
	}
	else
	{	//regular pointer
		offset += ptr;
		if (datasize > inst->stringtablesize || offset >= inst->stringtablesize-datasize || !offset)
			return NULL;	//can't autoresize these. just fail.
		return inst->stringtable + ptr;
	}
	return NULL;
}
void *PR_PointerToNative_MoInvalidate(pubprogfuncs_t *inst, pint_t ptr, size_t offset, size_t datasize)
{
	progfuncs_t *progfuncs = (progfuncs_t*)inst;
	if (((unsigned int)ptr & STRING_SPECMASK) == STRING_TEMP)
	{	//buffer. these auto-upsize.
		unsigned int i = ptr & ~STRING_SPECMASK;
		tempstr_t *temp;
		if (i < prinst.maxtempstrings && (temp=prinst.tempstrings[i]))
		{
			if (datasize > temp->size || offset >= temp->size-datasize)
			{	//access is beyond the current size. we're not allowed to break any other pointers though, so just fail and let the caller handle that.
				return NULL;	//gotta have a cut-off point somewhere.
			}
			PR_StringWritten(temp);
			return (eval_t*)(temp->value + offset);
		}
		return NULL;	//nothing not allocated.
	}
	else
	{	//regular pointer
		offset += ptr;
		if (datasize > inst->stringtablesize || offset >= inst->stringtablesize-datasize || (!offset && datasize>1))
			return NULL;	//can't autoresize these. just fail.
		return inst->stringtable + ptr;
	}
	return NULL;
}

void QCBUILTIN PF_memgetval (pubprogfuncs_t *inst, struct globalvars_s *globals)
{
	progfuncs_t *progfuncs = (progfuncs_t*)inst;
	//read 32 bits from a pointer.
	int dst = G_INT(OFS_PARM0);
	float ofs = G_FLOAT(OFS_PARM1);
	int size = sizeof(int);
	if (ofs != (float)(int)ofs)
		PR_RunWarning(inst, "PF_memgetval: non-integer offset\n");
	dst += ofs*size;
	if (dst < 0 || dst+size >= inst->stringtablesize)
	{
		PR_RunError(inst, "PF_memgetval: invalid dest\n");
		return;
	}
	if (dst & 3)
		PR_RunWarning(inst, "PF_memgetval: misaligned pointer (%#x)\n", dst);
	G_INT(OFS_RETURN) = *(int*)(inst->stringtable + dst);
}
void QCBUILTIN PF_memsetval (pubprogfuncs_t *inst, struct globalvars_s *globals)
{
	progfuncs_t *progfuncs = (progfuncs_t*)inst;
	//write 32 bits to a pointer.
	int dst = G_INT(OFS_PARM0);
	float ofs = G_FLOAT(OFS_PARM1);
	int val = G_INT(OFS_PARM2);
	int size = sizeof(int);
	if (ofs != (float)(int)ofs)
		PR_RunWarning(inst, "PF_memsetval: non-integer offset\n");
	dst += ofs*size;
	if (dst < 0 || dst+size >= inst->stringtablesize)
	{
		PR_RunError(inst, "PF_memsetval: invalid dest\n");
		return;
	}
	if (dst & 3)
		PR_RunWarning(inst, "PF_memgetval: misaligned pointer (%#x)\n", dst);
	*(int*)(inst->stringtable + dst) = val;
}

//#define GCTIMINGS

#ifdef QCGC
#define smallbool char
static void PR_QCGC_MarkWords(smallbool *marked, void *mem, size_t memsize, size_t numtemps)
{
	unsigned int *str;	//the reference we're considering
	size_t p;

	//mark everything the qc has access to, even if it isn't even a string!
	//note that I did try specifically checking only data explicitly marked as a string type, but that was:
	//a) a smidge slower (lots of extra loops and conditions I guess)
	//b) doesn't work with pointers/structs (yes, we assume it'll all be aligned).
	//c) both methods got the same number of false positives in my test (2, probably dead strunzoned references)
	for (str = mem, p = 0; p < memsize; p+=sizeof(*str), str++)
	{
		if ((*str & STRING_SPECMASK) == STRING_TEMP)
		{
			unsigned int idx = *str &~ STRING_SPECMASK;
			if (idx < numtemps)
				marked[idx] = true;
		}
	}
}
static smallbool *PR_QCGC_Mark(void *mem, size_t memsize, size_t numtemps)
{
	smallbool *marked;	//just booleans. could compact.
	marked = malloc(sizeof(*marked) * numtemps);
	memset(marked, 0, sizeof(*marked) * numtemps);
	PR_QCGC_MarkWords(marked, mem, memsize, numtemps);
	return marked;
}
static size_t PR_QCGC_Sweep(progfuncs_t *progfuncs, smallbool *marked, tempstr_t **tempstrings, unsigned int numtemps)
{
	unsigned int p;
	unsigned int swept = 0;
#ifdef GCTIMINGS
	unsigned int unswept = 0;
	unsigned int errors = 0;
#endif
	for (p = 0; p < numtemps; p++)
	{
		if (marked[p])
		{	//still live...
#ifdef GCTIMINGS
			unswept++;

			if (!tempstrings[p])
				errors++;
#endif
		}
		else if (tempstrings[p])
		{	//not marked, but was valid at the time our snapshot was taken

#ifdef _DEBUG
			if (tempstrings[p] != prinst.tempstrings[p])
			{	//something weird happened. tempstrings are supposed to be immutable (at least in length).
				externs->Sys_Error("tempstring was reallocated while gc was running");
				continue;
			}
#endif

			swept++;

			//FIXME: Security Race: its possible for a mod to do weird manipulations to access the tempstring while we're still freeing it, allowing it to read something outside of its sandbox.
			//one option would be to have the main thread bounce it back to the worker after its complete, so we can actually free the memory only after main thread has acknowledged that its tempstrings are nulled.
			externs->memfree(tempstrings[p]);	//FTESurf Patch 1292: before the clear, which emptied this same array
			prinst.tempstrings[p] = NULL;		//(the old order freed NULL and leaked every swept string)
		}
	}

	free(marked);

	return swept;
}

#ifdef THREADEDGC
#include "quakedef.h"
#define PR_GC_MINTEMPS	131072	//FTESurf Patch 1292: a VM making 4k temps a second collected every 2.5 s at 21504
struct qcgccontext_s
{
	int done;
	size_t allocbytes;		//FTESurf Patch 1446: what was malloced, so the block can be reused
	unsigned int clearedtemps;	//number of temps that were swept away
	progfuncs_t *progfuncs;	//careful!

	size_t maxtemps;		//so it doesn't go stale
	tempstr_t **tempstrings;//so we don't get confused over temps added while marking
	unsigned int *dead;		//FTESurf Patch 1292: slots unmarked in the snapshot, for the main thread to clear
	size_t ndead;

	size_t memsize;
	const char *scan;		//FTESurf Patch 1481: the mirror, read at segofs/seglen; NULL: amem holds the segments packed
	unsigned int nseg;
	size_t segofs[QCGC_MAXSEGS], seglen[QCGC_MAXSEGS];
	unsigned int amem[1];
};
//FTESurf Patch 1292: the dead strings' memory, freed on a worker once the main thread has cleared their slots.
struct qcgcfree_s
{
	void (VARGS *memfree) (void *mem);	//the host's allocator itself: neither the VM nor its parms table are ours
	size_t n;
	size_t cap;					//FTESurf Patch 1446: kept by the VM (prinst.gcfree) between collections
	int busy;					//...its job has not finished yet
	int oneoff;					//...or not kept: the kept one was still busy, so its job frees this one
	tempstr_t *ptr[1];
};
static void PR_QCGC_FreeDone(void *ctx, void *data, size_t a, size_t b)
{
	struct qcgcfree_s *f = ctx;
	f->busy = false;
}
static void PR_QCGC_FreeJob(void *ctx, void *data, size_t a, size_t b)
{
	struct qcgcfree_s *f = ctx;
	size_t i;
	for (i = 0; i < f->n; i++)
		f->memfree(f->ptr[i]);
	if (f->oneoff)
		free(f);	//nothing waits for a one-off
	else	//FTESurf Patch 1446: the VM's own list; on the main thread, as gc->done is, or COM_WorkerPartialSync never wakes
		COM_InsertWork(WG_MAIN, PR_QCGC_FreeDone, f, NULL, 0, 0);
}
void PR_QCGC_Done(void *ctx, void *data, size_t a, size_t b)
{
	struct qcgccontext_s *gc = ctx;
	gc->done = true;
}
void PR_QCGC_Thread(void *ctx, void *data, size_t a, size_t b)
{
	struct qcgccontext_s *gc = ctx;
	smallbool *marked;

#ifdef GCTIMINGS
	double starttime, markedtime, endtime;
	starttime = Sys_DoubleTime();
#endif
	if (gc->scan)
	{	//FTESurf Patch 1481
		unsigned int i;
		marked = PR_QCGC_Mark(NULL, 0, gc->maxtemps);
		for (i = 0; i < gc->nseg; i++)
			PR_QCGC_MarkWords(marked, (void*)(gc->scan + gc->segofs[i]), gc->seglen[i], gc->maxtemps);
	}
	else
		marked = PR_QCGC_Mark(gc->amem, gc->memsize, gc->maxtemps);
#ifdef GCTIMINGS
	markedtime = Sys_DoubleTime();
#endif
	{	//FTESurf Patch 1292: no sweep here. A freed string left in the live table until the main thread caught up
		//would be read or freed again by anything holding its index where the scan cannot see (hash_add, memnostrings).
		size_t p, n = 0;
		for (p = 0; p < gc->maxtemps; p++)
			if (!marked[p] && gc->tempstrings[p])
				gc->dead[n++] = p;
		gc->ndead = n;
		gc->clearedtemps = 0;
		free(marked);
	}
#ifdef GCTIMINGS
	endtime = Sys_DoubleTime();
	(void)markedtime;	//FTESurf Patch 1292: (this print named a gc->externs the struct never had)
#endif

	COM_InsertWork(WG_MAIN, PR_QCGC_Done, gc, NULL, 0, 0);
}
#endif
static void PR_ExpandTempStrings(progfuncs_t *progfuncs, size_t newmax)
{
	tempstr_t **ntable;
#if defined(THREADEDGC) && defined(_WIN32) && !defined(WINRT)
	//FTESurf Patch 1481: pages the OS tracks writes to (zeroed), so a collection's start copies only the written ones
	pbool watch = true;
	ntable = VirtualAlloc(NULL, sizeof(*ntable) * newmax, MEM_RESERVE|MEM_COMMIT|MEM_WRITE_WATCH, PAGE_READWRITE);
	if (!ntable)
	{
		watch = false;
		ntable = progfuncs->funcs.parms->memalloc(sizeof(*ntable) * newmax);
		memset(ntable+prinst.maxtempstrings, 0, sizeof(*ntable) * (newmax-prinst.maxtempstrings));
	}
	memcpy(ntable, prinst.tempstrings, sizeof(*ntable) * prinst.maxtempstrings);
	if (prinst.tempstrings)
	{
		if (prinst.tablewatch)
			VirtualFree(prinst.tempstrings, 0, MEM_RELEASE);
		else
			progfuncs->funcs.parms->memfree(prinst.tempstrings);
	}
	prinst.tablewatch = watch;
	prinst.gctablevalid = 0;
#elif defined(QCGC_LINUXWATCH)
	size_t maplen;
	ntable = QCWW_Map(sizeof(*ntable) * newmax, &maplen);	//FTESurf Patch 1605: zeroed
	if (!ntable)
	{
		ntable = progfuncs->funcs.parms->memalloc(sizeof(*ntable) * newmax);
		memset(ntable+prinst.maxtempstrings, 0, sizeof(*ntable) * (newmax-prinst.maxtempstrings));
	}
	memcpy(ntable, prinst.tempstrings, sizeof(*ntable) * prinst.maxtempstrings);
	if (prinst.tempstrings)
	{
		if (prinst.tablemaplen)
			QCWW_Unmap(prinst.tempstrings, prinst.tablemaplen);
		else
			progfuncs->funcs.parms->memfree(prinst.tempstrings);
	}
	prinst.tablemaplen = maplen;
	prinst.tablewatch = !!maplen;
	prinst.gctablevalid = 0;
#else
	ntable = progfuncs->funcs.parms->memalloc(sizeof(*ntable) * newmax);
	memcpy(ntable, prinst.tempstrings, sizeof(*ntable) * prinst.maxtempstrings);
	memset(ntable+prinst.maxtempstrings, 0, sizeof(*ntable) * (newmax-prinst.maxtempstrings));
	if (prinst.tempstrings)
		progfuncs->funcs.parms->memfree(prinst.tempstrings);
#endif
	prinst.maxtempstrings = newmax;
	prinst.tempstrings = ntable;
}
/*
FTESurf Patch 1550: a VM that has stopped collecting grows this table until the allocation fails: 131072 slots
doubled+1024 eleven times is 0x80FFE000 bytes, which memalloc's int sign-extended into the 8-10 Nov crash records'
"BZ_Malloc: Failed on allocation of 18446744071578836992 bytes" (the P1417 file-length reading did not fit).
The step past 2^25 slots (from 16.9M, ~16x a board replay's 1M peak, P1481) stops with a named error instead
of the overflow (and of P1481's memalloc fallback, which took a truncated size); from 4.2M each step prints one
line, so a crash record's console tail says which VM and in what state. PR_QCGC_Finish and the unthreaded
collector still grow the table uncapped: a VM that collects but keeps half its temps live is not this case.
*/
#define PR_TEMPS_WARN	(1u<<22)
#define PR_TEMPS_CAP	(1u<<25)
#ifdef THREADEDGC
#define PR_GCSTATE(p)	((p)->inst.gccontext ? "a collection running" : "no collection running")
#else
#define PR_GCSTATE(p)	"collections not threaded"
#endif
static string_t PDECL PR_AllocTempStringLen			(pubprogfuncs_t *ppf, char **str, unsigned int len)
{
	progfuncs_t *progfuncs = (progfuncs_t *)ppf;
	int i;

	if (!str)
		return 0;

	if (prinst.livetemps == prinst.maxtempstrings)
	{	//FTESurf Patch 1292: no wait for a running collection -- its worker writes nothing of ours (PR_QCGC_Thread)
		size_t newmax = (size_t)prinst.maxtempstrings*2 + 1024;
		if (newmax > PR_TEMPS_CAP)
			externs->Sys_Error("%s: temp-string table full at %u slots, %u live (call depth %i, exit depth %i, %s)",
				pr_progstate[0].filename, prinst.maxtempstrings, prinst.livetemps, prinst.pr_depth, prinst.exitdepth,
				PR_GCSTATE(progfuncs));
		if (newmax >= PR_TEMPS_WARN)
			externs->Printf("%s: temp-string table grows to %u slots (%u live, call depth %i, exit depth %i, %s)\n",
				pr_progstate[0].filename, (unsigned int)newmax, prinst.livetemps, prinst.pr_depth, prinst.exitdepth,
				PR_GCSTATE(progfuncs));
		PR_ExpandTempStrings(progfuncs, newmax);
	}

	for (i = prinst.nexttempstring; i < prinst.maxtempstrings && prinst.tempstrings[i]; i++)
		;
	if (i == prinst.maxtempstrings)
	{
		for (i = 0; i < prinst.nexttempstring && prinst.tempstrings[i]; i++)
			;
		if (i == prinst.nexttempstring)
			return 0;	//panic!
	}
	prinst.nexttempstring = i;
	prinst.livetemps++;

	len = ((len+3)&~3);	//round up, primarily so its safe to use loadp_i to read the last few chars of the string

	prinst.tempstrings[i] = progfuncs->funcs.parms->memalloc(sizeof(tempstr_t) - sizeof(((tempstr_t*)NULL)->value) + len);
	prinst.tempstrings[i]->size = len;
	prinst.tempstrings[i]->named = false;
	*str = prinst.tempstrings[i]->value;
	PR_GCCountBytes(progfuncs, sizeof(tempstr_t) - sizeof(((tempstr_t*)NULL)->value) + len);
	PR_GCCountAlloc(progfuncs);

	return (string_t)((unsigned int)i | STRING_TEMP);
}
//FTESurf Patch 1446: the collector's main-thread phases, for r_spikes (every VM; cl_screen.c reads and zeroes)
double pr_gc_mainus, pr_gc_worstus;	//FTESurf Patch 2771: the dearest start, and what the last one read (sv_perfdump)
size_t pr_gc_scanned;
unsigned int pr_gc_starts, pr_gc_dones;
size_t pr_gc_bytes;
#ifdef THREADEDGC
/*FTESurf Patch 1446: the main thread clears what the worker found dead (Patch 1292). The free list is the VM's, kept
  with its pages (a fresh 1 MB list per collection faulted them in here); if its last job somehow still runs, a one-off
  list instead -- never a wait: COM_WorkerPartialSync runs main-thread work, which can run QC and re-enter this.
  Clearing in chunks across frames was tried: during a map load QC allocates faster than chunks clear, and the full
  table doubled to a million slots.*/
static void PR_QCGC_Finish(progfuncs_t *progfuncs)
{
	struct qcgccontext_s *gc = prinst.gccontext;
	struct qcgcfree_s *f = prinst.gcfree;
	double t0 = Sys_DoubleTime();
	size_t i, cleared = 0;
	if (f && f->busy)
	{
		f = malloc(sizeof(*f) - sizeof(f->ptr) + sizeof(f->ptr[0]) * (gc->ndead ? gc->ndead : 1));
		f->oneoff = true;
	}
	else if (!f || f->cap < gc->ndead)
	{
		free(f);
		f = prinst.gcfree = malloc(sizeof(*f) - sizeof(f->ptr) + sizeof(f->ptr[0]) * (gc->maxtemps + 1));
		f->cap = gc->maxtemps + 1;
		f->oneoff = false;
	}
	f->busy = false;
	f->memfree = externs->memfree;
	for (i = 0; i < gc->ndead; i++)
	{
		unsigned int p = gc->dead[i];
		if (p < prinst.maxtempstrings && prinst.tempstrings[p] && prinst.tempstrings[p] == gc->tempstrings[p])
		{	//still the pointer the snapshot saw unreferenced (a resize since usually changes it; either way the slot
			//is cleared before its memory is queued, so a lookup gets "", never freed memory)
			f->ptr[cleared++] = prinst.tempstrings[p];
			prinst.tempstrings[p] = NULL;
		}
	}
	f->n = cleared;
	prinst.livetemps -= cleared;
	prinst.stringgen++;	//FTESurf Patch 3030: their numbers are free for other texts
	if (cleared)	//FTESurf Patch 1629: see the same-thread sweep below
		prinst.nexttempstring = 0;
	if (cleared)
	{
		f->busy = !f->oneoff;
		COM_InsertWork(WG_LOADER, PR_QCGC_FreeJob, f, NULL, 0, 0);
	}
	else if (f->oneoff)
		free(f);
	free(prinst.gcspare);
	prinst.gcspare = gc;	//kept for the next collection
	prinst.gccontext = NULL;
	if (externs->gcstats)
		externs->gcstats->collecting = false;	//FTESurf P2080
#ifdef QCGC_WATCHABLE
	prinst.gclivebase = prinst.livetemps;	//FTESurf Patch 1481
#endif

	//if over half the (max)strings are still live, just increase the max so we are not spamming collections
	//(review 2: on livetemps, as before, or a collection whose survivors sit just under half restarts at once)
	if (prinst.livetemps >= prinst.maxtempstrings/2)
		PR_ExpandTempStrings(progfuncs, prinst.maxtempstrings * 2);
	if (prinst.maxtempstrings < PR_GC_MINTEMPS)	//FTESurf Patch 1292: each collection costs the main thread a copy
		PR_ExpandTempStrings(progfuncs, PR_GC_MINTEMPS);
	pr_gc_mainus += (Sys_DoubleTime() - t0) * 1e6;
	pr_gc_dones++;
}
#if defined(THREADEDGC) && defined(QCGC_WATCHABLE)
#ifdef QCGC_LINUXWATCH
typedef size_t qcww_count_t;
typedef unsigned int qcww_gran_t;
#define QCGC_GETWRITEWATCH QCWW_GetWriteWatch	//FTESurf Patch 1605
#else
typedef ULONG_PTR qcww_count_t;
typedef DWORD qcww_gran_t;
#define QCGC_GETWRITEWATCH(b,s,p,c,g) GetWriteWatch(WRITE_WATCH_FLAG_RESET,b,s,p,c,g)
#endif
size_t pr_gc_copied, pr_gc_mismatch;	//FTESurf Patch 1481: bytes the last start copied; differing bytes pr_gc_writewatch 2 found
//[s, e) of the hunk into the mirror where it lies inside the GC's segments
static void PR_QCGC_MirrorRange(progfuncs_t *progfuncs, size_t s, size_t e, const size_t *ofs, const size_t *len, unsigned int n)
{
	unsigned int i;
	for (i = 0; i < n; i++)
	{
		size_t a = ofs[i], b = ofs[i] + len[i];
		if (b <= s)
			continue;
		if (a >= e)
			break;
		if (a < s)
			a = s;
		if (b > e)
			b = e;
		memcpy(prinst.gcmirror + a, prinst.addressablehunk + a, b - a);
		pr_gc_copied += b - a;
	}
}
/*FTESurf Patch 1481: bring the mirror up to the hunk at the GC's segments -- the pages written since the last start
  (GetWriteWatch, reset in the same call), or all of them the first time, after a relocation, or when memnostrings'
  blocks changed (the mirror never held what they covered). Only the main thread writes the hunk and the mirror, and
  the mirror only here, while no collection runs, so a page written after the reset is the next start's.
  False: the mirror cannot be used, and the caller copies the segments packed, as before.*/
static pbool PR_QCGC_Snapshot(progfuncs_t *progfuncs, const size_t *ofs, const size_t *len, unsigned int n)
{
	size_t used = prinst.addressableused, span = (used + 4095) & ~(size_t)4095, i;
	qcww_count_t count;
	qcww_gran_t gran;
	unsigned int k, numgone = 0;
	unsigned int gone[NOSTR_MAX][2];
	if (!prinst.hunkwatch || externs->gcwritewatch <= 0 || !used)
		return false;
	if (prinst.gcmirrorcap < span)
	{	//sized for the whole hunk, so offsets match; only the segments' pages are ever touched
		/*FTESurf Patch 2750: an eighth more was too little for surf_monolith's server, 19.7 MB when its map is up and 23.4
		  once a run is recorded: the copy was thrown away and made again in play, 7 to 9 ms. Room nothing touches costs
		  nothing, and what is mirrored already stays. P2756: bhop_sqee's server goes from 8.6 MB to 43.*/
		size_t cap = span + (span/4 > 48*1024*1024 ? span/4 : 48*1024*1024);
		char *grown = realloc(prinst.gcmirror, cap);
		if (!grown)
			free(prinst.gcmirror);
		prinst.gcmirror = grown;
		free(prinst.gcpages);
		prinst.gcpages = malloc(sizeof(*prinst.gcpages) * (cap/4096 + 1));
		if (!prinst.gcmirror || !prinst.gcpages)
		{
			free(prinst.gcmirror), prinst.gcmirror = NULL;
			free(prinst.gcpages), prinst.gcpages = NULL;
			prinst.gcmirrorcap = prinst.gcpagescap = prinst.gcmirrorused = 0;
			return false;
		}
		prinst.gcmirrorcap = cap;
		prinst.gcpagescap = cap/4096 + 1;
	}
	if (prinst.gcnumnostr != prinst.numnostr || memcmp(prinst.gcnostr_start, prinst.nostr_start, sizeof(*prinst.nostr_start)*prinst.numnostr)
		|| memcmp(prinst.gcnostr_end, prinst.nostr_end, sizeof(*prinst.nostr_end)*prinst.numnostr))
	{
		/*FTESurf Patch 2731: the mirror stays true outside the blocks it knew. One that is gone, or has other bounds, was never
		  mirrored: its range is copied below with the written pages. (Any change used to copy the whole VM: 31 MB, 11 to 15 ms
		  for bhop_canals' server.)*/
		unsigned int j;
		for (k = 0; k < prinst.gcnumnostr; k++)
		{
			for (j = 0; j < prinst.numnostr; j++)
				if (prinst.nostr_start[j] == prinst.gcnostr_start[k] && prinst.nostr_end[j] == prinst.gcnostr_end[k])
					break;
			if (j == prinst.numnostr)
			{
				gone[numgone][0] = prinst.gcnostr_start[k];
				gone[numgone++][1] = prinst.gcnostr_end[k];
			}
		}
		prinst.gcnumnostr = prinst.numnostr;
		memcpy(prinst.gcnostr_start, prinst.nostr_start, sizeof(*prinst.nostr_start)*prinst.numnostr);
		memcpy(prinst.gcnostr_end, prinst.nostr_end, sizeof(*prinst.nostr_end)*prinst.numnostr);
	}
	count = prinst.gcpagescap;
	if (QCGC_GETWRITEWATCH(prinst.addressablehunk, span, prinst.gcpages, &count, &gran) || gran != 4096 || count >= prinst.gcpagescap)
		prinst.gcmirrorused = 0;	//(a full list could have been cut short)
	pr_gc_copied = 0;
	if (!prinst.gcmirrorused)
		PR_QCGC_MirrorRange(progfuncs, 0, used, ofs, len, n);
	else
	{
		for (i = 0; i < count; i++)
		{
			size_t o = (char*)prinst.gcpages[i] - prinst.addressablehunk;
			if (o < prinst.gcmirrorused)	//the grown part is copied whole below
				PR_QCGC_MirrorRange(progfuncs, o, o + 4096 < prinst.gcmirrorused ? o + 4096 : prinst.gcmirrorused, ofs, len, n);
		}
		if (used > prinst.gcmirrorused)	//grown since: unwritten new pages hold what the block held, which the mirror never saw
			PR_QCGC_MirrorRange(progfuncs, prinst.gcmirrorused, used, ofs, len, n);
		for (k = 0; k < numgone; k++)
			PR_QCGC_MirrorRange(progfuncs, gone[k][0], gone[k][1], ofs, len, n);
	}
	prinst.gcmirrorused = used;
	if (externs->gcwritewatch == 2)
	{	//verify: at the segments the mirror must equal the hunk; if not, say so and copy them all
		size_t bad = 0, c;
		for (k = 0; k < n; k++)
			for (i = ofs[k]; i < ofs[k] + len[k]; i += c)
			{
				c = ofs[k] + len[k] - i < 4096 ? ofs[k] + len[k] - i : 4096;
				if (memcmp(prinst.gcmirror + i, prinst.addressablehunk + i, c))
				{
					size_t j;
					for (j = 0; j < c; j++)
						bad += prinst.gcmirror[i+j] != prinst.addressablehunk[i+j];
				}
			}
		pr_gc_mismatch += bad;
		externs->Printf("pr_gc_writewatch: copied %u of %u bytes (%u segments), %u differed from the hunk\n", (unsigned)pr_gc_copied, (unsigned)used, n, (unsigned)bad);
		if (bad)
		{
			size_t copied = pr_gc_copied;
			PR_QCGC_MirrorRange(progfuncs, 0, used, ofs, len, n);
			pr_gc_copied = copied;
		}
	}
	return true;
}
/*FTESurf Patch 2756: what the hunk grew by since the last start, mirrored ahead of the next one a slice at a time. The
  next start copied all of it in one frame: bhop_sqee's server script takes 34 MB more once its map runs, 11 ms in the
  first seconds of play. Each slice's write watch is reset with its copy, so what is written there later is the next
  start's, like any page below gcmirrorused. Only while the skipped blocks are the ones the mirror knows (a block that
  came and went between two starts would leave a hole here), and never while a collection reads the mirror.*/
#define QCGC_AHEAD (1024*1024)
#define PR_QCGC_BEHIND(p) (prinst.gcmirrorused && !prinst.gccontext && prinst.addressableused > prinst.gcmirrorused + 2*QCGC_AHEAD)
static void PR_QCGC_MirrorAhead(progfuncs_t *progfuncs)
{
	static double last;	//every VM's together: one slice in two milliseconds
	double now;
	size_t from = prinst.gcmirrorused & ~(size_t)4095, to = from + QCGC_AHEAD, ofs[NOSTR_MAX+1], len[NOSTR_MAX+1], copied;
	qcww_count_t count = prinst.gcpagescap;
	qcww_gran_t gran;
	if (!prinst.hunkwatch || externs->usethreadedgc != 1 || externs->gcwritewatch <= 0 || to > prinst.gcmirrorcap || prinst.gcpagescap <= QCGC_AHEAD/4096)
		return;
	if (prinst.gcnumnostr != prinst.numnostr || memcmp(prinst.gcnostr_start, prinst.nostr_start, sizeof(*prinst.nostr_start)*prinst.numnostr)
		|| memcmp(prinst.gcnostr_end, prinst.nostr_end, sizeof(*prinst.nostr_end)*prinst.numnostr))
		return;
	now = Sys_DoubleTime();
	if (now < last + 0.002 && now >= last)
		return;
	last = now;
	if (QCGC_GETWRITEWATCH(prinst.addressablehunk + from, QCGC_AHEAD, prinst.gcpages, &count, &gran) || gran != 4096)
	{
		prinst.gcmirrorused = 0;	//some pages' writes may be lost: the next start copies everything
		return;
	}
	copied = pr_gc_copied;	//(the last start's, for r_spikes)
	PR_QCGC_MirrorRange(progfuncs, from, to, ofs, len, PR_QCGC_Segments(progfuncs, ofs, len));
	pr_gc_copied = copied;
	prinst.gcmirrorused = to;
	now = (Sys_DoubleTime() - now) * 1e6;
	pr_gc_mainus += now;
	if (pr_gc_worstus < now)
		pr_gc_worstus = now;
}
/*FTESurf Patch 1481: the slot table's mirror brought up to the table -- its written pages, or all of it after an
  expansion (a new table) or the first time. False: the caller copies the table into the block, as before.*/
static pbool PR_QCGC_TableSnapshot(progfuncs_t *progfuncs)
{
	size_t bytes = sizeof(*prinst.tempstrings) * prinst.maxtempstrings, span = (bytes + 4095) & ~(size_t)4095, i;
	qcww_count_t count;
	qcww_gran_t gran;
	if (!prinst.tablewatch || externs->gcwritewatch <= 0 || !prinst.maxtempstrings)
		return false;
	if (prinst.gctablecap < prinst.maxtempstrings)
	{
		free(prinst.gctable);
		free(prinst.gctabpages);
		prinst.gctable = malloc(span);
		prinst.gctabpages = malloc(sizeof(*prinst.gctabpages) * (span/4096 + 1));
		if (!prinst.gctable || !prinst.gctabpages)
		{
			free(prinst.gctable), prinst.gctable = NULL;
			free(prinst.gctabpages), prinst.gctabpages = NULL;
			prinst.gctablecap = prinst.gctabpagescap = prinst.gctablevalid = 0;
			return false;
		}
		prinst.gctablecap = span / sizeof(*prinst.gctable);
		prinst.gctabpagescap = span/4096 + 1;
		prinst.gctablevalid = 0;
	}
	count = prinst.gctabpagescap;
	if (QCGC_GETWRITEWATCH(prinst.tempstrings, span, prinst.gctabpages, &count, &gran) || gran != 4096 || count >= prinst.gctabpagescap)
		prinst.gctablevalid = 0;
	if (prinst.gctablevalid != prinst.maxtempstrings)
	{
		memcpy(prinst.gctable, prinst.tempstrings, bytes);
		pr_gc_copied += bytes;
	}
	else for (i = 0; i < count; i++)
	{
		size_t o = (char*)prinst.gctabpages[i] - (char*)prinst.tempstrings, n = 4096;
		if (o >= bytes)
			continue;
		if (o + n > bytes)
			n = bytes - o;
		memcpy((char*)prinst.gctable + o, prinst.gctabpages[i], n);
		pr_gc_copied += n;
	}
	prinst.gctablevalid = prinst.maxtempstrings;
	if (externs->gcwritewatch == 2)
	{
		size_t bad = 0;
		for (i = 0; i < prinst.maxtempstrings; i++)
			bad += prinst.gctable[i] != prinst.tempstrings[i];
		pr_gc_mismatch += bad;
		externs->Printf("pr_gc_writewatch: table %u slots, %u differed\n", prinst.maxtempstrings, (unsigned)bad);
		if (bad)
			memcpy(prinst.gctable, prinst.tempstrings, bytes);
	}
	return true;
}
#endif
/*FTESurf Patch 1451: the collector's kept buffers (Patch 1446), allocated and touched now -- CL_MakeActive, behind
  the loading screen -- or the first collection in play faults ~25-30 MB of fresh pages in on the main thread.*/
static void PDECL PR_PrewarmGC(pubprogfuncs_t *ppf)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	size_t ofs[QCGC_MAXSEGS], len[QCGC_MAXSEGS], padded = 0, temps, need;
	unsigned int n;
	struct qcgccontext_s *gc;
	if (!externs->usethreadedgc || externs->usethreadedgc == 2 || prinst.gccontext)
		return;
	n = PR_QCGC_Segments(progfuncs, ofs, len);
#ifdef QCGC_WATCHABLE
	if (!PR_QCGC_Snapshot(progfuncs, ofs, len, n))	//FTESurf Patch 1481: the mirror's full copy now; the block needs no room for one
#endif
		n = PR_QCGC_SegmentsFor(progfuncs, ofs, len, true), padded = (PR_QCGC_Pack(progfuncs, NULL, ofs, len, n, PR_QCGC_Entities(progfuncs)) + 7) & ~(size_t)7;	//P2785
	temps = prinst.maxtempstrings > PR_GC_MINTEMPS ? prinst.maxtempstrings : PR_GC_MINTEMPS;	//the floor the first finish sets
#ifdef QCGC_WATCHABLE
	if (!padded && prinst.tablewatch)	//FTESurf Patch 1481: the table is mirrored, not copied into the block
		need = sizeof(*gc) - sizeof(gc->amem) + sizeof(*gc->dead)*temps;
	else
#endif
	need = sizeof(*gc) - sizeof(gc->amem) + padded + (sizeof(*gc->tempstrings) + sizeof(*gc->dead))*temps;
	if (!prinst.gcspare || prinst.gcspare->allocbytes < need)
	{
		free(prinst.gcspare);
		gc = prinst.gcspare = malloc(need + need/8);
		memset(gc, 0, need + need/8);
		gc->allocbytes = need + need/8;
	}
	if (!prinst.gcfree || (!prinst.gcfree->busy && prinst.gcfree->cap < temps + 1))
	{	//a busy one belongs to its job until PR_QCGC_FreeDone
		struct qcgcfree_s *f;
		size_t bytes = sizeof(*f) - sizeof(f->ptr) + sizeof(f->ptr[0]) * (temps + 1);
		free(prinst.gcfree);
		f = prinst.gcfree = malloc(bytes);
		memset(f, 0, bytes);
		f->cap = temps + 1;
	}
}
#endif
#ifdef THREADEDGC
//FTESurf Patch 2785, pr_gc_writewatch 2: which temp strings only the words left out seem to refer to (a float can look so)
static void PR_QCGC_CheckPack(progfuncs_t *progfuncs, void *packed, size_t size, unsigned int numents)
{
	smallbool *some = PR_QCGC_Mark(packed, size, prinst.maxtempstrings), *all = PR_QCGC_Mark(NULL, 0, prinst.maxtempstrings), *stale;
	unsigned int i, e, w, live = 0, lost = 0, left = 0, n;
	size_t whole = 0, ofs[QCGC_MAXSEGS], len[QCGC_MAXSEGS];
	n = PR_QCGC_Segments(progfuncs, ofs, len);
	stale = prinst.localstack ? PR_QCGC_Mark(prinst.localstack + prinst.localstack_used, sizeof(int)*(LOCALSTACK_SIZE - prinst.localstack_used), prinst.maxtempstrings) : NULL;
	for (i = 0; i < n; i++)
	{
		PR_QCGC_MarkWords(all, prinst.addressablehunk + ofs[i], len[i], prinst.maxtempstrings);
		whole += len[i];
	}
	for (i = 0; i < prinst.maxtempstrings; i++)
	{
		if (!prinst.tempstrings[i])
			continue;
		live += some[i];
		if (some[i] && !all[i])
			externs->Printf("pr_gc_writewatch: temp %u is in the copy and not in the memory\n", i);
		if (!all[i] || some[i])
			continue;
		if (stale && stale[i])
		{	//what a finished function left on the stack
			left++;
			continue;
		}
		lost++;
		for (e = 0; e < numents && lost <= 8; e++)
			for (w = 0; w < prinst.fields_size/4; w++)
				if (((unsigned int*)(prinst.addressablehunk + prinst.gcents[e]))[w] == (STRING_TEMP|i))
				{
					fdef_t *f = ED_FieldAtOfs(progfuncs, w);
					externs->Printf("pr_gc_writewatch: temp %u \"%.40s\" only in field %s (type %u)\n", i, prinst.tempstrings[i]->value, f?f->name:"?", f?f->type:0);
				}
	}
#ifdef QCGC_WATCHABLE
	pr_gc_mismatch += lost;
#endif
	externs->Printf("pr_gc_writewatch: read %u of %u bytes (%u entities, %u of %u words), %u live, %u only on the unused stack, %u lost\n", (unsigned)size, (unsigned)whole, numents, prinst.gctextwords, prinst.fields_size/4, live, left, lost);
	free(stale);
	free(some);
	free(all);
}
#endif
void PR_RunGC (progfuncs_t *progfuncs)
{
	/* FTESurf diagnostic: pr_gc_threaded 2 switches the collector OFF entirely.

	   surf_kitsune crashes ~5 times in 8 during CSQC_WorldLoaded with
	   STATUS_HEAP_CORRUPTION, and gdb puts the fault inside this function.  That
	   is not the same claim as "the collector is wrong": this is the first heavy
	   free() traffic in the whole load, so it is also the first place an
	   unrelated heap corruption would be DETECTED.  Turning it off separates the
	   two -- temp strings simply leak for the life of the VM, which costs a few
	   MB on a test run and nothing else.

	   Carried on usethreadedgc rather than a new extern so that qclib's public
	   header does not change; 2 is deliberately outside the cvar's documented
	   0/1 and is a diagnostic value, not a shipping one. */
	if (externs->usethreadedgc == 2)
		return;

#ifdef THREADEDGC
#ifdef QCGC_WATCHABLE
	if (PR_QCGC_BEHIND(progfuncs))
		PR_QCGC_MirrorAhead(progfuncs);	//FTESurf Patch 2756
#endif
	if (!prinst.gccontext)
#endif
	{
		if (prinst.livetemps < prinst.maxtempstrings/2 || prinst.nexttempstring < prinst.maxtempstrings/2)
		{	//don't bother yet
			//FTESurf P2080: ...unless many bytes are new (the counts above never see a few big strings), or many
			//temps since the last start (a table a burst grew waits for half of it live; the engine's read pause
			//(sv_main.c SV_PauseReads) is lifted only by a start)
			pbool bytes = (externs->gcbytetrigger && prinst.gcnewbytes >= externs->gcbytetrigger)
				|| (externs->gcalloctrigger && prinst.gcnewallocs >= externs->gcalloctrigger);
#if defined(THREADEDGC) && defined(QCGC_WATCHABLE)
			//FTESurf Patch 1481: a table a burst grew (a replay loading: 2M slots, ~700 live after) would wait for a
			//million new temps and clear them in one frame. With both copies incremental, collect every
			//PR_GC_MINTEMPS/2 new ones instead.
			if (!bytes && !(prinst.maxtempstrings > PR_GC_MINTEMPS && prinst.livetemps >= prinst.gclivebase + PR_GC_MINTEMPS/2
				&& externs->usethreadedgc == 1 && externs->gcwritewatch > 0 && prinst.hunkwatch && prinst.tablewatch))
#else
			if (!bytes)
#endif
				return;
		}
		PR_GCWindowReset(progfuncs);	//FTESurf P2080: a collection starts now (threaded or same-thread, below)
#ifdef THREADEDGC
		if (externs->usethreadedgc)
		{
#ifdef GCTIMINGS
			double starttime = Sys_DoubleTime(), endtime;
#endif
			double gc_t0 = Sys_DoubleTime();
			size_t ofs[QCGC_MAXSEGS], len[QCGC_MAXSEGS], memsize = 0, padded;	//FTESurf Patch 763: copy what is read
			unsigned int n = PR_QCGC_Segments(progfuncs, ofs, len), i, numents = 0;
			struct qcgccontext_s *gc;
			pbool mirrored = false, tabled = false;
			for (i = 0; i < n; i++)
				memsize += len[i];
#ifdef QCGC_WATCHABLE
			mirrored = PR_QCGC_Snapshot(progfuncs, ofs, len, n);	//FTESurf Patch 1481
			tabled = mirrored && PR_QCGC_TableSnapshot(progfuncs);	//FTESurf Patch 1481
#endif
			if (!mirrored)
			{	//FTESurf Patch 2785
				n = PR_QCGC_SegmentsFor(progfuncs, ofs, len, true);
				numents = PR_QCGC_Entities(progfuncs);
				memsize = PR_QCGC_Pack(progfuncs, NULL, ofs, len, n, numents);
			}
			padded = mirrored ? 0 : (memsize + 7) & ~(size_t)7;
			{	//FTESurf Patch 1446: reuse the last block -- a fresh ~25 MB one faulted in every page during the copy
				//below and was freed again at the finish, 5-8 ms of main thread each (surf_nuclear, the PC)
				size_t need = sizeof(*gc) - sizeof(gc->amem) + padded + ((tabled ? 0 : sizeof(*gc->tempstrings)) + sizeof(*gc->dead))*prinst.maxtempstrings;
				gc = prinst.gcspare;
				prinst.gcspare = NULL;
				if (!gc || gc->allocbytes < need)
				{
					free(gc);
					gc = malloc(need + need/8);	//headroom, so the hunk growing a little does not reallocate
					gc->allocbytes = need + need/8;
				}
				prinst.gccontext = gc;
			}
			gc->done = false;
			gc->clearedtemps = 0;
			gc->progfuncs = progfuncs;
			gc->ndead = 0;

			gc->memsize = memsize;
			gc->scan = NULL;
#ifdef QCGC_WATCHABLE
			if (mirrored)
			{	//FTESurf Patch 1481: the worker reads the mirror at the segments; amem holds only the tables
				gc->scan = prinst.gcmirror;
				gc->nseg = n;
				memcpy(gc->segofs, ofs, sizeof(*ofs) * n);
				memcpy(gc->seglen, len, sizeof(*len) * n);
			}
			else
#endif
			{
				PR_QCGC_Pack(progfuncs, (char*)gc->amem, ofs, len, n, numents);
				memset((char*)gc->amem + memsize, 0, padded - memsize);
				if (externs->gcwritewatch == 2)
					PR_QCGC_CheckPack(progfuncs, gc->amem, memsize, numents);
			}

			gc->maxtemps = prinst.maxtempstrings;
#ifdef QCGC_WATCHABLE
			if (tabled)
			{	//FTESurf Patch 1481: the worker and the finish read the table's mirror, which only the next start writes
				gc->tempstrings = prinst.gctable;
				gc->dead = (unsigned int*)((char*)gc->amem+padded);
			}
			else
#endif
			{
				gc->tempstrings = (void*)((char*)gc->amem+padded);
				gc->dead = (unsigned int*)(gc->tempstrings + gc->maxtemps);	//FTESurf Patch 1446: in the kept block, not a malloc per collection
				memcpy(gc->tempstrings, prinst.tempstrings, sizeof(*gc->tempstrings)*gc->maxtemps);
			}

			COM_InsertWork(WG_LOADER, PR_QCGC_Thread, gc, NULL, 0, 0);
			if (externs->gcstats)
				externs->gcstats->collecting = true;	//FTESurf P2080: until PR_QCGC_Finish
			gc_t0 = (Sys_DoubleTime() - gc_t0) * 1e6;
			pr_gc_mainus += gc_t0;
			if (pr_gc_worstus < gc_t0)
				pr_gc_worstus = gc_t0;
			pr_gc_scanned = memsize;
			pr_gc_starts++;
			pr_gc_bytes = padded + (tabled ? 0 : sizeof(*gc->tempstrings)*gc->maxtemps);
#ifdef QCGC_WATCHABLE
			if (mirrored)
				pr_gc_bytes += pr_gc_copied;	//FTESurf Patch 1481: the pages refreshed
#endif

#ifdef GCTIMINGS
			endtime = Sys_DoubleTime();
			externs->Printf("preparetime=%f\n", (endtime - starttime));
#endif
			return;
		}
#endif
		{	//same-thread gc.
			size_t ofs[QCGC_MAXSEGS], len[QCGC_MAXSEGS];
			unsigned int n = PR_QCGC_Segments(progfuncs, ofs, len), i;
			smallbool *marked = PR_QCGC_Mark(NULL, 0, prinst.maxtempstrings);
			size_t swept;
			for (i = 0; i < n; i++)
				PR_QCGC_MarkWords(marked, prinst.addressablehunk + ofs[i], len[i], prinst.maxtempstrings);
			swept = PR_QCGC_Sweep(progfuncs, marked, prinst.tempstrings, prinst.maxtempstrings);
			prinst.stringgen++;	//FTESurf Patch 3030
			prinst.livetemps -= swept;
			/*FTESurf Patch 1629: refill the freed low slots first. The allocator searched on from wherever it stopped,
			  and PR_RunGC starts a collection only once that pointer is past half the table -- after a collection the
			  pointer wrapped low and the table filled with garbage first, doubling each cycle on Linux without P1481's
			  budget trigger (no userfaultfd): metalgio's menu.dat hit 16.9M slots, 0.1.48. Low reuse makes it track use.*/
			if (swept)
				prinst.nexttempstring = 0;

			//if over half the (max)strings are still live, just increase the max so we are not spamming collections
			if (prinst.livetemps >= prinst.maxtempstrings/2)
				PR_ExpandTempStrings(progfuncs, prinst.maxtempstrings * 2);
		}
	}
#ifdef THREADEDGC
	else if (prinst.gccontext->done)
		PR_QCGC_Finish(progfuncs);
#endif
}

static void PR_FreeAllTemps			(progfuncs_t *progfuncs)
{
	unsigned int i;
#ifdef THREADEDGC
	//FTESurf Patch 1446 review 2: both re-read each pass -- a wait runs main-thread work, which may start or finish one
	while (prinst.gccontext || (prinst.gcfree && prinst.gcfree->busy))
	{
		if (prinst.gccontext)
		{
			COM_WorkerPartialSync(prinst.gccontext, &prinst.gccontext->done, false);
			if (prinst.gccontext && prinst.gccontext->done)
				PR_QCGC_Finish(progfuncs);
		}
		else
			COM_WorkerPartialSync(prinst.gcfree, &prinst.gcfree->busy, true);
	}
	free(prinst.gcspare);
	prinst.gcspare = NULL;
	free(prinst.gctextruns);	//FTESurf Patch 2785
	free(prinst.gcents);
	prinst.gctextruns = prinst.gcents = NULL;
	prinst.gcentscap = 0;
	free(prinst.gcfree);
	prinst.gcfree = NULL;
#ifdef QCGC_WATCHABLE
	free(prinst.gcmirror), prinst.gcmirror = NULL;	//FTESurf Patch 1481
	free(prinst.gcpages), prinst.gcpages = NULL;
	prinst.gcmirrorcap = prinst.gcpagescap = prinst.gcmirrorused = 0;
	free(prinst.gctable), prinst.gctable = NULL;
	free(prinst.gctabpages), prinst.gctabpages = NULL;
	prinst.gctablecap = prinst.gctabpagescap = prinst.gctablevalid = 0;
	prinst.gclivebase = 0;
#endif
#endif
	PR_GCWindowReset(progfuncs);	//FTESurf P2080: every temp goes below
	if (externs->gcstats)
		externs->gcstats->collecting = false;
	for (i = 0; i < prinst.maxtempstrings; i++)
	{
		externs->memfree(prinst.tempstrings[i]);
		prinst.tempstrings[i] = NULL;
	}
	prinst.maxtempstrings = 0;
	prinst.nexttempstring = 0;
	prinst.livetemps = 0;
	prinst.stringgen++;	//FTESurf Patch 3030
}
#else
static string_t PDECL PR_AllocTempStringLen			(pubprogfuncs_t *ppf, char **str, unsigned int len)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	tempstr_t **ntable, *n;
	int newmax;
	int i;

	if (!str)
		return 0;

	if (prinst.numtempstrings == prinst.maxtempstrings)
	{
		newmax = prinst.maxtempstrings + 1024;
		ntable = progfuncs->funcs.parms->memalloc(sizeof(char*) * newmax);
		memcpy(ntable, prinst.tempstrings, sizeof(char*) * prinst.numtempstrings);
		prinst.maxtempstrings = newmax;
		if (prinst.tempstrings)
			progfuncs->funcs.parms->memfree(prinst.tempstrings);
		prinst.tempstrings = ntable;
	}

	i = prinst.numtempstrings;
	if (i == 0x10000000)
		return 0;

	prinst.numtempstrings++;

	n = progfuncs->funcs.parms->memalloc(sizeof(tempstr_t) - sizeof(((tempstr_t*)NULL)->value) + len);
	n->size = len;
	n->named = false;
	*str = n->value;
	prinst.tempstrings[i] = n;	//doesn't have its value yet...

	return (string_t)((unsigned int)i | STRING_TEMP);
}
void PR_FreeTemps			(progfuncs_t *progfuncs, int depth)
{
	int i;
	if (depth > prinst.numtempstrings)
	{
		Sys_Error("QC Temp stack inverted\n");
		return;
	}
	for (i = depth; i < prinst.numtempstrings; i++)
	{
		externs->memfree(prinst.tempstrings[i]);
	}

	prinst.numtempstrings = depth;
}
static void PR_FreeAllTemps			(progfuncs_t *progfuncs)
{
	unsigned int i;
	for (i = 0; i < prinst.numtempstrings; i++)
	{
		externs->memfree(prinst.tempstrings[i]);
		prinst.tempstrings[i] = NULL;
	}
	prinst.numtempstrings = 0;
	prinst.nexttempstring = 0;
}
#endif

string_t PDECL PR_AllocTempString			(pubprogfuncs_t *ppf, const char *str)
{
	char *out;
	string_t res;
	size_t len;
	if (!str)
		return 0;
	len = strlen(str)+1;
	res = PR_AllocTempStringLen(ppf, &out, len);
	if (res)
		memcpy(out, str, len);
	return res;
}
static pbool PDECL PR_DumpProfiles (pubprogfuncs_t *ppf, pbool resetprofiles)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	struct progstate_s *ps;
	unsigned int i, f, j, s;
	prclocks_t cpufrequency;
	struct
	{
		char *fname;
		int profile;
		prclocks_t profiletime;
		prclocks_t totaltime;
	} *sorted, t;
	if (!prinst.profiling)
	{
		prinst.profiling = true;
		return false;
	}

	cpufrequency = Sys_GetClockRate();

	for (i = 0; i < prinst.maxprogs; i++)
	{
		ps = &pr_progstate[i];
		if (ps->progs == NULL)	//we havn't loaded it yet, for some reason
			continue;	

		externs->Printf("%s:\n", ps->filename);
		sorted = malloc(sizeof(*sorted) * ps->progs->numfunctions);
		//pull out the functions in order to sort them
		for (s = 0, f = 0; f < ps->progs->numfunctions; f++)
		{
			if (!ps->functions[f].profile)
				continue;
			sorted[s].fname = ps->functions[f].s_name+progfuncs->funcs.stringtable;
			sorted[s].profile = ps->functions[f].profile;
			sorted[s].profiletime = ps->functions[f].profiletime - ps->functions[f].profilechildtime;
			sorted[s].totaltime = ps->functions[f].profiletime;
			if (resetprofiles)
			{
				ps->functions[f].profile = 0;
				ps->functions[f].profiletime = 0;
				ps->functions[f].profilechildtime = 0;
			}
			s++;
		}

		// good 'ol bubble sort
		for (f = 0; f < s; f++)
		{
			for (j = f; j < s; j++)
				if (sorted[f].profiletime > sorted[j].profiletime)
				{
					t = sorted[f];
					sorted[f] = sorted[j];
					sorted[j] = t;
				}
		}

		//print it out
		externs->Printf("%8s %9s %10s: %s\n", "ops", "self-time", "total-time", "function");
		for (f = 0; f < s; f++)
			externs->Printf("%8u %9f %10f: %s\n", sorted[f].profile, ull2dbl(sorted[f].profiletime) / ull2dbl(cpufrequency), ull2dbl(sorted[f].totaltime) / ull2dbl(cpufrequency), sorted[f].fname);
		free(sorted);
	}
	return true;
}

#ifdef QCGC
//FTESurf P2080: the engine's poll between frames' QC calls, so a finished collection is finished, and a due one
//started, even when no QC returns (a read pause waits on it). PR_RunGC's own rules; nothing while QC runs.
static void PDECL PR_GCPoll(pubprogfuncs_t *ppf)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	if (!prinst.pr_depth && prinst.maxtempstrings)
	{
#ifdef THREADEDGC
		pbool wasrunning = prinst.gccontext != NULL;
#endif
		PR_RunGC(progfuncs);
#ifdef THREADEDGC
		if (wasrunning && !prinst.gccontext)
			PR_RunGC(progfuncs);	//it finished one; the next may be due already (a paused server waits on that start)
#endif
	}
}
#endif
static pbool PDECL PR_IsRunning(pubprogfuncs_t *ppf)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	return prinst.pr_depth != 0;
}

// Unlike AddressableAlloc, this optional save never grows the hunk or raises an
// allocation error. The one retained span is scanned by GC and zero outside use.
static pbool PDECL PR_SaveReserved(pubprogfuncs_t *ppf)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	const size_t bytes = (OFS_PARM7+3)*sizeof(int);
	struct globalvars_s *globals;
	size_t end;
	if (prinst.pr_depth || prinst.reservedactive)
		return false;
	globals = PR_globals(ppf, PR_CURRENT);
	if (!globals)
		return false;
	if (!prinst.reservedwordsofs)
	{
		// Only already reserved capacity is eligible; failure leaves the VM intact.
		if (!prinst.addressableused || (prinst.addressableused & 3) ||
			prinst.addressableused >= prinst.addressablesize ||
			prinst.addressablesize-prinst.addressableused <= bytes+4)
			return false;
		end = prinst.addressableused+bytes+4;
#if defined(_WIN32) && !defined(WINRT)
		if (!VirtualAlloc(prinst.addressablehunk, end+1, MEM_COMMIT, PAGE_READWRITE))
			return false;
#endif
		prinst.reservedwordsofs = prinst.addressableused;
		memset(prinst.addressablehunk+prinst.reservedwordsofs, 0, bytes+4);
		prinst.addressableused = end;
		ppf->stringtablesize = end;
	}
	prinst.reservedglobalsofs = (char*)globals-ppf->stringtable;
	memcpy(prinst.addressablehunk+prinst.reservedwordsofs, globals, bytes);
	prinst.reservedargc = ppf->callargc;
	prinst.reservedactive = true;
	return true;
}

static void PDECL PR_RestoreReserved(pubprogfuncs_t *ppf)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	const size_t bytes = (OFS_PARM7+3)*sizeof(int);
	char *saved;
	if (!prinst.reservedactive)
		return;
	// The callback may have relocated the hunk. Restore before clearing roots.
	saved = prinst.addressablehunk+prinst.reservedwordsofs;
	memcpy(prinst.addressablehunk+prinst.reservedglobalsofs, saved, bytes);
	ppf->callargc = prinst.reservedargc;
	// Threaded GC scans its private snapshot: it keeps the saved roots even
	// after this clear. Subsequent snapshots see the restored global words.
	memset(saved, 0, bytes);
	prinst.reservedactive = false;
}

//FTESurf Patch 800
static pbool PDECL PR_SetProfiling (pubprogfuncs_t *ppf, pbool on)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	unsigned int i, f;
	if (prinst.pr_depth)
		return false;	//frames on the stack were entered without timestamps (or with them)
	if (on && !prinst.profiling)
		for (i = 0; i < prinst.maxprogs; i++)
			if (pr_progstate[i].progs)
				for (f = 0; f < pr_progstate[i].progs->numfunctions; f++)
				{
					pr_progstate[i].functions[f].profile = 0;
					pr_progstate[i].functions[f].profiletime = 0;
					pr_progstate[i].functions[f].profilechildtime = 0;
				}
	prinst.profiling = on;
	prinst.profile_exclnest = 0;
	prinst.profile_excldepth = 0;
	return true;
}
static void PDECL PR_EnumProfile (pubprogfuncs_t *ppf, void (*cb)(void *ctx, const char *func, const char *file, double selfus, double totalus), void *ctx, pbool reset)
{
	progfuncs_t *progfuncs = (progfuncs_t*)ppf;
	unsigned int i, f;
	double us = 1000000.0 / ull2dbl(Sys_GetClockRate());
	mfunction_t *mf;
	for (i = 0; i < prinst.maxprogs; i++)
	{
		if (!pr_progstate[i].progs)
			continue;
		for (f = 0; f < pr_progstate[i].progs->numfunctions; f++)
		{
			mf = &pr_progstate[i].functions[f];
			if (!mf->profiletime)
				continue;
			if (cb)
				cb(ctx, mf->s_name+progfuncs->funcs.stringtable, mf->s_file+progfuncs->funcs.stringtable,
					ull2dbl(mf->profiletime - mf->profilechildtime) * us, ull2dbl(mf->profiletime) * us);
			if (reset)
				mf->profile = mf->profiletime = mf->profilechildtime = 0;
		}
	}
}

static void PDECL PR_Shutdown(pubprogfuncs_t *ppf);

static pubprogfuncs_t deffuncs = {
	PROGSTRUCT_VERSION,
	PR_Shutdown,
	PR_Configure,
	PR_LoadProgs,
	PR_InitEnts,
	PR_ExecuteProgram,
	PR_globals,
	PR_entvars,
	PR_RunError,
	ED_Print,
	ED_Alloc,
	ED_AllocIndex,
	ED_Free,

	QC_EDICT_NUM,
	QC_NUM_FOR_EDICT,

	PR_VarString,

	NULL,	//progstate
	0,		//numprogs

	PR_FindFunc,
#if defined(MINIMAL) || defined(OMIT_QCC)
	NULL,
	NULL,
#else
	Comp_Begin,
	Comp_Continue,
#endif

	filefromprogs,
	NULL,//filefromnewprogs,

	ED_Print,
	PR_SaveEnts,
	PR_LoadEnts,

	PR_SaveEnt,
	PR_RestoreEnt,

	PR_FindGlobal,

	QC_GetEdictFieldValue,
	ProgsToEdict,
	EdictToProgs,

	PR_EvaluateDebugString,
	0,//trace
	PR_StackTrace,
	PR_ToggleBreakpoint,

	NULL,	//parms
#if 1//defined(MINIMAL) || defined(OMIT_QCC)
	NULL,	//decompile
#else
	QC_Decompile,
#endif
	0,	//callargc
	0,

	0,	//string table(pointer base address)
	0,		//string table size
	0,	//max size
	0,	//field adjust(aditional field offset)
	0,	//field slots allocated (for builtins to clamp field reference args).

	PR_ForkStack,
	PR_ResumeThread,
	PR_AbortStack,
	PR_GetBuiltinCallInfo,
	PR_FindBuiltins,

	QC_RegisterFieldVar,

	ED_NewString,
	QC_HunkAlloc,
	PR_memalloc,
	PR_memrealloc,
	PR_memfree,
	PR_AllocTempString,
	PR_AllocTempStringLen,
	PR_StringToProgs,
	PR_StringToNative,

	PR_QueryField,
	QC_ClearEdict,
	QC_FindPrefixedGlobals,
	PR_SetWatchPoint,

	QC_AddSharedVar,
	QC_AddSharedFieldVar,
	PR_RemoveProgsString,
	PR_GetFunctionInfo,
	PR_GenerateStatementString,
	ED_FieldInfo,
	PR_UglyValueString,
	ED_ParseEval,
	PR_SetStringField,
	PR_DumpProfiles,

	0, NULL,
};
static int PDECL qclib_null_printf(const char *s, ...)
{
	return 0;
}
static void *PDECL qclib_malloc(int size)
{
	return malloc(size);
}
static void PDECL qclib_free(void *ptr)
{
	free(ptr);
}
#ifdef FTE_TARGET_WEB
#undef printf
#define printf NULL	//should be some null wrapper instead
#endif

//progfuncs_t *progfuncs = NULL;
#undef memfree
#undef prinst
#undef extensionbuiltin
#undef field
#undef shares
#undef maxedicts
#undef sv_num_edicts

static void PDECL PR_Shutdown(pubprogfuncs_t *ppf)
{
	void (VARGS *f) (void *);
	progfuncs_t *inst = (progfuncs_t*)ppf;

	unsigned int i;
	edictrun_t *e;

	PR_FreeJit64(inst);
	f = inst->funcs.parms->memfree;

	for ( i=1 ; i<inst->inst.maxedicts; i++)
	{
		e = (edictrun_t *)(inst->funcs.edicttable[i]);
		inst->funcs.edicttable[i] = NULL;
		if (e)
		{
//			e->entnum = i;
			f(e);
		}
	}

	PRHunkFree(inst, 0);

#if defined(_WIN32) && !defined(WINRT)
	VirtualFree(inst->inst.addressablehunk, 0, MEM_RELEASE);	//doesn't this look complicated? :p
#else
#ifdef QCGC_LINUXWATCH
	if (inst->inst.hunkmaplen)
		QCWW_Unmap(inst->inst.addressablehunk, inst->inst.hunkmaplen);
	else
#endif
		free(inst->inst.addressablehunk);
#endif

	PR_FreeAllTemps(inst);

	if (inst->inst.allocedstrings)
		f(inst->inst.allocedstrings);
	inst->inst.allocedstrings = NULL;
	if (inst->inst.tempstrings)
	{
#if defined(THREADEDGC) && defined(_WIN32) && !defined(WINRT)
		if (inst->inst.tablewatch)	//FTESurf Patch 1481
			VirtualFree(inst->inst.tempstrings, 0, MEM_RELEASE);
		else
#elif defined(QCGC_LINUXWATCH)
		if (inst->inst.tablemaplen)	//FTESurf Patch 1605
			QCWW_Unmap(inst->inst.tempstrings, inst->inst.tablemaplen);
		else
#endif
			f(inst->inst.tempstrings);
	}
	inst->inst.tempstrings = NULL;

	free(inst->inst.watch_name);
	for (i = 0; i < STRINGINDEXES; i++)
		free(inst->inst.stringindex[i].seen);	//FTESurf Patch 3030

	if (inst->inst.field)
		f(inst->inst.field);
	if (inst->inst.fieldhash)
		f(inst->inst.fieldhash);	//FTESurf Patch 2720
	if (inst->inst.fieldofs)
		f(inst->inst.fieldofs);	//FTESurf Patch 2776
	if (inst->inst.shares)
		f(inst->inst.shares);	//free memory
	f(inst);
}

#ifndef WIN32
#define QCLIBINT	//don't use dllspecifications
#endif

#if defined(QCLIBDLL_EXPORTS)
	#ifdef _WIN32
		__declspec(dllexport)
	#else
		__attribute__((visibility("default")))
	#endif
#endif
pubprogfuncs_t * PDECL InitProgs(progexterns_t *ext)
{	
	progfuncs_t *funcs;

	if (!ext)
	{
		static progexterns_t defexterns;
		ext = &defexterns;
	}
	else if (ext->progsversion != PROGSTRUCT_VERSION)
		return NULL;

#undef memalloc
#undef pr_progstate
#undef pr_argc
	funcs = (ext->memalloc?ext->memalloc:qclib_malloc)(sizeof(progfuncs_t));	
	memcpy(&funcs->funcs, &deffuncs, sizeof(pubprogfuncs_t));
	memset(&funcs->inst, 0, sizeof(funcs->inst));
	funcs->funcs.SetProfiling = PR_SetProfiling;	//FTESurf Patch 800: after `user`, so set here, not in deffuncs
	funcs->funcs.ProfileExclude = PR_ProfileExclude;
	funcs->funcs.EnumProfile = PR_EnumProfile;
#ifdef THREADEDGC
	funcs->funcs.PrewarmGC = PR_PrewarmGC;	//FTESurf Patch 1451
#endif
	funcs->funcs.IsRunning = PR_IsRunning;
#ifdef QCGC
	funcs->funcs.GCPoll = PR_GCPoll;	//FTESurf P2080
#endif
	funcs->funcs.SaveReserved = PR_SaveReserved;
	funcs->funcs.RestoreReserved = PR_RestoreReserved;

	funcs->funcs.progstate = &funcs->inst.progstate;

	funcs->funcs.parms = ext;


	{
		//defs incase following structure is not passed.
		static struct edict_s *safe_edicts;
		static int safe_num_edicts;
		static double safetime=0;
		if (!ext->progsversion)	ext->progsversion = PROGSTRUCT_VERSION;
		if (!ext->Printf)		ext->Printf = qclib_null_printf;
		if (!ext->DPrintf)		ext->DPrintf = qclib_null_printf;
		if (!ext->Sys_Error)	ext->Sys_Error = (void*)exit;
		if (!ext->memalloc)		ext->memalloc = qclib_malloc;
		if (!ext->memfree)		ext->memfree = qclib_free;
		if (!ext->gametime)		ext->gametime = &safetime;
		if (!ext->edicts)		ext->edicts = &safe_edicts;
		if (!ext->num_edicts)	ext->num_edicts = &safe_num_edicts;
		if (!ext->edictsize)	ext->edictsize = sizeof(edictrun_t);
	}

	SetEndian();
	
	return &funcs->funcs;
}
















#ifdef QCC
void main (int argc, char **argv)
{
	progexterns_t ext;

	progfuncs_t *funcs;
	funcs = InitProgs(&ext);
	if (funcs->PR_StartCompile(argc, argv))
		while(funcs->PR_ContinueCompile());
}
#endif
