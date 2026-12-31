/*
Damaged and hostile particle files against ../mapfx.c. The converter is included, so that values, indices and names can
be changed where they stand; a flipped byte alone mostly ends at the first check.
  clang -g -O1 -fsanitize=address,undefined,float-cast-overflow,float-divide-by-zero -fno-sanitize-recover=all \
    -o mapfx_fuzz mapfx_fuzz.c -lm
  ./mapfx_fuzz <first> <count> <seed .pcf files...>
Each number is one input, always the same for the same files. Prints counts and the slowest.
*/
#include <stdlib.h>
static long memoryleft = -1;	//allocations until one fails; -1 never
static void *Malloc(size_t n) {return memoryleft >= 0 && !memoryleft-- ? NULL : malloc(n);}
static void *Calloc(size_t n, size_t m) {return memoryleft >= 0 && !memoryleft-- ? NULL : calloc(n, m);}
static void *Realloc(void *p, size_t n) {return memoryleft >= 0 && !memoryleft-- ? NULL : realloc(p, n);}
#define malloc Malloc
#define calloc Calloc
#define realloc Realloc
#include "../mapfx.c"
#include <time.h>

typedef struct {unsigned char *d; size_t size;} blob_t;
static uint64_t seed;
static uint32_t Rnd(uint32_t below)
{
	seed ^= seed << 13;
	seed ^= seed >> 7;
	seed ^= seed << 17;
	return below ? (uint32_t)((seed >> 11) % below) : 0;
}
static blob_t Copy(blob_t b)
{
	blob_t n = {malloc(b.size ? b.size : 1), b.size};	//exact size: a read past the end is seen
	memcpy(n.d, b.d, b.size);
	return n;
}
static blob_t Text(const char *s)
{
	blob_t b = {(unsigned char*)s, strlen(s)};
	return Copy(b);
}
static uint32_t Odd(void)
{	//a value that numbers and counts trip over
	static const uint32_t v[] = {0, 1, 0xffffffff, 0xfffffffe, 0x7fffffff, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0x00000001,
		0x7f7fffff, 0x3f800000, 0xbf800000, 0x501502f9, 0x4f000000, 256, 257, 65535, 0x00010000, 0x100000, 0x42c80000, 0x447a0000, 0x7f000000};
	return Rnd(3) ? v[Rnd(sizeof(v)/sizeof(v[0]))] : Rnd(2) ? Rnd(300) : (uint32_t)(Rnd(0xffff)<<16 | Rnd(0xffff));
}
static void Put32(unsigned char *p, uint32_t v) {p[0] = v, p[1] = v>>8, p[2] = v>>16, p[3] = v>>24;}

