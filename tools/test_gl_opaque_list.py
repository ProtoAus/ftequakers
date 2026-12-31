"""Compile GL's actual sparse collector. Check ordinals, nested ranges and full-walk fallbacks."""
import os
from pathlib import Path
import subprocess
import tempfile


source = (Path(__file__).resolve().parents[1] / 'engine/gl/gl_backend.c').read_text()
start = source.index('static qboolean GLBE_SubmitOpaque(')
collector = source[start:source.index('\n}', start) + 2]
tables = source[source.index('static struct { batch_t **slot;'):source.index('static void GLBE_OpaqueStats_f')]
program = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define countof(x) (sizeof(x)/sizeof((x)[0]))
#define R_MAX_RECURSE 6
#define BZ_Realloc realloc
#define MDLF_SOURCEBSP 1
#define BEM_STANDARD 0
#define SHADER_SORT_OPAQUE 1
#define SHADER_SORT_COUNT 4
#define SHADER_SKY 1
#define SHADER_HASPORTAL 2
#define SHADER_HASREFRACT 4
#define SHADER_HASREFLECT 8
#define SHADER_HASRIPPLEMAP 16
typedef bool qboolean;
typedef struct { int ival; } cvar_t;
cvar_t r_chainlist = {1}, r_gl_opaquelist = {2};
static struct { int mode; } shaderstate;
static struct { int recurse; } r_refdef;
static int r_worldentity;
typedef struct shader_s { unsigned flags; struct shader_s *remapto; } shader_t;
typedef struct batch_s {
    unsigned int meshes, firstmesh;
    struct { struct { unsigned ebobatch; } bmodel; } user;
    struct batch_s *next;
    bool buildmeshes;
    int *ent;
    shader_t *shader;
} batch_t;
typedef struct {
    batch_t *batches[SHADER_SORT_COUNT], **chainbatches;
    unsigned int engineflags, numchainbatches, maxchainbatches, numbatches;
    bool chainnoted, chainoverflow;
} model_t;
static struct { model_t *worldmodel; } cl;
static int calls;
static void GLBE_SubmitMeshesOrdered(batch_t *b, batch_t *end, batch_t **ordered)
{
    assert(!end);
    for (batch_t *p = cl.worldmodel->batches[SHADER_SORT_OPAQUE]; p; p = p->next) {
        if (p->firstmesh == p->meshes) continue;
        assert(b == p);
        b = *ordered++;
    }
    assert(!b);
    calls++;
}
''' + tables + collector + r'''
int main(void)
{
    shader_t shader = {0}, portal = {.flags=SHADER_HASPORTAL};
    enum { slots = 4836, count = slots + 2 };
    static batch_t b[count];
    batch_t *chain[count] = {b+slots+1, b, b+280, b+1, b+100};
    model_t world = {.batches={b,b+1,NULL,b+slots+1}, .engineflags=MDLF_SOURCEBSP,
        .chainnoted=true, .chainbatches=chain, .numchainbatches=5, .maxchainbatches=count, .numbatches=count};
    cl.worldmodel = &world;
    for (int i=0; i<count; i++) {
        b[i].user.bmodel.ebobatch=i;
        b[i].ent=&r_worldentity; b[i].shader=&shader;
        if (i>0 && i<slots) b[i].next=b+i+1;
    }
    for (int i=0; i<5; i++) chain[i]->meshes=1;
    assert(GLBE_SubmitOpaque(world.batches)); // shuffled, other sorts excluded
    r_refdef.recurse=1;
    b[1].firstmesh=1;
    assert(GLBE_SubmitOpaque(world.batches)); // parent-only surface
    b[280].firstmesh=b[100].firstmesh=1;
    assert(GLBE_SubmitOpaque(world.batches)); // empty view
    r_refdef.recurse=0;
    b[1].firstmesh=b[280].firstmesh=b[100].firstmesh=0;
    assert(be_opaque[0].slot!=be_opaque[1].slot);
    assert(be_opstats.used==5 && be_opstats.checked==3 && calls==3);
    b[12].meshes=1;
    assert(!GLBE_SubmitOpaque(world.batches) && be_opstats.mismatch==1);
    b[12].meshes=0;
    r_gl_opaquelist.ival=1;
    assert(GLBE_SubmitOpaque(world.batches));
    shader.remapto=&portal;
    assert(!GLBE_SubmitOpaque(world.batches));
    shader.remapto=NULL;
    b[1].buildmeshes=true;
    assert(!GLBE_SubmitOpaque(world.batches));
    b[1].buildmeshes=false;
    world.chainoverflow=true;
    assert(!GLBE_SubmitOpaque(world.batches));
    world.chainoverflow=false;
    world.numchainbatches=slots/2+1;
    assert(!GLBE_SubmitOpaque(world.batches));
    world.numchainbatches=5;
    // Even sparse lists get the ordinary submission on small maps. Check both sides.
    world.batches[3]=b+900; chain[0]=b+900;
    assert(!GLBE_SubmitOpaque(world.batches));
    world.batches[3]=b+2048; chain[0]=b+2048;
    assert(!GLBE_SubmitOpaque(world.batches));
    world.batches[3]=b+2049; chain[0]=b+2049; b[2048].next=NULL;
    assert(GLBE_SubmitOpaque(world.batches));
    r_chainlist.ival=0;
    assert(!GLBE_SubmitOpaque(world.batches));
    assert(calls==5);
    free(be_opaque[0].slot); free(be_opaque[1].slot);
    puts("GL opaque order, nested ranges, mismatches and full-walk fallbacks passed");
}
'''
with tempfile.TemporaryDirectory(prefix='gl-opaque-') as temp:
    exe = Path(temp) / 'test'
    subprocess.run([os.environ.get('CC','cc'), '-x', 'c', '-std=c99', '-O2', '-Wall', '-Werror',
                    '-o', str(exe), '-'], input=program, text=True, check=True)
    subprocess.run([str(exe)], check=True)
