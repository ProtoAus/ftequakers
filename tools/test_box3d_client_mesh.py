#!/usr/bin/env python3
"""Exercise the client prop mesh cache against the engine's real Box3D library.

Run with python3 tools/test_box3d_client_mesh.py. CC may include sanitizer flags.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

engine = Path(__file__).resolve().parents[1] / 'engine'
lib = engine / 'thirdparty/box3d'
fixture = r'''
#include <box3d/box3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#undef NDEBUG
#include <assert.h>

typedef bool qboolean;
#define countof(a) (sizeof(a)/sizeof((a)[0]))
static bool fail_alloc;
static int sidecars;
static void *BZF_Malloc(size_t n) {
    if (fail_alloc) return NULL;
    sidecars++;
    return malloc(n);
}
static void BZ_Free(void *p) { assert(p && sidecars > 0); sidecars--; free(p); }
#include "box3d_propmesh.h"

static b3Vec3 v[17*17];
static int32_t indices[16*16*6+3];
static b3MeshDef grid(void) {
    for (int y = 0; y < 17; y++)
        for (int x = 0; x < 17; x++)
            v[17*y+x] = (b3Vec3){x,y,0};
    int *p = indices;
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) {
            int n = 17*y+x;
            *p++ = n; *p++ = n+1; *p++ = n+18;
            *p++ = n; *p++ = n+18; *p++ = n+17;
        }
    // Box3D drops the last degenerate triangle, but it is part of the key.
    return (b3MeshDef){.vertexCount=countof(v), .vertices=v, .indices=indices,
        .triangleCount=countof(indices)/3, .identifyEdges=true};
}
static b3RayResult cast(b3WorldId w, float x) {
    return b3World_CastRayClosest(w,(b3Pos){x,3.25f,5},(b3Vec3){0,0,-10},b3DefaultQueryFilter());
}
int main(void) {
    box3dprops_t c={0};
    b3MeshDef md=grid();
    bool shared;
    int bytesBefore=b3GetByteCount();
    assert(Box3D_CanWarmProp(&md));
    b3Vec3 tiny[]={{0,0,0},{1e-6f,0,0},{0,1e-6f,0}};
    int tri[]={0,1,2};
    b3MeshDef bad={.vertexCount=3,.vertices=tiny,.triangleCount=1,.indices=tri,.identifyEdges=true};
    assert(!Box3D_CanWarmProp(&bad));
    tiny[1].x=tiny[2].y=1;
    assert(Box3D_CanWarmProp(&bad));
    tiny[1].x=B3_HUGE*2;
    assert(!Box3D_CanWarmProp(&bad));
    tiny[1].x=1; tri[2]=-1;
    assert(!Box3D_CanWarmProp(&bad) && b3GetByteCount()==bytesBefore);
    puts("PASS: speculative bakes skip tiny, out-of-world and invalid geometry without allocating");
    b3MeshData *first=Box3D_PropMesh(&c,42,&md,&shared);
    assert(first && shared && c.count==1 && first->triangleCount==512);
    b3MeshData *plain=b3CreateMesh(&md,NULL,0);
    assert(plain && plain != first && plain->byteCount==first->byteCount);
    assert(!memcmp(plain,first,plain->byteCount));
    b3MeshData *again=Box3D_PropMesh(&c,42,&md,&shared);
    assert(shared && again==first && c.count==1);

    b3WorldDef wd=b3DefaultWorldDef();
    b3WorldId w=b3CreateWorld(&wd);
    b3BodyDef bd=b3DefaultBodyDef();
    b3ShapeDef sd=b3DefaultShapeDef();
    b3BodyId a=b3CreateBody(w,&bd);
    b3CreateMeshShape(a,&sd,first,b3Vec3_one);
    bd.position.x=32;
    b3BodyId b=b3CreateBody(w,&bd);
    b3CreateMeshShape(b,&sd,again,b3Vec3_one);
    bd.position.x=64;
    b3BodyId control=b3CreateBody(w,&bd);
    b3CreateMeshShape(control,&sd,plain,b3Vec3_one);
    b3World_Step(w,1.0f/60,2);
    b3RayResult ref=cast(w,66.5f), hit=cast(w,2.5f);
    assert(ref.hit && hit.hit && ref.triangleIndex==hit.triangleIndex && ref.fraction==hit.fraction);
    b3DestroyBody(a);
    b3World_Step(w,1.0f/60,2);
    hit=cast(w,34.5f);
    assert(!cast(w,2.5f).hit && hit.hit && hit.triangleIndex==ref.triangleIndex && hit.fraction==ref.fraction);
    b3DestroyWorld(w);
    b3DestroyMesh(plain);
    assert(Box3D_PropMesh(&c,42,&md,&shared)==first && shared);
    puts("PASS: identical baked bytes and collision, independent transforms and shape lifetimes");

    v[0].z=0.5f;
    assert(Box3D_PropMesh(&c,42,&md,&shared)!=first && shared);
    v[0].z=0;
    indices[countof(indices)-1]=1;
    assert(Box3D_PropMesh(&c,42,&md,&shared)!=first && shared);
    indices[countof(indices)-1]=0;
    assert(Box3D_PropMesh(&c,43,&md,&shared)!=first && shared);
    // Simulate a stale scale without changing Box3D's process-wide constant.
    float u=c.props[0].units;
    c.props[0].units=u*2;
    assert(Box3D_PropMesh(&c,42,&md,&shared)!=first && shared);
    c.props[0].units=u;
    assert(c.count==5 && Box3D_PropMesh(&c,42,&md,&shared)==first && shared);
    md.useMedianSplit=true;
    plain=Box3D_PropMesh(&c,42,&md,&shared);
    assert(plain && !shared); b3DestroyMesh(plain);
    md.useMedianSplit=false;
    fail_alloc=true;
    plain=Box3D_PropMesh(&c,44,&md,&shared);
    assert(plain && !shared && c.count==5); b3DestroyMesh(plain);
    fail_alloc=false;
    size_t bytes=c.bytes;
    c.bytes=BOX3D_PROP_BYTES-1;
    plain=Box3D_PropMesh(&c,44,&md,&shared);
    assert(plain && !shared && c.count==5); b3DestroyMesh(plain);
    c.bytes=bytes;
    for (int id=100; c.count<countof(c.props); ++id)
        assert(Box3D_PropMesh(&c,id,&md,&shared) && shared);
    plain=Box3D_PropMesh(&c,44,&md,&shared);
    assert(plain && !shared && c.count==countof(c.props)); b3DestroyMesh(plain);
    assert(Box3D_PropMesh(&c,42,&md,&shared)==first && shared);
    Box3D_FreePropMeshes(&c);
    assert(!sidecars && !c.count && !c.bytes);
    assert(Box3D_PropMesh(&c,42,&md,&shared) && shared && c.count==1);
    Box3D_FreePropMeshes(&c);
    assert(!sidecars && b3GetByteCount()==bytesBefore);
    puts("PASS: pose, index, model, scale, recipe, allocation failure, bounds and world restart");
}
'''

if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'cached-props'
        subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu17', '-DNDEBUG', '-ffp-contract=off',
                        '-I' + str(engine / 'common'), '-I' + str(lib / 'include'),
                        '-I' + str(engine / 'thirdparty/box3d-compat'), *sorted((lib / 'src').glob('*.c')),
                        '-x', 'c', '-', '-o', exe, '-lm', '-pthread'], input=fixture, text=True, check=True)
        subprocess.run([exe], check=True)