static void Raw(blob_t *b, int changes)
{
	while (changes-- && b->size > 8)
	{
		size_t p = Rnd((uint32_t)b->size);
		switch (Rnd(6))
		{
		case 0: b->d[p] ^= 1<<Rnd(8); break;
		case 1: b->d[p] = Rnd(256); break;
		case 2: if (p+4 <= b->size) Put32(b->d+p, Odd()); break;
		case 3: b->size = p; break;
		case 4:	//a part once more
		{
			size_t n = Rnd(200)+1;
			unsigned char *d;
			if (p+n > b->size)
				break;
			d = malloc(b->size+n);
			memcpy(d, b->d, p+n);
			memcpy(d+p+n, b->d+p, b->size-p);
			free(b->d);
			b->d = d;
			b->size += n;
			break;
		}
		case 5:	//a part gone
		{
			size_t n = Rnd(200)+1;
			if (p+n > b->size)
				break;
			memmove(b->d+p, b->d+p+n, b->size-p-n);
			b->size -= n;
			break;
		}
		}
	}
	{	//give the end back
		blob_t n = Copy(*b);
		free(b->d);
		*b = n;
	}
}
//Values, where the converter would read them.
static void Values(blob_t *b, int changes)
{
	static const char *const bad[] = {"\"", "\n", ";", "\r", "$", "{", "}", "..", "//", " ", "\\", "\t", ":", "#", "\x7f", "\x80"};
	fx_t c = {0};
	pcf_t f = {0};
	unsigned char *copy = malloc(b->size+1);
	mapfxhost_t none = {0};
	c.host = &none;
	memcpy(copy, b->d, b->size);
	copy[b->size] = 0;
	f.d = copy;
	f.size = b->size;
	if (!ParsePcf(&c, &f) && f.numattrs)
		while (changes--)
		{
			const attr_t *a = &f.attrs[Rnd(f.numattrs)];
			uint32_t t = a->type > T_LIST ? a->type-T_LIST : a->type, p = a->data, i;
			if (Rnd(8) == 0)
			{	//a type: the layout then is another one
				unsigned char *at = b->d + a->data - (a->type > T_LIST ? 5 : 1);
				if (a->type != T_STRING || f.version < 4)
					*at = Rnd(30);
				continue;
			}
			if (Rnd(8) == 0 && f.numstrings)
			{	//a key or a name: other characters
				unsigned char *s = b->d + (Rnd(3) ? f.strings[Rnd(f.numstrings)] : (uint32_t)((const unsigned char*)f.elems[Rnd(f.numelems)].name - f.d));
				const char *w = bad[Rnd(sizeof(bad)/sizeof(bad[0]))];
				size_t n = strlen((char*)s);
				if (n > strlen(w))
					memcpy(s + Rnd((uint32_t)(n - strlen(w))), w, strlen(w));
				continue;
			}
			if (t == T_INT || t == T_FLOAT || t == T_TIME || t >= T_COLOR)
				i = t >= T_VECTOR2 ? Rnd(2)*4 : 0;
			else if (t == T_ELEMENT && a->count)
				i = Rnd(a->count)*4;
			else if (t == T_BOOL)
			{
				if (a->count)
					b->d[p] = Rnd(256);
				continue;
			}
			else
				continue;
			if (p+i+4 <= b->size && a->count)
				Put32(b->d+p+i, t == T_ELEMENT && Rnd(4) ? Rnd(f.numelems) : Odd());
		}
	FreePcf(&f);
	free(c.pcfs);
}

//---- what the converter asks for
typedef struct {const blob_t *pcf; int numpcf; blob_t vmt, include, vtf, manifest; int open;} world_t;
static int Open(void *ctx, const char *path, int pak, mapfxfile_t *f)
{
	world_t *w = ctx;
	const blob_t *b = NULL;
	const char *s;
	for (s = path; *s; s++)
		if ((unsigned char)*s < 32 || *s == ':' || *s == '\\' || (*s == '.' && s[1] == '.'))
		{
			fprintf(stderr, "asked for \"%s\"\n", path);
			abort();
		}
	if (pak && EndsWith(path, ".pcf"))
		b = &w->pcf[path[10]-'0'];
	else if (pak)
		b = &w->manifest;
	else if (EndsWith(path, ".vmt"))
		b = path[10] == 'x' ? &w->include : path[10] == 'y' ? NULL : &w->vmt;
	else
		b = &w->vtf;
	if (!b)
		return 0;
	f->size = b->size;
	f->data = b->d;
	w->open++;
	return 1;
}
static int FillFn(void *ctx, mapfxfile_t *f, size_t bytes) {return Rnd(200) != 0;}
static void Close(void *ctx, mapfxfile_t *f) {((world_t*)ctx)->open--;}
static void NoteFn(void *ctx, const char *text) {if (strlen(text) > 511) abort();}

