#!/usr/bin/env python3
"""P2643: run the real collision builder and cleanup against dense and sparse aliases.

Use its server result as the reference. A position-only weld, reversed winding,
shared edges across materials or a missed cache cleanup must fail this test.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

world = (Path(__file__).resolve().parents[1] / 'engine/server/world.c').read_text()
source = world[world.index('static int CollisionMesh_PackSurface('):
               world.index('//nettest Patch 67: build the ODE')]
fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#define HAVE_CLIENT 1
#define CSQC_DAT 1
#define MDLF_SOURCEPITCH 8
#define min(a,b) ((a)<(b)?(a):(b))
#define max(a,b) ((a)>(b)?(a):(b))
#define VectorScale(a,s,b) do { for (int j=0;j<3;j++) (b)[j]=(a)[j]*(s); } while(0)
#define VectorSubtract(a,b,c) do { for (int j=0;j<3;j++) (c)[j]=(a)[j]-(b)[j]; } while(0)
#define CrossProduct(a,b,c) do { for (int j=0;j<3;j++) (c)[j]=(a)[(j+1)%3]*(b)[(j+2)%3]-(a)[(j+2)%3]*(b)[(j+1)%3]; } while(0)
#define DotProduct(a,b) ((a)[0]*(b)[0]+(a)[1]*(b)[1]+(a)[2]*(b)[2])
#define Con_DPrintf(...) ((void)0)
#define Mod_Extradata(m) ((m)->first)
typedef bool qboolean;
typedef float vec3_t[3];
typedef struct surf { unsigned numverts,numindexes; struct surf *nextsurf; INDEX *idx; } galiasinfo_t;
typedef struct { unsigned engineflags; galiasinfo_t *first; } model_t;
typedef struct { int framestate; float fatness; model_t *model; } entity_t;
typedef struct { int numvertexes,numindexes; INDEX *indexes; vec3_t *xyz_array; } mesh_t;
struct ext { float scale,fatness; };
typedef struct { struct ext *xv; struct { int *element3i; float *vertex3f; int numvertices,numtriangles; } rbe; } wedict_t;
typedef struct world { void (*Get_FrameState)(struct world *,wedict_t *,int *); } world_t;
static void frames(world_t *w,wedict_t *e,int *f) { (void)w; (void)e; *f=1; }
world_t csqc_world={frames},server={frames};
static int flushes, live, fail;
static vec3_t positions[4096];
static void *BZ_Malloc(size_t n) { void *p=malloc(n); assert(p); ++live; return p; }
static void *BZF_Malloc(size_t n) { return fail ? NULL : BZ_Malloc(n); }
static void BZ_Free(void *p) { assert(p); --live; free(p); }
static void Alias_FlushCache(void) { ++flushes; }
static void Alias_GAliasBuildMesh(mesh_t *m,void *v,galiasinfo_t *s,unsigned n,entity_t *e,bool bones)
{
    assert(!v && n<3 && e->framestate==1 && !bones);
    *m=(mesh_t){s->numverts,s->numindexes,s->idx,positions};
}
''' + source + r'''
static void release(wedict_t *e) { BZ_Free(e->rbe.element3i); BZ_Free(e->rbe.vertex3f); }
static void compare(model_t *m,int expected)
{
    vec3_t center={12.5f,32,-27};
    struct ext ext={1.25f,0};
    wedict_t a={.xv=&ext}, b=a;
    int before=flushes;
    assert(GenerateCollisionMesh_Alias(&server,m,&a,center));
    assert(GenerateCollisionMesh_Alias(&csqc_world,m,&b,center));
    assert(flushes==before+2 && live==4);
    assert(a.rbe.numvertices==(int)m->first->numverts*3 && b.rbe.numvertices==expected);
    assert(a.rbe.numtriangles==6 && b.rbe.numtriangles==6);
    CollisionMesh_CleanupMesh(&a); CollisionMesh_CleanupMesh(&b);
    assert(a.rbe.numtriangles==4 && b.rbe.numtriangles==4);
    for (int i=0;i<12;i++) {
        int x=a.rbe.element3i[i], y=b.rbe.element3i[i];
        assert(y>=0 && y<expected);
        assert(!memcmp(a.rbe.vertex3f+3*x,b.rbe.vertex3f+3*y,sizeof(vec3_t)));
        for (int j=0;j<12;j++) {
            assert((a.rbe.element3i[j]==x)==(b.rbe.element3i[j]==y));
            assert((a.rbe.element3i[j]<x)==(b.rbe.element3i[j]<y));
        }
    }
    release(&a); release(&b); assert(!live);
}
int main(void)
{
    INDEX indices[]={4095,501,0, 501,4095,1, 0,0,501};
    galiasinfo_t last={4096,9,NULL,indices}, empty={4096,0,&last,NULL}, first={4096,9,&empty,indices};
    model_t m={MDLF_SOURCEPITCH,&first};
    positions[501][0]=3; positions[4095][2]=4; // 0 and 1 coincide but have distinct identities
    compare(&m,8);
    fail=1; compare(&m,12288); fail=0;
    m.engineflags=0; compare(&m,12288); m.engineflags=MDLF_SOURCEPITCH;
    indices[0]=4096;
    vec3_t center={0}; struct ext ext={1,0}; wedict_t e={.xv=&ext};
    int before=flushes;
    assert(!GenerateCollisionMesh_Alias(&csqc_world,&m,&e,center));
    assert(!live && flushes==before+1 && !e.rbe.element3i && !e.rbe.vertex3f);
    indices[0]=4095; last.numindexes=8;
    assert(!GenerateCollisionMesh_Alias(&csqc_world,&m,&e,center));
    assert(!live && flushes==before+2);
    return 0;
}
'''
with tempfile.TemporaryDirectory() as temp:
    for index in ('unsigned short', 'unsigned int'):
        exe = Path(temp) / 'vertices'
        subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-O2',
                        '-Wall', '-Werror', '-DINDEX=' + index, '-x', 'c', '-', '-o', exe],
                       text=True, input=fixture, check=True)
        subprocess.run([exe], check=True)
        print('PASS: packed positions, vertex identity, winding, degenerates, client scope, allocation failure and bad indices:', index)
