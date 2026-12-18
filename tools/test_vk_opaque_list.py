"""Check the Vulkan opaque walk against the original list, including nested views."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

vk = Path(__file__).resolve().parents[1] / 'engine/vk'
program = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define countof(x) (sizeof(x)/sizeof((x)[0]))
#define R_MAX_RECURSE 6
#define MDLF_SOURCEBSP 1
#define SHADER_SORT_OPAQUE 1
#define SHADER_SORT_COUNT 4
#define SHADER_SKY 1
#define SHADER_HASPORTAL 2
#define SHADER_HASREFRACT 4
#define SHADER_HASREFLECT 8
#define SHADER_HASRIPPLEMAP 16
static unsigned int mismatches;
#define Con_Printf(s, ...) do { if (strstr(s, "mismatch")) ++mismatches; } while (0)
typedef struct { int ival; } cvar_t;
cvar_t r_chainlist = {1}, vk_opaquelist = {2};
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
#include "vk_opaque_list.h"

static batch_t **check(model_t *world, bool enabled)
{
    unsigned int n = ~0u, i = 0;
    batch_t **v = VKBE_OpaqueList(world->batches, &n);
    if (!enabled) { assert(!v); return NULL; }
    assert(v && n <= VK_OPAQUE_SLOTS && !v[n]);
    for (batch_t *b=world->batches[SHADER_SORT_OPAQUE]; b; b=b->next)
        if (b->meshes!=b->firstmesh) { assert(i<n && v[i]==b); i++; }
    assert(i==n);
    return v;
}
int main(void)
{
    shader_t shader = {0}, portal = {.flags=SHADER_HASPORTAL};
    enum { slots=VK_OPAQUE_SLOTS, count=slots+2 };
    static batch_t b[count];
    batch_t *chain[count]={b+slots+1,b,b+280,b+1,b+100};
    model_t m={.batches={b,b+1,NULL,b+slots+1}, .engineflags=MDLF_SOURCEBSP,
        .chainnoted=true, .chainbatches=chain, .numchainbatches=5, .maxchainbatches=count, .numbatches=count};
    cl.worldmodel=&m;
    for (unsigned int i=0; i<count; i++) {
        b[i].user.bmodel.ebobatch=i;
        b[i].ent=&r_worldentity; b[i].shader=&shader;
        if (i>0 && i<slots) b[i].next=b+i+1;
    }
    for (int i=0; i<5; i++) chain[i]->meshes=1;
    batch_t **parent=check(&m,true);
    r_refdef.recurse=1;
    b[1].firstmesh=1;
    assert(check(&m,true)!=parent);
    b[280].firstmesh=b[100].firstmesh=1;
    check(&m,true);
    assert(parent[0]==b+1 && parent[1]==b+100 && parent[2]==b+280 && !parent[3]);
    r_refdef.recurse=0;
    b[1].firstmesh=b[280].firstmesh=b[100].firstmesh=0;
    b[12].meshes=1; check(&m,false); b[12].meshes=0;
    assert(mismatches==1);
    vk_opaquelist.ival=0; check(&m,false);
    vk_opaquelist.ival=1; check(&m,true);
    shader.remapto=&portal; check(&m,false); shader.remapto=NULL;
    b[1].buildmeshes=true; check(&m,false); b[1].buildmeshes=false;
    b[1].ent=NULL; check(&m,false); b[1].ent=&r_worldentity;
    m.chainoverflow=true; check(&m,false); m.chainoverflow=false;
    m.chainnoted=false; check(&m,false); m.chainnoted=true;
    chain[3]=chain[2]; check(&m,false); chain[3]=b+1;
    m.numchainbatches=slots/2+1; check(&m,false); m.numchainbatches=5;
    b[1].user.bmodel.ebobatch=count; check(&m,false); b[1].user.bmodel.ebobatch=1;
    m.batches[3]=NULL; check(&m,false); // over capacity
    m.batches[3]=chain[0]=b+2048; check(&m,false);
    m.batches[3]=chain[0]=b+2049; b[2048].next=NULL; check(&m,true);
    r_chainlist.ival=0; check(&m,false);
    puts("PASS: sparse Vulkan order, nested ranges, capacity, checker and full-walk fallbacks");
}
'''
with tempfile.TemporaryDirectory(prefix='vk-opaque-') as temp:
    exe = Path(temp) / 'test'
    subprocess.run([*shlex.split(os.environ.get('CC','cc')), '-x', 'c', '-std=c99', '-O2', '-Wall', '-Werror',
                    '-I', str(vk), '-o', str(exe), '-'], input=program, text=True, check=True)
    subprocess.run([str(exe)], check=True)
