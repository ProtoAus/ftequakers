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
#define SHADER_HASCURRENTRENDER 32
#define SHADER_CULL_FRONT 64
#define SHADER_CULL_BACK 128
#define SHADER_POLYGONOFFSET 256
#define SBITS_BLEND_BITS 0xff
#define SBITS_MISC_NODEPTHTEST 0x100
#define SBITS_MISC_DEPTHWRITE 0x200
#define SBITS_DEPTHFUNC_BITS 0xc00
#define SBITS_DEPTHFUNC_EQUAL 0x400
#define BEF_FORCETRANSPARENT 1
#define BEF_FORCEADDITIVE 2
#define BEF_FORCENODEPTH 4
#define BEF_FORCETWOSIDED 8
static unsigned int mismatches;
#define Con_Printf(s, ...) do { if (strstr(s, "mismatch")) ++mismatches; } while (0)
#define Con_DPrintf(...) (void)0
typedef int qboolean;
typedef struct { int ival; } cvar_t;
cvar_t r_chainlist = {1}, vk_opaquelist = {2}, vk_opaque_sort = {0};
int r_map_serial = 1;
unsigned int r_shadergeneration, r_batchgeneration;
typedef struct { int unused; } program_t;
typedef struct { void *bump, *fullbright, *upperoverlay, *loweroverlay, *reflectcube, *reflectmask; } texnums_t;
static struct { int recurse; } r_refdef;
static int r_worldentity;
typedef struct shader_s {
    unsigned flags; struct shader_s *remapto; program_t *prog; int numpasses; struct { unsigned shaderbits; program_t *prog; } passes[1];
    bool materialnofog, wireframe; texnums_t *defaulttextures;
} shader_t;
typedef struct batch_s {
    unsigned int meshes, firstmesh, flags;
    texnums_t *skin;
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
// Patch 2951: groups stand in the order the map first uses them, what blends or shows the scene last, the rest as it came.
static void sorted(void)
{
    enum { slots=40, count=slots+2 };
    static program_t prog[3];
    static texnums_t bumped = {.bump=prog};
    shader_t wall[2] = {{.prog=prog, .numpasses=1, .passes={{SBITS_MISC_DEPTHWRITE}}}, {.prog=prog, .numpasses=1, .passes={{SBITS_MISC_DEPTHWRITE}}}};
    shader_t lit = {.prog=prog, .numpasses=1, .passes={{SBITS_MISC_DEPTHWRITE}}, .defaulttextures=&bumped};
    shader_t pass = {.numpasses=1, .passes={{SBITS_MISC_DEPTHWRITE, prog+1}}};
    shader_t water = {.prog=prog, .numpasses=1, .flags=SHADER_HASREFRACT, .passes={{SBITS_MISC_DEPTHWRITE}}};
    shader_t glass = {.prog=prog, .numpasses=1, .passes={{SBITS_MISC_DEPTHWRITE|1}}};
    shader_t portal = {.flags=SHADER_HASPORTAL};
    shader_t *of[8] = {wall, &water, &lit, wall+1, &pass, &glass, &lit, wall};
    // by place: walls of either material, then the bumped, then the pass's program, then water and glass as they came
    static const int rank[8] = {0,3,1,0,2,3,1,0};
    static batch_t b[count];
    batch_t *chain[count];
    model_t m={.batches={b,b+1,NULL,b+slots+1}, .engineflags=MDLF_SOURCEBSP,
        .chainnoted=true, .chainbatches=chain, .numchainbatches=slots, .maxchainbatches=count, .numbatches=count};
    unsigned int n;
    batch_t **v;
    cl.worldmodel=&m;
    r_chainlist.ival = vk_opaquelist.ival = 1;
    r_refdef.recurse = 0;
    for (unsigned int i=0; i<count; i++) {
        b[i].user.bmodel.ebobatch=i;
        b[i].ent=&r_worldentity; b[i].shader=of[i%8];
        if (i>0 && i<slots) b[i].next=b+i+1;
        if (i>0 && i<=slots) { b[i].meshes=1; chain[slots-i]=b+i; }
    }
    b[slots].next=NULL;
    assert(!VKBE_OpaqueList(m.batches,&n));    // small and dense: the full walk
    vk_opaque_sort.ival=1;
    v=VKBE_OpaqueList(m.batches,&n);
    assert(v && n==slots && !v[n]);
    // batch 1 is the first in the list: its water waits for the solids, the first solid group is then batch 2's
    static const int order[4] = {1,0,2,3};
    for (unsigned int i=1; i<n; i++) {
        int x=order[rank[(v[i-1]-b)%8]], y=order[rank[(v[i]-b)%8]];
        assert(x<y || (x==y && v[i-1]<v[i]));
    }
    assert(rank[(v[0]-b)%8]==1 && rank[(v[n-1]-b)%8]==3);
    // another view of some of them keeps their order
    static batch_t *all[slots+1];
    memcpy(all,v,sizeof(all));
    r_refdef.recurse=1;
    for (unsigned int i=1; i<=slots; i++) b[i].firstmesh = i%3 ? 1 : 0;
    v=VKBE_OpaqueList(m.batches,&n);
    assert(v && v!=all && n==slots/3);
    for (unsigned int i=0, k=0; i<slots; i++)
        if (all[i]->meshes!=all[i]->firstmesh) assert(v[k++]==all[i]);
    for (unsigned int i=1; i<=slots; i++) b[i].firstmesh=0;
    r_refdef.recurse=0;
    // a reloaded shader is looked at again; the same shaders are not
    water.flags=0;
    v=VKBE_OpaqueList(m.batches,&n);
    assert(rank[(v[0]-b)%8]==1);
    r_shadergeneration++;
    v=VKBE_OpaqueList(m.batches,&n);
    assert(v[0]==b+1);
    lit.remapto=&portal; assert(!VKBE_OpaqueList(m.batches,&n)); lit.remapto=NULL;
    // numbered otherwise than the list: the file's order, which is too dense here
    b[2].user.bmodel.ebobatch=3; b[3].user.bmodel.ebobatch=2; r_batchgeneration++;
    assert(!VKBE_OpaqueList(m.batches,&n));
    vk_opaque_sort.ival=0;
    vk_opaquelist.ival=2;
}
int main(void)
{
    sorted();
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
    puts("PASS: sparse Vulkan order, grouped order, nested ranges, capacity, checker and full-walk fallbacks");
}
'''
with tempfile.TemporaryDirectory(prefix='vk-opaque-') as temp:
    exe = Path(temp) / 'test'
    subprocess.run([*shlex.split(os.environ.get('CC','cc')), '-x', 'c', '-std=c99', '-O2', '-Wall', '-Werror',
                    '-I', str(vk), '-o', str(exe), '-'], input=program, text=True, check=True)
    subprocess.run([str(exe)], check=True)
