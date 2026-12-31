//World of Surf: a Source map's own particle systems (the .pcf files in its pak), as effects of this engine.
//mapfx.c knows no engine: files come and notes go through mapfxhost_t. mapfx_plug.c is the plugin's side of it.
#ifndef MAPFX_H
#define MAPFX_H
#include <stddef.h>

typedef struct mapfxfile_s
{
	void *file;					//the host's
	size_t size;				//of the whole file
	const unsigned char *data;	//what Fill has read so far
} mapfxfile_t;

typedef struct mapfxhost_s
{
	void *ctx;
	//path has '/' only, no "..", no drive and no control characters. pak: look nowhere but in the map's own pak.
	int (*Open)(void *ctx, const char *path, int pak, mapfxfile_t *f);
	//f->data then holds at least the first min(bytes, f->size) bytes. 0: read error.
	int (*Fill)(void *ctx, mapfxfile_t *f, size_t bytes);
	void (*Close)(void *ctx, mapfxfile_t *f);
	void (*Note)(void *ctx, const char *text);	//may be NULL
} mapfxhost_t;

typedef struct mapfxresult_s
{
	char *looks;				//"r_part <block>" blocks, nothing else; NULL without any
	size_t lookslen;
	char *rows;					//one line per row, see mapfx.c
	size_t rowslen;
	const char **row;			//into rows, each zero-terminated
	unsigned int numrows;
	unsigned int files, badfiles;
	unsigned int systems, skipped;
} mapfxresult_t;

//REFERENCE: names and rows exactly as tools/pcf.py writes them. For comparing only: a system's name can then break its line.
#define MAPFX_REFERENCE 1

//names: the pak's file names. Returns 0 when it has no .pcf or memory ran out; r is then empty.
int MapFX_Convert(const mapfxhost_t *host, const char *map, const char *const *names, size_t numnames, int flags, mapfxresult_t *r);
void MapFX_Free(mapfxresult_t *r);
#endif