static void Wrong(const char *what, const char *line)
{
	fprintf(stderr, "%s: %.300s\n", what, line);
	abort();
}
static void Check(const mapfxresult_t *r)
{	//nothing but blocks, and rows of the right length
	const char *s = r->looks, *e;
	unsigned int i;
	int open = 0;
	for (; s && *s; s = e+1)
	{
		char line[1024];
		size_t n = 0, k;
		if (!(e = strchr(s, '\n')) || (n = e-s) >= 1000)
			Wrong("a line without an end", s);
		memcpy(line, s, n);
		line[n] = 0;
		for (k = 0; k < n; k++)
			if (((unsigned char)line[k] < 32 && line[k] != '\t') || (unsigned char)line[k] > 126 || strchr(";$#\\%", line[k]))
				Wrong("a character", line);
		if (!n)
			continue;
		if (!open && !strncmp(line, "r_part ", 7) && !strchr(line+7, ' ') && !strchr(line, '"') && !strchr(line, '.') && n < 7+128)
			open = 1;
		else if (open == 1 && !strcmp(line, "{"))
			open = 2;
		else if (open == 2 && !strcmp(line, "}"))
			open = 0;
		else if (open != 2 || line[0] != '\t' || strpbrk(line, "{}") || (!strchr(line, '"') && (strstr(line, "inf") || strstr(line, "nan"))))
			Wrong("a line", line);
	}
	if (open || (r->looks && strlen(r->looks) != r->lookslen))
		Wrong("a block", "not closed");
	for (i = 0; i < r->numrows; i++)
	{
		int words = 0;
		const char *w = r->row[i];
		while (*w)
		{
			if (*w == '"')
			{
				if (!(w = strchr(w+1, '"')))
					Wrong("a quote", r->row[i]);
				w++;
			}
			else
				for (; *w && *w != ' '; w++)
					if (!strchr("0123456789.-+eabcdefghijklmnopqrstuvwxyz", *w))
						Wrong("a row", r->row[i]);
			words++;
			if (*w == ' ')
				w++;
			else if (*w)
				Wrong("a row", r->row[i]);
		}
		w = r->row[i];
		if (!(!i ? !strncmp(w, "particles ", 10) && words == 3 : !strncmp(w, "psys ", 5) ? words == 26 || words == 27 :
			!strncmp(w, "burst ", 6) ? words == 29 || words == 30 : !strncmp(w, "rope ", 5) ? words == 25 :
			!strncmp(w, "orbit ", 6) ? words == 40 : !strncmp(w, "trail ", 6) && words == 16))
			Wrong("a row's length", w);
	}
}

