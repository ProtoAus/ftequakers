#!/usr/bin/env python3
"""P2571: run Vulkan's actual owner gate and world-space portal plane on an inline brush."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1] / 'engine'
backend = (root / 'vk/vk_backend.c').read_text()
portal = (root / 'gl/gl_rmain.c').read_text()


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index('\n}', start) + 2] + '\n'


assert 'drawrefract && BE_WaterKey(batch, &refract, true)' in backend
assert 'BE_WaterKey(batch, &reflect, false)' in backend
code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#define GLQUAKE
#define VectorSet(v,a,b,c) ((v)[0]=(a),(v)[1]=(b),(v)[2]=(c))
#define VectorCopy(a,b) memcpy(b,a,sizeof(vec3_t))
#define DotProduct(a,b) ((a)[0]*(b)[0]+(a)[1]*(b)[1]+(a)[2]*(b)[2])
typedef int qboolean;
typedef float vec3_t[3];
typedef struct { vec3_t normal; float dist; } plane_t;
typedef struct { vec3_t *xyz_array, *normals_array; int numvertexes; } mesh_t;
enum {fg_new=1, mod_brush=2, SHADER_AGEN_PORTAL=4, SHADER_HASPORTAL=8};
typedef struct model_s {
    int type, fromgame; struct model_s *submodelof;
    struct { int InfoForPoint; } funcs;
} model_t;
typedef struct { model_t *model; vec3_t axis[3], origin; float scale; } entity_t;
typedef struct { int flags; } shader_t;
typedef struct {
    mesh_t **mesh; unsigned firstmesh, meshes;
    entity_t *ent; int buildmeshes; shader_t *shader;
} batch_t;
struct vk_water_key { plane_t plane; };
typedef struct { int ival; } cvar_t;
cvar_t r_waterviews = {1};
static entity_t r_worldentity;
static int r_voidview;
static struct { model_t *worldmodel; } cl;
static struct { int forcevis; vec3_t vieworg; float mindist; } r_refdef;
''' + function(portal, 'static qboolean GLR_PortalPlane(') + function(portal, 'qboolean GLR_BatchPlane(') + function(backend, 'static qboolean BE_WaterKey(') + r'''
int main(void)
{
    model_t world = {.fromgame=fg_new, .funcs={1}}, other = {0};
    model_t sub = {.type=mod_brush, .submodelof=&world};
    cl.worldmodel = &world;
    entity_t entity = {.model=&sub, .axis={{0,0,-1},{0,1,0},{1,0,0}}, .origin={10,30,90}, .scale=1};
    vec3_t point = {1,0,5}, normal = {0,0,1};
    mesh_t mesh = {&point,&normal,1}, *members[] = {&mesh};
    shader_t shader = {0};
    batch_t b = {.mesh=members,.meshes=1,.ent=&entity,.shader=&shader};
    struct vk_water_key key;
    VectorSet(r_refdef.vieworg,16,0,9);
    assert(BE_WaterKey(&b,&key,true));
    assert(key.plane.dist==15 && key.plane.normal[0]==1 && !key.plane.normal[1] && !key.plane.normal[2]);
    assert(!BE_WaterKey(&b,&key,false)); // no owner key in the per-frame, nonshared path
#define REJECT(change,restore) do {change; assert(!BE_WaterKey(&b,&key,true)); restore;} while(0)
    REJECT(r_refdef.vieworg[0]=14, r_refdef.vieworg[0]=16);
    REJECT(entity.scale=2, entity.scale=1);
    REJECT(sub.submodelof=&other, sub.submodelof=&world);
    REJECT(sub.type=0, sub.type=mod_brush);
    REJECT(b.ent=NULL, b.ent=&entity);
    REJECT(b.buildmeshes=1, b.buildmeshes=0);
    REJECT(shader.flags=SHADER_HASPORTAL, shader.flags=0);
    REJECT(r_refdef.forcevis=1, r_refdef.forcevis=0);
    b.ent=&r_worldentity;
    assert(BE_WaterKey(&b,&key,true) && BE_WaterKey(&b,&key,false));
    assert(key.plane.dist==5 && key.plane.normal[2]==1);
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'water-owner'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-x', 'c', '-', '-o', exe],
                   input=code, text=True, check=True)
    subprocess.run([exe], check=True)
print('PASS: shared brush transform, owner restrictions, eye gate and unchanged world/local keys')
