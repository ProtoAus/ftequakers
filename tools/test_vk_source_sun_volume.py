#!/usr/bin/env python3
"""Check Vulkan caster admission, coverage and moving sun volumes without a game or GPU.

Run: CPATH=<Vulkan SDK include> python3 tools/test_vk_source_sun_volume.py
"""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile


ENGINE = Path(__file__).resolve().parents[1] / 'engine'
SOURCE = (ENGINE / 'vk/vk_source_sun_world.h').read_text()


BACKEND = (ENGINE / 'vk/vk_backend.c').read_text()


def section(start, stop, source=SOURCE):
    pos = source.index(start)
    return source[pos:source.index(stop, pos)]


fixture = r'''
#define _GNU_SOURCE
#include "quakedef.h"
#include "vkrenderer.h"
#include "shader.h"
#include "r_suncascade.h"
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif
#include <assert.h>
#include <string.h>
#include <stdio.h>

static const batch_t *hidden, *pendingbatch;
static int calls;
static unsigned int last_pending;
cvar_t vk_source_sun_reuse;	// P2940: 0 but where stated, chunks change under the tests of old
static int VKBE_SourceSunWorldMaterial(const batch_t *b)
{
    ++calls;
    return b == pendingbatch ? -1 : b != hidden;
}
static void release_mock(void *unused) { (void)unused; }
#undef BZ_Free
#define BZ_Free release_mock
''' + section('#define VK_SUN_WORLD_MAX_FACES', 'static qboolean VKBE_SourceSunWorldDepthShader(') + section(
    'static inline qboolean VKBE_SourceSunOverlapBox(', 'static qboolean VKBE_SourceSunStreamFits(') + r'''
#undef Q_strncasecmp
#define Q_strncasecmp strncasecmp
#undef Q_strcasestr
#define Q_strcasestr strcasestr
entity_t r_worldentity;
int rquant[RQUANT_MAX];
static struct { batch_t *curbatch; } shaderstate;
static mesh_t rigid;
static vbo_t resident;
static unsigned attempts, reject, packed;
static index_t output[12];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
''' + section('static void BE_PackWorldIndices(', 'static qboolean BE_ReuseWorldIndices(', BACKEND) + r'''
#pragma GCC diagnostic pop
void VKBE_SubmitBatch(batch_t *b)
{
    shaderstate.curbatch = b;
    if (++attempts != reject)
    {
        if (b->mesh[0]->indexes)
        {
            assert(!b->firstmesh && b->meshes <= 4 && packed + 3*b->meshes <= 12);
            BE_PackWorldIndices(output + packed, b->mesh, b->meshes);
            packed += 3*b->meshes;
        }
        ++rquant[RQUANT_DRAWS];
    }
}
''' + SOURCE[SOURCE.index('static qboolean VKBE_SourceSunJoin('):] + section(
    'static qboolean VKBE_SourceSunProgramIs(', '// Unlike GL,', BACKEND) + section(
    'static qboolean VKBE_SourceSunOpaque(const batch_t *batch, const shader_t *shader, const program_t *program, unsigned int bits)\n{',
    '/*FTESurf Patch 2845: which surfaces take the live sun', BACKEND) + r'''
static float VK_ShaderReadArgument(const char *arglist, const char *arg, char type, qbyte size, void *out)
{ (void)arglist; (void)arg; (void)type; (void)size; (void)out; return 0; }
''' + section(
    'static qboolean VKBE_SourceSunWorldBuffers(', 'static qboolean VKBE_SourceSunWorldFace(') + r'''
// The randomized geometry tests use a toggled eligibility stub. Also check
// actual material admission independently with live Vulkan texture metadata.
#define VKBE_SourceSunWorldMaterial actual_material
''' + section('static int VKBE_SourceSunWorldMaterial(', 'static int VKBE_SourceSunWorldFaceOrder(') + r'''
#undef VKBE_SourceSunWorldMaterial
static void terrain(void)
{
    static shader_t shader;
    static program_t program;
    static texnums_t textures;
    static image_t image;
    static struct vk_image_s view;
    batch_t b = {0};
    b.ent = &r_worldentity;
    b.vbo = &resident;
    b.shader = shader.remapto = &shader;
    shader.numpasses = 1;
    shader.sort = SHADER_SORT_OPAQUE;
    shader.passes[0].shaderbits = SBITS_MISC_DEPTHWRITE;
    shader.prog = &program;
    shader.defaulttextures = &textures;
    textures.base = &image;
    image.status = TEX_LOADED;
    image.vkimage = &view;
    view.type = PTI_2D;
    view.view = (VkImageView)1;
    view.sampler = (VkSampler)1;
    view.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    program.name = "vmt/transition";
    resident.coord.vk.buff = resident.indicies.vk.buff = resident.texcoord.vk.buff =
        resident.lmcoord[0].vk.buff = resident.colours[0].vk.buff = resident.normals.vk.buff =
        resident.svector.vk.buff = resident.tvector.vk.buff = (VkBuffer)1;
    assert(actual_material(&b) == 1);
    b.flags = BEF_DISPLACEMENT;
    assert(actual_material(&b) == 1);
    b.flags |= BEF_LINES;
    assert(actual_material(&b) == 0);
    b.flags = BEF_DISPLACEMENT;
    shader.flags |= SHADER_HASDISPLACEMENT;
    assert(actual_material(&b) == 0);
    shader.flags = 0;
    // A texture still loading is a blocker the cell cannot draw yet, not "no caster".
    image.status = TEX_LOADING;
    assert(actual_material(&b) == -1);
    view.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    image.status = TEX_LOADED;
    assert(actual_material(&b) == -1);
    view.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    image.status = TEX_FAILED;
    assert(actual_material(&b) == 0);
    image.status = TEX_LOADED;
    {
        // Animated walls cast once every frame is resident.
        static texnums_t frames[2];
        static image_t second;
        frames[0].base = &image;
        frames[1].base = &second;
        second = image;
        shader.defaulttextures = frames;
        shader.numdefaulttextures = 2;
        assert(actual_material(&b) == 1);
        second.status = TEX_LOADING;
        assert(actual_material(&b) == -1);
        shader.defaulttextures = &textures;
        shader.numdefaulttextures = 0;
    }
    assert(actual_material(&b) == 1);
    puts("PASS: static terrain yes, deformed and forced state no, loading textures pending, animated frames yes");
}

static struct vk_sun_world_chunk chunks[VK_SUN_NEAR_CHUNKS + 1];
static const struct vk_sun_world_chunk *selected[VK_SUN_WORLD_MAX_DRAWS];
static batch_t batches[3];
static vbo_t buffers[2];
static vec3_t origin = {0,0,0}, axes[3] = {{1,0,0},{0,1,0},{0,0,1}};
static float radius = 32, halfdepth = 64;
static qboolean clampdepth;

static void packing(void)
{
    static shader_t shaders[3];
    mesh_t originals[3] = {{0}};
    mesh_t *meshes[] = {originals, originals+1, originals+2};
    index_t indices[] = {0, 1, 2};
    index_t want[] = {10, 11, 12, 40, 41, 42, 70, 71, 72};
    qboolean complete;
    vk_sun_world.meshes = meshes;
    for (int i=0; i<3; ++i)
    {
        originals[i].vbofirstvert = 10+30*i;
        originals[i].indexes = indices;
        originals[i].numindexes = 3;
        originals[i].numvertexes = 3;
        batches[i].shader = &shaders[i];
        batches[i].vbo = &resident;
        batches[i].mesh = NULL;
        batches[i].meshes = 0;
        chunks[i].batch = &batches[i];
        chunks[i].first = i;
        chunks[i].count = 1;
        selected[i] = &chunks[i];
    }
    shaders[2].flags = SHADER_CULL_BACK;
    attempts = packed = reject = 0;
    assert(VKBE_DrawSourceSunWorld(selected, 3, true, &complete)==2 && complete);
    assert(packed==9 && !memcmp(output, want, sizeof(want)) && attempts==2);
    assert(!batches[0].mesh && !batches[0].meshes && !shaderstate.curbatch);
    packed = 0;
    batches[1].vbo = &buffers[1];
    assert(VKBE_DrawSourceSunWorld(selected, 3, true, &complete)==3 && complete);
    assert(packed==9 && !memcmp(output, want, sizeof(want)));
    vk_sun_world.meshes = NULL;
    puts("PASS: packed depth order and base vertices, cull and VBO boundaries, view ownership");
}

static void partial(void)
{
    mesh_t *meshes[] = {&rigid, &rigid, &rigid};
    qboolean complete = true;
    vk_sun_world.meshes = meshes;
    for (int i=0; i<3; ++i)
    {
        chunks[i].batch = &batches[i];
        chunks[i].first = i;
        chunks[i].count = 1;
        selected[i] = &chunks[i];
    }
    assert(!VKBE_DrawSourceSunWorld(selected, 0, false, &complete) && !complete);
    assert(!VKBE_SourceSunCellIncomplete(0, complete));
    assert(VKBE_SourceSunCellIncomplete(-1, complete) && VKBE_SourceSunCellIncomplete(-2, complete));
    for (reject=1; reject<=3; ++reject)
    {
        attempts = 0;
        assert(VKBE_DrawSourceSunWorld(selected, 3, false, &complete) == 2);
        assert(!complete && !shaderstate.curbatch && attempts == 3);
        assert(VKBE_SourceSunCellIncomplete(3, complete));
    }
    attempts = reject = 0;
    assert(VKBE_DrawSourceSunWorld(selected, 3, false, &complete) == 3 && complete);
    vk_sun_world.meshes = NULL;
    puts("PASS: partial first, middle and last depth submissions cannot suppress visible fallback");
}

static void expect(int cell, int count, qboolean cached)
{
    struct vk_sun_query query;
    unsigned int indices;
    struct vk_sun_volume *v = cell < 0 ? NULL : &vk_sun_world.volume[cell];
    calls = 0;
    assert(VKBE_SourceSunWorldSelect(origin, axes, radius, halfdepth, clampdepth, selected, &indices, v, NULL, &query) == count);
    assert(query.exact == cached);
    last_pending = query.pending;
    if (count >= 0)
        assert(indices == (unsigned int)count * 3);
}

static void outside(void)
{
    // A visible batch containing two disjoint chunks. Depth alone is never
    // grounds for rejection, even when the entire batch is behind the cell.
    vec3_t eye = {0,0,0};
    const vec3_t turned[3] = {{0,1,0},{1,0,0},{0,0,-1}};
    VKBE_ClearSourceSunWorld();
    vk_sun_world.chunks = chunks;
    vk_sun_world.nchunks = 3;
    batch_t *b = &batches[1];
    b->maxmeshes = 2;
    chunks[0] = (struct vk_sun_world_chunk){.batch=&batches[0]};
    chunks[1] = (struct vk_sun_world_chunk){.batch=b,.batchfaces=2,.mins={0,-40,0},.maxs={0,-39,0}};
    chunks[2] = (struct vk_sun_world_chunk){.batch=b,.batchfaces=2,.mins={0,34,0},.maxs={0,36,0}};
    assert(VKBE_SourceSunWorldOutside(b,eye,axes,32));
    assert(!VKBE_SourceSunWorldOutside(b,eye,turned,32));
    assert(!VKBE_SourceSunWorldOutside(&batches[2],eye,axes,32));
    b->maxmeshes++;
    assert(!VKBE_SourceSunWorldOutside(b,eye,axes,32));
    b->maxmeshes--;
    eye[1] = 1; // within the one-unit guard of the second chunk
    assert(!VKBE_SourceSunWorldOutside(b,eye,axes,32));
    eye[1] = -40;
    assert(!VKBE_SourceSunWorldOutside(b,eye,axes,32));
    VKBE_ClearSourceSunWorld();
    assert(!VKBE_SourceSunWorldOutside(b,eye,axes,32));
    puts("PASS: fallback culling checks every chunk, rotation, guard band, missing and partial batches");
}

static void moving(void)
{
    static unsigned int marks[VK_SUN_WORLD_MAX_FACES/32]; unsigned int covered = 0, asked = 0;
    struct vk_sun_volume *v = &vk_sun_world.volume[0];
    struct vk_sun_neighborhood *box = &vk_sun_world.nearby[0];
    struct vk_sun_query ref, q;
    const struct vk_sun_world_chunk *direct[VK_SUN_WORLD_MAX_DRAWS];
    unsigned int a, b, nearby = 0, exact = 0, tested = 0;
    int count, want;
    const vec3_t directions[3][3] = {
        {{1,0,0},{0,1,0},{0,0,1}},
        {{0.6f,-0.8f,0},{-0.8f,-0.6f,0},{0,0,-1}},
        {{-.19817f,.79482f,-.573576f},{.97014f,.24192f,0},{.13876f,-.55646f,-.81915f}}
    };
    VKBE_ClearSourceSunWorld();
    vk_sun_world.chunks = chunks;
    vk_sun_world.nchunks = countof(chunks);
    vk_sun_world.vbos = &buffers[1];
    // All overlap the broad box, but only the last chunk has a ready
    // material. Reject a truncated cache even when there's just one draw.
    for (unsigned int i=0; i<countof(chunks); ++i)
        chunks[i] = (struct vk_sun_world_chunk){.batch=&batches[0],.indices=3};
    hidden = &batches[0];
    chunks[countof(chunks)-1].batch = &batches[1];
    for (int i=0; i<2; ++i)
    {
        origin[0] = i;
        count = VKBE_SourceSunWorldSelect(origin,axes,32,64,false,selected,&a,v,box,&q);
        assert(count==1 && selected[0]==chunks+VK_SUN_NEAR_CHUNKS && !q.nearby && q.tested==countof(chunks));
    }
    VKBE_InvalidateSourceSunWorldVBO(&buffers[1]);
    assert(!box->valid && !v->valid);
    vk_sun_world.chunks = chunks;
    vk_sun_world.nchunks = countof(chunks);
    // At the edge of the reuse box a chunk initially excluded by the exact
    // test must enter. Move one more unit and require a fresh broad list.
    hidden = NULL;
    vk_sun_world.nchunks = 1;
    chunks[0].mins[1] = chunks[0].maxs[1] = 97;
    origin[0] = 0;
    origin[1] = 0;
    assert(!VKBE_SourceSunWorldSelect(origin,axes,32,64,false,selected,&a,v,box,&q));
    origin[1] = 64;
    assert(VKBE_SourceSunWorldSelect(origin,axes,32,64,false,selected,&a,v,box,&q)==1 && q.nearby);
    origin[1] = 65;
    assert(VKBE_SourceSunWorldSelect(origin,axes,32,64,false,selected,&a,v,box,&q)==1 && !q.nearby);
    VKBE_ClearSourceSunWorld();
    vk_sun_world.chunks = chunks;
    vk_sun_world.nchunks = countof(chunks);
    for (unsigned int i=0; i<countof(chunks); ++i)
    {
        chunks[i].batch = &batches[3*i/countof(chunks)];
        for (unsigned int j=0; j<3; ++j)
        {
            chunks[i].mins[j] = (int)((i*(j*41+73)+113*j)%2017) - 1008;
            chunks[i].maxs[j] = chunks[i].mins[j] + (float)(i%41);
        }
        chunks[i].batchfirst = i && chunks[i-1].batch == chunks[i].batch ? chunks[i-1].batchfirst : i;
    }
    memset(vk_sun_world.firsts, 0, sizeof(vk_sun_world.firsts));
    vk_source_sun_reuse.ival = 4;
    for (int frame=0; frame<1800; ++frame)
    {
        const vec3_t *axis = directions[(frame/300)%3];
        float r = 48 + 72*((frame/150)%3), d = 155 + 33*((frame/100)%5);
        qboolean clamp = (frame/75)%2;
        int t = (frame%75)/2;
        origin[0] = (t%10)*8 - 32; // include the boundary and the first point outside it
        origin[1] = -t*3;
        origin[2] = (t%4)*5;
        hidden = frame%7==0 ? &batches[0] : frame%5==0 ? &batches[1] : NULL;
        want = VKBE_SourceSunWorldSelect(origin,axis,r,d,clamp,direct,&a,NULL,NULL,&ref);
        count = VKBE_SourceSunWorldSelect(origin,axis,r,d,clamp,selected,&b,v,box,&q);
        assert(count>=0 && want==count && a==b && !memcmp(direct,selected,count*sizeof(*direct)));
        if (frame%75==0) assert(!q.nearby && !q.exact);
        // P2940: one bit a batch says what the search through the selection says
        VKBE_SourceSunWorldMark(marks, selected, count);
        for (unsigned int k=0; k<countof(batches)+1; ++k)
        {
            const batch_t *one = k<countof(batches) ? &batches[k] : (const batch_t *)chunks;
            unsigned int f = 0;
            while (f<countof(chunks) && chunks[f].batch != one) ++f;
            assert(VKBE_SourceSunWorldFirst(one) == (f<countof(chunks) ? (int)f : -1));
            if (k==countof(batches)) continue;
            covered += VKBE_SourceSunWorldCovers(selected,count,marks,one);
            ++asked;
            assert(VKBE_SourceSunWorldCovers(selected,count,marks,one) == VKBE_SourceSunWorldCovers(selected,count,NULL,one));
        }
        nearby += q.nearby;
        exact += q.exact;
        tested += q.tested;
    }
    vk_source_sun_reuse.ival = 0;
    assert(covered && covered<asked);
    assert(nearby>600 && exact>800 && tested<1800*countof(chunks)/4);
    printf("PASS: 1800 exact ordered comparisons: %u nearby, %u exact hits, %u exact overlap candidates\n",nearby,exact,tested);
}

int main(void)
{
    vk_sun_world.chunks = chunks;
    vk_sun_world.vbos = &buffers[0];
    vk_sun_world.nchunks = 4;
    for (unsigned int i=0; i<countof(chunks); ++i)
    {
        chunks[i].batch = &batches[0];
        chunks[i].indices = 3;
        chunks[i].batchfaces = 2;
    }
    chunks[2].batch = &batches[1];
    chunks[3].batch = &batches[2];
    chunks[3].mins[0] = chunks[3].maxs[0] = -100;
    batches[0].maxmeshes = 2;
    // Cached overlap must include a material not ready on the first call.
    hidden = &batches[0];
    expect(0,1,false);
    assert(calls == 2 && selected[0] == &chunks[2] && !last_pending);
    hidden = NULL;
    expect(0,3,true);
    assert(calls == 2 && selected[0] == chunks && selected[1] == chunks+1 && selected[2] == chunks+2 && !last_pending);
    // A blocker still loading is skipped but reported, chunk by chunk, so the caller drops live sun.
    pendingbatch = &batches[0];
    expect(0,1,true);
    assert(calls == 2 && selected[0] == &chunks[2] && last_pending == 2);
    pendingbatch = NULL;
    expect(0,3,true);
    assert(!last_pending);
    assert(VKBE_SourceSunWorldCovers(selected,3,NULL,&batches[0]));
    batches[0].maxmeshes = 3;
    assert(!VKBE_SourceSunWorldCovers(selected,3,NULL,&batches[0]));
    hidden = &batches[1];
    expect(0,2,true);
    hidden = NULL;
    expect(1,3,false);
    expect(0,3,true);
    expect(-1,3,false);
    clampdepth = true;
    expect(0,4,false);
    expect(0,4,true);
    radius += 1;
    expect(0,4,false);
    halfdepth += 1;
    expect(0,4,false);
    axes[1][1] = -1;
    axes[2][2] = -1;
    expect(0,4,false);
    origin[1] = 200;
    expect(0,0,false);
    expect(0,0,true);
    origin[1] = 0;
    expect(0,4,false);
    // A hit must avoid the overlap work. The selection list contains indices,
    // not a second copy of bounds. Poison the bounds ONLY in this fixture.
    chunks[0].mins[1] = chunks[0].maxs[1] = 200;
    expect(0,4,true);
    expect(-1,3,false);
    chunks[0].mins[1] = chunks[0].maxs[1] = 0;
    // Releasing a different model must not evict. Releasing our own VBO must.
    VKBE_InvalidateSourceSunWorldVBO(&buffers[1]);
    expect(0,4,true);
    VKBE_InvalidateSourceSunWorldVBO(&buffers[0]);
    assert(!vk_sun_world.volume[0].valid && !vk_sun_world.volume[1].valid);
    vk_sun_world.chunks = chunks;
    vk_sun_world.nchunks = VK_SUN_WORLD_MAX_DRAWS+1;
    hidden = &batches[0];
    expect(0,2,false);
    assert(!vk_sun_world.volume[0].valid);
    hidden = NULL;
    expect(0,-1,false);
    assert(!vk_sun_world.volume[0].valid);
    --vk_sun_world.nchunks;
    expect(0,VK_SUN_WORLD_MAX_DRAWS,false);
    expect(0,VK_SUN_WORLD_MAX_DRAWS,true);
    chunks[0].indices = VK_SUN_WORLD_MAX_INDICES;
    expect(0,-1,true);
    puts("PASS: sun volumes, live materials, independent cells, geometry keys, budgets and VBO retirement");
    axes[1][1] = axes[2][2] = 1;
    outside();
    moving();
    assert(VKBE_SourceSunWorldMode(-1, true, false, true, true)==3);
    assert(VKBE_SourceSunWorldMode(-1, true, false, true, false)==2);
    assert(VKBE_SourceSunWorldMode(-1, false, false, true, true)==0);
    assert(VKBE_SourceSunWorldMode(-1, true, true, false, true)==0);
    assert(VKBE_SourceSunWorldMode(1, true, false, true, true)==1);
    assert(VKBE_SourceSunWorldMode(0, true, false, true, true)==0);
    assert(VKBE_SourceSunWorldMode(3, false, true, false, false)==2);
    assert(VKBE_SourceSunWorldMode(3, true, false, false, true)==0);
    terrain();
    packing();
    partial();
    return 0;
}
'''

if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'sun-volume'
        includes = ['-I' + str(ENGINE / sub) for sub in ('client', 'common', 'gl', 'server', 'vk', 'qclib', 'd3d')]
        subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-DVKQUAKE', '-DMULTITHREAD',
                        '-DCONFIG_FILE_NAME=config_fteqw.h', '-Wall', '-Wextra', '-Werror', *includes,
                        '-x', 'c', '-', '-o', exe, '-lm'], input=fixture, text=True, check=True)
        subprocess.run([exe], check=True)
