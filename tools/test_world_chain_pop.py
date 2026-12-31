"""Compare the real nested world batch push/pop against its full-walk reference."""
import os
from pathlib import Path
import subprocess
import tempfile


root = Path(__file__).resolve().parents[1] / 'engine'
source = (root / 'client/r_surf.c').read_text()
model = (root / 'gl/gl_model.h').read_text()
start = source.index('static int surf_chainfull;')
chains = source[start:source.index('\n}', source.index('static void Surf_PopChains(', start)) + 2]
start = model.index('static inline void Surf_ChainNote(')
note = model[start:model.index('\n}', start) + 2]
program = r'''
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define R_MAX_RECURSE 6
#define SHADER_SORT_COUNT 1
#define mod_brush 1
#define qtrue true
#define ZG_Malloc(group, n) calloc(1, n)
#define Z_Malloc(n) calloc(1, n)
#define Z_Free free
#define Sys_Error(msg) abort()
typedef bool qboolean;
typedef struct batch_s {
    struct batch_s *next;
    unsigned int meshes, firstmesh, recursefirst[R_MAX_RECURSE-2];
    struct { struct { unsigned int ebobatch, sortsequence; } bmodel; } user;
} batch_t;
typedef struct {
    int type, numsurfaces;
    struct { bool PrepareFrame; } funcs;
    batch_t *batches[SHADER_SORT_COUNT], **chainbatches;
    unsigned int *chainmark, maxchainbatches, chainmarks, numchainbatches, chaingen, numbatches;
    bool chainoverflow, chainnoted;
} model_t;
static struct { model_t *worldmodel; } cl;
static struct { int recurse; } r_refdef;
static struct { int ival; } r_chainlist, r_chainlist_verify;
static struct { unsigned int pops, listed, missed, missedbatches, overflows, renumbers, sharedseq; } surf_chainstats;
''' + note + '\n' + chains + r'''

static int test(int depth, int previous, int current, int overflow, int middle)
{
    batch_t batch = {0};
    model_t world = {.type = mod_brush, .numsurfaces = 1, .funcs = {true},
                     .chainnoted = true, .batches = {&batch}};
    cl.worldmodel = &world;
    int errors = 0;
    // First leave a non-zero firstmesh saved at every depth. Next frame the
    // batch is invisible until the deepest child (or its immediate parent).
    for (int frame = 0; frame < 2; frame++) {
        r_chainlist.ival = frame ? current : previous;
        unsigned int total = 0, first = 0, saved[R_MAX_RECURSE][2];
        for (int d = 0; d <= depth; d++) {
            r_refdef.recurse = d;
            saved[d][0] = total; saved[d][1] = first;
            first = total;
            Surf_PushChains(world.batches);
            if (!frame || d == depth || (middle && d == depth-1)) {
                if (world.chainbatches) Surf_ChainNote(&world, &batch);
                batch.meshes++;
                total++;
            }
        }
        if (frame && overflow) world.chainoverflow = true; // switches to whole walks at pop
        for (int d = depth; d >= 0; d--) {
            r_refdef.recurse = d;
            Surf_PopChains(world.batches);
            if (batch.meshes != saved[d][0] || batch.firstmesh != saved[d][1]) {
                if (!errors) fprintf(stderr, "depth=%d prev=%d current=%d overflow=%d middle=%d frame=%d pop=%d: %u..%u not %u..%u\n",
                    depth, previous, current, overflow, middle, frame, d, batch.firstmesh, batch.meshes, saved[d][1], saved[d][0]);
                errors++;
            }
        }
    }
    free(world.chainmark);
    free(world.chainbatches);
    return !!errors;
}
int main(void)
{
    int failed = 0, cases = 0;
    for (int depth = 2; depth < R_MAX_RECURSE; depth++)
        for (int mode = 0; mode < 16; mode++) {
            failed += test(depth, mode & 1, !!(mode & 2), !!(mode & 4), !!(mode & 8));
            cases++;
        }
    printf("nested batch push/pop: %d/%d cases failed\n", failed, cases);
    return failed != 0;
}
'''
with tempfile.TemporaryDirectory(prefix='world-chain-pop-') as temp:
    exe = Path(temp) / 'test'
    subprocess.run([os.environ.get('CC', 'cc'), '-x', 'c', '-std=c99', '-O2', '-Wall', '-Werror',
                    '-o', str(exe), '-'], input=program, text=True, check=True)
    subprocess.run([str(exe)], check=True)