int main(int argc, char **argv)
{
	static const char *const vmts[] = {
		"\"SpriteCard\"\n{\n\t\"$basetexture\" \"particle\\fire.vtf\"\n\t\"$additive\" 1 // yes\n\t\"$sequence_blend_mode\" 0\n}\n",
		"patch\n{\n\tinclude materials/x/other.vmt\n\tinsert\n\t{\n\t\t$additive 1\n\t}\n}\n",
		"Sprite { $spriterendermode 5 $basetexture sprites/glow Proxies { a { b c } } }", "patch { include \"materials/particle/a.vmt\" replace { $basetexture q } }",
		"\xef\xbb\xbfx { \"$additive\" \" 1 \" $basetexture \" x/y \" }", "patch { include y insert { $additive 0x1 } }", "x { $additive 1.5e0 [$X360] }",
		"x { $aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa 1 $spriterendermode 3 }",
		"patch { include x\\z insert { $basetexture particle/new $additive 1 } replace { $additive 0 $spriterendermode 9 } }"};
	static const char *const lists[] = {"particles_manifest\n{\n\t\"file\" \"!particles/0.pcf\"\n\tfile particles/1.pcf\n}\n", "", "x { file particles\\1.pcf file \"particles/9.pcf"};
	static const char *const names[] = {"maps/fuzz_particles.txt", "particles/0.pcf", "particles/1.pcf", "materials/x.vmt"};
	long first = argc > 1 ? atol(argv[1]) : 0, count = argc > 2 ? atol(argv[2]) : 0, i, converted = 0, parsed = 0, systems = 0;
	int numseeds = argc-3, k;
	blob_t *seeds;
	double slowest = 0;
	long slow = 0;
	uint32_t sum = 2166136261u;	//of all output, to hold two compilers or systems together
	size_t n;
	if (numseeds < 1)
		return 2;
	seeds = calloc(numseeds, sizeof(*seeds));
	for (k = 0; k < numseeds; k++)
	{
		FILE *h = fopen(argv[3+k], "rb");
		if (!h)
			return 2;
		fseek(h, 0, SEEK_END);
		seeds[k].size = ftell(h);
		rewind(h);
		seeds[k].d = malloc(seeds[k].size+1);
		if (fread(seeds[k].d, 1, seeds[k].size, h) != seeds[k].size)
			return 2;
		fclose(h);
	}
	for (i = first; i < first+count; i++)
	{
		blob_t pcf[2];
		world_t w = {pcf, 2};
		mapfxhost_t host = {&w, Open, FillFn, Close, NoteFn};
		mapfxresult_t r;
		unsigned char vtf[600];
		struct timespec a, b;
		double t;
		seed = (uint64_t)(i+1)*0x9e3779b97f4a7c15ull;
		for (k = 0; k < 16; k++)
			Rnd(0), Rnd(1);
		for (k = 0; k < 2; k++)
		{
			pcf[k] = Copy(seeds[Rnd(numseeds)]);
			if (Rnd(5))
				Values(&pcf[k], 1+Rnd(Rnd(4) ? 12 : 400));
			else
				Raw(&pcf[k], 1+Rnd(6));
			if (!Rnd(10))
				Raw(&pcf[k], 1);
		}
		w.vmt = Text(vmts[Rnd(sizeof(vmts)/sizeof(vmts[0]))]);
		w.include = Text(vmts[Rnd(sizeof(vmts)/sizeof(vmts[0]))]);
		if (!Rnd(3))
			Raw(&w.vmt, 1+Rnd(4));
		if (!Rnd(3))
			Raw(&w.include, 1+Rnd(4));
		w.manifest = Text(lists[Rnd(3)]);
		if (!Rnd(3))
			Raw(&w.manifest, 1+Rnd(3));
		{	//an image with a sheet of four frames
			unsigned char *p = vtf;
			float v[5] = {0.25f, 0, 0, 0.5f, 1};
			memset(vtf, 0, sizeof(vtf));
			memcpy(p, "VTF", 4), Put32(p+4, 7), Put32(p+8, 4), Put32(p+12, 96), Put32(p+68, 2);
			p[80] = 0x10, Put32(p+84, 96), p[88] = 0x30, Put32(p+92, 96+4+8+16+4*20);
			Put32(p+96, 8+16+4*20), Put32(p+100, 0), Put32(p+104, 1), Put32(p+108, 0), Put32(p+112, Rnd(2)), Put32(p+116, 4), Put32(p+120, 0x3f800000);
			for (k = 0; k < 4; k++)
				memcpy(p+124+k*20, v, 20);
			w.vtf.d = vtf, w.vtf.size = sizeof(vtf);
			w.vtf = Copy(w.vtf);
			if (!Rnd(2))
				Raw(&w.vtf, 1+Rnd(3));
			else if (!Rnd(2))
				Put32(w.vtf.d + 4*Rnd(60), Odd());
		}
		memoryleft = Rnd(12) ? -1 : (long)Rnd(Rnd(2) ? 8 : 200);
		clock_gettime(CLOCK_MONOTONIC, &a);
		k = MapFX_Convert(&host, Rnd(20) ? "fuzz" : "fu zz;\"\n", names, 4, 0, &r);
		clock_gettime(CLOCK_MONOTONIC, &b);
		memoryleft = -1;
		t = (b.tv_sec-a.tv_sec)*1e3 + (b.tv_nsec-a.tv_nsec)/1e6;
		if (t > slowest)
			slowest = t, slow = i;
		if (w.open)
			Wrong("a file", "left open");
		Check(&r);
		for (n = 0; n < r.lookslen; n++)
			sum = (sum ^ (unsigned char)r.looks[n]) * 16777619u;
		for (n = 0; n < r.rowslen; n++)
			sum = (sum ^ (unsigned char)r.rows[n]) * 16777619u;
		converted += k;
		parsed += r.files - r.badfiles;
		systems += r.systems;
		MapFX_Free(&r);
		free(pcf[0].d), free(pcf[1].d), free(w.vmt.d), free(w.include.d), free(w.vtf.d), free(w.manifest.d);
	}
	printf("%ld inputs from %ld: %ld converted, %ld files read, %ld systems, slowest %.1f ms (input %ld), sum %08x\n", count, first, converted, parsed, systems, slowest, slow, (unsigned)sum);
	for (k = 0; k < numseeds; k++)
		free(seeds[k].d);
	free(seeds);
	return 0;
}
